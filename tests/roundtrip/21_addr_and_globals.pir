.target "x86_64-unknown-linux-gnu"

.rodata @ro_bytes, align 4
    .bytes "hi\t\x01\0", 255, 10
.enddata
.data export @counter, i32, align 4
    .i32 42
.enddata
.data weak @shared, i64, align 8
    .i64 -1
.enddata
.data @arena, array(65536, i8), align 16
    .zero
.enddata
.rodata export @init_fn, section ".init_array", align 8
    .ptr @read_globals
.enddata
.rodata @reloc_neg, align 8
    .ptr @arena + 16
    .ptr @arena - 8
.enddata

.proc export @read_globals () : i64
entry:
    %p0 = addr @counter
    %p1 = addr @ro_bytes
    %p2 = addr @shared
    %v0 = load.i32 %p0, align 4
    %v1 = load.i8 %p1, align 1
    %v2 = load.i64 %p2, align 8
    %e0 = zext.i64 %v0
    %e1 = zext.i64 %v1
    %s0 = add.i64 %e0, %e1
    %s1 = add.i64 %s0, %v2
    ret %s1
.endproc
