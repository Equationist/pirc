/*
 * Regression test for ISO C99 §6.5.5p6 (truncation-toward-zero division/rem),
 * §6.4.4.1 (decimal vs hex integer constant typing), and §6.4.4.2 / GCC PR21718
 * (subnormal/max hexadecimal floating-point constants & %a round-trip).
 */
#include "c99_test.h"
#include <float.h>

int main(void) {
    C99_BEGIN("c64_bug_c99_div_intconst_hexfloat",
              "C99 §6.5.5p6 trunc-to-zero div/rem, §6.4.4.1 dec/hex consts, §6.4.4.2 hex floats");

    /* C99 §6.5.5p6 mandates truncation toward zero for all sign combinations */
    int p7 = c99_opaque_int(7), m7 = c99_opaque_int(-7);
    int p3 = c99_opaque_int(3), m3 = c99_opaque_int(-3);
    C99_CHECK_EQ(p7 / p3, 2);
    C99_CHECK_EQ(p7 % p3, 1);
    C99_CHECK_EQ(m7 / p3, -2);
    C99_CHECK_EQ(m7 % p3, -1);
    C99_CHECK_EQ(p7 / m3, -2);
    C99_CHECK_EQ(p7 % m3, 1);
    C99_CHECK_EQ(m7 / m3, 2);
    C99_CHECK_EQ(m7 % m3, -1);

    long long lp7 = c99_opaque_ll(70000000007LL), lm7 = c99_opaque_ll(-70000000007LL);
    long long lp3 = c99_opaque_ll(30000000000LL), lm3 = c99_opaque_ll(-30000000000LL);
    C99_CHECK_EQ(lm7 / lp3, -2LL);
    C99_CHECK_EQ(lm7 % lp3, -10000000007LL);
    C99_CHECK_EQ(lp7 / lm3, -2LL);
    C99_CHECK_EQ(lp7 % lm3, 10000000007LL);

    /* C99 §6.4.4.1: unsuffixed decimal 2147483648 is SIGNED (never unsigned!),
     * whereas hex 0x80000000 is unsigned int! */
    C99_CHECK((-2147483648) < 0);
    C99_CHECK((-0x80000000) > 0);
    C99_CHECK_EQ(sizeof(0x80000000), sizeof(unsigned int));
    C99_CHECK(sizeof(2147483648) >= 8);

    /* C99 §6.4.4.2 / GCC PR21718: subnormal & boundary hex floats */
    double d_sub = 0x1p-1074;                 /* smallest positive subnormal double */
    float  f_sub = 0x1p-149f;                 /* smallest positive subnormal float */
    double d_max = 0x1.fffffffffffffp+1023;   /* DBL_MAX */
    float  f_max = 0x1.fffffep+127f;          /* FLT_MAX */
    C99_CHECK(d_sub > 0.0 && d_sub / 2.0 == 0.0);
    C99_CHECK(f_sub > 0.0f && f_sub / 2.0f == 0.0f);
    C99_CHECK_DBL(d_max, DBL_MAX, 0.0);
    C99_CHECK_DBL((double)f_max, (double)FLT_MAX, 0.0);

    /* Hex float %a <-> sscanf %la exact round-trip */
    double orig = c99_opaque_dbl(3.141592653589793115997963468544185161590576171875);
    char buf[64];
    snprintf(buf, sizeof(buf), "%a", orig);
    double rt = 0.0;
    C99_CHECK_EQ(sscanf(buf, "%la", &rt), 1);
    C99_CHECK_DBL(rt, orig, 0.0);

    C99_END();
}
