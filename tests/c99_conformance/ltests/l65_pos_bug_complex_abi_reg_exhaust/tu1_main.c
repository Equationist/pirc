/*
 * Regression test for GCC PR41512 / LLVM PR12207:
 * Complex ABI FP-register exhaustion (AAPCS64 HFA all-or-nothing spill &
 * SysV AMD64 packed 8B float _Complex vs 16B double _Complex spill),
 * verified bidirectionally against clang -std=c99.
 */
#include "c99_test.h"
#include "interop.h"

float _Complex slimcc_a64_hfa_exhaust(float lead,
                                      float _Complex z1, float _Complex z2,
                                      float _Complex z3, float _Complex z4,
                                      float tail) {
    return (lead + tail) + z1 + z2 + z3 + z4;
}

float _Complex slimcc_cf9_exhaust(float _Complex z1, float _Complex z2,
                                  float _Complex z3, float _Complex z4,
                                  float _Complex z5, float _Complex z6,
                                  float _Complex z7, float _Complex z8,
                                  float _Complex z9) {
    return z1 + z2 + z3 + z4 + z5 + z6 + z7 + z8 + z9;
}

int main(void) {
    C99_BEGIN("l65_pos_bug_complex_abi_reg_exhaust",
              "GCC PR41512/LLVM PR12207: complex FP-reg exhaustion & all-or-nothing spill");

    float _Complex r1 = clang_a64_hfa_exhaust(
        10.0f,
        1.0f + 2.0f * I, 3.0f + 4.0f * I,
        5.0f + 6.0f * I, 7.0f + 8.0f * I,
        20.0f
    );
    C99_CHECK_DBL(crealf(r1), 46.0, 1e-5);
    C99_CHECK_DBL(cimagf(r1), 20.0, 1e-5);

    float _Complex r2 = clang_cf9_exhaust(
        1.0f + 1.0f * I, 2.0f + 2.0f * I, 3.0f + 3.0f * I,
        4.0f + 4.0f * I, 5.0f + 5.0f * I, 6.0f + 6.0f * I,
        7.0f + 7.0f * I, 8.0f + 8.0f * I, 9.0f + 9.0f * I
    );
    C99_CHECK_DBL(crealf(r2), 45.0, 1e-5);
    C99_CHECK_DBL(cimagf(r2), 45.0, 1e-5);

    double _Complex r3 = clang_cd5_exhaust(
        1.0 + 10.0 * I, 2.0 + 20.0 * I, 3.0 + 30.0 * I,
        4.0 + 40.0 * I, 5.0 + 50.0 * I
    );
    C99_CHECK_DBL(creal(r3), 15.0, 1e-12);
    C99_CHECK_DBL(cimag(r3), 150.0, 1e-12);

    C99_CHECK_EQ(clang_call_slimcc_exhaust(), 0);

    C99_END();
}
