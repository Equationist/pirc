/*
 * ISO C99 §7.1.2: All 24 mandatory hosted ISO C99 standard library headers
 * must compile cleanly together in strict -std=c99 mode.
 */
#include <assert.h>
#include <complex.h>
#include <ctype.h>
#include <errno.h>
#include <fenv.h>
#include <float.h>
#include <inttypes.h>
#include <iso646.h>
#include <limits.h>
#include <locale.h>
#include <math.h>
#include <setjmp.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <tgmath.h>
#include <time.h>
#include <wchar.h>
#include <wctype.h>

double use_c99_headers(double x) {
    bool ok = true;
    int64_t n = INT64_C(42);
    double complex z = x + 1.0 * I;
    return ok ? (double)n + fabs(z) : 0.0;
}
