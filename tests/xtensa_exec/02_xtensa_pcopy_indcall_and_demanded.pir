; Regression test for BE32-01 (Xtensa indirect call pcopy cycle clobbering target)
; and BE32-02 (19-block demanded-bits chain exceeding 16-iteration cap).

.sig @binop (%x: i32, %y: i32) : i32, cc "c"

.proc @sub_fn (%x: i32, %y: i32) : i32, cc "c", nounwind, noinline
entry:
    %r = sub.i32 %x, %y
    ret %r
.endproc

.proc @swap_indcall (%a: i32, %b: i32, %fp: ptr) : i32, cc "c", nounwind, noinline
entry:
    %r = call_indirect @binop, %fp(%b, %a)
    ret %r
.endproc

.proc @get_one () : i32, cc "c", nounwind, noinline
entry:
    ret 1
.endproc

.proc @get_byte () : i32, cc "c", nounwind, noinline
entry:
    ret 255
.endproc

.proc @chain_fwd (%c: i32, %raw: i32) : i32, cc "c", nounwind, noinline
b0:
    %t = trunc.i8 %raw
    %x = sext.i32 %t
    %k0 = cmp_ne.i32 %c, 0
    br %k0, b1(%x), dead
b1 (%p1: i32):
    %k1 = cmp_ne.i32 %c, 0
    br %k1, b2(%p1), dead
b2 (%p2: i32):
    %k2 = cmp_ne.i32 %c, 0
    br %k2, b3(%p2), dead
b3 (%p3: i32):
    %k3 = cmp_ne.i32 %c, 0
    br %k3, b4(%p3), dead
b4 (%p4: i32):
    %k4 = cmp_ne.i32 %c, 0
    br %k4, b5(%p4), dead
b5 (%p5: i32):
    %k5 = cmp_ne.i32 %c, 0
    br %k5, b6(%p5), dead
b6 (%p6: i32):
    %k6 = cmp_ne.i32 %c, 0
    br %k6, b7(%p6), dead
b7 (%p7: i32):
    %k7 = cmp_ne.i32 %c, 0
    br %k7, b8(%p7), dead
b8 (%p8: i32):
    %k8 = cmp_ne.i32 %c, 0
    br %k8, b9(%p8), dead
b9 (%p9: i32):
    %k9 = cmp_ne.i32 %c, 0
    br %k9, b10(%p9), dead
b10 (%p10: i32):
    %k10 = cmp_ne.i32 %c, 0
    br %k10, b11(%p10), dead
b11 (%p11: i32):
    %k11 = cmp_ne.i32 %c, 0
    br %k11, b12(%p11), dead
b12 (%p12: i32):
    %k12 = cmp_ne.i32 %c, 0
    br %k12, b13(%p12), dead
b13 (%p13: i32):
    %k13 = cmp_ne.i32 %c, 0
    br %k13, b14(%p13), dead
b14 (%p14: i32):
    %k14 = cmp_ne.i32 %c, 0
    br %k14, b15(%p14), dead
b15 (%p15: i32):
    %k15 = cmp_ne.i32 %c, 0
    br %k15, b16(%p15), dead
b16 (%p16: i32):
    %k16 = cmp_ne.i32 %c, 0
    br %k16, b17(%p16), dead
b17 (%p17: i32):
    %k17 = cmp_ne.i32 %c, 0
    br %k17, b18(%p17), dead
b18 (%p18: i32):
    %k18 = cmp_ne.i32 %c, 0
    br %k18, b19(%p18), dead
b19 (%p19: i32):
    %hi = shr.i32 %p19, 8
    %is_bad = cmp_eq.i32 %hi, 0
    %res = zext.i32 %is_bad
    ret %res
dead:
    ret 99
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r1 = call @swap_indcall(10, 52, @sub_fn)
    %bad1 = cmp_ne.i32 %r1, 42
    br %bad1, fail1, next
fail1:
    ret 1
next:
    %c = call @get_one()
    %b = call @get_byte()
    %r2 = call @chain_fwd(%c, %b)
    ret %r2
.endproc
