.target "sparc64-unknown-elf"

.proc @id32 (%x: i32) : i32, cc "c", nounwind
entry:
    ret %x
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %a = call @id32(1)
    %b = call @id32(32)
    %r = shl.i32 %a, %b [trap]
    ret %r
.endproc
