.target "aarch64-apple-darwin"

.proc @f () : i32
entry:
    %p = alloca.ptr -16, align 8
    ret 0
.endproc
