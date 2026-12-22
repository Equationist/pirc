; OPT_LEVEL: -O2
; EXPECT_RET: 0
; EXPECT_LIR_FORBIDS: call @__pir_setjmp
; EXPECT_LIR_FORBIDS: addr @__pir_exc_head
; Tests post-inline interprocedural nounwind propagation and dead shadow-stack
; setjmp elimination when an inlined invoke callee only raises locally via resume
; (verifying both non-throwing and caught-exception execution paths).

.target "aarch64-apple-darwin"

.rodata @exc_tag, align 8
    .i64 0x1234
.enddata

; 1. Callee whose throwing branch becomes dead after GVN constant/range folding
;    (must be inferred nounwind post-opt so caller eliminates __pir_setjmp).
.proc @provably_safe_leaf (%x: i32) : i32, cc "internal", noinline
entry:
    %m = and.i32 %x, 15
    %bad = cmp_gt_s.i32 %m, 20
    br %bad, fail, ok
fail:
    %t = addr @exc_tag
    resume %t
ok:
    %r = add.i32 %m, 1
    ret %r
.endproc

; 2. Small helper that genuinely raises when %x < 0 (will be inlined into caller's
;    invoke region; local unwind_resume collapses directly to local catch_blk!).
.proc @checked_inc (%x: i32) : i32, cc "internal"
entry:
    %neg = cmp_lt_s.i32 %x, 0
    br %neg, fail, ok
fail:
    %t = addr @exc_tag
    resume %t
ok:
    %r = add.i32 %x, 10
    ret %r
.endproc

.proc @caller_local_catch (%x: i32) : i32, cc "c", noinline
entry:
    invoke @checked_inc(%x), then ok1(ret), unwind caught(exn)
ok1 (%v1: i32):
    invoke @provably_safe_leaf(%v1), then ok2(ret), unwind caught(exn)
ok2 (%v2: i32):
    ret %v2
caught (%e: ptr):
    %t = addr @exc_tag
    %eq = cmp_eq.ptr %e, %t
    %rv = select.i32 %eq, -99, -1
    ret %rv
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; Non-throwing path: checked_inc(5) = 15, provably_safe_leaf(15) = (15 & 15) + 1 = 16
    %a = call @caller_local_catch(5)
    ; Throwing path: checked_inc(-3) raises @exc_tag -> caught locally -> returns -99
    %b = call @caller_local_catch(-3)
    %ok1 = cmp_eq.i32 %a, 16
    %ok2 = cmp_eq.i32 %b, -99
    %ok = and.i8 %ok1, %ok2
    %rv = select.i32 %ok, 0, 1
    ret %rv
.endproc
