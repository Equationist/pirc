.target "x86_64-unknown-linux-gnu"

.type @F32Pair, struct
    .field f32
    .field f32
.endtype
.type @TwoInts, struct
    .field i32
    .field i32
.endtype
.type @ArrInts, array, 3, i32

.rodata @f32_agg, @F32Pair, align 4
    .f32 1.23456788, -0.100000001
.enddata
.data @lead_z_struct, @TwoInts, align 4
    .zero
    .i32 42
.enddata
.data @lead_z_arr, @ArrInts, align 4
    .zero
    .i32 10, 20
.enddata
.data @base, array(4, i64), align 8
    .zero
.enddata
.rodata @rel_bare, align 8
    .ptr @base + 16
    .ptr @base - 8
.enddata

.proc export @sym_no_space () : ptr
entry:
    %p = addr @base - 16
    ret %p
.endproc

.proc export @unreach_bp (%cond: i8) : i32
entry:
    ret 0
dead_a (%x: i32):
    jmp dead_use
dead_b (%x: i32):
    ret %x
dead_use:
    ret %x
.endproc
