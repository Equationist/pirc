.target "aarch64-apple-darwin"

.proc @huge_alloca_ptr () : ptr
entry:
    %p = alloca.ptr 2000000000000, align 8
    ret %p
.endproc
