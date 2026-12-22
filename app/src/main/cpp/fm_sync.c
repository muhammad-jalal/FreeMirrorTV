#define _GNU_SOURCE
#include "fm_sync.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/*
 * Playout delay controller.
 *
 * D must be stable: every change is a visible hold (video) or an audible gap
 * (audio). So D is planned from a high percentile of recent lateness, raised
 * at once (with headroom) only when the network gets clearly worse, and lowered
 * in small steps only after things have been calm for a while.
 */

#define VIDEO_MARGIN_SMOOTH_US 40000   /* headroom above the 98th-percentile video lateness */
#define AUDIO_MARGIN_US        60000   /* audio must never run dry */
#define AUDIO_ONLY_MARGIN_US  200000   /* music without video: stability over latency */
#define MAX_JITTER_US         350000   /* never buffer more than this above the best-case arrival */
#define VIDEO_ACTIVE_US      2000000
#define UPDATE_EVERY_US      1000000   /* re-plan once per second */
#define RAISE_IF_ABOVE_US      15000   /* raise when the plan exceeds D by this much... */
#define RAISE_HEADROOM_US      20000   /* ...and add this much extra so raises stay rare */
#define LOWER_IF_BELOW_US      50000   /* lower only when D is this much more than needed... */
#define LOWER_CALM_US       15000000   /* ...for this long without a raise... */
#define LOWER_STEP_US          40000   /* ...and then by at most this much at a time */

#define WIN 1024   /* ~11 s of audio packets, ~17-34 s of video frames */

typedef struct {
    pthread_mutex_t lock;
    int64_t samples[WIN];
    int count;
    int next;
} window_t;

static window_t g_video = { PTHREAD_MUTEX_INITIALIZER, {0}, 0, 0 };
static window_t g_audio = { PTHREAD_MUTEX_INITIALIZER, {0}, 0, 0 };

static pthread_mutex_t g_plan_lock = PTHREAD_MUTEX_INITIALIZER;
static atomic_llong g_delay = 0;
static atomic_bool g_delay_set = false;
static atomic_llong g_last_video_us = 0;
static int64_t g_last_update_us = 0;
static int64_t g_last_change_us = 0;
static int64_t g_started_us = 0;          /* when D was first set (warm-up period follows) */
#define WARMUP_US 1500000
static atomic_bool g_smooth = true;

#ifdef FM_SYNC_TEST
extern int64_t fm_test_now_us; /* simulated clock for host tests */
int64_t fm_now_us(void) { return fm_test_now_us; }
#else
int64_t fm_now_us(void) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (int64_t) ts.tv_sec * 1000000LL + ts.tv_nsec / 1000;
}
#endif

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

static void win_add(window_t *w, int64_t v) {
    pthread_mutex_lock(&w->lock);
    w->samples[w->next] = v;
    w->next = (w->next + 1) % WIN;
    if (w->count < WIN) w->count++;
    pthread_mutex_unlock(&w->lock);
}

static int cmp64(const void *a, const void *b) {
    int64_t x = *(const int64_t *) a, y = *(const int64_t *) b;
    return (x > y) - (x < y);
}

/* Returns false if the window is empty. lo = 5th percentile, hi = requested percentile. */
static bool win_stats(window_t *w, int hi_pct, int64_t *lo, int64_t *hi) {
    static __thread int64_t tmp[WIN];
    pthread_mutex_lock(&w->lock);
    int n = w->count;
    memcpy(tmp, w->samples, sizeof(int64_t) * (size_t) n);
    pthread_mutex_unlock(&w->lock);
    if (n == 0) return false;
    qsort(tmp, (size_t) n, sizeof(int64_t), cmp64);
    *lo = tmp[(n - 1) * 5 / 100];
    *hi = tmp[(n - 1) * hi_pct / 100];
    if (*hi > *lo + MAX_JITTER_US) *hi = *lo + MAX_JITTER_US; /* one long stall can't add seconds */
    return true;
}

void fm_sync_note_video(int64_t lateness_us) {
    win_add(&g_video, lateness_us);
    atomic_store(&g_last_video_us, fm_now_us());
}

void fm_sync_note_audio(int64_t lateness_us) {
    win_add(&g_audio, lateness_us);
}

void fm_sync_set_smooth(bool smooth) { atomic_store(&g_smooth, smooth); }
bool fm_sync_is_smooth(void) { return atomic_load(&g_smooth); }

static bool plan_target(int64_t now, int64_t *target) {
    int64_t vlo, vhi, alo, ahi;
    bool have_v = win_stats(&g_video, 98, &vlo, &vhi);
    bool have_a = win_stats(&g_audio, 100, &alo, &ahi); /* audio gaps are audible: plan for the worst */
    bool video_active = have_v && now - atomic_load(&g_last_video_us) < VIDEO_ACTIVE_US;
    if (video_active) {
        int64_t v = vhi + (atomic_load(&g_smooth) ? VIDEO_MARGIN_SMOOTH_US : 0);
        int64_t a = have_a ? ahi + AUDIO_MARGIN_US : v;
        *target = v > a ? v : a;
        return true;
    }
    if (have_a) {
        *target = ahi + AUDIO_ONLY_MARGIN_US;
        return true;
    }
    return false;
}

int64_t fm_sync_delay_us(void) {
    int64_t now = fm_now_us();
    if (atomic_load(&g_delay_set) && now - g_last_update_us < UPDATE_EVERY_US && now - g_started_us >= WARMUP_US) {
        return atomic_load(&g_delay);
    }
    if (pthread_mutex_trylock(&g_plan_lock) != 0) {
        return atomic_load(&g_delay_set) ? atomic_load(&g_delay) : AUDIO_ONLY_MARGIN_US;
    }
    int64_t target;
    bool first = !atomic_load(&g_delay_set);
    bool warmup = !first && now - g_started_us < WARMUP_US;
    /* During warm-up, re-plan on every call so playback settles on a sensible D quickly. */
    if ((first || warmup || now - g_last_update_us >= UPDATE_EVERY_US) && plan_target(now, &target)) {
        int64_t d = atomic_load(&g_delay);
        if (first || warmup) {
            d = target + RAISE_HEADROOM_US;
            g_last_change_us = now;
            if (first) {
                g_started_us = now;
                atomic_store(&g_delay_set, true);
            }
        } else if (target > d + RAISE_IF_ABOVE_US) {
            d = target + RAISE_HEADROOM_US;
            g_last_change_us = now;
        } else if (target < d - LOWER_IF_BELOW_US && now - g_last_change_us > LOWER_CALM_US) {
            int64_t lower = target + RAISE_HEADROOM_US;
            d = (d - lower > LOWER_STEP_US) ? d - LOWER_STEP_US : lower;
            g_last_change_us = now;
        }
        atomic_store(&g_delay, d);
        g_last_update_us = now;
    }
    int64_t d = atomic_load(&g_delay_set) ? atomic_load(&g_delay) : AUDIO_ONLY_MARGIN_US;
    pthread_mutex_unlock(&g_plan_lock);
    return d;
}

void fm_sync_reset(void) {
    pthread_mutex_lock(&g_video.lock);
    g_video.count = g_video.next = 0;
    pthread_mutex_unlock(&g_video.lock);
    pthread_mutex_lock(&g_audio.lock);
    g_audio.count = g_audio.next = 0;
    pthread_mutex_unlock(&g_audio.lock);
    pthread_mutex_lock(&g_plan_lock);
    atomic_store(&g_delay_set, false);
    atomic_store(&g_delay, 0);
    g_last_update_us = 0;
    g_last_change_us = 0;
    g_started_us = 0;
    pthread_mutex_unlock(&g_plan_lock);
    atomic_store(&g_last_video_us, 0);
}
