// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT

module main

import os

fn default_host_triple() string {
	$if macos {
		$if arm64 {
			return 'aarch64-apple-darwin'
		} $else {
			return 'x86_64-apple-darwin'
		}
	} $else $if linux {
		$if arm64 {
			return 'aarch64-unknown-linux-gnu'
		} $else {
			return 'x86_64-unknown-linux-gnu'
		}
	} $else $if freebsd {
		return 'x86_64-unknown-freebsd'
	} $else $if openbsd {
		return 'x86_64-unknown-openbsd'
	} $else {
		return 'x86_64-unknown-linux-gnu'
	}
}

fn print_usage() {
	eprintln('Usage: v-pir [options] <source.v | dir>')
	eprintln('Options:')
	eprintln('  --emit-pir            Emit PIR v1.0.0 HIR text (to stdout or -o <file>)')
	eprintln('  --dump-ssa            Dump upstream V SSA IR to stderr')
	eprintln('  --verify-hir          Run pirc --verify-hir on emitted PIR')
	eprintln('  --interp              Execute via pirc --interp (where supported)')
	eprintln('  -S, --emit-asm        Emit target assembly via pirc')
	eprintln('  -c                    Emit native object file (.o) via pirc')
	eprintln('  -O0 | -O1 | -O2 | -O3 pirc optimization level (default: -O0)')
	eprintln('  -prod                 Enable V SSA optimizer + pirc -O2')
	eprintln('  --target=<triple>     PIR target triple (default: ${default_host_triple()})')
	eprintln('  --vroot=<dir>         Override upstream V root directory (or \$VROOT)')
	eprintln('  --pirc=<path>         Override pirc binary path (or \$PIRC)')
	eprintln('  --no-builtin          Skip loading vlib/builtin (minimal freestanding mode)')
	eprintln('  -enable-globals       Allow V __global variables')
	eprintln('  -d <sym>, --define=<sym>  Define V compile-time flag')
	eprintln('  -p <dir>, --path=<dir>    Add module search directory')
	eprintln('  -g, --debug           Emit structured PIR debug info (.dbg_*, .loc)')
	eprintln('  -o, --output <path>   Output file path')
	eprintln('  -l<lib>               Extra link library')
	eprintln('  -h, --help            Show this help')
}

fn run_cmd(args []string) int {
	res := os.exec(args)
	if res.output.len > 0 {
		if res.exit_code != 0 {
			eprint(res.output)
		} else {
			print(res.output)
		}
	}
	return res.exit_code
}

fn main() {
	mut emit_pir := false
	mut dump_ssa_ir := false
	mut verify_hir := false
	mut interp_mode := false
	mut emit_asm := false
	mut compile_obj := false
	mut debug_info := false
	mut no_builtin := false
	mut enable_globals := false
	mut run_ssa_opt := false
	mut opt_level := '-O0'
	mut opt_explicit := false
	mut target := default_host_triple()
	mut vroot_override := os.getenv('VROOT')
	mut pirc_path := os.getenv('PIRC')
	mut out_path := ''
	mut input_path := ''
	mut defines := []string{}
	mut search_dirs := []string{}
	mut extra_libs := []string{}

	args := os.args[1..]
	mut i := 0
	for i < args.len {
		a := args[i]
		if a == '-h' || a == '--help' {
			print_usage()
			exit(0)
		} else if a == '--emit-pir' {
			emit_pir = true
		} else if a == '--dump-ssa' {
			dump_ssa_ir = true
		} else if a == '--verify-hir' {
			verify_hir = true
		} else if a == '--interp' {
			interp_mode = true
		} else if a == '-S' || a == '--emit-asm' {
			emit_asm = true
		} else if a == '-c' {
			compile_obj = true
		} else if a == '-g' || a == '--debug' {
			debug_info = true
		} else if a == '--no-builtin' {
			no_builtin = true
		} else if a == '-enable-globals' || a == '--enable-globals' {
			enable_globals = true
		} else if a == '-prod' || a == '--prod' {
			run_ssa_opt = true
			if !opt_explicit {
				opt_level = '-O2'
			}
		} else if a in ['-O0', '-O1', '-O2', '-O3'] {
			opt_level = a
			opt_explicit = true
		} else if a.starts_with('--target=') {
			target = a[9..]
		} else if a.starts_with('--vroot=') {
			vroot_override = a[8..]
		} else if a.starts_with('--pirc=') {
			pirc_path = a[7..]
		} else if a == '-d' {
			i++
			if i < args.len {
				defines << args[i]
			}
		} else if a.starts_with('--define=') {
			defines << a[9..]
		} else if a.starts_with('-d=') {
			defines << a[3..]
		} else if a == '-p' {
			i++
			if i < args.len {
				search_dirs << args[i]
			}
		} else if a.starts_with('--path=') {
			search_dirs << a[7..]
		} else if a == '-o' || a == '--output' {
			i++
			if i < args.len {
				out_path = args[i]
			}
		} else if a.starts_with('-l') {
			extra_libs << a
		} else if a.starts_with('-') {
			eprintln('v-pir: unknown option `${a}`')
			exit(1)
		} else {
			input_path = a
		}
		i++
	}

	if input_path.len == 0 {
		print_usage()
		exit(1)
	}

	exe_path := os.real_path(os.executable())
	exe_dir := os.dir(exe_path)
	frontend_dir := os.dir(exe_dir)
	repo_root := os.dir(os.dir(frontend_dir))

	if pirc_path.len == 0 {
		pirc_path = os.join_path(repo_root, 'build', 'pirc')
	}
	vroot := if vroot_override.len > 0 {
		vroot_override
	} else {
		os.join_path(frontend_dir, 'build', 'upstream', 'v')
	}

	fe := run_v_frontend(FrontendOptions{
		input_path:  input_path
		vroot:       vroot
		target:      target
		defines:     defines
		search_dirs: search_dirs
		no_builtin:  no_builtin
		enable_glob: enable_globals
		run_ssa_opt: run_ssa_opt
	}) or {
		eprintln(err.msg())
		exit(1)
	}

	if dump_ssa_ir {
		eprint(dump_ssa(fe.module))
	}

	mut cg := PirCodegen.new(fe.module, fe.ast, target, fe.ptr_bytes, debug_info)
	pir_text := cg.emit_module() or {
		eprintln(err.msg())
		exit(1)
	}

	if emit_pir {
		if out_path.len > 0 {
			os.write_file(out_path, pir_text) or {
				eprintln('v-pir: failed writing `${out_path}`: ${err}')
				exit(1)
			}
		} else {
			print(pir_text)
		}
		exit(0)
	}

	tmp_dir := os.join_path(frontend_dir, 'build', 'rt_cache')
	os.mkdir_all(tmp_dir) or {}
	trimmed_in := input_path.trim_right('/\\')
	raw_name := if trimmed_in.len == 0 || trimmed_in == '.' {
		os.file_name(os.real_path(input_path))
	} else {
		os.file_name(trimmed_in)
	}
	base_stem := if os.is_dir(input_path) { raw_name } else { raw_name.all_before_last('.') }
	base_name := if base_stem.len > 0 { base_stem } else { 'out' }
	pir_file := os.join_path(tmp_dir, '${base_name}_${os.getpid()}.pir')
	os.write_file(pir_file, pir_text) or {
		eprintln('v-pir: failed writing temp PIR `${pir_file}`: ${err}')
		exit(1)
	}

	if verify_hir {
		rc := run_cmd([pirc_path, '--verify-hir', pir_file])
		os.rm(pir_file) or {}
		exit(rc)
	}

	if emit_asm {
		asm_out := if out_path.len > 0 { out_path } else { '${base_name}.s' }
		rc := run_cmd([pirc_path, '--target=${target}', opt_level, '-S', pir_file, '-o', asm_out])
		os.rm(pir_file) or {}
		exit(rc)
	}

	if compile_obj {
		obj_out := if out_path.len > 0 { out_path } else { '${base_name}.o' }
		rc := run_cmd([pirc_path, '--target=${target}', opt_level, '-c', pir_file, '-o', obj_out])
		os.rm(pir_file) or {}
		exit(rc)
	}

	if interp_mode {
		rc := run_cmd([pirc_path, '--interp', opt_level, pir_file])
		os.rm(pir_file) or {}
		exit(rc)
	}

	// Compile PIR -> native object file -> link executable with system C linker.
	obj_file := os.join_path(tmp_dir, '${base_name}_${os.getpid()}.o')
	rc1 := run_cmd([pirc_path, '--target=${target}', opt_level, '-c', pir_file, '-o', obj_file])
	os.rm(pir_file) or {}
	if rc1 != 0 {
		exit(rc1)
	}

	cc := os.getenv_opt('CC') or { 'cc' }
	bin_out := if out_path.len > 0 { out_path } else { base_name }

	// Compile and atomically cache runtime/pir_rt.c (provides i128 div/rem helpers, etc.).
	mut rt_obj := ''
	pir_rt_c := os.join_path(repo_root, 'runtime', 'pir_rt.c')
	if os.is_file(pir_rt_c) {
		target_tag := sanitize_pir_label(target)
		cand_obj := os.join_path(tmp_dir, 'pir_rt_${target_tag}.o')
		mut need_rt := !os.is_file(cand_obj)
		if !need_rt {
			if os.file_last_mod_unix(pir_rt_c) > os.file_last_mod_unix(cand_obj) {
				need_rt = true
			}
		}
		if need_rt {
			rt_tmp := os.join_path(tmp_dir, 'pir_rt_${target_tag}_${os.getpid()}.o.tmp')
			mut rt_cc_args := [cc, '-std=c99', '-D_XOPEN_SOURCE=700', '-O2']
			if target.starts_with('x86_64-apple-darwin') {
				rt_cc_args << '-arch'
				rt_cc_args << 'x86_64'
			} else if target.starts_with('aarch64-apple-darwin') {
				rt_cc_args << '-arch'
				rt_cc_args << 'arm64'
			}
			rt_cc_args << ['-c', pir_rt_c, '-o', rt_tmp]
			rc_rt := run_cmd(rt_cc_args)
			if rc_rt != 0 {
				os.rm(rt_tmp) or {}
				os.rm(obj_file) or {}
				exit(rc_rt)
			}
			os.mv(rt_tmp, cand_obj) or {
				os.rm(rt_tmp) or {}
				if !os.is_file(cand_obj) {
					eprintln('v-pir: failed caching runtime object `${cand_obj}`: ${err}')
					os.rm(obj_file) or {}
					exit(1)
				}
			}
		}
		rt_obj = cand_obj
	}

	mut link_args := [cc]
	if target.starts_with('x86_64-apple-darwin') {
		link_args << '-arch'
		link_args << 'x86_64'
	} else if target.starts_with('aarch64-apple-darwin') {
		link_args << '-arch'
		link_args << 'arm64'
	}
	link_args << obj_file
	if rt_obj.len > 0 {
		link_args << rt_obj
	}
	link_args << '-lm'
	link_args << '-lpthread'
	for lib in extra_libs {
		link_args << lib
	}
	link_args << '-o'
	link_args << bin_out

	rc2 := run_cmd(link_args)
	os.rm(obj_file) or {}
	exit(rc2)
}
