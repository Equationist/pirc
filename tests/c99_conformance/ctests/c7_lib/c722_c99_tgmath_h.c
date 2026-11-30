/*
 * ISO C99 §7.22 (<tgmath.h>): Type-generic math dispatch for real, integer
 * (promoted to double), and complex types, return-type checks via sizeof,
 * and single-evaluation of arguments with side effects.
 */
#include "c99_test.h"
#include <tgmath.h>

int main(void) {
    C99_BEGIN("c722_c99_tgmath_h", "C99 <tgmath.h> type-generic dispatch, promotions, single-eval");

    float f = c99_opaque_flt(4.0f);
    double d = c99_opaque_dbl(9.0);
    int n = c99_opaque_int(16);
    float complex fc = c99_opaque_flt(3.0f) + c99_opaque_flt(4.0f) * I;
    double complex dc = c99_opaque_dbl(3.0) + c99_opaque_dbl(4.0) * I;

    /* Return-type dispatch via sizeof (§7.22p3) */
    C99_CHECK_EQ(sizeof(sqrt(f)), sizeof(float));
    C99_CHECK_EQ(sizeof(sqrt(d)), sizeof(double));
    C99_CHECK_EQ(sizeof(sqrt(n)), sizeof(double)); /* integer promotes to double */
    C99_CHECK_EQ(sizeof(sqrt(fc)), sizeof(float complex));
    C99_CHECK_EQ(sizeof(sqrt(dc)), sizeof(double complex));

    /* fabs -> fabsf / fabs / cabsf / cabs */
    C99_CHECK_EQ(sizeof(fabs(f)), sizeof(float));
    C99_CHECK_EQ(sizeof(fabs(fc)), sizeof(float));
    C99_CHECK_EQ(sizeof(fabs(dc)), sizeof(double));
    C99_CHECK_DBL(fabs(fc), 5.0, 1e-5);
    C99_CHECK_DBL(fabs(dc), 5.0, 1e-12);

    /* Multi-argument promotion rules: (float, int) -> double, (float complex, int) -> double complex */
    C99_CHECK_EQ(sizeof(pow(f, 2.0f)), sizeof(float));
    C99_CHECK_EQ(sizeof(pow(f, n)), sizeof(double));
    C99_CHECK_EQ(sizeof(pow(fc, 2.0f)), sizeof(float complex));
    C99_CHECK_EQ(sizeof(pow(fc, 2)), sizeof(double complex));
    C99_CHECK_EQ(sizeof(hypot(3.0f, 4.0f)), sizeof(float));
    C99_CHECK_EQ(sizeof(hypot(3.0f, 4)), sizeof(double));

    /* Numerical values */
    C99_CHECK_DBL(sqrt(f), 2.0, 1e-6);
    C99_CHECK_DBL(sqrt(d), 3.0, 1e-12);
    C99_CHECK_DBL(sqrt(n), 4.0, 1e-12);
    C99_CHECK_DBL(creal(exp(0.0 + 0.0 * I)), 1.0, 1e-12);
    C99_CHECK_DBL(crealf(conj(fc)), 3.0, 0.0);
    C99_CHECK_DBL(cimagf(conj(fc)), -4.0, 0.0);
    C99_CHECK_DBL(fma(2.0f, 3.0f, 4.0f), 10.0, 1e-6);

    /* Single-evaluation guarantee on argument with side effects */
    double vals[3] = { 4.0, 9.0, 16.0 };
    int idx = 0;
    double r = sqrt(vals[idx++]);
    C99_CHECK_DBL(r, 2.0, 1e-12);
    C99_CHECK_EQ(idx, 1);

    C99_END();
}
