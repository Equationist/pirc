; Regression: variable shift count >= width with [trap] must trap (exit 132).
.target "pic16-unknown-elf"

.proc @do_shl (%x: i16, %n: i16) : i16, nounwind, noinline
entry:
    %r = shl.i16 %x, %n [trap]
    ret %r
.endproc

.proc @main () : i32, nounwind
entry:
    %r = call @do_shl(1, 16)
    %r32 = zext.i32 %r
    ret %r32
.endproc
