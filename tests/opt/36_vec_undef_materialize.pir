; OPT_LEVEL: -O2
; EXPECT_RET: 63
; EXPECT_LIR_FORBIDS: const.v4i32
; Regression (R2 BUG-2): vector undef must be materialized via splat.<vec> undef,
; never illegal const.<vec> undef, across mem2reg, inline, merge_single_pred, and loop_rotate.

.proc @test_mem2reg () : i32, noinline
entry:
    %s = alloca v4i32, align 16
    store.v4i32 undef, %s, align 16
    %z = splat.v4i32 7
    store.v4i32 %z, %s, align 16
    %v = load.v4i32 %s, align 16
    %r = extract.v4i32 %v, 0
    ret %r
.endproc

.proc @helper_inl (%v: v4i32, %flag: i8) : i32
entry:
    %z = splat.v4i32 42
    %e0 = extract.v4i32 %v, 0
    %e1 = extract.v4i32 %z, 0
    %r = select.i32 %flag, %e0, %e1
    ret %r
.endproc

.proc @test_inline () : i32, noinline
entry:
    %r = call @helper_inl(undef, 0)
    ret %r
.endproc

.proc @test_merge () : i32, noinline
entry:
    jmp next(undef)
next (%v: v4i32):
    ret 9
.endproc

.proc @test_rotate () : i32, noinline
entry:
    %z = splat.v4i32 5
    jmp hdr(0, %z, 0)
hdr (%i: i32, %v: v4i32, %acc: i32):
    %c = cmp_lt_s.i32 %i, 1
    br %c, body, exit
body:
    %e = extract.v4i32 %v, 0
    %a1 = add.i32 %acc, %e
    %i1 = add.i32 %i, 1
    jmp hdr(%i1, undef, %a1)
exit:
    ret %acc
.endproc

.proc export @main () : i32
entry:
    %r0 = call @test_mem2reg()
    %r1 = call @test_inline()
    %r2 = call @test_merge()
    %r3 = call @test_rotate()
    %s0 = add.i32 %r0, %r1
    %s1 = add.i32 %r2, %r3
    %sum = add.i32 %s0, %s1
    ret %sum
.endproc
