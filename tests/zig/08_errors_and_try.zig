// Test 08: Error sets, error unions, try, catch, @errorName, error propagation.

const MathErr = error{
    DivByZero,
    NegativeInput,
};

const Pair = struct { a: i32, b: i32 };

noinline fn safeDiv(a: i32, b: i32) MathErr!i32 {
    if (b == 0) return error.DivByZero;
    if (a < 0) return error.NegativeInput;
    return @divTrunc(a, b);
}

noinline fn computePair(a: i32, b: i32) MathErr!Pair {
    const q = try safeDiv(a, b);
    return .{ .a = q, .b = q * 2 };
}

noinline fn checkVoidErr(fail: bool) MathErr!void {
    if (fail) return error.DivByZero;
}

export fn main() i32 {
    const p = computePair(20, 4) catch return 1;
    if (p.a != 5 or p.b != 10) return 2;

    if (computePair(10, 0)) |_| {
        return 3;
    } else |err| {
        if (err != error.DivByZero) return 4;
        const name = @errorName(err);
        if (name.len != 9 or name[0] != 'D' or name[8] != 'o') return 5;
    }

    if (computePair(-5, 2)) |_| {
        return 6;
    } else |err| {
        if (err != error.NegativeInput) return 7;
    }

    checkVoidErr(false) catch return 8;
    const got_err = if (checkVoidErr(true)) false else |e| (e == error.DivByZero);
    if (!got_err) return 9;
    return 0;
}
