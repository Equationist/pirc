.target "x86_64-unknown-linux-gnu"

.data @g, i32, section ".data\",\"aw\"", align 4
    .i32 1
.enddata

.proc export @main () : i32
entry:
    ret 0
.endproc
