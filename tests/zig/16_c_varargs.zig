// Test 16: C variadic functions (@cVaStart, @cVaArg, @cVaCopy, @cVaEnd) and variadic calls.

noinline fn sumVariadic(count: c_int, ...) callconv(.c) c_int {
    var ap = @cVaStart();
    defer @cVaEnd(&ap);

    var ap2 = @cVaCopy(&ap);
    defer @cVaEnd(&ap2);

    var sum: c_int = 0;
    var i: c_int = 0;
    while (i < count) : (i += 1) {
        sum += @cVaArg(&ap, c_int);
    }
    // Also read first element via copied va_list to verify @cVaCopy.
    const first_again = @cVaArg(&ap2, c_int);
    return sum + first_again;
}

export fn main() i32 {
    // 10 + 20 + 30 + 40 = 100, plus first_again (10) = 110
    const r = sumVariadic(4, @as(c_int, 10), @as(c_int, 20), @as(c_int, 30), @as(c_int, 40));
    if (r != 110) return 1;
    return 0;
}
