; OPT_LEVEL: -O2
; EXPECT_RET: 0
; EXPECT_LIR_FORBIDS: call @trap_elim
; EXPECT_LIR_CONTAINS: call @trap_keep
; Regression test: sub-object non-negative / bounded offset alias disjointness
; (src/analysis/alias.c) + dom-tree single-store field forwarding (src/opt/gvn.c).
;  1. A local struct has Width=512 at [0, 4) and an array at [12, 20) stored via
;     ptr_add(s, 12 + shl(zext.i64(i8), 2)). Because 12 + [0, 1020] = [12, 1032]
;     is strictly disjoint from [0, 4), Width folds to 512 across the loop.
;  2. Soundness: a store via an arbitrary signed offset ptr_add(s, shl(sext(i32), 2))
;     may alias offset 0, so the load at offset 0 must NOT be folded.

.target "aarch64-apple-darwin"

.proc extern @trap_elim () : void, cc "c", noreturn
.proc extern @trap_keep () : void, cc "c", noreturn
.proc extern @memset (ptr, i32, i64) : ptr, cc "c", nounwind

.proc @deque_disjoint (%n: i32, %sel: i8) : i32, cc "c", noinline
entry:
    %dq = alloca.ptr 32, align 8
    call @memset(%dq, 0, 32)
    store.i32 512, %dq, align 4
    %arr = ptr_add.i64 %dq, 12 [inbounds]
    store.i32 1, %arr, align 4
    %idx = and.i8 %sel, 1
    jmp lp(0, 0)
lp (%i: i32, %acc: i32):
    %done = cmp_ge_s.i32 %i, %n
    br %done, exit_blk, body
body:
    %z = zext.i64 %idx
    %off = shl.i64 %z, 2
    %ep = ptr_add.i64 %arr, %off
    store.i32 %i, %ep, align 4
    ; Load Width at offset 0: disjoint from 12 + [0, 1020], must fold to 512!
    %w = load.i32 %dq, align 4
    %bad = cmp_ne.i32 %w, 512
    br %bad, fail, ok
ok:
    %nacc = add.i32 %acc, %w
    %ni = add.i32 %i, 1
    jmp lp(%ni, %nacc)
fail:
    call @trap_elim()
    unreachable
exit_blk:
    %e0 = load.i32 %arr, align 4
    %res = add.i32 %acc, %e0
    ret %res
.endproc

; Soundness: dynamic signed offset can be 0 and clobber offset 0!
.proc @may_alias_signed (%idx: i32) : i32, cc "c", noinline
entry:
    %buf = alloca.ptr 32, align 8
    store.i32 512, %buf, align 4
    %s64 = sext.i64 %idx
    %off = shl.i64 %s64, 2
    %p = ptr_add.i64 %buf, %off
    store.i32 7, %p, align 4
    %v = load.i32 %buf, align 4
    %bad = cmp_ne.i32 %v, 512
    br %bad, changed, same
changed:
    ret %v
same:
    call @trap_keep()
    unreachable
.endproc

.proc export @main () : i32, cc "c"
entry:
    ; 4 * 512 + 3 = 2051
    %r1 = call @deque_disjoint(4, 0)
    ; idx = 0 clobbers offset 0 to 7
    %r2 = call @may_alias_signed(0)
    %ok1 = cmp_eq.i32 %r1, 2051
    %ok2 = cmp_eq.i32 %r2, 7
    %all = and.i8 %ok1, %ok2
    %rv = select.i32 %all, 0, 1
    ret %rv
.endproc
