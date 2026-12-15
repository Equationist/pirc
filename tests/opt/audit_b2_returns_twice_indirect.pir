; MODE: LIR
; OPT_LEVEL: -O2
; EXPECT_RET: 0
; EXPECT_LIR_CONTAINS: alloca.ptr
; EXPECT_LIR_CONTAINS: call @helper_rt
; EXPECT_LIR_CONTAINS: call @no_tco_rt
; Regression (B2): returns_twice on sig_id / call_indirect must disable
; mem2reg promotion, callee inlining, and self-tail-call elimination.

.target "aarch64-apple-darwin"

.sig @rt_sig (i32) : i32, cc "c", returns_twice

.proc @dummy_rt (%x: i32) : i32, cc "c", nounwind, noinline
entry:
    ret %x
.endproc

.proc @helper_rt (%fp: ptr, %x: i32) : i32, nounwind
entry:
    %r = call_indirect @rt_sig, %fp(%x)
    ret %r
.endproc

.proc @no_mem2reg_rt (%fp: ptr, %x: i32) : i32, nounwind, noinline
entry:
    %slot = alloca.ptr 4, align 4
    store.i32 %x, %slot, align 4
    %r = call_indirect @rt_sig, %fp(0)
    %v = load.i32 %slot, align 4
    %s = add.i32 %v, %r
    ret %s
.endproc

.proc @no_tco_rt (%fp: ptr, %n: i32) : i32, nounwind, noinline
entry:
    %done = cmp_le_s.i32 %n, 0
    br %done, base, rec
base:
    ret 0
rec:
    %r = call_indirect @rt_sig, %fp(0)
    %n1 = sub.i32 %n, 1
    %res = call @no_tco_rt(%fp, %n1)
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %fp = addr @dummy_rt
    %a = call @helper_rt(%fp, 5)
    %b = call @no_mem2reg_rt(%fp, 7)
    %c = call @no_tco_rt(%fp, 3)
    %ok1 = cmp_eq.i32 %a, 5
    %ok2 = cmp_eq.i32 %b, 7
    %ok3 = cmp_eq.i32 %c, 0
    %t1 = and.i8 %ok1, %ok2
    %all = and.i8 %t1, %ok3
    %ret = select.i32 %all, 0, 1
    ret %ret
.endproc
