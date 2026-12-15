; OPT_LEVEL: -O2
; EXPECT_RET: 99
; Regression (OPT-2): DSE readonly-alloca promotion must not match or delete
; user-defined functions named @memcpy/@memmove.

.rodata @ro, i32, align 4
    .i32 42
.enddata
.data @side, i32, align 4
    .i32 0
.enddata

.proc @memcpy (%dst: ptr, %src: ptr, %n: i64) : ptr, noinline
entry:
    %p = addr @side
    store.i32 77, %p, align 4
    store.i32 99, %dst, align 4
    ret %dst
.endproc

.proc export @main () : i32
entry:
    %buf = alloca i32, align 4
    %src = addr @ro
    %unused = call @memcpy(%buf, %src, 4)
    %v = load.i32 %buf, align 4
    ret %v
.endproc
