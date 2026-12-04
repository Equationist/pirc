package main

foreign {
	exit :: proc "c" (code: i32) -> ! ---
}

check :: proc(cond: bool, code: i32) {
	if !cond {
		exit(code)
	}
}

add_i32 :: proc(a, b: i32) -> i32 {
	return a + b
}

apply_bin :: proc(f: proc(i32, i32) -> i32, x, y: i32) -> i32 {
	return f(x, y)
}

with_defaults :: proc(a: i32, b: i32 = 10, c: i32 = 100) -> i32 {
	return a + b * 2 + c * 3
}

sum_variadic :: proc(vals: ..i32) -> i32 {
	acc: i32 = 0
	for v in vals {
		acc += v
	}
	return acc
}

BigPair :: struct {
	a, b, c, d: i64,
}

sum_by_ptr :: proc(#by_ptr p: BigPair) -> i64 {
	return p.a + p.b + p.c + p.d
}

read_ctx_index :: proc() -> int {
	return context.user_index
}

main :: proc() {
	// Proc pointer & anonymous proc literal
	check(apply_bin(add_i32, 7, 8) == 15, 1)
	mul_fn := proc(x, y: i32) -> i32 {
		return x * y
	}
	check(apply_bin(mul_fn, 6, 7) == 42, 2)

	// Default & named arguments
	check(with_defaults(1) == 321, 3)
	check(with_defaults(1, 5) == 311, 4)
	check(with_defaults(c = 2, a = 3) == 29, 5)

	// Odin variadic arguments & slice forwarding (`..slice`)
	check(sum_variadic() == 0, 6)
	check(sum_variadic(1, 2, 3, 4, 5) == 15, 7)
	arr := [3]i32{10, 20, 30}
	check(sum_variadic(..arr[:]) == 60, 8)

	// #by_ptr parameter
	bp := BigPair{1, 2, 3, 4}
	check(sum_by_ptr(bp) == 10, 9)

	// Implicit context propagation & local copy isolation
	context.user_index = 77
	check(read_ctx_index() == 77, 10)
	override_ctx := proc() -> int {
		context.user_index = 99
		return read_ctx_index()
	}
	check(override_ctx() == 99, 11)
	check(context.user_index == 77, 12)
}
