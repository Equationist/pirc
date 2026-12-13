module main

fn gcd(a int, b int) int {
	mut x := a
	mut y := b
	for y != 0 {
		t := x % y
		x = y
		y = t
	}
	return x
}

fn fib(n int) int {
	if n <= 1 {
		return n
	}
	return fib(n - 1) + fib(n - 2)
}

fn main() {
	g := gcd(1071, 462)
	f := fib(10)
	if g != 21 || f != 55 {
		panic('mismatch')
	}
}
