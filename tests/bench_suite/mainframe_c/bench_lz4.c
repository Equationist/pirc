/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: LZ4 (block compress + decompress on 2 MiB corpus, 8 rounds).
 */

#include "../lib/bench_common.h"
#include "lz4.h"
#include <string.h>

#define CORPUS_LEN (2u * 1024u * 1024u)

typedef struct {
    char *src;
    char *cmp;
    char *dst;
    int   cmp_cap;
} Lz4Ctx;

static uint64_t bench_lz4_iter(void *vp) {
    Lz4Ctx *ctx = (Lz4Ctx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);
    for (int rep = 0; rep < 8; ++rep) {
        int csz = LZ4_compress_default(ctx->src, ctx->cmp, (int)CORPUS_LEN, ctx->cmp_cap);
        if (csz <= 0) {
            fprintf(stderr, "LZ4_compress_default failed\n");
            exit(1);
        }
        int dsz = LZ4_decompress_safe(ctx->cmp, ctx->dst, csz, (int)CORPUS_LEN);
        if (dsz != (int)CORPUS_LEN) {
            fprintf(stderr, "LZ4_decompress_safe failed: %d\n", dsz);
            exit(1);
        }
        if (rep == 0 && memcmp(ctx->src, ctx->dst, CORPUS_LEN) != 0) {
            fprintf(stderr, "LZ4 roundtrip mismatch\n");
            exit(1);
        }
        chk ^= (uint64_t)(uint32_t)csz;
        chk = bench_fnv1a(ctx->cmp, (size_t)(csz < 4096 ? csz : 4096), chk);
        chk = bench_fnv1a(ctx->dst + (rep * 1024), 4096u, chk);
    }
    return chk;
}

int main(void) {
    Lz4Ctx ctx;
    ctx.src = (char *)malloc(CORPUS_LEN);
    ctx.cmp_cap = LZ4_compressBound((int)CORPUS_LEN);
    ctx.cmp = (char *)malloc((size_t)ctx.cmp_cap);
    ctx.dst = (char *)malloc(CORPUS_LEN);
    if (!ctx.src || !ctx.cmp || !ctx.dst) return 1;
    bench_fill_corpus((uint8_t *)ctx.src, CORPUS_LEN);

    int rc = bench_run_harness("lz4", bench_lz4_iter, &ctx, 2, 9);
    free(ctx.src);
    free(ctx.cmp);
    free(ctx.dst);
    return rc;
}
