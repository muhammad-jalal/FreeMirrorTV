/*
 * FreeMirror TV - low-latency hardware video decoder (H.264 / H.265).
 *
 * Latency strategy:
 *  - Annex-B access units from the AirPlay mirror stream go straight from the
 *    network thread into the hardware decoder (no Java hop, no extra copies).
 *  - The decoder is configured with every known low-latency switch
 *    (Android 11 KEY_LOW_LATENCY + Qualcomm / HiSilicon / Exynos / Amlogic /
 *    MediaTek vendor keys, realtime priority, max operating rate), falling back
 *    gracefully on chips that reject them.
 *  - Decoded frames are released to the Surface immediately (no PTS-based
 *    pacing). In low-latency mode, if several frames are ready at once only the
 *    newest is shown, so a hiccup never turns into permanent lag.
 */
#define _GNU_SOURCE
#include "video_decoder.h"
#include "fm_log.h"
#include "fm_sync.h"

#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>
#include <android/native_window.h>

#define MAX_CSD 4096

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static ANativeWindow *g_window = NULL;
static AMediaCodec *g_codec = NULL;
static bool g_codec_h265 = false;

static uint8_t g_csd[MAX_CSD];   /* parameter sets of the current stream (Annex-B) */
static int g_csd_len = 0;
static bool g_csd_h265 = false;

static pthread_t g_out_thread;
static atomic_bool g_out_run = false;
static bool g_out_started = false;
static atomic_bool g_low_latency = true;
static vdec_size_cb g_size_cb = NULL;

static atomic_llong s_frames_in, s_frames_rendered, s_frames_skipped, s_frames_dropped, s_bytes_in, s_latency;
static atomic_int s_width, s_height, s_h265, s_ok;

static int64_t now_us(void) {
    return fm_now_us();
}

/* Sleep until the monotonic time target_us, waking early if the output thread is being stopped. */
static void sleep_until(int64_t target_us) {
    for (;;) {
        int64_t left = target_us - now_us();
        if (left <= 0 || !atomic_load(&g_out_run)) return;
        usleep((useconds_t) (left > 5000 ? 5000 : left));
    }
}

/* ---------------------------------------------------------------- */
/* Annex-B helpers                                                   */
/* ---------------------------------------------------------------- */

/* Returns offset of the next start code at or after pos, or len. *sc_len gets 3 or 4. */
static int find_start_code(const uint8_t *d, int len, int pos, int *sc_len) {
    for (int i = pos; i + 3 <= len; i++) {
        if (d[i] == 0 && d[i + 1] == 0) {
            if (d[i + 2] == 1) { *sc_len = 3; return i; }
            if (i + 4 <= len && d[i + 2] == 0 && d[i + 3] == 1) { *sc_len = 4; return i; }
        }
    }
    *sc_len = 0;
    return len;
}

static bool is_param_nal(uint8_t header, bool h265) {
    if (h265) {
        int t = (header >> 1) & 0x3F;
        return t == 32 || t == 33 || t == 34;   /* VPS, SPS, PPS */
    }
    int t = header & 0x1F;
    return t == 7 || t == 8;                    /* SPS, PPS */
}

/* Length of the leading run of parameter-set NAL units (0 if none). */
static int leading_params_len(const uint8_t *d, int len, bool h265) {
    int sc;
    int pos = find_start_code(d, len, 0, &sc);
    if (pos != 0) return 0;
    int end = 0;
    while (pos < len) {
        int hdr = pos + sc;
        if (hdr >= len || !is_param_nal(d[hdr], h265)) break;
        int nsc;
        int next = find_start_code(d, len, hdr + 1, &nsc);
        end = next;
        pos = next;
        sc = nsc;
    }
    return end;
}

/* For H.264 split SPS (csd-0) from PPS (csd-1). */
static void split_avc_csd(const uint8_t *d, int len, uint8_t *sps, int *sps_len, uint8_t *pps, int *pps_len) {
    *sps_len = 0;
    *pps_len = 0;
    int sc;
    int pos = find_start_code(d, len, 0, &sc);
    while (pos < len) {
        int nsc;
        int next = find_start_code(d, len, pos + sc + 1, &nsc);
        int nal_len = next - pos;
        int type = d[pos + sc] & 0x1F;
        if (type == 7) { memcpy(sps + *sps_len, d + pos, nal_len); *sps_len += nal_len; }
        else if (type == 8) { memcpy(pps + *pps_len, d + pos, nal_len); *pps_len += nal_len; }
        pos = next;
        sc = nsc;
    }
}

/* ---------------------------------------------------------------- */
/* Output thread                                                     */
/* ---------------------------------------------------------------- */

static void handle_format_change(AMediaCodec *codec) {
    AMediaFormat *fmt = AMediaCodec_getOutputFormat(codec);
    if (!fmt) return;
    int32_t w = 0, h = 0, cl = -1, cr = -1, ct = -1, cb = -1;
    AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_WIDTH, &w);
    AMediaFormat_getInt32(fmt, AMEDIAFORMAT_KEY_HEIGHT, &h);
    if (AMediaFormat_getInt32(fmt, "crop-left", &cl) && AMediaFormat_getInt32(fmt, "crop-right", &cr) &&
        AMediaFormat_getInt32(fmt, "crop-top", &ct) && AMediaFormat_getInt32(fmt, "crop-bottom", &cb)) {
        w = cr - cl + 1;
        h = cb - ct + 1;
    }
    AMediaFormat_delete(fmt);
    if (w > 0 && h > 0 && (w != atomic_load(&s_width) || h != atomic_load(&s_height))) {
        atomic_store(&s_width, w);
        atomic_store(&s_height, h);
        LOGI("video size %dx%d", w, h);
        if (g_size_cb) g_size_cb(w, h);
    }
}

/*
 * Two presentation modes:
 *  - Fastest (low latency): every frame is shown the moment it is decoded; if
 *    several are ready, only the newest is shown.
 *  - Smooth (default): each frame is shown at its AirPlay timestamp + the shared
 *    playout delay, so Wi-Fi bursts are evened out and audio stays in sync.
 * presentationTimeUs carries the frame's sender timestamp on the monotonic clock.
 */
#define RELEASE_AHEAD_US 30000

static void *output_loop(void *arg) {
    AMediaCodec *codec = (AMediaCodec *) arg;
    int64_t dv = 0;       /* video's own, gliding copy of the playout delay */
    bool dv_set = false;
    while (atomic_load(&g_out_run)) {
        AMediaCodecBufferInfo info;
        ssize_t idx = AMediaCodec_dequeueOutputBuffer(codec, &info, 20000);
        if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
            handle_format_change(codec);
            continue;
        }
        if (idx == AMEDIACODEC_INFO_TRY_AGAIN_LATER || idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) continue;
        if (idx < 0) {
            usleep(5000);
            continue;
        }
        if (info.presentationTimeUs > 0) fm_sync_note_video(now_us() - info.presentationTimeUs);

        if (atomic_load(&g_low_latency)) {
            /* Fastest: show only the newest ready frame. */
            for (;;) {
                AMediaCodecBufferInfo info2;
                ssize_t n = AMediaCodec_dequeueOutputBuffer(codec, &info2, 0);
                if (n >= 0) {
                    AMediaCodec_releaseOutputBuffer(codec, (size_t) idx, false);
                    atomic_fetch_add(&s_frames_skipped, 1);
                    idx = n;
                    info = info2;
                    if (info.presentationTimeUs > 0) fm_sync_note_video(now_us() - info.presentationTimeUs);
                } else if (n == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                    handle_format_change(codec);
                } else {
                    break;
                }
            }
        } else if (info.presentationTimeUs > 0) {
            /* Smooth: present this frame at its slot on the playout clock.
             * The delay used for video glides towards the shared D (<= 2 ms per frame),
             * so a change of D never shows up as a visible hold or jump. */
            int64_t d = fm_sync_delay_us();
            if (!dv_set) {
                dv = d;
                dv_set = true;
            } else if (d > dv + 2000) {
                dv += 2000;
            } else if (d < dv - 2000) {
                dv -= 2000;
            } else {
                dv = d;
            }
            int64_t due = info.presentationTimeUs + dv;
            int64_t lead = due - now_us();
            if (lead > 1000000) {
                due = now_us(); /* implausible timestamp: show now */
                lead = 0;
            }
            if (lead < -100000) {
                /* More than 100 ms behind: if a newer frame is ready, drop this one. */
                AMediaCodecBufferInfo info2;
                ssize_t n = AMediaCodec_dequeueOutputBuffer(codec, &info2, 0);
                if (n >= 0) {
                    AMediaCodec_releaseOutputBuffer(codec, (size_t) idx, false);
                    atomic_fetch_add(&s_frames_skipped, 1);
                    if (info2.presentationTimeUs > 0) fm_sync_note_video(now_us() - info2.presentationTimeUs);
                    idx = n;
                    info = info2;
                    due = info.presentationTimeUs > 0 ? info.presentationTimeUs + dv : now_us();
                } else if (n == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
                    handle_format_change(codec);
                }
            }
            /* Hand the frame to the display ~2 refreshes early, tagged with its exact
             * presentation time: the compositor then shows it on the right vsync. */
            sleep_until(due - RELEASE_AHEAD_US);
            if (!atomic_load(&g_out_run)) {
                AMediaCodec_releaseOutputBuffer(codec, (size_t) idx, false);
                break;
            }
            int64_t now = now_us();
            int64_t present_us = due > now ? due : now;
            AMediaCodec_releaseOutputBufferAtTime(codec, (size_t) idx, present_us * 1000);
            atomic_fetch_add(&s_frames_rendered, 1);
            if (info.presentationTimeUs > 0) atomic_store(&s_latency, present_us - info.presentationTimeUs);
            continue;
        }
        AMediaCodec_releaseOutputBuffer(codec, (size_t) idx, true);
        atomic_fetch_add(&s_frames_rendered, 1);
        if (info.presentationTimeUs > 0) {
            /* End-to-end delay: sender timestamp -> on screen */
            atomic_store(&s_latency, now_us() - info.presentationTimeUs);
        }
    }
    return NULL;
}

/* ---------------------------------------------------------------- */
/* Codec lifecycle (call with g_lock held)                           */
/* ---------------------------------------------------------------- */

static void codec_destroy_locked(void) {
    if (g_out_started) {
        atomic_store(&g_out_run, false);
        pthread_join(g_out_thread, NULL);
        g_out_started = false;
    }
    if (g_codec) {
        AMediaCodec_stop(g_codec);
        AMediaCodec_delete(g_codec);
        g_codec = NULL;
    }
    atomic_store(&s_ok, 0);
}

static void apply_low_latency_keys(AMediaFormat *f, int level) {
    if (level >= 1) {
        AMediaFormat_setInt32(f, "low-latency", 1);   /* MediaFormat.KEY_LOW_LATENCY (Android 11+) */
        AMediaFormat_setInt32(f, "priority", 0);      /* realtime */
    }
    if (level >= 2) {
        /* Vendor-specific switches. Unknown keys are ignored by most decoders;
         * if one is rejected we retry with a lower level. */
        AMediaFormat_setInt32(f, "vendor.qti-ext-dec-low-latency.enable", 1);              /* Qualcomm */
        AMediaFormat_setInt32(f, "vendor.qti-ext-dec-picture-order.enable", 1);            /* Qualcomm */
        AMediaFormat_setInt32(f, "vendor.hisi-ext-low-latency-video-dec.video-scene-for-low-latency-req", 1); /* HiSilicon */
        AMediaFormat_setInt32(f, "vendor.hisi-ext-low-latency-video-dec.video-scene-for-low-latency-rdy", -1);
        AMediaFormat_setInt32(f, "vendor.rtc-ext-dec-low-latency.enable", 1);              /* Exynos */
        AMediaFormat_setInt32(f, "vendor.low-latency.enable", 1);                          /* Amlogic / MediaTek */
        AMediaFormat_setInt32(f, "operating-rate", 32767);                                 /* run at max clocks */
    }
}

static bool codec_create_locked(void) {
    if (!g_window || g_csd_len <= 0) return false;
    const bool h265 = g_csd_h265;
    const char *mime = h265 ? "video/hevc" : "video/avc";

    uint8_t sps[MAX_CSD], pps[MAX_CSD];
    int sps_len = 0, pps_len = 0;
    if (!h265) split_avc_csd(g_csd, g_csd_len, sps, &sps_len, pps, &pps_len);

    for (int level = 2; level >= 0; level--) {
        AMediaCodec *codec = AMediaCodec_createDecoderByType(mime);
        if (!codec) {
            LOGE("no decoder for %s", mime);
            return false;
        }
        AMediaFormat *f = AMediaFormat_new();
        AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, mime);
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_WIDTH, h265 ? 3840 : 1920);
        AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_HEIGHT, h265 ? 2160 : 1080);
        /* No max-width/height: a size change arrives with new parameter sets and
         * we rebuild the decoder, which is more robust than adaptive playback on
         * cheap TV chips (some reject max sizes above 1920x1088). */
        if (h265) {
            AMediaFormat_setBuffer(f, "csd-0", g_csd, g_csd_len);
        } else {
            if (sps_len) AMediaFormat_setBuffer(f, "csd-0", sps, sps_len);
            if (pps_len) AMediaFormat_setBuffer(f, "csd-1", pps, pps_len);
        }
        apply_low_latency_keys(f, level);

        media_status_t st = AMediaCodec_configure(codec, f, g_window, NULL, 0);
        AMediaFormat_delete(f);
        if (st == AMEDIA_OK) st = AMediaCodec_start(codec);
        if (st != AMEDIA_OK) {
            LOGW("decoder configure/start failed at low-latency level %d (err %d), retrying", level, (int) st);
            AMediaCodec_delete(codec);
            continue;
        }
        g_codec = codec;
        g_codec_h265 = h265;
        atomic_store(&s_h265, h265 ? 1 : 0);
        atomic_store(&s_ok, 1);
        atomic_store(&g_out_run, true);
        if (pthread_create(&g_out_thread, NULL, output_loop, codec) == 0) {
            g_out_started = true;
        } else {
            LOGE("failed to start decoder output thread");
            codec_destroy_locked();
            return false;
        }
        LOGI("%s decoder started (low-latency level %d)", mime, level);
        return true;
    }
    return false;
}

static bool queue_locked(const uint8_t *p, int n, int64_t pts_us) {
    for (int attempt = 0; attempt < 4; attempt++) {
        ssize_t idx = AMediaCodec_dequeueInputBuffer(g_codec, 25000);
        if (idx >= 0) {
            size_t cap = 0;
            uint8_t *buf = AMediaCodec_getInputBuffer(g_codec, (size_t) idx, &cap);
            if (!buf || cap < (size_t) n) {
                LOGW("input buffer too small (%zu < %d)", cap, n);
                AMediaCodec_queueInputBuffer(g_codec, (size_t) idx, 0, 0, (uint64_t) now_us(), 0);
                return false;
            }
            memcpy(buf, p, (size_t) n);
            media_status_t st = AMediaCodec_queueInputBuffer(g_codec, (size_t) idx, 0, (size_t) n,
                                                             (uint64_t) pts_us, 0);
            return st == AMEDIA_OK;
        }
        if (idx != AMEDIACODEC_INFO_TRY_AGAIN_LATER) {
            LOGE("dequeueInputBuffer error %zd: rebuilding decoder at next keyframe", idx);
            codec_destroy_locked();
            return false;
        }
    }
    return false;
}

/* ---------------------------------------------------------------- */
/* Public API                                                        */
/* ---------------------------------------------------------------- */

void vdec_init(vdec_size_cb size_cb) {
    g_size_cb = size_cb;
}

void vdec_set_low_latency(bool enabled) {
    atomic_store(&g_low_latency, enabled);
    fm_sync_set_smooth(!enabled);
}

void vdec_set_window(struct ANativeWindow *window) {
    pthread_mutex_lock(&g_lock);
    if (window == g_window) {
        if (window) ANativeWindow_release(window); /* drop the extra reference */
        pthread_mutex_unlock(&g_lock);
        return;
    }
    if (window && g_codec && g_window) {
        /* Swap surfaces without rebuilding the decoder (keeps the reference frames). */
        if (AMediaCodec_setOutputSurface(g_codec, window) == AMEDIA_OK) {
            ANativeWindow_release(g_window);
            g_window = window;
            pthread_mutex_unlock(&g_lock);
            return;
        }
    }
    codec_destroy_locked();
    if (g_window) ANativeWindow_release(g_window);
    g_window = window;
    if (g_window && g_csd_len > 0) {
        /* Resume the current stream; the picture repairs itself at the next keyframe. */
        codec_create_locked();
    }
    pthread_mutex_unlock(&g_lock);
}

void vdec_feed(const uint8_t *data, int len, bool is_h265, int64_t pts_mono_us) {
    /* Without a usable sender timestamp, fall back to arrival time. */
    int64_t pts_us = pts_mono_us > 0 ? pts_mono_us : now_us();
    if (!data || len <= 0) return;
    atomic_fetch_add(&s_frames_in, 1);
    atomic_fetch_add(&s_bytes_in, len);

    pthread_mutex_lock(&g_lock);
    int params = leading_params_len(data, len, is_h265);
    if (params > 0) {
        bool changed = !g_codec || is_h265 != g_codec_h265 || params != g_csd_len ||
                       memcmp(g_csd, data, (size_t) params) != 0;
        if (changed && params <= MAX_CSD) {
            memcpy(g_csd, data, (size_t) params);
            g_csd_len = params;
            g_csd_h265 = is_h265;
            codec_destroy_locked();
            codec_create_locked();
        }
    }
    if (!g_codec) {
        atomic_fetch_add(&s_frames_dropped, 1);
        pthread_mutex_unlock(&g_lock);
        return;
    }
    const uint8_t *p = data + params;
    int n = len - params;
    if (n > 0 && !queue_locked(p, n, pts_us)) {
        atomic_fetch_add(&s_frames_dropped, 1);
    }
    pthread_mutex_unlock(&g_lock);
}

void vdec_reset(void) {
    pthread_mutex_lock(&g_lock);
    codec_destroy_locked();
    fm_sync_reset();
    g_csd_len = 0;
    atomic_store(&s_width, 0);
    atomic_store(&s_height, 0);
    pthread_mutex_unlock(&g_lock);
}

void vdec_note_invalid(void) {
    atomic_fetch_add(&s_frames_dropped, 1);
}

void vdec_get_stats(vdec_stats_t *out) {
    out->frames_in = atomic_load(&s_frames_in);
    out->frames_rendered = atomic_load(&s_frames_rendered);
    out->frames_skipped = atomic_load(&s_frames_skipped);
    out->frames_dropped = atomic_load(&s_frames_dropped);
    out->bytes_in = atomic_load(&s_bytes_in);
    out->width = atomic_load(&s_width);
    out->height = atomic_load(&s_height);
    out->is_h265 = atomic_load(&s_h265);
    out->decoder_ok = atomic_load(&s_ok);
    out->last_decode_latency_us = atomic_load(&s_latency);
}

void vdec_shutdown(void) {
    pthread_mutex_lock(&g_lock);
    codec_destroy_locked();
    g_csd_len = 0;
    if (g_window) {
        ANativeWindow_release(g_window);
        g_window = NULL;
    }
    pthread_mutex_unlock(&g_lock);
}
