.target "aarch64-apple-darwin"

.proc @f (%x: i8) : i32, cc "c"
entry:
    switch.i8 %x, def
        .case 255, a
        .case -1, b
    .endswitch
a:
    ret 1
b:
    ret 2
def:
    ret 0
.endproc
