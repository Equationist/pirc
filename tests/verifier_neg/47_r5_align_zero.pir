.target "aarch64-apple-darwin"

.proc @f (%p: ptr) : i32
entry:
    %v = load.i32 %p, align 0
    ret %v
.endproc
