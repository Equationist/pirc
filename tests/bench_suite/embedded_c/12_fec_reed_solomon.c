/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 12: GF(2^8) Reed-Solomon RS(31,23) FEC + Hamming(12,8) ECC
 *   Authentic LoRa/satellite/NAND-flash forward error correction firmware:
 *   GF(2^8) exp/log arithmetic, systematic RS(31,23) encoder, channel error
 *   injection, syndrome evaluation, Berlekamp-Massey, Chien search, Forney
 *   error-magnitude correction, and Hamming(12,8) header ECC.
 */

#include "emb_bench.h"

#if EMB_TINY
#define NBLOCKS 8
#else
#define NBLOCKS 64
#endif

#define RS_N    31
#define RS_K    23
#define RS_PAR  (RS_N - RS_K) /* 8 parity symbols, corrects up to 4 errors */
#define RS_T    (RS_PAR / 2)

static uint8_t gf_exp[512];
static uint8_t gf_log[256];
static uint8_t rs_gen[RS_PAR + 1];

static void gf_init(void) {
    uint16_t x = 1u;
    gf_log[0] = 0u;
    for (int i = 0; i < 255; ++i) {
        gf_exp[i] = (uint8_t)x;
        gf_log[x] = (uint8_t)i;
        x <<= 1;
        if (x & 0x100u) x ^= 0x11Du; /* x^8 + x^4 + x^3 + x^2 + 1 */
    }
    for (int i = 255; i < 512; ++i) gf_exp[i] = gf_exp[i - 255];

    /* Generator polynomial g(x) = prod_{i=0..RS_PAR-1} (x - alpha^i) = sum rs_gen[j] x^j */
    rs_gen[0] = 1u;
    for (int i = 1; i <= RS_PAR; ++i) rs_gen[i] = 0u;
    for (int i = 0; i < RS_PAR; ++i) {
        uint8_t root = gf_exp[i];
        for (int j = i + 1; j >= 1; --j) {
            uint8_t p = (rs_gen[j] == 0u) ? 0u : gf_exp[gf_log[rs_gen[j]] + gf_log[root]];
            rs_gen[j] = rs_gen[j - 1] ^ p;
        }
        rs_gen[0] = (rs_gen[0] == 0u) ? 0u : gf_exp[gf_log[rs_gen[0]] + gf_log[root]];
    }
}

static inline uint8_t gf_mul(uint8_t a, uint8_t b) {
    if (a == 0u || b == 0u) return 0u;
    return gf_exp[(int)gf_log[a] + (int)gf_log[b]];
}

static inline uint8_t gf_inv(uint8_t a) {
    return gf_exp[255 - (int)gf_log[a]];
}

/* Systematic RS(31,23) encoder: msg[0..RS_K-1] -> cw[0..RS_N-1] (highest degree first) */
static void rs_encode(const uint8_t msg[RS_K], uint8_t cw[RS_N]) {
    uint8_t par[RS_PAR];
    for (int i = 0; i < RS_PAR; ++i) par[i] = 0u;
    for (int i = 0; i < RS_K; ++i) {
        cw[i] = msg[i];
        uint8_t fb = msg[i] ^ par[RS_PAR - 1];
        for (int j = RS_PAR - 1; j > 0; --j) {
            par[j] = par[j - 1] ^ gf_mul(fb, rs_gen[j]);
        }
        par[0] = gf_mul(fb, rs_gen[0]);
    }
    for (int i = 0; i < RS_PAR; ++i) {
        cw[RS_K + i] = par[RS_PAR - 1 - i];
    }
}

/* Decode & correct up to RS_T (4) symbol errors in cw[0..RS_N-1] */
static int rs_decode(uint8_t cw[RS_N]) {
    uint8_t syn[RS_PAR];
    uint8_t any_err = 0u;
    for (int i = 0; i < RS_PAR; ++i) {
        uint8_t s = 0u;
        uint8_t x = gf_exp[i];
        for (int j = 0; j < RS_N; ++j) {
            s = gf_mul(s, x) ^ cw[j];
        }
        syn[i] = s;
        any_err |= s;
    }
    if (any_err == 0u) return 0;

    /* Berlekamp-Massey for error locator polynomial sigma(x) */
    uint8_t sigma[RS_PAR + 1];
    uint8_t prev_s[RS_PAR + 1];
    uint8_t tmp[RS_PAR + 1];
    for (int i = 0; i <= RS_PAR; ++i) { sigma[i] = 0u; prev_s[i] = 0u; }
    sigma[0] = 1u;
    prev_s[0] = 1u;
    int L = 0, m = 1;
    uint8_t b = 1u;

    for (int n = 0; n < RS_PAR; ++n) {
        uint8_t d = syn[n];
        for (int i = 1; i <= L; ++i) {
            d ^= gf_mul(sigma[i], syn[n - i]);
        }
        if (d == 0u) {
            m++;
        } else {
            for (int i = 0; i <= RS_PAR; ++i) tmp[i] = sigma[i];
            uint8_t coef = gf_mul(d, gf_inv(b));
            for (int i = 0; i + m <= RS_PAR; ++i) {
                sigma[i + m] ^= gf_mul(coef, prev_s[i]);
            }
            if (2 * L <= n) {
                L = n + 1 - L;
                for (int i = 0; i <= RS_PAR; ++i) prev_s[i] = tmp[i];
                b = d;
                m = 1;
            } else {
                m++;
            }
        }
    }
    if (L > RS_T) return -1;

    /* Error evaluator polynomial omega(x) = syn(x)*sigma(x) mod x^RS_PAR */
    uint8_t omega[RS_PAR];
    for (int i = 0; i < RS_PAR; ++i) {
        uint8_t acc = 0u;
        for (int j = 0; j <= i && j <= L; ++j) {
            acc ^= gf_mul(sigma[j], syn[i - j]);
        }
        omega[i] = acc;
    }

    /* Chien search over codeword positions 0..RS_N-1 (power p = RS_N - 1 - pos) */
    int nerr = 0;
    for (int pos = 0; pos < RS_N; ++pos) {
        int p = RS_N - 1 - pos;
        uint8_t xinv = gf_exp[(255 - p) % 255]; /* alpha^{-p} */
        uint8_t eval = 0u;
        uint8_t xpow = 1u;
        for (int j = 0; j <= L; ++j) {
            eval ^= gf_mul(sigma[j], xpow);
            xpow = gf_mul(xpow, xinv);
        }
        if (eval == 0u) {
            /* Forney algorithm: e = (x * omega(x^{-1})) / sigma'(x^{-1}) (first root = alpha^0) */
            uint8_t num = 0u;
            uint8_t xp = 1u;
            for (int j = 0; j < RS_PAR; ++j) {
                num ^= gf_mul(omega[j], xp);
                xp = gf_mul(xp, xinv);
            }
            uint8_t den = 0u;
            xp = 1u;
            for (int j = 1; j <= L; j += 2) {
                den ^= gf_mul(sigma[j], xp);
                xp = gf_mul(xp, gf_mul(xinv, xinv));
            }
            if (den == 0u) return -1;
            uint8_t mag = gf_mul(gf_mul(gf_exp[p], num), gf_inv(den));
            cw[pos] ^= mag;
            nerr++;
        }
    }
    return nerr;
}

/* Hamming(12,8) single-bit error correction */
static uint16_t hamming12_encode(uint8_t d) {
    uint16_t b0 = (uint16_t)((d >> 0) & 1u), b1 = (uint16_t)((d >> 1) & 1u);
    uint16_t b2 = (uint16_t)((d >> 2) & 1u), b3 = (uint16_t)((d >> 3) & 1u);
    uint16_t b4 = (uint16_t)((d >> 4) & 1u), b5 = (uint16_t)((d >> 5) & 1u);
    uint16_t b6 = (uint16_t)((d >> 6) & 1u), b7 = (uint16_t)((d >> 7) & 1u);
    uint16_t p1 = b0 ^ b1 ^ b3 ^ b4 ^ b6;
    uint16_t p2 = b0 ^ b2 ^ b3 ^ b5 ^ b6;
    uint16_t p4 = b1 ^ b2 ^ b3 ^ b7;
    uint16_t p8 = b4 ^ b5 ^ b6 ^ b7;
    return (uint16_t)(p1 | (p2 << 1) | (b0 << 2) | (p4 << 3) |
                      (b1 << 4) | (b2 << 5) | (b3 << 6) | (p8 << 7) |
                      (b4 << 8) | (b5 << 9) | (b6 << 10) | (b7 << 11));
}

static uint8_t hamming12_decode(uint16_t cw) {
    uint16_t s1 = ((cw >> 0) ^ (cw >> 2) ^ (cw >> 4) ^ (cw >> 6) ^ (cw >> 8) ^ (cw >> 10)) & 1u;
    uint16_t s2 = ((cw >> 1) ^ (cw >> 2) ^ (cw >> 5) ^ (cw >> 6) ^ (cw >> 9) ^ (cw >> 10)) & 1u;
    uint16_t s4 = ((cw >> 3) ^ (cw >> 4) ^ (cw >> 5) ^ (cw >> 6) ^ (cw >> 11)) & 1u;
    uint16_t s8 = ((cw >> 7) ^ (cw >> 8) ^ (cw >> 9) ^ (cw >> 10) ^ (cw >> 11)) & 1u;
    uint16_t syn = (uint16_t)(s1 | (s2 << 1) | (s4 << 2) | (s8 << 3));
    if (syn >= 1u && syn <= 12u) cw ^= (uint16_t)(1u << (syn - 1u));
    return (uint8_t)(((cw >> 2) & 1u) | (((cw >> 4) & 7u) << 1) | (((cw >> 8) & 15u) << 4));
}

static uint8_t rs_msg[RS_K];
static uint8_t rs_cw[RS_N];

int main(void) {
    gf_init();
    uint32_t seed = UINT32_C(0x31415926);
    uint32_t chk  = UINT32_C(2166136261);

    for (int blk = 0; blk < NBLOCKS; ++blk) {
        for (int i = 0; i < RS_K; ++i) {
            seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
            rs_msg[i] = (uint8_t)(seed >> 24);
        }
        rs_encode(rs_msg, rs_cw);

        /* Inject 1..4 distinct symbol errors into the codeword */
        int ninj = 1 + (blk & 3);
        int pos = (blk * 5) & 15;
        for (int e = 0; e < ninj; ++e) {
            if (pos >= RS_N) pos -= RS_N;
            rs_cw[pos] ^= (uint8_t)(0x3Au + (uint8_t)(e * 29 + blk));
            pos += 7;
        }
        int fixed = rs_decode(rs_cw);
        uint32_t ok = (fixed == ninj) ? 1u : 0u;
        for (int i = 0; i < RS_K; ++i) {
            if (rs_cw[i] != rs_msg[i]) ok = 0u;
        }
        chk = emb_fnv1a_bytes(rs_cw, RS_N, chk ^ (uint32_t)fixed ^ (ok << 8));

        /* Also exercise Hamming(12,8) SECDED on 8 header bytes with 1-bit flips */
        int bit_pos = blk & 7;
        for (int h = 0; h < 8; ++h) {
            uint16_t hcw = hamming12_encode(rs_msg[h]);
            hcw ^= (uint16_t)(1u << bit_pos);
            bit_pos++;
            if (bit_pos >= 12) bit_pos = 0;
            uint8_t dec = hamming12_decode(hcw);
            chk = emb_fnv1a_u32(chk, (uint32_t)dec ^ ((dec == rs_msg[h]) ? 1u : 0u));
        }
    }

    emb_print_chk(chk);
    return 0;
}
