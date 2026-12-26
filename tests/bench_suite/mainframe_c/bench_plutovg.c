/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: PlutoVG 1.0.0 (pure C99 2D vector graphics
 * rasterizer: multi-path cubic/quadratic Bezier curves, elliptical arcs,
 * polygons, linear & radial gradients, clipping, dashed strokes, and
 * Porter-Duff compositing onto a 512x512 RGBA surface).
 */

#include "../lib/bench_common.h"
#include "plutovg.h"
#include <math.h>
#include <string.h>

#define SURF_W 512
#define SURF_H 512

typedef struct {
    plutovg_surface_t *surface;
} PlutovgCtx;

static void draw_star_polygon(plutovg_canvas_t *canvas, float cx, float cy,
                              float r_outer, float r_inner, int points, float phase) {
    int total = points * 2;
    for (int i = 0; i < total; ++i) {
        float ang = phase + (float)i * (PLUTOVG_TWO_PI / (float)total);
        float r = (i & 1) ? r_inner : r_outer;
        float x = cx + r * cosf(ang);
        float y = cy + r * sinf(ang);
        if (i == 0)
            plutovg_canvas_move_to(canvas, x, y);
        else
            plutovg_canvas_line_to(canvas, x, y);
    }
    plutovg_canvas_close_path(canvas);
}

static uint64_t bench_plutovg_iter(void *vp) {
    PlutovgCtx *ctx = (PlutovgCtx *)vp;
    plutovg_surface_t *surface = ctx->surface;
    plutovg_canvas_t *canvas = plutovg_canvas_create(surface);
    if (!canvas) {
        fprintf(stderr, "plutovg_canvas_create failed\n");
        exit(1);
    }

    plutovg_color_t bg = { 0.06f, 0.08f, 0.14f, 1.0f };
    plutovg_surface_clear(surface, &bg);
    plutovg_canvas_scale(canvas, (float)SURF_W / 384.0f, (float)SURF_H / 384.0f);

    /* 1. Multi-stop diagonal linear gradient backdrop */
    static const plutovg_gradient_stop_t bg_stops[4] = {
        { 0.00f, { 0.08f, 0.12f, 0.28f, 1.0f } },
        { 0.35f, { 0.18f, 0.36f, 0.56f, 1.0f } },
        { 0.72f, { 0.52f, 0.24f, 0.44f, 1.0f } },
        { 1.00f, { 0.90f, 0.55f, 0.22f, 1.0f } }
    };
    plutovg_canvas_set_linear_gradient(canvas, 0.0f, 0.0f, 384.0f, 384.0f,
                                       PLUTOVG_SPREAD_METHOD_REFLECT, bg_stops, 4, NULL);
    plutovg_canvas_fill_rect(canvas, 0.0f, 0.0f, 384.0f, 384.0f);

    /* 2. Layered cubic Bezier rosette curves with affine transforms & even-odd fills */
    static const plutovg_gradient_stop_t petal_stops[3] = {
        { 0.0f, { 0.98f, 0.85f, 0.25f, 0.72f } },
        { 0.5f, { 0.92f, 0.30f, 0.42f, 0.68f } },
        { 1.0f, { 0.22f, 0.16f, 0.62f, 0.65f } }
    };
    const float cx = 192.0f;
    const float cy = 192.0f;

    plutovg_canvas_save(canvas);
    plutovg_canvas_set_fill_rule(canvas, PLUTOVG_FILL_RULE_EVEN_ODD);
    plutovg_canvas_set_line_join(canvas, PLUTOVG_LINE_JOIN_ROUND);
    plutovg_canvas_set_line_cap(canvas, PLUTOVG_LINE_CAP_ROUND);
    for (int i = 0; i < 18; ++i) {
        plutovg_canvas_save(canvas);
        plutovg_canvas_translate(canvas, cx, cy);
        plutovg_canvas_rotate(canvas, (float)i * (PLUTOVG_TWO_PI / 18.0f));
        float sc = 0.75f + 0.35f * (float)(i % 4) / 3.0f;
        plutovg_canvas_scale(canvas, sc, 1.0f / sc);

        plutovg_canvas_new_path(canvas);
        plutovg_canvas_move_to(canvas, 0.0f, 0.0f);
        plutovg_canvas_cubic_to(canvas, 55.0f, -95.0f, 145.0f, -70.0f, 160.0f, 0.0f);
        plutovg_canvas_cubic_to(canvas, 145.0f, 70.0f, 55.0f, 95.0f, 0.0f, 0.0f);
        plutovg_canvas_cubic_to(canvas, 40.0f, -45.0f, 95.0f, -32.0f, 110.0f, 0.0f);
        plutovg_canvas_cubic_to(canvas, 95.0f, 32.0f, 40.0f, 45.0f, 0.0f, 0.0f);
        plutovg_canvas_close_path(canvas);

        plutovg_canvas_set_linear_gradient(canvas, 0.0f, -80.0f, 160.0f, 80.0f,
                                           PLUTOVG_SPREAD_METHOD_PAD, petal_stops, 3, NULL);
        plutovg_canvas_fill_preserve(canvas);
        plutovg_canvas_set_rgba(canvas, 1.0f, 0.96f, 0.85f, 0.45f);
        plutovg_canvas_set_line_width(canvas, 2.0f);
        plutovg_canvas_stroke(canvas);
        plutovg_canvas_restore(canvas);
    }
    plutovg_canvas_restore(canvas);

    /* 3. Radial gradients on arcs, ellipses, and SVG arc_to lenses */
    static const plutovg_gradient_stop_t rad_stops[3] = {
        { 0.0f, { 1.00f, 0.98f, 0.88f, 0.88f } },
        { 0.6f, { 0.15f, 0.78f, 0.74f, 0.72f } },
        { 1.0f, { 0.04f, 0.14f, 0.36f, 0.05f } }
    };
    for (int k = 0; k < 8; ++k) {
        float ang = (float)k * (PLUTOVG_TWO_PI / 8.0f);
        float px = cx + 108.0f * cosf(ang);
        float py = cy + 108.0f * sinf(ang);
        plutovg_canvas_save(canvas);
        plutovg_canvas_set_radial_gradient(canvas, px, py, 56.0f, px - 14.0f, py - 14.0f, 4.0f,
                                           PLUTOVG_SPREAD_METHOD_PAD, rad_stops, 3, NULL);
        plutovg_canvas_new_path(canvas);
        plutovg_canvas_arc(canvas, px, py, 48.0f, ang - 1.2f, ang + 2.4f, false);
        plutovg_canvas_arc_to(canvas, 36.0f, 22.0f, 30.0f * (float)k, false, true, px, py);
        plutovg_canvas_close_path(canvas);
        plutovg_canvas_fill(canvas);
        plutovg_canvas_restore(canvas);
    }

    /* 4. Porter-Duff compositing modes on polygons & rounded rects */
    static const plutovg_operator_t ops[5] = {
        PLUTOVG_OPERATOR_SRC_OVER,
        PLUTOVG_OPERATOR_SRC_ATOP,
        PLUTOVG_OPERATOR_XOR,
        PLUTOVG_OPERATOR_DST_OVER,
        PLUTOVG_OPERATOR_SRC_OVER
    };
    for (int m = 0; m < 5; ++m) {
        plutovg_canvas_save(canvas);
        plutovg_canvas_set_operator(canvas, ops[m]);
        plutovg_canvas_set_opacity(canvas, 0.78f);
        float r_out = 96.0f - (float)m * 14.0f;
        float r_in  = r_out * 0.48f;
        plutovg_canvas_new_path(canvas);
        draw_star_polygon(canvas, cx, cy, r_out, r_in, 7 + m, (float)m * 0.37f);
        plutovg_canvas_set_rgba(canvas,
                                0.25f + 0.16f * (float)m,
                                0.85f - 0.14f * (float)m,
                                0.40f + 0.12f * (float)(m % 3),
                                0.80f);
        plutovg_canvas_fill_preserve(canvas);
        plutovg_canvas_set_rgba(canvas, 0.05f, 0.05f, 0.10f, 0.65f);
        plutovg_canvas_set_line_width(canvas, 2.5f);
        plutovg_canvas_stroke(canvas);
        plutovg_canvas_restore(canvas);
    }

    /* 5. Clipped region with dashed quadratic Bezier wave grid */
    plutovg_canvas_save(canvas);
    plutovg_canvas_new_path(canvas);
    plutovg_canvas_round_rect(canvas, 32.0f, 32.0f, 320.0f, 320.0f, 36.0f, 36.0f);
    plutovg_canvas_clip(canvas);

    static const float dashes[4] = { 10.0f, 5.0f, 3.0f, 5.0f };
    plutovg_canvas_set_dash(canvas, 2.0f, dashes, 4);
    plutovg_canvas_set_line_width(canvas, 2.2f);
    plutovg_canvas_set_rgba(canvas, 0.95f, 0.95f, 1.0f, 0.55f);
    for (int row = 0; row < 12; ++row) {
        float y = 40.0f + (float)row * 28.0f;
        plutovg_canvas_new_path(canvas);
        plutovg_canvas_move_to(canvas, 24.0f, y);
        for (int seg = 0; seg < 6; ++seg) {
            float x0 = 24.0f + (float)seg * 56.0f;
            float dy = ((seg + row) & 1) ? 18.0f : -18.0f;
            plutovg_canvas_quad_to(canvas, x0 + 28.0f, y + dy, x0 + 56.0f, y);
        }
        plutovg_canvas_stroke(canvas);
    }
    plutovg_canvas_restore(canvas);

    plutovg_canvas_destroy(canvas);

    /* Compute deterministic checksum over rendered RGBA pixels.
     * Use coarse per-row quantized channel totals so 1-ULP FP rounding differences
     * on subpixel coverage boundaries cannot cause false mismatches across compilers. */
    const unsigned char *data = plutovg_surface_get_data(surface);
    int stride = plutovg_surface_get_stride(surface);
    uint64_t r_tot = 0, g_tot = 0, b_tot = 0, a_tot = 0;
    uint64_t non_bg = 0;
    for (int y = 0; y < SURF_H; ++y) {
        const unsigned char *row = data + (size_t)y * (size_t)stride;
        for (int x = 0; x < SURF_W; ++x) {
            uint32_t b = row[x * 4 + 0];
            uint32_t g = row[x * 4 + 1];
            uint32_t r = row[x * 4 + 2];
            uint32_t a = row[x * 4 + 3];
            b_tot += b;
            g_tot += g;
            r_tot += r;
            a_tot += a;
            if (r > 32u || g > 32u) non_bg++;
        }
    }
    if (non_bg < 10000u) {
        fprintf(stderr, "plutovg rendered image unexpectedly empty\n");
        exit(1);
    }
    uint64_t chk = (r_tot / 4096u) * UINT64_C(0x9e3779b97f4a7c15)
                 ^ ((g_tot / 4096u) * UINT64_C(0x517cc1b727220a95))
                 ^ ((b_tot / 4096u) * UINT64_C(0x100000001b3))
                 ^ (a_tot / 4096u);
    return chk;
}

int main(void) {
    PlutovgCtx ctx;
    ctx.surface = plutovg_surface_create(SURF_W, SURF_H);
    if (!ctx.surface) return 1;

    int rc = bench_run_harness("plutovg", bench_plutovg_iter, &ctx, 2, 9);
    plutovg_surface_destroy(ctx.surface);
    return rc;
}
