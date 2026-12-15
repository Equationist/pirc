; Roundtrip test for PIR v1.0 V1-M6: all 14 structured dbg_* records,
; !dbg attachments, scoped/inlined loc, and dbg_declare/dbg_value expressions.

.file 0, "demo.rs"

.dbg_cu !cu0, producer="pirc-v1 1.0", lang="rust", dir="/src", opt=2
.dbg_namespace !ns0, name="math", parent=!cu0, file=0, line=1
.dbg_base !t_i32, name="i32", bits=32, enc=signed
.dbg_base !t_u8, name="u8", bits=8, enc=unsigned
.dbg_base !t_f64, name="f64", bits=64, enc=float
.dbg_base !t_bool, name="bool", bits=8, enc=bool
.dbg_derived !t_ptr, kind=ptr, base=!t_i32, bits=64
.dbg_derived !t_vptr, kind=ptr, base=void, bits=64
.dbg_derived !t_ci32, kind=const, base=!t_i32
.dbg_derived !t_td, kind=typedef, base=!t_i32, name="MyInt"
.dbg_array !t_arr, elem=!t_i32, len=10, lower=1
.dbg_subrange !t_rng, name="Pct", base=!t_i32, lo=0, hi=100
.dbg_composite !t_st, kind=struct, name="Point", bytes=8, align=4, file=0, line=5
    .dbg_member name="x", type=!t_i32, offset=0
    .dbg_member name="flags", type=!t_u8, offset=4, bit_offset=0, bit_size=3
.enddbg
.dbg_enum !t_en, name="Color", base=!t_u8, bytes=1, file=0, line=10
    .dbg_variant name="Red", value=0
    .dbg_variant name="Green", value=1
.enddbg
.dbg_enum !t_tu, name="OptionI32", base=!t_u8, bytes=8, file=0, line=12
    .dbg_variant name="None", disc=0, type=!t_u8, offset=0
    .dbg_variant name="Some", disc=1, type=!t_i32, offset=4
.enddbg
.dbg_proc_type !t_fn, ret=!t_i32, params=(!t_i32, !t_ptr)
.dbg_proc_type !t_vfn, ret=void, params=()
.dbg_global !gv_cnt, name="counter", type=!t_i32, file=0, line=15, scope=!ns0
.dbg_proc !sp_f, name="inc", link="inc", file=0, line=20, type=!t_fn, scope=!ns0
.dbg_scope !blk_f, parent=!sp_f, file=0, line=21, col=4
.dbg_loc !loc_c, file=0, line=22, col=8, scope=!blk_f
.dbg_var !v_x, name="x", type=!t_i32, file=0, line=20, scope=!sp_f, arg=1
.dbg_var !v_p, name="p", type=!t_ptr, file=0, line=20, scope=!sp_f, arg=2
.dbg_var !v_loc, name="tmp", type=!t_td, file=0, line=21, scope=!blk_f

.data export @counter, i32, align 4, !dbg !gv_cnt
    .i32 42
.enddata

.proc export @inc (%x: i32, %p: ptr) : i32, cc "c", nounwind, !dbg !sp_f
entry:
    .loc 0, 20, 1, scope !sp_f
    .dbg_value !v_x, %x
    .dbg_value !v_p, %p, deref, plus_const 4
    %slot = alloca i32, align 4
    .loc 0, 21, 5, scope !blk_f
    .dbg_declare !v_loc, %slot
    store.i32 %x, %slot, align 4
    .loc 0, 22, 9, scope !blk_f, inlined_at !loc_c
    %v = load.i32 %slot, align 4
    .dbg_value !v_loc, %v, piece 0, 32
    %r = add.i32 %v, 1
    ret %r
.endproc
