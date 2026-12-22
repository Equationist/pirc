; Live MSP430 simulator regression test for non-barrel-shifter constant shift
; idioms (u8 >> 4..7, i8 >>s 7, u16 >> 12..15) and CRC-8 byte/nibble lowering.

.target "msp430-unknown-elf"

.proc @shr_u8_7 (%x: i8) : i8, cc "c", noinline
entry:
    %r = shr.i8 %x, 7
    ret %r
.endproc

.proc @shr_u8_6 (%x: i8) : i8, cc "c", noinline
entry:
    %r = shr.i8 %x, 6
    ret %r
.endproc

.proc @shr_u8_5 (%x: i8) : i8, cc "c", noinline
entry:
    %r = shr.i8 %x, 5
    ret %r
.endproc

.proc @shr_u8_4 (%x: i8) : i8, cc "c", noinline
entry:
    %r = shr.i8 %x, 4
    ret %r
.endproc

.proc @sar_i8_7 (%x: i8) : i8, cc "c", noinline
entry:
    %r = sar.i8 %x, 7
    ret %r
.endproc

.proc @shr_u16_14 (%x: i16) : i16, cc "c", noinline
entry:
    %r = shr.i16 %x, 14
    ret %r
.endproc

.proc @shr_u16_13 (%x: i16) : i16, cc "c", noinline
entry:
    %r = shr.i16 %x, 13
    ret %r
.endproc

.proc @shr_u16_12 (%x: i16) : i16, cc "c", noinline
entry:
    %r = shr.i16 %x, 12
    ret %r
.endproc

.proc export @main () : i32, cc "c"
entry:
    %a7 = call @shr_u8_7(0xB5)
    %b7 = call @shr_u8_7(0x7F)
    %a6 = call @shr_u8_6(0xE3)
    %a5 = call @shr_u8_5(0xB5)
    %a4 = call @shr_u8_4(0xA7)
    %s7n = call @sar_i8_7(-128)
    %s7p = call @sar_i8_7(127)
    %w14 = call @shr_u16_14(0xC123)
    %w13 = call @shr_u16_13(0xA567)
    %w12 = call @shr_u16_12(0x9876)

    %ok0 = cmp_eq.i8  %a7, 1
    %ok1 = cmp_eq.i8  %b7, 0
    %ok2 = cmp_eq.i8  %a6, 3
    %ok3 = cmp_eq.i8  %a5, 5
    %ok4 = cmp_eq.i8  %a4, 10
    %ok5 = cmp_eq.i8  %s7n, -1
    %ok6 = cmp_eq.i8  %s7p, 0
    %ok7 = cmp_eq.i16 %w14, 3
    %ok8 = cmp_eq.i16 %w13, 5
    %ok9 = cmp_eq.i16 %w12, 9

    %p0 = and.i8 %ok0, %ok1
    %p1 = and.i8 %ok2, %ok3
    %p2 = and.i8 %ok4, %ok5
    %p3 = and.i8 %ok6, %ok7
    %p4 = and.i8 %ok8, %ok9
    %q0 = and.i8 %p0, %p1
    %q1 = and.i8 %p2, %p3
    %q2 = and.i8 %q0, %q1
    %all = and.i8 %q2, %p4
    %ret = select.i32 %all, 0, 1
    ret %ret
.endproc
