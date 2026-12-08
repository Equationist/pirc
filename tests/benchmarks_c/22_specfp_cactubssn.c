/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECfp-2017 inspired: 507/607.cactuBSSN (Numerical Relativity / Einstein BSSN).
 * 3D 4th-order finite-difference evolution of conformal metric, lapse, shift,
 * and extrinsic curvature tensors with RK2 integration (high FP register pressure).
 */
#include <math.h>
#include "bench_c_harness.h"

enum { G = 24, G2 = G * G, G3 = G * G * G };

static double phi[G3], alp[G3], trK[G3];
static double gxx[G3], gxy[G3], gyy[G3], gzz[G3];
static double Axx[G3], Axy[G3], Ayy[G3], Azz[G3];
static double phi_n[G3], alp_n[G3], trK_n[G3];
static double gxx_n[G3], gxy_n[G3], gyy_n[G3], gzz_n[G3];
static double Axx_n[G3], Axy_n[G3], Ayy_n[G3], Azz_n[G3];

static inline double d1x(const double *f, int c, double inv12h) {
    return (f[c - 2] - 8.0 * f[c - 1] + 8.0 * f[c + 1] - f[c + 2]) * inv12h;
}
static inline double d1y(const double *f, int c, double inv12h) {
    return (f[c - 2 * G] - 8.0 * f[c - G] + 8.0 * f[c + G] - f[c + 2 * G]) * inv12h;
}
static inline double d1z(const double *f, int c, double inv12h) {
    return (f[c - 2 * G2] - 8.0 * f[c - G2] + 8.0 * f[c + G2] - f[c + 2 * G2]) * inv12h;
}
static inline double d2_lap(const double *f, int c, double inv12h2) {
    double lx = -f[c - 2] + 16.0 * f[c - 1] - 30.0 * f[c] + 16.0 * f[c + 1] - f[c + 2];
    double ly = -f[c - 2 * G] + 16.0 * f[c - G] - 30.0 * f[c] + 16.0 * f[c + G] - f[c + 2 * G];
    double lz = -f[c - 2 * G2] + 16.0 * f[c - G2] - 30.0 * f[c] + 16.0 * f[c + G2] - f[c + 2 * G2];
    return (lx + ly + lz) * inv12h2;
}

static void bssn_rhs_step(double dt) {
    const double h = 0.25;
    const double inv12h = 1.0 / (12.0 * h);
    const double inv12h2 = 1.0 / (12.0 * h * h);

    for (int z = 2; z < G - 2; ++z) {
        for (int y = 2; y < G - 2; ++y) {
            int row = (z * G + y) * G;
            for (int x = 2; x < G - 2; ++x) {
                int c = row + x;
                double a = alp[c];
                double k = trK[c];
                double p = phi[c];

                double dpx = d1x(phi, c, inv12h);
                double dpy = d1y(phi, c, inv12h);
                double dpz = d1z(phi, c, inv12h);
                double dax = d1x(alp, c, inv12h);
                double day = d1y(alp, c, inv12h);
                double daz = d1z(alp, c, inv12h);

                double lap_a = d2_lap(alp, c, inv12h2);
                double lap_p = d2_lap(phi, c, inv12h2);
                double lap_gxx = d2_lap(gxx, c, inv12h2);
                double lap_gxy = d2_lap(gxy, c, inv12h2);
                double lap_gyy = d2_lap(gyy, c, inv12h2);
                double lap_gzz = d2_lap(gzz, c, inv12h2);

                double em4p = 1.0 / (1.0 + 4.0 * p * p);
                double Rxx = -0.5 * lap_gxx + 2.0 * (dpx * dpx - lap_p * gxx[c]);
                double Rxy = -0.5 * lap_gxy + 2.0 * (dpx * dpy - lap_p * gxy[c]);
                double Ryy = -0.5 * lap_gyy + 2.0 * (dpy * dpy - lap_p * gyy[c]);
                double Rzz = -0.5 * lap_gzz + 2.0 * (dpz * dpz - lap_p * gzz[c]);

                double trR = (Rxx + Ryy + Rzz) * (1.0 / 3.0);
                double A2 = Axx[c] * Axx[c] + 2.0 * Axy[c] * Axy[c]
                          + Ayy[c] * Ayy[c] + Azz[c] * Azz[c];
                double grad_a_p = dax * dpx + day * dpy + daz * dpz;

                double r_phi = -(1.0 / 6.0) * a * k + 0.02 * lap_p;
                double r_alp = -2.0 * a * k + 0.01 * lap_a;
                double r_trK = -em4p * (lap_a + 2.0 * grad_a_p) + a * (A2 + (1.0 / 3.0) * k * k);

                double r_gxx = -2.0 * a * Axx[c];
                double r_gxy = -2.0 * a * Axy[c];
                double r_gyy = -2.0 * a * Ayy[c];
                double r_gzz = -2.0 * a * Azz[c];

                double r_Axx = em4p * (a * (Rxx - trR)) + a * (k * Axx[c] - 2.0 * Axx[c] * Axx[c]);
                double r_Axy = em4p * (a * Rxy)         + a * (k * Axy[c] - 2.0 * Axy[c] * (Axx[c] + Ayy[c]));
                double r_Ayy = em4p * (a * (Ryy - trR)) + a * (k * Ayy[c] - 2.0 * Ayy[c] * Ayy[c]);
                double r_Azz = em4p * (a * (Rzz - trR)) + a * (k * Azz[c] - 2.0 * Azz[c] * Azz[c]);

                phi_n[c] = p + dt * r_phi;
                alp_n[c] = a + dt * r_alp;
                trK_n[c] = k + dt * r_trK;
                gxx_n[c] = gxx[c] + dt * r_gxx;
                gxy_n[c] = gxy[c] + dt * r_gxy;
                gyy_n[c] = gyy[c] + dt * r_gyy;
                gzz_n[c] = gzz[c] + dt * r_gzz;
                Axx_n[c] = Axx[c] + dt * r_Axx;
                Axy_n[c] = Axy[c] + dt * r_Axy;
                Ayy_n[c] = Ayy[c] + dt * r_Ayy;
                Azz_n[c] = Azz[c] + dt * r_Azz;
            }
        }
    }

    for (int z = 2; z < G - 2; ++z) {
        for (int y = 2; y < G - 2; ++y) {
            int row = (z * G + y) * G;
            for (int x = 2; x < G - 2; ++x) {
                int c = row + x;
                phi[c] = phi_n[c]; alp[c] = alp_n[c]; trK[c] = trK_n[c];
                gxx[c] = gxx_n[c]; gxy[c] = gxy_n[c]; gyy[c] = gyy_n[c]; gzz[c] = gzz_n[c];
                Axx[c] = Axx_n[c]; Axy[c] = Axy_n[c]; Ayy[c] = Ayy_n[c]; Azz[c] = Azz_n[c];
            }
        }
    }
}

static uint64_t bench_kernel(void) {
    for (int z = 0; z < G; ++z) {
        for (int y = 0; y < G; ++y) {
            for (int x = 0; x < G; ++x) {
                int c = (z * G + y) * G + x;
                double dx = (double)(x - G / 2) * 0.25;
                double dy = (double)(y - G / 2) * 0.25;
                double dz = (double)(z - G / 2) * 0.25;
                double r2 = dx * dx + dy * dy + dz * dz;
                double w = 0.08 / (1.0 + r2);
                phi[c] = 0.1 * w;
                alp[c] = 1.0 - 0.15 * w;
                trK[c] = 0.02 * w * (dx - dy);
                gxx[c] = 1.0 + 0.05 * w;
                gxy[c] = 0.01 * w * dx * dy;
                gyy[c] = 1.0 + 0.04 * w;
                gzz[c] = 1.0 - 0.03 * w;
                Axx[c] = 0.02 * w * dx;
                Axy[c] = 0.01 * w * dy;
                Ayy[c] = -0.01 * w * dx;
                Azz[c] = -0.01 * w * dz;
            }
        }
    }

    for (int step = 0; step < 32; ++step) {
        bssn_rhs_step(0.005);
    }

    double acc = 0.0;
    for (int z = 2; z < G - 2; ++z) {
        for (int y = 2; y < G - 2; ++y) {
            int row = (z * G + y) * G;
            for (int x = 2; x < G - 2; ++x) {
                int c = row + x;
                acc += alp[c] + 2.0 * phi[c] + 3.0 * trK[c]
                     + gxx[c] + gxy[c] + gyy[c] + gzz[c]
                     + Axx[c] + Axy[c] + Ayy[c] + Azz[c];
            }
        }
    }
    int64_t q = (int64_t)(acc * 1e4);
    return (uint64_t)q;
}
