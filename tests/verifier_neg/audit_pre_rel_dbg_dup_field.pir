; MODE: HIR
; Duplicate field key in .dbg_* declaration must be rejected.
.target "x86_64-unknown-linux-gnu"

.dbg_base !t_i32, name="int", name="int2", bits=32, enc=signed
