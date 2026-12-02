target "sparc64-unknown-elf"

type @S1    = { i8 }
type @S4    = { i32 }
type @S8    = { i32, i32 }
type @S16   = { i64, i64 }
type @F8    = { f32, f32 }
type @D16   = { f64, f64 }
type @Mix24 = { i8, f64, i32 }
type @S32   = { i64, i64, i64, i64 }
type @S40   = { i64, i64, i64, i64, i64 }
type @MixIF = { i32, f32 }
type @MixFI = { f32, i32 }
type @MixFD = { f32, f64 }
type @F1    = { f32 }

extern func @c_mix9(%a: i32, %b: f32, %c: f64, %d: i32, %e: f32, %f: f64, %g: i32, %h: f32, %i: f64) -> f32 cc "c" nounwind
extern func @c_ret_s1(%out: retbuf(@S1), %in: byval(@S1)) -> void cc "c" nounwind
extern func @c_ret_s4(%out: retbuf(@S4), %in: byval(@S4)) -> void cc "c" nounwind
extern func @c_ret_s8(%out: retbuf(@S8), %in: byval(@S8)) -> void cc "c" nounwind
extern func @c_ret_s16(%out: retbuf(@S16), %in: byval(@S16)) -> void cc "c" nounwind
extern func @c_ret_f8(%out: retbuf(@F8), %in: byval(@F8)) -> void cc "c" nounwind
extern func @c_ret_d16(%out: retbuf(@D16), %in: byval(@D16)) -> void cc "c" nounwind
extern func @c_ret_mix24(%out: retbuf(@Mix24), %in: byval(@Mix24)) -> void cc "c" nounwind
extern func @c_ret_s32(%out: retbuf(@S32), %in: byval(@S32)) -> void cc "c" nounwind
extern func @c_ret_s40(%out: retbuf(@S40), %in: byval(@S40)) -> void cc "c" nounwind
extern func @c_ret_mixif(%out: retbuf(@MixIF), %in: byval(@MixIF)) -> void cc "c" nounwind
extern func @c_ret_mixfi(%out: retbuf(@MixFI), %in: byval(@MixFI)) -> void cc "c" nounwind
extern func @c_ret_mixfd(%out: retbuf(@MixFD), %in: byval(@MixFD)) -> void cc "c" nounwind
extern func @c_ret_f1(%out: retbuf(@F1), %in: byval(@F1)) -> void cc "c" nounwind
extern func @c_ret_mixif_slot6(%out: retbuf(@MixIF), %a: i64, %b: i64, %c: i64, %d: i64, %e: i64, %f: i64, %in: byval(@MixIF)) -> void cc "c" nounwind
extern func @c_variadic_mix(%tag: i32, ...) -> i64 cc "c" nounwind
extern func @run_c_calls_pir() -> i32 cc "c" nounwind

// --- PIR functions exported to C ---

export func @pir_mix9(%a: i32, %b: f32, %c: f64, %d: i32, %e: f32, %f: f64, %g: i32, %h: f32, %i: f64) -> f32 cc "c" nounwind {
.entry:
    %af = sitofp.f32 %a
    %df = sitofp.f32 %d
    %gf = sitofp.f32 %g
    %cf = fptrunc.f32 %c
    %ff = fptrunc.f32 %f
    %if = fptrunc.f32 %i
    %s0 = fadd.f32 %af, %b
    %s1 = fadd.f32 %s0, %cf
    %s2 = fadd.f32 %s1, %df
    %s3 = fadd.f32 %s2, %e
    %s4 = fadd.f32 %s3, %ff
    %s5 = fadd.f32 %s4, %gf
    %s6 = fadd.f32 %s5, %h
    %s7 = fadd.f32 %s6, %if
    ret %s7
}

export func @pir_ret_s1(%out: retbuf(@S1), %in: byval(@S1)) -> void cc "c" nounwind {
.entry:
    %pi = field_ptr @S1, %in, 0
    %po = field_ptr @S1, %out, 0
    %v  = load.i8 %pi, align 1
    %r  = add.i8 %v, 13 [wrap]
    store.i8 %r, %po, align 1
    ret
}

export func @pir_ret_f8(%out: retbuf(@F8), %in: byval(@F8)) -> void cc "c" nounwind {
.entry:
    %p0 = field_ptr @F8, %in, 0
    %p1 = field_ptr @F8, %in, 1
    %a  = load.f32 %p0, align 4
    %b  = load.f32 %p1, align 4
    %q0 = field_ptr @F8, %out, 0
    %q1 = field_ptr @F8, %out, 1
    %r0 = fadd.f32 %a, %b
    %r1 = fsub.f32 %a, %b
    store.f32 %r0, %q0, align 4
    store.f32 %r1, %q1, align 4
    ret
}

export func @pir_ret_mix24(%out: retbuf(@Mix24), %in: byval(@Mix24)) -> void cc "c" nounwind {
.entry:
    %ft = field_ptr @Mix24, %in, 0
    %fd = field_ptr @Mix24, %in, 1
    %fk = field_ptr @Mix24, %in, 2
    %t  = load.i8  %ft, align 1
    %d  = load.f64 %fd, align 8
    %k  = load.i32 %fk, align 4
    %t2 = add.i8  %t, 1 [wrap]
    %d2 = fmul.f64 %d, 2.5
    %k2 = add.i32 %k, 17 [wrap]
    %ot = field_ptr @Mix24, %out, 0
    %od = field_ptr @Mix24, %out, 1
    %ok = field_ptr @Mix24, %out, 2
    store.i8  %t2, %ot, align 1
    store.f64 %d2, %od, align 8
    store.i32 %k2, %ok, align 4
    ret
}

export func @pir_ret_s32(%out: retbuf(@S32), %in: byval(@S32)) -> void cc "c" nounwind {
.entry:
    %i0 = field_ptr @S32, %in, 0
    %i1 = field_ptr @S32, %in, 1
    %i2 = field_ptr @S32, %in, 2
    %i3 = field_ptr @S32, %in, 3
    %a  = load.i64 %i0, align 8
    %b  = load.i64 %i1, align 8
    %c  = load.i64 %i2, align 8
    %d  = load.i64 %i3, align 8
    %o0 = field_ptr @S32, %out, 0
    %o1 = field_ptr @S32, %out, 1
    %o2 = field_ptr @S32, %out, 2
    %o3 = field_ptr @S32, %out, 3
    %r0 = add.i64 %a, 1 [wrap]
    %r1 = add.i64 %b, 2 [wrap]
    %r2 = add.i64 %c, 3 [wrap]
    %r3 = add.i64 %d, 4 [wrap]
    store.i64 %r0, %o0, align 8
    store.i64 %r1, %o1, align 8
    store.i64 %r2, %o2, align 8
    store.i64 %r3, %o3, align 8
    ret
}

export func @pir_ret_s40(%out: retbuf(@S40), %in: byval(@S40)) -> void cc "c" nounwind {
.entry:
    %i0 = field_ptr @S40, %in, 0
    %i1 = field_ptr @S40, %in, 1
    %i2 = field_ptr @S40, %in, 2
    %i3 = field_ptr @S40, %in, 3
    %i4 = field_ptr @S40, %in, 4
    %a  = load.i64 %i0, align 8
    %b  = load.i64 %i1, align 8
    %c  = load.i64 %i2, align 8
    %d  = load.i64 %i3, align 8
    %e  = load.i64 %i4, align 8
    %o0 = field_ptr @S40, %out, 0
    %o1 = field_ptr @S40, %out, 1
    %o2 = field_ptr @S40, %out, 2
    %o3 = field_ptr @S40, %out, 3
    %o4 = field_ptr @S40, %out, 4
    %r0 = add.i64 %a, 10 [wrap]
    %r1 = add.i64 %b, 20 [wrap]
    %r2 = add.i64 %c, 30 [wrap]
    %r3 = add.i64 %d, 40 [wrap]
    %r4 = add.i64 %e, 50 [wrap]
    store.i64 %r0, %o0, align 8
    store.i64 %r1, %o1, align 8
    store.i64 %r2, %o2, align 8
    store.i64 %r3, %o3, align 8
    store.i64 %r4, %o4, align 8
    ret
}

export func @pir_ret_mixif(%out: retbuf(@MixIF), %in: byval(@MixIF)) -> void cc "c" nounwind {
.entry:
    %p0 = field_ptr @MixIF, %in, 0
    %p1 = field_ptr @MixIF, %in, 1
    %v0 = load.i32 %p0, align 4
    %v1 = load.f32 %p1, align 4
    %r0 = add.i32 %v0, 7 [wrap]
    %r1 = fadd.f32 %v1, 1.5
    %o0 = field_ptr @MixIF, %out, 0
    %o1 = field_ptr @MixIF, %out, 1
    store.i32 %r0, %o0, align 4
    store.f32 %r1, %o1, align 4
    ret
}

export func @pir_ret_mixfi(%out: retbuf(@MixFI), %in: byval(@MixFI)) -> void cc "c" nounwind {
.entry:
    %p0 = field_ptr @MixFI, %in, 0
    %p1 = field_ptr @MixFI, %in, 1
    %v0 = load.f32 %p0, align 4
    %v1 = load.i32 %p1, align 4
    %r0 = fadd.f32 %v0, 2.5
    %r1 = sub.i32 %v1, 9 [wrap]
    %o0 = field_ptr @MixFI, %out, 0
    %o1 = field_ptr @MixFI, %out, 1
    store.f32 %r0, %o0, align 4
    store.i32 %r1, %o1, align 4
    ret
}

export func @pir_ret_mixfd(%out: retbuf(@MixFD), %in: byval(@MixFD)) -> void cc "c" nounwind {
.entry:
    %p0 = field_ptr @MixFD, %in, 0
    %p1 = field_ptr @MixFD, %in, 1
    %v0 = load.f32 %p0, align 4
    %v1 = load.f64 %p1, align 8
    %r0 = fadd.f32 %v0, 1.5
    %r1 = fadd.f64 %v1, 2.5
    %o0 = field_ptr @MixFD, %out, 0
    %o1 = field_ptr @MixFD, %out, 1
    store.f32 %r0, %o0, align 4
    store.f64 %r1, %o1, align 8
    ret
}

export func @pir_ret_f1(%out: retbuf(@F1), %in: byval(@F1)) -> void cc "c" nounwind {
.entry:
    %p0 = field_ptr @F1, %in, 0
    %v0 = load.f32 %p0, align 4
    %r0 = fadd.f32 %v0, 3.0
    %o0 = field_ptr @F1, %out, 0
    store.f32 %r0, %o0, align 4
    ret
}

export func @pir_ret_mixif_slot6(%out: retbuf(@MixIF), %a: i64, %b: i64, %c: i64, %d: i64, %e: i64, %f: i64, %in: byval(@MixIF)) -> void cc "c" nounwind {
.entry:
    %s0 = add.i64 %a, %b [wrap]
    %s1 = add.i64 %c, %d [wrap]
    %s2 = add.i64 %e, %f [wrap]
    %s3 = add.i64 %s0, %s1 [wrap]
    %s4 = add.i64 %s3, %s2 [wrap]
    %s32 = trunc.i32 %s4
    %p0 = field_ptr @MixIF, %in, 0
    %p1 = field_ptr @MixIF, %in, 1
    %v0 = load.i32 %p0, align 4
    %v1 = load.f32 %p1, align 4
    %r0 = add.i32 %v0, %s32 [wrap]
    %r1 = fadd.f32 %v1, 0.5
    %o0 = field_ptr @MixIF, %out, 0
    %o1 = field_ptr @MixIF, %out, 1
    store.i32 %r0, %o0, align 4
    store.f32 %r1, %o1, align 4
    ret
}

export func @pir_variadic_sum(%tag: i32, ...) -> i64 cc "c" nounwind {
.entry:
    %ap = alloca va_list
    va_start %ap
    %v0 = va_arg.i32 %ap
    %v1 = va_arg.f64 %ap
    %v2 = va_arg.i64 %ap
    %v3 = va_arg.i32 %ap
    %v4 = va_arg.i64 %ap
    %v5 = va_arg.i32 %ap
    va_end %ap
    %t64 = sext.i64 %tag
    %i0  = sext.i64 %v0
    %i1  = fptosi.i64 %v1 [sat]
    %i3  = sext.i64 %v3
    %i5  = sext.i64 %v5
    %s0  = add.i64 %t64, %i0 [wrap]
    %s1  = add.i64 %s0, %i1 [wrap]
    %s2  = add.i64 %s1, %v2 [wrap]
    %s3  = add.i64 %s2, %i3 [wrap]
    %s4  = add.i64 %s3, %v4 [wrap]
    %s5  = add.i64 %s4, %i5 [wrap]
    ret %s5
}

export func @main() -> i32 cc "c" nounwind {
.entry:
    // 1. 9 mixed int/float/double args (slot-indexed FP regs + stack slot 6)
    %m9 = call @c_mix9(1, 2.0: f32, 3.0: f64, 4, 5.0: f32, 6.0: f64, 7, 8.0: f32, 9.0: f64)
    %m9i = fptosi.i32 %m9 [sat]
    %ok1 = cmp_eq.i32 %m9i, 45
    br %ok1, .t2, .fail(10)

.t2:
    // 2. Small left-justified GP structs (S1, S4, S8, S16)
    %s1i = alloca @S1
    %s1o = alloca @S1
    %p1i = field_ptr @S1, %s1i, 0
    store.i8 20, %p1i, align 1
    call @c_ret_s1(%s1o, %s1i)
    %p1o = field_ptr @S1, %s1o, 0
    %v1  = load.i8 %p1o, align 1

    %s4i = alloca @S4
    %s4o = alloca @S4
    %p4i = field_ptr @S4, %s4i, 0
    store.i32 7, %p4i, align 4
    call @c_ret_s4(%s4o, %s4i)
    %p4o = field_ptr @S4, %s4o, 0
    %v4  = load.i32 %p4o, align 4

    %s8i = alloca @S8
    %s8o = alloca @S8
    %p8a = field_ptr @S8, %s8i, 0
    %p8b = field_ptr @S8, %s8i, 1
    store.i32 30, %p8a, align 4
    store.i32 12, %p8b, align 4
    call @c_ret_s8(%s8o, %s8i)
    %q8a = field_ptr @S8, %s8o, 0
    %q8b = field_ptr @S8, %s8o, 1
    %v8a = load.i32 %q8a, align 4
    %v8b = load.i32 %q8b, align 4

    %s16i = alloca @S16
    %s16o = alloca @S16
    %p16a = field_ptr @S16, %s16i, 0
    %p16b = field_ptr @S16, %s16i, 1
    store.i64 50, %p16a, align 8
    store.i64 20, %p16b, align 8
    call @c_ret_s16(%s16o, %s16i)
    %q16a = field_ptr @S16, %s16o, 0
    %q16b = field_ptr @S16, %s16o, 1
    %v16a = load.i64 %q16a, align 8
    %v16b = load.i64 %q16b, align 8

    %ok2a = cmp_eq.i8  %v1, 33
    %ok2b = cmp_eq.i32 %v4, 38
    %ok2c = cmp_eq.i32 %v8a, 42
    %ok2d = cmp_eq.i32 %v8b, 18
    %ok2e = cmp_eq.i64 %v16a, 70
    %ok2f = cmp_eq.i64 %v16b, 80
    %t2a  = and.i8 %ok2a, %ok2b
    %t2b  = and.i8 %ok2c, %ok2d
    %t2c  = and.i8 %ok2e, %ok2f
    %t2d  = and.i8 %t2a, %t2b
    %ok2  = and.i8 %t2d, %t2c
    br %ok2, .t3, .fail(11)

.t3:
    // 3. FP structs F8 {f32,f32} and D16 {f64,f64}
    %f8i = alloca @F8
    %f8o = alloca @F8
    %pf0 = field_ptr @F8, %f8i, 0
    %pf1 = field_ptr @F8, %f8i, 1
    store.f32 10.0, %pf0, align 4
    store.f32 4.0,  %pf1, align 4
    call @c_ret_f8(%f8o, %f8i)
    %qf0 = field_ptr @F8, %f8o, 0
    %qf1 = field_ptr @F8, %f8o, 1
    %vf0 = load.f32 %qf0, align 4
    %vf1 = load.f32 %qf1, align 4
    %if0 = fptosi.i32 %vf0 [sat]
    %if1 = fptosi.i32 %vf1 [sat]

    %d16i = alloca @D16
    %d16o = alloca @D16
    %pd0  = field_ptr @D16, %d16i, 0
    %pd1  = field_ptr @D16, %d16i, 1
    store.f64 6.0, %pd0, align 8
    store.f64 4.5, %pd1, align 8
    call @c_ret_d16(%d16o, %d16i)
    %qd0 = field_ptr @D16, %d16o, 0
    %qd1 = field_ptr @D16, %d16o, 1
    %vd0 = load.f64 %qd0, align 8
    %vd1 = load.f64 %qd1, align 8
    %id0 = fptosi.i32 %vd0 [sat]
    %id1 = fptosi.i32 %vd1 [sat]

    %ok3a = cmp_eq.i32 %if0, 14
    %ok3b = cmp_eq.i32 %if1, 6
    %ok3c = cmp_eq.i32 %id0, 12
    %ok3d = cmp_eq.i32 %id1, 8
    %t3a  = and.i8 %ok3a, %ok3b
    %t3b  = and.i8 %ok3c, %ok3d
    %ok3  = and.i8 %t3a, %t3b
    br %ok3, .t4, .fail(12)

.t4:
    // 4. Mix24 (passed by hidden ptr, returned in %o0, %f2, %o2!)
    %mi = alloca @Mix24
    %mo = alloca @Mix24
    %m0 = field_ptr @Mix24, %mi, 0
    %m1 = field_ptr @Mix24, %mi, 1
    %m2 = field_ptr @Mix24, %mi, 2
    store.i8  4,   %m0, align 1
    store.f64 7.5, %m1, align 8
    store.i32 10,  %m2, align 4
    call @c_ret_mix24(%mo, %mi)
    %q0  = field_ptr @Mix24, %mo, 0
    %q1  = field_ptr @Mix24, %mo, 1
    %q2  = field_ptr @Mix24, %mo, 2
    %vt  = load.i8  %q0, align 1
    %vd  = load.f64 %q1, align 8
    %vk  = load.i32 %q2, align 4
    %vdi = fptosi.i32 %vd [sat]
    %ok4a = cmp_eq.i8  %vt, 5
    %ok4b = cmp_eq.i32 %vdi, 10
    %ok4c = cmp_eq.i32 %vk, 37
    %ok4t = and.i8 %ok4a, %ok4b
    %ok4  = and.i8 %ok4t, %ok4c
    br %ok4, .t5, .fail(13)

.t5:
    // 5. S32 (returned in %o0..%o3) + S40 (hidden sret %o0)
    %s32i = alloca @S32
    %s32o = alloca @S32
    %a0 = field_ptr @S32, %s32i, 0
    %a1 = field_ptr @S32, %s32i, 1
    %a2 = field_ptr @S32, %s32i, 2
    %a3 = field_ptr @S32, %s32i, 3
    store.i64 10, %a0, align 8
    store.i64 20, %a1, align 8
    store.i64 30, %a2, align 8
    store.i64 40, %a3, align 8
    call @c_ret_s32(%s32o, %s32i)
    %b0 = field_ptr @S32, %s32o, 0
    %b3 = field_ptr @S32, %s32o, 3
    %r0 = load.i64 %b0, align 8
    %r3 = load.i64 %b3, align 8

    %s40i = alloca @S40
    %s40o = alloca @S40
    %c0 = field_ptr @S40, %s40i, 0
    %c1 = field_ptr @S40, %s40i, 1
    %c2 = field_ptr @S40, %s40i, 2
    %c3 = field_ptr @S40, %s40i, 3
    %c4 = field_ptr @S40, %s40i, 4
    store.i64 1, %c0, align 8
    store.i64 2, %c1, align 8
    store.i64 3, %c2, align 8
    store.i64 4, %c3, align 8
    store.i64 5, %c4, align 8
    call @c_ret_s40(%s40o, %s40i)
    %d0 = field_ptr @S40, %s40o, 0
    %d4 = field_ptr @S40, %s40o, 4
    %w0 = load.i64 %d0, align 8
    %w4 = load.i64 %d4, align 8

    %ok5a = cmp_eq.i64 %r0, 11
    %ok5b = cmp_eq.i64 %r3, 44
    %ok5c = cmp_eq.i64 %w0, 11
    %ok5d = cmp_eq.i64 %w4, 55
    %t5a  = and.i8 %ok5a, %ok5b
    %t5b  = and.i8 %ok5c, %ok5d
    %ok5  = and.i8 %t5a, %t5b
    br %ok5, .t6, .fail(14)

.t6:
    // 6. Variadic PIR -> C spanning %i0..%i5 home + stack overflow
    %vr = call @c_variadic_mix(1, 10: i32, 20.0: f64, 3000000000: i64, 40.0: f32, 50: i64, 60: i32)
    // 1 + 10 + 20 + 3000000000 + 40 + 50 + 60 = 3000000181
    %ok6 = cmp_eq.i64 %vr, 3000000181
    br %ok6, .t7, .fail(15)

.t7:
    // 7. Mixed GP+FP structs (MixIF, MixFI, MixFD, F1, slot-6 MixIF) PIR -> C
    %ifi = alloca @MixIF
    %ifo = alloca @MixIF
    %pif0 = field_ptr @MixIF, %ifi, 0
    %pif1 = field_ptr @MixIF, %ifi, 1
    store.i32 -10, %pif0, align 4
    store.f32 2.5, %pif1, align 4
    call @c_ret_mixif(%ifo, %ifi)
    %qif0 = field_ptr @MixIF, %ifo, 0
    %qif1 = field_ptr @MixIF, %ifo, 1
    %vif0 = load.i32 %qif0, align 4
    %vif1 = load.f32 %qif1, align 4
    %ok7a = cmp_eq.i32 %vif0, -3
    %ok7b = fcmp_oeq.f32 %vif1, 4.0

    %fii = alloca @MixFI
    %fio = alloca @MixFI
    %pfi0 = field_ptr @MixFI, %fii, 0
    %pfi1 = field_ptr @MixFI, %fii, 1
    store.f32 1.5, %pfi0, align 4
    store.i32 20,  %pfi1, align 4
    call @c_ret_mixfi(%fio, %fii)
    %qfi0 = field_ptr @MixFI, %fio, 0
    %qfi1 = field_ptr @MixFI, %fio, 1
    %vfi0 = load.f32 %qfi0, align 4
    %vfi1 = load.i32 %qfi1, align 4
    %ok7c = fcmp_oeq.f32 %vfi0, 4.0
    %ok7d = cmp_eq.i32 %vfi1, 11

    %fdi = alloca @MixFD
    %fdo = alloca @MixFD
    %pfd0 = field_ptr @MixFD, %fdi, 0
    %pfd1 = field_ptr @MixFD, %fdi, 1
    store.f32 2.5,  %pfd0, align 4
    store.f64 10.5, %pfd1, align 8
    call @c_ret_mixfd(%fdo, %fdi)
    %qfd0 = field_ptr @MixFD, %fdo, 0
    %qfd1 = field_ptr @MixFD, %fdo, 1
    %vfd0 = load.f32 %qfd0, align 4
    %vfd1 = load.f64 %qfd1, align 8
    %ok7e = fcmp_oeq.f32 %vfd0, 4.0
    %ok7f = fcmp_oeq.f64 %vfd1, 13.0

    %f1i = alloca @F1
    %f1o = alloca @F1
    %pf10 = field_ptr @F1, %f1i, 0
    store.f32 4.5, %pf10, align 4
    call @c_ret_f1(%f1o, %f1i)
    %qf10 = field_ptr @F1, %f1o, 0
    %vf10 = load.f32 %qf10, align 4
    %ok7g = fcmp_oeq.f32 %vf10, 7.5

    store.i32 100, %pif0, align 4
    store.f32 3.5, %pif1, align 4
    call @c_ret_mixif_slot6(%ifo, 1, 2, 3, 4, 5, 6, %ifi)
    %vs60 = load.i32 %qif0, align 4
    %vs61 = load.f32 %qif1, align 4
    %ok7h = cmp_eq.i32 %vs60, 121
    %ok7i = fcmp_oeq.f32 %vs61, 4.0

    %k0 = and.i8 %ok7a, %ok7b
    %k1 = and.i8 %ok7c, %ok7d
    %k2 = and.i8 %ok7e, %ok7f
    %k3 = and.i8 %ok7g, %ok7h
    %k4 = and.i8 %k0, %k1
    %k5 = and.i8 %k2, %k3
    %k6 = and.i8 %k4, %k5
    %ok7 = and.i8 %k6, %ok7i
    br %ok7, .t8, .fail(16)

.t8:
    // 8. Reverse direction: C -> PIR
    %cr = call @run_c_calls_pir()
    ret %cr

.fail(%code: i32):
    ret %code
}
