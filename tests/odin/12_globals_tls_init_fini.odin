package main

foreign {
	exit :: proc "c" (code: i32) -> ! ---
}

check :: proc(cond: bool, code: i32) {
	if !cond {
		exit(code)
	}
}

g_static: i32 = 100
g_dyn: i32 = compute_init(20)
g_init_ran: i32 = 0
@(thread_local)
tls_counter: i32

compute_init :: proc "contextless" (x: i32) -> i32 {
	return x * 3 + 5
}

@(init)
setup_one :: proc "contextless" () {
	g_init_ran += 10
}

@(init)
setup_two :: proc "contextless" () {
	g_init_ran += 32
}

@(fini)
teardown_one :: proc "contextless" () {
	g_static = 0
}

inc_static_local :: proc() -> i32 {
	@(static) count: i32 = 5
	count += 1
	return count
}

main :: proc() {
	check(g_static == 100, 1)
	check(g_dyn == 65, 2)
	check(g_init_ran == 42, 3)

	check(inc_static_local() == 6, 4)
	check(inc_static_local() == 7, 5)
	check(inc_static_local() == 8, 6)

	tls_counter += 17
	check(tls_counter == 17, 7)
}
