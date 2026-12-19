; MODE: HIR
; Regression: emit_i16_to_f32_carrier must preserve has_explicit_type on variadic f16 call arguments
; so --emit-lir followed by --verify-lir succeeds on targets passing f16 in FP/XMM registers.
; EXPECT_LIR_CONTAINS: : f32
; EXPECT_LIR_FORBIDS: f16
.target "x86_64-unknown-linux-gnu"

.proc extern @va_sink (%n: i32, ...) : i32, cc "c", nounwind

.proc export @caller (%x: f16) : i32, cc "c", nounwind
entry:
    %r = call @va_sink(2, %x: f16, f16:0x3e00)
    ret %r
.endproc
