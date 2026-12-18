/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "pir_internal.h"
#include <math.h>

/* =========================================================================
 * Bitstruct Helpers
 * ========================================================================= */

bool pir_is_bitstruct_array(Type *type, Decl **out_decl)
{
	if (!pir_valid_type(type)) return false;
	type = pir_unwrap_alias(type);
	if (type->type_kind == TYPE_POINTER && pir_valid_type(type->pointer))
	{
		type = pir_unwrap_alias(type->pointer);
	}
	if (type->type_kind != TYPE_BITSTRUCT || !type->decl) return false;
	Decl *d = type->decl;
	if (out_decl) *out_decl = d;
	if (!d->strukt.container_type || !pir_valid_type(d->strukt.container_type->type)) return false;
	return pir_lower_type(d->strukt.container_type->type)->type_kind == TYPE_ARRAY;
}

bool pir_is_bitstruct_big_endian(PirContext *ctx, Decl *d)
{
	if (!d || d->decl_kind != DECL_BITSTRUCT) return false;
	if (d->strukt.big_endian) return true;
	if (d->strukt.little_endian) return false;
	return ctx ? ctx->is_big_endian : g_pir_bridge.is_big_endian;
}

bool pir_is_bitstruct_requires_byteswap(PirContext *ctx, Decl *d)
{
	if (!d || d->decl_kind != DECL_BITSTRUCT) return false;
	bool host_be = ctx ? ctx->is_big_endian : g_pir_bridge.is_big_endian;
	if (d->strukt.big_endian && !host_be) return true;
	if (d->strukt.little_endian && host_be) return true;
	return false;
}

void pir_get_bitstruct_member_bits(Decl *m, int *out_start, int *out_end)
{
	int sb = 0, eb = 0;
	if (m && m->decl_kind == DECL_VAR && m->var.kind == VARDECL_BITMEMBER)
	{
		sb = (int)m->var.start_bit;
		eb = (int)m->var.end_bit;
	}
	if (eb < sb) eb = sb;
	if (out_start) *out_start = sb;
	if (out_end)   *out_end   = eb;
}

int pir_bswap_scalar_reg(PirFunc *f, int val_reg, Type *t)
{
	t = pir_lower_type(t);
	size_t sz = pir_type_size(t);
	if (sz <= 1) return val_reg;
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = bswap.%s %%v%d\n", r, pir_scalar_type_str(f->ctx, t), val_reg);
	return r;
}

static Decl *find_bitstruct_decl(Type *t)
{
	if (!pir_valid_type(t)) return NULL;
	t = pir_unwrap_alias(t);
	if (t->type_kind == TYPE_POINTER && pir_valid_type(t->pointer)) t = pir_unwrap_alias(t->pointer);
	if (t->type_kind == TYPE_OPTIONAL && pir_valid_type(t->optional)) t = pir_unwrap_alias(t->optional);
	if (t->type_kind == TYPE_BITSTRUCT) return t->decl;
	return NULL;
}

bool pir_find_member_offset_rec(Decl *parent_decl, Decl *member, int64_t *out_off, Decl **out_bs)
{
	if (!parent_decl || !member || !decl_has_members(parent_decl) || !parent_decl->strukt.members) return false;
	Decl *um = pir_decl_unwrap(member);
	bool is_union = (parent_decl->decl_kind == DECL_UNION);

	FOREACH(Decl *, m, parent_decl->strukt.members)
	{
		if (pir_decl_unwrap(m) == um)
		{
			if (parent_decl->decl_kind == DECL_BITSTRUCT)
			{
				if (out_bs) *out_bs = parent_decl;
			}
			else if (!is_union)
			{
				*out_off += (int64_t)m->offset;
			}
			return true;
		}
	}
	FOREACH(Decl *, m, parent_decl->strukt.members)
	{
		if (m->name && member->name && strcmp(m->name, member->name) == 0)
		{
			if (parent_decl->decl_kind == DECL_BITSTRUCT)
			{
				if (out_bs) *out_bs = parent_decl;
			}
			else if (!is_union)
			{
				*out_off += (int64_t)m->offset;
			}
			return true;
		}
	}
	FOREACH(Decl *, m, parent_decl->strukt.members)
	{
		bool is_sub = (m->decl_kind == DECL_STRUCT || m->decl_kind == DECL_UNION ||
		               m->decl_kind == DECL_BITSTRUCT || m->is_substruct || !m->name);
		if (!is_sub) continue;
		Decl *sub = (m->decl_kind == DECL_STRUCT || m->decl_kind == DECL_UNION || m->decl_kind == DECL_BITSTRUCT)
		                ? m
		                : (pir_valid_type(m->type) ? type_flatten(m->type)->decl : NULL);
		if (!sub || sub == parent_decl) continue;
		int64_t sub_off = 0;
		Decl *sub_bs    = NULL;
		if (pir_find_member_offset_rec(sub, member, &sub_off, &sub_bs))
		{
			*out_off += (is_union ? 0 : (int64_t)m->offset) + sub_off;
			if (out_bs && sub_bs) *out_bs = sub_bs;
			return true;
		}
	}
	return false;
}

Decl *pir_struct_decl_from_type(Type *t)
{
	if (!pir_valid_type(t)) return NULL;
	t = pir_unwrap_alias(t);
	if (t->type_kind == TYPE_POINTER && pir_valid_type(t->pointer)) t = pir_unwrap_alias(t->pointer);
	if (t->type_kind == TYPE_OPTIONAL && pir_valid_type(t->optional)) t = pir_unwrap_alias(t->optional);
	if (t->type_kind == TYPE_TYPEDEF && t->decl && t->decl->distinct) t = pir_unwrap_alias(t->decl->distinct->type);
	if (t->type_kind == TYPE_STRUCT || t->type_kind == TYPE_UNION || t->type_kind == TYPE_BITSTRUCT) return t->decl;
	return NULL;
}

typedef struct {
	int bidx;
	int bib;
	int step;
	int shift;
	uint32_t smask;
} PirBitstructChunk;

static PirBitstructChunk pir_bitstruct_next_chunk(int sb, int bit_size, int done, bool rev)
{
	int bit   = sb + done;
	int bidx  = bit / 8;
	int bib   = bit % 8;
	int rem_b = 8 - bib;
	int rem_t = bit_size - done;
	int step  = rem_t < rem_b ? rem_t : rem_b;
	int shift = rev ? (bit_size - done - step) : done;
	return (PirBitstructChunk){
		.bidx  = bidx,
		.bib   = bib,
		.step  = step,
		.shift = shift,
		.smask = (1u << step) - 1u,
	};
}

static bool is_bitstruct_lvalue(Expr *e)
{
	return e && (e->expr_kind == EXPR_BITACCESS ||
	             (e->expr_kind == EXPR_ACCESS_RESOLVED && e->access_resolved_expr.ref &&
	              e->access_resolved_expr.ref->decl_kind == DECL_VAR &&
	              e->access_resolved_expr.ref->var.kind == VARDECL_BITMEMBER));
}

static int resolve_bitstruct_base(PirFunc *f, Expr *parent_expr, Decl *member, Decl **out_bs_decl, size_t *out_align)
{
	Decl *parent_decl = pir_struct_decl_from_type(parent_expr->type);
	Decl *bs_decl     = find_bitstruct_decl(parent_expr->type);
	int64_t bs_off    = 0;
	if (!bs_decl && parent_decl)
	{
		pir_find_member_offset_rec(parent_decl, member, &bs_off, &bs_decl);
	}
	if (out_bs_decl) *out_bs_decl = bs_decl;

	PirVal pv = pir_val_void();
	int base_ptr = 0;
	size_t pal   = 0;
	if (parent_expr->type && pir_lower_type(parent_expr->type)->type_kind == TYPE_POINTER)
	{
		pir_emit_expr(f, parent_expr, &pv);
		base_ptr = pir_rvalue(f, pv).reg;
		Type *pt = pir_lower_type(parent_expr->type);
		pal = pir_valid_type(pt->pointer) ? pir_type_align(pt->pointer) : 0;
	}
	else
	{
		pir_emit_lvalue_addr(f, parent_expr, &pv);
		base_ptr = pv.reg;
		pal = pv.align ? pv.align : pir_type_align(parent_expr->type);
	}
	if (parent_decl && parent_decl->strukt.is_packed) pal = 1;
	if (out_align) *out_align = pal ? pir_gcd_pow2(pal, (size_t)bs_off) : 0;
	return pir_emit_ptr_offset(f, base_ptr, bs_off);
}

static PirVal pir_emit_bitstruct_read_at(PirFunc *f, int base_ptr, Decl *bs_decl, Decl *member, Type *result_type, size_t base_align)
{
	Type *ct = (bs_decl && bs_decl->strukt.container_type)
	               ? pir_lower_type(bs_decl->strukt.container_type->type)
	               : type_uint;
	int sb = 0, eb = 0;
	pir_get_bitstruct_member_bits(member, &sb, &eb);
	int bit_size = eb - sb + 1;
	if (bit_size <= 0) bit_size = 1;

	result_type = pir_lower_type(result_type);
	if (ct->type_kind == TYPE_ARRAY)
	{
		bool rev        = pir_is_bitstruct_big_endian(f->ctx, bs_decl);
		bool wide       = (bit_size > 64);
		int acc_bits    = wide ? 128 : 64;
		const char *aty = wide ? "i128" : "i64";
		int acc         = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = const.%s 0\n", acc, aty);
		for (int done = 0; done < bit_size;)
		{
			PirBitstructChunk ck = pir_bitstruct_next_chunk(sb, bit_size, done, rev);
			int bp  = pir_emit_ptr_offset(f, base_ptr, ck.bidx);
			int b8  = pir_emit_load_scalar(f, bp, type_char, 1);
			int bw  = pir_new_reg(f);
			int sh1 = pir_new_reg(f);
			int msk = pir_new_reg(f);
			int sh2 = pir_new_reg(f);
			int nx  = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = zext.%s %%v%d\n", bw, aty, b8);
			pir_buf_printf(&f->body_buf, "    %%v%d = shr.%s %%v%d, %d\n", sh1, aty, bw, ck.bib);
			pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %u\n", msk, aty, sh1, ck.smask);
			pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %d\n", sh2, aty, msk, ck.shift);
			pir_buf_printf(&f->body_buf, "    %%v%d = or.%s %%v%d, %%v%d\n", nx, aty, acc, sh2);
			acc = nx;
			done += ck.step;
		}
		if (type_is_signed(result_type) && bit_size < acc_bits)
		{
			int s1 = pir_new_reg(f), s2 = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %d\n", s1, aty, acc, acc_bits - bit_size);
			pir_buf_printf(&f->body_buf, "    %%v%d = sar.%s %%v%d, %d\n", s2, aty, s1, acc_bits - bit_size);
			acc = s2;
		}
		Type *acc_type = wide ? (type_is_signed(result_type) ? type_i128 : type_u128)
		                      : (type_is_signed(result_type) ? type_long : type_ulong);
		return pir_coerce_scalar(f, (PirVal){ .reg = acc, .type = acc_type, .is_addr = false }, result_type);
	}

	size_t c_al = base_align ? pir_min_align(base_align, pir_type_align(ct)) : 0;
	int raw = pir_emit_load_scalar(f, base_ptr, ct, c_al);
	if (pir_is_bitstruct_requires_byteswap(f->ctx, bs_decl)) raw = pir_bswap_scalar_reg(f, raw, ct);
	int cbits = (int)(pir_type_size(ct) * 8);
	const char *cts = pir_scalar_type_str(f->ctx, ct);
	int extracted = raw;
	if (bit_size < cbits)
	{
		int top_shift = cbits - (eb + 1);
		int sh_left = raw;
		if (top_shift > 0)
		{
			sh_left = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %d\n", sh_left, cts, raw, top_shift);
		}
		int sh_right = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %d\n",
		               sh_right, type_is_signed(result_type) ? "sar" : "shr", cts, sh_left, cbits - bit_size);
		extracted = sh_right;
	}
	Type *src_ct = type_int;
	switch (cbits)
	{
		case 8:   src_ct = type_is_signed(result_type) ? type_ichar : type_char; break;
		case 16:  src_ct = type_is_signed(result_type) ? type_short : type_ushort; break;
		case 32:  src_ct = type_is_signed(result_type) ? type_int : type_uint; break;
		case 64:  src_ct = type_is_signed(result_type) ? type_long : type_ulong; break;
		case 128: src_ct = type_is_signed(result_type) ? type_i128 : type_u128; break;
		default:  break;
	}
	return pir_coerce_scalar(f, (PirVal){ .reg = extracted, .type = src_ct, .is_addr = false }, result_type);
}

static PirVal emit_bitstruct_read(PirFunc *f, Expr *parent_expr, Decl *member, Type *result_type)
{
	Decl *bs_decl = NULL;
	size_t base_align = 0;
	int base_ptr = resolve_bitstruct_base(f, parent_expr, member, &bs_decl, &base_align);
	return pir_emit_bitstruct_read_at(f, base_ptr, bs_decl, member, result_type, base_align);
}

static void pir_emit_bitstruct_store_at(PirFunc *f, int base_ptr, Decl *bs_decl, Decl *member, PirVal rhs, size_t base_align)
{
	Type *ct = (bs_decl && bs_decl->strukt.container_type)
	               ? pir_lower_type(bs_decl->strukt.container_type->type)
	               : type_uint;
	int sb = 0, eb = 0;
	pir_get_bitstruct_member_bits(member, &sb, &eb);
	int bit_size = eb - sb + 1;
	if (bit_size <= 0) bit_size = 1;

	if (ct->type_kind == TYPE_ARRAY)
	{
		bool rev        = pir_is_bitstruct_big_endian(f->ctx, bs_decl);
		bool wide       = (bit_size > 64);
		const char *aty = wide ? "i128" : "i64";
		PirVal vw       = pir_coerce_scalar(f, rhs, wide ? type_u128 : type_ulong);
		for (int done = 0; done < bit_size;)
		{
			PirBitstructChunk ck = pir_bitstruct_next_chunk(sb, bit_size, done, rev);
			uint8_t bmask        = (uint8_t)(ck.smask << ck.bib);

			int bp  = pir_emit_ptr_offset(f, base_ptr, ck.bidx);
			int old = pir_emit_load_scalar(f, bp, type_char, 1);
			int clr = pir_new_reg(f);
			int sh  = pir_new_reg(f);
			int msk = pir_new_reg(f);
			int tr8 = pir_new_reg(f);
			int ins = pir_new_reg(f);
			int fin = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %u\n", clr, old, (unsigned)(uint8_t)(~bmask));
			pir_buf_printf(&f->body_buf, "    %%v%d = shr.%s %%v%d, %d\n", sh, aty, vw.reg, ck.shift);
			pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %u\n", msk, aty, sh, ck.smask);
			pir_buf_printf(&f->body_buf, "    %%v%d = trunc.i8 %%v%d\n", tr8, msk);
			pir_buf_printf(&f->body_buf, "    %%v%d = shl.i8 %%v%d, %d\n", ins, tr8, ck.bib);
			pir_buf_printf(&f->body_buf, "    %%v%d = or.i8 %%v%d, %%v%d\n", fin, clr, ins);
			pir_emit_store_scalar(f, fin, bp, type_char, 1);
			done += ck.step;
		}
		return;
	}

	size_t c_al = base_align ? pir_min_align(base_align, pir_type_align(ct)) : 0;
	int cbits = (int)(pir_type_size(ct) * 8);
	const char *cts = pir_scalar_type_str(f->ctx, ct);
	int cur = pir_emit_load_scalar(f, base_ptr, ct, c_al);
	if (pir_is_bitstruct_requires_byteswap(f->ctx, bs_decl)) cur = pir_bswap_scalar_reg(f, cur, ct);

	PirVal vr = pir_coerce_scalar(f, rhs, ct);
	int updated = vr.reg;
	if (bit_size < cbits)
	{
		if (cbits == 128)
		{
			/* Compute 128-bit value mask and clear mask directly in PIR i128 */
			int ones = pir_new_reg(f);
			int vmask = pir_new_reg(f);
			int masked_v = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = sub.i128 0, 1\n", ones);
			pir_buf_printf(&f->body_buf, "    %%v%d = shr.i128 %%v%d, %d\n", vmask, ones, 128 - bit_size);
			pir_buf_printf(&f->body_buf, "    %%v%d = and.i128 %%v%d, %%v%d\n", masked_v, vr.reg, vmask);
			int placed = masked_v;
			int smask  = vmask;
			if (sb > 0)
			{
				placed = pir_new_reg(f);
				smask  = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = shl.i128 %%v%d, %d\n", placed, masked_v, sb);
				pir_buf_printf(&f->body_buf, "    %%v%d = shl.i128 %%v%d, %d\n", smask, vmask, sb);
			}
			int inv_mask = pir_new_reg(f);
			int cleared  = pir_new_reg(f);
			updated      = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = xor.i128 %%v%d, %%v%d\n", inv_mask, smask, ones);
			pir_buf_printf(&f->body_buf, "    %%v%d = and.i128 %%v%d, %%v%d\n", cleared, cur, inv_mask);
			pir_buf_printf(&f->body_buf, "    %%v%d = or.i128 %%v%d, %%v%d\n", updated, cleared, placed);
		}
		else
		{
			uint64_t mask       = (bit_size >= 64) ? ~0ULL : ((1ULL << bit_size) - 1ULL);
			uint64_t shift_mask = (sb >= 64) ? 0ULL : (mask << sb);
			uint64_t inv_mask   = ~shift_mask;
			if (cbits == 8) inv_mask &= 0xffULL;
			else if (cbits == 16) inv_mask &= 0xffffULL;
			else if (cbits == 32) inv_mask &= 0xffffffffULL;

			int masked_v = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %" PRIu64 "\n", masked_v, cts, vr.reg, mask);
			int placed = masked_v;
			if (sb > 0)
			{
				placed = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %d\n", placed, cts, masked_v, sb);
			}
			int cleared = pir_new_reg(f);
			updated     = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %" PRIu64 "\n", cleared, cts, cur, inv_mask);
			pir_buf_printf(&f->body_buf, "    %%v%d = or.%s %%v%d, %%v%d\n", updated, cts, cleared, placed);
		}
	}
	if (pir_is_bitstruct_requires_byteswap(f->ctx, bs_decl)) updated = pir_bswap_scalar_reg(f, updated, ct);
	pir_emit_store_scalar(f, updated, base_ptr, ct, c_al);
}

static void pir_emit_designated_store_path(PirFunc *f, int slot, int64_t cur_off, Type *cur_t,
                                           Type *bit_parent_t, DesignatorElement **path, int step,
                                           int path_len, PirVal mv)
{
	if (step >= path_len)
	{
		int fp = pir_emit_ptr_offset(f, slot, cur_off);
		pir_store_value_to_slot(f, fp, cur_t, mv);
		return;
	}
	DesignatorElement *de = path[step];
	if (de->kind == DESIGNATOR_FIELD)
	{
		Decl *td = pir_unwrap_alias(bit_parent_t)->decl;
		if (td && td->decl_kind == DECL_BITSTRUCT && td->strukt.members)
		{
			Decl *bit_member = td->strukt.members[de->index];
			int base = pir_emit_ptr_offset(f, slot, cur_off);
			pir_emit_bitstruct_store_at(f, base, td, bit_member, mv, 0);
			return;
		}
		if (cur_t->decl && cur_t->decl->strukt.members)
		{
			Decl *m = cur_t->decl->strukt.members[de->index];
			int64_t next_off = cur_off + (cur_t->type_kind == TYPE_STRUCT ? (int64_t)m->offset : 0);
			pir_emit_designated_store_path(f, slot, next_off, pir_decl_type(m), m->type,
			                               path, step + 1, path_len, mv);
			return;
		}
	}
	else if (de->kind == DESIGNATOR_ARRAY && pir_type_is_vec_or_arr(cur_t))
	{
		Type *elt = pir_lower_type(cur_t->array.base);
		int64_t next_off = cur_off + (int64_t)((size_t)de->index * pir_type_size(elt));
		pir_emit_designated_store_path(f, slot, next_off, elt, elt, path, step + 1, path_len, mv);
		return;
	}
	else if (de->kind == DESIGNATOR_RANGE && pir_type_is_vec_or_arr(cur_t))
	{
		Type *elt  = pir_lower_type(cur_t->array.base);
		size_t esz = pir_type_size(elt);
		for (ArrayIndex idx = de->index; idx <= de->index_end; idx++)
		{
			int64_t next_off = cur_off + (int64_t)((size_t)idx * esz);
			pir_emit_designated_store_path(f, slot, next_off, elt, elt, path, step + 1, path_len, mv);
		}
		return;
	}
	pir_emit_designated_store_path(f, slot, cur_off, cur_t, bit_parent_t, path, step + 1, path_len, mv);
}

/* =========================================================================
 * Lvalue Address Resolution
 * ========================================================================= */

static int emit_subscript_elem_ptr(PirFunc *f, Expr *parent_e, SubscriptIndex idx_info, Type **out_elem_type, size_t *out_align)
{
	Type *pt = pir_expr_type(parent_e);
	Type *et = type_char;
	int base_ptr = 0;
	int len_reg  = 0;
	size_t base_align = 0;

	if (pt->type_kind == TYPE_POINTER)
	{
		et = pir_lower_type(pt->pointer);
		base_align = pir_type_align(et);
		PirVal pv = pir_val_void();
		pir_emit_expr(f, parent_e, &pv);
		base_ptr = pir_rvalue(f, pv).reg;
	}
	else if (pt->type_kind == TYPE_SLICE)
	{
		et = pir_lower_type(pt->array.base);
		base_align = pir_type_align(et);
		PirVal pv = pir_val_void();
		pir_emit_expr(f, parent_e, &pv);
		PirVal pa = pir_to_addr(f, pv);
		base_ptr  = pir_emit_load_scalar(f, pa.reg, type_voidptr, (size_t)f->ctx->ptr_align);
		if (idx_info.start_from_end)
		{
			int lp = pir_emit_ptr_offset(f, pa.reg, f->ctx->ptr_bytes);
			len_reg = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n",
			               len_reg, f->ctx->iptr_ty, lp, f->ctx->ptr_align);
		}
	}
	else if (pir_type_is_vec_or_arr(pt))
	{
		et = pir_lower_type(pt->array.base);
		PirVal pa = pir_val_void();
		pir_emit_lvalue_addr(f, parent_e, &pa);
		base_ptr = pa.reg;
		base_align = pa.align ? pa.align : pir_type_align(pt);
		if (idx_info.start_from_end)
		{
			len_reg = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %llu\n",
			               len_reg, f->ctx->iptr_ty, (unsigned long long)pt->array.len);
		}
	}
	else
	{
		PirVal pa = pir_val_void();
		pir_emit_lvalue_addr(f, parent_e, &pa);
		base_ptr = pa.reg;
		base_align = pa.align;
	}

	PirVal iv = pir_val_void();
	pir_emit_expr(f, exprptr(idx_info.expr), &iv);
	PirVal iptr_v = pir_coerce_scalar(f, iv, type_sz);
	int idx_r = iptr_v.reg;
	if (idx_info.start_from_end && len_reg != 0)
	{
		int sub = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %%v%d\n", sub, f->ctx->iptr_ty, len_reg, idx_r);
		idx_r = sub;
	}
	size_t esz = pir_type_size(et);
	int off_r  = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = mul.%s %%v%d, %zu\n", off_r, f->ctx->iptr_ty, idx_r, esz);
	if (out_elem_type) *out_elem_type = et;
	if (out_align)
	{
		size_t ea = base_align ? pir_gcd_pow2(base_align, esz) : pir_type_align(et);
		*out_align = pir_min_align(ea, pir_type_align(et));
	}
	return pir_emit_ptr_add_reg(f, base_ptr, off_r);
}

void pir_emit_lvalue_addr(PirFunc *f, Expr *expr, PirVal *out)
{
	if (!expr || !f->block_live)
	{
		if (out) *out = pir_val_void();
		return;
	}
	Type *et = pir_expr_type(expr);

	switch (expr->expr_kind)
	{
		case EXPR_IDENTIFIER:
		{
			Decl *d = pir_decl_unwrap(expr->ident_expr);
			if (!d) break;
			if (d->decl_kind == DECL_FUNC)
			{
				if (d->is_extern || !d->func_decl.body) pir_ensure_extern_func(f->ctx, d);
				int r = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
				pir_emit_sym(&f->body_buf, pir_decl_sym(f->ctx, d));
				pir_buf_append_char(&f->body_buf, '\n');
				if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = true };
				return;
			}
			if (pir_is_file_global(d))
			{
				if (d->is_extern) pir_ensure_extern_global(f->ctx, d);
				const char *gsym = pir_decl_sym(f->ctx, d);
				Type *dt = pir_decl_type(d);
				int r = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
				pir_emit_sym(&f->body_buf, gsym);
				pir_buf_append_char(&f->body_buf, '\n');
				int fr = 0;
				if (IS_OPTIONAL(d))
				{
					fr = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = addr ", fr);
					pir_emit_sym(&f->body_buf, pir_fault_slot_sym(gsym));
					pir_buf_append_char(&f->body_buf, '\n');
				}
				size_t al = d->alignment ? (size_t)d->alignment : pir_type_align(dt);
				if (out)
				{
					*out = (PirVal){
						.reg = r, .type = dt, .is_addr = true,
						.fault_reg = fr, .fault_is_addr = (fr != 0),
						.align = al,
					};
				}
				return;
			}
			if (d->decl_kind == DECL_VAR && d->var.kind == VARDECL_CONST && d->var.init_expr && !d->var.is_static)
			{
				PirVal v = pir_val_void();
				pir_emit_expr(f, d->var.init_expr, &v);
				if (out) *out = pir_to_addr(f, v);
				return;
			}
			PirLocalInfo *li = pir_get_or_create_local(f, d);
			if (li->static_global_name)
			{
				int r = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
				pir_emit_sym(&f->body_buf, li->static_global_name);
				pir_buf_append_char(&f->body_buf, '\n');
				int fr = 0;
				if (IS_OPTIONAL(d))
				{
					fr = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = addr ", fr);
					pir_emit_sym(&f->body_buf, pir_fault_slot_sym(li->static_global_name));
					pir_buf_append_char(&f->body_buf, '\n');
				}
				size_t al = d->alignment ? (size_t)d->alignment : pir_type_align(li->type);
				if (out)
				{
					*out = (PirVal){
						.reg = r, .type = li->type, .is_addr = true,
						.fault_reg = fr, .fault_is_addr = (fr != 0),
						.align = al,
					};
				}
				return;
			}
			size_t al = d->alignment ? (size_t)d->alignment : pir_type_align(li->type);
			if (out)
			{
				*out = (PirVal){
					.reg = li->slot_reg,
					.type = li->type,
					.is_addr = true,
					.fault_reg = li->fault_slot_reg,
					.fault_is_addr = (li->fault_slot_reg != 0),
					.align = al,
				};
			}
			return;
		}
		case EXPR_DECL:
		{
			PirVal v = pir_val_void();
			pir_emit_local_decl(f, expr->decl_expr, &v);
			if (out) *out = v;
			return;
		}
		case EXPR_UNARY:
			if (expr->unary_expr.operator == UNARYOP_DEREF)
			{
				PirVal pv = pir_val_void();
				pir_emit_expr(f, expr->unary_expr.expr, &pv);
				PirVal rv = pir_rvalue(f, pv);
				if (out) *out = (PirVal){ .reg = rv.reg, .type = et, .is_addr = true, .align = pir_type_align(et) };
				return;
			}
			break;
		case EXPR_ACCESS_RESOLVED:
		{
			Expr *parent = expr->access_resolved_expr.parent;
			Decl *ref    = expr->access_resolved_expr.ref;
			Type *pt     = pir_expr_type(parent);

			/* Enum associated value lookup: enum_val.assoc_field */
			if (parent->type && pir_unwrap_alias(parent->type)->type_kind == TYPE_ENUM && ref)
			{
				Type *en_t = pir_unwrap_alias(parent->type);
				const char *asym = pir_enum_assoc_sym(f->ctx, en_t->decl, ref);
				PirVal ev = pir_val_void();
				pir_emit_expr(f, parent, &ev);
				PirVal idx = pir_coerce_scalar(f, ev, type_usz);
				int tbl = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = addr ", tbl);
				pir_emit_sym(&f->body_buf, asym);
				pir_buf_append_char(&f->body_buf, '\n');
				size_t esz = pir_type_size(et);
				int off = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = mul.%s %%v%d, %zu\n", off, f->ctx->iptr_ty, idx.reg, esz);
				int ep = pir_emit_ptr_add_reg(f, tbl, off);
				if (out) *out = (PirVal){ .reg = ep, .type = et, .is_addr = true, .align = pir_type_align(et) };
				return;
			}

			int base_ptr = 0;
			size_t parent_align = 0;
			int parent_fault = 0;
			bool parent_fault_is_addr = false;
			if (pt->type_kind == TYPE_POINTER)
			{
				PirVal pv = pir_val_void();
				pir_emit_expr(f, parent, &pv);
				base_ptr = pir_rvalue(f, pv).reg;
				parent_align = pir_valid_type(pt->pointer) ? pir_type_align(pt->pointer) : 1;
				parent_fault = pv.fault_reg;
				parent_fault_is_addr = pv.fault_is_addr;
			}
			else
			{
				PirVal pa = pir_val_void();
				pir_emit_lvalue_addr(f, parent, &pa);
				base_ptr = pa.reg;
				parent_align = pa.align ? pa.align : pir_type_align(pt);
				parent_fault = pa.fault_reg;
				parent_fault_is_addr = pa.fault_is_addr;
			}

			int64_t off = 0;
			Decl *pdecl = pir_struct_decl_from_type(parent->type);
			if (pdecl && ref && pir_find_member_offset_rec(pdecl, ref, &off, NULL))
			{
				/* Computed full recursive offset through anonymous structs/unions */
			}
			else if (ref && ref->decl_kind == DECL_VAR)
			{
				off = (int64_t)ref->offset;
			}
			if (pdecl && pdecl->strukt.is_packed) parent_align = 1;
			size_t field_align = pir_min_align(pir_gcd_pow2(parent_align, (size_t)off), pir_type_align(et));
			int fp = pir_emit_ptr_offset(f, base_ptr, off);
			if (out)
			{
				*out = (PirVal){
					.reg = fp, .type = et, .is_addr = true,
					.fault_reg = parent_fault, .fault_is_addr = parent_fault_is_addr,
					.align = field_align,
				};
			}
			return;
		}
		case EXPR_SUBSCRIPT:
		{
			Type *elem_t = et;
			size_t eal = 0;
			int ep = emit_subscript_elem_ptr(f, exprptr(expr->subscript_expr.expr), expr->subscript_expr.index, &elem_t, &eal);
			if (out)
			{
				*out = (PirVal){
					.reg = ep, .type = pir_type_is_zst(et) ? elem_t : et, .is_addr = true,
					.align = eal,
				};
			}
			return;
		}
		case EXPR_BUILTIN_ACCESS:
		{
			Expr *parent = exprptr(expr->builtin_access_expr.inner);
			PirVal pa = pir_val_void();
			pir_emit_lvalue_addr(f, parent, &pa);
			switch (expr->builtin_access_expr.kind)
			{
				case ACCESS_TYPEOFANY:
				{
					int fp = pir_emit_ptr_offset(f, pa.reg, f->ctx->ptr_bytes);
					if (out) *out = (PirVal){ .reg = fp, .type = et, .is_addr = true };
					return;
				}
				default:
					break;
			}
			break;
		}
		case EXPR_PTR_ACCESS:
		{
			PirVal pa = pir_val_void();
			pir_emit_lvalue_addr(f, expr->inner_expr, &pa);
			if (out) *out = (PirVal){ .reg = pa.reg, .type = et, .is_addr = true };
			return;
		}
		case EXPR_SLICE_LEN:
		{
			PirVal pa = pir_val_void();
			pir_emit_lvalue_addr(f, expr->inner_expr, &pa);
			int fp = pir_emit_ptr_offset(f, pa.reg, f->ctx->ptr_bytes);
			if (out) *out = (PirVal){ .reg = fp, .type = et, .is_addr = true };
			return;
		}
		case EXPR_OTHER_CONTEXT:
			pir_emit_lvalue_addr(f, expr->expr_other_context.inner, out);
			return;
		case EXPR_DEFAULT_ARG:
			pir_emit_lvalue_addr(f, expr->default_arg_expr.inner, out);
			return;
		case EXPR_RVALUE:
		case EXPR_MAYBE_DEREF:
			pir_emit_lvalue_addr(f, expr->inner_expr, out);
			return;
		default:
			break;
	}

	/* Fallback: evaluate as expression and spill to address */
	PirVal v = pir_val_void();
	pir_emit_expr(f, expr, &v);
	if (out) *out = pir_to_addr(f, v);
}

/* =========================================================================
 * Scalar & Vector Arithmetic Helpers
 * ========================================================================= */

static PirVal emit_scalar_binop(PirFunc *f, BinaryOp op, Type *res_type, PirVal lv, PirVal rv)
{
	Type *op_t = pir_lower_type(res_type);
	bool is_cmp = (op == BINARYOP_EQ || op == BINARYOP_NE || op == BINARYOP_LT ||
	               op == BINARYOP_LE || op == BINARYOP_GT || op == BINARYOP_GE);
	if (is_cmp)
	{
		op_t = pir_valid_type(lv.type) ? pir_lower_type(lv.type) : type_int;
	}

	/* Soft-represented floats (TYPE_BF16 as i16): compute in f32 */
	if (op_t->type_kind == TYPE_BF16)
	{
		Type *wt = type_float;
		PirVal wa = pir_coerce_scalar(f, lv, wt);
		PirVal wb = pir_coerce_scalar(f, rv, wt);
		PirVal wr = emit_scalar_binop(f, op, is_cmp ? type_bool : wt, wa, wb);
		return is_cmp ? wr : pir_coerce_scalar(f, wr, op_t);
	}

	PirVal a = pir_coerce_scalar(f, lv, op_t);
	PirVal b = pir_coerce_scalar(f, rv, op_t);
	const char *ts = pir_scalar_type_str(f->ctx, op_t);
	bool is_flt = pir_type_is_scalar_float(op_t);
	bool is_ptr = pir_type_is_ptr_like(op_t);
	bool is_s   = type_is_signed(op_t);

	int r = pir_new_reg(f);
	if (is_cmp)
	{
		const char *cop = "cmp_eq";
		if (is_flt)
		{
			switch (op)
			{
				case BINARYOP_EQ: cop = "fcmp_oeq"; break;
				case BINARYOP_NE: cop = "fcmp_une"; break;
				case BINARYOP_LT: cop = "fcmp_olt"; break;
				case BINARYOP_LE: cop = "fcmp_ole"; break;
				case BINARYOP_GT: cop = "fcmp_ogt"; break;
				case BINARYOP_GE: cop = "fcmp_oge"; break;
				default: break;
			}
		}
		else if (is_ptr)
		{
			switch (op)
			{
				case BINARYOP_EQ: cop = "cmp_eq"; break;
				case BINARYOP_NE: cop = "cmp_ne"; break;
				case BINARYOP_LT: cop = "cmp_lt_u"; break;
				case BINARYOP_LE: cop = "cmp_le_u"; break;
				case BINARYOP_GT: cop = "cmp_gt_u"; break;
				case BINARYOP_GE: cop = "cmp_ge_u"; break;
				default: break;
			}
		}
		else
		{
			switch (op)
			{
				case BINARYOP_EQ: cop = "cmp_eq"; break;
				case BINARYOP_NE: cop = "cmp_ne"; break;
				case BINARYOP_LT: cop = is_s ? "cmp_lt_s" : "cmp_lt_u"; break;
				case BINARYOP_LE: cop = is_s ? "cmp_le_s" : "cmp_le_u"; break;
				case BINARYOP_GT: cop = is_s ? "cmp_gt_s" : "cmp_gt_u"; break;
				case BINARYOP_GE: cop = is_s ? "cmp_ge_s" : "cmp_ge_u"; break;
				default: break;
			}
		}
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", r, cop, ts, a.reg, b.reg);
		return (PirVal){ .reg = r, .type = type_bool, .is_addr = false };
	}

	if (is_flt && op == BINARYOP_MOD)
	{
		bool is_f32 = (op_t->type_kind == TYPE_F32 || op_t->type_kind == TYPE_F16 || op_t->type_kind == TYPE_BF16);
		const char *fn = is_f32 ? "fmodf" : "fmod";
		const char *fts = is_f32 ? "f32" : "f64";
		char sig[96];
		snprintf(sig, sizeof(sig), "(%%p0: %s, %%p1: %s) : %s, cc \"c\"", fts, fts, fts);
		pir_ensure_extern_c_func(f->ctx, fn, sig);
		Type *ct = is_f32 ? type_float : type_double;
		PirVal x = pir_coerce_scalar(f, a, ct);
		PirVal y = pir_coerce_scalar(f, b, ct);
		pir_buf_printf(&f->body_buf, "    %%v%d = call @%s(%%v%d, %%v%d)\n", r, fn, x.reg, y.reg);
		return pir_coerce_scalar(f, (PirVal){ .reg = r, .type = ct, .is_addr = false }, op_t);
	}

	const char *inst = "add";
	switch (op)
	{
		case BINARYOP_ADD:     inst = is_flt ? "fadd" : "add"; break;
		case BINARYOP_SUB:     inst = is_flt ? "fsub" : "sub"; break;
		case BINARYOP_MULT:    inst = is_flt ? "fmul" : "mul"; break;
		case BINARYOP_DIV:     inst = is_flt ? "fdiv" : (is_s ? "div_s" : "div_u"); break;
		case BINARYOP_MOD:     inst = is_s ? "rem_s" : "rem_u"; break;
		case BINARYOP_SHL:     inst = "shl"; break;
		case BINARYOP_SHR:     inst = is_s ? "sar" : "shr"; break;
		case BINARYOP_BIT_AND: inst = "and"; break;
		case BINARYOP_BIT_OR:  inst = "or"; break;
		case BINARYOP_BIT_XOR: inst = "xor"; break;
		default: break;
	}
	pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", r, inst, ts, a.reg, b.reg);
	return (PirVal){ .reg = r, .type = op_t, .is_addr = false };
}

static BinaryOp compound_to_base_op(BinaryOp op)
{
	switch (op)
	{
		case BINARYOP_ADD_ASSIGN:     return BINARYOP_ADD;
		case BINARYOP_SUB_ASSIGN:     return BINARYOP_SUB;
		case BINARYOP_MULT_ASSIGN:    return BINARYOP_MULT;
		case BINARYOP_DIV_ASSIGN:     return BINARYOP_DIV;
		case BINARYOP_MOD_ASSIGN:     return BINARYOP_MOD;
		case BINARYOP_SHL_ASSIGN:     return BINARYOP_SHL;
		case BINARYOP_SHR_ASSIGN:     return BINARYOP_SHR;
		case BINARYOP_BIT_AND_ASSIGN: return BINARYOP_BIT_AND;
		case BINARYOP_BIT_OR_ASSIGN:  return BINARYOP_BIT_OR;
		case BINARYOP_BIT_XOR_ASSIGN: return BINARYOP_BIT_XOR;
		default:                      return BINARYOP_ASSIGN;
	}
}

static PirVal emit_vector_binop(PirFunc *f, BinaryOp op, Type *res_type, PirVal lv, PirVal rv)
{
	Type *lt = pir_lower_type(lv.type);
	Type *let = pir_lower_type(lt->array.base);
	size_t len = (size_t)lt->array.len;
	bool is_vec_cmp = (op >= BINARYOP_VEC_GT && op <= BINARYOP_VEC_EQ);
	bool is_eq_ne   = (op == BINARYOP_EQ || op == BINARYOP_NE);
	Type *ret_t     = pir_lower_type(res_type);
	Type *ret_et    = pir_type_is_vec_or_arr(ret_t) ? pir_lower_type(ret_t->array.base) : let;

	/* Native PIR v* SIMD fast path */
	if (pir_type_is_native_vec(lt))
	{
		const char *vs  = pir_native_vec_str(lt);
		const char *ms  = pir_vec_mask_str(lt);
		Type *me        = pir_vec_mask_elem_type(lt);
		const char *mes = pir_scalar_type_str(f->ctx, me);
		bool is_flt     = pir_type_is_scalar_float(let);
		bool is_s       = type_is_signed(let);

		PirVal va = pir_coerce_scalar(f, lv, lt);
		PirVal vb = pir_coerce_scalar(f, rv, lt);

		if (is_eq_ne)
		{
			int m = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n",
			               m, is_flt ? "fcmp_oeq" : "cmp_eq", vs, va.reg, vb.reg);
			int acc = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, 0\n", acc, ms, m);
			for (size_t i = 1; i < len; i++)
			{
				int lane = pir_new_reg(f);
				int nx   = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %zu\n", lane, ms, m, i);
				pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", nx, mes, acc, lane);
				acc = nx;
			}
			int res = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, 0\n", res, mes, acc);
			if (op == BINARYOP_NE)
			{
				int inv = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = xor.i8 %%v%d, 1\n", inv, res);
				res = inv;
			}
			return (PirVal){ .reg = res, .type = type_bool, .is_addr = false };
		}

		if (is_vec_cmp)
		{
			const char *cop = "cmp_eq";
			if (is_flt)
			{
				switch (op)
				{
					case BINARYOP_VEC_EQ: cop = "fcmp_oeq"; break;
					case BINARYOP_VEC_NE: cop = "fcmp_une"; break;
					case BINARYOP_VEC_LT: cop = "fcmp_olt"; break;
					case BINARYOP_VEC_LE: cop = "fcmp_ole"; break;
					case BINARYOP_VEC_GT: cop = "fcmp_ogt"; break;
					case BINARYOP_VEC_GE: cop = "fcmp_oge"; break;
					default: break;
				}
			}
			else
			{
				switch (op)
				{
					case BINARYOP_VEC_EQ: cop = "cmp_eq"; break;
					case BINARYOP_VEC_NE: cop = "cmp_ne"; break;
					case BINARYOP_VEC_LT: cop = is_s ? "cmp_lt_s" : "cmp_lt_u"; break;
					case BINARYOP_VEC_LE: cop = is_s ? "cmp_le_s" : "cmp_le_u"; break;
					case BINARYOP_VEC_GT: cop = is_s ? "cmp_gt_s" : "cmp_gt_u"; break;
					case BINARYOP_VEC_GE: cop = is_s ? "cmp_ge_s" : "cmp_ge_u"; break;
					default: break;
				}
			}
			int m = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", m, cop, vs, va.reg, vb.reg);
			if (pir_type_is_native_vec(ret_t))
			{
				const char *rvs = pir_native_vec_str(ret_t);
				int cur = m;
				if (strcmp(ms, rvs) != 0)
				{
					cur = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = icvt_u.%s %%v%d\n", cur, rvs, m);
				}
				int one = pir_new_reg(f);
				int res = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = splat.%s 1\n", one, rvs);
				pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", res, rvs, cur, one);
				return (PirVal){ .reg = res, .type = ret_t, .is_addr = false };
			}
			int dst = pir_alloca_type(f, ret_t, 0);
			size_t res_s = pir_type_size(ret_et);
			for (size_t i = 0; i < len; i++)
			{
				int lane = pir_new_reg(f);
				int b    = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %zu\n", lane, ms, m, i);
				pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, 0\n", b, mes, lane);
				PirVal cv = pir_coerce_scalar(f, (PirVal){ .reg = b, .type = type_bool, .is_addr = false }, ret_et);
				int dp = pir_emit_ptr_offset(f, dst, (int64_t)(i * res_s));
				pir_emit_store_scalar(f, cv.reg, dp, ret_et, 0);
			}
			return (PirVal){ .reg = dst, .type = ret_t, .is_addr = true };
		}

		if (is_flt && op == BINARYOP_MOD)
		{
			int cur = 0;
			for (size_t i = 0; i < len; i++)
			{
				int la_e = pir_new_reg(f), ra_e = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %zu\n", la_e, vs, va.reg, i);
				pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %zu\n", ra_e, vs, vb.reg, i);
				PirVal lane = emit_scalar_binop(f, op, let,
				                                (PirVal){ .reg = la_e, .type = let },
				                                (PirVal){ .reg = ra_e, .type = let });
				int nx = pir_new_reg(f);
				if (i == 0) pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s undef, %%v%d, 0\n", nx, vs, lane.reg);
				else        pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s %%v%d, %%v%d, %zu\n", nx, vs, cur, lane.reg, i);
				cur = nx;
			}
			return (PirVal){ .reg = cur, .type = ret_t, .is_addr = false };
		}

		const char *inst = "add";
		switch (op)
		{
			case BINARYOP_ADD:     inst = is_flt ? "fadd" : "add"; break;
			case BINARYOP_SUB:     inst = is_flt ? "fsub" : "sub"; break;
			case BINARYOP_MULT:    inst = is_flt ? "fmul" : "mul"; break;
			case BINARYOP_DIV:     inst = is_flt ? "fdiv" : (is_s ? "div_s" : "div_u"); break;
			case BINARYOP_MOD:     inst = is_s ? "rem_s" : "rem_u"; break;
			case BINARYOP_SHL:     inst = "shl"; break;
			case BINARYOP_SHR:     inst = is_s ? "sar" : "shr"; break;
			case BINARYOP_BIT_AND: inst = "and"; break;
			case BINARYOP_BIT_OR:  inst = "or"; break;
			case BINARYOP_BIT_XOR: inst = "xor"; break;
			default: break;
		}
		int r = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", r, inst, vs, va.reg, vb.reg);
		return (PirVal){ .reg = r, .type = ret_t, .is_addr = false };
	}

	/* Fallback for non-power-of-two/odd vectors and arrays */
	PirVal la = pir_to_addr(f, lv);
	bool r_is_vec = pir_valid_type(rv.type) && pir_type_is_vec_or_arr(rv.type);
	PirVal ra = pir_val_void();
	PirVal r_scalar = pir_val_void();
	if (r_is_vec)
	{
		ra = pir_to_addr(f, rv);
	}
	else
	{
		r_scalar = pir_coerce_scalar(f, rv, let);
	}

	if (is_eq_ne)
	{
		int acc = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = const.i8 1\n", acc);
		for (size_t i = 0; i < len; i++)
		{
			size_t esz = pir_type_size(let);
			int ap = pir_emit_ptr_offset(f, la.reg, (int64_t)(i * esz));
			int av = pir_emit_load_scalar(f, ap, let, 0);
			int bv;
			if (r_is_vec)
			{
				int bp = pir_emit_ptr_offset(f, ra.reg, (int64_t)(i * esz));
				bv = pir_emit_load_scalar(f, bp, let, 0);
			}
			else
			{
				bv = r_scalar.reg;
			}
			PirVal eq = emit_scalar_binop(f, BINARYOP_EQ, type_bool,
			                              (PirVal){ .reg = av, .type = let },
			                              (PirVal){ .reg = bv, .type = let });
			int nx = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", nx, acc, eq.reg);
			acc = nx;
		}
		if (op == BINARYOP_NE)
		{
			int inv = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = xor.i8 %%v%d, 1\n", inv, acc);
			acc = inv;
		}
		return (PirVal){ .reg = acc, .type = type_bool, .is_addr = false };
	}

	BinaryOp sop = op;
	if (is_vec_cmp)
	{
		switch (op)
		{
			case BINARYOP_VEC_EQ: sop = BINARYOP_EQ; break;
			case BINARYOP_VEC_NE: sop = BINARYOP_NE; break;
			case BINARYOP_VEC_LT: sop = BINARYOP_LT; break;
			case BINARYOP_VEC_LE: sop = BINARYOP_LE; break;
			case BINARYOP_VEC_GT: sop = BINARYOP_GT; break;
			case BINARYOP_VEC_GE: sop = BINARYOP_GE; break;
			default: break;
		}
	}

	int dst      = pir_alloca_type(f, ret_t, 0);
	size_t les   = pir_type_size(let);
	size_t res_s = pir_type_size(ret_et);
	for (size_t i = 0; i < len; i++)
	{
		int ap = pir_emit_ptr_offset(f, la.reg, (int64_t)(i * les));
		int av = pir_emit_load_scalar(f, ap, let, 0);
		int bv;
		if (r_is_vec)
		{
			int bp = pir_emit_ptr_offset(f, ra.reg, (int64_t)(i * les));
			bv = pir_emit_load_scalar(f, bp, let, 0);
		}
		else
		{
			bv = r_scalar.reg;
		}
		PirVal lane = emit_scalar_binop(f, sop, is_vec_cmp ? type_bool : ret_et,
		                                (PirVal){ .reg = av, .type = let },
		                                (PirVal){ .reg = bv, .type = let });
		PirVal cv = pir_coerce_scalar(f, lane, ret_et);
		int dp = pir_emit_ptr_offset(f, dst, (int64_t)(i * res_s));
		pir_emit_store_scalar(f, cv.reg, dp, ret_et, 0);
	}
	return (PirVal){ .reg = dst, .type = ret_t, .is_addr = true };
}

/* =========================================================================
 * Structural & Slice Equality Helper (float/padding/nested-slice safe)
 * ========================================================================= */

int pir_emit_value_eq(PirFunc *f, Type *t, PirVal lv, PirVal rv)
{
	t = pir_lower_type(t);
	if (pir_type_is_zst(t))
	{
		int r = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = const.i8 1\n", r);
		return r;
	}
	if (t->type_kind == TYPE_SLICE)
	{
		Type *elem_t = pir_lower_type(t->array.base);
		PirVal la = pir_to_addr(f, lv);
		PirVal ra = pir_to_addr(f, rv);
		size_t esz = pir_type_size(elem_t);
		if (pir_type_can_memcmp_eq(elem_t))
		{
			f->ctx->need_slice_eq = true;
			int eq = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = call @__c3_slice_eq(%%v%d, %%v%d, %zu)\n",
			               eq, la.reg, ra.reg, esz ? esz : 1);
			return eq;
		}
		/* Element-wise slice equality loop (handles floats, structs with padding, nested slices) */
		int P  = f->ctx->ptr_bytes;
		int PA = f->ctx->ptr_align;
		int res_slot = pir_alloca_type(f, type_bool, 1);
		int idx_slot = pir_alloca_type(f, type_usz, (size_t)PA);
		int alp = pir_emit_ptr_offset(f, la.reg, P);
		int blp = pir_emit_ptr_offset(f, ra.reg, P);
		int al = pir_new_reg(f), bl = pir_new_reg(f), len_eq = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n", al, f->ctx->iptr_ty, alp, PA);
		pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n", bl, f->ctx->iptr_ty, blp, PA);
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, %%v%d\n", len_eq, f->ctx->iptr_ty, al, bl);

		int l_init = pir_new_lbl(f), l_cond = pir_new_lbl(f), l_body = pir_new_lbl(f);
		int l_true = pir_new_lbl(f), l_false = pir_new_lbl(f), l_done = pir_new_lbl(f);
		pir_emit_br(f, len_eq, l_init, l_false);

		pir_emit_label(f, l_init);
		int ap = pir_emit_load_scalar(f, la.reg, type_voidptr, (size_t)PA);
		int bp = pir_emit_load_scalar(f, ra.reg, type_voidptr, (size_t)PA);
		pir_buf_printf(&f->body_buf, "    store.%s 0, %%v%d, align %d\n", f->ctx->iptr_ty, idx_slot, PA);
		pir_emit_jmp(f, l_cond);

		pir_emit_label(f, l_cond);
		int ci = pir_new_reg(f), more = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n", ci, f->ctx->iptr_ty, idx_slot, PA);
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_lt_u.%s %%v%d, %%v%d\n", more, f->ctx->iptr_ty, ci, al);
		pir_emit_br(f, more, l_body, l_true);

		pir_emit_label(f, l_body);
		int bo = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = mul.%s %%v%d, %zu\n", bo, f->ctx->iptr_ty, ci, esz);
		int aep = pir_emit_ptr_add_reg(f, ap, bo);
		int bep = pir_emit_ptr_add_reg(f, bp, bo);
		int eq_i = pir_emit_value_eq(f, elem_t,
		                             (PirVal){ .reg = aep, .type = elem_t, .is_addr = true },
		                             (PirVal){ .reg = bep, .type = elem_t, .is_addr = true });
		int l_step = pir_new_lbl(f);
		pir_emit_br(f, eq_i, l_step, l_false);

		pir_emit_label(f, l_step);
		int ni = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = add.%s %%v%d, 1\n", ni, f->ctx->iptr_ty, ci);
		pir_buf_printf(&f->body_buf, "    store.%s %%v%d, %%v%d, align %d\n", f->ctx->iptr_ty, ni, idx_slot, PA);
		pir_emit_jmp(f, l_cond);

		pir_emit_label(f, l_true);
		pir_buf_printf(&f->body_buf, "    store.i8 1, %%v%d, align 1\n", res_slot);
		pir_emit_jmp(f, l_done);

		pir_emit_label(f, l_false);
		pir_buf_printf(&f->body_buf, "    store.i8 0, %%v%d, align 1\n", res_slot);
		pir_emit_jmp(f, l_done);

		pir_emit_label(f, l_done);
		return pir_emit_load_scalar(f, res_slot, type_bool, 1);
	}
	if (t->type_kind == TYPE_STRUCT && !pir_type_can_memcmp_eq(t) && t->decl && t->decl->strukt.members)
	{
		PirVal la = pir_to_addr(f, lv);
		PirVal ra = pir_to_addr(f, rv);
		size_t base_al = t->decl->strukt.is_packed ? 1 : pir_type_align(t);
		int res_slot = pir_alloca_type(f, type_bool, 1);
		int l_false  = pir_new_lbl(f), l_done = pir_new_lbl(f);
		FOREACH(Decl *, m, t->decl->strukt.members)
		{
			if (!m) continue;
			Type *mt = pir_decl_type(m);
			if (pir_type_is_zst(mt)) continue;
			size_t fal = pir_min_align(pir_gcd_pow2(base_al, (size_t)m->offset), pir_type_align(mt));
			int afp = pir_emit_ptr_offset(f, la.reg, (int64_t)m->offset);
			int bfp = pir_emit_ptr_offset(f, ra.reg, (int64_t)m->offset);
			int eq_m = pir_emit_value_eq(f, mt,
			                             (PirVal){ .reg = afp, .type = mt, .is_addr = true, .align = fal },
			                             (PirVal){ .reg = bfp, .type = mt, .is_addr = true, .align = fal });
			int l_next = pir_new_lbl(f);
			pir_emit_br(f, eq_m, l_next, l_false);
			pir_emit_label(f, l_next);
		}
		pir_buf_printf(&f->body_buf, "    store.i8 1, %%v%d, align 1\n", res_slot);
		pir_emit_jmp(f, l_done);

		pir_emit_label(f, l_false);
		pir_buf_printf(&f->body_buf, "    store.i8 0, %%v%d, align 1\n", res_slot);
		pir_emit_jmp(f, l_done);

		pir_emit_label(f, l_done);
		return pir_emit_load_scalar(f, res_slot, type_bool, 1);
	}
	if (pir_type_is_vec_or_arr(t))
	{
		Type *et = pir_lower_type(t->array.base);
		if (pir_type_is_native_vec(t) || !pir_type_is_aggregate(et))
		{
			return emit_vector_binop(f, BINARYOP_EQ, type_bool, lv, rv).reg;
		}
		PirVal la = pir_to_addr(f, lv);
		PirVal ra = pir_to_addr(f, rv);
		size_t esz = pir_type_size(et);
		int res_slot = pir_alloca_type(f, type_bool, 1);
		int l_false  = pir_new_lbl(f), l_done = pir_new_lbl(f);
		for (size_t i = 0; i < (size_t)t->array.len; i++)
		{
			int aep = pir_emit_ptr_offset(f, la.reg, (int64_t)(i * esz));
			int bep = pir_emit_ptr_offset(f, ra.reg, (int64_t)(i * esz));
			int eq_i = pir_emit_value_eq(f, et,
			                             (PirVal){ .reg = aep, .type = et, .is_addr = true },
			                             (PirVal){ .reg = bep, .type = et, .is_addr = true });
			int l_next = pir_new_lbl(f);
			pir_emit_br(f, eq_i, l_next, l_false);
			pir_emit_label(f, l_next);
		}
		pir_buf_printf(&f->body_buf, "    store.i8 1, %%v%d, align 1\n", res_slot);
		pir_emit_jmp(f, l_done);
		pir_emit_label(f, l_false);
		pir_buf_printf(&f->body_buf, "    store.i8 0, %%v%d, align 1\n", res_slot);
		pir_emit_jmp(f, l_done);
		pir_emit_label(f, l_done);
		return pir_emit_load_scalar(f, res_slot, type_bool, 1);
	}
	if (pir_type_is_aggregate(t))
	{
		const char *ci = pir_c_int_ty(f->ctx);
		pir_ensure_memcmp_extern(f->ctx);
		PirVal la = pir_to_addr(f, lv);
		PirVal ra = pir_to_addr(f, rv);
		int rc = pir_new_reg(f), cmp = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = call @memcmp(%%v%d, %%v%d, %zu)\n",
		               rc, la.reg, ra.reg, pir_type_size(t));
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, 0\n", cmp, ci, rc);
		return cmp;
	}
	return emit_scalar_binop(f, BINARYOP_EQ, type_bool, lv, rv).reg;
}

static void emit_bitstruct_assign_at(PirFunc *f, int base_ptr, Decl *bs_decl, Decl *member, size_t base_align,
                                     PirVal rhs, BinaryOp op, PirVal *out)
{
	Type *mt = pir_decl_type(member);
	PirVal val = rhs;
	if (op != BINARYOP_ASSIGN)
	{
		PirVal cur = pir_emit_bitstruct_read_at(f, base_ptr, bs_decl, member, mt, base_align);
		val = emit_scalar_binop(f, compound_to_base_op(op), mt, cur, rhs);
	}
	pir_emit_bitstruct_store_at(f, base_ptr, bs_decl, member, val, base_align);
	if (out) *out = val;
}

void pir_emit_lvalue_assign(PirFunc *f, Expr *lhs, PirVal *pre_addr, PirVal rhs, BinaryOp op, PirVal *out)
{
	if (!lhs || !f->block_live) return;

	/* Bitstruct field write (evaluates parent expression exactly once) */
	if (is_bitstruct_lvalue(lhs))
	{
		Expr *parent      = lhs->access_resolved_expr.parent;
		Decl *member      = lhs->access_resolved_expr.ref;
		Decl *bs_decl     = NULL;
		size_t base_align = 0;
		int base_ptr      = resolve_bitstruct_base(f, parent, member, &bs_decl, &base_align);
		if (!f->block_live) return;
		emit_bitstruct_assign_at(f, base_ptr, bs_decl, member, base_align, rhs, op, out);
		return;
	}

	/* Vector swizzle assignment: v.x = a, v.yw = { 20, 40 }, v.yw += { 1, 2 } */
	if (lhs->expr_kind == EXPR_SWIZZLE)
	{
		Expr *pe = exprptr(lhs->swizzle_expr.parent);
		PirVal paddr = pre_addr ? *pre_addr : pir_val_void();
		if (paddr.reg == 0) pir_emit_lvalue_addr(f, pe, &paddr);
		if (!f->block_live) return;

		Type *pt  = pir_expr_type(pe);
		Type *lt  = pir_expr_type(lhs);
		Type *elt = pir_lower_type(pt->array.base);
		size_t esz = pir_type_size(elt);
		size_t count = pir_type_is_vec_or_arr(lt) ? (size_t)lt->array.len : 1;

		/* Extract all RHS lane scalar regs before writing any parent lane (handles aliasing like v.xy = v.yx) */
		int *rhs_lanes = (int *)calloc(count ? count : 1, sizeof(int));
		Type *rt = pir_valid_type(rhs.type) ? pir_lower_type(rhs.type) : lt;
		if (count == 1 || !pir_type_is_vec_or_arr(rt))
		{
			PirVal sv = pir_coerce_scalar(f, rhs, elt);
			for (size_t i = 0; i < count; i++) rhs_lanes[i] = sv.reg;
		}
		else if (pir_type_is_native_vec(rt))
		{
			PirVal rv = pir_coerce_scalar(f, rhs, rt);
			const char *rvs = pir_native_vec_str(rt);
			Type *ret = pir_lower_type(rt->array.base);
			for (size_t i = 0; i < count; i++)
			{
				int e = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %zu\n", e, rvs, rv.reg, i);
				rhs_lanes[i] = pir_coerce_scalar(f, (PirVal){ .reg = e, .type = ret }, elt).reg;
			}
		}
		else
		{
			PirVal ra = pir_to_addr(f, rhs);
			Type *ret = pir_lower_type(rt->array.base);
			size_t resz = pir_type_size(ret);
			for (size_t i = 0; i < count; i++)
			{
				int sp = pir_emit_ptr_offset(f, ra.reg, (int64_t)(i * resz));
				int e  = pir_emit_load_scalar(f, sp, ret, 0);
				rhs_lanes[i] = pir_coerce_scalar(f, (PirVal){ .reg = e, .type = ret }, elt).reg;
			}
		}

		int *written_lanes = out ? (int *)calloc(count ? count : 1, sizeof(int)) : NULL;
		if (pir_type_is_native_vec(pt))
		{
			const char *pvs = pir_native_vec_str(pt);
			int cur = pir_emit_load_scalar(f, paddr.reg, pt, paddr.align);
			for (size_t i = 0; i < count; i++)
			{
				int idx = SWIZZLE_INDEX(lhs->swizzle_expr.swizzle[i]);
				int val_reg = rhs_lanes[i];
				if (op != BINARYOP_ASSIGN)
				{
					int old_lane = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %d\n", old_lane, pvs, cur, idx);
					PirVal nv = emit_scalar_binop(f, compound_to_base_op(op), elt,
					                              (PirVal){ .reg = old_lane, .type = elt },
					                              (PirVal){ .reg = val_reg, .type = elt });
					val_reg = pir_coerce_scalar(f, nv, elt).reg;
				}
				if (written_lanes) written_lanes[i] = val_reg;
				int nx = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s %%v%d, %%v%d, %d\n", nx, pvs, cur, val_reg, idx);
				cur = nx;
			}
			pir_emit_store_scalar(f, cur, paddr.reg, pt, paddr.align);
		}
		else
		{
			size_t pal = paddr.align ? paddr.align : pir_type_align(pt);
			for (size_t i = 0; i < count; i++)
			{
				int idx = SWIZZLE_INDEX(lhs->swizzle_expr.swizzle[i]);
				size_t byte_off = (size_t)idx * esz;
				size_t lal = pir_min_align(pir_gcd_pow2(pal, byte_off), pir_type_align(elt));
				int dp = pir_emit_ptr_offset(f, paddr.reg, (int64_t)byte_off);
				int val_reg = rhs_lanes[i];
				if (op != BINARYOP_ASSIGN)
				{
					int old_lane = pir_emit_load_scalar(f, dp, elt, lal);
					PirVal nv = emit_scalar_binop(f, compound_to_base_op(op), elt,
					                              (PirVal){ .reg = old_lane, .type = elt },
					                              (PirVal){ .reg = val_reg, .type = elt });
					val_reg = pir_coerce_scalar(f, nv, elt).reg;
				}
				if (written_lanes) written_lanes[i] = val_reg;
				pir_emit_store_scalar(f, val_reg, dp, elt, lal);
			}
		}

		if (out)
		{
			if (count == 1)
			{
				*out = (PirVal){ .reg = written_lanes[0], .type = elt, .is_addr = false };
			}
			else if (pir_type_is_native_vec(lt))
			{
				const char *lvs = pir_native_vec_str(lt);
				int acc = 0;
				for (size_t i = 0; i < count; i++)
				{
					int nx = pir_new_reg(f);
					if (i == 0) pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s undef, %%v%d, 0\n", nx, lvs, written_lanes[0]);
					else        pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s %%v%d, %%v%d, %zu\n", nx, lvs, acc, written_lanes[i], i);
					acc = nx;
				}
				*out = (PirVal){ .reg = acc, .type = lt, .is_addr = false };
			}
			else
			{
				int dst = pir_alloca_type(f, lt, 0);
				for (size_t i = 0; i < count; i++)
				{
					int dp = pir_emit_ptr_offset(f, dst, (int64_t)(i * esz));
					pir_emit_store_scalar(f, written_lanes[i], dp, elt, 0);
				}
				*out = (PirVal){ .reg = dst, .type = lt, .is_addr = true };
			}
		}
		free(rhs_lanes);
		free(written_lanes);
		return;
	}

	PirVal addr = pre_addr ? *pre_addr : pir_val_void();
	if (addr.reg == 0) pir_emit_lvalue_addr(f, lhs, &addr);
	if (!f->block_live) return;

	Type *lt = pir_valid_type(addr.type) ? pir_lower_type(addr.type) : pir_expr_type(lhs);
	PirVal final_val = rhs;

	if (op != BINARYOP_ASSIGN)
	{
		BinaryOp base_op = compound_to_base_op(op);
		if (pir_type_is_vec_or_arr(lt))
		{
			final_val = emit_vector_binop(f, base_op, lt, addr, rhs);
		}
		else if (lt->type_kind == TYPE_POINTER && (base_op == BINARYOP_ADD || base_op == BINARYOP_SUB))
		{
			int cur_p  = pir_emit_load_scalar(f, addr.reg, lt, addr.align);
			PirVal iv  = pir_coerce_scalar(f, rhs, type_sz);
			size_t psz = pir_type_size(lt->pointer);
			if (psz == 0) psz = 1;
			int off = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = mul.%s %%v%d, %zu\n", off, f->ctx->iptr_ty, iv.reg, psz);
			if (base_op == BINARYOP_SUB)
			{
				int neg = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = neg.%s %%v%d\n", neg, f->ctx->iptr_ty, off);
				off = neg;
			}
			int np = pir_emit_ptr_add_reg(f, cur_p, off);
			final_val = (PirVal){ .reg = np, .type = lt, .is_addr = false };
		}
		else
		{
			PirVal cur = pir_rvalue(f, addr);
			final_val  = emit_scalar_binop(f, base_op, lt, cur, rhs);
		}
	}

	pir_store_value_to_slot_aligned(f, addr.reg, lt, final_val, addr.align);

	/* Update optional variable fault slot (works for stack locals, static locals, and globals) */
	if (addr.fault_reg != 0 && addr.fault_is_addr)
	{
		int freg = pir_load_val_fault(f, rhs);
		if (freg != 0)
		{
			pir_emit_store_scalar(f, freg, addr.fault_reg, type_fault, (size_t)f->ctx->ptr_align);
		}
		else
		{
			pir_buf_printf(&f->body_buf, "    store.ptr null, %%v%d, align %d\n",
			               addr.fault_reg, f->ctx->ptr_align);
		}
		pir_clear_current_fault(f);
	}

	if (out) *out = final_val;
}

/* Unified assignment lowering: resolves LHS address before RHS, handles bitstructs, swizzles, and optional targets */
static void emit_assign_expr(PirFunc *f, Expr *le, Expr *re, BinaryOp op, PirVal *out)
{
	if (!le || !re || !f->block_live) return;

	if (is_bitstruct_lvalue(le))
	{
		Expr *parent      = le->access_resolved_expr.parent;
		Decl *member      = le->access_resolved_expr.ref;
		Decl *bs_decl     = NULL;
		size_t base_align = 0;
		int base_ptr      = resolve_bitstruct_base(f, parent, member, &bs_decl, &base_align);
		if (!f->block_live) return;

		PirVal rv = pir_val_void();
		pir_emit_expr(f, re, &rv);
		if (!f->block_live) return;

		emit_bitstruct_assign_at(f, base_ptr, bs_decl, member, base_align, rv, op, out);
		return;
	}

	if (le->expr_kind == EXPR_SWIZZLE)
	{
		PirVal paddr = pir_val_void();
		pir_emit_lvalue_addr(f, exprptr(le->swizzle_expr.parent), &paddr);
		if (!f->block_live) return;

		PirVal rv = pir_val_void();
		pir_emit_expr(f, re, &rv);
		if (!f->block_live) return;

		pir_emit_lvalue_assign(f, le, &paddr, rv, op, out);
		return;
	}

	PirVal laddr = pir_val_void();
	pir_emit_lvalue_addr(f, le, &laddr);
	if (!f->block_live) return;

	if (laddr.fault_reg != 0 && laddr.fault_is_addr)
	{
		PirCatch old_c = f->active_catch;
		int l_after    = pir_new_lbl(f);
		int l_rejump   = (old_c.catch_lbl != 0) ? pir_new_lbl(f) : 0;
		int catch_tgt  = l_rejump ? l_rejump : l_after;
		f->active_catch = (PirCatch){ .catch_lbl = catch_tgt, .fault_slot = laddr.fault_reg };

		/* For compound assignment on an optional variable, short-circuit if LHS already holds a fault */
		if (op != BINARYOP_ASSIGN)
		{
			int cur_f = pir_emit_load_scalar(f, laddr.fault_reg, type_fault, (size_t)f->ctx->ptr_align);
			pir_emit_optional_jump(f, cur_f, false);
		}

		PirVal rv = pir_val_void();
		if (f->block_live) pir_emit_expr(f, re, &rv);
		f->active_catch = old_c;

		PirVal res_v = pir_val_void();
		int res_slot = 0;
		Type *lt = pir_valid_type(laddr.type) ? pir_lower_type(laddr.type) : pir_expr_type(le);
		if (out && !pir_type_is_zst(lt)) res_slot = pir_alloca_type(f, lt, 0);

		bool ok_live = f->block_live;
		if (ok_live)
		{
			pir_emit_lvalue_assign(f, le, &laddr, rv, op, &res_v);
			if (res_slot) pir_store_value_to_slot(f, res_slot, lt, res_v);
			pir_emit_jmp(f, l_after);
		}

		if (l_rejump)
		{
			pir_emit_label(f, l_rejump);
			int fval = pir_emit_load_scalar(f, laddr.fault_reg, type_fault, (size_t)f->ctx->ptr_align);
			if (old_c.fault_slot != 0)
			{
				pir_emit_store_scalar(f, fval, old_c.fault_slot, type_fault, (size_t)f->ctx->ptr_align);
			}
			pir_emit_jmp(f, old_c.catch_lbl);
		}

		if (ok_live || !l_rejump)
		{
			pir_emit_label(f, l_after);
			if (out)
			{
				if (!res_slot) *out = pir_val_void();
				else
				{
					PirVal v = {
						.reg = res_slot, .type = lt, .is_addr = true,
						.fault_reg = laddr.fault_reg, .fault_is_addr = true,
					};
					*out = pir_type_is_aggregate(lt) ? v : pir_rvalue(f, v);
				}
			}
		}
		return;
	}

	PirVal rv = pir_val_void();
	pir_emit_expr(f, re, &rv);
	if (!f->block_live) return;

	pir_emit_lvalue_assign(f, le, &laddr, rv, op, out);
}

/* =========================================================================
 * Constant Expression Materialization
 * ========================================================================= */

static void emit_const_expr(PirFunc *f, Expr *expr, PirVal *out)
{
	ExprConst *ec = &expr->const_expr;
	Type *et      = pir_expr_type(expr);

	switch (ec->const_kind)
	{
		case CONST_INTEGER:
		{
			int r = pir_new_reg(f);
			const char *ts = pir_scalar_type_str(f->ctx, et);
			if (et->type_kind == TYPE_I128 || et->type_kind == TYPE_U128)
			{
				if (ec->ixx.i.high == 0)
				{
					pir_buf_printf(&f->body_buf, "    %%v%d = const.i128 %" PRIu64 "\n", r, ec->ixx.i.low);
				}
				else
				{
					int hi = pir_new_reg(f), sh = pir_new_reg(f), lo = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = const.i128 %" PRIu64 "\n", hi, ec->ixx.i.high);
					pir_buf_printf(&f->body_buf, "    %%v%d = shl.i128 %%v%d, 64\n", sh, hi);
					pir_buf_printf(&f->body_buf, "    %%v%d = const.i128 %" PRIu64 "\n", lo, ec->ixx.i.low);
					pir_buf_printf(&f->body_buf, "    %%v%d = or.i128 %%v%d, %%v%d\n", r, sh, lo);
				}
			}
			else if (pir_type_is_ptr_like(et))
			{
				if (ec->ixx.i.low == 0)
				{
					pir_buf_printf(&f->body_buf, "    %%v%d = const.ptr null\n", r);
				}
				else
				{
					pir_buf_printf(&f->body_buf, "    %%v%d = inttoptr.ptr %" PRIu64 ": iptr\n", r, ec->ixx.i.low);
				}
			}
			else if (type_is_unsigned(et))
			{
				uint64_t uv = int_to_u64(ec->ixx);
				size_t bits = pir_type_size(et) * 8;
				if (bits > 0 && bits < 64) uv &= ((1ULL << bits) - 1ULL);
				pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %" PRIu64 "\n", r, ts, uv);
			}
			else
			{
				int64_t sv = int_to_i64(ec->ixx);
				size_t bits = pir_type_size(et) * 8;
				if (bits > 0 && bits < 64)
				{
					uint64_t sh = 64 - bits;
					sv = (int64_t)((uint64_t)sv << sh) >> sh;
				}
				pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %" PRId64 "\n", r, ts, sv);
			}
			if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
			return;
		}
		case CONST_BOOL:
		{
			int r = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = const.i8 %d\n", r, ec->b ? 1 : 0);
			if (out) *out = (PirVal){ .reg = r, .type = type_bool, .is_addr = false };
			return;
		}
		case CONST_ENUM:
		{
			int r = pir_new_reg(f);
			int64_t ord = ec->enum_val ? (int64_t)ec->enum_val->enum_constant.inner_ordinal : 0;
			pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %" PRId64 "\n",
			               r, pir_scalar_type_str(f->ctx, et), ord);
			if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
			return;
		}
		case CONST_FLOAT:
		{
			int r = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = const.%s ", r, pir_scalar_type_str(f->ctx, et));
			pir_emit_float_bits(&f->body_buf, (double)ec->fxx.f, et->type_kind);
			pir_buf_append_char(&f->body_buf, '\n');
			if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
			return;
		}
		case CONST_POINTER:
		{
			int r = pir_new_reg(f);
			if (ec->ptr == 0)
			{
				pir_buf_printf(&f->body_buf, "    %%v%d = const.ptr null\n", r);
			}
			else
			{
				pir_buf_printf(&f->body_buf, "    %%v%d = inttoptr.ptr %" PRIu64 ": iptr\n", r, ec->ptr);
			}
			if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
			return;
		}
		case CONST_FAULT:
		{
			int r = pir_new_reg(f);
			if (ec->fault)
			{
				pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
				pir_emit_sym(&f->body_buf, pir_fault_sym(f->ctx, ec->fault));
				pir_buf_append_char(&f->body_buf, '\n');
			}
			else
			{
				pir_buf_printf(&f->body_buf, "    %%v%d = const.ptr null\n", r);
			}
			if (out) *out = (PirVal){ .reg = r, .type = type_fault, .is_addr = false };
			return;
		}
		case CONST_TYPEID:
		{
			int r = pir_new_reg(f);
			const char *tsym = pir_typeid_sym(f->ctx, ec->typeid ? ec->typeid : type_void);
			pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
			pir_emit_sym(&f->body_buf, tsym);
			pir_buf_append_char(&f->body_buf, '\n');
			if (out) *out = (PirVal){ .reg = r, .type = type_typeid, .is_addr = false };
			return;
		}
		case CONST_REF:
		{
			int r = pir_new_reg(f);
			if (ec->global_ref)
			{
				Decl *d = pir_decl_unwrap(ec->global_ref);
				const char *sym = NULL;
				if (d->decl_kind == DECL_VAR && !pir_is_file_global(d) && d->var.is_static)
				{
					sym = pir_static_local_sym(f->ctx, d);
				}
				else
				{
					if (d->is_extern)
					{
						if (d->decl_kind == DECL_FUNC) pir_ensure_extern_func(f->ctx, d);
						else pir_ensure_extern_global(f->ctx, d);
					}
					sym = pir_decl_sym(f->ctx, d);
				}
				pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
				pir_emit_sym(&f->body_buf, sym);
				pir_buf_append_char(&f->body_buf, '\n');
			}
			else
			{
				pir_buf_printf(&f->body_buf, "    %%v%d = const.ptr null\n", r);
			}
			if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
			return;
		}
		case CONST_STRING:
		case CONST_BYTES:
		{
			const char *ssym = pir_intern_string_global(f->ctx, (const uint8_t *)ec->bytes.ptr,
			                                            (size_t)ec->bytes.len, true);
			if (et->type_kind == TYPE_SLICE)
			{
				int slot = pir_alloca_type(f, et, (size_t)f->ctx->ptr_align);
				int sp   = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = addr ", sp);
				pir_emit_sym(&f->body_buf, ssym);
				pir_buf_append_char(&f->body_buf, '\n');
				pir_emit_store_scalar(f, sp, slot, type_voidptr, (size_t)f->ctx->ptr_align);
				int lp = pir_emit_ptr_offset(f, slot, f->ctx->ptr_bytes);
				pir_buf_printf(&f->body_buf, "    store.%s %llu, %%v%d, align %d\n",
				               f->ctx->iptr_ty, (unsigned long long)ec->bytes.len, lp, f->ctx->ptr_align);
				if (out) *out = (PirVal){ .reg = slot, .type = et, .is_addr = true };
			}
			else if (et->type_kind == TYPE_ARRAY)
			{
				int slot = pir_alloca_type(f, et, 0);
				size_t sz = pir_type_size(et);
				size_t cl = (size_t)ec->bytes.len < sz ? (size_t)ec->bytes.len : sz;
				if (cl < sz) pir_emit_zero_mem(f, slot, sz, 1);
				if (cl > 0)
				{
					int sp = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = addr ", sp);
					pir_emit_sym(&f->body_buf, ssym);
					pir_buf_append_char(&f->body_buf, '\n');
					pir_emit_memcpy(f, slot, sp, cl, 1);
				}
				if (out) *out = (PirVal){ .reg = slot, .type = et, .is_addr = true };
			}
			else
			{
				int sp = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = addr ", sp);
				pir_emit_sym(&f->body_buf, ssym);
				pir_buf_append_char(&f->body_buf, '\n');
				if (out) *out = (PirVal){ .reg = sp, .type = et, .is_addr = false };
			}
			return;
		}
		case CONST_SLICE:
		case CONST_INITIALIZER:
		{
			const char *bsym = pir_emit_const_data_blob(f->ctx, expr, et);
			int bp = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = addr ", bp);
			pir_emit_sym(&f->body_buf, bsym);
			pir_buf_append_char(&f->body_buf, '\n');
			if (pir_type_is_aggregate(et))
			{
				int slot = pir_alloca_type(f, et, 0);
				pir_emit_memcpy(f, slot, bp, pir_type_size(et), pir_type_align(et));
				if (out) *out = (PirVal){ .reg = slot, .type = et, .is_addr = true };
			}
			else if (!pir_type_is_zst(et))
			{
				int v = pir_emit_load_scalar(f, bp, et, 0);
				if (out) *out = (PirVal){ .reg = v, .type = et, .is_addr = false };
			}
			else if (out)
			{
				*out = pir_val_void();
			}
			return;
		}
		default:
			if (out) *out = pir_val_void();
			return;
	}
}

/* =========================================================================
 * Call Emission (Direct, Indirect, Dynamic Interface, Varargs, Optional)
 * ========================================================================= */

static void emit_call_expr(PirFunc *f, Expr *expr, PirVal *out)
{
	ExprCall *call = &expr->call_expr;
	if (call->is_builtin)
	{
		pir_emit_builtin_call(f, expr, out);
		return;
	}

	Type *orig_ret = pir_valid_type(expr->type) ? expr->type : type_void;
	Type *low_ret  = pir_lower_type(orig_ret);
	bool is_opt_ret = type_is_optional(orig_ret);
	bool is_retbuf  = pir_type_is_aggregate(low_ret) && !pir_type_is_zst(low_ret);

	Decl *fn_decl       = NULL;
	const char *fn_sym  = NULL;
	int fn_ptr_reg      = 0;
	Signature *sig      = NULL;
	bool is_dyn         = false;

	if (call->is_func_ref)
	{
		fn_decl = pir_decl_unwrap(declptr(call->func_ref));
		if (fn_decl && fn_decl->decl_kind == DECL_FUNC)
		{
			sig = &fn_decl->func_decl.signature;
			if (fn_decl->func_decl.attr_interface_method || call->is_dynamic_dispatch)
			{
				is_dyn = true;
				fn_sym = pir_ensure_dyn_dispatcher(f->ctx, fn_decl);
			}
			else
			{
				if (fn_decl->is_extern || !fn_decl->func_decl.body)
				{
					pir_ensure_extern_func(f->ctx, fn_decl);
				}
				fn_sym = pir_decl_sym(f->ctx, fn_decl);
			}
		}
	}
	else
	{
		Expr *callee = exprptr(call->function);
		Type *ct     = pir_expr_type(callee);
		if (ct && ct->type_kind == TYPE_FUNC_PTR && ct->pointer && ct->pointer->function.prototype)
		{
			sig = ct->pointer->function.prototype->raw_type->function.signature;
		}
		else if (ct && ct->type_kind == TYPE_FUNC_RAW && ct->function.signature)
		{
			sig = ct->function.signature;
		}
		PirVal fv = pir_val_void();
		pir_emit_expr(f, callee, &fv);
		if (!f->block_live) return;
		fn_ptr_reg = pir_coerce_scalar(f, fv, type_voidptr).reg;
	}

	/* Evaluate all arguments (including C3 typed/any varargs and C raw varargs) */
	int fixed_argc   = vec_size(call->arguments);
	int raw_vargc    = call->va_is_splat ? 0 : vec_size(call->varargs);
	bool is_c3_va    = sig && (sig->variadic == VARIADIC_TYPED || sig->variadic == VARIADIC_ANY);
	bool is_raw_va   = sig && (sig->variadic == VARIADIC_RAW);
	int sig_pcount   = (sig && sig->params) ? vec_size(sig->params) : fixed_argc;
	int va_idx       = (is_c3_va && sig) ? (int)sig->vararg_index : -1;

	/* Total outgoing argument count after packing C3 varargs or appending C raw varargs */
	int total_argc = is_c3_va ? sig_pcount : (fixed_argc + (is_raw_va ? raw_vargc : 0));
	if (total_argc < 0) total_argc = 0;

	PirVal *arg_vals = total_argc > 0 ? (PirVal *)calloc((size_t)total_argc, sizeof(PirVal)) : NULL;
	Type **arg_types = total_argc > 0 ? (Type **)calloc((size_t)total_argc, sizeof(Type *)) : NULL;

	if (is_c3_va)
	{
		for (int i = 0; i < sig_pcount; i++)
		{
			Decl *pd = (sig && sig->params && i < vec_size(sig->params)) ? sig->params[i] : NULL;
			Type *pt = (is_dyn && i == 0) ? type_any : (pd ? pir_decl_type(pd) : type_get_slice(type_any));
			arg_types[i] = pt;

			if (i == va_idx)
			{
				if (call->va_is_splat && call->vasplat)
				{
					pir_emit_expr(f, call->vasplat, &arg_vals[i]);
					if (!f->block_live) { free(arg_vals); free(arg_types); return; }
				}
				else
				{
					Type *elem_t = (pt->type_kind == TYPE_SLICE && pir_valid_type(pt->array.base))
					                   ? pir_lower_type(pt->array.base)
					                   : type_any;
					int slice_slot = pir_alloca_type(f, type_chars, (size_t)f->ctx->ptr_align);
					if (raw_vargc == 0)
					{
						pir_emit_zero_mem(f, slice_slot, (size_t)(f->ctx->ptr_bytes * 2), (size_t)f->ctx->ptr_align);
					}
					else
					{
						size_t esz = pir_type_size(elem_t);
						size_t eal = pir_type_align(elem_t);
						int arr_slot = pir_alloca_bytes(f, (size_t)raw_vargc * (esz ? esz : 1), eal);
						for (int j = 0; j < raw_vargc; j++)
						{
							PirVal vv = pir_val_void();
							pir_emit_expr(f, call->varargs[j], &vv);
							if (!f->block_live) { free(arg_vals); free(arg_types); return; }
							int ep = pir_emit_ptr_offset(f, arr_slot, (int64_t)((size_t)j * esz));
							pir_store_value_to_slot(f, ep, elem_t, vv);
						}
						pir_emit_store_scalar(f, arr_slot, slice_slot, type_voidptr, (size_t)f->ctx->ptr_align);
						int lp = pir_emit_ptr_offset(f, slice_slot, f->ctx->ptr_bytes);
						pir_buf_printf(&f->body_buf, "    store.%s %d, %%v%d, align %d\n",
						               f->ctx->iptr_ty, raw_vargc, lp, f->ctx->ptr_align);
					}
					arg_vals[i] = (PirVal){ .reg = slice_slot, .type = pt, .is_addr = true };
				}
			}
			else if (i < fixed_argc)
			{
				Expr *ae = call->arguments[i];
				if (ae)
				{
					pir_emit_expr(f, ae, &arg_vals[i]);
					if (!f->block_live) { free(arg_vals); free(arg_types); return; }
				}
			}
		}
	}
	else
	{
		for (int i = 0; i < fixed_argc; i++)
		{
			Expr *ae = call->arguments[i];
			if (!ae) continue;
			pir_emit_expr(f, ae, &arg_vals[i]);
			if (!f->block_live) { free(arg_vals); free(arg_types); return; }
			arg_types[i] = (is_dyn && i == 0)
			                   ? type_any
			                   : ((i < sig_pcount && sig && sig->params && sig->params[i])
			                          ? pir_decl_type(sig->params[i])
			                          : pir_expr_type(ae));
		}
		if (is_raw_va)
		{
			for (int j = 0; j < raw_vargc; j++)
			{
				Expr *ve = call->varargs[j];
				int idx  = fixed_argc + j;
				if (!ve) continue;
				pir_emit_expr(f, ve, &arg_vals[idx]);
				if (!f->block_live) { free(arg_vals); free(arg_types); return; }
				arg_types[idx] = pir_expr_type(ve);
			}
		}
	}

	int argc        = total_argc;
	bool is_varargs = is_raw_va;

	/* Prepare retbuf slot if aggregate return */
	int retbuf_slot = 0;
	if (is_retbuf)
	{
		retbuf_slot = pir_alloca_type(f, low_ret, 0);
	}

	/* Prepare argument registers & coerce to expected parameter types */
	int *call_regs = argc > 0 ? (int *)calloc((size_t)argc, sizeof(int)) : NULL;
	bool *call_skip = argc > 0 ? (bool *)calloc((size_t)argc, sizeof(bool)) : NULL;
	Type **call_tys = argc > 0 ? (Type **)calloc((size_t)argc, sizeof(Type *)) : NULL;

	for (int i = 0; i < argc; i++)
	{
		Type *pt = arg_types[i] ? pir_lower_type(arg_types[i]) : type_void;
		if (pir_type_is_zst(pt))
		{
			call_skip[i] = true;
			continue;
		}
		bool is_va_arg = is_varargs && (i >= sig_pcount);
		if (is_va_arg)
		{
			/* C default argument promotions for variadic args */
			if (pt->type_kind == TYPE_F32 || pt->type_kind == TYPE_F16 || pt->type_kind == TYPE_BF16)
			{
				pt = type_double;
			}
			else if (f->ctx->c_int_bytes == 2 || f->ctx->ptr_bytes == 2)
			{
				if (pt->type_kind == TYPE_BOOL || pt->type_kind == TYPE_I8 || pt->type_kind == TYPE_U8)
				{
					pt = type_is_signed(pt) ? type_short : type_ushort;
				}
			}
			else if (pt->type_kind == TYPE_BOOL || pt->type_kind == TYPE_I8 || pt->type_kind == TYPE_U8 ||
			         pt->type_kind == TYPE_I16 || pt->type_kind == TYPE_U16)
			{
				pt = type_is_signed(pt) ? type_int : type_uint;
			}
		}
		call_tys[i] = pt;
		if (pir_type_is_aggregate(pt))
		{
			if (pir_type_is_any(pt) && !pir_type_is_any(arg_vals[i].type))
			{
				int slot = pir_alloca_type(f, pt, (size_t)f->ctx->ptr_align);
				pir_store_value_to_slot(f, slot, pt, arg_vals[i]);
				call_regs[i] = slot;
			}
			else if (pt->type_kind == TYPE_SLICE && arg_vals[i].type && arg_vals[i].type->type_kind != TYPE_SLICE)
			{
				int slot = pir_alloca_type(f, pt, (size_t)f->ctx->ptr_align);
				pir_store_value_to_slot(f, slot, pt, arg_vals[i]);
				call_regs[i] = slot;
			}
			else
			{
				call_regs[i] = pir_to_addr(f, arg_vals[i]).reg;
			}
		}
		else
		{
			call_regs[i] = pir_coerce_scalar(f, arg_vals[i], pt).reg;
		}
	}

	/* Emit call / call_indirect */
	int ret_reg = 0;
	bool has_scalar_ret = !is_retbuf && !pir_type_is_zst(low_ret);
	if (has_scalar_ret)
	{
		ret_reg = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = ", ret_reg);
	}
	else
	{
		pir_buf_append(&f->body_buf, "    ");
	}

	if (fn_sym)
	{
		pir_buf_append(&f->body_buf, "call ");
		pir_emit_sym(&f->body_buf, fn_sym);
	}
	else
	{
		const char *sig_name = NULL;
		if (sig)
		{
			sig_name = pir_ensure_sig(f->ctx, sig, false);
		}
		else
		{
			sig_name = pir_ensure_sig_from_types(f->ctx, orig_ret, call_tys, argc, is_varargs);
		}
		pir_buf_printf(&f->body_buf, "call_indirect @%s, %%v%d", sig_name, fn_ptr_reg);
	}

	pir_buf_append_char(&f->body_buf, '(');
	int emitted = 0;
	if (is_retbuf)
	{
		pir_buf_printf(&f->body_buf, "%%v%d", retbuf_slot);
		emitted++;
	}
	for (int i = 0; i < argc; i++)
	{
		if (call_skip[i]) continue;
		if (emitted > 0) pir_buf_append(&f->body_buf, ", ");
		bool is_va_arg = is_varargs && (i >= sig_pcount);
		if (is_va_arg)
		{
			if (pir_type_is_aggregate(call_tys[i]))
			{
				pir_buf_printf(&f->body_buf, "%%v%d: byval(@%s)", call_regs[i], pir_agg_type_name(f->ctx, call_tys[i]));
			}
			else
			{
				pir_buf_printf(&f->body_buf, "%%v%d: %s", call_regs[i], pir_scalar_type_str(f->ctx, call_tys[i]));
			}
		}
		else
		{
			pir_buf_printf(&f->body_buf, "%%v%d", call_regs[i]);
		}
		emitted++;
	}
	pir_buf_append(&f->body_buf, ")\n");

	/* Handle optional return fault propagation */
	int call_fault_reg = 0;
	if (is_opt_ret && f->block_live)
	{
		if ((low_ret->type_kind == TYPE_ANYFAULT || low_ret == type_fault) && ret_reg != 0)
		{
			call_fault_reg = ret_reg;
			pir_store_current_fault(f, ret_reg);
		}
		else
		{
			call_fault_reg = pir_load_current_fault(f);
		}
		if (f->active_catch.catch_lbl != 0)
		{
			pir_emit_optional_jump(f, call_fault_reg, false);
			call_fault_reg = 0;
		}
	}

	if (call->no_return || (fn_decl && fn_decl->func_decl.signature.attrs.noreturn))
	{
		pir_buf_append(&f->body_buf, "    unreachable\n");
		f->block_live = false;
	}

	if (out)
	{
		if (is_retbuf)
		{
			*out = (PirVal){ .reg = retbuf_slot, .type = low_ret, .is_addr = true, .fault_reg = call_fault_reg };
		}
		else if (has_scalar_ret)
		{
			*out = (PirVal){
				.reg = ret_reg,
				.type = low_ret,
				.is_addr = false,
				.fault_reg = call_fault_reg,
				.fault_is_addr = false,
			};
		}
		else
		{
			*out = (PirVal){ .reg = 0, .type = type_void, .is_addr = false, .fault_reg = call_fault_reg };
		}
	}

	(void)is_dyn;
	free(arg_vals);
	free(arg_types);
	free(call_regs);
	free(call_skip);
	free(call_tys);
}

/* =========================================================================
 * Main Expression Dispatcher
 * ========================================================================= */

static int emit_scalar_neg_reg(PirFunc *f, Type *t, int val_reg)
{
	t = pir_lower_type(t);
	if (t->type_kind == TYPE_BF16)
	{
		int r = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = xor.i16 %%v%d, 32768\n", r, val_reg);
		return r;
	}
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n",
	               r, pir_type_is_scalar_float(t) ? "fneg" : "neg",
	               pir_scalar_type_str(f->ctx, t), val_reg);
	return r;
}

static void emit_macro_param_decl(PirFunc *f, Decl *d)
{
	if (!d || d->decl_kind != DECL_VAR || !f->block_live) return;
	if (d->var.no_init && d->var.defaulted) return;
	if (d->var.kind == VARDECL_PARAM_CT || d->var.kind == VARDECL_PARAM_CT_TYPE || d->var.kind == VARDECL_PARAM_EXPR) return;
	pir_emit_local_decl(f, d, NULL);
}

void pir_emit_expr(PirFunc *f, Expr *expr, PirVal *out)
{
	if (!expr || !f->block_live)
	{
		if (out) *out = pir_val_void();
		return;
	}
	pir_emit_loc(f, expr->loc);
	Type *et = pir_expr_type(expr);

	switch (expr->expr_kind)
	{
		case EXPR_CONST:
			emit_const_expr(f, expr, out);
			return;

		case EXPR_IDENTIFIER:
		{
			Decl *d = pir_decl_unwrap(expr->ident_expr);
			if (!d) { if (out) *out = pir_val_void(); return; }
			if (d->decl_kind == DECL_ENUM_CONSTANT)
			{
				int r = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %" PRId64 "\n",
				               r, pir_scalar_type_str(f->ctx, et), (int64_t)d->enum_constant.inner_ordinal);
				if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
				return;
			}
			if (d->decl_kind == DECL_FAULT)
			{
				int r = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
				pir_emit_sym(&f->body_buf, pir_fault_sym(f->ctx, d));
				pir_buf_append_char(&f->body_buf, '\n');
				if (out) *out = (PirVal){ .reg = r, .type = type_fault, .is_addr = false };
				return;
			}
			if (d->decl_kind == DECL_FUNC)
			{
				if (d->is_extern || !d->func_decl.body) pir_ensure_extern_func(f->ctx, d);
				int r = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
				pir_emit_sym(&f->body_buf, pir_decl_sym(f->ctx, d));
				pir_buf_append_char(&f->body_buf, '\n');
				if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
				return;
			}
			if (d->decl_kind == DECL_VAR && d->var.kind == VARDECL_CONST && d->var.init_expr && !pir_is_file_global(d) && !d->var.is_static)
			{
				pir_emit_expr(f, d->var.init_expr, out);
				return;
			}
			PirVal addr = pir_val_void();
			pir_emit_lvalue_addr(f, expr, &addr);
			if (!f->block_live) return;
			if (addr.fault_reg != 0 && f->active_catch.catch_lbl != 0)
			{
				int freg = pir_load_val_fault(f, addr);
				pir_emit_optional_jump(f, freg, false);
				if (!f->block_live) return;
				addr.fault_reg     = 0;
				addr.fault_is_addr = false;
			}
			if (out) *out = addr;
			return;
		}

		case EXPR_DECL:
			pir_emit_local_decl(f, expr->decl_expr, out);
			return;

		case EXPR_CALL:
			emit_call_expr(f, expr, out);
			return;

		case EXPR_TYPEID:
		{
			Type *t = expr->type_expr ? expr->type_expr->type : expr->type;
			const char *tsym = pir_typeid_sym(f->ctx, t ? t : type_void);
			int r = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
			pir_emit_sym(&f->body_buf, tsym);
			pir_buf_append_char(&f->body_buf, '\n');
			if (out) *out = (PirVal){ .reg = r, .type = type_typeid, .is_addr = false };
			return;
		}

		case EXPR_TYPEID_INFO:
		{
			PirVal pv = pir_val_void();
			pir_emit_expr(f, exprptr(expr->typeid_info_expr.parent), &pv);
			int tid = pir_coerce_scalar(f, pv, type_typeid).reg;
			int P   = f->ctx->ptr_bytes;
			int PA  = f->ctx->ptr_align;

			int is_null = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.ptr %%v%d, null\n", is_null, tid);
			int l_ok = pir_new_lbl(f), l_null = pir_new_lbl(f), l_done = pir_new_lbl(f);

			Type *rt = pir_type_is_zst(et) ? type_usz : et;
			int res_slot = pir_alloca_type(f, rt, 0);
			pir_emit_br(f, is_null, l_null, l_ok);

			pir_emit_label(f, l_null);
			if (expr->typeid_info_expr.kind == TYPEID_INFO_PARENTOF)
			{
				int vp = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = addr @__c3_typeid_void\n", vp);
				pir_emit_store_scalar(f, vp, res_slot, type_typeid, (size_t)PA);
			}
			else
			{
				pir_emit_zero_mem(f, res_slot, pir_type_size(rt), pir_type_align(rt));
			}
			pir_emit_jmp(f, l_done);

			pir_emit_label(f, l_ok);
			switch (expr->typeid_info_expr.kind)
			{
				case TYPEID_INFO_KIND:
				{
					int v = pir_emit_load_scalar(f, tid, type_char, 1);
					pir_store_value_to_slot(f, res_slot, rt, (PirVal){ .reg = v, .type = type_char });
					break;
				}
				case TYPEID_INFO_SIZEOF:
				{
					int fp = pir_emit_ptr_offset(f, tid, P * 3);
					int v  = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n", v, f->ctx->iptr_ty, fp, PA);
					pir_store_value_to_slot(f, res_slot, rt, (PirVal){ .reg = v, .type = type_usz });
					break;
				}
				case TYPEID_INFO_LEN:
				{
					int fp = pir_emit_ptr_offset(f, tid, P * 5);
					int v  = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n", v, f->ctx->iptr_ty, fp, PA);
					pir_store_value_to_slot(f, res_slot, rt, (PirVal){ .reg = v, .type = type_usz });
					break;
				}
				case TYPEID_INFO_INNER:
				{
					int fp = pir_emit_ptr_offset(f, tid, P * 4);
					int v  = pir_emit_load_scalar(f, fp, type_typeid, (size_t)PA);
					pir_emit_store_scalar(f, v, res_slot, type_typeid, (size_t)PA);
					break;
				}
				case TYPEID_INFO_PARENTOF:
				{
					int fp  = pir_emit_ptr_offset(f, tid, P);
					int v   = pir_emit_load_scalar(f, fp, type_typeid, (size_t)PA);
					int vp  = pir_new_reg(f);
					int eq0 = pir_new_reg(f);
					int sel = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = addr @__c3_typeid_void\n", vp);
					pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.ptr %%v%d, null\n", eq0, v);
					pir_buf_printf(&f->body_buf, "    %%v%d = select.ptr %%v%d, %%v%d, %%v%d\n", sel, eq0, vp, v);
					pir_emit_store_scalar(f, sel, res_slot, type_typeid, (size_t)PA);
					break;
				}
				case TYPEID_INFO_NAMES:
				{
					int np  = pir_emit_ptr_offset(f, tid, P * 7);
					int ptr = pir_emit_load_scalar(f, np, type_voidptr, (size_t)PA);
					int lp  = pir_emit_ptr_offset(f, tid, P * 5);
					int len = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n", len, f->ctx->iptr_ty, lp, PA);
					int n0  = pir_new_reg(f);
					int zlen = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.ptr %%v%d, null\n", n0, ptr);
					pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, 0, %%v%d\n", zlen, f->ctx->iptr_ty, n0, len);
					pir_emit_store_scalar(f, ptr, res_slot, type_voidptr, (size_t)PA);
					int rlp = pir_emit_ptr_offset(f, res_slot, P);
					pir_buf_printf(&f->body_buf, "    store.%s %%v%d, %%v%d, align %d\n", f->ctx->iptr_ty, zlen, rlp, PA);
					break;
				}
				default:
					pir_emit_zero_mem(f, res_slot, pir_type_size(rt), pir_type_align(rt));
					break;
			}
			pir_emit_jmp(f, l_done);
			pir_emit_label(f, l_done);

			PirVal res = { .reg = res_slot, .type = rt, .is_addr = true };
			if (out) *out = pir_type_is_aggregate(rt) ? res : pir_rvalue(f, res);
			return;
		}

		case EXPR_BINARY:
		{
			BinaryOp op = expr->binary_expr.operator;
			Expr *le    = exprptr(expr->binary_expr.left);
			Expr *re    = exprptr(expr->binary_expr.right);

			/* Short-circuit && and || */
			if (op == BINARYOP_AND || op == BINARYOP_OR)
			{
				int res_slot = pir_alloca_type(f, type_bool, 1);
				PirVal lv = pir_val_void();
				pir_emit_expr(f, le, &lv);
				if (!f->block_live) return;
				int li8 = pir_to_bool_i8(f, lv);
				pir_emit_store_scalar(f, li8, res_slot, type_bool, 1);

				int l_rhs = pir_new_lbl(f), l_done = pir_new_lbl(f);
				if (op == BINARYOP_AND) pir_emit_br(f, li8, l_rhs, l_done);
				else                    pir_emit_br(f, li8, l_done, l_rhs);

				pir_emit_label(f, l_rhs);
				PirVal rv = pir_val_void();
				pir_emit_expr(f, re, &rv);
				if (f->block_live)
				{
					int ri8 = pir_to_bool_i8(f, rv);
					pir_emit_store_scalar(f, ri8, res_slot, type_bool, 1);
					pir_emit_jmp(f, l_done);
				}
				pir_emit_label(f, l_done);
				int fin = pir_emit_load_scalar(f, res_slot, type_bool, 1);
				if (out) *out = (PirVal){ .reg = fin, .type = type_bool, .is_addr = false };
				return;
			}

			/* Optional ?? fallback operator: catch LHS locally, evaluate RHS under outer active_catch */
			if (op == BINARYOP_ELSE)
			{
				int res_slot   = pir_type_is_zst(et) ? 0 : pir_alloca_type(f, et, 0);
				int l_fallback = pir_new_lbl(f);
				int l_done     = pir_new_lbl(f);

				PirCatch old_c = f->active_catch;
				f->active_catch = (PirCatch){ .catch_lbl = l_fallback, .fault_slot = 0 };
				PirVal lv = pir_val_void();
				pir_emit_expr(f, le, &lv);
				if (f->block_live)
				{
					int cf = pir_load_val_fault(f, lv);
					if (cf != 0) pir_emit_optional_jump(f, cf, false);
				}
				f->active_catch = old_c;

				bool l_live = f->block_live;
				if (l_live)
				{
					if (res_slot) pir_store_value_to_slot(f, res_slot, et, lv);
					pir_emit_jmp(f, l_done);
				}

				pir_emit_label(f, l_fallback);
				pir_clear_current_fault(f);
				PirVal rv = pir_val_void();
				pir_emit_expr(f, re, &rv);
				bool r_live = f->block_live;
				if (r_live)
				{
					if (res_slot) pir_store_value_to_slot(f, res_slot, et, rv);
					pir_emit_jmp(f, l_done);
				}

				if (l_live || r_live)
				{
					pir_emit_label(f, l_done);
					if (out)
					{
						if (!res_slot) *out = pir_val_void();
						else
						{
							PirVal v = { .reg = res_slot, .type = et, .is_addr = true };
							*out = pir_type_is_aggregate(et) ? v : pir_rvalue(f, v);
						}
					}
				}
				return;
			}

			/* Assignment & compound assignment (evaluate LHS address before RHS, matching LLVM) */
			if (op >= BINARYOP_ASSIGN && op <= BINARYOP_SUB_ASSIGN)
			{
				emit_assign_expr(f, le, re, op, out);
				return;
			}

			/* Regular binary op */
			PirVal lv = pir_val_void(), rv = pir_val_void();
			pir_emit_expr(f, le, &lv);
			if (!f->block_live) return;
			pir_emit_expr(f, re, &rv);
			if (!f->block_live) return;

			Type *lt = pir_valid_type(lv.type) ? pir_lower_type(lv.type) : pir_expr_type(le);
			Type *rt = pir_valid_type(rv.type) ? pir_lower_type(rv.type) : pir_expr_type(re);

			/* Pointer arithmetic: ptr + int, int + ptr, ptr - int, ptr - ptr */
			if (lt->type_kind == TYPE_POINTER && pir_type_is_scalar_int(rt) && (op == BINARYOP_ADD || op == BINARYOP_SUB))
			{
				PirVal pv = pir_rvalue(f, lv);
				PirVal iv = pir_coerce_scalar(f, rv, type_sz);
				size_t psz = pir_type_size(lt->pointer);
				if (psz == 0) psz = 1;
				int off = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = mul.%s %%v%d, %zu\n", off, f->ctx->iptr_ty, iv.reg, psz);
				if (op == BINARYOP_SUB)
				{
					int neg = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = neg.%s %%v%d\n", neg, f->ctx->iptr_ty, off);
					off = neg;
				}
				int np = pir_emit_ptr_add_reg(f, pv.reg, off);
				if (out) *out = (PirVal){ .reg = np, .type = et, .is_addr = false };
				return;
			}
			if (pir_type_is_scalar_int(lt) && rt->type_kind == TYPE_POINTER && op == BINARYOP_ADD)
			{
				PirVal iv = pir_coerce_scalar(f, lv, type_sz);
				PirVal pv = pir_rvalue(f, rv);
				size_t psz = pir_type_size(rt->pointer);
				if (psz == 0) psz = 1;
				int off = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = mul.%s %%v%d, %zu\n", off, f->ctx->iptr_ty, iv.reg, psz);
				int np = pir_emit_ptr_add_reg(f, pv.reg, off);
				if (out) *out = (PirVal){ .reg = np, .type = et, .is_addr = false };
				return;
			}
			if (lt->type_kind == TYPE_POINTER && rt->type_kind == TYPE_POINTER && op == BINARYOP_SUB)
			{
				PirVal p1 = pir_coerce_scalar(f, lv, type_sz);
				PirVal p2 = pir_coerce_scalar(f, rv, type_sz);
				size_t psz = pir_type_size(lt->pointer);
				if (psz == 0) psz = 1;
				int diff = pir_new_reg(f);
				int quot = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %%v%d\n", diff, f->ctx->iptr_ty, p1.reg, p2.reg);
				pir_buf_printf(&f->body_buf, "    %%v%d = div_s.%s %%v%d, %zu\n", quot, f->ctx->iptr_ty, diff, psz);
				if (out) *out = pir_coerce_scalar(f, (PirVal){ .reg = quot, .type = type_sz }, et);
				return;
			}

			/* Slice equality (float/padding/nested-slice safe via pir_emit_value_eq) */
			if (lt->type_kind == TYPE_SLICE && rt->type_kind == TYPE_SLICE && (op == BINARYOP_EQ || op == BINARYOP_NE))
			{
				int eq = pir_emit_value_eq(f, lt, lv, rv);
				if (op == BINARYOP_NE)
				{
					int ne = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = xor.i8 %%v%d, 1\n", ne, eq);
					eq = ne;
				}
				if (out) *out = (PirVal){ .reg = eq, .type = type_bool, .is_addr = false };
				return;
			}

			/* Vector / array binary ops & comparisons */
			if (pir_type_is_vec_or_arr(lt) && pir_type_is_vec_or_arr(rt))
			{
				if ((op == BINARYOP_EQ || op == BINARYOP_NE) && !pir_type_is_native_vec(lt) &&
				    pir_type_is_aggregate(pir_lower_type(lt->array.base)))
				{
					int eq = pir_emit_value_eq(f, lt, lv, rv);
					if (op == BINARYOP_NE)
					{
						int ne = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = xor.i8 %%v%d, 1\n", ne, eq);
						eq = ne;
					}
					if (out) *out = (PirVal){ .reg = eq, .type = type_bool, .is_addr = false };
					return;
				}
				PirVal res = emit_vector_binop(f, op, et, lv, rv);
				if (out) *out = res;
				return;
			}

			/* Aggregate equality (struct/any/union) */
			if ((pir_type_is_aggregate(lt) || pir_type_is_aggregate(rt)) && (op == BINARYOP_EQ || op == BINARYOP_NE))
			{
				int eq = pir_emit_value_eq(f, lt, lv, rv);
				if (op == BINARYOP_NE)
				{
					int ne = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = xor.i8 %%v%d, 1\n", ne, eq);
					eq = ne;
				}
				if (out) *out = (PirVal){ .reg = eq, .type = type_bool, .is_addr = false };
				return;
			}

			/* Scalar binary op */
			PirVal res = emit_scalar_binop(f, op, et, lv, rv);
			if (out) *out = res;
			return;
		}

		case EXPR_UNARY:
		{
			UnaryOp op  = expr->unary_expr.operator;
			Expr *inner = expr->unary_expr.expr;
			switch (op)
			{
				case UNARYOP_ADDR:
					if (inner->expr_kind == EXPR_ACCESS_RESOLVED &&
					    inner->access_resolved_expr.ref &&
					    inner->access_resolved_expr.ref->decl_kind == DECL_FUNC)
					{
						Decl *dyn_fn = inner->access_resolved_expr.ref;
						PirVal base  = pir_val_void();
						pir_emit_expr(f, inner->access_resolved_expr.parent, &base);
						if (!f->block_live) return;
						int tid_reg;
						if (base.type && base.type->type_kind == TYPE_TYPEID)
						{
							tid_reg = pir_coerce_scalar(f, base, type_voidptr).reg;
						}
						else
						{
							PirVal any_addr = pir_to_addr(f, base);
							int tid_ptr = pir_emit_ptr_offset(f, any_addr.reg, f->ctx->ptr_bytes);
							tid_reg = pir_emit_load_scalar(f, tid_ptr, type_voidptr, (size_t)f->ctx->ptr_align);
						}
						const char *rsym = pir_ensure_dyn_resolver(f->ctx, dyn_fn);
						int fn_reg = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = call ", fn_reg);
						pir_emit_sym(&f->body_buf, rsym);
						pir_buf_printf(&f->body_buf, "(%%v%d)\n", tid_reg);
						if (out) *out = (PirVal){ .reg = fn_reg, .type = et, .is_addr = false };
						return;
					}
					/* fallthrough */
				case UNARYOP_TADDR:
				{
					PirVal a = pir_val_void();
					pir_emit_lvalue_addr(f, inner, &a);
					if (out) *out = (PirVal){ .reg = a.reg, .type = et, .is_addr = false };
					return;
				}
				case UNARYOP_DEREF:
				{
					PirVal pv = pir_val_void();
					pir_emit_expr(f, inner, &pv);
					PirVal rv = pir_rvalue(f, pv);
					PirVal a = { .reg = rv.reg, .type = et, .is_addr = true };
					if (out) *out = pir_type_is_aggregate(et) ? a : pir_rvalue(f, a);
					return;
				}
				case UNARYOP_PLUS:
					pir_emit_expr(f, inner, out);
					return;
				case UNARYOP_NEG:
				{
					PirVal v = pir_val_void();
					pir_emit_expr(f, inner, &v);
					if (pir_type_is_native_vec(et))
					{
						Type *elt = pir_lower_type(et->array.base);
						PirVal sv = pir_coerce_scalar(f, v, et);
						int r = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n",
						               r, pir_type_is_scalar_float(elt) ? "fneg" : "neg",
						               pir_native_vec_str(et), sv.reg);
						if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
					}
					else if (pir_type_is_vec_or_arr(et))
					{
						Type *elt = pir_lower_type(et->array.base);
						int dst   = pir_alloca_type(f, et, 0);
						PirVal a  = pir_to_addr(f, v);
						size_t esz = pir_type_size(elt);
						for (size_t i = 0; i < (size_t)et->array.len; i++)
						{
							int sp = pir_emit_ptr_offset(f, a.reg, (int64_t)(i * esz));
							int sv = pir_emit_load_scalar(f, sp, elt, 0);
							int nr = emit_scalar_neg_reg(f, elt, sv);
							int dp = pir_emit_ptr_offset(f, dst, (int64_t)(i * esz));
							pir_emit_store_scalar(f, nr, dp, elt, 0);
						}
						if (out) *out = (PirVal){ .reg = dst, .type = et, .is_addr = true };
					}
					else
					{
						PirVal sv = pir_coerce_scalar(f, v, et);
						int r = emit_scalar_neg_reg(f, et, sv.reg);
						if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
					}
					return;
				}
				case UNARYOP_BITNEG:
				{
					PirVal v = pir_val_void();
					pir_emit_expr(f, inner, &v);
					if (pir_type_is_native_vec(et))
					{
						PirVal sv = pir_coerce_scalar(f, v, et);
						int r = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = not.%s %%v%d\n",
						               r, pir_native_vec_str(et), sv.reg);
						if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
					}
					else if (pir_type_is_vec_or_arr(et))
					{
						Type *elt = pir_lower_type(et->array.base);
						int dst   = pir_alloca_type(f, et, 0);
						PirVal a  = pir_to_addr(f, v);
						size_t esz = pir_type_size(elt);
						for (size_t i = 0; i < (size_t)et->array.len; i++)
						{
							int sp = pir_emit_ptr_offset(f, a.reg, (int64_t)(i * esz));
							int sv = pir_emit_load_scalar(f, sp, elt, 0);
							int nr = pir_new_reg(f);
							pir_buf_printf(&f->body_buf, "    %%v%d = not.%s %%v%d\n",
							               nr, pir_scalar_type_str(f->ctx, elt), sv);
							int dp = pir_emit_ptr_offset(f, dst, (int64_t)(i * esz));
							pir_emit_store_scalar(f, nr, dp, elt, 0);
						}
						if (out) *out = (PirVal){ .reg = dst, .type = et, .is_addr = true };
					}
					else
					{
						PirVal sv = pir_coerce_scalar(f, v, et);
						int r = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = not.%s %%v%d\n",
						               r, pir_scalar_type_str(f->ctx, et), sv.reg);
						if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
					}
					return;
				}
				case UNARYOP_NOT:
				{
					PirVal v = pir_val_void();
					pir_emit_expr(f, inner, &v);
					int b = pir_to_bool_i8(f, v);
					int r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.i8 %%v%d, 0\n", r, b);
					if (out) *out = (PirVal){ .reg = r, .type = type_bool, .is_addr = false };
					return;
				}
				case UNARYOP_INC:
				case UNARYOP_DEC:
				{
					int one_r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = const.i32 1\n", one_r);
					PirVal one = { .reg = one_r, .type = type_int, .is_addr = false };
					pir_emit_lvalue_assign(f, inner, NULL, one,
					                       (op == UNARYOP_INC) ? BINARYOP_ADD_ASSIGN : BINARYOP_SUB_ASSIGN, out);
					return;
				}
				default:
					if (out) *out = pir_val_void();
					return;
			}
		}

		case EXPR_POST_UNARY:
		{
			UnaryOp op  = expr->unary_expr.operator;
			Expr *inner = expr->unary_expr.expr;
			int one_r = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = const.i32 1\n", one_r);
			PirVal one = { .reg = one_r, .type = type_int, .is_addr = false };
			if (is_bitstruct_lvalue(inner))
			{
				Expr *parent      = inner->access_resolved_expr.parent;
				Decl *member      = inner->access_resolved_expr.ref;
				Type *mt          = pir_decl_type(member);
				Decl *bs_decl     = NULL;
				size_t base_align = 0;
				int base_ptr      = resolve_bitstruct_base(f, parent, member, &bs_decl, &base_align);
				if (!f->block_live) return;
				PirVal old_val = pir_emit_bitstruct_read_at(f, base_ptr, bs_decl, member, mt, base_align);
				PirVal new_val = emit_scalar_binop(f, (op == UNARYOP_INC) ? BINARYOP_ADD : BINARYOP_SUB,
				                                   mt, old_val, one);
				pir_emit_bitstruct_store_at(f, base_ptr, bs_decl, member, new_val, base_align);
				if (out) *out = old_val;
				return;
			}
			PirVal addr = pir_val_void();
			pir_emit_lvalue_addr(f, inner, &addr);
			if (!f->block_live) return;
			PirVal old_val = pir_val_void();
			if (out)
			{
				if (pir_type_is_aggregate(addr.type))
				{
					int snap = pir_alloca_type(f, addr.type, 0);
					pir_emit_memcpy(f, snap, addr.reg, pir_type_size(addr.type), 1);
					old_val = (PirVal){ .reg = snap, .type = addr.type, .is_addr = true };
				}
				else
				{
					old_val = pir_rvalue(f, addr);
				}
			}
			pir_emit_lvalue_assign(f, inner, &addr, one,
			                       (op == UNARYOP_INC) ? BINARYOP_ADD_ASSIGN : BINARYOP_SUB_ASSIGN, NULL);
			if (out) *out = old_val;
			return;
		}

		case EXPR_BITACCESS:
		{
			PirVal v = emit_bitstruct_read(f, expr->access_resolved_expr.parent, expr->access_resolved_expr.ref, et);
			if (out) *out = v;
			return;
		}

		case EXPR_BITASSIGN:
		{
			emit_assign_expr(f, exprptr(expr->binary_expr.left), exprptr(expr->binary_expr.right),
			                 expr->binary_expr.operator, out);
			return;
		}

		case EXPR_ACCESS_RESOLVED:
		{
			Decl *ref = expr->access_resolved_expr.ref;
			if (ref && ref->decl_kind == DECL_VAR && ref->var.kind == VARDECL_BITMEMBER)
			{
				PirVal v = emit_bitstruct_read(f, expr->access_resolved_expr.parent, ref, et);
				if (out) *out = v;
				return;
			}
			PirVal a = pir_val_void();
			pir_emit_lvalue_addr(f, expr, &a);
			if (!f->block_live) return;
			if (a.fault_reg != 0 && f->active_catch.catch_lbl != 0)
			{
				int freg = pir_load_val_fault(f, a);
				pir_emit_optional_jump(f, freg, false);
				if (!f->block_live) return;
				a.fault_reg     = 0;
				a.fault_is_addr = false;
			}
			if (out) *out = pir_type_is_aggregate(et) ? a : pir_rvalue(f, a);
			return;
		}

		case EXPR_SUBSCRIPT:
		{
			Expr *pe = exprptr(expr->subscript_expr.expr);
			Type *pt = pir_expr_type(pe);
			Expr *ie = exprptr(expr->subscript_expr.index.expr);
			if (pir_type_is_native_vec(pt) && !expr->subscript_expr.index.start_from_end &&
			    ie && ie->expr_kind == EXPR_CONST && ie->const_expr.const_kind == CONST_INTEGER)
			{
				int64_t idx = int_to_i64(ie->const_expr.ixx);
				if (idx >= 0 && (size_t)idx < (size_t)pt->array.len)
				{
					PirVal pv = pir_val_void();
					pir_emit_expr(f, pe, &pv);
					if (!f->block_live) return;
					PirVal vr = pir_rvalue(f, pv);
					int r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %" PRId64 "\n",
					               r, pir_native_vec_str(pt), vr.reg, idx);
					Type *elt = pir_lower_type(pt->array.base);
					if (out) *out = (PirVal){ .reg = r, .type = pir_type_is_zst(et) ? elt : et, .is_addr = false };
					return;
				}
			}
			PirVal a = pir_val_void();
			pir_emit_lvalue_addr(f, expr, &a);
			if (out) *out = pir_type_is_aggregate(a.type) ? a : pir_rvalue(f, a);
			return;
		}

		case EXPR_SUBSCRIPT_ADDR:
		{
			Type *elem_t = NULL;
			int ep = emit_subscript_elem_ptr(f, exprptr(expr->subscript_expr.expr), expr->subscript_expr.index, &elem_t, NULL);
			if (out) *out = (PirVal){ .reg = ep, .type = et, .is_addr = false };
			return;
		}

		case EXPR_SUBSCRIPT_ASSIGN:
		{
			emit_assign_expr(f, exprptr(expr->binary_expr.left), exprptr(expr->binary_expr.right),
			                 expr->binary_expr.operator, out);
			return;
		}

		case EXPR_POINTER_OFFSET:
		{
			PirVal pv = pir_val_void(), ov = pir_val_void();
			pir_emit_expr(f, exprptr(expr->pointer_offset_expr.ptr), &pv);
			pir_emit_expr(f, exprptr(expr->pointer_offset_expr.offset), &ov);
			PirVal pr = pir_rvalue(f, pv);
			PirVal ir = pir_coerce_scalar(f, ov, type_sz);
			size_t psz = (et->type_kind == TYPE_POINTER && pir_valid_type(et->pointer)) ? pir_type_size(et->pointer) : 1;
			if (psz == 0) psz = 1;
			int bytes = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = mul.%s %%v%d, %zu\n", bytes, f->ctx->iptr_ty, ir.reg, psz);
			int np = pir_emit_ptr_add_reg(f, pr.reg, bytes);
			if (out) *out = (PirVal){ .reg = np, .type = et, .is_addr = false };
			return;
		}

		case EXPR_BUILTIN_ACCESS:
		{
			Expr *parent = exprptr(expr->builtin_access_expr.inner);
			switch (expr->builtin_access_expr.kind)
			{
				case ACCESS_TYPEOFANYFAULT:
				case ACCESS_TYPEOFANY:
				{
					PirVal pv = pir_val_void();
					pir_emit_expr(f, parent, &pv);
					PirVal pa = pir_to_addr(f, pv);
					int tp = pir_emit_ptr_offset(f, pa.reg, f->ctx->ptr_bytes);
					int tr = pir_emit_load_scalar(f, tp, type_typeid, (size_t)f->ctx->ptr_align);
					if (out) *out = (PirVal){ .reg = tr, .type = type_typeid, .is_addr = false };
					return;
				}
				case ACCESS_FAULTNAME:
				{
					PirVal pv = pir_val_void();
					pir_emit_expr(f, parent, &pv);
					int pr = pir_coerce_scalar(f, pv, type_voidptr).reg;
					if (et->type_kind == TYPE_SLICE)
					{
						char ssig[96];
						snprintf(ssig, sizeof(ssig), "(%%p0: ptr) : %s, cc \"c\"", f->ctx->iptr_ty);
						pir_ensure_extern_c_func(f->ctx, "strlen", ssig);
						int slot = pir_alloca_type(f, type_chars, (size_t)f->ctx->ptr_align);
						int is_null = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.ptr %%v%d, null\n", is_null, pr);
						int l_ok = pir_new_lbl(f), l_null = pir_new_lbl(f), l_done = pir_new_lbl(f);
						pir_emit_br(f, is_null, l_null, l_ok);
						pir_emit_label(f, l_null);
						pir_emit_zero_mem(f, slot, (size_t)(f->ctx->ptr_bytes * 2), (size_t)f->ctx->ptr_align);
						pir_emit_jmp(f, l_done);
						pir_emit_label(f, l_ok);
						int slen = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = call @strlen(%%v%d)\n", slen, pr);
						pir_emit_store_scalar(f, pr, slot, type_voidptr, (size_t)f->ctx->ptr_align);
						int lp = pir_emit_ptr_offset(f, slot, f->ctx->ptr_bytes);
						pir_buf_printf(&f->body_buf, "    store.%s %%v%d, %%v%d, align %d\n", f->ctx->iptr_ty, slen, lp, f->ctx->ptr_align);
						pir_emit_jmp(f, l_done);
						pir_emit_label(f, l_done);
						if (out) *out = (PirVal){ .reg = slot, .type = et, .is_addr = true };
					}
					else
					{
						if (out) *out = (PirVal){ .reg = pr, .type = et, .is_addr = false };
					}
					return;
				}
				case ACCESS_ENUMNAME:
				{
					Type *en_t = pir_unwrap_alias(type_no_optional(parent->type));
					const char *tsym = pir_typeid_sym(f->ctx, en_t);
					PirVal ev = pir_val_void();
					pir_emit_expr(f, parent, &ev);
					PirVal ord = pir_coerce_scalar(f, ev, type_usz);
					int tp = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = addr ", tp);
					pir_emit_sym(&f->body_buf, tsym);
					pir_buf_append_char(&f->body_buf, '\n');
					int np  = pir_emit_ptr_offset(f, tp, f->ctx->ptr_bytes * 7);
					int arr = pir_emit_load_scalar(f, np, type_voidptr, (size_t)f->ctx->ptr_align);
					int off = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = mul.%s %%v%d, %d\n", off, f->ctx->iptr_ty, ord.reg, f->ctx->ptr_bytes * 2);
					int ep  = pir_emit_ptr_add_reg(f, arr, off);
					if (out) *out = (PirVal){ .reg = ep, .type = et, .is_addr = true };
					return;
				}
				default:
					if (out) *out = pir_val_void();
					return;
			}
		}

		case EXPR_PTR_ACCESS:
		{
			Expr *inner = expr->inner_expr;
			PirVal pv = pir_val_void();
			pir_emit_expr(f, inner, &pv);
			PirVal pa = pir_to_addr(f, pv);
			int pr = pir_emit_load_scalar(f, pa.reg, type_voidptr, (size_t)f->ctx->ptr_align);
			if (out) *out = (PirVal){ .reg = pr, .type = pir_type_is_zst(et) ? type_voidptr : et, .is_addr = false };
			return;
		}

		case EXPR_DEFAULT_ARG:
			pir_emit_expr(f, expr->default_arg_expr.inner, out);
			return;

		case EXPR_OTHER_CONTEXT:
			pir_emit_expr(f, expr->expr_other_context.inner, out);
			return;

		case EXPR_CONTRACT:
			if (expr->contract_expr.decl_exprs) pir_emit_ignored_expr(f, expr->contract_expr.decl_exprs);
			if (out) *out = pir_val_void();
			return;

		case EXPR_SLICE_LEN:
		{
			Expr *inner = expr->inner_expr;
			PirVal pv = pir_val_void();
			pir_emit_expr(f, inner, &pv);
			PirVal pa = pir_to_addr(f, pv);
			int lp = pir_emit_ptr_offset(f, pa.reg, f->ctx->ptr_bytes);
			int lr = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n",
			               lr, f->ctx->iptr_ty, lp, f->ctx->ptr_align);
			if (out) *out = pir_coerce_scalar(f, (PirVal){ .reg = lr, .type = type_usz }, et);
			return;
		}

		case EXPR_LENGTHOF:
		{
			Expr *inner = expr->inner_expr;
			Type *it    = inner ? pir_expr_type(inner) : type_void;
			if (it->type_kind == TYPE_SLICE)
			{
				PirVal pv = pir_val_void();
				pir_emit_expr(f, inner, &pv);
				PirVal pa = pir_to_addr(f, pv);
				int lp = pir_emit_ptr_offset(f, pa.reg, f->ctx->ptr_bytes);
				int lr = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n",
				               lr, f->ctx->iptr_ty, lp, f->ctx->ptr_align);
				if (out) *out = pir_coerce_scalar(f, (PirVal){ .reg = lr, .type = type_usz }, et);
			}
			else
			{
				uint64_t len = pir_type_is_vec_or_arr(it) ? (uint64_t)it->array.len : 0;
				int lr = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %llu\n",
				               lr, pir_scalar_type_str(f->ctx, et), (unsigned long long)len);
				if (out) *out = (PirVal){ .reg = lr, .type = et, .is_addr = false };
			}
			return;
		}

		case EXPR_MAKE_SLICE:
		{
			int slot = pir_alloca_type(f, type_chars, (size_t)f->ctx->ptr_align);
			if (expr->make_slice_expr.ptr)
			{
				PirVal pv = pir_val_void();
				pir_emit_expr(f, expr->make_slice_expr.ptr, &pv);
				int pr = pir_coerce_scalar(f, pv, type_voidptr).reg;
				pir_emit_store_scalar(f, pr, slot, type_voidptr, (size_t)f->ctx->ptr_align);
			}
			else
			{
				pir_buf_printf(&f->body_buf, "    store.ptr null, %%v%d, align %d\n", slot, f->ctx->ptr_align);
			}
			int lp = pir_emit_ptr_offset(f, slot, f->ctx->ptr_bytes);
			pir_buf_printf(&f->body_buf, "    store.%s %llu, %%v%d, align %d\n",
			               f->ctx->iptr_ty, (unsigned long long)expr->make_slice_expr.len, lp, f->ctx->ptr_align);
			if (out) *out = (PirVal){ .reg = slot, .type = et, .is_addr = true };
			return;
		}

		case EXPR_MAKE_ANY:
		{
			int slot = pir_alloca_type(f, type_any, (size_t)f->ctx->ptr_align);
			if (expr->make_any_expr.inner)
			{
				PirVal pv = pir_val_void();
				pir_emit_expr(f, expr->make_any_expr.inner, &pv);
				int pr = pir_coerce_scalar(f, pv, type_voidptr).reg;
				pir_emit_store_scalar(f, pr, slot, type_voidptr, (size_t)f->ctx->ptr_align);
			}
			else
			{
				pir_buf_printf(&f->body_buf, "    store.ptr null, %%v%d, align %d\n", slot, f->ctx->ptr_align);
			}
			int tp = pir_emit_ptr_offset(f, slot, f->ctx->ptr_bytes);
			if (expr->make_any_expr.typeid)
			{
				PirVal tv = pir_val_void();
				pir_emit_expr(f, expr->make_any_expr.typeid, &tv);
				int tr = pir_coerce_scalar(f, tv, type_typeid).reg;
				pir_emit_store_scalar(f, tr, tp, type_typeid, (size_t)f->ctx->ptr_align);
			}
			else
			{
				pir_buf_printf(&f->body_buf, "    store.ptr null, %%v%d, align %d\n", tp, f->ctx->ptr_align);
			}
			if (out) *out = (PirVal){ .reg = slot, .type = et, .is_addr = true };
			return;
		}

		case EXPR_SLICE:
		{
			Expr *pe = exprptr(expr->slice_expr.expr);
			Type *pt = pir_expr_type(pe);
			Type *elem_t = (et->type_kind == TYPE_SLICE && pir_valid_type(et->array.base))
			                   ? pir_lower_type(et->array.base)
			                   : (pt->type_kind == TYPE_POINTER ? pir_lower_type(pt->pointer) : pir_lower_type(pt->array.base));
			if (pir_type_is_zst(elem_t)) elem_t = type_char;

			int base_ptr = 0, len_r = 0;
			if (pt->type_kind == TYPE_POINTER)
			{
				PirVal pv = pir_val_void();
				pir_emit_expr(f, pe, &pv);
				base_ptr = pir_rvalue(f, pv).reg;
			}
			else if (pt->type_kind == TYPE_SLICE)
			{
				PirVal pv = pir_val_void();
				pir_emit_expr(f, pe, &pv);
				PirVal pa = pir_to_addr(f, pv);
				base_ptr  = pir_emit_load_scalar(f, pa.reg, type_voidptr, (size_t)f->ctx->ptr_align);
				int lp    = pir_emit_ptr_offset(f, pa.reg, f->ctx->ptr_bytes);
				len_r     = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n",
				               len_r, f->ctx->iptr_ty, lp, f->ctx->ptr_align);
			}
			else
			{
				PirVal pa = pir_val_void();
				pir_emit_lvalue_addr(f, pe, &pa);
				base_ptr = pa.reg;
				len_r    = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %llu\n",
				               len_r, f->ctx->iptr_ty, (unsigned long long)pt->array.len);
			}

			Range range = expr->slice_expr.range;
			int start_r = 0;
			if (range.range_type == RANGE_CONST_RANGE)
			{
				start_r = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %lld\n", start_r, f->ctx->iptr_ty, (long long)range.start_index);
			}
			else if (range.start)
			{
				PirVal sv = pir_val_void();
				pir_emit_expr(f, exprptr(range.start), &sv);
				int rs = pir_coerce_scalar(f, sv, type_usz).reg;
				if (range.start_from_end)
				{
					start_r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %%v%d\n", start_r, f->ctx->iptr_ty, len_r, rs);
				}
				else start_r = rs;
			}
			else
			{
				start_r = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = const.%s 0\n", start_r, f->ctx->iptr_ty);
			}

			bool has_end = (range.range_type != RANGE_DYNAMIC || range.end != 0);
			int end_r    = 0;
			if (has_end)
			{
				int raw_end = 0;
				if (range.range_type == RANGE_CONST_RANGE)
				{
					raw_end = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %lld\n", raw_end, f->ctx->iptr_ty, (long long)range.len_index);
				}
				else if (range.range_type == RANGE_CONST_LEN || range.range_type == RANGE_CONST_END)
				{
					raw_end = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %lld\n", raw_end, f->ctx->iptr_ty, (long long)range.const_end);
				}
				else if (range.end)
				{
					PirVal ev = pir_val_void();
					pir_emit_expr(f, exprptr(range.end), &ev);
					raw_end = pir_coerce_scalar(f, ev, type_usz).reg;
				}
				if (range.end_from_end)
				{
					end_r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %%v%d\n", end_r, f->ctx->iptr_ty, len_r, raw_end);
				}
				else end_r = raw_end;

				if (range.is_len)
				{
					int sum = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = add.%s %%v%d, %%v%d\n", sum, f->ctx->iptr_ty, end_r, start_r);
					end_r = sum;
				}
			}
			else
			{
				end_r = len_r;
			}

			int slen = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %%v%d\n", slen, f->ctx->iptr_ty, end_r, start_r);
			if (!range.is_len && has_end && range.range_type != RANGE_CONST_RANGE)
			{
				int p1 = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = add.%s %%v%d, 1\n", p1, f->ctx->iptr_ty, slen);
				slen = p1;
			}

			size_t esz = pir_type_size(elem_t);
			int boff   = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = mul.%s %%v%d, %zu\n", boff, f->ctx->iptr_ty, start_r, esz);
			int sptr = pir_emit_ptr_add_reg(f, base_ptr, boff);

			int slot = pir_alloca_type(f, type_chars, (size_t)f->ctx->ptr_align);
			pir_emit_store_scalar(f, sptr, slot, type_voidptr, (size_t)f->ctx->ptr_align);
			int lp = pir_emit_ptr_offset(f, slot, f->ctx->ptr_bytes);
			pir_buf_printf(&f->body_buf, "    store.%s %%v%d, %%v%d, align %d\n",
			               f->ctx->iptr_ty, slen, lp, f->ctx->ptr_align);
			if (out) *out = (PirVal){ .reg = slot, .type = et, .is_addr = true };
			return;
		}

		case EXPR_SLICE_ASSIGN:
		case EXPR_SLICE_COPY:
		{
			Expr *le = exprptr(expr->slice_assign_expr.left);
			Expr *re = exprptr(expr->slice_assign_expr.right);
			PirVal lv = pir_val_void(), rv = pir_val_void();
			pir_emit_expr(f, le, &lv);
			pir_emit_expr(f, re, &rv);
			PirVal la = pir_to_addr(f, lv);
			Type *lt  = pir_expr_type(le);
			Type *elt = pir_lower_type(lt->array.base);
			size_t esz = pir_type_size(elt);
			int dst_p = pir_emit_load_scalar(f, la.reg, type_voidptr, (size_t)f->ctx->ptr_align);
			int lp    = pir_emit_ptr_offset(f, la.reg, f->ctx->ptr_bytes);
			int len_r = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n",
			               len_r, f->ctx->iptr_ty, lp, f->ctx->ptr_align);

			if (expr->expr_kind == EXPR_SLICE_COPY)
			{
				PirVal ra = pir_to_addr(f, rv);
				Type *rt  = pir_expr_type(re);
				int src_p = (rt->type_kind == TYPE_SLICE)
				                ? pir_emit_load_scalar(f, ra.reg, type_voidptr, (size_t)f->ctx->ptr_align)
				                : ra.reg;
				int nb = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = mul.%s %%v%d, %zu\n", nb, f->ctx->iptr_ty, len_r, esz);
				pir_buf_printf(&f->body_buf, "    memmove %%v%d, %%v%d, %%v%d, align 1\n", dst_p, src_p, nb);
			}
			else
			{
				/* Fill loop: for i in 0..len: dst[i] = rv */
				int idx_s = pir_alloca_type(f, type_usz, (size_t)f->ctx->ptr_align);
				pir_buf_printf(&f->body_buf, "    store.%s 0, %%v%d, align %d\n", f->ctx->iptr_ty, idx_s, f->ctx->ptr_align);
				int lc = pir_new_lbl(f), lb = pir_new_lbl(f), le_lbl = pir_new_lbl(f);
				pir_emit_jmp(f, lc);
				pir_emit_label(f, lc);
				int ci = pir_new_reg(f), ok = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n", ci, f->ctx->iptr_ty, idx_s, f->ctx->ptr_align);
				pir_buf_printf(&f->body_buf, "    %%v%d = cmp_lt_u.%s %%v%d, %%v%d\n", ok, f->ctx->iptr_ty, ci, len_r);
				pir_emit_br(f, ok, lb, le_lbl);
				pir_emit_label(f, lb);
				int bo = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = mul.%s %%v%d, %zu\n", bo, f->ctx->iptr_ty, ci, esz);
				int ep = pir_emit_ptr_add_reg(f, dst_p, bo);
				pir_store_value_to_slot(f, ep, elt, rv);
				int ni = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = add.%s %%v%d, 1\n", ni, f->ctx->iptr_ty, ci);
				pir_buf_printf(&f->body_buf, "    store.%s %%v%d, %%v%d, align %d\n", f->ctx->iptr_ty, ni, idx_s, f->ctx->ptr_align);
				pir_emit_jmp(f, lc);
				pir_emit_label(f, le_lbl);
			}
			if (out) *out = la;
			return;
		}

		case EXPR_COMPOUND_LITERAL:
			pir_emit_expr(f, expr->expr_compound_literal.initializer, out);
			return;

		case EXPR_INITIALIZER_LIST:
		{
			if (pir_type_is_zst(et)) { if (out) *out = pir_val_void(); return; }
			Expr **els = expr->initializer_list;
			int n = vec_size(els);
			if (pir_type_is_native_vec(et))
			{
				const char *vs = pir_native_vec_str(et);
				Type *elt      = pir_lower_type(et->array.base);
				size_t vlen    = (size_t)et->array.len;
				int cur        = ((size_t)n < vlen) ? pir_emit_zero_val(f, et) : 0;
				for (int i = 0; i < n && (size_t)i < vlen; i++)
				{
					PirVal ev = pir_val_void();
					pir_emit_expr(f, els[i], &ev);
					if (!f->block_live) return;
					PirVal cv = pir_coerce_scalar(f, ev, elt);
					int nx = pir_new_reg(f);
					if (cur == 0)
					{
						pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s undef, %%v%d, %d\n", nx, vs, cv.reg, i);
					}
					else
					{
						pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s %%v%d, %%v%d, %d\n", nx, vs, cur, cv.reg, i);
					}
					cur = nx;
				}
				if (cur == 0) cur = pir_emit_zero_val(f, et);
				if (out) *out = (PirVal){ .reg = cur, .type = et, .is_addr = false };
				return;
			}
			int slot = pir_alloca_type(f, et, 0);
			pir_emit_zero_mem(f, slot, pir_type_size(et), pir_type_align(et));
			if (et->type_kind == TYPE_SLICE)
			{
				if (n > 0)
				{
					Type *elt  = pir_lower_type(et->array.base);
					size_t esz = pir_type_size(elt);
					size_t eal = pir_type_align(elt);
					int arr_slot = pir_alloca_bytes(f, (size_t)n * (esz ? esz : 1), eal);
					for (int i = 0; i < n; i++)
					{
						PirVal ev = pir_val_void();
						pir_emit_expr(f, els[i], &ev);
						if (!f->block_live) return;
						int ep = pir_emit_ptr_offset(f, arr_slot, (int64_t)((size_t)i * esz));
						pir_store_value_to_slot(f, ep, elt, ev);
					}
					pir_emit_store_scalar(f, arr_slot, slot, type_voidptr, (size_t)f->ctx->ptr_align);
					int lp = pir_emit_ptr_offset(f, slot, f->ctx->ptr_bytes);
					pir_buf_printf(&f->body_buf, "    store.%s %d, %%v%d, align %d\n",
					               f->ctx->iptr_ty, n, lp, f->ctx->ptr_align);
				}
			}
			else if (et->type_kind == TYPE_STRUCT && et->decl && et->decl->strukt.members)
			{
				Decl **ms = et->decl->strukt.members;
				int mc = vec_size(ms);
				for (int i = 0; i < n && i < mc; i++)
				{
					PirVal mv = pir_val_void();
					pir_emit_expr(f, els[i], &mv);
					int fp = pir_emit_ptr_offset(f, slot, (int64_t)ms[i]->offset);
					pir_store_value_to_slot(f, fp, pir_decl_type(ms[i]), mv);
				}
			}
			else if (pir_type_is_vec_or_arr(et))
			{
				Type *elt  = pir_lower_type(et->array.base);
				size_t esz = pir_type_size(elt);
				for (int i = 0; i < n; i++)
				{
					PirVal ev = pir_val_void();
					pir_emit_expr(f, els[i], &ev);
					int ep = pir_emit_ptr_offset(f, slot, (int64_t)((size_t)i * esz));
					pir_store_value_to_slot(f, ep, elt, ev);
				}
			}
			else if (et->type_kind == TYPE_UNION && n > 0 && et->decl && et->decl->strukt.members)
			{
				PirVal mv = pir_val_void();
				pir_emit_expr(f, els[0], &mv);
				pir_store_value_to_slot(f, slot, pir_decl_type(et->decl->strukt.members[0]), mv);
			}
			else if (n > 0)
			{
				PirVal mv = pir_val_void();
				pir_emit_expr(f, els[0], &mv);
				pir_store_value_to_slot(f, slot, et, mv);
			}
			PirVal res = { .reg = slot, .type = et, .is_addr = true };
			if (out) *out = pir_type_is_aggregate(et) ? res : pir_rvalue(f, res);
			return;
		}

		case EXPR_DESIGNATED_INITIALIZER_LIST:
		{
			if (pir_type_is_zst(et)) { if (out) *out = pir_val_void(); return; }
			int slot = pir_alloca_type(f, et, 0);
			pir_emit_zero_mem(f, slot, pir_type_size(et), pir_type_align(et));
			if (expr->designated_init.splat && pir_type_is_vec_or_arr(et))
			{
				PirVal sv = pir_val_void();
				pir_emit_expr(f, expr->designated_init.splat, &sv);
				Type *elt  = pir_lower_type(et->array.base);
				size_t esz = pir_type_size(elt);
				for (size_t i = 0; i < (size_t)et->array.len; i++)
				{
					int ep = pir_emit_ptr_offset(f, slot, (int64_t)(i * esz));
					pir_store_value_to_slot(f, ep, elt, sv);
				}
			}
			FOREACH(Expr *, d, expr->designated_init.list)
			{
				if (d->expr_kind != EXPR_DESIGNATOR || !d->designator_expr.value) continue;
				PirVal mv = pir_val_void();
				pir_emit_expr(f, d->designator_expr.value, &mv);
				if (!f->block_live) return;
				DesignatorElement **path = d->designator_expr.path;
				pir_emit_designated_store_path(f, slot, 0, et, expr->type, path, 0, (int)vec_size(path), mv);
			}
			PirVal res = { .reg = slot, .type = et, .is_addr = true };
			if (out) *out = pir_type_is_aggregate(et) ? res : pir_rvalue(f, res);
			return;
		}

		case EXPR_TERNARY:
		{
			int res_slot = pir_type_is_zst(et) ? 0 : pir_alloca_type(f, et, 0);
			PirVal cv = pir_val_void();
			pir_emit_expr(f, exprptr(expr->ternary_expr.cond), &cv);
			if (!f->block_live) return;

			int cond_i8 = pir_to_bool_i8(f, cv);
			int l_then = pir_new_lbl(f), l_else = pir_new_lbl(f), l_done = pir_new_lbl(f);
			pir_emit_br(f, cond_i8, l_then, l_else);

			pir_emit_label(f, l_then);
			if (expr->ternary_expr.then_expr)
			{
				PirVal tv = pir_val_void();
				pir_emit_expr(f, exprptr(expr->ternary_expr.then_expr), &tv);
				if (f->block_live && res_slot) pir_store_value_to_slot(f, res_slot, et, tv);
			}
			else
			{
				/* Elvis operator `a ?: b`: use already-evaluated `cv` */
				if (res_slot) pir_store_value_to_slot(f, res_slot, et, cv);
			}
			bool t_live = f->block_live;
			if (t_live) pir_emit_jmp(f, l_done);

			pir_emit_label(f, l_else);
			PirVal ev = pir_val_void();
			pir_emit_expr(f, exprptr(expr->ternary_expr.else_expr), &ev);
			bool e_live = f->block_live;
			if (e_live)
			{
				if (res_slot) pir_store_value_to_slot(f, res_slot, et, ev);
				pir_emit_jmp(f, l_done);
			}

			if (t_live || e_live)
			{
				pir_emit_label(f, l_done);
				if (out)
				{
					if (!res_slot) *out = pir_val_void();
					else
					{
						PirVal v = { .reg = res_slot, .type = et, .is_addr = true };
						*out = pir_type_is_aggregate(et) ? v : pir_rvalue(f, v);
					}
				}
			}
			return;
		}

		case EXPR_COND:
		{
			Expr **conds = expr->cond_expr;
			int n = vec_size(conds);
			PirVal last = pir_val_void();
			for (int i = 0; i < n; i++)
			{
				pir_emit_expr(f, conds[i], &last);
				if (!f->block_live) return;
			}
			if (out) *out = last;
			return;
		}

		case EXPR_EXPRESSION_LIST:
		{
			Expr **list = expr->expression_list;
			int n = vec_size(list);
			PirVal last = pir_val_void();
			for (int i = 0; i < n; i++)
			{
				pir_emit_expr(f, list[i], &last);
				if (!f->block_live) return;
			}
			if (out) *out = last;
			return;
		}

		case EXPR_TWO:
		{
			pir_emit_ignored_expr(f, expr->two_expr.first);
			if (!f->block_live) return;
			pir_emit_expr(f, expr->two_expr.last, out);
			return;
		}

		case EXPR_SCALAR_TO_VECTOR:
		case EXPR_SPLAT:
		{
			PirVal sv = pir_val_void();
			pir_emit_expr(f, expr->inner_expr, &sv);
			Type *elt = pir_lower_type(et->array.base);
			PirVal cv = pir_coerce_scalar(f, sv, elt);
			if (pir_type_is_native_vec(et))
			{
				int r = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = splat.%s %%v%d\n", r, pir_native_vec_str(et), cv.reg);
				if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
				return;
			}
			int dst    = pir_alloca_type(f, et, 0);
			size_t esz = pir_type_size(elt);
			for (size_t i = 0; i < (size_t)et->array.len; i++)
			{
				int dp = pir_emit_ptr_offset(f, dst, (int64_t)(i * esz));
				pir_emit_store_scalar(f, cv.reg, dp, elt, 0);
			}
			if (out) *out = (PirVal){ .reg = dst, .type = et, .is_addr = true };
			return;
		}

		case EXPR_SWIZZLE:
		{
			Expr *pe = exprptr(expr->swizzle_expr.parent);
			Type *pt = pir_expr_type(pe);
			PirVal pv = pir_val_void();
			pir_emit_expr(f, pe, &pv);
			Type *elt = pir_type_is_vec_or_arr(et) ? pir_lower_type(et->array.base) : et;
			if (pir_type_is_native_vec(pt))
			{
				PirVal vr = pir_coerce_scalar(f, pv, pt);
				const char *pvs = pir_native_vec_str(pt);
				if (!pir_type_is_vec_or_arr(et))
				{
					int idx = SWIZZLE_INDEX(expr->swizzle_expr.swizzle[0]);
					int r   = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %d\n", r, pvs, vr.reg, idx);
					if (out) *out = (PirVal){ .reg = r, .type = elt, .is_addr = false };
					return;
				}
				if (pir_type_is_native_vec(et))
				{
					const char *dvs = pir_native_vec_str(et);
					if (strcmp(pvs, dvs) == 0)
					{
						int r = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = shuffle.%s %%v%d, %%v%d [", r, dvs, vr.reg, vr.reg);
						for (size_t i = 0; i < (size_t)et->array.len; i++)
						{
							if (i > 0) pir_buf_append(&f->body_buf, ", ");
							pir_buf_printf(&f->body_buf, "%d", (int)SWIZZLE_INDEX(expr->swizzle_expr.swizzle[i]));
						}
						pir_buf_append(&f->body_buf, "]\n");
						if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
						return;
					}
					int cur = 0;
					for (size_t i = 0; i < (size_t)et->array.len; i++)
					{
						int idx = SWIZZLE_INDEX(expr->swizzle_expr.swizzle[i]);
						int e   = pir_new_reg(f);
						int nx  = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %d\n", e, pvs, vr.reg, idx);
						if (i == 0) pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s undef, %%v%d, 0\n", nx, dvs, e);
						else        pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s %%v%d, %%v%d, %zu\n", nx, dvs, cur, e, i);
						cur = nx;
					}
					if (out) *out = (PirVal){ .reg = cur, .type = et, .is_addr = false };
					return;
				}
				size_t esz = pir_type_size(elt);
				int dst = pir_alloca_type(f, et, 0);
				for (size_t i = 0; i < (size_t)et->array.len; i++)
				{
					int idx = SWIZZLE_INDEX(expr->swizzle_expr.swizzle[i]);
					int e   = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %d\n", e, pvs, vr.reg, idx);
					int dp = pir_emit_ptr_offset(f, dst, (int64_t)(i * esz));
					pir_emit_store_scalar(f, e, dp, elt, 0);
				}
				if (out) *out = (PirVal){ .reg = dst, .type = et, .is_addr = true };
				return;
			}
			PirVal pa = pir_to_addr(f, pv);
			size_t esz = pir_type_size(elt);
			if (!pir_type_is_vec_or_arr(et))
			{
				int idx = SWIZZLE_INDEX(expr->swizzle_expr.swizzle[0]);
				int sp  = pir_emit_ptr_offset(f, pa.reg, (int64_t)((size_t)idx * esz));
				int v   = pir_emit_load_scalar(f, sp, elt, 0);
				if (out) *out = (PirVal){ .reg = v, .type = elt, .is_addr = false };
				return;
			}
			if (pir_type_is_native_vec(et))
			{
				const char *dvs = pir_native_vec_str(et);
				int cur = 0;
				for (size_t i = 0; i < (size_t)et->array.len; i++)
				{
					int idx = SWIZZLE_INDEX(expr->swizzle_expr.swizzle[i]);
					int sp  = pir_emit_ptr_offset(f, pa.reg, (int64_t)((size_t)idx * esz));
					int v   = pir_emit_load_scalar(f, sp, elt, 0);
					int nx  = pir_new_reg(f);
					if (i == 0) pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s undef, %%v%d, 0\n", nx, dvs, v);
					else        pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s %%v%d, %%v%d, %zu\n", nx, dvs, cur, v, i);
					cur = nx;
				}
				if (out) *out = (PirVal){ .reg = cur, .type = et, .is_addr = false };
				return;
			}
			int dst = pir_alloca_type(f, et, 0);
			for (size_t i = 0; i < (size_t)et->array.len; i++)
			{
				int idx = SWIZZLE_INDEX(expr->swizzle_expr.swizzle[i]);
				int sp  = pir_emit_ptr_offset(f, pa.reg, (int64_t)((size_t)idx * esz));
				int v   = pir_emit_load_scalar(f, sp, elt, 0);
				int dp  = pir_emit_ptr_offset(f, dst, (int64_t)(i * esz));
				pir_emit_store_scalar(f, v, dp, elt, 0);
			}
			if (out) *out = (PirVal){ .reg = dst, .type = et, .is_addr = true };
			return;
		}

		case EXPR_VECTOR_FROM_ARRAY:
		case EXPR_VECTOR_TO_ARRAY:
		case EXPR_SLICE_TO_VEC_ARRAY:
		{
			PirVal iv = pir_val_void();
			pir_emit_expr(f, expr->inner_expr, &iv);
			if (pir_type_is_native_vec(et))
			{
				int src_p = 0;
				if (expr->expr_kind == EXPR_SLICE_TO_VEC_ARRAY)
				{
					PirVal ia = pir_to_addr(f, iv);
					src_p = pir_emit_load_scalar(f, ia.reg, type_voidptr, (size_t)f->ctx->ptr_align);
				}
				else
				{
					src_p = pir_to_addr(f, iv).reg;
				}
				int r = pir_emit_load_scalar(f, src_p, et, 1);
				if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
				return;
			}
			int dst = pir_alloca_type(f, et, 0);
			if (expr->expr_kind == EXPR_SLICE_TO_VEC_ARRAY)
			{
				PirVal ia = pir_to_addr(f, iv);
				int sp = pir_emit_load_scalar(f, ia.reg, type_voidptr, (size_t)f->ctx->ptr_align);
				pir_emit_memcpy(f, dst, sp, pir_type_size(et), 1);
			}
			else if (pir_type_is_native_vec(iv.type))
			{
				PirVal vr = pir_rvalue(f, iv);
				pir_emit_store_scalar(f, vr.reg, dst, vr.type, 1);
			}
			else
			{
				PirVal ia = pir_to_addr(f, iv);
				pir_emit_memcpy(f, dst, ia.reg, pir_type_size(et), 1);
			}
			if (out) *out = (PirVal){ .reg = dst, .type = et, .is_addr = true };
			return;
		}

		case EXPR_CAST:
		case EXPR_RECAST:
		case EXPR_EXT_TRUNC:
		case EXPR_INT_TO_FLOAT:
		case EXPR_FLOAT_TO_INT:
		case EXPR_INT_TO_PTR:
		case EXPR_PTR_TO_INT:
		case EXPR_INT_TO_BOOL:
		case EXPR_ADDR_CONVERSION:
		case EXPR_ENUM_FROM_ORD:
		{
			Expr *inner = (expr->expr_kind == EXPR_CAST) ? exprptr(expr->cast_expr.expr)
			            : (expr->expr_kind == EXPR_INT_TO_BOOL) ? expr->int_to_bool_expr.inner
			            : (expr->expr_kind == EXPR_EXT_TRUNC) ? expr->ext_trunc_expr.inner
			            : expr->inner_expr;
			PirVal iv = pir_val_void();
			pir_emit_expr(f, inner, &iv);
			if (!f->block_live) return;
			if (pir_type_is_zst(et)) { if (out) *out = pir_val_void(); return; }

			/* Element-wise vector cast when at least one side is a non-native aggregate vector */
			{
				Type *st = pir_valid_type(iv.type) ? pir_lower_type(iv.type) : NULL;
				bool dst_vec = pir_type_is_vec_or_arr(et) || pir_type_is_native_vec(et);
				bool src_vec = st && (pir_type_is_vec_or_arr(st) || pir_type_is_native_vec(st));
				if (expr->expr_kind != EXPR_RECAST && dst_vec && src_vec &&
				    (pir_type_is_aggregate(et) || pir_type_is_aggregate(st)) &&
				    et->array.len == st->array.len)
				{
					Type *se = pir_lower_type(st->array.base);
					Type *de = pir_lower_type(et->array.base);
					if (se != de)
					{
						size_t len = (size_t)et->array.len;
						size_t s_esz = pir_type_size(se);
						size_t d_esz = pir_type_size(de);
						bool src_nvec = pir_type_is_native_vec(st);
						bool dst_nvec = pir_type_is_native_vec(et);
						PirVal src_v = src_nvec ? pir_rvalue(f, iv) : pir_to_addr(f, iv);
						const char *svs = src_nvec ? pir_native_vec_str(st) : NULL;
						const char *dvs = dst_nvec ? pir_native_vec_str(et) : NULL;
						int dst_slot = dst_nvec ? 0 : pir_alloca_type(f, et, 0);
						int acc_vec  = dst_nvec ? pir_emit_zero_val(f, et) : 0;
						for (size_t i = 0; i < len; i++)
						{
							int lane_r = 0;
							if (src_nvec)
							{
								lane_r = pir_new_reg(f);
								pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %zu\n",
								               lane_r, svs, src_v.reg, i);
							}
							else
							{
								int sp = pir_emit_ptr_offset(f, src_v.reg, (int64_t)(i * s_esz));
								lane_r = pir_emit_load_scalar(f, sp, se, 0);
							}
							PirVal lv = { .reg = lane_r, .type = se, .is_addr = false };
							PirVal cv;
							if (de->type_kind == TYPE_BOOL && se->type_kind != TYPE_BOOL)
							{
								int b = pir_to_bool_i8(f, lv);
								if (expr->expr_kind == EXPR_INT_TO_BOOL && expr->int_to_bool_expr.negate)
								{
									int inv = pir_new_reg(f);
									pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.i8 %%v%d, 0\n", inv, b);
									b = inv;
								}
								cv = (PirVal){ .reg = b, .type = type_bool, .is_addr = false };
							}
							else
							{
								cv = pir_coerce_scalar(f, lv, de);
							}
							if (dst_nvec)
							{
								int next = pir_new_reg(f);
								pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s %%v%d, %%v%d, %zu\n",
								               next, dvs, acc_vec, cv.reg, i);
								acc_vec = next;
							}
							else
							{
								int dp = pir_emit_ptr_offset(f, dst_slot, (int64_t)(i * d_esz));
								pir_emit_store_scalar(f, cv.reg, dp, de, 0);
							}
						}
						if (out)
						{
							*out = dst_nvec
								? (PirVal){ .reg = acc_vec, .type = et, .is_addr = false }
								: (PirVal){ .reg = dst_slot, .type = et, .is_addr = true };
						}
						return;
					}
				}
			}

			if (pir_type_is_aggregate(et))
			{
				int slot = pir_alloca_type(f, et, 0);
				pir_store_value_to_slot(f, slot, et, iv);
				if (out) *out = (PirVal){ .reg = slot, .type = et, .is_addr = true };
				return;
			}
			if (expr->expr_kind == EXPR_INT_TO_BOOL)
			{
				int b = pir_to_bool_i8(f, iv);
				if (expr->int_to_bool_expr.negate)
				{
					int inv = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.i8 %%v%d, 0\n", inv, b);
					b = inv;
				}
				if (out) *out = (PirVal){ .reg = b, .type = type_bool, .is_addr = false };
				return;
			}
			if (expr->expr_kind == EXPR_RECAST && !pir_type_is_aggregate(iv.type))
			{
				/* Bitcast if equal width scalar/vector float <-> int or vector <-> scalar/vector */
				PirVal rv = pir_rvalue(f, iv);
				Type *st  = pir_lower_type(rv.type);
				if (pir_type_size(st) == pir_type_size(et) &&
				    (pir_type_is_native_vec(st) || pir_type_is_native_vec(et) ||
				     (pir_type_is_scalar_float(st) && pir_type_is_scalar_int(et)) ||
				     (pir_type_is_scalar_int(st) && pir_type_is_scalar_float(et))))
				{
					const char *st_s = pir_scalar_type_str(f->ctx, st);
					const char *et_s = pir_scalar_type_str(f->ctx, et);
					if (strcmp(st_s, et_s) == 0)
					{
						int r = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = copy.%s %%v%d\n", r, et_s, rv.reg);
						if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
						return;
					}
					int r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n", r, et_s, rv.reg);
					if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
					return;
				}
			}
			PirVal cv = pir_coerce_scalar(f, iv, et);
			if (out) *out = cv;
			return;
		}

		case EXPR_RVALUE:
		case EXPR_MAYBE_DEREF:
		{
			PirVal iv = pir_val_void();
			pir_emit_expr(f, expr->inner_expr, &iv);
			if (out) *out = pir_rvalue(f, iv);
			return;
		}

		case EXPR_DISCARD:
		{
			if (expr->inner_expr && pir_valid_type(expr->inner_expr->type) && type_is_optional(expr->inner_expr->type))
			{
				int l_done = pir_new_lbl(f);
				PirCatch old_c = f->active_catch;
				f->active_catch = (PirCatch){ .catch_lbl = l_done, .fault_slot = 0 };
				PirVal dummy = pir_val_void();
				pir_emit_expr(f, expr->inner_expr, &dummy);
				f->active_catch = old_c;
				if (f->block_live) pir_emit_jmp(f, l_done);
				pir_emit_label(f, l_done);
				pir_clear_current_fault(f);
			}
			else
			{
				pir_emit_ignored_expr(f, expr->inner_expr);
			}
			if (out) *out = pir_val_void();
			return;
		}

		case EXPR_NOP:
			if (out) *out = pir_val_void();
			return;

		case EXPR_LAMBDA:
		{
			Decl *fn = expr->lambda_expr;
			int r = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
			pir_emit_sym(&f->body_buf, pir_decl_sym(f->ctx, fn));
			pir_buf_append_char(&f->body_buf, '\n');
			if (out) *out = (PirVal){ .reg = r, .type = et, .is_addr = false };
			return;
		}

		/* =================================================================
		 * Optional / Fault Expressions: ~, ?, !, !!, try, catch, macro_block
		 * ================================================================= */

		case EXPR_OPTIONAL:
		{
			PirVal inner_v = pir_val_void();
			if (expr->inner_expr) pir_emit_expr(f, expr->inner_expr, &inner_v);
			if (!f->block_live) return;
			int freg = pir_coerce_scalar(f, inner_v, type_fault).reg;
			if (f->active_catch.catch_lbl != 0)
			{
				pir_emit_optional_jump(f, freg, true);
				if (out) *out = pir_val_void();
				return;
			}
			pir_store_current_fault(f, freg);
			if (f->macro_fault_slot != 0)
			{
				pir_emit_store_scalar(f, freg, f->macro_fault_slot, type_fault, (size_t)f->ctx->ptr_align);
			}
			if (out)
			{
				if (et->type_kind == TYPE_ANYFAULT || et == type_fault)
				{
					*out = (PirVal){ .reg = freg, .type = type_fault, .is_addr = false, .fault_reg = freg };
				}
				else if (pir_type_is_zst(et))
				{
					*out = (PirVal){ .reg = 0, .type = type_void, .is_addr = false, .fault_reg = freg };
				}
				else if (pir_type_is_aggregate(et))
				{
					int slot = pir_alloca_type(f, et, 0);
					pir_emit_zero_mem(f, slot, pir_type_size(et), pir_type_align(et));
					*out = (PirVal){ .reg = slot, .type = et, .is_addr = true, .fault_reg = freg };
				}
				else
				{
					int zr = pir_emit_zero_val(f, et);
					*out = (PirVal){ .reg = zr, .type = et, .is_addr = false, .fault_reg = freg };
				}
			}
			return;
		}

		case EXPR_FORCE_UNWRAP:
		{
			int l_trap = pir_new_lbl(f);
			PirCatch old_c = f->active_catch;
			f->active_catch = (PirCatch){ .catch_lbl = l_trap, .fault_slot = 0 };

			PirVal iv = pir_val_void();
			if (expr->inner_expr) pir_emit_expr(f, expr->inner_expr, &iv);
			if (f->block_live)
			{
				int cf = pir_load_val_fault(f, iv);
				if (cf != 0) pir_emit_optional_jump(f, cf, false);
			}
			f->active_catch = old_c;

			bool ok_live = f->block_live;
			int l_ok     = ok_live ? pir_new_lbl(f) : 0;
			if (ok_live) pir_emit_jmp(f, l_ok);

			pir_emit_label(f, l_trap);
			pir_buf_append(&f->body_buf, "    trap\n");
			f->block_live = false;

			if (ok_live)
			{
				pir_emit_label(f, l_ok);
				iv.fault_reg     = 0;
				iv.fault_is_addr = false;
				if (out) *out = iv;
			}
			return;
		}

		case EXPR_RETHROW:
		{
			int err_slot = pir_alloca_type(f, type_fault, (size_t)f->ctx->ptr_align);
			int l_err    = pir_new_lbl(f);
			PirCatch old_c = f->active_catch;
			f->active_catch = (PirCatch){ .catch_lbl = l_err, .fault_slot = err_slot };

			PirVal iv = pir_val_void();
			if (expr->rethrow_expr.inner) pir_emit_expr(f, expr->rethrow_expr.inner, &iv);
			if (f->block_live)
			{
				int cf = pir_load_val_fault(f, iv);
				if (cf != 0) pir_emit_optional_jump(f, cf, false);
			}
			f->active_catch = old_c;

			bool ok_live = f->block_live;
			int l_ok     = ok_live ? pir_new_lbl(f) : 0;
			if (ok_live) pir_emit_jmp(f, l_ok);

			pir_emit_label(f, l_err);
			int cf = pir_emit_load_scalar(f, err_slot, type_fault, (size_t)f->ctx->ptr_align);
			pir_store_current_fault(f, cf);
			if (expr->rethrow_expr.cleanup)
			{
				pir_emit_stmt_chain(f, expr->rethrow_expr.cleanup);
				if (f->block_live) pir_store_current_fault(f, cf);
			}
			pir_emit_check_fault_and_return(f, expr);

			if (ok_live)
			{
				pir_emit_label(f, l_ok);
				iv.fault_reg     = 0;
				iv.fault_is_addr = false;
				if (out) *out = iv;
			}
			return;
		}

		case EXPR_TRY:
		{
			if (!expr->try_expr.optional)
			{
				Decl *td = expr->try_expr.decl ? pir_decl_unwrap(expr->try_expr.decl) : NULL;
				int fptr = 0;
				if (td && IS_OPTIONAL(td))
				{
					if (pir_is_file_global(td))
					{
						fptr = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = addr ", fptr);
						pir_emit_sym(&f->body_buf, pir_fault_slot_sym(pir_decl_sym(f->ctx, td)));
						pir_buf_append_char(&f->body_buf, '\n');
					}
					else
					{
						PirLocalInfo *li = pir_get_or_create_local(f, td);
						if (li && li->static_global_name)
						{
							fptr = pir_new_reg(f);
							pir_buf_printf(&f->body_buf, "    %%v%d = addr ", fptr);
							pir_emit_sym(&f->body_buf, pir_fault_slot_sym(li->static_global_name));
							pir_buf_append_char(&f->body_buf, '\n');
						}
						else if (li)
						{
							fptr = li->fault_slot_reg;
						}
					}
				}
				int res = pir_new_reg(f);
				if (fptr != 0)
				{
					int fv = pir_emit_load_scalar(f, fptr, type_fault, (size_t)f->ctx->ptr_align);
					pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.ptr %%v%d, null\n", res, fv);
				}
				else
				{
					pir_buf_printf(&f->body_buf, "    %%v%d = const.i8 1\n", res);
				}
				if (out) *out = (PirVal){ .reg = res, .type = type_bool, .is_addr = false };
				return;
			}

			int ok_slot = pir_alloca_type(f, type_bool, 1);
			int l_fail  = pir_new_lbl(f);
			int l_done  = pir_new_lbl(f);
			PirCatch old_c = f->active_catch;
			f->active_catch = (PirCatch){ .catch_lbl = l_fail, .fault_slot = 0 };

			PirVal ov = pir_val_void();
			pir_emit_expr(f, expr->try_expr.optional, &ov);
			if (f->block_live)
			{
				int cf = pir_load_val_fault(f, ov);
				if (cf != 0) pir_emit_optional_jump(f, cf, false);
			}
			f->active_catch = old_c;

			if (f->block_live)
			{
				if (expr->try_expr.assign_existing && expr->try_expr.lhs)
				{
					pir_emit_lvalue_assign(f, expr->try_expr.lhs, NULL, ov, BINARYOP_ASSIGN, NULL);
				}
				else if (expr->try_expr.decl)
				{
					PirLocalInfo *li = pir_get_or_create_local(f, expr->try_expr.decl);
					pir_store_value_to_slot(f, li->slot_reg, li->type, ov);
				}
				pir_buf_printf(&f->body_buf, "    store.i8 1, %%v%d, align 1\n", ok_slot);
				pir_emit_jmp(f, l_done);
			}

			pir_emit_label(f, l_fail);
			pir_buf_printf(&f->body_buf, "    store.i8 0, %%v%d, align 1\n", ok_slot);
			pir_emit_jmp(f, l_done);

			pir_emit_label(f, l_done);
			pir_clear_current_fault(f);
			int ok = pir_emit_load_scalar(f, ok_slot, type_bool, 1);
			if (out) *out = (PirVal){ .reg = ok, .type = type_bool, .is_addr = false };
			return;
		}

		case EXPR_CATCH:
		{
			int err_slot = 0;
			if (expr->catch_expr.decl)
			{
				PirLocalInfo *li = pir_get_or_create_local(f, expr->catch_expr.decl);
				err_slot = li->slot_reg;
			}
			else
			{
				err_slot = pir_alloca_type(f, type_fault, (size_t)f->ctx->ptr_align);
			}
			int l_catch = pir_new_lbl(f);
			PirCatch old_c = f->active_catch;
			f->active_catch = (PirCatch){ .catch_lbl = l_catch, .fault_slot = err_slot };

			FOREACH(Expr *, e, expr->catch_expr.exprs)
			{
				if (!f->block_live) break;
				PirVal ev = pir_val_void();
				pir_emit_expr(f, e, &ev);
				if (f->block_live)
				{
					int cf = pir_load_val_fault(f, ev);
					if (cf != 0) pir_emit_optional_jump(f, cf, false);
				}
			}
			f->active_catch = old_c;

			if (f->block_live)
			{
				pir_buf_printf(&f->body_buf, "    store.ptr null, %%v%d, align %d\n", err_slot, f->ctx->ptr_align);
				pir_emit_jmp(f, l_catch);
			}
			pir_emit_label(f, l_catch);
			pir_clear_current_fault(f);
			int freg = pir_emit_load_scalar(f, err_slot, type_fault, (size_t)f->ctx->ptr_align);
			if (out) *out = (PirVal){ .reg = freg, .type = type_fault, .is_addr = false };
			return;
		}

		case EXPR_TRY_UNWRAP_CHAIN:
		{
			int res_slot = pir_alloca_type(f, type_bool, 1);
			pir_buf_printf(&f->body_buf, "    store.i8 1, %%v%d, align 1\n", res_slot);
			int l_fail = pir_new_lbl(f), l_done = pir_new_lbl(f);

			PirCatch old_c = f->active_catch;
			f->active_catch = (PirCatch){ .catch_lbl = l_fail, .fault_slot = 0 };

			FOREACH(Expr *, e, expr->try_unwrap_chain_expr)
			{
				if (!f->block_live) break;
				PirVal ev = pir_val_void();
				pir_emit_expr(f, e, &ev);
				if (!f->block_live) break;
				int cf = pir_load_val_fault(f, ev);
				if (cf != 0) pir_emit_optional_jump(f, cf, false);
				if (!f->block_live) break;
				if (ev.type && ev.type->type_kind == TYPE_BOOL && ev.reg != 0)
				{
					int b  = pir_to_bool_i8(f, ev);
					int nb = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.i8 %%v%d, 0\n", nb, b);
					int l_next = pir_new_lbl(f);
					pir_emit_br(f, nb, l_fail, l_next);
					pir_emit_label(f, l_next);
				}
			}
			f->active_catch = old_c;
			if (f->block_live) pir_emit_jmp(f, l_done);

			pir_emit_label(f, l_fail);
			pir_buf_printf(&f->body_buf, "    store.i8 0, %%v%d, align 1\n", res_slot);
			pir_emit_jmp(f, l_done);

			pir_emit_label(f, l_done);
			pir_clear_current_fault(f);
			int fin = pir_emit_load_scalar(f, res_slot, type_bool, 1);
			if (out) *out = (PirVal){ .reg = fin, .type = type_bool, .is_addr = false };
			return;
		}

		case EXPR_LAST_FAULT:
		{
			int cf = pir_load_current_fault(f);
			if (out) *out = (PirVal){ .reg = cf, .type = type_fault, .is_addr = false };
			return;
		}

		case EXPR_RETVAL:
			if (out) *out = f->retval;
			return;

		case EXPR_MACRO_BLOCK:
		{
			bool is_opt   = expr->type && type_is_optional(expr->type);
			int ret_slot  = pir_type_is_zst(et) ? 0 : pir_alloca_type(f, et, 0);
			int flt_slot  = is_opt ? pir_alloca_type(f, type_fault, (size_t)f->ctx->ptr_align) : 0;
			if (ret_slot) pir_emit_zero_mem(f, ret_slot, pir_type_size(et), pir_type_align(et));
			if (flt_slot) pir_buf_printf(&f->body_buf, "    store.ptr null, %%v%d, align %d\n", flt_slot, f->ctx->ptr_align);

			int old_ret   = f->macro_ret_slot;
			int old_flt   = f->macro_fault_slot;
			Type *old_ty  = f->macro_ret_type;
			int old_exit  = f->macro_exit_lbl;
			PirCatch old_c = f->active_catch;
			int exit_lbl  = pir_new_lbl(f);

			f->macro_ret_slot   = ret_slot;
			f->macro_fault_slot = flt_slot;
			f->macro_ret_type   = et;
			f->macro_exit_lbl   = exit_lbl;

			BlockExit b_exit = {
				.block_return_out    = (void *)(uintptr_t)ret_slot,
				.block_return_exit   = (void *)(uintptr_t)exit_lbl,
				.block_error_var     = (void *)(uintptr_t)flt_slot,
				.block_optional_exit = (void *)et,
			};
			BlockExit *old_block_exit = expr->macro_block.block_exit ? *expr->macro_block.block_exit : NULL;
			if (expr->macro_block.block_exit) *expr->macro_block.block_exit = &b_exit;

			/* Evaluate macro arguments under macro's optional exit catch (if optional) or outer catch */
			if (is_opt && flt_slot != 0)
			{
				f->active_catch = (PirCatch){ .catch_lbl = exit_lbl, .fault_slot = flt_slot };
			}
			FOREACH(Decl *, param, expr->macro_block.arguments)
			{
				if (!param || !f->block_live) continue;
				if (param->decl_kind == DECL_DECLARRAY)
				{
					FOREACH(Decl *, d, param->decls)
					{
						emit_macro_param_decl(f, d);
					}
					continue;
				}
				emit_macro_param_decl(f, param);
			}

			/* Clear active_catch for macro body statements (exits occur via AST_BLOCK_EXIT_STMT / EXPR_RETHROW) */
			f->active_catch = (PirCatch){0, 0};
			if (f->block_live) pir_emit_stmt_chain(f, expr->macro_block.first_stmt);
			pir_emit_label(f, exit_lbl);

			if (expr->macro_block.block_exit) *expr->macro_block.block_exit = old_block_exit;
			f->macro_ret_slot   = old_ret;
			f->macro_fault_slot = old_flt;
			f->macro_ret_type   = old_ty;
			f->macro_exit_lbl   = old_exit;
			f->active_catch     = old_c;

			int out_fault_slot = flt_slot;
			if (flt_slot != 0 && f->block_live)
			{
				int cf = pir_emit_load_scalar(f, flt_slot, type_fault, (size_t)f->ctx->ptr_align);
				if (f->active_catch.catch_lbl != 0)
				{
					pir_emit_optional_jump(f, cf, false);
					if (!f->block_live) return;
					out_fault_slot = 0;
				}
				else
				{
					pir_store_current_fault(f, cf);
				}
			}

			if (out)
			{
				if (!ret_slot)
				{
					*out = (PirVal){ .reg = 0, .type = type_void, .is_addr = false, .fault_reg = out_fault_slot, .fault_is_addr = (out_fault_slot != 0) };
				}
				else
				{
					PirVal v = { .reg = ret_slot, .type = et, .is_addr = true, .fault_reg = out_fault_slot, .fault_is_addr = (out_fault_slot != 0) };
					*out = pir_type_is_aggregate(et) ? v : pir_rvalue(f, v);
				}
			}
			return;
		}

		case EXPR_MACRO_BODY_EXPANSION:
		{
			Decl **decls = expr->body_expansion_expr.declarations;
			Expr **vals  = expr->body_expansion_expr.values;
			int cnt      = vec_size(decls);
			for (int i = 0; i < cnt; i++)
			{
				Decl *d = decls[i];
				Expr *ve = (i < vec_size(vals)) ? vals[i] : NULL;
				if (!d || !ve) continue;
				PirVal v = pir_val_void();
				pir_emit_expr(f, ve, &v);
				if (!f->block_live) return;
				if ((!d->type || d->type->type_kind == TYPE_VOID) && pir_valid_type(v.type) && v.type->type_kind != TYPE_VOID)
				{
					d->type = v.type;
				}
				PirLocalInfo *li = pir_get_or_create_local(f, d);
				pir_store_value_to_slot(f, li->slot_reg, li->type, v);
				if (li->fault_slot_reg)
				{
					int fg = pir_load_val_fault(f, v);
					if (fg == 0 && type_is_optional(ve->type)) fg = pir_load_current_fault(f);
					if (fg != 0) pir_emit_store_scalar(f, fg, li->fault_slot_reg, type_fault, (size_t)f->ctx->ptr_align);
					else pir_buf_printf(&f->body_buf, "    store.ptr null, %%v%d, align %d\n", li->fault_slot_reg, f->ctx->ptr_align);
				}
			}
			if (expr->body_expansion_expr.first_stmt)
			{
				pir_emit_stmt(f, astptr(expr->body_expansion_expr.first_stmt));
			}
			if (out) *out = pir_val_void();
			return;
		}

		case EXPR_TEST_HOOK:
		case EXPR_BENCHMARK_HOOK:
			if (out) *out = pir_val_void();
			return;

		default:
		{
			if (out)
			{
				if (pir_type_is_zst(et)) *out = pir_val_void();
				else if (pir_type_is_aggregate(et))
				{
					int slot = pir_alloca_type(f, et, 0);
					pir_emit_zero_mem(f, slot, pir_type_size(et), pir_type_align(et));
					*out = (PirVal){ .reg = slot, .type = et, .is_addr = true };
				}
				else
				{
					int r = pir_emit_zero_val(f, et);
					*out = (PirVal){ .reg = r, .type = et, .is_addr = false };
				}
			}
			return;
		}
	}
}

void pir_emit_ignored_expr(PirFunc *f, Expr *expr)
{
	if (!expr || !f->block_live) return;
	bool is_opt = pir_valid_type(expr->type) && type_is_optional(expr->type);
	if (is_opt && f->active_catch.catch_lbl == 0)
	{
		int l_done = pir_new_lbl(f);
		PirCatch old_c = f->active_catch;
		f->active_catch = (PirCatch){ .catch_lbl = l_done, .fault_slot = 0 };
		PirVal dummy = pir_val_void();
		pir_emit_expr(f, expr, &dummy);
		f->active_catch = old_c;
		if (f->block_live) pir_emit_jmp(f, l_done);
		pir_emit_label(f, l_done);
		pir_clear_current_fault(f);
		return;
	}
	PirVal dummy = pir_val_void();
	pir_emit_expr(f, expr, &dummy);
	if (f->block_live && is_opt)
	{
		pir_clear_current_fault(f);
	}
}
