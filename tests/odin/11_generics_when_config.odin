package main

foreign {
	exit :: proc "c" (code: i32) -> ! ---
}

check :: proc(cond: bool, code: i32) {
	if !cond {
		exit(code)
	}
}

MAGIC_NUM :: #config(MAGIC_NUM, 7)

Box :: struct($T: typeid) {
	val: T,
	tag: i32,
}

poly_max :: proc(a, b: $T) -> T {
	return a if a > b else b
}

unbox :: proc(b: Box($T)) -> T {
	return b.val
}

Triple :: struct {
	a: i32,
	b: i32,
	c: i32,
}

main :: proc() {
	// Polymorphic procs & structs
	check(poly_max(i32(10), i32(25)) == 25, 1)
	check(poly_max(f64(3.5), f64(1.25)) == 3.5, 2)

	bi := Box(i32){val = 123, tag = 1}
	bf := Box(f64){val = 4.5, tag = 2}
	check(unbox(bi) == 123 && bi.tag == 1, 3)
	check(unbox(bf) == 4.5 && bf.tag == 2, 4)

	// Compile-time `when` & `#config`
	when size_of(uintptr) == 8 {
		w := 64
	} else {
		w := 32
	}
	check(w == 64, 5)
	check(MAGIC_NUM == 42, 6)

	// expand_values
	tr := Triple{10, 20, 30}
	x, y, z := expand_values(tr)
	check(x == 10 && y == 20 && z == 30, 7)
}
