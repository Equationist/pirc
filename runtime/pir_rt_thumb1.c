/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Freestanding C99 runtime helpers for bare-metal ARM Cortex-M0 / M0+ (ARMv6-M Thumb-1).
 */

#include <stddef.h>
#include <stdint.h>

extern void __pir_t2_exit(int code) __attribute__((noreturn));
extern void __pir_t2_putc(int ch);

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

static inline uint32_t pir_t1_irq_save(void) {
    uint32_t pm;
    __asm__ volatile("mrs %0, primask\n\tcpsid i\n\tdmb sy" : "=r"(pm) :: "memory");
    return pm;
}

static inline void pir_t1_irq_restore(uint32_t pm) {
    __asm__ volatile("dmb sy\n\tmsr primask, %0" :: "r"(pm) : "memory");
}

#define PIR_RT_PUTC(ch)         __pir_t2_putc((int)(ch))
#define PIR_RT_EXIT(code)       __pir_t2_exit((int)(code))
#define PIR_RT_HEAP_ALIGN       8u
#define PIR_RT_HEAP_HDR_SZ      8u
#define PIR_RT_NEED_SI3         1
#define PIR_RT_NEED_DI3         1
#define PIR_RT_NEED_SOFTFP      1
#define PIR_RT_SOFT_FLOAT       1
#define PIR_RT_MUL64(a, b)      __aeabi_lmul((a), (b))
#define PIR_RT_NEED_ATOMIC8     1
#define PIR_RT_ATOMIC_LOCK(p)   (void)(p); uint32_t pir_pm_ = pir_t1_irq_save()
#define PIR_RT_ATOMIC_UNLOCK()  pir_t1_irq_restore(pir_pm_)

#include "pir_rt_bare_common.h"

/* ARM RTABI32 integer division & memory helpers */
uint32_t __aeabi_uidiv(uint32_t a, uint32_t b);
int32_t  __aeabi_idiv(int32_t a, int32_t b);
uint64_t __aeabi_uidivmod(uint32_t a, uint32_t b);
int64_t  __aeabi_idivmod(int32_t a, int32_t b);
void     __pir_t1_uldivmod_out(uint32_t alo, uint32_t ahi, uint32_t blo, uint32_t bhi, uint64_t out[2]);
void     __pir_t1_ldivmod_out(uint32_t alo, uint32_t ahi, uint32_t blo, uint32_t bhi, uint64_t out[2]);

uint32_t __aeabi_uidiv(uint32_t a, uint32_t b) { return __udivsi3(a, b); }
int32_t  __aeabi_idiv(int32_t a, int32_t b)    { return __divsi3(a, b); }

uint64_t __aeabi_uidivmod(uint32_t a, uint32_t b) {
    uint32_t q = 0u, r = 0u;
    pir_u32_divmod(a, b, &q, &r);
    return (uint64_t)q | ((uint64_t)r << 32u);
}

int64_t __aeabi_idivmod(int32_t a, int32_t b) {
    int neg_q = 0, neg_r = (a < 0);
    uint32_t ua = (uint32_t)a, ub = (uint32_t)b;
    if (a < 0) { neg_q = !neg_q; ua = 0u - ua; }
    if (b < 0) { neg_q = !neg_q; ub = 0u - ub; }
    uint32_t q = 0u, r = 0u;
    pir_u32_divmod(ua, ub, &q, &r);
    uint32_t sq = neg_q ? (0u - q) : q;
    uint32_t sr = neg_r ? (0u - r) : r;
    return (int64_t)((uint64_t)sq | ((uint64_t)sr << 32u));
}

void __pir_t1_uldivmod_out(uint32_t alo, uint32_t ahi, uint32_t blo, uint32_t bhi, uint64_t out[2]) {
    uint64_t a = (uint64_t)alo | ((uint64_t)ahi << 32u);
    uint64_t b = (uint64_t)blo | ((uint64_t)bhi << 32u);
    pir_u64_divmod(a, b, &out[0], &out[1]);
}

void __pir_t1_ldivmod_out(uint32_t alo, uint32_t ahi, uint32_t blo, uint32_t bhi, uint64_t out[2]) {
    int64_t sa = (int64_t)((uint64_t)alo | ((uint64_t)ahi << 32u));
    int64_t sb = (int64_t)((uint64_t)blo | ((uint64_t)bhi << 32u));
    int neg_q = 0, neg_r = (sa < 0);
    uint64_t ua = (uint64_t)sa, ub = (uint64_t)sb;
    if (sa < 0) { neg_q = !neg_q; ua = UINT64_C(0) - ua; }
    if (sb < 0) { neg_q = !neg_q; ub = UINT64_C(0) - ub; }
    uint64_t q = 0u, r = 0u;
    pir_u64_divmod(ua, ub, &q, &r);
    out[0] = neg_q ? (UINT64_C(0) - q) : q;
    out[1] = neg_r ? (UINT64_C(0) - r) : r;
}

void __aeabi_memcpy(void *dst, const void *src, size_t n);
void __aeabi_memcpy4(void *dst, const void *src, size_t n);
void __aeabi_memcpy8(void *dst, const void *src, size_t n);
void __aeabi_memmove(void *dst, const void *src, size_t n);
void __aeabi_memset(void *dst, size_t n, int c);
void __aeabi_memclr(void *dst, size_t n);
void __aeabi_memclr4(void *dst, size_t n);
void __aeabi_memclr8(void *dst, size_t n);

void __aeabi_memcpy(void *dst, const void *src, size_t n)  { (void)memcpy(dst, src, n); }
void __aeabi_memcpy4(void *dst, const void *src, size_t n) { (void)memcpy(dst, src, n); }
void __aeabi_memcpy8(void *dst, const void *src, size_t n) { (void)memcpy(dst, src, n); }
void __aeabi_memmove(void *dst, const void *src, size_t n) { (void)memmove(dst, src, n); }
void __aeabi_memset(void *dst, size_t n, int c)            { (void)memset(dst, c, n); }
void __aeabi_memclr(void *dst, size_t n)                   { (void)memset(dst, 0, n); }
void __aeabi_memclr4(void *dst, size_t n)                  { (void)memset(dst, 0, n); }
void __aeabi_memclr8(void *dst, size_t n)                  { (void)memset(dst, 0, n); }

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
int      __aeabi_fcmpeq(uint32_t a, uint32_t b);
int      __aeabi_fcmplt(uint32_t a, uint32_t b);
int      __aeabi_fcmple(uint32_t a, uint32_t b);
int      __aeabi_fcmpge(uint32_t a, uint32_t b);
int      __aeabi_fcmpgt(uint32_t a, uint32_t b);
int      __aeabi_fcmpun(uint32_t a, uint32_t b);
int      __aeabi_dcmpeq(uint64_t a, uint64_t b);
int      __aeabi_dcmplt(uint64_t a, uint64_t b);
int      __aeabi_dcmple(uint64_t a, uint64_t b);
int      __aeabi_dcmpge(uint64_t a, uint64_t b);
int      __aeabi_dcmpgt(uint64_t a, uint64_t b);
int      __aeabi_dcmpun(uint64_t a, uint64_t b);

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
int      __aeabi_fcmpeq(uint32_t a, uint32_t b){ return __pir_fcmp_sf(a, b) == 0; }
int      __aeabi_fcmplt(uint32_t a, uint32_t b){ return __pir_fcmp_sf(a, b) == -1; }
int      __aeabi_fcmple(uint32_t a, uint32_t b){ int8_t c = __pir_fcmp_sf(a, b); return c == -1 || c == 0; }
int      __aeabi_fcmpge(uint32_t a, uint32_t b){ int8_t c = __pir_fcmp_sf(a, b); return c == 1 || c == 0; }
int      __aeabi_fcmpgt(uint32_t a, uint32_t b){ return __pir_fcmp_sf(a, b) == 1; }
int      __aeabi_fcmpun(uint32_t a, uint32_t b){ return __pir_fcmp_sf(a, b) == 2; }
int      __aeabi_dcmpeq(uint64_t a, uint64_t b){ return __pir_fcmp_df(a, b) == 0; }
int      __aeabi_dcmplt(uint64_t a, uint64_t b){ return __pir_fcmp_df(a, b) == -1; }
int      __aeabi_dcmple(uint64_t a, uint64_t b){ int8_t c = __pir_fcmp_df(a, b); return c == -1 || c == 0; }
int      __aeabi_dcmpge(uint64_t a, uint64_t b){ int8_t c = __pir_fcmp_df(a, b); return c == 1 || c == 0; }
int      __aeabi_dcmpgt(uint64_t a, uint64_t b){ return __pir_fcmp_df(a, b) == 1; }
int      __aeabi_dcmpun(uint64_t a, uint64_t b){ return __pir_fcmp_df(a, b) == 2; }
