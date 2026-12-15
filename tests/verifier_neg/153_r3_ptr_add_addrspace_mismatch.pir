; MODE: LIR
; Regression (R3 Bug 2): ptr_add preserves base pointer address space (ptr<1> cannot be used as ptr<0>).
.target "x86_64-unknown-linux-gnu"

.proc export @bad (%a: ptr(1)) : ptr
entry:
    %p = ptr_add.i64 %a, 4
    ret %p
.endproc
