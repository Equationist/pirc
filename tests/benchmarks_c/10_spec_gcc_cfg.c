/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECint-2017 inspired: 502/602.gcc (compiler optimizer workload).
 * Iterative bitvector liveness dataflow analysis + interference graph
 * construction and greedy Chaitin-Briggs graph coloring over a synthetic
 * multi-block CFG (dense 64-bit bitsets, worklists, popcount/ctz, pure C99).
 */
#include <string.h>
#include "bench_c_harness.h"

#define NBLOCKS 256
#define NWORDS  8     /* 512 virtual registers per CFG */
#define NVREGS  (NWORDS * 64)
#define NCOLORS 16

typedef struct {
    uint16_t succ[2];
    uint8_t nsucc;
    uint64_t gen[NWORDS];
    uint64_t kill[NWORDS];
    uint64_t live_in[NWORDS];
    uint64_t live_out[NWORDS];
} CfgBlock;

static inline uint32_t popcnt64(uint64_t x) {
    x = x - ((x >> 1) & UINT64_C(0x5555555555555555));
    x = (x & UINT64_C(0x3333333333333333)) + ((x >> 2) & UINT64_C(0x3333333333333333));
    x = (x + (x >> 4)) & UINT64_C(0x0f0f0f0f0f0f0f0f);
    return (uint32_t)((x * UINT64_C(0x0101010101010101)) >> 56);
}

static inline uint32_t ctz64(uint64_t x) {
    static const uint8_t debruijn[64] = {
         0,  1, 48,  2, 57, 49, 28,  3, 61, 58, 50, 42, 38, 29, 17,  4,
        62, 55, 59, 36, 53, 51, 43, 22, 45, 39, 33, 30, 24, 18, 12,  5,
        63, 47, 56, 27, 60, 41, 37, 16, 54, 35, 52, 21, 44, 32, 23, 11,
        46, 26, 40, 15, 34, 20, 31, 10, 25, 14, 19,  9, 13,  8,  7,  6
    };
    uint64_t lsb = x & (UINT64_C(0) - x);
    return debruijn[(lsb * UINT64_C(0x03f79d71b4cb0a89)) >> 58];
}

static uint64_t run_compiler_pass(CfgBlock *blocks, uint64_t *adj, uint32_t seed) {
    uint32_t rng = seed;
    /* Build deterministic structured CFG with loops and diamonds */
    for (int b = 0; b < NBLOCKS; ++b) {
        CfgBlock *blk = &blocks[b];
        memset(blk, 0, sizeof(*blk));
        if (b == NBLOCKS - 1) {
            blk->nsucc = 0;
        } else if ((b & 7) == 6 && b >= 6) {
            /* Loop backedge + fallthrough */
            blk->nsucc = 2;
            blk->succ[0] = (uint16_t)(b - 4);
            blk->succ[1] = (uint16_t)(b + 1);
        } else if ((b & 3) == 1 && b + 2 < NBLOCKS) {
            /* Conditional diamond */
            blk->nsucc = 2;
            blk->succ[0] = (uint16_t)(b + 1);
            blk->succ[1] = (uint16_t)(b + 2);
        } else {
            blk->nsucc = 1;
            blk->succ[0] = (uint16_t)(b + 1);
        }

        /* Generate 6-10 uses and 3-5 defs per block */
        for (int k = 0; k < 8; ++k) {
            rng = rng * 1664525u + 1013904223u;
            uint32_t v = (rng >> 16) % NVREGS;
            blk->gen[v >> 6] |= (UINT64_C(1) << (v & 63u));
        }
        for (int k = 0; k < 4; ++k) {
            rng = rng * 1664525u + 1013904223u;
            uint32_t v = (rng >> 16) % NVREGS;
            blk->kill[v >> 6] |= (UINT64_C(1) << (v & 63u));
            blk->gen[v >> 6] &= ~(UINT64_C(1) << (v & 63u));
        }
    }

    /* Backward iterative bitvector liveness fixpoint */
    int changed = 1;
    int iters = 0;
    while (changed && iters < 64) {
        changed = 0;
        iters++;
        for (int b = NBLOCKS - 1; b >= 0; --b) {
            CfgBlock *blk = &blocks[b];
            for (int w = 0; w < NWORDS; ++w) {
                uint64_t out = 0;
                for (int s = 0; s < blk->nsucc; ++s) {
                    out |= blocks[blk->succ[s]].live_in[w];
                }
                uint64_t in = blk->gen[w] | (out & ~blk->kill[w]);
                if (out != blk->live_out[w] || in != blk->live_in[w]) {
                    blk->live_out[w] = out;
                    blk->live_in[w] = in;
                    changed = 1;
                }
            }
        }
    }

    /* Build symmetric interference bitmatrix: def interferes with live_out */
    memset(adj, 0, (size_t)NVREGS * NWORDS * sizeof(uint64_t));
    for (int b = 0; b < NBLOCKS; ++b) {
        const CfgBlock *blk = &blocks[b];
        for (int kw = 0; kw < NWORDS; ++kw) {
            uint64_t km = blk->kill[kw];
            while (km) {
                uint32_t bit = ctz64(km);
                km &= km - 1u;
                uint32_t v = (uint32_t)kw * 64u + bit;
                uint64_t *row = &adj[v * NWORDS];
                for (int w = 0; w < NWORDS; ++w) {
                    row[w] |= blk->live_out[w];
                }
                row[kw] &= ~(UINT64_C(1) << bit);
            }
        }
    }
    /* Symmetrize */
    for (uint32_t v = 0; v < NVREGS; ++v) {
        uint64_t *row = &adj[v * NWORDS];
        for (int w = 0; w < NWORDS; ++w) {
            uint64_t m = row[w];
            while (m) {
                uint32_t bit = ctz64(m);
                m &= m - 1u;
                uint32_t u = (uint32_t)w * 64u + bit;
                adj[u * NWORDS + (v >> 6)] |= (UINT64_C(1) << (v & 63u));
            }
        }
    }

    /* Chaitin-Briggs simplify + select coloring */
    uint16_t degree[NVREGS];
    uint8_t removed[NVREGS];
    uint16_t stack[NVREGS];
    int8_t color[NVREGS];
    for (uint32_t v = 0; v < NVREGS; ++v) {
        uint32_t d = 0;
        const uint64_t *row = &adj[v * NWORDS];
        for (int w = 0; w < NWORDS; ++w) d += popcnt64(row[w]);
        degree[v] = (uint16_t)d;
        removed[v] = 0;
        color[v] = -1;
    }

    int sp = 0;
    for (uint32_t rem = 0; rem < NVREGS; ++rem) {
        uint32_t pick = NVREGS;
        uint16_t best_deg = 0xFFFFu;
        for (uint32_t v = 0; v < NVREGS; ++v) {
            if (!removed[v]) {
                if (degree[v] < NCOLORS) {
                    pick = v;
                    break;
                }
                if (degree[v] < best_deg) {
                    best_deg = degree[v];
                    pick = v;
                }
            }
        }
        removed[pick] = 1;
        stack[sp++] = (uint16_t)pick;
        const uint64_t *row = &adj[pick * NWORDS];
        for (int w = 0; w < NWORDS; ++w) {
            uint64_t m = row[w];
            while (m) {
                uint32_t bit = ctz64(m);
                m &= m - 1u;
                uint32_t u = (uint32_t)w * 64u + bit;
                if (!removed[u] && degree[u] > 0) degree[u]--;
            }
        }
    }

    uint64_t checksum = (uint64_t)iters << 48;
    uint32_t spills = 0;
    while (sp > 0) {
        uint32_t v = stack[--sp];
        uint32_t used_mask = 0;
        const uint64_t *row = &adj[v * NWORDS];
        for (int w = 0; w < NWORDS; ++w) {
            uint64_t m = row[w];
            while (m) {
                uint32_t bit = ctz64(m);
                m &= m - 1u;
                uint32_t u = (uint32_t)w * 64u + bit;
                if (color[u] >= 0) used_mask |= (1u << (unsigned)color[u]);
            }
        }
        int chosen = -1;
        for (int c = 0; c < NCOLORS; ++c) {
            if ((used_mask & (1u << (unsigned)c)) == 0u) {
                chosen = c;
                break;
            }
        }
        color[v] = (int8_t)chosen;
        if (chosen < 0) spills++;
        checksum = checksum * 1315423911u + (uint64_t)(chosen + 2);
    }
    return checksum ^ ((uint64_t)spills << 32);
}

static uint64_t bench_kernel(void) {
    static CfgBlock *blocks = NULL;
    static uint64_t *adj = NULL;
    if (!blocks) {
        blocks = (CfgBlock *)malloc(NBLOCKS * sizeof(CfgBlock));
        adj = (uint64_t *)malloc((size_t)NVREGS * NWORDS * sizeof(uint64_t));
    }
    uint64_t h = 0;
    for (uint32_t round = 0; round < 14u; ++round) {
        h ^= run_compiler_pass(blocks, adj, 0x9E3779B9u + round * 0x7F4A7C15u);
    }
    return h;
}
