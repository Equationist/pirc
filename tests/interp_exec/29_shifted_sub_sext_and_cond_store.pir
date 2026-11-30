// EXPECT_RET: 92
// Regression test for ARM64 fusion Pass C/D/E isolation (sub(0, shl(sext(i32), 4))),
// ubfx + extended ptr_add, signed pow2 div_s, and triangle conditional-store if-conversion.
target "aarch64-apple-darwin"

func @test_neg_shl_sext(%arr: ptr, %n: i32) -> i64 {
.entry:
    %sx  = sext.i64 %n
    %sh  = shl.i64 %sx, 4 [mask]
    %neg = sub.i64 0, %sh [wrap]
    %p1  = ptr_add.i64 %arr, %neg
    %p2  = ptr_add.i64 %p1, 64
    %v   = load.i64 %p2, align 8
    ret %v
}

func @test_cond_store(%p: ptr, %a: i32, %b: i32, %c: i32) -> i32 {
.entry:
    store.i32 %a, %p, align 4
    %v0 = load.i32 %p, align 4
    %g1 = cmp_gt_s.i32 %b, %v0
    br %g1, .s1, .m1
.s1:
    store.i32 %b, %p, align 4
    jmp .m1
.m1:
    %v1 = load.i32 %p, align 4
    %g2 = cmp_gt_s.i32 %c, %v1
    br %g2, .s2, .m2
.s2:
    store.i32 %c, %p, align 4
    jmp .m2
.m2:
    %res = load.i32 %p, align 4
    ret %res
}

func @test_divs(%x: i32) -> i32 {
.entry:
    %q8 = div_s.i32 %x, 8
    %q2 = div_s.i32 %x, 2
    %s  = add.i32 %q8, %q2 [wrap]
    ret %s
}

export func @main() -> i32 cc "c" {
.entry:
    %buf = alloca.ptr 128, align 8
    %p0  = ptr_add.i64 %buf, 0
    %p1  = ptr_add.i64 %buf, 16
    %p2  = ptr_add.i64 %buf, 32
    %p3  = ptr_add.i64 %buf, 48
    %p4  = ptr_add.i64 %buf, 64
    store.i64 10, %p0, align 8
    store.i64 20, %p1, align 8
    store.i64 30, %p2, align 8
    store.i64 40, %p3, align 8
    store.i64 50, %p4, align 8

    // arr + 64 - 2*16 = arr + 32 -> 30
    %r1 = call @test_neg_shl_sext(%buf, 2)
    // arr + 64 - 3*16 = arr + 16 -> 20
    %r2 = call @test_neg_shl_sext(%buf, 3)

    %slot = alloca.ptr 4, align 4
    %m1 = call @test_cond_store(%slot, -5, 12, 7)
    %m2 = call @test_cond_store(%slot, 20, 3, 25)

    // -9/8 + -9/2 = -1 + -4 = -5; 17/8 + 17/2 = 2 + 8 = 10
    %d1 = call @test_divs(-9)
    %d2 = call @test_divs(17)

    // Expected: (30 + 20) + (12 + 25) + (-5 + 10) = 50 + 37 + 5 = 92
    %r1i = trunc.i32 %r1
    %r2i = trunc.i32 %r2
    %t0  = add.i32 %r1i, %r2i [wrap]
    %t1  = add.i32 %m1, %m2 [wrap]
    %t2  = add.i32 %d1, %d2 [wrap]
    %t3  = add.i32 %t0, %t1 [wrap]
    %ans = add.i32 %t3, %t2 [wrap]
    ret %ans
}
