; MODE: HIR
; EXPECT_ERR: cyclic
; Regression: self-referential .dbg_array cycle must be rejected by verifier.
.target "x86_64-unknown-linux-gnu"

.dbg_array !arr, elem=!arr, len=4
