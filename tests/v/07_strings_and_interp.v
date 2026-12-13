module main

fn main() {
	s := '  Hello, V Language!  '
	t := s.trim_space()
	println('trim: [${t}] len=${t.len}')
	println('case: [${t.to_upper()}] [${t.to_lower()}]')
	println('pred: ${t.starts_with('Hello')} ${t.ends_with('!')} ${t.contains('Lang')}')
	println('repl: ${t.replace('Language', 'PIR')}')

	parts := 'alpha,beta,gamma,delta'.split(',')
	println('split: len=${parts.len} joined=${parts.join(' | ')}')

	// Indexing & slicing
	word := 'abcdef'
	println('slice: ${word[1..4]} b0=${word[0]} b5=${word[5]}')

	// Concatenation & interpolation
	mut msg := 'count'
	msg += '=' + '${parts.len}'
	println('concat: ${msg} hex=${255:x} pad=${7:03d}')

	// Runes / UTF-8
	utf := 'café'
	runes := utf.runes()
	println('utf8: bytes=${utf.len} runes=${runes.len}')
}
