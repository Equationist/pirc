/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "pir_internal.h"

static void emit_libm_unary(PirFunc *f, const char *fn_f64, const char *fn_f32, Type *rt, PirVal a0, PirVal *out)
{
	rt = pir_lower_type(rt);
	bool is_f32 = (rt->type_kind == TYPE_F32 || rt->type_kind == TYPE_F16 || rt->type_kind == TYPE_BF16);
	const char *fn = is_f32 ? fn_f32 : fn_f64;
	Type *call_t   = is_f32 ? type_float : type_double;
	const char *ts = is_f32 ? "f32" : "f64";

	char sig[96];
	snprintf(sig, sizeof(sig), "(%%p0: %s) -> %s cc \"c\"", ts, ts);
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
	bool is_f32 = (rt->type_kind == TYPE_F32 || rt->type_kind == TYPE_F16 || rt->type_kind == TYPE_BF16);
	const char *fn = is_f32 ? fn_f32 : fn_f64;
	Type *call_t   = is_f32 ? type_float : type_double;
	const char *ts = is_f32 ? "f32" : "f64";

	char sig[96];
	snprintf(sig, sizeof(sig), "(%%p0: %s, %%p1: %s) -> %s cc \"c\"", ts, ts, ts);
	pir_ensure_extern_c_func(f->ctx, fn, sig);

	PirVal x0 = pir_coerce_scalar(f, a0, call_t);
	PirVal x1 = pir_coerce_scalar(f, a1, call_t);
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = call @%s(%%v%d, %%v%d)\n", r, fn, x0.reg, x1.reg);
	PirVal res = { .reg = r, .type = call_t, .is_addr = false };
	if (rt != call_t) res = pir_coerce_scalar(f, res, rt);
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

static int pir_emit_scalar_unary_op(PirFunc *f, const char *op, Type *t, int a_reg)
{
	t = pir_lower_type(t);
	if (op[0] == 'f' && (t->type_kind == TYPE_BF16 || t->type_kind == TYPE_F128))
	{
		Type *wt = (t->type_kind == TYPE_BF16) ? type_float : type_double;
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
	if (op[0] == 'f' && (t->type_kind == TYPE_BF16 || t->type_kind == TYPE_F128))
	{
		Type *wt = (t->type_kind == TYPE_BF16) ? type_float : type_double;
		PirVal av = pir_coerce_scalar(f, (PirVal){ .reg = a_reg, .type = t, .is_addr = false }, wt);
		PirVal bv = pir_coerce_scalar(f, (PirVal){ .reg = b_reg, .type = t, .is_addr = false }, wt);
		int wr = pir_emit_scalar_binary_op(f, op, wt, av.reg, bv.reg);
		return pir_coerce_scalar(f, (PirVal){ .reg = wr, .type = wt, .is_addr = false }, t).reg;
	}
	int r = pir_new_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", r, op, pir_scalar_type_str(f->ctx, t), a_reg, b_reg);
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
				Type *it = NULL;
				if (rt->type_kind == TYPE_F16) it = type_ushort;
				else if (rt->type_kind == TYPE_F32) it = type_uint;
				else if (rt->type_kind == TYPE_F64) it = type_ulong;
				if (it)
				{
					int raw = pir_new_reg(f);
					int r   = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = atomic_load.%s %%v%d [%s]\n",
					               raw, pir_scalar_type_str(f->ctx, it), p.reg, ord);
					pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n",
					               r, pir_scalar_type_str(f->ctx, rt), raw);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
				else
				{
					int r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = atomic_load.%s %%v%d [%s]\n",
					               r, pir_scalar_type_str(f->ctx, rt), p.reg, ord);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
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
				Type *it = NULL;
				if (vt->type_kind == TYPE_F16) it = type_ushort;
				else if (vt->type_kind == TYPE_F32) it = type_uint;
				else if (vt->type_kind == TYPE_F64) it = type_ulong;
				if (it)
				{
					int raw = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n",
					               raw, pir_scalar_type_str(f->ctx, it), v.reg);
					pir_buf_printf(&f->body_buf, "    atomic_store.%s %%v%d, %%v%d [%s]\n",
					               pir_scalar_type_str(f->ctx, it), raw, p.reg, ord);
				}
				else
				{
					pir_buf_printf(&f->body_buf, "    atomic_store.%s %%v%d, %%v%d [%s]\n",
					               pir_scalar_type_str(f->ctx, vt), v.reg, p.reg, ord);
				}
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
		{
			if (nargs >= 2)
			{
				PirVal p = pir_coerce_scalar(f, av[0], type_voidptr);
				PirVal v = pir_coerce_scalar(f, av[1], rt);
				const char *ord = atomic_ord_from_arg(args, 3, nargs, "seq_cst");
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
				Type *it = NULL;
				if (bi == BUILTIN_ATOMIC_FETCH_EXCHANGE)
				{
					if (rt->type_kind == TYPE_F16) it = type_ushort;
					else if (rt->type_kind == TYPE_F32) it = type_uint;
					else if (rt->type_kind == TYPE_F64) it = type_ulong;
				}
				if (it)
				{
					int vi = pir_new_reg(f), old_i = pir_new_reg(f), r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n", vi, pir_scalar_type_str(f->ctx, it), v.reg);
					pir_buf_printf(&f->body_buf, "    %%v%d = atomic_rmw.xchg.%s %%v%d, %%v%d [%s]\n",
					               old_i, pir_scalar_type_str(f->ctx, it), p.reg, vi, ord);
					pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n", r, pir_scalar_type_str(f->ctx, rt), old_i);
					if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
				else
				{
					int r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = atomic_rmw.%s.%s %%v%d, %%v%d [%s]\n",
					               r, op, pir_scalar_type_str(f->ctx, rt), p.reg, v.reg, ord);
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
				Type *it = NULL;
				if (rt->type_kind == TYPE_F16) it = type_ushort;
				else if (rt->type_kind == TYPE_F32) it = type_uint;
				else if (rt->type_kind == TYPE_F64) it = type_ulong;
				if (it)
				{
					int ei = pir_new_reg(f), di = pir_new_reg(f), res = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n", ei, pir_scalar_type_str(f->ctx, it), exp.reg);
					pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n", di, pir_scalar_type_str(f->ctx, it), des.reg);
					pir_buf_printf(&f->body_buf, "    %%v%d, %%v%d = atomic_cmpxchg.%s %%v%d, %%v%d, %%v%d [seq_cst, seq_cst]\n",
					               old_r, ok_r, pir_scalar_type_str(f->ctx, it), p.reg, ei, di);
					pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n", res, pir_scalar_type_str(f->ctx, rt), old_r);
					if (out) *out = (PirVal){ .reg = res, .type = rt, .is_addr = false };
				}
				else
				{
					pir_buf_printf(&f->body_buf, "    %%v%d, %%v%d = atomic_cmpxchg.%s %%v%d, %%v%d, %%v%d [seq_cst, seq_cst]\n",
					               old_r, ok_r, pir_scalar_type_str(f->ctx, rt), p.reg, exp.reg, des.reg);
					if (out) *out = (PirVal){ .reg = old_r, .type = rt, .is_addr = false };
				}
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
				if (pir_type_is_vec_or_arr(rt))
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
				if (pir_type_is_vec_or_arr(rt))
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
			               : (bi == BUILTIN_CEIL) ? "ceil" : (bi == BUILTIN_TRUNC) ? "trunc" : "round";
			if (nargs >= 1)
			{
				if (pir_type_is_vec_or_arr(rt))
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
				if (pir_type_is_vec_or_arr(rt))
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
						int r  = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = fma.%s %%v%d, %%v%d, %%v%d\n",
						               r, pir_scalar_type_str(f->ctx, et), va, vb, vc);
						pir_store_vec_elem(f, dst, et, i, r);
					}
					if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
				}
				else
				{
					PirVal a = pir_coerce_scalar(f, av[0], rt);
					PirVal b = pir_coerce_scalar(f, av[1], rt);
					PirVal c = pir_coerce_scalar(f, av[2], rt);
					int r    = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = fma.%s %%v%d, %%v%d, %%v%d\n",
					               r, pir_scalar_type_str(f->ctx, rt), a.reg, b.reg, c.reg);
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
		case BUILTIN_LOG:      emit_libm_unary(f, "log", "logf", rt, av[0], out); break;
		case BUILTIN_LOG2:     emit_libm_unary(f, "log2", "log2f", rt, av[0], out); break;
		case BUILTIN_LOG10:    emit_libm_unary(f, "log10", "log10f", rt, av[0], out); break;
		case BUILTIN_RINT:
		case BUILTIN_NEARBYINT:
		case BUILTIN_ROUNDEVEN: emit_libm_unary(f, "rint", "rintf", rt, av[0], out); break;
		case BUILTIN_POW:      emit_libm_binary(f, "pow", "powf", rt, av[0], av[1], out); break;
		case BUILTIN_COPYSIGN: emit_libm_binary(f, "copysign", "copysignf", rt, av[0], av[1], out); break;
		case BUILTIN_POW_INT:
		{
			PirVal b = pir_coerce_scalar(f, av[1], rt);
			emit_libm_binary(f, "pow", "powf", rt, av[0], b, out);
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
				if (pir_type_is_vec_or_arr(rt))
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
					int r = (bi == BUILTIN_BSWAP && pir_type_size(at) == 1) ? a.reg : pir_emit_scalar_unary_op(f, op, at, a.reg);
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
				PirVal a = pir_coerce_scalar(f, av[0], rt);
				PirVal b = pir_coerce_scalar(f, av[1], rt);
				PirVal s = pir_coerce_scalar(f, av[2], rt);
				const char *ts = pir_scalar_type_str(f->ctx, rt);
				int bits = (int)(pir_type_size(rt) * 8);
				int mask = pir_new_reg(f);
				int sh   = pir_new_reg(f);
				int inv  = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %d\n", mask, ts, bits - 1);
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
					int bw   = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, 0\n", zchk, ts, sh);
					pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %d\n", bw, ts, bits);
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
				PirVal a = pir_coerce_scalar(f, av[0], rt);
				PirVal b = pir_coerce_scalar(f, av[1], rt);
				int r = 0;
				if (bi == BUILTIN_SAT_ADD || bi == BUILTIN_SAT_SUB)
				{
					bool is_s = type_is_signed(rt);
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
					/* sat_shl */
					const char *ts = pir_scalar_type_str(f->ctx, rt);
					int bits = (int)(pir_type_size(rt) * 8);
					int sh_res = pir_emit_scalar_binary_op(f, "shl", rt, a.reg, b.reg);
					int back   = pir_emit_scalar_binary_op(f, type_is_signed(rt) ? "sar" : "shr", rt, sh_res, b.reg);
					int mismatch = pir_new_reg(f);
					int big_sh   = pir_new_reg(f);
					int ovf      = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, %%v%d\n", mismatch, ts, back, a.reg);
					pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ge_u.%s %%v%d, %d\n", big_sh, ts, b.reg, bits);
					pir_buf_printf(&f->body_buf, "    %%v%d = or.i8 %%v%d, %%v%d\n", ovf, mismatch, big_sh);
					int nonzero  = pir_new_reg(f);
					int real_ovf = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, 0\n", nonzero, ts, a.reg);
					pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", real_ovf, ovf, nonzero);
					int sat_val  = pir_new_reg(f);
					if (type_is_signed(rt))
					{
						int neg  = pir_new_reg(f);
						int one  = pir_new_reg(f), minv = pir_new_reg(f), maxv = pir_new_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = cmp_lt_s.%s %%v%d, 0\n", neg, ts, a.reg);
						pir_buf_printf(&f->body_buf, "    %%v%d = const.%s 1\n", one, ts);
						pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %d\n", minv, ts, one, bits - 1);
						pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, 1\n", maxv, ts, minv);
						pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", sat_val, ts, neg, minv, maxv);
					}
					else
					{
						pir_buf_printf(&f->body_buf, "    %%v%d = const.%s -1\n", sat_val, ts);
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
			if (bi == BUILTIN_EXACT_NEG && nargs >= 1)
			{
				PirVal a = pir_coerce_scalar(f, av[0], rt);
				int r = pir_emit_scalar_unary_op(f, pir_type_is_scalar_float(rt) ? "fneg" : "neg", rt, a.reg);
				if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
			}
			else if (nargs >= 2)
			{
				PirVal a = pir_coerce_scalar(f, av[0], rt);
				PirVal b = pir_coerce_scalar(f, av[1], rt);
				bool is_s = type_is_signed(rt);
				const char *op = (bi == BUILTIN_EXACT_ADD) ? "add" : (bi == BUILTIN_EXACT_SUB) ? "sub"
				               : (bi == BUILTIN_EXACT_MUL) ? "mul" : (bi == BUILTIN_EXACT_DIV) ? (is_s ? "div_s" : "div_u")
				                                           : (is_s ? "rem_s" : "rem_u");
				int r = pir_emit_scalar_binary_op(f, op, rt, a.reg, b.reg);
				if (out) *out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
			}
			break;
		}
		case BUILTIN_SELECT:
		{
			if (nargs >= 3)
			{
				if (pir_type_is_vec_or_arr(rt))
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
				bool is2   = (bi == BUILTIN_SWIZZLE2);
				Type *et   = pir_lower_type(rt->array.base);
				int dst    = pir_alloca_type(f, rt, 0);
				PirVal a   = pir_to_addr(f, av[0]);
				PirVal b   = is2 ? pir_to_addr(f, av[1]) : a;
				size_t alen = (size_t)av[0].type->array.len;
				int base_i = is2 ? 2 : 1;
				for (size_t i = 0; i < (size_t)rt->array.len; i++)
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
				PirVal a   = pir_to_addr(f, vec_v);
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
					acc = pir_load_vec_elem(f, a.reg, et, 0);
					start = 1;
				}
				for (size_t i = start; i < len; i++)
				{
					int v = pir_load_vec_elem(f, a.reg, et, i);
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
				Type *vt   = pir_lower_type(av[0].type);
				Type *et   = pir_lower_type(vt->array.base);
				Type *ret_et = pir_lower_type(rt->array.base);
				size_t len = (size_t)rt->array.len;
				int dst    = pir_alloca_type(f, rt, 0);
				PirVal a   = pir_to_addr(f, av[0]);
				PirVal b   = pir_to_addr(f, av[1]);
				bool is_flt = pir_type_is_scalar_float(et);
				bool is_s   = type_is_signed(et);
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
				PirVal a = pir_to_addr(f, av[0]);
				const char *ts = pir_scalar_type_str(f->ctx, rt);
				int acc = pir_new_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = const.%s 0\n", acc, ts);
				for (size_t i = 0; i < (size_t)vt->array.len; i++)
				{
					int v  = pir_load_vec_elem(f, a.reg, et, i);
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
				int dst  = pir_alloca_type(f, rt, 0);
				Type *it = pir_expr_type(args[0]);
				PirVal a = pir_coerce_scalar(f, av[0], it);
				const char *its = pir_scalar_type_str(f->ctx, it);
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
				Type *et   = pir_lower_type(rt->array.base);
				size_t len = (size_t)rt->array.len;
				int dst    = pir_alloca_type(f, rt, 0);
				PirVal a   = pir_to_addr(f, av[0]);
				for (size_t i = 0; i < len; i++)
				{
					int v = pir_load_vec_elem(f, a.reg, et, len - 1 - i);
					pir_store_vec_elem(f, dst, et, i, v);
				}
				if (out) *out = (PirVal){ .reg = dst, .type = rt, .is_addr = true };
			}
			break;
		}
		default:
		{
			if (out)
			{
				if (pir_type_is_zst(rt))
				{
					*out = pir_val_void();
				}
				else if (pir_type_is_aggregate(rt))
				{
					int slot = pir_alloca_type(f, rt, 0);
					pir_emit_zero_mem(f, slot, pir_type_size(rt), pir_type_align(rt));
					*out = (PirVal){ .reg = slot, .type = rt, .is_addr = true };
				}
				else
				{
					int r = pir_new_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %s\n",
					               r, pir_scalar_type_str(f->ctx, rt), pir_zero_scalar_lit(f->ctx, rt));
					*out = (PirVal){ .reg = r, .type = rt, .is_addr = false };
				}
			}
			break;
		}
	}

	free(av);
}
