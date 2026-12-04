/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Odin built-in procedures (`len`, `cap`, `size_of`, `align_of`, `offset_of`,
 * `typeid_of`, `type_info_of`, `min`, `max`, `abs`, `clamp`, `complex`,
 * `quaternion`, `real`, `imag`, `jmag`, `kmag`, `conj`, `swizzle`, `raw_data`,
 * `unreachable`, `expand_values`) and `base:intrinsics` lowering to PIR v1.0.0 HIR.
 */

#include "pir_internal.hpp"

static const char *pir_atomic_ord_str(int64_t ord) {
	/* Matches Odin base:intrinsics Atomic_Memory_Order enum */
	switch (ord) {
	case 0: return "relaxed";
	case 1: return "acquire"; /* Consume -> acquire */
	case 2: return "acquire";
	case 3: return "release";
	case 4: return "acq_rel";
	case 5: return "seq_cst";
	default: return "seq_cst";
	}
}

static const char *pir_atomic_load_ord_str(int64_t ord) {
	switch (ord) {
	case 0: return "relaxed";
	case 1:
	case 2: return "acquire";
	default: return "seq_cst";
	}
}

static const char *pir_atomic_store_ord_str(int64_t ord) {
	switch (ord) {
	case 0: return "relaxed";
	case 3: return "release";
	default: return "seq_cst";
	}
}

static int64_t pir_eval_const_order(Ast *arg) {
	if (!arg) return 5;
	TypeAndValue tav = type_and_value_of_expr(arg);
	int64_t v = 5;
	if (pir_exact_value_to_i64(tav.value, &v)) return v;
	return 5;
}

static PirVal pir_emit_min_max_two(PirFunc *f, PirVal a, PirVal b, Type *ty, bool is_max) {
	a = pir_load_if_addr(f, pir_emit_conv(f, a, ty));
	b = pir_load_if_addr(f, pir_emit_conv(f, b, ty));
	const char *sty = pir_scalar_type_name(f->gen, ty);
	int res = pir_fresh_reg(f);
	if (pir_type_is_float(ty)) {
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n",
		               res, is_max ? "fmax" : "fmin", sty, a.reg, b.reg);
	} else if (pir_type_is_unsigned_int(ty)) {
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n",
		               res, is_max ? "max_u" : "min_u", sty, a.reg, b.reg);
	} else {
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n",
		               res, is_max ? "max_s" : "min_s", sty, a.reg, b.reg);
	}
	return pir_val_scalar(res, ty);
}

static PirVal pir_emit_abs_val(PirFunc *f, PirVal a, Type *ty) {
	a = pir_load_if_addr(f, pir_emit_conv(f, a, ty));
	const char *sty = pir_scalar_type_name(f->gen, ty);
	if (pir_type_is_unsigned_int(ty)) {
		return a;
	}
	int res = pir_fresh_reg(f);
	if (pir_type_is_float(ty)) {
		pir_buf_printf(&f->body_buf, "    %%v%d = fabs.%s %%v%d\n", res, sty, a.reg);
	} else {
		pir_buf_printf(&f->body_buf, "    %%v%d = abs.%s %%v%d\n", res, sty, a.reg);
	}
	return pir_val_scalar(res, ty);
}

static PirVal pir_emit_builtin_call(PirFunc *f, AstCallExpr *ce, BuiltinProcId id, Type *ret_type) {
	PirGen *g = f->gen;
	const char *ity = pir_ptr_int_type(g);
	int64_t pb = g->cfg.target_info.ptr_bytes;

	switch (id) {
	case BuiltinProc_len: {
		if (ce->args.count < 1) return pir_val_scalar(pir_emit_const_int(f, ity, 0), t_int);
		Ast *arg = ce->args[0];
		Type *at = base_type(type_of_expr(arg));
		if (at && at->kind == Type_Pointer) at = base_type(at->Pointer.elem);
		if (!at) return pir_val_scalar(pir_emit_const_int(f, ity, 0), t_int);

		if (at->kind == Type_Array) {
			return pir_val_scalar(pir_emit_const_int(f, ity, at->Array.count), t_int);
		}
		if (at->kind == Type_EnumeratedArray) {
			return pir_val_scalar(pir_emit_const_int(f, ity, at->EnumeratedArray.count), t_int);
		}
		if (at->kind == Type_SimdVector) {
			return pir_val_scalar(pir_emit_const_int(f, ity, at->SimdVector.count), t_int);
		}
		if (at->kind == Type_Matrix) {
			return pir_val_scalar(pir_emit_const_int(f, ity, at->Matrix.row_count * at->Matrix.column_count), t_int);
		}
		if (at->kind == Type_Basic && (at->Basic.kind == Basic_cstring || at->Basic.kind == Basic_cstring16)) {
			PirVal sv = pir_load_if_addr(f, pir_emit_expr(f, arg));
			if (at->Basic.kind == Basic_cstring) {
				pir_emit_extern_libc(g, "strlen", "(ptr) -> " + std::string(ity) + " cc \"c\"");
				/* Guard nil cstring -> 0 */
				int is_nil = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.ptr %%v%d, null\n", is_nil, sv.reg);
				int res_slot = pir_alloca_type(f, t_int);
				int z = pir_emit_const_int(f, ity, 0);
				pir_emit_store_scalar(f, z, res_slot, t_int);
				std::string l_call = pir_fresh_lbl(f, "cslen_c");
				std::string l_done = pir_fresh_lbl(f, "cslen_d");
				pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", is_nil, l_done.c_str(), l_call.c_str());
				f->terminated = true;
				pir_emit_label(f, l_call);
				int r = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = call @strlen(%%v%d)\n", r, sv.reg);
				pir_emit_store_scalar(f, r, res_slot, t_int);
				pir_emit_fallthrough(f, l_done);
				pir_emit_label(f, l_done);
				return pir_val_scalar(pir_emit_load_scalar(f, res_slot, t_int), t_int);
			}
			return pir_val_scalar(pir_emit_const_int(f, ity, 0), t_int);
		}
		/* Slice, string, string16, dynamic array, map, fixed-cap dynamic array */
		PirVal av = pir_emit_expr(f, arg);
		int base_ptr = 0;
		if (base_type(av.type)->kind == Type_Pointer) {
			base_ptr = pir_load_if_addr(f, av).reg;
		} else {
			base_ptr = pir_ensure_addr(f, av);
		}
		int64_t len_off = pb;
		if (at->kind == Type_FixedCapacityDynamicArray) {
			len_off = type_offset_of(at, 1);
		}
		int lp = pir_emit_ptr_add_const(f, base_ptr, len_off);
		return pir_val_scalar(pir_emit_load_scalar(f, lp, t_int), t_int);
	}

	case BuiltinProc_cap: {
		if (ce->args.count < 1) return pir_val_scalar(pir_emit_const_int(f, ity, 0), t_int);
		Ast *arg = ce->args[0];
		Type *at = base_type(type_of_expr(arg));
		if (at && at->kind == Type_Pointer) at = base_type(at->Pointer.elem);
		if (!at) return pir_val_scalar(pir_emit_const_int(f, ity, 0), t_int);

		if (at->kind == Type_Array) return pir_val_scalar(pir_emit_const_int(f, ity, at->Array.count), t_int);
		if (at->kind == Type_EnumeratedArray) return pir_val_scalar(pir_emit_const_int(f, ity, at->EnumeratedArray.count), t_int);
		if (at->kind == Type_FixedCapacityDynamicArray) return pir_val_scalar(pir_emit_const_int(f, ity, at->FixedCapacityDynamicArray.capacity), t_int);
		if (at->kind == Type_DynamicArray) {
			PirVal av = pir_emit_expr(f, arg);
			int bp = (base_type(av.type)->kind == Type_Pointer) ? pir_load_if_addr(f, av).reg : pir_ensure_addr(f, av);
			int cp = pir_emit_ptr_add_const(f, bp, pb * 2);
			return pir_val_scalar(pir_emit_load_scalar(f, cp, t_int), t_int);
		}
		if (at->kind == Type_Map) {
			/* Call runtime.map_cap if available, else return 0 */
			Entity *mc = scope_lookup_current(g->info->runtime_package->scope, string_interner_insert(str_lit("map_cap")));
			if (mc && mc->kind == Entity_Procedure) {
				PirVal av = pir_emit_expr(f, arg);
				int bp = (base_type(av.type)->kind == Type_Pointer) ? pir_load_if_addr(f, av).reg : pir_ensure_addr(f, av);
				pir_ensure_proc_declared(g, mc);
				std::string sym = pir_entity_sym(g, mc);
				int r = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = call ", r);
				pir_buf_sym_str(&f->body_buf, sym);
				pir_buf_printf(&f->body_buf, "(%%v%d)\n", bp);
				return pir_val_scalar(r, t_int);
			}
			return pir_val_scalar(pir_emit_const_int(f, ity, 0), t_int);
		}
		return pir_val_scalar(pir_emit_const_int(f, ity, 0), t_int);
	}

	case BuiltinProc_raw_data: {
		if (ce->args.count < 1) return pir_val_scalar(pir_emit_const_null(f), ret_type ? ret_type : t_rawptr);
		Ast *arg = ce->args[0];
		Type *at = base_type(type_of_expr(arg));
		PirVal av = pir_emit_expr(f, arg);
		if (at && (at->kind == Type_Array || at->kind == Type_EnumeratedArray || at->kind == Type_FixedCapacityDynamicArray || at->kind == Type_SimdVector)) {
			int bp = pir_ensure_addr(f, av);
			return pir_val_scalar(bp, ret_type ? ret_type : t_rawptr);
		}
		if (at && at->kind == Type_Pointer) {
			Type *et = base_type(at->Pointer.elem);
			int bp = pir_load_if_addr(f, av).reg;
			if (et && (et->kind == Type_Array || et->kind == Type_EnumeratedArray || et->kind == Type_FixedCapacityDynamicArray)) {
				return pir_val_scalar(bp, ret_type ? ret_type : t_rawptr);
			}
			int dp = pir_emit_load_scalar(f, bp, t_rawptr);
			return pir_val_scalar(dp, ret_type ? ret_type : t_rawptr);
		}
		/* Slice, string, dynamic array: data ptr is at offset 0 */
		int bp = pir_ensure_addr(f, av);
		int dp = pir_emit_load_scalar(f, bp, t_rawptr);
		return pir_val_scalar(dp, ret_type ? ret_type : t_rawptr);
	}

	case BuiltinProc_size_of:
	case BuiltinProc_align_of:
	case BuiltinProc_offset_of:
	case BuiltinProc_offset_of_by_string: {
		/* Normally folded as ExactValue_Integer, fallback here */
		int64_t val = 0;
		if (ce->args.count >= 1) {
			Type *t = type_of_expr(ce->args[0]);
			if (id == BuiltinProc_size_of) val = pir_type_size(t);
			else if (id == BuiltinProc_align_of) val = pir_type_align(t);
		}
		return pir_val_scalar(pir_emit_const_int(f, ity, val), ret_type ? ret_type : t_int);
	}

	case BuiltinProc_typeid_of: {
		Type *t = (ce->args.count >= 1) ? default_type(type_of_expr(ce->args[0])) : t_invalid;
		uint64_t tid = type_hash_canonical_type(t);
		return pir_val_scalar(pir_emit_const_uint(f, ity, tid), t_typeid);
	}

	case BuiltinProc_type_info_of: {
		if (ce->args.count < 1) return pir_val_scalar(pir_emit_const_null(f), t_type_info_ptr);
		PirVal idv = pir_load_if_addr(f, pir_emit_expr(f, ce->args[0], t_typeid));
		idv = pir_emit_conv(f, idv, t_typeid);
		/* Call runtime.__type_info_of(id) */
		Entity *fn = scope_lookup_current(g->info->runtime_package->scope, string_interner_insert(str_lit("__type_info_of")));
		if (fn && fn->kind == Entity_Procedure) {
			pir_ensure_proc_declared(g, fn);
			std::string sym = pir_entity_sym(g, fn);
			int r = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = call ", r);
			pir_buf_sym_str(&f->body_buf, sym);
			pir_buf_printf(&f->body_buf, "(%%v%d)\n", idv.reg);
			return pir_val_scalar(r, t_type_info_ptr);
		}
		return pir_val_scalar(pir_emit_const_null(f), t_type_info_ptr);
	}

	case BuiltinProc_min:
	case BuiltinProc_max: {
		bool is_max = (id == BuiltinProc_max);
		if (ce->args.count == 0) return pir_val_void();
		Type *ty = ret_type ? ret_type : default_type(type_of_expr(ce->args[0]));
		PirVal acc = pir_emit_expr(f, ce->args[0], ty);
		for (isize i = 1; i < ce->args.count; i++) {
			PirVal nxt = pir_emit_expr(f, ce->args[i], ty);
			acc = pir_emit_min_max_two(f, acc, nxt, ty, is_max);
		}
		return acc;
	}

	case BuiltinProc_abs: {
		if (ce->args.count < 1) return pir_val_void();
		Type *ty = ret_type ? ret_type : default_type(type_of_expr(ce->args[0]));
		PirVal v = pir_emit_expr(f, ce->args[0], ty);
		return pir_emit_abs_val(f, v, ty);
	}

	case BuiltinProc_clamp: {
		if (ce->args.count < 3) return pir_val_void();
		Type *ty = ret_type ? ret_type : default_type(type_of_expr(ce->args[0]));
		PirVal x  = pir_emit_expr(f, ce->args[0], ty);
		PirVal lo = pir_emit_expr(f, ce->args[1], ty);
		PirVal hi = pir_emit_expr(f, ce->args[2], ty);
		PirVal t1 = pir_emit_min_max_two(f, x, lo, ty, true);
		return pir_emit_min_max_two(f, t1, hi, ty, false);
	}

	case BuiltinProc_complex: {
		Type *ct = base_type(ret_type);
		Type *et = (ct->Basic.kind == Basic_complex32) ? t_f16 : (ct->Basic.kind == Basic_complex64 ? t_f32 : t_f64);
		int slot = pir_alloca_type(f, ret_type);
		PirVal re = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[0], et), et));
		PirVal im = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[1], et), et));
		pir_emit_store_scalar(f, re.reg, slot, et);
		int p1 = pir_emit_ptr_add_const(f, slot, pir_type_size(et));
		pir_emit_store_scalar(f, im.reg, p1, et);
		return pir_val_addr(slot, ret_type);
	}

	case BuiltinProc_quaternion: {
		/* quaternion(w=real, x=imag, y=jmag, z=kmag) -> stored as (x, y, z, w) */
		Type *qt = base_type(ret_type);
		Type *et = (qt->Basic.kind == Basic_quaternion64) ? t_f16 : (qt->Basic.kind == Basic_quaternion128 ? t_f32 : t_f64);
		int64_t esz = pir_type_size(et);
		int slot = pir_alloca_type(f, ret_type);
		PirVal w = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[0], et), et));
		PirVal x = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[1], et), et));
		PirVal y = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[2], et), et));
		PirVal z = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[3], et), et));
		pir_emit_store_scalar(f, x.reg, slot, et);
		pir_emit_store_scalar(f, y.reg, pir_emit_ptr_add_const(f, slot, esz), et);
		pir_emit_store_scalar(f, z.reg, pir_emit_ptr_add_const(f, slot, esz * 2), et);
		pir_emit_store_scalar(f, w.reg, pir_emit_ptr_add_const(f, slot, esz * 3), et);
		return pir_val_addr(slot, ret_type);
	}

	case BuiltinProc_real:
	case BuiltinProc_imag:
	case BuiltinProc_jmag:
	case BuiltinProc_kmag: {
		PirVal cv = pir_emit_expr(f, ce->args[0]);
		Type *ct = base_type(cv.type);
		int bp = pir_ensure_addr(f, cv);
		int64_t esz = pir_type_size(ret_type);
		int64_t idx = 0;
		if (is_type_complex(ct)) {
			idx = (id == BuiltinProc_real) ? 0 : 1;
		} else if (is_type_quaternion(ct)) {
			if (id == BuiltinProc_imag) idx = 0;
			else if (id == BuiltinProc_jmag) idx = 1;
			else if (id == BuiltinProc_kmag) idx = 2;
			else idx = 3; /* real */
		}
		int fp = pir_emit_ptr_add_const(f, bp, idx * esz);
		return pir_val_scalar(pir_emit_load_scalar(f, fp, ret_type), ret_type);
	}

	case BuiltinProc_conj: {
		PirVal cv = pir_emit_expr(f, ce->args[0]);
		Type *ct = base_type(cv.type);
		int bp = pir_ensure_addr(f, cv);
		int slot = pir_alloca_type(f, ret_type);
		if (is_type_complex(ct)) {
			Type *et = (ct->Basic.kind == Basic_complex32) ? t_f16 : (ct->Basic.kind == Basic_complex64 ? t_f32 : t_f64);
			int64_t esz = pir_type_size(et);
			const char *sty = pir_scalar_type_name(g, et);
			int re = pir_emit_load_scalar(f, bp, et);
			int im = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, bp, esz), et);
			int nim = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = fneg.%s %%v%d\n", nim, sty, im);
			pir_emit_store_scalar(f, re, slot, et);
			pir_emit_store_scalar(f, nim, pir_emit_ptr_add_const(f, slot, esz), et);
		} else if (is_type_quaternion(ct)) {
			Type *et = (ct->Basic.kind == Basic_quaternion64) ? t_f16 : (ct->Basic.kind == Basic_quaternion128 ? t_f32 : t_f64);
			int64_t esz = pir_type_size(et);
			const char *sty = pir_scalar_type_name(g, et);
			for (int k = 0; k < 3; k++) {
				int v = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, bp, k * esz), et);
				int nv = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = fneg.%s %%v%d\n", nv, sty, v);
				pir_emit_store_scalar(f, nv, pir_emit_ptr_add_const(f, slot, k * esz), et);
			}
			int w = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, bp, 3 * esz), et);
			pir_emit_store_scalar(f, w, pir_emit_ptr_add_const(f, slot, 3 * esz), et);
		}
		return pir_val_addr(slot, ret_type);
	}

	case BuiltinProc_swizzle: {
		PirVal av = pir_emit_expr(f, ce->args[0]);
		int bp = pir_ensure_addr(f, av);
		Type *at = base_type(av.type);
		Type *et = (at->kind == Type_Array) ? at->Array.elem : at->SimdVector.elem;
		int64_t esz = pir_type_size(et);
		int64_t eal = pir_type_align(et);
		int slot = pir_alloca_type(f, ret_type);
		for (isize i = 1; i < ce->args.count; i++) {
			int64_t lane = 0;
			pir_exact_value_to_i64(type_and_value_of_expr(ce->args[i]).value, &lane);
			int sp = pir_emit_ptr_add_const(f, bp, lane * esz);
			int dp = pir_emit_ptr_add_const(f, slot, (i - 1) * esz);
			pir_emit_copy_mem(f, dp, sp, esz, eal);
		}
		return pir_val_addr(slot, ret_type);
	}

	case BuiltinProc_unreachable: {
		pir_buf_puts(&f->body_buf, "    unreachable\n");
		f->terminated = true;
		return pir_val_void();
	}

	case BuiltinProc_trap:
	case BuiltinProc_debug_trap: {
		pir_buf_puts(&f->body_buf, "    trap\n");
		f->terminated = true;
		return pir_val_void();
	}

	case BuiltinProc_cpu_relax: {
		return pir_val_void();
	}

	case BuiltinProc_alloca: {
		PirVal szv = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[0], t_int), t_int));
		int64_t al = 16;
		if (ce->args.count >= 2) {
			pir_exact_value_to_i64(type_and_value_of_expr(ce->args[1]).value, &al);
		}
		if (al < 1) al = 1;
		int r = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = alloca_dyn %%v%d, align %" PRId64 "\n", r, szv.reg, al);
		return pir_val_scalar(r, ret_type ? ret_type : t_rawptr);
	}

	case BuiltinProc_expect:
	case BuiltinProc_likely:
	case BuiltinProc_unlikely: {
		return pir_emit_expr(f, ce->args[0], ret_type);
	}

	/* Bit-manipulation intrinsics */
	case BuiltinProc_count_ones:
	case BuiltinProc_count_zeros:
	case BuiltinProc_count_leading_zeros:
	case BuiltinProc_count_trailing_zeros:
	case BuiltinProc_count_leading_ones:
	case BuiltinProc_count_trailing_ones:
	case BuiltinProc_reverse_bits:
	case BuiltinProc_byte_swap: {
		Type *ty = ret_type ? ret_type : default_type(type_of_expr(ce->args[0]));
		PirVal v = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[0], ty), ty));
		const char *sty = pir_scalar_type_name(g, ty);
		int r = pir_fresh_reg(f);
		if (id == BuiltinProc_count_ones) {
			pir_buf_printf(&f->body_buf, "    %%v%d = popcnt.%s %%v%d\n", r, sty, v.reg);
		} else if (id == BuiltinProc_count_zeros) {
			int inv = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = not.%s %%v%d\n", inv, sty, v.reg);
			pir_buf_printf(&f->body_buf, "    %%v%d = popcnt.%s %%v%d\n", r, sty, inv);
		} else if (id == BuiltinProc_count_leading_zeros) {
			pir_buf_printf(&f->body_buf, "    %%v%d = clz.%s %%v%d\n", r, sty, v.reg);
		} else if (id == BuiltinProc_count_trailing_zeros) {
			pir_buf_printf(&f->body_buf, "    %%v%d = ctz.%s %%v%d\n", r, sty, v.reg);
		} else if (id == BuiltinProc_count_leading_ones) {
			int inv = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = not.%s %%v%d\n", inv, sty, v.reg);
			pir_buf_printf(&f->body_buf, "    %%v%d = clz.%s %%v%d\n", r, sty, inv);
		} else if (id == BuiltinProc_count_trailing_ones) {
			int inv = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = not.%s %%v%d\n", inv, sty, v.reg);
			pir_buf_printf(&f->body_buf, "    %%v%d = ctz.%s %%v%d\n", r, sty, inv);
		} else if (id == BuiltinProc_reverse_bits) {
			pir_buf_printf(&f->body_buf, "    %%v%d = bitrev.%s %%v%d\n", r, sty, v.reg);
		} else {
			if (pir_type_size(ty) == 1) return v;
			pir_buf_printf(&f->body_buf, "    %%v%d = bswap.%s %%v%d\n", r, sty, v.reg);
		}
		return pir_val_scalar(r, ty);
	}

	/* Overflowing arithmetic -> tuple (T, bool) */
	case BuiltinProc_overflow_add:
	case BuiltinProc_overflow_sub:
	case BuiltinProc_overflow_mul: {
		Type *tup = base_type(ret_type);
		Type *ty = tup->Tuple.variables[0]->type;
		PirVal a = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[0], ty), ty));
		PirVal b = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[1], ty), ty));
		const char *sty = pir_scalar_type_name(g, ty);
		bool uns = pir_type_is_unsigned_int(ty);
		const char *op = (id == BuiltinProc_overflow_add) ? (uns ? "add_ovf_u" : "add_ovf_s")
		               : (id == BuiltinProc_overflow_sub) ? (uns ? "sub_ovf_u" : "sub_ovf_s")
		                                                  : (uns ? "mul_ovf_u" : "mul_ovf_s");
		int rv = pir_fresh_reg(f);
		int ov = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d, %%v%d = %s.%s %%v%d, %%v%d\n", rv, ov, op, sty, a.reg, b.reg);
		int slot = pir_alloca_type(f, tup);
		(void)type_size_of(tup);
		pir_emit_store_scalar(f, rv, pir_emit_ptr_add_const(f, slot, type_offset_of(tup, 0)), ty);
		pir_emit_store_scalar(f, ov, pir_emit_ptr_add_const(f, slot, type_offset_of(tup, 1)), t_bool);
		return pir_val_addr(slot, tup);
	}

	/* Saturating arithmetic */
	case BuiltinProc_saturating_add:
	case BuiltinProc_saturating_sub: {
		Type *ty = ret_type ? ret_type : default_type(type_of_expr(ce->args[0]));
		PirVal a = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[0], ty), ty));
		PirVal b = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[1], ty), ty));
		const char *sty = pir_scalar_type_name(g, ty);
		bool uns = pir_type_is_unsigned_int(ty);
		const char *op = (id == BuiltinProc_saturating_add) ? (uns ? "add_sat_u" : "add_sat_s")
		                                                    : (uns ? "sub_sat_u" : "sub_sat_s");
		int r = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", r, op, sty, a.reg, b.reg);
		return pir_val_scalar(r, ty);
	}

	/* Floating-point hardware primitives */
	case BuiltinProc_sqrt: {
		Type *ty = ret_type ? ret_type : default_type(type_of_expr(ce->args[0]));
		PirVal a = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[0], ty), ty));
		int r = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = fsqrt.%s %%v%d\n", r, pir_scalar_type_name(g, ty), a.reg);
		return pir_val_scalar(r, ty);
	}

	case BuiltinProc_fused_mul_add: {
		Type *ty = ret_type ? ret_type : default_type(type_of_expr(ce->args[0]));
		PirVal a = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[0], ty), ty));
		PirVal b = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[1], ty), ty));
		PirVal c = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[2], ty), ty));
		int r = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = fma.%s %%v%d, %%v%d, %%v%d\n",
		               r, pir_scalar_type_name(g, ty), a.reg, b.reg, c.reg);
		return pir_val_scalar(r, ty);
	}

	/* Memory intrinsics */
	case BuiltinProc_mem_copy:
	case BuiltinProc_mem_copy_non_overlapping: {
		PirVal dst = pir_load_if_addr(f, pir_emit_expr(f, ce->args[0], t_rawptr));
		PirVal src = pir_load_if_addr(f, pir_emit_expr(f, ce->args[1], t_rawptr));
		PirVal len = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[2], t_int), t_int));
		const char *op = (id == BuiltinProc_mem_copy_non_overlapping) ? "memcpy" : "memmove";
		pir_buf_printf(&f->body_buf, "    %s %%v%d, %%v%d, %%v%d, align 1\n", op, dst.reg, src.reg, len.reg);
		return pir_val_void();
	}

	case BuiltinProc_mem_zero:
	case BuiltinProc_mem_zero_volatile: {
		PirVal dst = pir_load_if_addr(f, pir_emit_expr(f, ce->args[0], t_rawptr));
		PirVal len = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[1], t_int), t_int));
		const char *vol = (id == BuiltinProc_mem_zero_volatile) ? " [volatile]" : "";
		pir_buf_printf(&f->body_buf, "    memset %%v%d, 0, %%v%d, align 1%s\n", dst.reg, len.reg, vol);
		return pir_val_void();
	}

	case BuiltinProc_ptr_offset: {
		PirVal p = pir_load_if_addr(f, pir_emit_expr(f, ce->args[0]));
		PirVal off = pir_load_if_addr(f, pir_emit_expr(f, ce->args[1]));
		Type *et = type_deref(p.type);
		int64_t esz = et ? pir_type_size(et) : 1;
		int r = pir_emit_ptr_add_reg(f, p.reg, off.reg, off.type, esz);
		return pir_val_scalar(r, ret_type ? ret_type : p.type);
	}

	case BuiltinProc_ptr_sub: {
		PirVal p1 = pir_load_if_addr(f, pir_emit_expr(f, ce->args[0]));
		PirVal p2 = pir_load_if_addr(f, pir_emit_expr(f, ce->args[1]));
		Type *et = type_deref(p1.type);
		int64_t esz = (et && pir_type_size(et) > 0) ? pir_type_size(et) : 1;
		int i1 = pir_fresh_reg(f), i2 = pir_fresh_reg(f), diff = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = ptrtoint.%s %%v%d\n", i1, ity, p1.reg);
		pir_buf_printf(&f->body_buf, "    %%v%d = ptrtoint.%s %%v%d\n", i2, ity, p2.reg);
		pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %%v%d [wrap]\n", diff, ity, i1, i2);
		if (esz != 1) {
			int q = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = div_s.%s %%v%d, %" PRId64 "\n", q, ity, diff, esz);
			diff = q;
		}
		return pir_val_scalar(diff, t_int);
	}

	case BuiltinProc_volatile_load:
	case BuiltinProc_unaligned_load:
	case BuiltinProc_non_temporal_load: {
		PirVal p = pir_load_if_addr(f, pir_emit_expr(f, ce->args[0]));
		bool is_vol = (id == BuiltinProc_volatile_load);
		int64_t al = (id == BuiltinProc_unaligned_load) ? 1 : pir_type_align(ret_type);
		if (pir_type_is_scalar_ssa(ret_type)) {
			int r = pir_emit_load_scalar(f, p.reg, ret_type, is_vol, al);
			return pir_val_scalar(r, ret_type);
		}
		int slot = pir_alloca_type(f, ret_type);
		pir_emit_copy_mem(f, slot, p.reg, pir_type_size(ret_type), al);
		return pir_val_addr(slot, ret_type);
	}

	case BuiltinProc_volatile_store:
	case BuiltinProc_unaligned_store:
	case BuiltinProc_non_temporal_store: {
		PirVal p = pir_load_if_addr(f, pir_emit_expr(f, ce->args[0]));
		Type *et = type_deref(p.type);
		PirVal v = pir_emit_expr(f, ce->args[1], et);
		bool is_vol = (id == BuiltinProc_volatile_store);
		int64_t al = (id == BuiltinProc_unaligned_store) ? 1 : pir_type_align(et);
		if (pir_type_is_scalar_ssa(et)) {
			v = pir_load_if_addr(f, pir_emit_conv(f, v, et));
			pir_emit_store_scalar(f, v.reg, p.reg, et, is_vol, al);
		} else {
			int vp = pir_ensure_addr(f, v);
			pir_emit_copy_mem(f, p.reg, vp, pir_type_size(et), al);
		}
		return pir_val_void();
	}

	/* Atomics & Fences */
	case BuiltinProc_atomic_type_is_lock_free: {
		return pir_val_scalar(pir_emit_const_int(f, "i8", 1), t_bool);
	}

	case BuiltinProc_atomic_thread_fence:
	case BuiltinProc_atomic_signal_fence: {
		int64_t ord = (ce->args.count >= 1) ? pir_eval_const_order(ce->args[0]) : 5;
		const char *os = (ord == 0) ? "acquire" : pir_atomic_ord_str(ord);
		pir_buf_printf(&f->body_buf, "    fence [%s]\n", os);
		return pir_val_void();
	}

	case BuiltinProc_atomic_load:
	case BuiltinProc_atomic_load_explicit: {
		PirVal p = pir_load_if_addr(f, pir_emit_expr(f, ce->args[0]));
		int64_t ord = (id == BuiltinProc_atomic_load_explicit && ce->args.count >= 2) ? pir_eval_const_order(ce->args[1]) : 5;
		const char *sty = pir_scalar_type_name(g, ret_type);
		int r = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = atomic_load.%s %%v%d [%s]\n", r, sty, p.reg, pir_atomic_load_ord_str(ord));
		return pir_val_scalar(r, ret_type);
	}

	case BuiltinProc_atomic_store:
	case BuiltinProc_atomic_store_explicit: {
		PirVal p = pir_load_if_addr(f, pir_emit_expr(f, ce->args[0]));
		Type *et = type_deref(p.type);
		PirVal v = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[1], et), et));
		int64_t ord = (id == BuiltinProc_atomic_store_explicit && ce->args.count >= 3) ? pir_eval_const_order(ce->args[2]) : 5;
		const char *sty = pir_scalar_type_name(g, et);
		pir_buf_printf(&f->body_buf, "    atomic_store.%s %%v%d, %%v%d [%s]\n", sty, v.reg, p.reg, pir_atomic_store_ord_str(ord));
		return pir_val_void();
	}

	case BuiltinProc_atomic_add:
	case BuiltinProc_atomic_add_explicit:
	case BuiltinProc_atomic_sub:
	case BuiltinProc_atomic_sub_explicit:
	case BuiltinProc_atomic_and:
	case BuiltinProc_atomic_and_explicit:
	case BuiltinProc_atomic_nand:
	case BuiltinProc_atomic_nand_explicit:
	case BuiltinProc_atomic_or:
	case BuiltinProc_atomic_or_explicit:
	case BuiltinProc_atomic_xor:
	case BuiltinProc_atomic_xor_explicit:
	case BuiltinProc_atomic_exchange:
	case BuiltinProc_atomic_exchange_explicit: {
		PirVal p = pir_load_if_addr(f, pir_emit_expr(f, ce->args[0]));
		Type *et = ret_type ? ret_type : type_deref(p.type);
		PirVal v = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[1], et), et));
		int64_t ord = (ce->args.count >= 3) ? pir_eval_const_order(ce->args[2]) : 5;
		const char *op = "add";
		switch (id) {
		case BuiltinProc_atomic_add: case BuiltinProc_atomic_add_explicit: op = "add"; break;
		case BuiltinProc_atomic_sub: case BuiltinProc_atomic_sub_explicit: op = "sub"; break;
		case BuiltinProc_atomic_and: case BuiltinProc_atomic_and_explicit: op = "and"; break;
		case BuiltinProc_atomic_nand: case BuiltinProc_atomic_nand_explicit: op = "nand"; break;
		case BuiltinProc_atomic_or: case BuiltinProc_atomic_or_explicit: op = "or"; break;
		case BuiltinProc_atomic_xor: case BuiltinProc_atomic_xor_explicit: op = "xor"; break;
		case BuiltinProc_atomic_exchange: case BuiltinProc_atomic_exchange_explicit: op = "xchg"; break;
		default: break;
		}
		const char *sty = pir_scalar_type_name(g, et);
		int r = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = atomic_rmw.%s.%s %%v%d, %%v%d [%s]\n",
		               r, op, sty, p.reg, v.reg, pir_atomic_ord_str(ord));
		return pir_val_scalar(r, et);
	}

	case BuiltinProc_atomic_compare_exchange_strong:
	case BuiltinProc_atomic_compare_exchange_strong_explicit:
	case BuiltinProc_atomic_compare_exchange_weak:
	case BuiltinProc_atomic_compare_exchange_weak_explicit: {
		bool is_weak = (id == BuiltinProc_atomic_compare_exchange_weak || id == BuiltinProc_atomic_compare_exchange_weak_explicit);
		Type *tup = base_type(ret_type);
		Type *et = tup->Tuple.variables[0]->type;
		PirVal p   = pir_load_if_addr(f, pir_emit_expr(f, ce->args[0]));
		PirVal exp = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[1], et), et));
		PirVal nw  = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[2], et), et));
		int64_t sord = (ce->args.count >= 4) ? pir_eval_const_order(ce->args[3]) : 5;
		int64_t ford = (ce->args.count >= 5) ? pir_eval_const_order(ce->args[4]) : 5;
		const char *sty = pir_scalar_type_name(g, et);
		int old_r = pir_fresh_reg(f), ok_r = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d, %%v%d = atomic_cmpxchg.%s %%v%d, %%v%d, %%v%d [%s, %s]%s\n",
		               old_r, ok_r, sty, p.reg, exp.reg, nw.reg,
		               pir_atomic_ord_str(sord), pir_atomic_load_ord_str(ford),
		               is_weak ? " [weak]" : "");
		int slot = pir_alloca_type(f, tup);
		(void)type_size_of(tup);
		pir_emit_store_scalar(f, old_r, pir_emit_ptr_add_const(f, slot, type_offset_of(tup, 0)), et);
		pir_emit_store_scalar(f, ok_r,  pir_emit_ptr_add_const(f, slot, type_offset_of(tup, 1)), t_bool);
		return pir_val_addr(slot, tup);
	}

	/* Core SIMD intrinsics (scalarized cleanly over memory-resident #simd[N]T) */
	case BuiltinProc_simd_add:
	case BuiltinProc_simd_sub:
	case BuiltinProc_simd_mul:
	case BuiltinProc_simd_div:
	case BuiltinProc_simd_bit_and:
	case BuiltinProc_simd_bit_or:
	case BuiltinProc_simd_bit_xor:
	case BuiltinProc_simd_bit_and_not:
	case BuiltinProc_simd_min:
	case BuiltinProc_simd_max: {
		Type *vt = base_type(ret_type);
		Type *et = vt->SimdVector.elem;
		int64_t cnt = vt->SimdVector.count;
		int64_t esz = pir_type_size(et);
		const char *sty = pir_scalar_type_name(g, et);
		bool is_flt = pir_type_is_float(et);
		bool is_uns = pir_type_is_unsigned_int(et);
		int pa = pir_ensure_addr(f, pir_emit_expr(f, ce->args[0], ret_type));
		int pb_r = pir_ensure_addr(f, pir_emit_expr(f, ce->args[1], ret_type));
		int dst = pir_alloca_type(f, ret_type);
		for (int64_t i = 0; i < cnt; i++) {
			int ea = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, pa, i * esz), et);
			int eb = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, pb_r, i * esz), et);
			int er = pir_fresh_reg(f);
			switch (id) {
			case BuiltinProc_simd_add:
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d%s\n", er, is_flt ? "fadd" : "add", sty, ea, eb, is_flt ? "" : " [wrap]");
				break;
			case BuiltinProc_simd_sub:
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d%s\n", er, is_flt ? "fsub" : "sub", sty, ea, eb, is_flt ? "" : " [wrap]");
				break;
			case BuiltinProc_simd_mul:
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d%s\n", er, is_flt ? "fmul" : "mul", sty, ea, eb, is_flt ? "" : " [wrap]");
				break;
			case BuiltinProc_simd_div:
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", er, is_flt ? "fdiv" : (is_uns ? "div_u" : "div_s"), sty, ea, eb);
				break;
			case BuiltinProc_simd_bit_and:
				pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", er, sty, ea, eb);
				break;
			case BuiltinProc_simd_bit_or:
				pir_buf_printf(&f->body_buf, "    %%v%d = or.%s %%v%d, %%v%d\n", er, sty, ea, eb);
				break;
			case BuiltinProc_simd_bit_xor:
				pir_buf_printf(&f->body_buf, "    %%v%d = xor.%s %%v%d, %%v%d\n", er, sty, ea, eb);
				break;
			case BuiltinProc_simd_bit_and_not: {
				int nb = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = not.%s %%v%d\n", nb, sty, eb);
				pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", er, sty, ea, nb);
				break;
			}
			case BuiltinProc_simd_min:
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", er, is_flt ? "fmin" : (is_uns ? "min_u" : "min_s"), sty, ea, eb);
				break;
			case BuiltinProc_simd_max:
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", er, is_flt ? "fmax" : (is_uns ? "max_u" : "max_s"), sty, ea, eb);
				break;
			default: break;
			}
			pir_emit_store_scalar(f, er, pir_emit_ptr_add_const(f, dst, i * esz), et);
		}
		return pir_val_addr(dst, ret_type);
	}

	case BuiltinProc_simd_extract: {
		PirVal v = pir_emit_expr(f, ce->args[0]);
		int bp = pir_ensure_addr(f, v);
		PirVal idx = pir_load_if_addr(f, pir_emit_expr(f, ce->args[1], t_int));
		int64_t esz = pir_type_size(ret_type);
		int ep = pir_emit_ptr_add_reg(f, bp, idx.reg, idx.type, esz);
		return pir_val_scalar(pir_emit_load_scalar(f, ep, ret_type), ret_type);
	}

	case BuiltinProc_simd_replace: {
		PirVal v = pir_emit_expr(f, ce->args[0], ret_type);
		int dst = pir_alloca_type(f, ret_type);
		pir_store_val_to_addr(f, v, dst, ret_type);
		Type *et = base_type(ret_type)->SimdVector.elem;
		PirVal idx = pir_load_if_addr(f, pir_emit_expr(f, ce->args[1], t_int));
		PirVal elem = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[2], et), et));
		int ep = pir_emit_ptr_add_reg(f, dst, idx.reg, idx.type, pir_type_size(et));
		pir_emit_store_scalar(f, elem.reg, ep, et);
		return pir_val_addr(dst, ret_type);
	}

	case BuiltinProc_simd_reduce_add_bisect:
	case BuiltinProc_simd_reduce_add_ordered:
	case BuiltinProc_simd_reduce_mul_bisect:
	case BuiltinProc_simd_reduce_mul_ordered:
	case BuiltinProc_simd_reduce_min:
	case BuiltinProc_simd_reduce_max:
	case BuiltinProc_simd_reduce_and:
	case BuiltinProc_simd_reduce_or:
	case BuiltinProc_simd_reduce_xor: {
		PirVal v = pir_emit_expr(f, ce->args[0]);
		Type *vt = base_type(v.type);
		Type *et = vt->SimdVector.elem;
		int64_t cnt = vt->SimdVector.count;
		int64_t esz = pir_type_size(et);
		const char *sty = pir_scalar_type_name(g, et);
		bool is_flt = pir_type_is_float(et);
		bool is_uns = pir_type_is_unsigned_int(et);
		int bp = pir_ensure_addr(f, v);
		int acc = pir_emit_load_scalar(f, bp, et);
		for (int64_t i = 1; i < cnt; i++) {
			int el = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, bp, i * esz), et);
			int nr = pir_fresh_reg(f);
			switch (id) {
			case BuiltinProc_simd_reduce_add_bisect:
			case BuiltinProc_simd_reduce_add_ordered:
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d%s\n", nr, is_flt ? "fadd" : "add", sty, acc, el, is_flt ? "" : " [wrap]");
				break;
			case BuiltinProc_simd_reduce_mul_bisect:
			case BuiltinProc_simd_reduce_mul_ordered:
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d%s\n", nr, is_flt ? "fmul" : "mul", sty, acc, el, is_flt ? "" : " [wrap]");
				break;
			case BuiltinProc_simd_reduce_min:
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", nr, is_flt ? "fmin" : (is_uns ? "min_u" : "min_s"), sty, acc, el);
				break;
			case BuiltinProc_simd_reduce_max:
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", nr, is_flt ? "fmax" : (is_uns ? "max_u" : "max_s"), sty, acc, el);
				break;
			case BuiltinProc_simd_reduce_and:
				pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", nr, sty, acc, el);
				break;
			case BuiltinProc_simd_reduce_or:
				pir_buf_printf(&f->body_buf, "    %%v%d = or.%s %%v%d, %%v%d\n", nr, sty, acc, el);
				break;
			case BuiltinProc_simd_reduce_xor:
				pir_buf_printf(&f->body_buf, "    %%v%d = xor.%s %%v%d, %%v%d\n", nr, sty, acc, el);
				break;
			default: break;
			}
			acc = nr;
		}
		return pir_val_scalar(acc, et);
	}

	case BuiltinProc_transpose: {
		PirVal m = pir_emit_expr(f, ce->args[0]);
		Type *mt = base_type(m.type);
		Type *dt = base_type(ret_type);
		Type *et = mt->Matrix.elem;
		int64_t esz = pir_type_size(et);
		int64_t eal = pir_type_align(et);
		int sp = pir_ensure_addr(f, m);
		int dp = pir_alloca_type(f, ret_type);
		for (int64_t r = 0; r < mt->Matrix.row_count; r++) {
			for (int64_t c = 0; c < mt->Matrix.column_count; c++) {
				int64_t soff = mt->Matrix.is_row_major ? (r * mt->Matrix.stride_in_bytes + c * esz) : (c * mt->Matrix.stride_in_bytes + r * esz);
				int64_t doff = dt->Matrix.is_row_major ? (c * dt->Matrix.stride_in_bytes + r * esz) : (r * dt->Matrix.stride_in_bytes + c * esz);
				pir_emit_copy_mem(f, pir_emit_ptr_add_const(f, dp, doff), pir_emit_ptr_add_const(f, sp, soff), esz, eal);
			}
		}
		return pir_val_addr(dp, ret_type);
	}

	case BuiltinProc_hadamard_product: {
		PirVal a = pir_emit_expr(f, ce->args[0]);
		PirVal b = pir_emit_expr(f, ce->args[1]);
		Type *mt = base_type(ret_type);
		Type *et = mt->Matrix.elem;
		int64_t esz = pir_type_size(et);
		const char *sty = pir_scalar_type_name(g, et);
		bool is_flt = pir_type_is_float(et);
		int pa = pir_ensure_addr(f, a), pb_r = pir_ensure_addr(f, b);
		int dp = pir_alloca_type(f, ret_type);
		for (int64_t r = 0; r < mt->Matrix.row_count; r++) {
			for (int64_t c = 0; c < mt->Matrix.column_count; c++) {
				int64_t off = mt->Matrix.is_row_major ? (r * mt->Matrix.stride_in_bytes + c * esz) : (c * mt->Matrix.stride_in_bytes + r * esz);
				int va = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, pa, off), et);
				int vb = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, pb_r, off), et);
				int vr = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d%s\n", vr, is_flt ? "fmul" : "mul", sty, va, vb, is_flt ? "" : " [wrap]");
				pir_emit_store_scalar(f, vr, pir_emit_ptr_add_const(f, dp, off), et);
			}
		}
		return pir_val_addr(dp, ret_type);
	}

	case BuiltinProc_DIRECTIVE: {
		Ast *p = unparen_expr(ce->proc);
		if (p->kind == Ast_BasicDirective) {
			String dn = p->BasicDirective.name.string;
			if (dn == "location") {
				int loc_slot = pir_emit_source_code_location(f, ce->args.count > 0 ? ce->args[0] : p);
				return pir_val_addr(loc_slot, t_source_code_location);
			}
			if (dn == "caller_location") {
				int loc_slot = pir_emit_source_code_location(f, p);
				return pir_val_addr(loc_slot, t_source_code_location);
			}
		}
		return pir_val_void();
	}

	case BuiltinProc_expand_values: {
		/* Returns struct fields unpacked as a tuple */
		if (ce->args.count < 1 || !ret_type) return pir_val_void();
		PirVal sv = pir_emit_expr(f, ce->args[0]);
		Type *st = base_type(sv.type);
		Type *tup = base_type(ret_type);
		if (st->kind == Type_Struct && tup->kind == Type_Tuple) {
			int sp = pir_ensure_addr(f, sv);
			int dp = pir_alloca_type(f, tup);
			(void)type_size_of(st);
			(void)type_size_of(tup);
			for (isize i = 0; i < st->Struct.fields.count && i < tup->Tuple.variables.count; i++) {
				Type *ft = st->Struct.fields[i]->type;
				int64_t fsz = pir_type_size(ft);
				if (fsz == 0) continue;
				int64_t soff = type_offset_of(st, i);
				int64_t doff = type_offset_of(tup, i);
				pir_emit_copy_mem(f, pir_emit_ptr_add_const(f, dp, doff), pir_emit_ptr_add_const(f, sp, soff), fsz, pir_type_align(ft));
			}
			return pir_val_addr(dp, tup);
		}
		return sv;
	}

	default:
		break;
	}

	/* Handle special intrinsic `__entry_point` */
	if (ce->proc) {
		Ast *p = unparen_expr(ce->proc);
		String bname = {};
		if (p->kind == Ast_SelectorExpr && p->SelectorExpr.selector->kind == Ast_Ident) {
			bname = p->SelectorExpr.selector->Ident.token.string;
		} else if (p->kind == Ast_Ident) {
			bname = p->Ident.token.string;
		}
		if (bname == "__entry_point") {
			if (g->info->entry_point) {
				Entity *ep = g->info->entry_point;
				pir_ensure_proc_declared(g, ep);
				std::string sym = pir_entity_sym(g, ep);
				if (pir_proc_uses_context(ep->type)) {
					int cptr = f->ctx_slot_reg ? f->ctx_slot_reg : f->ctx_param_reg;
					pir_buf_puts(&f->body_buf, "    call ");
					pir_buf_sym_str(&f->body_buf, sym);
					pir_buf_printf(&f->body_buf, "(%%v%d)\n", cptr);
				} else {
					pir_buf_puts(&f->body_buf, "    call ");
					pir_buf_sym_str(&f->body_buf, sym);
					pir_buf_puts(&f->body_buf, "()\n");
				}
			}
			return pir_val_void();
		}
		if (bname == "prefetch_read_instruction" || bname == "prefetch_read_data" ||
		    bname == "prefetch_write_instruction" || bname == "prefetch_write_data") {
			return pir_val_void();
		}
	}

	/* Safe zero fallback for any unhandled non-void intrinsic */
	if (ret_type && !pir_type_is_zero_sized(ret_type)) {
		if (pir_type_is_scalar_ssa(ret_type)) {
			const char *sty = pir_scalar_type_name(g, ret_type);
			int r = pir_fresh_reg(f);
			if (std::strcmp(sty, "ptr") == 0) pir_buf_printf(&f->body_buf, "    %%v%d = const.ptr null\n", r);
			else if (pir_type_is_float(ret_type)) pir_buf_printf(&f->body_buf, "    %%v%d = const.%s 0.0\n", r, sty);
			else pir_buf_printf(&f->body_buf, "    %%v%d = const.%s 0\n", r, sty);
			return pir_val_scalar(r, ret_type);
		}
		int slot = pir_alloca_type(f, ret_type);
		pir_emit_zero_mem(f, slot, pir_type_size(ret_type), pir_type_align(ret_type));
		return pir_val_addr(slot, ret_type);
	}
	return pir_val_void();
}
