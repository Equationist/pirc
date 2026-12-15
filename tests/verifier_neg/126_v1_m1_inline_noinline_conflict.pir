; MODE: HIR
; V1-M1: Conflicting inline and noinline attributes are rejected.
.target "x86_64-unknown-linux-gnu"

.proc @foo () : void, inline, noinline
entry:
    ret
.endproc
