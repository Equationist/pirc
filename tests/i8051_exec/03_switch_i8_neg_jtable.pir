// Regression: switch.i8 signed negative jump tables, high unsigned i8 ranges, and i16 INT16_MIN.
target "i8051-unknown-elf"

func @sw_i8_neg(%x: i8) -> i16 noinline nounwind {
.entry:
    switch.i8 %x, default .def [
        -3 -> .c0,
        -2 -> .c1,
        -1 -> .c2,
        0 -> .c3,
        1 -> .c4
    ]
.c0: ret 10
.c1: ret 20
.c2: ret 30
.c3: ret 40
.c4: ret 50
.def: ret 99
}

func @sw_i8_hi(%x: i8) -> i16 noinline nounwind {
.entry:
    switch.i8 %x, default .def [
        126 -> .c0,
        127 -> .c1,
        -128 -> .c2,
        -127 -> .c3
    ]
.c0: ret 1
.c1: ret 2
.c2: ret 3
.c3: ret 4
.def: ret 77
}

func @sw_i16_min(%x: i16) -> i16 noinline nounwind {
.entry:
    switch.i16 %x, default .def [
        -32768 -> .c0,
        -32767 -> .c1,
        -32766 -> .c2,
        -32765 -> .c3
    ]
.c0: ret 5
.c1: ret 6
.c2: ret 7
.c3: ret 8
.def: ret 88
}

func @main() -> i32 nounwind {
.entry:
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
    %s0 = add.i16 %a0, %a1 [wrap]
    %s1 = add.i16 %s0, %a2 [wrap]
    %s2 = add.i16 %s1, %a3 [wrap]
    %s3 = add.i16 %s2, %b0 [wrap]
    %s4 = add.i16 %s3, %b1 [wrap]
    %s5 = add.i16 %s4, %b2 [wrap]
    %s6 = add.i16 %s5, %c0 [wrap]
    %s7 = add.i16 %s6, %c1 [wrap]
    %s8 = add.i16 %s7, %c2 [wrap]
    %lo = and.i16 %s8, 255
    %r  = zext.i32 %lo
    ret %r
}
