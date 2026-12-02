// Test 13: C FFI (`@symbol`), qsort with Hare callback, snprintf varargs, and struct C ABI.

@symbol("snprintf") fn c_snprintf(buf: *u8, sz: size, fmt: *const u8, ...) int;
@symbol("strlen") fn c_strlen(s: *const u8) size;
@symbol("qsort") fn c_qsort(
	base: *opaque,
	nmemb: size,
	sz: size,
	cmp: *fn(a: *const opaque, b: *const opaque) int,
) void;

fn cmp_i32(a: *const opaque, b: *const opaque) int = {
	let x = *(a: *const i32);
	let y = *(b: *const i32);
	if (x < y) return -1;
	if (x > y) return 1;
	return 0;
};

export fn main() void = {
	// C qsort calling back into Hare function pointer
	let nums: [6]i32 = [42, -5, 19, 0, 100, 3];
	c_qsort(&nums: *opaque, len(nums), size(i32), &cmp_i32);
	assert(nums[0] == -5);
	assert(nums[1] == 0);
	assert(nums[2] == 3);
	assert(nums[3] == 19);
	assert(nums[4] == 42);
	assert(nums[5] == 100);

	// C snprintf varargs + strlen
	let buf: [64]u8 = [0...];
	let fmt = "v=%d,%lld\0";
	let fmt_ptr = *(&fmt: **const u8);
	let n = c_snprintf(&buf[0], len(buf), fmt_ptr, 123i32, 456789i64);
	assert(n == 12);
	assert(c_strlen(&buf[0]) == 12);
	assert(buf[0] == 'v' && buf[1] == '=' && buf[2] == '1' && buf[5] == ',');
};
