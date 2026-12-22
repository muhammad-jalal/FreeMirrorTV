#ifndef FM_AUDIO_DECODER_H
#define FM_AUDIO_DECODER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Receives interleaved 16-bit stereo PCM at 44.1 kHz. */
typedef void (*adec_pcm_cb)(const int16_t *pcm, int frames);

void adec_init(adec_pcm_cb cb);
/* ct: AirPlay compression type (2 = ALAC, 4 = AAC-LC, 8 = AAC-ELD); spf = samples per frame */
void adec_configure(int ct, int spf);
void adec_decode(const uint8_t *data, int len);
void adec_flush(void);
void adec_release(void);

#ifdef __cplusplus
}
#endif
#endif
