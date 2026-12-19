/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 06: RTOS Event Priority Queue + 1-Bit Display Rasterizer + FSM
 *   Control-plane firmware workload: binary min-heap RTOS timer scheduler,
 *   Bresenham line + 5x7 font glyph blitter into a 1-bit OLED framebuffer, and
 *   table-driven protocol state machine.
 */

#include "emb_bench.h"

#if EMB_TINY
#define HEAP_CAP  32
#define NEVENTS   128
#define FB_W      64
#define FB_H      32
#define NFRAMES   4
#else
#define HEAP_CAP  128
#define NEVENTS   800
#define FB_W      128
#define FB_H      64
#define NFRAMES   16
#endif

typedef struct {
    uint32_t deadline;
    uint16_t task_id;
    uint8_t  event;
    uint8_t  prio;
} TimerEvent;

static TimerEvent heap[HEAP_CAP];
static int heap_sz = 0;
static uint8_t fb[(FB_W * FB_H) / 8];

static void heap_push(TimerEvent ev) {
    if (heap_sz >= HEAP_CAP) return;
    int i = heap_sz++;
    while (i > 0) {
        int p = (i - 1) >> 1;
        if (heap[p].deadline <= ev.deadline) break;
        heap[i] = heap[p];
        i = p;
    }
    heap[i] = ev;
}

static TimerEvent heap_pop(void) {
    TimerEvent top = heap[0];
    TimerEvent last = heap[--heap_sz];
    int i = 0;
    for (;;) {
        int c = (i << 1) + 1;
        if (c >= heap_sz) break;
        if (c + 1 < heap_sz && heap[c + 1].deadline < heap[c].deadline) c++;
        if (heap[c].deadline >= last.deadline) break;
        heap[i] = heap[c];
        i = c;
    }
    heap[i] = last;
    return top;
}

static inline void fb_set_pixel(int x, int y) {
    if ((unsigned)x >= FB_W || (unsigned)y >= FB_H) return;
    int idx = (y >> 3) * FB_W + x;
    fb[idx] |= (uint8_t)(1u << (y & 7));
}

static void fb_draw_line(int x0, int y0, int x1, int y1) {
    int dx = (x1 >= x0) ? (x1 - x0) : (x0 - x1);
    int sx = (x0 < x1) ? 1 : -1;
    int dy = (y1 >= y0) ? (y0 - y1) : (y1 - y0);
    int sy = (y0 < y1) ? 1 : -1;
    int err = dx + dy;
    for (;;) {
        fb_set_pixel(x0, y0);
        if (x0 == x1 && y0 == y1) break;
        int e2 = err << 1;
        if (e2 >= dy) { err += dy; x0 += sx; }
        if (e2 <= dx) { err += dx; y0 += sy; }
    }
}

static const uint8_t FONT5X7[10][5] = {
    {0x3e,0x51,0x49,0x45,0x3e}, {0x00,0x42,0x7f,0x40,0x00},
    {0x42,0x61,0x51,0x49,0x46}, {0x21,0x41,0x45,0x4b,0x31},
    {0x18,0x14,0x12,0x7f,0x10}, {0x27,0x45,0x45,0x45,0x39},
    {0x3c,0x4a,0x49,0x49,0x30}, {0x01,0x71,0x09,0x05,0x03},
    {0x36,0x49,0x49,0x49,0x36}, {0x06,0x49,0x49,0x29,0x1e}
};

static void fb_draw_digit(int x, int y, int d) {
    const uint8_t *g = FONT5X7[d % 10];
    for (int col = 0; col < 5; ++col) {
        uint8_t bits = g[col];
        for (int row = 0; row < 7; ++row) {
            if ((bits >> row) & 1u) fb_set_pixel(x + col, y + row);
        }
    }
}

/* Protocol FSM with 5 states x 4 event types */
static uint8_t fsm_step(uint8_t state, uint8_t ev, uint32_t *acc) {
    switch (state) {
        case 0:
            if (ev == 1) { *acc += 17u; return 1; }
            if (ev == 2) { *acc ^= 0x55u; return 2; }
            return 0;
        case 1:
            if (ev == 0) { *acc += 3u; return 2; }
            if (ev == 3) { *acc -= 5u; return 0; }
            return 3;
        case 2:
            if (ev == 1) { *acc = (*acc << 1) ^ 0x13u; return 3; }
            if (ev == 2) { *acc += 101u; return 4; }
            return 1;
        case 3:
            if (ev == 3) { *acc ^= 0xA5A5u; return 4; }
            return (uint8_t)(ev & 1u);
        default:
            *acc += (uint32_t)ev * 7u + 1u;
            return (uint8_t)((ev + 1u) & 3u);
    }
}

int main(void) {
    uint32_t seed = UINT32_C(0xdeadbeef);
    uint32_t fsm_acc = UINT32_C(1);
    uint8_t  fsm_st  = 0u;
    uint32_t now     = 0u;

    /* 1. RTOS event scheduler + FSM dispatch */
    heap_sz = 0;
    for (int i = 0; i < HEAP_CAP / 2; ++i) {
        seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
        TimerEvent ev;
        ev.deadline = (seed >> 20) & 0x3FFu;
        ev.task_id  = (uint16_t)i;
        ev.event    = (uint8_t)((seed >> 16) & 3u);
        ev.prio     = (uint8_t)((seed >> 12) & 7u);
        heap_push(ev);
    }
    for (int i = 0; i < NEVENTS; ++i) {
        TimerEvent cur = heap_pop();
        now = cur.deadline;
        fsm_st = fsm_step(fsm_st, cur.event, &fsm_acc);
        seed = seed * UINT32_C(1664525) + UINT32_C(1013904223);
        cur.deadline = now + 1u + ((seed >> 22) & 0x7Fu);
        cur.event    = (uint8_t)((seed >> 16) & 3u);
        heap_push(cur);
    }

    /* 2. 1-bit OLED framebuffer rasterization */
    for (size_t i = 0; i < sizeof(fb); ++i) fb[i] = 0u;
    for (int f = 0; f < NFRAMES; ++f) {
        fb_draw_line(f * 2, 0, FB_W - 1 - f, FB_H - 1);
        fb_draw_line(0, FB_H - 1 - f, FB_W - 1, f * 2);
        for (int d = 0; d < 8; ++d) {
            fb_draw_digit(4 + d * 7, 4 + (f & 3) * 6, d + f);
        }
    }

    uint32_t chk = emb_fnv1a_bytes(fb, sizeof(fb), UINT32_C(2166136261));
    chk = emb_fnv1a_u32(chk, fsm_acc ^ now ^ ((uint32_t)fsm_st << 24));
    emb_print_chk(chk);
    return 0;
}
