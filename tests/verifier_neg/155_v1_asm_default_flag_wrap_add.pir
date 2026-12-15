; MODE: HIR
; EXPECT_ERR: redundant default flag '[wrap]' is not allowed on add/sub/mul
.target "x86_64-unknown-linux-gnu"

.proc @bad (%a: i32, %b: i32) : i32
entry:
    %r = add.i32 %a, %b [wrap]
    ret %r
.endproc
