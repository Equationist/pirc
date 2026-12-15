.target "x86_64-unknown-linux-gnu"

.data @g, i32, align 4
    .i32 1
.enddata

.proc export @f () : ptr
entry:
    %p = addr @g - -8
    ret %p
.endproc
