// OPT_LEVEL: -O2
// EXPECT_LIR_CONTAINS: call @check
// Regression: DCE must not eliminate a dead call to a readonly nounwind function
// because readonly + nounwind does not guarantee trap-freedom or termination.

func @check(%bad: i8) -> void readonly nounwind noinline {
.entry:
    trap_if %bad
    ret
}

export func @main() -> i32 cc "c" {
.entry:
    call @check(1)
    ret 42
}
