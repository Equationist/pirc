/*
 * Regression test for ISO C17 §7.17.7.5p3: atomic signed fetch_add/fetch_sub
 * wrap in two's complement without signed overflow UB.
 */
#include <limits.h>
#include <stdatomic.h>
#include "c17_test.h"

int main(void) {
    C17_BEGIN("c717_bug_atomic_signed_wrap",
              "Atomic signed fetch_add and fetch_sub wrap without UB");

    _Atomic int x = INT_MAX;
    int old1 = atomic_fetch_add(&x, 1);
    C17_CHECK_EQ(old1, INT_MAX);
    C17_CHECK_EQ(atomic_load(&x), INT_MIN);

    int old2 = atomic_fetch_sub(&x, 1);
    C17_CHECK_EQ(old2, INT_MIN);
    C17_CHECK_EQ(atomic_load(&x), INT_MAX);

    C17_END();
}
