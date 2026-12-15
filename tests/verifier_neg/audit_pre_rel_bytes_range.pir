; MODE: HIR
; .bytes integer literal outside [-128, 255] must be rejected.
.target "x86_64-unknown-linux-gnu"

.rodata @b, align 1
    .bytes 300
.enddata
