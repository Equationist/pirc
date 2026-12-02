// Test 01: Integer arithmetic, bitwise ops, shifts, compound assignment, and short-circuit logic.

let side_effects: int = 0;

fn bump(ret: bool) bool = {
	side_effects += 1;
	return ret;
};

export fn main() void = {
	// Signed & unsigned arithmetic across all widths
	let a8: i8 = -10;
	let b8: i8 = 3;
	assert(a8 + b8 == -7);
	assert(a8 - b8 == -13);
	assert(a8 * b8 == -30);
	assert(a8 / b8 == -3);
	assert(a8 % b8 == -1);

	let u8a: u8 = 200;
	let u8b: u8 = 100;
	assert(u8a + u8b == 44); // wrapping u8
	assert(u8a / u8b == 2);

	let a16: i16 = -1000;
	let b16: i16 = 30;
	assert(a16 / b16 == -33);
	assert(a16 % b16 == -10);

	let x: i32 = 0x12345678;
	assert((x & 0xFF) == 0x78);
	assert(((x >> 8) & 0xFF) == 0x56);
	assert((x ^ 0xFF) == 0x12345687);
	assert((~0u32) == 0xFFFFFFFFu32);

	let neg: i32 = -16;
	assert((neg >> 2) == -4);

	let big: u64 = 1u64 << 40u8;
	assert(big == 1099511627776u64);
	assert((big >> 32u16) == 256u64);

	// Compound assignments
	let acc: i64 = 10;
	acc += 5;
	acc *= 3;
	acc -= 9;
	acc /= 6;
	acc %= 4;
	assert(acc == 2);

	acc |= 0x10;
	acc ^= 0x03;
	acc &= 0x1F;
	assert(acc == 0x11);

	// Short-circuit &&, ||, ^^, &&=, ||=
	side_effects = 0;
	assert(!(false && bump(true)));
	assert(side_effects == 0);
	assert(true || bump(false));
	assert(side_effects == 0);
	assert(true && bump(true));
	assert(side_effects == 1);
	assert((true ^^ false) && !(true ^^ true) && !(false ^^ false));

	let flag = false;
	flag &&= bump(true);
	assert(!flag && side_effects == 1);
	flag ||= bump(true);
	assert(flag && side_effects == 2);
	flag ||= bump(false);
	assert(flag && side_effects == 2);
};
