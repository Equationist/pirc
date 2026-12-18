// Copyright (c) 2026 Ummon Karpe
// SPDX-License-Identifier: MIT

module main

import math
import os
import strings
import v.flat
import v.ssa
import v.token

// PirCodegen lowers a v.ssa.Module into verified PIR v1.0.0 HIR text.
struct PirCodegen {
mut:
	m             &ssa.Module   = unsafe { nil }
	ast           &flat.FlatAst = unsafe { nil }
	target        string
	ptr_bytes     int = 8
	is_big_endian bool
	debug         bool

	types PirTypeRegistry

	// Function symbol resolution
	fn_pir_sym         map[int]string // fid -> raw PIR symbol name (without @)
	fn_is_extern       map[int]bool   // fid -> emitted as extern func
	fn_has_c_int_r     map[int]bool   // fid -> extern returns C i32 (v.ssa sees i64)
	fn_var_fixed       map[int]int    // fid -> fixed param count if variadic, else -1
	defined_syms       map[string]bool
	user_main_bare_fns map[string]bool // bare user fn names in `module main` (not exported)
	main_mod_fids      map[int]bool    // defined Function IDs belonging to `module main`
	extern_decls       map[string]string // raw sym -> PIR extern decl line
	extern_order   []string
	need_calloc       bool
	need_fmod         bool
	need_fmodf        bool
	need_poll_helpers map[string]bool
	need_zero_buf     int // max byte size needed for @__vpir_zero

	// Globals
	global_pir_sym map[string]string // ssa global name -> raw PIR symbol name
	global_decls   []string

	// String literals
	cstr_syms  map[string]string // raw text -> raw PIR sym (.vcstr_N)
	vstr_syms  map[string]string // "tid:text" -> raw PIR sym (.vstr_N)
	str_decls  []string
	next_str   int

	// Debug files, structured debug metadata & function declaration positions
	dbg_files      map[int]int // token file id -> PIR file id
	dbg_file_paths []string
	fn_decl_pos    map[string]token.Pos
	dbg_base_map   map[string]string // key -> '!dt_...'
	dbg_base_decls []string
	dbg_ft_map     map[string]string // key -> '!dft_N'
	dbg_ft_decls   []string
	dbg_proc_decls []string
	dbg_var_decls  []string
	next_dbg_ft    int
	next_dbg_proc  int
	next_dbg_var   int
	cur_dbg_scope  string
	cur_dbg_file   int
	cur_dbg_line   int

	// Per-function codegen state
	cur_fid        int
	cur_ret_tid    ssa.TypeID
	cur_has_retbuf bool
	cur_blk_id     int
	tmp_counter    int
	sel_counter    int
	last_loc_key   string
	assigned_vals  map[int]bool     // ValueIDs modified by .assign -> entry alloca slot
	hoisted_alloc  map[int]int      // ValueID -> byte size for hoisted fixed allocas
	phi_by_block   map[int][]int    // BlockID -> list of phi ValueIDs in that block
	reachable_blks map[int]bool     // Reachable BlockIDs in current function
	val_pir_type   map[int]string   // ValueID -> actual PIR scalar type emitted ('i8','i32','i64','f32','f64','ptr')
	fn_body        PirWriter
}

fn PirCodegen.new(m &ssa.Module, ast &flat.FlatAst, target string, ptr_bytes int, is_big_endian bool, debug bool) PirCodegen {
	return PirCodegen{
		m:             m
		ast:           ast
		target:        target
		ptr_bytes:     ptr_bytes
		is_big_endian: is_big_endian
		debug:         debug
		types:          PirTypeRegistry.new(m, ptr_bytes)
		fn_pir_sym:     map[int]string{}
		fn_is_extern:   map[int]bool{}
		fn_has_c_int_r: map[int]bool{}
		fn_var_fixed:   map[int]int{}
		defined_syms:       map[string]bool{}
		user_main_bare_fns: map[string]bool{}
		main_mod_fids:      map[int]bool{}
		extern_decls:       map[string]string{}
		need_poll_helpers: map[string]bool{}
		global_pir_sym:    map[string]string{}
		cstr_syms:      map[string]string{}
		vstr_syms:      map[string]string{}
		dbg_files:      map[int]int{}
		fn_decl_pos:    map[string]token.Pos{}
		dbg_base_map:   map[string]string{}
		dbg_ft_map:     map[string]string{}
		assigned_vals:  map[int]bool{}
		hoisted_alloc:  map[int]int{}
		phi_by_block:   map[int][]int{}
		reachable_blks: map[int]bool{}
		val_pir_type:   map[int]string{}
	}
}

fn (mut g PirCodegen) fresh_tmp() string {
	id := g.tmp_counter
	g.tmp_counter++
	return '%t${id}'
}

fn (g &PirCodegen) val_reg(vid int) string {
	return '%v${vid}'
}

fn (g &PirCodegen) blk_label(bid int) string {
	if bid >= 0 && bid < g.m.blocks.len {
		raw := sanitize_pir_label(g.m.blocks[bid].name)
		return 'b${bid}_${raw}'
	}
	return 'b${bid}'
}

fn (g &PirCodegen) c_libc_sig(sym string) ?CLibcSig {
	return lookup_c_libc_sig(sym, g.types.iptr_type(), g.target.contains('darwin'))
}

// resolve_all_functions determines symbol names, extern status, and ABI overrides
// for every function in the SSA module.
fn (mut g PirCodegen) resolve_all_functions() {
	mut exported_c_syms := map[string]bool{}
	for _, alias in g.m.export_aliases {
		if alias.len > 0 {
			exported_c_syms[alias] = true
		}
	}
	// Pass 1: record all defined (non-extern, non-empty) V functions.
	// Namespace non-exported V functions with `__vfn_` so user functions in
	// `module main` (e.g. `fn write`, `fn close`) never collide with or hijack C libc externs.
	for fid, f in g.m.funcs {
		if !f.is_c_extern && f.blocks.len > 0 {
			sym := if f.name == 'main' {
				'__v_main'
			} else if alias := g.m.export_aliases[f.name] {
				alias
			} else if f.name.len == 0 {
				'__vfn_anon_${fid}'
			} else {
				'__vfn_${f.name}'
			}
			g.fn_pir_sym[fid] = sym
			g.fn_is_extern[fid] = false
			g.fn_has_c_int_r[fid] = false
			g.fn_var_fixed[fid] = -1
			g.defined_syms[sym] = true
		}
	}
	// Pass 2: resolve extern / prototype functions.
	for fid, f in g.m.funcs {
		if fid in g.fn_pir_sym {
			continue
		}
		mut c_name := f.name
		if mapped := g.m.export_c_names[c_name] {
			if mid := g.m.func_index[mapped] {
				if mid_sym := g.fn_pir_sym[mid] {
					g.fn_pir_sym[fid] = mid_sym
					g.fn_is_extern[fid] = false
					g.fn_has_c_int_r[fid] = false
					g.fn_var_fixed[fid] = -1
					continue
				}
			}
		}
		if mapped_sym := g.m.c_extern_symbols[c_name] {
			c_name = mapped_sym
		} else if c_name.starts_with('C.') {
			c_name = c_name[2..]
		}
		if c_name == 'v_native_tls_calloc' {
			c_name = 'calloc'
		} else if c_name == 'v_native_tls_free' {
			c_name = 'free'
		}
		if mapped := g.m.export_c_names[c_name] {
			if mid := g.m.func_index[mapped] {
				if mid_sym := g.fn_pir_sym[mid] {
					g.fn_pir_sym[fid] = mid_sym
					g.fn_is_extern[fid] = false
					g.fn_has_c_int_r[fid] = false
					g.fn_var_fixed[fid] = -1
					continue
				}
			}
		}
		if c_name in exported_c_syms && c_name in g.defined_syms {
			g.fn_pir_sym[fid] = c_name
			g.fn_is_extern[fid] = false
			g.fn_has_c_int_r[fid] = false
			g.fn_var_fixed[fid] = -1
			continue
		}
		g.fn_pir_sym[fid] = c_name
		g.fn_is_extern[fid] = true
		// Check whether v.ssa registered this C int-returning function with i64.
		ret_is_i64 := g.types.is_int(f.typ) && g.types.int_bits(f.typ) == 64
		if csig := g.c_libc_sig(c_name) {
			g.fn_has_c_int_r[fid] = ret_is_i64 && csig.returns_c_int
			if f.is_variadic {
				g.fn_var_fixed[fid] = f.variadic_start
			} else {
				g.fn_var_fixed[fid] = csig.variadic_fixed()
			}
		} else {
			g.fn_has_c_int_r[fid] = false
			g.fn_var_fixed[fid] = if f.is_variadic { f.variadic_start } else { -1 }
		}
	}

	// Pass 3: identify user `module main` functions so upstream v.ssa synthetic
	// runtime helpers (e.g. `v_os_execute_capture_start` calling `b.fn_ids['close']`)
	// resolve to `C.<name>` instead of accidentally calling a user `module main` function.
	if g.ast != unsafe { nil } {
		mut main_fn_names := map[string]bool{}
		mut main_file_ids := map[int]bool{}
		mut cur_mod := 'main'
		for ni, node in g.ast.nodes {
			match node.kind {
				.file {
					cur_mod = 'main'
				}
				.module_decl {
					if node.value.len > 0 {
						cur_mod = node.value
					}
				}
				.fn_decl {
					if cur_mod == 'main' && node.value.len > 0 {
						main_fn_names[node.value] = true
						if node.pos.id > 0 {
							main_file_ids[int(node.pos.id)] = true
						}
						if ni >= g.ast.user_code_start && node.value != 'main'
							&& node.value !in g.m.export_aliases && !node.value.contains('.') {
							g.user_main_bare_fns[node.value] = true
						}
					}
				}
				else {}
			}
		}
		if g.user_main_bare_fns.len > 0 {
			for fid, f in g.m.funcs {
				if f.is_c_extern || f.blocks.len == 0 {
					continue
				}
				if f.name == 'main' || f.name in main_fn_names || f.name.starts_with('main.') {
					g.main_mod_fids[fid] = true
					continue
				}
				mut in_main := false
				for bid in f.blocks {
					if bid < 0 || bid >= g.m.blocks.len {
						continue
					}
					for vid in g.m.blocks[bid].instrs {
						if vid <= 0 || vid >= g.m.values.len
							|| g.m.values[vid].kind != .instruction {
							continue
						}
						ins := g.m.instrs[g.m.values[vid].index]
						if ins.pos.id > 0 && int(ins.pos.id) in main_file_ids {
							in_main = true
							break
						}
					}
					if in_main {
						break
					}
				}
				if in_main {
					g.main_mod_fids[fid] = true
				}
			}
		}
	}
}

// collect_reachable_functions finds all functions reachable from main and exports.
fn (g &PirCodegen) collect_reachable_functions() []int {
	mut roots := []int{}
	mut has_main := false
	for fid, f in g.m.funcs {
		if f.is_c_extern || f.blocks.len == 0 {
			continue
		}
		if f.name == 'main' {
			has_main = true
			roots << fid
		} else if f.name in g.m.export_aliases {
			roots << fid
		} else if f.name in g.m.export_c_names.values() {
			roots << fid
		}
	}
	if !has_main && roots.len == 0 {
		// Library / object compilation without main: keep all defined functions.
		for fid, f in g.m.funcs {
			if !f.is_c_extern && f.blocks.len > 0 {
				roots << fid
			}
		}
	}

	mut reached := map[int]bool{}
	mut worklist := roots.clone()
	for worklist.len > 0 {
		fid := worklist.pop()
		if fid < 0 || fid >= g.m.funcs.len || fid in reached {
			continue
		}
		f := g.m.funcs[fid]
		if f.is_c_extern || f.blocks.len == 0 {
			continue
		}
		reached[fid] = true
		for bid in f.blocks {
			if bid < 0 || bid >= g.m.blocks.len {
				continue
			}
			for vid in g.m.blocks[bid].instrs {
				if vid <= 0 || vid >= g.m.values.len || g.m.values[vid].kind != .instruction {
					continue
				}
				instr := g.m.instrs[g.m.values[vid].index]
				for oi, op_id in instr.operands {
					if !instr.is_value_operand(oi) || op_id <= 0 || op_id >= g.m.values.len {
						continue
					}
					v := g.m.values[op_id]
					if v.kind == .func_ref {
						target_fid := g.resolve_func_ref_in_fn(fid, v)
						if target_fid >= 0 && target_fid !in reached {
							worklist << target_fid
						}
					}
				}
			}
		}
	}

	mut ordered := []int{}
	for fid in 0 .. g.m.funcs.len {
		if fid in reached {
			ordered << fid
		}
	}
	return ordered
}

fn (g &PirCodegen) resolve_func_ref_id(v ssa.Value) int {
	if v.index >= 0 && v.index < g.m.funcs.len {
		f := g.m.funcs[v.index]
		if mapped := g.m.export_c_names[f.name] {
			if mid := g.m.func_index[mapped] {
				return mid
			}
		}
		if f.name.starts_with('C.') {
			if mapped := g.m.export_c_names[f.name[2..]] {
				if mid := g.m.func_index[mapped] {
					return mid
				}
			}
		}
		return v.index
	}
	if mapped := g.m.export_c_names[v.name] {
		if mid := g.m.func_index[mapped] {
			return mid
		}
	}
	if v.name.starts_with('C.') {
		if mapped := g.m.export_c_names[v.name[2..]] {
			if mid := g.m.func_index[mapped] {
				return mid
			}
		}
	}
	if fid := g.m.func_index[v.name] {
		return fid
	}
	return -1
}

fn (g &PirCodegen) resolve_func_ref_in_fn(caller_fid int, v ssa.Value) int {
	fid := g.resolve_func_ref_id(v)
	if fid >= 0 && fid < g.m.funcs.len && g.user_main_bare_fns.len > 0 && caller_fid >= 0
		&& caller_fid !in g.main_mod_fids {
		tf := g.m.funcs[fid]
		if !tf.is_c_extern && tf.blocks.len > 0 && tf.name in g.user_main_bare_fns {
			if c_fid := g.m.func_index['C.${tf.name}'] {
				return c_fid
			}
		}
	}
	return fid
}

// ensure_cstr interns a C NUL-terminated string literal and returns its PIR @symbol.
fn (mut g PirCodegen) ensure_cstr(text string) string {
	if sym := g.cstr_syms[text] {
		return pir_sym(sym)
	}
	sym := '__vcstr_${g.next_str}'
	g.next_str++
	g.cstr_syms[text] = sym
	escaped := escape_pir_string(text)
	g.str_decls << '.rodata ${pir_sym(sym)}, align 1\n    .bytes "${escaped}", 0\n.enddata'
	return pir_sym(sym)
}

// ensure_vstr interns a V `string` struct literal { str, len, is_lit } and returns its PIR @symbol.
fn (mut g PirCodegen) ensure_vstr(tid ssa.TypeID, text string) string {
	key := '${int(tid)}:${text}'
	if sym := g.vstr_syms[key] {
		return pir_sym(sym)
	}
	bytes_sym := g.ensure_cstr(text)
	sym := '__vstr_${g.next_str}'
	g.next_str++
	g.vstr_syms[key] = sym

	total_size := g.m.type_size(tid)
	str_align := valid_pir_align(g.m.type_align(tid))
	len_off := g.m.struct_field_offset(tid, 1)
	t := if int(tid) > 0 && int(tid) < g.m.type_store.types.len {
		g.m.type_store.types[tid]
	} else {
		ssa.Type{}
	}
	mut sb := strings.new_builder(128)
	sb.writeln('.rodata ${pir_sym(sym)}, align ${str_align}')
	sb.writeln('    .ptr ${bytes_sym}')
	mut cur_off := g.ptr_bytes

	if t.fields.len >= 2 && len_off >= cur_off {
		if len_off > cur_off {
			sb.writeln('    .zero ${len_off - cur_off}')
			cur_off = len_off
		}
		len_size := g.m.type_size(t.fields[1])
		if len_size == 8 {
			sb.writeln('    .i64 ${text.len}')
			cur_off += 8
		} else {
			sb.writeln('    .i32 ${text.len}')
			cur_off += 4
		}
	}
	if t.fields.len >= 3 {
		lit_off := g.m.struct_field_offset(tid, 2)
		if lit_off >= cur_off && lit_off < total_size {
			if lit_off > cur_off {
				sb.writeln('    .zero ${lit_off - cur_off}')
				cur_off = lit_off
			}
			lit_size := g.m.type_size(t.fields[2])
			if lit_size == 1 {
				sb.writeln('    .i8 1')
				cur_off += 1
			} else if lit_size == 8 {
				sb.writeln('    .i64 1')
				cur_off += 8
			} else {
				sb.writeln('    .i32 1')
				cur_off += 4
			}
		}
	}
	if total_size > cur_off {
		sb.writeln('    .zero ${total_size - cur_off}')
	}
	sb.write_string('.enddata')
	g.str_decls << sb.str()
	return pir_sym(sym)
}

fn (mut g PirCodegen) ensure_zero_buf(size int) string {
	if size > g.need_zero_buf {
		g.need_zero_buf = size
	}
	return '@__vpir_zero'
}

// collect_and_emit_globals prepares PIR declarations for all globals in m.globals.
fn (mut g PirCodegen) collect_and_emit_globals() {
	// Deduplicate globals by name: prefer non-external and initialized entries.
	mut chosen := map[string]int{}
	for idx, gv in g.m.globals {
		if prev_idx := chosen[gv.name] {
			prev := g.m.globals[prev_idx]
			if prev.linkage == .external && gv.linkage != .external {
				chosen[gv.name] = idx
			} else if prev.initial_data.len == 0 && prev.initial_value == 0
				&& (gv.initial_data.len > 0 || gv.initial_value != 0) {
				chosen[gv.name] = idx
			}
		} else {
			chosen[gv.name] = idx
		}
	}

	mut emitted := map[string]bool{}
	for idx, gv in g.m.globals {
		if chosen[gv.name] != idx {
			continue
		}
		mut sym := gv.name
		if gv.linkage == .external {
			if sym.starts_with('C.') {
				sym = sym[2..]
			}
			// On Darwin, C stderr/stdout symbols are __stderrp/__stdoutp.
			if g.target.contains('darwin') {
				if sym == 'stdout' {
					sym = '__stdoutp'
				} else if sym == 'stderr' {
					sym = '__stderrp'
				} else if sym == 'stdin' {
					sym = '__stdinp'
				}
			}
		}
		g.global_pir_sym[gv.name] = sym
		if sym in emitted {
			continue
		}
		emitted[sym] = true

		mut size := g.m.type_size(gv.typ)
		if size <= 0 {
			size = 8
		}
		align := valid_pir_align(if gv.alignment > 0 { gv.alignment } else { g.m.type_align(gv.typ) })

		if gv.linkage == .external {
			// `C._wyp` is V's generated wyhash 32-byte secret constant read by map hashing
			// (see upstream vlib/v/gen/arm64/gen.v:449).
			if sym == '_wyp' {
				g.global_decls << '.rodata @_wyp, align 8\n    .i64 0x2d358dccaa6c78a5, 0x8bb84b93962eacc9, 0x4b33a62ed433d4a3, 0x4d5a2da51de1aa47\n.enddata'
				continue
			}
			g.global_decls << '.data extern ${pir_sym(sym)}, array(${size}, i8), align ${align}'
			continue
		}

		dir := if gv.is_constant { '.rodata' } else { '.data' }
		if gv.initial_data.len > 0 {
			mut gb := strings.new_builder(128)
			gb.writeln('${dir} ${pir_sym(sym)}, align ${align}')
			gb.writeln('    .bytes "${escape_pir_bytes(gv.initial_data)}"')
			if size > gv.initial_data.len {
				gb.writeln('    .zero ${size - gv.initial_data.len}')
			}
			gb.write_string('.enddata')
			g.global_decls << gb.str()
		} else if gv.initial_value != 0 {
			if !g.types.is_aggregate(gv.typ) && g.types.is_int(gv.typ) {
				ty_str := g.types.pir_scalar(gv.typ)
				val_str := format_int_for_pir(gv.initial_value, ty_str, !g.types.is_unsigned(gv.typ))
				g.global_decls << '${dir} ${pir_sym(sym)}, ${ty_str}, align ${align}\n    .${ty_str} ${val_str}\n.enddata'
			} else {
				mut bytes := []u8{len: if size < 8 { size } else { 8 }}
				if !g.is_big_endian {
					for bi in 0 .. bytes.len {
						bytes[bi] = u8(u64(gv.initial_value) >> (bi * 8))
					}
				} else {
					for bi in 0 .. bytes.len {
						shift := (bytes.len - 1 - bi) * 8
						bytes[bi] = u8(u64(gv.initial_value) >> shift)
					}
				}
				mut gb := strings.new_builder(128)
				gb.writeln('${dir} ${pir_sym(sym)}, align ${align}')
				gb.writeln('    .bytes "${escape_pir_bytes(bytes)}"')
				if size > bytes.len {
					gb.writeln('    .zero ${size - bytes.len}')
				}
				gb.write_string('.enddata')
				g.global_decls << gb.str()
			}
		} else {
			if gv.is_constant {
				g.global_decls << '.rodata ${pir_sym(sym)}, align ${align}\n    .zero ${size}\n.enddata'
			} else {
				g.global_decls << '.data ${pir_sym(sym)}, array(${size}, i8), align ${align}\n    .zero\n.enddata'
			}
		}
	}
}

// format_extern_proc_decl formats a single-line `.proc extern` declaration.
fn format_extern_proc_decl(sym string, param_specs []string, ret_spec string, ret_ext string, is_variadic bool) string {
	mut p := strings.new_builder(64)
	for i, ps in param_specs {
		if i > 0 {
			p.write_string(', ')
		}
		p.write_string('%a${i}: ${ps}')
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
	return '.proc extern ${pir_sym(sym)} (${p.str()}) : ${ret_spec}, cc "c"${ret_attr}'
}

// register_extern_decl records a `.proc extern @sym (...) : ret, cc "c"` declaration.
fn (mut g PirCodegen) register_extern_decl(sym string, param_specs []string, ret_spec string, ret_ext string, is_variadic bool) {
	if sym in g.defined_syms || sym in g.extern_decls {
		return
	}
	g.extern_decls[sym] = format_extern_proc_decl(sym, param_specs, ret_spec, ret_ext, is_variadic)
	g.extern_order << sym
}

// func_signature_parts builds the PIR parameter specification list, return type,
// return extension attribute (`signext`/`zeroext`), and variadic flag for fid.
fn (mut g PirCodegen) func_signature_parts(fid int) ([]string, string, string, bool) {
	f := g.m.funcs[fid]
	is_ext := g.fn_is_extern[fid]
	c_sym := g.fn_pir_sym[fid]
	var_fixed := g.fn_var_fixed[fid]

	mut params := []string{}
	mut ret_spec := 'void'
	mut ret_ext := ''
	if g.types.is_aggregate(f.typ) {
		agg_ref := g.types.pir_type_ref(f.typ)
		params << 'retbuf(${agg_ref}) noalias'
		ret_spec = 'void'
	} else if !g.types.is_void(f.typ) {
		if g.fn_has_c_int_r[fid] {
			ret_spec = 'i32'
			ret_ext = 'signext'
		} else {
			ret_spec = g.types.pir_scalar(f.typ)
			ret_ext = g.types.pir_int_ext_attr(f.typ, ret_spec)
		}
	}

	limit := if var_fixed >= 0 && var_fixed < f.params.len { var_fixed } else { f.params.len }
	for pi in 0 .. limit {
		pid := f.params[pi]
		ptid := g.m.values[pid].typ
		if g.types.is_aggregate(ptid) {
			agg_ref := g.types.pir_type_ref(ptid)
			params << 'byval(${agg_ref}) noalias'
		} else {
			mut pty := g.types.pir_scalar(ptid)
			mut ext := g.types.pir_int_ext_attr(ptid, pty)
			if is_ext {
				if csig := g.c_libc_sig(c_sym) {
					ov, ov_ext := csig.param_override(pi)
					if ov.len > 0 {
						pty = ov
						ext = ov_ext
					}
				}
			}
			params << format_param_with_ext(pty, ext)
		}
	}
	return params, ret_spec, ret_ext, var_fixed >= 0
}

// emit_module generates the full PIR v1.0.0 HIR module string.
fn (mut g PirCodegen) emit_module() !string {
	g.m.freeze_type_layouts()
	g.resolve_all_functions()
	g.collect_and_emit_globals()
	if g.debug && g.ast != unsafe { nil } {
		g.collect_fn_decl_positions()
	}

	functions := g.collect_reachable_functions()

	// Emit all reachable function bodies into a separate buffer first so that
	// all type, sig, extern, string, and debug-file declarations are discovered.
	mut funcs_out := PirWriter.new(65536)
	mut v_main_fid := -1
	for fid in functions {
		if g.m.funcs[fid].name == 'main' {
			v_main_fid = fid
		}
		g.emit_function(fid, mut funcs_out)!
	}

	// Emit C entry wrapper @main(%argc: i32, %argv: ptr) -> i32 if V `main` exists.
	if v_main_fid >= 0 {
		g.emit_main_wrapper(v_main_fid, mut funcs_out)
	}

	// Emit synthetic pure-PIR POSIX poll wrappers for V's static-inline C header helpers
	// (`v_os_fd_poll_revents` / `v_cmdexec_poll_revents`) if referenced.
	for helper_sym, _ in g.need_poll_helpers {
		iptr_t := g.types.iptr_type()
		if poll_sig := g.c_libc_sig('poll') {
			g.register_extern_decl('poll', poll_sig.params, poll_sig.ret, poll_sig.ret_ext,
				poll_sig.is_variadic)
		} else {
			nfds_param := if g.target.contains('darwin') { 'i32 zeroext' } else { iptr_t }
			g.register_extern_decl('poll', ['ptr', nfds_param, 'i32 signext'], 'i32', 'signext',
				false)
		}
		funcs_out.writeln('.proc ${pir_sym(helper_sym)} (%fd: i32 signext, %events: i16 signext) : i16, cc "c", signext')
		funcs_out.writeln('entry:')
		funcs_out.writeln('    %pfd = alloca.ptr 8, align 4')
		funcs_out.writeln('    store.i32 %fd, %pfd, align 4')
		funcs_out.writeln('    %pe = ptr_add.${iptr_t} %pfd, 4')
		funcs_out.writeln('    store.i16 %events, %pe, align 2')
		funcs_out.writeln('    %pr = ptr_add.${iptr_t} %pfd, 6')
		funcs_out.writeln('    store.i16 0, %pr, align 2')
		funcs_out.writeln('    %rc = call @poll(%pfd, 1, 0)')
		funcs_out.writeln('    %ok = cmp_gt_s.i32 %rc, 0')
		funcs_out.writeln('    br %ok, got, none')
		funcs_out.writeln('got:')
		funcs_out.writeln('    %rev = load.i16 %pr, align 2')
		funcs_out.writeln('    ret %rev')
		funcs_out.writeln('none:')
		funcs_out.writeln('    ret 0')
		funcs_out.writeln('.endproc')
		funcs_out.nl()
	}

	// Emit @[export] aliases.
	mut aliases_out := []string{}
	for fn_name, alias_name in g.m.export_aliases {
		if fid := g.m.func_index[fn_name] {
			if !g.fn_is_extern[fid] {
				src_sym := g.fn_pir_sym[fid]
				if alias_name != src_sym {
					aliases_out << '.alias export ${pir_sym(alias_name)}, ${pir_sym(src_sym)}'
				}
			}
		}
	}

	// Ensure runtime externs if needed.
	if g.need_calloc {
		g.register_extern_decl('calloc', [g.types.iptr_type(), g.types.iptr_type()], 'ptr', '', false)
	}
	if g.need_fmod {
		g.register_extern_decl('fmod', ['f64', 'f64'], 'f64', '', false)
	}
	if g.need_fmodf {
		g.register_extern_decl('fmodf', ['f32', 'f32'], 'f32', '', false)
	}

	if g.debug {
		g.ensure_default_dbg_file()
	}

	// Assemble final PIR v1.0.0 module in clean, deterministic order.
	mut out := PirWriter.new(funcs_out.buf.len + 16384)
	out.writeln('.target "${g.target}"')
	for idx, fpath in g.dbg_file_paths {
		out.writeln('.file ${idx}, "${escape_pir_string(fpath)}"')
	}
	out.nl()

	if g.debug {
		cu_dir := if g.dbg_file_paths.len > 0 && g.dbg_file_paths[0].len > 0
			&& g.dbg_file_paths[0] != '<v>' {
			d := os.dir(g.dbg_file_paths[0])
			if d.len > 0 { d } else { '.' }
		} else {
			'.'
		}
		out.writeln('.dbg_cu !cu0, producer="v-pir 1.0", lang="v", dir="${escape_pir_string(cu_dir)}", opt=0')
		for d in g.dbg_base_decls {
			out.writeln(d)
		}
		for d in g.dbg_ft_decls {
			out.writeln(d)
		}
		for d in g.dbg_proc_decls {
			out.writeln(d)
		}
		for d in g.dbg_var_decls {
			out.writeln(d)
		}
		out.nl()
	}

	for td in g.types.type_decls {
		out.writeln(td)
	}
	if g.types.type_decls.len > 0 {
		out.nl()
	}

	for sd in g.types.sig_decls {
		out.writeln(sd)
	}
	if g.types.sig_decls.len > 0 {
		out.nl()
	}

	if g.need_zero_buf > 0 {
		out.writeln('.rodata @__vpir_zero, align 16')
		out.writeln('    .zero ${g.need_zero_buf}')
		out.writeln('.enddata')
	}
	for sd in g.str_decls {
		out.writeln(sd)
	}
	for gd in g.global_decls {
		out.writeln(gd)
	}
	if g.need_zero_buf > 0 || g.str_decls.len > 0 || g.global_decls.len > 0 {
		out.nl()
	}

	for sym in g.extern_order {
		out.writeln(g.extern_decls[sym])
	}
	if g.extern_order.len > 0 {
		out.nl()
	}

	out.write(funcs_out.str())

	for al in aliases_out {
		out.writeln(al)
	}

	return out.str()
}

fn (mut g PirCodegen) emit_main_wrapper(v_main_fid int, mut out PirWriter) {
	mut dbg_attach := ''
	mut main_sp := ''
	mut main_fid := 0
	mut main_line := 1
	if g.debug {
		if fn_pos := g.fn_decl_pos['main'] {
			main_fid, main_line, _ = g.resolve_pos_file_line(fn_pos)
		} else {
			main_fid = g.ensure_default_dbg_file()
		}
		dt_i32 := g.ensure_dbg_base('i32', 'i32', 32, 'signed')
		dt_ptr := g.ensure_dbg_base('ptr', 'ptr', g.ptr_bytes * 8, 'address')
		ft := g.ensure_dbg_proc_type(dt_i32, [dt_i32, dt_ptr])
		main_sp = g.register_dbg_proc('main', 'main', main_fid, main_line, ft)
		dbg_attach = ', !dbg ${main_sp}'
	}
	out.writeln('.proc export @main (%argc: i32 signext, %argv: ptr) : i32, cc "c", signext${dbg_attach}')
	out.writeln('entry:')
	if g.debug && main_sp.len > 0 {
		out.writeln('    .loc ${main_fid}, ${main_line}, 1, scope ${main_sp}')
	}
	if argc_sym := g.global_pir_sym['g_main_argc'] {
		// Check g_main_argc size (v.ssa uses i64 on 64-bit, i32 on 32-bit).
		mut argc_size := 8
		for gv in g.m.globals {
			if gv.name == 'g_main_argc' {
				argc_size = g.m.type_size(gv.typ)
				break
			}
		}
		out.writeln('    %p_argc = addr ${pir_sym(argc_sym)}')
		if argc_size == 8 {
			out.writeln('    %argc64 = sext.i64 %argc')
			out.writeln('    store.i64 %argc64, %p_argc, align 8')
		} else {
			out.writeln('    store.i32 %argc, %p_argc, align 4')
		}
	}
	if argv_sym := g.global_pir_sym['g_main_argv'] {
		out.writeln('    %p_argv = addr ${pir_sym(argv_sym)}')
		out.writeln('    store.ptr %argv, %p_argv, align ${g.ptr_bytes}')
	}
	main_ret := g.types.pir_scalar(g.m.funcs[v_main_fid].typ)
	if main_ret == 'i32' {
		out.writeln('    %rc = call @__v_main()')
		out.writeln('    ret %rc')
	} else if main_ret == 'i64' {
		out.writeln('    %rc64 = call @__v_main()')
		out.writeln('    %rc = trunc.i32 %rc64')
		out.writeln('    ret %rc')
	} else if main_ret == 'void' {
		out.writeln('    call @__v_main()')
		out.writeln('    ret 0')
	} else {
		out.writeln('    %unused = call @__v_main()')
		out.writeln('    ret 0')
	}
	out.writeln('.endproc')
	out.nl()
}

// collect_fn_decl_positions records source positions of every fn_decl from FlatAst for -g.
fn (mut g PirCodegen) collect_fn_decl_positions() {
	mut cur_mod := 'main'
	for node in g.ast.nodes {
		match node.kind {
			.file {
				cur_mod = 'main'
			}
			.module_decl {
				if node.value.len > 0 {
					cur_mod = node.value
				}
			}
			.fn_decl {
				if node.pos.id > 0 && node.value.len > 0 {
					g.fn_decl_pos[node.value] = node.pos
					if cur_mod != 'main' && cur_mod != 'builtin' {
						g.fn_decl_pos['${cur_mod}.${node.value}'] = node.pos
						g.fn_decl_pos['${cur_mod}__${node.value}'] = node.pos
					}
				}
			}
			else {}
		}
	}
}

fn (mut g PirCodegen) ensure_default_dbg_file() int {
	if g.dbg_file_paths.len > 0 {
		return 0
	}
	if g.ast != unsafe { nil } {
		for fid_key, sf in g.ast.source_files {
			if sf.name.len > 0 {
				id := g.dbg_file_paths.len
				g.dbg_file_paths << sf.name
				g.dbg_files[fid_key] = id
				return id
			}
		}
	}
	g.dbg_file_paths << '<v>'
	return 0
}

fn (mut g PirCodegen) resolve_pos_file_line(pos token.Pos) (int, int, int) {
	if g.ast != unsafe { nil } && pos.id > 0 {
		if file := g.ast.source_files[int(pos.id)] {
			p := file.position(pos)
			if p.line > 0 {
				pir_fid := g.dbg_files[int(pos.id)] or {
					new_id := g.dbg_file_paths.len
					g.dbg_file_paths << p.filename
					g.dbg_files[int(pos.id)] = new_id
					new_id
				}
				col := if p.column > 0 { p.column } else { 1 }
				return pir_fid, p.line, col
			}
		}
	}
	return g.ensure_default_dbg_file(), 1, 1
}

fn (mut g PirCodegen) ensure_dbg_base(key string, name string, bits int, enc string) string {
	if existing := g.dbg_base_map[key] {
		return existing
	}
	id := '!dt_${key}'
	g.dbg_base_map[key] = id
	g.dbg_base_decls << '.dbg_base ${id}, name="${escape_pir_string(name)}", bits=${bits}, enc=${enc}'
	return id
}

fn (mut g PirCodegen) ensure_dbg_type(tid ssa.TypeID) string {
	if g.types.is_void(tid) {
		return 'void'
	}
	if g.types.is_bool(tid) {
		return g.ensure_dbg_base('bool', 'bool', 8, 'bool')
	}
	pty := g.types.pir_scalar(tid)
	if pty == 'ptr' || g.types.is_aggregate(tid) {
		return g.ensure_dbg_base('ptr', 'ptr', g.ptr_bytes * 8, 'address')
	}
	if pty in ['f16', 'f32', 'f64'] {
		bits := if pty == 'f16' { 16 } else if pty == 'f32' { 32 } else { 64 }
		return g.ensure_dbg_base(pty, pty, bits, 'float')
	}
	bits := pir_int_bits_of(pty)
	if bits > 0 {
		if g.types.is_unsigned(tid) {
			return g.ensure_dbg_base('u${bits}', 'u${bits}', bits, 'unsigned')
		}
		return g.ensure_dbg_base('i${bits}', 'i${bits}', bits, 'signed')
	}
	return g.ensure_dbg_base('i64', 'i64', 64, 'signed')
}

fn (mut g PirCodegen) ensure_dbg_var_type(tid ssa.TypeID) string {
	t := g.ensure_dbg_type(tid)
	if t == 'void' {
		return g.ensure_dbg_base('ptr', 'ptr', g.ptr_bytes * 8, 'address')
	}
	return t
}

fn (mut g PirCodegen) ensure_dbg_proc_type(ret_dbg string, param_dbgs []string) string {
	key := '${ret_dbg}(${param_dbgs.join(',')})'
	if existing := g.dbg_ft_map[key] {
		return existing
	}
	id := '!dft_${g.next_dbg_ft}'
	g.next_dbg_ft++
	g.dbg_ft_map[key] = id
	g.dbg_ft_decls << '.dbg_proc_type ${id}, ret=${ret_dbg}, params=(${param_dbgs.join(', ')})'
	return id
}

fn (mut g PirCodegen) register_dbg_proc(name string, link_sym string, file_id int, line int, proc_type string) string {
	id := '!sp_${g.next_dbg_proc}'
	g.next_dbg_proc++
	g.dbg_proc_decls << '.dbg_proc ${id}, name="${escape_pir_string(name)}", link="${escape_pir_string(link_sym)}", file=${file_id}, line=${line}, type=${proc_type}, scope=!cu0'
	return id
}

fn (mut g PirCodegen) register_dbg_var(name string, dbg_ty string, file_id int, line int, scope string, arg_idx int) string {
	id := '!dv_${g.next_dbg_var}'
	g.next_dbg_var++
	arg_suffix := if arg_idx > 0 { ', arg=${arg_idx}' } else { '' }
	g.dbg_var_decls << '.dbg_var ${id}, name="${escape_pir_string(name)}", type=${dbg_ty}, file=${file_id}, line=${line}, scope=${scope}${arg_suffix}'
	return id
}

fn (mut g PirCodegen) format_dbg_declare(vid int, fallback_prefix string, var_tid ssa.TypeID, pos token.Pos, arg_idx int, slot_reg string) string {
	if !g.debug || g.cur_dbg_scope.len == 0 {
		return ''
	}
	vname := if g.m.values[vid].name.len > 0 {
		g.m.values[vid].name
	} else {
		'${fallback_prefix}_${vid}'
	}
	mut vfid := g.cur_dbg_file
	mut vline := g.cur_dbg_line
	if pos.id > 0 {
		vfid, vline, _ = g.resolve_pos_file_line(pos)
	}
	vty := g.ensure_dbg_var_type(var_tid)
	dv := g.register_dbg_var(vname, vty, vfid, vline, g.cur_dbg_scope, arg_idx)
	return '    .dbg_declare ${dv}, ${slot_reg}'
}

fn (mut g PirCodegen) emit_dbg_declare(vid int, fallback_prefix string, var_tid ssa.TypeID, pos token.Pos, arg_idx int, slot_reg string) {
	decl := g.format_dbg_declare(vid, fallback_prefix, var_tid, pos, arg_idx, slot_reg)
	if decl.len > 0 {
		g.fn_body.writeln(decl)
	}
}

fn (mut g PirCodegen) emit_pos_loc(pos token.Pos) {
	if !g.debug || g.ast == unsafe { nil } || pos.id <= 0 {
		return
	}
	file := g.ast.source_files[int(pos.id)] or { return }
	p := file.position(pos)
	if p.line <= 0 {
		return
	}
	pir_fid := g.dbg_files[int(pos.id)] or {
		new_id := g.dbg_file_paths.len
		g.dbg_file_paths << p.filename
		g.dbg_files[int(pos.id)] = new_id
		new_id
	}
	col := if p.column > 0 { p.column } else { 1 }
	key := '${pir_fid}:${p.line}:${col}:${g.cur_dbg_scope}'
	if key == g.last_loc_key {
		return
	}
	g.last_loc_key = key
	if g.cur_dbg_scope.len > 0 {
		g.fn_body.writeln('    .loc ${pir_fid}, ${p.line}, ${col}, scope ${g.cur_dbg_scope}')
	} else {
		g.fn_body.writeln('    .loc ${pir_fid}, ${p.line}, ${col}')
	}
}

// emit_debug_loc emits a `.loc <fid>, <line>, <col>[, scope !sp]` directive when -g is enabled.
fn (mut g PirCodegen) emit_debug_loc(instr ssa.Instruction) {
	g.emit_pos_loc(instr.pos)
}

// compute_reachable_blocks finds all blocks reachable from f.blocks[0].
fn (g &PirCodegen) compute_reachable_blocks(f ssa.Function) map[int]bool {
	mut reached := map[int]bool{}
	if f.blocks.len == 0 {
		return reached
	}
	mut stack := [int(f.blocks[0])]
	for stack.len > 0 {
		bid := stack.pop()
		if bid < 0 || bid >= g.m.blocks.len || bid in reached {
			continue
		}
		reached[bid] = true
		blk := g.m.blocks[bid]
		for vid in blk.instrs {
			if vid <= 0 || vid >= g.m.values.len || g.m.values[vid].kind != .instruction {
				continue
			}
			instr := g.m.instrs[g.m.values[vid].index]
			match instr.op {
				.jmp {
					if instr.operands.len >= 1 {
						stack << int(instr.operands[0])
					}
					break
				}
				.br {
					if instr.operands.len >= 3 {
						stack << int(instr.operands[1])
						stack << int(instr.operands[2])
					}
					break
				}
				.switch_ {
					if instr.operands.len >= 2 {
						stack << int(instr.operands[1])
						for oi := 2; oi + 1 < instr.operands.len; oi += 2 {
							stack << int(instr.operands[oi + 1])
						}
					}
					break
				}
				.ret, .unreachable {
					break
				}
				else {}
			}
		}
	}
	return reached
}

fn (mut g PirCodegen) emit_function(fid int, mut out PirWriter) ! {
	f := g.m.funcs[fid]
	if f.blocks.len == 0 {
		return
	}

	g.cur_fid = fid
	g.cur_ret_tid = f.typ
	g.cur_has_retbuf = g.types.is_aggregate(f.typ)
	g.tmp_counter = 0
	g.sel_counter = 0
	g.last_loc_key = ''
	g.cur_dbg_scope = ''
	g.cur_dbg_file = 0
	g.cur_dbg_line = 1
	g.assigned_vals = map[int]bool{}
	g.hoisted_alloc = map[int]int{}
	g.phi_by_block = map[int][]int{}
	g.val_pir_type = map[int]string{}
	g.reachable_blks = g.compute_reachable_blocks(f)

	sym := g.fn_pir_sym[fid]

	// Set up structured debug subprogram (!sp_N) when -g is enabled.
	mut dbg_attach := ''
	if g.debug {
		mut fn_file_id := 0
		mut fn_line := 1
		if fn_pos := g.fn_decl_pos[f.name] {
			fn_file_id, fn_line, _ = g.resolve_pos_file_line(fn_pos)
		} else {
			fn_file_id = g.ensure_default_dbg_file()
		}
		ret_dbg := if g.cur_has_retbuf || g.types.is_void(f.typ) {
			'void'
		} else {
			g.ensure_dbg_type(f.typ)
		}
		mut param_dbgs := []string{}
		if g.cur_has_retbuf {
			param_dbgs << g.ensure_dbg_base('ptr', 'ptr', g.ptr_bytes * 8, 'address')
		}
		for pid in f.params {
			ptid := g.m.values[pid].typ
			param_dbgs << g.ensure_dbg_var_type(ptid)
		}
		ft := g.ensure_dbg_proc_type(ret_dbg, param_dbgs)
		sp := g.register_dbg_proc(f.name, sym, fn_file_id, fn_line, ft)
		g.cur_dbg_scope = sp
		g.cur_dbg_file = fn_file_id
		g.cur_dbg_line = fn_line
		dbg_attach = ', !dbg ${sp}'
	}

	// Map param ValueID -> 1-based parameter index for .dbg_var arg=N annotations.
	mut param_arg_idx := map[int]int{}
	for pi, pid in f.params {
		param_arg_idx[int(pid)] = pi + 1
	}

	saved_dbg_var_len := g.dbg_var_decls.len
	saved_next_dbg_var := g.next_dbg_var

	// Pre-scan reachable blocks for:
	//  - .assign targets (need entry alloca slots)
	//  - .phi nodes per block
	//  - fixed-size .alloca instructions (hoisted to entry)
	//  - aggregate-typed SSA values (need entry alloca slots)
	mut entry_allocas := []string{}
	mut agg_slot_emitted := map[int]bool{}

	for bid in f.blocks {
		if int(bid) !in g.reachable_blks {
			continue
		}
		for vid in g.m.blocks[bid].instrs {
			if vid <= 0 || vid >= g.m.values.len || g.m.values[vid].kind != .instruction {
				continue
			}
			instr := g.m.instrs[g.m.values[vid].index]
			if instr.op == .assign && instr.operands.len >= 2 {
				dst_id := int(instr.operands[0])
				g.assigned_vals[dst_id] = true
			}
			if instr.op == .phi {
				g.phi_by_block[int(bid)] << int(vid)
			}
			if instr.op == .alloca {
				elem_tid := g.m.type_store.types[instr.typ].elem_type
				mut is_const := true
				mut count := 1
				if instr.operands.len > 0 {
					cv := g.m.values[instr.operands[0]]
					if cv.kind == .constant {
						count = int(parse_ssa_int(cv.name))
						if count < 0 {
							count = 0
						}
					} else {
						is_const = false
					}
				}
				if is_const {
					elem_sz := g.m.type_size(elem_tid)
					total_sz := elem_sz * count
					align := valid_pir_align(g.m.type_align(elem_tid))
					g.hoisted_alloc[int(vid)] = total_sz
					entry_allocas << '    ${g.val_reg(int(vid))} = alloca.ptr ${total_sz}, align ${align}'
					decl := g.format_dbg_declare(int(vid), 'local', elem_tid, instr.pos, 0,
						g.val_reg(int(vid)))
					if decl.len > 0 {
						entry_allocas << decl
					}
					g.val_pir_type[int(vid)] = 'ptr'
				}
			} else if g.types.is_aggregate(instr.typ) && int(vid) !in agg_slot_emitted {
				sz := g.m.type_size(instr.typ)
				align := valid_pir_align(g.m.type_align(instr.typ))
				entry_allocas << '    ${g.val_reg(int(vid))} = alloca.ptr ${sz}, align ${align}'
				agg_slot_emitted[int(vid)] = true
				g.val_pir_type[int(vid)] = 'ptr'
			}
			if instr.op in [.ret, .jmp, .br, .switch_, .unreachable] {
				break
			}
		}
	}

	// Allocate scratch slots for blocks with >1 aggregate phi so parallel phi
	// copies never clobber a slot that another phi in the same block reads.
	for _, phis in g.phi_by_block {
		mut agg_phis := []int{}
		for pvid in phis {
			pt := g.m.values[pvid].typ
			if g.types.is_aggregate(pt) && g.m.type_size(pt) > 0 {
				agg_phis << pvid
			}
		}
		if agg_phis.len > 1 {
			for pvid in agg_phis {
				pt := g.m.values[pvid].typ
				sz := g.m.type_size(pt)
				align := valid_pir_align(g.m.type_align(pt))
				entry_allocas << '    %phi_tmp_${pvid} = alloca.ptr ${sz}, align ${align}'
			}
		}
	}

	// Allocate entry slots for any scalar values mutated by .assign.
	for dst_id, _ in g.assigned_vals {
		if dst_id <= 0 || dst_id >= g.m.values.len {
			continue
		}
		dtid := g.m.values[dst_id].typ
		if g.types.is_aggregate(dtid) {
			if dst_id !in agg_slot_emitted {
				sz := g.m.type_size(dtid)
				align := valid_pir_align(g.m.type_align(dtid))
				entry_allocas << '    ${g.val_reg(dst_id)} = alloca.ptr ${sz}, align ${align}'
				arg_i := param_arg_idx[dst_id] or { 0 }
				decl := g.format_dbg_declare(dst_id, 'var', dtid, token.Pos{}, arg_i,
					g.val_reg(dst_id))
				if decl.len > 0 {
					entry_allocas << decl
				}
				agg_slot_emitted[dst_id] = true
				g.val_pir_type[dst_id] = 'ptr'
			}
		} else if !g.types.is_void(dtid) {
			sz := g.m.type_size(dtid)
			align := valid_pir_align(if sz > 0 { sz } else { 8 })
			entry_allocas << '    %aslot_${dst_id} = alloca.ptr ${if sz > 0 { sz } else { 8 }}, align ${align}'
			arg_i := param_arg_idx[dst_id] or { 0 }
			decl := g.format_dbg_declare(dst_id, 'var', dtid, token.Pos{}, arg_i,
				'%aslot_${dst_id}')
			if decl.len > 0 {
				entry_allocas << decl
			}
			g.val_pir_type[dst_id] = g.types.pir_scalar(dtid)
		}
	}

	// Function header
	is_exported := f.name in g.m.export_aliases && g.m.export_aliases[f.name] == sym
	linkage_prefix := if is_exported { 'export ' } else { '' }
	mut header_params := []string{}
	if g.cur_has_retbuf {
		agg_ref := g.types.pir_type_ref(f.typ)
		header_params << '%sret: retbuf(${agg_ref}) noalias'
	}
	for pid in f.params {
		ptid := g.m.values[pid].typ
		if g.types.is_aggregate(ptid) {
			agg_ref := g.types.pir_type_ref(ptid)
			if int(pid) in g.assigned_vals {
				header_params << '%p_in_${int(pid)}: byval(${agg_ref}) noalias'
			} else {
				header_params << '${g.val_reg(int(pid))}: byval(${agg_ref}) noalias'
			}
			g.val_pir_type[int(pid)] = 'ptr'
		} else {
			pty := g.types.pir_scalar(ptid)
			ext := g.types.pir_int_ext_attr(ptid, pty)
			p_spec := format_param_with_ext(pty, ext)
			if int(pid) in g.assigned_vals {
				header_params << '%p_in_${int(pid)}: ${p_spec}'
			} else {
				header_params << '${g.val_reg(int(pid))}: ${p_spec}'
			}
			g.val_pir_type[int(pid)] = pty
		}
	}
	ret_spec := if g.cur_has_retbuf || g.types.is_void(f.typ) {
		'void'
	} else {
		g.types.pir_scalar(f.typ)
	}
	mut attrs := ''
	if !g.cur_has_retbuf && !g.types.is_void(f.typ) {
		ret_ext := g.types.pir_int_ext_attr(f.typ, ret_spec)
		if ret_ext.len > 0 {
			attrs += ', ${ret_ext}'
		}
	}
	if f.name in g.m.noinline_fns {
		attrs += ', noinline'
	}

	// Lower stdlib `math` and `math.bits` functions directly to native PIR
	// instructions so they work identically across all targets without inline asm.
	if g.emit_math_intrinsic(f, sym, linkage_prefix, header_params, ret_spec, attrs, dbg_attach, mut out) {
		g.dbg_var_decls.trim(saved_dbg_var_len)
		g.next_dbg_var = saved_next_dbg_var
		return
	}

	g.fn_body = PirWriter.new(4096)
	g.fn_body.writeln('.proc ${linkage_prefix}${pir_sym(sym)} (${header_params.join(', ')}) : ${ret_spec}, cc "c"${attrs}${dbg_attach}')
	g.fn_body.writeln('entry:')
	if g.debug {
		if fn_pos := g.fn_decl_pos[f.name] {
			g.emit_pos_loc(fn_pos)
		}
	}
	for al in entry_allocas {
		g.fn_body.writeln(al)
	}
	// Initialize any .assign-tracked parameters into their slots.
	for pid in f.params {
		if int(pid) in g.assigned_vals {
			ptid := g.m.values[pid].typ
			if g.types.is_aggregate(ptid) {
				sz := g.m.type_size(ptid)
				if sz > 0 {
					align := valid_pir_align(g.m.type_align(ptid))
					g.fn_body.writeln('    memcpy ${g.val_reg(int(pid))}, %p_in_${int(pid)}, ${sz}, align ${align}')
				}
			} else if !g.types.is_void(ptid) {
				pty := g.types.pir_scalar(ptid)
				align := pir_scalar_align(pty, g.ptr_bytes)
				g.fn_body.writeln('    store.${pty} %p_in_${int(pid)}, %aslot_${int(pid)}, align ${align}')
			}
		}
	}
	// Jump from entry to the first SSA block (passing default args if block 0 has phis).
	first_blk := int(f.blocks[0])
	first_args := g.build_edge_args(-1, first_blk)!
	g.fn_body.writeln('    jmp ${g.blk_label(first_blk)}${first_args}')

	// Emit each reachable basic block.
	for bid in f.blocks {
		if int(bid) !in g.reachable_blks {
			continue
		}
		g.cur_blk_id = int(bid)
		g.emit_block(int(bid))!
	}

	g.fn_body.writeln('.endproc')
	g.fn_body.nl()
	out.write(g.fn_body.str())
}

fn (g &PirCodegen) intrinsic_param_reg(pid int) string {
	if pid in g.assigned_vals {
		return '%p_in_${pid}'
	}
	return g.val_reg(pid)
}

fn (mut g PirCodegen) emit_math_intrinsic(f ssa.Function, sym string, linkage_prefix string, header_params []string, ret_spec string, attrs string, dbg_attach string, mut out PirWriter) bool {
	hdr := '.proc ${linkage_prefix}${pir_sym(sym)} (${header_params.join(', ')}) : ${ret_spec}, cc "c"${attrs}${dbg_attach}'

	// Retbuf (multi-return) math.bits wide-integer intrinsics
	if g.cur_has_retbuf {
		if f.name == 'math.bits.mul_64' && f.params.len == 2 {
			p0 := g.intrinsic_param_reg(int(f.params[0]))
			p1 := g.intrinsic_param_reg(int(f.params[1]))
			iptr_t := g.types.iptr_type()
			out.writeln(hdr)
			out.writeln('entry:')
			out.writeln('    %lo, %hi = mul_wide_u.i64 ${p0}, ${p1}')
			out.writeln('    store.i64 %hi, %sret, align 8')
			out.writeln('    %p_lo = ptr_add.${iptr_t} %sret, 8')
			out.writeln('    store.i64 %lo, %p_lo, align 8')
			out.writeln('    ret')
			out.writeln('.endproc')
			out.nl()
			return true
		}
		if f.name == 'math.bits.mul_add_64' && f.params.len == 3 {
			p0 := g.intrinsic_param_reg(int(f.params[0]))
			p1 := g.intrinsic_param_reg(int(f.params[1]))
			p2 := g.intrinsic_param_reg(int(f.params[2]))
			iptr_t := g.types.iptr_type()
			out.writeln(hdr)
			out.writeln('entry:')
			out.writeln('    %lo0, %hi0 = mul_wide_u.i64 ${p0}, ${p1}')
			out.writeln('    %lo, %c = add_carry.i64 %lo0, ${p2}, 0')
			out.writeln('    %c64 = zext.i64 %c')
			out.writeln('    %hi = add.i64 %hi0, %c64')
			out.writeln('    store.i64 %hi, %sret, align 8')
			out.writeln('    %p_lo = ptr_add.${iptr_t} %sret, 8')
			out.writeln('    store.i64 %lo, %p_lo, align 8')
			out.writeln('    ret')
			out.writeln('.endproc')
			out.nl()
			return true
		}
		if f.name == 'math.bits.div_64' && f.params.len == 3 {
			p0 := g.intrinsic_param_reg(int(f.params[0]))
			p1 := g.intrinsic_param_reg(int(f.params[1]))
			p2 := g.intrinsic_param_reg(int(f.params[2]))
			iptr_t := g.types.iptr_type()
			out.writeln(hdr)
			out.writeln('entry:')
			out.writeln('    %z = cmp_eq.i64 ${p2}, 0')
			out.writeln('    trap_if %z')
			out.writeln('    %ovf = cmp_le_u.i64 ${p2}, ${p0}')
			out.writeln('    trap_if %ovf')
			out.writeln('    %hi128 = zext.i128 ${p0}')
			out.writeln('    %hi_sh = shl.i128 %hi128, 64')
			out.writeln('    %lo128 = zext.i128 ${p1}')
			out.writeln('    %num = or.i128 %hi_sh, %lo128')
			out.writeln('    %den = zext.i128 ${p2}')
			out.writeln('    %q128 = div_u.i128 %num, %den')
			out.writeln('    %r128 = rem_u.i128 %num, %den')
			out.writeln('    %q = trunc.i64 %q128')
			out.writeln('    %r = trunc.i64 %r128')
			out.writeln('    store.i64 %q, %sret, align 8')
			out.writeln('    %p_r = ptr_add.${iptr_t} %sret, 8')
			out.writeln('    store.i64 %r, %p_r, align 8')
			out.writeln('    ret')
			out.writeln('.endproc')
			out.nl()
			return true
		}
		return false
	}

	// Scalar math.bits bit-manipulation intrinsics: clz, ctz, popcnt, bswap, bitrev, rotl, rotr
	if f.params.len == 1 {
		p0 := g.intrinsic_param_reg(int(f.params[0]))
		p0_ty := g.types.pir_scalar(g.m.values[f.params[0]].typ)

		// Zero-count & popcnt intrinsics (return V int, operand width i8/i16/i32/i64)
		mut bit_op := ''
		mut bit_wty := ''
		match f.name {
			'math.bits.leading_zeros_8' { bit_op, bit_wty = 'clz', 'i8' }
			'math.bits.leading_zeros_16' { bit_op, bit_wty = 'clz', 'i16' }
			'math.bits.leading_zeros_32' { bit_op, bit_wty = 'clz', 'i32' }
			'math.bits.leading_zeros_64' { bit_op, bit_wty = 'clz', 'i64' }
			'math.bits.trailing_zeros_8' { bit_op, bit_wty = 'ctz', 'i8' }
			'math.bits.trailing_zeros_16' { bit_op, bit_wty = 'ctz', 'i16' }
			'math.bits.trailing_zeros_32' { bit_op, bit_wty = 'ctz', 'i32' }
			'math.bits.trailing_zeros_64' { bit_op, bit_wty = 'ctz', 'i64' }
			'math.bits.ones_count_8' { bit_op, bit_wty = 'popcnt', 'i8' }
			'math.bits.ones_count_16' { bit_op, bit_wty = 'popcnt', 'i16' }
			'math.bits.ones_count_32' { bit_op, bit_wty = 'popcnt', 'i32' }
			'math.bits.ones_count_64' { bit_op, bit_wty = 'popcnt', 'i64' }
			else {}
		}
		if bit_op.len > 0 && p0_ty == bit_wty && pir_int_bits_of(ret_spec) > 0 {
			out.writeln(hdr)
			out.writeln('entry:')
			out.writeln('    %r = ${bit_op}.${bit_wty} ${p0}')
			if ret_spec == bit_wty {
				out.writeln('    ret %r')
			} else {
				out.writeln('    %res = icvt_u.${ret_spec} %r')
				out.writeln('    ret %res')
			}
			out.writeln('.endproc')
			out.nl()
			return true
		}

		// Byte-swap & bit-reverse intrinsics (return same width as operand)
		mut rev_op := ''
		mut rev_wty := ''
		match f.name {
			'math.bits.reverse_bytes_16' { rev_op, rev_wty = 'bswap', 'i16' }
			'math.bits.reverse_bytes_32' { rev_op, rev_wty = 'bswap', 'i32' }
			'math.bits.reverse_bytes_64' { rev_op, rev_wty = 'bswap', 'i64' }
			'math.bits.reverse_8' { rev_op, rev_wty = 'bitrev', 'i8' }
			'math.bits.reverse_16' { rev_op, rev_wty = 'bitrev', 'i16' }
			'math.bits.reverse_32' { rev_op, rev_wty = 'bitrev', 'i32' }
			'math.bits.reverse_64' { rev_op, rev_wty = 'bitrev', 'i64' }
			else {}
		}
		if rev_op.len > 0 && p0_ty == rev_wty && ret_spec == rev_wty {
			out.writeln(hdr)
			out.writeln('entry:')
			out.writeln('    %r = ${rev_op}.${rev_wty} ${p0}')
			out.writeln('    ret %r')
			out.writeln('.endproc')
			out.nl()
			return true
		}

		// Unary IEEE 754 math intrinsics: floor, ceil, round, ftrunc, fabs, fsqrt
		mut fp_op := ''
		mut fp_ty := ''
		match f.name {
			'math.floor' { fp_op, fp_ty = 'floor', 'f64' }
			'math.floorf' { fp_op, fp_ty = 'floor', 'f32' }
			'math.ceil' { fp_op, fp_ty = 'ceil', 'f64' }
			'math.ceilf' { fp_op, fp_ty = 'ceil', 'f32' }
			'math.round' { fp_op, fp_ty = 'round', 'f64' }
			'math.roundf' { fp_op, fp_ty = 'round', 'f32' }
			'math.trunc' { fp_op, fp_ty = 'ftrunc', 'f64' }
			'math.truncf' { fp_op, fp_ty = 'ftrunc', 'f32' }
			'math.abs_T_f64' { fp_op, fp_ty = 'fabs', 'f64' }
			'math.abs_T_f32' { fp_op, fp_ty = 'fabs', 'f32' }
			'math.sqrt' { fp_op, fp_ty = 'fsqrt', 'f64' }
			'math.sqrtf' { fp_op, fp_ty = 'fsqrt', 'f32' }
			else {}
		}
		if fp_op.len > 0 && p0_ty == fp_ty && ret_spec == fp_ty {
			out.writeln(hdr)
			out.writeln('entry:')
			out.writeln('    %r = ${fp_op}.${fp_ty} ${p0}')
			out.writeln('    ret %r')
			out.writeln('.endproc')
			out.nl()
			return true
		}
	}

	// Rotate left / right intrinsics: rotl, rotr
	if f.params.len == 2 {
		p0 := g.intrinsic_param_reg(int(f.params[0]))
		p1 := g.intrinsic_param_reg(int(f.params[1]))
		p0_ty := g.types.pir_scalar(g.m.values[f.params[0]].typ)
		p1_ty := g.types.pir_scalar(g.m.values[f.params[1]].typ)
		mut rot_op := ''
		mut rot_wty := ''
		match f.name {
			'math.bits.rotate_left_8' { rot_op, rot_wty = 'rotl', 'i8' }
			'math.bits.rotate_left_16' { rot_op, rot_wty = 'rotl', 'i16' }
			'math.bits.rotate_left_32' { rot_op, rot_wty = 'rotl', 'i32' }
			'math.bits.rotate_left_64' { rot_op, rot_wty = 'rotl', 'i64' }
			'math.bits.rotate_right_8' { rot_op, rot_wty = 'rotr', 'i8' }
			'math.bits.rotate_right_16' { rot_op, rot_wty = 'rotr', 'i16' }
			'math.bits.rotate_right_32' { rot_op, rot_wty = 'rotr', 'i32' }
			'math.bits.rotate_right_64' { rot_op, rot_wty = 'rotr', 'i64' }
			else {}
		}
		if rot_op.len > 0 && p0_ty == rot_wty && ret_spec == rot_wty && pir_int_bits_of(p1_ty) > 0 {
			out.writeln(hdr)
			out.writeln('entry:')
			if p1_ty == rot_wty {
				out.writeln('    %r = ${rot_op}.${rot_wty} ${p0}, ${p1}')
			} else {
				out.writeln('    %amt = icvt_u.${rot_wty} ${p1}')
				out.writeln('    %r = ${rot_op}.${rot_wty} ${p0}, %amt')
			}
			out.writeln('    ret %r')
			out.writeln('.endproc')
			out.nl()
			return true
		}
	}

	// Ternary IEEE 754 FMA intrinsic: math.fma / math.fmaf
	if f.params.len == 3 && f.name in ['math.fma', 'math.fmaf'] {
		fp_ty := if f.name == 'math.fma' { 'f64' } else { 'f32' }
		p0 := g.intrinsic_param_reg(int(f.params[0]))
		p1 := g.intrinsic_param_reg(int(f.params[1]))
		p2 := g.intrinsic_param_reg(int(f.params[2]))
		p0_ty := g.types.pir_scalar(g.m.values[f.params[0]].typ)
		p1_ty := g.types.pir_scalar(g.m.values[f.params[1]].typ)
		p2_ty := g.types.pir_scalar(g.m.values[f.params[2]].typ)
		if p0_ty == fp_ty && p1_ty == fp_ty && p2_ty == fp_ty && ret_spec == fp_ty {
			out.writeln(hdr)
			out.writeln('entry:')
			out.writeln('    %r = fma.${fp_ty} ${p0}, ${p1}, ${p2}')
			out.writeln('    ret %r')
			out.writeln('.endproc')
			out.nl()
			return true
		}
	}

	return false
}

fn (mut g PirCodegen) emit_block(bid int) ! {
	blk := g.m.blocks[bid]
	phis := g.phi_by_block[bid]

	// Block header with PIR block parameters for all phis in this block.
	mut bparams := []string{}
	for pvid in phis {
		pt := g.m.values[pvid].typ
		if g.types.is_aggregate(pt) {
			bparams << '%phi_in_${pvid}: ptr'
		} else {
			pty := g.types.pir_scalar(pt)
			if pvid in g.assigned_vals {
				bparams << '%phi_in_${pvid}: ${pty}'
			} else {
				bparams << '${g.val_reg(pvid)}: ${pty}'
			}
			g.val_pir_type[pvid] = pty
		}
	}
	if bparams.len > 0 {
		g.fn_body.writeln('${g.blk_label(bid)} (${bparams.join(', ')}):')
	} else {
		g.fn_body.writeln('${g.blk_label(bid)}:')
	}

	// Materialize aggregate phis (copy from %phi_in_N into entry alloca slot %vN)
	// and .assign-tracked scalar phis. When >1 aggregate phi exists in this block,
	// stage copies through scratch slots %phi_tmp_N to preserve parallel-copy semantics.
	mut agg_phis := []int{}
	for pvid in phis {
		pt := g.m.values[pvid].typ
		if g.types.is_aggregate(pt) {
			if g.m.type_size(pt) > 0 {
				agg_phis << pvid
			}
		} else if pvid in g.assigned_vals {
			pty := g.types.pir_scalar(pt)
			align := pir_scalar_align(pty, g.ptr_bytes)
			g.fn_body.writeln('    store.${pty} %phi_in_${pvid}, %aslot_${pvid}, align ${align}')
		}
	}
	if agg_phis.len == 1 {
		pvid := agg_phis[0]
		pt := g.m.values[pvid].typ
		sz := g.m.type_size(pt)
		align := valid_pir_align(g.m.type_align(pt))
		g.fn_body.writeln('    memmove ${g.val_reg(pvid)}, %phi_in_${pvid}, ${sz}, align ${align}')
	} else if agg_phis.len > 1 {
		for pvid in agg_phis {
			pt := g.m.values[pvid].typ
			sz := g.m.type_size(pt)
			align := valid_pir_align(g.m.type_align(pt))
			g.fn_body.writeln('    memcpy %phi_tmp_${pvid}, %phi_in_${pvid}, ${sz}, align ${align}')
		}
		for pvid in agg_phis {
			pt := g.m.values[pvid].typ
			sz := g.m.type_size(pt)
			align := valid_pir_align(g.m.type_align(pt))
			g.fn_body.writeln('    memcpy ${g.val_reg(pvid)}, %phi_tmp_${pvid}, ${sz}, align ${align}')
		}
	}

	mut terminated := false
	for vid in blk.instrs {
		if vid <= 0 || vid >= g.m.values.len || g.m.values[vid].kind != .instruction {
			continue
		}
		instr := g.m.instrs[g.m.values[vid].index]
		if instr.op == .phi {
			continue
		}
		g.emit_debug_loc(instr)
		is_term := g.emit_instruction(int(vid), instr)!
		if is_term {
			terminated = true
			break
		}
	}
	if !terminated {
		g.fn_body.writeln('    unreachable')
	}
}

// build_edge_args emits any coercion instructions needed on edge `from_blk -> to_blk`
// and returns the formatted argument list `(%a0, %a1)` or `""` if `to_blk` has no phis.
fn (mut g PirCodegen) build_edge_args(from_blk int, to_blk int) !string {
	phis := g.phi_by_block[to_blk]
	if phis.len == 0 {
		return ''
	}
	mut args := []string{}
	for pvid in phis {
		instr := g.m.instrs[g.m.values[pvid].index]
		mut found_vid := -1
		for oi := 0; oi + 1 < instr.operands.len; oi += 2 {
			if int(instr.operands[oi + 1]) == from_blk {
				found_vid = int(instr.operands[oi])
				break
			}
		}
		if g.types.is_aggregate(instr.typ) {
			if found_vid > 0 {
				args << g.materialize_agg_ptr(found_vid, instr.typ)!
			} else {
				sz := g.m.type_size(instr.typ)
				zsym := g.ensure_zero_buf(if sz > 0 { sz } else { 8 })
				tmp := g.fresh_tmp()
				g.fn_body.writeln('    ${tmp} = addr ${zsym}')
				args << tmp
			}
		} else {
			want_ty := g.types.pir_scalar(instr.typ)
			if found_vid > 0 {
				args << g.materialize_scalar_as(found_vid, want_ty, !g.types.is_unsigned(instr.typ))!
			} else {
				args << zero_literal_for(want_ty)
			}
		}
	}
	return '(${args.join(', ')})'
}

fn zero_literal_for(pir_ty string) string {
	return match pir_ty {
		'ptr' { 'null' }
		'f16', 'f32', 'f64' { '0.0' }
		else { '0' }
	}
}

fn pir_scalar_align(pir_ty string, ptr_bytes int) int {
	return match pir_ty {
		'i8' { 1 }
		'i16', 'f16' { 2 }
		'i32', 'f32' { 4 }
		'i64', 'f64' { 8 }
		'i128' { 16 }
		'ptr' { ptr_bytes }
		else { 8 }
	}
}

fn pir_int_bits_of(pir_ty string) int {
	return match pir_ty {
		'i8' { 8 }
		'i16' { 16 }
		'i32' { 32 }
		'i64' { 64 }
		'i128' { 128 }
		else { 0 }
	}
}

fn truncate_int_for_pir(val i64, pir_ty string, signed bool) i64 {
	return match pir_ty {
		'i8' { if signed { i64(i8(val)) } else { i64(u8(val)) } }
		'i16' { if signed { i64(i16(val)) } else { i64(u16(val)) } }
		'i32' { if signed { i64(i32(val)) } else { i64(u32(val)) } }
		else { val }
	}
}

fn format_int_for_pir(val i64, pir_ty string, signed bool) string {
	if pir_ty == 'i128' && !signed && val < 0 {
		return '${u64(val)}'
	}
	return '${truncate_int_for_pir(val, pir_ty, signed)}'
}

// materialize_scalar returns a PIR operand (SSA reg or inline literal) and its PIR type.
fn (mut g PirCodegen) materialize_scalar(vid int) !(string, string) {
	if vid <= 0 || vid >= g.m.values.len {
		return '0', 'i64'
	}
	v := g.m.values[vid]
	match v.kind {
		.constant {
			pty := g.types.pir_scalar(v.typ)
			if pty == 'ptr' {
				ival := parse_ssa_int(v.name)
				if ival == 0 {
					return 'null', 'ptr'
				}
				t := g.fresh_tmp()
				g.fn_body.writeln('    ${t} = inttoptr.ptr ${ival}: ${g.types.iptr_type()}')
				return t, 'ptr'
			}
			if pty == 'f32' {
				fv := f32(parse_ssa_float(v.name))
				return format_f32_literal(fv), 'f32'
			}
			if pty == 'f64' {
				fv := parse_ssa_float(v.name)
				return format_f64_literal(fv), 'f64'
			}
			if pty == 'f16' {
				fv := parse_ssa_float(v.name)
				return format_f16_literal(fv), 'f16'
			}
			mut ival := parse_ssa_int(v.name)
			if g.types.is_bool(v.typ) {
				ival = if ival != 0 { 1 } else { 0 }
			}
			return format_int_for_pir(ival, pty, !g.types.is_unsigned(v.typ)), pty
		}
		.c_string_literal {
			sym := g.ensure_cstr(v.name)
			t := g.fresh_tmp()
			g.fn_body.writeln('    ${t} = addr ${sym}')
			return t, 'ptr'
		}
		.string_literal {
			// When a string_literal is used in a scalar/ptr context (e.g. raw char*),
			// yield its NUL-terminated bytes pointer; aggregate contexts use materialize_agg_ptr.
			sym := g.ensure_cstr(v.name)
			t := g.fresh_tmp()
			g.fn_body.writeln('    ${t} = addr ${sym}')
			return t, 'ptr'
		}
		.global {
			sym := g.global_pir_sym[v.name] or {
				mut s := v.name
				if s.starts_with('C.') {
					s = s[2..]
				}
				s
			}
			t := g.fresh_tmp()
			g.fn_body.writeln('    ${t} = addr ${pir_sym(sym)}')
			return t, 'ptr'
		}
		.func_ref {
			target_fid := g.resolve_func_ref_in_fn(g.cur_fid, v)
			mut sym := v.name
			if target_fid >= 0 {
				sym = g.fn_pir_sym[target_fid]
				if g.fn_is_extern[target_fid] {
					if csig := g.c_libc_sig(sym) {
						if csig.has_canonical {
							g.register_extern_decl(sym, csig.params, csig.ret, csig.ret_ext,
								csig.is_variadic)
						} else {
							ps, rt, rt_ext, is_var := g.func_signature_parts(target_fid)
							g.register_extern_decl(sym, ps, rt, rt_ext, is_var)
						}
					} else {
						ps, rt, rt_ext, is_var := g.func_signature_parts(target_fid)
						g.register_extern_decl(sym, ps, rt, rt_ext, is_var)
					}
				}
			} else if sym.starts_with('C.') {
				sym = sym[2..]
			}
			t := g.fresh_tmp()
			g.fn_body.writeln('    ${t} = addr ${pir_sym(sym)}')
			return t, 'ptr'
		}
		else {
			pty := g.val_pir_type[vid] or { g.types.pir_scalar(v.typ) }
			if vid in g.assigned_vals && !g.types.is_aggregate(v.typ) {
				t := g.fresh_tmp()
				align := pir_scalar_align(pty, g.ptr_bytes)
				g.fn_body.writeln('    ${t} = load.${pty} %aslot_${vid}, align ${align}')
				return t, pty
			}
			return g.val_reg(vid), pty
		}
	}
}

// coerce_scalar converts a PIR scalar operand `op` of type `from_ty` into `to_ty`.
fn (mut g PirCodegen) coerce_scalar(op string, from_ty string, to_ty string, signed bool) !string {
	if from_ty == to_ty {
		return op
	}
	if to_ty == 'void' {
		return op
	}
	// ptr <-> int
	if from_ty == 'ptr' && pir_int_bits_of(to_ty) > 0 {
		if op == 'null' {
			return '0'
		}
		iptr_t := g.types.iptr_type()
		t := g.fresh_tmp()
		g.fn_body.writeln('    ${t} = ptrtoint.${iptr_t} ${op}')
		if to_ty == iptr_t {
			return t
		}
		t2 := g.fresh_tmp()
		g.fn_body.writeln('    ${t2} = icvt_u.${to_ty} ${t}')
		return t2
	}
	if pir_int_bits_of(from_ty) > 0 && to_ty == 'ptr' {
		if op == '0' {
			return 'null'
		}
		mut int_op := op
		iptr_t := g.types.iptr_type()
		if from_ty != iptr_t {
			int_op = g.coerce_scalar(op, from_ty, iptr_t, false)!
		}
		t := g.fresh_tmp()
		g.fn_body.writeln('    ${t} = inttoptr.ptr ${typed_cast_operand(int_op, iptr_t)}')
		return t
	}
	// int <-> int via portable HIR icvt_s / icvt_u with typed cast immediates
	fb := pir_int_bits_of(from_ty)
	tb := pir_int_bits_of(to_ty)
	if fb > 0 && tb > 0 {
		cast_op := typed_cast_operand(op, from_ty)
		t := g.fresh_tmp()
		icvt := if signed { 'icvt_s' } else { 'icvt_u' }
		g.fn_body.writeln('    ${t} = ${icvt}.${to_ty} ${cast_op}')
		return t
	}
	// float <-> float
	if from_ty in ['f16', 'f32', 'f64'] && to_ty in ['f16', 'f32', 'f64'] {
		cast_op := typed_cast_operand(op, from_ty)
		t := g.fresh_tmp()
		fw := if from_ty == 'f16' { 16 } else if from_ty == 'f32' { 32 } else { 64 }
		tw := if to_ty == 'f16' { 16 } else if to_ty == 'f32' { 32 } else { 64 }
		if tw > fw {
			g.fn_body.writeln('    ${t} = fpext.${to_ty} ${cast_op}')
		} else {
			g.fn_body.writeln('    ${t} = fptrunc.${to_ty} ${cast_op}')
		}
		return t
	}
	// int -> float
	if fb > 0 && to_ty in ['f16', 'f32', 'f64'] {
		cast_op := typed_cast_operand(op, from_ty)
		t := g.fresh_tmp()
		if signed {
			g.fn_body.writeln('    ${t} = sitofp.${to_ty} ${cast_op}')
		} else {
			g.fn_body.writeln('    ${t} = uitofp.${to_ty} ${cast_op}')
		}
		return t
	}
	// float -> int
	if from_ty in ['f16', 'f32', 'f64'] && tb > 0 {
		cast_op := typed_cast_operand(op, from_ty)
		t := g.fresh_tmp()
		if signed {
			g.fn_body.writeln('    ${t} = fptosi.${to_ty} ${cast_op}')
		} else {
			g.fn_body.writeln('    ${t} = fptoui.${to_ty} ${cast_op}')
		}
		return t
	}
	// Fallback: bitcast via equal width
	cast_op := typed_cast_operand(op, from_ty)
	t := g.fresh_tmp()
	g.fn_body.writeln('    ${t} = bitcast.${to_ty} ${cast_op}')
	return t
}

// load_scalar_from_agg loads the leading scalar bytes of an aggregate SSA slot
// as `dst_ty`, zero-extending if the aggregate is smaller than `sizeof(dst_ty)`.
fn (mut g PirCodegen) load_scalar_from_agg(vid int, dst_ty string) !string {
	v := g.m.values[vid]
	src_sz := g.m.type_size(v.typ)
	if src_sz <= 0 || dst_ty == 'void' {
		return zero_literal_for(dst_ty)
	}
	dst_sz := pir_scalar_align(dst_ty, g.ptr_bytes)
	slot_ptr := g.materialize_agg_ptr(vid, v.typ)!
	if src_sz >= dst_sz {
		t := g.fresh_tmp()
		g.fn_body.writeln('    ${t} = load.${dst_ty} ${slot_ptr}, align 1')
		return t
	}
	if src_sz in [1, 2, 4, 8] && (pir_int_bits_of(dst_ty) > 0 || dst_ty == 'ptr') {
		load_ty := match src_sz {
			1 { 'i8' }
			2 { 'i16' }
			4 { 'i32' }
			else { 'i64' }
		}
		t := g.fresh_tmp()
		g.fn_body.writeln('    ${t} = load.${load_ty} ${slot_ptr}, align 1')
		return g.coerce_scalar(t, load_ty, dst_ty, false)
	}
	tmp_slot := g.fresh_tmp()
	g.fn_body.writeln('    ${tmp_slot} = alloca.ptr ${dst_sz}, align ${dst_sz}')
	g.fn_body.writeln('    memset ${tmp_slot}, 0, ${dst_sz}, align ${dst_sz}')
	g.fn_body.writeln('    memcpy ${tmp_slot}, ${slot_ptr}, ${src_sz}, align 1')
	t := g.fresh_tmp()
	g.fn_body.writeln('    ${t} = load.${dst_ty} ${tmp_slot}, align ${dst_sz}')
	return t
}

fn (mut g PirCodegen) spill_scalar_to_agg_slot(op string, from_ty string, expect_tid ssa.TypeID) string {
	sz := g.m.type_size(expect_tid)
	scalar_sz := pir_scalar_align(from_ty, g.ptr_bytes)
	min_sz := if scalar_sz > 8 { scalar_sz } else { 8 }
	slot_sz := if sz > min_sz { sz } else { min_sz }
	slot_align := if scalar_sz > 8 { scalar_sz } else { 8 }
	slot := g.fresh_tmp()
	g.fn_body.writeln('    ${slot} = alloca.ptr ${slot_sz}, align ${slot_align}')
	g.fn_body.writeln('    memset ${slot}, 0, ${slot_sz}, align ${slot_align}')
	align := pir_scalar_align(from_ty, g.ptr_bytes)
	g.fn_body.writeln('    store.${from_ty} ${op}, ${slot}, align ${align}')
	return slot
}

fn (mut g PirCodegen) materialize_scalar_as(vid int, to_ty string, signed_hint bool) !string {
	if vid <= 0 || vid >= g.m.values.len {
		return zero_literal_for(to_ty)
	}
	v := g.m.values[vid]
	// Fast path for constants directly in target type.
	if v.kind == .constant {
		if to_ty == 'ptr' {
			ival := parse_ssa_int(v.name)
			if ival == 0 {
				return 'null'
			}
			t := g.fresh_tmp()
			g.fn_body.writeln('    ${t} = inttoptr.ptr ${ival}: ${g.types.iptr_type()}')
			return t
		}
		if to_ty == 'f16' {
			return format_f16_literal(parse_ssa_float(v.name))
		}
		if to_ty == 'f32' {
			return format_f32_literal(f32(parse_ssa_float(v.name)))
		}
		if to_ty == 'f64' {
			return format_f64_literal(parse_ssa_float(v.name))
		}
		if pir_int_bits_of(to_ty) > 0 {
			mut ival := parse_ssa_int(v.name)
			if g.types.is_bool(v.typ) {
				ival = if ival != 0 { 1 } else { 0 }
			}
			use_signed := if g.types.is_int(v.typ) { !g.types.is_unsigned(v.typ) } else { signed_hint }
			return format_int_for_pir(ival, to_ty, use_signed)
		}
	}
	if g.types.is_aggregate(v.typ)
		&& v.kind !in [.string_literal, .c_string_literal, .global, .func_ref] {
		return g.load_scalar_from_agg(vid, to_ty)
	}
	op, from_ty := g.materialize_scalar(vid)!
	src_signed := if g.types.is_int(v.typ) { !g.types.is_unsigned(v.typ) } else { signed_hint }
	return g.coerce_scalar(op, from_ty, to_ty, src_signed)
}

// materialize_agg_ptr returns a `ptr` SSA value pointing to the bytes of an aggregate ValueID.
fn (mut g PirCodegen) materialize_agg_ptr(vid int, expect_tid ssa.TypeID) !string {
	if vid <= 0 || vid >= g.m.values.len {
		sz := g.m.type_size(expect_tid)
		zsym := g.ensure_zero_buf(if sz > 0 { sz } else { 8 })
		t := g.fresh_tmp()
		g.fn_body.writeln('    ${t} = addr ${zsym}')
		return t
	}
	v := g.m.values[vid]
	match v.kind {
		.string_literal {
			tid := if g.types.is_aggregate(v.typ) { v.typ } else { expect_tid }
			sym := g.ensure_vstr(tid, v.name)
			t := g.fresh_tmp()
			g.fn_body.writeln('    ${t} = addr ${sym}')
			return t
		}
		.constant {
			is_zero := if g.types.is_float(v.typ) {
				math.f64_bits(parse_ssa_float(v.name)) == 0
			} else {
				parse_ssa_int(v.name) == 0
			}
			if is_zero {
				// Zero aggregate constant -> read-only zero buffer.
				sz := g.m.type_size(expect_tid)
				zsym := g.ensure_zero_buf(if sz > 0 { sz } else { 8 })
				t := g.fresh_tmp()
				g.fn_body.writeln('    ${t} = addr ${zsym}')
				return t
			}
			if g.types.is_aggregate(v.typ) {
				ival := parse_ssa_int(v.name)
				return g.spill_scalar_to_agg_slot('${ival}', 'i64', expect_tid)
			}
			op, from_ty := g.materialize_scalar(vid)!
			return g.spill_scalar_to_agg_slot(op, from_ty, expect_tid)
		}
		.global {
			op, _ := g.materialize_scalar(vid)!
			return op
		}
		else {
			if g.types.is_aggregate(v.typ) || g.types.is_ptr(v.typ) {
				op, from_ty := g.materialize_scalar(vid)!
				if from_ty == 'ptr' {
					return op
				}
				return g.coerce_scalar(op, from_ty, 'ptr', false)
			}
			// Scalar value being stored/used as an aggregate (e.g. small struct packed in int):
			// spill it to a stack slot.
			op, from_ty := g.materialize_scalar(vid)!
			return g.spill_scalar_to_agg_slot(op, from_ty, expect_tid)
		}
	}
}

// bind_scalar_result assigns a newly produced scalar value `expr_rhs` (of `pir_ty`)
// to ValueID `vid`, handling both normal SSA registers and `.assign`-tracked slots.
fn (mut g PirCodegen) bind_scalar_result(vid int, pir_ty string, inst_rhs string) {
	g.val_pir_type[vid] = pir_ty
	if vid in g.assigned_vals {
		t := g.fresh_tmp()
		align := pir_scalar_align(pir_ty, g.ptr_bytes)
		g.fn_body.writeln('    ${t} = ${inst_rhs}')
		g.fn_body.writeln('    store.${pir_ty} ${t}, %aslot_${vid}, align ${align}')
	} else {
		g.fn_body.writeln('    ${g.val_reg(vid)} = ${inst_rhs}')
	}
}

// bind_scalar_copy binds an already-materialized scalar operand `op` to ValueID `vid`.
fn (mut g PirCodegen) bind_scalar_copy(vid int, pir_ty string, op string) {
	g.val_pir_type[vid] = pir_ty
	if vid in g.assigned_vals {
		align := pir_scalar_align(pir_ty, g.ptr_bytes)
		g.fn_body.writeln('    store.${pir_ty} ${op}, %aslot_${vid}, align ${align}')
	} else {
		if op.starts_with('%') {
			g.fn_body.writeln('    ${g.val_reg(vid)} = copy.${pir_ty} ${op}')
		} else {
			g.fn_body.writeln('    ${g.val_reg(vid)} = const.${pir_ty} ${op}')
		}
	}
}

fn (mut g PirCodegen) materialize_cond_i8(vid int) !string {
	if vid > 0 && vid < g.m.values.len {
		v := g.m.values[vid]
		if v.kind == .constant {
			return if parse_ssa_int(v.name) != 0 { '1' } else { '0' }
		}
	}
	op, from_ty := g.materialize_scalar(vid)!
	if from_ty == 'i8' {
		if vid > 0 && vid < g.m.values.len && vid !in g.assigned_vals {
			v := g.m.values[vid]
			if v.kind == .instruction {
				ins := g.m.instrs[v.index]
				if ins.op in [.eq, .ne, .lt, .gt, .le, .ge, .ult, .ugt, .ule, .uge] {
					return op
				}
			}
		}
		t := g.fresh_tmp()
		g.fn_body.writeln('    ${t} = cmp_ne.i8 ${op}, 0')
		return t
	}
	if from_ty == 'ptr' {
		t := g.fresh_tmp()
		g.fn_body.writeln('    ${t} = cmp_ne.ptr ${op}, null')
		return t
	}
	if from_ty in ['f16', 'f32', 'f64'] {
		t := g.fresh_tmp()
		g.fn_body.writeln('    ${t} = fcmp_une.${from_ty} ${op}, 0.0')
		return t
	}
	t := g.fresh_tmp()
	g.fn_body.writeln('    ${t} = cmp_ne.${from_ty} ${op}, 0')
	return t
}

// emit_instruction emits PIR for one v.ssa.Instruction and returns true if it was a terminator.
fn (mut g PirCodegen) emit_instruction(vid int, instr ssa.Instruction) !bool {
	ops := instr.operands
	match instr.op {
		.alloca {
			elem_tid := g.m.type_store.types[instr.typ].elem_type
			align := valid_pir_align(g.m.type_align(elem_tid))
			if total_sz := g.hoisted_alloc[vid] {
				if total_sz > 0 {
					g.fn_body.writeln('    memset ${g.val_reg(vid)}, 0, ${total_sz}, align ${align}')
				}
				if vid in g.assigned_vals {
					p_align := pir_scalar_align('ptr', g.ptr_bytes)
					g.fn_body.writeln('    store.ptr ${g.val_reg(vid)}, %aslot_${vid}, align ${p_align}')
				}
			} else {
				// Dynamic alloca
				elem_sz := g.m.type_size(elem_tid)
				iptr_t := g.types.iptr_type()
				cnt := g.materialize_scalar_as(ops[0], iptr_t, false)!
				bytes_tmp := g.fresh_tmp()
				g.fn_body.writeln('    ${bytes_tmp} = mul.${iptr_t} ${cnt}, ${elem_sz}')
				ptr_reg := if vid in g.assigned_vals { g.fresh_tmp() } else { g.val_reg(vid) }
				g.val_pir_type[vid] = 'ptr'
				g.fn_body.writeln('    ${ptr_reg} = alloca_dyn ${bytes_tmp}, align ${align}')
				if vid in g.assigned_vals {
					p_align := pir_scalar_align('ptr', g.ptr_bytes)
					g.fn_body.writeln('    store.ptr ${ptr_reg}, %aslot_${vid}, align ${p_align}')
				}
				if vid !in g.assigned_vals {
					g.emit_dbg_declare(vid, 'local', elem_tid, instr.pos, 0, ptr_reg)
				}
				g.fn_body.writeln('    memset ${ptr_reg}, 0, ${bytes_tmp}, align ${align}')
			}
			return false
		}
		.heap_alloc {
			elem_tid := g.m.type_store.types[instr.typ].elem_type
			sz := g.m.type_size(elem_tid)
			alloc_sz := if sz > 0 { sz } else { 1 }
			g.need_calloc = true
			g.bind_scalar_result(vid, 'ptr', 'call @calloc(1, ${alloc_sz})')
			return false
		}
		.get_element_ptr {
			if ops.len < 2 {
				return false
			}
			base := g.materialize_scalar_as(ops[0], 'ptr', false)!
			iptr_t := g.types.iptr_type()
			off := g.materialize_scalar_as(ops[1], iptr_t, true)!
			g.bind_scalar_result(vid, 'ptr', 'ptr_add.${iptr_t} ${base}, ${off}')
			return false
		}
		.load {
			if ops.len < 1 {
				return false
			}
			ptr_val := g.m.values[ops[0]]
			if g.types.is_aggregate(instr.typ) {
				sz := g.m.type_size(instr.typ)
				align := valid_pir_align(g.m.type_align(instr.typ))
				src_ptr := if ptr_val.kind == .string_literal {
					g.materialize_agg_ptr(ops[0], instr.typ)!
				} else {
					g.materialize_scalar_as(ops[0], 'ptr', false)!
				}
				if sz > 0 {
					// Check whether source pointer points to a smaller type (matches arm64 aggregate_load_size).
					mut copy_sz := sz
					pt := g.m.type_store.types[ptr_val.typ]
					if pt.kind == .ptr_t && pt.elem_type > 0 {
						esz := g.m.type_size(pt.elem_type)
						if esz > 0 && esz < copy_sz {
							copy_sz = esz
						}
					}
					if copy_sz < sz {
						g.fn_body.writeln('    memset ${g.val_reg(vid)}, 0, ${sz}, align ${align}')
					}
					g.fn_body.writeln('    memmove ${g.val_reg(vid)}, ${src_ptr}, ${copy_sz}, align 1')
				}
			} else {
				pty := g.types.pir_scalar(instr.typ)
				src_ptr := g.materialize_scalar_as(ops[0], 'ptr', false)!
				// Use align 1 for safety on potentially unaligned packed/C struct fields.
				g.bind_scalar_result(vid, pty, 'load.${pty} ${src_ptr}, align 1')
			}
			return false
		}
		.store {
			if ops.len < 2 {
				return false
			}
			src_id := ops[0]
			dst_id := ops[1]
			src_val := g.m.values[src_id]
			dst_type := g.m.type_store.types[g.m.values[dst_id].typ]
			elem_tid := if dst_type.kind == .ptr_t && dst_type.elem_type > 0 {
				dst_type.elem_type
			} else {
				src_val.typ
			}
			dst_ptr := g.materialize_scalar_as(dst_id, 'ptr', false)!

			dest_is_agg := g.types.is_aggregate(elem_tid)
			dest_is_opaque := elem_tid <= 0 || g.types.is_void(elem_tid)
			if dest_is_agg || (dest_is_opaque && g.types.is_aggregate(src_val.typ)) {
				target_tid := if dest_is_agg { elem_tid } else { src_val.typ }
				dst_sz := g.m.type_size(target_tid)
				if dst_sz > 0 {
					if src_val.kind == .constant && parse_ssa_int(src_val.name) == 0 {
						g.fn_body.writeln('    memset ${dst_ptr}, 0, ${dst_sz}, align 1')
					} else if g.types.is_aggregate(src_val.typ) && src_val.kind != .constant {
						src_sz := g.m.type_size(src_val.typ)
						copy_sz := if src_sz > 0 && src_sz < dst_sz { src_sz } else { dst_sz }
						if copy_sz < dst_sz {
							g.fn_body.writeln('    memset ${dst_ptr}, 0, ${dst_sz}, align 1')
						}
						src_ptr := g.materialize_agg_ptr(src_id, src_val.typ)!
						g.fn_body.writeln('    memmove ${dst_ptr}, ${src_ptr}, ${copy_sz}, align 1')
					} else {
						src_ptr := g.materialize_agg_ptr(src_id, target_tid)!
						g.fn_body.writeln('    memmove ${dst_ptr}, ${src_ptr}, ${dst_sz}, align 1')
					}
				}
			} else {
				store_tid := if !dest_is_opaque { elem_tid } else { src_val.typ }
				pty := g.types.pir_scalar(store_tid)
				val_op := g.materialize_scalar_as(src_id, pty, !g.types.is_unsigned(store_tid))!
				g.fn_body.writeln('    store.${pty} ${val_op}, ${dst_ptr}, align 1')
			}
			return false
		}
		.add, .sub, .mul, .sdiv, .srem, .udiv, .urem, .and_, .or_, .xor, .shl, .ashr, .lshr {
			if ops.len < 2 {
				return false
			}
			// Redirect float-typed integer opcodes (e.g. unary float minus `0 - x`) to FP ops.
			if g.types.is_float(instr.typ)
				&& instr.op in [.add, .sub, .mul, .sdiv, .udiv, .srem, .urem] {
				fop := match instr.op {
					.add { ssa.OpCode.fadd }
					.sub { ssa.OpCode.fsub }
					.mul { ssa.OpCode.fmul }
					.sdiv, .udiv { ssa.OpCode.fdiv }
					else { ssa.OpCode.frem }
				}
				g.emit_float_binop(vid, fop, instr.typ, ops[0], ops[1])!
				return false
			}
			res_ty := g.types.pir_scalar(instr.typ)
			lhs_tid := g.m.values[ops[0]].typ
			rhs_tid := g.m.values[ops[1]].typ

			// Pointer arithmetic in v.ssa (`add ptr, int` or `sub ptr, int`).
			if res_ty == 'ptr' || g.types.is_ptr(lhs_tid) || g.types.is_ptr(rhs_tid) {
				iptr_t := g.types.iptr_type()
				if instr.op == .add && g.types.is_ptr(lhs_tid) && !g.types.is_ptr(rhs_tid)
					&& res_ty == 'ptr' {
					base := g.materialize_scalar_as(ops[0], 'ptr', false)!
					off := g.materialize_scalar_as(ops[1], iptr_t, true)!
					g.bind_scalar_result(vid, 'ptr', 'ptr_add.${iptr_t} ${base}, ${off}')
					return false
				}
				if instr.op == .sub && g.types.is_ptr(lhs_tid) && !g.types.is_ptr(rhs_tid)
					&& res_ty == 'ptr' {
					base := g.materialize_scalar_as(ops[0], 'ptr', false)!
					off := g.materialize_scalar_as(ops[1], iptr_t, true)!
					neg_off := g.fresh_tmp()
					g.fn_body.writeln('    ${neg_off} = neg.${iptr_t} ${off}')
					g.bind_scalar_result(vid, 'ptr', 'ptr_add.${iptr_t} ${base}, ${neg_off}')
					return false
				}
				// General pointer/int arithmetic: convert through iptr_t.
				work_ty := if res_ty == 'ptr' { iptr_t } else { res_ty }
				lhs := g.materialize_scalar_as(ops[0], work_ty, false)!
				rhs := g.materialize_scalar_as(ops[1], work_ty, false)!
				pir_op := ssa_int_op_to_pir(instr.op)
				if res_ty == 'ptr' {
					tmp := g.fresh_tmp()
					g.fn_body.writeln('    ${tmp} = ${pir_op}.${work_ty} ${lhs}, ${rhs}')
					g.bind_scalar_result(vid, 'ptr', 'inttoptr.ptr ${tmp}')
				} else {
					g.bind_scalar_result(vid, work_ty, '${pir_op}.${work_ty} ${lhs}, ${rhs}')
				}
				return false
			}

			// Narrow-integer shifts (i8/i16): PIR shifts mask shift count mod width,
			// whereas V/C promotes narrow integer shifts to i32 before truncating back.
			if instr.op in [.shl, .lshr, .ashr] && res_ty in ['i8', 'i16'] {
				lhs_narrow := g.materialize_scalar_as(ops[0], res_ty, instr.op == .ashr)!
				lhs32 := g.coerce_scalar(lhs_narrow, res_ty, 'i32', instr.op == .ashr)!
				rhs_pty := g.types.pir_scalar(rhs_tid)
				rhs32 := if rhs_pty in ['i8', 'i16'] {
					rn := g.materialize_scalar_as(ops[1], rhs_pty, false)!
					g.coerce_scalar(rn, rhs_pty, 'i32', false)!
				} else {
					g.materialize_scalar_as(ops[1], 'i32', false)!
				}
				pir_op := ssa_int_op_to_pir(instr.op)
				sh_tmp := g.fresh_tmp()
				g.fn_body.writeln('    ${sh_tmp} = ${pir_op}.i32 ${lhs32}, ${rhs32}')
				g.bind_scalar_result(vid, res_ty, 'trunc.${res_ty} ${sh_tmp}')
				return false
			}

			signed := instr.op !in [.udiv, .urem, .lshr] && !g.types.is_unsigned(instr.typ)
			rhs_signed := if instr.op in [.shl, .lshr, .ashr] { false } else { signed }
			lhs := g.materialize_scalar_as(ops[0], res_ty, signed)!
			rhs := g.materialize_scalar_as(ops[1], res_ty, rhs_signed)!
			pir_op := ssa_int_op_to_pir(instr.op)
			g.bind_scalar_result(vid, res_ty, '${pir_op}.${res_ty} ${lhs}, ${rhs}')
			return false
		}
		.fadd, .fsub, .fmul, .fdiv, .frem {
			if ops.len < 2 {
				return false
			}
			g.emit_float_binop(vid, instr.op, instr.typ, ops[0], ops[1])!
			return false
		}
		.neg {
			if ops.len < 1 {
				return false
			}
			res_ty := g.types.pir_scalar(instr.typ)
			if res_ty in ['f16', 'f32', 'f64'] {
				src := g.materialize_scalar_as(ops[0], res_ty, true)!
				g.bind_scalar_result(vid, res_ty, 'fneg.${res_ty} ${src}')
			} else {
				work_ty := if res_ty == 'ptr' { g.types.iptr_type() } else { res_ty }
				src := g.materialize_scalar_as(ops[0], work_ty, true)!
				g.bind_scalar_result(vid, work_ty, 'neg.${work_ty} ${src}')
			}
			return false
		}
		.eq, .ne, .lt, .gt, .le, .ge, .ult, .ugt, .ule, .uge {
			if ops.len < 2 {
				return false
			}
			g.emit_compare(vid, instr)!
			return false
		}
		.trunc, .sext, .zext, .fptoui, .fptosi, .uitofp, .sitofp, .bitcast {
			if ops.len < 1 {
				return false
			}
			g.emit_cast(vid, instr)!
			return false
		}
		.select {
			if ops.len < 3 {
				return false
			}
			cond_i8 := g.materialize_cond_i8(ops[0])!
			if g.types.is_aggregate(instr.typ) {
				sz := g.m.type_size(instr.typ)
				align := valid_pir_align(g.m.type_align(instr.typ))
				t_ptr := g.materialize_agg_ptr(ops[1], instr.typ)!
				f_ptr := g.materialize_agg_ptr(ops[2], instr.typ)!
				chosen := g.fresh_tmp()
				g.fn_body.writeln('    ${chosen} = select.ptr ${cond_i8}, ${t_ptr}, ${f_ptr}')
				if sz > 0 {
					g.fn_body.writeln('    memmove ${g.val_reg(vid)}, ${chosen}, ${sz}, align ${align}')
				}
			} else {
				res_ty := g.types.pir_scalar(instr.typ)
				signed := !g.types.is_unsigned(instr.typ)
				tv := g.materialize_scalar_as(ops[1], res_ty, signed)!
				fv := g.materialize_scalar_as(ops[2], res_ty, signed)!
				g.bind_scalar_result(vid, res_ty, 'select.${res_ty} ${cond_i8}, ${tv}, ${fv}')
			}
			return false
		}
		.assign {
			if ops.len < 2 {
				return false
			}
			dst_id := ops[0]
			src_id := ops[1]
			dtid := g.m.values[dst_id].typ
			if g.types.is_aggregate(dtid) {
				sz := g.m.type_size(dtid)
				align := valid_pir_align(g.m.type_align(dtid))
				if sz > 0 {
					src_ptr := g.materialize_agg_ptr(src_id, dtid)!
					g.fn_body.writeln('    memmove ${g.val_reg(dst_id)}, ${src_ptr}, ${sz}, align ${align}')
				}
			} else if !g.types.is_void(dtid) {
				pty := g.types.pir_scalar(dtid)
				src_op := g.materialize_scalar_as(src_id, pty, !g.types.is_unsigned(dtid))!
				align := pir_scalar_align(pty, g.ptr_bytes)
				g.fn_body.writeln('    store.${pty} ${src_op}, %aslot_${dst_id}, align ${align}')
			}
			return false
		}
		.inline_string_init {
			// Build V string struct { str: ptr, len: i32, is_lit: i32 } into %v<vid>.
			if ops.len >= 2 {
				sz := g.m.type_size(instr.typ)
				align := valid_pir_align(g.m.type_align(instr.typ))
				if sz > 0 {
					g.fn_body.writeln('    memset ${g.val_reg(vid)}, 0, ${sz}, align ${align}')
				}
				str_p := g.materialize_scalar_as(ops[0], 'ptr', false)!
				g.fn_body.writeln('    store.ptr ${str_p}, ${g.val_reg(vid)}, align ${g.ptr_bytes}')
				len_off := g.m.struct_field_offset(instr.typ, 1)
				if len_off >= 0 {
					lp := g.fresh_tmp()
					g.fn_body.writeln('    ${lp} = ptr_add.${g.types.iptr_type()} ${g.val_reg(vid)}, ${len_off}')
					st := g.m.type_store.types[instr.typ]
					mut len_ty := 'i32'
					mut len_align := 4
					if st.kind == .struct_t && st.fields.len > 1 {
						len_tid := st.fields[1]
						len_sz := g.m.type_size(len_tid)
						if len_sz > 0 {
							len_align = valid_pir_align(len_sz)
							len_ty = match len_sz {
								1 { 'i8' }
								2 { 'i16' }
								8 { 'i64' }
								else { 'i32' }
							}
						}
					}
					len_v := g.materialize_scalar_as(ops[1], len_ty, true)!
					g.fn_body.writeln('    store.${len_ty} ${len_v}, ${lp}, align ${len_align}')
				}
			}
			return false
		}
		.extractvalue {
			if ops.len >= 2 {
				agg_id := ops[0]
				agg_tid := g.m.values[agg_id].typ
				idx := int(parse_ssa_int(g.m.values[ops[1]].name))
				agg_ptr := g.materialize_agg_ptr(agg_id, agg_tid)!
				mut off := 0
				at := g.m.type_store.types[agg_tid]
				if at.kind == .struct_t {
					off = g.m.struct_field_offset(agg_tid, idx)
				} else if at.kind == .array_t {
					off = idx * g.m.type_size(at.elem_type)
				}
				fp := g.fresh_tmp()
				g.fn_body.writeln('    ${fp} = ptr_add.${g.types.iptr_type()} ${agg_ptr}, ${off}')
				if g.types.is_aggregate(instr.typ) {
					sz := g.m.type_size(instr.typ)
					if sz > 0 {
						g.fn_body.writeln('    memcpy ${g.val_reg(vid)}, ${fp}, ${sz}, align 1')
					}
				} else {
					pty := g.types.pir_scalar(instr.typ)
					g.bind_scalar_result(vid, pty, 'load.${pty} ${fp}, align 1')
				}
			}
			return false
		}
		.insertvalue {
			if ops.len >= 3 {
				agg_id := ops[0]
				val_id := ops[1]
				idx := int(parse_ssa_int(g.m.values[ops[2]].name))
				sz := g.m.type_size(instr.typ)
				if sz > 0 {
					src_ptr := g.materialize_agg_ptr(agg_id, instr.typ)!
					g.fn_body.writeln('    memmove ${g.val_reg(vid)}, ${src_ptr}, ${sz}, align 1')
				}
				mut off := 0
				mut ftid := g.m.values[val_id].typ
				at := g.m.type_store.types[instr.typ]
				if at.kind == .struct_t {
					off = g.m.struct_field_offset(instr.typ, idx)
					if idx >= 0 && idx < at.fields.len {
						ftid = at.fields[idx]
					}
				} else if at.kind == .array_t {
					off = idx * g.m.type_size(at.elem_type)
					ftid = at.elem_type
				}
				fp := g.fresh_tmp()
				g.fn_body.writeln('    ${fp} = ptr_add.${g.types.iptr_type()} ${g.val_reg(vid)}, ${off}')
				if g.types.is_aggregate(ftid) {
					fsz := g.m.type_size(ftid)
					if fsz > 0 {
						vp := g.materialize_agg_ptr(val_id, ftid)!
						g.fn_body.writeln('    memcpy ${fp}, ${vp}, ${fsz}, align 1')
					}
				} else {
					pty := g.types.pir_scalar(ftid)
					vop := g.materialize_scalar_as(val_id, pty, !g.types.is_unsigned(ftid))!
					g.fn_body.writeln('    store.${pty} ${vop}, ${fp}, align 1')
				}
			}
			return false
		}
		.struct_init {
			// Struct init is normally lowered by v.ssa into field stores; zero slot if emitted directly.
			if g.types.is_aggregate(instr.typ) {
				sz := g.m.type_size(instr.typ)
				if sz > 0 {
					align := valid_pir_align(g.m.type_align(instr.typ))
					g.fn_body.writeln('    memset ${g.val_reg(vid)}, 0, ${sz}, align ${align}')
				}
			}
			return false
		}
		.fence {
			g.fn_body.writeln('    fence [seq_cst]')
			return false
		}
		.atomic_load {
			if ops.len < 1 {
				return false
			}
			pty := g.types.pir_scalar(instr.typ)
			ptr_op := g.materialize_scalar_as(ops[0], 'ptr', false)!
			g.bind_scalar_result(vid, pty, 'atomic_load.${pty} ${ptr_op} [seq_cst]')
			return false
		}
		.atomic_store {
			if ops.len < 2 {
				return false
			}
			val_id := ops[0]
			ptr_id := ops[1]
			ptr_t := g.m.type_store.types[g.m.values[ptr_id].typ]
			elem_tid := if ptr_t.kind == .ptr_t && ptr_t.elem_type > 0 {
				ptr_t.elem_type
			} else {
				g.m.values[val_id].typ
			}
			pty := g.types.pir_scalar(elem_tid)
			vop := g.materialize_scalar_as(val_id, pty, !g.types.is_unsigned(elem_tid))!
			pop := g.materialize_scalar_as(ptr_id, 'ptr', false)!
			g.fn_body.writeln('    atomic_store.${pty} ${vop}, ${pop} [seq_cst]')
			return false
		}
		.atomic_xchg, .atomic_add, .atomic_sub {
			if ops.len < 2 {
				return false
			}
			pty := g.types.pir_scalar(instr.typ)
			pop := g.materialize_scalar_as(ops[0], 'ptr', false)!
			rmw_op := match instr.op {
				.atomic_xchg { 'xchg' }
				.atomic_add { 'add' }
				else { 'sub' }
			}
			if pty == 'ptr' && instr.op in [.atomic_add, .atomic_sub] {
				iptr_t := g.types.iptr_type()
				delta := g.materialize_scalar_as(ops[1], iptr_t, true)!
				old_int := g.fresh_tmp()
				g.fn_body.writeln('    ${old_int} = atomic_rmw.${rmw_op}.${iptr_t} ${pop}, ${delta} [seq_cst]')
				g.bind_scalar_result(vid, 'ptr', 'inttoptr.ptr ${old_int}')
				return false
			}
			vop := g.materialize_scalar_as(ops[1], pty, !g.types.is_unsigned(instr.typ))!
			g.bind_scalar_result(vid, pty, 'atomic_rmw.${rmw_op}.${pty} ${pop}, ${vop} [seq_cst]')
			return false
		}
		.cmpxchg {
			if ops.len < 3 {
				return false
			}
			pty := g.types.pir_scalar(instr.typ)
			pop := g.materialize_scalar_as(ops[0], 'ptr', false)!
			exp := g.materialize_scalar_as(ops[1], pty, !g.types.is_unsigned(instr.typ))!
			des := g.materialize_scalar_as(ops[2], pty, !g.types.is_unsigned(instr.typ))!
			ok_tmp := g.fresh_tmp()
			old_tmp := g.fresh_tmp()
			g.fn_body.writeln('    ${old_tmp}, ${ok_tmp} = atomic_cmpxchg.${pty} ${pop}, ${exp}, ${des} [seq_cst, seq_cst]')
			g.bind_scalar_copy(vid, pty, old_tmp)
			return false
		}
		.call, .call_indirect, .call_sret {
			g.emit_call(vid, instr)!
			return false
		}
		.ret {
			if g.cur_has_retbuf {
				sz := g.m.type_size(g.cur_ret_tid)
				align := valid_pir_align(g.m.type_align(g.cur_ret_tid))
				if sz > 0 {
					if ops.len > 0 && ops[0] > 0 {
						src_ptr := g.materialize_agg_ptr(ops[0], g.cur_ret_tid)!
						g.fn_body.writeln('    memcpy %sret, ${src_ptr}, ${sz}, align ${align}')
					} else {
						g.fn_body.writeln('    memset %sret, 0, ${sz}, align ${align}')
					}
				}
				g.fn_body.writeln('    ret')
			} else if g.types.is_void(g.cur_ret_tid) {
				g.fn_body.writeln('    ret')
			} else {
				ret_ty := g.types.pir_scalar(g.cur_ret_tid)
				if ops.len > 0 && ops[0] > 0 {
					rv := g.materialize_scalar_as(ops[0], ret_ty, !g.types.is_unsigned(g.cur_ret_tid))!
					g.fn_body.writeln('    ret ${rv}')
				} else {
					g.fn_body.writeln('    ret ${zero_literal_for(ret_ty)}')
				}
			}
			return true
		}
		.jmp {
			if ops.len < 1 {
				g.fn_body.writeln('    unreachable')
				return true
			}
			dst := int(ops[0])
			args := g.build_edge_args(g.cur_blk_id, dst)!
			g.fn_body.writeln('    jmp ${g.blk_label(dst)}${args}')
			return true
		}
		.br {
			if ops.len < 3 {
				g.fn_body.writeln('    unreachable')
				return true
			}
			cond_i8 := g.materialize_cond_i8(ops[0])!
			t_blk := int(ops[1])
			f_blk := int(ops[2])
			t_args := g.build_edge_args(g.cur_blk_id, t_blk)!
			f_args := g.build_edge_args(g.cur_blk_id, f_blk)!
			g.fn_body.writeln('    br ${cond_i8}, ${g.blk_label(t_blk)}${t_args}, ${g.blk_label(f_blk)}${f_args}')
			return true
		}
		.switch_ {
			if ops.len < 2 {
				g.fn_body.writeln('    unreachable')
				return true
			}
			cond_tid := g.m.values[ops[0]].typ
			mut cond_ty := g.types.pir_scalar(cond_tid)
			if pir_int_bits_of(cond_ty) == 0 {
				cond_ty = g.types.iptr_type()
			}
			cond_op := g.materialize_scalar_as(ops[0], cond_ty, !g.types.is_unsigned(cond_tid))!
			def_blk := int(ops[1])
			def_args := g.build_edge_args(g.cur_blk_id, def_blk)!

			cond_signed := !g.types.is_unsigned(cond_tid)
			mut seen_cases := map[i64]bool{}
			mut case_lines := []string{}
			for oi := 2; oi + 1 < ops.len; oi += 2 {
				cval := truncate_int_for_pir(parse_ssa_int(g.m.values[ops[oi]].name), cond_ty, cond_signed)
				if cval in seen_cases {
					continue
				}
				seen_cases[cval] = true
				target_blk := int(ops[oi + 1])
				t_args := g.build_edge_args(g.cur_blk_id, target_blk)!
				case_lines << '        .case ${format_int_for_pir(cval, cond_ty, cond_signed)}, ${g.blk_label(target_blk)}${t_args}'
			}
			if case_lines.len == 0 {
				g.fn_body.writeln('    jmp ${g.blk_label(def_blk)}${def_args}')
			} else {
				g.fn_body.writeln('    switch.${cond_ty} ${cond_op}, ${g.blk_label(def_blk)}${def_args}')
				for cl in case_lines {
					g.fn_body.writeln(cl)
				}
				g.fn_body.writeln('    .endswitch')
			}
			return true
		}
		.unreachable {
			g.fn_body.writeln('    trap')
			return true
		}
		.inline_asm {
			return error('v-pir: inline `asm` blocks are not supported by PIR v1.0.0 (docs/PIR.md §1.3)')
		}
		.go_call, .spawn_call {
			return error('v-pir: raw `${instr.op}` instruction not lowered to pthread call')
		}
		.phi {
			return false
		}
	}
}

fn ssa_int_op_to_pir(op ssa.OpCode) string {
	return match op {
		.add { 'add' }
		.sub { 'sub' }
		.mul { 'mul' }
		.sdiv { 'div_s' }
		.srem { 'rem_s' }
		.udiv { 'div_u' }
		.urem { 'rem_u' }
		.and_ { 'and' }
		.or_ { 'or' }
		.xor { 'xor' }
		.shl { 'shl' }
		.ashr { 'sar' }
		.lshr { 'shr' }
		else { 'add' }
	}
}

fn (mut g PirCodegen) emit_float_binop(vid int, op ssa.OpCode, res_tid ssa.TypeID, lhs_id int, rhs_id int) ! {
	mut fty := g.types.pir_scalar(res_tid)
	if fty !in ['f16', 'f32', 'f64'] {
		fty = 'f64'
	}
	lhs := g.materialize_scalar_as(lhs_id, fty, true)!
	rhs := g.materialize_scalar_as(rhs_id, fty, true)!
	if op == .frem {
		if fty == 'f32' {
			g.need_fmodf = true
			g.bind_scalar_result(vid, 'f32', 'call @fmodf(${lhs}, ${rhs})')
		} else {
			g.need_fmod = true
			l64 := if fty == 'f64' { lhs } else { g.coerce_scalar(lhs, fty, 'f64', true)! }
			r64 := if fty == 'f64' { rhs } else { g.coerce_scalar(rhs, fty, 'f64', true)! }
			res64 := g.fresh_tmp()
			g.fn_body.writeln('    ${res64} = call @fmod(${l64}, ${r64})')
			final_v := if fty == 'f64' { res64 } else { g.coerce_scalar(res64, 'f64', fty, true)! }
			g.bind_scalar_copy(vid, fty, final_v)
		}
		return
	}
	pir_op := match op {
		.fadd { 'fadd' }
		.fsub { 'fsub' }
		.fmul { 'fmul' }
		else { 'fdiv' }
	}
	g.bind_scalar_result(vid, fty, '${pir_op}.${fty} ${lhs}, ${rhs}')
}

fn (mut g PirCodegen) emit_compare(vid int, instr ssa.Instruction) ! {
	lhs_id := instr.operands[0]
	rhs_id := instr.operands[1]
	lhs_tid := g.m.values[lhs_id].typ
	rhs_tid := g.m.values[rhs_id].typ

	mut cmp_res := ''
	if g.types.is_float(lhs_tid) || g.types.is_float(rhs_tid) {
		mut fty := 'f64'
		if g.types.pir_scalar(lhs_tid) == 'f32' && g.types.pir_scalar(rhs_tid) == 'f32' {
			fty = 'f32'
		}
		lhs := g.materialize_scalar_as(lhs_id, fty, true)!
		rhs := g.materialize_scalar_as(rhs_id, fty, true)!
		fop := match instr.op {
			.eq { 'fcmp_oeq' }
			.ne { 'fcmp_une' }
			.lt, .ult { 'fcmp_olt' }
			.gt, .ugt { 'fcmp_ogt' }
			.le, .ule { 'fcmp_ole' }
			else { 'fcmp_oge' }
		}
		cmp_res = g.fresh_tmp()
		g.fn_body.writeln('    ${cmp_res} = ${fop}.${fty} ${lhs}, ${rhs}')
	} else if g.types.is_ptr(lhs_tid) || g.types.is_ptr(rhs_tid) {
		lhs := g.materialize_scalar_as(lhs_id, 'ptr', false)!
		rhs := g.materialize_scalar_as(rhs_id, 'ptr', false)!
		pop := match instr.op {
			.eq { 'cmp_eq' }
			.ne { 'cmp_ne' }
			.lt, .ult { 'cmp_lt_u' }
			.gt, .ugt { 'cmp_gt_u' }
			.le, .ule { 'cmp_le_u' }
			else { 'cmp_ge_u' }
		}
		cmp_res = g.fresh_tmp()
		g.fn_body.writeln('    ${cmp_res} = ${pop}.ptr ${lhs}, ${rhs}')
	} else {
		lb := g.types.int_bits(lhs_tid)
		rb := g.types.int_bits(rhs_tid)
		wb := if lb >= rb { lb } else { rb }
		ity := match wb {
			8 { 'i8' }
			16 { 'i16' }
			32 { 'i32' }
			128 { 'i128' }
			else { 'i64' }
		}
		is_uns := instr.op in [.ult, .ugt, .ule, .uge]
			|| (instr.op in [.eq, .ne] && g.types.is_unsigned(lhs_tid) && g.types.is_unsigned(rhs_tid))
		lhs := g.materialize_scalar_as(lhs_id, ity, !is_uns)!
		rhs := g.materialize_scalar_as(rhs_id, ity, !is_uns)!
		iop := match instr.op {
			.eq { 'cmp_eq' }
			.ne { 'cmp_ne' }
			.lt { 'cmp_lt_s' }
			.gt { 'cmp_gt_s' }
			.le { 'cmp_le_s' }
			.ge { 'cmp_ge_s' }
			.ult { 'cmp_lt_u' }
			.ugt { 'cmp_gt_u' }
			.ule { 'cmp_le_u' }
			else { 'cmp_ge_u' }
		}
		cmp_res = g.fresh_tmp()
		g.fn_body.writeln('    ${cmp_res} = ${iop}.${ity} ${lhs}, ${rhs}')
	}

	res_ty := g.types.pir_scalar(instr.typ)
	if res_ty == 'i8' {
		g.bind_scalar_copy(vid, 'i8', cmp_res)
	} else {
		ext := g.coerce_scalar(cmp_res, 'i8', res_ty, false)!
		g.bind_scalar_copy(vid, res_ty, ext)
	}
}

fn (mut g PirCodegen) emit_cast(vid int, instr ssa.Instruction) ! {
	src_id := instr.operands[0]
	src_tid := g.m.values[src_id].typ
	dst_tid := instr.typ

	if g.types.is_aggregate(dst_tid) {
		sz := g.m.type_size(dst_tid)
		if sz > 0 {
			src_ptr := g.materialize_agg_ptr(src_id, dst_tid)!
			g.fn_body.writeln('    memcpy ${g.val_reg(vid)}, ${src_ptr}, ${sz}, align 1')
		}
		return
	}

	dst_ty := g.types.pir_scalar(dst_tid)
	src_val := g.m.values[src_id]
	if g.types.is_aggregate(src_tid)
		&& src_val.kind !in [.string_literal, .c_string_literal, .global, .func_ref, .constant] {
		loaded := g.load_scalar_from_agg(src_id, dst_ty)!
		if instr.op == .trunc && g.types.is_bool(dst_tid) && dst_ty == 'i8' {
			g.bind_scalar_result(vid, 'i8', 'and.i8 ${loaded}, 1')
		} else {
			g.bind_scalar_copy(vid, dst_ty, loaded)
		}
		return
	}
	src_op, src_ty := g.materialize_scalar(src_id)!

	match instr.op {
		.trunc {
			if src_ty == dst_ty {
				if g.types.is_bool(dst_tid) {
					g.bind_scalar_result(vid, 'i8', 'and.i8 ${src_op}, 1')
				} else {
					g.bind_scalar_copy(vid, dst_ty, src_op)
				}
			} else if pir_int_bits_of(src_ty) > 0 && pir_int_bits_of(dst_ty) > 0 {
				if pir_int_bits_of(dst_ty) < pir_int_bits_of(src_ty) {
					cast_op := typed_cast_operand(src_op, src_ty)
					if g.types.is_bool(dst_tid) {
						t := g.fresh_tmp()
						g.fn_body.writeln('    ${t} = trunc.i8 ${cast_op}')
						g.bind_scalar_result(vid, 'i8', 'and.i8 ${t}, 1')
					} else {
						g.bind_scalar_result(vid, dst_ty, 'trunc.${dst_ty} ${cast_op}')
					}
				} else {
					v := g.coerce_scalar(src_op, src_ty, dst_ty, false)!
					g.bind_scalar_copy(vid, dst_ty, v)
				}
			} else {
				v := g.coerce_scalar(src_op, src_ty, dst_ty, false)!
				g.bind_scalar_copy(vid, dst_ty, v)
			}
		}
		.sext {
			// For i1 -> wider int, V zero-extends booleans (0 or 1), matching wasm/arm64.
			is_src_bool := g.types.is_bool(src_tid)
			v := g.coerce_scalar(src_op, src_ty, dst_ty, !is_src_bool)!
			g.bind_scalar_copy(vid, dst_ty, v)
		}
		.zext {
			mut work_op := src_op
			if g.types.is_bool(src_tid) && src_ty == 'i8' {
				t := g.fresh_tmp()
				g.fn_body.writeln('    ${t} = and.i8 ${src_op}, 1')
				work_op = t
			}
			v := g.coerce_scalar(work_op, src_ty, dst_ty, false)!
			g.bind_scalar_copy(vid, dst_ty, v)
		}
		.fptosi {
			mut fop := src_op
			mut fty := src_ty
			if fty !in ['f16', 'f32', 'f64'] {
				fop = g.coerce_scalar(src_op, src_ty, 'f64', true)!
				fty = 'f64'
			}
			cast_op := typed_cast_operand(fop, fty)
			if pir_int_bits_of(dst_ty) > 0 {
				g.bind_scalar_result(vid, dst_ty, 'fptosi.${dst_ty} ${cast_op}')
			} else {
				t := g.fresh_tmp()
				g.fn_body.writeln('    ${t} = fptosi.i64 ${cast_op}')
				v := g.coerce_scalar(t, 'i64', dst_ty, true)!
				g.bind_scalar_copy(vid, dst_ty, v)
			}
		}
		.fptoui {
			mut fop := src_op
			mut fty := src_ty
			if fty !in ['f16', 'f32', 'f64'] {
				fop = g.coerce_scalar(src_op, src_ty, 'f64', true)!
				fty = 'f64'
			}
			cast_op := typed_cast_operand(fop, fty)
			if pir_int_bits_of(dst_ty) > 0 {
				g.bind_scalar_result(vid, dst_ty, 'fptoui.${dst_ty} ${cast_op}')
			} else {
				t := g.fresh_tmp()
				g.fn_body.writeln('    ${t} = fptoui.i64 ${cast_op}')
				v := g.coerce_scalar(t, 'i64', dst_ty, false)!
				g.bind_scalar_copy(vid, dst_ty, v)
			}
		}
		.sitofp {
			mut iop := src_op
			mut ity := src_ty
			if pir_int_bits_of(ity) == 0 {
				iop = g.coerce_scalar(src_op, src_ty, 'i64', true)!
				ity = 'i64'
			}
			cast_op := typed_cast_operand(iop, ity)
			g.bind_scalar_result(vid, dst_ty, 'sitofp.${dst_ty} ${cast_op}')
		}
		.uitofp {
			mut iop := src_op
			mut ity := src_ty
			if pir_int_bits_of(ity) == 0 {
				iop = g.coerce_scalar(src_op, src_ty, 'i64', false)!
				ity = 'i64'
			}
			cast_op := typed_cast_operand(iop, ity)
			g.bind_scalar_result(vid, dst_ty, 'uitofp.${dst_ty} ${cast_op}')
		}
		.bitcast {
			if src_ty == dst_ty {
				g.bind_scalar_copy(vid, dst_ty, src_op)
			} else if src_ty in ['f16', 'f32', 'f64'] && dst_ty in ['f16', 'f32', 'f64'] {
				// v.ssa lowers f32 <-> f64 conversions as .bitcast (see arm64/gen.v:1362).
				v := g.coerce_scalar(src_op, src_ty, dst_ty, true)!
				g.bind_scalar_copy(vid, dst_ty, v)
			} else if (src_ty == 'f32' && dst_ty == 'i32') || (src_ty == 'i32' && dst_ty == 'f32')
				|| (src_ty == 'f64' && dst_ty == 'i64') || (src_ty == 'i64' && dst_ty == 'f64')
				|| (src_ty == 'f16' && dst_ty == 'i16') || (src_ty == 'i16' && dst_ty == 'f16') {
				cast_op := typed_cast_operand(src_op, src_ty)
				g.bind_scalar_result(vid, dst_ty, 'bitcast.${dst_ty} ${cast_op}')
			} else {
				src_signed := g.types.is_int(src_tid) && !g.types.is_unsigned(src_tid)
				v := g.coerce_scalar(src_op, src_ty, dst_ty, src_signed)!
				g.bind_scalar_copy(vid, dst_ty, v)
			}
		}
		else {}
	}
}

fn (mut g PirCodegen) emit_call(vid int, instr ssa.Instruction) ! {
	ops := instr.operands
	if ops.len < 1 {
		return
	}
	callee_id := ops[0]
	callee_val := g.m.values[callee_id]
	is_indirect := instr.op == .call_indirect

	// Direct C libm IEEE 754 math calls -> native PIR FP instructions.
	if !is_indirect && callee_val.kind == .func_ref {
		target_fid := g.resolve_func_ref_in_fn(g.cur_fid, callee_val)
		if target_fid >= 0 && g.fn_is_extern[target_fid] && g.types.is_float(instr.typ) {
			csym := g.fn_pir_sym[target_fid]
			if ops.len == 2 {
				mut fp_op := ''
				mut fp_ty := ''
				match csym {
					'sqrt' { fp_op, fp_ty = 'fsqrt', 'f64' }
					'sqrtf' { fp_op, fp_ty = 'fsqrt', 'f32' }
					'floor' { fp_op, fp_ty = 'floor', 'f64' }
					'floorf' { fp_op, fp_ty = 'floor', 'f32' }
					'ceil' { fp_op, fp_ty = 'ceil', 'f64' }
					'ceilf' { fp_op, fp_ty = 'ceil', 'f32' }
					'round' { fp_op, fp_ty = 'round', 'f64' }
					'roundf' { fp_op, fp_ty = 'round', 'f32' }
					'trunc' { fp_op, fp_ty = 'ftrunc', 'f64' }
					'truncf' { fp_op, fp_ty = 'ftrunc', 'f32' }
					'fabs' { fp_op, fp_ty = 'fabs', 'f64' }
					'fabsf' { fp_op, fp_ty = 'fabs', 'f32' }
					else {}
				}
				if fp_op.len > 0 {
					arg := g.materialize_scalar_as(ops[1], fp_ty, true)!
					g.bind_scalar_result(vid, fp_ty, '${fp_op}.${fp_ty} ${arg}')
					return
				}
			} else if ops.len == 4 && csym in ['fma', 'fmaf'] {
				fp_ty := if csym == 'fma' { 'f64' } else { 'f32' }
				a0 := g.materialize_scalar_as(ops[1], fp_ty, true)!
				a1 := g.materialize_scalar_as(ops[2], fp_ty, true)!
				a2 := g.materialize_scalar_as(ops[3], fp_ty, true)!
				g.bind_scalar_result(vid, fp_ty, 'fma.${fp_ty} ${a0}, ${a1}, ${a2}')
				return
			}
		}
	}

	ret_is_agg := g.types.is_aggregate(instr.typ)
	ret_is_void := g.types.is_void(instr.typ)

	if is_indirect {
		fn_ptr := g.materialize_scalar_as(callee_id, 'ptr', false)!
		mut sig_params := []string{}
		mut call_args := []string{}
		mut sig_ret := 'void'
		mut sig_ret_ext := ''
		if ret_is_agg {
			agg_ref := g.types.pir_type_ref(instr.typ)
			sig_params << 'retbuf(${agg_ref}) noalias'
			call_args << g.val_reg(vid)
		} else if !ret_is_void {
			sig_ret = g.types.pir_scalar(instr.typ)
			sig_ret_ext = g.types.pir_int_ext_attr(instr.typ, sig_ret)
		}

		// Check if callee_val.typ carries a func_t with parameter types.
		mut fn_t_params := []ssa.TypeID{}
		ct := g.m.type_store.types[callee_val.typ]
		if ct.kind == .func_t {
			fn_t_params = ct.params
		} else if ct.kind == .ptr_t && ct.elem_type > 0
			&& g.m.type_store.types[ct.elem_type].kind == .func_t {
			fn_t_params = g.m.type_store.types[ct.elem_type].params
		}

		for ai in 1 .. ops.len {
			arg_id := ops[ai]
			arg_tid := g.m.values[arg_id].typ
			mut atid := arg_tid
			if ai - 1 < fn_t_params.len && fn_t_params[ai - 1] > 0 {
				cand := fn_t_params[ai - 1]
				// In V/C ABI, fixed-size array parameters decay to `ptr` in compiled functions,
				// even when the function-pointer type still records `.array_t`. Never override
				// a `ptr` argument into `byval(array(N, T))`.
				if !(g.m.type_store.types[cand].kind == .array_t && g.types.is_ptr(arg_tid)) {
					atid = cand
				}
			}
			if g.types.is_aggregate(atid) {
				agg_ref := g.types.pir_type_ref(atid)
				sig_params << 'byval(${agg_ref}) noalias'
				call_args << g.materialize_agg_ptr(arg_id, atid)!
			} else {
				pty := g.types.pir_scalar(atid)
				ext := g.types.pir_int_ext_attr(atid, pty)
				sig_params << format_param_with_ext(pty, ext)
				call_args << g.materialize_scalar_as(arg_id, pty, !g.types.is_unsigned(atid))!
			}
		}
		sig_sym := g.types.intern_sig(sig_params, sig_ret, sig_ret_ext, false)
		if ret_is_agg || ret_is_void {
			g.fn_body.writeln('    call_indirect ${sig_sym}, ${fn_ptr}(${call_args.join(', ')})')
		} else {
			g.bind_scalar_result(vid, sig_ret, 'call_indirect ${sig_sym}, ${fn_ptr}(${call_args.join(', ')})')
		}
		return
	}

	// Direct call
	target_fid := g.resolve_func_ref_in_fn(g.cur_fid, callee_val)
	if target_fid < 0 {
		return error('v-pir: unresolved call target `${callee_val.name}`')
	}
	callee_fn := g.m.funcs[target_fid]
	callee_sym := g.fn_pir_sym[target_fid]
	is_ext := g.fn_is_extern[target_fid]
	has_c_int_r := g.fn_has_c_int_r[target_fid]
	var_fixed := g.fn_var_fixed[target_fid]

	mut decl_params, mut decl_ret, mut decl_ret_ext, mut decl_is_var := g.func_signature_parts(target_fid)
	mut use_canonical_ext := false
	if is_ext {
		if csig := g.c_libc_sig(callee_sym) {
			if csig.has_canonical {
				decl_params = csig.params.clone()
				decl_ret = csig.ret
				decl_ret_ext = csig.ret_ext
				decl_is_var = csig.is_variadic
				use_canonical_ext = true
			}
		}
	}

	callee_ret_agg := g.types.is_aggregate(callee_fn.typ) && !use_canonical_ext
	mut call_args := []string{}
	mut need_sig_override := false
	mut override_params := []string{}

	// Return buffer (parameter 0) when returning an aggregate.
	mut sret_slot := ''
	if callee_ret_agg {
		agg_ref := g.types.pir_type_ref(callee_fn.typ)
		override_params << 'retbuf(${agg_ref}) noalias'
		if ret_is_agg {
			sret_slot = g.val_reg(vid)
		} else {
			sz := g.m.type_size(callee_fn.typ)
			align := valid_pir_align(g.m.type_align(callee_fn.typ))
			sret_slot = g.fresh_tmp()
			g.fn_body.writeln('    ${sret_slot} = alloca.ptr ${if sz > 0 { sz } else { 8 }}, align ${align}')
		}
		call_args << sret_slot
	}

	num_passed := ops.len - 1
	// For non-canonical externs whose v.ssa Function has empty params, infer fixed params from this call site.
	ext_inferred := is_ext && !use_canonical_ext && callee_fn.params.len == 0
	fixed_count := if decl_is_var {
		if use_canonical_ext {
			decl_params.len
		} else if var_fixed >= 0 {
			var_fixed
		} else {
			callee_fn.params.len
		}
	} else if use_canonical_ext {
		decl_params.len
	} else if ext_inferred {
		num_passed
	} else {
		callee_fn.params.len
	}

	for ai in 1 .. ops.len {
		arg_idx := ai - 1
		arg_id := ops[ai]
		arg_val := g.m.values[arg_id]
		if decl_is_var && arg_idx >= fixed_count {
			// Variadic argument: apply C default promotions and explicit `: <type>` annotation.
			if g.types.is_aggregate(arg_val.typ) {
				agg_ref := g.types.pir_type_ref(arg_val.typ)
				ap := g.materialize_agg_ptr(arg_id, arg_val.typ)!
				call_args << '${ap}: byval(${agg_ref})'
			} else {
				mut vty := g.types.pir_scalar(arg_val.typ)
				if vty == 'f32' || vty == 'f16' {
					vty = 'f64'
				} else if vty == 'i8' || vty == 'i16' {
					vty = 'i32'
				}
				vop := g.materialize_scalar_as(arg_id, vty, !g.types.is_unsigned(arg_val.typ))!
				call_args << typed_variadic_operand(vop, vty)
			}
			continue
		}

		// Fixed argument: coerce to canonical/formal parameter type if available.
		if use_canonical_ext && arg_idx < decl_params.len {
			pspec := decl_params[arg_idx]
			base_pty := pir_param_base_type(pspec)
			override_params << pspec
			call_args << g.materialize_scalar_as(arg_id, base_pty, !g.types.is_unsigned(arg_val.typ))!
			continue
		}
		mut ftid := arg_val.typ
		if arg_idx < callee_fn.params.len {
			ftid = g.m.values[callee_fn.params[arg_idx]].typ
		}
		if g.types.is_aggregate(ftid) {
			agg_ref := g.types.pir_type_ref(ftid)
			override_params << 'byval(${agg_ref}) noalias'
			call_args << g.materialize_agg_ptr(arg_id, ftid)!
		} else {
			mut pty := g.types.pir_scalar(ftid)
			mut ext := g.types.pir_int_ext_attr(ftid, pty)
			if is_ext {
				if csig := g.c_libc_sig(callee_sym) {
					ov, ov_ext := csig.param_override(arg_idx)
					if ov.len > 0 {
						pty = ov
						ext = ov_ext
					}
				}
			}
			override_params << format_param_with_ext(pty, ext)
			call_args << g.materialize_scalar_as(arg_id, pty, !g.types.is_unsigned(ftid))!
		}
	}

	// Register extern declaration now that we know its parameter list (either canonical or inferred).
	if is_ext {
		if callee_sym in ['v_os_fd_poll_revents', 'v_cmdexec_poll_revents'] {
			g.need_poll_helpers[callee_sym] = true
			g.defined_syms[callee_sym] = true
		} else if use_canonical_ext {
			g.register_extern_decl(callee_sym, decl_params, decl_ret, decl_ret_ext, decl_is_var)
		} else if ext_inferred {
			g.register_extern_decl(callee_sym, override_params, decl_ret, decl_ret_ext, decl_is_var)
		} else {
			g.register_extern_decl(callee_sym, decl_params, decl_ret, decl_ret_ext, decl_is_var)
		}
	}

	// Pad missing fixed args if a call passed fewer than declared.
	if num_passed < fixed_count {
		for arg_idx in num_passed .. fixed_count {
			if use_canonical_ext && arg_idx < decl_params.len {
				pspec := decl_params[arg_idx]
				base_pty := pir_param_base_type(pspec)
				override_params << pspec
				call_args << zero_literal_for(base_pty)
			} else if arg_idx < callee_fn.params.len {
				ftid := g.m.values[callee_fn.params[arg_idx]].typ
				if g.types.is_aggregate(ftid) {
					agg_ref := g.types.pir_type_ref(ftid)
					override_params << 'byval(${agg_ref}) noalias'
					sz := g.m.type_size(ftid)
					zsym := g.ensure_zero_buf(if sz > 0 { sz } else { 8 })
					t := g.fresh_tmp()
					g.fn_body.writeln('    ${t} = addr ${zsym}')
					call_args << t
				} else {
					mut pty := g.types.pir_scalar(ftid)
					mut ext := g.types.pir_int_ext_attr(ftid, pty)
					if is_ext {
						if csig := g.c_libc_sig(callee_sym) {
							ov, ov_ext := csig.param_override(arg_idx)
							if ov.len > 0 {
								pty = ov
								ext = ov_ext
							}
						}
					}
					override_params << format_param_with_ext(pty, ext)
					call_args << zero_literal_for(pty)
				}
			}
		}
	}

	// Check if this call site needs a `: @Sig` override (e.g., an extern declared by an earlier
	// call site or address-taken `.func_ref` with a different signature, including variadic C externs,
	// or a non-variadic call with extra arguments).
	if is_ext {
		expected_decl := if use_canonical_ext {
			decl_params
		} else if ext_inferred {
			override_params
		} else {
			decl_params
		}
		if override_params.len != expected_decl.len {
			need_sig_override = true
		} else {
			cur_decl := format_extern_proc_decl(callee_sym, override_params, decl_ret, decl_ret_ext,
				decl_is_var)
			if existing := g.extern_decls[callee_sym] {
				if existing != cur_decl {
					need_sig_override = true
				}
			}
		}
	} else if !decl_is_var && num_passed > callee_fn.params.len {
		need_sig_override = true
	}

	mut call_target := pir_sym(callee_sym)
	if need_sig_override {
		sig_sym := g.types.intern_sig(override_params, decl_ret, decl_ret_ext, decl_is_var)
		call_target = '${call_target} : ${sig_sym}'
	}

	if callee_ret_agg || decl_ret == 'void' {
		g.fn_body.writeln('    call ${call_target}(${call_args.join(', ')})')
		if !ret_is_void && !ret_is_agg && !callee_ret_agg {
			// Caller expects a scalar but callee returns void -> bind 0.
			rty := g.types.pir_scalar(instr.typ)
			g.bind_scalar_copy(vid, rty, zero_literal_for(rty))
		} else if !ret_is_void && !ret_is_agg && callee_ret_agg {
			rty := g.types.pir_scalar(instr.typ)
			g.bind_scalar_result(vid, rty, 'load.${rty} ${sret_slot}, align 1')
		}
		return
	}

	if ret_is_void {
		tmp := g.fresh_tmp()
		g.fn_body.writeln('    ${tmp} = call ${call_target}(${call_args.join(', ')})')
		return
	}

	if ret_is_agg {
		// Callee returned a scalar but caller expects an aggregate slot: store scalar into slot.
		tmp := g.fresh_tmp()
		g.fn_body.writeln('    ${tmp} = call ${call_target}(${call_args.join(', ')})')
		sz := g.m.type_size(instr.typ)
		if sz > 0 {
			g.fn_body.writeln('    memset ${g.val_reg(vid)}, 0, ${sz}, align 1')
		}
		g.fn_body.writeln('    store.${decl_ret} ${tmp}, ${g.val_reg(vid)}, align 1')
		return
	}

	want_ty := g.types.pir_scalar(instr.typ)
	if decl_ret == want_ty {
		g.bind_scalar_result(vid, want_ty, 'call ${call_target}(${call_args.join(', ')})')
	} else {
		raw_res := g.fresh_tmp()
		g.fn_body.writeln('    ${raw_res} = call ${call_target}(${call_args.join(', ')})')
		signed := has_c_int_r || !g.types.is_unsigned(callee_fn.typ)
		coerced := g.coerce_scalar(raw_res, decl_ret, want_ty, signed)!
		g.bind_scalar_copy(vid, want_ty, coerced)
	}
}

// dump_ssa formats a human-readable dump of the v.ssa.Module for --dump-ssa.
fn dump_ssa(m &ssa.Module) string {
	mut out := strings.new_builder(8192)
	out.writeln('; v.ssa.Module: ${m.name} (ptr_size=${m.target.ptr_size}, os=${m.target.os}, arch=${m.target.arch})')
	out.writeln('; types=${m.type_store.types.len}, globals=${m.globals.len}, funcs=${m.funcs.len}, blocks=${m.blocks.len}, instrs=${m.instrs.len}')
	for gv in m.globals {
		out.writeln('global ${gv.name} typ=${gv.typ} size=${m.type_size(gv.typ)} link=${gv.linkage} const=${gv.is_constant} init=${gv.initial_value} data_len=${gv.initial_data.len}')
	}
	for f in m.funcs {
		if f.blocks.len == 0 {
			out.writeln('extern fn ${f.name}(params=${f.params.len}) -> t${f.typ}')
			continue
		}
		mut ps := []string{}
		for p in f.params {
			ps << 'v${p}:t${m.values[p].typ}'
		}
		out.writeln('fn ${f.name}(${ps.join(', ')}) -> t${f.typ} {')
		for bid in f.blocks {
			blk := m.blocks[bid]
			out.writeln('  b${bid}_${blk.name}:')
			for vid in blk.instrs {
				v := m.values[vid]
				if v.kind != .instruction {
					continue
				}
				ins := m.instrs[v.index]
				mut ops_s := []string{}
				for oi, op in ins.operands {
					if ins.is_block_operand(oi) {
						ops_s << 'b${op}'
					} else if op > 0 && op < m.values.len {
						ov := m.values[op]
						match ov.kind {
							.constant { ops_s << 'const(${ov.name}:t${ov.typ})' }
							.string_literal { ops_s << 'vstr("${ov.name}")' }
							.c_string_literal { ops_s << 'cstr("${ov.name}")' }
							.global { ops_s << '@${ov.name}' }
							.func_ref { ops_s << 'fn@${ov.name}' }
							else { ops_s << 'v${op}:t${ov.typ}' }
						}
					} else {
						ops_s << 'v${op}'
					}
				}
				out.writeln('    v${vid}:t${ins.typ} = ${ins.op} ${ops_s.join(', ')}')
			}
		}
		out.writeln('}')
	}
	return out.str()
}
