; MODE: HIR
; EXPECT_ERR: retbuf function must return void
.target "x86_64-unknown-linux-gnu"

.type @Point, struct
    .field i32
    .field i32
.endtype

.proc @bad (%out: retbuf(@Point)) : i32, cc "c"
entry:
    ret 0
.endproc
