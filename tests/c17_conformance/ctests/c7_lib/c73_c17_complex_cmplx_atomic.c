/*
 * ISO C11/C17 §7.3.9.3 (CMPLX/CMPLXF/CMPLXL) & §6.7.2.4 (_Atomic _Complex).
 * Verifies exact signed-zero/Inf preservation in CMPLX and atomic load/store/CAS
 * on both _Atomic(float _Complex) (8B lock-free) and _Atomic(double _Complex) (16B).
 */
#include "c17_test.h"
#include <complex.h>
#include <math.h>
#include <stdatomic.h>

static const double _Complex g_cmplx = CMPLX(1.5, -2.5);
static const float _Complex g_cmplxf = CMPLXF(0.0f, -0.0f);
static const double _Complex g_cmplx_inf = CMPLX(1.0, INFINITY);

int main(void) {
    C17_BEGIN("c73_c17_complex_cmplx_atomic", "C11/C17 CMPLX/CMPLXF/CMPLXL & _Atomic _Complex");

    C17_CHECK_DBL(creal(g_cmplx), 1.5, 0.0);
    C17_CHECK_DBL(cimag(g_cmplx), -2.5, 0.0);
    C17_CHECK(crealf(g_cmplxf) == 0.0f && signbit(crealf(g_cmplxf)) == 0);
    C17_CHECK(cimagf(g_cmplxf) == 0.0f && signbit(cimagf(g_cmplxf)) != 0);
    C17_CHECK_DBL(creal(g_cmplx_inf), 1.0, 0.0);
    C17_CHECK(isinf(cimag(g_cmplx_inf)) && cimag(g_cmplx_inf) > 0.0);

    /* Runtime CMPLX/CMPLXF/CMPLXL */
    double _Complex rz = CMPLX(c17_opaque_dbl(3.0), c17_opaque_dbl(INFINITY));
    C17_CHECK_DBL(creal(rz), 3.0, 0.0);
    C17_CHECK(isinf(cimag(rz)));

    long double _Complex lz = CMPLXL(2.0L, -3.0L);
    C17_CHECK_DBL((double)creall(lz), 2.0, 0.0);
    C17_CHECK_DBL((double)cimagl(lz), -3.0, 0.0);

    /* _Atomic(float _Complex) (8B) */
    _Atomic(float _Complex) afz;
    float _Complex init_f = CMPLXF(1.0f, 2.0f);
    float _Complex des_f = CMPLXF(5.0f, -6.0f);
    atomic_init(&afz, init_f);
    float _Complex cur_f = atomic_load(&afz);
    C17_CHECK_DBL(crealf(cur_f), 1.0, 0.0);
    C17_CHECK_DBL(cimagf(cur_f), 2.0, 0.0);
    float _Complex exp_f = init_f;
    C17_CHECK(atomic_compare_exchange_strong(&afz, &exp_f, des_f));
    cur_f = atomic_load(&afz);
    C17_CHECK_DBL(crealf(cur_f), 5.0, 0.0);
    C17_CHECK_DBL(cimagf(cur_f), -6.0, 0.0);

    /* _Atomic(double _Complex) (16B) */
    _Atomic(double _Complex) adz;
    double _Complex init_d = CMPLX(7.0, 8.0);
    double _Complex des_d = CMPLX(-9.0, 10.0);
    atomic_init(&adz, init_d);
    double _Complex old_d = atomic_exchange(&adz, des_d);
    C17_CHECK_DBL(creal(old_d), 7.0, 0.0);
    C17_CHECK_DBL(cimag(old_d), 8.0, 0.0);
    double _Complex cur_d = atomic_load(&adz);
    C17_CHECK_DBL(creal(cur_d), -9.0, 0.0);
    C17_CHECK_DBL(cimag(cur_d), 10.0, 0.0);

    C17_END();
}
