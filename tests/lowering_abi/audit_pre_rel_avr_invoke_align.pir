; MODE: HIR
; Regression for pre-release audit: AVR shadow-stack exception lowering must use
; align 1 (ptr_align) on all exc_fr / __pir_exc_head loads & stores, and declare
; @__pir_setjmp with returns_twice unconditionally.
; EXPECT_LIR_CONTAINS: alloca.ptr 36, align 1
; EXPECT_LIR_CONTAINS: returns_twice
; EXPECT_LIR_FORBIDS: align 2
; EXPECT_LIR_FORBIDS: invoke
.target "avr-unknown-elf"

.proc extern @risky (%x: i16) : i16, cc "c"

.proc export @avr_catch (%x: i16) : i16, cc "c", nounwind
entry:
    invoke @risky(%x), then ok(ret), unwind catch(exn)
ok (%v: i16):
    ret %v
catch (%e: ptr):
    ret 0
.endproc
