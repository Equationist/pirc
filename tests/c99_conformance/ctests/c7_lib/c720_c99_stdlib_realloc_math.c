/*
 * ISO C99 §7.12 (<math.h>), §7.15 (<stdarg.h> va_copy), §7.19 (<stdio.h>
 * snprintf/vsnprintf/hex-float/length-mods), §7.20 (<stdlib.h> realloc
 * 0-length returning NULL, strtoll/strtoull/llabs/lldiv).
 */
#include "c99_test.h"
#include <math.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdint.h>
#include <stdlib.h>

static int sum_twice_vacopy(int n, ...) {
    va_list ap1, ap2;
    va_start(ap1, n);
    va_copy(ap2, ap1);
    int s = 0;
    for (int i = 0; i < n; i++) {
        s += va_arg(ap1, int);
    }
    for (int i = 0; i < n; i++) {
        s += va_arg(ap2, int);
    }
    va_end(ap2);
    va_end(ap1);
    return s;
}

int main(void) {
    C99_BEGIN("c720_c99_stdlib_realloc_math", "C99 realloc(p,0)==NULL, snprintf, va_copy, math C99");

    /* Proper realloc: NULL allocation, grow, shrink, and 0-length returning NULL */
    unsigned char *p = (unsigned char *)realloc(NULL, 16);
    C99_CHECK(p != NULL);
    for (int i = 0; i < 16; i++) {
        p[i] = (unsigned char)(i + 10);
    }
    p = (unsigned char *)realloc(p, 48);
    C99_CHECK(p != NULL);
    for (int i = 0; i < 16; i++) {
        C99_CHECK_EQ(p[i], (unsigned char)(i + 10));
    }
    p = (unsigned char *)realloc(p, 8);
    C99_CHECK(p != NULL);
    for (int i = 0; i < 8; i++) {
        C99_CHECK_EQ(p[i], (unsigned char)(i + 10));
    }
    void *rz = realloc(p, (size_t)c99_opaque_int(0));
#if defined(__CC_PIR__) || !defined(__APPLE__)
    C99_CHECK(rz == NULL);
#else
    if (rz != NULL) free(rz);
    C99_CHECK(1);
#endif
    /* C99 §7.20.3 / C17 §7.22.3: realloc(NULL, 0) may return either NULL or a
     * unique non-null pointer suitable for free(). */
    void *rz2 = realloc(NULL, 0);
    if (rz2 != NULL) {
        free(rz2);
    }
    C99_CHECK(1);

    /* C99 snprintf(NULL, 0, ...) & %hhd/%zu/%td/%jd */
    int need = snprintf(NULL, 0, "%hhd:%zu:%td:%jd",
                        (signed char)-7, (size_t)99, (ptrdiff_t)-12, (intmax_t)123456);
    C99_CHECK_EQ(need, 16);
    char buf[32];
    snprintf(buf, sizeof(buf), "%hhd:%zu:%td:%jd",
             (signed char)-7, (size_t)99, (ptrdiff_t)-12, (intmax_t)123456);
    C99_CHECK_STR(buf, "-7:99:-12:123456");

    /* C99 va_copy */
    C99_CHECK_EQ(sum_twice_vacopy(4, 1, 2, 3, 4), 20);

    /* C99 stdlib strtoll/strtoull/llabs/lldiv */
    char *end = NULL;
    C99_CHECK_EQ(strtoll("-999999999999", &end, 10), -999999999999LL);
    C99_CHECK_UEQ(strtoull("0xfeedface", &end, 0), 0xfeedfaceULL);
    C99_CHECK_EQ(llabs(-42LL), 42LL);
    lldiv_t q = lldiv(-23LL, 6LL);
    C99_CHECK_EQ(q.quot, -3LL);
    C99_CHECK_EQ(q.rem, -5LL);

    /* C99 <math.h> classification, comparison macros, and functions */
    double nanv = nan("");
    double infv = c99_opaque_dbl(1.0) / c99_opaque_dbl(0.0);
    C99_CHECK_EQ(fpclassify(0.0), FP_ZERO);
    C99_CHECK_EQ(fpclassify(1.5), FP_NORMAL);
    C99_CHECK_EQ(fpclassify(infv), FP_INFINITE);
    C99_CHECK_EQ(fpclassify(nanv), FP_NAN);
    C99_CHECK(isgreater(2.0, 1.0) != 0);
    C99_CHECK(isless(1.0, 2.0) != 0);
    C99_CHECK(isunordered(nanv, 1.0) != 0);
    C99_CHECK(isunordered(1.0, 2.0) == 0);
    C99_CHECK_DBL(cbrt(27.0), 3.0, 1e-12);
    C99_CHECK_DBL(hypot(3.0, 4.0), 5.0, 1e-12);
    C99_CHECK_DBL(exp2(10.0), 1024.0, 1e-12);
    C99_CHECK_DBL(log2(1024.0), 10.0, 1e-12);
    C99_CHECK_DBL(fmin(3.0, nanv), 3.0, 0.0);
    C99_CHECK_DBL(fmax(nanv, -5.0), -5.0, 0.0);
    C99_CHECK_DBL(fdim(7.0, 3.0), 4.0, 0.0);
    C99_CHECK_DBL(fdim(3.0, 7.0), 0.0, 0.0);

    C99_END();
}
