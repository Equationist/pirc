.target "aarch64-apple-darwin"

.data extern @g, i32, align 4
    .i32 42
.enddata

.proc @f () : i32
entry:
    ret 0
.endproc
