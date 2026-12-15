.target "x86_64-unknown-linux-gnu"

.data export @".text", i64, align 8
    .i64 1
.enddata

.proc export @main () : i32
entry:
    ret 0
.endproc
