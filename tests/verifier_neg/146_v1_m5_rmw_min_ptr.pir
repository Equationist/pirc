; EXPECT_FAIL: atomic_rmw.min_s requires integer type
.proc @bad (%p: ptr, %v: ptr) : ptr
entry:
    %r = atomic_rmw.min_s.ptr %p, %v [seq_cst]
    ret %r
.endproc
