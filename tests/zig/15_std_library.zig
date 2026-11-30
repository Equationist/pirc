// Test 15: Real Zig standard library (@import("std")): std.mem, std.sort, std.math, std.hash.
const std = @import("std");

export fn main() i32 {
    // std.mem.eql & std.mem.indexOf
    const hay = "the quick brown fox jumps over the lazy dog";
    if (!std.mem.eql(u8, hay[4..9], "quick")) return 1;
    const pos = std.mem.indexOf(u8, hay, "fox") orelse return 2;
    if (pos != 16) return 3;

    // std.mem.reverse
    var buf = [_]i32{ 1, 2, 3, 4, 5 };
    std.mem.reverse(i32, &buf);
    if (buf[0] != 5 or buf[4] != 1) return 4;

    // std.sort.insertion
    var unsorted = [_]i32{ 9, 1, 8, 2, 7, 3, 6, 4, 5 };
    std.sort.insertion(i32, &unsorted, {}, std.sort.asc(i32));
    for (unsorted, 1..) |v, exp| {
        if (v != @as(i32, @intCast(exp))) return 5;
    }

    // std.math.gcd
    if (std.math.gcd(@as(u64, 48), @as(u64, 18)) != 6) return 6;

    // std.hash.Fnv1a_64
    const h1 = std.hash.Fnv1a_64.hash("zig-pir");
    const h2 = std.hash.Fnv1a_64.hash("zig-pir");
    const h3 = std.hash.Fnv1a_64.hash("zig-llvm");
    if (h1 != h2 or h1 == h3) return 7;

    return 0;
}
