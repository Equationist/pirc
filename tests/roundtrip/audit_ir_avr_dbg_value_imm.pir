; Regression: untyped integer literal in .dbg_value uses target pointer-int width (i16 on AVR, not hardcoded i64).
.target "avr-unknown-none"

.file 0, "avr_dbg.c"
.dbg_cu !cu0, producer="pirc-test", lang="C99", dir="/tmp", opt=0
.dbg_base !ti16, name="int", bits=16, enc=signed
.dbg_proc_type !ft0, ret=!ti16, params=()
.dbg_proc !fn0, name="f", file=0, line=1, type=!ft0, scope=!cu0
.dbg_var !v0, name="x", type=!ti16, file=0, line=2, scope=!fn0

.proc @f () : i16, !dbg !fn0
entry:
    .dbg_value !v0, 42
    ret 0
.endproc
