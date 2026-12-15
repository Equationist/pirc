; Reject non-zero initializer placed in ELF nobits .bss section
.target "x86_64-unknown-linux-gnu"

.data @b, i64, section ".bss", align 8
    .i64 1
.enddata

.proc export @f () : i64
entry:
    ret 0
.endproc
