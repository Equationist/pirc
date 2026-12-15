; MODE: HIR
; Malformed extern function with conflicting inline + noinline must not be silently dropped.
.target "x86_64-unknown-linux-gnu"

.proc extern @f () : void, inline, noinline
.proc export @f () : void
entry:
    ret
.endproc
