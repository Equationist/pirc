/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECfp-2017 inspired: 508.namd (Biomolecular Dynamics).
 * 3D velocity-Verlet molecular dynamics with 3D spatial cell lists,
 * cutoff-shifted Lennard-Jones 12-6 + Coulombic nonbonded pair forces.
 */
#include <math.h>
#include "bench_c_harness.h"

enum { NATOMS = 1728, NC = 6, NCELLS = NC * NC * NC };

static double px[NATOMS], py[NATOMS], pz[NATOMS];
static double vx[NATOMS], vy[NATOMS], vz[NATOMS];
static double fx[NATOMS], fy[NATOMS], fz[NATOMS];
static double qchg[NATOMS];
static int cell_head[NCELLS], cell_next[NATOMS];

static void build_cells(double box) {
    for (int c = 0; c < NCELLS; ++c) cell_head[c] = -1;
    double scale = (double)NC / box;
    for (int i = 0; i < NATOMS; ++i) {
        int cx = (int)(px[i] * scale);
        int cy = (int)(py[i] * scale);
        int cz = (int)(pz[i] * scale);
        if (cx < 0) cx = 0; else if (cx >= NC) cx = NC - 1;
        if (cy < 0) cy = 0; else if (cy >= NC) cy = NC - 1;
        if (cz < 0) cz = 0; else if (cz >= NC) cz = NC - 1;
        int cid = (cz * NC + cy) * NC + cx;
        cell_next[i] = cell_head[cid];
        cell_head[cid] = i;
    }
}

static double compute_forces(double box) {
    const double half_box = 0.5 * box;
    const double rcut = 3.2;
    const double rcut2 = rcut * rcut;
    const double inv_rcut = 1.0 / rcut;
    double energy = 0.0;

    for (int i = 0; i < NATOMS; ++i) {
        fx[i] = 0.0; fy[i] = 0.0; fz[i] = 0.0;
    }

    for (int cz = 0; cz < NC; ++cz) {
        for (int cy = 0; cy < NC; ++cy) {
            for (int cx = 0; cx < NC; ++cx) {
                int c1 = (cz * NC + cy) * NC + cx;
                for (int dz = -1; dz <= 1; ++dz) {
                    int nz = (cz + dz + NC) % NC;
                    for (int dy = -1; dy <= 1; ++dy) {
                        int ny = (cy + dy + NC) % NC;
                        for (int dx = -1; dx <= 1; ++dx) {
                            int nx = (cx + dx + NC) % NC;
                            int c2 = (nz * NC + ny) * NC + nx;
                            if (c2 < c1) continue;
                            for (int i = cell_head[c1]; i >= 0; i = cell_next[i]) {
                                double xi = px[i], yi = py[i], zi = pz[i], qi = qchg[i];
                                double fxi = 0.0, fyi = 0.0, fzi = 0.0;
                                int jstart = (c1 == c2) ? cell_next[i] : cell_head[c2];
                                for (int j = jstart; j >= 0; j = cell_next[j]) {
                                    double rx = xi - px[j];
                                    double ry = yi - py[j];
                                    double rz = zi - pz[j];
                                    if (rx >  half_box) rx -= box;
                                    if (rx < -half_box) rx += box;
                                    if (ry >  half_box) ry -= box;
                                    if (ry < -half_box) ry += box;
                                    if (rz >  half_box) rz -= box;
                                    if (rz < -half_box) rz += box;
                                    double r2 = rx * rx + ry * ry + rz * rz;
                                    if (r2 < rcut2 && r2 > 0.16) {
                                        double inv_r2 = 1.0 / r2;
                                        double sr2 = 1.0 * inv_r2;
                                        double sr6 = sr2 * sr2 * sr2;
                                        double inv_r = sqrt(inv_r2);
                                        double qq = qi * qchg[j];
                                        double f_lj = 24.0 * sr6 * (2.0 * sr6 - 1.0) * inv_r2;
                                        double f_el = qq * inv_r * inv_r2;
                                        double fmag = f_lj + f_el;
                                        double dfx = fmag * rx;
                                        double dfy = fmag * ry;
                                        double dfz = fmag * rz;
                                        fxi += dfx; fyi += dfy; fzi += dfz;
                                        fx[j] -= dfx; fy[j] -= dfy; fz[j] -= dfz;
                                        energy += 4.0 * sr6 * (sr6 - 1.0) + qq * (inv_r - inv_rcut);
                                    }
                                }
                                fx[i] += fxi; fy[i] += fyi; fz[i] += fzi;
                            }
                        }
                    }
                }
            }
        }
    }
    return energy;
}

static uint64_t bench_kernel(void) {
    const double box = 21.6;
    const double spacing = box / 12.0;
    int idx = 0;
    uint32_t rng = 0x13579BDFu;
    for (int z = 0; z < 12; ++z) {
        for (int y = 0; y < 12; ++y) {
            for (int x = 0; x < 12; ++x) {
                rng = rng * 1664525u + 1013904223u;
                double jx = ((double)(rng & 0xFFu) / 255.0 - 0.5) * 0.25;
                rng = rng * 1664525u + 1013904223u;
                double jy = ((double)(rng & 0xFFu) / 255.0 - 0.5) * 0.25;
                rng = rng * 1664525u + 1013904223u;
                double jz = ((double)(rng & 0xFFu) / 255.0 - 0.5) * 0.25;
                px[idx] = ((double)x + 0.5) * spacing + jx;
                py[idx] = ((double)y + 0.5) * spacing + jy;
                pz[idx] = ((double)z + 0.5) * spacing + jz;
                vx[idx] = 0.05 * jx;
                vy[idx] = 0.05 * jy;
                vz[idx] = 0.05 * jz;
                qchg[idx] = ((x + y + z) & 1) ? 0.35 : -0.35;
                idx++;
            }
        }
    }

    double dt = 0.004;
    double total_e = 0.0;
    build_cells(box);
    total_e += compute_forces(box);

    for (int step = 0; step < 5; ++step) {
        for (int i = 0; i < NATOMS; ++i) {
            vx[i] += 0.5 * dt * fx[i];
            vy[i] += 0.5 * dt * fy[i];
            vz[i] += 0.5 * dt * fz[i];
            px[i] += dt * vx[i];
            py[i] += dt * vy[i];
            pz[i] += dt * vz[i];
            if (px[i] < 0.0) px[i] += box; else if (px[i] >= box) px[i] -= box;
            if (py[i] < 0.0) py[i] += box; else if (py[i] >= box) py[i] -= box;
            if (pz[i] < 0.0) pz[i] += box; else if (pz[i] >= box) pz[i] -= box;
        }
        build_cells(box);
        total_e += compute_forces(box);
        for (int i = 0; i < NATOMS; ++i) {
            vx[i] += 0.5 * dt * fx[i];
            vy[i] += 0.5 * dt * fy[i];
            vz[i] += 0.5 * dt * fz[i];
        }
    }

    int64_t q = (int64_t)(total_e * 1e3);
    return (uint64_t)q;
}
