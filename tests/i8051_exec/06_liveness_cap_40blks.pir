// Regression: i8051_frame backward liveness fixed-point must converge past 32 blocks.
target "i8051-unknown-elf"

@g = global i16 = 0, align 2
func @chain(%x: i16, %c: i16) -> i16 noinline nounwind {
.entry:
    %v = add.i16 %x, 77 [wrap]
    jmp .b38
.b1:
    ret %v
.b2:
    %p2 = addr @g
    store.i16 2, %p2, align 2 [volatile]
    %cmp2 = cmp_eq.i16 %c, 999
    br %cmp2, .b2, .b1
.b3:
    %p3 = addr @g
    store.i16 3, %p3, align 2 [volatile]
    %cmp3 = cmp_eq.i16 %c, 999
    br %cmp3, .b3, .b2
.b4:
    %p4 = addr @g
    store.i16 4, %p4, align 2 [volatile]
    %cmp4 = cmp_eq.i16 %c, 999
    br %cmp4, .b4, .b3
.b5:
    %p5 = addr @g
    store.i16 5, %p5, align 2 [volatile]
    %cmp5 = cmp_eq.i16 %c, 999
    br %cmp5, .b5, .b4
.b6:
    %p6 = addr @g
    store.i16 6, %p6, align 2 [volatile]
    %cmp6 = cmp_eq.i16 %c, 999
    br %cmp6, .b6, .b5
.b7:
    %p7 = addr @g
    store.i16 7, %p7, align 2 [volatile]
    %cmp7 = cmp_eq.i16 %c, 999
    br %cmp7, .b7, .b6
.b8:
    %p8 = addr @g
    store.i16 8, %p8, align 2 [volatile]
    %cmp8 = cmp_eq.i16 %c, 999
    br %cmp8, .b8, .b7
.b9:
    %p9 = addr @g
    store.i16 9, %p9, align 2 [volatile]
    %cmp9 = cmp_eq.i16 %c, 999
    br %cmp9, .b9, .b8
.b10:
    %p10 = addr @g
    store.i16 10, %p10, align 2 [volatile]
    %cmp10 = cmp_eq.i16 %c, 999
    br %cmp10, .b10, .b9
.b11:
    %p11 = addr @g
    store.i16 11, %p11, align 2 [volatile]
    %cmp11 = cmp_eq.i16 %c, 999
    br %cmp11, .b11, .b10
.b12:
    %p12 = addr @g
    store.i16 12, %p12, align 2 [volatile]
    %cmp12 = cmp_eq.i16 %c, 999
    br %cmp12, .b12, .b11
.b13:
    %p13 = addr @g
    store.i16 13, %p13, align 2 [volatile]
    %cmp13 = cmp_eq.i16 %c, 999
    br %cmp13, .b13, .b12
.b14:
    %p14 = addr @g
    store.i16 14, %p14, align 2 [volatile]
    %cmp14 = cmp_eq.i16 %c, 999
    br %cmp14, .b14, .b13
.b15:
    %p15 = addr @g
    store.i16 15, %p15, align 2 [volatile]
    %cmp15 = cmp_eq.i16 %c, 999
    br %cmp15, .b15, .b14
.b16:
    %p16 = addr @g
    store.i16 16, %p16, align 2 [volatile]
    %cmp16 = cmp_eq.i16 %c, 999
    br %cmp16, .b16, .b15
.b17:
    %p17 = addr @g
    store.i16 17, %p17, align 2 [volatile]
    %cmp17 = cmp_eq.i16 %c, 999
    br %cmp17, .b17, .b16
.b18:
    %p18 = addr @g
    store.i16 18, %p18, align 2 [volatile]
    %cmp18 = cmp_eq.i16 %c, 999
    br %cmp18, .b18, .b17
.b19:
    %p19 = addr @g
    store.i16 19, %p19, align 2 [volatile]
    %cmp19 = cmp_eq.i16 %c, 999
    br %cmp19, .b19, .b18
.b20:
    %p20 = addr @g
    store.i16 20, %p20, align 2 [volatile]
    %cmp20 = cmp_eq.i16 %c, 999
    br %cmp20, .b20, .b19
.b21:
    %p21 = addr @g
    store.i16 21, %p21, align 2 [volatile]
    %cmp21 = cmp_eq.i16 %c, 999
    br %cmp21, .b21, .b20
.b22:
    %p22 = addr @g
    store.i16 22, %p22, align 2 [volatile]
    %cmp22 = cmp_eq.i16 %c, 999
    br %cmp22, .b22, .b21
.b23:
    %p23 = addr @g
    store.i16 23, %p23, align 2 [volatile]
    %cmp23 = cmp_eq.i16 %c, 999
    br %cmp23, .b23, .b22
.b24:
    %p24 = addr @g
    store.i16 24, %p24, align 2 [volatile]
    %cmp24 = cmp_eq.i16 %c, 999
    br %cmp24, .b24, .b23
.b25:
    %p25 = addr @g
    store.i16 25, %p25, align 2 [volatile]
    %cmp25 = cmp_eq.i16 %c, 999
    br %cmp25, .b25, .b24
.b26:
    %p26 = addr @g
    store.i16 26, %p26, align 2 [volatile]
    %cmp26 = cmp_eq.i16 %c, 999
    br %cmp26, .b26, .b25
.b27:
    %p27 = addr @g
    store.i16 27, %p27, align 2 [volatile]
    %cmp27 = cmp_eq.i16 %c, 999
    br %cmp27, .b27, .b26
.b28:
    %p28 = addr @g
    store.i16 28, %p28, align 2 [volatile]
    %cmp28 = cmp_eq.i16 %c, 999
    br %cmp28, .b28, .b27
.b29:
    %p29 = addr @g
    store.i16 29, %p29, align 2 [volatile]
    %cmp29 = cmp_eq.i16 %c, 999
    br %cmp29, .b29, .b28
.b30:
    %p30 = addr @g
    store.i16 30, %p30, align 2 [volatile]
    %cmp30 = cmp_eq.i16 %c, 999
    br %cmp30, .b30, .b29
.b31:
    %p31 = addr @g
    store.i16 31, %p31, align 2 [volatile]
    %cmp31 = cmp_eq.i16 %c, 999
    br %cmp31, .b31, .b30
.b32:
    %p32 = addr @g
    store.i16 32, %p32, align 2 [volatile]
    %cmp32 = cmp_eq.i16 %c, 999
    br %cmp32, .b32, .b31
.b33:
    %p33 = addr @g
    store.i16 33, %p33, align 2 [volatile]
    %cmp33 = cmp_eq.i16 %c, 999
    br %cmp33, .b33, .b32
.b34:
    %p34 = addr @g
    store.i16 34, %p34, align 2 [volatile]
    %cmp34 = cmp_eq.i16 %c, 999
    br %cmp34, .b34, .b33
.b35:
    %p35 = addr @g
    store.i16 35, %p35, align 2 [volatile]
    %cmp35 = cmp_eq.i16 %c, 999
    br %cmp35, .b35, .b34
.b36:
    %p36 = addr @g
    store.i16 36, %p36, align 2 [volatile]
    %cmp36 = cmp_eq.i16 %c, 999
    br %cmp36, .b36, .b35
.b37:
    %p37 = addr @g
    store.i16 37, %p37, align 2 [volatile]
    %cmp37 = cmp_eq.i16 %c, 999
    br %cmp37, .b37, .b36
.b38:
    %p38 = addr @g
    store.i16 38, %p38, align 2 [volatile]
    %cmp38 = cmp_eq.i16 %c, 999
    br %cmp38, .b38, .b37
}

func @main() -> i32 nounwind {
.entry:
    %r = call @chain(10, 0)
    %r32 = zext.i32 %r
    ret %r32
}
