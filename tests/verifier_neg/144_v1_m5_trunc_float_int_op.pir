; EXPECT_FAIL: ftrunc.f64 requires float operand
.proc @bad (%x: i64) : f64
entry:
    %r = ftrunc.f64 %x
    ret %r
.endproc
