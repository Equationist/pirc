; EXPECT_FAIL: function !dbg attachment must reference a dbg_func record
.file 0, "bad.c"

.dbg_cu !cu, producer="pirc", lang="c99", dir=".", opt=0
.dbg_base !ti, name="i32", bits=32, enc=signed
.dbg_var !var, name="x", type=!ti, file=0, line=1, scope=!cu

.proc @f () : void, !dbg !var
entry:
    ret
.endproc
