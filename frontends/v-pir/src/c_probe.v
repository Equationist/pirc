// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT

module main

import os
import strings
import v.flat
import v.pref
import v.ssa

struct CStructProbeSpec {
	v_name string
	c_type string
	fields []string
}

struct CProbeResult {
mut:
	constants map[string]ssa.NativeCConstant
	structs   map[string]ssa.NativeCStructLayout
}

fn is_c_ident(s string) bool {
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

fn directive_matches_target_os(prefix string, target_os string) bool {
	p := prefix.to_lower()
	return match p {
		'darwin', 'macos' { target_os == 'macos' }
		'linux' { target_os == 'linux' }
		'freebsd' { target_os == 'freebsd' }
		'openbsd' { target_os == 'openbsd' }
		'netbsd' { target_os == 'netbsd' }
		'dragonfly' { target_os == 'dragonfly' }
		'windows' { target_os == 'windows' }
		'solaris' { target_os == 'solaris' }
		'android' { target_os == 'android' }
		'ios' { target_os == 'ios' }
		'haiku' { target_os == 'haiku' }
		'serenity' { target_os == 'serenity' }
		'qnx' { target_os == 'qnx' }
		else { false }
	}
}

// collect_c_probe_headers extracts C `#include` and `#define` lines from the parsed FlatAst
// that apply to `target`.
fn collect_c_probe_headers(a &flat.FlatAst, vroot string, target pref.Target) []string {
	mut lines := []string{}
	mut seen := map[string]bool{}
	mut cur_file := ''

	for node in a.nodes {
		if node.kind == .file {
			cur_file = node.value
			continue
		}
		if node.kind != .directive {
			continue
		}
		if node.value !in ['include', 'preinclude', 'postinclude', 'define'] {
			continue
		}
		mut raw := flat.source_type_name(node.typ).trim_space()
		if raw.len == 0 {
			continue
		}
		// Strip optional OS prefix (e.g. `linux <sys/timerfd.h>` or `darwin <mach/mach_time.h>`).
		parts := raw.split_any(' \t')
		if parts.len >= 2 && is_c_ident(parts[0]) && !raw.starts_with('<') && !raw.starts_with('"') {
			first := parts[0]
			if first in ['linux', 'darwin', 'macos', 'windows', 'freebsd', 'openbsd', 'netbsd',
				'dragonfly', 'solaris', 'android', 'ios', 'haiku', 'serenity', 'qnx'] {
				if !directive_matches_target_os(first, target.os) {
					continue
				}
				raw = raw[first.len..].trim_space()
			}
		}
		if raw.len == 0 {
			continue
		}
		if node.value == 'define' {
			line := '#define ${raw}'
			if line !in seen {
				seen[line] = true
				lines << line
			}
			continue
		}
		// Strip trailing comments from include lines.
		if idx := raw.index('//') {
			raw = raw[..idx].trim_space()
		}
		if raw.contains('@VEXEROOT') {
			raw = raw.replace('@VEXEROOT', vroot)
		}
		if raw.contains('@VMODROOT') && cur_file.len > 0 {
			raw = raw.replace('@VMODROOT', os.dir(cur_file))
		}
		if raw.starts_with('<') && raw.ends_with('>') {
			line := '#include ${raw}'
			if line !in seen {
				seen[line] = true
				lines << line
			}
		} else if raw.starts_with('"') && raw.ends_with('"') {
			inner := raw[1..raw.len - 1]
			mut resolved := inner
			if !os.is_abs_path(inner) && cur_file.len > 0 {
				cand := os.join_path(os.dir(cur_file), inner)
				if os.is_file(cand) {
					resolved = cand
				}
			}
			if os.is_file(resolved) {
				line := '#include "${resolved}"'
				if line !in seen {
					seen[line] = true
					lines << line
				}
			}
		}
	}
	return lines
}

// collect_unknown_c_constants collects all `C.NAME` constants in `a` that are not already
// built into `ssa.has_native_platform_constant` and are not `fn C.NAME` declarations.
fn collect_unknown_c_constants(a &flat.FlatAst, target_data ssa.TargetData) []string {
	mut fn_names := map[string]bool{}
	for node in a.nodes {
		if node.kind == .c_fn_decl {
			n := node.value_text().trim_string_left('C.')
			if n.len > 0 {
				fn_names[n] = true
			}
		}
	}
	mut names := []string{}
	mut seen := map[string]bool{}
	for node in a.nodes {
		if node.kind != .selector || node.children_count == 0 {
			continue
		}
		base := a.nodes[int(a.child(&node, 0))]
		if base.kind != .ident || base.value_text() != 'C' {
			continue
		}
		name := node.value_text()
		if name.len == 0 || name in seen || name in fn_names
			|| name in ['environ', 'errno', 'stdin', 'stdout', 'stderr'] || !is_c_ident(name) {
			continue
		}
		if ssa.has_native_platform_constant(name, target_data) {
			continue
		}
		seen[name] = true
		names << name
	}
	return names
}

// collect_c_struct_specs collects `struct C.Name` declarations from `a` for layout probing.
fn collect_c_struct_specs(a &flat.FlatAst) []CStructProbeSpec {
	mut specs := []CStructProbeSpec{}
	mut seen := map[string]bool{}
	for node in a.nodes {
		if node.kind != .struct_decl {
			continue
		}
		v_name := node.value_text()
		if !v_name.starts_with('C.') || v_name in seen || node.children_count == 0 {
			continue
		}
		c_name := v_name[2..]
		if !is_c_ident(c_name) {
			continue
		}
		attrs := node.typ_text().split(',')
		c_type := if 'typedef' in attrs {
			c_name
		} else if 'union' in attrs {
			'union ${c_name}'
		} else {
			'struct ${c_name}'
		}
		mut fields := []string{}
		for i in 0 .. node.children_count {
			field := a.child_node(&node, i)
			fname := field.value_text().trim_left('@')
			if fname.len > 0 && is_c_ident(fname) {
				fields << fname
			}
		}
		seen[v_name] = true
		specs << CStructProbeSpec{
			v_name: v_name
			c_type: c_type
			fields: fields
		}
	}
	return specs
}

// parse_cc_error_lines extracts 1-based line numbers referenced in C compiler error messages
// for `probe_file`.
fn parse_cc_error_lines(output string, probe_file string) map[int]bool {
	mut bad := map[int]bool{}
	base := os.file_name(probe_file)
	for raw_line in output.split_into_lines() {
		if !raw_line.contains('error:') && !raw_line.contains('error ') {
			continue
		}
		mut rest := ''
		if idx := raw_line.index(probe_file + ':') {
			rest = raw_line[idx + probe_file.len + 1..]
		} else if idx := raw_line.index(base + ':') {
			rest = raw_line[idx + base.len + 1..]
		} else {
			continue
		}
		colon := rest.index(':') or { continue }
		ln := rest[..colon].int()
		if ln > 0 {
			bad[ln] = true
		}
	}
	return bad
}

// probe_c_constants_and_structs probes unknown C constants and C struct layouts using
// the host C compiler when compiling for the host OS.
fn probe_c_constants_and_structs(a &flat.FlatAst, vroot string, target pref.Target, target_data ssa.TargetData) CProbeResult {
	mut res := CProbeResult{
		constants: map[string]ssa.NativeCConstant{}
		structs:   map[string]ssa.NativeCStructLayout{}
	}
	// Only run host C probe when target OS matches host OS.
	host_os := pref.host_target().os
	if target.os != host_os {
		return res
	}

	unknown_consts := collect_unknown_c_constants(a, target_data)
	struct_specs := collect_c_struct_specs(a)
	if unknown_consts.len == 0 && struct_specs.len == 0 {
		return res
	}

	headers := collect_c_probe_headers(a, vroot, target)
	cc := os.getenv_opt('CC') or { 'cc' }
	mut cc_err_limit_flag := ''
	mut cc_allow_int_conv := false
	ver := os.exec([cc, '--version'])
	ver_lower := ver.output.to_lower()
	if ver_lower.contains('clang') {
		cc_err_limit_flag = '-ferror-limit=0'
		cc_allow_int_conv = true
	} else if ver_lower.contains('gcc') || ver_lower.contains('free software foundation') {
		cc_err_limit_flag = '-fmax-errors=0'
		cc_allow_int_conv = true
	}
	probe_c := os.join_path(os.vtmp_dir(), 'vpir_cprobe_${os.getpid()}.c')
	probe_bin := os.join_path(os.vtmp_dir(), 'vpir_cprobe_${os.getpid()}')
	defer {
		os.rm(probe_c) or {}
		os.rm(probe_bin) or {}
	}

	mut keep_const := []bool{len: unknown_consts.len, init: true}
	mut keep_struct := []bool{len: struct_specs.len, init: true}
	mut keep_field := [][]bool{len: struct_specs.len}
	for si, sp in struct_specs {
		keep_field[si] = []bool{len: sp.fields.len, init: true}
	}
	mut keep_header := []bool{len: headers.len, init: true}

	mut compiled := false
	for _ in 0 .. 8 {
		mut src := strings.new_builder(4096)
		mut line_num := 1
		mut line_to_hdr := map[int]int{}
		mut line_to_const := map[int]int{}
		mut line_to_struct := map[int]int{}
		mut line_to_field_s := map[int]int{}
		mut line_to_field_f := map[int]int{}

		mut preamble := [
			'#include <stddef.h>',
			'#include <stdint.h>',
			'#include <stdio.h>',
			'#include <stdlib.h>',
			'#include <limits.h>',
			'#include <errno.h>',
			'#include <signal.h>',
			'#include <fcntl.h>',
		]
		if target.os != 'windows' {
			preamble << [
				'#include <unistd.h>',
				'#include <poll.h>',
				'#include <pthread.h>',
				'#include <termios.h>',
				'#include <sys/types.h>',
				'#include <sys/stat.h>',
				'#include <sys/mman.h>',
				'#include <sys/ioctl.h>',
				'#include <sys/wait.h>',
				'#include <sys/socket.h>',
				'#include <netdb.h>',
				'#include <netinet/in.h>',
			]
		}
		for pl in preamble {
			src.writeln(pl)
			line_num++
		}
		for hi, h in headers {
			if !keep_header[hi] {
				continue
			}
			line_to_hdr[line_num] = hi
			src.writeln(h)
			line_num++
		}
		helpers := [
			'#if !defined(__GNUC__) && !defined(__clang__)',
			'#define __builtin_constant_p(x) 1',
			'#endif',
			'static void vp_i(const char *n, long long v) { printf("I %s %lld\\n", n, v); }',
			'static void vp_u(const char *n, unsigned long long v) { printf("I %s %llu\\n", n, v); }',
			'static void vp_f(const char *n, double v) { printf("F %s %.17g\\n", n, v); }',
			'static void vp_p(const char *n, const void *v) { printf("I %s %lld\\n", n, (long long)(intptr_t)v); }',
			'static void vp_skip(const char *n, const char *v) { (void)n; (void)v; }',
			'int main(void) {',
		]
		for hl in helpers {
			src.writeln(hl)
			line_num++
		}
		for ci, cname in unknown_consts {
			if !keep_const[ci] {
				continue
			}
			line_to_const[line_num] = ci
			src.writeln('  if (__builtin_constant_p(${cname})) _Generic((${cname}), float: vp_f, double: vp_f, long double: vp_f, unsigned long: vp_u, unsigned long long: vp_u, void *: vp_p, const void *: vp_p, char *: vp_skip, const char *: vp_skip, default: vp_i)("${cname}", (${cname}));')
			line_num++
		}
		for si, sp in struct_specs {
			if !keep_struct[si] {
				continue
			}
			line_to_struct[line_num] = si
			src.writeln('  printf("S ${sp.v_name} %zu %zu ${sp.c_type}\\n", sizeof(${sp.c_type}), _Alignof(${sp.c_type}));')
			line_num++
			for fi, fname in sp.fields {
				if !keep_field[si][fi] {
					continue
				}
				line_to_field_s[line_num] = si
				line_to_field_f[line_num] = fi
				src.writeln('  printf("O ${sp.v_name} ${fname} %zu\\n", offsetof(${sp.c_type}, ${fname}));')
				line_num++
			}
		}
		src.writeln('  return 0;')
		src.writeln('}')

		os.write_file(probe_c, src.str()) or { return res }
		mut cc_args := [cc, '-std=c11', '-w']
		if cc_allow_int_conv {
			cc_args << '-Wno-error=int-conversion'
			cc_args << '-Wno-int-conversion'
		}
		if cc_err_limit_flag.len > 0 {
			cc_args << cc_err_limit_flag
		}
		if target.os == 'macos' {
			if target.arch == 'amd64' {
				cc_args << '-arch'
				cc_args << 'x86_64'
			} else if target.arch == 'arm64' {
				cc_args << '-arch'
				cc_args << 'arm64'
			}
		}
		cc_args << probe_c
		cc_args << '-o'
		cc_args << probe_bin
		comp := os.exec(cc_args)
		if comp.exit_code == 0 {
			compiled = true
			break
		}
		bad_lines := parse_cc_error_lines(comp.output, probe_c)
		if bad_lines.len == 0 {
			break
		}
		mut dropped_any := false
		for bl, _ in bad_lines {
			if hi := line_to_hdr[bl] {
				keep_header[hi] = false
				dropped_any = true
			}
			if ci := line_to_const[bl] {
				keep_const[ci] = false
				dropped_any = true
			}
			if si := line_to_struct[bl] {
				keep_struct[si] = false
				dropped_any = true
			}
			if si := line_to_field_s[bl] {
				fi := line_to_field_f[bl]
				keep_field[si][fi] = false
				dropped_any = true
			}
		}
		if !dropped_any {
			break
		}
	}

	if !compiled {
		return res
	}
	run := os.exec([probe_bin])
	if run.exit_code != 0 {
		return res
	}

	mut struct_map := map[string]ssa.NativeCStructLayout{}
	for line in run.output.split_into_lines() {
		parts := line.split(' ')
		if parts.len < 3 {
			continue
		}
		match parts[0] {
			'I' {
				res.constants[parts[1]] = ssa.NativeCConstant{
					value:    parts[2]
					is_float: false
				}
			}
			'F' {
				res.constants[parts[1]] = ssa.NativeCConstant{
					value:    parts[2]
					is_float: true
				}
			}
			'S' {
				if parts.len >= 5 {
					v_name := parts[1]
					sz := parts[2].int()
					al := parts[3].int()
					ct := parts[4..].join(' ')
					struct_map[v_name] = ssa.NativeCStructLayout{
						size:    sz
						align:   al
						offsets: map[string]int{}
						c_type:  ct
					}
				}
			}
			'O' {
				if parts.len >= 4 {
					v_name := parts[1]
					fname := parts[2]
					off := parts[3].int()
					if mut layout := struct_map[v_name] {
						mut offs := layout.offsets.clone()
						offs[fname] = off
						struct_map[v_name] = ssa.NativeCStructLayout{
							size:    layout.size
							align:   layout.align
							offsets: offs
							c_type:  layout.c_type
						}
					}
				}
			}
			else {}
		}
	}
	res.structs = struct_map.clone()
	return res
}
