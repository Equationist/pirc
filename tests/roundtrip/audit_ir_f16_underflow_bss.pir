; Regression: .f16 literal underflowing to +0.0 is all-zero and valid in a .bss section.
.target "x86_64-unknown-linux-gnu"

.data @f16_zero_bss, f16, section ".bss", align 2
    .f16 1e-10
.enddata
