.target "aarch64-apple-darwin"

.data @g, align 4
    .zero
.enddata

.proc @main () : i32
entry:
    ret 0
.endproc
