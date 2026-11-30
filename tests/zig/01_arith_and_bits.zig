// Test 01: Integer arithmetic, wrapping, saturating, overflow builtins, bitops, i128.

noinline fn testArith(a: i32, b: i32) i32 {
    var acc: i32 = 0;
    acc += a + b; // 23
    acc += a - b; // 11
    acc += a * b; // 102
    acc += @divTrunc(a, b); // 2
    acc += @rem(a, b); // 5
    acc += @divFloor(-17, 6); // -3
    acc += @mod(-17, 6); // 1
    acc += @divExact(42, 6); // 7
    return acc; // 23+11+102+2+5-3+1+7 = 148
}

noinline fn testWrapSat(x: u8, y: u8) i32 {
    const w: u8 = x +% y; // (200 + 100) % 256 = 44
    const s1: u8 = x +| y; // 255
    const s2: u8 = y -| x; // 0
    const s3: i8 = @as(i8, 100) +| @as(i8, 100); // 127
    const s4: i8 = @as(i8, -100) -| @as(i8, 100); // -128
    const s5: u8 = @as(u8, 10) <<| 5; // 255
    return @as(i32, w) + s1 + s2 + s3 + s4 + s5; // 44+255+0+127-128+255 = 553
}

noinline fn testOverflow(a: u32, b: u32) i32 {
    const r1 = @addWithOverflow(a, b);
    const r2 = @subWithOverflow(@as(u32, 5), @as(u32, 10));
    const r3 = @mulWithOverflow(@as(u16, 1000), @as(u16, 100));
    const r4 = @shlWithOverflow(@as(u8, 0x80), 1);
    var score: i32 = 0;
    if (r1[1] == 1 and r1[0] == 1) score += 10;
    if (r2[1] == 1) score += 10;
    if (r3[1] == 1) score += 10;
    if (r4[1] == 1 and r4[0] == 0) score += 10;
    return score; // 40
}

noinline fn testBitops(x: u32) i32 {
    const lz: i32 = @clz(x); // x = 0x0010_0080 -> 11
    const tz: i32 = @ctz(x); // 7
    const pc: i32 = @popCount(x); // 2
    const bs: u32 = @byteSwap(@as(u32, 0x12345678));
    const br: u8 = @bitReverse(@as(u8, 0b10110000)); // 0b00001101 = 13
    var ok: i32 = lz + tz + pc + br; // 11+7+2+13 = 33
    if (bs == 0x78563412) ok += 100;
    return ok; // 133
}

noinline fn testI128(a: i128, b: i128) i32 {
    const sum = a + b;
    const prod = (a >> 10) * (b >> 10);
    const q = @divTrunc(prod, 7);
    if (sum == 3_000_000_000_000_000_000_000 and q > 0) return 1;
    return 0;
}

export fn main() i32 {
    if (testArith(17, 6) != 148) return 1;
    if (testWrapSat(200, 100) != 553) return 2;
    if (testOverflow(0xFFFF_FFFF, 2) != 40) return 3;
    if (testBitops(0x0010_0080) != 133) return 4;
    if (testI128(1_000_000_000_000_000_000_000, 2_000_000_000_000_000_000_000) != 1) return 5;
    return 0;
}
