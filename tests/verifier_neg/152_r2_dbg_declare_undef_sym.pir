; Regression (R2 BUG-6): dbg_declare must reject undefined @symbol operands.
.file 0, "t.c"

.dbg_cu !cu, producer="p", lang="c", dir="/", opt=0
.dbg_base !ti, name="i32", bits=32, enc=signed
.dbg_proc_type !tf, ret=!ti, params=()
.dbg_proc !sp, name="main", file=0, line=1, type=!tf, scope=!cu
.dbg_var !vx, name="x", type=!ti, file=0, line=1, scope=!sp

.proc export @main () : i32, !dbg !sp
entry:
    .dbg_declare !vx, @does_not_exist
    ret 0
.endproc
