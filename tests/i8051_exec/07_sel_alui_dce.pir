; Regression: i8051_isel DCE must count rem_uses for I8051_SYNTH_SEL_ALUI si->op0.
.target "i8051-unknown-elf"

.proc @crc_step (%crc: i16, %data: i16) : i16, nounwind, noinline
entry:
    %x = xor.i16 %crc, %data
    %m = and.i16 %x, 32768
    %c = cmp_ne.i16 %m, 0
    %sh = shl.i16 %x, 1
    %xr = xor.i16 %sh, 4129
    %res = select.i16 %c, %xr, %sh
    ret %res
.endproc

.proc @main () : i32, nounwind
entry:
    %r1 = call @crc_step(4660, 36865)
    %r2 = call @crc_step(-32477, 17)
    %s = xor.i16 %r1, %r2
    %hi = shr.i16 %s, 8
    %x = xor.i16 %s, %hi
    %b = and.i16 %x, 255
    %r = zext.i32 %b
    ret %r
.endproc
