/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECfp-2017 inspired: 544/644.nab (Nucleic Acid Builder / Molecular Mechanics).
 * Generalized Born (GB) implicit-solvent pairwise Born radii + solvation &
 * nonbonded molecular mechanics energy and force gradient calculation.
 */
#include <math.h>
#include "bench_c_harness.h"

enum { NMOL = 512 };

static double mx[NMOL], my[NMOL], mz[NMOL];
static double mq[NMOL], mrad[NMOL], reff[NMOL];
static double mfx[NMOL], mfy[NMOL], mfz[NMOL];

static double gb_energy_and_forces(void) {
    const double eps_in = 1.0, eps_out = 78.5;
    const double gb_pref = -0.5 * (1.0 / eps_in - 1.0 / eps_out) * 332.0637;

    /* Phase 1: Effective Born radii via HCT pairwise screening integral */
    for (int i = 0; i < NMOL; ++i) {
        double xi = mx[i], yi = my[i], zi = mz[i];
        double ri = mrad[i];
        double sum_i = 0.0;
        for (int j = 0; j < NMOL; ++j) {
            if (i == j) continue;
            double dx = xi - mx[j];
            double dy = yi - my[j];
            double dz = zi - mz[j];
            double r2 = dx * dx + dy * dy + dz * dz;
            double r = sqrt(r2);
            double sj = 0.85 * mrad[j];
            if (r + sj > ri) {
                double l_ij = (ri > fabs(r - sj)) ? ri : fabs(r - sj);
                double u_ij = r + sj;
                double inv_l = 1.0 / l_ij;
                double inv_u = 1.0 / u_ij;
                double inv_r = 1.0 / r;
                double term = 0.5 * (inv_l - inv_u
                            + 0.25 * (r - sj * sj * inv_r) * (inv_u * inv_u - inv_l * inv_l)
                            + 0.5 * inv_r * log(l_ij * inv_u));
                sum_i += term;
            }
        }
        double inv_reff = (1.0 / ri) - sum_i;
        if (inv_reff < 0.02) inv_reff = 0.02;
        reff[i] = 1.0 / inv_reff;
    }

    /* Phase 2: Pairwise Generalized Born solvation + van der Waals energy & forces */
    for (int i = 0; i < NMOL; ++i) { mfx[i] = 0.0; mfy[i] = 0.0; mfz[i] = 0.0; }
    double etot = 0.0;

    for (int i = 0; i < NMOL; ++i) {
        double xi = mx[i], yi = my[i], zi = mz[i];
        double qi = mq[i], bi = reff[i];
        etot += gb_pref * qi * qi / bi;
        double fxi = 0.0, fyi = 0.0, fzi = 0.0;
        for (int j = i + 1; j < NMOL; ++j) {
            double dx = xi - mx[j];
            double dy = yi - my[j];
            double dz = zi - mz[j];
            double r2 = dx * dx + dy * dy + dz * dz;
            double bibj = bi * reff[j];
            double efac = exp(-0.25 * r2 / bibj);
            double fg2 = r2 + bibj * efac;
            double inv_fg = 1.0 / sqrt(fg2);
            double qiqj = qi * mq[j];
            etot += 2.0 * gb_pref * qiqj * inv_fg;

            double df_gb = 2.0 * gb_pref * qiqj * inv_fg * inv_fg * inv_fg * (1.0 - 0.25 * efac);
            double inv_r2 = 1.0 / r2;
            double sr6 = 16.0 * inv_r2 * inv_r2 * inv_r2;
            etot += 0.15 * sr6 * (sr6 - 2.0);
            double df_vdw = -1.8 * sr6 * (sr6 - 1.0) * inv_r2;

            double df = df_gb + df_vdw;
            double fx = df * dx, fy = df * dy, fz = df * dz;
            fxi += fx; fyi += fy; fzi += fz;
            mfx[j] -= fx; mfy[j] -= fy; mfz[j] -= fz;
        }
        mfx[i] += fxi; mfy[i] += fyi; mfz[i] += fzi;
    }
    return etot;
}

static uint64_t bench_kernel(void) {
    /* Generate a double-helix-like 3D biopolymer geometry */
    for (int i = 0; i < NMOL; ++i) {
        double t = (double)i * 0.3141592653589793;
        double strand = (i & 1) ? 1.0 : -1.0;
        double rad = 8.5 + 1.8 * (double)(i % 4);
        mx[i] = rad * cos(t + (strand > 0.0 ? 0.0 : 2.2));
        my[i] = rad * sin(t + (strand > 0.0 ? 0.0 : 2.2));
        mz[i] = (double)(i / 2) * 1.65 + 0.35 * (double)(i % 3);
        mq[i] = ((i % 5) - 2) * 0.22;
        mrad[i] = 1.45 + 0.15 * (double)(i % 4);
    }

    double total = 0.0;
    for (int step = 0; step < 3; ++step) {
        total += gb_energy_and_forces();
        for (int i = 0; i < NMOL; ++i) {
            mx[i] += 1e-4 * mfx[i];
            my[i] += 1e-4 * mfy[i];
            mz[i] += 1e-4 * mfz[i];
        }
    }
    int64_t q = (int64_t)(total * 1e2);
    return (uint64_t)q;
}
