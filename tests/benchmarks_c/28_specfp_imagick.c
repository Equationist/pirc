/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECfp-2017 inspired: 538/638.imagick (Image Processing / HDR Filtering).
 * Floating-point RGBA HDR image pipeline: 9-tap separable Gaussian blur,
 * unsharp mask sharpening, 3x3 color-matrix grading, and Sobel edge magnitude.
 */
#include <math.h>
#include "bench_c_harness.h"

enum { IW = 256, IH = 192, NPIX = IW * IH };

static float img_r[NPIX], img_g[NPIX], img_b[NPIX];
static float tmp_r[NPIX], tmp_g[NPIX], tmp_b[NPIX];
static float blr_r[NPIX], blr_g[NPIX], blr_b[NPIX];

static const float g_kern[9] = {
    0.0162162f, 0.0540541f, 0.1216216f, 0.1945946f, 0.2270270f,
    0.1945946f, 0.1216216f, 0.0540541f, 0.0162162f
};

static void blur_horiz(const float *src, float *dst) {
    for (int y = 0; y < IH; ++y) {
        int row = y * IW;
        for (int x = 0; x < IW; ++x) {
            float acc = 0.0f;
            for (int k = -4; k <= 4; ++k) {
                int sx = x + k;
                if (sx < 0) sx = 0;
                else if (sx >= IW) sx = IW - 1;
                acc += src[row + sx] * g_kern[k + 4];
            }
            dst[row + x] = acc;
        }
    }
}

static void blur_vert(const float *src, float *dst) {
    for (int y = 0; y < IH; ++y) {
        int row = y * IW;
        for (int x = 0; x < IW; ++x) {
            float acc = 0.0f;
            for (int k = -4; k <= 4; ++k) {
                int sy = y + k;
                if (sy < 0) sy = 0;
                else if (sy >= IH) sy = IH - 1;
                acc += src[sy * IW + x] * g_kern[k + 4];
            }
            dst[row + x] = acc;
        }
    }
}

static uint64_t bench_kernel(void) {
    for (int y = 0; y < IH; ++y) {
        float fy = (float)y / (float)IH;
        int row = y * IW;
        for (int x = 0; x < IW; ++x) {
            float fx = (float)x / (float)IW;
            float cx = fx - 0.5f, cy = fy - 0.5f;
            float ring = 0.5f + 0.5f * sinf(28.0f * sqrtf(cx * cx + cy * cy + 0.001f));
            img_r[row + x] = 0.2f + 0.7f * fx * ring;
            img_g[row + x] = 0.15f + 0.75f * fy * (1.0f - 0.5f * ring);
            img_b[row + x] = 0.3f + 0.6f * ((fx + fy) * 0.5f);
        }
    }

    for (int pass = 0; pass < 3; ++pass) {
        blur_horiz(img_r, tmp_r); blur_vert(tmp_r, blr_r);
        blur_horiz(img_g, tmp_g); blur_vert(tmp_g, blr_g);
        blur_horiz(img_b, tmp_b); blur_vert(tmp_b, blr_b);

        /* Unsharp mask + 3x3 color transform + tone mapping */
        for (int i = 0; i < NPIX; ++i) {
            float sr = img_r[i] + 0.65f * (img_r[i] - blr_r[i]);
            float sg = img_g[i] + 0.65f * (img_g[i] - blr_g[i]);
            float sb = img_b[i] + 0.65f * (img_b[i] - blr_b[i]);
            float nr = 0.92f * sr + 0.06f * sg + 0.02f * sb;
            float ng = 0.04f * sr + 0.91f * sg + 0.05f * sb;
            float nb = 0.03f * sr + 0.05f * sg + 0.92f * sb;
            if (nr < 0.0f) nr = 0.0f; else if (nr > 1.0f) nr = 1.0f;
            if (ng < 0.0f) ng = 0.0f; else if (ng > 1.0f) ng = 1.0f;
            if (nb < 0.0f) nb = 0.0f; else if (nb > 1.0f) nb = 1.0f;
            img_r[i] = nr;
            img_g[i] = ng;
            img_b[i] = nb;
        }
    }

    /* Sobel edge magnitude on luminance */
    double edge_sum = 0.0;
    for (int y = 1; y < IH - 1; ++y) {
        for (int x = 1; x < IW - 1; ++x) {
            float l00 = 0.299f * img_r[(y-1)*IW + (x-1)] + 0.587f * img_g[(y-1)*IW + (x-1)] + 0.114f * img_b[(y-1)*IW + (x-1)];
            float l01 = 0.299f * img_r[(y-1)*IW + x]     + 0.587f * img_g[(y-1)*IW + x]     + 0.114f * img_b[(y-1)*IW + x];
            float l02 = 0.299f * img_r[(y-1)*IW + (x+1)] + 0.587f * img_g[(y-1)*IW + (x+1)] + 0.114f * img_b[(y-1)*IW + (x+1)];
            float l10 = 0.299f * img_r[y*IW     + (x-1)] + 0.587f * img_g[y*IW     + (x-1)] + 0.114f * img_b[y*IW     + (x-1)];
            float l12 = 0.299f * img_r[y*IW     + (x+1)] + 0.587f * img_g[y*IW     + (x+1)] + 0.114f * img_b[y*IW     + (x+1)];
            float l20 = 0.299f * img_r[(y+1)*IW + (x-1)] + 0.587f * img_g[(y+1)*IW + (x-1)] + 0.114f * img_b[(y+1)*IW + (x-1)];
            float l21 = 0.299f * img_r[(y+1)*IW + x]     + 0.587f * img_g[(y+1)*IW + x]     + 0.114f * img_b[(y+1)*IW + x];
            float l22 = 0.299f * img_r[(y+1)*IW + (x+1)] + 0.587f * img_g[(y+1)*IW + (x+1)] + 0.114f * img_b[(y+1)*IW + (x+1)];
            float gx = -l00 + l02 - 2.0f * l10 + 2.0f * l12 - l20 + l22;
            float gy = -l00 - 2.0f * l01 - l02 + l20 + 2.0f * l21 + l22;
            edge_sum += (double)sqrtf(gx * gx + gy * gy);
        }
    }
    int64_t q = (int64_t)(edge_sum * 10.0);
    return (uint64_t)q;
}
