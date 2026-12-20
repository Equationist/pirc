/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: libpng (PNG Reference Library encode + decode in memory,
 * exercising Paeth/Sub/Up/Avg scanline filtering, CRC32, and zlib DEFLATE/inflate).
 */

#include "../lib/bench_common.h"
#include "png.h"
#include <string.h>

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
    size_t   pos;
} MemBuf;

static void mem_write_cb(png_structp png_ptr, png_bytep src, png_size_t n) {
    MemBuf *mb = (MemBuf *)png_get_io_ptr(png_ptr);
    if (mb->len + n > mb->cap) {
        fprintf(stderr, "libpng write buffer overflow\n");
        exit(1);
    }
    memcpy(mb->data + mb->len, src, n);
    mb->len += n;
}

static void mem_flush_cb(png_structp png_ptr) {
    (void)png_ptr;
}

static void mem_read_cb(png_structp png_ptr, png_bytep dst, png_size_t n) {
    MemBuf *mb = (MemBuf *)png_get_io_ptr(png_ptr);
    if (mb->pos + n > mb->len) {
        fprintf(stderr, "libpng read buffer underflow\n");
        exit(1);
    }
    memcpy(dst, mb->data + mb->pos, n);
    mb->pos += n;
}

typedef struct {
    uint32_t w;
    uint32_t h;
    uint8_t *rgba;
    uint8_t *decoded;
    png_bytep *rows_in;
    png_bytep *rows_out;
    MemBuf   png_buf;
} PngCtx;

static void synth_image(uint8_t *rgba, uint32_t w, uint32_t h) {
    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            size_t off = ((size_t)y * (size_t)w + (size_t)x) * 4u;
            uint32_t v = (x * 7u + y * 13u) ^ ((x >> 2u) * (y >> 2u));
            uint8_t r = (uint8_t)((x * 255u / w) ^ ((v & 31u) << 1u));
            uint8_t g = (uint8_t)((y * 255u / h) + (uint8_t)((x ^ y) & 15u));
            uint8_t b = (uint8_t)(((x + y) * 127u / (w + h)) + ((v >> 3u) & 31u));
            uint8_t a = (uint8_t)(200u + ((x + y * 3u) & 55u));
            rgba[off + 0] = r;
            rgba[off + 1] = g;
            rgba[off + 2] = b;
            rgba[off + 3] = a;
        }
    }
}

static uint64_t bench_libpng_iter(void *vp) {
    PngCtx *ctx = (PngCtx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);

    for (int rep = 0; rep < 2; ++rep) {
        /* 1. Encode RGBA to PNG in memory */
        ctx->png_buf.len = 0;
        ctx->png_buf.pos = 0;
        png_structp wp = png_create_write_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
        png_infop wi = png_create_info_struct(wp);
        if (!wp || !wi || setjmp(png_jmpbuf(wp))) {
            fprintf(stderr, "libpng write failed\n");
            exit(1);
        }
        png_set_write_fn(wp, &ctx->png_buf, mem_write_cb, mem_flush_cb);
        png_set_compression_level(wp, rep == 0 ? 4 : 6);
        png_set_IHDR(wp, wi, ctx->w, ctx->h, 8, PNG_COLOR_TYPE_RGBA,
                     PNG_INTERLACE_NONE, PNG_COMPRESSION_TYPE_DEFAULT,
                     PNG_FILTER_TYPE_DEFAULT);
        png_write_info(wp, wi);
        png_write_image(wp, ctx->rows_in);
        png_write_end(wp, NULL);
        png_destroy_write_struct(&wp, &wi);

        chk = bench_fnv1a(ctx->png_buf.data, ctx->png_buf.len, chk);

        /* 2. Decode PNG from memory (3x to weight inflate + unfiltering) */
        for (int dec = 0; dec < 3; ++dec) {
            ctx->png_buf.pos = 0;
            png_structp rp = png_create_read_struct(PNG_LIBPNG_VER_STRING, NULL, NULL, NULL);
            png_infop ri = png_create_info_struct(rp);
            if (!rp || !ri || setjmp(png_jmpbuf(rp))) {
                fprintf(stderr, "libpng read failed\n");
                exit(1);
            }
            png_set_read_fn(rp, &ctx->png_buf, mem_read_cb);
            png_read_info(rp, ri);
            png_uint_32 rw = png_get_image_width(rp, ri);
            png_uint_32 rh = png_get_image_height(rp, ri);
            if (rw != ctx->w || rh != ctx->h) {
                fprintf(stderr, "libpng dimension mismatch\n");
                exit(1);
            }
            png_read_image(rp, ctx->rows_out);
            png_read_end(rp, NULL);
            png_destroy_read_struct(&rp, &ri, NULL);

            if (dec == 0 && memcmp(ctx->rgba, ctx->decoded, (size_t)ctx->w * ctx->h * 4u) != 0) {
                fprintf(stderr, "libpng pixel round-trip mismatch\n");
                exit(1);
            }
            chk = bench_fnv1a(ctx->decoded, (size_t)ctx->w * ctx->h * 4u, chk);
        }
    }
    return chk;
}

int main(void) {
    PngCtx ctx;
    ctx.w = 256u;
    ctx.h = 256u;
    size_t img_bytes = (size_t)ctx.w * (size_t)ctx.h * 4u;
    ctx.rgba     = (uint8_t *)malloc(img_bytes);
    ctx.decoded  = (uint8_t *)malloc(img_bytes);
    ctx.rows_in  = (png_bytep *)malloc(ctx.h * sizeof(png_bytep));
    ctx.rows_out = (png_bytep *)malloc(ctx.h * sizeof(png_bytep));
    ctx.png_buf.cap  = img_bytes + 65536u;
    ctx.png_buf.data = (uint8_t *)malloc(ctx.png_buf.cap);
    ctx.png_buf.len  = 0;
    ctx.png_buf.pos  = 0;
    if (!ctx.rgba || !ctx.decoded || !ctx.rows_in || !ctx.rows_out || !ctx.png_buf.data) return 1;

    synth_image(ctx.rgba, ctx.w, ctx.h);
    for (uint32_t y = 0; y < ctx.h; ++y) {
        ctx.rows_in[y]  = ctx.rgba + (size_t)y * ctx.w * 4u;
        ctx.rows_out[y] = ctx.decoded + (size_t)y * ctx.w * 4u;
    }

    int rc = bench_run_harness("libpng", bench_libpng_iter, &ctx, 1, 7);
    free(ctx.rgba);
    free(ctx.decoded);
    free(ctx.rows_in);
    free(ctx.rows_out);
    free(ctx.png_buf.data);
    return rc;
}
