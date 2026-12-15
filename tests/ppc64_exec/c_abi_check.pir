.target "powerpc64le-unknown-elf"

.type @S1, struct
    .field i8
.endtype
.type @S3, struct
    .field i8
    .field i8
    .field i8
.endtype
.type @SF8, struct
    .field f32
    .field f32
.endtype
.type @SD16, struct
    .field f64
    .field f64
.endtype
.type @HFA8F, struct
    .field f32
    .field f32
    .field f32
    .field f32
    .field f32
    .field f32
    .field f32
    .field f32
.endtype
.type @S16, struct
    .field i64
    .field i64
.endtype
.type @S24, struct
    .field i64
    .field i64
    .field i64
.endtype

.proc extern @c_sum10 (%a: i64, %b: i64, %c: i64, %d: i64, %e: i64, %f: i64, %g: i64, %h: i64, %i: i64, %j: i64) : i64, cc "c", nounwind

.proc extern @c_mix_args (%a: i32, %b: f64, %c: f32, %d: i32, %e: f64) : f64, cc "c", nounwind

.proc extern @c_ret_s1 (%out: retbuf(@S1), %in: byval(@S1)) : void, cc "c", nounwind

.proc extern @c_ret_s3 (%out: retbuf(@S3), %in: byval(@S3)) : void, cc "c", nounwind

.proc extern @c_ret_sf8 (%out: retbuf(@SF8), %k: i32, %in: byval(@SF8), %after: i64) : void, cc "c", nounwind

.proc extern @c_ret_sd16 (%out: retbuf(@SD16), %in: byval(@SD16)) : void, cc "c", nounwind

.proc extern @c_ret_hfa8 (%out: retbuf(@HFA8F), %in: byval(@HFA8F)) : void, cc "c", nounwind

.proc extern @c_ret_s16 (%out: retbuf(@S16), %in: byval(@S16)) : void, cc "c", nounwind

.proc extern @c_ret_s24 (%out: retbuf(@S24), %in: byval(@S24)) : void, cc "c", nounwind

.proc extern @c_sum_va (%n: i32, ...) : i64, cc "c", nounwind

.proc extern @c_run_checks_from_c () : i32, cc "c", nounwind

.proc export @pir_sum10 (%a: i64, %b: i64, %c: i64, %d: i64, %e: i64, %f: i64, %g: i64, %h: i64, %i: i64, %j: i64) : i64, cc "c", nounwind
entry:
    %t1 = mul.i64 %b, 2
    %s1 = add.i64 %a, %t1
    %t2 = mul.i64 %c, 3
    %s2 = add.i64 %s1, %t2
    %t3 = mul.i64 %d, 4
    %s3 = add.i64 %s2, %t3
    %t4 = mul.i64 %e, 5
    %s4 = add.i64 %s3, %t4
    %t5 = mul.i64 %f, 6
    %s5 = add.i64 %s4, %t5
    %t6 = mul.i64 %g, 7
    %s6 = add.i64 %s5, %t6
    %t7 = mul.i64 %h, 8
    %s7 = add.i64 %s6, %t7
    %t8 = mul.i64 %i, 9
    %s8 = add.i64 %s7, %t8
    %t9 = mul.i64 %j, 10
    %s9 = add.i64 %s8, %t9
    ret %s9
.endproc

.proc export @pir_mix_args (%a: i32, %b: f64, %c: f32, %d: i32, %e: f64) : f64, cc "c", nounwind
entry:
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
.endproc

.proc export @pir_ret_s1 (%out: retbuf(@S1), %in: byval(@S1)) : void, cc "c", nounwind
entry:
    %pi = field_ptr @S1, %in, 0
    %v = load.i8 %pi, align 1
    %r = add.i8 %v, 1
    %po = field_ptr @S1, %out, 0
    store.i8 %r, %po, align 1
    ret
.endproc

.proc export @pir_ret_s3 (%out: retbuf(@S3), %in: byval(@S3)) : void, cc "c", nounwind
entry:
    %i0 = field_ptr @S3, %in, 0
    %i1 = field_ptr @S3, %in, 1
    %i2 = field_ptr @S3, %in, 2
    %v0 = load.i8 %i0, align 1
    %v1 = load.i8 %i1, align 1
    %v2 = load.i8 %i2, align 1
    %r0 = add.i8 %v0, 1
    %r1 = add.i8 %v1, 2
    %r2 = add.i8 %v2, 3
    %o0 = field_ptr @S3, %out, 0
    %o1 = field_ptr @S3, %out, 1
    %o2 = field_ptr @S3, %out, 2
    store.i8 %r0, %o0, align 1
    store.i8 %r1, %o1, align 1
    store.i8 %r2, %o2, align 1
    ret
.endproc

.proc export @pir_ret_sf8 (%out: retbuf(@SF8), %k: i32, %in: byval(@SF8), %after: i64) : void, cc "c", nounwind
entry:
    %i0 = field_ptr @SF8, %in, 0
    %i1 = field_ptr @SF8, %in, 1
    %a = load.f32 %i0, align 4
    %b = load.f32 %i1, align 4
    %kf = sitofp.f32 %k
    %af = sitofp.f32 %after
    %r0 = fadd.f32 %a, %kf
    %r1 = fadd.f32 %b, %af
    %o0 = field_ptr @SF8, %out, 0
    %o1 = field_ptr @SF8, %out, 1
    store.f32 %r0, %o0, align 4
    store.f32 %r1, %o1, align 4
    ret
.endproc

.proc export @pir_ret_sd16 (%out: retbuf(@SD16), %in: byval(@SD16)) : void, cc "c", nounwind
entry:
    %i0 = field_ptr @SD16, %in, 0
    %i1 = field_ptr @SD16, %in, 1
    %a = load.f64 %i0, align 8
    %b = load.f64 %i1, align 8
    %r0 = fadd.f64 %a, 10.0
    %r1 = fadd.f64 %b, 20.0
    %o0 = field_ptr @SD16, %out, 0
    %o1 = field_ptr @SD16, %out, 1
    store.f64 %r0, %o0, align 8
    store.f64 %r1, %o1, align 8
    ret
.endproc

.proc export @pir_ret_hfa8 (%out: retbuf(@HFA8F), %in: byval(@HFA8F)) : void, cc "c", nounwind
entry:
    %p0 = field_ptr @HFA8F, %in, 0
    %p1 = field_ptr @HFA8F, %in, 1
    %p2 = field_ptr @HFA8F, %in, 2
    %p3 = field_ptr @HFA8F, %in, 3
    %p4 = field_ptr @HFA8F, %in, 4
    %p5 = field_ptr @HFA8F, %in, 5
    %p6 = field_ptr @HFA8F, %in, 6
    %p7 = field_ptr @HFA8F, %in, 7
    %v0 = load.f32 %p0, align 4
    %v1 = load.f32 %p1, align 4
    %v2 = load.f32 %p2, align 4
    %v3 = load.f32 %p3, align 4
    %v4 = load.f32 %p4, align 4
    %v5 = load.f32 %p5, align 4
    %v6 = load.f32 %p6, align 4
    %v7 = load.f32 %p7, align 4
    %r0 = fadd.f32 %v0, 1.0
    %r1 = fadd.f32 %v1, 1.0
    %r2 = fadd.f32 %v2, 1.0
    %r3 = fadd.f32 %v3, 1.0
    %r4 = fadd.f32 %v4, 1.0
    %r5 = fadd.f32 %v5, 1.0
    %r6 = fadd.f32 %v6, 1.0
    %r7 = fadd.f32 %v7, 1.0
    %q0 = field_ptr @HFA8F, %out, 0
    %q1 = field_ptr @HFA8F, %out, 1
    %q2 = field_ptr @HFA8F, %out, 2
    %q3 = field_ptr @HFA8F, %out, 3
    %q4 = field_ptr @HFA8F, %out, 4
    %q5 = field_ptr @HFA8F, %out, 5
    %q6 = field_ptr @HFA8F, %out, 6
    %q7 = field_ptr @HFA8F, %out, 7
    store.f32 %r0, %q0, align 4
    store.f32 %r1, %q1, align 4
    store.f32 %r2, %q2, align 4
    store.f32 %r3, %q3, align 4
    store.f32 %r4, %q4, align 4
    store.f32 %r5, %q5, align 4
    store.f32 %r6, %q6, align 4
    store.f32 %r7, %q7, align 4
    ret
.endproc

.proc export @pir_ret_s16 (%out: retbuf(@S16), %in: byval(@S16)) : void, cc "c", nounwind
entry:
    %i0 = field_ptr @S16, %in, 0
    %i1 = field_ptr @S16, %in, 1
    %a = load.i64 %i0, align 8
    %b = load.i64 %i1, align 8
    %r0 = add.i64 %a, 100
    %r1 = add.i64 %b, 200
    %o0 = field_ptr @S16, %out, 0
    %o1 = field_ptr @S16, %out, 1
    store.i64 %r0, %o0, align 8
    store.i64 %r1, %o1, align 8
    ret
.endproc

.proc export @pir_ret_s24 (%out: retbuf(@S24), %in: byval(@S24)) : void, cc "c", nounwind
entry:
    %i0 = field_ptr @S24, %in, 0
    %i1 = field_ptr @S24, %in, 1
    %i2 = field_ptr @S24, %in, 2
    %a = load.i64 %i0, align 8
    %b = load.i64 %i1, align 8
    %c = load.i64 %i2, align 8
    %r0 = add.i64 %a, 1
    %r1 = add.i64 %b, 2
    %r2 = add.i64 %c, 3
    %o0 = field_ptr @S24, %out, 0
    %o1 = field_ptr @S24, %out, 1
    %o2 = field_ptr @S24, %out, 2
    store.i64 %r0, %o0, align 8
    store.i64 %r1, %o1, align 8
    store.i64 %r2, %o2, align 8
    ret
.endproc

.proc export @pir_sum_va (%n: i32, ...) : i64, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %a = va_arg.i32 %ap
    %d = va_arg.f64 %ap
    %b1 = alloca @S1
    va_arg_buf @S1, %b1, %ap
    %b16 = alloca @S16
    va_arg_buf @S16, %b16, %ap
    va_end %ap
    %n64 = sext.i64 %n
    %a64 = sext.i64 %a
    %d64 = fptosi.i64 %d
    %p1 = field_ptr @S1, %b1, 0
    %v1 = load.i8 %p1, align 1
    %u1 = zext.i64 %v1
    %p16a = field_ptr @S16, %b16, 0
    %p16b = field_ptr @S16, %b16, 1
    %v16a = load.i64 %p16a, align 8
    %v16b = load.i64 %p16b, align 8
    %s0 = add.i64 %n64, %a64
    %s1 = add.i64 %s0, %d64
    %s2 = add.i64 %s1, %u1
    %s3 = add.i64 %s2, %v16a
    %s4 = add.i64 %s3, %v16b
    ret %s4
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %cr = call @c_run_checks_from_c()
    %c0 = cmp_ne.i32 %cr, 0
    br %c0, fail_c, t1
fail_c:
    ret %cr
t1:
    %r1 = call @c_sum10(1, 2, 3, 4, 5, 6, 7, 8, 9, 10)
    %ok1 = cmp_eq.i64 %r1, 385
    br %ok1, t2, f11
f11:
    ret 11
t2:
    %cf = const.f32 1.5
    %r2 = call @c_mix_args(1, 2.5, %cf, 3, 4.0)
    %lo2 = fcmp_ogt.f64 %r2, 42.499000000000002
    %hi2 = fcmp_olt.f64 %r2, 42.500999999999998
    %ok2 = and.i8 %lo2, %hi2
    br %ok2, t3, f12
f12:
    ret 12
t3:
    %in1 = alloca @S1
    %out1 = alloca @S1
    %p1 = field_ptr @S1, %in1, 0
    store.i8 41, %p1, align 1
    call @c_ret_s1(%out1, %in1)
    %q1 = field_ptr @S1, %out1, 0
    %v1 = load.i8 %q1, align 1
    %ok3 = cmp_eq.i8 %v1, 42
    br %ok3, t4, f13
f13:
    ret 13
t4:
    %inf = alloca @SF8
    %outf = alloca @SF8
    %pf0 = field_ptr @SF8, %inf, 0
    %pf1 = field_ptr @SF8, %inf, 1
    store.f32 1.5, %pf0, align 4
    store.f32 2.5, %pf1, align 4
    call @c_ret_sf8(%outf, 2, %inf, 10)
    %qf0 = field_ptr @SF8, %outf, 0
    %qf1 = field_ptr @SF8, %outf, 1
    %vf0 = load.f32 %qf0, align 4
    %vf1 = load.f32 %qf1, align 4
    %ok4a = fcmp_oeq.f32 %vf0, 3.5
    %ok4b = fcmp_oeq.f32 %vf1, 12.5
    %ok4 = and.i8 %ok4a, %ok4b
    br %ok4, t5, f14
f14:
    ret 14
t5:
    %inh = alloca @HFA8F
    %outh = alloca @HFA8F
    %h0 = field_ptr @HFA8F, %inh, 0
    %h1 = field_ptr @HFA8F, %inh, 1
    %h2 = field_ptr @HFA8F, %inh, 2
    %h3 = field_ptr @HFA8F, %inh, 3
    %h4 = field_ptr @HFA8F, %inh, 4
    %h5 = field_ptr @HFA8F, %inh, 5
    %h6 = field_ptr @HFA8F, %inh, 6
    %h7 = field_ptr @HFA8F, %inh, 7
    store.f32 1.0, %h0, align 4
    store.f32 2.0, %h1, align 4
    store.f32 3.0, %h2, align 4
    store.f32 4.0, %h3, align 4
    store.f32 5.0, %h4, align 4
    store.f32 6.0, %h5, align 4
    store.f32 7.0, %h6, align 4
    store.f32 8.0, %h7, align 4
    call @c_ret_hfa8(%outh, %inh)
    %oh0 = field_ptr @HFA8F, %outh, 0
    %oh7 = field_ptr @HFA8F, %outh, 7
    %vh0 = load.f32 %oh0, align 4
    %vh7 = load.f32 %oh7, align 4
    %ok5a = fcmp_oeq.f32 %vh0, 2.0
    %ok5b = fcmp_oeq.f32 %vh7, 9.0
    %ok5 = and.i8 %ok5a, %ok5b
    br %ok5, t6, f15
f15:
    ret 15
t6:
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
    %ok6 = and.i8 %ok6ab, %ok6c
    br %ok6, t7, f16
f16:
    ret 16
t7:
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
    br %ok7, done, f17
f17:
    ret 17
done:
    ret 0
.endproc
