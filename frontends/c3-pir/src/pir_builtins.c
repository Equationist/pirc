/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "pir_internal.h"

static Type *pir_atomic_float_int_type(Type *t)
{
	if (!t) return NULL;
	switch (t->type_kind)
	{
		case TYPE_F16: return type_ushort;
		case TYPE_F32: return type_uint;
		case TYPE_F64: return type_ulong;
		default:       return NULL;
	}
}

static int pir_emit_bitcast_reg(PirFunc *f, int src_reg, Type *dst_type)
{
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n",
	               r, pir_scalar_type_str(f->ctx, dst_type), src_reg);
	return r;
}

static int pir_load_vec_elem(PirFunc *f, int base_ptr, Type *elem_t, size_t idx);
static void pir_store_vec_elem(PirFunc *f, int base_ptr, Type *elem_t, size_t idx, int val_reg);

static int pir_vec_get_lane(PirFunc *f, PirVal vec_val, Type *vec_t, Type *elem_t, size_t idx)
{
	if (pir_type_is_native_vec(vec_t))
	{
		PirVal vr = pir_coerce_scalar(f, vec_val, vec_t);
		int r = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %zu\n",
		               r, pir_native_vec_str(vec_t), vr.reg, idx);
		return r;
	}
	PirVal va = pir_to_addr(f, vec_val);
	return pir_load_vec_elem(f, va.reg, elem_t, idx);
}

static PirVal pir_finish_vec_slot(PirFunc *f, int dst_slot, Type *rt)
{
	PirVal res = { .reg = dst_slot, .type = rt, .is_addr = true };
	return pir_type_is_native_vec(rt) ? pir_rvalue(f, res) : res;
}

static void emit_libm_unary(PirFunc *f, const char *fn_f64, const char *fn_f32, Type *rt, PirVal a0, PirVal *out)
{
	rt = pir_lower_type(rt);
	if (pir_type_is_vec_or_arr(rt))
	{
		Type *et   = pir_lower_type(rt->array.base);
		size_t len = (size_t)rt->array.len;
		PirVal src = pir_type_is_native_vec(rt) ? pir_coerce_scalar(f, a0, rt) : pir_to_addr(f, a0);
		int dst    = pir_alloca_type(f, rt, 0);
		for (size_t i = 0; i < len; i++)
		{
			int lane = pir_vec_get_lane(f, src, rt, et, i);
			PirVal lr = pir_val_void();
			emit_libm_unary(f, fn_f64, fn_f32, et, (PirVal){ .reg = lane, .type = et, .is_addr = false }, &lr);
			pir_store_vec_elem(f, dst, et, i, lr.reg);
		}
		if (out) *out = pir_finish_vec_slot(f, dst, rt);
		return;
	}

	bool is_f32 = (rt->type_kind == TYPE_F32 || rt->type_kind == TYPE_F16 || rt->type_kind == TYPE_BF16);
	const char *fn = is_f32 ? fn_f32 : fn_f64;
	Type *call_t   = is_f32 ? type_float : type_double;
	const char *ts = is_f32 ? "f32" : "f64";

	char sig[96];
	snprintf(sig, sizeof(sig), "(%%p0: %s) : %s, cc \"c\"", ts, ts);
	pir_ensure_extern_c_func(f->ctx, fn, sig);

	PirVal arg = pir_coerce_scalar(f, a0, call_t);
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = call @%s(%%v%d)\n", r, fn, arg.reg);
	PirVal res = { .reg = r, .type = call_t, .is_addr = false };
	if (rt != call_t) res = pir_coerce_scalar(f, res, rt);
	if (out) *out = res;
}

static void emit_libm_binary(PirFunc *f, const char *fn_f64, const char *fn_f32, Type *rt, PirVal a0, PirVal a1, PirVal *out)
{
	rt = pir_lower_type(rt);
	if (pir_type_is_vec_or_arr(rt))
	{
		Type *et   = pir_lower_type(rt->array.base);
		size_t len = (size_t)rt->array.len;
		bool a0_vec = pir_valid_type(a0.type) && pir_type_is_vec_or_arr(a0.type);
		bool a1_vec = pir_valid_type(a1.type) && pir_type_is_vec_or_arr(a1.type);
		Type *t0 = a0_vec ? pir_lower_type(a0.type) : et;
		Type *t1 = a1_vec ? pir_lower_type(a1.type) : et;
		Type *e0 = a0_vec ? pir_lower_type(t0->array.base) : et;
		Type *e1 = a1_vec ? pir_lower_type(t1->array.base) : et;
		PirVal s0 = a0_vec ? (pir_type_is_native_vec(t0) ? pir_coerce_scalar(f, a0, t0) : pir_to_addr(f, a0))
		                   : pir_coerce_scalar(f, a0, et);
		PirVal s1 = a1_vec ? (pir_type_is_native_vec(t1) ? pir_coerce_scalar(f, a1, t1) : pir_to_addr(f, a1))
		                   : pir_coerce_scalar(f, a1, et);
		int dst = pir_alloca_type(f, rt, 0);
		for (size_t i = 0; i < len; i++)
		{
			PirVal l0 = a0_vec ? (PirVal){ .reg = pir_vec_get_lane(f, s0, t0, e0, i), .type = e0, .is_addr = false } : s0;
			PirVal l1 = a1_vec ? (PirVal){ .reg = pir_vec_get_lane(f, s1, t1, e1, i), .type = e1, .is_addr = false } : s1;
			PirVal lr = pir_val_void();
			emit_libm_binary(f, fn_f64, fn_f32, et, l0, l1, &lr);
			pir_store_vec_elem(f, dst, et, i, lr.reg);
		}
		if (out) *out = pir_finish_vec_slot(f, dst, rt);
		return;
	}

	bool is_f32 = (rt->type_kind == TYPE_F32 || rt->type_kind == TYPE_F16 || rt->type_kind == TYPE_BF16);
	const char *fn = is_f32 ? fn_f32 : fn_f64;
	Type *call_t   = is_f32 ? type_float : type_double;
	const char *ts = is_f32 ? "f32" : "f64";

	char sig[96];
	snprintf(sig, sizeof(sig), "(%%p0: %s, %%p1: %s) : %s, cc \"c\"", ts, ts, ts);
	pir_ensure_extern_c_func(f->ctx, fn, sig);

	PirVal x0 = pir_coerce_scalar(f, a0, call_t);
	PirVal x1 = pir_coerce_scalar(f, a1, call_t);
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = call @%s(%%v%d, %%v%d)\n", r, fn, x0.reg, x1.reg);
	PirVal res = { .reg = r, .type = call_t, .is_addr = false };
	if (rt != call_t) res = pir_coerce_scalar(f, res, rt);
	if (out) *out = res;
}

static void emit_libm_to_int(PirFunc *f, const char *fn_f64, const char *fn_f32, Type *rt, PirVal a0, PirVal *out)
{
	rt = pir_lower_type(rt);
	if (pir_type_is_vec_or_arr(rt))
	{
		Type *et   = pir_lower_type(rt->array.base);
		Type *at   = pir_valid_type(a0.type) ? pir_lower_type(a0.type) : rt;
		Type *aet  = pir_type_is_vec_or_arr(at) ? pir_lower_type(at->array.base) : at;
		size_t len = (size_t)rt->array.len;
		PirVal src = pir_type_is_native_vec(at) ? pir_coerce_scalar(f, a0, at) : pir_to_addr(f, a0);
		int dst    = pir_alloca_type(f, rt, 0);
		for (size_t i = 0; i < len; i++)
		{
			int lane = pir_vec_get_lane(f, src, at, aet, i);
			PirVal lr = pir_val_void();
			emit_libm_to_int(f, fn_f64, fn_f32, et, (PirVal){ .reg = lane, .type = aet, .is_addr = false }, &lr);
			pir_store_vec_elem(f, dst, et, i, lr.reg);
		}
		if (out) *out = pir_finish_vec_slot(f, dst, rt);
		return;
	}

	Type *st = pir_valid_type(a0.type) ? pir_lower_type(a0.type) : type_double;
	bool is_f32 = (st->type_kind == TYPE_F32 || st->type_kind == TYPE_F16 || st->type_kind == TYPE_BF16);
	const char *fn = is_f32 ? fn_f32 : fn_f64;
	Type *call_t   = is_f32 ? type_float : type_double;
	const char *ts = is_f32 ? "f32" : "f64";

	char sig[96];
	snprintf(sig, sizeof(sig), "(%%p0: %s) : i64, cc \"c\"", ts);
	pir_ensure_extern_c_func(f->ctx, fn, sig);

	PirVal arg = pir_coerce_scalar(f, a0, call_t);
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = call @%s(%%v%d)\n", r, fn, arg.reg);
	PirVal res = pir_coerce_scalar(f, (PirVal){ .reg = r, .type = type_long, .is_addr = false }, rt);
	if (out) *out = res;
}

static int pir_load_vec_elem(PirFunc *f, int base_ptr, Type *elem_t, size_t idx)
{
	size_t esz = pir_type_size(elem_t);
	int ep = pir_emit_ptr_offset(f, base_ptr, (int64_t)(idx * esz));
	return pir_emit_load_scalar(f, ep, elem_t, pir_type_align(elem_t));
}

static void pir_store_vec_elem(PirFunc *f, int base_ptr, Type *elem_t, size_t idx, int val_reg)
{
	size_t esz = pir_type_size(elem_t);
	int ep = pir_emit_ptr_offset(f, base_ptr, (int64_t)(idx * esz));
	pir_emit_store_scalar(f, val_reg, ep, elem_t, pir_type_align(elem_t));
}

static int pir_emit_const_int(PirFunc *f, Type *t, int64_t val)
{
	int r = pir_new_reg(f);
	if (pir_type_is_native_vec(t))
	{
		pir_buf_printf(&f->body_buf, "    %%v%d = splat.%s %" PRId64 "\n", r, pir_native_vec_str(t), val);
	}
	else
	{
		pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %" PRId64 "\n", r, pir_scalar_type_str(f->ctx, t), val);
	}
	return r;
}

static int pir_emit_scalar_unary_op(PirFunc *f, const char *op, Type *t, int a_reg)
{
	t = pir_lower_type(t);
	if (t->type_kind == TYPE_BF16)
	{
		Type *wt = type_float;
		PirVal av = pir_coerce_scalar(f, (PirVal){ .reg = a_reg, .type = t, .is_addr = false }, wt);
		int wr = pir_emit_scalar_unary_op(f, op, wt, av.reg);
		return pir_coerce_scalar(f, (PirVal){ .reg = wr, .type = wt, .is_addr = false }, t).reg;
	}
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n", r, op, pir_scalar_type_str(f->ctx, t), a_reg);
	return r;
}

static int pir_emit_scalar_binary_op(PirFunc *f, const char *op, Type *t, int a_reg, int b_reg)
{
	t = pir_lower_type(t);
	if (t->type_kind == TYPE_BF16)
	{
		Type *wt = type_float;
		PirVal av = pir_coerce_scalar(f, (PirVal){ .reg = a_reg, .type = t, .is_addr = false }, wt);
		PirVal bv = pir_coerce_scalar(f, (PirVal){ .reg = b_reg, .type = t, .is_addr = false }, wt);
		int wr = pir_emit_scalar_binary_op(f, op, wt, av.reg, bv.reg);
		return pir_coerce_scalar(f, (PirVal){ .reg = wr, .type = wt, .is_addr = false }, t).reg;
	}
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", r, op, pir_scalar_type_str(f->ctx, t), a_reg, b_reg);
	return r;
}

static int pir_emit_scalar_fma(PirFunc *f, Type *t, int a_reg, int b_reg, int c_reg)
{
	t = pir_lower_type(t);
	if (t->type_kind == TYPE_BF16)
	{
		Type *wt = type_float;
		PirVal av = pir_coerce_scalar(f, (PirVal){ .reg = a_reg, .type = t, .is_addr = false }, wt);
		PirVal bv = pir_coerce_scalar(f, (PirVal){ .reg = b_reg, .type = t, .is_addr = false }, wt);
		PirVal cv = pir_coerce_scalar(f, (PirVal){ .reg = c_reg, .type = t, .is_addr = false }, wt);
		int wr = pir_emit_scalar_fma(f, wt, av.reg, bv.reg, cv.reg);
		return pir_coerce_scalar(f, (PirVal){ .reg = wr, .type = wt, .is_addr = false }, t).reg;
	}
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = fma.%s %%v%d, %%v%d, %%v%d\n",
	               r, pir_scalar_type_str(f->ctx, t), a_reg, b_reg, c_reg);
	return r;
}

static int pir_emit_scalar_sat_mul(PirFunc *f, Type *t, int a_reg, int b_reg)
{
	const char *ts = pir_scalar_type_str(f->ctx, t);
	bool is_s = type_is_signed(t);
	int res = pir_new_reg(f);
	int ovf = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d, %%v%d = %s.%s %%v%d, %%v%d\n",
	               res, ovf, is_s ? "mul_ovf_s" : "mul_ovf_u", ts, a_reg, b_reg);
	if (!is_s)
	{
		int maxv = pir_new_reg(f);
		int out  = pir_new_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = const.%s -1\n", maxv, ts);
		pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", out, ts, ovf, maxv, res);
		return out;
	}
	/* Signed saturation: if (a ^ b) < 0 -> MIN else MAX */
	int x    = pir_emit_scalar_binary_op(f, "xor", t, a_reg, b_reg);
	int neg  = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = cmp_lt_s.%s %%v%d, 0\n", neg, ts, x);
	int bits = (int)(pir_type_size(t) * 8);
	int one  = pir_new_reg(f);
	int minv = pir_new_reg(f);
	int maxv = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = const.%s 1\n", one, ts);
	pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %d\n", minv, ts, one, bits - 1);
	pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, 1\n", maxv, ts, minv);
	int sat  = pir_new_reg(f);
	int out  = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", sat, ts, neg, minv, maxv);
	pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", out, ts, ovf, sat, res);
	return out;
}

static const char *atomic_ord_from_arg(Expr **args, int idx, int num_args, const char *def_ord)
{
	if (idx >= num_args || !args[idx] || args[idx]->expr_kind != EXPR_CONST) return def_ord;
	int64_t ord = 0;
	if (args[idx]->const_expr.const_kind == CONST_INTEGER) ord = int_to_i64(args[idx]->const_expr.ixx);
	else if (args[idx]->const_expr.const_kind == CONST_ENUM) ord = args[idx]->const_expr.enum_val->enum_constant.inner_ordinal;
	else return def_ord;
	switch (ord)
	{
		case 0: return "relaxed"; /* NOT_ATOMIC -> relaxed */
		case 1: return "relaxed"; /* UNORDERED */
		case 2: return "relaxed"; /* RELAXED */
		case 3: return "acquire"; /* ACQUIRE */
		case 4: return "release"; /* RELEASE */
		case 5: return "acq_rel"; /* ACQUIRE_RELEASE */
		case 6: return "seq_cst"; /* SEQ_CONSISTENT */
		default: return def_ord;
	}
}

void pir_emit_builtin_call(PirFunc *f, Expr *expr, PirVal *out)
{
	Expr *bfn          = expr->call_expr.function ? exprptrzero(expr->call_expr.function) : NULL;
	BuiltinFunction bi = (bfn && bfn->expr_kind == EXPR_BUILTIN) ? bfn->builtin_expr.builtin : BUILTIN_TRAP;
	Expr **args        = expr->call_expr.arguments;
	int nargs          = vec_size(args);
	Type *rt           = pir_expr_type(expr);

	/* Evaluate arguments eagerly (skip compile-time/const-only extra args safely) */
	PirVal *av = nargs > 0 ? (PirVal *)calloc((size_t)nargs, sizeof(PirVal)) : NULL;
	for (int i = 0; i < nargs; i++)
	{
		if (args[i] && args[i]->expr_kind != EXPR_TYPEINFO)
		{
			pir_emit_expr(f, args[i], &av[i]);
			if (!f->block_live)
			{
				free(av);
				if (out) *out = pir_val_void();
				return;
			}
		}
	}

	switch (bi)
	{
		case BUILTIN_TRAP:
			pir_buf_append(&f->body_buf, "    trap\n");
			f->block_live = false;
			if (out) *out = pir_val_void();
			break;
		case BUILTIN_UNREACHABLE:
			pir_buf_append(&f->body_buf, "    unreachable\n");
			f->block_live = false;
			if (out) *out = pir_val_void();
			break;
		case BUILTIN_BREAKPOINT:
			if (out) *out = pir_val_void();
			break;
		case BUILTIN_PREFETCH:
			if (out) *out = pir_val_void();
			break;
		case BUILTIN_EXPECT:
		case BUILTIN_EXPECT_WITH_PROBABILITY:
			if (nargs >= 1 && out) *out = av[0];
			break;
		case BUILTIN_SYSCLOCK:
		{
			int r = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = const.%s 0\n", r, pir_scalar_type_str(f->ctx, rt));
			if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
			break;
		}
		case BUILTIN_FRAMEADDRESS:
		case BUILTIN_RETURNADDRESS:
		{
			int r = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = const.ptr null\n", r);
			if (out) *out = (PirVal){ .reg = r, .type = type_voidptr, .is_addr = false };
			break;
		}
		case BUILTIN_ANY_MAKE:
		{
			int slot = pir_alloca_type(f, type_any, (size_t)f->ctx->ptr_align);
			PirVal pv = nargs >= 1 ? pir_coerce_scalar(f, av[0], type_voidptr) : pir_val_void();
			PirVal tv = nargs >= 2 ? pir_coerce_scalar(f, av[1], type_typeid) : pir_val_void();
			if (pv.reg) pir_emit_store_scalar(f, pv.reg, slot, type_voidptr, (size_t)f->ctx->ptr_align);
			else pir_buf_printf(&f->body_buf, "    store.ptr null, %%v%d, align %d\n", slot, f->ctx->ptr_align);
			int tp = pir_emit_ptr_offset(f, slot, f->ctx->ptr_bytes);
			if (tv.reg) pir_emit_store_scalar(f, tv.reg, tp, type_typeid, (size_t)f->ctx->ptr_align);
			else pir_buf_printf(&f->body_buf, "    store.ptr null, %%v%d, align %d\n", tp, f->ctx->ptr_align);
			if (out) *out = (PirVal){ .reg = slot, .type = type_any, .is_addr = true };
			break;
		}
		case BUILTIN_MEMCOPY:
		case BUILTIN_MEMCOPY_INLINE:
		case BUILTIN_MEMMOVE:
		{
			if (nargs >= 3)
			{
				PirVal dst = pir_coerce_scalar(f, av[0], type_voidptr);
				PirVal src = pir_coerce_scalar(f, av[1], type_voidptr);
				PirVal len = pir_coerce_scalar(f, av[2], type_usz);
				bool is_vol = (nargs >= 4 && args[3] && args[3]->expr_kind == EXPR_CONST && args[3]->const_expr.b);
				const char *op = (bi == BUILTIN_MEMMOVE) ? "memmove" : "memcpy";
				pir_buf_printf(&f->body_buf, "    %s %%v%d, %%v%d, %%v%d, align 1%s\n",
				               op, dst.reg, src.reg, len.reg, is_vol ? " [volatile]" : "");
			}
			if (out) *out = pir_val_void();
			break;
		}
		case BUILTIN_MEMSET:
		case BUILTIN_MEMSET_INLINE:
		{
			if (nargs >= 3)
			{
				PirVal dst = pir_coerce_scalar(f, av[0], type_voidptr);
				PirVal val = pir_coerce_scalar(f, av[1], type_char);
				PirVal len = pir_coerce_scalar(f, av[2], type_usz);
				bool is_vol = (nargs >= 4 && args[3] && args[3]->expr_kind == EXPR_CONST && args[3]->const_expr.b);
				pir_buf_printf(&f->body_buf, "    memset %%v%d, %%v%d, %%v%d, align 1%s\n",
				               dst.reg, val.reg, len.reg, is_vol ? " [volatile]" : "");
			}
			if (out) *out = pir_val_void();
			break;
		}
		case BUILTIN_VOLATILE_LOAD:
		{
			if (nargs >= 1)
			{
				PirVal p = pir_coerce_scalar(f, av[0], type_voidptr);
				if (pir_type_is_aggregate(rt))
				{
					int slot = pir_alloca_type(f, rt, 0);
					pir_buf_printf(&f->body_buf, "    memcpy %%v%d, %%v%d, %zu, align %zu [volatile]\n",
					               slot, p.reg, pir_type_size(rt), pir_type_align(rt));
					if (out) *out = (PirVal){ .reg = slot, .type = rt, .is_addr = true };
				}
				else
				{
					int r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %zu [volatile]\n",
					               r, pir_scalar_type_str(f->ctx, rt), p.reg, pir_type_align(rt));
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
			}
			break;
		}
		case BUILTIN_VOLATILE_STORE:
		{
			if (nargs >= 2)
			{
				PirVal p = pir_coerce_scalar(f, av[0], type_voidptr);
				Type *vt = pir_expr_type(args[1]);
				if (pir_type_is_aggregate(vt))
				{
					PirVal sa = pir_to_addr(f, av[1]);
					pir_buf_printf(&f->body_buf, "    memcpy %%v%d, %%v%d, %zu, align %zu [volatile]\n",
					               p.reg, sa.reg, pir_type_size(vt), pir_type_align(vt));
				}
				else
				{
					PirVal v = pir_coerce_scalar(f, av[1], vt);
					pir_buf_printf(&f->body_buf, "    store.%s %%v%d, %%v%d, align %zu [volatile]\n",
					               pir_scalar_type_str(f->ctx, vt), v.reg, p.reg, pir_type_align(vt));
				}
			}
			if (out) *out = pir_val_void();
			break;
		}
		case BUILTIN_UNALIGNED_LOAD:
		{
			if (nargs >= 1)
			{
				PirVal p = pir_coerce_scalar(f, av[0], type_voidptr);
				if (pir_type_is_aggregate(rt))
				{
					int slot = pir_alloca_type(f, rt, 0);
					pir_emit_memcpy(f, slot, p.reg, pir_type_size(rt), 1);
					if (out) *out = (PirVal){ .reg = slot, .type = rt, .is_addr = true };
				}
				else
				{
					int r = pir_emit_load_scalar(f, p.reg, rt, 1);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
			}
			break;
		}
		case BUILTIN_UNALIGNED_STORE:
		{
			if (nargs >= 2)
			{
				PirVal p = pir_coerce_scalar(f, av[0], type_voidptr);
				Type *vt = pir_expr_type(args[1]);
				if (pir_type_is_aggregate(vt))
				{
					PirVal sa = pir_to_addr(f, av[1]);
					pir_emit_memcpy(f, p.reg, sa.reg, pir_type_size(vt), 1);
				}
				else
				{
					PirVal v = pir_coerce_scalar(f, av[1], vt);
					pir_emit_store_scalar(f, v.reg, p.reg, vt, 1);
				}
			}
			if (out) *out = pir_val_void();
			break;
		}
		case BUILTIN_ATOMIC_LOAD:
		{
			if (nargs >= 1)
			{
				PirVal p = pir_coerce_scalar(f, av[0], type_voidptr);
				const char *ord = atomic_ord_from_arg(args, 2, nargs, "seq_cst");
				if (strcmp(ord, "release") == 0 || strcmp(ord, "acq_rel") == 0) ord = "seq_cst";
				Type *it = pir_atomic_float_int_type(rt);
				Type *at = it ? it : rt;
				int raw = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = atomic_load.%s %%v%d [%s]\n",
				               raw, pir_scalar_type_str(f->ctx, at), p.reg, ord);
				int r = it ? pir_emit_bitcast_reg(f, raw, rt) : raw;
				if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
			}
			break;
		}
		case BUILTIN_ATOMIC_STORE:
		{
			if (nargs >= 2)
			{
				PirVal p = pir_coerce_scalar(f, av[0], type_voidptr);
				Type *vt = pir_expr_type(args[1]);
				PirVal v = pir_coerce_scalar(f, av[1], vt);
				const char *ord = atomic_ord_from_arg(args, 3, nargs, "seq_cst");
				if (strcmp(ord, "acquire") == 0 || strcmp(ord, "acq_rel") == 0) ord = "seq_cst";
				Type *it = pir_atomic_float_int_type(vt);
				Type *at = it ? it : vt;
				int val_reg = it ? pir_emit_bitcast_reg(f, v.reg, it) : v.reg;
				pir_buf_printf(&f->body_buf, "    atomic_store.%s %%v%d, %%v%d [%s]\n",
				               pir_scalar_type_str(f->ctx, at), val_reg, p.reg, ord);
			}
			if (out) *out = pir_val_void();
			break;
		}
		case BUILTIN_ATOMIC_FETCH_ADD:
		case BUILTIN_ATOMIC_FETCH_SUB:
		case BUILTIN_ATOMIC_FETCH_AND:
		case BUILTIN_ATOMIC_FETCH_OR:
		case BUILTIN_ATOMIC_FETCH_XOR:
		case BUILTIN_ATOMIC_FETCH_NAND:
		case BUILTIN_ATOMIC_FETCH_EXCHANGE:
		case BUILTIN_ATOMIC_FETCH_MAX:
		case BUILTIN_ATOMIC_FETCH_MIN:
		case BUILTIN_ATOMIC_FETCH_INC_WRAP:
		case BUILTIN_ATOMIC_FETCH_DEC_WRAP:
		{
			if (nargs >= 2)
			{
				PirVal p = pir_coerce_scalar(f, av[0], type_voidptr);
				const char *ord = atomic_ord_from_arg(args, 3, nargs, "seq_cst");
				const char *fail_ord = (strcmp(ord, "release") == 0) ? "relaxed"
				                     : (strcmp(ord, "acq_rel") == 0) ? "acquire" : ord;
				const char *load_ord = (strcmp(ord, "release") == 0 || strcmp(ord, "acq_rel") == 0) ? "relaxed" : ord;
				Type *flt_it = pir_atomic_float_int_type(rt);

				if (bi == BUILTIN_ATOMIC_FETCH_INC_WRAP || bi == BUILTIN_ATOMIC_FETCH_DEC_WRAP)
				{
					/* Unsigned wrapping atomic inc/dec via CAS loop */
					PirVal v = pir_coerce_scalar(f, av[1], rt);
					const char *ts = pir_scalar_type_str(f->ctx, rt);
					int cur_slot = pir_alloca_type(f, rt, pir_type_align(rt));
					int init_v = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = atomic_load.%s %%v%d [%s]\n",
					               init_v, ts, p.reg, load_ord);
					pir_emit_store_scalar(f, init_v, cur_slot, rt, 0);

					int l_loop = pir_new_lbl(f), l_done = pir_new_lbl(f);
					pir_emit_jmp(f, l_loop);
					pir_emit_label(f, l_loop);
					int exp_v = pir_emit_load_scalar(f, cur_slot, rt, 0);
					int new_v = pir_new_reg(f);
					if (bi == BUILTIN_ATOMIC_FETCH_INC_WRAP)
					{
						int ge = pir_new_reg(f), inc = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ge_u.%s %%v%d, %%v%d\n", ge, ts, exp_v, v.reg);
						pir_buf_printf(&f->body_buf, "    %%v%d = add.%s %%v%d, 1\n", inc, ts, exp_v);
						pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, 0, %%v%d\n", new_v, ts, ge, inc);
					}
					else
					{
						int is_z = pir_new_reg(f), gt = pir_new_reg(f), wrap = pir_new_reg(f), dec = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, 0\n", is_z, ts, exp_v);
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_gt_u.%s %%v%d, %%v%d\n", gt, ts, exp_v, v.reg);
						pir_buf_printf(&f->body_buf, "    %%v%d = or.i8 %%v%d, %%v%d\n", wrap, is_z, gt);
						pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, 1\n", dec, ts, exp_v);
						pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", new_v, ts, wrap, v.reg, dec);
					}
					int old_v = pir_new_reg(f), ok = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d, %%v%d = atomic_cmpxchg.%s %%v%d, %%v%d, %%v%d [%s, %s]\n",
					               old_v, ok, ts, p.reg, exp_v, new_v, ord, fail_ord);
					pir_emit_store_scalar(f, old_v, cur_slot, rt, 0);
					pir_emit_br(f, ok, l_done, l_loop);
					pir_emit_label(f, l_done);
					int res = pir_emit_load_scalar(f, cur_slot, rt, 0);
					if (out) *out = (PirVal){ .reg = res, .type = rt, .is_addr = false };
					break;
				}

				if (flt_it && bi != BUILTIN_ATOMIC_FETCH_EXCHANGE)
				{
					/* Float atomic fetch_{add,sub,min,max} lowered via integer atomic_cmpxchg CAS loop */
					PirVal v = pir_coerce_scalar(f, av[1], rt);
					const char *its = pir_scalar_type_str(f->ctx, flt_it);
					const char *fts = pir_scalar_type_str(f->ctx, rt);
					const char *fop = (bi == BUILTIN_ATOMIC_FETCH_ADD) ? "fadd"
					                : (bi == BUILTIN_ATOMIC_FETCH_SUB) ? "fsub"
					                : (bi == BUILTIN_ATOMIC_FETCH_MAX) ? "fmax" : "fmin";
					int cur_slot = pir_alloca_type(f, flt_it, pir_type_align(flt_it));
					int init_i = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = atomic_load.%s %%v%d [%s]\n",
					               init_i, its, p.reg, load_ord);
					pir_emit_store_scalar(f, init_i, cur_slot, flt_it, 0);

					int l_loop = pir_new_lbl(f), l_done = pir_new_lbl(f);
					pir_emit_jmp(f, l_loop);
					pir_emit_label(f, l_loop);
					int exp_i = pir_emit_load_scalar(f, cur_slot, flt_it, 0);
					int exp_f = pir_emit_bitcast_reg(f, exp_i, rt);
					int new_f = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", new_f, fop, fts, exp_f, v.reg);
					int new_i = pir_emit_bitcast_reg(f, new_f, flt_it);
					int old_i = pir_new_reg(f), ok = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d, %%v%d = atomic_cmpxchg.%s %%v%d, %%v%d, %%v%d [%s, %s]\n",
					               old_i, ok, its, p.reg, exp_i, new_i, ord, fail_ord);
					pir_emit_store_scalar(f, old_i, cur_slot, flt_it, 0);
					pir_emit_br(f, ok, l_done, l_loop);
					pir_emit_label(f, l_done);
					int res_i = pir_emit_load_scalar(f, cur_slot, flt_it, 0);
					int res_f = pir_emit_bitcast_reg(f, res_i, rt);
					if (out) *out = (PirVal){ .reg = res_f, .type = rt, .is_addr = false };
					break;
				}

				const char *op = "add";
				switch (bi)
				{
					case BUILTIN_ATOMIC_FETCH_ADD:      op = "add"; break;
					case BUILTIN_ATOMIC_FETCH_SUB:      op = "sub"; break;
					case BUILTIN_ATOMIC_FETCH_AND:      op = "and"; break;
					case BUILTIN_ATOMIC_FETCH_OR:       op = "or"; break;
					case BUILTIN_ATOMIC_FETCH_XOR:      op = "xor"; break;
					case BUILTIN_ATOMIC_FETCH_NAND:     op = "nand"; break;
					case BUILTIN_ATOMIC_FETCH_EXCHANGE: op = "xchg"; break;
					case BUILTIN_ATOMIC_FETCH_MAX:      op = type_is_signed(rt) ? "max_s" : "max_u"; break;
					case BUILTIN_ATOMIC_FETCH_MIN:      op = type_is_signed(rt) ? "min_s" : "min_u"; break;
					default: break;
				}
				if (pir_type_is_ptr_like(rt) && bi != BUILTIN_ATOMIC_FETCH_EXCHANGE)
				{
					/* PIR only permits atomic_rmw.xchg on ptr; route add/sub/etc. via iptr */
					PirVal vi = pir_coerce_scalar(f, av[1], type_uptr);
					int old_i = pir_new_reg(f);
					int r     = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = atomic_rmw.%s.%s %%v%d, %%v%d [%s]\n",
					               old_i, op, f->ctx->iptr_ty, p.reg, vi.reg, ord);
					pir_buf_printf(&f->body_buf, "    %%v%d = inttoptr.ptr %%v%d\n", r, old_i);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
				else
				{
					PirVal v = pir_coerce_scalar(f, av[1], rt);
					Type *it = (bi == BUILTIN_ATOMIC_FETCH_EXCHANGE) ? flt_it : NULL;
					Type *at = it ? it : rt;
					int val_reg = it ? pir_emit_bitcast_reg(f, v.reg, it) : v.reg;
					int raw = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = atomic_rmw.%s.%s %%v%d, %%v%d [%s]\n",
					               raw, op, pir_scalar_type_str(f->ctx, at), p.reg, val_reg, ord);
					int r = it ? pir_emit_bitcast_reg(f, raw, rt) : raw;
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
			}
			break;
		}
		case BUILTIN_COMPARE_EXCHANGE:
		{
			if (nargs >= 3)
			{
				PirVal p   = pir_coerce_scalar(f, av[0], type_voidptr);
				PirVal exp = pir_coerce_scalar(f, av[1], rt);
				PirVal des = pir_coerce_scalar(f, av[2], rt);
				int old_r  = pir_new_reg(f);
				int ok_r   = pir_new_reg(f);
				Type *it   = pir_atomic_float_int_type(rt);
				Type *at   = it ? it : rt;
				int exp_r  = it ? pir_emit_bitcast_reg(f, exp.reg, it) : exp.reg;
				int des_r  = it ? pir_emit_bitcast_reg(f, des.reg, it) : des.reg;
				pir_buf_printf(&f->body_buf, "    %%v%d, %%v%d = atomic_cmpxchg.%s %%v%d, %%v%d, %%v%d [seq_cst, seq_cst]\n",
				               old_r, ok_r, pir_scalar_type_str(f->ctx, at), p.reg, exp_r, des_r);
				int res = it ? pir_emit_bitcast_reg(f, old_r, rt) : old_r;
				if (out) *out = (PirVal){ .reg = res, .type = rt, .is_addr = false };
			}
			break;
		}
		case BUILTIN_FENCE:
			pir_buf_append(&f->body_buf, "    fence [seq_cst]\n");
			if (out) *out = pir_val_void();
			break;

		case BUILTIN_ABS:
		{
			if (nargs >= 1)
			{
				if (pir_type_is_native_vec(rt))
				{
					Type *et = pir_lower_type(rt->array.base);
					PirVal a = pir_coerce_scalar(f, av[0], rt);
					const char *op = pir_type_is_scalar_float(et) ? "fabs" : "abs";
					int r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n", r, op, pir_native_vec_str(rt), a.reg);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
				else if (pir_type_is_vec_or_arr(rt))
				{
					Type *et = pir_lower_type(rt->array.base);
					int dst  = pir_alloca_type(f, rt, 0);
					PirVal a = pir_to_addr(f, av[0]);
					const char *op = pir_type_is_scalar_float(et) ? "fabs" : "abs";
					for (size_t i = 0; i < (size_t)rt->array.len; i++)
					{
						int v = pir_load_vec_elem(f, a.reg, et, i);
						int r = pir_emit_scalar_unary_op(f, op, et, v);
						pir_store_vec_elem(f, dst, et, i, r);
					}
					if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
				}
				else
				{
					PirVal a = pir_coerce_scalar(f, av[0], rt);
					const char *op = pir_type_is_scalar_float(rt) ? "fabs" : "abs";
					int r = pir_emit_scalar_unary_op(f, op, rt, a.reg);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
			}
			break;
		}
		case BUILTIN_MIN:
		case BUILTIN_MAX:
		{
			if (nargs >= 2)
			{
				bool is_min = (bi == BUILTIN_MIN);
				if (pir_type_is_native_vec(rt))
				{
					Type *et = pir_lower_type(rt->array.base);
					PirVal a = pir_coerce_scalar(f, av[0], rt);
					PirVal b = pir_coerce_scalar(f, av[1], rt);
					const char *op = pir_type_is_scalar_float(et) ? (is_min ? "fmin" : "fmax")
					               : (type_is_signed(et) ? (is_min ? "min_s" : "max_s") : (is_min ? "min_u" : "max_u"));
					int r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", r, op, pir_native_vec_str(rt), a.reg, b.reg);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
				else if (pir_type_is_vec_or_arr(rt))
				{
					Type *et = pir_lower_type(rt->array.base);
					int dst  = pir_alloca_type(f, rt, 0);
					PirVal a = pir_to_addr(f, av[0]);
					PirVal b = pir_to_addr(f, av[1]);
					const char *op = pir_type_is_scalar_float(et) ? (is_min ? "fmin" : "fmax")
					               : (type_is_signed(et) ? (is_min ? "min_s" : "max_s") : (is_min ? "min_u" : "max_u"));
					for (size_t i = 0; i < (size_t)rt->array.len; i++)
					{
						int va = pir_load_vec_elem(f, a.reg, et, i);
						int vb = pir_load_vec_elem(f, b.reg, et, i);
						int r  = pir_emit_scalar_binary_op(f, op, et, va, vb);
						pir_store_vec_elem(f, dst, et, i, r);
					}
					if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
				}
				else
				{
					PirVal a = pir_coerce_scalar(f, av[0], rt);
					PirVal b = pir_coerce_scalar(f, av[1], rt);
					const char *op = pir_type_is_scalar_float(rt) ? (is_min ? "fmin" : "fmax")
					               : (type_is_signed(rt) ? (is_min ? "min_s" : "max_s") : (is_min ? "min_u" : "max_u"));
					int r = pir_emit_scalar_binary_op(f, op, rt, a.reg, b.reg);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
			}
			break;
		}
		case BUILTIN_SQRT:
		case BUILTIN_FLOOR:
		case BUILTIN_CEIL:
		case BUILTIN_TRUNC:
		case BUILTIN_ROUND:
		{
			const char *op = (bi == BUILTIN_SQRT) ? "fsqrt" : (bi == BUILTIN_FLOOR) ? "floor"
			               : (bi == BUILTIN_CEIL) ? "ceil" : (bi == BUILTIN_TRUNC) ? "ftrunc" : "round";
			if (nargs >= 1)
			{
				if (pir_type_is_native_vec(rt))
				{
					PirVal a = pir_coerce_scalar(f, av[0], rt);
					int r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n", r, op, pir_native_vec_str(rt), a.reg);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
				else if (pir_type_is_vec_or_arr(rt))
				{
					Type *et = pir_lower_type(rt->array.base);
					int dst  = pir_alloca_type(f, rt, 0);
					PirVal a = pir_to_addr(f, av[0]);
					for (size_t i = 0; i < (size_t)rt->array.len; i++)
					{
						int v = pir_load_vec_elem(f, a.reg, et, i);
						int r = pir_emit_scalar_unary_op(f, op, et, v);
						pir_store_vec_elem(f, dst, et, i, r);
					}
					if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
				}
				else
				{
					PirVal a = pir_coerce_scalar(f, av[0], rt);
					int r = pir_emit_scalar_unary_op(f, op, rt, a.reg);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
			}
			break;
		}
		case BUILTIN_FMA:
		case BUILTIN_FMULADD:
		{
			if (nargs >= 3)
			{
				if (pir_type_is_native_vec(rt))
				{
					PirVal a = pir_coerce_scalar(f, av[0], rt);
					PirVal b = pir_coerce_scalar(f, av[1], rt);
					PirVal c = pir_coerce_scalar(f, av[2], rt);
					int r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = fma.%s %%v%d, %%v%d, %%v%d\n",
					               r, pir_native_vec_str(rt), a.reg, b.reg, c.reg);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
				else if (pir_type_is_vec_or_arr(rt))
				{
					Type *et = pir_lower_type(rt->array.base);
					int dst  = pir_alloca_type(f, rt, 0);
					PirVal a = pir_to_addr(f, av[0]);
					PirVal b = pir_to_addr(f, av[1]);
					PirVal c = pir_to_addr(f, av[2]);
					for (size_t i = 0; i < (size_t)rt->array.len; i++)
					{
						int va = pir_load_vec_elem(f, a.reg, et, i);
						int vb = pir_load_vec_elem(f, b.reg, et, i);
						int vc = pir_load_vec_elem(f, c.reg, et, i);
						int r  = pir_emit_scalar_fma(f, et, va, vb, vc);
						pir_store_vec_elem(f, dst, et, i, r);
					}
					if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
				}
				else
				{
					PirVal a = pir_coerce_scalar(f, av[0], rt);
					PirVal b = pir_coerce_scalar(f, av[1], rt);
					PirVal c = pir_coerce_scalar(f, av[2], rt);
					int r    = pir_emit_scalar_fma(f, rt, a.reg, b.reg, c.reg);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
			}
			break;
		}
		case BUILTIN_SIN:      emit_libm_unary(f, "sin", "sinf", rt, av[0], out); break;
		case BUILTIN_COS:      emit_libm_unary(f, "cos", "cosf", rt, av[0], out); break;
		case BUILTIN_TAN:      emit_libm_unary(f, "tan", "tanf", rt, av[0], out); break;
		case BUILTIN_ASIN:     emit_libm_unary(f, "asin", "asinf", rt, av[0], out); break;
		case BUILTIN_ACOS:     emit_libm_unary(f, "acos", "acosf", rt, av[0], out); break;
		case BUILTIN_ATAN:     emit_libm_unary(f, "atan", "atanf", rt, av[0], out); break;
		case BUILTIN_SINH:     emit_libm_unary(f, "sinh", "sinhf", rt, av[0], out); break;
		case BUILTIN_COSH:     emit_libm_unary(f, "cosh", "coshf", rt, av[0], out); break;
		case BUILTIN_TANH:     emit_libm_unary(f, "tanh", "tanhf", rt, av[0], out); break;
		case BUILTIN_EXP:      emit_libm_unary(f, "exp", "expf", rt, av[0], out); break;
		case BUILTIN_EXP2:     emit_libm_unary(f, "exp2", "exp2f", rt, av[0], out); break;
		case BUILTIN_EXP10:
		{
			int ten_r = pir_new_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = const.f64 ", ten_r);
			pir_emit_float_bits(&f->body_buf, 10.0, TYPE_F64);
			pir_buf_append_char(&f->body_buf, '\n');
			PirVal ten_v = { .reg = ten_r, .type = type_double, .is_addr = false };
			emit_libm_binary(f, "pow", "powf", rt, ten_v, av[0], out);
			break;
		}
		case BUILTIN_LOG:      emit_libm_unary(f, "log", "logf", rt, av[0], out); break;
		case BUILTIN_LOG2:     emit_libm_unary(f, "log2", "log2f", rt, av[0], out); break;
		case BUILTIN_LOG10:    emit_libm_unary(f, "log10", "log10f", rt, av[0], out); break;
		case BUILTIN_RINT:
		case BUILTIN_NEARBYINT:
		case BUILTIN_ROUNDEVEN: emit_libm_unary(f, "rint", "rintf", rt, av[0], out); break;
		case BUILTIN_LRINT:
		case BUILTIN_LLRINT:   emit_libm_to_int(f, "llrint", "llrintf", rt, av[0], out); break;
		case BUILTIN_LROUND:
		case BUILTIN_LLROUND:  emit_libm_to_int(f, "llround", "llroundf", rt, av[0], out); break;
		case BUILTIN_POW:      emit_libm_binary(f, "pow", "powf", rt, av[0], av[1], out); break;
		case BUILTIN_COPYSIGN: emit_libm_binary(f, "copysign", "copysignf", rt, av[0], av[1], out); break;
		case BUILTIN_POW_INT:
		{
			emit_libm_binary(f, "pow", "powf", rt, av[0], av[1], out);
			break;
		}

		case BUILTIN_CTLZ:
		case BUILTIN_CTTZ:
		case BUILTIN_POPCOUNT:
		case BUILTIN_BSWAP:
		case BUILTIN_BITREVERSE:
		{
			const char *op = (bi == BUILTIN_CTLZ) ? "clz" : (bi == BUILTIN_CTTZ) ? "ctz"
			               : (bi == BUILTIN_POPCOUNT) ? "popcnt" : (bi == BUILTIN_BSWAP) ? "bswap" : "bitrev";
			if (nargs >= 1)
			{
				Type *at = pir_expr_type(args[0]);
				if (pir_type_is_native_vec(rt))
				{
					Type *et       = pir_lower_type(rt->array.base);
					const char *vs = pir_native_vec_str(rt);
					PirVal a       = pir_coerce_scalar(f, av[0], rt);
					int cur        = 0;
					for (size_t i = 0; i < (size_t)rt->array.len; i++)
					{
						int v = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %zu\n", v, vs, a.reg, i);
						int r = (bi == BUILTIN_BSWAP && pir_type_size(et) == 1) ? v : pir_emit_scalar_unary_op(f, op, et, v);
						int nx = pir_new_reg(f);
						if (i == 0) pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s undef, %%v%d, 0\n", nx, vs, r);
						else        pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s %%v%d, %%v%d, %zu\n", nx, vs, cur, r, i);
						cur = nx;
					}
					if (out) *out = (PirVal){ .reg = cur, .type = rt, .is_addr = false };
				}
				else if (pir_type_is_vec_or_arr(rt))
				{
					Type *et = pir_lower_type(rt->array.base);
					int dst  = pir_alloca_type(f, rt, 0);
					PirVal a = pir_to_addr(f, av[0]);
					for (size_t i = 0; i < (size_t)rt->array.len; i++)
					{
						int v = pir_load_vec_elem(f, a.reg, et, i);
						int r = (bi == BUILTIN_BSWAP && pir_type_size(et) == 1) ? v : pir_emit_scalar_unary_op(f, op, et, v);
						pir_store_vec_elem(f, dst, et, i, r);
					}
					if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
				}
				else
				{
					PirVal a = pir_coerce_scalar(f, av[0], at);
					int r;
					if (bi == BUILTIN_BSWAP && pir_type_size(at) == 1)
					{
						r = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = copy.i8 %%v%d\n", r, a.reg);
					}
					else
					{
						r = pir_emit_scalar_unary_op(f, op, at, a.reg);
					}
					PirVal rv = pir_coerce_scalar(f, (PirVal){ .reg = r, .type = at, .is_addr = false }, rt);
					if (out) *out = rv;
				}
			}
			break;
		}
		case BUILTIN_FSHL:
		case BUILTIN_FSHR:
		{
			if (nargs >= 3)
			{
				if (pir_type_is_vec_or_arr(rt) && !pir_type_is_native_vec(rt))
				{
					Type *et = pir_lower_type(rt->array.base);
					int dst  = pir_alloca_type(f, rt, 0);
					PirVal a = pir_to_addr(f, av[0]);
					PirVal b = pir_to_addr(f, av[1]);
					PirVal s = pir_to_addr(f, av[2]);
					const char *ets = pir_scalar_type_str(f->ctx, et);
					int bits = (int)(pir_type_size(et) * 8);
					for (size_t i = 0; i < (size_t)rt->array.len; i++)
					{
						int va = pir_load_vec_elem(f, a.reg, et, i);
						int vb = pir_load_vec_elem(f, b.reg, et, i);
						int vs = pir_load_vec_elem(f, s.reg, et, i);
						int mask = pir_emit_const_int(f, et, bits - 1);
						int sh = pir_new_reg(f), inv = pir_new_reg(f), zchk = pir_new_reg(f);
						int bw = pir_emit_const_int(f, et, bits);
						int p1 = pir_new_reg(f), p2 = pir_new_reg(f), comb = pir_new_reg(f), r = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", sh, ets, vs, mask);
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, 0\n", zchk, ets, sh);
						pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %%v%d\n", inv, ets, bw, sh);
						if (bi == BUILTIN_FSHL)
						{
							pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %%v%d\n", p1, ets, va, sh);
							pir_buf_printf(&f->body_buf, "    %%v%d = shr.%s %%v%d, %%v%d\n", p2, ets, vb, inv);
							pir_buf_printf(&f->body_buf, "    %%v%d = or.%s %%v%d, %%v%d\n", comb, ets, p1, p2);
							pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", r, ets, zchk, va, comb);
						}
						else
						{
							pir_buf_printf(&f->body_buf, "    %%v%d = shr.%s %%v%d, %%v%d\n", p1, ets, vb, sh);
							pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %%v%d\n", p2, ets, va, inv);
							pir_buf_printf(&f->body_buf, "    %%v%d = or.%s %%v%d, %%v%d\n", comb, ets, p1, p2);
							pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", r, ets, zchk, vb, comb);
						}
						pir_store_vec_elem(f, dst, et, i, r);
					}
					if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
					break;
				}
				PirVal a = pir_coerce_scalar(f, av[0], rt);
				PirVal b = pir_coerce_scalar(f, av[1], rt);
				PirVal s = pir_coerce_scalar(f, av[2], rt);
				bool is_nvec = pir_type_is_native_vec(rt);
				Type *et     = is_nvec ? pir_lower_type(rt->array.base) : rt;
				const char *ts = pir_scalar_type_str(f->ctx, rt);
				int bits = (int)(pir_type_size(et) * 8);
				int mask = pir_emit_const_int(f, rt, bits - 1);
				int sh   = pir_new_reg(f);
				int inv  = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", sh, ts, s.reg, mask);
				int r = pir_new_reg(f);
				if (a.reg == b.reg)
				{
					pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n",
					               r, (bi == BUILTIN_FSHL) ? "rotl" : "rotr", ts, a.reg, sh);
				}
				else
				{
					int zchk = pir_new_reg(f);
					int bw   = pir_emit_const_int(f, rt, bits);
					if (is_nvec)
					{
						int zv = pir_emit_const_int(f, rt, 0);
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, %%v%d\n", zchk, ts, sh, zv);
					}
					else
					{
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, 0\n", zchk, ts, sh);
					}
					pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %%v%d\n", inv, ts, bw, sh);
					int p1 = pir_new_reg(f), p2 = pir_new_reg(f), comb = pir_new_reg(f);
					if (bi == BUILTIN_FSHL)
					{
						pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %%v%d\n", p1, ts, a.reg, sh);
						pir_buf_printf(&f->body_buf, "    %%v%d = shr.%s %%v%d, %%v%d\n", p2, ts, b.reg, inv);
						pir_buf_printf(&f->body_buf, "    %%v%d = or.%s %%v%d, %%v%d\n", comb, ts, p1, p2);
						pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", r, ts, zchk, a.reg, comb);
					}
					else
					{
						pir_buf_printf(&f->body_buf, "    %%v%d = shr.%s %%v%d, %%v%d\n", p1, ts, b.reg, sh);
						pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %%v%d\n", p2, ts, a.reg, inv);
						pir_buf_printf(&f->body_buf, "    %%v%d = or.%s %%v%d, %%v%d\n", comb, ts, p1, p2);
						pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", r, ts, zchk, b.reg, comb);
					}
				}
				if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
			}
			break;
		}
		case BUILTIN_OVERFLOW_ADD:
		case BUILTIN_OVERFLOW_SUB:
		case BUILTIN_OVERFLOW_MUL:
		{
			/* $$overflow_op(a, b, &out) -> bool */
			if (nargs >= 3)
			{
				Type *at = pir_expr_type(args[0]);
				PirVal a = pir_coerce_scalar(f, av[0], at);
				PirVal b = pir_coerce_scalar(f, av[1], at);
				PirVal p = pir_coerce_scalar(f, av[2], type_voidptr);
				bool is_s = type_is_signed(at);
				const char *op = (bi == BUILTIN_OVERFLOW_ADD) ? (is_s ? "add_ovf_s" : "add_ovf_u")
				               : (bi == BUILTIN_OVERFLOW_SUB) ? (is_s ? "sub_ovf_s" : "sub_ovf_u")
				                                              : (is_s ? "mul_ovf_s" : "mul_ovf_u");
				int res = pir_new_reg(f);
				int ovf = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d, %%v%d = %s.%s %%v%d, %%v%d\n",
				               res, ovf, op, pir_scalar_type_str(f->ctx, at), a.reg, b.reg);
				pir_emit_store_scalar(f, res, p.reg, at, 0);
				if (out) *out = (PirVal){ .reg = ovf, .type = type_bool, .is_addr = false };
			}
			break;
		}
		case BUILTIN_SAT_ADD:
		case BUILTIN_SAT_SUB:
		case BUILTIN_SAT_MUL:
		case BUILTIN_SAT_SHL:
		{
			if (nargs >= 2)
			{
				bool is_nvec = pir_type_is_native_vec(rt);
				bool is_aggv = pir_type_is_vec_or_arr(rt) && !is_nvec;
				Type *et     = (is_nvec || is_aggv) ? pir_lower_type(rt->array.base) : rt;
				bool is_s    = type_is_signed(et);
				if (is_aggv || (is_nvec && bi == BUILTIN_SAT_MUL))
				{
					/* Scalarize non-native aggregate vectors and sat_mul on native vectors (mul_ovf is scalar-only) */
					int dst  = pir_alloca_type(f, rt, 0);
					PirVal a = pir_to_addr(f, av[0]);
					PirVal b = pir_to_addr(f, av[1]);
					const char *ets = pir_scalar_type_str(f->ctx, et);
					int bits = (int)(pir_type_size(et) * 8);
					for (size_t i = 0; i < (size_t)rt->array.len; i++)
					{
						int va = pir_load_vec_elem(f, a.reg, et, i);
						int vb = pir_load_vec_elem(f, b.reg, et, i);
						int lr = 0;
						if (bi == BUILTIN_SAT_ADD || bi == BUILTIN_SAT_SUB)
						{
							const char *op = (bi == BUILTIN_SAT_ADD) ? (is_s ? "add_sat_s" : "add_sat_u")
							                                         : (is_s ? "sub_sat_s" : "sub_sat_u");
							lr = pir_emit_scalar_binary_op(f, op, et, va, vb);
						}
						else if (bi == BUILTIN_SAT_MUL)
						{
							lr = pir_emit_scalar_sat_mul(f, et, va, vb);
						}
						else
						{
							int sh_res = pir_emit_scalar_binary_op(f, "shl", et, va, vb);
							int back   = pir_emit_scalar_binary_op(f, is_s ? "sar" : "shr", et, sh_res, vb);
							int mismatch = pir_new_reg(f), big_sh = pir_new_reg(f), ovf = pir_new_reg(f);
							int nonzero = pir_new_reg(f), real_ovf = pir_new_reg(f), sat_val = pir_new_reg(f);
							pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, %%v%d\n", mismatch, ets, back, va);
							pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ge_u.%s %%v%d, %d\n", big_sh, ets, vb, bits);
							pir_buf_printf(&f->body_buf, "    %%v%d = or.i8 %%v%d, %%v%d\n", ovf, mismatch, big_sh);
							pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, 0\n", nonzero, ets, va);
							pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", real_ovf, ovf, nonzero);
							if (is_s)
							{
								int neg = pir_new_reg(f), one = pir_emit_const_int(f, et, 1);
								int minv = pir_new_reg(f), maxv = pir_new_reg(f);
								pir_buf_printf(&f->body_buf, "    %%v%d = cmp_lt_s.%s %%v%d, 0\n", neg, ets, va);
								pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %d\n", minv, ets, one, bits - 1);
								pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, 1\n", maxv, ets, minv);
								pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", sat_val, ets, neg, minv, maxv);
							}
							else
							{
								sat_val = pir_emit_const_int(f, et, -1);
							}
							lr = pir_new_reg(f);
							pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", lr, ets, real_ovf, sat_val, sh_res);
						}
						pir_store_vec_elem(f, dst, et, i, lr);
					}
					PirVal resv = { .reg = dst, .type = rt, .is_addr = true };
					if (out) *out = is_nvec ? pir_rvalue(f, resv) : resv;
					break;
				}
				PirVal a = pir_coerce_scalar(f, av[0], rt);
				PirVal b = pir_coerce_scalar(f, av[1], rt);
				int r = 0;
				if (bi == BUILTIN_SAT_ADD || bi == BUILTIN_SAT_SUB)
				{
					const char *op = (bi == BUILTIN_SAT_ADD) ? (is_s ? "add_sat_s" : "add_sat_u")
					                                         : (is_s ? "sub_sat_s" : "sub_sat_u");
					r = pir_emit_scalar_binary_op(f, op, rt, a.reg, b.reg);
				}
				else if (bi == BUILTIN_SAT_MUL)
				{
					r = pir_emit_scalar_sat_mul(f, rt, a.reg, b.reg);
				}
				else
				{
					/* sat_shl (scalar or native vector) */
					const char *ts = pir_scalar_type_str(f->ctx, rt);
					const char *ms = is_nvec ? pir_vec_mask_str(rt) : "i8";
					int bits = (int)(pir_type_size(et) * 8);
					int sh_res = pir_emit_scalar_binary_op(f, "shl", rt, a.reg, b.reg);
					int back   = pir_emit_scalar_binary_op(f, is_s ? "sar" : "shr", rt, sh_res, b.reg);
					int mismatch = pir_new_reg(f);
					int big_sh   = pir_new_reg(f);
					int ovf      = pir_new_reg(f);
					int nonzero  = pir_new_reg(f);
					int real_ovf = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, %%v%d\n", mismatch, ts, back, a.reg);
					if (is_nvec)
					{
						int bw = pir_emit_const_int(f, rt, bits);
						int zv = pir_emit_const_int(f, rt, 0);
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ge_u.%s %%v%d, %%v%d\n", big_sh, ts, b.reg, bw);
						pir_buf_printf(&f->body_buf, "    %%v%d = or.%s %%v%d, %%v%d\n", ovf, ms, mismatch, big_sh);
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, %%v%d\n", nonzero, ts, a.reg, zv);
						pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", real_ovf, ms, ovf, nonzero);
					}
					else
					{
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ge_u.%s %%v%d, %d\n", big_sh, ts, b.reg, bits);
						pir_buf_printf(&f->body_buf, "    %%v%d = or.i8 %%v%d, %%v%d\n", ovf, mismatch, big_sh);
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, 0\n", nonzero, ts, a.reg);
						pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", real_ovf, ovf, nonzero);
					}
					int sat_val = 0;
					if (is_s)
					{
						int neg  = pir_new_reg(f);
						int one  = pir_emit_const_int(f, rt, 1);
						int minv = pir_new_reg(f), maxv = pir_new_reg(f);
						if (is_nvec)
						{
							int zv  = pir_emit_const_int(f, rt, 0);
							int sbv = pir_emit_const_int(f, rt, bits - 1);
							pir_buf_printf(&f->body_buf, "    %%v%d = cmp_lt_s.%s %%v%d, %%v%d\n", neg, ts, a.reg, zv);
							pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %%v%d\n", minv, ts, one, sbv);
							pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %%v%d\n", maxv, ts, minv, one);
						}
						else
						{
							pir_buf_printf(&f->body_buf, "    %%v%d = cmp_lt_s.%s %%v%d, 0\n", neg, ts, a.reg);
							pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %d\n", minv, ts, one, bits - 1);
							pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, 1\n", maxv, ts, minv);
						}
						sat_val = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", sat_val, ts, neg, minv, maxv);
					}
					else
					{
						sat_val = pir_emit_const_int(f, rt, -1);
					}
					r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", r, ts, real_ovf, sat_val, sh_res);
				}
				if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
			}
			break;
		}
		case BUILTIN_EXACT_ADD:
		case BUILTIN_EXACT_SUB:
		case BUILTIN_EXACT_MUL:
		case BUILTIN_EXACT_DIV:
		case BUILTIN_EXACT_MOD:
		case BUILTIN_EXACT_NEG:
		{
			bool is_nvec = pir_type_is_native_vec(rt);
			bool is_aggv = pir_type_is_vec_or_arr(rt) && !is_nvec;
			Type *et     = (is_nvec || is_aggv) ? pir_lower_type(rt->array.base) : rt;
			bool is_s    = type_is_signed(et);
			bool is_flt  = pir_type_is_scalar_float(et);
			if (bi == BUILTIN_EXACT_NEG && nargs >= 1)
			{
				const char *op = is_flt ? "fneg" : "neg";
				if (is_aggv)
				{
					int dst  = pir_alloca_type(f, rt, 0);
					PirVal a = pir_to_addr(f, av[0]);
					for (size_t i = 0; i < (size_t)rt->array.len; i++)
					{
						int va = pir_load_vec_elem(f, a.reg, et, i);
						int lr = pir_emit_scalar_unary_op(f, op, et, va);
						pir_store_vec_elem(f, dst, et, i, lr);
					}
					if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
				}
				else
				{
					PirVal a = pir_coerce_scalar(f, av[0], rt);
					int r = pir_emit_scalar_unary_op(f, op, rt, a.reg);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
			}
			else if (nargs >= 2)
			{
				if (bi == BUILTIN_EXACT_MOD && is_flt)
				{
					emit_libm_binary(f, "fmod", "fmodf", rt, av[0], av[1], out);
				}
				else
				{
					const char *op = (bi == BUILTIN_EXACT_ADD) ? (is_flt ? "fadd" : "add")
					               : (bi == BUILTIN_EXACT_SUB) ? (is_flt ? "fsub" : "sub")
					               : (bi == BUILTIN_EXACT_MUL) ? (is_flt ? "fmul" : "mul")
					               : (bi == BUILTIN_EXACT_DIV) ? (is_flt ? "fdiv" : (is_s ? "div_s" : "div_u"))
					                                           : (is_s ? "rem_s" : "rem_u");
					if (is_aggv)
					{
						int dst  = pir_alloca_type(f, rt, 0);
						PirVal a = pir_to_addr(f, av[0]);
						PirVal b = pir_to_addr(f, av[1]);
						for (size_t i = 0; i < (size_t)rt->array.len; i++)
						{
							int va = pir_load_vec_elem(f, a.reg, et, i);
							int vb = pir_load_vec_elem(f, b.reg, et, i);
							int lr = pir_emit_scalar_binary_op(f, op, et, va, vb);
							pir_store_vec_elem(f, dst, et, i, lr);
						}
						if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
					}
					else
					{
						PirVal a = pir_coerce_scalar(f, av[0], rt);
						PirVal b = pir_coerce_scalar(f, av[1], rt);
						int r = pir_emit_scalar_binary_op(f, op, rt, a.reg, b.reg);
						if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
					}
				}
			}
			break;
		}
		case BUILTIN_SELECT:
		{
			if (nargs >= 3)
			{
				if (pir_type_is_native_vec(rt))
				{
					const char *vs  = pir_native_vec_str(rt);
					const char *ms  = pir_vec_mask_str(rt);
					Type *me        = pir_vec_mask_elem_type(rt);
					const char *mes = pir_scalar_type_str(f->ctx, me);
					Type *mvt       = pir_lower_type(av[0].type);
					int mask_reg    = 0;
					if (pir_type_is_native_vec(mvt))
					{
						const char *mvs = pir_native_vec_str(mvt);
						PirVal mv       = pir_rvalue(f, av[0]);
						int z           = pir_emit_zero_val(f, mvt);
						int nz          = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, %%v%d\n", nz, mvs, mv.reg, z);
						if (strcmp(mvs, ms) != 0)
						{
							mask_reg = pir_new_reg(f);
							pir_buf_printf(&f->body_buf, "    %%v%d = icvt_s.%s %%v%d\n", mask_reg, ms, nz);
						}
						else
						{
							mask_reg = nz;
						}
					}
					else
					{
						PirVal ma = pir_to_addr(f, av[0]);
						Type *mt  = pir_lower_type(mvt->array.base);
						for (size_t i = 0; i < (size_t)rt->array.len; i++)
						{
							int vm    = pir_load_vec_elem(f, ma.reg, mt, i);
							int ci    = pir_to_bool_i8(f, (PirVal){ .reg = vm, .type = mt, .is_addr = false });
							PirVal zi = pir_coerce_scalar(f, (PirVal){ .reg = ci, .type = type_char, .is_addr = false }, me);
							int neg_r = pir_new_reg(f);
							int nx    = pir_new_reg(f);
							pir_buf_printf(&f->body_buf, "    %%v%d = neg.%s %%v%d\n", neg_r, mes, zi.reg);
							if (i == 0) pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s undef, %%v%d, 0\n", nx, ms, neg_r);
							else        pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s %%v%d, %%v%d, %zu\n", nx, ms, mask_reg, neg_r, i);
							mask_reg = nx;
						}
					}
					PirVal a = pir_coerce_scalar(f, av[1], rt);
					PirVal b = pir_coerce_scalar(f, av[2], rt);
					int r    = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", r, vs, mask_reg, a.reg, b.reg);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
				else if (pir_type_is_vec_or_arr(rt))
				{
					Type *et = pir_lower_type(rt->array.base);
					int dst  = pir_alloca_type(f, rt, 0);
					PirVal m = pir_to_addr(f, av[0]);
					PirVal a = pir_to_addr(f, av[1]);
					PirVal b = pir_to_addr(f, av[2]);
					Type *mt = pir_lower_type(av[0].type->array.base);
					for (size_t i = 0; i < (size_t)rt->array.len; i++)
					{
						int vm = pir_load_vec_elem(f, m.reg, mt, i);
						int ci = pir_to_bool_i8(f, (PirVal){ .reg = vm, .type = mt, .is_addr = false });
						int va = pir_load_vec_elem(f, a.reg, et, i);
						int vb = pir_load_vec_elem(f, b.reg, et, i);
						int r  = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n",
						               r, pir_scalar_type_str(f->ctx, et), ci, va, vb);
						pir_store_vec_elem(f, dst, et, i, r);
					}
					if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
				}
				else
				{
					int ci = pir_to_bool_i8(f, av[0]);
					PirVal a = pir_coerce_scalar(f, av[1], rt);
					PirVal b = pir_coerce_scalar(f, av[2], rt);
					int r    = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n",
					               r, pir_scalar_type_str(f->ctx, rt), ci, a.reg, b.reg);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
			}
			break;
		}
		case BUILTIN_SWIZZLE:
		case BUILTIN_SWIZZLE2:
		{
			if (pir_type_is_vec_or_arr(rt) && nargs >= 2)
			{
				bool is2    = (bi == BUILTIN_SWIZZLE2);
				Type *et    = pir_lower_type(rt->array.base);
				Type *at    = pir_lower_type(av[0].type);
				size_t alen = (size_t)at->array.len;
				size_t rlen = (size_t)rt->array.len;
				int base_i  = is2 ? 2 : 1;

				if (pir_type_is_native_vec(rt))
				{
					const char *rvs = pir_native_vec_str(rt);
					bool can_shuffle = pir_type_is_native_vec(at) && strcmp(pir_native_vec_str(at), rvs) == 0;
					int64_t idxs[64];
					if (rlen > 64) can_shuffle = false;
					for (size_t i = 0; i < rlen && i < 64; i++)
					{
						int64_t idx = 0;
						if (base_i + (int)i < nargs && args[base_i + (int)i]->expr_kind == EXPR_CONST)
						{
							idx = int_to_i64(args[base_i + (int)i]->const_expr.ixx);
						}
						idxs[i] = idx;
						if (idx < 0 || (size_t)idx >= 2 * alen) can_shuffle = false;
					}
					if (can_shuffle)
					{
						PirVal va = pir_coerce_scalar(f, av[0], rt);
						PirVal vb = is2 ? pir_coerce_scalar(f, av[1], rt) : va;
						int r = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = shuffle.%s %%v%d, %%v%d [", r, rvs, va.reg, vb.reg);
						for (size_t i = 0; i < rlen; i++)
						{
							if (i > 0) pir_buf_append(&f->body_buf, ", ");
							pir_buf_printf(&f->body_buf, "%" PRId64, idxs[i]);
						}
						pir_buf_append(&f->body_buf, "]\n");
						if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
						break;
					}
					/* Build native vector lane-by-lane via extract/load + insert */
					bool src_nv = pir_type_is_native_vec(at);
					const char *avs = src_nv ? pir_native_vec_str(at) : NULL;
					PirVal va = src_nv ? pir_coerce_scalar(f, av[0], at) : pir_to_addr(f, av[0]);
					PirVal vb = is2 ? (src_nv ? pir_coerce_scalar(f, av[1], at) : pir_to_addr(f, av[1])) : va;
					int cur = 0;
					for (size_t i = 0; i < rlen; i++)
					{
						int64_t idx = (i < 64) ? idxs[i] : 0;
						if (i >= 64 && base_i + (int)i < nargs && args[base_i + (int)i]->expr_kind == EXPR_CONST)
						{
							idx = int_to_i64(args[base_i + (int)i]->const_expr.ixx);
						}
						int v;
						if (idx < 0)
						{
							v = pir_emit_zero_val(f, et);
						}
						else if (src_nv)
						{
							v = pir_new_reg(f);
							if ((size_t)idx < alen)
								pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %zu\n", v, avs, va.reg, (size_t)idx);
							else
								pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %zu\n", v, avs, vb.reg, (size_t)idx - alen);
						}
						else if ((size_t)idx < alen)
						{
							v = pir_load_vec_elem(f, va.reg, et, (size_t)idx);
						}
						else
						{
							v = pir_load_vec_elem(f, vb.reg, et, (size_t)idx - alen);
						}
						int nx = pir_new_reg(f);
						if (i == 0) pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s undef, %%v%d, 0\n", nx, rvs, v);
						else        pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s %%v%d, %%v%d, %zu\n", nx, rvs, cur, v, i);
						cur = nx;
					}
					if (out) *out = (PirVal){ .reg = cur, .type = rt, .is_addr = false };
					break;
				}

				int dst  = pir_alloca_type(f, rt, 0);
				PirVal a = pir_to_addr(f, av[0]);
				PirVal b = is2 ? pir_to_addr(f, av[1]) : a;
				for (size_t i = 0; i < rlen; i++)
				{
					int64_t idx = 0;
					if (base_i + (int)i < nargs && args[base_i + (int)i]->expr_kind == EXPR_CONST)
					{
						idx = int_to_i64(args[base_i + (int)i]->const_expr.ixx);
					}
					int v;
					if (idx < 0)
					{
						v = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %s\n",
						               v, pir_scalar_type_str(f->ctx, et), pir_zero_scalar_lit(f->ctx, et));
					}
					else if ((size_t)idx < alen)
					{
						v = pir_load_vec_elem(f, a.reg, et, (size_t)idx);
					}
					else
					{
						v = pir_load_vec_elem(f, b.reg, et, (size_t)idx - alen);
					}
					pir_store_vec_elem(f, dst, et, i, v);
				}
				if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
			}
			break;
		}
		case BUILTIN_REDUCE_ADD:
		case BUILTIN_REDUCE_FADD:
		case BUILTIN_REDUCE_MUL:
		case BUILTIN_REDUCE_FMUL:
		case BUILTIN_REDUCE_AND:
		case BUILTIN_REDUCE_OR:
		case BUILTIN_REDUCE_XOR:
		case BUILTIN_REDUCE_MIN:
		case BUILTIN_REDUCE_MAX:
		{
			bool has_init = (bi == BUILTIN_REDUCE_FADD || bi == BUILTIN_REDUCE_FMUL) && nargs >= 2;
			/* sema_builtins swaps (vec, init) -> (init, vec) for reduce_fadd/reduce_fmul */
			PirVal vec_v = (has_init && pir_type_is_vec_or_arr(av[1].type)) ? av[1] : av[0];
			PirVal ini_v = (has_init && pir_type_is_vec_or_arr(av[1].type)) ? av[0] : (nargs >= 2 ? av[1] : pir_val_void());
			if (nargs >= 1 && pir_type_is_vec_or_arr(vec_v.type))
			{
				Type *vt   = pir_lower_type(vec_v.type);
				Type *et   = pir_lower_type(vt->array.base);
				size_t len = (size_t)vt->array.len;
				bool is_nv = pir_type_is_native_vec(vt);
				const char *vs = is_nv ? pir_native_vec_str(vt) : NULL;
				PirVal a   = is_nv ? pir_coerce_scalar(f, vec_v, vt) : pir_to_addr(f, vec_v);
				bool is_flt = pir_type_is_scalar_float(et);
				bool is_s   = type_is_signed(et);
				const char *op = "add";
				switch (bi)
				{
					case BUILTIN_REDUCE_ADD:
					case BUILTIN_REDUCE_FADD: op = is_flt ? "fadd" : "add"; break;
					case BUILTIN_REDUCE_MUL:
					case BUILTIN_REDUCE_FMUL: op = is_flt ? "fmul" : "mul"; break;
					case BUILTIN_REDUCE_AND:  op = "and"; break;
					case BUILTIN_REDUCE_OR:   op = "or"; break;
					case BUILTIN_REDUCE_XOR:  op = "xor"; break;
					case BUILTIN_REDUCE_MIN:  op = is_flt ? "fmin" : (is_s ? "min_s" : "min_u"); break;
					case BUILTIN_REDUCE_MAX:  op = is_flt ? "fmax" : (is_s ? "max_s" : "max_u"); break;
					default: break;
				}
				int acc = 0;
				size_t start = 0;
				if (has_init)
				{
					acc = pir_coerce_scalar(f, ini_v, et).reg;
				}
				else if (len > 0)
				{
					if (is_nv)
					{
						acc = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, 0\n", acc, vs, a.reg);
					}
					else
					{
						acc = pir_load_vec_elem(f, a.reg, et, 0);
					}
					start = 1;
				}
				for (size_t i = start; i < len; i++)
				{
					int v;
					if (is_nv)
					{
						v = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %zu\n", v, vs, a.reg, i);
					}
					else
					{
						v = pir_load_vec_elem(f, a.reg, et, i);
					}
					acc = pir_emit_scalar_binary_op(f, op, et, acc, v);
				}
				if (out) *out = pir_coerce_scalar(f, (PirVal){ .reg = acc, .type = et, .is_addr = false }, rt);
			}
			break;
		}
		case BUILTIN_VECCOMPLT:
		case BUILTIN_VECCOMPLE:
		case BUILTIN_VECCOMPGT:
		case BUILTIN_VECCOMPGE:
		case BUILTIN_VECCOMPEQ:
		case BUILTIN_VECCOMPNE:
		{
			if (nargs >= 2 && pir_type_is_vec_or_arr(rt))
			{
				Type *vt     = pir_lower_type(av[0].type);
				Type *et     = pir_lower_type(vt->array.base);
				Type *ret_et = pir_lower_type(rt->array.base);
				size_t len   = (size_t)rt->array.len;
				bool is_flt  = pir_type_is_scalar_float(et);
				bool is_s    = type_is_signed(et);
				const char *op = "cmp_eq";
				switch (bi)
				{
					case BUILTIN_VECCOMPLT: op = is_flt ? "fcmp_olt" : (is_s ? "cmp_lt_s" : "cmp_lt_u"); break;
					case BUILTIN_VECCOMPLE: op = is_flt ? "fcmp_ole" : (is_s ? "cmp_le_s" : "cmp_le_u"); break;
					case BUILTIN_VECCOMPGT: op = is_flt ? "fcmp_ogt" : (is_s ? "cmp_gt_s" : "cmp_gt_u"); break;
					case BUILTIN_VECCOMPGE: op = is_flt ? "fcmp_oge" : (is_s ? "cmp_ge_s" : "cmp_ge_u"); break;
					case BUILTIN_VECCOMPEQ: op = is_flt ? "fcmp_oeq" : "cmp_eq"; break;
					case BUILTIN_VECCOMPNE: op = is_flt ? "fcmp_une" : "cmp_ne"; break;
					default: break;
				}
				if (pir_type_is_native_vec(vt))
				{
					const char *vs  = pir_native_vec_str(vt);
					const char *ms  = pir_vec_mask_str(vt);
					Type *me        = pir_vec_mask_elem_type(vt);
					const char *mes = pir_scalar_type_str(f->ctx, me);
					PirVal a        = pir_coerce_scalar(f, av[0], vt);
					PirVal b        = pir_coerce_scalar(f, av[1], vt);
					int m           = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", m, op, vs, a.reg, b.reg);
					if (pir_type_is_native_vec(rt))
					{
						const char *rvs = pir_native_vec_str(rt);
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
						if (out) *out = (PirVal){ .reg = res, .type = rt, .is_addr = false };
						break;
					}
					int dst = pir_alloca_type(f, rt, 0);
					for (size_t i = 0; i < len; i++)
					{
						int lane = pir_new_reg(f);
						int b8   = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %zu\n", lane, ms, m, i);
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, 0\n", b8, mes, lane);
						PirVal cv = pir_coerce_scalar(f, (PirVal){ .reg = b8, .type = type_bool, .is_addr = false }, ret_et);
						pir_store_vec_elem(f, dst, ret_et, i, cv.reg);
					}
					if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
					break;
				}
				int dst  = pir_alloca_type(f, rt, 0);
				PirVal a = pir_to_addr(f, av[0]);
				PirVal b = pir_to_addr(f, av[1]);
				for (size_t i = 0; i < len; i++)
				{
					int va = pir_load_vec_elem(f, a.reg, et, i);
					int vb = pir_load_vec_elem(f, b.reg, et, i);
					int c  = pir_emit_scalar_binary_op(f, op, et, va, vb);
					PirVal cv = pir_coerce_scalar(f, (PirVal){ .reg = c, .type = type_bool, .is_addr = false }, ret_et);
					pir_store_vec_elem(f, dst, ret_et, i, cv.reg);
				}
				if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
			}
			break;
		}
		case BUILTIN_MASK_TO_INT:
		{
			if (nargs >= 1 && pir_type_is_vec_or_arr(av[0].type))
			{
				Type *vt = pir_lower_type(av[0].type);
				Type *et = pir_lower_type(vt->array.base);
				bool is_nv = pir_type_is_native_vec(vt);
				const char *vs = is_nv ? pir_native_vec_str(vt) : NULL;
				PirVal a = is_nv ? pir_coerce_scalar(f, av[0], vt) : pir_to_addr(f, av[0]);
				const char *ts = pir_scalar_type_str(f->ctx, rt);
				int acc = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = const.%s 0\n", acc, ts);
				for (size_t i = 0; i < (size_t)vt->array.len; i++)
				{
					int v;
					if (is_nv)
					{
						v = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = extract.%s %%v%d, %zu\n", v, vs, a.reg, i);
					}
					else
					{
						v = pir_load_vec_elem(f, a.reg, et, i);
					}
					int bi8 = pir_to_bool_i8(f, (PirVal){ .reg = v, .type = et, .is_addr = false });
					PirVal bv = pir_coerce_scalar(f, (PirVal){ .reg = bi8, .type = type_bool, .is_addr = false }, rt);
					int sh = pir_new_reg(f);
					int nx = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %zu\n", sh, ts, bv.reg, i);
					pir_buf_printf(&f->body_buf, "    %%v%d = or.%s %%v%d, %%v%d\n", nx, ts, acc, sh);
					acc = nx;
				}
				if (out) *out = (PirVal){ .reg = acc, .type = rt, .is_addr = false };
			}
			break;
		}
		case BUILTIN_INT_TO_MASK:
		{
			if (nargs >= 1 && pir_type_is_vec_or_arr(rt))
			{
				Type *et = pir_lower_type(rt->array.base);
				Type *it = pir_expr_type(args[0]);
				PirVal a = pir_coerce_scalar(f, av[0], it);
				const char *its = pir_scalar_type_str(f->ctx, it);
				if (pir_type_is_native_vec(rt))
				{
					const char *rvs = pir_native_vec_str(rt);
					int cur = 0;
					for (size_t i = 0; i < (size_t)rt->array.len; i++)
					{
						int sh = pir_new_reg(f), bit = pir_new_reg(f), b8 = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = shr.%s %%v%d, %zu\n", sh, its, a.reg, i);
						pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, 1\n", bit, its, sh);
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, 0\n", b8, its, bit);
						PirVal ev = pir_coerce_scalar(f, (PirVal){ .reg = b8, .type = type_bool, .is_addr = false }, et);
						int nx = pir_new_reg(f);
						if (i == 0) pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s undef, %%v%d, 0\n", nx, rvs, ev.reg);
						else        pir_buf_printf(&f->body_buf, "    %%v%d = insert.%s %%v%d, %%v%d, %zu\n", nx, rvs, cur, ev.reg, i);
						cur = nx;
					}
					if (out) *out = (PirVal){ .reg = cur, .type = rt, .is_addr = false };
					break;
				}
				int dst = pir_alloca_type(f, rt, 0);
				for (size_t i = 0; i < (size_t)rt->array.len; i++)
				{
					int sh = pir_new_reg(f), bit = pir_new_reg(f), b8 = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = shr.%s %%v%d, %zu\n", sh, its, a.reg, i);
					pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, 1\n", bit, its, sh);
					pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, 0\n", b8, its, bit);
					PirVal ev = pir_coerce_scalar(f, (PirVal){ .reg = b8, .type = type_bool, .is_addr = false }, et);
					pir_store_vec_elem(f, dst, et, i, ev.reg);
				}
				if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
			}
			break;
		}
		case BUILTIN_REVERSE:
		{
			if (nargs >= 1 && pir_type_is_vec_or_arr(rt))
			{
				size_t len = (size_t)rt->array.len;
				if (pir_type_is_native_vec(rt))
				{
					const char *vs = pir_native_vec_str(rt);
					PirVal a = pir_coerce_scalar(f, av[0], rt);
					int r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = shuffle.%s %%v%d, %%v%d [", r, vs, a.reg, a.reg);
					for (size_t i = 0; i < len; i++)
					{
						if (i > 0) pir_buf_append(&f->body_buf, ", ");
						pir_buf_printf(&f->body_buf, "%zu", len - 1 - i);
					}
					pir_buf_append(&f->body_buf, "]\n");
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
					break;
				}
				Type *et = pir_lower_type(rt->array.base);
				int dst  = pir_alloca_type(f, rt, 0);
				PirVal a = pir_to_addr(f, av[0]);
				for (size_t i = 0; i < len; i++)
				{
					int v = pir_load_vec_elem(f, a.reg, et, len - 1 - i);
					pir_store_vec_elem(f, dst, et, i, v);
				}
				if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
			}
			break;
		}
		case BUILTIN_MASKED_LOAD:
		{
			if (nargs >= 4 && pir_type_is_vec_or_arr(rt))
			{
				Type *et   = pir_lower_type(rt->array.base);
				size_t len = (size_t)rt->array.len;
				size_t esz = pir_type_size(et);
				PirVal ptr = pir_coerce_scalar(f, av[0], type_voidptr);
				Type *mt   = pir_lower_type(av[1].type);
				Type *met  = pir_lower_type(mt->array.base);
				PirVal mv  = pir_type_is_native_vec(mt) ? pir_coerce_scalar(f, av[1], mt) : pir_to_addr(f, av[1]);
				PirVal pv  = pir_type_is_native_vec(rt) ? pir_coerce_scalar(f, av[2], rt) : pir_to_addr(f, av[2]);
				uint64_t req_al = (args[3] && args[3]->expr_kind == EXPR_CONST) ? int_to_u64(args[3]->const_expr.ixx) : 0;
				size_t base_al  = req_al ? (size_t)req_al : pir_type_align(et);

				int dst = pir_alloca_type(f, rt, 0);
				for (size_t i = 0; i < len; i++)
				{
					int ml = pir_vec_get_lane(f, mv, mt, met, i);
					int cond = pir_to_bool_i8(f, (PirVal){ .reg = ml, .type = met, .is_addr = false });
					int l_ld = pir_new_lbl(f), l_ps = pir_new_lbl(f), l_nx = pir_new_lbl(f);
					pir_emit_br(f, cond, l_ld, l_ps);

					pir_emit_label(f, l_ld);
					size_t lal = pir_min_align(pir_gcd_pow2(base_al, i * esz), pir_type_align(et));
					int sp = pir_emit_ptr_offset(f, ptr.reg, (int64_t)(i * esz));
					int lv = pir_emit_load_scalar(f, sp, et, lal);
					pir_store_vec_elem(f, dst, et, i, lv);
					pir_emit_jmp(f, l_nx);

					pir_emit_label(f, l_ps);
					int pasv = pir_vec_get_lane(f, pv, rt, et, i);
					pir_store_vec_elem(f, dst, et, i, pasv);
					pir_emit_jmp(f, l_nx);

					pir_emit_label(f, l_nx);
				}
				if (out) *out = pir_finish_vec_slot(f, dst, rt);
			}
			break;
		}
		case BUILTIN_MASKED_STORE:
		{
			if (nargs >= 4)
			{
				PirVal ptr = pir_coerce_scalar(f, av[0], type_voidptr);
				Type *vt   = pir_lower_type(av[1].type);
				Type *et   = pir_lower_type(vt->array.base);
				size_t len = (size_t)vt->array.len;
				size_t esz = pir_type_size(et);
				PirVal vv  = pir_type_is_native_vec(vt) ? pir_coerce_scalar(f, av[1], vt) : pir_to_addr(f, av[1]);
				Type *mt   = pir_lower_type(av[2].type);
				Type *met  = pir_lower_type(mt->array.base);
				PirVal mv  = pir_type_is_native_vec(mt) ? pir_coerce_scalar(f, av[2], mt) : pir_to_addr(f, av[2]);
				uint64_t req_al = (args[3] && args[3]->expr_kind == EXPR_CONST) ? int_to_u64(args[3]->const_expr.ixx) : 0;
				size_t base_al  = req_al ? (size_t)req_al : pir_type_align(et);

				for (size_t i = 0; i < len; i++)
				{
					int ml   = pir_vec_get_lane(f, mv, mt, met, i);
					int cond = pir_to_bool_i8(f, (PirVal){ .reg = ml, .type = met, .is_addr = false });
					int l_st = pir_new_lbl(f), l_nx = pir_new_lbl(f);
					pir_emit_br(f, cond, l_st, l_nx);

					pir_emit_label(f, l_st);
					size_t lal = pir_min_align(pir_gcd_pow2(base_al, i * esz), pir_type_align(et));
					int val = pir_vec_get_lane(f, vv, vt, et, i);
					int dp  = pir_emit_ptr_offset(f, ptr.reg, (int64_t)(i * esz));
					pir_emit_store_scalar(f, val, dp, et, lal);
					pir_emit_jmp(f, l_nx);

					pir_emit_label(f, l_nx);
				}
			}
			if (out) *out = pir_val_void();
			break;
		}
		case BUILTIN_GATHER:
		{
			if (nargs >= 4 && pir_type_is_vec_or_arr(rt))
			{
				Type *et   = pir_lower_type(rt->array.base);
				size_t len = (size_t)rt->array.len;
				Type *pt   = pir_lower_type(av[0].type);
				Type *pet  = pir_lower_type(pt->array.base);
				PirVal ptrs = pir_to_addr(f, av[0]);
				Type *mt   = pir_lower_type(av[1].type);
				Type *met  = pir_lower_type(mt->array.base);
				PirVal mv  = pir_type_is_native_vec(mt) ? pir_coerce_scalar(f, av[1], mt) : pir_to_addr(f, av[1]);
				PirVal pv  = pir_type_is_native_vec(rt) ? pir_coerce_scalar(f, av[2], rt) : pir_to_addr(f, av[2]);
				uint64_t req_al = (args[3] && args[3]->expr_kind == EXPR_CONST) ? int_to_u64(args[3]->const_expr.ixx) : 0;
				size_t eal = req_al ? (size_t)req_al : pir_type_align(et);

				int dst = pir_alloca_type(f, rt, 0);
				for (size_t i = 0; i < len; i++)
				{
					int ml   = pir_vec_get_lane(f, mv, mt, met, i);
					int cond = pir_to_bool_i8(f, (PirVal){ .reg = ml, .type = met, .is_addr = false });
					int l_ld = pir_new_lbl(f), l_ps = pir_new_lbl(f), l_nx = pir_new_lbl(f);
					pir_emit_br(f, cond, l_ld, l_ps);

					pir_emit_label(f, l_ld);
					int elem_ptr = pir_load_vec_elem(f, ptrs.reg, pet, i);
					int lv       = pir_emit_load_scalar(f, elem_ptr, et, eal);
					pir_store_vec_elem(f, dst, et, i, lv);
					pir_emit_jmp(f, l_nx);

					pir_emit_label(f, l_ps);
					int pasv = pir_vec_get_lane(f, pv, rt, et, i);
					pir_store_vec_elem(f, dst, et, i, pasv);
					pir_emit_jmp(f, l_nx);

					pir_emit_label(f, l_nx);
				}
				if (out) *out = pir_finish_vec_slot(f, dst, rt);
			}
			break;
		}
		case BUILTIN_SCATTER:
		{
			if (nargs >= 4)
			{
				Type *pt   = pir_lower_type(av[0].type);
				Type *pet  = pir_lower_type(pt->array.base);
				PirVal ptrs = pir_to_addr(f, av[0]);
				Type *vt   = pir_lower_type(av[1].type);
				Type *et   = pir_lower_type(vt->array.base);
				size_t len = (size_t)vt->array.len;
				PirVal vv  = pir_type_is_native_vec(vt) ? pir_coerce_scalar(f, av[1], vt) : pir_to_addr(f, av[1]);
				Type *mt   = pir_lower_type(av[2].type);
				Type *met  = pir_lower_type(mt->array.base);
				PirVal mv  = pir_type_is_native_vec(mt) ? pir_coerce_scalar(f, av[2], mt) : pir_to_addr(f, av[2]);
				uint64_t req_al = (args[3] && args[3]->expr_kind == EXPR_CONST) ? int_to_u64(args[3]->const_expr.ixx) : 0;
				size_t eal = req_al ? (size_t)req_al : pir_type_align(et);

				for (size_t i = 0; i < len; i++)
				{
					int ml   = pir_vec_get_lane(f, mv, mt, met, i);
					int cond = pir_to_bool_i8(f, (PirVal){ .reg = ml, .type = met, .is_addr = false });
					int l_st = pir_new_lbl(f), l_nx = pir_new_lbl(f);
					pir_emit_br(f, cond, l_st, l_nx);

					pir_emit_label(f, l_st);
					int elem_ptr = pir_load_vec_elem(f, ptrs.reg, pet, i);
					int val      = pir_vec_get_lane(f, vv, vt, et, i);
					pir_emit_store_scalar(f, val, elem_ptr, et, eal);
					pir_emit_jmp(f, l_nx);

					pir_emit_label(f, l_nx);
				}
			}
			if (out) *out = pir_val_void();
			break;
		}
		case BUILTIN_MATRIX_TRANSPOSE:
		{
			/* Column-major R x C -> C x R: out[r * C + c] = in[c * R + r] */
			if (nargs >= 3 && pir_type_is_vec_or_arr(rt))
			{
				size_t rows = (size_t)int_to_u64(args[1]->const_expr.ixx);
				size_t cols = (size_t)int_to_u64(args[2]->const_expr.ixx);
				Type *et    = pir_lower_type(rt->array.base);
				PirVal src  = pir_type_is_native_vec(rt) ? pir_coerce_scalar(f, av[0], rt) : pir_to_addr(f, av[0]);
				int dst     = pir_alloca_type(f, rt, 0);
				for (size_t r = 0; r < rows; r++)
				{
					for (size_t c = 0; c < cols; c++)
					{
						int v = pir_vec_get_lane(f, src, rt, et, c * rows + r);
						pir_store_vec_elem(f, dst, et, r * cols + c, v);
					}
				}
				if (out) *out = pir_finish_vec_slot(f, dst, rt);
			}
			break;
		}
		case BUILTIN_MATRIX_MUL:
		{
			/* Column-major (R x K) * (K x C) -> (R x C):
			 * out[c * R + r] = sum_{k=0..K-1} lhs[k * R + r] * rhs[c * K + k] */
			if (nargs >= 5 && pir_type_is_vec_or_arr(rt))
			{
				size_t rows  = (size_t)int_to_u64(args[2]->const_expr.ixx);
				size_t inner = (size_t)int_to_u64(args[3]->const_expr.ixx);
				size_t cols  = (size_t)int_to_u64(args[4]->const_expr.ixx);
				Type *lt     = pir_lower_type(av[0].type);
				Type *rht    = pir_lower_type(av[1].type);
				Type *et     = pir_lower_type(rt->array.base);
				bool is_flt  = pir_type_is_scalar_float(et);
				const char *mul_op = is_flt ? "fmul" : "mul";
				const char *add_op = is_flt ? "fadd" : "add";
				PirVal lhs_v = pir_type_is_native_vec(lt)  ? pir_coerce_scalar(f, av[0], lt)  : pir_to_addr(f, av[0]);
				PirVal rhs_v = pir_type_is_native_vec(rht) ? pir_coerce_scalar(f, av[1], rht) : pir_to_addr(f, av[1]);
				int dst      = pir_alloca_type(f, rt, 0);

				for (size_t c = 0; c < cols; c++)
				{
					for (size_t r = 0; r < rows; r++)
					{
						int acc = 0;
						for (size_t k = 0; k < inner; k++)
						{
							int a = pir_vec_get_lane(f, lhs_v, lt, et, k * rows + r);
							int b = pir_vec_get_lane(f, rhs_v, rht, et, c * inner + k);
							int prod = pir_emit_scalar_binary_op(f, mul_op, et, a, b);
							if (k == 0) acc = prod;
							else acc = pir_emit_scalar_binary_op(f, add_op, et, acc, prod);
						}
						if (inner == 0) acc = pir_emit_zero_val(f, et);
						pir_store_vec_elem(f, dst, et, c * rows + r, acc);
					}
				}
				if (out) *out = pir_finish_vec_slot(f, dst, rt);
			}
			break;
		}
		default:
		{
			fprintf(stderr, "c3-pir: error: unsupported C3 builtin #%d\n", (int)bi);
			g_pir_bridge.had_error = true;
			if (out) *out = pir_val_void();
			break;
		}
	}

	free(av);
}
