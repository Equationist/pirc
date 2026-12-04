package main

foreign {
	exit :: proc "c" (code: i32) -> ! ---
}

check :: proc(cond: bool, code: i32) {
	if !cond {
		exit(code)
	}
}

divmod :: proc(a, b: i32) -> (q: i32, r: i32) {
	q = a / b
	r = a % b
	return
}

safe_div :: proc(a, b: i32) -> (res: i32, ok: bool) {
	if b == 0 {
		return 0, false
	}
	return a / b, true
}

chained_div :: proc(a, b, c: i32) -> (res: i32, ok: bool) {
	x := safe_div(a, b) or_return
	y := safe_div(x, c) or_return
	return y, true
}

g_log: [8]i32
g_log_n: int

push_log :: proc(v: i32) {
	g_log[g_log_n] = v
	g_log_n += 1
}

defer_order :: proc() -> i32 {
	x: i32 = 10
	defer {
		push_log(1)
		x = 999 // must NOT affect already-evaluated `return x`!
	}
	{
		defer push_log(2)
		defer push_log(3)
		push_log(4)
	}
	push_log(5)
	return x
}

main :: proc() {
	// Multi-return & named return
	q, r := divmod(47, 5)
	check(q == 9 && r == 2, 1)

	// Parallel swap
	a: i32 = 11
	b: i32 = 22
	a, b = b, a
	check(a == 22 && b == 11, 2)

	// or_else
	v1 := safe_div(20, 4) or_else -1
	v2 := safe_div(20, 0) or_else -1
	check(v1 == 5 && v2 == -1, 3)

	// or_return
	c1, ok1 := chained_div(100, 5, 4)
	check(ok1 && c1 == 5, 4)
	_, ok2 := chained_div(100, 0, 4)
	check(!ok2, 5)

	// or_break inside loop
	acc: i32 = 0
	for d in i32(1)..=5 {
		den := d - 3 // hits 0 at d==3
		step := safe_div(12, den) or_break
		acc += step
	}
	// d=1 -> 12/-2 = -6; d=2 -> 12/-1 = -12; d=3 -> breaks!
	check(acc == -18, 6)

	// Lexical LIFO defer & return-value capture before defer
	g_log_n = 0
	ret_x := defer_order()
	check(ret_x == 10, 7)
	check(g_log_n == 5, 8)
	check(g_log[0] == 4 && g_log[1] == 3 && g_log[2] == 2 && g_log[3] == 5 && g_log[4] == 1, 9)
}
