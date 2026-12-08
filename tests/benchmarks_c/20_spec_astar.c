/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECint-2006 inspired: 473.astar (2D weighted obstacle-grid A* pathfinding).
 * Runs multi-query 8-directional A* shortest-path search using an octile
 * heuristic and a binary min-heap open set across a 256x256 terrain/obstacle
 * map (2D grid indexing, branchy neighbor relaxation, heap ops; pure C99).
 */
#include <string.h>
#include "bench_c_harness.h"

#define MAP_W 256
#define MAP_H 256
#define MAP_N (MAP_W * MAP_H)

typedef struct {
    int32_t f;
    int32_t cell;
} HeapItem;

static inline int32_t iabs(int32_t x) { return x < 0 ? -x : x; }

static inline int32_t octile_h(int x0, int y0, int x1, int y1) {
    int32_t dx = iabs(x1 - x0);
    int32_t dy = iabs(y1 - y0);
    int32_t mn = dx < dy ? dx : dy;
    int32_t mx = dx > dy ? dx : dy;
    return mx * 10 + mn * 4; /* ~14 for diagonal, 10 for cardinal */
}

static void heap_push(HeapItem *hp, int *len, HeapItem it) {
    int i = (*len)++;
    while (i > 0) {
        int p = (i - 1) >> 1;
        if (hp[p].f <= it.f) break;
        hp[i] = hp[p];
        i = p;
    }
    hp[i] = it;
}

static HeapItem heap_pop(HeapItem *hp, int *len) {
    HeapItem top = hp[0];
    int n = --(*len);
    if (n == 0) return top;
    HeapItem last = hp[n];
    int i = 0;
    for (;;) {
        int l = (i << 1) + 1;
        if (l >= n) break;
        int r = l + 1;
        int best = (r < n && hp[r].f < hp[l].f) ? r : l;
        if (last.f <= hp[best].f) break;
        hp[i] = hp[best];
        i = best;
    }
    hp[i] = last;
    return top;
}

static uint64_t astar_query(const uint8_t *grid, int32_t *gscore, uint32_t *stamp,
                            uint32_t cur_stamp, HeapItem *open_hp,
                            int sx, int sy, int gx, int gy) {
    static const int DX[8] = { -1,  0,  1, -1, 1, -1, 0, 1 };
    static const int DY[8] = { -1, -1, -1,  0, 0,  1, 1, 1 };
    static const int DC[8] = { 14, 10, 14, 10, 10, 14, 10, 14 };

    int start = sy * MAP_W + sx;
    int goal = gy * MAP_W + gx;
    int hlen = 0;

    gscore[start] = 0;
    stamp[start] = cur_stamp;
    HeapItem hi;
    hi.f = octile_h(sx, sy, gx, gy);
    hi.cell = start;
    heap_push(open_hp, &hlen, hi);

    uint64_t expanded = 0;
    int32_t found_cost = -1;

    while (hlen > 0) {
        HeapItem cur = heap_pop(open_hp, &hlen);
        int cell = cur.cell;
        int32_t cg = gscore[cell];
        int cx = cell & (MAP_W - 1);
        int cy = cell >> 8;

        if (cur.f > cg + octile_h(cx, cy, gx, gy)) continue;
        expanded++;
        if (cell == goal) {
            found_cost = cg;
            break;
        }

        for (int d = 0; d < 8; ++d) {
            int nx = cx + DX[d];
            int ny = cy + DY[d];
            if ((unsigned)nx >= MAP_W || (unsigned)ny >= MAP_H) continue;
            int ncell = (ny << 8) | nx;
            uint8_t terrain = grid[ncell];
            if (terrain == 255u) continue; /* Impassable wall */

            int32_t ng = cg + DC[d] + (int32_t)terrain;
            if (stamp[ncell] != cur_stamp || ng < gscore[ncell]) {
                stamp[ncell] = cur_stamp;
                gscore[ncell] = ng;
                HeapItem ni;
                ni.f = ng + octile_h(nx, ny, gx, gy);
                ni.cell = ncell;
                if (hlen < MAP_N * 2) heap_push(open_hp, &hlen, ni);
            }
        }
    }

    return ((uint64_t)(uint32_t)found_cost << 32) ^ expanded;
}

static uint64_t bench_kernel(void) {
    static uint8_t *grid = NULL;
    static int32_t *gscore = NULL;
    static uint32_t *stamp = NULL;
    static HeapItem *open_hp = NULL;
    static uint32_t cur_stamp = 1u;

    if (!grid) {
        grid = (uint8_t *)malloc(MAP_N);
        gscore = (int32_t *)malloc(MAP_N * sizeof(int32_t));
        stamp = (uint32_t *)calloc(MAP_N, sizeof(uint32_t));
        open_hp = (HeapItem *)malloc(MAP_N * 2 * sizeof(HeapItem));

        uint32_t rng = 0xA57A2006u;
        for (int y = 0; y < MAP_H; ++y) {
            for (int x = 0; x < MAP_W; ++x) {
                rng = rng * 1664525u + 1013904223u;
                uint8_t v = (uint8_t)((rng >> 20) & 7u); /* mild terrain cost 0..7 */
                /* Construct maze-like walls with gaps to force non-trivial detours */
                if ((x % 32 == 16 && (y % 48) < 34) ||
                    (y % 32 == 16 && (x % 48) > 14)) {
                    v = 255u;
                }
                grid[(y << 8) | x] = v;
            }
        }
        /* Keep corner/endpoint regions passable */
        for (int y = 0; y < 8; ++y)
            for (int x = 0; x < 8; ++x) {
                grid[(y << 8) | x] = 0;
                grid[((MAP_H - 1 - y) << 8) | (MAP_W - 1 - x)] = 0;
                grid[(y << 8) | (MAP_W - 1 - x)] = 0;
                grid[((MAP_H - 1 - y) << 8) | x] = 0;
            }
    }

    static const int QUERIES[8][4] = {
        {   2,   2, 252, 252 },
        { 252,   2,   2, 252 },
        {   4, 120, 250, 130 },
        { 120,   4, 130, 250 },
        {  20,  20, 230, 200 },
        { 230,  25,  25, 230 },
        {  60,  10, 195, 245 },
        {  10, 195, 245,  60 }
    };

    uint64_t acc = 0;
    for (int q = 0; q < 8; ++q) {
        cur_stamp++;
        if (cur_stamp == 0u) {
            memset(stamp, 0, MAP_N * sizeof(uint32_t));
            cur_stamp = 1u;
        }
        acc = (acc * 131u) ^ astar_query(grid, gscore, stamp, cur_stamp, open_hp,
                                         QUERIES[q][0], QUERIES[q][1],
                                         QUERIES[q][2], QUERIES[q][3]);
    }
    return acc;
}
