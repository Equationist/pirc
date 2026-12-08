/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECfp-2017 inspired: 510.parest (Biomedical Optical Tomography / FEM).
 * 2D Q1 Finite Element stiffness assembly into Compressed Sparse Row (CSR)
 * format + Jacobi-preconditioned Conjugate Gradient sparse linear solver.
 */
#include <math.h>
#include "bench_c_harness.h"

enum { M = 96, NDOF = M * M, MAX_NNZ = NDOF * 9 };

static int row_ptr[NDOF + 1];
static int col_idx[MAX_NNZ];
static double mat_val[MAX_NNZ];
static double inv_diag[NDOF];
static double rhs_b[NDOF], sol_x[NDOF], res_r[NDOF], z_vec[NDOF], p_vec[NDOF], ap_vec[NDOF];

static void assemble_fem_csr(void) {
    /* 9-point Q1 bilinear finite element stencil with spatially varying diffusion */
    const double ke[3][3] = {
        { -1.0 / 3.0, -1.0 / 3.0, -1.0 / 3.0 },
        { -1.0 / 3.0,  8.0 / 3.0, -1.0 / 3.0 },
        { -1.0 / 3.0, -1.0 / 3.0, -1.0 / 3.0 }
    };
    int nnz = 0;
    for (int j = 0; j < M; ++j) {
        for (int i = 0; i < M; ++i) {
            int row = j * M + i;
            row_ptr[row] = nnz;
            double x = (double)i / (double)(M - 1);
            double y = (double)j / (double)(M - 1);
            double kappa = 1.0 + 2.5 * exp(-12.0 * ((x - 0.35) * (x - 0.35) + (y - 0.65) * (y - 0.65)))
                               + 1.8 * exp(-18.0 * ((x - 0.7) * (x - 0.7) + (y - 0.3) * (y - 0.3)));
            if (i == 0 || i == M - 1 || j == 0 || j == M - 1) {
                col_idx[nnz] = row;
                mat_val[nnz] = 1.0;
                inv_diag[row] = 1.0;
                rhs_b[row] = 0.0;
                nnz++;
            } else {
                double dval = 1.0;
                for (int dj = -1; dj <= 1; ++dj) {
                    for (int di = -1; di <= 1; ++di) {
                        int col = (j + dj) * M + (i + di);
                        double v = kappa * ke[dj + 1][di + 1];
                        if (di == 0 && dj == 0) {
                            v += 0.15; /* absorption/mass term */
                            dval = v;
                        }
                        col_idx[nnz] = col;
                        mat_val[nnz] = v;
                        nnz++;
                    }
                }
                inv_diag[row] = 1.0 / dval;
                rhs_b[row] = sin(3.141592653589793 * x) * sin(3.141592653589793 * y)
                           + 0.4 * cos(6.283185307179586 * x * y);
            }
        }
    }
    row_ptr[NDOF] = nnz;
}

static void spmv_csr(const double *x, double *y) {
    for (int r = 0; r < NDOF; ++r) {
        int start = row_ptr[r];
        int end = row_ptr[r + 1];
        double s = 0.0;
        for (int k = start; k < end; ++k) {
            s += mat_val[k] * x[col_idx[k]];
        }
        y[r] = s;
    }
}

static uint64_t bench_kernel(void) {
    assemble_fem_csr();

    for (int i = 0; i < NDOF; ++i) {
        sol_x[i] = 0.0;
        res_r[i] = rhs_b[i];
        z_vec[i] = inv_diag[i] * res_r[i];
        p_vec[i] = z_vec[i];
    }

    double rz_old = 0.0;
    for (int i = 0; i < NDOF; ++i) rz_old += res_r[i] * z_vec[i];

    for (int iter = 0; iter < 65; ++iter) {
        spmv_csr(p_vec, ap_vec);
        double pap = 0.0;
        for (int i = 0; i < NDOF; ++i) pap += p_vec[i] * ap_vec[i];
        double alpha = rz_old / pap;
        double rz_new = 0.0;
        for (int i = 0; i < NDOF; ++i) {
            sol_x[i] += alpha * p_vec[i];
            res_r[i] -= alpha * ap_vec[i];
            z_vec[i] = inv_diag[i] * res_r[i];
            rz_new += res_r[i] * z_vec[i];
        }
        double beta = rz_new / rz_old;
        for (int i = 0; i < NDOF; ++i) {
            p_vec[i] = z_vec[i] + beta * p_vec[i];
        }
        rz_old = rz_new;
    }

    double norm = 0.0;
    for (int i = 0; i < NDOF; ++i) {
        norm += sol_x[i] * (1.0 + (double)(i % 13) * 0.05);
    }
    int64_t q = (int64_t)(norm * 1e4);
    return (uint64_t)q;
}
