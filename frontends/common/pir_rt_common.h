/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Shared C99 runtime helpers for PIR frontend bridge runtimes
 * (blaise_pir_rt.c, fpc_pir_rt.c, nim_pir_rt.c, dmd_pir_rt.c).
 * Header-only `static inline` primitives so each runtime stays standalone
 * with zero extra link dependencies.
 */

#ifndef PIR_RT_COMMON_H
#define PIR_RT_COMMON_H

#include <setjmp.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Portable non-signal-mask longjmp & jmp_buf layout assertion
 * ========================================================================= */

#if defined(_WIN32)
#define PIR_RT_LONGJMP(jb, val) longjmp((jb), (val))
#else
#define PIR_RT_LONGJMP(jb, val) _longjmp((jb), (val))
#endif

#define PIR_RT_EXC_ASSERT_JMPBUF_FITS(tag, ofs) \
    typedef char pir_rt_exc_jmpbuf_check_##tag[(sizeof(jmp_buf) <= (size_t)(ofs)) ? 1 : -1]

/* =========================================================================
 * OOM-checked allocation helpers
 * ========================================================================= */

static inline void *pir_rt_xmalloc(const char *tag, size_t n) {
    void *p = malloc(n > 0 ? n : 1u);
    if (!p) {
        fprintf(stderr, "%s: out of memory (malloc %zu bytes)\n", tag, n);
        abort();
    }
    return p;
}

static inline void *pir_rt_xcalloc(const char *tag, size_t count, size_t sz) {
    size_t n = (count > 0 && sz > 0) ? count : 1u;
    size_t s = (count > 0 && sz > 0) ? sz : 1u;
    void *p = calloc(n, s);
    if (!p) {
        fprintf(stderr, "%s: out of memory (calloc %zu x %zu)\n", tag, count, sz);
        abort();
    }
    return p;
}

static inline void *pir_rt_xrealloc(const char *tag, void *ptr, size_t n) {
    void *p = realloc(ptr, n > 0 ? n : 1u);
    if (!p) {
        fprintf(stderr, "%s: out of memory (realloc %zu bytes)\n", tag, n);
        abort();
    }
    return p;
}

/* =========================================================================
 * Generic byte-array bitset operations (for Pascal / Blaise / Nim sets)
 * ========================================================================= */

static inline int pir_rt_bitset_in(const void *s, int64_t ord, int64_t nbytes) {
    if (!s || nbytes <= 0 || ord < 0 || (ord >> 3) >= nbytes) return 0;
    const uint8_t *b = (const uint8_t *)s;
    return (b[ord >> 3] & (uint8_t)(1u << (ord & 7))) ? 1 : 0;
}

static inline void pir_rt_bitset_incl(void *s, int64_t ord, int64_t nbytes) {
    if (!s || nbytes <= 0 || ord < 0 || (ord >> 3) >= nbytes) return;
    ((uint8_t *)s)[ord >> 3] |= (uint8_t)(1u << (ord & 7));
}

static inline void pir_rt_bitset_excl(void *s, int64_t ord, int64_t nbytes) {
    if (!s || nbytes <= 0 || ord < 0 || (ord >> 3) >= nbytes) return;
    ((uint8_t *)s)[ord >> 3] &= (uint8_t)~(1u << (ord & 7));
}

static inline void pir_rt_bitset_add_range(void *s, int64_t lo, int64_t hi, int64_t nbytes) {
    if (!s || nbytes <= 0 || lo > hi) return;
    int64_t max_bit = nbytes * 8 - 1;
    if (lo < 0) lo = 0;
    if (hi > max_bit) hi = max_bit;
    uint8_t *b = (uint8_t *)s;
    for (int64_t v = lo; v <= hi; ++v) {
        b[v >> 3] |= (uint8_t)(1u << (v & 7));
    }
}

static inline int64_t pir_rt_bitset_card(const void *s, int64_t nbytes) {
    if (!s || nbytes <= 0) return 0;
    const uint8_t *b = (const uint8_t *)s;
    int64_t c = 0;
    for (int64_t i = 0; i < nbytes; ++i) {
        uint8_t x = b[i];
        while (x) {
            x &= (uint8_t)(x - 1u);
            c++;
        }
    }
    return c;
}

static inline void pir_rt_bitset_union(void *dst, const void *a, const void *b, int64_t nbytes) {
    if (!dst || !a || !b || nbytes <= 0) return;
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (int64_t i = 0; i < nbytes; ++i) d[i] = (uint8_t)(pa[i] | pb[i]);
}

static inline void pir_rt_bitset_inter(void *dst, const void *a, const void *b, int64_t nbytes) {
    if (!dst || !a || !b || nbytes <= 0) return;
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (int64_t i = 0; i < nbytes; ++i) d[i] = (uint8_t)(pa[i] & pb[i]);
}

static inline void pir_rt_bitset_diff(void *dst, const void *a, const void *b, int64_t nbytes) {
    if (!dst || !a || !b || nbytes <= 0) return;
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (int64_t i = 0; i < nbytes; ++i) d[i] = (uint8_t)(pa[i] & (uint8_t)~pb[i]);
}

static inline void pir_rt_bitset_symdiff(void *dst, const void *a, const void *b, int64_t nbytes) {
    if (!dst || !a || !b || nbytes <= 0) return;
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (int64_t i = 0; i < nbytes; ++i) d[i] = (uint8_t)(pa[i] ^ pb[i]);
}

static inline int pir_rt_bitset_eq(const void *a, const void *b, int64_t nbytes) {
    if (nbytes <= 0) return 1;
    if (!a || !b) return a == b;
    return memcmp(a, b, (size_t)nbytes) == 0 ? 1 : 0;
}

static inline int pir_rt_bitset_le(const void *a, const void *b, int64_t nbytes) {
    if (nbytes <= 0) return 1;
    if (!a || !b) return 0;
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
    for (int64_t i = 0; i < nbytes; ++i) {
        if ((pa[i] & (uint8_t)~pb[i]) != 0u) return 0;
    }
    return 1;
}

#endif /* PIR_RT_COMMON_H */
