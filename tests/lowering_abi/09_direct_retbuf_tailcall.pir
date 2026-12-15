; MODE: HIR
; Regression for LOW-13: direct_retbuf callee rewrites tailcall / tailcall_indirect to call + retbuf load + ret.
; EXPECT_SIG: @make_s4 () : i64
; EXPECT_SIG: @make_empty () : void
; EXPECT_LIR_FORBIDS: tailcall
; EXPECT_LIR_FORBIDS: retbuf
.target "aarch64-apple-darwin"

.type @S4, struct
    .field i32
.endtype
.type @Empty, struct
.endtype

.proc @helper (%p: ptr) : void, nounwind
entry:
    store.i32 42, %p, align 4
    ret
.endproc

.proc @noop (%p: ptr) : void, nounwind
entry:
    ret
.endproc

.proc export @make_s4 (%out: retbuf(@S4)) : void, cc "c", nounwind
entry:
    tailcall @helper(%out)
.endproc

.proc export @make_empty (%out: retbuf(@Empty)) : void, cc "c", nounwind
entry:
    tailcall @noop(%out)
.endproc
