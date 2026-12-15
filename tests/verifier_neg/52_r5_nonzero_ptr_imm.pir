.target "aarch64-apple-darwin"

.proc @f () : ptr
entry:
    %p = const.ptr 42
    ret %p
.endproc
