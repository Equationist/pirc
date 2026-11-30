/*
 * ISO C99 §6.7.5.2, §6.5.3.4: Variable-length arrays (1D/2D/3D VLAs,
 * sizeof runtime side-effects, typedef VLA snapshot, VLA function params,
 * and loop stack reclamation across goto).
 */
#include "c99_test.h"

static int sum_vla_2d(int rows, int cols, int mat[rows][cols]) {
    int total = 0;
    for (int r = 0; r < rows; r++) {
        for (int c = 0; c < cols; c++) {
            total += mat[r][c];
        }
    }
    return total;
}

int main(void) {
    C99_BEGIN("c67_c99_vla_comprehensive", "C99 VLAs: 1D/2D, sizeof side-effects, typedef snapshot, params");

    int r = c99_opaque_int(3);
    int c = c99_opaque_int(4);
    int m[r][c];
    C99_CHECK_EQ(sizeof(m), (size_t)(r * c) * sizeof(int));
    C99_CHECK_EQ(sizeof(m[0]), (size_t)c * sizeof(int));

    for (int i = 0; i < r; i++) {
        for (int j = 0; j < c; j++) {
            m[i][j] = i * 10 + j;
        }
    }
    C99_CHECK_EQ(sum_vla_2d(r, c, m), 138);

    /* typedef VLA evaluates size at declaration point, NOT when used */
    int n = c99_opaque_int(5);
    typedef int vla_t[n];
    n = 99;
    C99_CHECK_EQ(sizeof(vla_t), 5 * sizeof(int));

    /* sizeof evaluates side effects ONLY for VLA operand */
    int se = 0;
    size_t s1 = sizeof(int[++se]);
    C99_CHECK_EQ(se, 1);
    C99_CHECK_EQ(s1, sizeof(int));

    int fixed[4] = { 1, 2, 3, 4 };
    size_t s2 = sizeof(fixed[++se]); /* non-VLA: MUST NOT evaluate ++se */
    C99_CHECK_EQ(se, 1);
    C99_CHECK_EQ(s2, sizeof(int));

    /* Loop stack reclamation with goto out of VLA scope */
    int acc = 0;
    for (int k = 0; k < 2000; k++) {
        int sz = c99_opaque_int(256);
        char buf[sz];
        buf[0] = (char)(k & 0x7f);
        buf[sz - 1] = (char)((k + 1) & 0x7f);
        acc += (unsigned char)buf[0] + (unsigned char)buf[sz - 1];
        if (k == 1999) {
            goto done_loop;
        }
    }
done_loop:
    C99_CHECK(acc > 0);

    C99_END();
}
