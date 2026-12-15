; EXPECT-ERR: overlapping or duplicate switch case range
.target "aarch64-apple-darwin"

.proc @f (%x: i32) : i32
entry:
    switch.i32 %x, d
        .range_u 1, 10, a
        .range_u 5, 15, b
    .endswitch
a:
    ret 1
b:
    ret 2
d:
    ret 0
.endproc
