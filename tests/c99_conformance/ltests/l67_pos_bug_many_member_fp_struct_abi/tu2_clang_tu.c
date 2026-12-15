#include "interop.h"
#include <math.h>

struct ManyBitfieldsAndDouble clang_add_many_bf_double(struct ManyBitfieldsAndDouble s, double delta) {
    s.b0 ^= 1u;
    s.b32 ^= 1u;
    s.d += delta;
    return s;
}

union ManyMembersFloatUnion clang_swap_many_union(union ManyMembersFloatUnion u) {
    union ManyMembersFloatUnion r;
    r.pair.x = u.pair.y;
    r.pair.y = u.pair.x;
    return r;
}

int clang_verify_ccpir_many_member_callbacks(void) {
    struct ManyBitfieldsAndDouble s = {0};
    s.b0 = 1u;
    s.b7 = 1u;
    s.b32 = 0u;
    s.d = 100.5;
    struct ManyBitfieldsAndDouble r = ccpir_add_many_bf_double(s, -0.25);
    if (r.b0 != 0u || r.b7 != 1u || r.b32 != 1u || fabs(r.d - 100.25) > 1e-12)
        return 1;

    union ManyMembersFloatUnion u;
    u.pair.x = 1.25;
    u.pair.y = -7.5;
    union ManyMembersFloatUnion ur = ccpir_swap_many_union(u);
    if (fabs(ur.pair.x - (-7.5)) > 1e-12 || fabs(ur.pair.y - 1.25) > 1e-12)
        return 2;

    return 0;
}
