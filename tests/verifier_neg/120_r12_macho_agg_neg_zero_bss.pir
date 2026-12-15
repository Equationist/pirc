; R12: Aggregate global with float -0 in Mach-O __DATA,__bss
.target "aarch64-apple-darwin"

.type @S, struct
    .field f32
.endtype

.data export @g, @S, section "__DATA,__bss"
    .f32 -0.0
.enddata
