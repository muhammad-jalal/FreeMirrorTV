package com.freemirror.tv.engine

import android.media.AudioAttributes
import android.media.AudioFormat
import android.media.AudioManager
import android.media.AudioTrack
import android.os.Build
import android.util.Log
import java.nio.ByteBuffer
import java.nio.ByteOrder

/**
 * Low-latency PCM output (44.1 kHz, stereo, 16-bit).
 *
 * Latency is actively capped: if more than [maxQueuedMs] of audio is waiting
 * in the AudioTrack (sender clock faster than the TV's DAC, or a network burst),
 * incoming packets are skipped until the queue drains. This keeps audio in step
 * with the real-time video instead of slowly drifting behind it.
 */
class AudioRenderer {

    /** Shared with native code: the decoder writes PCM here, then calls [write]. */
    val pcmBuffer: ByteBuffer = ByteBuffer.allocateDirect(64 * 1024).order(ByteOrder.nativeOrder())

    @Volatile private var track: AudioTrack? = null
    @Volatile private var gain = 1.0f
    private var framesWritten = 0L
    private val maxQueuedMs = 120
    private val lock = Any()

    /** Called on the native audio thread. */
    fun write(bytes: Int) {
        synchronized(lock) {
            val t = track ?: create() ?: return
            val maxQueued = SAMPLE_RATE * maxQueuedMs / 1000
            val head = t.playbackHeadPosition.toLong() and 0xFFFFFFFFL
            val queued = framesWritten - head
            if (queued > maxQueued) return // drop to stay real-time

            pcmBuffer.position(0)
            pcmBuffer.limit(bytes)
            val n = t.write(pcmBuffer, bytes, AudioTrack.WRITE_NON_BLOCKING)
            if (n > 0) framesWritten += n / 4
            pcmBuffer.clear()
        }
    }

    fun setGain(g: Float) {
        gain = g.coerceIn(0f, 1f)
        track?.setVolume(gain)
    }

    fun flush() {
        synchronized(lock) {
            track?.let {
                it.pause()
                it.flush()
                it.play()
            }
            framesWritten = 0
        }
    }

    fun release() {
        synchronized(lock) {
            track?.let {
                try {
                    it.pause()
                    it.flush()
                    it.release()
                } catch (e: Exception) {
                    Log.w(TAG, "release", e)
                }
            }
            track = null
            framesWritten = 0
        }
    }

    private fun create(): AudioTrack? {
        return try {
            val minBuf = AudioTrack.getMinBufferSize(
                SAMPLE_RATE, AudioFormat.CHANNEL_OUT_STEREO, AudioFormat.ENCODING_PCM_16BIT
            )
            val target = SAMPLE_RATE * 4 * 60 / 1000 // ~60 ms
            val size = maxOf(minBuf, target)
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
                builder.setPerformanceMode(AudioTrack.PERFORMANCE_MODE_LOW_LATENCY)
            }
            val t = builder.build()
            t.setVolume(gain)
            t.play()
            framesWritten = 0
            track = t
            Log.i(TAG, "AudioTrack started, buffer ${t.bufferSizeInFrames} frames")
            t
        } catch (e: Exception) {
            Log.e(TAG, "AudioTrack creation failed", e)
            null
        }
    }

    companion object {
        private const val TAG = "FreeMirror.Audio"
        const val SAMPLE_RATE = 44100
    }
}
