/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: Opus 1.5.2 audio codec (pure portable C99 scalar build:
 * CELT MDCT/range-coder music coding + SILK VoIP speech LPC coding at 48 kHz).
 */

#include "../lib/bench_common.h"
#include "opus.h"
#include <math.h>
#include <string.h>

#define OPUS_FS         48000
#define OPUS_FRAME_SIZE 960   /* 20 ms at 48 kHz */
#define OPUS_NUM_FRAMES 32

typedef struct {
    opus_int16 *pcm_music;
    opus_int16 *pcm_voice;
    opus_int16 *pcm_out;
    unsigned char pkt[4000];
} OpusCtx;

static void synth_audio(OpusCtx *ctx) {
    size_t n = (size_t)OPUS_FRAME_SIZE * OPUS_NUM_FRAMES;
    ctx->pcm_music = (opus_int16 *)malloc(n * sizeof(opus_int16));
    ctx->pcm_voice = (opus_int16 *)malloc(n * sizeof(opus_int16));
    ctx->pcm_out   = (opus_int16 *)malloc((size_t)OPUS_FRAME_SIZE * sizeof(opus_int16));
    if (!ctx->pcm_music || !ctx->pcm_voice || !ctx->pcm_out) exit(1);

    const double two_pi = 6.28318530717958647692;
    for (size_t i = 0; i < n; ++i) {
        double t = (double)i / (double)OPUS_FS;
        /* Rich multi-harmonic musical signal with amplitude envelope */
        double env = 0.6 + 0.4 * sin(two_pi * 2.5 * t);
        double m = env * (0.45 * sin(two_pi * 440.0 * t)
                        + 0.25 * sin(two_pi * 880.0 * t + 0.3)
                        + 0.15 * sin(two_pi * 1320.0 * t + 0.7)
                        + 0.10 * sin(two_pi * 2640.0 * t));
        ctx->pcm_music[i] = (opus_int16)(m * 22000.0);

        /* Formant-like voiced speech signal */
        double f0 = 135.0 + 20.0 * sin(two_pi * 3.0 * t);
        double v = 0.50 * sin(two_pi * f0 * t)
                 + 0.30 * sin(two_pi * 520.0 * t)
                 + 0.15 * sin(two_pi * 1450.0 * t);
        ctx->pcm_voice[i] = (opus_int16)(v * 20000.0);
    }
}

static uint64_t run_opus_mode(const opus_int16 *pcm, opus_int16 *out,
                              unsigned char *pkt, int app, opus_int32 bitrate) {
    int err = 0;
    OpusEncoder *enc = opus_encoder_create(OPUS_FS, 1, app, &err);
    OpusDecoder *dec = opus_decoder_create(OPUS_FS, 1, &err);
    if (!enc || !dec || err != OPUS_OK) {
        fprintf(stderr, "opus create failed (%d)\n", err);
        exit(1);
    }
    opus_encoder_ctl(enc, OPUS_SET_BITRATE(bitrate));
    opus_encoder_ctl(enc, OPUS_SET_COMPLEXITY(5));

    int64_t energy = 0;
    int64_t zcross = 0;
    for (int f = 0; f < OPUS_NUM_FRAMES; ++f) {
        const opus_int16 *in_frame = pcm + (size_t)f * OPUS_FRAME_SIZE;
        opus_int32 nb = opus_encode(enc, in_frame, OPUS_FRAME_SIZE, pkt, 4000);
        if (nb <= 0 || nb > 4000) {
            fprintf(stderr, "opus_encode failed (%d)\n", (int)nb);
            exit(1);
        }
        int decoded = opus_decode(dec, pkt, nb, out, OPUS_FRAME_SIZE, 0);
        if (decoded != OPUS_FRAME_SIZE) {
            fprintf(stderr, "opus_decode failed (%d)\n", decoded);
            exit(1);
        }
        for (int i = 0; i < OPUS_FRAME_SIZE; i += 4) {
            int v = (int)out[i];
            energy += (v >= 0 ? v : -v);
            if (i > 0 && ((out[i] >= 0) != (out[i - 4] >= 0))) zcross++;
        }
    }
    /* Quantize decoded audio envelope & zero-crossing rate so 1-ULP FMA differences
     * between compilers do not cause false checksum mismatches. */
    uint64_t chk = (uint64_t)(energy / 1000000) * UINT64_C(0x9e3779b97f4a7c15)
                 ^ (uint64_t)(zcross / 64);

    opus_encoder_destroy(enc);
    opus_decoder_destroy(dec);
    return chk;
}

static uint64_t bench_opus_iter(void *vp) {
    OpusCtx *ctx = (OpusCtx *)vp;
    uint64_t c1 = run_opus_mode(ctx->pcm_music, ctx->pcm_out, ctx->pkt,
                                OPUS_APPLICATION_AUDIO, 64000);
    uint64_t c2 = run_opus_mode(ctx->pcm_voice, ctx->pcm_out, ctx->pkt,
                                OPUS_APPLICATION_VOIP, 24000);
    return c1 ^ (c2 * UINT64_C(0x100000001b3));
}

int main(void) {
    OpusCtx ctx;
    synth_audio(&ctx);
    int rc = bench_run_harness("opus", bench_opus_iter, &ctx, 1, 7);
    free(ctx.pcm_music);
    free(ctx.pcm_voice);
    free(ctx.pcm_out);
    return rc;
}
