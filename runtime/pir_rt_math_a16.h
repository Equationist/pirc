/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Shared freestanding 128-bit atomics (__pir_atomic_*_16) and IEEE-754 C99 math
 * helpers (floor, ceil, trunc, round, sqrt, fma + float variants) for bare-metal
 * PIR runtimes (RV32, AVR, etc.).
 *
 * Define PIR_RT_SOFT_FLOAT before including on soft-float targets where PIR
 * lowers f32->i32 and f64->i64 (e.g. AVR, where C double is 32-bit).
 */

#ifndef PIR_RT_MATH_A16_H
#define PIR_RT_MATH_A16_H

static inline uint64_t pir_ieee_trunc64(uint64_t u) {
    int exp = (int)((u >> 52u) & 0x7FFu) - 1023;
    if (exp < 0) return u & UINT64_C(0x8000000000000000);
    if (exp >= 52) return u;
    uint64_t mask = (UINT64_C(1) << (52 - exp)) - 1u;
    return u & ~mask;
}

static inline uint64_t pir_ieee_floor64(uint64_t u) {
    int exp = (int)((u >> 52u) & 0x7FFu) - 1023;
    uint64_t sign = u >> 63u;
    if (exp >= 52) return u;
    if (exp < 0) {
        if ((u & UINT64_C(0x7FFFFFFFFFFFFFFF)) == 0u) return u;
        return sign ? UINT64_C(0xBFF0000000000000) : UINT64_C(0);
    }
    uint64_t unit = UINT64_C(1) << (52 - exp);
    uint64_t mask = unit - 1u;
    if ((u & mask) == 0u) return u;
    uint64_t t = u & ~mask;
    return sign ? (t + unit) : t;
}

static inline uint64_t pir_ieee_ceil64(uint64_t u) {
    int exp = (int)((u >> 52u) & 0x7FFu) - 1023;
    uint64_t sign = u >> 63u;
    if (exp >= 52) return u;
    if (exp < 0) {
        if ((u & UINT64_C(0x7FFFFFFFFFFFFFFF)) == 0u) return u;
        return sign ? UINT64_C(0x8000000000000000) : UINT64_C(0x3FF0000000000000);
    }
    uint64_t unit = UINT64_C(1) << (52 - exp);
    uint64_t mask = unit - 1u;
    if ((u & mask) == 0u) return u;
    uint64_t t = u & ~mask;
    return sign ? t : (t + unit);
}

static inline uint64_t pir_ieee_round64(uint64_t u) {
    int exp = (int)((u >> 52u) & 0x7FFu) - 1023;
    uint64_t sign = u >> 63u;
    if (exp >= 52) return u;
    if (exp < -1) return sign << 63u;
    if (exp == -1) return (sign << 63u) | UINT64_C(0x3FF0000000000000);
    uint64_t unit = UINT64_C(1) << (52 - exp);
    uint64_t half = unit >> 1u;
    uint64_t mask = unit - 1u;
    uint64_t t = u & ~mask;
    return ((u & mask) >= half) ? (t + unit) : t;
}

static inline uint32_t pir_ieee_trunc32(uint32_t u) {
    int exp = (int)((u >> 23u) & 0xFFu) - 127;
    if (exp < 0) return u & UINT32_C(0x80000000);
    if (exp >= 23) return u;
    uint32_t mask = (UINT32_C(1) << (23 - exp)) - 1u;
    return u & ~mask;
}

static inline uint32_t pir_ieee_floor32(uint32_t u) {
    int exp = (int)((u >> 23u) & 0xFFu) - 127;
    uint32_t sign = u >> 31u;
    if (exp >= 23) return u;
    if (exp < 0) {
        if ((u & UINT32_C(0x7FFFFFFF)) == 0u) return u;
        return sign ? UINT32_C(0xBF800000) : UINT32_C(0);
    }
    uint32_t unit = UINT32_C(1) << (23 - exp);
    uint32_t mask = unit - 1u;
    if ((u & mask) == 0u) return u;
    uint32_t t = u & ~mask;
    return sign ? (t + unit) : t;
}

static inline uint32_t pir_ieee_ceil32(uint32_t u) {
    int exp = (int)((u >> 23u) & 0xFFu) - 127;
    uint32_t sign = u >> 31u;
    if (exp >= 23) return u;
    if (exp < 0) {
        if ((u & UINT32_C(0x7FFFFFFF)) == 0u) return u;
        return sign ? UINT32_C(0x80000000) : UINT32_C(0x3F800000);
    }
    uint32_t unit = UINT32_C(1) << (23 - exp);
    uint32_t mask = unit - 1u;
    if ((u & mask) == 0u) return u;
    uint32_t t = u & ~mask;
    return sign ? t : (t + unit);
}

static inline uint32_t pir_ieee_round32(uint32_t u) {
    int exp = (int)((u >> 23u) & 0xFFu) - 127;
    uint32_t sign = u >> 31u;
    if (exp >= 23) return u;
    if (exp < -1) return sign << 31u;
    if (exp == -1) return (sign << 31u) | UINT32_C(0x3F800000);
    uint32_t unit = UINT32_C(1) << (23 - exp);
    uint32_t half = unit >> 1u;
    uint32_t mask = unit - 1u;
    uint32_t t = u & ~mask;
    return ((u & mask) >= half) ? (t + unit) : t;
}

#ifdef PIR_RT_SOFT_FLOAT

/* Soft-float ABI: PIR lowers f64->i64 and f32->i32, so libm symbols take/return u64/u32. */
uint64_t trunc(uint64_t x);
uint64_t floor(uint64_t x);
uint64_t ceil(uint64_t x);
uint64_t round(uint64_t x);
#ifndef PIR_RT_HAS_SQRT
uint64_t sqrt(uint64_t x);
#endif
uint64_t fma(uint64_t a, uint64_t b, uint64_t c);
uint32_t truncf(uint32_t x);
uint32_t floorf(uint32_t x);
uint32_t ceilf(uint32_t x);
uint32_t roundf(uint32_t x);
#ifndef PIR_RT_HAS_SQRT
uint32_t sqrtf(uint32_t x);
#endif
uint32_t fmaf(uint32_t a, uint32_t b, uint32_t c);

uint64_t trunc(uint64_t x) { return pir_ieee_trunc64(x); }
uint64_t floor(uint64_t x) { return pir_ieee_floor64(x); }
uint64_t ceil(uint64_t x)  { return pir_ieee_ceil64(x); }
uint64_t round(uint64_t x) { return pir_ieee_round64(x); }

#ifndef PIR_RT_HAS_SQRT
uint64_t sqrt(uint64_t u) {
    if ((u & UINT64_C(0x7FFFFFFFFFFFFFFF)) == 0u) return u;
    if ((u >> 63u) != 0u) return UINT64_C(0x7FF8000000000000);
    if (((u >> 52u) & 0x7FFu) == 0x7FFu) return u;
    int exp = (int)((u >> 52u) & 0x7FFu) - 1023;
    uint64_t g = ((uint64_t)((exp / 2) + 1023) << 52u) | ((u & UINT64_C(0xFFFFFFFFFFFFF)) >> 1u);
    if (g == 0u) g = UINT64_C(0x3FF0000000000000);
    for (int i = 0; i < 8; ++i) {
        uint64_t q = __divdf3(u, g);
        uint64_t s = __adddf3(g, q);
        g = __muldf3(UINT64_C(0x3FE0000000000000), s);
    }
    return g;
}
#endif

uint64_t fma(uint64_t a, uint64_t b, uint64_t c) {
    return __adddf3(__muldf3(a, b), c);
}

uint32_t truncf(uint32_t x) { return pir_ieee_trunc32(x); }
uint32_t floorf(uint32_t x) { return pir_ieee_floor32(x); }
uint32_t ceilf(uint32_t x)  { return pir_ieee_ceil32(x); }
uint32_t roundf(uint32_t x) { return pir_ieee_round32(x); }
#ifndef PIR_RT_HAS_SQRT
uint32_t sqrtf(uint32_t x)  { return __truncdfsf2(sqrt(__extendsfdf2(x))); }
#endif
uint32_t fmaf(uint32_t a, uint32_t b, uint32_t c) {
    return __truncdfsf2(__adddf3(__muldf3(__extendsfdf2(a), __extendsfdf2(b)), __extendsfdf2(c)));
}

#else

static inline uint64_t pir_rt_f64_to_u64(double x) {
    uint64_t u;
    memcpy(&u, &x, 8u);
    return u;
}

static inline double pir_rt_u64_to_f64(uint64_t u) {
    double x;
    memcpy(&x, &u, 8u);
    return x;
}

static inline uint32_t pir_rt_f32_to_u32(float x) {
    uint32_t u;
    memcpy(&u, &x, 4u);
    return u;
}

static inline float pir_rt_u32_to_f32(uint32_t u) {
    float x;
    memcpy(&x, &u, 4u);
    return x;
}

double trunc(double x);
double floor(double x);
double ceil(double x);
double round(double x);
#ifndef PIR_RT_HAS_SQRT
double sqrt(double x);
#endif
double fma(double a, double b, double c);
float  truncf(float x);
float  floorf(float x);
float  ceilf(float x);
float  roundf(float x);
#ifndef PIR_RT_HAS_SQRT
float  sqrtf(float x);
#endif
float  fmaf(float a, float b, float c);

double trunc(double x) { return pir_rt_u64_to_f64(pir_ieee_trunc64(pir_rt_f64_to_u64(x))); }
double floor(double x) { return pir_rt_u64_to_f64(pir_ieee_floor64(pir_rt_f64_to_u64(x))); }
double ceil(double x)  { return pir_rt_u64_to_f64(pir_ieee_ceil64(pir_rt_f64_to_u64(x))); }
double round(double x) { return pir_rt_u64_to_f64(pir_ieee_round64(pir_rt_f64_to_u64(x))); }

#ifndef PIR_RT_HAS_SQRT
double sqrt(double x) {
    uint64_t u = pir_rt_f64_to_u64(x);
    if ((u & UINT64_C(0x7FFFFFFFFFFFFFFF)) == 0u) return x;
    if ((u >> 63u) != 0u) return pir_rt_u64_to_f64(UINT64_C(0x7FF8000000000000));
    if (((u >> 52u) & 0x7FFu) == 0x7FFu) return x;
    int exp = (int)((u >> 52u) & 0x7FFu) - 1023;
    uint64_t seed_u = ((uint64_t)((exp / 2) + 1023) << 52u) | ((u & UINT64_C(0xFFFFFFFFFFFFF)) >> 1u);
    double g = pir_rt_u64_to_f64(seed_u ? seed_u : UINT64_C(0x3FF0000000000000));
    for (int i = 0; i < 8; ++i) g = 0.5 * (g + x / g);
    return g;
}
#endif

double fma(double a, double b, double c) { return a * b + c; }

float truncf(float x) { return pir_rt_u32_to_f32(pir_ieee_trunc32(pir_rt_f32_to_u32(x))); }
float floorf(float x) { return pir_rt_u32_to_f32(pir_ieee_floor32(pir_rt_f32_to_u32(x))); }
float ceilf(float x)  { return pir_rt_u32_to_f32(pir_ieee_ceil32(pir_rt_f32_to_u32(x))); }
float roundf(float x) { return pir_rt_u32_to_f32(pir_ieee_round32(pir_rt_f32_to_u32(x))); }
#ifndef PIR_RT_HAS_SQRT
float sqrtf(float x)  { return (float)sqrt((double)x); }
#endif
float fmaf(float a, float b, float c) { return (float)((double)a * (double)b + (double)c); }

#endif /* PIR_RT_SOFT_FLOAT */

void __pir_atomic_load_16(const void *ptr, void *out, int32_t order);
void __pir_atomic_store_16(void *ptr, const void *val, int32_t order);
void __pir_atomic_rmw_16(int32_t op, void *ptr, const void *val, void *out, int32_t order);
uint8_t __pir_atomic_cmpxchg_16(void *ptr, const void *exp, const void *des, void *out,
                                int32_t succ_ord, int32_t fail_ord);

void __pir_atomic_load_16(const void *ptr, void *out, int32_t order) {
    (void)order;
    memcpy(out, ptr, 16u);
}

void __pir_atomic_store_16(void *ptr, const void *val, int32_t order) {
    (void)order;
    memcpy(ptr, val, 16u);
}

void __pir_atomic_rmw_16(int32_t op, void *ptr, const void *val, void *out, int32_t order) {
    (void)order;
    uint64_t o[2], v[2], n[2];
    memcpy(o, ptr, 16u);
    memcpy(v, val, 16u);
    memcpy(out, o, 16u);
    n[0] = o[0]; n[1] = o[1];
#if defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_BIG_ENDIAN__
    if (op == 0)      { n[1] = o[1] + v[1]; n[0] = o[0] + v[0] + (n[1] < o[1] ? 1u : 0u); }
    else if (op == 1) { n[1] = o[1] - v[1]; n[0] = o[0] - v[0] - (o[1] < v[1] ? 1u : 0u); }
#else
    if (op == 0)      { n[0] = o[0] + v[0]; n[1] = o[1] + v[1] + (n[0] < o[0] ? 1u : 0u); }
    else if (op == 1) { n[0] = o[0] - v[0]; n[1] = o[1] - v[1] - (o[0] < v[0] ? 1u : 0u); }
#endif
    else if (op == 2) { n[0] = o[0] & v[0]; n[1] = o[1] & v[1]; }
    else if (op == 3) { n[0] = o[0] | v[0]; n[1] = o[1] | v[1]; }
    else if (op == 4) { n[0] = o[0] ^ v[0]; n[1] = o[1] ^ v[1]; }
    else if (op == 5) { n[0] = v[0];        n[1] = v[1];        }
    memcpy(ptr, n, 16u);
}

uint8_t __pir_atomic_cmpxchg_16(void *ptr, const void *exp, const void *des, void *out,
                                int32_t succ_ord, int32_t fail_ord) {
    (void)succ_ord; (void)fail_ord;
    uint8_t cur[16];
    memcpy(cur, ptr, 16u);
    memcpy(out, cur, 16u);
    uint8_t ok = (memcmp(cur, exp, 16u) == 0) ? 1u : 0u;
    if (ok) memcpy(ptr, des, 16u);
    return ok;
}

#endif /* PIR_RT_MATH_A16_H */
