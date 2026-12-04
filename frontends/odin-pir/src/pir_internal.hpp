/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * odin-pir: Shared internal definitions for the Odin checked-AST -> PIR v1.0.0 HIR backend.
 * Included inside the unity build after unmodified upstream Odin frontend headers/sources.
 */

#ifndef ODIN_PIR_INTERNAL_HPP
#define ODIN_PIR_INTERNAL_HPP

#include <cinttypes>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <string>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <algorithm>

/* =========================================================================
 * Growable text buffer
 * ========================================================================= */

struct PirBuf {
	char  *data = nullptr;
	size_t len  = 0;
	size_t cap  = 0;
};

static void pir_buf_init(PirBuf *b);
static void pir_buf_free(PirBuf *b);
static void pir_buf_clear(PirBuf *b);
static void pir_buf_reserve(PirBuf *b, size_t extra);
static void pir_buf_putn(PirBuf *b, const char *s, size_t n);
static void pir_buf_puts(PirBuf *b, const char *s);
static void pir_buf_putc(PirBuf *b, char c);
static void pir_buf_printf(PirBuf *b, const char *fmt, ...) __attribute__((format(printf, 2, 3)));
static void pir_buf_vprintf(PirBuf *b, const char *fmt, va_list ap);

/* PIR lexical formatting helpers */
static void pir_buf_sym(PirBuf *b, const char *name);
static void pir_buf_sym_str(PirBuf *b, const std::string &name);
static void pir_buf_quoted_bytes(PirBuf *b, const uint8_t *bytes, size_t len);
static void pir_buf_quoted_str(PirBuf *b, const char *s);
static std::string pir_format_f32_hex(float v);
static std::string pir_format_f64_hex(double v);
static std::string pir_format_f16_hex(uint16_t bits);
static uint16_t pir_f32_to_f16_bits(float f);
static float    pir_f16_bits_to_f32(uint16_t h);

/* =========================================================================
 * Target information queried from `pirc --print-target-info`
 * ========================================================================= */

struct PirTargetInfo {
	char triple[128]     = {};
	char arch[32]        = {};
	char os[32]          = {};
	char abi[32]         = {};
	char obj_format[16]  = {};
	char pal[16]         = {};
	int  ptr_bytes       = 8;
	int  ptr_align       = 8;
	int  c_int_bytes     = 4;
	bool is_big_endian   = false;
};

struct PirConfig {
	std::string target_triple;
	PirTargetInfo target_info;
	bool emit_debug_loc  = false;
	bool interp_mode     = false;
	bool no_bounds_check = false;
	bool no_entry_point  = false;
	bool freestanding    = false;
};

static bool pir_query_target_info(const char *pirc_path, const char *req_triple, PirTargetInfo *out);
static const char *pir_default_host_triple(void);
static TargetMetrics *pir_target_info_to_odin_metrics(const PirTargetInfo *info);

/* =========================================================================
 * PIR Value & Address representations
 * ========================================================================= */

struct PirVal {
	int     reg       = 0;        /* %v<reg> (0 = void / none) */
	Type   *type      = nullptr;  /* Odin semantic type */
	bool    is_addr   = false;    /* true: %v<reg> is ptr to storage of `type`; false: scalar SSA value */
	int64_t mem_align = 0;        /* 0 = natural type alignment; >0 = explicit alignment (e.g. 1 for #packed) */
};

static inline PirVal pir_val_void(void) {
	return PirVal{0, nullptr, false, 0};
}

static inline PirVal pir_val_scalar(int reg, Type *t) {
	return PirVal{reg, t, false, 0};
}

static inline PirVal pir_val_addr(int reg, Type *t, int64_t align = 0) {
	return PirVal{reg, t, true, align};
}

/* =========================================================================
 * Static data relocation & constant blob builder
 * ========================================================================= */

struct PirReloc {
	size_t      offset = 0;   /* Byte offset within blob */
	std::string sym;          /* Target PIR symbol name (without @) */
	int64_t     addend = 0;   /* Constant byte addend */
};

struct PirConstBlob {
	std::vector<uint8_t>  bytes;
	std::vector<PirReloc> relocs;
};

/* =========================================================================
 * Loop / Switch / Defer / Scope tracking inside a function
 * ========================================================================= */

struct PirDeferItem {
	Ast  *stmt        = nullptr; /* Statement inside `defer ...` */
	int   scope_depth = 0;
};

struct PirBreakTarget {
	Ast        *label_ast      = nullptr; /* Optional Ast_Ident label */
	std::string label_name;
	std::string break_lbl;
	std::string continue_lbl;  /* Empty for switch / block */
	int         defer_depth    = 0;
	bool        is_loop        = false;
};

/* =========================================================================
 * Per-function codegen state
 * ========================================================================= */

struct PirFunc {
	struct PirGen *gen = nullptr;
	Entity        *entity = nullptr;      /* Procedure entity (or nullptr for synthetic) */
	Type          *proc_type = nullptr;   /* Type_Proc */
	std::string    sym_name;              /* PIR symbol name (without @) */
	bool           has_context_param = false;
	bool           ret_is_retbuf     = false; /* Single aggregate return via C-ABI retbuf(@T) */
	bool           ret_is_sret_ptr   = false; /* Multi-value return via hidden ptr out-param */
	int            ret_ptr_reg       = 0;     /* Reg of retbuf or sret ptr */
	int            ctx_param_reg     = 0;     /* Reg of implicit __context param (ptr) */
	int            ctx_slot_reg      = 0;     /* Local alloca holding copy of context (mutable) */
	Type          *ret_single_type   = nullptr;
	Type          *ret_tuple_type    = nullptr; /* Type_Tuple if multi-return */

	PirBuf alloca_buf;     /* All entry-block allocas hoisted here */
	PirBuf body_buf;       /* Function body after entry allocas */

	int next_reg  = 1;     /* Next %v<n> */
	int next_lbl  = 1;     /* Next .L<n> */
	bool terminated = false;

	int last_dbg_file = -1;
	int last_dbg_line = -1;

	/* Local variable entity -> alloca ptr reg (or static global symbol) */
	std::unordered_map<Entity *, int>         local_slots;
	std::unordered_map<Entity *, std::string> local_statics;
	/* Named return values -> local alloca slots */
	std::vector<Entity *>                     named_results;
	std::vector<int>                          result_slots;

	/* Lexical defer stack & control-flow target stack */
	int                         scope_depth = 0;
	std::vector<PirDeferItem>   defers;
	std::vector<PirBreakTarget> break_targets;

	/* Switch fallthrough target (next case body label) */
	std::string fallthrough_lbl;
	int         fallthrough_defer_depth = 0;

	/* Active `or_return` / `or_break` / `or_continue` tracking */
	int temp_counter = 0;
};

/* =========================================================================
 * Whole-module PIR generator context
 * ========================================================================= */

struct PirGen {
	Checker     *checker = nullptr;
	CheckerInfo *info    = nullptr;
	PirConfig    cfg;

	/* Output streams assembled in clean deterministic order */
	PirBuf header_buf;     /* target, file directives */
	PirBuf type_buf;       /* type @... = ... */
	PirBuf sig_buf;        /* sig @... = ... */
	PirBuf extern_buf;     /* extern func / extern global */
	PirBuf data_buf;       /* data / global / tls */
	PirBuf func_buf;       /* func definitions */

	/* Type lowering cache */
	std::unordered_map<Type *, std::string> type_sym_cache;
	std::unordered_set<std::string>         emitted_types;
	int                                     next_type_id = 0;

	/* Signature deduplication cache */
	std::unordered_map<std::string, std::string> sig_cache;
	int                                          next_sig_id = 0;

	/* Entity symbol name cache */
	std::unordered_map<Entity *, std::string> entity_names;
	std::unordered_set<std::string>           used_sym_names;
	std::unordered_set<std::string>           emitted_externs;
	std::unordered_set<std::string>           emitted_globals;
	std::unordered_set<std::string>           emitted_funcs;

	/* Constant string / anon data deduplication */
	std::unordered_map<std::string, std::string> cstr_cache;
	std::unordered_map<std::string, std::string> raw_str_cache;
	int                                          next_anon_id = 0;

	/* Source file -> PIR file id */
	std::unordered_map<AstFile *, int> file_ids;
	int                                next_file_id = 0;

	/* Collected entities to emit */
	std::vector<Entity *> globals_to_emit;
	std::vector<Entity *> dynamic_init_globals;
	std::vector<Entity *> procs_to_emit;
	std::unordered_set<Entity *> proc_queued;

	/* Foreign libraries requested by foreign import blocks */
	std::vector<std::string> foreign_libs;
	std::unordered_set<std::string> foreign_lib_set;

	/* Runtime type_table metadata */
	bool        emitted_type_info_table = false;
	std::string type_info_data_sym;
	int64_t     type_info_count = 0;

	bool had_error = false;
};

/* =========================================================================
 * Type classification & PIR type lowering (pir_types.cpp)
 * ========================================================================= */

static Type *pir_strip_named(Type *t);
static bool  pir_type_is_zero_sized(Type *t);
static bool  pir_type_is_scalar_ssa(Type *t);
static bool  pir_type_is_aggregate(Type *t);
static bool  pir_type_is_signed_int(Type *t);
static bool  pir_type_is_unsigned_int(Type *t);
static bool  pir_type_is_float(Type *t);
static bool  pir_type_is_bool(Type *t);
static bool  pir_type_is_endian_swapped(PirGen *g, Type *t);
static int64_t pir_type_size(Type *t);
static int64_t pir_type_align(Type *t);
static const char *pir_scalar_type_name(PirGen *g, Type *t);
static const char *pir_int_type_for_size(int64_t sz);
static const char *pir_ptr_int_type(PirGen *g);
static std::string pir_emit_agg_type(PirGen *g, Type *t);
static std::string pir_emit_tuple_type(PirGen *g, Type *tuple_t);
static std::string pir_emit_proc_sig(PirGen *g, Type *proc_t, bool *out_retbuf = nullptr, bool *out_sret = nullptr);
static int64_t pir_union_variant_index(Type *u, Type *v);
static bool pir_proc_uses_context(Type *proc_t);
static bool pir_proc_is_c_abi(Type *proc_t);

/* =========================================================================
 * Constant & global & type_info emission (pir_const.cpp)
 * ========================================================================= */

static std::string pir_intern_bytes(PirGen *g, const uint8_t *data, size_t len, bool nul_term);
static std::string pir_intern_cstr(PirGen *g, const char *s, size_t len);
static std::string pir_intern_raw_str(PirGen *g, const uint8_t *s, size_t len);
static void pir_emit_blob_decl(PirGen *g, const char *linkage, const char *kind,
                               const std::string &sym, int64_t align, const PirConstBlob &blob);
static bool pir_exact_value_to_i64(ExactValue const &v, int64_t *out);
static bool pir_exact_value_to_u64(ExactValue const &v, uint64_t *out);
static bool pir_exact_value_to_f64(ExactValue const &v, double *out);
static bool pir_exact_value_to_i128(ExactValue const &v, uint64_t *lo, uint64_t *hi);
static bool pir_eval_const_blob(PirGen *g, Ast *expr, Type *target_type, PirConstBlob *blob, size_t base_off);
static bool pir_serialize_exact_value(PirGen *g, ExactValue const &v, Type *target_type, PirConstBlob *blob, size_t base_off);
static bool pir_can_static_init(PirGen *g, Ast *expr, Type *target_type);
static void pir_emit_type_info_tables(PirGen *g);

/* =========================================================================
 * Function helpers & statement/expression/builtin codegen
 * ========================================================================= */

static int  pir_fresh_reg(PirFunc *f);
static std::string pir_fresh_lbl(PirFunc *f, const char *prefix);
static void pir_emit_label(PirFunc *f, const std::string &lbl);
static void pir_emit_fallthrough(PirFunc *f, const std::string &lbl);
static int  pir_alloca_bytes(PirFunc *f, int64_t size, int64_t align);
static int  pir_alloca_type(PirFunc *f, Type *t);
static void pir_emit_loc(PirFunc *f, Ast *node);
static void pir_emit_zero_mem(PirFunc *f, int dst_ptr, int64_t size, int64_t align);
static void pir_emit_copy_mem(PirFunc *f, int dst_ptr, int src_ptr, int64_t size, int64_t align);
static int  pir_emit_ptr_add_const(PirFunc *f, int base_ptr, int64_t offset);
static int  pir_emit_ptr_add_reg(PirFunc *f, int base_ptr, int idx_reg, Type *idx_type, int64_t elem_size);
static int  pir_emit_const_int(PirFunc *f, const char *ity, int64_t val);
static int  pir_emit_const_uint(PirFunc *f, const char *ity, uint64_t val);
static int  pir_emit_const_f64(PirFunc *f, Type *ft, double val);
static int  pir_emit_const_null(PirFunc *f);
static int  pir_emit_load_scalar(PirFunc *f, int ptr_reg, Type *t, bool is_volatile = false, int64_t align_override = 0);
static void pir_emit_store_scalar(PirFunc *f, int val_reg, int ptr_reg, Type *t, bool is_volatile = false, int64_t align_override = 0);
static PirVal pir_load_if_addr(PirFunc *f, PirVal v);
static int    pir_ensure_addr(PirFunc *f, PirVal v);
static void   pir_store_val_to_addr(PirFunc *f, PirVal v, int dst_ptr, Type *dst_type, int64_t align_override = 0);
static PirVal pir_emit_conv(PirFunc *f, PirVal src, Type *dst_type);
static int    pir_emit_to_bool_i8(PirFunc *f, PirVal v);
static PirVal pir_emit_endian_swap_if_needed(PirFunc *f, PirVal v, bool to_native);
static int    pir_emit_int_resize(PirFunc *f, int reg, Type *src_t, const char *dst_ty, bool is_signed);

/* Expression & statement entry points */
static PirVal pir_emit_expr(PirFunc *f, Ast *expr, Type *hint_type = nullptr);
static PirVal pir_emit_addr(PirFunc *f, Ast *expr);
static void   pir_emit_expr_into(PirFunc *f, Ast *expr, int dst_ptr, Type *dst_type);
static PirVal pir_emit_builtin_call(PirFunc *f, AstCallExpr *ce, BuiltinProcId id, Type *ret_type);
static void   pir_emit_stmt(PirFunc *f, Ast *stmt);
static void   pir_emit_stmt_list(PirFunc *f, Slice<Ast *> stmts);
static void   pir_emit_defers_down_to(PirFunc *f, int target_depth);
static void   pir_emit_proc_body(PirGen *g, Entity *e);
static std::string pir_entity_sym(PirGen *g, Entity *e);
static void   pir_ensure_proc_declared(PirGen *g, Entity *e);
static void   pir_ensure_global_declared(PirGen *g, Entity *e);
static void   pir_emit_extern_libc(PirGen *g, const char *name, const std::string &sig_str);
static int    pir_emit_source_code_location(PirFunc *f, Ast *node);

/* Module generation entry point */
static bool pir_generate_module(PirGen *g, Checker *checker, PirBuf *out_pir);

#endif /* ODIN_PIR_INTERNAL_HPP */
