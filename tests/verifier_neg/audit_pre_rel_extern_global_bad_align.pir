; MODE: HIR
; Malformed extern global with non-power-of-two align must not be silently dropped.
.target "x86_64-unknown-linux-gnu"

.data extern @g, i32, align 3
.data export @g, i32, align 4
    .i32 0
.enddata
