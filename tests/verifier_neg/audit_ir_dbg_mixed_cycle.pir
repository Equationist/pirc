; MODE: HIR
; EXPECT_ERR: cyclic
; Regression: cross-kind debug type cycle (.dbg_derived -> .dbg_array -> .dbg_subrange -> .dbg_enum -> .dbg_derived) must be rejected.
.target "x86_64-unknown-linux-gnu"

.file 0, "t.c"
.dbg_derived !t0, kind=const, base=!t1
.dbg_array !t1, elem=!t2, len=2
.dbg_subrange !t2, name="R", base=!t3, lo=0, hi=1
.dbg_enum !t3, name="E", base=!t0, bytes=4, file=0, line=1
    .dbg_variant name="A", value=0
.enddbg
