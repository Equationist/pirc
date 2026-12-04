/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Whole-module Odin -> PIR v1.0.0 HIR orchestration:
 * entity symbol mangling, extern/global/tls emission, runtime type_table,
 * __$startup_runtime / __$cleanup_runtime synthesis, worklist procedure lowering,
 * and final PIR module assembly.
 */

#include "pir_internal.hpp"

/* =========================================================================
 * Deterministic Symbol Mangling
 * ========================================================================= */

static std::string pir_sanitize_ident(const char *s, size_t n) {
	std::string out;
	out.reserve(n);
	for (size_t i = 0; i < n; i++) {
		unsigned char c = static_cast<unsigned char>(s[i]);
		if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_') {
			out.push_back(static_cast<char>(c));
		} else {
			out.push_back('_');
		}
	}
	return out;
}

static std::string pir_entity_sym(PirGen *g, Entity *e) {
	if (!e) return "__onull";
	auto it = g->entity_names.find(e);
	if (it != g->entity_names.end()) return it->second;

	/* 1. Custom link name or foreign symbol or exported C symbol */
	if (e->kind == Entity_Procedure) {
		if (e->Procedure.link_name.len > 0) {
			std::string s(reinterpret_cast<const char *>(e->Procedure.link_name.text),
			              static_cast<size_t>(e->Procedure.link_name.len));
			g->entity_names[e] = s;
			g->used_sym_names.insert(s);
			return s;
		}
		if (e->Procedure.is_foreign || e->Procedure.is_export) {
			std::string s;
			if (e->Procedure.link_prefix.len > 0) {
				s.append(reinterpret_cast<const char *>(e->Procedure.link_prefix.text),
				         static_cast<size_t>(e->Procedure.link_prefix.len));
			}
			s.append(reinterpret_cast<const char *>(e->token.string.text),
			         static_cast<size_t>(e->token.string.len));
			if (e->Procedure.link_suffix.len > 0) {
				s.append(reinterpret_cast<const char *>(e->Procedure.link_suffix.text),
				         static_cast<size_t>(e->Procedure.link_suffix.len));
			}
			g->entity_names[e] = s;
			g->used_sym_names.insert(s);
			return s;
		}
	} else if (e->kind == Entity_Variable) {
		if (e->Variable.link_name.len > 0) {
			std::string s(reinterpret_cast<const char *>(e->Variable.link_name.text),
			              static_cast<size_t>(e->Variable.link_name.len));
			g->entity_names[e] = s;
			g->used_sym_names.insert(s);
			return s;
		}
		if (e->Variable.is_foreign || e->Variable.is_export) {
			std::string s;
			if (e->Variable.link_prefix.len > 0) {
				s.append(reinterpret_cast<const char *>(e->Variable.link_prefix.text),
				         static_cast<size_t>(e->Variable.link_prefix.len));
			}
			s.append(reinterpret_cast<const char *>(e->token.string.text),
			         static_cast<size_t>(e->token.string.len));
			if (e->Variable.link_suffix.len > 0) {
				s.append(reinterpret_cast<const char *>(e->Variable.link_suffix.text),
				         static_cast<size_t>(e->Variable.link_suffix.len));
			}
			g->entity_names[e] = s;
			g->used_sym_names.insert(s);
			return s;
		}
	}

	/* 2. Normal Odin symbol: <pkg>__<name> (disambiguated deterministically on collision) */
	std::string pkg_part = (e->pkg && e->pkg->name.len > 0)
		? pir_sanitize_ident(reinterpret_cast<const char *>(e->pkg->name.text), static_cast<size_t>(e->pkg->name.len))
		: std::string("odin");
	std::string name_part = (e->token.string.len > 0)
		? pir_sanitize_ident(reinterpret_cast<const char *>(e->token.string.text), static_cast<size_t>(e->token.string.len))
		: std::string("anon");
	std::string base = pkg_part + "__" + name_part;
	std::string cand = base;
	int suffix = 1;
	while (g->used_sym_names.count(cand)) {
		cand = base + "_" + std::to_string(suffix++);
	}
	g->entity_names[e] = cand;
	g->used_sym_names.insert(cand);
	return cand;
}

/* =========================================================================
 * Extern & On-Demand Queueing
 * ========================================================================= */

static void pir_emit_extern_libc(PirGen *g, const char *name, const std::string &sig_str) {
	std::string key(name);
	if (g->emitted_externs.count(key) || g->emitted_funcs.count(key)) return;
	g->emitted_externs.insert(key);
	pir_buf_puts(&g->extern_buf, "extern func ");
	pir_buf_sym(&g->extern_buf, name);
	pir_buf_printf(&g->extern_buf, "%s\n", sig_str.c_str());
}

static void pir_record_foreign_lib(PirGen *g, Entity *lib_ent) {
	if (!lib_ent || lib_ent->kind != Entity_LibraryName) return;
	for (String path : lib_ent->LibraryName.paths) {
		std::string s(reinterpret_cast<const char *>(path.text), static_cast<size_t>(path.len));
		if (s.rfind("system:", 0) == 0) {
			std::string lib = s.substr(7);
			/* On macOS, System.framework / libc are linked automatically by cc */
			if (lib == "System" || lib == "System.framework" || lib == "c" || lib == "c.lib") continue;
			if (!g->foreign_lib_set.count(lib)) {
				g->foreign_lib_set.insert(lib);
				g->foreign_libs.push_back(lib);
			}
		}
	}
}

static void pir_ensure_proc_declared(PirGen *g, Entity *e) {
	if (!e || e->kind != Entity_Procedure) return;
	std::string sym = pir_entity_sym(g, e);

	/* Synthetic runtime hooks emitted by pir_module.cpp itself */
	if (sym == "__$startup_runtime" || sym == "__$cleanup_runtime") {
		return;
	}

	DeclInfo *di = decl_info_of_entity(e);
	bool has_body = (di && di->proc_lit && di->proc_lit->ProcLit.body != nullptr);

	if (has_body) {
		if (!g->proc_queued.count(e)) {
			g->proc_queued.insert(e);
			g->procs_to_emit.push_back(e);
		}
		return;
	}

	/* Foreign / declaration-only procedure -> emit `extern func` once */
	if (e->Procedure.foreign_library) {
		pir_record_foreign_lib(g, e->Procedure.foreign_library);
	}
	if (g->emitted_externs.count(sym) || g->emitted_funcs.count(sym)) return;
	g->emitted_externs.insert(sym);

	Type *proc_t = base_type(e->type);
	if (!proc_t || proc_t->kind != Type_Proc) return;
	std::string sig_text = pir_build_sig_text(g, proc_t, nullptr, nullptr);
	pir_buf_puts(&g->extern_buf, "extern func ");
	pir_buf_sym_str(&g->extern_buf, sym);
	pir_buf_printf(&g->extern_buf, "%s\n", sig_text.c_str());
}

static void pir_ensure_global_declared(PirGen *g, Entity *e) {
	if (!e || e->kind != Entity_Variable) return;
	std::string sym = pir_entity_sym(g, e);
	if (g->emitted_globals.count(sym)) return;
	g->emitted_globals.insert(sym);

	int64_t sz = pir_type_size(e->type);
	int64_t al = pir_type_align(e->type);

	if (e->Variable.is_foreign) {
		if (e->Variable.foreign_library) {
			pir_record_foreign_lib(g, e->Variable.foreign_library);
		}
		pir_buf_puts(&g->extern_buf, "extern ");
		pir_buf_sym_str(&g->extern_buf, sym);
		pir_buf_printf(&g->extern_buf, " = global [%" PRId64 " x i8], align %" PRId64 "\n", sz > 0 ? sz : 1, al);
		return;
	}

	g->globals_to_emit.push_back(e);
}

/* =========================================================================
 * Global Variable Emission
 * ========================================================================= */

static void pir_emit_global_var(PirGen *g, Entity *e, Entity *type_table_ent) {
	std::string sym = pir_entity_sym(g, e);
	int64_t sz = pir_type_size(e->type);
	int64_t al = pir_type_align(e->type);
	bool is_export = e->Variable.is_export || (e->flags & EntityFlag_CustomLinkName) || (e->flags & EntityFlag_CustomLinkage_Strong);
	const char *linkage = is_export ? "export" : "";

	/* Special case: runtime.type_table initialized to __$type_info_data */
	if (e == type_table_ent && g->type_info_count > 0 && !g->type_info_data_sym.empty()) {
		PirConstBlob blob;
		int64_t pb = g->cfg.target_info.ptr_bytes;
		blob.bytes.resize(static_cast<size_t>(pb * 2), 0);
		pir_blob_write_reloc(g, &blob, 0, g->type_info_data_sym);
		pir_blob_write_int(g, &blob, static_cast<size_t>(pb), pb, static_cast<uint64_t>(g->type_info_count), false);
		pir_emit_blob_decl(g, linkage, "global", sym, al, blob);
		return;
	}

	/* Thread-local global */
	if (e->Variable.thread_local_model.len > 0) {
		if (linkage[0]) pir_buf_printf(&g->data_buf, "%s ", linkage);
		pir_buf_sym_str(&g->data_buf, sym);
		if (pir_type_is_scalar_ssa(e->type)) {
			const char *sty = pir_scalar_type_name(g, e->type);
			const char *z = (std::strcmp(sty, "ptr") == 0) ? "null" : (pir_type_is_float(e->type) ? "0.0" : "0");
			pir_buf_printf(&g->data_buf, " = tls %s = %s, align %" PRId64 "\n", sty, z, al);
		} else {
			pir_buf_printf(&g->data_buf, " = tls [%" PRId64 " x i8] = zeroinit, align %" PRId64 "\n", sz > 0 ? sz : 1, al);
		}
		DeclInfo *di = decl_info_of_entity(e);
		if (di && di->init_expr) {
			g->dynamic_init_globals.push_back(e);
		}
		return;
	}

	DeclInfo *di = decl_info_of_entity(e);
	Ast *init_expr = di ? di->init_expr : nullptr;

	PirConstBlob blob;
	blob.bytes.resize(static_cast<size_t>(sz > 0 ? sz : 1), 0);

	bool static_ok = true;
	if (init_expr) {
		if (!pir_eval_const_blob(g, init_expr, e->type, &blob, 0)) {
			static_ok = false;
			blob.bytes.assign(static_cast<size_t>(sz > 0 ? sz : 1), 0);
			blob.relocs.clear();
		}
	}

	pir_emit_blob_decl(g, linkage, "global", sym, al, blob);
	if (!static_ok && init_expr) {
		g->dynamic_init_globals.push_back(e);
	}
}

/* =========================================================================
 * __$startup_runtime & __$cleanup_runtime Synthesis
 * ========================================================================= */

static void pir_emit_startup_and_cleanup(PirGen *g) {
	/* 1. __$startup_runtime(ctx: ptr) -> void */
	{
		PirFunc fn;
		fn.gen = g;
		fn.sym_name = "__$startup_runtime";
		fn.has_context_param = true;
		pir_buf_init(&fn.alloca_buf);
		pir_buf_init(&fn.body_buf);

		fn.ctx_param_reg = pir_fresh_reg(&fn);
		fn.ctx_slot_reg  = fn.ctx_param_reg;

		/* Run dynamic global variable initializers in Checker's dependency order */
		for (Entity *ge : g->dynamic_init_globals) {
			DeclInfo *di = decl_info_of_entity(ge);
			if (!di || !di->init_expr) continue;
			std::string gsym = pir_entity_sym(g, ge);
			int gptr = pir_fresh_reg(&fn);
			pir_buf_printf(&fn.body_buf, "    %%v%d = addr ", gptr);
			pir_buf_sym_str(&fn.body_buf, gsym);
			pir_buf_putc(&fn.body_buf, '\n');
			pir_emit_expr_into(&fn, di->init_expr, gptr, ge->type);
		}

		/* Call all @(init) procedures */
		for (Entity *ie : g->info->init_procedures) {
			if (!ie || ie->kind != Entity_Procedure) continue;
			pir_ensure_proc_declared(g, ie);
			std::string isym = pir_entity_sym(g, ie);
			bool uses_ctx = pir_proc_uses_context(ie->type);
			pir_buf_puts(&fn.body_buf, "    call ");
			pir_buf_sym_str(&fn.body_buf, isym);
			if (uses_ctx) pir_buf_printf(&fn.body_buf, "(%%v%d)\n", fn.ctx_param_reg);
			else          pir_buf_puts(&fn.body_buf, "()\n");
		}

		pir_buf_puts(&fn.body_buf, "    ret\n");

		pir_buf_puts(&g->func_buf, "func ");
		pir_buf_sym(&g->func_buf, "__$startup_runtime");
		pir_buf_printf(&g->func_buf, "(%%v%d: ptr) -> void cc \"c\" {\n.entry:\n", fn.ctx_param_reg);
		pir_buf_putn(&g->func_buf, fn.alloca_buf.data, fn.alloca_buf.len);
		pir_buf_putn(&g->func_buf, fn.body_buf.data, fn.body_buf.len);
		pir_buf_puts(&g->func_buf, "}\n\n");

		pir_buf_free(&fn.alloca_buf);
		pir_buf_free(&fn.body_buf);
	}

	/* 2. __$cleanup_runtime(ctx: ptr) -> void */
	{
		PirFunc fn;
		fn.gen = g;
		fn.sym_name = "__$cleanup_runtime";
		fn.has_context_param = true;
		pir_buf_init(&fn.alloca_buf);
		pir_buf_init(&fn.body_buf);

		fn.ctx_param_reg = pir_fresh_reg(&fn);
		fn.ctx_slot_reg  = fn.ctx_param_reg;

		/* Call all @(fini) procedures in reverse registration order */
		for (isize i = g->info->fini_procedures.count - 1; i >= 0; i--) {
			Entity *fe = g->info->fini_procedures[i];
			if (!fe || fe->kind != Entity_Procedure) continue;
			pir_ensure_proc_declared(g, fe);
			std::string fsym = pir_entity_sym(g, fe);
			bool uses_ctx = pir_proc_uses_context(fe->type);
			pir_buf_puts(&fn.body_buf, "    call ");
			pir_buf_sym_str(&fn.body_buf, fsym);
			if (uses_ctx) pir_buf_printf(&fn.body_buf, "(%%v%d)\n", fn.ctx_param_reg);
			else          pir_buf_puts(&fn.body_buf, "()\n");
		}

		pir_buf_puts(&fn.body_buf, "    ret\n");

		pir_buf_puts(&g->func_buf, "func ");
		pir_buf_sym(&g->func_buf, "__$cleanup_runtime");
		pir_buf_printf(&g->func_buf, "(%%v%d: ptr) -> void cc \"c\" {\n.entry:\n", fn.ctx_param_reg);
		pir_buf_putn(&g->func_buf, fn.alloca_buf.data, fn.alloca_buf.len);
		pir_buf_putn(&g->func_buf, fn.body_buf.data, fn.body_buf.len);
		pir_buf_puts(&g->func_buf, "}\n\n");

		pir_buf_free(&fn.alloca_buf);
		pir_buf_free(&fn.body_buf);
	}
}

/* =========================================================================
 * Whole-Module PIR Generation Entry Point
 * ========================================================================= */

static bool pir_generate_module(PirGen *g, Checker *checker, PirBuf *out_pir) {
	g->checker = checker;
	g->info    = &checker->info;

	pir_buf_init(&g->header_buf);
	pir_buf_init(&g->type_buf);
	pir_buf_init(&g->sig_buf);
	pir_buf_init(&g->extern_buf);
	pir_buf_init(&g->data_buf);
	pir_buf_init(&g->func_buf);

	/* 1. Target triple & debug source file directives */
	pir_buf_printf(&g->header_buf, "target \"%s\"\n", g->cfg.target_info.triple);
	if (g->cfg.emit_debug_loc) {
		std::vector<AstFile *> sorted_files;
		for (auto const &entry : g->info->files) {
			if (entry.value) sorted_files.push_back(entry.value);
		}
		std::sort(sorted_files.begin(), sorted_files.end(), [](AstFile *a, AstFile *b) {
			return a->id < b->id;
		});
		for (AstFile *af : sorted_files) {
			int fid = g->next_file_id++;
			g->file_ids[af] = fid;
			pir_buf_printf(&g->header_buf, "file %d ", fid);
			pir_buf_quoted_bytes(&g->header_buf, af->fullpath.text, static_cast<size_t>(af->fullpath.len));
			pir_buf_putc(&g->header_buf, '\n');
		}
	}

	/* 2. Emit runtime Type_Info tables (if RTTI enabled and referenced) */
	if (!build_context.no_rtti) {
		pir_emit_type_info_tables(g);
	}

	/* 3. Seed reachable global variables from Checker's variable_init_order */
	Entity *type_table_ent = g->info->runtime_package
		? scope_lookup_current(g->info->runtime_package->scope, string_interner_insert(str_lit("type_table")))
		: nullptr;

	for (DeclInfo *d : g->info->variable_init_order) {
		Entity *e = d ? d->entity.load() : nullptr;
		if (!e || e->kind != Entity_Variable) continue;
		if ((e->scope->flags & ScopeFlag_File) == 0) continue;
		if (e->min_dep_count.load(std::memory_order_relaxed) == 0 && e != type_table_ent) continue;
		pir_ensure_global_declared(g, e);
	}

	/* 4. Seed reachable procedures (entry point, runtime main, exports, @(init), @(fini), @(require)) */
	if (g->info->entry_point) {
		pir_ensure_proc_declared(g, g->info->entry_point);
	}
	for (Entity *e : g->info->init_procedures) {
		pir_ensure_proc_declared(g, e);
	}
	for (Entity *e : g->info->fini_procedures) {
		pir_ensure_proc_declared(g, e);
	}
	for (Entity *e : g->info->entities) {
		if (!e || e->kind != Entity_Procedure) continue;
		bool force = e->Procedure.is_export ||
		             (e->flags & EntityFlag_Require) ||
		             (e->flags & EntityFlag_CustomLinkName) ||
		             (e->min_dep_count.load(std::memory_order_relaxed) > 0);
		if (!force) continue;
		DeclInfo *di = decl_info_of_entity(e);
		if (di && di->proc_lit && di->proc_lit->ProcLit.body != nullptr) {
			pir_ensure_proc_declared(g, e);
		}
	}

	/* 5. Emit all collected global variables first (recording any dynamic init expressions) */
	for (size_t i = 0; i < g->globals_to_emit.size(); i++) {
		pir_emit_global_var(g, g->globals_to_emit[i], type_table_ent);
	}

	/* 6. Synthesize __$startup_runtime and __$cleanup_runtime */
	pir_emit_startup_and_cleanup(g);

	/* 7. Drain procedure worklist (also emits any globals discovered lazily during procedure lowering) */
	size_t next_global_idx = g->globals_to_emit.size();
	for (size_t i = 0; i < g->procs_to_emit.size(); i++) {
		pir_emit_proc_body(g, g->procs_to_emit[i]);
		while (next_global_idx < g->globals_to_emit.size()) {
			pir_emit_global_var(g, g->globals_to_emit[next_global_idx++], type_table_ent);
		}
	}

	/* 8. If in --interp mode (or no C `main` was emitted by base:runtime), check if `main` exists */
	if (!g->cfg.no_entry_point && !g->emitted_funcs.count("main") && g->info->entry_point) {
		Entity *ep = g->info->entry_point;
		std::string epsym = pir_entity_sym(g, ep);
		bool uses_ctx = pir_proc_uses_context(ep->type);
		pir_buf_puts(&g->func_buf, "export func @main(%argc: i32, %argv: ptr) -> i32 cc \"c\" {\n.entry:\n");
		int ctx_sz = t_context ? static_cast<int>(pir_type_size(t_context)) : 64;
		int ctx_al = t_context ? static_cast<int>(pir_type_align(t_context)) : 8;
		pir_buf_printf(&g->func_buf, "    %%ctx = alloca.ptr %d, align %d\n", ctx_sz, ctx_al);
		pir_buf_printf(&g->func_buf, "    memset %%ctx, 0, %d, align %d\n", ctx_sz, ctx_al);
		pir_buf_puts(&g->func_buf, "    call @\"__$startup_runtime\"(%ctx)\n");
		pir_buf_puts(&g->func_buf, "    call ");
		pir_buf_sym_str(&g->func_buf, epsym);
		if (uses_ctx) pir_buf_puts(&g->func_buf, "(%ctx)\n");
		else          pir_buf_puts(&g->func_buf, "()\n");
		pir_buf_puts(&g->func_buf, "    call @\"__$cleanup_runtime\"(%ctx)\n");
		pir_buf_puts(&g->func_buf, "    ret 0\n}\n\n");
	}

	/* 9. Assemble final PIR text in clean deterministic section order */
	pir_buf_clear(out_pir);
	pir_buf_putn(out_pir, g->header_buf.data, g->header_buf.len);
	if (g->type_buf.len > 0) {
		pir_buf_putc(out_pir, '\n');
		pir_buf_putn(out_pir, g->type_buf.data, g->type_buf.len);
	}
	if (g->sig_buf.len > 0) {
		pir_buf_putc(out_pir, '\n');
		pir_buf_putn(out_pir, g->sig_buf.data, g->sig_buf.len);
	}
	if (g->extern_buf.len > 0) {
		pir_buf_putc(out_pir, '\n');
		pir_buf_putn(out_pir, g->extern_buf.data, g->extern_buf.len);
	}
	if (g->data_buf.len > 0) {
		pir_buf_putc(out_pir, '\n');
		pir_buf_putn(out_pir, g->data_buf.data, g->data_buf.len);
	}
	if (g->func_buf.len > 0) {
		pir_buf_putc(out_pir, '\n');
		pir_buf_putn(out_pir, g->func_buf.data, g->func_buf.len);
	}

	pir_buf_free(&g->header_buf);
	pir_buf_free(&g->type_buf);
	pir_buf_free(&g->sig_buf);
	pir_buf_free(&g->extern_buf);
	pir_buf_free(&g->data_buf);
	pir_buf_free(&g->func_buf);

	return !g->had_error;
}
