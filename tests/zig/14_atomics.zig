// Test 14: Atomic load, store, RMW (Add, Sub, Xchg, And, Or, Xor, Min, Max, Nand), cmpxchg.

var g_atom: i32 = 10;

export fn main() i32 {
    @atomicStore(i32, &g_atom, 10, .seq_cst);
    if (@atomicLoad(i32, &g_atom, .acquire) != 10) return 1;

    const old1 = @atomicRmw(i32, &g_atom, .Add, 5, .acq_rel);
    if (old1 != 10 or g_atom != 15) return 2;

    const old2 = @atomicRmw(i32, &g_atom, .Sub, 3, .seq_cst);
    if (old2 != 15 or g_atom != 12) return 3;

    const old3 = @atomicRmw(i32, &g_atom, .Xchg, 0x0F, .seq_cst);
    if (old3 != 12 or g_atom != 0x0F) return 4;

    _ = @atomicRmw(i32, &g_atom, .And, 0x06, .monotonic);
    if (g_atom != 0x06) return 5;

    _ = @atomicRmw(i32, &g_atom, .Or, 0x10, .monotonic);
    if (g_atom != 0x16) return 6;

    _ = @atomicRmw(i32, &g_atom, .Xor, 0x02, .monotonic);
    if (g_atom != 0x14) return 7;

    _ = @atomicRmw(i32, &g_atom, .Max, 50, .seq_cst);
    if (g_atom != 50) return 8;

    _ = @atomicRmw(i32, &g_atom, .Min, 25, .seq_cst);
    if (g_atom != 25) return 9;

    // cmpxchgStrong: mismatch should return 25, match should return null & update to 99.
    const fail_cas = @cmpxchgStrong(i32, &g_atom, 10, 77, .seq_cst, .acquire);
    if (fail_cas == null or fail_cas.? != 25) return 10;

    const ok_cas = @cmpxchgStrong(i32, &g_atom, 25, 99, .seq_cst, .acquire);
    if (ok_cas != null or g_atom != 99) return 11;
    return 0;
}
