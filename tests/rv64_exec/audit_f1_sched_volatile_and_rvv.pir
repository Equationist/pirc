// Regression: post-RA in-order scheduler (sched.c) must preserve ordering of
// volatile loads/stores at disjoint offsets and relaxed atomic loads, and must
// not corrupt GP/vector scratch regs across RV64 RVV operations.

@mmio = global [4 x i32] = { 11, 22, 33, 44 }, align 16
@atom = global i32 = 9, align 4

func @vol_and_relaxed(%p: ptr, %ap: ptr, %d: i32) -> i32 noinline {
.entry:
    %p4 = ptr_add.i64 %p, 4
    store.i32 5, %p, align 4 [volatile]
    %v0 = load.i32 %p4, align 4 [volatile]
    store.i32 7, %p4, align 4 [volatile]
    %v1 = load.i32 %p, align 4 [volatile]
    %a0 = atomic_load.i32 %ap [relaxed]
    %a1 = atomic_load.i32 %ap [relaxed]
    %q  = div_s.i32 %a1, %d
    %s0 = add.i32 %v0, %v1 [wrap]
    %s1 = add.i32 %s0, %a0 [wrap]
    %s2 = add.i32 %s1, %q [wrap]
    ret %s2
}

export func @main() -> i32 cc "c" {
.entry:
    %p  = addr @mmio
    %ap = addr @atom
    // 22 + 5 + 9 + (9 / 3) = 39
    %r  = call @vol_and_relaxed(%p, %ap, 3)
    ret %r
}
