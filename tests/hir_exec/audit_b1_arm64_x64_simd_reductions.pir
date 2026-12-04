// MODE: HIR
// EXPECT_RET: 0
// Regression for B1:
//   Exercises ARM64 NEON & x86-64 SSE2 native SIMD reductions and casts:
//   - sext/zext (v8i8->v8i16, v4i16->v4i32, v2i32->v2i64)
//   - trunc (v8i16->v8i8, v4i32->v4i16, v2i64->v2i32 with non-saturating wrap)
//   - mul.v4i32 and mul.v2i32 (wrapping 32-bit products across even/odd lanes)
//   - cyclic rotation & concat-extract shuffles (v16i8, v8i16, v4i32, v2i64, v8i8, v4i16, v2f64)
//   - lane-0 subword extract (v16i8, v8i16, v8i8, v4i16)
//   - fpext/fptrunc (v2f32 <-> v2f64)
//   - ptr_add.i32 negative offset (signed -4 and u32 bit-pattern 4294967292)
//   - fptoi saturating bounds (SSOT pir_isel_fptoi_bounds)
//   (Large >=4096B stack probe test lives in tests/audit_b1_x64_large_frame.pir
//    so 8KB-SRAM MCU suites running tests/hir_exec/* do not overflow stack.)
target "aarch64-apple-darwin"

func @test_ptr_add_i32_neg() -> i32 cc "c" nounwind {
.entry:
    %arr = alloca.ptr 32, align 8
    %e0 = ptr_add.i64 %arr, 0
    %e1 = ptr_add.i64 %arr, 4
    %e2 = ptr_add.i64 %arr, 8
    %e3 = ptr_add.i64 %arr, 12
    store.i32 11, %e0, align 4
    store.i32 22, %e1, align 4
    store.i32 33, %e2, align 4
    store.i32 44, %e3, align 4
    // Negative i32 offset fused into load: e3 + (-4) -> e2 (33)
    %pm1 = ptr_add.i32 %e3, -4
    %lm1 = load.i32 %pm1, align 4
    // Unsigned 32-bit bit-pattern for -8 (0xFFFFFFF8 = 4294967288): e3 + (-8) -> e1 (22)
    %pm2 = ptr_add.i32 %e3, 4294967288
    %lm2 = load.i32 %pm2, align 4
    // Unfused negative i32 offset in register
    %off_v = add.i32 -12, 0 [wrap]
    %pm3 = ptr_add.i32 %e3, %off_v
    %lm3 = load.i32 %pm3, align 4
    %s1 = add.i32 %lm1, %lm2 [wrap]
    %s2 = add.i32 %s1, %lm3 [wrap]
    // Expected: 33 + 22 + 11 = 66
    ret %s2
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // 1. v8i8 -> v8i16 sext & zext
    %b0 = splat.v8i8 1
    %b1 = insert.v8i8 %b0, -5, 0
    %b2 = insert.v8i8 %b1, -128, 3
    %b3 = insert.v8i8 %b2, 127, 7
    %sb = sext.v8i16 %b3
    %zb = zext.v8i16 %b3
    %sb0 = extract.v8i16 %sb, 0
    %sb3 = extract.v8i16 %sb, 3
    %sb7 = extract.v8i16 %sb, 7
    %zb0 = extract.v8i16 %zb, 0
    %zb3 = extract.v8i16 %zb, 3
    %ok1 = cmp_eq.i16 %sb0, -5
    %ok2 = cmp_eq.i16 %sb3, -128
    %ok3 = cmp_eq.i16 %sb7, 127
    %ok4 = cmp_eq.i16 %zb0, 251
    %ok5 = cmp_eq.i16 %zb3, 128

    // 2. v4i16 -> v4i32 sext & zext
    %h0 = splat.v4i16 10
    %h1 = insert.v4i16 %h0, -32768, 0
    %h2 = insert.v4i16 %h1, -1, 1
    %h3 = insert.v4i16 %h2, 32767, 3
    %sh = sext.v4i32 %h3
    %zh = zext.v4i32 %h3
    %sh0 = extract.v4i32 %sh, 0
    %sh1 = extract.v4i32 %sh, 1
    %sh3 = extract.v4i32 %sh, 3
    %zh0 = extract.v4i32 %zh, 0
    %zh1 = extract.v4i32 %zh, 1
    %ok6 = cmp_eq.i32 %sh0, -32768
    %ok7 = cmp_eq.i32 %sh1, -1
    %ok8 = cmp_eq.i32 %sh3, 32767
    %ok9 = cmp_eq.i32 %zh0, 32768
    %ok10 = cmp_eq.i32 %zh1, 65535

    // 3. v2i32 -> v2i64 sext & zext
    %w0 = splat.v2i32 42
    %w1 = insert.v2i32 %w0, -100000, 0
    %w2 = insert.v2i32 %w1, 2147483647, 1
    %sw = sext.v2i64 %w2
    %zw = zext.v2i64 %w2
    %sw0 = extract.v2i64 %sw, 0
    %sw1 = extract.v2i64 %sw, 1
    %zw0 = extract.v2i64 %zw, 0
    %ok11 = cmp_eq.i64 %sw0, -100000
    %ok12 = cmp_eq.i64 %sw1, 2147483647
    %ok13 = cmp_eq.i64 %zw0, 4294867296

    // 4. Narrowing trunc (v8i16->v8i8, v4i32->v4i16, v2i64->v2i32) with wrapping values
    %tw0 = splat.v8i16 500
    %tw1 = insert.v8i16 %tw0, 4779, 0
    %tw2 = insert.v8i16 %tw1, -300, 7
    %tb = trunc.v8i8 %tw2
    %tb0 = extract.v8i8 %tb, 0
    %tb7 = extract.v8i8 %tb, 7
    // 4779 & 0xFF = 0xAB = -85 (i8), -300 & 0xFF = 0xD4 = -44 (i8)
    %ok14 = cmp_eq.i8 %tb0, -85
    %ok15 = cmp_eq.i8 %tb7, -44

    %td0 = splat.v4i32 100000
    %td1 = insert.v4i32 %td0, 305441741, 0
    %td2 = insert.v4i32 %td1, -70000, 3
    %th = trunc.v4i16 %td2
    %th0 = extract.v4i16 %th, 0
    %th3 = extract.v4i16 %th, 3
    // 305441741 = 0x1234ABCD -> low 16b = 0xABCD = -21555; -70000 = 0xFFFEEE90 -> 0xEE90 = -4464
    %ok16 = cmp_eq.i16 %th0, -21555
    %ok17 = cmp_eq.i16 %th3, -4464

    %tq0 = splat.v2i64 4294967303
    %tq1 = insert.v2i64 %tq0, -4294967291, 1
    %tw_tr = trunc.v2i32 %tq1
    %tw_tr0 = extract.v2i32 %tw_tr, 0
    %tw_tr1 = extract.v2i32 %tw_tr, 1
    // 4294967303 = (1<<32)+7 -> 7; -4294967291 = -(1<<32)+5 -> 5
    %ok18 = cmp_eq.i32 %tw_tr0, 7
    %ok19 = cmp_eq.i32 %tw_tr1, 5

    // 5. mul.v4i32 and mul.v2i32 (wrapping across even/odd lanes)
    %ma0 = splat.v4i32 3
    %ma1 = insert.v4i32 %ma0, -7, 0
    %ma2 = insert.v4i32 %ma1, 100000, 1
    %ma3 = insert.v4i32 %ma2, 13, 2
    %ma4 = insert.v4i32 %ma3, -25, 3
    %mb0 = splat.v4i32 2
    %mb1 = insert.v4i32 %mb0, 11, 0
    %mb2 = insert.v4i32 %mb1, 100000, 1
    %mb3 = insert.v4i32 %mb2, -5, 2
    %mb4 = insert.v4i32 %mb3, -4, 3
    %mp = mul.v4i32 %ma4, %mb4 [wrap]
    %mp0 = extract.v4i32 %mp, 0
    %mp1 = extract.v4i32 %mp, 1
    %mp2 = extract.v4i32 %mp, 2
    %mp3 = extract.v4i32 %mp, 3
    // 100000 * 100000 mod 2^32 = 10000000000 & 0xFFFFFFFF = 1410065408
    %ok20 = cmp_eq.i32 %mp0, -77
    %ok21 = cmp_eq.i32 %mp1, 1410065408
    %ok22 = cmp_eq.i32 %mp2, -65
    %ok23 = cmp_eq.i32 %mp3, 100

    %m2a0 = splat.v2i32 -9
    %m2a = insert.v2i32 %m2a0, 17, 1
    %m2b0 = splat.v2i32 8
    %m2b = insert.v2i32 %m2b0, -6, 1
    %m2p = mul.v2i32 %m2a, %m2b [wrap]
    %m2p0 = extract.v2i32 %m2p, 0
    %m2p1 = extract.v2i32 %m2p, 1
    %ok24 = cmp_eq.i32 %m2p0, -72
    %ok25 = cmp_eq.i32 %m2p1, -102

    // 6. Horizontal tree reduction shuffles (v16i8, v8i16, v4i32, v2i64, v8i8, v4i16, v2f64)
    // v16i8: lanes [1, 2, 3, ..., 16] -> sum = 136 (i8: -120)
    %r16_0 = splat.v16i8 1
    %r16_1 = insert.v16i8 %r16_0, 2, 1
    %r16_2 = insert.v16i8 %r16_1, 3, 2
    %r16_3 = insert.v16i8 %r16_2, 4, 3
    %r16_4 = insert.v16i8 %r16_3, 5, 4
    %r16_5 = insert.v16i8 %r16_4, 6, 5
    %r16_6 = insert.v16i8 %r16_5, 7, 6
    %r16_7 = insert.v16i8 %r16_6, 8, 7
    %r16_8 = insert.v16i8 %r16_7, 9, 8
    %r16_9 = insert.v16i8 %r16_8, 10, 9
    %r16_10 = insert.v16i8 %r16_9, 11, 10
    %r16_11 = insert.v16i8 %r16_10, 12, 11
    %r16_12 = insert.v16i8 %r16_11, 13, 12
    %r16_13 = insert.v16i8 %r16_12, 14, 13
    %r16_14 = insert.v16i8 %r16_13, 15, 14
    %r16 = insert.v16i8 %r16_14, 16, 15
    %s16_8 = shuffle.v16i8 %r16, %r16 [ 8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7 ]
    %a16_8 = add.v16i8 %r16, %s16_8 [wrap]
    %s16_4 = shuffle.v16i8 %a16_8, %a16_8 [ 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3 ]
    %a16_4 = add.v16i8 %a16_8, %s16_4 [wrap]
    %s16_2 = shuffle.v16i8 %a16_4, %a16_4 [ 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0, 1 ]
    %a16_2 = add.v16i8 %a16_4, %s16_2 [wrap]
    %s16_1 = shuffle.v16i8 %a16_2, %a16_2 [ 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 0 ]
    %a16_1 = add.v16i8 %a16_2, %s16_1 [wrap]
    %sum16 = extract.v16i8 %a16_1, 0
    %ok26 = cmp_eq.i8 %sum16, -120

    // v8i16 reduction: [10, 20, 30, 40, 50, 60, 70, 80] -> sum = 360
    %r8_0 = splat.v8i16 10
    %r8_1 = insert.v8i16 %r8_0, 20, 1
    %r8_2 = insert.v8i16 %r8_1, 30, 2
    %r8_3 = insert.v8i16 %r8_2, 40, 3
    %r8_4 = insert.v8i16 %r8_3, 50, 4
    %r8_5 = insert.v8i16 %r8_4, 60, 5
    %r8_6 = insert.v8i16 %r8_5, 70, 6
    %r8 = insert.v8i16 %r8_6, 80, 7
    %s8_4 = shuffle.v8i16 %r8, %r8 [ 4, 5, 6, 7, 0, 1, 2, 3 ]
    %a8_4 = add.v8i16 %r8, %s8_4 [wrap]
    %s8_2 = shuffle.v8i16 %a8_4, %a8_4 [ 2, 3, 4, 5, 6, 7, 0, 1 ]
    %a8_2 = add.v8i16 %a8_4, %s8_2 [wrap]
    %s8_1 = shuffle.v8i16 %a8_2, %a8_2 [ 1, 2, 3, 4, 5, 6, 7, 0 ]
    %a8_1 = add.v8i16 %a8_2, %s8_1 [wrap]
    %sum8 = extract.v8i16 %a8_1, 0
    %ok27 = cmp_eq.i16 %sum8, 360

    // v4i32 reduction: [100, 200, 300, 400] -> sum = 1000
    %r4_0 = splat.v4i32 100
    %r4_1 = insert.v4i32 %r4_0, 200, 1
    %r4_2 = insert.v4i32 %r4_1, 300, 2
    %r4 = insert.v4i32 %r4_2, 400, 3
    %s4_2 = shuffle.v4i32 %r4, %r4 [ 2, 3, 0, 1 ]
    %a4_2 = add.v4i32 %r4, %s4_2 [wrap]
    %s4_1 = shuffle.v4i32 %a4_2, %a4_2 [ 1, 2, 3, 0 ]
    %a4_1 = add.v4i32 %a4_2, %s4_1 [wrap]
    %sum4 = extract.v4i32 %a4_1, 0
    %ok28 = cmp_eq.i32 %sum4, 1000

    // v2i64 reduction: [10000000000, 25000000000] -> 35000000000
    %r2_0 = splat.v2i64 10000000000
    %r2 = insert.v2i64 %r2_0, 25000000000, 1
    %s2_1 = shuffle.v2i64 %r2, %r2 [ 1, 0 ]
    %a2_1 = add.v2i64 %r2, %s2_1 [wrap]
    %sum2 = extract.v2i64 %a2_1, 0
    %ok29 = cmp_eq.i64 %sum2, 35000000000

    // 64-bit vector v4i16 reduction: [3, 5, 7, 9] -> 24
    %q4_0 = splat.v4i16 3
    %q4_1 = insert.v4i16 %q4_0, 5, 1
    %q4_2 = insert.v4i16 %q4_1, 7, 2
    %q4 = insert.v4i16 %q4_2, 9, 3
    %sq4_2 = shuffle.v4i16 %q4, %q4 [ 2, 3, 0, 1 ]
    %aq4_2 = add.v4i16 %q4, %sq4_2 [wrap]
    %sq4_1 = shuffle.v4i16 %aq4_2, %aq4_2 [ 1, 2, 3, 0 ]
    %aq4_1 = add.v4i16 %aq4_2, %sq4_1 [wrap]
    %sumq4 = extract.v4i16 %aq4_1, 0
    %ok30 = cmp_eq.i16 %sumq4, 24

    // 2-vector concat-extract on v8i8: va=[1..8], vb=[9..16], shift by 3 -> [4,5,6,7,8,9,10,11]
    %ca0 = splat.v8i8 1
    %ca1 = insert.v8i8 %ca0, 4, 3
    %ca = insert.v8i8 %ca1, 8, 7
    %cb0 = splat.v8i8 9
    %cb = insert.v8i8 %cb0, 11, 2
    %cc = shuffle.v8i8 %ca, %cb [ 3, 4, 5, 6, 7, 8, 9, 10 ]
    %cc0 = extract.v8i8 %cc, 0
    %cc7 = extract.v8i8 %cc, 7
    %ok31 = cmp_eq.i8 %cc0, 4
    %ok32 = cmp_eq.i8 %cc7, 11

    // 7. fpext/fptrunc (v2f32 <-> v2f64) + v2f64 rotation reduction
    %f32v0 = splat.v2f32 -2.5
    %f32v = insert.v2f32 %f32v0, 13.75, 1
    %f64v = fpext.v2f64 %f32v
    %f64_sh = shuffle.v2f64 %f64v, %f64v [ 1, 0 ]
    %f64_sum = fadd.v2f64 %f64v, %f64_sh
    %f64_s0 = extract.v2f64 %f64_sum, 0
    %ok33 = fcmp_oeq.f64 %f64_s0, 11.25

    %d2_0 = splat.v2f64 3.25
    %d2 = insert.v2f64 %d2_0, -9.5, 1
    %f2 = fptrunc.v2f32 %d2
    %f2_0 = extract.v2f32 %f2, 0
    %f2_1 = extract.v2f32 %f2, 1
    %ok34 = fcmp_oeq.f32 %f2_0, 3.25
    %ok35 = fcmp_oeq.f32 %f2_1, -9.5

    // 8. ptr_add.i32 negative offset
    %pa_res = call @test_ptr_add_i32_neg()
    %ok36 = cmp_eq.i32 %pa_res, 66
    %ok37 = const.i8 1

    // 9. Saturating fptoi (SSOT pir_isel_fptoi_bounds)
    %fc_a = const.f64 500.0
    %fc_b = const.f64 -500.0
    %fc_c = const.f64 -0.5
    %fc_d = const.f64 99999.0
    %fc_e = const.f32 -2147483648.0
    %fi_a = fptosi.i8 %fc_a
    %fi_b = fptosi.i8 %fc_b
    %fi_c = fptoui.i8 %fc_c
    %fi_d = fptoui.i16 %fc_d
    %fi_e = fptosi.i32 %fc_e
    %ok38 = cmp_eq.i8 %fi_a, 127
    %ok39 = cmp_eq.i8 %fi_b, -128
    %ok40 = cmp_eq.i8 %fi_c, 0
    %ok41 = cmp_eq.i16 %fi_d, -1
    %ok42 = cmp_eq.i32 %fi_e, -2147483648

    // Combine all 42 checks
    %c01 = and.i8 %ok1, %ok2
    %c02 = and.i8 %c01, %ok3
    %c03 = and.i8 %c02, %ok4
    %c04 = and.i8 %c03, %ok5
    %c05 = and.i8 %c04, %ok6
    %c06 = and.i8 %c05, %ok7
    %c07 = and.i8 %c06, %ok8
    %c08 = and.i8 %c07, %ok9
    %c09 = and.i8 %c08, %ok10
    %c10 = and.i8 %c09, %ok11
    %c11 = and.i8 %c10, %ok12
    %c12 = and.i8 %c11, %ok13
    %c13 = and.i8 %c12, %ok14
    %c14 = and.i8 %c13, %ok15
    %c15 = and.i8 %c14, %ok16
    %c16 = and.i8 %c15, %ok17
    %c17 = and.i8 %c16, %ok18
    %c18 = and.i8 %c17, %ok19
    %c19 = and.i8 %c18, %ok20
    %c20 = and.i8 %c19, %ok21
    %c21 = and.i8 %c20, %ok22
    %c22 = and.i8 %c21, %ok23
    %c23 = and.i8 %c22, %ok24
    %c24 = and.i8 %c23, %ok25
    %c25 = and.i8 %c24, %ok26
    %c26 = and.i8 %c25, %ok27
    %c27 = and.i8 %c26, %ok28
    %c28 = and.i8 %c27, %ok29
    %c29 = and.i8 %c28, %ok30
    %c30 = and.i8 %c29, %ok31
    %c31 = and.i8 %c30, %ok32
    %c32 = and.i8 %c31, %ok33
    %c33 = and.i8 %c32, %ok34
    %c34 = and.i8 %c33, %ok35
    %c35 = and.i8 %c34, %ok36
    %c36 = and.i8 %c35, %ok37
    %c37 = and.i8 %c36, %ok38
    %c38 = and.i8 %c37, %ok39
    %c39 = and.i8 %c38, %ok40
    %c40 = and.i8 %c39, %ok41
    %all = and.i8 %c40, %ok42
    %z = zext.i32 %all
    %ret = sub.i32 1, %z [wrap]
    ret %ret
}
