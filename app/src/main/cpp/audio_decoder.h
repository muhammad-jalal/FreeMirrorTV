#ifndef FM_AUDIO_DECODER_H
#define FM_AUDIO_DECODER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Receives interleaved 16-bit stereo PCM at 44.1 kHz.
 * due_us: when it should be heard (monotonic clock, us), or 0 if unknown. */
typedef void (*adec_pcm_cb)(const int16_t *pcm, int frames, int64_t due_us);

void adec_init(adec_pcm_cb cb);
/* ct: AirPlay compression type (2 = ALAC, 4 = AAC-LC, 8 = AAC-ELD); spf = samples per frame */
void adec_configure(int ct, int spf);
/* pts_mono_us: sender presentation time on the monotonic clock (0 = unknown) */
void adec_decode(const uint8_t *data, int len, int64_t pts_mono_us);
void adec_flush(void);
void adec_release(void);

#ifdef __cplusplus
}
#endif
#endif
