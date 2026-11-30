#include "interop.h"
#include <math.h>

float _Complex clang_a64_hfa_exhaust(float lead,
                                     float _Complex z1, float _Complex z2,
                                     float _Complex z3, float _Complex z4,
                                     float tail) {
    return (lead + tail) + z1 + z2 + z3 + z4;
}

float _Complex clang_cf9_exhaust(float _Complex z1, float _Complex z2,
                                 float _Complex z3, float _Complex z4,
                                 float _Complex z5, float _Complex z6,
                                 float _Complex z7, float _Complex z8,
                                 float _Complex z9) {
    return z1 + z2 + z3 + z4 + z5 + z6 + z7 + z8 + z9;
}

double _Complex clang_cd5_exhaust(double _Complex z1, double _Complex z2,
                                  double _Complex z3, double _Complex z4,
                                  double _Complex z5) {
    return z1 + z2 + z3 + z4 + z5;
}

int clang_call_slimcc_exhaust(void) {
    float _Complex r1 = slimcc_a64_hfa_exhaust(
        10.0f,
        1.0f + 2.0f * I, 3.0f + 4.0f * I,
        5.0f + 6.0f * I, 7.0f + 8.0f * I,
        20.0f
    );
    if (fabsf(crealf(r1) - 46.0f) > 1e-5f || fabsf(cimagf(r1) - 20.0f) > 1e-5f)
        return 1;
    float _Complex r2 = slimcc_cf9_exhaust(
        1.0f + 1.0f * I, 2.0f + 2.0f * I, 3.0f + 3.0f * I,
        4.0f + 4.0f * I, 5.0f + 5.0f * I, 6.0f + 6.0f * I,
        7.0f + 7.0f * I, 8.0f + 8.0f * I, 9.0f + 9.0f * I
    );
    if (fabsf(crealf(r2) - 45.0f) > 1e-5f || fabsf(cimagf(r2) - 45.0f) > 1e-5f)
        return 2;
    return 0;
}
