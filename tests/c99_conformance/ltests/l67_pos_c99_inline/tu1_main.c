/* ISO C99 §6.7.4: inline function with external definition in another TU */
#include "c99_test.h"
#include "inline_hdr.h"

int call_via_fp(int (*fn)(int, int, int), int x);

int main(void) {
    C99_BEGIN("l67_pos_c99_inline", "C99 inline + extern inline across 2 TUs");
    C99_CHECK_EQ(c99_add3(1, 2, 3), 6);
    C99_CHECK_EQ(call_via_fp(c99_add3, 10), 33);
    C99_END();
}
