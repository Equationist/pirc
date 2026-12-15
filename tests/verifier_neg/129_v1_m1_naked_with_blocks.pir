; MODE: HIR
; V1-M1: Naked procedure with basic blocks instead of raw .asm is rejected.
.target "x86_64-unknown-linux-gnu"

.proc export @bad_naked () : void, cc "c", naked
entry:
    ret
.endproc
