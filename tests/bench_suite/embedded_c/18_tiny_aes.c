/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 18: tiny-AES-c AES-128 CBC & CTR (v1.0.0, Unlicense)
 *   Upstream: kokke/tiny-AES-c (zero-heap freestanding AES-128 cipher widely
 *   deployed on ARM Cortex-M, RISC-V, AVR, and MSP430 microcontrollers).
 */

#include "emb_bench.h"
#include <string.h>

#define CBC 1
#define CTR 1
#define ECB 1
#define AES128 1

#include "../.upstream/emb_tiny_aes/aes.c"

#if EMB_TINY
#define BUF_LEN 64u
#define ROUNDS  2u
#else
#define BUF_LEN 256u
#define ROUNDS  12u
#endif

static struct AES_ctx g_ctx;
static uint8_t g_key[16];
static uint8_t g_iv[16];
static uint8_t g_orig[BUF_LEN];
static uint8_t g_buf[BUF_LEN];

int main(void) {
    for (size_t i = 0; i < 16u; ++i) {
        g_key[i] = (uint8_t)(0x2Bu ^ (i * 19u));
        g_iv[i]  = (uint8_t)(0xF0u - (i * 5u));
    }
    for (size_t i = 0; i < BUF_LEN; ++i) {
        g_orig[i] = (uint8_t)((i * 37u + 11u) & 0xFFu);
    }

    uint32_t chk = UINT32_C(2166136261);
    for (uint8_t r = 0; r < ROUNDS; ++r) {
        g_iv[0] = r;
        memcpy(g_buf, g_orig, BUF_LEN);

        /* 1. AES-128-CBC encrypt -> hash ciphertext -> decrypt -> verify */
        AES_init_ctx_iv(&g_ctx, g_key, g_iv);
        AES_CBC_encrypt_buffer(&g_ctx, g_buf, BUF_LEN);
        chk = emb_fnv1a_bytes(g_buf, BUF_LEN, chk);

        AES_ctx_set_iv(&g_ctx, g_iv);
        AES_CBC_decrypt_buffer(&g_ctx, g_buf, BUF_LEN);
        if (memcmp(g_buf, g_orig, BUF_LEN) != 0) {
            chk = 0xDEAD0018u;
            break;
        }

        /* 2. AES-128-CTR encrypt -> hash ciphertext -> decrypt -> verify */
        AES_ctx_set_iv(&g_ctx, g_iv);
        AES_CTR_xcrypt_buffer(&g_ctx, g_buf, BUF_LEN);
        chk = emb_fnv1a_bytes(g_buf, BUF_LEN, chk);

        AES_ctx_set_iv(&g_ctx, g_iv);
        AES_CTR_xcrypt_buffer(&g_ctx, g_buf, BUF_LEN);
        if (memcmp(g_buf, g_orig, BUF_LEN) != 0) {
            chk = 0xDEAD0118u;
            break;
        }

        g_key[r & 15u] ^= g_buf[r % BUF_LEN];
    }
    emb_print_chk(chk);
    return 0;
}
