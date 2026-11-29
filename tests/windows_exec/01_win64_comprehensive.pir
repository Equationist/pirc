target "x86_64-pc-windows-msvc"

type @Big24 = { i64, i64, i64 }

func @leaf_mix(%a: i64, %b: f64, %c: i64, %d: f64, %e: i64, %f: f64) -> i64 [nounwind] {
.entry:
    %t0 = fptosi.i64 %b [sat]
    %t1 = fptosi.i64 %d [sat]
    %t2 = fptosi.i64 %f [sat]
    %s0 = add.i64 %a, %t0 [wrap]
    %s1 = add.i64 %s0, %c [wrap]
    %s2 = add.i64 %s1, %t1 [wrap]
    %s3 = add.i64 %s2, %e [wrap]
    %s4 = add.i64 %s3, %t2 [wrap]
    ret %s4
}

func @callee_saved_stress(%x: i64, %y: f64) -> i64 [nounwind] {
.entry:
    %a0 = add.i64 %x, 1 [wrap]
    %a1 = add.i64 %x, 2 [wrap]
    %a2 = add.i64 %x, 3 [wrap]
    %a3 = add.i64 %x, 4 [wrap]
    %a4 = add.i64 %x, 5 [wrap]
    %a5 = add.i64 %x, 6 [wrap]
    %f0 = fadd.f64 %y, 1.0
    %f1 = fadd.f64 %y, 2.0
    %f2 = fadd.f64 %y, 3.0
    %f3 = fadd.f64 %y, 4.0
    %f4 = fadd.f64 %y, 5.0
    %f5 = fadd.f64 %y, 6.0
    %f6 = fadd.f64 %y, 7.0
    %f7 = fadd.f64 %y, 8.0
    %r0 = call @leaf_mix(%a0, %f0, %a1, %f1, %a2, %f2)
    %r1 = call @leaf_mix(%a3, %f3, %a4, %f4, %a5, %f5)
    %s0 = add.i64 %r0, %r1 [wrap]
    %s1 = add.i64 %s0, %a0 [wrap]
    %s2 = add.i64 %s1, %a5 [wrap]
    %fs = fadd.f64 %f6, %f7
    %fi = fptosi.i64 %fs [sat]
    %res = add.i64 %s2, %fi [wrap]
    ret %res
}

func @big_stack_probe(%k: i32) -> i32 [nounwind] {
.entry:
    %buf = alloca.ptr 8192, align 16
    store.i32 %k, %buf, align 4
    %p1 = ptr_add.i64 %buf, 4096
    %k2 = add.i32 %k, 7 [wrap]
    store.i32 %k2, %p1, align 4
    %p2 = ptr_add.i64 %buf, 8188
    %k3 = add.i32 %k, 13 [wrap]
    store.i32 %k3, %p2, align 4
    %v0 = load.i32 %buf, align 4
    %v1 = load.i32 %p1, align 4
    %v2 = load.i32 %p2, align 4
    %t  = add.i32 %v0, %v1 [wrap]
    %r  = add.i32 %t, %v2 [wrap]
    ret %r
}

func @va_sum(%n: i32, ...) -> i64 cc "c" [nounwind] {
.entry:
    %ap = alloca va_list
    va_start %ap
    %i0 = va_arg.i32 %ap
    %d0 = va_arg.f64 %ap
    %i1 = va_arg.i64 %ap
    %d1 = va_arg.f64 %ap
    %i2 = va_arg.i64 %ap
    va_end %ap
    %a0 = sext.i64 %i0
    %a1 = fptosi.i64 %d0 [sat]
    %a2 = fptosi.i64 %d1 [sat]
    %s0 = add.i64 %a0, %a1 [wrap]
    %s1 = add.i64 %s0, %i1 [wrap]
    %s2 = add.i64 %s1, %a2 [wrap]
    %s3 = add.i64 %s2, %i2 [wrap]
    %nx = sext.i64 %n
    %res = add.i64 %s3, %nx [wrap]
    ret %res
}

func @simd_sum() -> i32 [nounwind] {
.entry:
    %va = splat.v4i32 10
    %vb = splat.v4i32 5
    %vc = add.v4i32 %va, %vb [wrap]
    %e0 = extract.v4i32 %vc, 0
    %e1 = extract.v4i32 %vc, 1
    %e2 = extract.v4i32 %vc, 2
    %e3 = extract.v4i32 %vc, 3
    %s0 = add.i32 %e0, %e1 [wrap]
    %s1 = add.i32 %e2, %e3 [wrap]
    %res = add.i32 %s0, %s1 [wrap]
    ret %res
}

func @i128_arith(%a: i64, %b: i64) -> i64 [nounwind] {
.entry:
    %x = zext.i128 %a
    %y = zext.i128 %b
    %p = mul.i128 %x, %y [wrap]
    %q = div_u.i128 %p, 7
    %r = trunc.i64 %q
    ret %r
}

func @make_big(%out: retbuf(@Big24), %a: i64, %b: i64, %c: i64) -> void cc "c" [nounwind] {
.entry:
    %p0 = field_ptr @Big24, %out, 0
    %p1 = field_ptr @Big24, %out, 1
    %p2 = field_ptr @Big24, %out, 2
    store.i64 %a, %p0, align 8
    store.i64 %b, %p1, align 8
    store.i64 %c, %p2, align 8
    ret
}

func @sum_big(%s: byval(@Big24)) -> i64 cc "c" [nounwind] {
.entry:
    %p0 = field_ptr @Big24, %s, 0
    %p1 = field_ptr @Big24, %s, 1
    %p2 = field_ptr @Big24, %s, 2
    %v0 = load.i64 %p0, align 8
    %v1 = load.i64 %p1, align 8
    %v2 = load.i64 %p2, align 8
    %t  = add.i64 %v0, %v1 [wrap]
    %r  = add.i64 %t, %v2 [wrap]
    ret %r
}

export func @main() -> i32 cc "c" [nounwind] {
.entry:
    %cs = call @callee_saved_stress(10, 2.0)
    %ok1 = cmp_eq.i64 %cs, 160
    br %ok1, .t2, .fail1

.t2:
    %bs = call @big_stack_probe(10)
    %ok2 = cmp_eq.i32 %bs, 50
    br %ok2, .t3, .fail2

.t3:
    %va = call @va_sum(5, 10: i32, 20.0: f64, 30: i64, 40.0: f64, 50: i64)
    %ok3 = cmp_eq.i64 %va, 155
    br %ok3, .t4, .fail3

.t4:
    %sv = call @simd_sum()
    %ok4 = cmp_eq.i32 %sv, 60
    br %ok4, .t5, .fail4

.t5:
    %d128 = call @i128_arith(1000000, 7000000)
    %ok5 = cmp_eq.i64 %d128, 1000000000000
    br %ok5, .t6, .fail5

.t6:
    %sb = alloca @Big24
    call @make_big(%sb, 100, 200, 300)
    %bsum = call @sum_big(%sb)
    %ok6 = cmp_eq.i64 %bsum, 600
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
