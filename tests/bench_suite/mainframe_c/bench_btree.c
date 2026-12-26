/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Mainframe C Benchmark: tidwall/btree.c (generic B-tree with comparator
 * function-pointer callback: bulk insert/update, lookup, range ascend/descend
 * scans, delete, iterator traversal, and pop_min/pop_max over deterministic
 * struct records).
 */

#include "../lib/bench_common.h"
#include "btree.h"
#include <string.h>

#define BTREE_N 32000u

typedef struct {
    uint64_t key;
    uint32_t subkey;
    uint32_t tag;
    int64_t  value;
} Record;

typedef struct {
    Record *items;
    Record *queries;
    Record *updates;
} BtreeCtx;

static uint64_t xorshift64(uint64_t *st) {
    uint64_t x = *st;
    x ^= x << 13;
    x ^= x >> 7;
    x ^= x << 17;
    *st = x;
    return x;
}

static int record_cmp(const void *a, const void *b, void *udata) {
    (void)udata;
    const Record *ra = (const Record *)a;
    const Record *rb = (const Record *)b;
    if (ra->key < rb->key) return -1;
    if (ra->key > rb->key) return 1;
    if (ra->subkey < rb->subkey) return -1;
    if (ra->subkey > rb->subkey) return 1;
    return 0;
}

typedef struct {
    uint64_t acc;
    size_t   count;
    size_t   limit;
} ScanState;

static bool scan_cb(const void *item, void *udata) {
    const Record *r = (const Record *)item;
    ScanState *ss = (ScanState *)udata;
    ss->acc ^= (r->key * UINT64_C(0x9e3779b97f4a7c15)) ^ (uint64_t)r->value ^ (uint64_t)r->tag;
    ss->acc = (ss->acc << 7) | (ss->acc >> 57);
    ss->count++;
    return ss->count < ss->limit;
}

static uint64_t bench_btree_iter(void *vp) {
    const BtreeCtx *ctx = (const BtreeCtx *)vp;
    uint64_t chk = UINT64_C(0xcbf29ce484222325);

    struct btree *tr = btree_new(sizeof(Record), 64u, record_cmp, NULL);
    if (!tr) {
        fprintf(stderr, "btree_new failed\n");
        exit(1);
    }

    /* 1. Insert all deterministic records */
    for (size_t i = 0; i < BTREE_N; ++i) {
        const Record *prev = (const Record *)btree_set(tr, &ctx->items[i]);
        if (prev) chk ^= prev->key;
    }
    if (btree_oom(tr) || btree_count(tr) != BTREE_N) {
        fprintf(stderr, "btree insert count mismatch: %zu\n", btree_count(tr));
        exit(1);
    }
    chk ^= (uint64_t)btree_height(tr) * UINT64_C(0x100000001b3);

    /* 2. Point lookups (mix of existing keys and misses) */
    uint64_t hits = 0;
    for (size_t i = 0; i < BTREE_N; ++i) {
        const Record *found = (const Record *)btree_get(tr, &ctx->queries[i]);
        if (found) {
            hits++;
            chk ^= (uint64_t)found->value + (uint64_t)found->tag * UINT64_C(0x9e3779b97f4a7c15);
            chk *= UINT64_C(0x100000001b3);
        }
    }
    chk ^= hits * UINT64_C(0x517cc1b727220a95);

    /* 3. Range scans via btree_ascend & btree_descend callbacks */
    for (int s = 0; s < 4; ++s) {
        Record pivot = ctx->items[(size_t)(s * 4321 + 500) % BTREE_N];
        ScanState ss;
        ss.acc = chk;
        ss.count = 0;
        ss.limit = 2500u;
        btree_ascend(tr, &pivot, scan_cb, &ss);
        chk ^= ss.acc ^ (uint64_t)ss.count;

        ss.acc = chk;
        ss.count = 0;
        ss.limit = 2500u;
        btree_descend(tr, &pivot, scan_cb, &ss);
        chk ^= ss.acc ^ ((uint64_t)ss.count << 16);
    }

    /* 4. Delete half of the records */
    size_t deleted = 0;
    for (size_t i = 0; i < BTREE_N; i += 2u) {
        const Record *del = (const Record *)btree_delete(tr, &ctx->items[i]);
        if (del) {
            deleted++;
            chk ^= del->key ^ (uint64_t)del->value;
        }
    }
    if (deleted != BTREE_N / 2u || btree_count(tr) != BTREE_N / 2u) {
        fprintf(stderr, "btree delete mismatch: deleted=%zu count=%zu\n", deleted, btree_count(tr));
        exit(1);
    }

    /* 5. Re-insert & update records */
    size_t replaced = 0;
    for (size_t i = 0; i < BTREE_N / 2u; ++i) {
        const Record *old = (const Record *)btree_set(tr, &ctx->updates[i]);
        if (old) {
            replaced++;
            chk ^= (uint64_t)old->value;
        }
    }
    chk ^= (uint64_t)replaced * UINT64_C(0x9e3779b97f4a7c15);

    /* 6. Loop-based forward iterator across the whole tree */
    struct btree_iter *it = btree_iter_new(tr);
    if (!it) exit(1);
    size_t seen = 0;
    uint64_t prev_key = 0;
    bool has_prev = false;
    for (bool ok = btree_iter_first(it); ok; ok = btree_iter_next(it)) {
        const Record *r = (const Record *)btree_iter_item(it);
        if (has_prev && r->key < prev_key) {
            fprintf(stderr, "btree ordering violation\n");
            exit(1);
        }
        prev_key = r->key;
        has_prev = true;
        seen++;
        chk ^= (r->key ^ (uint64_t)r->value);
        chk *= UINT64_C(0x100000001b3);
    }
    btree_iter_free(it);
    if (seen != btree_count(tr)) {
        fprintf(stderr, "btree iter count mismatch: %zu vs %zu\n", seen, btree_count(tr));
        exit(1);
    }

    /* 7. Pop min and pop max */
    for (int k = 0; k < 256; ++k) {
        const Record *mn = (const Record *)btree_pop_min(tr);
        const Record *mx = (const Record *)btree_pop_max(tr);
        if (!mn || !mx) exit(1);
        chk ^= (mn->key * UINT64_C(0x100000001b3)) ^ mx->key;
    }
    chk ^= (uint64_t)btree_count(tr);

    btree_free(tr);
    return chk;
}

int main(void) {
    BtreeCtx ctx;
    ctx.items   = (Record *)malloc(BTREE_N * sizeof(Record));
    ctx.queries = (Record *)malloc(BTREE_N * sizeof(Record));
    ctx.updates = (Record *)malloc((BTREE_N / 2u) * sizeof(Record));
    if (!ctx.items || !ctx.queries || !ctx.updates) return 1;

    uint64_t st = UINT64_C(0x243f6a8885a308d3);
    for (size_t i = 0; i < BTREE_N; ++i) {
        uint64_t k = xorshift64(&st);
        /* Guarantee uniqueness by embedding index in low bits of key */
        ctx.items[i].key    = (k & ~UINT64_C(0xFFFF)) | (uint64_t)(i & 0xFFFFu);
        ctx.items[i].subkey = (uint32_t)(i >> 16);
        ctx.items[i].tag    = (uint32_t)(xorshift64(&st) & 0xFFFFFFFFu);
        ctx.items[i].value  = (int64_t)xorshift64(&st);
    }

    for (size_t i = 0; i < BTREE_N; ++i) {
        if ((i & 3u) != 3u) {
            /* 75% hits in shuffled order */
            size_t idx = (size_t)(xorshift64(&st) % BTREE_N);
            ctx.queries[i] = ctx.items[idx];
        } else {
            /* 25% misses */
            ctx.queries[i].key    = xorshift64(&st);
            ctx.queries[i].subkey = 0xDEADu;
            ctx.queries[i].tag    = 0u;
            ctx.queries[i].value  = 0;
        }
    }

    for (size_t i = 0; i < BTREE_N / 2u; ++i) {
        if ((i & 1u) == 0u) {
            /* Update an existing odd-indexed item */
            ctx.updates[i] = ctx.items[i * 2u + 1u];
            ctx.updates[i].value ^= (int64_t)UINT64_C(0x55aa55aa55aa55aa);
            ctx.updates[i].tag   += 17u;
        } else {
            /* Re-insert a new item */
            ctx.updates[i].key    = (xorshift64(&st) & ~UINT64_C(0xFFFF)) | (uint64_t)((i + 32768u) & 0xFFFFu);
            ctx.updates[i].subkey = 7u;
            ctx.updates[i].tag    = (uint32_t)i;
            ctx.updates[i].value  = (int64_t)xorshift64(&st);
        }
    }

    int rc = bench_run_harness("btree", bench_btree_iter, &ctx, 2, 9);
    free(ctx.items);
    free(ctx.queries);
    free(ctx.updates);
    return rc;
}
