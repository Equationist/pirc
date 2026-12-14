/*
 * Regression test for ISO C99 §7.12.2: #pragma STDC FP_CONTRACT OFF/DEFAULT
 * at file scope and compound-statement block scope.
 */
#include "c99_test.h"

#pragma STDC FP_CONTRACT OFF
static double two_prod_err(double a, double b) {
    volatile double p = a * b;
    return a * b - p;
}
#pragma STDC FP_CONTRACT DEFAULT

static double block_scoped_off(double a, double b) {
    {
#pragma STDC FP_CONTRACT OFF
        volatile double p = a * b;
        if (a * b - p != 0.0)
            return 1.0;
    }
    return 0.0;
}

int main(void) {
    C99_BEGIN("c65_bug_audit_g2_frontend",
              "#pragma STDC FP_CONTRACT OFF file-scope and block-scope");

    double a = 1.0 + 1e-8, b = 1.0 + 1e-9;
    C99_CHECK(two_prod_err(a, b) == 0.0);
    C99_CHECK(block_scoped_off(a, b) == 0.0);

    C99_END();
}
