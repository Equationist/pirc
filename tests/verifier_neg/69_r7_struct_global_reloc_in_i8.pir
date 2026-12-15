.target "aarch64-apple-darwin"

.type @S, struct
    .field i8
    .field i64
.endtype

.rodata @tgt, i32, align 4
    .i32 1
.enddata
.rodata @bad, @S, align 8
    .ptr @tgt
    .i64 0
.enddata

.proc @main () : i32
entry:
    ret 0
.endproc
