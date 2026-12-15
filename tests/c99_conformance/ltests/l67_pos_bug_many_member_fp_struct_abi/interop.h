#ifndef C99_MANY_MEMBER_FP_ABI_H
#define C99_MANY_MEMBER_FP_ABI_H

/* 34 active members (> 32), total size = 16 bytes (<= 64).
 * On SysV x86-64, first 8-byte eightbyte is INTEGER (bitfields) and second
 * 8-byte eightbyte is SSE (double d). Falling back to an opaque byte array
 * would misclassify the second eightbyte as INTEGER and corrupt `d` across
 * cc-pir <-> clang calls. */
struct ManyBitfieldsAndDouble {
    unsigned b0:1, b1:1, b2:1, b3:1, b4:1, b5:1, b6:1, b7:1;
    unsigned b8:1, b9:1, b10:1, b11:1, b12:1, b13:1, b14:1, b15:1;
    unsigned b16:1, b17:1, b18:1, b19:1, b20:1, b21:1, b22:1, b23:1;
    unsigned b24:1, b25:1, b26:1, b27:1, b28:1, b29:1, b30:1, b31:1;
    unsigned b32:1;
    double d;
};

/* 34 active members (> 32) in a 16-byte union containing floating-point fields. */
union ManyMembersFloatUnion {
    unsigned u0:1, u1:1, u2:1, u3:1, u4:1, u5:1, u6:1, u7:1;
    unsigned u8:1, u9:1, u10:1, u11:1, u12:1, u13:1, u14:1, u15:1;
    unsigned u16:1, u17:1, u18:1, u19:1, u20:1, u21:1, u22:1, u23:1;
    unsigned u24:1, u25:1, u26:1, u27:1, u28:1, u29:1, u30:1, u31:1;
    unsigned u32:1;
    struct { double x; double y; } pair;
};

struct ManyBitfieldsAndDouble clang_add_many_bf_double(struct ManyBitfieldsAndDouble s, double delta);
union ManyMembersFloatUnion clang_swap_many_union(union ManyMembersFloatUnion u);

struct ManyBitfieldsAndDouble ccpir_add_many_bf_double(struct ManyBitfieldsAndDouble s, double delta);
union ManyMembersFloatUnion ccpir_swap_many_union(union ManyMembersFloatUnion u);
int clang_verify_ccpir_many_member_callbacks(void);

#endif
