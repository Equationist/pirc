; MODE: LIR
; EXPECT_ERR: LIR forbids named aggregate types and HIR-only 'field_ptr'
.target "x86_64-unknown-linux-gnu"

.type @Pair, struct
    .field i32
    .field i32
.endtype

.proc @bad (%p: ptr) : ptr
entry:
    %f = field_ptr @Pair, %p, 0
    ret %f
.endproc
