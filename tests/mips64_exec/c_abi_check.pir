target "mips64-unknown-elf"

type @S1   = { i8 }
type @S3   = { i8, i8, i8 }
type @SF8  = { f32, f32 }
type @SD16 = { f64, f64 }
type @S16  = { i64, i64 }
type @S24  = { i64, i64, i64 }
type @Buf40k = [40000 x i8]

extern func @c_sum10(%a: i64, %b: i64, %c: i64, %d: i64, %e: i64, %f: i64, %g: i64, %h: i64, %i: i64, %j: i64) -> i64 cc "c" nounwind
extern func @c_mix_args(%a: i32, %b: f64, %c: f32, %d: i32, %e: f64) -> f64 cc "c" nounwind
extern func @c_ret_s1(%out: retbuf(@S1), %in: byval(@S1)) -> void cc "c" nounwind
extern func @c_ret_s3(%out: retbuf(@S3), %in: byval(@S3)) -> void cc "c" nounwind
extern func @c_ret_sf8(%out: retbuf(@SF8), %in: byval(@SF8)) -> void cc "c" nounwind
extern func @c_ret_sd16(%out: retbuf(@SD16), %in: byval(@SD16)) -> void cc "c" nounwind
extern func @c_ret_s16(%out: retbuf(@S16), %in: byval(@S16)) -> void cc "c" nounwind
extern func @c_ret_s24(%out: retbuf(@S24), %in: byval(@S24)) -> void cc "c" nounwind
extern func @c_sum_va(%n: i32, ...) -> i64 cc "c" nounwind
extern func @c_run_checks_from_c() -> i32 cc "c" nounwind

export func @pir_sum10(%a: i64, %b: i64, %c: i64, %d: i64, %e: i64, %f: i64, %g: i64, %h: i64, %i: i64, %j: i64) -> i64 cc "c" nounwind {
.entry:
    %t1 = mul.i64 %b, 2 [wrap]
    %s1 = add.i64 %a, %t1 [wrap]
    %t2 = mul.i64 %c, 3 [wrap]
    %s2 = add.i64 %s1, %t2 [wrap]
    %t3 = mul.i64 %d, 4 [wrap]
    %s3 = add.i64 %s2, %t3 [wrap]
    %t4 = mul.i64 %e, 5 [wrap]
    %s4 = add.i64 %s3, %t4 [wrap]
    %t5 = mul.i64 %f, 6 [wrap]
    %s5 = add.i64 %s4, %t5 [wrap]
    %t6 = mul.i64 %g, 7 [wrap]
    %s6 = add.i64 %s5, %t6 [wrap]
    %t7 = mul.i64 %h, 8 [wrap]
    %s7 = add.i64 %s6, %t7 [wrap]
    %t8 = mul.i64 %i, 9 [wrap]
    %s8 = add.i64 %s7, %t8 [wrap]
    %t9 = mul.i64 %j, 10 [wrap]
    %s9 = add.i64 %s8, %t9 [wrap]
    ret %s9
}

export func @pir_mix_args(%a: i32, %b: f64, %c: f32, %d: i32, %e: f64) -> f64 cc "c" nounwind {
.entry:
    %ad = sitofp.f64 %a
    %cd = fpext.f64 %c
    %dd = sitofp.f64 %d
    %t1 = fmul.f64 %b, 2.0
    %t2 = fmul.f64 %cd, 3.0
    %t3 = fmul.f64 %dd, 4.0
    %t4 = fmul.f64 %e, 5.0
    %s0 = fadd.f64 %ad, %t1
    %s1 = fadd.f64 %s0, %t2
    %s2 = fadd.f64 %s1, %t3
    %s3 = fadd.f64 %s2, %t4
    ret %s3
}

export func @pir_ret_s1(%out: retbuf(@S1), %in: byval(@S1)) -> void cc "c" nounwind {
.entry:
    %pi = field_ptr @S1, %in, 0
    %v  = load.i8 %pi, align 1
    %r  = add.i8 %v, 1 [wrap]
    %po = field_ptr @S1, %out, 0
    store.i8 %r, %po, align 1
    ret
}

export func @pir_ret_s3(%out: retbuf(@S3), %in: byval(@S3)) -> void cc "c" nounwind {
.entry:
    %i0 = field_ptr @S3, %in, 0
    %i1 = field_ptr @S3, %in, 1
    %i2 = field_ptr @S3, %in, 2
    %v0 = load.i8 %i0, align 1
    %v1 = load.i8 %i1, align 1
    %v2 = load.i8 %i2, align 1
    %r0 = add.i8 %v0, 1 [wrap]
    %r1 = add.i8 %v1, 2 [wrap]
    %r2 = add.i8 %v2, 3 [wrap]
    %o0 = field_ptr @S3, %out, 0
    %o1 = field_ptr @S3, %out, 1
    %o2 = field_ptr @S3, %out, 2
    store.i8 %r0, %o0, align 1
    store.i8 %r1, %o1, align 1
    store.i8 %r2, %o2, align 1
    ret
}

export func @pir_ret_sf8(%out: retbuf(@SF8), %in: byval(@SF8)) -> void cc "c" nounwind {
.entry:
    %i0 = field_ptr @SF8, %in, 0
    %i1 = field_ptr @SF8, %in, 1
    %a  = load.f32 %i0, align 4
    %b  = load.f32 %i1, align 4
    %r0 = fadd.f32 %a, %b
    %r1 = fmul.f32 %b, 2.0
    %o0 = field_ptr @SF8, %out, 0
    %o1 = field_ptr @SF8, %out, 1
    store.f32 %r0, %o0, align 4
    store.f32 %r1, %o1, align 4
    ret
}

export func @pir_ret_sd16(%out: retbuf(@SD16), %in: byval(@SD16)) -> void cc "c" nounwind {
.entry:
    %i0 = field_ptr @SD16, %in, 0
    %i1 = field_ptr @SD16, %in, 1
    %a  = load.f64 %i0, align 8
    %b  = load.f64 %i1, align 8
    %r0 = fadd.f64 %a, 10.0
    %r1 = fadd.f64 %b, 20.0
    %o0 = field_ptr @SD16, %out, 0
    %o1 = field_ptr @SD16, %out, 1
    store.f64 %r0, %o0, align 8
    store.f64 %r1, %o1, align 8
    ret
}

export func @pir_ret_s16(%out: retbuf(@S16), %in: byval(@S16)) -> void cc "c" nounwind {
.entry:
    %i0 = field_ptr @S16, %in, 0
    %i1 = field_ptr @S16, %in, 1
    %a  = load.i64 %i0, align 8
    %b  = load.i64 %i1, align 8
    %r0 = add.i64 %a, 100 [wrap]
    %r1 = add.i64 %b, 200 [wrap]
    %o0 = field_ptr @S16, %out, 0
    %o1 = field_ptr @S16, %out, 1
    store.i64 %r0, %o0, align 8
    store.i64 %r1, %o1, align 8
    ret
}

export func @pir_ret_s24(%out: retbuf(@S24), %in: byval(@S24)) -> void cc "c" nounwind {
.entry:
    %i0 = field_ptr @S24, %in, 0
    %i1 = field_ptr @S24, %in, 1
    %i2 = field_ptr @S24, %in, 2
    %a  = load.i64 %i0, align 8
    %b  = load.i64 %i1, align 8
    %c  = load.i64 %i2, align 8
    %r0 = add.i64 %a, 1 [wrap]
    %r1 = add.i64 %b, 2 [wrap]
    %r2 = add.i64 %c, 3 [wrap]
    %o0 = field_ptr @S24, %out, 0
    %o1 = field_ptr @S24, %out, 1
    %o2 = field_ptr @S24, %out, 2
    store.i64 %r0, %o0, align 8
    store.i64 %r1, %o1, align 8
    store.i64 %r2, %o2, align 8
    ret
}

export func @pir_sum_va(%n: i32, ...) -> i64 cc "c" nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    %a  = va_arg.i32 %ap
    %d  = va_arg.f64 %ap
    %b1 = alloca @S1
    va_arg_buf @S1, %b1, %ap
    %b16 = alloca @S16
    va_arg_buf @S16, %b16, %ap
    va_end %ap

    %n64 = sext.i64 %n
    %a64 = sext.i64 %a
    %d64 = fptosi.i64 %d [sat]
    %p1  = field_ptr @S1, %b1, 0
    %v1  = load.i8 %p1, align 1
    %u1  = zext.i64 %v1
    %p16a = field_ptr @S16, %b16, 0
    %p16b = field_ptr @S16, %b16, 1
    %v16a = load.i64 %p16a, align 8
    %v16b = load.i64 %p16b, align 8

    %s0 = add.i64 %n64, %a64 [wrap]
    %s1 = add.i64 %s0, %d64 [wrap]
    %s2 = add.i64 %s1, %u1 [wrap]
    %s3 = add.i64 %s2, %v16a [wrap]
    %s4 = add.i64 %s3, %v16b [wrap]
    ret %s4
}

func @bf_noop(%x: i64) -> i64 cc "c" nounwind {
.entry:
    ret %x
}

export func @pir_big_frame_s7(%x: i64) -> i64 cc "c" nounwind {
.entry:
    %buf = alloca @Buf40k, align 8
    store.i64 %x, %buf, align 8
    %v0 = call @bf_noop(100)
    %v1 = call @bf_noop(101)
    %v2 = call @bf_noop(102)
    %v3 = call @bf_noop(103)
    %v4 = call @bf_noop(104)
    %v5 = call @bf_noop(105)
    %v6 = call @bf_noop(106)
    %v7 = call @bf_noop(107)
    %v8 = call @bf_noop(108)
    %v9 = call @bf_noop(109)
    %v10 = call @bf_noop(110)
    %v11 = call @bf_noop(111)
    %v12 = call @bf_noop(112)
    %v13 = call @bf_noop(113)
    %v14 = call @bf_noop(114)
    %v15 = call @bf_noop(115)
    %v16 = call @bf_noop(116)
    %v17 = call @bf_noop(117)
    %v18 = call @bf_noop(118)
    %v19 = call @bf_noop(119)
    jmp .lp(0, %v0, %v1, %v2, %v3, %v4, %v5, %v6, %v7, %v8, %v9, %v10, %v11, %v12, %v13, %v14, %v15, %v16, %v17, %v18, %v19)

.lp(%i: i64, %p0: i64, %p1: i64, %p2: i64, %p3: i64, %p4: i64, %p5: i64, %p6: i64, %p7: i64, %p8: i64, %p9: i64, %p10: i64, %p11: i64, %p12: i64, %p13: i64, %p14: i64, %p15: i64, %p16: i64, %p17: i64, %p18: i64, %p19: i64):
    %done = cmp_ge_s.i64 %i, 2
    br %done, .exit, .body

.body:
    %ni = add.i64 %i, 1 [wrap]
    jmp .lp(%ni, %p1, %p2, %p3, %p4, %p5, %p6, %p7, %p8, %p9, %p10, %p11, %p12, %p13, %p14, %p15, %p16, %p17, %p18, %p19, %p0)

.exit:
    %ld = load.i64 %buf, align 8
    %s0 = add.i64 %p0, %p1 [wrap]
    %s1 = add.i64 %p2, %p3 [wrap]
    %s2 = add.i64 %p4, %p5 [wrap]
    %s3 = add.i64 %p6, %p7 [wrap]
    %s4 = add.i64 %p8, %p9 [wrap]
    %s5 = add.i64 %p10, %p11 [wrap]
    %s6 = add.i64 %p12, %p13 [wrap]
    %s7 = add.i64 %p14, %p15 [wrap]
    %s8 = add.i64 %p16, %p17 [wrap]
    %s9 = add.i64 %p18, %p19 [wrap]
    %a0 = add.i64 %s0, %s1 [wrap]
    %a1 = add.i64 %s2, %s3 [wrap]
    %a2 = add.i64 %s4, %s5 [wrap]
    %a3 = add.i64 %s6, %s7 [wrap]
    %a4 = add.i64 %s8, %s9 [wrap]
    %b0 = add.i64 %a0, %a1 [wrap]
    %b1 = add.i64 %a2, %a3 [wrap]
    %b2 = add.i64 %b0, %b1 [wrap]
    %b3 = add.i64 %b2, %a4 [wrap]
    %res = add.i64 %b3, %ld [wrap]
    ret %res
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %cr = call @c_run_checks_from_c()
    %c0 = cmp_ne.i32 %cr, 0
    br %c0, .fail_c, .t1
.fail_c:
    ret %cr

.t1:
    %r1 = call @c_sum10(1, 2, 3, 4, 5, 6, 7, 8, 9, 10)
    %ok1 = cmp_eq.i64 %r1, 385
    br %ok1, .t2, .f11
.f11: ret 11

.t2:
    %cf = const.f32 1.5
    %r2 = call @c_mix_args(1, 2.5, %cf, 3, 4.0)
    %lo2 = fcmp_ogt.f64 %r2, 42.499
    %hi2 = fcmp_olt.f64 %r2, 42.501
    %ok2 = and.i8 %lo2, %hi2
    br %ok2, .t3, .f12
.f12: ret 12

.t3:
    %in1 = alloca @S1
    %out1 = alloca @S1
    %p1 = field_ptr @S1, %in1, 0
    store.i8 41, %p1, align 1
    call @c_ret_s1(%out1, %in1)
    %q1 = field_ptr @S1, %out1, 0
    %v1 = load.i8 %q1, align 1
    %ok3 = cmp_eq.i8 %v1, 42
    br %ok3, .t4, .f13
.f13: ret 13

.t4:
    %inf = alloca @SF8
    %outf = alloca @SF8
    %pf0 = field_ptr @SF8, %inf, 0
    %pf1 = field_ptr @SF8, %inf, 1
    store.f32 1.5, %pf0, align 4
    store.f32 2.5, %pf1, align 4
    call @c_ret_sf8(%outf, %inf)
    %qf0 = field_ptr @SF8, %outf, 0
    %qf1 = field_ptr @SF8, %outf, 1
    %vf0 = load.f32 %qf0, align 4
    %vf1 = load.f32 %qf1, align 4
    %ok4a = fcmp_oeq.f32 %vf0, 4.0
    %ok4b = fcmp_oeq.f32 %vf1, 5.0
    %ok4  = and.i8 %ok4a, %ok4b
    br %ok4, .t5, .f14
.f14: ret 14

.t5:
    %ind = alloca @SD16
    %outd = alloca @SD16
    %pd0 = field_ptr @SD16, %ind, 0
    %pd1 = field_ptr @SD16, %ind, 1
    store.f64 3.25, %pd0, align 8
    store.f64 4.75, %pd1, align 8
    call @c_ret_sd16(%outd, %ind)
    %qd0 = field_ptr @SD16, %outd, 0
    %qd1 = field_ptr @SD16, %outd, 1
    %vd0 = load.f64 %qd0, align 8
    %vd1 = load.f64 %qd1, align 8
    %ok5a = fcmp_oeq.f64 %vd0, 13.25
    %ok5b = fcmp_oeq.f64 %vd1, 24.75
    %ok5  = and.i8 %ok5a, %ok5b
    br %ok5, .t6, .f15
.f15: ret 15

.t6:
    %in24 = alloca @S24
    %out24 = alloca @S24
    %p24a = field_ptr @S24, %in24, 0
    %p24b = field_ptr @S24, %in24, 1
    %p24c = field_ptr @S24, %in24, 2
    store.i64 10, %p24a, align 8
    store.i64 20, %p24b, align 8
    store.i64 30, %p24c, align 8
    call @c_ret_s24(%out24, %in24)
    %q24a = field_ptr @S24, %out24, 0
    %q24b = field_ptr @S24, %out24, 1
    %q24c = field_ptr @S24, %out24, 2
    %v24a = load.i64 %q24a, align 8
    %v24b = load.i64 %q24b, align 8
    %v24c = load.i64 %q24c, align 8
    %ok6a = cmp_eq.i64 %v24a, 11
    %ok6b = cmp_eq.i64 %v24b, 22
    %ok6c = cmp_eq.i64 %v24c, 33
    %ok6ab = and.i8 %ok6a, %ok6b
    %ok6   = and.i8 %ok6ab, %ok6c
    br %ok6, .t7, .f16
.f16: ret 16

.t7:
    %va1 = alloca @S1
    %va16 = alloca @S16
    %vp1 = field_ptr @S1, %va1, 0
    store.i8 7, %vp1, align 1
    %vp16a = field_ptr @S16, %va16, 0
    %vp16b = field_ptr @S16, %va16, 1
    store.i64 100, %vp16a, align 8
    store.i64 200, %vp16b, align 8
    %r7 = call @c_sum_va(1, 2: i32, 3.0: f64, %va1: byval(@S1), %va16: byval(@S16))
    %ok7 = cmp_eq.i64 %r7, 313
    br %ok7, .done, .f17
.f17: ret 17

.done:
    ret 0
}
