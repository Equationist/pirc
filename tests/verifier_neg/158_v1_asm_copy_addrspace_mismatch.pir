; MODE: HIR
; EXPECT_ERR: copy.ptr(1) operand address space mismatch
.target "x86_64-unknown-linux-gnu"

.proc @bad (%p: ptr) : ptr(1)
entry:
    %q = copy.ptr(1) %p
    ret %q
.endproc
