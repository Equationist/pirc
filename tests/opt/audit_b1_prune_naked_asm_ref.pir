; OPT_LEVEL: -O2
; EXPECT_LIR_CONTAINS: .proc @naked_helper
; EXPECT_LIR_FORBIDS: .proc extern @naked_helper
; Regression (B1-5): pir_opt_prune_dead_internal_funcs must preserve internal
; functions referenced from naked function inline assembly.
.target "aarch64-apple-darwin"

.proc @naked_helper () : i32, nounwind, noinline
entry:
    ret 7
.endproc

.proc export @naked_entry () : void, cc "c", naked
    .asm "b _naked_helper"
.endproc
