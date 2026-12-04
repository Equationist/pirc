package main

foreign {
	exit :: proc "c" (code: i32) -> ! ---
}

check :: proc(cond: bool, code: i32) {
	if !cond {
		exit(code)
	}
}

Color :: enum u8 {
	Red,
	Green,
	Blue,
}

sum_slice :: proc(xs: []i32) -> i32 {
	total: i32 = 0
	for v in xs {
		total += v
	}
	return total
}

main :: proc() {
	// Fixed arrays, range-indexed literals, slicing, by-ref iteration
	arr := [5]i32{1, 2, 3, 4, 5}
	check(len(arr) == 5, 1)
	check(sum_slice(arr[:]) == 15, 2)
	check(sum_slice(arr[1:4]) == 9, 3)

	for &v, i in arr {
		v *= i32(i + 1)
	}
	check(arr[0] == 1 && arr[1] == 4 && arr[2] == 9 && arr[3] == 16 && arr[4] == 25, 4)

	// Sparse / range compound literal
	sparse := [6]i32{0..=2 = 7, 5 = 99}
	check(sparse[0] == 7 && sparse[2] == 7 && sparse[3] == 0 && sparse[5] == 99, 5)

	// Enumerated array
	weights := [Color]i32{.Red = 10, .Green = 20, .Blue = 30}
	check(weights[.Red] + weights[.Green] + weights[.Blue] == 60, 6)

	// Array arithmetic, scalar broadcast, and swizzling
	a := [3]i32{1, 2, 3}
	b := [3]i32{10, 20, 30}
	c := a * 2 + b
	check(c.x == 12 && c.y == 24 && c.z == 36, 7)
	sw := c.zyx
	check(sw.x == 36 && sw.y == 24 && sw.z == 12, 8)
	sw2 := swizzle(a, 2, 0, 1)
	check(sw2[0] == 3 && sw2[1] == 1 && sw2[2] == 2, 9)

	// Dynamic array (make / append / len / cap / delete) via base:runtime
	dyn := make([dynamic]i32, 0, 4)
	defer delete(dyn)
	for i in i32(1)..=10 {
		append(&dyn, i * i)
	}
	check(len(dyn) == 10, 10)
	check(cap(dyn) >= 10, 11)
	check(dyn[0] == 1 && dyn[9] == 100, 12)
	check(sum_slice(dyn[:]) == 385, 13)

	// Fixed-capacity dynamic array [dynamic; N]T
	fixed: [dynamic; 4]i32
	append(&fixed, 10)
	append(&fixed, 20)
	append(&fixed, 30)
	check(len(fixed) == 3 && cap(fixed) == 4 && fixed[2] == 30, 14)
}
