.target "x86_64-pc-windows-msvc"

.type @Small8, struct
    .field i32
    .field i32
.endtype
.type @Big24, struct
    .field i64
    .field i64
    .field i64
.endtype

.proc extern @c_mix6 (%a: i64, %b: f64, %c: i64, %d: f64, %e: i64, %f: f64) : i64, cc "c", nounwind

.proc extern @c_add_small (%out: retbuf(@Small8), %x: byval(@Small8), %y: byval(@Small8)) : void, cc "c", nounwind

.proc extern @c_make_big (%out: retbuf(@Big24), %a: i64, %b: i64, %c: i64) : void, cc "c", nounwind

.proc extern @c_sum_big (%s: byval(@Big24)) : i64, cc "c", nounwind

.proc extern @c_va_mix (%tag: i32, ...) : i64, cc "c", nounwind

.proc export @pir_mix6 (%a: i64, %b: f64, %c: i64, %d: f64, %e: i64, %f: f64) : i64, cc "c", nounwind
entry:
    %t0 = fptosi.i64 %b
    %t1 = fptosi.i64 %d
    %t2 = fptosi.i64 %f
    %s0 = add.i64 %a, %t0
    %s1 = add.i64 %s0, %c
    %s2 = add.i64 %s1, %t1
    %s3 = add.i64 %s2, %e
    %s4 = add.i64 %s3, %t2
    ret %s4
.endproc

.proc export @pir_add_small (%out: retbuf(@Small8), %x: byval(@Small8), %y: byval(@Small8)) : void, cc "c", nounwind
entry:
    %xa = load.i32 %x, align 4
    %xbp = field_ptr @Small8, %x, 1
    %xb = load.i32 %xbp, align 4
    %ya = load.i32 %y, align 4
    %ybp = field_ptr @Small8, %y, 1
    %yb = load.i32 %ybp, align 4
    %ra = add.i32 %xa, %ya
    %rb = add.i32 %xb, %yb
    store.i32 %ra, %out, align 4
    %obp = field_ptr @Small8, %out, 1
    store.i32 %rb, %obp, align 4
    ret
.endproc

.proc export @pir_make_big (%out: retbuf(@Big24), %a: i64, %b: i64, %c: i64) : void, cc "c", nounwind
entry:
    %a1 = add.i64 %a, 1
    %b1 = add.i64 %b, 2
    %c1 = add.i64 %c, 3
    %p1 = field_ptr @Big24, %out, 1
    %p2 = field_ptr @Big24, %out, 2
    store.i64 %a1, %out, align 8
    store.i64 %b1, %p1, align 8
    store.i64 %c1, %p2, align 8
    ret
.endproc

.proc export @pir_sum_big (%s: byval(@Big24)) : i64, cc "c", nounwind
entry:
    %p1 = field_ptr @Big24, %s, 1
    %p2 = field_ptr @Big24, %s, 2
    %a = load.i64 %s, align 8
    %b = load.i64 %p1, align 8
    %c = load.i64 %p2, align 8
    %b2 = mul.i64 %b, 2
    %c3 = mul.i64 %c, 3
    %t = add.i64 %a, %b2
    %r = add.i64 %t, %c3
    ret %r
.endproc

.proc export @pir_va_mix (%tag: i32, ...) : i64, cc "c", nounwind
entry:
    %ap = alloca va_list
    va_start %ap
    %a = va_arg.i64 %ap
    %b = va_arg.f64 %ap
    %c = va_arg.i64 %ap
    %d = va_arg.f64 %ap
    %e = va_arg.i64 %ap
    va_end %ap
    %bi = fptosi.i64 %b
    %di = fptosi.i64 %d
    %tx = sext.i64 %tag
    %s0 = add.i64 %tx, %a
    %s1 = add.i64 %s0, %bi
    %s2 = add.i64 %s1, %c
    %s3 = add.i64 %s2, %di
    %s4 = add.i64 %s3, %e
    ret %s4
.endproc

.proc export @pir_check_c_calls () : i32, cc "c", nounwind
entry:
    %m = call @c_mix6(1, 2.0, 3, 4.0, 5, 6.0)
    %ok1 = cmp_eq.i64 %m, 21
    br %ok1, c2, f1
c2:
    %sx = alloca @Small8
    %sy = alloca @Small8
    %so = alloca @Small8
    store.i32 10, %sx, align 4
    %sx1 = field_ptr @Small8, %sx, 1
    store.i32 20, %sx1, align 4
    store.i32 30, %sy, align 4
    %sy1 = field_ptr @Small8, %sy, 1
    store.i32 40, %sy1, align 4
    call @c_add_small(%so, %sx, %sy)
    %r0 = load.i32 %so, align 4
    %so1 = field_ptr @Small8, %so, 1
    %r1 = load.i32 %so1, align 4
    %sum_s = add.i32 %r0, %r1
    %ok2 = cmp_eq.i32 %sum_s, 100
    br %ok2, c3, f2
c3:
    %bo = alloca @Big24
    call @c_make_big(%bo, 10, 20, 30)
    %bs = call @c_sum_big(%bo)
    %ok3 = cmp_eq.i64 %bs, 154
    br %ok3, c4, f3
c4:
    %va = call @c_va_mix(7, 10: i64, 20.0: f64, 30: i64, 40.0: f64, 50: i64)
    %ok4 = cmp_eq.i64 %va, 157
    br %ok4, ok, f4
ok:
    ret 0
f1:
    ret 1
f2:
    ret 2
f3:
    ret 3
f4:
    ret 4
.endproc
