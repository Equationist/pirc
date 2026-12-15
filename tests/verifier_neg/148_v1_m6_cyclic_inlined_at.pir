; EXPECT_FAIL: cyclic inlined_at chain
.file 0, "bad.c"

.dbg_cu !cu, producer="pirc", lang="c99", dir=".", opt=0
.dbg_loc !l1, file=0, line=1, col=1, scope=!cu, inlined_at=!l2
.dbg_loc !l2, file=0, line=2, col=1, scope=!cu, inlined_at=!l1

.proc @f () : void
entry:
    ret
.endproc
