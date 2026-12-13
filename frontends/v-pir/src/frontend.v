// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT

module main

import os
import v.flat
import v.markused
import v.parser
import v.pref
import v.ssa
import v.ssa.optimize
import v.transform
import v.types

struct FrontendOptions {
	input_path  string
	vroot       string
	target      string
	defines     []string
	search_dirs []string
	no_builtin  bool
	enable_glob bool
	run_ssa_opt bool
}

struct FrontendResult {
	ast       &flat.FlatAst
	module    &ssa.Module
	ptr_bytes int
}

// target_triple_to_v_target maps a pirc target triple (e.g. aarch64-apple-darwin,
// x86_64-unknown-linux-gnu, riscv64-unknown-linux-gnu) to V's pref.Target.
fn target_triple_to_v_target(triple string) (pref.Target, int) {
	t := triple.to_lower()
	mut v_os := 'linux'
	if t.contains('darwin') || t.contains('macos') {
		v_os = 'macos'
	} else if t.contains('windows') || t.contains('msvc') || t.contains('mingw') {
		v_os = 'windows'
	} else if t.contains('freebsd') {
		v_os = 'freebsd'
	} else if t.contains('openbsd') {
		v_os = 'openbsd'
	} else if t.contains('netbsd') {
		v_os = 'netbsd'
	} else if t.contains('dragonfly') {
		v_os = 'dragonfly'
	} else if t.starts_with('wasm32') {
		v_os = 'wasm32_emscripten'
	}

	mut v_arch := 'arm64'
	mut ptr_bytes := 8
	if t.starts_with('x86_64') || t.starts_with('amd64') {
		v_arch = 'amd64'
	} else if t.starts_with('aarch64') || t.starts_with('arm64') {
		v_arch = 'arm64'
	} else if t.starts_with('riscv64') {
		v_arch = 'riscv64'
	} else if t.starts_with('riscv32') {
		v_arch = 'riscv32'
		ptr_bytes = 4
	} else if t.starts_with('i386') || t.starts_with('i686') || t.starts_with('x86-') {
		v_arch = 'x86'
		ptr_bytes = 4
	} else if t.starts_with('armv7') || t.starts_with('arm-') || t.starts_with('thumb') {
		v_arch = 'arm32'
		ptr_bytes = 4
	} else if t.starts_with('powerpc64le') || t.starts_with('ppc64le') {
		v_arch = 'ppc64le'
	} else if t.starts_with('powerpc64') || t.starts_with('ppc64') {
		v_arch = 'ppc64'
	} else if t.starts_with('powerpc') || t.starts_with('ppc') {
		v_arch = 'ppc'
		ptr_bytes = 4
	} else if t.starts_with('s390x') {
		v_arch = 's390x'
	} else if t.starts_with('loongarch64') {
		v_arch = 'loongarch64'
	} else if t.starts_with('sparc64') {
		v_arch = 'sparc64'
	} else if t.starts_with('wasm32') {
		v_arch = 'wasm32'
		ptr_bytes = 4
	} else if t.starts_with('mips64') {
		v_arch = 'riscv64'
	} else if t.starts_with('mips') || t.starts_with('sparc') || t.starts_with('m68k')
		|| t.starts_with('xtensa') {
		v_arch = 'riscv32'
		ptr_bytes = 4
	} else if t.starts_with('avr') || t.starts_with('msp430') || t.starts_with('pic')
		|| t.starts_with('i8051') {
		v_arch = 'riscv32'
		ptr_bytes = 2
	}

	vt := pref.target_from(v_os, v_arch) or { pref.host_target() }
	if ptr_bytes != 2 {
		ptr_bytes = vt.pointer_bits / 8
	}
	return vt, ptr_bytes
}

// dir_has_v_sources checks whether a directory contains at least one non-test .v file.
fn dir_has_v_sources(dir string) bool {
	if !os.is_dir(dir) {
		return false
	}
	entries := os.ls(dir) or { return false }
	for e in entries {
		if e.ends_with('.v') && !e.ends_with('_test.v') {
			return true
		}
	}
	return false
}

// resolve_module_dir locates a V module directory by import path (e.g. "math", "strings",
// "encoding.hex", or local submodule relative to project root / search_dirs).
fn resolve_module_dir(mod_name string, project_root string, vroot string, search_dirs []string) ?string {
	rel := mod_name.replace('.', os.path_separator)
	mut candidates := []string{}
	for sd in search_dirs {
		candidates << os.join_path(sd, rel)
	}
	candidates << os.join_path(project_root, rel)
	candidates << os.join_path(project_root, 'modules', rel)
	candidates << os.join_path(vroot, 'vlib', rel)
	for cand in candidates {
		if dir_has_v_sources(cand) {
			return cand
		}
	}
	return none
}

// run_v_frontend executes the unmodified upstream V 0.5.3 frontend pipeline
// (parser -> recursive imports -> TypeChecker -> transform -> markused -> ssa.build_with_options)
// and returns the resulting FlatAst and ssa.Module.
fn run_v_frontend(opts FrontendOptions) !FrontendResult {
	v_target, ptr_bytes := target_triple_to_v_target(opts.target)
	mut prefs := pref.new_preferences()
	prefs.vroot = opts.vroot
	prefs.target = v_target
	// Use the native SSA backend flavor matching the target arch so V's parser/builtin
	// file selection selects native-compatible `.v`/`.c.v` files.
	prefs.backend = if v_target.arch == 'amd64' { 'amd64' } else { 'arm64' }
	prefs.no_parallel = true
	prefs.enable_globals = opts.enable_glob
	for d in opts.defines {
		prefs.user_defines << d
	}

	abs_input := os.real_path(opts.input_path)
	mut user_files := []string{}
	mut project_root := ''
	if os.is_dir(abs_input) {
		project_root = abs_input
		user_files = pref.get_v_files_from_dir_for_backend_target(abs_input, prefs.user_defines,
			prefs.backend, prefs.target)
		if user_files.len == 0 {
			return error('v-pir: no .v source files found in directory `${opts.input_path}`')
		}
	} else {
		if !os.exists(abs_input) {
			return error('v-pir: input file not found: `${opts.input_path}`')
		}
		project_root = os.dir(abs_input)
		user_files = [abs_input]
	}

	is_test_input := user_files.any(pref.is_test_file_for_backend(it, prefs.backend))
	if is_test_input {
		prefs.is_test = true
		if 'test' !in prefs.user_defines {
			prefs.user_defines << 'test'
		}
	}

	mut p := parser.Parser.new(prefs)
	mut parsed_modules := map[string]bool{}

	// 1. Parse vlib/builtin first, with `v3_backend` define active during builtin parse,
	// matching upstream vlib/v/driver/driver.v.
	if !opts.no_builtin {
		builtin_dir := os.join_path(prefs.vroot, 'vlib', 'builtin')
		if os.is_dir(builtin_dir) {
			builtin_files := pref.get_v_files_from_dir_for_backend_target(builtin_dir,
				prefs.user_defines, prefs.backend, prefs.target)
			had_v3 := 'v3_backend' in prefs.user_defines
			if !had_v3 {
				prefs.user_defines << 'v3_backend'
			}
			for bf in builtin_files {
				p.parse_into(bf)
			}
			if !had_v3 {
				prefs.user_defines = prefs.user_defines.filter(it != 'v3_backend')
			}
			parsed_modules['builtin'] = true
		}
	}

	// Mark start of user code in the FlatAst.
	p.a.user_code_start = p.a.nodes.len

	// 2. Parse user source file(s) BEFORE builtin/closure so user files without an explicit
	// `module main` declaration do not inherit `module closure` (matching upstream driver.v).
	for uf in user_files {
		p.parse_into(uf)
	}

	// Parse vlib/builtin/closure after user files so closure runtime helpers are always available.
	if !opts.no_builtin {
		closure_dir := os.join_path(prefs.vroot, 'vlib', 'builtin', 'closure')
		if os.is_dir(closure_dir) {
			closure_files := pref.get_v_files_from_dir_for_backend_target(closure_dir,
				prefs.user_defines, prefs.backend, prefs.target)
			for cf in closure_files {
				p.parse_into(cf)
			}
			parsed_modules['builtin.closure'] = true
			parsed_modules['closure'] = true
		}
	}

	// 3. Iteratively resolve `import` declarations across parsed AST nodes,
	// canonicalizing nested submodule `module_decl` names (e.g. `internal` -> `math.internal`).
	mut scanned_idx := 0
	for {
		mut parsed_any := false
		for scanned_idx < p.a.nodes.len {
			node := p.a.nodes[scanned_idx]
			scanned_idx++
			if node.kind != .import_decl {
				continue
			}
			mod_name := node.value
			if mod_name.len == 0 || mod_name in parsed_modules {
				continue
			}
			if mod_dir := resolve_module_dir(mod_name, project_root, prefs.vroot, opts.search_dirs) {
				parsed_modules[mod_name] = true
				mod_files := pref.get_v_files_from_dir_for_backend_target(mod_dir,
					prefs.user_defines, prefs.backend, prefs.target)
				start_node := p.a.nodes.len
				for mf in mod_files {
					p.parse_into(mf)
				}
				if mod_name.contains('.') {
					for ni in start_node .. p.a.nodes.len {
						if p.a.nodes[ni].kind == .module_decl {
							p.a.nodes[ni].value = mod_name
						}
					}
				}
				if mod_files.len > 0 {
					parsed_any = true
				}
			}
		}
		if !parsed_any {
			break
		}
	}

	mut a := p.a
	a.guard_exhaustive_match = true
	mut parse_errs := []string{}
	for diag in p.diagnostics {
		if diag.severity == 'error:' || diag.severity == 'error' {
			parse_errs << diag.str()
		}
	}
	if parse_errs.len > 0 {
		return error('v-pir: parse error(s):\n' + parse_errs.join('\n'))
	}

	// 4. Semantic type checking & interface index preparation.
	mut tc := types.TypeChecker.new(a)
	tc.compiler_vroot = prefs.vroot
	tc.enable_globals = prefs.enable_globals
	tc.is_test = is_test_input
	tc.collect(a)
	tc.prepare_interface_query_indexes()
	_ = tc.check_semantics_opt(false)
	mut check_errs := []string{}
	for err in tc.errors {
		if err.severity !in ['warning', 'warning:', 'notice', 'notice:'] {
			check_errs << err.str()
		}
	}
	if check_errs.len > 0 {
		return error('v-pir: type check error(s):\n' + check_errs.join('\n'))
	}
	// 5. Mark reachable declarations, run AST transformation, annotate transformed calls,
	//    and monomorphize generics (matching upstream vlib/v/driver/driver.v stage order).
	mut used_fns := map[string]bool{}
	if !opts.no_builtin {
		if is_test_input {
			used_fns, _ = markused.mark_used_for_native_tests_with_generic_usage(a, &tc,
				user_files)
		} else {
			used_fns, _ = markused.mark_used_with_generic_usage_full_runtime(a, &tc)
		}
	}
	pre_transform_node_count := a.nodes.len
	augmented_used := transform.transform_with_used(mut a, &tc, used_fns)
	if !opts.no_builtin {
		for k, v in augmented_used {
			if v {
				used_fns[k] = true
			}
		}
		tc.annotate_types_with_used_missing_calls(used_fns, pre_transform_node_count)
	} else {
		tc.annotate_types()
	}
	mono_used, mono_errs := transform.monomorphize_with_used_checked_config(mut a, &tc,
		used_fns, false)
	if mono_errs.len > 0 {
		return error('v-pir: generic monomorphization error(s):\n' + mono_errs.join('\n'))
	}
	if !opts.no_builtin {
		for k, v in mono_used {
			if v {
				used_fns[k] = true
			}
		}
	}

	// 6. Probe any unknown C constants and C struct layouts from system headers, then build SSA.
	target_data := ssa.TargetData{
		ptr_size:      ptr_bytes
		endian_little: v_target.endian != 'big'
		os:            v_target.os
		arch:          v_target.arch
	}
	c_probes := if !opts.no_builtin {
		probe_c_constants_and_structs(a, prefs.vroot, prefs.target, target_data)
	} else {
		CProbeResult{
			constants: map[string]ssa.NativeCConstant{}
			structs:   map[string]ssa.NativeCStructLayout{}
		}
	}
	mut m := ssa.build_with_options(a, used_fns, &tc, ssa.BuildOptions{
		track_uses:        opts.run_ssa_opt
		exact_used_fns:    !opts.no_builtin
		test_files:        if is_test_input { user_files } else { []string{} }
		thread_stack_size: v_target.default_thread_stack_size()
		c_constants:       c_probes.constants
		c_struct_layouts:  c_probes.structs
		target:            target_data
	})
	if m.errors.len > 0 {
		return error('v-pir: SSA build error(s):\n' + m.errors.join('\n'))
	}

	// 7. Optional upstream V SSA optimization pass (-prod).
	if opts.run_ssa_opt {
		optimize.optimize(mut m)
	}

	return FrontendResult{
		ast:       a
		module:    m
		ptr_bytes: ptr_bytes
	}
}
