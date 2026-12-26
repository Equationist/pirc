; Test AVX-512 (512-bit vectors), FMA3 (scalar + vector + spill pressure),
; enhanced AVX2 (v256 shifts/compares/shuffles), and BMI2 (shlx/shrx/sarx/rorx/mulx/bzhi).
.target "x86_64-unknown-linux-gnu"

.proc @test_bmi2 (%x: i64, %s: i64, %y32: i32, %s32: i32) : i64, noinline
entry:
    %l64 = shl.i64 %x, %s
    %r64 = shr.i64 %l64, %s
    %neg = sub.i64 0, %x
    %a64 = sar.i64 %neg, %s
    %l32 = shl.i32 %y32, %s32
    %r32 = shr.i32 %l32, %s32
    %n32 = sub.i32 0, %y32
    %a32 = sar.i32 %n32, %s32
    %a32_64 = sext.i64 %a32
    %r32_64 = zext.i64 %r32
    %rot1 = rotr.i64 %x, 7
    %rot2 = rotl.i64 %rot1, 7
    %rot3 = rotr.i32 %y32, 11
    %rot4 = rotl.i32 %rot3, 11
    %rot4_64 = zext.i64 %rot4
    %lo64, %hi64 = mul_wide_u.i64 %x, 4294967299
    %lo32, %hi32 = mul_wide_u.i32 %y32, 65541
    %lo32_64 = zext.i64 %lo32
    %hi32_64 = zext.i64 %hi32
    %m32 = add.i64 %lo32_64, %hi32_64
    %sh1 = shl.i64 1, %s
    %m1 = sub.i64 %sh1, 1
    %b1 = and.i64 %x, %m1
    %s64 = add.i64 %s, 59
    %sh2 = shl.i64 1, %s64
    %m2 = sub.i64 %sh2, 1
    %b2 = and.i64 %x, %m2
    %sh3 = shl.i32 1, %s32
    %m3 = sub.i32 %sh3, 1
    %b3 = and.i32 %y32, %m3
    %b3_64 = zext.i64 %b3
    %acc0 = add.i64 %r64, %a64
    %acc1 = add.i64 %acc0, %a32_64
    %acc2 = add.i64 %acc1, %r32_64
    %acc3 = add.i64 %acc2, %rot2
    %acc4 = add.i64 %acc3, %rot4_64
    %acc5 = add.i64 %acc4, %lo64
    %acc6 = add.i64 %acc5, %hi64
    %acc7 = add.i64 %acc6, %m32
    %acc8 = add.i64 %acc7, %b1
    %acc9 = add.i64 %acc8, %b2
    %res = add.i64 %acc9, %b3_64
    ret %res
.endproc

.proc @test_fma_scalar_and_spill (%a: f64, %b: f64, %c: f64) : i64, noinline
entry:
    %p1 = fadd.f64 1.0, 1.4901161193847656e-08
    %p2 = fsub.f64 1.0, 1.4901161193847656e-08
    %r_exact = fma.f64 %p1, %p2, -1.0
    %is_nz = fcmp_one.f64 %r_exact, 0.0
    %is_nz64 = zext.i64 %is_nz
    %v0 = fadd.f64 %a, 1.0
    %v1 = fadd.f64 %a, 2.0
    %v2 = fadd.f64 %a, 3.0
    %v3 = fadd.f64 %a, 4.0
    %v4 = fadd.f64 %a, 5.0
    %v5 = fadd.f64 %a, 6.0
    %v6 = fadd.f64 %a, 7.0
    %v7 = fadd.f64 %a, 8.0
    %v8 = fadd.f64 %b, 1.0
    %v9 = fadd.f64 %b, 2.0
    %v10 = fadd.f64 %b, 3.0
    %v11 = fadd.f64 %b, 4.0
    %v12 = fadd.f64 %c, 1.0
    %v13 = fadd.f64 %c, 2.0
    %v14 = fadd.f64 %c, 3.0
    %v15 = fadd.f64 %c, 4.0
    %v16 = fadd.f64 %b, 5.0
    %v17 = fadd.f64 %c, 5.0
    %f0 = fma.f64 %v0, %v8, %v12
    %f1 = fma.f64 %v1, %v9, %v13
    %f2 = fma.f64 %v2, %v10, %v14
    %f3 = fma.f64 %v3, %v11, %v15
    %f4 = fma.f64 %v4, %v16, %v17
    %f5 = fma.f64 %v5, %v6, %v7
    %s0 = fadd.f64 %f0, %f1
    %s1 = fadd.f64 %f2, %f3
    %s2 = fadd.f64 %f4, %f5
    %s3 = fadd.f64 %s0, %s1
    %sum = fadd.f64 %s3, %s2
    %si = fptosi.i64 %sum [unsafe]
    %out = add.i64 %si, %is_nz64
    ret %out
.endproc

.proc @test_v256_avx2_fma (%k: i32, %sh: i32) : i64, noinline
entry:
    %va = splat.v8i32 %k
    %va1 = insert.v8i32 %va, 100, 3
    %va2 = insert.v8i32 %va1, -50, 7
    %vsh = splat.v8i32 %sh
    %vsh1 = insert.v8i32 %vsh, 35, 3
    %vl = shl.v8i32 %va2, %vsh1
    %vr = shr.v8i32 %vl, %vsh
    %vs = sar.v8i32 %va2, %vsh
    %vm = mul.v8i32 %vr, %vs
    %vcmp = cmp_lt_s.v8i32 %va2, %vl
    %vsel = select.v8i32 %vcmp, %vm, %va2
    %vsw = shuffle.v8i32 %vsel, %vsel [4, 5, 6, 7, 0, 1, 2, 3]
    %vshuf = shuffle.v8i32 %vsw, %vsw [2, 3, 0, 1, 6, 7, 4, 5]
    %e0 = extract.v8i32 %vshuf, 0
    %e7 = extract.v8i32 %vshuf, 7
    %q0 = splat.v4i64 256
    %q1 = insert.v4i64 %q0, 512, 2
    %qsh = splat.v4i64 3
    %ql = shl.v4i64 %q1, %qsh
    %qr = shr.v4i64 %ql, %qsh
    %qcmp = cmp_gt_s.v4i64 %ql, %q0
    %qsel = select.v4i64 %qcmp, %qr, %q0
    %qrot = shuffle.v4i64 %qsel, %qsel [1, 2, 3, 0]
    %qe = extract.v4i64 %qrot, 1
    %fa = splat.v8f32 2.5
    %fb = splat.v8f32 4.0
    %fc = splat.v8f32 1.5
    %ff = fma.v8f32 %fa, %fb, %fc
    %fi = fptosi.v8i32 %ff [unsafe]
    %fe = extract.v8i32 %fi, 5
    %e0_64 = sext.i64 %e0
    %e7_64 = sext.i64 %e7
    %fe_64 = sext.i64 %fe
    %t0 = add.i64 %e0_64, %e7_64
    %t1 = add.i64 %t0, %qe
    %res = add.i64 %t1, %fe_64
    ret %res
.endproc

.proc @test_v512_avx512 (%k: i32) : i64, noinline
entry:
    %a = splat.v16i32 %k
    %a1 = insert.v16i32 %a, 42, 0
    %a2 = insert.v16i32 %a1, -17, 9
    %a3 = insert.v16i32 %a2, 99, 15
    %b = splat.v16i32 3
    %p = mul.v16i32 %a3, %b
    %sh2 = splat.v16i32 2
    %sh1 = splat.v16i32 1
    %s = shl.v16i32 %p, %sh2
    %sarv = sar.v16i32 %a3, %sh1
    %sum = add.v16i32 %s, %sarv
    %cmps = cmp_lt_s.v16i32 %a3, %b
    %cmpu = cmp_gt_u.v16i32 %sum, %p
    %cmpm = xor.v16i32 %cmps, %cmpu
    %sel = select.v16i32 %cmpm, %sum, %p
    %sw1 = shuffle.v16i32 %sel, %sel [8, 9, 10, 11, 12, 13, 14, 15, 0, 1, 2, 3, 4, 5, 6, 7]
    %sw2 = shuffle.v16i32 %sw1, %sw1 [1, 0, 3, 2, 5, 4, 7, 6, 9, 8, 11, 10, 13, 12, 15, 14]
    %x0 = extract.v16i32 %sw2, 0
    %x1 = extract.v16i32 %sw2, 8
    %q0 = splat.v8i64 -16
    %q1 = insert.v8i64 %q0, 25, 5
    %q2 = splat.v8i64 5
    %qsh2 = splat.v8i64 2
    %qm = mul.v8i64 %q1, %q2
    %qs = sar.v8i64 %qm, %qsh2
    %qc = cmp_gt_s.v8i64 %qs, %q0
    %qsel = select.v8i64 %qc, %qs, %q2
    %qe = extract.v8i64 %qsel, 5
    %f0 = sitofp.v16f32 %a3
    %f1 = splat.v16f32 2.0
    %f2 = splat.v16f32 0.5
    %f50 = splat.v16f32 50.0
    %fm = fma.v16f32 %f0, %f1, %f2
    %fc = fcmp_olt.v16f32 %fm, %f50
    %fsel = select.v16f32 %fc, %fm, %f1
    %fi = fptosi.v16i32 %fsel [unsafe]
    %fe = extract.v16i32 %fi, 0
    %d0 = splat.v8f64 3.0
    %d1 = insert.v8f64 %d0, 7.0, 6
    %d2 = splat.v8f64 4.0
    %d3 = splat.v8f64 2.0
    %dm = fma.v8f64 %d1, %d2, %d3
    %de = extract.v8f64 %dm, 6
    %di = fptosi.i64 %de [unsafe]
    %b0 = splat.v64i8 5
    %b1 = splat.v64i8 7
    %bs = add.v64i8 %b0, %b1
    %be = extract.v64i8 %bs, 63
    %w0 = splat.v32i16 11
    %w1 = splat.v32i16 13
    %wm = mul.v32i16 %w0, %w1
    %we = extract.v32i16 %wm, 31
    %x0_64 = sext.i64 %x0
    %x1_64 = sext.i64 %x1
    %fe_64 = sext.i64 %fe
    %be_64 = zext.i64 %be
    %we_64 = zext.i64 %we
    %r0 = add.i64 %x0_64, %x1_64
    %r1 = add.i64 %r0, %qe
    %r2 = add.i64 %r1, %fe_64
    %r3 = add.i64 %r2, %di
    %r4 = add.i64 %r3, %be_64
    %res = add.i64 %r4, %we_64
    ret %res
.endproc

.proc @test_vpmullq_vl (%a0: i64, %a1: i64, %b0: i64, %b1: i64) : i32, noinline
entry:
    %va2_0 = splat.v2i64 %a0
    %va2 = insert.v2i64 %va2_0, %a1, 1
    %vb2_0 = splat.v2i64 %b0
    %vb2 = insert.v2i64 %vb2_0, %b1, 1
    %vp2 = mul.v2i64 %va2, %vb2
    %vc2_0 = splat.v2i64 3
    %vc2 = insert.v2i64 %vc2_0, -7, 1
    %vq2 = mul.v2i64 %vp2, %vc2
    %p2_0 = extract.v2i64 %vp2, 0
    %p2_1 = extract.v2i64 %vp2, 1
    %q2_0 = extract.v2i64 %vq2, 0
    %q2_1 = extract.v2i64 %vq2, 1

    %va4_0 = splat.v4i64 %a0
    %va4_1 = insert.v4i64 %va4_0, %a1, 1
    %va4_2 = insert.v4i64 %va4_1, -81985529216486895, 2
    %va4 = insert.v4i64 %va4_2, 9223372036854775807, 3
    %vb4_0 = splat.v4i64 %b0
    %vb4_1 = insert.v4i64 %vb4_0, %b1, 1
    %vb4_2 = insert.v4i64 %vb4_1, -1147797409030816545, 2
    %vb4 = insert.v4i64 %vb4_2, -9223372036854775807, 3
    %vp4 = mul.v4i64 %va4, %vb4
    %vc4_0 = splat.v4i64 3
    %vc4_1 = insert.v4i64 %vc4_0, -7, 1
    %vc4_2 = insert.v4i64 %vc4_1, 13, 2
    %vc4 = insert.v4i64 %vc4_2, -17, 3
    %vq4 = mul.v4i64 %vp4, %vc4
    %p4_0 = extract.v4i64 %vp4, 0
    %p4_1 = extract.v4i64 %vp4, 1
    %p4_2 = extract.v4i64 %vp4, 2
    %p4_3 = extract.v4i64 %vp4, 3
    %q4_0 = extract.v4i64 %vq4, 0
    %q4_1 = extract.v4i64 %vq4, 1
    %q4_2 = extract.v4i64 %vq4, 2
    %q4_3 = extract.v4i64 %vq4, 3

    %d0 = xor.i64 %p2_0, 47244640271
    %d1 = xor.i64 %p2_1, 3124070161440624631
    %d2 = xor.i64 %q2_0, 141733920813
    %d3 = xor.i64 %q2_1, -3421747056374820801
    %d4 = xor.i64 %p4_0, 47244640271
    %d5 = xor.i64 %p4_1, 3124070161440624631
    %d6 = xor.i64 %p4_2, 2459930256624457935
    %d7 = xor.i64 %p4_3, -1
    %d8 = xor.i64 %q4_0, 141733920813
    %d9 = xor.i64 %q4_1, -3421747056374820801
    %d10 = xor.i64 %q4_2, -4914394811301150077
    %d11 = xor.i64 %q4_3, 17
    %o0 = or.i64 %d0, %d1
    %o1 = or.i64 %d2, %d3
    %o2 = or.i64 %d4, %d5
    %o3 = or.i64 %d6, %d7
    %o4 = or.i64 %d8, %d9
    %o5 = or.i64 %d10, %d11
    %m0 = or.i64 %o0, %o1
    %m1 = or.i64 %o2, %o3
    %m2 = or.i64 %o4, %o5
    %m3 = or.i64 %m0, %m1
    %diff = or.i64 %m3, %m2
    %bad = cmp_ne.i64 %diff, 0
    %res = zext.i32 %bad
    ret %res
.endproc

.proc export @main () : i32, cc "c"
entry:
    %r1 = call @test_bmi2(81985529216486895, 5, 19088743, 7)
    %r2 = call @test_fma_scalar_and_spill(1.5, 2.5, 3.5)
    %r3 = call @test_v256_avx2_fma(13, 3)
    %r4 = call @test_v512_avx512(9)
    %r5 = call @test_vpmullq_vl(4294967299, -4294967299, 8589934597, 1000000000003)
    %ok5 = cmp_eq.i32 %r5, 0
    br %ok5, check_sum, fail_vl
check_sum:
    %s0 = add.i64 %r1, %r2
    %s1 = add.i64 %s0, %r3
    %s2 = add.i64 %s1, %r4
    %lo = trunc.i32 %s2
    %sh32 = shr.i64 %s2, 32
    %hi = trunc.i32 %sh32
    %mix = xor.i32 %lo, %hi
    %out = and.i32 %mix, 127
    %ok = cmp_eq.i32 %out, 66
    br %ok, pass, fail
pass:
    ret 0
fail:
    ret %out
fail_vl:
    ret 99
.endproc
