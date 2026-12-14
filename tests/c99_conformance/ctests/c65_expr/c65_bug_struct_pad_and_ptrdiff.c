/*
 * Regression test for ISO C99 §6.2.6.1p6-7 (struct padding & union copy)
 * and §6.5.6p9 (pointer subtraction without false signed address overflow).
 */
#include "c99_test.h"
#include <stddef.h>
#include <stdint.h>

struct Padded {
    char a;
    /* 3 bytes padding */
    int b;
};

union SmallU {
    char c;
    int i;
};

struct PtrWrap {
    int *p;
};

static void copy_padded(struct Padded *d, struct Padded *s) { *d = *s; }
static void copy_union(union SmallU *d, union SmallU *s) { *d = *s; }
static void copy_ptrwrap(struct PtrWrap *d, struct PtrWrap *s) { *d = *s; }
static ptrdiff_t ptr_diff_fn(int *p, int *q) { return p - q; }

int main(void) {
    C99_BEGIN("c65_bug_struct_pad_and_ptrdiff",
              "Padded struct/union/ptr-struct copy and pointer subtraction");

    void (*volatile fp_pad)(struct Padded *, struct Padded *) = copy_padded;
    void (*volatile fp_uni)(union SmallU *, union SmallU *) = copy_union;
    void (*volatile fp_ptr)(struct PtrWrap *, struct PtrWrap *) = copy_ptrwrap;
    ptrdiff_t (*volatile fp_diff)(int *, int *) = ptr_diff_fn;

    struct Padded ps, pd;
    ps.a = 5;
    ps.b = 37;
    fp_pad(&pd, &ps);
    C99_CHECK_EQ(pd.a, 5);
    C99_CHECK_EQ(pd.b, 37);

    union SmallU us, ud;
    us.c = 19;
    fp_uni(&ud, &us);
    C99_CHECK_EQ(ud.c, 19);

    int val = 123;
    struct PtrWrap ws, wd;
    ws.p = &val;
    fp_ptr(&wd, &ws);
    C99_CHECK_EQ(*wd.p, 123);

    int arr[16];
    C99_CHECK_EQ(fp_diff(&arr[13], &arr[3]), 10);
    C99_CHECK_EQ(fp_diff(&arr[2], &arr[11]), -9);

    C99_END();
}
