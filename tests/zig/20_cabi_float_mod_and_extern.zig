// Test 20: Float @mod tiny-negative edge case, multiple extern "c" declarations of the
// same symbol with differing signatures, and variadic C calls with fixed aggregate params.

const Pt = extern struct {
    x: i32,
    y: i32,
};

// Bug 11: Two different extern "c" declarations referencing the exact same C symbol!
const DeclA = struct {
    extern "c" fn memcmp(a: *const anyopaque, b: *const anyopaque, n: usize) c_int;
};
const DeclB = struct {
    extern "c" fn memcmp(a: [*]const u8, b: [*]const u8, n: usize) u32;
};

// Also test two extern declarations of a locally-exported C function with differing param/return signedness.
export fn dual_target(a: i32, b: i32) callconv(.c) i32 {
    return a + b;
}

const DualSigned = struct {
    extern "c" fn dual_target(a: i32, b: i32) i32;
};
const DualUnsigned = struct {
    extern "c" fn dual_target(a: u32, b: u32) u32;
};

// Bug 13: C variadic function with a FIXED aggregate param BEFORE `...` AND variadic aggregate param AFTER `...`.
noinline fn varargWithFixedAgg(fixed: Pt, count: c_int, ...) callconv(.c) i32 {
    var ap = @cVaStart();
    defer @cVaEnd(&ap);
    var total: i32 = fixed.x + fixed.y;
    var i: c_int = 0;
    while (i < count) : (i += 1) {
        const p = @cVaArg(&ap, Pt);
        total += p.x + p.y;
    }
    return total;
}

// Bug 8: Float @mod for tiny negative lhs (must return 0.0, NOT rhs!).
noinline fn floatMod64(a: f64, b: f64) f64 {
    return @mod(a, b);
}

noinline fn floatMod32(a: f32, b: f32) f32 {
    return @mod(a, b);
}

// Also test deep tail recursion (250,000 frames -> would stack-overflow 8MB macOS stack at -O0 without TCO).
noinline fn deepTailSum(n: u64, acc: u64) u64 {
    if (n == 0) return acc;
    return @call(.always_tail, deepTailSum, .{ n - 1, acc + n });
}

export fn main() i32 {
    // Bug 8: tiny negative float @mod
    const m64 = floatMod64(-1e-30, 1.0);
    if (m64 != 0.0) return 1;
    const m32 = floatMod32(-1e-20, 1.0);
    if (m32 != 0.0) return 2;
    const m64_neg = floatMod64(-0.25, 1.0);
    if (m64_neg != 0.75) return 3;
    const m64_pos = floatMod64(2.5, 1.0);
    if (m64_pos != 0.5) return 4;

    // Bug 11: multiple extern "c" declarations of same symbol with different signatures
    const a = [_]u8{ 1, 2, 3, 4 };
    const b = [_]u8{ 1, 2, 3, 4 };
    if (DeclA.memcmp(&a, &b, 4) != 0) return 5;
    if (DeclB.memcmp(&a, &b, 4) != 0) return 6;
    if (DualSigned.dual_target(10, 20) != 30) return 7;
    if (DualUnsigned.dual_target(100, 23) != 123) return 8;

    // Bug 13: variadic C call with fixed aggregate param before `...` and variadic aggregate params after `...`
    const vsum = varargWithFixedAgg(.{ .x = 1, .y = 2 }, 2, Pt{ .x = 10, .y = 20 }, Pt{ .x = 100, .y = 200 });
    if (vsum != 333) return 9;

    // Bug 7: deep tail recursion at -O0
    if (deepTailSum(250000, 0) != 31250125000) return 10;

    return 0;
}
