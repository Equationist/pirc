// MODE: HIR
// EXPECT_RET: 0
// Regression for Audit A2: Big-Endian PIR_OP_BITCAST must convert via target memory
// layout so cross-width vector/scalar bitcasts match store+load semantics on BE targets.
target "s390x-unknown-linux-gnu"

export func @main() -> i32 cc "c" nounwind {
.entry:
    %v0 = splat.v2i32 0x11223344
    %v1 = insert.v2i32 %v0, 0x55667788, 1

    %bc64 = bitcast.i64 %v1
    %s64 = alloca v2i32, align 8
    store.v2i32 %v1, %s64, align 8
    %ld64 = load.i64 %s64, align 8
    %ok1 = cmp_eq.i64 %bc64, %ld64

    %bv = bitcast.v2i32 %ld64
    %e0 = extract.v2i32 %bv, 0
    %e1 = extract.v2i32 %bv, 1
    %ok2 = cmp_eq.i32 %e0, 0x11223344
    %ok3 = cmp_eq.i32 %e1, 0x55667788

    %w0 = splat.v4i32 0x01020304
    %w1 = insert.v4i32 %w0, 0x05060708, 1
    %w2 = insert.v4i32 %w1, 0x090A0B0C, 2
    %w3 = insert.v4i32 %w2, 0x0D0E0F10, 3

    %bc_b = bitcast.v16i8 %w3
    %s16 = alloca v4i32, align 16
    store.v4i32 %w3, %s16, align 16
    %ld_b = load.v16i8 %s16, align 16

    %b0_bc = extract.v16i8 %bc_b, 0
    %b0_ld = extract.v16i8 %ld_b, 0
    %b3_bc = extract.v16i8 %bc_b, 3
    %b3_ld = extract.v16i8 %ld_b, 3
    %b15_bc = extract.v16i8 %bc_b, 15
    %b15_ld = extract.v16i8 %ld_b, 15

    %ok4 = cmp_eq.i8 %b0_bc, %b0_ld
    %ok5 = cmp_eq.i8 %b3_bc, %b3_ld
    %ok6 = cmp_eq.i8 %b15_bc, %b15_ld

    %a1 = and.i8 %ok1, %ok2
    %a2 = and.i8 %ok3, %ok4
    %a3 = and.i8 %ok5, %ok6
    %a4 = and.i8 %a1, %a2
    %ok = and.i8 %a4, %a3
    %r  = select.i32 %ok, 0, 1
    ret %r
}
