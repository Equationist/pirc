#include "interop.h"
#include <math.h>
#include <stdarg.h>

float _Complex clang_cf_add(float _Complex a, float _Complex b) {
    return a + b;
}

double _Complex clang_cd_mul(double _Complex a, double _Complex b) {
    return a * b;
}

long double _Complex clang_cld_sub(long double _Complex a, long double _Complex b) {
    return a - b;
}

double _Complex clang_cd_spill(double _Complex a, double _Complex b,
                               double _Complex c, double _Complex d,
                               double _Complex e, double _Complex f) {
    return a + b + c + d + e + f;
}

struct ComplexHfa clang_hfa_swap(struct ComplexHfa h) {
    struct ComplexHfa r = { h.b, h.a };
    return r;
}

struct ComplexMixed clang_mixed_inc(struct ComplexMixed m) {
    struct ComplexMixed r = { m.tag + 1, m.z + (1.0 + 2.0 * I) };
    return r;
}

double _Complex clang_va_sum(int n, ...) {
    va_list ap;
    va_start(ap, n);
    float _Complex fz = va_arg(ap, float _Complex);
    double _Complex dz = va_arg(ap, double _Complex);
    va_end(ap);
    return (double _Complex)fz + dz;
}

int clang_verify_slimcc_callbacks(void) {
    float _Complex f = slimcc_cf_scale(2.0f - 3.0f * I, 4.0f);
    if (fabsf(crealf(f) - 8.0f) > 1e-6f || fabsf(cimagf(f) - (-12.0f)) > 1e-6f)
        return 1;
    double _Complex d = slimcc_cd_div(11.0 - 2.0 * I, 1.0 - 2.0 * I);
    if (fabs(creal(d) - 3.0) > 1e-12 || fabs(cimag(d) - 4.0) > 1e-12)
        return 2;
    struct ComplexHfa h = slimcc_hfa_make(5.0f + 6.0f * I, 7.0f + 8.0f * I);
    if (fabsf(crealf(h.a) - 5.0f) > 1e-6f || fabsf(cimagf(h.b) - 8.0f) > 1e-6f)
        return 3;
    return 0;
}
