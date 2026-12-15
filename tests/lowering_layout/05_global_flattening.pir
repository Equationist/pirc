; MODE: HIR
; EXPECT_LAYOUT: @Point size=8 align=4 offsets=0,4
; EXPECT_GLOBAL_LIR: @g_arr bytes=64 align=4 zeroinit
; EXPECT_GLOBAL_LIR: @g_point bytes=8 align=4 zeroinit
.target "x86_64-unknown-linux-gnu"

.type @Point, struct
    .field i32
    .field i32
.endtype

.data @g_arr, array(16, i32), align 4
    .zero
.enddata
.data @g_point, @Point, align 4
    .zero
.enddata

.proc export @probe () : i32
entry:
    %gp = addr @g_point
    %yp = field_ptr @Point, %gp, 1
    store.i32 12, %yp, align 4
    %v = load.i32 %yp, align 4
    ret %v
.endproc
