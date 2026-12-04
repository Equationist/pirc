/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Odin statement & procedure body lowering to PIR v1.0.0 HIR:
 * declarations, parallel/compound assignments, if/when, for, range-for (ranges,
 * arrays, slices, dynamic arrays, UTF-8 strings, enums), switch (native PIR
 * switch.<I> with ranges + general fallback + fallthrough), type-switch,
 * lexical LIFO defer, break/continue/return, and full procedure emission.
 */

#include "pir_internal.hpp"

/* =========================================================================
 * Defer emission helper
 * ========================================================================= */

static void pir_emit_defers_down_to(PirFunc *f, int target_depth) {
	if (f->terminated) return;
	/* Copy slice of defers to run in LIFO order without mutating active stack
	   (since break/return inside an inner branch shouldn't pop defers for sibling paths) */
	std::vector<Ast *> to_run;
	for (int i = static_cast<int>(f->defers.size()) - 1; i >= 0; i--) {
		if (f->defers[static_cast<size_t>(i)].scope_depth < target_depth) break;
		to_run.push_back(f->defers[static_cast<size_t>(i)].stmt);
	}
	for (Ast *ds : to_run) {
		if (f->terminated) break;
		pir_emit_stmt(f, ds);
	}
}

/* =========================================================================
 * Return epilogue helper (returns current values in f->result_slots)
 * ========================================================================= */

static void pir_emit_return_from_slots(PirFunc *f) {
	if (f->terminated) return;
	if (f->ret_is_retbuf) {
		pir_emit_copy_mem(f, f->ret_ptr_reg, f->result_slots[0],
		                  pir_type_size(f->ret_single_type), pir_type_align(f->ret_single_type));
		pir_buf_puts(&f->body_buf, "    ret\n");
	} else if (f->ret_is_sret_ptr) {
		(void)type_size_of(f->ret_tuple_type);
		for (size_t i = 0; i < f->result_slots.size(); i++) {
			Type *rt = f->ret_tuple_type->Tuple.variables[static_cast<isize>(i)]->type;
			if (!pir_type_is_zero_sized(rt)) {
				int dp = pir_emit_ptr_add_const(f, f->ret_ptr_reg,
				                                type_offset_of(f->ret_tuple_type, static_cast<isize>(i)));
				pir_emit_copy_mem(f, dp, f->result_slots[i], pir_type_size(rt), pir_type_align(rt));
			}
		}
		pir_buf_puts(&f->body_buf, "    ret\n");
	} else if (f->ret_single_type && !pir_type_is_zero_sized(f->ret_single_type)) {
		int rv = pir_emit_load_scalar(f, f->result_slots[0], f->ret_single_type);
		pir_buf_printf(&f->body_buf, "    ret %%v%d\n", rv);
	} else {
		pir_buf_puts(&f->body_buf, "    ret\n");
	}
	f->terminated = true;
}

/* =========================================================================
 * Unpack a list of RHS expressions (which may include multi-return tuples)
 * into a flat vector of PirVals
 * ========================================================================= */

static std::vector<PirVal> pir_eval_rhs_list(PirFunc *f, Slice<Ast *> rhs, const std::vector<Type *> &lhs_types) {
	std::vector<PirVal> out;
	size_t lhs_idx = 0;
	for (isize i = 0; i < rhs.count; i++) {
		Ast *e = unparen_expr(rhs[i]);
		Type *hint = (lhs_idx < lhs_types.size()) ? lhs_types[lhs_idx] : nullptr;
		Type *et = type_of_expr(e);
		bool is_opt_ta = (e->kind == Ast_TypeAssertion && e->TypeAssertion.optional_ok);
		if ((et && base_type(et)->kind == Type_Tuple) || is_opt_ta) {
			PirVal tv = pir_emit_expr(f, e);
			Type *tup = base_type(tv.type);
			int tp = pir_ensure_addr(f, tv);
			(void)type_size_of(tup);
			for (isize k = 0; k < tup->Tuple.variables.count; k++) {
				Type *ft = tup->Tuple.variables[k]->type;
				int fp = pir_emit_ptr_add_const(f, tp, type_offset_of(tup, k));
				PirVal fv = pir_type_is_scalar_ssa(ft)
					? pir_val_scalar(pir_emit_load_scalar(f, fp, ft), ft)
					: pir_val_addr(fp, ft);
				out.push_back(fv);
				lhs_idx++;
			}
		} else {
			PirVal v = pir_emit_expr(f, e, hint);
			/* Materialize scalar value now so parallel swaps like `a, b = b, a` are safe! */
			if (v.type && pir_type_is_scalar_ssa(v.type)) {
				v = pir_load_if_addr(f, v);
			} else if (v.type && !pir_type_is_zero_sized(v.type) && rhs.count > 1) {
				int tmp = pir_alloca_type(f, v.type);
				pir_store_val_to_addr(f, v, tmp, v.type);
				v = pir_val_addr(tmp, v.type);
			}
			out.push_back(v);
			lhs_idx++;
		}
	}
	return out;
}

/* =========================================================================
 * ValueDecl (Local Variables)
 * ========================================================================= */

static void pir_emit_local_value_decl(PirFunc *f, AstValueDecl *vd) {
	PirGen *g = f->gen;
	if (!vd->is_mutable) {
		/* Local constant / type / nested procedure decl: nothing to execute at runtime */
		return;
	}

	/* Collect local entities and allocate slots */
	std::vector<Entity *> ents;
	std::vector<Type *>   types;
	for (Ast *n : vd->names) {
		Entity *e = (n->kind == Ast_Ident) ? entity_of_node(n) : nullptr;
		ents.push_back(e);
		types.push_back(e ? e->type : nullptr);
	}

	for (size_t i = 0; i < ents.size(); i++) {
		Entity *e = ents[i];
		if (!e || e->kind != Entity_Variable) continue;
		if (e->flags & EntityFlag_Static) {
			/* Local @(static) variable -> module-level private global */
			if (f->local_statics.find(e) == f->local_statics.end()) {
				int id = g->next_anon_id++;
				char sbuf[128];
				std::snprintf(sbuf, sizeof(sbuf), "__ostatic_%s_%d", f->sym_name.c_str(), id);
				std::string gsym(sbuf);
				f->local_statics[e] = gsym;
				PirConstBlob blob;
				blob.bytes.resize(static_cast<size_t>(pir_type_size(e->type)), 0);
				if (vd->values.count == vd->names.count) {
					pir_eval_const_blob(g, vd->values[static_cast<isize>(i)], e->type, &blob, 0);
				}
				pir_emit_blob_decl(g, "", "global", gsym, pir_type_align(e->type), blob);
			}
			continue;
		}
		int slot = pir_alloca_type(f, e->type);
		f->local_slots[e] = slot;
	}

	/* Zero-initialize if no RHS values */
	if (vd->values.count == 0) {
		for (Entity *e : ents) {
			if (!e || e->kind != Entity_Variable || (e->flags & EntityFlag_Static)) continue;
			pir_emit_zero_mem(f, f->local_slots[e], pir_type_size(e->type), pir_type_align(e->type));
		}
		return;
	}

	/* Skip initialization for static vars already statically initialized */
	bool all_static = true;
	for (Entity *e : ents) {
		if (e && !(e->flags & EntityFlag_Static)) { all_static = false; break; }
	}
	if (all_static) return;

	/* Fast path: single variable with single non-tuple RHS (allows direct compound-into and `---` uninit) */
	if (ents.size() == 1 && vd->values.count == 1) {
		Entity *e = ents[0];
		Ast *val = unparen_expr(vd->values[0]);
		if (val->kind == Ast_Uninit) return;
		if (e && e->kind == Entity_Variable && !(e->flags & EntityFlag_Static)) {
			pir_emit_expr_into(f, val, f->local_slots[e], e->type);
		} else {
			pir_emit_expr(f, val);
		}
		return;
	}

	/* General multi-value / tuple unpacking */
	std::vector<PirVal> rvals = pir_eval_rhs_list(f, vd->values, types);
	for (size_t i = 0; i < ents.size() && i < rvals.size(); i++) {
		Entity *e = ents[i];
		if (!e || e->kind != Entity_Variable || (e->flags & EntityFlag_Static)) continue;
		if (e->token.string == "_") continue;
		pir_store_val_to_addr(f, rvals[i], f->local_slots[e], e->type);
	}
}

/* =========================================================================
 * Assignment Statement (Simple, Parallel/Swap, Compound, BitField)
 * ========================================================================= */

static TokenKind pir_assign_to_binop(TokenKind op) {
	switch (op) {
	case Token_AddEq:    return Token_Add;
	case Token_SubEq:    return Token_Sub;
	case Token_MulEq:    return Token_Mul;
	case Token_QuoEq:    return Token_Quo;
	case Token_ModEq:    return Token_Mod;
	case Token_ModModEq: return Token_ModMod;
	case Token_AndEq:    return Token_And;
	case Token_OrEq:     return Token_Or;
	case Token_XorEq:    return Token_Xor;
	case Token_AndNotEq: return Token_AndNot;
	case Token_ShlEq:    return Token_Shl;
	case Token_ShrEq:    return Token_Shr;
	case Token_CmpAndEq: return Token_CmpAnd;
	case Token_CmpOrEq:  return Token_CmpOr;
	default:             return Token_Invalid;
	}
}

static void pir_emit_assign_stmt(PirFunc *f, AstAssignStmt *as) {
	TokenKind op = as->op.kind;

	if (op != Token_Eq) {
		/* Compound assignment `lhs op= rhs` */
		TokenKind bop = pir_assign_to_binop(op);
		Ast *lhs_e = unparen_expr(as->lhs[0]);
		Ast *rhs_e = as->rhs[0];

		/* BitField compound assign */
		PirBitFieldInfo bf;
		if (pir_lookup_bit_field(lhs_e, &bf, f)) {
			PirVal cur = pir_emit_bit_field_read(f, bf);
			PirVal rv  = pir_emit_expr(f, rhs_e, bf.field_type);
			PirVal res = pir_emit_scalar_binop(f, bop, cur, rv, bf.field_type);
			pir_emit_bit_field_write(f, bf, res);
			return;
		}

		PirVal laddr = pir_emit_addr(f, lhs_e);
		Type *lt = laddr.type;
		PirVal cur = pir_load_if_addr(f, laddr);

		if (bop == Token_CmpAnd || bop == Token_CmpOr) {
			int cb = pir_emit_to_bool_i8(f, cur);
			std::string lr = pir_fresh_lbl(f, "ca_r"), ld = pir_fresh_lbl(f, "ca_d");
			if (bop == Token_CmpAnd) {
				pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", cb, lr.c_str(), ld.c_str());
			} else {
				pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", cb, ld.c_str(), lr.c_str());
			}
			f->terminated = true;
			pir_emit_label(f, lr);
			PirVal rv = pir_emit_expr(f, rhs_e);
			int rb = pir_emit_to_bool_i8(f, rv);
			pir_store_val_to_addr(f, pir_emit_conv(f, pir_val_scalar(rb, t_bool), lt), laddr.reg, lt);
			pir_emit_fallthrough(f, ld);
			pir_emit_label(f, ld);
			return;
		}

		PirVal rv = pir_emit_expr(f, rhs_e, (bop == Token_Shl || bop == Token_Shr) ? nullptr : lt);
		if (base_type(lt)->kind == Type_BitSet) {
			TokenKind bsop = (bop == Token_Add || bop == Token_Or) ? Token_Or
			               : (bop == Token_Sub || bop == Token_AndNot) ? Token_AndNot
			               : (bop == Token_And) ? Token_And : Token_Xor;
			PirVal res = pir_emit_scalar_binop(f, bsop, cur, rv, lt);
			pir_store_val_to_addr(f, res, laddr.reg, lt);
		} else if (base_type(lt)->kind == Type_Array || base_type(lt)->kind == Type_SimdVector) {
			Type *bt = base_type(lt);
			Type *et = (bt->kind == Type_Array) ? bt->Array.elem : bt->SimdVector.elem;
			int64_t cnt = (bt->kind == Type_Array) ? bt->Array.count : bt->SimdVector.count;
			int64_t esz = pir_type_size(et);
			PirVal rv_b = pir_emit_conv(f, rv, lt);
			int rp = pir_ensure_addr(f, rv_b);
			for (int64_t i = 0; i < cnt; i++) {
				int lp_i = pir_emit_ptr_add_const(f, laddr.reg, i * esz);
				PirVal ea = pir_val_scalar(pir_emit_load_scalar(f, lp_i, et), et);
				PirVal eb = pir_val_scalar(pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, rp, i * esz), et), et);
				PirVal er = pir_emit_scalar_binop(f, bop, ea, eb, et);
				pir_emit_store_scalar(f, er.reg, lp_i, et);
			}
		} else {
			PirVal res = pir_emit_scalar_binop(f, bop, cur, rv, lt);
			pir_store_val_to_addr(f, res, laddr.reg, lt, laddr.mem_align);
		}
		return;
	}

	/* Simple / parallel assignment `lhs0, lhs1, ... = rhs0, rhs1, ...` */
	std::vector<Type *> lhs_types;
	for (Ast *le : as->lhs) {
		lhs_types.push_back(type_of_expr(le));
	}
	std::vector<PirVal> rvals = pir_eval_rhs_list(f, as->rhs, lhs_types);

	for (isize i = 0; i < as->lhs.count && static_cast<size_t>(i) < rvals.size(); i++) {
		Ast *le = unparen_expr(as->lhs[i]);
		if (le->kind == Ast_Ident && le->Ident.token.string == "_") continue;

		PirBitFieldInfo bf;
		if (pir_lookup_bit_field(le, &bf, f)) {
			pir_emit_bit_field_write(f, bf, rvals[static_cast<size_t>(i)]);
			continue;
		}
		PirVal laddr = pir_emit_addr(f, le);
		pir_store_val_to_addr(f, rvals[static_cast<size_t>(i)], laddr.reg, laddr.type, laddr.mem_align);
	}
}

/* =========================================================================
 * Range-For Loop (`for v, idx in expr`, `#reverse for ...`)
 * ========================================================================= */

static void pir_emit_range_stmt(PirFunc *f, AstRangeStmt *rs) {
	PirGen *g = f->gen;
	const char *ity = pir_ptr_int_type(g);
	int64_t pb = g->cfg.target_info.ptr_bytes;

	int saved_depth = f->scope_depth++;
	if (rs->init) pir_emit_stmt(f, rs->init);

	Ast *val0_ast = (rs->vals.count >= 1) ? rs->vals[0] : nullptr;
	Ast *val1_ast = (rs->vals.count >= 2) ? rs->vals[1] : nullptr;
	bool val0_by_ref = false;
	if (val0_ast && val0_ast->kind == Ast_UnaryExpr && val0_ast->UnaryExpr.op.kind == Token_And) {
		val0_by_ref = true;
		val0_ast = val0_ast->UnaryExpr.expr;
	}
	Entity *e0 = (val0_ast && val0_ast->kind == Ast_Ident) ? entity_of_node(val0_ast) : nullptr;
	Entity *e1 = (val1_ast && val1_ast->kind == Ast_Ident) ? entity_of_node(val1_ast) : nullptr;

	Ast *expr = unparen_expr(rs->expr);
	std::string l_cond = pir_fresh_lbl(f, "rf_c");
	std::string l_body = pir_fresh_lbl(f, "rf_b");
	std::string l_post = pir_fresh_lbl(f, "rf_p");
	std::string l_end  = pir_fresh_lbl(f, "rf_e");

	PirBreakTarget bt;
	bt.label_ast    = rs->label;
	if (rs->label && rs->label->kind == Ast_Ident) {
		bt.label_name = std::string(reinterpret_cast<const char *>(rs->label->Ident.token.string.text),
		                            static_cast<size_t>(rs->label->Ident.token.string.len));
	}
	bt.break_lbl    = l_end;
	bt.continue_lbl = l_post;
	bt.defer_depth  = f->scope_depth;
	bt.is_loop      = true;
	f->break_targets.push_back(bt);

	/* Case 1: Integer range `lo..=hi` or `lo..<hi` */
	if (expr->kind == Ast_BinaryExpr && (expr->BinaryExpr.op.kind == Token_RangeFull || expr->BinaryExpr.op.kind == Token_RangeHalf)) {
		bool inclusive = (expr->BinaryExpr.op.kind == Token_RangeFull);
		Type *iter_t = e0 ? e0->type : default_type(type_of_expr(expr->BinaryExpr.left));
		if (!iter_t || is_type_untyped(iter_t)) iter_t = t_int;
		const char *sty = pir_scalar_type_name(g, iter_t);
		bool uns = pir_type_is_unsigned_int(iter_t);

		PirVal lo = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, expr->BinaryExpr.left, iter_t), iter_t));
		PirVal hi = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, expr->BinaryExpr.right, iter_t), iter_t));

		int cur_slot = pir_alloca_type(f, iter_t);
		int idx_slot = e1 ? pir_alloca_type(f, e1->type) : 0;
		if (e0) f->local_slots[e0] = cur_slot;
		if (e1) {
			f->local_slots[e1] = idx_slot;
			pir_emit_store_scalar(f, pir_emit_const_int(f, pir_scalar_type_name(g, e1->type), 0), idx_slot, e1->type);
		}

		if (!rs->reverse) {
			pir_emit_store_scalar(f, lo.reg, cur_slot, iter_t);
			pir_emit_fallthrough(f, l_cond);
			pir_emit_label(f, l_cond);
			int cv = pir_emit_load_scalar(f, cur_slot, iter_t);
			int cmp = pir_fresh_reg(f);
			const char *cop = inclusive ? (uns ? "cmp_le_u" : "cmp_le_s") : (uns ? "cmp_lt_u" : "cmp_lt_s");
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", cmp, cop, sty, cv, hi.reg);
			pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", cmp, l_body.c_str(), l_end.c_str());
			f->terminated = true;

			pir_emit_label(f, l_body);
			pir_emit_stmt(f, rs->body);
			pir_emit_fallthrough(f, l_post);

			pir_emit_label(f, l_post);
			int cv2 = pir_emit_load_scalar(f, cur_slot, iter_t);
			/* Guard inclusive overflow at max value */
			if (inclusive) {
				int at_end = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, %%v%d\n", at_end, sty, cv2, hi.reg);
				std::string l_inc = pir_fresh_lbl(f, "rf_inc");
				pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", at_end, l_end.c_str(), l_inc.c_str());
				f->terminated = true;
				pir_emit_label(f, l_inc);
			}
			int nxt = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = add.%s %%v%d, 1 [wrap]\n", nxt, sty, cv2);
			pir_emit_store_scalar(f, nxt, cur_slot, iter_t);
			if (e1) {
				const char *isty = pir_scalar_type_name(g, e1->type);
				int iv = pir_emit_load_scalar(f, idx_slot, e1->type);
				int niv = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = add.%s %%v%d, 1 [wrap]\n", niv, isty, iv);
				pir_emit_store_scalar(f, niv, idx_slot, e1->type);
			}
			pir_emit_fallthrough(f, l_cond);
		} else {
			/* Reverse range: start from hi (inclusive) or hi-1 (half) down to lo */
			int start_r = hi.reg;
			if (!inclusive) {
				int empty = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", empty, uns ? "cmp_ge_u" : "cmp_ge_s", sty, lo.reg, hi.reg);
				std::string l_go = pir_fresh_lbl(f, "rf_go");
				pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", empty, l_end.c_str(), l_go.c_str());
				f->terminated = true;
				pir_emit_label(f, l_go);
				start_r = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, 1 [wrap]\n", start_r, sty, hi.reg);
			}
			pir_emit_store_scalar(f, start_r, cur_slot, iter_t);
			pir_emit_fallthrough(f, l_cond);
			pir_emit_label(f, l_cond);
			int cv = pir_emit_load_scalar(f, cur_slot, iter_t);
			int cmp = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", cmp, uns ? "cmp_ge_u" : "cmp_ge_s", sty, cv, lo.reg);
			pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", cmp, l_body.c_str(), l_end.c_str());
			f->terminated = true;
			pir_emit_label(f, l_body);
			pir_emit_stmt(f, rs->body);
			pir_emit_fallthrough(f, l_post);
			pir_emit_label(f, l_post);
			int cv2 = pir_emit_load_scalar(f, cur_slot, iter_t);
			int at_lo = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, %%v%d\n", at_lo, sty, cv2, lo.reg);
			std::string l_dec = pir_fresh_lbl(f, "rf_dec");
			pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", at_lo, l_end.c_str(), l_dec.c_str());
			f->terminated = true;
			pir_emit_label(f, l_dec);
			int prev = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, 1 [wrap]\n", prev, sty, cv2);
			pir_emit_store_scalar(f, prev, cur_slot, iter_t);
			pir_emit_fallthrough(f, l_cond);
		}
		pir_emit_label(f, l_end);
		f->break_targets.pop_back();
		f->scope_depth = saved_depth;
		return;
	}

	/* Case 2: Enum type iteration (`for e in MyEnum`) */
	TypeAndValue etav = type_and_value_of_expr(expr);
	if (etav.mode == Addressing_Type && base_type(etav.type)->kind == Type_Enum) {
		Type *et = base_type(etav.type);
		int64_t cnt = et->Enum.fields.count;
		PirConstBlob vals_blob;
		int64_t esz = pir_type_size(et);
		vals_blob.bytes.resize(static_cast<size_t>(cnt * esz), 0);
		for (isize i = 0; i < cnt; i++) {
			pir_serialize_exact_value(g, et->Enum.fields[i]->Constant.value, et, &vals_blob, static_cast<size_t>(i * esz));
		}
		int aid = g->next_anon_id++;
		std::string asym = "__oenum_vals_" + std::to_string(aid);
		pir_emit_blob_decl(g, "", "data", asym, pir_type_align(et), vals_blob);
		int base_ptr = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = addr ", base_ptr);
		pir_buf_sym_str(&f->body_buf, asym);
		pir_buf_putc(&f->body_buf, '\n');

		int idx_slot = pir_alloca_type(f, t_int);
		pir_emit_store_scalar(f, pir_emit_const_int(f, ity, rs->reverse ? (cnt - 1) : 0), idx_slot, t_int);
		int val_slot = e0 ? pir_alloca_type(f, e0->type) : 0;
		if (e0) f->local_slots[e0] = val_slot;
		if (e1) f->local_slots[e1] = idx_slot;

		pir_emit_fallthrough(f, l_cond);
		pir_emit_label(f, l_cond);
		int iv = pir_emit_load_scalar(f, idx_slot, t_int);
		int cmp = pir_fresh_reg(f);
		if (!rs->reverse) pir_buf_printf(&f->body_buf, "    %%v%d = cmp_lt_s.%s %%v%d, %" PRId64 "\n", cmp, ity, iv, cnt);
		else              pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ge_s.%s %%v%d, 0\n", cmp, ity, iv);
		pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", cmp, l_body.c_str(), l_end.c_str());
		f->terminated = true;

		pir_emit_label(f, l_body);
		if (e0) {
			int ep = pir_emit_ptr_add_reg(f, base_ptr, iv, t_int, esz);
			pir_emit_copy_mem(f, val_slot, ep, esz, pir_type_align(et));
		}
		pir_emit_stmt(f, rs->body);
		pir_emit_fallthrough(f, l_post);

		pir_emit_label(f, l_post);
		int iv2 = pir_emit_load_scalar(f, idx_slot, t_int);
		int niv = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, 1 [wrap]\n", niv, rs->reverse ? "sub" : "add", ity, iv2);
		pir_emit_store_scalar(f, niv, idx_slot, t_int);
		pir_emit_fallthrough(f, l_cond);
		pir_emit_label(f, l_end);
		f->break_targets.pop_back();
		f->scope_depth = saved_depth;
		return;
	}

	/* Case 3: String UTF-8 rune iteration (`for r, byte_idx in s`) */
	Type *ct = base_type(etav.type);
	if (ct && ct->kind == Type_Pointer) ct = base_type(ct->Pointer.elem);
	if (ct && ct->kind == Type_Basic && ct->Basic.kind == Basic_string) {
		PirVal sv = pir_emit_expr(f, expr);
		int sp = (base_type(sv.type)->kind == Type_Pointer) ? pir_load_if_addr(f, sv).reg : pir_ensure_addr(f, sv);
		int data_p = pir_emit_load_scalar(f, sp, t_rawptr);
		int slen   = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, sp, pb), t_int);

		int pos_slot = pir_alloca_type(f, t_int);
		int nxt_slot = pir_alloca_type(f, t_int);
		pir_emit_store_scalar(f, pir_emit_const_int(f, ity, 0), pos_slot, t_int);
		int r_slot = e0 ? pir_alloca_type(f, t_rune) : 0;
		if (e0) f->local_slots[e0] = r_slot;
		if (e1) f->local_slots[e1] = pos_slot;

		pir_emit_fallthrough(f, l_cond);
		pir_emit_label(f, l_cond);
		int pos = pir_emit_load_scalar(f, pos_slot, t_int);
		int cmp = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_lt_s.%s %%v%d, %%v%d\n", cmp, ity, pos, slen);
		pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", cmp, l_body.c_str(), l_end.c_str());
		f->terminated = true;

		pir_emit_label(f, l_body);
		/* Decode UTF-8 byte sequence (ASCII fast path + 2/3/4 byte UTF-8) */
		int bp0 = pir_emit_ptr_add_reg(f, data_p, pos, t_int, 1);
		int b0  = pir_emit_load_scalar(f, bp0, t_u8);
		int b0_32 = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = zext.i32 %%v%d\n", b0_32, b0);
		if (e0) pir_emit_store_scalar(f, b0_32, r_slot, t_rune);
		int step1 = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = add.%s %%v%d, 1 [wrap]\n", step1, ity, pos);
		pir_emit_store_scalar(f, step1, nxt_slot, t_int);

		int is_ascii = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_lt_u.i8 %%v%d, 128\n", is_ascii, b0);
		std::string l_utf = pir_fresh_lbl(f, "rf_utf"), l_run = pir_fresh_lbl(f, "rf_run");
		pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", is_ascii, l_run.c_str(), l_utf.c_str());
		f->terminated = true;

		pir_emit_label(f, l_utf);
		/* Call runtime.string_decode_rune(s[pos:]) if present, else simple 2/3-byte fallback */
		Entity *dec_fn = scope_lookup_current(g->info->runtime_package->scope, string_interner_insert(str_lit("string_decode_rune")));
		if (dec_fn && dec_fn->kind == Entity_Procedure) {
			pir_ensure_proc_declared(g, dec_fn);
			int sub_s = pir_alloca_type(f, t_string);
			int rem_l = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %%v%d [wrap]\n", rem_l, ity, slen, pos);
			pir_emit_store_scalar(f, bp0, sub_s, t_rawptr);
			pir_emit_store_scalar(f, rem_l, pir_emit_ptr_add_const(f, sub_s, pb), t_int);
			bool rb = false, sr = false;
			std::string sig = pir_emit_proc_sig(g, dec_fn->type, &rb, &sr);
			Type *dtup = base_type(dec_fn->type)->Proc.results;
			int rbuf = pir_alloca_type(f, dtup);
			pir_buf_puts(&f->body_buf, "    call ");
			pir_buf_sym_str(&f->body_buf, pir_entity_sym(g, dec_fn));
			pir_buf_printf(&f->body_buf, " : @%s(%%v%d, %%v%d)\n", sig.c_str(), rbuf, sub_s);
			(void)type_size_of(dtup);
			int dr = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, rbuf, type_offset_of(dtup, 0)), t_rune);
			int dw = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, rbuf, type_offset_of(dtup, 1)), t_int);
			if (e0) pir_emit_store_scalar(f, dr, r_slot, t_rune);
			int np = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = add.%s %%v%d, %%v%d [wrap]\n", np, ity, pos, dw);
			pir_emit_store_scalar(f, np, nxt_slot, t_int);
		}
		pir_emit_fallthrough(f, l_run);

		pir_emit_label(f, l_run);
		pir_emit_stmt(f, rs->body);
		pir_emit_fallthrough(f, l_post);

		pir_emit_label(f, l_post);
		int np = pir_emit_load_scalar(f, nxt_slot, t_int);
		pir_emit_store_scalar(f, np, pos_slot, t_int);
		pir_emit_fallthrough(f, l_cond);

		pir_emit_label(f, l_end);
		f->break_targets.pop_back();
		f->scope_depth = saved_depth;
		return;
	}

	/* Case 4: Array / EnumeratedArray / Slice / DynamicArray / FixedCapacityDynamicArray */
	if (ct && (ct->kind == Type_Array || ct->kind == Type_EnumeratedArray || ct->kind == Type_Slice ||
	           ct->kind == Type_DynamicArray || ct->kind == Type_FixedCapacityDynamicArray)) {
		bool is_ptr_expr = (base_type(etav.type)->kind == Type_Pointer);
		int container_ptr = is_ptr_expr ? pir_load_if_addr(f, pir_emit_expr(f, expr)).reg
		                                : pir_ensure_addr(f, pir_emit_addr(f, expr));
		int data_ptr = container_ptr;
		int len_reg  = 0;
		Type *elem_t = nullptr;

		if (ct->kind == Type_Array) {
			elem_t  = ct->Array.elem;
			len_reg = pir_emit_const_int(f, ity, ct->Array.count);
		} else if (ct->kind == Type_EnumeratedArray) {
			elem_t  = ct->EnumeratedArray.elem;
			len_reg = pir_emit_const_int(f, ity, ct->EnumeratedArray.count);
		} else if (ct->kind == Type_Slice || ct->kind == Type_DynamicArray) {
			elem_t   = (ct->kind == Type_Slice) ? ct->Slice.elem : ct->DynamicArray.elem;
			data_ptr = pir_emit_load_scalar(f, container_ptr, t_rawptr);
			len_reg  = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, container_ptr, pb), t_int);
		} else {
			elem_t  = ct->FixedCapacityDynamicArray.elem;
			len_reg = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, container_ptr, type_offset_of(ct, 1)), t_int);
		}

		int64_t esz = pir_type_size(elem_t);
		int64_t eal = pir_type_align(elem_t);

		int idx_slot = pir_alloca_type(f, t_int);
		if (!rs->reverse) {
			pir_emit_store_scalar(f, pir_emit_const_int(f, ity, 0), idx_slot, t_int);
		} else {
			int last = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, 1 [wrap]\n", last, ity, len_reg);
			pir_emit_store_scalar(f, last, idx_slot, t_int);
		}

		int val_slot = 0;
		if (e0 && !val0_by_ref) {
			val_slot = pir_alloca_type(f, e0->type);
			f->local_slots[e0] = val_slot;
		}
		int e1_slot = 0;
		if (e1) {
			e1_slot = pir_alloca_type(f, e1->type);
			f->local_slots[e1] = e1_slot;
		}

		pir_emit_fallthrough(f, l_cond);
		pir_emit_label(f, l_cond);
		int iv = pir_emit_load_scalar(f, idx_slot, t_int);
		int cmp = pir_fresh_reg(f);
		if (!rs->reverse) pir_buf_printf(&f->body_buf, "    %%v%d = cmp_lt_s.%s %%v%d, %%v%d\n", cmp, ity, iv, len_reg);
		else              pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ge_s.%s %%v%d, 0\n", cmp, ity, iv);
		pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", cmp, l_body.c_str(), l_end.c_str());
		f->terminated = true;

		pir_emit_label(f, l_body);
		int ep = pir_emit_ptr_add_reg(f, data_ptr, iv, t_int, esz);
		if (e0) {
			if (val0_by_ref) {
				/* By-reference `for &v in arr`: bind e0's slot directly to element pointer! */
				f->local_slots[e0] = ep;
			} else if (esz > 0) {
				pir_emit_copy_mem(f, val_slot, ep, esz, eal);
			}
		}
		if (e1) {
			int e1_v = pir_emit_int_resize(f, iv, t_int, pir_scalar_type_name(g, e1->type), true);
			pir_emit_store_scalar(f, e1_v, e1_slot, e1->type);
		}
		pir_emit_stmt(f, rs->body);
		pir_emit_fallthrough(f, l_post);

		pir_emit_label(f, l_post);
		int iv2 = pir_emit_load_scalar(f, idx_slot, t_int);
		int niv = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, 1 [wrap]\n", niv, rs->reverse ? "sub" : "add", ity, iv2);
		pir_emit_store_scalar(f, niv, idx_slot, t_int);
		pir_emit_fallthrough(f, l_cond);

		pir_emit_label(f, l_end);
		f->break_targets.pop_back();
		f->scope_depth = saved_depth;
		return;
	}

	f->break_targets.pop_back();
	f->scope_depth = saved_depth;
}

/* =========================================================================
 * Switch Statement (PIR native switch.<I> with ranges + general fallback)
 * ========================================================================= */

static void pir_emit_switch_stmt(PirFunc *f, AstSwitchStmt *sw) {
	PirGen *g = f->gen;
	int saved_depth = f->scope_depth++;
	if (sw->init) pir_emit_stmt(f, sw->init);

	std::string l_end = pir_fresh_lbl(f, "sw_end");
	PirBreakTarget bt;
	bt.label_ast  = sw->label;
	if (sw->label && sw->label->kind == Ast_Ident) {
		bt.label_name = std::string(reinterpret_cast<const char *>(sw->label->Ident.token.string.text),
		                            static_cast<size_t>(sw->label->Ident.token.string.len));
	}
	bt.break_lbl   = l_end;
	bt.defer_depth = f->scope_depth;
	bt.is_loop     = false;
	f->break_targets.push_back(bt);

	Slice<Ast *> clauses = sw->body->BlockStmt.stmts;
	std::vector<std::string> case_lbls(static_cast<size_t>(clauses.count));
	int default_idx = -1;
	for (isize i = 0; i < clauses.count; i++) {
		case_lbls[static_cast<size_t>(i)] = pir_fresh_lbl(f, "sw_c");
		if (clauses[i]->CaseClause.list.count == 0) default_idx = static_cast<int>(i);
	}
	std::string def_lbl = (default_idx >= 0) ? case_lbls[static_cast<size_t>(default_idx)] : l_end;

	/* Check if we can use native PIR `switch.<I>` (tagged scalar int/enum/rune/bool, all constant arms) */
	bool use_native_switch = false;
	PirVal tag_val = pir_val_void();
	Type *tag_t = nullptr;
	if (sw->tag) {
		tag_val = pir_emit_expr(f, sw->tag);
		tag_t = base_type(tag_val.type);
		if (tag_t && pir_type_is_scalar_ssa(tag_t) && !pir_type_is_float(tag_t) &&
		    std::strcmp(pir_scalar_type_name(g, tag_t), "ptr") != 0 &&
		    std::strcmp(pir_scalar_type_name(g, tag_t), "i128") != 0) {
			use_native_switch = true;
			for (isize i = 0; i < clauses.count && use_native_switch; i++) {
				for (Ast *ce : clauses[i]->CaseClause.list) {
					Ast *c = unparen_expr(ce);
					if (c->kind == Ast_BinaryExpr && (c->BinaryExpr.op.kind == Token_RangeFull || c->BinaryExpr.op.kind == Token_RangeHalf)) {
						int64_t lo = 0, hi = 0;
						if (!pir_exact_value_to_i64(type_and_value_of_expr(c->BinaryExpr.left).value, &lo) ||
						    !pir_exact_value_to_i64(type_and_value_of_expr(c->BinaryExpr.right).value, &hi)) {
							use_native_switch = false;
							break;
						}
					} else {
						int64_t v = 0;
						if (!pir_exact_value_to_i64(type_and_value_of_expr(c).value, &v)) {
							use_native_switch = false;
							break;
						}
					}
				}
			}
		}
	}

	if (use_native_switch) {
		tag_val = pir_load_if_addr(f, tag_val);
		const char *sty = pir_scalar_type_name(g, tag_t);
		pir_buf_printf(&f->body_buf, "    switch.%s %%v%d, default .%s [\n", sty, tag_val.reg, def_lbl.c_str());
		bool first_arm = true;
		for (isize i = 0; i < clauses.count; i++) {
			for (Ast *ce : clauses[i]->CaseClause.list) {
				Ast *c = unparen_expr(ce);
				if (c->kind == Ast_BinaryExpr && (c->BinaryExpr.op.kind == Token_RangeFull || c->BinaryExpr.op.kind == Token_RangeHalf)) {
					int64_t lo = 0, hi = 0;
					pir_exact_value_to_i64(type_and_value_of_expr(c->BinaryExpr.left).value, &lo);
					pir_exact_value_to_i64(type_and_value_of_expr(c->BinaryExpr.right).value, &hi);
					if (c->BinaryExpr.op.kind == Token_RangeHalf) hi -= 1;
					if (hi < lo) continue;
					if (!first_arm) pir_buf_puts(&f->body_buf, ",\n");
					if (lo == hi) {
						pir_buf_printf(&f->body_buf, "        %" PRId64 " -> .%s", lo, case_lbls[static_cast<size_t>(i)].c_str());
					} else {
						pir_buf_printf(&f->body_buf, "        %" PRId64 "..%" PRId64 " -> .%s", lo, hi, case_lbls[static_cast<size_t>(i)].c_str());
					}
					first_arm = false;
				} else {
					int64_t v = 0;
					pir_exact_value_to_i64(type_and_value_of_expr(c).value, &v);
					if (!first_arm) pir_buf_puts(&f->body_buf, ",\n");
					pir_buf_printf(&f->body_buf, "        %" PRId64 " -> .%s", v, case_lbls[static_cast<size_t>(i)].c_str());
					first_arm = false;
				}
			}
		}
		pir_buf_puts(&f->body_buf, "\n    ]\n");
		f->terminated = true;
	} else {
		/* General comparison chain (handles tagless switch, strings, floats, non-constant cases) */
		for (isize i = 0; i < clauses.count; i++) {
			if (clauses[i]->CaseClause.list.count == 0) continue;
			for (Ast *ce : clauses[i]->CaseClause.list) {
				Ast *c = unparen_expr(ce);
				int cond_b = 0;
				if (!sw->tag) {
					cond_b = pir_emit_to_bool_i8(f, pir_emit_expr(f, c));
				} else if (c->kind == Ast_BinaryExpr && (c->BinaryExpr.op.kind == Token_RangeFull || c->BinaryExpr.op.kind == Token_RangeHalf)) {
					PirVal lo = pir_emit_expr(f, c->BinaryExpr.left, tag_val.type);
					PirVal hi = pir_emit_expr(f, c->BinaryExpr.right, tag_val.type);
					PirVal ge = pir_emit_compare(f, Token_GtEq, tag_val, lo);
					PirVal le = pir_emit_compare(f, (c->BinaryExpr.op.kind == Token_RangeFull) ? Token_LtEq : Token_Lt, tag_val, hi);
					cond_b = pir_fresh_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", cond_b, ge.reg, le.reg);
				} else {
					PirVal cv = pir_emit_expr(f, c, tag_val.type);
					cond_b = pir_emit_compare(f, Token_CmpEq, tag_val, cv).reg;
				}
				std::string l_next = pir_fresh_lbl(f, "sw_n");
				pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", cond_b, case_lbls[static_cast<size_t>(i)].c_str(), l_next.c_str());
				f->terminated = true;
				pir_emit_label(f, l_next);
			}
		}
		pir_emit_fallthrough(f, def_lbl);
	}

	/* Emit case bodies (supporting explicit `fallthrough`) */
	std::string saved_ft = f->fallthrough_lbl;
	int saved_ft_d = f->fallthrough_defer_depth;
	for (isize i = 0; i < clauses.count; i++) {
		pir_emit_label(f, case_lbls[static_cast<size_t>(i)]);
		f->fallthrough_lbl = (i + 1 < clauses.count) ? case_lbls[static_cast<size_t>(i + 1)] : l_end;
		int cdepth = f->scope_depth++;
		f->fallthrough_defer_depth = f->scope_depth;
		pir_emit_stmt_list(f, clauses[i]->CaseClause.stmts);
		pir_emit_defers_down_to(f, f->scope_depth);
		while (!f->defers.empty() && f->defers.back().scope_depth >= f->scope_depth) f->defers.pop_back();
		f->scope_depth = cdepth;
		pir_emit_fallthrough(f, l_end);
	}
	f->fallthrough_lbl = saved_ft;
	f->fallthrough_defer_depth = saved_ft_d;

	pir_emit_label(f, l_end);
	f->break_targets.pop_back();
	f->scope_depth = saved_depth;
}

/* =========================================================================
 * Type Switch Statement (`switch v in u { case T: ... }`)
 * ========================================================================= */

static void pir_emit_type_switch_stmt(PirFunc *f, AstTypeSwitchStmt *ts) {
	PirGen *g = f->gen;
	int saved_depth = f->scope_depth++;

	/* Unpack `tag`: AssignStmt `v in expr` */
	Ast *tag_ast = ts->tag;
	Ast *lhs_var = nullptr;
	Ast *rhs_expr = nullptr;
	bool by_ref = false;
	if (tag_ast->kind == Ast_AssignStmt) {
		lhs_var  = tag_ast->AssignStmt.lhs[0];
		rhs_expr = tag_ast->AssignStmt.rhs[0];
		if (lhs_var && lhs_var->kind == Ast_UnaryExpr && lhs_var->UnaryExpr.op.kind == Token_And) {
			by_ref = true;
			lhs_var = lhs_var->UnaryExpr.expr;
		}
	} else {
		rhs_expr = tag_ast;
	}

	PirVal sv = by_ref ? pir_emit_addr(f, rhs_expr) : pir_emit_expr(f, rhs_expr);
	Type *st = base_type(sv.type);
	int base_ptr = pir_ensure_addr(f, sv);
	int64_t pb = g->cfg.target_info.ptr_bytes;

	int tag_reg = 0;
	const char *tag_ty = "i8";
	bool is_any = (st && st->kind == Type_Basic && st->Basic.kind == Basic_any);
	bool is_maybe_ptr = (st && st->kind == Type_Union && is_type_union_maybe_pointer_original_alignment(st));

	if (is_any) {
		tag_ty = pir_ptr_int_type(g);
		tag_reg = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, base_ptr, pb), t_typeid);
	} else if (is_maybe_ptr) {
		int pv = pir_emit_load_scalar(f, base_ptr, st->Union.variants[0]);
		int nz = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.ptr %%v%d, null\n", nz, pv);
		tag_reg = nz;
		tag_ty = "i8";
	} else if (st && st->kind == Type_Union) {
		int64_t tsz = union_tag_size(st);
		tag_ty = pir_int_type_for_size(tsz);
		int64_t toff = align_formula(st->Union.variant_block_size.load(), tsz);
		tag_reg = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, base_ptr, toff), union_tag_type(st));
	}

	std::string l_end = pir_fresh_lbl(f, "ts_end");
	PirBreakTarget bt;
	bt.label_ast = ts->label;
	if (ts->label && ts->label->kind == Ast_Ident) {
		bt.label_name = std::string(reinterpret_cast<const char *>(ts->label->Ident.token.string.text),
		                            static_cast<size_t>(ts->label->Ident.token.string.len));
	}
	bt.break_lbl = l_end;
	bt.defer_depth = f->scope_depth;
	bt.is_loop = false;
	f->break_targets.push_back(bt);

	Slice<Ast *> clauses = ts->body->BlockStmt.stmts;
	std::vector<std::string> case_lbls(static_cast<size_t>(clauses.count));
	int default_idx = -1;
	for (isize i = 0; i < clauses.count; i++) {
		case_lbls[static_cast<size_t>(i)] = pir_fresh_lbl(f, "ts_c");
		if (clauses[i]->CaseClause.list.count == 0) default_idx = static_cast<int>(i);
	}
	std::string def_lbl = (default_idx >= 0) ? case_lbls[static_cast<size_t>(default_idx)] : l_end;

	/* Dispatch chain */
	for (isize i = 0; i < clauses.count; i++) {
		for (Ast *ct_ast : clauses[i]->CaseClause.list) {
			Type *vt = type_of_expr(ct_ast);
			int cmp = pir_fresh_reg(f);
			if (is_any) {
				uint64_t want = (vt && base_type(vt)->kind == Type_Basic && base_type(vt)->Basic.kind == Basic_UntypedNil)
					? 0ull : type_hash_canonical_type(default_type(vt));
				int wr = pir_emit_const_uint(f, tag_ty, want);
				pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, %%v%d\n", cmp, tag_ty, tag_reg, wr);
			} else if (is_maybe_ptr) {
				int64_t want = (vt && base_type(vt)->kind == Type_Basic && base_type(vt)->Basic.kind == Basic_UntypedNil) ? 0 : 1;
				pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.i8 %%v%d, %" PRId64 "\n", cmp, tag_reg, want);
			} else {
				int64_t want = (vt && base_type(vt)->kind == Type_Basic && base_type(vt)->Basic.kind == Basic_UntypedNil)
					? 0 : pir_union_variant_index(st, vt);
				pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, %" PRId64 "\n", cmp, tag_ty, tag_reg, want);
			}
			std::string l_next = pir_fresh_lbl(f, "ts_n");
			pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", cmp, case_lbls[static_cast<size_t>(i)].c_str(), l_next.c_str());
			f->terminated = true;
			pir_emit_label(f, l_next);
		}
	}
	pir_emit_fallthrough(f, def_lbl);

	/* Emit case bodies with implicit bound entity */
	for (isize i = 0; i < clauses.count; i++) {
		pir_emit_label(f, case_lbls[static_cast<size_t>(i)]);
		Entity *imp = clauses[i]->CaseClause.implicit_entity;
		if (imp && imp->kind == Entity_Variable) {
			int payload_p = is_any ? pir_emit_load_scalar(f, base_ptr, t_rawptr) : base_ptr;
			if (by_ref || clauses[i]->CaseClause.list.count != 1) {
				if (clauses[i]->CaseClause.list.count != 1) {
					f->local_slots[imp] = base_ptr;
				} else {
					f->local_slots[imp] = payload_p;
				}
			} else {
				int slot = pir_alloca_type(f, imp->type);
				if (!pir_type_is_zero_sized(imp->type)) {
					pir_emit_copy_mem(f, slot, payload_p, pir_type_size(imp->type), pir_type_align(imp->type));
				}
				f->local_slots[imp] = slot;
			}
		}
		int cdepth = f->scope_depth++;
		pir_emit_stmt_list(f, clauses[i]->CaseClause.stmts);
		pir_emit_defers_down_to(f, f->scope_depth);
		while (!f->defers.empty() && f->defers.back().scope_depth >= f->scope_depth) f->defers.pop_back();
		f->scope_depth = cdepth;
		pir_emit_fallthrough(f, l_end);
	}

	pir_emit_label(f, l_end);
	f->break_targets.pop_back();
	f->scope_depth = saved_depth;
}

/* =========================================================================
 * Main Statement Dispatcher
 * ========================================================================= */

static void pir_emit_stmt_list(PirFunc *f, Slice<Ast *> stmts) {
	for (Ast *s : stmts) {
		if (f->terminated) break;
		pir_emit_stmt(f, s);
	}
}

static void pir_emit_stmt(PirFunc *f, Ast *stmt) {
	if (!stmt || f->terminated) return;
	pir_emit_loc(f, stmt);

	switch (stmt->kind) {
	case Ast_EmptyStmt:
	case Ast_UsingStmt:
	case Ast_ImportDecl:
	case Ast_ForeignImportDecl:
	case Ast_ForeignBlockDecl:
		return;

	case Ast_ExprStmt:
		pir_emit_expr(f, stmt->ExprStmt.expr);
		return;

	case Ast_ValueDecl:
		pir_emit_local_value_decl(f, &stmt->ValueDecl);
		return;

	case Ast_AssignStmt:
		pir_emit_assign_stmt(f, &stmt->AssignStmt);
		return;

	case Ast_DeferStmt: {
		PirDeferItem di;
		di.stmt        = stmt->DeferStmt.stmt;
		di.scope_depth = f->scope_depth;
		f->defers.push_back(di);
		return;
	}

	case Ast_BlockStmt: {
		auto &bs = stmt->BlockStmt;
		int saved_depth = f->scope_depth++;
		std::string l_end;
		bool has_label = (bs.label != nullptr);
		if (has_label) {
			l_end = pir_fresh_lbl(f, "blk_e");
			PirBreakTarget bt;
			bt.label_ast = bs.label;
			if (bs.label->kind == Ast_Ident) {
				bt.label_name = std::string(reinterpret_cast<const char *>(bs.label->Ident.token.string.text),
				                            static_cast<size_t>(bs.label->Ident.token.string.len));
			}
			bt.break_lbl = l_end;
			bt.defer_depth = f->scope_depth;
			bt.is_loop = false;
			f->break_targets.push_back(bt);
		}
		pir_emit_stmt_list(f, bs.stmts);
		pir_emit_defers_down_to(f, f->scope_depth);
		while (!f->defers.empty() && f->defers.back().scope_depth >= f->scope_depth) f->defers.pop_back();
		f->scope_depth = saved_depth;
		if (has_label) {
			pir_emit_fallthrough(f, l_end);
			pir_emit_label(f, l_end);
			f->break_targets.pop_back();
		}
		return;
	}

	case Ast_IfStmt: {
		auto &ifs = stmt->IfStmt;
		int saved_depth = f->scope_depth++;
		std::string l_end = pir_fresh_lbl(f, "if_e");
		bool has_label = (ifs.label != nullptr);
		if (has_label) {
			PirBreakTarget bt;
			bt.label_ast = ifs.label;
			if (ifs.label->kind == Ast_Ident) {
				bt.label_name = std::string(reinterpret_cast<const char *>(ifs.label->Ident.token.string.text),
				                            static_cast<size_t>(ifs.label->Ident.token.string.len));
			}
			bt.break_lbl = l_end;
			bt.defer_depth = f->scope_depth;
			bt.is_loop = false;
			f->break_targets.push_back(bt);
		}
		if (ifs.init) pir_emit_stmt(f, ifs.init);
		int cb = pir_emit_to_bool_i8(f, pir_emit_expr(f, ifs.cond));
		std::string l_then = pir_fresh_lbl(f, "if_t");
		std::string l_else = ifs.else_stmt ? pir_fresh_lbl(f, "if_f") : l_end;
		pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", cb, l_then.c_str(), l_else.c_str());
		f->terminated = true;

		pir_emit_label(f, l_then);
		pir_emit_stmt(f, ifs.body);
		pir_emit_fallthrough(f, l_end);

		if (ifs.else_stmt) {
			pir_emit_label(f, l_else);
			pir_emit_stmt(f, ifs.else_stmt);
			pir_emit_fallthrough(f, l_end);
		}
		pir_emit_label(f, l_end);
		pir_emit_defers_down_to(f, f->scope_depth);
		while (!f->defers.empty() && f->defers.back().scope_depth >= f->scope_depth) f->defers.pop_back();
		if (has_label) f->break_targets.pop_back();
		f->scope_depth = saved_depth;
		return;
	}

	case Ast_WhenStmt: {
		auto &ws = stmt->WhenStmt;
		bool cond_true = ws.is_cond_determined
			? ws.determined_cond
			: (type_and_value_of_expr(ws.cond).value.kind == ExactValue_Bool && type_and_value_of_expr(ws.cond).value.value_bool);
		if (cond_true) {
			if (ws.body) {
				if (ws.body->kind == Ast_BlockStmt) pir_emit_stmt_list(f, ws.body->BlockStmt.stmts);
				else pir_emit_stmt(f, ws.body);
			}
		} else if (ws.else_stmt) {
			if (ws.else_stmt->kind == Ast_BlockStmt) pir_emit_stmt_list(f, ws.else_stmt->BlockStmt.stmts);
			else pir_emit_stmt(f, ws.else_stmt);
		}
		return;
	}

	case Ast_ForStmt: {
		auto &fs = stmt->ForStmt;
		int saved_depth = f->scope_depth++;
		if (fs.init) pir_emit_stmt(f, fs.init);

		std::string l_cond = pir_fresh_lbl(f, "for_c");
		std::string l_body = pir_fresh_lbl(f, "for_b");
		std::string l_post = pir_fresh_lbl(f, "for_p");
		std::string l_end  = pir_fresh_lbl(f, "for_e");

		PirBreakTarget bt;
		bt.label_ast = fs.label;
		if (fs.label && fs.label->kind == Ast_Ident) {
			bt.label_name = std::string(reinterpret_cast<const char *>(fs.label->Ident.token.string.text),
			                            static_cast<size_t>(fs.label->Ident.token.string.len));
		}
		bt.break_lbl    = l_end;
		bt.continue_lbl = l_post;
		bt.defer_depth  = f->scope_depth;
		bt.is_loop      = true;
		f->break_targets.push_back(bt);

		pir_emit_fallthrough(f, l_cond);
		pir_emit_label(f, l_cond);
		if (fs.cond) {
			int cb = pir_emit_to_bool_i8(f, pir_emit_expr(f, fs.cond));
			pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", cb, l_body.c_str(), l_end.c_str());
			f->terminated = true;
		} else {
			pir_emit_fallthrough(f, l_body);
		}

		pir_emit_label(f, l_body);
		pir_emit_stmt(f, fs.body);
		pir_emit_fallthrough(f, l_post);

		pir_emit_label(f, l_post);
		if (fs.post) pir_emit_stmt(f, fs.post);
		pir_emit_fallthrough(f, l_cond);

		pir_emit_label(f, l_end);
		pir_emit_defers_down_to(f, f->scope_depth);
		while (!f->defers.empty() && f->defers.back().scope_depth >= f->scope_depth) f->defers.pop_back();
		f->break_targets.pop_back();
		f->scope_depth = saved_depth;
		return;
	}

	case Ast_RangeStmt:
		pir_emit_range_stmt(f, &stmt->RangeStmt);
		return;

	case Ast_UnrollRangeStmt: {
		auto &ur = stmt->UnrollRangeStmt;
		AstRangeStmt syn = {};
		syn.scope = ur.scope;
		syn.init  = ur.init;
		syn.expr  = ur.expr;
		syn.body  = ur.body;
		Ast *vals_arr[2] = { ur.val0, ur.val1 };
		syn.vals.data = vals_arr;
		syn.vals.count = ur.val1 ? 2 : (ur.val0 ? 1 : 0);
		pir_emit_range_stmt(f, &syn);
		return;
	}

	case Ast_SwitchStmt:
		pir_emit_switch_stmt(f, &stmt->SwitchStmt);
		return;

	case Ast_TypeSwitchStmt:
		pir_emit_type_switch_stmt(f, &stmt->TypeSwitchStmt);
		return;

	case Ast_BranchStmt: {
		TokenKind bk = stmt->BranchStmt.token.kind;
		if (bk == Token_fallthrough) {
			pir_emit_defers_down_to(f, f->fallthrough_defer_depth);
			if (!f->fallthrough_lbl.empty() && !f->terminated) {
				pir_buf_printf(&f->body_buf, "    jmp .%s\n", f->fallthrough_lbl.c_str());
				f->terminated = true;
			}
			return;
		}
		bool is_cont = (bk == Token_continue);
		String want_lbl = (stmt->BranchStmt.label && stmt->BranchStmt.label->kind == Ast_Ident)
			? stmt->BranchStmt.label->Ident.token.string : String{};
		for (int i = static_cast<int>(f->break_targets.size()) - 1; i >= 0; i--) {
			const auto &bt = f->break_targets[static_cast<size_t>(i)];
			if (is_cont && !bt.is_loop) continue;
			if (want_lbl.len == 0 || bt.label_name == std::string(reinterpret_cast<const char *>(want_lbl.text), static_cast<size_t>(want_lbl.len))) {
				pir_emit_defers_down_to(f, bt.defer_depth);
				if (!f->terminated) {
					pir_buf_printf(&f->body_buf, "    jmp .%s\n", (is_cont ? bt.continue_lbl : bt.break_lbl).c_str());
					f->terminated = true;
				}
				return;
			}
		}
		return;
	}

	case Ast_ReturnStmt: {
		auto &rs = stmt->ReturnStmt;
		if (rs.results.count > 0 && !f->result_slots.empty()) {
			std::vector<Type *> rtypes;
			for (isize i = 0; i < f->proc_type->Proc.results->Tuple.variables.count; i++) {
				rtypes.push_back(f->proc_type->Proc.results->Tuple.variables[i]->type);
			}
			std::vector<PirVal> vals = pir_eval_rhs_list(f, rs.results, rtypes);
			for (size_t i = 0; i < vals.size() && i < f->result_slots.size(); i++) {
				pir_store_val_to_addr(f, vals[i], f->result_slots[i], rtypes[i]);
			}
		}
		/* Run ALL active defers in LIFO order AFTER evaluating return values! */
		pir_emit_defers_down_to(f, 0);
		pir_emit_return_from_slots(f);
		return;
	}

	default:
		return;
	}
}

/* =========================================================================
 * Procedure Definition Emission
 * ========================================================================= */

static void pir_emit_proc_body(PirGen *g, Entity *e) {
	if (!e || e->kind != Entity_Procedure) return;
	DeclInfo *di = decl_info_of_entity(e);
	if (!di || !di->proc_lit) return;
	Ast *body = di->proc_lit->ProcLit.body;
	if (!body) return; /* Foreign / declaration-only procedure */

	Type *proc_t = base_type(e->type);
	if (!proc_t || proc_t->kind != Type_Proc) return;
	if (proc_t->Proc.calling_convention == ProcCC_InlineAsm) {
		std::fprintf(stderr, "odin-pir: error: inline asm procedure '%.*s' is not supported in PIR v1.0.0\n",
		             LIT(e->token.string));
		g->had_error = true;
		return;
	}

	std::string sym = pir_entity_sym(g, e);
	if (g->emitted_funcs.count(sym)) return;
	g->emitted_funcs.insert(sym);

	bool is_c_abi = pir_proc_is_c_abi(proc_t);
	bool uses_ctx = pir_proc_uses_context(proc_t);
	bool ret_is_retbuf = false, ret_is_sret = false;
	(void)pir_emit_proc_sig(g, proc_t, &ret_is_retbuf, &ret_is_sret);

	PirFunc fn;
	fn.gen              = g;
	fn.entity           = e;
	fn.proc_type        = proc_t;
	fn.sym_name         = sym;
	fn.has_context_param = uses_ctx;
	fn.ret_is_retbuf    = ret_is_retbuf;
	fn.ret_is_sret_ptr  = ret_is_sret;
	pir_buf_init(&fn.alloca_buf);
	pir_buf_init(&fn.body_buf);

	if (proc_t->Proc.result_count == 1) {
		fn.ret_single_type = proc_t->Proc.results->Tuple.variables[0]->type;
	} else if (proc_t->Proc.result_count > 1) {
		fn.ret_tuple_type = proc_t->Proc.results;
	}

	/* Linkage prefix */
	bool is_export = e->Procedure.is_export || (e->flags & EntityFlag_CustomLinkName) ||
	                 (e->flags & EntityFlag_CustomLinkage_Strong) || sym == "main";
	const char *linkage = is_export ? "export " : "";
	if (e->flags & EntityFlag_CustomLinkage_Weak) linkage = "weak ";

	/* Build function header & bind parameters */
	PirBuf hdr;
	pir_buf_init(&hdr);
	pir_buf_printf(&hdr, "%sfunc ", linkage);
	pir_buf_sym_str(&hdr, sym);
	pir_buf_putc(&hdr, '(');

	bool first_p = true;
	auto append_param = [&](int reg, const std::string &ty_str) {
		if (!first_p) pir_buf_puts(&hdr, ", ");
		pir_buf_printf(&hdr, "%%v%d: %s", reg, ty_str.c_str());
		first_p = false;
	};

	if (ret_is_retbuf) {
		fn.ret_ptr_reg = pir_fresh_reg(&fn);
		append_param(fn.ret_ptr_reg, "retbuf(@" + pir_emit_agg_type(g, fn.ret_single_type) + ")");
	} else if (ret_is_sret) {
		fn.ret_ptr_reg = pir_fresh_reg(&fn);
		append_param(fn.ret_ptr_reg, "ptr");
	}

	/* Collect parameter regs + spill scalars into mutable local slots (or direct ptr for byval/by_ptr) */
	struct ParamBind {
		Entity *ent;
		int     param_reg;
		bool    is_ptr_alias;
	};
	std::vector<ParamBind> pbinds;

	if (proc_t->Proc.params) {
		for (isize i = 0; i < proc_t->Proc.params->Tuple.variables.count; i++) {
			Entity *pe = proc_t->Proc.params->Tuple.variables[i];
			if (pe->kind != Entity_Variable) continue;
			if (pe->flags & EntityFlag_CVarArg) {
				if (!first_p) pir_buf_puts(&hdr, ", ");
				pir_buf_puts(&hdr, "...");
				first_p = false;
				break;
			}
			std::string pty = pir_param_type_str(g, pe, is_c_abi);
			if (pty.empty()) {
				/* Zero-sized param: give it a dummy 0-byte alloca */
				fn.local_slots[pe] = pir_alloca_bytes(&fn, 0, pir_type_align(pe->type));
				continue;
			}
			int preg = pir_fresh_reg(&fn);
			append_param(preg, pty);
			bool is_ptr_alias = (pe->flags & (EntityFlag_ByPtr | EntityFlag_ImplicitReference)) != 0 ||
			                    !pir_type_is_scalar_ssa(pe->type);
			pbinds.push_back({pe, preg, is_ptr_alias});
		}
	}

	if (uses_ctx) {
		fn.ctx_param_reg = pir_fresh_reg(&fn);
		append_param(fn.ctx_param_reg, "ptr");
	}

	std::string ret_str = "void";
	if (!ret_is_retbuf && !ret_is_sret && fn.ret_single_type && !pir_type_is_zero_sized(fn.ret_single_type)) {
		ret_str = pir_scalar_type_name(g, fn.ret_single_type);
		if (is_c_abi && (ret_str == "i8" || ret_str == "i16")) {
			if (pir_type_is_signed_int(fn.ret_single_type)) ret_str += " signext";
			else ret_str += " zeroext";
		}
	}

	pir_buf_printf(&hdr, ") -> %s cc \"c\"", ret_str.c_str());
	if (proc_t->Proc.diverging) pir_buf_puts(&hdr, " noreturn");
	pir_buf_puts(&hdr, " {\n.entry:\n");

	/* Spill parameters into local slots (Odin allows taking address of params & mutating local copies) */
	for (const auto &pb_item : pbinds) {
		if (pb_item.is_ptr_alias) {
			if (pb_item.ent->flags & (EntityFlag_ByPtr | EntityFlag_ImplicitReference)) {
				fn.local_slots[pb_item.ent] = pb_item.param_reg;
			} else {
				/* byval(@T): parameter register IS already a pointer to the local value copy */
				fn.local_slots[pb_item.ent] = pb_item.param_reg;
			}
		} else {
			int slot = pir_alloca_type(&fn, pb_item.ent->type);
			pir_emit_store_scalar(&fn, pb_item.param_reg, slot, pb_item.ent->type);
			fn.local_slots[pb_item.ent] = slot;
		}
	}

	/* Copy implicit context into local stack slot so `context.allocator = ...` is local to this proc! */
	if (t_context) {
		fn.ctx_slot_reg = pir_alloca_type(&fn, t_context);
		if (uses_ctx && fn.ctx_param_reg != 0) {
			pir_emit_copy_mem(&fn, fn.ctx_slot_reg, fn.ctx_param_reg, pir_type_size(t_context), pir_type_align(t_context));
		} else {
			pir_emit_zero_mem(&fn, fn.ctx_slot_reg, pir_type_size(t_context), pir_type_align(t_context));
		}
	}

	/* Allocate zero-initialized slots for all return values (and bind named return entities!) */
	if (proc_t->Proc.results) {
		for (isize i = 0; i < proc_t->Proc.results->Tuple.variables.count; i++) {
			Entity *re = proc_t->Proc.results->Tuple.variables[i];
			int rslot = pir_alloca_type(&fn, re->type);
			pir_emit_zero_mem(&fn, rslot, pir_type_size(re->type), pir_type_align(re->type));
			fn.result_slots.push_back(rslot);
			fn.named_results.push_back(re);
			if (re->token.string.len > 0 && re->token.string != "_") {
				fn.local_slots[re] = rslot;
			}
		}
	}

	/* Emit procedure body */
	if (body->kind == Ast_BlockStmt) {
		pir_emit_stmt_list(&fn, body->BlockStmt.stmts);
	} else {
		pir_emit_stmt(&fn, body);
	}

	/* Implicit fallthrough return at end of function */
	if (!fn.terminated) {
		pir_emit_defers_down_to(&fn, 0);
		if (proc_t->Proc.diverging) {
			pir_buf_puts(&fn.body_buf, "    unreachable\n");
			fn.terminated = true;
		} else {
			pir_emit_return_from_slots(&fn);
		}
	}

	/* Assemble complete function into g->func_buf */
	pir_buf_putn(&g->func_buf, hdr.data, hdr.len);
	pir_buf_putn(&g->func_buf, fn.alloca_buf.data, fn.alloca_buf.len);
	pir_buf_putn(&g->func_buf, fn.body_buf.data, fn.body_buf.len);
	pir_buf_puts(&g->func_buf, "}\n\n");

	pir_buf_free(&hdr);
	pir_buf_free(&fn.alloca_buf);
	pir_buf_free(&fn.body_buf);
}
