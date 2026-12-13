module main

struct Vec2 {
mut:
	x int
	y int
}

fn (a Vec2) + (b Vec2) Vec2 {
	return Vec2{
		x: a.x + b.x
		y: a.y + b.y
	}
}

fn (a Vec2) - (b Vec2) Vec2 {
	return Vec2{
		x: a.x - b.x
		y: a.y - b.y
	}
}

fn (mut v Vec2) scale(k int) {
	v.x *= k
	v.y *= k
}

struct Base {
	id   int = 7
	name string = 'default'
}

fn (b Base) label() string {
	return '${b.name}#${b.id}'
}

struct Derived {
	Base
	extra int = 99
}

struct LargeStruct {
	a i64
	b i64
	c i64
	d i64
	e i64
}

fn make_large(seed i64) LargeStruct {
	return LargeStruct{
		a: seed
		b: seed * 2
		c: seed * 3
		d: seed * 4
		e: seed * 5
	}
}

fn sum_large(ls LargeStruct) i64 {
	return ls.a + ls.b + ls.c + ls.d + ls.e
}

fn main() {
	mut v1 := Vec2{x: 3, y: 4}
	v2 := Vec2{x: 10, y: -2}
	v3 := v1 + v2
	v4 := v3 - v2
	println('ops: ${v3.x},${v3.y} eq=${v4 == v1}')
	v1.scale(5)
	println('scaled: ${v1.x},${v1.y}')

	d1 := Derived{}
	d2 := Derived{
		Base:  Base{id: 42, name: 'hero'}
		extra: 100
	}
	println('embed: ${d1.label()}/${d1.extra} ${d2.label()}/${d2.extra}')

	ls := make_large(11)
	println('large: ${ls.a} ${ls.e} sum=${sum_large(ls)}')
}
