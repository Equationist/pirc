; MODE: HIR
; ptr_add on ptr(1) passed to a block param expecting ptr(0) must be rejected.
.target "avr-unknown-none"

.rodata @rom, i8, addrspace 1, align 1
    .i8 7
.enddata

.proc @f () : ptr
entry:
    %p = addr @rom
    %q = ptr_add.i16 %p, 0
    jmp target(%q)
target (%x: ptr):
    ret %x
.endproc
