#define _GNU_SOURCE
#include "fm_sync.h"

#include <stdatomic.h>
#include <time.h>

/* Headroom above the worst recent lateness. Bigger = smoother, smaller = less delay. */
#define VIDEO_MARGIN_SMOOTH_US 45000   /* absorbs Wi-Fi bursts for video */
#define AUDIO_MARGIN_US        70000   /* audio must never run dry */
#define AUDIO_ONLY_MARGIN_US  200000   /* music without video: stability over latency */
#define VIDEO_ACTIVE_US      2000000   /* video counts as active for 2 s after its last frame */
#define MAX_JITTER_US         350000   /* never buffer more than this above the best-case arrival */
#define UNSET INT64_MIN

static atomic_llong g_video_peak = UNSET, g_video_floor = UNSET;
static atomic_llong g_audio_peak = UNSET, g_audio_floor = UNSET;
static atomic_llong g_last_video_us = 0;
static atomic_bool g_smooth = true;

int64_t fm_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}

int64_t fm_ntp_local_to_mono_us(uint64_t ntp_local_ns) {
    if (ntp_local_ns == 0) return 0;
    struct timespec rt, mo;
    clock_gettime(CLOCK_REALTIME, &rt);
    clock_gettime(CLOCK_MONOTONIC, &mo);
    int64_t offset_ns = ((int64_t) rt.tv_sec - (int64_t) mo.tv_sec) * 1000000000LL +
                        ((int64_t) rt.tv_nsec - (int64_t) mo.tv_nsec);
    int64_t mono_us = ((int64_t) ntp_local_ns - offset_ns) / 1000;
    int64_t now = (int64_t) mo.tv_sec * 1000000LL + mo.tv_nsec / 1000;
    int64_t diff = mono_us - now;
    if (diff > 10000000LL || diff < -10000000LL) return 0; /* clock not synced yet */
    return mono_us;
}

/* Peak tracker: jumps up immediately, decays slowly (~2-4 s) towards recent values. */
static void note(atomic_llong *peak, int64_t lateness_us, int decay_shift) {
    int64_t p = atomic_load(peak);
    if (p == UNSET || lateness_us > p) {
        atomic_store(peak, lateness_us);
    } else {
        atomic_store(peak, p - ((p - lateness_us) >> decay_shift));
    }
}

/* Floor tracker: follows the best-case (least late) arrival; drops immediately, rises slowly. */
static void note_floor(atomic_llong *floor, int64_t lateness_us, int rise_shift) {
    int64_t f = atomic_load(floor);
    if (f == UNSET || lateness_us < f) {
        atomic_store(floor, lateness_us);
    } else {
        atomic_store(floor, f + ((lateness_us - f) >> rise_shift));
    }
}

/* Worst-case lateness to plan for, limited so one long Wi-Fi stall can't add seconds of delay. */
static int64_t planned(atomic_llong *peak, atomic_llong *floor) {
    int64_t p = atomic_load(peak), f = atomic_load(floor);
    if (p == UNSET) return UNSET;
    if (f != UNSET && p > f + MAX_JITTER_US) p = f + MAX_JITTER_US;
    return p;
}

void fm_sync_note_video(int64_t lateness_us) {
    note(&g_video_peak, lateness_us, 7);
    note_floor(&g_video_floor, lateness_us, 9);
    atomic_store(&g_last_video_us, fm_now_us());
}

void fm_sync_note_audio(int64_t lateness_us) {
    note(&g_audio_peak, lateness_us, 8);
    note_floor(&g_audio_floor, lateness_us, 10);
}

void fm_sync_set_smooth(bool smooth) { atomic_store(&g_smooth, smooth); }
bool fm_sync_is_smooth(void) { return atomic_load(&g_smooth); }

int64_t fm_sync_delay_us(void) {
    int64_t vp = planned(&g_video_peak, &g_video_floor);
    int64_t ap = planned(&g_audio_peak, &g_audio_floor);
    bool video_active = vp != UNSET && fm_now_us() - atomic_load(&g_last_video_us) < VIDEO_ACTIVE_US;

    if (!video_active) {
        return ap == UNSET ? AUDIO_ONLY_MARGIN_US : ap + AUDIO_ONLY_MARGIN_US;
    }
    int64_t v = vp + (atomic_load(&g_smooth) ? VIDEO_MARGIN_SMOOTH_US : 0);
    int64_t a = ap == UNSET ? v : ap + AUDIO_MARGIN_US;
    return v > a ? v : a;
}

void fm_sync_reset(void) {
    atomic_store(&g_video_peak, UNSET);
    atomic_store(&g_video_floor, UNSET);
    atomic_store(&g_audio_peak, UNSET);
    atomic_store(&g_audio_floor, UNSET);
    atomic_store(&g_last_video_us, 0);
}
