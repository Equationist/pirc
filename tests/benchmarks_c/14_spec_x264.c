/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECint-2017 inspired: 525/625.x264 (H.264 video compression kernels).
 * Combines 16x16 macroblock motion-estimation SAD, 4x4 Hadamard SATD,
 * 4x4 H.264 integer forward/inverse DCT + quantization over a 384x256 luma
 * frame pair (tight 2D integer loops, butterflies, auto-vec / unroll; pure C99).
 */
#include <string.h>
#include "bench_c_harness.h"

#define FRAME_W 384
#define FRAME_H 256
#define STRIDE  FRAME_W

static inline int32_t iabs32(int32_t x) {
    return x < 0 ? -x : x;
}

static uint32_t pixel_sad_16x16(const uint8_t * restrict cur,
                                const uint8_t * restrict ref,
                                int stride) {
    uint32_t sum = 0;
    for (int y = 0; y < 16; ++y) {
        const uint8_t *c = cur + y * stride;
        const uint8_t *r = ref + y * stride;
        for (int x = 0; x < 16; ++x) {
            int32_t d = (int32_t)c[x] - (int32_t)r[x];
            sum += (uint32_t)(d < 0 ? -d : d);
        }
    }
    return sum;
}

static uint32_t pixel_satd_4x4(const uint8_t * restrict cur,
                               const uint8_t * restrict ref,
                               int stride) {
    int32_t diff[16];
    for (int y = 0; y < 4; ++y) {
        const uint8_t *c = cur + y * stride;
        const uint8_t *r = ref + y * stride;
        int32_t d0 = (int32_t)c[0] - (int32_t)r[0];
        int32_t d1 = (int32_t)c[1] - (int32_t)r[1];
        int32_t d2 = (int32_t)c[2] - (int32_t)r[2];
        int32_t d3 = (int32_t)c[3] - (int32_t)r[3];
        int32_t a0 = d0 + d1, a1 = d0 - d1;
        int32_t a2 = d2 + d3, a3 = d2 - d3;
        diff[y * 4 + 0] = a0 + a2;
        diff[y * 4 + 1] = a1 + a3;
        diff[y * 4 + 2] = a0 - a2;
        diff[y * 4 + 3] = a1 - a3;
    }
    uint32_t satd = 0;
    for (int x = 0; x < 4; ++x) {
        int32_t t0 = diff[0 + x], t1 = diff[4 + x];
        int32_t t2 = diff[8 + x], t3 = diff[12 + x];
        int32_t a0 = t0 + t1, a1 = t0 - t1;
        int32_t a2 = t2 + t3, a3 = t2 - t3;
        satd += (uint32_t)iabs32(a0 + a2);
        satd += (uint32_t)iabs32(a1 + a3);
        satd += (uint32_t)iabs32(a0 - a2);
        satd += (uint32_t)iabs32(a1 - a3);
    }
    return (satd + 1u) >> 1;
}

static uint32_t pixel_satd_16x16(const uint8_t * restrict cur,
                                 const uint8_t * restrict ref,
                                 int stride) {
    uint32_t total = 0;
    for (int by = 0; by < 16; by += 4) {
        for (int bx = 0; bx < 16; bx += 4) {
            total += pixel_satd_4x4(cur + by * stride + bx, ref + by * stride + bx, stride);
        }
    }
    return total;
}

/* H.264 4x4 integer DCT + quantization + dequantization residual energy */
static int64_t dct4x4_quant_block(const uint8_t * restrict cur,
                                  const uint8_t * restrict ref,
                                  int stride, int16_t * restrict out) {
    int32_t tmp[16];
    for (int y = 0; y < 4; ++y) {
        const uint8_t *c = cur + y * stride;
        const uint8_t *r = ref + y * stride;
        int32_t d0 = (int32_t)c[0] - (int32_t)r[0];
        int32_t d1 = (int32_t)c[1] - (int32_t)r[1];
        int32_t d2 = (int32_t)c[2] - (int32_t)r[2];
        int32_t d3 = (int32_t)c[3] - (int32_t)r[3];
        int32_t s03 = d0 + d3, d03 = d0 - d3;
        int32_t s12 = d1 + d2, d12 = d1 - d2;
        tmp[y * 4 + 0] = s03 + s12;
        tmp[y * 4 + 1] = 2 * d03 + d12;
        tmp[y * 4 + 2] = s03 - s12;
        tmp[y * 4 + 3] = d03 - 2 * d12;
    }

    int64_t energy = 0;
    for (int x = 0; x < 4; ++x) {
        int32_t t0 = tmp[0 + x], t1 = tmp[4 + x];
        int32_t t2 = tmp[8 + x], t3 = tmp[12 + x];
        int32_t s03 = t0 + t3, d03 = t0 - t3;
        int32_t s12 = t1 + t2, d12 = t1 - t2;
        int32_t c0 = s03 + s12;
        int32_t c1 = 2 * d03 + d12;
        int32_t c2 = s03 - s12;
        int32_t c3 = d03 - 2 * d12;
        int16_t q0 = (int16_t)((c0 * 13107 + (c0 >= 0 ? 10922 : -10922)) / 32768);
        int16_t q1 = (int16_t)((c1 * 8066  + (c1 >= 0 ? 10922 : -10922)) / 32768);
        int16_t q2 = (int16_t)((c2 * 13107 + (c2 >= 0 ? 10922 : -10922)) / 32768);
        int16_t q3 = (int16_t)((c3 * 8066  + (c3 >= 0 ? 10922 : -10922)) / 32768);
        out[0 + x] = q0;
        out[4 + x] = q1;
        out[8 + x] = q2;
        out[12 + x] = q3;
        energy += (int64_t)q0 * q0 + (int64_t)q1 * q1 + (int64_t)q2 * q2 + (int64_t)q3 * q3;
    }
    return energy;
}

static uint64_t bench_kernel(void) {
    static uint8_t *cur_frame = NULL;
    static uint8_t *ref_frame = NULL;
    if (!cur_frame) {
        cur_frame = (uint8_t *)malloc(FRAME_W * FRAME_H);
        ref_frame = (uint8_t *)malloc(FRAME_W * FRAME_H);
        for (int y = 0; y < FRAME_H; ++y) {
            for (int x = 0; x < FRAME_W; ++x) {
                uint32_t v = (uint32_t)((x * 3 + y * 5 + ((x ^ y) << 1)) & 255);
                ref_frame[y * STRIDE + x] = (uint8_t)v;
                int sx = (x + 3) % FRAME_W;
                int sy = (y + 2) % FRAME_H;
                uint32_t cv = (uint32_t)((sx * 3 + sy * 5 + ((sx ^ sy) << 1) + ((x + y) & 7)) & 255);
                cur_frame[y * STRIDE + x] = (uint8_t)cv;
            }
        }
    }

    uint64_t checksum = 0;
    int16_t qbuf[16];

    /* Motion search + SATD refinement + DCT/quantize per 16x16 macroblock */
    for (int frame = 0; frame < 3; ++frame)
    for (int mby = 16; mby < FRAME_H - 16; mby += 16) {
        for (int mbx = 16; mbx < FRAME_W - 16; mbx += 16) {
            const uint8_t *cur_mb = cur_frame + mby * STRIDE + mbx;
            uint32_t best_sad = 0xFFFFFFFFu;
            int best_dx = 0, best_dy = 0;

            /* 9x9 coarse-to-fine motion search */
            for (int dy = -6; dy <= 6; dy += 2) {
                for (int dx = -6; dx <= 6; dx += 2) {
                    const uint8_t *ref_mb = ref_frame + (mby + dy) * STRIDE + (mbx + dx);
                    uint32_t s = pixel_sad_16x16(cur_mb, ref_mb, STRIDE);
                    if (s < best_sad) {
                        best_sad = s;
                        best_dx = dx;
                        best_dy = dy;
                    }
                }
            }

            /* 3x3 SATD refinement around best MV */
            uint32_t best_satd = 0xFFFFFFFFu;
            int ref_dx = best_dx, ref_dy = best_dy;
            for (int dy = -1; dy <= 1; ++dy) {
                for (int dx = -1; dx <= 1; ++dx) {
                    int cx = best_dx + dx, cy = best_dy + dy;
                    const uint8_t *ref_mb = ref_frame + (mby + cy) * STRIDE + (mbx + cx);
                    uint32_t s = pixel_satd_16x16(cur_mb, ref_mb, STRIDE);
                    if (s < best_satd) {
                        best_satd = s;
                        ref_dx = cx;
                        ref_dy = cy;
                    }
                }
            }

            /* Forward 4x4 DCT + quantize on the winning residual macroblock */
            const uint8_t *win_ref = ref_frame + (mby + ref_dy) * STRIDE + (mbx + ref_dx);
            int64_t mb_energy = 0;
            for (int by = 0; by < 16; by += 4) {
                for (int bx = 0; bx < 16; bx += 4) {
                    mb_energy += dct4x4_quant_block(cur_mb + by * STRIDE + bx,
                                                    win_ref + by * STRIDE + bx,
                                                    STRIDE, qbuf);
                }
            }
            checksum = checksum * 131u + (uint64_t)best_sad + ((uint64_t)best_satd << 8) +
                       (uint64_t)mb_energy + (uint64_t)((ref_dx + 16) * 33 + (ref_dy + 16));
        }
    }
    return checksum;
}
