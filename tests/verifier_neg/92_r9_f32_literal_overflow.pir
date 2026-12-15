.target "x86_64-unknown-linux-gnu"

.data @g, f32, align 4
    .f32 1e40
.enddata

.proc export @main () : i32
entry:
    ret 0
.endproc
