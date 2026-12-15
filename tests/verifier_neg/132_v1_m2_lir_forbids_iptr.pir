; MODE: LIR
; V1-M2: LIR forbids unlowered iptr type.
.target "x86_64-unknown-linux-gnu"

.proc export @f (%x: iptr) : iptr
entry:
    ret %x
.endproc
