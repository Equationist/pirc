module main

struct PairInt {
mut:
	a int
	b int
}

fn swap(mut p PairInt) {
	tmp := p.a
	p.a = p.b
	p.b = tmp
}

fn divmod(a int, b int) (int, int) {
	return a / b, a % b
}

fn sum_all(nums ...int) int {
	mut acc := 0
	for n in nums {
		acc += n
	}
	return acc
}

fn is_even(n int) bool {
	if n == 0 {
		return true
	}
	return is_odd(n - 1)
}

fn is_odd(n int) bool {
	if n == 0 {
		return false
	}
	return is_even(n - 1)
}

fn ack(m int, n int) int {
	if m == 0 {
		return n + 1
	}
	if n == 0 {
		return ack(m - 1, 1)
	}
	return ack(m - 1, ack(m, n - 1))
}

fn main() {
	mut pair := PairInt{a: 10, b: 25}
	swap(mut pair)
	println('swap: ${pair.a} ${pair.b}')

	q, r := divmod(47, 7)
	println('divmod: ${q} ${r}')

	println('variadic: ${sum_all()} ${sum_all(5)} ${sum_all(1, 2, 3, 4, 5)}')
	arr := [10, 20, 30]
	println('spread: ${sum_all(...arr)}')

	println('mutual: ${is_even(10)} ${is_odd(10)} ${is_even(11)} ${is_odd(11)}')
	println('ack: ${ack(3, 4)}')
}
