/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Freestanding C99 runtime helpers for bare-metal ARM32
 * (ARMv4T / ARMv5TE / ARMv6 / ARMv7-A, soft-float & VFP).
 */

#include <stddef.h>
#include <stdint.h>

extern void __pir_arm32_exit(int code) __attribute__((noreturn));
extern void __pir_arm32_putc(int ch);

static inline void pir_arm32_dmb(void) {
#if defined(__ARM_ARCH) && __ARM_ARCH >= 7
    __asm__ volatile("dmb ish" ::: "memory");
#elif defined(__ARM_ARCH) && __ARM_ARCH == 6
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 5" :: "r"(0) : "memory");
#elif defined(__ARM_ARCH) && __ARM_ARCH >= 5
    __asm__ volatile("mcr p15, 0, %0, c7, c10, 4" :: "r"(0) : "memory");
#else
    __asm__ volatile("" ::: "memory");
#endif
}

#define PIR_RT_PUTC(ch)         __pir_arm32_putc((int)(ch))
#define PIR_RT_EXIT(code)       __pir_arm32_exit((int)(code))
#if defined(__ARM_ARCH) && __ARM_ARCH >= 7
#define PIR_RT_EXC_TLS          1
#else
#define PIR_RT_NEED_SI3         1
#endif
#define PIR_RT_NEED_DI3         1
#if !defined(__ARM_FP) || defined(PIR_RT_SOFT_FLOAT)
#define PIR_RT_NEED_SOFTFP      1
#ifndef PIR_RT_SOFT_FLOAT
#define PIR_RT_SOFT_FLOAT       1
#endif
#endif
#define PIR_RT_NEED_ATOMIC8     1
#define PIR_RT_ATOMIC_LOCK(p)   do { (void)(p); pir_arm32_dmb(); } while (0)
#define PIR_RT_ATOMIC_UNLOCK()  pir_arm32_dmb()

#include "pir_rt_bare_common.h"

#if !defined(__ARM_ARCH) || __ARM_ARCH < 7
uint32_t __aeabi_uidiv(uint32_t a, uint32_t b);
int32_t  __aeabi_idiv(int32_t a, int32_t b);
uint64_t __aeabi_uidivmod(uint32_t a, uint32_t b);
int64_t  __aeabi_idivmod(int32_t a, int32_t b);
void     __pir_arm_uldivmod_out(uint32_t alo, uint32_t ahi, uint32_t blo, uint32_t bhi, uint64_t out[2]);
void     __pir_arm_ldivmod_out(uint32_t alo, uint32_t ahi, uint32_t blo, uint32_t bhi, uint64_t out[2]);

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

void __pir_arm_uldivmod_out(uint32_t alo, uint32_t ahi, uint32_t blo, uint32_t bhi, uint64_t out[2]) {
    uint64_t a = (uint64_t)alo | ((uint64_t)ahi << 32u);
    uint64_t b = (uint64_t)blo | ((uint64_t)bhi << 32u);
    pir_u64_divmod(a, b, &out[0], &out[1]);
}

void __pir_arm_ldivmod_out(uint32_t alo, uint32_t ahi, uint32_t blo, uint32_t bhi, uint64_t out[2]) {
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
#endif

#if !defined(__ARM_FP) || defined(PIR_RT_SOFT_FLOAT)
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
#endif
