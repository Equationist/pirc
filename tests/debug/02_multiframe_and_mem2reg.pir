; Automated debug test 02: multi-frame call stack (main -> outer -> inner),
; mem2reg promotion of .dbg_declare -> .dbg_value at -O2, and live lldb inspection.
; Returns 0 on success.

.file 0, "02_multiframe_and_mem2reg.c"

.dbg_cu        !cu0, producer="pirc 1.0", lang="c99", dir="/tmp", opt=0
.dbg_base      !t_i32, name="int", bits=32, enc=signed
.dbg_proc_type !t_fn_inner, ret=!t_i32, params=(!t_i32, !t_i32)
.dbg_proc_type !t_fn_outer, ret=!t_i32, params=(!t_i32)
.dbg_proc_type !t_fn_main, ret=!t_i32, params=()

.dbg_proc      !sp_inner, name="inner", link="inner", file=0, line=4, type=!t_fn_inner, scope=!cu0
.dbg_var       !v_a, name="a", type=!t_i32, file=0, line=4, scope=!sp_inner, arg=1
.dbg_var       !v_b, name="b", type=!t_i32, file=0, line=4, scope=!sp_inner, arg=2
.dbg_var       !v_sum, name="sum", type=!t_i32, file=0, line=5, scope=!sp_inner

.dbg_proc      !sp_outer, name="outer", link="outer", file=0, line=12, type=!t_fn_outer, scope=!cu0
.dbg_var       !v_n, name="n", type=!t_i32, file=0, line=12, scope=!sp_outer, arg=1
.dbg_var       !v_adj, name="adj", type=!t_i32, file=0, line=13, scope=!sp_outer

.dbg_proc      !sp_main, name="main", link="main", file=0, line=20, type=!t_fn_main, scope=!cu0
.dbg_var       !v_res, name="res", type=!t_i32, file=0, line=21, scope=!sp_main

.proc @inner (%a: i32, %b: i32) : i32, cc "c", nounwind, noinline, !dbg !sp_inner
entry:
    ; Parameter homing and local initialization prior to first post-prologue .loc
    ; so `b inner` stops with `a`, `b`, and `sum` all live and initialized at -O0 and -O2.
    %a_slot = alloca i32, align 4
    .dbg_declare !v_a, %a_slot
    store.i32 %a, %a_slot, align 4

    %b_slot = alloca i32, align 4
    .dbg_declare !v_b, %b_slot
    store.i32 %b, %b_slot, align 4

    %sum_slot = alloca i32, align 4
    .dbg_declare !v_sum, %sum_slot
    %a0 = load.i32 %a_slot, align 4
    %b0 = load.i32 %b_slot, align 4
    %s0 = add.i32 %a0, %b0
    store.i32 %s0, %sum_slot, align 4

    .loc 0, 6, 5, scope !sp_inner
    ; Use a, b, and sum after prologue_end so all three remain live at -O2 too!
    %a1 = load.i32 %a_slot, align 4
    %b1 = load.i32 %b_slot, align 4
    %s1 = load.i32 %sum_slot, align 4
    %t1 = mul.i32 %s1, 2
    %t2 = add.i32 %t1, %a1
    %out = sub.i32 %t2, %b1
    .loc 0, 7, 5, scope !sp_inner
    ret %out
.endproc

.proc @outer (%n: i32) : i32, cc "c", nounwind, noinline, !dbg !sp_outer
entry:
    %n_slot = alloca i32, align 4
    .dbg_declare !v_n, %n_slot
    store.i32 %n, %n_slot, align 4

    %adj_slot = alloca i32, align 4
    .dbg_declare !v_adj, %adj_slot
    %n0 = load.i32 %n_slot, align 4
    %adj0 = add.i32 %n0, 8
    store.i32 %adj0, %adj_slot, align 4

    .loc 0, 14, 5, scope !sp_outer
    %arg_a = load.i32 %n_slot, align 4
    %arg_b = load.i32 %adj_slot, align 4
    %r = call @inner(%arg_a, %arg_b)
    .loc 0, 15, 5, scope !sp_outer
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind, !dbg !sp_main
entry:
    .loc 0, 21, 5, scope !sp_main
    %res = call @outer(17)
    .dbg_value !v_res, %res
    ; inner(17, 25): sum=42, out = 42*2 + 17 - 25 = 76
    .loc 0, 22, 5, scope !sp_main
    %diff = sub.i32 %res, 76
    ret %diff
.endproc
