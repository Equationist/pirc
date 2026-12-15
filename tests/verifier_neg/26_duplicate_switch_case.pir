; MODE: HIR
; EXPECT_ERR: duplicate switch case constant
.target "x86_64-unknown-linux-gnu"

.proc @bad (%x: i32) : i32
entry:
    switch.i32 %x, def
        .case 1, c1
        .case 1, c2
    .endswitch
c1:
    ret 1
c2:
    ret 2
def:
    ret 0
.endproc
