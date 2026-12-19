; MODE: LIR
; EXPECT_ERR: LIR forbids 'i128' in global
; Regression: typed extern global merged with untyped definition must still be verified in LIR.
.target "x86_64-unknown-linux-gnu"

.data extern @g, i128
.data @g, align 16
    .zero 16
.enddata
