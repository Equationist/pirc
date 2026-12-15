; MODE: HIR
; V1-M2: layout field exceeding explicit layout size is rejected.
.target "x86_64-unknown-linux-gnu"

.type @Bad, layout, size 16, align 8
    .at 0, i8
    .at 12, i64
.endtype

.proc export @f () : i32
entry:
    ret 0
.endproc
