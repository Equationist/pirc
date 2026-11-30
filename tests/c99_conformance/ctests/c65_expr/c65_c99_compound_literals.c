/*
 * ISO C99 §6.5.2.5: Compound literals (file-scope static lifetime,
 * block-scope automatic lifetime, loop re-initialization, mutability,
 * const compound literals, structs, arrays, and _Complex).
 */
#include "c99_test.h"
#include <complex.h>

struct Pair {
    int x;
    int y;
};

static int *g_arr = (int []){ 10, 20, 30 };
static struct Pair *g_pair = &(struct Pair){ .y = 99, .x = 11 };

static int sum_pair(const struct Pair *p) {
    return p->x + p->y;
}

int main(void) {
    C99_BEGIN("c65_c99_compound_literals", "C99 compound literals: static, auto, loop re-init, mutable");

    C99_CHECK_EQ(g_arr[0] + g_arr[1] + g_arr[2], 60);
    C99_CHECK_EQ(g_pair->x, 11);
    C99_CHECK_EQ(g_pair->y, 99);

    /* File-scope compound literal is modifiable */
    g_arr[1] = 200;
    C99_CHECK_EQ(g_arr[1], 200);

    /* Passing address of compound literal */
    int a = c99_opaque_int(7);
    int b = c99_opaque_int(13);
    C99_CHECK_EQ(sum_pair(&(struct Pair){ a, b }), 20);

    /* Loop-scope compound literal MUST re-initialize on each iteration */
    int acc = 0;
    for (int i = 0; i < 4; i++) {
        int *p = (int [2]){ 5, i };
        acc += p[0] + p[1];
        p[0] = 999; /* must not persist into next iteration */
    }
    C99_CHECK_EQ(acc, 5 * 4 + (0 + 1 + 2 + 3));

    /* Complex compound literal */
    double _Complex *zp = &(double _Complex){ 3.0 + 4.0 * I };
    C99_CHECK_DBL(creal(*zp), 3.0, 0.0);
    C99_CHECK_DBL(cimag(*zp), 4.0, 0.0);
    *zp += 1.0 - 2.0 * I;
    C99_CHECK_DBL(creal(*zp), 4.0, 0.0);
    C99_CHECK_DBL(cimag(*zp), 2.0, 0.0);

    C99_END();
}
