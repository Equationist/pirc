/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECfp-2017 inspired: 521/621.wrf & 527/627.cam4 (Weather & Climate Modeling).
 * 3D baroclinic atmospheric dynamics (Runge-Kutta horizontal advection + vertical
 * pressure-gradient/Coriolis) coupled with column radiative transfer (exp/sin/cos).
 */
#include <math.h>
#include "bench_c_harness.h"

enum { WX = 32, WY = 32, WZ = 16, W3 = WX * WY * WZ };

static double theta[W3], theta_n[W3], qv[W3], qv_n[W3];
static double uvel[W3], vvel[W3], wvel[W3], pres[W3];
static double coriolis[WY], insol[WX * WY];

static inline int widx(int x, int y, int z) {
    return (z * WY + y) * WX + x;
}

static void atmos_step(double dt) {
    const double dx_inv = 1.0 / 12000.0;
    const double dz_inv = 1.0 / 800.0;

    /* 1. Horizontal + vertical advection and microphysics condensation */
    for (int z = 1; z < WZ - 1; ++z) {
        for (int y = 0; y < WY; ++y) {
            int ym = (y > 0) ? y - 1 : 0;
            int yp = (y + 1 < WY) ? y + 1 : WY - 1;
            double fcor = coriolis[y];
            for (int x = 0; x < WX; ++x) {
                int xm = (x > 0) ? x - 1 : WX - 1;
                int xp = (x + 1 < WX) ? x + 1 : 0;
                int c = widx(x, y, z);
                double u = uvel[c], v = vvel[c], w = wvel[c];
                double dtx = (theta[widx(xp, y, z)] - theta[widx(xm, y, z)]) * (0.5 * dx_inv);
                double dty = (theta[widx(x, yp, z)] - theta[widx(x, ym, z)]) * (0.5 * dx_inv);
                double dtz = (theta[widx(x, y, z + 1)] - theta[widx(x, y, z - 1)]) * (0.5 * dz_inv);

                double dqx = (qv[widx(xp, y, z)] - qv[widx(xm, y, z)]) * (0.5 * dx_inv);
                double dqy = (qv[widx(x, yp, z)] - qv[widx(x, ym, z)]) * (0.5 * dx_inv);
                double dqz = (qv[widx(x, y, z + 1)] - qv[widx(x, y, z - 1)]) * (0.5 * dz_inv);

                double lap_t = (theta[widx(xp, y, z)] + theta[widx(xm, y, z)]
                              + theta[widx(x, yp, z)] + theta[widx(x, ym, z)]
                              - 4.0 * theta[c]) * 1e-4;

                double t_new = theta[c] + dt * (-(u * dtx + v * dty + w * dtz) + lap_t);
                double q_new = qv[c]    + dt * (-(u * dqx + v * dqy + w * dqz));

                /* Clausius-Clapeyron saturation vapor pressure & latent heat release */
                double temp_k = t_new * pres[c];
                double esat = 6.112 * exp(17.67 * (temp_k - 273.15) / (temp_k - 29.65));
                double qsat = 0.622 * esat / (1000.0 * pres[c] + 1.0);
                if (q_new > qsat) {
                    double cond = 0.25 * (q_new - qsat);
                    q_new -= cond;
                    t_new += 2450.0 * cond;
                }
                if (q_new < 1e-6) q_new = 1e-6;
                theta_n[c] = t_new;
                qv_n[c] = q_new;

                /* Coriolis + pressure gradient momentum update */
                double dpx = (theta[widx(xp, y, z)] - theta[widx(xm, y, z)]) * 0.002;
                double dpy = (theta[widx(x, yp, z)] - theta[widx(x, ym, z)]) * 0.002;
                uvel[c] = u + dt * (fcor * v - dpx);
                vvel[c] = v + dt * (-fcor * u - dpy);
            }
        }
    }

    /* 2. Vertical two-stream shortwave + longwave radiative transfer column sweep */
    for (int y = 0; y < WY; ++y) {
        for (int x = 0; x < WX; ++x) {
            double sw_down = insol[y * WX + x];
            double lw_up = 320.0;
            for (int z = WZ - 2; z >= 1; --z) {
                int c = widx(x, y, z);
                double tau = 0.015 + 14.0 * qv_n[c];
                double trans = exp(-tau);
                double abs_sw = sw_down * (1.0 - trans);
                sw_down *= trans;
                double tk = theta_n[c] * pres[c];
                double t2 = tk * tk;
                double emit_lw = 5.67e-8 * t2 * t2 * (1.0 - trans);
                double net_rad = abs_sw + 0.15 * lw_up * (1.0 - trans) - emit_lw;
                lw_up = lw_up * trans + emit_lw;
                theta[c] = theta_n[c] + dt * 2.0e-5 * net_rad;
                qv[c] = qv_n[c];
            }
        }
    }
}

static uint64_t bench_kernel(void) {
    for (int y = 0; y < WY; ++y) {
        double lat = ((double)y / (double)(WY - 1) - 0.5) * 3.141592653589793;
        coriolis[y] = 1.458e-4 * sin(lat);
        for (int x = 0; x < WX; ++x) {
            double lon = (double)x / (double)WX * 6.283185307179586;
            double mu = cos(lat) * (0.5 + 0.5 * cos(lon));
            insol[y * WX + x] = (mu > 0.0) ? 950.0 * mu : 0.0;
        }
    }
    for (int z = 0; z < WZ; ++z) {
        double p_exner = pow(1.0 - 0.055 * (double)z, 0.2857);
        for (int y = 0; y < WY; ++y) {
            double lat = ((double)y / (double)(WY - 1) - 0.5) * 3.141592653589793;
            for (int x = 0; x < WX; ++x) {
                int c = widx(x, y, z);
                pres[c] = p_exner;
                theta[c] = 285.0 + 20.0 * cos(lat) + 2.5 * (double)z
                         + 1.5 * sin((double)x * 0.4 + (double)y * 0.2);
                theta_n[c] = theta[c];
                qv[c] = 0.014 * exp(-0.22 * (double)z) * (0.5 + 0.5 * cos(lat));
                qv_n[c] = qv[c];
                uvel[c] = 12.0 * sin((double)z * 0.22) * cos(lat);
                vvel[c] = 3.5 * cos((double)x * 0.35);
                wvel[c] = 0.04 * sin((double)x * 0.4) * sin((double)y * 0.4);
            }
        }
    }

    for (int step = 0; step < 18; ++step) {
        atmos_step(60.0);
    }

    double sum = 0.0;
    for (int i = 0; i < W3; ++i) {
        sum += theta[i] * 0.01 + qv[i] * 1000.0 + uvel[i] * 0.1;
    }
    int64_t q = (int64_t)(sum * 1e2);
    return (uint64_t)q;
}
