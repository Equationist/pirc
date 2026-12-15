; OPT_LEVEL: -O2
; CHECK-NOT: alloca.ptr
; CHECK: .dbg_value !v_acc
; CHECK: .dbg_value !v_dead, undef
; CHECK: inlined_at !inl_loc_

.file 0, "opt_dbg.c"

.dbg_cu !cu0, producer="pirc-opt 1.0", lang="c99", dir="/src", opt=2
.dbg_base !t_i32, name="int", bits=32, enc=signed
.dbg_proc_type !t_fn, ret=!t_i32, params=(!t_i32)
.dbg_proc !sp_add, name="add_one", link="add_one", file=0, line=2, type=!t_fn, scope=!cu0
.dbg_var !v_acc, name="acc", type=!t_i32, file=0, line=3, scope=!sp_add
.dbg_var !v_dead, name="dead", type=!t_i32, file=0, line=4, scope=!sp_add
.dbg_proc !sp_top, name="top", link="top", file=0, line=10, type=!t_fn, scope=!cu0

.proc @add_one (%x: i32) : i32, nounwind, inline, !dbg !sp_add
entry:
    .loc 0, 3, 5, scope !sp_add
    %slot = alloca i32, align 4
    .dbg_declare !v_acc, %slot
    store.i32 %x, %slot, align 4
    %d = mul.i32 %x, 999
    .dbg_value !v_dead, %d
    %v = load.i32 %slot, align 4
    %r = add.i32 %v, 1
    ret %r
.endproc

.proc export @top (%n: i32) : i32, nounwind, !dbg !sp_top
entry:
    .loc 0, 11, 5, scope !sp_top
    %r = call @add_one(%n)
    ret %r
.endproc
