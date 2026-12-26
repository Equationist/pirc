/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: PicoSAT 965 (CDCL SAT solver: watched literals,
 * conflict-driven clause learning, restarts & VSIDS over deterministic
 * random 3-SAT phase-transition instances, pigeonhole UNSAT, and graph
 * K-coloring CNF encodings).
 */

#include "../lib/bench_common.h"
#include "picosat.h"
#include <string.h>

static uint64_t prng_next(uint64_t *st) {
    uint64_t x = *st;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *st = x;
    return x;
}

typedef struct {
    int a, b, c;
} Clause3;

/* Solve a deterministic random 3-SAT instance at the phase transition (m/n ~ 4.25). */
static uint64_t solve_random_3sat(int nvars, int nclauses, uint64_t seed) {
    Clause3 *clauses = (Clause3 *)malloc((size_t)nclauses * sizeof(Clause3));
    if (!clauses) exit(1);

    uint64_t st = seed;
    for (int i = 0; i < nclauses; ++i) {
        int v1 = (int)(prng_next(&st) % (uint64_t)nvars) + 1;
        int v2, v3;
        do { v2 = (int)(prng_next(&st) % (uint64_t)nvars) + 1; } while (v2 == v1);
        do { v3 = (int)(prng_next(&st) % (uint64_t)nvars) + 1; } while (v3 == v1 || v3 == v2);
        uint64_t signs = prng_next(&st);
        clauses[i].a = (signs & 1u) ? v1 : -v1;
        clauses[i].b = (signs & 2u) ? v2 : -v2;
        clauses[i].c = (signs & 4u) ? v3 : -v3;
    }

    PicoSAT *ps = picosat_init();
    if (!ps) exit(1);
    picosat_set_seed(ps, (unsigned)(seed & 0xFFFFFFFFu));
    picosat_adjust(ps, nvars);
    for (int i = 0; i < nclauses; ++i) {
        picosat_add(ps, clauses[i].a);
        picosat_add(ps, clauses[i].b);
        picosat_add(ps, clauses[i].c);
        picosat_add(ps, 0);
    }

    int res = picosat_sat(ps, -1);
    uint64_t chk = (uint64_t)(unsigned)res * UINT64_C(0x9e3779b97f4a7c15);
    if (res == PICOSAT_SATISFIABLE) {
        /* Verify every clause is satisfied by the assignment */
        for (int i = 0; i < nclauses; ++i) {
            if (picosat_deref(ps, clauses[i].a) != 1 &&
                picosat_deref(ps, clauses[i].b) != 1 &&
                picosat_deref(ps, clauses[i].c) != 1) {
                fprintf(stderr, "picosat 3-SAT verification failed\n");
                exit(1);
            }
        }
        for (int v = 1; v <= nvars; ++v) {
            int val = picosat_deref(ps, v);
            chk = (chk ^ (uint64_t)(val + 2)) * UINT64_C(0x100000001b3);
        }
    } else if (res != PICOSAT_UNSATISFIABLE) {
        fprintf(stderr, "picosat unexpected status %d\n", res);
        exit(1);
    }

    chk ^= (uint64_t)picosat_decisions(ps) * UINT64_C(0x517cc1b727220a95);
    chk ^= (uint64_t)picosat_propagations(ps);
    picosat_reset(ps);
    free(clauses);
    return chk;
}

/* Pigeonhole Principle PHP(holes+1, holes): provably UNSAT, exercises CDCL conflict analysis. */
static uint64_t solve_pigeonhole(int holes) {
    int pigeons = holes + 1;
    PicoSAT *ps = picosat_init();
    if (!ps) exit(1);
    picosat_set_seed(ps, 12345u);
    picosat_adjust(ps, pigeons * holes);

    /* Each pigeon must be in at least one hole */
    for (int p = 0; p < pigeons; ++p) {
        for (int h = 0; h < holes; ++h) {
            picosat_add(ps, p * holes + h + 1);
        }
        picosat_add(ps, 0);
    }
    /* No two pigeons in the same hole */
    for (int h = 0; h < holes; ++h) {
        for (int p1 = 0; p1 < pigeons; ++p1) {
            for (int p2 = p1 + 1; p2 < pigeons; ++p2) {
                picosat_add(ps, -(p1 * holes + h + 1));
                picosat_add(ps, -(p2 * holes + h + 1));
                picosat_add(ps, 0);
            }
        }
    }

    int res = picosat_sat(ps, -1);
    if (res != PICOSAT_UNSATISFIABLE) {
        fprintf(stderr, "picosat PHP(%d,%d) should be UNSAT, got %d\n", pigeons, holes, res);
        exit(1);
    }
    uint64_t chk = (uint64_t)picosat_decisions(ps) * UINT64_C(0x9e3779b97f4a7c15)
                 ^ (uint64_t)picosat_propagations(ps);
    picosat_reset(ps);
    return chk;
}

/* Graph K-coloring CNF on deterministic sparse/medium random graph. */
static uint64_t solve_graph_coloring(int nverts, int kcolors, int edge_pct, uint64_t seed) {
    int max_edges = nverts * (nverts - 1) / 2;
    int *eu = (int *)malloc((size_t)max_edges * sizeof(int));
    int *ev = (int *)malloc((size_t)max_edges * sizeof(int));
    if (!eu || !ev) exit(1);

    int nedges = 0;
    uint64_t st = seed;
    for (int u = 0; u < nverts; ++u) {
        for (int v = u + 1; v < nverts; ++v) {
            if ((int)(prng_next(&st) % 100u) < edge_pct) {
                eu[nedges] = u;
                ev[nedges] = v;
                nedges++;
            }
        }
    }

    PicoSAT *ps = picosat_init();
    if (!ps) exit(1);
    picosat_set_seed(ps, (unsigned)(seed & 0xFFFFFFFFu));
    picosat_adjust(ps, nverts * kcolors);

    /* Each vertex has at least one color and at most one color */
    for (int v = 0; v < nverts; ++v) {
        for (int c = 0; c < kcolors; ++c) {
            picosat_add(ps, v * kcolors + c + 1);
        }
        picosat_add(ps, 0);
        for (int c1 = 0; c1 < kcolors; ++c1) {
            for (int c2 = c1 + 1; c2 < kcolors; ++c2) {
                picosat_add(ps, -(v * kcolors + c1 + 1));
                picosat_add(ps, -(v * kcolors + c2 + 1));
                picosat_add(ps, 0);
            }
        }
    }
    /* Adjacent vertices cannot share a color */
    for (int e = 0; e < nedges; ++e) {
        int u = eu[e], v = ev[e];
        for (int c = 0; c < kcolors; ++c) {
            picosat_add(ps, -(u * kcolors + c + 1));
            picosat_add(ps, -(v * kcolors + c + 1));
            picosat_add(ps, 0);
        }
    }

    int res = picosat_sat(ps, -1);
    uint64_t chk = (uint64_t)(unsigned)res * UINT64_C(0x100000001b3);
    if (res == PICOSAT_SATISFIABLE) {
        int *col = (int *)malloc((size_t)nverts * sizeof(int));
        if (!col) exit(1);
        for (int v = 0; v < nverts; ++v) {
            col[v] = -1;
            for (int c = 0; c < kcolors; ++c) {
                if (picosat_deref(ps, v * kcolors + c + 1) == 1) {
                    col[v] = c;
                    break;
                }
            }
            if (col[v] < 0) {
                fprintf(stderr, "picosat graph coloring missing color\n");
                exit(1);
            }
            chk = (chk ^ (uint64_t)(col[v] + 1)) * UINT64_C(0x100000001b3);
        }
        for (int e = 0; e < nedges; ++e) {
            if (col[eu[e]] == col[ev[e]]) {
                fprintf(stderr, "picosat graph coloring conflict\n");
                exit(1);
            }
        }
        free(col);
    } else if (res != PICOSAT_UNSATISFIABLE) {
        fprintf(stderr, "picosat coloring unexpected status %d\n", res);
        exit(1);
    }

    chk ^= (uint64_t)picosat_decisions(ps) * UINT64_C(0x9e3779b97f4a7c15)
         ^ (uint64_t)picosat_propagations(ps);
    picosat_reset(ps);
    free(eu);
    free(ev);
    return chk;
}

static uint64_t bench_picosat_iter(void *vp) {
    (void)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);

    /* Suite of nontrivial random 3-SAT instances near the 4.25 clause/var threshold */
    static const uint64_t seeds[4] = {
        UINT64_C(0x13579bdf2468ace1),
        UINT64_C(0x9e3779b97f4a7c15),
        UINT64_C(0xdeadbeefcafebabe),
        UINT64_C(0x517cc1b727220a95)
    };
    static const int nvars_list[4] = { 100, 110, 115, 105 };
    for (int i = 0; i < 4; ++i) {
        int n = nvars_list[i];
        int m = (n * 425) / 100;
        chk ^= solve_random_3sat(n, m, seeds[i]);
        chk *= UINT64_C(0x100000001b3);
    }

    /* Pigeonhole principle UNSAT instances: PHP(7,6) & PHP(6,5) */
    chk ^= solve_pigeonhole(6);
    chk *= UINT64_C(0x100000001b3);
    chk ^= solve_pigeonhole(5);
    chk *= UINT64_C(0x100000001b3);

    /* Graph K-coloring instances (mix of 3-coloring and 4-coloring, SAT & UNSAT) */
    chk ^= solve_graph_coloring(48, 3, 12, UINT64_C(0x4242424242424241));
    chk *= UINT64_C(0x100000001b3);
    chk ^= solve_graph_coloring(48, 3, 18, UINT64_C(0x7777777777777771));
    chk *= UINT64_C(0x100000001b3);
    chk ^= solve_graph_coloring(50, 4, 21, UINT64_C(0xabcdef0123456789));
    chk *= UINT64_C(0x100000001b3);
    chk ^= solve_graph_coloring(44, 4, 28, UINT64_C(0x9876543210fedcba));

    return chk;
}

int main(void) {
    return bench_run_harness("picosat", bench_picosat_iter, NULL, 2, 9);
}
