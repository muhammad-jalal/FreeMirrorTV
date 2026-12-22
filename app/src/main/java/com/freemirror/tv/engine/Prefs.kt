package com.freemirror.tv.engine

import android.content.Context
import android.media.MediaCodecList
import android.os.Build
import android.provider.Settings
import java.security.SecureRandom

enum class Quality(val label: String, val width: Int, val height: Int, val fps: Int, val h265: Boolean) {
    HD_60("1080p · 60 fps", 1920, 1080, 60, false),
    HD_30("1080p · 30 fps (weak Wi-Fi)", 1920, 1080, 30, false),
    HD720_60("720p · 60 fps (older TVs)", 1280, 720, 60, false),
    UHD_60("4K · 60 fps (H.265)", 3840, 2160, 60, true);
}

class Prefs(context: Context) {
    private val ctx = context.applicationContext
    private val sp = ctx.getSharedPreferences("freemirror", Context.MODE_PRIVATE)

    var deviceName: String
        get() = sp.getString("name", null)?.takeIf { it.isNotBlank() } ?: defaultName()
        set(v) = sp.edit().putString("name", v.trim().take(48)).apply()

    var quality: Quality
        get() = runCatching { Quality.valueOf(sp.getString("quality", Quality.HD_60.name)!!) }
            .getOrDefault(Quality.HD_60)
        set(v) = sp.edit().putString("quality", v.name).apply()

    /** false = Smooth mode (default: synced, absorbs Wi-Fi jitter); true = Fastest mode (games, presentations). */
    var lowLatency: Boolean
        get() = sp.getBoolean("low_latency_v2", false)
        set(v) = sp.edit().putBoolean("low_latency_v2", v).apply()

    var requirePin: Boolean
        get() = sp.getBoolean("pin", false)
        set(v) = sp.edit().putBoolean("pin", v).apply()

    var showStats: Boolean
        get() = sp.getBoolean("stats", false)
        set(v) = sp.edit().putBoolean("stats", v).apply()

    /** Stable, random, locally-administered MAC-style ID (Android hides the real MAC). */
    val deviceId: String
        get() {
            sp.getString("device_id", null)?.let { return it }
            val b = ByteArray(6).also { SecureRandom().nextBytes(it) }
            b[0] = ((b[0].toInt() and 0xFE) or 0x02).toByte()
            val id = b.joinToString(":") { "%02X".format(it.toInt() and 0xFF) }
            sp.edit().putString("device_id", id).apply()
            return id
        }

    /** Pairing key file: keeps the same identity so Apple devices remember this TV. */
    val keyFile: String get() = ctx.filesDir.resolve("airplay_key.pem").absolutePath

    private fun defaultName(): String {
        val sys = runCatching { Settings.Global.getString(ctx.contentResolver, "device_name") }.getOrNull()
        return sys?.takeIf { it.isNotBlank() } ?: "${Build.MODEL} (FreeMirror)"
    }

    companion object {
        fun hevcDecoderAvailable(): Boolean = runCatching {
            MediaCodecList(MediaCodecList.REGULAR_CODECS).codecInfos.any { info ->
                !info.isEncoder && info.supportedTypes.any { it.equals("video/hevc", true) } &&
                    !info.name.startsWith("OMX.google.") && !info.name.startsWith("c2.android.")
            }
        }.getOrDefault(false)
    }
}
