; OPT_LEVEL: -O2
; EXPECT_LIR_CONTAINS: fabs.f64
; EXPECT_LIR_CONTAINS: call @fabsf
; EXPECT_LIR_FORBIDS: %x force_stack
; Regression (R2 BUG-4): GVN fabs/fabsf lowering must strip call-site ABI
; metadata from the operand and skip weak extern declarations.

.proc extern @fabs (%x: f64 force_stack) : f64, cc "c"

.proc weak extern @fabsf (%x: f32) : f32, cc "c"

.proc export @f (%x: f64) : f64
entry:
    %r = call @fabs(%x force_stack)
    ret %r
.endproc

.proc export @g (%y: f32) : f32
entry:
    %r = call @fabsf(%y)
    ret %r
.endproc
