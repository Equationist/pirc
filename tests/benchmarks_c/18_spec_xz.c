/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECint-2017 inspired: 557/657.xz (LZMA2 general data compression).
 * LZ77 hash-chain match finder coupled with an LZMA-style adaptive binary
 * range encoder + decoder round-trip verifier over 256 KB structured data
 * (hash chains, byte matching, branchy range coding, 32/64-bit math; pure C99).
 */
#include <string.h>
#include "bench_c_harness.h"

#define LZ_WIN_BITS   15
#define LZ_WIN_SIZE   (1u << LZ_WIN_BITS)
#define LZ_WIN_MASK   (LZ_WIN_SIZE - 1u)
#define LZ_HASH_BITS  14
#define LZ_HASH_SIZE  (1u << LZ_HASH_BITS)
#define LZ_HASH_MASK  (LZ_HASH_SIZE - 1u)
#define LZ_MAX_CHAIN  24
#define LZ_MAX_MATCH  64

#define RC_PROB_BITS  11
#define RC_PROB_INIT  (1u << (RC_PROB_BITS - 1))
#define RC_TOP        UINT32_C(0x01000000)

typedef struct {
    uint64_t low;
    uint32_t range;
    uint32_t cache_size;
    uint8_t  cache;
    uint8_t *out;
    size_t   pos;
    size_t   cap;
} RangeEnc;

static void rc_enc_init(RangeEnc *rc, uint8_t *out, size_t cap) {
    rc->low = 0;
    rc->range = 0xFFFFFFFFu;
    rc->cache_size = 1;
    rc->cache = 0;
    rc->out = out;
    rc->pos = 0;
    rc->cap = cap;
}

static void rc_enc_shift(RangeEnc *rc) {
    if ((uint32_t)rc->low < 0xFF000000u || (uint32_t)(rc->low >> 32) != 0u) {
        uint8_t temp = rc->cache;
        do {
            if (rc->pos < rc->cap) rc->out[rc->pos++] = (uint8_t)(temp + (uint8_t)(rc->low >> 32));
            temp = 0xFFu;
        } while (--rc->cache_size != 0u);
        rc->cache = (uint8_t)((uint32_t)rc->low >> 24);
    }
    rc->cache_size++;
    rc->low = (uint64_t)((uint32_t)rc->low << 8);
}

static inline void rc_enc_bit(RangeEnc *rc, uint16_t *prob, uint32_t bit) {
    uint32_t p = *prob;
    uint32_t bound = (rc->range >> RC_PROB_BITS) * p;
    if (bit == 0u) {
        rc->range = bound;
        *prob = (uint16_t)(p + (((1u << RC_PROB_BITS) - p) >> 5));
    } else {
        rc->low += bound;
        rc->range -= bound;
        *prob = (uint16_t)(p - (p >> 5));
    }
    if (rc->range < RC_TOP) {
        rc->range <<= 8;
        rc_enc_shift(rc);
    }
}

static void rc_enc_tree(RangeEnc *rc, uint16_t *probs, int bits, uint32_t sym) {
    uint32_t m = 1;
    for (int i = bits - 1; i >= 0; --i) {
        uint32_t bit = (sym >> i) & 1u;
        rc_enc_bit(rc, &probs[m], bit);
        m = (m << 1) | bit;
    }
}

static void rc_enc_flush(RangeEnc *rc) {
    for (int i = 0; i < 5; ++i) rc_enc_shift(rc);
}

typedef struct {
    uint32_t range;
    uint32_t code;
    const uint8_t *in;
    size_t pos;
    size_t len;
} RangeDec;

static void rc_dec_init(RangeDec *rc, const uint8_t *in, size_t len) {
    rc->range = 0xFFFFFFFFu;
    rc->code = 0;
    rc->in = in;
    rc->pos = 0;
    rc->len = len;
    for (int i = 0; i < 5; ++i) {
        rc->code = (rc->code << 8) | (rc->pos < rc->len ? rc->in[rc->pos++] : 0u);
    }
}

static inline uint32_t rc_dec_bit(RangeDec *rc, uint16_t *prob) {
    uint32_t p = *prob;
    uint32_t bound = (rc->range >> RC_PROB_BITS) * p;
    uint32_t bit;
    if (rc->code < bound) {
        rc->range = bound;
        *prob = (uint16_t)(p + (((1u << RC_PROB_BITS) - p) >> 5));
        bit = 0u;
    } else {
        rc->range -= bound;
        rc->code -= bound;
        *prob = (uint16_t)(p - (p >> 5));
        bit = 1u;
    }
    if (rc->range < RC_TOP) {
        rc->range <<= 8;
        rc->code = (rc->code << 8) | (rc->pos < rc->len ? rc->in[rc->pos++] : 0u);
    }
    return bit;
}

static uint32_t rc_dec_tree(RangeDec *rc, uint16_t *probs, int bits) {
    uint32_t m = 1;
    for (int i = 0; i < bits; ++i) {
        m = (m << 1) | rc_dec_bit(rc, &probs[m]);
    }
    return m - (1u << bits);
}

typedef struct {
    uint16_t is_match[16];
    uint16_t lit_probs[4][256];
    uint16_t len_probs[64];
    uint16_t dist_hi_probs[64];
    uint16_t dist_lo_probs[1024];
} LzModel;

static void lz_model_init(LzModel *m) {
    for (int i = 0; i < 16; ++i) m->is_match[i] = RC_PROB_INIT;
    for (int c = 0; c < 4; ++c)
        for (int i = 0; i < 256; ++i) m->lit_probs[c][i] = RC_PROB_INIT;
    for (int i = 0; i < 64; ++i) m->len_probs[i] = RC_PROB_INIT;
    for (int i = 0; i < 64; ++i) m->dist_hi_probs[i] = RC_PROB_INIT;
    for (int i = 0; i < 1024; ++i) m->dist_lo_probs[i] = RC_PROB_INIT;
}

static inline uint32_t hash3(const uint8_t *p) {
    uint32_t v = ((uint32_t)p[0] << 16) | ((uint32_t)p[1] << 8) | (uint32_t)p[2];
    return ((v * 2654435761u) >> (32 - LZ_HASH_BITS)) & LZ_HASH_MASK;
}

static size_t lzma_compress(const uint8_t *src, size_t len, uint8_t *dst, size_t cap,
                            int32_t *head, int32_t *prev) {
    LzModel model;
    lz_model_init(&model);
    RangeEnc rc;
    rc_enc_init(&rc, dst, cap);

    for (uint32_t i = 0; i < LZ_HASH_SIZE; ++i) head[i] = -1;

    size_t pos = 0;
    uint8_t prev_byte = 0;
    while (pos < len) {
        size_t best_len = 0;
        size_t best_dist = 0;

        if (pos + 3 <= len) {
            uint32_t h = hash3(src + pos);
            int32_t cur = head[h];
            prev[pos & LZ_WIN_MASK] = cur;
            head[h] = (int32_t)pos;

            int chain = LZ_MAX_CHAIN;
            size_t max_l = len - pos;
            if (max_l > LZ_MAX_MATCH) max_l = LZ_MAX_MATCH;
            while (cur >= 0 && chain-- > 0) {
                size_t dist = pos - (size_t)cur;
                if (dist == 0 || dist >= LZ_WIN_SIZE) break;
                const uint8_t *a = src + cur;
                const uint8_t *b = src + pos;
                if (a[best_len] == b[best_len] && a[0] == b[0] && a[1] == b[1] && a[2] == b[2]) {
                    size_t ml = 3;
                    while (ml < max_l && a[ml] == b[ml]) ml++;
                    if (ml > best_len) {
                        best_len = ml;
                        best_dist = dist;
                        if (ml == max_l) break;
                    }
                }
                int32_t nxt = prev[(size_t)cur & LZ_WIN_MASK];
                if (nxt >= cur) break;
                cur = nxt;
            }
        }

        uint32_t ctx = (uint32_t)(pos & 15u);
        if (best_len >= 3) {
            rc_enc_bit(&rc, &model.is_match[ctx], 1u);
            rc_enc_tree(&rc, model.len_probs, 6, (uint32_t)(best_len - 3));
            uint32_t d = (uint32_t)(best_dist - 1);
            rc_enc_tree(&rc, model.dist_hi_probs, 5, (d >> 10) & 31u);
            rc_enc_tree(&rc, model.dist_lo_probs, 10, d & 1023u);
            /* Insert skipped positions into hash chain */
            for (size_t k = 1; k < best_len && pos + k + 3 <= len; ++k) {
                uint32_t h = hash3(src + pos + k);
                prev[(pos + k) & LZ_WIN_MASK] = head[h];
                head[h] = (int32_t)(pos + k);
            }
            pos += best_len;
            prev_byte = src[pos - 1];
        } else {
            rc_enc_bit(&rc, &model.is_match[ctx], 0u);
            rc_enc_tree(&rc, model.lit_probs[prev_byte >> 6], 8, src[pos]);
            prev_byte = src[pos];
            pos++;
        }
    }
    rc_enc_flush(&rc);
    return rc.pos;
}

static size_t lzma_decompress(const uint8_t *src, size_t slen, uint8_t *dst, size_t dlen) {
    LzModel model;
    lz_model_init(&model);
    RangeDec rc;
    rc_dec_init(&rc, src, slen);

    size_t pos = 0;
    uint8_t prev_byte = 0;
    while (pos < dlen) {
        uint32_t ctx = (uint32_t)(pos & 15u);
        if (rc_dec_bit(&rc, &model.is_match[ctx]) == 0u) {
            uint8_t b = (uint8_t)rc_dec_tree(&rc, model.lit_probs[prev_byte >> 6], 8);
            dst[pos++] = b;
            prev_byte = b;
        } else {
            size_t ml = (size_t)rc_dec_tree(&rc, model.len_probs, 6) + 3u;
            uint32_t hi = rc_dec_tree(&rc, model.dist_hi_probs, 5);
            uint32_t lo = rc_dec_tree(&rc, model.dist_lo_probs, 10);
            size_t dist = ((size_t)hi << 10) + (size_t)lo + 1u;
            for (size_t k = 0; k < ml && pos < dlen; ++k) {
                dst[pos] = dst[pos - dist];
                pos++;
            }
            prev_byte = dst[pos - 1];
        }
    }
    return pos;
}

static uint64_t bench_kernel(void) {
    const size_t N = 320u * 1024u;
    static uint8_t *src = NULL;
    static uint8_t *comp = NULL;
    static uint8_t *decomp = NULL;
    static int32_t *head = NULL;
    static int32_t *prev = NULL;

    if (!src) {
        src = (uint8_t *)malloc(N);
        comp = (uint8_t *)malloc(N * 2);
        decomp = (uint8_t *)malloc(N);
        head = (int32_t *)malloc(LZ_HASH_SIZE * sizeof(int32_t));
        prev = (int32_t *)malloc(LZ_WIN_SIZE * sizeof(int32_t));

        /* Semi-compressible structured telemetry + text payload */
        const char *phrases[4] = {
            "packet_hdr{seq=0000,src=10.0.1.4,dst=10.0.2.9,flags=SYN|ACK} ",
            "metric{cpu=72,mem=4096,io_wait=13,cache_hit=994} ",
            "func_node(id=128,preds=2,succs=2,live_regs=14) ",
            "record_payload:alpha_beta_gamma_delta_epsilon_zeta "
        };
        uint32_t rng = 0x243F6A88u;
        size_t p = 0;
        while (p < N) {
            rng = rng * 1664525u + 1013904223u;
            const char *ph = phrases[(rng >> 24) & 3u];
            size_t pl = strlen(ph);
            if (p + pl > N) pl = N - p;
            memcpy(src + p, ph, pl);
            /* Inject controlled entropy */
            if (pl > 12) src[p + 10] = (uint8_t)('a' + ((rng >> 16) % 26u));
            if (pl > 20) src[p + 18] = (uint8_t)('0' + ((rng >> 8) % 10u));
            p += pl;
        }
    }

    size_t clen = lzma_compress(src, N, comp, N * 2, head, prev);
    size_t dlen = lzma_decompress(comp, clen, decomp, N);

    uint64_t diff = (dlen == N && memcmp(src, decomp, N) == 0) ? 0u : UINT64_C(0xDEAD);
    uint64_t h = (uint64_t)clen ^ (diff << 48);
    for (size_t i = 0; i < clen; i += 7) {
        h = (h * 131u) ^ comp[i];
    }
    return h;
}
