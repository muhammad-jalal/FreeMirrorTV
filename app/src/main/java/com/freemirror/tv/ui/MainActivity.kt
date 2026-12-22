package com.freemirror.tv.ui

import android.app.Activity
import android.app.AlertDialog
import android.graphics.Bitmap
import android.net.ConnectivityManager
import android.net.NetworkCapabilities
import android.os.Build
import android.os.Bundle
import android.os.Handler
import android.os.Looper
import android.os.SystemClock
import android.text.InputType
import android.view.KeyEvent
import android.view.LayoutInflater
import android.view.SurfaceHolder
import android.view.SurfaceView
import android.view.View
import android.view.ViewOutlineProvider
import android.view.WindowInsets
import android.view.WindowInsetsController
import android.widget.EditText
import android.widget.FrameLayout
import android.widget.ImageView
import android.widget.LinearLayout
import android.widget.TextView
import android.widget.Toast
import com.freemirror.tv.R
import com.freemirror.tv.engine.AirPlayReceiver
import com.freemirror.tv.engine.Prefs
import com.freemirror.tv.engine.Quality
import java.net.Inet4Address
import java.net.NetworkInterface

class MainActivity : Activity(), AirPlayReceiver.Listener, SurfaceHolder.Callback {

    private lateinit var receiver: AirPlayReceiver
    private val prefs get() = receiver.prefs
    private val ui = Handler(Looper.getMainLooper())

    private lateinit var videoFrame: AspectFrameLayout
    private lateinit var surface: SurfaceView
    private lateinit var home: View
    private lateinit var nowPlaying: View
    private lateinit var cover: ImageView
    private lateinit var npTitle: TextView
    private lateinit var npArtist: TextView
    private lateinit var npAlbum: TextView
    private lateinit var statusText: TextView
    private lateinit var statusDot: View
    private lateinit var deviceName: TextView
    private lateinit var networkInfo: TextView
    private lateinit var qualityInfo: TextView
    private lateinit var step3: TextView
    private lateinit var btnSettings: TextView
    private lateinit var paused: TextView
    private lateinit var stats: TextView
    private lateinit var banner: TextView
    private lateinit var pinOverlay: View
    private lateinit var pinCode: TextView
    private lateinit var settingsScrim: FrameLayout
    private lateinit var settingsList: LinearLayout

    private var musicActive = false
    private var lastBackPress = 0L
    private var lastStats: LongArray? = null
    private var lastStatsTime = 0L

    // ------------------------------------------------------------------ lifecycle

    override fun onCreate(savedInstanceState: Bundle?) {
        super.onCreate(savedInstanceState)
        setContentView(R.layout.activity_main)
        receiver = AirPlayReceiver.get(this)
        bindViews()
        surface.holder.addCallback(this)
        btnSettings.setOnClickListener { openSettings() }
        settingsScrim.setOnClickListener { closeSettings() }
        cover.outlineProvider = ViewOutlineProvider.BACKGROUND
        cover.clipToOutline = true
        setupSteps()
        refreshHome()
    }

    override fun onStart() {
        super.onStart()
        receiver.listener = this
        receiver.start()
        statusText.setText(R.string.status_starting)
        goImmersive()
    }

    override fun onResume() {
        super.onResume()
        btnSettings.requestFocus()
        refreshHome()
    }

    override fun onStop() {
        super.onStop()
        // Stop advertising when the app is not on screen, so devices don't see a receiver that can't show video.
        receiver.listener = null
        receiver.stop()
        ui.removeCallbacksAndMessages(null)
    }

    override fun onWindowFocusChanged(hasFocus: Boolean) {
        super.onWindowFocusChanged(hasFocus)
        if (hasFocus) goImmersive()
    }

    // ------------------------------------------------------------------ surface

    override fun surfaceCreated(holder: SurfaceHolder) = receiver.setSurface(holder.surface)
    override fun surfaceChanged(holder: SurfaceHolder, format: Int, width: Int, height: Int) =
        receiver.setSurface(holder.surface)
    override fun surfaceDestroyed(holder: SurfaceHolder) = receiver.setSurface(null)

    // ------------------------------------------------------------------ receiver events

    override fun onReady(name: String, port: Int) {
        statusText.setText(R.string.status_ready)
        statusText.setTextColor(getColor(R.color.ok))
        statusDot.setBackgroundResource(R.drawable.dot)
        refreshHome()
    }

    override fun onError(message: String) {
        statusText.setText(R.string.status_error)
        statusText.setTextColor(getColor(R.color.warn))
        showBanner(message, 8000)
    }

    override fun onClientConnecting(name: String, model: String) {
        val who = name.ifBlank { model.ifBlank { "device" } }
        showBanner(getString(R.string.connecting_fmt, who), 3500)
    }

    override fun onMirroringChanged(active: Boolean) {
        if (active) {
            musicActive = false
            closeSettings()
        } else {
            paused.visibility = View.GONE
        }
        updateScreens()
        scheduleStats()
    }

    override fun onVideoSize(width: Int, height: Int) = videoFrame.setAspect(width, height)

    override fun onPin(pin: String?) {
        if (pin.isNullOrBlank()) {
            pinOverlay.visibility = View.GONE
        } else {
            pinCode.text = pin
            pinOverlay.visibility = View.VISIBLE
            ui.postDelayed({ pinOverlay.visibility = View.GONE }, 60_000)
        }
    }

    override fun onPaused(paused: Boolean) {
        this.paused.visibility = if (paused && receiver.mirroring) View.VISIBLE else View.GONE
    }

    override fun onAudioSession(isMusic: Boolean) {
        musicActive = isMusic && !receiver.mirroring
        if (musicActive) {
            npTitle.text = ""
            npArtist.text = ""
            npAlbum.text = ""
            cover.setImageResource(R.drawable.ic_logo)
        }
        updateScreens()
    }

    override fun onMetadata(title: String, artist: String, album: String) {
        npTitle.text = title
        npArtist.text = artist
        npAlbum.text = album
    }

    override fun onCoverArt(bitmap: Bitmap?) {
        if (bitmap != null) cover.setImageBitmap(bitmap) else cover.setImageResource(R.drawable.ic_logo)
    }

    override fun onDisconnected() {
        musicActive = false
        pinOverlay.visibility = View.GONE
        paused.visibility = View.GONE
        updateScreens()
    }

    // ------------------------------------------------------------------ screens

    private fun updateScreens() {
        val mirroring = receiver.mirroring
        home.visibility = if (!mirroring && !musicActive) View.VISIBLE else View.GONE
        nowPlaying.visibility = if (!mirroring && musicActive) View.VISIBLE else View.GONE
        stats.visibility = if (mirroring && prefs.showStats) View.VISIBLE else View.GONE
        if (home.visibility == View.VISIBLE && settingsScrim.visibility != View.VISIBLE) btnSettings.requestFocus()
    }

    private fun refreshHome() {
        val name = prefs.deviceName
        deviceName.text = name
        step3.text = getString(R.string.step3_fmt, name)
        networkInfo.text = networkDescription()
        val q = prefs.quality
        val latency = getString(if (prefs.lowLatency) R.string.mode_fast else R.string.mode_smooth)
        qualityInfo.text = "${q.label}  ·  $latency"
    }

    private fun setupSteps() {
        val s1 = findViewById<View>(R.id.step1)
        val s2 = findViewById<View>(R.id.step2)
        val s3 = findViewById<View>(R.id.step3)
        s1.findViewById<TextView>(R.id.num).text = "1"
        s1.findViewById<TextView>(R.id.text).setText(R.string.step1)
        s2.findViewById<TextView>(R.id.num).text = "2"
        s2.findViewById<TextView>(R.id.text).setText(R.string.step2)
        s3.findViewById<TextView>(R.id.num).text = "3"
        step3 = s3.findViewById(R.id.text)
    }

    private fun networkDescription(): String {
        val ip = runCatching {
            NetworkInterface.getNetworkInterfaces().toList()
                .filter { it.isUp && !it.isLoopback }
                .flatMap { it.inetAddresses.toList() }
                .firstOrNull { it is Inet4Address && !it.isLoopbackAddress }?.hostAddress
        }.getOrNull()
        val cm = getSystemService(ConnectivityManager::class.java)
        val caps = cm?.getNetworkCapabilities(cm.activeNetwork)
        val type = when {
            caps == null -> "No network"
            caps.hasTransport(NetworkCapabilities.TRANSPORT_ETHERNET) -> "Ethernet"
            caps.hasTransport(NetworkCapabilities.TRANSPORT_WIFI) -> "Wi-Fi"
            else -> "Network"
        }
        return if (ip != null) "$type  ·  $ip" else type
    }

    private fun showBanner(text: String, durationMs: Long) {
        banner.text = text
        banner.visibility = View.VISIBLE
        banner.removeCallbacks(hideBanner)
        banner.postDelayed(hideBanner, durationMs)
    }

    private val hideBanner = Runnable { banner.visibility = View.GONE }

    // ------------------------------------------------------------------ stats overlay

    private val statsTick = object : Runnable {
        override fun run() {
            if (!receiver.mirroring || !prefs.showStats) {
                stats.visibility = View.GONE
                return
            }
            val s = receiver.stats()
            val now = SystemClock.elapsedRealtime()
            val prev = lastStats
            if (s != null && prev != null && now > lastStatsTime) {
                val dt = (now - lastStatsTime) / 1000.0
                val fps = (s[1] - prev[1]) / dt
                val mbps = (s[4] - prev[4]) * 8 / dt / 1_000_000
                val codec = if (s[7] == 1L) "H.265" else "H.264"
                val (audioDrops, audioPadMs) = receiver.audioStats()
                val mode = getString(if (prefs.lowLatency) R.string.mode_fast else R.string.mode_smooth)
                stats.text = String.format(
                    "%s  %dx%d  ·  %s\n%.0f fps  ·  %.1f Mbit/s\ndelay %d ms  (buffer %d ms)\nvideo skipped %d  ·  dropped %d\naudio skipped %d  ·  gaps %d ms",
                    codec, s[5], s[6], mode, fps, mbps, s[9] / 1000, s.getOrElse(10) { 0L } / 1000,
                    s[2], s[3], audioDrops, audioPadMs
                )
                stats.visibility = View.VISIBLE
            }
            lastStats = s
            lastStatsTime = now
            ui.postDelayed(this, 1000)
        }
    }

    private fun scheduleStats() {
        ui.removeCallbacks(statsTick)
        lastStats = null
        if (receiver.mirroring && prefs.showStats) ui.post(statsTick) else stats.visibility = View.GONE
    }

    // ------------------------------------------------------------------ settings

    private fun openSettings() {
        buildSettings(0)
        settingsScrim.visibility = View.VISIBLE
    }

    private fun closeSettings() {
        if (settingsScrim.visibility != View.VISIBLE) return
        settingsScrim.visibility = View.GONE
        btnSettings.requestFocus()
    }

    private fun onOff(b: Boolean) = getString(if (b) R.string.on else R.string.off)

    private fun buildSettings(focusIndex: Int) {
        while (settingsList.childCount > 1) settingsList.removeViewAt(1)
        val rows = ArrayList<View>()
        rows += addRow(getString(R.string.setting_name), null, prefs.deviceName) { editName() }
        rows += addRow(getString(R.string.setting_quality), null, prefs.quality.label) {
            val all = Quality.values()
            var next = all[(prefs.quality.ordinal + 1) % all.size]
            if (next.h265 && !Prefs.hevcDecoderAvailable()) {
                Toast.makeText(this, R.string.hevc_unavailable, Toast.LENGTH_LONG).show()
                next = all[(next.ordinal + 1) % all.size]
            }
            prefs.quality = next
            receiver.restart()
            refreshHome()
            buildSettings(1)
        }
        rows += addRow(
            getString(R.string.setting_latency), getString(R.string.setting_latency_desc),
            getString(if (prefs.lowLatency) R.string.mode_fast else R.string.mode_smooth)
        ) {
            receiver.setLowLatency(!prefs.lowLatency)
            refreshHome()
            buildSettings(2)
        }
        rows += addRow(getString(R.string.setting_pin), getString(R.string.setting_pin_desc), onOff(prefs.requirePin)) {
            prefs.requirePin = !prefs.requirePin
            receiver.restart()
            buildSettings(3)
        }
        rows += addRow(getString(R.string.setting_stats), getString(R.string.setting_stats_desc), onOff(prefs.showStats)) {
            prefs.showStats = !prefs.showStats
            scheduleStats()
            buildSettings(4)
        }
        rows += addRow(getString(R.string.setting_about), null, "") {
            AlertDialog.Builder(this, R.style.Dialog_FreeMirror)
                .setTitle(R.string.app_name)
                .setMessage(getString(R.string.about_text))
                .setPositiveButton(R.string.done, null)
                .show()
        }
        rows.getOrNull(focusIndex)?.requestFocus()
    }

    private fun addRow(title: String, desc: String?, value: String, onClick: () -> Unit): View {
        val row = LayoutInflater.from(this).inflate(R.layout.item_setting, settingsList, false)
        row.findViewById<TextView>(R.id.title).text = title
        row.findViewById<TextView>(R.id.value).text = value
        row.findViewById<TextView>(R.id.desc).apply {
            if (desc != null) {
                text = desc
                visibility = View.VISIBLE
            }
        }
        row.setOnClickListener { onClick() }
        settingsList.addView(row)
        return row
    }

    private fun editName() {
        val input = EditText(this).apply {
            setText(prefs.deviceName)
            setSelection(text.length)
            inputType = InputType.TYPE_CLASS_TEXT or InputType.TYPE_TEXT_FLAG_CAP_WORDS
            setSingleLine()
        }
        val pad = (24 * resources.displayMetrics.density).toInt()
        val wrap = FrameLayout(this).apply {
            setPadding(pad, pad / 2, pad, 0)
            addView(input)
        }
        AlertDialog.Builder(this, R.style.Dialog_FreeMirror)
            .setTitle(R.string.setting_name)
            .setView(wrap)
            .setPositiveButton(R.string.save) { _, _ ->
                val v = input.text.toString().replace(Regex("[\\r\\n]"), " ").trim()
                if (v.isNotEmpty() && v != prefs.deviceName) {
                    prefs.deviceName = v
                    receiver.restart()
                    refreshHome()
                }
                buildSettings(0)
            }
            .setNegativeButton(R.string.cancel, null)
            .show()
    }

    // ------------------------------------------------------------------ remote control

    override fun onKeyDown(keyCode: Int, event: KeyEvent): Boolean {
        when (keyCode) {
            KeyEvent.KEYCODE_MENU, KeyEvent.KEYCODE_INFO, KeyEvent.KEYCODE_SETTINGS -> {
                if (receiver.mirroring) {
                    prefs.showStats = !prefs.showStats
                    scheduleStats()
                } else if (settingsScrim.visibility == View.VISIBLE) closeSettings() else openSettings()
                return true
            }
        }
        return super.onKeyDown(keyCode, event)
    }

    @Deprecated("Deprecated in Java")
    override fun onBackPressed() {
        when {
            settingsScrim.visibility == View.VISIBLE -> closeSettings()
            receiver.mirroring || musicActive -> {
                val now = SystemClock.elapsedRealtime()
                if (now - lastBackPress < 2500) {
                    receiver.disconnectClient()
                    banner.visibility = View.GONE
                } else {
                    showBanner(getString(R.string.press_back_again), 2500)
                }
                lastBackPress = now
            }
            else -> @Suppress("DEPRECATION") super.onBackPressed()
        }
    }

    // ------------------------------------------------------------------ helpers

    private fun bindViews() {
        videoFrame = findViewById(R.id.video_frame)
        surface = findViewById(R.id.surface)
        home = findViewById(R.id.home)
        nowPlaying = findViewById(R.id.now_playing)
        cover = findViewById(R.id.cover)
        npTitle = findViewById(R.id.np_title)
        npArtist = findViewById(R.id.np_artist)
        npAlbum = findViewById(R.id.np_album)
        statusText = findViewById(R.id.status_text)
        statusDot = findViewById(R.id.status_dot)
        deviceName = findViewById(R.id.device_name)
        networkInfo = findViewById(R.id.network_info)
        qualityInfo = findViewById(R.id.quality_info)
        btnSettings = findViewById(R.id.btn_settings)
        paused = findViewById(R.id.paused)
        stats = findViewById(R.id.stats)
        banner = findViewById(R.id.banner)
        pinOverlay = findViewById(R.id.pin_overlay)
        pinCode = findViewById(R.id.pin_code)
        settingsScrim = findViewById(R.id.settings_scrim)
        settingsList = findViewById(R.id.settings_list)
    }

    @Suppress("DEPRECATION")
    private fun goImmersive() {
        if (Build.VERSION.SDK_INT >= Build.VERSION_CODES.R) {
            window.setDecorFitsSystemWindows(false)
            window.insetsController?.let {
                it.hide(WindowInsets.Type.systemBars())
                it.systemBarsBehavior = WindowInsetsController.BEHAVIOR_SHOW_TRANSIENT_BARS_BY_SWIPE
            }
        } else {
            window.decorView.systemUiVisibility = (View.SYSTEM_UI_FLAG_FULLSCREEN
                or View.SYSTEM_UI_FLAG_HIDE_NAVIGATION
                or View.SYSTEM_UI_FLAG_IMMERSIVE_STICKY
                or View.SYSTEM_UI_FLAG_LAYOUT_FULLSCREEN
                or View.SYSTEM_UI_FLAG_LAYOUT_HIDE_NAVIGATION
                or View.SYSTEM_UI_FLAG_LAYOUT_STABLE)
        }
    }
}
