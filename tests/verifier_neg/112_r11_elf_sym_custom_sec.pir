.target "x86_64-unknown-linux-gnu"

.data export @".mysec", i32, section ".mysec"
    .i32 1
.enddata

.proc export @main () : i32
entry:
    ret 0
.endproc
