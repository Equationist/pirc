; MODE: HIR
; .bytes integer literal cannot initialize a non-i8 scalar global.
.target "x86_64-unknown-linux-gnu"

.data @x, i32, align 4
    .bytes 1
.enddata
