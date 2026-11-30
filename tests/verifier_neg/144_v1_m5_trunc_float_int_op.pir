// EXPECT_FAIL: trunc.f64 requires float operand
func @bad(%x: i64) -> f64 {
.entry:
    %r = trunc.f64 %x
    ret %r
}
