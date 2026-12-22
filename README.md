# FreeMirror TV

**Free, open-source AirPlay screen mirroring receiver for Android TV.**
Mirror your iPhone, iPad or Mac to any Android TV, Google TV, or Android TV box. No ads, no watermark, no time limit, no account.

## Features

- **Screen mirroring** from iPhone, iPad and Mac (iOS/iPadOS/macOS Control Center → Screen Mirroring).
- **Audio** in sync with the picture (AAC-ELD), plus **AirPlay music** (ALAC) with a "Now playing" screen showing cover art, title, artist and album.
- **Built for low lag:**
  - Video is decoded natively in C with the TV's hardware decoder. It goes straight from the network to the decoder, with no Java hop and no frame buffering.
  - Every known low-latency decoder switch is turned on: Android 11 `KEY_LOW_LATENCY`, plus vendor modes for Amlogic, MediaTek, Qualcomm, HiSilicon and Exynos. The decoder also runs at realtime priority and max clock. On chips that reject a setting, the app falls back step by step.
  - **Smooth mode** (default) plays audio and video on the sender's timestamps, with a playout buffer that adapts to your Wi-Fi: as small as possible (typically 100–250 ms), larger only while the network is bursty. Picture and sound stay in sync, and stalls are absorbed instead of turning into pauses.
  - **Fastest mode** (for games and presentations) shows each frame the instant it's decoded.
  - Delay never builds up: after a Wi-Fi stall the app catches up automatically, and the buffer can't grow past about 350 ms of jitter.
  - The app holds a Wi-Fi low-latency/high-performance lock, which stops the power-saving stutter common on TV boxes.
- **4K / H.265** on TVs with a hardware HEVC decoder.
- Automatic letterboxing for portrait and landscape, and rotation without reconnecting.
- Optional **on-screen PIN** for the first connection.
- **Performance overlay**: frame rate, bitrate and decode latency. Press MENU/INFO on the remote while mirroring.
- Remembers its pairing identity, so your devices recognise the TV every time.
- Designed for the TV remote (D-pad). Runs on Android 7.0+ (API 24) on ARM 32/64-bit and x86_64.

## Get the APK (free, no tools needed)

The project includes a GitHub Actions workflow that builds a ready-to-install APK on GitHub's servers:

1. Create a new **GitHub repository** and push this folder to it (or upload the files from the web UI).
2. Open the **Actions** tab. The *Build APK* workflow runs automatically (about 5–8 minutes).
3. Open the finished run and download **FreeMirrorTV-apk** from *Artifacts*. It contains `FreeMirrorTV.apk`.
4. *Optional:* push a tag such as `v1.0.0` and the APK is also attached to a GitHub Release.

### Or build locally

1. Install the Android SDK with **NDK 27.0.12077973** and **CMake 3.22.1** (Android Studio → SDK Manager → SDK Tools).
2. *Recommended:* build a static OpenSSL once (Linux/macOS, about 3 minutes):
   `ANDROID_NDK_ROOT=$ANDROID_SDK_ROOT/ndk/27.0.12077973 scripts/build-openssl-android.sh`
   If you skip this step, the build uses Google's prebuilt OpenSSL package instead.
3. Build the APK:
   - **Android Studio:** open the folder, then *Build → Build APK(s)* on the **release** variant.
   - **Command line:** `./gradlew assembleRelease`. The output is `app/build/outputs/apk/release/app-release.apk`.

Release builds are signed with the debug key by default, so they install right away. To sign with your own key, set `FM_KEYSTORE_FILE`, `FM_KEYSTORE_PASSWORD`, `FM_KEY_ALIAS` and `FM_KEY_PASSWORD`.

> Always install the **release** build. Debug builds have unoptimized code paths and more lag.

## Install on your TV

- **Downloader app** (Google TV / Fire TV): upload the APK somewhere (Google Drive, GitHub Release link) and open the link in Downloader.
- **Send Files to TV** app, or a USB stick with a file manager.
- **adb**: `adb connect <tv-ip>` then `adb install FreeMirrorTV.apk`.

Allow *Install unknown apps* for the app you use to install it.

## Use it

1. Open **FreeMirror TV** on the TV. The home screen shows the TV's AirPlay name and IP address.
2. Make sure the iPhone/iPad/Mac is on the **same network**.
3. **iPhone/iPad:** Control Center → **Screen Mirroring** → pick the TV.
   **Mac:** Control Center → **Screen Mirroring** → pick the TV.
4. To stop: stop mirroring on the device, or press **BACK twice** on the TV remote.

Settings (the button on the home screen, or MENU on the remote): TV name, video quality (1080p60 / 1080p30 / 720p60 / 4K H.265), playback mode (Smooth / Fastest), PIN, performance overlay.

## Tips for the lowest lag

- **Ethernet** for the TV is best. Otherwise use **5 GHz Wi-Fi** close to the router.
- For videos and music keep **Smooth** playback mode (the default). Use **Fastest** only for games or presentations.
- On weak Wi-Fi, choose **1080p · 30 fps**. Lower bitrate means fewer retransmissions and less delay.
- Disable the TV's own picture "motion smoothing" / MEMC, and use the TV's **Game mode** if it has one. The TV's own processing adds lag that no app can remove.

## Troubleshooting

| Problem | Fix |
|---|---|
| TV doesn't appear in Screen Mirroring | Same network for both? Turn off "AP/client isolation" or "guest network" on the router. Some mesh systems block mDNS between bands: try connecting both to the same band. Restart the app. |
| Connects, then black screen | Some apps (Netflix, Disney+, Apple TV+ and others) block mirroring on purpose (DRM). This is decided by the iPhone, not the TV. |
| Choppy / delayed | See *Tips for the lowest lag*. Check the performance overlay: "delay" is the time from the iPhone to the screen and "buffer" is how much jitter the app is absorbing. A buffer that stays above 300 ms means bursty Wi-Fi. A rising "dropped" count means the decoder can't keep up, so pick 1080p30 or 720p. |
| 4K option skipped | Your TV has no hardware H.265 decoder. 1080p H.264 is used instead. |

## Known limitations

- The receiver runs while the app is open on screen (Android TV restricts background apps that take over the screen).
- AirPlay "video casting" (the HLS mode some apps use for videos) is not advertised. iOS mirrors the screen instead, which works with almost all apps.
- Wireless mirroring always has some delay: a few frames of encode → Wi-Fi → decode → TV panel. This app removes every avoidable buffer, but it can't make Wi-Fi or your TV's picture processing instant.

## How it works

```
iPhone ──mDNS──▶ NsdManager (Kotlin)  ◀── TXT records from native dns_sd shim
       ──RTSP/pairing/FairPlay──▶ UxPlay protocol library (C, NDK)
       ──H.264/H.265──▶ AMediaCodec (hardware, low-latency) ──▶ SurfaceView
       ──AAC-ELD / ALAC──▶ AMediaCodec AAC / Apple ALAC ──▶ AudioTrack (latency-capped)
```

Project layout:

- `app/src/main/cpp/jni_bridge.c`: engine lifecycle and AirPlay callbacks
- `app/src/main/cpp/video_decoder.c`: low-latency hardware video decoding
- `app/src/main/cpp/audio_decoder.c`, `alac_wrapper.cpp`: audio
- `app/src/main/cpp/android_dns_sd/`: dns_sd API shim that routes to Android NsdManager
- `app/src/main/cpp/third_party/`: UxPlay protocol library, libplist, Apple ALAC
- `app/src/main/java/com/freemirror/tv/`: Kotlin app (UI, mDNS, audio output, settings)

## License

GPL-3.0 (see `LICENSE`). Built on:

- [UxPlay](https://github.com/FDH2/UxPlay) AirPlay library: GPL-3.0 / LGPL-2.1
- [libplist](https://libimobiledevice.org): LGPL-2.1
- [Apple ALAC](https://github.com/macosforge/alac): Apache-2.0
- OpenSSL 1.1.1 (Android prefab package)
- llhttp: MIT

Because of the GPL, if you distribute modified versions you must also publish their source code.

AirPlay, iPhone, iPad and Mac are trademarks of Apple Inc. This project is not affiliated with or endorsed by Apple.
