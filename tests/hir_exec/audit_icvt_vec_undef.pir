; MODE: HIR
; EXPECT_RET: 0
; Regression: equal-width vector icvt_s/icvt_u with undef.v4i32 must lower to
; copy.v4i32 (never const.v4i32, which the verifier forbids on vector types).
.target "aarch64-apple-darwin"

.proc @vec_icvt_undef (%v: v4i32) : i32, cc "c", nounwind, noinline
entry:
    %u1 = icvt_s.v4i32 undef.v4i32
    %u2 = icvt_u.v4i32 undef.v4i32
    %eq = icvt_s.v4i32 %v
    %m1 = insert.v4i32 %u1, 17, 0
    %m2 = insert.v4i32 %u2, 25, 0
    %a = extract.v4i32 %m1, 0
    %b = extract.v4i32 %m2, 0
    %c = extract.v4i32 %eq, 2
    %s1 = add.i32 %a, %b
    %s2 = add.i32 %s1, %c
    ret %s2
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %v0 = splat.v4i32 10
    %v1 = insert.v4i32 %v0, 58, 2
    %r = call @vec_icvt_undef(%v1)
    %diff = sub.i32 %r, 100
    ret %diff
.endproc
