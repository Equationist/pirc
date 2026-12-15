; Regression (Audit Issue 06): .ptr null in a union with no ptr member must be rejected.
.target "x86_64-unknown-linux-gnu"

.type @NoPtrUnion, union
    .field i32
    .field f64
.endtype

.data @bad_union, @NoPtrUnion, align 8
    .ptr null
.enddata

.proc export @main () : i32, cc "c", nounwind
entry:
    ret 0
.endproc
