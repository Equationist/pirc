/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 10: CMSIS-NN / TFLite-Micro Style Int8 Quantized Inference
 *   Microcontroller TinyML keyword/anomaly classifier: 1D quantized Conv,
 *   depthwise-separable Conv (DW 3x1 + PW 1x1), per-channel fixed-point
 *   requantization with rounding, ReLU6 clamp, global avg pooling, and FC head.
 */

#include "emb_bench.h"

#if EMB_TINY
#define T_LEN  16
#define C_IN   4
#define C_HID  8
#define N_CLS  4
#define NREPS  3
#else
#define T_LEN  48
#define C_IN   6
#define C_HID  16
#define N_CLS  8
#define NREPS  12
#endif

static int8_t  x_in[T_LEN][C_IN];
static int8_t  act_a[T_LEN][C_HID];
static int8_t  act_b[T_LEN][C_HID];

static int8_t  w_conv1[C_HID][3][C_IN];
static int32_t b_conv1[C_HID];
static int8_t  w_dw[C_HID][3];
static int32_t b_dw[C_HID];
static int8_t  w_pw[C_HID][C_HID];
static int32_t b_pw[C_HID];
static int8_t  w_fc[N_CLS][C_HID];
static int32_t b_fc[N_CLS];
static int32_t ch_mult[C_HID];

static inline int8_t requant_relu6(int32_t acc, int32_t mult, int shift) {
    /* Fixed-point symmetric scaling with rounding + ReLU6 clamp [0, 64] */
    int32_t scaled = (acc * mult + (1 << (shift - 1))) >> shift;
    if (scaled < 0) return 0;
    if (scaled > 64) return 64;
    return (int8_t)scaled;
}

static void init_model(void) {
    uint32_t s = UINT32_C(0x13572468);
    for (int oc = 0; oc < C_HID; ++oc) {
        ch_mult[oc] = 9 + (oc & 7);
        b_conv1[oc] = (int32_t)((oc * 31) % 120) - 60;
        b_dw[oc]    = (int32_t)((oc * 19) % 80) - 40;
        b_pw[oc]    = (int32_t)((oc * 23) % 90) - 45;
        for (int k = 0; k < 3; ++k) {
            s = s * UINT32_C(1664525) + UINT32_C(1013904223);
            w_dw[oc][k] = (int8_t)((int32_t)((s >> 24) & 63u) - 32);
            for (int ic = 0; ic < C_IN; ++ic) {
                s = s * UINT32_C(1664525) + UINT32_C(1013904223);
                w_conv1[oc][k][ic] = (int8_t)((int32_t)((s >> 24) & 63u) - 32);
            }
        }
        for (int ic = 0; ic < C_HID; ++ic) {
            s = s * UINT32_C(1664525) + UINT32_C(1013904223);
            w_pw[oc][ic] = (int8_t)((int32_t)((s >> 24) & 63u) - 32);
        }
    }
    for (int c = 0; c < N_CLS; ++c) {
        b_fc[c] = (c - 2) * 15;
        for (int h = 0; h < C_HID; ++h) {
            s = s * UINT32_C(1664525) + UINT32_C(1013904223);
            w_fc[c][h] = (int8_t)((int32_t)((s >> 24) & 63u) - 32);
        }
    }
}

static void conv1d_int8(void) {
    for (int t = 0; t < T_LEN; ++t) {
        for (int oc = 0; oc < C_HID; ++oc) {
            int32_t acc = b_conv1[oc];
            for (int k = 0; k < 3; ++k) {
                int ti = t + k - 1;
                if (ti < 0 || ti >= T_LEN) continue;
                for (int ic = 0; ic < C_IN; ++ic) {
                    acc += (int32_t)x_in[ti][ic] * (int32_t)w_conv1[oc][k][ic];
                }
            }
            act_a[t][oc] = requant_relu6(acc, ch_mult[oc], 10);
        }
    }
}

static void dw_pw_conv_int8(void) {
    /* Depthwise 3x1 */
    for (int t = 0; t < T_LEN; ++t) {
        for (int c = 0; c < C_HID; ++c) {
            int32_t acc = b_dw[c];
            for (int k = 0; k < 3; ++k) {
                int ti = t + k - 1;
                if (ti < 0 || ti >= T_LEN) continue;
                acc += (int32_t)act_a[ti][c] * (int32_t)w_dw[c][k];
            }
            act_b[t][c] = requant_relu6(acc, ch_mult[c], 9);
        }
    }
    /* Pointwise 1x1 + residual skip */
    for (int t = 0; t < T_LEN; ++t) {
        for (int oc = 0; oc < C_HID; ++oc) {
            int32_t acc = b_pw[oc];
            for (int ic = 0; ic < C_HID; ++ic) {
                acc += (int32_t)act_b[t][ic] * (int32_t)w_pw[oc][ic];
            }
            int32_t y = (int32_t)requant_relu6(acc, ch_mult[oc], 10) + (int32_t)act_a[t][oc];
            act_a[t][oc] = (int8_t)(y > 127 ? 127 : y);
        }
    }
}

int main(void) {
    init_model();
    uint32_t seed = UINT32_C(0x98765432);
    uint32_t chk  = UINT32_C(2166136261);

    for (int r = 0; r < NREPS; ++r) {
        for (int t = 0; t < T_LEN; ++t) {
            for (int ic = 0; ic < C_IN; ++ic) {
                seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
                x_in[t][ic] = (int8_t)((int32_t)((seed >> 24) & 127u) - 64);
            }
        }

        conv1d_int8();
        dw_pw_conv_int8();

        /* Global average pool over time */
        int8_t pooled[C_HID];
        for (int h = 0; h < C_HID; ++h) {
            int32_t sum = 0;
            for (int t = 0; t < T_LEN; ++t) sum += (int32_t)act_a[t][h];
            pooled[h] = (int8_t)(sum / T_LEN);
        }

        /* Fully-connected classifier + argmax */
        int best_cls = 0;
        int32_t best_val = -2147483647;
        for (int c = 0; c < N_CLS; ++c) {
            int32_t acc = b_fc[c];
            for (int h = 0; h < C_HID; ++h) {
                acc += (int32_t)pooled[h] * (int32_t)w_fc[c][h];
            }
            chk = emb_fnv1a_u32(chk, (uint32_t)acc);
            if (acc > best_val) { best_val = acc; best_cls = c; }
        }
        chk = emb_fnv1a_u32(chk, (uint32_t)best_cls);
    }

    emb_print_chk(chk);
    return 0;
}
