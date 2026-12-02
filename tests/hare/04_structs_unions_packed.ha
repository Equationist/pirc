// Test 04: Structs, embedded structs, @packed structs, unions, auto-deref, and zero-sized fields.

type base = struct {
	a: u8,
	b: u32,
};

type derived = struct {
	base,
	c: i64,
	z: void,
};

type packed_hdr = struct @packed {
	tag: u8,
	val: u32,
	tail: u16,
};

type num_union = union {
	i: u32,
	bytes: [4]u8,
};

export fn main() void = {
	assert(size(base) == 8);
	assert(align(base) == 4);
	assert(size(derived) == 16);
	assert(align(derived) == 8);

	let d = derived { a = 7, b = 100, c = -500, z = void };
	assert(offset(d.a) == 0);
	assert(offset(d.b) == 4);
	assert(offset(d.c) == 8);
	assert(d.a == 7 && d.b == 100 && d.c == -500);

	// Autofill zero-initialization
	let d0 = derived { b = 42, ... };
	assert(d0.a == 0 && d0.b == 42 && d0.c == 0);

	// Auto-dereference through multiple pointer levels
	let p1 = &d;
	let p2 = &p1;
	p2.c = 999;
	assert(d.c == 999);

	// @packed struct: unaligned fields at exact offsets
	assert(size(packed_hdr) == 7);
	assert(align(packed_hdr) == 1);
	let ph = packed_hdr { tag = 0xAA, val = 0x11223344, tail = 0x5566 };
	assert(offset(ph.tag) == 0);
	assert(offset(ph.val) == 1);
	assert(offset(ph.tail) == 5);
	assert(ph.tag == 0xAA);
	assert(ph.val == 0x11223344);
	assert(ph.tail == 0x5566);
	ph.val = 0xDEADBEEF;
	assert(ph.val == 0xDEADBEEF);

	// Union overlapping storage
	assert(size(num_union) == 4);
	let u = num_union { i = 0x04030201 };
	assert(u.bytes[0] == 0x01);
	assert(u.bytes[1] == 0x02);
	assert(u.bytes[2] == 0x03);
	assert(u.bytes[3] == 0x04);
};
