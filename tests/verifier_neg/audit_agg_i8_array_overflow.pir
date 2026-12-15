; Regression (Audit Issue 05): multi-string byte initializer overflowing array(3, i8) must be rejected.
.target "x86_64-unknown-linux-gnu"

.data @bad_str, array(3, i8), align 1
    .bytes "AB", "CD"
.enddata

.proc export @main () : i32, cc "c", nounwind
entry:
    ret 0
.endproc
