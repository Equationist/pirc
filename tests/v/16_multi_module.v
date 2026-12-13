module main

import helper

fn main() {
	mut acc := helper.Acc{total: helper.base_offset}
	for i in 1 .. 6 {
		acc.add(i)
	}
	println('mod: total=${acc.total} fact6=${helper.factorial(6)}')
}
