// Test 05: Auto structs, extern structs, packed structs (bitfields), @fieldParentPtr, tuples.

const Vec3 = struct {
    x: i32,
    y: i64,
    z: i16,
};

const Flags = packed struct(u32) {
    a: u3,
    b: u5,
    c: bool,
    d: u23,
};

const Outer = struct {
    header: i32,
    inner: Vec3,
    footer: i32,
};

noinline fn makeVec(x: i32, y: i64, z: i16) Vec3 {
    return .{ .x = x, .y = y, .z = z };
}

noinline fn sumVec(v: Vec3) i64 {
    return @as(i64, v.x) + v.y + @as(i64, v.z);
}

noinline fn testPacked(raw: u32) u32 {
    var f: Flags = @bitCast(raw);
    f.a = 5;
    f.b = 19;
    f.c = true;
    f.d = 0x1234;
    return @bitCast(f);
}

noinline fn getHeaderFromInner(p: *const Vec3) i32 {
    const outer: *const Outer = @fieldParentPtr("inner", p);
    return outer.header + outer.footer;
}

noinline fn makePair(a: i32, b: i32) struct { i32, i32 } {
    return .{ a + b, a - b };
}

export fn main() i32 {
    const v = makeVec(10, 200, 3);
    if (sumVec(v) != 213) return 1;

    const packed_bits = testPacked(0);
    const f: Flags = @bitCast(packed_bits);
    if (f.a != 5 or f.b != 19 or !f.c or f.d != 0x1234) return 2;

    const o = Outer{ .header = 17, .inner = v, .footer = 25 };
    if (getHeaderFromInner(&o.inner) != 42) return 3;

    const pair = makePair(30, 12);
    if (pair[0] != 42 or pair[1] != 18) return 4;
    return 0;
}
