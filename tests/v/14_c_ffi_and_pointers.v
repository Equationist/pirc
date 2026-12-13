module main

fn C.strlen(&char) usize
fn C.strcmp(&char, &char) int
fn C.snprintf(&char, usize, &char, ...voidptr) int

struct RawPair {
	a i32
	b i32
}

fn main() {
	s1 := c'hello'
	s2 := c'hello'
	s3 := c'world'
	println('cstr: len=${C.strlen(s1)} eq=${C.strcmp(s1, s2)} lt=${C.strcmp(s1, s3) < 0}')

	// Pointer arithmetic & heap allocation via C.malloc / C.free
	unsafe {
		buf := &i32(C.malloc(usize(4 * sizeof(i32))))
		for i in 0 .. 4 {
			buf[i] = i32((i + 1) * 11)
		}
		mut sum := i32(0)
		for i in 0 .. 4 {
			sum += *(buf + i)
		}
		println('ptr: sum=${sum} b2=${buf[2]}')
		C.free(buf)
	}

	// Struct sizeof & pointer cast
	rp := RawPair{a: 100, b: 200}
	println('sizeof: ${sizeof(RawPair)} a=${rp.a} b=${rp.b}')

	// C variadic call (C.snprintf with int & string args)
	mut out_buf := [64]u8{}
	n := unsafe { C.snprintf(&char(&out_buf[0]), usize(64), c'val=%d,%d', 17, 29) }
	formatted := unsafe { tos(&out_buf[0], n) }
	println('snprintf: n=${n} s=[${formatted}]')
}
