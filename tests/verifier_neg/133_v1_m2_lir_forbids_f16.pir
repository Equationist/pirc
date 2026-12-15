; MODE: LIR
; V1-M2: LIR forbids unlowered f16 type.
.target "x86_64-unknown-linux-gnu"

.proc export @f (%x: f16) : f16
entry:
    ret %x
.endproc
