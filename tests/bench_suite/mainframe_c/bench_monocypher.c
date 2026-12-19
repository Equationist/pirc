/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: Monocypher (ChaCha20-Poly1305 AEAD, BLAKE2b, SHA-512, X25519).
 */

#include "../lib/bench_common.h"
#include "monocypher.h"
#include <string.h>

#define MSG_LEN (256u * 1024u)

typedef struct {
    uint8_t *plain;
    uint8_t *cipher;
    uint8_t *dec;
} CryptoCtx;

static uint64_t bench_monocypher_iter(void *vp) {
    CryptoCtx *ctx = (CryptoCtx *)vp;
    uint8_t key[32], nonce[24], mac[16], hash[64];
    for (int i = 0; i < 32; ++i) key[i] = (uint8_t)(i * 7 + 3);
    for (int i = 0; i < 24; ++i) nonce[i] = (uint8_t)(i * 11 + 5);

    uint64_t chk = UINT64_C(0xcbf29ce484222325);

    /* 1. AEAD XChaCha20-Poly1305 lock + unlock (4 rounds x 256 KiB = 1 MiB) */
    for (int r = 0; r < 4; ++r) {
        nonce[0] = (uint8_t)r;
        crypto_aead_lock(ctx->cipher, mac, key, nonce, NULL, 0, ctx->plain, MSG_LEN);
        if (crypto_aead_unlock(ctx->dec, mac, key, nonce, NULL, 0, ctx->cipher, MSG_LEN) != 0) {
            fprintf(stderr, "Monocypher AEAD verify failed\n");
            exit(1);
        }
        chk = bench_fnv1a(mac, sizeof(mac), chk);
    }

    /* 2. BLAKE2b over 4 x 256 KiB */
    for (int r = 0; r < 4; ++r) {
        crypto_blake2b(hash, sizeof(hash), ctx->cipher, MSG_LEN);
        chk = bench_fnv1a(hash, sizeof(hash), chk);
        ctx->cipher[0] ^= hash[0];
    }

    /* 3. X25519 public-key / Diffie-Hellman scalar multiplications (40 ops) */
    uint8_t sk[32], pk[32], shared[32];
    memcpy(sk, key, 32);
    memcpy(pk, hash, 32);
    for (int k = 0; k < 40; ++k) {
        crypto_x25519(shared, sk, pk);
        memcpy(sk, shared, 32);
        pk[0] ^= (uint8_t)k;
    }
    chk = bench_fnv1a(shared, sizeof(shared), chk);
    return chk;
}

int main(void) {
    CryptoCtx ctx;
    ctx.plain  = (uint8_t *)malloc(MSG_LEN);
    ctx.cipher = (uint8_t *)malloc(MSG_LEN);
    ctx.dec    = (uint8_t *)malloc(MSG_LEN);
    if (!ctx.plain || !ctx.cipher || !ctx.dec) return 1;
    bench_fill_corpus(ctx.plain, MSG_LEN);

    int rc = bench_run_harness("monocypher", bench_monocypher_iter, &ctx, 1, 7);
    free(ctx.plain);
    free(ctx.cipher);
    free(ctx.dec);
    return rc;
}
