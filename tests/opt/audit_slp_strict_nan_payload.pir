; OPT_LEVEL: -O2
; EXPECT_RET: 0
; Regression: slp_vec.c must not treat non-[fast] fadd/fmul as commutative,
; because swapping operands of strict IEEE-754 fadd.f64 changes NaN payload
; selection when both inputs are distinct quiet NaNs.
.target "aarch64-apple-darwin"

.proc @scalar_fadd (%a: f64, %b: f64) : i64, cc "c", nounwind, noinline
entry:
    %s = fadd.f64 %a, %b
    %bits = bitcast.i64 %s
    ret %bits
.endproc

.proc @pair_fadd (%dst: ptr, %a: f64, %b: f64) : void, cc "c", nounwind, noinline
entry:
    %s0 = fadd.f64 %a, %b
    %s1 = fadd.f64 %b, %a
    store.f64 %s0, %dst, align 8
    %d1 = ptr_add.i64 %dst, 8
    store.f64 %s1, %d1, align 8
    ret
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %buf = alloca.ptr 16, align 8
    %na = const.f64 f64:0x7ff8000000000011
    %nb = const.f64 f64:0x7ff8000000000022
    %ref0 = call @scalar_fadd(%na, %nb)
    %ref1 = call @scalar_fadd(%nb, %na)
    call @pair_fadd(%buf, %na, %nb)
    %got0 = load.i64 %buf, align 8
    %p1 = ptr_add.i64 %buf, 8
    %got1 = load.i64 %p1, align 8
    %ok0 = cmp_eq.i64 %got0, %ref0
    %ok1 = cmp_eq.i64 %got1, %ref1
    %ok = and.i8 %ok0, %ok1
    %z = zext.i32 %ok
    %ret = sub.i32 1, %z
    ret %ret
.endproc
