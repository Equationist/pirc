module main

fn find_positive(a []int) ?int {
	for v in a {
		if v > 0 {
			return v
		}
	}
	return none
}

fn double_first_pos(a []int) ?int {
	x := find_positive(a)?
	return x * 2
}

fn safe_div(a int, b int) !int {
	if b == 0 {
		return error('division by zero')
	}
	return a / b
}

fn compute_ratio(a int, b int, c int) !int {
	q := safe_div(a, b)!
	return safe_div(q, c)!
}

fn main() {
	a1 := [-3, -1, 7, 9]
	a2 := [-3, -1, 0]

	if v := find_positive(a1) {
		println('opt1: found=${v}')
	}
	v2 := find_positive(a2) or { -999 }
	println('opt2: fallback=${v2}')

	d1 := double_first_pos(a1) or { -1 }
	d2 := double_first_pos(a2) or { -1 }
	println('opt_prop: ${d1} ${d2}')

	r1 := compute_ratio(100, 5, 4) or { -1 }
	println('res1: ${r1}')

	r2 := compute_ratio(100, 0, 4) or {
		println('res2_err: ${err.msg()}')
		-42
	}
	println('res2: ${r2}')
}
