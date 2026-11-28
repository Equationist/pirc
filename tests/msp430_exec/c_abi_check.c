/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Bidirectional TI MSP430 EABI C <-> PIR conformance harness compiled by
 * clang --target=msp430-unknown-elf -O2.
 */

#include <stdarg.h>
#include <stdint.h>

typedef struct { uint8_t a, b; } S2;
typedef struct { int16_t x, y, z; } S6;

extern int16_t pir_sum5(int16_t a, int16_t b, int16_t c, int16_t d, int16_t e);
extern int32_t pir_i32_split(int16_t a, int32_t b, int32_t c);
extern S2      pir_make_s2(uint8_t a, uint8_t b);
extern S6      pir_make_s6(int16_t x, int16_t y, int16_t z);
extern int16_t pir_take_s6(int16_t k, S6 s);

int16_t c_sum5(int16_t a, int16_t b, int16_t c, int16_t d, int16_t e) {
    return (int16_t)(a + b + c + d + e);
}

S6 c_make_s6(int16_t x, int16_t y, int16_t z) {
    S6 r = { x, y, z };
    return r;
}

int16_t c_take_s6(int16_t k, S6 s) {
    return (int16_t)(k + s.x + s.y + s.z);
}

int16_t c_sum_va(int16_t tag, ...) {
    va_list ap;
    va_start(ap, tag);
    int16_t a = va_arg(ap, int);
    int32_t b = va_arg(ap, int32_t);
    int16_t c = va_arg(ap, int);
    va_end(ap);
    return (int16_t)(tag + a + (int16_t)b + c);
}

extern int16_t pir_run_checks(void);

int main(void) {
    if (pir_sum5(1, 2, 3, 4, 5) != 15) return 1;
    if (pir_i32_split(10, 100000L, 200000L) != 300010L) return 2;
    S2 s2 = pir_make_s2(7, 9);
    if (s2.a != 7 || s2.b != 9) return 3;
    S6 s6 = pir_make_s6(11, 22, 33);
    if (s6.x != 11 || s6.y != 22 || s6.z != 33) return 4;
    if (pir_take_s6(4, s6) != 70) return 5;
    return pir_run_checks();
}
