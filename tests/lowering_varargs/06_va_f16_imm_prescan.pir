// MODE: HIR
// Regression for LOW-15: pir_legalize_f16 pre-scan must inspect all operands (index >= 1).
// EXPECT_LIR_FORBIDS: f16
target "aarch64-apple-darwin"

extern func @vfoo(%n: i32, ...) -> void cc "c" nounwind

export func @test() -> void cc "c" nounwind {
.entry:
    call @vfoo(1, 1.5: f16)
    ret
}
