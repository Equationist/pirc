/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Direct Hare Checked-AST (`struct unit`) -> PIR v1.0.0 HIR Code Generator.
 *
 * Consumes upstream harec's unmodified semantic IR (`struct unit`,
 * `struct declaration`, `struct expression`, `struct type`) and emits
 * canonical, verifiable PIR v1.0.0 HIR directly with zero QBE dependency.
 */

#include <assert.h>
#include <inttypes.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "pir_writer.h"
#include "gen_pir.h"
#include "pir_types.h"

#include "ast.h"
#include "expr.h"
#include "scope.h"
#include "types.h"
#include "util.h"

/* ---- Module-level state ---- */

struct sym_entry {
	const char *name;
	bool is_func;
	bool is_defined;
	bool is_emitted;
	bool threadlocal;
	const struct type *fntype;
};

struct mod_ctx {
	const struct unit *unit;
	struct intern_table *itbl;
	const struct gen_pir_options *opts;

	struct pir_type_reg treg;
	struct pir_buf hdr_buf;
	struct pir_buf dbg_buf;
	struct pir_buf ext_buf;
	struct pir_buf data_buf;
	struct pir_buf func_buf;

	struct sym_entry *syms;
	size_t nsyms, cap_syms;

	/* Lazily emitted source-path Hare `str` literals for aborts/asserts */
	char **src_str_syms;
	size_t nsrc_str_syms;

	const char **init_funcs;
	size_t ninit_funcs, cap_init_funcs;

	const char **fini_funcs;
	size_t nfini_funcs, cap_fini_funcs;

	bool has_wrapped_main;
	int data_id;
	int dbg_id;
};

/* ---- Function-level state ---- */

enum val_repr {
	VR_VOID = 0,
	VR_SSA,   /* scalar value or immediate */
	VR_ADDR,  /* ptr to aggregate storage in memory */
};

struct pir_val {
	const struct type *type;
	enum val_repr repr;
	char text[96];
	bool is_imm;
};

struct local_bind {
	const struct scope_object *obj;
	const struct type *type;
	char ptr_reg[96]; /* pointer to stack slot (alloca) or unpacked subobject */
	struct local_bind *next;
};

struct defer_node {
	const struct expression *expr;
	struct defer_node *next;
};

struct scope_frame {
	const struct scope *scope;
	const struct type *result_type;
	char out_ptr[96]; /* empty if void/never */
	char after_lbl[64];
	char end_lbl[64];
	struct defer_node *defers;
	struct scope_frame *parent;
};

struct fn_ctx {
	struct mod_ctx *m;
	const struct declaration *decl;
	const struct type *fntype;
	const struct type *ret_type;
	bool has_retbuf;

	struct pir_buf entry_allocs;
	struct pir_buf body;

	struct local_bind *binds;
	struct scope_frame *scopes;

	int tmp_id;
	int lbl_id;
	int last_loc_file;
	int last_loc_line;
	int last_loc_col;
	char dbg_sp[32];
	int dbg_file;
	int dbg_line;
	bool terminated;
};

static const struct pir_val PV_VOID = {
	.type = &builtin_type_void,
	.repr = VR_VOID,
};

/* Forward declarations */
static struct pir_val gen_expr(struct fn_ctx *fc, const struct expression *expr);
static void gen_expr_into(struct fn_ctx *fc, const struct expression *expr, const char *dst_ptr);
static void emit_global_data_def(struct mod_ctx *m, const char *sym, bool exported,
                                 bool threadlocal, const struct expression *init);
static void emit_data_items(struct mod_ctx *m, struct pir_buf *b,
                            const struct expression *expr);

/* ---- Module symbol table helpers ---- */

static struct sym_entry *
find_sym(struct mod_ctx *m, const char *name)
{
	for (size_t i = 0; i < m->nsyms; ++i) {
		if (strcmp(m->syms[i].name, name) == 0) {
			return &m->syms[i];
		}
	}
	return NULL;
}

static struct sym_entry *
add_sym(struct mod_ctx *m, const char *name)
{
	struct sym_entry *e = find_sym(m, name);
	if (e) {
		return e;
	}
	if (m->nsyms == m->cap_syms) {
		m->cap_syms = m->cap_syms ? m->cap_syms * 2 : 64;
		m->syms = xrealloc(m->syms, m->cap_syms * sizeof(*m->syms));
	}
	e = &m->syms[m->nsyms++];
	memset(e, 0, sizeof(*e));
	e->name = name;
	return e;
}

static const char *
map_pir_sym(const struct mod_ctx *m, const char *sym)
{
	if (m->has_wrapped_main && strcmp(sym, "main") == 0) {
		return "__hare_main";
	}
	return sym;
}

static const char *
decl_symbol(struct mod_ctx *m, const struct declaration *decl)
{
	if (decl->symbol) {
		return decl->symbol;
	}
	return ident_to_sym(m->itbl, decl->ident);
}

static void
ensure_rt_extern(struct mod_ctx *m, const char *rt_name)
{
	struct sym_entry *e = find_sym(m, rt_name);
	if (e && (e->is_defined || e->is_func)) {
		return;
	}
	e = add_sym(m, rt_name);
	e->is_func = true;

	pir_buf_puts(&m->ext_buf, ".proc extern ");
	pir_buf_sym(&m->ext_buf, rt_name);
	if (strcmp(rt_name, "rt.abort") == 0) {
		pir_buf_puts(&m->ext_buf, " (ptr, i64, i64, byval(@__hare_str) noalias) : void, cc \"c\"\n");
	} else if (strcmp(rt_name, "rt.abort_fixed") == 0) {
		pir_buf_puts(&m->ext_buf, " (ptr, i64, i64, i64) : void, cc \"c\"\n");
	} else if (strcmp(rt_name, "rt.ensure") == 0) {
		pir_buf_puts(&m->ext_buf, " (ptr, i64) : i8, cc \"c\", zeroext\n");
	} else if (strcmp(rt_name, "rt.unensure") == 0) {
		pir_buf_puts(&m->ext_buf, " (ptr, i64) : void, cc \"c\"\n");
	} else if (strcmp(rt_name, "rt.malloc") == 0) {
		pir_buf_puts(&m->ext_buf, " (i64) : ptr, cc \"c\"\n");
	} else if (strcmp(rt_name, "rt.free") == 0) {
		pir_buf_puts(&m->ext_buf, " (ptr) : void, cc \"c\"\n");
	} else if (strcmp(rt_name, "rt.memcpy") == 0 || strcmp(rt_name, "rt.memmove") == 0) {
		pir_buf_puts(&m->ext_buf, " (ptr, ptr, i64) : void, cc \"c\"\n");
	} else if (strcmp(rt_name, "rt.memset") == 0) {
		pir_buf_puts(&m->ext_buf, " (ptr, i8 zeroext, i64) : void, cc \"c\"\n");
	} else if (strcmp(rt_name, "rt.strcmp") == 0) {
		pir_buf_puts(&m->ext_buf, " (byval(@__hare_str) noalias, byval(@__hare_str) noalias) : i8, cc \"c\", zeroext\n");
	} else {
		abort();
	}
}

static void
ensure_extern_func_sym(struct mod_ctx *m, const char *sym, const struct type *fntype)
{
	struct sym_entry *e = find_sym(m, sym);
	if (e && (e->is_defined || e->is_func)) {
		return;
	}
	e = add_sym(m, sym);
	e->is_func = true;
	e->fntype = fntype;

	pir_buf_puts(&m->ext_buf, ".proc extern ");
	pir_buf_sym(&m->ext_buf, map_pir_sym(m, sym));
	pir_buf_putc(&m->ext_buf, ' ');
	pir_format_func_sig_body(&m->treg, &m->ext_buf, fntype);
	pir_buf_putc(&m->ext_buf, '\n');
}

static void
ensure_extern_global_sym(struct mod_ctx *m, const char *sym, bool threadlocal)
{
	struct sym_entry *e = find_sym(m, sym);
	if (e) {
		return;
	}
	e = add_sym(m, sym);
	e->is_func = false;
	e->threadlocal = threadlocal;

	pir_buf_puts(&m->ext_buf, threadlocal ? ".tls extern " : ".data extern ");
	pir_buf_sym(&m->ext_buf, sym);
	pir_buf_puts(&m->ext_buf, ", array(1, i8), align 1\n");
}

static const char *
ensure_decl_extern(struct mod_ctx *m, const struct scope_object *obj)
{
	const char *sym = ident_to_sym(m->itbl, obj->ident);
	const struct type *ot = hare_canon_type(obj->type);
	if (ot->storage == STORAGE_FUNCTION) {
		ensure_extern_func_sym(m, sym, ot);
	} else {
		ensure_extern_global_sym(m, sym, (obj->flags & SO_THREADLOCAL) != 0);
	}
	return sym;
}

/* Lazily intern a global Hare `str` literal for a source filename (used by aborts). */
static const char *
intern_source_str(struct mod_ctx *m, int file_idx)
{
	if (file_idx < 0 || (size_t)file_idx >= m->nsrc_str_syms) {
		file_idx = 0;
	}
	if (m->src_str_syms[file_idx]) {
		return m->src_str_syms[file_idx];
	}
	const char *path = (sources && sources[file_idx]) ? sources[file_idx] : "<unknown>";
	size_t plen = strlen(path);

	char data_name[64], hdr_name[64];
	int id = m->data_id++;
	snprintf(data_name, sizeof(data_name), "__hstr_b_%d", id);
	snprintf(hdr_name, sizeof(hdr_name), "__hstr_s_%d", id);

	pir_buf_printf(&m->data_buf, ".rodata @%s, align 1\n", data_name);
	if (plen > 0) {
		pir_buf_puts(&m->data_buf, "    .bytes ");
		pir_buf_quoted_bytes(&m->data_buf, path, plen);
		pir_buf_putc(&m->data_buf, '\n');
	} else {
		pir_buf_puts(&m->data_buf, "    .zero 1\n");
	}
	pir_buf_puts(&m->data_buf, ".enddata\n");

	pir_buf_printf(&m->data_buf, ".rodata @%s, align 8\n", hdr_name);
	if (plen > 0) {
		pir_buf_printf(&m->data_buf, "    .ptr @%s\n", data_name);
	} else {
		pir_buf_puts(&m->data_buf, "    .ptr null\n");
	}
	pir_buf_printf(&m->data_buf, "    .i64 %zu, %zu\n.enddata\n", plen, plen);

	m->src_str_syms[file_idx] = xstrdup(hdr_name);
	return m->src_str_syms[file_idx];
}

/* ---- Structured debug metadata helpers ---- */

static const char *
dbg_type_ref(const struct type *t)
{
	const struct type *d = hare_canon_type(t);
	if (d->storage == STORAGE_ENUM) {
		d = hare_canon_type(d->alias.type);
	}
	switch (d->storage) {
	case STORAGE_BOOL:    return "!dt_bool";
	case STORAGE_I8:      return "!dt_i8";
	case STORAGE_U8:      return "!dt_u8";
	case STORAGE_I16:     return "!dt_i16";
	case STORAGE_U16:     return "!dt_u16";
	case STORAGE_I32:
	case STORAGE_INT:     return "!dt_i32";
	case STORAGE_U32:
	case STORAGE_UINT:    return "!dt_u32";
	case STORAGE_RUNE:    return "!dt_rune";
	case STORAGE_I64:     return "!dt_i64";
	case STORAGE_U64:
	case STORAGE_SIZE:
	case STORAGE_UINTPTR: return "!dt_u64";
	case STORAGE_F32:     return "!dt_f32";
	case STORAGE_F64:     return "!dt_f64";
	default:              return "!dt_ptr";
	}
}

static void
emit_dbg_preamble(struct mod_ctx *m)
{
	pir_buf_puts(&m->dbg_buf,
		".dbg_cu !cu0, producer=\"hare-pir " VERSION "\", lang=\"hare\", dir=\".\", opt=0\n"
		".dbg_base !dt_bool, name=\"bool\", bits=8, enc=bool\n"
		".dbg_base !dt_i8, name=\"i8\", bits=8, enc=signed\n"
		".dbg_base !dt_u8, name=\"u8\", bits=8, enc=unsigned\n"
		".dbg_base !dt_i16, name=\"i16\", bits=16, enc=signed\n"
		".dbg_base !dt_u16, name=\"u16\", bits=16, enc=unsigned\n"
		".dbg_base !dt_i32, name=\"i32\", bits=32, enc=signed\n"
		".dbg_base !dt_u32, name=\"u32\", bits=32, enc=unsigned\n"
		".dbg_base !dt_rune, name=\"rune\", bits=32, enc=utf\n"
		".dbg_base !dt_i64, name=\"i64\", bits=64, enc=signed\n"
		".dbg_base !dt_u64, name=\"u64\", bits=64, enc=unsigned\n"
		".dbg_base !dt_f32, name=\"f32\", bits=32, enc=float\n"
		".dbg_base !dt_f64, name=\"f64\", bits=64, enc=float\n"
		".dbg_base !dt_ptr, name=\"ptr\", bits=64, enc=address\n");
}

static void
emit_dbg_local(struct fn_ctx *fc, const struct scope_object *obj,
               const struct type *t, const char *slot_ptr,
               struct location loc, unsigned arg_idx, struct pir_buf *target_buf)
{
	if (!fc->m->opts || !fc->m->opts->emit_debug_locs || !fc->dbg_sp[0]) {
		return;
	}
	if (!obj || !obj->name || !obj->name->name || !obj->name->name[0]) {
		return;
	}
	if (!slot_ptr || slot_ptr[0] != '%') {
		return;
	}
	int fid = (loc.file > 0 && (size_t)loc.file <= nsources) ? loc.file : fc->dbg_file;
	int ln  = (loc.lineno > 0) ? loc.lineno : fc->dbg_line;
	int vid = fc->m->dbg_id++;

	pir_buf_printf(&fc->m->dbg_buf, ".dbg_var !dv_%d, name=", vid);
	pir_buf_quoted_str(&fc->m->dbg_buf, obj->name->name);
	pir_buf_printf(&fc->m->dbg_buf, ", type=%s, file=%d, line=%d, scope=%s",
		dbg_type_ref(t), fid, ln, fc->dbg_sp);
	if (arg_idx > 0u) {
		pir_buf_printf(&fc->m->dbg_buf, ", arg=%u", arg_idx);
	}
	pir_buf_putc(&fc->m->dbg_buf, '\n');

	pir_buf_printf(target_buf, "    .dbg_declare !dv_%d, %s\n", vid, slot_ptr);
}

/* ---- Function-level emission primitives ---- */

static void
new_tmp(struct fn_ctx *fc, char out[96])
{
	snprintf(out, 96, "%%t%d", fc->tmp_id++);
}

static void
new_lbl(struct fn_ctx *fc, const char *pfx, char out[64])
{
	snprintf(out, 64, "%s_%d", pfx, fc->lbl_id++);
}

static void
emit_loc(struct fn_ctx *fc, struct location loc)
{
	if (!fc->m->opts || !fc->m->opts->emit_debug_locs || fc->terminated) {
		return;
	}
	if (loc.file > 0 && (size_t)loc.file <= nsources && loc.lineno > 0) {
		int col = loc.colno > 0 ? loc.colno : 1;
		if (loc.file != fc->last_loc_file || loc.lineno != fc->last_loc_line ||
		    col != fc->last_loc_col) {
			if (fc->dbg_sp[0]) {
				pir_buf_printf(&fc->body, "    .loc %d, %d, %d, scope %s\n",
					loc.file, loc.lineno, col, fc->dbg_sp);
			} else {
				pir_buf_printf(&fc->body, "    .loc %d, %d, %d\n",
					loc.file, loc.lineno, col);
			}
			fc->last_loc_file = loc.file;
			fc->last_loc_line = loc.lineno;
			fc->last_loc_col  = col;
		}
	}
}

static void
emit_jmp(struct fn_ctx *fc, const char *lbl)
{
	if (!fc->terminated) {
		pir_buf_printf(&fc->body, "    jmp %s\n", lbl);
		fc->terminated = true;
	}
}

static void
emit_br(struct fn_ctx *fc, const char *cond_i8, const char *tlbl, const char *flbl)
{
	if (!fc->terminated) {
		pir_buf_printf(&fc->body, "    br %s, %s, %s\n", cond_i8, tlbl, flbl);
		fc->terminated = true;
	}
}

static void
emit_trap(struct fn_ctx *fc)
{
	if (!fc->terminated) {
		pir_buf_puts(&fc->body, "    trap\n");
		fc->terminated = true;
	}
}

static void
emit_label(struct fn_ctx *fc, const char *lbl)
{
	if (!fc->terminated) {
		pir_buf_printf(&fc->body, "    jmp %s\n", lbl);
	}
	pir_buf_printf(&fc->body, "%s:\n", lbl);
	fc->terminated = false;
}

/* Allocate a stack slot in .entry for a Hare type. */
static void
alloc_slot(struct fn_ctx *fc, const struct type *t, char out_ptr[96])
{
	const struct type *d = hare_canon_type(t);
	new_tmp(fc, out_ptr);
	if (d->storage == STORAGE_VALIST) {
		pir_buf_printf(&fc->entry_allocs, "    %s = alloca va_list\n", out_ptr);
		return;
	}
	uint64_t sz = (d->size == SIZE_UNDEFINED) ? 0 : d->size;
	uint8_t al = hare_type_align(d);
	if (hare_type_is_agg(d) && sz > 0) {
		const char *an = pir_type_intern_agg(&fc->m->treg, d);
		pir_buf_printf(&fc->entry_allocs, "    %s = alloca @%s, align %u\n",
			out_ptr, an, (unsigned)al);
	} else {
		pir_buf_printf(&fc->entry_allocs, "    %s = alloca.ptr %" PRIu64 ", align %u\n",
			out_ptr, sz, (unsigned)al);
	}
}

static struct pir_val
pv_ssa(const struct type *t, const char *text, bool is_imm)
{
	struct pir_val v;
	v.type = t;
	v.repr = VR_SSA;
	snprintf(v.text, sizeof(v.text), "%s", text);
	v.is_imm = is_imm;
	return v;
}

static struct pir_val
pv_addr(const struct type *t, const char *ptr_reg)
{
	struct pir_val v;
	v.type = t;
	v.repr = VR_ADDR;
	snprintf(v.text, sizeof(v.text), "%s", ptr_reg);
	v.is_imm = false;
	return v;
}

/* Emit a fixed runtime abort (`rt.abort_fixed`) + `trap`. */
static void
emit_fixed_abort(struct fn_ctx *fc, struct location loc, enum fixed_aborts reason)
{
	if (fc->terminated) {
		return;
	}
	ensure_rt_extern(fc->m, "rt.abort_fixed");
	const char *path_sym = intern_source_str(fc->m, loc.file);
	char ptmp[96];
	new_tmp(fc, ptmp);
	pir_buf_printf(&fc->body, "    %s = addr @%s\n", ptmp, path_sym);
	pir_buf_printf(&fc->body, "    call @\"rt.abort_fixed\"(%s, %d, %d, %d)\n",
		ptmp, loc.lineno, loc.colno, (int)reason);
	emit_trap(fc);
}

/* Check a condition `cond_i8`; if false (0), abort with `reason`. */
static void
emit_fixed_check(struct fn_ctx *fc, struct location loc,
                 enum fixed_aborts reason, const char *cond_i8)
{
	if (fc->terminated) {
		return;
	}
	char lok[64], lfail[64];
	new_lbl(fc, "ok", lok);
	new_lbl(fc, "fail", lfail);
	emit_br(fc, cond_i8, lok, lfail);
	emit_label(fc, lfail);
	emit_fixed_abort(fc, loc, reason);
	emit_label(fc, lok);
}

/* Load a value of type `t` from pointer `ptr_reg`.
 * Scalars emit `load.<T>`, aggregates stay as `VR_ADDR`. */
static struct pir_val
emit_load(struct fn_ctx *fc, const struct type *t, const char *ptr_reg)
{
	const struct type *d = hare_canon_type(t);
	if (hare_type_is_zst(d)) {
		return PV_VOID;
	}
	if (hare_type_is_agg(d)) {
		return pv_addr(t, ptr_reg);
	}
	enum pir_vkind k = hare_scalar_vkind(d);
	char tmp[96];
	new_tmp(fc, tmp);
	/* Use align 1 because Hare supports @packed structs with unaligned scalar fields */
	pir_buf_printf(&fc->body, "    %s = load.%s %s, align 1\n",
		tmp, pir_vkind_str(k), ptr_reg);
	return pv_ssa(t, tmp, false);
}

/* Store value `val` of type `t` into `dst_ptr`. */
/* Copy an aggregate value between potentially aliasing pointers safely via memmove. */
static void
emit_agg_copy(struct fn_ctx *fc, const char *dst_ptr, const char *src_ptr, uint64_t size)
{
	if (size == 0 || strcmp(dst_ptr, src_ptr) == 0) {
		return;
	}
	pir_buf_printf(&fc->body, "    memmove %s, %s, %" PRIu64 ", align 1\n",
		dst_ptr, src_ptr, size);
}

static void
emit_store(struct fn_ctx *fc, const struct type *t, const char *dst_ptr, struct pir_val val)
{
	if (fc->terminated) {
		return;
	}
	const struct type *d = hare_canon_type(t);
	if (hare_type_is_zst(d) || val.repr == VR_VOID) {
		return;
	}
	if (d->storage == STORAGE_VALIST) {
		pir_buf_printf(&fc->body, "    va_copy %s, %s\n", dst_ptr, val.text);
		return;
	}
	if (hare_type_is_agg(d)) {
		emit_agg_copy(fc, dst_ptr, val.text, d->size);
		return;
	}
	enum pir_vkind k = hare_scalar_vkind(d);
	pir_buf_printf(&fc->body, "    store.%s %s, %s, align 1\n",
		pir_vkind_str(k), val.text, dst_ptr);
}

static void
emit_ptr_add_const(struct fn_ctx *fc, const char *base, uint64_t off, char out[96])
{
	if (off == 0) {
		snprintf(out, 96, "%s", base);
		return;
	}
	new_tmp(fc, out);
	pir_buf_printf(&fc->body, "    %s = ptr_add.i64 %s, %" PRIu64 "\n", out, base, off);
}

static void
emit_ptr_add_reg(struct fn_ctx *fc, const char *base, const char *off_i64, char out[96])
{
	new_tmp(fc, out);
	pir_buf_printf(&fc->body, "    %s = ptr_add.i64 %s, %s\n", out, base, off_i64);
}

/* Load fields of a Hare slice/string (`{ data: ptr, len: i64, cap: i64 }`).
 * Use align 1 because slices/strings may live inside @packed structs. */
static void
emit_load_slice(struct fn_ctx *fc, const char *sl_ptr,
                char out_data[96], char out_len[96], char out_cap[96])
{
	if (out_data) {
		new_tmp(fc, out_data);
		pir_buf_printf(&fc->body, "    %s = load.ptr %s, align 1\n", out_data, sl_ptr);
	}
	if (out_len) {
		char lp[96];
		emit_ptr_add_const(fc, sl_ptr, 8, lp);
		new_tmp(fc, out_len);
		pir_buf_printf(&fc->body, "    %s = load.i64 %s, align 1\n", out_len, lp);
	}
	if (out_cap) {
		char cp[96];
		emit_ptr_add_const(fc, sl_ptr, 16, cp);
		new_tmp(fc, out_cap);
		pir_buf_printf(&fc->body, "    %s = load.i64 %s, align 1\n", out_cap, cp);
	}
}

static void
emit_store_slice(struct fn_ctx *fc, const char *sl_ptr,
                 const char *data_ptr, const char *len_i64, const char *cap_i64)
{
	if (data_ptr) {
		pir_buf_printf(&fc->body, "    store.ptr %s, %s, align 1\n", data_ptr, sl_ptr);
	}
	if (len_i64) {
		char lp[96];
		emit_ptr_add_const(fc, sl_ptr, 8, lp);
		pir_buf_printf(&fc->body, "    store.i64 %s, %s, align 1\n", len_i64, lp);
	}
	if (cap_i64) {
		char cp[96];
		emit_ptr_add_const(fc, sl_ptr, 16, cp);
		pir_buf_printf(&fc->body, "    store.i64 %s, %s, align 1\n", cap_i64, cp);
	}
}

/* Integer width coercion helper using HIR `icvt_s`/`icvt_u` and typed immediates. */
static void
coerce_int(struct fn_ctx *fc, const char *val, enum pir_vkind src_k,
           enum pir_vkind dst_k, bool is_signed, char out[96])
{
	if (src_k == dst_k) {
		snprintf(out, 96, "%s", val);
		return;
	}
	new_tmp(fc, out);
	const char *op = is_signed ? "icvt_s" : "icvt_u";
	if (val[0] == '%') {
		pir_buf_printf(&fc->body, "    %s = %s.%s %s\n",
			out, op, pir_vkind_str(dst_k), val);
	} else {
		pir_buf_printf(&fc->body, "    %s = %s.%s %s: %s\n",
			out, op, pir_vkind_str(dst_k), val, pir_vkind_str(src_k));
	}
}

/* Convert an already-evaluated `src_val` of Hare type `src_type` into an
 * assignable `dst_type` stored at `dst_ptr` (handles int/float widening,
 * tagged-union wrapping/subset copy, array->slice, pointer subtypes, and identity). */
static void
emit_assign_convert(struct fn_ctx *fc, const struct type *dst_type,
                    const struct type *src_type, struct pir_val src_val,
                    const char *dst_ptr)
{
	if (fc->terminated || hare_type_is_zst(dst_type)) {
		return;
	}
	const struct type *dst_d = hare_canon_type(dst_type);
	const struct type *src_d = hare_canon_type(src_type);

	if (dst_d == src_d || type_equal(dst_d, src_d)) {
		emit_store(fc, dst_type, dst_ptr, src_val);
		return;
	}

	if (dst_d->storage == STORAGE_TAGGED) {
		const struct type *sub = tagged_select_subtype(NULL, dst_type, src_type, true);
		if (sub != NULL) {
			pir_buf_printf(&fc->body, "    store.i32 %" PRIu32 ", %s, align 1\n",
				sub->id, dst_ptr);
			if (!hare_type_is_zst(sub)) {
				uint64_t off = hare_tagged_memb_offset(sub);
				char vp[96];
				emit_ptr_add_const(fc, dst_ptr, off, vp);
				emit_assign_convert(fc, sub, src_type, src_val, vp);
			}
			return;
		}
		/* Compatible subset tagged union: copy min(src_size, dst_size) bytes safely */
		if (src_d->storage == STORAGE_TAGGED && src_val.repr == VR_ADDR) {
			uint64_t csz = (src_d->size < dst_d->size) ? src_d->size : dst_d->size;
			emit_agg_copy(fc, dst_ptr, src_val.text, csz);
			return;
		}
	}

	if (dst_d->storage == STORAGE_SLICE) {
		if (src_d->storage == STORAGE_SLICE) {
			emit_store(fc, dst_type, dst_ptr, src_val);
			return;
		}
		const struct type *arr_ty = src_d;
		if (arr_ty->storage == STORAGE_POINTER) {
			arr_ty = hare_canon_type(arr_ty->pointer.referent);
		}
		if (arr_ty->storage == STORAGE_ARRAY && arr_ty->array.kind != ARR_UNBOUNDED) {
			const char *dp = (arr_ty->array.length == 0) ? "null" : src_val.text;
			char lbuf[32];
			snprintf(lbuf, sizeof(lbuf), "%" PRIu64, arr_ty->array.length);
			emit_store_slice(fc, dst_ptr, dp, lbuf, lbuf);
			return;
		}
	}

	if (dst_d->storage == STORAGE_POINTER) {
		if (src_d->storage == STORAGE_NULL) {
			emit_store(fc, dst_type, dst_ptr, pv_ssa(dst_type, "null", true));
			return;
		}
		emit_store(fc, dst_type, dst_ptr, src_val);
		return;
	}

	if (!hare_type_is_agg(dst_d) && !hare_type_is_agg(src_d)) {
		enum pir_vkind fk = hare_scalar_vkind(src_d);
		enum pir_vkind tk = hare_scalar_vkind(dst_d);
		if (pir_vkind_is_int(fk) && pir_vkind_is_int(tk)) {
			if (fk != tk) {
				char wide[96];
				coerce_int(fc, src_val.text, fk, tk, type_is_signed(NULL, src_d), wide);
				emit_store(fc, dst_type, dst_ptr, pv_ssa(dst_type, wide, false));
				return;
			}
			emit_store(fc, dst_type, dst_ptr, src_val);
			return;
		}
		if (fk == PK_F32 && tk == PK_F64) {
			char wide[96];
			new_tmp(fc, wide);
			pir_buf_printf(&fc->body, "    %s = fpext.f64 %s\n", wide, src_val.text);
			emit_store(fc, dst_type, dst_ptr, pv_ssa(dst_type, wide, false));
			return;
		}
	}

	emit_store(fc, dst_type, dst_ptr, src_val);
}

/* Check whether tagged union `dst_tu` directly contains every non-`done` member of `iter_tu`. */
static bool
tagged_contains_all_non_done(const struct type *dst_tu, const struct type *iter_tu)
{
	const struct type *dd = hare_canon_type(dst_tu);
	const struct type *id = hare_canon_type(iter_tu);
	if (dd->storage != STORAGE_TAGGED || id->storage != STORAGE_TAGGED) {
		return false;
	}
	for (size_t i = 0; i < id->tagged.len; ++i) {
		const struct type *m = id->tagged.types[i];
		if (hare_canon_type(m)->storage == STORAGE_DONE) {
			continue;
		}
		bool found = false;
		for (size_t j = 0; j < dd->tagged.len; ++j) {
			if (dd->tagged.types[j] == m) {
				found = true;
				break;
			}
		}
		if (!found) {
			return false;
		}
	}
	return true;
}

static bool
tagged_contains_non_done_recursive(const struct type *dst_tu, const struct type *iter_tu)
{
	if (tagged_contains_all_non_done(dst_tu, iter_tu)) {
		return true;
	}
	const struct type *dd = hare_canon_type(dst_tu);
	if (dd->storage != STORAGE_TAGGED) {
		return false;
	}
	for (size_t i = 0; i < dd->tagged.len; ++i) {
		const struct type *m = dd->tagged.types[i];
		if (hare_canon_type(m)->storage == STORAGE_TAGGED &&
		    tagged_contains_non_done_recursive(m, iter_tu)) {
			return true;
		}
	}
	return false;
}

/* Assign a multi-variant iterator tagged union (already known not to hold `done`)
 * into an assignable target tagged union `dst_type` at `dst_ptr`. */
static void
emit_assign_tagged_minus_done(struct fn_ctx *fc, const struct type *dst_type,
                              const struct type *iter_tu, const char *src_ptr,
                              const char *dst_ptr)
{
	const struct type *dst_d = hare_canon_type(dst_type);
	const struct type *iter_d = hare_canon_type(iter_tu);
	if (tagged_contains_all_non_done(dst_d, iter_d)) {
		uint64_t csz = (iter_d->size < dst_d->size) ? iter_d->size : dst_d->size;
		emit_agg_copy(fc, dst_ptr, src_ptr, csz);
		return;
	}
	if (dst_d->storage == STORAGE_TAGGED) {
		for (size_t i = 0; i < dst_d->tagged.len; ++i) {
			const struct type *m = dst_d->tagged.types[i];
			if (hare_canon_type(m)->storage == STORAGE_TAGGED &&
			    tagged_contains_non_done_recursive(m, iter_d)) {
				pir_buf_printf(&fc->body, "    store.i32 %" PRIu32 ", %s, align 1\n",
					m->id, dst_ptr);
				char vp[96];
				emit_ptr_add_const(fc, dst_ptr, hare_tagged_memb_offset(m), vp);
				emit_assign_tagged_minus_done(fc, m, iter_d, src_ptr, vp);
				return;
			}
		}
	}
	uint64_t csz = (iter_d->size < dst_d->size) ? iter_d->size : dst_d->size;
	emit_agg_copy(fc, dst_ptr, src_ptr, csz);
}

/* ---- Scope & binding management ---- */

static void
bind_local(struct fn_ctx *fc, const struct scope_object *obj,
           const struct type *t, const char *ptr_reg)
{
	struct local_bind *lb = xcalloc(1, sizeof(*lb));
	lb->obj = obj;
	lb->type = t;
	snprintf(lb->ptr_reg, sizeof(lb->ptr_reg), "%s", ptr_reg);
	lb->next = fc->binds;
	fc->binds = lb;
}

static struct local_bind *
lookup_local(struct fn_ctx *fc, const struct scope_object *obj)
{
	for (struct local_bind *lb = fc->binds; lb; lb = lb->next) {
		if (lb->obj == obj) {
			return lb;
		}
	}
	return NULL;
}

static struct scope_frame *
push_scope(struct fn_ctx *fc, const struct scope *scope)
{
	struct scope_frame *sf = xcalloc(1, sizeof(*sf));
	sf->scope = scope;
	sf->parent = fc->scopes;
	fc->scopes = sf;
	return sf;
}

static void
pop_scope(struct fn_ctx *fc)
{
	struct scope_frame *sf = fc->scopes;
	fc->scopes = sf->parent;
	for (struct defer_node *dn = sf->defers; dn; ) {
		struct defer_node *next = dn->next;
		free(dn);
		dn = next;
	}
	free(sf);
}

static struct scope_frame *
find_scope(struct fn_ctx *fc, const struct scope *target)
{
	for (struct scope_frame *sf = fc->scopes; sf; sf = sf->parent) {
		if (sf->scope == target) {
			return sf;
		}
	}
	abort();
}

static void
run_defers(struct fn_ctx *fc, struct scope_frame *sf)
{
	if (!sf || !sf->defers || fc->terminated) {
		return;
	}
	struct defer_node *saved = sf->defers;
	while (sf->defers) {
		struct defer_node *dn = sf->defers;
		sf->defers = dn->next;
		struct scope_frame *ds = push_scope(fc, dn->expr->defer.scope);
		gen_expr(fc, dn->expr->defer.deferred);
		if (!fc->terminated) {
			run_defers(fc, ds);
		}
		pop_scope(fc);
		if (fc->terminated) {
			break;
		}
	}
	sf->defers = saved;
}

/* ---- Auto-deref & lvalue address computation ---- */

static struct pir_val
gen_autoderef(struct fn_ctx *fc, const struct expression *expr)
{
	struct pir_val v = gen_expr(fc, expr);
	if (fc->terminated) {
		return v;
	}
	const struct type *t = hare_canon_type(v.type);
	while (t->storage == STORAGE_POINTER) {
		const struct type *ref = t->pointer.referent;
		const struct type *ref_d = hare_canon_type(ref);
		if (ref_d->storage == STORAGE_POINTER) {
			v = emit_load(fc, ref, v.text);
			t = ref_d;
		} else {
			/* v.text is already a ptr to ref! */
			v.type = ref;
			v.repr = hare_type_is_agg(ref_d) ? VR_ADDR : VR_SSA;
			break;
		}
	}
	return v;
}

/* Compute the address (`ptr`) of an lvalue expression (ACCESS or UN_DEREF). */
static void
gen_lvalue_addr(struct fn_ctx *fc, const struct expression *expr,
                char out_ptr[96], const struct type **out_type)
{
	if (expr->type == EXPR_UNARITHM && expr->unarithm.op == UN_DEREF) {
		struct pir_val pv = gen_expr(fc, expr->unarithm.operand);
		if (fc->terminated) {
			out_ptr[0] = '\0';
			if (out_type) *out_type = expr->result;
			return;
		}
		const struct type *pt = hare_canon_type(pv.type);
		assert(pt->storage == STORAGE_POINTER);
		snprintf(out_ptr, 96, "%s", pv.text);
		if (out_type) *out_type = pt->pointer.referent;
		return;
	}
	assert(expr->type == EXPR_ACCESS);

	switch (expr->access.type) {
	case ACCESS_IDENTIFIER: {
		const struct scope_object *obj = expr->access.object;
		if (out_type) *out_type = obj->type;
		if (obj->otype == O_BIND) {
			struct local_bind *lb = lookup_local(fc, obj);
			assert(lb != NULL);
			snprintf(out_ptr, 96, "%s", lb->ptr_reg);
			return;
		}
		assert(obj->otype == O_DECL);
		const char *sym = ensure_decl_extern(fc->m, obj);
		new_tmp(fc, out_ptr);
		pir_buf_printf(&fc->body, "    %s = addr ", out_ptr);
		pir_buf_sym(&fc->body, map_pir_sym(fc->m, sym));
		pir_buf_putc(&fc->body, '\n');
		return;
	}
	case ACCESS_INDEX: {
		struct pir_val arr = gen_autoderef(fc, expr->access.array);
		if (fc->terminated) {
			out_ptr[0] = '\0';
			if (out_type) *out_type = expr->result;
			return;
		}
		const struct type *aty = hare_canon_type(arr.type);
		bool check_bounds = !expr->access.bounds_checked;
		char base_ptr[96], len_reg[96];

		if (aty->storage == STORAGE_SLICE) {
			emit_load_slice(fc, arr.text, base_ptr, len_reg, NULL);
		} else {
			assert(aty->storage == STORAGE_ARRAY);
			snprintf(base_ptr, sizeof(base_ptr), "%s", arr.text);
			if (aty->array.kind == ARR_UNBOUNDED) {
				check_bounds = false;
			} else {
				snprintf(len_reg, sizeof(len_reg), "%" PRIu64, aty->array.length);
			}
		}

		struct pir_val idx = gen_expr(fc, expr->access.index);
		if (fc->terminated) {
			out_ptr[0] = '\0';
			if (out_type) *out_type = expr->result;
			return;
		}
		char idx64[96];
		coerce_int(fc, idx.text, hare_scalar_vkind(idx.type), PK_I64, false, idx64);

		if (check_bounds) {
			char ok[96];
			new_tmp(fc, ok);
			pir_buf_printf(&fc->body, "    %s = cmp_lt_u.i64 %s, %s\n", ok, idx64, len_reg);
			emit_fixed_check(fc, expr->loc, ABORT_OOB, ok);
		}

		uint64_t esz = expr->result->size;
		if (esz == 0) {
			snprintf(out_ptr, 96, "%s", base_ptr);
		} else {
			char off[96];
			new_tmp(fc, off);
			pir_buf_printf(&fc->body, "    %s = mul.i64 %s, %" PRIu64 "\n", off, idx64, esz);
			emit_ptr_add_reg(fc, base_ptr, off, out_ptr);
		}
		if (out_type) *out_type = expr->result;
		return;
	}
	case ACCESS_FIELD: {
		const struct struct_field *f = expr->access.field;
		struct pir_val st = gen_autoderef(fc, expr->access._struct);
		if (fc->terminated) {
			out_ptr[0] = '\0';
			if (out_type) *out_type = f->type;
			return;
		}
		emit_ptr_add_const(fc, st.text, f->offset, out_ptr);
		if (out_type) *out_type = f->type;
		return;
	}
	case ACCESS_TUPLE: {
		const struct type_tuple *tp = expr->access.tvalue;
		struct pir_val tup = gen_autoderef(fc, expr->access.tuple);
		if (fc->terminated) {
			out_ptr[0] = '\0';
			if (out_type) *out_type = tp->type;
			return;
		}
		emit_ptr_add_const(fc, tup.text, tp->offset, out_ptr);
		if (out_type) *out_type = tp->type;
		return;
	}
	}
	abort();
}

/* ---- Match / type-test / type-assertion engine ---- */

struct match_ctx {
	struct pir_val obj;
	const struct type *ref_type;
	bool is_tagged;
	bool is_nullable_ptr;
	bool is_tagged_ptr;
	char is_null_i8[96];
	char tag_i32[96];
	char tag_slot[96]; /* stack slot when nullable_ptr & tagged_ptr */
};

static void
begin_match(struct fn_ctx *fc, struct match_ctx *mc, struct pir_val obj)
{
	memset(mc, 0, sizeof(*mc));
	mc->obj = obj;
	const struct type *ot = hare_canon_type(obj.type);
	mc->is_tagged = (ot->storage == STORAGE_TAGGED);
	mc->ref_type = ot;
	if (ot->storage == STORAGE_POINTER) {
		mc->is_nullable_ptr = ot->pointer.nullable;
		mc->ref_type = hare_canon_type(ot->pointer.referent);
		mc->is_tagged_ptr = (mc->ref_type->storage == STORAGE_TAGGED);
	}
	assert(mc->is_tagged || mc->is_nullable_ptr || mc->is_tagged_ptr);

	if (mc->is_nullable_ptr) {
		new_tmp(fc, mc->is_null_i8);
		pir_buf_printf(&fc->body, "    %s = cmp_eq.ptr %s, null\n",
			mc->is_null_i8, obj.text);
		if (mc->is_tagged_ptr) {
			alloc_slot(fc, &builtin_type_u32, mc->tag_slot);
			char lcont[64], lload[64];
			new_lbl(fc, "mcont", lcont);
			new_lbl(fc, "mtag", lload);
			emit_br(fc, mc->is_null_i8, lcont, lload);
			emit_label(fc, lload);
			char tld[96];
			new_tmp(fc, tld);
			pir_buf_printf(&fc->body, "    %s = load.i32 %s, align 1\n", tld, obj.text);
			pir_buf_printf(&fc->body, "    store.i32 %s, %s, align 4\n", tld, mc->tag_slot);
			emit_label(fc, lcont);
		}
	} else if (mc->is_tagged || mc->is_tagged_ptr) {
		new_tmp(fc, mc->tag_i32);
		pir_buf_printf(&fc->body, "    %s = load.i32 %s, align 1\n",
			mc->tag_i32, obj.text);
	}
}

/* Recursively find a nested STORAGE_TAGGED member of `tu` that contains `subset`
 * directly or transitively via tagged_subset_compat. */
static const struct type *
find_nested_subset_member(const struct type *tu, const struct type *subset)
{
	const struct type *d = hare_canon_type(tu);
	if (d->storage != STORAGE_TAGGED) {
		return NULL;
	}
	for (size_t i = 0; i < d->tagged.len; ++i) {
		const struct type *m = d->tagged.types[i];
		if (hare_canon_type(m)->storage != STORAGE_TAGGED) {
			continue;
		}
		if (tagged_subset_compat(NULL, m, subset) ||
		    find_nested_subset_member(m, subset) != NULL) {
			return m;
		}
	}
	return NULL;
}

static void
load_match_tag(struct fn_ctx *fc, const struct match_ctx *mc, char out_i32[96])
{
	if (mc->tag_slot[0]) {
		new_tmp(fc, out_i32);
		pir_buf_printf(&fc->body, "    %s = load.i32 %s, align 4\n", out_i32, mc->tag_slot);
	} else {
		snprintf(out_i32, 96, "%s", mc->tag_i32);
	}
}

/* Test whether `mc->obj` matches `ctype`.
 * If `skip_lbl != NULL`, jumps to `skip_lbl` on mismatch and leaves execution at the matched block.
 * If `out_bool != NULL`, writes `i8` (`0`/`1`) result into `out_bool` (without skipping).
 * Returns the extracted inner value (valid when matched). */
static struct pir_val
emit_match_test(struct fn_ctx *fc, const struct match_ctx *mc,
                const struct type *ctype, char out_bool[96], const char *skip_lbl)
{
	if (mc->is_nullable_ptr && !mc->is_tagged_ptr) {
		char cmp[96];
		new_tmp(fc, cmp);
		if (hare_canon_type(ctype)->storage == STORAGE_NULL) {
			pir_buf_printf(&fc->body, "    %s = cmp_eq.ptr %s, null\n", cmp, mc->obj.text);
		} else {
			pir_buf_printf(&fc->body, "    %s = cmp_ne.ptr %s, null\n", cmp, mc->obj.text);
		}
		if (out_bool) {
			snprintf(out_bool, 96, "%s", cmp);
		}
		if (skip_lbl) {
			char lmatch[64];
			new_lbl(fc, "mhit", lmatch);
			emit_br(fc, cmp, lmatch, skip_lbl);
			emit_label(fc, lmatch);
		}
		struct pir_val copy = mc->obj;
		copy.type = ctype;
		return copy;
	}

	/* Tagged union (value or pointer) */
	const struct type *case_tag_type = ctype;
	if (mc->is_tagged_ptr && hare_canon_type(ctype)->storage == STORAGE_POINTER) {
		case_tag_type = hare_canon_type(ctype)->pointer.referent;
	}

	char lmatch[64], lfail[64], ldone[64];
	char bslot[96] = {0};
	new_lbl(fc, "mhit", lmatch);
	if (out_bool) {
		alloc_slot(fc, &builtin_type_bool, bslot);
		new_lbl(fc, "mfail", lfail);
		new_lbl(fc, "mdone", ldone);
	}
	const char *fail_target = skip_lbl ? skip_lbl : lfail;

	/* If nullable pointer to tagged union, check null first when testing a non-null type */
	if (mc->is_nullable_ptr && mc->is_tagged_ptr) {
		if (hare_canon_type(ctype)->storage == STORAGE_NULL) {
			if (out_bool) {
				snprintf(out_bool, 96, "%s", mc->is_null_i8);
				return PV_VOID;
			}
			emit_br(fc, mc->is_null_i8, lmatch, fail_target);
			emit_label(fc, lmatch);
			return PV_VOID;
		}
		char lnn[64];
		new_lbl(fc, "mnonnull", lnn);
		emit_br(fc, mc->is_null_i8, fail_target, lnn);
		emit_label(fc, lnn);
	}

	char cur_tag[96];
	load_match_tag(fc, mc, cur_tag);

	char sub_ptr[96];
	snprintf(sub_ptr, sizeof(sub_ptr), "%s", mc->obj.text);
	const struct type *cur_tu = mc->ref_type;
	uint64_t matched_offset = 0;

	/* Walk nested aliased tagged unions until we either match `case_tag_type`
	 * as a direct member or reach the tagged union containing `case_tag_type` as a subset. */
	for (;;) {
		const struct type *test = tagged_select_subtype(NULL, cur_tu, case_tag_type, true);
		if (test != NULL) {
			char cmp[96], lsub[64];
			new_tmp(fc, cmp);
			new_lbl(fc, "msub", lsub);
			pir_buf_printf(&fc->body, "    %s = cmp_eq.i32 %s, %" PRIu32 "\n",
				cmp, cur_tag, test->id);
			emit_br(fc, cmp, lsub, fail_target);
			emit_label(fc, lsub);

			uint64_t offs = hare_tagged_memb_offset(test);
			matched_offset += offs;

			if (test == case_tag_type ||
			    type_dealias(NULL, test) == type_dealias(NULL, case_tag_type) ||
			    hare_canon_type(test)->storage != STORAGE_TAGGED) {
				emit_jmp(fc, lmatch);
				break;
			}

			char np[96];
			emit_ptr_add_const(fc, sub_ptr, offs, np);
			snprintf(sub_ptr, sizeof(sub_ptr), "%s", np);
			new_tmp(fc, cur_tag);
			pir_buf_printf(&fc->body, "    %s = load.i32 %s, align 1\n",
				cur_tag, sub_ptr);
			cur_tu = test;
			continue;
		}

		/* Not a direct subtype: check if `case_tag_type` is a subset of `cur_tu`,
		 * or nested inside a `STORAGE_TAGGED` member of `cur_tu`. */
		if (!tagged_subset_compat(NULL, cur_tu, case_tag_type)) {
			const struct type *nest = find_nested_subset_member(cur_tu, case_tag_type);
			if (nest != NULL) {
				char cmp[96], lsub[64];
				new_tmp(fc, cmp);
				new_lbl(fc, "msub", lsub);
				pir_buf_printf(&fc->body, "    %s = cmp_eq.i32 %s, %" PRIu32 "\n",
					cmp, cur_tag, nest->id);
				emit_br(fc, cmp, lsub, fail_target);
				emit_label(fc, lsub);

				uint64_t offs = hare_tagged_memb_offset(nest);
				matched_offset += offs;
				char np[96];
				emit_ptr_add_const(fc, sub_ptr, offs, np);
				snprintf(sub_ptr, sizeof(sub_ptr), "%s", np);
				new_tmp(fc, cur_tag);
				pir_buf_printf(&fc->body, "    %s = load.i32 %s, align 1\n",
					cur_tag, sub_ptr);
				cur_tu = nest;
				continue;
			}
		}

		/* Subset tagged union at `cur_tu` (offset `matched_offset`):
		 * match if `cur_tag` equals any member of `case_tag_type`. */
		const struct type *ctd = hare_canon_type(case_tag_type);
		assert(ctd->storage == STORAGE_TAGGED);
		for (size_t i = 0; i < ctd->tagged.len; ++i) {
			char cmp[96], lnx[64];
			new_tmp(fc, cmp);
			new_lbl(fc, "msubset", lnx);
			pir_buf_printf(&fc->body, "    %s = cmp_eq.i32 %s, %" PRIu32 "\n",
				cmp, cur_tag, ctd->tagged.types[i]->id);
			emit_br(fc, cmp, lmatch, lnx);
			emit_label(fc, lnx);
		}
		emit_jmp(fc, fail_target);
		break;
	}

	if (out_bool) {
		emit_label(fc, lmatch);
		pir_buf_printf(&fc->body, "    store.i8 1, %s, align 1\n", bslot);
		emit_jmp(fc, ldone);
		emit_label(fc, lfail);
		pir_buf_printf(&fc->body, "    store.i8 0, %s, align 1\n", bslot);
		emit_jmp(fc, ldone);
		emit_label(fc, ldone);
		new_tmp(fc, out_bool);
		pir_buf_printf(&fc->body, "    %s = load.i8 %s, align 1\n", out_bool, bslot);
		return PV_VOID;
	}

	emit_label(fc, lmatch);
	if (hare_type_is_zst(ctype)) {
		return PV_VOID;
	}
	char payload_ptr[96];
	emit_ptr_add_const(fc, mc->obj.text, matched_offset, payload_ptr);
	if (mc->is_tagged) {
		return emit_load(fc, ctype, payload_ptr);
	}
	/* Pointer to tagged union -> pointer to member */
	return pv_ssa(ctype, payload_ptr, false);
}

/* ---- Subslice bounds helper ---- */

static void
emit_subslice_info(struct fn_ctx *fc, const struct expression *expr,
                   const char *oldlen, const char *oldcap,
                   char out_start[96], char out_end[96],
                   char out_newlen[96], char out_newcap[96])
{
	assert(expr->type == EXPR_SLICE);
	enum { F_START = 1, F_END = 2, F_LEN = 4 };
	int mask = oldlen ? F_LEN : 0;

	char s_reg[96], e_reg[96], nl_reg[96], nc_reg[96];
	if (expr->slice.start) {
		struct pir_val sv = gen_expr(fc, expr->slice.start);
		if (fc->terminated) {
			if (out_start)  out_start[0] = '\0';
			if (out_end)    out_end[0] = '\0';
			if (out_newlen) out_newlen[0] = '\0';
			if (out_newcap) out_newcap[0] = '\0';
			return;
		}
		coerce_int(fc, sv.text, hare_scalar_vkind(sv.type), PK_I64, false, s_reg);
		mask |= F_START;
	} else {
		snprintf(s_reg, sizeof(s_reg), "0");
	}
	if (expr->slice.end) {
		struct pir_val ev = gen_expr(fc, expr->slice.end);
		if (fc->terminated) {
			if (out_start)  out_start[0] = '\0';
			if (out_end)    out_end[0] = '\0';
			if (out_newlen) out_newlen[0] = '\0';
			if (out_newcap) out_newcap[0] = '\0';
			return;
		}
		coerce_int(fc, ev.text, hare_scalar_vkind(ev.type), PK_I64, false, e_reg);
		mask |= F_END;
	} else {
		snprintf(e_reg, sizeof(e_reg), "%s", oldlen);
	}

	char valid[96] = {0};
	switch (mask) {
	case F_START | F_END | F_LEN: {
		char c1[96], c2[96];
		new_tmp(fc, c1);
		new_tmp(fc, c2);
		new_tmp(fc, valid);
		pir_buf_printf(&fc->body, "    %s = cmp_le_u.i64 %s, %s\n", c1, s_reg, e_reg);
		pir_buf_printf(&fc->body, "    %s = cmp_le_u.i64 %s, %s\n", c2, e_reg, oldlen);
		pir_buf_printf(&fc->body, "    %s = and.i8 %s, %s\n", valid, c1, c2);
		new_tmp(fc, nl_reg);
		pir_buf_printf(&fc->body, "    %s = sub.i64 %s, %s\n", nl_reg, e_reg, s_reg);
		new_tmp(fc, nc_reg);
		pir_buf_printf(&fc->body, "    %s = sub.i64 %s, %s\n", nc_reg, oldcap, s_reg);
		break;
	}
	case F_START | F_LEN:
		new_tmp(fc, valid);
		pir_buf_printf(&fc->body, "    %s = cmp_le_u.i64 %s, %s\n", valid, s_reg, oldlen);
		new_tmp(fc, nl_reg);
		pir_buf_printf(&fc->body, "    %s = sub.i64 %s, %s\n", nl_reg, oldlen, s_reg);
		new_tmp(fc, nc_reg);
		pir_buf_printf(&fc->body, "    %s = sub.i64 %s, %s\n", nc_reg, oldcap, s_reg);
		break;
	case F_END | F_LEN:
		new_tmp(fc, valid);
		pir_buf_printf(&fc->body, "    %s = cmp_le_u.i64 %s, %s\n", valid, e_reg, oldlen);
		snprintf(nl_reg, sizeof(nl_reg), "%s", e_reg);
		snprintf(nc_reg, sizeof(nc_reg), "%s", oldcap);
		break;
	case F_START | F_END:
		new_tmp(fc, valid);
		pir_buf_printf(&fc->body, "    %s = cmp_le_u.i64 %s, %s\n", valid, s_reg, e_reg);
		new_tmp(fc, nl_reg);
		pir_buf_printf(&fc->body, "    %s = sub.i64 %s, %s\n", nl_reg, e_reg, s_reg);
		snprintf(nc_reg, sizeof(nc_reg), "%s", nl_reg);
		break;
	case F_LEN:
		snprintf(nl_reg, sizeof(nl_reg), "%s", oldlen);
		snprintf(nc_reg, sizeof(nc_reg), "%s", oldcap);
		break;
	case F_END:
		snprintf(nl_reg, sizeof(nl_reg), "%s", e_reg);
		snprintf(nc_reg, sizeof(nc_reg), "%s", e_reg);
		break;
	default:
		abort();
	}

	if (valid[0] && !expr->slice.bounds_checked) {
		emit_fixed_check(fc, expr->loc, ABORT_OOB, valid);
	}
	if (out_start)  snprintf(out_start, 96, "%s", s_reg);
	if (out_end)    snprintf(out_end, 96, "%s", e_reg);
	if (out_newlen) snprintf(out_newlen, 96, "%s", nl_reg);
	if (out_newcap) snprintf(out_newcap, 96, "%s", nc_reg);
}

/* Fill remaining elements of an expandable array starting at `base_ptr + filled * esz`
 * by repeating the element at `base_ptr + (filled - 1) * esz`. */
static void
emit_repeat_last_elem(struct fn_ctx *fc, const char *base_ptr,
                      const char *filled_i64, const char *total_i64, uint64_t esz)
{
	if (esz == 0) {
		return;
	}
	/* Loop: for i = filled; i < total; i += 1 { memcpy(base + i*esz, base + (filled-1)*esz, esz) } */
	char idx_slot[96];
	alloc_slot(fc, &builtin_type_size, idx_slot);
	pir_buf_printf(&fc->body, "    store.i64 %s, %s, align 8\n", filled_i64, idx_slot);

	char last_idx[96], last_off[96], last_ptr[96];
	new_tmp(fc, last_idx);
	pir_buf_printf(&fc->body, "    %s = sub.i64 %s, 1\n", last_idx, filled_i64);
	new_tmp(fc, last_off);
	pir_buf_printf(&fc->body, "    %s = mul.i64 %s, %" PRIu64 "\n", last_off, last_idx, esz);
	emit_ptr_add_reg(fc, base_ptr, last_off, last_ptr);

	char lhdr[64], lbody[64], lend[64];
	new_lbl(fc, "fillh", lhdr);
	new_lbl(fc, "fillb", lbody);
	new_lbl(fc, "fille", lend);
	emit_label(fc, lhdr);
	char cur[96], cond[96];
	new_tmp(fc, cur);
	pir_buf_printf(&fc->body, "    %s = load.i64 %s, align 8\n", cur, idx_slot);
	new_tmp(fc, cond);
	pir_buf_printf(&fc->body, "    %s = cmp_lt_u.i64 %s, %s\n", cond, cur, total_i64);
	emit_br(fc, cond, lbody, lend);
	emit_label(fc, lbody);
	char off[96], dst[96], nxt[96];
	new_tmp(fc, off);
	pir_buf_printf(&fc->body, "    %s = mul.i64 %s, %" PRIu64 "\n", off, cur, esz);
	emit_ptr_add_reg(fc, base_ptr, off, dst);
	pir_buf_printf(&fc->body, "    memcpy %s, %s, %" PRIu64 ", align 1\n", dst, last_ptr, esz);
	new_tmp(fc, nxt);
	pir_buf_printf(&fc->body, "    %s = add.i64 %s, 1\n", nxt, cur);
	pir_buf_printf(&fc->body, "    store.i64 %s, %s, align 8\n", nxt, idx_slot);
	emit_jmp(fc, lhdr);
	emit_label(fc, lend);
}

/* ---- Binary arithmetic / comparison helper ---- */

static struct pir_val
emit_binarithm_vals(struct fn_ctx *fc, const struct type *res_type,
                    const struct type *ltype, const struct type *rtype,
                    enum binarithm_operator op,
                    struct pir_val lv, struct pir_val rv)
{
	const struct type *ld = hare_canon_type(ltype);
	const struct type *rd = hare_canon_type(rtype);

	if (ld->storage == STORAGE_STRING) {
		ensure_rt_extern(fc->m, "rt.strcmp");
		char eq[96];
		new_tmp(fc, eq);
		pir_buf_printf(&fc->body, "    %s = call @\"rt.strcmp\"(%s, %s)\n",
			eq, lv.text, rv.text);
		if (op == BIN_NEQUAL) {
			char neq[96];
			new_tmp(fc, neq);
			pir_buf_printf(&fc->body, "    %s = xor.i8 %s, 1\n", neq, eq);
			return pv_ssa(res_type, neq, false);
		}
		return pv_ssa(res_type, eq, false);
	}

	if (ld->storage == STORAGE_POINTER || ld->storage == STORAGE_NULL ||
	    rd->storage == STORAGE_POINTER || rd->storage == STORAGE_NULL) {
		const char *ltxt = (ld->storage == STORAGE_NULL) ? "null" : lv.text;
		const char *rtxt = (rd->storage == STORAGE_NULL) ? "null" : rv.text;
		char res[96];
		new_tmp(fc, res);
		const char *cmp = (op == BIN_LEQUAL) ? "cmp_eq.ptr" : "cmp_ne.ptr";
		pir_buf_printf(&fc->body, "    %s = %s %s, %s\n", res, cmp, ltxt, rtxt);
		return pv_ssa(res_type, res, false);
	}

	enum pir_vkind lk = hare_scalar_vkind(ld);
	enum pir_vkind rk = hare_scalar_vkind(rd);
	bool is_sgn = type_is_signed(NULL, ld);
	char rtext[96];
	if (pir_vkind_is_int(lk) && pir_vkind_is_int(rk) && lk != rk) {
		coerce_int(fc, rv.text, rk, lk, type_is_signed(NULL, rd), rtext);
	} else {
		snprintf(rtext, sizeof(rtext), "%s", rv.text);
	}

	char res[96];
	new_tmp(fc, res);

	if (pir_vkind_is_float(lk)) {
		const char *fop = NULL;
		switch (op) {
		case BIN_PLUS:      fop = "fadd"; break;
		case BIN_MINUS:     fop = "fsub"; break;
		case BIN_TIMES:     fop = "fmul"; break;
		case BIN_DIV:       fop = "fdiv"; break;
		case BIN_LEQUAL:    fop = "fcmp_oeq"; break;
		case BIN_NEQUAL:    fop = "fcmp_une"; break;
		case BIN_LESS:      fop = "fcmp_olt"; break;
		case BIN_LESSEQ:    fop = "fcmp_ole"; break;
		case BIN_GREATER:   fop = "fcmp_ogt"; break;
		case BIN_GREATEREQ: fop = "fcmp_oge"; break;
		default: abort();
		}
		pir_buf_printf(&fc->body, "    %s = %s.%s %s, %s\n",
			res, fop, pir_vkind_str(lk), lv.text, rtext);
		return pv_ssa(res_type, res, false);
	}

	const char *iop = NULL;
	const char *flag = "";
	switch (op) {
	case BIN_PLUS:      iop = "add"; break;
	case BIN_MINUS:     iop = "sub"; break;
	case BIN_TIMES:     iop = "mul"; break;
	case BIN_DIV:       iop = is_sgn ? "div_s" : "div_u"; flag = is_sgn ? " [wrap]" : ""; break;
	case BIN_MODULO:    iop = is_sgn ? "rem_s" : "rem_u"; flag = is_sgn ? " [wrap]" : ""; break;
	case BIN_BAND:      iop = "and"; break;
	case BIN_BOR:       iop = "or"; break;
	case BIN_BXOR:      iop = "xor"; break;
	case BIN_LXOR:      iop = "xor"; break;
	case BIN_LSHIFT:    iop = "shl"; break;
	case BIN_RSHIFT:    iop = is_sgn ? "sar" : "shr"; break;
	case BIN_LEQUAL:    iop = "cmp_eq"; break;
	case BIN_NEQUAL:    iop = "cmp_ne"; break;
	case BIN_LESS:      iop = is_sgn ? "cmp_lt_s" : "cmp_lt_u"; break;
	case BIN_LESSEQ:    iop = is_sgn ? "cmp_le_s" : "cmp_le_u"; break;
	case BIN_GREATER:   iop = is_sgn ? "cmp_gt_s" : "cmp_gt_u"; break;
	case BIN_GREATEREQ: iop = is_sgn ? "cmp_ge_s" : "cmp_ge_u"; break;
	default: abort();
	}
	pir_buf_printf(&fc->body, "    %s = %s.%s %s, %s%s\n",
		res, iop, pir_vkind_str(lk), lv.text, rtext, flag);
	return pv_ssa(res_type, res, false);
}

/* ---- Expression generators ---- */

static void
gen_expr_literal_into(struct fn_ctx *fc, const struct expression *expr, const char *dst_ptr)
{
	const struct type *d = hare_canon_type(expr->result);
	const struct expression_literal *lit = &expr->literal;

	if (hare_type_is_zst(d)) {
		return;
	}
	if (lit->object) {
		const char *sym = ensure_decl_extern(fc->m, lit->object);
		char base[96], ptr[96];
		new_tmp(fc, base);
		pir_buf_printf(&fc->body, "    %s = addr ", base);
		pir_buf_sym(&fc->body, map_pir_sym(fc->m, sym));
		pir_buf_putc(&fc->body, '\n');

		if (d->storage == STORAGE_SLICE) {
			uint64_t off = lit->slice.offset + lit->slice.start * d->slice.members->size;
			emit_ptr_add_const(fc, base, off, ptr);
			char lbuf[32], cbuf[32];
			snprintf(lbuf, sizeof(lbuf), "%zu", lit->slice.len);
			snprintf(cbuf, sizeof(cbuf), "%zu", lit->slice.cap);
			emit_store_slice(fc, dst_ptr, ptr, lbuf, cbuf);
			return;
		}
		if (lit->ival != 0) {
			new_tmp(fc, ptr);
			pir_buf_printf(&fc->body, "    %s = ptr_add.i64 %s, %" PRIi64 "\n",
				ptr, base, lit->ival);
		} else {
			snprintf(ptr, sizeof(ptr), "%s", base);
		}
		emit_store(fc, expr->result, dst_ptr, pv_ssa(expr->result, ptr, false));
		return;
	}

	switch (d->storage) {
	case STORAGE_ARRAY: {
		uint64_t esz = d->array.members->size;
		uint64_t i = 0;
		for (const struct array_literal *c = lit->array; c; c = c->next, ++i) {
			char ep[96];
			emit_ptr_add_const(fc, dst_ptr, i * esz, ep);
			gen_expr_into(fc, c->value, ep);
			if (fc->terminated) return;
		}
		return;
	}
	case STORAGE_SLICE: {
		if (lit->slice.array == NULL) {
			emit_store_slice(fc, dst_ptr, "null", "0", "0");
			return;
		}
		/* Materialize backing array into a stack slot */
		uint64_t esz = d->slice.members->size;
		uint64_t n = 0;
		for (const struct array_literal *c = lit->slice.array; c; c = c->next) {
			++n;
		}
		char data_ptr[96];
		if (n > 0 && esz > 0) {
			char arr_slot[96];
			new_tmp(fc, arr_slot);
			pir_buf_printf(&fc->entry_allocs, "    %s = alloca.ptr %" PRIu64 ", align %u\n",
				arr_slot, n * esz, (unsigned)hare_type_align(d->slice.members));
			uint64_t i = 0;
			for (const struct array_literal *c = lit->slice.array; c; c = c->next, ++i) {
				char ep[96];
				emit_ptr_add_const(fc, arr_slot, i * esz, ep);
				gen_expr_into(fc, c->value, ep);
				if (fc->terminated) return;
			}
			emit_ptr_add_const(fc, arr_slot, lit->slice.start * esz, data_ptr);
		} else {
			snprintf(data_ptr, sizeof(data_ptr), "null");
		}
		char lbuf[32], cbuf[32];
		snprintf(lbuf, sizeof(lbuf), "%zu", lit->slice.len);
		snprintf(cbuf, sizeof(cbuf), "%zu", lit->slice.cap);
		emit_store_slice(fc, dst_ptr, data_ptr, lbuf, cbuf);
		return;
	}
	case STORAGE_STRING: {
		size_t slen = lit->string.len;
		if (slen == 0) {
			emit_store_slice(fc, dst_ptr, "null", "0", "0");
			return;
		}
		char dname[64];
		snprintf(dname, sizeof(dname), "__hstr_d_%d", fc->m->data_id++);
		pir_buf_printf(&fc->m->data_buf, ".rodata @%s, align 1\n    .bytes ", dname);
		pir_buf_quoted_bytes(&fc->m->data_buf, lit->string.value, slen);
		pir_buf_puts(&fc->m->data_buf, "\n.enddata\n");

		char dp[96];
		new_tmp(fc, dp);
		pir_buf_printf(&fc->body, "    %s = addr @%s\n", dp, dname);
		char lbuf[32];
		snprintf(lbuf, sizeof(lbuf), "%zu", slen);
		emit_store_slice(fc, dst_ptr, dp, lbuf, lbuf);
		return;
	}
	case STORAGE_STRUCT: {
		for (const struct struct_literal *f = lit->_struct; f; f = f->next) {
			if (hare_type_is_zst(f->field->type)) {
				continue;
			}
			char fp[96];
			emit_ptr_add_const(fc, dst_ptr, f->field->offset, fp);
			gen_expr_into(fc, f->value, fp);
			if (fc->terminated) return;
		}
		return;
	}
	case STORAGE_UNION: {
		if (d->size > 0) {
			pir_buf_printf(&fc->body, "    memset %s, 0, %" PRIu64 ", align 1\n",
				dst_ptr, d->size);
		}
		for (const struct struct_literal *f = lit->_struct; f; f = f->next) {
			if (hare_type_is_zst(f->field->type)) {
				continue;
			}
			char fp[96];
			emit_ptr_add_const(fc, dst_ptr, f->field->offset, fp);
			gen_expr_into(fc, f->value, fp);
			if (fc->terminated) return;
		}
		return;
	}
	case STORAGE_TUPLE: {
		for (const struct tuple_literal *tp = lit->tuple; tp; tp = tp->next) {
			if (hare_type_is_zst(tp->field->type)) {
				continue;
			}
			char fp[96];
			emit_ptr_add_const(fc, dst_ptr, tp->field->offset, fp);
			gen_expr_into(fc, tp->value, fp);
			if (fc->terminated) return;
		}
		return;
	}
	case STORAGE_TAGGED: {
		pir_buf_printf(&fc->body, "    store.i32 %" PRIu32 ", %s, align 1\n",
			lit->tagged.tag->id, dst_ptr);
		if (!hare_type_is_zst(lit->tagged.tag)) {
			uint64_t off = hare_tagged_memb_offset(lit->tagged.tag);
			char vp[96];
			emit_ptr_add_const(fc, dst_ptr, off, vp);
			gen_expr_into(fc, lit->tagged.value, vp);
		}
		return;
	}
	default: {
		struct pir_val sv = gen_expr(fc, expr);
		emit_store(fc, expr->result, dst_ptr, sv);
		return;
	}
	}
}

static struct pir_val
gen_expr_literal(struct fn_ctx *fc, const struct expression *expr)
{
	const struct type *d = hare_canon_type(expr->result);
	const struct expression_literal *lit = &expr->literal;

	if (hare_type_is_zst(d)) {
		return PV_VOID;
	}
	if (hare_type_is_agg(d)) {
		char slot[96];
		alloc_slot(fc, d, slot);
		gen_expr_literal_into(fc, expr, slot);
		return pv_addr(expr->result, slot);
	}
	if (lit->object) {
		const char *sym = ensure_decl_extern(fc->m, lit->object);
		char base[96], ptr[96];
		new_tmp(fc, base);
		pir_buf_printf(&fc->body, "    %s = addr ", base);
		pir_buf_sym(&fc->body, map_pir_sym(fc->m, sym));
		pir_buf_putc(&fc->body, '\n');
		if (lit->ival != 0) {
			new_tmp(fc, ptr);
			pir_buf_printf(&fc->body, "    %s = ptr_add.i64 %s, %" PRIi64 "\n",
				ptr, base, lit->ival);
			return pv_ssa(expr->result, ptr, false);
		}
		return pv_ssa(expr->result, base, false);
	}

	if (d->storage == STORAGE_ENUM) {
		d = hare_canon_type(d->alias.type);
	}
	char buf[96];
	switch (d->storage) {
	case STORAGE_BOOL:
		snprintf(buf, sizeof(buf), "%u", lit->bval ? 1u : 0u);
		return pv_ssa(expr->result, buf, true);
	case STORAGE_I8:
	case STORAGE_U8:
		snprintf(buf, sizeof(buf), "%u", (unsigned)(lit->uval & 0xFFu));
		return pv_ssa(expr->result, buf, true);
	case STORAGE_I16:
	case STORAGE_U16:
		snprintf(buf, sizeof(buf), "%u", (unsigned)(lit->uval & 0xFFFFu));
		return pv_ssa(expr->result, buf, true);
	case STORAGE_I32:
	case STORAGE_U32:
	case STORAGE_INT:
	case STORAGE_UINT:
	case STORAGE_RUNE:
		snprintf(buf, sizeof(buf), "%" PRIu32, (uint32_t)lit->uval);
		return pv_ssa(expr->result, buf, true);
	case STORAGE_I64:
	case STORAGE_U64:
	case STORAGE_SIZE:
	case STORAGE_UINTPTR:
		snprintf(buf, sizeof(buf), "%" PRIu64, (uint64_t)lit->uval);
		return pv_ssa(expr->result, buf, true);
	case STORAGE_F32: {
		float f = (float)lit->fval;
		uint32_t bits = 0;
		memcpy(&bits, &f, sizeof(bits));
		snprintf(buf, sizeof(buf), "f32:0x%08" PRIx32, bits);
		return pv_ssa(expr->result, buf, true);
	}
	case STORAGE_F64: {
		double f = lit->fval;
		uint64_t bits = 0;
		memcpy(&bits, &f, sizeof(bits));
		snprintf(buf, sizeof(buf), "f64:0x%016" PRIx64, bits);
		return pv_ssa(expr->result, buf, true);
	}
	case STORAGE_NULL:
		return pv_ssa(expr->result, "null", true);
	case STORAGE_POINTER:
		if (lit->uval == 0) {
			return pv_ssa(expr->result, "null", true);
		}
		new_tmp(fc, buf);
		pir_buf_printf(&fc->body, "    %s = inttoptr.ptr %" PRIu64 ": i64\n",
			buf, (uint64_t)lit->uval);
		return pv_ssa(expr->result, buf, false);
	default:
		abort();
	}
}

/* ---- EXPR_CAST ---- */

static bool
cast_prefers_into(const struct expression *expr)
{
	if (expr->cast.kind != C_CAST) {
		return false;
	}
	const struct type *to = hare_canon_type(expr->result);
	const struct type *from = hare_canon_type(expr->cast.value->result);

	if (from->storage == STORAGE_TAGGED && tagged_select_subtype(NULL, from, to, true)) {
		return false;
	}
	if (to->storage == STORAGE_TAGGED) {
		return true;
	}
	if (to->storage == STORAGE_ARRAY && from->storage == STORAGE_ARRAY) {
		return true;
	}
	if (to->storage == STORAGE_SLICE) {
		if (from->storage == STORAGE_ARRAY) return true;
		if (from->storage == STORAGE_POINTER &&
		    hare_canon_type(from->pointer.referent)->storage == STORAGE_ARRAY) {
			return true;
		}
	}
	return false;
}

static void
gen_expr_cast_into(struct fn_ctx *fc, const struct expression *expr, const char *dst_ptr)
{
	if (!cast_prefers_into(expr)) {
		struct pir_val v = gen_expr(fc, expr);
		emit_store(fc, expr->result, dst_ptr, v);
		return;
	}

	const struct type *to = hare_canon_type(expr->result);
	const struct type *from = hare_canon_type(expr->cast.value->result);

	if (to->storage == STORAGE_SLICE) {
		const struct type *arr_ty = from;
		if (arr_ty->storage == STORAGE_POINTER) {
			arr_ty = hare_canon_type(arr_ty->pointer.referent);
		}
		assert(arr_ty->storage == STORAGE_ARRAY && arr_ty->array.kind != ARR_UNBOUNDED);
		struct pir_val v = gen_expr(fc, expr->cast.value);
		if (fc->terminated) return;
		const char *dp = (arr_ty->array.length == 0) ? "null" : v.text;
		char lbuf[32];
		snprintf(lbuf, sizeof(lbuf), "%" PRIu64, arr_ty->array.length);
		emit_store_slice(fc, dst_ptr, dp, lbuf, lbuf);
		return;
	}

	if (to->storage == STORAGE_TAGGED) {
		const struct type *sub = tagged_select_subtype(NULL, expr->result,
			expr->cast.value->result, true);
		if (!sub) {
			/* Compatible tagged union: generate directly into dst_ptr */
			gen_expr_into(fc, expr->cast.value, dst_ptr);
		} else {
			pir_buf_printf(&fc->body, "    store.i32 %" PRIu32 ", %s, align 1\n",
				sub->id, dst_ptr);
			if (hare_type_is_zst(sub)) {
				gen_expr(fc, expr->cast.value); /* side effects */
				return;
			}
			uint64_t off = hare_tagged_memb_offset(sub);
			char vp[96];
			emit_ptr_add_const(fc, dst_ptr, off, vp);
			gen_expr_into(fc, expr->cast.value, vp);
		}
		return;
	}

	if (to->storage == STORAGE_ARRAY && from->storage == STORAGE_ARRAY) {
		gen_expr_into(fc, expr->cast.value, dst_ptr);
		if (fc->terminated) return;
		if (from->array.kind == ARR_EXPANDABLE &&
		    to->array.length > from->array.length && from->array.length > 0) {
			char fbuf[32], tbuf[32];
			snprintf(fbuf, sizeof(fbuf), "%" PRIu64, from->array.length);
			snprintf(tbuf, sizeof(tbuf), "%" PRIu64, to->array.length);
			emit_repeat_last_elem(fc, dst_ptr, fbuf, tbuf, from->array.members->size);
		}
		return;
	}
	abort();
}

static struct pir_val
gen_expr_cast(struct fn_ctx *fc, const struct expression *expr)
{
	if (cast_prefers_into(expr)) {
		char slot[96];
		alloc_slot(fc, expr->result, slot);
		gen_expr_cast_into(fc, expr, slot);
		return pv_addr(expr->result, slot);
	}

	if (expr->cast.kind == C_TEST) {
		struct pir_val obj = gen_expr(fc, expr->cast.value);
		if (fc->terminated) return PV_VOID;
		struct match_ctx mc;
		begin_match(fc, &mc, obj);
		char res_i8[96];
		emit_match_test(fc, &mc, expr->cast.secondary, res_i8, NULL);
		return pv_ssa(&builtin_type_bool, res_i8, false);
	}

	if (expr->cast.kind == C_ASSERTION) {
		struct pir_val obj = gen_expr(fc, expr->cast.value);
		if (fc->terminated) return PV_VOID;
		struct match_ctx mc;
		begin_match(fc, &mc, obj);
		char lfail[64], lpass[64];
		new_lbl(fc, "afail", lfail);
		new_lbl(fc, "apass", lpass);
		struct pir_val val = emit_match_test(fc, &mc, expr->cast.secondary, NULL, lfail);
		emit_jmp(fc, lpass);
		emit_label(fc, lfail);
		emit_fixed_abort(fc, expr->loc, ABORT_TYPE_ASSERTION);
		emit_label(fc, lpass);
		return val;
	}

	const struct type *to = hare_canon_type(expr->cast.secondary);
	const struct type *from = hare_canon_type(expr->cast.value->result);

	/* Tagged -> non-tagged direct extraction */
	if (from->storage == STORAGE_TAGGED) {
		struct pir_val tv = gen_expr(fc, expr->cast.value);
		if (fc->terminated || hare_type_is_zst(to)) {
			return PV_VOID;
		}
		uint64_t off = hare_nested_tagged_offset(expr->cast.value->result,
			expr->cast.secondary);
		char vp[96];
		emit_ptr_add_const(fc, tv.text, off, vp);
		return emit_load(fc, expr->result, vp);
	}

	if (hare_type_is_zst(to)) {
		gen_expr(fc, expr->cast.value);
		return PV_VOID;
	}

	/* Slice -> pointer (extracts data field) */
	if ((to->storage == STORAGE_POINTER || to->storage == STORAGE_NULL) &&
	    from->storage == STORAGE_SLICE) {
		struct pir_val sv = gen_expr(fc, expr->cast.value);
		if (fc->terminated) return PV_VOID;
		char dp[96];
		emit_load_slice(fc, sv.text, dp, NULL, NULL);
		return pv_ssa(expr->result, dp, false);
	}

	/* Same-representation pointer/array/slice/function casts */
	if ((to->storage == STORAGE_POINTER || to->storage == STORAGE_NULL) &&
	    (from->storage == STORAGE_POINTER || from->storage == STORAGE_NULL ||
	     from->storage == STORAGE_FUNCTION)) {
		struct pir_val v = gen_expr(fc, expr->cast.value);
		if (!fc->terminated && !v.is_imm && from != to) {
			char tmp[96];
			new_tmp(fc, tmp);
			pir_buf_printf(&fc->body, "    %s = copy.ptr %s\n", tmp, v.text);
			return pv_ssa(expr->result, tmp, false);
		}
		v.type = expr->result;
		return v;
	}
	if ((to->storage == STORAGE_ARRAY && from->storage == STORAGE_ARRAY) ||
	    (to->storage == STORAGE_SLICE && from->storage == STORAGE_SLICE) ||
	    (to->storage == STORAGE_FUNCTION && from->storage == STORAGE_POINTER)) {
		struct pir_val v = gen_expr(fc, expr->cast.value);
		v.type = expr->result;
		return v;
	}

	struct pir_val v = gen_expr(fc, expr->cast.value);
	if (fc->terminated) return PV_VOID;

	enum pir_vkind fk = hare_scalar_vkind(from);
	enum pir_vkind tk = hare_scalar_vkind(to);

	/* Pointer <-> uintptr */
	if (fk == PK_PTR && pir_vkind_is_int(tk)) {
		char tmp[96];
		new_tmp(fc, tmp);
		if (v.text[0] == '%') {
			pir_buf_printf(&fc->body, "    %s = ptrtoint.%s %s\n", tmp, pir_vkind_str(tk), v.text);
		} else {
			pir_buf_printf(&fc->body, "    %s = ptrtoint.%s %s: ptr\n", tmp, pir_vkind_str(tk), v.text);
		}
		return pv_ssa(expr->result, tmp, false);
	}
	if (pir_vkind_is_int(fk) && tk == PK_PTR) {
		char i64v[96], tmp[96];
		coerce_int(fc, v.text, fk, PK_I64, false, i64v);
		new_tmp(fc, tmp);
		if (i64v[0] == '%') {
			pir_buf_printf(&fc->body, "    %s = inttoptr.ptr %s\n", tmp, i64v);
		} else {
			pir_buf_printf(&fc->body, "    %s = inttoptr.ptr %s: i64\n", tmp, i64v);
		}
		return pv_ssa(expr->result, tmp, false);
	}

	/* Int <-> Int (incl. enum, rune) */
	if (pir_vkind_is_int(fk) && pir_vkind_is_int(tk)) {
		if (fk == tk) {
			if (!v.is_imm && from != to) {
				char tmp[96];
				new_tmp(fc, tmp);
				pir_buf_printf(&fc->body, "    %s = copy.%s %s\n",
					tmp, pir_vkind_str(tk), v.text);
				return pv_ssa(expr->result, tmp, false);
			}
			v.type = expr->result;
			return v;
		}
		char tmp[96];
		coerce_int(fc, v.text, fk, tk, type_is_signed(NULL, from), tmp);
		return pv_ssa(expr->result, tmp, false);
	}

	/* Float <-> Float */
	if (pir_vkind_is_float(fk) && pir_vkind_is_float(tk)) {
		if (fk == tk) {
			if (!v.is_imm && from != to) {
				char tmp[96];
				new_tmp(fc, tmp);
				pir_buf_printf(&fc->body, "    %s = copy.%s %s\n",
					tmp, pir_vkind_str(tk), v.text);
				return pv_ssa(expr->result, tmp, false);
			}
			v.type = expr->result;
			return v;
		}
		char tmp[96];
		new_tmp(fc, tmp);
		if (tk == PK_F64) {
			pir_buf_printf(&fc->body, "    %s = fpext.f64 %s\n", tmp, v.text);
		} else {
			pir_buf_printf(&fc->body, "    %s = fptrunc.f32 %s\n", tmp, v.text);
		}
		return pv_ssa(expr->result, tmp, false);
	}

	/* Float -> Int (saturating by default in PIR v1.0.0) */
	if (pir_vkind_is_float(fk) && pir_vkind_is_int(tk)) {
		char tmp[96];
		new_tmp(fc, tmp);
		bool sgn = type_is_signed(NULL, to);
		pir_buf_printf(&fc->body, "    %s = %s.%s %s\n",
			tmp, sgn ? "fptosi" : "fptoui", pir_vkind_str(tk), v.text);
		return pv_ssa(expr->result, tmp, false);
	}

	/* Int -> Float */
	if (pir_vkind_is_int(fk) && pir_vkind_is_float(tk)) {
		char tmp[96];
		new_tmp(fc, tmp);
		bool sgn = type_is_signed(NULL, from);
		if (v.text[0] == '%') {
			pir_buf_printf(&fc->body, "    %s = %s.%s %s\n",
				tmp, sgn ? "sitofp" : "uitofp", pir_vkind_str(tk), v.text);
		} else {
			pir_buf_printf(&fc->body, "    %s = %s.%s %s: %s\n",
				tmp, sgn ? "sitofp" : "uitofp", pir_vkind_str(tk),
				v.text, pir_vkind_str(fk));
		}
		return pv_ssa(expr->result, tmp, false);
	}

	v.type = expr->result;
	return v;
}

/* ---- EXPR_ALLOC ---- */

static void
gen_expr_alloc_into(struct fn_ctx *fc, const struct expression *expr, const char *dst_ptr)
{
	ensure_rt_extern(fc->m, "rt.malloc");

	if (expr->alloc.kind == ALLOC_OBJECT) {
		const struct type *res_ptr = expr->alloc.allocation_result;
		const struct type *obj_ty = res_ptr->pointer.referent;

		char ptr[96], isnull[96];
		new_tmp(fc, ptr);
		pir_buf_printf(&fc->body, "    %s = call @\"rt.malloc\"(%" PRIu64 ")\n",
			ptr, obj_ty->size);
		new_tmp(fc, isnull);
		pir_buf_printf(&fc->body, "    %s = cmp_eq.ptr %s, null\n", isnull, ptr);

		char loom[64], lok[64], lend[64];
		new_lbl(fc, "aoom", loom);
		new_lbl(fc, "aok", lok);
		new_lbl(fc, "aend", lend);
		emit_br(fc, isnull, loom, lok);

		emit_label(fc, lok);
		uint64_t off = hare_tagged_memb_offset(res_ptr);
		char pp[96];
		emit_ptr_add_const(fc, dst_ptr, off, pp);
		pir_buf_printf(&fc->body, "    store.ptr %s, %s, align 1\n", ptr, pp);
		pir_buf_printf(&fc->body, "    store.i32 %" PRIu32 ", %s, align 1\n",
			res_ptr->id, dst_ptr);
		gen_expr_into(fc, expr->alloc.init, ptr);
		emit_jmp(fc, lend);

		emit_label(fc, loom);
		pir_buf_printf(&fc->body, "    store.i32 %" PRIu32 ", %s, align 1\n",
			builtin_type_nomem.id, dst_ptr);
		emit_jmp(fc, lend);

		emit_label(fc, lend);
		return;
	}

	/* Slice allocation: ALLOC_CAP, ALLOC_LEN, ALLOC_COPY */
	enum alloc_kind kind = expr->alloc.kind;
	char cap_reg[96] = {0}, len_reg[96] = {0}, init_data[96] = {0};

	if (kind == ALLOC_LEN || kind == ALLOC_CAP) {
		struct pir_val cv = gen_expr(fc, expr->alloc.cap);
		if (fc->terminated) return;
		coerce_int(fc, cv.text, hare_scalar_vkind(cv.type), PK_I64, false, cap_reg);
	}

	const struct type *inittype = hare_canon_type(expr->alloc.init->result);
	if (inittype->storage == STORAGE_SLICE) {
		struct pir_val iv = gen_expr(fc, expr->alloc.init);
		if (fc->terminated) return;
		emit_load_slice(fc, iv.text, init_data, len_reg, NULL);
	} else {
		assert(inittype->storage == STORAGE_ARRAY && inittype->array.kind != ARR_UNBOUNDED);
		snprintf(len_reg, sizeof(len_reg), "%" PRIu64, inittype->array.length);
	}

	if (kind == ALLOC_LEN || kind == ALLOC_CAP) {
		char ok[96];
		new_tmp(fc, ok);
		pir_buf_printf(&fc->body, "    %s = cmp_le_u.i64 %s, %s\n", ok, len_reg, cap_reg);
		emit_fixed_check(fc, expr->loc, ABORT_CAP_TOO_SMALL, ok);
	} else {
		snprintf(cap_reg, sizeof(cap_reg), "%s", len_reg);
	}

	const struct type *sltype = hare_canon_type(expr->alloc.allocation_result);
	assert(sltype->storage == STORAGE_SLICE);
	uint64_t esz = sltype->slice.members->size;

	char data_slot[96], flen_slot[96];
	alloc_slot(fc, &builtin_type_uintptr, data_slot);
	alloc_slot(fc, &builtin_type_size, flen_slot);
	pir_buf_printf(&fc->body, "    store.ptr null, %s, align 8\n", data_slot);
	pir_buf_printf(&fc->body, "    store.i64 %s, %s, align 8\n", len_reg, flen_slot);

	char iszero[96];
	new_tmp(fc, iszero);
	pir_buf_printf(&fc->body, "    %s = cmp_eq.i64 %s, 0\n", iszero, cap_reg);

	char lzero[64], lnz[64], loom[64], lok[64], lend[64];
	new_lbl(fc, "sazero", lzero);
	new_lbl(fc, "sanz", lnz);
	new_lbl(fc, "saoom", loom);
	new_lbl(fc, "saok", lok);
	new_lbl(fc, "saend", lend);
	emit_br(fc, iszero, lzero, lnz);

	emit_label(fc, lnz);
	char bytes[96], ovf[96], ldoalloc[64], newptr[96], isnull[96];
	new_tmp(fc, bytes);
	new_tmp(fc, ovf);
	new_lbl(fc, "saalloc", ldoalloc);
	pir_buf_printf(&fc->body, "    %s, %s = mul_ovf_u.i64 %s, %" PRIu64 "\n",
		bytes, ovf, cap_reg, esz);
	emit_br(fc, ovf, loom, ldoalloc);

	emit_label(fc, ldoalloc);
	new_tmp(fc, newptr);
	pir_buf_printf(&fc->body, "    %s = call @\"rt.malloc\"(%s)\n", newptr, bytes);
	new_tmp(fc, isnull);
	pir_buf_printf(&fc->body, "    %s = cmp_eq.ptr %s, null\n", isnull, newptr);
	emit_br(fc, isnull, loom, lok);

	emit_label(fc, lok);
	pir_buf_printf(&fc->body, "    store.ptr %s, %s, align 8\n", newptr, data_slot);
	if (inittype->storage == STORAGE_ARRAY) {
		gen_expr_into(fc, expr->alloc.init, newptr);
		if (!fc->terminated && kind == ALLOC_LEN) {
			if (inittype->array.length > 0) {
				emit_repeat_last_elem(fc, newptr, len_reg, cap_reg, esz);
			}
			pir_buf_printf(&fc->body, "    store.i64 %s, %s, align 8\n", cap_reg, flen_slot);
		}
	} else {
		char blen[96];
		new_tmp(fc, blen);
		pir_buf_printf(&fc->body, "    %s = mul.i64 %s, %" PRIu64 "\n", blen, len_reg, esz);
		pir_buf_printf(&fc->body, "    memcpy %s, %s, %s, align 1\n", newptr, init_data, blen);
	}
	emit_jmp(fc, lzero);

	emit_label(fc, lzero);
	char fdata[96], flen[96], sl_out[96];
	new_tmp(fc, fdata);
	pir_buf_printf(&fc->body, "    %s = load.ptr %s, align 8\n", fdata, data_slot);
	new_tmp(fc, flen);
	pir_buf_printf(&fc->body, "    %s = load.i64 %s, align 8\n", flen, flen_slot);
	uint64_t off = hare_tagged_memb_offset(sltype);
	emit_ptr_add_const(fc, dst_ptr, off, sl_out);
	emit_store_slice(fc, sl_out, fdata, flen, cap_reg);
	pir_buf_printf(&fc->body, "    store.i32 %" PRIu32 ", %s, align 1\n", sltype->id, dst_ptr);
	emit_jmp(fc, lend);

	emit_label(fc, loom);
	pir_buf_printf(&fc->body, "    store.i32 %" PRIu32 ", %s, align 1\n",
		builtin_type_nomem.id, dst_ptr);
	emit_jmp(fc, lend);

	emit_label(fc, lend);
}

/* ---- EXPR_APPEND / EXPR_INSERT ---- */

static void
gen_expr_append_insert_into(struct fn_ctx *fc, const struct expression *expr, const char *dst_ptr)
{
	struct pir_val slice;
	if (expr->type == EXPR_APPEND) {
		slice = gen_autoderef(fc, expr->append.object);
	} else {
		const struct expression *obj = expr->append.object;
		assert(obj->type == EXPR_ACCESS && obj->access.type == ACCESS_INDEX);
		slice = gen_autoderef(fc, obj->access.array);
	}
	if (fc->terminated) return;

	char prevlen[96], cap[96];
	emit_load_slice(fc, slice.text, NULL, prevlen, expr->append.is_static ? cap : NULL);

	char idx[96];
	if (expr->type == EXPR_APPEND) {
		snprintf(idx, sizeof(idx), "%s", prevlen);
	} else {
		struct pir_val iv = gen_expr(fc, expr->append.object->access.index);
		if (fc->terminated) return;
		coerce_int(fc, iv.text, hare_scalar_vkind(iv.type), PK_I64, false, idx);
		char ok[96];
		new_tmp(fc, ok);
		pir_buf_printf(&fc->body, "    %s = cmp_le_u.i64 %s, %s\n", ok, idx, prevlen);
		emit_fixed_check(fc, expr->loc, ABORT_OOB, ok);
	}

	const struct type *valtype = hare_canon_type(expr->append.value->result);
	char applen[96] = {0};
	if (expr->append.length != NULL) {
		struct pir_val lv = gen_expr(fc, expr->append.length);
		if (fc->terminated) return;
		coerce_int(fc, lv.text, hare_scalar_vkind(lv.type), PK_I64, false, applen);
		if (valtype->storage == STORAGE_ARRAY && valtype->array.length > 0) {
			char ok_len[96];
			new_tmp(fc, ok_len);
			pir_buf_printf(&fc->body, "    %s = cmp_ge_u.i64 %s, %" PRIu64 "\n",
				ok_len, applen, valtype->array.length);
			emit_fixed_check(fc, expr->loc, ABORT_CAP_TOO_SMALL, ok_len);
		}
	} else if (!expr->append.is_multi) {
		snprintf(applen, sizeof(applen), "1");
	}

	struct pir_val val = PV_VOID;
	if (expr->append.length == NULL &&
	    (!expr->append.is_multi || valtype->storage != STORAGE_ARRAY)) {
		val = gen_expr(fc, expr->append.value);
		if (fc->terminated) return;
	}

	if (expr->append.is_multi) {
		if (valtype->storage == STORAGE_ARRAY) {
			snprintf(applen, sizeof(applen), "%" PRIu64, valtype->array.length);
		} else {
			emit_load_slice(fc, val.text, NULL, applen, NULL);
		}
	}

	char newlen[96], no_ovf[96];
	new_tmp(fc, newlen);
	pir_buf_printf(&fc->body, "    %s = add.i64 %s, %s\n", newlen, prevlen, applen);
	new_tmp(fc, no_ovf);
	pir_buf_printf(&fc->body, "    %s = cmp_ge_u.i64 %s, %s\n", no_ovf, newlen, prevlen);

	const struct type *mtype = hare_canon_type(slice.type)->slice.members;
	uint64_t esz = mtype->size;

	char lok[64], loom[64], lend[64];
	new_lbl(fc, "appok", lok);
	new_lbl(fc, "appoom", loom);
	new_lbl(fc, "append", lend);

	char tmp_sl[96] = {0};
	if (expr->append.is_static) {
		char le_cap[96], ok_i8[96];
		new_tmp(fc, le_cap);
		pir_buf_printf(&fc->body, "    %s = cmp_le_u.i64 %s, %s\n", le_cap, newlen, cap);
		new_tmp(fc, ok_i8);
		pir_buf_printf(&fc->body, "    %s = and.i8 %s, %s\n", ok_i8, no_ovf, le_cap);
		emit_br(fc, ok_i8, lok, loom);
	} else {
		/* Run rt.ensure on a temporary slice header so slice.length/data/cap remain
		 * unmodified if newlen overflows or allocation fails (loom:). */
		char ltry[64];
		new_lbl(fc, "apptry", ltry);
		emit_br(fc, no_ovf, ltry, loom);

		emit_label(fc, ltry);
		char orig_data[96], orig_cap[96], ok_i8[96];
		emit_load_slice(fc, slice.text, orig_data, NULL, orig_cap);
		alloc_slot(fc, slice.type, tmp_sl);
		emit_store_slice(fc, tmp_sl, orig_data, newlen, orig_cap);
		ensure_rt_extern(fc->m, "rt.ensure");
		new_tmp(fc, ok_i8);
		pir_buf_printf(&fc->body, "    %s = call @\"rt.ensure\"(%s, %" PRIu64 ")\n",
			ok_i8, tmp_sl, esz);
		emit_br(fc, ok_i8, lok, loom);
	}

	emit_label(fc, lok);
	if (expr->append.is_static) {
		emit_store_slice(fc, slice.text, NULL, newlen, NULL);
	} else {
		char new_data[96], new_cap[96];
		emit_load_slice(fc, tmp_sl, new_data, NULL, new_cap);
		emit_store_slice(fc, slice.text, new_data, newlen, new_cap);
	}
	char base[96], off[96], dst[96], nbyte[96];
	emit_load_slice(fc, slice.text, base, NULL, NULL);
	new_tmp(fc, off);
	pir_buf_printf(&fc->body, "    %s = mul.i64 %s, %" PRIu64 "\n", off, idx, esz);
	emit_ptr_add_reg(fc, base, off, dst);
	new_tmp(fc, nbyte);
	pir_buf_printf(&fc->body, "    %s = mul.i64 %s, %" PRIu64 "\n", nbyte, applen, esz);

	if (expr->type == EXPR_INSERT) {
		char tail_n[96], tail_b[96], move_dst[96];
		new_tmp(fc, tail_n);
		pir_buf_printf(&fc->body, "    %s = sub.i64 %s, %s\n", tail_n, prevlen, idx);
		new_tmp(fc, tail_b);
		pir_buf_printf(&fc->body, "    %s = mul.i64 %s, %" PRIu64 "\n", tail_b, tail_n, esz);
		emit_ptr_add_reg(fc, dst, nbyte, move_dst);
		pir_buf_printf(&fc->body, "    memmove %s, %s, %s, align 1\n", move_dst, dst, tail_b);
	}

	if (expr->append.is_multi && valtype->storage == STORAGE_ARRAY) {
		gen_expr_into(fc, expr->append.value, dst);
	} else if (expr->append.is_multi && valtype->storage == STORAGE_SLICE) {
		char sbase[96];
		emit_load_slice(fc, val.text, sbase, NULL, NULL);
		pir_buf_printf(&fc->body, "    memmove %s, %s, %s, align 1\n", dst, sbase, nbyte);
	} else if (expr->append.length != NULL) {
		gen_expr_into(fc, expr->append.value, dst);
		if (!fc->terminated && valtype->array.length > 0) {
			char fbuf[32];
			snprintf(fbuf, sizeof(fbuf), "%" PRIu64, valtype->array.length);
			emit_repeat_last_elem(fc, dst, fbuf, applen, esz);
		}
	} else {
		emit_store(fc, mtype, dst, val);
	}

	if (!fc->terminated) {
		pir_buf_printf(&fc->body, "    store.i32 %" PRIu32 ", %s, align 1\n",
			builtin_type_void.id, dst_ptr);
		emit_jmp(fc, lend);
	}

	emit_label(fc, loom);
	/* Restore prevlen on OOM in static/ensure failure? Upstream leaves length as-is
	 * or sets nomem tag matching upstream gen.c:2945 */
	pir_buf_printf(&fc->body, "    store.i32 %" PRIu32 ", %s, align 1\n",
		builtin_type_nomem.id, dst_ptr);
	emit_jmp(fc, lend);

	emit_label(fc, lend);
}

/* ---- EXPR_DELETE ---- */

static void
gen_expr_delete(struct fn_ctx *fc, const struct expression *expr)
{
	const struct expression *dexpr = expr->delete.expr;
	struct pir_val obj;
	char s_reg[96], e_reg[96];

	if (dexpr->type == EXPR_SLICE) {
		obj = gen_autoderef(fc, dexpr->slice.object);
	} else {
		assert(dexpr->type == EXPR_ACCESS && dexpr->access.type == ACCESS_INDEX);
		obj = gen_autoderef(fc, dexpr->access.array);
		if (fc->terminated) return;
		struct pir_val sv = gen_expr(fc, dexpr->access.index);
		if (fc->terminated) return;
		coerce_int(fc, sv.text, hare_scalar_vkind(sv.type), PK_I64, false, s_reg);
	}
	if (fc->terminated) return;

	char data[96], len[96], cap[96];
	emit_load_slice(fc, obj.text, data, len, cap);

	if (dexpr->type == EXPR_SLICE) {
		emit_subslice_info(fc, dexpr, len, cap, s_reg, e_reg, NULL, NULL);
		if (fc->terminated) return;
	} else {
		char ok[96];
		new_tmp(fc, ok);
		pir_buf_printf(&fc->body, "    %s = cmp_lt_u.i64 %s, %s\n", ok, s_reg, len);
		emit_fixed_check(fc, expr->loc, ABORT_OOB, ok);
		new_tmp(fc, e_reg);
		pir_buf_printf(&fc->body, "    %s = add.i64 %s, 1\n", e_reg, s_reg);
	}

	uint64_t esz = hare_canon_type(obj.type)->slice.members->size;
	char soff[96], eoff[96], sptr[96], eptr[96], rem[96], mlen[96], nlen[96];
	new_tmp(fc, soff);
	pir_buf_printf(&fc->body, "    %s = mul.i64 %s, %" PRIu64 "\n", soff, s_reg, esz);
	emit_ptr_add_reg(fc, data, soff, sptr);
	new_tmp(fc, eoff);
	pir_buf_printf(&fc->body, "    %s = mul.i64 %s, %" PRIu64 "\n", eoff, e_reg, esz);
	emit_ptr_add_reg(fc, data, eoff, eptr);
	new_tmp(fc, rem);
	pir_buf_printf(&fc->body, "    %s = sub.i64 %s, %s\n", rem, len, e_reg);
	new_tmp(fc, mlen);
	pir_buf_printf(&fc->body, "    %s = mul.i64 %s, %" PRIu64 "\n", mlen, rem, esz);
	pir_buf_printf(&fc->body, "    memmove %s, %s, %s, align 1\n", sptr, eptr, mlen);
	new_tmp(fc, nlen);
	pir_buf_printf(&fc->body, "    %s = add.i64 %s, %s\n", nlen, rem, s_reg);

	if (expr->delete.is_static) {
		emit_store_slice(fc, obj.text, NULL, nlen, NULL);
	} else {
		/* Stage rt.unensure through a stack-aligned slice header so deleting from
		 * a slice inside a @packed struct never passes an unaligned pointer to C. */
		char tmp_sl[96], new_data[96], new_cap[96];
		alloc_slot(fc, obj.type, tmp_sl);
		emit_store_slice(fc, tmp_sl, data, nlen, cap);
		ensure_rt_extern(fc->m, "rt.unensure");
		pir_buf_printf(&fc->body, "    call @\"rt.unensure\"(%s, %" PRIu64 ")\n",
			tmp_sl, esz);
		emit_load_slice(fc, tmp_sl, new_data, NULL, new_cap);
		emit_store_slice(fc, obj.text, new_data, nlen, new_cap);
	}
}

/* ---- EXPR_ASSIGN ---- */

static void
gen_expr_assign_slice(struct fn_ctx *fc, const struct expression *expr)
{
	const struct expression *slex = expr->assign.object;
	struct pir_val obj = gen_autoderef(fc, slex->slice.object);
	if (fc->terminated) return;

	const struct type *st = hare_canon_type(obj.type);
	char base[96], olen_buf[96], ocap_buf[96];
	const char *oldlen = olen_buf, *oldcap = ocap_buf;

	if (st->storage == STORAGE_ARRAY) {
		snprintf(base, sizeof(base), "%s", obj.text);
		if (st->array.kind == ARR_UNBOUNDED) {
			oldlen = oldcap = NULL;
		} else {
			snprintf(olen_buf, sizeof(olen_buf), "%" PRIu64, st->array.length);
			snprintf(ocap_buf, sizeof(ocap_buf), "%" PRIu64, st->array.length);
		}
	} else {
		emit_load_slice(fc, obj.text, base, olen_buf, ocap_buf);
	}

	char ostart[96], olen[96];
	emit_subslice_info(fc, slex, oldlen, oldcap, ostart, NULL, olen, NULL);
	if (fc->terminated) return;

	const struct type *vt = hare_canon_type(expr->assign.value->result);
	if (vt->storage == STORAGE_ARRAY && vt->array.kind == ARR_EXPANDABLE) {
		uint64_t arrlen = vt->array.length;
		uint64_t esz = vt->array.members->size;
		char ok[96];
		new_tmp(fc, ok);
		pir_buf_printf(&fc->body, "    %s = cmp_le_u.i64 %" PRIu64 ", %s\n", ok, arrlen, olen);
		emit_fixed_check(fc, expr->assign.value->loc, ABORT_OOB, ok);
		char off[96], dst[96];
		new_tmp(fc, off);
		pir_buf_printf(&fc->body, "    %s = mul.i64 %s, %" PRIu64 "\n", off, ostart, esz);
		emit_ptr_add_reg(fc, base, off, dst);
		gen_expr_into(fc, expr->assign.value, dst);
		if (fc->terminated) return;
		if (arrlen > 0) {
			char fbuf[32];
			snprintf(fbuf, sizeof(fbuf), "%" PRIu64, arrlen);
			emit_repeat_last_elem(fc, dst, fbuf, olen, esz);
		}
		return;
	}

	struct pir_val rv = gen_expr(fc, expr->assign.value);
	if (fc->terminated) return;
	char vbase[96], vlen[96];
	emit_load_slice(fc, rv.text, vbase, vlen, NULL);
	char ok[96];
	new_tmp(fc, ok);
	pir_buf_printf(&fc->body, "    %s = cmp_eq.i64 %s, %s\n", ok, olen, vlen);
	emit_fixed_check(fc, expr->loc, ABORT_OOB, ok);

	uint64_t esz = list_get_members(vt)->size;
	char off[96], dst[96], nbytes[96];
	new_tmp(fc, off);
	pir_buf_printf(&fc->body, "    %s = mul.i64 %s, %" PRIu64 "\n", off, ostart, esz);
	emit_ptr_add_reg(fc, base, off, dst);
	new_tmp(fc, nbytes);
	pir_buf_printf(&fc->body, "    %s = mul.i64 %s, %" PRIu64 "\n", nbytes, olen, esz);
	pir_buf_printf(&fc->body, "    memmove %s, %s, %s, align 1\n", dst, vbase, nbytes);
}

static void
gen_expr_assign(struct fn_ctx *fc, const struct expression *expr)
{
	const struct expression *object = expr->assign.object;
	const struct expression *value = expr->assign.value;

	if (object == NULL) {
		gen_expr(fc, value);
		return;
	}
	if (object->type == EXPR_SLICE) {
		gen_expr_assign_slice(fc, expr);
		return;
	}

	char dst[96];
	const struct type *obj_type = NULL;
	gen_lvalue_addr(fc, object, dst, &obj_type);
	if (fc->terminated) return;

	if (hare_type_is_zst(value->result) || value->result->storage == STORAGE_NEVER) {
		gen_expr(fc, value);
		return;
	}

	if (expr->assign.op == BIN_LEQUAL) {
		struct pir_val rv = gen_expr(fc, value);
		emit_store(fc, obj_type, dst, rv);
		return;
	}

	if (expr->assign.op == BIN_LAND || expr->assign.op == BIN_LOR) {
		struct pir_val cur = emit_load(fc, obj_type, dst);
		char lrhs[64], ldone[64];
		new_lbl(fc, "arhs", lrhs);
		new_lbl(fc, "adone", ldone);
		if (expr->assign.op == BIN_LAND) {
			emit_br(fc, cur.text, lrhs, ldone);
		} else {
			emit_br(fc, cur.text, ldone, lrhs);
		}
		emit_label(fc, lrhs);
		gen_expr_into(fc, value, dst);
		emit_label(fc, ldone);
		return;
	}

	struct pir_val lv = emit_load(fc, obj_type, dst);
	struct pir_val rv = gen_expr(fc, value);
	if (fc->terminated) return;
	struct pir_val res = emit_binarithm_vals(fc, obj_type, obj_type, value->result,
		expr->assign.op, lv, rv);
	emit_store(fc, obj_type, dst, res);
}

/* ---- EXPR_BINDING ---- */

static void
gen_expr_binding(struct fn_ctx *fc, const struct expression *expr)
{
	for (const struct expression_binding *b = &expr->binding; b; b = b->next) {
		if (b->unpack) {
			if (b->unpack->object->otype == O_DECL) {
				/* Static tuple unpack: emit one global per unpacked object */
				const struct expression *init = b->initializer;
				assert(init->type == EXPR_LITERAL);
				const struct tuple_literal *tl = init->literal.tuple;
				for (const struct binding_unpack *u = b->unpack; u; u = u->next) {
					while (tl && tl->field->offset != u->offset) {
						tl = tl->next;
					}
					if (u->object && !hare_type_is_zst(u->object->type) && tl) {
						const char *sym = ident_to_sym(fc->m->itbl, u->object->ident);
						emit_global_data_def(fc->m, sym, false,
							(u->object->flags & SO_THREADLOCAL) != 0, tl->value);
					}
				}
				continue;
			}
			/* Dynamic tuple unpack */
			char tup_slot[96];
			alloc_slot(fc, b->initializer->result, tup_slot);
			gen_expr_into(fc, b->initializer, tup_slot);
			if (fc->terminated) return;
			for (const struct binding_unpack *u = b->unpack; u; u = u->next) {
				if (!u->object || hare_type_is_zst(u->object->type)) {
					continue;
				}
				char fp[96];
				emit_ptr_add_const(fc, tup_slot, u->offset, fp);
				bind_local(fc, u->object, u->object->type, fp);
				emit_dbg_local(fc, u->object, u->object->type, fp, expr->loc, 0u, &fc->body);
			}
			continue;
		}
		if (b->object == NULL) {
			gen_expr(fc, b->initializer);
			if (fc->terminated) return;
			continue;
		}
		if (b->object->otype == O_DECL) {
			/* Static local variable -> module-private global */
			const char *sym = ident_to_sym(fc->m->itbl, b->object->ident);
			emit_global_data_def(fc->m, sym, false,
				(b->object->flags & SO_THREADLOCAL) != 0, b->initializer);
			continue;
		}
		const struct type *bt = b->object->type;
		if (hare_type_is_zst(bt)) {
			gen_expr(fc, b->initializer);
			if (fc->terminated) return;
			continue;
		}
		char slot[96];
		alloc_slot(fc, bt, slot);
		bind_local(fc, b->object, bt, slot);
		if (!fc->terminated) {
			emit_dbg_local(fc, b->object, bt, slot, expr->loc, 0u, &fc->body);
		}
		gen_expr_into(fc, b->initializer, slot);
		if (fc->terminated) return;
	}
}

/* ---- EXPR_CALL ---- */

static struct pir_val
gen_expr_call(struct fn_ctx *fc, const struct expression *expr)
{
	/* Check if this is a direct call to a known top-level function declaration */
	const char *direct_sym = NULL;
	const struct type *fntype = NULL;
	struct pir_val fn_ptr = PV_VOID;

	const struct expression *lv = expr->call.lvalue;
	if (lv->type == EXPR_ACCESS && lv->access.type == ACCESS_IDENTIFIER &&
	    lv->access.object->otype == O_DECL &&
	    hare_canon_type(lv->access.object->type)->storage == STORAGE_FUNCTION) {
		fntype = hare_canon_type(lv->access.object->type);
		direct_sym = ident_to_sym(fc->m->itbl, lv->access.object->ident);
		ensure_extern_func_sym(fc->m, direct_sym, fntype);
	} else {
		fn_ptr = gen_autoderef(fc, lv);
		if (fc->terminated) return PV_VOID;
		fntype = hare_canon_type(fn_ptr.type);
	}
	assert(fntype && fntype->storage == STORAGE_FUNCTION);

	const struct type *res_ty = hare_canon_type(fntype->func.result);
	bool has_retbuf = (!hare_type_is_zst(res_ty) && hare_type_is_agg(res_ty));

	char retbuf_slot[96] = {0};
	if (has_retbuf) {
		alloc_slot(fc, res_ty, retbuf_slot);
	}

	/* Evaluate all call arguments */
	struct pir_buf args_buf;
	pir_buf_init(&args_buf);
	bool first = true;
	if (has_retbuf) {
		pir_buf_puts(&args_buf, retbuf_slot);
		first = false;
	}

	const struct type_func_param *fp = fntype->func.params;
	bool in_cvar = false;
	for (const struct call_argument *ca = expr->call.args; ca; ca = ca->next) {
		if (!fp && fntype->func.variadism == VARIADISM_C) {
			in_cvar = true;
		}
		const struct type *at = hare_canon_type(ca->value->result);
		struct pir_val av = gen_expr(fc, ca->value);
		if (fp) fp = fp->next;
		if (fc->terminated || at->storage == STORAGE_NEVER) {
			pir_buf_free(&args_buf);
			return PV_VOID;
		}
		if (hare_type_is_zst(at)) {
			continue;
		}
		if (!first) pir_buf_puts(&args_buf, ", ");
		first = false;

		if (!in_cvar) {
			pir_buf_puts(&args_buf, av.text);
		} else {
			/* Variadic C argument: apply default promotions & PIR type annotation */
			if (hare_type_is_valist(at)) {
				pir_buf_printf(&args_buf, "%s: byval(va_list)", av.text);
			} else if (hare_type_is_agg(at)) {
				const char *an = pir_type_intern_agg(&fc->m->treg, at);
				pir_buf_printf(&args_buf, "%s: byval(@%s)", av.text, an);
			} else {
				enum pir_vkind ak = hare_scalar_vkind(at);
				if (ak == PK_I8 || ak == PK_I16) {
					char promoted[96];
					coerce_int(fc, av.text, ak, PK_I32,
						type_is_signed(NULL, at), promoted);
					pir_buf_puts(&args_buf, promoted);
					if (promoted[0] != '%') {
						pir_buf_puts(&args_buf, ": i32");
					}
				} else if (ak == PK_F32) {
					char promoted[96];
					new_tmp(fc, promoted);
					pir_buf_printf(&fc->body, "    %s = fpext.f64 %s\n",
						promoted, av.text);
					pir_buf_puts(&args_buf, promoted);
				} else {
					pir_buf_puts(&args_buf, av.text);
					if (av.is_imm && pir_vkind_is_int(ak)) {
						pir_buf_printf(&args_buf, ": %s", pir_vkind_str(ak));
					}
				}
			}
		}
	}

	/* Run defers before calling a `never`-returning function */
	if (res_ty->storage == STORAGE_NEVER) {
		for (struct scope_frame *sf = fc->scopes; sf; sf = sf->parent) {
			run_defers(fc, sf);
			if (sf->scope && sf->scope->class == SCOPE_DEFER) {
				break;
			}
		}
	}

	char ret_reg[96] = {0};
	bool has_scalar_ret = (!has_retbuf && !hare_type_is_zst(res_ty));
	if (has_scalar_ret) {
		new_tmp(fc, ret_reg);
		pir_buf_printf(&fc->body, "    %s = ", ret_reg);
	} else {
		pir_buf_puts(&fc->body, "    ");
	}

	if (direct_sym) {
		pir_buf_puts(&fc->body, "call ");
		pir_buf_sym(&fc->body, map_pir_sym(fc->m, direct_sym));
		pir_buf_putc(&fc->body, '(');
		pir_buf_puts(&fc->body, args_buf.data ? args_buf.data : "");
		pir_buf_puts(&fc->body, ")\n");
	} else {
		const char *sig_name = pir_type_intern_sig(&fc->m->treg, fntype);
		pir_buf_printf(&fc->body, "call_indirect @%s, %s(%s)\n",
			sig_name, fn_ptr.text, args_buf.data ? args_buf.data : "");
	}
	pir_buf_free(&args_buf);

	if (res_ty->storage == STORAGE_NEVER) {
		emit_trap(fc);
		return PV_VOID;
	}
	if (has_retbuf) {
		return pv_addr(fntype->func.result, retbuf_slot);
	}
	if (has_scalar_ret) {
		return pv_ssa(fntype->func.result, ret_reg, false);
	}
	return PV_VOID;
}

/* ---- Control-flow expressions: COMPOUND, IF, IF_LET, FOR, MATCH, SWITCH, BREAK/CONTINUE/YIELD/RETURN ---- */

static void
gen_branch_into(struct fn_ctx *fc, const struct expression *expr, const char *dst_ptr)
{
	if (fc->terminated) return;
	if (!dst_ptr || !dst_ptr[0] || hare_type_is_zst(expr->result)) {
		gen_expr(fc, expr);
		return;
	}
	gen_expr_into(fc, expr, dst_ptr);
}

static void
gen_expr_compound_into(struct fn_ctx *fc, const struct expression *expr, const char *dst_ptr)
{
	struct scope_frame *sf = push_scope(fc, expr->compound.scope);
	sf->result_type = expr->result;
	if (dst_ptr && dst_ptr[0]) {
		snprintf(sf->out_ptr, sizeof(sf->out_ptr), "%s", dst_ptr);
	}
	new_lbl(fc, "cend", sf->end_lbl);

	for (const struct expressions *e = &expr->compound.exprs; e; e = e->next) {
		if (!e->expr || fc->terminated) {
			break;
		}
		gen_expr(fc, e->expr);
	}

	if (!fc->terminated) {
		run_defers(fc, sf);
	}
	char end_lbl[64];
	snprintf(end_lbl, sizeof(end_lbl), "%s", sf->end_lbl);
	pop_scope(fc);

	if (expr->result->storage != STORAGE_NEVER) {
		emit_label(fc, end_lbl);
	}
}

static void
gen_expr_if_into(struct fn_ctx *fc, const struct expression *expr, const char *dst_ptr)
{
	struct pir_val cond = gen_expr(fc, expr->_if.cond);
	if (fc->terminated) return;

	char ltrue[64], lfalse[64], lend[64];
	new_lbl(fc, "ift", ltrue);
	new_lbl(fc, "iff", lfalse);
	new_lbl(fc, "ife", lend);
	emit_br(fc, cond.text, ltrue, expr->_if.false_branch ? lfalse : lend);

	emit_label(fc, ltrue);
	gen_branch_into(fc, expr->_if.true_branch, dst_ptr);
	emit_jmp(fc, lend);

	if (expr->_if.false_branch) {
		emit_label(fc, lfalse);
		gen_branch_into(fc, expr->_if.false_branch, dst_ptr);
		emit_jmp(fc, lend);
	}

	if (expr->result->storage != STORAGE_NEVER) {
		emit_label(fc, lend);
	}
}

static void
gen_expr_if_let_into(struct fn_ctx *fc, const struct expression *expr, const char *dst_ptr)
{
	struct pir_val obj = gen_expr(fc, expr->_if.initializer);
	if (fc->terminated) return;

	struct match_ctx mc;
	begin_match(fc, &mc, obj);

	char lfalse[64], lend[64];
	new_lbl(fc, "ilf", lfalse);
	new_lbl(fc, "ile", lend);

	if (expr->_if.object != NULL) {
		const struct scope_object *so = expr->_if.object;
		struct pir_val val = emit_match_test(fc, &mc, so->type, NULL, lfalse);
		if (!hare_type_is_zst(so->type)) {
			char slot[96];
			alloc_slot(fc, so->type, slot);
			bind_local(fc, so, so->type, slot);
			if (!fc->terminated) {
				emit_dbg_local(fc, so, so->type, slot, expr->loc, 0u, &fc->body);
			}
			emit_store(fc, so->type, slot, val);
		}
	}

	gen_branch_into(fc, expr->_if.true_branch, dst_ptr);
	emit_jmp(fc, lend);

	emit_label(fc, lfalse);
	if (expr->_if.false_branch) {
		gen_branch_into(fc, expr->_if.false_branch, dst_ptr);
	}
	emit_jmp(fc, lend);

	if (expr->result->storage != STORAGE_NEVER) {
		emit_label(fc, lend);
	}
}

static void
gen_expr_match_into(struct fn_ctx *fc, const struct expression *expr, const char *dst_ptr)
{
	struct pir_val obj = gen_expr(fc, expr->match.value);
	if (fc->terminated) return;

	struct match_ctx mc;
	begin_match(fc, &mc, obj);

	const struct match_case *def_case = NULL;
	const struct match_case *null_case = NULL;
	for (const struct match_case *c = expr->match.cases; c; c = c->next) {
		if (!c->type) def_case = c;
		else if (hare_canon_type(c->type)->storage == STORAGE_NULL) null_case = c;
	}

	char lend[64], ldef[64];
	new_lbl(fc, "mend", lend);
	new_lbl(fc, "mdef", ldef);

	if (mc.is_nullable_ptr) {
		char lnull[64], lnext[64];
		new_lbl(fc, "mnull", lnull);
		new_lbl(fc, "mnxt", lnext);
		emit_br(fc, mc.is_null_i8, null_case ? lnull : ldef, lnext);
		if (null_case) {
			emit_label(fc, lnull);
			gen_branch_into(fc, null_case->value, dst_ptr);
			emit_jmp(fc, lend);
		}
		emit_label(fc, lnext);
	}

	for (const struct match_case *c = expr->match.cases; c; c = c->next) {
		if (c == null_case || c == def_case) {
			continue;
		}
		char lnext[64];
		new_lbl(fc, "mcase", lnext);
		struct pir_val val = emit_match_test(fc, &mc, c->type, NULL, lnext);
		if (c->object && !hare_type_is_zst(c->type)) {
			char slot[96];
			alloc_slot(fc, c->type, slot);
			bind_local(fc, c->object, c->type, slot);
			if (!fc->terminated) {
				emit_dbg_local(fc, c->object, c->type, slot, expr->loc, 0u, &fc->body);
			}
			emit_store(fc, c->type, slot, val);
		}
		gen_branch_into(fc, c->value, dst_ptr);
		emit_jmp(fc, lend);
		emit_label(fc, lnext);
	}

	if (def_case) {
		emit_label(fc, ldef);
		gen_branch_into(fc, def_case->value, dst_ptr);
		emit_jmp(fc, lend);
	} else {
		emit_fixed_abort(fc, expr->loc, ABORT_UNREACHABLE);
	}

	if (expr->result->storage != STORAGE_NEVER) {
		emit_label(fc, lend);
	}
}

struct sw_arm {
	int64_t sval;
	uint64_t uval;
	size_t target_idx;
};

static int
cmp_sw_arm_s(const void *a, const void *b)
{
	const struct sw_arm *x = a;
	const struct sw_arm *y = b;
	if (x->sval < y->sval) return -1;
	if (x->sval > y->sval) return 1;
	return 0;
}

static int
cmp_sw_arm_u(const void *a, const void *b)
{
	const struct sw_arm *x = a;
	const struct sw_arm *y = b;
	if (x->uval < y->uval) return -1;
	if (x->uval > y->uval) return 1;
	return 0;
}

static void
gen_expr_switch_into(struct fn_ctx *fc, const struct expression *expr, const char *dst_ptr)
{
	struct pir_val sval = gen_expr(fc, expr->_switch.value);
	if (fc->terminated) return;

	const struct type *sv_ty = hare_canon_type(expr->_switch.value->result);
	const struct switch_case *def_case = NULL;
	size_t ncases = 0;
	for (const struct switch_case *c = expr->_switch.cases; c; c = c->next) {
		if (!c->options) def_case = c;
		else ncases++;
	}

	char lend[64], ldef[64];
	new_lbl(fc, "swend", lend);
	new_lbl(fc, "swdef", ldef);

	/* Use native PIR `switch.<I>` with `.case`/`.range_s`/`.range_u` for integer/enum/rune/bool! */
	enum pir_vkind sk = hare_scalar_vkind(sv_ty);
	bool use_pir_switch = (sv_ty->storage != STORAGE_STRING &&
	                       sv_ty->storage != STORAGE_POINTER &&
	                       sv_ty->storage != STORAGE_NULL &&
	                       pir_vkind_is_int(sk));

	if (use_pir_switch) {
		char (*case_lbls)[64] = xcalloc(ncases + 1, sizeof(*case_lbls));
		size_t ci = 0;
		size_t narms = 0;
		for (const struct switch_case *c = expr->_switch.cases; c; c = c->next) {
			if (!c->options) continue;
			new_lbl(fc, "swc", case_lbls[ci++]);
			for (const struct case_option *o = c->options; o; o = o->next) {
				narms++;
			}
		}

		bool is_sgn = type_is_signed(NULL, sv_ty);
		uint64_t mask = (sk == PK_I8)  ? 0xFFu :
		                (sk == PK_I16) ? 0xFFFFu :
		                (sk == PK_I32) ? 0xFFFFFFFFu : UINT64_MAX;
		struct sw_arm *arms = narms ? xcalloc(narms, sizeof(*arms)) : NULL;
		size_t ai = 0;
		ci = 0;
		for (const struct switch_case *c = expr->_switch.cases; c; c = c->next) {
			if (!c->options) continue;
			for (const struct case_option *o = c->options; o; o = o->next) {
				assert(o->value->type == EXPR_LITERAL);
				uint64_t uv = (sv_ty->storage == STORAGE_BOOL)
				              ? (o->value->literal.bval ? 1u : 0u)
				              : (o->value->literal.uval & mask);
				arms[ai].uval = uv;
				if (is_sgn) {
					switch (sk) {
					case PK_I8:  arms[ai].sval = (int8_t)uv; break;
					case PK_I16: arms[ai].sval = (int16_t)uv; break;
					case PK_I32: arms[ai].sval = (int32_t)uv; break;
					default:     arms[ai].sval = (int64_t)uv; break;
					}
				}
				arms[ai].target_idx = ci;
				ai++;
			}
			ci++;
		}

		if (narms > 1) {
			qsort(arms, narms, sizeof(*arms), is_sgn ? cmp_sw_arm_s : cmp_sw_arm_u);
		}

		/* Emit PIR `switch.<I> %val, def` + `.case` / `.range_s` / `.range_u` + `.endswitch` */
		pir_buf_printf(&fc->body, "    switch.%s %s, %s\n",
			pir_vkind_str(sk), sval.text, ldef);
		for (size_t k = 0; k < narms; ++k) {
			size_t tgt = arms[k].target_idx;
			if (is_sgn) {
				int64_t lo = arms[k].sval;
				int64_t hi = lo;
				while (k + 1 < narms && arms[k + 1].target_idx == tgt &&
				       hi < INT64_MAX && arms[k + 1].sval == hi + 1) {
					hi = arms[++k].sval;
				}
				if (lo == hi) {
					pir_buf_printf(&fc->body, "        .case %" PRId64 ", %s\n",
						lo, case_lbls[tgt]);
				} else {
					pir_buf_printf(&fc->body, "        .range_s %" PRId64 ", %" PRId64 ", %s\n",
						lo, hi, case_lbls[tgt]);
				}
			} else {
				uint64_t lo = arms[k].uval;
				uint64_t hi = lo;
				while (k + 1 < narms && arms[k + 1].target_idx == tgt &&
				       hi < UINT64_MAX && arms[k + 1].uval == hi + 1) {
					hi = arms[++k].uval;
				}
				if (lo == hi) {
					pir_buf_printf(&fc->body, "        .case %" PRIu64 ", %s\n",
						lo, case_lbls[tgt]);
				} else {
					pir_buf_printf(&fc->body, "        .range_u %" PRIu64 ", %" PRIu64 ", %s\n",
						lo, hi, case_lbls[tgt]);
				}
			}
		}
		pir_buf_puts(&fc->body, "    .endswitch\n");
		fc->terminated = true;
		free(arms);

		ci = 0;
		for (const struct switch_case *c = expr->_switch.cases; c; c = c->next) {
			if (!c->options) continue;
			emit_label(fc, case_lbls[ci++]);
			gen_branch_into(fc, c->value, dst_ptr);
			emit_jmp(fc, lend);
		}
		free(case_lbls);
	} else {
		/* String or pointer switch: compare/branch chain */
		for (const struct switch_case *c = expr->_switch.cases; c; c = c->next) {
			if (!c->options) continue;
			char lbody[64], lnext[64];
			new_lbl(fc, "swb", lbody);
			new_lbl(fc, "swn", lnext);
			for (const struct case_option *o = c->options; o; o = o->next) {
				struct pir_val ov = gen_expr(fc, o->value);
				struct pir_val eq = emit_binarithm_vals(fc, &builtin_type_bool,
					expr->_switch.value->result, o->value->result,
					BIN_LEQUAL, sval, ov);
				char ltry[64];
				new_lbl(fc, "swt", ltry);
				emit_br(fc, eq.text, lbody, ltry);
				emit_label(fc, ltry);
			}
			emit_jmp(fc, lnext);
			emit_label(fc, lbody);
			gen_branch_into(fc, c->value, dst_ptr);
			emit_jmp(fc, lend);
			emit_label(fc, lnext);
		}
	}

	emit_label(fc, ldef);
	if (def_case) {
		gen_branch_into(fc, def_case->value, dst_ptr);
		emit_jmp(fc, lend);
	} else {
		emit_fixed_abort(fc, expr->loc, ABORT_UNREACHABLE);
	}

	if (expr->result->storage != STORAGE_NEVER) {
		emit_label(fc, lend);
	}
}

static void
gen_expr_for_into(struct fn_ctx *fc, const struct expression *expr, const char *dst_ptr)
{
	enum for_kind kind = expr->_for.kind;
	const struct expression_binding *binding = expr->_for.bindings
	                                           ? &expr->_for.bindings->binding : NULL;
	bool named_binding = (binding != NULL && (binding->object != NULL || binding->unpack != NULL));

	if (kind == FOR_ACCUMULATOR && expr->_for.bindings != NULL) {
		gen_expr_binding(fc, expr->_for.bindings);
		if (fc->terminated) return;
	}

	char idx_slot[96] = {0}, ptr_slot[96] = {0}, cur_obj_slot[96] = {0};
	char len_reg[96] = {0};
	uint64_t elem_sz = 0;
	const struct type *elem_mtype = NULL;

	if (kind == FOR_EACH_VALUE || kind == FOR_EACH_POINTER) {
		struct pir_val init = gen_autoderef(fc, binding->initializer);
		if (fc->terminated) return;
		const struct type *it = hare_canon_type(init.type);
		elem_mtype = list_get_members(it);
		elem_sz = elem_mtype->size;

		if (named_binding) {
			const struct type *vtype = binding->object ? binding->object->type : elem_mtype;
			if (!hare_type_is_zst(vtype)) {
				alloc_slot(fc, vtype, cur_obj_slot);
			}
			alloc_slot(fc, &builtin_type_uintptr, ptr_slot);
		}

		if (it->storage == STORAGE_SLICE) {
			char sbase[96];
			emit_load_slice(fc, init.text, named_binding ? sbase : NULL, len_reg, NULL);
			if (named_binding) {
				pir_buf_printf(&fc->body, "    store.ptr %s, %s, align 8\n", sbase, ptr_slot);
			}
		} else {
			assert(it->storage == STORAGE_ARRAY);
			snprintf(len_reg, sizeof(len_reg), "%" PRIu64, it->array.length);
			if (named_binding) {
				pir_buf_printf(&fc->body, "    store.ptr %s, %s, align 8\n", init.text, ptr_slot);
			}
		}

		alloc_slot(fc, &builtin_type_size, idx_slot);
		pir_buf_printf(&fc->body, "    store.i64 0, %s, align 8\n", idx_slot);
	}

	struct scope_frame *sf = push_scope(fc, expr->_for.scope);
	sf->result_type = expr->result;
	if (dst_ptr && dst_ptr[0]) {
		snprintf(sf->out_ptr, sizeof(sf->out_ptr), "%s", dst_ptr);
	}
	char lloop[64], lbody[64], lafter[64], lelse[64], lend[64];
	new_lbl(fc, "floop", lloop);
	new_lbl(fc, "fbody", lbody);
	new_lbl(fc, "fafter", lafter);
	new_lbl(fc, "felse", lelse);
	new_lbl(fc, "fend", lend);
	snprintf(sf->after_lbl, sizeof(sf->after_lbl), "%s", lafter);
	snprintf(sf->end_lbl, sizeof(sf->end_lbl), "%s", lend);

	emit_label(fc, lloop);

	if (kind == FOR_EACH_VALUE || kind == FOR_EACH_POINTER) {
		char cidx[96], valid[96], nidx[96];
		new_tmp(fc, cidx);
		pir_buf_printf(&fc->body, "    %s = load.i64 %s, align 8\n", cidx, idx_slot);
		new_tmp(fc, valid);
		pir_buf_printf(&fc->body, "    %s = cmp_lt_u.i64 %s, %s\n", valid, cidx, len_reg);
		emit_br(fc, valid, lbody, lelse);

		emit_label(fc, lbody);
		if (named_binding) {
			char cptr[96];
			new_tmp(fc, cptr);
			pir_buf_printf(&fc->body, "    %s = load.ptr %s, align 8\n", cptr, ptr_slot);

			if (binding->object && !hare_type_is_zst(binding->object->type)) {
				bind_local(fc, binding->object, binding->object->type, cur_obj_slot);
				if (!fc->terminated) {
					emit_dbg_local(fc, binding->object, binding->object->type, cur_obj_slot, expr->loc, 0u, &fc->body);
				}
				if (kind == FOR_EACH_POINTER) {
					pir_buf_printf(&fc->body, "    store.ptr %s, %s, align 8\n",
						cptr, cur_obj_slot);
				} else {
					struct pir_val ev = emit_load(fc, elem_mtype, cptr);
					emit_assign_convert(fc, binding->object->type, elem_mtype,
						ev, cur_obj_slot);
				}
			} else if (binding->unpack) {
				if (cur_obj_slot[0] && elem_sz > 0) {
					pir_buf_printf(&fc->body, "    memcpy %s, %s, %" PRIu64 ", align 1\n",
						cur_obj_slot, cptr, elem_sz);
				}
				for (const struct binding_unpack *u = binding->unpack; u; u = u->next) {
					if (!u->object || hare_type_is_zst(u->object->type)) continue;
					char up[96];
					emit_ptr_add_const(fc, cur_obj_slot, u->offset, up);
					bind_local(fc, u->object, u->object->type, up);
					if (!fc->terminated) {
						emit_dbg_local(fc, u->object, u->object->type, up, expr->loc, 0u, &fc->body);
					}
				}
			}
		}
		new_tmp(fc, nidx);
		pir_buf_printf(&fc->body, "    %s = add.i64 %s, 1\n", nidx, cidx);
		pir_buf_printf(&fc->body, "    store.i64 %s, %s, align 8\n", nidx, idx_slot);
	} else if (kind == FOR_EACH_ITERATOR) {
		struct pir_val iv = gen_expr(fc, binding->initializer);
		if (fc->terminated) { pop_scope(fc); return; }
		const struct type *it = hare_canon_type(iv.type);
		assert(it->storage == STORAGE_TAGGED);

		const struct type *done_ty = NULL;
		const struct type *single_val_ty = NULL;
		size_t n_val_types = 0;
		for (size_t i = 0; i < it->tagged.len; ++i) {
			if (hare_canon_type(it->tagged.types[i])->storage == STORAGE_DONE) {
				done_ty = it->tagged.types[i];
			} else {
				single_val_ty = it->tagged.types[i];
				n_val_types++;
			}
		}
		assert(done_ty != NULL);

		char tag[96], isdone[96];
		new_tmp(fc, tag);
		pir_buf_printf(&fc->body, "    %s = load.i32 %s, align 1\n", tag, iv.text);
		new_tmp(fc, isdone);
		pir_buf_printf(&fc->body, "    %s = cmp_eq.i32 %s, %" PRIu32 "\n", isdone, tag, done_ty->id);
		emit_br(fc, isdone, lelse, lbody);

		emit_label(fc, lbody);
		if (binding->unpack) {
			assert(n_val_types == 1 && single_val_ty != NULL);
			char payload_ptr[96];
			emit_ptr_add_const(fc, iv.text, hare_tagged_memb_offset(single_val_ty), payload_ptr);
			if (!hare_type_is_zst(single_val_ty)) {
				alloc_slot(fc, single_val_ty, cur_obj_slot);
				pir_buf_printf(&fc->body, "    memcpy %s, %s, %" PRIu64 ", align 1\n",
					cur_obj_slot, payload_ptr, hare_canon_type(single_val_ty)->size);
			}
			for (const struct binding_unpack *u = binding->unpack; u; u = u->next) {
				if (!u->object || hare_type_is_zst(u->object->type)) continue;
				char up[96];
				emit_ptr_add_const(fc, cur_obj_slot, u->offset, up);
				bind_local(fc, u->object, u->object->type, up);
				if (!fc->terminated) {
					emit_dbg_local(fc, u->object, u->object->type, up, expr->loc, 0u, &fc->body);
				}
			}
		} else if (binding->object && !hare_type_is_zst(binding->object->type)) {
			alloc_slot(fc, binding->object->type, cur_obj_slot);
			if (n_val_types == 1) {
				char payload_ptr[96];
				emit_ptr_add_const(fc, iv.text, hare_tagged_memb_offset(single_val_ty), payload_ptr);
				struct pir_val ev = emit_load(fc, single_val_ty, payload_ptr);
				emit_assign_convert(fc, binding->object->type, single_val_ty,
					ev, cur_obj_slot);
			} else {
				emit_assign_tagged_minus_done(fc, binding->object->type, it,
					iv.text, cur_obj_slot);
			}
			bind_local(fc, binding->object, binding->object->type, cur_obj_slot);
			if (!fc->terminated) {
				emit_dbg_local(fc, binding->object, binding->object->type, cur_obj_slot, expr->loc, 0u, &fc->body);
			}
		}
	} else {
		/* FOR_ACCUMULATOR */
		struct pir_val cond = gen_expr(fc, expr->_for.cond);
		if (!fc->terminated) {
			emit_br(fc, cond.text, lbody, lelse);
		}
		emit_label(fc, lbody);
	}

	gen_expr(fc, expr->_for.body);

	emit_label(fc, lafter);
	if (expr->_for.afterthought) {
		gen_expr(fc, expr->_for.afterthought);
	}
	if ((kind == FOR_EACH_VALUE || kind == FOR_EACH_POINTER) && named_binding && elem_sz > 0) {
		char cptr[96], nptr[96];
		new_tmp(fc, cptr);
		pir_buf_printf(&fc->body, "    %s = load.ptr %s, align 8\n", cptr, ptr_slot);
		emit_ptr_add_const(fc, cptr, elem_sz, nptr);
		pir_buf_printf(&fc->body, "    store.ptr %s, %s, align 8\n", nptr, ptr_slot);
	}
	emit_jmp(fc, lloop);

	pop_scope(fc);

	emit_label(fc, lelse);
	if (expr->_for.else_branch) {
		gen_branch_into(fc, expr->_for.else_branch, dst_ptr);
		emit_jmp(fc, lend);
	} else {
		emit_trap(fc);
	}

	if (expr->result->storage != STORAGE_NEVER) {
		emit_label(fc, lend);
	}
}

static void
gen_expr_control(struct fn_ctx *fc, const struct expression *expr)
{
	struct scope_frame *target = find_scope(fc, expr->control.scope);
	if (expr->control.value) {
		gen_branch_into(fc, expr->control.value, target->out_ptr);
		if (fc->terminated || expr->control.value->result->storage == STORAGE_NEVER) {
			return;
		}
	}
	for (struct scope_frame *sf = fc->scopes; sf; sf = sf->parent) {
		run_defers(fc, sf);
		if (sf == target) {
			break;
		}
	}
	if (expr->type == EXPR_CONTINUE) {
		emit_jmp(fc, target->after_lbl);
	} else {
		emit_jmp(fc, target->end_lbl);
	}
}

static void
gen_expr_return(struct fn_ctx *fc, const struct expression *expr)
{
	struct pir_val rv = PV_VOID;
	if (expr->_return.value) {
		if (fc->has_retbuf) {
			gen_expr_into(fc, expr->_return.value, "%_retbuf");
		} else {
			rv = gen_expr(fc, expr->_return.value);
		}
		if (fc->terminated) {
			return;
		}
	}
	for (struct scope_frame *sf = fc->scopes; sf; sf = sf->parent) {
		run_defers(fc, sf);
		if (sf->scope && sf->scope->class == SCOPE_DEFER) {
			break;
		}
	}
	if (fc->terminated) {
		return;
	}
	if (fc->has_retbuf || hare_type_is_zst(fc->ret_type)) {
		pir_buf_puts(&fc->body, "    ret\n");
	} else {
		pir_buf_printf(&fc->body, "    ret %s\n", rv.text);
	}
	fc->terminated = true;
}

/* ---- Core `gen_expr_into` and `gen_expr` dispatchers ---- */

static void
gen_expr_into(struct fn_ctx *fc, const struct expression *expr, const char *dst_ptr)
{
	if (!expr || fc->terminated) {
		return;
	}
	emit_loc(fc, expr->loc);

	switch (expr->type) {
	case EXPR_UNDEFINED:
		return;
	case EXPR_LITERAL:
		gen_expr_literal_into(fc, expr, dst_ptr);
		return;
	case EXPR_ALLOC:
		gen_expr_alloc_into(fc, expr, dst_ptr);
		return;
	case EXPR_APPEND:
	case EXPR_INSERT:
		gen_expr_append_insert_into(fc, expr, dst_ptr);
		return;
	case EXPR_CAST:
		gen_expr_cast_into(fc, expr, dst_ptr);
		return;
	case EXPR_COMPOUND:
		gen_expr_compound_into(fc, expr, dst_ptr);
		return;
	case EXPR_IF:
		gen_expr_if_into(fc, expr, dst_ptr);
		return;
	case EXPR_IF_LET:
		gen_expr_if_let_into(fc, expr, dst_ptr);
		return;
	case EXPR_MATCH:
		gen_expr_match_into(fc, expr, dst_ptr);
		return;
	case EXPR_SWITCH:
		gen_expr_switch_into(fc, expr, dst_ptr);
		return;
	case EXPR_FOR:
		gen_expr_for_into(fc, expr, dst_ptr);
		return;
	case EXPR_SLICE: {
		struct pir_val obj = gen_autoderef(fc, expr->slice.object);
		if (fc->terminated) return;
		const struct type *st = hare_canon_type(obj.type);
		char base[96], olen_b[96], ocap_b[96];
		const char *oldlen = olen_b, *oldcap = ocap_b;
		if (st->storage == STORAGE_ARRAY) {
			snprintf(base, sizeof(base), "%s", obj.text);
			if (st->array.kind == ARR_UNBOUNDED) {
				oldlen = oldcap = NULL;
			} else {
				snprintf(olen_b, sizeof(olen_b), "%" PRIu64, st->array.length);
				snprintf(ocap_b, sizeof(ocap_b), "%" PRIu64, st->array.length);
			}
		} else {
			emit_load_slice(fc, obj.text, base, olen_b, ocap_b);
		}
		char s_reg[96], nl_reg[96], nc_reg[96];
		emit_subslice_info(fc, expr, oldlen, oldcap, s_reg, NULL, nl_reg, nc_reg);
		if (fc->terminated) return;
		uint64_t esz = hare_canon_type(expr->result)->slice.members->size;
		char off[96], newbase[96];
		new_tmp(fc, off);
		pir_buf_printf(&fc->body, "    %s = mul.i64 %s, %" PRIu64 "\n", off, s_reg, esz);
		emit_ptr_add_reg(fc, base, off, newbase);
		emit_store_slice(fc, dst_ptr, newbase, nl_reg, nc_reg);
		return;
	}
	case EXPR_STRUCT: {
		if (expr->_struct.autofill && expr->result->size > 0) {
			pir_buf_printf(&fc->body, "    memset %s, 0, %" PRIu64 ", align 1\n",
				dst_ptr, expr->result->size);
		}
		for (const struct expr_struct_field *f = expr->_struct.fields; f; f = f->next) {
			if (!f->value) continue;
			if (hare_type_is_zst(f->field->type)) {
				gen_expr(fc, f->value);
				if (fc->terminated) return;
				continue;
			}
			char fp[96];
			emit_ptr_add_const(fc, dst_ptr, f->field->offset, fp);
			gen_expr_into(fc, f->value, fp);
			if (fc->terminated) return;
		}
		return;
	}
	case EXPR_TUPLE: {
		const struct type *tt = hare_canon_type(expr->result);
		const struct type_tuple *tf = &tt->tuple;
		for (const struct expression_tuple *te = &expr->tuple; te; te = te->next, tf = tf->next) {
			if (hare_type_is_zst(tf->type)) {
				gen_expr(fc, te->value);
				if (fc->terminated) return;
				continue;
			}
			char fp[96];
			emit_ptr_add_const(fc, dst_ptr, tf->offset, fp);
			gen_expr_into(fc, te->value, fp);
			if (fc->terminated) return;
		}
		return;
	}
	case EXPR_VASTART:
		pir_buf_printf(&fc->body, "    va_start %s\n", dst_ptr);
		return;
	default: {
		struct pir_val v = gen_expr(fc, expr);
		emit_store(fc, expr->result, dst_ptr, v);
		return;
	}
	}
}

static struct pir_val
gen_expr(struct fn_ctx *fc, const struct expression *expr)
{
	if (!expr || fc->terminated) {
		return PV_VOID;
	}
	emit_loc(fc, expr->loc);

	switch (expr->type) {
	case EXPR_UNDEFINED:
	case EXPR_DEFINE:
		return PV_VOID;

	case EXPR_LITERAL:
		return gen_expr_literal(fc, expr);

	case EXPR_ACCESS: {
		if (hare_type_is_zst(expr->result)) {
			/* Evaluate side effects of base/index */
			if (expr->access.type == ACCESS_INDEX) {
				char dummy[96];
				gen_lvalue_addr(fc, expr, dummy, NULL);
			} else if (expr->access.type == ACCESS_FIELD) {
				gen_autoderef(fc, expr->access._struct);
			} else if (expr->access.type == ACCESS_TUPLE) {
				gen_autoderef(fc, expr->access.tuple);
			}
			return PV_VOID;
		}
		char addr[96];
		gen_lvalue_addr(fc, expr, addr, NULL);
		if (fc->terminated) return PV_VOID;
		const struct type *rd = hare_canon_type(expr->result);
		if (rd->storage == STORAGE_FUNCTION) {
			return pv_ssa(expr->result, addr, false);
		}
		return emit_load(fc, expr->result, addr);
	}

	case EXPR_UNARITHM: {
		switch (expr->unarithm.op) {
		case UN_ADDRESS: {
			const struct expression *op = expr->unarithm.operand;
			if (op->type == EXPR_ACCESS ||
			    (op->type == EXPR_UNARITHM && op->unarithm.op == UN_DEREF)) {
				char addr[96];
				gen_lvalue_addr(fc, op, addr, NULL);
				if (fc->terminated) return PV_VOID;
				return pv_ssa(expr->result, addr, false);
			}
			struct pir_val v = gen_expr(fc, op);
			if (fc->terminated) return PV_VOID;
			if (v.repr == VR_ADDR) {
				return pv_ssa(expr->result, v.text, false);
			}
			char slot[96];
			alloc_slot(fc, op->result, slot);
			emit_store(fc, op->result, slot, v);
			return pv_ssa(expr->result, slot, false);
		}
		case UN_DEREF: {
			struct pir_val pv = gen_expr(fc, expr->unarithm.operand);
			if (fc->terminated || hare_type_is_zst(expr->result)) {
				return PV_VOID;
			}
			return emit_load(fc, expr->result, pv.text);
		}
		case UN_LNOT: {
			struct pir_val v = gen_expr(fc, expr->unarithm.operand);
			if (fc->terminated) return PV_VOID;
			char res[96];
			new_tmp(fc, res);
			pir_buf_printf(&fc->body, "    %s = xor.i8 %s, 1\n", res, v.text);
			return pv_ssa(expr->result, res, false);
		}
		case UN_BNOT: {
			struct pir_val v = gen_expr(fc, expr->unarithm.operand);
			if (fc->terminated) return PV_VOID;
			enum pir_vkind k = hare_scalar_vkind(expr->result);
			char res[96];
			new_tmp(fc, res);
			pir_buf_printf(&fc->body, "    %s = not.%s %s\n",
				res, pir_vkind_str(k), v.text);
			return pv_ssa(expr->result, res, false);
		}
		case UN_MINUS: {
			struct pir_val v = gen_expr(fc, expr->unarithm.operand);
			if (fc->terminated) return PV_VOID;
			enum pir_vkind k = hare_scalar_vkind(expr->result);
			char res[96];
			new_tmp(fc, res);
			pir_buf_printf(&fc->body, "    %s = %s.%s %s\n",
				res, pir_vkind_is_float(k) ? "fneg" : "neg",
				pir_vkind_str(k), v.text);
			return pv_ssa(expr->result, res, false);
		}
		}
		abort();
	}

	case EXPR_BINARITHM: {
		enum binarithm_operator op = expr->binarithm.op;
		if (op == BIN_LAND || op == BIN_LOR) {
			char slot[96];
			alloc_slot(fc, &builtin_type_bool, slot);
			struct pir_val lv = gen_expr(fc, expr->binarithm.lvalue);
			if (fc->terminated) return PV_VOID;
			pir_buf_printf(&fc->body, "    store.i8 %s, %s, align 1\n", lv.text, slot);
			char lrhs[64], ldone[64];
			new_lbl(fc, "brhs", lrhs);
			new_lbl(fc, "bdone", ldone);
			if (op == BIN_LAND) {
				emit_br(fc, lv.text, lrhs, ldone);
			} else {
				emit_br(fc, lv.text, ldone, lrhs);
			}
			emit_label(fc, lrhs);
			struct pir_val rv = gen_expr(fc, expr->binarithm.rvalue);
			if (!fc->terminated) {
				pir_buf_printf(&fc->body, "    store.i8 %s, %s, align 1\n", rv.text, slot);
			}
			emit_label(fc, ldone);
			return emit_load(fc, &builtin_type_bool, slot);
		}
		struct pir_val lv = gen_expr(fc, expr->binarithm.lvalue);
		if (fc->terminated) return PV_VOID;
		struct pir_val rv = gen_expr(fc, expr->binarithm.rvalue);
		if (fc->terminated) return PV_VOID;
		return emit_binarithm_vals(fc, expr->result,
			expr->binarithm.lvalue->result, expr->binarithm.rvalue->result,
			op, lv, rv);
	}

	case EXPR_ASSIGN:
		gen_expr_assign(fc, expr);
		return PV_VOID;

	case EXPR_BINDING:
		gen_expr_binding(fc, expr);
		return PV_VOID;

	case EXPR_CALL:
		return gen_expr_call(fc, expr);

	case EXPR_CAST:
		return gen_expr_cast(fc, expr);

	case EXPR_ASSERT: {
		char lfail[64], lpass[64];
		if (expr->assert.cond) {
			new_lbl(fc, "asfail", lfail);
			new_lbl(fc, "aspass", lpass);
			struct pir_val cond = gen_expr(fc, expr->assert.cond);
			if (fc->terminated) return PV_VOID;
			emit_br(fc, cond.text, lpass, lfail);
			emit_label(fc, lfail);
		}
		if (expr->assert.message) {
			struct pir_val msg = gen_expr(fc, expr->assert.message);
			if (!fc->terminated) {
				ensure_rt_extern(fc->m, "rt.abort");
				const char *psym = intern_source_str(fc->m, expr->loc.file);
				char ptmp[96];
				new_tmp(fc, ptmp);
				pir_buf_printf(&fc->body, "    %s = addr @%s\n", ptmp, psym);
				pir_buf_printf(&fc->body, "    call @\"rt.abort\"(%s, %d, %d, %s)\n",
					ptmp, expr->loc.lineno, expr->loc.colno, msg.text);
				emit_trap(fc);
			}
		} else {
			emit_fixed_abort(fc, expr->loc, expr->assert.fixed_reason);
		}
		if (expr->assert.cond) {
			emit_label(fc, lpass);
		}
		return PV_VOID;
	}

	case EXPR_LEN: {
		struct pir_val v = gen_autoderef(fc, expr->len.value);
		if (fc->terminated) return PV_VOID;
		const struct type *vt = hare_canon_type(v.type);
		if (vt->storage == STORAGE_ARRAY) {
			char buf[32];
			snprintf(buf, sizeof(buf), "%" PRIu64, vt->array.length);
			return pv_ssa(expr->result, buf, true);
		}
		assert(vt->storage == STORAGE_SLICE || vt->storage == STORAGE_STRING);
		char lreg[96];
		emit_load_slice(fc, v.text, NULL, lreg, NULL);
		return pv_ssa(expr->result, lreg, false);
	}

	case EXPR_FREE: {
		struct pir_val v = gen_expr(fc, expr->free.expr);
		if (fc->terminated) return PV_VOID;
		const struct type *vt = hare_canon_type(v.type);
		char ptr[96];
		if (vt->storage == STORAGE_SLICE || vt->storage == STORAGE_STRING) {
			emit_load_slice(fc, v.text, ptr, NULL, NULL);
		} else {
			snprintf(ptr, sizeof(ptr), "%s", v.text);
		}
		ensure_rt_extern(fc->m, "rt.free");
		pir_buf_printf(&fc->body, "    call @\"rt.free\"(%s)\n", ptr);
		return PV_VOID;
	}

	case EXPR_DELETE:
		gen_expr_delete(fc, expr);
		return PV_VOID;

	case EXPR_DEFER: {
		struct defer_node *dn = xcalloc(1, sizeof(*dn));
		dn->expr = expr;
		dn->next = fc->scopes->defers;
		fc->scopes->defers = dn;
		return PV_VOID;
	}

	case EXPR_BREAK:
	case EXPR_CONTINUE:
	case EXPR_YIELD:
		gen_expr_control(fc, expr);
		return PV_VOID;

	case EXPR_RETURN:
		gen_expr_return(fc, expr);
		return PV_VOID;

	case EXPR_VAARG: {
		if (hare_type_is_zst(expr->result)) {
			gen_expr(fc, expr->vaarg.ap);
			return PV_VOID;
		}
		struct pir_val ap = gen_expr(fc, expr->vaarg.ap);
		if (fc->terminated) return PV_VOID;
		if (hare_type_is_agg(expr->result)) {
			char slot[96];
			alloc_slot(fc, expr->result, slot);
			const char *an = pir_type_intern_agg(&fc->m->treg, expr->result);
			pir_buf_printf(&fc->body, "    va_arg_buf @%s, %s, %s\n", an, slot, ap.text);
			return pv_addr(expr->result, slot);
		}
		enum pir_vkind rk = hare_scalar_vkind(expr->result);
		if (rk == PK_I8 || rk == PK_I16) {
			/* C default variadic promotion promotes i8/i16 to i32 */
			char w[96], r[96];
			new_tmp(fc, w);
			pir_buf_printf(&fc->body, "    %s = va_arg.i32 %s\n", w, ap.text);
			new_tmp(fc, r);
			pir_buf_printf(&fc->body, "    %s = trunc.%s %s\n", r, pir_vkind_str(rk), w);
			return pv_ssa(expr->result, r, false);
		}
		if (rk == PK_F32) {
			/* C default variadic promotion promotes f32 to f64 */
			char d[96], r[96];
			new_tmp(fc, d);
			pir_buf_printf(&fc->body, "    %s = va_arg.f64 %s\n", d, ap.text);
			new_tmp(fc, r);
			pir_buf_printf(&fc->body, "    %s = fptrunc.f32 %s\n", r, d);
			return pv_ssa(expr->result, r, false);
		}
		char r[96];
		new_tmp(fc, r);
		pir_buf_printf(&fc->body, "    %s = va_arg.%s %s\n", r, pir_vkind_str(rk), ap.text);
		return pv_ssa(expr->result, r, false);
	}

	case EXPR_VAEND: {
		if (expr->vaarg.ap) {
			struct pir_val ap = gen_expr(fc, expr->vaarg.ap);
			if (!fc->terminated && ap.repr != VR_VOID) {
				pir_buf_printf(&fc->body, "    va_end %s\n", ap.text);
			}
		}
		return PV_VOID;
	}

	/* Memory-producing or multi-branch expressions: allocate a slot if needed and delegate to _into */
	case EXPR_ALLOC:
	case EXPR_APPEND:
	case EXPR_INSERT:
	case EXPR_COMPOUND:
	case EXPR_IF:
	case EXPR_IF_LET:
	case EXPR_MATCH:
	case EXPR_SWITCH:
	case EXPR_FOR:
	case EXPR_SLICE:
	case EXPR_STRUCT:
	case EXPR_TUPLE:
	case EXPR_VASTART: {
		if (hare_type_is_zst(expr->result)) {
			gen_expr_into(fc, expr, "");
			return PV_VOID;
		}
		char slot[96];
		alloc_slot(fc, expr->result, slot);
		gen_expr_into(fc, expr, slot);
		if (fc->terminated) return PV_VOID;
		return emit_load(fc, expr->result, slot);
	}

	case EXPR_DEFINED:
	case EXPR_PROPAGATE:
		abort(); /* Lowered away by harec check.c */
	}
	abort();
}

/* ---- Global static data emission ---- */

static void
emit_data_pad(struct pir_buf *b, uint64_t *cursor, uint64_t target)
{
	if (target > *cursor) {
		pir_buf_printf(b, "    .zero %" PRIu64 "\n", target - *cursor);
		*cursor = target;
	}
}

static void
emit_data_items(struct mod_ctx *m, struct pir_buf *b,
                const struct expression *expr)
{
	if (expr->type == EXPR_UNDEFINED) {
		if (expr->result->size > 0) {
			pir_buf_printf(b, "    .zero %" PRIu64 "\n", expr->result->size);
		}
		return;
	}

	assert(expr->type == EXPR_LITERAL);
	const struct expression_literal *lit = &expr->literal;
	const struct type *d = hare_canon_type(expr->result);
	if (d->storage == STORAGE_ENUM) {
		d = hare_canon_type(d->alias.type);
	}

	if (lit->object) {
		const char *sym = ensure_decl_extern(m, lit->object);
		int64_t off = (d->storage == STORAGE_SLICE)
			? (int64_t)(lit->slice.offset + lit->slice.start * d->slice.members->size)
			: lit->ival;

		pir_buf_puts(b, "    .ptr ");
		pir_buf_sym(b, map_pir_sym(m, sym));
		if (off > 0) {
			pir_buf_printf(b, " + %" PRIi64, off);
		} else if (off < 0) {
			uint64_t mag = (uint64_t)(-(off + 1)) + 1u;
			pir_buf_printf(b, " - %" PRIu64, mag);
		}
		pir_buf_putc(b, '\n');

		if (d->storage == STORAGE_SLICE) {
			pir_buf_printf(b, "    .i64 %zu, %zu\n", lit->slice.len, lit->slice.cap);
		}
		return;
	}

	switch (d->storage) {
	case STORAGE_I8:
	case STORAGE_U8:
		pir_buf_printf(b, "    .i8 %u\n", (unsigned)(lit->uval & 0xFFu));
		return;
	case STORAGE_BOOL:
		pir_buf_printf(b, "    .i8 %u\n", lit->bval ? 1u : 0u);
		return;
	case STORAGE_I16:
	case STORAGE_U16:
		pir_buf_printf(b, "    .i16 %u\n", (unsigned)(lit->uval & 0xFFFFu));
		return;
	case STORAGE_I32:
	case STORAGE_U32:
	case STORAGE_INT:
	case STORAGE_UINT:
	case STORAGE_RUNE:
		pir_buf_printf(b, "    .i32 %" PRIu32 "\n", (uint32_t)lit->uval);
		return;
	case STORAGE_I64:
	case STORAGE_U64:
	case STORAGE_SIZE:
	case STORAGE_UINTPTR:
		pir_buf_printf(b, "    .i64 %" PRIu64 "\n", (uint64_t)lit->uval);
		return;
	case STORAGE_POINTER:
	case STORAGE_NULL:
		if (lit->uval == 0) {
			pir_buf_puts(b, "    .ptr null\n");
		} else {
			pir_buf_printf(b, "    .i64 %" PRIu64 "\n", (uint64_t)lit->uval);
		}
		return;
	case STORAGE_F32: {
		float f = (float)lit->fval;
		uint32_t bits = 0;
		memcpy(&bits, &f, sizeof(bits));
		pir_buf_printf(b, "    .f32 f32:0x%08" PRIx32 "\n", bits);
		return;
	}
	case STORAGE_F64: {
		double f = lit->fval;
		uint64_t bits = 0;
		memcpy(&bits, &f, sizeof(bits));
		pir_buf_printf(b, "    .f64 f64:0x%016" PRIx64 "\n", bits);
		return;
	}
	case STORAGE_ARRAY: {
		uint64_t n = d->array.length;
		for (const struct array_literal *c = lit->array; c && n;
		     c = c->next ? c->next : c, --n) {
			emit_data_items(m, b, c->value);
		}
		return;
	}
	case STORAGE_STRING: {
		size_t slen = lit->string.len;
		if (slen > 0) {
			char dname[64];
			snprintf(dname, sizeof(dname), "__hstr_g_%d", m->data_id++);
			pir_buf_printf(&m->data_buf, ".rodata @%s, align 1\n    .bytes ", dname);
			pir_buf_quoted_bytes(&m->data_buf, lit->string.value, slen);
			pir_buf_puts(&m->data_buf, "\n.enddata\n");
			pir_buf_printf(b, "    .ptr @%s\n    .i64 %zu, %zu\n", dname, slen, slen);
		} else {
			pir_buf_puts(b, "    .ptr null\n    .i64 0, 0\n");
		}
		return;
	}
	case STORAGE_SLICE: {
		if (lit->slice.array != NULL) {
			char sname[64];
			snprintf(sname, sizeof(sname), "__hsl_g_%d", m->data_id++);
			struct pir_buf sb;
			pir_buf_init(&sb);
			for (const struct array_literal *c = lit->slice.array; c; c = c->next) {
				emit_data_items(m, &sb, c->value);
			}
			if (sb.len == 0) pir_buf_puts(&sb, "    .zero 1\n");
			uint8_t mal = hare_type_align(d->slice.members);
			pir_buf_printf(&m->data_buf, ".data @%s, align %u\n%s.enddata\n",
				sname, (unsigned)mal, sb.data);
			pir_buf_free(&sb);

			uint64_t off = lit->slice.start * d->slice.members->size;
			if (off > 0) {
				pir_buf_printf(b, "    .ptr @%s + %" PRIu64 "\n    .i64 %zu, %zu\n",
					sname, off, lit->slice.len, lit->slice.cap);
			} else {
				pir_buf_printf(b, "    .ptr @%s\n    .i64 %zu, %zu\n",
					sname, lit->slice.len, lit->slice.cap);
			}
		} else {
			pir_buf_puts(b, "    .ptr null\n    .i64 0, 0\n");
		}
		return;
	}
	case STORAGE_STRUCT: {
		uint64_t cursor = 0;
		for (const struct struct_literal *f = lit->_struct; f; f = f->next) {
			emit_data_pad(b, &cursor, f->field->offset);
			if (f->field->type->size > 0) {
				emit_data_items(m, b, f->value);
				cursor = f->field->offset + f->field->type->size;
			}
		}
		emit_data_pad(b, &cursor, d->size);
		return;
	}
	case STORAGE_UNION: {
		const struct struct_literal *active = NULL;
		for (const struct struct_literal *f = lit->_struct; f; f = f->next) {
			if (f->field->type->size > 0) {
				active = f;
			}
		}
		uint64_t cursor = 0;
		if (active) {
			emit_data_pad(b, &cursor, active->field->offset);
			emit_data_items(m, b, active->value);
			cursor = active->field->offset + active->field->type->size;
		}
		emit_data_pad(b, &cursor, d->size);
		return;
	}
	case STORAGE_TUPLE: {
		uint64_t cursor = 0;
		for (const struct tuple_literal *tp = lit->tuple; tp; tp = tp->next) {
			emit_data_pad(b, &cursor, tp->field->offset);
			if (tp->field->type->size > 0) {
				emit_data_items(m, b, tp->value);
				cursor = tp->field->offset + tp->field->type->size;
			}
		}
		emit_data_pad(b, &cursor, d->size);
		return;
	}
	case STORAGE_TAGGED: {
		pir_buf_printf(b, "    .i32 %" PRIu32 "\n", lit->tagged.tag->id);
		uint64_t offs = 4;
		emit_data_pad(b, &offs, hare_tagged_memb_offset(lit->tagged.tag));
		if (lit->tagged.tag->size > 0) {
			emit_data_items(m, b, lit->tagged.value);
			offs += lit->tagged.tag->size;
		}
		emit_data_pad(b, &offs, d->size);
		return;
	}
	case STORAGE_VOID:
	case STORAGE_DONE:
	case STORAGE_NOMEM:
		return;
	default:
		abort();
	}
}

static void
emit_global_data_def(struct mod_ctx *m, const char *sym, bool exported,
                     bool threadlocal, const struct expression *init)
{
	struct sym_entry *e = add_sym(m, sym);
	if (e->is_emitted) {
		return;
	}
	e->is_defined = true;
	e->is_emitted = true;
	e->is_func = false;
	e->threadlocal = threadlocal;

	struct pir_buf ib;
	pir_buf_init(&ib);
	emit_data_items(m, &ib, init);
	if (ib.len == 0) {
		pir_buf_puts(&ib, "    .zero 1\n");
	}

	uint8_t al = hare_type_align(init->result);
	if (al < 1) al = 1;
	pir_buf_puts(&m->data_buf, threadlocal ? ".tls " : ".data ");
	if (exported) {
		pir_buf_puts(&m->data_buf, "export ");
	}
	pir_buf_sym(&m->data_buf, sym);
	pir_buf_printf(&m->data_buf, ", align %u\n%s.enddata\n", (unsigned)al, ib.data);
	pir_buf_free(&ib);
}

/* ---- Function declaration emission ---- */

static void
emit_func_decl(struct mod_ctx *m, const struct declaration *decl)
{
	const struct function_decl *fn = &decl->func;
	const struct type *ft = hare_canon_type(fn->type);
	const char *sym = decl_symbol(m, decl);

	if (!fn->body) {
		/* Prototype / extern declaration: emitted lazily if referenced */
		return;
	}

	const char *pir_name = map_pir_sym(m, sym);
	const struct type *res_ty = hare_canon_type(ft->func.result);
	bool has_retbuf = (!hare_type_is_zst(res_ty) && hare_type_is_agg(res_ty));

	struct fn_ctx fc;
	memset(&fc, 0, sizeof(fc));
	fc.m = m;
	fc.decl = decl;
	fc.fntype = ft;
	fc.ret_type = res_ty;
	fc.has_retbuf = has_retbuf;
	pir_buf_init(&fc.entry_allocs);
	pir_buf_init(&fc.body);

	/* Emit structured debug metadata (.dbg_proc_type + .dbg_proc) when -g is active */
	if (m->opts && m->opts->emit_debug_locs) {
		int sp_id = m->dbg_id++;
		int fid = (decl->file >= 0 && (size_t)decl->file <= nsources) ? decl->file : 0;
		int fline = (fn->body->loc.lineno > 0) ? fn->body->loc.lineno : 1;
		fc.dbg_file = fid;
		fc.dbg_line = fline;
		snprintf(fc.dbg_sp, sizeof(fc.dbg_sp), "!sp_%d", sp_id);

		pir_buf_printf(&m->dbg_buf, ".dbg_proc_type !ft_%d, ret=%s, params=(",
			sp_id, hare_type_is_zst(res_ty) ? "void" : dbg_type_ref(res_ty));
		bool first_dt = true;
		for (const struct type_func_param *fp = ft->func.params; fp; fp = fp->next) {
			const struct type *pt = hare_canon_type(fp->type);
			if (hare_type_is_zst(pt)) continue;
			if (!first_dt) pir_buf_puts(&m->dbg_buf, ", ");
			first_dt = false;
			pir_buf_puts(&m->dbg_buf, dbg_type_ref(pt));
		}
		pir_buf_puts(&m->dbg_buf, ")\n");

		char *src_name = ident_unparse(decl->ident);
		pir_buf_printf(&m->dbg_buf, ".dbg_proc !sp_%d, name=", sp_id);
		pir_buf_quoted_str(&m->dbg_buf, src_name ? src_name : pir_name);
		pir_buf_puts(&m->dbg_buf, ", link=");
		pir_buf_quoted_str(&m->dbg_buf, pir_name);
		pir_buf_printf(&m->dbg_buf, ", file=%d, line=%d, type=!ft_%d, scope=!cu0\n",
			fid, fline, sp_id);
		free(src_name);
	}

	/* Emit PIR procedure header */
	struct pir_buf *out = &m->func_buf;
	pir_buf_puts(out, ".proc ");
	if (decl->exported) {
		pir_buf_puts(out, "export ");
	}
	pir_buf_sym(out, pir_name);
	pir_buf_puts(out, " (");

	bool first_p = true;
	if (has_retbuf) {
		const char *ret_agg = hare_type_is_valist(res_ty)
			? pir_type_intern_valist_ret(&m->treg)
			: pir_type_intern_agg(&m->treg, res_ty);
		pir_buf_printf(out, "%%_retbuf: retbuf(@%s) noalias", ret_agg);
		first_p = false;
	}

	int pidx = 0;
	unsigned arg_idx = 0;
	for (const struct scope_object *obj = fn->scope ? fn->scope->objects : NULL;
	     obj; obj = obj->lnext) {
		const struct type *pt = hare_canon_type(obj->type);
		if (hare_type_is_zst(pt)) {
			continue;
		}
		if (!first_p) pir_buf_puts(out, ", ");
		first_p = false;
		arg_idx++;

		char pname[64];
		snprintf(pname, sizeof(pname), "%%p%d", pidx++);

		if (hare_type_is_valist(pt)) {
			pir_buf_printf(out, "%s: byval(va_list)", pname);
			bind_local(&fc, obj, obj->type, pname);
			emit_dbg_local(&fc, obj, obj->type, pname, fn->body->loc, arg_idx, &fc.entry_allocs);
		} else if (hare_type_is_agg(pt)) {
			const char *an = pir_type_intern_agg(&m->treg, pt);
			pir_buf_printf(out, "%s: byval(@%s) noalias", pname, an);
			bind_local(&fc, obj, obj->type, pname);
			emit_dbg_local(&fc, obj, obj->type, pname, fn->body->loc, arg_idx, &fc.entry_allocs);
		} else {
			enum pir_vkind pk = hare_scalar_vkind(pt);
			const char *ext = hare_abi_ext_attr(pt);
			pir_buf_printf(out, "%s: %s", pname, pir_vkind_str(pk));
			if (ext) {
				pir_buf_printf(out, " %s", ext);
			}
			/* Spill scalar param to stack slot so it can be mutated or address-taken
			 * (`pirc` mem2reg promotes un-address-taken params straight back to SSA). */
			char slot[96];
			alloc_slot(&fc, pt, slot);
			pir_buf_printf(&fc.entry_allocs, "    store.%s %s, %s, align %u\n",
				pir_vkind_str(pk), pname, slot, (unsigned)hare_type_align(pt));
			bind_local(&fc, obj, obj->type, slot);
			emit_dbg_local(&fc, obj, obj->type, slot, fn->body->loc, arg_idx, &fc.entry_allocs);
		}
	}

	if (ft->func.variadism == VARIADISM_C) {
		if (!first_p) pir_buf_puts(out, ", ");
		pir_buf_puts(out, "...");
	}
	pir_buf_puts(out, ") : ");
	if (has_retbuf || hare_type_is_zst(res_ty)) {
		pir_buf_puts(out, "void, cc \"c\"");
	} else {
		const char *ext = hare_abi_ext_attr(res_ty);
		pir_buf_printf(out, "%s, cc \"c\"", pir_vkind_str(hare_scalar_vkind(res_ty)));
		if (ext) {
			pir_buf_printf(out, ", %s", ext);
		}
	}
	if (fc.dbg_sp[0]) {
		pir_buf_printf(out, ", !dbg %s", fc.dbg_sp);
	}
	pir_buf_putc(out, '\n');

	/* Emit function body */
	struct scope_frame *fscope = push_scope(&fc, fn->scope);
	(void)fscope;
	if (has_retbuf) {
		gen_expr_into(&fc, fn->body, "%_retbuf");
		if (!fc.terminated) {
			run_defers(&fc, fc.scopes);
			if (!fc.terminated) {
				pir_buf_puts(&fc.body, "    ret\n");
				fc.terminated = true;
			}
		}
	} else {
		struct pir_val rv = gen_expr(&fc, fn->body);
		if (!fc.terminated) {
			run_defers(&fc, fc.scopes);
			if (!fc.terminated) {
				if (res_ty->storage == STORAGE_NEVER) {
					emit_trap(&fc);
				} else if (hare_type_is_zst(res_ty)) {
					pir_buf_puts(&fc.body, "    ret\n");
					fc.terminated = true;
				} else {
					pir_buf_printf(&fc.body, "    ret %s\n", rv.text);
					fc.terminated = true;
				}
			}
		}
	}
	pop_scope(&fc);

	/* Stitch entry: + entry_allocs + body + .endproc */
	pir_buf_puts(out, "entry:\n");
	if (fc.entry_allocs.data) {
		pir_buf_puts(out, fc.entry_allocs.data);
	}
	if (fc.body.data) {
		pir_buf_puts(out, fc.body.data);
	}
	pir_buf_puts(out, ".endproc\n\n");

	/* @init / @fini / @test section registration */
	if (fn->flags & FN_INIT) {
		if (m->ninit_funcs == m->cap_init_funcs) {
			m->cap_init_funcs = m->cap_init_funcs ? m->cap_init_funcs * 2 : 8;
			m->init_funcs = xrealloc(m->init_funcs, m->cap_init_funcs * sizeof(*m->init_funcs));
		}
		m->init_funcs[m->ninit_funcs++] = pir_name;
		pir_buf_printf(&m->data_buf,
			".rodata @__hinit_%d, section \".init_array\", align 8\n    .ptr ",
			m->data_id++);
		pir_buf_sym(&m->data_buf, pir_name);
		pir_buf_puts(&m->data_buf, "\n.enddata\n");
	}
	if (fn->flags & FN_FINI) {
		if (m->nfini_funcs == m->cap_fini_funcs) {
			m->cap_fini_funcs = m->cap_fini_funcs ? m->cap_fini_funcs * 2 : 8;
			m->fini_funcs = xrealloc(m->fini_funcs, m->cap_fini_funcs * sizeof(*m->fini_funcs));
		}
		m->fini_funcs[m->nfini_funcs++] = pir_name;
		pir_buf_printf(&m->data_buf,
			".rodata @__hfini_%d, section \".fini_array\", align 8\n    .ptr ",
			m->data_id++);
		pir_buf_sym(&m->data_buf, pir_name);
		pir_buf_puts(&m->data_buf, "\n.enddata\n");
	}
	if (fn->flags & FN_TEST) {
		char *tname = ident_unparse(decl->ident);
		size_t tlen = strlen(tname);
		int tid = m->data_id++;
		pir_buf_printf(&m->data_buf, ".rodata @__htest_s_%d, align 1\n", tid);
		if (tlen > 0) {
			pir_buf_puts(&m->data_buf, "    .bytes ");
			pir_buf_quoted_bytes(&m->data_buf, tname, tlen);
			pir_buf_putc(&m->data_buf, '\n');
		} else {
			pir_buf_puts(&m->data_buf, "    .zero 1\n");
		}
		pir_buf_puts(&m->data_buf, ".enddata\n");
		const char *test_sec = (m->opts && m->opts->target_triple &&
			(strstr(m->opts->target_triple, "darwin") != NULL ||
			 strstr(m->opts->target_triple, "macos") != NULL))
			? "__DATA,__hare_tests"
			: ".data.hare_test_array";
		pir_buf_printf(&m->data_buf,
			".data @__htest_%d, section \"%s\", align 8\n"
			"    .ptr @__htest_s_%d\n"
			"    .i64 %zu, %zu\n"
			"    .ptr ",
			tid, test_sec, tid, tlen, tlen);
		pir_buf_sym(&m->data_buf, pir_name);
		pir_buf_puts(&m->data_buf, "\n.enddata\n");
		free(tname);
	}

	/* Cleanup function locals */
	pir_buf_free(&fc.entry_allocs);
	pir_buf_free(&fc.body);
	for (struct local_bind *lb = fc.binds; lb; ) {
		struct local_bind *nxt = lb->next;
		free(lb);
		lb = nxt;
	}
}

/* ---- Top-level entry point ---- */

void
gen_pir(const struct unit *unit,
        struct intern_table *itbl,
        const struct gen_pir_options *opts,
        FILE *out)
{
	struct mod_ctx m;
	memset(&m, 0, sizeof(m));
	m.unit = unit;
	m.itbl = itbl;
	m.opts = opts;
	pir_type_reg_init(&m.treg);
	pir_buf_init(&m.hdr_buf);
	pir_buf_init(&m.dbg_buf);
	pir_buf_init(&m.ext_buf);
	pir_buf_init(&m.data_buf);
	pir_buf_init(&m.func_buf);

	m.nsrc_str_syms = nsources + 1;
	m.src_str_syms = xcalloc(m.nsrc_str_syms, sizeof(char *));

	/* 1. Module header */
	if (opts && opts->target_triple && opts->target_triple[0]) {
		pir_buf_puts(&m.hdr_buf, ".target ");
		pir_buf_quoted_str(&m.hdr_buf, opts->target_triple);
		pir_buf_putc(&m.hdr_buf, '\n');
	}
	if (opts && opts->emit_debug_locs) {
		for (size_t i = 0; i <= nsources; ++i) {
			pir_buf_printf(&m.hdr_buf, ".file %zu, ", i);
			pir_buf_quoted_str(&m.hdr_buf, full_sources[i] ? full_sources[i] : "<unknown>");
			pir_buf_putc(&m.hdr_buf, '\n');
		}
		emit_dbg_preamble(&m);
	}
	pir_buf_putc(&m.hdr_buf, '\n');

	/* 2. Pass 1: register all defined functions and globals in this unit */
	for (const struct declarations *d = unit->declarations; d; d = d->next) {
		const struct declaration *decl = &d->decl;
		if (decl->decl_type == DECL_FUNC && decl->func.body) {
			const char *sym = decl_symbol(&m, decl);
			const struct type *ft = hare_canon_type(decl->func.type);
			struct sym_entry *e = add_sym(&m, sym);
			e->is_defined = true;
			e->is_func = true;
			e->fntype = ft;
			if (opts && opts->wrap_main &&
			    strcmp(sym, "main") == 0 &&
			    decl->exported &&
			    hare_type_is_zst(ft->func.result) &&
			    ft->func.params == NULL &&
			    ft->func.variadism == VARIADISM_NONE) {
				m.has_wrapped_main = true;
			}
		} else if (decl->decl_type == DECL_GLOBAL && decl->global.value) {
			const char *sym = decl_symbol(&m, decl);
			struct sym_entry *e = add_sym(&m, sym);
			e->is_defined = true;
			e->is_func = false;
			e->threadlocal = decl->global.threadlocal;
		}
	}

	/* 3. Pass 2: emit all defined globals and functions */
	for (const struct declarations *d = unit->declarations; d; d = d->next) {
		const struct declaration *decl = &d->decl;
		switch (decl->decl_type) {
		case DECL_GLOBAL:
			if (decl->global.value) {
				const char *sym = decl_symbol(&m, decl);
				emit_global_data_def(&m, sym, decl->exported,
					decl->global.threadlocal, decl->global.value);
			}
			break;
		case DECL_FUNC:
			emit_func_decl(&m, decl);
			break;
		case DECL_CONST:
		case DECL_TYPE:
			break;
		}
	}

	/* 4. Emit hosted C `.proc export @main () : i32, cc "c", signext` wrapper if needed */
	if (m.has_wrapped_main) {
		pir_buf_puts(&m.func_buf, ".proc export @main () : i32, cc \"c\", signext\nentry:\n");
		if (opts && opts->interp_mode) {
			for (size_t i = 0; i < m.ninit_funcs; ++i) {
				pir_buf_puts(&m.func_buf, "    call ");
				pir_buf_sym(&m.func_buf, m.init_funcs[i]);
				pir_buf_puts(&m.func_buf, "()\n");
			}
		}
		pir_buf_puts(&m.func_buf, "    call @__hare_main()\n");
		if (opts && opts->interp_mode) {
			for (size_t i = 0; i < m.nfini_funcs; ++i) {
				pir_buf_puts(&m.func_buf, "    call ");
				pir_buf_sym(&m.func_buf, m.fini_funcs[i]);
				pir_buf_puts(&m.func_buf, "()\n");
			}
		}
		pir_buf_puts(&m.func_buf, "    ret 0\n.endproc\n\n");
	}

	/* 5. Write complete PIR module in canonical top-level order */
	if (m.hdr_buf.len)        fwrite(m.hdr_buf.data, 1, m.hdr_buf.len, out);
	if (m.treg.type_buf.len) { fwrite(m.treg.type_buf.data, 1, m.treg.type_buf.len, out); fputc('\n', out); }
	if (m.treg.sig_buf.len)  { fwrite(m.treg.sig_buf.data, 1, m.treg.sig_buf.len, out); fputc('\n', out); }
	if (m.dbg_buf.len)       { fwrite(m.dbg_buf.data, 1, m.dbg_buf.len, out); fputc('\n', out); }
	if (m.ext_buf.len)       { fwrite(m.ext_buf.data, 1, m.ext_buf.len, out); fputc('\n', out); }
	if (m.data_buf.len)      { fwrite(m.data_buf.data, 1, m.data_buf.len, out); fputc('\n', out); }
	if (m.func_buf.len)      { fwrite(m.func_buf.data, 1, m.func_buf.len, out); }

	/* Cleanup */
	pir_type_reg_free(&m.treg);
	pir_buf_free(&m.hdr_buf);
	pir_buf_free(&m.dbg_buf);
	pir_buf_free(&m.ext_buf);
	pir_buf_free(&m.data_buf);
	pir_buf_free(&m.func_buf);
	free(m.syms);
	for (size_t i = 0; i < m.nsrc_str_syms; ++i) {
		free(m.src_str_syms[i]);
	}
	free(m.src_str_syms);
	free(m.init_funcs);
	free(m.fini_funcs);
}
