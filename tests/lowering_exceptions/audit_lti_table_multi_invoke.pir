; MODE: HIR
; EXTRA_FLAGS: --unwind=table
; EXPECT_RET: 0
; EXPECT_LIR_CONTAINS: @__pir_lsda_
; EXPECT_LIR_CONTAINS: @__pir_setjmp
; EXPECT_LIR_CONTAINS: @__pir_unwind_resume
; EXPECT_LIR_FORBIDS: invoke
; EXPECT_LIR_FORBIDS: resume
; Regression: --interp --unwind=table must dispatch multi-invoke lpad_id > 1
; and keep/unlink tagged table frames properly across nested invoke + rethrow.
.target "aarch64-unknown-linux-gnu"

.data @exc_tag1, i32
    .i32 101
.enddata
.data @exc_tag2, i32
    .i32 202
.enddata

.proc @maybe_throw (%should_throw: i32, %tag_ptr: ptr) : i32, cc "c"
entry:
    %c = cmp_ne.i32 %should_throw, 0
    br %c, do_throw, do_ok
do_throw:
    resume %tag_ptr
do_ok:
    ret 10
.endproc

; Test 1: two sequential invokes where the first succeeds and the second throws.
.proc @seq_multi_invoke () : i32, cc "c"
entry:
    %t1 = addr @exc_tag1
    %t2 = addr @exc_tag2
    invoke @maybe_throw(0, %t1), then after_first(ret), unwind catch1(exn)
after_first (%v1: i32):
    invoke @maybe_throw(1, %t2), then after_second(ret), unwind catch2(exn)
after_second (%v2: i32):
    %s = add.i32 %v1, %v2
    ret %s
catch1 (%e1: ptr):
    ret -1
catch2 (%e2: ptr):
    %code = load.i32 %e2, align 4
    %sum = add.i32 %v1, %code
    ret %sum
.endproc

; Test 2 helper: catches inner throw, verifies payload, then rethrows to caller.
.proc @inner_catch_rethrow () : i32, cc "c"
entry:
    %t1 = addr @exc_tag1
    invoke @maybe_throw(1, %t1), then ok_in(ret), unwind catch_in(exn)
ok_in (%v: i32):
    ret %v
catch_in (%e: ptr):
    %t2 = addr @exc_tag2
    resume %t2
.endproc

.proc export @main () : i32, cc "c"
entry:
    %r1 = call @seq_multi_invoke()
    %ok1 = cmp_eq.i32 %r1, 212
    br %ok1, run_nested, fail1
run_nested:
    invoke @inner_catch_rethrow(), then fail2(ret), unwind outer_catch(exn)
outer_catch (%e: ptr):
    %code = load.i32 %e, align 4
    %ok2 = cmp_eq.i32 %code, 202
    %rc = select.i32 %ok2, 0, 3
    ret %rc
fail1:
    ret 1
fail2 (%v: i32):
    ret 2
.endproc
