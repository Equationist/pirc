/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 05: Heatshrink-Style Small-Window LZSS OTA Codec
 *   Bit-packed LZSS compressor + decompressor designed for tiny SRAM budgets
 *   (256-byte sliding window, 16-byte max match — authentic MCU OTA firmware workload).
 */

#include "emb_bench.h"

#if EMB_TINY
#define IN_LEN  256
#define NREPS   4
#else
#define IN_LEN  1024
#define NREPS   16
#endif

static uint8_t src[IN_LEN];
static uint8_t cmp[IN_LEN + IN_LEN / 4 + 32];
static uint8_t dst[IN_LEN];

typedef struct {
    uint8_t *buf;
    size_t   byte_pos;
    uint8_t  bit_pos;
    uint8_t  cur;
} BitWriter;

static void bw_put(BitWriter *bw, uint32_t val, int nbits) {
    for (int i = nbits - 1; i >= 0; --i) {
        bw->cur = (uint8_t)((bw->cur << 1) | ((val >> i) & 1u));
        bw->bit_pos++;
        if (bw->bit_pos == 8u) {
            bw->buf[bw->byte_pos++] = bw->cur;
            bw->cur = 0u;
            bw->bit_pos = 0u;
        }
    }
}

static size_t bw_flush(BitWriter *bw) {
    if (bw->bit_pos > 0u) {
        bw->buf[bw->byte_pos++] = (uint8_t)(bw->cur << (8u - bw->bit_pos));
        bw->cur = 0u;
        bw->bit_pos = 0u;
    }
    return bw->byte_pos;
}

typedef struct {
    const uint8_t *buf;
    size_t         byte_pos;
    uint8_t        bit_pos;
} BitReader;

static uint32_t br_get(BitReader *br, int nbits) {
    uint32_t v = 0u;
    for (int i = 0; i < nbits; ++i) {
        uint8_t bit = (uint8_t)((br->buf[br->byte_pos] >> (7u - br->bit_pos)) & 1u);
        v = (v << 1) | bit;
        br->bit_pos++;
        if (br->bit_pos == 8u) {
            br->bit_pos = 0u;
            br->byte_pos++;
        }
    }
    return v;
}

static size_t lzss_compress(const uint8_t *in, size_t len, uint8_t *out) {
    BitWriter bw = { out, 0u, 0u, 0u };
    size_t pos = 0u;
    while (pos < len) {
        size_t win_start = (pos > 255u) ? (pos - 255u) : 0u;
        size_t best_len = 0u;
        size_t best_dist = 0u;
        size_t max_l = len - pos;
        if (max_l > 17u) max_l = 17u;
        if (max_l >= 3u) {
            uint8_t c0 = in[pos], c1 = in[pos + 1u];
            for (size_t cand = win_start; cand < pos; ++cand) {
                if (in[cand] == c0 && in[cand + 1u] == c1) {
                    size_t l = 2u;
                    while (l < max_l && in[cand + l] == in[pos + l]) l++;
                    if (l > best_len) {
                        best_len = l;
                        best_dist = pos - cand;
                        if (l == max_l) break;
                    }
                }
            }
        }
        if (best_len >= 3u) {
            bw_put(&bw, 0u, 1); /* backreference tag = 0 */
            bw_put(&bw, (uint32_t)(best_dist - 1u), 8);
            bw_put(&bw, (uint32_t)(best_len - 3u), 4);
            pos += best_len;
        } else {
            bw_put(&bw, 1u, 1); /* literal tag = 1 */
            bw_put(&bw, in[pos], 8);
            pos++;
        }
    }
    return bw_flush(&bw);
}

static void lzss_decompress(const uint8_t *in, uint8_t *out, size_t expected_len) {
    BitReader br = { in, 0u, 0u };
    size_t pos = 0u;
    while (pos < expected_len) {
        uint32_t tag = br_get(&br, 1);
        if (tag == 1u) {
            out[pos++] = (uint8_t)br_get(&br, 8);
        } else {
            size_t dist = (size_t)br_get(&br, 8) + 1u;
            size_t len  = (size_t)br_get(&br, 4) + 3u;
            for (size_t k = 0u; k < len && pos < expected_len; ++k) {
                out[pos] = out[pos - dist];
                pos++;
            }
        }
    }
}

int main(void) {
    static const char pat[] = "OTA_FW_BLOCK:sensor=42,temp=23.5,ok!\n";
    uint32_t seed = UINT32_C(0x5a5a1234);
    for (int i = 0; i < IN_LEN; ++i) {
        if ((i & 31) < 22) {
            src[i] = (uint8_t)pat[i % (int)(sizeof(pat) - 1)];
        } else {
            seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
            src[i] = (uint8_t)(seed >> 24);
        }
    }

    uint32_t chk = UINT32_C(2166136261);
    for (int r = 0; r < NREPS; ++r) {
        src[r % IN_LEN] ^= (uint8_t)(r + 1);
        size_t clen = lzss_compress(src, IN_LEN, cmp);
        lzss_decompress(cmp, dst, IN_LEN);
        uint32_t ok = 1u;
        for (int i = 0; i < IN_LEN; ++i) {
            if (src[i] != dst[i]) { ok = 0u; break; }
        }
        chk = emb_fnv1a_u32(chk, (uint32_t)clen ^ (ok << 24));
        chk = emb_fnv1a_bytes(cmp, clen < 32u ? clen : 32u, chk);
    }
    emb_print_chk(chk);
    return 0;
}
