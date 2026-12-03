// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: BSD-3-Clause
//
// Regression tests for Track Fix_A2_zig_c3 (zig-pir).

const std = @import("std");

// 1. @Vector(N, bool) bitpacked aggregate init, splat, load/store, no stack overflow.
noinline fn testBoolVec(a: bool, b: bool) u32 {
    var canary_lo: u64 = 0xDEADBEEFCAFEBABE;
    var v: @Vector(8, bool) = .{ a, b, true, false, true, false, false, true };
    var canary_hi: u64 = 0x1122334455667788;

    if (canary_lo != 0xDEADBEEFCAFEBABE) return 101;
    if (canary_hi != 0x1122334455667788) return 102;
    if (v[0] != a) return 103;
    if (v[1] != b) return 104;
    if (!v[2]) return 105;
    if (v[3]) return 106;
    if (!v[4]) return 107;
    if (!v[7]) return 108;

    v[1] = !b;
    if (v[1] != !b) return 110;
    if (v[0] != a or !v[2] or v[3]) return 111;

    const sp_t: @Vector(12, bool) = @splat(true);
    const sp_f: @Vector(12, bool) = @splat(false);
    if (!sp_t[0] or !sp_t[7] or !sp_t[11]) return 112;
    if (sp_f[0] or sp_f[7] or sp_f[11]) return 113;

    // Runtime splat with runtime bool
    const sp_r: @Vector(10, bool) = @splat(b);
    if (sp_r[0] != b or sp_r[5] != b or sp_r[9] != b) return 114;

    canary_lo ^= 1;
    canary_hi ^= 1;
    if (canary_lo == 0 or canary_hi == 0) return 115;
    return 0;
}

// 2. Saturating & overflow arithmetic fixes.
noinline fn subSatU7(a: u7, b: u7) u7 {
    return a -| b;
}

noinline fn addSatU128(a: u128, b: u128) u128 {
    return a +| b;
}

noinline fn shlSatU128(a: u128, s: u16) u128 {
    return a <<| s;
}

noinline fn shlSatU8Wide(a: u8, s: u32) u8 {
    return a <<| s;
}

noinline fn shlSatI8Wide(a: i8, s: u32) i8 {
    return a <<| s;
}

noinline fn mulSatU100(a: u100, b: u100) u100 {
    return a *| b;
}

noinline fn mulSatI100(a: i100, b: i100) i100 {
    return a *| b;
}

noinline fn mulOvfU100(a: u100, b: u100) struct { u100, u1 } {
    return @mulWithOverflow(a, b);
}

noinline fn testSatAndOvf() u32 {
    if (subSatU7(3, 5) != 0) return 201;
    if (subSatU7(5, 3) != 2) return 202;
    if (subSatU7(0, 127) != 0) return 203;

    const u128_max = std.math.maxInt(u128);
    if (addSatU128(u128_max, 1) != u128_max) return 204;
    if (addSatU128(100, 23) != 123) return 205;
    if (shlSatU128(1, 128) != u128_max) return 206;
    if (shlSatU128(0, 128) != 0) return 207;
    if (shlSatU128(3, 4) != 48) return 208;

    if (shlSatU8Wide(1, 256) != 255) return 209;
    if (shlSatU8Wide(0, 256) != 0) return 210;
    if (shlSatU8Wide(3, 2) != 12) return 211;
    if (shlSatI8Wide(-1, 256) != -128) return 212;
    if (shlSatI8Wide(1, 256) != 127) return 213;
    if (shlSatI8Wide(0, 256) != 0) return 214;

    const u100_max = std.math.maxInt(u100);
    const i100_min = std.math.minInt(i100);
    const i100_max = std.math.maxInt(i100);
    const big_u: u100 = @as(u100, 1) << 90;
    if (mulSatU100(big_u, big_u) != u100_max) return 215;
    if (mulSatU100(1000, 2000) != 2000000) return 216;

    const big_i: i100 = @as(i100, 1) << 90;
    if (mulSatI100(-big_i, big_i) != i100_min) return 217;
    if (mulSatI100(big_i, big_i) != i100_max) return 218;
    if (mulSatI100(-big_i, -big_i) != i100_max) return 219;

    const ov = mulOvfU100(big_u, big_u);
    if (ov[1] != 1 or ov[0] != 0) return 220;
    const no_ov = mulOvfU100(1000, 2000);
    if (no_ov[1] != 0 or no_ov[0] != 2000000) return 221;
    return 0;
}

// 3. Tagged union with tag_align < payload_align and non-aligned payload_size (9 bytes).
const UnalignedTagUnion = union(enum(u32)) {
    a: [9]u8,
    b: u64,
};

const COMPTIME_UNION_B: UnalignedTagUnion = .{ .b = 0x1122334455667788 };
const COMPTIME_UNION_A: UnalignedTagUnion = .{ .a = .{ 1, 2, 3, 4, 5, 6, 7, 8, 9 } };

noinline fn inspectUnion(u: UnalignedTagUnion) u64 {
    return switch (u) {
        .a => |arr| @as(u64, arr[0]) + @as(u64, arr[8]) * 10,
        .b => |v| v,
    };
}

noinline fn testTaggedUnion(flag: bool) u32 {
    if (inspectUnion(COMPTIME_UNION_B) != 0x1122334455667788) return 301;
    if (inspectUnion(COMPTIME_UNION_A) != 91) return 302;

    var rt_u: UnalignedTagUnion = if (flag)
        .{ .b = 0xAABBCCDDEEFF0011 }
    else
        .{ .a = .{ 2, 0, 0, 0, 0, 0, 0, 0, 7 } };
    if (inspectUnion(rt_u) != 0xAABBCCDDEEFF0011) return 303;
    rt_u = .{ .a = .{ 3, 0, 0, 0, 0, 0, 0, 0, 4 } };
    if (inspectUnion(rt_u) != 43) return 304;
    return 0;
}

// 4. Float @min/@max NaN propagation.
noinline fn fmin64(x: f64, y: f64) f64 {
    return @min(x, y);
}

noinline fn fmax64(x: f64, y: f64) f64 {
    return @max(x, y);
}

noinline fn fmin32(x: f32, y: f32) f32 {
    return @min(x, y);
}

noinline fn fmax32(x: f32, y: f32) f32 {
    return @max(x, y);
}

noinline fn testFloatMinMax() u32 {
    const nan64 = std.math.nan(f64);
    const nan32 = std.math.nan(f32);
    if (fmin64(1.5, nan64) != 1.5) return 401;
    if (fmin64(nan64, 1.5) != 1.5) return 402;
    if (fmax64(1.5, nan64) != 1.5) return 403;
    if (fmax64(nan64, 1.5) != 1.5) return 404;
    if (fmin32(2.5, nan32) != 2.5) return 405;
    if (fmax32(2.5, nan32) != 2.5) return 406;
    if (fmin64(-3.0, 4.0) != -3.0) return 407;
    if (fmax64(-3.0, 4.0) != 4.0) return 408;
    return 0;
}

// 5. Float atomics + non-pow2 unsigned atomicRmw .Nand.
noinline fn testAtomics() u32 {
    var fx: f32 = 1.5;
    if (@atomicLoad(f32, &fx, .seq_cst) != 1.5) return 501;
    @atomicStore(f32, &fx, 2.5, .seq_cst);
    if (@atomicLoad(f32, &fx, .seq_cst) != 2.5) return 502;
    const old_x = @atomicRmw(f32, &fx, .Xchg, 3.0, .seq_cst);
    if (old_x != 2.5 or fx != 3.0) return 503;
    const old_add = @atomicRmw(f32, &fx, .Add, 1.25, .seq_cst);
    if (old_add != 3.0 or fx != 4.25) return 504;
    const old_min = @atomicRmw(f32, &fx, .Min, 2.0, .seq_cst);
    if (old_min != 4.25 or fx != 2.0) return 505;
    const old_max = @atomicRmw(f32, &fx, .Max, 7.5, .seq_cst);
    if (old_max != 2.0 or fx != 7.5) return 506;

    var dy: f64 = 10.0;
    @atomicStore(f64, &dy, 20.5, .seq_cst);
    if (@atomicLoad(f64, &dy, .seq_cst) != 20.5) return 509;

    var z: u5 = 0;
    _ = @atomicRmw(u5, &z, .Nand, 0, .seq_cst);
    const raw_byte: *const u8 = @ptrCast(&z);
    if (z != 0x1F or raw_byte.* != 0x1F) return 510;
    return 0;
}

// 6. Non-pow2 scalar <-> aggregate @bitCast ([3]u8 <-> u24).
noinline fn bytesToU24(x: [3]u8) u24 {
    return @bitCast(x);
}

noinline fn u24ToBytes(x: u24) [3]u8 {
    return @bitCast(x);
}

noinline fn testNonPow2BitCast() u32 {
    const src: [3]u8 = .{ 0x12, 0x34, 0x56 };
    const u: u24 = bytesToU24(src);
    const back: [3]u8 = u24ToBytes(u);
    if (back[0] != 0x12 or back[1] != 0x34 or back[2] != 0x56) return 601;
    // Little-endian host check: 0x563412
    if (@import("builtin").cpu.arch.endian() == .little and u != 0x563412) return 602;
    return 0;
}

// 7. Exported UAV + C ABI i8/i16 signext/zeroext check.
comptime {
    @export(&@as(u32, 0xCAFEBABE), .{ .name = "a2_exported_uav" });
}

export fn a2_c_abi_ext(a: i8, b: u8, c: i16, d: u16, e: bool) callconv(.c) i8 {
    const sum: i32 = @as(i32, a) + @as(i32, b) + @as(i32, c) + @as(i32, d) + @as(i32, @intFromBool(e));
    return @truncate(sum);
}

export fn main() callconv(.c) i32 {
    if (testBoolVec(false, true) != 0) return 1;
    if (testSatAndOvf() != 0) return 2;
    if (testTaggedUnion(true) != 0) return 3;
    if (testFloatMinMax() != 0) return 4;
    if (testAtomics() != 0) return 5;
    if (testNonPow2BitCast() != 0) return 6;
    if (a2_c_abi_ext(-1, 2, -3, 4, true) != 3) return 7;
    return 0;
}
