/*
 * Regression test for GCC PR58844 / C99 DR 256 / §6.10.1, §6.10.3, §6.10.9:
 *  - Empty macro arguments (F(), F(,), F(a,), F(,b), F(,,))
 *  - #__VA_ARGS__ stringizing variadic args (incl. empty, whitespace, quotes)
 *  - ## token pasting with empty placemarkers on left, right, and both sides
 *  - _Pragma(L"") wide string literal per C99 §6.10.9p1
 *  - #if 64-bit ULLONG_MAX, INT64_MIN, and short-circuit division-by-zero
 */
#include "c99_test.h"

#if (0xFFFFFFFFFFFFFFFFULL == 18446744073709551615ULL) && \
    ((-9223372036854775807LL - 1LL) < 0LL) && \
    (1 ? 42 : (1 / 0)) == 42 && \
    (0 && (1 / 0)) == 0 && \
    (1 || (1 / 0)) == 1
#define C99_PP64_OK 1
#else
#define C99_PP64_OK 0
#endif

#define STR1(x) #x
#define STR(x) STR1(x)
#define VA_STR(...) #__VA_ARGS__
#define PASTE(a, b) a ## b
#define JOIN3(a, b, c) STR(a ## b ## c)

int main(void) {
    C99_BEGIN("c610_bug_gcc_pr58844_c99_pp_corners",
              "GCC PR58844/DR 256: empty macro args, #__VA_ARGS__, placemarkers, wide _Pragma");

    C99_CHECK_EQ(C99_PP64_OK, 1);

    /* Empty macro arguments & stringization */
    C99_CHECK_STR(STR(), "");
    C99_CHECK_STR(VA_STR(), "");
    C99_CHECK_STR(VA_STR(a,   b,  "c"), "a, b, \"c\"");

    /* Token pasting with empty placemarkers in every position */
    C99_CHECK_STR(JOIN3(foo, , bar), "foobar");
    C99_CHECK_STR(JOIN3(, mid, ), "mid");
    C99_CHECK_STR(JOIN3(, , ), "");

    /* C99 §6.10.9p1 allows L"..." wide string in _Pragma */
    _Pragma(L"")
    C99_CHECK_EQ(c99_opaque_int(1), 1);

    C99_END();
}
