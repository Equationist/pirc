; MODE: HIR
; V1-M1: Legacy const.ptr @sym is rejected; canonical form is addr @sym.
.target "x86_64-unknown-linux-gnu"

.data @g, i32, align 4
    .i32 1
.enddata

.proc export @f () : ptr, cc "c"
entry:
    %p = const.ptr @g
    ret %p
.endproc
