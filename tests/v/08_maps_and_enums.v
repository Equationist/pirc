module main

enum Color {
	red   = 1
	green = 2
	blue  = 4
}

fn (c Color) label() string {
	return match c {
		.red { 'RED' }
		.green { 'GREEN' }
		.blue { 'BLUE' }
	}
}

@[flag]
enum Perm {
	read
	write
	exec
}

fn main() {
	// Maps string -> int
	mut m := {
		'one':   1
		'two':   2
		'three': 3
	}
	m['four'] = 4
	m['two'] = 22
	println('map: len=${m.len} one=${m['one']} two=${m['two']} miss=${m['nope']}')
	println('in: ${'three' in m} ${'nope' in m}')
	m.delete('one')
	println('after_del: len=${m.len} has_one=${'one' in m}')

	mut keys := m.keys()
	keys.sort()
	mut total := 0
	for k in keys {
		total += m[k]
		println('kv: ${k}=${m[k]}')
	}
	println('total: ${total}')

	// Maps int -> string
	mut im := map[int]string{}
	im[10] = 'ten'
	im[20] = 'twenty'
	println('imap: ${im.len} ${im[10]} ${im[20]}')

	// Enums & flags
	c := Color.green
	println('enum: ${int(c)} ${c.label()}')
	mut p := Perm.read | Perm.exec
	println('flag: r=${p.has(.read)} w=${p.has(.write)} x=${p.has(.exec)}')
	p.set(.write)
	p.clear(.exec)
	println('flag2: r=${p.has(.read)} w=${p.has(.write)} x=${p.has(.exec)}')
}
