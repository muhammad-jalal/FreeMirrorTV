package com.freemirror.tv.engine

import android.content.Context
import android.graphics.Bitmap
import android.graphics.BitmapFactory
import android.net.wifi.WifiManager
import android.os.Build
import android.os.Handler
import android.os.HandlerThread
import android.os.Looper
import android.util.Log
import android.view.Surface

/**
 * App-wide AirPlay receiver: owns the native engine, mDNS advertising, audio
 * output and the Wi-Fi locks that keep the radio out of power-save (a major
 * source of mirroring stutter on TV boxes).
 */
class AirPlayReceiver private constructor(context: Context) : NativeBridge.Callbacks {

    interface Listener {
        fun onReady(name: String, port: Int) {}
        fun onError(message: String) {}
        fun onClientConnecting(name: String, model: String) {}
        fun onMirroringChanged(active: Boolean) {}
        fun onVideoSize(width: Int, height: Int) {}
        fun onPin(pin: String?) {}
        fun onPaused(paused: Boolean) {}
        fun onAudioSession(isMusic: Boolean) {}
        fun onMetadata(title: String, artist: String, album: String) {}
        fun onCoverArt(bitmap: Bitmap?) {}
        fun onDisconnected() {}
    }

    private val app = context.applicationContext
    val prefs = Prefs(app)
    private val advertiser = MdnsAdvertiser(app)
    private val audio = AudioRenderer()
    private val main = Handler(Looper.getMainLooper())
    private val worker: Handler = HandlerThread("airplay-control").let { it.start(); Handler(it.looper) }

    @Volatile var listener: Listener? = null
    @Volatile var running = false
        private set
    @Volatile var port = 0
        private set
    @Volatile var mirroring = false
        private set

    private var wifiLock: WifiManager.WifiLock? = null
    private var multicastLock: WifiManager.MulticastLock? = null

    init {
        NativeBridge.callbacks = this
        if (NativeBridge.loaded) NativeBridge.nativeInit()
    }

    // ------------------------------------------------------------------ control

    fun start() = worker.post { startInternal() }

    fun stop() = worker.post { stopInternal() }

    fun restart() = worker.post {
        stopInternal()
        startInternal()
    }

    /** Disconnect the current sender (BACK on the remote while mirroring). */
    fun disconnectClient() = worker.post {
        if (running) NativeBridge.nativeResetConnections()
        audio.release()
        main.post {
            mirroring = false
            listener?.onMirroringChanged(false)
            listener?.onDisconnected()
        }
    }

    fun setSurface(surface: Surface?) {
        if (NativeBridge.loaded) NativeBridge.nativeSetSurface(surface)
    }

    fun setLowLatency(enabled: Boolean) {
        prefs.lowLatency = enabled
        if (NativeBridge.loaded) NativeBridge.nativeSetLowLatency(enabled)
    }

    fun stats(): LongArray? = if (NativeBridge.loaded && running) NativeBridge.nativeGetStats() else null

    /** Audio blocks skipped to catch up, and total silence inserted (ms). */
    fun audioStats(): Pair<Long, Long> = audio.lateDrops to audio.paddedMs

    private fun startInternal() {
        if (running) return
        if (!NativeBridge.loaded) {
            main.post { listener?.onError("This device's CPU is not supported (native library missing).") }
            return
        }
        acquireLocks()
        NativeBridge.nativeSetPcmBuffer(audio.pcmBuffer)
        val q = prefs.quality.let { if (it.h265 && !Prefs.hevcDecoderAvailable()) Quality.HD_60 else it }
        val name = prefs.deviceName
        val rc = NativeBridge.nativeStart(
            name, prefs.deviceId, prefs.keyFile,
            q.width, q.height, q.fps, q.h265, prefs.requirePin, prefs.lowLatency
        )
        if (rc > 0) {
            running = true
            port = rc
            Log.i(TAG, "receiver started: $name on port $rc (${q.label})")
            main.post { listener?.onReady(name, rc) }
        } else {
            releaseLocks()
            Log.e(TAG, "receiver failed to start: $rc")
            main.post { listener?.onError("Could not start the AirPlay receiver (error $rc). Check your network connection.") }
        }
    }

    private fun stopInternal() {
        if (!running) return
        NativeBridge.nativeStop()
        advertiser.unregisterAll()
        audio.release()
        releaseLocks()
        running = false
        port = 0
        main.post {
            if (mirroring) {
                mirroring = false
                listener?.onMirroringChanged(false)
            }
        }
    }

    @Suppress("DEPRECATION")
    private fun acquireLocks() {
        val wm = app.getSystemService(Context.WIFI_SERVICE) as? WifiManager ?: return
        if (wifiLock == null) {
            val mode = if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.Q)
                WifiManager.WIFI_MODE_FULL_LOW_LATENCY else WifiManager.WIFI_MODE_FULL_HIGH_PERF
            wifiLock = wm.createWifiLock(mode, "FreeMirror:wifi").apply { setReferenceCounted(false) }
        }
        if (multicastLock == null) {
            multicastLock = wm.createMulticastLock("FreeMirror:mdns").apply { setReferenceCounted(false) }
        }
        runCatching { wifiLock?.acquire() }
        runCatching { multicastLock?.acquire() }
    }

    private fun releaseLocks() {
        runCatching { if (wifiLock?.isHeld == true) wifiLock?.release() }
        runCatching { if (multicastLock?.isHeld == true) multicastLock?.release() }
    }

    // ------------------------------------------------------------------ native callbacks

    override fun onEvent(type: Int, a: Int, b: Int, text: String?) {
        when (type) {
            NativeBridge.EV_CLIENT_CONNECTING -> {
                val parts = (text ?: "").split('\n')
                main.post { listener?.onClientConnecting(parts.getOrElse(0) { "" }, parts.getOrElse(1) { "" }) }
            }
            NativeBridge.EV_MIRROR_STARTED -> main.post {
                mirroring = true
                listener?.onPin(null)
                listener?.onMirroringChanged(true)
            }
            NativeBridge.EV_MIRROR_STOPPED -> main.post {
                if (mirroring) {
                    mirroring = false
                    listener?.onMirroringChanged(false)
                }
            }
            NativeBridge.EV_VIDEO_SIZE -> main.post { listener?.onVideoSize(a, b) }
            NativeBridge.EV_CONNECTION_RESET -> worker.post {
                // Lost the sender (Wi-Fi drop / phone locked): clean up and listen again.
                if (running) NativeBridge.nativeResetConnections()
                audio.release()
                main.post {
                    mirroring = false
                    listener?.onMirroringChanged(false)
                    listener?.onDisconnected()
                }
            }
            NativeBridge.EV_SHOW_PIN -> main.post { listener?.onPin(text) }
            NativeBridge.EV_PAUSED -> main.post { listener?.onPaused(true) }
            NativeBridge.EV_RESUMED -> main.post { listener?.onPaused(false) }
            NativeBridge.EV_ALL_DISCONNECTED -> {
                audio.release()
                main.post {
                    mirroring = false
                    listener?.onMirroringChanged(false)
                    listener?.onDisconnected()
                }
            }
            NativeBridge.EV_AUDIO_FORMAT -> {
                audio.release()
                main.post { listener?.onAudioSession(isMusic = (a == 2)) }
            }
            NativeBridge.EV_METADATA -> {
                val p = (text ?: "").split('\n')
                main.post { listener?.onMetadata(p.getOrElse(0) { "" }, p.getOrElse(1) { "" }, p.getOrElse(2) { "" }) }
            }
            NativeBridge.EV_COVER_CLEAR -> main.post { listener?.onCoverArt(null) }
            NativeBridge.EV_CONNECTIONS -> Unit
        }
    }

    override fun onPcm(bytes: Int, dueUs: Long) = audio.write(bytes, dueUs)

    override fun onVolume(gain: Float) = audio.setGain(gain)

    override fun onCoverArt(jpeg: ByteArray) {
        val bmp = runCatching { BitmapFactory.decodeByteArray(jpeg, 0, jpeg.size) }.getOrNull()
        main.post { listener?.onCoverArt(bmp) }
    }

    override fun onMdnsRegister(id: Int, name: String, type: String, port: Int, txt: ByteArray): Boolean =
        advertiser.register(id, name, type, port, txt)

    override fun onMdnsUnregister(id: Int) = advertiser.unregister(id)

    companion object {
        private const val TAG = "FreeMirror"

        @Volatile private var instance: AirPlayReceiver? = null

        fun get(context: Context): AirPlayReceiver =
            instance ?: synchronized(this) {
                instance ?: AirPlayReceiver(context).also { instance = it }
            }
    }
}
