; OPT_LEVEL: -O2
; EXPECT_RET: 42
; Regression (OPT-3): DSE readonly-alloca promotion must disqualify memcpy
; when its return value (aliasing dst) has uses.

.rodata @ro, i32, align 4
    .i32 42
.enddata

.proc extern @memcpy (%dst: ptr, %src: ptr, %n: i64) : ptr, cc "c"

.proc export @main () : i32
entry:
    %buf = alloca i32, align 4
    %src = addr @ro
    %ret = call @memcpy(%buf, %src, 4)
    %v = load.i32 %ret, align 4
    ret %v
.endproc
