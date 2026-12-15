; MODE: HIR
; V1-M2: Storing to AVR read-only Flash ptr<1> is rejected.
.target "avr-unknown-elf"

.rodata @rom, i16, addrspace 1, align 1
    .i16 42
.enddata

.proc export @f () : void
entry:
    %p = addr @rom
    store.i16 1, %p, align 1
    ret
.endproc
