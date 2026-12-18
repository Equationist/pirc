/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "pir_internal.h"

Decl *pir_decl_unwrap(Decl *decl)
{
	while (decl)
	{
		if (decl->decl_kind == DECL_ALIAS)
		{
			decl = decl->define_decl.alias;
			continue;
		}
		if (decl->decl_kind == DECL_VAR && decl->var.kind == VARDECL_UNWRAPPED && decl->var.alias)
		{
			decl = decl->var.alias;
			continue;
		}
		if (decl->replacement)
		{
			decl = decl->replacement;
			continue;
		}
		break;
	}
	return decl;
}

bool pir_valid_type(Type *t)
{
	return t != NULL && (uintptr_t)t > 0x1000 && t != poisoned_type && t->type_kind < TYPE_LAST;
}

Type *pir_unwrap_alias(Type *t)
{
	int guard = 0;
	while (pir_valid_type(t) && t->type_kind == TYPE_ALIAS && t->canonical && t->canonical != t && ++guard < 32)
	{
		t = t->canonical;
	}
	return t;
}

Type *pir_lower_type(Type *t)
{
	int guard = 0;
	while (pir_valid_type(t) && ++guard < 64)
	{
		if (t->canonical && pir_valid_type(t->canonical))
		{
			t = t->canonical;
		}
		switch (t->type_kind)
		{
			case TYPE_ALIAS:
				if (t->canonical && t->canonical != t)
				{
					t = t->canonical;
					continue;
				}
				return type_void;
			case TYPE_OPTIONAL:
				if (!t->optional || t->optional->type_kind == TYPE_VOID || t->optional->type_kind == TYPE_WILDCARD)
				{
					return type_fault;
				}
				t = t->optional;
				continue;
			case TYPE_TYPEDEF:
				if (t->decl && t->decl->distinct && pir_valid_type(t->decl->distinct->type))
				{
					t = t->decl->distinct->type;
					continue;
				}
				return type_void;
			case TYPE_CONSTSET:
			case TYPE_ENUM:
				if (t->decl)
				{
					Type *inner = enum_inner_type(t);
					if (pir_valid_type(inner))
					{
						t = inner;
						continue;
					}
				}
				return type_int;
			case TYPE_BITSTRUCT:
				if (t->decl && t->decl->strukt.container_type && pir_valid_type(t->decl->strukt.container_type->type))
				{
					t = t->decl->strukt.container_type->type;
					continue;
				}
				return type_uint;
			case TYPE_INTERFACE:
				return type_any;
			case TYPE_WILDCARD:
				return type_void;
			case TYPE_FLEXIBLE_ARRAY:
				return t;
			case TYPE_FUNC_RAW:
				return type_voidptr;
			default:
				return t;
		}
	}
	return type_void;
}

Type *pir_decl_type(Decl *d)
{
	if (!d) return type_void;
	d = pir_decl_unwrap(d);
	if (!d || !pir_valid_type(d->type)) return type_void;
	return pir_lower_type(d->type);
}

Type *pir_expr_type(Expr *e)
{
	if (!e || !pir_valid_type(e->type)) return type_void;
	return pir_lower_type(e->type);
}

bool pir_type_is_resolved(Type *t)
{
	if (!pir_valid_type(t)) return false;
	t = pir_unwrap_alias(t);
	switch (t->type_kind)
	{
		case TYPE_POISONED:
		case TYPE_UNTYPEDLIST:
		case TYPE_TYPEINFO:
		case TYPE_MEMBER:
		case TYPE_REFLECTION:
		case TYPE_INFERRED_ARRAY:
		case TYPE_INFERRED_VECTOR:
		case TYPE_WILDCARD:
			return false;
		case TYPE_STRUCT:
		case TYPE_UNION:
		case TYPE_BITSTRUCT:
			return t->decl != NULL && t->decl->resolve_status == RESOLVE_DONE;
		case TYPE_OPTIONAL:
			return !t->optional || t->optional->type_kind == TYPE_VOID || pir_type_is_resolved(t->optional);
		case TYPE_ARRAY:
		case TYPE_VECTOR:
		case TYPE_SIMD_VECTOR:
			return pir_valid_type(t->array.base) && pir_type_is_resolved(t->array.base);
		default:
			return true;
	}
}

size_t pir_type_size(Type *t)
{
	if (!pir_valid_type(t)) return 0;
	t = pir_lower_type(t);
	if (t->type_kind == TYPE_VOID) return 0;
	if (t->type_kind == TYPE_FLEXIBLE_ARRAY) return 0;
	if (t->type_kind == TYPE_ARRAY && t->array.len == 0) return 0;
	size_t pb = g_pir_bridge.ptr_bytes > 0 ? (size_t)g_pir_bridge.ptr_bytes
	                                       : (size_t)(compiler.platform.width_pointer / 8);
	if (t->type_kind == TYPE_ANY || t->type_kind == TYPE_INTERFACE)
	{
		return pb * 2;
	}
	if (t->type_kind == TYPE_SLICE)
	{
		return pb * 2;
	}
	if (t->type_kind == TYPE_POINTER || t->type_kind == TYPE_FUNC_PTR ||
	    t->type_kind == TYPE_ANYFAULT || t->type_kind == TYPE_TYPEID)
	{
		return pb;
	}
	if (!pir_type_is_resolved(t)) return 0;
	return (size_t)type_size(t);
}

static size_t round_pow2_align(size_t a)
{
	if (a <= 1) return 1;
	size_t p = 1;
	while (p < a) p <<= 1;
	return p;
}

size_t pir_type_align(Type *t)
{
	if (!pir_valid_type(t)) return 1;
	t = pir_lower_type(t);
	if (t->type_kind == TYPE_VOID) return 1;
	if (t->type_kind == TYPE_ANY || t->type_kind == TYPE_INTERFACE || t->type_kind == TYPE_SLICE ||
	    t->type_kind == TYPE_POINTER || t->type_kind == TYPE_FUNC_PTR ||
	    t->type_kind == TYPE_ANYFAULT || t->type_kind == TYPE_TYPEID)
	{
		size_t pa = g_pir_bridge.ptr_align > 0 ? (size_t)g_pir_bridge.ptr_align
		                                       : (size_t)(compiler.platform.width_pointer / 8);
		return round_pow2_align(pa ? pa : 1);
	}
	if (!pir_type_is_resolved(t)) return 1;
	size_t a = (size_t)type_abi_alignment(t);
	return round_pow2_align(a ? a : 1);
}

bool pir_type_is_vec_or_arr(Type *t)
{
	if (!pir_valid_type(t)) return false;
	t = pir_lower_type(t);
	return t->type_kind == TYPE_ARRAY || t->type_kind == TYPE_VECTOR ||
	       t->type_kind == TYPE_SIMD_VECTOR || t->type_kind == TYPE_FLEXIBLE_ARRAY;
}

const char *pir_native_vec_str(Type *t)
{
	if (!pir_valid_type(t)) return NULL;
	t = pir_lower_type(t);
	if (t->type_kind != TYPE_VECTOR && t->type_kind != TYPE_SIMD_VECTOR) return NULL;
	if (!pir_valid_type(t->array.base)) return NULL;
	Type *et   = pir_lower_type(t->array.base);
	size_t len = (size_t)t->array.len;
	switch (et->type_kind)
	{
		case TYPE_BOOL:
		case TYPE_I8:
		case TYPE_U8:
			if (len == 8)  return "v8i8";
			if (len == 16) return "v16i8";
			if (len == 32) return "v32i8";
			if (len == 64) return "v64i8";
			return NULL;
		case TYPE_I16:
		case TYPE_U16:
			if (len == 4)  return "v4i16";
			if (len == 8)  return "v8i16";
			if (len == 16) return "v16i16";
			if (len == 32) return "v32i16";
			return NULL;
		case TYPE_I32:
		case TYPE_U32:
			if (len == 2)  return "v2i32";
			if (len == 4)  return "v4i32";
			if (len == 8)  return "v8i32";
			if (len == 16) return "v16i32";
			return NULL;
		case TYPE_I64:
		case TYPE_U64:
			if (len == 2) return "v2i64";
			if (len == 4) return "v4i64";
			if (len == 8) return "v8i64";
			return NULL;
		case TYPE_F32:
			if (len == 2)  return "v2f32";
			if (len == 4)  return "v4f32";
			if (len == 8)  return "v8f32";
			if (len == 16) return "v16f32";
			return NULL;
		case TYPE_F64:
			if (len == 2) return "v2f64";
			if (len == 4) return "v4f64";
			if (len == 8) return "v8f64";
			return NULL;
		default:
			return NULL;
	}
}

bool pir_type_is_native_vec(Type *t)
{
	return pir_native_vec_str(t) != NULL;
}

const char *pir_vec_mask_str(Type *t)
{
	if (!pir_valid_type(t)) return NULL;
	t = pir_lower_type(t);
	if (!pir_type_is_native_vec(t)) return NULL;
	Type *et   = pir_lower_type(t->array.base);
	size_t len = (size_t)t->array.len;
	if (et->type_kind == TYPE_F32)
	{
		if (len == 2)  return "v2i32";
		if (len == 4)  return "v4i32";
		if (len == 8)  return "v8i32";
		if (len == 16) return "v16i32";
	}
	else if (et->type_kind == TYPE_F64)
	{
		if (len == 2) return "v2i64";
		if (len == 4) return "v4i64";
		if (len == 8) return "v8i64";
	}
	return pir_native_vec_str(t);
}

Type *pir_vec_mask_elem_type(Type *t)
{
	if (!pir_valid_type(t)) return type_int;
	t = pir_lower_type(t);
	if (!pir_type_is_native_vec(t)) return type_int;
	Type *et = pir_lower_type(t->array.base);
	switch (et->type_kind)
	{
		case TYPE_BOOL:
		case TYPE_I8:
		case TYPE_U8:  return type_ichar;
		case TYPE_I16:
		case TYPE_U16: return type_short;
		case TYPE_I32:
		case TYPE_U32:
		case TYPE_F32: return type_int;
		case TYPE_I64:
		case TYPE_U64:
		case TYPE_F64: return type_long;
		default:       return type_int;
	}
}

bool pir_type_is_any(Type *t)
{
	if (!pir_valid_type(t)) return false;
	t = pir_lower_type(t);
	return t->type_kind == TYPE_ANY || t->type_kind == TYPE_INTERFACE;
}

bool pir_type_is_aggregate(Type *t)
{
	if (!pir_valid_type(t)) return false;
	t = pir_lower_type(t);
	if (pir_type_is_native_vec(t)) return false;
	switch (t->type_kind)
	{
		case TYPE_STRUCT:
		case TYPE_UNION:
		case TYPE_ARRAY:
		case TYPE_VECTOR:
		case TYPE_SIMD_VECTOR:
		case TYPE_FLEXIBLE_ARRAY:
		case TYPE_SLICE:
		case TYPE_ANY:
		case TYPE_INTERFACE:
			return true;
		default:
			return false;
	}
}

bool pir_type_is_scalar_int(Type *t)
{
	if (!pir_valid_type(t)) return false;
	t = pir_lower_type(t);
	return t->type_kind == TYPE_BOOL || (t->type_kind >= TYPE_INTEGER_FIRST && t->type_kind <= TYPE_INTEGER_LAST);
}

bool pir_type_is_scalar_float(Type *t)
{
	if (!pir_valid_type(t)) return false;
	t = pir_lower_type(t);
	return t->type_kind >= TYPE_FLOAT_FIRST && t->type_kind <= TYPE_FLOAT_LAST;
}

bool pir_type_is_ptr_like(Type *t)
{
	if (!pir_valid_type(t)) return false;
	t = pir_lower_type(t);
	return t->type_kind == TYPE_POINTER || t->type_kind == TYPE_FUNC_PTR ||
	       t->type_kind == TYPE_ANYFAULT || t->type_kind == TYPE_TYPEID;
}

bool pir_type_is_zst(Type *t)
{
	if (!pir_valid_type(t)) return true;
	t = pir_lower_type(t);
	if (t->type_kind == TYPE_VOID) return true;
	return pir_type_size(t) == 0;
}

const char *pir_scalar_type_str(PirContext *ctx, Type *t)
{
	(void)ctx;
	if (!pir_valid_type(t)) return "void";
	t = pir_lower_type(t);
	const char *nv = pir_native_vec_str(t);
	if (nv) return nv;
	switch (t->type_kind)
	{
		case TYPE_VOID: return "void";
		case TYPE_BOOL:
		case TYPE_I8:
		case TYPE_U8:   return "i8";
		case TYPE_I16:
		case TYPE_U16:  return "i16";
		case TYPE_I32:
		case TYPE_U32:  return "i32";
		case TYPE_I64:
		case TYPE_U64:  return "i64";
		case TYPE_I128:
		case TYPE_U128: return "i128";
		case TYPE_F16:  return "f16";
		case TYPE_BF16: return "i16";
		case TYPE_F32:  return "f32";
		case TYPE_F64:  return "f64";
		case TYPE_POINTER:
		case TYPE_FUNC_PTR:
		case TYPE_ANYFAULT:
		case TYPE_TYPEID:
			return "ptr";
		default:
			return "ptr";
	}
}

const char *pir_zero_scalar_lit(PirContext *ctx, Type *t)
{
	(void)ctx;
	if (!pir_valid_type(t)) return "0";
	t = pir_lower_type(t);
	if (pir_type_is_ptr_like(t)) return "null";
	if (t->type_kind == TYPE_F16) return "f16:0x0000";
	if (t->type_kind == TYPE_BF16) return "0";
	if (t->type_kind == TYPE_F32) return "f32:0x00000000";
	if (t->type_kind == TYPE_F64) return "f64:0x0000000000000000";
	return "0";
}

/* =========================================================================
 * Symbol Naming
 * ========================================================================= */

const char *pir_decl_link_sym(PirContext *ctx, Decl *decl)
{
	(void)ctx;
	if (!decl) return NULL;
	decl = pir_decl_unwrap(decl);
	if (decl->has_extname && decl->extname)
	{
		return decl->extname;
	}
	if (decl->is_extern && decl->name)
	{
		return decl->name;
	}
	return NULL;
}

static const char *compute_decl_sym(PirContext *ctx, Decl *decl)
{
	(void)ctx;
	if (decl->is_extern)
	{
		if (decl->has_extname && decl->extname) return pir_intern(decl->extname);
		if (decl->name) return pir_intern(decl->name);
	}
	if (decl->has_extname && decl->extname)
	{
		return pir_intern(decl->extname);
	}
	if (!decl->name || decl->name[0] == '$')
	{
		return pir_intern(str_printf("__c3_anon_%u", (unsigned)declid(decl)));
	}
	if (!decl->unit || !decl->unit->module)
	{
		return pir_sanitize_ident(decl->name);
	}
	scratch_buffer_push();
	scratch_buffer_set_extern_decl_name(decl, true);
	char *str = scratch_buffer_copy();
	scratch_buffer_pop();
	return pir_sanitize_ident(str);
}

const char *pir_decl_sym(PirContext *ctx, Decl *decl)
{
	if (!decl) return "_unknown";
	decl = pir_decl_unwrap(decl);
	const char *cached = (const char *)htable_get(&ctx->decl_names, decl);
	if (cached) return cached;
	const char *sym = compute_decl_sym(ctx, decl);
	htable_set(&ctx->decl_names, decl, (void *)sym);
	return sym;
}

const char *pir_enum_assoc_sym(PirContext *ctx, Decl *enum_decl, Decl *param)
{
	enum_decl = pir_decl_unwrap(enum_decl);
	param     = pir_decl_unwrap(param);
	return pir_intern(str_printf("%s__assoc_%s", pir_decl_sym(ctx, enum_decl),
	                             (param && param->name) ? pir_sanitize_ident(param->name) : "_val"));
}

const char *pir_fault_sym(PirContext *ctx, Decl *fault_decl)
{
	if (!fault_decl) return "__c3_fault_unknown";
	fault_decl = pir_decl_unwrap(fault_decl);
	return pir_intern(str_printf("__c3_fault_%s", pir_decl_sym(ctx, fault_decl)));
}

const char *pir_fault_slot_sym(const char *var_sym)
{
	if (!var_sym || !var_sym[0]) var_sym = "_anon";
	return pir_intern(str_printf("%s__fault", var_sym));
}

static const char *build_typeid_key(PirContext *ctx, Type *t, int depth)
{
	if (!pir_valid_type(t) || depth > 20) return "void";
	t = pir_unwrap_alias(t);
	switch (t->type_kind)
	{
		case TYPE_VOID:    return "void";
		case TYPE_BOOL:    return "bool";
		case TYPE_I8:      return "ichar";
		case TYPE_I16:     return "short";
		case TYPE_I32:     return "int";
		case TYPE_I64:     return "long";
		case TYPE_I128:    return "int128";
		case TYPE_U8:      return "char";
		case TYPE_U16:     return "ushort";
		case TYPE_U32:     return "uint";
		case TYPE_U64:     return "ulong";
		case TYPE_U128:    return "uint128";
		case TYPE_F16:     return "float16";
		case TYPE_BF16:    return "bfloat";
		case TYPE_F32:     return "float";
		case TYPE_F64:     return "double";
		case TYPE_ANY:     return "any";
		case TYPE_ANYFAULT: return "fault";
		case TYPE_TYPEID:  return "typeid";
		case TYPE_POINTER:
			return pir_intern(str_printf("ptr_%s", build_typeid_key(ctx, t->pointer, depth + 1)));
		case TYPE_SLICE:
			return pir_intern(str_printf("slice_%s", build_typeid_key(ctx, t->array.base, depth + 1)));
		case TYPE_ARRAY:
			return pir_intern(str_printf("arr%llu_%s", (unsigned long long)t->array.len,
			                             build_typeid_key(ctx, t->array.base, depth + 1)));
		case TYPE_VECTOR:
			return pir_intern(str_printf("vec%llu_%s", (unsigned long long)t->array.len,
			                             build_typeid_key(ctx, t->array.base, depth + 1)));
		case TYPE_SIMD_VECTOR:
			return pir_intern(str_printf("svec%llu_%s", (unsigned long long)t->array.len,
			                             build_typeid_key(ctx, t->array.base, depth + 1)));
		case TYPE_OPTIONAL:
			return pir_intern(str_printf("opt_%s", build_typeid_key(ctx, t->optional, depth + 1)));
		case TYPE_FUNC_PTR:
		case TYPE_FUNC_RAW:
			return pir_intern(str_printf("fn_%s", pir_sanitize_ident(t->name ? t->name : "func")));
		case TYPE_STRUCT:
		case TYPE_UNION:
		case TYPE_BITSTRUCT:
		case TYPE_ENUM:
		case TYPE_CONSTSET:
		case TYPE_TYPEDEF:
		case TYPE_INTERFACE:
			if (t->decl) return pir_decl_sym(ctx, t->decl);
			return pir_sanitize_ident(t->name ? t->name : "anon");
		default:
			return "void";
	}
}

const char *pir_typeid_sym(PirContext *ctx, Type *t)
{
	if (!pir_valid_type(t)) return "__c3_typeid_void";
	t = pir_unwrap_alias(t);
	if (t->type_kind == TYPE_VOID) return "__c3_typeid_void";
	const char *sym = pir_intern(str_printf("__c3_typeid_%s", build_typeid_key(ctx, t, 0)));
	pir_record_needed_typeid(ctx, t);
	return sym;
}

void pir_record_needed_typeid(PirContext *ctx, Type *t)
{
	if (!pir_valid_type(t)) return;
	t = pir_unwrap_alias(t);
	if (t->type_kind == TYPE_VOID || !pir_type_is_resolved(t)) return;
	const char *sym = pir_intern(str_printf("__c3_typeid_%s", build_typeid_key(ctx, t, 0)));
	if (htable_get(&ctx->needed_typeids, (void *)sym)) return;
	htable_set(&ctx->needed_typeids, (void *)sym, (void *)1);
	vec_add(ctx->needed_typeids_vec, t);
}

int pir_type_introspect_kind(Type *t)
{
	if (!pir_valid_type(t)) return INTROSPECT_TYPE_VOID;
	t = pir_unwrap_alias(t);
	switch (t->type_kind)
	{
		case TYPE_VOID:       return INTROSPECT_TYPE_VOID;
		case TYPE_BOOL:       return INTROSPECT_TYPE_BOOL;
		case TYPE_I8:
		case TYPE_I16:
		case TYPE_I32:
		case TYPE_I64:
		case TYPE_I128:       return INTROSPECT_TYPE_SIGNED_INT;
		case TYPE_U8:
		case TYPE_U16:
		case TYPE_U32:
		case TYPE_U64:
		case TYPE_U128:       return INTROSPECT_TYPE_UNSIGNED_INT;
		case TYPE_F16:
		case TYPE_BF16:
		case TYPE_F32:
		case TYPE_F64:        return INTROSPECT_TYPE_FLOAT;
		case TYPE_TYPEID:     return INTROSPECT_TYPE_TYPEID;
		case TYPE_ANYFAULT:   return INTROSPECT_TYPE_ANYFAULT;
		case TYPE_ANY:        return INTROSPECT_TYPE_ANY;
		case TYPE_ENUM:       return INTROSPECT_TYPE_ENUM;
		case TYPE_CONSTSET:   return INTROSPECT_TYPE_CONSTSET;
		case TYPE_STRUCT:     return INTROSPECT_TYPE_STRUCT;
		case TYPE_UNION:      return INTROSPECT_TYPE_UNION;
		case TYPE_BITSTRUCT:  return INTROSPECT_TYPE_BITSTRUCT;
		case TYPE_FUNC_PTR:
		case TYPE_FUNC_RAW:   return INTROSPECT_TYPE_FUNC;
		case TYPE_OPTIONAL:   return INTROSPECT_TYPE_OPTIONAL;
		case TYPE_ARRAY:
		case TYPE_FLEXIBLE_ARRAY: return INTROSPECT_TYPE_ARRAY;
		case TYPE_SLICE:      return INTROSPECT_TYPE_SLICE;
		case TYPE_VECTOR:
		case TYPE_SIMD_VECTOR: return INTROSPECT_TYPE_VECTOR;
		case TYPE_TYPEDEF:    return INTROSPECT_TYPE_DISTINCT;
		case TYPE_POINTER:    return INTROSPECT_TYPE_POINTER;
		case TYPE_INTERFACE:  return INTROSPECT_TYPE_INTERFACE;
		default:              return INTROSPECT_TYPE_VOID;
	}
}

Type *pir_method_target_type(Decl *m)
{
	if (!m || m->decl_kind != DECL_FUNC) return NULL;
	if (m->func_decl.type_parent)
	{
		TypeInfo *ti = type_infoptrzero(m->func_decl.type_parent);
		if (ti && pir_valid_type(ti->type)) return pir_unwrap_alias(ti->type);
	}
	Signature *sig = &m->func_decl.signature;
	if (sig->params && vec_size(sig->params) > 0 && sig->params[0])
	{
		Type *pt = sig->params[0]->type;
		if (pir_valid_type(pt))
		{
			pt = pir_unwrap_alias(pt);
			if (pt->type_kind == TYPE_POINTER && pir_valid_type(pt->pointer))
			{
				return pir_unwrap_alias(pt->pointer);
			}
			return pt;
		}
	}
	return NULL;
}

bool pir_type_can_memcmp_eq(Type *t)
{
	if (!pir_valid_type(t)) return true;
	t = pir_lower_type(t);
	if (pir_type_is_zst(t)) return true;
	if (pir_type_is_scalar_int(t) || pir_type_is_ptr_like(t) || pir_type_is_any(t)) return true;
	if (pir_type_is_scalar_float(t)) return false;
	if (t->type_kind == TYPE_SLICE) return false;
	if (t->type_kind == TYPE_ARRAY || t->type_kind == TYPE_VECTOR || t->type_kind == TYPE_SIMD_VECTOR)
	{
		if (!pir_valid_type(t->array.base)) return false;
		if (!pir_type_can_memcmp_eq(t->array.base)) return false;
		return pir_type_size(t) == (size_t)t->array.len * pir_type_size(t->array.base);
	}
	if (t->type_kind == TYPE_STRUCT)
	{
		Decl *d = t->decl;
		if (!d || !d->strukt.members) return true;
		size_t total = pir_type_size(t);
		size_t sum   = 0;
		FOREACH(Decl *, m, d->strukt.members)
		{
			if (!m) continue;
			Type *mt = pir_decl_type(m);
			if (!pir_type_can_memcmp_eq(mt)) return false;
			sum += pir_type_size(mt);
		}
		return sum == total;
	}
	if (t->type_kind == TYPE_UNION) return true;
	return false;
}

/* =========================================================================
 * Aggregate Type Emission (`.type @..., layout|array|union` ... `.endtype`)
 * ========================================================================= */

void pir_emit_builtin_types(PirContext *ctx)
{
	int P  = ctx->ptr_bytes;
	int PA = ctx->ptr_align;
	pir_buf_printf(&ctx->types_buf,
	               ".type @__c3_slice, layout, size %d, align %d\n"
	               "    .at 0, ptr\n"
	               "    .at %d, %s\n"
	               ".endtype\n",
	               P * 2, PA, P, ctx->iptr_ty);
	pir_buf_printf(&ctx->types_buf,
	               ".type @__c3_any, layout, size %d, align %d\n"
	               "    .at 0, ptr\n"
	               "    .at %d, ptr\n"
	               ".endtype\n",
	               P * 2, PA, P);
	/* c3type_info_t layout matching C3 introspection:
	 *   0: kind (i8)
	 *   P: parentof (ptr)
	 * 2*P: dtable (ptr)
	 * 3*P: size (iptr)
	 * 4*P: inner (ptr)
	 * 5*P: len (iptr)
	 * 6*P: name (ptr)
	 * 7*P: names (ptr -> array of @__c3_slice)
	 */
	pir_buf_printf(&ctx->types_buf,
	               ".type @__c3_type_info, layout, size %d, align %d\n"
	               "    .at 0, i8\n"
	               "    .at %d, ptr\n"
	               "    .at %d, ptr\n"
	               "    .at %d, %s\n"
	               "    .at %d, ptr\n"
	               "    .at %d, %s\n"
	               "    .at %d, ptr\n"
	               "    .at %d, ptr\n"
	               ".endtype\n",
	               P * 8, PA, P, P * 2, P * 3, ctx->iptr_ty, P * 4, P * 5, ctx->iptr_ty, P * 6, P * 7);
	htable_set(&ctx->emitted_types, (void *)pir_intern("__c3_slice"), (void *)1);
	htable_set(&ctx->emitted_types, (void *)pir_intern("__c3_any"), (void *)1);
	htable_set(&ctx->emitted_types, (void *)pir_intern("__c3_type_info"), (void *)1);
}

static const char *emit_array_type(PirContext *ctx, Type *elem_t, size_t len, size_t total_size, size_t total_align)
{
	elem_t = pir_lower_type(elem_t);
	if (total_align > 4096) total_align = 4096;
	if (pir_type_is_zst(elem_t) || len == 0 || total_size == 0)
	{
		const char *zname = pir_intern(str_printf("__pir_ty_zst_a%zu", total_align ? total_align : 1));
		if (!htable_get(&ctx->emitted_types, (void *)zname))
		{
			htable_set(&ctx->emitted_types, (void *)zname, (void *)1);
			pir_buf_printf(&ctx->types_buf,
			               ".type @%s, layout, size 0, align %zu\n"
			               ".endtype\n",
			               zname, total_align ? total_align : 1);
		}
		return zname;
	}

	const char *elem_ref = pir_type_ref(ctx, elem_t);
	size_t elem_sz       = pir_type_size(elem_t);
	size_t elem_al       = pir_type_align(elem_t);

	const char *base_key = pir_intern(str_printf("__pir_ty_arr_%zu_%s", len, pir_sanitize_ident(elem_ref)));
	if (!htable_get(&ctx->emitted_types, (void *)base_key))
	{
		htable_set(&ctx->emitted_types, (void *)base_key, (void *)1);
		pir_buf_printf(&ctx->types_buf, ".type @%s, array, %zu, %s\n", base_key, len, elem_ref);
	}

	if (total_size == elem_sz * len && total_align <= elem_al)
	{
		return base_key;
	}

	/* Over-aligned or padded vector/array (e.g. float[<3>] = 16 bytes, align 16) */
	const char *wrap_key = pir_intern(str_printf("__pir_ty_vec_%zu_s%zu_a%zu_%s",
	                                             len, total_size, total_align, pir_sanitize_ident(elem_ref)));
	if (!htable_get(&ctx->emitted_types, (void *)wrap_key))
	{
		htable_set(&ctx->emitted_types, (void *)wrap_key, (void *)1);
		pir_buf_printf(&ctx->types_buf,
		               ".type @%s, layout, size %zu, align %zu\n"
		               "    .at 0, @%s\n"
		               ".endtype\n",
		               wrap_key, total_size, total_align, base_key);
	}
	return wrap_key;
}

const char *pir_agg_type_name(PirContext *ctx, Type *t)
{
	t = pir_lower_type(t);
	if (t->type_kind == TYPE_SLICE) return "__c3_slice";
	if (t->type_kind == TYPE_ANY || t->type_kind == TYPE_INTERFACE) return "__c3_any";

	const char *cached = (const char *)htable_get(&ctx->type_names, t);
	if (cached) return cached;

	if (t->type_kind == TYPE_ARRAY || t->type_kind == TYPE_VECTOR ||
	    t->type_kind == TYPE_SIMD_VECTOR || t->type_kind == TYPE_FLEXIBLE_ARRAY)
	{
		size_t len   = (t->type_kind == TYPE_FLEXIBLE_ARRAY) ? 0 : (size_t)t->array.len;
		size_t sz    = pir_type_size(t);
		size_t align = pir_type_align(t);
		if (align > 4096) align = 4096;
		const char *name = emit_array_type(ctx, t->array.base, len, sz, align);
		htable_set(&ctx->type_names, t, (void *)name);
		return name;
	}

	if (t->type_kind == TYPE_STRUCT || t->type_kind == TYPE_UNION)
	{
		Decl *d = t->decl;
		const char *base_nm = d ? pir_decl_sym(ctx, d) : "anon";
		const char *tname   = pir_intern(str_printf("__pir_ty_%s_%u", base_nm,
		                                            d ? (unsigned)declid(d) : (unsigned)(ctx->next_anon_id++)));
		htable_set(&ctx->type_names, t, (void *)tname);
		if (htable_get(&ctx->emitted_types, (void *)tname)) return tname;
		htable_set(&ctx->emitted_types, (void *)tname, (void *)1);

		size_t sz    = pir_type_size(t);
		size_t align = pir_type_align(t);
		if (align > 4096) align = 4096;

		if (sz == 0 || !d || !d->strukt.members || vec_size(d->strukt.members) == 0)
		{
			pir_buf_printf(&ctx->types_buf, ".type @%s, layout, size %zu, align %zu\n.endtype\n", tname, sz, align);
			return tname;
		}

		/* Ensure all member aggregate types are emitted first */
		Decl **members = d->strukt.members;
		int mcount     = vec_size(members);
		const char **mrefs = (const char **)calloc((size_t)mcount, sizeof(const char *));
		size_t *moffs      = (size_t *)calloc((size_t)mcount, sizeof(size_t));
		bool *mvalid       = (bool *)calloc((size_t)mcount, sizeof(bool));
		size_t max_msz     = 0;
		size_t max_mal     = 1;
		int valid_count    = 0;

		for (int i = 0; i < mcount; i++)
		{
			Decl *m = members[i];
			if (!m) continue;
			Type *mt = pir_decl_type(m);
			size_t msz = pir_type_size(mt);
			size_t mal = pir_type_align(mt);
			size_t off = (t->type_kind == TYPE_UNION) ? 0 : (size_t)m->offset;
			if (msz == 0 || off > sz || msz > sz - off) continue;
			mrefs[i]  = pir_type_ref(ctx, mt);
			moffs[i]  = off;
			mvalid[i] = true;
			valid_count++;
			if (msz > max_msz) max_msz = msz;
			if (mal > max_mal) max_mal = mal;
		}

		if (valid_count == 0)
		{
			pir_buf_printf(&ctx->types_buf, ".type @%s, layout, size %zu, align %zu\n.endtype\n", tname, sz, align);
		}
		else if (t->type_kind == TYPE_UNION)
		{
			/* Check if PIR `.type @T, union, align A` yields exact size `sz` */
			size_t eff_al = align > max_mal ? align : max_mal;
			size_t union_sz = (max_msz + eff_al - 1) & ~(eff_al - 1);
			if (union_sz == sz)
			{
				pir_buf_printf(&ctx->types_buf, ".type @%s, union, align %zu\n", tname, align);
				for (int i = 0; i < mcount; i++)
				{
					if (!mvalid[i]) continue;
					pir_buf_printf(&ctx->types_buf, "    .field %s\n", mrefs[i]);
				}
				pir_buf_append(&ctx->types_buf, ".endtype\n");
			}
			else
			{
				pir_buf_printf(&ctx->types_buf, ".type @%s, layout, size %zu, align %zu\n", tname, sz, align);
				for (int i = 0; i < mcount; i++)
				{
					if (!mvalid[i]) continue;
					pir_buf_printf(&ctx->types_buf, "    .at 0, %s\n", mrefs[i]);
				}
				pir_buf_append(&ctx->types_buf, ".endtype\n");
			}
		}
		else
		{
			pir_buf_printf(&ctx->types_buf, ".type @%s, layout, size %zu, align %zu\n", tname, sz, align);
			for (int i = 0; i < mcount; i++)
			{
				if (!mvalid[i]) continue;
				pir_buf_printf(&ctx->types_buf, "    .at %zu, %s\n", moffs[i], mrefs[i]);
			}
			pir_buf_append(&ctx->types_buf, ".endtype\n");
		}

		free(mrefs);
		free(moffs);
		free(mvalid);
		return tname;
	}

	return "__c3_any";
}

const char *pir_type_ref(PirContext *ctx, Type *t)
{
	t = pir_lower_type(t);
	if (pir_type_is_aggregate(t))
	{
		return pir_intern(str_printf("@%s", pir_agg_type_name(ctx, t)));
	}
	return pir_scalar_type_str(ctx, t);
}

/* =========================================================================
 * Signatures & Extern Declarations
 * ========================================================================= */

const char *pir_small_int_ext_name(Type *t)
{
	if (!pir_valid_type(t)) return NULL;
	t = pir_lower_type(t);
	switch (t->type_kind)
	{
		case TYPE_I8:
		case TYPE_I16:
		case TYPE_I32:
			return "signext";
		case TYPE_BOOL:
		case TYPE_U8:
		case TYPE_U16:
		case TYPE_U32:
			return "zeroext";
		default:
			return NULL;
	}
}

const char *pir_small_int_ext_attr(PirContext *ctx, Type *t)
{
	(void)ctx;
	const char *nm = pir_small_int_ext_name(t);
	if (!nm) return "";
	return (nm[0] == 's') ? " signext" : " zeroext";
}

static bool pir_param_is_scalar_noalias(Decl *pd, Type *pt)
{
	if (!pd) return false;
	pd = pir_decl_unwrap(pd);
	if (!pd || pd->decl_kind != DECL_VAR || !pd->var.no_alias) return false;
	pt = pir_lower_type(pt);
	return !pir_type_is_aggregate(pt) && pir_type_is_ptr_like(pt);
}

void pir_emit_retbuf_param(PirContext *ctx, PirBuf *b, Type *ret_type, const char *name)
{
	Type *rt = pir_lower_type(ret_type);
	if (name) pir_buf_printf(b, "%s: ", name);
	pir_buf_printf(b, "retbuf(@%s) noalias", pir_agg_type_name(ctx, rt));
}

void pir_emit_param_decl(PirContext *ctx, PirBuf *b, Type *pt, Decl *pd, const char *name)
{
	pt = pir_lower_type(pt);
	if (name) pir_buf_printf(b, "%s: ", name);
	if (pir_type_is_aggregate(pt))
	{
		pir_buf_printf(b, "byval(@%s) noalias", pir_agg_type_name(ctx, pt));
	}
	else
	{
		const char *sc  = pir_scalar_type_str(ctx, pt);
		const char *na  = pir_param_is_scalar_noalias(pd, pt) ? " noalias" : "";
		const char *ext = pir_small_int_ext_attr(ctx, pt);
		pir_buf_printf(b, "%s%s%s", sc, na, ext);
	}
}

static void format_c_sig_body(PirContext *ctx, PirBuf *b, Type *rtype, Type **ptypes, Decl **pdecls, int pcount, bool is_variadic, bool is_decl_params)
{
	Type *rt = pir_lower_type(rtype);
	bool ret_agg = pir_type_is_aggregate(rt) && !pir_type_is_zst(rt);

	pir_buf_append_char(b, '(');
	int emitted = 0;
	if (ret_agg)
	{
		pir_emit_retbuf_param(ctx, b, rt, is_decl_params ? "%p_ret" : NULL);
		emitted++;
	}
	for (int i = 0; i < pcount; i++)
	{
		Decl *pd = pdecls ? pdecls[i] : NULL;
		Type *pt = pir_lower_type(ptypes ? ptypes[i] : pir_decl_type(pd));
		if (pir_type_is_zst(pt)) continue;
		if (emitted > 0) pir_buf_append(b, ", ");
		char pname[32];
		if (is_decl_params) snprintf(pname, sizeof(pname), "%%p%d", i);
		pir_emit_param_decl(ctx, b, pt, pd, is_decl_params ? pname : NULL);
		emitted++;
	}
	if (is_variadic)
	{
		if (emitted > 0) pir_buf_append(b, ", ");
		pir_buf_append(b, "...");
	}
	pir_buf_append(b, ") : ");
	if (ret_agg || pir_type_is_zst(rt))
	{
		pir_buf_append(b, "void, cc \"c\"");
	}
	else
	{
		const char *rext = pir_small_int_ext_name(rt);
		pir_buf_printf(b, "%s, cc \"c\"", pir_scalar_type_str(ctx, rt));
		if (rext) pir_buf_printf(b, ", %s", rext);
	}
}

static const char *ensure_sig_body(PirContext *ctx, Type *rtype, Type **ptypes, Decl **pdecls, int pcount, bool is_variadic)
{
	PirBuf body;
	pir_buf_init(&body);
	format_c_sig_body(ctx, &body, rtype, ptypes, pdecls, pcount, is_variadic, false);
	const char *key = pir_intern(body.data);
	const char *existing = (const char *)htable_get(&ctx->emitted_sigs, (void *)key);
	if (existing)
	{
		pir_buf_free(&body);
		return existing;
	}
	const char *sname = pir_intern(str_printf("__pir_sig_%d", ctx->next_sig_id++));
	htable_set(&ctx->emitted_sigs, (void *)key, (void *)sname);
	pir_buf_printf(&ctx->sigs_buf, ".sig @%s %s\n", sname, body.data);
	pir_buf_free(&body);
	return sname;
}

const char *pir_ensure_sig_from_types(PirContext *ctx, Type *rtype, Type **param_types, int param_count, bool is_variadic)
{
	return ensure_sig_body(ctx, rtype, param_types, NULL, param_count, is_variadic);
}

const char *pir_ensure_sig(PirContext *ctx, Signature *sig, bool is_varargs_override)
{
	if (!sig)
	{
		return ensure_sig_body(ctx, type_void, NULL, NULL, 0, is_varargs_override);
	}
	Type *rtype = typeget(sig->rtype);
	int pcount  = vec_size(sig->params);
	bool is_var = is_varargs_override || (sig->variadic == VARIADIC_RAW);
	return ensure_sig_body(ctx, rtype, NULL, sig->params, pcount, is_var);
}

void pir_ensure_extern_c_func(PirContext *ctx, const char *name, const char *sig_text)
{
	const char *sym = pir_intern(name);
	if (htable_get(&ctx->emitted_externs, (void *)sym) || htable_get(&ctx->defined_funcs, (void *)sym))
	{
		return;
	}
	htable_set(&ctx->emitted_externs, (void *)sym, (void *)1);
	pir_buf_append(&ctx->externs_buf, ".proc extern ");
	pir_emit_sym(&ctx->externs_buf, sym);
	pir_buf_printf(&ctx->externs_buf, " %s\n", sig_text);
}

void pir_ensure_memcmp_extern(PirContext *ctx)
{
	const char *ci = pir_c_int_ty(ctx);
	char msig[128];
	snprintf(msig, sizeof(msig), "(%%p0: ptr, %%p1: ptr, %%p2: %s) : %s, cc \"c\", signext", ctx->iptr_ty, ci);
	pir_ensure_extern_c_func(ctx, "memcmp", msig);
}

void pir_ensure_extern_func(PirContext *ctx, Decl *fn)
{
	if (!fn) return;
	fn = pir_decl_unwrap(fn);
	if (fn->decl_kind != DECL_FUNC || fn->is_template || fn->func_decl.attr_interface_method) return;
	const char *sym = pir_decl_sym(ctx, fn);
	if (htable_get(&ctx->emitted_externs, (void *)sym) || htable_get(&ctx->defined_funcs, (void *)sym))
	{
		return;
	}
	htable_set(&ctx->emitted_externs, (void *)sym, (void *)1);

	Signature *sig = &fn->func_decl.signature;
	Type *rtype    = typeget(sig->rtype);
	int pcount     = vec_size(sig->params);
	bool is_var    = (sig->variadic == VARIADIC_RAW);

	PirBuf sb;
	pir_buf_init(&sb);
	format_c_sig_body(ctx, &sb, rtype, NULL, sig->params, pcount, is_var, true);
	pir_buf_append(&ctx->externs_buf, ".proc extern ");
	pir_emit_sym(&ctx->externs_buf, sym);
	pir_buf_printf(&ctx->externs_buf, " %s\n", sb.data);
	pir_buf_free(&sb);
}

void pir_ensure_extern_global(PirContext *ctx, Decl *var)
{
	if (!var) return;
	var = pir_decl_unwrap(var);
	if (var->decl_kind != DECL_VAR) return;
	const char *sym = pir_decl_sym(ctx, var);
	if (htable_get(&ctx->emitted_externs, (void *)sym) || htable_get(&ctx->defined_globals, (void *)sym))
	{
		return;
	}
	htable_set(&ctx->emitted_externs, (void *)sym, (void *)1);
	Type *vt = pir_decl_type(var);
	const char *tref = pir_type_is_zst(vt) ? "i8" : pir_type_ref(ctx, vt);
	pir_buf_printf(&ctx->externs_buf, "%s extern ", var->var.is_threadlocal ? ".tls" : ".data");
	pir_emit_sym(&ctx->externs_buf, sym);
	pir_buf_printf(&ctx->externs_buf, ", %s", tref);
	if (var->alignment > 0)
	{
		pir_buf_printf(&ctx->externs_buf, ", align %zu", round_pow2_align((size_t)var->alignment));
	}
	pir_buf_append_char(&ctx->externs_buf, '\n');
	if (IS_OPTIONAL(var))
	{
		const char *fsym = pir_fault_slot_sym(sym);
		if (!htable_get(&ctx->emitted_externs, (void *)fsym) && !htable_get(&ctx->defined_globals, (void *)fsym))
		{
			htable_set(&ctx->emitted_externs, (void *)fsym, (void *)1);
			pir_buf_printf(&ctx->externs_buf, "%s extern ", var->var.is_threadlocal ? ".tls" : ".data");
			pir_emit_sym(&ctx->externs_buf, fsym);
			pir_buf_printf(&ctx->externs_buf, ", ptr, align %d\n", ctx->ptr_align);
		}
	}
}

/* =========================================================================
 * Typeid Metadata & Fault String Emission
 * ========================================================================= */

static void get_type_deps(Type *t, Type **out_parent, Type **out_inner)
{
	Type *parent = NULL;
	Type *inner  = NULL;
	t = pir_unwrap_alias(t);

	if (t->type_kind == TYPE_TYPEDEF && t->decl && t->decl->distinct && pir_valid_type(t->decl->distinct->type))
	{
		parent = t->decl->distinct->type;
		inner  = t->decl->distinct->type;
	}
	else if (t->type_kind == TYPE_CONSTSET && t->decl && t->decl->is_substruct &&
	         t->decl->enums.type_info && pir_valid_type(t->decl->enums.type_info->type))
	{
		parent = t->decl->enums.type_info->type;
	}
	else if (t->type_kind == TYPE_STRUCT && t->decl && t->decl->is_substruct &&
	         t->decl->strukt.members && vec_size(t->decl->strukt.members) > 0)
	{
		Decl *m0 = t->decl->strukt.members[0];
		if (m0 && pir_valid_type(m0->type)) parent = m0->type;
	}

	if (t->type_kind == TYPE_POINTER && pir_valid_type(t->pointer))
	{
		inner = t->pointer;
	}
	else if ((t->type_kind == TYPE_SLICE || pir_type_is_vec_or_arr(t)) && pir_valid_type(t->array.base))
	{
		inner = t->array.base;
	}
	else if ((t->type_kind == TYPE_ENUM || t->type_kind == TYPE_CONSTSET) && t->decl)
	{
		Type *it = enum_inner_type(t);
		if (pir_valid_type(it)) inner = it;
	}
	else if (t->type_kind == TYPE_BITSTRUCT && t->decl && t->decl->strukt.container_type &&
	         pir_valid_type(t->decl->strukt.container_type->type))
	{
		inner = t->decl->strukt.container_type->type;
	}
	else if (t->type_kind == TYPE_OPTIONAL && pir_valid_type(t->optional))
	{
		inner = t->optional;
	}

	if (out_parent) *out_parent = parent;
	if (out_inner)  *out_inner  = inner;
}

static void emit_single_typeid(PirContext *ctx, Type *t)
{
	t = pir_unwrap_alias(t);
	const char *sym = pir_intern(str_printf("__c3_typeid_%s", build_typeid_key(ctx, t, 0)));
	if (strcmp(sym, "__c3_typeid_void") == 0) return;
	if (htable_get(&ctx->emitted_typeids, (void *)sym)) return;
	htable_set(&ctx->emitted_typeids, (void *)sym, (void *)1);

	int kind = pir_type_introspect_kind(t);
	Type *parent_t = NULL;
	Type *inner_t  = NULL;
	get_type_deps(t, &parent_t, &inner_t);
	if (parent_t) pir_record_needed_typeid(ctx, parent_t);
	if (inner_t)  pir_record_needed_typeid(ctx, inner_t);

	const char *parent_sym = (parent_t && pir_type_is_resolved(parent_t)) ? pir_typeid_sym(ctx, parent_t) : NULL;
	const char *inner_sym  = (inner_t && pir_type_is_resolved(inner_t)) ? pir_typeid_sym(ctx, inner_t) : NULL;
	size_t sz  = pir_type_size(t);
	size_t len = 0;
	if (pir_type_is_vec_or_arr(t) && t->type_kind != TYPE_FLEXIBLE_ARRAY)
	{
		len = (size_t)t->array.len;
	}
	else if ((t->type_kind == TYPE_ENUM || t->type_kind == TYPE_CONSTSET) && t->decl && t->decl->enums.values)
	{
		len = (size_t)vec_size(t->decl->enums.values);
	}

	const char *name_str = t->name ? t->name : "anon";
	const char *name_sym = pir_intern_string_global(ctx, (const uint8_t *)name_str, strlen(name_str), true);

	const char *names_sym = NULL;
	int val_count = (t->type_kind == TYPE_ENUM && t->decl && t->decl->enums.values && !t->decl->obfuscate)
	                    ? vec_size(t->decl->enums.values)
	                    : 0;
	if (val_count > 0)
	{
		const char **ev_syms = (const char **)calloc((size_t)val_count, sizeof(const char *));
		size_t *ev_lens      = (size_t *)calloc((size_t)val_count, sizeof(size_t));
		for (int i = 0; i < val_count; i++)
		{
			Decl *ev = t->decl->enums.values[i];
			const char *en = (ev && ev->name) ? ev->name : "";
			ev_lens[i] = strlen(en);
			ev_syms[i] = pir_intern_string_global(ctx, (const uint8_t *)en, ev_lens[i], true);
		}
		names_sym = pir_intern(str_printf("%s__names", sym));
		pir_buf_append(&ctx->rodata_buf, ".rodata ");
		pir_emit_sym(&ctx->rodata_buf, names_sym);
		pir_buf_printf(&ctx->rodata_buf, ", align %d\n", ctx->ptr_align);
		for (int i = 0; i < val_count; i++)
		{
			pir_buf_append(&ctx->rodata_buf, "    .ptr ");
			pir_emit_sym(&ctx->rodata_buf, ev_syms[i]);
			pir_buf_printf(&ctx->rodata_buf, "\n    .%s %zu\n", ctx->iptr_ty, ev_lens[i]);
		}
		pir_buf_append(&ctx->rodata_buf, ".enddata\n");
		free(ev_syms);
		free(ev_lens);
	}

	int pad_after_kind = ctx->ptr_bytes - 1;
	pir_buf_append(&ctx->rodata_buf, ".rodata ");
	pir_emit_sym(&ctx->rodata_buf, sym);
	pir_buf_printf(&ctx->rodata_buf, ", align %d\n    .i8 %d\n    .zero %d\n    .ptr ", ctx->ptr_align, kind, pad_after_kind);
	if (parent_sym) pir_emit_sym(&ctx->rodata_buf, parent_sym);
	else            pir_buf_append(&ctx->rodata_buf, "null");
	pir_buf_printf(&ctx->rodata_buf, ", null\n    .%s %zu\n    .ptr ", ctx->iptr_ty, sz);
	if (inner_sym) pir_emit_sym(&ctx->rodata_buf, inner_sym);
	else           pir_buf_append(&ctx->rodata_buf, "null");
	pir_buf_printf(&ctx->rodata_buf, "\n    .%s %zu\n    .ptr ", ctx->iptr_ty, len);
	pir_emit_sym(&ctx->rodata_buf, name_sym);
	pir_buf_append(&ctx->rodata_buf, ", ");
	if (names_sym) pir_emit_sym(&ctx->rodata_buf, names_sym);
	else           pir_buf_append(&ctx->rodata_buf, "null");
	pir_buf_append(&ctx->rodata_buf, "\n.enddata\n");
}

void pir_emit_all_typeids_and_faults(PirContext *ctx)
{
	/* Emit __c3_typeid_void */
	const char *void_name = pir_intern_string_global(ctx, (const uint8_t *)"void", 4, true);
	int pad = ctx->ptr_bytes - 1;
	pir_buf_printf(&ctx->rodata_buf,
	               ".rodata @__c3_typeid_void, align %d\n"
	               "    .i8 0\n"
	               "    .zero %d\n"
	               "    .ptr null, null\n"
	               "    .%s 0\n"
	               "    .ptr null\n"
	               "    .%s 0\n"
	               "    .ptr @%s, null\n"
	               ".enddata\n",
	               ctx->ptr_align, pad, ctx->iptr_ty, ctx->iptr_ty, void_name);
	htable_set(&ctx->emitted_typeids, (void *)pir_intern("__c3_typeid_void"), (void *)1);

	/* Fixed-point emit all needed typeids (emitting one may add parent/inner deps) */
	for (int i = 0; i < vec_size(ctx->needed_typeids_vec); i++)
	{
		emit_single_typeid(ctx, ctx->needed_typeids_vec[i]);
	}

	/* Emit all fault string constants */
	FOREACH(Module *, mod, compiler.context.module_list)
	{
		if (!mod) continue;
		FOREACH(CompilationUnit *, unit, mod->units)
		{
			if (!unit) continue;
			FOREACH(Decl *, d, unit->faults)
			{
				if (!d || d->decl_kind != DECL_FAULT) continue;
				if (strip_unused() && !d->is_live) continue;
				const char *fsym = pir_fault_sym(ctx, d);
				if (htable_get(&ctx->emitted_faults, (void *)fsym)) continue;
				htable_set(&ctx->emitted_faults, (void *)fsym, (void *)1);

				const char *mod_name = (d->unit && d->unit->module && d->unit->module->name && d->unit->module->name->module)
				                           ? d->unit->module->name->module
				                           : "";
				size_t last = 0;
				for (size_t k = 0; mod_name[k]; k++)
				{
					if (mod_name[k] == ':' && mod_name[k + 1] == ':')
					{
						last = k + 2;
						k++;
					}
				}
				const char *fname = (mod_name[last] != '\0')
				                        ? str_printf("%s::%s", &mod_name[last], d->name ? d->name : "fault")
				                        : (d->name ? d->name : "fault");
				pir_buf_append(&ctx->rodata_buf, ".rodata ");
				pir_emit_sym(&ctx->rodata_buf, fsym);
				pir_buf_append(&ctx->rodata_buf, ", align 1\n    .bytes ");
				pir_emit_quoted_bytes(&ctx->rodata_buf, (const uint8_t *)fname, strlen(fname));
				pir_buf_append(&ctx->rodata_buf, ", 0\n.enddata\n");
			}
		}
	}
}
