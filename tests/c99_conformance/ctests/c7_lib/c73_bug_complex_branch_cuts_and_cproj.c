/*
 * Regression test for ISO C99 Annex G.6 complex branch cuts, conj signed zero,
 * cproj Riemann-sphere projection, and cabs overflow/underflow/Inf-NaN rules.
 */
#include "c99_test.h"
#include <complex.h>
#include <math.h>

static double _Complex make_dc(double r, double i) {
    double _Complex z = 0.0;
    double *p = (double *)&z;
    p[0] = r;
    p[1] = i;
    return z;
}

int main(void) {
    C99_BEGIN("c73_bug_complex_branch_cuts_and_cproj",
              "C99 Annex G.6: csqrt/clog branch cuts, conj -0.0, cproj, cabs Inf/NaN");

    /* Branch cut along negative real axis: (-1, +0.0) vs (-1, -0.0) */
    double _Complex m1p = make_dc(c99_opaque_dbl(-1.0), c99_opaque_dbl(0.0));
    double _Complex m1n = make_dc(c99_opaque_dbl(-1.0), -c99_opaque_dbl(0.0));

    double _Complex sp = csqrt(m1p);
    double _Complex sn = csqrt(m1n);
    C99_CHECK_DBL(creal(sp), 0.0, 1e-12);
    C99_CHECK_DBL(cimag(sp), 1.0, 1e-12);
    C99_CHECK_DBL(creal(sn), 0.0, 1e-12);
    C99_CHECK_DBL(cimag(sn), -1.0, 1e-12);

    double _Complex lp = clog(m1p);
    double _Complex ln = clog(m1n);
    C99_CHECK_DBL(creal(lp), 0.0, 1e-12);
    C99_CHECK_DBL(cimag(lp), 3.14159265358979323846, 1e-12);
    C99_CHECK_DBL(creal(ln), 0.0, 1e-12);
    C99_CHECK_DBL(cimag(ln), -3.14159265358979323846, 1e-12);

    /* conj preserves negated zero sign */
    double _Complex cj1 = conj(make_dc(1.0, 0.0));
    double _Complex cj2 = conj(make_dc(1.0, -0.0));
    C99_CHECK(cimag(cj1) == 0.0 && signbit(cimag(cj1)) != 0);
    C99_CHECK(cimag(cj2) == 0.0 && signbit(cimag(cj2)) == 0);

    /* cproj projects all complex infinities to (+Inf, copysign(0.0, im)) */
    double _Complex p1 = cproj(make_dc(INFINITY, -3.0));
    double _Complex p2 = cproj(make_dc(-INFINITY, 3.0));
    double _Complex p3 = cproj(make_dc(3.0, -INFINITY));
    double _Complex p4 = cproj(make_dc(nan(""), INFINITY));
    C99_CHECK(isinf(creal(p1)) && creal(p1) > 0.0 && cimag(p1) == 0.0 && signbit(cimag(p1)) != 0);
    C99_CHECK(isinf(creal(p2)) && creal(p2) > 0.0 && cimag(p2) == 0.0 && signbit(cimag(p2)) == 0);
    C99_CHECK(isinf(creal(p3)) && creal(p3) > 0.0 && cimag(p3) == 0.0 && signbit(cimag(p3)) != 0);
    C99_CHECK(isinf(creal(p4)) && creal(p4) > 0.0 && cimag(p4) == 0.0 && signbit(cimag(p4)) == 0);

    /* cabs overflow/underflow safety & Annex G cabs(NaN + Inf*I) == +Inf */
    double a_huge = cabs(make_dc(c99_opaque_dbl(1e300), c99_opaque_dbl(1e300)));
    double a_tiny = cabs(make_dc(c99_opaque_dbl(1e-300), c99_opaque_dbl(1e-300)));
    double a_infnan = cabs(make_dc(c99_opaque_dbl(nan("")), c99_opaque_dbl(-INFINITY)));
    C99_CHECK(isfinite(a_huge) && a_huge > 1.4e300 && a_huge < 1.5e300);
    C99_CHECK(a_tiny > 1.4e-300 && a_tiny < 1.5e-300);
    C99_CHECK(isinf(a_infnan) && a_infnan > 0.0);

    C99_END();
}
