/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: Google Brotli (LZ77 + 2nd-order context-modeled
 * canonical Huffman + static dictionary web compression & decompression).
 */

#include "../lib/bench_common.h"
#include "brotli/encode.h"
#include "brotli/decode.h"
#include <string.h>

typedef struct {
    uint8_t *src;
    uint8_t *comp;
    uint8_t *decomp;
    size_t   src_len;
    size_t   comp_cap;
} BrotliCtx;

static uint64_t bench_brotli_iter(void *vp) {
    BrotliCtx *ctx = (BrotliCtx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);
    static const int qualities[2] = { 4, 6 };

    for (int qi = 0; qi < 2; ++qi) {
        size_t clen = ctx->comp_cap;
        BROTLI_BOOL ok = BrotliEncoderCompress(
            qualities[qi], BROTLI_DEFAULT_WINDOW, BROTLI_MODE_TEXT,
            ctx->src_len, ctx->src, &clen, ctx->comp);
        if (!ok || clen == 0) {
            fprintf(stderr, "BrotliEncoderCompress failed (q=%d)\n", qualities[qi]);
            exit(1);
        }
        chk = bench_fnv1a(ctx->comp, clen, chk);

        for (int dec = 0; dec < 3; ++dec) {
            size_t dlen = ctx->src_len;
            BrotliDecoderResult dr = BrotliDecoderDecompress(
                clen, ctx->comp, &dlen, ctx->decomp);
            if (dr != BROTLI_DECODER_RESULT_SUCCESS || dlen != ctx->src_len) {
                fprintf(stderr, "BrotliDecoderDecompress failed\n");
                exit(1);
            }
            if (dec == 0 && memcmp(ctx->src, ctx->decomp, ctx->src_len) != 0) {
                fprintf(stderr, "brotli round-trip mismatch\n");
                exit(1);
            }
            chk ^= (uint64_t)dlen * UINT64_C(0x9e3779b97f4a7c15);
        }
    }
    return chk;
}

int main(void) {
    BrotliCtx ctx;
    ctx.src_len  = 192u * 1024u;
    ctx.comp_cap = BrotliEncoderMaxCompressedSize(ctx.src_len) + 64u;
    ctx.src      = (uint8_t *)malloc(ctx.src_len);
    ctx.comp     = (uint8_t *)malloc(ctx.comp_cap);
    ctx.decomp   = (uint8_t *)malloc(ctx.src_len);
    if (!ctx.src || !ctx.comp || !ctx.decomp) return 1;

    bench_fill_corpus(ctx.src, ctx.src_len);

    int rc = bench_run_harness("brotli", bench_brotli_iter, &ctx, 1, 7);
    free(ctx.src);
    free(ctx.comp);
    free(ctx.decomp);
    return rc;
}
