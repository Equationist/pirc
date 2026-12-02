/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bare-metal MIPS64 (BE & LE) freestanding C runtime + 128-bit helpers +
 * PIR shadow-stack exception runtime for QEMU Malta verification.
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

extern int  _pir_mips64_putchar(int c);
extern void _pir_mips64_halt(void) __attribute__((noreturn));
extern void __pir_longjmp(void *env, int val) __attribute__((noreturn));

extern uint8_t __heap_start[];
extern uint8_t __heap_end[];

static void rt_putc(char c) { _pir_mips64_putchar((unsigned char)c); }
static void rt_puts_raw(const char *s) { while (*s) rt_putc(*s++); }

static void rt_put_u64(uint64_t v) {
    char buf[24];
    int n = 0;
    if (v == 0u) { rt_putc('0'); return; }
    while (v > 0u) { buf[n++] = (char)('0' + (v % 10u)); v /= 10u; }
    while (n > 0) rt_putc(buf[--n]);
}

void _pir_mips64_exit(int code) {
    rt_puts_raw("<<PIR_EXIT:");
    if (code < 0) { rt_putc('-'); rt_put_u64((uint64_t)(0u - (uint32_t)code)); }
    else          { rt_put_u64((uint64_t)(uint32_t)code); }
    rt_puts_raw(">>\n");
    _pir_mips64_halt();
}

void exit(int code) { _pir_mips64_exit(code); }
void abort(void)    { rt_puts_raw("\n__PIR_ABORT__\n"); _pir_mips64_exit(134); }

/* =========================================================================
 * 128-bit Division / Remainder (Endian-Aware U128)
 * ========================================================================= */

typedef struct {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
    uint64_t hi;
    uint64_t lo;
#else
    uint64_t lo;
    uint64_t hi;
#endif
} U128;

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
    U128 a, b, q, r;
    a.lo = alo; a.hi = ahi;
    b.lo = blo; b.hi = bhi;
    int na = 0, nb = 0;
    if (is_signed) {
        if (a.hi >> 63u) { na = 1; u128_neg(&a); }
        if (b.hi >> 63u) { nb = 1; u128_neg(&b); }
    }
    u128_divmod(a, b, &q, &r);
    U128 res = want_rem ? r : q;
    if (is_signed && (want_rem ? na : (na != nb))) u128_neg(&res);
    *out = res;
}

void __pir_divti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi)  { ti3_common(out, alo, ahi, blo, bhi, 1, 0); }
void __pir_udivti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) { ti3_common(out, alo, ahi, blo, bhi, 0, 0); }
void __pir_modti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi)  { ti3_common(out, alo, ahi, blo, bhi, 1, 1); }
void __pir_umodti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) { ti3_common(out, alo, ahi, blo, bhi, 0, 1); }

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
    if (!f) _pir_mips64_exit(132);
    __pir_exc_head = f->prev;
    f->exn = exn;
    __pir_longjmp(f->jb, 1);
}

/* =========================================================================
 * Memory, String, Heap & Stdio Shims
 * ========================================================================= */

void *memcpy(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
    for (size_t i = 0u; i < n; ++i) d[i] = s[i];
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    uint8_t *d = (uint8_t *)dst; const uint8_t *s = (const uint8_t *)src;
    if (d < s)      for (size_t i = 0u; i < n; ++i) d[i] = s[i];
    else if (d > s) for (size_t i = n; i > 0u; --i) d[i - 1u] = s[i - 1u];
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    for (size_t i = 0u; i < n; ++i) d[i] = (uint8_t)c;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *pa = (const uint8_t *)a, *pb = (const uint8_t *)b;
    for (size_t i = 0u; i < n; ++i) if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
    return 0;
}

size_t strlen(const char *s) { size_t n = 0u; while (s[n]) n++; return n; }
int strcmp(const char *a, const char *b) { while (*a && *a == *b) { a++; b++; } return (int)(unsigned char)*a - (int)(unsigned char)*b; }
int strncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0u; i < n; ++i) if (a[i] != b[i] || a[i] == '\0') return (int)(unsigned char)a[i] - (int)(unsigned char)b[i];
    return 0;
}
char *strcpy(char *dst, const char *src) { char *r = dst; while ((*dst++ = *src++) != '\0') {} return r; }
char *strncpy(char *dst, const char *src, size_t n) {
    size_t i = 0u; for (; i < n && src[i] != '\0'; ++i) dst[i] = src[i]; for (; i < n; ++i) dst[i] = '\0'; return dst;
}
char *strchr(const char *s, int c) { for (;; ++s) { if (*s == (char)c) return (char *)s; if (*s == '\0') return NULL; } }
char *strstr(const char *hay, const char *ndl) {
    if (!ndl[0]) return (char *)hay;
    size_t nl = strlen(ndl);
    for (const char *p = hay; *p; ++p) if (strncmp(p, ndl, nl) == 0) return (char *)p;
    return NULL;
}

typedef struct HeapHdr {
    size_t size;
    struct HeapHdr *next_free;
} HeapHdr;

static uint8_t *g_heap_cur = NULL;
static HeapHdr *g_free_list = NULL;

void *malloc(size_t sz) {
    if (!g_heap_cur) g_heap_cur = __heap_start;
    if (sz == 0u) sz = 16u;
    sz = (sz + 15u) & ~(size_t)15u;
    HeapHdr **pp = &g_free_list;
    while (*pp) {
        if ((*pp)->size >= sz) {
            HeapHdr *blk = *pp; *pp = blk->next_free; blk->next_free = NULL;
            return (void *)(blk + 1);
        }
        pp = &(*pp)->next_free;
    }
    uintptr_t cur = ((uintptr_t)g_heap_cur + 15u) & ~(uintptr_t)15u;
    uint8_t *end = (uint8_t *)cur + sizeof(HeapHdr) + sz;
    if (end > __heap_end) return NULL;
    g_heap_cur = end;
    HeapHdr *h = (HeapHdr *)cur;
    h->size = sz; h->next_free = NULL;
    return (void *)(h + 1);
}

void *calloc(size_t n, size_t sz) { size_t t = n * sz; void *p = malloc(t); if (p) memset(p, 0, t); return p; }
void free(void *p) { if (!p) return; HeapHdr *h = ((HeapHdr *)p) - 1; h->next_free = g_free_list; g_free_list = h; }
void *realloc(void *p, size_t sz) {
    if (sz == 0u) { free(p); return NULL; }
    if (!p) return malloc(sz);
    HeapHdr *h = ((HeapHdr *)p) - 1;
    if (h->size >= sz) return p;
    void *np = malloc(sz);
    if (!np) return NULL;
    memcpy(np, p, h->size); free(p);
    return np;
}

int putchar(int c) { return _pir_mips64_putchar(c); }
int puts(const char *s) { rt_puts_raw(s ? s : "(null)"); rt_putc('\n'); return 0; }

typedef struct { char *buf; size_t cap; size_t len; } OutSink;
static void sink_ch(OutSink *o, char c) { if (o->buf) { if (o->len + 1u < o->cap) o->buf[o->len] = c; } else rt_putc(c); o->len++; }
static void sink_str(OutSink *o, const char *s) { if (!s) s = "(null)"; while (*s) sink_ch(o, *s++); }
static void sink_uint(OutSink *o, uint64_t v, unsigned base, int upper, int width, char pad) {
    char tmp[32]; const char *digs = upper ? "0123456789ABCDEF" : "0123456789abcdef"; int n = 0;
    if (v == 0u) tmp[n++] = '0'; else while (v > 0u) { tmp[n++] = digs[v % base]; v /= base; }
    while (n < width) { sink_ch(o, pad); width--; }
    while (n > 0) sink_ch(o, tmp[--n]);
}

static int rt_vformat(OutSink *o, const char *fmt, va_list ap) {
    for (const char *p = fmt; *p; ++p) {
        if (*p != '%') { sink_ch(o, *p); continue; }
        p++;
        char pad = ' '; if (*p == '0') { pad = '0'; p++; }
        int width = 0; while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); p++; }
        int prec = -1; if (*p == '.') { p++; prec = 0; while (*p >= '0' && *p <= '9') { prec = prec * 10 + (*p - '0'); p++; } }
        int is_long = 0; while (*p == 'l') { is_long++; p++; } if (*p == 'z') { is_long = 1; p++; }
        switch (*p) {
            case '%': sink_ch(o, '%'); break;
            case 'c': sink_ch(o, (char)va_arg(ap, int)); break;
            case 's': sink_str(o, va_arg(ap, const char *)); break;
            case 'd': case 'i': {
                int64_t v = (is_long >= 1) ? va_arg(ap, long) : (int64_t)va_arg(ap, int);
                if (v < 0) { sink_ch(o, '-'); sink_uint(o, (uint64_t)(0ULL - (uint64_t)v), 10u, 0, width > 0 ? width - 1 : 0, pad); }
                else       { sink_uint(o, (uint64_t)v, 10u, 0, width, pad); }
                break;
            }
            case 'u': {
                uint64_t v = (is_long >= 1) ? va_arg(ap, unsigned long) : (uint64_t)va_arg(ap, unsigned int);
                sink_uint(o, v, 10u, 0, width, pad); break;
            }
            case 'x': case 'X': {
                uint64_t v = (is_long >= 1) ? va_arg(ap, unsigned long) : (uint64_t)va_arg(ap, unsigned int);
                sink_uint(o, v, 16u, (*p == 'X'), width, pad); break;
            }
            case 'p': {
                uintptr_t v = (uintptr_t)va_arg(ap, void *);
                sink_str(o, "0x"); sink_uint(o, (uint64_t)v, 16u, 0, 0, ' '); break;
            }
            case 'f': case 'g': {
                double d = va_arg(ap, double);
                if (d < 0.0) { sink_ch(o, '-'); d = -d; }
                int pr = (prec >= 0) ? prec : 6;
                uint64_t ip = (uint64_t)d;
                sink_uint(o, ip, 10u, 0, 0, ' ');
                if (pr > 0) {
                    sink_ch(o, '.');
                    double frac = d - (double)ip;
                    for (int k = 0; k < pr; ++k) {
                        frac *= 10.0; int dig = (int)frac;
                        if (dig < 0) dig = 0; if (dig > 9) dig = 9;
                        sink_ch(o, (char)('0' + dig)); frac -= (double)dig;
                    }
                }
                break;
            }
            default: sink_ch(o, '%'); if (*p) sink_ch(o, *p); break;
        }
    }
    if (o->buf && o->cap > 0u) o->buf[o->len < o->cap ? o->len : (o->cap - 1u)] = '\0';
    return (int)o->len;
}

int vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap) { OutSink o = { buf, cap, 0u }; return rt_vformat(&o, fmt, ap); }
int snprintf(char *buf, size_t cap, const char *fmt, ...) { va_list ap; va_start(ap, fmt); int r = vsnprintf(buf, cap, fmt, ap); va_end(ap); return r; }
int printf(const char *fmt, ...) { va_list ap; va_start(ap, fmt); OutSink o = { NULL, 0u, 0u }; int r = rt_vformat(&o, fmt, ap); va_end(ap); return r; }

int abs(int x) { return x < 0 ? -x : x; }
long labs(long x) { return x < 0 ? -x : x; }
double fabs(double x) { return x < 0.0 ? -x : x; }
float  fabsf(float x) { return x < 0.0f ? -x : x; }
double sqrt(double x) { double r; __asm__("sqrt.d %0, %1" : "=f"(r) : "f"(x)); return r; }
float  sqrtf(float x) { float  r; __asm__("sqrt.s %0, %1" : "=f"(r) : "f"(x)); return r; }

#define PIR_RT_HAS_SQRT 1
#include "pir_rt_math_a16.h"
