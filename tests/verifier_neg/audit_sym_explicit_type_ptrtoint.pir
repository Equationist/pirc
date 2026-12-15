; MODE: HIR
; ptrtoint must reject symbol operands with explicit non-ptr type annotations.
.target "x86_64-unknown-linux-gnu"

.data @g, i32, align 4
    .i32 1
.enddata

.proc export @f () : i64, cc "c"
entry:
    %x = ptrtoint.i64 @g: i32
    ret %x
.endproc
