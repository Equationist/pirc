// MODE: HIR
// EXPECT_RET: 0
// Regression for Fix B4 (RV64 & LoongArch64 backends):
//   1. ptr_add.i32 sign-extension (small/large negative constants, u32 bit-patterns, register)
//   2. Dead shl [trap] preservation (must not be elided when result is unused)
//   3. Unsigned scalar i32 div_u/rem_u (trapping & [unsafe]) with MSB-set inputs + SEXT32 check
//   4. Unsigned vector v4i32/v2i32 div_u/rem_u (trapping & [unsafe]) with MSB-set lanes (LA464 div.du/mod.du)
//   5. Trapping & saturating vector/scalar fptosi/fptoui (i8/i16/i32/i64, NaN/inf/clamp)
//   6. LSX & RVV shuffles covering lo==hi==0, lo==hi!=0, hi==0, lo==0, and general masks
target "riscv64-unknown-elf"

func @test_ptr_add_i32_large() -> i32 cc "c" nounwind {
.entry:
    %buf = alloca.ptr 4128, align 8
    %p0  = ptr_add.i64 %buf, 0
    %p1  = ptr_add.i64 %buf, 4
    %p2  = ptr_add.i64 %buf, 8
    %end = ptr_add.i64 %buf, 4096
    store.i32 101, %p0, align 4
    store.i32 202, %p1, align 4
    store.i32 303, %p2, align 4

    // Large negative i32 constant as u32 bit-pattern (-4096 = 0xFFFFF000 = 4294963200)
    %q0 = ptr_add.i32 %end, 4294963200
    %v0 = load.i32 %q0, align 4

    // Large negative i32 constant (-4092)
    %q1 = ptr_add.i32 %end, -4092
    %v1 = load.i32 %q1, align 4

    // Register negative i32 offset (-4088)
    %off = add.i32 -4088, 0 [wrap]
    %q2 = ptr_add.i32 %end, %off
    %v2 = load.i32 %q2, align 4

    %s0 = add.i32 %v0, %v1 [wrap]
    %s1 = add.i32 %s0, %v2 [wrap]
    // Expected: 101 + 202 + 303 = 606
    ret %s1
}

export func @test_dead_shl_trap(%x: i32, %sh: i32) -> i32 cc "c" nounwind {
.entry:
    // Unused result: MUST NOT be elided because of [trap]!
    %dead = shl.i32 %x, %sh [trap]
    %r = add.i32 %x, 7 [wrap]
    ret %r
}

func @test_u32_div_rem_sext32(%a: i32, %b: i32) -> i64 cc "c" nounwind {
.entry:
    // Trapping unsigned i32 div/rem with MSB-set dividend (e.g. 0x80000005 / 1 = 0x80000005)
    %q1 = div_u.i32 %a, %b
    %r1 = rem_u.i32 %a, %b
    // Unsafe unsigned i32 div/rem
    %q2 = div_u.i32 %a, %b [unsafe]
    %r2 = rem_u.i32 %a, %b [unsafe]
    // Verify SEXT32 invariant holds on div.du/mod.du results on LoongArch64!
    %q1_64 = sext.i64 %q1
    %q2_64 = sext.i64 %q2
    %cmp_s = cmp_lt_s.i32 %q1, 0
    %cmp64 = zext.i64 %cmp_s
    %r_sum = add.i32 %r1, %r2 [wrap]
    %r_64  = sext.i64 %r_sum
    %acc0  = xor.i64 %q1_64, %q2_64
    %acc1  = add.i64 %acc0, %cmp64 [wrap]
    %acc2  = add.i64 %acc1, %r_64 [wrap]
    ret %acc2
}

func @test_vec_u32_div_rem() -> i32 cc "c" nounwind {
.entry:
    // v4i32 unsigned div & rem (trapping + unsafe) with MSB-set lanes
    %a0 = splat.v4i32 -2147483648
    %a1 = insert.v4i32 %a0, -16, 1
    %a2 = insert.v4i32 %a1, -1000000001, 2
    %a3 = insert.v4i32 %a2, -1, 3

    %b0 = splat.v4i32 2
    %b1 = insert.v4i32 %b0, 3, 1
    %b2 = insert.v4i32 %b1, 7, 2
    %b3 = insert.v4i32 %b2, 1, 3

    %qt = div_u.v4i32 %a3, %b3
    %rt = rem_u.v4i32 %a3, %b3
    %qu = div_u.v4i32 %a3, %b3 [unsafe]
    %ru = rem_u.v4i32 %a3, %b3 [unsafe]

    // Expected quotients:
    //   lane 0: 0x80000000 / 2 = 0x40000000 (1073741824)
    //   lane 1: 0xFFFFFFF0 / 3 = 1431655760 (rem 0)
    //   lane 2: 0xC46535FF / 7 = 470709613 (rem 4)
    //   lane 3: 0xFFFFFFFF / 1 = -1 (rem 0)
    %qt0 = extract.v4i32 %qt, 0
    %qt1 = extract.v4i32 %qt, 1
    %qt2 = extract.v4i32 %qt, 2
    %qt3 = extract.v4i32 %qt, 3
    %rt2 = extract.v4i32 %rt, 2
    %qu0 = extract.v4i32 %qu, 0
    %qu3 = extract.v4i32 %qu, 3
    %ru2 = extract.v4i32 %ru, 2

    %ok0 = cmp_eq.i32 %qt0, 1073741824
    %ok1 = cmp_eq.i32 %qt1, 1431655760
    %ok2 = cmp_eq.i32 %qt2, 470709613
    %ok3 = cmp_eq.i32 %qt3, -1
    %ok4 = cmp_eq.i32 %rt2, 4
    %ok5 = cmp_eq.i32 %qu0, 1073741824
    %ok6 = cmp_eq.i32 %qu3, -1
    %ok7 = cmp_eq.i32 %ru2, 4

    // v2i32 unsigned div & rem (64-bit vector)
    %va0 = splat.v2i32 -2147483645
    %va1 = insert.v2i32 %va0, -2, 1
    %vb0 = splat.v2i32 5
    %vb1 = insert.v2i32 %vb0, 1, 1
    %vq  = div_u.v2i32 %va1, %vb1
    %vr  = rem_u.v2i32 %va1, %vb1
    %vq0 = extract.v2i32 %vq, 0
    %vr0 = extract.v2i32 %vr, 0
    %vq1 = extract.v2i32 %vq, 1
    // 0x80000003 = 2147483651; / 5 = 429496730, rem 1
    %ok8  = cmp_eq.i32 %vq0, 429496730
    %ok9  = cmp_eq.i32 %vr0, 1
    %ok10 = cmp_eq.i32 %vq1, -2

    %m0 = and.i8 %ok0, %ok1
    %m1 = and.i8 %ok2, %ok3
    %m2 = and.i8 %ok4, %ok5
    %m3 = and.i8 %ok6, %ok7
    %m4 = and.i8 %ok8, %ok9
    %m5 = and.i8 %m0, %m1
    %m6 = and.i8 %m2, %m3
    %m7 = and.i8 %m4, %ok10
    %m8 = and.i8 %m5, %m6
    %all = and.i8 %m8, %m7
    %res = zext.i32 %all
    ret %res
}

func @test_vec_fptoi_and_shuffles() -> i32 cc "c" nounwind {
.entry:
    // Trapping vector fptosi & fptoui (exercises pir_isel_emit_vec_inst with live *cur_mblk)
    %f0 = splat.v4f32 1.5
    %f1 = insert.v4f32 %f0, -42.75, 1
    %f2 = insert.v4f32 %f1, 1000.25, 2
    %f3 = insert.v4f32 %f2, 0.0, 3
    %si = fptosi.v4i32 %f3 [trap]
    %si1 = extract.v4i32 %si, 1
    %si2 = extract.v4i32 %si, 2
    %ok1 = cmp_eq.i32 %si1, -42
    %ok2 = cmp_eq.i32 %si2, 1000

    %u0 = splat.v4f32 0.0
    %u1 = insert.v4f32 %u0, 255.9, 1
    %u2 = insert.v4f32 %u1, 65535.1, 2
    %u3 = insert.v4f32 %u2, 42.0, 3
    %ui = fptoui.v4i32 %u3 [trap]
    %ui1 = extract.v4i32 %ui, 1
    %ui2 = extract.v4i32 %ui, 2
    %ok3 = cmp_eq.i32 %ui1, 255
    %ok4 = cmp_eq.i32 %ui2, 65535

    // Scalar subword saturating fptosi/fptoui (uses deduplicated branchless impl)
    %big_f  = const.f64 99999.0
    %neg_f  = const.f64 -99999.0
    %zero_f = const.f64 0.0
    %nan_f  = fdiv.f64 %zero_f, %zero_f
    %cs_hi  = fptosi.i8 %big_f
    %cs_lo  = fptosi.i8 %neg_f
    %cs_nan = fptosi.i8 %nan_f
    %cu_hi  = fptoui.i16 %big_f
    %cu_lo  = fptoui.i16 %neg_f
    %cu_nan = fptoui.i16 %nan_f
    %ok5 = cmp_eq.i8 %cs_hi, 127
    %ok6 = cmp_eq.i8 %cs_lo, -128
    %ok7 = cmp_eq.i8 %cs_nan, 0
    %ok8 = cmp_eq.i16 %cu_hi, -1
    %ok9 = cmp_eq.i16 %cu_lo, 0
    %ok10 = cmp_eq.i16 %cu_nan, 0

    // Shuffles covering LSX optimization paths:
    // (a) lo == 0 && hi == 0: splat lane 0 of v16i8
    %va0 = splat.v16i8 10
    %va1 = insert.v16i8 %va0, 77, 0
    %va2 = insert.v16i8 %va1, 88, 1
    %vb0 = splat.v16i8 33
    %sh_zero = shuffle.v16i8 %va2, %vb0 [0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0]
    %sz0  = extract.v16i8 %sh_zero, 0
    %sz15 = extract.v16i8 %sh_zero, 15
    %ok11 = cmp_eq.i8 %sz0, 77
    %ok12 = cmp_eq.i8 %sz15, 77

    // (b) lo == hi && lo != 0: duplicate low 64-bit half into high 64-bit half
    %w0 = splat.v4i32 1
    %w1 = insert.v4i32 %w0, 111, 0
    %w2 = insert.v4i32 %w1, 222, 1
    %w3 = insert.v4i32 %w2, 333, 2
    %w4 = insert.v4i32 %w3, 444, 3
    %w5 = splat.v4i32 999
    %sh_dup = shuffle.v4i32 %w4, %w5 [0, 1, 0, 1]
    %sd0 = extract.v4i32 %sh_dup, 0
    %sd1 = extract.v4i32 %sh_dup, 1
    %sd2 = extract.v4i32 %sh_dup, 2
    %sd3 = extract.v4i32 %sh_dup, 3
    %ok13 = cmp_eq.i32 %sd0, 111
    %ok14 = cmp_eq.i32 %sd1, 222
    %ok15 = cmp_eq.i32 %sd2, 111
    %ok16 = cmp_eq.i32 %sd3, 222

    // (c) hi == 0 && lo != 0: 64-bit vector shuffle (v2i32 swap)
    %p0 = splat.v2i32 10
    %p1 = insert.v2i32 %p0, 55, 0
    %p2 = insert.v2i32 %p1, 66, 1
    %p3 = splat.v2i32 77
    %sh_hi0 = shuffle.v2i32 %p2, %p3 [1, 2]
    %sh0 = extract.v2i32 %sh_hi0, 0
    %sh1 = extract.v2i32 %sh_hi0, 1
    %ok17 = cmp_eq.i32 %sh0, 66
    %ok18 = cmp_eq.i32 %sh1, 77

    // (d) lo == 0 && hi != 0: low 8 bytes all byte 0, high 8 bytes from vb
    %sh_lo0 = shuffle.v16i8 %va2, %vb0 [0, 0, 0, 0, 0, 0, 0, 0, 16, 17, 1, 16, 17, 1, 16, 17]
    %sl0 = extract.v16i8 %sh_lo0, 7
    %sl8 = extract.v16i8 %sh_lo0, 8
    %sl10 = extract.v16i8 %sh_lo0, 10
    %ok19 = cmp_eq.i8 %sl0, 77
    %ok20 = cmp_eq.i8 %sl8, 33
    %ok21 = cmp_eq.i8 %sl10, 88

    // (e) general lo != hi (both non-zero)
    %sh_gen = shuffle.v4i32 %w4, %w5 [3, 4, 2, 0]
    %sg0 = extract.v4i32 %sh_gen, 0
    %sg1 = extract.v4i32 %sh_gen, 1
    %sg2 = extract.v4i32 %sh_gen, 2
    %sg3 = extract.v4i32 %sh_gen, 3
    %ok22 = cmp_eq.i32 %sg0, 444
    %ok23 = cmp_eq.i32 %sg1, 999
    %ok24 = cmp_eq.i32 %sg2, 333
    %ok25 = cmp_eq.i32 %sg3, 111

    %a = and.i8 %ok1, %ok2
    %b = and.i8 %ok3, %ok4
    %c = and.i8 %ok5, %ok6
    %d = and.i8 %ok7, %ok8
    %e = and.i8 %ok9, %ok10
    %f = and.i8 %ok11, %ok12
    %g = and.i8 %ok13, %ok14
    %h = and.i8 %ok15, %ok16
    %i = and.i8 %ok17, %ok18
    %j = and.i8 %ok19, %ok20
    %k = and.i8 %ok21, %ok22
    %l = and.i8 %ok23, %ok24

    %ab = and.i8 %a, %b
    %cd = and.i8 %c, %d
    %ef = and.i8 %e, %f
    %gh = and.i8 %g, %h
    %ij = and.i8 %i, %j
    %kl = and.i8 %k, %l

    %t0 = and.i8 %ab, %cd
    %t1 = and.i8 %ef, %gh
    %t2 = and.i8 %ij, %kl
    %t3 = and.i8 %t0, %t1
    %t4 = and.i8 %t2, %ok25
    %all = and.i8 %t3, %t4
    %res = zext.i32 %all
    ret %res
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %r1 = call @test_ptr_add_i32_large()
    %ok1 = cmp_eq.i32 %r1, 606
    br %ok1, .c2, .fail1

.c2:
    %r2 = call @test_dead_shl_trap(10, 3)
    %ok2 = cmp_eq.i32 %r2, 17
    br %ok2, .c3, .fail2

.c3:
    // 0x80000005u = -2147483643; / 1 = 0x80000005u (bit 31 set => cmp_lt_s == 1), rem = 0
    // Expected: (q1^q2 == 0) + 1 + 0 = 1
    %r3 = call @test_u32_div_rem_sext32(-2147483643, 1)
    %ok3 = cmp_eq.i64 %r3, 1
    br %ok3, .c4, .fail3

.c4:
    // 0x80000005u / 3 = 715827884 (bit 31 clear => cmp_lt_s == 0), rem = 1 => r1+r2 = 2
    %r4 = call @test_u32_div_rem_sext32(-2147483643, 3)
    %ok4 = cmp_eq.i64 %r4, 2
    br %ok4, .c5, .fail4

.c5:
    %r5 = call @test_vec_u32_div_rem()
    %ok5 = cmp_eq.i32 %r5, 1
    br %ok5, .c6, .fail5

.c6:
    %r6 = call @test_vec_fptoi_and_shuffles()
    %ok6 = cmp_eq.i32 %r6, 1
    br %ok6, .pass, .fail6

.pass:
    ret 0
.fail1:
    ret 1
.fail2:
    ret 2
.fail3:
    ret 3
.fail4:
    ret 4
.fail5:
    ret 5
.fail6:
    ret 6
}
