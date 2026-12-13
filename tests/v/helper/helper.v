module helper

pub const base_offset = 100

pub struct Acc {
pub mut:
	total int
}

pub fn (mut a Acc) add(n int) {
	a.total += n
}

pub fn factorial(n int) int {
	if n <= 1 {
		return 1
	}
	return n * factorial(n - 1)
}
