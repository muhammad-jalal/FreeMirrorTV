/*
 * FreeMirror TV - thin C wrapper around Apple's open-source ALAC decoder
 * (Apache 2.0, https://github.com/macosforge/alac). Used for AirPlay music
 * streaming, which sends ALAC 44.1 kHz / 16-bit / stereo, 352 frames per packet.
 */
#include "alac_wrapper.h"

#include <stdint.h>
#include <string.h>
#include <new>

#include "ALACBitUtilities.h"
#include "ALACDecoder.h"

struct alac_ctx {
    ALACDecoder decoder;
    uint32_t frame_length;
    uint32_t channels;
};

static void put_be32(uint8_t *p, uint32_t v) {
    p[0] = (uint8_t) (v >> 24); p[1] = (uint8_t) (v >> 16); p[2] = (uint8_t) (v >> 8); p[3] = (uint8_t) v;
}

extern "C" alac_ctx *alac_create(int frame_length, int sample_rate, int channels, int bit_depth) {
    alac_ctx *ctx = new (std::nothrow) alac_ctx();
    if (!ctx) return nullptr;
    /* ALACSpecificConfig (24 bytes, big-endian), as used by AirPlay senders */
    uint8_t cookie[24];
    memset(cookie, 0, sizeof(cookie));
    put_be32(cookie + 0, (uint32_t) frame_length);
    cookie[4] = 0;                    /* compatibleVersion */
    cookie[5] = (uint8_t) bit_depth;  /* bitDepth */
    cookie[6] = 40;                   /* pb */
    cookie[7] = 10;                   /* mb */
    cookie[8] = 14;                   /* kb */
    cookie[9] = (uint8_t) channels;   /* numChannels */
    cookie[10] = 0; cookie[11] = 255; /* maxRun */
    put_be32(cookie + 12, 0);         /* maxFrameBytes */
    put_be32(cookie + 16, 0);         /* avgBitRate */
    put_be32(cookie + 20, (uint32_t) sample_rate);
    if (ctx->decoder.Init(cookie, sizeof(cookie)) != 0) {
        delete ctx;
        return nullptr;
    }
    ctx->frame_length = (uint32_t) frame_length;
    ctx->channels = (uint32_t) channels;
    return ctx;
}

extern "C" int alac_decode(alac_ctx *ctx, const uint8_t *in, int in_len, int16_t *out, int max_frames) {
    if (!ctx || !in || in_len <= 0 || max_frames < (int) ctx->frame_length) return 0;
    BitBuffer bits;
    BitBufferInit(&bits, const_cast<uint8_t *>(in), (uint32_t) in_len);
    uint32_t frames = 0;
    if (ctx->decoder.Decode(&bits, reinterpret_cast<uint8_t *>(out), ctx->frame_length, ctx->channels, &frames) != 0) {
        return 0;
    }
    return (int) frames;
}

extern "C" void alac_destroy(alac_ctx *ctx) {
    delete ctx;
}
