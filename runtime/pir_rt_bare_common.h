/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Shared freestanding C99 bare-metal runtime core for all PIR bare-metal targets.
 *
 * Each runtime/pir_rt_<arch>.c defines its target hooks/feature macros and then
 * includes this header:
 *
 *   Required macros:
 *     PIR_RT_PUTC(ch)           Emit one byte (int/int16_t) to console/UART/semihosting
 *     PIR_RT_EXIT(code)         Exit/halt target with status code
 *
 *   Optional configuration macros:
 *     PIR_RT_INT_IS_I32         16-bit C int targets (AVR/MSP430) where PIR i32 is int32_t
 *     PIR_RT_LONGJMP_VAL_T      Type of 2nd arg to __pir_longjmp (default: int)
 *     PIR_RT_EXC_TLS            Declare __pir_exc_head as __thread
 *     PIR_RT_EXC_JB_BYTES       Size of jmpbuf inside PirExcFrame (default: 384u)
 *     PIR_RT_UNWIND_EXIT_CODE   Exit status on uncaught exception (default: 132)
 *     PIR_RT_ABORT_EXIT_CODE    Exit status for abort() (default: 132)
 *     PIR_RT_ABORT_MSG          Optional string emitted before abort() exits
 *     PIR_RT_EXIT_NO_MASK       Do not mask exit(code) with & 0xFF before PIR_RT_EXIT
 *     PIR_RT_HEAP_ALIGN         Power-of-2 allocation alignment (default: 16u)
 *     PIR_RT_HEAP_HDR_SZ        Header size in bytes (default: 16u)
 *     PIR_RT_HEAP_FREELIST      Enable overflow-safe free-list recycling in malloc/free
 *     PIR_RT_NEED_HI3           Emit 16-bit integer div/rem (__*hi3)
 *     PIR_RT_NEED_SI3           Emit 32-bit integer div/rem (__*si3)
 *     PIR_RT_NEED_DI3           Emit 64-bit integer div/rem (__*di3, __udivmoddi4)
 *     PIR_RT_NEED_MUL32_64      Emit __mulsi3 and __muldi3
 *     PIR_RT_NEED_DI_SHIFTS     Emit endian-aware __ashldi3, __lshrdi3, __ashrdi3
 *     PIR_RT_NEED_FIXDFDI       Emit UB-free __fixunsdfdi, __fixdfdi
 *     PIR_RT_NEED_FLOATDIDF     Emit __fixunssfdi, __fixsfdi, __float*di*f
 *     PIR_RT_NEED_SOFTFP        Emit pure-integer IEEE-754 binary32/binary64 soft-float
 *     PIR_RT_MUL64(a, b)        64x64->64 mul for soft-float (default: (a) * (b))
 *     PIR_RT_MUL32(a, b)        32x32->32 mul helper (default: (a) * (b))
 *     PIR_RT_SOFT_FLOAT         Soft-float ABI (f64 passed as u64 bits in libm/printf)
 *     PIR_RT_NEED_ATOMIC4       Emit 32-bit atomics (__pir_atomic_*_4)
 *     PIR_RT_NEED_ATOMIC8       Emit 64-bit atomics (__pir_atomic_*_8)
 *     PIR_RT_ATOMIC8_SPINLOCK   Use 16-stripe __atomic_exchange_n spinlock for atomic8
 *     PIR_RT_ATOMIC_LOCK(p)     Custom lock/barrier before atomic access
 *     PIR_RT_ATOMIC_UNLOCK()    Custom unlock/barrier after atomic access
 *     PIR_RT_HAS_SQRT           Target provides hardware sqrt/sqrtf
 */

#ifndef PIR_RT_BARE_COMMON_H
#define PIR_RT_BARE_COMMON_H

#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>

#ifdef PIR_RT_INT_IS_I32
typedef int32_t pir_rt_int_t;
#else
typedef int pir_rt_int_t;
#endif

#ifndef PIR_RT_LONGJMP_VAL_T
#define PIR_RT_LONGJMP_VAL_T int
#endif

#ifndef PIR_RT_EXC_JB_BYTES
#define PIR_RT_EXC_JB_BYTES 384u
#endif

#ifndef PIR_RT_UNWIND_EXIT_CODE
#define PIR_RT_UNWIND_EXIT_CODE 132
#endif

#ifndef PIR_RT_ABORT_EXIT_CODE
#define PIR_RT_ABORT_EXIT_CODE 132
#endif

#ifndef PIR_RT_HEAP_ALIGN
#define PIR_RT_HEAP_ALIGN 16u
#endif

#ifndef PIR_RT_HEAP_HDR_SZ
#define PIR_RT_HEAP_HDR_SZ 16u
#endif

#ifndef PIR_RT_MUL64
#define PIR_RT_MUL64(a, b) ((uint64_t)(a) * (uint64_t)(b))
#endif

#ifndef PIR_RT_MUL32
#define PIR_RT_MUL32(a, b) ((uint32_t)(a) * (uint32_t)(b))
#endif

extern void __pir_longjmp(void *jb, PIR_RT_LONGJMP_VAL_T val) __attribute__((noreturn));

/* =========================================================================
 * 1. Integer Division / Remainder (16-bit, 32-bit, 64-bit, 128-bit)
 * ========================================================================= */

#ifdef PIR_RT_NEED_HI3
static void pir_u16_divmod(uint16_t a, uint16_t b, uint16_t *qo, uint16_t *ro) {
    if (b == 0u) { *qo = 0u; *ro = 0u; return; }
    if (a < b) { *qo = 0u; *ro = a; return; }
    uint16_t q = 0u;
    uint16_t bit = 1u;
    while (b < a && (b & UINT16_C(0x8000)) == 0u) {
        b = (uint16_t)(b << 1u);
        bit = (uint16_t)(bit << 1u);
    }
    while (bit != 0u) {
        if (a >= b) {
            a = (uint16_t)(a - b);
            q = (uint16_t)(q | bit);
        }
        b = (uint16_t)(b >> 1u);
        bit = (uint16_t)(bit >> 1u);
    }
    *qo = q; *ro = a;
}

uint16_t __udivhi3(uint16_t a, uint16_t b);
uint16_t __umodhi3(uint16_t a, uint16_t b);
int16_t  __divhi3(int16_t a, int16_t b);
int16_t  __modhi3(int16_t a, int16_t b);

uint16_t __udivhi3(uint16_t a, uint16_t b) { uint16_t q, r; pir_u16_divmod(a, b, &q, &r); return q; }
uint16_t __umodhi3(uint16_t a, uint16_t b) { uint16_t q, r; pir_u16_divmod(a, b, &q, &r); return r; }

int16_t __divhi3(int16_t a, int16_t b) {
    uint8_t neg = 0u;
    uint16_t ua = (uint16_t)a, ub = (uint16_t)b;
    if (a < 0) { neg ^= 1u; ua = (uint16_t)(0u - ua); }
    if (b < 0) { neg ^= 1u; ub = (uint16_t)(0u - ub); }
    uint16_t q, r;
    pir_u16_divmod(ua, ub, &q, &r);
    return neg ? (int16_t)(0u - q) : (int16_t)q;
}

int16_t __modhi3(int16_t a, int16_t b) {
    uint8_t neg = (a < 0) ? 1u : 0u;
    uint16_t ua = (uint16_t)a, ub = (uint16_t)b;
    if (a < 0) ua = (uint16_t)(0u - ua);
    if (b < 0) ub = (uint16_t)(0u - ub);
    uint16_t q, r;
    pir_u16_divmod(ua, ub, &q, &r);
    return neg ? (int16_t)(0u - r) : (int16_t)r;
}
#endif /* PIR_RT_NEED_HI3 */

#if defined(PIR_RT_NEED_SI3) || (defined(PIR_RT_NEED_DI3) && defined(__arm__) && !defined(__ARM_FEATURE_IDIV))
static void pir_u32_divmod(uint32_t a, uint32_t b, uint32_t *qo, uint32_t *ro) {
    if (b == 0u) { *qo = 0u; *ro = 0u; return; }
    if (a < b) { *qo = 0u; *ro = a; return; }
    uint32_t q = 0u;
    uint32_t bit = 1u;
    while (b < a && (b & UINT32_C(0x80000000)) == 0u) {
        b <<= 1u;
        bit <<= 1u;
    }
    while (bit != 0u) {
        if (a >= b) {
            a -= b;
            q |= bit;
        }
        b >>= 1u;
        bit >>= 1u;
    }
    *qo = q; *ro = a;
}
#endif

#ifdef PIR_RT_NEED_SI3

uint32_t __udivsi3(uint32_t a, uint32_t b);
uint32_t __umodsi3(uint32_t a, uint32_t b);
int32_t  __divsi3(int32_t a, int32_t b);
int32_t  __modsi3(int32_t a, int32_t b);

uint32_t __udivsi3(uint32_t a, uint32_t b) { uint32_t q, r; pir_u32_divmod(a, b, &q, &r); return q; }
uint32_t __umodsi3(uint32_t a, uint32_t b) { uint32_t q, r; pir_u32_divmod(a, b, &q, &r); return r; }

int32_t __divsi3(int32_t a, int32_t b) {
    uint8_t neg = 0u;
    uint32_t ua = (uint32_t)a, ub = (uint32_t)b;
    if (a < 0) { neg ^= 1u; ua = 0u - ua; }
    if (b < 0) { neg ^= 1u; ub = 0u - ub; }
    uint32_t q, r;
    pir_u32_divmod(ua, ub, &q, &r);
    return neg ? (int32_t)(0u - q) : (int32_t)q;
}

int32_t __modsi3(int32_t a, int32_t b) {
    uint8_t neg = (a < 0) ? 1u : 0u;
    uint32_t ua = (uint32_t)a, ub = (uint32_t)b;
    if (a < 0) ua = 0u - ua;
    if (b < 0) ub = 0u - ub;
    uint32_t q, r;
    pir_u32_divmod(ua, ub, &q, &r);
    return neg ? (int32_t)(0u - r) : (int32_t)r;
}
#endif /* PIR_RT_NEED_SI3 */

#ifdef PIR_RT_NEED_DI3
static void pir_u64_divmod(uint64_t a, uint64_t b, uint64_t *qo, uint64_t *ro) {
    if (b == 0u) { *qo = 0u; *ro = 0u; return; }
    if (a < b) { *qo = 0u; *ro = a; return; }
    if (((a | b) >> 32u) == 0u) {
#if defined(PIR_RT_NEED_SI3) || (defined(__arm__) && !defined(__ARM_FEATURE_IDIV))
        uint32_t q32 = 0u, r32 = 0u;
        pir_u32_divmod((uint32_t)a, (uint32_t)b, &q32, &r32);
        *qo = (uint64_t)q32;
        *ro = (uint64_t)r32;
#else
        uint32_t a32 = (uint32_t)a, b32 = (uint32_t)b;
        uint32_t q32 = a32 / b32;
        *qo = (uint64_t)q32;
        *ro = (uint64_t)(a32 - PIR_RT_MUL32(q32, b32));
#endif
        return;
    }
    uint64_t q = 0u;
    uint64_t bit = 1u;
    while (b < a && (b & (UINT64_C(1) << 63u)) == 0u) {
        b <<= 1u;
        bit <<= 1u;
    }
    while (bit != 0u) {
        if (a >= b) {
            a -= b;
            q |= bit;
        }
        b >>= 1u;
        bit >>= 1u;
    }
    *qo = q; *ro = a;
}

uint64_t __udivmoddi4(uint64_t a, uint64_t b, uint64_t *rem);
uint64_t __udivdi3(uint64_t a, uint64_t b);
uint64_t __umoddi3(uint64_t a, uint64_t b);
int64_t  __divdi3(int64_t a, int64_t b);
int64_t  __moddi3(int64_t a, int64_t b);

uint64_t __udivmoddi4(uint64_t a, uint64_t b, uint64_t *rem) {
    uint64_t q = 0u, r = 0u;
    pir_u64_divmod(a, b, &q, &r);
    if (rem) *rem = r;
    return q;
}

uint64_t __udivdi3(uint64_t a, uint64_t b) { uint64_t q, r; pir_u64_divmod(a, b, &q, &r); return q; }
uint64_t __umoddi3(uint64_t a, uint64_t b) { uint64_t q, r; pir_u64_divmod(a, b, &q, &r); return r; }

int64_t __divdi3(int64_t a, int64_t b) {
    uint8_t neg = 0u;
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
    if (a < 0) { neg ^= 1u; ua = UINT64_C(0) - ua; }
    if (b < 0) { neg ^= 1u; ub = UINT64_C(0) - ub; }
    uint64_t q, r;
    pir_u64_divmod(ua, ub, &q, &r);
    return neg ? (int64_t)(UINT64_C(0) - q) : (int64_t)q;
}

int64_t __moddi3(int64_t a, int64_t b) {
    uint8_t neg = (a < 0) ? 1u : 0u;
    uint64_t ua = (uint64_t)a, ub = (uint64_t)b;
    if (a < 0) ua = UINT64_C(0) - ua;
    if (b < 0) ub = UINT64_C(0) - ub;
    uint64_t q, r;
    pir_u64_divmod(ua, ub, &q, &r);
    return neg ? (int64_t)(UINT64_C(0) - r) : (int64_t)r;
}
#endif /* PIR_RT_NEED_DI3 */

#ifdef PIR_RT_NEED_MUL32_64
uint32_t __mulsi3(uint32_t a, uint32_t b);
uint64_t __muldi3(uint64_t a, uint64_t b);

uint32_t __mulsi3(uint32_t a, uint32_t b) {
    uint32_t res = 0u;
    while (b != 0u) {
        if (b & 1u) res += a;
        a <<= 1u;
        b >>= 1u;
    }
    return res;
}

uint64_t __muldi3(uint64_t a, uint64_t b) {
    uint64_t res = 0u;
    while (b != 0u) {
        if (b & 1u) res += a;
        a <<= 1u;
        b >>= 1u;
    }
    return res;
}
#endif /* PIR_RT_NEED_MUL32_64 */

/* Endian-aware 64-bit word split for shifts and FP<->i64 helpers */
#if defined(PIR_RT_NEED_DI_SHIFTS) || defined(PIR_RT_NEED_FIXDFDI) || defined(PIR_RT_NEED_FLOATDIDF)
typedef union {
    uint64_t u64;
    struct {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
        uint32_t hi, lo;
#else
        uint32_t lo, hi;
#endif
    } w;
} PirU64Split;
#endif

#ifdef PIR_RT_NEED_DI_SHIFTS
uint64_t __ashldi3(uint64_t a, int b);
uint64_t __lshrdi3(uint64_t a, int b);
int64_t  __ashrdi3(int64_t a, int b);

uint64_t __ashldi3(uint64_t a, int b) {
    unsigned s = (unsigned)b & 63u;
    if (s == 0u) return a;
    PirU64Split x, r;
    x.u64 = a;
    if (s >= 32u) {
        r.w.hi = x.w.lo << (s - 32u);
        r.w.lo = 0u;
    } else {
        r.w.hi = (x.w.hi << s) | (x.w.lo >> (32u - s));
        r.w.lo = x.w.lo << s;
    }
    return r.u64;
}

uint64_t __lshrdi3(uint64_t a, int b) {
    unsigned s = (unsigned)b & 63u;
    if (s == 0u) return a;
    PirU64Split x, r;
    x.u64 = a;
    if (s >= 32u) {
        r.w.lo = x.w.hi >> (s - 32u);
        r.w.hi = 0u;
    } else {
        r.w.lo = (x.w.lo >> s) | (x.w.hi << (32u - s));
        r.w.hi = x.w.hi >> s;
    }
    return r.u64;
}

int64_t __ashrdi3(int64_t a, int b) {
    unsigned s = (unsigned)b & 63u;
    if (s == 0u) return a;
    PirU64Split x, r;
    x.u64 = (uint64_t)a;
    int32_t hi_s = (int32_t)x.w.hi;
    if (s >= 32u) {
        r.w.lo = (uint32_t)(hi_s >> (s - 32u));
        r.w.hi = (uint32_t)(hi_s >> 31);
    } else {
        r.w.lo = (x.w.lo >> s) | (x.w.hi << (32u - s));
        r.w.hi = (uint32_t)(hi_s >> s);
    }
    return (int64_t)r.u64;
}
#endif /* PIR_RT_NEED_DI_SHIFTS */

#ifdef PIR_RT_NEED_FIXDFDI
uint64_t __fixunsdfdi(double a);
int64_t  __fixdfdi(double a);

uint64_t __fixunsdfdi(double a) {
    if (a != a || a <= 0.0) return 0u;
    if (a >= 18446744073709551616.0) return UINT64_MAX;
    const double two32 = 4294967296.0;
    uint32_t hi = (uint32_t)(a * (1.0 / two32));
    double rem = a - (double)hi * two32;
    uint32_t lo = (rem >= 0.0) ? (uint32_t)rem : 0u;
    PirU64Split r;
    r.w.hi = hi;
    r.w.lo = lo;
    return r.u64;
}

int64_t __fixdfdi(double a) {
    if (a != a) return 0;
    if (a <= -9223372036854775808.0) return INT64_MIN;
    if (a >= 9223372036854775808.0) return INT64_MAX;
    if (a < 0.0) return (int64_t)(UINT64_C(0) - __fixunsdfdi(-a));
    return (int64_t)__fixunsdfdi(a);
}
#endif /* PIR_RT_NEED_FIXDFDI */

#ifdef PIR_RT_NEED_FLOATDIDF
uint64_t __fixunssfdi(float x);
int64_t  __fixsfdi(float x);
double   __floatundidf(uint64_t u);
double   __floatdidf(int64_t s);
float    __floatundisf(uint64_t u);
float    __floatdisf(int64_t s);

uint64_t __fixunssfdi(float x) { return __fixunsdfdi((double)x); }
int64_t  __fixsfdi(float x)    { return __fixdfdi((double)x); }

double __floatundidf(uint64_t u) {
    PirU64Split x;
    x.u64 = u;
    return (double)x.w.hi * 4294967296.0 + (double)x.w.lo;
}

double __floatdidf(int64_t s) {
    if (s < 0) return -__floatundidf(UINT64_C(0) - (uint64_t)s);
    return __floatundidf((uint64_t)s);
}

static float pir_u64_to_f32_exact(uint64_t u, uint32_t sign) {
    union { uint32_t u; float f; } cvt;
    if (u == 0u) {
        cvt.u = sign << 31u;
        return cvt.f;
    }
    uint32_t msb = 0u;
    uint64_t t = u;
    if (t >> 32u) { msb += 32u; t >>= 32u; }
    if (t >> 16u) { msb += 16u; t >>= 16u; }
    if (t >> 8u)  { msb += 8u;  t >>= 8u;  }
    if (t >> 4u)  { msb += 4u;  t >>= 4u;  }
    if (t >> 2u)  { msb += 2u;  t >>= 2u;  }
    if (t >> 1u)  { msb += 1u; }
    uint32_t exp = 127u + msb;
    uint32_t mant;
    if (msb <= 23u) {
        mant = (uint32_t)(u << (23u - msb));
    } else {
        uint32_t sh = msb - 23u;
        mant = (uint32_t)(u >> sh);
        uint64_t rem = u & ((UINT64_C(1) << sh) - 1u);
        uint64_t half = UINT64_C(1) << (sh - 1u);
        if (rem > half || (rem == half && (mant & 1u) != 0u)) {
            mant++;
            if (mant == (UINT32_C(1) << 24u)) {
                mant >>= 1u;
                exp++;
            }
        }
    }
    cvt.u = (sign << 31u) | (exp << 23u) | (mant & UINT32_C(0x007FFFFF));
    return cvt.f;
}

float __floatundisf(uint64_t u) { return pir_u64_to_f32_exact(u, 0u); }
float __floatdisf(int64_t s) {
    if (s < 0) return pir_u64_to_f32_exact(UINT64_C(0) - (uint64_t)s, 1u);
    return pir_u64_to_f32_exact((uint64_t)s, 0u);
}
#endif /* PIR_RT_NEED_FLOATDIDF */

/* Endian-aware 128-bit division/remainder (__pir_*ti3) */
typedef struct {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_BIG_ENDIAN__)
    uint64_t hi;
    uint64_t lo;
#else
    uint64_t lo;
    uint64_t hi;
#endif
} PirU128;

static void pir_u128_neg(PirU128 *v) {
    uint64_t nlo = ~v->lo + 1u;
    uint64_t cy  = (nlo == 0u) ? 1u : 0u;
    v->lo = nlo;
    v->hi = ~v->hi + cy;
}

static void pir_u128_divmod(PirU128 a, PirU128 b, PirU128 *qo, PirU128 *ro) {
    PirU128 q = {0u, 0u}, r = {0u, 0u};
    if (b.hi == 0u && b.lo == 0u) { *qo = q; *ro = r; return; }
    for (int16_t bit = 127; bit >= 0; --bit) {
        r.hi = (r.hi << 1u) | (r.lo >> 63u);
        r.lo <<= 1u;
        uint64_t ab = (bit >= 64) ? ((a.hi >> (uint8_t)(bit - 64)) & 1u)
                                  : ((a.lo >> (uint8_t)bit) & 1u);
        r.lo |= ab;
        if (r.hi > b.hi || (r.hi == b.hi && r.lo >= b.lo)) {
            uint64_t bw = (r.lo < b.lo) ? 1u : 0u;
            r.lo -= b.lo;
            r.hi = r.hi - b.hi - bw;
            if (bit >= 64) q.hi |= (UINT64_C(1) << (uint8_t)(bit - 64));
            else           q.lo |= (UINT64_C(1) << (uint8_t)bit);
        }
    }
    *qo = q; *ro = r;
}

static void pir_ti3_common(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi,
                           uint8_t is_signed, uint8_t want_rem) {
    PirU128 a, b;
    a.lo = alo; a.hi = ahi;
    b.lo = blo; b.hi = bhi;
    uint8_t na = 0u, nb = 0u;
    if (is_signed) {
        if (a.hi >> 63u) { na = 1u; pir_u128_neg(&a); }
        if (b.hi >> 63u) { nb = 1u; pir_u128_neg(&b); }
    }
    PirU128 q, r;
    pir_u128_divmod(a, b, &q, &r);
    PirU128 res = want_rem ? r : q;
    if (is_signed && (want_rem ? na : (na != nb))) pir_u128_neg(&res);
    *out = res;
}

void __pir_divti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi);
void __pir_udivti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi);
void __pir_modti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi);
void __pir_umodti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi);

void __pir_divti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi)  { pir_ti3_common(out, alo, ahi, blo, bhi, 1u, 0u); }
void __pir_udivti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) { pir_ti3_common(out, alo, ahi, blo, bhi, 0u, 0u); }
void __pir_modti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi)  { pir_ti3_common(out, alo, ahi, blo, bhi, 1u, 1u); }
void __pir_umodti3(PirU128 *out, uint64_t alo, uint64_t ahi, uint64_t blo, uint64_t bhi) { pir_ti3_common(out, alo, ahi, blo, bhi, 0u, 1u); }

/* =========================================================================
 * 2. Pure-Integer IEEE-754 Soft-Float (binary32 & binary64, RNE)
 * ========================================================================= */

#ifdef PIR_RT_NEED_SOFTFP
static uint8_t pir_sf_clz32(uint32_t x) {
    uint8_t n = 0u;
    if (x == 0u) return 32u;
    while ((x & UINT32_C(0x80000000)) == 0u) { x <<= 1u; n++; }
    return n;
}

static uint8_t pir_sf_clz64(uint64_t x) {
    uint32_t hi = (uint32_t)(x >> 32u);
    if (hi != 0u) return pir_sf_clz32(hi);
    return (uint8_t)(32u + pir_sf_clz32((uint32_t)x));
}

static uint32_t pir_sf_rshift_sticky32(uint32_t x, uint32_t sh) {
    if (sh == 0u) return x;
    if (sh >= 32u) return x ? 1u : 0u;
    uint32_t lost = x & ((UINT32_C(1) << sh) - 1u);
    return (x >> sh) | (lost ? 1u : 0u);
}

static uint64_t pir_sf_rshift_sticky64(uint64_t x, uint32_t sh) {
    if (sh == 0u) return x;
    if (sh >= 64u) return x ? 1u : 0u;
    uint64_t lost = x & ((UINT64_C(1) << sh) - 1u);
    return (x >> sh) | (lost ? 1u : 0u);
}

static uint32_t pir_pack_sf(uint32_t sign, int32_t exp, uint32_t sig) {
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
        sig = pir_sf_rshift_sticky32(sig, (uint32_t)(1 - exp));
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

static uint64_t pir_pack_df(uint64_t sign, int32_t exp, uint64_t sig) {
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
        sig = pir_sf_rshift_sticky64(sig, (uint32_t)(1 - exp));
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

#ifdef PIR_RT_SOFTFP_HW_F32
typedef float pir_sf_f32_abi_t;
static inline uint32_t pir_sf_f32_to_u32(float f) {
    uint32_t u = 0u;
    __builtin_memcpy(&u, &f, 4u);
    return u;
}
static inline float pir_sf_u32_to_f32(uint32_t u) {
    float f = 0.0f;
    __builtin_memcpy(&f, &u, 4u);
    return f;
}
#else
typedef uint32_t pir_sf_f32_abi_t;
static inline uint32_t pir_sf_f32_to_u32(uint32_t u) { return u; }
static inline uint32_t pir_sf_u32_to_f32(uint32_t u) { return u; }
#endif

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
#ifdef PIR_RT_NEED_GCC_FCMP
int      __eqsf2(uint32_t a, uint32_t b);
int      __nesf2(uint32_t a, uint32_t b);
int      __ltsf2(uint32_t a, uint32_t b);
int      __lesf2(uint32_t a, uint32_t b);
int      __gtsf2(uint32_t a, uint32_t b);
int      __gesf2(uint32_t a, uint32_t b);
int      __unordsf2(uint32_t a, uint32_t b);
int      __eqdf2(uint64_t a, uint64_t b);
int      __nedf2(uint64_t a, uint64_t b);
int      __ltdf2(uint64_t a, uint64_t b);
int      __ledf2(uint64_t a, uint64_t b);
int      __gtdf2(uint64_t a, uint64_t b);
int      __gedf2(uint64_t a, uint64_t b);
int      __unorddf2(uint64_t a, uint64_t b);
#endif
uint64_t __extendsfdf2(pir_sf_f32_abi_t a);
pir_sf_f32_abi_t __truncdfsf2(uint64_t a);
uint32_t __floatsisf(int32_t v);
uint32_t __floatunsisf(uint32_t v);
uint64_t __floatsidf(int32_t v);
uint64_t __floatunsidf(uint32_t v);
pir_sf_f32_abi_t __floatdisf(int64_t v);
pir_sf_f32_abi_t __floatundisf(uint64_t v);
uint64_t __floatdidf(int64_t v);
uint64_t __floatundidf(uint64_t v);
int32_t  __fixsfsi(uint32_t a);
uint32_t __fixunssfsi(uint32_t a);
int32_t  __fixdfsi(uint64_t a);
uint32_t __fixunsdfsi(uint64_t a);
int64_t  __fixsfdi(pir_sf_f32_abi_t a);
uint64_t __fixunssfdi(pir_sf_f32_abi_t a);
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
    sig_b = pir_sf_rshift_sticky32(sig_b, (uint32_t)(exp_a - exp_b));
    if (sa == sb) return pir_pack_sf(sa, exp_a, sig_a + sig_b);
    uint32_t diff = sig_a - sig_b;
    if (diff == 0u) return 0u;
    return pir_pack_sf(sa, exp_a, diff);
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
    uint64_t prod = PIR_RT_MUL64((uint64_t)sig_a, (uint64_t)sig_b);
    int32_t exp = exp_a + exp_b - 127;
    if (prod & (UINT64_C(1) << 47u)) { prod = pir_sf_rshift_sticky64(prod, 21u); exp++; }
    else                             { prod = pir_sf_rshift_sticky64(prod, 20u); }
    return pir_pack_sf(sr, exp, (uint32_t)prod);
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
    return pir_pack_sf(sr, exp, q);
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
    sig_b = pir_sf_rshift_sticky64(sig_b, (uint32_t)(exp_a - exp_b));
    if (sa == sb) return pir_pack_df(sa, exp_a, sig_a + sig_b);
    uint64_t diff = sig_a - sig_b;
    if (diff == 0u) return 0u;
    return pir_pack_df(sa, exp_a, diff);
}

uint64_t __subdf3(uint64_t a, uint64_t b) { return __adddf3(a, b ^ (UINT64_C(1) << 63u)); }

static void pir_u64_mul_wide(uint64_t a, uint64_t b, uint64_t *lo, uint64_t *hi) {
    uint64_t a0 = a & UINT32_MAX, a1 = a >> 32u;
    uint64_t b0 = b & UINT32_MAX, b1 = b >> 32u;
    uint64_t p00 = PIR_RT_MUL64(a0, b0);
    uint64_t p01 = PIR_RT_MUL64(a0, b1);
    uint64_t p10 = PIR_RT_MUL64(a1, b0);
    uint64_t p11 = PIR_RT_MUL64(a1, b1);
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
    pir_u64_mul_wide(sig_a, sig_b, &plo, &phi);
    int32_t exp = exp_a + exp_b - 1023;
    uint64_t sig = 0u;
    if (phi & (UINT64_C(1) << 41u)) {
        sig = (phi << 14u) | (plo >> 50u) | ((plo & ((UINT64_C(1) << 50u) - 1u)) ? 1u : 0u);
        exp++;
    } else {
        sig = (phi << 15u) | (plo >> 49u) | ((plo & ((UINT64_C(1) << 49u) - 1u)) ? 1u : 0u);
    }
    return pir_pack_df(sr, exp, sig);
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
    return pir_pack_df(sr, exp, q);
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

#ifdef PIR_RT_NEED_GCC_FCMP
int __eqsf2(uint32_t a, uint32_t b) { int8_t c = __pir_fcmp_sf(a, b); return (c == 2) ? 1 : (int)c; }
int __nesf2(uint32_t a, uint32_t b) { return __eqsf2(a, b); }
int __ltsf2(uint32_t a, uint32_t b) { return __eqsf2(a, b); }
int __lesf2(uint32_t a, uint32_t b) { return __eqsf2(a, b); }
int __gtsf2(uint32_t a, uint32_t b) { int8_t c = __pir_fcmp_sf(a, b); return (c == 2) ? -1 : (int)c; }
int __gesf2(uint32_t a, uint32_t b) { return __gtsf2(a, b); }
int __unordsf2(uint32_t a, uint32_t b) { return (__pir_fcmp_sf(a, b) == 2) ? 1 : 0; }
int __eqdf2(uint64_t a, uint64_t b) { int8_t c = __pir_fcmp_df(a, b); return (c == 2) ? 1 : (int)c; }
int __nedf2(uint64_t a, uint64_t b) { return __eqdf2(a, b); }
int __ltdf2(uint64_t a, uint64_t b) { return __eqdf2(a, b); }
int __ledf2(uint64_t a, uint64_t b) { return __eqdf2(a, b); }
int __gtdf2(uint64_t a, uint64_t b) { int8_t c = __pir_fcmp_df(a, b); return (c == 2) ? -1 : (int)c; }
int __gedf2(uint64_t a, uint64_t b) { return __gtdf2(a, b); }
int __unorddf2(uint64_t a, uint64_t b) { return (__pir_fcmp_df(a, b) == 2) ? 1 : 0; }
#endif

uint64_t __extendsfdf2(pir_sf_f32_abi_t af) {
    uint32_t a = pir_sf_f32_to_u32(af);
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
        while ((ma & UINT32_C(0x800000)) == 0u) { ma <<= 1u; exp--; }
        return (sign << 63u) | ((uint64_t)exp << 52u) | ((uint64_t)(ma & UINT32_C(0x7FFFFF)) << 29u);
    }
    uint64_t exp64 = (uint64_t)(ea + 896u);
    return (sign << 63u) | (exp64 << 52u) | ((uint64_t)ma << 29u);
}

pir_sf_f32_abi_t __truncdfsf2(uint64_t a) {
    uint32_t sign = (uint32_t)(a >> 63u);
    uint32_t ea = (uint32_t)((a >> 52u) & 0x7FFu);
    uint64_t ma = a & UINT64_C(0x000FFFFFFFFFFFFF);
    if (ea == 2047u) {
        if (ma != 0u) return pir_sf_u32_to_f32(UINT32_C(0x7FC00000));
        return pir_sf_u32_to_f32((sign << 31u) | UINT32_C(0x7F800000));
    }
    if (ea == 0u) return pir_sf_u32_to_f32(sign << 31u);
    int32_t exp = (int32_t)ea - 1023 + 127;
    uint64_t sig64 = ma | (UINT64_C(1) << 52u);
    uint32_t sig = (uint32_t)pir_sf_rshift_sticky64(sig64, 26u);
    return pir_sf_u32_to_f32(pir_pack_sf(sign, exp, sig));
}

uint32_t __floatunsisf(uint32_t v) {
    if (v == 0u) return 0u;
    uint8_t lz = pir_sf_clz32(v);
    int32_t exp = 127 + (31 - (int32_t)lz);
    return pir_pack_sf(0u, exp, pir_sf_rshift_sticky32(v << lz, 5u));
}

uint32_t __floatsisf(int32_t v) {
    if (v < 0) return __floatunsisf(0u - (uint32_t)v) | UINT32_C(0x80000000);
    return __floatunsisf((uint32_t)v);
}

uint64_t __floatunsidf(uint32_t v) {
    if (v == 0u) return 0u;
    uint8_t lz = pir_sf_clz32(v);
    int32_t exp = 1023 + (31 - (int32_t)lz);
    return pir_pack_df(0u, exp, (uint64_t)(v << lz) << 24u);
}

uint64_t __floatsidf(int32_t v) {
    if (v < 0) return __floatunsidf(0u - (uint32_t)v) | (UINT64_C(1) << 63u);
    return __floatunsidf((uint32_t)v);
}

pir_sf_f32_abi_t __floatundisf(uint64_t v) {
    if (v == 0u) return pir_sf_u32_to_f32(0u);
    uint8_t lz = pir_sf_clz64(v);
    int32_t exp = 127 + (63 - (int32_t)lz);
    return pir_sf_u32_to_f32(pir_pack_sf(0u, exp, (uint32_t)pir_sf_rshift_sticky64(v << lz, 37u)));
}

pir_sf_f32_abi_t __floatdisf(int64_t v) {
    if (v < 0) return pir_sf_u32_to_f32(pir_sf_f32_to_u32(__floatundisf(UINT64_C(0) - (uint64_t)v)) | UINT32_C(0x80000000));
    return __floatundisf((uint64_t)v);
}

uint64_t __floatundidf(uint64_t v) {
    if (v == 0u) return 0u;
    uint8_t lz = pir_sf_clz64(v);
    int32_t exp = 1023 + (63 - (int32_t)lz);
    return pir_pack_df(0u, exp, pir_sf_rshift_sticky64(v << lz, 8u));
}

uint64_t __floatdidf(int64_t v) {
    if (v < 0) return __floatundidf(UINT64_C(0) - (uint64_t)v) | (UINT64_C(1) << 63u);
    return __floatundidf((uint64_t)v);
}

static uint64_t pir_sf_to_u64_trunc(uint32_t a, uint8_t *out_neg) {
    *out_neg = (uint8_t)(a >> 31u);
    uint32_t ea = (a >> 23u) & 0xFFu;
    uint32_t ma = a & UINT32_C(0x7FFFFF);
    if (ea < 127u) return 0u;
    int32_t exp = (int32_t)ea - 127;
    if (exp >= 64) return UINT64_MAX;
    uint64_t sig = (uint64_t)(ma | UINT32_C(0x800000));
    return (exp >= 23) ? (sig << (uint32_t)(exp - 23)) : (sig >> (uint32_t)(23 - exp));
}

static uint64_t pir_df_to_u64_trunc(uint64_t a, uint8_t *out_neg) {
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
    uint64_t m = pir_sf_to_u64_trunc(a, &neg);
    return neg ? 0u : ((m > UINT32_MAX) ? UINT32_MAX : (uint32_t)m);
}

int32_t __fixsfsi(uint32_t a) {
    uint8_t neg = 0u;
    if ((a & UINT32_C(0x7FFFFFFF)) > UINT32_C(0x7F800000)) return 0;
    uint64_t m = pir_sf_to_u64_trunc(a, &neg);
    if (neg) return (m >= UINT64_C(0x80000000)) ? INT32_MIN : (int32_t)(0u - (uint32_t)m);
    return (m >= UINT64_C(0x7FFFFFFF)) ? INT32_MAX : (int32_t)m;
}

uint32_t __fixunsdfsi(uint64_t a) {
    uint8_t neg = 0u;
    if ((a & UINT64_C(0x7FFFFFFFFFFFFFFF)) > UINT64_C(0x7FF0000000000000)) return 0u;
    uint64_t m = pir_df_to_u64_trunc(a, &neg);
    return neg ? 0u : ((m > UINT32_MAX) ? UINT32_MAX : (uint32_t)m);
}

int32_t __fixdfsi(uint64_t a) {
    uint8_t neg = 0u;
    if ((a & UINT64_C(0x7FFFFFFFFFFFFFFF)) > UINT64_C(0x7FF0000000000000)) return 0;
    uint64_t m = pir_df_to_u64_trunc(a, &neg);
    if (neg) return (m >= UINT64_C(0x80000000)) ? INT32_MIN : (int32_t)(0u - (uint32_t)m);
    return (m >= UINT64_C(0x7FFFFFFF)) ? INT32_MAX : (int32_t)m;
}

uint64_t __fixunssfdi(pir_sf_f32_abi_t af) {
    uint32_t a = pir_sf_f32_to_u32(af);
    uint8_t neg = 0u;
    if ((a & UINT32_C(0x7FFFFFFF)) > UINT32_C(0x7F800000)) return 0u;
    uint64_t m = pir_sf_to_u64_trunc(a, &neg);
    return neg ? 0u : m;
}

int64_t __fixsfdi(pir_sf_f32_abi_t af) {
    uint32_t a = pir_sf_f32_to_u32(af);
    uint8_t neg = 0u;
    if ((a & UINT32_C(0x7FFFFFFF)) > UINT32_C(0x7F800000)) return 0;
    uint64_t m = pir_sf_to_u64_trunc(a, &neg);
    if (neg) return (m >= (UINT64_C(1) << 63u)) ? INT64_MIN : (int64_t)(UINT64_C(0) - m);
    return (m >= UINT64_C(0x7FFFFFFFFFFFFFFF)) ? INT64_MAX : (int64_t)m;
}

uint64_t __fixunsdfdi(uint64_t a) {
    uint8_t neg = 0u;
    if ((a & UINT64_C(0x7FFFFFFFFFFFFFFF)) > UINT64_C(0x7FF0000000000000)) return 0u;
    uint64_t m = pir_df_to_u64_trunc(a, &neg);
    return neg ? 0u : m;
}

int64_t __fixdfdi(uint64_t a) {
    uint8_t neg = 0u;
    if ((a & UINT64_C(0x7FFFFFFFFFFFFFFF)) > UINT64_C(0x7FF0000000000000)) return 0;
    uint64_t m = pir_df_to_u64_trunc(a, &neg);
    if (neg) return (m >= (UINT64_C(1) << 63u)) ? INT64_MIN : (int64_t)(UINT64_C(0) - m);
    return (m >= UINT64_C(0x7FFFFFFFFFFFFFFF)) ? INT64_MAX : (int64_t)m;
}
#endif /* PIR_RT_NEED_SOFTFP */

/* =========================================================================
 * 3. Software / Interrupt-Masked Atomics (__pir_atomic_*_{4,8})
 * ========================================================================= */

#if defined(PIR_RT_NEED_ATOMIC8) || defined(PIR_RT_NEED_ATOMIC4)

#ifdef PIR_RT_ATOMIC8_SPINLOCK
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

#define PIR_RT_ATOMIC_LOCK(p)   volatile uint32_t *pir_at_lk_ = pir_atomic8_lock_for(p); pir_atomic8_acquire(pir_at_lk_)
#define PIR_RT_ATOMIC_UNLOCK()  pir_atomic8_release(pir_at_lk_)
#endif /* PIR_RT_ATOMIC8_SPINLOCK */

#ifndef PIR_RT_ATOMIC_LOCK
#define PIR_RT_ATOMIC_LOCK(p)   ((void)(p))
#endif
#ifndef PIR_RT_ATOMIC_UNLOCK
#define PIR_RT_ATOMIC_UNLOCK()  ((void)0)
#endif

#ifdef PIR_RT_NEED_ATOMIC4
void    __pir_atomic_load_4(const volatile uint32_t *p, uint32_t *out);
void    __pir_atomic_store_4(volatile uint32_t *p, uint16_t lo, uint16_t hi);
void    __pir_atomic_rmw_4(volatile uint32_t *p, uint32_t *out, uint16_t op, uint16_t lo, uint16_t hi);
uint8_t __pir_atomic_cmpxchg_4(volatile uint32_t *p, uint32_t *out,
                               uint16_t elo, uint16_t ehi, uint16_t nlo, uint16_t nhi);

void __pir_atomic_load_4(const volatile uint32_t *p, uint32_t *out) {
    PIR_RT_ATOMIC_LOCK(p);
    uint32_t v = *p;
    PIR_RT_ATOMIC_UNLOCK();
    *out = v;
}

void __pir_atomic_store_4(volatile uint32_t *p, uint16_t lo, uint16_t hi) {
    uint32_t v = (uint32_t)lo | ((uint32_t)hi << 16u);
    PIR_RT_ATOMIC_LOCK(p);
    *p = v;
    PIR_RT_ATOMIC_UNLOCK();
}

void __pir_atomic_rmw_4(volatile uint32_t *p, uint32_t *out, uint16_t op, uint16_t lo, uint16_t hi) {
    uint32_t rhs = (uint32_t)lo | ((uint32_t)hi << 16u);
    PIR_RT_ATOMIC_LOCK(p);
    uint32_t old = *p;
    uint32_t nv  = old;
    if (op == 0u)      nv = old + rhs;
    else if (op == 1u) nv = old - rhs;
    else if (op == 2u) nv = old & rhs;
    else if (op == 3u) nv = old | rhs;
    else if (op == 4u) nv = old ^ rhs;
    else if (op == 5u) nv = rhs;
    *p = nv;
    PIR_RT_ATOMIC_UNLOCK();
    *out = old;
}

uint8_t __pir_atomic_cmpxchg_4(volatile uint32_t *p, uint32_t *out,
                               uint16_t elo, uint16_t ehi, uint16_t nlo, uint16_t nhi) {
    uint32_t exp = (uint32_t)elo | ((uint32_t)ehi << 16u);
    uint32_t des = (uint32_t)nlo | ((uint32_t)nhi << 16u);
    PIR_RT_ATOMIC_LOCK(p);
    uint32_t old = *p;
    uint8_t ok = 0u;
    if (old == exp) { *p = des; ok = 1u; }
    PIR_RT_ATOMIC_UNLOCK();
    *out = old;
    return ok;
}
#endif /* PIR_RT_NEED_ATOMIC4 */

#ifdef PIR_RT_NEED_ATOMIC8
void    __pir_atomic_load_8(const volatile uint64_t *p, uint64_t *out);
void    __pir_atomic_store_8(volatile uint64_t *p, uint32_t lo, uint32_t hi);
void    __pir_atomic_rmw_8(volatile uint64_t *p, uint64_t *out, uint32_t op, uint32_t lo, uint32_t hi);
uint8_t __pir_atomic_cmpxchg_8(volatile uint64_t *p, uint64_t *out,
                               uint32_t elo, uint32_t ehi, uint32_t nlo, uint32_t nhi);

void __pir_atomic_load_8(const volatile uint64_t *p, uint64_t *out) {
    PIR_RT_ATOMIC_LOCK(p);
    uint64_t v = *p;
    PIR_RT_ATOMIC_UNLOCK();
    *out = v;
}

void __pir_atomic_store_8(volatile uint64_t *p, uint32_t lo, uint32_t hi) {
    uint64_t v = (uint64_t)lo | ((uint64_t)hi << 32u);
    PIR_RT_ATOMIC_LOCK(p);
    *p = v;
    PIR_RT_ATOMIC_UNLOCK();
}

void __pir_atomic_rmw_8(volatile uint64_t *p, uint64_t *out, uint32_t op, uint32_t lo, uint32_t hi) {
    uint64_t rhs = (uint64_t)lo | ((uint64_t)hi << 32u);
    PIR_RT_ATOMIC_LOCK(p);
    uint64_t old = *p;
    uint64_t nv  = old;
    if (op == 0u)      nv = old + rhs;
    else if (op == 1u) nv = old - rhs;
    else if (op == 2u) nv = old & rhs;
    else if (op == 3u) nv = old | rhs;
    else if (op == 4u) nv = old ^ rhs;
    else if (op == 5u) nv = rhs;
    *p = nv;
    PIR_RT_ATOMIC_UNLOCK();
    *out = old;
}

uint8_t __pir_atomic_cmpxchg_8(volatile uint64_t *p, uint64_t *out,
                               uint32_t elo, uint32_t ehi, uint32_t nlo, uint32_t nhi) {
    uint64_t exp = (uint64_t)elo | ((uint64_t)ehi << 32u);
    uint64_t des = (uint64_t)nlo | ((uint64_t)nhi << 32u);
    PIR_RT_ATOMIC_LOCK(p);
    uint64_t old = *p;
    uint8_t ok = 0u;
    if (old == exp) { *p = des; ok = 1u; }
    PIR_RT_ATOMIC_UNLOCK();
    *out = old;
    return ok;
}
#endif /* PIR_RT_NEED_ATOMIC8 */

#endif /* PIR_RT_NEED_ATOMIC8 || PIR_RT_NEED_ATOMIC4 */

/* =========================================================================
 * 4. Shadow-Stack Exception Unwinder
 * ========================================================================= */

typedef struct PirExcFrame {
    struct PirExcFrame *prev;
    void               *exn;
    uint8_t             jb[PIR_RT_EXC_JB_BYTES];
} PirExcFrame;

#ifdef PIR_RT_EXC_TLS
__attribute__((weak)) __thread PirExcFrame *__pir_exc_head = NULL;
#else
__attribute__((weak)) PirExcFrame *__pir_exc_head = NULL;
#endif

void __pir_unwind_resume(void *exn) __attribute__((noreturn));
void __pir_unwind_resume(void *exn) {
    PirExcFrame *f = __pir_exc_head;
    if (!f) {
        PIR_RT_EXIT(PIR_RT_UNWIND_EXIT_CODE);
    }
    __pir_exc_head = f->prev;
    f->exn = exn;
    __pir_longjmp(f->jb, 1);
}

/* =========================================================================
 * 5. Memory & String Shims (C99-conformant signatures: size_t strlen!)
 * ========================================================================= */

void        *memcpy(void *dst, const void *src, size_t n);
void        *memmove(void *dst, const void *src, size_t n);
void        *memset(void *dst, pir_rt_int_t c, size_t n);
pir_rt_int_t memcmp(const void *a, const void *b, size_t n);
size_t       strlen(const char *s);
pir_rt_int_t strcmp(const char *a, const char *b);
pir_rt_int_t strncmp(const char *a, const char *b, size_t n);
char        *strcpy(char *dst, const char *src);
char        *strncpy(char *dst, const char *src, size_t n);
char        *strchr(const char *s, pir_rt_int_t c);
char        *strstr(const char *hay, const char *ndl);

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

void *memset(void *dst, pir_rt_int_t c, size_t n) {
    uint8_t *d = (uint8_t *)dst;
    uint8_t b = (uint8_t)c;
    size_t i = 0u;
    if (n >= 8u && sizeof(uintptr_t) >= 4u) {
        while (i < n && (((uintptr_t)(d + i)) & 3u) != 0u) {
            d[i++] = b;
        }
        uint32_t w = (uint32_t)b;
        w |= w << 8u;
        w |= w << 16u;
        while (i + 4u <= n) {
            *(uint32_t *)(void *)(d + i) = w;
            i += 4u;
        }
    }
    while (i < n) d[i++] = b;
    return dst;
}

pir_rt_int_t memcmp(const void *a, const void *b, size_t n) {
    const uint8_t *x = (const uint8_t *)a;
    const uint8_t *y = (const uint8_t *)b;
    for (size_t i = 0u; i < n; ++i) {
        if (x[i] != y[i]) return (pir_rt_int_t)x[i] - (pir_rt_int_t)y[i];
    }
    return 0;
}

size_t strlen(const char *s) {
    size_t n = 0u;
    while (s[n]) n++;
    return n;
}

pir_rt_int_t strcmp(const char *a, const char *b) {
    while (*a && *a == *b) { a++; b++; }
    return (pir_rt_int_t)(unsigned char)*a - (pir_rt_int_t)(unsigned char)*b;
}

pir_rt_int_t strncmp(const char *a, const char *b, size_t n) {
    for (size_t i = 0u; i < n; ++i) {
        if (a[i] != b[i] || a[i] == '\0') {
            return (pir_rt_int_t)(unsigned char)a[i] - (pir_rt_int_t)(unsigned char)b[i];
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

char *strchr(const char *s, pir_rt_int_t c) {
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
 * 6. Overflow-Safe Heap Allocator (malloc / calloc / realloc / free)
 * ========================================================================= */

extern uint8_t __heap_start[];
extern uint8_t __heap_end[];
static uint8_t *pir_heap_cur = NULL;

#ifdef PIR_RT_HEAP_FREELIST
typedef struct PirHeapHdr {
    size_t size;
    struct PirHeapHdr *next_free;
} PirHeapHdr;

static PirHeapHdr *pir_free_list = NULL;
#endif

void *malloc(size_t sz);
void *calloc(size_t n, size_t sz);
void *realloc(void *p, size_t sz);
void  free(void *p);

void *malloc(size_t sz) {
    const size_t align  = (size_t)PIR_RT_HEAP_ALIGN;
    const size_t hdr_sz = (size_t)PIR_RT_HEAP_HDR_SZ;

    if (!pir_heap_cur) {
        uintptr_t start = (uintptr_t)__heap_start;
        uintptr_t end   = (uintptr_t)__heap_end;
        uintptr_t rem   = start & (uintptr_t)(align - 1u);
        if (rem != 0u) {
            uintptr_t pad = (uintptr_t)align - rem;
            if (end <= start || (end - start) < pad) return NULL;
            start += pad;
        }
        pir_heap_cur = (uint8_t *)start;
    }

    if (sz == 0u) sz = 1u;
    /* Guard BOTH alignment rounding AND header addition against size_t wraparound. */
    if (sz > (~(size_t)0u) - (hdr_sz + (align - 1u))) return NULL;
    size_t aligned_sz = (sz + (align - 1u)) & ~(size_t)(align - 1u);
    size_t total      = aligned_sz + hdr_sz;

#ifdef PIR_RT_HEAP_FREELIST
    PirHeapHdr **pp = &pir_free_list;
    while (*pp) {
        if ((*pp)->size >= aligned_sz) {
            PirHeapHdr *blk = *pp;
            *pp = blk->next_free;
            blk->next_free = NULL;
            return (uint8_t *)blk + hdr_sz;
        }
        pp = &(*pp)->next_free;
    }
#endif

    if (pir_heap_cur >= __heap_end || (size_t)(__heap_end - pir_heap_cur) < total) {
        return NULL;
    }
#ifdef PIR_RT_HEAP_FREELIST
    PirHeapHdr *hdr = (PirHeapHdr *)pir_heap_cur;
    hdr->size = aligned_sz;
    hdr->next_free = NULL;
#else
    memcpy(pir_heap_cur, &sz, sizeof(size_t));
#endif
    void *res = pir_heap_cur + hdr_sz;
    pir_heap_cur += total;
    return res;
}

static int pir_size_mul_checked(size_t a, size_t b, size_t *out) {
    const unsigned half_bits = (unsigned)(sizeof(size_t) * 4u);
    const size_t half_mask   = ((size_t)1u << half_bits) - 1u;
    size_t ah = a >> half_bits, al = a & half_mask;
    size_t bh = b >> half_bits, bl = b & half_mask;
    if (ah != 0u && bh != 0u) return 0;
    size_t cross = (ah != 0u) ? (ah * bl) : (bh * al);
    if ((cross >> half_bits) != 0u) return 0;
    size_t hi = cross << half_bits;
    size_t lo = al * bl;
    if (hi > (~(size_t)0u) - lo) return 0;
    *out = hi + lo;
    return 1;
}

void *calloc(size_t n, size_t sz) {
    size_t tot = 0u;
    if (!pir_size_mul_checked(n, sz, &tot)) return NULL;
    void *p = malloc(tot);
    if (p) memset(p, 0, tot);
    return p;
}

void free(void *p) {
#ifdef PIR_RT_HEAP_FREELIST
    if (!p) return;
    PirHeapHdr *h = (PirHeapHdr *)((uint8_t *)p - (size_t)PIR_RT_HEAP_HDR_SZ);
    h->next_free = pir_free_list;
    pir_free_list = h;
#else
    (void)p;
#endif
}

void *realloc(void *p, size_t sz) {
    if (sz == 0u) { free(p); return NULL; }
    if (!p) return malloc(sz);
#ifdef PIR_RT_HEAP_FREELIST
    PirHeapHdr *h = (PirHeapHdr *)((uint8_t *)p - (size_t)PIR_RT_HEAP_HDR_SZ);
    size_t old_sz = h->size;
#else
    size_t old_sz = 0u;
    memcpy(&old_sz, (const uint8_t *)p - (size_t)PIR_RT_HEAP_HDR_SZ, sizeof(size_t));
#endif
    if (sz <= old_sz) return p;
    void *np = malloc(sz);
    if (!np) return NULL;
    memcpy(np, p, old_sz);
    free(p);
    return np;
}

/* =========================================================================
 * 7. Safe Freestanding stdio (putchar, puts, vsnprintf, snprintf, printf)
 * ========================================================================= */

pir_rt_int_t putchar(pir_rt_int_t c);
pir_rt_int_t puts(const char *s);
pir_rt_int_t vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap);
pir_rt_int_t snprintf(char *buf, size_t cap, const char *fmt, ...);
pir_rt_int_t printf(const char *fmt, ...);
void         exit(pir_rt_int_t code) __attribute__((noreturn));
void         abort(void) __attribute__((noreturn));

pir_rt_int_t putchar(pir_rt_int_t c) {
    PIR_RT_PUTC((unsigned char)(c & 0xFF));
    return c & 0xFF;
}

pir_rt_int_t puts(const char *s) {
    pir_rt_int_t n = 0;
    if (!s) s = "(null)";
    while (*s) { PIR_RT_PUTC((unsigned char)*s++); n++; }
    PIR_RT_PUTC('\n');
    return n + 1;
}

typedef struct {
    char  *buf;
    size_t cap;
    size_t len;
    int    to_console;
} PirFmtOut;

static void pir_fo_putc(PirFmtOut *o, char ch) {
    if (o->to_console) {
        PIR_RT_PUTC((unsigned char)ch);
    } else if (o->buf && o->len + 1u < o->cap) {
        o->buf[o->len] = ch;
    }
    o->len++;
}

static void pir_fo_puts(PirFmtOut *o, const char *s) {
    if (!s) s = "(null)";
    while (*s) pir_fo_putc(o, *s++);
}

static void pir_fo_int_fmt(PirFmtOut *o, uint64_t v, unsigned base, int upper,
                           int width, char pad, int left_align, char sign) {
    char tmp[32];
    const char *digs = upper ? "0123456789ABCDEF" : "0123456789abcdef";
    int n = 0;
    if (v == 0u) {
        tmp[n++] = '0';
    } else {
        while (v > 0u) {
#ifdef PIR_RT_NEED_DI3
            uint64_t q = 0u, r = 0u;
            pir_u64_divmod(v, (uint64_t)base, &q, &r);
            tmp[n++] = digs[r];
            v = q;
#else
            tmp[n++] = digs[v % base];
            v /= base;
#endif
        }
    }
    int has_sign = (sign != 0) ? 1 : 0;
    int pad_len = (width > n + has_sign) ? (width - (n + has_sign)) : 0;
    if (left_align) {
        if (has_sign) pir_fo_putc(o, sign);
        while (n > 0) pir_fo_putc(o, tmp[--n]);
        for (int i = 0; i < pad_len; ++i) pir_fo_putc(o, ' ');
    } else if (pad == '0') {
        if (has_sign) pir_fo_putc(o, sign);
        for (int i = 0; i < pad_len; ++i) pir_fo_putc(o, '0');
        while (n > 0) pir_fo_putc(o, tmp[--n]);
    } else {
        for (int i = 0; i < pad_len; ++i) pir_fo_putc(o, ' ');
        if (has_sign) pir_fo_putc(o, sign);
        while (n > 0) pir_fo_putc(o, tmp[--n]);
    }
}

static void pir_fo_uint(PirFmtOut *o, uint64_t v, unsigned base, int upper, int width, char pad) {
    pir_fo_int_fmt(o, v, base, upper, width, pad, 0, 0);
}

static void pir_fo_frac_digits(PirFmtOut *o, uint32_t fpart, int prec) {
    if (prec <= 0) return;
    pir_fo_putc(o, '.');
    char fbuf[12];
    for (int i = prec - 1; i >= 0; --i) {
#ifdef PIR_RT_NEED_SI3
        uint32_t q = 0u, r = 0u;
        pir_u32_divmod(fpart, 10u, &q, &r);
        fbuf[i] = (char)('0' + r);
        fpart = q;
#else
        fbuf[i] = (char)('0' + (fpart % 10u));
        fpart /= 10u;
#endif
    }
    for (int i = 0; i < prec; ++i) pir_fo_putc(o, fbuf[i]);
}

static void pir_fo_double_bits(PirFmtOut *o, uint64_t bits, int prec) {
    uint64_t abs_b = bits & UINT64_C(0x7FFFFFFFFFFFFFFF);
    if (abs_b > UINT64_C(0x7FF0000000000000)) {
        pir_fo_puts(o, "nan");
        return;
    }
    if ((bits >> 63u) != 0u) {
        pir_fo_putc(o, '-');
        bits = abs_b;
    }
    if (abs_b == UINT64_C(0x7FF0000000000000)) {
        pir_fo_puts(o, "inf");
        return;
    }
    if (prec < 0) prec = 6;
    if (prec > 9) prec = 9;
    uint32_t iscale = 1u;
    for (int i = 0; i < prec; ++i) iscale = PIR_RT_MUL32(iscale, 10u);

#ifdef PIR_RT_SOFT_FLOAT
    const uint64_t k_1e18 = UINT64_C(0x43ABC16D674EC800); /* 1e18 exact */
    const uint64_t k_1e16 = UINT64_C(0x4341C37937E08000); /* 1e16 exact */
    const uint64_t k_1e8  = UINT64_C(0x4197D78400000000); /* 1e8  exact */
    const uint64_t k_10   = UINT64_C(0x4024000000000000); /* 10.0 exact */
    const uint64_t k_half = UINT64_C(0x3FE0000000000000); /* 0.5  exact */

    int sci_exp = -1;
    if (__pir_fcmp_df(bits, k_1e18) >= 0) {
        sci_exp = 0;
        while (__pir_fcmp_df(bits, k_1e16) >= 0) { bits = __divdf3(bits, k_1e16); sci_exp += 16; }
        while (__pir_fcmp_df(bits, k_1e8)  >= 0) { bits = __divdf3(bits, k_1e8);  sci_exp += 8;  }
        while (__pir_fcmp_df(bits, k_10)   >= 0) { bits = __divdf3(bits, k_10);   sci_exp += 1;  }
    }
    uint64_t ipart = __fixunsdfdi(bits);
    uint64_t frac  = __subdf3(bits, __floatundidf(ipart));
    if ((frac >> 63u) != 0u) frac = 0u;
    uint64_t scaled = __adddf3(__muldf3(frac, __floatunsidf(iscale)), k_half);
    uint32_t fpart  = __fixunsdfsi(scaled);
    if (fpart >= iscale) {
        fpart -= iscale;
        ipart++;
    }
    if (sci_exp >= 0 && ipart >= 10u) {
        ipart = 1u;
        fpart = 0u;
        sci_exp++;
    }
    pir_fo_uint(o, ipart, 10u, 0, 0, ' ');
    pir_fo_frac_digits(o, fpart, prec);
    if (sci_exp >= 0) {
        pir_fo_puts(o, "e+");
        pir_fo_uint(o, (uint64_t)(unsigned)sci_exp, 10u, 0, 2, '0');
    }
#else
    double v;
    memcpy(&v, &bits, 8u);
    int sci_exp = -1;
    if (v >= 1e18) {
        sci_exp = 0;
        while (v >= 1e32) { v /= 1e32; sci_exp += 32; }
        while (v >= 1e16) { v /= 1e16; sci_exp += 16; }
        while (v >= 1e8)  { v /= 1e8;  sci_exp += 8;  }
        while (v >= 10.0) { v /= 10.0; sci_exp += 1;  }
    }
    /* Split into hi/lo uint32_t via exact 2^-32 scaling (no __fixunsdfdi dependency on 32-bit). */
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
    if (sci_exp >= 0 && ipart >= 10u) {
        ipart = 1u;
        fpart = 0u;
        sci_exp++;
    }
    pir_fo_uint(o, ipart, 10u, 0, 0, ' ');
    pir_fo_frac_digits(o, fpart, prec);
    if (sci_exp >= 0) {
        pir_fo_puts(o, "e+");
        pir_fo_uint(o, (uint64_t)(unsigned)sci_exp, 10u, 0, 2, '0');
    }
#endif
}

static pir_rt_int_t pir_rt_vformat(PirFmtOut *o, const char *fmt, va_list ap) {
    while (*fmt) {
        if (*fmt != '%') { pir_fo_putc(o, *fmt++); continue; }
        fmt++;
        if (!*fmt) break;
        if (*fmt == '%') { pir_fo_putc(o, '%'); fmt++; continue; }

        char pad = ' ', pos_sign = 0;
        int left_align = 0;
        int width = 0, prec = -1;
        while (*fmt == '-' || *fmt == '+' || *fmt == ' ' || *fmt == '0' || *fmt == '#') {
            if (*fmt == '-') left_align = 1;
            else if (*fmt == '0') pad = '0';
            else if (*fmt == '+') pos_sign = '+';
            else if (*fmt == ' ' && pos_sign == 0) pos_sign = ' ';
            fmt++;
        }
        if (left_align) pad = ' ';
        if (*fmt == '*') {
            fmt++;
#ifdef PIR_RT_INT_IS_I32
            int32_t wv = va_arg(ap, int32_t);
            const uint32_t max_i = (uint32_t)((~(unsigned int)0u) >> 1u);
            if (wv < 0) {
                left_align = 1;
                pad = ' ';
                uint32_t mag = UINT32_C(0) - (uint32_t)wv;
                width = (mag > max_i) ? (int)max_i : (int)mag;
            } else {
                width = ((uint32_t)wv > max_i) ? (int)max_i : (int)wv;
            }
#else
            int wv = va_arg(ap, int);
            if (wv < 0) {
                left_align = 1;
                pad = ' ';
                unsigned int max_i = (~0u) >> 1u;
                unsigned int mag = 0u - (unsigned int)wv;
                width = (mag > max_i) ? (int)max_i : (int)mag;
            } else {
                width = wv;
            }
#endif
        } else {
            while (*fmt >= '0' && *fmt <= '9') { width = width * 10 + (*fmt++ - '0'); }
        }
        if (*fmt == '.') {
            fmt++;
            if (*fmt == '*') {
                fmt++;
#ifdef PIR_RT_INT_IS_I32
                int32_t pv = va_arg(ap, int32_t);
                const uint32_t max_i = (uint32_t)((~(unsigned int)0u) >> 1u);
                prec = (pv < 0) ? -1 : (((uint32_t)pv > max_i) ? (int)max_i : (int)pv);
#else
                int pv = va_arg(ap, int);
                prec = (pv < 0) ? -1 : pv;
#endif
            } else {
                prec = 0;
                while (*fmt >= '0' && *fmt <= '9') { prec = prec * 10 + (*fmt++ - '0'); }
            }
        }

        int longs = 0, is_h = 0, is_z = 0;
        if (*fmt == 'h') {
            is_h = 1; fmt++;
            if (*fmt == 'h') fmt++;
        } else if (*fmt == 'l') {
            while (*fmt == 'l') { longs++; fmt++; }
        } else if (*fmt == 'z') {
            is_z = 1; fmt++;
        }

        if (!*fmt) break;

        switch (*fmt) {
            case 'd':
            case 'i': {
#ifdef PIR_RT_INT_IS_I32
                int64_t v = (longs >= 2) ? va_arg(ap, int64_t)
                          : (is_h || is_z) ? (int64_t)va_arg(ap, int)
                                           : (int64_t)va_arg(ap, int32_t);
#else
                int is_64 = (longs >= 2) || (longs == 1 && sizeof(long) == 8u) ||
                            (is_z && sizeof(size_t) == 8u);
                int64_t v = is_64 ? va_arg(ap, int64_t) : (int64_t)va_arg(ap, int32_t);
                (void)is_h;
#endif
                if (v < 0) {
                    pir_fo_int_fmt(o, UINT64_C(0) - (uint64_t)v, 10u, 0, width, pad, left_align, '-');
                } else {
                    pir_fo_int_fmt(o, (uint64_t)v, 10u, 0, width, pad, left_align, pos_sign);
                }
                break;
            }
            case 'u': {
#ifdef PIR_RT_INT_IS_I32
                uint64_t v = (longs >= 2) ? va_arg(ap, uint64_t)
                           : (is_h || is_z) ? (uint64_t)va_arg(ap, unsigned int)
                                            : (uint64_t)va_arg(ap, uint32_t);
#else
                int is_64 = (longs >= 2) || (longs == 1 && sizeof(long) == 8u) ||
                            (is_z && sizeof(size_t) == 8u);
                uint64_t v = is_64 ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, uint32_t);
#endif
                pir_fo_int_fmt(o, v, 10u, 0, width, pad, left_align, 0);
                break;
            }
            case 'x':
            case 'X': {
#ifdef PIR_RT_INT_IS_I32
                uint64_t v = (longs >= 2) ? va_arg(ap, uint64_t)
                           : (is_h || is_z) ? (uint64_t)va_arg(ap, unsigned int)
                                            : (uint64_t)va_arg(ap, uint32_t);
#else
                int is_64 = (longs >= 2) || (longs == 1 && sizeof(long) == 8u) ||
                            (is_z && sizeof(size_t) == 8u);
                uint64_t v = is_64 ? va_arg(ap, uint64_t) : (uint64_t)va_arg(ap, uint32_t);
#endif
                pir_fo_int_fmt(o, v, 16u, (*fmt == 'X'), width, pad, left_align, 0);
                break;
            }
            case 'p': {
                uintptr_t pv = (uintptr_t)va_arg(ap, void *);
                pir_fo_puts(o, "0x");
                pir_fo_uint(o, (uint64_t)pv, 16u, 0, 0, '0');
                break;
            }
            case 'c': {
#ifdef PIR_RT_INT_IS_I32
                uint32_t ch = va_arg(ap, uint32_t);
                pir_fo_putc(o, (char)(ch & 0xFFu));
#else
                pir_fo_putc(o, (char)(va_arg(ap, int) & 0xFF));
#endif
                break;
            }
            case 's': {
                const char *str = va_arg(ap, const char *);
                if (!str) str = "(null)";
                size_t slen = 0u;
                if (prec >= 0) {
                    while (slen < (size_t)prec && str[slen] != '\0') slen++;
                } else {
                    while (str[slen] != '\0') slen++;
                }
                int pad_len = (width > 0 && (size_t)width > slen) ? (int)((size_t)width - slen) : 0;
                if (!left_align) {
                    for (int i = 0; i < pad_len; ++i) pir_fo_putc(o, ' ');
                }
                for (size_t i = 0u; i < slen; ++i) pir_fo_putc(o, str[i]);
                if (left_align) {
                    for (int i = 0; i < pad_len; ++i) pir_fo_putc(o, ' ');
                }
                break;
            }
            case 'f':
            case 'F':
            case 'g':
            case 'G': {
#if defined(PIR_RT_INT_IS_I32) && defined(PIR_RT_SOFT_FLOAT)
                uint64_t dbits = va_arg(ap, uint64_t);
#else
                double dv = va_arg(ap, double);
                uint64_t dbits;
                memcpy(&dbits, &dv, 8u);
#endif
                pir_fo_double_bits(o, dbits, prec);
                break;
            }
            default:
                pir_fo_putc(o, '%');
                pir_fo_putc(o, *fmt);
                break;
        }
        fmt++;
    }
    if (!o->to_console && o->buf && o->cap > 0u) {
        size_t pos = (o->len < o->cap) ? o->len : (o->cap - 1u);
        o->buf[pos] = '\0';
    }
    return (pir_rt_int_t)o->len;
}

pir_rt_int_t vsnprintf(char *buf, size_t cap, const char *fmt, va_list ap) {
    PirFmtOut o = { buf, cap, 0u, 0 };
    return pir_rt_vformat(&o, fmt, ap);
}

pir_rt_int_t snprintf(char *buf, size_t cap, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    pir_rt_int_t n = vsnprintf(buf, cap, fmt, ap);
    va_end(ap);
    return n;
}

pir_rt_int_t printf(const char *fmt, ...) {
    PirFmtOut o = { NULL, 0u, 0u, 1 };
    va_list ap;
    va_start(ap, fmt);
    pir_rt_int_t n = pir_rt_vformat(&o, fmt, ap);
    va_end(ap);
    return n;
}

void exit(pir_rt_int_t code) {
#ifdef PIR_RT_EXIT_NO_MASK
    PIR_RT_EXIT(code);
#else
    PIR_RT_EXIT(code & 0xFF);
#endif
}

void abort(void) {
#ifdef PIR_RT_ABORT_MSG
    const char *m = PIR_RT_ABORT_MSG;
    while (*m) PIR_RT_PUTC((unsigned char)*m++);
#endif
    PIR_RT_EXIT(PIR_RT_ABORT_EXIT_CODE);
}

#include "pir_rt_math_a16.h"

#endif /* PIR_RT_BARE_COMMON_H */
