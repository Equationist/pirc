target "mips-unknown-elf"

type @S1  = { i8 }
type @S3  = { i8, i8, i8 }
type @S8  = { i32, i32 }
type @S20 = { i32, i32, i32, i32, i32 }

extern func @c_sum6(%a: i32, %b: i32, %c: i32, %d: i32, %e: i32, %f: i32) -> i32 cc "c" nounwind
extern func @c_add_i64(%tag: i32, %x: i64, %y: i64) -> i64 cc "c" nounwind
extern func @c_fp_lead(%a: f32, %b: f64, %c: f32) -> f64 cc "c" nounwind
extern func @c_fp_after_int(%a: i32, %b: f32, %c: f64) -> f64 cc "c" nounwind
extern func @c_take_s1_s3_s20(%p1: byval(@S1), %p3: byval(@S3), %p20: byval(@S20)) -> i32 cc "c" nounwind
extern func @c_make_s8(%out: retbuf(@S8), %a: i32, %d: f64) -> void cc "c" nounwind
extern func @c_make_s1(%out: retbuf(@S1), %d: f64) -> void cc "c" nounwind
extern func @c_sum_va(%n: i32, ...) -> i32 cc "c" nounwind
extern func @c_run_checks_from_c() -> i32 cc "c" nounwind

export func @pir_sum6(%a: i32, %b: i32, %c: i32, %d: i32, %e: i32, %f: i32) -> i32 cc "c" nounwind {
.entry:
    %t1 = mul.i32 %b, 2 [wrap]
    %t2 = add.i32 %a, %t1 [wrap]
    %t3 = mul.i32 %c, 3 [wrap]
    %t4 = add.i32 %t2, %t3 [wrap]
    %t5 = mul.i32 %d, 4 [wrap]
    %t6 = add.i32 %t4, %t5 [wrap]
    %t7 = mul.i32 %e, 5 [wrap]
    %t8 = add.i32 %t6, %t7 [wrap]
    %t9 = mul.i32 %f, 6 [wrap]
    %r  = add.i32 %t8, %t9 [wrap]
    ret %r
}

export func @pir_add_i64(%tag: i32, %x: i64, %y: i64) -> i64 cc "c" nounwind {
.entry:
    %t64 = sext.i64 %tag
    %m   = mul.i64 %t64, 1000 [wrap]
    %s1  = add.i64 %m, %x [wrap]
    %s2  = add.i64 %s1, %y [wrap]
    ret %s2
}

export func @pir_fp_lead(%a: f32, %b: f64, %c: f32) -> f64 cc "c" nounwind {
.entry:
    %ad = fpext.f64 %a
    %cd = fpext.f64 %c
    %t1 = fmul.f64 %ad, 2.0
    %t2 = fmul.f64 %b, 3.0
    %t3 = fmul.f64 %cd, 4.0
    %s1 = fadd.f64 %t1, %t2
    %s2 = fadd.f64 %s1, %t3
    ret %s2
}

export func @pir_fp_after_int(%a: i32, %b: f32, %c: f64) -> f64 cc "c" nounwind {
.entry:
    %ad = sitofp.f64 %a
    %bd = fpext.f64 %b
    %t1 = fmul.f64 %bd, 10.0
    %t2 = fmul.f64 %c, 100.0
    %s1 = fadd.f64 %ad, %t1
    %s2 = fadd.f64 %s1, %t2
    ret %s2
}

export func @pir_take_s1_s3_s20(%p1: byval(@S1), %p3: byval(@S3), %p20: byval(@S20)) -> i32 cc "c" nounwind {
.entry:
    %q1  = field_ptr @S1, %p1, 0
    %v1  = load.i8 %q1, align 1
    %u1  = zext.i32 %v1

    %q3a = field_ptr @S3, %p3, 0
    %q3b = field_ptr @S3, %p3, 1
    %q3c = field_ptr @S3, %p3, 2
    %v3a = load.i8 %q3a, align 1
    %v3b = load.i8 %q3b, align 1
    %v3c = load.i8 %q3c, align 1
    %u3a = zext.i32 %v3a
    %u3b = zext.i32 %v3b
    %u3c = zext.i32 %v3c
    %m3a = mul.i32 %u3a, 10 [wrap]
    %m3b = mul.i32 %u3b, 100 [wrap]
    %m3c = mul.i32 %u3c, 1000 [wrap]

    %q20a = field_ptr @S20, %p20, 0
    %q20b = field_ptr @S20, %p20, 1
    %q20c = field_ptr @S20, %p20, 2
    %q20d = field_ptr @S20, %p20, 3
    %q20e = field_ptr @S20, %p20, 4
    %x0 = load.i32 %q20a, align 4
    %x1 = load.i32 %q20b, align 4
    %x2 = load.i32 %q20c, align 4
    %x3 = load.i32 %q20d, align 4
    %x4 = load.i32 %q20e, align 4

    %s0 = add.i32 %u1, %m3a [wrap]
    %s1 = add.i32 %s0, %m3b [wrap]
    %s2 = add.i32 %s1, %m3c [wrap]
    %s3 = add.i32 %s2, %x0 [wrap]
    %s4 = add.i32 %s3, %x1 [wrap]
    %s5 = add.i32 %s4, %x2 [wrap]
    %s6 = add.i32 %s5, %x3 [wrap]
    %s7 = add.i32 %s6, %x4 [wrap]
    ret %s7
}

export func @pir_make_s8(%out: retbuf(@S8), %a: i32, %d: f64) -> void cc "c" nounwind {
.entry:
    %v0 = add.i32 %a, 100 [wrap]
    %di = fptosi.i32 %d [sat]
    %v1 = add.i32 %di, 200 [wrap]
    %p0 = field_ptr @S8, %out, 0
    %p1 = field_ptr @S8, %out, 1
    store.i32 %v0, %p0, align 4
    store.i32 %v1, %p1, align 4
    ret
}

export func @pir_make_s1(%out: retbuf(@S1), %d: f64) -> void cc "c" nounwind {
.entry:
    %di = fptosi.i32 %d [sat]
    %b  = trunc.i8 %di
    %p0 = field_ptr @S1, %out, 0
    store.i8 %b, %p0, align 1
    ret
}

export func @pir_sum_va(%n: i32, ...) -> i32 cc "c" nounwind {
.entry:
    %ap  = alloca va_list
    va_start %ap
    %a   = va_arg.i32 %ap
    %d   = va_arg.f64 %ap
    %q   = va_arg.i64 %ap
    %b1  = alloca @S1
    va_arg_buf @S1, %b1, %ap
    %b8  = alloca @S8
    va_arg_buf @S8, %b8, %ap
    va_end %ap

    %di  = fptosi.i32 %d [sat]
    %qi  = trunc.i32 %q
    %p1  = field_ptr @S1, %b1, 0
    %v1  = load.i8 %p1, align 1
    %u1  = zext.i32 %v1
    %p8a = field_ptr @S8, %b8, 0
    %p8b = field_ptr @S8, %b8, 1
    %v8a = load.i32 %p8a, align 4
    %v8b = load.i32 %p8b, align 4

    %s0 = add.i32 %n, %a [wrap]
    %s1 = add.i32 %s0, %di [wrap]
    %s2 = add.i32 %s1, %qi [wrap]
    %s3 = add.i32 %s2, %u1 [wrap]
    %s4 = add.i32 %s3, %v8a [wrap]
    %s5 = add.i32 %s4, %v8b [wrap]
    ret %s5
}

// T4-1 regression: >32KB stack frame with high register pressure forcing spills
// through large-offset MI_STORE_SLOT; must not clobber callee-saved $s7 ($23).
export func @pir_large_frame_s7(%x: i32, %y: i32) -> i32 cc "c" nounwind {
.entry:
    %big = alloca [10240 x i32], align 4
    %p0  = elem_ptr [10240 x i32], %big, 0
    store.i32 %x, %p0, align 4
    %v0  = add.i32 %x, 1 [wrap]
    %v1  = add.i32 %y, 2 [wrap]
    %v2  = xor.i32 %v0, %v1
    %v3  = add.i32 %v2, 3 [wrap]
    %v4  = mul.i32 %v3, 5 [wrap]
    %v5  = sub.i32 %v4, %v0 [wrap]
    %v6  = add.i32 %v5, %v1 [wrap]
    %v7  = xor.i32 %v6, 17
    %v8  = add.i32 %v7, %v2 [wrap]
    %v9  = sub.i32 %v8, %v3 [wrap]
    %v10 = add.i32 %v9, %v4 [wrap]
    %v11 = xor.i32 %v10, %v5
    %v12 = add.i32 %v11, %v6 [wrap]
    %v13 = sub.i32 %v12, %v7 [wrap]
    %v14 = add.i32 %v13, %v8 [wrap]
    %v15 = xor.i32 %v14, %v9
    %v16 = add.i32 %v15, %v10 [wrap]
    %v17 = sub.i32 %v16, %v11 [wrap]
    %v18 = add.i32 %v17, %v12 [wrap]
    %v19 = xor.i32 %v18, %v13
    %lo, %hi = mul_wide_s.i32 %v18, %v19
    %lo2, %hi2 = mul_wide_u.i32 %v16, %v17
    %t0  = add.i32 %v0, %v1 [wrap]
    %t1  = add.i32 %t0, %v2 [wrap]
    %t2  = add.i32 %t1, %v3 [wrap]
    %t3  = add.i32 %t2, %v4 [wrap]
    %t4  = add.i32 %t3, %v5 [wrap]
    %t5  = add.i32 %t4, %v6 [wrap]
    %t6  = add.i32 %t5, %v7 [wrap]
    %t7  = add.i32 %t6, %v8 [wrap]
    %t8  = add.i32 %t7, %v9 [wrap]
    %t9  = add.i32 %t8, %v10 [wrap]
    %t10 = add.i32 %t9, %v11 [wrap]
    %t11 = add.i32 %t10, %v12 [wrap]
    %t12 = add.i32 %t11, %v13 [wrap]
    %t13 = add.i32 %t12, %v14 [wrap]
    %t14 = add.i32 %t13, %v15 [wrap]
    %t15 = add.i32 %t14, %v16 [wrap]
    %t16 = add.i32 %t15, %v17 [wrap]
    %t17 = add.i32 %t16, %v18 [wrap]
    %t18 = add.i32 %t17, %v19 [wrap]
    %t19 = add.i32 %t18, %lo [wrap]
    %t20 = add.i32 %t19, %hi [wrap]
    %t21 = add.i32 %t20, %lo2 [wrap]
    %t22 = add.i32 %t21, %hi2 [wrap]
    %l0  = load.i32 %p0, align 4
    %res = add.i32 %t22, %l0 [wrap]
    ret %res
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    %cr = call @c_run_checks_from_c()
    %c0 = cmp_ne.i32 %cr, 0
    br %c0, .fail_c, .test1

.fail_c:
    ret %cr

.test1:
    %r1  = call @c_sum6(1, 2, 3, 4, 5, 6)
    %ok1 = cmp_eq.i32 %r1, 91
    br %ok1, .test2, .f11
.f11:
    ret 11

.test2:
    %r2  = call @c_add_i64(7, 4294967297, 8589934594)
    %ok2 = cmp_eq.i64 %r2, 12884908891
    br %ok2, .test3, .f12
.f12:
    ret 12

.test3:
    %f1  = const.f32 1.5
    %f2  = const.f32 3.25
    %r3  = call @c_fp_lead(%f1, 2.5, %f2)
    %lo3 = fcmp_ogt.f64 %r3, 23.499
    %hi3 = fcmp_olt.f64 %r3, 23.501
    %ok3 = and.i8 %lo3, %hi3
    br %ok3, .test4, .f13
.f13:
    ret 13

.test4:
    %fb  = const.f32 2.5
    %r4  = call @c_fp_after_int(5, %fb, 1.25)
    %lo4 = fcmp_ogt.f64 %r4, 154.999
    %hi4 = fcmp_olt.f64 %r4, 155.001
    %ok4 = and.i8 %lo4, %hi4
    br %ok4, .test5, .f14
.f14:
    ret 14

.test5:
    %s1  = alloca @S1
    %s3  = alloca @S3
    %s20 = alloca @S20
    %p1a = field_ptr @S1, %s1, 0
    store.i8 7, %p1a, align 1
    %p3a = field_ptr @S3, %s3, 0
    %p3b = field_ptr @S3, %s3, 1
    %p3c = field_ptr @S3, %s3, 2
    store.i8 2, %p3a, align 1
    store.i8 3, %p3b, align 1
    store.i8 4, %p3c, align 1
    %p20a = field_ptr @S20, %s20, 0
    %p20b = field_ptr @S20, %s20, 1
    %p20c = field_ptr @S20, %s20, 2
    %p20d = field_ptr @S20, %s20, 3
    %p20e = field_ptr @S20, %s20, 4
    store.i32 10, %p20a, align 4
    store.i32 20, %p20b, align 4
    store.i32 30, %p20c, align 4
    store.i32 40, %p20d, align 4
    store.i32 50, %p20e, align 4
    %r5  = call @c_take_s1_s3_s20(%s1, %s3, %s20)
    %ok5 = cmp_eq.i32 %r5, 4477
    br %ok5, .test6, .f15
.f15:
    ret 15

.test6:
    %o8  = alloca @S8
    call @c_make_s8(%o8, 11, 22.0)
    %o8a = field_ptr @S8, %o8, 0
    %o8b = field_ptr @S8, %o8, 1
    %v8a = load.i32 %o8a, align 4
    %v8b = load.i32 %o8b, align 4
    %ok6a = cmp_eq.i32 %v8a, 111
    %ok6b = cmp_eq.i32 %v8b, 222
    %ok6  = and.i8 %ok6a, %ok6b
    br %ok6, .test7, .f16
.f16:
    ret 16

.test7:
    %o1  = alloca @S1
    call @c_make_s1(%o1, 42.0)
    %o1a = field_ptr @S1, %o1, 0
    %v1  = load.i8 %o1a, align 1
    %u1  = zext.i32 %v1
    %ok7 = cmp_eq.i32 %u1, 42
    br %ok7, .test8, .f17
.f17:
    ret 17

.test8:
    %va1 = alloca @S1
    %va8 = alloca @S8
    %vp1 = field_ptr @S1, %va1, 0
    store.i8 7, %vp1, align 1
    %vp8a = field_ptr @S8, %va8, 0
    %vp8b = field_ptr @S8, %va8, 1
    store.i32 300, %vp8a, align 4
    store.i32 400, %vp8b, align 4
    %r8  = call @c_sum_va(1, 2: i32, 3.0: f64, 4: i64, %va1: byval(@S1), %va8: byval(@S8))
    %ok8 = cmp_eq.i32 %r8, 717
    br %ok8, .done, .f18
.f18:
    ret 18

.done:
    ret 0
}
