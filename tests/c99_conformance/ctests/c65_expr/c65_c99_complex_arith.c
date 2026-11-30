/*
 * ISO C99 §6.2.5p11-13, §6.3.1.6-8, §6.5, Annex G:
 * Comprehensive _Complex arithmetic, promotions, casts, compound assignment,
 * memory layout equivalence to T[2], static/global initializers, arrays,
 * structs, ternary ?:, and Annex G division scaling.
 */
#include "c99_test.h"
#include <complex.h>
#include <math.h>

/* File-scope static complex initializers */
static double _Complex g_z1 = 3.0 + 4.0 * I;
static float _Complex g_fz = 1.5f - 2.5f * I;
static double _Complex g_zprod = (3.0 + 4.0 * I) * (1.0 - 2.0 * I); /* 11 - 2i */
static double _Complex g_zquot = (11.0 - 2.0 * I) / (1.0 - 2.0 * I); /* 3 + 4i */
static double _Complex g_zarr[2] = { 2.0 + 1.0 * I, -5.0 + 6.0 * I };

struct CBox {
    int tag;
    float _Complex fz;
    double _Complex dz;
};

static double _Complex make_dc(double r, double i) {
    return r + i * I;
}

static float _Complex make_fc(float r, float i) {
    return r + i * I;
}

int main(void) {
    C99_BEGIN("c65_c99_complex_arith", "C99 _Complex arithmetic, casts, layout, static init, Annex G");

    /* Sizes & alignments match T[2] (§6.2.5p13) */
    C99_CHECK_EQ(sizeof(float _Complex), 2 * sizeof(float));
    C99_CHECK_EQ(sizeof(double _Complex), 2 * sizeof(double));
    C99_CHECK_EQ(sizeof(long double _Complex), 2 * sizeof(long double));

    /* Static initializers */
    C99_CHECK_DBL(creal(g_z1), 3.0, 0.0);
    C99_CHECK_DBL(cimag(g_z1), 4.0, 0.0);
    C99_CHECK_DBL(crealf(g_fz), 1.5, 0.0);
    C99_CHECK_DBL(cimagf(g_fz), -2.5, 0.0);
    C99_CHECK_DBL(creal(g_zprod), 11.0, 1e-12);
    C99_CHECK_DBL(cimag(g_zprod), -2.0, 1e-12);
    C99_CHECK_DBL(creal(g_zquot), 3.0, 1e-12);
    C99_CHECK_DBL(cimag(g_zquot), 4.0, 1e-12);
    C99_CHECK_DBL(creal(g_zarr[1]), -5.0, 0.0);
    C99_CHECK_DBL(cimag(g_zarr[1]), 6.0, 0.0);

    /* Memory layout equivalence to T[2] (§6.2.5p13) */
    double _Complex memz = make_dc(c99_opaque_dbl(7.25), c99_opaque_dbl(-9.5));
    double *dp = (double *)&memz;
    C99_CHECK_DBL(dp[0], 7.25, 0.0);
    C99_CHECK_DBL(dp[1], -9.5, 0.0);
    dp[0] = 12.0;
    dp[1] = -3.0;
    C99_CHECK_DBL(creal(memz), 12.0, 0.0);
    C99_CHECK_DBL(cimag(memz), -3.0, 0.0);

    /* Basic arithmetic: +, -, *, /, unary +, unary - */
    double _Complex a = make_dc(c99_opaque_dbl(3.0), c99_opaque_dbl(4.0));
    double _Complex b = make_dc(c99_opaque_dbl(1.0), c99_opaque_dbl(-2.0));
    double _Complex s = a + b;
    double _Complex d = a - b;
    double _Complex p = a * b;
    double _Complex q = p / b;
    double _Complex neg = -a;
    double _Complex pos = +a;

    C99_CHECK_DBL(creal(s), 4.0, 1e-12);
    C99_CHECK_DBL(cimag(s), 2.0, 1e-12);
    C99_CHECK_DBL(creal(d), 2.0, 1e-12);
    C99_CHECK_DBL(cimag(d), 6.0, 1e-12);
    C99_CHECK_DBL(creal(p), 11.0, 1e-12);
    C99_CHECK_DBL(cimag(p), -2.0, 1e-12);
    C99_CHECK_DBL(creal(q), 3.0, 1e-12);
    C99_CHECK_DBL(cimag(q), 4.0, 1e-12);
    C99_CHECK_DBL(creal(neg), -3.0, 0.0);
    C99_CHECK_DBL(cimag(neg), -4.0, 0.0);
    C99_CHECK_DBL(creal(pos), 3.0, 0.0);
    C99_CHECK_DBL(cimag(pos), 4.0, 0.0);

    /* Equality and inequality (incl. mixed real/complex & NaN) */
    C99_CHECK(a == make_dc(3.0, 4.0));
    C99_CHECK(!(a == make_dc(3.0, 5.0)));
    C99_CHECK(a != make_dc(3.0, 5.0));
    C99_CHECK(make_dc(5.0, 0.0) == 5.0);
    C99_CHECK(make_dc(5.0, 1.0) != 5.0);
    double _Complex nan_z = make_dc(nan(""), 0.0);
    C99_CHECK(!(nan_z == nan_z));
    C99_CHECK(nan_z != nan_z);

    /* Mixed real + complex & usual arithmetic conversions (§6.3.1.8) */
    float _Complex fa = make_fc(c99_opaque_flt(2.0f), c99_opaque_flt(3.0f));
    float _Complex fb = fa * 2.0f + 1.0f; /* 5 + 6i (float _Complex) */
    C99_CHECK_EQ(sizeof(fa + 1), sizeof(float _Complex));
    C99_CHECK_EQ(sizeof(fa + 1.0), sizeof(double _Complex));
    C99_CHECK_DBL(crealf(fb), 5.0, 1e-6);
    C99_CHECK_DBL(cimagf(fb), 6.0, 1e-6);

    double _Complex promoted = fa + 10.0; /* double _Complex */
    C99_CHECK_DBL(creal(promoted), 12.0, 1e-12);
    C99_CHECK_DBL(cimag(promoted), 3.0, 1e-12);

    /* Casts: real <-> complex, int <-> complex, complex <-> complex */
    C99_CHECK_DBL((double)a, 3.0, 0.0);
    C99_CHECK_EQ((int)a, 3);
    double _Complex from_int = (double _Complex)c99_opaque_int(-7);
    C99_CHECK_DBL(creal(from_int), -7.0, 0.0);
    C99_CHECK_DBL(cimag(from_int), 0.0, 0.0);
    float _Complex narrowed = (float _Complex)a;
    C99_CHECK_DBL(crealf(narrowed), 3.0, 1e-6);
    C99_CHECK_DBL(cimagf(narrowed), 4.0, 1e-6);

    /* Compound assignments: complex += complex, complex *= real, real += complex */
    double _Complex acc = make_dc(1.0, 2.0);
    acc += make_dc(3.0, -1.0); /* 4 + 1i */
    acc *= make_dc(0.0, 1.0);  /* -1 + 4i */
    acc -= 2.0;                /* -3 + 4i */
    acc /= make_dc(1.0, 0.0);  /* -3 + 4i */
    C99_CHECK_DBL(creal(acc), -3.0, 1e-12);
    C99_CHECK_DBL(cimag(acc), 4.0, 1e-12);

    double real_acc = c99_opaque_dbl(10.0);
    real_acc += make_dc(5.0, 99.0); /* discards imag part per §6.5.16.2 -> 15.0 */
    C99_CHECK_DBL(real_acc, 15.0, 0.0);

    /* Ternary operator ?: with complex */
    int cond = c99_opaque_int(1);
    double _Complex tc = cond ? a : 2.0;
    C99_CHECK_DBL(creal(tc), 3.0, 0.0);
    C99_CHECK_DBL(cimag(tc), 4.0, 0.0);
    double _Complex fc = (!cond) ? a : 2.0;
    C99_CHECK_DBL(creal(fc), 2.0, 0.0);
    C99_CHECK_DBL(cimag(fc), 0.0, 0.0);

    /* Struct containing complex */
    struct CBox box = { 42, make_fc(1.0f, 2.0f), make_dc(5.0, 6.0) };
    C99_CHECK_EQ(box.tag, 42);
    C99_CHECK_DBL(crealf(box.fz), 1.0, 0.0);
    C99_CHECK_DBL(cimagf(box.fz), 2.0, 0.0);
    C99_CHECK_DBL(creal(box.dz), 5.0, 0.0);
    C99_CHECK_DBL(cimag(box.dz), 6.0, 0.0);

    /* Annex G.5.1 division scaling (avoids intermediate overflow at 1e300^2) */
    double _Complex huge = make_dc(c99_opaque_dbl(1e300), c99_opaque_dbl(1e300));
    double _Complex one = huge / huge;
    C99_CHECK_DBL(creal(one), 1.0, 1e-12);
    C99_CHECK_DBL(cimag(one), 0.0, 1e-12);

    C99_END();
}
