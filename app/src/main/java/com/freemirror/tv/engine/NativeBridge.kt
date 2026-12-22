package com.freemirror.tv.engine

import android.view.Surface
import java.nio.ByteBuffer

/**
 * JNI surface of the native AirPlay engine (libfreemirror.so).
 * All `on*` methods are invoked from native threads; they must never block.
 */
object NativeBridge {

    const val EV_CLIENT_CONNECTING = 1
    const val EV_MIRROR_STARTED = 2
    const val EV_MIRROR_STOPPED = 3
    const val EV_VIDEO_SIZE = 4
    const val EV_CONNECTION_RESET = 5
    const val EV_SHOW_PIN = 6
    const val EV_PAUSED = 7
    const val EV_RESUMED = 8
    const val EV_ALL_DISCONNECTED = 9
    const val EV_AUDIO_FORMAT = 10
    const val EV_METADATA = 11
    const val EV_COVER_CLEAR = 12
    const val EV_CONNECTIONS = 13

    interface Callbacks {
        fun onEvent(type: Int, a: Int, b: Int, text: String?)
        fun onPcm(bytes: Int, dueUs: Long)
        fun onVolume(gain: Float)
        fun onCoverArt(jpeg: ByteArray)
        fun onMdnsRegister(id: Int, name: String, type: String, port: Int, txt: ByteArray): Boolean
        fun onMdnsUnregister(id: Int)
    }

    @Volatile
    var callbacks: Callbacks? = null

    val loaded: Boolean = try {
        // Only present in builds that use the prefab (shared) OpenSSL fallback.
        for (dep in arrayOf("c++_shared", "crypto")) {
            try { System.loadLibrary(dep) } catch (_: UnsatisfiedLinkError) { }
        }
        System.loadLibrary("freemirror")
        true
    } catch (t: Throwable) {
        android.util.Log.e("FreeMirror", "native library failed to load", t)
        false
    }

    @JvmStatic external fun nativeInit(): Boolean
    @JvmStatic external fun nativeSetPcmBuffer(buffer: ByteBuffer?)
    @JvmStatic external fun nativeStart(
        name: String, deviceId: String, keyFile: String,
        width: Int, height: Int, fps: Int,
        h265: Boolean, pin: Boolean, lowLatency: Boolean
    ): Int
    @JvmStatic external fun nativeStop()
    @JvmStatic external fun nativeResetConnections()
    @JvmStatic external fun nativeSetSurface(surface: Surface?)
    @JvmStatic external fun nativeSetLowLatency(enabled: Boolean)
    @JvmStatic external fun nativeGetStats(): LongArray?

    // ---- called from native code ----

    @JvmStatic
    fun onNativeEvent(type: Int, a: Int, b: Int, text: String?) {
        callbacks?.onEvent(type, a, b, text)
    }

    @JvmStatic
    fun onNativePcm(bytes: Int, dueUs: Long) {
        callbacks?.onPcm(bytes, dueUs)
    }

    @JvmStatic
    fun onNativeVolume(gain: Float) {
        callbacks?.onVolume(gain)
    }

    @JvmStatic
    fun onNativeCoverArt(jpeg: ByteArray) {
        callbacks?.onCoverArt(jpeg)
    }

    @JvmStatic
    fun onMdnsRegister(id: Int, name: String, type: String, port: Int, txt: ByteArray): Boolean =
        callbacks?.onMdnsRegister(id, name, type, port, txt) ?: false

    @JvmStatic
    fun onMdnsUnregister(id: Int) {
        callbacks?.onMdnsUnregister(id)
    }
}
