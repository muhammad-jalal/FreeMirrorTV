#ifndef FM_SYNC_H
#define FM_SYNC_H
/*
 * FreeMirror TV - playout clock.
 *
 * AirPlay stamps every audio packet and video frame with the sender's
 * presentation time, which UxPlay converts to this device's clock. We play
 * everything at (timestamp + D), where D is the playout delay. D adapts to
 * how late packets actually arrive (Wi-Fi jitter + decode time), so it is as
 * small as possible while still absorbing bursts. Audio and video share the
 * same D, so they stay in sync.
 */
#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Monotonic clock (same base as System.nanoTime), in microseconds. */
int64_t fm_now_us(void);
/* UxPlay local NTP time (CLOCK_REALTIME, ns) -> monotonic us. Returns 0 if unknown/implausible. */
int64_t fm_ntp_local_to_mono_us(uint64_t ntp_local_ns);

/* Report how late a unit is when it becomes ready (now - presentation time). */
void fm_sync_note_video(int64_t lateness_us);
void fm_sync_note_audio(int64_t lateness_us);

/* smooth = true: video is scheduled too (videos, music). false: video is shown immediately. */
void fm_sync_set_smooth(bool smooth);
bool fm_sync_is_smooth(void);

/* Current playout delay D (may be negative if the clocks are offset; only pts + D matters). */
int64_t fm_sync_delay_us(void);
void fm_sync_reset(void);

#ifdef __cplusplus
}
#endif
#endif
