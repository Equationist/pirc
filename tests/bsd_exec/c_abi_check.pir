target "x86_64-unknown-freebsd"

type @Pair8  = { i32, i32 }
type @Pair16 = { i64, i64 }
type @Big24  = { i64, i64, i64 }

extern func @c_mix6(%a: i64, %b: f64, %c: i64, %d: f64, %e: i64, %f: f64) -> i64 cc "c" [nounwind]
extern func @c_add_p8(%out: retbuf(@Pair8), %x: byval(@Pair8), %y: byval(@Pair8)) -> void cc "c" [nounwind]
extern func @c_add_p16(%out: retbuf(@Pair16), %x: byval(@Pair16), %y: byval(@Pair16)) -> void cc "c" [nounwind]
extern func @c_make_big(%out: retbuf(@Big24), %a: i64, %b: i64, %c: i64) -> void cc "c" [nounwind]
extern func @c_sum_big(%s: byval(@Big24)) -> i64 cc "c" [nounwind]
extern func @c_va_mix(%tag: i32, ...) -> i64 cc "c" [nounwind]

export func @pir_mix6(%a: i64, %b: f64, %c: i64, %d: f64, %e: i64, %f: f64) -> i64 cc "c" [nounwind] {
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

export func @pir_add_p8(%out: retbuf(@Pair8), %x: byval(@Pair8), %y: byval(@Pair8)) -> void cc "c" [nounwind] {
.entry:
    %xa = load.i32 %x, align 4
    %xbp = field_ptr @Pair8, %x, 1
    %xb = load.i32 %xbp, align 4
    %ya = load.i32 %y, align 4
    %ybp = field_ptr @Pair8, %y, 1
    %yb = load.i32 %ybp, align 4
    %ra = add.i32 %xa, %ya [wrap]
    %rb = add.i32 %xb, %yb [wrap]
    store.i32 %ra, %out, align 4
    %obp = field_ptr @Pair8, %out, 1
    store.i32 %rb, %obp, align 4
    ret
}

export func @pir_add_p16(%out: retbuf(@Pair16), %x: byval(@Pair16), %y: byval(@Pair16)) -> void cc "c" [nounwind] {
.entry:
    %xa = load.i64 %x, align 8
    %xbp = field_ptr @Pair16, %x, 1
    %xb = load.i64 %xbp, align 8
    %ya = load.i64 %y, align 8
    %ybp = field_ptr @Pair16, %y, 1
    %yb = load.i64 %ybp, align 8
    %ra = add.i64 %xa, %ya [wrap]
    %rb = add.i64 %xb, %yb [wrap]
    store.i64 %ra, %out, align 8
    %obp = field_ptr @Pair16, %out, 1
    store.i64 %rb, %obp, align 8
    ret
}

export func @pir_make_big(%out: retbuf(@Big24), %a: i64, %b: i64, %c: i64) -> void cc "c" [nounwind] {
.entry:
    %a1 = add.i64 %a, 1 [wrap]
    %b1 = add.i64 %b, 2 [wrap]
    %c1 = add.i64 %c, 3 [wrap]
    %p1 = field_ptr @Big24, %out, 1
    %p2 = field_ptr @Big24, %out, 2
    store.i64 %a1, %out, align 8
    store.i64 %b1, %p1, align 8
    store.i64 %c1, %p2, align 8
    ret
}

export func @pir_sum_big(%s: byval(@Big24)) -> i64 cc "c" [nounwind] {
.entry:
    %p1 = field_ptr @Big24, %s, 1
    %p2 = field_ptr @Big24, %s, 2
    %a  = load.i64 %s, align 8
    %b  = load.i64 %p1, align 8
    %c  = load.i64 %p2, align 8
    %b2 = mul.i64 %b, 2 [wrap]
    %c3 = mul.i64 %c, 3 [wrap]
    %t  = add.i64 %a, %b2 [wrap]
    %r  = add.i64 %t, %c3 [wrap]
    ret %r
}

export func @pir_va_mix(%tag: i32, ...) -> i64 cc "c" [nounwind] {
.entry:
    %ap = alloca va_list
    va_start %ap
    %a = va_arg.i64 %ap
    %b = va_arg.f64 %ap
    %c = va_arg.i64 %ap
    %d = va_arg.f64 %ap
    %e = va_arg.i64 %ap
    va_end %ap
    %bi = fptosi.i64 %b [sat]
    %di = fptosi.i64 %d [sat]
    %tx = sext.i64 %tag
    %s0 = add.i64 %tx, %a [wrap]
    %s1 = add.i64 %s0, %bi [wrap]
    %s2 = add.i64 %s1, %c [wrap]
    %s3 = add.i64 %s2, %di [wrap]
    %s4 = add.i64 %s3, %e [wrap]
    ret %s4
}

export func @pir_check_c_calls() -> i32 cc "c" [nounwind] {
.entry:
    %m = call @c_mix6(1, 2.0, 3, 4.0, 5, 6.0)
    %ok1 = cmp_eq.i64 %m, 21
    br %ok1, .c2, .f1

.c2:
    %sx = alloca @Pair8
    %sy = alloca @Pair8
    %so = alloca @Pair8
    store.i32 10, %sx, align 4
    %sx1 = field_ptr @Pair8, %sx, 1
    store.i32 20, %sx1, align 4
    store.i32 30, %sy, align 4
    %sy1 = field_ptr @Pair8, %sy, 1
    store.i32 40, %sy1, align 4
    call @c_add_p8(%so, %sx, %sy)
    %r0 = load.i32 %so, align 4
    %so1 = field_ptr @Pair8, %so, 1
    %r1 = load.i32 %so1, align 4
    %sum_s = add.i32 %r0, %r1 [wrap]
    %ok2 = cmp_eq.i32 %sum_s, 100
    br %ok2, .c3, .f2

.c3:
    %px = alloca @Pair16
    %py = alloca @Pair16
    %po = alloca @Pair16
    store.i64 100, %px, align 8
    %px1 = field_ptr @Pair16, %px, 1
    store.i64 200, %px1, align 8
    store.i64 300, %py, align 8
    %py1 = field_ptr @Pair16, %py, 1
    store.i64 400, %py1, align 8
    call @c_add_p16(%po, %px, %py)
    %pr0 = load.i64 %po, align 8
    %po1 = field_ptr @Pair16, %po, 1
    %pr1 = load.i64 %po1, align 8
    %psum = add.i64 %pr0, %pr1 [wrap]
    %ok3 = cmp_eq.i64 %psum, 1000
    br %ok3, .c4, .f3

.c4:
    %bo = alloca @Big24
    call @c_make_big(%bo, 10, 20, 30)
    %bs = call @c_sum_big(%bo)
    %ok4 = cmp_eq.i64 %bs, 154
    br %ok4, .c5, .f4

.c5:
    %va = call @c_va_mix(7, 10: i64, 20.0: f64, 30: i64, 40.0: f64, 50: i64)
    %ok5 = cmp_eq.i64 %va, 157
    br %ok5, .ok, .f5

.ok:
    ret 0
.f1:
    ret 1
.f2:
    ret 2
.f3:
    ret 3
.f4:
    ret 4
.f5:
    ret 5
}
