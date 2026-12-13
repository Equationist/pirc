module main

const magic_num = 42
const greeting = 'hello-const'
const primes = [2, 3, 5, 7, 11]
const computed = magic_num * 2 + 16

struct Counter {
mut:
	value int
}

fn init() {
	println('init: ran magic=${magic_num} computed=${computed}')
}

fn main() {
	println('const: ${greeting} len=${primes.len} p4=${primes[4]}')
	mut sum := 0
	for p in primes {
		sum += p
	}
	println('prime_sum: ${sum}')
}
