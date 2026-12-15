; MODE: LIR
; Reject cc "c" multi-value return exceeding target abi_max_multi_ret_regs (2 on x86-64).
.target "x86_64-unknown-linux-gnu"

.proc export @foo () : (i64, i64, i64), cc "c"
entry:
    ret 0, 0, 0
.endproc
