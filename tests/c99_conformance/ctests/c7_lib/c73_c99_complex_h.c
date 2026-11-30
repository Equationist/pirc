/*
 * ISO C99 §7.3 (<complex.h>): Comprehensive test of complex, _Complex_I, I,
 * and all 22 C99 complex math function families (float, double, long double).
 */
#include "c99_test.h"
#include <complex.h>
#include <math.h>

#define PI_VAL 3.14159265358979323846

int main(void) {
    C99_BEGIN("c73_c99_complex_h", "C99 <complex.h>: all 22 function families (f/d/l)");

    /* Macros complex, _Complex_I, I (§7.3.1) */
    C99_CHECK_EQ(sizeof(_Complex_I), sizeof(float _Complex));
    C99_CHECK_EQ(sizeof(I), sizeof(float _Complex));
    C99_CHECK_DBL(crealf(I), 0.0, 0.0);
    C99_CHECK_DBL(cimagf(I), 1.0, 0.0);

    double complex z = c99_opaque_dbl(3.0) + c99_opaque_dbl(4.0) * I;
    float complex fz = c99_opaque_flt(3.0f) + c99_opaque_flt(4.0f) * I;
    long double complex lz = (long double)c99_opaque_dbl(3.0) + (long double)c99_opaque_dbl(4.0) * I;

    /* Manipulation: creal, cimag, cabs, carg, conj, cproj (§7.3.8, §7.3.9) */
    C99_CHECK_DBL(creal(z), 3.0, 0.0);
    C99_CHECK_DBL(cimag(z), 4.0, 0.0);
    C99_CHECK_DBL(crealf(fz), 3.0, 0.0);
    C99_CHECK_DBL(cimagf(fz), 4.0, 0.0);
    C99_CHECK_DBL((double)creall(lz), 3.0, 0.0);
    C99_CHECK_DBL((double)cimagl(lz), 4.0, 0.0);

    C99_CHECK_DBL(cabs(z), 5.0, 1e-12);
    C99_CHECK_DBL(cabsf(fz), 5.0, 1e-5);
    C99_CHECK_DBL((double)cabsl(lz), 5.0, 1e-12);

    C99_CHECK_DBL(carg(1.0 + 1.0 * I), PI_VAL / 4.0, 1e-12);
    C99_CHECK_DBL(cargf(1.0f + 1.0f * I), PI_VAL / 4.0, 1e-5);
    C99_CHECK_DBL((double)cargl(1.0L + 1.0L * I), PI_VAL / 4.0, 1e-12);

    double complex cz = conj(z);
    C99_CHECK_DBL(creal(cz), 3.0, 0.0);
    C99_CHECK_DBL(cimag(cz), -4.0, 0.0);
    float complex cfz = conjf(fz);
    C99_CHECK_DBL(crealf(cfz), 3.0, 0.0);
    C99_CHECK_DBL(cimagf(cfz), -4.0, 0.0);
    long double complex clz = conjl(lz);
    C99_CHECK_DBL((double)creall(clz), 3.0, 0.0);
    C99_CHECK_DBL((double)cimagl(clz), -4.0, 0.0);

    double complex pz = cproj(z);
    C99_CHECK_DBL(creal(pz), 3.0, 0.0);
    C99_CHECK_DBL(cimag(pz), 4.0, 0.0);
    double complex inf_proj = cproj(-INFINITY + (-2.0) * I);
    C99_CHECK(isinf(creal(inf_proj)) && creal(inf_proj) > 0.0);
    C99_CHECK(cimag(inf_proj) == 0.0 && signbit(cimag(inf_proj)) != 0);
    C99_CHECK_DBL(crealf(cprojf(fz)), 3.0, 0.0);
    C99_CHECK_DBL((double)creall(cprojl(lz)), 3.0, 0.0);

    /* Exponential, logarithmic, power, square root (§7.3.7, §7.3.8) */
    double complex euler = cexp(PI_VAL * I) + 1.0;
    C99_CHECK_DBL(creal(euler), 0.0, 1e-12);
    C99_CHECK_DBL(cimag(euler), 0.0, 1e-12);

    double complex lg = clog(cexp(0.5 + 0.75 * I));
    C99_CHECK_DBL(creal(lg), 0.5, 1e-12);
    C99_CHECK_DBL(cimag(lg), 0.75, 1e-12);
    C99_CHECK_DBL(crealf(clogf(cexpf(0.5f + 0.75f * I))), 0.5, 1e-5);
    C99_CHECK_DBL((double)creall(clogl(cexpl(0.5L + 0.75L * I))), 0.5, 1e-12);

    double complex sq = csqrt(-4.0 + 0.0 * I);
    C99_CHECK_DBL(creal(sq), 0.0, 1e-12);
    C99_CHECK_DBL(cimag(sq), 2.0, 1e-12);
    C99_CHECK_DBL(cimagf(csqrtf(-9.0f + 0.0f * I)), 3.0, 1e-5);
    C99_CHECK_DBL((double)cimagl(csqrtl(-16.0L + 0.0L * I)), 4.0, 1e-12);

    double complex pw = cpow(1.0 + 1.0 * I, 2.0 + 0.0 * I); /* (1+i)^2 = 2i */
    C99_CHECK_DBL(creal(pw), 0.0, 1e-12);
    C99_CHECK_DBL(cimag(pw), 2.0, 1e-12);
    C99_CHECK_DBL(cimagf(cpowf(1.0f + 1.0f * I, 2.0f + 0.0f * I)), 2.0, 1e-5);
    C99_CHECK_DBL((double)cimagl(cpowl(1.0L + 1.0L * I, 2.0L + 0.0L * I)), 2.0, 1e-12);

    /* Trigonometric & inverse trig (§7.3.5) */
    double complex w = c99_opaque_dbl(0.4) + c99_opaque_dbl(0.3) * I;
    double complex s2c2 = csin(w) * csin(w) + ccos(w) * ccos(w);
    C99_CHECK_DBL(creal(s2c2), 1.0, 1e-12);
    C99_CHECK_DBL(cimag(s2c2), 0.0, 1e-12);

    double complex rt_sin = casin(csin(w));
    double complex rt_cos = cacos(ccos(w));
    double complex rt_tan = catan(ctan(w));
    C99_CHECK_DBL(creal(rt_sin), 0.4, 1e-12);
    C99_CHECK_DBL(cimag(rt_sin), 0.3, 1e-12);
    C99_CHECK_DBL(creal(rt_cos), 0.4, 1e-12);
    C99_CHECK_DBL(cimag(rt_cos), 0.3, 1e-12);
    C99_CHECK_DBL(creal(rt_tan), 0.4, 1e-12);
    C99_CHECK_DBL(cimag(rt_tan), 0.3, 1e-12);

    float complex fw = 0.4f + 0.3f * I;
    C99_CHECK_DBL(crealf(casinf(csinf(fw))), 0.4, 1e-5);
    C99_CHECK_DBL(crealf(cacosf(ccosf(fw))), 0.4, 1e-5);
    C99_CHECK_DBL(crealf(catanf(ctanf(fw))), 0.4, 1e-5);

    long double complex lw = 0.4L + 0.3L * I;
    C99_CHECK_DBL((double)creall(casinl(csinl(lw))), 0.4, 1e-12);
    C99_CHECK_DBL((double)creall(cacosl(ccosl(lw))), 0.4, 1e-12);
    C99_CHECK_DBL((double)creall(catanl(ctanl(lw))), 0.4, 1e-12);

    /* Hyperbolic & inverse hyperbolic (§7.3.6) */
    double complex h_id = ccosh(w) * ccosh(w) - csinh(w) * csinh(w);
    C99_CHECK_DBL(creal(h_id), 1.0, 1e-12);
    C99_CHECK_DBL(cimag(h_id), 0.0, 1e-12);

    double complex rt_sinh = casinh(csinh(w));
    double complex rt_cosh = cacosh(ccosh(w));
    double complex rt_tanh = catanh(ctanh(w));
    C99_CHECK_DBL(creal(rt_sinh), 0.4, 1e-12);
    C99_CHECK_DBL(cimag(rt_sinh), 0.3, 1e-12);
    C99_CHECK_DBL(creal(rt_cosh), 0.4, 1e-12);
    C99_CHECK_DBL(cimag(rt_cosh), 0.3, 1e-12);
    C99_CHECK_DBL(creal(rt_tanh), 0.4, 1e-12);
    C99_CHECK_DBL(cimag(rt_tanh), 0.3, 1e-12);

    C99_CHECK_DBL(crealf(casinhf(csinhf(fw))), 0.4, 1e-5);
    C99_CHECK_DBL(crealf(cacoshf(ccoshf(fw))), 0.4, 1e-5);
    C99_CHECK_DBL(crealf(catanhf(ctanhf(fw))), 0.4, 1e-5);

    C99_CHECK_DBL((double)creall(casinhl(csinhl(lw))), 0.4, 1e-12);
    C99_CHECK_DBL((double)creall(cacoshl(ccoshl(lw))), 0.4, 1e-12);
    C99_CHECK_DBL((double)creall(catanhl(ctanhl(lw))), 0.4, 1e-12);

    C99_END();
}
