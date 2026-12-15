; Regression: switch.i8 signed negative jump tables, high unsigned i8 ranges, and i16 INT16_MIN.
.target "i8051-unknown-elf"

.proc @sw_i8_neg (%x: i8) : i16, nounwind, noinline
entry:
    switch.i8 %x, def
        .case -3, c0
        .case -2, c1
        .case -1, c2
        .case 0, c3
        .case 1, c4
    .endswitch
c0:
    ret 10
c1:
    ret 20
c2:
    ret 30
c3:
    ret 40
c4:
    ret 50
def:
    ret 99
.endproc

.proc @sw_i8_hi (%x: i8) : i16, nounwind, noinline
entry:
    switch.i8 %x, def
        .case 126, c0
        .case 127, c1
        .case -128, c2
        .case -127, c3
    .endswitch
c0:
    ret 1
c1:
    ret 2
c2:
    ret 3
c3:
    ret 4
def:
    ret 77
.endproc

.proc @sw_i16_min (%x: i16) : i16, nounwind, noinline
entry:
    switch.i16 %x, def
        .case -32768, c0
        .case -32767, c1
        .case -32766, c2
        .case -32765, c3
    .endswitch
c0:
    ret 5
c1:
    ret 6
c2:
    ret 7
c3:
    ret 8
def:
    ret 88
.endproc

.proc @main () : i32, nounwind
entry:
    %a0 = call @sw_i8_neg(-3)
    %a1 = call @sw_i8_neg(-1)
    %a2 = call @sw_i8_neg(1)
    %a3 = call @sw_i8_neg(5)
    %b0 = call @sw_i8_hi(126)
    %b1 = call @sw_i8_hi(-128)
    %b2 = call @sw_i8_hi(0)
    %c0 = call @sw_i16_min(-32768)
    %c1 = call @sw_i16_min(-32765)
    %c2 = call @sw_i16_min(0)
    %s0 = add.i16 %a0, %a1
    %s1 = add.i16 %s0, %a2
    %s2 = add.i16 %s1, %a3
    %s3 = add.i16 %s2, %b0
    %s4 = add.i16 %s3, %b1
    %s5 = add.i16 %s4, %b2
    %s6 = add.i16 %s5, %c0
    %s7 = add.i16 %s6, %c1
    %s8 = add.i16 %s7, %c2
    %lo = and.i16 %s8, 255
    %r = zext.i32 %lo
    ret %r
.endproc
