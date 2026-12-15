.target "thumbv6m-none-eabi"

.type @Small4, struct
    .field i8
    .field i16
.endtype
.type @Mid12, struct
    .field i32
    .field i32
    .field i32
.endtype
.type @PairD, struct
    .field f64
    .field f64
.endtype

.proc extern @c_mix_fp (%a: f32, %b: f64, %c: f32, %d: f64) : f64, cc "c", nounwind

.proc extern @c_make_mid12 (%out: retbuf(@Mid12), %x: i32, %y: i32, %z: i32) : void, cc "c", nounwind

.proc extern @c_sum_va (%tag: i32, ...) : i32, cc "c", nounwind

.proc export @pir_mix_fp (%a: f32, %b: f64, %c: f32, %d: f64) : f64, cc "c", nounwind
entry:
    %ad = fpext.f64 %a
    %cd = fpext.f64 %c
    %s1 = fadd.f64 %ad, %b
    %s2 = fadd.f64 %s1, %cd
    %s3 = fadd.f64 %s2, %d
    ret %s3
.endproc

.proc export @pir_make_small4 (%out: retbuf(@Small4), %a: i8, %b: i16) : void, cc "c", nounwind
entry:
    %p0 = field_ptr @Small4, %out, 0
    %p1 = field_ptr @Small4, %out, 1
    store.i8 %a, %p0, align 1
    store.i16 %b, %p1, align 2
    ret
.endproc

.proc export @pir_make_mid12 (%out: retbuf(@Mid12), %x: i32, %y: i32, %z: i32) : void, cc "c", nounwind
entry:
    %p0 = field_ptr @Mid12, %out, 0
    %p1 = field_ptr @Mid12, %out, 1
    %p2 = field_ptr @Mid12, %out, 2
    store.i32 %x, %p0, align 4
    store.i32 %y, %p1, align 4
    store.i32 %z, %p2, align 4
    ret
.endproc

.proc export @pir_eval_mid12 (%k0: i32, %k1: i32, %m: byval(@Mid12)) : i32, cc "c", nounwind
entry:
    %p0 = field_ptr @Mid12, %m, 0
    %p1 = field_ptr @Mid12, %m, 1
    %p2 = field_ptr @Mid12, %m, 2
    %a = load.i32 %p0, align 4
    %b = load.i32 %p1, align 4
    %c = load.i32 %p2, align 4
    %s0 = add.i32 %k0, %k1
    %s1 = add.i32 %a, %b
    %s2 = add.i32 %s0, %s1
    %r = add.i32 %s2, %c
    ret %r
.endproc

.proc export @pir_make_paird (%out: retbuf(@PairD), %x: f64, %y: f64) : void, cc "c", nounwind
entry:
    %p0 = field_ptr @PairD, %out, 0
    %p1 = field_ptr @PairD, %out, 1
    store.f64 %x, %p0, align 8
    store.f64 %y, %p1, align 8
    ret
.endproc

.proc export @pir_i64_align (%t: i32, %x: i64, %y: i64) : i64, cc "c", nounwind
entry:
    %t64 = zext.i64 %t
    %s1 = add.i64 %x, %y
    %r = add.i64 %s1, %t64
    ret %r
.endproc

.proc export @pir_run_checks () : i32, cc "c", nounwind
entry:
    %r1 = call @c_mix_fp(2.5, 3.25, 4.5, 5.75)
    %ok1 = fcmp_oeq.f64 %r1, 16.0
    br %ok1, t2, fail(10)
t2:
    %m = alloca @Mid12
    call @c_make_mid12(%m, 11, 22, 33)
    %p0 = field_ptr @Mid12, %m, 0
    %p1 = field_ptr @Mid12, %m, 1
    %p2 = field_ptr @Mid12, %m, 2
    %v0 = load.i32 %p0, align 4
    %v1 = load.i32 %p1, align 4
    %v2 = load.i32 %p2, align 4
    %s0 = add.i32 %v0, %v1
    %st = add.i32 %s0, %v2
    %ok2 = cmp_eq.i32 %st, 66
    br %ok2, t3, fail(11)
t3:
    %a = const.i32 10
    %d = const.f64 25.0
    %b = const.i64 30
    %c = const.i32 40
    %vr = call @c_sum_va(5, %a, %d, %b, %c)
    %ok3 = cmp_eq.i32 %vr, 110
    br %ok3, pass, fail(12)
pass:
    ret 0
fail (%code: i32):
    ret %code
.endproc
