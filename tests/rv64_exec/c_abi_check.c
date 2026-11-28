/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bidirectional clang (-march=rv64imafd -mabi=lp64d -O2) <-> pirc LP64D C ABI test.
 */

#include <stdarg.h>
#include <stdint.h>

typedef struct { double a; double b; } PairF64;
typedef struct { double d; int32_t k; } MixDI;
typedef struct { float f; int32_t k; } MixFI;
typedef struct { int64_t a; int64_t b; } PairI64;
typedef struct { int64_t a; int64_t b; int64_t c; } Big24;

/* --- C callees invoked by PIR --- */

int64_t c_sum_many(int64_t g0, int64_t g1, int64_t g2, int64_t g3,
                   int64_t g4, int64_t g5, int64_t g6, int64_t g7,
                   int64_t g8, int64_t g9,
                   double f0, double f1, double f2, double f3,
                   double f4, double f5, double f6, double f7,
                   double f8, double f9);
PairF64 c_ret_pair_f64(PairF64 p);
MixDI   c_ret_mix_di(MixDI m);
MixFI   c_ret_mix_fi(MixFI m);
PairI64 c_ret_pair_i64(PairI64 p);
Big24   c_ret_big24(Big24 b);
__int128 c_i128_align(int32_t tag, __int128 x);
int64_t c_variadic_mix(int32_t tag, ...);
int64_t c_split_a7_stack(int64_t g0, int64_t g1, int64_t g2, int64_t g3,
                         int64_t g4, int64_t g5, int64_t g6, PairI64 sp);

int64_t c_sum_many(int64_t g0, int64_t g1, int64_t g2, int64_t g3,
                   int64_t g4, int64_t g5, int64_t g6, int64_t g7,
                   int64_t g8, int64_t g9,
                   double f0, double f1, double f2, double f3,
                   double f4, double f5, double f6, double f7,
                   double f8, double f9) {
    int64_t gs = g0 + g1*2 + g2*3 + g3*4 + g4*5 + g5*6 + g6*7 + g7*8 + g8*9 + g9*10;
    double  fs = f0 + f1 + f2 + f3 + f4 + f5 + f6 + f7 + f8*2.0 + f9*3.0;
    return gs + (int64_t)fs;
}

PairF64 c_ret_pair_f64(PairF64 p) {
    PairF64 r = { p.a * 2.0 + p.b, p.a - p.b };
    return r;
}

MixDI c_ret_mix_di(MixDI m) {
    MixDI r = { m.d + 1.5, m.k * 3 + 7 };
    return r;
}

MixFI c_ret_mix_fi(MixFI m) {
    MixFI r = { m.f * 4.0f, m.k - 5 };
    return r;
}

PairI64 c_ret_pair_i64(PairI64 p) {
    PairI64 r = { p.a + p.b, p.a - p.b };
    return r;
}

Big24 c_ret_big24(Big24 b) {
    Big24 r = { b.a + 1, b.b + 2, b.c + 3 };
    return r;
}

__int128 c_i128_align(int32_t tag, __int128 x) {
    return x * 3 + (__int128)tag;
}

int64_t c_variadic_mix(int32_t tag, ...) {
    va_list ap;
    va_start(ap, tag);
    int32_t  v0 = va_arg(ap, int32_t);
    double   v1 = va_arg(ap, double);
    int64_t  v2 = va_arg(ap, int64_t);
    double   v3 = va_arg(ap, double); /* float promoted to double */
    __int128 v4 = va_arg(ap, __int128);
    va_end(ap);
    return (int64_t)tag + (int64_t)v0 + (int64_t)v1 + v2 + (int64_t)v3 + (int64_t)v4 + (int64_t)(v4 >> 64);
}

int64_t c_split_a7_stack(int64_t g0, int64_t g1, int64_t g2, int64_t g3,
                         int64_t g4, int64_t g5, int64_t g6, PairI64 sp) {
    return g0 + g1 + g2 + g3 + g4 + g5 + g6 + sp.a * 10 + sp.b * 100;
}

/* --- PIR callees invoked by C --- */

extern MixDI    pir_mix_di(MixDI m);
extern PairF64  pir_pair_f64(PairF64 p);
extern Big24    pir_big24(Big24 b);
extern __int128 pir_i128_align(int32_t tag, __int128 x);
extern int64_t  pir_split_a7_stack(int64_t g0, int64_t g1, int64_t g2, int64_t g3,
                                   int64_t g4, int64_t g5, int64_t g6, PairI64 sp);
extern int64_t  pir_variadic_sum(int32_t tag, ...);

int32_t run_c_calls_pir(void);
int32_t run_c_calls_pir(void) {
    MixDI m0 = { 6.0, 11 };
    MixDI m1 = pir_mix_di(m0);
    if ((int64_t)m1.d != 15 || m1.k != 28) return 1;

    PairF64 p0 = { 9.0, 4.0 };
    PairF64 p1 = pir_pair_f64(p0);
    if ((int64_t)p1.a != 13 || (int64_t)p1.b != 5) return 2;

    Big24 b0 = { 10, 20, 30 };
    Big24 b1 = pir_big24(b0);
    if (b1.a != 30 || b1.b != 50 || b1.c != 40) return 3;

    __int128 x = ((__int128)5 << 64) | (__int128)100;
    __int128 r = pir_i128_align(7, x);
    __int128 exp = x * 2 + 7;
    if (r != exp) return 4;

    PairI64 sp = { 11, 22 };
    int64_t sr = pir_split_a7_stack(1, 2, 3, 4, 5, 6, 7, sp);
    if (sr != (28 + 11 * 10 + 22 * 100)) return 5;

    __int128 va128 = ((__int128)3 << 64) | (__int128)50;
    int64_t vr = pir_variadic_sum(9, (int32_t)12, 34.0, (int64_t)56, va128);
    if (vr != (9 + 12 + 34 + 56 + 50 + 3)) return 6;

    return 0;
}
