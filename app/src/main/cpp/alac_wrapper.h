#ifndef FM_ALAC_WRAPPER_H
#define FM_ALAC_WRAPPER_H

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct alac_ctx alac_ctx;

alac_ctx *alac_create(int frame_length, int sample_rate, int channels, int bit_depth);
/* Decodes one packet into interleaved 16-bit PCM. Returns frames decoded (0 on error). */
int alac_decode(alac_ctx *ctx, const uint8_t *in, int in_len, int16_t *out, int max_frames);
void alac_destroy(alac_ctx *ctx);

#ifdef __cplusplus
}
#endif
#endif
