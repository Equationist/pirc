/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: Zstandard (FSE/ANS entropy coding + LZ77 + Huffman).
 */

#include "../lib/bench_common.h"
#include "zstd.h"
#include <string.h>

#define ZSTD_SRC_LEN (512u * 1024u)

typedef struct {
    uint8_t   *src;
    uint8_t   *cmp;
    uint8_t   *dst;
    size_t     cmp_cap;
    ZSTD_CCtx *cctx;
    ZSTD_DCtx *dctx;
} ZstdCtx;

static uint64_t bench_zstd_iter(void *vp) {
    ZstdCtx *ctx = (ZstdCtx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);
    static const int levels[2] = { 1, 5 };

    for (int li = 0; li < 2; ++li) {
        int reps = (li == 0) ? 4 : 2;
        for (int r = 0; r < reps; ++r) {
            size_t clen = ZSTD_compressCCtx(ctx->cctx, ctx->cmp, ctx->cmp_cap,
                                            ctx->src, ZSTD_SRC_LEN, levels[li]);
            if (ZSTD_isError(clen)) {
                fprintf(stderr, "ZSTD_compressCCtx failed: %s\n", ZSTD_getErrorName(clen));
                exit(1);
            }
            size_t dlen = ZSTD_decompressDCtx(ctx->dctx, ctx->dst, ZSTD_SRC_LEN,
                                              ctx->cmp, clen);
            if (ZSTD_isError(dlen) || dlen != ZSTD_SRC_LEN ||
                memcmp(ctx->src, ctx->dst, ZSTD_SRC_LEN) != 0) {
                fprintf(stderr, "ZSTD_decompressDCtx mismatch\n");
                exit(1);
            }
            chk = bench_fnv1a(ctx->cmp, clen < 4096u ? clen : 4096u, chk);
            chk ^= (uint64_t)clen * UINT64_C(0x9e3779b97f4a7c15);
        }
    }
    return chk;
}

int main(void) {
    ZstdCtx ctx;
    ctx.cmp_cap = ZSTD_compressBound(ZSTD_SRC_LEN);
    ctx.src = (uint8_t *)malloc(ZSTD_SRC_LEN);
    ctx.cmp = (uint8_t *)malloc(ctx.cmp_cap);
    ctx.dst = (uint8_t *)malloc(ZSTD_SRC_LEN);
    ctx.cctx = ZSTD_createCCtx();
    ctx.dctx = ZSTD_createDCtx();
    if (!ctx.src || !ctx.cmp || !ctx.dst || !ctx.cctx || !ctx.dctx) return 1;
    bench_fill_corpus(ctx.src, ZSTD_SRC_LEN);

    int rc = bench_run_harness("zstd", bench_zstd_iter, &ctx, 1, 7);
    ZSTD_freeCCtx(ctx.cctx);
    ZSTD_freeDCtx(ctx.dctx);
    free(ctx.src);
    free(ctx.cmp);
    free(ctx.dst);
    return rc;
}
