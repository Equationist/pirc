/*
 * ISO C99 §6.2.5, §6.3.1.2, §7.16:
 * _Bool conversions (from int, float, -0.0, NaN, pointer, _Complex),
 * _Bool increment saturation, long long >= 64-bit, and <stdbool.h>.
 */
#include "c99_test.h"
#include <complex.h>
#include <limits.h>
#include <stdbool.h>

int main(void) {
    C99_BEGIN("c62_c99_bool_and_types", "_Bool conversions, <stdbool.h>, and long long");

    C99_CHECK_EQ(__bool_true_false_are_defined, 1);
    C99_CHECK_EQ(true, 1);
    C99_CHECK_EQ(false, 0);
    C99_CHECK_EQ(sizeof(bool), sizeof(_Bool));

    /* Scalar -> _Bool conversions */
    double half = c99_opaque_dbl(0.5);
    double nzero = -c99_opaque_dbl(0.0);
    double nanv = c99_opaque_dbl(0.0) / c99_opaque_dbl(0.0);
    int x = c99_opaque_int(42);
    int *p = &x;
    int *np = NULL;

    C99_CHECK_EQ((_Bool)half, 1);
    C99_CHECK_EQ((_Bool)nzero, 0);
    C99_CHECK_EQ((_Bool)nanv, 1);
    C99_CHECK_EQ((_Bool)p, 1);
    C99_CHECK_EQ((_Bool)np, 0);
    C99_CHECK_EQ((_Bool)c99_opaque_int(256), 1);

    /* _Complex -> _Bool conversions (C99 §6.3.1.2) */
    double _Complex cz = 0.0 + 0.0 * I;
    double _Complex ci = 0.0 + c99_opaque_dbl(1.0) * I;
    double _Complex cr = c99_opaque_dbl(-3.5) + 0.0 * I;
    C99_CHECK_EQ((_Bool)cz, 0);
    C99_CHECK_EQ((_Bool)ci, 1);
    C99_CHECK_EQ((_Bool)cr, 1);

    /* _Bool increment saturates at 1 */
    _Bool b = 0;
    b++;
    C99_CHECK_EQ(b, 1);
    b++;
    C99_CHECK_EQ(b, 1);
    b--;
    C99_CHECK_EQ(b, 0);
    b--;
    C99_CHECK_EQ(b, 1);

    /* long long >= 64 bits (C99 §5.2.4.2.1) */
    C99_CHECK(sizeof(long long) * CHAR_BIT >= 64);
    C99_CHECK(LLONG_MAX >= 9223372036854775807LL);
    C99_CHECK(ULLONG_MAX >= 18446744073709551615ULL);

    long long a = c99_opaque_ll(1000000000000LL);
    long long c = c99_opaque_ll(-250000000000LL);
    C99_CHECK_EQ(a + c, 750000000000LL);

    C99_END();
}
