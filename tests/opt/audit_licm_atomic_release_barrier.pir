; MODE: LIR
; OPT_LEVEL: -O2
; EXPECT_RET: 42
; EXPECT_IN_LOOP: load.i32
; Regression: LICM must not speculatively hoist a conditional loop load across
; an intervening atomic_store [release] memory barrier between the dominating
; dereference and the loop header.
.target "aarch64-apple-darwin"

.proc @licm_barrier (%p: ptr, %flag: ptr, %n: i32, %cond: i8) : i32, cc "c", nounwind, noinline
entry:
    %dom_ld = load.i32 %p, align 4
    atomic_store.i32 1, %flag [release]
    jmp loop(0, %dom_ld)
loop (%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, exit(%acc), body
body:
    %c32 = zext.i32 %cond
    %do_it = cmp_lt_s.i32 %i, %c32
    br %do_it, do_ld, skip_ld
do_ld:
    %v = load.i32 %p, align 4
    %acc1 = add.i32 %acc, %v
    jmp latch(%acc1)
skip_ld:
    jmp latch(%acc)
latch (%an: i32):
    %i1 = add.i32 %i, 1
    jmp loop(%i1, %an)
exit (%res: i32):
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %slot = alloca.ptr 4, align 4
    %flag = alloca.ptr 4, align 4
    store.i32 42, %slot, align 4
    store.i32 0, %flag, align 4
    %r = call @licm_barrier(%slot, %flag, 1, 0)
    ret %r
.endproc
