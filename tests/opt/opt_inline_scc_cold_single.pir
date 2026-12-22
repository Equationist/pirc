; OPT_LEVEL: -O3
; EXPECT_LIR_NOT_CONTAINS: call @single_loop_helper
; EXPECT_LIR_CONTAINS: call @cold_err_helper
; EXPECT_LIR_CONTAINS: call @mut_a
; EXPECT_RET: 42
; Verifies Phase 1A inliner invariants:
;  1. Single-caller internal looping helper inlines into an exported multi-caller dispatcher.
;  2. Cold/error blocks ending in trap do not inline non-trivial error helpers.
;  3. Mutually recursive callees (mut_a <-> mut_b) called from a third function do not
;     ping-pong inline into an exponential code-size blowup.

.proc @single_loop_helper (%n: i32) : i32, cc "c"
entry:
    jmp loop(0, 0)
loop (%i: i32, %acc: i32):
    %cond = cmp_lt_s.i32 %i, %n
    br %cond, body, done
body:
    %acc1 = add.i32 %acc, %i
    %i1 = add.i32 %i, 1
    jmp loop(%i1, %acc1)
done:
    ret %acc
.endproc

.proc @cold_err_helper (%x: i32) : i32, cc "c"
entry:
    %a = add.i32 %x, 1
    %b = mul.i32 %a, 3
    %c = xor.i32 %b, 17
    %d = add.i32 %c, 5
    %e = mul.i32 %d, 7
    %f = add.i32 %e, 11
    %g = xor.i32 %f, 23
    %h = add.i32 %g, 13
    %k = mul.i32 %h, 9
    %m = add.i32 %k, 19
    ret %m
.endproc

.proc @mut_a (%n: i32) : i32, cc "c"
entry:
    %z = cmp_le_s.i32 %n, 0
    br %z, base, rec
base:
    ret 0
rec:
    %n1 = sub.i32 %n, 1
    %r = call @mut_b(%n1)
    %out = add.i32 %r, 2
    ret %out
.endproc

.proc @mut_b (%n: i32) : i32, cc "c"
entry:
    %z = cmp_le_s.i32 %n, 0
    br %z, base, rec
base:
    ret 1
rec:
    %n1 = sub.i32 %n, 1
    %r = call @mut_a(%n1)
    %out = add.i32 %r, 3
    ret %out
.endproc

; Exported dispatcher called twice from @main, large enough (>64 insts) or with multiple
; calls so it is not itself inlined into @main; must still inline @single_loop_helper
; while keeping @cold_err_helper out of the trap block and not exploding @mut_a/@mut_b.
.proc export @dispatch (%n: i32, %bad: i32) : i32, cc "c", noinline
entry:
    %is_bad = cmp_ne.i32 %bad, 0
    br %is_bad, err_blk, ok_blk
err_blk:
    %e = call @cold_err_helper(%n)
    trap
ok_blk:
    %s = call @single_loop_helper(%n)
    %m = call @mut_a(5)
    %r = add.i32 %s, %m
    ret %r
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; dispatch(4, 0): single_loop_helper(4) = 0+1+2+3 = 6; mut_a(5) = 2+3+2+3+2+1 = 13 -> 19
    ; dispatch(5, 0): single_loop_helper(5) = 10; mut_a(5) = 13 -> 23
    ; 19 + 23 = 42
    %a = call @dispatch(4, 0)
    %b = call @dispatch(5, 0)
    %sum = add.i32 %a, %b
    ret %sum
.endproc
