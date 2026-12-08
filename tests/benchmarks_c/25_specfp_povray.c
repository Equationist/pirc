/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECfp-2017 inspired: 511.povray / 526.blender (3D Ray Tracing).
 * Whitted-style ray tracer over 24 spheres + checkerboard ground plane with
 * shadow rays, Fresnel/Phong shading, and multi-bounce specular reflections.
 */
#include <math.h>
#include "bench_c_harness.h"

typedef struct {
    double x, y, z;
} Vec3;

typedef struct {
    Vec3 c;
    double r;
    Vec3 col;
    double refl;
    double spec;
} Sphere;

static inline Vec3 v3(double x, double y, double z) { Vec3 v = {x, y, z}; return v; }
static inline Vec3 vadd(Vec3 a, Vec3 b) { return v3(a.x + b.x, a.y + b.y, a.z + b.z); }
static inline Vec3 vsub(Vec3 a, Vec3 b) { return v3(a.x - b.x, a.y - b.y, a.z - b.z); }
static inline Vec3 vmul(Vec3 a, double s) { return v3(a.x * s, a.y * s, a.z * s); }
static inline double vdot(Vec3 a, Vec3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
static inline Vec3 vnorm(Vec3 a) {
    double inv = 1.0 / sqrt(vdot(a, a));
    return vmul(a, inv);
}

enum { NSPHERES = 24, IMG_W = 160, IMG_H = 120 };
static Sphere spheres[NSPHERES];

static int intersect_scene(Vec3 ro, Vec3 rd, double *t_out, Vec3 *n_out,
                           Vec3 *col_out, double *refl_out, double *spec_out) {
    double best_t = 1e30;
    int hit = 0;

    /* Ground plane y = -1.2 */
    if (rd.y < -1e-6) {
        double tp = (-1.2 - ro.y) / rd.y;
        if (tp > 1e-4 && tp < best_t) {
            best_t = tp;
            hit = 1;
            Vec3 hp = vadd(ro, vmul(rd, tp));
            double pat = 0.5 + 0.32 * sin(hp.x * 1.3) * sin(hp.z * 1.3);
            *n_out = v3(0.0, 1.0, 0.0);
            *col_out = v3(pat, pat * 0.98, pat * 0.94);
            *refl_out = 0.22;
            *spec_out = 0.25;
        }
    }

    for (int i = 0; i < NSPHERES; ++i) {
        Vec3 oc = vsub(ro, spheres[i].c);
        double b = vdot(oc, rd);
        double c = vdot(oc, oc) - spheres[i].r * spheres[i].r;
        double disc = b * b - c;
        if (disc > 0.0) {
            double s = sqrt(disc);
            double t = -b - s;
            if (t < 1e-4) t = -b + s;
            if (t > 1e-4 && t < best_t) {
                best_t = t;
                hit = 1;
                Vec3 hp = vadd(ro, vmul(rd, t));
                *n_out = vmul(vsub(hp, spheres[i].c), 1.0 / spheres[i].r);
                *col_out = spheres[i].col;
                *refl_out = spheres[i].refl;
                *spec_out = spheres[i].spec;
            }
        }
    }
    *t_out = best_t;
    return hit;
}

static int occluded(Vec3 ro, Vec3 rd, double max_t) {
    for (int i = 0; i < NSPHERES; ++i) {
        Vec3 oc = vsub(ro, spheres[i].c);
        double b = vdot(oc, rd);
        double c = vdot(oc, oc) - spheres[i].r * spheres[i].r;
        double disc = b * b - c;
        if (disc > 0.0) {
            double s = sqrt(disc);
            double t = -b - s;
            if (t > 1e-4 && t < max_t) return 1;
        }
    }
    return 0;
}

static Vec3 trace_ray(Vec3 ro, Vec3 rd) {
    const Vec3 light_pos = v3(6.5, 9.0, -4.5);
    Vec3 accum = v3(0.0, 0.0, 0.0);
    double atten = 1.0;

    for (int depth = 0; depth < 3; ++depth) {
        double t;
        Vec3 n, col;
        double refl, spec;
        if (!intersect_scene(ro, rd, &t, &n, &col, &refl, &spec)) {
            double sky = 0.5 * (rd.y + 1.0);
            Vec3 bg = v3(0.6 - 0.3 * sky, 0.7 - 0.2 * sky, 0.95);
            accum = vadd(accum, vmul(bg, atten));
            break;
        }
        Vec3 hp = vadd(ro, vmul(rd, t));
        Vec3 to_l = vsub(light_pos, hp);
        double ldist = sqrt(vdot(to_l, to_l));
        Vec3 ldir = vmul(to_l, 1.0 / ldist);

        double diff = 0.0, sp = 0.0;
        if (!occluded(vadd(hp, vmul(n, 1e-3)), ldir, ldist)) {
            double nl = vdot(n, ldir);
            if (nl > 0.0) {
                diff = nl;
                Vec3 h = vnorm(vsub(ldir, rd));
                double nh = vdot(n, h);
                if (nh > 0.0) {
                    double nh2 = nh * nh;
                    double nh4 = nh2 * nh2;
                    double nh16 = nh4 * nh4 * nh4 * nh4;
                    sp = spec * nh16;
                }
            }
        }
        double lit = 0.14 + 0.86 * diff;
        Vec3 local = v3(col.x * lit + sp, col.y * lit + sp, col.z * lit + sp);
        accum = vadd(accum, vmul(local, atten * (1.0 - refl)));
        atten *= refl;
        if (atten < 0.02) break;

        double rn = 2.0 * vdot(rd, n);
        rd = vnorm(vsub(rd, vmul(n, rn)));
        ro = vadd(hp, vmul(n, 1e-3));
    }
    return accum;
}

static uint64_t bench_kernel(void) {
    for (int i = 0; i < NSPHERES; ++i) {
        double a = (double)i * (6.283185307179586 / (double)NSPHERES);
        double rad = 2.2 + 1.3 * (double)(i % 3);
        spheres[i].c = v3(cos(a) * rad, -0.5 + 0.55 * (double)(i % 4), 4.5 + sin(a) * rad);
        spheres[i].r = 0.42 + 0.14 * (double)(i % 3);
        spheres[i].col = v3(0.25 + 0.7 * (double)((i * 7) % 11) / 10.0,
                            0.25 + 0.7 * (double)((i * 5) % 11) / 10.0,
                            0.25 + 0.7 * (double)((i * 3) % 11) / 10.0);
        spheres[i].refl = 0.15 + 0.15 * (double)(i % 4);
        spheres[i].spec = 0.4 + 0.15 * (double)(i % 3);
    }

    Vec3 cam = v3(0.0, 1.4, -3.2);
    double sum_r = 0.0, sum_g = 0.0, sum_b = 0.0;
    for (int y = 0; y < IMG_H; ++y) {
        double py = (1.0 - 2.0 * ((double)y + 0.5) / (double)IMG_H) * 0.75;
        for (int x = 0; x < IMG_W; ++x) {
            double px = (2.0 * ((double)x + 0.5) / (double)IMG_W - 1.0);
            Vec3 rd = vnorm(v3(px, py - 0.12, 1.35));
            Vec3 c = trace_ray(cam, rd);
            sum_r += c.x; sum_g += c.y; sum_b += c.z;
        }
    }
    int64_t q = (int64_t)((sum_r * 1.1 + sum_g * 1.3 + sum_b * 1.7) * 100.0);
    return (uint64_t)q;
}
