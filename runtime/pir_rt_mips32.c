/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bare-metal MIPS32 (BE & LE) C runtime shims + libgcc 64/128-bit helpers +
 * PIR exception runtime for QEMU Malta verification.
 */

extern int  _pir_mips32_putchar(int c);
extern void _pir_mips32_halt(void) __attribute__((noreturn));

void _pir_mips32_exit(int code) __attribute__((noreturn));

#define PIR_RT_PUTC(ch)          _pir_mips32_putchar((int)(ch))
#define PIR_RT_EXIT(code)        _pir_mips32_exit((int)(code))
#define PIR_RT_EXIT_NO_MASK      1
#define PIR_RT_ABORT_EXIT_CODE   134
#define PIR_RT_ABORT_MSG         "\n__PIR_ABORT__\n"
#define PIR_RT_HEAP_FREELIST     1
#define PIR_RT_NEED_DI3          1
#define PIR_RT_NEED_DI_SHIFTS    1
#define PIR_RT_NEED_FIXDFDI      1
#define PIR_RT_NEED_FLOATDIDF    1
#define PIR_RT_NEED_ATOMIC8      1
#define PIR_RT_ATOMIC8_SPINLOCK  1
#define PIR_RT_HAS_SQRT          1

#include "pir_rt_bare_common.h"

void _pir_mips32_exit(int code) {
    printf("<<PIR_EXIT:%d>>\n", code & 0xFF);
    _pir_mips32_halt();
}

int    abs(int x);
long   labs(long x);
double fabs(double x);
float  fabsf(float x);
double sqrt(double x);
float  sqrtf(float x);

int    abs(int x)      { return x < 0 ? -x : x; }
long   labs(long x)    { return x < 0 ? -x : x; }
double fabs(double x) {
    union { double d; uint64_t u; } v;
    v.d = x;
    v.u &= UINT64_C(0x7FFFFFFFFFFFFFFF);
    return v.d;
}
float fabsf(float x) {
    union { float f; uint32_t u; } v;
    v.f = x;
    v.u &= UINT32_C(0x7FFFFFFF);
    return v.f;
}
double sqrt(double x)  { double r; __asm__("sqrt.d %0, %1" : "=f"(r) : "f"(x)); return r; }
float  sqrtf(float x)  { float  r; __asm__("sqrt.s %0, %1" : "=f"(r) : "f"(x)); return r; }
