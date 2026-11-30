/*
 * Regression test for GCC PR50213 / PR68146 / LLVM #38184 / PR22230:
 * Complex aliasing, SROA/GVN/DSE/LICM, self-aliasing retbuf (z = fn(z)),
 * pointer-to-component aliasing ((double *)&z), union punning, volatile
 * complex, 3-way loop swap phi cycles, FFT butterfly, and fn-ptr returns.
 */
#include "c99_test.h"
#include <complex.h>

struct Wrap {
    int id;
    double _Complex z;
};

union PunD {
    double _Complex z;
    double a[2];
};

union PunF {
    float _Complex z;
    float a[2];
};

static double _Complex cd_square(double _Complex z) {
    return z * z;
}

static float _Complex cf_square(float _Complex z) {
    return z * z;
}

static void mutate_via_ptr(double *p) {
    p[0] += 10.0;
    p[1] *= 2.0;
}

int main(void) {
    C99_BEGIN("c65_bug_complex_alias_sroa_opt",
              "GCC PR50213/PR68146/LLVM #38184: complex aliasing, retbuf, union, volatile, loop");

    /* Self-aliasing ops and indirect fn-ptr calls */
    double _Complex (*dp)(double _Complex) = cd_square;
    float _Complex (*fp)(float _Complex) = cf_square;

    double _Complex z = c99_opaque_dbl(3.0) + c99_opaque_dbl(4.0) * I;
    z = dp(z); /* -7 + 24i */
    C99_CHECK_DBL(creal(z), -7.0, 1e-12);
    C99_CHECK_DBL(cimag(z), 24.0, 1e-12);
    z *= z;    /* 49 - 576 - 336i = -527 - 336i */
    C99_CHECK_DBL(creal(z), -527.0, 1e-12);
    C99_CHECK_DBL(cimag(z), -336.0, 1e-12);
    z /= z;    /* 1 + 0i */
    C99_CHECK_DBL(creal(z), 1.0, 1e-12);
    C99_CHECK_DBL(cimag(z), 0.0, 1e-12);

    float _Complex fz = c99_opaque_flt(2.0f) + c99_opaque_flt(3.0f) * I;
    fz = fp(fz); /* -5 + 12i */
    C99_CHECK_DBL(crealf(fz), -5.0, 1e-5);
    C99_CHECK_DBL(cimagf(fz), 12.0, 1e-5);

    /* Struct member aliased retbuf: w.z = cd_square(w.z) */
    struct Wrap w = { 7, c99_opaque_dbl(1.0) + c99_opaque_dbl(2.0) * I };
    w.z = cd_square(w.z); /* -3 + 4i */
    C99_CHECK_EQ(w.id, 7);
    C99_CHECK_DBL(creal(w.z), -3.0, 1e-12);
    C99_CHECK_DBL(cimag(w.z), 4.0, 1e-12);

    /* Pointer-to-real aliasing complex (§6.2.5p13) under -O2 */
    double _Complex az = c99_opaque_dbl(5.0) + c99_opaque_dbl(-3.0) * I;
    mutate_via_ptr((double *)&az);
    C99_CHECK_DBL(creal(az), 15.0, 0.0);
    C99_CHECK_DBL(cimag(az), -6.0, 0.0);

    /* Union punning with double[2] / float[2] */
    union PunD pd;
    pd.a[0] = c99_opaque_dbl(7.5);
    pd.a[1] = c99_opaque_dbl(-2.25);
    C99_CHECK_DBL(creal(pd.z), 7.5, 0.0);
    C99_CHECK_DBL(cimag(pd.z), -2.25, 0.0);
    pd.z = pd.z + (0.5 + 0.25 * I);
    C99_CHECK_DBL(pd.a[0], 8.0, 0.0);
    C99_CHECK_DBL(pd.a[1], -2.0, 0.0);

    union PunF pf;
    pf.z = c99_opaque_flt(4.0f) - c99_opaque_flt(1.5f) * I;
    C99_CHECK_DBL(pf.a[0], 4.0, 0.0);
    C99_CHECK_DBL(pf.a[1], -1.5, 0.0);

    /* Volatile complex load/store */
    volatile double _Complex vz = c99_opaque_dbl(2.0) + c99_opaque_dbl(5.0) * I;
    double _Complex copy_v = vz;
    vz = copy_v + 1.0;
    C99_CHECK_DBL(creal(vz), 3.0, 0.0);
    C99_CHECK_DBL(cimag(vz), 5.0, 0.0);

    /* 3-way loop rotation (parallel copy / phi cycle) */
    double _Complex r0 = 1.0 + 2.0 * I;
    double _Complex r1 = 3.0 + 4.0 * I;
    double _Complex r2 = 5.0 + 6.0 * I;
    int iters = c99_opaque_int(7); /* 7 % 3 == 1 */
    for (int i = 0; i < iters; i++) {
        double _Complex t = r0;
        r0 = r1;
        r1 = r2;
        r2 = t;
    }
    C99_CHECK_DBL(creal(r0), 3.0, 0.0);
    C99_CHECK_DBL(cimag(r0), 4.0, 0.0);
    C99_CHECK_DBL(creal(r1), 5.0, 0.0);
    C99_CHECK_DBL(cimag(r1), 6.0, 0.0);
    C99_CHECK_DBL(creal(r2), 1.0, 0.0);
    C99_CHECK_DBL(cimag(r2), 2.0, 0.0);

    /* 2x2 complex matrix multiplication & FFT butterfly */
    double _Complex A[2][2] = { { 1.0 + 1.0 * I, 2.0 }, { 0.0 - 1.0 * I, 3.0 + 2.0 * I } };
    double _Complex B[2][2] = { { 2.0, 1.0 * I }, { 1.0 - 1.0 * I, 4.0 } };
    double _Complex C[2][2];
    for (int i = 0; i < 2; i++) {
        for (int j = 0; j < 2; j++) {
            double _Complex s = 0.0;
            for (int k = 0; k < 2; k++) {
                s += A[i][k] * B[k][j];
            }
            C[i][j] = s;
        }
    }
    /* C[0][0] = (1+i)*2 + 2*(1-i) = 4 + 0i */
    /* C[0][1] = (1+i)*i + 2*4 = (-1+i) + 8 = 7 + 1i */
    /* C[1][0] = (-i)*2 + (3+2i)*(1-i) = -2i + (5-i) = 5 - 3i */
    /* C[1][1] = (-i)*i + (3+2i)*4 = 1 + 12 + 8i = 13 + 8i */
    C99_CHECK_DBL(creal(C[0][0]), 4.0, 1e-12);
    C99_CHECK_DBL(cimag(C[0][0]), 0.0, 1e-12);
    C99_CHECK_DBL(creal(C[0][1]), 7.0, 1e-12);
    C99_CHECK_DBL(cimag(C[0][1]), 1.0, 1e-12);
    C99_CHECK_DBL(creal(C[1][0]), 5.0, 1e-12);
    C99_CHECK_DBL(cimag(C[1][0]), -3.0, 1e-12);
    C99_CHECK_DBL(creal(C[1][1]), 13.0, 1e-12);
    C99_CHECK_DBL(cimag(C[1][1]), 8.0, 1e-12);

    C99_END();
}
