; MODE: HIR
; V1-M1: Mismatched extern and definition signatures are rejected.
.target "x86_64-unknown-linux-gnu"

.proc extern @foo (%x: i32) : i32, cc "c"

.proc export @foo (%x: i64) : i32, cc "c"
entry:
    %r = trunc.i32 %x
    ret %r
.endproc
