// Test 17: Runtime safety checks & debug source locations (`loc`) under --zig-mode=Debug.
// Uses a minimal trap-based panic handler (no inline-asm OS syscalls).
const std = @import("std");

pub const panic = std.debug.FullPanic(myPanic);

fn myPanic(_: []const u8, _: ?usize) noreturn {
    @trap();
}

noinline fn checkedCompute(a: i32, b: i32, idx: usize) i32 {
    const arr = [_]i32{ 10, 20, 30, 40 };
    const sum = a + b;
    const prod = sum * arr[idx];
    const narrowed: i16 = @intCast(prod);
    return @as(i32, narrowed);
}

export fn main() i32 {
    if (checkedCompute(3, 4, 2) != 210) return 1;
    if (checkedCompute(-2, 5, 3) != 120) return 2;
    return 0;
}
