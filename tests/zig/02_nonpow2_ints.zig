// Test 02: Non-power-of-two integer widths (u1, u3, i5, u7, i12, u24, i48).

noinline fn wrapU3(a: u3, b: u3) u3 {
    return a +% b;
}

noinline fn wrapI5(a: i5, b: i5) i5 {
    return a +% b;
}

noinline fn testU24(a: u24, b: u24) i32 {
    const c: u24 = a +% b;
    const lz: i32 = @clz(c);
    const tz: i32 = @ctz(@as(u24, 0));
    const pc: i32 = @popCount(@as(u24, 0xFF_00_FF));
    if (c != 2) return 1;
    if (lz != 22) return 2;
    if (tz != 24) return 3;
    if (pc != 16) return 4;
    return 0;
}

noinline fn testI12(x: i12) i32 {
    const y: i12 = x >> 2;
    if (y != -25) return 1;
    const z: i32 = y;
    if (z != -25) return 2;
    return 0;
}

export fn main() i32 {
    if (wrapU3(5, 6) != 3) return 1;
    if (wrapI5(12, 10) != -10) return 2;
    if (testU24(0xFF_FFFF, 3) != 0) return 3;
    if (testI12(-100) != 0) return 4;
    const u1_a: u1 = 1;
    const u1_b: u1 = 1;
    if ((u1_a +% u1_b) != 0) return 5;
    return 0;
}
