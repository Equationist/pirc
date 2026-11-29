/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bidirectional AAPCS32 soft-float C <-> PIR ABI conformance harness compiled by
 * clang --target=thumbv6m-none-eabi -mcpu=cortex-m0 -mthumb -mfloat-abi=soft -O2.
 */

#include <stdarg.h>
#include <stdint.h>

typedef struct { uint8_t a; int16_t b; } Small4;
typedef struct { int32_t x, y, z; }      Mid12;
typedef struct { double x, y; }          PairD;

/* Implemented in PIR (c_abi_check.pir) */
extern double  pir_mix_fp(float a, double b, float c, double d);
extern Small4  pir_make_small4(uint8_t a, int16_t b);
extern Mid12   pir_make_mid12(int32_t x, int32_t y, int32_t z);
extern int32_t pir_eval_mid12(int32_t k0, int32_t k1, Mid12 m);
extern PairD   pir_make_paird(double x, double y);
extern int64_t pir_i64_align(int32_t tag, int64_t a, int64_t b);
extern int32_t pir_run_checks(void);

/* Called from PIR */
double c_mix_fp(float a, double b, float c, double d) {
    return (double)a + b + (double)c + d;
}

Mid12 c_make_mid12(int32_t x, int32_t y, int32_t z) {
    Mid12 r = { x, y, z };
    return r;
}

int32_t c_sum_va(int32_t tag, ...) {
    va_list ap;
    va_start(ap, tag);
    int32_t a = va_arg(ap, int32_t);
    double  d = va_arg(ap, double);
    int64_t b = va_arg(ap, int64_t);
    int32_t c = va_arg(ap, int32_t);
    va_end(ap);
    return tag + a + (int32_t)d + (int32_t)b + c;
}

int main(void) {
    /* 1. C -> PIR: soft-float f32/f64 with AAPCS32 8B-aligned r2:r3 & stack */
    if (pir_mix_fp(1.5f, 2.25, 3.5f, 4.75) != 12.0) return 1;

    /* 2. C -> PIR: Small4 (<=4B in r0) and Mid12 (>4B sret in r0) */
    Small4 sm = pir_make_small4(9, -300);
    if (sm.a != 9 || sm.b != -300) return 2;

    Mid12 m = pir_make_mid12(10, 20, 30);
    if (m.x != 10 || m.y != 20 || m.z != 30) return 3;
    if (pir_eval_mid12(1, 2, m) != 63) return 4;

    /* 3. C -> PIR: soft-float struct of doubles (sret in r0, NOT VFP HFA!) */
    PairD pd = pir_make_paird(10.5, 20.5);
    if (pd.x != 10.5 || pd.y != 20.5) return 5;

    /* 4. C -> PIR: i64 even-register alignment (r0, r2:r3, 8B stack) */
    if (pir_i64_align(12, 10000000000LL, 23456789000LL) != 33456789012LL) return 6;

    /* 5. PIR -> C checks */
    return pir_run_checks();
}
