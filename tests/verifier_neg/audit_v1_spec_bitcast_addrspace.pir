; MODE: HIR
; bitcast cannot change pointer address space (must use addrspacecast).
.target "avr-unknown-elf"

.proc @f (%p: ptr(1)) : ptr
entry:
    %q = bitcast.ptr %p
    ret %q
.endproc
