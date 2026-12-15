.target "aarch64-apple-darwin"

.rodata @g, align 4
    .bytes 300
.enddata

.proc @main () : i32
entry:
    ret 0
.endproc
