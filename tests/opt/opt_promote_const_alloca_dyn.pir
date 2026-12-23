; OPT_LEVEL: -O2
; EXPECT_RET: 0
; EXPECT_LIR_FORBIDS: call @vla_helper
; EXPECT_LIR_CONTAINS: alloca_dyn
; Regression test: promote non-loop constant-size alloca_dyn to static entry alloca.ptr
; and clean up dead stacksave/stackrestore pairs so inlining is unlocked, while keeping
; loop-interior alloca_dyn untouched for soundness.

.target "aarch64-apple-darwin"

; Non-loop constant-size alloca_dyn bracketed by stacksave/stackrestore:
; must promote to static alloca.ptr, drop stacksave/stackrestore, and inline into main.
.proc @vla_helper (%n: i32, %val: i32) : i32, cc "internal"
entry:
    %sp = stacksave
    %sz = mul.i64 16, 4
    %buf = alloca_dyn %sz, align 4
    store.i32 %val, %buf, align 4
    %p1 = ptr_add.i64 %buf, 4 [inbounds]
    %v2 = add.i32 %val, %n
    store.i32 %v2, %p1, align 4
    %a = load.i32 %buf, align 4
    %b = load.i32 %p1, align 4
    %sum = add.i32 %a, %b
    stackrestore %sp
    ret %sum
.endproc

; Loop-interior alloca_dyn must NOT be promoted to entry alloca.ptr.
.proc @loop_vla (%n: i32) : i32, cc "c", noinline
entry:
    jmp lp(0, 0)
lp (%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, exit_blk, body
body:
    %sp = stacksave
    %tmp = alloca_dyn 16, align 4
    store.i32 %i, %tmp, align 4
    %v = load.i32 %tmp, align 4
    %nacc = add.i32 %acc, %v
    stackrestore %sp
    %ni = add.i32 %i, 1
    jmp lp(%ni, %nacc)
exit_blk:
    ret %acc
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; vla_helper(3, 10) = 10 + 13 = 23
    %r1 = call @vla_helper(3, 10)
    ; loop_vla(4) = 0 + 1 + 2 + 3 = 6
    %r2 = call @loop_vla(4)
    %ok1 = cmp_eq.i32 %r1, 23
    %ok2 = cmp_eq.i32 %r2, 6
    %all = and.i8 %ok1, %ok2
    %rv = select.i32 %all, 0, 1
    ret %rv
.endproc
