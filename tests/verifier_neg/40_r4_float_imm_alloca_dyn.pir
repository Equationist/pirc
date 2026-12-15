.target "aarch64-apple-darwin"

.proc @f () : ptr, cc "c"
entry:
    %p = alloca_dyn 1.5, align 8
    ret %p
.endproc
