/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Embedded C Benchmark 17: libfixmath Q16.16 Fixed-Point Math Library (MIT)
 *   Upstream: PetteriAimonen/libfixmath (freestanding Q16.16 trig, sqrt, exp,
 *   log, mul, div for MCU control and sensor pipelines without hardware FPU).
 */

#include "emb_bench.h"

#define FIXMATH_NO_CACHE 1
#define FIXMATH_NO_64BIT 0
#define FIXMATH_NO_HARD_DIVISION 1
#define FIXMATH_FUNC_ATTRS

#include "../.upstream/emb_libfixmath/uint32.c"
#include "../.upstream/emb_libfixmath/fix16.c"
#include "../.upstream/emb_libfixmath/fix16_sqrt.c"
#include "../.upstream/emb_libfixmath/fix16_trig.c"
#include "../.upstream/emb_libfixmath/fix16_exp.c"

#if EMB_TINY
#define STEPS 24
#else
#define STEPS 160
#endif

int main(void) {
    uint32_t chk = UINT32_C(2166136261);
    fix16_t angle = -fix16_pi;
    const fix16_t step = fix16_div(fix16_mul(fix16_pi, fix16_from_int(2)),
                                   fix16_from_int(STEPS));

    for (int i = 0; i < STEPS; ++i) {
        fix16_t s = fix16_sin(angle);
        fix16_t c = fix16_cos(angle);
        fix16_t mag = fix16_sqrt(fix16_add(fix16_mul(s, s), fix16_mul(c, c)));
        fix16_t at = fix16_atan2(s, c);
        fix16_t e = fix16_exp(fix16_mul(s, fix16_from_int(2)));
        fix16_t lg = fix16_log(fix16_add(fix16_abs(e), fix16_one));
        fix16_t mix = fix16_add(fix16_add(s, c), fix16_add(mag, fix16_add(at, lg)));
        chk = emb_fnv1a_u32(chk, (uint32_t)mix);
        angle = fix16_add(angle, step);
    }
    emb_print_chk(chk);
    return 0;
}
