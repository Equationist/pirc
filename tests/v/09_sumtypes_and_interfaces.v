module main

struct Circle {
	r f64
}

struct Rect {
	w f64
	h f64
}

type Shape = Circle | Rect

fn area_sum(s Shape) f64 {
	return match s {
		Circle { 3.0 * s.r * s.r }
		Rect { s.w * s.h }
	}
}

interface Describable {
	describe() string
	weight() int
}

struct Book {
	title string
	pages int
}

fn (b Book) describe() string {
	return 'Book(${b.title})'
}

fn (b Book) weight() int {
	return b.pages
}

struct Stone {
	kg int
}

fn (s Stone) describe() string {
	return 'Stone(${s.kg}kg)'
}

fn (s Stone) weight() int {
	return s.kg * 100
}

fn print_item(d Describable) {
	println('iface: ${d.describe()} w=${d.weight()}')
}

fn main() {
	s1 := Shape(Circle{r: 4.0})
	s2 := Shape(Rect{w: 5.0, h: 6.0})
	println('sum: ${area_sum(s1):.1f} ${area_sum(s2):.1f} is_c=${s1 is Circle} is_r=${s2 is Rect}')

	items := [Describable(Book{title: 'PIR', pages: 120}), Stone{kg: 3}]
	mut total_w := 0
	for it in items {
		print_item(it)
		total_w += it.weight()
	}
	println('total_w: ${total_w}')
}
