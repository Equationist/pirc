.target "aarch64-apple-darwin"

.data @g, i32, section ",__data"
    .i32 1
.enddata

.proc export @main () : i32
entry:
    ret 0
.endproc
