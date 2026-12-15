; MODE: LIR
.target "x86_64-unknown-linux-gnu"

.proc export @f (%p: ptr byval_size 1073741824) : i32, cc "c"
entry:
    ret 0
.endproc

.proc export @main () : i32
entry:
    ret 0
.endproc
