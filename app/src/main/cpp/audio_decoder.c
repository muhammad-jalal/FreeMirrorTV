/*
 * FreeMirror TV - AirPlay audio decoding.
 *   ct 8: AAC-ELD (screen mirroring)   -> Android AAC decoder (software, always available)
 *   ct 4: AAC-LC                        -> Android AAC decoder
 *   ct 2: ALAC (music streaming)        -> Apple's open-source ALAC decoder
 * Output: 44.1 kHz stereo 16-bit PCM handed to the Java AudioTrack renderer.
 */
#define _GNU_SOURCE
#include "audio_decoder.h"
#include "alac_wrapper.h"
#include "fm_log.h"
#include "fm_sync.h"

#include <pthread.h>
#include <stdbool.h>
#include <stdlib.h>
#include <string.h>

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaFormat.h>

#define SAMPLE_RATE 44100
#define CHANNELS 2
#define MAX_FRAMES 4096

static pthread_mutex_t g_lock = PTHREAD_MUTEX_INITIALIZER;
static adec_pcm_cb g_cb = NULL;
static int g_ct = 0;
static AMediaCodec *g_aac = NULL;
static alac_ctx *g_alac = NULL;
static int16_t g_pcm[MAX_FRAMES * CHANNELS];

static void release_locked(void) {
    if (g_aac) {
        AMediaCodec_stop(g_aac);
        AMediaCodec_delete(g_aac);
        g_aac = NULL;
    }
    if (g_alac) {
        alac_destroy(g_alac);
        g_alac = NULL;
    }
    g_ct = 0;
}

static AMediaCodec *create_aac(bool eld) {
    /* Prefer Google's software AAC decoder: it supports AAC-ELD everywhere,
     * while some vendor hardware AAC decoders do not. */
    static const char *names[] = { "c2.android.aac.decoder", "OMX.google.aac.decoder" };
    for (size_t i = 0; i < sizeof(names) / sizeof(names[0]); i++) {
        AMediaCodec *c = AMediaCodec_createCodecByName(names[i]);
        if (c) return c;
    }
    (void) eld;
    return AMediaCodec_createDecoderByType("audio/mp4a-latm");
}

void adec_init(adec_pcm_cb cb) {
    g_cb = cb;
}

void adec_configure(int ct, int spf) {
    pthread_mutex_lock(&g_lock);
    release_locked();
    if (ct == 2) {
        g_alac = alac_create(spf > 0 ? spf : 352, SAMPLE_RATE, CHANNELS, 16);
        if (g_alac) g_ct = 2;
        else LOGE("ALAC decoder init failed");
    } else if (ct == 4 || ct == 8) {
        bool eld = (ct == 8);
        AMediaCodec *c = create_aac(eld);
        if (c) {
            /* AudioSpecificConfig: AAC-ELD 44.1k stereo = f8e85000, AAC-LC 44.1k stereo = 1210 */
            static const uint8_t asc_eld[] = { 0xf8, 0xe8, 0x50, 0x00 };
            static const uint8_t asc_lc[] = { 0x12, 0x10 };
            AMediaFormat *f = AMediaFormat_new();
            AMediaFormat_setString(f, AMEDIAFORMAT_KEY_MIME, "audio/mp4a-latm");
            AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, SAMPLE_RATE);
            AMediaFormat_setInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, CHANNELS);
            AMediaFormat_setInt32(f, "aac-profile", eld ? 39 : 2);
            AMediaFormat_setInt32(f, "is-adts", 0);
            if (eld) AMediaFormat_setBuffer(f, "csd-0", (void *) asc_eld, sizeof(asc_eld));
            else AMediaFormat_setBuffer(f, "csd-0", (void *) asc_lc, sizeof(asc_lc));
            media_status_t st = AMediaCodec_configure(c, f, NULL, NULL, 0);
            AMediaFormat_delete(f);
            if (st == AMEDIA_OK) st = AMediaCodec_start(c);
            if (st == AMEDIA_OK) {
                g_aac = c;
                g_ct = ct;
            } else {
                LOGE("AAC decoder configure failed (%d)", (int) st);
                AMediaCodec_delete(c);
            }
        } else {
            LOGE("no AAC decoder available");
        }
    } else {
        LOGW("unsupported audio compression type %d", ct);
    }
    LOGI("audio decoder configured: ct=%d spf=%d ok=%d", ct, spf, g_ct != 0);
    pthread_mutex_unlock(&g_lock);
}

/* Playback deadline for audio with presentation time pts (0 if unknown or implausible). */
static int64_t due_for(int64_t pts_us) {
    if (pts_us <= 0) return 0;
    int64_t now = fm_now_us();
    if (pts_us - now > 5000000 || now - pts_us > 5000000) return 0;
    return pts_us + fm_sync_delay_us();
}

static void drain_aac_locked(void) {
    for (;;) {
        AMediaCodecBufferInfo info;
        ssize_t idx = AMediaCodec_dequeueOutputBuffer(g_aac, &info, 0);
        if (idx >= 0) {
            size_t cap = 0;
            uint8_t *buf = AMediaCodec_getOutputBuffer(g_aac, (size_t) idx, &cap);
            if (buf && info.size > 0 && g_cb) {
                int frames = info.size / (int) (sizeof(int16_t) * CHANNELS);
                g_cb((const int16_t *) (buf + info.offset), frames, due_for(info.presentationTimeUs));
            }
            AMediaCodec_releaseOutputBuffer(g_aac, (size_t) idx, false);
        } else if (idx == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED || idx == AMEDIACODEC_INFO_OUTPUT_BUFFERS_CHANGED) {
            continue;
        } else {
            break;
        }
    }
}

void adec_decode(const uint8_t *data, int len, int64_t pts_mono_us) {
    if (!data || len <= 0) return;
    if (pts_mono_us > 0) fm_sync_note_audio(fm_now_us() - pts_mono_us);
    pthread_mutex_lock(&g_lock);
    if (g_ct == 2 && g_alac) {
        int frames = alac_decode(g_alac, data, len, g_pcm, MAX_FRAMES);
        if (frames > 0 && g_cb) g_cb(g_pcm, frames, due_for(pts_mono_us));
    } else if (g_aac) {
        ssize_t idx = AMediaCodec_dequeueInputBuffer(g_aac, 10000);
        if (idx >= 0) {
            size_t cap = 0;
            uint8_t *buf = AMediaCodec_getInputBuffer(g_aac, (size_t) idx, &cap);
            if (buf && cap >= (size_t) len) {
                memcpy(buf, data, (size_t) len);
                AMediaCodec_queueInputBuffer(g_aac, (size_t) idx, 0, (size_t) len,
                                             (uint64_t) (pts_mono_us > 0 ? pts_mono_us : 0), 0);
            } else {
                AMediaCodec_queueInputBuffer(g_aac, (size_t) idx, 0, 0, 0, 0);
            }
        }
        drain_aac_locked();
    }
    pthread_mutex_unlock(&g_lock);
}

void adec_flush(void) {
    pthread_mutex_lock(&g_lock);
    if (g_aac) AMediaCodec_flush(g_aac);
    pthread_mutex_unlock(&g_lock);
}

void adec_release(void) {
    pthread_mutex_lock(&g_lock);
    release_locked();
    pthread_mutex_unlock(&g_lock);
}
