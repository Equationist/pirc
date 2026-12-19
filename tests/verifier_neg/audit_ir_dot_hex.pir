; MODE: HIR
; EXPECT_ERR: expected decimal integer index after '.'
; Regression: lexer must reject hex/binary prefix on TOK_DOT_INT (ret.0x1).
.target "x86_64-unknown-linux-gnu"

.proc extern @pair () : (i32, i32)

.proc @bad () : i32
entry:
    invoke @pair(), then ok(ret.0, ret.0x1), unwind ex(exn)
ok (%a: i32, %b: i32):
    %s = add.i32 %a, %b
    ret %s
ex (%e: ptr):
    resume %e
.endproc
