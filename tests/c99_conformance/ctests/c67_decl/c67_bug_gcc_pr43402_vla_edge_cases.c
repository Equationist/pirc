/*
 * Regression test for GCC PR43402 / PR46499 / PR61162 / Clang #20420:
 * C99 §6.7.5.2 VLA corner cases:
 *  - sizeof(*(int (*)[++c])0) MUST evaluate ++c
 *  - int (*pv)[++c] = 0; sizeof(*pv) evaluates ++c ONLY at declaration
 *  - typedef int row[i] inside loop re-evaluates on every iteration
 *  - Pointer-to-VLA arithmetic (p2 - p1, p += 2, negative indexing)
 *  - VLA parameter adjustment (sizeof(a) == sizeof(int*) vs sizeof(*b))
 *  - Recursive functions with VLAs and ternary sizeof(VLA) short-circuiting
 */
#include "c99_test.h"
#include <stddef.h>

static int check_vla_param_decay(int n, int a[n], int (*b)[n]) {
    return (sizeof(a) == sizeof(int *) &&
            sizeof(*b) == (size_t)n * sizeof(int) &&
            a[n - 1] == (*b)[n - 1]);
}

static int rec_vla_sum(int depth) {
    if (depth <= 0) {
        return 0;
    }
    int n = depth + 2;
    int buf[n];
    for (int i = 0; i < n; i++) {
        buf[i] = depth * 10 + i;
    }
    int child = rec_vla_sum(depth - 1);
    /* Verify caller's VLA survived recursive callee's VLA intact */
    return child + buf[0] + buf[n - 1];
}

int main(void) {
    C99_BEGIN("c67_bug_gcc_pr43402_vla_edge_cases",
              "GCC PR43402/PR46499/PR61162: VLA sizeof, ptr-to-VLA diff, typedef loop, recursion");

    /* sizeof on cast-to-VLA-ptr MUST evaluate side effect */
    int c = 0;
    size_t s1 = sizeof(*(int (*)[++c])0);
    C99_CHECK_EQ(c, 1);
    C99_CHECK_EQ(s1, 1 * sizeof(int));

    /* Pointer-to-VLA decl evaluates ++c once; sizeof(*pv) MUST NOT re-evaluate */
    int (*pv)[++c] = 0;
    size_t s2 = sizeof(*pv);
    size_t s3 = sizeof(*pv);
    C99_CHECK_EQ(c, 2);
    C99_CHECK_EQ(s2, 2 * sizeof(int));
    C99_CHECK_EQ(s3, 2 * sizeof(int));

    /* Ternary with VLA sizeof evaluates ONLY the selected branch */
    int ta = 0, tb = 0;
    size_t st = c99_opaque_int(1) ? sizeof(int[++ta + 2]) : sizeof(int[++tb + 5]);
    C99_CHECK_EQ(ta, 1);
    C99_CHECK_EQ(tb, 0);
    C99_CHECK_EQ(st, 3 * sizeof(int));

    /* typedef VLA inside loop re-evaluates size each iteration */
    size_t total_bytes = 0;
    for (int i = 1; i <= 5; i++) {
        typedef int row_t[i];
        total_bytes += sizeof(row_t);
    }
    C99_CHECK_EQ(total_bytes, 15 * sizeof(int));

    /* Pointer-to-VLA arithmetic & runtime stride */
    int rows = c99_opaque_int(5);
    int cols = c99_opaque_int(7);
    int mat[rows][cols];
    for (int r = 0; r < rows; r++) {
        for (int k = 0; k < cols; k++) {
            mat[r][k] = r * 100 + k;
        }
    }
    int (*p1)[cols] = &mat[1];
    int (*p2)[cols] = &mat[4];
    C99_CHECK_EQ(p2 - p1, 3);
    p1 += 2;
    C99_CHECK_EQ(p1[0][6], 306);
    C99_CHECK_EQ(p1[-1][5], 205);

    /* VLA parameter decay check */
    C99_CHECK_EQ(check_vla_param_decay(cols, mat[2], &mat[2]), 1);

    /* Recursive VLA preservation */
    /* depth=3: n=5, buf[0]=30, buf[4]=34 -> 64
     * depth=2: n=4, buf[0]=20, buf[3]=23 -> 43
     * depth=1: n=3, buf[0]=10, buf[2]=12 -> 22 => total 129 */
    C99_CHECK_EQ(rec_vla_sum(3), 129);

    C99_END();
}
