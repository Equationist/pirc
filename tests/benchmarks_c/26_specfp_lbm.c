/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECfp-2017 inspired: 519/619.lbm (Lattice Boltzmann Method 3D CFD).
 * D3Q19 BGK collide-and-stream fluid simulation on a 3D lattice with
 * obstacle bounce-back and lid-driven cavity velocity boundary condition.
 */
#include <math.h>
#include "bench_c_harness.h"

enum { LX = 24, LY = 24, LZ = 24, Q = 19, NGRID = LX * LY * LZ };

static double grid_a[NGRID * Q];
static double grid_b[NGRID * Q];
static uint8_t flags[NGRID];

static const int ex[Q] = { 0,  1,-1, 0, 0, 0, 0,  1,-1, 1,-1, 1,-1, 1,-1, 0, 0, 0, 0 };
static const int ey[Q] = { 0,  0, 0, 1,-1, 0, 0,  1, 1,-1,-1, 0, 0, 0, 0, 1,-1, 1,-1 };
static const int ez[Q] = { 0,  0, 0, 0, 0, 1,-1,  0, 0, 0, 0, 1, 1,-1,-1, 1, 1,-1,-1 };
static const int opp[Q] = { 0, 2, 1, 4, 3, 6, 5, 10, 9, 8, 7, 14, 13, 12, 11, 18, 17, 16, 15 };
static const double wt[Q] = {
    1.0/3.0,
    1.0/18.0, 1.0/18.0, 1.0/18.0, 1.0/18.0, 1.0/18.0, 1.0/18.0,
    1.0/36.0, 1.0/36.0, 1.0/36.0, 1.0/36.0, 1.0/36.0, 1.0/36.0,
    1.0/36.0, 1.0/36.0, 1.0/36.0, 1.0/36.0, 1.0/36.0, 1.0/36.0
};

static void lbm_step(const double *src, double *dst) {
    const double omega = 1.65;
    for (int z = 0; z < LZ; ++z) {
        for (int y = 0; y < LY; ++y) {
            for (int x = 0; x < LX; ++x) {
                int cell = (z * LY + y) * LX + x;
                const double *f = src + cell * Q;
                if (flags[cell]) {
                    /* Bounce-back obstacle */
                    for (int k = 0; k < Q; ++k) {
                        int nx = x + ex[k], ny = y + ey[k], nz = z + ez[k];
                        if (nx >= 0 && nx < LX && ny >= 0 && ny < LY && nz >= 0 && nz < LZ) {
                            int ncell = (nz * LY + ny) * LX + nx;
                            dst[ncell * Q + k] = f[opp[k]];
                        }
                    }
                    continue;
                }
                double rho = 0.0, ux = 0.0, uy = 0.0, uz = 0.0;
                for (int k = 0; k < Q; ++k) {
                    double fk = f[k];
                    rho += fk;
                    ux += fk * (double)ex[k];
                    uy += fk * (double)ey[k];
                    uz += fk * (double)ez[k];
                }
                double inv_rho = 1.0 / rho;
                ux *= inv_rho;
                uy *= inv_rho;
                uz *= inv_rho;
                if (z == LZ - 2) {
                    ux = 0.06;
                    uy = 0.0;
                    uz = 0.0;
                }
                double u2 = 1.5 * (ux * ux + uy * uy + uz * uz);
                for (int k = 0; k < Q; ++k) {
                    double eu = (double)ex[k] * ux + (double)ey[k] * uy + (double)ez[k] * uz;
                    double feq = wt[k] * rho * (1.0 + 3.0 * eu + 4.5 * eu * eu - u2);
                    double fout = f[k] + omega * (feq - f[k]);
                    int nx = x + ex[k], ny = y + ey[k], nz = z + ez[k];
                    if (nx < 0) nx += LX; else if (nx >= LX) nx -= LX;
                    if (ny < 0) ny += LY; else if (ny >= LY) ny -= LY;
                    if (nz < 0) nz += LZ; else if (nz >= LZ) nz -= LZ;
                    int ncell = (nz * LY + ny) * LX + nx;
                    dst[ncell * Q + k] = fout;
                }
            }
        }
    }
}

static uint64_t bench_kernel(void) {
    for (int z = 0; z < LZ; ++z) {
        for (int y = 0; y < LY; ++y) {
            for (int x = 0; x < LX; ++x) {
                int cell = (z * LY + y) * LX + x;
                int dx = x - LX / 2, dy = y - LY / 2, dz = z - LZ / 2;
                int wall = (z == 0 || z == LZ - 1 || (dx * dx + dy * dy + dz * dz <= 16));
                flags[cell] = (uint8_t)wall;
                for (int k = 0; k < Q; ++k) {
                    grid_a[cell * Q + k] = wt[k];
                    grid_b[cell * Q + k] = wt[k];
                }
            }
        }
    }

    for (int t = 0; t < 6; ++t) {
        lbm_step(grid_a, grid_b);
        lbm_step(grid_b, grid_a);
    }

    double sum = 0.0;
    for (int c = 0; c < NGRID; ++c) {
        if (flags[c]) continue;
        const double *f = grid_a + c * Q;
        double ux = 0.0, uy = 0.0, uz = 0.0;
        for (int k = 0; k < Q; ++k) {
            ux += f[k] * (double)ex[k];
            uy += f[k] * (double)ey[k];
            uz += f[k] * (double)ez[k];
        }
        sum += sqrt(ux * ux + uy * uy + uz * uz + 1e-12);
    }
    int64_t q = (int64_t)(sum * 1e4);
    return (uint64_t)q;
}
