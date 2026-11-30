// Test 13: C ABI interop: extern "c" libc calls, qsort callback, byval/retbuf extern structs.

extern "c" fn strlen(s: [*:0]const u8) usize;
extern "c" fn memcmp(a: *const anyopaque, b: *const anyopaque, n: usize) c_int;
extern "c" fn qsort(
    base: *anyopaque,
    nmemb: usize,
    size: usize,
    compar: *const fn (*const anyopaque, *const anyopaque) callconv(.c) c_int,
) void;

const CRect = extern struct {
    x: i32,
    y: i32,
    w: i32,
    h: i32,
};

export fn scaleRect(r: CRect, k: i32) callconv(.c) CRect {
    return .{ .x = r.x, .y = r.y, .w = r.w * k, .h = r.h * k };
}

fn cmpI32(a: *const anyopaque, b: *const anyopaque) callconv(.c) c_int {
    const pa: *const i32 = @ptrCast(@alignCast(a));
    const pb: *const i32 = @ptrCast(@alignCast(b));
    if (pa.* < pb.*) return -1;
    if (pa.* > pb.*) return 1;
    return 0;
}

export fn main() i32 {
    if (strlen("zig-pir-c-abi") != 13) return 1;

    const r = scaleRect(.{ .x = 1, .y = 2, .w = 3, .h = 4 }, 5);
    if (r.x != 1 or r.y != 2 or r.w != 15 or r.h != 20) return 2;

    var arr = [_]i32{ 42, 7, -3, 19, 0, 100, 7 };
    qsort(&arr, arr.len, @sizeOf(i32), &cmpI32);
    const expected = [_]i32{ -3, 0, 7, 7, 19, 42, 100 };
    if (memcmp(&arr, &expected, @sizeOf(@TypeOf(arr))) != 0) return 3;
    return 0;
}
