; OPT_LEVEL: -O2
; EXPECT_RET: 1
; EXPECT_LIR_CONTAINS: cmp_le_u.i32
; EXPECT_LIR_CONTAINS: .dbg_value !v_dead, undef
; EXPECT_LIR_FORBIDS: .dbg_value !v_live_call, undef
; Regression (pre-release B1): debug instructions (.dbg_value/.dbg_declare)
; must never block range-branch folding or other optimizations, dead debug
; operands must be sanitized to undef, and live-root call results must keep
; their debug value in DCE.
.target "aarch64-apple-darwin"

.file 0, "dbg_noninterf.c"
.dbg_cu !cu0, producer="pirc 1.0", lang="c99", dir="/src", opt=2
.dbg_base !t_i32, name="int", bits=32, enc=signed
.dbg_base !t_i8, name="bool", bits=8, enc=unsigned
.dbg_proc_type !t_fn, ret=!t_i32, params=(!t_i32)
.dbg_proc !sp_chk, name="in_range", link="in_range", file=0, line=2, type=!t_fn, scope=!cu0
.dbg_var !v_mid, name="mid_cond", type=!t_i8, file=0, line=3, scope=!sp_chk
.dbg_var !v_dead, name="dead_tmp", type=!t_i32, file=0, line=4, scope=!sp_chk
.dbg_var !v_live_call, name="live_call", type=!t_i32, file=0, line=5, scope=!sp_chk

.proc @side_effect (%x: i32) : i32, nounwind, noinline
entry:
    %r = add.i32 %x, 1
    ret %r
.endproc

.proc @in_range (%x: i32) : i32, nounwind, noinline, !dbg !sp_chk
entry:
    .loc 0, 3, 5, scope !sp_chk
    %lc = call @side_effect(%x)
    .dbg_value !v_live_call, %lc
    %dead = mul.i32 %x, 77
    .dbg_value !v_dead, %dead
    %c1 = cmp_ge_s.i32 %x, 10
    br %c1, mid, no
mid:
    %c2 = cmp_le_s.i32 %x, 20
    .dbg_value !v_mid, %c2
    br %c2, yes, no
yes:
    ret 1
no:
    ret 0
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @in_range(15)
    ret %r
.endproc
