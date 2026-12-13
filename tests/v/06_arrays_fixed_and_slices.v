module main

fn sum_fixed(a [4]int) int {
	mut s := 0
	for v in a {
		s += v
	}
	return s
}

fn main() {
	// Dynamic arrays
	mut a := [5, 2, 9, 1, 7]
	a << 4
	println('dyn: len=${a.len} a=${a}')

	// Slicing & cloning
	sub := a[1..4]
	mut cp := a.clone()
	cp[0] = 99
	println('slice: ${sub} orig0=${a[0]} cp0=${cp[0]}')

	// filter, map, sort
	evens := a.filter(it % 2 == 0)
	doubled := a.map(it * 2)
	mut sorted := a.clone()
	sorted.sort()
	println('filter: ${evens}')
	println('map: ${doubled}')
	println('sort: ${sorted}')

	// membership
	println('in: ${9 in a} ${42 in a} ${42 !in a}')

	// Fixed-size arrays & 2D fixed arrays
	mut f := [4]int{init: index * 3 + 1}
	println('fixed: ${f[0]} ${f[1]} ${f[2]} ${f[3]} sum=${sum_fixed(f)}')

	mut mat := [2][3]int{}
	for r in 0 .. 2 {
		for c in 0 .. 3 {
			mat[r][c] = r * 10 + c
		}
	}
	println('mat: ${mat[0][0]} ${mat[0][2]} ${mat[1][0]} ${mat[1][2]}')
}
