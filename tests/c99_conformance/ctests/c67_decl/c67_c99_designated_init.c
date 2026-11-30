/*
 * ISO C99 §6.7.8: Designated initializers (nested structs/arrays,
 * out-of-order, overrides, static & automatic, union member switching).
 */
#include "c99_test.h"

struct Inner {
    int a;
    int b[3];
};

struct Outer {
    struct Inner in;
    int tail;
};

union U {
    int i;
    double d;
};

static struct Outer g_out = {
    .tail = 99,
    .in.b[2] = 77,
    .in.a = 11,
    .in.b[0] = 55,
};

static int g_arr[6] = { [4] = 40, [1] = 10, 20, [0] = 5 };

int main(void) {
    C99_BEGIN("c67_c99_designated_init", "C99 designated initializers (nested, out-of-order, static/auto)");

    C99_CHECK_EQ(g_out.in.a, 11);
    C99_CHECK_EQ(g_out.in.b[0], 55);
    C99_CHECK_EQ(g_out.in.b[1], 0);
    C99_CHECK_EQ(g_out.in.b[2], 77);
    C99_CHECK_EQ(g_out.tail, 99);

    C99_CHECK_EQ(g_arr[0], 5);
    C99_CHECK_EQ(g_arr[1], 10);
    C99_CHECK_EQ(g_arr[2], 20);
    C99_CHECK_EQ(g_arr[3], 0);
    C99_CHECK_EQ(g_arr[4], 40);
    C99_CHECK_EQ(g_arr[5], 0);

    int x = c99_opaque_int(7);
    struct Outer local = {
        .in = { .b = { [1] = x * 2, [2] = x * 3 }, .a = x },
        .tail = -1,
    };
    C99_CHECK_EQ(local.in.a, 7);
    C99_CHECK_EQ(local.in.b[0], 0);
    C99_CHECK_EQ(local.in.b[1], 14);
    C99_CHECK_EQ(local.in.b[2], 21);
    C99_CHECK_EQ(local.tail, -1);

    union U u = { .d = 3.5 };
    C99_CHECK_DBL(u.d, 3.5, 0.0);

    C99_END();
}
