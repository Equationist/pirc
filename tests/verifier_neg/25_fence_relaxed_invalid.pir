; MODE: HIR
; EXPECT_ERR: invalid memory ordering for fence
.target "x86_64-unknown-linux-gnu"

.proc @bad () : void
entry:
    fence [relaxed]
    ret
.endproc
