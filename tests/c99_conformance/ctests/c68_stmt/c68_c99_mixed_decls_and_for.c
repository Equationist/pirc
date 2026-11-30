/*
 * ISO C99 §6.8.2 (mixed declarations & statements), §6.8.5 (for-init
 * declarations and block scoping), and §6.8.4p3 (selection statement scopes).
 */
#include "c99_test.h"

int main(void) {
    C99_BEGIN("c68_c99_mixed_decls_and_for", "C99 mixed declarations, for-init scoping, and shadowing");

    int x = c99_opaque_int(100);
    x += 5;
    int y = x * 2;
    C99_CHECK_EQ(y, 210);

    /* C99 §6.8.5p5: for-init scope is outer to loop body scope */
    int sum = 0;
    int i = 777;
    for (int i = 0; i < 5; i++) {
        sum += i;
        {
            int i = 1000;
            sum += (i == 1000) ? 1 : 0;
        }
        /* C99 allows redeclaring loop-header variable directly in loop body! */
        int shadowed = i;
        C99_CHECK(shadowed >= 0 && shadowed < 5);
    }
    C99_CHECK_EQ(i, 777);
    C99_CHECK_EQ(sum, 10 + 5);

    /* Multiple consecutive for loops declaring same loop variable */
    int total = 0;
    for (int k = 1; k <= 3; k++) {
        total += k;
    }
    for (int k = 10; k <= 12; k++) {
        total += k;
    }
    C99_CHECK_EQ(total, 6 + 33);

    C99_END();
}
