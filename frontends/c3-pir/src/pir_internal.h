/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef C3_PIR_INTERNAL_H
#define C3_PIR_INTERNAL_H

#include "compiler/codegen_internal.h"
#include "pir_bridge_common.h"
#include <inttypes.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Dynamic text buffer (backed by frontends/common/pir_bridge_common.h)
 * ========================================================================= */

typedef PirCommonBuf PirBuf;

static inline void pir_buf_init(PirBuf *b) { pir_cbuf_init(b); }
static inline void pir_buf_free(PirBuf *b) { pir_cbuf_free(b); }
static inline void pir_buf_clear(PirBuf *b)
{
	b->len = 0;
	if (b->data) b->data[0] = '\0';
}
static inline void pir_buf_reserve(PirBuf *b, size_t extra) { pir_cbuf_reserve(b, extra); }
static inline void pir_buf_append_n(PirBuf *b, const char *s, size_t n) { if (s) pir_cbuf_putn(b, s, n); }
static inline void pir_buf_append(PirBuf *b, const char *s) { pir_cbuf_puts(b, s); }
static inline void pir_buf_append_char(PirBuf *b, char ch) { pir_cbuf_putc(b, ch); }
static inline void pir_buf_vprintf(PirBuf *b, const char *fmt, va_list ap) { pir_cbuf_vprintf(b, fmt, ap); }
static inline void pir_buf_printf(PirBuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static inline void pir_buf_printf(PirBuf *b, const char *fmt, ...)
{
	va_list ap;
	va_start(ap, fmt);
	pir_cbuf_vprintf(b, fmt, ap);
	va_end(ap);
}

/* =========================================================================
 * Driver <-> c_gen bridge configuration
 * ========================================================================= */

typedef struct {
	const char *target_triple;
	char arch[32];
	bool emit_debug_loc;
	bool interp_mode;
	bool strip_unused;
	int ptr_bytes;
	int ptr_align;
	int c_int_bytes;
	bool is_big_endian;
	PirBuf output;
	bool generated;
	bool had_error;
} PirBridgeConfig;

extern PirBridgeConfig g_pir_bridge;

/* Target info queried from `pirc --print-target-info` */
typedef PirCommonTargetInfo PirTargetInfo;

/* Target triple querying & mapping */
bool pir_query_target_info(const char *pirc_path, const char *req_triple, PirTargetInfo *out);
ArchOsTarget pir_target_info_to_arch_os(const PirTargetInfo *info);
ArchOsTarget pir_target_to_arch_os(const char *triple);
const char *pir_default_host_triple(void);
void pir_type_setup_hook(PlatformTarget *target);

/* =========================================================================
 * SSA Value representation
 * ========================================================================= */

typedef struct {
	int reg;           /* %v<reg> (0 = void/none) */
	Type *type;        /* Lowered C3 type */
	bool is_addr;      /* true: %v<reg> is ptr to storage of `type`; false: scalar SSA value */
	int fault_reg;     /* Optional fault reg (0 = non-optional) */
	bool fault_is_addr;/* true if fault_reg is ptr to a `ptr` slot */
	size_t align;      /* Known alignment when is_addr (0 = natural alignment of type) */
} PirVal;

static inline PirVal pir_val_void(void)
{
	return (PirVal){ .reg = 0, .type = type_void, .is_addr = false, .fault_reg = 0, .fault_is_addr = false, .align = 0 };
}

static inline size_t pir_min_align(size_t a, size_t b)
{
	if (a == 0) return b;
	if (b == 0) return a;
	return a < b ? a : b;
}

static inline size_t pir_gcd_pow2(size_t base_align, size_t offset)
{
	if (base_align == 0) base_align = 1;
	if (offset == 0) return base_align;
	size_t off_pow2 = offset & (~offset + 1);
	return base_align < off_pow2 ? base_align : off_pow2;
}

/* Active optional catch target for short-circuiting fault propagation */
typedef struct {
	int catch_lbl;   /* 0 = no active catch target */
	int fault_slot;  /* ptr slot of type `ptr` for fault (0 = discard fault) */
} PirCatch;

/* Side-table control-flow codegen metadata per AST statement (avoids mutating AST unions) */
typedef struct {
	int exit_lbl;
	int continue_lbl;
	int retry_lbl;
	int cond_slot;
	Type *cond_type;
} PirAstCF;

/* =========================================================================
 * Per-function codegen state
 * ========================================================================= */

typedef struct {
	Decl *decl;
	int slot_reg;       /* alloca ptr reg */
	int fault_slot_reg; /* alloca ptr reg for optional fault (0 if non-optional) */
	Type *type;
	const char *static_global_name; /* non-NULL if static local */
} PirLocalInfo;

typedef struct PirFunc {
	struct PirContext *ctx;
	Decl *decl;
	const char *sym_name;
	Type *ret_type;         /* Original (possibly optional) return type */
	Type *ret_lowered;      /* Lowered return type */
	bool ret_is_optional;
	bool ret_is_retbuf;     /* true if C-ABI aggregate returned via %retbuf */
	int retbuf_reg;         /* parameter 0 reg if ret_is_retbuf */

	PirBuf alloca_buf;      /* Instructions spliced at top of .entry */
	PirBuf body_buf;        /* Rest of .entry and subsequent blocks */

	int next_reg;
	int next_lbl;
	bool block_live;

	/* Control flow / macro targets */
	int break_lbl;
	int continue_lbl;
	int macro_ret_slot;
	int macro_fault_slot;
	Type *macro_ret_type;
	int macro_exit_lbl;

	PirVal retval;
	PirCatch active_catch;

	/* Debug loc deduplication & structured debug scope */
	const char *dbg_sp_name;
	int dbg_file_id;
	int dbg_line;
	int last_dbg_file;
	int last_dbg_line;
	int last_dbg_col;

	/* Local variable tables (Decl* -> PirLocalInfo*) & control-flow side table (Ast* -> PirAstCF*) */
	HTable locals;
	HTable ast_cf;
} PirFunc;

/* =========================================================================
 * Module-wide PIR context
 * ========================================================================= */

typedef struct PirContext {
	const char *target_triple;
	char arch[32];
	bool emit_debug_loc;
	bool interp_mode;
	bool is_big_endian;
	int ptr_bytes;
	int ptr_align;
	int c_int_bytes;
	const char *iptr_ty; /* "i64", "i32", or "i16" */

	PirBuf files_buf;
	PirBuf dbg_buf;
	PirBuf types_buf;
	PirBuf sigs_buf;
	PirBuf externs_buf;
	PirBuf rodata_buf;
	PirBuf globals_buf;
	PirBuf funcs_buf;

	int next_str_id;
	int next_anon_id;
	int next_sig_id;
	int next_file_id;
	int next_dbg_id;
	bool dbg_cu_emitted;

	HTable dbg_base_types;     /* key -> const char* dbg type id (with leading !) */

	HTable decl_names;
	HTable type_names;         /* Type* -> const char* PIR agg name (without @) */
	HTable emitted_types;      /* name -> 1 */
	HTable emitted_sigs;       /* sig_body -> sig_name (without @) */
	HTable emitted_externs;    /* sym -> 1 */
	HTable defined_funcs;      /* sym -> 1 */
	HTable defined_globals;    /* sym -> 1 */
	HTable emitted_faults;     /* fault_sym -> 1 */
	HTable emitted_typeids;    /* typeid_sym -> 1 */
	HTable needed_typeids;     /* typeid_sym -> 1 */
	Type **needed_typeids_vec;
	HTable emitted_dyn_funcs;  /* dyn_sym -> 1 */
	Decl **needed_dyn_funcs;
	HTable emitted_enum_assoc; /* sym -> 1 */
	HTable file_ids;           /* (void*)(uintptr_t)(file_id + 1) -> (void*)(uintptr_t)(pir_fid + 1) */
	HTable static_local_names; /* Decl* -> const char* */
	Decl **static_local_decls;

	bool has_main;
	Decl **runtime_init_vars;
	Decl **init_funcs;
	Decl **fini_funcs;
	bool need_type_matches;
	bool need_slice_eq;
	bool need_c3_panic;
} PirContext;

static inline const char *pir_c_int_ty(const PirContext *ctx)
{
	return (ctx && ctx->c_int_bytes == 2) ? "i16" : "i32";
}

/* =========================================================================
 * Formatting / writer helpers (pir_writer.c)
 * ========================================================================= */

const char *pir_intern(const char *s);
const char *pir_sanitize_ident(const char *s);
void pir_emit_sym(PirBuf *b, const char *sym);
void pir_emit_quoted_bytes(PirBuf *b, const uint8_t *bytes, size_t len);
uint16_t pir_float_to_f16_bits(float f);
uint16_t pir_float_to_bf16_bits(float f);
void pir_emit_float_bits(PirBuf *b, double val, TypeKind kind);
int pir_register_file(PirContext *ctx, FileId file_id);
int pir_ensure_default_file(PirContext *ctx);
void pir_emit_loc(PirFunc *f, SourceLocId loc);
void pir_dbg_init_cu(PirContext *ctx);
const char *pir_dbg_type_ref(PirContext *ctx, Type *t);
const char *pir_dbg_emit_proc(PirContext *ctx, Decl *fn, const char *sym, int *out_fid, int *out_line);
void pir_dbg_emit_var(PirFunc *f, Decl *decl, int slot_reg, int arg_idx);

/* =========================================================================
 * Type system, ABI & metadata (pir_types.c)
 * ========================================================================= */

Decl *pir_decl_unwrap(Decl *decl);
bool pir_valid_type(Type *t);
Type *pir_unwrap_alias(Type *t);
Type *pir_lower_type(Type *t);
Type *pir_decl_type(Decl *d);
Type *pir_expr_type(Expr *e);
bool pir_type_is_resolved(Type *t);
size_t pir_type_size(Type *t);
size_t pir_type_align(Type *t);
bool pir_type_is_aggregate(Type *t);
bool pir_type_is_scalar_int(Type *t);
bool pir_type_is_scalar_float(Type *t);
bool pir_type_is_ptr_like(Type *t);
bool pir_type_is_any(Type *t);
bool pir_type_is_vec_or_arr(Type *t);
bool pir_type_is_native_vec(Type *t);
const char *pir_native_vec_str(Type *t);
const char *pir_vec_mask_str(Type *t);
Type *pir_vec_mask_elem_type(Type *t);
bool pir_type_is_zst(Type *t);

const char *pir_scalar_type_str(PirContext *ctx, Type *t);
const char *pir_small_int_ext_name(Type *t);
const char *pir_small_int_ext_attr(PirContext *ctx, Type *t);
const char *pir_agg_type_name(PirContext *ctx, Type *t);
const char *pir_type_ref(PirContext *ctx, Type *t);
const char *pir_zero_scalar_lit(PirContext *ctx, Type *t);

const char *pir_decl_sym(PirContext *ctx, Decl *decl);
const char *pir_decl_link_sym(PirContext *ctx, Decl *decl);
const char *pir_enum_assoc_sym(PirContext *ctx, Decl *enum_decl, Decl *param);
const char *pir_fault_sym(PirContext *ctx, Decl *fault_decl);
const char *pir_fault_slot_sym(const char *var_sym);
const char *pir_typeid_sym(PirContext *ctx, Type *t);
void pir_record_needed_typeid(PirContext *ctx, Type *t);
int pir_type_introspect_kind(Type *t);
Type *pir_method_target_type(Decl *m);
bool pir_type_can_memcmp_eq(Type *t);

/* Signatures and extern declarations */
void pir_emit_retbuf_param(PirContext *ctx, PirBuf *b, Type *ret_type, const char *name);
void pir_emit_param_decl(PirContext *ctx, PirBuf *b, Type *pt, Decl *pd, const char *name);
const char *pir_ensure_sig(PirContext *ctx, Signature *sig, bool is_varargs_override);
const char *pir_ensure_sig_from_types(PirContext *ctx, Type *rtype, Type **param_types, int param_count, bool is_variadic);
void pir_ensure_extern_func(PirContext *ctx, Decl *fn);
void pir_ensure_extern_c_func(PirContext *ctx, const char *name, const char *sig_text);
void pir_ensure_memcmp_extern(PirContext *ctx);
void pir_ensure_extern_global(PirContext *ctx, Decl *var);

/* Built-in type declarations & helper metadata emission */
void pir_emit_builtin_types(PirContext *ctx);
void pir_emit_all_typeids_and_faults(PirContext *ctx);

/* =========================================================================
 * Module / globals / initializers / dynamic dispatch (pir_module.c)
 * ========================================================================= */

bool pir_is_file_global(Decl *decl);
bool pir_decl_is_live(Decl *d);
bool pir_can_static_init(Expr *expr);
const char *pir_intern_string_global(PirContext *ctx, const uint8_t *bytes, size_t len, bool nul_term);
const char *pir_emit_const_data_blob(PirContext *ctx, Expr *expr, Type *type);
const char *pir_static_local_sym(PirContext *ctx, Decl *decl);
void pir_emit_global_def(PirContext *ctx, Decl *var, const char *override_sym, bool force_private);
const char *pir_ensure_dyn_dispatcher(PirContext *ctx, Decl *dyn_fn);
const char *pir_ensure_dyn_resolver(PirContext *ctx, Decl *dyn_fn);
void pir_emit_module_all(PirContext *ctx, Module **modules, int module_count);

/* =========================================================================
 * Function & statement codegen (pir_stmt.c)
 * ========================================================================= */

int pir_new_reg(PirFunc *f);
int pir_new_lbl(PirFunc *f);
void pir_emit_label(PirFunc *f, int lbl);
void pir_emit_jmp(PirFunc *f, int lbl);
void pir_emit_br(PirFunc *f, int cond_reg, int true_lbl, int false_lbl);

int pir_alloca_type(PirFunc *f, Type *t, size_t align_override);
int pir_alloca_bytes(PirFunc *f, size_t bytes, size_t align);
void pir_emit_zero_mem(PirFunc *f, int ptr_reg, size_t bytes, size_t align);
void pir_emit_memcpy(PirFunc *f, int dst_reg, int src_reg, size_t bytes, size_t align);
void pir_emit_memmove(PirFunc *f, int dst_reg, int src_reg, size_t bytes, size_t align);
void pir_free_htable_values(HTable *ht);
int pir_emit_ptr_offset(PirFunc *f, int base_reg, int64_t byte_offset);
int pir_emit_ptr_add_reg(PirFunc *f, int base_reg, int byte_off_reg);
int pir_emit_load_scalar(PirFunc *f, int ptr_reg, Type *t, size_t align_override);
void pir_emit_store_scalar(PirFunc *f, int val_reg, int ptr_reg, Type *t, size_t align_override);
int pir_emit_zero_val(PirFunc *f, Type *t);

int pir_load_current_fault(PirFunc *f);
void pir_store_current_fault(PirFunc *f, int fault_reg);
void pir_clear_current_fault(PirFunc *f);
int pir_load_val_fault(PirFunc *f, PirVal v);
void pir_emit_optional_jump(PirFunc *f, int fault_reg, bool is_always_fault);

PirVal pir_rvalue(PirFunc *f, PirVal v);
PirVal pir_to_addr(PirFunc *f, PirVal v);
int pir_to_bool_i8(PirFunc *f, PirVal v);
PirVal pir_coerce_scalar(PirFunc *f, PirVal v, Type *dst_type);
void pir_store_value_to_slot_aligned(PirFunc *f, int dst_ptr, Type *dst_type, PirVal src, size_t dst_align);
void pir_store_value_to_slot(PirFunc *f, int dst_ptr, Type *dst_type, PirVal src);

PirLocalInfo *pir_get_or_create_local(PirFunc *f, Decl *decl);
PirLocalInfo *pir_get_or_create_local_arg(PirFunc *f, Decl *decl, int arg_idx);
void pir_emit_local_decl(PirFunc *f, Decl *decl, PirVal *out);
void pir_emit_check_fault_and_return(PirFunc *f, Expr *rethrow_expr);
void pir_emit_stmt(PirFunc *f, Ast *stmt);
void pir_emit_stmt_chain(PirFunc *f, AstId current);
void pir_emit_function_def(PirContext *ctx, Decl *fn);
void pir_emit_panic(PirFunc *f, const char *message, SourceLocId loc);

/* =========================================================================
 * Expression, lvalue & builtin codegen (pir_expr.c, pir_builtins.c)
 * ========================================================================= */

void pir_emit_expr(PirFunc *f, Expr *expr, PirVal *out);
void pir_emit_ignored_expr(PirFunc *f, Expr *expr);
void pir_emit_lvalue_addr(PirFunc *f, Expr *expr, PirVal *out);
void pir_emit_lvalue_assign(PirFunc *f, Expr *lhs, PirVal *pre_addr, PirVal rhs, BinaryOp op, PirVal *out);
void pir_emit_builtin_call(PirFunc *f, Expr *expr, PirVal *out);
int pir_emit_value_eq(PirFunc *f, Type *t, PirVal lv, PirVal rv);
bool pir_find_member_offset_rec(Decl *parent_decl, Decl *member, int64_t *out_off, Decl **out_bs);
Decl *pir_struct_decl_from_type(Type *t);

/* Bitstruct helpers */
bool pir_is_bitstruct_array(Type *type, Decl **out_decl);
bool pir_is_bitstruct_big_endian(PirContext *ctx, Decl *d);
bool pir_is_bitstruct_requires_byteswap(PirContext *ctx, Decl *d);
void pir_get_bitstruct_member_bits(Decl *m, int *out_start, int *out_end);
int pir_bswap_scalar_reg(PirFunc *f, int val_reg, Type *t);

#endif /* C3_PIR_INTERNAL_H */
