; OPT_LEVEL: -O2
; EXPECT_RET: 42
; EXPECT_LIR_CONTAINS: !inl_loc_5
; EXPECT_LIR_CONTAINS: !inl_loc_6
; Regression (R3 Bug 3): pir_opt_inline must probe existing mod->dbg_recs so
; synthesized !inl_loc_<N> metadata names never collide with user records.

.file 0, "t.c"

.dbg_cu !cu0, producer="pirc", lang="c99", dir="/tmp", opt=2
.dbg_base !t_i32, name="int", bits=32, enc=signed
.dbg_proc_type !t_fn0, ret=!t_i32, params=()
.dbg_proc !sp_m, name="main", link="main", file=0, line=10, type=!t_fn0, scope=!cu0
.dbg_loc !inl_loc_5, file=0, line=1, col=1, scope=!sp_m

.proc @helper (%x: i32) : i32, inline
entry:
    .loc 0, 2, 1
    %r = add.i32 %x, 1
    ret %r
.endproc

.proc export @main () : i32, !dbg !sp_m
entry:
    .loc 0, 11, 5, scope !sp_m
    %v = call @helper(41)
    ret %v
.endproc
