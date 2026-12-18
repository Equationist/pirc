// Test 18: SIMD vector @intCast/@truncate, mul_sat, shl_sat, @divFloor, @mod, and bit-count builtins.

noinline fn testIntCasts(a16: @Vector(4, i16), u16v: @Vector(4, u16), a32: @Vector(4, i32)) i32 {
    const ext_s: @Vector(4, i32) = @intCast(a16);
    const ext_u: @Vector(4, u32) = @intCast(u16v);
    const same_w: @Vector(4, u32) = @intCast(a32);
    const trunc_s: @Vector(4, i16) = @truncate(a32);
    // Mixed aggregate (@Vector(4, u8)) <-> native (@Vector(4, u32))
    const narrow_u8: @Vector(4, u8) = @truncate(ext_u);
    const widen_u32: @Vector(4, u32) = @intCast(narrow_u8);

    if (ext_s[0] != -300 or ext_s[1] != 0 or ext_s[2] != 42 or ext_s[3] != -1) return 1;
    if (ext_u[0] != 65535 or ext_u[1] != 256 or ext_u[2] != 7 or ext_u[3] != 0) return 2;
    if (same_w[0] != 10 or same_w[1] != 20 or same_w[2] != 30 or same_w[3] != 40) return 3;
    if (trunc_s[0] != 10 or trunc_s[1] != 20 or trunc_s[2] != 30 or trunc_s[3] != 40) return 4;
    if (widen_u32[0] != 255 or widen_u32[1] != 0 or widen_u32[2] != 7 or widen_u32[3] != 0) return 5;
    return 0;
}

noinline fn testSatMulAndShl(
    sa: @Vector(4, i16),
    sb: @Vector(4, i16),
    ua: @Vector(4, u16),
    ub: @Vector(4, u16),
    sh: @Vector(4, u4),
) i32 {
    const smul = sa *| sb;
    if (smul[0] != 32767 or smul[1] != -32768 or smul[2] != 12 or smul[3] != -15) return 10;

    const umul = ua *| ub;
    if (umul[0] != 65535 or umul[1] != 0 or umul[2] != 60 or umul[3] != 65535) return 11;

    const sshl = sa <<| sh;
    // sa = {1000, -1000, 3, -5}, sh = {6, 6, 2, 1}
    if (sshl[0] != 32767 or sshl[1] != -32768 or sshl[2] != 12 or sshl[3] != -10) return 12;

    const ushl = ua <<| sh;
    // ua = {1000, 0, 12, 40000}, sh = {6, 6, 2, 1}
    if (ushl[0] != 64000 or ushl[1] != 0 or ushl[2] != 48 or ushl[3] != 65535) return 13;

    return 0;
}

noinline fn testDivFloorAndMod(
    sa: @Vector(4, i32),
    sb: @Vector(4, i32),
    ua: @Vector(4, u32),
    ub: @Vector(4, u32),
    fa: @Vector(4, f32),
    fb: @Vector(4, f32),
    agg_a: @Vector(3, i32),
    agg_b: @Vector(3, i32),
) i32 {
    const sdf = @divFloor(sa, sb);
    // {-7, 7, -8, 8} / {3, 3, 4, 3} -> {-3, 2, -2, 2}
    if (sdf[0] != -3 or sdf[1] != 2 or sdf[2] != -2 or sdf[3] != 2) return 20;

    const sm = @mod(sa, sb);
    // {-7, 7, -8, 8} mod {3, 3, 4, 3} -> {2, 1, 0, 2}
    if (sm[0] != 2 or sm[1] != 1 or sm[2] != 0 or sm[3] != 2) return 21;

    const udf = @divFloor(ua, ub);
    const um = @mod(ua, ub);
    if (udf[0] != 3 or udf[1] != 0 or udf[2] != 5 or udf[3] != 2) return 22;
    if (um[0] != 1 or um[1] != 2 or um[2] != 0 or um[3] != 3) return 23;

    const fdf = @divFloor(fa, fb);
    if (fdf[0] != -3.0 or fdf[1] != 2.0 or fdf[2] != -2.0 or fdf[3] != 2.0) return 24;

    const agg_df = @divFloor(agg_a, agg_b);
    const agg_m = @mod(agg_a, agg_b);
    if (agg_df[0] != -3 or agg_df[1] != 2 or agg_df[2] != -1) return 25;
    if (agg_m[0] != 2 or agg_m[1] != 1 or agg_m[2] != 3) return 26;

    return 0;
}

noinline fn testBitCounts(v: @Vector(4, u32), agg_v: @Vector(3, u16)) i32 {
    const lz = @clz(v);
    const tz = @ctz(v);
    const pc = @popCount(v);
    // v = {0, 1, 0x80000000, 0x00FF00F0}
    if (lz[0] != 32 or lz[1] != 31 or lz[2] != 0 or lz[3] != 8) return 30;
    if (tz[0] != 32 or tz[1] != 0 or tz[2] != 31 or tz[3] != 4) return 31;
    if (pc[0] != 0 or pc[1] != 1 or pc[2] != 1 or pc[3] != 12) return 32;

    const agg_pc = @popCount(agg_v);
    if (agg_pc[0] != 0 or agg_pc[1] != 4 or agg_pc[2] != 16) return 33;
    return 0;
}

const Vec4f = @Vector(4, f32);
const Vec3f = @Vector(3, f32);
const Vec2d = @Vector(2, f64);
const Vec4i = @Vector(4, i32);
const Vec8u16 = @Vector(8, u16);
const Vec16u8 = @Vector(16, u8);

noinline fn copyVec4fMany(dst: [*]Vec4f, src: [*]const Vec4f, n: usize) void {
    var i: usize = 0;
    while (i < n) : (i += 1) {
        dst[i] = src[i];
    }
}

noinline fn copyVec4fPtrArith(dst: [*]Vec4f, src: [*]const Vec4f, n: usize) void {
    var i: usize = 0;
    while (i < n) : (i += 1) {
        (dst + i)[0] = (src + i)[0];
    }
    // Also exercise ptr_sub from end pointer.
    const dst_end = dst + n;
    const src_end = src + n;
    var k: usize = 1;
    while (k <= n) : (k += 1) {
        const d = (dst_end - k)[0];
        const s = (src_end - k)[0];
        (dst_end - k)[0] = d + s;
    }
}

noinline fn copyVec4fSlice(dst: []Vec4f, src: []const Vec4f) void {
    for (0..dst.len) |i| {
        dst[i] = src[i];
    }
}

noinline fn copyVec2dMany(dst: [*]Vec2d, src: [*]const Vec2d, n: usize) void {
    var i: usize = 0;
    while (i < n) : (i += 1) {
        dst[i] = src[i];
    }
}

noinline fn copyVec4iMany(dst: [*]Vec4i, src: [*]const Vec4i, n: usize) void {
    var i: usize = 0;
    while (i < n) : (i += 1) {
        dst[i] = src[i];
    }
}

noinline fn copyVec8u16Many(dst: [*]Vec8u16, src: [*]const Vec8u16, n: usize) void {
    var i: usize = 0;
    while (i < n) : (i += 1) {
        dst[i] = src[i];
    }
}

noinline fn copyVec16u8Many(dst: [*]Vec16u8, src: [*]const Vec16u8, n: usize) void {
    var i: usize = 0;
    while (i < n) : (i += 1) {
        dst[i] = src[i];
    }
}

noinline fn copyVec3fMany(dst: [*]Vec3f, src: [*]const Vec3f, n: usize) void {
    var i: usize = 0;
    while (i < n) : (i += 1) {
        dst[i] = src[i];
    }
}

noinline fn copyArr4iMany(dst: [*][4]i32, src: [*]const [4]i32, n: usize) void {
    var i: usize = 0;
    while (i < n) : (i += 1) {
        dst[i] = src[i];
    }
}

noinline fn memcpyVec4fFromMany(dst: []Vec4f, src: [*]const Vec4f) void {
    @memcpy(dst, src);
}

noinline fn singleVecPtrLaneRead(v: *const Vec4f) f32 {
    return v[0] + v[3];
}

noinline fn singleArrayOfVecPtrRead(arr: *const [4]Vec4f, idx: usize) Vec4f {
    return arr[idx];
}

noinline fn testVectorPointerStrides() i32 {
    // 1. [*]@Vector(4, f32), []@Vector(4, f32), and ptr_add/ptr_sub
    var src4f = [4]Vec4f{
        .{ 1.0, 2.0, 3.0, 4.0 },
        .{ 11.0, 12.0, 13.0, 14.0 },
        .{ 21.0, 22.0, 23.0, 24.0 },
        .{ 31.0, 32.0, 33.0, 34.0 },
    };
    var dst4f = [4]Vec4f{
        .{ 0, 0, 0, 0 },
        .{ 0, 0, 0, 0 },
        .{ 0, 0, 0, 0 },
        .{ 0, 0, 0, 0 },
    };
    const p4f: [*]const Vec4f = &src4f;
    if (@intFromPtr(&p4f[1]) - @intFromPtr(&p4f[0]) != @sizeOf(Vec4f)) return 40;
    if (@intFromPtr(p4f + 1) - @intFromPtr(p4f) != @sizeOf(Vec4f)) return 41;

    copyVec4fMany(&dst4f, &src4f, 4);
    for (0..4) |i| {
        const base: f32 = @floatFromInt(i * 10);
        if (dst4f[i][0] != base + 1.0 or dst4f[i][1] != base + 2.0 or
            dst4f[i][2] != base + 3.0 or dst4f[i][3] != base + 4.0) return 42;
    }

    var dst4f_sl = [4]Vec4f{
        .{ 0, 0, 0, 0 },
        .{ 0, 0, 0, 0 },
        .{ 0, 0, 0, 0 },
        .{ 0, 0, 0, 0 },
    };
    copyVec4fSlice(&dst4f_sl, &src4f);
    for (0..4) |i| {
        const base: f32 = @floatFromInt(i * 10);
        if (dst4f_sl[i][0] != base + 1.0 or dst4f_sl[i][1] != base + 2.0 or
            dst4f_sl[i][2] != base + 3.0 or dst4f_sl[i][3] != base + 4.0) return 43;
    }

    var dst4f_arith = [4]Vec4f{
        .{ 0, 0, 0, 0 },
        .{ 0, 0, 0, 0 },
        .{ 0, 0, 0, 0 },
        .{ 0, 0, 0, 0 },
    };
    copyVec4fPtrArith(&dst4f_arith, &src4f, 4);
    for (0..4) |i| {
        const base: f32 = @floatFromInt(i * 10);
        if (dst4f_arith[i][0] != (base + 1.0) * 2.0 or dst4f_arith[i][1] != (base + 2.0) * 2.0 or
            dst4f_arith[i][2] != (base + 3.0) * 2.0 or dst4f_arith[i][3] != (base + 4.0) * 2.0) return 44;
    }

    // Also verify @memcpy with slice dst + many-ptr src of Vec4f
    var dst4f_mc = [4]Vec4f{
        .{ 0, 0, 0, 0 },
        .{ 0, 0, 0, 0 },
        .{ 0, 0, 0, 0 },
        .{ 0, 0, 0, 0 },
    };
    memcpyVec4fFromMany(&dst4f_mc, &src4f);
    for (0..4) |i| {
        const base: f32 = @floatFromInt(i * 10);
        if (dst4f_mc[i][0] != base + 1.0 or dst4f_mc[i][1] != base + 2.0 or
            dst4f_mc[i][2] != base + 3.0 or dst4f_mc[i][3] != base + 4.0) return 45;
    }

    // Single-item pointer *const Vec4f must still index individual scalar lanes,
    // and single-item pointer *const [4]Vec4f must stride by @sizeOf(Vec4f).
    if (singleVecPtrLaneRead(&src4f[2]) != 45.0) return 46;
    const v2 = singleArrayOfVecPtrRead(&src4f, 2);
    if (v2[0] != 21.0 or v2[1] != 22.0 or v2[2] != 23.0 or v2[3] != 24.0) return 62;

    // 2. [*]@Vector(2, f64)
    var src2d = [3]Vec2d{
        .{ 1.5, -2.5 },
        .{ 10.25, -20.75 },
        .{ 100.125, -200.625 },
    };
    var dst2d = [3]Vec2d{ .{ 0, 0 }, .{ 0, 0 }, .{ 0, 0 } };
    copyVec2dMany(&dst2d, &src2d, 3);
    if (dst2d[0][0] != 1.5 or dst2d[0][1] != -2.5) return 47;
    if (dst2d[1][0] != 10.25 or dst2d[1][1] != -20.75) return 48;
    if (dst2d[2][0] != 100.125 or dst2d[2][1] != -200.625) return 49;

    // 3. [*]@Vector(4, i32)
    var src4i = [3]Vec4i{
        .{ -10, 20, -30, 40 },
        .{ 101, -202, 303, -404 },
        .{ 1001, 2002, -3003, -4004 },
    };
    var dst4i = [3]Vec4i{ .{ 0, 0, 0, 0 }, .{ 0, 0, 0, 0 }, .{ 0, 0, 0, 0 } };
    copyVec4iMany(&dst4i, &src4i, 3);
    if (dst4i[0][0] != -10 or dst4i[0][1] != 20 or dst4i[0][2] != -30 or dst4i[0][3] != 40) return 50;
    if (dst4i[1][0] != 101 or dst4i[1][1] != -202 or dst4i[1][2] != 303 or dst4i[1][3] != -404) return 51;
    if (dst4i[2][0] != 1001 or dst4i[2][1] != 2002 or dst4i[2][2] != -3003 or dst4i[2][3] != -4004) return 52;

    // 4. [*]@Vector(8, u16)
    var src8u16 = [3]Vec8u16{
        .{ 1, 2, 3, 4, 5, 6, 7, 8 },
        .{ 101, 102, 103, 104, 105, 106, 107, 108 },
        .{ 201, 202, 203, 204, 205, 206, 207, 208 },
    };
    var dst8u16 = [3]Vec8u16{
        .{ 0, 0, 0, 0, 0, 0, 0, 0 },
        .{ 0, 0, 0, 0, 0, 0, 0, 0 },
        .{ 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    copyVec8u16Many(&dst8u16, &src8u16, 3);
    for (0..3) |i| {
        const base: u16 = @intCast(i * 100);
        if (dst8u16[i][0] != base + 1 or dst8u16[i][3] != base + 4 or dst8u16[i][7] != base + 8) return 53;
    }

    // 5. [*]@Vector(16, u8)
    var src16u8 = [3]Vec16u8{
        .{ 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 11, 12, 13, 14, 15, 16 },
        .{ 21, 22, 23, 24, 25, 26, 27, 28, 29, 30, 31, 32, 33, 34, 35, 36 },
        .{ 41, 42, 43, 44, 45, 46, 47, 48, 49, 50, 51, 52, 53, 54, 55, 56 },
    };
    var dst16u8 = [3]Vec16u8{
        .{ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        .{ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
        .{ 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0 },
    };
    copyVec16u8Many(&dst16u8, &src16u8, 3);
    for (0..3) |i| {
        const base: u8 = @intCast(i * 20);
        if (dst16u8[i][0] != base + 1 or dst16u8[i][7] != base + 8 or dst16u8[i][15] != base + 16) return 54;
    }

    // 6. Non-power-of-two vector [*]@Vector(3, f32)
    var src3f = [3]Vec3f{
        .{ 1.0, 2.0, 3.0 },
        .{ 11.0, 12.0, 13.0 },
        .{ 21.0, 22.0, 23.0 },
    };
    var dst3f = [3]Vec3f{ .{ 0, 0, 0 }, .{ 0, 0, 0 }, .{ 0, 0, 0 } };
    const p3f: [*]const Vec3f = &src3f;
    if (@intFromPtr(&p3f[1]) - @intFromPtr(&p3f[0]) != @sizeOf(Vec3f)) return 55;
    copyVec3fMany(&dst3f, &src3f, 3);
    if (dst3f[0][0] != 1.0 or dst3f[0][1] != 2.0 or dst3f[0][2] != 3.0) return 56;
    if (dst3f[1][0] != 11.0 or dst3f[1][1] != 12.0 or dst3f[1][2] != 13.0) return 57;
    if (dst3f[2][0] != 21.0 or dst3f[2][1] != 22.0 or dst3f[2][2] != 23.0) return 58;

    // 7. Many-item pointer to array [*][4]i32 (same ptr_elem_ptr bug class)
    var src_arr = [3][4]i32{
        .{ 1, 2, 3, 4 },
        .{ 11, 12, 13, 14 },
        .{ 21, 22, 23, 24 },
    };
    var dst_arr = [3][4]i32{
        .{ 0, 0, 0, 0 },
        .{ 0, 0, 0, 0 },
        .{ 0, 0, 0, 0 },
    };
    copyArr4iMany(&dst_arr, &src_arr, 3);
    if (dst_arr[0][0] != 1 or dst_arr[0][3] != 4) return 59;
    if (dst_arr[1][0] != 11 or dst_arr[1][3] != 14) return 60;
    if (dst_arr[2][0] != 21 or dst_arr[2][3] != 24) return 61;

    return 0;
}

export fn main() i32 {
    const rc1 = testIntCasts(.{ -300, 0, 42, -1 }, .{ 65535, 256, 7, 0 }, .{ 10, 20, 30, 40 });
    if (rc1 != 0) return rc1;

    const rc2 = testSatMulAndShl(
        .{ 1000, -1000, 3, -5 },
        .{ 100, 100, 4, 3 },
        .{ 1000, 0, 12, 40000 },
        .{ 100, 99, 5, 2 },
        .{ 6, 6, 2, 1 },
    );
    if (rc2 != 0) return rc2;

    const rc3 = testDivFloorAndMod(
        .{ -7, 7, -8, 8 },
        .{ 3, 3, 4, 3 },
        .{ 10, 2, 15, 11 },
        .{ 3, 5, 3, 4 },
        .{ -7.0, 7.0, -8.0, 8.0 },
        .{ 3.0, 3.0, 4.0, 3.0 },
        .{ -7, 7, -1 },
        .{ 3, 3, 4 },
    );
    if (rc3 != 0) return rc3;

    const rc4 = testBitCounts(.{ 0, 1, 0x80000000, 0x00FF00F0 }, .{ 0, 0x0F00, 0xFFFF });
    if (rc4 != 0) return rc4;

    const rc5 = testVectorPointerStrides();
    if (rc5 != 0) return rc5;

    return 0;
}
