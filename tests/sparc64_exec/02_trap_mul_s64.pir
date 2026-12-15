.target "sparc64-unknown-elf"

.proc @id64 (%x: i64) : i64, cc "c", nounwind
entry:
    ret %x
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %a = call @id64(4294967296)
    %b = call @id64(2147483648)
    %r = mul.i64 %a, %b [trap_s]
    %z = trunc.i32 %r
    ret %z
.endproc
