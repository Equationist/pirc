; EXPECT_FAIL: undefined debug metadata reference
.file 0, "bad.c"

.dbg_proc_type !t_fn, ret=void, params=()
.dbg_proc !sp, name="f", file=0, line=1, type=!t_fn, scope=!missing_cu

.proc @f () : void, !dbg !sp
entry:
    ret
.endproc
