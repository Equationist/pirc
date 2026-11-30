// Test 04: Control flow: loops, labeled blocks, switch with ranges, labeled switch VM.

noinline fn classify(x: i32) i32 {
    return switch (x) {
        0 => 10,
        1, 2, 3 => 20,
        10...20 => 30,
        -10...-1 => 40,
        else => 50,
    };
}

noinline fn labeledBlock(n: i32) i32 {
    const res = blk: {
        var sum: i32 = 0;
        var i: i32 = 0;
        while (i < n) : (i += 1) {
            if (i == 7) break :blk sum + 100;
            if (@rem(i, 2) == 0) continue;
            sum += i;
        }
        break :blk sum;
    };
    return res;
}

const Op = enum(u8) { inc, add5, double, halt };

noinline fn runVm(prog: []const Op) i32 {
    var pc: usize = 0;
    var acc: i32 = 1;
    sw: switch (prog[pc]) {
        .inc => {
            acc += 1;
            pc += 1;
            continue :sw prog[pc];
        },
        .add5 => {
            acc += 5;
            pc += 1;
            continue :sw prog[pc];
        },
        .double => {
            acc *= 2;
            pc += 1;
            continue :sw prog[pc];
        },
        .halt => {},
    }
    return acc;
}

export fn main() i32 {
    if (classify(0) != 10) return 1;
    if (classify(2) != 20) return 2;
    if (classify(15) != 30) return 3;
    if (classify(-5) != 40) return 4;
    if (classify(99) != 50) return 5;

    // odd numbers < 7: 1 + 3 + 5 = 9, + 100 = 109
    if (labeledBlock(20) != 109) return 6;
    // odd numbers < 6: 1 + 3 + 5 = 9
    if (labeledBlock(6) != 9) return 7;

    const prog = [_]Op{ .inc, .double, .add5, .double, .inc, .halt };
    // (((1 + 1) * 2) + 5) * 2 + 1 = 19
    if (runVm(&prog) != 19) return 8;
    return 0;
}
