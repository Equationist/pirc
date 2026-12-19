/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: Reference C BLAS (dgemm, sgemm, dgemv, dtrsm, daxpy, ddot).
 * Directly paired 1-to-1 with mainframe_f77/bench_blas.f to compare C aliasing
 * (with restrict) against Fortran 77 noalias semantics.
 */

#include "../lib/bench_common.h"
#include <math.h>
#include <string.h>

static void c_daxpy(int n, double da, const double *restrict dx, double *restrict dy) {
    for (int i = 0; i < n; ++i) dy[i] += da * dx[i];
}

static double c_ddot(int n, const double *restrict dx, const double *restrict dy) {
    double s = 0.0;
    for (int i = 0; i < n; ++i) s += dx[i] * dy[i];
    return s;
}

/* Column-major DGEMV: y := alpha*A*x + beta*y (matches Netlib BLAS DGEMV 'N') */
static void c_dgemv_n(int m, int n, double alpha,
                      const double *restrict a, int lda,
                      const double *restrict x, double beta,
                      double *restrict y) {
    for (int i = 0; i < m; ++i) y[i] *= beta;
    for (int j = 0; j < n; ++j) {
        double temp = alpha * x[j];
        const double *col = a + (size_t)j * (size_t)lda;
        for (int i = 0; i < m; ++i) y[i] += temp * col[i];
    }
}

/* Column-major DGEMM: C := alpha*A*B + beta*C (matches Netlib BLAS DGEMM 'N','N') */
static void c_dgemm_nn(int m, int n, int k, double alpha,
                       const double *restrict a, int lda,
                       const double *restrict b, int ldb,
                       double beta, double *restrict c, int ldc) {
    for (int j = 0; j < n; ++j) {
        double *cj = c + (size_t)j * (size_t)ldc;
        for (int i = 0; i < m; ++i) cj[i] *= beta;
        for (int l = 0; l < k; ++l) {
            double temp = alpha * b[(size_t)j * (size_t)ldb + (size_t)l];
            const double *al = a + (size_t)l * (size_t)lda;
            for (int i = 0; i < m; ++i) cj[i] += temp * al[i];
        }
    }
}

/* Column-major SGEMM: C := alpha*A*B + beta*C (matches Netlib BLAS SGEMM 'N','N') */
static void c_sgemm_nn(int m, int n, int k, float alpha,
                       const float *restrict a, int lda,
                       const float *restrict b, int ldb,
                       float beta, float *restrict c, int ldc) {
    for (int j = 0; j < n; ++j) {
        float *cj = c + (size_t)j * (size_t)ldc;
        for (int i = 0; i < m; ++i) cj[i] *= beta;
        for (int l = 0; l < k; ++l) {
            float temp = alpha * b[(size_t)j * (size_t)ldb + (size_t)l];
            const float *al = a + (size_t)l * (size_t)lda;
            for (int i = 0; i < m; ++i) cj[i] += temp * al[i];
        }
    }
}

/* Column-major DTRSM: Left, Lower, NoTrans, NonUnit: solve L*X = alpha*B */
static void c_dtrsm_llnn(int m, int n, double alpha,
                         const double *restrict a, int lda,
                         double *restrict b, int ldb) {
    for (int j = 0; j < n; ++j) {
        double *bj = b + (size_t)j * (size_t)ldb;
        for (int i = 0; i < m; ++i) bj[i] *= alpha;
        for (int k = 0; k < m; ++k) {
            if (bj[k] != 0.0) {
                bj[k] /= a[(size_t)k * (size_t)lda + (size_t)k];
                double bk = bj[k];
                const double *ak = a + (size_t)k * (size_t)lda;
                for (int i = k + 1; i < m; ++i) bj[i] -= bk * ak[i];
            }
        }
    }
}

#define N_MAT 192
#define N_VEC 65536

typedef struct {
    double *da, *db, *dc, *dl, *dx, *dy;
    float  *sa, *sb, *sc;
} BlasCtx;

static uint64_t bench_cblas_iter(void *vp) {
    BlasCtx *ctx = (BlasCtx *)vp;
    /* Re-initialize outputs deterministically */
    for (int i = 0; i < N_MAT * N_MAT; ++i) {
        ctx->dc[i] = 0.0;
        ctx->sc[i] = 0.0f;
    }
    for (int i = 0; i < N_VEC; ++i) ctx->dy[i] = 0.5;

    /* 1. Level-1: DAXPY + DDOT (40 reps x 65536) */
    double dot_acc = 0.0;
    for (int r = 0; r < 40; ++r) {
        c_daxpy(N_VEC, 1.0001, ctx->dx, ctx->dy);
        dot_acc += c_ddot(N_VEC, ctx->dx, ctx->dy);
    }

    /* 2. Level-2: DGEMV (40 reps x 192x192) */
    for (int r = 0; r < 40; ++r) {
        c_dgemv_n(N_MAT, N_MAT, 1.0, ctx->da, N_MAT, ctx->dx, 0.5, ctx->dy);
    }

    /* 3. Level-3: DGEMM (192x192x192, 2 reps) + SGEMM (192x192x192, 4 reps) + DTRSM */
    for (int r = 0; r < 2; ++r) {
        c_dgemm_nn(N_MAT, N_MAT, N_MAT, 1.0, ctx->da, N_MAT, ctx->db, N_MAT, 0.25, ctx->dc, N_MAT);
    }
    for (int r = 0; r < 4; ++r) {
        c_sgemm_nn(N_MAT, N_MAT, N_MAT, 1.0f, ctx->sa, N_MAT, ctx->sb, N_MAT, 0.25f, ctx->sc, N_MAT);
    }
    c_dtrsm_llnn(N_MAT, N_MAT, 1.0, ctx->dl, N_MAT, ctx->dc, N_MAT);

    double sum_d = dot_acc * 1e-6;
    double sum_s = 0.0;
    for (int i = 0; i < N_MAT * N_MAT; ++i) {
        sum_d += ctx->dc[i];
        sum_s += (double)ctx->sc[i];
    }
    int64_t qd = (int64_t)llround(sum_d * 100.0);
    int64_t qs = (int64_t)llround(sum_s * 10.0);
    return ((uint64_t)qd * UINT64_C(0x9e3779b97f4a7c15)) ^ (uint64_t)qs;
}

int main(void) {
    BlasCtx ctx;
    size_t m2 = (size_t)N_MAT * (size_t)N_MAT;
    ctx.da = (double *)malloc(m2 * sizeof(double));
    ctx.db = (double *)malloc(m2 * sizeof(double));
    ctx.dc = (double *)malloc(m2 * sizeof(double));
    ctx.dl = (double *)malloc(m2 * sizeof(double));
    ctx.sa = (float *)malloc(m2 * sizeof(float));
    ctx.sb = (float *)malloc(m2 * sizeof(float));
    ctx.sc = (float *)malloc(m2 * sizeof(float));
    ctx.dx = (double *)malloc(N_VEC * sizeof(double));
    ctx.dy = (double *)malloc(N_VEC * sizeof(double));
    if (!ctx.da || !ctx.db || !ctx.dc || !ctx.dl || !ctx.sa || !ctx.sb || !ctx.sc || !ctx.dx || !ctx.dy)
        return 1;

    for (int j = 0; j < N_MAT; ++j) {
        for (int i = 0; i < N_MAT; ++i) {
            size_t idx = (size_t)j * (size_t)N_MAT + (size_t)i;
            double va = (double)((i * 13 + j * 7) % 97 - 48) / 97.0;
            double vb = (double)((i * 5 + j * 11) % 89 - 44) / 89.0;
            ctx.da[idx] = va;
            ctx.db[idx] = vb;
            ctx.dl[idx] = (i == j) ? 4.0 : ((i > j) ? va * 0.01 : 0.0);
            ctx.sa[idx] = (float)va;
            ctx.sb[idx] = (float)vb;
        }
    }
    for (int i = 0; i < N_VEC; ++i) {
        ctx.dx[i] = (double)((i * 17) % 101 - 50) / 101.0;
    }

    int rc = bench_run_harness("cblas", bench_cblas_iter, &ctx, 1, 7);
    free(ctx.da); free(ctx.db); free(ctx.dc); free(ctx.dl);
    free(ctx.sa); free(ctx.sb); free(ctx.sc);
    free(ctx.dx); free(ctx.dy);
    return rc;
}
