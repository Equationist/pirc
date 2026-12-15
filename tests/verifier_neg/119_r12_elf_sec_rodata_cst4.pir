; R12: ELF predefined section .rodata.cst4 cannot be used as custom section
.target "x86_64-unknown-linux-gnu"

.rodata export @g, i32, section ".rodata.cst4"
    .i32 1
.enddata
