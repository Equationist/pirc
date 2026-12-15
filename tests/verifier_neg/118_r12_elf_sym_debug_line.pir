; R12: ELF symbol colliding with predefined section .debug_line
.target "x86_64-unknown-linux-gnu"

.data @".debug_line", i32
    .i32 1
.enddata
