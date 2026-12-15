; OPT_LEVEL: -O2
; EXPECT_RET: 15
; Regression (R2 BUG-1): accumulator TCO must not transform a function that
; exits via tailcall / tailcall_indirect, which would drop %tco_acc.

.proc export @base (%x: i32) : i32, noinline
entry:
    %r = add.i32 %x, 10
    ret %r
.endproc

.proc export @f (%n: i32) : i32, noinline
entry:
    %c = cmp_le_s.i32 %n, 0
    br %c, done, rec
done:
    tailcall @base(%n)
rec:
    %n1 = sub.i32 %n, 1
    %sub = call @f(%n1)
    %res = add.i32 %sub, 1
    ret %res
.endproc

.proc export @main () : i32
entry:
    %r = call @f(5)
    ret %r
.endproc
