; MODE: HIR
; Regression for LOW-15: pir_legalize_f16 pre-scan must inspect all operands (index >= 1).
; EXPECT_LIR_FORBIDS: f16
.target "aarch64-apple-darwin"

.proc extern @vfoo (%n: i32, ...) : void, cc "c", nounwind

.proc export @test () : void, cc "c", nounwind
entry:
    call @vfoo(1, f16:0x3e00)
    ret
.endproc
