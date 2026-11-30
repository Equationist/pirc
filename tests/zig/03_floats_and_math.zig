// Test 03: Floating point arithmetic, conversions, comparisons, bitcast, math intrinsics.

noinline fn calcF64(a: f64, b: f64) f64 {
    const s = a + b;
    const d = a - b;
    const p = s * d;
    const q = p / 2.0;
    return -q;
}

noinline fn calcF32(x: f32) i32 {
    const bits: u32 = @bitCast(x);
    const back: f32 = @bitCast(bits);
    const sq = @sqrt(back);
    const fl = @floor(sq + 0.7);
    const ce = @ceil(sq + 0.1);
    const ma = @mulAdd(f32, fl, 2.0, ce);
    return @intFromFloat(ma);
}

export fn main() i32 {
    const r = calcF64(5.0, 3.0); // -((8 * 2) / 2) = -8.0
    if (r != -8.0) return 1;
    const ri: i32 = @intFromFloat(r);
    if (ri != -8) return 2;

    // calcF32(9.0): sqrt=3.0, floor(3.7)=3.0, ceil(3.1)=4.0, mulAdd(3,2,4)=10
    if (calcF32(9.0) != 10) return 3;

    const a: f64 = @floatFromInt(@as(i32, -42));
    const b: f64 = @abs(a);
    if (b != 42.0) return 4;

    const mn = @min(@as(f64, 3.5), @as(f64, -1.5));
    const mx = @max(@as(f64, 3.5), @as(f64, -1.5));
    if (mn != -1.5 or mx != 3.5) return 5;

    const f32_val: f32 = @floatCast(@as(f64, 1.5));
    const f64_val: f64 = @floatCast(f32_val);
    if (f64_val != 1.5) return 6;

    return 0;
}
