/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 20: QOI Lossless Image Codec (phoboslab/qoi, MIT)
 *   Upstream: phoboslab/qoi (single-header lossless pixel codec with 64-entry
 *   pixel hash table, RUN/INDEX/DIFF/LUMA/RGB/RGBA switches, and byte packing).
 *   Zero-heap static SRAM scratch allocator + portable zeroing loop across all
 *   9 embedded targets (AVR 8 KiB SRAM, MSP430, Cortex-M, RV32, RV64).
 */

#include "emb_bench.h"
#include <stdlib.h>
#include <string.h>

#if EMB_TINY
#define RGB_W    16u
#define RGB_H    16u
#define RGBA_W   16u
#define RGBA_H   14u
#define RAW_CAP  896u   /* max(16*16*3=768, 16*14*4=896) */
#define ENC_CAP  1144u  /* 16*14*5 + 22 = 1142, aligned */
#define ROUNDS   2u     /* 1 RGB + 1 RGBA */
#else
#define RGB_W    24u
#define RGB_H    24u
#define RGBA_W   20u
#define RGBA_H   20u
#define RAW_CAP  1728u  /* max(24*24*3=1728, 20*20*4=1600) */
#define ENC_CAP  2328u  /* max(24*24*4+22=2326, 20*20*5+22=2022) */
#define ROUNDS   12u    /* 6 RGB + 6 RGBA */
#endif

static uint8_t g_src[RAW_CAP];
static uint8_t g_enc_buf[ENC_CAP];
static uint8_t g_dec_buf[RAW_CAP];
static uint8_t g_enc_busy;
static uint8_t g_dec_busy;

static void *qoi_static_alloc(size_t sz) {
    if (!g_enc_busy && sz <= sizeof(g_enc_buf)) {
        g_enc_busy = 1u;
        return g_enc_buf;
    }
    if (!g_dec_busy && sz <= sizeof(g_dec_buf)) {
        g_dec_busy = 1u;
        return g_dec_buf;
    }
    return NULL;
}

static void qoi_static_free(void *p) {
    if (p == (void *)g_enc_buf) {
        g_enc_busy = 0u;
    } else if (p == (void *)g_dec_buf) {
        g_dec_busy = 0u;
    }
}

static void qoi_zero_bytes(void *p, size_t n) {
    uint8_t *b = (uint8_t *)p;
    for (size_t i = 0; i < n; ++i) {
        b[i] = 0u;
    }
}

#define QOI_NO_STDIO
#define QOI_MALLOC(sz)  qoi_static_alloc((size_t)(sz))
#define QOI_FREE(p)     qoi_static_free(p)
#define QOI_ZEROARR(a)  qoi_zero_bytes((a), sizeof(a))
#define QOI_IMPLEMENTATION

/* Upstream qoi.h assumes 32-bit int for qoi_rgba_t.v, QOI_MAGIC, and
 * qoi_read_32/qoi_write_32. On 16-bit int MCUs (AVR, MSP430), map int -> long
 * solely across qoi.h so upstream stays unmodified and exact 32-bit QOI
 * semantics hold identically across all 9 targets. */
#if defined(__AVR__) || defined(__MSP430__)
#define int long
#endif
#include "../.upstream/emb_qoi/qoi.h"
#if defined(__AVR__) || defined(__MSP430__)
#undef int
#endif

/* Deterministic synthetic pattern exercising every QOI opcode:
 *   Band 0: long constant runs (including >62 px wrap)   -> QOI_OP_RUN
 *   Band 1: smooth +-1 channel gradient                  -> QOI_OP_DIFF
 *   Band 2: medium luma-correlated gradient              -> QOI_OP_LUMA
 *   Band 3: repeating palette + sharp edges + alpha step -> QOI_OP_INDEX / RGB / RGBA */
static void fill_pattern(uint8_t *dst, uint32_t w, uint32_t h, uint8_t ch, uint8_t seed) {
    static const uint8_t pal[8][3] = {
        { 18u,  44u, 190u }, { 235u,  60u,  30u }, {  30u, 200u,  95u }, { 245u, 210u,  40u },
        { 140u,  35u, 175u }, {  25u, 185u, 215u }, { 220u, 120u,  50u }, {  65u,  70u,  80u }
    };
    uint8_t r = (uint8_t)(20u + seed * 11u);
    uint8_t g = (uint8_t)(40u + seed * 7u);
    uint8_t b = (uint8_t)(80u + seed * 13u);
    uint8_t a = 255u;
    size_t off = 0u;
    uint32_t b1 = h / 4u;
    uint32_t b2 = h / 2u;
    uint32_t b3 = (h * 3u) / 4u;

    for (uint32_t y = 0; y < h; ++y) {
        for (uint32_t x = 0; x < w; ++x) {
            if (y < b1) {
                /* Long flat runs across rows to trigger RUN including 62-px flushes */
                if ((y == 0u && x == 0u) || (y == b1 - 1u && x == (w / 2u))) {
                    r = (uint8_t)(0x33u + seed * 9u);
                    g = (uint8_t)(0x77u + y * 13u);
                    b = (uint8_t)(0xBBu - seed * 5u);
                }
                a = 255u;
            } else if (y < b2) {
                /* Gentle +-1 deltas -> QOI_OP_DIFF */
                r = (uint8_t)(r + ((x & 1u) ? 1u : 0u));
                g = (uint8_t)(g + (((x + y) & 1u) ? 255u : 1u));
                b = (uint8_t)(b + ((y & 1u) ? 1u : 255u));
                a = 255u;
            } else if (y < b3) {
                /* Medium green-correlated steps -> QOI_OP_LUMA */
                uint8_t dg = (uint8_t)((x & 1u) ? 6u : 250u);
                r = (uint8_t)(r + dg + 3u);
                g = (uint8_t)(g + dg);
                b = (uint8_t)(b + dg - 2u);
                a = 255u;
            } else {
                /* Repeating palette (INDEX), sharp contrast edges (RGB), alpha changes (RGBA) */
                if ((x & 3u) == 0u) {
                    r = (uint8_t)((x * 53u + y * 97u + seed * 29u) & 0xFFu);
                    g = (uint8_t)((x * 19u + y * 41u + seed * 61u) & 0xFFu);
                    b = (uint8_t)((x * 83u + y * 17u + seed * 43u) & 0xFFu);
                    a = (ch == 4u) ? (uint8_t)(128u + ((x + y + seed) & 7u) * 16u) : 255u;
                } else {
                    uint8_t pi = (uint8_t)(((x >> 1) + y + seed) & 7u);
                    r = pal[pi][0];
                    g = pal[pi][1];
                    b = pal[pi][2];
                    a = 255u;
                }
            }
            dst[off++] = r;
            dst[off++] = g;
            dst[off++] = b;
            if (ch == 4u) {
                dst[off++] = a;
            }
        }
    }
}

int main(void) {
    uint32_t chk = UINT32_C(2166136261);

    for (uint8_t r = 0; r < ROUNDS; ++r) {
        uint8_t ch = ((r & 1u) == 0u) ? 3u : 4u;
        uint32_t w = (ch == 3u) ? RGB_W : RGBA_W;
        uint32_t h = (ch == 3u) ? RGB_H : RGBA_H;
        size_t px_bytes = (size_t)(w * h * ch);

        fill_pattern(g_src, w, h, ch, r);

        qoi_desc enc_desc;
        enc_desc.width = w;
        enc_desc.height = h;
        enc_desc.channels = ch;
        enc_desc.colorspace = QOI_SRGB;

        int32_t enc_len = 0;
        uint8_t *enc = (uint8_t *)qoi_encode(g_src, &enc_desc, &enc_len);
        if (enc == NULL || enc_len <= 22) {
            chk = UINT32_C(0xDEAD0020);
            break;
        }

        qoi_desc dec_desc;
        dec_desc.width = 0u;
        dec_desc.height = 0u;
        dec_desc.channels = 0u;
        dec_desc.colorspace = 0u;

        uint8_t *dec = (uint8_t *)qoi_decode(enc, enc_len, &dec_desc, (int32_t)ch);
        if (dec == NULL ||
            dec_desc.width != w || dec_desc.height != h ||
            dec_desc.channels != ch || dec_desc.colorspace != QOI_SRGB ||
            memcmp(g_src, dec, px_bytes) != 0) {
            chk = UINT32_C(0xDEAD0120);
            QOI_FREE(dec);
            QOI_FREE(enc);
            break;
        }

        chk = emb_fnv1a_u32(chk, (uint32_t)enc_len);
        chk = emb_fnv1a_bytes(enc, (size_t)enc_len, chk);
        chk = emb_fnv1a_bytes(dec, px_bytes, chk);

        QOI_FREE(dec);
        QOI_FREE(enc);
    }

    emb_print_chk(chk);
    return 0;
}
