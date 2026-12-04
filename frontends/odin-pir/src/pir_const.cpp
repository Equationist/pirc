/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Constant serialization, static global data + relocations, and runtime Type_Info tables.
 */

#include "pir_internal.hpp"

/* =========================================================================
 * Endian-aware blob writers
 * ========================================================================= */

static void pir_blob_ensure(PirConstBlob *b, size_t end_off) {
	if (b->bytes.size() < end_off) {
		b->bytes.resize(end_off, 0);
	}
}

static void pir_blob_write_u8(PirConstBlob *b, size_t off, uint8_t v) {
	pir_blob_ensure(b, off + 1);
	b->bytes[off] = v;
}

static void pir_blob_write_int(PirGen *g, PirConstBlob *b, size_t off, int64_t sz, uint64_t v, bool swap_endian) {
	pir_blob_ensure(b, off + static_cast<size_t>(sz));
	bool be = g->cfg.target_info.is_big_endian;
	if (swap_endian) be = !be;
	for (int64_t i = 0; i < sz; i++) {
		uint8_t byte = static_cast<uint8_t>((v >> (i * 8)) & 0xffu);
		size_t idx = be ? (off + static_cast<size_t>(sz - 1 - i)) : (off + static_cast<size_t>(i));
		b->bytes[idx] = byte;
	}
}

static void pir_blob_write_i128(PirGen *g, PirConstBlob *b, size_t off, uint64_t lo, uint64_t hi, bool swap_endian) {
	pir_blob_ensure(b, off + 16);
	bool be = g->cfg.target_info.is_big_endian;
	if (swap_endian) be = !be;
	if (!be) {
		pir_blob_write_int(g, b, off,     8, lo, false);
		pir_blob_write_int(g, b, off + 8, 8, hi, false);
	} else {
		pir_blob_write_int(g, b, off,     8, hi, true);
		pir_blob_write_int(g, b, off + 8, 8, lo, true);
	}
}

static void pir_blob_write_reloc(PirGen *g, PirConstBlob *b, size_t off, const std::string &sym, int64_t addend = 0) {
	int pb = g->cfg.target_info.ptr_bytes;
	pir_blob_ensure(b, off + static_cast<size_t>(pb));
	for (int i = 0; i < pb; i++) b->bytes[off + static_cast<size_t>(i)] = 0;
	PirReloc r;
	r.offset = off;
	r.sym    = sym;
	r.addend = addend;
	b->relocs.push_back(r);
}

/* =========================================================================
 * String / byte constant interning
 * ========================================================================= */

static std::string pir_intern_bytes(PirGen *g, const uint8_t *data, size_t len, bool nul_term) {
	std::string key(reinterpret_cast<const char *>(data), len);
	auto &cache = nul_term ? g->cstr_cache : g->raw_str_cache;
	auto it = cache.find(key);
	if (it != cache.end()) return it->second;

	int id = g->next_anon_id++;
	char symbuf[64];
	std::snprintf(symbuf, sizeof(symbuf), "%s%d", nul_term ? "__ocstr_" : "__ostr_", id);
	std::string sym(symbuf);
	cache[key] = sym;

	pir_buf_printf(&g->data_buf, "@%s = data align 1 { ", sym.c_str());
	if (len > 0) {
		pir_buf_quoted_bytes(&g->data_buf, data, len);
		if (nul_term) pir_buf_puts(&g->data_buf, ", 0");
	} else {
		pir_buf_puts(&g->data_buf, "0");
	}
	pir_buf_puts(&g->data_buf, " }\n");
	return sym;
}

static std::string pir_intern_cstr(PirGen *g, const char *s, size_t len) {
	return pir_intern_bytes(g, reinterpret_cast<const uint8_t *>(s), len, true);
}

static std::string pir_intern_raw_str(PirGen *g, const uint8_t *s, size_t len) {
	return pir_intern_bytes(g, s, len, true);
}

/* Emit a PirConstBlob as PIR `data` or `global` declaration */
static void pir_emit_blob_decl(PirGen *g, const char *linkage, const char *kind,
                               const std::string &sym, int64_t align, const PirConstBlob &blob) {
	if (align < 1) align = 1;
	size_t total = blob.bytes.size();
	if (total == 0) {
		if (linkage && linkage[0]) {
			pir_buf_printf(&g->data_buf, "%s ", linkage);
		}
		pir_buf_sym_str(&g->data_buf, sym);
		if (std::strcmp(kind, "global") == 0) {
			pir_buf_printf(&g->data_buf, " = global [1 x i8] = zeroinit, align %" PRId64 "\n", align);
		} else {
			pir_buf_printf(&g->data_buf, " = data align %" PRId64 " { 0 }\n", align);
		}
		return;
	}

	bool all_zero = blob.relocs.empty();
	if (all_zero) {
		for (uint8_t c : blob.bytes) {
			if (c != 0) { all_zero = false; break; }
		}
	}

	if (all_zero && std::strcmp(kind, "global") == 0) {
		if (linkage && linkage[0]) {
			pir_buf_printf(&g->data_buf, "%s ", linkage);
		}
		pir_buf_sym_str(&g->data_buf, sym);
		pir_buf_printf(&g->data_buf, " = global [%zu x i8] = zeroinit, align %" PRId64 "\n", total, align);
		return;
	}

	/* Sort relocations by offset */
	std::vector<PirReloc> relocs = blob.relocs;
	std::sort(relocs.begin(), relocs.end(), [](const PirReloc &a, const PirReloc &b) {
		return a.offset < b.offset;
	});

	if (linkage && linkage[0]) {
		pir_buf_printf(&g->data_buf, "%s ", linkage);
	}
	pir_buf_sym_str(&g->data_buf, sym);
	if (std::strcmp(kind, "global") == 0) {
		pir_buf_printf(&g->data_buf, " = global align %" PRId64 " { ", align);
	} else {
		pir_buf_printf(&g->data_buf, " = data align %" PRId64 " { ", align);
	}

	size_t pb = static_cast<size_t>(g->cfg.target_info.ptr_bytes);
	size_t pos = 0;
	bool first = true;

	auto emit_raw_span = [&](size_t start, size_t end) {
		while (start < end) {
			/* Compress runs of >= 8 zeros into zeroinit */
			size_t z = start;
			while (z < end && blob.bytes[z] == 0) z++;
			if (z - start >= 8) {
				if (!first) pir_buf_puts(&g->data_buf, ", ");
				pir_buf_printf(&g->data_buf, "zeroinit %zu", z - start);
				first = false;
				start = z;
				continue;
			}
			/* Emit non-zero chunk (up to 64 bytes per quoted string) */
			size_t chunk_end = start;
			while (chunk_end < end && (chunk_end - start) < 64) {
				if (blob.bytes[chunk_end] == 0) {
					size_t z2 = chunk_end;
					while (z2 < end && blob.bytes[z2] == 0) z2++;
					if (z2 - chunk_end >= 8) break;
				}
				chunk_end++;
			}
			if (!first) pir_buf_puts(&g->data_buf, ", ");
			pir_buf_quoted_bytes(&g->data_buf, blob.bytes.data() + start, chunk_end - start);
			first = false;
			start = chunk_end;
		}
	};

	for (const PirReloc &r : relocs) {
		if (r.offset < pos) continue; /* Overlapping reloc guard */
		if (r.offset > pos) emit_raw_span(pos, r.offset);
		if (!first) pir_buf_puts(&g->data_buf, ", ");
		pir_buf_puts(&g->data_buf, "ptr ");
		pir_buf_sym_str(&g->data_buf, r.sym);
		if (r.addend > 0) {
			pir_buf_printf(&g->data_buf, " + %" PRId64, r.addend);
		} else if (r.addend < 0) {
			pir_buf_printf(&g->data_buf, " - %" PRId64, -r.addend);
		}
		first = false;
		pos = r.offset + pb;
	}
	if (pos < total) emit_raw_span(pos, total);

	pir_buf_puts(&g->data_buf, " }\n");
}

/* =========================================================================
 * ExactValue extraction helpers
 * ========================================================================= */

static bool pir_exact_value_to_i64(ExactValue const &v, int64_t *out) {
	switch (v.kind) {
	case ExactValue_Bool:
		*out = v.value_bool ? 1 : 0;
		return true;
	case ExactValue_Integer:
		*out = big_int_to_i64(&v.value_integer);
		return true;
	case ExactValue_Pointer:
		*out = v.value_pointer;
		return true;
	case ExactValue_Float:
		*out = static_cast<int64_t>(v.value_float);
		return true;
	case ExactValue_Rational:
		*out = static_cast<int64_t>(exact_value_to_f64(v));
		return true;
	case ExactValue_Typeid:
		*out = static_cast<int64_t>(type_hash_canonical_type(default_type(v.value_typeid)));
		return true;
	default:
		return false;
	}
}

static bool pir_exact_value_to_u64(ExactValue const &v, uint64_t *out) {
	switch (v.kind) {
	case ExactValue_Bool:
		*out = v.value_bool ? 1 : 0;
		return true;
	case ExactValue_Integer:
		if (big_int_is_neg(&v.value_integer)) {
			*out = static_cast<uint64_t>(big_int_to_i64(&v.value_integer));
		} else {
			*out = big_int_to_u64(&v.value_integer);
		}
		return true;
	case ExactValue_Pointer:
		*out = static_cast<uint64_t>(v.value_pointer);
		return true;
	case ExactValue_Typeid:
		*out = type_hash_canonical_type(default_type(v.value_typeid));
		return true;
	default:
		return false;
	}
}

static bool pir_exact_value_to_i128(ExactValue const &v, uint64_t *lo, uint64_t *hi) {
	if (v.kind == ExactValue_Integer) {
		BigInt x = v.value_integer;
		bool neg = big_int_is_neg(&x);
		BigInt ax = {};
		if (neg) big_int_neg(&ax, &x);
		else     big_int_init(&ax, &x);
		uint64_t alo = big_int_to_u64(&ax);
		BigInt sh_amt = {}, shifted = {};
		big_int_from_u64(&sh_amt, 64);
		big_int_shr(&shifted, &ax, &sh_amt);
		uint64_t ahi = big_int_to_u64(&shifted);
		if (neg) {
			/* Two's complement 128-bit negate */
			uint64_t nlo = ~alo + 1ull;
			uint64_t nhi = ~ahi + (nlo == 0ull ? 1ull : 0ull);
			*lo = nlo;
			*hi = nhi;
		} else {
			*lo = alo;
			*hi = ahi;
		}
		return true;
	}
	int64_t s = 0;
	if (pir_exact_value_to_i64(v, &s)) {
		*lo = static_cast<uint64_t>(s);
		*hi = (s < 0) ? ~0ull : 0ull;
		return true;
	}
	return false;
}

static bool pir_exact_value_to_f64(ExactValue const &v, double *out) {
	switch (v.kind) {
	case ExactValue_Float:
		*out = v.value_float;
		return true;
	case ExactValue_Rational:
		*out = exact_value_to_f64(v);
		return true;
	case ExactValue_Integer:
		*out = exact_value_to_f64(v);
		return true;
	default:
		return false;
	}
}

/* =========================================================================
 * Constant serialization into PirConstBlob
 * ========================================================================= */

static bool pir_serialize_exact_value(PirGen *g, ExactValue const &v, Type *target_type,
                                      PirConstBlob *blob, size_t base_off) {
	if (!target_type) return false;
	Type *bt = base_type(target_type);
	int64_t sz = type_size_of(bt);
	if (sz == 0) return true;
	pir_blob_ensure(blob, base_off + static_cast<size_t>(sz));

	if (v.kind == ExactValue_Invalid) return false;

	/* Union wrapping: if target is union and v has variant_type or concrete value */
	if (bt->kind == Type_Union) {
		if (v.kind == ExactValue_Variant && v.value_variant) {
			return pir_eval_const_blob(g, v.value_variant, target_type, blob, base_off);
		}
		if (v.variant_type) {
			if (is_type_union_maybe_pointer(bt)) {
				return pir_serialize_exact_value(g, v, v.variant_type, blob, base_off);
			}
			if (!pir_serialize_exact_value(g, v, v.variant_type, blob, base_off)) return false;
			int64_t tag = pir_union_variant_index(bt, v.variant_type);
			int64_t tag_sz = union_tag_size(bt);
			int64_t vbs = bt->Union.variant_block_size.load();
			int64_t tag_off = align_formula(vbs, tag_sz);
			pir_blob_write_int(g, blob, base_off + static_cast<size_t>(tag_off), tag_sz, static_cast<uint64_t>(tag), false);
			return true;
		}
		return false;
	}

	if (v.kind == ExactValue_Compound && v.value_compound) {
		return pir_eval_const_blob(g, v.value_compound, target_type, blob, base_off);
	}

	if (v.kind == ExactValue_Procedure && v.value_procedure) {
		Entity *pe = entity_of_node(v.value_procedure);
		if (pe) {
			pir_ensure_proc_declared(g, pe);
			pir_blob_write_reloc(g, blob, base_off, pir_entity_sym(g, pe));
			return true;
		}
		return false;
	}

	if (v.kind == ExactValue_Typeid) {
		uint64_t tid = type_hash_canonical_type(default_type(v.value_typeid));
		pir_blob_write_int(g, blob, base_off, sz, tid, false);
		return true;
	}

	if (bt->kind == Type_Enum) {
		return pir_serialize_exact_value(g, v, bt->Enum.base_type, blob, base_off);
	}

	if (bt->kind == Type_BitSet) {
		uint64_t lo = 0, hi = 0;
		if (!pir_exact_value_to_i128(v, &lo, &hi)) return false;
		if (sz == 16) pir_blob_write_i128(g, blob, base_off, lo, hi, false);
		else pir_blob_write_int(g, blob, base_off, sz, lo, false);
		return true;
	}

	if (bt->kind == Type_BitField) {
		return pir_serialize_exact_value(g, v, bt->BitField.backing_type, blob, base_off);
	}

	if (bt->kind == Type_Pointer || bt->kind == Type_MultiPointer || bt->kind == Type_Proc) {
		uint64_t u = 0;
		if (pir_exact_value_to_u64(v, &u)) {
			pir_blob_write_int(g, blob, base_off, sz, u, false);
			return true;
		}
		return false;
	}

	if (bt->kind == Type_Basic) {
		bool swap = pir_type_is_endian_swapped(g, bt);
		switch (bt->Basic.kind) {
		case Basic_string: {
			if (v.kind != ExactValue_String) return false;
			int64_t pb = g->cfg.target_info.ptr_bytes;
			if (v.value_string.len > 0) {
				std::string ssym = pir_intern_raw_str(g, v.value_string.text, static_cast<size_t>(v.value_string.len));
				pir_blob_write_reloc(g, blob, base_off, ssym);
			}
			pir_blob_write_int(g, blob, base_off + static_cast<size_t>(pb), pb,
			                   static_cast<uint64_t>(v.value_string.len), false);
			return true;
		}
		case Basic_cstring: {
			if (v.kind == ExactValue_String) {
				std::string ssym = pir_intern_raw_str(g, v.value_string.text, static_cast<size_t>(v.value_string.len));
				pir_blob_write_reloc(g, blob, base_off, ssym);
				return true;
			}
			uint64_t u = 0;
			if (pir_exact_value_to_u64(v, &u)) {
				pir_blob_write_int(g, blob, base_off, sz, u, false);
				return true;
			}
			return false;
		}
		case Basic_string16: {
			if (v.kind == ExactValue_String16) {
				int64_t pb = g->cfg.target_info.ptr_bytes;
				if (v.value_string16.len > 0) {
					std::vector<uint8_t> raw(static_cast<size_t>(v.value_string16.len) * 2 + 2, 0);
					for (isize i = 0; i < v.value_string16.len; i++) {
						uint16_t ch = v.value_string16.text[i];
						raw[static_cast<size_t>(i) * 2]     = static_cast<uint8_t>(ch & 0xffu);
						raw[static_cast<size_t>(i) * 2 + 1] = static_cast<uint8_t>((ch >> 8) & 0xffu);
					}
					std::string ssym = pir_intern_bytes(g, raw.data(), raw.size(), false);
					pir_blob_write_reloc(g, blob, base_off, ssym);
				}
				pir_blob_write_int(g, blob, base_off + static_cast<size_t>(pb), pb,
				                   static_cast<uint64_t>(v.value_string16.len), false);
				return true;
			}
			return false;
		}
		case Basic_f16:
		case Basic_f16le:
		case Basic_f16be: {
			double d = 0.0;
			if (!pir_exact_value_to_f64(v, &d)) return false;
			uint16_t h = pir_f32_to_f16_bits(static_cast<float>(d));
			pir_blob_write_int(g, blob, base_off, 2, h, swap);
			return true;
		}
		case Basic_f32:
		case Basic_f32le:
		case Basic_f32be: {
			double d = 0.0;
			if (!pir_exact_value_to_f64(v, &d)) return false;
			float fv = static_cast<float>(d);
			uint32_t bits = 0;
			std::memcpy(&bits, &fv, 4);
			pir_blob_write_int(g, blob, base_off, 4, bits, swap);
			return true;
		}
		case Basic_f64:
		case Basic_f64le:
		case Basic_f64be: {
			double d = 0.0;
			if (!pir_exact_value_to_f64(v, &d)) return false;
			uint64_t bits = 0;
			std::memcpy(&bits, &d, 8);
			pir_blob_write_int(g, blob, base_off, 8, bits, swap);
			return true;
		}
		case Basic_complex32:
		case Basic_complex64:
		case Basic_complex128: {
			double re = 0.0, im = 0.0;
			if (v.kind == ExactValue_Complex && v.value_complex) {
				pir_exact_value_to_f64(v.value_complex->real, &re);
				pir_exact_value_to_f64(v.value_complex->imag, &im);
			} else if (!pir_exact_value_to_f64(v, &re)) {
				return false;
			}
			Type *et = (bt->Basic.kind == Basic_complex32) ? t_f16 : (bt->Basic.kind == Basic_complex64 ? t_f32 : t_f64);
			int64_t esz = pir_type_size(et);
			ExactValue ev_re = exact_value_float(re), ev_im = exact_value_float(im);
			pir_serialize_exact_value(g, ev_re, et, blob, base_off);
			pir_serialize_exact_value(g, ev_im, et, blob, base_off + static_cast<size_t>(esz));
			return true;
		}
		case Basic_quaternion64:
		case Basic_quaternion128:
		case Basic_quaternion256: {
			double re = 0.0, im = 0.0, jm = 0.0, km = 0.0;
			if (v.kind == ExactValue_Quaternion && v.value_quaternion) {
				pir_exact_value_to_f64(v.value_quaternion->imag, &im);
				pir_exact_value_to_f64(v.value_quaternion->jmag, &jm);
				pir_exact_value_to_f64(v.value_quaternion->kmag, &km);
				pir_exact_value_to_f64(v.value_quaternion->real, &re);
			} else if (!pir_exact_value_to_f64(v, &re)) {
				return false;
			}
			Type *et = (bt->Basic.kind == Basic_quaternion64) ? t_f16 : (bt->Basic.kind == Basic_quaternion128 ? t_f32 : t_f64);
			int64_t esz = pir_type_size(et);
			/* Odin quaternion memory layout: (imag, jmag, kmag, real) = (x, y, z, w) */
			pir_serialize_exact_value(g, exact_value_float(im), et, blob, base_off + 0 * static_cast<size_t>(esz));
			pir_serialize_exact_value(g, exact_value_float(jm), et, blob, base_off + 1 * static_cast<size_t>(esz));
			pir_serialize_exact_value(g, exact_value_float(km), et, blob, base_off + 2 * static_cast<size_t>(esz));
			pir_serialize_exact_value(g, exact_value_float(re), et, blob, base_off + 3 * static_cast<size_t>(esz));
			return true;
		}
		case Basic_i128:
		case Basic_u128:
		case Basic_i128le:
		case Basic_u128le:
		case Basic_i128be:
		case Basic_u128be: {
			uint64_t lo = 0, hi = 0;
			if (!pir_exact_value_to_i128(v, &lo, &hi)) return false;
			pir_blob_write_i128(g, blob, base_off, lo, hi, swap);
			return true;
		}
		default: {
			uint64_t u = 0;
			if (pir_exact_value_to_u64(v, &u)) {
				pir_blob_write_int(g, blob, base_off, sz, u, swap);
				return true;
			}
			int64_t s = 0;
			if (pir_exact_value_to_i64(v, &s)) {
				pir_blob_write_int(g, blob, base_off, sz, static_cast<uint64_t>(s), swap);
				return true;
			}
			return false;
		}
		}
	}

	/* Array/Simd broadcast of scalar ExactValue */
	if (bt->kind == Type_Array) {
		int64_t esz = pir_type_size(bt->Array.elem);
		for (int64_t i = 0; i < bt->Array.count; i++) {
			if (!pir_serialize_exact_value(g, v, bt->Array.elem, blob, base_off + static_cast<size_t>(i * esz))) {
				return false;
			}
		}
		return true;
	}

	return false;
}

static bool pir_eval_const_blob(PirGen *g, Ast *expr, Type *target_type, PirConstBlob *blob, size_t base_off) {
	if (!expr) return true;
	expr = unparen_expr(expr);
	if (!target_type) target_type = type_of_expr(expr);
	if (!target_type) return false;
	Type *bt = base_type(target_type);
	int64_t sz = type_size_of(bt);
	if (sz == 0) return true;
	pir_blob_ensure(blob, base_off + static_cast<size_t>(sz));

	if (expr->kind == Ast_Uninit) return true;

	TypeAndValue tav = type_and_value_of_expr(expr);

	/* Nil literal -> zero bytes */
	if (tav.type && base_type(tav.type)->kind == Type_Basic && base_type(tav.type)->Basic.kind == Basic_UntypedNil) {
		return true;
	}

	/* Procedure identifier or ProcLit -> relocation */
	if (expr->kind == Ast_Ident) {
		Entity *e = entity_of_node(expr);
		if (e && e->kind == Entity_Procedure) {
			pir_ensure_proc_declared(g, e);
			pir_blob_write_reloc(g, blob, base_off, pir_entity_sym(g, e));
			return true;
		}
		if (e && e->kind == Entity_Nil) return true;
	}

	/* Constant expression with ExactValue (excluding Compound handled below) */
	if (tav.mode == Addressing_Constant && tav.value.kind != ExactValue_Invalid &&
	    tav.value.kind != ExactValue_Compound && tav.value.kind != ExactValue_Variant) {
		if (pir_serialize_exact_value(g, tav.value, target_type, blob, base_off)) {
			return true;
		}
	}

	/* Address of global variable or procedure: &global_var */
	if (expr->kind == Ast_UnaryExpr && expr->UnaryExpr.op.kind == Token_And) {
		Ast *inner = unparen_expr(expr->UnaryExpr.expr);
		if (inner->kind == Ast_Ident) {
			Entity *e = entity_of_node(inner);
			if (e && e->kind == Entity_Variable && (e->scope->flags & ScopeFlag_File)) {
				pir_ensure_global_declared(g, e);
				pir_blob_write_reloc(g, blob, base_off, pir_entity_sym(g, e));
				return true;
			}
		}
		return false;
	}

	/* Type cast / auto_cast around constant */
	if (expr->kind == Ast_TypeCast) {
		return pir_eval_const_blob(g, expr->TypeCast.expr, target_type, blob, base_off);
	}
	if (expr->kind == Ast_AutoCast) {
		return pir_eval_const_blob(g, expr->AutoCast.expr, target_type, blob, base_off);
	}

	/* Compound literals: structs, arrays, slices, bit_sets, bit_fields, matrices, vectors */
	if (expr->kind == Ast_CompoundLit) {
		auto &cl = expr->CompoundLit;
		if (cl.elems.count == 0) return true; /* Zero-initialized */

		if (bt->kind == Type_Struct) {
			wait_for_struct_fields(bt);
			(void)type_size_of(bt);
			bool has_named = (cl.elems[0]->kind == Ast_FieldValue);
			if (has_named) {
				for (Ast *el : cl.elems) {
					if (el->kind != Ast_FieldValue) return false;
					Ast *fn = el->FieldValue.field;
					if (fn->kind != Ast_Ident) return false;
					String fname = fn->Ident.token.string;
					isize fidx = -1;
					for (isize i = 0; i < bt->Struct.fields.count; i++) {
						if (bt->Struct.fields[i]->token.string == fname) {
							fidx = i;
							break;
						}
					}
					if (fidx < 0) return false;
					int64_t foff = bt->Struct.is_raw_union ? 0 : type_offset_of(bt, fidx);
					if (!pir_eval_const_blob(g, el->FieldValue.value, bt->Struct.fields[fidx]->type,
					                         blob, base_off + static_cast<size_t>(foff))) {
						return false;
					}
				}
				return true;
			} else {
				for (isize i = 0; i < cl.elems.count && i < bt->Struct.fields.count; i++) {
					int64_t foff = bt->Struct.is_raw_union ? 0 : type_offset_of(bt, i);
					if (!pir_eval_const_blob(g, cl.elems[i], bt->Struct.fields[i]->type,
					                         blob, base_off + static_cast<size_t>(foff))) {
						return false;
					}
				}
				return true;
			}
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
						if (!pir_exact_value_to_i64(type_and_value_of_expr(kf->BinaryExpr.left).value, &lo)) return false;
						if (!pir_exact_value_to_i64(type_and_value_of_expr(kf->BinaryExpr.right).value, &hi)) return false;
						if (kf->BinaryExpr.op.kind == Token_RangeHalf) hi -= 1;
						for (int64_t k = lo; k <= hi; k++) {
							int64_t slot = k - min_idx;
							if (slot >= 0 && slot < count) {
								if (!pir_eval_const_blob(g, el->FieldValue.value, et, blob, base_off + static_cast<size_t>(slot * esz))) return false;
							}
						}
						idx = (hi - min_idx) + 1;
					} else {
						int64_t k = 0;
						if (!pir_exact_value_to_i64(type_and_value_of_expr(kf).value, &k)) return false;
						int64_t slot = k - min_idx;
						if (slot >= 0 && slot < count) {
							if (!pir_eval_const_blob(g, el->FieldValue.value, et, blob, base_off + static_cast<size_t>(slot * esz))) return false;
						}
						idx = slot + 1;
					}
				} else {
					if (idx < count) {
						if (!pir_eval_const_blob(g, el, et, blob, base_off + static_cast<size_t>(idx * esz))) return false;
					}
					idx++;
				}
			}
			return true;
		}

		if (bt->kind == Type_Slice) {
			/* Static slice literal -> anonymous backing global array + { ptr, len } */
			Type *et = bt->Slice.elem;
			int64_t esz = pir_type_size(et);
			int64_t eal = pir_type_align(et);
			int64_t count = cl.max_count > 0 ? cl.max_count : cl.elems.count;
			PirConstBlob arr_blob;
			arr_blob.bytes.resize(static_cast<size_t>(count * esz), 0);
			int64_t idx = 0;
			for (Ast *el : cl.elems) {
				if (el->kind == Ast_FieldValue) {
					int64_t k = 0;
					if (!pir_exact_value_to_i64(type_and_value_of_expr(el->FieldValue.field).value, &k)) return false;
					if (!pir_eval_const_blob(g, el->FieldValue.value, et, &arr_blob, static_cast<size_t>(k * esz))) return false;
					idx = k + 1;
				} else {
					if (!pir_eval_const_blob(g, el, et, &arr_blob, static_cast<size_t>(idx * esz))) return false;
					idx++;
				}
			}
			int id = g->next_anon_id++;
			char symbuf[64];
			std::snprintf(symbuf, sizeof(symbuf), "__oslice_data_%d", id);
			std::string arr_sym(symbuf);
			pir_emit_blob_decl(g, "", "global", arr_sym, eal, arr_blob);
			int64_t pb = g->cfg.target_info.ptr_bytes;
			pir_blob_write_reloc(g, blob, base_off, arr_sym);
			pir_blob_write_int(g, blob, base_off + static_cast<size_t>(pb), pb, static_cast<uint64_t>(count), false);
			return true;
		}

		if (bt->kind == Type_BitSet) {
			uint64_t lo = 0, hi = 0;
			for (Ast *el : cl.elems) {
				int64_t val = 0;
				if (!pir_exact_value_to_i64(type_and_value_of_expr(el).value, &val)) return false;
				int64_t bit = val - bt->BitSet.lower;
				if (bit >= 0 && bit < 64) lo |= (1ull << bit);
				else if (bit >= 64 && bit < 128) hi |= (1ull << (bit - 64));
			}
			if (sz == 16) pir_blob_write_i128(g, blob, base_off, lo, hi, false);
			else pir_blob_write_int(g, blob, base_off, sz, lo, false);
			return true;
		}

		return false;
	}

	/* Union implicit wrap of constant expression */
	if (bt->kind == Type_Union) {
		Type *et = type_of_expr(expr);
		if (et && !are_types_identical(base_type(et), bt)) {
			if (is_type_union_maybe_pointer(bt)) {
				return pir_eval_const_blob(g, expr, et, blob, base_off);
			}
			if (!pir_eval_const_blob(g, expr, et, blob, base_off)) return false;
			int64_t tag = pir_union_variant_index(bt, et);
			int64_t tag_sz = union_tag_size(bt);
			int64_t vbs = bt->Union.variant_block_size.load();
			int64_t tag_off = align_formula(vbs, tag_sz);
			pir_blob_write_int(g, blob, base_off + static_cast<size_t>(tag_off), tag_sz, static_cast<uint64_t>(tag), false);
			return true;
		}
	}

	return false;
}

static bool pir_can_static_init(PirGen *g, Ast *expr, Type *target_type) {
	if (!expr) return true;
	PirConstBlob tmp;
	size_t saved_anon = static_cast<size_t>(g->next_anon_id);
	size_t saved_data_len = g->data_buf.len;
	bool ok = pir_eval_const_blob(g, expr, target_type, &tmp, 0);
	if (!ok) {
		/* Roll back any speculatively emitted anon data */
		g->next_anon_id = static_cast<int>(saved_anon);
		g->data_buf.len = saved_data_len;
		if (g->data_buf.data) g->data_buf.data[saved_data_len] = '\0';
	}
	return ok;
}

/* =========================================================================
 * Runtime Type_Info & runtime.type_table emission
 * ========================================================================= */

static int64_t pir_struct_field_off(Type *st, const char *fname) {
	st = base_type(st);
	if (!st || st->kind != Type_Struct) return -1;
	wait_for_struct_fields(st);
	(void)type_size_of(st);
	for (isize i = 0; i < st->Struct.fields.count; i++) {
		if (st->Struct.fields[i]->token.string == make_string_c(fname)) {
			return type_offset_of(st, i);
		}
	}
	return -1;
}

static void pir_blob_write_odin_string(PirGen *g, PirConstBlob *b, size_t off, const char *s, size_t len) {
	int64_t pb = g->cfg.target_info.ptr_bytes;
	if (len > 0) {
		std::string sym = pir_intern_raw_str(g, reinterpret_cast<const uint8_t *>(s), len);
		pir_blob_write_reloc(g, b, off, sym);
	}
	pir_blob_write_int(g, b, off + static_cast<size_t>(pb), pb, static_cast<uint64_t>(len), false);
}

static void pir_blob_write_odin_slice(PirGen *g, PirConstBlob *b, size_t off, const std::string &arr_sym, int64_t count) {
	int64_t pb = g->cfg.target_info.ptr_bytes;
	if (count > 0 && !arr_sym.empty()) {
		pir_blob_write_reloc(g, b, off, arr_sym);
	}
	pir_blob_write_int(g, b, off + static_cast<size_t>(pb), pb, static_cast<uint64_t>(count), false);
}

static void pir_emit_type_info_tables(PirGen *g) {
	if (g->emitted_type_info_table) return;
	g->emitted_type_info_table = true;

	CheckerInfo *info = g->info;
	if (!t_type_info || !info) return;

	isize table_len = info->type_info_types_hash_map.count;
	if (table_len <= 0) return;

	g->type_info_count = table_len;
	g->type_info_data_sym = "__$type_info_data";

	int64_t pb = g->cfg.target_info.ptr_bytes;
	int64_t ti_sz = type_size_of(t_type_info);
	int64_t ti_al = pir_type_align(t_type_info);
	int64_t off_size    = pir_struct_field_off(t_type_info, "size");
	int64_t off_align   = pir_struct_field_off(t_type_info, "align");
	int64_t off_flags   = pir_struct_field_off(t_type_info, "flags");
	int64_t off_id      = pir_struct_field_off(t_type_info, "id");
	int64_t off_variant = pir_struct_field_off(t_type_info, "variant");

	Type *ti_var_union = base_type(t_type_info_variant);
	int64_t var_tag_sz = (ti_var_union && ti_var_union->kind == Type_Union) ? union_tag_size(ti_var_union) : 1;
	int64_t var_vbs    = (ti_var_union && ti_var_union->kind == Type_Union) ? ti_var_union->Union.variant_block_size.load() : 0;
	int64_t var_tag_off = (off_variant >= 0 && var_tag_sz > 0) ? (off_variant + align_formula(var_vbs, var_tag_sz)) : -1;

	/* Map from table index -> emitted @__oti_<idx> symbol */
	std::vector<std::string> entry_syms(static_cast<size_t>(table_len));
	for (isize idx = 0; idx < table_len; idx++) {
		Type *t = info->type_info_types_hash_map[idx].type;
		if (!t) continue;
		char sbuf[64];
		std::snprintf(sbuf, sizeof(sbuf), "__oti_%td", idx);
		entry_syms[static_cast<size_t>(idx)] = sbuf;
	}

	auto sym_of_type = [&](Type *t) -> std::string {
		if (!t) return "";
		t = default_type(t);
		isize ti = type_info_index(info, {t, type_hash_canonical_type(t)}, false);
		if (ti >= 0 && ti < table_len) return entry_syms[static_cast<size_t>(ti)];
		return "";
	};

	/* Emit each Type_Info struct */
	for (isize idx = 0; idx < table_len; idx++) {
		Type *t = info->type_info_types_hash_map[idx].type;
		if (!t) continue;

		PirConstBlob blob;
		blob.bytes.resize(static_cast<size_t>(ti_sz), 0);

		int64_t t_sz = type_size_of(t);
		int64_t t_al = pir_type_align(t);
		uint32_t t_flags = type_info_flags_of_type(t);
		uint64_t t_id = info->type_info_types_hash_map[idx].hash;
		if (t_id == 0) t_id = type_hash_canonical_type(t);

		if (off_size  >= 0) pir_blob_write_int(g, &blob, static_cast<size_t>(off_size),  pb, static_cast<uint64_t>(t_sz), false);
		if (off_align >= 0) pir_blob_write_int(g, &blob, static_cast<size_t>(off_align), pb, static_cast<uint64_t>(t_al), false);
		if (off_flags >= 0) pir_blob_write_int(g, &blob, static_cast<size_t>(off_flags), 4,  t_flags, false);
		if (off_id    >= 0) pir_blob_write_int(g, &blob, static_cast<size_t>(off_id),    pb, t_id, false);

		auto set_variant_tag = [&](Type *vt) {
			if (!vt || !ti_var_union || var_tag_off < 0) return;
			int64_t vtag = pir_union_variant_index(ti_var_union, vt);
			pir_blob_write_int(g, &blob, static_cast<size_t>(var_tag_off), var_tag_sz, static_cast<uint64_t>(vtag), false);
		};

		if (off_variant >= 0) {
			size_t vbase = static_cast<size_t>(off_variant);
			switch (t->kind) {
			case Type_Named: {
				set_variant_tag(t_type_info_named);
				int64_t o_name = pir_struct_field_off(t_type_info_named, "name");
				int64_t o_base = pir_struct_field_off(t_type_info_named, "base");
				if (o_name >= 0) {
					pir_blob_write_odin_string(g, &blob, vbase + static_cast<size_t>(o_name),
					                           reinterpret_cast<const char *>(t->Named.name.text),
					                           static_cast<size_t>(t->Named.name.len));
				}
				if (o_base >= 0) {
					std::string bsym = sym_of_type(t->Named.base);
					if (!bsym.empty()) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_base), bsym);
				}
				break;
			}
			case Type_Basic: {
				switch (t->Basic.kind) {
				case Basic_bool: case Basic_b8: case Basic_b16: case Basic_b32: case Basic_b64:
					set_variant_tag(t_type_info_boolean);
					break;
				case Basic_rune:
					set_variant_tag(t_type_info_rune);
					break;
				case Basic_any:
					set_variant_tag(t_type_info_any);
					break;
				case Basic_typeid:
					set_variant_tag(t_type_info_typeid);
					break;
				case Basic_rawptr:
					set_variant_tag(t_type_info_pointer);
					break;
				case Basic_string: case Basic_cstring: case Basic_string16: case Basic_cstring16: {
					set_variant_tag(t_type_info_string);
					int64_t o_cs = pir_struct_field_off(t_type_info_string, "is_cstring");
					if (o_cs >= 0 && (t->Basic.kind == Basic_cstring || t->Basic.kind == Basic_cstring16)) {
						pir_blob_write_u8(&blob, vbase + static_cast<size_t>(o_cs), 1);
					}
					break;
				}
				case Basic_f16: case Basic_f32: case Basic_f64:
				case Basic_f16le: case Basic_f32le: case Basic_f64le:
				case Basic_f16be: case Basic_f32be: case Basic_f64be: {
					set_variant_tag(t_type_info_float);
					int64_t o_end = pir_struct_field_off(t_type_info_float, "endianness");
					if (o_end >= 0) {
						uint8_t ev = (t->Basic.flags & BasicFlag_EndianLittle) ? 1 : ((t->Basic.flags & BasicFlag_EndianBig) ? 2 : 0);
						pir_blob_write_u8(&blob, vbase + static_cast<size_t>(o_end), ev);
					}
					break;
				}
				case Basic_complex32: case Basic_complex64: case Basic_complex128:
					set_variant_tag(t_type_info_complex);
					break;
				case Basic_quaternion64: case Basic_quaternion128: case Basic_quaternion256:
					set_variant_tag(t_type_info_quaternion);
					break;
				default:
					if (t->Basic.flags & BasicFlag_Integer) {
						set_variant_tag(t_type_info_integer);
						int64_t o_sgn = pir_struct_field_off(t_type_info_integer, "signed");
						int64_t o_end = pir_struct_field_off(t_type_info_integer, "endianness");
						if (o_sgn >= 0) {
							pir_blob_write_u8(&blob, vbase + static_cast<size_t>(o_sgn), (t->Basic.flags & BasicFlag_Unsigned) ? 0 : 1);
						}
						if (o_end >= 0) {
							uint8_t ev = (t->Basic.flags & BasicFlag_EndianLittle) ? 1 : ((t->Basic.flags & BasicFlag_EndianBig) ? 2 : 0);
							pir_blob_write_u8(&blob, vbase + static_cast<size_t>(o_end), ev);
						}
					}
					break;
				}
				break;
			}
			case Type_Pointer: {
				set_variant_tag(t_type_info_pointer);
				int64_t o_el = pir_struct_field_off(t_type_info_pointer, "elem");
				if (o_el >= 0) {
					std::string esym = sym_of_type(t->Pointer.elem);
					if (!esym.empty()) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_el), esym);
				}
				break;
			}
			case Type_MultiPointer: {
				set_variant_tag(t_type_info_multi_pointer);
				int64_t o_el = pir_struct_field_off(t_type_info_multi_pointer, "elem");
				if (o_el >= 0) {
					std::string esym = sym_of_type(t->MultiPointer.elem);
					if (!esym.empty()) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_el), esym);
				}
				break;
			}
			case Type_Slice: {
				set_variant_tag(t_type_info_slice);
				int64_t o_el = pir_struct_field_off(t_type_info_slice, "elem");
				int64_t o_es = pir_struct_field_off(t_type_info_slice, "elem_size");
				if (o_el >= 0) {
					std::string esym = sym_of_type(t->Slice.elem);
					if (!esym.empty()) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_el), esym);
				}
				if (o_es >= 0) pir_blob_write_int(g, &blob, vbase + static_cast<size_t>(o_es), pb, static_cast<uint64_t>(pir_type_size(t->Slice.elem)), false);
				break;
			}
			case Type_Array: {
				set_variant_tag(t_type_info_array);
				int64_t o_el = pir_struct_field_off(t_type_info_array, "elem");
				int64_t o_es = pir_struct_field_off(t_type_info_array, "elem_size");
				int64_t o_cnt = pir_struct_field_off(t_type_info_array, "count");
				if (o_el >= 0) {
					std::string esym = sym_of_type(t->Array.elem);
					if (!esym.empty()) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_el), esym);
				}
				if (o_es >= 0) pir_blob_write_int(g, &blob, vbase + static_cast<size_t>(o_es), pb, static_cast<uint64_t>(pir_type_size(t->Array.elem)), false);
				if (o_cnt >= 0) pir_blob_write_int(g, &blob, vbase + static_cast<size_t>(o_cnt), pb, static_cast<uint64_t>(t->Array.count), false);
				break;
			}
			case Type_DynamicArray: {
				set_variant_tag(t_type_info_dynamic_array);
				int64_t o_el = pir_struct_field_off(t_type_info_dynamic_array, "elem");
				int64_t o_es = pir_struct_field_off(t_type_info_dynamic_array, "elem_size");
				if (o_el >= 0) {
					std::string esym = sym_of_type(t->DynamicArray.elem);
					if (!esym.empty()) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_el), esym);
				}
				if (o_es >= 0) pir_blob_write_int(g, &blob, vbase + static_cast<size_t>(o_es), pb, static_cast<uint64_t>(pir_type_size(t->DynamicArray.elem)), false);
				break;
			}
			case Type_Enum: {
				set_variant_tag(t_type_info_enum);
				int64_t o_base = pir_struct_field_off(t_type_info_enum, "base");
				int64_t o_names = pir_struct_field_off(t_type_info_enum, "names");
				int64_t o_vals  = pir_struct_field_off(t_type_info_enum, "values");
				if (o_base >= 0) {
					std::string bsym = sym_of_type(t->Enum.base_type);
					if (!bsym.empty()) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_base), bsym);
				}
				isize fc = t->Enum.fields.count;
				if (fc > 0) {
					PirConstBlob names_blob, vals_blob;
					names_blob.bytes.resize(static_cast<size_t>(fc * pb * 2), 0);
					vals_blob.bytes.resize(static_cast<size_t>(fc * 8), 0);
					for (isize fi = 0; fi < fc; fi++) {
						Entity *fe = t->Enum.fields[fi];
						pir_blob_write_odin_string(g, &names_blob, static_cast<size_t>(fi * pb * 2),
						                           reinterpret_cast<const char *>(fe->token.string.text),
						                           static_cast<size_t>(fe->token.string.len));
						int64_t ev = 0;
						pir_exact_value_to_i64(fe->Constant.value, &ev);
						pir_blob_write_int(g, &vals_blob, static_cast<size_t>(fi * 8), 8, static_cast<uint64_t>(ev), false);
					}
					std::string nsym = "__oti_en_" + std::to_string(idx);
					std::string vsym = "__oti_ev_" + std::to_string(idx);
					pir_emit_blob_decl(g, "", "data", nsym, pb, names_blob);
					pir_emit_blob_decl(g, "", "data", vsym, 8, vals_blob);
					if (o_names >= 0) pir_blob_write_odin_slice(g, &blob, vbase + static_cast<size_t>(o_names), nsym, fc);
					if (o_vals >= 0)  pir_blob_write_odin_slice(g, &blob, vbase + static_cast<size_t>(o_vals),  vsym, fc);
				}
				break;
			}
			case Type_Struct: {
				set_variant_tag(t_type_info_struct);
				wait_for_struct_fields(t);
				(void)type_size_of(t);
				isize fc = t->Struct.fields.count;
				int64_t o_types = pir_struct_field_off(t_type_info_struct, "types");
				int64_t o_names = pir_struct_field_off(t_type_info_struct, "names");
				int64_t o_offs  = pir_struct_field_off(t_type_info_struct, "offsets");
				int64_t o_tags  = pir_struct_field_off(t_type_info_struct, "tags");
				int64_t o_fcnt  = pir_struct_field_off(t_type_info_struct, "field_count");
				if (o_fcnt >= 0) pir_blob_write_int(g, &blob, vbase + static_cast<size_t>(o_fcnt), 4, static_cast<uint64_t>(fc), false);
				if (fc > 0) {
					PirConstBlob tb, nb, ob, tagb;
					tb.bytes.resize(static_cast<size_t>(fc * pb), 0);
					nb.bytes.resize(static_cast<size_t>(fc * pb * 2), 0);
					ob.bytes.resize(static_cast<size_t>(fc * pb), 0);
					tagb.bytes.resize(static_cast<size_t>(fc * pb * 2), 0);
					for (isize fi = 0; fi < fc; fi++) {
						Entity *fe = t->Struct.fields[fi];
						std::string fsym = sym_of_type(fe->type);
						if (!fsym.empty()) pir_blob_write_reloc(g, &tb, static_cast<size_t>(fi * pb), fsym);
						pir_blob_write_odin_string(g, &nb, static_cast<size_t>(fi * pb * 2),
						                           reinterpret_cast<const char *>(fe->token.string.text),
						                           static_cast<size_t>(fe->token.string.len));
						int64_t foff = t->Struct.is_raw_union ? 0 : type_offset_of(t, fi);
						pir_blob_write_int(g, &ob, static_cast<size_t>(fi * pb), pb, static_cast<uint64_t>(foff), false);
						if (t->Struct.tags && t->Struct.tags[fi].len > 0) {
							pir_blob_write_odin_string(g, &tagb, static_cast<size_t>(fi * pb * 2),
							                           reinterpret_cast<const char *>(t->Struct.tags[fi].text),
							                           static_cast<size_t>(t->Struct.tags[fi].len));
						}
					}
					std::string tsym = "__oti_st_" + std::to_string(idx);
					std::string nsym = "__oti_sn_" + std::to_string(idx);
					std::string osym = "__oti_so_" + std::to_string(idx);
					std::string gsym = "__oti_sg_" + std::to_string(idx);
					pir_emit_blob_decl(g, "", "data", tsym, pb, tb);
					pir_emit_blob_decl(g, "", "data", nsym, pb, nb);
					pir_emit_blob_decl(g, "", "data", osym, pb, ob);
					pir_emit_blob_decl(g, "", "data", gsym, pb, tagb);
					if (o_types >= 0) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_types), tsym);
					if (o_names >= 0) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_names), nsym);
					if (o_offs  >= 0) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_offs),  osym);
					if (o_tags  >= 0) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_tags),  gsym);
				}
				break;
			}
			case Type_Union: {
				set_variant_tag(t_type_info_union);
				wait_for_union_variants(t);
				isize vc = t->Union.variants.count;
				int64_t o_vars = pir_struct_field_off(t_type_info_union, "variants");
				int64_t o_toff = pir_struct_field_off(t_type_info_union, "tag_offset");
				int64_t o_ttyp = pir_struct_field_off(t_type_info_union, "tag_type");
				int64_t o_nonil = pir_struct_field_off(t_type_info_union, "no_nil");
				if (vc > 0) {
					PirConstBlob vb;
					vb.bytes.resize(static_cast<size_t>(vc * pb), 0);
					for (isize vi = 0; vi < vc; vi++) {
						std::string vsym = sym_of_type(t->Union.variants[vi]);
						if (!vsym.empty()) pir_blob_write_reloc(g, &vb, static_cast<size_t>(vi * pb), vsym);
					}
					std::string vsym = "__oti_uv_" + std::to_string(idx);
					pir_emit_blob_decl(g, "", "data", vsym, pb, vb);
					if (o_vars >= 0) pir_blob_write_odin_slice(g, &blob, vbase + static_cast<size_t>(o_vars), vsym, vc);
				}
				int64_t tsz = union_tag_size(t);
				int64_t toff = tsz > 0 ? align_formula(t->Union.variant_block_size.load(), tsz) : 0;
				if (o_toff >= 0) pir_blob_write_int(g, &blob, vbase + static_cast<size_t>(o_toff), pb, static_cast<uint64_t>(toff), false);
				if (o_ttyp >= 0 && tsz > 0) {
					std::string ttsym = sym_of_type(union_tag_type(t));
					if (!ttsym.empty()) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_ttyp), ttsym);
				}
				if (o_nonil >= 0 && t->Union.kind == UnionType_no_nil) {
					pir_blob_write_u8(&blob, vbase + static_cast<size_t>(o_nonil), 1);
				}
				break;
			}
			case Type_BitSet: {
				set_variant_tag(t_type_info_bit_set);
				int64_t o_el = pir_struct_field_off(t_type_info_bit_set, "elem");
				int64_t o_un = pir_struct_field_off(t_type_info_bit_set, "underlying");
				int64_t o_lo = pir_struct_field_off(t_type_info_bit_set, "lower");
				int64_t o_hi = pir_struct_field_off(t_type_info_bit_set, "upper");
				if (o_el >= 0) {
					std::string esym = sym_of_type(t->BitSet.elem);
					if (!esym.empty()) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_el), esym);
				}
				if (o_un >= 0 && t->BitSet.underlying) {
					std::string usym = sym_of_type(t->BitSet.underlying);
					if (!usym.empty()) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_un), usym);
				}
				if (o_lo >= 0) pir_blob_write_int(g, &blob, vbase + static_cast<size_t>(o_lo), 8, static_cast<uint64_t>(t->BitSet.lower), false);
				if (o_hi >= 0) pir_blob_write_int(g, &blob, vbase + static_cast<size_t>(o_hi), 8, static_cast<uint64_t>(t->BitSet.upper), false);
				break;
			}
			case Type_Map: {
				set_variant_tag(t_type_info_map);
				int64_t o_k = pir_struct_field_off(t_type_info_map, "key");
				int64_t o_v = pir_struct_field_off(t_type_info_map, "value");
				if (o_k >= 0) {
					std::string ksym = sym_of_type(t->Map.key);
					if (!ksym.empty()) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_k), ksym);
				}
				if (o_v >= 0) {
					std::string vsym = sym_of_type(t->Map.value);
					if (!vsym.empty()) pir_blob_write_reloc(g, &blob, vbase + static_cast<size_t>(o_v), vsym);
				}
				break;
			}
			case Type_Proc:
				set_variant_tag(t_type_info_procedure);
				break;
			default:
				break;
			}
		}

		pir_emit_blob_decl(g, "", "data", entry_syms[static_cast<size_t>(idx)], ti_al, blob);
	}

	/* Emit the pointer table __$type_info_data */
	PirConstBlob tbl;
	tbl.bytes.resize(static_cast<size_t>(table_len * pb), 0);
	for (isize idx = 0; idx < table_len; idx++) {
		if (!entry_syms[static_cast<size_t>(idx)].empty()) {
			pir_blob_write_reloc(g, &tbl, static_cast<size_t>(idx * pb), entry_syms[static_cast<size_t>(idx)]);
		}
	}
	pir_emit_blob_decl(g, "", "data", g->type_info_data_sym, pb, tbl);
}
