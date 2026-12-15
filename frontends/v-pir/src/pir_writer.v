// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT

module main

import math
import strings

// PirWriter builds formatted PIR v1.0.0 HIR text cleanly and deterministically.
struct PirWriter {
mut:
	buf strings.Builder
}

fn PirWriter.new(cap int) PirWriter {
	return PirWriter{
		buf: strings.new_builder(cap)
	}
}

fn (mut w PirWriter) write(s string) {
	w.buf.write_string(s)
}

fn (mut w PirWriter) writeln(s string) {
	w.buf.write_string(s)
	w.buf.write_u8(`\n`)
}

fn (mut w PirWriter) nl() {
	w.buf.write_u8(`\n`)
}

fn (mut w PirWriter) str() string {
	return w.buf.str()
}

// is_simple_pir_ident checks whether s matches [A-Za-z_][A-Za-z0-9_]*.
fn is_simple_pir_ident(s string) bool {
	if s.len == 0 {
		return false
	}
	c0 := s[0]
	if !((c0 >= `A` && c0 <= `Z`) || (c0 >= `a` && c0 <= `z`) || c0 == `_`) {
		return false
	}
	for i in 1 .. s.len {
		c := s[i]
		if !((c >= `A` && c <= `Z`) || (c >= `a` && c <= `z`) || (c >= `0` && c <= `9`)
			|| c == `_`) {
			return false
		}
	}
	return true
}

// pir_sym formats a module-level symbol (@name or @"escaped").
fn pir_sym(name string) string {
	if is_simple_pir_ident(name) {
		return '@${name}'
	}
	return '@"${escape_pir_string(name)}"'
}

// escape_pir_string escapes arbitrary bytes into a valid PIR double-quoted string body.
fn escape_pir_string(s string) string {
	mut b := strings.new_builder(s.len + 16)
	for i in 0 .. s.len {
		c := s[i]
		match c {
			`\\` { b.write_string('\\\\') }
			`"` { b.write_string('\\"') }
			`\n` { b.write_string('\\n') }
			`\r` { b.write_string('\\r') }
			`\t` { b.write_string('\\t') }
			0 { b.write_string('\\0') }
			else {
				if c >= 0x20 && c < 0x7f {
					b.write_u8(c)
				} else {
					b.write_string('\\x')
					b.write_u8(hex_digit(c >> 4))
					b.write_u8(hex_digit(c & 0x0f))
				}
			}
		}
	}
	return b.str()
}

// escape_pir_bytes escapes a byte slice into a PIR string literal body.
fn escape_pir_bytes(data []u8) string {
	mut b := strings.new_builder(data.len + 16)
	for c in data {
		match c {
			`\\` { b.write_string('\\\\') }
			`"` { b.write_string('\\"') }
			`\n` { b.write_string('\\n') }
			`\r` { b.write_string('\\r') }
			`\t` { b.write_string('\\t') }
			0 { b.write_string('\\0') }
			else {
				if c >= 0x20 && c < 0x7f {
					b.write_u8(c)
				} else {
					b.write_string('\\x')
					b.write_u8(hex_digit(c >> 4))
					b.write_u8(hex_digit(c & 0x0f))
				}
			}
		}
	}
	return b.str()
}

fn hex_digit(n u8) u8 {
	return if n < 10 { `0` + n } else { `a` + (n - 10) }
}

// format_f32_bits formats an IEEE 754 f32 value as a lossless PIR hex bit-pattern literal.
fn format_f32_literal(v f32) string {
	bits := math.f32_bits(v)
	return 'f32:0x${bits:08x}'
}

// format_f64_bits formats an IEEE 754 f64 value as a lossless PIR hex bit-pattern literal.
fn format_f64_literal(v f64) string {
	bits := math.f64_bits(v)
	return 'f64:0x${bits:016x}'
}

// parse_ssa_int parses an integer constant string from v.ssa (decimal, signed, hex, etc.).
fn parse_ssa_int(raw string) i64 {
	s := raw.trim_space()
	if s.len == 0 || s == 'false' || s == 'null' || s == 'nil' {
		return 0
	}
	if s == 'true' {
		return 1
	}
	if s.starts_with('0x') || s.starts_with('0X') {
		return i64(s[2..].parse_uint(16, 64) or { 0 })
	}
	if s.starts_with('-0x') || s.starts_with('-0X') {
		return -i64(s[3..].parse_uint(16, 64) or { 0 })
	}
	if s.starts_with('0b') || s.starts_with('0B') {
		return i64(s[2..].parse_uint(2, 64) or { 0 })
	}
	if s.starts_with('0o') || s.starts_with('0O') {
		return i64(s[2..].parse_uint(8, 64) or { 0 })
	}
	// Handle unsigned 64-bit values > INT64_MAX cleanly.
	if !s.starts_with('-') {
		if u := s.parse_uint(10, 64) {
			return i64(u)
		}
	}
	return s.parse_int(10, 64) or {
		// Fall back if constant string contains float notation (e.g. "0.0")
		i64(s.f64())
	}
}

// parse_ssa_float parses a floating-point constant string from v.ssa.
fn parse_ssa_float(raw string) f64 {
	s := raw.trim_space()
	if s.len == 0 {
		return 0.0
	}
	if s == 'nan' || s == 'NaN' || s == '-nan' {
		return math.nan()
	}
	if s == 'inf' || s == '+inf' || s == 'Inf' {
		return math.inf(1)
	}
	if s == '-inf' || s == '-Inf' {
		return math.inf(-1)
	}
	return s.f64()
}

// next_pow2_align rounds an alignment to a valid non-zero power of two.
fn valid_pir_align(a int) int {
	if a <= 1 {
		return 1
	}
	mut p := 1
	for p < a && p < 4096 {
		p <<= 1
	}
	return p
}

// sanitize_pir_label sanitizes a block or symbol label segment into [A-Za-z0-9_].
fn sanitize_pir_label(s string) string {
	if s.len == 0 {
		return 'blk'
	}
	mut b := strings.new_builder(s.len)
	for i in 0 .. s.len {
		c := s[i]
		if (c >= `A` && c <= `Z`) || (c >= `a` && c <= `z`) || (c >= `0` && c <= `9`) || c == `_` {
			b.write_u8(c)
		} else {
			b.write_u8(`_`)
		}
	}
	res := b.str()
	if res[0] >= `0` && res[0] <= `9` {
		return 'b_${res}'
	}
	return res
}

// pir_param_base_type strips any trailing parameter attribute (e.g. `signext`/`zeroext`)
// from a PIR parameter type specification such as `i32 signext`.
fn pir_param_base_type(param_spec string) string {
	if idx := param_spec.index(' ') {
		return param_spec[..idx]
	}
	return param_spec
}

// format_param_with_ext appends `signext`/`zeroext` to i8/i16/i32 parameter types.
fn format_param_with_ext(pty string, ext string) string {
	if ext.len > 0 && pty in ['i8', 'i16', 'i32'] {
		return '${pty} ${ext}'
	}
	return pty
}

// typed_cast_operand formats a PIR operand for cast instructions that accept typed
// immediates (`sext`, `zext`, `trunc`, `icvt_s`, `icvt_u`, `sitofp`, `uitofp`,
// `fptosi`, `fptoui`, `fpext`, `fptrunc`, `inttoptr`, `bitcast`), avoiding duplicate
// type annotations on SSA registers and already-typed literals.
fn typed_cast_operand(op string, ty string) string {
	if op.starts_with('%') || op == 'null' || op.starts_with('f16:0x') || op.starts_with('f32:0x')
		|| op.starts_with('f64:0x') || op.starts_with('undef.') {
		return op
	}
	return '${op}: ${ty}'
}

// typed_variadic_operand formats a PIR operand for variadic call positions after `...`,
// avoiding duplicate explicit type annotations on already-typed literals.
fn typed_variadic_operand(op string, ty string) string {
	if op == 'null' || op.starts_with('f16:0x') || op.starts_with('f32:0x')
		|| op.starts_with('f64:0x') || op.starts_with('undef.') {
		return op
	}
	return '${op}: ${ty}'
}
