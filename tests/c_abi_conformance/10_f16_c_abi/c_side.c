/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "common.h"

/* Implemented in PIR */
extern int32_t  pir_take_f16_int(_Float16 h, int32_t x);
extern _Float16 pir_ret_f16(int32_t x);
extern _Float16 pir_mix_f16_ints(_Float16 a, int32_t x, _Float16 b, int32_t y);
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

    /* 4. PIR -> C: all three shapes */
    CHECK_EQ_I64(pir_drive_c_f16(), 0);

    printf("PASS\n");
    return 0;
}
