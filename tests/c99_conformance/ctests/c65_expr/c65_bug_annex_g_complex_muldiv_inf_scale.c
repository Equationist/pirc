/*
 * Regression test for GCC PR61859 / PR48814 / PR59592 / LLVM PR14461 & C99 Annex G.5.1:
 *  - Complex multiply with infinity produces complex infinity, not (NaN, NaN)
 *  - Complex finite / infinity produces (0, 0), not (NaN, NaN)
 *  - Complex infinity / finite produces complex infinity, not (NaN, NaN)
 *  - Complex division scales huge/tiny operands (double 1e+-300, float 1e+-30)
 *  - Compile-time constant folding of huge-exponent complex division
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

static float _Complex make_fc(float r, float i) {
    float _Complex z = 0.0f;
    float *p = (float *)&z;
    p[0] = r;
    p[1] = i;
    return z;
}

/* GCC PR48814/PR59592: static constant folding of huge complex division */
static const double _Complex g_scaled_div =
    (1e300 + 1e300 * I) / (1e300 - 1e300 * I); /* 0 + 1i */

int main(void) {
    C99_BEGIN("c65_bug_annex_g_complex_muldiv_inf_scale",
              "GCC PR61859/PR48814: Annex G Inf/NaN mul/div & overflow/underflow scaling");

    C99_CHECK_DBL(creal(g_scaled_div), 0.0, 1e-12);
    C99_CHECK_DBL(cimag(g_scaled_div), 1.0, 1e-12);

    double _Complex inf_r = make_dc(c99_opaque_dbl(INFINITY), c99_opaque_dbl(1.0));
    double _Complex inf_i = make_dc(c99_opaque_dbl(1.0), c99_opaque_dbl(INFINITY));
    double _Complex one = make_dc(c99_opaque_dbl(1.0), c99_opaque_dbl(0.0));
    double _Complex i1 = make_dc(c99_opaque_dbl(1.0), c99_opaque_dbl(1.0));

    /* Complex infinity * finite nonzero -> complex infinity */
    double _Complex m1 = inf_r * one;
    double _Complex m2 = inf_i * one;
    C99_CHECK(isinf(creal(m1)) || isinf(cimag(m1)));
    C99_CHECK(isinf(creal(m2)) || isinf(cimag(m2)));

    /* Finite / complex infinity -> (0, 0) */
    double _Complex d1 = i1 / inf_r;
    double _Complex d2 = i1 / inf_i;
    C99_CHECK_DBL(creal(d1), 0.0, 0.0);
    C99_CHECK_DBL(cimag(d1), 0.0, 0.0);
    C99_CHECK_DBL(creal(d2), 0.0, 0.0);
    C99_CHECK_DBL(cimag(d2), 0.0, 0.0);

    /* Complex infinity / finite nonzero -> complex infinity */
    double _Complex d3 = inf_r / i1;
    C99_CHECK(isinf(creal(d3)) || isinf(cimag(d3)));

    /* Double overflow & underflow scaling */
    double huge = c99_opaque_dbl(1e300);
    double tiny = c99_opaque_dbl(1e-300);
    double _Complex dh = make_dc(huge, huge) / make_dc(huge, -huge);
    double _Complex dt = make_dc(tiny, tiny) / make_dc(tiny, tiny);
    C99_CHECK_DBL(creal(dh), 0.0, 1e-12);
    C99_CHECK_DBL(cimag(dh), 1.0, 1e-12);
    C99_CHECK_DBL(creal(dt), 1.0, 1e-12);
    C99_CHECK_DBL(cimag(dt), 0.0, 1e-12);

    /* Float overflow & underflow scaling */
    float hugef = c99_opaque_flt(1e30f);
    float tinyf = c99_opaque_flt(1e-30f);
    float _Complex fh = make_fc(hugef, hugef) / make_fc(hugef, -hugef);
    float _Complex ft = make_fc(tinyf, tinyf) / make_fc(tinyf, tinyf);
    C99_CHECK_DBL(crealf(fh), 0.0, 1e-5);
    C99_CHECK_DBL(cimagf(fh), 1.0, 1e-5);
    C99_CHECK_DBL(crealf(ft), 1.0, 1e-5);
    C99_CHECK_DBL(cimagf(ft), 0.0, 1e-5);

    /* real / complex infinity -> (0, 0) */
    double _Complex rd = c99_opaque_dbl(2.0) / inf_i;
    C99_CHECK_DBL(creal(rd), 0.0, 0.0);
    C99_CHECK_DBL(cimag(rd), 0.0, 0.0);

    C99_END();
}
