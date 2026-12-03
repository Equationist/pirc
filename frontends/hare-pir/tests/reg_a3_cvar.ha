// Regression test for C variadic call emission with typed immediates & promotions.

@symbol("snprintf") fn c_snprintf(buf: *u8, n: size, fmt: *const u8, ...) int;

fn str_cptr(s: str) *const u8 = {
	return *(&s: *const *const u8);
};

export fn main() void = {
	let buf: [128]u8 = [0...];
	let fmt = "%u %d %u %d %lld %.1f %.1f %d %d\x00";
	let n = c_snprintf(&buf[0], 128, str_cptr(fmt),
		5u8, -3i8, 1000u16, -500i16, 123456789012i64, 1.5f32, 2.5f64,
		true, false);
	assert(n > 0);
	let expected = "5 -3 1000 -500 123456789012 1.5 2.5 1 0";
	assert(n: size == len(expected));
	let ep = str_cptr(expected): *[*]const u8;
	for (let i: size = 0; i < len(expected); i += 1) {
		assert(buf[i] == ep[i]);
	};
	let pbuf: [64]u8 = [0...];
	let pfmt = "%p\x00";
	let pn = c_snprintf(&pbuf[0], 64, str_cptr(pfmt), null: nullable *u8);
	assert(pn > 0);
};
