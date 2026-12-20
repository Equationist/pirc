/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 14: Ascon-AEAD128 & Ascon-Hash256 (NIST SP 800-232, CC0)
 *   Upstream: ascon/ascon-c pure C99 reference implementation (zero assembly).
 *   Exercises authenticated encryption, decryption + tag verification, and
 *   cryptographic sponge hashing tailored for constrained microcontrollers.
 */

#include "emb_bench.h"
#include <string.h>

#include "../.upstream/emb_ascon_aead/aead.c"
#undef CRYPTO_BYTES
#define CRYPTO_BYTES 32
#include "../.upstream/emb_ascon_hash/hash.c"

#if EMB_TINY
#define MSG_LEN 64u
#define ROUNDS  2u
#else
#define MSG_LEN 192u
#define ROUNDS  16u
#endif

static uint8_t g_key[16];
static uint8_t g_nonce[16];
static uint8_t g_ad[24];
static uint8_t g_pt[MSG_LEN];
static uint8_t g_ct[MSG_LEN + 16u];
static uint8_t g_dec[MSG_LEN];
static uint8_t g_digest[32];

int main(void) {
    for (size_t i = 0; i < 16u; ++i) {
        g_key[i]   = (uint8_t)(0xA5u ^ (i * 11u));
        g_nonce[i] = (uint8_t)(0x3Cu + (i * 7u));
    }
    for (size_t i = 0; i < sizeof(g_ad); ++i) {
        g_ad[i] = (uint8_t)(0x50u + i);
    }
    for (size_t i = 0; i < MSG_LEN; ++i) {
        g_pt[i] = (uint8_t)((i * 29u + 17u) & 0xFFu);
    }

    uint32_t chk = UINT32_C(2166136261);
    for (uint8_t r = 0; r < ROUNDS; ++r) {
        g_nonce[0] = r;
        unsigned long long clen = 0u, mlen = 0u;
        crypto_aead_encrypt(g_ct, &clen, g_pt, (unsigned long long)MSG_LEN,
                            g_ad, (unsigned long long)sizeof(g_ad),
                            NULL, g_nonce, g_key);
        int ok = crypto_aead_decrypt(g_dec, &mlen, NULL, g_ct, clen,
                                     g_ad, (unsigned long long)sizeof(g_ad),
                                     g_nonce, g_key);
        if (ok != 0 || mlen != (unsigned long long)MSG_LEN ||
            memcmp(g_dec, g_pt, MSG_LEN) != 0) {
            chk = 0xDEAD0014u;
            break;
        }
        crypto_hash(g_digest, g_ct, clen);
        chk = emb_fnv1a_bytes(g_digest, 32u, chk);
        /* Chain digest back into next round's plaintext & key */
        for (size_t i = 0; i < 16u; ++i) g_key[i] ^= g_digest[i];
        g_pt[r % MSG_LEN] ^= g_digest[16u + (r & 15u)];
    }
    emb_print_chk(chk);
    return 0;
}
