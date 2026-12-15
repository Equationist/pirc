; MODE: LIR
; R12: Reject cc "c" multi-value return exceeding target abi_max_multi_ret_regs (2 on RV32).
.target "riscv32-unknown-linux-gnu"

.proc export @callee () : (i32, i32, i32), cc "c"
e:
    ret 1, 2, 3
.endproc
