/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "common.h"

typedef struct { _Float16 a, b; } H2;

/* Implemented in PIR */
extern int32_t  pir_take_f16_int(_Float16 h, int32_t x);
extern _Float16 pir_ret_f16(int32_t x);
extern _Float16 pir_mix_f16_ints(_Float16 a, int32_t x, _Float16 b, int32_t y);
extern _Float16 pir_sum_h2(H2 h);
extern _Float16 pir_sum_h2_spill(double d0, double d1, double d2, double d3,
                                 double d4, double d5, double d6, H2 h);
extern H2       pir_make_h2(_Float16 a, _Float16 b);
extern int32_t  pir_drive_c_f16(void);

/* Implemented in C, called by PIR */
int32_t c_take_f16_int(_Float16 h, int32_t x) {
    return (int32_t)((float)h * 4.0f) + x;
}

_Float16 c_ret_f16(int32_t x) {
    return (_Float16)((float)x * 0.5f);
}

_Float16 c_mix_f16_ints(_Float16 a, int32_t x, _Float16 b, int32_t y) {
    float s = (float)a + (float)b + (float)(x - y);
    return (_Float16)s;
}

_Float16 c_sum_h2(H2 h) {
    return (_Float16)((float)h.a + (float)h.b);
}

int main(void) {
    /* 1. C -> PIR: (_Float16, int32_t) -> int32_t */
    int32_t r1 = pir_take_f16_int((_Float16)1.5f, 42);
    CHECK_EQ_I64(r1, 48);

    /* 2. C -> PIR: (int32_t) -> _Float16 */
    _Float16 h1 = pir_ret_f16(7);
    CHECK_EQ_I64((int32_t)((float)h1 * 2.0f), 7);

    /* 3. C -> PIR: interleaved (_Float16, int32_t, _Float16, int32_t) -> _Float16 */
    _Float16 h2 = pir_mix_f16_ints((_Float16)2.5f, 10, (_Float16)1.5f, 3);
    CHECK_EQ_I64((int32_t)((float)h2), 11);

    /* 4. C -> PIR: AAPCS64/SysV _Float16 HFA in regs, spilled to stack, and returned */
    H2 pair = { (_Float16)1.5f, (_Float16)2.5f };
    CHECK_EQ_I64((int32_t)((float)pir_sum_h2(pair)), 4);
    CHECK_EQ_I64((int32_t)((float)pir_sum_h2_spill(1.0, 2.0, 3.0, 4.0, 5.0, 6.0, 7.0, pair)), 4);
    H2 made = pir_make_h2((_Float16)3.5f, (_Float16)4.5f);
    CHECK_EQ_I64((int32_t)((float)made.a * 2.0f), 7);
    CHECK_EQ_I64((int32_t)((float)made.b * 2.0f), 9);

    /* 5. PIR -> C: all shapes including H2 */
    CHECK_EQ_I64(pir_drive_c_f16(), 0);

    printf("PASS\n");
    return 0;
}
