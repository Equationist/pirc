// Regression: i8051_isel DCE must count rem_uses for I8051_SYNTH_SEL_ALUI si->op0.
target "i8051-unknown-elf"

func @crc_step(%crc: i16, %data: i16) -> i16 noinline nounwind {
.entry:
    %x   = xor.i16 %crc, %data
    %m   = and.i16 %x, 0x8000
    %c   = cmp_ne.i16 %m, 0
    %sh  = shl.i16 %x, 1 [mask]
    %xr  = xor.i16 %sh, 0x1021
    %res = select.i16 %c, %xr, %sh
    ret %res
}

func @main() -> i32 nounwind {
.entry:
    %r1 = call @crc_step(0x1234, 0x9001)
    %r2 = call @crc_step(-32477, 17)
    %s  = xor.i16 %r1, %r2
    %hi = shr.i16 %s, 8 [mask]
    %x  = xor.i16 %s, %hi
    %b  = and.i16 %x, 255
    %r  = zext.i32 %b
    ret %r
}
