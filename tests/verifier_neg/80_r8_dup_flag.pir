; Reject duplicate instruction flags [trap_s, trap_s]
.target "aarch64-apple-darwin"

.proc export @f (%a: i64, %b: i64) : i64
entry:
    %r = add.i64 %a, %b [trap_s, trap_s]
    ret %r
.endproc
