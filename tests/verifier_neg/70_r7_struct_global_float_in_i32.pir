.target "aarch64-apple-darwin"

.type @S, struct
    .field i32
    .field i32
.endtype

.rodata @bad, @S, align 4
    .f64 1.5
    .i32 0
.enddata

.proc @main () : i32
entry:
    ret 0
.endproc
