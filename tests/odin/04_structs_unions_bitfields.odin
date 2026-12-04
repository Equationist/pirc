package main

foreign {
	exit :: proc "c" (code: i32) -> ! ---
}

check :: proc(cond: bool, code: i32) {
	if !cond {
		exit(code)
	}
}

Vec2 :: struct {
	x: i32,
	y: i32,
}

Entity :: struct {
	using pos: Vec2,
	id: i64,
	tag: u8,
}

PackedHdr :: struct #packed {
	kind: u8,
	val:  u32,
	flag: u16,
}

RawBits :: struct #raw_union {
	u: u32,
	f: f32,
}

Flags :: bit_field u32 {
	a: u8   | 4,
	b: i8   | 5,
	c: u16  | 11,
	d: bool | 1,
}

make_entity :: proc(x, y: i32, id: i64) -> Entity {
	return Entity{pos = Vec2{x = x, y = y}, id = id, tag = 7}
}

main :: proc() {
	// Struct literal, named fields, auto-deref, using embedded fields, equality
	e := make_entity(10, 20, 999)
	check(e.x == 10 && e.y == 20 && e.id == 999 && e.tag == 7, 1)
	p := &e
	p.x += 5
	p.y *= 2
	check(e.pos.x == 15 && e.pos.y == 40, 2)

	v1 := Vec2{3, 4}
	v2 := Vec2{x = 3, y = 4}
	v3 := Vec2{3, 5}
	check(v1 == v2, 3)
	check(v1 != v3, 4)

	// #packed struct size & field read/write
	check(size_of(PackedHdr) == 7, 5)
	ph := PackedHdr{kind = 1, val = 0x11223344, flag = 0x5566}
	check(ph.kind == 1 && ph.val == 0x11223344 && ph.flag == 0x5566, 6)

	// #raw_union type punning
	rb := RawBits{f = 3.5}
	check(rb.u == 0x4060_0000, 7)
	rb.u = 0x4000_0000
	check(rb.f == 2.0, 8)

	// bit_field read / write / compound assign / signed extension
	bf := Flags{a = 11, b = -7, c = 1234, d = true}
	check(bf.a == 11, 9)
	check(bf.b == -7, 10)
	check(bf.c == 1234, 11)
	check(bf.d == true, 12)
	bf.a += 2
	bf.b = 10
	bf.d = false
	check(bf.a == 13 && bf.b == 10 && bf.c == 1234 && !bf.d, 13)
}
