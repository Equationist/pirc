/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 01: CMSIS-DSP-Style Q15 FIR + f32 Biquad IIR Cascade
 *   Exercises fixed-point 16x16->32 MAC loops with saturation (Q15 FIR, 16 taps)
 *   plus 4-stage transposed direct-form-II single-precision biquad IIR filtering.
 */

#include "emb_bench.h"

#if EMB_TINY
#define NSAMP 64
#define NREPS 4
#else
#define NSAMP 256
#define NREPS 16
#endif

#define NTAPS 16
#define NBIQ  4

static int16_t  q_in[NSAMP + NTAPS];
static int16_t  q_out[NSAMP];
static float    f_buf[NSAMP];

static const int16_t fir_coeffs[NTAPS] = {
    -245, -412, 620, 1480, -1950, -3100, 4820, 12150,
    12150, 4820, -3100, -1950, 1480, 620, -412, -245
};

typedef struct {
    float b0, b1, b2, a1, a2;
    float s1, s2;
} Biquad;

static inline int16_t sat_q15(int32_t x) {
    if (x > 32767) return 32767;
    if (x < -32768) return -32768;
    return (int16_t)x;
}

static void fir_q15(const int16_t *in, int16_t *out, int n) {
    for (int i = 0; i < n; ++i) {
        int32_t acc = 0;
        for (int t = 0; t < NTAPS; ++t) {
            acc += (int32_t)in[i + t] * (int32_t)fir_coeffs[t];
        }
        out[i] = sat_q15((acc + 16384) >> 15);
    }
}

static void biquad_cascade_f32(Biquad *st, int nstages, float *buf, int n) {
    for (int k = 0; k < nstages; ++k) {
        float b0 = st[k].b0, b1 = st[k].b1, b2 = st[k].b2;
        float a1 = st[k].a1, a2 = st[k].a2;
        float s1 = st[k].s1, s2 = st[k].s2;
        for (int i = 0; i < n; ++i) {
            float x = buf[i];
            float y = b0 * x + s1;
            s1 = b1 * x - a1 * y + s2;
            s2 = b2 * x - a2 * y;
            buf[i] = y;
        }
        st[k].s1 = s1;
        st[k].s2 = s2;
    }
}

int main(void) {
    uint32_t seed = UINT32_C(0x12345678);
    for (int i = 0; i < NSAMP + NTAPS; ++i) {
        seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
        q_in[i] = (int16_t)((seed >> 17) - 16384u);
    }

    Biquad biq[NBIQ] = {
        { 0.2512f, 0.5024f, 0.2512f, -0.1716f, 0.1764f, 0.0f, 0.0f },
        { 0.1980f, 0.3960f, 0.1980f, -0.3510f, 0.1430f, 0.0f, 0.0f },
        { 0.1425f, 0.2850f, 0.1425f, -0.5820f, 0.1520f, 0.0f, 0.0f },
        { 0.0950f, 0.1900f, 0.0950f, -0.7410f, 0.1210f, 0.0f, 0.0f }
    };

    uint32_t chk = UINT32_C(2166136261);
    for (int r = 0; r < NREPS; ++r) {
        fir_q15(q_in, q_out, NSAMP);
        for (int i = 0; i < NSAMP; ++i) {
            f_buf[i] = (float)q_out[i] * (1.0f / 32768.0f);
        }
        biquad_cascade_f32(biq, NBIQ, f_buf, NSAMP);
        for (int i = 0; i < NSAMP; i += 4) {
            int32_t qi = (int32_t)(f_buf[i] * 10000.0f);
            chk = emb_fnv1a_u32(chk, (uint32_t)qi ^ (uint32_t)(uint16_t)q_out[i]);
        }
        q_in[r % NSAMP] = (int16_t)(q_in[r % NSAMP] ^ 0x0555);
    }
    emb_print_chk(chk);
    return 0;
}
