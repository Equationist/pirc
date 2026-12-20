/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: BearSSL (pure portable C99 TLS cryptography:
 * constant-time bitsliced AES-128-GCM, SHA-256/SHA-512, RSA-1024/2048 big-int
 * modular exponentiation, and NIST P-256 ECDSA sign/verify).
 */

#include "../lib/bench_common.h"
#include "bearssl.h"
#include <string.h>

typedef struct {
    uint8_t *msg;
    uint8_t *work;
    size_t   len;
    br_rsa_private_key rsa_sk;
    br_rsa_public_key  rsa_pk;
    uint8_t  rsa_kbuf_priv[BR_RSA_KBUF_PRIV_SIZE(1024)];
    uint8_t  rsa_kbuf_pub[BR_RSA_KBUF_PUB_SIZE(1024)];
    br_ec_private_key  ec_sk;
    br_ec_public_key   ec_pk;
    uint8_t  ec_kbuf_priv[BR_EC_KBUF_PRIV_MAX_SIZE];
    uint8_t  ec_kbuf_pub[BR_EC_KBUF_PUB_MAX_SIZE];
} BearCtx;

static void init_keys(BearCtx *ctx) {
    static const uint8_t seed[32] = {
        0x10,0x21,0x32,0x43,0x54,0x65,0x76,0x87,
        0x98,0xa9,0xba,0xcb,0xdc,0xed,0xfe,0x0f,
        0x01,0x12,0x23,0x34,0x45,0x56,0x67,0x78,
        0x89,0x9a,0xab,0xbc,0xcd,0xde,0xef,0xf0
    };
    br_hmac_drbg_context rng;
    br_hmac_drbg_init(&rng, &br_sha256_vtable, seed, sizeof(seed));

    if (!br_rsa_i31_keygen(&rng.vtable, &ctx->rsa_sk, ctx->rsa_kbuf_priv,
                           &ctx->rsa_pk, ctx->rsa_kbuf_pub, 1024, 65537)) {
        fprintf(stderr, "BearSSL RSA keygen failed\n");
        exit(1);
    }

    size_t klen = br_ec_keygen(&rng.vtable, &br_ec_p256_m31,
                               &ctx->ec_sk, ctx->ec_kbuf_priv, BR_EC_secp256r1);
    if (klen == 0) {
        fprintf(stderr, "BearSSL EC keygen failed\n");
        exit(1);
    }
    size_t plen = br_ec_compute_pub(&br_ec_p256_m31, &ctx->ec_pk,
                                    ctx->ec_kbuf_pub, &ctx->ec_sk);
    if (plen == 0) {
        fprintf(stderr, "BearSSL EC pubkey failed\n");
        exit(1);
    }
}

static uint64_t bench_bearssl_iter(void *vp) {
    BearCtx *ctx = (BearCtx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);

    /* 1. Constant-time bitsliced AES-128-GCM encrypt + decrypt + tag verify */
    static const uint8_t aes_key[16] = {
        0x2b,0x7e,0x15,0x16,0x28,0xae,0xd2,0xa6,
        0xab,0xf7,0x15,0x88,0x09,0xcf,0x4f,0x3c
    };
    static const uint8_t iv[12] = { 1,2,3,4,5,6,7,8,9,10,11,12 };
    static const uint8_t aad[16] = "pirc-bearssl-aad";

    br_aes_ct64_ctr_keys aes;
    br_aes_ct64_ctr_init(&aes, aes_key, sizeof(aes_key));
    br_gcm_context gcm;
    br_gcm_init(&gcm, &aes.vtable, br_ghash_ctmul64);

    for (int rep = 0; rep < 6; ++rep) {
        uint8_t tag[16];
        memcpy(ctx->work, ctx->msg, ctx->len);
        br_gcm_reset(&gcm, iv, sizeof(iv));
        br_gcm_aad_inject(&gcm, aad, sizeof(aad));
        br_gcm_flip(&gcm);
        br_gcm_run(&gcm, 1, ctx->work, ctx->len);
        br_gcm_get_tag(&gcm, tag);
        chk = bench_fnv1a(tag, sizeof(tag), chk);

        br_gcm_reset(&gcm, iv, sizeof(iv));
        br_gcm_aad_inject(&gcm, aad, sizeof(aad));
        br_gcm_flip(&gcm);
        br_gcm_run(&gcm, 0, ctx->work, ctx->len);
        if (!br_gcm_check_tag(&gcm, tag)) {
            fprintf(stderr, "BearSSL GCM tag verify failed\n");
            exit(1);
        }
    }

    /* 2. SHA-256 and SHA-512 bulk hashing */
    uint8_t digest256[32], digest512[64];
    for (int rep = 0; rep < 8; ++rep) {
        br_sha256_context s256;
        br_sha256_init(&s256);
        br_sha256_update(&s256, ctx->msg, ctx->len);
        br_sha256_out(&s256, digest256);
        chk = bench_fnv1a(digest256, sizeof(digest256), chk);

        br_sha512_context s512;
        br_sha512_init(&s512);
        br_sha512_update(&s512, ctx->msg, ctx->len);
        br_sha512_out(&s512, digest512);
        chk = bench_fnv1a(digest512, sizeof(digest512), chk);
    }

    /* 3. RSA-1024 PKCS#1 v1.5 sign & verify (Montgomery modular exponentiation) */
    for (int rep = 0; rep < 12; ++rep) {
        uint8_t sig[128];
        uint8_t vhash[32];
        digest256[0] ^= (uint8_t)rep;
        if (!br_rsa_i31_pkcs1_sign(BR_HASH_OID_SHA256, digest256, 32,
                                   &ctx->rsa_sk, sig)) {
            fprintf(stderr, "BearSSL RSA sign failed\n");
            exit(1);
        }
        if (!br_rsa_i31_pkcs1_vrfy(sig, sizeof(sig), BR_HASH_OID_SHA256, 32,
                                   &ctx->rsa_pk, vhash) ||
            memcmp(vhash, digest256, 32) != 0) {
            fprintf(stderr, "BearSSL RSA verify failed\n");
            exit(1);
        }
        chk = bench_fnv1a(sig, sizeof(sig), chk);
    }

    /* 4. NIST P-256 ECDSA deterministic RFC 6979 sign & verify */
    for (int rep = 0; rep < 10; ++rep) {
        uint8_t sig[64];
        digest256[1] ^= (uint8_t)rep;
        size_t slen = br_ecdsa_i31_sign_raw(&br_ec_p256_m31, &br_sha256_vtable,
                                            digest256, &ctx->ec_sk, sig);
        if (slen == 0 || !br_ecdsa_i31_vrfy_raw(&br_ec_p256_m31, digest256, 32,
                                                &ctx->ec_pk, sig, slen)) {
            fprintf(stderr, "BearSSL ECDSA P-256 failed\n");
            exit(1);
        }
        chk = bench_fnv1a(sig, slen, chk);
    }

    return chk;
}

int main(void) {
    BearCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.len  = 64u * 1024u;
    ctx.msg  = (uint8_t *)malloc(ctx.len);
    ctx.work = (uint8_t *)malloc(ctx.len);
    if (!ctx.msg || !ctx.work) return 1;

    bench_fill_corpus(ctx.msg, ctx.len);
    init_keys(&ctx);

    int rc = bench_run_harness("bearssl", bench_bearssl_iter, &ctx, 1, 7);
    free(ctx.msg);
    free(ctx.work);
    return rc;
}
