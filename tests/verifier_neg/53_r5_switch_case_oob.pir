.target "aarch64-apple-darwin"

.proc @f (%x: i8) : i32
entry:
    switch.i8 %x, d
        .case 256, d
    .endswitch
d:
    ret 0
.endproc
