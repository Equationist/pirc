; MODE: LIR
; EXPECT_RET: 42
; Regression test for general sibling tail-call promotion:
;  1. Mutual recursion with single-hop return trampoline + copy forwarding.
;  2. Indirect sibling tail call (call_indirect -> tailcall_indirect).
;  3. Escaping alloca.ptr must NOT be promoted (caller stack stays live).
;  4. Non-escaping alloca.ptr permits safe sibling tail-call promotion.
;  5. Matching return signext contract permits native tail-call promotion.
.target "x86_64-unknown-linux-gnu"

.sig @StepSig (%n: i32, %acc: i32, %next: ptr) : i32, nounwind

.proc @ping (%n: i32, %acc: i32) : i32, nounwind
entry:
    %done = cmp_le_s.i32 %n, 0
    br %done, base, step
base:
    ret %acc
step:
    %n1 = sub.i32 %n, 1
    %acc1 = add.i32 %acc, 1
    %r = call @pong(%n1, %acc1)
    %c = copy.i32 %r
    jmp ping_ret(%c)
ping_ret (%rv: i32):
    ret %rv
.endproc

.proc @pong (%n: i32, %acc: i32) : i32, nounwind
entry:
    %done = cmp_le_s.i32 %n, 0
    br %done, base, step
base:
    ret %acc
step:
    %n1 = sub.i32 %n, 1
    %acc1 = add.i32 %acc, 2
    %r = call @ping(%n1, %acc1)
    ret %r
.endproc

.proc @step_a (%n: i32, %acc: i32, %alt: ptr) : i32, nounwind, noinline
entry:
    %done = cmp_le_s.i32 %n, 0
    br %done, base, step
base:
    ret %acc
step:
    %n1 = sub.i32 %n, 1
    %acc1 = add.i32 %acc, 3
    %self = addr @step_a
    %r = call_indirect @StepSig, %alt(%n1, %acc1, %self)
    ret %r
.endproc

.proc @step_b (%n: i32, %acc: i32, %alt: ptr) : i32, nounwind, noinline
entry:
    %done = cmp_le_s.i32 %n, 0
    br %done, base, step
base:
    ret %acc
step:
    %n1 = sub.i32 %n, 1
    %acc1 = add.i32 %acc, 1
    %self = addr @step_b
    %r = call_indirect @StepSig, %alt(%n1, %acc1, %self)
    ret %r
.endproc

.proc @read_and_bump (%p: ptr, %d: i32) : i32, nounwind, noinline
entry:
    %v = load.i32 %p, align 4
    %s = add.i32 %v, %d
    store.i32 %s, %p, align 4
    %r = load.i32 %p, align 4
    ret %r
.endproc

.proc @esc_caller (%x: i32) : i32, nounwind, noinline
entry:
    %slot = alloca.ptr 4, align 4
    store.i32 %x, %slot, align 4
    %r = call @read_and_bump(%slot, 7)
    ret %r
.endproc

.proc @add_const (%x: i32) : i32, nounwind, noinline
entry:
    %r = add.i32 %x, 5
    ret %r
.endproc

.proc @nonesc_caller (%x: i32) : i32, nounwind, noinline
entry:
    %tmp = alloca.ptr 4, align 4
    store.i32 %x, %tmp, align 4
    %v = load.i32 %tmp, align 4
    %r = call @add_const(%v)
    ret %r
.endproc

.proc @sext_leaf (%x: i32) : i8, nounwind, noinline, signext
entry:
    %t = trunc.i8 %x
    ret %t
.endproc

.proc @sext_wrap (%x: i32) : i8, nounwind, noinline, signext
entry:
    %r = call @sext_leaf(%x)
    ret %r
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %a = call @ping(6, 0)
    %sb = addr @step_b
    %b = call @step_a(6, 0, %sb)
    %c = call @esc_caller(10)
    %d = call @nonesc_caller(3)
    %e8 = call @sext_wrap(-4)
    %e = sext.i32 %e8
    %s1 = add.i32 %a, %b
    %s2 = add.i32 %s1, %c
    %s3 = add.i32 %s2, %d
    %res = add.i32 %s3, %e
    ret %res
.endproc
