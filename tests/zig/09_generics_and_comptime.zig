// Test 09: Comptime evaluation, generics, inline for, comptime lookup tables.

fn Stack(comptime T: type, comptime cap: usize) type {
    return struct {
        data: [cap]T = undefined,
        len: usize = 0,

        pub fn push(self: *@This(), v: T) void {
            self.data[self.len] = v;
            self.len += 1;
        }
        pub fn pop(self: *@This()) T {
            self.len -= 1;
            return self.data[self.len];
        }
    };
}

const squares: [16]i32 = blk: {
    var tbl: [16]i32 = undefined;
    for (&tbl, 0..) |*slot, i| {
        slot.* = @intCast(i * i);
    }
    break :blk tbl;
};

fn dotProduct(comptime N: usize, a: [N]i32, b: [N]i32) i32 {
    var sum: i32 = 0;
    inline for (0..N) |i| {
        sum += a[i] * b[i];
    }
    return sum;
}

export fn main() i32 {
    var s = Stack(i32, 8){};
    s.push(10);
    s.push(20);
    s.push(30);
    const a = s.pop();
    const b = s.pop();
    if (a != 30 or b != 20 or s.len != 1) return 1;

    if (squares[7] != 49 or squares[12] != 144) return 2;

    const d = dotProduct(4, .{ 1, 2, 3, 4 }, .{ 5, 6, 7, 8 });
    if (d != 70) return 3;
    return 0;
}
