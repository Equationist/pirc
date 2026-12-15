; MODE: LIR
; EXPECT_ERR: LIR forbids HIR-only 'icvt_s'
.target "x86_64-unknown-linux-gnu"

.proc @bad (%a: i32) : i64
entry:
    %r = icvt_s.i64 %a
    ret %r
.endproc
