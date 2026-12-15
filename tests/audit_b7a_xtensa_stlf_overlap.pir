; Regression test for Audit B7a (Xtensa):
; 1. Overlapping unaligned 4-byte stores to a frame buffer must invalidate
;    the earlier STLF entry instead of forwarding the stale 32-bit word.
; 2. Extended atomic RMW ops (nand, min_s, min_u, max_s, max_u) must work
;    identically in both xtensa_asm.c and xtensa_encode.c.
.target "xtensa-unknown-elf"

.proc @overlap_stlf (%a: i32, %b: i32) : i32, cc "c", nounwind, noinline
entry:
    %buf = alloca array(8, i8), align 4
    store.i32 %a, %buf, align 4
    %p2 = ptr_add.i32 %buf, 2
    store.i32 %b, %p2, align 1
    %v = load.i32 %buf, align 4
    ret %v
.endproc

.proc @test_ext_rmw () : i32, cc "c", nounwind, noinline
entry:
    %cell = alloca i32, align 4
    store.i32 15, %cell, align 4
    %o0 = atomic_rmw.nand.i32 %cell, 6 [seq_cst]
    %v0 = load.i32 %cell, align 4
    store.i32 -10, %cell, align 4
    %o1 = atomic_rmw.min_s.i32 %cell, 5 [seq_cst]
    %v1 = load.i32 %cell, align 4
    %o2 = atomic_rmw.max_s.i32 %cell, 5 [seq_cst]
    %v2 = load.i32 %cell, align 4
    store.i32 20, %cell, align 4
    %o3 = atomic_rmw.min_u.i32 %cell, 9 [seq_cst]
    %v3 = load.i32 %cell, align 4
    %o4 = atomic_rmw.max_u.i32 %cell, 42 [seq_cst]
    %v4 = load.i32 %cell, align 4
    %c0 = cmp_eq.i32 %o0, 15
    %c1 = cmp_eq.i32 %v0, -7
    %c2 = cmp_eq.i32 %v1, -10
    %c3 = cmp_eq.i32 %v2, 5
    %c4 = cmp_eq.i32 %v3, 9
    %c5 = cmp_eq.i32 %v4, 42
    %t0 = and.i8 %c0, %c1
    %t1 = and.i8 %t0, %c2
    %t2 = and.i8 %t1, %c3
    %t3 = and.i8 %t2, %c4
    %t4 = and.i8 %t3, %c5
    %res = zext.i32 %t4
    ret %res
.endproc

.proc export @main () : i32, cc "c", nounwind
entry:
    %r = call @overlap_stlf(287454020, 2864434397)
    %ok1 = cmp_eq.i32 %r, 3437048644
    %rmw = call @test_ext_rmw()
    %ok2 = cmp_eq.i32 %rmw, 1
    %ok = and.i8 %ok1, %ok2
    br %ok, pass, fail
pass:
    ret 0
fail:
    ret 1
.endproc
