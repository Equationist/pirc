// Test 10: Function pointers, dispatch tables (relocations), indirect calls (internal & C cc).

const BinOp = *const fn (i32, i32) i32;
const Pair = struct { a: i32, b: i32 };
const PairOp = *const fn (Pair) Pair;
const CCallback = *const fn (i32, i32) callconv(.c) i32;

fn opAdd(a: i32, b: i32) i32 {
    return a + b;
}
fn opSub(a: i32, b: i32) i32 {
    return a - b;
}
fn opMul(a: i32, b: i32) i32 {
    return a * b;
}

const dispatch_table = [_]BinOp{ &opAdd, &opSub, &opMul };

noinline fn applyTable(idx: usize, a: i32, b: i32) i32 {
    return dispatch_table[idx](a, b);
}

fn swapPair(p: Pair) Pair {
    return .{ .a = p.b, .b = p.a };
}

noinline fn applyPair(f: PairOp, p: Pair) Pair {
    return f(p);
}

fn cAdd(a: i32, b: i32) callconv(.c) i32 {
    return a + b * 10;
}

noinline fn applyC(f: CCallback, a: i32, b: i32) i32 {
    return f(a, b);
}

export fn main() i32 {
    if (applyTable(0, 10, 4) != 14) return 1;
    if (applyTable(1, 10, 4) != 6) return 2;
    if (applyTable(2, 10, 4) != 40) return 3;

    const swapped = applyPair(&swapPair, .{ .a = 7, .b = 99 });
    if (swapped.a != 99 or swapped.b != 7) return 4;

    if (applyC(&cAdd, 3, 4) != 43) return 5;
    return 0;
}
