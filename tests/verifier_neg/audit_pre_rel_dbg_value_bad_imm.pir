; MODE: HIR
; dbg_value immediate operand out of range for its explicit i8 type must be rejected.
.target "x86_64-unknown-linux-gnu"
.file 0, "t.c"

.dbg_cu !cu, producer="pirc", lang="c99", dir=".", opt=0
.dbg_base !t_i8, name="char", bits=8, enc=signed
.dbg_proc_type !ft, ret=void, params=()
.dbg_proc !sp, name="f", file=0, line=1, type=!ft, scope=!cu
.dbg_var !v, name="x", type=!t_i8, file=0, line=2, scope=!sp

.proc @f () : void, !dbg !sp
entry:
    .dbg_value !v, 999: i8
    ret
.endproc
