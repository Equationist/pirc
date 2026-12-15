; Reject cyclic aggregate type with braced global initializer cleanly (no stack overflow)
.target "aarch64-apple-darwin"

.type @Cyc, struct
    .field @Cyc
.endtype

.data @g, @Cyc, align 1
    .bytes 0
.enddata

.proc export @f () : i64
entry:
    ret 0
.endproc
