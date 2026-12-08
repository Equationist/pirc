/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECint-2017 inspired: 505/605.mcf (Combinatorial optimization / route planning).
 * Network Simplex minimum-cost flow solver with candidate-list arc pricing,
 * spanning-tree potential updates, and cycle augmentation (pointer/index-heavy
 * irregular memory traversal and branchy pricing loops; pure C99).
 */
#include <string.h>
#include "bench_c_harness.h"

#define MCF_NODES 256
#define MCF_ARCS  4096
#define MCF_BIG_COST 100000

typedef struct McfNode {
    int64_t potential;
    int32_t parent_idx;    /* -1 for root */
    int32_t parent_arc;    /* arc connecting to parent */
    int32_t orient;        /* 1 if parent_arc points to this node, 0 if away */
    int32_t depth;
    int32_t thread;        /* preorder thread of spanning tree */
    int32_t last_desc;     /* last node in subtree in preorder */
} McfNode;

typedef struct McfArc {
    int32_t tail;
    int32_t head;
    int64_t cost;
    int64_t flow;
    int64_t cap;
    int8_t  state;         /* 0 = lower, 1 = basic (tree), 2 = upper */
} McfArc;

static void recompute_potentials(McfNode *nodes, const McfArc *arcs, int root) {
    /* BFS/stack traversal down spanning tree from root */
    int32_t first_child[MCF_NODES + 1];
    int32_t next_sib[MCF_NODES + 1];
    int32_t stack[MCF_NODES + 1];

    for (int i = 0; i <= MCF_NODES; ++i) {
        first_child[i] = -1;
        next_sib[i] = -1;
    }
    for (int i = 0; i <= MCF_NODES; ++i) {
        int p = nodes[i].parent_idx;
        if (p >= 0) {
            next_sib[i] = first_child[p];
            first_child[p] = i;
        }
    }

    int sp = 0;
    nodes[root].potential = 0;
    nodes[root].depth = 0;
    stack[sp++] = root;
    while (sp > 0) {
        int u = stack[--sp];
        for (int c = first_child[u]; c != -1; c = next_sib[c]) {
            const McfArc *a = &arcs[nodes[c].parent_arc];
            if (nodes[c].orient == 1) {
                /* Arc u -> c */
                nodes[c].potential = nodes[u].potential + a->cost;
            } else {
                /* Arc c -> u */
                nodes[c].potential = nodes[u].potential - a->cost;
            }
            nodes[c].depth = nodes[u].depth + 1;
            stack[sp++] = c;
        }
    }
}

static uint64_t solve_mcf_instance(McfNode *nodes, McfArc *arcs, uint32_t seed) {
    const int root = MCF_NODES;
    int32_t supply[MCF_NODES];
    uint32_t rng = seed;
    int64_t total_sup = 0;

    for (int i = 0; i < MCF_NODES - 1; ++i) {
        rng = rng * 1664525u + 1013904223u;
        int32_t s = (int32_t)((rng >> 16) % 41u) - 20;
        supply[i] = s;
        total_sup += s;
    }
    supply[MCF_NODES - 1] = (int32_t)(-total_sup);

    /* Build deterministic sparse transit network arcs */
    int narcs = 0;
    for (int i = 0; i < MCF_NODES; ++i) {
        /* Ring edges ensure strong connectivity */
        int nxt = (i + 1) % MCF_NODES;
        arcs[narcs].tail = i;
        arcs[narcs].head = nxt;
        arcs[narcs].cost = 10 + (int64_t)((i * 7) % 19);
        arcs[narcs].flow = 0;
        arcs[narcs].cap = 200;
        arcs[narcs].state = 0;
        narcs++;

        for (int k = 0; k < 12 && narcs < MCF_ARCS - MCF_NODES; ++k) {
            rng = rng * 1664525u + 1013904223u;
            int dst = (int)((rng >> 16) % MCF_NODES);
            if (dst == i) dst = (dst + 1) % MCF_NODES;
            rng = rng * 1664525u + 1013904223u;
            int64_t cost = 5 + (int64_t)((rng >> 16) % 250u);
            arcs[narcs].tail = i;
            arcs[narcs].head = dst;
            arcs[narcs].cost = cost;
            arcs[narcs].flow = 0;
            arcs[narcs].cap = 60 + (int64_t)((rng >> 8) % 80u);
            arcs[narcs].state = 0;
            narcs++;
        }
    }

    /* Artificial star spanning tree rooted at `root` */
    nodes[root].parent_idx = -1;
    nodes[root].parent_arc = -1;
    nodes[root].orient = 0;
    nodes[root].potential = 0;
    nodes[root].depth = 0;

    for (int i = 0; i < MCF_NODES; ++i) {
        int aidx = narcs++;
        if (supply[i] >= 0) {
            arcs[aidx].tail = i;
            arcs[aidx].head = root;
            arcs[aidx].flow = supply[i];
            nodes[i].orient = 0; /* i -> root */
        } else {
            arcs[aidx].tail = root;
            arcs[aidx].head = i;
            arcs[aidx].flow = -supply[i];
            nodes[i].orient = 1; /* root -> i */
        }
        arcs[aidx].cost = MCF_BIG_COST;
        arcs[aidx].cap = 1000000;
        arcs[aidx].state = 1;
        nodes[i].parent_idx = root;
        nodes[i].parent_arc = aidx;
    }
    recompute_potentials(nodes, arcs, root);

    /* Network simplex main loop with block-cyclic pricing (like 505.mcf) */
    int scan_pos = 0;
    const int block_sz = 192;
    int32_t path_u[MCF_NODES + 1];
    int32_t path_v[MCF_NODES + 1];

    for (int iter = 0; iter < 4000; ++iter) {
        int enter = -1;
        int64_t best_rc = 0;

        /* Scan blocks until a negative reduced-cost entering arc is found */
        int scanned = 0;
        while (scanned < narcs) {
            int lim = scanned + block_sz;
            if (lim > narcs) lim = narcs;
            for (; scanned < lim; ++scanned) {
                int aidx = scan_pos++;
                if (scan_pos >= narcs) scan_pos = 0;
                const McfArc *a = &arcs[aidx];
                if (a->state == 1) continue;
                int64_t rc = a->cost + nodes[a->tail].potential - nodes[a->head].potential;
                if (a->state == 0 && rc < best_rc) {
                    best_rc = rc;
                    enter = aidx;
                } else if (a->state == 2 && -rc < best_rc) {
                    best_rc = -rc;
                    enter = aidx;
                }
            }
            if (enter >= 0) break;
        }
        if (enter < 0) break;

        McfArc *ea = &arcs[enter];
        int u = (ea->state == 0) ? ea->tail : ea->head;
        int v = (ea->state == 0) ? ea->head : ea->tail;

        /* Walk up tree from u and v to find LCA */
        int nu = 0, nv = 0;
        int cu = u, cv = v;
        while (cu != cv) {
            if (nodes[cu].depth >= nodes[cv].depth) {
                path_u[nu++] = cu;
                cu = nodes[cu].parent_idx;
            } else {
                path_v[nv++] = cv;
                cv = nodes[cv].parent_idx;
            }
        }

        /* Compute bottleneck delta along cycle (u -> v is forward) */
        int64_t delta = ea->cap;
        int leave_side = 0; /* 0 = entering arc flips bound, 1 = on u-side, 2 = on v-side */
        int leave_pos = -1;

        for (int i = 0; i < nu; ++i) {
            int n = path_u[i];
            const McfArc *a = &arcs[nodes[n].parent_arc];
            /* Traversing n -> parent: forward if orient == 0 (n->p), backward if orient == 1 (p->n) */
            int64_t avail = (nodes[n].orient == 0) ? (a->cap - a->flow) : a->flow;
            if (avail < delta) {
                delta = avail;
                leave_side = 1;
                leave_pos = i;
            }
        }
        for (int i = nv - 1; i >= 0; --i) {
            int n = path_v[i];
            const McfArc *a = &arcs[nodes[n].parent_arc];
            /* Traversing parent -> n: forward if orient == 1 (p->n), backward if orient == 0 (n->p) */
            int64_t avail = (nodes[n].orient == 1) ? (a->cap - a->flow) : a->flow;
            if (avail < delta) {
                delta = avail;
                leave_side = 2;
                leave_pos = i;
            }
        }

        /* Augment flow along cycle */
        if (delta > 0) {
            if (ea->state == 0) ea->flow += delta;
            else ea->flow -= delta;
            for (int i = 0; i < nu; ++i) {
                int n = path_u[i];
                McfArc *a = &arcs[nodes[n].parent_arc];
                if (nodes[n].orient == 0) a->flow += delta;
                else a->flow -= delta;
            }
            for (int i = 0; i < nv; ++i) {
                int n = path_v[i];
                McfArc *a = &arcs[nodes[n].parent_arc];
                if (nodes[n].orient == 1) a->flow += delta;
                else a->flow -= delta;
            }
        }

        if (leave_side == 0) {
            ea->state = (ea->state == 0) ? 2 : 0;
            continue;
        }

        /* Pivot: remove leaving arc, re-root the cut segment onto entering arc */
        int leave_node = (leave_side == 1) ? path_u[leave_pos] : path_v[leave_pos];
        int leave_arc = nodes[leave_node].parent_arc;
        arcs[leave_arc].state = (arcs[leave_arc].flow == 0) ? 0 : 2;
        ea->state = 1;

        if (leave_side == 1) {
            /* Reverse parent pointers along path_u[0..leave_pos] and attach u to v */
            for (int i = leave_pos; i > 0; --i) {
                int cur = path_u[i];
                int nxt = path_u[i - 1];
                nodes[cur].parent_idx = nxt;
                nodes[cur].parent_arc = nodes[nxt].parent_arc;
                nodes[cur].orient = 1 - nodes[nxt].orient;
            }
            nodes[u].parent_idx = v;
            nodes[u].parent_arc = enter;
            nodes[u].orient = (ea->head == u) ? 1 : 0;
        } else {
            /* Reverse parent pointers along path_v[0..leave_pos] and attach v to u */
            for (int i = leave_pos; i > 0; --i) {
                int cur = path_v[i];
                int nxt = path_v[i - 1];
                nodes[cur].parent_idx = nxt;
                nodes[cur].parent_arc = nodes[nxt].parent_arc;
                nodes[cur].orient = 1 - nodes[nxt].orient;
            }
            nodes[v].parent_idx = u;
            nodes[v].parent_arc = enter;
            nodes[v].orient = (ea->head == v) ? 1 : 0;
        }

        recompute_potentials(nodes, arcs, root);
    }

    int64_t obj = 0;
    for (int i = 0; i < narcs; ++i) {
        obj += arcs[i].flow * arcs[i].cost;
    }
    return (uint64_t)obj;
}

static uint64_t bench_kernel(void) {
    static McfNode *nodes = NULL;
    static McfArc *arcs = NULL;
    if (!nodes) {
        nodes = (McfNode *)malloc((MCF_NODES + 1) * sizeof(McfNode));
        arcs = (McfArc *)malloc(MCF_ARCS * sizeof(McfArc));
    }
    uint64_t acc = 0;
    for (uint32_t r = 0; r < 6u; ++r) {
        acc = (acc * 131u) ^ solve_mcf_instance(nodes, arcs, 0x13579BDFu + r * 0x2468ACE1u);
    }
    return acc;
}
