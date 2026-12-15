; MODE: HIR
; EXPECT_RET: 0
; Regression for secondary/cross-arch backend audit fixes:
;   1. 64-bit alloca_dyn must zero-extend i32 size operands (e.g. wrapped
;      add.i32 0xFFFFFFFF + 17 -> 16 bytes, and trunc.i32 with dirty upper bits)
;      and honor align > 16 (align 32, also covering PIC18/PIC16 alignment cap).
;   2. MIPS64 mul_wide_u.i32 / mul_wide_s.i32 and shr.i32 must produce
;      canonically sign-extended 32-bit values and accurate vprops when fed
;      into add.i32 / cmp / sext.i64 / zext.i64.
.target "x86_64-unknown-linux-gnu"

.proc @test_alloca_dyn_i32 (%raw64: i64, %delta: i32, %dirty64: i64) : i32, noinline
entry:
    %u32 = and.i64 %raw64, 4294967295
    %base = trunc.i32 %u32
    %sz1 = add.i32 %base, %delta
    %sp1 = stacksave
    %p1 = alloca_dyn %sz1, align 32
    %p1i = ptrtoint.iptr %p1
    %p1rem = and.iptr %p1i, 31
    %ok1 = cmp_eq.iptr %p1rem, 0
    store.i32 13579, %p1, align 4
    %p1_hi = ptr_add.i32 %p1, 12
    store.i32 24680, %p1_hi, align 4
    %v1a = load.i32 %p1, align 4
    %v1b = load.i32 %p1_hi, align 4
    stackrestore %sp1
    %ok2 = cmp_eq.i32 %v1a, 13579
    %ok3 = cmp_eq.i32 %v1b, 24680

    %sz2 = trunc.i32 %dirty64
    %sp2 = stacksave
    %p2 = alloca_dyn %sz2, align 32
    %p2i = ptrtoint.iptr %p2
    %p2rem = and.iptr %p2i, 31
    %ok4 = cmp_eq.iptr %p2rem, 0
    store.i32 97531, %p2, align 4
    %p2_hi = ptr_add.i32 %p2, 12
    store.i32 86420, %p2_hi, align 4
    %v2a = load.i32 %p2, align 4
    %v2b = load.i32 %p2_hi, align 4
    stackrestore %sp2
    %ok5 = cmp_eq.i32 %v2a, 97531
    %ok6 = cmp_eq.i32 %v2b, 86420

    %a1 = and.i8 %ok1, %ok2
    %a2 = and.i8 %ok3, %ok4
    %a3 = and.i8 %ok5, %ok6
    %a4 = and.i8 %a1, %a2
    %ok = and.i8 %a4, %a3
    %r = select.i32 %ok, 0, 1
    ret %r
.endproc

.proc @test_mips64_canon (%a: i32, %b: i32, %sh0: i32, %sh1: i32, %sn_a: i32, %sn_b: i32) : i32, noinline
entry:
    %lo_u, %hi_u = mul_wide_u.i32 %a, %b
    %lo_s, %hi_s = mul_wide_s.i32 %a, %b
    %lo_sn, %hi_sn = mul_wide_s.i32 %sn_a, %sn_b

    %shr0_v = shr.i32 %hi_u, %sh0
    %shr0_c = shr.i32 %hi_u, 0
    %shr1_v = shr.i32 %hi_u, %sh1
    %shr1_c = shr.i32 %hi_u, 1

    %sum1 = add.i32 %lo_u, %hi_u
    %sum2 = add.i32 %shr0_v, 2
    %sum3 = add.i32 %shr0_c, 2
    %sum4 = add.i32 %lo_s, %hi_s
    %sum5 = add.i32 %shr1_v, %shr1_c
    %sum6 = add.i32 %lo_sn, %hi_sn

    %c1 = cmp_eq.i32 %sum1, -1
    %c2 = cmp_eq.i32 %sum2, 0
    %c3 = cmp_eq.i32 %sum3, 0
    %c4 = cmp_eq.i32 %sum4, 1
    %c5 = cmp_eq.i32 %sum5, -2
    %c6 = cmp_eq.i32 %sum6, -2147483647

    %sext_hi = sext.i64 %hi_u
    %zext_lo = zext.i64 %lo_u
    %sext_s0v = sext.i64 %shr0_v
    %zext_s0v = zext.i64 %shr0_v
    %sext_s0c = sext.i64 %shr0_c
    %zext_s0c = zext.i64 %shr0_c
    %zext_s1c = zext.i64 %shr1_c
    %sext_losn = sext.i64 %lo_sn
    %sext_hisn = sext.i64 %hi_sn

    %c7 = cmp_eq.i64 %sext_hi, -2
    %c8 = cmp_eq.i64 %zext_lo, 1
    %c9 = cmp_eq.i64 %sext_s0v, -2
    %c10 = cmp_eq.i64 %zext_s0v, 4294967294
    %c11 = cmp_eq.i64 %sext_s0c, -2
    %c12 = cmp_eq.i64 %zext_s0c, 4294967294
    %c13 = cmp_eq.i64 %zext_s1c, 2147483647
    %c14 = cmp_eq.i64 %sext_losn, -2147483645
    %c15 = cmp_eq.i64 %sext_hisn, -2

    %k1 = and.i8 %c1, %c2
    %k2 = and.i8 %c3, %c4
    %k3 = and.i8 %c5, %c6
    %k4 = and.i8 %c7, %c8
    %k5 = and.i8 %c9, %c10
    %k6 = and.i8 %c11, %c12
    %k7 = and.i8 %c13, %c14
    %k8 = and.i8 %k7, %c15

    %m1 = and.i8 %k1, %k2
    %m2 = and.i8 %k3, %k4
    %m3 = and.i8 %k5, %k6
    %m4 = and.i8 %m1, %m2
    %m5 = and.i8 %m3, %k8
    %ok = and.i8 %m4, %m5
    %r = select.i32 %ok, 0, 2
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @test_alloca_dyn_i32(4294967295, 17, 21474836496)
    %r2 = call @test_mips64_canon(-1, -1, 0, 1, -2147483647, 3)
    %res = or.i32 %r1, %r2
    ret %res
.endproc
