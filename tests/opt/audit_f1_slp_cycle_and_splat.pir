// OPT_LEVEL: -O3
// EXPECT_RET: 42
// Regression: SLP SPLAT/GATHER must never capture values defined inside the
// vectorized tree (prevents cross-lane dependency cycles, dangling deleted SSA
// uses on sibling splat/butterfly, and use-before-def dominance errors).

@a = global [2 x f64] = { 12.0, 24.0 }, align 16
@b = global [2 x f64] = { 3.0, 2.0 }, align 16
@out1 = global [2 x f64] = zeroinit, align 16
@out2 = global [2 x f64] = zeroinit, align 16

func @test_cycle(%pa: ptr, %pb: ptr, %po: ptr) -> void noinline {
.entry:
    %a0 = load.f64 %pa, align 8
    %b0 = load.f64 %pb, align 8
    %pb1 = ptr_add.i64 %pb, 8
    %b1 = load.f64 %pb1, align 8
    %x0 = fdiv.f64 %a0, %b0
    %x1 = fdiv.f64 %x0, %b1
    store.f64 %x0, %po, align 8
    %po1 = ptr_add.i64 %po, 8
    store.f64 %x1, %po1, align 8
    ret
}

func @test_splat_in_tree(%pa: ptr, %po: ptr) -> f64 noinline {
.entry:
    %a0 = load.f64 %pa, align 8
    %pa1 = ptr_add.i64 %pa, 8
    %a1 = load.f64 %pa1, align 8
    %b0 = fdiv.f64 %a0, %a0
    %b1 = fdiv.f64 %a1, %a0
    store.f64 %b0, %po, align 8
    %po1 = ptr_add.i64 %po, 8
    store.f64 %b1, %po1, align 8
    ret %a0
}

export func @main() -> i32 cc "c" {
.entry:
    %pa = addr @a
    %pb = addr @b
    %po1 = addr @out1
    %po2 = addr @out2
    call @test_cycle(%pa, %pb, %po1)
    %ext = call @test_splat_in_tree(%pa, %po2)
    // out1 = [12/3 = 4, 4/2 = 2]; out2 = [12/12 = 1, 24/12 = 2]; ext = 12
    %r0 = load.f64 %po1, align 8
    %po1_1 = ptr_add.i64 %po1, 8
    %r1 = load.f64 %po1_1, align 8
    %r2 = load.f64 %po2, align 8
    %po2_1 = ptr_add.i64 %po2, 8
    %r3 = load.f64 %po2_1, align 8
    // 4 + 2 + 1 + 2 + 12 = 21 -> * 2 = 42
    %s0 = fadd.f64 %r0, %r1
    %s1 = fadd.f64 %s0, %r2
    %s2 = fadd.f64 %s1, %r3
    %s3 = fadd.f64 %s2, %ext
    %s4 = fadd.f64 %s3, %s3
    %res = fptosi.i32 %s4
    ret %res
}
