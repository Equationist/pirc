// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: BSD-3-Clause
//
// Regression tests for Track Fix_A5b (zig-pir):
// - P0 assembleModule() ordering (extern func registering C-ABI type before emission)
// - P0 duplicate extern symbol names & extern matching defined/exported symbol
// - P0 resolveConstPtr() on tagged union (.@"union")
// - P0 f16 first-class scalar ops, conversions, libm math, and atomics
// - P1 signext/zeroext on i32/u32 for powerpc64le/s390x/sparc64
// - P1 getOrRegisterCAbiType() layout(...) for under-aligned struct fields
// - P2 atomic helper refactoring (packed struct, f16, non-pow2 int CAS loop)

const std = @import("std");

// 1. Struct with under-aligned field (`u64 align(1)`) -> must emit `layout(size 9, align 1)`
pub const UnderAligned = extern struct {
    tag: u8,
    val: u64 align(1),
};

// Only referenced via taking address of an extern func (so type is registered
// during emitExternDecls(), testing assembleModule() ordering!).
const ExternOnlyStruct = extern struct {
    a: u16,
    b: u64 align(1),
};
extern fn a5b_extern_only_fn(s: ExternOnlyStruct) ExternOnlyStruct;

export fn a5b_get_extern_only_fn_ptr() callconv(.c) *const anyopaque {
    return @ptrCast(&a5b_extern_only_fn);
}

// 2. Duplicate extern symbol names across distinct namespaces + colliding with local export
const Ns1 = struct {
    extern fn a5b_dup_ext_fn(x: i32) i32;
    extern var a5b_dup_ext_var: i32;
    extern fn a5b_defined_in_mod(x: i32) i32;
};

const Ns2 = struct {
    extern fn a5b_dup_ext_fn(x: i32) i32;
    extern var a5b_dup_ext_var: i32;
};

export fn a5b_defined_in_mod(x: i32) callconv(.c) i32 {
    return x + 7;
}

export fn a5b_use_dup_externs(which: i32) callconv(.c) usize {
    if (which == 0) return @intFromPtr(&Ns1.a5b_dup_ext_fn);
    if (which == 1) return @intFromPtr(&Ns2.a5b_dup_ext_fn);
    if (which == 2) return @intFromPtr(&Ns1.a5b_dup_ext_var);
    if (which == 3) return @intFromPtr(&Ns2.a5b_dup_ext_var);
    return @intFromPtr(&Ns1.a5b_defined_in_mod);
}

// 3. C ABI i32/u32 signext/zeroext check (for ppc64le/s390x/sparc64) + UnderAligned byval/retbuf
export fn a5b_c_abi_i32(a: i32, b: u32) callconv(.c) i32 {
    return a +% @as(i32, @bitCast(b));
}

export fn a5b_c_abi_underaligned(s: UnderAligned) callconv(.c) UnderAligned {
    return .{ .tag = s.tag +% 1, .val = s.val +% 10 };
}

// 4. resolveConstPtr() on tagged union where tag_align >= payload_align (payload_off > 0)
const TagFirstUnion = union(enum(u64)) {
    small: u8,
    medium: u32,
};

const global_tag_first: TagFirstUnion = .{ .medium = 0x12345678 };
const ptr_to_union_field: *const u32 = &global_tag_first.medium;

noinline fn testConstUnionFieldPtr() u32 {
    const v = ptr_to_union_field.*;
    if (v != 0x12345678) return 401;
    const base_addr = @intFromPtr(&global_tag_first);
    const field_addr = @intFromPtr(ptr_to_union_field);
    if (field_addr != base_addr + 8) return 402;
    return 0;
}

// 5. f16 native PIR scalar ops, conversions, libm math, and atomics
noinline fn f16Add(a: f16, b: f16) f16 {
    return a + b;
}

noinline fn f16ToF32(a: f16) f32 {
    return @floatCast(a);
}

noinline fn f32ToF16(a: f32) f16 {
    return @floatCast(a);
}

noinline fn f16ToI32(a: f16) i32 {
    return @intFromFloat(a);
}

noinline fn i32ToF16(a: i32) f16 {
    return @floatFromInt(a);
}

noinline fn testF16() u32 {
    const a: f16 = 1.5;
    const b: f16 = 2.25;
    const sum = f16Add(a, b);
    if (sum != @as(f16, 3.75)) return 501;

    const f32v = f16ToF32(sum);
    if (f32v != 3.75) return 502;
    if (f32ToF16(f32v) != @as(f16, 3.75)) return 503;

    const iv = f16ToI32(@as(f16, -7.0));
    if (iv != -7) return 504;
    if (i32ToF16(12) != @as(f16, 12.0)) return 505;

    const neg = -a;
    if (@abs(neg) != a) return 506;
    if (@min(a, b) != a) return 507;
    if (@max(a, b) != b) return 508;

    // f16 atomic load/store/rmw
    var af: f16 = 4.0;
    const old_f = @atomicRmw(f16, &af, .Add, 2.5, .seq_cst);
    if (old_f != @as(f16, 4.0)) return 509;
    if (@atomicLoad(f16, &af, .seq_cst) != @as(f16, 6.5)) return 510;
    @atomicStore(f16, &af, 8.0, .seq_cst);
    const old_f2 = @atomicRmw(f16, &af, .Xchg, 10.0, .seq_cst);
    if (old_f2 != @as(f16, 8.0)) return 511;
    if (@atomicLoad(f16, &af, .seq_cst) != @as(f16, 10.0)) return 512;

    return 0;
}

// 6. Atomics on packed struct (.aggregate) and non-pow2 int (CAS loop)
const Flags = packed struct(u32) {
    a: u8,
    b: u8,
    c: u16,
};

noinline fn testAtomics() u32 {
    const init_fl: Flags = .{ .a = 1, .b = 2, .c = 300 };
    var fl: Flags = init_fl;
    const prev = @atomicRmw(Flags, &fl, .Xchg, .{ .a = 9, .b = 8, .c = 700 }, .seq_cst);
    if (prev.a != 1 or prev.b != 2 or prev.c != 300) return 601;
    const cur = @atomicLoad(Flags, &fl, .seq_cst);
    if (cur.a != 9 or cur.b != 8 or cur.c != 700) return 602;

    var x: u7 = 10;
    const p1 = @atomicRmw(u7, &x, .Add, 5, .seq_cst);
    if (p1 != 10 or x != 15) return 603;
    const p2 = @atomicRmw(u7, &x, .Max, 42, .seq_cst);
    if (p2 != 15 or x != 42) return 604;
    const p3 = @atomicRmw(u7, &x, .Min, 20, .seq_cst);
    if (p3 != 42 or x != 20) return 605;

    return 0;
}

export fn main() callconv(.c) c_int {
    const r1 = testConstUnionFieldPtr();
    if (r1 != 0) return @intCast(r1);
    const r2 = testF16();
    if (r2 != 0) return @intCast(r2);
    const r3 = testAtomics();
    if (r3 != 0) return @intCast(r3);
    if (Ns1.a5b_defined_in_mod(35) != 42) return 701;
    const ua = a5b_c_abi_underaligned(.{ .tag = 5, .val = 100 });
    if (ua.tag != 6 or ua.val != 110) return 702;
    return 0;
}
