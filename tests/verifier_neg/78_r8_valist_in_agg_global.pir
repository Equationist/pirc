; Reject aggregate global containing va_list
.target "aarch64-apple-darwin"

.type @HasVL, struct
    .field i64
    .field va_list
.endtype

.data @g, @HasVL, align 8
    .zero
.enddata

.proc export @f () : i64
entry:
    ret 0
.endproc
