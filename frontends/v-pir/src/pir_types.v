// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT

module main

import strings
import v.ssa

// PirTypeRegistry maps v.ssa TypeIDs into PIR v1.0.0 scalar types, aggregate
// `.type @vty_*` declarations, and deduplicated `.sig @vsig_*` descriptors.
struct PirTypeRegistry {
mut:
	m              &ssa.Module = unsafe { nil }
	ptr_bytes      int         = 8
	emitted_types  map[int]bool
	visiting_types map[int]bool
	type_decls     []string
	sig_map        map[string]string
	sig_decls      []string
	next_sig_id    int
}

fn PirTypeRegistry.new(m &ssa.Module, ptr_bytes int) PirTypeRegistry {
	return PirTypeRegistry{
		m:              m
		ptr_bytes:      ptr_bytes
		emitted_types:  map[int]bool{}
		visiting_types: map[int]bool{}
		sig_map:        map[string]string{}
	}
}

fn (r &PirTypeRegistry) is_void(tid ssa.TypeID) bool {
	if tid <= 0 || tid >= r.m.type_store.types.len {
		return true
	}
	return r.m.type_store.types[tid].kind == .void_t
}

fn (r &PirTypeRegistry) is_aggregate(tid ssa.TypeID) bool {
	if tid <= 0 || tid >= r.m.type_store.types.len {
		return false
	}
	return r.m.type_store.types[tid].kind in [.struct_t, .array_t]
}

fn (r &PirTypeRegistry) is_float(tid ssa.TypeID) bool {
	if tid <= 0 || tid >= r.m.type_store.types.len {
		return false
	}
	return r.m.type_store.types[tid].kind == .float_t
}

fn (r &PirTypeRegistry) is_ptr(tid ssa.TypeID) bool {
	if tid <= 0 || tid >= r.m.type_store.types.len {
		return false
	}
	return r.m.type_store.types[tid].kind in [.ptr_t, .func_t]
}

fn (r &PirTypeRegistry) is_int(tid ssa.TypeID) bool {
	if tid <= 0 || tid >= r.m.type_store.types.len {
		return false
	}
	return r.m.type_store.types[tid].kind == .int_t
}

fn (r &PirTypeRegistry) is_unsigned(tid ssa.TypeID) bool {
	if tid <= 0 || tid >= r.m.type_store.types.len {
		return false
	}
	t := r.m.type_store.types[tid]
	return t.kind == .int_t && (t.is_unsigned || t.width == 1)
}

fn (r &PirTypeRegistry) is_bool(tid ssa.TypeID) bool {
	if tid <= 0 || tid >= r.m.type_store.types.len {
		return false
	}
	t := r.m.type_store.types[tid]
	return t.kind == .int_t && t.width == 1
}

fn (r &PirTypeRegistry) int_bits(tid ssa.TypeID) int {
	if tid <= 0 || tid >= r.m.type_store.types.len {
		return 64
	}
	t := r.m.type_store.types[tid]
	if t.kind in [.ptr_t, .func_t] {
		return r.ptr_bytes * 8
	}
	if t.kind != .int_t {
		return 64
	}
	if t.width <= 8 {
		return 8
	}
	if t.width <= 16 {
		return 16
	}
	if t.width <= 32 {
		return 32
	}
	if t.width <= 64 {
		return 64
	}
	return 128
}

fn (r &PirTypeRegistry) iptr_type() string {
	return match r.ptr_bytes {
		2 { 'i16' }
		4 { 'i32' }
		else { 'i64' }
	}
}

// pir_scalar returns the PIR scalar/value type name for a non-aggregate TypeID.
// Aggregate TypeIDs are passed/held via `ptr` in SSA registers.
fn (r &PirTypeRegistry) pir_scalar(tid ssa.TypeID) string {
	if tid <= 0 || tid >= r.m.type_store.types.len {
		return 'void'
	}
	t := r.m.type_store.types[tid]
	return match t.kind {
		.void_t {
			'void'
		}
		.int_t {
			if t.width <= 8 {
				'i8'
			} else if t.width <= 16 {
				'i16'
			} else if t.width <= 32 {
				'i32'
			} else if t.width <= 64 {
				'i64'
			} else {
				'i128'
			}
		}
		.float_t {
			if t.width <= 16 {
				'f16'
			} else if t.width <= 32 {
				'f32'
			} else {
				'f64'
			}
		}
		.ptr_t, .func_t {
			'ptr'
		}
		.struct_t, .array_t {
			'ptr'
		}
		else {
			'i64'
		}
	}
}

// pir_int_ext_attr returns 'signext' or 'zeroext' for i8/i16/i32 integer types
// where signedness is known, or '' otherwise.
fn (r &PirTypeRegistry) pir_int_ext_attr(tid ssa.TypeID, pir_ty string) string {
	if pir_ty !in ['i8', 'i16', 'i32'] {
		return ''
	}
	if !r.is_int(tid) {
		return ''
	}
	return if r.is_unsigned(tid) { 'zeroext' } else { 'signext' }
}

// pir_type_ref returns the PIR type token usable inside struct/array definitions
// or byval()/retbuf() attributes, emitting any needed `.type @vty_<id>` declaration.
fn (mut r PirTypeRegistry) pir_type_ref(tid ssa.TypeID) string {
	if !r.is_aggregate(tid) {
		return r.pir_scalar(tid)
	}
	return r.ensure_agg_type(tid)
}

fn (mut r PirTypeRegistry) ensure_agg_type(tid ssa.TypeID) string {
	id := int(tid)
	name := '@vty_${id}'
	if id in r.emitted_types {
		return name
	}
	if id in r.visiting_types {
		// Guard against any cyclic type definition by returning the name directly.
		return name
	}
	r.visiting_types[id] = true
	t := r.m.type_store.types[id]
	total_size := r.m.type_size(tid)
	total_align := valid_pir_align(r.m.type_align(tid))

	if t.kind == .array_t {
		elem_tid := t.elem_type
		elem_size := r.m.type_size(elem_tid)
		if t.len >= 0 && elem_tid > 0 && !r.is_void(elem_tid) && elem_size > 0
			&& int(elem_tid) !in r.visiting_types {
			elem_ref := r.pir_type_ref(elem_tid)
			r.type_decls << '.type ${name}, array, ${t.len}, ${elem_ref}'
		} else {
			sz := if total_size >= 0 { total_size } else { 0 }
			r.type_decls << '.type ${name}, layout, size ${sz}, align ${total_align}\n.endtype'
		}
	} else {
		// struct_t (covers V structs, C structs with probed offsets, packed structs,
		// unions, tuples, sum types, options, results, strings, arrays, maps).
		sz := if total_size >= 0 { total_size } else { 0 }
		mut tb := strings.new_builder(128)
		tb.writeln('.type ${name}, layout, size ${sz}, align ${total_align}')
		for fi in 0 .. t.fields.len {
			ftid := t.fields[fi]
			if ftid <= 0 || r.is_void(ftid) {
				continue
			}
			foff := r.m.struct_field_offset(tid, fi)
			fsize := r.m.type_size(ftid)
			if foff < 0 || fsize <= 0 || foff + fsize > sz {
				continue
			}
			if int(ftid) in r.visiting_types {
				continue
			}
			fref := r.pir_type_ref(ftid)
			tb.writeln('    .at ${foff}, ${fref}')
		}
		tb.write_string('.endtype')
		r.type_decls << tb.str()
	}

	r.visiting_types.delete(id)
	r.emitted_types[id] = true
	return name
}

// intern_sig interns a PIR function signature `.sig @vsig_N (<params>) : <ret>, cc "c"[, signext|zeroext]`
// and returns `@vsig_N`.
fn (mut r PirTypeRegistry) intern_sig(param_specs []string, ret_spec string, ret_ext string, is_variadic bool) string {
	mut p := strings.new_builder(64)
	for i, ps in param_specs {
		if i > 0 {
			p.write_string(', ')
		}
		p.write_string(ps)
	}
	if is_variadic {
		if param_specs.len > 0 {
			p.write_string(', ')
		}
		p.write_string('...')
	}
	ret_attr := if ret_ext.len > 0 && ret_spec in ['i8', 'i16', 'i32'] {
		', ${ret_ext}'
	} else {
		''
	}
	body := '(${p.str()}) : ${ret_spec}, cc "c"${ret_attr}'
	if existing := r.sig_map[body] {
		return existing
	}
	name := '@vsig_${r.next_sig_id}'
	r.next_sig_id++
	r.sig_map[body] = name
	r.sig_decls << '.sig ${name} ${body}'
	return name
}

// is_known_c_int_return_libc returns true for standard C library functions that
// return C `int` (32-bit signed) even though v.ssa's builtin extern table registers
// them with `i64` as their SSA return type.
fn is_known_c_int_return_libc(c_name string) bool {
	return c_name in [
		'memcmp', 'strcmp', 'strncmp', 'puts', 'putchar', 'getchar', 'close',
		'stat', 'lstat', 'statvfs', 'rename', 'remove', 'unlink', 'rmdir', 'chdir',
		'system', 'closedir', 'fileno', 'getc', 'atoi', 'pipe', 'setenv', 'unsetenv',
		'waitpid', 'dup', 'dup2', 'isatty', 'sleep', 'usleep', 'nanosleep',
		'clock_gettime', 'gettimeofday', 'feof', 'ferror', 'fclose', 'pclose',
		'fputs', 'fseek', 'fflush', 'open', 'printf', 'fprintf', 'sprintf', 'snprintf',
		'dprintf', 'sscanf', 'vprintf', 'vfprintf', 'vsnprintf', 'vsprintf',
		'pthread_mutex_init', 'pthread_mutex_lock', 'pthread_mutex_trylock',
		'pthread_mutex_unlock', 'pthread_mutex_destroy', 'getpid', 'getppid',
		'getuid', 'geteuid', 'getgid', 'getegid', 'fork', 'kill', 'raise', 'atexit',
		'access', 'mkdir', 'chmod', 'chown', 'truncate', 'ftruncate', 'fchmod',
		'fstat', 'sigaction', 'sigemptyset', 'sigaddset', 'sigprocmask',
		'sched_yield', 'fcntl', 'ioctl', 'select', 'poll', 'socket', 'bind',
		'listen', 'accept', 'connect', 'shutdown', 'setsockopt', 'getsockopt',
		'getsockname', 'getpeername',
	]
}

// known_c_variadic_fixed_count returns the fixed (non-variadic) parameter count
// for well-known variadic C library functions, or -1 if not variadic.
fn known_c_variadic_fixed_count(c_name string) int {
	return match c_name {
		'printf' { 1 }
		'fprintf', 'sprintf', 'dprintf', 'sscanf', 'open', 'fcntl', 'ioctl' { 2 }
		'snprintf' { 3 }
		else { -1 }
	}
}

// c_libc_param_override returns (pir_type, ext_attr) when parameter `idx` of a
// well-known C library function takes C `int`/`mode_t` (i32) even if v.ssa registered it as `i64`.
fn c_libc_param_override(c_name string, idx int) (string, string) {
	return match c_name {
		'write', 'read', 'close', 'dup', 'isatty', 'exit', '_exit', 'putchar', 'strerror' {
			if idx == 0 { 'i32', 'signext' } else { '', '' }
		}
		'dup2' {
			if idx == 0 || idx == 1 { 'i32', 'signext' } else { '', '' }
		}
		'open' {
			if idx == 1 { 'i32', 'signext' } else { '', '' }
		}
		'memset' {
			if idx == 1 { 'i32', 'signext' } else { '', '' }
		}
		'strchr', 'strrchr', 'fseek', 'setenv', 'access' {
			if idx == 1 { 'i32', 'signext' } else { '', '' }
		}
		'mkdir', 'chmod' {
			if idx == 1 { 'i32', 'zeroext' } else { '', '' }
		}
		'waitpid' {
			if idx == 0 || idx == 2 { 'i32', 'signext' } else { '', '' }
		}
		'clock_gettime' {
			if idx == 0 { 'i32', 'signext' } else { '', '' }
		}
		else {
			'', ''
		}
	}
}
