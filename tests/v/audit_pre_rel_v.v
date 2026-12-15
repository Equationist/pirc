import math.bits

struct Pair {
mut:
	a i64
	b i64
}

fn reassign_agg_param(p Pair, replace bool) Pair {
	mut q := p
	if replace {
		q = Pair{
			a: q.b + 10
			b: q.a + 20
		}
	}
	return q
}

fn self_copy_agg(p Pair) Pair {
	mut x := p
	x = x
	return x
}

fn ptr_to_narrow(p voidptr) (u8, u16) {
	b := u8(u64(p) & 0xff)
	w := u16(u64(p) & 0xffff)
	return b, w
}

fn match_u8(x u8) int {
	return match x {
		0 { 10 }
		128 { 20 }
		255 { 30 }
		else { -1 }
	}
}

fn byte_cond(v u8) int {
	b := unsafe { *(&bool(&v)) }
	if b {
		return 1
	}
	return 0
}

fn main() {
	// 1.12: i128 div/rem via math.bits.div_64 (links runtime/pir_rt.c)
	q, r := bits.div_64(1, 0, 3)
	println('div64=${q},${r}')

	// 1.13: aggregate parameter reassignment
	p0 := Pair{
		a: 5
		b: 7
	}
	p1 := reassign_agg_param(p0, true)
	p2 := reassign_agg_param(p0, false)
	println('agg=${p1.a},${p1.b};${p2.a},${p2.b}')

	// P2: self-copy / memmove
	p3 := self_copy_agg(p1)
	println('self=${p3.a},${p3.b}')

	// 1.15: ptr -> u8/u16
	b0, w0 := ptr_to_narrow(unsafe { voidptr(u64(0x1234)) })
	println('ptr=${b0},${w0}')

	// 1.16: narrow switch constants
	println('sw=${match_u8(0)},${match_u8(128)},${match_u8(255)},${match_u8(7)}')

	// 1.17: non-0/1 bool byte normalization
	println('cond=${byte_cond(0)},${byte_cond(1)},${byte_cond(3)}')
}
