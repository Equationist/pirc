/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPECint-2006 inspired: 401.bzip2 (Burrows-Wheeler Transform + MTF + Huffman).
 * Performs BWT block sorting via ternary (3-way) suffix quicksort, Move-To-Front
 * transform, run-length zero coding, and canonical Huffman bit-length coding
 * over a 96 KB text block (indirect indexing, suffix sort, bit packing; pure C99).
 */
#include <string.h>
#include "bench_c_harness.h"

#define BWT_N 65536

static inline uint8_t bwt_byte(const uint8_t *buf, uint32_t idx, uint32_t depth, uint32_t n) {
    uint32_t pos = idx + depth;
    if (pos >= n) pos -= n;
    return buf[pos];
}

/* Insertion sort for small suffix partitions */
static void suffix_isort(const uint8_t *buf, uint32_t *sa, int lo, int hi, uint32_t depth, uint32_t n) {
    for (int i = lo + 1; i <= hi; ++i) {
        uint32_t v = sa[i];
        int j = i - 1;
        while (j >= lo) {
            uint32_t u = sa[j];
            uint32_t d = depth;
            int cmp = 0;
            uint32_t lim = depth + 128u;
            if (lim > n) lim = n;
            while (d < lim) {
                uint8_t bu = bwt_byte(buf, u, d, n);
                uint8_t bv = bwt_byte(buf, v, d, n);
                if (bu != bv) { cmp = (int)bu - (int)bv; break; }
                d++;
            }
            if (cmp == 0) cmp = (u < v) ? -1 : 1;
            if (cmp <= 0) break;
            sa[j + 1] = u;
            j--;
        }
        sa[j + 1] = v;
    }
}

/* Iterative 3-way radix quicksort (Bentley-Sedgewick style, as in bzip2 blocksort) */
typedef struct { int lo, hi; uint32_t depth; } SortJob;

static void bwt_sort(const uint8_t *buf, uint32_t *sa, uint32_t n) {
    SortJob stk[256];
    int sp = 0;
    stk[sp].lo = 0;
    stk[sp].hi = (int)n - 1;
    stk[sp].depth = 0;
    sp++;

    while (sp > 0) {
        SortJob job = stk[--sp];
        int lo = job.lo, hi = job.hi;
        uint32_t depth = job.depth;
        if (hi - lo <= 16 || depth >= 48u) {
            if (hi > lo) suffix_isort(buf, sa, lo, hi, depth, n);
            continue;
        }

        /* Median-of-3 pivot byte */
        int mid = lo + ((hi - lo) >> 1);
        uint8_t a = bwt_byte(buf, sa[lo], depth, n);
        uint8_t b = bwt_byte(buf, sa[mid], depth, n);
        uint8_t c = bwt_byte(buf, sa[hi], depth, n);
        uint8_t piv = (a < b) ? ((b < c) ? b : ((a < c) ? c : a))
                              : ((a < c) ? a : ((b < c) ? c : b));

        int lt = lo, gt = hi, i = lo;
        while (i <= gt) {
            uint8_t ch = bwt_byte(buf, sa[i], depth, n);
            if (ch < piv) {
                uint32_t t = sa[lt]; sa[lt] = sa[i]; sa[i] = t;
                lt++; i++;
            } else if (ch > piv) {
                uint32_t t = sa[i]; sa[i] = sa[gt]; sa[gt] = t;
                gt--;
            } else {
                i++;
            }
        }

        /* Push larger subproblems first to bound stack depth */
        int sz1 = lt - 1 - lo;
        int sz2 = gt - lt;
        int sz3 = hi - (gt + 1);
        SortJob subs[3];
        int nsubs = 0;
        if (sz1 > 0) { subs[nsubs].lo = lo; subs[nsubs].hi = lt - 1; subs[nsubs].depth = depth; nsubs++; }
        if (sz2 > 0) { subs[nsubs].lo = lt; subs[nsubs].hi = gt; subs[nsubs].depth = depth + 1u; nsubs++; }
        if (sz3 > 0) { subs[nsubs].lo = gt + 1; subs[nsubs].hi = hi; subs[nsubs].depth = depth; nsubs++; }
        /* Sort 2-3 jobs descending by size so smallest is popped first */
        for (int p = 0; p < nsubs; ++p) {
            for (int q = p + 1; q < nsubs; ++q) {
                if ((subs[q].hi - subs[q].lo) > (subs[p].hi - subs[p].lo)) {
                    SortJob t = subs[p]; subs[p] = subs[q]; subs[q] = t;
                }
            }
        }
        for (int p = 0; p < nsubs && sp < 256; ++p) stk[sp++] = subs[p];
    }
}

/* Move-To-Front + ZEROA/ZEROB run-length coding + Huffman histogram & bit count */
static uint64_t mtf_and_huffman(const uint8_t *bwt, uint32_t n) {
    uint8_t mtf[256];
    for (int i = 0; i < 256; ++i) mtf[i] = (uint8_t)i;

    uint32_t freq[258];
    memset(freq, 0, sizeof(freq));

    uint32_t zrun = 0;
    uint64_t stream_hash = UINT64_C(14695981039346656037);
    for (uint32_t i = 0; i < n; ++i) {
        uint8_t ch = bwt[i];
        int pos = 0;
        if (mtf[0] != ch) {
            uint8_t prev = mtf[0];
            pos = 1;
            while (mtf[pos] != ch) {
                uint8_t cur = mtf[pos];
                mtf[pos] = prev;
                prev = cur;
                pos++;
            }
            mtf[pos] = prev;
            mtf[0] = ch;
        }
        if (pos == 0) {
            zrun++;
        } else {
            while (zrun > 0u) {
                uint32_t sym = (zrun & 1u) ? 0u : 1u; /* RUNA / RUNB */
                freq[sym]++;
                stream_hash = (stream_hash ^ sym) * UINT64_C(1099511628211);
                zrun = (zrun - 1u) >> 1;
            }
            uint32_t sym = (uint32_t)pos + 1u;
            freq[sym]++;
            stream_hash = (stream_hash ^ sym) * UINT64_C(1099511628211);
        }
    }
    while (zrun > 0u) {
        uint32_t sym = (zrun & 1u) ? 0u : 1u;
        freq[sym]++;
        zrun = (zrun - 1u) >> 1;
    }

    /* Build Huffman tree (simple min-two array over <=258 symbols) */
    uint32_t weight[516];
    int16_t parent[516];
    uint8_t active[516];
    int nsyms = 0;
    for (int i = 0; i < 258; ++i) {
        if (freq[i] > 0u) {
            weight[nsyms] = freq[i];
            parent[nsyms] = -1;
            active[nsyms] = 1;
            nsyms++;
        }
    }
    int total_nodes = nsyms;
    for (int step = 0; step < nsyms - 1; ++step) {
        int m1 = -1, m2 = -1;
        for (int i = 0; i < total_nodes; ++i) {
            if (!active[i]) continue;
            if (m1 < 0 || weight[i] < weight[m1]) {
                m2 = m1;
                m1 = i;
            } else if (m2 < 0 || weight[i] < weight[m2]) {
                m2 = i;
            }
        }
        active[m1] = 0;
        active[m2] = 0;
        weight[total_nodes] = weight[m1] + weight[m2];
        parent[m1] = (int16_t)total_nodes;
        parent[m2] = (int16_t)total_nodes;
        parent[total_nodes] = -1;
        active[total_nodes] = 1;
        total_nodes++;
    }

    uint64_t total_bits = 0;
    for (int i = 0; i < nsyms; ++i) {
        uint32_t depth = 0;
        int cur = i;
        while (parent[cur] >= 0) {
            depth++;
            cur = parent[cur];
        }
        total_bits += (uint64_t)weight[i] * depth;
    }
    return stream_hash ^ (total_bits << 16);
}

static uint64_t bench_kernel(void) {
    static uint8_t *buf = NULL;
    static uint8_t *bwt = NULL;
    static uint32_t *sa = NULL;

    if (!buf) {
        buf = (uint8_t *)malloc(BWT_N);
        bwt = (uint8_t *)malloc(BWT_N);
        sa = (uint32_t *)malloc(BWT_N * sizeof(uint32_t));
        const char *text =
            "the quick brown fox jumps over the lazy dog while compilers optimize "
            "loops, registers, branches, and memory hierarchies across architectures. ";
        size_t tlen = strlen(text);
        uint32_t rng = 0xCAFE1234u;
        for (uint32_t i = 0; i < BWT_N; ++i) {
            rng = rng * 1664525u + 1013904223u;
            uint8_t c = (uint8_t)text[i % tlen];
            if ((rng & 31u) == 0u) c = (uint8_t)('a' + ((rng >> 8) % 26u));
            buf[i] = c;
        }
    }

    for (uint32_t i = 0; i < BWT_N; ++i) sa[i] = i;
    bwt_sort(buf, sa, BWT_N);

    uint32_t orig_idx = 0;
    for (uint32_t i = 0; i < BWT_N; ++i) {
        uint32_t idx = sa[i];
        if (idx == 0u) {
            orig_idx = i;
            bwt[i] = buf[BWT_N - 1];
        } else {
            bwt[i] = buf[idx - 1u];
        }
    }

    uint64_t h = mtf_and_huffman(bwt, BWT_N);
    return h ^ ((uint64_t)orig_idx << 40);
}
