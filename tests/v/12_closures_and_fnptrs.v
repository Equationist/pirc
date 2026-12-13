module main

fn apply(x int, f fn (int) int) int {
	return f(x)
}

fn fold(xs []int, init int, f fn (int, int) int) int {
	mut acc := init
	for x in xs {
		acc = f(acc, x)
	}
	return acc
}

fn square(x int) int {
	return x * x
}

fn make_adder(k int) fn (int) int {
	return fn [k] (x int) int {
		return x + k
	}
}

fn main() {
	// Function pointer
	fp := square
	println('fp: ${apply(6, fp)}')

	// Anonymous function
	println('anon: ${apply(7, fn (x int) int { return x * 3 + 1 })}')

	// Closure capturing value
	add10 := make_adder(10)
	add25 := make_adder(25)
	println('closure: ${add10(5)} ${add25(5)} ${apply(4, add10)}')

	// Higher-order fold
	nums := [1, 2, 3, 4, 5]
	sum := fold(nums, 0, fn (a int, b int) int { return a + b })
	prod := fold(nums, 1, fn (a int, b int) int { return a * b })
	println('fold: sum=${sum} prod=${prod}')

	// Closure capturing local array/value
	factor := 4
	scaled := apply(9, fn [factor] (v int) int { return v * factor })
	println('cap: ${scaled}')
}
