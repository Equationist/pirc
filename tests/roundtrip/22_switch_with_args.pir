.target "x86_64-unknown-linux-gnu"

.proc export @switch_args (%x: i64) : i64
entry:
    switch.i64 %x, join(0)
        .case -1, join(10)
        .case 0, join(20)
        .case 100, join(30)
    .endswitch
join (%v: i64):
    ret %v
.endproc
