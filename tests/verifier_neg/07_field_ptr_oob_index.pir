; MODE: HIR
; EXPECT_ERR: field_ptr index 2 out of bounds for '@Pair' (2 fields)
.target "x86_64-unknown-linux-gnu"

.type @Pair, struct
    .field i32
    .field i32
.endtype

.proc @bad (%p: ptr) : ptr
entry:
    %f = field_ptr @Pair, %p, 2
    ret %f
.endproc
