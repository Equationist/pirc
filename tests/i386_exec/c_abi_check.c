/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bidirectional clang (--target=i386-unknown-elf -march=pentium4 -O2) <-> pirc
 * System V i386 cdecl C ABI conformance test:
 *   - x87 st(0) float / double returns (both directions)
 *   - 64-bit integer returns in eax:edx
 *   - 4-byte alignment of double & int64_t in structs and on stack
 *   - Hidden sret pointer returned in eax + callee `ret $4` for ALL structs (1B..24B)
 *   - Inline stack byval struct arguments + variadics
 */

#include <stdarg.h>
#include <stdint.h>

typedef struct { uint8_t a; } S1;
typedef struct { uint32_t a; } S4;
typedef struct { int32_t a; int32_t b; } S8;
typedef struct { char tag; double d; int32_t k; } MixCDI;
typedef struct { int64_t a; int64_t b; int64_t c; } Big24;

/* --- C callees invoked by PIR --- */

float   c_ret_f32(float a, float b);
double  c_ret_f64(double a, double b);
int64_t c_ret_i64(int32_t a, int64_t b, double d);
S1      c_ret_s1(S1 s);
S4      c_ret_s4(S4 s);
S8      c_ret_s8(S8 s);
MixCDI  c_ret_mix(MixCDI m);
Big24   c_ret_big24(Big24 b);
int64_t c_variadic_mix(int32_t tag, ...);

float c_ret_f32(float a, float b) {
    return a * 2.0f + b;
}

double c_ret_f64(double a, double b) {
    return a * 3.0 - b;
}

int64_t c_ret_i64(int32_t a, int64_t b, double d) {
    return (int64_t)a + b + (int64_t)d;
}

S1 c_ret_s1(S1 s) {
    S1 r = { (uint8_t)(s.a + 13u) };
    return r;
}

S4 c_ret_s4(S4 s) {
    S4 r = { s.a * 5u + 3u };
    return r;
}

S8 c_ret_s8(S8 s) {
    S8 r = { s.a + s.b, s.a - s.b };
    return r;
}

MixCDI c_ret_mix(MixCDI m) {
    MixCDI r = { (char)(m.tag + 1), m.d + 2.5, m.k * 3 + 7 };
    return r;
}

Big24 c_ret_big24(Big24 b) {
    Big24 r = { b.a + 1, b.b + 2, b.c + 3 };
    return r;
}

int64_t c_variadic_mix(int32_t tag, ...) {
    va_list ap;
    va_start(ap, tag);
    int32_t v0 = va_arg(ap, int32_t);
    double  v1 = va_arg(ap, double);
    int64_t v2 = va_arg(ap, int64_t);
    double  v3 = va_arg(ap, double); /* promoted float */
    MixCDI  vm = va_arg(ap, MixCDI);
    va_end(ap);
    return (int64_t)tag + (int64_t)v0 + (int64_t)v1 + v2 + (int64_t)v3 +
           (int64_t)vm.tag + (int64_t)vm.d + (int64_t)vm.k;
}

/* --- PIR callees invoked by C --- */

extern float   pir_ret_f32(float a, float b);
extern double  pir_ret_f64(double a, double b);
extern int64_t pir_ret_i64(int32_t a, int64_t b, double d);
extern MixCDI  pir_ret_mix(MixCDI m);
extern Big24   pir_ret_big24(Big24 b);
extern int64_t pir_variadic_sum(int32_t tag, ...);

int32_t run_c_calls_pir(void);
int32_t run_c_calls_pir(void) {
    float rf = pir_ret_f32(4.5f, 2.5f);
    if ((int32_t)rf != 11) return 1;

    double rd = pir_ret_f64(6.0, 2.0);
    if ((int32_t)rd != 16) return 2;

    int64_t ri = pir_ret_i64(7, 5000000000LL, 13.0);
    if (ri != 5000000020LL) return 3;

    MixCDI m0 = { 5, 8.0, 10 };
    MixCDI m1 = pir_ret_mix(m0);
    if (m1.tag != 6 || (int32_t)m1.d != 20 || m1.k != 27) return 4;

    Big24 b0 = { 10, 20, 30 };
    Big24 b1 = pir_ret_big24(b0);
    if (b1.a != 30 || b1.b != 50 || b1.c != 40) return 5;

    int64_t vr = pir_variadic_sum(9, (int32_t)12, 34.0, 4000000000LL);
    if (vr != 4000000055LL) return 6;

    return 0;
}
