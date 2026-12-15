; OPT_LEVEL: -O2
; EXPECT_RET: 42
; EXPECT_IN_LOOP: store.i32
; Regression (pre-release B1): LICM Case B must not sink an observable store
; out of a loop header when a trapping instruction precedes the store in the
; same header (iteration 1's store must be visible if iteration 2 traps).
.target "aarch64-apple-darwin"

.data @g_sink, i32, align 4
    .i32 0
.enddata

.proc @loop_with_header_trap (%n: i32, %d: i32) : i32, nounwind, noinline
entry:
    %p = addr @g_sink
    jmp loop(0)
loop(%i: i32):
    %q = div_s.i32 100, %d
    %old = load.i32 %p, align 4
    %nv = add.i32 %old, %q
    store.i32 %nv, %p, align 4
    %ni = add.i32 %i, 1
    %c = cmp_lt_s.i32 %ni, %n
    br %c, loop(%ni), exit
exit:
    %res = load.i32 %p, align 4
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %v = call @loop_with_header_trap(2, 5)
    %r = add.i32 %v, 2
    ret %r
.endproc
