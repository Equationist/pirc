.target "x86_64-unknown-linux-gnu"

.proc export @f () : i32, section ".bss"
entry:
    ret 0
.endproc
