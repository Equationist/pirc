module main

fn main() {
	a := i8(-42)
	b := u8(200)
	c := i16(-1234)
	d := u16(50000)
	e := i32(-100000)
	f := u32(3000000000)
	g := i64(-9000000000000)
	h := u64(18000000000000000000)

	println('w8: ${int(a)} ${int(b)} ${int(b) + int(a)}')
	println('w16: ${int(c)} ${int(d)} ${int(d) + int(c)}')
	println('w32: ${e} ${f}')
	println('w64: ${g} ${h}')

	// Arithmetic & negative division/modulo
	x := -17
	y := 5
	println('divmod: ${x / y} ${x % y} ${(-x) / y} ${(-x) % y}')

	// Bitwise & shifts
	mut v := u32(0x12345678)
	println('bit: ${(v & 0xff00) >> 8} ${(v | 0x0f) & 0xff} ${v ^ 0x12345600}')
	s_neg := i32(-64)
	println('shifts: ${s_neg >> 2} ${s_neg >>> 28} ${i32(1) << 10}')

	// Comparisons (signed vs unsigned)
	neg1 := i32(-1)
	u_one := u32(1)
	u_neg1 := u32(neg1)
	println('cmp: ${neg1 < 1} ${u_neg1 > u_one} ${neg1 == -1} ${neg1 != 0}')

	// Casts & truncation
	big := i64(0x123456789abcdef0)
	println('trunc: ${i32(big)} ${u16(big)} ${u8(big)}')
	v = u32(big)
	println('u32: ${v}')
}
