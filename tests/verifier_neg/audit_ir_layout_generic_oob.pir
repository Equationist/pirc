; MODE: HIR
; EXPECT_ERR: exceeds layout size
; Regression: generic .type @L, layout must verify field bounds against explicit_size.
.target "generic"

.type @BadLayout, layout, size 4, align 4
    .at 2, i32
.endtype
