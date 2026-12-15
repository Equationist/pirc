; MODE: HIR
; Regression for pre-release audit: tailcall_is_native_eligible must consult the
; explicit `: @Sig` override on direct tailcall before falling back to callee decl.
; EXPECT_LIR_CONTAINS: call @raw_fn
; EXPECT_LIR_FORBIDS: tailcall
.target "x86_64-unknown-linux-gnu"

.sig @SextSig (%a: i8 signext) : i32, nounwind

.proc extern @raw_fn (%a: i8) : i32, nounwind

.proc export @tc_sig_override (%x: i8) : i32, cc "c", nounwind
entry:
    tailcall @raw_fn : @SextSig (%x)
.endproc
