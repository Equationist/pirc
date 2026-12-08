/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECint-2017 inspired: 500/600.perlbench (Perl interpreter workload).
 * Combines a backtracking regex bytecode VM with an open-addressing string
 * hash table over synthetic log records (switch dispatch, string scanning,
 * hashing, and branch-heavy control flow; pure C99).
 */
#include <string.h>
#include "bench_c_harness.h"

enum {
    RX_END = 0,
    RX_LIT,       /* match literal byte a */
    RX_ANY,       /* match any byte except '\n' */
    RX_RANGE,     /* match byte in [a, b] */
    RX_CLASS_W,   /* [A-Za-z0-9_] */
    RX_CLASS_D,   /* [0-9] */
    RX_SPLIT,     /* try a, backtrack to b */
    RX_JMP,       /* jump to a */
    RX_SAVE       /* record capture slot a */
};

typedef struct {
    uint8_t op;
    uint8_t a;
    uint8_t b;
} RxInst;

static int is_word_char(unsigned char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
           (c >= '0' && c <= '9') || c == '_';
}

/* Backtracking regex matcher with explicit stack (no recursion overflow). */
static int rx_match(const RxInst *prog, const char *str, size_t len,
                    size_t start, size_t *caps) {
    typedef struct { uint16_t pc; uint32_t pos; } Frame;
    Frame stk[64];
    int sp = 0;
    uint16_t pc = 0;
    size_t pos = start;

    for (;;) {
        const RxInst *ins = &prog[pc];
        switch (ins->op) {
        case RX_END:
            return (int)pos;
        case RX_LIT:
            if (pos < len && (unsigned char)str[pos] == ins->a) {
                pos++;
                pc++;
                continue;
            }
            break;
        case RX_ANY:
            if (pos < len && str[pos] != '\n') {
                pos++;
                pc++;
                continue;
            }
            break;
        case RX_RANGE:
            if (pos < len && (unsigned char)str[pos] >= ins->a &&
                (unsigned char)str[pos] <= ins->b) {
                pos++;
                pc++;
                continue;
            }
            break;
        case RX_CLASS_W:
            if (pos < len && is_word_char((unsigned char)str[pos])) {
                pos++;
                pc++;
                continue;
            }
            break;
        case RX_CLASS_D:
            if (pos < len && str[pos] >= '0' && str[pos] <= '9') {
                pos++;
                pc++;
                continue;
            }
            break;
        case RX_SPLIT:
            if (sp < 64) {
                stk[sp].pc = ins->b;
                stk[sp].pos = (uint32_t)pos;
                sp++;
            }
            pc = ins->a;
            continue;
        case RX_JMP:
            pc = ins->a;
            continue;
        case RX_SAVE:
            caps[ins->a] = pos;
            pc++;
            continue;
        default:
            return -1;
        }
        /* Backtrack */
        if (sp == 0) return -1;
        sp--;
        pc = stk[sp].pc;
        pos = stk[sp].pos;
    }
}

#define HT_BITS 12
#define HT_SIZE (1u << HT_BITS)
#define HT_MASK (HT_SIZE - 1u)

typedef struct {
    uint64_t hash;
    uint32_t off;
    uint16_t len;
    uint16_t used;
    uint64_t count;
} HtEntry;

static uint64_t fnv1a(const char *s, size_t n) {
    uint64_t h = UINT64_C(14695981039346656037);
    for (size_t i = 0; i < n; ++i) {
        h ^= (unsigned char)s[i];
        h *= UINT64_C(1099511628211);
    }
    return h;
}

static uint64_t ht_inc(HtEntry *ht, const char *base, uint32_t off, uint16_t len, uint64_t delta) {
    uint64_t h = fnv1a(base + off, len);
    uint32_t idx = (uint32_t)h & HT_MASK;
    for (;;) {
        HtEntry *e = &ht[idx];
        if (!e->used) {
            e->hash = h;
            e->off = off;
            e->len = len;
            e->used = 1;
            e->count = delta;
            return delta;
        }
        if (e->hash == h && e->len == len &&
            memcmp(base + e->off, base + off, len) == 0) {
            e->count += delta;
            return e->count;
        }
        idx = (idx + 1u) & HT_MASK;
    }
}

/* Regex: ([A-Za-z0-9_]+)=([0-9]+) */
static const RxInst RX_KV[] = {
    { RX_SAVE,    0, 0 },
    { RX_CLASS_W, 0, 0 },
    { RX_SPLIT,   1, 3 },
    { RX_SAVE,    1, 0 },
    { RX_LIT,   '=', 0 },
    { RX_SAVE,    2, 0 },
    { RX_CLASS_D, 0, 0 },
    { RX_SPLIT,   6, 8 },
    { RX_SAVE,    3, 0 },
    { RX_END,     0, 0 }
};

/* Regex: \b(err|warn)_[a-z]+:[0-9]+ */
static const RxInst RX_TAG[] = {
    { RX_SPLIT,   1,  5 },  /* 0 */
    { RX_LIT,   'e',  0 },  /* 1 */
    { RX_LIT,   'r',  0 },  /* 2 */
    { RX_LIT,   'r',  0 },  /* 3 */
    { RX_JMP,     9,  0 },  /* 4 */
    { RX_LIT,   'w',  0 },  /* 5 */
    { RX_LIT,   'a',  0 },  /* 6 */
    { RX_LIT,   'r',  0 },  /* 7 */
    { RX_LIT,   'n',  0 },  /* 8 */
    { RX_LIT,   '_',  0 },  /* 9 */
    { RX_RANGE, 'a', 'z' }, /* 10 */
    { RX_SPLIT,  10, 12 },  /* 11 */
    { RX_LIT,   ':',  0 },  /* 12 */
    { RX_CLASS_D, 0,  0 },  /* 13 */
    { RX_SPLIT,  13, 15 },  /* 14 */
    { RX_END,     0,  0 }   /* 15 */
};

static uint64_t bench_kernel(void) {
    static char *corpus = NULL;
    static size_t corpus_len = 0;
    static HtEntry ht[HT_SIZE];

    if (!corpus) {
        const char *lines[8] = {
            "ts=1048576 host=web01 err_timeout:42 user=alice latency=137 status=503\n",
            "ts=1048577 host=web02 warn_retry:7 user=bob latency=45 status=200\n",
            "ts=1048578 host=api03 ok_serve:1 user=carol latency=19 status=200\n",
            "ts=1048579 host=db01 err_deadlock:11 user=dave latency=982 status=500\n",
            "ts=1048580 host=cache04 warn_evict:309 user=eve latency=6 status=200\n",
            "ts=1048581 host=web01 ok_hit:88 user=frank latency=12 status=200\n",
            "ts=1048582 host=api02 err_parse:3 user=grace latency=250 status=400\n",
            "ts=1048583 host=db02 warn_slow:512 user=heidi latency=640 status=200\n"
        };
        const size_t reps = 450;
        size_t block_len = 0;
        for (int i = 0; i < 8; ++i) block_len += strlen(lines[i]);
        corpus_len = block_len * reps;
        corpus = (char *)malloc(corpus_len + 1);
        size_t pos = 0;
        for (size_t r = 0; r < reps; ++r) {
            for (int i = 0; i < 8; ++i) {
                size_t l = strlen(lines[i]);
                memcpy(corpus + pos, lines[i], l);
                /* Perturb one digit per rep so keys/numbers vary across lines */
                corpus[pos + 8] = (char)('0' + ((r + (size_t)i) % 10u));
                pos += l;
            }
        }
        corpus[corpus_len] = '\0';
    }

    memset(ht, 0, sizeof(ht));
    uint64_t acc = 0;
    size_t caps[4];

    size_t p = 0;
    while (p < corpus_len) {
        int end = rx_match(RX_KV, corpus, corpus_len, p, caps);
        if (end > (int)p) {
            uint32_t koff = (uint32_t)caps[0];
            uint16_t klen = (uint16_t)(caps[1] - caps[0]);
            uint64_t val = 0;
            for (size_t k = caps[2]; k < caps[3]; ++k) {
                val = val * 10u + (uint64_t)(corpus[k] - '0');
            }
            acc ^= ht_inc(ht, corpus, koff, klen, val);
            p = (size_t)end;
        } else {
            int tend = rx_match(RX_TAG, corpus, corpus_len, p, caps);
            if (tend > (int)p) {
                acc += (uint64_t)(tend - (int)p) * 31u;
                p = (size_t)tend;
            } else {
                p++;
            }
        }
    }

    uint64_t total = 0;
    for (uint32_t i = 0; i < HT_SIZE; ++i) {
        if (ht[i].used) {
            total += ht[i].count ^ (ht[i].hash >> 17);
        }
    }
    return acc ^ total;
}
