module main

import math

fn sq_f32(x f32) f32 {
	return x * x
}

fn poly(x f64) f64 {
	return 2.5 * x * x - 3.25 * x + 1.125
}

fn main() {
	a := f32(1.5)
	b := f32(-2.25)
	println('f32: ${a + b:.4f} ${a - b:.4f} ${a * b:.4f} ${sq_f32(b):.4f}')

	x := 3.5
	y := -1.25
	println('f64: ${x + y:.4f} ${x - y:.4f} ${x * y:.4f} ${x / 2.0:.4f} ${-y:.4f}')
	println('poly: ${poly(2.0):.4f} ${poly(-1.0):.4f}')

	// Comparisons
	println('fcmp: ${x > y} ${x < y} ${x == 3.5} ${x != y} ${a < f32(2.0)}')

	// Conversions int <-> float & f32 <-> f64
	i := -42
	fi := f64(i)
	u := u64(12345)
	fu := f64(u)
	println('conv: ${fi:.2f} ${fu:.2f} ${int(3.9)} ${int(-3.9)} ${f64(a):.4f} ${f32(x):.4f}')

	// math module
	println('math: ${math.sqrt(144.0):.4f} ${math.abs(-7.5):.4f} ${math.floor(2.9):.1f} ${math.ceil(2.1):.1f}')
	println('trig: ${math.sin(0.0):.4f} ${math.cos(0.0):.4f} ${math.pow(2.0, 10.0):.1f}')
	println('minmax: ${math.min(3.5, 1.25):.2f} ${math.max(3.5, 1.25):.2f}')
}
