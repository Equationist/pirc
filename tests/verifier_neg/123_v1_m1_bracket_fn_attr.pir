; MODE: HIR
; V1-M1: Legacy bracketed procedure attribute [nounwind] is rejected.
.target "x86_64-unknown-linux-gnu"

.proc export @f () : i32, cc "c", [nounwind]
entry:
    ret 0
.endproc
