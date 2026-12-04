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

main :: proc() {
	// Signed & unsigned arithmetic
	a: i32 = 42
	b: i32 = -7
	check(a + b == 35, 1)
	check(a - b == 49, 2)
	check(a * b == -294, 3)
	check(a / b == -6, 4)

	// Truncated remainder (%) vs floored modulo (%%)
	check((-7) % 3 == -1, 5)
	check((-7) %% 3 == 2, 6)
	check(7 %% (-3) == -2, 7)
	check((-7) %% (-3) == -1, 8)

	// Bitwise & Odin overshift semantics
	x: u32 = 0x1234_5678
	y: u32 = 0x00ff_00ff
	check((x & y) == 0x0034_0078, 9)
	check((x | y) == 0x12ff_56ff, 10)
	check((x ~ y) == 0x12cb_5687, 11)
	check((x &~ y) == 0x1200_5600, 12)
	check((~u8(0x0f)) == 0xf0, 13)

	sh: u32 = 32
	check((u32(1) << sh) == 0, 14)
	check((u32(0xffffffff) >> sh) == 0, 15)
	neg: i32 = -5
	check((neg >> sh) == -1, 16)
	pos: i32 = 5
	check((pos >> sh) == 0, 17)

	// 128-bit integers
	big_a: u128 = u128(1) << 70
	big_b: u128 = u128(1) << 70
	check((big_a + big_b) == (u128(1) << 71), 18)

	// Bit-manipulation & checked/saturating intrinsics
	check(intrinsics.count_ones(u32(0b1011_0101)) == 5, 19)
	check(intrinsics.count_trailing_zeros(u32(0x80)) == 7, 20)
	check(intrinsics.count_leading_zeros(u32(1)) == 31, 21)
	check(intrinsics.byte_swap(u32(0x12345678)) == 0x78563412, 22)

	sum, ovf := intrinsics.overflow_add(u8(250), u8(10))
	check(ovf && sum == 4, 23)
	check(intrinsics.saturating_add(u8(250), u8(10)) == 255, 24)
	check(intrinsics.saturating_sub(u8(5), u8(20)) == 0, 25)
}
