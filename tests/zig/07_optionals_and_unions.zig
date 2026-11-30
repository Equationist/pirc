// Test 07: Optionals (pointer-like & value), tagged unions, bare unions, @tagName.

const Shape = union(enum) {
    none: void,
    circle: i32,
    rect: struct { w: i32, h: i32 },
};

const RawUnion = extern union {
    i: u32,
    bytes: [4]u8,
};

noinline fn findEven(s: []const i32) ?i32 {
    for (s) |x| {
        if (@rem(x, 2) == 0) return x;
    }
    return null;
}

noinline fn findPtr(s: []i32, target: i32) ?*i32 {
    for (s) |*x| {
        if (x.* == target) return x;
    }
    return null;
}

noinline fn area(sh: Shape) i32 {
    return switch (sh) {
        .none => 0,
        .circle => |r| r * r * 3,
        .rect => |rc| rc.w * rc.h,
    };
}

export fn main() i32 {
    var nums = [_]i32{ 1, 3, 5, 8, 9 };
    const e1 = findEven(&nums) orelse return 1;
    if (e1 != 8) return 2;
    const e2 = findEven(nums[0..3]) orelse 99;
    if (e2 != 99) return 3;

    if (findPtr(&nums, 5)) |p| {
        p.* = 50;
    } else return 4;
    if (nums[2] != 50) return 5;
    if (findPtr(&nums, 123) != null) return 6;

    const s1: Shape = .none;
    const s2: Shape = .{ .circle = 4 };
    const s3: Shape = .{ .rect = .{ .w = 6, .h = 7 } };
    if (area(s1) != 0) return 7;
    if (area(s2) != 48) return 8;
    if (area(s3) != 42) return 9;

    const tname = @tagName(s3);
    if (tname.len != 4 or tname[0] != 'r' or tname[3] != 't') return 10;

    const ru = RawUnion{ .i = 0x01020304 };
    if (ru.bytes[0] != 0x04 or ru.bytes[3] != 0x01) return 11;
    return 0;
}
