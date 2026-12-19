/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: zlib (deflate + inflate on 512 KiB mixed realistic corpus).
 */

#include "../lib/bench_common.h"
#include "zlib.h"
#include <string.h>

#define CORPUS_LEN (512u * 1024u)

typedef struct {
    uint8_t *src;
    uint8_t *cmp;
    uint8_t *dst;
    uLongf   cmp_cap;
} ZlibCtx;

static uint64_t bench_zlib_iter(void *vp) {
    ZlibCtx *ctx = (ZlibCtx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);
    static const int levels[2] = { 1, 6 };

    for (int i = 0; i < 2; ++i) {
        uLongf clen = ctx->cmp_cap;
        int rc = compress2(ctx->cmp, &clen, ctx->src, (uLong)CORPUS_LEN, levels[i]);
        if (rc != Z_OK) {
            fprintf(stderr, "zlib compress2 failed: %d\n", rc);
            exit(1);
        }
        uLongf dlen = (uLongf)CORPUS_LEN;
        rc = uncompress(ctx->dst, &dlen, ctx->cmp, clen);
        if (rc != Z_OK || dlen != CORPUS_LEN || memcmp(ctx->src, ctx->dst, CORPUS_LEN) != 0) {
            fprintf(stderr, "zlib roundtrip mismatch!\n");
            exit(1);
        }
        chk = bench_fnv1a(ctx->cmp, (size_t)clen, chk);
        chk ^= (uint64_t)clen * UINT64_C(0x9e3779b97f4a7c15);
        uLong ad = adler32(0L, Z_NULL, 0);
        ad = adler32(ad, ctx->dst, (uInt)CORPUS_LEN);
        uLong cr = crc32(0L, Z_NULL, 0);
        cr = crc32(cr, ctx->dst, (uInt)CORPUS_LEN);
        chk ^= ((uint64_t)ad << 32) ^ (uint64_t)cr;
    }
    return chk;
}

int main(void) {
    ZlibCtx ctx;
    ctx.src = (uint8_t *)malloc(CORPUS_LEN);
    ctx.cmp_cap = compressBound((uLong)CORPUS_LEN);
    ctx.cmp = (uint8_t *)malloc((size_t)ctx.cmp_cap);
    ctx.dst = (uint8_t *)malloc(CORPUS_LEN);
    if (!ctx.src || !ctx.cmp || !ctx.dst) return 1;
    bench_fill_corpus(ctx.src, CORPUS_LEN);

    int rc = bench_run_harness("zlib", bench_zlib_iter, &ctx, 1, 7);
    free(ctx.src);
    free(ctx.cmp);
    free(ctx.dst);
    return rc;
}
