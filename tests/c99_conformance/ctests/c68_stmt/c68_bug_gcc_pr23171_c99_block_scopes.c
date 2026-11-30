/*
 * Regression test for GCC PR23171 / C99 DR 235 / §6.8.4 & §6.8.5:
 * C99 implicit block scopes for selection (if/switch) and iteration
 * (while/do/for) statements, plus separate inner scope for for-loop body.
 */
#include "c99_test.h"

int main(void) {
    C99_BEGIN("c68_bug_gcc_pr23171_c99_block_scopes",
              "GCC PR23171/DR 235: C99 implicit block scopes in if/switch/while/for");

    enum { VAL = 1 };
    int seen_if = 0;
    if (sizeof(enum { VAL = 2 }) > 0) {
        seen_if = VAL;
    }
    C99_CHECK_EQ(seen_if, 2);
    C99_CHECK_EQ(VAL, 1);

    /* else branch sees if-condition scope, NOT then-branch scope */
    int seen_else = 0;
    if (sizeof(enum { VAL = 3 }) == 0) {
        enum { VAL = 99 };
        seen_else = VAL;
    } else {
        seen_else = VAL;
    }
    C99_CHECK_EQ(seen_else, 3);
    C99_CHECK_EQ(VAL, 1);

    /* struct tag in if-condition does not leak outside */
    struct Tag { int a; };
    size_t sz_in = 0;
    if (sizeof(struct Tag { int a; int b; int c; }) > 0) {
        sz_in = sizeof(struct Tag);
    }
    C99_CHECK_EQ(sz_in, 3 * sizeof(int));
    C99_CHECK_EQ(sizeof(struct Tag), sizeof(int));

    /* switch condition block scope */
    int sw_val = 0;
    switch (sizeof(enum { SW_E = 77 }) > 0 ? 1 : 0) {
    case 1:
        sw_val = SW_E;
        break;
    default:
        break;
    }
    C99_CHECK_EQ(sw_val, 77);

    /* C99 §6.8.5p5: for-init scope is distinct from compound-statement body scope */
    int sum = 0;
    for (int i = 0; i < 4; i++) {
        int i = 10; /* shadows loop header i in C99! */
        sum += i;
    }
    C99_CHECK_EQ(sum, 40);

    C99_END();
}
