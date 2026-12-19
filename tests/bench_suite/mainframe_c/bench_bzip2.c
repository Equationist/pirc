/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: bzip2 (Burrows-Wheeler block sorting, MTF, canonical Huffman).
 */

#include "../lib/bench_common.h"
#include "bzlib.h"
#include <string.h>

#define BZ_SRC_LEN (256u * 1024u)
#define BZ_CMP_CAP (BZ_SRC_LEN + BZ_SRC_LEN / 10u + 1024u)

typedef struct {
    uint8_t *src;
    uint8_t *cmp;
    uint8_t *dst;
} Bz2Ctx;

static uint64_t bench_bzip2_iter(void *vp) {
    Bz2Ctx *ctx = (Bz2Ctx *)vp;
    unsigned int cmp_len = (unsigned int)BZ_CMP_CAP;
    int rc = BZ2_bzBuffToBuffCompress((char *)ctx->cmp, &cmp_len,
                                      (char *)ctx->src, (unsigned int)BZ_SRC_LEN,
                                      5, 0, 30);
    if (rc != BZ_OK) {
        fprintf(stderr, "BZ2_bzBuffToBuffCompress failed: %d\n", rc);
        exit(1);
    }

    unsigned int dst_len = (unsigned int)BZ_SRC_LEN;
    rc = BZ2_bzBuffToBuffDecompress((char *)ctx->dst, &dst_len,
                                    (char *)ctx->cmp, cmp_len, 0, 0);
    if (rc != BZ_OK || dst_len != (unsigned int)BZ_SRC_LEN ||
        memcmp(ctx->src, ctx->dst, BZ_SRC_LEN) != 0) {
        fprintf(stderr, "BZ2_bzBuffToBuffDecompress mismatch: rc=%d len=%u\n", rc, dst_len);
        exit(1);
    }

    uint64_t chk = bench_fnv1a(ctx->cmp, cmp_len, UINT64_C(0x13579bdf2468ace0));
    chk ^= (uint64_t)cmp_len * UINT64_C(0x9e3779b97f4a7c15);
    return chk;
}

int main(void) {
    Bz2Ctx ctx;
    ctx.src = (uint8_t *)malloc(BZ_SRC_LEN);
    ctx.cmp = (uint8_t *)malloc(BZ_CMP_CAP);
    ctx.dst = (uint8_t *)malloc(BZ_SRC_LEN);
    if (!ctx.src || !ctx.cmp || !ctx.dst) return 1;
    bench_fill_corpus(ctx.src, BZ_SRC_LEN);

    int rc = bench_run_harness("bzip2", bench_bzip2_iter, &ctx, 1, 7);
    free(ctx.src);
    free(ctx.cmp);
    free(ctx.dst);
    return rc;
}
