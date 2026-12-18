// Copyright (c) 2026 Ummon Karpe - SPDX-License-Identifier: MIT
// Cross-platform portability probe for Zig (zig-pir).
// Returns 42 on full pass, or 1..8 identifying the failing sub-check.

const Rec = struct {
    tag: i8,
    val: i32,
    half: i16,
    flag: u8,
    tail: i32,
};

const Item = struct {
    k: i32,
    c: i8,
};

const Pair = struct {
    a: i32,
    b: i32,
    tag: i8,
};

var g_tab: [4]i32 = .{ 11, -22, 33, -44 };
var g_acc: i32 = 100;

noinline fn mutateRec(p: *Rec) void {
    if (p.tag != -17 or p.val != 1193046 or p.half != -321 or
        p.flag != 99 or p.tail != -77777)
    {
        p.val = -1;
        return;
    }
    p.tag = 23;
    p.val += 1000;
    p.half = 456;
    p.flag = 7;
    p.tail -= 223;
}

noinline fn sumItems(arr: *const [4]Item) i32 {
    var total: i32 = 0;
    var i: usize = 0;
    while (i < 4) : (i += 1) {
        total += arr[i].k + @as(i32, arr[i].c);
    }
    return total;
}

noinline fn sum10(
    a0: i8,
    a1: i32,
    a2: i16,
    a3: i32,
    a4: i8,
    a5: i32,
    a6: i16,
    a7: i32,
    a8: i8,
    a9: i32,
) i32 {
    return @as(i32, a0) * 1 + a1 * 2 + @as(i32, a2) * 3 + a3 * 4 + @as(i32, a4) * 5 +
        a5 * 6 + @as(i32, a6) * 7 + a7 * 8 + @as(i32, a8) * 9 + a9 * 10;
}

noinline fn transformPair(p_in: Pair) Pair {
    var p = p_in;
    const out = Pair{
        .a = p.a + 10,
        .b = p.b - 5,
        .tag = p.tag + 1,
    };
    p.a = 999;
    p.b = -999;
    p.tag = 99;
    return out;
}

noinline fn recMix(n: i32, x: i32) i32 {
    if (n <= 0) return x;
    const a = x + n * 3;
    const b = x - n * 2;
    const c = sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10);
    const sub = recMix(n - 1, x + 1);
    return sub + a * 2 - b + (c + 55);
}

noinline fn bumpGlobal(idx: usize, delta: i32) void {
    g_acc += g_tab[idx] + delta;
    g_tab[idx] += 1;
}

noinline fn dispatch(k: i32) i32 {
    return switch (k) {
        0 => 3,
        1 => 7,
        2 => -5,
        5 => 19,
        10 => 31,
        else => k * 2,
    };
}

noinline fn checkWidening(sb: i8, ub: u8, sh: i16, uh: u16, nv: i32, dv: i32, uv: u32) i32 {
    if (@as(i32, sb) + @as(i32, ub) != 245) return 0;
    if (@as(i32, sh) + @as(i32, uh) != 39700) return 0;
    if (@divTrunc(nv, dv) != -3 or @rem(nv, dv) != -2) return 0;
    if (((uv >> 8) & 0xFF) != 0x56) return 0;
    return 1;
}

export fn port_test() i32 {
    // 1. Mixed-width struct layout, padding & by-ref mutation
    var r = Rec{ .tag = -17, .val = 1193046, .half = -321, .flag = 99, .tail = -77777 };
    mutateRec(&r);
    if (r.tag != 23 or r.val != 1194046 or r.half != 456 or r.flag != 7 or r.tail != -78000)
        return 1;

    // 2. Array of structs (tail padding & stride)
    var items: [4]Item = undefined;
    var i: usize = 0;
    while (i < 4) : (i += 1) {
        const iv: i32 = @intCast(i + 1);
        items[i] = Item{ .k = iv * 1000, .c = @intCast(iv * 10) };
    }
    if (sumItems(&items) != 10100)
        return 2;

    // 3. 10-arg calling convention with mixed widths
    if (sum10(1, -2, 3, -4, 5, -6, 7, -8, 9, -10) != -55)
        return 3;

    // 4. Struct by-value passing, isolation, & struct return
    const p = Pair{ .a = 100, .b = -30, .tag = 5 };
    const q = transformPair(p);
    if (q.a != 110 or q.b != -35 or q.tag != 6 or p.a != 100 or p.b != -30 or p.tag != 5)
        return 4;

    // 5. Recursion & callee-saved register preservation
    if (recMix(5, 10) != 195)
        return 5;

    // 6. Sub-word signed/unsigned widening, negative div/mod, shifts
    if (checkWidening(-5, 250, -300, 40000, -17, 5, 0x12345678) == 0)
        return 6;

    // 7. Globals / static initialization & cross-call mutation
    bumpGlobal(0, 5);
    bumpGlobal(1, 10);
    bumpGlobal(3, 44);
    if (g_acc != 104 or g_tab[0] + g_tab[1] + g_tab[2] + g_tab[3] != -19)
        return 7;

    // 8. Switch/case dispatch
    var sw: i32 = 0;
    var k: i32 = 0;
    while (k <= 10) : (k += 1) {
        sw += dispatch(k);
    }
    if (sw != 129)
        return 8;

    return 42;
}
