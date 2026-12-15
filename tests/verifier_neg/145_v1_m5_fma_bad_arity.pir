; EXPECT_FAIL: fma requires 3 operands
.proc @bad (%x: f64, %y: f64) : f64
entry:
    %r = fma.f64 %x, %y
    ret %r
.endproc
