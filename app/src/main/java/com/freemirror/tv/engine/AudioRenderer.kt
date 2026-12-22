package com.freemirror.tv.engine

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioTimestamp
import android.media.AudioTrack
import android.os.Build
import android.os.Process
import android.util.Log
import java.nio.ByteBuffer
import java.nio.ByteOrder
import java.util.concurrent.ArrayBlockingQueue
import java.util.concurrent.TimeUnit

/**
 * Jitter-buffered, timestamp-synced PCM output (44.1 kHz, stereo, 16-bit).
 *
 * The native decoder hands over each block with the time it should be heard
 * (sender timestamp + shared playout delay, on the System.nanoTime clock).
 * A dedicated thread writes to the AudioTrack and keeps it on schedule:
 *  - running ahead  -> pad with a little silence (Wi-Fi burst arrived early),
 *  - running behind -> skip a block (after a stall), so delay never builds up.
 * Network jitter is absorbed by the queue instead of turning into dropouts.
 */
class AudioRenderer {

    /** Shared with native code: the decoder writes PCM here, then calls [write]. */
    val pcmBuffer: ByteBuffer = ByteBuffer.allocateDirect(64 * 1024).order(ByteOrder.nativeOrder())

    private class Chunk {
        val data = ByteArray(CHUNK_BYTES)
        var len = 0
        var dueUs = 0L
    }

    private val pool = ArrayBlockingQueue<Chunk>(POOL_SIZE).apply { repeat(POOL_SIZE) { offer(Chunk()) } }
    private val queue = ArrayBlockingQueue<Chunk>(POOL_SIZE)

    @Volatile private var gain = 1.0f
    @Volatile private var track: AudioTrack? = null
    @Volatile private var releaseRequested = false
    @Volatile private var flushRequested = false
    private var thread: Thread? = null

    /** Stats for the performance overlay. */
    @Volatile var lateDrops = 0L
        private set
    @Volatile var paddedMs = 0L
        private set

    /** Called on the native audio thread; never blocks. */
    fun write(bytes: Int, dueUs: Long) {
        if (bytes <= 0) return
        ensureThread()
        var offset = 0
        while (offset < bytes) {
            val c = pool.poll() ?: queue.poll() ?: return // pool exhausted: reuse the oldest block
            val n = minOf(CHUNK_BYTES, bytes - offset)
            pcmBuffer.position(offset)
            pcmBuffer.get(c.data, 0, n)
            c.len = n
            c.dueUs = if (offset == 0 || dueUs == 0L) dueUs else dueUs + offset / 4 * 1_000_000L / SAMPLE_RATE
            if (!queue.offer(c)) pool.offer(c)
            offset += n
        }
        pcmBuffer.clear()
    }

    fun setGain(g: Float) {
        gain = g.coerceIn(0f, 1f)
        track?.setVolume(gain)
    }

    fun flush() {
        drainQueue()
        flushRequested = true
    }

    fun release() {
        drainQueue()
        releaseRequested = true
    }

    private fun drainQueue() {
        while (true) {
            val c = queue.poll() ?: break
            pool.offer(c)
        }
    }

    @Synchronized
    private fun ensureThread() {
        if (thread?.isAlive == true) return
        thread = Thread({ loop() }, "FreeMirror-audio").apply {
            isDaemon = true
            start()
        }
    }

    // ------------------------------------------------------------------ audio thread

    private fun loop() {
        Process.setThreadPriority(Process.THREAD_PRIORITY_URGENT_AUDIO)
        val silence = ByteArray(4096)
        val ts = AudioTimestamp()
        var written = 0L // frames written to the current track

        while (true) {
            if (releaseRequested) {
                releaseRequested = false
                flushRequested = false
                closeTrack()
                written = 0
            }
            if (flushRequested) {
                flushRequested = false
                track?.let {
                    it.pause()
                    it.flush()
                    it.play()
                }
                written = 0
            }

            val c = queue.poll(100, TimeUnit.MILLISECONDS) ?: continue
            try {
                val t = track ?: openTrack()?.also { written = 0 } ?: continue
                if (releaseRequested || flushRequested) continue

                if (c.dueUs > 0) {
                    val err = heardAtUs(t, ts, written) - c.dueUs
                    if (err > LATE_US) {
                        lateDrops++ // behind schedule: skip this block to catch up
                        continue
                    }
                    if (err < -EARLY_US) {
                        // ahead of schedule (or the track ran dry): fill the gap with silence
                        var pad = ((-err) * SAMPLE_RATE / 1_000_000L).coerceAtMost(SAMPLE_RATE / 2L) * 4
                        paddedMs += (-err) / 1000
                        while (pad > 0 && !releaseRequested && !flushRequested) {
                            val n = minOf(pad, silence.size.toLong()).toInt()
                            val w = t.write(silence, 0, n, AudioTrack.WRITE_BLOCKING)
                            if (w <= 0) break
                            written += w / 4
                            pad -= w
                        }
                    }
                } else {
                    // No timestamp: simple jitter buffer capped at ~250 ms.
                    val queued = written - (t.playbackHeadPosition.toLong() and 0xFFFFFFFFL)
                    if (queued > SAMPLE_RATE / 4) {
                        lateDrops++
                        continue
                    }
                }
                val w = t.write(c.data, 0, c.len, AudioTrack.WRITE_BLOCKING)
                if (w > 0) written += w / 4
            } catch (e: Exception) {
                Log.w(TAG, "audio write failed, reopening", e)
                closeTrack()
                written = 0
            } finally {
                pool.offer(c)
            }
        }
    }

    /** When (System.nanoTime clock, us) the next frame written to [t] will actually be heard. */
    private fun heardAtUs(t: AudioTrack, ts: AudioTimestamp, written: Long): Long {
        val nowUs = System.nanoTime() / 1000
        if (t.getTimestamp(ts) && ts.framePosition > 0) {
            val ahead = written - ts.framePosition
            val at = ts.nanoTime / 1000 + ahead * 1_000_000L / SAMPLE_RATE
            return maxOf(at, nowUs)
        }
        val head = t.playbackHeadPosition.toLong() and 0xFFFFFFFFL
        return nowUs + maxOf(0L, written - head) * 1_000_000L / SAMPLE_RATE
    }

    private fun openTrack(): AudioTrack? {
        return try {
            val minBuf = AudioTrack.getMinBufferSize(
                SAMPLE_RATE, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT
            )
            // Room for the playout delay plus jitter; the schedule (not the buffer size) sets the latency.
            val size = maxOf(minBuf * 2, SAMPLE_RATE * 4 * 400 / 1000)
            val builder = AudioTrack.Builder()
                .setAudioAttributes(
                    AudioAttributes.Builder()
                        .setUsage(AudioAttributes.USAGE_MEDIA)
                        .setContentType(AudioAttributes.CONTENT_TYPE_MOVIE)
                        .build()
                )
                .setAudioFormat(
                    AudioFormat.Builder()
                        .setSampleRate(SAMPLE_RATE)
                        .setChannelMask(AudioFormat.CHANNEL_OUT_STEREO)
                        .setEncoding(AudioFormat.ENCODING_PCM_16BIT)
                        .build()
                )
                .setBufferSizeInBytes(size)
                .setTransferMode(AudioTrack.MODE_STREAM)
                .setSessionId(AudioManager.AUDIO_SESSION_ID_GENERATE)
            if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.O) {
                builder.setPerformanceMode(AudioTrack.PERFORMANCE_MODE_NONE)
            }
            val t = builder.build()
            t.setVolume(gain)
            t.play()
            track = t
            Log.i(TAG, "AudioTrack started, buffer ${t.bufferSizeInFrames} frames")
            t
        } catch (e: Exception) {
            Log.e(TAG, "AudioTrack creation failed", e)
            null
        }
    }

    private fun closeTrack() {
        val t = track ?: return
        track = null
        try {
            t.pause()
            t.flush()
            t.release()
        } catch (e: Exception) {
            Log.w(TAG, "release", e)
        }
    }

    companion object {
        private const val TAG = "FreeMirror.Audio"
        const val SAMPLE_RATE = 44100
        private const val CHUNK_BYTES = 8192
        private const val POOL_SIZE = 512          // ~5 s of AirPlay audio packets
        // Tolerance band: small changes of the playout delay are absorbed without any audible correction.
        private const val LATE_US = 70_000L        // > 70 ms behind -> skip a block
        private const val EARLY_US = 45_000L       // > 45 ms ahead -> pad with silence
    }
}
