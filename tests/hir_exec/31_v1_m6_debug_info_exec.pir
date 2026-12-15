; EXPECT: 0
; End-to-end execution test with full PIR v1.0 structured debug info (V1-M6).

.file 0, "v1_m6_exec.c"

.dbg_cu !cu0, producer="pirc-test 1.0", lang="c99", dir="/tmp", opt=2
.dbg_namespace !ns0, name="demo", parent=!cu0, file=0, line=1
.dbg_base !t_i32, name="int", bits=32, enc=signed
.dbg_derived !t_ptr, kind=ptr, base=!t_i32, bits=64
.dbg_composite !t_pair, kind=struct, name="Pair", bytes=8, align=4, file=0, line=3
    .dbg_member name="a", type=!t_i32, offset=0
    .dbg_member name="b", type=!t_i32, offset=4
.enddbg
.dbg_enum !t_en, name="Kind", base=!t_i32, bytes=4, file=0, line=6
    .dbg_variant name="K_A", value=1
    .dbg_variant name="K_B", value=2
.enddbg
.dbg_proc_type !t_fn1, ret=!t_i32, params=(!t_i32)
.dbg_proc_type !t_fn0, ret=!t_i32, params=()
.dbg_global !gv_g, name="g_val", type=!t_i32, file=0, line=9, scope=!cu0
.dbg_proc !sp_hlp, name="helper", link="helper", file=0, line=12, type=!t_fn1, scope=!ns0
.dbg_var !v_arg, name="n", type=!t_i32, file=0, line=12, scope=!sp_hlp, arg=1
.dbg_var !v_acc, name="acc", type=!t_i32, file=0, line=13, scope=!sp_hlp
.dbg_var !v_dead, name="unused", type=!t_i32, file=0, line=14, scope=!sp_hlp
.dbg_proc !sp_m, name="main", link="main", file=0, line=22, type=!t_fn0, scope=!cu0
.dbg_scope !blk_m, parent=!sp_m, file=0, line=23, col=4
.dbg_var !v_res, name="res", type=!t_i32, file=0, line=23, scope=!blk_m

.data @g_val, i32, align 4, !dbg !gv_g
    .i32 10
.enddata

.proc @helper (%n: i32) : i32, nounwind, inline, !dbg !sp_hlp
entry:
    .loc 0, 12, 1, scope !sp_hlp
    .dbg_value !v_arg, %n
    %slot = alloca i32, align 4
    .dbg_declare !v_acc, %slot
    store.i32 %n, %slot, align 4
    .loc 0, 14, 5, scope !sp_hlp
    %dead = mul.i32 %n, 777
    .dbg_value !v_dead, %dead
    %v = load.i32 %slot, align 4
    %r = add.i32 %v, 32
    store.i32 %r, %slot, align 4
    %out = load.i32 %slot, align 4
    ret %out
.endproc

.proc export @main () : i32, !dbg !sp_m
entry:
    .loc 0, 23, 5, scope !blk_m
    %gp = addr @g_val
    %gv = load.i32 %gp, align 4
    %r = call @helper(%gv)
    .dbg_value !v_res, %r
    .loc 0, 25, 5, scope !blk_m
    %ok = cmp_eq.i32 %r, 42
    br %ok, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
