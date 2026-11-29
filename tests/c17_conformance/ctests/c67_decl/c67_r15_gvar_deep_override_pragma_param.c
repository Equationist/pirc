/* C17 §6.7.9 + §6.10.9: deep designated overrides on static initializers
 * (reloc removal, string/array/bitfield zeroing) and _Pragma in func_params. */
#include "c17_test.h"
#include <stddef.h>

static int g_target = 77;

typedef struct {
    int *p;
    char s[8];
    unsigned bf : 5;
    unsigned keep : 3;
} Inner;

typedef struct {
    Inner in;
    int arr[4];
} Mid;

typedef struct {
    Mid mid;
    int tag;
} Outer;

static Outer ov_outer = {
    .mid = { { &g_target, "abcdefg", 19, 5 }, { 10, 20, 30, 40 } },
    .mid.in.p = 0,
    .mid.in.s = "hi",
    .mid.in.bf = 0,
    .mid.arr = { 1, 2 },
    .tag = 456
};

static int add_pragma_params(
    _Pragma("pack(push, 1)") int a,
    _Pragma("pack(pop)") int b) {
    return a + b;
}

int main(void) {
    C17_BEGIN("c67_r15_gvar_deep_override_pragma_param",
              "C17 deep designated initializer overrides and _Pragma in func_params");

    C17_CHECK(ov_outer.mid.in.p == 0);
    C17_CHECK_EQ(ov_outer.mid.in.s[0], 'h');
    C17_CHECK_EQ(ov_outer.mid.in.s[1], 'i');
    for (int i = 2; i < 8; i++) {
        C17_CHECK_EQ(ov_outer.mid.in.s[i], 0);
    }
    C17_CHECK_EQ(ov_outer.mid.in.bf, 0u);
    C17_CHECK_EQ(ov_outer.mid.in.keep, 5u);
    C17_CHECK_EQ(ov_outer.mid.arr[0], 1);
    C17_CHECK_EQ(ov_outer.mid.arr[1], 2);
    C17_CHECK_EQ(ov_outer.mid.arr[2], 0);
    C17_CHECK_EQ(ov_outer.mid.arr[3], 0);
    C17_CHECK_EQ(ov_outer.tag, 456);
    C17_CHECK_EQ(add_pragma_params(13, 29), 42);

    C17_END();
}
