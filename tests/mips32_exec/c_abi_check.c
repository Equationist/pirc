/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bidirectional clang -O2 <-> pirc MIPS32 O32 C ABI conformance test
 * (tested on BOTH Big-Endian mips-unknown-elf and Little-Endian mipsel-unknown-elf!).
 */

#include <stdarg.h>
#include <stdint.h>

typedef struct { uint8_t a; } S1;
typedef struct { uint8_t a, b, c; } S3;
typedef struct { uint32_t a, b; } S8;
typedef struct { uint32_t a, b, c, d, e; } S20;

/* Implemented in PIR (c_abi_check.pir) */
extern int32_t  pir_sum6(int32_t a, int32_t b, int32_t c, int32_t d, int32_t e, int32_t f);
extern int64_t  pir_add_i64(int32_t tag, int64_t x, int64_t y);
extern double   pir_fp_lead(float a, double b, float c);
extern double   pir_fp_after_int(int32_t a, float b, double c);
extern uint32_t pir_take_s1_s3_s20(S1 s1, S3 s3, S20 s20);
extern S8       pir_make_s8(int32_t a, double d);
extern S1       pir_make_s1(double d);
extern int32_t  pir_sum_va(int32_t n, ...);
extern int32_t  pir_large_frame_s7(int32_t x, int32_t y);

/* Implemented in C (called by PIR) */
int32_t c_sum6(int32_t a, int32_t b, int32_t c, int32_t d, int32_t e, int32_t f) {
    return a * 1 + b * 2 + c * 3 + d * 4 + e * 5 + f * 6;
}

int64_t c_add_i64(int32_t tag, int64_t x, int64_t y) {
    return (int64_t)tag * 1000LL + x + y;
}

double c_fp_lead(float a, double b, float c) {
    return (double)a * 2.0 + b * 3.0 + (double)c * 4.0;
}

double c_fp_after_int(int32_t a, float b, double c) {
    return (double)a + (double)b * 10.0 + c * 100.0;
}

uint32_t c_take_s1_s3_s20(S1 s1, S3 s3, S20 s20) {
    return (uint32_t)s1.a + (uint32_t)s3.a * 10u + (uint32_t)s3.b * 100u +
           (uint32_t)s3.c * 1000u + s20.a + s20.b + s20.c + s20.d + s20.e;
}

S8 c_make_s8(int32_t a, double d) {
    S8 r;
    r.a = (uint32_t)(a + 100);
    r.b = (uint32_t)((int32_t)d + 200);
    return r;
}

S1 c_make_s1(double d) {
    S1 r;
    r.a = (uint8_t)((int32_t)d);
    return r;
}

int32_t c_sum_va(int32_t n, ...) {
    va_list ap;
    va_start(ap, n);
    int32_t a = va_arg(ap, int32_t);
    double  d = va_arg(ap, double);
    int64_t q = va_arg(ap, int64_t);
    S1 s1     = va_arg(ap, S1);
    S8 s8     = va_arg(ap, S8);
    va_end(ap);
    return n + a + (int32_t)d + (int32_t)q + (int32_t)s1.a + (int32_t)s8.a + (int32_t)s8.b;
}

int c_run_checks_from_c(void) {
    if (pir_sum6(1, 2, 3, 4, 5, 6) != 91) return 1;
    if (pir_add_i64(7, 0x100000001LL, 0x200000002LL) != (7000LL + 0x300000003LL)) return 2;
    double r1 = pir_fp_lead(1.5f, 2.5, 3.25f);
    if (r1 < 23.499 || r1 > 23.501) return 3;
    double r2 = pir_fp_after_int(5, 2.5f, 1.25);
    if (r2 < 154.999 || r2 > 155.001) return 4;
    S1 s1 = { 7 };
    S3 s3 = { 2, 3, 4 };
    S20 s20 = { 10, 20, 30, 40, 50 };
    if (pir_take_s1_s3_s20(s1, s3, s20) != (7u + 20u + 300u + 4000u + 150u)) return 5;
    S8 r8 = pir_make_s8(11, 22.0);
    if (r8.a != 111u || r8.b != 222u) return 6;
    S1 r_s1 = pir_make_s1(42.0);
    if (r_s1.a != 42u) return 7;
    S8 va_s8 = { 300, 400 };
    if (pir_sum_va(1, 2, 3.0, 4LL, s1, va_s8) != (1 + 2 + 3 + 4 + 7 + 300 + 400)) return 8;
    {
        /* T4-1 regression: large-frame spill (>32KB) must preserve callee-saved $s7 ($23). */
        register int32_t s7_val __asm__("$23") = 0x5A;
        __asm__ volatile("" : "+r"(s7_val));
        volatile int32_t lf = pir_large_frame_s7(10, 20);
        __asm__ volatile("" : "+r"(s7_val));
        (void)lf;
        if (s7_val != 0x5A) return 9;
    }
    return 0;
}
