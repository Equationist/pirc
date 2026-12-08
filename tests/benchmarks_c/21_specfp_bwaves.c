/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECfp-2017 inspired: 503/603.bwaves (Explosion modeling / 3D blast-wave CFD).
 * 3D 5-component compressible Euler/viscous flux stencil + BiCGSTAB iterative
 * linear solver on a 3D structured grid (double precision, pure C99).
 */
#include <math.h>
#include "bench_c_harness.h"

enum { NX = 24, NY = 24, NZ = 24, NCELL = NX * NY * NZ };

static double u0[NCELL], u1[NCELL], u2[NCELL], u3[NCELL], u4[NCELL];
static double rhs[NCELL], xvec[NCELL], rvec[NCELL], r0hat[NCELL];
static double pvec[NCELL], vvec[NCELL], svec[NCELL], tvec[NCELL];
static double diag_a[NCELL], off_x[NCELL], off_y[NCELL], off_z[NCELL];

static inline int idx3(int x, int y, int z) {
    return (z * NY + y) * NX + x;
}

static void matvec_7pt(const double *in, double *out) {
    for (int z = 0; z < NZ; ++z) {
        int zm = (z > 0) ? z - 1 : 0;
        int zp = (z + 1 < NZ) ? z + 1 : NZ - 1;
        for (int y = 0; y < NY; ++y) {
            int ym = (y > 0) ? y - 1 : 0;
            int yp = (y + 1 < NY) ? y + 1 : NY - 1;
            int row = (z * NY + y) * NX;
            int row_ym = (z * NY + ym) * NX;
            int row_yp = (z * NY + yp) * NX;
            int row_zm = (zm * NY + y) * NX;
            int row_zp = (zp * NY + y) * NX;
            for (int x = 0; x < NX; ++x) {
                int c = row + x;
                int xm = (x > 0) ? c - 1 : c;
                int xp = (x + 1 < NX) ? c + 1 : c;
                out[c] = diag_a[c] * in[c]
                       - off_x[c] * (in[xm] + in[xp])
                       - off_y[c] * (in[row_ym + x] + in[row_yp + x])
                       - off_z[c] * (in[row_zm + x] + in[row_zp + x]);
            }
        }
    }
}

static double dot_arr(const double *a, const double *b, int n) {
    double s = 0.0;
    for (int i = 0; i < n; ++i) s += a[i] * b[i];
    return s;
}

static void euler_flux_step(double dt) {
    const double gamma = 1.4;
    for (int z = 1; z < NZ - 1; ++z) {
        for (int y = 1; y < NY - 1; ++y) {
            for (int x = 1; x < NX - 1; ++x) {
                int c = idx3(x, y, z);
                double rho = u0[c];
                double inv_rho = 1.0 / rho;
                double vx = u1[c] * inv_rho;
                double vy = u2[c] * inv_rho;
                double vz = u3[c] * inv_rho;
                double ke = 0.5 * rho * (vx * vx + vy * vy + vz * vz);
                double p = (gamma - 1.0) * (u4[c] - ke);
                double lap_rho = u0[c - 1] + u0[c + 1] + u0[c - NX] + u0[c + NX]
                               + u0[c - NX * NY] + u0[c + NX * NY] - 6.0 * rho;
                double dpx = 0.5 * (u4[c + 1] - u4[c - 1]);
                double dpy = 0.5 * (u4[c + NX] - u4[c - NX]);
                double dpz = 0.5 * (u4[c + NX * NY] - u4[c - NX * NY]);
                rhs[c] = p + dt * (0.04 * lap_rho - 0.1 * (vx * dpx + vy * dpy + vz * dpz));
                diag_a[c] = 1.0 + 0.18 * (1.0 + 0.05 * rho);
                off_x[c] = 0.025 + 0.002 * fabs(vx);
                off_y[c] = 0.025 + 0.002 * fabs(vy);
                off_z[c] = 0.025 + 0.002 * fabs(vz);
            }
        }
    }
}

static uint64_t bench_kernel(void) {
    for (int z = 0; z < NZ; ++z) {
        for (int y = 0; y < NY; ++y) {
            for (int x = 0; x < NX; ++x) {
                int c = idx3(x, y, z);
                double dx = (double)(x - NX / 2);
                double dy = (double)(y - NY / 2);
                double dz = (double)(z - NZ / 2);
                double r2 = dx * dx + dy * dy + dz * dz;
                double blast = 1.0 + 3.0 / (1.0 + 0.15 * r2);
                u0[c] = 1.0 + 0.25 * blast;
                u1[c] = 0.08 * dx / (1.0 + 0.1 * r2);
                u2[c] = 0.08 * dy / (1.0 + 0.1 * r2);
                u3[c] = 0.08 * dz / (1.0 + 0.1 * r2);
                u4[c] = 2.5 * blast;
                diag_a[c] = 1.2;
                off_x[c] = 0.025;
                off_y[c] = 0.025;
                off_z[c] = 0.025;
                rhs[c] = blast;
                xvec[c] = 0.5 * blast;
            }
        }
    }

    for (int step = 0; step < 3; ++step) {
        euler_flux_step(0.05);
        matvec_7pt(xvec, vvec);
        for (int i = 0; i < NCELL; ++i) {
            rvec[i] = rhs[i] - vvec[i];
            r0hat[i] = rvec[i];
            pvec[i] = 0.0;
            vvec[i] = 0.0;
        }
        double rho_prev = 1.0, alpha = 1.0, omega = 1.0;
        for (int it = 0; it < 12; ++it) {
            double rho = dot_arr(r0hat, rvec, NCELL);
            if (fabs(rho) < 1e-18) break;
            double beta = (rho / rho_prev) * (alpha / omega);
            for (int i = 0; i < NCELL; ++i) {
                pvec[i] = rvec[i] + beta * (pvec[i] - omega * vvec[i]);
            }
            matvec_7pt(pvec, vvec);
            double r0v = dot_arr(r0hat, vvec, NCELL);
            alpha = rho / r0v;
            for (int i = 0; i < NCELL; ++i) {
                svec[i] = rvec[i] - alpha * vvec[i];
            }
            matvec_7pt(svec, tvec);
            double tt = dot_arr(tvec, tvec, NCELL);
            double ts = dot_arr(tvec, svec, NCELL);
            omega = (tt > 1e-30) ? (ts / tt) : 0.0;
            for (int i = 0; i < NCELL; ++i) {
                xvec[i] += alpha * pvec[i] + omega * svec[i];
                rvec[i] = svec[i] - omega * tvec[i];
            }
            rho_prev = rho;
        }
        for (int i = 0; i < NCELL; ++i) {
            u4[i] = 0.85 * u4[i] + 0.15 * xvec[i];
            u0[i] = 0.95 * u0[i] + 0.05 * (1.0 + 0.1 * fabs(xvec[i]));
        }
    }

    double sum = 0.0;
    for (int i = 0; i < NCELL; ++i) {
        sum += xvec[i] * (1.0 + (double)(i & 7) * 0.03125);
    }
    int64_t q = (int64_t)(sum * 1e4);
    return (uint64_t)q;
}
