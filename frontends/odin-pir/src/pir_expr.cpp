/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Odin expression lowering to PIR v1.0.0 HIR:
 * SSA helpers, type conversions, unary/binary/comparison/string/vector/matrix ops,
 * selectors/bitfields/swizzles, indexing/slicing, compound literals, type assertions,
 * or_else/or_return/or_branch, and direct/indirect/variadic/default/named calls.
 */

#include "pir_internal.hpp"

/* =========================================================================
 * Basic SSA & Memory Helpers
 * ========================================================================= */

static int pir_fresh_reg(PirFunc *f) {
	return f->next_reg++;
}

static std::string pir_fresh_lbl(PirFunc *f, const char *prefix) {
	char buf[64];
	std::snprintf(buf, sizeof(buf), "%s_%d", prefix, f->next_lbl++);
	return std::string(buf);
}

static void pir_emit_label(PirFunc *f, const std::string &lbl) {
	pir_buf_printf(&f->body_buf, ".%s:\n", lbl.c_str());
	f->terminated = false;
}

static void pir_emit_fallthrough(PirFunc *f, const std::string &lbl) {
	if (!f->terminated) {
		pir_buf_printf(&f->body_buf, "    jmp .%s\n", lbl.c_str());
		f->terminated = true;
	}
}

static int pir_alloca_bytes(PirFunc *f, int64_t size, int64_t align) {
	if (size < 0) size = 0;
	if (align < 1) align = 1;
	int r = pir_fresh_reg(f);
	pir_buf_printf(&f->alloca_buf, "    %%v%d = alloca.ptr %" PRId64 ", align %" PRId64 "\n", r, size, align);
	return r;
}

static int pir_alloca_type(PirFunc *f, Type *t) {
	int64_t sz = pir_type_size(t);
	int64_t al = pir_type_align(t);
	return pir_alloca_bytes(f, sz, al);
}

static void pir_emit_loc(PirFunc *f, Ast *node) {
	if (!f->gen->cfg.emit_debug_loc || !node || f->terminated) return;
	TokenPos pos = ast_token(node).pos;
	if (pos.file_id <= 0 || pos.line <= 0) return;
	AstFile *af = nullptr;
	for (auto &kv : f->gen->file_ids) {
		if (kv.first && kv.first->id == pos.file_id) {
			af = kv.first;
			break;
		}
	}
	int fid = 0;
	if (af) {
		auto it = f->gen->file_ids.find(af);
		if (it != f->gen->file_ids.end()) fid = it->second;
	}
	if (fid == f->last_dbg_file && pos.line == f->last_dbg_line) return;
	f->last_dbg_file = fid;
	f->last_dbg_line = pos.line;
	int col = pos.column > 0 ? pos.column : 1;
	pir_buf_printf(&f->body_buf, "    loc %d, %d, %d\n", fid, pos.line, col);
}

static int pir_emit_const_int(PirFunc *f, const char *ity, int64_t val) {
	int r = pir_fresh_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %" PRId64 "\n", r, ity, val);
	return r;
}

static int pir_emit_const_uint(PirFunc *f, const char *ity, uint64_t val) {
	int r = pir_fresh_reg(f);
	if (std::strcmp(ity, "i128") == 0) {
		pir_buf_printf(&f->body_buf, "    %%v%d = const.i128 0x%" PRIx64 "\n", r, val);
	} else {
		pir_buf_printf(&f->body_buf, "    %%v%d = const.%s %" PRId64 "\n", r, ity, static_cast<int64_t>(val));
	}
	return r;
}

static int pir_emit_const_i128_parts(PirFunc *f, uint64_t lo, uint64_t hi) {
	int r = pir_fresh_reg(f);
	if (hi == 0) {
		pir_buf_printf(&f->body_buf, "    %%v%d = const.i128 0x%" PRIx64 "\n", r, lo);
	} else {
		pir_buf_printf(&f->body_buf, "    %%v%d = const.i128 0x%" PRIx64 "%016" PRIx64 "\n", r, hi, lo);
	}
	return r;
}

static int pir_emit_const_f64(PirFunc *f, Type *ft, double val) {
	const char *sty = pir_scalar_type_name(f->gen, ft);
	int r = pir_fresh_reg(f);
	if (std::strcmp(sty, "f16") == 0) {
		std::string h = pir_format_f16_hex(pir_f32_to_f16_bits(static_cast<float>(val)));
		pir_buf_printf(&f->body_buf, "    %%v%d = const.f16 %s\n", r, h.c_str());
	} else if (std::strcmp(sty, "f32") == 0) {
		std::string h = pir_format_f32_hex(static_cast<float>(val));
		pir_buf_printf(&f->body_buf, "    %%v%d = const.f32 %s\n", r, h.c_str());
	} else {
		std::string h = pir_format_f64_hex(val);
		pir_buf_printf(&f->body_buf, "    %%v%d = const.f64 %s\n", r, h.c_str());
	}
	return r;
}

static int pir_emit_const_null(PirFunc *f) {
	int r = pir_fresh_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = const.ptr null\n", r);
	return r;
}

static void pir_emit_zero_mem(PirFunc *f, int dst_ptr, int64_t size, int64_t align) {
	if (size <= 0 || f->terminated) return;
	if (align < 1) align = 1;
	int len_r = pir_emit_const_int(f, pir_ptr_int_type(f->gen), size);
	pir_buf_printf(&f->body_buf, "    memset %%v%d, 0, %%v%d, align %" PRId64 "\n", dst_ptr, len_r, align);
}

static void pir_emit_copy_mem(PirFunc *f, int dst_ptr, int src_ptr, int64_t size, int64_t align) {
	if (size <= 0 || f->terminated || dst_ptr == src_ptr) return;
	if (align < 1) align = 1;
	int len_r = pir_emit_const_int(f, pir_ptr_int_type(f->gen), size);
	pir_buf_printf(&f->body_buf, "    memcpy %%v%d, %%v%d, %%v%d, align %" PRId64 "\n", dst_ptr, src_ptr, len_r, align);
}

static int pir_emit_ptr_add_const(PirFunc *f, int base_ptr, int64_t offset) {
	if (offset == 0) return base_ptr;
	int r = pir_fresh_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = ptr_add.%s %%v%d, %" PRId64 "\n",
	               r, pir_ptr_int_type(f->gen), base_ptr, offset);
	return r;
}

static int pir_emit_int_resize(PirFunc *f, int reg, Type *src_t, const char *dst_ty, bool is_signed) {
	const char *src_ty = pir_scalar_type_name(f->gen, src_t);
	if (std::strcmp(src_ty, dst_ty) == 0) return reg;
	auto bits_of = [](const char *s) -> int {
		if (std::strcmp(s, "i8") == 0)   return 8;
		if (std::strcmp(s, "i16") == 0)  return 16;
		if (std::strcmp(s, "i32") == 0)  return 32;
		if (std::strcmp(s, "i64") == 0)  return 64;
		if (std::strcmp(s, "i128") == 0) return 128;
		return 64;
	};
	int sb = bits_of(src_ty), db = bits_of(dst_ty);
	if (sb == db) return reg;
	int r = pir_fresh_reg(f);
	if (db < sb) {
		pir_buf_printf(&f->body_buf, "    %%v%d = trunc.%s %%v%d\n", r, dst_ty, reg);
	} else {
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n", r, is_signed ? "sext" : "zext", dst_ty, reg);
	}
	return r;
}

static int pir_emit_ptr_add_reg(PirFunc *f, int base_ptr, int idx_reg, Type *idx_type, int64_t elem_size) {
	const char *ity = pir_ptr_int_type(f->gen);
	int idx_p = pir_emit_int_resize(f, idx_reg, idx_type ? idx_type : t_int, ity,
	                                idx_type ? pir_type_is_signed_int(idx_type) : true);
	int off_r = idx_p;
	if (elem_size == 0) return base_ptr;
	if (elem_size != 1) {
		off_r = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = mul.%s %%v%d, %" PRId64 " [wrap]\n", off_r, ity, idx_p, elem_size);
	}
	int r = pir_fresh_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = ptr_add.%s %%v%d, %%v%d\n", r, ity, base_ptr, off_r);
	return r;
}

static PirVal pir_emit_endian_swap_if_needed(PirFunc *f, PirVal v, bool /*to_native*/) {
	if (!v.type || v.is_addr || !pir_type_is_endian_swapped(f->gen, v.type)) return v;
	int64_t sz = pir_type_size(v.type);
	if (sz <= 1) return v;
	const char *sty = pir_scalar_type_name(f->gen, v.type);
	const char *ity = pir_int_type_for_size(sz);
	if (pir_type_is_float(v.type)) {
		int bi = pir_fresh_reg(f), sw = pir_fresh_reg(f), bf = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n", bi, ity, v.reg);
		pir_buf_printf(&f->body_buf, "    %%v%d = bswap.%s %%v%d\n", sw, ity, bi);
		pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n", bf, sty, sw);
		return pir_val_scalar(bf, v.type);
	} else {
		int sw = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = bswap.%s %%v%d\n", sw, sty, v.reg);
		return pir_val_scalar(sw, v.type);
	}
}

static int pir_emit_load_scalar(PirFunc *f, int ptr_reg, Type *t, bool is_volatile, int64_t align_override) {
	const char *sty = pir_scalar_type_name(f->gen, t);
	int64_t al = align_override > 0 ? align_override : pir_type_align(t);
	int r = pir_fresh_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = load.%s %%v%d, align %" PRId64 "%s\n",
	               r, sty, ptr_reg, al, is_volatile ? " [volatile]" : "");
	if (pir_type_is_endian_swapped(f->gen, t)) {
		return pir_emit_endian_swap_if_needed(f, pir_val_scalar(r, t), true).reg;
	}
	return r;
}

static void pir_emit_store_scalar(PirFunc *f, int val_reg, int ptr_reg, Type *t, bool is_volatile, int64_t align_override) {
	if (f->terminated) return;
	if (pir_type_is_endian_swapped(f->gen, t)) {
		val_reg = pir_emit_endian_swap_if_needed(f, pir_val_scalar(val_reg, t), false).reg;
	}
	const char *sty = pir_scalar_type_name(f->gen, t);
	int64_t al = align_override > 0 ? align_override : pir_type_align(t);
	pir_buf_printf(&f->body_buf, "    store.%s %%v%d, %%v%d, align %" PRId64 "%s\n",
	               sty, val_reg, ptr_reg, al, is_volatile ? " [volatile]" : "");
}

static PirVal pir_load_if_addr(PirFunc *f, PirVal v) {
	if (!v.is_addr || !v.type) return v;
	if (!pir_type_is_scalar_ssa(v.type)) return v;
	int r = pir_emit_load_scalar(f, v.reg, v.type, false, v.mem_align);
	return pir_val_scalar(r, v.type);
}

static int pir_ensure_addr(PirFunc *f, PirVal v) {
	if (v.is_addr) return v.reg;
	if (!v.type || pir_type_is_zero_sized(v.type)) {
		return pir_alloca_bytes(f, 0, 1);
	}
	int slot = pir_alloca_type(f, v.type);
	pir_emit_store_scalar(f, v.reg, slot, v.type);
	return slot;
}

static void pir_store_val_to_addr(PirFunc *f, PirVal v, int dst_ptr, Type *dst_type, int64_t align_override) {
	if (f->terminated || !dst_type || pir_type_is_zero_sized(dst_type)) return;
	if (v.type && !are_types_identical(base_type(v.type), base_type(dst_type))) {
		v = pir_emit_conv(f, v, dst_type);
	}
	int64_t al = align_override > 0 ? align_override : pir_type_align(dst_type);
	if (pir_type_is_scalar_ssa(dst_type)) {
		v = pir_load_if_addr(f, v);
		pir_emit_store_scalar(f, v.reg, dst_ptr, dst_type, false, al);
	} else {
		int sp = pir_ensure_addr(f, v);
		if (v.mem_align > 0 && v.mem_align < al) al = v.mem_align;
		pir_emit_copy_mem(f, dst_ptr, sp, pir_type_size(dst_type), al);
	}
}

static int pir_emit_to_bool_i8(PirFunc *f, PirVal v) {
	v = pir_load_if_addr(f, v);
	if (!v.type) return pir_emit_const_int(f, "i8", 0);
	const char *sty = pir_scalar_type_name(f->gen, v.type);
	if (std::strcmp(sty, "ptr") == 0) {
		int r = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.ptr %%v%d, null\n", r, v.reg);
		return r;
	}
	if (pir_type_is_float(v.type)) {
		int r = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = fcmp_one.%s %%v%d, 0.0\n", r, sty, v.reg);
		return r;
	}
	int r = pir_fresh_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, 0\n", r, sty, v.reg);
	return r;
}

/* =========================================================================
 * Type Conversions (implicit & explicit)
 * ========================================================================= */

static PirVal pir_emit_conv(PirFunc *f, PirVal src, Type *dst_type) {
	PirGen *g = f->gen;
	if (!dst_type || !src.type) return src;
	Type *st = base_type(src.type);
	Type *dt = base_type(dst_type);

	if (are_types_identical(st, dt)) {
		src.type = dst_type;
		return src;
	}

	if (pir_type_is_zero_sized(dt)) {
		return pir_val_addr(pir_alloca_bytes(f, 0, pir_type_align(dt)), dst_type);
	}

	/* Untyped nil -> zero value of any destination type */
	if (st->kind == Type_Basic && st->Basic.kind == Basic_UntypedNil) {
		if (pir_type_is_scalar_ssa(dt)) {
			const char *dty = pir_scalar_type_name(g, dt);
			if (std::strcmp(dty, "ptr") == 0) return pir_val_scalar(pir_emit_const_null(f), dst_type);
			return pir_val_scalar(pir_emit_const_int(f, dty, 0), dst_type);
		}
		int slot = pir_alloca_type(f, dst_type);
		pir_emit_zero_mem(f, slot, pir_type_size(dst_type), pir_type_align(dst_type));
		return pir_val_addr(slot, dst_type);
	}

	/* Target is `any`: { data: ptr, id: typeid } */
	if (dt->kind == Type_Basic && dt->Basic.kind == Basic_any) {
		int slot = pir_alloca_type(f, dst_type);
		int64_t pb = g->cfg.target_info.ptr_bytes;
		int data_ptr = pir_ensure_addr(f, src);
		uint64_t tid = type_hash_canonical_type(default_type(src.type));
		int id_reg = pir_emit_const_uint(f, pir_ptr_int_type(g), tid);
		pir_emit_store_scalar(f, data_ptr, slot, t_rawptr);
		pir_emit_store_scalar(f, id_reg, pir_emit_ptr_add_const(f, slot, pb), t_typeid);
		return pir_val_addr(slot, dst_type);
	}

	/* Target is Union: wrap variant into union */
	if (dt->kind == Type_Union) {
		if (is_type_union_maybe_pointer_original_alignment(dt)) {
			PirVal sv = pir_emit_conv(f, src, dt->Union.variants[0]);
			sv = pir_load_if_addr(f, sv);
			return pir_val_scalar(sv.reg, dst_type);
		}
		int slot = pir_alloca_type(f, dst_type);
		pir_emit_zero_mem(f, slot, pir_type_size(dst_type), pir_type_align(dst_type));
		Type *vt = src.type;
		int64_t tag = pir_union_variant_index(dt, vt);
		/* Find exact matching variant type if needed */
		if (tag < 0) {
			for (Type *cand : dt->Union.variants) {
				if (are_types_identical(base_type(cand), base_type(vt))) {
					vt = cand;
					tag = pir_union_variant_index(dt, cand);
					break;
				}
			}
		}
		if (tag >= 0) {
			pir_store_val_to_addr(f, src, slot, vt);
			int64_t tsz = union_tag_size(dt);
			if (tsz > 0) {
				int64_t toff = align_formula(dt->Union.variant_block_size.load(), tsz);
				int tr = pir_emit_const_int(f, pir_int_type_for_size(tsz), tag);
				pir_emit_store_scalar(f, tr, pir_emit_ptr_add_const(f, slot, toff), union_tag_type(dt));
			}
		}
		return pir_val_addr(slot, dst_type);
	}

	/* String <-> []u8 / []byte / cstring */
	if (st->kind == Type_Basic && st->Basic.kind == Basic_string && dt->kind == Type_Slice) {
		int sp = pir_ensure_addr(f, src);
		return pir_val_addr(sp, dst_type);
	}
	if (st->kind == Type_Slice && dt->kind == Type_Basic && dt->Basic.kind == Basic_string) {
		int sp = pir_ensure_addr(f, src);
		return pir_val_addr(sp, dst_type);
	}
	if (st->kind == Type_Basic && st->Basic.kind == Basic_cstring && dt->kind == Type_Basic && dt->Basic.kind == Basic_string) {
		PirVal cs = pir_load_if_addr(f, src);
		int slot = pir_alloca_type(f, dst_type);
		int64_t pb = g->cfg.target_info.ptr_bytes;
		const char *ity = pir_ptr_int_type(g);
		pir_emit_extern_libc(g, "strlen", "(ptr) -> " + std::string(ity) + " cc \"c\"");
		pir_emit_store_scalar(f, cs.reg, slot, t_rawptr);
		int len_slot = pir_emit_ptr_add_const(f, slot, pb);
		pir_emit_store_scalar(f, pir_emit_const_int(f, ity, 0), len_slot, t_int);
		int is_nil = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.ptr %%v%d, null\n", is_nil, cs.reg);
		std::string lc = pir_fresh_lbl(f, "c2s_c"), ld = pir_fresh_lbl(f, "c2s_d");
		pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", is_nil, ld.c_str(), lc.c_str());
		f->terminated = true;
		pir_emit_label(f, lc);
		int lr = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = call @strlen(%%v%d)\n", lr, cs.reg);
		pir_emit_store_scalar(f, lr, len_slot, t_int);
		pir_emit_fallthrough(f, ld);
		pir_emit_label(f, ld);
		return pir_val_addr(slot, dst_type);
	}

	/* Scalar broadcast to array or SIMD vector */
	if ((dt->kind == Type_Array || dt->kind == Type_SimdVector) && pir_type_is_scalar_ssa(st)) {
		Type *et = (dt->kind == Type_Array) ? dt->Array.elem : dt->SimdVector.elem;
		int64_t cnt = (dt->kind == Type_Array) ? dt->Array.count : dt->SimdVector.count;
		int64_t esz = pir_type_size(et);
		PirVal ev = pir_load_if_addr(f, pir_emit_conv(f, src, et));
		int slot = pir_alloca_type(f, dst_type);
		for (int64_t i = 0; i < cnt; i++) {
			pir_emit_store_scalar(f, ev.reg, pir_emit_ptr_add_const(f, slot, i * esz), et);
		}
		return pir_val_addr(slot, dst_type);
	}

	/* Float -> Complex / Quaternion promotion */
	if (is_type_complex(dt) && !is_type_complex(st)) {
		Type *et = (dt->Basic.kind == Basic_complex32) ? t_f16 : (dt->Basic.kind == Basic_complex64 ? t_f32 : t_f64);
		int slot = pir_alloca_type(f, dst_type);
		PirVal re = pir_load_if_addr(f, pir_emit_conv(f, src, et));
		int im = pir_emit_const_f64(f, et, 0.0);
		pir_emit_store_scalar(f, re.reg, slot, et);
		pir_emit_store_scalar(f, im, pir_emit_ptr_add_const(f, slot, pir_type_size(et)), et);
		return pir_val_addr(slot, dst_type);
	}
	if (is_type_complex(dt) && is_type_complex(st)) {
		Type *set = (st->Basic.kind == Basic_complex32) ? t_f16 : (st->Basic.kind == Basic_complex64 ? t_f32 : t_f64);
		Type *det = (dt->Basic.kind == Basic_complex32) ? t_f16 : (dt->Basic.kind == Basic_complex64 ? t_f32 : t_f64);
		int sp = pir_ensure_addr(f, src);
		int slot = pir_alloca_type(f, dst_type);
		PirVal re = pir_emit_conv(f, pir_val_scalar(pir_emit_load_scalar(f, sp, set), set), det);
		PirVal im = pir_emit_conv(f, pir_val_scalar(pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, sp, pir_type_size(set)), set), set), det);
		pir_emit_store_scalar(f, re.reg, slot, det);
		pir_emit_store_scalar(f, im.reg, pir_emit_ptr_add_const(f, slot, pir_type_size(det)), det);
		return pir_val_addr(slot, dst_type);
	}

	/* Scalar-to-scalar conversions */
	if (pir_type_is_scalar_ssa(st) && pir_type_is_scalar_ssa(dt)) {
		src = pir_load_if_addr(f, src);
		const char *sty = pir_scalar_type_name(g, st);
		const char *dty = pir_scalar_type_name(g, dt);

		if (pir_type_is_bool(dt)) {
			int b = pir_emit_to_bool_i8(f, src);
			if (std::strcmp(dty, "i8") == 0) return pir_val_scalar(b, dst_type);
			int ext = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = zext.%s %%v%d\n", ext, dty, b);
			return pir_val_scalar(ext, dst_type);
		}

		if (std::strcmp(sty, dty) == 0) {
			return pir_val_scalar(src.reg, dst_type);
		}

		bool s_ptr = (std::strcmp(sty, "ptr") == 0);
		bool d_ptr = (std::strcmp(dty, "ptr") == 0);
		bool s_flt = pir_type_is_float(st);
		bool d_flt = pir_type_is_float(dt);

		if (s_ptr && d_ptr) return pir_val_scalar(src.reg, dst_type);
		if (s_ptr && !d_ptr) {
			int r = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = ptrtoint.%s %%v%d\n", r, dty, src.reg);
			return pir_val_scalar(r, dst_type);
		}
		if (!s_ptr && d_ptr) {
			int r = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = inttoptr.ptr %%v%d\n", r, src.reg);
			return pir_val_scalar(r, dst_type);
		}
		if (s_flt && d_flt) {
			int r = pir_fresh_reg(f);
			const char *op = (pir_type_size(dt) > pir_type_size(st)) ? "fpext" : "fptrunc";
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n", r, op, dty, src.reg);
			return pir_val_scalar(r, dst_type);
		}
		if (s_flt && !d_flt) {
			int r = pir_fresh_reg(f);
			const char *op = pir_type_is_unsigned_int(dt) ? "fptoui" : "fptosi";
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d [sat]\n", r, op, dty, src.reg);
			return pir_val_scalar(r, dst_type);
		}
		if (!s_flt && d_flt) {
			int r = pir_fresh_reg(f);
			const char *op = pir_type_is_unsigned_int(st) ? "uitofp" : "sitofp";
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n", r, op, dty, src.reg);
			return pir_val_scalar(r, dst_type);
		}
		/* Int-to-int resize */
		int r = pir_emit_int_resize(f, src.reg, st, dty, pir_type_is_signed_int(st));
		return pir_val_scalar(r, dst_type);
	}

	/* Aggregate-to-aggregate with same size (e.g. distinct struct/array/slice) */
	if (pir_type_size(st) == pir_type_size(dt)) {
		int sp = pir_ensure_addr(f, src);
		return pir_val_addr(sp, dst_type);
	}

	return src;
}

/* =========================================================================
 * Source_Code_Location synthesis for #caller_location / #location
 * ========================================================================= */

static int pir_emit_source_code_location(PirFunc *f, Ast *node) {
	PirGen *g = f->gen;
	int slot = pir_alloca_type(f, t_source_code_location);
	pir_emit_zero_mem(f, slot, pir_type_size(t_source_code_location), pir_type_align(t_source_code_location));
	if (!t_source_code_location || !node) return slot;

	TokenPos pos = ast_token(node).pos;
	int64_t pb = g->cfg.target_info.ptr_bytes;
	const char *ity = pir_ptr_int_type(g);

	int64_t off_file = pir_struct_field_off(t_source_code_location, "file_path");
	int64_t off_line = pir_struct_field_off(t_source_code_location, "line");
	int64_t off_col  = pir_struct_field_off(t_source_code_location, "column");
	int64_t off_proc = pir_struct_field_off(t_source_code_location, "procedure");

	String file_path = get_file_path_string(pos.file_id);
	if (off_file >= 0 && file_path.len > 0) {
		std::string fsym = pir_intern_raw_str(g, file_path.text, static_cast<size_t>(file_path.len));
		int fp = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = addr ", fp);
		pir_buf_sym_str(&f->body_buf, fsym);
		pir_buf_putc(&f->body_buf, '\n');
		pir_emit_store_scalar(f, fp, pir_emit_ptr_add_const(f, slot, off_file), t_rawptr);
		pir_emit_store_scalar(f, pir_emit_const_int(f, ity, file_path.len), pir_emit_ptr_add_const(f, slot, off_file + pb), t_int);
	}
	if (off_line >= 0) {
		pir_emit_store_scalar(f, pir_emit_const_int(f, "i32", pos.line), pir_emit_ptr_add_const(f, slot, off_line), t_i32);
	}
	if (off_col >= 0) {
		pir_emit_store_scalar(f, pir_emit_const_int(f, "i32", pos.column), pir_emit_ptr_add_const(f, slot, off_col), t_i32);
	}
	if (off_proc >= 0 && !f->sym_name.empty()) {
		std::string psym = pir_intern_cstr(g, f->sym_name.c_str(), f->sym_name.size());
		int pp = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = addr ", pp);
		pir_buf_sym_str(&f->body_buf, psym);
		pir_buf_putc(&f->body_buf, '\n');
		pir_emit_store_scalar(f, pp, pir_emit_ptr_add_const(f, slot, off_proc), t_rawptr);
		pir_emit_store_scalar(f, pir_emit_const_int(f, ity, static_cast<int64_t>(f->sym_name.size())),
		                      pir_emit_ptr_add_const(f, slot, off_proc + pb), t_int);
	}
	return slot;
}

/* =========================================================================
 * Emit ExactValue as runtime PirVal
 * ========================================================================= */

static PirVal pir_emit_exact_value(PirFunc *f, ExactValue const &v, Type *t) {
	PirGen *g = f->gen;
	t = default_type(t);
	if (!t || pir_type_is_zero_sized(t)) return pir_val_void();

	if (pir_type_is_scalar_ssa(t)) {
		Type *bt = base_type(t);
		const char *sty = pir_scalar_type_name(g, t);
		if (v.kind == ExactValue_Procedure && v.value_procedure) {
			Entity *pe = entity_of_node(v.value_procedure);
			if (pe) {
				pir_ensure_proc_declared(g, pe);
				int r = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
				pir_buf_sym_str(&f->body_buf, pir_entity_sym(g, pe));
				pir_buf_putc(&f->body_buf, '\n');
				return pir_val_scalar(r, t);
			}
		}
		if (v.kind == ExactValue_String && (bt->kind == Type_Basic && bt->Basic.kind == Basic_cstring)) {
			std::string sym = pir_intern_raw_str(g, v.value_string.text, static_cast<size_t>(v.value_string.len));
			int r = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
			pir_buf_sym_str(&f->body_buf, sym);
			pir_buf_putc(&f->body_buf, '\n');
			return pir_val_scalar(r, t);
		}
		if (pir_type_is_float(t)) {
			double d = 0.0;
			pir_exact_value_to_f64(v, &d);
			return pir_val_scalar(pir_emit_const_f64(f, t, d), t);
		}
		if (std::strcmp(sty, "ptr") == 0) {
			uint64_t u = 0;
			if (pir_exact_value_to_u64(v, &u) && u != 0) {
				int ir = pir_emit_const_uint(f, pir_ptr_int_type(g), u);
				int pr = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = inttoptr.ptr %%v%d\n", pr, ir);
				return pir_val_scalar(pr, t);
			}
			return pir_val_scalar(pir_emit_const_null(f), t);
		}
		if (std::strcmp(sty, "i128") == 0) {
			uint64_t lo = 0, hi = 0;
			pir_exact_value_to_i128(v, &lo, &hi);
			return pir_val_scalar(pir_emit_const_i128_parts(f, lo, hi), t);
		}
		uint64_t u = 0;
		if (pir_exact_value_to_u64(v, &u)) {
			return pir_val_scalar(pir_emit_const_uint(f, sty, u), t);
		}
		int64_t s = 0;
		pir_exact_value_to_i64(v, &s);
		return pir_val_scalar(pir_emit_const_int(f, sty, s), t);
	}

	/* Aggregate constant (string, complex, quaternion, compound, etc.) -> emit static data & return addr */
	PirConstBlob blob;
	if (pir_serialize_exact_value(g, v, t, &blob, 0)) {
		int id = g->next_anon_id++;
		char sbuf[64];
		std::snprintf(sbuf, sizeof(sbuf), "__oconst_%d", id);
		std::string sym(sbuf);
		pir_emit_blob_decl(g, "", "data", sym, pir_type_align(t), blob);
		int r = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
		pir_buf_sym_str(&f->body_buf, sym);
		pir_buf_putc(&f->body_buf, '\n');
		return pir_val_addr(r, t);
	}

	int slot = pir_alloca_type(f, t);
	pir_emit_zero_mem(f, slot, pir_type_size(t), pir_type_align(t));
	return pir_val_addr(slot, t);
}

/* =========================================================================
 * Comparison & Equality Helpers (scalars, strings, structs, arrays, unions)
 * ========================================================================= */

static PirVal pir_emit_compare(PirFunc *f, TokenKind op, PirVal lhs, PirVal rhs) {
	PirGen *g = f->gen;
	Type *lt = base_type(lhs.type);
	Type *rt = base_type(rhs.type);
	const char *ity = pir_ptr_int_type(g);
	int64_t pb = g->cfg.target_info.ptr_bytes;

	/* Compare against untyped nil */
	bool l_nil = (lt && lt->kind == Type_Basic && lt->Basic.kind == Basic_UntypedNil);
	bool r_nil = (rt && rt->kind == Type_Basic && rt->Basic.kind == Basic_UntypedNil);
	if (l_nil || r_nil) {
		PirVal non_nil = l_nil ? rhs : lhs;
		Type *nt = base_type(non_nil.type);
		if (!nt) return pir_val_scalar(pir_emit_const_int(f, "i8", op == Token_CmpEq ? 1 : 0), t_bool);

		if (nt->kind == Type_Union && !is_type_union_maybe_pointer_original_alignment(nt)) {
			int bp = pir_ensure_addr(f, non_nil);
			int64_t tsz = union_tag_size(nt);
			int64_t toff = align_formula(nt->Union.variant_block_size.load(), tsz);
			int tag = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, bp, toff), union_tag_type(nt));
			int r = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, 0\n",
			               r, (op == Token_CmpEq) ? "cmp_eq" : "cmp_ne", pir_int_type_for_size(tsz), tag);
			return pir_val_scalar(r, t_bool);
		}
		if (nt->kind == Type_Slice || nt->kind == Type_DynamicArray ||
		    (nt->kind == Type_Basic && (nt->Basic.kind == Basic_string || nt->Basic.kind == Basic_any))) {
			int bp = pir_ensure_addr(f, non_nil);
			int dp = pir_emit_load_scalar(f, bp, t_rawptr);
			int r = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.ptr %%v%d, null\n",
			               r, (op == Token_CmpEq) ? "cmp_eq" : "cmp_ne", dp);
			return pir_val_scalar(r, t_bool);
		}
		if (nt->kind == Type_Map) {
			int bp = pir_ensure_addr(f, non_nil);
			int dp = pir_emit_load_scalar(f, bp, t_uintptr);
			int r = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, 0\n",
			               r, (op == Token_CmpEq) ? "cmp_eq" : "cmp_ne", ity, dp);
			return pir_val_scalar(r, t_bool);
		}
		non_nil = pir_load_if_addr(f, non_nil);
		const char *sty = pir_scalar_type_name(g, nt);
		int r = pir_fresh_reg(f);
		if (std::strcmp(sty, "ptr") == 0) {
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.ptr %%v%d, null\n",
			               r, (op == Token_CmpEq) ? "cmp_eq" : "cmp_ne", non_nil.reg);
		} else {
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, 0\n",
			               r, (op == Token_CmpEq) ? "cmp_eq" : "cmp_ne", sty, non_nil.reg);
		}
		return pir_val_scalar(r, t_bool);
	}

	/* String comparison (==, !=, <, <=, >, >=) */
	if (lt && lt->kind == Type_Basic && lt->Basic.kind == Basic_string) {
		int lp = pir_ensure_addr(f, lhs);
		int rp = pir_ensure_addr(f, rhs);
		int ldata = pir_emit_load_scalar(f, lp, t_rawptr);
		int llen  = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, lp, pb), t_int);
		int rdata = pir_emit_load_scalar(f, rp, t_rawptr);
		int rlen  = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, rp, pb), t_int);

		pir_emit_extern_libc(g, "memcmp", "(ptr, ptr, " + std::string(ity) + ") -> i32 cc \"c\"");
		int res_slot = pir_alloca_type(f, t_bool);

		if (op == Token_CmpEq || op == Token_NotEq) {
			pir_emit_store_scalar(f, pir_emit_const_int(f, "i8", op == Token_CmpEq ? 0 : 1), res_slot, t_bool);
			int len_eq = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, %%v%d\n", len_eq, ity, llen, rlen);
			std::string l_chk = pir_fresh_lbl(f, "streq_c"), l_mc = pir_fresh_lbl(f, "streq_m"), l_done = pir_fresh_lbl(f, "streq_d");
			pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", len_eq, l_chk.c_str(), l_done.c_str());
			f->terminated = true;
			pir_emit_label(f, l_chk);
			int is_z = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, 0\n", is_z, ity, llen);
			pir_emit_store_scalar(f, pir_emit_const_int(f, "i8", op == Token_CmpEq ? 1 : 0), res_slot, t_bool);
			pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", is_z, l_done.c_str(), l_mc.c_str());
			f->terminated = true;
			pir_emit_label(f, l_mc);
			int mc = pir_fresh_reg(f), cmp = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = call @memcmp(%%v%d, %%v%d, %%v%d)\n", mc, ldata, rdata, llen);
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.i32 %%v%d, 0\n", cmp, (op == Token_CmpEq) ? "cmp_eq" : "cmp_ne", mc);
			pir_emit_store_scalar(f, cmp, res_slot, t_bool);
			pir_emit_fallthrough(f, l_done);
			pir_emit_label(f, l_done);
			return pir_val_scalar(pir_emit_load_scalar(f, res_slot, t_bool), t_bool);
		} else {
			int minl = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = min_s.%s %%v%d, %%v%d\n", minl, ity, llen, rlen);
			int mc_slot = pir_alloca_type(f, t_i32);
			pir_emit_store_scalar(f, pir_emit_const_int(f, "i32", 0), mc_slot, t_i32);
			int has_b = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = cmp_gt_s.%s %%v%d, 0\n", has_b, ity, minl);
			std::string l_mc = pir_fresh_lbl(f, "strcmp_m"), l_after = pir_fresh_lbl(f, "strcmp_a");
			pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", has_b, l_mc.c_str(), l_after.c_str());
			f->terminated = true;
			pir_emit_label(f, l_mc);
			int mc = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = call @memcmp(%%v%d, %%v%d, %%v%d)\n", mc, ldata, rdata, minl);
			pir_emit_store_scalar(f, mc, mc_slot, t_i32);
			pir_emit_fallthrough(f, l_after);
			pir_emit_label(f, l_after);
			int mcv = pir_emit_load_scalar(f, mc_slot, t_i32);
			int mc_ne = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.i32 %%v%d, 0\n", mc_ne, mcv);
			const char *cop = (op == Token_Lt) ? "cmp_lt_s" : (op == Token_LtEq ? "cmp_le_s" : (op == Token_Gt ? "cmp_gt_s" : "cmp_ge_s"));
			int c1 = pir_fresh_reg(f), c2 = pir_fresh_reg(f), sel = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.i32 %%v%d, 0\n", c1, cop, mcv);
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", c2, cop, ity, llen, rlen);
			pir_buf_printf(&f->body_buf, "    %%v%d = select.i8 %%v%d, %%v%d, %%v%d\n", sel, mc_ne, c1, c2);
			return pir_val_scalar(sel, t_bool);
		}
	}

	/* Scalar comparison (int, float, ptr, enum, bool, bit_set) */
	if (pir_type_is_scalar_ssa(lt)) {
		lhs = pir_load_if_addr(f, lhs);
		rhs = pir_load_if_addr(f, pir_emit_conv(f, rhs, lhs.type));
		const char *sty = pir_scalar_type_name(g, lt);

		/* BitSet subset/superset comparisons (<, <=, >, >=) */
		if (lt->kind == Type_BitSet && op != Token_CmpEq && op != Token_NotEq) {
			/* a <= b  iff  (a & b) == a ; a < b iff ((a & b) == a && a != b) */
			int l_r = lhs.reg, r_r = rhs.reg;
			if (op == Token_Gt || op == Token_GtEq) std::swap(l_r, r_r);
			int band = pir_fresh_reg(f), sub_eq = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", band, sty, l_r, r_r);
			pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, %%v%d\n", sub_eq, sty, band, l_r);
			if (op == Token_Lt || op == Token_Gt) {
				int ne = pir_fresh_reg(f), both = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, %%v%d\n", ne, sty, l_r, r_r);
				pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", both, sub_eq, ne);
				return pir_val_scalar(both, t_bool);
			}
			return pir_val_scalar(sub_eq, t_bool);
		}

		int r = pir_fresh_reg(f);
		if (std::strcmp(sty, "ptr") == 0) {
			const char *cop = "cmp_eq";
			switch (op) {
			case Token_CmpEq: cop = "cmp_eq"; break;
			case Token_NotEq: cop = "cmp_ne"; break;
			case Token_Lt:    cop = "cmp_lt_u"; break;
			case Token_LtEq:  cop = "cmp_le_u"; break;
			case Token_Gt:    cop = "cmp_gt_u"; break;
			case Token_GtEq:  cop = "cmp_ge_u"; break;
			default: break;
			}
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.ptr %%v%d, %%v%d\n", r, cop, lhs.reg, rhs.reg);
		} else if (pir_type_is_float(lt)) {
			const char *cop = "fcmp_oeq";
			switch (op) {
			case Token_CmpEq: cop = "fcmp_oeq"; break;
			case Token_NotEq: cop = "fcmp_une"; break;
			case Token_Lt:    cop = "fcmp_olt"; break;
			case Token_LtEq:  cop = "fcmp_ole"; break;
			case Token_Gt:    cop = "fcmp_ogt"; break;
			case Token_GtEq:  cop = "fcmp_oge"; break;
			default: break;
			}
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", r, cop, sty, lhs.reg, rhs.reg);
		} else {
			bool uns = pir_type_is_unsigned_int(lt);
			const char *cop = "cmp_eq";
			switch (op) {
			case Token_CmpEq: cop = "cmp_eq"; break;
			case Token_NotEq: cop = "cmp_ne"; break;
			case Token_Lt:    cop = uns ? "cmp_lt_u" : "cmp_lt_s"; break;
			case Token_LtEq:  cop = uns ? "cmp_le_u" : "cmp_le_s"; break;
			case Token_Gt:    cop = uns ? "cmp_gt_u" : "cmp_gt_s"; break;
			case Token_GtEq:  cop = uns ? "cmp_ge_u" : "cmp_ge_s"; break;
			default: break;
			}
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", r, cop, sty, lhs.reg, rhs.reg);
		}
		return pir_val_scalar(r, t_bool);
	}

	/* Aggregate equality (structs, arrays, complex, quaternion, unions) */
	if (op == Token_CmpEq || op == Token_NotEq) {
		int lp = pir_ensure_addr(f, lhs);
		int rp = pir_ensure_addr(f, rhs);

		if (lt->kind == Type_Struct && !lt->Struct.is_raw_union) {
			wait_for_struct_fields(lt);
			(void)type_size_of(lt);
			int acc = pir_emit_const_int(f, "i8", 1);
			for (isize i = 0; i < lt->Struct.fields.count; i++) {
				Type *ft = lt->Struct.fields[i]->type;
				if (pir_type_is_zero_sized(ft)) continue;
				int64_t foff = type_offset_of(lt, i);
				PirVal lv = pir_val_addr(pir_emit_ptr_add_const(f, lp, foff), ft);
				PirVal rv = pir_val_addr(pir_emit_ptr_add_const(f, rp, foff), ft);
				PirVal eq = pir_emit_compare(f, Token_CmpEq, lv, rv);
				int na = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", na, acc, eq.reg);
				acc = na;
			}
			if (op == Token_NotEq) {
				int inv = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = xor.i8 %%v%d, 1\n", inv, acc);
				acc = inv;
			}
			return pir_val_scalar(acc, t_bool);
		}

		if (lt->kind == Type_Array || lt->kind == Type_EnumeratedArray) {
			Type *et = (lt->kind == Type_Array) ? lt->Array.elem : lt->EnumeratedArray.elem;
			int64_t cnt = (lt->kind == Type_Array) ? lt->Array.count : lt->EnumeratedArray.count;
			int64_t esz = pir_type_size(et);
			int acc = pir_emit_const_int(f, "i8", 1);
			for (int64_t i = 0; i < cnt; i++) {
				PirVal lv = pir_val_addr(pir_emit_ptr_add_const(f, lp, i * esz), et);
				PirVal rv = pir_val_addr(pir_emit_ptr_add_const(f, rp, i * esz), et);
				PirVal eq = pir_emit_compare(f, Token_CmpEq, lv, rv);
				int na = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", na, acc, eq.reg);
				acc = na;
			}
			if (op == Token_NotEq) {
				int inv = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = xor.i8 %%v%d, 1\n", inv, acc);
				acc = inv;
			}
			return pir_val_scalar(acc, t_bool);
		}

		if (is_type_complex(lt)) {
			Type *et = (lt->Basic.kind == Basic_complex32) ? t_f16 : (lt->Basic.kind == Basic_complex64 ? t_f32 : t_f64);
			int64_t esz = pir_type_size(et);
			PirVal e0 = pir_emit_compare(f, Token_CmpEq, pir_val_addr(lp, et), pir_val_addr(rp, et));
			PirVal e1 = pir_emit_compare(f, Token_CmpEq, pir_val_addr(pir_emit_ptr_add_const(f, lp, esz), et),
			                             pir_val_addr(pir_emit_ptr_add_const(f, rp, esz), et));
			int acc = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", acc, e0.reg, e1.reg);
			if (op == Token_NotEq) {
				int inv = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = xor.i8 %%v%d, 1\n", inv, acc);
				acc = inv;
			}
			return pir_val_scalar(acc, t_bool);
		}

		/* Generic memcmp fallback (e.g. unions, bit_fields, matrices) */
		int64_t sz = pir_type_size(lt);
		pir_emit_extern_libc(g, "memcmp", "(ptr, ptr, " + std::string(ity) + ") -> i32 cc \"c\"");
		int len_r = pir_emit_const_int(f, ity, sz);
		int mc = pir_fresh_reg(f), cmp = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = call @memcmp(%%v%d, %%v%d, %%v%d)\n", mc, lp, rp, len_r);
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.i32 %%v%d, 0\n", cmp, (op == Token_CmpEq) ? "cmp_eq" : "cmp_ne", mc);
		return pir_val_scalar(cmp, t_bool);
	}

	return pir_val_scalar(pir_emit_const_int(f, "i8", 0), t_bool);
}

/* =========================================================================
 * Scalar Binary Arithmetic Helper (with Odin shift & %% modulo semantics)
 * ========================================================================= */

static PirVal pir_emit_scalar_binop(PirFunc *f, TokenKind op, PirVal lhs, PirVal rhs, Type *res_type) {
	PirGen *g = f->gen;
	Type *ty = res_type ? res_type : lhs.type;
	lhs = pir_load_if_addr(f, pir_emit_conv(f, lhs, ty));
	if (op != Token_Shl && op != Token_Shr) {
		rhs = pir_load_if_addr(f, pir_emit_conv(f, rhs, ty));
	} else {
		rhs = pir_load_if_addr(f, rhs);
	}
	const char *sty = pir_scalar_type_name(g, ty);
	bool is_flt = pir_type_is_float(ty);
	bool is_uns = pir_type_is_unsigned_int(ty);

	if (is_flt) {
		int r = pir_fresh_reg(f);
		switch (op) {
		case Token_Add: pir_buf_printf(&f->body_buf, "    %%v%d = fadd.%s %%v%d, %%v%d\n", r, sty, lhs.reg, rhs.reg); break;
		case Token_Sub: pir_buf_printf(&f->body_buf, "    %%v%d = fsub.%s %%v%d, %%v%d\n", r, sty, lhs.reg, rhs.reg); break;
		case Token_Mul: pir_buf_printf(&f->body_buf, "    %%v%d = fmul.%s %%v%d, %%v%d\n", r, sty, lhs.reg, rhs.reg); break;
		case Token_Quo: pir_buf_printf(&f->body_buf, "    %%v%d = fdiv.%s %%v%d, %%v%d\n", r, sty, lhs.reg, rhs.reg); break;
		default:        pir_buf_printf(&f->body_buf, "    %%v%d = const.%s 0.0\n", r, sty); break;
		}
		return pir_val_scalar(r, ty);
	}

	/* Odin shifts: overshift (>= bit_width) yields 0 (or sign bit for signed >>) */
	if (op == Token_Shl || op == Token_Shr) {
		int64_t bits = pir_type_size(ty) * 8;
		int amt = pir_emit_int_resize(f, rhs.reg, rhs.type, sty, false);
		int raw = pir_fresh_reg(f);
		const char *sop = (op == Token_Shl) ? "shl" : (is_uns ? "shr" : "sar");
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d [mask]\n", raw, sop, sty, lhs.reg, amt);
		int oob = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ge_u.%s %%v%d, %" PRId64 "\n", oob, sty, amt, bits);
		int fallback = 0;
		if (op == Token_Shr && !is_uns) {
			fallback = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = sar.%s %%v%d, %" PRId64 " [mask]\n", fallback, sty, lhs.reg, bits - 1);
		} else {
			fallback = pir_emit_const_int(f, sty, 0);
		}
		int r = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", r, sty, oob, fallback, raw);
		return pir_val_scalar(r, ty);
	}

	int r = pir_fresh_reg(f);
	switch (op) {
	case Token_Add:
		pir_buf_printf(&f->body_buf, "    %%v%d = add.%s %%v%d, %%v%d [wrap]\n", r, sty, lhs.reg, rhs.reg);
		break;
	case Token_Sub:
		pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %%v%d [wrap]\n", r, sty, lhs.reg, rhs.reg);
		break;
	case Token_Mul:
		pir_buf_printf(&f->body_buf, "    %%v%d = mul.%s %%v%d, %%v%d [wrap]\n", r, sty, lhs.reg, rhs.reg);
		break;
	case Token_Quo:
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d%s\n", r, is_uns ? "div_u" : "div_s", sty, lhs.reg, rhs.reg, is_uns ? "" : " [wrap]");
		break;
	case Token_Mod: /* Truncated remainder `%` */
		pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d%s\n", r, is_uns ? "rem_u" : "rem_s", sty, lhs.reg, rhs.reg, is_uns ? "" : " [wrap]");
		break;
	case Token_ModMod: /* Floored modulo `%%` */
		if (is_uns) {
			pir_buf_printf(&f->body_buf, "    %%v%d = rem_u.%s %%v%d, %%v%d\n", r, sty, lhs.reg, rhs.reg);
		} else {
			/* rem = a % b; if (rem != 0 && ((rem < 0) != (b < 0))) rem += b */
			int rem = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = rem_s.%s %%v%d, %%v%d [wrap]\n", rem, sty, lhs.reg, rhs.reg);
			int nz = pir_fresh_reg(f), rneg = pir_fresh_reg(f), bneg = pir_fresh_reg(f);
			int diff_sgn = pir_fresh_reg(f), need = pir_fresh_reg(f), adj = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.%s %%v%d, 0\n", nz, sty, rem);
			pir_buf_printf(&f->body_buf, "    %%v%d = cmp_lt_s.%s %%v%d, 0\n", rneg, sty, rem);
			pir_buf_printf(&f->body_buf, "    %%v%d = cmp_lt_s.%s %%v%d, 0\n", bneg, sty, rhs.reg);
			pir_buf_printf(&f->body_buf, "    %%v%d = xor.i8 %%v%d, %%v%d\n", diff_sgn, rneg, bneg);
			pir_buf_printf(&f->body_buf, "    %%v%d = and.i8 %%v%d, %%v%d\n", need, nz, diff_sgn);
			pir_buf_printf(&f->body_buf, "    %%v%d = add.%s %%v%d, %%v%d [wrap]\n", adj, sty, rem, rhs.reg);
			pir_buf_printf(&f->body_buf, "    %%v%d = select.%s %%v%d, %%v%d, %%v%d\n", r, sty, need, adj, rem);
		}
		break;
	case Token_And:
		pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", r, sty, lhs.reg, rhs.reg);
		break;
	case Token_Or:
		pir_buf_printf(&f->body_buf, "    %%v%d = or.%s %%v%d, %%v%d\n", r, sty, lhs.reg, rhs.reg);
		break;
	case Token_Xor:
		pir_buf_printf(&f->body_buf, "    %%v%d = xor.%s %%v%d, %%v%d\n", r, sty, lhs.reg, rhs.reg);
		break;
	case Token_AndNot: {
		int inv = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = not.%s %%v%d\n", inv, sty, rhs.reg);
		pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", r, sty, lhs.reg, inv);
		break;
	}
	default:
		pir_buf_printf(&f->body_buf, "    %%v%d = const.%s 0\n", r, sty);
		break;
	}
	return pir_val_scalar(r, ty);
}

/* =========================================================================
 * BitField field extract / insert helpers
 * ========================================================================= */

struct PirBitFieldInfo {
	bool    is_bf     = false;
	int     base_ptr  = 0;
	Type   *bf_type   = nullptr;
	Type   *field_type = nullptr;
	int64_t bit_offset = 0;
	int64_t bit_size   = 0;
};

static bool pir_lookup_bit_field(Ast *expr, PirBitFieldInfo *out, PirFunc *f) {
	if (!expr || expr->kind != Ast_SelectorExpr) return false;
	Ast *base_e = expr->SelectorExpr.expr;
	Type *bt = base_type(type_of_expr(base_e));
	bool is_ptr = false;
	if (bt && bt->kind == Type_Pointer) {
		is_ptr = true;
		bt = base_type(bt->Pointer.elem);
	}
	if (!bt || bt->kind != Type_BitField) return false;
	String fname = expr->SelectorExpr.selector->Ident.token.string;
	for (isize i = 0; i < bt->BitField.fields.count; i++) {
		if (bt->BitField.fields[i]->token.string == fname) {
			out->is_bf = true;
			out->bf_type = bt;
			out->field_type = bt->BitField.fields[i]->type;
			out->bit_offset = bt->BitField.bit_offsets[i];
			out->bit_size   = bt->BitField.bit_sizes[i];
			if (is_ptr) {
				out->base_ptr = pir_load_if_addr(f, pir_emit_expr(f, base_e)).reg;
			} else {
				out->base_ptr = pir_ensure_addr(f, pir_emit_addr(f, base_e));
			}
			return true;
		}
	}
	return false;
}

static PirVal pir_emit_bit_field_read(PirFunc *f, const PirBitFieldInfo &bf) {
	Type *backing = bf.bf_type->BitField.backing_type;
	const char *bty = pir_scalar_type_name(f->gen, backing);
	int64_t total_bits = pir_type_size(backing) * 8;
	int raw = pir_emit_load_scalar(f, bf.base_ptr, backing);
	int shifted = raw;
	if (bf.bit_offset > 0) {
		shifted = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = shr.%s %%v%d, %" PRId64 " [mask]\n", shifted, bty, raw, bf.bit_offset);
	}
	int masked = shifted;
	if (bf.bit_size < total_bits) {
		if (pir_type_is_signed_int(bf.field_type)) {
			int64_t shl_n = total_bits - bf.bit_size;
			int t1 = pir_fresh_reg(f), t2 = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %" PRId64 " [mask]\n", t1, bty, shifted, shl_n);
			pir_buf_printf(&f->body_buf, "    %%v%d = sar.%s %%v%d, %" PRId64 " [mask]\n", t2, bty, t1, shl_n);
			masked = t2;
		} else {
			uint64_t mask = (bf.bit_size >= 64) ? ~0ull : ((1ull << bf.bit_size) - 1ull);
			int mr = pir_emit_const_uint(f, bty, mask);
			masked = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", masked, bty, shifted, mr);
		}
	}
	const char *fty = pir_scalar_type_name(f->gen, bf.field_type);
	int r = pir_emit_int_resize(f, masked, backing, fty, pir_type_is_signed_int(bf.field_type));
	return pir_val_scalar(r, bf.field_type);
}

static void pir_emit_bit_field_write(PirFunc *f, const PirBitFieldInfo &bf, PirVal val) {
	Type *backing = bf.bf_type->BitField.backing_type;
	const char *bty = pir_scalar_type_name(f->gen, backing);
	val = pir_load_if_addr(f, pir_emit_conv(f, val, bf.field_type));
	int v_ext = pir_emit_int_resize(f, val.reg, bf.field_type, bty, false);
	uint64_t mask = (bf.bit_size >= 64) ? ~0ull : ((1ull << bf.bit_size) - 1ull);
	int mr = pir_emit_const_uint(f, bty, mask);
	int v_masked = pir_fresh_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", v_masked, bty, v_ext, mr);
	int v_sh = v_masked;
	int m_sh = mr;
	if (bf.bit_offset > 0) {
		v_sh = pir_fresh_reg(f);
		m_sh = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %" PRId64 " [mask]\n", v_sh, bty, v_masked, bf.bit_offset);
		pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %" PRId64 " [mask]\n", m_sh, bty, mr, bf.bit_offset);
	}
	int old_v = pir_emit_load_scalar(f, bf.base_ptr, backing);
	int inv_m = pir_fresh_reg(f), cleared = pir_fresh_reg(f), merged = pir_fresh_reg(f);
	pir_buf_printf(&f->body_buf, "    %%v%d = not.%s %%v%d\n", inv_m, bty, m_sh);
	pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", cleared, bty, old_v, inv_m);
	pir_buf_printf(&f->body_buf, "    %%v%d = or.%s %%v%d, %%v%d\n", merged, bty, cleared, v_sh);
	pir_emit_store_scalar(f, merged, bf.base_ptr, backing);
}

/* =========================================================================
 * Address (LValue) Lowering
 * ========================================================================= */

static PirVal pir_emit_addr(PirFunc *f, Ast *expr) {
	PirGen *g = f->gen;
	if (!expr) return pir_val_void();
	expr = unparen_expr(expr);

	switch (expr->kind) {
	case Ast_Implicit:
		if (expr->Implicit.kind == Token_context) {
			int cptr = f->ctx_slot_reg ? f->ctx_slot_reg : f->ctx_param_reg;
			return pir_val_addr(cptr, t_context);
		}
		break;

	case Ast_Ident: {
		Entity *e = entity_of_node(expr);
		if (!e) return pir_val_void();
		if (e->kind == Entity_Variable) {
			/* Local slot? */
			auto it = f->local_slots.find(e);
			if (it != f->local_slots.end()) {
				return pir_val_addr(it->second, e->type);
			}
			/* Local static variable? */
			auto sit = f->local_statics.find(e);
			if (sit != f->local_statics.end()) {
				int r = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
				pir_buf_sym_str(&f->body_buf, sit->second);
				pir_buf_putc(&f->body_buf, '\n');
				return pir_val_addr(r, e->type);
			}
			/* Using parent field (e.g. `using p: Point; x = 1`) */
			if (e->using_parent) {
				PirVal pv = pir_emit_addr(f, e->using_expr);
				if (pv.reg != 0) return pv;
			}
			/* Global variable */
			pir_ensure_global_declared(g, e);
			std::string sym = pir_entity_sym(g, e);
			int r = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
			pir_buf_sym_str(&f->body_buf, sym);
			pir_buf_putc(&f->body_buf, '\n');
			return pir_val_addr(r, e->type);
		}
		if (e->kind == Entity_Procedure) {
			pir_ensure_proc_declared(g, e);
			std::string sym = pir_entity_sym(g, e);
			int r = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
			pir_buf_sym_str(&f->body_buf, sym);
			pir_buf_putc(&f->body_buf, '\n');
			return pir_val_scalar(r, e->type);
		}
		break;
	}

	case Ast_DerefExpr: {
		PirVal pv = pir_load_if_addr(f, pir_emit_expr(f, expr->DerefExpr.expr));
		Type *et = type_deref(pv.type);
		return pir_val_addr(pv.reg, et ? et : type_of_expr(expr));
	}

	case Ast_SelectorExpr: {
		Ast *base_e = expr->SelectorExpr.expr;
		Ast *sel_e  = expr->SelectorExpr.selector;
		Entity *sel_ent = entity_of_node(sel_e);
		TypeAndValue base_tav = type_and_value_of_expr(base_e);

		/* Package-qualified variable: pkg.global_var */
		if (base_tav.mode == Addressing_Invalid || base_e->kind == Ast_Ident) {
			Entity *be = (base_e->kind == Ast_Ident) ? entity_of_node(base_e) : nullptr;
			if (be && be->kind == Entity_ImportName) {
				if (sel_ent && sel_ent->kind == Entity_Variable) {
					pir_ensure_global_declared(g, sel_ent);
					int r = pir_fresh_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
					pir_buf_sym_str(&f->body_buf, pir_entity_sym(g, sel_ent));
					pir_buf_putc(&f->body_buf, '\n');
					return pir_val_addr(r, sel_ent->type);
				}
			}
		}

		/* Field selection on struct / pointer-to-struct / array / any / dynarray / map */
		Type *bt = base_type(base_tav.type);
		int base_ptr = 0;
		int64_t base_align = 0;
		if (bt && bt->kind == Type_Pointer) {
			base_ptr = pir_load_if_addr(f, pir_emit_expr(f, base_e)).reg;
			bt = base_type(bt->Pointer.elem);
		} else {
			PirVal ba = pir_emit_addr(f, base_e);
			base_ptr = pir_ensure_addr(f, ba);
			base_align = ba.mem_align;
		}

		int64_t pb = g->cfg.target_info.ptr_bytes;

		if (bt && bt->kind == Type_Struct && sel_e->kind == Ast_Ident) {
			Selection sel = lookup_field(bt, string_interner_insert(sel_e->Ident.token.string), false);
			if (sel.entity) {
				/* Handle indirect through `using` pointer fields & #packed alignment */
				Type *cur_t = bt;
				int cur_ptr = base_ptr;
				int64_t cur_align = base_align;
				for (isize step = 0; step < sel.index.count; step++) {
					cur_t = base_type(cur_t);
					if (cur_t->kind == Type_Pointer) {
						cur_ptr = pir_emit_load_scalar(f, cur_ptr, cur_t, false, cur_align);
						cur_t = base_type(cur_t->Pointer.elem);
						cur_align = 0;
					}
					(void)type_size_of(cur_t);
					if (cur_t->Struct.is_packed) cur_align = 1;
					int64_t foff = cur_t->Struct.is_raw_union ? 0 : type_offset_of(cur_t, sel.index[step]);
					cur_ptr = pir_emit_ptr_add_const(f, cur_ptr, foff);
					cur_t = cur_t->Struct.fields[sel.index[step]]->type;
				}
				return pir_val_addr(cur_ptr, sel.entity->type, cur_align);
			}
		}

		/* `any` fields: .data (offset 0), .id (offset ptr_bytes) */
		if (bt && bt->kind == Type_Basic && bt->Basic.kind == Basic_any && sel_e->kind == Ast_Ident) {
			String fn = sel_e->Ident.token.string;
			if (fn == "data") return pir_val_addr(base_ptr, t_rawptr, base_align);
			if (fn == "id")   return pir_val_addr(pir_emit_ptr_add_const(f, base_ptr, pb), t_typeid, base_align);
		}

		/* DynamicArray & Map `.allocator` field */
		if (bt && bt->kind == Type_DynamicArray && sel_e->kind == Ast_Ident && sel_e->Ident.token.string == "allocator") {
			return pir_val_addr(pir_emit_ptr_add_const(f, base_ptr, pb * 3), t_allocator, base_align);
		}
		if (bt && bt->kind == Type_Map && sel_e->kind == Ast_Ident && sel_e->Ident.token.string == "allocator") {
			return pir_val_addr(pir_emit_ptr_add_const(f, base_ptr, pb * 2), t_allocator, base_align);
		}

		/* Array component selector (.x/.y/.z/.w or .r/.g/.b/.a) */
		if (bt && (bt->kind == Type_Array || bt->kind == Type_SimdVector) && sel_e->kind == Ast_Ident) {
			String fn = sel_e->Ident.token.string;
			int idx = -1;
			if (fn == "x" || fn == "r") idx = 0;
			else if (fn == "y" || fn == "g") idx = 1;
			else if (fn == "z" || fn == "b") idx = 2;
			else if (fn == "w" || fn == "a") idx = 3;
			if (idx >= 0) {
				Type *et = (bt->kind == Type_Array) ? bt->Array.elem : bt->SimdVector.elem;
				return pir_val_addr(pir_emit_ptr_add_const(f, base_ptr, idx * pir_type_size(et)), et, base_align);
			}
		}
		return pir_val_addr(base_ptr, type_of_expr(expr), base_align);
	}

	case Ast_IndexExpr: {
		Ast *base_e = expr->IndexExpr.expr;
		Ast *idx_e  = expr->IndexExpr.index;
		Type *bt = base_type(type_of_expr(base_e));
		Type *res_t = type_of_expr(expr);

		/* Auto-deref pointer to array */
		int data_ptr = 0;
		bool is_ptr_to_arr = (bt && bt->kind == Type_Pointer);
		if (is_ptr_to_arr) {
			data_ptr = pir_load_if_addr(f, pir_emit_expr(f, base_e)).reg;
			bt = base_type(bt->Pointer.elem);
		}

		PirVal idx_v = pir_load_if_addr(f, pir_emit_expr(f, idx_e, t_int));
		if (bt->kind == Type_EnumeratedArray && bt->EnumeratedArray.min_value) {
			int64_t min_v = 0;
			pir_exact_value_to_i64(*bt->EnumeratedArray.min_value, &min_v);
			if (min_v != 0) {
				int sub = pir_fresh_reg(f);
				const char *isty = pir_scalar_type_name(g, idx_v.type);
				pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %" PRId64 " [wrap]\n", sub, isty, idx_v.reg, min_v);
				idx_v = pir_val_scalar(sub, idx_v.type);
			}
		}

		if (bt->kind == Type_MultiPointer) {
			data_ptr = pir_load_if_addr(f, pir_emit_expr(f, base_e)).reg;
			int ep = pir_emit_ptr_add_reg(f, data_ptr, idx_v.reg, idx_v.type, pir_type_size(bt->MultiPointer.elem));
			return pir_val_addr(ep, bt->MultiPointer.elem);
		}
		if (bt->kind == Type_Array || bt->kind == Type_EnumeratedArray || bt->kind == Type_SimdVector || bt->kind == Type_FixedCapacityDynamicArray) {
			if (!is_ptr_to_arr) data_ptr = pir_ensure_addr(f, pir_emit_addr(f, base_e));
			Type *et = (bt->kind == Type_Array) ? bt->Array.elem :
			           (bt->kind == Type_EnumeratedArray) ? bt->EnumeratedArray.elem :
			           (bt->kind == Type_SimdVector) ? bt->SimdVector.elem : bt->FixedCapacityDynamicArray.elem;
			int ep = pir_emit_ptr_add_reg(f, data_ptr, idx_v.reg, idx_v.type, pir_type_size(et));
			return pir_val_addr(ep, et);
		}
		if (bt->kind == Type_Slice || bt->kind == Type_DynamicArray ||
		    (bt->kind == Type_Basic && (bt->Basic.kind == Basic_string || bt->Basic.kind == Basic_string16))) {
			int bp = is_ptr_to_arr ? data_ptr : pir_ensure_addr(f, pir_emit_addr(f, base_e));
			int dp = pir_emit_load_scalar(f, bp, t_rawptr);
			Type *et = (bt->kind == Type_Slice) ? bt->Slice.elem :
			           (bt->kind == Type_DynamicArray) ? bt->DynamicArray.elem :
			           (bt->Basic.kind == Basic_string16 ? t_u16 : t_u8);
			int ep = pir_emit_ptr_add_reg(f, dp, idx_v.reg, idx_v.type, pir_type_size(et));
			return pir_val_addr(ep, et);
		}
		if (bt->kind == Type_Matrix) {
			if (!is_ptr_to_arr) data_ptr = pir_ensure_addr(f, pir_emit_addr(f, base_e));
			int ep = pir_emit_ptr_add_reg(f, data_ptr, idx_v.reg, idx_v.type, bt->Matrix.stride_in_bytes);
			return pir_val_addr(ep, res_t);
		}
		break;
	}

	case Ast_MatrixIndexExpr: {
		Ast *base_e = expr->MatrixIndexExpr.expr;
		Type *bt = base_type(type_of_expr(base_e));
		int bp = 0;
		if (bt && bt->kind == Type_Pointer) {
			bp = pir_load_if_addr(f, pir_emit_expr(f, base_e)).reg;
			bt = base_type(bt->Pointer.elem);
		} else {
			bp = pir_ensure_addr(f, pir_emit_addr(f, base_e));
		}
		PirVal r_v = pir_load_if_addr(f, pir_emit_expr(f, expr->MatrixIndexExpr.row_index, t_int));
		PirVal c_v = pir_load_if_addr(f, pir_emit_expr(f, expr->MatrixIndexExpr.column_index, t_int));
		int64_t esz = pir_type_size(bt->Matrix.elem);
		int p1 = bt->Matrix.is_row_major
			? pir_emit_ptr_add_reg(f, bp, r_v.reg, r_v.type, bt->Matrix.stride_in_bytes)
			: pir_emit_ptr_add_reg(f, bp, c_v.reg, c_v.type, bt->Matrix.stride_in_bytes);
		int p2 = bt->Matrix.is_row_major
			? pir_emit_ptr_add_reg(f, p1, c_v.reg, c_v.type, esz)
			: pir_emit_ptr_add_reg(f, p1, r_v.reg, r_v.type, esz);
		return pir_val_addr(p2, bt->Matrix.elem);
	}

	default:
		break;
	}

	/* Fallback: evaluate expression and materialize address */
	PirVal v = pir_emit_expr(f, expr);
	int p = pir_ensure_addr(f, v);
	return pir_val_addr(p, v.type);
}

/* =========================================================================
 * Call Emission (Direct, Indirect, Variadic, Default Args, Multi-Return)
 * ========================================================================= */

static PirVal pir_emit_call_expr(PirFunc *f, AstCallExpr *ce, Type *ret_type) {
	PirGen *g = f->gen;
	Ast *proc_ast = unparen_expr(ce->proc);
	TypeAndValue ptav = type_and_value_of_expr(proc_ast);

	/* 1. Builtin / intrinsic call? */
	if (ptav.mode == Addressing_Builtin) {
		Entity *be = entity_of_node(proc_ast);
		BuiltinProcId bid = BuiltinProc_Invalid;
		if (be && be->kind == Entity_Builtin) {
			bid = static_cast<BuiltinProcId>(be->Builtin.id);
		} else if (proc_ast->kind == Ast_BasicDirective) {
			bid = BuiltinProc_DIRECTIVE;
		}
		return pir_emit_builtin_call(f, ce, bid, ret_type);
	}

	/* 2. Type conversion call: T(expr) */
	if (ptav.mode == Addressing_Type) {
		Type *dst_t = ptav.type;
		if (ce->args.count == 0) {
			int slot = pir_alloca_type(f, dst_t);
			pir_emit_zero_mem(f, slot, pir_type_size(dst_t), pir_type_align(dst_t));
			return pir_type_is_scalar_ssa(dst_t) ? pir_load_if_addr(f, pir_val_addr(slot, dst_t)) : pir_val_addr(slot, dst_t);
		}
		PirVal av = pir_emit_expr(f, ce->args[0], dst_t);
		return pir_emit_conv(f, av, dst_t);
	}

	/* 3. Resolve callee procedure entity, inline-asm runtime helper, or indirect pointer */
	Entity *raw_ent = ce->entity_procedure_of;
	if (!raw_ent) {
		if (proc_ast->kind == Ast_Ident) raw_ent = entity_of_node(proc_ast);
		else if (proc_ast->kind == Ast_SelectorExpr) raw_ent = entity_of_node(proc_ast->SelectorExpr.selector);
	}
	/* Handle base:runtime's `_udiv128by64_amd64` inline-asm template cleanly in pure PIR i128 */
	if (raw_ent && raw_ent->kind == Entity_AsmTemplate) {
		if (raw_ent->token.string == "_udiv128by64_amd64" && ce->args.count == 3) {
			PirVal u1 = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[0], t_u64), t_u64));
			PirVal u0 = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[1], t_u64), t_u64));
			PirVal vv = pir_load_if_addr(f, pir_emit_conv(f, pir_emit_expr(f, ce->args[2], t_u64), t_u64));
			int hi128 = pir_fresh_reg(f), hi_sh = pir_fresh_reg(f), lo128 = pir_fresh_reg(f);
			int num = pir_fresh_reg(f), den = pir_fresh_reg(f);
			int q128 = pir_fresh_reg(f), r128 = pir_fresh_reg(f);
			int q64 = pir_fresh_reg(f), r64 = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = zext.i128 %%v%d\n", hi128, u1.reg);
			pir_buf_printf(&f->body_buf, "    %%v%d = shl.i128 %%v%d, 64 [mask]\n", hi_sh, hi128);
			pir_buf_printf(&f->body_buf, "    %%v%d = zext.i128 %%v%d\n", lo128, u0.reg);
			pir_buf_printf(&f->body_buf, "    %%v%d = or.i128 %%v%d, %%v%d\n", num, hi_sh, lo128);
			pir_buf_printf(&f->body_buf, "    %%v%d = zext.i128 %%v%d\n", den, vv.reg);
			pir_buf_printf(&f->body_buf, "    %%v%d = div_u.i128 %%v%d, %%v%d\n", q128, num, den);
			pir_buf_printf(&f->body_buf, "    %%v%d = rem_u.i128 %%v%d, %%v%d\n", r128, num, den);
			pir_buf_printf(&f->body_buf, "    %%v%d = trunc.i64 %%v%d\n", q64, q128);
			pir_buf_printf(&f->body_buf, "    %%v%d = trunc.i64 %%v%d\n", r64, r128);
			Type *tup = base_type(raw_ent->type)->Proc.results;
			int slot = pir_alloca_type(f, tup);
			(void)type_size_of(tup);
			pir_emit_store_scalar(f, q64, pir_emit_ptr_add_const(f, slot, type_offset_of(tup, 0)), t_u64);
			pir_emit_store_scalar(f, r64, pir_emit_ptr_add_const(f, slot, type_offset_of(tup, 1)), t_u64);
			return pir_val_addr(slot, tup);
		}
		std::fprintf(stderr, "odin-pir: error: inline asm template '%.*s' is not supported in PIR v1.0.0\n",
		             LIT(raw_ent->token.string));
		g->had_error = true;
		return pir_val_void();
	}
	Entity *callee_ent = (raw_ent && raw_ent->kind == Entity_Procedure) ? raw_ent : nullptr;

	Type *proc_t = callee_ent ? base_type(callee_ent->type) : base_type(ptav.type);
	if (!proc_t || proc_t->kind != Type_Proc) return pir_val_void();

	bool is_c_abi = pir_proc_is_c_abi(proc_t);
	bool uses_ctx = pir_proc_uses_context(proc_t);
	bool ret_is_retbuf = false, ret_is_sret = false;
	std::string sig_sym = pir_emit_proc_sig(g, proc_t, &ret_is_retbuf, &ret_is_sret);

	std::string direct_sym;
	int indirect_fn_reg = 0;
	if (callee_ent) {
		pir_ensure_proc_declared(g, callee_ent);
		direct_sym = pir_entity_sym(g, callee_ent);
	} else {
		PirVal fv = pir_load_if_addr(f, pir_emit_expr(f, proc_ast));
		indirect_fn_reg = fv.reg;
	}

	/* Prepare parameter slots (handles named args, default values, #caller_location, Odin variadics, C varargs) */
	isize nparams = proc_t->Proc.params ? proc_t->Proc.params->Tuple.variables.count : 0;
	std::vector<Ast *> mapped_args(static_cast<size_t>(nparams), nullptr);
	std::vector<Ast *> extra_varargs;
	bool has_named = false;
	bool ellipsis_forward = (ce->ellipsis.kind == Token_Ellipsis);

	/* Map positional & named arguments */
	isize pos_idx = 0;
	for (isize i = 0; i < ce->args.count; i++) {
		Ast *arg = ce->args[i];
		if (arg->kind == Ast_FieldValue) {
			has_named = true;
			String pname = arg->FieldValue.field->Ident.token.string;
			for (isize pi = 0; pi < nparams; pi++) {
				if (proc_t->Proc.params->Tuple.variables[pi]->token.string == pname) {
					mapped_args[static_cast<size_t>(pi)] = arg->FieldValue.value;
					break;
				}
			}
		} else {
			/* Skip compile-time polymorphic type arguments ($T: typeid) stripped from specialized proc_t */
			TypeAndValue atav = type_and_value_of_expr(arg);
			if (atav.mode == Addressing_Type) {
				bool param_wants_typeid = false;
				if (pos_idx < nparams) {
					Entity *pe = proc_t->Proc.params->Tuple.variables[pos_idx];
					if (pe->kind == Entity_TypeName) {
						pos_idx++;
						continue;
					}
					Type *pbt = base_type(pe->type);
					if (pbt && pbt->kind == Type_Basic && pbt->Basic.kind == Basic_typeid) {
						param_wants_typeid = true;
					}
				}
				if (!param_wants_typeid) {
					continue;
				}
			}
			if ((proc_t->Proc.variadic && pos_idx >= proc_t->Proc.variadic_index) ||
			    (proc_t->Proc.c_vararg && pos_idx < nparams && (proc_t->Proc.params->Tuple.variables[pos_idx]->flags & EntityFlag_CVarArg)) ||
			    pos_idx >= nparams) {
				extra_varargs.push_back(arg);
			} else {
				mapped_args[static_cast<size_t>(pos_idx)] = arg;
				pos_idx++;
			}
		}
	}

	/* Build argument strings for PIR call */
	std::vector<std::string> call_args;

	int ret_slot = 0;
	Type *single_ret_t = (proc_t->Proc.result_count == 1) ? proc_t->Proc.results->Tuple.variables[0]->type : nullptr;
	if (ret_is_retbuf) {
		ret_slot = pir_alloca_type(f, single_ret_t);
		call_args.push_back("%v" + std::to_string(ret_slot));
	} else if (ret_is_sret) {
		ret_slot = pir_alloca_type(f, proc_t->Proc.results);
		call_args.push_back("%v" + std::to_string(ret_slot));
	}

	auto emit_param_arg = [&](Entity *pe, PirVal av) {
		Type *pt = pe->type;
		if (pe->flags & (EntityFlag_ByPtr | EntityFlag_ImplicitReference)) {
			int p = pir_ensure_addr(f, av);
			call_args.push_back("%v" + std::to_string(p));
			return;
		}
		if (pir_type_is_zero_sized(pt)) return;
		if (pir_type_is_scalar_ssa(pt)) {
			av = pir_load_if_addr(f, pir_emit_conv(f, av, pt));
			call_args.push_back("%v" + std::to_string(av.reg));
		} else {
			av = pir_emit_conv(f, av, pt);
			int p = pir_ensure_addr(f, av);
			call_args.push_back("%v" + std::to_string(p));
		}
	};

	for (isize pi = 0; pi < nparams; pi++) {
		Entity *pe = proc_t->Proc.params->Tuple.variables[pi];
		if (pe->kind != Entity_Variable) continue;

		/* C varargs `...` */
		if (pe->flags & EntityFlag_CVarArg) {
			for (Ast *va : extra_varargs) {
				PirVal v = pir_emit_expr(f, va);
				Type *vt = base_type(v.type);
				if (pir_type_is_scalar_ssa(vt)) {
					v = pir_load_if_addr(f, v);
					const char *sty = pir_scalar_type_name(g, vt);
					/* C default argument promotions for varargs: i8/i16 -> i32, f32 -> f64 */
					if (std::strcmp(sty, "i8") == 0 || std::strcmp(sty, "i16") == 0) {
						int pr = pir_emit_int_resize(f, v.reg, vt, "i32", pir_type_is_signed_int(vt));
						call_args.push_back("%v" + std::to_string(pr) + ": i32");
					} else if (std::strcmp(sty, "f32") == 0) {
						int pr = pir_fresh_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = fpext.f64 %%v%d\n", pr, v.reg);
						call_args.push_back("%v" + std::to_string(pr) + ": f64");
					} else {
						call_args.push_back("%v" + std::to_string(v.reg) + ": " + std::string(sty));
					}
				} else {
					int p = pir_ensure_addr(f, v);
					std::string agg = pir_emit_agg_type(g, vt);
					call_args.push_back("%v" + std::to_string(p) + ": byval(@" + agg + ")");
				}
			}
			break;
		}

		/* Odin variadic `..T` -> slice []T */
		if (proc_t->Proc.variadic && pi == proc_t->Proc.variadic_index) {
			Type *slice_t = base_type(pe->type);
			Type *elem_t = slice_t->Slice.elem;
			int64_t pb = g->cfg.target_info.ptr_bytes;
			const char *ity = pir_ptr_int_type(g);

			if (ellipsis_forward && extra_varargs.size() == 1) {
				PirVal sv = pir_emit_expr(f, extra_varargs[0], pe->type);
				emit_param_arg(pe, sv);
			} else if (mapped_args[static_cast<size_t>(pi)] != nullptr) {
				PirVal sv = pir_emit_expr(f, mapped_args[static_cast<size_t>(pi)], pe->type);
				emit_param_arg(pe, sv);
			} else {
				int slice_slot = pir_alloca_type(f, slice_t);
				size_t cnt = extra_varargs.size();
				if (cnt == 0) {
					pir_emit_zero_mem(f, slice_slot, pir_type_size(slice_t), pir_type_align(slice_t));
				} else {
					int64_t esz = pir_type_size(elem_t);
					int64_t eal = pir_type_align(elem_t);
					int arr_slot = pir_alloca_bytes(f, static_cast<int64_t>(cnt) * esz, eal);
					for (size_t k = 0; k < cnt; k++) {
						PirVal ev = pir_emit_expr(f, extra_varargs[k], elem_t);
						pir_store_val_to_addr(f, ev, pir_emit_ptr_add_const(f, arr_slot, static_cast<int64_t>(k) * esz), elem_t);
					}
					pir_emit_store_scalar(f, arr_slot, slice_slot, t_rawptr);
					pir_emit_store_scalar(f, pir_emit_const_int(f, ity, static_cast<int64_t>(cnt)),
					                      pir_emit_ptr_add_const(f, slice_slot, pb), t_int);
				}
				emit_param_arg(pe, pir_val_addr(slice_slot, slice_t));
			}
			continue;
		}

		/* Normal argument or default parameter value */
		Ast *arg_ast = mapped_args[static_cast<size_t>(pi)];
		if (arg_ast) {
			PirVal av = pir_emit_expr(f, arg_ast, pe->type);
			emit_param_arg(pe, av);
		} else {
			/* Use ParameterValue default */
			ParameterValue const &pv = pe->Variable.param_value;
			if (pv.kind == ParameterValue_Location) {
				int loc_slot = pir_emit_source_code_location(f, ce->proc);
				emit_param_arg(pe, pir_val_addr(loc_slot, t_source_code_location));
			} else if (pv.kind == ParameterValue_Constant) {
				PirVal cv = pir_emit_exact_value(f, pv.value, pe->type);
				emit_param_arg(pe, cv);
			} else if (pv.kind == ParameterValue_Expression && pv.ast_value) {
				PirVal ev = pir_emit_expr(f, pv.ast_value, pe->type);
				emit_param_arg(pe, ev);
			} else if (pv.original_ast_expr) {
				PirVal ev = pir_emit_expr(f, pv.original_ast_expr, pe->type);
				emit_param_arg(pe, ev);
			} else {
				/* Zero/nil default */
				PirVal zv = pir_emit_conv(f, pir_val_scalar(0, t_untyped_nil), pe->type);
				emit_param_arg(pe, zv);
			}
		}
	}

	/* Implicit context pointer as final argument for ProcCC_Odin */
	if (uses_ctx) {
		int cptr = f->ctx_slot_reg ? f->ctx_slot_reg : f->ctx_param_reg;
		if (cptr == 0) {
			/* Fallback: allocate zeroed context if called from contextless proc */
			cptr = pir_alloca_type(f, t_context);
			pir_emit_zero_mem(f, cptr, pir_type_size(t_context), pir_type_align(t_context));
		}
		call_args.push_back("%v" + std::to_string(cptr));
	}

	/* Emit the PIR call instruction */
	bool has_scalar_ret = (!ret_is_retbuf && !ret_is_sret && single_ret_t && !pir_type_is_zero_sized(single_ret_t));
	int ret_reg = has_scalar_ret ? pir_fresh_reg(f) : 0;

	pir_buf_puts(&f->body_buf, "    ");
	if (has_scalar_ret) {
		pir_buf_printf(&f->body_buf, "%%v%d = ", ret_reg);
	}
	if (callee_ent) {
		pir_buf_puts(&f->body_buf, "call ");
		pir_buf_sym_str(&f->body_buf, direct_sym);
		pir_buf_printf(&f->body_buf, " : @%s(", sig_sym.c_str());
	} else {
		pir_buf_printf(&f->body_buf, "call_indirect @%s, %%v%d(", sig_sym.c_str(), indirect_fn_reg);
	}
	for (size_t i = 0; i < call_args.size(); i++) {
		if (i > 0) pir_buf_puts(&f->body_buf, ", ");
		pir_buf_puts(&f->body_buf, call_args[i].c_str());
	}
	pir_buf_puts(&f->body_buf, ")\n");

	if (proc_t->Proc.diverging) {
		pir_buf_puts(&f->body_buf, "    unreachable\n");
		f->terminated = true;
	}

	if (ret_is_retbuf) return pir_val_addr(ret_slot, single_ret_t);
	if (ret_is_sret) {
		if (ce->optional_ok_one && proc_t->Proc.results && proc_t->Proc.results->Tuple.variables.count >= 1) {
			Type *v0t = proc_t->Proc.results->Tuple.variables[0]->type;
			(void)type_size_of(proc_t->Proc.results);
			int p0 = pir_emit_ptr_add_const(f, ret_slot, type_offset_of(proc_t->Proc.results, 0));
			return pir_load_if_addr(f, pir_val_addr(p0, v0t));
		}
		return pir_val_addr(ret_slot, proc_t->Proc.results);
	}
	if (has_scalar_ret) return pir_val_scalar(ret_reg, single_ret_t);
	return pir_val_void();
}

/* =========================================================================
 * Compound Literal Emission Into Destination Pointer
 * ========================================================================= */

static void pir_emit_compound_into(PirFunc *f, Ast *expr, int dst_ptr, Type *dst_type) {
	PirGen *g = f->gen;
	auto &cl = expr->CompoundLit;
	Type *bt = base_type(dst_type);
	int64_t sz = pir_type_size(bt);
	int64_t al = pir_type_align(bt);

	/* Always zero-initialize first (Odin guarantees unspecified fields are zeroed) */
	pir_emit_zero_mem(f, dst_ptr, sz, al);
	if (cl.elems.count == 0) return;

	if (bt->kind == Type_Struct) {
		wait_for_struct_fields(bt);
		(void)type_size_of(bt);
		int64_t fld_align = bt->Struct.is_packed ? 1 : 0;
		bool has_named = (cl.elems[0]->kind == Ast_FieldValue);
		if (has_named) {
			for (Ast *el : cl.elems) {
				if (el->kind != Ast_FieldValue) continue;
				String fname = el->FieldValue.field->Ident.token.string;
				for (isize i = 0; i < bt->Struct.fields.count; i++) {
					if (bt->Struct.fields[i]->token.string == fname) {
						int64_t foff = bt->Struct.is_raw_union ? 0 : type_offset_of(bt, i);
						if (fld_align == 1) {
							PirVal fv = pir_emit_expr(f, el->FieldValue.value, bt->Struct.fields[i]->type);
							pir_store_val_to_addr(f, fv, pir_emit_ptr_add_const(f, dst_ptr, foff), bt->Struct.fields[i]->type, 1);
						} else {
							pir_emit_expr_into(f, el->FieldValue.value, pir_emit_ptr_add_const(f, dst_ptr, foff), bt->Struct.fields[i]->type);
						}
						break;
					}
				}
			}
		} else {
			for (isize i = 0; i < cl.elems.count && i < bt->Struct.fields.count; i++) {
				int64_t foff = bt->Struct.is_raw_union ? 0 : type_offset_of(bt, i);
				if (fld_align == 1) {
					PirVal fv = pir_emit_expr(f, cl.elems[i], bt->Struct.fields[i]->type);
					pir_store_val_to_addr(f, fv, pir_emit_ptr_add_const(f, dst_ptr, foff), bt->Struct.fields[i]->type, 1);
				} else {
					pir_emit_expr_into(f, cl.elems[i], pir_emit_ptr_add_const(f, dst_ptr, foff), bt->Struct.fields[i]->type);
				}
			}
		}
		return;
	}

	if (bt->kind == Type_Array || bt->kind == Type_EnumeratedArray || bt->kind == Type_SimdVector) {
		Type *et = (bt->kind == Type_Array) ? bt->Array.elem :
		           (bt->kind == Type_EnumeratedArray) ? bt->EnumeratedArray.elem : bt->SimdVector.elem;
		int64_t count = (bt->kind == Type_Array) ? bt->Array.count :
		                (bt->kind == Type_EnumeratedArray) ? bt->EnumeratedArray.count : bt->SimdVector.count;
		int64_t esz = pir_type_size(et);
		int64_t min_idx = 0;
		if (bt->kind == Type_EnumeratedArray && bt->EnumeratedArray.min_value) {
			pir_exact_value_to_i64(*bt->EnumeratedArray.min_value, &min_idx);
		}
		int64_t idx = 0;
		for (Ast *el : cl.elems) {
			if (el->kind == Ast_FieldValue) {
				Ast *kf = unparen_expr(el->FieldValue.field);
				if (kf->kind == Ast_BinaryExpr && (kf->BinaryExpr.op.kind == Token_RangeFull || kf->BinaryExpr.op.kind == Token_RangeHalf)) {
					int64_t lo = 0, hi = 0;
					pir_exact_value_to_i64(type_and_value_of_expr(kf->BinaryExpr.left).value, &lo);
					pir_exact_value_to_i64(type_and_value_of_expr(kf->BinaryExpr.right).value, &hi);
					if (kf->BinaryExpr.op.kind == Token_RangeHalf) hi -= 1;
					PirVal ev = pir_emit_expr(f, el->FieldValue.value, et);
					for (int64_t k = lo; k <= hi; k++) {
						int64_t slot = k - min_idx;
						if (slot >= 0 && slot < count) {
							pir_store_val_to_addr(f, ev, pir_emit_ptr_add_const(f, dst_ptr, slot * esz), et);
						}
					}
					idx = (hi - min_idx) + 1;
				} else {
					int64_t k = 0;
					pir_exact_value_to_i64(type_and_value_of_expr(kf).value, &k);
					int64_t slot = k - min_idx;
					if (slot >= 0 && slot < count) {
						pir_emit_expr_into(f, el->FieldValue.value, pir_emit_ptr_add_const(f, dst_ptr, slot * esz), et);
					}
					idx = slot + 1;
				}
			} else {
				if (idx < count) {
					pir_emit_expr_into(f, el, pir_emit_ptr_add_const(f, dst_ptr, idx * esz), et);
				}
				idx++;
			}
		}
		return;
	}

	if (bt->kind == Type_Slice) {
		Type *et = bt->Slice.elem;
		int64_t esz = pir_type_size(et);
		int64_t eal = pir_type_align(et);
		int64_t count = cl.max_count > 0 ? cl.max_count : cl.elems.count;
		int arr_slot = pir_alloca_bytes(f, count * esz, eal);
		pir_emit_zero_mem(f, arr_slot, count * esz, eal);
		int64_t idx = 0;
		for (Ast *el : cl.elems) {
			if (el->kind == Ast_FieldValue) {
				int64_t k = 0;
				pir_exact_value_to_i64(type_and_value_of_expr(el->FieldValue.field).value, &k);
				pir_emit_expr_into(f, el->FieldValue.value, pir_emit_ptr_add_const(f, arr_slot, k * esz), et);
				idx = k + 1;
			} else {
				pir_emit_expr_into(f, el, pir_emit_ptr_add_const(f, arr_slot, idx * esz), et);
				idx++;
			}
		}
		int64_t pb = g->cfg.target_info.ptr_bytes;
		pir_emit_store_scalar(f, arr_slot, dst_ptr, t_rawptr);
		pir_emit_store_scalar(f, pir_emit_const_int(f, pir_ptr_int_type(g), count),
		                      pir_emit_ptr_add_const(f, dst_ptr, pb), t_int);
		return;
	}

	if (bt->kind == Type_BitSet) {
		const char *sty = pir_scalar_type_name(g, bt);
		int acc = pir_emit_const_int(f, sty, 0);
		for (Ast *el : cl.elems) {
			PirVal ev = pir_load_if_addr(f, pir_emit_expr(f, el));
			int ev_s = pir_emit_int_resize(f, ev.reg, ev.type, sty, pir_type_is_signed_int(ev.type));
			if (bt->BitSet.lower != 0) {
				int sub = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %" PRId64 " [wrap]\n", sub, sty, ev_s, bt->BitSet.lower);
				ev_s = sub;
			}
			int one = pir_emit_const_int(f, sty, 1);
			int bit = pir_fresh_reg(f), next = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %%v%d [mask]\n", bit, sty, one, ev_s);
			pir_buf_printf(&f->body_buf, "    %%v%d = or.%s %%v%d, %%v%d\n", next, sty, acc, bit);
			acc = next;
		}
		pir_emit_store_scalar(f, acc, dst_ptr, bt);
		return;
	}

	if (bt->kind == Type_BitField) {
		for (isize i = 0; i < cl.elems.count; i++) {
			Ast *el = cl.elems[i];
			isize fidx = i;
			Ast *val_ast = el;
			if (el->kind == Ast_FieldValue) {
				String fname = el->FieldValue.field->Ident.token.string;
				val_ast = el->FieldValue.value;
				fidx = -1;
				for (isize k = 0; k < bt->BitField.fields.count; k++) {
					if (bt->BitField.fields[k]->token.string == fname) { fidx = k; break; }
				}
			}
			if (fidx >= 0 && fidx < bt->BitField.fields.count) {
				PirBitFieldInfo bf;
				bf.is_bf      = true;
				bf.base_ptr   = dst_ptr;
				bf.bf_type    = bt;
				bf.field_type = bt->BitField.fields[fidx]->type;
				bf.bit_offset = bt->BitField.bit_offsets[fidx];
				bf.bit_size   = bt->BitField.bit_sizes[fidx];
				pir_emit_bit_field_write(f, bf, pir_emit_expr(f, val_ast, bf.field_type));
			}
		}
		return;
	}

	if (bt->kind == Type_Matrix) {
		Type *et = bt->Matrix.elem;
		int64_t esz = pir_type_size(et);
		int64_t rows = bt->Matrix.row_count, cols = bt->Matrix.column_count;
		/* Matrix literals in Odin are written in row-major order! */
		for (isize i = 0; i < cl.elems.count; i++) {
			int64_t r = i / cols;
			int64_t c = i % cols;
			if (r >= rows) break;
			int64_t off = bt->Matrix.is_row_major
				? (r * bt->Matrix.stride_in_bytes + c * esz)
				: (c * bt->Matrix.stride_in_bytes + r * esz);
			pir_emit_expr_into(f, cl.elems[i], pir_emit_ptr_add_const(f, dst_ptr, off), et);
		}
		return;
	}
}

static void pir_emit_expr_into(PirFunc *f, Ast *expr, int dst_ptr, Type *dst_type) {
	if (!expr || !dst_type || f->terminated) return;
	expr = unparen_expr(expr);
	if (expr->kind == Ast_Uninit) return;
	if (expr->kind == Ast_CompoundLit) {
		Type *ct = type_of_expr(expr);
		if (ct && are_types_identical(base_type(ct), base_type(dst_type))) {
			pir_emit_compound_into(f, expr, dst_ptr, dst_type);
			return;
		}
	}
	PirVal v = pir_emit_expr(f, expr, dst_type);
	pir_store_val_to_addr(f, v, dst_ptr, dst_type);
}

/* =========================================================================
 * Main Expression Lowering
 * ========================================================================= */

static PirVal pir_emit_expr(PirFunc *f, Ast *expr, Type *hint_type) {
	PirGen *g = f->gen;
	if (!expr || f->terminated) return pir_val_void();
	expr = unparen_expr(expr);
	pir_emit_loc(f, expr);

	TypeAndValue tav = type_and_value_of_expr(expr);
	Type *expr_t = tav.type ? default_type(tav.type) : (hint_type ? default_type(hint_type) : nullptr);
	if (hint_type && tav.type && is_type_untyped(tav.type)) {
		expr_t = hint_type;
	}

	/* Type used as typeid value */
	if (tav.mode == Addressing_Type && tav.type) {
		uint64_t tid = type_hash_canonical_type(default_type(tav.type));
		return pir_val_scalar(pir_emit_const_uint(f, pir_ptr_int_type(g), tid), t_typeid);
	}

	/* Constant-folded expression */
	if (tav.mode == Addressing_Constant && tav.value.kind != ExactValue_Invalid &&
	    tav.value.kind != ExactValue_Compound && tav.value.kind != ExactValue_Variant &&
	    expr->kind != Ast_CompoundLit && expr->kind != Ast_ProcLit) {
		return pir_emit_exact_value(f, tav.value, expr_t ? expr_t : default_type(tav.type));
	}

	switch (expr->kind) {
	case Ast_Uninit: {
		if (!expr_t || pir_type_is_zero_sized(expr_t)) return pir_val_void();
		if (pir_type_is_scalar_ssa(expr_t)) {
			int r = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = const.%s undef\n", r, pir_scalar_type_name(g, expr_t));
			return pir_val_scalar(r, expr_t);
		}
		return pir_val_addr(pir_alloca_type(f, expr_t), expr_t);
	}

	case Ast_Implicit:
		if (expr->Implicit.kind == Token_context) {
			int cptr = f->ctx_slot_reg ? f->ctx_slot_reg : f->ctx_param_reg;
			return pir_val_addr(cptr, t_context);
		}
		return pir_val_void();

	case Ast_BasicDirective: {
		String dn = expr->BasicDirective.name.string;
		if (dn == "caller_location" || dn == "location") {
			return pir_val_addr(pir_emit_source_code_location(f, expr), t_source_code_location);
		}
		if (tav.value.kind != ExactValue_Invalid) {
			return pir_emit_exact_value(f, tav.value, expr_t);
		}
		return pir_val_void();
	}

	case Ast_Ident: {
		Entity *e = entity_of_node(expr);
		if (!e) return pir_val_void();
		if (e->kind == Entity_Nil) {
			return pir_val_scalar(0, t_untyped_nil);
		}
		if (e->kind == Entity_Constant) {
			return pir_emit_exact_value(f, e->Constant.value, expr_t ? expr_t : e->type);
		}
		if (e->kind == Entity_Procedure) {
			pir_ensure_proc_declared(g, e);
			int r = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
			pir_buf_sym_str(&f->body_buf, pir_entity_sym(g, e));
			pir_buf_putc(&f->body_buf, '\n');
			return pir_val_scalar(r, e->type);
		}
		if (e->kind == Entity_Variable) {
			PirVal a = pir_emit_addr(f, expr);
			return pir_load_if_addr(f, a);
		}
		return pir_val_void();
	}

	case Ast_ProcLit: {
		/* Anonymous / nested procedure literal */
		DeclInfo *di = expr->ProcLit.decl;
		Entity *pe = di ? di->entity.load() : nullptr;
		if (!pe) {
			/* Synthesize an entity for anonymous procedure literal */
			pe = alloc_entity_procedure(nullptr, ast_token(expr), expr_t, expr->ProcLit.tags);
			pe->decl_info = di ? di : make_decl_info(nullptr, nullptr);
			pe->decl_info->proc_lit = expr;
			pe->decl_info->entity   = pe;
		}
		pir_ensure_proc_declared(g, pe);
		int r = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
		pir_buf_sym_str(&f->body_buf, pir_entity_sym(g, pe));
		pir_buf_putc(&f->body_buf, '\n');
		return pir_val_scalar(r, expr_t);
	}

	case Ast_CompoundLit: {
		Type *t = expr_t;
		int slot = pir_alloca_type(f, t);
		pir_emit_compound_into(f, expr, slot, t);
		return pir_type_is_scalar_ssa(t) ? pir_load_if_addr(f, pir_val_addr(slot, t)) : pir_val_addr(slot, t);
	}

	case Ast_UnaryExpr: {
		TokenKind op = expr->UnaryExpr.op.kind;
		if (op == Token_And) {
			PirVal a = pir_emit_addr(f, expr->UnaryExpr.expr);
			return pir_val_scalar(a.reg, expr_t);
		}
		PirVal sub = pir_emit_expr(f, expr->UnaryExpr.expr, expr_t);
		if (op == Token_Add) return sub;
		if (op == Token_Not) {
			int b = pir_emit_to_bool_i8(f, sub);
			int r = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = xor.i8 %%v%d, 1\n", r, b);
			return pir_emit_conv(f, pir_val_scalar(r, t_bool), expr_t);
		}
		Type *bt = base_type(expr_t);
		/* Array/Vector unary negation or bitwise not */
		if (bt && (bt->kind == Type_Array || bt->kind == Type_SimdVector)) {
			Type *et = (bt->kind == Type_Array) ? bt->Array.elem : bt->SimdVector.elem;
			int64_t cnt = (bt->kind == Type_Array) ? bt->Array.count : bt->SimdVector.count;
			int64_t esz = pir_type_size(et);
			const char *sty = pir_scalar_type_name(g, et);
			int sp = pir_ensure_addr(f, sub);
			int dp = pir_alloca_type(f, expr_t);
			for (int64_t i = 0; i < cnt; i++) {
				int v = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, sp, i * esz), et);
				int r = pir_fresh_reg(f);
				if (op == Token_Sub) {
					pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n", r, pir_type_is_float(et) ? "fneg" : "neg", sty, v);
				} else {
					pir_buf_printf(&f->body_buf, "    %%v%d = not.%s %%v%d\n", r, sty, v);
				}
				pir_emit_store_scalar(f, r, pir_emit_ptr_add_const(f, dp, i * esz), et);
			}
			return pir_val_addr(dp, expr_t);
		}
		/* Scalar unary `-` or `~` */
		sub = pir_load_if_addr(f, pir_emit_conv(f, sub, expr_t));
		const char *sty = pir_scalar_type_name(g, expr_t);
		int r = pir_fresh_reg(f);
		if (op == Token_Sub) {
			pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d\n", r, pir_type_is_float(expr_t) ? "fneg" : "neg", sty, sub.reg);
		} else if (op == Token_Xor) {
			pir_buf_printf(&f->body_buf, "    %%v%d = not.%s %%v%d\n", r, sty, sub.reg);
		} else {
			return sub;
		}
		return pir_val_scalar(r, expr_t);
	}

	case Ast_DerefExpr: {
		PirVal a = pir_emit_addr(f, expr);
		return pir_load_if_addr(f, a);
	}

	case Ast_BinaryExpr: {
		TokenKind op = expr->BinaryExpr.op.kind;
		Ast *le = expr->BinaryExpr.left;
		Ast *re = expr->BinaryExpr.right;

		/* Short-circuit logical && and || */
		if (op == Token_CmpAnd || op == Token_CmpOr) {
			int slot = pir_alloca_type(f, t_bool);
			PirVal lv = pir_emit_expr(f, le);
			int lb = pir_emit_to_bool_i8(f, lv);
			pir_emit_store_scalar(f, lb, slot, t_bool);
			std::string l_rhs = pir_fresh_lbl(f, "sc_r");
			std::string l_end = pir_fresh_lbl(f, "sc_e");
			if (op == Token_CmpAnd) {
				pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", lb, l_rhs.c_str(), l_end.c_str());
			} else {
				pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", lb, l_end.c_str(), l_rhs.c_str());
			}
			f->terminated = true;
			pir_emit_label(f, l_rhs);
			PirVal rv = pir_emit_expr(f, re);
			int rb = pir_emit_to_bool_i8(f, rv);
			pir_emit_store_scalar(f, rb, slot, t_bool);
			pir_emit_fallthrough(f, l_end);
			pir_emit_label(f, l_end);
			return pir_emit_conv(f, pir_val_scalar(pir_emit_load_scalar(f, slot, t_bool), t_bool), expr_t ? expr_t : t_bool);
		}

		/* `in` / `not_in` on bit_set or map */
		if (op == Token_in || op == Token_not_in) {
			Type *rt = base_type(type_of_expr(re));
			if (rt && rt->kind == Type_BitSet) {
				PirVal elem = pir_load_if_addr(f, pir_emit_expr(f, le));
				PirVal bset = pir_load_if_addr(f, pir_emit_expr(f, re));
				const char *sty = pir_scalar_type_name(g, rt);
				int ev = pir_emit_int_resize(f, elem.reg, elem.type, sty, pir_type_is_signed_int(elem.type));
				if (rt->BitSet.lower != 0) {
					int sub = pir_fresh_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %" PRId64 " [wrap]\n", sub, sty, ev, rt->BitSet.lower);
					ev = sub;
				}
				int one = pir_emit_const_int(f, sty, 1);
				int bit = pir_fresh_reg(f), masked = pir_fresh_reg(f), res = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = shl.%s %%v%d, %%v%d [mask]\n", bit, sty, one, ev);
				pir_buf_printf(&f->body_buf, "    %%v%d = and.%s %%v%d, %%v%d\n", masked, sty, bset.reg, bit);
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, 0\n",
				               res, (op == Token_in) ? "cmp_ne" : "cmp_eq", sty, masked);
				return pir_val_scalar(res, t_bool);
			}
			return pir_val_scalar(pir_emit_const_int(f, "i8", 0), t_bool);
		}

		/* Comparisons */
		if (op == Token_CmpEq || op == Token_NotEq || op == Token_Lt || op == Token_LtEq || op == Token_Gt || op == Token_GtEq) {
			Type *lt_ast = type_of_expr(le);
			Type *rt_ast = type_of_expr(re);
			Type *cmp_t = (!lt_ast || is_type_untyped(lt_ast)) ? rt_ast : lt_ast;
			PirVal lv = pir_emit_expr(f, le, cmp_t);
			PirVal rv = pir_emit_expr(f, re, cmp_t);
			return pir_emit_compare(f, op, lv, rv);
		}

		/* BitSet set algebra (+ union, - diff, & intersect, ~ symdiff) */
		Type *bt = base_type(expr_t);
		if (bt && bt->kind == Type_BitSet) {
			PirVal lv = pir_load_if_addr(f, pir_emit_expr(f, le, expr_t));
			PirVal rv = pir_load_if_addr(f, pir_emit_expr(f, re, expr_t));
			TokenKind bop = (op == Token_Add || op == Token_Or) ? Token_Or
			              : (op == Token_Sub || op == Token_AndNot) ? Token_AndNot
			              : (op == Token_And) ? Token_And : Token_Xor;
			return pir_emit_scalar_binop(f, bop, lv, rv, expr_t);
		}

		/* Complex arithmetic */
		if (bt && is_type_complex(bt)) {
			Type *et = (bt->Basic.kind == Basic_complex32) ? t_f16 : (bt->Basic.kind == Basic_complex64 ? t_f32 : t_f64);
			int64_t esz = pir_type_size(et);
			const char *sty = pir_scalar_type_name(g, et);
			int lp = pir_ensure_addr(f, pir_emit_conv(f, pir_emit_expr(f, le, expr_t), expr_t));
			int rp = pir_ensure_addr(f, pir_emit_conv(f, pir_emit_expr(f, re, expr_t), expr_t));
			int ar = pir_emit_load_scalar(f, lp, et), ai = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, lp, esz), et);
			int br = pir_emit_load_scalar(f, rp, et), bi = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, rp, esz), et);
			int rr = pir_fresh_reg(f), ri = pir_fresh_reg(f);
			if (op == Token_Add || op == Token_Sub) {
				const char *fop = (op == Token_Add) ? "fadd" : "fsub";
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", rr, fop, sty, ar, br);
				pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d\n", ri, fop, sty, ai, bi);
			} else if (op == Token_Mul) {
				int t1 = pir_fresh_reg(f), t2 = pir_fresh_reg(f), t3 = pir_fresh_reg(f), t4 = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = fmul.%s %%v%d, %%v%d\n", t1, sty, ar, br);
				pir_buf_printf(&f->body_buf, "    %%v%d = fmul.%s %%v%d, %%v%d\n", t2, sty, ai, bi);
				pir_buf_printf(&f->body_buf, "    %%v%d = fsub.%s %%v%d, %%v%d\n", rr, sty, t1, t2);
				pir_buf_printf(&f->body_buf, "    %%v%d = fmul.%s %%v%d, %%v%d\n", t3, sty, ar, bi);
				pir_buf_printf(&f->body_buf, "    %%v%d = fmul.%s %%v%d, %%v%d\n", t4, sty, ai, br);
				pir_buf_printf(&f->body_buf, "    %%v%d = fadd.%s %%v%d, %%v%d\n", ri, sty, t3, t4);
			} else {
				/* Division */
				int d1 = pir_fresh_reg(f), d2 = pir_fresh_reg(f), den = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = fmul.%s %%v%d, %%v%d\n", d1, sty, br, br);
				pir_buf_printf(&f->body_buf, "    %%v%d = fmul.%s %%v%d, %%v%d\n", d2, sty, bi, bi);
				pir_buf_printf(&f->body_buf, "    %%v%d = fadd.%s %%v%d, %%v%d\n", den, sty, d1, d2);
				int n1 = pir_fresh_reg(f), n2 = pir_fresh_reg(f), nr = pir_fresh_reg(f);
				int n3 = pir_fresh_reg(f), n4 = pir_fresh_reg(f), ni = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = fmul.%s %%v%d, %%v%d\n", n1, sty, ar, br);
				pir_buf_printf(&f->body_buf, "    %%v%d = fmul.%s %%v%d, %%v%d\n", n2, sty, ai, bi);
				pir_buf_printf(&f->body_buf, "    %%v%d = fadd.%s %%v%d, %%v%d\n", nr, sty, n1, n2);
				pir_buf_printf(&f->body_buf, "    %%v%d = fdiv.%s %%v%d, %%v%d\n", rr, sty, nr, den);
				pir_buf_printf(&f->body_buf, "    %%v%d = fmul.%s %%v%d, %%v%d\n", n3, sty, ai, br);
				pir_buf_printf(&f->body_buf, "    %%v%d = fmul.%s %%v%d, %%v%d\n", n4, sty, ar, bi);
				pir_buf_printf(&f->body_buf, "    %%v%d = fsub.%s %%v%d, %%v%d\n", ni, sty, n3, n4);
				pir_buf_printf(&f->body_buf, "    %%v%d = fdiv.%s %%v%d, %%v%d\n", ri, sty, ni, den);
			}
			int slot = pir_alloca_type(f, expr_t);
			pir_emit_store_scalar(f, rr, slot, et);
			pir_emit_store_scalar(f, ri, pir_emit_ptr_add_const(f, slot, esz), et);
			return pir_val_addr(slot, expr_t);
		}

		/* Matrix multiplication & Matrix-Vector multiplication */
		if (op == Token_Mul && base_type(type_of_expr(le))->kind == Type_Matrix) {
			Type *lm = base_type(type_of_expr(le));
			Type *rt_b = base_type(type_of_expr(re));
			Type *et = lm->Matrix.elem;
			int64_t esz = pir_type_size(et);
			const char *sty = pir_scalar_type_name(g, et);
			bool is_flt = pir_type_is_float(et);
			int lp = pir_ensure_addr(f, pir_emit_expr(f, le));
			int rp = pir_ensure_addr(f, pir_emit_expr(f, re));

			if (rt_b->kind == Type_Matrix) {
				Type *dm = base_type(expr_t);
				int dp = pir_alloca_type(f, expr_t);
				for (int64_t r = 0; r < dm->Matrix.row_count; r++) {
					for (int64_t c = 0; c < dm->Matrix.column_count; c++) {
						int acc = is_flt ? pir_emit_const_f64(f, et, 0.0) : pir_emit_const_int(f, sty, 0);
						for (int64_t k = 0; k < lm->Matrix.column_count; k++) {
							int64_t loff = lm->Matrix.is_row_major ? (r * lm->Matrix.stride_in_bytes + k * esz) : (k * lm->Matrix.stride_in_bytes + r * esz);
							int64_t roff = rt_b->Matrix.is_row_major ? (k * rt_b->Matrix.stride_in_bytes + c * esz) : (c * rt_b->Matrix.stride_in_bytes + k * esz);
							int lv = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, lp, loff), et);
							int rv = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, rp, roff), et);
							int prod = pir_fresh_reg(f), sum = pir_fresh_reg(f);
							pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d%s\n", prod, is_flt ? "fmul" : "mul", sty, lv, rv, is_flt ? "" : " [wrap]");
							pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d%s\n", sum, is_flt ? "fadd" : "add", sty, acc, prod, is_flt ? "" : " [wrap]");
							acc = sum;
						}
						int64_t doff = dm->Matrix.is_row_major ? (r * dm->Matrix.stride_in_bytes + c * esz) : (c * dm->Matrix.stride_in_bytes + r * esz);
						pir_emit_store_scalar(f, acc, pir_emit_ptr_add_const(f, dp, doff), et);
					}
				}
				return pir_val_addr(dp, expr_t);
			}
			if (rt_b->kind == Type_Array) {
				int dp = pir_alloca_type(f, expr_t);
				for (int64_t r = 0; r < lm->Matrix.row_count; r++) {
					int acc = is_flt ? pir_emit_const_f64(f, et, 0.0) : pir_emit_const_int(f, sty, 0);
					for (int64_t k = 0; k < lm->Matrix.column_count; k++) {
						int64_t loff = lm->Matrix.is_row_major ? (r * lm->Matrix.stride_in_bytes + k * esz) : (k * lm->Matrix.stride_in_bytes + r * esz);
						int lv = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, lp, loff), et);
						int rv = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, rp, k * esz), et);
						int prod = pir_fresh_reg(f), sum = pir_fresh_reg(f);
						pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d%s\n", prod, is_flt ? "fmul" : "mul", sty, lv, rv, is_flt ? "" : " [wrap]");
						pir_buf_printf(&f->body_buf, "    %%v%d = %s.%s %%v%d, %%v%d%s\n", sum, is_flt ? "fadd" : "add", sty, acc, prod, is_flt ? "" : " [wrap]");
						acc = sum;
					}
					pir_emit_store_scalar(f, acc, pir_emit_ptr_add_const(f, dp, r * esz), et);
				}
				return pir_val_addr(dp, expr_t);
			}
		}

		/* Array / SIMD vector element-wise arithmetic (with scalar broadcast!) */
		if (bt && (bt->kind == Type_Array || bt->kind == Type_SimdVector)) {
			Type *et = (bt->kind == Type_Array) ? bt->Array.elem : bt->SimdVector.elem;
			int64_t cnt = (bt->kind == Type_Array) ? bt->Array.count : bt->SimdVector.count;
			int64_t esz = pir_type_size(et);
			PirVal lv = pir_emit_conv(f, pir_emit_expr(f, le, expr_t), expr_t);
			PirVal rv = pir_emit_conv(f, pir_emit_expr(f, re, expr_t), expr_t);
			int lp = pir_ensure_addr(f, lv), rp = pir_ensure_addr(f, rv);
			int dp = pir_alloca_type(f, expr_t);
			for (int64_t i = 0; i < cnt; i++) {
				PirVal ea = pir_val_scalar(pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, lp, i * esz), et), et);
				PirVal eb = pir_val_scalar(pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, rp, i * esz), et), et);
				PirVal er = pir_emit_scalar_binop(f, op, ea, eb, et);
				pir_emit_store_scalar(f, er.reg, pir_emit_ptr_add_const(f, dp, i * esz), et);
			}
			return pir_val_addr(dp, expr_t);
		}

		/* Standard scalar binary arithmetic / bitwise / shift */
		PirVal lv = pir_emit_expr(f, le, expr_t);
		PirVal rv = pir_emit_expr(f, re, (op == Token_Shl || op == Token_Shr) ? nullptr : expr_t);
		return pir_emit_scalar_binop(f, op, lv, rv, expr_t);
	}

	case Ast_SelectorExpr: {
		Ast *base_e = expr->SelectorExpr.expr;
		Ast *sel_e  = expr->SelectorExpr.selector;

		/* Swizzle (v.xy, v.zyx, etc.) */
		if (expr->SelectorExpr.swizzle_count >= 2) {
			PirVal bv = pir_emit_expr(f, base_e);
			int bp = pir_ensure_addr(f, bv);
			Type *bt = base_type(bv.type);
			Type *et = (bt->kind == Type_Array) ? bt->Array.elem : bt->SimdVector.elem;
			int64_t esz = pir_type_size(et);
			int64_t eal = pir_type_align(et);
			int dp = pir_alloca_type(f, expr_t);
			for (u8 i = 0; i < expr->SelectorExpr.swizzle_count; i++) {
				int lane = (expr->SelectorExpr.swizzle_indices >> (i * 2)) & 3;
				pir_emit_copy_mem(f, pir_emit_ptr_add_const(f, dp, i * esz),
				                  pir_emit_ptr_add_const(f, bp, lane * esz), esz, eal);
			}
			return pir_val_addr(dp, expr_t);
		}

		/* BitField read */
		PirBitFieldInfo bf;
		if (pir_lookup_bit_field(expr, &bf, f)) {
			return pir_emit_bit_field_read(f, bf);
		}

		/* Package-qualified proc/const/var */
		Entity *be = (base_e->kind == Ast_Ident) ? entity_of_node(base_e) : nullptr;
		Entity *se = entity_of_node(sel_e);
		if (be && be->kind == Entity_ImportName && se) {
			if (se->kind == Entity_Constant) {
				return pir_emit_exact_value(f, se->Constant.value, expr_t ? expr_t : se->type);
			}
			if (se->kind == Entity_Procedure) {
				pir_ensure_proc_declared(g, se);
				int r = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = addr ", r);
				pir_buf_sym_str(&f->body_buf, pir_entity_sym(g, se));
				pir_buf_putc(&f->body_buf, '\n');
				return pir_val_scalar(r, se->type);
			}
		}

		/* Enum member: MyEnum.Variant */
		TypeAndValue btav = type_and_value_of_expr(base_e);
		if (btav.mode == Addressing_Type && base_type(btav.type)->kind == Type_Enum) {
			if (se && se->kind == Entity_Constant) {
				return pir_emit_exact_value(f, se->Constant.value, btav.type);
			}
		}

		/* Normal struct/array field access */
		PirVal a = pir_emit_addr(f, expr);
		return pir_load_if_addr(f, a);
	}

	case Ast_ImplicitSelectorExpr: {
		/* `.Variant` enum literal -> should usually be Addressing_Constant above, fallback: */
		Entity *se = entity_of_node(expr->ImplicitSelectorExpr.selector);
		if (se && se->kind == Entity_Constant) {
			return pir_emit_exact_value(f, se->Constant.value, expr_t);
		}
		return pir_val_void();
	}

	case Ast_IndexExpr:
	case Ast_MatrixIndexExpr: {
		PirVal a = pir_emit_addr(f, expr);
		return pir_load_if_addr(f, a);
	}

	case Ast_SliceExpr: {
		Ast *base_e = expr->SliceExpr.expr;
		Type *bt = base_type(type_of_expr(base_e));
		int64_t pb = g->cfg.target_info.ptr_bytes;
		const char *ity = pir_ptr_int_type(g);

		int data_ptr = 0;
		int orig_len = 0;
		Type *elem_t = t_u8;

		if (bt->kind == Type_Pointer) {
			data_ptr = pir_load_if_addr(f, pir_emit_expr(f, base_e)).reg;
			bt = base_type(bt->Pointer.elem);
		}

		if (bt->kind == Type_Array || bt->kind == Type_EnumeratedArray) {
			if (data_ptr == 0) data_ptr = pir_ensure_addr(f, pir_emit_addr(f, base_e));
			elem_t = (bt->kind == Type_Array) ? bt->Array.elem : bt->EnumeratedArray.elem;
			int64_t cnt = (bt->kind == Type_Array) ? bt->Array.count : bt->EnumeratedArray.count;
			orig_len = pir_emit_const_int(f, ity, cnt);
		} else if (bt->kind == Type_MultiPointer) {
			data_ptr = pir_load_if_addr(f, pir_emit_expr(f, base_e)).reg;
			elem_t = bt->MultiPointer.elem;
		} else if (bt->kind == Type_Slice || bt->kind == Type_DynamicArray ||
		           (bt->kind == Type_Basic && (bt->Basic.kind == Basic_string || bt->Basic.kind == Basic_string16))) {
			int bp = (data_ptr != 0) ? data_ptr : pir_ensure_addr(f, pir_emit_expr(f, base_e));
			data_ptr = pir_emit_load_scalar(f, bp, t_rawptr);
			orig_len = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, bp, pb), t_int);
			elem_t = (bt->kind == Type_Slice) ? bt->Slice.elem :
			         (bt->kind == Type_DynamicArray) ? bt->DynamicArray.elem :
			         (bt->Basic.kind == Basic_string16 ? t_u16 : t_u8);
		} else if (bt->kind == Type_FixedCapacityDynamicArray) {
			if (data_ptr == 0) data_ptr = pir_ensure_addr(f, pir_emit_addr(f, base_e));
			elem_t = bt->FixedCapacityDynamicArray.elem;
			orig_len = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, data_ptr, type_offset_of(bt, 1)), t_int);
		}

		int lo_r = pir_emit_const_int(f, ity, 0);
		if (expr->SliceExpr.low) {
			PirVal lv = pir_load_if_addr(f, pir_emit_expr(f, expr->SliceExpr.low, t_int));
			lo_r = pir_emit_int_resize(f, lv.reg, lv.type, ity, pir_type_is_signed_int(lv.type));
		}
		int new_ptr = pir_emit_ptr_add_reg(f, data_ptr, lo_r, t_int, pir_type_size(elem_t));
		if (expr_t && base_type(expr_t)->kind == Type_MultiPointer) {
			return pir_val_scalar(new_ptr, expr_t);
		}
		int hi_r = orig_len;
		if (expr->SliceExpr.high) {
			PirVal hv = pir_load_if_addr(f, pir_emit_expr(f, expr->SliceExpr.high, t_int));
			hi_r = pir_emit_int_resize(f, hv.reg, hv.type, ity, pir_type_is_signed_int(hv.type));
		}
		int new_len = pir_fresh_reg(f);
		pir_buf_printf(&f->body_buf, "    %%v%d = sub.%s %%v%d, %%v%d [wrap]\n", new_len, ity, hi_r, lo_r);

		int slot = pir_alloca_type(f, expr_t);
		pir_emit_store_scalar(f, new_ptr, slot, t_rawptr);
		pir_emit_store_scalar(f, new_len, pir_emit_ptr_add_const(f, slot, pb), t_int);
		return pir_val_addr(slot, expr_t);
	}

	case Ast_TypeCast: {
		TokenKind ck = expr->TypeCast.token.kind;
		PirVal sub = pir_emit_expr(f, expr->TypeCast.expr);
		if (ck == Token_transmute) {
			/* Bitwise reinterpretation */
			if (pir_type_is_scalar_ssa(sub.type) && pir_type_is_scalar_ssa(expr_t) &&
			    pir_type_size(sub.type) == pir_type_size(expr_t)) {
				sub = pir_load_if_addr(f, sub);
				const char *sty = pir_scalar_type_name(g, sub.type);
				const char *dty = pir_scalar_type_name(g, expr_t);
				if (std::strcmp(sty, dty) == 0) return pir_val_scalar(sub.reg, expr_t);
				if (std::strcmp(sty, "ptr") == 0) {
					int r = pir_fresh_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = ptrtoint.%s %%v%d\n", r, dty, sub.reg);
					return pir_val_scalar(r, expr_t);
				}
				if (std::strcmp(dty, "ptr") == 0) {
					int r = pir_fresh_reg(f);
					pir_buf_printf(&f->body_buf, "    %%v%d = inttoptr.ptr %%v%d\n", r, sub.reg);
					return pir_val_scalar(r, expr_t);
				}
				int r = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = bitcast.%s %%v%d\n", r, dty, sub.reg);
				return pir_val_scalar(r, expr_t);
			}
			int p = pir_ensure_addr(f, sub);
			return pir_type_is_scalar_ssa(expr_t) ? pir_load_if_addr(f, pir_val_addr(p, expr_t)) : pir_val_addr(p, expr_t);
		}
		return pir_emit_conv(f, sub, expr_t);
	}

	case Ast_AutoCast: {
		PirVal sub = pir_emit_expr(f, expr->AutoCast.expr);
		return pir_emit_conv(f, sub, expr_t);
	}

	case Ast_TernaryIfExpr: {
		PirVal cv = pir_emit_expr(f, expr->TernaryIfExpr.cond);
		int cb = pir_emit_to_bool_i8(f, cv);
		int slot = (expr_t && !pir_type_is_zero_sized(expr_t)) ? pir_alloca_type(f, expr_t) : 0;
		std::string lt_l = pir_fresh_lbl(f, "tern_t"), lf_l = pir_fresh_lbl(f, "tern_f"), ld_l = pir_fresh_lbl(f, "tern_d");
		pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", cb, lt_l.c_str(), lf_l.c_str());
		f->terminated = true;
		pir_emit_label(f, lt_l);
		if (slot) pir_emit_expr_into(f, expr->TernaryIfExpr.x, slot, expr_t);
		else pir_emit_expr(f, expr->TernaryIfExpr.x);
		pir_emit_fallthrough(f, ld_l);
		pir_emit_label(f, lf_l);
		if (slot) pir_emit_expr_into(f, expr->TernaryIfExpr.y, slot, expr_t);
		else pir_emit_expr(f, expr->TernaryIfExpr.y);
		pir_emit_fallthrough(f, ld_l);
		pir_emit_label(f, ld_l);
		if (!slot) return pir_val_void();
		return pir_type_is_scalar_ssa(expr_t) ? pir_load_if_addr(f, pir_val_addr(slot, expr_t)) : pir_val_addr(slot, expr_t);
	}

	case Ast_TernaryWhenExpr: {
		TypeAndValue ctav = type_and_value_of_expr(expr->TernaryWhenExpr.cond);
		bool cond_true = (ctav.value.kind == ExactValue_Bool && ctav.value.value_bool);
		return pir_emit_expr(f, cond_true ? expr->TernaryWhenExpr.x : expr->TernaryWhenExpr.y, expr_t);
	}

	case Ast_TypeAssertion: {
		Ast *sub_e = expr->TypeAssertion.expr;
		Type *target_t = type_of_expr(expr->TypeAssertion.type);
		bool is_opt_ok = (expr->TypeAssertion.optional_ok ||
		                  (expr_t && base_type(expr_t)->kind == Type_Tuple));
		PirVal sv = pir_emit_expr(f, sub_e);
		Type *st = base_type(sv.type);

		int ok_reg = 0;
		int payload_ptr = 0;

		if (st && st->kind == Type_Union) {
			if (is_type_union_maybe_pointer_original_alignment(st)) {
				sv = pir_load_if_addr(f, sv);
				ok_reg = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = cmp_ne.ptr %%v%d, null\n", ok_reg, sv.reg);
				payload_ptr = pir_ensure_addr(f, sv);
			} else {
				int bp = pir_ensure_addr(f, sv);
				int64_t tsz = union_tag_size(st);
				int64_t toff = align_formula(st->Union.variant_block_size.load(), tsz);
				int tag = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, bp, toff), union_tag_type(st));
				int64_t want = pir_union_variant_index(st, target_t);
				ok_reg = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, %" PRId64 "\n",
				               ok_reg, pir_int_type_for_size(tsz), tag, want);
				payload_ptr = bp;
			}
		} else if (st && st->kind == Type_Basic && st->Basic.kind == Basic_any) {
			int bp = pir_ensure_addr(f, sv);
			int64_t pb = g->cfg.target_info.ptr_bytes;
			payload_ptr = pir_emit_load_scalar(f, bp, t_rawptr);
			int id_r = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, bp, pb), t_typeid);
			uint64_t want = type_hash_canonical_type(default_type(target_t));
			int want_r = pir_emit_const_uint(f, pir_ptr_int_type(g), want);
			ok_reg = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = cmp_eq.%s %%v%d, %%v%d\n", ok_reg, pir_ptr_int_type(g), id_r, want_r);
		} else {
			return pir_val_void();
		}

		if (is_opt_ok) {
			/* Build (T, bool) tuple */
			Type *tup = base_type(expr_t);
			if (!tup || tup->kind != Type_Tuple) {
				/* Construct synthetic tuple for `v, ok := x.(T)` */
				tup = alloc_type_tuple();
				slice_init(&tup->Tuple.variables, permanent_allocator(), 2);
				tup->Tuple.variables[0] = alloc_entity_variable(nullptr, blank_token, target_t);
				tup->Tuple.variables[1] = alloc_entity_variable(nullptr, blank_token, t_bool);
			}
			(void)type_size_of(tup);
			int slot = pir_alloca_type(f, tup);
			pir_emit_zero_mem(f, slot, pir_type_size(tup), pir_type_align(tup));
			std::string l_ok = pir_fresh_lbl(f, "ta_ok"), l_done = pir_fresh_lbl(f, "ta_done");
			pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", ok_reg, l_ok.c_str(), l_done.c_str());
			f->terminated = true;
			pir_emit_label(f, l_ok);
			if (!pir_type_is_zero_sized(target_t)) {
				pir_emit_copy_mem(f, pir_emit_ptr_add_const(f, slot, type_offset_of(tup, 0)),
				                  payload_ptr, pir_type_size(target_t), pir_type_align(target_t));
			}
			pir_emit_fallthrough(f, l_done);
			pir_emit_label(f, l_done);
			pir_emit_store_scalar(f, ok_reg, pir_emit_ptr_add_const(f, slot, type_offset_of(tup, 1)), t_bool);
			return pir_val_addr(slot, tup);
		} else {
			/* Checked single-value type assertion: trap if !ok */
			if (!g->cfg.no_bounds_check) {
				int bad = pir_fresh_reg(f);
				pir_buf_printf(&f->body_buf, "    %%v%d = xor.i8 %%v%d, 1\n", bad, ok_reg);
				pir_buf_printf(&f->body_buf, "    trap_if %%v%d\n", bad);
			}
			return pir_load_if_addr(f, pir_val_addr(payload_ptr, target_t));
		}
	}

	case Ast_OrElseExpr: {
		/* `x or_else y`: evaluate x (optional-ok tuple `(V, ok)`), if ok return V else evaluate y */
		PirVal xv = pir_emit_expr(f, expr->OrElseExpr.x);
		Type *xt = base_type(xv.type);
		int xp = pir_ensure_addr(f, xv);
		(void)type_size_of(xt);
		Type *vt = xt->Tuple.variables[0]->type;
		Type *okt = xt->Tuple.variables[1]->type;
		int ok_raw = pir_emit_load_scalar(f, pir_emit_ptr_add_const(f, xp, type_offset_of(xt, 1)), okt);
		int ok_b = pir_emit_to_bool_i8(f, pir_val_scalar(ok_raw, okt));

		int slot = pir_alloca_type(f, expr_t);
		std::string l_ok = pir_fresh_lbl(f, "oe_ok"), l_fb = pir_fresh_lbl(f, "oe_fb"), l_done = pir_fresh_lbl(f, "oe_done");
		pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", ok_b, l_ok.c_str(), l_fb.c_str());
		f->terminated = true;

		pir_emit_label(f, l_ok);
		pir_emit_copy_mem(f, slot, pir_emit_ptr_add_const(f, xp, type_offset_of(xt, 0)), pir_type_size(vt), pir_type_align(vt));
		pir_emit_fallthrough(f, l_done);

		pir_emit_label(f, l_fb);
		pir_emit_expr_into(f, expr->OrElseExpr.y, slot, expr_t);
		pir_emit_fallthrough(f, l_done);

		pir_emit_label(f, l_done);
		return pir_type_is_scalar_ssa(expr_t) ? pir_load_if_addr(f, pir_val_addr(slot, expr_t)) : pir_val_addr(slot, expr_t);
	}

	case Ast_OrReturnExpr: {
		/* Evaluate inner expr; last value is ok/err; if failure, store err into last named result and return */
		PirVal xv = pir_emit_expr(f, expr->OrReturnExpr.expr);
		Type *xt = base_type(xv.type);
		bool is_tup = (xt && xt->kind == Type_Tuple);
		int xp = is_tup ? pir_ensure_addr(f, xv) : 0;
		isize n = is_tup ? xt->Tuple.variables.count : 1;
		Type *last_t = is_tup ? xt->Tuple.variables[n - 1]->type : xt;
		PirVal last_v = is_tup
			? pir_load_if_addr(f, pir_val_addr(pir_emit_ptr_add_const(f, xp, type_offset_of(xt, n - 1)), last_t))
			: pir_load_if_addr(f, xv);

		/* For bool ok: fail when !ok. For non-bool error/enum/union: fail when err != 0 / err != nil */
		int fail_b = 0;
		if (pir_type_is_bool(last_t)) {
			int ok_b = pir_emit_to_bool_i8(f, last_v);
			fail_b = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = xor.i8 %%v%d, 1\n", fail_b, ok_b);
		} else {
			PirVal ne = pir_emit_compare(f, Token_NotEq, last_v, pir_val_scalar(0, t_untyped_nil));
			fail_b = ne.reg;
		}

		std::string l_ret = pir_fresh_lbl(f, "orr_ret"), l_ok = pir_fresh_lbl(f, "orr_ok");
		pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", fail_b, l_ret.c_str(), l_ok.c_str());
		f->terminated = true;

		pir_emit_label(f, l_ret);
		/* Store last_v into enclosing function's last result slot if present */
		if (!f->result_slots.empty()) {
			size_t ridx = f->result_slots.size() - 1;
			Type *rt = f->proc_type->Proc.results->Tuple.variables[static_cast<isize>(ridx)]->type;
			pir_store_val_to_addr(f, last_v, f->result_slots[ridx], rt);
		}
		pir_emit_defers_down_to(f, 0);
		/* Emit return from result_slots */
		if (f->ret_is_retbuf) {
			pir_emit_copy_mem(f, f->ret_ptr_reg, f->result_slots[0], pir_type_size(f->ret_single_type), pir_type_align(f->ret_single_type));
			pir_buf_puts(&f->body_buf, "    ret\n");
		} else if (f->ret_is_sret_ptr) {
			(void)type_size_of(f->ret_tuple_type);
			for (size_t i = 0; i < f->result_slots.size(); i++) {
				Type *rt = f->ret_tuple_type->Tuple.variables[static_cast<isize>(i)]->type;
				if (!pir_type_is_zero_sized(rt)) {
					pir_emit_copy_mem(f, pir_emit_ptr_add_const(f, f->ret_ptr_reg, type_offset_of(f->ret_tuple_type, static_cast<isize>(i))),
					                  f->result_slots[i], pir_type_size(rt), pir_type_align(rt));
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

		pir_emit_label(f, l_ok);
		if (!is_tup || n == 1) return pir_val_void();
		if (n == 2) {
			Type *vt = xt->Tuple.variables[0]->type;
			return pir_load_if_addr(f, pir_val_addr(pir_emit_ptr_add_const(f, xp, type_offset_of(xt, 0)), vt));
		}
		/* Tuple of first n-1 values */
		return pir_val_addr(xp, expr_t);
	}

	case Ast_OrBranchExpr: {
		PirVal xv = pir_emit_expr(f, expr->OrBranchExpr.expr);
		Type *xt = base_type(xv.type);
		bool is_tup = (xt && xt->kind == Type_Tuple);
		int xp = is_tup ? pir_ensure_addr(f, xv) : 0;
		isize n = is_tup ? xt->Tuple.variables.count : 1;
		Type *last_t = is_tup ? xt->Tuple.variables[n - 1]->type : xt;
		PirVal last_v = is_tup
			? pir_load_if_addr(f, pir_val_addr(pir_emit_ptr_add_const(f, xp, type_offset_of(xt, n - 1)), last_t))
			: pir_load_if_addr(f, xv);

		int fail_b = 0;
		if (pir_type_is_bool(last_t)) {
			int ok_b = pir_emit_to_bool_i8(f, last_v);
			fail_b = pir_fresh_reg(f);
			pir_buf_printf(&f->body_buf, "    %%v%d = xor.i8 %%v%d, 1\n", fail_b, ok_b);
		} else {
			fail_b = pir_emit_compare(f, Token_NotEq, last_v, pir_val_scalar(0, t_untyped_nil)).reg;
		}

		bool is_continue = (expr->OrBranchExpr.token.kind == Token_or_continue);
		std::string target_lbl;
		int target_defer = 0;
		String want_lbl = (expr->OrBranchExpr.label && expr->OrBranchExpr.label->kind == Ast_Ident)
			? expr->OrBranchExpr.label->Ident.token.string : String{};
		for (int i = static_cast<int>(f->break_targets.size()) - 1; i >= 0; i--) {
			const auto &bt_ref = f->break_targets[static_cast<size_t>(i)];
			if (is_continue && !bt_ref.is_loop) continue;
			if (want_lbl.len == 0 || bt_ref.label_name == std::string(reinterpret_cast<const char *>(want_lbl.text), static_cast<size_t>(want_lbl.len))) {
				target_lbl = is_continue ? bt_ref.continue_lbl : bt_ref.break_lbl;
				target_defer = bt_ref.defer_depth;
				break;
			}
		}

		std::string l_br = pir_fresh_lbl(f, "orb_br"), l_ok = pir_fresh_lbl(f, "orb_ok");
		pir_buf_printf(&f->body_buf, "    br %%v%d, .%s, .%s\n", fail_b, l_br.c_str(), l_ok.c_str());
		f->terminated = true;
		pir_emit_label(f, l_br);
		pir_emit_defers_down_to(f, target_defer);
		if (!target_lbl.empty()) {
			pir_buf_printf(&f->body_buf, "    jmp .%s\n", target_lbl.c_str());
			f->terminated = true;
		}
		pir_emit_label(f, l_ok);
		if (!is_tup || n == 1) return pir_val_void();
		if (n == 2) {
			Type *vt = xt->Tuple.variables[0]->type;
			return pir_load_if_addr(f, pir_val_addr(pir_emit_ptr_add_const(f, xp, type_offset_of(xt, 0)), vt));
		}
		return pir_val_addr(xp, expr_t);
	}

	case Ast_CallExpr:
		return pir_emit_call_expr(f, &expr->CallExpr, expr_t);

	case Ast_SelectorCallExpr:
		return pir_emit_expr(f, expr->SelectorCallExpr.call, expr_t);

	default:
		break;
	}

	return pir_val_void();
}
