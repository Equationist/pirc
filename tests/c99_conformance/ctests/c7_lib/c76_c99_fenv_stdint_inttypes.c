/*
 * ISO C99 §7.6 (<fenv.h>), §7.8 (<inttypes.h>), §7.9 (<iso646.h>), §7.18 (<stdint.h>).
 */
#include "c99_test.h"
#include <fenv.h>
#include <inttypes.h>
#include <iso646.h>
#include <stdint.h>

int main(void) {
    C99_BEGIN("c76_c99_fenv_stdint_inttypes", "C99 <fenv.h>, <stdint.h>, <inttypes.h>, <iso646.h>");

    /* <stdint.h> exact-width types & INT*_C / UINT*_C macros */
    C99_CHECK_EQ(sizeof(int8_t), 1);
    C99_CHECK_EQ(sizeof(uint8_t), 1);
    C99_CHECK_EQ(sizeof(int16_t), 2);
    C99_CHECK_EQ(sizeof(uint16_t), 2);
    C99_CHECK_EQ(sizeof(int32_t), 4);
    C99_CHECK_EQ(sizeof(uint32_t), 4);
    C99_CHECK_EQ(sizeof(int64_t), 8);
    C99_CHECK_EQ(sizeof(uint64_t), 8);
    C99_CHECK_EQ(INT64_C(1234567890123), 1234567890123LL);
    C99_CHECK_UEQ(UINT64_C(0xdeadbeefcafebabe), 0xdeadbeefcafebabeULL);

    int x = 123;
    intptr_t ip = (intptr_t)&x;
    uintptr_t up = (uintptr_t)&x;
    C99_CHECK(*(int *)ip == 123 and *(int *)up == 123);

    /* <iso646.h> alternative operator spellings */
    int a = c99_opaque_int(0x0f);
    int b = c99_opaque_int(0x33);
    C99_CHECK_EQ(a bitand b, 0x03);
    C99_CHECK_EQ(a bitor b, 0x3f);
    C99_CHECK_EQ(a xor b, 0x3c);
    C99_CHECK(not (a == b) and (a not_eq b));
    C99_CHECK_EQ((compl 0) bitand 0xff, 0xff);

    /* <inttypes.h> PRId64, PRIx64, SCNd64, imaxabs, imaxdiv, strtoimax */
    char buf[64];
    int64_t v = INT64_C(-987654321012);
    uint64_t u = UINT64_C(0x1234abcd5678);
    snprintf(buf, sizeof(buf), "%" PRId64 ":%" PRIx64, v, u);
    C99_CHECK_STR(buf, "-987654321012:1234abcd5678");

    int64_t parsed = 0;
    C99_CHECK_EQ(sscanf("-4242424242", "%" SCNd64, &parsed), 1);
    C99_CHECK_EQ(parsed, INT64_C(-4242424242));

    C99_CHECK_EQ(imaxabs(v), INT64_C(987654321012));
    imaxdiv_t q = imaxdiv(INTMAX_C(-17), INTMAX_C(5));
    C99_CHECK_EQ(q.quot, -3);
    C99_CHECK_EQ(q.rem, -2);
    C99_CHECK_EQ(strtoimax("-12345", NULL, 10), -12345);
    C99_CHECK_UEQ(strtoumax("0xff00", NULL, 0), 0xff00U);

    /* <fenv.h> rounding modes & exception flags */
    int orig = fegetround();
    C99_CHECK_EQ(fesetround(FE_UPWARD), 0);
    C99_CHECK_EQ(fegetround(), FE_UPWARD);
    C99_CHECK_EQ(fesetround(FE_DOWNWARD), 0);
    C99_CHECK_EQ(fegetround(), FE_DOWNWARD);
    C99_CHECK_EQ(fesetround(FE_TOWARDZERO), 0);
    C99_CHECK_EQ(fegetround(), FE_TOWARDZERO);
    C99_CHECK_EQ(fesetround(orig), 0);

    feclearexcept(FE_ALL_EXCEPT);
    volatile double dz = c99_opaque_dbl(1.0) / c99_opaque_dbl(0.0);
    (void)dz;
    C99_CHECK((fetestexcept(FE_DIVBYZERO) & FE_DIVBYZERO) != 0);
    feclearexcept(FE_ALL_EXCEPT);

    C99_END();
}
