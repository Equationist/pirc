; MODE: HIR
; Regression for B3 Bug #1: native tailcall must be lowered to call + ret inside
; multi-value cc "c" return and PIR_CABI_RET_SRET_RAX functions on x86_64.
; EXPECT_LIR_FORBIDS: tailcall
; EXPECT_LIR_FORBIDS: retbuf
; EXPECT_LIR_CONTAINS: : (i64, i64), cc "c"
; EXPECT_LIR_CONTAINS: sret_rax
.target "x86_64-unknown-linux-gnu"

.type @Pair, struct
    .field i64
    .field i64
.endtype
.type @Big, struct
    .field i64
    .field i64
    .field i64
.endtype

.sig @FillFn (%p: ptr) : void, nounwind

.proc @fill_pair (%p: ptr) : void, nounwind
entry:
    store.i64 11, %p, align 8
    %p1 = ptr_add.i64 %p, 8
    store.i64 22, %p1, align 8
    ret
.endproc

.proc @fill_big (%p: ptr) : void, nounwind
entry:
    store.i64 33, %p, align 8
    ret
.endproc

.proc export @make_pair (%out: retbuf(@Pair)) : void, cc "c", nounwind
entry:
    tailcall @fill_pair(%out)
.endproc

.proc export @make_pair_ind (%out: retbuf(@Pair), %fn: ptr) : void, cc "c", nounwind
entry:
    tailcall_indirect @FillFn, %fn(%out)
.endproc

.proc export @make_big (%out: retbuf(@Big)) : void, cc "c", nounwind
entry:
    tailcall @fill_big(%out)
.endproc
