package main

foreign import libc "system:c"

@(default_calling_convention="c")
foreign libc {
	exit     :: proc(code: i32) -> ! ---
	snprintf :: proc(buf: [^]u8, n: uint, fmt: cstring, #c_vararg args: ..any) -> i32 ---
	qsort    :: proc(base: rawptr, nmemb: uint, size: uint, cmp: proc "c" (rawptr, rawptr) -> i32) ---
	strcmp   :: proc(a, b: cstring) -> i32 ---
}

check :: proc(cond: bool, code: i32) {
	if !cond {
		exit(code)
	}
}

CPoint :: struct {
	x: f64,
	y: f64,
}

c_add_pts :: proc "c" (a, b: CPoint) -> CPoint {
	return CPoint{a.x + b.x, a.y + b.y}
}

cmp_i32 :: proc "c" (a, b: rawptr) -> i32 {
	pa := (^i32)(a)^
	pb := (^i32)(b)^
	if pa < pb {
		return -1
	}
	if pa > pb {
		return 1
	}
	return 0
}

main :: proc() {
	// C ABI HFA struct passing & returning
	p := c_add_pts(CPoint{1.5, 2.5}, CPoint{3.5, 4.5})
	check(p.x == 5.0 && p.y == 7.0, 1)

	// C variadic call (snprintf with i32 & cstring)
	buf: [64]u8
	n := snprintf(raw_data(buf[:]), len(buf), "val=%d:%s", i32(42), cstring("ok"))
	check(n == 9, 2)
	check(strcmp(cstring(raw_data(buf[:])), "val=42:ok") == 0, 3)

	// C callback (qsort)
	nums := [5]i32{50, 10, 40, 20, 30}
	qsort(&nums[0], len(nums), size_of(i32), cmp_i32)
	check(nums[0] == 10 && nums[1] == 20 && nums[2] == 30 && nums[3] == 40 && nums[4] == 50, 4)
}
