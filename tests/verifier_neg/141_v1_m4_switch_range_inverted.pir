; EXPECT-ERR: switch range lower bound exceeds upper bound
.target "aarch64-apple-darwin"

.proc @f (%x: i32) : i32
entry:
    switch.i32 %x, d
        .range_u 10, 5, a
    .endswitch
a:
    ret 1
d:
    ret 0
.endproc
