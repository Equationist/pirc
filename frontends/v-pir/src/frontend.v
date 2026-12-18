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

struct PirTargetInfo {
	triple        string
	arch          string
	os            string
	abi           string
	obj_format    string
	pal           string
	rt_pal        string
	rt_arch       string
	ptr_bytes     int
	is_big_endian bool
}

struct FrontendOptions {
	input_path  string
	vroot       string
	target_info PirTargetInfo
	defines     []string
	search_dirs []string
	no_builtin  bool
	enable_glob bool
	run_ssa_opt bool
}

struct FrontendResult {
	ast    &flat.FlatAst
	module &ssa.Module
}

// query_pirc_target_info queries `pirc [--target=...] --print-target-info` for
// authoritative target metadata (triple, arch, os, abi, pal, rt_pal, ptr_bytes, endian).
fn query_pirc_target_info(pirc_path string, requested_target string) !PirTargetInfo {
	mut args := [pirc_path]
	if requested_target.len > 0 {
		args << '--target=${requested_target}'
	}
	args << '--print-target-info'
	res := os.exec(args)
	if res.exit_code != 0 {
		msg := res.output.trim_space()
		if msg.len > 0 {
			return error('v-pir: ${msg}')
		}
		return error('v-pir: `${pirc_path} --print-target-info` failed with exit code ${res.exit_code}')
	}

	mut triple := ''
	mut arch := ''
	mut os_name := ''
	mut abi := ''
	mut obj_format := ''
	mut pal := ''
	mut rt_pal := ''
	mut rt_arch := ''
	mut ptr_bytes := 0
	mut endian := ''

	for raw_line in res.output.split_into_lines() {
		line := raw_line.trim_space()
		eq := line.index('=') or { continue }
		key := line[..eq].trim_space()
		val := line[eq + 1..].trim_space()
		match key {
			'triple' { triple = val }
			'arch' { arch = val }
			'os' { os_name = val }
			'abi' { abi = val }
			'obj_format' { obj_format = val }
			'pal' { pal = val }
			'rt_pal' { rt_pal = val }
			'rt_arch' { rt_arch = val }
			'ptr_bytes' { ptr_bytes = val.int() }
			'endian' { endian = val }
			else {}
		}
	}

	if triple.len == 0 || arch.len == 0 || os_name.len == 0 || ptr_bytes <= 0
		|| endian !in ['little', 'big'] {
		return error('v-pir: malformed `--print-target-info` output from `${pirc_path}`')
	}

	return PirTargetInfo{
		triple:        triple
		arch:          arch
		os:            os_name
		abi:           abi
		obj_format:    obj_format
		pal:           pal
		rt_pal:        rt_pal
		rt_arch:       rt_arch
		ptr_bytes:     ptr_bytes
		is_big_endian: endian == 'big'
	}
}

// pir_target_info_to_v_target maps authoritative pirc target metadata to V's pref.Target.
fn pir_target_info_to_v_target(tinfo PirTargetInfo) !pref.Target {
	if tinfo.ptr_bytes != 4 && tinfo.ptr_bytes != 8 {
		return error('v-pir: V frontend requires a 32-bit or 64-bit target (got `${tinfo.triple}`: ${tinfo.ptr_bytes}-byte pointers)')
	}
	v_arch := match tinfo.arch {
		'x86_64' { 'amd64' }
		'aarch64' { 'arm64' }
		'i386' { 'x86' }
		'riscv64' { 'riscv64' }
		'riscv32', 'riscv32ec' { 'riscv32' }
		'armv4t', 'armv5te', 'armv6', 'armv7', 'thumbv6m', 'thumbv7m', 'thumbv7em',
		'thumbv8m.base', 'thumbv8m.main' { 'arm32' }
		'powerpc64le' { 'ppc64le' }
		'powerpc64' { 'ppc64' }
		'powerpc' { 'ppc' }
		's390x' { 's390x' }
		'loongarch64' { 'loongarch64' }
		'sparc64' { 'sparc64' }
		'wasm32' { 'wasm32' }
		else {
			if tinfo.ptr_bytes >= 8 {
				if tinfo.is_big_endian { 'ppc64' } else { 'riscv64' }
			} else {
				if tinfo.is_big_endian { 'ppc' } else { 'riscv32' }
			}
		}
	}

	v_os := match tinfo.os {
		'macos' { 'macos' }
		'linux' { 'linux' }
		'windows' { 'windows' }
		'freebsd' { 'freebsd' }
		'openbsd' { 'openbsd' }
		'netbsd' { 'netbsd' }
		'dragonfly' { 'dragonfly' }
		'wasi', 'baremetal', 'uefi', 'unknown' {
			if v_arch == 'wasm32' { 'wasm32_emscripten' } else { 'linux' }
		}
		else {
			if v_arch == 'wasm32' { 'wasm32_emscripten' } else { 'linux' }
		}
	}

	return pref.target_from(v_os, v_arch) or {
		return error('v-pir: unsupported target mapping for `${tinfo.triple}` (os=${tinfo.os}, arch=${tinfo.arch}): ${err}')
	}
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
	tinfo := opts.target_info
	v_target := pir_target_info_to_v_target(tinfo)!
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
		ptr_size:      tinfo.ptr_bytes
		endian_little: !tinfo.is_big_endian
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
		ast:    a
		module: m
	}
}
