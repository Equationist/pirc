target "sparc-unknown-elf"

type @S1     = { i8 }
type @S4     = { i32 }
type @S8     = { i32, i32 }
type @MixCDI = { i8, f64, i32 }
type @Big24  = { i64, i64, i64 }

extern func @c_ret_f32(%a: f32, %b: f32) -> f32 cc "c" [nounwind]
extern func @c_ret_f64(%a: f64, %b: f64) -> f64 cc "c" [nounwind]
extern func @c_ret_i64(%a: i32, %b: i64, %d: f64) -> i64 cc "c" [nounwind]
extern func @c_sum8(%a: i32, %b: i32, %c: i32, %d: i32, %e: i32, %f: i32, %g: i32, %h: i32) -> i32 cc "c" [nounwind]
extern func @c_ret_s1(%out: retbuf(@S1), %in: byval(@S1)) -> void cc "c" [nounwind]
extern func @c_ret_s4(%out: retbuf(@S4), %in: byval(@S4)) -> void cc "c" [nounwind]
extern func @c_ret_s8(%out: retbuf(@S8), %in: byval(@S8)) -> void cc "c" [nounwind]
extern func @c_ret_mix(%out: retbuf(@MixCDI), %in: byval(@MixCDI)) -> void cc "c" [nounwind]
extern func @c_ret_big24(%out: retbuf(@Big24), %in: byval(@Big24)) -> void cc "c" [nounwind]
extern func @c_variadic_mix(%tag: i32, ...) -> i64 cc "c" [nounwind]
extern func @run_c_calls_pir() -> i32 cc "c" [nounwind]

// --- PIR functions exported to C ---

export func @pir_ret_f32(%a: f32, %b: f32) -> f32 cc "c" [nounwind] {
.entry:
    %t = fmul.f32 %a, 2.0
    %r = fadd.f32 %t, %b
    ret %r
}

export func @pir_ret_f64(%a: f64, %b: f64) -> f64 cc "c" [nounwind] {
.entry:
    %t = fmul.f64 %a, 3.0
    %r = fsub.f64 %t, %b
    ret %r
}

export func @pir_ret_i64(%a: i32, %b: i64, %d: f64) -> i64 cc "c" [nounwind] {
.entry:
    %a64 = sext.i64 %a
    %d64 = fptosi.i64 %d [sat]
    %s0  = add.i64 %a64, %b [wrap]
    %s1  = add.i64 %s0, %d64 [wrap]
    ret %s1
}

export func @pir_ret_mix(%out: retbuf(@MixCDI), %in: byval(@MixCDI)) -> void cc "c" [nounwind] {
.entry:
    %ft = field_ptr @MixCDI, %in, 0
    %fd = field_ptr @MixCDI, %in, 1
    %fk = field_ptr @MixCDI, %in, 2
    %t  = load.i8  %ft, align 1
    %d  = load.f64 %fd, align 8
    %k  = load.i32 %fk, align 4
    %t2 = add.i8  %t, 1 [wrap]
    %d2 = fmul.f64 %d, 2.5
    %k2 = add.i32 %k, 17 [wrap]
    %ot = field_ptr @MixCDI, %out, 0
    %od = field_ptr @MixCDI, %out, 1
    %ok = field_ptr @MixCDI, %out, 2
    store.i8  %t2, %ot, align 1
    store.f64 %d2, %od, align 8
    store.i32 %k2, %ok, align 4
    ret
}

export func @pir_ret_big24(%out: retbuf(@Big24), %in: byval(@Big24)) -> void cc "c" [nounwind] {
.entry:
    %f0 = field_ptr @Big24, %in, 0
    %f1 = field_ptr @Big24, %in, 1
    %f2 = field_ptr @Big24, %in, 2
    %a  = load.i64 %f0, align 8
    %b  = load.i64 %f1, align 8
    %c  = load.i64 %f2, align 8
    %o0 = field_ptr @Big24, %out, 0
    %o1 = field_ptr @Big24, %out, 1
    %o2 = field_ptr @Big24, %out, 2
    %r0 = add.i64 %a, %b [wrap]
    %r1 = add.i64 %b, %c [wrap]
    %r2 = add.i64 %a, %c [wrap]
    store.i64 %r0, %o0, align 8
    store.i64 %r1, %o1, align 8
    store.i64 %r2, %o2, align 8
    ret
}

export func @pir_variadic_sum(%tag: i32, ...) -> i64 cc "c" [nounwind] {
.entry:
    %ap = alloca va_list
    va_start %ap
    %v0 = va_arg.i32 %ap
    %v1 = va_arg.f64 %ap
    %v2 = va_arg.i64 %ap
    %v3 = va_arg.i32 %ap
    va_end %ap
    %t64 = sext.i64 %tag
    %i0  = sext.i64 %v0
    %i1  = fptosi.i64 %v1 [sat]
    %i3  = sext.i64 %v3
    %s0  = add.i64 %t64, %i0 [wrap]
    %s1  = add.i64 %s0, %i1 [wrap]
    %s2  = add.i64 %s1, %v2 [wrap]
    %s3  = add.i64 %s2, %i3 [wrap]
    ret %s3
}

export func @main() -> i32 cc "c" [nounwind] {
.entry:
    // 1. f32 & f64 in GP regs + %f0 return
    %rf = call @c_ret_f32(3.5, 4.0) // 11.0
    %rfi = fptosi.i32 %rf [sat]
    %rd = call @c_ret_f64(7.0, 5.0) // 16.0
    %rdi = fptosi.i32 %rd [sat]
    %ok1a = cmp_eq.i32 %rfi, 11
    %ok1b = cmp_eq.i32 %rdi, 16
    %ok1  = and.i8 %ok1a, %ok1b
    br %ok1, .t2, .fail(10)

.t2:
    // 2. i64 in %o0:%o1 + 8-arg overflow into [%sp+92..96]
    %ri = call @c_ret_i64(9, 6000000000, 11.0)
    %s8 = call @c_sum8(1, 2, 3, 4, 5, 6, 7, 8) // 1+4+9+16+25+36+49+64 = 204
    %ok2a = cmp_eq.i64 %ri, 6000000020
    %ok2b = cmp_eq.i32 %s8, 204
    %ok2  = and.i8 %ok2a, %ok2b
    br %ok2, .t3, .fail(11)

.t3:
    // 3. Small structs (1B, 4B, 8B) all use [%sp+64] sret + unimp + jmp %i7+12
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

    %ok3a = cmp_eq.i8  %v1, 33
    %ok3b = cmp_eq.i32 %v4, 38
    %ok3c = cmp_eq.i32 %v8a, 42
    %ok3d = cmp_eq.i32 %v8b, 18
    %ok3t1 = and.i8 %ok3a, %ok3b
    %ok3t2 = and.i8 %ok3c, %ok3d
    %ok3   = and.i8 %ok3t1, %ok3t2
    br %ok3, .t4, .fail(12)

.t4:
    // 4. MixCDI { i8, f64, i32 } (8-byte aligned f64 inside struct!)
    %mi = alloca @MixCDI
    %mo = alloca @MixCDI
    %m0 = field_ptr @MixCDI, %mi, 0
    %m1 = field_ptr @MixCDI, %mi, 1
    %m2 = field_ptr @MixCDI, %mi, 2
    store.i8 4, %m0, align 1
    store.f64 7.5, %m1, align 8
    store.i32 10, %m2, align 4
    call @c_ret_mix(%mo, %mi)
    %q0 = field_ptr @MixCDI, %mo, 0
    %q1 = field_ptr @MixCDI, %mo, 1
    %q2 = field_ptr @MixCDI, %mo, 2
    %vt = load.i8  %q0, align 1
    %vd = load.f64 %q1, align 8
    %vk = load.i32 %q2, align 4
    %vdi = fptosi.i32 %vd [sat]
    %ok4a = cmp_eq.i8  %vt, 5
    %ok4b = cmp_eq.i32 %vdi, 10
    %ok4c = cmp_eq.i32 %vk, 37
    %ok4t = and.i8 %ok4a, %ok4b
    %ok4  = and.i8 %ok4t, %ok4c
    br %ok4, .t5, .fail(13)

.t5:
    // 5. Big24
    %bi = alloca @Big24
    %bo = alloca @Big24
    %bi0 = field_ptr @Big24, %bi, 0
    %bi1 = field_ptr @Big24, %bi, 1
    %bi2 = field_ptr @Big24, %bi, 2
    store.i64 100, %bi0, align 8
    store.i64 200, %bi1, align 8
    store.i64 300, %bi2, align 8
    call @c_ret_big24(%bo, %bi)
    %bo0 = field_ptr @Big24, %bo, 0
    %bo1 = field_ptr @Big24, %bo, 1
    %bo2 = field_ptr @Big24, %bo, 2
    %bv0 = load.i64 %bo0, align 8
    %bv1 = load.i64 %bo1, align 8
    %bv2 = load.i64 %bo2, align 8
    %ok5a = cmp_eq.i64 %bv0, 101
    %ok5b = cmp_eq.i64 %bv1, 202
    %ok5c = cmp_eq.i64 %bv2, 303
    %ok5t = and.i8 %ok5a, %ok5b
    %ok5  = and.i8 %ok5t, %ok5c
    br %ok5, .t6, .fail(14)

.t6:
    // 6. Variadic PIR -> C spanning %i0..%i5 home + stack overflow
    %vr = call @c_variadic_mix(1, 10: i32, 20.0: f64, 3000000000: i64, 40.0: f32, 55: i32)
    // 1 + 10 + 20 + 3000000000 + 40 + 55 = 3000000126
    %ok6 = cmp_eq.i64 %vr, 3000000126
    br %ok6, .t7, .fail(15)

.t7:
    // 7. Reverse direction: C -> PIR
    %cr = call @run_c_calls_pir()
    ret %cr

.fail(%code: i32):
    ret %code
}
