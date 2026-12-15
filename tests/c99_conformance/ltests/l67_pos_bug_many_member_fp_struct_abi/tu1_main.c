/*
 * Regression test (cc-pir H1): >32-member <=64B struct/union FP ABI classification.
 * Verifies exact cc-pir <-> clang ABI interop for a 16-byte struct with 33 bitfields
 * plus a double, and a 16-byte union with >32 members including double pair.
 */
#include "c99_test.h"
#include "interop.h"

struct ManyBitfieldsAndDouble ccpir_add_many_bf_double(struct ManyBitfieldsAndDouble s, double delta) {
    s.b0 ^= 1u;
    s.b32 ^= 1u;
    s.d += delta;
    return s;
}

union ManyMembersFloatUnion ccpir_swap_many_union(union ManyMembersFloatUnion u) {
    union ManyMembersFloatUnion r;
    r.pair.x = u.pair.y;
    r.pair.y = u.pair.x;
    return r;
}

int main(void) {
    C99_BEGIN("l67_pos_bug_many_member_fp_struct_abi",
              "cc-pir <-> clang ABI interop for >32-member 16B FP struct/union");

    C99_CHECK_EQ((int)sizeof(struct ManyBitfieldsAndDouble), 16);
    C99_CHECK_EQ((int)sizeof(union ManyMembersFloatUnion), 16);

    struct ManyBitfieldsAndDouble s = {0};
    s.b0 = 1u;
    s.b15 = 1u;
    s.b32 = 1u;
    s.d = 12.25;

    struct ManyBitfieldsAndDouble r = clang_add_many_bf_double(s, 3.5);
    C99_CHECK_EQ((int)r.b0, 0);
    C99_CHECK_EQ((int)r.b15, 1);
    C99_CHECK_EQ((int)r.b32, 0);
    C99_CHECK_DBL(r.d, 15.75, 1e-12);

    union ManyMembersFloatUnion u;
    u.pair.x = -4.5;
    u.pair.y = 9.75;
    union ManyMembersFloatUnion ur = clang_swap_many_union(u);
    C99_CHECK_DBL(ur.pair.x, 9.75, 1e-12);
    C99_CHECK_DBL(ur.pair.y, -4.5, 1e-12);

    C99_CHECK_EQ(clang_verify_ccpir_many_member_callbacks(), 0);

    C99_END();
}
