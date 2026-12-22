#ifndef FM_VIDEO_DECODER_H
#define FM_VIDEO_DECODER_H

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

struct ANativeWindow;

typedef struct {
    int64_t frames_in;        /* access units received from the sender */
    int64_t frames_rendered;  /* frames pushed to the screen */
    int64_t frames_skipped;   /* stale decoded frames skipped to stay real-time */
    int64_t frames_dropped;   /* access units dropped before decode (no decoder / no buffer) */
    int64_t bytes_in;
    int32_t width;
    int32_t height;
    int32_t is_h265;
    int32_t decoder_ok;
    int64_t last_decode_latency_us; /* end-to-end delay of the last frame: sender timestamp -> screen */
} vdec_stats_t;

/* Called (from the decoder output thread) when the displayed video size changes. */
typedef void (*vdec_size_cb)(int width, int height);

void vdec_init(vdec_size_cb size_cb);
/* Takes ownership of one reference to the window (may be NULL to detach). */
void vdec_set_window(struct ANativeWindow *window);
/* true = Fastest mode (show frames immediately); false = Smooth mode (timestamp-scheduled, A/V synced). */
void vdec_set_low_latency(bool enabled);
/* Feed one Annex-B access unit (parameter sets may be prepended).
 * pts_mono_us: sender presentation time on the monotonic clock (0 = unknown). */
void vdec_feed(const uint8_t *data, int len, bool is_h265, int64_t pts_mono_us);
/* Forget the current stream: the decoder is rebuilt on the next parameter sets. */
void vdec_reset(void);
/* Count a packet that arrived corrupted (failed decryption) and was not decoded. */
void vdec_note_invalid(void);
void vdec_get_stats(vdec_stats_t *out);
void vdec_shutdown(void);

#ifdef __cplusplus
}
#endif
#endif
