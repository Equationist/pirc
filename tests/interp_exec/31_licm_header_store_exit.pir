; Regression test: LICM loop scalar promotion sinking a store located in the
; loop header (post-tested loop where header stores before branching to exit).
; Exit sink must store the post-store value, not the pre-store header param.
; EXPECT_RET: 0

.data @g_sum, i32, align 4
    .i32 0
.enddata
.data @g_i, i32, align 4
    .i32 5
.enddata

.proc export @main () : i32, cc "c"
entry:
    %psum = addr @g_sum
    %pi = addr @g_i
    store.i32 0, %psum, align 4
    store.i32 5, %pi, align 4
    jmp loop
loop:
    %s0 = load.i32 %psum, align 4
    %i0 = load.i32 %pi, align 4
    %s1 = mul.i32 %s0, 10
    %s2 = add.i32 %s1, %i0
    store.i32 %s2, %psum, align 4
    %done = cmp_eq.i32 %i0, 1
    br %done, exit, latch
latch:
    %i1 = sub.i32 %i0, 1
    store.i32 %i1, %pi, align 4
    jmp loop
exit:
    %res = load.i32 %psum, align 4
    %ok = cmp_eq.i32 %res, 54321
    br %ok, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
