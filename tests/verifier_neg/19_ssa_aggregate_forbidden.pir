; MODE: HIR
; EXPECT_ERR: type '@Point' is not valid in SSA
.target "x86_64-unknown-linux-gnu"

.type @Point, struct
    .field i32
    .field i32
.endtype

.proc @bad (%p: @Point) : void
entry:
    ret
.endproc
