/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "pir_internal.h"
#include <math.h>

/* =========================================================================
 * Byte-exact static data image + relocations
 * ========================================================================= */

typedef struct {
	size_t offset;
	const char *sym;
	int64_t addend;
} PirReloc;

typedef struct {
	uint8_t *bytes;
	size_t size;
	PirReloc *relocs;
	size_t reloc_len;
	size_t reloc_cap;
	bool big_endian;
	int ptr_bytes;
} PirDataImage;

static void img_init(PirDataImage *img, size_t size, int ptr_bytes, bool big_endian)
{
	img->size       = size;
	img->bytes      = size > 0 ? (uint8_t *)calloc(size, 1) : NULL;
	img->relocs     = NULL;
	img->reloc_len  = 0;
	img->reloc_cap  = 0;
	img->big_endian = big_endian;
	img->ptr_bytes  = ptr_bytes;
}

static void img_free(PirDataImage *img)
{
	free(img->bytes);
	free(img->relocs);
}

static void img_write_u64_sized(PirDataImage *img, size_t off, uint64_t val, size_t nbytes)
{
	if (!img->bytes || off + nbytes > img->size) return;
	for (size_t i = 0; i < nbytes; i++)
	{
		size_t idx = img->big_endian ? (off + nbytes - 1 - i) : (off + i);
		img->bytes[idx] = (uint8_t)((val >> (i * 8)) & 0xffu);
	}
}

static void img_write_i128(PirDataImage *img, size_t off, uint64_t lo, uint64_t hi)
{
	if (!img->bytes || off + 16 > img->size) return;
	if (img->big_endian)
	{
		img_write_u64_sized(img, off, hi, 8);
		img_write_u64_sized(img, off + 8, lo, 8);
	}
	else
	{
		img_write_u64_sized(img, off, lo, 8);
		img_write_u64_sized(img, off + 8, hi, 8);
	}
}

static void img_add_reloc(PirDataImage *img, size_t off, const char *sym, int64_t addend)
{
	if (!sym || off + (size_t)img->ptr_bytes > img->size) return;
	/* Overwrite any existing relocation at the same offset (e.g. designated init) */
	for (size_t i = 0; i < img->reloc_len; i++)
	{
		if (img->relocs[i].offset == off)
		{
			img->relocs[i].sym    = sym;
			img->relocs[i].addend = addend;
			return;
		}
	}
	if (img->reloc_len >= img->reloc_cap)
	{
		size_t nc   = img->reloc_cap ? img->reloc_cap * 2 : 8;
		img->relocs = (PirReloc *)realloc(img->relocs, nc * sizeof(PirReloc));
		img->reloc_cap = nc;
	}
	img->relocs[img->reloc_len++] = (PirReloc){ .offset = off, .sym = sym, .addend = addend };
}

static int cmp_reloc(const void *a, const void *b)
{
	const PirReloc *ra = (const PirReloc *)a;
	const PirReloc *rb = (const PirReloc *)b;
	if (ra->offset < rb->offset) return -1;
	if (ra->offset > rb->offset) return 1;
	return 0;
}

static bool img_is_all_zero(const PirDataImage *img)
{
	if (img->reloc_len > 0) return false;
	for (size_t i = 0; i < img->size; i++)
	{
		if (img->bytes[i] != 0) return false;
	}
	return true;
}

static bool is_printable_ascii_run(const uint8_t *bytes, size_t pos, size_t limit, size_t *out_end)
{
	size_t run = pos;
	while (run < limit && (run - pos) < 64 && bytes[run] >= 0x20 && bytes[run] < 0x7f)
	{
		run++;
	}
	if (run - pos >= 4)
	{
		*out_end = run;
		return true;
	}
	return false;
}

static void img_emit_data_items(PirBuf *b, PirDataImage *img)
{
	if (img->reloc_len > 1)
	{
		qsort(img->relocs, img->reloc_len, sizeof(PirReloc), cmp_reloc);
	}
	if (img->size == 0)
	{
		pir_buf_append(b, "    .zero 1\n");
		return;
	}
	size_t pos  = 0;
	size_t ridx = 0;
	while (pos < img->size)
	{
		if (ridx < img->reloc_len && img->relocs[ridx].offset == pos)
		{
			pir_buf_append(b, "    .ptr ");
			pir_emit_sym(b, img->relocs[ridx].sym);
			if (img->relocs[ridx].addend > 0)
			{
				pir_buf_printf(b, " + %" PRId64, img->relocs[ridx].addend);
			}
			else if (img->relocs[ridx].addend < 0)
			{
				pir_buf_printf(b, " - %" PRIu64, 0ULL - (uint64_t)img->relocs[ridx].addend);
			}
			pir_buf_append_char(b, '\n');
			pos += (size_t)img->ptr_bytes;
			ridx++;
			continue;
		}
		size_t limit = (ridx < img->reloc_len) ? img->relocs[ridx].offset : img->size;
		if (img->bytes[pos] == 0)
		{
			size_t z = pos;
			while (z < limit && img->bytes[z] == 0) z++;
			if (z - pos >= 4)
			{
				pir_buf_printf(b, "    .zero %zu\n", z - pos);
				pos = z;
				continue;
			}
		}
		size_t pend = pos;
		if (is_printable_ascii_run(img->bytes, pos, limit, &pend))
		{
			pir_buf_append(b, "    .bytes ");
			pir_emit_quoted_bytes(b, img->bytes + pos, pend - pos);
			pir_buf_append_char(b, '\n');
			pos = pend;
			continue;
		}
		/* Emit up to 16 raw bytes as a single `.i8 b0, b1, ...` directive */
		pir_buf_append(b, "    .i8 ");
		size_t emitted = 0;
		while (pos < limit && emitted < 16)
		{
			if (emitted > 0)
			{
				if (img->bytes[pos] == 0)
				{
					size_t z = pos;
					while (z < limit && img->bytes[z] == 0) z++;
					if (z - pos >= 4) break;
				}
				size_t ptmp = pos;
				if (is_printable_ascii_run(img->bytes, pos, limit, &ptmp)) break;
				pir_buf_append(b, ", ");
			}
			pir_buf_printf(b, "%u", (unsigned)img->bytes[pos]);
			pos++;
			emitted++;
		}
		pir_buf_append_char(b, '\n');
	}
}

/* =========================================================================
 * Live / Global / Static-Init Predicates
 * ========================================================================= */

bool pir_is_file_global(Decl *decl)
{
	if (!decl) return false;
	decl = pir_decl_unwrap(decl);
	if (!decl || decl->decl_kind != DECL_VAR) return false;
	switch (decl->var.kind)
	{
		case VARDECL_MEMBER:
		case VARDECL_BITMEMBER:
		case VARDECL_PARAM:
		case VARDECL_PARAM_EXPR:
		case VARDECL_PARAM_CT:
		case VARDECL_PARAM_CT_TYPE:
		case VARDECL_LOCAL_CT:
		case VARDECL_LOCAL_CT_TYPE:
		case VARDECL_LOCAL:
			return false;
		default:
			break;
	}
	if (decl->is_extern || decl->var.kind == VARDECL_GLOBAL) return true;
	if (decl->var.kind == VARDECL_CONST && decl->unit && decl->unit->vars)
	{
		FOREACH(Decl *, v, decl->unit->vars)
		{
			if (pir_decl_unwrap(v) == decl) return true;
		}
	}
	return false;
}

bool pir_decl_is_live(Decl *d)
{
	if (!d) return false;
	if (d->decl_kind == DECL_FUNC)
	{
		if (d->func_decl.attr_test && !compiler.build.build_test) return false;
		if (d->func_decl.attr_benchmark && !compiler.build.build_benchmark) return false;
	}
	if (strip_unused() && !d->is_live) return false;
	return true;
}

bool pir_can_static_init(Expr *expr)
{
	if (!expr) return true;
	switch (expr->expr_kind)
	{
		case EXPR_CONST:
		case EXPR_TYPEID:
		case EXPR_EMBED:
			return true;
		case EXPR_INITIALIZER_LIST:
		{
			FOREACH(Expr *, el, expr->initializer_list)
			{
				if (!pir_can_static_init(el)) return false;
			}
			return true;
		}
		case EXPR_DESIGNATED_INITIALIZER_LIST:
			if (expr->designated_init.splat && !pir_can_static_init(expr->designated_init.splat)) return false;
			FOREACH(Expr *, el, expr->designated_init.list)
			{
				if (el->expr_kind == EXPR_DESIGNATOR && el->designator_expr.value)
				{
					if (!pir_can_static_init(el->designator_expr.value)) return false;
				}
			}
			return true;
		case EXPR_COMPOUND_LITERAL:
			return pir_can_static_init(expr->expr_compound_literal.initializer);
		case EXPR_MAKE_ANY:
			return (!expr->make_any_expr.inner || pir_can_static_init(expr->make_any_expr.inner)) &&
			       (!expr->make_any_expr.typeid || pir_can_static_init(expr->make_any_expr.typeid));
		case EXPR_MAKE_SLICE:
			return (!expr->make_slice_expr.ptr || pir_can_static_init(expr->make_slice_expr.ptr));
		case EXPR_UNARY:
		{
			UnaryOp op = expr->unary_expr.operator;
			if (op == UNARYOP_ADDR || op == UNARYOP_TADDR)
			{
				Expr *inner = expr->unary_expr.expr;
				if (!inner) return false;
				if (inner->expr_kind == EXPR_IDENTIFIER || inner->expr_kind == EXPR_DECL)
				{
					Decl *d = (inner->expr_kind == EXPR_DECL) ? inner->decl_expr : pir_decl_unwrap(inner->ident_expr);
					if (d && (d->decl_kind == DECL_FUNC || pir_is_file_global(d))) return true;
				}
				return pir_can_static_init(inner);
			}
			if (op == UNARYOP_NEG || op == UNARYOP_BITNEG || op == UNARYOP_NOT || op == UNARYOP_PLUS)
			{
				return pir_can_static_init(expr->unary_expr.expr);
			}
			return false;
		}
		case EXPR_BINARY:
			return pir_can_static_init(exprptr(expr->binary_expr.left)) &&
			       pir_can_static_init(exprptr(expr->binary_expr.right));
		case EXPR_SUBSCRIPT_ADDR:
			return pir_can_static_init(exprptr(expr->subscript_expr.expr)) &&
			       pir_can_static_init(exprptr(expr->subscript_expr.index.expr));
		case EXPR_ACCESS_RESOLVED:
			return pir_can_static_init(expr->access_resolved_expr.parent);
		case EXPR_IDENTIFIER:
		{
			Decl *d = pir_decl_unwrap(expr->ident_expr);
			if (!d) return false;
			if (d->decl_kind == DECL_FUNC || d->decl_kind == DECL_ENUM_CONSTANT || d->decl_kind == DECL_FAULT) return true;
			if (d->decl_kind == DECL_VAR && d->var.kind == VARDECL_CONST && d->var.init_expr)
			{
				return pir_can_static_init(d->var.init_expr);
			}
			return pir_is_file_global(d);
		}
		case EXPR_DECL:
		{
			Decl *d = expr->decl_expr;
			if (!d) return false;
			if (d->decl_kind == DECL_FUNC || d->decl_kind == DECL_ENUM_CONSTANT || d->decl_kind == DECL_FAULT) return true;
			if (pir_is_file_global(d)) return true;
			if (d->var.init_expr) return pir_can_static_init(d->var.init_expr);
			return false;
		}
		case EXPR_RECAST:
		case EXPR_ADDR_CONVERSION:
		case EXPR_RVALUE:
		case EXPR_INT_TO_PTR:
		case EXPR_PTR_TO_INT:
		case EXPR_INT_TO_FLOAT:
		case EXPR_FLOAT_TO_INT:
		case EXPR_INT_TO_BOOL:
		case EXPR_EXT_TRUNC:
		case EXPR_SCALAR_TO_VECTOR:
		case EXPR_VECTOR_FROM_ARRAY:
		case EXPR_VECTOR_TO_ARRAY:
		case EXPR_SPLAT:
			return pir_can_static_init(expr->inner_expr);
		case EXPR_TWO:
			return pir_can_static_init(expr->two_expr.last);
		default:
			return false;
	}
}

/* =========================================================================
 * Constant Initializer Serialization into PirDataImage
 * ========================================================================= */

const char *pir_intern_string_global(PirContext *ctx, const uint8_t *bytes, size_t len, bool nul_term)
{
	const char *sym = pir_intern(str_printf("__c3_str_%d", ctx->next_str_id++));
	pir_buf_append(&ctx->rodata_buf, ".rodata ");
	pir_emit_sym(&ctx->rodata_buf, sym);
	pir_buf_append(&ctx->rodata_buf, ", align 1\n");
	if (len > 0)
	{
		pir_buf_append(&ctx->rodata_buf, "    .bytes ");
		pir_emit_quoted_bytes(&ctx->rodata_buf, bytes, len);
		if (nul_term) pir_buf_append(&ctx->rodata_buf, ", 0");
		pir_buf_append_char(&ctx->rodata_buf, '\n');
	}
	else
	{
		pir_buf_append(&ctx->rodata_buf, "    .i8 0\n");
	}
	pir_buf_append(&ctx->rodata_buf, ".enddata\n");
	return sym;
}

static bool eval_const_i64(Expr *e, int64_t *out);
static bool eval_const_ptr(PirContext *ctx, Expr *e, const char **out_sym, int64_t *out_addend);
static void fill_const_expr(PirContext *ctx, PirDataImage *img, size_t off, Type *type, Expr *expr);
static void fill_const_init(PirContext *ctx, PirDataImage *img, size_t off, Type *type, ConstInitializer *init);

static bool eval_const_i64(Expr *e, int64_t *out)
{
	if (!e) return false;
	switch (e->expr_kind)
	{
		case EXPR_CONST:
			switch (e->const_expr.const_kind)
			{
				case CONST_INTEGER: *out = int_to_i64(e->const_expr.ixx); return true;
				case CONST_BOOL:    *out = e->const_expr.b ? 1 : 0; return true;
				case CONST_ENUM:    *out = (int64_t)e->const_expr.enum_val->enum_constant.inner_ordinal; return true;
				case CONST_POINTER: *out = (int64_t)e->const_expr.ptr; return true;
				default: return false;
			}
		case EXPR_IDENTIFIER:
		{
			Decl *d = pir_decl_unwrap(e->ident_expr);
			if (!d) return false;
			if (d->decl_kind == DECL_ENUM_CONSTANT)
			{
				*out = (int64_t)d->enum_constant.inner_ordinal;
				return true;
			}
			if (d->decl_kind == DECL_VAR && d->var.kind == VARDECL_CONST && d->var.init_expr)
			{
				return eval_const_i64(d->var.init_expr, out);
			}
			return false;
		}
		case EXPR_UNARY:
		{
			int64_t v = 0;
			if (!eval_const_i64(e->unary_expr.expr, &v)) return false;
			switch (e->unary_expr.operator)
			{
				case UNARYOP_NEG:    *out = (int64_t)(0ULL - (uint64_t)v); return true;
				case UNARYOP_PLUS:   *out = v; return true;
				case UNARYOP_BITNEG: *out = ~v; return true;
				case UNARYOP_NOT:    *out = v ? 0 : 1; return true;
				default: return false;
			}
		}
		case EXPR_BINARY:
		{
			int64_t l = 0, r = 0;
			if (!eval_const_i64(exprptr(e->binary_expr.left), &l) ||
			    !eval_const_i64(exprptr(e->binary_expr.right), &r)) return false;
			Type *et = pir_expr_type(e);
			bool is_u = pir_valid_type(et) && type_is_unsigned(et);
			switch (e->binary_expr.operator)
			{
				case BINARYOP_ADD:     *out = (int64_t)((uint64_t)l + (uint64_t)r); return true;
				case BINARYOP_SUB:     *out = (int64_t)((uint64_t)l - (uint64_t)r); return true;
				case BINARYOP_MULT:    *out = (int64_t)((uint64_t)l * (uint64_t)r); return true;
				case BINARYOP_DIV:
					if (r == 0) { *out = 0; return true; }
					if (is_u) { *out = (int64_t)((uint64_t)l / (uint64_t)r); return true; }
					if (l == INT64_MIN && r == -1) { *out = INT64_MIN; return true; }
					*out = l / r;
					return true;
				case BINARYOP_MOD:
					if (r == 0) { *out = 0; return true; }
					if (is_u) { *out = (int64_t)((uint64_t)l % (uint64_t)r); return true; }
					if (l == INT64_MIN && r == -1) { *out = 0; return true; }
					*out = l % r;
					return true;
				case BINARYOP_SHL:     *out = (int64_t)((uint64_t)l << ((uint64_t)r & 63u)); return true;
				case BINARYOP_SHR:
					if (is_u) { *out = (int64_t)((uint64_t)l >> ((uint64_t)r & 63u)); return true; }
					*out = l >> ((uint64_t)r & 63u);
					return true;
				case BINARYOP_BIT_AND: *out = l & r; return true;
				case BINARYOP_BIT_OR:  *out = l | r; return true;
				case BINARYOP_BIT_XOR: *out = l ^ r; return true;
				default: return false;
			}
		}
		case EXPR_RECAST:
		case EXPR_EXT_TRUNC:
		case EXPR_RVALUE:
		case EXPR_PTR_TO_INT:
			return eval_const_i64(e->inner_expr, out);
		case EXPR_INT_TO_BOOL:
			if (!eval_const_i64(e->inner_expr, out)) return false;
			*out = (*out != 0) ? 1 : 0;
			return true;
		default:
			return false;
	}
}

static bool eval_const_ptr(PirContext *ctx, Expr *e, const char **out_sym, int64_t *out_addend)
{
	*out_sym    = NULL;
	*out_addend = 0;
	if (!e) return true;
	switch (e->expr_kind)
	{
		case EXPR_CONST:
			switch (e->const_expr.const_kind)
			{
				case CONST_POINTER:
					*out_addend = (int64_t)e->const_expr.ptr;
					return true;
				case CONST_INTEGER:
					*out_addend = int_to_i64(e->const_expr.ixx);
					return true;
				case CONST_STRING:
				case CONST_BYTES:
					*out_sym = pir_intern_string_global(ctx, (const uint8_t *)e->const_expr.bytes.ptr,
					                                    (size_t)e->const_expr.bytes.len, true);
					return true;
				case CONST_FAULT:
					*out_sym = pir_fault_sym(ctx, e->const_expr.fault);
					return true;
				case CONST_TYPEID:
					*out_sym = pir_typeid_sym(ctx, e->const_expr.typeid);
					return true;
				case CONST_REF:
					if (e->const_expr.global_ref)
					{
						Decl *d = pir_decl_unwrap(e->const_expr.global_ref);
						if (d->decl_kind == DECL_FUNC)
						{
							if (d->is_extern || !d->func_decl.body) pir_ensure_extern_func(ctx, d);
							*out_sym = pir_decl_sym(ctx, d);
						}
						else if (d->decl_kind == DECL_VAR && !pir_is_file_global(d) && d->var.is_static)
						{
							*out_sym = pir_static_local_sym(ctx, d);
						}
						else
						{
							if (d->decl_kind == DECL_VAR && d->is_extern) pir_ensure_extern_global(ctx, d);
							*out_sym = pir_decl_sym(ctx, d);
						}
						return true;
					}
					return true;
				default:
					return false;
			}
		case EXPR_TYPEID:
		{
			Type *t = e->type_expr ? e->type_expr->type : e->type;
			*out_sym = pir_typeid_sym(ctx, t ? t : type_void);
			return true;
		}
		case EXPR_IDENTIFIER:
		{
			Decl *d = pir_decl_unwrap(e->ident_expr);
			if (!d) return false;
			if (d->decl_kind == DECL_FUNC)
			{
				if (d->is_extern) pir_ensure_extern_func(ctx, d);
				*out_sym = pir_decl_sym(ctx, d);
				return true;
			}
			if (d->decl_kind == DECL_FAULT)
			{
				*out_sym = pir_fault_sym(ctx, d);
				return true;
			}
			if (d->decl_kind == DECL_VAR && d->var.kind == VARDECL_CONST && d->var.init_expr && !pir_is_file_global(d))
			{
				return eval_const_ptr(ctx, d->var.init_expr, out_sym, out_addend);
			}
			if (pir_is_file_global(d))
			{
				if (d->is_extern) pir_ensure_extern_global(ctx, d);
				*out_sym = pir_decl_sym(ctx, d);
				return true;
			}
			return false;
		}
		case EXPR_UNARY:
			if (e->unary_expr.operator == UNARYOP_ADDR || e->unary_expr.operator == UNARYOP_TADDR)
			{
				Expr *inner = e->unary_expr.expr;
				if (!inner) return false;
				if (inner->expr_kind == EXPR_IDENTIFIER || inner->expr_kind == EXPR_DECL)
				{
					Decl *d = (inner->expr_kind == EXPR_DECL) ? inner->decl_expr : pir_decl_unwrap(inner->ident_expr);
					if (d && (d->decl_kind == DECL_FUNC || pir_is_file_global(d)))
					{
						if (d->is_extern)
						{
							if (d->decl_kind == DECL_FUNC) pir_ensure_extern_func(ctx, d);
							else pir_ensure_extern_global(ctx, d);
						}
						*out_sym = pir_decl_sym(ctx, d);
						return true;
					}
				}
				if (inner->expr_kind == EXPR_ACCESS_RESOLVED)
				{
					const char *bsym = NULL;
					int64_t badd = 0;
					if (eval_const_ptr(ctx, inner->access_resolved_expr.parent, &bsym, &badd))
					{
						Decl *ref = inner->access_resolved_expr.ref;
						int64_t off = 0;
						Decl *pdecl = pir_struct_decl_from_type(inner->access_resolved_expr.parent->type);
						if (pdecl && ref && pir_find_member_offset_rec(pdecl, ref, &off, NULL))
						{
							/* Full recursive offset through anonymous nested structs/unions */
						}
						else if (ref && ref->decl_kind == DECL_VAR)
						{
							off = (int64_t)ref->offset;
						}
						*out_sym    = bsym;
						*out_addend = badd + off;
						return true;
					}
				}
				/* Materialize anonymous constant blob */
				Type *it = pir_expr_type(inner);
				*out_sym = pir_emit_const_data_blob(ctx, inner, it);
				return true;
			}
			return false;
		case EXPR_ACCESS_RESOLVED:
		{
			const char *bsym = NULL;
			int64_t badd = 0;
			if (eval_const_ptr(ctx, e->access_resolved_expr.parent, &bsym, &badd))
			{
				Decl *ref = e->access_resolved_expr.ref;
				int64_t off = 0;
				Decl *pdecl = pir_struct_decl_from_type(e->access_resolved_expr.parent->type);
				if (pdecl && ref && pir_find_member_offset_rec(pdecl, ref, &off, NULL))
				{
					/* Full recursive offset */
				}
				else if (ref && ref->decl_kind == DECL_VAR)
				{
					off = (int64_t)ref->offset;
				}
				*out_sym    = bsym;
				*out_addend = badd + off;
				return true;
			}
			return false;
		}
		case EXPR_SUBSCRIPT_ADDR:
		{
			const char *bsym = NULL;
			int64_t badd     = 0;
			int64_t idx      = 0;
			Expr *base_e     = exprptr(e->subscript_expr.expr);
			Expr *idx_e      = exprptr(e->subscript_expr.index.expr);
			if (eval_const_ptr(ctx, base_e, &bsym, &badd) && eval_const_i64(idx_e, &idx))
			{
				Type *bt = pir_expr_type(base_e);
				Type *el = (bt && pir_type_is_vec_or_arr(bt)) ? bt->array.base
				         : (bt && bt->type_kind == TYPE_POINTER ? bt->pointer : type_char);
				*out_sym    = bsym;
				*out_addend = badd + idx * (int64_t)pir_type_size(el);
				return true;
			}
			return false;
		}
		case EXPR_RECAST:
		case EXPR_ADDR_CONVERSION:
		case EXPR_RVALUE:
		case EXPR_INT_TO_PTR:
			return eval_const_ptr(ctx, e->inner_expr, out_sym, out_addend);
		default:
			return false;
	}
}

const char *pir_emit_const_data_blob(PirContext *ctx, Expr *expr, Type *type)
{
	type = pir_valid_type(type) ? pir_lower_type(type) : type_int;
	size_t sz    = pir_type_size(type);
	size_t align = pir_type_align(type);
	if (sz == 0) sz = 1;
	PirDataImage img;
	img_init(&img, sz, ctx->ptr_bytes, ctx->is_big_endian);
	fill_const_expr(ctx, &img, 0, type, expr);

	const char *sym = pir_intern(str_printf("__c3_blob_%d", ctx->next_anon_id++));
	pir_buf_append(&ctx->rodata_buf, ".rodata ");
	pir_emit_sym(&ctx->rodata_buf, sym);
	pir_buf_printf(&ctx->rodata_buf, ", align %zu\n", align);
	img_emit_data_items(&ctx->rodata_buf, &img);
	pir_buf_append(&ctx->rodata_buf, ".enddata\n");
	img_free(&img);
	return sym;
}

static uint64_t const_init_int_val(ConstInitializer *val)
{
	if (!val || val->kind != CONST_INIT_VALUE || !val->init_value) return 0;
	int64_t v = 0;
	if (eval_const_i64(val->init_value, &v)) return (uint64_t)v;
	return 0;
}

static void const_init_int128_val(ConstInitializer *val, uint64_t *lo, uint64_t *hi)
{
	*lo = 0;
	*hi = 0;
	if (!val || val->kind != CONST_INIT_VALUE || !val->init_value) return;
	Expr *e = val->init_value;
	if (e->expr_kind == EXPR_CONST && e->const_expr.const_kind == CONST_INTEGER)
	{
		*lo = e->const_expr.ixx.i.low;
		*hi = e->const_expr.ixx.i.high;
		return;
	}
	int64_t v = 0;
	if (eval_const_i64(e, &v))
	{
		*lo = (uint64_t)v;
		*hi = (v < 0) ? UINT64_MAX : 0;
	}
}

static void bitstruct_set_bytes(uint8_t *bytes, int start_bit, int end_bit, bool reverse, uint64_t lo, uint64_t hi)
{
	int bit_size = end_bit - start_bit + 1;
	for (int done = 0; done < bit_size;)
	{
		int bit         = start_bit + done;
		int byte_idx    = bit / 8;
		int bit_in_byte = bit % 8;
		int rem_byte    = 8 - bit_in_byte;
		int rem_bits    = bit_size - done;
		int step        = rem_bits < rem_byte ? rem_bits : rem_byte;
		int shift       = reverse ? (bit_size - done - step) : done;
		uint32_t smask  = (1u << step) - 1u;
		uint32_t bmask  = smask << bit_in_byte;
		uint64_t raw    = 0;
		if (shift >= 64 && shift < 128)
		{
			raw = hi >> (shift - 64);
		}
		else if (shift >= 0 && shift < 64)
		{
			raw = lo >> shift;
			if (shift + step > 64)
			{
				raw |= (hi << (64 - shift));
			}
		}
		uint8_t chunk   = (uint8_t)(raw & smask);
		bytes[byte_idx] = (uint8_t)((bytes[byte_idx] & ~((uint8_t)bmask)) | (chunk << bit_in_byte));
		done += step;
	}
}

static uint64_t bswap_u64_n(uint64_t v, size_t sz)
{
	if (sz == 2) return (uint64_t)__builtin_bswap16((uint16_t)v);
	if (sz == 4) return (uint64_t)__builtin_bswap32((uint32_t)v);
	if (sz == 8) return __builtin_bswap64(v);
	return v;
}

static void fill_const_bitstruct(PirContext *ctx, PirDataImage *img, size_t off, ConstInitializer *init)
{
	Type *bt = type_flatten(init->type);
	Decl *d  = bt ? bt->decl : NULL;
	Type *ct = (d && d->strukt.container_type) ? type_flatten(d->strukt.container_type->type) : type_uint;
	if (init->kind == CONST_INIT_ZERO) return;

	if (ct->type_kind == TYPE_ARRAY)
	{
		size_t len = (size_t)ct->array.len;
		if (off + len > img->size) return;
		if (init->kind == CONST_INIT_STRUCT && d && d->strukt.members)
		{
			int mc  = vec_size(d->strukt.members);
			int ic  = vec_size(init->init_struct);
			bool rv = pir_is_bitstruct_big_endian(ctx, d);
			for (int i = 0; i < mc && i < ic; i++)
			{
				ConstInitializer *mval = init->init_struct[i];
				if (!mval || mval->kind == CONST_INIT_ZERO) continue;
				int sb = 0, eb = 0;
				pir_get_bitstruct_member_bits(d->strukt.members[i], &sb, &eb);
				uint64_t vlo = 0, vhi = 0;
				const_init_int128_val(mval, &vlo, &vhi);
				bitstruct_set_bytes(img->bytes + off, sb, eb, rv, vlo, vhi);
			}
		}
		return;
	}

	size_t csz = pir_type_size(ct);
	if (csz == 16)
	{
		uint64_t lo = 0, hi = 0;
		if (init->kind == CONST_INIT_STRUCT && d && d->strukt.members)
		{
			int mc = vec_size(d->strukt.members);
			int ic = vec_size(init->init_struct);
			for (int i = 0; i < mc && i < ic; i++)
			{
				ConstInitializer *mval = init->init_struct[i];
				if (!mval || mval->kind == CONST_INIT_ZERO) continue;
				int sb = 0, eb = 0;
				pir_get_bitstruct_member_bits(d->strukt.members[i], &sb, &eb);
				int bs = eb - sb + 1;
				if (bs <= 0) bs = 1;
				uint64_t vlo = 0, vhi = 0;
				const_init_int128_val(mval, &vlo, &vhi);
				if (bs < 64)
				{
					vlo &= ((1ULL << bs) - 1ULL);
					vhi = 0;
				}
				else if (bs < 128)
				{
					vhi &= ((1ULL << (bs - 64)) - 1ULL);
				}
				if (sb == 0)
				{
					lo |= vlo;
					hi |= vhi;
				}
				else if (sb < 64)
				{
					lo |= (vlo << sb);
					hi |= (vlo >> (64 - sb)) | (vhi << sb);
				}
				else if (sb < 128)
				{
					hi |= (vlo << (sb - 64));
				}
			}
		}
		else
		{
			const_init_int128_val(init, &lo, &hi);
		}
		if (pir_is_bitstruct_requires_byteswap(ctx, d))
		{
			uint64_t nlo = bswap_u64_n(hi, 8);
			uint64_t nhi = bswap_u64_n(lo, 8);
			lo = nlo;
			hi = nhi;
		}
		img_write_i128(img, off, lo, hi);
		return;
	}

	uint64_t total = 0;
	if (init->kind == CONST_INIT_STRUCT && d && d->strukt.members)
	{
		int mc = vec_size(d->strukt.members);
		int ic = vec_size(init->init_struct);
		for (int i = 0; i < mc && i < ic; i++)
		{
			ConstInitializer *mval = init->init_struct[i];
			if (!mval || mval->kind == CONST_INIT_ZERO) continue;
			int sb = 0, eb = 0;
			pir_get_bitstruct_member_bits(d->strukt.members[i], &sb, &eb);
			int bs = eb - sb + 1;
			if (bs <= 0) bs = 1;
			uint64_t mask = (bs >= 64) ? ~0ULL : ((1ULL << bs) - 1ULL);
			uint64_t v    = const_init_int_val(mval) & mask;
			if (sb < 64) total |= (v << sb);
		}
	}
	else
	{
		total = const_init_int_val(init);
	}
	if (pir_is_bitstruct_requires_byteswap(ctx, d)) total = bswap_u64_n(total, csz);
	img_write_u64_sized(img, off, total, csz);
}

static void fill_const_init(PirContext *ctx, PirDataImage *img, size_t off, Type *type, ConstInitializer *init)
{
	if (!init || init->kind == CONST_INIT_ZERO) return;
	Type *it          = pir_valid_type(init->type) ? init->type : type;
	Type *flat        = pir_valid_type(it) ? type_flatten(it) : NULL;
	Type *target_flat = pir_valid_type(type) ? type_flatten(type) : NULL;

	if (flat && flat->type_kind == TYPE_BITSTRUCT)
	{
		fill_const_bitstruct(ctx, img, off, init);
		return;
	}

	Type *slice_t = (target_flat && target_flat->type_kind == TYPE_SLICE) ? target_flat
	              : (flat && flat->type_kind == TYPE_SLICE) ? flat : NULL;
	if (slice_t && (init->kind == CONST_INIT_ARRAY || init->kind == CONST_INIT_ARRAY_FULL))
	{
		Type *elem_t = pir_lower_type(slice_t->array.base);
		size_t esz   = pir_type_size(elem_t);
		size_t eal   = pir_type_align(elem_t);
		ConstInitializer **els = (init->kind == CONST_INIT_ARRAY_FULL) ? init->init_array_full : init->init_array.elements;
		size_t count = (size_t)vec_size(els);
		/* Determine max index */
		size_t max_len = count;
		if (init->kind == CONST_INIT_ARRAY)
		{
			max_len = 0;
			for (size_t i = 0; i < count; i++)
			{
				if (els[i]->kind == CONST_INIT_ARRAY_VALUE)
				{
					size_t idx = (size_t)els[i]->init_array_value.index + 1;
					if (idx > max_len) max_len = idx;
				}
				else if (i + 1 > max_len) max_len = i + 1;
			}
		}
		if (max_len > 0)
		{
			PirDataImage sub;
			img_init(&sub, max_len * (esz ? esz : 1), ctx->ptr_bytes, ctx->is_big_endian);
			for (size_t i = 0; i < count; i++)
			{
				if (init->kind == CONST_INIT_ARRAY && els[i]->kind == CONST_INIT_ARRAY_VALUE)
				{
					size_t idx = (size_t)els[i]->init_array_value.index;
					fill_const_init(ctx, &sub, idx * esz, elem_t, els[i]->init_array_value.element);
				}
				else
				{
					fill_const_init(ctx, &sub, i * esz, elem_t, els[i]);
				}
			}
			const char *bsym = pir_intern(str_printf("__c3_sl_%d", ctx->next_anon_id++));
			pir_buf_append(&ctx->rodata_buf, ".rodata ");
			pir_emit_sym(&ctx->rodata_buf, bsym);
			pir_buf_printf(&ctx->rodata_buf, ", align %zu\n", eal);
			img_emit_data_items(&ctx->rodata_buf, &sub);
			pir_buf_append(&ctx->rodata_buf, ".enddata\n");
			img_free(&sub);

			img_add_reloc(img, off, bsym, 0);
			img_write_u64_sized(img, off + (size_t)ctx->ptr_bytes, max_len, (size_t)ctx->ptr_bytes);
		}
		return;
	}

	switch (init->kind)
	{
		case CONST_INIT_ZERO:
			return;
		case CONST_INIT_VALUE:
			fill_const_expr(ctx, img, off, pir_lower_type(it), init->init_value);
			return;
		case CONST_INIT_STRUCT:
		{
			Type *st = pir_lower_type(it);
			if (st->type_kind == TYPE_STRUCT && st->decl && st->decl->strukt.members)
			{
				Decl **members = st->decl->strukt.members;
				int mc = vec_size(members);
				int ic = vec_size(init->init_struct);
				for (int i = 0; i < mc && i < ic; i++)
				{
					fill_const_init(ctx, img, off + (size_t)members[i]->offset,
					                pir_decl_type(members[i]), init->init_struct[i]);
				}
			}
			return;
		}
		case CONST_INIT_UNION:
		{
			Type *ut = pir_lower_type(it);
			Type *mt = NULL;
			if (ut->type_kind == TYPE_UNION && ut->decl && ut->decl->strukt.members &&
			    (int)init->init_union.index < vec_size(ut->decl->strukt.members))
			{
				mt = pir_decl_type(ut->decl->strukt.members[init->init_union.index]);
			}
			fill_const_init(ctx, img, off, mt ? mt : it, init->init_union.element);
			return;
		}
		case CONST_INIT_ARRAY:
		case CONST_INIT_ARRAY_FULL:
		{
			Type *at     = pir_lower_type(it);
			Type *elem_t = (at && pir_type_is_vec_or_arr(at)) ? pir_lower_type(at->array.base) : type_char;
			size_t esz   = pir_type_size(elem_t);
			ConstInitializer **els = (init->kind == CONST_INIT_ARRAY_FULL) ? init->init_array_full : init->init_array.elements;
			size_t count = (init->kind == CONST_INIT_ARRAY_FULL) ? (size_t)at->array.len : (size_t)vec_size(els);
			for (size_t i = 0; i < count; i++)
			{
				if (init->kind == CONST_INIT_ARRAY && els[i]->kind == CONST_INIT_ARRAY_VALUE)
				{
					size_t idx = (size_t)els[i]->init_array_value.index;
					fill_const_init(ctx, img, off + idx * esz, elem_t, els[i]->init_array_value.element);
				}
				else
				{
					fill_const_init(ctx, img, off + i * esz, elem_t, els[i]);
				}
			}
			return;
		}
		case CONST_INIT_ARRAY_VALUE:
			fill_const_init(ctx, img, off, type, init->init_array_value.element);
			return;
	}
}

static void img_write_float_val(PirDataImage *img, size_t off, Type *type, double dv)
{
	switch (type->type_kind)
	{
		case TYPE_F16:
			img_write_u64_sized(img, off, pir_float_to_f16_bits((float)dv), 2);
			return;
		case TYPE_BF16:
			img_write_u64_sized(img, off, pir_float_to_bf16_bits((float)dv), 2);
			return;
		case TYPE_F32:
		{
			float fv = (float)dv;
			uint32_t bits;
			memcpy(&bits, &fv, 4);
			img_write_u64_sized(img, off, bits, 4);
			return;
		}
		default:
		{
			uint64_t bits;
			memcpy(&bits, &dv, 8);
			img_write_u64_sized(img, off, bits, 8);
			return;
		}
	}
}

static void fill_const_expr(PirContext *ctx, PirDataImage *img, size_t off, Type *type, Expr *expr);

static void fill_const_designated_path(PirContext *ctx, PirDataImage *img, size_t cur_off, Type *cur_t,
                                       DesignatorElement **path, int step, int path_len, Expr *val)
{
	if (step >= path_len)
	{
		fill_const_expr(ctx, img, cur_off, cur_t, val);
		return;
	}
	DesignatorElement *de = path[step];
	if (de->kind == DESIGNATOR_FIELD && cur_t->decl && cur_t->decl->strukt.members)
	{
		Decl *m = cur_t->decl->strukt.members[de->index];
		size_t next_off = cur_off + (cur_t->type_kind == TYPE_STRUCT ? (size_t)m->offset : 0);
		fill_const_designated_path(ctx, img, next_off, pir_decl_type(m), path, step + 1, path_len, val);
	}
	else if (de->kind == DESIGNATOR_ARRAY && pir_type_is_vec_or_arr(cur_t))
	{
		Type *et = pir_lower_type(cur_t->array.base);
		fill_const_designated_path(ctx, img, cur_off + (size_t)de->index * pir_type_size(et),
		                           et, path, step + 1, path_len, val);
	}
	else if (de->kind == DESIGNATOR_RANGE && pir_type_is_vec_or_arr(cur_t))
	{
		Type *et   = pir_lower_type(cur_t->array.base);
		size_t esz = pir_type_size(et);
		for (ArrayIndex idx = de->index; idx <= de->index_end; idx++)
		{
			fill_const_designated_path(ctx, img, cur_off + (size_t)idx * esz,
			                           et, path, step + 1, path_len, val);
		}
	}
	else
	{
		fill_const_designated_path(ctx, img, cur_off, cur_t, path, step + 1, path_len, val);
	}
}

static void fill_const_expr(PirContext *ctx, PirDataImage *img, size_t off, Type *type, Expr *expr)
{
	if (!expr) return;
	type = pir_valid_type(type) ? pir_lower_type(type) : pir_expr_type(expr);

	switch (expr->expr_kind)
	{
		case EXPR_CONST:
		{
			ExprConst *ec = &expr->const_expr;
			switch (ec->const_kind)
			{
				case CONST_INTEGER:
					if (type->type_kind == TYPE_I128 || type->type_kind == TYPE_U128)
					{
						img_write_i128(img, off, ec->ixx.i.low, ec->ixx.i.high);
					}
					else if (type->type_kind == TYPE_BOOL)
					{
						uint64_t bval = (ec->ixx.i.low != 0 || ec->ixx.i.high != 0) ? 1 : 0;
						img_write_u64_sized(img, off, bval, pir_type_size(type));
					}
					else if (pir_type_is_scalar_float(type))
					{
						double dv = type_kind_is_unsigned(ec->ixx.type) ? (double)int_to_u64(ec->ixx) : (double)int_to_i64(ec->ixx);
						img_write_float_val(img, off, type, dv);
					}
					else
					{
						img_write_u64_sized(img, off, ec->ixx.i.low, pir_type_size(type));
					}
					return;
				case CONST_BOOL:
					img_write_u64_sized(img, off, ec->b ? 1 : 0, pir_type_size(type));
					return;
				case CONST_ENUM:
					img_write_u64_sized(img, off, (uint64_t)ec->enum_val->enum_constant.inner_ordinal, pir_type_size(type));
					return;
				case CONST_FLOAT:
				{
					double dv = (double)ec->fxx.f;
					if (type->type_kind == TYPE_BOOL)
					{
						img_write_u64_sized(img, off, (dv != 0.0) ? 1 : 0, pir_type_size(type));
					}
					else if (type->type_kind == TYPE_I128 || type->type_kind == TYPE_U128)
					{
						if (type->type_kind == TYPE_U128)
						{
							__uint128_t u128 = (dv >= 0.0) ? (__uint128_t)dv : 0;
							img_write_i128(img, off, (uint64_t)u128, (uint64_t)(u128 >> 64));
						}
						else
						{
							__int128_t s128 = (__int128_t)dv;
							__uint128_t u128 = (__uint128_t)s128;
							img_write_i128(img, off, (uint64_t)u128, (uint64_t)(u128 >> 64));
						}
					}
					else if (pir_type_is_scalar_int(type))
					{
						uint64_t iv = type_is_unsigned(type) ? (uint64_t)dv : (uint64_t)(int64_t)dv;
						img_write_u64_sized(img, off, iv, pir_type_size(type));
					}
					else
					{
						img_write_float_val(img, off, type, dv);
					}
					return;
				}
				case CONST_POINTER:
					img_write_u64_sized(img, off, ec->ptr, (size_t)ctx->ptr_bytes);
					return;
				case CONST_FAULT:
					if (ec->fault) img_add_reloc(img, off, pir_fault_sym(ctx, ec->fault), 0);
					return;
				case CONST_TYPEID:
					if (ec->typeid) img_add_reloc(img, off, pir_typeid_sym(ctx, ec->typeid), 0);
					return;
				case CONST_REF:
					if (ec->global_ref)
					{
						Decl *d = pir_decl_unwrap(ec->global_ref);
						if (d->decl_kind == DECL_VAR && !pir_is_file_global(d) && d->var.is_static)
						{
							img_add_reloc(img, off, pir_static_local_sym(ctx, d), 0);
						}
						else
						{
							if (d->is_extern)
							{
								if (d->decl_kind == DECL_FUNC) pir_ensure_extern_func(ctx, d);
								else pir_ensure_extern_global(ctx, d);
							}
							img_add_reloc(img, off, pir_decl_sym(ctx, d), 0);
						}
					}
					return;
				case CONST_STRING:
				case CONST_BYTES:
				{
					const uint8_t *bytes = (const uint8_t *)ec->bytes.ptr;
					size_t len           = (size_t)ec->bytes.len;
					if (type->type_kind == TYPE_ARRAY)
					{
						size_t copy_len = len < (size_t)type->array.len ? len : (size_t)type->array.len;
						if (bytes && copy_len > 0 && off + copy_len <= img->size)
						{
							memcpy(img->bytes + off, bytes, copy_len);
						}
					}
					else if (type->type_kind == TYPE_SLICE)
					{
						const char *ssym = pir_intern_string_global(ctx, bytes, len, true);
						img_add_reloc(img, off, ssym, 0);
						img_write_u64_sized(img, off + (size_t)ctx->ptr_bytes, len, (size_t)ctx->ptr_bytes);
					}
					else
					{
						const char *ssym = pir_intern_string_global(ctx, bytes, len, true);
						img_add_reloc(img, off, ssym, 0);
					}
					return;
				}
				case CONST_SLICE:
					fill_const_init(ctx, img, off, type, ec->slice_init);
					return;
				case CONST_INITIALIZER:
					fill_const_init(ctx, img, off, type, ec->initializer);
					return;
				default:
					return;
			}
		}
		case EXPR_TYPEID:
		{
			Type *t = expr->type_expr ? expr->type_expr->type : expr->type;
			img_add_reloc(img, off, pir_typeid_sym(ctx, t ? t : type_void), 0);
			return;
		}
		case EXPR_MAKE_SLICE:
		{
			const char *psym = NULL;
			int64_t padd     = 0;
			if (expr->make_slice_expr.ptr && eval_const_ptr(ctx, expr->make_slice_expr.ptr, &psym, &padd))
			{
				if (psym) img_add_reloc(img, off, psym, padd);
				else img_write_u64_sized(img, off, (uint64_t)padd, (size_t)ctx->ptr_bytes);
			}
			img_write_u64_sized(img, off + (size_t)ctx->ptr_bytes, (uint64_t)expr->make_slice_expr.len, (size_t)ctx->ptr_bytes);
			return;
		}
		case EXPR_MAKE_ANY:
		{
			const char *psym = NULL, *tsym = NULL;
			int64_t padd = 0, tadd = 0;
			if (expr->make_any_expr.inner && eval_const_ptr(ctx, expr->make_any_expr.inner, &psym, &padd))
			{
				if (psym) img_add_reloc(img, off, psym, padd);
				else img_write_u64_sized(img, off, (uint64_t)padd, (size_t)ctx->ptr_bytes);
			}
			if (expr->make_any_expr.typeid && eval_const_ptr(ctx, expr->make_any_expr.typeid, &tsym, &tadd))
			{
				if (tsym) img_add_reloc(img, off + (size_t)ctx->ptr_bytes, tsym, tadd);
				else img_write_u64_sized(img, off + (size_t)ctx->ptr_bytes, (uint64_t)tadd, (size_t)ctx->ptr_bytes);
			}
			return;
		}
		case EXPR_COMPOUND_LITERAL:
			fill_const_expr(ctx, img, off, type, expr->expr_compound_literal.initializer);
			return;
		case EXPR_INITIALIZER_LIST:
		{
			Expr **els = expr->initializer_list;
			int n      = vec_size(els);
			if (type->type_kind == TYPE_SLICE)
			{
				if (n > 0)
				{
					Type *et   = pir_lower_type(type->array.base);
					size_t esz = pir_type_size(et);
					size_t eal = pir_type_align(et);
					PirDataImage sub;
					img_init(&sub, (size_t)n * (esz ? esz : 1), ctx->ptr_bytes, ctx->is_big_endian);
					for (int i = 0; i < n; i++)
					{
						fill_const_expr(ctx, &sub, (size_t)i * esz, et, els[i]);
					}
					const char *bsym = pir_intern(str_printf("__c3_sl_%d", ctx->next_anon_id++));
					pir_buf_append(&ctx->rodata_buf, ".rodata ");
					pir_emit_sym(&ctx->rodata_buf, bsym);
					pir_buf_printf(&ctx->rodata_buf, ", align %zu\n", eal);
					img_emit_data_items(&ctx->rodata_buf, &sub);
					pir_buf_append(&ctx->rodata_buf, ".enddata\n");
					img_free(&sub);

					img_add_reloc(img, off, bsym, 0);
					img_write_u64_sized(img, off + (size_t)ctx->ptr_bytes, (uint64_t)n, (size_t)ctx->ptr_bytes);
				}
				return;
			}
			if (type->type_kind == TYPE_STRUCT && type->decl && type->decl->strukt.members)
			{
				Decl **members = type->decl->strukt.members;
				int mc = vec_size(members);
				for (int i = 0; i < n && i < mc; i++)
				{
					fill_const_expr(ctx, img, off + (size_t)members[i]->offset, pir_decl_type(members[i]), els[i]);
				}
			}
			else if (pir_type_is_vec_or_arr(type))
			{
				Type *et   = pir_lower_type(type->array.base);
				size_t esz = pir_type_size(et);
				for (int i = 0; i < n; i++)
				{
					fill_const_expr(ctx, img, off + (size_t)i * esz, et, els[i]);
				}
			}
			else if (type->type_kind == TYPE_UNION && n > 0 && type->decl && type->decl->strukt.members)
			{
				fill_const_expr(ctx, img, off, pir_decl_type(type->decl->strukt.members[0]), els[0]);
			}
			return;
		}
		case EXPR_DESIGNATED_INITIALIZER_LIST:
		{
			if (expr->designated_init.splat && pir_type_is_vec_or_arr(type))
			{
				Type *et   = pir_lower_type(type->array.base);
				size_t esz = pir_type_size(et);
				for (size_t i = 0; i < (size_t)type->array.len; i++)
				{
					fill_const_expr(ctx, img, off + i * esz, et, expr->designated_init.splat);
				}
			}
			FOREACH(Expr *, d, expr->designated_init.list)
			{
				if (d->expr_kind != EXPR_DESIGNATOR || !d->designator_expr.value) continue;
				DesignatorElement **path = d->designator_expr.path;
				fill_const_designated_path(ctx, img, off, type, path, 0, (int)vec_size(path), d->designator_expr.value);
			}
			return;
		}
		case EXPR_SCALAR_TO_VECTOR:
		case EXPR_SPLAT:
			if (pir_type_is_vec_or_arr(type))
			{
				Type *et   = pir_lower_type(type->array.base);
				size_t esz = pir_type_size(et);
				for (size_t i = 0; i < (size_t)type->array.len; i++)
				{
					fill_const_expr(ctx, img, off + i * esz, et, expr->inner_expr);
				}
			}
			return;
		case EXPR_INT_TO_BOOL:
		{
			Expr *inner = expr->int_to_bool_expr.inner;
			bool negate = expr->int_to_bool_expr.negate;
			bool nz = false;
			if (inner && inner->expr_kind == EXPR_CONST)
			{
				ExprConst *ec = &inner->const_expr;
				if (ec->const_kind == CONST_INTEGER) nz = (ec->ixx.i.low != 0 || ec->ixx.i.high != 0);
				else if (ec->const_kind == CONST_BOOL) nz = ec->b;
				else if (ec->const_kind == CONST_FLOAT) nz = (ec->fxx.f != 0.0);
				else if (ec->const_kind == CONST_POINTER) nz = (ec->ptr != 0);
				else if (ec->const_kind == CONST_ENUM) nz = (ec->enum_val->enum_constant.inner_ordinal != 0);
				else if (ec->const_kind == CONST_REF || ec->const_kind == CONST_FAULT || ec->const_kind == CONST_TYPEID) nz = true;
			}
			else
			{
				int64_t iv = 0;
				if (inner && eval_const_i64(inner, &iv)) nz = (iv != 0);
			}
			if (negate) nz = !nz;
			img_write_u64_sized(img, off, nz ? 1 : 0, pir_type_size(type));
			return;
		}
		case EXPR_EXT_TRUNC:
			fill_const_expr(ctx, img, off, type, expr->ext_trunc_expr.inner);
			return;
		case EXPR_VECTOR_FROM_ARRAY:
		case EXPR_VECTOR_TO_ARRAY:
		case EXPR_RECAST:
		case EXPR_ADDR_CONVERSION:
		case EXPR_RVALUE:
		case EXPR_INT_TO_FLOAT:
		case EXPR_FLOAT_TO_INT:
		case EXPR_INT_TO_PTR:
		case EXPR_PTR_TO_INT:
			if (pir_type_is_ptr_like(type))
			{
				const char *psym = NULL;
				int64_t padd = 0;
				if (eval_const_ptr(ctx, expr, &psym, &padd))
				{
					if (psym) img_add_reloc(img, off, psym, padd);
					else img_write_u64_sized(img, off, (uint64_t)padd, (size_t)ctx->ptr_bytes);
					return;
				}
			}
			fill_const_expr(ctx, img, off, type, expr->inner_expr);
			return;
		case EXPR_TWO:
			fill_const_expr(ctx, img, off, type, expr->two_expr.last);
			return;
		default:
		{
			if (pir_type_is_ptr_like(type))
			{
				const char *psym = NULL;
				int64_t padd = 0;
				if (eval_const_ptr(ctx, expr, &psym, &padd))
				{
					if (psym) img_add_reloc(img, off, psym, padd);
					else img_write_u64_sized(img, off, (uint64_t)padd, (size_t)ctx->ptr_bytes);
					return;
				}
			}
			int64_t iv = 0;
			if (eval_const_i64(expr, &iv))
			{
				img_write_u64_sized(img, off, (uint64_t)iv, pir_type_size(type));
				return;
			}
			/* Slice from global array identifier */
			if (expr->expr_kind == EXPR_IDENTIFIER && type->type_kind == TYPE_SLICE)
			{
				Decl *d = pir_decl_unwrap(expr->ident_expr);
				if (d && pir_is_file_global(d))
				{
					Type *dt = pir_decl_type(d);
					if (dt && pir_type_is_vec_or_arr(dt))
					{
						img_add_reloc(img, off, pir_decl_sym(ctx, d), 0);
						img_write_u64_sized(img, off + (size_t)ctx->ptr_bytes, (uint64_t)dt->array.len, (size_t)ctx->ptr_bytes);
					}
				}
			}
			return;
		}
	}
}

/* =========================================================================
 * Global Definitions & Enum Associated Value Tables
 * ========================================================================= */

const char *pir_static_local_sym(PirContext *ctx, Decl *decl)
{
	decl = pir_decl_unwrap(decl);
	const char *sl_sym = (const char *)htable_get(&ctx->static_local_names, decl);
	if (!sl_sym)
	{
		sl_sym = pir_intern(str_printf("__c3_slocal_%s_%u",
		                               decl->name ? pir_sanitize_ident(decl->name) : "v",
		                               (unsigned)declid(decl)));
		htable_set(&ctx->static_local_names, decl, (void *)sl_sym);
		vec_add(ctx->static_local_decls, decl);
	}
	return sl_sym;
}

void pir_emit_global_def(PirContext *ctx, Decl *var, const char *override_sym, bool force_private)
{
	if (!var) return;
	var = pir_decl_unwrap(var);
	if (var->decl_kind != DECL_VAR) return;

	if (var->is_extern && !override_sym)
	{
		pir_ensure_extern_global(ctx, var);
		return;
	}

	const char *sym = override_sym ? override_sym : pir_decl_sym(ctx, var);
	if (htable_get(&ctx->defined_globals, (void *)sym)) return;
	htable_set(&ctx->defined_globals, (void *)sym, (void *)1);

	Type *vt     = pir_decl_type(var);
	size_t sz    = pir_type_size(vt);
	size_t align = var->alignment ? (size_t)var->alignment : pir_type_align(vt);
	if (align == 0) align = 1;
	if (sz == 0) sz = 1;

	bool is_opt   = IS_OPTIONAL(var);
	bool is_tls   = var->var.is_threadlocal;
	const char *fault_init_sym = NULL;
	int64_t fault_init_addend  = 0;
	bool is_static_fault_init  = false;
	if (is_opt && var->var.init_expr && var->var.init_expr->expr_kind == EXPR_OPTIONAL &&
	    var->var.init_expr->inner_expr &&
	    eval_const_ptr(ctx, var->var.init_expr->inner_expr, &fault_init_sym, &fault_init_addend))
	{
		is_static_fault_init = true;
	}
	bool has_static_init = is_static_fault_init || (var->var.init_expr && pir_can_static_init(var->var.init_expr));
	bool is_const = (var->var.kind == VARDECL_CONST) && !is_tls && !var->var.is_static && !is_opt &&
	                (!var->var.init_expr || has_static_init);
	bool is_exp   = !force_private && (var->is_export || var->visibility == VISIBLE_PUBLIC);
	bool is_weak  = !force_private && var->is_weak;

	const char *seg = is_tls ? ".tls" : (is_const ? ".rodata" : ".data");
	PirBuf *dst     = is_const ? &ctx->rodata_buf : &ctx->globals_buf;

	PirDataImage img;
	img_init(&img, sz, ctx->ptr_bytes, ctx->is_big_endian);
	if (has_static_init && !is_static_fault_init)
	{
		fill_const_expr(ctx, &img, 0, vt, var->var.init_expr);
	}

	pir_buf_append(dst, seg);
	if (is_weak) pir_buf_append(dst, " weak ");
	else if (is_exp) pir_buf_append(dst, " export ");
	else pir_buf_append_char(dst, ' ');
	pir_emit_sym(dst, sym);

	bool zero_bss = (!is_const && img_is_all_zero(&img));
	if (zero_bss)
	{
		pir_buf_printf(dst, ", array(%zu, i8)", sz);
	}
	if (var->attrs_resolved && var->attrs_resolved->section)
	{
		pir_buf_append(dst, ", section ");
		pir_emit_quoted_bytes(dst, (const uint8_t *)var->attrs_resolved->section, strlen(var->attrs_resolved->section));
	}
	pir_buf_printf(dst, ", align %zu\n", align);

	if (zero_bss)
	{
		pir_buf_append(dst, "    .zero\n.enddata\n");
	}
	else
	{
		img_emit_data_items(dst, &img);
		pir_buf_append(dst, ".enddata\n");
	}
	img_free(&img);

	/* Companion fault slot for global / static-local optional variables */
	if (is_opt)
	{
		const char *fsym = pir_fault_slot_sym(sym);
		if (!htable_get(&ctx->defined_globals, (void *)fsym))
		{
			htable_set(&ctx->defined_globals, (void *)fsym, (void *)1);
			const char *fseg = is_tls ? ".tls" : ".data";
			pir_buf_append(&ctx->globals_buf, fseg);
			if (is_weak) pir_buf_append(&ctx->globals_buf, " weak ");
			else if (is_exp) pir_buf_append(&ctx->globals_buf, " export ");
			else pir_buf_append_char(&ctx->globals_buf, ' ');
			pir_emit_sym(&ctx->globals_buf, fsym);
			pir_buf_printf(&ctx->globals_buf, ", ptr, align %d\n    .ptr ", ctx->ptr_align);
			if (is_static_fault_init && fault_init_sym)
			{
				pir_emit_sym(&ctx->globals_buf, fault_init_sym);
				if (fault_init_addend > 0) pir_buf_printf(&ctx->globals_buf, " + %" PRId64, fault_init_addend);
			}
			else
			{
				pir_buf_append(&ctx->globals_buf, "null");
			}
			pir_buf_append(&ctx->globals_buf, "\n.enddata\n");
		}
	}

	if (var->var.init_expr && !has_static_init)
	{
		vec_add(ctx->runtime_init_vars, var);
	}
}

static void emit_enum_assoc_tables(PirContext *ctx, Decl *enum_decl)
{
	if (!enum_decl || enum_decl->decl_kind != DECL_ENUM || enum_decl->is_template) return;
	if (!enum_decl->enums.parameters || vec_size(enum_decl->enums.parameters) == 0) return;
	if (strip_unused() && !enum_decl->is_live) return;

	Decl **params = enum_decl->enums.parameters;
	Decl **values = enum_decl->enums.values;
	int pcount    = vec_size(params);
	int vcount    = vec_size(values);
	if (vcount == 0) return;

	for (int pi = 0; pi < pcount; pi++)
	{
		Decl *param     = params[pi];
		const char *sym = pir_enum_assoc_sym(ctx, enum_decl, param);
		if (htable_get(&ctx->emitted_enum_assoc, (void *)sym)) continue;
		htable_set(&ctx->emitted_enum_assoc, (void *)sym, (void *)1);

		Type *pt     = pir_decl_type(param);
		size_t esz   = pir_type_size(pt);
		size_t eal   = pir_type_align(pt);
		size_t total = (size_t)vcount * (esz ? esz : 1);

		PirDataImage img;
		img_init(&img, total, ctx->ptr_bytes, ctx->is_big_endian);
		for (int vi = 0; vi < vcount; vi++)
		{
			Decl *ev = values[vi];
			if (ev && ev->enum_constant.associated && pi < vec_size(ev->enum_constant.associated))
			{
				fill_const_expr(ctx, &img, (size_t)vi * esz, pt, ev->enum_constant.associated[pi]);
			}
		}

		pir_buf_append(&ctx->rodata_buf, ".rodata ");
		pir_emit_sym(&ctx->rodata_buf, sym);
		pir_buf_printf(&ctx->rodata_buf, ", align %zu\n", eal);
		img_emit_data_items(&ctx->rodata_buf, &img);
		pir_buf_append(&ctx->rodata_buf, ".enddata\n");
		img_free(&img);
	}
}

/* =========================================================================
 * Dynamic Dispatchers (Interfaces / `any`) & Runtime Helpers
 * ========================================================================= */

static const char *dyn_fn_key(PirContext *ctx, Decl *dyn_fn)
{
	dyn_fn = pir_decl_unwrap(dyn_fn);
	const char *iface = "";
	if (dyn_fn && dyn_fn->func_decl.type_parent)
	{
		TypeInfo *ti = type_infoptrzero(dyn_fn->func_decl.type_parent);
		if (ti && pir_valid_type(ti->type) && ti->type->decl)
		{
			iface = pir_decl_sym(ctx, ti->type->decl);
		}
	}
	if (iface[0])
	{
		return pir_intern(str_printf("%s__%s_%u", iface, pir_decl_sym(ctx, dyn_fn), (unsigned)declid(dyn_fn)));
	}
	return pir_intern(str_printf("%s_%u", pir_decl_sym(ctx, dyn_fn), (unsigned)declid(dyn_fn)));
}

static bool dyn_abi_type_eq(PirContext *ctx, Type *a, Type *b)
{
	Type *la = pir_lower_type(a);
	Type *lb = pir_lower_type(b);
	bool za = pir_type_is_zst(la);
	bool zb = pir_type_is_zst(lb);
	if (za != zb) return false;
	if (za) return true;
	if (pir_type_is_aggregate(la) != pir_type_is_aggregate(lb)) return false;
	if (pir_type_size(la) != pir_type_size(lb)) return false;
	if (strcmp(pir_type_ref(ctx, la), pir_type_ref(ctx, lb)) != 0) return false;
	const char *ea = pir_small_int_ext_name(la);
	const char *eb = pir_small_int_ext_name(lb);
	if ((ea != NULL) != (eb != NULL)) return false;
	if (ea && eb && strcmp(ea, eb) != 0) return false;
	return true;
}

static bool dyn_method_sig_matches(PirContext *ctx, Decl *dyn_fn, Decl *m)
{
	Signature *dsig = &dyn_fn->func_decl.signature;
	Signature *msig = &m->func_decl.signature;
	if (dsig->variadic != msig->variadic) return false;

	Type *dr = typeget(dsig->rtype);
	Type *mr = typeget(msig->rtype);
	if (type_is_optional(dr) != type_is_optional(mr)) return false;
	if (!dyn_abi_type_eq(ctx, dr, mr)) return false;

	int dpcount = dsig->params ? vec_size(dsig->params) : 0;
	int mpcount = msig->params ? vec_size(msig->params) : 0;
	if (dpcount != mpcount || dpcount < 1) return false;
	for (int i = 1; i < dpcount; i++)
	{
		Type *dp = pir_decl_type(dsig->params[i]);
		Type *mp = pir_decl_type(msig->params[i]);
		if (!dyn_abi_type_eq(ctx, dp, mp)) return false;
	}
	return true;
}

const char *pir_ensure_dyn_dispatcher(PirContext *ctx, Decl *dyn_fn)
{
	dyn_fn = pir_decl_unwrap(dyn_fn);
	const char *sym = pir_intern(str_printf("__c3_dyn_%s", dyn_fn_key(ctx, dyn_fn)));
	if (!htable_get(&ctx->emitted_dyn_funcs, (void *)sym))
	{
		htable_set(&ctx->emitted_dyn_funcs, (void *)sym, (void *)1);
		vec_add(ctx->needed_dyn_funcs, dyn_fn);
	}
	return sym;
}

const char *pir_ensure_dyn_resolver(PirContext *ctx, Decl *dyn_fn)
{
	(void)pir_ensure_dyn_dispatcher(ctx, dyn_fn);
	dyn_fn = pir_decl_unwrap(dyn_fn);
	return pir_intern(str_printf("__c3_resolve_%s", dyn_fn_key(ctx, dyn_fn)));
}

static void emit_runtime_helper_funcs(PirContext *ctx)
{
	int P  = ctx->ptr_bytes;
	int PA = ctx->ptr_align;

	/* @__c3_type_matches (%self_tid: ptr, %target_tid: ptr) : i8, cc "c", zeroext */
	if (ctx->need_type_matches || vec_size(ctx->needed_dyn_funcs) > 0)
	{
		pir_buf_printf(&ctx->funcs_buf,
			".proc @__c3_type_matches (%%self_tid: ptr, %%target_tid: ptr) : i8, cc \"c\", zeroext\n"
			"entry:\n"
			"    %%null_s = cmp_eq.ptr %%self_tid, null\n"
			"    %%null_t = cmp_eq.ptr %%target_tid, null\n"
			"    %%either = or.i8 %%null_s, %%null_t\n"
			"    br %%either, ret_false, loop(%%self_tid)\n"
			"loop (%%cur: ptr):\n"
			"    %%is_null = cmp_eq.ptr %%cur, null\n"
			"    br %%is_null, ret_false, check\n"
			"check:\n"
			"    %%eq = cmp_eq.ptr %%cur, %%target_tid\n"
			"    br %%eq, ret_true, next\n"
			"next:\n"
			"    %%p_ptr = ptr_add.%s %%cur, %d\n"
			"    %%parent = load.ptr %%p_ptr, align %d\n"
			"    jmp loop(%%parent)\n"
			"ret_true:\n"
			"    ret 1\n"
			"ret_false:\n"
			"    ret 0\n"
			".endproc\n\n",
			ctx->iptr_ty, P, PA);
	}

	/* @__c3_slice_eq (%a: byval(@__c3_slice) noalias, %b: byval(@__c3_slice) noalias, %elem_sz: iptr) : i8, cc "c", zeroext */
	if (ctx->need_slice_eq)
	{
		const char *ci = pir_c_int_ty(ctx);
		pir_ensure_memcmp_extern(ctx);
		pir_buf_printf(&ctx->funcs_buf,
			".proc @__c3_slice_eq (%%a: byval(@__c3_slice) noalias, %%b: byval(@__c3_slice) noalias, %%esz: %s) : i8, cc \"c\", zeroext\n"
			"entry:\n"
			"    %%al_p = ptr_add.%s %%a, %d\n"
			"    %%bl_p = ptr_add.%s %%b, %d\n"
			"    %%al = load.%s %%al_p, align %d\n"
			"    %%bl = load.%s %%bl_p, align %d\n"
			"    %%len_eq = cmp_eq.%s %%al, %%bl\n"
			"    br %%len_eq, chk_zero, ret_false\n"
			"chk_zero:\n"
			"    %%is_zero = cmp_eq.%s %%al, 0\n"
			"    br %%is_zero, ret_true, chk_ptr\n"
			"chk_ptr:\n"
			"    %%ap = load.ptr %%a, align %d\n"
			"    %%bp = load.ptr %%b, align %d\n"
			"    %%ptr_eq = cmp_eq.ptr %%ap, %%bp\n"
			"    br %%ptr_eq, ret_true, do_cmp\n"
			"do_cmp:\n"
			"    %%nbytes = mul.%s %%al, %%esz\n"
			"    %%rc = call @memcmp(%%ap, %%bp, %%nbytes)\n"
			"    %%ok = cmp_eq.%s %%rc, 0\n"
			"    ret %%ok\n"
			"ret_true:\n"
			"    ret 1\n"
			"ret_false:\n"
			"    ret 0\n"
			".endproc\n\n",
			ctx->iptr_ty,
			ctx->iptr_ty, P, ctx->iptr_ty, P,
			ctx->iptr_ty, PA, ctx->iptr_ty, PA,
			ctx->iptr_ty, ctx->iptr_ty,
			PA, PA, ctx->iptr_ty, ci);
	}
}

static void emit_dyn_dispatchers(PirContext *ctx)
{
	int P  = ctx->ptr_bytes;
	int PA = ctx->ptr_align;
	for (int di = 0; di < vec_size(ctx->needed_dyn_funcs); di++)
	{
		Decl *dyn_fn = ctx->needed_dyn_funcs[di];
		const char *key          = dyn_fn_key(ctx, dyn_fn);
		const char *disp_name    = pir_intern(str_printf("__c3_dyn_%s", key));
		const char *resolve_name = pir_intern(str_printf("__c3_resolve_%s", key));

		/* Collect all @dynamic implementing methods matching name and lowered ABI signature */
		const char *method_name = dyn_fn->name;
		Decl **impls            = NULL;

		FOREACH(Module *, mod, compiler.context.module_list)
		{
			if (!mod) continue;
			FOREACH(CompilationUnit *, unit, mod->units)
			{
				if (!unit) continue;
				FOREACH(Decl *, m, unit->methods)
				{
					if (!m || m->decl_kind != DECL_FUNC || m->is_template ||
					    m->func_decl.attr_interface_method || !m->func_decl.attr_dynamic) continue;
					if (!m->name || !method_name || strcmp(m->name, method_name) != 0) continue;
					if (!m->func_decl.body && !m->is_extern) continue;
					if (strip_unused() && !m->is_live) continue;
					if (!dyn_method_sig_matches(ctx, dyn_fn, m)) continue;
					Type *tt = pir_method_target_type(m);
					if (!tt) continue;
					if (tt->type_kind == TYPE_INTERFACE || tt->type_kind == TYPE_ANY) continue;
					pir_record_needed_typeid(ctx, tt);
					vec_add(impls, m);
				}
			}
		}

		/* 1. Emit resolver: @__c3_resolve_* (%tid: ptr) : ptr, cc "c" */
		pir_buf_append(&ctx->funcs_buf, ".proc ");
		pir_emit_sym(&ctx->funcs_buf, resolve_name);
		pir_buf_append(&ctx->funcs_buf, " (%tid: ptr) : ptr, cc \"c\"\nentry:\n"
		                                "    %is_null = cmp_eq.ptr %tid, null\n"
		                                "    br %is_null, not_found, loop(%tid)\n"
		                                "loop (%cur: ptr):\n"
		                                "    %cnull = cmp_eq.ptr %cur, null\n"
		                                "    br %cnull, not_found, c0\n");
		int icount = vec_size(impls);
		for (int i = 0; i < icount; i++)
		{
			if (impls[i]->is_extern || !impls[i]->func_decl.body)
			{
				pir_ensure_extern_func(ctx, impls[i]);
			}
			Type *tt       = pir_method_target_type(impls[i]);
			const char *ts = pir_typeid_sym(ctx, tt);
			const char *fn = pir_decl_sym(ctx, impls[i]);
			pir_buf_printf(&ctx->funcs_buf, "c%d:\n    %%t%d = addr ", i, i);
			pir_emit_sym(&ctx->funcs_buf, ts);
			pir_buf_printf(&ctx->funcs_buf, "\n    %%eq%d = cmp_eq.ptr %%cur, %%t%d\n    br %%eq%d, hit%d, c%d\n"
			                                "hit%d:\n    %%f%d = addr ",
			               i, i, i, i, i + 1, i, i);
			pir_emit_sym(&ctx->funcs_buf, fn);
			pir_buf_printf(&ctx->funcs_buf, "\n    ret %%f%d\n", i);
		}
		pir_buf_printf(&ctx->funcs_buf,
			"c%d:\n"
			"    %%pp = ptr_add.%s %%cur, %d\n"
			"    %%parent = load.ptr %%pp, align %d\n"
			"    jmp loop(%%parent)\n"
			"not_found:\n"
			"    ret null\n.endproc\n\n", icount, ctx->iptr_ty, P, PA);

		/* 2. Emit dispatcher: @__c3_dyn_* ([%retbuf], %self: byval(@__c3_any) noalias, %p1, ...) */
		Signature *sig = &dyn_fn->func_decl.signature;
		Type *rtype    = pir_lower_type(typeget(sig->rtype));
		bool ret_agg   = pir_type_is_aggregate(rtype) && !pir_type_is_zst(rtype);
		bool ret_void  = pir_type_is_zst(rtype);
		int pcount     = vec_size(sig->params);

		pir_buf_append(&ctx->funcs_buf, ".proc ");
		pir_emit_sym(&ctx->funcs_buf, disp_name);
		pir_buf_append(&ctx->funcs_buf, " (");
		int pe = 0;
		if (ret_agg)
		{
			pir_emit_retbuf_param(ctx, &ctx->funcs_buf, rtype, "%retbuf");
			pe++;
		}
		if (pe++) pir_buf_append(&ctx->funcs_buf, ", ");
		pir_emit_param_decl(ctx, &ctx->funcs_buf, type_any, NULL, "%self");
		for (int i = 1; i < pcount; i++)
		{
			Decl *pd = sig->params[i];
			Type *pt = pir_decl_type(pd);
			if (pir_type_is_zst(pt)) continue;
			pir_buf_append(&ctx->funcs_buf, ", ");
			char pname[32];
			snprintf(pname, sizeof(pname), "%%p%d", i);
			pir_emit_param_decl(ctx, &ctx->funcs_buf, pt, pd, pname);
		}
		pir_buf_append(&ctx->funcs_buf, ") : ");
		if (ret_agg || ret_void) pir_buf_append(&ctx->funcs_buf, "void, cc \"c\"\n");
		else
		{
			const char *rext = pir_small_int_ext_name(rtype);
			pir_buf_printf(&ctx->funcs_buf, "%s, cc \"c\"", pir_scalar_type_str(ctx, rtype));
			if (rext) pir_buf_printf(&ctx->funcs_buf, ", %s", rext);
			pir_buf_append_char(&ctx->funcs_buf, '\n');
		}

		pir_buf_printf(&ctx->funcs_buf,
			"entry:\n"
			"    %%self_ptr = load.ptr %%self, align %d\n"
			"    %%tid_ptr = ptr_add.%s %%self, %d\n"
			"    %%self_tid = load.ptr %%tid_ptr, align %d\n"
			"    jmp chk0\n",
			PA, ctx->iptr_ty, P, PA);

		int chk_idx = 0;
		for (int pass = 0; pass < 2; pass++)
		{
			for (int i = 0; i < icount; i++)
			{
				Decl *impl     = impls[i];
				Type *tt       = pir_method_target_type(impl);
				const char *ts = pir_typeid_sym(ctx, tt);
				const char *fn = pir_decl_sym(ctx, impl);
				int cur_chk    = chk_idx++;

				pir_buf_printf(&ctx->funcs_buf, "chk%d:\n    %%tt%d = addr ", cur_chk, cur_chk);
				pir_emit_sym(&ctx->funcs_buf, ts);
				if (pass == 0)
				{
					pir_buf_printf(&ctx->funcs_buf, "\n    %%m%d = cmp_eq.ptr %%self_tid, %%tt%d\n", cur_chk, cur_chk);
				}
				else
				{
					pir_buf_printf(&ctx->funcs_buf, "\n    %%m%d = call @__c3_type_matches(%%self_tid, %%tt%d)\n", cur_chk, cur_chk);
				}
				pir_buf_printf(&ctx->funcs_buf, "    br %%m%d, call%d, chk%d\ncall%d:\n",
				               cur_chk, cur_chk, cur_chk + 1, cur_chk);

				Signature *msig = &impl->func_decl.signature;
				Decl *fp        = (msig->params && vec_size(msig->params) > 0) ? msig->params[0] : NULL;
				Type *fpt       = fp ? pir_decl_type(fp) : type_voidptr;
				bool by_val     = fpt && !pir_type_is_ptr_like(fpt);

				if (by_val && !pir_type_is_aggregate(fpt))
				{
					pir_buf_printf(&ctx->funcs_buf, "    %%sv%d = load.%s %%self_ptr, align %zu\n",
					               cur_chk, pir_scalar_type_str(ctx, fpt), pir_type_align(fpt));
				}

				if (ret_agg || ret_void)
				{
					pir_buf_append(&ctx->funcs_buf, "    call ");
				}
				else
				{
					pir_buf_printf(&ctx->funcs_buf, "    %%rv%d = call ", cur_chk);
				}
				pir_emit_sym(&ctx->funcs_buf, fn);
				pir_buf_append_char(&ctx->funcs_buf, '(');
				int ae = 0;
				if (ret_agg)
				{
					pir_buf_append(&ctx->funcs_buf, "%retbuf");
					ae++;
				}
				if (ae++) pir_buf_append(&ctx->funcs_buf, ", ");
				if (by_val && !pir_type_is_aggregate(fpt))
				{
					pir_buf_printf(&ctx->funcs_buf, "%%sv%d", cur_chk);
				}
				else
				{
					pir_buf_append(&ctx->funcs_buf, "%self_ptr");
				}
				for (int k = 1; k < pcount; k++)
				{
					Type *pt = pir_decl_type(sig->params[k]);
					if (pir_type_is_zst(pt)) continue;
					pir_buf_printf(&ctx->funcs_buf, ", %%p%d", k);
				}
				pir_buf_append(&ctx->funcs_buf, ")\n");
				if (ret_agg || ret_void) pir_buf_append(&ctx->funcs_buf, "    ret\n");
				else pir_buf_printf(&ctx->funcs_buf, "    ret %%rv%d\n", cur_chk);
			}
		}

		pir_buf_printf(&ctx->funcs_buf, "chk%d:\n    trap\n.endproc\n\n", chk_idx);
	}
}

/* =========================================================================
 * Runtime Init & Finalizer Emission
 * ========================================================================= */

static void sort_priority_funcs(Decl **funcs)
{
	int n = vec_size(funcs);
	for (int i = 0; i < n - 1; i++)
	{
		for (int j = i + 1; j < n; j++)
		{
			uint32_t pi = funcs[i]->func_decl.priority ? funcs[i]->func_decl.priority : MAX_PRIORITY;
			uint32_t pj = funcs[j]->func_decl.priority ? funcs[j]->func_decl.priority : MAX_PRIORITY;
			if (pj < pi)
			{
				Decl *tmp = funcs[i];
				funcs[i]  = funcs[j];
				funcs[j]  = tmp;
			}
		}
	}
}

static void emit_runtime_init_and_fini(PirContext *ctx)
{
	sort_priority_funcs(ctx->init_funcs);
	sort_priority_funcs(ctx->fini_funcs);

	/* .data @__c3_rt_inited, i8, align 1 */
	pir_buf_append(&ctx->globals_buf, ".data @__c3_rt_inited, i8, align 1\n    .i8 0\n.enddata\n");

	/* Emit @__c3_init_globals() if any globals require runtime initialization */
	if (vec_size(ctx->runtime_init_vars) > 0)
	{
		PirFunc f = {0};
		f.ctx        = ctx;
		f.sym_name   = "__c3_init_globals";
		f.ret_type   = type_void;
		f.ret_lowered = type_void;
		f.block_live = true;
		f.last_dbg_file = -1;
		pir_buf_init(&f.alloca_buf);
		pir_buf_init(&f.body_buf);
		htable_init(&f.locals, 256);
		htable_init(&f.ast_cf, 64);

		FOREACH(Decl *, var, ctx->runtime_init_vars)
		{
			if (!var || !var->var.init_expr) continue;
			const char *vsym = (const char *)htable_get(&ctx->static_local_names, var);
			if (!vsym) vsym = pir_decl_sym(ctx, var);

			if (IS_OPTIONAL(var))
			{
				int gfp = pir_new_reg(&f);
				pir_buf_printf(&f.body_buf, "    %%v%d = addr ", gfp);
				pir_emit_sym(&f.body_buf, pir_fault_slot_sym(vsym));
				pir_buf_append_char(&f.body_buf, '\n');

				int l_after = pir_new_lbl(&f);
				PirCatch old_c = f.active_catch;
				f.active_catch = (PirCatch){ .catch_lbl = l_after, .fault_slot = gfp };

				PirVal v = pir_val_void();
				pir_emit_expr(&f, var->var.init_expr, &v);
				f.active_catch = old_c;
				if (f.block_live)
				{
					int gptr = pir_new_reg(&f);
					pir_buf_printf(&f.body_buf, "    %%v%d = addr ", gptr);
					pir_emit_sym(&f.body_buf, vsym);
					pir_buf_append_char(&f.body_buf, '\n');
					pir_store_value_to_slot(&f, gptr, pir_decl_type(var), v);
					pir_buf_printf(&f.body_buf, "    store.ptr null, %%v%d, align %d\n", gfp, ctx->ptr_align);
					pir_emit_jmp(&f, l_after);
				}
				pir_emit_label(&f, l_after);
				pir_clear_current_fault(&f);
			}
			else
			{
				PirVal v = pir_val_void();
				pir_emit_expr(&f, var->var.init_expr, &v);
				if (!f.block_live) continue;
				int gptr = pir_new_reg(&f);
				pir_buf_printf(&f.body_buf, "    %%v%d = addr ", gptr);
				pir_emit_sym(&f.body_buf, vsym);
				pir_buf_append_char(&f.body_buf, '\n');
				pir_store_value_to_slot(&f, gptr, pir_decl_type(var), v);
			}
		}
		if (f.block_live) pir_buf_append(&f.body_buf, "    ret\n");

		pir_buf_append(&ctx->funcs_buf, ".proc @__c3_init_globals () : void, cc \"c\"\nentry:\n");
		if (f.alloca_buf.len > 0) pir_buf_append_n(&ctx->funcs_buf, f.alloca_buf.data, f.alloca_buf.len);
		if (f.body_buf.len > 0) pir_buf_append_n(&ctx->funcs_buf, f.body_buf.data, f.body_buf.len);
		pir_buf_append(&ctx->funcs_buf, ".endproc\n\n");

		pir_buf_free(&f.alloca_buf);
		pir_buf_free(&f.body_buf);
		pir_free_htable_values(&f.locals);
		pir_free_htable_values(&f.ast_cf);
	}

	/* Emit @__c3_init_runtime() */
	pir_buf_append(&ctx->funcs_buf,
		".proc @__c3_init_runtime () : void, cc \"c\"\n"
		"entry:\n"
		"    %ip = addr @__c3_rt_inited\n"
		"    %iv = load.i8 %ip, align 1\n"
		"    %done = cmp_ne.i8 %iv, 0\n"
		"    br %done, ret_early, do_init\n"
		"ret_early:\n"
		"    ret\n"
		"do_init:\n"
		"    store.i8 1, %ip, align 1\n");
	if (vec_size(ctx->runtime_init_vars) > 0)
	{
		pir_buf_append(&ctx->funcs_buf, "    call @__c3_init_globals()\n");
	}
	FOREACH(Decl *, fn, ctx->init_funcs)
	{
		pir_buf_append(&ctx->funcs_buf, "    call ");
		pir_emit_sym(&ctx->funcs_buf, pir_decl_sym(ctx, fn));
		pir_buf_append(&ctx->funcs_buf, "()\n");
	}
	pir_buf_append(&ctx->funcs_buf, "    ret\n.endproc\n\n");

	/* Emit @__c3_fini_runtime() — runs @finalizer in reverse priority order (matching LLVM LIFO atexit) */
	pir_buf_append(&ctx->funcs_buf,
		".proc @__c3_fini_runtime () : void, cc \"c\"\nentry:\n");
	for (int i = vec_size(ctx->fini_funcs) - 1; i >= 0; i--)
	{
		Decl *fn = ctx->fini_funcs[i];
		pir_buf_append(&ctx->funcs_buf, "    call ");
		pir_emit_sym(&ctx->funcs_buf, pir_decl_sym(ctx, fn));
		pir_buf_append(&ctx->funcs_buf, "()\n");
	}
	pir_buf_append(&ctx->funcs_buf, "    ret\n.endproc\n\n");
}

/* =========================================================================
 * Whole-Program Module Emission & c_gen Hook
 * ========================================================================= */

static void try_emit_func(PirContext *ctx, Decl *fn)
{
	if (!fn) return;
	fn = pir_decl_unwrap(fn);
	if (!fn || fn->decl_kind != DECL_FUNC || fn->is_template || fn->func_decl.attr_interface_method) return;
	if (!pir_decl_is_live(fn)) return;
	if (fn->is_extern || !fn->func_decl.body)
	{
		return;
	}
	const char *sym = pir_decl_sym(ctx, fn);
	if (htable_get(&ctx->defined_funcs, (void *)sym)) return;
	htable_set(&ctx->defined_funcs, (void *)sym, (void *)1);

	if (fn->func_decl.attr_init) vec_add(ctx->init_funcs, fn);
	if (fn->func_decl.attr_finalizer) vec_add(ctx->fini_funcs, fn);

	pir_emit_function_def(ctx, fn);
}

void pir_emit_module_all(PirContext *ctx, Module **modules, int module_count)
{
	ctx->target_triple  = g_pir_bridge.target_triple ? g_pir_bridge.target_triple : pir_default_host_triple();
	snprintf(ctx->arch, sizeof(ctx->arch), "%s", g_pir_bridge.arch);
	ctx->emit_debug_loc = g_pir_bridge.emit_debug_loc;
	ctx->interp_mode    = g_pir_bridge.interp_mode;
	ctx->is_big_endian  = g_pir_bridge.is_big_endian;
	ctx->ptr_bytes      = g_pir_bridge.ptr_bytes > 0 ? g_pir_bridge.ptr_bytes : (compiler.platform.width_pointer / 8);
	if (ctx->ptr_bytes != 2 && ctx->ptr_bytes != 4 && ctx->ptr_bytes != 8) ctx->ptr_bytes = 8;
	ctx->ptr_align      = g_pir_bridge.ptr_align > 0 ? g_pir_bridge.ptr_align : ctx->ptr_bytes;
	ctx->c_int_bytes    = g_pir_bridge.c_int_bytes > 0 ? g_pir_bridge.c_int_bytes : (ctx->ptr_bytes == 2 ? 2 : 4);
	ctx->iptr_ty        = (ctx->ptr_bytes == 2) ? "i16" : (ctx->ptr_bytes == 4) ? "i32" : "i64";

	pir_buf_init(&ctx->files_buf);
	pir_buf_init(&ctx->dbg_buf);
	pir_buf_init(&ctx->types_buf);
	pir_buf_init(&ctx->sigs_buf);
	pir_buf_init(&ctx->externs_buf);
	pir_buf_init(&ctx->rodata_buf);
	pir_buf_init(&ctx->globals_buf);
	pir_buf_init(&ctx->funcs_buf);

	htable_init(&ctx->decl_names, 16384);
	htable_init(&ctx->type_names, 4096);
	htable_init(&ctx->emitted_types, 4096);
	htable_init(&ctx->emitted_sigs, 2048);
	htable_init(&ctx->emitted_externs, 4096);
	htable_init(&ctx->defined_funcs, 8192);
	htable_init(&ctx->defined_globals, 8192);
	htable_init(&ctx->emitted_faults, 1024);
	htable_init(&ctx->emitted_typeids, 4096);
	htable_init(&ctx->needed_typeids, 4096);
	htable_init(&ctx->emitted_dyn_funcs, 512);
	htable_init(&ctx->emitted_enum_assoc, 1024);
	htable_init(&ctx->file_ids, 256);
	htable_init(&ctx->static_local_names, 1024);
	htable_init(&ctx->dbg_base_types, 64);

	if (ctx->emit_debug_loc)
	{
		pir_dbg_init_cu(ctx);
	}

	pir_emit_builtin_types(ctx);

	/* TLS current fault slot */
	pir_buf_printf(&ctx->globals_buf, ".tls @__c3_current_fault, ptr, align %d\n    .ptr null\n.enddata\n", ctx->ptr_align);

	/* Pass 1: Pre-register all defined function & global symbols so externs don't duplicate */
	for (int m = 0; m < module_count; m++)
	{
		Module *mod = modules[m];
		if (!mod || !vec_size(mod->units)) continue;
		if (compiler.build.emit_stdlib == EMIT_STDLIB_OFF && module_is_stdlib(mod)) continue;

		FOREACH(CompilationUnit *, unit, mod->units)
		{
			if (!unit) continue;
			FOREACH(Decl *, e, unit->enums)
			{
				emit_enum_assoc_tables(ctx, e);
			}
			FOREACH(Decl *, v, unit->vars)
			{
				if (!v || v->replacement || v->is_template) continue;
				v = pir_decl_unwrap(v);
				if (!v || v->decl_kind != DECL_VAR || !pir_is_file_global(v)) continue;
				if (!v->is_extern && !pir_decl_is_live(v)) continue;
				pir_emit_global_def(ctx, v, NULL, false);
			}
		}
	}

	/* Pass 2: Emit all function bodies */
	for (int m = 0; m < module_count; m++)
	{
		Module *mod = modules[m];
		if (!mod || !vec_size(mod->units)) continue;
		if (compiler.build.emit_stdlib == EMIT_STDLIB_OFF && module_is_stdlib(mod)) continue;

		FOREACH(CompilationUnit *, unit, mod->units)
		{
			if (!unit) continue;
			FOREACH(Decl *, fn, unit->functions)
			{
				try_emit_func(ctx, fn);
			}
			FOREACH(Decl *, fn, unit->lambdas)
			{
				try_emit_func(ctx, fn);
			}
			if (unit->main_function && unit->main_function->is_synthetic)
			{
				try_emit_func(ctx, unit->main_function);
			}
			FOREACH(Decl *, fn, unit->methods)
			{
				try_emit_func(ctx, fn);
			}
		}
	}

	/* Pass 3: Emit static local variables discovered while emitting functions */
	FOREACH(Decl *, sl, ctx->static_local_decls)
	{
		const char *sl_sym = (const char *)htable_get(&ctx->static_local_names, sl);
		if (sl_sym) pir_emit_global_def(ctx, sl, sl_sym, true);
	}

	/* Pass 4: Emit dynamic dispatchers, runtime helpers, init/fini, typeids & faults */
	emit_dyn_dispatchers(ctx);
	emit_runtime_init_and_fini(ctx);
	emit_runtime_helper_funcs(ctx);
	pir_emit_all_typeids_and_faults(ctx);

	/* Pass 5: Assemble final PIR v1.0.0 HIR module */
	PirBuf *out = &g_pir_bridge.output;
	pir_buf_clear(out);
	pir_buf_printf(out, "; Generated by c3-pir (C3 %s -> PIR v1.0.0 HIR)\n", COMPILER_VERSION);
	pir_buf_printf(out, ".target \"%s\"\n", ctx->target_triple);
	if (ctx->files_buf.len > 0)
	{
		pir_buf_append_char(out, '\n');
		pir_buf_append_n(out, ctx->files_buf.data, ctx->files_buf.len);
	}
	if (ctx->dbg_buf.len > 0)
	{
		pir_buf_append_char(out, '\n');
		pir_buf_append_n(out, ctx->dbg_buf.data, ctx->dbg_buf.len);
	}
	if (ctx->types_buf.len > 0)
	{
		pir_buf_append_char(out, '\n');
		pir_buf_append_n(out, ctx->types_buf.data, ctx->types_buf.len);
	}
	if (ctx->sigs_buf.len > 0)
	{
		pir_buf_append_char(out, '\n');
		pir_buf_append_n(out, ctx->sigs_buf.data, ctx->sigs_buf.len);
	}
	if (ctx->externs_buf.len > 0)
	{
		pir_buf_append_char(out, '\n');
		pir_buf_append_n(out, ctx->externs_buf.data, ctx->externs_buf.len);
	}
	if (ctx->rodata_buf.len > 0)
	{
		pir_buf_append_char(out, '\n');
		pir_buf_append_n(out, ctx->rodata_buf.data, ctx->rodata_buf.len);
	}
	if (ctx->globals_buf.len > 0)
	{
		pir_buf_append_char(out, '\n');
		pir_buf_append_n(out, ctx->globals_buf.data, ctx->globals_buf.len);
	}
	if (ctx->funcs_buf.len > 0)
	{
		pir_buf_append_char(out, '\n');
		pir_buf_append_n(out, ctx->funcs_buf.data, ctx->funcs_buf.len);
	}

	pir_buf_free(&ctx->files_buf);
	pir_buf_free(&ctx->dbg_buf);
	pir_buf_free(&ctx->types_buf);
	pir_buf_free(&ctx->sigs_buf);
	pir_buf_free(&ctx->externs_buf);
	pir_buf_free(&ctx->rodata_buf);
	pir_buf_free(&ctx->globals_buf);
	pir_buf_free(&ctx->funcs_buf);
}

/* =========================================================================
 * Upstream c3c Backend Hook (Zero-Upstream-Edits Entrypoint)
 * ========================================================================= */

void **c_gen(Module **modules, int module_count)
{
	PirContext ctx;
	memset(&ctx, 0, sizeof(ctx));
	pir_emit_module_all(&ctx, modules, module_count);
	g_pir_bridge.generated = true;
	/* Exit cleanly back to main.c's setjmp handler before c3c invokes any C compiler or linker */
	exit_compiler(COMPILER_SUCCESS_EXIT);
	UNREACHABLE
}

bool c_codegen(void *context, const char **object_name)
{
	(void)context;
	if (object_name) *object_name = NULL;
	return true;
}

size_t c_codegen_cost(void *context)
{
	(void)context;
	return 0;
}
