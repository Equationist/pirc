; MODE: LIR
; CAPS: minimal
; EXPECT_ERR: LIR target does not support trapping arithmetic
.target "x86_64-unknown-linux-gnu"

.proc @bad (%a: i32, %b: i32) : i32
entry:
    %r = add.i32 %a, %b [trap_s]
    ret %r
.endproc
