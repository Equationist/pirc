/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECfp-2017 inspired: 549/649.fotonik3d (Electromagnetics / Maxwell FDTD).
 * 3D Yee-lattice Finite-Difference Time-Domain solver for Maxwell's curl
 * equations (Ex, Ey, Ez, Hx, Hy, Hz) with dielectric photonic crystal slab
 * and absorbing loss layer.
 */
#include <math.h>
#include "bench_c_harness.h"

enum { FX = 32, FY = 32, FZ = 32, F3 = FX * FY * FZ };

static double Ex[F3], Ey[F3], Ez[F3];
static double Hx[F3], Hy[F3], Hz[F3];
static double ca[F3], cb[F3];

static inline int fidx(int x, int y, int z) {
    return (z * FY + y) * FX + x;
}

static void fdtd_step(int step) {
    const double dh = 0.48;

    /* 1. Update H = H - dh * curl(E) */
    for (int z = 0; z < FZ - 1; ++z) {
        for (int y = 0; y < FY - 1; ++y) {
            int row = (z * FY + y) * FX;
            int row_yp = row + FX;
            int row_zp = row + FX * FY;
            for (int x = 0; x < FX - 1; ++x) {
                int c = row + x;
                Hx[c] -= dh * ((Ez[row_yp + x] - Ez[c]) - (Ey[row_zp + x] - Ey[c]));
                Hy[c] -= dh * ((Ex[row_zp + x] - Ex[c]) - (Ez[c + 1] - Ez[c]));
                Hz[c] -= dh * ((Ey[c + 1] - Ey[c]) - (Ex[row_yp + x] - Ex[c]));
            }
        }
    }

    /* 2. Update E = ca * E + cb * curl(H) */
    for (int z = 1; z < FZ - 1; ++z) {
        for (int y = 1; y < FY - 1; ++y) {
            int row = (z * FY + y) * FX;
            int row_ym = row - FX;
            int row_zm = row - FX * FY;
            for (int x = 1; x < FX - 1; ++x) {
                int c = row + x;
                double a = ca[c], b = cb[c];
                Ex[c] = a * Ex[c] + b * ((Hz[c] - Hz[row_ym + x]) - (Hy[c] - Hy[row_zm + x]));
                Ey[c] = a * Ey[c] + b * ((Hx[c] - Hx[row_zm + x]) - (Hz[c] - Hz[c - 1]));
                Ez[c] = a * Ez[c] + b * ((Hy[c] - Hy[c - 1])      - (Hx[c] - Hx[row_ym + x]));
            }
        }
    }

    /* 3. Soft Gaussian-modulated sinusoidal dipole source at center */
    double t = (double)step;
    double env = exp(-0.02 * (t - 10.0) * (t - 10.0));
    double src = env * sin(0.65 * t);
    Ez[fidx(FX / 2, FY / 2, FZ / 2)] += src;
}

static uint64_t bench_kernel(void) {
    for (int z = 0; z < FZ; ++z) {
        for (int y = 0; y < FY; ++y) {
            for (int x = 0; x < FX; ++x) {
                int c = fidx(x, y, z);
                Ex[c] = 0.0; Ey[c] = 0.0; Ez[c] = 0.0;
                Hx[c] = 0.0; Hy[c] = 0.0; Hz[c] = 0.0;
                /* Photonic crystal dielectric slab + absorbing border */
                int border = (x < 3 || x >= FX - 3 || y < 3 || y >= FY - 3 || z < 3 || z >= FZ - 3);
                double sigma = border ? 0.08 : 0.0;
                double eps_r = ((z >= 12 && z <= 20) && (((x / 4 + y / 4) & 1) == 0)) ? 2.25 : 1.0;
                ca[c] = (1.0 - sigma) / (1.0 + sigma);
                cb[c] = (0.48 / eps_r) / (1.0 + sigma);
            }
        }
    }

    for (int step = 0; step < 32; ++step) {
        fdtd_step(step);
    }

    double energy = 0.0;
    for (int i = 0; i < F3; ++i) {
        energy += Ex[i] * Ex[i] + Ey[i] * Ey[i] + Ez[i] * Ez[i]
                + Hx[i] * Hx[i] + Hy[i] * Hy[i] + Hz[i] * Hz[i];
    }
    int64_t q = (int64_t)(energy * 1e6);
    return (uint64_t)q;
}
