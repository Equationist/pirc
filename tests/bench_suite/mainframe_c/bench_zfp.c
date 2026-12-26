/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: ZFP 1.0.1 (3D floating-point array compression &
 * decompression across 3D double and float grids: 3D orthogonal block
 * transforms, strided accesses, fixed-accuracy/rate/precision/reversible modes,
 * and embedded bit-plane coding).
 */

#include "../lib/bench_common.h"
#include "zfp.h"
#include <math.h>
#include <string.h>

#define GRID_NX 64u
#define GRID_NY 64u
#define GRID_NZ 64u
#define GRID_N  (GRID_NX * GRID_NY * GRID_NZ)

#define SUB_N   32u

typedef struct {
    double  *d_in;
    double  *d_out;
    float   *f_in;
    float   *f_out;
    float   *f_rev_in;
    float   *f_rev_out;
    uint8_t *cmp_buf;
    size_t   cmp_cap;
} ZfpCtx;

/* Deterministic 3D smooth scientific field using exact rational/polynomial
 * arithmetic (no transcendental libm variance across platforms). */
static double synth_field_3d(size_t x, size_t y, size_t z, size_t nx, size_t ny, size_t nz) {
    double fx = ((double)x + 0.5) / (double)nx * 2.0 - 1.0;
    double fy = ((double)y + 0.5) / (double)ny * 2.0 - 1.0;
    double fz = ((double)z + 0.5) / (double)nz * 2.0 - 1.0;
    double r2 = fx * fx + fy * fy + fz * fz;
    /* Smooth vortex + Chebyshev-like wave harmonics */
    double tx = 4.0 * fx * fx * fx - 3.0 * fx;
    double ty = 8.0 * fy * fy * fy * fy - 8.0 * fy * fy + 1.0;
    double tz = 2.0 * fz * fz - 1.0;
    double vortex = (fx * fy - 0.5 * fz) / (1.0 + 3.0 * r2);
    double wave = 0.6 * tx * ty + 0.35 * ty * tz + 0.25 * tx * tz;
    return 10.0 * vortex + 2.5 * wave + 0.125 * (fx + 2.0 * fy - 3.0 * fz);
}

static uint64_t bench_zfp_iter(void *vp) {
    ZfpCtx *ctx = (ZfpCtx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);

    bitstream *bs = stream_open(ctx->cmp_buf, ctx->cmp_cap);
    zfp_stream *zfp = zfp_stream_open(bs);
    if (!bs || !zfp) {
        fprintf(stderr, "zfp stream_open failed\n");
        exit(1);
    }

    /* 1. Contiguous 3D double grid: fixed-accuracy mode (tol = 1e-6) */
    {
        zfp_field *fin = zfp_field_3d(ctx->d_in, zfp_type_double, GRID_NX, GRID_NY, GRID_NZ);
        zfp_field *fout = zfp_field_3d(ctx->d_out, zfp_type_double, GRID_NX, GRID_NY, GRID_NZ);
        zfp_stream_set_accuracy(zfp, 1e-6);

        zfp_stream_rewind(zfp);
        size_t csz = zfp_compress(zfp, fin);
        if (csz == 0 || csz > ctx->cmp_cap) {
            fprintf(stderr, "zfp 3D double compress failed\n");
            exit(1);
        }
        zfp_stream_rewind(zfp);
        size_t dsz = zfp_decompress(zfp, fout);
        if (dsz != csz) {
            fprintf(stderr, "zfp 3D double decompress mismatch: %zu vs %zu\n", dsz, csz);
            exit(1);
        }
        chk ^= (uint64_t)csz * UINT64_C(0x9e3779b97f4a7c15);
        chk = bench_fnv1a(ctx->cmp_buf, csz < 8192u ? csz : 8192u, chk);
        /* Spot-check accuracy bound and hash decompressed samples */
        double max_err = 0.0;
        for (size_t i = 0; i < GRID_N; i += 64u) {
            double err = fabs(ctx->d_in[i] - ctx->d_out[i]);
            if (err > max_err) max_err = err;
        }
        if (max_err > 1e-5) {
            fprintf(stderr, "zfp 3D double accuracy error too large: %g\n", max_err);
            exit(1);
        }
        chk = bench_fnv1a(ctx->d_out, 4096u, chk);
        zfp_field_free(fin);
        zfp_field_free(fout);
    }

    /* 2. Strided (transposed x<->y) 3D double grid: fixed-rate mode (16 bits/val) */
    {
        zfp_field *fin = zfp_field_3d(ctx->d_in, zfp_type_double, GRID_NY, GRID_NX, GRID_NZ);
        zfp_field *fout = zfp_field_3d(ctx->d_out, zfp_type_double, GRID_NY, GRID_NX, GRID_NZ);
        zfp_field_set_stride_3d(fin, (ptrdiff_t)GRID_NX, 1, (ptrdiff_t)(GRID_NX * GRID_NY));
        zfp_field_set_stride_3d(fout, (ptrdiff_t)GRID_NX, 1, (ptrdiff_t)(GRID_NX * GRID_NY));
        zfp_stream_set_rate(zfp, 16.0, zfp_type_double, 3u, zfp_false);

        zfp_stream_rewind(zfp);
        size_t csz = zfp_compress(zfp, fin);
        if (csz == 0 || csz > ctx->cmp_cap) {
            fprintf(stderr, "zfp 3D strided double compress failed\n");
            exit(1);
        }
        zfp_stream_rewind(zfp);
        size_t dsz = zfp_decompress(zfp, fout);
        if (dsz != csz) {
            fprintf(stderr, "zfp 3D strided double decompress failed\n");
            exit(1);
        }
        chk ^= (uint64_t)csz * UINT64_C(0x517cc1b727220a95);
        chk = bench_fnv1a(ctx->cmp_buf, csz < 8192u ? csz : 8192u, chk);
        chk = bench_fnv1a(ctx->d_out + 1024u, 4096u, chk);
        zfp_field_free(fin);
        zfp_field_free(fout);
    }

    /* 3. Contiguous 3D float grid: fixed-precision mode (16 bit planes) */
    {
        zfp_field *fin = zfp_field_3d(ctx->f_in, zfp_type_float, GRID_NX, GRID_NY, GRID_NZ);
        zfp_field *fout = zfp_field_3d(ctx->f_out, zfp_type_float, GRID_NX, GRID_NY, GRID_NZ);
        zfp_stream_set_precision(zfp, 16u);

        zfp_stream_rewind(zfp);
        size_t csz = zfp_compress(zfp, fin);
        if (csz == 0 || csz > ctx->cmp_cap) {
            fprintf(stderr, "zfp 3D float compress failed\n");
            exit(1);
        }
        zfp_stream_rewind(zfp);
        size_t dsz = zfp_decompress(zfp, fout);
        if (dsz != csz) {
            fprintf(stderr, "zfp 3D float decompress failed\n");
            exit(1);
        }
        chk ^= (uint64_t)csz * UINT64_C(0x100000001b3);
        chk = bench_fnv1a(ctx->cmp_buf, csz < 8192u ? csz : 8192u, chk);
        chk = bench_fnv1a(ctx->f_out, 4096u, chk);
        zfp_field_free(fin);
        zfp_field_free(fout);
    }

    /* 4. Reversible (bit-exact lossless) 3D float sub-grid */
    {
        zfp_field *fin = zfp_field_3d(ctx->f_rev_in, zfp_type_float, SUB_N, SUB_N, SUB_N);
        zfp_field *fout = zfp_field_3d(ctx->f_rev_out, zfp_type_float, SUB_N, SUB_N, SUB_N);
        zfp_stream_set_reversible(zfp);

        zfp_stream_rewind(zfp);
        size_t csz = zfp_compress(zfp, fin);
        if (csz == 0 || csz > ctx->cmp_cap) {
            fprintf(stderr, "zfp 3D reversible compress failed\n");
            exit(1);
        }
        zfp_stream_rewind(zfp);
        size_t dsz = zfp_decompress(zfp, fout);
        if (dsz != csz ||
            memcmp(ctx->f_rev_in, ctx->f_rev_out, SUB_N * SUB_N * SUB_N * sizeof(float)) != 0) {
            fprintf(stderr, "zfp 3D reversible roundtrip mismatch\n");
            exit(1);
        }
        chk ^= (uint64_t)csz;
        chk = bench_fnv1a(ctx->cmp_buf, csz < 4096u ? csz : 4096u, chk);
        zfp_field_free(fin);
        zfp_field_free(fout);
    }

    zfp_stream_close(zfp);
    stream_close(bs);
    return chk;
}

int main(void) {
    ZfpCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.d_in      = (double *)malloc(GRID_N * sizeof(double));
    ctx.d_out     = (double *)malloc(GRID_N * sizeof(double));
    ctx.f_in      = (float *)malloc(GRID_N * sizeof(float));
    ctx.f_out     = (float *)malloc(GRID_N * sizeof(float));
    ctx.f_rev_in  = (float *)malloc(SUB_N * SUB_N * SUB_N * sizeof(float));
    ctx.f_rev_out = (float *)malloc(SUB_N * SUB_N * SUB_N * sizeof(float));
    /* Generous compressed buffer capacity (> max double grid size) */
    ctx.cmp_cap   = GRID_N * sizeof(double) + 65536u;
    ctx.cmp_buf   = (uint8_t *)malloc(ctx.cmp_cap);
    if (!ctx.d_in || !ctx.d_out || !ctx.f_in || !ctx.f_out ||
        !ctx.f_rev_in || !ctx.f_rev_out || !ctx.cmp_buf) {
        return 1;
    }

    for (size_t z = 0; z < GRID_NZ; ++z) {
        for (size_t y = 0; y < GRID_NY; ++y) {
            for (size_t x = 0; x < GRID_NX; ++x) {
                size_t idx = (z * GRID_NY + y) * GRID_NX + x;
                double v = synth_field_3d(x, y, z, GRID_NX, GRID_NY, GRID_NZ);
                ctx.d_in[idx] = v;
                ctx.f_in[idx] = (float)v;
            }
        }
    }
    for (size_t z = 0; z < SUB_N; ++z) {
        for (size_t y = 0; y < SUB_N; ++y) {
            for (size_t x = 0; x < SUB_N; ++x) {
                size_t idx = (z * SUB_N + y) * SUB_N + x;
                ctx.f_rev_in[idx] = (float)synth_field_3d(x, y, z, SUB_N, SUB_N, SUB_N);
            }
        }
    }

    int rc = bench_run_harness("zfp", bench_zfp_iter, &ctx, 2, 9);
    free(ctx.d_in);
    free(ctx.d_out);
    free(ctx.f_in);
    free(ctx.f_out);
    free(ctx.f_rev_in);
    free(ctx.f_rev_out);
    free(ctx.cmp_buf);
    return rc;
}
