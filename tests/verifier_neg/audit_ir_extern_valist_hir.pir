; MODE: HIR
; EXPECT_ERR: aggregate type cannot contain va_list
; Regression: typed extern global containing va_list merged with untyped definition must fail verification.
.target "x86_64-unknown-linux-gnu"

.type @HasVa, struct
    .field va_list
.endtype

.data extern @g, @HasVa
.data @g, align 8
    .zero 32
.enddata
