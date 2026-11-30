// Test 06: Arrays, slices, sentinel slices, @memcpy, @memmove, @memset, pointer arithmetic.

const greeting: [:0]const u8 = "Hello, Zig PIR!";

noinline fn sumSlice(s: []const i32) i32 {
    var total: i32 = 0;
    for (s) |item| {
        total += item;
    }
    return total;
}

noinline fn strLen(s: [*:0]const u8) usize {
    var p = s;
    while (p[0] != 0) : (p += 1) {}
    return @intFromPtr(p) - @intFromPtr(s);
}

export fn main() i32 {
    var arr = [_]i32{ 1, 2, 3, 4, 5, 6, 7, 8 };
    if (sumSlice(arr[2..6]) != 18) return 1; // 3+4+5+6=18

    var dst: [8]i32 = undefined;
    @memset(&dst, 7);
    if (sumSlice(&dst) != 56) return 2;

    @memcpy(dst[0..4], arr[4..8]); // {5,6,7,8, 7,7,7,7}
    if (sumSlice(&dst) != 54) return 3; // 26 + 28 = 54

    // Overlapping memmove: move dst[0..4] to dst[2..6] -> {5,6, 5,6,7,8, 7,7}
    @memmove(dst[2..6], dst[0..4]);
    if (dst[2] != 5 or dst[3] != 6 or dst[4] != 7 or dst[5] != 8) return 4;

    if (greeting.len != 15) return 5;
    if (strLen(greeting.ptr) != 15) return 6;
    if (greeting[15] != 0) return 7;
    return 0;
}
