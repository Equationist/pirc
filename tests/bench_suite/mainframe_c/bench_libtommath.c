/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: LibTomMath (arbitrary-precision bignum arithmetic:
 * Karatsuba/Toom-Cook multiply, squaring, division, binary GCD, and RSA-2048
 * Montgomery modular exponentiation).
 */

#include "../lib/bench_common.h"
#include "tommath.h"
#include <string.h>

typedef struct {
    mp_int base;
    mp_int exp_pub;
    mp_int exp_priv;
    mp_int mod;
    mp_int big_a;
    mp_int big_b;
} LtmCtx;

static void fill_deterministic_bytes(uint8_t *buf, size_t len, uint64_t seed) {
    uint64_t s = seed;
    for (size_t i = 0; i < len; ++i) {
        s ^= s << 13;
        s ^= s >> 7;
        s ^= s << 17;
        buf[i] = (uint8_t)(s & 0xFFu);
    }
    buf[0] |= 0x80u;        /* ensure top bit set */
    buf[len - 1] |= 0x01u;  /* ensure odd (required for Montgomery modexp) */
}

static void die_mp(mp_err err, const char *what) {
    if (err != MP_OKAY) {
        fprintf(stderr, "libtommath error in %s: %d\n", what, (int)err);
        exit(1);
    }
}

static uint64_t bench_libtommath_iter(void *vp) {
    LtmCtx *ctx = (LtmCtx *)vp;
    mp_int r1, r2, q, rem, g;
    die_mp(mp_init_multi(&r1, &r2, &q, &rem, &g, NULL), "init");

    uint64_t chk = UINT64_C(0xcbf29ce484222325);
    uint8_t outbuf[1024];
    size_t written = 0;

    /* 1. 4096-bit Karatsuba/Toom-Cook multiply, squaring, and Knuth division */
    for (int i = 0; i < 40; ++i) {
        die_mp(mp_mul(&ctx->big_a, &ctx->big_b, &r1), "mul");
        die_mp(mp_sqr(&ctx->big_a, &r2), "sqr");
        die_mp(mp_add(&r1, &r2, &r1), "add");
        die_mp(mp_div(&r1, &ctx->mod, &q, &rem), "div");
        die_mp(mp_gcd(&q, &ctx->big_b, &g), "gcd");
        die_mp(mp_to_ubin(&rem, outbuf, sizeof(outbuf), &written), "to_ubin_rem");
        chk = bench_fnv1a(outbuf, written, chk);
        die_mp(mp_to_ubin(&g, outbuf, sizeof(outbuf), &written), "to_ubin_gcd");
        chk = bench_fnv1a(outbuf, written, chk);
    }

    /* 2. 1024-bit RSA-style Montgomery modular exponentiation + modular inverse */
    for (int i = 0; i < 6; ++i) {
        die_mp(mp_exptmod(&ctx->base, &ctx->exp_priv, &ctx->mod, &r1), "exptmod_priv");
        die_mp(mp_exptmod(&r1, &ctx->exp_pub, &ctx->mod, &r2), "exptmod_pub");
        die_mp(mp_to_ubin(&r2, outbuf, sizeof(outbuf), &written), "to_ubin_exp");
        chk = bench_fnv1a(outbuf, written, chk);
        die_mp(mp_add_d(&r2, 1u, &r1), "add_d");
        die_mp(mp_gcd(&r1, &ctx->mod, &g), "gcd2");
        if (mp_cmp_d(&g, 1u) == MP_EQ) {
            die_mp(mp_invmod(&r1, &ctx->mod, &q), "invmod");
            die_mp(mp_to_ubin(&q, outbuf, sizeof(outbuf), &written), "to_ubin_inv");
            chk = bench_fnv1a(outbuf, written, chk);
        }
    }

    mp_clear_multi(&r1, &r2, &q, &rem, &g, NULL);
    return chk;
}

int main(void) {
    LtmCtx ctx;
    die_mp(mp_init_multi(&ctx.base, &ctx.exp_pub, &ctx.exp_priv,
                         &ctx.mod, &ctx.big_a, &ctx.big_b, NULL), "ctx_init");

    uint8_t b128[128], b512[512];
    fill_deterministic_bytes(b128, 128, UINT64_C(0x1122334455667788));
    die_mp(mp_from_ubin(&ctx.mod, b128, 128), "mod");

    fill_deterministic_bytes(b128, 128, UINT64_C(0x8877665544332211));
    b128[0] &= 0x3Fu; /* base < mod */
    die_mp(mp_from_ubin(&ctx.base, b128, 128), "base");

    fill_deterministic_bytes(b128, 128, UINT64_C(0xdeadbeefcafebabe));
    die_mp(mp_from_ubin(&ctx.exp_priv, b128, 128), "exp_priv");
    mp_set_u32(&ctx.exp_pub, 65537u);

    fill_deterministic_bytes(b512, 512, UINT64_C(0x0123456789abcdef));
    die_mp(mp_from_ubin(&ctx.big_a, b512, 512), "big_a");
    fill_deterministic_bytes(b512, 512, UINT64_C(0xfedcba9876543210));
    die_mp(mp_from_ubin(&ctx.big_b, b512, 512), "big_b");

    int rc = bench_run_harness("libtommath", bench_libtommath_iter, &ctx, 1, 7);
    mp_clear_multi(&ctx.base, &ctx.exp_pub, &ctx.exp_priv,
                   &ctx.mod, &ctx.big_a, &ctx.big_b, NULL);
    return rc;
}
