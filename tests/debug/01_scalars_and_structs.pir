; Automated debug test 01: scalars, derived types, struct + bitfield, enum, array, scopes, dbg_declare & dbg_value.
; Returns 0 on success.

.file 0, "01_scalars_and_structs.c"

.dbg_cu        !cu0, producer="pirc 1.0", lang="c99", dir="/tmp", opt=0
.dbg_base      !t_i32, name="int", bits=32, enc=signed
.dbg_base      !t_u32, name="unsigned int", bits=32, enc=unsigned
.dbg_base      !t_i64, name="long long", bits=64, enc=signed
.dbg_base      !t_f64, name="double", bits=64, enc=float
.dbg_derived   !t_ptr_i32, kind=ptr, base=!t_i32, bits=64
.dbg_derived   !t_ci32, kind=const, base=!t_i32
.dbg_derived   !t_myint, kind=typedef, base=!t_i32, name="MyInt"
.dbg_array     !t_arr4, elem=!t_i32, len=4, lower=0
.dbg_composite !t_packet, kind=struct, name="Packet", bytes=12, align=4, file=0, line=4
    .dbg_member name="x", type=!t_i32, offset=0
    .dbg_member name="y", type=!t_i32, offset=4
    .dbg_member name="flags", type=!t_u32, offset=8, bit_offset=0, bit_size=4
    .dbg_member name="tag", type=!t_u32, offset=8, bit_offset=4, bit_size=12
.enddbg
.dbg_enum      !t_color, name="Color", base=!t_i32, bytes=4, file=0, line=11
    .dbg_variant name="COLOR_RED", value=1
    .dbg_variant name="COLOR_GREEN", value=2
    .dbg_variant name="COLOR_BLUE", value=3
.enddbg
.dbg_proc_type !t_fn_calc, ret=!t_i32, params=(!t_myint, !t_i32)
.dbg_proc_type !t_fn_main, ret=!t_i32, params=()

.dbg_proc      !sp_calc, name="calc_packet", link="calc_packet", file=0, line=16, type=!t_fn_calc, scope=!cu0
.dbg_var       !v_px, name="px", type=!t_myint, file=0, line=16, scope=!sp_calc, arg=1
.dbg_var       !v_py, name="py", type=!t_i32, file=0, line=16, scope=!sp_calc, arg=2
.dbg_var       !v_pkt, name="pkt", type=!t_packet, file=0, line=17, scope=!sp_calc
.dbg_scope     !blk_inner, parent=!sp_calc, file=0, line=19, col=5
.dbg_var       !v_col, name="col", type=!t_color, file=0, line=19, scope=!blk_inner
.dbg_var       !v_total, name="total", type=!t_i32, file=0, line=20, scope=!blk_inner

.dbg_proc      !sp_main, name="main", link="main", file=0, line=28, type=!t_fn_main, scope=!cu0
.dbg_var       !v_arr, name="arr", type=!t_arr4, file=0, line=29, scope=!sp_main
.dbg_var       !v_ans, name="ans", type=!t_i32, file=0, line=30, scope=!sp_main

.type @Packet, struct, align 4
    .field i32
    .field i32
    .field i32
.endtype

.type @Arr4, array, 4, i32

.proc @calc_packet (%px: i32, %py: i32) : i32, cc "c", nounwind, noinline, !dbg !sp_calc
entry:
    %px_slot = alloca i32, align 4
    .dbg_declare !v_px, %px_slot
    store.i32 %px, %px_slot, align 4

    %py_slot = alloca i32, align 4
    .dbg_declare !v_py, %py_slot
    store.i32 %py, %py_slot, align 4

    %pkt = alloca @Packet, align 4
    .dbg_declare !v_pkt, %pkt
    %fx = field_ptr @Packet, %pkt, 0
    store.i32 %px, %fx, align 4
    %fy = field_ptr @Packet, %pkt, 1
    store.i32 %py, %fy, align 4
    %ff = field_ptr @Packet, %pkt, 2
    ; flags = 5 (bits 0..3), tag = 3 (bits 4..15) => 5 | (3 << 4) = 53
    store.i32 53, %ff, align 4

    %col_val = const.i32 2
    .dbg_value !v_col, %col_val

    .loc 0, 20, 5, scope !blk_inner
    %lx = load.i32 %px_slot, align 4
    %ly = load.i32 %py_slot, align 4
    %lf = load.i32 %ff, align 4
    %s1 = add.i32 %lx, %ly
    %s2 = add.i32 %s1, %lf
    %total = add.i32 %s2, %col_val
    .dbg_value !v_total, %total
    .loc 0, 22, 5, scope !sp_calc
    ret %total
.endproc

.proc export @main () : i32, cc "c", nounwind, !dbg !sp_main
entry:
    %arr = alloca @Arr4, align 4
    .dbg_declare !v_arr, %arr
    %e0 = elem_ptr i32, %arr, 0
    store.i32 10, %e0, align 4
    %e1 = elem_ptr i32, %arr, 1
    store.i32 20, %e1, align 4
    %e2 = elem_ptr i32, %arr, 2
    store.i32 30, %e2, align 4
    %e3 = elem_ptr i32, %arr, 3
    store.i32 40, %e3, align 4

    .loc 0, 30, 5, scope !sp_main
    %v0 = load.i32 %e0, align 4
    %v1 = load.i32 %e1, align 4
    %ans = call @calc_packet(%v0, %v1)
    .dbg_value !v_ans, %ans
    ; expected: 10 + 20 + 53 + 2 = 85
    .loc 0, 31, 5, scope !sp_main
    %diff = sub.i32 %ans, 85
    ret %diff
.endproc
