/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: stb media/image pipeline (stb_perlin procedural synthesis,
 * stb_image_write PNG/JPEG encoding, stb_image PNG/JPEG decoding, stb_dxt BC3/DXT5
 * texture block compression).
 */

#define STBI_NO_SIMD
#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_WRITE_IMPLEMENTATION
#define STB_PERLIN_IMPLEMENTATION
#define STB_DXT_IMPLEMENTATION

#include "../lib/bench_common.h"
#include "stb_perlin.h"
#include "stb_image.h"
#include "stb_image_write.h"
#include "stb_dxt.h"
#include <string.h>

#define IMG_W 192
#define IMG_H 192

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} MemBuf;

static void mem_write_cb(void *ctx, void *data, int size) {
    MemBuf *mb = (MemBuf *)ctx;
    if (size <= 0) return;
    size_t n = (size_t)size;
    if (mb->len + n > mb->cap) {
        size_t ncap = mb->cap ? mb->cap * 2u : 65536u;
        while (ncap < mb->len + n) ncap *= 2u;
        uint8_t *nb = (uint8_t *)realloc(mb->data, ncap);
        if (!nb) exit(1);
        mb->data = nb;
        mb->cap  = ncap;
    }
    memcpy(mb->data + mb->len, data, n);
    mb->len += n;
}

typedef struct {
    uint8_t *rgba;
    uint8_t *dxt_out;
    MemBuf   png_buf;
    MemBuf   jpg_buf;
} StbCtx;

static uint8_t clamp_u8(float v) {
    if (v <= 0.0f) return 0u;
    if (v >= 255.0f) return 255u;
    return (uint8_t)v;
}

static uint64_t bench_stb_iter(void *vp) {
    StbCtx *ctx = (StbCtx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);

    /* 1. Synthesize 192x192 RGBA procedural texture via 3D Perlin fBm */
    for (int y = 0; y < IMG_H; ++y) {
        float fy = (float)y * 0.045f;
        for (int x = 0; x < IMG_W; ++x) {
            float fx = (float)x * 0.045f;
            float n1 = stb_perlin_fbm_noise3(fx, fy, 0.35f, 2.0f, 0.5f, 4);
            float n2 = stb_perlin_turbulence_noise3(fx * 1.5f, fy * 1.5f, 1.1f, 2.0f, 0.5f, 3);
            size_t idx = (size_t)(y * IMG_W + x) * 4u;
            ctx->rgba[idx + 0] = clamp_u8(128.0f + n1 * 110.0f);
            ctx->rgba[idx + 1] = clamp_u8(40.0f + n2 * 190.0f);
            ctx->rgba[idx + 2] = clamp_u8(200.0f - n1 * 90.0f);
            ctx->rgba[idx + 3] = (uint8_t)(200 + ((x + y) & 55));
        }
    }

    /* 2. Encode to PNG in memory and decode back with stb_image */
    ctx->png_buf.len = 0;
    if (!stbi_write_png_to_func(mem_write_cb, &ctx->png_buf, IMG_W, IMG_H, 4,
                                ctx->rgba, IMG_W * 4)) {
        fprintf(stderr, "stbi_write_png_to_func failed\n");
        exit(1);
    }
    int dw = 0, dh = 0, dcomp = 0;
    unsigned char *dec_png = stbi_load_from_memory(ctx->png_buf.data, (int)ctx->png_buf.len,
                                                   &dw, &dh, &dcomp, 4);
    if (!dec_png || dw != IMG_W || dh != IMG_H ||
        memcmp(dec_png, ctx->rgba, (size_t)(IMG_W * IMG_H * 4)) != 0) {
        fprintf(stderr, "stbi_load PNG roundtrip mismatch\n");
        exit(1);
    }
    chk = bench_fnv1a(ctx->png_buf.data, ctx->png_buf.len, chk);
    stbi_image_free(dec_png);

    /* 3. Encode to JPEG in memory and decode back with stb_image (DCT + Huffman + IDCT) */
    ctx->jpg_buf.len = 0;
    if (!stbi_write_jpg_to_func(mem_write_cb, &ctx->jpg_buf, IMG_W, IMG_H, 4,
                                ctx->rgba, 85)) {
        fprintf(stderr, "stbi_write_jpg_to_func failed\n");
        exit(1);
    }
    unsigned char *dec_jpg = stbi_load_from_memory(ctx->jpg_buf.data, (int)ctx->jpg_buf.len,
                                                   &dw, &dh, &dcomp, 4);
    if (!dec_jpg || dw != IMG_W || dh != IMG_H) {
        fprintf(stderr, "stbi_load JPEG failed\n");
        exit(1);
    }
    /* Sample coarse checksum of decoded JPEG (exact integer arithmetic in stb_image) */
    uint64_t jsum = 0;
    for (int i = 0; i < IMG_W * IMG_H * 4; i += 16) {
        jsum += (uint64_t)dec_jpg[i];
    }
    chk ^= jsum * UINT64_C(0x9e3779b97f4a7c15);
    stbi_image_free(dec_jpg);

    /* 4. DXT5 (BC3) 4x4 texture block compression across the full 192x192 image */
    uint8_t block[64];
    size_t boff = 0;
    for (int by = 0; by < IMG_H; by += 4) {
        for (int bx = 0; bx < IMG_W; bx += 4) {
            for (int r = 0; r < 4; ++r) {
                memcpy(block + r * 16,
                       ctx->rgba + ((size_t)(by + r) * IMG_W + (size_t)bx) * 4u, 16u);
            }
            stb_compress_dxt_block(ctx->dxt_out + boff, block, 1, STB_DXT_NORMAL);
            boff += 16u;
        }
    }
    chk = bench_fnv1a(ctx->dxt_out, boff, chk);
    return chk;
}

int main(void) {
    StbCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.rgba = (uint8_t *)malloc((size_t)(IMG_W * IMG_H * 4));
    ctx.dxt_out = (uint8_t *)malloc((size_t)((IMG_W / 4) * (IMG_H / 4) * 16));
    if (!ctx.rgba || !ctx.dxt_out) return 1;

    int rc = bench_run_harness("stb", bench_stb_iter, &ctx, 1, 7);
    free(ctx.rgba);
    free(ctx.dxt_out);
    free(ctx.png_buf.data);
    free(ctx.jpg_buf.data);
    return rc;
}
