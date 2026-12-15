; MODE: HIR
; Inline @sym operand must carry its global address space and reject stores to readonly_addrspace.
.target "avr-unknown-elf"

.rodata @rom, addrspace 1, align 2
    .i16 42
.enddata

.proc @f () : void
entry:
    store.i16 1, @rom, align 2
    ret
.endproc
