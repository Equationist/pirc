module main

fn max_val[T](a T, b T) T {
	return if a > b { a } else { b }
}

struct Pair[A, B] {
	first  A
	second B
}

fn (p Pair[A, B]) summary() string {
	return '(${p.first}, ${p.second})'
}

struct Stack[T] {
mut:
	items []T
}

fn (mut s Stack[T]) push(v T) {
	s.items << v
}

fn (mut s Stack[T]) pop() T {
	return s.items.pop()
}

struct Metrics {
	alpha int
	beta  int
	gamma string
}

fn count_fields[T](val T) int {
	mut n := 0
	$for _ in T.fields {
		n++
	}
	return n
}

fn main() {
	println('max: ${max_val(10, 25)} ${max_val(3.5, 1.2):.1f}')

	p1 := Pair[int, string]{first: 42, second: 'ok'}
	p2 := Pair[string, bool]{first: 'flag', second: true}
	println('pair: ${p1.summary()} ${p2.summary()}')

	mut st := Stack[int]{}
	st.push(10)
	st.push(20)
	st.push(30)
	println('stack: ${st.pop()} ${st.pop()} ${st.pop()}')

	m := Metrics{alpha: 1, beta: 2, gamma: 'hi'}
	println('fields: ${count_fields(m)} typeof=${typeof(m).name}')

	$if little_endian {
		println('endian: little')
	} $else {
		println('endian: big')
	}
}
