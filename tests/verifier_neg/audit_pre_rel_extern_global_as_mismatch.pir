; MODE: HIR
; extern global with mismatched addrspace must not merge with definition.
.target "avr-unknown-none"

.rodata extern @g, i8, addrspace 1
.rodata @g, i8, align 1
    .i8 1
.enddata
