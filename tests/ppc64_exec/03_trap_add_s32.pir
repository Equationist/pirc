.target "powerpc64le-unknown-elf"

.proc @id32 (%x: i32) : i32, cc "c", nounwind
entry:
    ret %x
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %a = call @id32(2147483647)
    %b = call @id32(1)
    %r = add.i32 %a, %b [trap_s]
    ret %r
.endproc
