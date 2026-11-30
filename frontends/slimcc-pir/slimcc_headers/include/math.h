#ifndef _SLIMCC_MATH_H
#define _SLIMCC_MATH_H

#include_next <math.h>

#define NAN __builtin_math_constant_nanf()
#define INFINITY __builtin_math_constant_inff()

static __inline__ int __slimcc_isunordered(double __x, double __y) {
  return isnan(__x) || isnan(__y);
}
static __inline__ int __slimcc_isgreater(double __x, double __y) {
  return !__slimcc_isunordered(__x, __y) && (__x > __y);
}
static __inline__ int __slimcc_isgreaterequal(double __x, double __y) {
  return !__slimcc_isunordered(__x, __y) && (__x >= __y);
}
static __inline__ int __slimcc_isless(double __x, double __y) {
  return !__slimcc_isunordered(__x, __y) && (__x < __y);
}
static __inline__ int __slimcc_islessequal(double __x, double __y) {
  return !__slimcc_isunordered(__x, __y) && (__x <= __y);
}
static __inline__ int __slimcc_islessgreater(double __x, double __y) {
  return !__slimcc_isunordered(__x, __y) && ((__x < __y) || (__x > __y));
}

#undef isunordered
#undef isgreater
#undef isgreaterequal
#undef isless
#undef islessequal
#undef islessgreater
#define isunordered(x, y)    __slimcc_isunordered((double)(x), (double)(y))
#define isgreater(x, y)      __slimcc_isgreater((double)(x), (double)(y))
#define isgreaterequal(x, y) __slimcc_isgreaterequal((double)(x), (double)(y))
#define isless(x, y)         __slimcc_isless((double)(x), (double)(y))
#define islessequal(x, y)    __slimcc_islessequal((double)(x), (double)(y))
#define islessgreater(x, y)  __slimcc_islessgreater((double)(x), (double)(y))

#endif
