; MODE: HIR
; extern global with mismatched segment (.rodata vs .data) must not merge with definition.
.target "x86_64-unknown-linux-gnu"

.rodata extern @g, i32
.data @g, i32, align 4
    .i32 1
.enddata
