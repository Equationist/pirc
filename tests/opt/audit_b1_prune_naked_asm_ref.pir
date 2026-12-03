// OPT_LEVEL: -O2
// EXPECT_LIR_CONTAINS: func @naked_helper()
// EXPECT_LIR_FORBIDS: extern func @naked_helper
// Regression (B1-5): pir_opt_prune_dead_internal_funcs must preserve internal
// functions referenced from naked function inline assembly.
target "aarch64-apple-darwin"

func @naked_helper() -> i32 cc "internal" noinline nounwind {
.entry:
    ret 7
}

export func @naked_entry() -> void cc "c" naked {
    asm "b _naked_helper"
}
