; Regression: constant shift count >= width with [trap] must trap (exit 132).
.target "pic18-unknown-elf"

.proc @do_shl_imm (%x: i16) : i16, nounwind, noinline
entry:
    %r = shl.i16 %x, 17 [trap]
    ret %r
.endproc

.proc @main () : i32, nounwind
entry:
    %r = call @do_shl_imm(12345)
    %r32 = zext.i32 %r
    ret %r32
.endproc
