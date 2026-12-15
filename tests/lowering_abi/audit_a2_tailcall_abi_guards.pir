; MODE: HIR
; Regression for Audit A2: tailcall_is_native_eligible must reject signext/zeroext
; callee params/returns and caller ret_signext/ret_zeroext (lowering to call + ret).
; EXPECT_LIR_CONTAINS: call @sext_callee
; EXPECT_LIR_CONTAINS: call @zext_callee
; EXPECT_LIR_CONTAINS: call @ret_sext_callee
; EXPECT_LIR_CONTAINS: call_indirect @SextSig
; EXPECT_LIR_FORBIDS: tailcall
.target "x86_64-unknown-linux-gnu"

.sig @SextSig (%a: i8 signext) : i32, nounwind

.proc @sext_callee (%a: i8 signext) : i32, nounwind
entry:
    %r = sext.i32 %a
    ret %r
.endproc

.proc @zext_callee (%a: i8 zeroext) : i32, nounwind
entry:
    %r = zext.i32 %a
    ret %r
.endproc

.proc @ret_sext_callee (%a: i32) : i8, nounwind, signext
entry:
    %r = trunc.i8 %a
    ret %r
.endproc

.proc export @tc_sext (%x: i8) : i32, cc "c", nounwind
entry:
    tailcall @sext_callee(%x)
.endproc

.proc export @tc_zext (%x: i8) : i32, cc "c", nounwind
entry:
    tailcall @zext_callee(%x)
.endproc

.proc export @tc_ret_sext (%x: i32) : i8, cc "c", nounwind
entry:
    tailcall @ret_sext_callee(%x)
.endproc

.proc export @tc_ind_sext (%fp: ptr, %x: i8) : i32, cc "c", nounwind
entry:
    tailcall_indirect @SextSig, %fp(%x)
.endproc
