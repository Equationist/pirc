/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: xxHash (XXH64 + XXH3_64bits + XXH3_128bits over multi-size buffers).
 * Pure portable C scalar path (XXH_VECTOR=XXH_SCALAR) to measure compiler integer/i128/unroll codegen.
 */

#define XXH_INLINE_ALL
#define XXH_VECTOR XXH_SCALAR
#include "../lib/bench_common.h"
#include "xxhash.h"

#define BUF_LEN (1024u * 1024u)

static uint64_t bench_xxhash_iter(void *vp) {
    const uint8_t *buf = (const uint8_t *)vp;
    uint64_t chk = UINT64_C(0x123456789abcdef0);
    /* Large streaming hashes (16 x 1 MiB) */
    for (int r = 0; r < 16; ++r) {
        chk ^= XXH64(buf, BUF_LEN, chk);
        chk ^= XXH3_64bits_withSeed(buf, BUF_LEN, chk);
        XXH128_hash_t h128 = XXH3_128bits_withSeed(buf, BUF_LEN, chk);
        chk ^= h128.low64 ^ (h128.high64 * UINT64_C(0x9e3779b97f4a7c15));
    }
    /* Small/medium key hashing mix (1..512 bytes, 40000 calls) */
    for (size_t i = 0; i < 40000u; ++i) {
        size_t len = (i * 37u) % 512u + 1u;
        size_t off = (i * 131u) % (BUF_LEN - 512u);
        chk ^= XXH3_64bits_withSeed(buf + off, len, chk);
    }
    return chk;
}

int main(void) {
    uint8_t *buf = (uint8_t *)malloc(BUF_LEN);
    if (!buf) return 1;
    bench_fill_corpus(buf, BUF_LEN);
    int rc = bench_run_harness("xxhash", bench_xxhash_iter, buf, 2, 9);
    free(buf);
    return rc;
}
