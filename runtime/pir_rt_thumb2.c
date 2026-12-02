/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Freestanding C99 runtime helpers for bare-metal ARM Thumb-2 (Cortex-M7 MPS2-AN500):
 *   - 64-bit div/rem (__divdi3, __udivdi3, __moddi3, __umoddi3)
 *   - 128-bit div/rem (__pir_divti3, __pir_udivti3, __pir_modti3, __pir_umodti3)
 *   - 64-bit hardware LL/SC atomics (__pir_atomic_*_8 via ldrexd/strexd)
 *   - Shadow-stack exception unwinder (__pir_unwind_resume, __pir_exc_head)
 *   - Minimal freestanding libc (memcpy, memmove, memset, memcmp, strlen,
 *     bump malloc/calloc/realloc/free, putchar, puts, printf, exit, abort)
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

extern void __pir_t2_exit(int code) __attribute__((noreturn));
extern void __pir_t2_putc(int ch);
extern void __pir_longjmp(void *jb, int val) __attribute__((noreturn));

/* =========================================================================
 * 64-bit Division / Remainder (AAPCS32: a in r0:r1, b in r2:r3, ret in r0:r1)
 * ========================================================================= */

static void u64_divmod(uint64_t a, uint64_t b, uint64_t *q_out, uint64_t *r_out) {
    uint64_t q = 0u, r = 0u;
    for (int bit = 63; bit >= 0; --bit) {
        r = (r << 1u) | ((a >> (unsigned)bit) & 1u);
        if (r >= b) {
            r -= b;
            q |= (uint64_t)1u << (unsigned)bit;
        }
    }
    *q_out = q;
    *r_out = r;
}

uint64_t __udivdi3(uint64_t a, uint64_t b);
uint64_t __umoddi3(uint64_t a, uint64_t b);
int64_t  __divdi3(int64_t a, int64_t b);
int64_t  __moddi3(int64_t a, int64_t b);

uint64_t __udivdi3(uint64_t a, uint64_t b) {
    uint64_t q = 0u, r = 0u;
    u64_divmod(a, b, &q, &r);
    return q;
}

uint64_t __umoddi3(uint64_t a, uint64_t b) {
    uint64_t q = 0u, r = 0u;
    u64_divmod(a, b, &q, &r);
    return r;
}

int64_t __divdi3(int64_t a, int64_t b) {
    int neg = 0;
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
    if (a < 0) { neg = !neg; ua = ~ua + 1u; }
    if (b < 0) { neg = !neg; ub = ~ub + 1u; }
    uint64_t q = 0u, r = 0u;
    u64_divmod(ua, ub, &q, &r);
    return neg ? (int64_t)(~q + 1u) : (int64_t)q;
}

int64_t __moddi3(int64_t a, int64_t b) {
    int neg = (a < 0);
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
    if (a < 0) ua = ~ua + 1u;
    if (b < 0) ub = ~ub + 1u;
    uint64_t q = 0u, r = 0u;
    u64_divmod(ua, ub, &q, &r);
    return neg ? (int64_t)(~r + 1u) : (int64_t)r;
}

/* =========================================================================
 * 128-bit Division / Remainder (AAPCS32: sret in r0, alo/ahi/blo/bhi 8B-aligned)
 * ========================================================================= */

typedef struct { uint64_t lo, hi; } U128;

static void u128_neg(U128 *v) {
    uint64_t nlo = ~v->lo + 1u;
    uint64_t cy  = (nlo == 0u) ? 1u : 0u;
    v->lo = nlo;
    v->hi = ~v->hi + cy;
}

static void u128_divmod(U128 a, U128 b, U128 *q_out, U128 *r_out) {
    U128 q = {0u, 0u}, r = {0u, 0u};
    for (int bit = 127; bit >= 0; --bit) {
        r.hi = (r.hi << 1u) | (r.lo >> 63u);
        r.lo <<= 1u;
        uint64_t ab = (bit >= 64) ? ((a.hi >> (unsigned)(bit - 64)) & 1u)
                                  : ((a.lo >> (unsigned)bit) & 1u);
        r.lo |= ab;
        if (r.hi > b.hi || (r.hi == b.hi && r.lo >= b.lo)) {
            uint64_t bw = (r.lo < b.lo) ? 1u : 0u;
            r.lo -= b.lo;
            r.hi = r.hi - b.hi - bw;
            if (bit >= 64) q.hi |= (uint64_t)1u << (unsigned)(bit - 64);
            else           q.lo |= (uint64_t)1u << (unsigned)bit;
        }
    }
    *q_out = q;
    *r_out = r;
}

static void ti3_common(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi,
                       int is_signed, int want_rem) {
    U128 a = {alo, ahi}, b = {blo, bhi};
    int na = 0, nb = 0;
    if (is_signed) {
        if (a.hi >> 63u) { na = 1; u128_neg(&a); }
        if (b.hi >> 63u) { nb = 1; u128_neg(&b); }
    }
    U128 q, r;
    u128_divmod(a, b, &q, &r);
    U128 res = want_rem ? r : q;
    if (is_signed && (want_rem ? na : (na != nb))) u128_neg(&res);
    *out = res;
}

void __pir_divti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi);
void __pir_udivti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi);
void __pir_modti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi);
void __pir_umodti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi);

void __pir_divti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi)  { ti3_common(out, alo, ahi, blo, bhi, 1, 0); }
void __pir_udivti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) { ti3_common(out, alo, ahi, blo, bhi, 0, 0); }
void __pir_modti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi)  { ti3_common(out, alo, ahi, blo, bhi, 1, 1); }
void __pir_umodti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) { ti3_common(out, alo, ahi, blo, bhi, 0, 1); }

/* =========================================================================
 * 64-bit Cortex-M Atomics (PRIMASK interrupt-masked + dmb ish)
 * Note: ARMv7E-M provides ldrex/ldrexh/ldrexb (8/16/32b); 64-bit atomics mask
 * interrupts via PRIMASK so they are atomic on Cortex-M microcontrollers.
 * ========================================================================= */

static inline uint32_t t2_irq_save(void) {
    uint32_t pm;
    __asm__ volatile("mrs %0, primask\n\tcpsid i\n\tdmb ish" : "=r"(pm) :: "memory");
    return pm;
}

static inline void t2_irq_restore(uint32_t pm) {
    __asm__ volatile("dmb ish\n\tmsr primask, %0" :: "r"(pm) : "memory");
}

void    __pir_atomic_load_8(const volatile uint64_t *p, uint64_t *out);
void    __pir_atomic_store_8(volatile uint64_t *p, uint32_t lo, uint32_t hi);
void    __pir_atomic_rmw_8(volatile uint64_t *p, uint64_t *out, uint32_t op, uint32_t lo, uint32_t hi);
uint8_t __pir_atomic_cmpxchg_8(volatile uint64_t *p, uint64_t *out,
                               uint32_t elo, uint32_t ehi, uint32_t nlo, uint32_t nhi);

void __pir_atomic_load_8(const volatile uint64_t *p, uint64_t *out) {
    uint32_t pm = t2_irq_save();
    *out = *p;
    t2_irq_restore(pm);
}

void __pir_atomic_store_8(volatile uint64_t *p, uint32_t lo, uint32_t hi) {
    uint32_t pm = t2_irq_save();
    *p = (uint64_t)lo | ((uint64_t)hi << 32u);
    t2_irq_restore(pm);
}

void __pir_atomic_rmw_8(volatile uint64_t *p, uint64_t *out, uint32_t op, uint32_t lo, uint32_t hi) {
    uint64_t rhs = (uint64_t)lo | ((uint64_t)hi << 32u);
    uint32_t pm = t2_irq_save();
    uint64_t old = *p;
    uint64_t nv = old;
    if (op == 0u)      nv = old + rhs;
    else if (op == 1u) nv = old - rhs;
    else if (op == 2u) nv = old & rhs;
    else if (op == 3u) nv = old | rhs;
    else if (op == 4u) nv = old ^ rhs;
    else if (op == 5u) nv = rhs;
    *p = nv;
    t2_irq_restore(pm);
    *out = old;
}

uint8_t __pir_atomic_cmpxchg_8(volatile uint64_t *p, uint64_t *out,
                               uint32_t elo, uint32_t ehi, uint32_t nlo, uint32_t nhi) {
    uint64_t exp = (uint64_t)elo | ((uint64_t)ehi << 32u);
    uint64_t des = (uint64_t)nlo | ((uint64_t)nhi << 32u);
    uint32_t pm = t2_irq_save();
    uint64_t old = *p;
    uint8_t ok = 0u;
    if (old == exp) {
        *p = des;
        ok = 1u;
    }
    t2_irq_restore(pm);
    *out = old;
    return ok;
}

/* =========================================================================
 * Shadow-Stack Exception Unwinder
 * ========================================================================= */

typedef struct PirExcFrame {
    struct PirExcFrame *prev;
    void               *exn;
    uint8_t             jb[384];
} PirExcFrame;

__attribute__((weak)) PirExcFrame *__pir_exc_head = NULL;

void __pir_unwind_resume(void *exn) __attribute__((noreturn));
void __pir_unwind_resume(void *exn) {
    PirExcFrame *f = __pir_exc_head;
    if (!f) {
        __pir_t2_exit(132);
    }
    __pir_exc_head = f->prev;
    f->exn = exn;
    __pir_longjmp(f->jb, 1);
}

/* =========================================================================
 * Minimal Freestanding C Library Shims (for PIR execution tests)
 * ========================================================================= */

void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
int   memcmp(const void *a, const void *b, size_t n);
uint64_t strlen(const char *s);

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) d[i] = s[i];
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    const uint8_t *s = (const uint8_t *)src;
    if (d < s) {
        for (size_t i = 0u; i < n; ++i) d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0u; --i) d[i - 1u] = s[i - 1u];
    }
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) d[i] = (uint8_t)c;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    for (size_t i = 0u; i < n; ++i) {
        if (x[i] != y[i]) return (int)x[i] - (int)y[i];
    }
    return 0;
}

uint64_t strlen(const char *s) {
    uint64_t n = 0u;
    while (s[n]) n++;
    return n;
}

extern uint8_t __heap_start[];
extern uint8_t __heap_end[];
static uint8_t *heap_cur = NULL;

void *malloc(size_t sz);
void *calloc(size_t n, size_t sz);
void *realloc(void *p, size_t sz);
void  free(void *p);

void *malloc(size_t sz) {
    if (!heap_cur) heap_cur = __heap_start;
    if (sz == 0u) sz = 1u;
    if (sz > ~(size_t)0u - 31u) return NULL;
    size_t total = ((sz + 15u) & ~(size_t)15u) + 16u;
    if ((size_t)(__heap_end - heap_cur) < total) return NULL;
    size_t *hdr = (size_t *)heap_cur;
    *hdr = sz;
    void *res = heap_cur + 16u;
    heap_cur += total;
    return res;
}

void *calloc(size_t n, size_t sz) {
    if (n != 0u && sz > ~(size_t)0u / n) return NULL;
    size_t tot = n * sz;
    void *p = malloc(tot);
    if (p) memset(p, 0, tot);
    return p;
}

void *realloc(void *p, size_t sz) {
    if (sz == 0u) { free(p); return NULL; }
    if (!p) return malloc(sz);
    size_t old_sz = *((size_t *)((uint8_t *)p - 16u));
    void *np = malloc(sz);
    if (!np) return NULL;
    memcpy(np, p, old_sz < sz ? old_sz : sz);
    return np;
}

void free(void *p) {
    (void)p;
}

int  putchar(int c);
int  puts(const char *s);
int  printf(const char *fmt, ...);
void exit(int code) __attribute__((noreturn));
void abort(void) __attribute__((noreturn));

int putchar(int c) {
    __pir_t2_putc(c & 0xFF);
    return c & 0xFF;
}

int puts(const char *s) {
    int n = 0;
    while (*s) { __pir_t2_putc((unsigned char)*s++); n++; }
    __pir_t2_putc('\n');
    return n + 1;
}

static int print_uint(uint64_t v, unsigned base, int upper) {
    char buf[32];
    const char *digs = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int n = 0;
    if (v == 0u) { __pir_t2_putc('0'); return 1; }
    while (v > 0u) {
        uint64_t q = 0u, r = 0u;
        u64_divmod(v, base, &q, &r);
        buf[n++] = digs[r];
        v = q;
    }
    for (int i = n - 1; i >= 0; --i) __pir_t2_putc((unsigned char)buf[i]);
    return n;
}

static int print_double(double v, int prec) {
    int n = 0;
    if (v != v) {
        const char *s = "nan";
        while (*s) { __pir_t2_putc((unsigned char)*s++); n++; }
        return n;
    }
    union { double d; uint64_t u; } bits;
    bits.d = v;
    if (bits.u >> 63u) {
        __pir_t2_putc('-');
        n++;
        v = -v;
    }
    if (((bits.u >> 52u) & 0x7FFu) == 0x7FFu || v >= 1e18) {
        const char *s = "inf";
        while (*s) { __pir_t2_putc((unsigned char)*s++); n++; }
        return n;
    }
    if (prec < 0) prec = 6;
    if (prec > 9) prec = 9;
    uint32_t iscale = 1u;
    for (int i = 0; i < prec; ++i) iscale *= 10u;
    uint32_t hi = (uint32_t)(v * (1.0 / 4294967296.0));
    double rem = v - (double)hi * 4294967296.0;
    uint32_t lo = (rem >= 0.0) ? (uint32_t)rem : 0u;
    uint64_t ipart = ((uint64_t)hi << 32u) | (uint64_t)lo;
    double frac = rem - (double)lo;
    if (frac < 0.0) frac = 0.0;
    uint32_t fpart = (uint32_t)(frac * (double)iscale + 0.5);
    if (fpart >= iscale) {
        fpart -= iscale;
        ipart++;
    }
    n += print_uint(ipart, 10u, 0);
    if (prec > 0) {
        __pir_t2_putc('.');
        n++;
        char fbuf[16];
        for (int i = prec - 1; i >= 0; --i) {
            fbuf[i] = (char)('0' + (fpart % 10u));
            fpart /= 10u;
        }
        for (int i = 0; i < prec; ++i) {
            __pir_t2_putc((unsigned char)fbuf[i]);
            n++;
        }
    }
    return n;
}

int printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int total = 0;
    for (const char *s = fmt; *s; ++s) {
        if (*s != '%') { __pir_t2_putc((unsigned char)*s); total++; continue; }
        s++;
        if (!*s) break;
        if (*s == '%') { __pir_t2_putc('%'); total++; continue; }
        int is_ll = 0;
        int prec  = -1;
        while (*s == '-' || *s == '+' || *s == ' ' || *s == '0' || *s == '#') s++;
        while (*s >= '0' && *s <= '9') s++;
        if (*s == '.') {
            s++;
            prec = 0;
            while (*s >= '0' && *s <= '9') { prec = prec * 10 + (*s - '0'); s++; }
        }
        if (*s == 'l') { s++; if (*s == 'l') { is_ll = 1; s++; } }
        if (!*s) break;
        if (*s == 'd' || *s == 'i') {
            int64_t v = is_ll ? va_arg(ap, int64_t) : (int64_t)va_arg(ap, int32_t);
            if (v < 0) { __pir_t2_putc('-'); total++; total += print_uint(~(uint64_t)v + 1u, 10u, 0); }
            else       { total += print_uint((uint64_t)v, 10u, 0); }
        } else if (*s == 'u') {
            uint64_t v = is_ll ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, uint32_t);
            total += print_uint(v, 10u, 0);
        } else if (*s == 'x' || *s == 'X') {
            uint64_t v = is_ll ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, uint32_t);
            total += print_uint(v, 16u, *s == 'X');
        } else if (*s == 'f' || *s == 'F') {
            double v = va_arg(ap, double);
            total += print_double(v, prec);
        } else if (*s == 'c') {
            __pir_t2_putc(va_arg(ap, int) & 0xFF);
            total++;
        } else if (*s == 's') {
            const char *str = va_arg(ap, const char *);
            if (!str) str = "(null)";
            while (*str) { __pir_t2_putc((unsigned char)*str++); total++; }
        }
    }
    va_end(ap);
    return total;
}

void exit(int code) {
    __pir_t2_exit(code & 0xFF);
}

void abort(void) {
    __pir_t2_exit(132);
}

#include "pir_rt_math_a16.h"
