; MODE: LIR
; Reject cc "c" multi-value return containing i64 on 32-bit RV32 target.
.target "riscv32-unknown-elf"

.proc export @f () : (i64, i32), cc "c"
entry:
    ret 0, 0
.endproc

.proc export @main () : i32
entry:
    ret 0
.endproc
