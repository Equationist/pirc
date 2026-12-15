; MODE: HIR
; Negative integer address in .ptr global initializer must be rejected.
.target "x86_64-unknown-linux-gnu"

.data @p, ptr, align 8
    .ptr -1
.enddata
