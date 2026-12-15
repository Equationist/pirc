; Expected failure: integer immediate explicit type mismatch.
.target "x86_64-unknown-linux-gnu"

.proc export @bad_imm_type (%x: i64) : i64
entry:
    %r = add.i64 %x, 1: i32
    ret %r
.endproc
