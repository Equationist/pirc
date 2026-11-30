/*
 * Regression test for GCC PR52400 / C99 DR 257 / §6.5.2.5:
 * Compound literal lifetimes across goto backward jumps, lvalue mutability,
 * nested designated compound literals, and ternary/comma compound literals.
 */
#include "c99_test.h"

struct Inner {
    int x;
    int y;
};

struct Outer {
    struct Inner *p;
    int tag;
};

int main(void) {
    C99_BEGIN("c65_bug_gcc_pr52400_compound_lit_lifetime",
              "GCC PR52400/DR 257: compound literal goto re-init, lvalue, nested, ternary");

    /* Backward goto past compound literal MUST re-initialize it each pass */
    int iter = 0;
    int sum = 0;
again:;
    int *cl = (int [2]){ 10, iter };
    sum += cl[0] + cl[1];
    cl[0] = 9999; /* must not persist after goto again */
    iter++;
    if (iter < 4) {
        goto again;
    }
    C99_CHECK_EQ(sum, 4 * 10 + (0 + 1 + 2 + 3));

    /* Compound literal as modifiable lvalue */
    int v1 = ((int){ 5 } = 42);
    int v2 = ++(int){ 10 };
    C99_CHECK_EQ(v1, 42);
    C99_CHECK_EQ(v2, 11);

    struct Inner *ip = &(struct Inner){ .y = 20, .x = 10 };
    ip->x += 5;
    C99_CHECK_EQ(ip->x, 15);
    C99_CHECK_EQ(ip->y, 20);

    /* Nested designated compound literals */
    struct Outer o = (struct Outer){
        .tag = 7,
        .p = &(struct Inner){ .y = c99_opaque_int(33), .x = c99_opaque_int(11) },
    };
    C99_CHECK_EQ(o.tag, 7);
    C99_CHECK_EQ(o.p->x, 11);
    C99_CHECK_EQ(o.p->y, 33);

    /* Compound literal in ternary ?: */
    int cond = c99_opaque_int(0);
    struct Inner res = cond ? (struct Inner){ 1, 2 } : (struct Inner){ 3, 4 };
    C99_CHECK_EQ(res.x, 3);
    C99_CHECK_EQ(res.y, 4);

    C99_END();
}
