/*
 * ISO C99 §6.10.1 (64-bit #if), §6.10.3 (variadic macros & empty args),
 * §6.10.3.2 (#), §6.10.3.3 (## placemarkers), and §6.10.9 (_Pragma).
 */
#include "c99_test.h"

#if 0x100000000ULL != 4294967296ULL
#error "C99 #if must use at least 64-bit intmax_t/uintmax_t"
#endif

#if (-1LL < 0LL) && (1ULL > 0ULL)
#define C99_IF64_OK 1
#else
#define C99_IF64_OK 0
#endif

#define STR1(x) #x
#define STR(x) STR1(x)
#define CAT(a, b) a ## b
#define SUM3(a, b, c) ((a) + (b) + (c))
#define FORWARD(fn, ...) fn(__VA_ARGS__)
#define FIRST(a, ...) (a)
#define EMPTY_ARG_TEST(a, b) STR(CAT(a, b))
#define DO_PRAGMA(x) _Pragma(#x)

int main(void) {
    C99_BEGIN("c610_c99_variadic_pragma", "C99 variadic macros, empty args, placemarkers, _Pragma, 64-bit #if");

    C99_CHECK_EQ(C99_IF64_OK, 1);
    C99_CHECK_EQ(FORWARD(SUM3, 10, 20, 30), 60);
    C99_CHECK_EQ(FIRST(42, 99, 100), 42);
    C99_CHECK_EQ(FIRST(77, ), 77); /* empty __VA_ARGS__ */

    /* C99 §6.10.3.3 placemarker pasting with empty macro arguments */
    C99_CHECK_STR(EMPTY_ARG_TEST(foo, ), "foo");
    C99_CHECK_STR(EMPTY_ARG_TEST(, bar), "bar");
    C99_CHECK_STR(EMPTY_ARG_TEST(, ), "");

    /* C99 §6.10.9 _Pragma operator inside macro */
    DO_PRAGMA()
    int ok = c99_opaque_int(1);
    C99_CHECK_EQ(ok, 1);

    C99_END();
}
