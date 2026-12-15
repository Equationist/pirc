; Regression (R3 Bug 3): Duplicate debug record names must be rejected.
.file 0, "dup.c"

.dbg_cu !cu0, producer="pirc", lang="c99", dir=".", opt=0
.dbg_cu !cu0, producer="pirc", lang="c99", dir=".", opt=0

.proc @f () : void
entry:
    ret
.endproc
