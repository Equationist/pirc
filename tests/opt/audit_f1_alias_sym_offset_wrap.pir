; OPT_LEVEL: -O2
; EXPECT_RET: 77
; EXPECT_LIR_CONTAINS: store.i32 111
; Regression: alias.c PIR_OPER_SYM must bound-check symbol offset before
; trusting stride_no_wrap so wrapping 64-bit offsets do not falsely return
; PIR_ALIAS_NO and let DSE delete a live store.

.data @g, array(4, i32), align 16
    .i32 10, 20, 30, 40
.enddata

.proc export @dse_sym_wrap (%i: i32) : i32, cc "c", noinline
entry:
    %p_hi = addr @g + 9223372036854775800
    %p_lo = addr @g - 9223372036854775804
    %ix = zext.i64 %i
    %off = mul.i64 %ix, 12
    %p1 = ptr_add.i64 %p_hi, %off
    store.i32 111, %p1, align 4
    %v = load.i32 %p_lo, align 4
    store.i32 222, %p1, align 4
    ret %v
.endproc

.proc export @main () : i32, cc "c"
entry:
    %p_hi = addr @g + 9223372036854775800
    %p_lo = addr @g - 9223372036854775804
    %one = const.i32 1
    %ix = zext.i64 %one
    %off = mul.i64 %ix, 12
    %p1 = ptr_add.i64 %p_hi, %off
    %eq = cmp_eq.ptr %p1, %p_lo
    %r = select.i32 %eq, 77, 1
    ret %r
.endproc
