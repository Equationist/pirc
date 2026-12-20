/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: Qhull 8.0.2 reentrant computational geometry
 * (3D Convex Hull & 3D Delaunay Triangulation via libqhull_r).
 */

#include "../lib/bench_common.h"
#include "libqhull_r/libqhull_r.h"
#include <math.h>
#include <string.h>

typedef struct {
    coordT *pts_hull;
    int     n_hull;
    coordT *pts_del;
    int     n_del;
    FILE   *devnull;
} QhullCtx;

static void generate_points(QhullCtx *ctx) {
    /* 1. 3D points near ellipsoid shell + interior for 3D convex hull */
    ctx->n_hull = 2400;
    ctx->pts_hull = (coordT *)malloc((size_t)ctx->n_hull * 3u * sizeof(coordT));
    if (!ctx->pts_hull) exit(1);

    uint64_t st = UINT64_C(0x243f6a8885a308d3);
    for (int i = 0; i < ctx->n_hull; ++i) {
        double u[3];
        for (int k = 0; k < 3; ++k) {
            st ^= st << 13; st ^= st >> 7; st ^= st << 17;
            u[k] = ((double)(st & 0xFFFFFFu) / (double)0x1000000u) * 2.0 - 1.0;
        }
        double norm = sqrt(u[0]*u[0] + u[1]*u[1] + u[2]*u[2]) + 1e-9;
        double rad = (i % 4 == 0) ? (0.4 + 0.5 * (double)(i % 17) / 17.0) : 1.0;
        ctx->pts_hull[3*i + 0] = (u[0] / norm) * rad * 1.3;
        ctx->pts_hull[3*i + 1] = (u[1] / norm) * rad * 0.9;
        ctx->pts_hull[3*i + 2] = (u[2] / norm) * rad * 1.1;
    }

    /* 2. 3D points for 3D Delaunay triangulation (lifted to 4D paraboloid) */
    ctx->n_del = 480;
    ctx->pts_del = (coordT *)malloc((size_t)ctx->n_del * 3u * sizeof(coordT));
    if (!ctx->pts_del) exit(1);
    for (int i = 0; i < ctx->n_del; ++i) {
        for (int k = 0; k < 3; ++k) {
            st ^= st << 13; st ^= st >> 7; st ^= st << 17;
            ctx->pts_del[3*i + k] = ((double)(st & 0xFFFFFFu) / (double)0x1000000u) * 10.0 - 5.0;
        }
    }
}

static uint64_t run_qhull_task(coordT *pts, int dim, int npts,
                               char *flags, FILE *devnull) {
    qhT qh_mem;
    qhT *qh = &qh_mem;
    QHULL_LIB_CHECK
    qh_zero(qh, devnull);

    int exitcode = qh_new_qhull(qh, dim, npts, pts, False, flags, devnull, devnull);
    if (exitcode != 0) {
        fprintf(stderr, "qh_new_qhull failed (%d)\n", exitcode);
        exit(1);
    }

    uint64_t acc = (uint64_t)qh->num_facets * UINT64_C(0x9e3779b97f4a7c15)
                 ^ (uint64_t)qh->num_vertices * UINT64_C(0x100000001b3);
    int64_t area_q = (int64_t)(qh->totarea * 100.0 + 0.5);
    int64_t vol_q  = (int64_t)(qh->totvol  * 100.0 + 0.5);
    acc ^= (uint64_t)area_q ^ ((uint64_t)vol_q << 17u);

    qh_freeqhull(qh, !qh_ALL);
    int curlong = 0, totlong = 0;
    qh_memfreeshort(qh, &curlong, &totlong);
    return acc;
}

static uint64_t bench_qhull_iter(void *vp) {
    QhullCtx *ctx = (QhullCtx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);
    char flags_hull[] = "qhull Qt FA";
    char flags_del[]  = "qhull d Qt Qbb Qc Qz";

    for (int rep = 0; rep < 2; ++rep) {
        chk ^= run_qhull_task(ctx->pts_hull, 3, ctx->n_hull, flags_hull, ctx->devnull);
        chk *= UINT64_C(0x100000001b3);
        chk ^= run_qhull_task(ctx->pts_del, 3, ctx->n_del, flags_del, ctx->devnull);
        chk *= UINT64_C(0x100000001b3);
    }
    return chk;
}

int main(void) {
    QhullCtx ctx;
    generate_points(&ctx);
    ctx.devnull = fopen("/dev/null", "wb");
    if (!ctx.devnull) return 1;

    int rc = bench_run_harness("qhull", bench_qhull_iter, &ctx, 1, 7);
    fclose(ctx.devnull);
    free(ctx.pts_hull);
    free(ctx.pts_del);
    return rc;
}
