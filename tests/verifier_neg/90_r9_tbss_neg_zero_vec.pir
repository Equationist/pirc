.target "x86_64-unknown-linux-gnu"

.data @v, v4f32, section ".tbss", align 16
    .f32 -0.0, 0.0, 0.0, 0.0
.enddata

.proc export @main () : i32
entry:
    ret 0
.endproc
