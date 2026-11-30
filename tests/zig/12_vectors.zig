// Test 12: SIMD @Vector operations (power-of-two and non-power-of-two widths).

noinline fn vecAddDot(a: @Vector(4, i32), b: @Vector(4, i32)) i32 {
    const sum = a + b;
    const prod = sum * @as(@Vector(4, i32), @splat(2));
    return @reduce(.Add, prod);
}

noinline fn vec3NormSq(v: @Vector(3, f32)) f32 {
    const sq = v * v;
    return @reduce(.Add, sq);
}

noinline fn vecSelectShuffle(a: @Vector(4, i32), b: @Vector(4, i32)) i32 {
    const mask = a > b;
    const chosen = @select(i32, mask, a, b);
    const shuf = @shuffle(i32, chosen, b, [4]i32{ 3, 2, 1, 0 });
    return shuf[0] + shuf[3];
}

export fn main() i32 {
    const a: @Vector(4, i32) = .{ 1, 2, 3, 4 };
    const b: @Vector(4, i32) = .{ 5, 6, 7, 8 };
    // (6+8+10+12) * 2 = 72
    if (vecAddDot(a, b) != 72) return 1;

    const v3: @Vector(3, f32) = .{ 3.0, 4.0, 12.0 };
    // 9 + 16 + 144 = 169.0
    if (vec3NormSq(v3) != 169.0) return 2;

    const c: @Vector(4, i32) = .{ 10, 2, 30, 4 };
    const d: @Vector(4, i32) = .{ 5, 20, 15, 40 };
    // chosen = {10, 20, 30, 40}, shuf = {40, 30, 20, 10}, shuf[0]+shuf[3] = 50
    if (vecSelectShuffle(c, d) != 50) return 3;
    return 0;
}
