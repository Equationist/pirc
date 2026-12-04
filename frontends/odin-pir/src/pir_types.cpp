/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 *
 * Odin Type* -> PIR v1.0.0 scalar / aggregate / layout / signature lowering.
 */

#include "pir_internal.hpp"

static Type *pir_strip_named(Type *t) {
	if (!t) return nullptr;
	return base_type(t);
}

static int64_t pir_type_size(Type *t) {
	if (!t || !is_type_typed(t)) return 0;
	return type_size_of(t);
}

static int64_t pir_type_align(Type *t) {
	if (!t || !is_type_typed(t)) return 1;
	int64_t a = type_align_of(t);
	return a > 0 ? a : 1;
}

static bool pir_type_is_zero_sized(Type *t) {
	if (!t || !is_type_typed(t)) return true;
	return type_size_of(t) == 0;
}

static const char *pir_int_type_for_size(int64_t sz) {
	switch (sz) {
	case 1:  return "i8";
	case 2:  return "i16";
	case 4:  return "i32";
	case 8:  return "i64";
	case 16: return "i128";
	default: return "i64";
	}
}

static const char *pir_ptr_int_type(PirGen *g) {
	return pir_int_type_for_size(g->cfg.target_info.ptr_bytes);
}

static bool pir_type_is_bool(Type *t) {
	t = base_type(t);
	if (!t || t->kind != Type_Basic) return false;
	return (t->Basic.flags & BasicFlag_Boolean) != 0;
}

static bool pir_type_is_float(Type *t) {
	t = base_type(t);
	if (!t || t->kind != Type_Basic) return false;
	return (t->Basic.flags & BasicFlag_Float) != 0;
}

static bool pir_type_is_endian_swapped(PirGen *g, Type *t) {
	t = base_type(t);
	if (!t || t->kind != Type_Basic) return false;
	if (t->Basic.flags & BasicFlag_EndianLittle) return g->cfg.target_info.is_big_endian;
	if (t->Basic.flags & BasicFlag_EndianBig)    return !g->cfg.target_info.is_big_endian;
	return false;
}

static bool pir_type_is_unsigned_int(Type *t) {
	t = core_type(t);
	if (!t) return false;
	if (t->kind == Type_BitSet) return true;
	if (t->kind == Type_Basic) {
		if (t->Basic.kind == Basic_typeid) return true;
		if (t->Basic.flags & BasicFlag_Boolean) return true;
		return (t->Basic.flags & BasicFlag_Unsigned) != 0;
	}
	return false;
}

static bool pir_type_is_signed_int(Type *t) {
	t = core_type(t);
	if (!t) return false;
	if (t->kind == Type_Basic) {
		if (t->Basic.kind == Basic_rune) return true;
		if ((t->Basic.flags & BasicFlag_Integer) && !(t->Basic.flags & BasicFlag_Unsigned)) {
			return true;
		}
	}
	return false;
}

static bool pir_type_is_scalar_ssa(Type *t) {
	if (!t) return false;
	t = base_type(t);
	if (!t) return false;
	if (pir_type_is_zero_sized(t)) return false;

	switch (t->kind) {
	case Type_Basic:
		switch (t->Basic.kind) {
		case Basic_string:
		case Basic_string16:
		case Basic_any:
		case Basic_complex32:
		case Basic_complex64:
		case Basic_complex128:
		case Basic_quaternion64:
		case Basic_quaternion128:
		case Basic_quaternion256:
		case Basic_Invalid:
		case Basic_UntypedNil:
		case Basic_UntypedUninit:
			return false;
		default:
			return true;
		}
	case Type_Pointer:
	case Type_MultiPointer:
	case Type_Proc:
	case Type_Enum:
		return true;
	case Type_BitSet: {
		int64_t sz = type_size_of(t);
		return sz == 1 || sz == 2 || sz == 4 || sz == 8 || sz == 16;
	}
	case Type_BitField:
		return pir_type_is_scalar_ssa(t->BitField.backing_type);
	case Type_Union:
		return is_type_union_maybe_pointer_original_alignment(t);
	default:
		return false;
	}
}

static bool pir_type_is_aggregate(Type *t) {
	if (!t) return false;
	if (pir_type_is_zero_sized(t)) return false;
	return !pir_type_is_scalar_ssa(t);
}

static const char *pir_scalar_type_name(PirGen *g, Type *t) {
	t = base_type(t);
	if (!t) return "i64";

	switch (t->kind) {
	case Type_Pointer:
	case Type_MultiPointer:
	case Type_Proc:
		return "ptr";
	case Type_Union:
		if (is_type_union_maybe_pointer_original_alignment(t)) {
			return pir_scalar_type_name(g, t->Union.variants[0]);
		}
		return "ptr";
	case Type_Enum:
		return pir_scalar_type_name(g, t->Enum.base_type);
	case Type_BitSet:
		return pir_int_type_for_size(type_size_of(t));
	case Type_BitField:
		return pir_scalar_type_name(g, t->BitField.backing_type);
	case Type_Basic:
		switch (t->Basic.kind) {
		case Basic_llvm_bool:
		case Basic_bool:
		case Basic_b8:
		case Basic_i8:
		case Basic_u8:
		case Basic_UntypedBool:
			return "i8";
		case Basic_b16:
		case Basic_i16:
		case Basic_u16:
		case Basic_i16le:
		case Basic_u16le:
		case Basic_i16be:
		case Basic_u16be:
			return "i16";
		case Basic_b32:
		case Basic_i32:
		case Basic_u32:
		case Basic_i32le:
		case Basic_u32le:
		case Basic_i32be:
		case Basic_u32be:
		case Basic_rune:
		case Basic_UntypedRune:
			return "i32";
		case Basic_b64:
		case Basic_i64:
		case Basic_u64:
		case Basic_i64le:
		case Basic_u64le:
		case Basic_i64be:
		case Basic_u64be:
		case Basic_UntypedInteger:
			return "i64";
		case Basic_i128:
		case Basic_u128:
		case Basic_i128le:
		case Basic_u128le:
		case Basic_i128be:
		case Basic_u128be:
			return "i128";
		case Basic_int:
		case Basic_uint:
		case Basic_uintptr:
		case Basic_typeid:
			return pir_int_type_for_size(type_size_of(t));
		case Basic_rawptr:
		case Basic_cstring:
		case Basic_cstring16:
			return "ptr";
		case Basic_f16:
		case Basic_f16le:
		case Basic_f16be:
			return "f16";
		case Basic_f32:
		case Basic_f32le:
		case Basic_f32be:
			return "f32";
		case Basic_f64:
		case Basic_f64le:
		case Basic_f64be:
		case Basic_UntypedFloat:
			return "f64";
		default:
			return "i64";
		}
	default:
		return "ptr";
	}
}

/* Helper to format either a scalar type name or @agg_type_sym */
static std::string pir_type_ref(PirGen *g, Type *t) {
	if (pir_type_is_scalar_ssa(t)) {
		return std::string(pir_scalar_type_name(g, t));
	}
	return "@" + pir_emit_agg_type(g, t);
}

static std::string pir_emit_agg_type(PirGen *g, Type *orig_t) {
	Type *t = base_type(orig_t);
	if (!t) t = orig_t;

	auto it = g->type_sym_cache.find(t);
	if (it != g->type_sym_cache.end()) {
		return it->second;
	}

	int id = g->next_type_id++;
	char namebuf[64];
	std::snprintf(namebuf, sizeof(namebuf), "__ot_%d", id);
	std::string sym(namebuf);
	/* Insert early to handle recursive pointer/struct references cleanly */
	g->type_sym_cache[t] = sym;

	int64_t sz = type_size_of(t);
	int64_t al = pir_type_align(t);

	if (sz == 0) {
		pir_buf_printf(&g->type_buf, "type @%s = layout(size 0, align %" PRId64 ") {}\n", sym.c_str(), al);
		return sym;
	}

	PirBuf body;
	pir_buf_init(&body);

	switch (t->kind) {
	case Type_Basic:
		switch (t->Basic.kind) {
		case Basic_string:
		case Basic_string16: {
			const char *it_s = pir_ptr_int_type(g);
			int64_t pb = g->cfg.target_info.ptr_bytes;
			pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { @0: ptr, @%" PRId64 ": %s }\n",
			               sym.c_str(), sz, al, pb, it_s);
			break;
		}
		case Basic_any: {
			const char *it_s = pir_ptr_int_type(g);
			int64_t pb = g->cfg.target_info.ptr_bytes;
			pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { @0: ptr, @%" PRId64 ": %s }\n",
			               sym.c_str(), sz, al, pb, it_s);
			break;
		}
		case Basic_complex32:
			pir_buf_printf(&body, "type @%s = layout(size 4, align 2) { @0: f16, @2: f16 }\n", sym.c_str());
			break;
		case Basic_complex64:
			pir_buf_printf(&body, "type @%s = layout(size 8, align 4) { @0: f32, @4: f32 }\n", sym.c_str());
			break;
		case Basic_complex128:
			pir_buf_printf(&body, "type @%s = layout(size 16, align 8) { @0: f64, @8: f64 }\n", sym.c_str());
			break;
		case Basic_quaternion64:
			pir_buf_printf(&body, "type @%s = layout(size 8, align 2) { @0: f16, @2: f16, @4: f16, @6: f16 }\n", sym.c_str());
			break;
		case Basic_quaternion128:
			pir_buf_printf(&body, "type @%s = layout(size 16, align 4) { @0: f32, @4: f32, @8: f32, @12: f32 }\n", sym.c_str());
			break;
		case Basic_quaternion256:
			pir_buf_printf(&body, "type @%s = layout(size 32, align 8) { @0: f64, @8: f64, @16: f64, @24: f64 }\n", sym.c_str());
			break;
		default:
			pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { @0: [%" PRId64 " x i8] }\n",
			               sym.c_str(), sz, al, sz);
			break;
		}
		break;

	case Type_Array: {
		if (pir_type_is_zero_sized(t->Array.elem) || t->Array.count == 0) {
			pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") {}\n", sym.c_str(), sz, al);
		} else {
			std::string elem_ref = pir_type_ref(g, t->Array.elem);
			pir_buf_printf(&body, "type @%s = [%" PRId64 " x %s]\n", sym.c_str(), t->Array.count, elem_ref.c_str());
		}
		break;
	}

	case Type_EnumeratedArray: {
		if (pir_type_is_zero_sized(t->EnumeratedArray.elem) || t->EnumeratedArray.count == 0) {
			pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") {}\n", sym.c_str(), sz, al);
		} else {
			std::string elem_ref = pir_type_ref(g, t->EnumeratedArray.elem);
			pir_buf_printf(&body, "type @%s = [%" PRId64 " x %s]\n", sym.c_str(), t->EnumeratedArray.count, elem_ref.c_str());
		}
		break;
	}

	case Type_SimdVector: {
		std::string elem_ref = pir_type_ref(g, t->SimdVector.elem);
		pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { @0: [%" PRId64 " x %s] }\n",
		               sym.c_str(), sz, al, t->SimdVector.count, elem_ref.c_str());
		break;
	}

	case Type_Matrix: {
		std::string elem_ref = pir_type_ref(g, t->Matrix.elem);
		int64_t elem_sz = pir_type_size(t->Matrix.elem);
		int64_t total_elems = elem_sz > 0 ? (sz / elem_sz) : 0;
		pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { @0: [%" PRId64 " x %s] }\n",
		               sym.c_str(), sz, al, total_elems, elem_ref.c_str());
		break;
	}

	case Type_Slice: {
		const char *it_s = pir_ptr_int_type(g);
		int64_t pb = g->cfg.target_info.ptr_bytes;
		pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { @0: ptr, @%" PRId64 ": %s }\n",
		               sym.c_str(), sz, al, pb, it_s);
		break;
	}

	case Type_DynamicArray: {
		const char *it_s = pir_ptr_int_type(g);
		int64_t pb = g->cfg.target_info.ptr_bytes;
		/* { data: ptr, len: int, cap: int, allocator: { proc: ptr, data: ptr } } */
		pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { @0: ptr, @%" PRId64 ": %s, @%" PRId64 ": %s, @%" PRId64 ": ptr, @%" PRId64 ": ptr }\n",
		               sym.c_str(), sz, al, pb, it_s, pb * 2, it_s, pb * 3, pb * 4);
		break;
	}

	case Type_FixedCapacityDynamicArray: {
		int64_t arr_sz = pir_type_size(t->FixedCapacityDynamicArray.elem) * t->FixedCapacityDynamicArray.capacity;
		int64_t len_off = type_offset_of(t, 1);
		const char *it_s = pir_ptr_int_type(g);
		pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { ", sym.c_str(), sz, al);
		bool first = true;
		if (arr_sz > 0) {
			std::string elem_ref = pir_type_ref(g, t->FixedCapacityDynamicArray.elem);
			pir_buf_printf(&body, "@0: [%" PRId64 " x %s]", t->FixedCapacityDynamicArray.capacity, elem_ref.c_str());
			first = false;
		}
		if (!first) pir_buf_puts(&body, ", ");
		pir_buf_printf(&body, "@%" PRId64 ": %s }\n", len_off, it_s);
		break;
	}

	case Type_Map: {
		const char *it_s = pir_ptr_int_type(g);
		int64_t pb = g->cfg.target_info.ptr_bytes;
		/* Raw_Map: { data: uintptr, len: uintptr, allocator: { proc: ptr, data: ptr } } */
		pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { @0: %s, @%" PRId64 ": %s, @%" PRId64 ": ptr, @%" PRId64 ": ptr }\n",
		               sym.c_str(), sz, al, it_s, pb, it_s, pb * 2, pb * 3);
		break;
	}

	case Type_Struct: {
		wait_for_struct_fields(t);
		if (t->Struct.is_raw_union) {
			pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { ", sym.c_str(), sz, al);
			bool first = true;
			for (isize i = 0; i < t->Struct.fields.count; i++) {
				Type *ft = t->Struct.fields[i]->type;
				if (pir_type_is_zero_sized(ft)) continue;
				std::string fref = pir_type_ref(g, ft);
				if (!first) pir_buf_puts(&body, ", ");
				pir_buf_printf(&body, "@0: %s", fref.c_str());
				first = false;
			}
			pir_buf_puts(&body, " }\n");
		} else {
			/* Ensure offsets are computed */
			(void)type_size_of(t);
			pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { ", sym.c_str(), sz, al);
			bool first = true;
			for (isize i = 0; i < t->Struct.fields.count; i++) {
				Type *ft = t->Struct.fields[i]->type;
				if (pir_type_is_zero_sized(ft)) continue;
				int64_t foff = type_offset_of(t, i);
				std::string fref = pir_type_ref(g, ft);
				if (!first) pir_buf_puts(&body, ", ");
				pir_buf_printf(&body, "@%" PRId64 ": %s", foff, fref.c_str());
				first = false;
			}
			pir_buf_puts(&body, " }\n");
		}
		break;
	}

	case Type_Union: {
		wait_for_union_variants(t);
		(void)type_size_of(t);
		int64_t tag_sz = union_tag_size(t);
		int64_t vbs = t->Union.variant_block_size.load();
		int64_t tag_off = tag_sz > 0 ? align_formula(vbs, tag_sz) : 0;
		pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { ", sym.c_str(), sz, al);
		bool first = true;
		if (vbs > 0) {
			pir_buf_printf(&body, "@0: [%" PRId64 " x i8]", vbs);
			first = false;
		}
		if (tag_sz > 0 && tag_off + tag_sz <= sz) {
			if (!first) pir_buf_puts(&body, ", ");
			pir_buf_printf(&body, "@%" PRId64 ": %s", tag_off, pir_int_type_for_size(tag_sz));
		}
		pir_buf_puts(&body, " }\n");
		break;
	}

	case Type_Tuple: {
		(void)type_size_of(t);
		pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { ", sym.c_str(), sz, al);
		bool first = true;
		for (isize i = 0; i < t->Tuple.variables.count; i++) {
			Type *ft = t->Tuple.variables[i]->type;
			if (pir_type_is_zero_sized(ft)) continue;
			int64_t foff = type_offset_of(t, i);
			std::string fref = pir_type_ref(g, ft);
			if (!first) pir_buf_puts(&body, ", ");
			pir_buf_printf(&body, "@%" PRId64 ": %s", foff, fref.c_str());
			first = false;
		}
		pir_buf_puts(&body, " }\n");
		break;
	}

	case Type_BitSet: {
		pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { @0: [%" PRId64 " x i8] }\n",
		               sym.c_str(), sz, al, sz);
		break;
	}

	case Type_BitField: {
		std::string bref = pir_type_ref(g, t->BitField.backing_type);
		pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { @0: %s }\n",
		               sym.c_str(), sz, al, bref.c_str());
		break;
	}

	default:
		pir_buf_printf(&body, "type @%s = layout(size %" PRId64 ", align %" PRId64 ") { @0: [%" PRId64 " x i8] }\n",
		               sym.c_str(), sz, al, sz);
		break;
	}

	pir_buf_putn(&g->type_buf, body.data, body.len);
	pir_buf_free(&body);
	return sym;
}

static std::string pir_emit_tuple_type(PirGen *g, Type *tuple_t) {
	return pir_emit_agg_type(g, tuple_t);
}

static int64_t pir_union_variant_index(Type *u, Type *v) {
	u = base_type(u);
	if (!u || u->kind != Type_Union || !v) return -1;
	wait_for_union_variants(u);
	int64_t off = (u->Union.kind == UnionType_no_nil) ? 0 : 1;
	for (isize i = 0; i < u->Union.variants.count; i++) {
		if (are_types_identical(u->Union.variants[i], v)) {
			return static_cast<int64_t>(i) + off;
		}
	}
	for (isize i = 0; i < u->Union.variants.count; i++) {
		if (are_types_identical(base_type(u->Union.variants[i]), base_type(v))) {
			return static_cast<int64_t>(i) + off;
		}
	}
	return -1;
}

static bool pir_proc_uses_context(Type *proc_t) {
	proc_t = base_type(proc_t);
	if (!proc_t || proc_t->kind != Type_Proc) return false;
	return proc_t->Proc.calling_convention == ProcCC_Odin;
}

static bool pir_proc_is_c_abi(Type *proc_t) {
	proc_t = base_type(proc_t);
	if (!proc_t || proc_t->kind != Type_Proc) return true;
	switch (proc_t->Proc.calling_convention) {
	case ProcCC_CDecl:
	case ProcCC_StdCall:
	case ProcCC_FastCall:
	case ProcCC_Win64:
	case ProcCC_SysV:
	case ProcCC_VectorCall:
		return true;
	default:
		return false;
	}
}

/* Format a PIR parameter type string for one Odin parameter entity */
static std::string pir_param_type_str(PirGen *g, Entity *param, bool is_c_abi) {
	Type *pt = param->type;
	if (param->flags & (EntityFlag_ByPtr | EntityFlag_ImplicitReference)) {
		return "ptr";
	}
	if (pir_type_is_zero_sized(pt)) {
		return ""; /* Omitted from ABI */
	}
	if (pir_type_is_scalar_ssa(pt)) {
		std::string s = pir_scalar_type_name(g, pt);
		if (is_c_abi && (s == "i8" || s == "i16")) {
			if (pir_type_is_signed_int(pt)) s += " signext";
			else s += " zeroext";
		}
		return s;
	}
	std::string agg = pir_emit_agg_type(g, pt);
	return "byval(@" + agg + ")";
}

/* Build canonical PIR signature body string "(...) -> R cc \"c\"" and cache as @__osig_N */
static std::string pir_build_sig_text(PirGen *g, Type *proc_t, bool *out_retbuf, bool *out_sret) {
	proc_t = base_type(proc_t);
	GB_ASSERT(proc_t && proc_t->kind == Type_Proc);
	bool is_c = pir_proc_is_c_abi(proc_t);
	bool uses_ctx = pir_proc_uses_context(proc_t);

	bool ret_is_retbuf = false;
	bool ret_is_sret   = false;
	std::string ret_str = "void";

	/* Determine return mechanism */
	int non_zero_results = 0;
	Type *single_res_type = nullptr;
	if (proc_t->Proc.results) {
		for (Entity *re : proc_t->Proc.results->Tuple.variables) {
			if (!pir_type_is_zero_sized(re->type)) {
				non_zero_results++;
				single_res_type = re->type;
			}
		}
	}

	if (proc_t->Proc.result_count == 0 || non_zero_results == 0) {
		ret_str = "void";
	} else if (proc_t->Proc.result_count == 1) {
		Type *rt = proc_t->Proc.results->Tuple.variables[0]->type;
		if (pir_type_is_zero_sized(rt)) {
			ret_str = "void";
		} else if (pir_type_is_scalar_ssa(rt)) {
			ret_str = pir_scalar_type_name(g, rt);
			if (is_c && (ret_str == "i8" || ret_str == "i16")) {
				if (pir_type_is_signed_int(rt)) ret_str += " signext";
				else ret_str += " zeroext";
			}
		} else {
			ret_is_retbuf = true;
			ret_str = "void";
		}
	} else {
		/* Multi-return: pass hidden pointer to tuple layout as first parameter */
		ret_is_sret = true;
		ret_str = "void";
	}

	if (out_retbuf) *out_retbuf = ret_is_retbuf;
	if (out_sret)   *out_sret   = ret_is_sret;

	std::string sig = "(";
	bool first = true;
	auto add_p = [&](const std::string &p) {
		if (p.empty()) return;
		if (!first) sig += ", ";
		sig += p;
		first = false;
	};

	if (ret_is_retbuf) {
		Type *rt = proc_t->Proc.results->Tuple.variables[0]->type;
		add_p("retbuf(@" + pir_emit_agg_type(g, rt) + ")");
	} else if (ret_is_sret) {
		add_p("ptr");
	}

	if (proc_t->Proc.params) {
		for (isize i = 0; i < proc_t->Proc.params->Tuple.variables.count; i++) {
			Entity *pe = proc_t->Proc.params->Tuple.variables[i];
			if (pe->kind != Entity_Variable) continue;
			if (pe->flags & EntityFlag_CVarArg) {
				add_p("...");
				break;
			}
			add_p(pir_param_type_str(g, pe, is_c));
		}
	}

	if (uses_ctx) {
		add_p("ptr");
	}

	sig += ") -> " + ret_str + " cc \"c\"";
	return sig;
}

static std::string pir_emit_proc_sig(PirGen *g, Type *proc_t, bool *out_retbuf, bool *out_sret) {
	std::string text = pir_build_sig_text(g, proc_t, out_retbuf, out_sret);
	auto it = g->sig_cache.find(text);
	if (it != g->sig_cache.end()) {
		return it->second;
	}
	int id = g->next_sig_id++;
	char namebuf[64];
	std::snprintf(namebuf, sizeof(namebuf), "__osig_%d", id);
	std::string sym(namebuf);
	g->sig_cache[text] = sym;
	pir_buf_printf(&g->sig_buf, "sig @%s = %s\n", sym.c_str(), text.c_str());
	return sym;
}
