/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Freestanding C99 runtime helpers for bare-metal ARM Thumb-2 (Cortex-M7 MPS2-AN500).
 */

#include <stdint.h>

extern void __pir_t2_exit(int code) __attribute__((noreturn));
extern void __pir_t2_putc(int ch);

static inline uint32_t pir_t2_irq_save(void) {
    uint32_t pm;
    __asm__ volatile("mrs %0, primask\n\tcpsid i\n\tdmb ish" : "=r"(pm) :: "memory");
    return pm;
}

static inline void pir_t2_irq_restore(uint32_t pm) {
    __asm__ volatile("dmb ish\n\tmsr primask, %0" :: "r"(pm) : "memory");
}

#define PIR_RT_PUTC(ch)         __pir_t2_putc((int)(ch))
#define PIR_RT_EXIT(code)       __pir_t2_exit((int)(code))
#define PIR_RT_NEED_DI3         1
#ifndef __ARM_FP
#define PIR_RT_NEED_SOFTFP      1
#define PIR_RT_SOFT_FLOAT       1
#endif
#define PIR_RT_NEED_ATOMIC8     1
#define PIR_RT_ATOMIC_LOCK(p)   (void)(p); uint32_t pir_pm_ = pir_t2_irq_save()
#define PIR_RT_ATOMIC_UNLOCK()  pir_t2_irq_restore(pir_pm_)

#include "pir_rt_bare_common.h"

#ifndef __ARM_FP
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
