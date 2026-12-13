module main

import arrays
import encoding.hex
import math
import math.bits
import strings

fn main() {
	// strings.Builder
	mut sb := strings.new_builder(64)
	sb.write_string('V')
	sb.write_u8(`-`)
	sb.write_string('PIR')
	sb.write_string(strings.repeat(`!`, 3))
	println('sb: ${sb.str()}')

	// arrays module
	xs := [3, 1, 4, 1, 5, 9, 2, 6]
	total := arrays.sum(xs) or { 0 }
	max_x := arrays.max(xs) or { 0 }
	min_x := arrays.min(xs) or { 0 }
	println('arrays: sum=${total} min=${min_x} max=${max_x}')

	// encoding.hex
	raw := [u8(0xde), 0xad, 0xbe, 0xef]
	encoded := hex.encode(raw)
	decoded := hex.decode(encoded) or { []u8{} }
	println('hex: ${encoded} dec_len=${decoded.len} b0=${decoded[0]} b3=${decoded[3]}')

	// math & math.bits (wide multiply/add/div)
	println('gcd: ${math.gcd(48, 18)} lcm=${math.lcm(12, 18)}')
	mhi, mlo := bits.mul_64(u64(0x1000000000000003), u64(0x20))
	ahi, alo := bits.mul_add_64(u64(0xffffffffffffffff), u64(2), u64(5))
	quo, rem := bits.div_64(u64(1), u64(7), u64(3))
	println('bits: mul=${mhi},${mlo} madd=${ahi},${alo} div=${quo},${rem}')
}
