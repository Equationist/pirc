#ifndef C99_COMPLEX_INTEROP_H
#define C99_COMPLEX_INTEROP_H

#include <complex.h>

struct ComplexHfa {
    float _Complex a;
    float _Complex b;
};

struct ComplexMixed {
    int tag;
    double _Complex z;
};

/* Implemented in clang TU */
float _Complex clang_cf_add(float _Complex a, float _Complex b);
double _Complex clang_cd_mul(double _Complex a, double _Complex b);
long double _Complex clang_cld_sub(long double _Complex a, long double _Complex b);
double _Complex clang_cd_spill(double _Complex a, double _Complex b,
                               double _Complex c, double _Complex d,
                               double _Complex e, double _Complex f);
struct ComplexHfa clang_hfa_swap(struct ComplexHfa h);
struct ComplexMixed clang_mixed_inc(struct ComplexMixed m);
double _Complex clang_va_sum(int n, ...);

/* Implemented in slimcc TU, called by clang TU */
float _Complex slimcc_cf_scale(float _Complex z, float k);
double _Complex slimcc_cd_div(double _Complex a, double _Complex b);
struct ComplexHfa slimcc_hfa_make(float _Complex a, float _Complex b);
int clang_verify_slimcc_callbacks(void);

#endif
