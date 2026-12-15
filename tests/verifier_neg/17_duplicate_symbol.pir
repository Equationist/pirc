; MODE: HIR
; EXPECT_ERR: duplicate module symbol '@dup'
.target "x86_64-unknown-linux-gnu"

.data @dup, i32, align 4
    .i32 0
.enddata

.proc @dup () : void
entry:
    ret
.endproc
