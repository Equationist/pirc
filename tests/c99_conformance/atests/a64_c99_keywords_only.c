/*
 * ISO C99 §6.4.1: Keywords introduced in C23 remain ordinary identifiers
 * in strict ISO C99, and C11 CMPLX macros are not leaked in strict C99.
 */
#include <complex.h>

int c99_identifiers(void) {
    int alignas = 1;
    int alignof = 2;
    int bool = 3;
    int constexpr = 4;
    int false = 5;
    int nullptr = 6;
    int static_assert = 7;
    int thread_local = 8;
    int true = 9;
    int typeof = 10;
    int typeof_unqual = 11;
    int CMPLX = 12;
    int CMPLXF = 13;
    int CMPLXL = 14;
    return alignas + alignof + bool + constexpr + false + nullptr +
           static_assert + thread_local + true + typeof + typeof_unqual +
           CMPLX + CMPLXF + CMPLXL;
}
