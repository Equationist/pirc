#ifndef _SLIMCC_TGMATH_H
#define _SLIMCC_TGMATH_H

#include <math.h>
#include <complex.h>

#define __tg_promote(x) _Generic((x), \
  float: (float)0, \
  double: (double)0, \
  long double: (long double)0, \
  float _Complex: (float _Complex)0, \
  double _Complex: (double _Complex)0, \
  long double _Complex: (long double _Complex)0, \
  default: (double)0)

#define __tg_rc1(fn, cfn, x) _Generic(__tg_promote(x), \
  float _Complex: cfn##f, \
  double _Complex: cfn, \
  long double _Complex: cfn##l, \
  float: fn##f, \
  long double: fn##l, \
  default: fn)(x)

#define __tg_rc2(fn, cfn, x, y) _Generic(__tg_promote(x) + __tg_promote(y), \
  float _Complex: cfn##f, \
  double _Complex: cfn, \
  long double _Complex: cfn##l, \
  float: fn##f, \
  long double: fn##l, \
  default: fn)((x), (y))

#define __tg_c1(cfn, x) _Generic(__tg_promote(x), \
  float _Complex: cfn##f, \
  float: cfn##f, \
  long double _Complex: cfn##l, \
  long double: cfn##l, \
  default: cfn)(x)

#define __tg_r1(fn, x) _Generic(__tg_promote(x), \
  float: fn##f, \
  long double: fn##l, \
  default: fn)(x)

#define __tg_r2(fn, x, y) _Generic(__tg_promote(x) + __tg_promote(y), \
  float: fn##f, \
  long double: fn##l, \
  default: fn)((x), (y))

#define __tg_r3(fn, x, y, z) _Generic(__tg_promote(x) + __tg_promote(y) + __tg_promote(z), \
  float: fn##f, \
  long double: fn##l, \
  default: fn)((x), (y), (z))

#define __tg_r1_arg(fn, x, a) _Generic(__tg_promote(x), \
  float: fn##f, \
  long double: fn##l, \
  default: fn)((x), (a))

#define __tg_r2_arg(fn, x, y, a) _Generic(__tg_promote(x) + __tg_promote(y), \
  float: fn##f, \
  long double: fn##l, \
  default: fn)((x), (y), (a))

/* Real & complex type-generic macros (C99 7.22p4) */
#define acos(x)   __tg_rc1(acos, cacos, (x))
#define asin(x)   __tg_rc1(asin, casin, (x))
#define atan(x)   __tg_rc1(atan, catan, (x))
#define acosh(x)  __tg_rc1(acosh, cacosh, (x))
#define asinh(x)  __tg_rc1(asinh, casinh, (x))
#define atanh(x)  __tg_rc1(atanh, catanh, (x))
#define cos(x)    __tg_rc1(cos, ccos, (x))
#define sin(x)    __tg_rc1(sin, csin, (x))
#define tan(x)    __tg_rc1(tan, ctan, (x))
#define cosh(x)   __tg_rc1(cosh, ccosh, (x))
#define sinh(x)   __tg_rc1(sinh, csinh, (x))
#define tanh(x)   __tg_rc1(tanh, ctanh, (x))
#define exp(x)    __tg_rc1(exp, cexp, (x))
#define log(x)    __tg_rc1(log, clog, (x))
#define pow(x, y) __tg_rc2(pow, cpow, (x), (y))
#define sqrt(x)   __tg_rc1(sqrt, csqrt, (x))
#define fabs(x)   __tg_rc1(fabs, cabs, (x))

/* Real-only type-generic macros (C99 7.22p5) */
#define atan2(x, y)      __tg_r2(atan2, (x), (y))
#define cbrt(x)          __tg_r1(cbrt, (x))
#define ceil(x)          __tg_r1(ceil, (x))
#define copysign(x, y)   __tg_r2(copysign, (x), (y))
#define erf(x)           __tg_r1(erf, (x))
#define erfc(x)          __tg_r1(erfc, (x))
#define exp2(x)          __tg_r1(exp2, (x))
#define expm1(x)         __tg_r1(expm1, (x))
#define fdim(x, y)       __tg_r2(fdim, (x), (y))
#define floor(x)         __tg_r1(floor, (x))
#define fma(x, y, z)     __tg_r3(fma, (x), (y), (z))
#define fmax(x, y)       __tg_r2(fmax, (x), (y))
#define fmin(x, y)       __tg_r2(fmin, (x), (y))
#define fmod(x, y)       __tg_r2(fmod, (x), (y))
#define frexp(x, e)      __tg_r1_arg(frexp, (x), (e))
#define hypot(x, y)      __tg_r2(hypot, (x), (y))
#define ilogb(x)         __tg_r1(ilogb, (x))
#define ldexp(x, e)      __tg_r1_arg(ldexp, (x), (e))
#define lgamma(x)        __tg_r1(lgamma, (x))
#define llrint(x)        __tg_r1(llrint, (x))
#define llround(x)       __tg_r1(llround, (x))
#define log10(x)         __tg_r1(log10, (x))
#define log1p(x)         __tg_r1(log1p, (x))
#define log2(x)          __tg_r1(log2, (x))
#define logb(x)          __tg_r1(logb, (x))
#define lrint(x)         __tg_r1(lrint, (x))
#define lround(x)        __tg_r1(lround, (x))
#define nearbyint(x)     __tg_r1(nearbyint, (x))
#define nextafter(x, y)  __tg_r2(nextafter, (x), (y))
#define nexttoward(x, y) __tg_r1_arg(nexttoward, (x), (y))
#define remainder(x, y)  __tg_r2(remainder, (x), (y))
#define remquo(x, y, q)  __tg_r2_arg(remquo, (x), (y), (q))
#define rint(x)          __tg_r1(rint, (x))
#define round(x)         __tg_r1(round, (x))
#define scalbn(x, n)     __tg_r1_arg(scalbn, (x), (n))
#define scalbln(x, n)    __tg_r1_arg(scalbln, (x), (n))
#define tgamma(x)        __tg_r1(tgamma, (x))
#define trunc(x)         __tg_r1(trunc, (x))

/* Complex-only type-generic macros (C99 7.22p6) */
#define carg(x)  __tg_c1(carg, (x))
#define cimag(x) __tg_c1(cimag, (x))
#define conj(x)  __tg_c1(conj, (x))
#define cproj(x) __tg_c1(cproj, (x))
#define creal(x) __tg_c1(creal, (x))

#endif
