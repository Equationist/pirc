.target "aarch64-apple-darwin"

.proc @f (%p: ptr, %idx: f64) : ptr
entry:
    %q = ptr_add.i64 %p, %idx
    ret %q
.endproc
