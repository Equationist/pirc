/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECint-2017 inspired: 520/620.omnetpp (Discrete Event Network Simulation).
 * Future Event Set (FES) binary min-heap scheduling packets across a 64-node
 * torus network with indirect handler dispatch, link queueing, and drop/ack
 * state transitions (heap ops, indirect calls, small structs; pure C99).
 */
#include <string.h>
#include "bench_c_harness.h"

#define NET_NODES   64
#define MAX_EVENTS  4096

typedef struct SimState SimState;

typedef struct {
    uint64_t time;
    uint32_t seq;
    uint16_t node;
    uint16_t dst;
    uint16_t size;
    uint8_t  kind;
    uint8_t  ttl;
} Event;

typedef void (*EventHandler)(SimState *sim, const Event *ev);

typedef struct {
    uint64_t busy_until[4];
    uint64_t rx_bytes;
    uint32_t rx_pkts;
    uint32_t drops;
    uint32_t fwd_pkts;
    uint32_t queue_len;
} RouterNode;

struct SimState {
    Event heap[MAX_EVENTS];
    uint32_t heap_len;
    uint32_t next_seq;
    uint32_t rng;
    uint64_t delivered_latency;
    uint64_t delivered_count;
    RouterNode nodes[NET_NODES];
    EventHandler handlers[4];
};

static inline int ev_less(const Event *a, const Event *b) {
    if (a->time != b->time) return a->time < b->time;
    return a->seq < b->seq;
}

static void fes_push(SimState *sim, Event ev) {
    if (sim->heap_len >= MAX_EVENTS) return;
    ev.seq = sim->next_seq++;
    uint32_t i = sim->heap_len++;
    while (i > 0u) {
        uint32_t p = (i - 1u) >> 1;
        if (!ev_less(&ev, &sim->heap[p])) break;
        sim->heap[i] = sim->heap[p];
        i = p;
    }
    sim->heap[i] = ev;
}

static int fes_pop(SimState *sim, Event *out) {
    if (sim->heap_len == 0u) return 0;
    *out = sim->heap[0];
    uint32_t n = --sim->heap_len;
    if (n == 0u) return 1;
    Event last = sim->heap[n];
    uint32_t i = 0u;
    for (;;) {
        uint32_t l = (i << 1) + 1u;
        if (l >= n) break;
        uint32_t r = l + 1u;
        uint32_t best = (r < n && ev_less(&sim->heap[r], &sim->heap[l])) ? r : l;
        if (!ev_less(&sim->heap[best], &last)) break;
        sim->heap[i] = sim->heap[best];
        i = best;
    }
    sim->heap[i] = last;
    return 1;
}

static uint32_t next_hop_torus(uint16_t cur, uint16_t dst, int *dir_out) {
    int cx = cur & 7, cy = cur >> 3;
    int dx = dst & 7, dy = dst >> 3;
    if (cx != dx) {
        int diff = (dx - cx) & 7;
        if (diff <= 4) { *dir_out = 0; return (uint32_t)((cy << 3) | ((cx + 1) & 7)); }
        else           { *dir_out = 1; return (uint32_t)((cy << 3) | ((cx + 7) & 7)); }
    }
    int diff = (dy - cy) & 7;
    if (diff <= 4) { *dir_out = 2; return (uint32_t)((((cy + 1) & 7) << 3) | cx); }
    else           { *dir_out = 3; return (uint32_t)((((cy + 7) & 7) << 3) | cx); }
}

/* Kind 0: Generate traffic burst and schedule next arrival */
static void handle_generate(SimState *sim, const Event *ev) {
    sim->rng = sim->rng * 1664525u + 1013904223u;
    uint16_t dst = (uint16_t)((sim->rng >> 16) & (NET_NODES - 1));
    if (dst == ev->node) dst = (uint16_t)((dst + 17u) & (NET_NODES - 1));
    uint16_t sz = (uint16_t)(64u + ((sim->rng >> 8) & 1023u));

    Event pkt;
    pkt.time = ev->time + 1u;
    pkt.node = ev->node;
    pkt.dst = dst;
    pkt.size = sz;
    pkt.kind = 1;
    pkt.ttl = 16;
    fes_push(sim, pkt);

    if (ev->time < 45000u) {
        sim->rng = sim->rng * 1664525u + 1013904223u;
        Event nxt = *ev;
        nxt.time = ev->time + 40u + ((sim->rng >> 16) % 90u);
        fes_push(sim, nxt);
    }
}

/* Kind 1: Packet arrives at router */
static void handle_arrive(SimState *sim, const Event *ev) {
    RouterNode *rn = &sim->nodes[ev->node];
    if (ev->node == ev->dst) {
        rn->rx_pkts++;
        rn->rx_bytes += ev->size;
        sim->delivered_count++;
        sim->delivered_latency += (uint64_t)(16u - ev->ttl) * 25u + (ev->size >> 3);
        Event ack;
        ack.time = ev->time + 4u;
        ack.node = ev->node;
        ack.dst = ev->dst;
        ack.size = 40;
        ack.kind = 3;
        ack.ttl = ev->ttl;
        fes_push(sim, ack);
        return;
    }
    if (ev->ttl == 0 || rn->queue_len >= 16u) {
        rn->drops++;
        return;
    }
    rn->queue_len++;
    int dir = 0;
    uint32_t nhop = next_hop_torus(ev->node, ev->dst, &dir);
    uint64_t tx_time = 8u + (uint64_t)(ev->size >> 4);
    uint64_t start = (ev->time > rn->busy_until[dir]) ? ev->time : rn->busy_until[dir];
    rn->busy_until[dir] = start + tx_time;

    Event tx;
    tx.time = start + tx_time;
    tx.node = ev->node;
    tx.dst = ev->dst;
    tx.size = ev->size;
    tx.kind = 2;
    tx.ttl = (uint8_t)(ev->ttl - 1u);
    (void)nhop;
    fes_push(sim, tx);
}

/* Kind 2: Link transmission finishes; forward to next hop */
static void handle_tx_done(SimState *sim, const Event *ev) {
    RouterNode *rn = &sim->nodes[ev->node];
    if (rn->queue_len > 0u) rn->queue_len--;
    rn->fwd_pkts++;
    int dir = 0;
    uint32_t nhop = next_hop_torus(ev->node, ev->dst, &dir);
    Event arr;
    arr.time = ev->time + 5u; /* wire propagation delay */
    arr.node = (uint16_t)nhop;
    arr.dst = ev->dst;
    arr.size = ev->size;
    arr.kind = 1;
    arr.ttl = ev->ttl;
    fes_push(sim, arr);
}

/* Kind 3: End-host accounting / lightweight ack completion */
static void handle_ack(SimState *sim, const Event *ev) {
    sim->nodes[ev->node].rx_bytes += (uint64_t)(ev->size ^ ev->ttl);
}

static uint64_t bench_kernel(void) {
    static SimState *sim = NULL;
    if (!sim) sim = (SimState *)malloc(sizeof(SimState));
    memset(sim, 0, sizeof(*sim));
    sim->rng = 0xCAFEBABEu;
    sim->handlers[0] = handle_generate;
    sim->handlers[1] = handle_arrive;
    sim->handlers[2] = handle_tx_done;
    sim->handlers[3] = handle_ack;

    for (uint16_t n = 0; n < NET_NODES; ++n) {
        Event gen;
        gen.time = (uint64_t)n * 3u + 1u;
        gen.seq = 0;
        gen.node = n;
        gen.dst = 0;
        gen.size = 0;
        gen.kind = 0;
        gen.ttl = 0;
        fes_push(sim, gen);
    }

    Event ev;
    uint64_t steps = 0;
    while (fes_pop(sim, &ev)) {
        sim->handlers[ev.kind & 3u](sim, &ev);
        steps++;
    }

    uint64_t h = steps ^ (sim->delivered_count << 20) ^ sim->delivered_latency;
    for (int i = 0; i < NET_NODES; ++i) {
        h = (h * 131u) ^ sim->nodes[i].rx_bytes ^
            ((uint64_t)sim->nodes[i].fwd_pkts << 16) ^ sim->nodes[i].drops;
    }
    return h;
}
