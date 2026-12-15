.target "x86_64-unknown-linux-gnu"

.type @Buf, array, 256, i8
.type @Inner, packed
    .field i8
    .field i16
.endtype
.type @Val, union
    .field i32
    .field f32
    .field @Inner
.endtype
.type @Outer, struct
    .field @Buf
    .field @Val
.endtype

.proc export @touch_nested (%i: i64) : i8
entry:
    %o = alloca @Outer, align 4
    %bp = field_ptr @Outer, %o, 0
    %ep = elem_ptr i8, %bp, %i
    store.i8 7, %ep, align 1
    %vp = field_ptr @Outer, %o, 1
    %ip = field_ptr @Val, %vp, 2
    %f0 = field_ptr @Inner, %ip, 0
    %v = load.i8 %f0, align 1
    ret %v
.endproc
