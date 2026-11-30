#ifndef _SLIMCC_COMPLEX_H
#define _SLIMCC_COMPLEX_H

#include_next <complex.h>

#undef complex
#define complex _Complex

#undef _Complex_I
#define _Complex_I ((const float _Complex)__builtin_complex(0.0f, 1.0f))

#undef I
#define I _Complex_I

#if !defined(__STRICT_ANSI__) || (defined(__STDC_VERSION__) && __STDC_VERSION__ >= 201112L)
#undef CMPLX
#undef CMPLXF
#undef CMPLXL
#define CMPLX(x, y)  __builtin_complex((double)(x), (double)(y))
#define CMPLXF(x, y) __builtin_complex((float)(x), (float)(y))
#define CMPLXL(x, y) __builtin_complex((long double)(x), (long double)(y))
#endif

/*
 * On x86_64 targets where slimcc-pir aliases long double to IEEE-754 binary64
 * (BOOTSTRAP_NO_LDOUBLE), route *l complex math functions through their
 * binary64 double complex counterparts rather than x87 80-bit libc entrypoints.
 */
#if defined(__SLIMCC_PIR__) && defined(__x86_64__)
static __inline__ long double __slimcc_creall(long double _Complex __z) { return (long double)creal((double _Complex)__z); }
static __inline__ long double __slimcc_cimagl(long double _Complex __z) { return (long double)cimag((double _Complex)__z); }
static __inline__ long double __slimcc_cabsl(long double _Complex __z) { return (long double)cabs((double _Complex)__z); }
static __inline__ long double __slimcc_cargl(long double _Complex __z) { return (long double)carg((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_conjl(long double _Complex __z) { return (long double _Complex)conj((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_cprojl(long double _Complex __z) { return (long double _Complex)cproj((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_cexpl(long double _Complex __z) { return (long double _Complex)cexp((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_clogl(long double _Complex __z) { return (long double _Complex)clog((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_csqrtl(long double _Complex __z) { return (long double _Complex)csqrt((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_cpowl(long double _Complex __x, long double _Complex __y) { return (long double _Complex)cpow((double _Complex)__x, (double _Complex)__y); }
static __inline__ long double _Complex __slimcc_cacosl(long double _Complex __z) { return (long double _Complex)cacos((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_casinl(long double _Complex __z) { return (long double _Complex)casin((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_catanl(long double _Complex __z) { return (long double _Complex)catan((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_ccosl(long double _Complex __z) { return (long double _Complex)ccos((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_csinl(long double _Complex __z) { return (long double _Complex)csin((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_ctanl(long double _Complex __z) { return (long double _Complex)ctan((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_cacoshl(long double _Complex __z) { return (long double _Complex)cacosh((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_casinhl(long double _Complex __z) { return (long double _Complex)casinh((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_catanhl(long double _Complex __z) { return (long double _Complex)catanh((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_ccoshl(long double _Complex __z) { return (long double _Complex)ccosh((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_csinhl(long double _Complex __z) { return (long double _Complex)csinh((double _Complex)__z); }
static __inline__ long double _Complex __slimcc_ctanhl(long double _Complex __z) { return (long double _Complex)ctanh((double _Complex)__z); }

#define creall(z)   __slimcc_creall(z)
#define cimagl(z)   __slimcc_cimagl(z)
#define cabsl(z)    __slimcc_cabsl(z)
#define cargl(z)    __slimcc_cargl(z)
#define conjl(z)    __slimcc_conjl(z)
#define cprojl(z)   __slimcc_cprojl(z)
#define cexpl(z)    __slimcc_cexpl(z)
#define clogl(z)    __slimcc_clogl(z)
#define csqrtl(z)   __slimcc_csqrtl(z)
#define cpowl(x, y) __slimcc_cpowl((x), (y))
#define cacosl(z)   __slimcc_cacosl(z)
#define casinl(z)   __slimcc_casinl(z)
#define catanl(z)   __slimcc_catanl(z)
#define ccosl(z)    __slimcc_ccosl(z)
#define csinl(z)    __slimcc_csinl(z)
#define ctanl(z)    __slimcc_ctanl(z)
#define cacoshl(z)  __slimcc_cacoshl(z)
#define casinhl(z)  __slimcc_casinhl(z)
#define catanhl(z)  __slimcc_catanhl(z)
#define ccoshl(z)   __slimcc_ccoshl(z)
#define csinhl(z)   __slimcc_csinhl(z)
#define ctanhl(z)   __slimcc_ctanhl(z)
#endif

#endif
