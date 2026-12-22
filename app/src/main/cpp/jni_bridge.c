/*
 * FreeMirror TV - JNI bridge between the UxPlay AirPlay engine and the app.
 *
 * Kotlin side: com.freemirror.tv.engine.NativeBridge
 */
#define _GNU_SOURCE
#include <jni.h>
#include <pthread.h>
#include <signal.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <stdatomic.h>

#include <android/native_window_jni.h>

#include "fm_log.h"
#include "video_decoder.h"
#include "audio_decoder.h"
#include "fm_sync.h"
#include "android_dns_sd/dns_sd.h"

#include "raop.h"
#include "dnssd.h"
#include "logger.h"
#include "stream.h"

/* Event codes, mirrored in NativeBridge.kt */
#define EV_CLIENT_CONNECTING 1
#define EV_MIRROR_STARTED    2
#define EV_MIRROR_STOPPED    3
#define EV_VIDEO_SIZE        4
#define EV_CONNECTION_RESET  5
#define EV_SHOW_PIN          6
#define EV_PAUSED            7
#define EV_RESUMED           8
#define EV_ALL_DISCONNECTED  9
#define EV_AUDIO_FORMAT      10
#define EV_METADATA          11
#define EV_COVER_CLEAR       12
#define EV_CONNECTIONS       13

static JavaVM *g_vm = NULL;
static jclass g_bridge_cls = NULL;
static jmethodID g_on_event, g_on_pcm, g_on_volume, g_on_cover, g_on_mdns_reg, g_on_mdns_unreg;
static pthread_key_t g_env_key;

static jobject g_pcm_buffer = NULL;      /* direct ByteBuffer owned by Java */
static uint8_t *g_pcm_addr = NULL;
static jlong g_pcm_cap = 0;
static pthread_mutex_t g_pcm_lock = PTHREAD_MUTEX_INITIALIZER;

static pthread_mutex_t g_state_lock = PTHREAD_MUTEX_INITIALIZER;
static raop_t *g_raop = NULL;
static dnssd_t *g_dnssd = NULL;
static unsigned short g_port = 0;
static atomic_int g_open_connections = 0; /* atomic: callbacks run while stop() holds g_state_lock */
static double g_volume_db = 0.0;

/* ---------------------------------------------------------------- */
/* JNI env helpers                                                   */
/* ---------------------------------------------------------------- */

static void detach_thread(void *unused) {
    (void) unused;
    if (g_vm) (*g_vm)->DetachCurrentThread(g_vm);
}

static JNIEnv *get_env(void) {
    JNIEnv *env = NULL;
    if (!g_vm) return NULL;
    jint rc = (*g_vm)->GetEnv(g_vm, (void **) &env, JNI_VERSION_1_6);
    if (rc == JNI_OK) return env;
    if (rc == JNI_EDETACHED) {
        if ((*g_vm)->AttachCurrentThread(g_vm, &env, NULL) == JNI_OK) {
            pthread_setspecific(g_env_key, (void *) 1); /* detach automatically on thread exit */
            return env;
        }
    }
    return NULL;
}

static void clear_exception(JNIEnv *env) {
    if ((*env)->ExceptionCheck(env)) {
        (*env)->ExceptionDescribe(env);
        (*env)->ExceptionClear(env);
    }
}

static void post_event(int type, int a, int b, const char *text) {
    JNIEnv *env = get_env();
    if (!env || !g_bridge_cls) return;
    jstring jtext = text ? (*env)->NewStringUTF(env, text) : NULL;
    (*env)->CallStaticVoidMethod(env, g_bridge_cls, g_on_event, (jint) type, (jint) a, (jint) b, jtext);
    clear_exception(env);
    if (jtext) (*env)->DeleteLocalRef(env, jtext);
}

/* Sanitize strings coming from the network before NewStringUTF (needs valid modified UTF-8). */
static void sanitize_utf8(char *s) {
    unsigned char *p = (unsigned char *) s;
    while (*p) {
        int n = (*p < 0x80) ? 1 : ((*p & 0xE0) == 0xC0) ? 2 : ((*p & 0xF0) == 0xE0) ? 3 : 0;
        if (n == 0) { *p++ = '?'; continue; }
        bool ok = true;
        for (int i = 1; i < n; i++) if ((p[i] & 0xC0) != 0x80) { ok = false; break; }
        if (!ok) { *p++ = '?'; continue; }
        p += n;
    }
}

/* ---------------------------------------------------------------- */
/* mDNS hooks -> NsdManager                                          */
/* ---------------------------------------------------------------- */

static int mdns_register(int id, const char *name, const char *regtype, uint16_t port,
                         const uint8_t *txt, uint16_t txt_len) {
    JNIEnv *env = get_env();
    if (!env) return -1;
    char *nm = strdup(name);
    if (!nm) return -1;
    sanitize_utf8(nm);
    jstring jname = (*env)->NewStringUTF(env, nm);
    free(nm);
    jstring jtype = (*env)->NewStringUTF(env, regtype);
    jbyteArray jtxt = (*env)->NewByteArray(env, txt_len);
    if (txt_len) (*env)->SetByteArrayRegion(env, jtxt, 0, txt_len, (const jbyte *) txt);
    jboolean ok = (*env)->CallStaticBooleanMethod(env, g_bridge_cls, g_on_mdns_reg, (jint) id, jname, jtype,
                                                  (jint) port, jtxt);
    clear_exception(env);
    (*env)->DeleteLocalRef(env, jname);
    (*env)->DeleteLocalRef(env, jtype);
    (*env)->DeleteLocalRef(env, jtxt);
    return ok ? 0 : -1;
}

static void mdns_unregister(int id) {
    JNIEnv *env = get_env();
    if (!env) return;
    (*env)->CallStaticVoidMethod(env, g_bridge_cls, g_on_mdns_unreg, (jint) id);
    clear_exception(env);
}

/* ---------------------------------------------------------------- */
/* Decoder callbacks                                                 */
/* ---------------------------------------------------------------- */

static void on_video_size(int w, int h) {
    post_event(EV_VIDEO_SIZE, w, h, NULL);
}

static void on_pcm(const int16_t *pcm, int frames, int64_t due_us) {
    pthread_mutex_lock(&g_pcm_lock);
    if (g_pcm_addr && frames > 0) {
        jlong bytes = (jlong) frames * 4;
        if (bytes > g_pcm_cap) bytes = g_pcm_cap & ~3LL;
        memcpy(g_pcm_addr, pcm, (size_t) bytes);
        JNIEnv *env = get_env();
        if (env) {
            (*env)->CallStaticVoidMethod(env, g_bridge_cls, g_on_pcm, (jint) bytes, (jlong) due_us);
            clear_exception(env);
        }
    }
    pthread_mutex_unlock(&g_pcm_lock);
}

/* ---------------------------------------------------------------- */
/* RAOP (AirPlay) callbacks                                          */
/* ---------------------------------------------------------------- */

static void cb_conn_init(void *cls) {
    (void) cls;
    int n = atomic_fetch_add(&g_open_connections, 1) + 1;
    post_event(EV_CONNECTIONS, n, 0, NULL);
}

static void cb_conn_destroy(void *cls) {
    (void) cls;
    int n = atomic_fetch_sub(&g_open_connections, 1) - 1;
    if (n < 0) {
        atomic_store(&g_open_connections, 0);
        n = 0;
    }
    post_event(EV_CONNECTIONS, n, 0, NULL);
    if (n == 0) {
        adec_release();
        post_event(EV_ALL_DISCONNECTED, 0, 0, NULL);
    }
}

static void cb_conn_reset(void *cls, int reason) {
    (void) cls;
    LOGW("connection reset (reason %d)", reason);
    post_event(EV_CONNECTION_RESET, reason, 0, NULL);
}

static void cb_conn_feedback(void *cls) { (void) cls; }

static void cb_video_process(void *cls, raop_ntp_t *ntp, video_decode_struct *data) {
    (void) cls; (void) ntp;
    /* UxPlay marks packets it could not decrypt by setting the first byte to 1 (valid Annex-B
     * data starts with 0). Feeding them to the decoder paints garbled blocks, so skip them,
     * as UxPlay's own renderer does; the decoder conceals the gap until the next keyframe. */
    if (data->data_len <= 0 || data->data[0] != 0) {
        vdec_note_invalid();
        return;
    }
    vdec_feed(data->data, data->data_len, data->is_h265, fm_ntp_local_to_mono_us(data->ntp_time_local));
}

static void cb_audio_process(void *cls, raop_ntp_t *ntp, audio_decode_struct *data) {
    (void) cls; (void) ntp;
    adec_decode(data->data, data->data_len, fm_ntp_local_to_mono_us(data->ntp_time_local));
}

static void cb_video_pause(void *cls) { (void) cls; post_event(EV_PAUSED, 0, 0, NULL); }
static void cb_video_resume(void *cls) { (void) cls; post_event(EV_RESUMED, 0, 0, NULL); }

static void cb_video_reset(void *cls, reset_type_t type) {
    (void) cls;
    LOGI("video reset type %d", (int) type);
    vdec_reset();
    post_event(EV_MIRROR_STOPPED, (int) type, 0, NULL);
}

static int cb_video_set_codec_and_size(void *cls, video_codec_t codec, unsigned short width_source,
                                       unsigned short height_source, unsigned short x_offset,
                                       unsigned short y_offset, unsigned short width, unsigned short height) {
    (void) cls; (void) x_offset; (void) y_offset; (void) width_source; (void) height_source;
    LOGI("stream codec %s %ux%u", codec == VIDEO_CODEC_H265 ? "H.265" : "H.264", width, height);
    return 0;
}

static void cb_mirror_video_running(void *cls, bool running) {
    (void) cls;
    post_event(running ? EV_MIRROR_STARTED : EV_MIRROR_STOPPED, 0, 0, NULL);
}

static void cb_audio_flush(void *cls) { (void) cls; adec_flush(); }
static void cb_video_flush(void *cls) { (void) cls; /* keep the decoder: AirPlay never re-sends a keyframe */ }

static double cb_audio_set_client_volume(void *cls) { (void) cls; return g_volume_db; }

static void cb_audio_set_volume(void *cls, float volume) {
    (void) cls;
    /* AirPlay volume: -30 dB .. 0 dB, -144 = mute. Map with the "dasl" taper so the
     * phone's volume slider feels natural (each halving of the slider = -10 dB). */
    float gain;
    if (volume <= -30.0f) {
        gain = 0.0f;
    } else if (volume >= 0.0f) {
        gain = 1.0f;
    } else {
        double frac = (30.0 + volume) / 30.0;
        double db = 10.0 * log10(frac) / log10(2.0);
        if (db < -30.0) db = -30.0;
        gain = (float) pow(10.0, db / 20.0);
    }
    g_volume_db = volume < -30.0f ? -30.0 : volume;
    JNIEnv *env = get_env();
    if (env) {
        (*env)->CallStaticVoidMethod(env, g_bridge_cls, g_on_volume, (jfloat) gain);
        clear_exception(env);
    }
}

static void cb_audio_get_format(void *cls, unsigned char *ct, unsigned short *spf, bool *usingScreen,
                                bool *isMedia, uint64_t *audioFormat) {
    (void) cls; (void) usingScreen; (void) isMedia; (void) audioFormat;
    adec_configure((int) *ct, (int) *spf);
    post_event(EV_AUDIO_FORMAT, (int) *ct, (int) *spf, NULL);
}

/* DMAP metadata ("Now playing" for music): minm = title, asar = artist, asal = album */
static void dmap_scan(const uint8_t *p, int len, char *title, char *artist, char *album, int depth) {
    int pos = 0;
    while (pos + 8 <= len && depth < 4) {
        const char *tag = (const char *) (p + pos);
        uint32_t l = ((uint32_t) p[pos + 4] << 24) | ((uint32_t) p[pos + 5] << 16) |
                     ((uint32_t) p[pos + 6] << 8) | p[pos + 7];
        if (l > (uint32_t) (len - pos - 8)) break;
        const uint8_t *val = p + pos + 8;
        char *dst = NULL;
        if (!memcmp(tag, "minm", 4)) dst = title;
        else if (!memcmp(tag, "asar", 4)) dst = artist;
        else if (!memcmp(tag, "asal", 4)) dst = album;
        else if (!memcmp(tag, "mlit", 4)) dmap_scan(val, (int) l, title, artist, album, depth + 1);
        if (dst) {
            uint32_t n = l < 255 ? l : 255;
            memcpy(dst, val, n);
            dst[n] = 0;
        }
        pos += 8 + (int) l;
    }
}

static void cb_audio_set_metadata(void *cls, const void *buffer, int buflen) {
    (void) cls;
    char title[256] = "", artist[256] = "", album[256] = "";
    dmap_scan((const uint8_t *) buffer, buflen, title, artist, album, 0);
    char text[800];
    snprintf(text, sizeof(text), "%s\n%s\n%s", title, artist, album);
    sanitize_utf8(text);
    post_event(EV_METADATA, 0, 0, text);
}

static void cb_audio_set_coverart(void *cls, const void *buffer, int buflen) {
    (void) cls;
    if (!buffer || buflen <= 0) return;
    JNIEnv *env = get_env();
    if (!env) return;
    jbyteArray arr = (*env)->NewByteArray(env, buflen);
    if (!arr) { clear_exception(env); return; }
    (*env)->SetByteArrayRegion(env, arr, 0, buflen, (const jbyte *) buffer);
    (*env)->CallStaticVoidMethod(env, g_bridge_cls, g_on_cover, arr);
    clear_exception(env);
    (*env)->DeleteLocalRef(env, arr);
}

static void cb_audio_stop_coverart(void *cls) { (void) cls; post_event(EV_COVER_CLEAR, 0, 0, NULL); }
static void cb_audio_set_progress(void *cls, uint32_t *s, uint32_t *c, uint32_t *e) { (void) cls; (void) s; (void) c; (void) e; }
static void cb_audio_remote_control_id(void *cls, const char *d, const char *a) { (void) cls; (void) d; (void) a; }
static void cb_export_dacp(void *cls, const char *a, const char *d) { (void) cls; (void) a; (void) d; }

static void cb_report_client_request(void *cls, char *deviceid, char *model, char *name, bool *admit) {
    (void) cls;
    *admit = true;
    char text[512];
    snprintf(text, sizeof(text), "%s\n%s\n%s", name ? name : "", model ? model : "", deviceid ? deviceid : "");
    sanitize_utf8(text);
    LOGI("connection request from %s (%s)", name ? name : "?", model ? model : "?");
    post_event(EV_CLIENT_CONNECTING, 0, 0, text);
}

static void cb_display_pin(void *cls, char *pin) {
    (void) cls;
    post_event(EV_SHOW_PIN, 0, 0, pin);
}

static bool g_use_pin = false;

static const char *cb_passwd(void *cls, int *len) {
    (void) cls;
    *len = g_use_pin ? -2 : 0;
    return NULL;
}

static void cb_register_client(void *cls, const char *device_id, const char *pk, const char *name) {
    (void) cls; (void) device_id; (void) pk; (void) name;
}
static bool cb_check_register(void *cls, const char *pk) { (void) cls; (void) pk; return true; }

/* HLS ("AirPlay video") is not advertised; these are safe no-ops. */
static void cb_on_video_play(void *cls, const char *location, const float start) { (void) cls; (void) location; (void) start; }
static void cb_on_video_scrub(void *cls, const float pos) { (void) cls; (void) pos; }
static void cb_on_video_rate(void *cls, const float rate) { (void) cls; (void) rate; }
static void cb_on_video_stop(void *cls) { (void) cls; }
static void cb_on_video_acquire_playback_info(void *cls, playback_info_t *info) { (void) cls; (void) info; }
static float cb_on_video_playlist_remove(void *cls) { (void) cls; return 0.0f; }
static void cb_get_custom_profile(void *cls, const char **profile) { (void) cls; if (profile) *profile = NULL; }

static void cb_log(void *cls, int level, const char *msg) {
    (void) cls;
#ifdef __ANDROID__
    int prio = (level <= LOGGER_ERR) ? ANDROID_LOG_ERROR : (level == LOGGER_WARNING) ? ANDROID_LOG_WARN
             : (level >= LOGGER_DEBUG) ? ANDROID_LOG_DEBUG : ANDROID_LOG_INFO;
    __android_log_print(prio, "AirPlayEngine", "%s", msg);
#else
    (void) level;
    fprintf(stderr, "AirPlayEngine: %s\n", msg);
#endif
}

/* ---------------------------------------------------------------- */
/* Engine lifecycle                                                  */
/* ---------------------------------------------------------------- */

static int parse_mac(const char *s, char out[6]) {
    unsigned int b[6];
    if (sscanf(s, "%x:%x:%x:%x:%x:%x", &b[0], &b[1], &b[2], &b[3], &b[4], &b[5]) != 6) return -1;
    for (int i = 0; i < 6; i++) out[i] = (char) (b[i] & 0xFF);
    return 0;
}

static void stop_locked(void) {
    if (g_dnssd) {
        dnssd_unregister_raop(g_dnssd);
        dnssd_unregister_airplay(g_dnssd);
    }
    if (g_raop) {
        raop_destroy(g_raop);
        g_raop = NULL;
    }
    if (g_dnssd) {
        dnssd_destroy(g_dnssd);
        g_dnssd = NULL;
    }
    adec_release();
    vdec_reset();
    atomic_store(&g_open_connections, 0);
    g_port = 0;
}

static int start_locked(const char *name, const char *device_id, const char *keyfile, int width, int height,
                        int fps, bool h265, bool pin) {
    char hw[6];
    if (parse_mac(device_id, hw)) return -10;

    int err = 0;
    g_use_pin = pin;
    g_dnssd = dnssd_init(name, (int) strlen(name), hw, 6, pin ? 1 : 0, &err);
    if (!g_dnssd || err) {
        LOGE("dnssd_init failed: %d", err);
        g_dnssd = NULL;
        return -1;
    }
    /* Same feature set as UxPlay: no HLS, optional H.265, AirPlay 2 pairing. */
    dnssd_set_airplay_features(g_dnssd, 0, 0);
    dnssd_set_airplay_features(g_dnssd, 4, 0);
    dnssd_set_airplay_features(g_dnssd, 42, h265 ? 1 : 0);
    dnssd_set_airplay_features(g_dnssd, 27, 0);

    raop_callbacks_t cbs;
    memset(&cbs, 0, sizeof(cbs));
    cbs.conn_init = cb_conn_init;
    cbs.conn_destroy = cb_conn_destroy;
    cbs.conn_reset = cb_conn_reset;
    cbs.conn_feedback = cb_conn_feedback;
    cbs.audio_process = cb_audio_process;
    cbs.video_process = cb_video_process;
    cbs.audio_flush = cb_audio_flush;
    cbs.video_flush = cb_video_flush;
    cbs.video_pause = cb_video_pause;
    cbs.video_resume = cb_video_resume;
    cbs.audio_set_client_volume = cb_audio_set_client_volume;
    cbs.audio_set_volume = cb_audio_set_volume;
    cbs.audio_get_format = cb_audio_get_format;
    cbs.audio_set_metadata = cb_audio_set_metadata;
    cbs.audio_set_coverart = cb_audio_set_coverart;
    cbs.audio_stop_coverart_rendering = cb_audio_stop_coverart;
    cbs.audio_set_progress = cb_audio_set_progress;
    cbs.audio_remote_control_id = cb_audio_remote_control_id;
    cbs.report_client_request = cb_report_client_request;
    cbs.display_pin = cb_display_pin;
    cbs.register_client = cb_register_client;
    cbs.check_register = cb_check_register;
    cbs.passwd = cb_passwd;
    cbs.export_dacp = cb_export_dacp;
    cbs.video_reset = cb_video_reset;
    cbs.video_set_codec_and_size = cb_video_set_codec_and_size;
    cbs.mirror_video_running = cb_mirror_video_running;
    cbs.get_custom_profile = cb_get_custom_profile;
    cbs.on_video_play = cb_on_video_play;
    cbs.on_video_scrub = cb_on_video_scrub;
    cbs.on_video_rate = cb_on_video_rate;
    cbs.on_video_stop = cb_on_video_stop;
    cbs.on_video_playlist_remove = cb_on_video_playlist_remove;
    cbs.on_video_acquire_playback_info = cb_on_video_acquire_playback_info;

    g_raop = raop_init(&cbs);
    if (!g_raop) {
        LOGE("raop_init failed");
        stop_locked();
        return -2;
    }
    raop_set_log_callback(g_raop, cb_log, NULL);
    raop_set_log_level(g_raop, LOGGER_INFO);

    /* nohold = 1: a new device may take over the screen from the current one */
    if (raop_init2(g_raop, 1, device_id, keyfile)) {
        LOGE("raop_init2 failed");
        free(g_raop); /* same as UxPlay: raop_destroy is not safe before init2 succeeds */
        g_raop = NULL;
        stop_locked();
        return -3;
    }
    raop_set_plist(g_raop, "width", width);
    raop_set_plist(g_raop, "height", height);
    raop_set_plist(g_raop, "refreshRate", fps);
    raop_set_plist(g_raop, "maxFPS", fps);
    raop_set_plist(g_raop, "overscanned", 0);
    if (pin) raop_set_plist(g_raop, "pin", 0); /* random 4-digit PIN shown on the TV */

    unsigned short tcp[3] = { 0, 0, 0 };
    unsigned short udp[3] = { 0, 0, 0 };
    raop_set_tcp_ports(g_raop, tcp);
    raop_set_udp_ports(g_raop, udp);

    unsigned short port = raop_get_port(g_raop);
    if (raop_start_httpd(g_raop, &port) < 0) {
        LOGE("raop_start_httpd failed");
        stop_locked();
        return -4;
    }
    raop_set_port(g_raop, port);
    raop_set_dnssd(g_raop, g_dnssd);
    g_port = port;

    int e1 = dnssd_register_raop(g_dnssd, port);
    int e2 = dnssd_register_airplay(g_dnssd, port);
    if (e1 || e2) {
        LOGE("mDNS registration failed (%d, %d)", e1, e2);
        stop_locked();
        return -5;
    }
    LOGI("AirPlay receiver \"%s\" listening on port %u", name, port);
    return port;
}

/* ---------------------------------------------------------------- */
/* JNI exports                                                       */
/* ---------------------------------------------------------------- */

#define JNI_FN(name) Java_com_freemirror_tv_engine_NativeBridge_##name

JNIEXPORT jint JNI_OnLoad(JavaVM *vm, void *reserved) {
    (void) reserved;
    g_vm = vm;
    pthread_key_create(&g_env_key, detach_thread);
    /* UxPlay writes to sockets without MSG_NOSIGNAL: never die on a closed connection */
    signal(SIGPIPE, SIG_IGN);
    return JNI_VERSION_1_6;
}

JNIEXPORT jboolean JNICALL JNI_FN(nativeInit)(JNIEnv *env, jclass cls) {
    if (!g_bridge_cls) {
        g_bridge_cls = (jclass) (*env)->NewGlobalRef(env, cls);
        g_on_event = (*env)->GetStaticMethodID(env, cls, "onNativeEvent", "(IIILjava/lang/String;)V");
        g_on_pcm = (*env)->GetStaticMethodID(env, cls, "onNativePcm", "(IJ)V");
        g_on_volume = (*env)->GetStaticMethodID(env, cls, "onNativeVolume", "(F)V");
        g_on_cover = (*env)->GetStaticMethodID(env, cls, "onNativeCoverArt", "([B)V");
        g_on_mdns_reg = (*env)->GetStaticMethodID(env, cls, "onMdnsRegister", "(ILjava/lang/String;Ljava/lang/String;I[B)Z");
        g_on_mdns_unreg = (*env)->GetStaticMethodID(env, cls, "onMdnsUnregister", "(I)V");
        if (!g_on_event || !g_on_pcm || !g_on_volume || !g_on_cover || !g_on_mdns_reg || !g_on_mdns_unreg) {
            clear_exception(env);
            LOGE("NativeBridge callback methods missing");
            return JNI_FALSE;
        }
        android_dns_sd_set_hooks(mdns_register, mdns_unregister);
        vdec_init(on_video_size);
        adec_init(on_pcm);
    }
    return JNI_TRUE;
}

JNIEXPORT void JNICALL JNI_FN(nativeSetPcmBuffer)(JNIEnv *env, jclass cls, jobject buffer) {
    (void) cls;
    pthread_mutex_lock(&g_pcm_lock);
    if (g_pcm_buffer) {
        (*env)->DeleteGlobalRef(env, g_pcm_buffer);
        g_pcm_buffer = NULL;
        g_pcm_addr = NULL;
        g_pcm_cap = 0;
    }
    if (buffer) {
        g_pcm_buffer = (*env)->NewGlobalRef(env, buffer);
        g_pcm_addr = (uint8_t *) (*env)->GetDirectBufferAddress(env, buffer);
        g_pcm_cap = (*env)->GetDirectBufferCapacity(env, buffer);
    }
    pthread_mutex_unlock(&g_pcm_lock);
}

JNIEXPORT jint JNICALL JNI_FN(nativeStart)(JNIEnv *env, jclass cls, jstring jname, jstring jdevice_id,
                                          jstring jkeyfile, jint width, jint height, jint fps,
                                          jboolean h265, jboolean pin, jboolean low_latency) {
    (void) cls;
    const char *name = (*env)->GetStringUTFChars(env, jname, NULL);
    const char *device_id = (*env)->GetStringUTFChars(env, jdevice_id, NULL);
    const char *keyfile = (*env)->GetStringUTFChars(env, jkeyfile, NULL);
    vdec_set_low_latency(low_latency);
    pthread_mutex_lock(&g_state_lock);
    stop_locked();
    int rc = start_locked(name, device_id, keyfile, width, height, fps, h265, pin);
    pthread_mutex_unlock(&g_state_lock);
    (*env)->ReleaseStringUTFChars(env, jname, name);
    (*env)->ReleaseStringUTFChars(env, jdevice_id, device_id);
    (*env)->ReleaseStringUTFChars(env, jkeyfile, keyfile);
    return rc;
}

JNIEXPORT void JNICALL JNI_FN(nativeStop)(JNIEnv *env, jclass cls) {
    (void) env; (void) cls;
    pthread_mutex_lock(&g_state_lock);
    stop_locked();
    pthread_mutex_unlock(&g_state_lock);
}

/* After a lost connection: drop stale sessions and restart the RTSP server (as UxPlay does). */
JNIEXPORT void JNICALL JNI_FN(nativeResetConnections)(JNIEnv *env, jclass cls) {
    (void) env; (void) cls;
    pthread_mutex_lock(&g_state_lock);
    if (g_raop) {
        raop_stop_httpd(g_raop);
        raop_remove_known_connections(g_raop);
        vdec_reset();
        adec_release();
        unsigned short port = raop_get_port(g_raop);
        raop_start_httpd(g_raop, &port);
        raop_set_port(g_raop, port);
        atomic_store(&g_open_connections, 0);
    }
    pthread_mutex_unlock(&g_state_lock);
}

JNIEXPORT void JNICALL JNI_FN(nativeSetSurface)(JNIEnv *env, jclass cls, jobject surface) {
    (void) cls;
    ANativeWindow *win = surface ? ANativeWindow_fromSurface(env, surface) : NULL;
    vdec_set_window(win);
}

JNIEXPORT void JNICALL JNI_FN(nativeSetLowLatency)(JNIEnv *env, jclass cls, jboolean enabled) {
    (void) env; (void) cls;
    vdec_set_low_latency(enabled);
}

JNIEXPORT jlongArray JNICALL JNI_FN(nativeGetStats)(JNIEnv *env, jclass cls) {
    (void) cls;
    vdec_stats_t s;
    vdec_get_stats(&s);
    jlong v[11] = { s.frames_in, s.frames_rendered, s.frames_skipped, s.frames_dropped, s.bytes_in,
                    s.width, s.height, s.is_h265, s.decoder_ok, s.last_decode_latency_us, fm_sync_delay_us() };
    jlongArray arr = (*env)->NewLongArray(env, 11);
    if (arr) (*env)->SetLongArrayRegion(env, arr, 0, 11, v);
    return arr;
}
