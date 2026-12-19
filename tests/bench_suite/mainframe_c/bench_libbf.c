/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: Fabrice Bellard's LibBF (arbitrary-precision
 * floating-point & integer arithmetic: Chudnovsky binary-splitting pi to
 * 16384+ bits with NTT/FFT multiply, bf_divrem, bf_sqrt, bf_pow, base-10
 * radix conversion, and large-integer multiply/divide/GCD/modexp).
 */

#include "../lib/bench_common.h"
#include "libbf.h"
#include <math.h>
#include <string.h>

#define CHUD_A 13591409
#define CHUD_B 545140134
#define CHUD_C 640320
#define CHUD_BITS_PER_TERM 47.11041313821584202247

static void *bench_bf_realloc(void *opaque, void *ptr, size_t size) {
    (void)opaque;
    if (size == 0) {
        free(ptr);
        return NULL;
    }
    return realloc(ptr, size);
}

static uint64_t hash_u64_le(uint64_t chk, uint64_t v) {
    uint8_t b[8];
    for (int i = 0; i < 8; ++i) {
        b[i] = (uint8_t)((v >> (i * 8)) & 0xFFu);
    }
    return bench_fnv1a(b, 8, chk);
}

static uint64_t hash_bf(uint64_t chk, const bf_t *a) {
    uint8_t s = (uint8_t)(a->sign & 1);
    chk = bench_fnv1a(&s, 1, chk);
    chk = hash_u64_le(chk, (uint64_t)(int64_t)a->expn);
    chk = hash_u64_le(chk, (uint64_t)a->len);
    for (limb_t i = 0; i < a->len; ++i) {
        chk = hash_u64_le(chk, (uint64_t)a->tab[i]);
    }
    return chk;
}

/* Build a deterministic positive integer of n_limbs 64-bit limbs. */
static void make_big_int(bf_t *r, limb_t n_limbs, uint64_t seed) {
    uint64_t s = seed;
    bf_resize(r, n_limbs);
    r->sign = 0;
    r->expn = (slimb_t)(n_limbs * LIMB_BITS);
    for (limb_t i = 0; i < n_limbs; ++i) {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        r->tab[i] = (limb_t)s;
    }
    /* Ensure top bit and bottom bit are set so bit-length is exact and value is odd. */
    r->tab[n_limbs - 1] |= (limb_t)1 << (LIMB_BITS - 1);
    r->tab[0] |= (limb_t)1;
}

/* Chudnovsky binary splitting for pi (adapted from libbf's bfpi.c, using BF_RNDN). */
static void chud_bs(bf_context_t *ctx, bf_t *P, bf_t *Q, bf_t *G,
                    int64_t a, int64_t b, int need_g, limb_t prec) {
    if (a == (b - 1)) {
        bf_t T0, T1;
        bf_init(ctx, &T0);
        bf_init(ctx, &T1);

        bf_set_ui(G, (uint64_t)(2 * b - 1));
        bf_mul_ui(G, G, (uint64_t)(6 * b - 1), prec, BF_RNDN);
        bf_mul_ui(G, G, (uint64_t)(6 * b - 5), prec, BF_RNDN);

        bf_set_ui(&T0, CHUD_B);
        bf_mul_ui(&T0, &T0, (uint64_t)b, prec, BF_RNDN);
        bf_set_ui(&T1, CHUD_A);
        bf_add(&T0, &T0, &T1, prec, BF_RNDN);
        bf_mul(P, G, &T0, prec, BF_RNDN);
        P->sign = (int)(b & 1);

        bf_set_ui(Q, (uint64_t)b);
        bf_mul_ui(Q, Q, (uint64_t)b, prec, BF_RNDN);
        bf_mul_ui(Q, Q, (uint64_t)b, prec, BF_RNDN);
#if LIMB_BITS == 64
        bf_mul_ui(Q, Q, (uint64_t)CHUD_C * CHUD_C * CHUD_C / 24, prec, BF_RNDN);
#else
        bf_mul_ui(Q, Q, CHUD_C, prec, BF_RNDN);
        bf_mul_ui(Q, Q, CHUD_C, prec, BF_RNDN);
        bf_mul_ui(Q, Q, CHUD_C / 24, prec, BF_RNDN);
#endif
        bf_delete(&T0);
        bf_delete(&T1);
    } else {
        bf_t P2, Q2, G2;
        bf_init(ctx, &P2);
        bf_init(ctx, &Q2);
        bf_init(ctx, &G2);

        int64_t c = (a + b) / 2;
        chud_bs(ctx, P, Q, G, a, c, 1, prec);
        chud_bs(ctx, &P2, &Q2, &G2, c, b, need_g, prec);

        bf_mul(&P2, &P2, G, prec, BF_RNDN);
        if (!need_g)
            bf_set_ui(G, 0);
        bf_mul(P, P, &Q2, prec, BF_RNDN);
        bf_add(P, P, &P2, prec, BF_RNDN);
        bf_delete(&P2);

        bf_mul(Q, Q, &Q2, prec, BF_RNDN);
        bf_delete(&Q2);
        if (need_g)
            bf_mul(G, G, &G2, prec, BF_RNDN);
        bf_delete(&G2);
    }
}

static void compute_pi_chud(bf_context_t *ctx, bf_t *Q, limb_t prec) {
    int64_t n = (int64_t)((double)prec / CHUD_BITS_PER_TERM) + 12;
    limb_t prec1 = prec + 64;
    bf_t P, G;
    bf_init(ctx, &P);
    bf_init(ctx, &G);

    chud_bs(ctx, &P, Q, &G, 0, n, 0, prec1);

    bf_mul_ui(&G, Q, CHUD_A, prec1, BF_RNDN);
    bf_add(&P, &G, &P, prec1, BF_RNDN);

    bf_div(Q, Q, &P, prec1, BF_RNDN);

    bf_set_ui(&P, CHUD_C);
    bf_sqrt(&G, &P, prec1, BF_RNDN);
    bf_mul_ui(&G, &G, (uint64_t)(CHUD_C / 12), prec1, BF_RNDN);

    bf_mul(Q, Q, &G, prec, BF_RNDN);

    bf_delete(&P);
    bf_delete(&G);
}

static void bf_swap(bf_t *a, bf_t *b) {
    bf_t tmp = *a;
    *a = *b;
    *b = tmp;
}

/* Euclidean GCD of two non-negative exact integers using bf_divrem. */
static void big_gcd(bf_context_t *ctx, bf_t *out, const bf_t *a_in, const bf_t *b_in) {
    bf_t x, y, q, r;
    bf_init(ctx, &x);
    bf_init(ctx, &y);
    bf_init(ctx, &q);
    bf_init(ctx, &r);

    bf_set(&x, a_in);
    bf_set(&y, b_in);
    x.sign = 0;
    y.sign = 0;

    while (!bf_is_zero(&y)) {
        bf_divrem(&q, &r, &x, &y, BF_PREC_INF, BF_RNDZ, BF_RNDZ);
        bf_swap(&x, &y);
        bf_swap(&y, &r);
    }
    bf_set(out, &x);

    bf_delete(&x);
    bf_delete(&y);
    bf_delete(&q);
    bf_delete(&r);
}

/* Binary square-and-multiply modular exponentiation: out = base^exp mod mod. */
static void big_modexp_u64(bf_context_t *ctx, bf_t *out,
                           const bf_t *base, uint64_t exp, const bf_t *mod) {
    bf_t acc, cur, prod, q, rem;
    bf_init(ctx, &acc);
    bf_init(ctx, &cur);
    bf_init(ctx, &prod);
    bf_init(ctx, &q);
    bf_init(ctx, &rem);

    bf_set_ui(&acc, 1);
    bf_divrem(&q, &cur, base, mod, BF_PREC_INF, BF_RNDZ, BF_RNDZ);

    while (exp > 0) {
        if (exp & 1u) {
            bf_mul(&prod, &acc, &cur, BF_PREC_INF, BF_RNDZ);
            bf_divrem(&q, &rem, &prod, mod, BF_PREC_INF, BF_RNDZ, BF_RNDZ);
            bf_swap(&acc, &rem);
        }
        exp >>= 1;
        if (exp > 0) {
            bf_mul(&prod, &cur, &cur, BF_PREC_INF, BF_RNDZ);
            bf_divrem(&q, &rem, &prod, mod, BF_PREC_INF, BF_RNDZ, BF_RNDZ);
            bf_swap(&cur, &rem);
        }
    }
    bf_set(out, &acc);

    bf_delete(&acc);
    bf_delete(&cur);
    bf_delete(&prod);
    bf_delete(&q);
    bf_delete(&rem);
}

static uint64_t bench_libbf_iter(void *vp) {
    (void)vp;
    bf_context_t ctx;
    bf_context_init(&ctx, bench_bf_realloc, NULL);

    uint64_t chk = UINT64_C(0xcbf29ce484222325);

    /* 1. Chudnovsky pi to 20000 bits (~6020 decimal digits) + base-10 conversion */
    {
        bf_t pi;
        bf_init(&ctx, &pi);
        compute_pi_chud(&ctx, &pi, 20000);
        chk = hash_bf(chk, &pi);

        size_t slen = 0;
        char *dec = bf_ftoa(&slen, &pi, 10, 6000, BF_FTOA_FORMAT_FIXED | BF_RNDZ);
        if (!dec) {
            fprintf(stderr, "libbf: bf_ftoa failed\n");
            exit(1);
        }
        chk = bench_fnv1a(dec, slen, chk);
        free(dec);
        bf_delete(&pi);
    }

    /* 2. Large-integer arithmetic: 4096-bit & 16384-bit bf_mul, bf_divrem,
     *    Euclidean GCD, and 1024-bit modular exponentiation. */
    {
        bf_t a, b, m, r1, r2, q, rem, g;
        bf_init(&ctx, &a);
        bf_init(&ctx, &b);
        bf_init(&ctx, &m);
        bf_init(&ctx, &r1);
        bf_init(&ctx, &r2);
        bf_init(&ctx, &q);
        bf_init(&ctx, &rem);
        bf_init(&ctx, &g);

        const limb_t n64  = 4096 / LIMB_BITS;
        const limb_t n256 = 16384 / LIMB_BITS;
        const limb_t n16  = 1024 / LIMB_BITS;

        make_big_int(&a, n64, UINT64_C(0x0123456789abcdef));
        make_big_int(&b, n64, UINT64_C(0xfedcba9876543210));
        make_big_int(&m, n16, UINT64_C(0x1122334455667788));

        for (int i = 0; i < 12; ++i) {
            bf_mul(&r1, &a, &b, BF_PREC_INF, BF_RNDZ);
            bf_mul(&r2, &a, &a, BF_PREC_INF, BF_RNDZ);
            bf_add(&r1, &r1, &r2, BF_PREC_INF, BF_RNDZ);
            bf_divrem(&q, &rem, &r1, &m, BF_PREC_INF, BF_RNDZ, BF_RNDZ);
            chk = hash_bf(chk, &rem);

            /* Perturb operands slightly each step */
            bf_add_si(&a, &a, (int64_t)(i * 1009 + 17), BF_PREC_INF, BF_RNDZ);
            bf_add_si(&b, &b, (int64_t)(i * 2027 + 31), BF_PREC_INF, BF_RNDZ);
        }

        /* Euclidean GCD on 2048-bit numbers (exercises many bf_divrem steps) */
        bf_t ga, gb;
        bf_init(&ctx, &ga);
        bf_init(&ctx, &gb);
        make_big_int(&ga, 2048 / LIMB_BITS, UINT64_C(0x3141592653589793));
        make_big_int(&gb, 2048 / LIMB_BITS, UINT64_C(0x2718281828459045));
        for (int i = 0; i < 4; ++i) {
            big_gcd(&ctx, &g, &ga, &gb);
            chk = hash_bf(chk, &g);
            bf_add_si(&ga, &ga, 65537, BF_PREC_INF, BF_RNDZ);
            bf_add_si(&gb, &gb, 100003, BF_PREC_INF, BF_RNDZ);
        }
        bf_delete(&ga);
        bf_delete(&gb);

        /* 1024-bit modular exponentiation */
        bf_t base;
        bf_init(&ctx, &base);
        make_big_int(&base, n16, UINT64_C(0x8877665544332211));
        base.tab[n16 - 1] &= ~((limb_t)1 << (LIMB_BITS - 1));
        big_modexp_u64(&ctx, &r1, &base, UINT64_C(0x9e3779b97f4a7c15), &m);
        chk = hash_bf(chk, &r1);
        bf_delete(&base);

        /* NTT/FFT-scale 16384-bit multiply & sqrt */
        make_big_int(&a, n256, UINT64_C(0xdeadbeefcafebabe));
        make_big_int(&b, n256, UINT64_C(0xfeedface12345678));
        for (int i = 0; i < 6; ++i) {
            bf_mul(&r1, &a, &b, 16384, BF_RNDN);
            bf_sqrt(&r2, &r1, 16384, BF_RNDN);
            chk = hash_bf(chk, &r2);
            bf_add(&a, &a, &r2, 16384, BF_RNDN);
        }

        bf_delete(&a);
        bf_delete(&b);
        bf_delete(&m);
        bf_delete(&r1);
        bf_delete(&r2);
        bf_delete(&q);
        bf_delete(&rem);
        bf_delete(&g);
    }

    /* 3. High-precision transcendental bf_pow & bf_sqrt (1024-bit & 2048-bit) */
    {
        bf_t t, x, y, p, s;
        bf_init(&ctx, &t);
        bf_init(&ctx, &x);
        bf_init(&ctx, &y);
        bf_init(&ctx, &p);
        bf_init(&ctx, &s);

        const limb_t precs[2] = { 1024, 2048 };
        for (int k = 0; k < 2; ++k) {
            limb_t pr = precs[k];
            bf_set_ui(&t, (uint64_t)(3 + k * 2));
            bf_sqrt(&x, &t, pr, BF_RNDN);          /* sqrt(3), sqrt(5) */
            bf_set_ui(&t, 17 + (uint64_t)k * 6);
            bf_set_ui(&s, 11 + (uint64_t)k * 4);
            bf_div(&y, &t, &s, pr, BF_RNDN);       /* 17/11, 23/15 */

            bf_pow(&p, &x, &y, pr, BF_RNDN);       /* x^y */
            bf_sqrt(&s, &p, pr, BF_RNDN);
            chk = hash_bf(chk, &p);
            chk = hash_bf(chk, &s);
        }

        bf_delete(&t);
        bf_delete(&x);
        bf_delete(&y);
        bf_delete(&p);
        bf_delete(&s);
    }

    bf_context_end(&ctx);
    return chk;
}

int main(void) {
    return bench_run_harness("libbf", bench_libbf_iter, NULL, 1, 7);
}
