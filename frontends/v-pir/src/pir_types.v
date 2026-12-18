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

// CLibcParamOverride describes a single parameter type override for a C libc extern
// whose v.ssa prototype uses i64 where the C ABI requires i32 (signext/zeroext).
struct CLibcParamOverride {
	idx  int
	spec string
}

// CLibcSig unifies canonical C library signatures, variadic fixed-arg counts,
// C `int` return overrides, and narrow parameter overrides in one single table.
struct CLibcSig {
	has_canonical bool
	params        []string
	ret           string
	ret_ext       string
	is_variadic   bool
	returns_c_int bool
	param_ov      []CLibcParamOverride
}

fn (s CLibcSig) variadic_fixed() int {
	if s.is_variadic {
		return s.params.len
	}
	return -1
}

fn (s CLibcSig) param_override(idx int) (string, string) {
	for ov in s.param_ov {
		if ov.idx == idx {
			if sp := ov.spec.index(' ') {
				return ov.spec[..sp], ov.spec[sp + 1..]
			}
			return ov.spec, ''
		}
	}
	return '', ''
}

// lookup_c_libc_sig returns unified C ABI metadata for well-known libc / runtime externs.
fn lookup_c_libc_sig(c_name string, iptr_t string, is_darwin bool) ?CLibcSig {
	return match c_name {
		// Full canonical signatures (core memory/alloc/io/variadic/poll/helpers)
		'memcpy', 'memmove' {
			CLibcSig{
				has_canonical: true
				params:        ['ptr', 'ptr', iptr_t]
				ret:           'ptr'
			}
		}
		'memset' {
			CLibcSig{
				has_canonical: true
				params:        ['ptr', 'i32 signext', iptr_t]
				ret:           'ptr'
				param_ov:      [CLibcParamOverride{1, 'i32 signext'}]
			}
		}
		'memcmp' {
			CLibcSig{
				has_canonical: true
				params:        ['ptr', 'ptr', iptr_t]
				ret:           'i32'
				ret_ext:       'signext'
				returns_c_int: true
			}
		}
		'malloc' {
			CLibcSig{
				has_canonical: true
				params:        [iptr_t]
				ret:           'ptr'
			}
		}
		'calloc' {
			CLibcSig{
				has_canonical: true
				params:        [iptr_t, iptr_t]
				ret:           'ptr'
			}
		}
		'realloc' {
			CLibcSig{
				has_canonical: true
				params:        ['ptr', iptr_t]
				ret:           'ptr'
			}
		}
		'free' {
			CLibcSig{
				has_canonical: true
				params:        ['ptr']
				ret:           'void'
			}
		}
		'exit', '_exit' {
			CLibcSig{
				has_canonical: true
				params:        ['i32 signext']
				ret:           'void'
				param_ov:      [CLibcParamOverride{0, 'i32 signext'}]
			}
		}
		'abort' {
			CLibcSig{
				has_canonical: true
				params:        []string{}
				ret:           'void'
			}
		}
		'write', 'read' {
			CLibcSig{
				has_canonical: true
				params:        ['i32 signext', 'ptr', iptr_t]
				ret:           iptr_t
				param_ov:      [CLibcParamOverride{0, 'i32 signext'}]
			}
		}
		'strlen' {
			CLibcSig{
				has_canonical: true
				params:        ['ptr']
				ret:           iptr_t
			}
		}
		'strcmp' {
			CLibcSig{
				has_canonical: true
				params:        ['ptr', 'ptr']
				ret:           'i32'
				ret_ext:       'signext'
				returns_c_int: true
			}
		}
		'strncmp' {
			CLibcSig{
				has_canonical: true
				params:        ['ptr', 'ptr', iptr_t]
				ret:           'i32'
				ret_ext:       'signext'
				returns_c_int: true
			}
		}
		'printf' {
			CLibcSig{
				has_canonical: true
				params:        ['ptr']
				ret:           'i32'
				ret_ext:       'signext'
				is_variadic:   true
				returns_c_int: true
			}
		}
		'fprintf', 'sprintf', 'sscanf' {
			CLibcSig{
				has_canonical: true
				params:        ['ptr', 'ptr']
				ret:           'i32'
				ret_ext:       'signext'
				is_variadic:   true
				returns_c_int: true
			}
		}
		'snprintf' {
			CLibcSig{
				has_canonical: true
				params:        ['ptr', iptr_t, 'ptr']
				ret:           'i32'
				ret_ext:       'signext'
				is_variadic:   true
				returns_c_int: true
			}
		}
		'dprintf' {
			CLibcSig{
				has_canonical: true
				params:        ['i32 signext', 'ptr']
				ret:           'i32'
				ret_ext:       'signext'
				is_variadic:   true
				returns_c_int: true
				param_ov:      [CLibcParamOverride{0, 'i32 signext'}]
			}
		}
		'open' {
			CLibcSig{
				has_canonical: true
				params:        ['ptr', 'i32 signext']
				ret:           'i32'
				ret_ext:       'signext'
				is_variadic:   true
				returns_c_int: true
				param_ov:      [CLibcParamOverride{1, 'i32 signext'}]
			}
		}
		'fcntl' {
			CLibcSig{
				has_canonical: true
				params:        ['i32 signext', 'i32 signext']
				ret:           'i32'
				ret_ext:       'signext'
				is_variadic:   true
				returns_c_int: true
				param_ov:      [CLibcParamOverride{0, 'i32 signext'}, CLibcParamOverride{1, 'i32 signext'}]
			}
		}
		'ioctl' {
			CLibcSig{
				has_canonical: true
				params:        ['i32 signext', iptr_t]
				ret:           'i32'
				ret_ext:       'signext'
				is_variadic:   true
				returns_c_int: true
				param_ov:      [CLibcParamOverride{0, 'i32 signext'}]
			}
		}
		'poll' {
			nfds_param := if is_darwin { 'i32 zeroext' } else { iptr_t }
			CLibcSig{
				has_canonical: true
				params:        ['ptr', nfds_param, 'i32 signext']
				ret:           'i32'
				ret_ext:       'signext'
				returns_c_int: true
			}
		}
		'v_os_fd_poll_revents', 'v_cmdexec_poll_revents' {
			CLibcSig{
				has_canonical: true
				params:        ['i32 signext', 'i16 signext']
				ret:           'i16'
				ret_ext:       'signext'
			}
		}
		// Partial ABI overrides (param widths and/or C `int` return)
		'close', 'dup', 'isatty', 'putchar', 'clock_gettime' {
			CLibcSig{
				returns_c_int: true
				param_ov:      [CLibcParamOverride{0, 'i32 signext'}]
			}
		}
		'strerror' {
			CLibcSig{
				param_ov: [CLibcParamOverride{0, 'i32 signext'}]
			}
		}
		'dup2' {
			CLibcSig{
				returns_c_int: true
				param_ov:      [CLibcParamOverride{0, 'i32 signext'}, CLibcParamOverride{1, 'i32 signext'}]
			}
		}
		'fseek', 'setenv', 'access' {
			CLibcSig{
				returns_c_int: true
				param_ov:      [CLibcParamOverride{1, 'i32 signext'}]
			}
		}
		'strchr', 'strrchr' {
			CLibcSig{
				param_ov: [CLibcParamOverride{1, 'i32 signext'}]
			}
		}
		'mkdir', 'chmod' {
			CLibcSig{
				returns_c_int: true
				param_ov:      [CLibcParamOverride{1, 'i32 zeroext'}]
			}
		}
		'waitpid' {
			CLibcSig{
				returns_c_int: true
				param_ov:      [CLibcParamOverride{0, 'i32 signext'}, CLibcParamOverride{2, 'i32 signext'}]
			}
		}
		// Standard C `int`-returning libc functions (v.ssa registers return as i64)
		'puts', 'getchar', 'stat', 'lstat', 'statvfs', 'rename', 'remove', 'unlink', 'rmdir',
		'chdir', 'system', 'closedir', 'fileno', 'getc', 'atoi', 'pipe', 'unsetenv', 'sleep',
		'usleep', 'nanosleep', 'gettimeofday', 'feof', 'ferror', 'fclose', 'pclose', 'fputs',
		'fflush', 'vprintf', 'vfprintf', 'vsnprintf', 'vsprintf', 'pthread_mutex_init',
		'pthread_mutex_lock', 'pthread_mutex_trylock', 'pthread_mutex_unlock',
		'pthread_mutex_destroy', 'getpid', 'getppid', 'getuid', 'geteuid', 'getgid', 'getegid',
		'fork', 'kill', 'raise', 'atexit', 'chown', 'truncate', 'ftruncate', 'fchmod', 'fstat',
		'sigaction', 'sigemptyset', 'sigaddset', 'sigprocmask', 'sched_yield', 'select', 'socket',
		'bind', 'listen', 'accept', 'connect', 'shutdown', 'setsockopt', 'getsockopt',
		'getsockname', 'getpeername' {
			CLibcSig{
				returns_c_int: true
			}
		}
		else {
			none
		}
	}
}
