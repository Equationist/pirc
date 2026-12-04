package main

import "base:intrinsics"

foreign {
	exit :: proc "c" (code: i32) -> ! ---
}

check :: proc(cond: bool, code: i32) {
	if !cond {
		exit(code)
	}
}

approx :: proc(a, b, eps: f64) -> bool {
	d := a - b
	if d < 0 {
		d = -d
	}
	return d < eps
}

main :: proc() {
	x: f64 = 3.5
	y: f64 = 2.0
	check(approx(x + y, 5.5, 1e-12), 1)
	check(approx(x - y, 1.5, 1e-12), 2)
	check(approx(x * y, 7.0, 1e-12), 3)
	check(approx(x / y, 1.75, 1e-12), 4)
	check(approx(-x, -3.5, 1e-12), 5)

	// f32 / f64 / int casts & transmute
	f: f32 = f32(x)
	check(f == 3.5, 6)
	bits := transmute(u32)f
	check(bits == 0x4060_0000, 7)
	f2 := transmute(f32)bits
	check(f2 == 3.5, 8)
	check(int(x) == 3, 9)
	check(f64(i32(-42)) == -42.0, 10)

	// Builtin min/max/abs/clamp & hardware sqrt/fma
	check(abs(-19) == 19, 11)
	check(approx(abs(-2.25), 2.25, 1e-12), 12)
	check(min(10, 3, 7) == 3, 13)
	check(max(10, 3, 7) == 10, 14)
	check(clamp(15, 0, 10) == 10, 15)
	check(clamp(-5, 0, 10) == 0, 16)
	check(approx(intrinsics.sqrt(f64(81.0)), 9.0, 1e-12), 17)
	check(approx(intrinsics.fused_mul_add(f64(3.0), f64(4.0), f64(5.0)), 17.0, 1e-12), 18)

	// Endian-specific integer
	be: u32be = 0x12345678
	check(u32(be) == 0x12345678, 19)
	raw_bytes := transmute([4]u8)be
	check(raw_bytes[0] == 0x12 && raw_bytes[3] == 0x78, 20)
}
