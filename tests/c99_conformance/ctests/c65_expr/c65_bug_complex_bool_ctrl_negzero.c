/*
 * Regression test for GCC PR28901 / complex truthiness & controlling exprs:
 *  - Pure imaginary values (0.0 + y*I, y != 0) MUST test true in if/while/for/do/!/&&/||/?:
 *  - Signed-zero complex (0.0 + (-0.0)*I) tests false and equals (0.0 + 0.0*I)
 *  - NaN imaginary part tests true and != itself
 *  - Mixed-precision complex ternary ?: and real += complex / int += complex
 */
#include "c99_test.h"
#include <complex.h>
#include <math.h>

int main(void) {
    C99_BEGIN("c65_bug_complex_bool_ctrl_negzero",
              "GCC PR28901: complex truthiness, loops, !/&&/||, signed zero, mixed ternary");

    double _Complex pure_i = 0.0 + c99_opaque_dbl(1.0) * I;
    double _Complex zero_p = 0.0 + c99_opaque_dbl(0.0) * I;
    double _Complex zero_n = conj(zero_p); /* (+0.0, -0.0) */
    double _Complex nan_i = 0.0 + c99_opaque_dbl(nan("")) * I;

    /* Truthiness in if / ! / && / || / ?: */
    int hit_if = 0;
    if (pure_i) {
        hit_if = 1;
    }
    C99_CHECK_EQ(hit_if, 1);
    C99_CHECK_EQ(!pure_i, 0);
    C99_CHECK_EQ(!zero_p, 1);
    C99_CHECK_EQ(!zero_n, 1);
    C99_CHECK_EQ(!!nan_i, 1);
    C99_CHECK_EQ((pure_i && (0.0 + 2.0 * I)), 1);
    C99_CHECK_EQ((zero_n || pure_i), 1);
    C99_CHECK_EQ((zero_n && pure_i), 0);
    C99_CHECK_EQ((pure_i ? 11 : 22), 11);
    C99_CHECK_EQ((zero_n ? 11 : 22), 22);

    /* Signed zero & NaN equality */
    C99_CHECK(zero_p == zero_n);
    C99_CHECK(!(zero_p != zero_n));
    C99_CHECK(!(nan_i == nan_i));
    C99_CHECK(nan_i != nan_i);

    /* Loop controlling expressions with pure imaginary countdown */
    int cnt = 0;
    double _Complex w = 0.0 + c99_opaque_dbl(4.0) * I;
    while (w) {
        w -= 1.0 * I;
        cnt++;
    }
    C99_CHECK_EQ(cnt, 4);

    int fcnt = 0;
    for (float _Complex fw = 0.0f + c99_opaque_flt(3.0f) * I; fw; fw -= 1.0f * I) {
        fcnt++;
    }
    C99_CHECK_EQ(fcnt, 3);

    /* Mixed float _Complex / double _Complex ternary ?: */
    int sel = c99_opaque_int(1);
    double _Complex mt = sel ? (1.0f + 2.0f * I) : (3.0 + 4.0 * I);
    C99_CHECK_EQ(sizeof(sel ? (1.0f + 2.0f * I) : (3.0 + 4.0 * I)), sizeof(double _Complex));
    C99_CHECK_DBL(creal(mt), 1.0, 1e-6);
    C99_CHECK_DBL(cimag(mt), 2.0, 1e-6);

    /* Compound assignment of complex into real & integer lhs */
    int iv = c99_opaque_int(10);
    iv += (3.5 + 99.0 * I);
    C99_CHECK_EQ(iv, 13);

    double dv = c99_opaque_dbl(2.5);
    dv *= (4.0 + 7.0 * I); /* real(2.5 * (4+7i)) = 10.0 */
    C99_CHECK_DBL(dv, 10.0, 0.0);

    C99_END();
}
