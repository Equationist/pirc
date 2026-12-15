/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "pir_internal.h"

/* =========================================================================
 * SSA & Memory Emission Helpers
 * ========================================================================= */

int pir_new_reg(PirFunc *f)
{
	return ++f->next_reg;
}

int pir_new_lbl(PirFunc *f)
{
	return ++f->next_lbl;
}

void pir_emit_label(PirFunc *f, int lbl)
{
	if (!lbl) return;
	if (f->block_live)
	{
		pir_buf_printf(&f->body_buf, "    jmp L%d\n", lbl);
	}
	pir_buf_printf(&f->body_buf, "L%d:\n", lbl);
	f->block_live = true;
}

void pir_emit_jmp(PirFunc *f, int lbl)
{
	if (!f->block_live || !lbl) return;
	pir_buf_printf(&f->body_buf, "    jmp L%d\n", lbl);
	f->block_live = false;
}

void pir_emit_br(PirFunc *f, int cond_reg, int true_lbl, int false_lbl)
{
	if (!f->block_live) return;
	pir_buf_printf(&f->body_buf, "    br %%v%d, L%d, L%d\n", cond_reg, true_lbl, false_lbl);
	f->block_live = false;
}

int pir_alloca_bytes(PirFunc *f, size_t bytes, size_t align)
{
	if (align == 0) align = 1;
	int r = pir_new_reg(f);
	pir_buf_printf(&f->alloca_buf, "    %%v%d = alloca.ptr %zu, align %zu\n", r, bytes, align);
	return r;
}

int pir_alloca_type(PirFunc *f, Type *t, size_t align_override)
{
	t = pir_lower_type(t);
	size_t align = align_override ? align_override : pir_type_align(t);
	if (align == 0) align = 1;
	if (pir_type_is_zst(t))
	{
		return pir_alloca_bytes(f, 0, align);
	}
	int r = pir_new_reg(f);
	if (pir_type_is_aggregate(t))
	{
		const char *aname = pir_agg_type_name(f->ctx, t);
		pir_buf_printf(&f->alloca_buf, "    %%v%d = alloca @%s, align %zu\n", r, aname, align);
	}
	else
	{
		pir_buf_printf(&f->alloca_buf, "    %%v%d = alloca %s, align %zu\n",
		               r, pir_scalar_type_str(f->ctx, t), align);
	}
	return r;
}

void pir_emit_zero_mem(PirFunc *f, int ptr_reg, size_t bytes, size_t align)
{
	if (!f->block_live || bytes == 0) return;
	if (align == 0) align = 1;
	pir_buf_printf(&f->body_buf, "    memset %%v%d, 0, %zu, align %zu\n", ptr_reg, bytes, align);
}

void pir_emit_memcpy(PirFunc *f, int dst_reg, int src_reg, size_t bytes, size_t align)
{
	if (!f->block_live || bytes == 0) return;
	if (align == 0) align = 1;
	pir_buf_printf(&f->body_buf, "    memcpy %%v%d, %%v%d, %zu, align %zu\n", dst_reg, src_reg, bytes, align);
}

void pir_emit_memmove(PirFunc *f, int dst_reg, int src_reg, size_t bytes, size_t align)
{
	if (!f->block_live || bytes == 0 || dst_reg == src_reg) return;
	if (align == 0) align = 1;
	pir_buf_printf(&f->body_buf, "    memmove %%v%d, %%v%d, %zu, align %zu\n", dst_reg, src_reg, bytes, align);
}

void pir_free_locals(HTable *locals)
{
	if (!locals || !locals->entries) return;
	for (uint32_t i = 0; i <= locals->mask; i++)
	{
		for (HTEntry *e = locals->entries[i]; e; e = e->next)
		{
			free(e->value);
		}
	}
	locals->entries = NULL;
	locals->mask = 0;
}

int pir_emit_ptr_offset(PirFunc *f, int base_reg, int64_t byte_offset)
{
	if (byte_offset == 0) return base_reg;
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = ptr_add.%s %%v%d, %" PRId64 "\n",
	               r, f->ctx->iptr_ty, base_reg, byte_offset);
	return r;
}

int pir_emit_ptr_add_reg(PirFunc *f, int base_reg, int byte_off_reg)
{
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = ptr_add.%s %%v%d, %%v%d\n",
	               r, f->ctx->iptr_ty, base_reg, byte_off_reg);
	return r;
}

int pir_emit_load_scalar(PirFunc *f, int ptr_reg, Type *t, size_t align_override)
{
	t = pir_lower_type(t);
	size_t align = align_override ? align_override : pir_type_align(t);
	if (align == 0) align = 1;
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %zu\n",
	               r, pir_scalar_type_str(f->ctx, t), ptr_reg, align);
	return r;
}

void pir_emit_store_scalar(PirFunc *f, int val_reg, int ptr_reg, Type *t, size_t align_override)
{
	if (!f->block_live) return;
	t = pir_lower_type(t);
	size_t align = align_override ? align_override : pir_type_align(t);
	if (align == 0) align = 1;
	pir_buf_printf(&f->body_buf, "    store.%s %%v%d, %%v%d, align %zu\n",
	               pir_scalar_type_str(f->ctx, t), val_reg, ptr_reg, align);
}

int pir_emit_zero_val(PirFunc *f, Type *t)
{
	t = pir_lower_type(t);
	int r = pir_new_reg(f);
	if (pir_type_is_native_vec(t))
	{
		Type *et = pir_lower_type(t->array.base);
		pir_buf_printf(&f->body_buf, "    %%v%d = splat.%s %s\n",
		               r, pir_native_vec_str(t), pir_zero_scalar_lit(f->ctx, et));
	}
	else
	{
		pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %s\n",
		               r, pir_scalar_type_str(f->ctx, t), pir_zero_scalar_lit(f->ctx, t));
	}
	return r;
}

/* =========================================================================
 * Current Fault TLS Access
 * ========================================================================= */

int pir_load_current_fault(PirFunc *f)
{
	int p = pir_new_reg(f);
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = addr @__c3_current_fault\n", p);
	pir_buf_printf(&f->body_buf, "    %%v%d = load.ptr %%v%d, align %d\n", r, p, f->ctx->ptr_align);
	return r;
}

void pir_store_current_fault(PirFunc *f, int fault_reg)
{
	if (!f->block_live) return;
	int p = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = addr @__c3_current_fault\n", p);
	pir_buf_printf(&f->body_buf, "    store.ptr %%v%d, %%v%d, align %d\n", fault_reg, p, f->ctx->ptr_align);
}

void pir_clear_current_fault(PirFunc *f)
{
	if (!f->block_live) return;
	int p = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = addr @__c3_current_fault\n", p);
	pir_buf_printf(&f->body_buf, "    store.ptr null, %%v%d, align %d\n", p, f->ctx->ptr_align);
}

static int load_val_fault(PirFunc *f, PirVal v)
{
	if (v.fault_reg == 0) return 0;
	if (v.fault_is_addr)
	{
		return pir_emit_load_scalar(f, v.fault_reg, type_fault, (size_t)f->ctx->ptr_align);
	}
	return v.fault_reg;
}

/* =========================================================================
 * Value Materialization, Coercion & Assignment
 * ========================================================================= */

PirVal pir_rvalue(PirFunc *f, PirVal v)
{
	if (v.reg == 0 || !v.is_addr) return v;
	Type *t = pir_lower_type(v.type);
	if (pir_type_is_zst(t) || pir_type_is_aggregate(t))
	{
		/* Aggregates always stay as memory pointers in PIR */
		return v;
	}
	int loaded = pir_emit_load_scalar(f, v.reg, t, 0);
	v.reg     = loaded;
	v.is_addr = false;
	return v;
}

PirVal pir_to_addr(PirFunc *f, PirVal v)
{
	if (v.reg != 0 && v.is_addr) return v;
	Type *t = pir_lower_type(v.type);
	if (pir_type_is_zst(t)) t = type_int;
	int slot = pir_alloca_type(f, t, 0);
	if (v.reg != 0)
	{
		pir_store_value_to_slot(f, slot, t, v);
	}
	else
	{
		pir_emit_zero_mem(f, slot, pir_type_size(t), pir_type_align(t));
	}
	v.reg     = slot;
	v.is_addr = true;
	v.type    = t;
	return v;
}

int pir_to_bool_i8(PirFunc *f, PirVal v)
{
	if (v.reg == 0)
	{
		int r = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = const.i8 0\n", r);
		return r;
	}
	Type *t = pir_lower_type(v.type);
	if (t->type_kind == TYPE_SLICE)
	{
		PirVal a = pir_to_addr(f, v);
		int lp   = pir_emit_ptr_offset(f, a.reg, f->ctx->ptr_bytes);
		int len  = pir_new_reg(f);
		int res  = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n",
		               len, f->ctx->iptr_ty, lp, f->ctx->ptr_align);
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, 0\n",
		               res, f->ctx->iptr_ty, len);
		return res;
	}
	if (pir_type_is_any(t))
	{
		PirVal a = pir_to_addr(f, v);
		int p    = pir_emit_load_scalar(f, a.reg, type_voidptr, (size_t)f->ctx->ptr_align);
		int res  = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.ptr %%v%d, null\n", res, p);
		return res;
	}
	v = pir_rvalue(f, v);
	if (t->type_kind == TYPE_BOOL)
	{
		int res = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.i8 %%v%d, 0\n", res, v.reg);
		return res;
	}
	if (pir_type_is_ptr_like(t))
	{
		int res = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.ptr %%v%d, null\n", res, v.reg);
		return res;
	}
	if (pir_type_is_scalar_float(t))
	{
		if (t->type_kind == TYPE_BF16)
		{
			PirVal fv = pir_coerce_scalar(f, v, type_float);
			int res = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = fcmp_une.f32 %%v%d, f32:0x00000000\n", res, fv.reg);
			return res;
		}
		if (t->type_kind == TYPE_F128)
		{
			int sh = pir_new_reg(f), res = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = shl.i128 %%v%d, 1\n", sh, v.reg);
			pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.i128 %%v%d, 0\n", res, sh);
			return res;
		}
		int res = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = fcmp_une.%s %%v%d, %s\n",
		               res, pir_scalar_type_str(f->ctx, t), v.reg, pir_zero_scalar_lit(f->ctx, t));
		return res;
	}
	if (pir_type_is_scalar_int(t))
	{
		int res = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, 0\n",
		               res, pir_scalar_type_str(f->ctx, t), v.reg);
		return res;
	}
	int res = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = const.i8 1\n", res);
	return res;
}

static int bf16_to_f32_reg(PirFunc *f, int bf_reg)
{
	int z = pir_new_reg(f), sh = pir_new_reg(f), r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = zext.i32 %%v%d\n", z, bf_reg);
	pir_buf_printf(&f->body_buf, "    %%v%d = shl.i32 %%v%d, 16\n", sh, z);
	pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.f32 %%v%d\n", r, sh);
	return r;
}

static int f32_to_bf16_reg(PirFunc *f, int f32_reg)
{
	int bits = pir_new_reg(f), absb = pir_new_reg(f), is_nan = pir_new_reg(f);
	int top = pir_new_reg(f), lsb = pir_new_reg(f), bias = pir_new_reg(f);
	int rnd = pir_new_reg(f), rnd_top = pir_new_reg(f), nan_top = pir_new_reg(f);
	int sel = pir_new_reg(f), res = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.i32 %%v%d\n", bits, f32_reg);
	pir_buf_printf(&f->body_buf, "    %%v%d = and.i32 %%v%d, 2147483647\n", absb, bits);
	pir_buf_printf(&f->body_buf, "    %%v%d = cmp_gt_u.i32 %%v%d, 2139095040\n", is_nan, absb);
	pir_buf_printf(&f->body_buf, "    %%v%d = shr.i32 %%v%d, 16\n", top, bits);
	pir_buf_printf(&f->body_buf, "    %%v%d = and.i32 %%v%d, 1\n", lsb, top);
	pir_buf_printf(&f->body_buf, "    %%v%d = add.i32 %%v%d, 32767\n", bias, lsb);
	pir_buf_printf(&f->body_buf, "    %%v%d = add.i32 %%v%d, %%v%d\n", rnd, bits, bias);
	pir_buf_printf(&f->body_buf, "    %%v%d = shr.i32 %%v%d, 16\n", rnd_top, rnd);
	pir_buf_printf(&f->body_buf, "    %%v%d = or.i32 %%v%d, 64\n", nan_top, top);
	pir_buf_printf(&f->body_buf, "    %%v%d = select.i32 %%v%d, %%v%d, %%v%d\n", sel, is_nan, nan_top, rnd_top);
	pir_buf_printf(&f->body_buf, "    %%v%d = trunc.i16 %%v%d\n", res, sel);
	return res;
}

static int f64_to_f128_reg(PirFunc *f, int f64_reg)
{
	int x = pir_new_reg(f), sign = pir_new_reg(f), exp_s = pir_new_reg(f), exp = pir_new_reg(f);
	int frac = pir_new_reg(f), is_z = pir_new_reg(f), is_inf = pir_new_reg(f);
	int frac_nz = pir_new_reg(f), is_sub = pir_new_reg(f);
	int lz = pir_new_reg(f), sub_shift = pir_new_reg(f), shifted_f = pir_new_reg(f);
	int sub_frac = pir_new_reg(f), c15372 = pir_new_reg(f), sub_qexp = pir_new_reg(f);
	int qexp_z = pir_new_reg(f), nexp = pir_new_reg(f), qe1 = pir_new_reg(f), qexp = pir_new_reg(f);
	int final_frac = pir_new_reg(f);
	int s_sh = pir_new_reg(f), e_sh = pir_new_reg(f), f_hi = pir_new_reg(f);
	int hi1 = pir_new_reg(f), hi = pir_new_reg(f), f_lo = pir_new_reg(f), lo = pir_new_reg(f);
	int hi128 = pir_new_reg(f), hi_sh = pir_new_reg(f), lo128 = pir_new_reg(f), res = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.i64 %%v%d\n", x, f64_reg);
	pir_buf_printf(&f->body_buf, "    %%v%d = shr.i64 %%v%d, 63\n", sign, x);
	pir_buf_printf(&f->body_buf, "    %%v%d = shr.i64 %%v%d, 52\n", exp_s, x);
	pir_buf_printf(&f->body_buf, "    %%v%d = and.i64 %%v%d, 2047\n", exp, exp_s);
	pir_buf_printf(&f->body_buf, "    %%v%d = and.i64 %%v%d, 4503599627370495\n", frac, x);
	pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.i64 %%v%d, 0\n", is_z, exp);
	pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.i64 %%v%d, 2047\n", is_inf, exp);
	/* Normalize subnormal f64 (exp == 0 && frac != 0) into normal f128 */
	pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.i64 %%v%d, 0\n", frac_nz, frac);
	pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", is_sub, is_z, frac_nz);
	pir_buf_printf(&f->body_buf, "    %%v%d = clz.i64 %%v%d\n", lz, frac);
	pir_buf_printf(&f->body_buf, "    %%v%d = sub.i64 %%v%d, 11\n", sub_shift, lz);
	pir_buf_printf(&f->body_buf, "    %%v%d = shl.i64 %%v%d, %%v%d\n", shifted_f, frac, sub_shift);
	pir_buf_printf(&f->body_buf, "    %%v%d = and.i64 %%v%d, 4503599627370495\n", sub_frac, shifted_f);
	pir_buf_printf(&f->body_buf, "    %%v%d = const.i64 15372\n", c15372);
	pir_buf_printf(&f->body_buf, "    %%v%d = sub.i64 %%v%d, %%v%d\n", sub_qexp, c15372, lz);
	pir_buf_printf(&f->body_buf, "    %%v%d = select.i64 %%v%d, %%v%d, 0\n", qexp_z, is_sub, sub_qexp);
	pir_buf_printf(&f->body_buf, "    %%v%d = add.i64 %%v%d, 15360\n", nexp, exp);
	pir_buf_printf(&f->body_buf, "    %%v%d = select.i64 %%v%d, 32767, %%v%d\n", qe1, is_inf, nexp);
	pir_buf_printf(&f->body_buf, "    %%v%d = select.i64 %%v%d, %%v%d, %%v%d\n", qexp, is_z, qexp_z, qe1);
	pir_buf_printf(&f->body_buf, "    %%v%d = select.i64 %%v%d, %%v%d, %%v%d\n", final_frac, is_sub, sub_frac, frac);
	pir_buf_printf(&f->body_buf, "    %%v%d = shl.i64 %%v%d, 63\n", s_sh, sign);
	pir_buf_printf(&f->body_buf, "    %%v%d = shl.i64 %%v%d, 48\n", e_sh, qexp);
	pir_buf_printf(&f->body_buf, "    %%v%d = shr.i64 %%v%d, 4\n", f_hi, final_frac);
	pir_buf_printf(&f->body_buf, "    %%v%d = or.i64 %%v%d, %%v%d\n", hi1, s_sh, e_sh);
	pir_buf_printf(&f->body_buf, "    %%v%d = or.i64 %%v%d, %%v%d\n", hi, hi1, f_hi);
	pir_buf_printf(&f->body_buf, "    %%v%d = and.i64 %%v%d, 15\n", f_lo, final_frac);
	pir_buf_printf(&f->body_buf, "    %%v%d = shl.i64 %%v%d, 60\n", lo, f_lo);
	pir_buf_printf(&f->body_buf, "    %%v%d = zext.i128 %%v%d\n", hi128, hi);
	pir_buf_printf(&f->body_buf, "    %%v%d = shl.i128 %%v%d, 64\n", hi_sh, hi128);
	pir_buf_printf(&f->body_buf, "    %%v%d = zext.i128 %%v%d\n", lo128, lo);
	pir_buf_printf(&f->body_buf, "    %%v%d = or.i128 %%v%d, %%v%d\n", res, hi_sh, lo128);
	return res;
}

static int f128_to_f64_reg(PirFunc *f, int f128_reg)
{
	int hi128 = pir_new_reg(f), hi = pir_new_reg(f), lo = pir_new_reg(f);
	int sign = pir_new_reg(f), qexp_s = pir_new_reg(f), qexp = pir_new_reg(f);
	int fhi_m = pir_new_reg(f), fhi_s = pir_new_reg(f), flo_s = pir_new_reg(f), frac = pir_new_reg(f);
	int is_z = pir_new_reg(f), is_inf = pir_new_reg(f), nexp = pir_new_reg(f);
	int is_qmax = pir_new_reg(f), any_f_or = pir_new_reg(f), any_f = pir_new_reg(f);
	int is_nan = pir_new_reg(f), not_nan = pir_new_reg(f), is_ovf_or_inf = pir_new_reg(f);
	int nan_frac = pir_new_reg(f), df1 = pir_new_reg(f), df2 = pir_new_reg(f);
	int de1 = pir_new_reg(f), dexp = pir_new_reg(f), dfrac = pir_new_reg(f);
	int s_sh = pir_new_reg(f), e_sh = pir_new_reg(f), b1 = pir_new_reg(f), bits = pir_new_reg(f), res = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = shr.i128 %%v%d, 64\n", hi128, f128_reg);
	pir_buf_printf(&f->body_buf, "    %%v%d = trunc.i64 %%v%d\n", hi, hi128);
	pir_buf_printf(&f->body_buf, "    %%v%d = trunc.i64 %%v%d\n", lo, f128_reg);
	pir_buf_printf(&f->body_buf, "    %%v%d = shr.i64 %%v%d, 63\n", sign, hi);
	pir_buf_printf(&f->body_buf, "    %%v%d = shr.i64 %%v%d, 48\n", qexp_s, hi);
	pir_buf_printf(&f->body_buf, "    %%v%d = and.i64 %%v%d, 32767\n", qexp, qexp_s);
	pir_buf_printf(&f->body_buf, "    %%v%d = and.i64 %%v%d, 281474976710655\n", fhi_m, hi);
	pir_buf_printf(&f->body_buf, "    %%v%d = shl.i64 %%v%d, 4\n", fhi_s, fhi_m);
	pir_buf_printf(&f->body_buf, "    %%v%d = shr.i64 %%v%d, 60\n", flo_s, lo);
	pir_buf_printf(&f->body_buf, "    %%v%d = or.i64 %%v%d, %%v%d\n", frac, fhi_s, flo_s);
	pir_buf_printf(&f->body_buf, "    %%v%d = cmp_le_u.i64 %%v%d, 15360\n", is_z, qexp);
	pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ge_u.i64 %%v%d, 17407\n", is_inf, qexp);
	pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.i64 %%v%d, 32767\n", is_qmax, qexp);
	pir_buf_printf(&f->body_buf, "    %%v%d = or.i64 %%v%d, %%v%d\n", any_f_or, fhi_m, lo);
	pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.i64 %%v%d, 0\n", any_f, any_f_or);
	pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", is_nan, is_qmax, any_f);
	pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.i8 %%v%d, 0\n", not_nan, is_nan);
	pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", is_ovf_or_inf, is_inf, not_nan);
	pir_buf_printf(&f->body_buf, "    %%v%d = sub.i64 %%v%d, 15360\n", nexp, qexp);
	pir_buf_printf(&f->body_buf, "    %%v%d = select.i64 %%v%d, 2047, %%v%d\n", de1, is_inf, nexp);
	pir_buf_printf(&f->body_buf, "    %%v%d = select.i64 %%v%d, 0, %%v%d\n", dexp, is_z, de1);
	/* Preserve quiet NaN even when payload is in low 60 bits; force frac=0 on overflow/Inf */
	pir_buf_printf(&f->body_buf, "    %%v%d = or.i64 %%v%d, 2251799813685248\n", nan_frac, frac);
	pir_buf_printf(&f->body_buf, "    %%v%d = select.i64 %%v%d, %%v%d, %%v%d\n", df1, is_nan, nan_frac, frac);
	pir_buf_printf(&f->body_buf, "    %%v%d = select.i64 %%v%d, 0, %%v%d\n", df2, is_ovf_or_inf, df1);
	pir_buf_printf(&f->body_buf, "    %%v%d = select.i64 %%v%d, 0, %%v%d\n", dfrac, is_z, df2);
	pir_buf_printf(&f->body_buf, "    %%v%d = shl.i64 %%v%d, 63\n", s_sh, sign);
	pir_buf_printf(&f->body_buf, "    %%v%d = shl.i64 %%v%d, 52\n", e_sh, dexp);
	pir_buf_printf(&f->body_buf, "    %%v%d = or.i64 %%v%d, %%v%d\n", b1, s_sh, e_sh);
	pir_buf_printf(&f->body_buf, "    %%v%d = or.i64 %%v%d, %%v%d\n", bits, b1, dfrac);
	pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.f64 %%v%d\n", res, bits);
	return res;
}

static int scalar_bits(PirContext *ctx, Type *t)
{
	t = pir_lower_type(t);
	switch (t->type_kind)
	{
		case TYPE_BOOL:
		case TYPE_I8:
		case TYPE_U8:   return 8;
		case TYPE_I16:
		case TYPE_U16:
		case TYPE_F16:
		case TYPE_BF16: return 16;
		case TYPE_I32:
		case TYPE_U32:
		case TYPE_F32:  return 32;
		case TYPE_I64:
		case TYPE_U64:
		case TYPE_F64:  return 64;
		case TYPE_I128:
		case TYPE_U128:
		case TYPE_F128: return 128;
		case TYPE_POINTER:
		case TYPE_FUNC_PTR:
		case TYPE_ANYFAULT:
		case TYPE_TYPEID:
			return ctx->ptr_bytes * 8;
		default:
			return 32;
	}
}

PirVal pir_coerce_scalar(PirFunc *f, PirVal v, Type *dst_type)
{
	dst_type = pir_lower_type(dst_type);
	if (pir_type_is_zst(dst_type)) return pir_val_void();

	if (v.reg == 0)
	{
		int r = pir_emit_zero_val(f, dst_type);
		return (PirVal){ .reg = r, .type = dst_type, .is_addr = false };
	}

	Type *src_type = pir_valid_type(v.type) ? pir_lower_type(v.type) : dst_type;

	/* Aggregate -> pointer / bool / native vector / equal-size scalar conversions */
	if (pir_type_is_aggregate(src_type))
	{
		if (dst_type->type_kind == TYPE_BOOL)
		{
			return (PirVal){ .reg = pir_to_bool_i8(f, v), .type = type_bool, .is_addr = false };
		}
		if (pir_type_is_ptr_like(dst_type))
		{
			PirVal a = pir_to_addr(f, v);
			if (src_type->type_kind == TYPE_SLICE || pir_type_is_any(src_type))
			{
				int p = pir_emit_load_scalar(f, a.reg, type_voidptr, (size_t)f->ctx->ptr_align);
				return (PirVal){ .reg = p, .type = dst_type, .is_addr = false };
			}
			if (pir_type_is_vec_or_arr(src_type))
			{
				return (PirVal){ .reg = a.reg, .type = dst_type, .is_addr = false };
			}
			int p = pir_emit_load_scalar(f, a.reg, type_voidptr, (size_t)f->ctx->ptr_align);
			return (PirVal){ .reg = p, .type = dst_type, .is_addr = false };
		}
		if (pir_type_size(src_type) == pir_type_size(dst_type))
		{
			PirVal a = pir_to_addr(f, v);
			int r = pir_emit_load_scalar(f, a.reg, dst_type, 1);
			return (PirVal){ .reg = r, .type = dst_type, .is_addr = false };
		}
		int r = pir_emit_zero_val(f, dst_type);
		return (PirVal){ .reg = r, .type = dst_type, .is_addr = false };
	}

	/* Native PIR SIMD vector conversions */
	bool s_vec = pir_type_is_native_vec(src_type);
	bool d_vec = pir_type_is_native_vec(dst_type);
	if (s_vec || d_vec)
	{
		if (s_vec && pir_type_is_ptr_like(dst_type))
		{
			PirVal a = pir_to_addr(f, v);
			return (PirVal){ .reg = a.reg, .type = dst_type, .is_addr = false };
		}
		v = pir_rvalue(f, v);
		const char *src_s = pir_scalar_type_str(f->ctx, src_type);
		const char *dst_s = pir_scalar_type_str(f->ctx, dst_type);
		if (strcmp(src_s, dst_s) == 0)
		{
			v.type = dst_type;
			return v;
		}
		if (s_vec && d_vec)
		{
			size_t slen = (size_t)src_type->array.len;
			size_t dlen = (size_t)dst_type->array.len;
			Type *se = pir_lower_type(src_type->array.base);
			Type *de = pir_lower_type(dst_type->array.base);
			if (slen == dlen)
			{
				int r = pir_new_reg(f);
				bool sei = pir_type_is_scalar_int(se), dei = pir_type_is_scalar_int(de);
				bool sef = pir_type_is_scalar_float(se), def = pir_type_is_scalar_float(de);
				if (sei && dei && de->type_kind == TYPE_BOOL)
				{
					const char *ms = pir_vec_mask_str(src_type);
					int zv = pir_new_reg(f), m = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = splat.%s 0\n", zv, src_s);
					pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, %%v%d\n", m, src_s, v.reg, zv);
					int cur = m;
					if (strcmp(ms, dst_s) != 0)
					{
						cur = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = icvt_u.%s %%v%d\n", cur, dst_s, m);
					}
					int one = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = splat.%s 1\n", one, dst_s);
					pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", r, dst_s, cur, one);
				}
				else if (sei && dei)
				{
					pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n",
					               r, type_is_signed(se) ? "icvt_s" : "icvt_u", dst_s, v.reg);
				}
				else if (sef && dei && de->type_kind == TYPE_BOOL)
				{
					const char *ms = pir_vec_mask_str(src_type);
					int zv = pir_new_reg(f), m = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = splat.%s 0.0\n", zv, src_s);
					pir_buf_printf(&f->body_buf, "    %%v%d = fcmp_une.%s %%v%d, %%v%d\n", m, src_s, v.reg, zv);
					int cur = m;
					if (strcmp(ms, dst_s) != 0)
					{
						cur = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = icvt_u.%s %%v%d\n", cur, dst_s, m);
					}
					int one = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = splat.%s 1\n", one, dst_s);
					pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", r, dst_s, cur, one);
				}
				else if (sef && def)
				{
					const char *op = (pir_type_size(de) > pir_type_size(se)) ? "fpext" : "fptrunc";
					pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n", r, op, dst_s, v.reg);
				}
				else if (sei && def)
				{
					pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n",
					               r, type_is_signed(se) ? "sitofp" : "uitofp", dst_s, v.reg);
				}
				else if (sef && dei)
				{
					pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n",
					               r, type_is_signed(de) ? "fptosi" : "fptoui", dst_s, v.reg);
				}
				else if (pir_type_size(src_type) == pir_type_size(dst_type))
				{
					pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n", r, dst_s, v.reg);
				}
				else
				{
					r = pir_emit_zero_val(f, dst_type);
				}
				return (PirVal){ .reg = r, .type = dst_type, .is_addr = false,
				                 .fault_reg = v.fault_reg, .fault_is_addr = v.fault_is_addr };
			}
			if (pir_type_size(src_type) == pir_type_size(dst_type))
			{
				int r = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n", r, dst_s, v.reg);
				return (PirVal){ .reg = r, .type = dst_type, .is_addr = false,
				                 .fault_reg = v.fault_reg, .fault_is_addr = v.fault_is_addr };
			}
		}
		if (pir_type_size(src_type) == pir_type_size(dst_type))
		{
			int r = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n", r, dst_s, v.reg);
			return (PirVal){ .reg = r, .type = dst_type, .is_addr = false,
			                 .fault_reg = v.fault_reg, .fault_is_addr = v.fault_is_addr };
		}
		if (d_vec && !s_vec)
		{
			Type *de = pir_lower_type(dst_type->array.base);
			PirVal sv = pir_coerce_scalar(f, v, de);
			int r = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = splat.%s %%v%d\n", r, dst_s, sv.reg);
			return (PirVal){ .reg = r, .type = dst_type, .is_addr = false,
			                 .fault_reg = v.fault_reg, .fault_is_addr = v.fault_is_addr };
		}
		int r = pir_emit_zero_val(f, dst_type);
		return (PirVal){ .reg = r, .type = dst_type, .is_addr = false };
	}

	v = pir_rvalue(f, v);

	if (dst_type->type_kind == TYPE_BOOL && src_type->type_kind != TYPE_BOOL)
	{
		return (PirVal){ .reg = pir_to_bool_i8(f, v), .type = type_bool, .is_addr = false };
	}

	if (src_type->type_kind == dst_type->type_kind)
	{
		v.type = dst_type;
		return v;
	}

	/* Handle soft-represented floats (TYPE_BF16 stored as i16, TYPE_F128 stored as i128) */
	if (src_type->type_kind == TYPE_BF16)
	{
		PirVal f32v = { .reg = bf16_to_f32_reg(f, v.reg), .type = type_float, .is_addr = false };
		return pir_coerce_scalar(f, f32v, dst_type);
	}
	if (dst_type->type_kind == TYPE_BF16)
	{
		PirVal f32v = pir_coerce_scalar(f, v, type_float);
		return (PirVal){ .reg = f32_to_bf16_reg(f, f32v.reg), .type = dst_type, .is_addr = false };
	}
	if (src_type->type_kind == TYPE_F128)
	{
		PirVal f64v = { .reg = f128_to_f64_reg(f, v.reg), .type = type_double, .is_addr = false };
		return pir_coerce_scalar(f, f64v, dst_type);
	}
	if (dst_type->type_kind == TYPE_F128)
	{
		PirVal f64v = pir_coerce_scalar(f, v, type_double);
		return (PirVal){ .reg = f64_to_f128_reg(f, f64v.reg), .type = dst_type, .is_addr = false };
	}

	const char *src_s = pir_scalar_type_str(f->ctx, src_type);
	const char *dst_s = pir_scalar_type_str(f->ctx, dst_type);
	if (strcmp(src_s, dst_s) == 0)
	{
		v.type = dst_type;
		return v;
	}

	int r = pir_new_reg(f);
	bool s_int = pir_type_is_scalar_int(src_type);
	bool d_int = pir_type_is_scalar_int(dst_type);
	bool s_flt = pir_type_is_scalar_float(src_type);
	bool d_flt = pir_type_is_scalar_float(dst_type);
	bool s_ptr = pir_type_is_ptr_like(src_type);
	bool d_ptr = pir_type_is_ptr_like(dst_type);

	if (s_int && d_int)
	{
		int sb = scalar_bits(f->ctx, src_type);
		int db = scalar_bits(f->ctx, dst_type);
		if (db < sb)
		{
			pir_buf_printf(&f->body_buf, "    %%v%d = trunc.%s %%v%d\n", r, dst_s, v.reg);
		}
		else if (type_is_signed(src_type))
		{
			pir_buf_printf(&f->body_buf, "    %%v%d = sext.%s %%v%d\n", r, dst_s, v.reg);
		}
		else
		{
			pir_buf_printf(&f->body_buf, "    %%v%d = zext.%s %%v%d\n", r, dst_s, v.reg);
		}
	}
	else if (s_flt && d_flt)
	{
		int sb = scalar_bits(f->ctx, src_type);
		int db = scalar_bits(f->ctx, dst_type);
		if (db > sb)
		{
			pir_buf_printf(&f->body_buf, "    %%v%d = fpext.%s %%v%d\n", r, dst_s, v.reg);
		}
		else
		{
			pir_buf_printf(&f->body_buf, "    %%v%d = fptrunc.%s %%v%d\n", r, dst_s, v.reg);
		}
	}
	else if (s_int && d_flt)
	{
		const char *op = type_is_signed(src_type) ? "sitofp" : "uitofp";
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n", r, op, dst_s, v.reg);
	}
	else if (s_flt && d_int)
	{
		const char *op = type_is_signed(dst_type) ? "fptosi" : "fptoui";
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n", r, op, dst_s, v.reg);
	}
	else if (s_ptr && d_int)
	{
		int pb = f->ctx->ptr_bytes * 8;
		int db = scalar_bits(f->ctx, dst_type);
		if (db == pb)
		{
			pir_buf_printf(&f->body_buf, "    %%v%d = ptrtoint.%s %%v%d\n", r, dst_s, v.reg);
		}
		else
		{
			int pi = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = ptrtoint.iptr %%v%d\n", pi, v.reg);
			pir_buf_printf(&f->body_buf, "    %%v%d = icvt_u.%s %%v%d\n", r, dst_s, pi);
		}
	}
	else if (s_int && d_ptr)
	{
		int pb = f->ctx->ptr_bytes * 8;
		int sb = scalar_bits(f->ctx, src_type);
		int iv = v.reg;
		if (sb != pb)
		{
			iv = pir_new_reg(f);
			const char *op = type_is_signed(src_type) ? "icvt_s" : "icvt_u";
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.iptr %%v%d\n", iv, op, v.reg);
		}
		pir_buf_printf(&f->body_buf, "    %%v%d = inttoptr.ptr %%v%d\n", r, iv);
	}
	else
	{
		pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %s\n",
		               r, dst_s, pir_zero_scalar_lit(f->ctx, dst_type));
	}
	return (PirVal){ .reg = r, .type = dst_type, .is_addr = false, .fault_reg = v.fault_reg, .fault_is_addr = v.fault_is_addr };
}

void pir_store_value_to_slot(PirFunc *f, int dst_ptr, Type *dst_type, PirVal src)
{
	if (!f->block_live) return;
	dst_type = pir_lower_type(dst_type);
	if (pir_type_is_zst(dst_type)) return;

	if (src.reg == 0)
	{
		pir_emit_zero_mem(f, dst_ptr, pir_type_size(dst_type), pir_type_align(dst_type));
		return;
	}

	Type *src_type = pir_valid_type(src.type) ? pir_lower_type(src.type) : dst_type;

	if (pir_type_is_aggregate(dst_type))
	{
		/* Special case: slice <- array or pointer-to-array */
		if (dst_type->type_kind == TYPE_SLICE && pir_type_is_vec_or_arr(src_type))
		{
			PirVal a = pir_to_addr(f, src);
			pir_emit_store_scalar(f, a.reg, dst_ptr, type_voidptr, (size_t)f->ctx->ptr_align);
			int len_r = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %llu\n",
			               len_r, f->ctx->iptr_ty, (unsigned long long)src_type->array.len);
			int lp = pir_emit_ptr_offset(f, dst_ptr, f->ctx->ptr_bytes);
			pir_buf_printf(&f->body_buf, "    store.%s %%v%d, %%v%d, align %d\n",
			               f->ctx->iptr_ty, len_r, lp, f->ctx->ptr_align);
			return;
		}
		if (dst_type->type_kind == TYPE_SLICE && src_type->type_kind == TYPE_POINTER &&
		    pir_valid_type(src_type->pointer) && pir_type_is_vec_or_arr(src_type->pointer))
		{
			PirVal rv = pir_rvalue(f, src);
			pir_emit_store_scalar(f, rv.reg, dst_ptr, type_voidptr, (size_t)f->ctx->ptr_align);
			int len_r = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %llu\n",
			               len_r, f->ctx->iptr_ty, (unsigned long long)src_type->pointer->array.len);
			int lp = pir_emit_ptr_offset(f, dst_ptr, f->ctx->ptr_bytes);
			pir_buf_printf(&f->body_buf, "    store.%s %%v%d, %%v%d, align %d\n",
			               f->ctx->iptr_ty, len_r, lp, f->ctx->ptr_align);
			return;
		}
		/* Special case: any/interface <- pointer or value */
		if (pir_type_is_any(dst_type) && !pir_type_is_any(src_type))
		{
			int ptr_r = 0;
			Type *tid_type = src_type;
			if (src_type->type_kind == TYPE_POINTER && pir_valid_type(src_type->pointer))
			{
				PirVal rv = pir_rvalue(f, src);
				ptr_r     = rv.reg;
				tid_type  = src_type->pointer;
			}
			else
			{
				PirVal a = pir_to_addr(f, src);
				ptr_r    = a.reg;
				tid_type = src_type;
			}
			const char *tsym = pir_typeid_sym(f->ctx, tid_type);
			int tid_r = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = addr ", tid_r);
			pir_emit_sym(&f->body_buf, tsym);
			pir_buf_append_char(&f->body_buf, '\n');
			pir_emit_store_scalar(f, ptr_r, dst_ptr, type_voidptr, (size_t)f->ctx->ptr_align);
			int tp = pir_emit_ptr_offset(f, dst_ptr, f->ctx->ptr_bytes);
			pir_emit_store_scalar(f, tid_r, tp, type_typeid, (size_t)f->ctx->ptr_align);
			return;
		}
		PirVal a = pir_to_addr(f, src);
		size_t dsz = pir_type_size(dst_type);
		size_t ssz = pir_type_size(src_type);
		size_t csz = (ssz > 0 && ssz < dsz) ? ssz : dsz;
		pir_emit_memmove(f, dst_ptr, a.reg, csz, 1);
		if (csz < dsz)
		{
			int tail = pir_emit_ptr_offset(f, dst_ptr, (int64_t)csz);
			pir_emit_zero_mem(f, tail, dsz - csz, 1);
		}
		return;
	}

	PirVal sv = pir_coerce_scalar(f, src, dst_type);
	pir_emit_store_scalar(f, sv.reg, dst_ptr, dst_type, 0);
}

/* =========================================================================
 * Local Variable Management
 * ========================================================================= */

PirLocalInfo *pir_get_or_create_local_arg(PirFunc *f, Decl *decl, int arg_idx)
{
	if (!decl) return NULL;
	decl = pir_decl_unwrap(decl);
	PirLocalInfo *info = (PirLocalInfo *)htable_get(&f->locals, decl);
	if (info) return info;

	info = (PirLocalInfo *)calloc(1, sizeof(PirLocalInfo));
	info->decl = decl;
	info->type = pir_decl_type(decl);
	if (pir_type_is_zst(info->type)) info->type = type_int;

	if (decl->decl_kind == DECL_VAR && (decl->var.is_static || (decl->var.kind == VARDECL_CONST && pir_can_static_init(decl->var.init_expr))))
	{
		info->static_global_name = pir_static_local_sym(f->ctx, decl);
	}
	else
	{
		size_t align = decl->alignment ? (size_t)decl->alignment : pir_type_align(info->type);
		info->slot_reg = pir_alloca_type(f, info->type, align);
		pir_dbg_emit_var(f, decl, info->slot_reg, arg_idx);
		if (decl->decl_kind == DECL_VAR && IS_OPTIONAL(decl))
		{
			info->fault_slot_reg = pir_alloca_type(f, type_fault, (size_t)f->ctx->ptr_align);
		}
	}

	htable_set(&f->locals, decl, info);
	return info;
}

PirLocalInfo *pir_get_or_create_local(PirFunc *f, Decl *decl)
{
	return pir_get_or_create_local_arg(f, decl, 0);
}

void pir_emit_local_decl(PirFunc *f, Decl *decl, PirVal *out)
{
	if (!decl || !f->block_live) return;
	if (pir_is_file_global(decl))
	{
		if (out)
		{
			int gp = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = addr ", gp);
			pir_emit_sym(&f->body_buf, pir_decl_sym(f->ctx, decl));
			pir_buf_append_char(&f->body_buf, '\n');
			*out = (PirVal){ .reg = gp, .type = pir_decl_type(decl), .is_addr = true };
		}
		return;
	}

	PirLocalInfo *info = pir_get_or_create_local(f, decl);
	if (info->static_global_name)
	{
		if (out)
		{
			int gp = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = addr ", gp);
			pir_emit_sym(&f->body_buf, info->static_global_name);
			pir_buf_append_char(&f->body_buf, '\n');
			*out = (PirVal){ .reg = gp, .type = info->type, .is_addr = true };
		}
		return;
	}

	if (decl->var.init_expr)
	{
		PirVal init_val = pir_val_void();
		pir_emit_expr(f, decl->var.init_expr, &init_val);
		if (!f->block_live) return;
		if (init_val.reg != 0 && !pir_type_is_zst(init_val.type))
		{
			pir_store_value_to_slot(f, info->slot_reg, info->type, init_val);
		}
		else if (!decl->var.no_init)
		{
			pir_emit_zero_mem(f, info->slot_reg, pir_type_size(info->type), pir_type_align(info->type));
		}
		if (info->fault_slot_reg)
		{
			int freg = load_val_fault(f, init_val);
			if (freg == 0 && (init_val.type && (init_val.type->type_kind == TYPE_ANYFAULT || init_val.type == type_fault)))
			{
				PirVal rv = pir_rvalue(f, init_val);
				freg = rv.reg;
			}
			else if (freg == 0 && type_is_optional(decl->var.init_expr->type))
			{
				freg = pir_load_current_fault(f);
			}
			if (freg != 0)
			{
				pir_emit_store_scalar(f, freg, info->fault_slot_reg, type_fault, (size_t)f->ctx->ptr_align);
			}
			else
			{
				pir_buf_printf(&f->body_buf, "    store.ptr null, %%v%d, align %d\n",
				               info->fault_slot_reg, f->ctx->ptr_align);
			}
			pir_clear_current_fault(f);
		}
	}
	else if (!decl->var.no_init)
	{
		pir_emit_zero_mem(f, info->slot_reg, pir_type_size(info->type), pir_type_align(info->type));
		if (info->fault_slot_reg)
		{
			pir_buf_printf(&f->body_buf, "    store.ptr null, %%v%d, align %d\n",
			               info->fault_slot_reg, f->ctx->ptr_align);
		}
	}

	if (out)
	{
		*out = (PirVal){
			.reg = info->slot_reg,
			.type = info->type,
			.is_addr = true,
			.fault_reg = info->fault_slot_reg,
			.fault_is_addr = (info->fault_slot_reg != 0),
		};
	}
}

/* =========================================================================
 * Panic & Return / Fault Helpers
 * ========================================================================= */

void pir_emit_panic(PirFunc *f, const char *message, SourceLocId loc)
{
	if (!f->block_live) return;
	(void)message;
	(void)loc;
	/* In PIR, trap immediately aborts cleanly in both --interp and native codegen */
	pir_buf_append(&f->body_buf, "    trap\n");
	f->block_live = false;
}

static void emit_main_fini_if_needed(PirFunc *f)
{
	if (f->sym_name && strcmp(f->sym_name, "main") == 0)
	{
		pir_buf_append(&f->body_buf, "    call @__c3_fini_runtime()\n");
	}
}

static void emit_zero_return(PirFunc *f)
{
	if (!f->block_live) return;
	emit_main_fini_if_needed(f);
	if (f->ret_is_retbuf)
	{
		pir_emit_zero_mem(f, f->retbuf_reg, pir_type_size(f->ret_lowered), pir_type_align(f->ret_lowered));
		pir_buf_append(&f->body_buf, "    ret\n");
	}
	else if (pir_type_is_zst(f->ret_lowered))
	{
		pir_buf_append(&f->body_buf, "    ret\n");
	}
	else if (pir_type_is_native_vec(f->ret_lowered))
	{
		int zr = pir_emit_zero_val(f, f->ret_lowered);
		pir_buf_printf(&f->body_buf, "    ret %%v%d\n", zr);
	}
	else
	{
		pir_buf_printf(&f->body_buf, "    ret %s\n", pir_zero_scalar_lit(f->ctx, f->ret_lowered));
	}
	f->block_live = false;
}

void pir_emit_check_fault_and_return(PirFunc *f, Expr *rethrow_expr)
{
	if (!f->block_live) return;
	if (rethrow_expr && rethrow_expr->rethrow_expr.in_block && *rethrow_expr->rethrow_expr.in_block)
	{
		BlockExit *exit = *rethrow_expr->rethrow_expr.in_block;
		int blbl        = (int)(uintptr_t)exit->block_return_exit;
		int bfault      = (int)(uintptr_t)exit->block_error_var;
		if (bfault != 0)
		{
			int cf = pir_load_current_fault(f);
			pir_emit_store_scalar(f, cf, bfault, type_fault, (size_t)f->ctx->ptr_align);
		}
		pir_emit_jmp(f, blbl);
		return;
	}

	if (f->ret_lowered->type_kind == TYPE_ANYFAULT || f->ret_lowered == type_fault)
	{
		int cf = pir_load_current_fault(f);
		emit_main_fini_if_needed(f);
		pir_buf_printf(&f->body_buf, "    ret %%v%d\n", cf);
		f->block_live = false;
		return;
	}
	emit_zero_return(f);
}

static void emit_defer_and_fault_cleanup(PirFunc *f, int saved_fault_reg, AstId cleanup, AstId cleanup_fail)
{
	if (saved_fault_reg != 0 && cleanup_fail)
	{
		int is_err = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.ptr %%v%d, null\n", is_err, saved_fault_reg);
		int l_fail = pir_new_lbl(f);
		int l_ok   = pir_new_lbl(f);
		int l_end  = pir_new_lbl(f);
		pir_emit_br(f, is_err, l_fail, l_ok);

		pir_emit_label(f, l_fail);
		pir_emit_stmt_chain(f, cleanup_fail);
		pir_emit_jmp(f, l_end);

		pir_emit_label(f, l_ok);
		if (cleanup) pir_emit_stmt_chain(f, cleanup);
		pir_emit_jmp(f, l_end);

		pir_emit_label(f, l_end);
	}
	else if (cleanup)
	{
		pir_emit_stmt_chain(f, cleanup);
	}
	if (saved_fault_reg != 0)
	{
		pir_store_current_fault(f, saved_fault_reg);
	}
}

/* =========================================================================
 * Statements: If, For, Foreach, Switch, Return, BlockExit, Break, Continue
 * ========================================================================= */

static void emit_if_stmt(PirFunc *f, Ast *stmt)
{
	AstIfStmt *ifs  = &stmt->if_stmt;
	ExprId cond_id  = ifs->cond;
	AstId then_body = ifs->then_body;
	AstId else_body = ifs->else_body;
	Decl *label     = declptrzero(ifs->flow.label);
	bool has_break  = ifs->flow.has_break;

	int break_lbl = (label || has_break) ? pir_new_lbl(f) : 0;
	if (label) label->label.break_target = (void *)(uintptr_t)break_lbl;
	ifs->codegen.break_block = (void *)(uintptr_t)break_lbl;

	PirVal cond_v = pir_val_void();
	if (cond_id) pir_emit_expr(f, exprptr(cond_id), &cond_v);
	if (!f->block_live) return;

	int cond_i8   = pir_to_bool_i8(f, cond_v);
	int then_lbl  = pir_new_lbl(f);
	int else_lbl  = else_body ? pir_new_lbl(f) : 0;
	int merge_lbl = pir_new_lbl(f);

	pir_emit_br(f, cond_i8, then_lbl, else_lbl ? else_lbl : merge_lbl);

	pir_emit_label(f, then_lbl);
	if (then_body) pir_emit_stmt(f, astptr(then_body));
	bool then_live = f->block_live;
	if (then_live) pir_emit_jmp(f, merge_lbl);

	bool else_live = false;
	if (else_lbl)
	{
		pir_emit_label(f, else_lbl);
		pir_emit_stmt(f, astptr(else_body));
		else_live = f->block_live;
		if (else_live) pir_emit_jmp(f, merge_lbl);
	}
	else
	{
		else_live = true;
	}

	if (then_live || else_live)
	{
		pir_emit_label(f, merge_lbl);
	}
	if (break_lbl)
	{
		pir_emit_label(f, break_lbl);
	}
}

static void emit_for_stmt(PirFunc *f, Ast *stmt)
{
	AstForStmt *fs  = &stmt->for_stmt;
	ExprId init_id  = fs->init;
	ExprId cond_id  = fs->cond;
	ExprId incr_id  = fs->incr;
	AstId body_id   = fs->body;
	bool skip_first = stmt->flow.skip_first;

	int l_cond = pir_new_lbl(f);
	int l_body = pir_new_lbl(f);
	int l_cont = pir_new_lbl(f);
	int l_exit = pir_new_lbl(f);

	int old_break  = f->break_lbl;
	int old_cont   = f->continue_lbl;
	f->break_lbl    = l_exit;
	f->continue_lbl = l_cont;

	fs->codegen.continue_block = (void *)(uintptr_t)l_cont;
	fs->codegen.exit_block     = (void *)(uintptr_t)l_exit;
	Decl *label = declptrzero(fs->flow.label);
	if (label)
	{
		label->label.break_target    = (void *)(uintptr_t)l_exit;
		label->label.continue_target = (void *)(uintptr_t)l_cont;
	}

	if (init_id) pir_emit_ignored_expr(f, exprptr(init_id));
	if (!f->block_live)
	{
		f->break_lbl    = old_break;
		f->continue_lbl = old_cont;
		return;
	}

	pir_emit_jmp(f, skip_first ? l_body : l_cond);

	pir_emit_label(f, l_cond);
	if (cond_id)
	{
		PirVal cv = pir_val_void();
		pir_emit_expr(f, exprptr(cond_id), &cv);
		if (f->block_live)
		{
			int ci8 = pir_to_bool_i8(f, cv);
			pir_emit_br(f, ci8, l_body, l_exit);
		}
	}
	else
	{
		pir_emit_jmp(f, l_body);
	}

	pir_emit_label(f, l_body);
	if (body_id) pir_emit_stmt(f, astptr(body_id));
	if (f->block_live) pir_emit_jmp(f, l_cont);

	pir_emit_label(f, l_cont);
	if (incr_id) pir_emit_ignored_expr(f, exprptr(incr_id));
	if (f->block_live) pir_emit_jmp(f, l_cond);

	pir_emit_label(f, l_exit);
	f->break_lbl    = old_break;
	f->continue_lbl = old_cont;
}

static void emit_foreach_stmt(PirFunc *f, Ast *stmt)
{
	AstForeachStmt *fe = &stmt->foreach_stmt;
	Expr *enum_expr    = exprptrzero(fe->enumeration);
	if (!enum_expr) return;

	PirVal ev = pir_val_void();
	pir_emit_expr(f, enum_expr, &ev);
	if (!f->block_live || ev.reg == 0) return;

	Type *et = pir_valid_type(ev.type) ? pir_lower_type(ev.type) : pir_expr_type(enum_expr);
	Type *elem_t = type_char;
	int base_ptr_reg = 0;
	int len_reg      = 0;

	if (et->type_kind == TYPE_SLICE)
	{
		elem_t = pir_lower_type(et->array.base);
		PirVal a = pir_to_addr(f, ev);
		base_ptr_reg = pir_emit_load_scalar(f, a.reg, type_voidptr, (size_t)f->ctx->ptr_align);
		int lp       = pir_emit_ptr_offset(f, a.reg, f->ctx->ptr_bytes);
		len_reg      = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n",
		               len_reg, f->ctx->iptr_ty, lp, f->ctx->ptr_align);
	}
	else if (pir_type_is_vec_or_arr(et))
	{
		elem_t = pir_lower_type(et->array.base);
		PirVal a = pir_to_addr(f, ev);
		base_ptr_reg = a.reg;
		len_reg      = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %llu\n",
		               len_reg, f->ctx->iptr_ty, (unsigned long long)et->array.len);
	}
	else if (et->type_kind == TYPE_POINTER && pir_valid_type(et->pointer) && pir_type_is_vec_or_arr(et->pointer))
	{
		Type *pt = pir_lower_type(et->pointer);
		elem_t = pir_lower_type(pt->array.base);
		PirVal rv = pir_rvalue(f, ev);
		base_ptr_reg = rv.reg;
		len_reg      = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %llu\n",
		               len_reg, f->ctx->iptr_ty, (unsigned long long)pt->array.len);
	}
	else
	{
		return;
	}

	Decl *idx_decl  = declptrzero(fe->index);
	Decl *var_decl  = declptrzero(fe->variable);
	AstId body_id   = fe->body;
	bool is_rev     = fe->is_reverse;
	bool val_by_ref = fe->value_by_ref;

	int idx_slot = pir_alloca_type(f, type_usz, (size_t)f->ctx->ptr_align);
	if (is_rev)
	{
		pir_buf_printf(&f->body_buf, "    store.%s %%v%d, %%v%d, align %d\n",
		               f->ctx->iptr_ty, len_reg, idx_slot, f->ctx->ptr_align);
	}
	else
	{
		pir_buf_printf(&f->body_buf, "    store.%s 0, %%v%d, align %d\n",
		               f->ctx->iptr_ty, idx_slot, f->ctx->ptr_align);
	}

	int l_cond = pir_new_lbl(f);
	int l_body = pir_new_lbl(f);
	int l_cont = pir_new_lbl(f);
	int l_exit = pir_new_lbl(f);

	int old_break  = f->break_lbl;
	int old_cont   = f->continue_lbl;
	f->break_lbl    = l_exit;
	f->continue_lbl = l_cont;

	stmt->for_stmt.codegen.continue_block = (void *)(uintptr_t)l_cont;
	stmt->for_stmt.codegen.exit_block     = (void *)(uintptr_t)l_exit;
	Decl *label = declptrzero(fe->flow.label);
	if (label)
	{
		label->label.break_target    = (void *)(uintptr_t)l_exit;
		label->label.continue_target = (void *)(uintptr_t)l_cont;
	}

	pir_emit_jmp(f, l_cond);
	pir_emit_label(f, l_cond);
	int cur_idx = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n",
	               cur_idx, f->ctx->iptr_ty, idx_slot, f->ctx->ptr_align);
	int ok = pir_new_reg(f);
	if (is_rev)
	{
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_gt_u.%s %%v%d, 0\n", ok, f->ctx->iptr_ty, cur_idx);
	}
	else
	{
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_lt_u.%s %%v%d, %%v%d\n", ok, f->ctx->iptr_ty, cur_idx, len_reg);
	}
	pir_emit_br(f, ok, l_body, l_exit);

	pir_emit_label(f, l_body);
	int elem_idx = cur_idx;
	if (is_rev)
	{
		elem_idx = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, 1\n", elem_idx, f->ctx->iptr_ty, cur_idx);
		pir_buf_printf(&f->body_buf, "    store.%s %%v%d, %%v%d, align %d\n",
		               f->ctx->iptr_ty, elem_idx, idx_slot, f->ctx->ptr_align);
	}

	if (idx_decl)
	{
		PirLocalInfo *li = pir_get_or_create_local(f, idx_decl);
		PirVal iv = { .reg = elem_idx, .type = type_usz, .is_addr = false };
		pir_store_value_to_slot(f, li->slot_reg, li->type, iv);
	}

	if (var_decl)
	{
		PirLocalInfo *li = pir_get_or_create_local(f, var_decl);
		size_t esz = pir_type_size(elem_t);
		int off_r  = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = mul.%s %%v%d, %zu\n", off_r, f->ctx->iptr_ty, elem_idx, esz);
		int ep = pir_emit_ptr_add_reg(f, base_ptr_reg, off_r);
		if (val_by_ref)
		{
			pir_emit_store_scalar(f, ep, li->slot_reg, type_voidptr, (size_t)f->ctx->ptr_align);
		}
		else
		{
			PirVal elv = { .reg = ep, .type = elem_t, .is_addr = true };
			pir_store_value_to_slot(f, li->slot_reg, li->type, elv);
		}
	}

	if (body_id) pir_emit_stmt(f, astptr(body_id));
	if (f->block_live) pir_emit_jmp(f, l_cont);

	pir_emit_label(f, l_cont);
	if (!is_rev)
	{
		int next_idx = pir_new_reg(f);
		int ld_i     = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %d\n",
		               ld_i, f->ctx->iptr_ty, idx_slot, f->ctx->ptr_align);
		pir_buf_printf(&f->body_buf, "    %%v%d = add.%s %%v%d, 1\n", next_idx, f->ctx->iptr_ty, ld_i);
		pir_buf_printf(&f->body_buf, "    store.%s %%v%d, %%v%d, align %d\n",
		               f->ctx->iptr_ty, next_idx, idx_slot, f->ctx->ptr_align);
	}
	pir_emit_jmp(f, l_cond);

	pir_emit_label(f, l_exit);
	f->break_lbl    = old_break;
	f->continue_lbl = old_cont;
}

static bool extract_const_case_val(Expr *e, bool is_signed, int64_t *out_s, uint64_t *out_u)
{
	if (!e || e->expr_kind != EXPR_CONST) return false;
	switch (e->const_expr.const_kind)
	{
		case CONST_INTEGER:
			if (out_s) *out_s = int_to_i64(e->const_expr.ixx);
			if (out_u) *out_u = int_to_u64(e->const_expr.ixx);
			(void)is_signed;
			return true;
		case CONST_ENUM:
		{
			int64_t ord = (int64_t)e->const_expr.enum_val->enum_constant.inner_ordinal;
			if (out_s) *out_s = ord;
			if (out_u) *out_u = (uint64_t)ord;
			return true;
		}
		case CONST_BOOL:
		{
			int64_t b = e->const_expr.b ? 1 : 0;
			if (out_s) *out_s = b;
			if (out_u) *out_u = (uint64_t)b;
			return true;
		}
		default:
			return false;
	}
}

static bool is_pir_native_switch(AstSwitchStmt *sw, ExprId cond_id)
{
	if (!cond_id) return false;
	Type *ct = pir_expr_type(exprptr(cond_id));
	if (!pir_type_is_scalar_int(ct) || ct->type_kind == TYPE_BOOL ||
	    ct->type_kind == TYPE_I128 || ct->type_kind == TYPE_U128)
	{
		return false;
	}
	bool is_s = type_is_signed(ct);
	FOREACH(Ast *, cs, sw->cases)
	{
		if (!cs->case_stmt.expr) continue;
		int64_t s1 = 0, s2 = 0;
		uint64_t u1 = 0, u2 = 0;
		if (!extract_const_case_val(exprptr(cs->case_stmt.expr), is_s, &s1, &u1)) return false;
		if (cs->case_stmt.to_expr)
		{
			if (!extract_const_case_val(exprptr(cs->case_stmt.to_expr), is_s, &s2, &u2)) return false;
			if (is_s ? (s2 < s1) : (u2 < u1)) return false;
		}
	}
	return true;
}

static void emit_switch_stmt(PirFunc *f, Ast *stmt)
{
	AstSwitchStmt *sw = &stmt->switch_stmt;
	ExprId cond_id    = sw->cond;
	Ast **cases       = sw->cases;
	int case_count    = vec_size(cases);

	int old_break  = f->break_lbl;
	int l_exit     = pir_new_lbl(f);
	f->break_lbl   = l_exit;
	sw->codegen.exit_block = (void *)(uintptr_t)l_exit;
	Decl *label = declptrzero(sw->flow.label);
	if (label) label->label.break_target = (void *)(uintptr_t)l_exit;

	Ast *default_case = NULL;
	FOREACH(Ast *, cs, cases)
	{
		if (!cs->case_stmt.expr)
		{
			default_case = cs;
			break;
		}
	}

	/* Assign labels to case bodies (empty cases fall through to next non-empty case) */
	int default_lbl = l_exit;
	for (int i = 0; i < case_count; i++)
	{
		Ast *cs = cases[i];
		if (cs->case_stmt.body)
		{
			int lbl = pir_new_lbl(f);
			cs->case_stmt.backend_block = (void *)(uintptr_t)lbl;
			if (cs == default_case) default_lbl = lbl;
		}
		else
		{
			cs->case_stmt.backend_block = NULL;
		}
	}
	int next_lbl = l_exit;
	for (int i = case_count - 1; i >= 0; i--)
	{
		Ast *cs = cases[i];
		if (cs->case_stmt.backend_block)
		{
			next_lbl = (int)(uintptr_t)cs->case_stmt.backend_block;
		}
		else
		{
			cs->case_stmt.backend_block = (void *)(uintptr_t)next_lbl;
			if (cs == default_case) default_lbl = next_lbl;
		}
	}

	bool has_cond      = (cond_id != 0);
	Type *cond_type    = NULL;
	bool is_type_sw    = false;
	int cond_slot      = 0;

	if (has_cond)
	{
		Expr *ce   = exprptr(cond_id);
		cond_type  = pir_expr_type(ce);
		is_type_sw = (ce->type && pir_unwrap_alias(ce->type)->canonical == type_typeid);
		cond_slot  = pir_alloca_type(f, cond_type, 0);
		PirVal cv  = pir_val_void();
		pir_emit_expr(f, ce, &cv);
		if (!f->block_live)
		{
			f->break_lbl = old_break;
			return;
		}
		pir_store_value_to_slot(f, cond_slot, cond_type, cv);
	}

	int l_retry = pir_new_lbl(f);
	sw->codegen.retry.block = (void *)(uintptr_t)l_retry;
	sw->codegen.retry.var   = (void *)(uintptr_t)cond_slot;

	pir_emit_jmp(f, l_retry);
	pir_emit_label(f, l_retry);

	if (is_pir_native_switch(sw, cond_id))
	{
		bool is_s = type_is_signed(cond_type);
		int cv_reg = pir_emit_load_scalar(f, cond_slot, cond_type, 0);
		pir_buf_printf(&f->body_buf, "    switch.%s %%v%d, L%d\n",
		               pir_scalar_type_str(f->ctx, cond_type), cv_reg, default_lbl);
		for (int i = 0; i < case_count; i++)
		{
			Ast *cs = cases[i];
			if (!cs->case_stmt.expr) continue;
			int target = (int)(uintptr_t)cs->case_stmt.backend_block;
			int64_t slo = 0, shi = 0;
			uint64_t ulo = 0, uhi = 0;
			extract_const_case_val(exprptr(cs->case_stmt.expr), is_s, &slo, &ulo);
			if (cs->case_stmt.to_expr)
			{
				extract_const_case_val(exprptr(cs->case_stmt.to_expr), is_s, &shi, &uhi);
				if (is_s)
				{
					pir_buf_printf(&f->body_buf, "        .range_s %" PRId64 ", %" PRId64 ", L%d\n", slo, shi, target);
				}
				else
				{
					pir_buf_printf(&f->body_buf, "        .range_u %" PRIu64 ", %" PRIu64 ", L%d\n", ulo, uhi, target);
				}
			}
			else if (is_s)
			{
				pir_buf_printf(&f->body_buf, "        .case %" PRId64 ", L%d\n", slo, target);
			}
			else
			{
				pir_buf_printf(&f->body_buf, "        .case %" PRIu64 ", L%d\n", ulo, target);
			}
		}
		pir_buf_append(&f->body_buf, "    .endswitch\n");
		f->block_live = false;
	}
	else
	{
		for (int i = 0; i < case_count; i++)
		{
			Ast *cs = cases[i];
			if (!cs->case_stmt.expr) continue;
			int target = (int)(uintptr_t)cs->case_stmt.backend_block;
			int l_next = pir_new_lbl(f);

			PirVal case_v = pir_val_void();
			pir_emit_expr(f, exprptr(cs->case_stmt.expr), &case_v);
			if (!f->block_live) break;

			int matched_i8 = 0;
			if (!has_cond)
			{
				matched_i8 = pir_to_bool_i8(f, case_v);
			}
			else if (is_type_sw)
			{
				f->ctx->need_type_matches = true;
				int cv_r = pir_emit_load_scalar(f, cond_slot, type_typeid, (size_t)f->ctx->ptr_align);
				PirVal c2 = pir_coerce_scalar(f, case_v, type_typeid);
				matched_i8 = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = call @__c3_type_matches(%%v%d, %%v%d)\n",
				               matched_i8, cv_r, c2.reg);
			}
			else if (cs->case_stmt.to_expr)
			{
				PirVal to_v = pir_val_void();
				pir_emit_expr(f, exprptr(cs->case_stmt.to_expr), &to_v);
				int cv_r    = pir_emit_load_scalar(f, cond_slot, cond_type, 0);
				Type *cmp_t = cond_type;
				if (cmp_t->type_kind == TYPE_BF16) cmp_t = type_float;
				else if (cmp_t->type_kind == TYPE_F128) cmp_t = type_double;
				PirVal cv_v = pir_coerce_scalar(f, (PirVal){ .reg = cv_r, .type = cond_type, .is_addr = false }, cmp_t);
				PirVal lo_v = pir_coerce_scalar(f, case_v, cmp_t);
				PirVal hi_v = pir_coerce_scalar(f, to_v, cmp_t);
				const char *ts = pir_scalar_type_str(f->ctx, cmp_t);
				const char *ge = pir_type_is_scalar_float(cmp_t) ? "fcmp_oge"
				               : (type_is_signed(cmp_t) ? "cmp_ge_s" : "cmp_ge_u");
				const char *le = pir_type_is_scalar_float(cmp_t) ? "fcmp_ole"
				               : (type_is_signed(cmp_t) ? "cmp_le_s" : "cmp_le_u");
				int r1 = pir_new_reg(f);
				int r2 = pir_new_reg(f);
				matched_i8 = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", r1, ge, ts, cv_v.reg, lo_v.reg);
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", r2, le, ts, cv_v.reg, hi_v.reg);
				pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", matched_i8, r1, r2);
			}
			else if (cond_type->type_kind == TYPE_SLICE)
			{
				f->ctx->need_slice_eq = true;
				PirVal ca = pir_to_addr(f, case_v);
				size_t esz = pir_type_size(cond_type->array.base);
				matched_i8 = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = call @__c3_slice_eq(%%v%d, %%v%d, %zu)\n",
				               matched_i8, cond_slot, ca.reg, esz ? esz : 1);
			}
			else if (pir_type_is_aggregate(cond_type) || pir_type_is_native_vec(cond_type))
			{
				const char *ci = pir_c_int_ty(f->ctx);
				char msig[128];
				snprintf(msig, sizeof(msig), "(%%p0: ptr, %%p1: ptr, %%p2: %s) : %s, cc \"c\", signext", f->ctx->iptr_ty, ci);
				pir_ensure_extern_c_func(f->ctx, "memcmp", msig);
				PirVal ca = pir_to_addr(f, case_v);
				int rc = pir_new_reg(f);
				matched_i8 = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = call @memcmp(%%v%d, %%v%d, %zu)\n",
				               rc, cond_slot, ca.reg, pir_type_size(cond_type));
				pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, 0\n", matched_i8, ci, rc);
			}
			else
			{
				int cv_r = pir_emit_load_scalar(f, cond_slot, cond_type, 0);
				Type *cmp_t = cond_type;
				if (cmp_t->type_kind == TYPE_BF16) cmp_t = type_float;
				else if (cmp_t->type_kind == TYPE_F128) cmp_t = type_double;
				PirVal cv_v = pir_coerce_scalar(f, (PirVal){ .reg = cv_r, .type = cond_type, .is_addr = false }, cmp_t);
				PirVal c2 = pir_coerce_scalar(f, case_v, cmp_t);
				matched_i8 = pir_new_reg(f);
				if (pir_type_is_scalar_float(cmp_t))
				{
					pir_buf_printf(&f->body_buf, "    %%v%d = fcmp_oeq.%s %%v%d, %%v%d\n",
					               matched_i8, pir_scalar_type_str(f->ctx, cmp_t), cv_v.reg, c2.reg);
				}
				else
				{
					pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, %%v%d\n",
					               matched_i8, pir_scalar_type_str(f->ctx, cmp_t), cv_v.reg, c2.reg);
				}
			}

			pir_emit_br(f, matched_i8, target, l_next);
			pir_emit_label(f, l_next);
		}
		pir_emit_jmp(f, default_lbl);
	}

	/* Emit case bodies */
	for (int i = 0; i < case_count; i++)
	{
		Ast *cs = cases[i];
		if (!cs->case_stmt.body) continue;
		int blbl = (int)(uintptr_t)cs->case_stmt.backend_block;
		pir_emit_label(f, blbl);
		pir_emit_stmt(f, cs->case_stmt.body);
		if (f->block_live) pir_emit_jmp(f, l_exit);
	}

	pir_emit_label(f, l_exit);
	f->break_lbl = old_break;
}

static void emit_nextcase_stmt(PirFunc *f, Ast *stmt)
{
	if (!f->block_live) return;
	Ast *parent = astptr(stmt->nextcase_stmt.switch_stmt);
	if (!stmt->nextcase_stmt.is_expr)
	{
		if (stmt->nextcase_stmt.defer_id) pir_emit_stmt_chain(f, stmt->nextcase_stmt.defer_id);
		Ast *target_case = parent->switch_stmt.cases[stmt->nextcase_stmt.case_number];
		int target_lbl   = (int)(uintptr_t)target_case->case_stmt.backend_block;
		pir_emit_jmp(f, target_lbl);
		return;
	}

	PirVal nv = pir_val_void();
	pir_emit_expr(f, stmt->nextcase_stmt.nextcase_value, &nv);
	if (!f->block_live) return;

	int cond_slot = (int)(uintptr_t)parent->switch_stmt.codegen.retry.var;
	int retry_lbl = (int)(uintptr_t)parent->switch_stmt.codegen.retry.block;
	Type *ct = parent->switch_stmt.cond ? pir_expr_type(exprptr(parent->switch_stmt.cond)) : nv.type;
	pir_store_value_to_slot(f, cond_slot, ct, nv);
	if (stmt->nextcase_stmt.defer_id) pir_emit_stmt_chain(f, stmt->nextcase_stmt.defer_id);
	pir_emit_jmp(f, retry_lbl);
}

static void emit_return_stmt(PirFunc *f, Ast *stmt)
{
	if (!f->block_live) return;

	PirVal ret_val = pir_val_void();
	bool has_ret   = false;
	if (stmt->return_stmt.expr)
	{
		pir_emit_expr(f, stmt->return_stmt.expr, &ret_val);
		if (!f->block_live) return;
		has_ret   = true;
		f->retval = ret_val;
	}

	int saved_fault = 0;
	if (f->ret_is_optional)
	{
		if (stmt->return_stmt.expr && type_is_optional(stmt->return_stmt.expr->type))
		{
			saved_fault = load_val_fault(f, ret_val);
			if (saved_fault == 0) saved_fault = pir_load_current_fault(f);
		}
		else if (has_ret && ret_val.type && (ret_val.type->type_kind == TYPE_ANYFAULT || ret_val.type == type_fault))
		{
			PirVal rv = pir_rvalue(f, ret_val);
			saved_fault = rv.reg;
		}
		else
		{
			saved_fault = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = const.ptr null\n", saved_fault);
		}
	}

	/* Save return value across defer cleanup if needed */
	int saved_ret_slot = 0;
	if (has_ret && !pir_type_is_zst(f->ret_lowered) &&
	    (stmt->return_stmt.cleanup || stmt->return_stmt.cleanup_fail))
	{
		if (f->ret_is_retbuf)
		{
			pir_store_value_to_slot(f, f->retbuf_reg, f->ret_lowered, ret_val);
		}
		else if (!(f->ret_lowered->type_kind == TYPE_ANYFAULT || f->ret_lowered == type_fault))
		{
			saved_ret_slot = pir_alloca_type(f, f->ret_lowered, 0);
			pir_store_value_to_slot(f, saved_ret_slot, f->ret_lowered, ret_val);
		}
	}

	emit_defer_and_fault_cleanup(f, f->ret_is_optional ? saved_fault : 0,
	                             stmt->return_stmt.cleanup, stmt->return_stmt.cleanup_fail);
	if (!f->block_live) return;

	emit_main_fini_if_needed(f);

	if (f->ret_is_retbuf)
	{
		if (has_ret && !stmt->return_stmt.cleanup && !stmt->return_stmt.cleanup_fail)
		{
			pir_store_value_to_slot(f, f->retbuf_reg, f->ret_lowered, ret_val);
		}
		else if (!has_ret)
		{
			pir_emit_zero_mem(f, f->retbuf_reg, pir_type_size(f->ret_lowered), pir_type_align(f->ret_lowered));
		}
		pir_buf_append(&f->body_buf, "    ret\n");
		f->block_live = false;
		return;
	}

	if (pir_type_is_zst(f->ret_lowered))
	{
		pir_buf_append(&f->body_buf, "    ret\n");
		f->block_live = false;
		return;
	}

	if (f->ret_lowered->type_kind == TYPE_ANYFAULT || f->ret_lowered == type_fault)
	{
		if (f->ret_is_optional && saved_fault != 0)
		{
			pir_buf_printf(&f->body_buf, "    ret %%v%d\n", saved_fault);
		}
		else if (has_ret && ret_val.reg != 0)
		{
			PirVal rv = pir_coerce_scalar(f, ret_val, type_fault);
			pir_buf_printf(&f->body_buf, "    ret %%v%d\n", rv.reg);
		}
		else
		{
			pir_buf_append(&f->body_buf, "    ret null\n");
		}
		f->block_live = false;
		return;
	}

	if (!has_ret || ret_val.reg == 0 ||
	    (ret_val.type && (ret_val.type->type_kind == TYPE_ANYFAULT || ret_val.type == type_fault)))
	{
		if (pir_type_is_native_vec(f->ret_lowered))
		{
			int zr = pir_emit_zero_val(f, f->ret_lowered);
			pir_buf_printf(&f->body_buf, "    ret %%v%d\n", zr);
		}
		else
		{
			pir_buf_printf(&f->body_buf, "    ret %s\n", pir_zero_scalar_lit(f->ctx, f->ret_lowered));
		}
		f->block_live = false;
		return;
	}

	if (saved_ret_slot != 0)
	{
		int r = pir_emit_load_scalar(f, saved_ret_slot, f->ret_lowered, 0);
		pir_buf_printf(&f->body_buf, "    ret %%v%d\n", r);
	}
	else
	{
		PirVal rv = pir_coerce_scalar(f, ret_val, f->ret_lowered);
		pir_buf_printf(&f->body_buf, "    ret %%v%d\n", rv.reg);
	}
	f->block_live = false;
}

static void emit_block_exit_stmt(PirFunc *f, Ast *stmt)
{
	if (!f->block_live) return;

	PirVal ret_val = pir_val_void();
	bool has_ret   = (stmt->return_stmt.expr != NULL);
	if (has_ret)
	{
		pir_emit_expr(f, stmt->return_stmt.expr, &ret_val);
		if (!f->block_live) return;
		f->retval = ret_val;
	}

	int target_slot  = f->macro_ret_slot;
	int target_fault = f->macro_fault_slot;
	int exit_lbl     = f->macro_exit_lbl;
	Type *target_ty  = f->macro_ret_type;

	if (stmt->return_stmt.block_exit_ref && *stmt->return_stmt.block_exit_ref)
	{
		BlockExit *exit = *stmt->return_stmt.block_exit_ref;
		int bret        = (int)(uintptr_t)exit->block_return_out;
		int blbl        = (int)(uintptr_t)exit->block_return_exit;
		int bfault      = (int)(uintptr_t)exit->block_error_var;
		Type *btype     = (Type *)exit->block_optional_exit;
		if (blbl)
		{
			exit_lbl     = blbl;
			target_slot  = bret;
			target_fault = bfault;
		}
		if (btype) target_ty = btype;
	}

	int saved_fault = 0;
	if (has_ret)
	{
		if (target_fault != 0)
		{
			if (ret_val.type && (ret_val.type->type_kind == TYPE_ANYFAULT || ret_val.type == type_fault))
			{
				PirVal rv = pir_rvalue(f, ret_val);
				saved_fault = rv.reg;
			}
			else if (ret_val.fault_reg != 0)
			{
				saved_fault = load_val_fault(f, ret_val);
				if (target_slot && target_ty) pir_store_value_to_slot(f, target_slot, target_ty, ret_val);
			}
			else if (stmt->return_stmt.expr && type_is_optional(stmt->return_stmt.expr->type))
			{
				saved_fault = pir_load_current_fault(f);
				if (target_slot && target_ty) pir_store_value_to_slot(f, target_slot, target_ty, ret_val);
			}
			else
			{
				saved_fault = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = const.ptr null\n", saved_fault);
				if (target_slot && target_ty) pir_store_value_to_slot(f, target_slot, target_ty, ret_val);
			}
			pir_emit_store_scalar(f, saved_fault, target_fault, type_fault, (size_t)f->ctx->ptr_align);
		}
		else if (target_slot && target_ty)
		{
			pir_store_value_to_slot(f, target_slot, target_ty, ret_val);
		}
	}
	else if (target_fault != 0)
	{
		pir_buf_printf(&f->body_buf, "    store.ptr null, %%v%d, align %d\n", target_fault, f->ctx->ptr_align);
	}

	emit_defer_and_fault_cleanup(f, saved_fault, stmt->return_stmt.cleanup, stmt->return_stmt.cleanup_fail);
	if (exit_lbl) pir_emit_jmp(f, exit_lbl);
	f->block_live = false;
}

void pir_emit_stmt(PirFunc *f, Ast *stmt)
{
	if (!stmt || !f->block_live) return;
	pir_emit_loc(f, stmt->loc);

	switch (stmt->ast_kind)
	{
		case AST_POISONED:
			return;
		case AST_COMPOUND_STMT:
			pir_emit_stmt_chain(f, stmt->compound_stmt.first_stmt);
			return;
		case AST_CT_COMPOUND_STMT:
			pir_emit_stmt_chain(f, stmt->ct_compound_stmt);
			return;
		case AST_DECLARE_STMT:
			pir_emit_local_decl(f, stmt->declare_stmt, NULL);
			return;
		case AST_DECLS_STMT:
		{
			FOREACH(Decl *, d, stmt->decls_stmt)
			{
				if (d) pir_emit_local_decl(f, d, NULL);
			}
			return;
		}
		case AST_EXPR_STMT:
			pir_emit_ignored_expr(f, stmt->expr_stmt);
			return;
		case AST_IF_STMT:
			emit_if_stmt(f, stmt);
			return;
		case AST_FOR_STMT:
			emit_for_stmt(f, stmt);
			return;
		case AST_FOREACH_STMT:
			emit_foreach_stmt(f, stmt);
			return;
		case AST_SWITCH_STMT:
			emit_switch_stmt(f, stmt);
			return;
		case AST_NEXTCASE_STMT:
			emit_nextcase_stmt(f, stmt);
			return;
		case AST_RETURN_STMT:
			emit_return_stmt(f, stmt);
			return;
		case AST_BLOCK_EXIT_STMT:
			emit_block_exit_stmt(f, stmt);
			return;
		case AST_BREAK_STMT:
		{
			if (stmt->contbreak_stmt.defers) pir_emit_stmt_chain(f, stmt->contbreak_stmt.defers);
			Ast *target = stmt->contbreak_stmt.ast ? astptrzero(stmt->contbreak_stmt.ast) : NULL;
			int lbl = 0;
			if (target)
			{
				if (target->ast_kind == AST_FOR_STMT || target->ast_kind == AST_FOREACH_STMT)
					lbl = (int)(uintptr_t)target->for_stmt.codegen.exit_block;
				else if (target->ast_kind == AST_IF_STMT)
					lbl = (int)(uintptr_t)target->if_stmt.codegen.break_block;
				else if (target->ast_kind == AST_SWITCH_STMT)
					lbl = (int)(uintptr_t)target->switch_stmt.codegen.exit_block;
			}
			pir_emit_jmp(f, lbl ? lbl : f->break_lbl);
			return;
		}
		case AST_CONTINUE_STMT:
		{
			if (stmt->contbreak_stmt.defers) pir_emit_stmt_chain(f, stmt->contbreak_stmt.defers);
			Ast *target = stmt->contbreak_stmt.ast ? astptrzero(stmt->contbreak_stmt.ast) : NULL;
			int lbl = 0;
			if (target && (target->ast_kind == AST_FOR_STMT || target->ast_kind == AST_FOREACH_STMT))
			{
				lbl = (int)(uintptr_t)target->for_stmt.codegen.continue_block;
			}
			pir_emit_jmp(f, lbl ? lbl : f->continue_lbl);
			return;
		}
		case AST_ASSERT_STMT:
			if (compile_asserts())
			{
				Expr *ae = exprptr(stmt->assert_stmt.expr);
				PirVal cv = pir_val_void();
				pir_emit_expr(f, ae, &cv);
				if (!f->block_live) return;
				int ci8 = pir_to_bool_i8(f, cv);
				int inv = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.i8 %%v%d, 0\n", inv, ci8);
				pir_buf_printf(&f->body_buf, "    trap_if %%v%d\n", inv);
			}
			return;
		case AST_ASM_BLOCK_STMT:
			fprintf(stderr, "c3-pir: error: inline `asm` blocks are not supported by PIR v1.0.0 (docs/PIR.md §1.3)\n");
			g_pir_bridge.had_error = true;
			return;
		case AST_NOP_STMT:
		case AST_DEFER_STMT:
			return;
		default:
			return;
	}
}

void pir_emit_stmt_chain(PirFunc *f, AstId current)
{
	while (current)
	{
		Ast *stmt = ast_next(&current);
		if (!f->block_live) continue;
		pir_emit_stmt(f, stmt);
	}
}

/* =========================================================================
 * Function Definition Emission
 * ========================================================================= */

void pir_emit_function_def(PirContext *ctx, Decl *fn)
{
	if (!fn || fn->decl_kind != DECL_FUNC || fn->is_extern || !fn->func_decl.body) return;

	Signature *sig  = &fn->func_decl.signature;
	Type *orig_ret  = typeget(sig->rtype);
	if (!pir_valid_type(orig_ret)) orig_ret = type_void;
	Type *low_ret   = pir_lower_type(orig_ret);
	bool is_opt_ret = type_is_optional(orig_ret);
	bool is_retbuf  = pir_type_is_aggregate(low_ret) && !pir_type_is_zst(low_ret);

	const char *sym = pir_decl_sym(ctx, fn);

	PirFunc f;
	memset(&f, 0, sizeof(f));
	f.ctx             = ctx;
	f.decl            = fn;
	f.sym_name        = sym;
	f.ret_type        = orig_ret;
	f.ret_lowered     = low_ret;
	f.ret_is_optional = is_opt_ret;
	f.ret_is_retbuf   = is_retbuf;
	f.block_live      = true;
	f.dbg_file_id     = -1;
	f.dbg_line        = 1;
	f.last_dbg_file   = -1;
	pir_buf_init(&f.alloca_buf);
	pir_buf_init(&f.body_buf);
	htable_init(&f.locals, 256);

	if (ctx->emit_debug_loc)
	{
		f.dbg_sp_name = pir_dbg_emit_proc(ctx, fn, sym, &f.dbg_file_id, &f.dbg_line);
	}

	/* Build function header */
	PirBuf hdr;
	pir_buf_init(&hdr);
	bool is_main = (strcmp(sym, "main") == 0);
	pir_buf_append(&hdr, ".proc ");
	if (fn->is_weak) pir_buf_append(&hdr, "weak ");
	else if (is_main || fn->is_export || fn->visibility == VISIBLE_PUBLIC) pir_buf_append(&hdr, "export ");
	pir_emit_sym(&hdr, sym);
	pir_buf_append(&hdr, " (");

	int emitted_params = 0;
	if (is_retbuf)
	{
		f.retbuf_reg = pir_new_reg(&f);
		pir_buf_printf(&hdr, "%%v%d: retbuf(@%s)", f.retbuf_reg, pir_agg_type_name(ctx, low_ret));
		emitted_params++;
	}

	int pcount = vec_size(sig->params);
	int dbg_arg_idx = 0;
	for (int i = 0; i < pcount; i++)
	{
		Decl *pd  = sig->params[i];
		Type *pt  = pir_decl_type(pd);
		if (pir_type_is_zst(pt))
		{
			/* Still create a dummy local slot if referenced */
			if (pd) pir_get_or_create_local(&f, pd);
			continue;
		}
		if (emitted_params > 0) pir_buf_append(&hdr, ", ");
		int preg = pir_new_reg(&f);
		if (pir_type_is_aggregate(pt))
		{
			pir_buf_printf(&hdr, "%%v%d: byval(@%s)", preg, pir_agg_type_name(ctx, pt));
		}
		else
		{
			pir_buf_printf(&hdr, "%%v%d: %s%s", preg, pir_scalar_type_str(ctx, pt), pir_small_int_ext_attr(ctx, pt));
		}
		emitted_params++;
		dbg_arg_idx++;

		if (pd)
		{
			PirLocalInfo *li = pir_get_or_create_local_arg(&f, pd, dbg_arg_idx);
			if (pir_type_is_aggregate(pt))
			{
				pir_emit_memcpy(&f, li->slot_reg, preg, pir_type_size(pt), pir_type_align(pt));
			}
			else
			{
				pir_emit_store_scalar(&f, preg, li->slot_reg, pt, 0);
			}
			if (li->fault_slot_reg)
			{
				pir_buf_printf(&f.body_buf, "    store.ptr null, %%v%d, align %d\n",
				               li->fault_slot_reg, ctx->ptr_align);
			}
		}
	}

	if (sig->variadic == VARIADIC_RAW)
	{
		if (emitted_params > 0) pir_buf_append(&hdr, ", ");
		pir_buf_append(&hdr, "...");
	}

	pir_buf_append(&hdr, ") : ");
	if (is_retbuf || pir_type_is_zst(low_ret))
	{
		pir_buf_append(&hdr, "void, cc \"c\"");
	}
	else
	{
		const char *rext = pir_small_int_ext_name(low_ret);
		pir_buf_printf(&hdr, "%s, cc \"c\"", pir_scalar_type_str(ctx, low_ret));
		if (rext) pir_buf_printf(&hdr, ", %s", rext);
	}
	if (fn->func_decl.signature.attrs.noreturn) pir_buf_append(&hdr, ", noreturn");
	if (fn->func_decl.attr_noinline)            pir_buf_append(&hdr, ", noinline");
	else if (fn->func_decl.attr_inline)         pir_buf_append(&hdr, ", inline");
	if (fn->attrs_resolved && fn->attrs_resolved->section)
	{
		pir_buf_append(&hdr, ", section ");
		pir_emit_quoted_bytes(&hdr, (const uint8_t *)fn->attrs_resolved->section, strlen(fn->attrs_resolved->section));
	}
	if (f.dbg_sp_name)
	{
		pir_buf_printf(&hdr, ", !dbg !%s", f.dbg_sp_name);
	}
	pir_buf_append(&hdr, "\nentry:\n");

	if (is_main)
	{
		pir_buf_append(&f.body_buf, "    call @__c3_init_runtime()\n");
	}

	pir_emit_stmt(&f, astptrzero(fn->func_decl.body));

	if (f.block_live)
	{
		if (f.ret_is_optional) pir_clear_current_fault(&f);
		emit_zero_return(&f);
	}

	pir_buf_append_n(&ctx->funcs_buf, hdr.data, hdr.len);
	if (f.alloca_buf.len > 0) pir_buf_append_n(&ctx->funcs_buf, f.alloca_buf.data, f.alloca_buf.len);
	if (f.body_buf.len > 0)   pir_buf_append_n(&ctx->funcs_buf, f.body_buf.data, f.body_buf.len);
	pir_buf_append(&ctx->funcs_buf, ".endproc\n\n");

	pir_buf_free(&hdr);
	pir_buf_free(&f.alloca_buf);
	pir_buf_free(&f.body_buf);
	pir_free_locals(&f.locals);
}
