; MODE: HIR
; Regression (pre-release A1): alloca_dyn and inttoptr untyped & typed literals on 32-bit target.
.target "riscv32-unknown-linux-gnu"

.proc export @f () : ptr
entry:
    %a = alloca_dyn 32, align 8
    %b = alloca_dyn 64: i32, align 8
    %p = inttoptr.ptr 4096
    ret %a
.endproc
