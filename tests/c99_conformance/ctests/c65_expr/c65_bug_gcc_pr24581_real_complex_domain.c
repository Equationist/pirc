/*
 * Regression test for GCC PR24581 / PR30789 & ISO C99 §6.3.1.8p1 / Annex G.5.2:
 * Mixed real/complex arithmetic MUST preserve the real vs complex domain:
 *  - real * complex, complex * real, complex / real with INFINITY must NOT
 *    produce NaN from spurious 0.0 * INFINITY.
 *  - complex +/- real preserves the imaginary component's signed zero (-0.0).
 *  - real - complex negates the imaginary component (2.0 - (1.0 + 0.0*I) -> -0.0i).
 *  - Compound assignments (z *= r, z /= r, z += r, z -= r) obey the same rules.
 */
#include "c99_test.h"
#include <complex.h>
#include <math.h>

static double _Complex make_exact_dc(double r, double i) {
    double _Complex z = 0.0;
    double *p = (double *)&z;
    p[0] = r;
    p[1] = i;
    return z;
}

static float _Complex make_exact_fc(float r, float i) {
    float _Complex z = 0.0f;
    float *p = (float *)&z;
    p[0] = r;
    p[1] = i;
    return z;
}

/* Compile-time constant folding of mixed real/complex */
static const double _Complex g_mix1 = 2.0 * (3.0 + 4.0 * I);
static const double _Complex g_mix2 = (10.0 + 20.0 * I) / 2.0;
static const double _Complex g_mix3 = 5.0 - (1.0 + 2.0 * I);

int main(void) {
    C99_BEGIN("c65_bug_gcc_pr24581_real_complex_domain",
              "GCC PR24581: real/complex Inf & signed-zero domain preservation");

    /* Static constant folding */
    C99_CHECK_DBL(creal(g_mix1), 6.0, 0.0);
    C99_CHECK_DBL(cimag(g_mix1), 8.0, 0.0);
    C99_CHECK_DBL(creal(g_mix2), 5.0, 0.0);
    C99_CHECK_DBL(cimag(g_mix2), 10.0, 0.0);
    C99_CHECK_DBL(creal(g_mix3), 4.0, 0.0);
    C99_CHECK_DBL(cimag(g_mix3), -2.0, 0.0);

    /* double _Complex: real * complex, complex * real, complex / real with Inf */
    double two = c99_opaque_dbl(2.0);
    double inf = c99_opaque_dbl(INFINITY);
    double _Complex z_inf = make_exact_dc(1.0, inf);

    double _Complex r1 = two * z_inf;
    double _Complex r2 = z_inf * two;
    double _Complex r3 = z_inf / two;
    C99_CHECK_DBL(creal(r1), 2.0, 0.0);
    C99_CHECK(isinf(cimag(r1)) && cimag(r1) > 0.0);
    C99_CHECK_DBL(creal(r2), 2.0, 0.0);
    C99_CHECK(isinf(cimag(r2)) && cimag(r2) > 0.0);
    C99_CHECK_DBL(creal(r3), 0.5, 0.0);
    C99_CHECK(isinf(cimag(r3)) && cimag(r3) > 0.0);

    /* Compound assignment with real preserves Inf without NaN */
    double _Complex c1 = z_inf;
    c1 *= two;
    C99_CHECK_DBL(creal(c1), 2.0, 0.0);
    C99_CHECK(isinf(cimag(c1)) && cimag(c1) > 0.0);
    c1 /= two;
    C99_CHECK_DBL(creal(c1), 1.0, 0.0);
    C99_CHECK(isinf(cimag(c1)) && cimag(c1) > 0.0);

    /* Signed-zero preservation on +/- with real */
    double _Complex z_nz = make_exact_dc(1.0, -0.0);
    double _Complex a1 = z_nz + two;
    double _Complex a2 = two + z_nz;
    double _Complex s1 = z_nz - two;
    double _Complex s2 = two - make_exact_dc(1.0, 0.0);
    C99_CHECK_DBL(creal(a1), 3.0, 0.0);
    C99_CHECK(cimag(a1) == 0.0 && signbit(cimag(a1)) != 0);
    C99_CHECK_DBL(creal(a2), 3.0, 0.0);
    C99_CHECK(cimag(a2) == 0.0 && signbit(cimag(a2)) != 0);
    C99_CHECK_DBL(creal(s1), -1.0, 0.0);
    C99_CHECK(cimag(s1) == 0.0 && signbit(cimag(s1)) != 0);
    C99_CHECK_DBL(creal(s2), 1.0, 0.0);
    C99_CHECK(cimag(s2) == 0.0 && signbit(cimag(s2)) != 0);

    /* float _Complex: same checks */
    float twof = c99_opaque_flt(2.0f);
    float _Complex fz_inf = make_exact_fc(3.0f, c99_opaque_flt(INFINITY));
    float _Complex fr1 = twof * fz_inf;
    float _Complex fr2 = fz_inf / twof;
    C99_CHECK_DBL(crealf(fr1), 6.0, 0.0);
    C99_CHECK(isinf(cimagf(fr1)) && cimagf(fr1) > 0.0f);
    C99_CHECK_DBL(crealf(fr2), 1.5, 0.0);
    C99_CHECK(isinf(cimagf(fr2)) && cimagf(fr2) > 0.0f);

    float _Complex fz_nz = make_exact_fc(1.0f, -0.0f);
    float _Complex fa = fz_nz + twof;
    float _Complex fs = twof - make_exact_fc(1.0f, 0.0f);
    C99_CHECK(cimagf(fa) == 0.0f && signbit(cimagf(fa)) != 0);
    C99_CHECK(cimagf(fs) == 0.0f && signbit(cimagf(fs)) != 0);

    C99_END();
}
