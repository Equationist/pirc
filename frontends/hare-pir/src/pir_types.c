/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "pir_types.h"

#include <assert.h>
#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#undef malloc
#undef calloc
#undef realloc
#undef strdup

static void *
pt_calloc(size_t n, size_t sz)
{
	void *p = calloc(n, sz);
	if (!p && n && sz) {
		fprintf(stderr, "hare-pir: out of memory\n");
		abort();
	}
	return p;
}

static void *
pt_realloc(void *p, size_t sz)
{
	void *np = realloc(p, sz);
	if (!np && sz) {
		fprintf(stderr, "hare-pir: out of memory\n");
		abort();
	}
	return np;
}

static char *
pt_strdup(const char *s)
{
	size_t n = strlen(s);
	char *r = pt_calloc(n + 1, 1);
	memcpy(r, s, n);
	return r;
}

void
pir_type_reg_init(struct pir_type_reg *reg)
{
	memset(reg, 0, sizeof(*reg));
	pir_buf_init(&reg->type_buf);
	pir_buf_init(&reg->sig_buf);
	/* Canonical Hare slice/string header layout: { data: ptr, len: i64, cap: i64 } */
	pir_buf_puts(&reg->type_buf, "type @__hare_str = { ptr, i64, i64 }\n");
}

void
pir_type_reg_free(struct pir_type_reg *reg)
{
	pir_buf_free(&reg->type_buf);
	pir_buf_free(&reg->sig_buf);
	for (size_t i = 0; i < reg->naggs; ++i) {
		free(reg->aggs[i].pir_name);
	}
	free(reg->aggs);
	for (size_t i = 0; i < reg->nsigs; ++i) {
		free(reg->sigs[i].pir_name);
		free(reg->sigs[i].body);
	}
	free(reg->sigs);
}

const struct type *
hare_canon_type(const struct type *t)
{
	if (!t) {
		return &builtin_type_void;
	}
	t = type_dealias(NULL, t);
	if (t->storage == STORAGE_FCONST || t->storage == STORAGE_ICONST ||
	    t->storage == STORAGE_RCONST) {
		t = lower_flexible(NULL, t, NULL);
		t = type_dealias(NULL, t);
	}
	return t;
}

bool
hare_type_is_valist(const struct type *t)
{
	return hare_canon_type(t)->storage == STORAGE_VALIST;
}

bool
hare_type_is_zst(const struct type *t)
{
	const struct type *d = hare_canon_type(t);
	switch (d->storage) {
	case STORAGE_VOID:
	case STORAGE_DONE:
	case STORAGE_NOMEM:
	case STORAGE_NEVER:
	case STORAGE_UNDEFINED:
		return true;
	case STORAGE_ARRAY:
		if (d->array.kind == ARR_UNBOUNDED) {
			return false;
		}
		return d->size == 0;
	case STORAGE_STRUCT:
	case STORAGE_UNION:
	case STORAGE_TUPLE:
	case STORAGE_TAGGED:
		return d->size == 0;
	default:
		return false;
	}
}

bool
hare_type_is_agg(const struct type *t)
{
	const struct type *d = hare_canon_type(t);
	switch (d->storage) {
	case STORAGE_ARRAY:
	case STORAGE_SLICE:
	case STORAGE_STRING:
	case STORAGE_STRUCT:
	case STORAGE_TAGGED:
	case STORAGE_TUPLE:
	case STORAGE_UNION:
	case STORAGE_VALIST:
		return true;
	default:
		return false;
	}
}

uint8_t
hare_type_align(const struct type *t)
{
	const struct type *d = hare_canon_type(t);
	if (d->align == ALIGN_UNDEFINED || d->align == 0) {
		return 1;
	}
	uint8_t a = d->align;
	if ((a & (a - 1)) != 0) {
		uint8_t p = 1;
		while (p < a && p < 128) {
			p <<= 1;
		}
		return p;
	}
	return a;
}

uint64_t
hare_tagged_memb_offset(const struct type *memb)
{
	uint64_t u32_al = builtin_type_u32.align;
	uint64_t mal = memb->align == ALIGN_UNDEFINED ? 0 : memb->align;
	return (u32_al > mal) ? u32_al : mal;
}

uint64_t
hare_nested_tagged_offset(const struct type *tu, const struct type *target)
{
	const struct type *tu_memb;
	uint64_t offset = 0;

	do {
		offset += builtin_type_u32.align;
		tu_memb = tagged_select_subtype(NULL, tu, target, false);
		if (!tu_memb) {
			break;
		}
		if (tu_memb->align != 0 && offset % tu_memb->align != 0) {
			offset += tu_memb->align - offset % tu_memb->align;
		}
		if (type_dealias(NULL, tu_memb)->storage != STORAGE_TAGGED) {
			break;
		}
		tu = tu_memb;
	} while (tu_memb != target && type_dealias(NULL, tu_memb) != target);
	return offset;
}

enum pir_vkind
hare_scalar_vkind(const struct type *t)
{
	const struct type *d = hare_canon_type(t);
	if (d->storage == STORAGE_ENUM) {
		d = hare_canon_type(d->alias.type);
	}
	switch (d->storage) {
	case STORAGE_I8:
	case STORAGE_U8:
	case STORAGE_BOOL:
		return PK_I8;
	case STORAGE_I16:
	case STORAGE_U16:
		return PK_I16;
	case STORAGE_I32:
	case STORAGE_U32:
	case STORAGE_INT:
	case STORAGE_UINT:
	case STORAGE_RUNE:
		return PK_I32;
	case STORAGE_I64:
	case STORAGE_U64:
	case STORAGE_SIZE:
	case STORAGE_UINTPTR:
		return PK_I64;
	case STORAGE_F32:
		return PK_F32;
	case STORAGE_F64:
		return PK_F64;
	case STORAGE_POINTER:
	case STORAGE_NULL:
	case STORAGE_FUNCTION:
		return PK_PTR;
	case STORAGE_VOID:
	case STORAGE_DONE:
	case STORAGE_NOMEM:
	case STORAGE_NEVER:
	case STORAGE_UNDEFINED:
		return PK_VOID;
	default:
		/* Aggregates are represented in SSA by a pointer to their storage */
		return PK_PTR;
	}
}

const char *
pir_vkind_str(enum pir_vkind k)
{
	switch (k) {
	case PK_VOID: return "void";
	case PK_I8:   return "i8";
	case PK_I16:  return "i16";
	case PK_I32:  return "i32";
	case PK_I64:  return "i64";
	case PK_F32:  return "f32";
	case PK_F64:  return "f64";
	case PK_PTR:  return "ptr";
	}
	abort();
}

bool
pir_vkind_is_float(enum pir_vkind k)
{
	return k == PK_F32 || k == PK_F64;
}

bool
pir_vkind_is_int(enum pir_vkind k)
{
	return k == PK_I8 || k == PK_I16 || k == PK_I32 || k == PK_I64;
}

unsigned
pir_vkind_bits(enum pir_vkind k)
{
	switch (k) {
	case PK_I8:  return 8;
	case PK_I16: return 16;
	case PK_I32:
	case PK_F32: return 32;
	case PK_I64:
	case PK_F64:
	case PK_PTR: return 64;
	case PK_VOID: return 0;
	}
	abort();
}

void
pir_type_reg_set_target(struct pir_type_reg *reg, const char *target_triple)
{
	reg->ext_i32 = false;
	if (!target_triple || !target_triple[0]) {
		return;
	}
	if (strncmp(target_triple, "powerpc64", 9) == 0 ||
	    strncmp(target_triple, "ppc64", 5) == 0 ||
	    strncmp(target_triple, "s390x", 5) == 0 ||
	    strncmp(target_triple, "sparc64", 7) == 0) {
		reg->ext_i32 = true;
	}
}

const char *
pir_type_intern_valist_ret(struct pir_type_reg *reg)
{
	if (!reg->has_valist_ret) {
		pir_buf_puts(&reg->type_buf, "type @__hare_valist_ret = { va_list }\n");
		reg->has_valist_ret = true;
	}
	return "__hare_valist_ret";
}

const char *
hare_abi_ext_attr(const struct pir_type_reg *reg, const struct type *t)
{
	const struct type *d = hare_canon_type(t);
	if (d->storage == STORAGE_ENUM) {
		d = hare_canon_type(d->alias.type);
	}
	switch (d->storage) {
	case STORAGE_I8:
	case STORAGE_I16:
		return " signext";
	case STORAGE_U8:
	case STORAGE_BOOL:
	case STORAGE_U16:
		return " zeroext";
	case STORAGE_I32:
	case STORAGE_INT:
		return (reg && reg->ext_i32) ? " signext" : "";
	case STORAGE_U32:
	case STORAGE_UINT:
	case STORAGE_RUNE:
		return (reg && reg->ext_i32) ? " zeroext" : "";
	default:
		return "";
	}
}

/* Emit a tagged union's PIR type definition matching Hare's exact ABI:
 * union of per-alignment { i32 tag, union { members... } } batches + optional i32 for 0-align members. */
static void
emit_tagged_agg_def(struct pir_type_reg *reg, const char *pir_name,
                    const struct type *d)
{
	uint8_t maxalign = 0, minalign = 255;
	for (size_t i = 0; i < d->tagged.len; ++i) {
		const struct type *m = d->tagged.types[i];
		if (m->align > maxalign) maxalign = m->align;
		if (m->align < minalign) minalign = m->align;
	}

	char *batch_names[8];
	size_t nbatches = 0;

	for (unsigned al = 1; al <= 128; al <<= 1) {
		size_t cnt = 0;
		for (size_t i = 0; i < d->tagged.len; ++i) {
			const struct type *m = d->tagged.types[i];
			if (m->align == al && m->size > 0) {
				cnt++;
			}
		}
		if (cnt == 0) {
			continue;
		}

		/* Ensure all member aggregate types are interned first */
		struct pir_buf vbuf;
		pir_buf_init(&vbuf);
		char vname[64];
		snprintf(vname, sizeof(vname), "__ht_tu_v_%d", reg->helper_id++);
		pir_buf_printf(&vbuf, "type @%s = union { ", vname);
		bool first = true;
		for (size_t i = 0; i < d->tagged.len; ++i) {
			const struct type *m = d->tagged.types[i];
			if (m->align != al || m->size == 0) {
				continue;
			}
			if (!first) pir_buf_puts(&vbuf, ", ");
			pir_format_field_type(reg, &vbuf, m);
			first = false;
		}
		pir_buf_puts(&vbuf, " }\n");
		pir_buf_puts(&reg->type_buf, vbuf.data);
		pir_buf_free(&vbuf);

		char bname[64];
		snprintf(bname, sizeof(bname), "__ht_tu_b_%d", reg->helper_id++);
		pir_buf_printf(&reg->type_buf, "type @%s = { i32, @%s }\n", bname, vname);
		batch_names[nbatches++] = pt_strdup(bname);
	}

	uint8_t al = hare_type_align(d);
	if (nbatches == 0) {
		/* Tagged union containing only zero-sized members (e.g. void | done) */
		pir_buf_printf(&reg->type_buf, "type @%s = { i32 }, align %u\n",
			pir_name, (unsigned)al);
		return;
	}

	pir_buf_printf(&reg->type_buf, "type @%s = union { ", pir_name);
	for (size_t i = 0; i < nbatches; ++i) {
		if (i > 0) pir_buf_puts(&reg->type_buf, ", ");
		pir_buf_printf(&reg->type_buf, "@%s", batch_names[i]);
		free(batch_names[i]);
	}
	if (minalign == 0) {
		pir_buf_puts(&reg->type_buf, ", i32");
	}
	pir_buf_printf(&reg->type_buf, " }, align %u\n", (unsigned)al);
}

const char *
pir_type_intern_agg(struct pir_type_reg *reg, const struct type *t)
{
	const struct type *d = hare_canon_type(t);
	if (d->storage == STORAGE_STRING || d->storage == STORAGE_SLICE) {
		return "__hare_str";
	}
	for (size_t i = 0; i < reg->naggs; ++i) {
		if (reg->aggs[i].hare_type == d ||
		    (reg->aggs[i].hare_type->id == d->id && type_equal(reg->aggs[i].hare_type, d))) {
			return reg->aggs[i].pir_name;
		}
	}

	if (reg->naggs == reg->cap_aggs) {
		reg->cap_aggs = reg->cap_aggs ? reg->cap_aggs * 2 : 64;
		reg->aggs = pt_realloc(reg->aggs, reg->cap_aggs * sizeof(*reg->aggs));
	}
	char namebuf[64];
	snprintf(namebuf, sizeof(namebuf), "__ht_%zu", reg->naggs);
	char *pname = pt_strdup(namebuf);
	reg->aggs[reg->naggs].hare_type = d;
	reg->aggs[reg->naggs].pir_name = pname;
	reg->naggs++;

	uint64_t sz = (d->size == SIZE_UNDEFINED) ? 0 : d->size;
	uint8_t al = hare_type_align(d);

	if (sz == 0) {
		pir_buf_printf(&reg->type_buf, "type @%s = layout(size 0, align 1) {}\n", pname);
		return pname;
	}

	switch (d->storage) {
	case STORAGE_ARRAY: {
		if (d->array.kind == ARR_UNBOUNDED || d->array.length == 0 ||
		    d->array.members->size == 0) {
			pir_buf_printf(&reg->type_buf,
				"type @%s = layout(size %" PRIu64 ", align %u) {}\n",
				pname, sz, (unsigned)al);
		} else {
			struct pir_buf eb;
			pir_buf_init(&eb);
			pir_format_field_type(reg, &eb, d->array.members);
			pir_buf_printf(&reg->type_buf, "type @%s = [%" PRIu64 " x %s]\n",
				pname, d->array.length, eb.data);
			pir_buf_free(&eb);
		}
		break;
	}
	case STORAGE_STRUCT: {
		struct pir_buf fb;
		pir_buf_init(&fb);
		pir_buf_printf(&fb, "type @%s = layout(size %" PRIu64 ", align %u) { ",
			pname, sz, (unsigned)al);
		bool first = true;
		for (const struct struct_field *f = d->struct_union.fields; f; f = f->next) {
			if (f->type->size == 0 || f->type->size == SIZE_UNDEFINED) {
				continue;
			}
			if (f->offset + f->type->size > sz) {
				continue;
			}
			if (!first) pir_buf_puts(&fb, ", ");
			pir_buf_printf(&fb, "@%" PRIu64 ": ", f->offset);
			pir_format_field_type(reg, &fb, f->type);
			first = false;
		}
		pir_buf_puts(&fb, " }\n");
		pir_buf_puts(&reg->type_buf, fb.data);
		pir_buf_free(&fb);
		break;
	}
	case STORAGE_TUPLE: {
		struct pir_buf fb;
		pir_buf_init(&fb);
		pir_buf_printf(&fb, "type @%s = layout(size %" PRIu64 ", align %u) { ",
			pname, sz, (unsigned)al);
		bool first = true;
		for (const struct type_tuple *tp = &d->tuple; tp; tp = tp->next) {
			if (!tp->type || tp->type->size == 0 || tp->type->size == SIZE_UNDEFINED) {
				continue;
			}
			if (tp->offset + tp->type->size > sz) {
				continue;
			}
			if (!first) pir_buf_puts(&fb, ", ");
			pir_buf_printf(&fb, "@%" PRIu64 ": ", tp->offset);
			pir_format_field_type(reg, &fb, tp->type);
			first = false;
		}
		pir_buf_puts(&fb, " }\n");
		pir_buf_puts(&reg->type_buf, fb.data);
		pir_buf_free(&fb);
		break;
	}
	case STORAGE_UNION: {
		struct pir_buf fb;
		pir_buf_init(&fb);
		bool any = false;
		for (const struct struct_field *f = d->struct_union.fields; f; f = f->next) {
			if (f->type->size > 0 && f->type->size != SIZE_UNDEFINED) {
				any = true;
				break;
			}
		}
		if (!any) {
			pir_buf_printf(&fb, "type @%s = layout(size %" PRIu64 ", align %u) {}\n",
				pname, sz, (unsigned)al);
		} else {
			pir_buf_printf(&fb, "type @%s = union { ", pname);
			bool first = true;
			for (const struct struct_field *f = d->struct_union.fields; f; f = f->next) {
				if (f->type->size == 0 || f->type->size == SIZE_UNDEFINED) {
					continue;
				}
				if (!first) pir_buf_puts(&fb, ", ");
				pir_format_field_type(reg, &fb, f->type);
				first = false;
			}
			pir_buf_printf(&fb, " }, align %u\n", (unsigned)al);
		}
		pir_buf_puts(&reg->type_buf, fb.data);
		pir_buf_free(&fb);
		break;
	}
	case STORAGE_TAGGED:
		emit_tagged_agg_def(reg, pname, d);
		break;
	default:
		pir_buf_printf(&reg->type_buf,
			"type @%s = layout(size %" PRIu64 ", align %u) {}\n",
			pname, sz, (unsigned)al);
		break;
	}
	return pname;
}

void
pir_format_field_type(struct pir_type_reg *reg, struct pir_buf *b, const struct type *t)
{
	const struct type *d = hare_canon_type(t);
	if (d->storage == STORAGE_VALIST) {
		pir_buf_puts(b, "va_list");
		return;
	}
	if (hare_type_is_agg(d)) {
		const char *an = pir_type_intern_agg(reg, d);
		pir_buf_printf(b, "@%s", an);
		return;
	}
	pir_buf_puts(b, pir_vkind_str(hare_scalar_vkind(d)));
}

void
pir_format_func_sig_body(struct pir_type_reg *reg, struct pir_buf *b,
                         const struct type *fntype)
{
	const struct type *ft = hare_canon_type(fntype);
	assert(ft->storage == STORAGE_FUNCTION);

	const struct type *res = hare_canon_type(ft->func.result);
	bool has_retbuf = (!hare_type_is_zst(res) && hare_type_is_agg(res));

	/* Pre-intern all aggregate types before emitting sig text */
	const char *ret_agg = NULL;
	if (has_retbuf) {
		ret_agg = hare_type_is_valist(res)
			? pir_type_intern_valist_ret(reg)
			: pir_type_intern_agg(reg, res);
	}

	pir_buf_putc(b, '(');
	bool first = true;
	if (has_retbuf) {
		pir_buf_printf(b, "retbuf(@%s)", ret_agg);
		first = false;
	}

	for (const struct type_func_param *p = ft->func.params; p; p = p->next) {
		const struct type *pt = hare_canon_type(p->type);
		if (hare_type_is_zst(pt)) {
			continue;
		}
		if (!first) pir_buf_puts(b, ", ");
		first = false;
		if (hare_type_is_valist(pt)) {
			pir_buf_puts(b, "byval(va_list)");
		} else if (hare_type_is_agg(pt)) {
			const char *an = pir_type_intern_agg(reg, pt);
			pir_buf_printf(b, "byval(@%s)", an);
		} else {
			pir_buf_puts(b, pir_vkind_str(hare_scalar_vkind(pt)));
			pir_buf_puts(b, hare_abi_ext_attr(reg, pt));
		}
	}

	if (ft->func.variadism == VARIADISM_C) {
		if (!first) pir_buf_puts(b, ", ");
		pir_buf_puts(b, "...");
	}

	pir_buf_puts(b, ") -> ");
	if (has_retbuf || hare_type_is_zst(res)) {
		pir_buf_puts(b, "void cc \"c\"");
	} else {
		pir_buf_puts(b, pir_vkind_str(hare_scalar_vkind(res)));
		pir_buf_puts(b, " cc \"c\"");
		pir_buf_puts(b, hare_abi_ext_attr(reg, res));
	}
}

const char *
pir_type_intern_raw_sig(struct pir_type_reg *reg, const char *body)
{
	for (size_t i = 0; i < reg->nsigs; ++i) {
		if (strcmp(reg->sigs[i].body, body) == 0) {
			return reg->sigs[i].pir_name;
		}
	}
	if (reg->nsigs == reg->cap_sigs) {
		reg->cap_sigs = reg->cap_sigs ? reg->cap_sigs * 2 : 32;
		reg->sigs = pt_realloc(reg->sigs, reg->cap_sigs * sizeof(*reg->sigs));
	}
	char namebuf[64];
	snprintf(namebuf, sizeof(namebuf), "__hsig_%zu", reg->nsigs);
	struct pir_sig_entry *ent = &reg->sigs[reg->nsigs++];
	ent->pir_name = pt_strdup(namebuf);
	ent->body = pt_strdup(body);

	pir_buf_printf(&reg->sig_buf, "sig @%s = %s\n", ent->pir_name, ent->body);
	return ent->pir_name;
}

const char *
pir_type_intern_sig(struct pir_type_reg *reg, const struct type *fntype)
{
	struct pir_buf sb;
	pir_buf_init(&sb);
	pir_format_func_sig_body(reg, &sb, fntype);
	const char *name = pir_type_intern_raw_sig(reg, sb.data);
	pir_buf_free(&sb);
	return name;
}
