; MODE: HIR
; addrspacecast must reject symbol operands with explicit non-ptr type annotations.
.target "x86_64-unknown-linux-gnu"

.data @g, i32, align 4
    .i32 1
.enddata

.proc export @f () : ptr(1), cc "c"
entry:
    %p = addrspacecast.ptr(1) @g: i32
    ret %p
.endproc
