/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bare-metal MIPS32 (BE & LE) C runtime shims + libgcc 64/128-bit helpers +
 * PIR exception runtime for QEMU Malta verification.
 */

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

extern int  _pir_mips32_putchar(int c);
extern void _pir_mips32_halt(void);
extern int  __pir_setjmp(void *env);
extern void __pir_longjmp(void *env, int val) __attribute__((noreturn));

extern uint8_t __heap_start[];
extern uint8_t __heap_end[];

static void rt_putc(char c) {
    _pir_mips32_putchar((unsigned char)c);
}

static void rt_puts_raw(const char *s) {
    while (*s) rt_putc(*s++);
}

static void rt_put_u32(uint32_t v) {
    char buf[16];
    int n = 0;
    if (v == 0u) { rt_putc('0'); return; }
    while (v > 0u) {
        buf[n++] = (char)('0' + (v % 10u));
        v /= 10u;
    }
    while (n > 0) rt_putc(buf[--n]);
}

void _pir_mips32_exit(int code) {
    rt_puts_raw("<<PIR_EXIT:");
    if (code < 0) {
        rt_putc('-');
        rt_put_u32((uint32_t)(0u - (uint32_t)code));
    } else {
        rt_put_u32((uint32_t)code);
    }
    rt_puts_raw(">>\n");
    _pir_mips32_halt();
}

void exit(int code) {
    _pir_mips32_exit(code);
}

void abort(void) {
    rt_puts_raw("\n__PIR_ABORT__\n");
    _pir_mips32_exit(134);
}

/* =========================================================================
 * Memory & String Shims
 * ========================================================================= */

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
    const uint8_t *pa = (const uint8_t *)a;
    const uint8_t *pb = (const uint8_t *)b;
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
        if (a[i] != b[i] || a[i] == '\0') {
            return (int)(unsigned char)a[i] - (int)(unsigned char)b[i];
        }
    }
    return 0;
}

char *strcpy(char *dst, const char *src) {
    char *r = dst;
    while ((*dst++ = *src++) != '\0') {}
    return r;
}

char *strncpy(char *dst, const char *src, size_t n) {
    size_t i = 0u;
    for (; i < n && src[i] != '\0'; ++i) dst[i] = src[i];
    for (; i < n; ++i) dst[i] = '\0';
    return dst;
}

char *strchr(const char *s, int c) {
    char ch = (char)c;
    for (;; ++s) {
        if (*s == ch) return (char *)s;
        if (*s == '\0') return NULL;
    }
}

char *strstr(const char *hay, const char *ndl) {
    if (!ndl[0]) return (char *)hay;
    size_t nl = strlen(ndl);
    for (const char *p = hay; *p; ++p) {
        if (strncmp(p, ndl, nl) == 0) return (char *)p;
    }
    return NULL;
}

/* =========================================================================
 * Bump + Free-List Heap Allocator
 * ========================================================================= */

typedef struct HeapHdr {
    uint32_t size;
    uint32_t magic;
    struct HeapHdr *next_free;
    uint32_t pad;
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
            HeapHdr *blk = *pp;
            *pp = blk->next_free;
            blk->next_free = NULL;
            return (void *)(blk + 1);
        }
        pp = &(*pp)->next_free;
    }

    uintptr_t cur = ((uintptr_t)g_heap_cur + 15u) & ~(uintptr_t)15u;
    uint8_t *end = (uint8_t *)cur + sizeof(HeapHdr) + sz;
    if (end > __heap_end) return NULL;
    g_heap_cur = end;
    HeapHdr *h = (HeapHdr *)cur;
    h->size = (uint32_t)sz;
    h->magic = 0x50495233u;
    h->next_free = NULL;
    h->pad = 0u;
    return (void *)(h + 1);
}

void *calloc(size_t n, size_t sz) {
    size_t tot = n * sz;
    void *p = malloc(tot);
    if (p) memset(p, 0, tot);
    return p;
}

void free(void *p) {
    if (!p) return;
    HeapHdr *h = ((HeapHdr *)p) - 1;
    h->next_free = g_free_list;
    g_free_list = h;
}

void *realloc(void *p, size_t sz) {
    if (sz == 0u) { free(p); return NULL; }
    if (!p) return malloc(sz);
    HeapHdr *h = ((HeapHdr *)p) - 1;
    if (h->size >= sz) return p;
    void *np = malloc(sz);
    if (!np) return NULL;
    memcpy(np, p, h->size);
    free(p);
    return np;
}

/* =========================================================================
 * Minimal stdio (putchar / puts / printf / snprintf / vsnprintf)
 * ========================================================================= */

int putchar(int c) {
    return _pir_mips32_putchar(c);
}

int puts(const char *s) {
    rt_puts_raw(s ? s : "(null)");
    rt_putc('\n');
    return 0;
}

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
} OutSink;

static void sink_ch(OutSink *o, char c) {
    if (o->buf) {
        if (o->len + 1u < o->cap) o->buf[o->len] = c;
    } else {
        rt_putc(c);
    }
    o->len++;
}

static void sink_str(OutSink *o, const char *s) {
    if (!s) s = "(null)";
    while (*s) sink_ch(o, *s++);
}

static void sink_uint(OutSink *o, uint64_t v, unsigned base, int upper, int width, char pad) {
    char tmp[32];
    const char *digs = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int n = 0;
    if (v == 0u) {
        tmp[n++] = '0';
    } else {
        while (v > 0u) {
            tmp[n++] = digs[v % base];
            v /= base;
        }
    }
    while (n < width) { sink_ch(o, pad); width--; }
    while (n > 0) sink_ch(o, tmp[--n]);
}

static int rt_vformat(OutSink *o, const char *fmt, va_list ap) {
    for (const char *p = fmt; *p; ++p) {
        if (*p != '%') { sink_ch(o, *p); continue; }
        p++;
        char pad = ' ';
        if (*p == '0') { pad = '0'; p++; }
        int width = 0;
        while (*p >= '0' && *p <= '9') { width = width * 10 + (*p - '0'); p++; }
        int prec = -1;
        if (*p == '.') {
            p++;
            prec = 0;
            while (*p >= '0' && *p <= '9') { prec = prec * 10 + (*p - '0'); p++; }
        }
        int is_long = 0;
        while (*p == 'l') { is_long++; p++; }
        if (*p == 'z') { is_long = 1; p++; }

        switch (*p) {
            case '%': sink_ch(o, '%'); break;
            case 'c': sink_ch(o, (char)va_arg(ap, int)); break;
            case 's': sink_str(o, va_arg(ap, const char *)); break;
            case 'd':
            case 'i': {
                int64_t v = (is_long >= 2) ? va_arg(ap, long long) : (int64_t)va_arg(ap, int);
                if (v < 0) {
                    sink_ch(o, '-');
                    sink_uint(o, (uint64_t)(0ULL - (uint64_t)v), 10u, 0, width > 0 ? width - 1 : 0, pad);
                } else {
                    sink_uint(o, (uint64_t)v, 10u, 0, width, pad);
                }
                break;
            }
            case 'u': {
                uint64_t v = (is_long >= 2) ? va_arg(ap, unsigned long long) : (uint64_t)va_arg(ap, unsigned int);
                sink_uint(o, v, 10u, 0, width, pad);
                break;
            }
            case 'x':
            case 'X': {
                uint64_t v = (is_long >= 2) ? va_arg(ap, unsigned long long) : (uint64_t)va_arg(ap, unsigned int);
                sink_uint(o, v, 16u, (*p == 'X'), width, pad);
                break;
            }
            case 'p': {
                uintptr_t v = (uintptr_t)va_arg(ap, void *);
                sink_str(o, "0x");
                sink_uint(o, (uint64_t)v, 16u, 0, 0, ' ');
                break;
            }
            case 'f':
            case 'g': {
                double d = va_arg(ap, double);
                if (d < 0.0) { sink_ch(o, '-'); d = -d; }
                int pr = (prec >= 0) ? prec : 6;
                uint64_t ip = (uint64_t)d;
                sink_uint(o, ip, 10u, 0, 0, ' ');
                if (pr > 0) {
                    sink_ch(o, '.');
                    double frac = d - (double)ip;
                    for (int k = 0; k < pr; ++k) {
                        frac *= 10.0;
                        int dig = (int)frac;
                        if (dig < 0) dig = 0;
                        if (dig > 9) dig = 9;
                        sink_ch(o, (char)('0' + dig));
                        frac -= (double)dig;
                    }
                }
                break;
            }
            default:
                sink_ch(o, '%');
                if (*p) sink_ch(o, *p);
                break;
        }
    }
    if (o->buf && o->cap > 0u) {
        size_t pos = o->len < o->cap ? o->len : (o->cap - 1u);
        o->buf[pos] = '\0';
    }
    return (int)o->len;
}

int vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap) {
    OutSink o = { buf, cap, 0u };
    return rt_vformat(&o, fmt, ap);
}

int snprintf(char *buf, size_t cap, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return r;
}

int printf(const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    OutSink o = { NULL, 0u, 0u };
    int r = rt_vformat(&o, fmt, ap);
    va_end(ap);
    return r;
}

int abs(int x) { return x < 0 ? -x : x; }
long labs(long x) { return x < 0 ? -x : x; }

double fabs(double x) { return x < 0.0 ? -x : x; }
float  fabsf(float x) { return x < 0.0f ? -x : x; }

double sqrt(double x) {
    double r;
    __asm__("sqrt.d %0, %1" : "=f"(r) : "f"(x));
    return r;
}

float sqrtf(float x) {
    float r;
    __asm__("sqrt.s %0, %1" : "=f"(r) : "f"(x));
    return r;
}

/* =========================================================================
 * 64-bit libgcc Helpers (__divdi3, __udivdi3, __moddi3, __umoddi3, shifts, FP)
 * ========================================================================= */

uint64_t __udivmoddi4(uint64_t n, uint64_t d, uint64_t *rem) {
    uint64_t q = 0u, r = 0u;
    for (int i = 63; i >= 0; --i) {
        r = (r << 1u) | ((n >> (unsigned)i) & 1u);
        if (r >= d) {
            r -= d;
            q |= (UINT64_C(1) << (unsigned)i);
        }
    }
    if (rem) *rem = r;
    return q;
}

uint64_t __udivdi3(uint64_t n, uint64_t d) { return __udivmoddi4(n, d, NULL); }
uint64_t __umoddi3(uint64_t n, uint64_t d) { uint64_t r = 0u; __udivmoddi4(n, d, &r); return r; }

int64_t __divdi3(int64_t a, int64_t b) {
    int neg = 0;
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
    if (a < 0) { ua = 0ULL - ua; neg ^= 1; }
    if (b < 0) { ub = 0ULL - ub; neg ^= 1; }
    uint64_t q = __udivmoddi4(ua, ub, NULL);
    return neg ? (int64_t)(0ULL - q) : (int64_t)q;
}

int64_t __moddi3(int64_t a, int64_t b) {
    int neg = 0;
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
    if (a < 0) { ua = 0ULL - ua; neg = 1; }
    if (b < 0) { ub = 0ULL - ub; }
    uint64_t r = 0u;
    __udivmoddi4(ua, ub, &r);
    return neg ? (int64_t)(0ULL - r) : (int64_t)r;
}

typedef union {
    uint64_t u64;
    struct {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
        uint32_t hi, lo;
#else
        uint32_t lo, hi;
#endif
    } p;
} U64Split;

uint64_t __ashldi3(uint64_t a, int b) {
    unsigned s = (unsigned)b & 63u;
    if (s == 0u) return a;
    U64Split x, r;
    x.u64 = a;
    if (s >= 32u) {
        r.p.hi = x.p.lo << (s - 32u);
        r.p.lo = 0u;
    } else {
        r.p.hi = (x.p.hi << s) | (x.p.lo >> (32u - s));
        r.p.lo = x.p.lo << s;
    }
    return r.u64;
}

uint64_t __lshrdi3(uint64_t a, int b) {
    unsigned s = (unsigned)b & 63u;
    if (s == 0u) return a;
    U64Split x, r;
    x.u64 = a;
    if (s >= 32u) {
        r.p.lo = x.p.hi >> (s - 32u);
        r.p.hi = 0u;
    } else {
        r.p.lo = (x.p.lo >> s) | (x.p.hi << (32u - s));
        r.p.hi = x.p.hi >> s;
    }
    return r.u64;
}

int64_t __ashrdi3(int64_t a, int b) {
    unsigned s = (unsigned)b & 63u;
    if (s == 0u) return a;
    U64Split x, r;
    x.u64 = (uint64_t)a;
    int32_t hi_s = (int32_t)x.p.hi;
    if (s >= 32u) {
        r.p.lo = (uint32_t)(hi_s >> (s - 32u));
        r.p.hi = (uint32_t)(hi_s >> 31);
    } else {
        r.p.lo = (x.p.lo >> s) | (x.p.hi << (32u - s));
        r.p.hi = (uint32_t)(hi_s >> s);
    }
    return (int64_t)r.u64;
}

uint64_t __fixunsdfdi(double x) {
    if (x <= 0.0) return 0u;
    if (x >= 18446744073709551616.0) return UINT64_MAX;
    uint32_t hi = (uint32_t)(x * (1.0 / 4294967296.0));
    double rem = x - (double)hi * 4294967296.0;
    uint32_t lo = (uint32_t)rem;
    U64Split r;
    r.p.hi = hi; r.p.lo = lo;
    return r.u64;
}

int64_t __fixdfdi(double x) {
    if (x < 0.0) return -(int64_t)__fixunsdfdi(-x);
    return (int64_t)__fixunsdfdi(x);
}

uint64_t __fixunssfdi(float x) { return __fixunsdfdi((double)x); }
int64_t  __fixsfdi(float x)    { return __fixdfdi((double)x); }

double __floatundidf(uint64_t u) {
    U64Split x; x.u64 = u;
    return (double)x.p.hi * 4294967296.0 + (double)x.p.lo;
}

double __floatdidf(int64_t s) {
    if (s < 0) return -__floatundidf(0ULL - (uint64_t)s);
    return __floatundidf((uint64_t)s);
}

float __floatundisf(uint64_t u) { return (float)__floatundidf(u); }
float __floatdisf(int64_t s)    { return (float)__floatdidf(s); }

/* =========================================================================
 * 128-bit Runtime Helpers (Endian-Aware for Both BE & LE)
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

static int u128_ge(U128 a, U128 b) {
    return (a.hi > b.hi) || (a.hi == b.hi && a.lo >= b.lo);
}

static U128 u128_sub(U128 a, U128 b) {
    U128 r;
    r.lo = a.lo - b.lo;
    r.hi = a.hi - b.hi - (a.lo < b.lo ? 1u : 0u);
    return r;
}

static U128 u128_neg(U128 a) {
    U128 z = { 0u, 0u };
    return u128_sub(z, a);
}

static void u128_divmod(U128 n, U128 d, U128 *out_q, U128 *out_r) {
    U128 q = { 0u, 0u }, r = { 0u, 0u };
    for (int i = 127; i >= 0; --i) {
        r.hi = (r.hi << 1u) | (r.lo >> 63u);
        r.lo = (r.lo << 1u);
        uint64_t bit = (i >= 64) ? ((n.hi >> (unsigned)(i - 64)) & 1u)
                                 : ((n.lo >> (unsigned)i) & 1u);
        r.lo |= bit;
        if (u128_ge(r, d)) {
            r = u128_sub(r, d);
            if (i >= 64) q.hi |= (UINT64_C(1) << (unsigned)(i - 64));
            else         q.lo |= (UINT64_C(1) << (unsigned)i);
        }
    }
    if (out_q) *out_q = q;
    if (out_r) *out_r = r;
}

static void ti3_common(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi,
                       int is_signed, int want_rem) {
    U128 a, b, q, r;
    a.lo = alo; a.hi = ahi;
    b.lo = blo; b.hi = bhi;
    int na = 0, nb = 0;
    if (is_signed) {
        if ((int64_t)a.hi < 0) { a = u128_neg(a); na = 1; }
        if ((int64_t)b.hi < 0) { b = u128_neg(b); nb = 1; }
    }
    u128_divmod(a, b, &q, &r);
    U128 res = want_rem ? r : q;
    if (is_signed && (want_rem ? na : (na != nb))) res = u128_neg(res);
    *out = res;
}

void __pir_divti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi)  { ti3_common(out, alo, ahi, blo, bhi, 1, 0); }
void __pir_udivti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) { ti3_common(out, alo, ahi, blo, bhi, 0, 0); }
void __pir_modti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi)  { ti3_common(out, alo, ahi, blo, bhi, 1, 1); }
void __pir_umodti3(U128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) { ti3_common(out, alo, ahi, blo, bhi, 0, 1); }

/* =========================================================================
 * 64-bit Software Atomics (MIPS32r2 LL/SC striped spinlock; SMP-safe)
 * ========================================================================= */

static volatile uint32_t pir_atomic8_locks[16];

static inline volatile uint32_t *pir_atomic8_lock_for(const volatile void *p) {
    uintptr_t h = (uintptr_t)p;
    return &pir_atomic8_locks[(h >> 3u) & 15u];
}

static inline void pir_atomic8_acquire(volatile uint32_t *lk) {
    while (__atomic_exchange_n(lk, 1u, __ATOMIC_ACQUIRE) != 0u) {
    }
}

static inline void pir_atomic8_release(volatile uint32_t *lk) {
    __atomic_store_n(lk, 0u, __ATOMIC_RELEASE);
}

void __pir_atomic_load_8(const volatile uint64_t *p, uint64_t *out) {
    volatile uint32_t *lk = pir_atomic8_lock_for(p);
    pir_atomic8_acquire(lk);
    *out = *p;
    pir_atomic8_release(lk);
}

void __pir_atomic_store_8(volatile uint64_t *p, uint32_t lo, uint32_t hi) {
    volatile uint32_t *lk = pir_atomic8_lock_for(p);
    pir_atomic8_acquire(lk);
    *p = (uint64_t)lo | ((uint64_t)hi << 32u);
    pir_atomic8_release(lk);
}

void __pir_atomic_rmw_8(volatile uint64_t *p, uint64_t *out, uint32_t op, uint32_t lo, uint32_t hi) {
    volatile uint32_t *lk = pir_atomic8_lock_for(p);
    pir_atomic8_acquire(lk);
    uint64_t old = *p;
    uint64_t rhs = (uint64_t)lo | ((uint64_t)hi << 32u);
    uint64_t nv  = old;
    if (op == 0u)      nv = old + rhs;
    else if (op == 1u) nv = old - rhs;
    else if (op == 2u) nv = old & rhs;
    else if (op == 3u) nv = old | rhs;
    else if (op == 4u) nv = old ^ rhs;
    else if (op == 5u) nv = rhs;
    *p = nv;
    pir_atomic8_release(lk);
    *out = old;
}

uint8_t __pir_atomic_cmpxchg_8(volatile uint64_t *p, uint64_t *out,
                               uint32_t elo, uint32_t ehi, uint32_t nlo, uint32_t nhi) {
    volatile uint32_t *lk = pir_atomic8_lock_for(p);
    pir_atomic8_acquire(lk);
    uint64_t old = *p;
    uint64_t exp = (uint64_t)elo | ((uint64_t)ehi << 32u);
    uint64_t des = (uint64_t)nlo | ((uint64_t)nhi << 32u);
    uint8_t ok = 0u;
    if (old == exp) {
        *p = des;
        ok = 1u;
    }
    pir_atomic8_release(lk);
    *out = old;
    return ok;
}

/* =========================================================================
 * Shadow-Stack Exception Unwinder (__pir_exc_head / __pir_unwind_resume)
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
    if (!f) _pir_mips32_exit(132);
    __pir_exc_head = f->prev;
    f->exn = exn;
    __pir_longjmp(f->jb, 1);
}

#define PIR_RT_HAS_SQRT 1
#include "pir_rt_math_a16.h"
