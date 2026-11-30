/*
 * ISO C99 §6.2.5 / §6.5.2.2 / §7.3: Bidirectional slimcc-pir <-> clang
 * _Complex ABI conformance test (ARM64 HFA & SysV AMD64 SSE).
 */
#include "c99_test.h"
#include "interop.h"

float _Complex slimcc_cf_scale(float _Complex z, float k) {
    return z * k;
}

double _Complex slimcc_cd_div(double _Complex a, double _Complex b) {
    return a / b;
}

struct ComplexHfa slimcc_hfa_make(float _Complex a, float _Complex b) {
    struct ComplexHfa h = { a, b };
    return h;
}

int main(void) {
    C99_BEGIN("l67_pos_c99_complex_abi_interop", "Bidirectional slimcc-pir <-> clang C99 _Complex ABI");

    float _Complex cf = clang_cf_add(1.5f + 2.5f * I, 3.0f - 0.5f * I);
    C99_CHECK_DBL(crealf(cf), 4.5, 1e-6);
    C99_CHECK_DBL(cimagf(cf), 2.0, 1e-6);

    double _Complex cd = clang_cd_mul(3.0 + 4.0 * I, 1.0 - 2.0 * I);
    C99_CHECK_DBL(creal(cd), 11.0, 1e-12);
    C99_CHECK_DBL(cimag(cd), -2.0, 1e-12);

#if !defined(__x86_64__)
    long double _Complex cld = clang_cld_sub(5.0L + 6.0L * I, 2.0L + 1.0L * I);
    C99_CHECK_DBL((double)creall(cld), 3.0, 1e-12);
    C99_CHECK_DBL((double)cimagl(cld), 5.0, 1e-12);
#endif

    /* Stack-spilled complex parameters (6 x double _Complex = 12 FP regs > 8) */
    double _Complex sp = clang_cd_spill(
        1.0 + 2.0 * I, 3.0 + 4.0 * I, 5.0 + 6.0 * I,
        7.0 + 8.0 * I, 9.0 + 10.0 * I, 11.0 + 12.0 * I
    );
    C99_CHECK_DBL(creal(sp), 36.0, 1e-12);
    C99_CHECK_DBL(cimag(sp), 42.0, 1e-12);

    /* HFA of 2 x float _Complex (= 4 floats) */
    struct ComplexHfa h = { 1.0f + 2.0f * I, 3.0f + 4.0f * I };
    struct ComplexHfa hs = clang_hfa_swap(h);
    C99_CHECK_DBL(crealf(hs.a), 3.0, 1e-6);
    C99_CHECK_DBL(cimagf(hs.a), 4.0, 1e-6);
    C99_CHECK_DBL(crealf(hs.b), 1.0, 1e-6);
    C99_CHECK_DBL(cimagf(hs.b), 2.0, 1e-6);

    /* Mixed int + double _Complex struct */
    struct ComplexMixed m = { 7, 2.0 + 3.0 * I };
    struct ComplexMixed m2 = clang_mixed_inc(m);
    C99_CHECK_EQ(m2.tag, 8);
    C99_CHECK_DBL(creal(m2.z), 3.0, 1e-12);
    C99_CHECK_DBL(cimag(m2.z), 5.0, 1e-12);

    /* Variadic passing: float _Complex MUST NOT promote to double _Complex (C99 §6.5.2.2p6) */
    double _Complex vs = clang_va_sum(2, (float _Complex)(1.5f + 2.5f * I), (double _Complex)(10.0 + 20.0 * I));
    C99_CHECK_DBL(creal(vs), 11.5, 1e-6);
    C99_CHECK_DBL(cimag(vs), 22.5, 1e-6);

    /* Clang calling back into slimcc-pir functions */
    C99_CHECK_EQ(clang_verify_slimcc_callbacks(), 0);

    C99_END();
}
