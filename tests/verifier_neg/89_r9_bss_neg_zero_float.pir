.target "x86_64-unknown-linux-gnu"

.data @f, f32, section ".bss", align 4
    .f32 -0.0
.enddata

.proc export @main () : i32
entry:
    ret 0
.endproc
