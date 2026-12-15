.target "aarch64-apple-darwin"

.proc @dup_param (%x: i32, %x: i32) : i32
entry:
    ret %x
.endproc
