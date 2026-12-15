.target "aarch64-apple-darwin"

.data @g, align 4
    .zero 0
.enddata

.proc export @main () : i32
entry:
    ret 0
.endproc
