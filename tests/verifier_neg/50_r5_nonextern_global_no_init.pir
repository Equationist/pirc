.target "aarch64-apple-darwin"

.data @g, i32, align 4
.enddata

.proc @f () : i32
entry:
    ret 0
.endproc
