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

    return 0;
}
