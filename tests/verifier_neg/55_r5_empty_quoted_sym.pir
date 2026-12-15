.target "aarch64-apple-darwin"

.data @"", i32, align 4
    .i32 1
.enddata

.proc @f () : i32
entry:
    ret 0
.endproc
