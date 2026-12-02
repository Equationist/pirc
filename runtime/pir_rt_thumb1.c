/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Freestanding C99 runtime helpers for bare-metal ARM Cortex-M0 / M0+ (ARMv6-M Thumb-1):
 *   - 32-bit, 64-bit, 128-bit integer div/rem + ARM EABI __aeabi_{i,u}div{,mod}, __aeabi_l*
 *   - IEEE-754 binary32 & binary64 soft-float (__addsf3..__fixunsdfdi, __pir_fcmp_{sf,df},
 *     and ARM EABI __aeabi_f* / __aeabi_d* aliases for freestanding Clang C interop)
 *   - 64-bit PRIMASK/dmb-sy atomics (__pir_atomic_*_8)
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
 * 32-bit & 64-bit Division / Remainder + ARM RTABI32 Helpers
 * ========================================================================= */

static void u32_divmod(uint32_t a, uint32_t b, uint32_t *q_out, uint32_t *r_out) {
    uint32_t q = 0u, r = 0u;
    if (b == 0u) { *q_out = 0u; *r_out = 0u; return; }
    for (int bit = 31; bit >= 0; --bit) {
        r = (r << 1u) | ((a >> (unsigned)bit) & 1u);
        if (r >= b) {
            r -= b;
            q |= UINT32_C(1) << (unsigned)bit;
        }
    }
    *q_out = q;
    *r_out = r;
}

uint32_t __aeabi_uidiv(uint32_t a, uint32_t b);
int32_t  __aeabi_idiv(int32_t a, int32_t b);
uint64_t __aeabi_uidivmod(uint32_t a, uint32_t b);
int64_t  __aeabi_idivmod(int32_t a, int32_t b);
uint32_t __udivsi3(uint32_t a, uint32_t b);
uint32_t __umodsi3(uint32_t a, uint32_t b);
int32_t  __divsi3(int32_t a, int32_t b);
int32_t  __modsi3(int32_t a, int32_t b);

uint32_t __aeabi_uidiv(uint32_t a, uint32_t b) {
    uint32_t q = 0u, r = 0u;
    u32_divmod(a, b, &q, &r);
    return q;
}

int32_t __aeabi_idiv(int32_t a, int32_t b) {
    int neg = 0;
    uint32_t ua = (uint32_t)a, ub = (uint32_t)b;
    if (a < 0) { neg = !neg; ua = ~ua + 1u; }
    if (b < 0) { neg = !neg; ub = ~ub + 1u; }
    uint32_t q = 0u, r = 0u;
    u32_divmod(ua, ub, &q, &r);
    return neg ? (int32_t)(~q + 1u) : (int32_t)q;
}

uint64_t __aeabi_uidivmod(uint32_t a, uint32_t b) {
    uint32_t q = 0u, r = 0u;
    u32_divmod(a, b, &q, &r);
    return (uint64_t)q | ((uint64_t)r << 32u);
}

int64_t __aeabi_idivmod(int32_t a, int32_t b) {
    int neg_q = 0, neg_r = (a < 0);
    uint32_t ua = (uint32_t)a, ub = (uint32_t)b;
    if (a < 0) { neg_q = !neg_q; ua = ~ua + 1u; }
    if (b < 0) { neg_q = !neg_q; ub = ~ub + 1u; }
    uint32_t q = 0u, r = 0u;
    u32_divmod(ua, ub, &q, &r);
    uint32_t sq = neg_q ? (~q + 1u) : q;
    uint32_t sr = neg_r ? (~r + 1u) : r;
    return (int64_t)((uint64_t)sq | ((uint64_t)sr << 32u));
}

uint32_t __udivsi3(uint32_t a, uint32_t b) { return __aeabi_uidiv(a, b); }
uint32_t __umodsi3(uint32_t a, uint32_t b) {
    uint32_t q = 0u, r = 0u;
    u32_divmod(a, b, &q, &r);
    return r;
}
int32_t __divsi3(int32_t a, int32_t b) { return __aeabi_idiv(a, b); }
int32_t __modsi3(int32_t a, int32_t b) {
    int neg = (a < 0);
    uint32_t ua = (uint32_t)a, ub = (uint32_t)b;
    if (a < 0) ua = ~ua + 1u;
    if (b < 0) ub = ~ub + 1u;
    uint32_t q = 0u, r = 0u;
    u32_divmod(ua, ub, &q, &r);
    return neg ? (int32_t)(~r + 1u) : (int32_t)r;
}

/* 64-bit multiplication & shifts needed by Clang on ARMv6-M */
uint64_t __aeabi_lmul(uint64_t a, uint64_t b);
uint64_t __aeabi_llsl(uint64_t a, int sh);
uint64_t __aeabi_llsr(uint64_t a, int sh);
int64_t  __aeabi_lasr(int64_t a, int sh);

uint64_t __aeabi_lmul(uint64_t a, uint64_t b) {
    uint32_t a0 = (uint32_t)a, a1 = (uint32_t)(a >> 32u);
    uint32_t b0 = (uint32_t)b, b1 = (uint32_t)(b >> 32u);
    uint32_t al = a0 & 0xFFFFu, ah = a0 >> 16u;
    uint32_t bl = b0 & 0xFFFFu, bh = b0 >> 16u;
    uint32_t p0 = al * bl;
    uint32_t p1 = al * bh;
    uint32_t p2 = ah * bl;
    uint32_t p3 = ah * bh;
    uint32_t mid = (p0 >> 16u) + (p1 & 0xFFFFu) + (p2 & 0xFFFFu);
    uint32_t lo = (p0 & 0xFFFFu) | (mid << 16u);
    uint32_t hi = p3 + (p1 >> 16u) + (p2 >> 16u) + (mid >> 16u) + a0 * b1 + a1 * b0;
    return (uint64_t)lo | ((uint64_t)hi << 32u);
}

uint64_t __aeabi_llsl(uint64_t a, int sh) {
    unsigned s = (unsigned)sh & 63u;
    uint32_t lo = (uint32_t)a, hi = (uint32_t)(a >> 32u);
    if (s == 0u) return a;
    if (s >= 32u) return ((uint64_t)(lo << (s - 32u))) << 32u;
    uint32_t nhi = (hi << s) | (lo >> (32u - s));
    uint32_t nlo = lo << s;
    return (uint64_t)nlo | ((uint64_t)nhi << 32u);
}

uint64_t __aeabi_llsr(uint64_t a, int sh) {
    unsigned s = (unsigned)sh & 63u;
    uint32_t lo = (uint32_t)a, hi = (uint32_t)(a >> 32u);
    if (s == 0u) return a;
    if (s >= 32u) return (uint64_t)(hi >> (s - 32u));
    uint32_t nlo = (lo >> s) | (hi << (32u - s));
    uint32_t nhi = hi >> s;
    return (uint64_t)nlo | ((uint64_t)nhi << 32u);
}

int64_t __aeabi_lasr(int64_t a, int sh) {
    unsigned s = (unsigned)sh & 63u;
    uint32_t lo = (uint32_t)(uint64_t)a;
    int32_t  hi = (int32_t)((uint64_t)a >> 32u);
    if (s == 0u) return a;
    if (s >= 32u) {
        uint32_t nlo = (uint32_t)(hi >> (s - 32u));
        uint32_t nhi = (hi < 0) ? 0xFFFFFFFFu : 0u;
        return (int64_t)((uint64_t)nlo | ((uint64_t)nhi << 32u));
    }
    uint32_t nlo = (lo >> s) | ((uint32_t)hi << (32u - s));
    uint32_t nhi = (uint32_t)(hi >> s);
    return (int64_t)((uint64_t)nlo | ((uint64_t)nhi << 32u));
}

static void u64_divmod(uint64_t a, uint64_t b, uint64_t *q_out, uint64_t *r_out) {
    uint64_t q = 0u, r = 0u;
    if (b == 0u) { *q_out = 0u; *r_out = 0u; return; }
    for (int bit = 63; bit >= 0; --bit) {
        r = (r << 1u) | ((a >> (unsigned)bit) & 1u);
        if (r >= b) {
            r -= b;
            q |= UINT64_C(1) << (unsigned)bit;
        }
    }
    *q_out = q;
    *r_out = r;
}

void __pir_t1_uldivmod_out(uint32_t alo, uint32_t ahi, uint32_t blo, uint32_t bhi, uint64_t out[2]);
void __pir_t1_ldivmod_out(uint32_t alo, uint32_t ahi, uint32_t blo, uint32_t bhi, uint64_t out[2]);

void __pir_t1_uldivmod_out(uint32_t alo, uint32_t ahi, uint32_t blo, uint32_t bhi, uint64_t out[2]) {
    uint64_t a = (uint64_t)alo | ((uint64_t)ahi << 32u);
    uint64_t b = (uint64_t)blo | ((uint64_t)bhi << 32u);
    u64_divmod(a, b, &out[0], &out[1]);
}

void __pir_t1_ldivmod_out(uint32_t alo, uint32_t ahi, uint32_t blo, uint32_t bhi, uint64_t out[2]) {
    int64_t sa = (int64_t)((uint64_t)alo | ((uint64_t)ahi << 32u));
    int64_t sb = (int64_t)((uint64_t)blo | ((uint64_t)bhi << 32u));
    int neg_q = 0, neg_r = (sa < 0);
    uint64_t ua = (uint64_t)sa, ub = (uint64_t)sb;
    if (sa < 0) { neg_q = !neg_q; ua = ~ua + 1u; }
    if (sb < 0) { neg_q = !neg_q; ub = ~ub + 1u; }
    uint64_t q = 0u, r = 0u;
    u64_divmod(ua, ub, &q, &r);
    out[0] = neg_q ? (~q + 1u) : q;
    out[1] = neg_r ? (~r + 1u) : r;
}

uint64_t __udivdi3(uint64_t a, uint64_t b);
uint64_t __umoddi3(uint64_t a, uint64_t b);
int64_t  __divdi3(int64_t a, int64_t b);
int64_t  __moddi3(int64_t a, int64_t b);

uint64_t __udivdi3(uint64_t a, uint64_t b) { uint64_t q = 0u, r = 0u; u64_divmod(a, b, &q, &r); return q; }
uint64_t __umoddi3(uint64_t a, uint64_t b) { uint64_t q = 0u, r = 0u; u64_divmod(a, b, &q, &r); return r; }
int64_t  __divdi3(int64_t a, int64_t b) {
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
 * 128-bit Division / Remainder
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
            if (bit >= 64) q.hi |= UINT64_C(1) << (unsigned)(bit - 64);
            else           q.lo |= UINT64_C(1) << (unsigned)bit;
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
 * IEEE-754 Soft-Float (binary32 & binary64 + ARM EABI aliases)
 * ========================================================================= */

static uint8_t clz32(uint32_t x) {
    uint8_t n = 0u;
    if (x == 0u) return 32u;
    while ((x & UINT32_C(0x80000000)) == 0u) { x <<= 1u; n++; }
    return n;
}

static uint8_t clz64(uint64_t x) {
    uint32_t hi = (uint32_t)(x >> 32u);
    if (hi != 0u) return clz32(hi);
    return (uint8_t)(32u + clz32((uint32_t)x));
}

static uint32_t rshift_sticky32(uint32_t x, uint32_t sh) {
    if (sh == 0u) return x;
    if (sh >= 32u) return x ? 1u : 0u;
    uint32_t lost = x & ((UINT32_C(1) << sh) - 1u);
    return (x >> sh) | (lost ? 1u : 0u);
}

static uint64_t rshift_sticky64(uint64_t x, uint32_t sh) {
    if (sh == 0u) return x;
    if (sh >= 64u) return x ? 1u : 0u;
    uint64_t lost = x & ((UINT64_C(1) << sh) - 1u);
    return (x >> sh) | (lost ? 1u : 0u);
}

static uint32_t pack_sf(uint32_t sign, int32_t exp, uint32_t sig) {
    if (sig == 0u) return sign << 31u;
    while (sig >= (UINT32_C(1) << 27u)) {
        uint32_t st = sig & 1u;
        sig = (sig >> 1u) | st;
        exp++;
    }
    while (sig < (UINT32_C(1) << 26u)) {
        sig <<= 1u;
        exp--;
    }
    if (exp <= 0) {
        sig = rshift_sticky32(sig, (uint32_t)(1 - exp));
        exp = 0;
    }
    uint32_t grs = sig & 7u;
    uint32_t mant = sig >> 3u;
    if (grs > 4u || (grs == 4u && (mant & 1u) != 0u)) {
        mant++;
        if (exp == 0 && mant == (UINT32_C(1) << 23u)) exp = 1;
        else if (mant >= (UINT32_C(1) << 24u)) { mant >>= 1u; exp++; }
    }
    if (exp >= 255) return (sign << 31u) | UINT32_C(0x7F800000);
    return (sign << 31u) | ((uint32_t)exp << 23u) | (mant & UINT32_C(0x007FFFFF));
}

static uint64_t pack_df(uint64_t sign, int32_t exp, uint64_t sig) {
    if (sig == 0u) return sign << 63u;
    while (sig >= (UINT64_C(1) << 56u)) {
        uint64_t st = sig & 1u;
        sig = (sig >> 1u) | st;
        exp++;
    }
    while (sig < (UINT64_C(1) << 55u)) {
        sig <<= 1u;
        exp--;
    }
    if (exp <= 0) {
        sig = rshift_sticky64(sig, (uint32_t)(1 - exp));
        exp = 0;
    }
    uint64_t grs = sig & 7u;
    uint64_t mant = sig >> 3u;
    if (grs > 4u || (grs == 4u && (mant & 1u) != 0u)) {
        mant++;
        if (exp == 0 && mant == (UINT64_C(1) << 52u)) exp = 1;
        else if (mant >= (UINT64_C(1) << 53u)) { mant >>= 1u; exp++; }
    }
    if (exp >= 2047) return (sign << 63u) | UINT64_C(0x7FF0000000000000);
    return (sign << 63u) | ((uint64_t)exp << 52u) | (mant & UINT64_C(0x000FFFFFFFFFFFFF));
}

uint32_t __addsf3(uint32_t a, uint32_t b);
uint32_t __subsf3(uint32_t a, uint32_t b);
uint32_t __mulsf3(uint32_t a, uint32_t b);
uint32_t __divsf3(uint32_t a, uint32_t b);
int8_t   __pir_fcmp_sf(uint32_t a, uint32_t b);
uint64_t __adddf3(uint64_t a, uint64_t b);
uint64_t __subdf3(uint64_t a, uint64_t b);
uint64_t __muldf3(uint64_t a, uint64_t b);
uint64_t __divdf3(uint64_t a, uint64_t b);
int8_t   __pir_fcmp_df(uint64_t a, uint64_t b);
uint64_t __extendsfdf2(uint32_t a);
uint32_t __truncdfsf2(uint64_t a);
uint32_t __floatsisf(int32_t v);
uint32_t __floatunsisf(uint32_t v);
uint64_t __floatsidf(int32_t v);
uint64_t __floatunsidf(uint32_t v);
uint32_t __floatdisf(int64_t v);
uint32_t __floatundisf(uint64_t v);
uint64_t __floatdidf(int64_t v);
uint64_t __floatundidf(uint64_t v);
int32_t  __fixsfsi(uint32_t a);
uint32_t __fixunssfsi(uint32_t a);
int32_t  __fixdfsi(uint64_t a);
uint32_t __fixunsdfsi(uint64_t a);
int64_t  __fixsfdi(uint32_t a);
uint64_t __fixunssfdi(uint32_t a);
int64_t  __fixdfdi(uint64_t a);
uint64_t __fixunsdfdi(uint64_t a);

uint32_t __addsf3(uint32_t a, uint32_t b) {
    uint32_t sa = a >> 31u, sb = b >> 31u;
    uint32_t ea = (a >> 23u) & 0xFFu, eb = (b >> 23u) & 0xFFu;
    uint32_t ma = a & UINT32_C(0x7FFFFF), mb = b & UINT32_C(0x7FFFFF);
    if (ea == 255u) {
        if (ma != 0u) return UINT32_C(0x7FC00000);
        if (eb == 255u && mb != 0u) return UINT32_C(0x7FC00000);
        if (eb == 255u && sa != sb) return UINT32_C(0x7FC00000);
        return a;
    }
    if (eb == 255u) return (mb != 0u) ? UINT32_C(0x7FC00000) : b;
    int32_t exp_a = ea ? (int32_t)ea : 1;
    int32_t exp_b = eb ? (int32_t)eb : 1;
    uint32_t sig_a = (ea ? (ma | UINT32_C(0x800000)) : ma) << 3u;
    uint32_t sig_b = (eb ? (mb | UINT32_C(0x800000)) : mb) << 3u;
    if (sig_a == 0u && sig_b == 0u) return (sa & sb) << 31u;
    if (exp_a < exp_b || (exp_a == exp_b && sig_a < sig_b)) {
        uint32_t ts = sa; sa = sb; sb = ts;
        int32_t te = exp_a; exp_a = exp_b; exp_b = te;
        uint32_t tg = sig_a; sig_a = sig_b; sig_b = tg;
    }
    sig_b = rshift_sticky32(sig_b, (uint32_t)(exp_a - exp_b));
    if (sa == sb) return pack_sf(sa, exp_a, sig_a + sig_b);
    uint32_t diff = sig_a - sig_b;
    if (diff == 0u) return 0u;
    return pack_sf(sa, exp_a, diff);
}

uint32_t __subsf3(uint32_t a, uint32_t b) { return __addsf3(a, b ^ UINT32_C(0x80000000)); }

uint32_t __mulsf3(uint32_t a, uint32_t b) {
    uint32_t sr = (a ^ b) >> 31u;
    uint32_t ea = (a >> 23u) & 0xFFu, eb = (b >> 23u) & 0xFFu;
    uint32_t ma = a & UINT32_C(0x7FFFFF), mb = b & UINT32_C(0x7FFFFF);
    if ((ea == 255u && ma != 0u) || (eb == 255u && mb != 0u)) return UINT32_C(0x7FC00000);
    if (ea == 255u || eb == 255u) {
        if ((ea == 0u && ma == 0u) || (eb == 0u && mb == 0u)) return UINT32_C(0x7FC00000);
        return (sr << 31u) | UINT32_C(0x7F800000);
    }
    if ((ea == 0u && ma == 0u) || (eb == 0u && mb == 0u)) return sr << 31u;
    int32_t exp_a = ea ? (int32_t)ea : 1;
    int32_t exp_b = eb ? (int32_t)eb : 1;
    uint32_t sig_a = ea ? (ma | UINT32_C(0x800000)) : ma;
    uint32_t sig_b = eb ? (mb | UINT32_C(0x800000)) : mb;
    while ((sig_a & UINT32_C(0x800000)) == 0u) { sig_a <<= 1u; exp_a--; }
    while ((sig_b & UINT32_C(0x800000)) == 0u) { sig_b <<= 1u; exp_b--; }
    uint64_t prod = __aeabi_lmul((uint64_t)sig_a, (uint64_t)sig_b);
    int32_t exp = exp_a + exp_b - 127;
    if (prod & (UINT64_C(1) << 47u)) { prod = rshift_sticky64(prod, 21u); exp++; }
    else                             { prod = rshift_sticky64(prod, 20u); }
    return pack_sf(sr, exp, (uint32_t)prod);
}

uint32_t __divsf3(uint32_t a, uint32_t b) {
    uint32_t sr = (a ^ b) >> 31u;
    uint32_t ea = (a >> 23u) & 0xFFu, eb = (b >> 23u) & 0xFFu;
    uint32_t ma = a & UINT32_C(0x7FFFFF), mb = b & UINT32_C(0x7FFFFF);
    if ((ea == 255u && ma != 0u) || (eb == 255u && mb != 0u)) return UINT32_C(0x7FC00000);
    if (ea == 255u) {
        if (eb == 255u) return UINT32_C(0x7FC00000);
        return (sr << 31u) | UINT32_C(0x7F800000);
    }
    if (eb == 255u) return sr << 31u;
    if (eb == 0u && mb == 0u) {
        if (ea == 0u && ma == 0u) return UINT32_C(0x7FC00000);
        return (sr << 31u) | UINT32_C(0x7F800000);
    }
    if (ea == 0u && ma == 0u) return sr << 31u;
    int32_t exp_a = ea ? (int32_t)ea : 1;
    int32_t exp_b = eb ? (int32_t)eb : 1;
    uint32_t sig_a = ea ? (ma | UINT32_C(0x800000)) : ma;
    uint32_t sig_b = eb ? (mb | UINT32_C(0x800000)) : mb;
    while ((sig_a & UINT32_C(0x800000)) == 0u) { sig_a <<= 1u; exp_a--; }
    while ((sig_b & UINT32_C(0x800000)) == 0u) { sig_b <<= 1u; exp_b--; }
    int32_t exp = exp_a - exp_b + 127;
    if (sig_a < sig_b) { sig_a <<= 1u; exp--; }
    uint32_t q = 0u, rem = sig_a;
    for (int8_t i = 26; i >= 0; --i) {
        if (rem >= sig_b) { rem -= sig_b; q |= (UINT32_C(1) << (uint8_t)i); }
        rem <<= 1u;
    }
    if (rem != 0u) q |= 1u;
    return pack_sf(sr, exp, q);
}

int8_t __pir_fcmp_sf(uint32_t a, uint32_t b) {
    uint32_t aa = a & UINT32_C(0x7FFFFFFF), ba = b & UINT32_C(0x7FFFFFFF);
    if (aa > UINT32_C(0x7F800000) || ba > UINT32_C(0x7F800000)) return 2;
    if (aa == 0u && ba == 0u) return 0;
    if (a == b) return 0;
    uint32_t sa = a >> 31u, sb = b >> 31u;
    if (sa != sb) return sa ? -1 : 1;
    if (sa) return (aa > ba) ? -1 : 1;
    return (aa < ba) ? -1 : 1;
}

uint64_t __adddf3(uint64_t a, uint64_t b) {
    uint64_t sa = a >> 63u, sb = b >> 63u;
    uint32_t ea = (uint32_t)((a >> 52u) & 0x7FFu), eb = (uint32_t)((b >> 52u) & 0x7FFu);
    uint64_t ma = a & UINT64_C(0x000FFFFFFFFFFFFF), mb = b & UINT64_C(0x000FFFFFFFFFFFFF);
    if (ea == 2047u) {
        if (ma != 0u) return UINT64_C(0x7FF8000000000000);
        if (eb == 2047u && mb != 0u) return UINT64_C(0x7FF8000000000000);
        if (eb == 2047u && sa != sb) return UINT64_C(0x7FF8000000000000);
        return a;
    }
    if (eb == 2047u) return (mb != 0u) ? UINT64_C(0x7FF8000000000000) : b;
    int32_t exp_a = ea ? (int32_t)ea : 1;
    int32_t exp_b = eb ? (int32_t)eb : 1;
    uint64_t sig_a = (ea ? (ma | (UINT64_C(1) << 52u)) : ma) << 3u;
    uint64_t sig_b = (eb ? (mb | (UINT64_C(1) << 52u)) : mb) << 3u;
    if (sig_a == 0u && sig_b == 0u) return (sa & sb) << 63u;
    if (exp_a < exp_b || (exp_a == exp_b && sig_a < sig_b)) {
        uint64_t ts = sa; sa = sb; sb = ts;
        int32_t te = exp_a; exp_a = exp_b; exp_b = te;
        uint64_t tg = sig_a; sig_a = sig_b; sig_b = tg;
    }
    sig_b = rshift_sticky64(sig_b, (uint32_t)(exp_a - exp_b));
    if (sa == sb) return pack_df(sa, exp_a, sig_a + sig_b);
    uint64_t diff = sig_a - sig_b;
    if (diff == 0u) return 0u;
    return pack_df(sa, exp_a, diff);
}

uint64_t __subdf3(uint64_t a, uint64_t b) { return __adddf3(a, b ^ (UINT64_C(1) << 63u)); }

static void u64_mul_wide(uint64_t a, uint64_t b, uint64_t *lo, uint64_t *hi) {
    uint64_t a0 = a & UINT32_MAX, a1 = a >> 32u;
    uint64_t b0 = b & UINT32_MAX, b1 = b >> 32u;
    uint64_t p00 = __aeabi_lmul(a0, b0);
    uint64_t p01 = __aeabi_lmul(a0, b1);
    uint64_t p10 = __aeabi_lmul(a1, b0);
    uint64_t p11 = __aeabi_lmul(a1, b1);
    uint64_t mid = (p00 >> 32u) + (p01 & UINT32_MAX) + (p10 & UINT32_MAX);
    *lo = (p00 & UINT32_MAX) | (mid << 32u);
    *hi = p11 + (p01 >> 32u) + (p10 >> 32u) + (mid >> 32u);
}

uint64_t __muldf3(uint64_t a, uint64_t b) {
    uint64_t sr = (a ^ b) >> 63u;
    uint32_t ea = (uint32_t)((a >> 52u) & 0x7FFu), eb = (uint32_t)((b >> 52u) & 0x7FFu);
    uint64_t ma = a & UINT64_C(0x000FFFFFFFFFFFFF), mb = b & UINT64_C(0x000FFFFFFFFFFFFF);
    if ((ea == 2047u && ma != 0u) || (eb == 2047u && mb != 0u)) return UINT64_C(0x7FF8000000000000);
    if (ea == 2047u || eb == 2047u) {
        if ((ea == 0u && ma == 0u) || (eb == 0u && mb == 0u)) return UINT64_C(0x7FF8000000000000);
        return (sr << 63u) | UINT64_C(0x7FF0000000000000);
    }
    if ((ea == 0u && ma == 0u) || (eb == 0u && mb == 0u)) return sr << 63u;
    int32_t exp_a = ea ? (int32_t)ea : 1;
    int32_t exp_b = eb ? (int32_t)eb : 1;
    uint64_t sig_a = ea ? (ma | (UINT64_C(1) << 52u)) : ma;
    uint64_t sig_b = eb ? (mb | (UINT64_C(1) << 52u)) : mb;
    while ((sig_a & (UINT64_C(1) << 52u)) == 0u) { sig_a <<= 1u; exp_a--; }
    while ((sig_b & (UINT64_C(1) << 52u)) == 0u) { sig_b <<= 1u; exp_b--; }
    uint64_t plo = 0u, phi = 0u;
    u64_mul_wide(sig_a, sig_b, &plo, &phi);
    int32_t exp = exp_a + exp_b - 1023;
    uint64_t sig = 0u;
    if (phi & (UINT64_C(1) << 41u)) {
        sig = (phi << 14u) | (plo >> 50u) | ((plo & ((UINT64_C(1) << 50u) - 1u)) ? 1u : 0u);
        exp++;
    } else {
        sig = (phi << 15u) | (plo >> 49u) | ((plo & ((UINT64_C(1) << 49u) - 1u)) ? 1u : 0u);
    }
    return pack_df(sr, exp, sig);
}

uint64_t __divdf3(uint64_t a, uint64_t b) {
    uint64_t sr = (a ^ b) >> 63u;
    uint32_t ea = (uint32_t)((a >> 52u) & 0x7FFu), eb = (uint32_t)((b >> 52u) & 0x7FFu);
    uint64_t ma = a & UINT64_C(0x000FFFFFFFFFFFFF), mb = b & UINT64_C(0x000FFFFFFFFFFFFF);
    if ((ea == 2047u && ma != 0u) || (eb == 2047u && mb != 0u)) return UINT64_C(0x7FF8000000000000);
    if (ea == 2047u) {
        if (eb == 2047u) return UINT64_C(0x7FF8000000000000);
        return (sr << 63u) | UINT64_C(0x7FF0000000000000);
    }
    if (eb == 2047u) return sr << 63u;
    if (eb == 0u && mb == 0u) {
        if (ea == 0u && ma == 0u) return UINT64_C(0x7FF8000000000000);
        return (sr << 63u) | UINT64_C(0x7FF0000000000000);
    }
    if (ea == 0u && ma == 0u) return sr << 63u;
    int32_t exp_a = ea ? (int32_t)ea : 1;
    int32_t exp_b = eb ? (int32_t)eb : 1;
    uint64_t sig_a = ea ? (ma | (UINT64_C(1) << 52u)) : ma;
    uint64_t sig_b = eb ? (mb | (UINT64_C(1) << 52u)) : mb;
    while ((sig_a & (UINT64_C(1) << 52u)) == 0u) { sig_a <<= 1u; exp_a--; }
    while ((sig_b & (UINT64_C(1) << 52u)) == 0u) { sig_b <<= 1u; exp_b--; }
    int32_t exp = exp_a - exp_b + 1023;
    if (sig_a < sig_b) { sig_a <<= 1u; exp--; }
    uint64_t q = 0u, rem = sig_a;
    for (int8_t i = 55; i >= 0; --i) {
        if (rem >= sig_b) { rem -= sig_b; q |= (UINT64_C(1) << (uint8_t)i); }
        rem <<= 1u;
    }
    if (rem != 0u) q |= 1u;
    return pack_df(sr, exp, q);
}

int8_t __pir_fcmp_df(uint64_t a, uint64_t b) {
    uint64_t aa = a & UINT64_C(0x7FFFFFFFFFFFFFFF), ba = b & UINT64_C(0x7FFFFFFFFFFFFFFF);
    if (aa > UINT64_C(0x7FF0000000000000) || ba > UINT64_C(0x7FF0000000000000)) return 2;
    if (aa == 0u && ba == 0u) return 0;
    if (a == b) return 0;
    uint64_t sa = a >> 63u, sb = b >> 63u;
    if (sa != sb) return sa ? -1 : 1;
    if (sa) return (aa > ba) ? -1 : 1;
    return (aa < ba) ? -1 : 1;
}

uint64_t __extendsfdf2(uint32_t a) {
    uint64_t sign = (uint64_t)(a >> 31u);
    uint32_t ea = (a >> 23u) & 0xFFu;
    uint32_t ma = a & UINT32_C(0x7FFFFF);
    if (ea == 255u) {
        if (ma != 0u) return UINT64_C(0x7FF8000000000000);
        return (sign << 63u) | UINT64_C(0x7FF0000000000000);
    }
    if (ea == 0u) {
        if (ma == 0u) return sign << 63u;
        int32_t exp = 1 - 127 + 1023;
        uint64_t m = (uint64_t)ma;
        while ((m & UINT64_C(0x800000)) == 0u) { m <<= 1u; exp--; }
        return (sign << 63u) | ((uint64_t)exp << 52u) | ((m & UINT64_C(0x7FFFFF)) << 29u);
    }
    uint64_t exp = (uint64_t)(ea + (1023u - 127u));
    return (sign << 63u) | (exp << 52u) | ((uint64_t)ma << 29u);
}

uint32_t __truncdfsf2(uint64_t a) {
    uint32_t sign = (uint32_t)(a >> 63u);
    uint32_t ea = (uint32_t)((a >> 52u) & 0x7FFu);
    uint64_t ma = a & UINT64_C(0x000FFFFFFFFFFFFF);
    if (ea == 2047u) {
        if (ma != 0u) return UINT32_C(0x7FC00000);
        return (sign << 31u) | UINT32_C(0x7F800000);
    }
    if (ea == 0u && ma == 0u) return sign << 31u;
    int32_t exp = (int32_t)ea - 1023 + 127;
    uint64_t sig64 = ea ? (ma | (UINT64_C(1) << 52u)) : ma;
    uint32_t sig = (uint32_t)rshift_sticky64(sig64, 26u);
    return pack_sf(sign, exp, sig);
}

uint32_t __floatunsisf(uint32_t v) {
    if (v == 0u) return 0u;
    uint8_t lz = clz32(v);
    int32_t exp = 127 + (31 - (int32_t)lz);
    return pack_sf(0u, exp, rshift_sticky32(v << lz, 5u));
}

uint32_t __floatsisf(int32_t v) {
    if (v == 0) return 0u;
    if (v < 0) return __floatunsisf(0u - (uint32_t)v) | UINT32_C(0x80000000);
    return __floatunsisf((uint32_t)v);
}

uint64_t __floatunsidf(uint32_t v) {
    if (v == 0u) return 0u;
    uint8_t lz = clz32(v);
    int32_t exp = 1023 + (31 - (int32_t)lz);
    return pack_df(0u, exp, (uint64_t)(v << lz) << 24u);
}

uint64_t __floatsidf(int32_t v) {
    if (v == 0) return 0u;
    if (v < 0) return __floatunsidf(0u - (uint32_t)v) | (UINT64_C(1) << 63u);
    return __floatunsidf((uint32_t)v);
}

uint32_t __floatundisf(uint64_t v) {
    if (v == 0u) return 0u;
    uint8_t lz = clz64(v);
    int32_t exp = 127 + (63 - (int32_t)lz);
    return pack_sf(0u, exp, (uint32_t)rshift_sticky64(v << lz, 37u));
}

uint32_t __floatdisf(int64_t v) {
    if (v == 0) return 0u;
    if (v < 0) return __floatundisf(0u - (uint64_t)v) | UINT32_C(0x80000000);
    return __floatundisf((uint64_t)v);
}

uint64_t __floatundidf(uint64_t v) {
    if (v == 0u) return 0u;
    uint8_t lz = clz64(v);
    int32_t exp = 1023 + (63 - (int32_t)lz);
    return pack_df(0u, exp, rshift_sticky64(v << lz, 8u));
}

uint64_t __floatdidf(int64_t v) {
    if (v == 0) return 0u;
    if (v < 0) return __floatundidf(0u - (uint64_t)v) | (UINT64_C(1) << 63u);
    return __floatundidf((uint64_t)v);
}

static uint64_t sf_to_u64_trunc(uint32_t a, uint8_t *out_neg) {
    *out_neg = (uint8_t)(a >> 31u);
    uint32_t ea = (a >> 23u) & 0xFFu;
    uint32_t ma = a & UINT32_C(0x7FFFFF);
    if (ea < 127u) return 0u;
    int32_t exp = (int32_t)ea - 127;
    if (exp >= 64) return UINT64_MAX;
    uint64_t sig = (uint64_t)(ma | UINT32_C(0x800000));
    return (exp >= 23) ? (sig << (uint32_t)(exp - 23)) : (sig >> (uint32_t)(23 - exp));
}

static uint64_t df_to_u64_trunc(uint64_t a, uint8_t *out_neg) {
    *out_neg = (uint8_t)(a >> 63u);
    uint32_t ea = (uint32_t)((a >> 52u) & 0x7FFu);
    uint64_t ma = a & UINT64_C(0x000FFFFFFFFFFFFF);
    if (ea < 1023u) return 0u;
    int32_t exp = (int32_t)ea - 1023;
    if (exp >= 64) return UINT64_MAX;
    uint64_t sig = ma | (UINT64_C(1) << 52u);
    return (exp >= 52) ? (sig << (uint32_t)(exp - 52)) : (sig >> (uint32_t)(52 - exp));
}

uint32_t __fixunssfsi(uint32_t a) {
    uint8_t neg = 0u;
    if ((a & UINT32_C(0x7FFFFFFF)) > UINT32_C(0x7F800000)) return 0u;
    uint64_t m = sf_to_u64_trunc(a, &neg);
    return neg ? 0u : ((m > UINT32_MAX) ? UINT32_MAX : (uint32_t)m);
}

int32_t __fixsfsi(uint32_t a) {
    uint8_t neg = 0u;
    if ((a & UINT32_C(0x7FFFFFFF)) > UINT32_C(0x7F800000)) return 0;
    uint64_t m = sf_to_u64_trunc(a, &neg);
    if (neg) return (m >= UINT64_C(0x80000000)) ? INT32_MIN : (int32_t)(0u - (uint32_t)m);
    return (m >= UINT64_C(0x7FFFFFFF)) ? INT32_MAX : (int32_t)m;
}

uint32_t __fixunsdfsi(uint64_t a) {
    uint8_t neg = 0u;
    if ((a & UINT64_C(0x7FFFFFFFFFFFFFFF)) > UINT64_C(0x7FF0000000000000)) return 0u;
    uint64_t m = df_to_u64_trunc(a, &neg);
    return neg ? 0u : ((m > UINT32_MAX) ? UINT32_MAX : (uint32_t)m);
}

int32_t __fixdfsi(uint64_t a) {
    uint8_t neg = 0u;
    if ((a & UINT64_C(0x7FFFFFFFFFFFFFFF)) > UINT64_C(0x7FF0000000000000)) return 0;
    uint64_t m = df_to_u64_trunc(a, &neg);
    if (neg) return (m >= UINT64_C(0x80000000)) ? INT32_MIN : (int32_t)(0u - (uint32_t)m);
    return (m >= UINT64_C(0x7FFFFFFF)) ? INT32_MAX : (int32_t)m;
}

uint64_t __fixunssfdi(uint32_t a) {
    uint8_t neg = 0u;
    if ((a & UINT32_C(0x7FFFFFFF)) > UINT32_C(0x7F800000)) return 0u;
    uint64_t m = sf_to_u64_trunc(a, &neg);
    return neg ? 0u : m;
}

int64_t __fixsfdi(uint32_t a) {
    uint8_t neg = 0u;
    if ((a & UINT32_C(0x7FFFFFFF)) > UINT32_C(0x7F800000)) return 0;
    uint64_t m = sf_to_u64_trunc(a, &neg);
    if (neg) return (m >= (UINT64_C(1) << 63u)) ? INT64_MIN : (int64_t)(0u - m);
    return (m >= UINT64_C(0x7FFFFFFFFFFFFFFF)) ? INT64_MAX : (int64_t)m;
}

uint64_t __fixunsdfdi(uint64_t a) {
    uint8_t neg = 0u;
    if ((a & UINT64_C(0x7FFFFFFFFFFFFFFF)) > UINT64_C(0x7FF0000000000000)) return 0u;
    uint64_t m = df_to_u64_trunc(a, &neg);
    return neg ? 0u : m;
}

int64_t __fixdfdi(uint64_t a) {
    uint8_t neg = 0u;
    if ((a & UINT64_C(0x7FFFFFFFFFFFFFFF)) > UINT64_C(0x7FF0000000000000)) return 0;
    uint64_t m = df_to_u64_trunc(a, &neg);
    if (neg) return (m >= (UINT64_C(1) << 63u)) ? INT64_MIN : (int64_t)(0u - m);
    return (m >= UINT64_C(0x7FFFFFFFFFFFFFFF)) ? INT64_MAX : (int64_t)m;
}

/* ARM RTABI32 soft-float aliases used by Clang --target=thumbv6m-none-eabi */
uint32_t __aeabi_fadd(uint32_t a, uint32_t b);
uint32_t __aeabi_fsub(uint32_t a, uint32_t b);
uint32_t __aeabi_frsub(uint32_t a, uint32_t b);
uint32_t __aeabi_fmul(uint32_t a, uint32_t b);
uint32_t __aeabi_fdiv(uint32_t a, uint32_t b);
uint64_t __aeabi_dadd(uint64_t a, uint64_t b);
uint64_t __aeabi_dsub(uint64_t a, uint64_t b);
uint64_t __aeabi_drsub(uint64_t a, uint64_t b);
uint64_t __aeabi_dmul(uint64_t a, uint64_t b);
uint64_t __aeabi_ddiv(uint64_t a, uint64_t b);
uint64_t __aeabi_f2d(uint32_t a);
uint32_t __aeabi_d2f(uint64_t a);
uint32_t __aeabi_i2f(int32_t v);
uint32_t __aeabi_ui2f(uint32_t v);
uint64_t __aeabi_i2d(int32_t v);
uint64_t __aeabi_ui2d(uint32_t v);
uint32_t __aeabi_l2f(int64_t v);
uint32_t __aeabi_ul2f(uint64_t v);
uint64_t __aeabi_l2d(int64_t v);
uint64_t __aeabi_ul2d(uint64_t v);
int32_t  __aeabi_f2iz(uint32_t a);
uint32_t __aeabi_f2uiz(uint32_t a);
int32_t  __aeabi_d2iz(uint64_t a);
uint32_t __aeabi_d2uiz(uint64_t a);
int64_t  __aeabi_f2lz(uint32_t a);
uint64_t __aeabi_f2ulz(uint32_t a);
int64_t  __aeabi_d2lz(uint64_t a);
uint64_t __aeabi_d2ulz(uint64_t a);
int __aeabi_fcmpeq(uint32_t a, uint32_t b);
int __aeabi_fcmplt(uint32_t a, uint32_t b);
int __aeabi_fcmple(uint32_t a, uint32_t b);
int __aeabi_fcmpge(uint32_t a, uint32_t b);
int __aeabi_fcmpgt(uint32_t a, uint32_t b);
int __aeabi_fcmpun(uint32_t a, uint32_t b);
int __aeabi_dcmpeq(uint64_t a, uint64_t b);
int __aeabi_dcmplt(uint64_t a, uint64_t b);
int __aeabi_dcmple(uint64_t a, uint64_t b);
int __aeabi_dcmpge(uint64_t a, uint64_t b);
int __aeabi_dcmpgt(uint64_t a, uint64_t b);
int __aeabi_dcmpun(uint64_t a, uint64_t b);

uint32_t __aeabi_fadd(uint32_t a, uint32_t b)  { return __addsf3(a, b); }
uint32_t __aeabi_fsub(uint32_t a, uint32_t b)  { return __subsf3(a, b); }
uint32_t __aeabi_frsub(uint32_t a, uint32_t b) { return __subsf3(b, a); }
uint32_t __aeabi_fmul(uint32_t a, uint32_t b)  { return __mulsf3(a, b); }
uint32_t __aeabi_fdiv(uint32_t a, uint32_t b)  { return __divsf3(a, b); }
uint64_t __aeabi_dadd(uint64_t a, uint64_t b)  { return __adddf3(a, b); }
uint64_t __aeabi_dsub(uint64_t a, uint64_t b)  { return __subdf3(a, b); }
uint64_t __aeabi_drsub(uint64_t a, uint64_t b) { return __subdf3(b, a); }
uint64_t __aeabi_dmul(uint64_t a, uint64_t b)  { return __muldf3(a, b); }
uint64_t __aeabi_ddiv(uint64_t a, uint64_t b)  { return __divdf3(a, b); }
uint64_t __aeabi_f2d(uint32_t a)               { return __extendsfdf2(a); }
uint32_t __aeabi_d2f(uint64_t a)               { return __truncdfsf2(a); }
uint32_t __aeabi_i2f(int32_t v)                { return __floatsisf(v); }
uint32_t __aeabi_ui2f(uint32_t v)              { return __floatunsisf(v); }
uint64_t __aeabi_i2d(int32_t v)                { return __floatsidf(v); }
uint64_t __aeabi_ui2d(uint32_t v)              { return __floatunsidf(v); }
uint32_t __aeabi_l2f(int64_t v)                { return __floatdisf(v); }
uint32_t __aeabi_ul2f(uint64_t v)              { return __floatundisf(v); }
uint64_t __aeabi_l2d(int64_t v)                { return __floatdidf(v); }
uint64_t __aeabi_ul2d(uint64_t v)              { return __floatundidf(v); }
int32_t  __aeabi_f2iz(uint32_t a)              { return __fixsfsi(a); }
uint32_t __aeabi_f2uiz(uint32_t a)             { return __fixunssfsi(a); }
int32_t  __aeabi_d2iz(uint64_t a)              { return __fixdfsi(a); }
uint32_t __aeabi_d2uiz(uint64_t a)             { return __fixunsdfsi(a); }
int64_t  __aeabi_f2lz(uint32_t a)              { return __fixsfdi(a); }
uint64_t __aeabi_f2ulz(uint32_t a)             { return __fixunssfdi(a); }
int64_t  __aeabi_d2lz(uint64_t a)              { return __fixdfdi(a); }
uint64_t __aeabi_d2ulz(uint64_t a)             { return __fixunsdfdi(a); }
int __aeabi_fcmpeq(uint32_t a, uint32_t b)     { return __pir_fcmp_sf(a, b) == 0; }
int __aeabi_fcmplt(uint32_t a, uint32_t b)     { return __pir_fcmp_sf(a, b) == -1; }
int __aeabi_fcmple(uint32_t a, uint32_t b)     { int8_t c = __pir_fcmp_sf(a, b); return c == -1 || c == 0; }
int __aeabi_fcmpge(uint32_t a, uint32_t b)     { int8_t c = __pir_fcmp_sf(a, b); return c == 1 || c == 0; }
int __aeabi_fcmpgt(uint32_t a, uint32_t b)     { return __pir_fcmp_sf(a, b) == 1; }
int __aeabi_fcmpun(uint32_t a, uint32_t b)     { return __pir_fcmp_sf(a, b) == 2; }
int __aeabi_dcmpeq(uint64_t a, uint64_t b)     { return __pir_fcmp_df(a, b) == 0; }
int __aeabi_dcmplt(uint64_t a, uint64_t b)     { return __pir_fcmp_df(a, b) == -1; }
int __aeabi_dcmple(uint64_t a, uint64_t b)     { int8_t c = __pir_fcmp_df(a, b); return c == -1 || c == 0; }
int __aeabi_dcmpge(uint64_t a, uint64_t b)     { int8_t c = __pir_fcmp_df(a, b); return c == 1 || c == 0; }
int __aeabi_dcmpgt(uint64_t a, uint64_t b)     { return __pir_fcmp_df(a, b) == 1; }
int __aeabi_dcmpun(uint64_t a, uint64_t b)     { return __pir_fcmp_df(a, b) == 2; }

/* =========================================================================
 * 64-bit Cortex-M0 Atomics (PRIMASK interrupt-masked + dmb sy)
 * ========================================================================= */

static inline uint32_t t1_irq_save(void) {
    uint32_t pm;
    __asm__ volatile("mrs %0, primask\n\tcpsid i\n\tdmb sy" : "=r"(pm) :: "memory");
    return pm;
}

static inline void t1_irq_restore(uint32_t pm) {
    __asm__ volatile("dmb sy\n\tmsr primask, %0" :: "r"(pm) : "memory");
}

void    __pir_atomic_load_8(const volatile uint64_t *p, uint64_t *out);
void    __pir_atomic_store_8(volatile uint64_t *p, uint32_t lo, uint32_t hi);
void    __pir_atomic_rmw_8(volatile uint64_t *p, uint64_t *out, uint32_t op, uint32_t lo, uint32_t hi);
uint8_t __pir_atomic_cmpxchg_8(volatile uint64_t *p, uint64_t *out,
                               uint32_t elo, uint32_t ehi, uint32_t nlo, uint32_t nhi);

void __pir_atomic_load_8(const volatile uint64_t *p, uint64_t *out) {
    uint32_t pm = t1_irq_save();
    *out = *p;
    t1_irq_restore(pm);
}

void __pir_atomic_store_8(volatile uint64_t *p, uint32_t lo, uint32_t hi) {
    uint32_t pm = t1_irq_save();
    *p = (uint64_t)lo | ((uint64_t)hi << 32u);
    t1_irq_restore(pm);
}

void __pir_atomic_rmw_8(volatile uint64_t *p, uint64_t *out, uint32_t op, uint32_t lo, uint32_t hi) {
    uint64_t rhs = (uint64_t)lo | ((uint64_t)hi << 32u);
    uint32_t pm = t1_irq_save();
    uint64_t old = *p;
    uint64_t nv = old;
    if (op == 0u)      nv = old + rhs;
    else if (op == 1u) nv = old - rhs;
    else if (op == 2u) nv = old & rhs;
    else if (op == 3u) nv = old | rhs;
    else if (op == 4u) nv = old ^ rhs;
    else if (op == 5u) nv = rhs;
    *p = nv;
    t1_irq_restore(pm);
    *out = old;
}

uint8_t __pir_atomic_cmpxchg_8(volatile uint64_t *p, uint64_t *out,
                               uint32_t elo, uint32_t ehi, uint32_t nlo, uint32_t nhi) {
    uint64_t exp = (uint64_t)elo | ((uint64_t)ehi << 32u);
    uint64_t des = (uint64_t)nlo | ((uint64_t)nhi << 32u);
    uint32_t pm = t1_irq_save();
    uint64_t old = *p;
    uint8_t ok = 0u;
    if (old == exp) { *p = des; ok = 1u; }
    t1_irq_restore(pm);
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
    if (!f) __pir_t2_exit(132);
    __pir_exc_head = f->prev;
    f->exn = exn;
    __pir_longjmp(f->jb, 1);
}

/* =========================================================================
 * Minimal Freestanding C Library Shims
 * ========================================================================= */

void *memcpy(void *dst, const void *src, size_t n);
void *memmove(void *dst, const void *src, size_t n);
void *memset(void *dst, int c, size_t n);
int   memcmp(const void *a, const void *b, size_t n);
uint64_t strlen(const char *s);
void __aeabi_memcpy(void *dst, const void *src, size_t n);
void __aeabi_memcpy4(void *dst, const void *src, size_t n);
void __aeabi_memcpy8(void *dst, const void *src, size_t n);
void __aeabi_memmove(void *dst, const void *src, size_t n);
void __aeabi_memset(void *dst, size_t n, int c);
void __aeabi_memclr(void *dst, size_t n);
void __aeabi_memclr4(void *dst, size_t n);
void __aeabi_memclr8(void *dst, size_t n);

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

void __aeabi_memcpy(void *dst, const void *src, size_t n)  { (void)memcpy(dst, src, n); }
void __aeabi_memcpy4(void *dst, const void *src, size_t n) { (void)memcpy(dst, src, n); }
void __aeabi_memcpy8(void *dst, const void *src, size_t n) { (void)memcpy(dst, src, n); }
void __aeabi_memmove(void *dst, const void *src, size_t n) { (void)memmove(dst, src, n); }
void __aeabi_memset(void *dst, size_t n, int c)            { (void)memset(dst, c, n); }
void __aeabi_memclr(void *dst, size_t n)                   { (void)memset(dst, 0, n); }
void __aeabi_memclr4(void *dst, size_t n)                  { (void)memset(dst, 0, n); }
void __aeabi_memclr8(void *dst, size_t n)                  { (void)memset(dst, 0, n); }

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
    size_t total = ((sz + 7u) & ~(size_t)7u) + 8u;
    if ((size_t)(__heap_end - heap_cur) < total) return NULL;
    size_t *hdr = (size_t *)heap_cur;
    *hdr = sz;
    void *res = heap_cur + 8u;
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
    size_t old_sz = *((size_t *)((uint8_t *)p - 8u));
    void *np = malloc(sz);
    if (!np) return NULL;
    memcpy(np, p, old_sz < sz ? old_sz : sz);
    return np;
}

void free(void *p) { (void)p; }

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
    if (bits.u >> 63u) { __pir_t2_putc('-'); n++; v = -v; }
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
    if (fpart >= iscale) { fpart -= iscale; ipart++; }
    n += print_uint(ipart, 10u, 0);
    if (prec > 0) {
        __pir_t2_putc('.'); n++;
        char fbuf[16];
        for (int i = prec - 1; i >= 0; --i) {
            fbuf[i] = (char)('0' + (fpart % 10u));
            fpart /= 10u;
        }
        for (int i = 0; i < prec; ++i) { __pir_t2_putc((unsigned char)fbuf[i]); n++; }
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
        int is_ll = 0, prec = -1;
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

void exit(int code) { __pir_t2_exit(code & 0xFF); }
void abort(void)    { __pir_t2_exit(132); }

#define PIR_RT_SOFT_FLOAT 1
#include "pir_rt_math_a16.h"
