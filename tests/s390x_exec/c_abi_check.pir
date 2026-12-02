// Bidirectional clang -O2 <-> pirc IBM s390x (SystemZ z13) ELF C ABI conformance test.

target "s390x-unknown-elf"

type @S1  = { i8 }
type @S3  = { i8, i8, i8 }
type @SF4 = { f32 }
type @SD8 = { f64 }
type @SF8 = { f32, f32 }
type @S8  = { i64 }
type @S16 = { i64, i64 }
type @S24   = { i64, i64, i64 }
type @SI128 = { i8, i128 }

extern func @c_sum10(i64, i64, i64, i64, i64, i64, i64, i64, i64, i64) -> i64 cc "c"
extern func @c_mix_args(i32, f64, f32, i32, f64, f32, f64, i64) -> f64 cc "c"
extern func @c_ret_s1(retbuf(@S1), byval(@S1)) -> void cc "c"
extern func @c_ret_s3(retbuf(@S3), byval(@S3)) -> void cc "c"
extern func @c_ret_sf4(retbuf(@SF4), i32, byval(@SF4)) -> void cc "c"
extern func @c_ret_sd8(retbuf(@SD8), byval(@SD8)) -> void cc "c"
extern func @c_ret_sf8(retbuf(@SF8), i32, byval(@SF8), i64) -> void cc "c"
extern func @c_ret_s16(retbuf(@S16), byval(@S16)) -> void cc "c"
extern func @c_ret_s24(retbuf(@S24), byval(@S24)) -> void cc "c"
extern func @c_sum_va(i32, ...) -> i64 cc "c"
extern func @c_ret_i128(i128) -> i128 cc "c"
extern func @c_i128_after4(i64, i64, i64, i64, i128, i64) -> i64 cc "c"
extern func @c_ret_i128_3gp(i64, i64, i64, i128) -> i128 cc "c"
extern func @c_i128_stack(i64, i64, i64, i64, i64, i128, i64) -> i64 cc "c"
extern func @c_va_i128(i32, ...) -> i64 cc "c"
extern func @c_si128_check(ptr) -> i64 cc "c"
extern func @c_run_checks_from_c() -> i32 cc "c"

export func @pir_sum10(%a: i64, %b: i64, %c: i64, %d: i64, %e: i64, %f: i64, %g: i64, %h: i64, %i: i64, %j: i64) -> i64 cc "c" nounwind {
.entry:
    %t1 = mul.i64 %a, 1 [wrap]
    %t2 = mul.i64 %b, 2 [wrap]
    %t3 = mul.i64 %c, 3 [wrap]
    %t4 = mul.i64 %d, 4 [wrap]
    %t5 = mul.i64 %e, 5 [wrap]
    %t6 = mul.i64 %f, 6 [wrap]
    %t7 = mul.i64 %g, 7 [wrap]
    %t8 = mul.i64 %h, 8 [wrap]
    %t9 = mul.i64 %i, 9 [wrap]
    %t10 = mul.i64 %j, 10 [wrap]
    %s1 = add.i64 %t1, %t2 [wrap]
    %s2 = add.i64 %s1, %t3 [wrap]
    %s3 = add.i64 %s2, %t4 [wrap]
    %s4 = add.i64 %s3, %t5 [wrap]
    %s5 = add.i64 %s4, %t6 [wrap]
    %s6 = add.i64 %s5, %t7 [wrap]
    %s7 = add.i64 %s6, %t8 [wrap]
    %s8 = add.i64 %s7, %t9 [wrap]
    %s9 = add.i64 %s8, %t10 [wrap]
    ret %s9
}

export func @pir_mix_args(%a: i32, %b: f64, %c: f32, %d: i32, %e: f64, %f: f32, %g: f64, %h: i64) -> f64 cc "c" nounwind {
.entry:
    %da = sitofp.f64 %a
    %dc = fpext.f64 %c
    %dd = sitofp.f64 %d
    %df = fpext.f64 %f
    %dh = sitofp.f64 %h
    %m2 = fmul.f64 %b, 2.0
    %m3 = fmul.f64 %dc, 3.0
    %m4 = fmul.f64 %dd, 4.0
    %m5 = fmul.f64 %e, 5.0
    %m6 = fmul.f64 %df, 6.0
    %m7 = fmul.f64 %g, 7.0
    %m8 = fmul.f64 %dh, 8.0
    %r1 = fadd.f64 %da, %m2
    %r2 = fadd.f64 %r1, %m3
    %r3 = fadd.f64 %r2, %m4
    %r4 = fadd.f64 %r3, %m5
    %r5 = fadd.f64 %r4, %m6
    %r6 = fadd.f64 %r5, %m7
    %r7 = fadd.f64 %r6, %m8
    ret %r7
}

export func @pir_ret_s1(%out: retbuf(@S1), %x: byval(@S1)) -> void cc "c" nounwind {
.entry:
    %i0 = field_ptr @S1, %x, 0
    %v  = load.i8 %i0, align 1
    %v1 = add.i8 %v, 1 [wrap]
    %o0 = field_ptr @S1, %out, 0
    store.i8 %v1, %o0, align 1
    ret
}

export func @pir_ret_s3(%out: retbuf(@S3), %x: byval(@S3)) -> void cc "c" nounwind {
.entry:
    %i0 = field_ptr @S3, %x, 0
    %i1 = field_ptr @S3, %x, 1
    %i2 = field_ptr @S3, %x, 2
    %a  = load.i8 %i0, align 1
    %b  = load.i8 %i1, align 1
    %c  = load.i8 %i2, align 1
    %a1 = add.i8 %a, 1 [wrap]
    %b1 = add.i8 %b, 2 [wrap]
    %c1 = add.i8 %c, 3 [wrap]
    %o0 = field_ptr @S3, %out, 0
    %o1 = field_ptr @S3, %out, 1
    %o2 = field_ptr @S3, %out, 2
    store.i8 %a1, %o0, align 1
    store.i8 %b1, %o1, align 1
    store.i8 %c1, %o2, align 1
    ret
}

export func @pir_ret_sf4(%out: retbuf(@SF4), %k: i32, %x: byval(@SF4)) -> void cc "c" nounwind {
.entry:
    %i0 = field_ptr @SF4, %x, 0
    %a  = load.f32 %i0, align 4
    %fk = sitofp.f32 %k
    %r  = fadd.f32 %a, %fk
    %o0 = field_ptr @SF4, %out, 0
    store.f32 %r, %o0, align 4
    ret
}

export func @pir_ret_sd8(%out: retbuf(@SD8), %x: byval(@SD8)) -> void cc "c" nounwind {
.entry:
    %i0 = field_ptr @SD8, %x, 0
    %a  = load.f64 %i0, align 8
    %r  = fadd.f64 %a, 10.5
    %o0 = field_ptr @SD8, %out, 0
    store.f64 %r, %o0, align 8
    ret
}

export func @pir_ret_sf8(%out: retbuf(@SF8), %k: i32, %x: byval(@SF8), %after: i64) -> void cc "c" nounwind {
.entry:
    %i0 = field_ptr @SF8, %x, 0
    %i1 = field_ptr @SF8, %x, 1
    %a  = load.f32 %i0, align 4
    %b  = load.f32 %i1, align 4
    %fk = sitofp.f32 %k
    %fa = sitofp.f32 %after
    %ra = fadd.f32 %a, %fk
    %rb = fadd.f32 %b, %fa
    %o0 = field_ptr @SF8, %out, 0
    %o1 = field_ptr @SF8, %out, 1
    store.f32 %ra, %o0, align 4
    store.f32 %rb, %o1, align 4
    ret
}

export func @pir_ret_s16(%out: retbuf(@S16), %x: byval(@S16)) -> void cc "c" nounwind {
.entry:
    %i0 = field_ptr @S16, %x, 0
    %i1 = field_ptr @S16, %x, 1
    %a  = load.i64 %i0, align 8
    %b  = load.i64 %i1, align 8
    %a1 = add.i64 %a, 100 [wrap]
    %b1 = add.i64 %b, 200 [wrap]
    %o0 = field_ptr @S16, %out, 0
    %o1 = field_ptr @S16, %out, 1
    store.i64 %a1, %o0, align 8
    store.i64 %b1, %o1, align 8
    ret
}

export func @pir_ret_s24(%out: retbuf(@S24), %x: byval(@S24)) -> void cc "c" nounwind {
.entry:
    %i0 = field_ptr @S24, %x, 0
    %i1 = field_ptr @S24, %x, 1
    %i2 = field_ptr @S24, %x, 2
    %a  = load.i64 %i0, align 8
    %b  = load.i64 %i1, align 8
    %c  = load.i64 %i2, align 8
    %a1 = add.i64 %a, 1 [wrap]
    %b1 = add.i64 %b, 2 [wrap]
    %c1 = add.i64 %c, 3 [wrap]
    %o0 = field_ptr @S24, %out, 0
    %o1 = field_ptr @S24, %out, 1
    %o2 = field_ptr @S24, %out, 2
    store.i64 %a1, %o0, align 8
    store.i64 %b1, %o1, align 8
    store.i64 %c1, %o2, align 8
    ret
}

export func @pir_sum_va(%n: i32, ...) -> i64 cc "c" nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    %a = va_arg.i32 %ap
    %d = va_arg.f64 %ap
    %b1 = alloca @S1
    va_arg_buf @S1, %b1, %ap
    %b8 = alloca @S8
    va_arg_buf @S8, %b8, %ap
    %b16 = alloca @S16
    va_arg_buf @S16, %b16, %ap
    va_end %ap

    %n64 = sext.i64 %n
    %a64 = sext.i64 %a
    %d64 = fptosi.i64 %d [sat]
    %p1  = field_ptr @S1, %b1, 0
    %s1v = load.i8 %p1, align 1
    %s1_64 = zext.i64 %s1v
    %p8  = field_ptr @S8, %b8, 0
    %s8v = load.i64 %p8, align 8
    %p16a = field_ptr @S16, %b16, 0
    %p16b = field_ptr @S16, %b16, 1
    %s16a = load.i64 %p16a, align 8
    %s16b = load.i64 %p16b, align 8

    %r1 = add.i64 %n64, %a64 [wrap]
    %r2 = add.i64 %r1, %d64 [wrap]
    %r3 = add.i64 %r2, %s1_64 [wrap]
    %r4 = add.i64 %r3, %s8v [wrap]
    %r5 = add.i64 %r4, %s16a [wrap]
    %r6 = add.i64 %r5, %s16b [wrap]
    ret %r6
}

export func @pir_ret_i128(%x: i128) -> i128 cc "c" nounwind {
.entry:
    %hi = shl.i128 1, 64 [mask]
    %d  = or.i128 %hi, 5
    %r  = add.i128 %x, %d [wrap]
    ret %r
}

export func @pir_i128_after4(%a: i64, %b: i64, %c: i64, %d: i64, %x: i128, %tail: i64) -> i64 cc "c" nounwind {
.entry:
    %lo  = trunc.i64 %x
    %xh  = shr.i128 %x, 64 [mask]
    %hi  = trunc.i64 %xh
    %s0  = add.i64 %a, %b [wrap]
    %s1  = add.i64 %s0, %c [wrap]
    %s2  = add.i64 %s1, %d [wrap]
    %s3  = add.i64 %s2, %lo [wrap]
    %s4  = add.i64 %s3, %hi [wrap]
    %s5  = add.i64 %s4, %tail [wrap]
    ret %s5
}

export func @pir_ret_i128_3gp(%a: i64, %b: i64, %c: i64, %x: i128) -> i128 cc "c" nounwind {
.entry:
    %s0  = add.i64 %a, %b [wrap]
    %s1  = add.i64 %s0, %c [wrap]
    %s1w = sext.i128 %s1
    %r   = add.i128 %x, %s1w [wrap]
    ret %r
}

export func @pir_i128_stack(%a: i64, %b: i64, %c: i64, %d: i64, %e: i64, %x: i128, %tail: i64) -> i64 cc "c" nounwind {
.entry:
    %lo  = trunc.i64 %x
    %xh  = shr.i128 %x, 64 [mask]
    %hi  = trunc.i64 %xh
    %s0  = add.i64 %a, %b [wrap]
    %s1  = add.i64 %s0, %c [wrap]
    %s2  = add.i64 %s1, %d [wrap]
    %s3  = add.i64 %s2, %e [wrap]
    %s4  = add.i64 %s3, %lo [wrap]
    %s5  = add.i64 %s4, %hi [wrap]
    %s6  = add.i64 %s5, %tail [wrap]
    ret %s6
}

export func @pir_va_i128(%n: i32, ...) -> i64 cc "c" nounwind {
.entry:
    %ap   = alloca va_list
    va_start %ap
    %x    = va_arg.i128 %ap
    %tail = va_arg.i64 %ap
    va_end %ap
    %n64  = sext.i64 %n
    %lo   = trunc.i64 %x
    %xh   = shr.i128 %x, 64 [mask]
    %hi   = trunc.i64 %xh
    %s0   = add.i64 %n64, %lo [wrap]
    %s1   = add.i64 %s0, %hi [wrap]
    %s2   = add.i64 %s1, %tail [wrap]
    ret %s2
}

export func @pir_si128_check(%p: ptr) -> i64 cc "c" nounwind {
.entry:
    %pt  = field_ptr @SI128, %p, 0
    %pv  = field_ptr @SI128, %p, 1
    %tag = load.i8 %pt, align 1
    %val = load.i128 %pv, align 8
    %t64 = zext.i64 %tag
    %lo  = trunc.i64 %val
    %vh  = shr.i128 %val, 64 [mask]
    %hi  = trunc.i64 %vh
    %s0  = add.i64 %t64, %lo [wrap]
    %s1  = add.i64 %s0, %hi [wrap]
    ret %s1
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // Part A: C calling PIR
    %rc = call @c_run_checks_from_c()
    %ok0 = cmp_eq.i32 %rc, 0
    br %ok0, .p1, .fail_c
.fail_c:
    ret %rc

.p1:
    // Part B: PIR calling C
    %s10 = call @c_sum10(1, 2, 3, 4, 5, 6, 7, 8, 9, 10)
    %ok1 = cmp_eq.i64 %s10, 385
    br %ok1, .p2, .f11
.f11: ret 11

.p2:
    %cf1 = const.f32 1.5
    %cf2 = const.f32 0.5
    %mx = call @c_mix_args(1, 2.5, %cf1, 3, 4.0, %cf2, 2.0, 5)
    %ok2a = fcmp_ogt.f64 %mx, 99.499
    %ok2b = fcmp_olt.f64 %mx, 99.501
    %ok2 = and.i8 %ok2a, %ok2b
    br %ok2, .p3, .f12
.f12: ret 12

.p3:
    %in1 = alloca @S1
    %out1 = alloca @S1
    %p1 = field_ptr @S1, %in1, 0
    store.i8 41, %p1, align 1
    call @c_ret_s1(%out1, %in1)
    %q1 = field_ptr @S1, %out1, 0
    %r1 = load.i8 %q1, align 1
    %ok3 = cmp_eq.i8 %r1, 42
    br %ok3, .p4, .f13
.f13: ret 13

.p4:
    %in3 = alloca @S3
    %out3 = alloca @S3
    %i3_0 = field_ptr @S3, %in3, 0
    %i3_1 = field_ptr @S3, %in3, 1
    %i3_2 = field_ptr @S3, %in3, 2
    store.i8 10, %i3_0, align 1
    store.i8 20, %i3_1, align 1
    store.i8 30, %i3_2, align 1
    call @c_ret_s3(%out3, %in3)
    %o3_0 = field_ptr @S3, %out3, 0
    %o3_2 = field_ptr @S3, %out3, 2
    %r3a = load.i8 %o3_0, align 1
    %r3c = load.i8 %o3_2, align 1
    %ok4a = cmp_eq.i8 %r3a, 11
    %ok4c = cmp_eq.i8 %r3c, 33
    %ok4 = and.i8 %ok4a, %ok4c
    br %ok4, .p5, .f14
.f14: ret 14

.p5:
    %inf4 = alloca @SF4
    %outf4 = alloca @SF4
    %if4 = field_ptr @SF4, %inf4, 0
    store.f32 2.25, %if4, align 4
    call @c_ret_sf4(%outf4, 3, %inf4)
    %of4 = field_ptr @SF4, %outf4, 0
    %rf4 = load.f32 %of4, align 4
    %ok5a = fcmp_ogt.f32 %rf4, 5.249
    %ok5b = fcmp_olt.f32 %rf4, 5.251
    %ok5 = and.i8 %ok5a, %ok5b
    br %ok5, .p6, .f15
.f15: ret 15

.p6:
    %ind8 = alloca @SD8
    %outd8 = alloca @SD8
    %id8 = field_ptr @SD8, %ind8, 0
    store.f64 4.25, %id8, align 8
    call @c_ret_sd8(%outd8, %ind8)
    %od8 = field_ptr @SD8, %outd8, 0
    %rd8 = load.f64 %od8, align 8
    %ok6a = fcmp_ogt.f64 %rd8, 14.749
    %ok6b = fcmp_olt.f64 %rd8, 14.751
    %ok6 = and.i8 %ok6a, %ok6b
    br %ok6, .p7, .f16
.f16: ret 16

.p7:
    %inf8 = alloca @SF8
    %outf8 = alloca @SF8
    %if8_0 = field_ptr @SF8, %inf8, 0
    %if8_1 = field_ptr @SF8, %inf8, 1
    store.f32 1.5, %if8_0, align 4
    store.f32 2.5, %if8_1, align 4
    call @c_ret_sf8(%outf8, 2, %inf8, 10)
    %of8_0 = field_ptr @SF8, %outf8, 0
    %of8_1 = field_ptr @SF8, %outf8, 1
    %rf8a = load.f32 %of8_0, align 4
    %rf8b = load.f32 %of8_1, align 4
    %ok7a = fcmp_ogt.f32 %rf8a, 3.499
    %ok7b = fcmp_ogt.f32 %rf8b, 12.499
    %ok7 = and.i8 %ok7a, %ok7b
    br %ok7, .p8, .f17
.f17: ret 17

.p8:
    %in16 = alloca @S16
    %out16 = alloca @S16
    %i16_0 = field_ptr @S16, %in16, 0
    %i16_1 = field_ptr @S16, %in16, 1
    store.i64 1000, %i16_0, align 8
    store.i64 2000, %i16_1, align 8
    call @c_ret_s16(%out16, %in16)
    %o16_0 = field_ptr @S16, %out16, 0
    %o16_1 = field_ptr @S16, %out16, 1
    %r16a = load.i64 %o16_0, align 8
    %r16b = load.i64 %o16_1, align 8
    %ok8a = cmp_eq.i64 %r16a, 1100
    %ok8b = cmp_eq.i64 %r16b, 2200
    %ok8 = and.i8 %ok8a, %ok8b
    br %ok8, .p9, .f18
.f18: ret 18

.p9:
    %in24 = alloca @S24
    %out24 = alloca @S24
    %i24_0 = field_ptr @S24, %in24, 0
    %i24_1 = field_ptr @S24, %in24, 1
    %i24_2 = field_ptr @S24, %in24, 2
    store.i64 10, %i24_0, align 8
    store.i64 20, %i24_1, align 8
    store.i64 30, %i24_2, align 8
    call @c_ret_s24(%out24, %in24)
    %o24_0 = field_ptr @S24, %out24, 0
    %o24_2 = field_ptr @S24, %out24, 2
    %r24a = load.i64 %o24_0, align 8
    %r24c = load.i64 %o24_2, align 8
    %ok9a = cmp_eq.i64 %r24a, 11
    %ok9c = cmp_eq.i64 %r24c, 33
    %ok9 = and.i8 %ok9a, %ok9c
    br %ok9, .p10, .f19
.f19: ret 19

.p10:
    %vs1 = alloca @S1
    %pvs1 = field_ptr @S1, %vs1, 0
    store.i8 7, %pvs1, align 1
    %vs8 = alloca @S8
    %pvs8 = field_ptr @S8, %vs8, 0
    store.i64 50, %pvs8, align 8
    %vs16 = alloca @S16
    %pvs16_0 = field_ptr @S16, %vs16, 0
    %pvs16_1 = field_ptr @S16, %vs16, 1
    store.i64 100, %pvs16_0, align 8
    store.i64 200, %pvs16_1, align 8
    %vr = call @c_sum_va(1, 2: i32, 3.0: f64, %vs1: byval(@S1), %vs8: byval(@S8), %vs16: byval(@S16))
    %ok10 = cmp_eq.i64 %vr, 363
    br %ok10, .p11, .f20
.f20: ret 20

.p11:
    // PIR calling Clang SystemZ ELF __int128 functions
    %vhi  = shl.i128 7, 64 [mask]
    %v128 = or.i128 %vhi, 99
    %cr1  = call @c_ret_i128(%v128)
    %cr1l = trunc.i64 %cr1
    %cr1h1 = shr.i128 %cr1, 64 [mask]
    %cr1h = trunc.i64 %cr1h1
    %ok11a = cmp_eq.i64 %cr1l, 104
    %ok11b = cmp_eq.i64 %cr1h, 8
    %ok11  = and.i8 %ok11a, %ok11b
    br %ok11, .p12, .f31
.f31: ret 31

.p12:
    %ca4 = call @c_i128_after4(1, 2, 3, 4, %v128, 50)
    %ok12 = cmp_eq.i64 %ca4, 166
    br %ok12, .p13, .f32
.f32: ret 32

.p13:
    %c3g  = call @c_ret_i128_3gp(10, 20, 30, %v128)
    %c3gl = trunc.i64 %c3g
    %c3gh1 = shr.i128 %c3g, 64 [mask]
    %c3gh = trunc.i64 %c3gh1
    %ok13a = cmp_eq.i64 %c3gl, 159
    %ok13b = cmp_eq.i64 %c3gh, 7
    %ok13  = and.i8 %ok13a, %ok13b
    br %ok13, .p14, .f33
.f33: ret 33

.p14:
    %cstk = call @c_i128_stack(1, 2, 3, 4, 5, %v128, 50)
    %ok14 = cmp_eq.i64 %cstk, 171
    br %ok14, .p15, .f34
.f34: ret 34

.p15:
    %cva = call @c_va_i128(5, %v128: i128, 200: i64)
    %ok15 = cmp_eq.i64 %cva, 311
    br %ok15, .p16, .f35
.f35: ret 35

.p16:
    %si = alloca @SI128
    %sit = field_ptr @SI128, %si, 0
    %siv = field_ptr @SI128, %si, 1
    store.i8 9, %sit, align 1
    %svh = shl.i128 3, 64 [mask]
    %sv  = or.i128 %svh, 40
    store.i128 %sv, %siv, align 8
    %csi = call @c_si128_check(%si)
    %ok16 = cmp_eq.i64 %csi, 52
    br %ok16, .done, .f36
.f36: ret 36

.done:
    ret 0
}
