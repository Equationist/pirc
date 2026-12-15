; Regression (Audit Bug G3): non-zero initializer on a layout type with
; overlapping non-empty fields must be rejected by verification (use .zero
; or untyped raw data instead).
.target "x86_64-unknown-linux-gnu"

.type @Ov, layout, size 8, align 4
    .at 0, i32
    .at 2, i32
.endtype

.data @bad_ov, @Ov, align 4
    .i32 1, 2
.enddata

.proc export @main () : i32, cc "c", nounwind
entry:
    ret 0
.endproc
