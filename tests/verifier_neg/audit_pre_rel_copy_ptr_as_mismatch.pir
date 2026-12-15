; MODE: HIR
; copy.ptr must NOT silently mutate to copy.ptr(1) for a ptr(1) operand.
.target "avr-unknown-none"

.rodata @rom, i8, addrspace 1, align 1
    .i8 7
.enddata

.proc @f () : ptr
entry:
    %p = addr @rom
    %q = copy.ptr %p
    ret %q
.endproc
