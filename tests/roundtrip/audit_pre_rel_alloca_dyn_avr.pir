; MODE: HIR
; Regression (pre-release A1): alloca_dyn and inttoptr untyped & typed literals on 16-bit target.
.target "avr-unknown-none"

.proc export @f () : ptr
entry:
    %a = alloca_dyn 16, align 2
    %b = alloca_dyn 8: i16, align 2
    %p = inttoptr.ptr 32
    ret %a
.endproc
