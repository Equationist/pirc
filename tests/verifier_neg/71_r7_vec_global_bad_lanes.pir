.target "aarch64-apple-darwin"

.rodata @bad_vec, v4i32, align 16
    .i32 1, 2
.enddata

.proc @main () : i32
entry:
    ret 0
.endproc
