/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Freestanding bare-metal IBM s390x (SystemZ, 64-bit Big-Endian) runtime for QEMU s390-ccw-virtio:
 *   - Big-endian 128-bit division/modulo helpers (__pir_divti3, __pir_udivti3, __pir_modti3, __pir_umodti3)
 *   - Exception unwinding (__pir_exc_head, __pir_unwind_resume)
 *   - printf/snprintf, malloc/calloc/realloc/free, memcpy/memmove/memset/strlen/strcmp/puts/putchar
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

extern int  _pir_s390x_putchar(int ch);
extern void _pir_s390x_halt(void);
extern void __pir_longjmp(void *env, int val);

extern char __heap_start[];
extern char __heap_end[];

/* Big-endian 128-bit layout: high 64 bits at offset 0, low 64 bits at offset 8. */
typedef struct {
    uint64_t hi;
    uint64_t lo;
} U128;

static U128 u128_neg(U128 a) {
    uint64_t lo = ~a.lo + 1u;
    uint64_t hi = ~a.hi + (lo == 0u ? 1u : 0u);
    return (U128){ hi, lo };
}

static void u128_divmod(U128 n, U128 d, U128 *q_out, U128 *r_out) {
    U128 q = { 0u, 0u };
    U128 r = { 0u, 0u };
    if (d.hi == 0u && d.lo == 0u) {
        if (q_out) *q_out = q;
        if (r_out) *r_out = r;
        return;
    }
    for (int i = 127; i >= 0; --i) {
        r.hi = (r.hi << 1u) | (r.lo >> 63u);
        uint64_t bit = (i >= 64) ? ((n.hi >> (unsigned)(i - 64)) & 1u)
                                 : ((n.lo >> (unsigned)i) & 1u);
        r.lo = (r.lo << 1u) | bit;
        if (r.hi > d.hi || (r.hi == d.hi && r.lo >= d.lo)) {
            uint64_t borrow = (r.lo < d.lo) ? 1u : 0u;
            r.lo -= d.lo;
            r.hi -= d.hi + borrow;
            if (i >= 64) q.hi |= (UINT64_C(1) << (unsigned)(i - 64));
            else         q.lo |= (UINT64_C(1) << (unsigned)i);
        }
    }
    if (q_out) *q_out = q;
    if (r_out) *r_out = r;
}

static void ti3_common(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi,
                       int is_signed, int want_rem) {
    U128 a = { ahi, alo };
    U128 b = { bhi, blo };
    int sa = 0, sb = 0;
    if (is_signed) {
        if (a.hi >> 63u) { sa = 1; a = u128_neg(a); }
        if (b.hi >> 63u) { sb = 1; b = u128_neg(b); }
    }
    U128 q, r;
    u128_divmod(a, b, &q, &r);
    U128 res = want_rem ? r : q;
    if (is_signed && (want_rem ? sa : (sa ^ sb))) res = u128_neg(res);
    *out = res;
}

void __pir_udivti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) {
    ti3_common(out, alo, ahi, blo, bhi, 0, 0);
}
void __pir_umodti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) {
    ti3_common(out, alo, ahi, blo, bhi, 0, 1);
}
void __pir_divti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) {
    ti3_common(out, alo, ahi, blo, bhi, 1, 0);
}
void __pir_modti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) {
    ti3_common(out, alo, ahi, blo, bhi, 1, 1);
}

typedef struct PirExcFrame {
    struct PirExcFrame *prev;
    uint64_t            exc_val;
    uint64_t            jmpbuf[32];
} PirExcFrame;

__attribute__((weak)) PirExcFrame *__pir_exc_head = (PirExcFrame *)0;

void _pir_s390x_exit(int code);

void __pir_unwind_resume(uint64_t exc_val) {
    PirExcFrame *f = __pir_exc_head;
    if (!f) _pir_s390x_exit(134);
    __pir_exc_head = f->prev;
    f->exc_val = exc_val;
    __pir_longjmp(f->jmpbuf, 1);
}

void *memcpy(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    for (size_t i = 0u; i < n; ++i) d[i] = s[i];
    return dst;
}

void *memmove(void *dst, const void *src, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    const unsigned char *s = (const unsigned char *)src;
    if (d < s) {
        for (size_t i = 0u; i < n; ++i) d[i] = s[i];
    } else if (d > s) {
        for (size_t i = n; i > 0u; --i) d[i - 1u] = s[i - 1u];
    }
    return dst;
}

void *memset(void *dst, int c, size_t n) {
    unsigned char *d = (unsigned char *)dst;
    for (size_t i = 0u; i < n; ++i) d[i] = (unsigned char)c;
    return dst;
}

int memcmp(const void *a, const void *b, size_t n) {
    const unsigned char *pa = (const unsigned char *)a;
    const unsigned char *pb = (const unsigned char *)b;
    for (size_t i = 0u; i < n; ++i) {
        if (pa[i] != pb[i]) return (int)pa[i] - (int)pb[i];
    }
    return 0;
}

size_t strlen(const char *s) {
    size_t n = 0u;
    while (s[n]) n++;
    return n;
}

int strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (int)(unsigned char)*a - (int)(unsigned char)*b;
}

int strncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0u; i < n; ++i) {
        if (a[i] != b[i] || !a[i]) return (int)(unsigned char)a[i] - (int)(unsigned char)b[i];
    }
    return 0;
}

char *strcpy(char *dst, const char *src) {
    char *d = dst;
    while ((*d++ = *src++) != '\0') {}
    return dst;
}

typedef struct {
    size_t size;
    size_t pad;
} HeapHdr;

static uintptr_t g_heap_cur = 0u;

void *malloc(size_t sz) {
    if (g_heap_cur == 0u) g_heap_cur = ((uintptr_t)__heap_start + 15u) & ~(uintptr_t)15u;
    if (sz == 0u) sz = 1u;
    size_t need = (sizeof(HeapHdr) + sz + 15u) & ~(size_t)15u;
    if (g_heap_cur + need > (uintptr_t)__heap_end) return (void *)0;
    HeapHdr *h = (HeapHdr *)g_heap_cur;
    h->size = sz;
    g_heap_cur += need;
    return (void *)(h + 1);
}

void *calloc(size_t n, size_t sz) {
    size_t tot = n * sz;
    void *p = malloc(tot);
    if (p) memset(p, 0, tot);
    return p;
}

void free(void *p) { (void)p; }

void *realloc(void *p, size_t sz) {
    if (sz == 0u) { free(p); return NULL; }
    if (!p) return malloc(sz);
    HeapHdr *h = ((HeapHdr *)p) - 1;
    if (sz <= h->size) return p;
    void *np = malloc(sz);
    if (np) memcpy(np, p, h->size);
    return np;
}

int putchar(int ch) { return _pir_s390x_putchar(ch); }

int puts(const char *s) {
    while (*s) _pir_s390x_putchar((unsigned char)*s++);
    _pir_s390x_putchar('\n');
    return 0;
}

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    int    to_uart;
} FmtOut;

static void fo_putc(FmtOut *o, char ch) {
    if (o->to_uart) {
        _pir_s390x_putchar((unsigned char)ch);
    } else if (o->buf && o->len + 1u < o->cap) {
        o->buf[o->len] = ch;
    }
    o->len++;
}

static void fo_puts(FmtOut *o, const char *s) {
    while (*s) fo_putc(o, *s++);
}

static void fo_uint(FmtOut *o, uint64_t v, unsigned base, int upper, int width, char pad) {
    char tmp[32];
    int n = 0;
    const char *digs = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    if (v == 0u) {
        tmp[n++] = '0';
    } else {
        while (v > 0u) { tmp[n++] = digs[v % base]; v /= base; }
    }
    for (int i = n; i < width; ++i) fo_putc(o, pad);
    while (n > 0) fo_putc(o, tmp[--n]);
}

static void fo_float(FmtOut *o, double v, int prec) {
    if (prec < 0) prec = 6;
    if (prec > 9) prec = 9;
    union { double d; uint64_t u; } uu;
    uu.d = v;
    if (((uu.u >> 52u) & 0x7FFu) == 0x7FFu) {
        if ((uu.u & UINT64_C(0xFFFFFFFFFFFFF)) != 0u) fo_puts(o, "nan");
        else fo_puts(o, (uu.u >> 63u) ? "-inf" : "inf");
        return;
    }
    if (uu.u >> 63u) { fo_putc(o, '-'); v = -v; }
    uint64_t scale = 1u;
    for (int i = 0; i < prec; ++i) scale *= 10u;
    uint64_t scaled = (uint64_t)(v * (double)scale + 0.5);
    fo_uint(o, scaled / scale, 10u, 0, 0, ' ');
    if (prec > 0) {
        fo_putc(o, '.');
        fo_uint(o, scaled % scale, 10u, 0, prec, '0');
    }
}

static int rt_vformat(FmtOut *o, const char *fmt, va_list ap) {
    while (*fmt) {
        if (*fmt != '%') { fo_putc(o, *fmt++); continue; }
        fmt++;
        char pad = ' ';
        int width = 0, prec = -1, longs = 0;
        if (*fmt == '0') { pad = '0'; fmt++; }
        while (*fmt >= '0' && *fmt <= '9') { width = width * 10 + (*fmt++ - '0'); }
        if (*fmt == '.') {
            fmt++; prec = 0;
            while (*fmt >= '0' && *fmt <= '9') { prec = prec * 10 + (*fmt++ - '0'); }
        }
        while (*fmt == 'l' || *fmt == 'z') { longs++; fmt++; }
        switch (*fmt) {
            case '%': fo_putc(o, '%'); break;
            case 'c': fo_putc(o, (char)va_arg(ap, int)); break;
            case 's': {
                const char *s = va_arg(ap, const char *);
                fo_puts(o, s ? s : "(null)");
                break;
            }
            case 'd': case 'i': {
                int64_t v = (longs > 0) ? va_arg(ap, int64_t) : (int64_t)va_arg(ap, int);
                uint64_t uv;
                if (v < 0) { fo_putc(o, '-'); uv = (uint64_t)(-(v + 1)) + 1u; if (width > 0) width--; }
                else       { uv = (uint64_t)v; }
                fo_uint(o, uv, 10u, 0, width, pad);
                break;
            }
            case 'u': {
                uint64_t uv = (longs > 0) ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
                fo_uint(o, uv, 10u, 0, width, pad);
                break;
            }
            case 'x': case 'X': {
                uint64_t uv = (longs > 0) ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, unsigned int);
                fo_uint(o, uv, 16u, *fmt == 'X', width, pad);
                break;
            }
            case 'p': {
                uintptr_t pv = (uintptr_t)va_arg(ap, void *);
                fo_puts(o, "0x");
                fo_uint(o, (uint64_t)pv, 16u, 0, 0, '0');
                break;
            }
            case 'f': case 'g': {
                double dv = va_arg(ap, double);
                fo_float(o, dv, prec);
                break;
            }
            default:
                fo_putc(o, '%');
                if (*fmt) fo_putc(o, *fmt);
                break;
        }
        if (*fmt) fmt++;
    }
    if (!o->to_uart && o->buf && o->cap > 0u) {
        o->buf[o->len < o->cap ? o->len : o->cap - 1u] = '\0';
    }
    return (int)o->len;
}

int printf(const char *fmt, ...) {
    FmtOut o = { (char *)0, 0u, 0u, 1 };
    va_list ap;
    va_start(ap, fmt);
    int n = rt_vformat(&o, fmt, ap);
    va_end(ap);
    return n;
}

int snprintf(char *buf, size_t cap, const char *fmt, ...) {
    FmtOut o = { buf, cap, 0u, 0 };
    va_list ap;
    va_start(ap, fmt);
    int n = rt_vformat(&o, fmt, ap);
    va_end(ap);
    return n;
}

void _pir_s390x_exit(int code) {
    printf("<<PIR_EXIT:%d>>\n", code & 0xFF);
    _pir_s390x_halt();
}

void exit(int code) { _pir_s390x_exit(code); }
void abort(void)    { _pir_s390x_exit(134); }

#include "pir_rt_math_a16.h"
