/*
 * Regression test for GCC PR33763 / ISO C99 §6.7.4:
 *  - static inline functions with same name in 2 TUs have independent internal
 *    linkage and may reference each TU's own static variables.
 *  - inline function with single external definition in TU2 has identical
 *    function-pointer address across TUs.
 */
#include "c99_test.h"
#include "hdr.h"

static int tu_bias = 100;

static inline int same_name_static_inline(int x) {
    return x + tu_bias;
}

int main(void) {
    C99_BEGIN("l67_pos_bug_gcc_pr33763_c99_inline_linkage",
              "GCC PR33763: static inline TU isolation & inline external address identity");

    C99_CHECK_EQ(same_name_static_inline(5), 105);
    C99_CHECK_EQ(tu2_call_local_static_inline(5), 205);

    fn_ptr_t p1 = &shared_c99_inline;
    fn_ptr_t p2 = tu2_get_shared_ptr();
    C99_CHECK(p1 == p2);
    C99_CHECK_EQ(p1(10), 31);
    C99_CHECK_EQ(p2(10), 31);

    C99_END();
}
