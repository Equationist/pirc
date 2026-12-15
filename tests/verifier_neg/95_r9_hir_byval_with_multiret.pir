; Reject mixing HIR byval(@S) with cc "c" multi-value return.
.target "aarch64-apple-darwin"

.type @S, struct
    .field i64
    .field i64
.endtype

.proc export @foo (%a: byval(@S)) : (i64, i64), cc "c"
entry:
    ret 0, 0
.endproc
