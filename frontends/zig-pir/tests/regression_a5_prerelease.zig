// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT
//
// Regression tests for zig-pir pre-release fixes (C6, H2, H8, M8, M9, L2).

const std = @import("std");

// H8: Multiple @export on the same Nav (function + global) and UAV via .alias
fn sharedTargetFn(x: i32) callconv(.c) i32 {
    return x * 3 + 1;
}

var shared_global: i32 = 1234;
const shared_uav: [2]u32 = .{ 0xAABBCCDD, 0x11223344 };

comptime {
    @export(&sharedTargetFn, .{ .name = "zig_a5_fn_primary" });
    @export(&sharedTargetFn, .{ .name = "zig_a5_fn_alias" });
    @export(&shared_global, .{ .name = "zig_a5_glob_primary" });
    @export(&shared_global, .{ .name = "zig_a5_glob_alias" });
    @export(&shared_uav, .{ .name = "zig_a5_uav_primary" });
    @export(&shared_uav, .{ .name = "zig_a5_uav_alias" });
}

extern fn zig_a5_fn_primary(x: i32) callconv(.c) i32;
extern fn zig_a5_fn_alias(x: i32) callconv(.c) i32;
extern var zig_a5_glob_primary: i32;
extern var zig_a5_glob_alias: i32;
extern const zig_a5_uav_primary: [2]u32;
extern const zig_a5_uav_alias: [2]u32;

// M8a: resolveConstPtr .arr_elem on *[N]T
const g_arr: [4]u32 = .{ 10, 20, 30, 40 };
const g_arr_elem2_ptr: *const u32 = &g_arr[2];

// C6: @byteSwap on SIMD vectors
noinline fn testVecByteSwap() u32 {
    const v4: @Vector(4, u32) = .{ 0x01020304, 0x11223344, 0xAABBCCDD, 0xDEADBEEF };
    const s4 = @byteSwap(v4);
    if (s4[0] != 0x04030201) return 101;
    if (s4[1] != 0x44332211) return 102;
    if (s4[2] != 0xDDCCBBAA) return 103;
    if (s4[3] != 0xEFBEADDE) return 104;

    const v8: @Vector(8, u16) = .{ 0x0102, 0x0304, 0x0506, 0x0708, 0x090A, 0x0B0C, 0x0D0E, 0x0F10 };
    const s8 = @byteSwap(v8);
    if (s8[0] != 0x0201 or s8[7] != 0x100F) return 105;

    const v2: @Vector(2, u64) = .{ 0x0102030405060708, 0x1122334455667788 };
    const s2 = @byteSwap(v2);
    if (s2[0] != 0x0807060504030201 or s2[1] != 0x8877665544332211) return 106;

    const vb: @Vector(16, u8) = @splat(0x5A);
    const sb = @byteSwap(vb);
    if (sb[0] != 0x5A or sb[15] != 0x5A) return 107;
    return 0;
}

// H2: Self-assign aggregate (memmove)
const BigStruct = struct {
    a: u64,
    b: u64,
    c: u64,
    d: u64,
};

noinline fn copySelf(p: *BigStruct, q: *const BigStruct) void {
    p.* = q.*;
}

noinline fn testAggSelfCopy() u32 {
    var s: BigStruct = .{ .a = 1, .b = 2, .c = 3, .d = 4 };
    copySelf(&s, &s);
    if (s.a != 1 or s.b != 2 or s.c != 3 or s.d != 4) return 201;
    return 0;
}

// H8: Verify multiple @export aliases share identical addresses & behavior
noinline fn testMultiExports() u32 {
    if (zig_a5_fn_primary(10) != 31) return 301;
    if (zig_a5_fn_alias(10) != 31) return 302;
    if (@intFromPtr(&zig_a5_fn_primary) != @intFromPtr(&zig_a5_fn_alias)) return 303;

    if (zig_a5_glob_primary != 1234 or zig_a5_glob_alias != 1234) return 304;
    zig_a5_glob_alias = 5678;
    if (zig_a5_glob_primary != 5678) return 305;
    if (@intFromPtr(&zig_a5_glob_primary) != @intFromPtr(&zig_a5_glob_alias)) return 306;

    if (zig_a5_uav_primary[0] != 0xAABBCCDD or zig_a5_uav_alias[1] != 0x11223344) return 307;
    if (@intFromPtr(&zig_a5_uav_primary) != @intFromPtr(&zig_a5_uav_alias)) return 308;
    return 0;
}

// M8 + M9: Const arr_elem pointer + bool vector + reused vec_mask_vals
noinline fn testArrElemAndVecMask(a: @Vector(4, i32), b: @Vector(4, i32)) u32 {
    if (g_arr_elem2_ptr.* != 30) return 401;
    if (@intFromPtr(g_arr_elem2_ptr) != @intFromPtr(&g_arr) + 8) return 402;

    const mask = a < b;
    // Use `mask` multiple times via bitcast/indexing so vec_mask_vals materialization & caching is exercised
    const u4m: u4 = @bitCast(mask);
    const u4m2: u4 = @bitCast(mask);
    if (u4m != u4m2) return 403;
    if (u4m != 0b0101) return 404;

    var bv16: @Vector(16, bool) = .{
        true,  false, true,  false, false, false, false, false,
        true,  false, false, false, false, false, false, true,
    };
    _ = &bv16;
    const u16v: u16 = @bitCast(bv16);
    if (u16v != 0x8105) return 405;
    return 0;
}

export fn main() callconv(.c) c_int {
    const r1 = testVecByteSwap();
    if (r1 != 0) return @intCast(r1);
    const r2 = testAggSelfCopy();
    if (r2 != 0) return @intCast(r2);
    const r3 = testMultiExports();
    if (r3 != 0) return @intCast(r3);
    const r4 = testArrElemAndVecMask(.{ 1, 5, 2, 9 }, .{ 2, 3, 8, 1 });
    if (r4 != 0) return @intCast(r4);
    return 0;
}
