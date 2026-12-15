; MODE: HIR
; EXPECT_ERR: byval/retbuf requires cc "c"
.target "x86_64-unknown-linux-gnu"

.type @Point, struct
    .field i32
    .field i32
.endtype

.proc @bad (%p: byval(@Point)) : void
entry:
    ret
.endproc
