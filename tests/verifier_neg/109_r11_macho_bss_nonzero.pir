.target "aarch64-apple-darwin"

.data @g, i32, section "__DATA,__bss"
    .i32 42
.enddata

.proc export @main () : i32
entry:
    ret 0
.endproc
