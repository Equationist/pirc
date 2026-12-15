; MODE: HIR
; EXPECT_LIR_FORBIDS: invoke
; EXPECT_LIR_FORBIDS: resume
; EXPECT_LIR_FORBIDS: @__pir_setjmp
; EXPECT_LIR_FORBIDS: @__pir_exc_head
.target "aarch64-apple-darwin"

.sig @SafeSig (i32) : i32, cc "c", nounwind

.proc extern @safe_fn (%x: i32) : i32, cc "c", nounwind

.proc export @both_downgrade (%x: i32, %cb: ptr) : i32, cc "c"
entry:
    invoke @safe_fn(%x), then next(ret), unwind dead1(exn)
next (%v1: i32):
    invoke_indirect @SafeSig, %cb(%v1), then done(ret), unwind dead2(exn)
done (%v2: i32):
    ret %v2
dead1 (%e1: ptr):
    resume %e1
dead2 (%e2: ptr):
    resume %e2
.endproc
