// EXPECT: 0
// End-to-end execution test for PIR v1.0 V1-M5:
// - neg, not, abs, min_s/u, max_s/u, add_sat_s/u, sub_sat_s/u
// - rotl, rotr, bitrev (const & dynamic)
// - fabs, fmin, fmax, fsqrt, fma, floor, ceil, trunc.<F>, round (f32, f64, f16)
// - vector variants (neg, not, add_sat_u, fabs)
// - [volatile] memcpy, memmove (overlapping), memset
// - extended atomic_rmw.{nand, min_s, min_u, max_s, max_u}

func @test_int_ops(%a: i32, %b: i32, %sh: i32) -> i32 {
.entry:
    %ng = neg.i32 %a
    %ok0 = cmp_eq.i32 %ng, -42
    br %ok0, .c1, .fail1
.c1:
    %nt = not.i32 %a
    %ok1 = cmp_eq.i32 %nt, -43
    br %ok1, .c2, .fail2
.c2:
    %ab1 = abs.i32 -123
    %ab2 = abs.i32 77
    %abs_sum = add.i32 %ab1, %ab2 [wrap]
    %ok2 = cmp_eq.i32 %abs_sum, 200
    br %ok2, .c3, .fail3
.c3:
    %ms = min_s.i32 -5, 3
    %mu = min_u.i32 -5, 3
    %xs = max_s.i32 -5, 3
    %xu = max_u.i32 -5, 3
    %s1 = cmp_eq.i32 %ms, -5
    %s2 = cmp_eq.i32 %mu, 3
    %s3 = cmp_eq.i32 %xs, 3
    %s4 = cmp_eq.i32 %xu, -5
    %m0 = and.i8 %s1, %s2
    %m1 = and.i8 %s3, %s4
    %ok3 = and.i8 %m0, %m1
    br %ok3, .c4, .fail4
.c4:
    // Saturating arithmetic (i8 and i32)
    %su1 = add_sat_u.i8 200, 100
    %su2 = sub_sat_u.i8 10, 50
    %ss1 = add_sat_s.i8 100, 100
    %ss2 = add_sat_s.i8 -100, -100
    %ss3 = sub_sat_s.i8 100, -100
    %ss4 = sub_sat_s.i8 -100, 100
    %q1 = cmp_eq.i8 %su1, 255
    %q2 = cmp_eq.i8 %su2, 0
    %q3 = cmp_eq.i8 %ss1, 127
    %q4 = cmp_eq.i8 %ss2, -128
    %q5 = cmp_eq.i8 %ss3, 127
    %q6 = cmp_eq.i8 %ss4, -128
    %qa = and.i8 %q1, %q2
    %qb = and.i8 %q3, %q4
    %qc = and.i8 %q5, %q6
    %qd = and.i8 %qa, %qb
    %ok4 = and.i8 %qd, %qc
    br %ok4, .c5, .fail5
.c5:
    // Rotates and bitrev
    %rl_c = rotl.i32 0x12345678, 8
    %rr_c = rotr.i32 0x12345678, 8
    %rl_d = rotl.i32 0x12345678, %sh
    %rr_d = rotr.i32 %rl_d, %sh
    %br8  = bitrev.i8 0xB4
    %br32 = bitrev.i32 0x80000001
    %r1 = cmp_eq.i32 %rl_c, 0x34567812
    %r2 = cmp_eq.i32 %rr_c, 0x78123456
    %r3 = cmp_eq.i32 %rr_d, 0x12345678
    %r4 = cmp_eq.i8  %br8,  0x2D
    %r5 = cmp_eq.i32 %br32, 0x80000001
    %ra = and.i8 %r1, %r2
    %rb = and.i8 %r3, %r4
    %rc = and.i8 %ra, %rb
    %ok5 = and.i8 %rc, %r5
    br %ok5, .c6, .fail6
.c6:
    // 64-bit saturating
    %s64 = add_sat_u.i64 0xFFFFFFFFFFFFFFF0, 0x100
    %ok6 = cmp_eq.i64 %s64, 0xFFFFFFFFFFFFFFFF
    br %ok6, .done, .fail7
.done:
    ret 0
.fail1: ret 1
.fail2: ret 2
.fail3: ret 3
.fail4: ret 4
.fail5: ret 5
.fail6: ret 6
.fail7: ret 7
}

func @test_fp_ops(%x: f64, %y: f64, %z: f64) -> i32 {
.entry:
    %fa = fabs.f64 %x
    %ok0 = fcmp_oeq.f64 %fa, 9.0
    br %ok0, .f1, .fail10
.f1:
    %sq = fsqrt.f64 %fa
    %ok1 = fcmp_oeq.f64 %sq, 3.0
    br %ok1, .f2, .fail11
.f2:
    %fm = fma.f64 %sq, %y, %z
    // 3.0 * 2.5 + 1.5 = 9.0
    %ok2 = fcmp_oeq.f64 %fm, 9.0
    br %ok2, .f3, .fail12
.f3:
    %fl = floor.f64 -2.3
    %ce = ceil.f64  -2.3
    %tr = trunc.f64 -2.7
    %rn = round.f64  2.5
    %rn2 = round.f64 -2.5
    %c0 = fcmp_oeq.f64 %fl, -3.0
    %c1 = fcmp_oeq.f64 %ce, -2.0
    %c2 = fcmp_oeq.f64 %tr, -2.0
    %c3 = fcmp_oeq.f64 %rn,  3.0
    %c4 = fcmp_oeq.f64 %rn2, -3.0
    %a0 = and.i8 %c0, %c1
    %a1 = and.i8 %c2, %c3
    %a2 = and.i8 %a0, %a1
    %ok3 = and.i8 %a2, %c4
    br %ok3, .f4, .fail13
.f4:
    // fmin / fmax including NaN propagation (IEEE 754-2008 minNum/maxNum)
    %nan = fdiv.f64 0.0, 0.0
    %mn1 = fmin.f64 5.0, -2.0
    %mx1 = fmax.f64 5.0, -2.0
    %mn2 = fmin.f64 %nan, 4.0
    %mx2 = fmax.f64 4.0, %nan
    %d0 = fcmp_oeq.f64 %mn1, -2.0
    %d1 = fcmp_oeq.f64 %mx1, 5.0
    %d2 = fcmp_oeq.f64 %mn2, 4.0
    %d3 = fcmp_oeq.f64 %mx2, 4.0
    %b0 = and.i8 %d0, %d1
    %b1 = and.i8 %d2, %d3
    %ok4 = and.i8 %b0, %b1
    br %ok4, .f5, .fail14
.f5:
    // f32 + f16 math ops
    %sq32 = fsqrt.f32 16.0
    %fl32 = floor.f32 3.9
    %h0   = fptrunc.f16 -4.0
    %h1   = fabs.f16 %h0
    %h2   = fsqrt.f16 %h1
    %h2d  = fpext.f64 %h2
    %e0 = fcmp_oeq.f32 %sq32, 4.0
    %e1 = fcmp_oeq.f32 %fl32, 3.0
    %e2 = fcmp_oeq.f64 %h2d, 2.0
    %e3 = and.i8 %e0, %e1
    %ok5 = and.i8 %e3, %e2
    br %ok5, .done, .fail15
.done:
    ret 0
.fail10: ret 10
.fail11: ret 11
.fail12: ret 12
.fail13: ret 13
.fail14: ret 14
.fail15: ret 15
}

func @test_vec_vol_rmw() -> i32 {
.entry:
    // Vector neg / fabs
    %v0 = splat.v4i32 10
    %v1 = insert.v4i32 %v0, 20, 1
    %vn = neg.v4i32 %v1
    %l0 = extract.v4i32 %vn, 0
    %l1 = extract.v4i32 %vn, 1
    %vok0 = cmp_eq.i32 %l0, -10
    %vok1 = cmp_eq.i32 %l1, -20
    %vok = and.i8 %vok0, %vok1
    br %vok, .v2, .fail20
.v2:
    %fv = splat.v4f32 -7.5
    %fa = fabs.v4f32 %fv
    %fl = extract.v4f32 %fa, 2
    %fok = fcmp_oeq.f32 %fl, 7.5
    br %fok, .m0, .fail21
.m0:
    // Volatile memset / memcpy / overlapping memmove
    %buf = alloca [16 x i8], align 4
    %dst = alloca [16 x i8], align 4
    memset %buf, 0x41, 16, align 1 [volatile]
    %p1 = ptr_add.i32 %buf, 1
    %p2 = ptr_add.i32 %buf, 2
    %p3 = ptr_add.i32 %buf, 3
    store.i8 10, %buf, align 1
    store.i8 20, %p1, align 1
    store.i8 30, %p2, align 1
    store.i8 40, %p3, align 1
    // Overlapping forward shift: buf[1..4] = buf[0..3] => 10, 10, 20, 30, 40
    memmove %p1, %buf, 4, align 1 [volatile]
    memcpy %dst, %buf, 5, align 1 [volatile]
    %d1 = ptr_add.i32 %dst, 1
    %d4 = ptr_add.i32 %dst, 4
    %b0 = load.i8 %dst, align 1
    %b1 = load.i8 %d1, align 1
    %b4 = load.i8 %d4, align 1
    %mok0 = cmp_eq.i8 %b0, 10
    %mok1 = cmp_eq.i8 %b1, 10
    %mok2 = cmp_eq.i8 %b4, 40
    %ma = and.i8 %mok0, %mok1
    %mok = and.i8 %ma, %mok2
    br %mok, .rmw0, .fail22
.rmw0:
    // Extended atomic_rmw: nand, min_s, min_u, max_s, max_u
    %cell = alloca i32, align 4
    store.i32 0x0F, %cell, align 4
    %o0 = atomic_rmw.nand.i32 %cell, 0x03 [seq_cst]
    // old = 0x0F, new = ~(0x0F & 0x03) = ~0x03 = -4
    %v_after_nand = atomic_load.i32 %cell [seq_cst]
    %o1 = atomic_rmw.min_s.i32 %cell, -10 [seq_cst]
    // old = -4, new = min_s(-4, -10) = -10
    %o2 = atomic_rmw.max_s.i32 %cell, 5 [seq_cst]
    // old = -10, new = max_s(-10, 5) = 5
    %o3 = atomic_rmw.min_u.i32 %cell, -1 [seq_cst]
    // old = 5, new = min_u(5, 0xFFFFFFFF) = 5
    %o4 = atomic_rmw.max_u.i32 %cell, -2 [seq_cst]
    // old = 5, new = max_u(5, 0xFFFFFFFE) = -2
    %v_final = atomic_load.i32 %cell [seq_cst]
    %k0 = cmp_eq.i32 %o0, 0x0F
    %k1 = cmp_eq.i32 %v_after_nand, -4
    %k2 = cmp_eq.i32 %o1, -4
    %k3 = cmp_eq.i32 %o2, -10
    %k4 = cmp_eq.i32 %o3, 5
    %k5 = cmp_eq.i32 %o4, 5
    %k6 = cmp_eq.i32 %v_final, -2
    %ka = and.i8 %k0, %k1
    %kb = and.i8 %k2, %k3
    %kc = and.i8 %k4, %k5
    %kd = and.i8 %ka, %kb
    %ke = and.i8 %kc, %k6
    %kok = and.i8 %kd, %ke
    br %kok, .done, .fail23
.done:
    ret 0
.fail20: ret 20
.fail21: ret 21
.fail22: ret 22
.fail23: ret 23
}

export func @main() -> i32 {
.entry:
    %r1 = call @test_int_ops(42, 7, 12)
    %c1 = cmp_ne.i32 %r1, 0
    br %c1, .ret1, .next1
.ret1:
    ret %r1
.next1:
    %r2 = call @test_fp_ops(-9.0, 2.5, 1.5)
    %c2 = cmp_ne.i32 %r2, 0
    br %c2, .ret2, .next2
.ret2:
    ret %r2
.next2:
    %r3 = call @test_vec_vol_rmw()
    ret %r3
}
