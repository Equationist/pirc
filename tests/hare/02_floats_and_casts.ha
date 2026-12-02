// Test 02: Floating-point arithmetic, comparisons, casts, runes, and enums.

type color = enum u16 {
	RED = 10,
	GREEN = 20,
	BLUE = 30,
};

type signed_enum = enum i8 {
	NEG = -5,
	ZERO = 0,
	POS = 7,
};

export fn main() void = {
	let a: f64 = 3.5;
	let b: f64 = 2.0;
	assert(a + b == 5.5);
	assert(a - b == 1.5);
	assert(a * b == 7.0);
	assert(a / b == 1.75);
	assert(-a == -3.5);
	assert(a > b && b < a && a >= 3.5 && b <= 2.0 && a != b);

	let fa: f32 = 1.25f32;
	let fb: f32 = 0.5f32;
	assert(fa + fb == 1.75f32);
	assert(fa * fb == 0.625f32);
	assert((fa: f64) == 1.25);
	assert((a: f32) == 3.5f32);

	// Int <-> Float casts
	let neg: i32 = -42;
	assert((neg: f64) == -42.0);
	assert((neg: f32) == -42.0f32);
	let ubig: u64 = 1000000;
	assert((ubig: f64) == 1000000.0);
	let pi: f64 = 3.9;
	assert((pi: i32) == 3);
	let npi: f64 = -3.9;
	assert((npi: i32) == -3);
	let uval: f32 = 250.7f32;
	assert((uval: u8) == 250);

	// NaN semantics (IEEE 754)
	let zero: f64 = 0.0;
	let nan: f64 = zero / zero;
	assert(nan != nan);
	assert(!(nan == nan));
	assert(!(nan < 0.0));
	assert(!(nan > 0.0));

	// Runes and enums
	let r: rune = 'A';
	assert((r: u32) == 65);
	let r2: rune = 'λ';
	assert((r2: u32) == 0x03BB);

	let c: color = color::GREEN;
	assert((c: u16) == 20);
	assert(c == color::GREEN && c != color::BLUE);
	let se: signed_enum = signed_enum::NEG;
	assert((se: i8) == -5);
	assert((se: i32) == -5);
};
