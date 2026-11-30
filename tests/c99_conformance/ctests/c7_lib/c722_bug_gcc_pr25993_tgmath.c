/*
 * Regression test for GCC PR25993 & C99 §7.22 (<tgmath.h>):
 *  - Complex-only macros (creal, cimag, conj, carg, cproj) on real & int args
 *  - Non-generic int/long/int* arguments (frexp, ldexp, scalbn, scalbln, remquo)
 *    must NOT promote a float generic argument to double
 *  - 3-argument promotion (fma(float, float, int) -> double)
 *  - Nested type-generic invocations
 */
#include "c99_test.h"
#include <tgmath.h>

int main(void) {
    C99_BEGIN("c722_bug_gcc_pr25993_tgmath",
              "GCC PR25993: <tgmath.h> real-to-complex, non-generic params, nested dispatch");

    int e = 0, q = 0;
    float f = c99_opaque_flt(4.0f);

    /* Non-generic parameters must NOT widen float to double */
    C99_CHECK_EQ(sizeof(frexp(f, &e)), sizeof(float));
    C99_CHECK_EQ(sizeof(ldexp(1.0f, 3)), sizeof(float));
    C99_CHECK_EQ(sizeof(scalbn(1.0f, 3)), sizeof(float));
    C99_CHECK_EQ(sizeof(scalbln(1.0f, 3L)), sizeof(float));
    C99_CHECK_EQ(sizeof(remquo(5.0f, 2.0f, &q)), sizeof(float));

    float fr = frexp(f, &e);
    C99_CHECK_DBL(fr, 0.5, 0.0);
    C99_CHECK_EQ(e, 3);
    C99_CHECK_DBL(ldexp(1.0f, 3), 8.0, 0.0);
    C99_CHECK_DBL(scalbn(1.5f, 2), 6.0, 0.0);
    C99_CHECK_DBL(scalbln(1.5f, 2L), 6.0, 0.0);
    C99_CHECK_DBL(remquo(5.0f, 2.0f, &q), 1.0, 0.0);
    C99_CHECK_EQ(q, 2);

    /* Complex-only macros applied to real float & integer arguments */
    C99_CHECK_EQ(sizeof(creal(5.0f)), sizeof(float));
    C99_CHECK_EQ(sizeof(creal(5)), sizeof(double));
    C99_CHECK_EQ(sizeof(cimag(5.0f)), sizeof(float));
    C99_CHECK_EQ(sizeof(cimag(5)), sizeof(double));
    C99_CHECK_EQ(sizeof(conj(5.0f)), sizeof(float complex));
    C99_CHECK_EQ(sizeof(conj(5)), sizeof(double complex));
    C99_CHECK_EQ(sizeof(carg(-1.0f)), sizeof(float));
    C99_CHECK_EQ(sizeof(cproj(1.0f)), sizeof(float complex));

    C99_CHECK_DBL(creal(5.0f), 5.0, 0.0);
    C99_CHECK_DBL(cimag(5.0f), 0.0, 0.0);
    C99_CHECK_DBL(crealf(conj(5.0f)), 5.0, 0.0);
    C99_CHECK_DBL(carg(-1.0f), 3.14159265358979323846, 1e-5);

    /* 3-argument promotion rules */
    C99_CHECK_EQ(sizeof(fma(1.0f, 2.0f, 3.0f)), sizeof(float));
    C99_CHECK_EQ(sizeof(fma(1.0f, 2.0f, 3)), sizeof(double));
    C99_CHECK_DBL(fma(2.0f, 3.0f, 4), 10.0, 0.0);

    /* Nested type-generic expressions */
    float complex fz = c99_opaque_flt(3.0f) + c99_opaque_flt(4.0f) * I;
    C99_CHECK_EQ(sizeof(sqrt(fabs(pow(fz, 2.0f)))), sizeof(float));
    C99_CHECK_DBL(sqrt(fabs(pow(fz, 2.0f))), 5.0, 1e-4);

    C99_END();
}
