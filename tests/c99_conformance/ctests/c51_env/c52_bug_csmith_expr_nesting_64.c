/*
 * Regression test for Csmith seed 293 & ISO C99 §5.2.4.1 (minimum 63 nested
 * parenthesized expressions within a full expression). Previously slimcc-pir's
 * parse_depth > 256 guard tripped at ~45 nested calls/parens because assign,
 * conditional, and unary each incremented parse_depth per nesting level.
 */
#include "c99_test.h"

static int inc(int x) {
    return x + 1;
}

#define NEST8(e)  (inc((inc((inc((inc((inc((inc((inc((inc(e))))))))))))))))
#define NEST32(e) NEST8(NEST8(NEST8(NEST8(e))))
#define NEST64(e) NEST32(NEST32(e))

int main(void) {
    C99_BEGIN("c52_bug_csmith_expr_nesting_64",
              "Csmith seed 293 / C99 §5.2.4.1: >64 nested parenthesized call expressions");

    int x = c99_opaque_int(10);
    int r = NEST64(x); /* 64 nested calls + 128 nested parentheses */
    C99_CHECK_EQ(r, 74);

    C99_END();
}
