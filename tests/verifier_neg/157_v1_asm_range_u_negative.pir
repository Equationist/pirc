; MODE: HIR
; EXPECT_ERR: negative bound in unsigned switch range '.range_u'
.target "x86_64-unknown-linux-gnu"

.proc @bad (%x: i32) : i32
entry:
    switch.i32 %x, def
        .range_u -5, 5, hit
    .endswitch
hit:
    ret 1
def:
    ret 0
.endproc
