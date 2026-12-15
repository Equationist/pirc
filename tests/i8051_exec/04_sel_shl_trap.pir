; Regression: i8051 MSB-carry-shift SELECT fusion must not drop [trap] on out-of-range shl.
.target "i8051-unknown-elf"

.proc @crc_trap (%x: i16) : i16, nounwind, noinline
entry:
    %sh = shl.i16 %x, 17 [trap]
    %m = and.i16 %x, 32768
    %cond = cmp_ne.i16 %m, 0
    %xored = xor.i16 %sh, 4129
    %res = select.i16 %cond, %xored, %sh
    ret %res
.endproc

.proc @main () : i32, nounwind
entry:
    %r = call @crc_trap(12345)
    %r32 = zext.i32 %r
    ret %r32
.endproc
