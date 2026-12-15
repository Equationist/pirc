; MODE: HIR
; V1-M1: Direct call signature override arity mismatch is rejected.
.target "x86_64-unknown-linux-gnu"

.sig @TwoArgs (i32, i32) : i32, cc "c"

.proc extern @callee (%a: i32) : i32, cc "c"

.proc export @main () : i32, cc "c"
entry:
    %r = call @callee : @TwoArgs(1)
    ret %r
.endproc
