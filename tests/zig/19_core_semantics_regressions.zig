// Test 19: Comprehensive regressions for optionals (?[]T, ?anyerror, == / !=),
// packed struct/union equality & RMW allocs & @fieldParentPtr & C ABI,
// comptime fields in aggregate_init, under-aligned align(1) accesses,
// @call(.always_tail, ...), [volatile] mem ops, and inferred error sets.

const MyErr = error{ Alpha, Beta, Gamma };

// ---- Bug 1 & 2: Optionals & Packed Equality ----

const PackedU11 = packed struct(u11) {
    a: u3,
    b: u5,
    c: u3,
};

const PackedU32 = packed struct(u32) {
    lo: u8,
    mid: u16,
    hi: u8,
};

const PackedI16 = packed struct(i16) {
    val: i12,
    tag: u4,
};

const PackedU64 = packed struct(u64) {
    a: u32,
    b: u32,
};

const PackedU128 = packed struct(u128) {
    lo: u64,
    hi: u64,
};

const PackedUnion = packed union {
    raw: u16,
    parts: packed struct(u16) {
        lo: u8,
        hi: u8,
    },
};

noinline fn makeOptSlice(buf: []const i32, return_null: bool) ?[]const i32 {
    if (return_null) return null;
    return buf;
}

noinline fn mutateOptSlice(opt: *?[]u8, buf: []u8) void {
    opt.* = buf;
    if (opt.*) |*s| {
        s.*[0] = 77;
    }
}

noinline fn makeOptErr(code: u32) ?MyErr {
    return switch (code) {
        0 => null,
        1 => MyErr.Alpha,
        2 => MyErr.Beta,
        else => MyErr.Gamma,
    };
}

noinline fn makeOptAnyErr(code: u32) ?anyerror {
    return switch (code) {
        0 => null,
        1 => MyErr.Alpha,
        else => MyErr.Gamma,
    };
}

noinline fn checkOptErrPtr(p: *?MyErr) bool {
    if (p.* == null) {
        p.* = MyErr.Beta;
        return true;
    }
    return false;
}

noinline fn eqOptI32(a: ?i32, b: ?i32) bool {
    return a == b;
}

noinline fn neqOptI32(a: ?i32, b: ?i32) bool {
    return a != b;
}

noinline fn eqOptVoid(a: ?void, b: ?void) bool {
    return a == b;
}

noinline fn eqOptErr(a: ?anyerror, b: ?anyerror) bool {
    return a == b;
}

noinline fn eqOptAllowZero(a: ?*allowzero u32, b: ?*allowzero u32) bool {
    return a == b;
}

noinline fn eqNestedOpt(a: ??i32, b: ??i32) bool {
    return a == b;
}

noinline fn eqOptF64(a: ?f64, b: ?f64) bool {
    return a == b;
}

noinline fn eqPacked11(a: PackedU11, b: PackedU11) bool {
    return a == b;
}

noinline fn neqPackedUnion(a: PackedUnion, b: PackedUnion) bool {
    return a != b;
}

// ---- Bug 3: Structs & Tuples with comptime fields ----

const WithComptime = struct {
    comptime tag: u32 = 0xDEAD,
    x: i32,
    comptime label: []const u8 = "hello",
    y: i64,
    comptime magic: u64 = 123456,
};

noinline fn buildWithComptime(x: i32, y: i64) WithComptime {
    return .{ .x = x, .y = y };
}

const TupleWithComptime = struct { comptime u32 = 99, i32, comptime u64 = 777, i64 };

noinline fn buildTupleWithComptime(a: i32, b: i64) TupleWithComptime {
    return .{ 99, a, 777, b };
}

// ---- Bug 4: @fieldParentPtr & resolveConstPtr on packed struct ----

var global_packed: PackedU32 = .{ .lo = 0x11, .mid = 0x2233, .hi = 0x44 };
const global_packed_mid_ptr: *align(4:8:4) const u16 = &global_packed.mid;
const global_packed_hi_ptr: *align(4:24:4) const u8 = &global_packed.hi;

noinline fn packedParentLo(mid_ptr: *align(4:8:4) const u16) u8 {
    const parent: *const PackedU32 = @fieldParentPtr("mid", mid_ptr);
    return parent.lo;
}

noinline fn packedParentHi(lo_ptr: *align(4:0:4) const u8) u8 {
    const parent: *const PackedU32 = @fieldParentPtr("lo", lo_ptr);
    return parent.hi;
}

// ---- Bug 5: Under-aligned align(1) structs, slices, vectors, optionals, error unions ----

const UnalignedFields = struct {
    a: u8,
    b: u32 align(1),
    c: u64 align(1),
};

noinline fn makeUnaligned(a: u8, b: u32, c: u64) UnalignedFields {
    return .{ .a = a, .b = b, .c = c };
}

noinline fn readUnalignedSlice(s: []align(1) const u32, idx: usize) u32 {
    return s[idx];
}

noinline fn fillUnalignedSlice(s: []align(1) u32, val: u32) void {
    @memset(s, val);
}

noinline fn setUnalignedVecElem(v: *align(1) @Vector(4, u32), val: u32) void {
    v.*[1] = val;
}

noinline fn checkUnalignedOptPtr(p: *align(1) const ?*const u32) bool {
    return p.* != null;
}

noinline fn checkUnalignedOptSlice(p: *align(1) const ?[]const u8) bool {
    return p.* != null;
}

noinline fn checkUnalignedOptErr(p: *align(1) const ?MyErr) bool {
    return p.* != null;
}

noinline fn testUnalignedErrUnion(p: *align(1) (MyErr!u32)) MyErr!u32 {
    if (p.*) |v| {
        return v;
    } else |_| {
        p.* = 42;
        return try p.*;
    }
}

// ---- Bug 6: Local packed struct/union RMW on undefined alloc ----

const OuterWithPacked = struct {
    prefix: u8,
    p: PackedU32,
};

noinline fn initLocalPackedRmw(lo: u8, mid: u16, hi: u8) u32 {
    var p: PackedU32 = undefined;
    p.lo = lo;
    p.mid = mid;
    p.hi = hi;

    var u: PackedUnion = undefined;
    u.parts.lo = lo;
    u.parts.hi = hi;

    var outer: OuterWithPacked = undefined;
    outer.prefix = 1;
    outer.p.lo = lo;
    outer.p.mid = mid;
    outer.p.hi = hi;

    return @as(u32, @bitCast(p)) ^ @as(u32, u.raw) ^ @as(u32, @bitCast(outer.p));
}

// ---- Bug 7: @call(.always_tail, ...) ----

noinline fn tailSum(n: u64, acc: u64) u64 {
    if (n == 0) return acc;
    return @call(.always_tail, tailSum, .{ n - 1, acc + n });
}

const Pair = struct { a: u64, b: u64 };

noinline fn tailPair(n: u64, acc: u64) Pair {
    if (n == 0) return .{ .a = acc, .b = acc * 2 };
    return @call(.always_tail, tailPair, .{ n - 1, acc + n });
}

var global_tail_fn: *const fn (u64, u64) u64 = &tailSum;

fn tailIndirect(n: u64, acc: u64) u64 {
    return @call(.always_tail, global_tail_fn, .{ n, acc });
}

var global_indirect_entry: *const fn (u64, u64) u64 = &tailIndirect;

// ---- Bug 10: packed struct C ABI ----

export fn cPackedI16(p: PackedI16, delta: i16) callconv(.c) PackedI16 {
    return .{ .val = p.val + @as(i12, @truncate(delta)), .tag = p.tag +% 1 };
}

export fn cPackedU32(p: PackedU32) callconv(.c) PackedU32 {
    return .{ .lo = p.hi, .mid = p.mid +% 1, .hi = p.lo };
}

export fn cPackedU64(p: PackedU64) callconv(.c) PackedU64 {
    return .{ .a = p.a +% p.b, .b = p.b };
}

export fn cPackedU128(p: PackedU128) callconv(.c) PackedU128 {
    return .{ .lo = p.lo ^ p.hi, .hi = p.hi +% 1 };
}

// ---- Bug 12: [volatile] @memcpy, @memmove, @memset ----

noinline fn volatileMemOps(dst: []volatile u8, src: []const volatile u8, words: []volatile u32) void {
    @memcpy(dst, src);
    @memmove(dst[1..4], dst[0..3]);
    @memset(dst[0..1], 0x5A);
    @memset(words, 0x12345678);
}

// ---- Bug 13: inferred error set in error_set_has_value & @tagName rodata ----

noinline fn inferredErrFn(x: u32) !u32 {
    if (x == 0) return error.Zero;
    if (x == 1) return error.One;
    return x * 10;
}

const SmallErr = error{Zero};

noinline fn checkInferredErrCast(x: u32) u32 {
    const res = inferredErrFn(x) catch |err| {
        const narrow: SmallErr = @errorCast(err);
        return if (narrow == error.Zero) 999 else 0;
    };
    return res;
}

export fn main() i32 {
    // 1. Optional slices & optional error sets
    const data = [_]i32{ 10, 20, 30 };
    if (makeOptSlice(&data, true) != null) return 1;
    const s = makeOptSlice(&data, false) orelse return 2;
    if (s.len != 3 or s[1] != 20) return 3;

    var buf = [_]u8{ 1, 2, 3 };
    var opt_sl: ?[]u8 = null;
    if (opt_sl != null) return 4;
    mutateOptSlice(&opt_sl, &buf);
    const unwrapped_sl = opt_sl orelse return 5;
    if (unwrapped_sl.len != 3 or unwrapped_sl[0] != 77) return 6;

    if (makeOptErr(0) != null) return 7;
    const e1 = makeOptErr(1) orelse return 8;
    if (e1 != MyErr.Alpha) return 9;
    var opt_err: ?MyErr = null;
    if (!checkOptErrPtr(&opt_err)) return 10;
    if ((opt_err orelse return 11) != MyErr.Beta) return 12;

    // 2. == / != on optionals & packed structs/unions
    if (!eqOptI32(null, null)) return 13;
    if (eqOptI32(null, 5)) return 14;
    if (eqOptI32(5, null)) return 15;
    if (!eqOptI32(5, 5)) return 16;
    if (eqOptI32(5, 6)) return 17;
    if (!neqOptI32(null, 5)) return 18;
    if (neqOptI32(null, null)) return 19;

    if (!eqOptVoid(null, null)) return 20;
    if (!eqOptVoid({}, {})) return 21;
    if (eqOptVoid(null, {})) return 22;

    if (!eqOptErr(makeOptAnyErr(0), null)) return 23;
    if (!eqOptErr(makeOptAnyErr(1), MyErr.Alpha)) return 24;
    if (eqOptErr(makeOptAnyErr(1), makeOptAnyErr(2))) return 25;

    const az0: *allowzero u32 = @ptrFromInt(0);
    var local_u32: u32 = 9;
    const az1: *allowzero u32 = @ptrCast(&local_u32);
    if (!eqOptAllowZero(null, null)) return 26;
    if (eqOptAllowZero(null, az0)) return 27;
    if (!eqOptAllowZero(az0, az0)) return 28;
    if (eqOptAllowZero(az0, az1)) return 29;

    if (!eqNestedOpt(null, null)) return 30;
    if (eqNestedOpt(null, @as(?i32, null))) return 31;
    if (!eqNestedOpt(@as(?i32, null), @as(?i32, null))) return 32;
    if (!eqNestedOpt(@as(?i32, 7), @as(?i32, 7))) return 33;

    if (!eqOptF64(null, null)) return 34;
    if (eqOptF64(@as(f64, 1.5), @as(f64, 2.5))) return 35;

    const p11_a = PackedU11{ .a = 5, .b = 19, .c = 3 };
    const p11_b = PackedU11{ .a = 5, .b = 19, .c = 3 };
    const p11_c = PackedU11{ .a = 5, .b = 18, .c = 3 };
    if (!eqPacked11(p11_a, p11_b)) return 36;
    if (eqPacked11(p11_a, p11_c)) return 37;

    const pu1 = PackedUnion{ .raw = 0x1234 };
    const pu2 = PackedUnion{ .parts = .{ .lo = 0x34, .hi = 0x12 } };
    const pu3 = PackedUnion{ .raw = 0x5678 };
    if (neqPackedUnion(pu1, pu2)) return 38;
    if (!neqPackedUnion(pu1, pu3)) return 39;

    // 3. Structs & tuples with comptime fields
    const wc = buildWithComptime(-42, 9876543210);
    if (wc.x != -42 or wc.y != 9876543210 or wc.tag != 0xDEAD) return 40;
    const twc = buildTupleWithComptime(123, -456789);
    if (twc[0] != 99 or twc[1] != 123 or twc[2] != 777 or twc[3] != -456789) return 41;

    // 4. @fieldParentPtr & resolveConstPtr on packed struct
    if (global_packed_mid_ptr.* != 0x2233) return 42;
    if (global_packed_hi_ptr.* != 0x44) return 43;
    if (packedParentLo(&global_packed.mid) != 0x11) return 44;
    if (packedParentHi(&global_packed.lo) != 0x44) return 45;

    // 5. Under-aligned align(1) structs, slices, vectors, optionals, error unions
    const uf = makeUnaligned(7, 0xAABBCCDD, 0x0102030405060708);
    if (uf.a != 7 or uf.b != 0xAABBCCDD or uf.c != 0x0102030405060708) return 46;

    var raw_bytes: [25]u8 = @splat(0);
    const unaligned_u32s: []align(1) u32 = @as([*]align(1) u32, @ptrCast(&raw_bytes[1]))[0..4];
    fillUnalignedSlice(unaligned_u32s, 0x11223344);
    if (readUnalignedSlice(unaligned_u32s, 2) != 0x11223344) return 47;

    const unaligned_vec: *align(1) @Vector(4, u32) = @ptrCast(&raw_bytes[1]);
    setUnalignedVecElem(unaligned_vec, 0x99887766);
    if (readUnalignedSlice(unaligned_u32s, 1) != 0x99887766) return 48;

    const UnalignedOpts = struct {
        pad: u8 = 0,
        op: ?*const u32 align(1) = null,
        os: ?[]const u8 align(1) = null,
        oe: ?MyErr align(1) = null,
        eu: (MyErr!u32) align(1) = MyErr.Alpha,
    };
    var uo: UnalignedOpts = .{
        .op = &local_u32,
        .os = "ok",
        .oe = MyErr.Gamma,
        .eu = MyErr.Alpha,
    };
    if (!checkUnalignedOptPtr(&uo.op)) return 49;
    if (!checkUnalignedOptSlice(&uo.os)) return 50;
    if (!checkUnalignedOptErr(&uo.oe)) return 51;
    const eu_val = testUnalignedErrUnion(&uo.eu) catch return 52;
    if (eu_val != 42) return 53;

    // 6. Local packed struct/union RMW on undefined alloc
    const rmw = initLocalPackedRmw(0xAB, 0x1234, 0xCD);
    if (rmw != 0xCDAB) return 54;

    // 7. @call(.always_tail, ...)
    // 10000 calls (fast under --interp and verifies tailcall + ret_out forwarding + indirect tailcall)
    const ts = tailSum(10000, 0);
    if (ts != 50005000) return 55;
    const tp = tailPair(1000, 0);
    if (tp.a != 500500 or tp.b != 1001000) return 56;
    const ti = global_indirect_entry(500, 0);
    if (ti != 125250) return 57;

    // 10. packed struct C ABI (i16 signext, u32 zeroext, u64, u128)
    const pi16 = cPackedI16(.{ .val = -100, .tag = 3 }, 25);
    if (pi16.val != -75 or pi16.tag != 4) return 58;
    const pu32 = cPackedU32(.{ .lo = 0x12, .mid = 0x3456, .hi = 0x78 });
    if (pu32.lo != 0x78 or pu32.mid != 0x3457 or pu32.hi != 0x12) return 59;
    const pu64 = cPackedU64(.{ .a = 100, .b = 250 });
    if (pu64.a != 350 or pu64.b != 250) return 60;
    const pu128 = cPackedU128(.{ .lo = 0xFF, .hi = 0x0F });
    if (pu128.lo != 0xF0 or pu128.hi != 0x10) return 61;

    // 12. [volatile] @memcpy, @memmove, @memset
    var vsrc = [_]u8{ 10, 20, 30, 40 };
    var vdst = [_]u8{ 0, 0, 0, 0 };
    var vwords = [_]u32{ 0, 0, 0 };
    volatileMemOps(&vdst, &vsrc, &vwords);
    if (vdst[0] != 0x5A or vdst[1] != 10 or vdst[2] != 20 or vdst[3] != 30) return 62;
    if (vwords[0] != 0x12345678 or vwords[2] != 0x12345678) return 63;

    // 13. Inferred error set
    if (checkInferredErrCast(0) != 999) return 64;
    if (checkInferredErrCast(3) != 30) return 65;

    return 0;
}
