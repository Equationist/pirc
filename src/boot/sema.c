/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Symbol table, type resolver, struct/union/array layout engine,
 * constant folder, and expression type inference.
 */

#include "boot/boot.h"

#include <ctype.h>
#include <limits.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

static Type *type_new(BootArena *a, TypeKind k) {
    Type *t = (Type *)boot_arena_alloc(a, sizeof(Type), _Alignof(Type));
    t->kind = k;
    return t;
}

const char *sema_canon(const SemaCtx *sc, const char *name) {
    if (!name) return "";
    if (sc->spec->policy.case_sensitive) return intern_s(&sc->spec->intern, name);
    return intern_lower_n(&sc->spec->intern, name, strlen(name));
}

void sema_init(SemaCtx *sc, PmlSpec *spec, uint32_t ptr_bytes) {
    memset(sc, 0, sizeof(*sc));
    sc->spec = spec;
    sc->arena = &spec->arena;
    sc->ptr_bytes = ptr_bytes ? ptr_bytes : 8;
    sc->types_ready = true;

    sc->ty_void = type_new(sc->arena, TY_VOID);
    sc->ty_void->size = 0; sc->ty_void->align = 1; sc->ty_void->layout_done = true;

    sc->ty_bool = type_new(sc->arena, TY_BOOL);
    sc->ty_bool->bits = 8; sc->ty_bool->size = 1; sc->ty_bool->align = 1; sc->ty_bool->layout_done = true;

    sc->ty_i8  = type_new(sc->arena, TY_INT); sc->ty_i8->bits = 8;   sc->ty_i8->is_signed = true;  sc->ty_i8->size = 1; sc->ty_i8->align = 1; sc->ty_i8->layout_done = true;
    sc->ty_u8  = type_new(sc->arena, TY_INT); sc->ty_u8->bits = 8;   sc->ty_u8->is_signed = false; sc->ty_u8->size = 1; sc->ty_u8->align = 1; sc->ty_u8->layout_done = true;
    sc->ty_i16 = type_new(sc->arena, TY_INT); sc->ty_i16->bits = 16; sc->ty_i16->is_signed = true;  sc->ty_i16->size = 2; sc->ty_i16->align = 2; sc->ty_i16->layout_done = true;
    sc->ty_u16 = type_new(sc->arena, TY_INT); sc->ty_u16->bits = 16; sc->ty_u16->is_signed = false; sc->ty_u16->size = 2; sc->ty_u16->align = 2; sc->ty_u16->layout_done = true;
    sc->ty_i32 = type_new(sc->arena, TY_INT); sc->ty_i32->bits = 32; sc->ty_i32->is_signed = true;  sc->ty_i32->size = 4; sc->ty_i32->align = 4; sc->ty_i32->layout_done = true;
    sc->ty_u32 = type_new(sc->arena, TY_INT); sc->ty_u32->bits = 32; sc->ty_u32->is_signed = false; sc->ty_u32->size = 4; sc->ty_u32->align = 4; sc->ty_u32->layout_done = true;
    sc->ty_i64 = type_new(sc->arena, TY_INT); sc->ty_i64->bits = 64; sc->ty_i64->is_signed = true;  sc->ty_i64->size = 8; sc->ty_i64->align = 8; sc->ty_i64->layout_done = true;
    sc->ty_u64 = type_new(sc->arena, TY_INT); sc->ty_u64->bits = 64; sc->ty_u64->is_signed = false; sc->ty_u64->size = 8; sc->ty_u64->align = 8; sc->ty_u64->layout_done = true;
    sc->ty_i128 = type_new(sc->arena, TY_INT); sc->ty_i128->bits = 128; sc->ty_i128->is_signed = true;  sc->ty_i128->size = 16; sc->ty_i128->align = 16; sc->ty_i128->layout_done = true;
    sc->ty_u128 = type_new(sc->arena, TY_INT); sc->ty_u128->bits = 128; sc->ty_u128->is_signed = false; sc->ty_u128->size = 16; sc->ty_u128->align = 16; sc->ty_u128->layout_done = true;

    sc->ty_iptr_s = type_new(sc->arena, TY_IPTR); sc->ty_iptr_s->bits = sc->ptr_bytes * 8; sc->ty_iptr_s->is_signed = true;  sc->ty_iptr_s->size = sc->ptr_bytes; sc->ty_iptr_s->align = sc->ptr_bytes; sc->ty_iptr_s->layout_done = true;
    sc->ty_iptr_u = type_new(sc->arena, TY_IPTR); sc->ty_iptr_u->bits = sc->ptr_bytes * 8; sc->ty_iptr_u->is_signed = false; sc->ty_iptr_u->size = sc->ptr_bytes; sc->ty_iptr_u->align = sc->ptr_bytes; sc->ty_iptr_u->layout_done = true;

    sc->ty_f16 = type_new(sc->arena, TY_FLOAT); sc->ty_f16->bits = 16; sc->ty_f16->size = 2; sc->ty_f16->align = 2; sc->ty_f16->layout_done = true;
    sc->ty_f32 = type_new(sc->arena, TY_FLOAT); sc->ty_f32->bits = 32; sc->ty_f32->size = 4; sc->ty_f32->align = 4; sc->ty_f32->layout_done = true;
    sc->ty_f64 = type_new(sc->arena, TY_FLOAT); sc->ty_f64->bits = 64; sc->ty_f64->size = 8; sc->ty_f64->align = 8; sc->ty_f64->layout_done = true;

    sc->ty_ptr_void = sema_make_ptr(sc, sc->ty_void);

    sc->ty_string = type_new(sc->arena, TY_STRING);
    if (spec->policy.string_repr == STR_SLICE) {
        sc->ty_string->size = (uint64_t)sc->ptr_bytes * 2;
        sc->ty_string->align = sc->ptr_bytes;
    } else if (spec->policy.string_repr == STR_PASCAL) {
        sc->ty_string->size = 256;
        sc->ty_string->align = 1;
    } else {
        sc->ty_string->size = sc->ptr_bytes;
        sc->ty_string->align = sc->ptr_bytes;
    }
    sc->ty_string->layout_done = true;

    sc->global_scope = sema_push_scope(sc);

    /* Register all spec->types keywords in global scope so sizeof(Int32)/Low(Byte)/Int32(x) work */
    for (uint32_t i = 0; i < spec->ntypes; i++) {
        const char *gs_k[4];
        const char *gs_v[4];
        uint32_t n_gs = 0;
        Node *tn = eval_tmpl(spec, spec->types[i].tmpl, NULL, 0, &spec->gensym_counter, gs_k, gs_v, &n_gs, 0, 0);
        Type *t = sema_resolve_type_node(sc, tn);
        if (t) sema_define(sc, spec->types[i].keyword, SYM_TYPE, t);
    }
}

Scope *sema_push_scope(SemaCtx *sc) {
    Scope *s = (Scope *)boot_arena_alloc(sc->arena, sizeof(Scope), _Alignof(Scope));
    s->parent = sc->cur_scope;
    sc->cur_scope = s;
    return s;
}

void sema_pop_scope(SemaCtx *sc) {
    if (sc->cur_scope && sc->cur_scope->parent) {
        sc->cur_scope = sc->cur_scope->parent;
    }
}

Scope *sema_snapshot_local_scopes(SemaCtx *sc) {
    if (!sc || !sc->cur_scope || sc->cur_scope == sc->global_scope) {
        return sc ? sc->global_scope : NULL;
    }
    Scope *chain[128];
    uint32_t depth = 0;
    for (Scope *s = sc->cur_scope; s && s != sc->global_scope && depth < 128; s = s->parent) {
        chain[depth++] = s;
    }
    Scope *parent = sc->global_scope;
    for (int32_t i = (int32_t)depth - 1; i >= 0; i--) {
        Scope *orig = chain[i];
        Scope *copy = (Scope *)boot_arena_alloc(sc->arena, sizeof(Scope), _Alignof(Scope));
        copy->parent = parent;
        copy->nentries = orig->nentries;
        copy->cap = orig->nentries;
        if (orig->nentries > 0) {
            copy->entries = (SymEntry *)boot_arena_alloc(sc->arena, sizeof(SymEntry) * orig->nentries, _Alignof(SymEntry));
            memcpy(copy->entries, orig->entries, sizeof(SymEntry) * orig->nentries);
        }
        parent = copy;
    }
    return parent;
}

static inline uint32_t scope_ptr_hash(const void *p) {
    uintptr_t x = (uintptr_t)p;
    x ^= x >> 16;
    x *= (uintptr_t)0x45d9f3bu;
    x ^= x >> 16;
    return (uint32_t)x;
}

static void scope_ht_rehash(SemaCtx *sc, Scope *s, uint32_t ncap) {
    uint32_t *ht = (uint32_t *)boot_arena_alloc(sc->arena, sizeof(uint32_t) * ncap, _Alignof(uint32_t));
    uint32_t mask = ncap - 1u;
    for (uint32_t i = 0; i < s->nentries; i++) {
        uint32_t slot = scope_ptr_hash(s->entries[i].name) & mask;
        while (ht[slot] != 0u) slot = (slot + 1u) & mask;
        ht[slot] = i + 1u;
    }
    s->ht = ht;
    s->ht_cap = ncap;
}

static SymEntry *scope_find_entry(const Scope *s, const char *cn) {
    if (s->ht_cap > 0u) {
        uint32_t mask = s->ht_cap - 1u;
        uint32_t slot = scope_ptr_hash(cn) & mask;
        while (s->ht[slot] != 0u) {
            uint32_t idx = s->ht[slot] - 1u;
            if (s->entries[idx].name == cn) return &s->entries[idx];
            slot = (slot + 1u) & mask;
        }
        return NULL;
    }
    for (uint32_t i = 0; i < s->nentries; i++) {
        if (s->entries[i].name == cn) return &s->entries[i];
    }
    return NULL;
}

SymEntry *sema_define(SemaCtx *sc, const char *name, SymKind kind, Type *ty) {
    Scope *s = sc->cur_scope;
    const char *cn = sema_canon(sc, name);
    SymEntry *ex = scope_find_entry(s, cn);
    if (ex) {
        memset(ex, 0, sizeof(*ex));
        ex->name = cn;
        ex->orig_name = name;
        ex->kind = kind;
        ex->ty = ty;
        return ex;
    }
    if (s->nentries >= s->cap) {
        uint32_t ncap = s->cap ? s->cap * 2 : 16;
        SymEntry *ne = (SymEntry *)boot_arena_alloc(sc->arena, sizeof(SymEntry) * ncap, _Alignof(SymEntry));
        if (s->nentries > 0) memcpy(ne, s->entries, sizeof(SymEntry) * s->nentries);
        s->entries = ne;
        s->cap = ncap;
    }
    uint32_t idx = s->nentries++;
    SymEntry *e = &s->entries[idx];
    memset(e, 0, sizeof(*e));
    e->name = cn;
    e->orig_name = name;
    e->kind = kind;
    e->ty = ty;
    if (s == sc->global_scope || s->ht_cap > 0u || s->nentries >= 16u) {
        if (s->ht_cap == 0u || s->nentries * 2u >= s->ht_cap) {
            uint32_t ncap = s->ht_cap ? s->ht_cap * 2u : (s == sc->global_scope ? 256u : 64u);
            while (ncap <= s->nentries * 2u) ncap *= 2u;
            scope_ht_rehash(sc, s, ncap);
        } else {
            uint32_t mask = s->ht_cap - 1u;
            uint32_t slot = scope_ptr_hash(cn) & mask;
            while (s->ht[slot] != 0u) slot = (slot + 1u) & mask;
            s->ht[slot] = idx + 1u;
        }
    }
    return e;
}

SymEntry *sema_lookup(const SemaCtx *sc, const char *name) {
    const char *cn = sema_canon(sc, name);
    for (Scope *s = sc->cur_scope; s != NULL; s = s->parent) {
        SymEntry *e = scope_find_entry(s, cn);
        if (e) return e;
    }
    return NULL;
}

SymEntry *sema_lookup_local(const SemaCtx *sc, const char *name) {
    const char *cn = sema_canon(sc, name);
    for (Scope *s = sc->cur_scope; s && s != sc->global_scope; s = s->parent) {
        SymEntry *e = scope_find_entry(s, cn);
        if (e) return e;
    }
    return NULL;
}

SymEntry *sema_lookup_global(const SemaCtx *sc, const char *name) {
    const char *cn = sema_canon(sc, name);
    return scope_find_entry(sc->global_scope, cn);
}

Type *sema_make_ptr(SemaCtx *sc, Type *elem) {
    Type *t = type_new(sc->arena, TY_PTR);
    t->elem = elem ? elem : sc->ty_void;
    t->size = sc->ptr_bytes;
    t->align = sc->ptr_bytes;
    t->layout_done = true;
    return t;
}

Type *sema_make_array(SemaCtx *sc, Type *elem, int64_t lo, int64_t len) {
    Type *t = type_new(sc->arena, TY_ARRAY);
    t->elem = elem ? elem : sc->ty_i32;
    t->arr_lo = lo;
    t->arr_len = len > 0 ? len : 0;
    sema_compute_layout(sc, t);
    return t;
}

Type *sema_make_slice(SemaCtx *sc, Type *elem) {
    Type *t = type_new(sc->arena, TY_SLICE);
    t->elem = elem ? elem : sc->ty_u8;
    t->size = (uint64_t)sc->ptr_bytes * 2;
    t->align = sc->ptr_bytes;
    t->layout_done = true;
    return t;
}

static uint64_t align_up(uint64_t v, uint64_t a) {
    if (a <= 1) return v;
    return (v + (a - 1)) & ~(a - 1);
}

void sema_compute_layout(SemaCtx *sc, Type *ty) {
    if (!ty || ty->layout_done) return;
    if (sc->defer_layout && (ty->kind == TY_STRUCT || ty->kind == TY_UNION || ty->kind == TY_ARRAY)) {
        return;
    }
    ty->layout_done = true; /* break cycles */

    switch (ty->kind) {
    case TY_VOID:
        ty->size = 0; ty->align = 1; break;
    case TY_BOOL:
        ty->size = 1; ty->align = 1; break;
    case TY_INT:
        ty->size = (ty->bits + 7) / 8; ty->align = ty->size; break;
    case TY_IPTR:
    case TY_PTR:
    case TY_FUNC:
        ty->size = sc->ptr_bytes; ty->align = sc->ptr_bytes; break;
    case TY_FLOAT:
        ty->size = (ty->bits + 7) / 8; ty->align = ty->size; break;
    case TY_ENUM:
        if (ty->bits == 0) { ty->bits = 32; ty->is_signed = true; }
        ty->size = (ty->bits + 7) / 8; ty->align = ty->size; break;
    case TY_SLICE:
        ty->size = (uint64_t)sc->ptr_bytes * 2; ty->align = sc->ptr_bytes; break;
    case TY_STRING:
        if (sc->spec->policy.string_repr == STR_SLICE) {
            ty->size = (uint64_t)sc->ptr_bytes * 2;
            ty->align = sc->ptr_bytes;
        } else if (sc->spec->policy.string_repr == STR_PASCAL) {
            ty->size = 256;
            ty->align = 1;
        } else {
            ty->size = sc->ptr_bytes;
            ty->align = sc->ptr_bytes;
        }
        break;
    case TY_ARRAY:
        sema_compute_layout(sc, ty->elem);
        ty->align = ty->elem->align ? ty->elem->align : 1;
        ty->size = ty->elem->size * (uint64_t)(ty->arr_len > 0 ? ty->arr_len : 0);
        break;
    case TY_STRUCT: {
        uint64_t off = 0;
        uint64_t max_a = 1;
        for (uint32_t i = 0; i < ty->nfields; i++) {
            sema_compute_layout(sc, ty->fields[i].ty);
            uint64_t fa = ty->is_packed ? 1 : (ty->fields[i].ty->align ? ty->fields[i].ty->align : 1);
            off = align_up(off, fa);
            ty->fields[i].offset = off;
            off += ty->fields[i].ty->size;
            if (fa > max_a) max_a = fa;
        }
        ty->align = ty->is_packed ? 1 : max_a;
        ty->size = align_up(off, ty->align);
        break;
    }
    case TY_UNION: {
        uint64_t max_sz = 0;
        uint64_t max_a = 1;
        for (uint32_t i = 0; i < ty->nfields; i++) {
            sema_compute_layout(sc, ty->fields[i].ty);
            ty->fields[i].offset = 0;
            if (ty->fields[i].ty->size > max_sz) max_sz = ty->fields[i].ty->size;
            if (ty->fields[i].ty->align > max_a) max_a = ty->fields[i].ty->align;
        }
        ty->align = max_a;
        ty->size = align_up(max_sz, max_a);
        break;
    }
    }
}

static bool find_field_path_rec(SemaCtx *sc, Type *st, const char *canon_name,
                                FieldPath *out, uint32_t depth, uint64_t off_so_far, bool packed_so_far) {
    if (!st || (st->kind != TY_STRUCT && st->kind != TY_UNION) || depth >= 16) return false;
    sema_compute_layout(sc, st);
    bool pk = packed_so_far || st->is_packed;
    /* Pass 1: direct named fields */
    for (uint32_t i = 0; i < st->nfields; i++) {
        if (st->fields[i].name && st->fields[i].name[0] != '\0' &&
            sema_canon(sc, st->fields[i].name) == canon_name) {
            out->steps[depth].owner = st;
            out->steps[depth].field_idx = st->fields[i].index;
            out->depth = depth + 1;
            out->field_ty = st->fields[i].ty;
            out->byte_offset = off_so_far + st->fields[i].offset;
            out->any_packed = pk;
            return true;
        }
    }
    /* Pass 2: anonymous embedded struct/union fields (`name == ""`) */
    for (uint32_t i = 0; i < st->nfields; i++) {
        if ((!st->fields[i].name || st->fields[i].name[0] == '\0') &&
            st->fields[i].ty &&
            (st->fields[i].ty->kind == TY_STRUCT || st->fields[i].ty->kind == TY_UNION)) {
            out->steps[depth].owner = st;
            out->steps[depth].field_idx = st->fields[i].index;
            if (find_field_path_rec(sc, st->fields[i].ty, canon_name, out, depth + 1,
                                    off_so_far + st->fields[i].offset, pk)) {
                return true;
            }
        }
    }
    return false;
}

bool sema_find_field_path(SemaCtx *sc, Type *st, const char *name, FieldPath *out) {
    if (!st || !name || !name[0] || !out) return false;
    memset(out, 0, sizeof(*out));
    return find_field_path_rec(sc, st, sema_canon(sc, name), out, 0, 0, false);
}

Type *sema_resolve_unsized_array(SemaCtx *sc, Type *ty, const Node *init) {
    if (!ty || ty->kind != TY_ARRAY || !ty->is_unsized || !init) return ty;
    if (init->kind == NODE_ARRAY_LIT && init->nkids > 0 && init->kids[0] &&
        init->kids[0]->kind == NODE_LIST) {
        return sema_make_array(sc, ty->elem, 0, (int64_t)init->kids[0]->nkids);
    }
    if ((init->kind == NODE_LIT_STR || init->kind == NODE_STR) &&
        ty->elem && ty->elem->kind == TY_INT && ty->elem->bits == 8) {
        const Node *sn = (init->kind == NODE_LIT_STR && init->nkids > 0 && init->kids[0]) ? init->kids[0] : init;
        const char *s = sn->tag ? sn->tag : "";
        size_t slen = (sn->ival > 0) ? (size_t)sn->ival : strlen(s);
        return sema_make_array(sc, ty->elem, 0, (int64_t)(slen + 1));
    }
    return ty;
}

static bool sema_types_equal(const Type *a, const Type *b) {
    if (a == b) return true;
    if (!a || !b || a->kind != b->kind) return false;
    switch (a->kind) {
    case TY_VOID:
    case TY_BOOL:
    case TY_STRING:
        return true;
    case TY_INT:
    case TY_IPTR:
        return a->bits == b->bits && a->is_signed == b->is_signed;
    case TY_FLOAT:
        return a->bits == b->bits;
    case TY_PTR:
    case TY_SLICE:
        return sema_types_equal(a->elem, b->elem);
    case TY_ARRAY:
        return a->arr_lo == b->arr_lo && a->arr_len == b->arr_len && sema_types_equal(a->elem, b->elem);
    case TY_ENUM:
        return a->name && b->name && strcmp(a->name, b->name) == 0;
    case TY_STRUCT:
    case TY_UNION:
        if (a->name && b->name) return strcmp(a->name, b->name) == 0;
        if (a->is_packed != b->is_packed || a->nfields != b->nfields) return false;
        for (uint32_t i = 0; i < a->nfields; i++) {
            if (!a->fields[i].name || !b->fields[i].name ||
                strcmp(a->fields[i].name, b->fields[i].name) != 0) return false;
            if (!sema_types_equal(a->fields[i].ty, b->fields[i].ty)) return false;
        }
        return true;
    case TY_FUNC:
        if (a->nparams != b->nparams || a->cc != b->cc || a->is_varargs != b->is_varargs) return false;
        if (!sema_types_equal(a->ret, b->ret)) return false;
        for (uint32_t i = 0; i < a->nparams; i++) {
            if (a->params[i].by_ref != b->params[i].by_ref ||
                !sema_types_equal(a->params[i].ty, b->params[i].ty)) return false;
        }
        return true;
    }
    return false;
}

static Type *sema_register_anon_type(SemaCtx *sc, Type *cand, const char *prefix) {
    for (uint32_t i = 0; i < sc->n_anon_types; i++) {
        Type *ex = sc->anon_types[i];
        if (ex->kind != cand->kind || ex->is_packed != cand->is_packed ||
            ex->nfields != cand->nfields) continue;
        bool same = true;
        for (uint32_t k = 0; k < cand->nfields; k++) {
            if (!ex->fields[k].name || !cand->fields[k].name ||
                strcmp(ex->fields[k].name, cand->fields[k].name) != 0 ||
                !sema_types_equal(ex->fields[k].ty, cand->fields[k].ty)) {
                same = false;
                break;
            }
        }
        if (same) return ex;
    }
    cand->name = intern_fmt(&sc->spec->intern, "%s_%u", prefix, sc->n_anon_types);
    sema_compute_layout(sc, cand);
    if (sc->n_anon_types >= sc->cap_anon_types) {
        uint32_t ncap = sc->cap_anon_types ? sc->cap_anon_types * 2 : 16;
        Type **na = (Type **)boot_arena_alloc(sc->arena, sizeof(Type *) * ncap, _Alignof(Type *));
        if (sc->n_anon_types > 0) memcpy(na, sc->anon_types, sizeof(Type *) * sc->n_anon_types);
        sc->anon_types = na;
        sc->cap_anon_types = ncap;
    }
    sc->anon_types[sc->n_anon_types++] = cand;
    Scope *saved = sc->cur_scope;
    sc->cur_scope = sc->global_scope;
    sema_define(sc, cand->name, SYM_TYPE, cand);
    sc->cur_scope = saved;
    return cand;
}

Type *sema_resolve_type_node(SemaCtx *sc, const Node *tn) {
    if (!tn) return sc->ty_void;
    switch ((int)tn->kind) {
    case NODE_TY_VOID:
    case NODE_NONE:
        return sc->ty_void;
    case NODE_TY_BOOL:
        return sc->ty_bool;
    case NODE_TY_INT: {
        int64_t bits = (tn->nkids > 0 && tn->kids[0]) ? tn->kids[0]->ival : 32;
        bool is_s = true;
        if (tn->nkids > 1 && tn->kids[1] && tn->kids[1]->tag &&
            strcmp(tn->kids[1]->tag, "Unsigned") == 0) {
            is_s = false;
        }
        if (bits == 8)   return is_s ? sc->ty_i8   : sc->ty_u8;
        if (bits == 16)  return is_s ? sc->ty_i16  : sc->ty_u16;
        if (bits == 64)  return is_s ? sc->ty_i64  : sc->ty_u64;
        if (bits == 128) return is_s ? sc->ty_i128 : sc->ty_u128;
        return is_s ? sc->ty_i32 : sc->ty_u32;
    }
    case NODE_TY_IPTR: {
        bool is_s = true;
        if (tn->nkids > 0 && tn->kids[0] && tn->kids[0]->tag &&
            strcmp(tn->kids[0]->tag, "Unsigned") == 0) {
            is_s = false;
        }
        return is_s ? sc->ty_iptr_s : sc->ty_iptr_u;
    }
    case NODE_TY_FLOAT: {
        int64_t bits = (tn->nkids > 0 && tn->kids[0]) ? tn->kids[0]->ival : 64;
        if (bits == 16) return sc->ty_f16;
        return (bits == 32) ? sc->ty_f32 : sc->ty_f64;
    }
    case NODE_TY_PTR: {
        Type *elem = (tn->nkids > 0) ? sema_resolve_type_node(sc, tn->kids[0]) : sc->ty_void;
        return sema_make_ptr(sc, elem);
    }
    case NODE_TY_ARRAY: {
        Type *elem = (tn->nkids > 0) ? sema_resolve_type_node(sc, tn->kids[0]) : sc->ty_i32;
        if (tn->nkids < 2 || !tn->kids[1] || tn->kids[1]->kind == NODE_TY_INFER ||
            tn->kids[1]->kind == NODE_NONE) {
            Type *t = sema_make_array(sc, elem, 0, 0);
            t->is_unsized = true;
            return t;
        }
        int64_t len = 0;
        if (!sema_eval_const_int(sc, tn->kids[1], &len)) {
            sc->unresolved_array_bound = true;
        }
        return sema_make_array(sc, elem, 0, len);
    }
    case NODE_TY_ARRAY_RANGE: {
        Type *elem = (tn->nkids > 0) ? sema_resolve_type_node(sc, tn->kids[0]) : sc->ty_i32;
        int64_t lo = 0, hi = 0;
        if (tn->nkids > 1 && tn->kids[1]) {
            if (!sema_eval_const_int(sc, tn->kids[1], &lo)) {
                sc->unresolved_array_bound = true;
            }
        }
        if (tn->nkids > 2 && tn->kids[2]) {
            if (!sema_eval_const_int(sc, tn->kids[2], &hi)) {
                sc->unresolved_array_bound = true;
            }
        }
        int64_t len = (hi >= lo) ? (hi - lo + 1) : 0;
        return sema_make_array(sc, elem, lo, len);
    }
    case NODE_TY_SLICE: {
        Type *elem = (tn->nkids > 0) ? sema_resolve_type_node(sc, tn->kids[0]) : sc->ty_u8;
        return sema_make_slice(sc, elem);
    }
    case NODE_TY_STRING:
        return sc->ty_string;
    case NODE_TY_NAMED: {
        if (tn->nkids > 0 && tn->kids[0] && tn->kids[0]->tag) {
            SymEntry *e = sema_lookup(sc, tn->kids[0]->tag);
            if (e && e->kind == SYM_TYPE && e->ty) return e->ty;
        }
        return sc->ty_i32;
    }
    case NODE_QUAL: {
        const char *qnm = boot_mangle_name(sc->spec, tn);
        SymEntry *e = sema_lookup(sc, qnm);
        if (e && e->kind == SYM_TYPE && e->ty) return e->ty;
        return sc->ty_i32;
    }
    case NODE_TY_FUNC: {
        Type *ft = type_new(sc->arena, TY_FUNC);
        Node *ps = (tn->nkids > 0) ? tn->kids[0] : NULL;
        if (ps && ps->kind == NODE_LIST && ps->nkids > 0) {
            ft->nparams = ps->nkids;
            ft->params = (TypeParam *)boot_arena_alloc(sc->arena, sizeof(TypeParam) * ps->nkids, _Alignof(TypeParam));
            for (uint32_t i = 0; i < ps->nkids; i++) {
                Node *pr = ps->kids[i];
                if (pr && pr->kind == NODE_PARAM && pr->nkids >= 2) {
                    ft->params[i].name = pr->kids[0] ? pr->kids[0]->tag : "";
                    ft->params[i].ty = sema_resolve_type_node(sc, pr->kids[1]);
                    ft->params[i].by_ref = (pr->nkids > 2 && pr->kids[2] && pr->kids[2]->tag &&
                                            strcmp(pr->kids[2]->tag, "ByRef") == 0);
                } else {
                    ft->params[i].name = "";
                    ft->params[i].ty = sema_resolve_type_node(sc, pr);
                }
            }
        }
        ft->ret = (tn->nkids > 1) ? sema_resolve_type_node(sc, tn->kids[1]) : sc->ty_void;
        if (tn->nkids > 2 && tn->kids[2] && tn->kids[2]->tag) {
            if (strcmp(tn->kids[2]->tag, "C") == 0) ft->cc = CC_C;
            else if (strcmp(tn->kids[2]->tag, "Internal") == 0) ft->cc = CC_INTERNAL;
            else ft->cc = sc->spec->policy.default_cc;
        } else {
            ft->cc = sc->spec->policy.default_cc;
        }
        ft->size = sc->ptr_bytes;
        ft->align = sc->ptr_bytes;
        ft->layout_done = true;
        return ft;
    }
    case NODE_TY_TUPLE: {
        Node *els = (tn->nkids > 0) ? tn->kids[0] : NULL;
        uint32_t nf = (els && els->kind == NODE_LIST) ? els->nkids : 0;
        Type *tt = type_new(sc->arena, TY_STRUCT);
        tt->nfields = nf;
        tt->fields = (TypeField *)boot_arena_alloc(sc->arena, sizeof(TypeField) * (nf ? nf : 1), _Alignof(TypeField));
        for (uint32_t i = 0; i < nf; i++) {
            char fn[32];
            snprintf(fn, sizeof(fn), "_%u", i);
            tt->fields[i].name = intern_s(&sc->spec->intern, fn);
            tt->fields[i].ty = sema_resolve_type_node(sc, els->kids[i]);
            tt->fields[i].index = i;
        }
        return sema_register_anon_type(sc, tt, "__tuple");
    }
    case NODE_TY_STRUCT_ANON:
    case NODE_TY_UNION_ANON: {
        Node *fl = (tn->nkids > 0) ? tn->kids[0] : NULL;
        bool is_u = (tn->kind == NODE_TY_UNION_ANON);
        Type *st = type_new(sc->arena, is_u ? TY_UNION : TY_STRUCT);
        st->is_packed = (!is_u && tn->nkids > 1 && tn->kids[1] && tn->kids[1]->ival != 0);
        if (fl && fl->kind == NODE_LIST && fl->nkids > 0) {
            uint32_t nf = 0;
            for (uint32_t k = 0; k < fl->nkids; k++) {
                if (fl->kids[k] && fl->kids[k]->kind == NODE_FIELD_DECL) nf++;
            }
            st->nfields = nf;
            st->fields = (TypeField *)boot_arena_alloc(sc->arena, sizeof(TypeField) * (nf ? nf : 1), _Alignof(TypeField));
            uint32_t idx = 0;
            for (uint32_t k = 0; k < fl->nkids; k++) {
                Node *f = fl->kids[k];
                if (f && f->kind == NODE_FIELD_DECL && f->nkids >= 2) {
                    const char *fnm = (f->kids[0] && f->kids[0]->kind != NODE_NONE && f->kids[0]->tag)
                                      ? f->kids[0]->tag : "";
                    st->fields[idx].name = fnm;
                    st->fields[idx].ty = sema_resolve_type_node(sc, f->kids[1]);
                    st->fields[idx].index = idx;
                    idx++;
                }
            }
        }
        return sema_register_anon_type(sc, st, is_u ? "__anon_u" : "__anon_s");
    }
    case NODE_TY_TYPEOF:
        return (tn->nkids > 0 && tn->kids[0]) ? sema_infer_expr(sc, tn->kids[0]) : sc->ty_i32;
    case NODE_TY_INFER:
        return NULL;
    default:
        return sc->ty_i32;
    }
}

static uint32_t sema_int_type_bits(const Type *ty, uint32_t ptr_bytes) {
    if (!ty) return 32;
    if (ty->kind == TY_BOOL) return 8;
    if (ty->kind == TY_IPTR) return ptr_bytes ? ptr_bytes * 8 : 64;
    if (ty->kind == TY_INT || ty->kind == TY_ENUM) return ty->bits ? ty->bits : 32;
    return 32;
}

static bool sema_int_type_signed(const Type *ty) {
    if (!ty) return true;
    if (ty->kind == TY_BOOL) return false;
    if (ty->kind == TY_INT || ty->kind == TY_IPTR || ty->kind == TY_ENUM) return ty->is_signed;
    return true;
}

int64_t sema_trunc_int_to_type(int64_t v, const Type *ty, uint32_t ptr_bytes) {
    if (!ty) return v;
    if (ty->kind == TY_BOOL) return v ? 1 : 0;
    if (ty->kind == TY_INT || ty->kind == TY_IPTR || ty->kind == TY_ENUM) {
        uint32_t bits = sema_int_type_bits(ty, ptr_bytes);
        bool is_s = sema_int_type_signed(ty);
        if (bits == 8)  return is_s ? (int64_t)(int8_t)v  : (int64_t)(uint8_t)v;
        if (bits == 16) return is_s ? (int64_t)(int16_t)v : (int64_t)(uint16_t)v;
        if (bits == 32) return is_s ? (int64_t)(int32_t)v : (int64_t)(uint32_t)v;
    }
    return v;
}

static uint64_t sema_mask_u64(int64_t v, uint32_t bits) {
    if (bits >= 64) return (uint64_t)v;
    return (uint64_t)v & ((1ULL << bits) - 1ULL);
}

static Type *sema_int_lit_type(const SemaCtx *sc, const Node *n) {
    const Node *ivn = (n->kind == NODE_INT) ? n : ((n->nkids > 0) ? n->kids[0] : NULL);
    int64_t v = ivn ? ivn->ival : 0;
    if (n->is_unsigned_lit || (ivn && ivn->is_unsigned_lit)) return sc->ty_u64;
    return (v > INT32_MAX || v < INT32_MIN) ? sc->ty_i64 : sc->ty_i32;
}

static Type *sema_const_expr_type(SemaCtx *sc, const Node *n) {
    if (!n) return sc->ty_i32;
    switch ((int)n->kind) {
    case NODE_INT:
    case NODE_LIT_INT:
        return sema_int_lit_type(sc, n);
    case NODE_BOOL:
    case NODE_LIT_BOOL:
        return sc->ty_bool;
    case NODE_LIT_CHAR:
    case NODE_LIT_STR:
        return sc->ty_u8;
    case NODE_FLOAT:
    case NODE_LIT_FLOAT:
        return sc->ty_f64;
    case NODE_IDENT:
        if (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
            SymEntry *e = sema_lookup(sc, n->kids[0]->tag);
            if (e && e->ty) return e->ty;
        }
        return sc->ty_i32;
    case NODE_FIELD:
        if (n->nkids >= 2 && n->kids[0] && n->kids[0]->kind == NODE_IDENT &&
            n->kids[0]->nkids > 0 && n->kids[0]->kids[0] && n->kids[0]->kids[0]->tag) {
            SymEntry *te = sema_lookup(sc, n->kids[0]->kids[0]->tag);
            if (te && te->kind == SYM_TYPE && te->ty && te->ty->kind == TY_ENUM) return te->ty;
        }
        return sc->ty_i32;
    case NODE_QUAL:
        if (n->nkids >= 2 && n->kids[0] && n->kids[0]->tag) {
            SymEntry *te = sema_lookup(sc, n->kids[0]->tag);
            if (te && te->kind == SYM_TYPE && te->ty && te->ty->kind == TY_ENUM) return te->ty;
        }
        return sc->ty_i32;
    case NODE_CAST:
    case NODE_BITCAST:
        return (n->nkids > 0 && n->kids[0]) ? sema_resolve_type_node(sc, n->kids[0]) : sc->ty_i32;
    case NODE_SIZEOF:
    case NODE_ALIGNOF:
    case NODE_OFFSETOF:
        return sc->ty_i64;
    case NODE_TERNARY: {
        Type *tt = (n->nkids > 1) ? sema_const_expr_type(sc, n->kids[1]) : sc->ty_i32;
        Type *et = (n->nkids > 2) ? sema_const_expr_type(sc, n->kids[2]) : sc->ty_i32;
        if (tt == et) return tt;
        return sema_common_arith_type(sc, tt, et);
    }
    case NODE_UNOP: {
        const char *op = (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) ? n->kids[0]->tag : "";
        Type *rt = (n->nkids > 1) ? sema_const_expr_type(sc, n->kids[1]) : sc->ty_i32;
        if (strcmp(op, "LogNot") == 0) {
            if (sc->spec->policy.logical_ops == LOG_TRUTHY || (rt && rt->kind == TY_BOOL)) {
                return sc->ty_bool;
            }
            return rt;
        }
        return rt;
    }
    case NODE_BINOP: {
        const char *op = (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) ? n->kids[0]->tag : "";
        Type *lt = (n->nkids > 1) ? sema_const_expr_type(sc, n->kids[1]) : sc->ty_i32;
        Type *rt = (n->nkids > 2) ? sema_const_expr_type(sc, n->kids[2]) : sc->ty_i32;
        if (strcmp(op, "Eq") == 0 || strcmp(op, "Ne") == 0 ||
            strcmp(op, "Lt") == 0 || strcmp(op, "Le") == 0 ||
            strcmp(op, "Gt") == 0 || strcmp(op, "Ge") == 0) {
            return sc->ty_bool;
        }
        if (strcmp(op, "LogAnd") == 0 || strcmp(op, "LogOr") == 0) {
            if (sc->spec->policy.logical_ops == LOG_TRUTHY ||
                (lt && lt->kind == TY_BOOL && rt && rt->kind == TY_BOOL)) {
                return sc->ty_bool;
            }
            return sema_common_arith_type(sc, lt, rt);
        }
        if (strcmp(op, "FDiv") == 0) return sc->ty_f64;
        return sema_common_arith_type(sc, lt, rt);
    }
    default:
        return sc->ty_i32;
    }
}

static bool sema_type_is_int_like(const Type *ty) {
    return ty && (ty->kind == TY_INT || ty->kind == TY_IPTR || ty->kind == TY_ENUM || ty->kind == TY_BOOL);
}

static bool sema_int_width_foldable(const Type *ty, uint32_t ptr_bytes) {
    if (!ty || ty->kind == TY_BOOL) return true;
    if (ty->kind == TY_INT || ty->kind == TY_IPTR || ty->kind == TY_ENUM) {
        uint32_t bits = sema_int_type_bits(ty, ptr_bytes);
        return bits > 0 && bits <= 64;
    }
    return true;
}

static bool sema_int_binop_overflows(const char *op, uint32_t bits, bool is_s,
                                     int64_t l, int64_t r, uint64_t ul, uint64_t ur) {
    uint64_t mask = (bits == 64) ? UINT64_MAX : ((1ULL << bits) - 1ULL);
    int64_t min_v = (bits == 64) ? INT64_MIN : -(1LL << (bits - 1u));
    int64_t max_v = (bits == 64) ? INT64_MAX : ((1LL << (bits - 1u)) - 1LL);

    if (strcmp(op, "Add") == 0 || strcmp(op, "AddTrap") == 0) {
        if (is_s) {
            if (r > 0 && l > max_v - r) return true;
            if (r < 0 && l < min_v - r) return true;
            return false;
        }
        return (ul > mask - ur);
    }
    if (strcmp(op, "Sub") == 0 || strcmp(op, "SubTrap") == 0) {
        if (is_s) {
            if (r < 0 && l > max_v + r) return true;
            if (r > 0 && l < min_v + r) return true;
            return false;
        }
        return (ul < ur);
    }
    if (strcmp(op, "Mul") == 0 || strcmp(op, "MulTrap") == 0) {
        if (is_s) {
            if (l == 0 || r == 0) return false;
            bool neg = (l < 0) != (r < 0);
            uint64_t al = (l < 0) ? (0ULL - (uint64_t)l) : (uint64_t)l;
            uint64_t ar = (r < 0) ? (0ULL - (uint64_t)r) : (uint64_t)r;
            uint64_t limit = neg ? (0ULL - (uint64_t)min_v) : (uint64_t)max_v;
            return (al > limit / ar);
        }
        if (ul == 0 || ur == 0) return false;
        return (ul > mask / ur);
    }
    return false;
}

static int64_t sema_float_to_int_sat(double fv, const Type *dst, uint32_t ptr_bytes) {
    if (dst && dst->kind == TY_BOOL) return (fv != 0.0) ? 1 : 0;
    if (isnan(fv)) return 0;
    uint32_t bits = sema_int_type_bits(dst, ptr_bytes);
    if (bits == 0 || bits > 64) return 0;
    bool is_s = sema_int_type_signed(dst);
    if (is_s) {
        if (bits == 64) {
            if (fv >= 9223372036854775808.0) return INT64_MAX;
            if (fv <= -9223372036854775808.0) return INT64_MIN;
            return (int64_t)fv;
        }
        int64_t lo = -(1LL << (bits - 1u));
        int64_t hi = (1LL << (bits - 1u)) - 1LL;
        if (fv >= (double)hi) return hi;
        if (fv <= (double)lo) return lo;
        return sema_trunc_int_to_type((int64_t)fv, dst, ptr_bytes);
    } else {
        if (fv <= 0.0) return 0;
        if (bits == 64) {
            if (fv >= 18446744073709551616.0) return (int64_t)UINT64_MAX;
            return (int64_t)(uint64_t)fv;
        }
        uint64_t hi = (1ULL << bits) - 1ULL;
        if (fv >= (double)hi) return (int64_t)hi;
        return sema_trunc_int_to_type((int64_t)(uint64_t)fv, dst, ptr_bytes);
    }
}

static bool sema_eval_const_cond(SemaCtx *sc, const Node *n, bool *out) {
    Type *ct = sema_const_expr_type(sc, n);
    if (ct && ct->kind == TY_FLOAT) {
        double fv = 0.0;
        if (!sema_eval_const_float(sc, n, &fv)) return false;
        *out = (fv != 0.0);
        return true;
    }
    int64_t iv = 0;
    if (!sema_eval_const_int(sc, n, &iv)) return false;
    *out = (iv != 0);
    return true;
}

bool sema_eval_const_int(SemaCtx *sc, const Node *n, int64_t *out) {
    if (!n) return false;
    switch ((int)n->kind) {
    case NODE_INT:
    case NODE_BOOL:
        *out = n->ival;
        return true;
    case NODE_LIT_INT:
    case NODE_LIT_CHAR:
    case NODE_LIT_BOOL:
        if (n->nkids > 0 && n->kids[0]) {
            *out = n->kids[0]->ival;
            return true;
        }
        return false;
    case NODE_LIT_STR:
        if (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
            const char *s = n->kids[0]->tag;
            if (s[0] != '\0' && s[1] == '\0') {
                *out = (int64_t)(unsigned char)s[0];
                return true;
            }
        }
        return false;
    case NODE_IDENT:
        if (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
            SymEntry *e = sema_lookup(sc, n->kids[0]->tag);
            if (e && e->has_const_val) {
                if (e->kind == SYM_ENUM_VAL) {
                    *out = e->const_ival;
                    return true;
                }
                if (e->kind == SYM_CONST && sema_type_is_int_like(e->ty) &&
                    sema_int_width_foldable(e->ty, sc->ptr_bytes)) {
                    *out = e->const_ival;
                    return true;
                }
            }
        }
        return false;
    case NODE_FIELD:
        if (n->nkids >= 2 && n->kids[0] && n->kids[0]->kind == NODE_IDENT &&
            n->kids[0]->nkids > 0 && n->kids[0]->kids[0] && n->kids[0]->kids[0]->tag &&
            n->kids[1] && n->kids[1]->tag) {
            SymEntry *te = sema_lookup(sc, n->kids[0]->kids[0]->tag);
            if (te && te->kind == SYM_TYPE && te->ty && te->ty->kind == TY_ENUM) {
                const char *cin = sema_canon(sc, n->kids[1]->tag);
                for (uint32_t i = 0; i < te->ty->n_enum_items; i++) {
                    if (sema_canon(sc, te->ty->enum_items[i].name) == cin) {
                        *out = te->ty->enum_items[i].val;
                        return true;
                    }
                }
            }
        }
        return false;
    case NODE_QUAL:
        if (n->nkids >= 2 && n->kids[0] && n->kids[0]->tag && n->kids[1] && n->kids[1]->tag) {
            SymEntry *te = sema_lookup(sc, n->kids[0]->tag);
            if (te && te->kind == SYM_TYPE && te->ty && te->ty->kind == TY_ENUM) {
                const char *cin = sema_canon(sc, n->kids[1]->tag);
                for (uint32_t i = 0; i < te->ty->n_enum_items; i++) {
                    if (sema_canon(sc, te->ty->enum_items[i].name) == cin) {
                        *out = te->ty->enum_items[i].val;
                        return true;
                    }
                }
            }
        }
        return false;
    case NODE_CAST: {
        if (n->nkids < 2) return false;
        Type *dst = sema_resolve_type_node(sc, n->kids[0]);
        Type *src_ty = sema_const_expr_type(sc, n->kids[1]);
        if (!dst || !sema_int_width_foldable(dst, sc->ptr_bytes)) return false;
        if (src_ty && !sema_int_width_foldable(src_ty, sc->ptr_bytes)) return false;
        if (src_ty && src_ty->kind == TY_FLOAT) {
            double fv = 0.0;
            if (!sema_eval_const_float(sc, n->kids[1], &fv)) return false;
            *out = sema_float_to_int_sat(fv, dst, sc->ptr_bytes);
            return true;
        }
        int64_t v = 0;
        if (!sema_eval_const_int(sc, n->kids[1], &v)) return false;
        *out = sema_trunc_int_to_type(v, dst, sc->ptr_bytes);
        return true;
    }
    case NODE_TERNARY: {
        bool c = false;
        if (n->nkids < 3 || !sema_eval_const_cond(sc, n->kids[0], &c)) return false;
        return sema_eval_const_int(sc, c ? n->kids[1] : n->kids[2], out);
    }
    case NODE_UNOP: {
        if (n->nkids < 2 || !n->kids[0] || !n->kids[0]->tag) return false;
        const char *op = n->kids[0]->tag;
        Type *rt = sema_const_expr_type(sc, n->kids[1]);
        if (rt && !sema_int_width_foldable(rt, sc->ptr_bytes)) return false;
        if (strcmp(op, "LogNot") == 0) {
            if (sc->spec->policy.logical_ops == LOG_TRUTHY || (rt && rt->kind == TY_BOOL)) {
                bool cv = false;
                if (!sema_eval_const_cond(sc, n->kids[1], &cv)) return false;
                *out = cv ? 0 : 1;
                return true;
            }
            int64_t v = 0;
            if (!sema_eval_const_int(sc, n->kids[1], &v)) return false;
            *out = sema_trunc_int_to_type((int64_t)(~(uint64_t)v), rt, sc->ptr_bytes);
            return true;
        }
        int64_t v = 0;
        if (!sema_eval_const_int(sc, n->kids[1], &v)) return false;
        if (strcmp(op, "Neg") == 0) {
            uint32_t bits = sema_int_type_bits(rt, sc->ptr_bytes);
            if (bits == 0 || bits > 64) return false;
            int64_t tv = sema_trunc_int_to_type(v, rt, sc->ptr_bytes);
            if (sema_int_type_signed(rt) && sc->spec->policy.int_overflow == OVF_TRAP) {
                int64_t min_v = (bits == 64) ? INT64_MIN : -(1LL << (bits - 1u));
                if (tv == min_v) return false;
            }
            *out = sema_trunc_int_to_type((int64_t)(0ULL - (uint64_t)tv), rt, sc->ptr_bytes);
            return true;
        }
        if (strcmp(op, "Pos") == 0) {
            *out = sema_trunc_int_to_type(v, rt, sc->ptr_bytes);
            return true;
        }
        if (strcmp(op, "BitNot") == 0) {
            *out = sema_trunc_int_to_type((int64_t)(~(uint64_t)v), rt, sc->ptr_bytes);
            return true;
        }
        return false;
    }
    case NODE_BINOP: {
        if (n->nkids < 3 || !n->kids[0] || !n->kids[0]->tag) return false;
        const char *op = n->kids[0]->tag;
        Type *lt = sema_const_expr_type(sc, n->kids[1]);
        Type *rt = sema_const_expr_type(sc, n->kids[2]);

        /* Short-circuit LogAnd / LogOr when Bool operands or Truthy policy */
        if ((strcmp(op, "LogAnd") == 0 || strcmp(op, "LogOr") == 0) &&
            (sc->spec->policy.logical_ops == LOG_TRUTHY ||
             (lt && lt->kind == TY_BOOL && rt && rt->kind == TY_BOOL))) {
            bool is_and = (strcmp(op, "LogAnd") == 0);
            bool lv = false;
            if (!sema_eval_const_cond(sc, n->kids[1], &lv)) return false;
            if (is_and && !lv) { *out = 0; return true; }
            if (!is_and && lv) { *out = 1; return true; }
            bool rv = false;
            if (!sema_eval_const_cond(sc, n->kids[2], &rv)) return false;
            *out = rv ? 1 : 0;
            return true;
        }

        Type *ct = sema_common_arith_type(sc, lt, rt);

        /* Float comparisons evaluate to Bool (int 0/1) */
        if (ct && ct->kind == TY_FLOAT) {
            if (strcmp(op, "Eq") == 0 || strcmp(op, "Ne") == 0 ||
                strcmp(op, "Lt") == 0 || strcmp(op, "Le") == 0 ||
                strcmp(op, "Gt") == 0 || strcmp(op, "Ge") == 0) {
                double lf = 0.0, rf = 0.0;
                if (!sema_eval_const_float(sc, n->kids[1], &lf) ||
                    !sema_eval_const_float(sc, n->kids[2], &rf)) return false;
                if (ct->bits == 32) {
                    lf = (double)(float)lf;
                    rf = (double)(float)rf;
                }
                if (strcmp(op, "Eq") == 0) { *out = (lf == rf) ? 1 : 0; return true; }
                if (strcmp(op, "Ne") == 0) { *out = (lf != rf) ? 1 : 0; return true; }
                if (strcmp(op, "Lt") == 0) { *out = (lf < rf) ? 1 : 0; return true; }
                if (strcmp(op, "Le") == 0) { *out = (lf <= rf) ? 1 : 0; return true; }
                if (strcmp(op, "Gt") == 0) { *out = (lf > rf) ? 1 : 0; return true; }
                if (strcmp(op, "Ge") == 0) { *out = (lf >= rf) ? 1 : 0; return true; }
            }
            return false;
        }

        if (!sema_int_width_foldable(lt, sc->ptr_bytes) ||
            !sema_int_width_foldable(rt, sc->ptr_bytes) ||
            !sema_int_width_foldable(ct, sc->ptr_bytes)) {
            return false;
        }

        int64_t l_raw = 0, r_raw = 0;
        if (!sema_eval_const_int(sc, n->kids[1], &l_raw) ||
            !sema_eval_const_int(sc, n->kids[2], &r_raw)) return false;

        uint32_t bits = sema_int_type_bits(ct, sc->ptr_bytes);
        if (bits == 0 || bits > 64) return false;
        bool is_s = sema_int_type_signed(ct);
        int64_t l = sema_trunc_int_to_type(l_raw, ct, sc->ptr_bytes);
        int64_t r = sema_trunc_int_to_type(r_raw, ct, sc->ptr_bytes);
        uint64_t ul = sema_mask_u64(l, bits);
        uint64_t ur = sema_mask_u64(r, bits);

        if (strcmp(op, "Add") == 0 || strcmp(op, "AddWrap") == 0 || strcmp(op, "AddTrap") == 0) {
            bool trap = (strcmp(op, "AddTrap") == 0) ||
                        (strcmp(op, "Add") == 0 && sc->spec->policy.int_overflow == OVF_TRAP);
            if (trap && sema_int_binop_overflows(op, bits, is_s, l, r, ul, ur)) return false;
            *out = sema_trunc_int_to_type((int64_t)(ul + ur), ct, sc->ptr_bytes);
            return true;
        }
        if (strcmp(op, "Sub") == 0 || strcmp(op, "SubWrap") == 0 || strcmp(op, "SubTrap") == 0) {
            bool trap = (strcmp(op, "SubTrap") == 0) ||
                        (strcmp(op, "Sub") == 0 && sc->spec->policy.int_overflow == OVF_TRAP);
            if (trap && sema_int_binop_overflows(op, bits, is_s, l, r, ul, ur)) return false;
            *out = sema_trunc_int_to_type((int64_t)(ul - ur), ct, sc->ptr_bytes);
            return true;
        }
        if (strcmp(op, "Mul") == 0 || strcmp(op, "MulWrap") == 0 || strcmp(op, "MulTrap") == 0) {
            bool trap = (strcmp(op, "MulTrap") == 0) ||
                        (strcmp(op, "Mul") == 0 && sc->spec->policy.int_overflow == OVF_TRAP);
            if (trap && sema_int_binop_overflows(op, bits, is_s, l, r, ul, ur)) return false;
            *out = sema_trunc_int_to_type((int64_t)(ul * ur), ct, sc->ptr_bytes);
            return true;
        }
        if (strcmp(op, "Div") == 0) {
            if (ur == 0) return false;
            if (is_s) {
                int64_t min_v = (bits == 64) ? INT64_MIN : -(1LL << (bits - 1u));
                if (l == min_v && r == -1) {
                    if (sc->spec->policy.int_div == OVF_WRAP) {
                        *out = min_v;
                        return true;
                    }
                    return false;
                }
                *out = sema_trunc_int_to_type(l / r, ct, sc->ptr_bytes);
            } else {
                *out = sema_trunc_int_to_type((int64_t)(ul / ur), ct, sc->ptr_bytes);
            }
            return true;
        }
        if (strcmp(op, "Rem") == 0) {
            if (ur == 0) return false;
            if (is_s) {
                int64_t min_v = (bits == 64) ? INT64_MIN : -(1LL << (bits - 1u));
                if (l == min_v && r == -1) {
                    if (sc->spec->policy.int_div == OVF_WRAP) {
                        *out = 0;
                        return true;
                    }
                    return false;
                }
                *out = sema_trunc_int_to_type(l % r, ct, sc->ptr_bytes);
            } else {
                *out = sema_trunc_int_to_type((int64_t)(ul % ur), ct, sc->ptr_bytes);
            }
            return true;
        }
        if (strcmp(op, "BitAnd") == 0 || strcmp(op, "LogAnd") == 0) {
            *out = sema_trunc_int_to_type((int64_t)(ul & ur), ct, sc->ptr_bytes);
            return true;
        }
        if (strcmp(op, "BitOr") == 0 || strcmp(op, "LogOr") == 0) {
            *out = sema_trunc_int_to_type((int64_t)(ul | ur), ct, sc->ptr_bytes);
            return true;
        }
        if (strcmp(op, "BitXor") == 0) {
            *out = sema_trunc_int_to_type((int64_t)(ul ^ ur), ct, sc->ptr_bytes);
            return true;
        }
        if (strcmp(op, "Shl") == 0 || strcmp(op, "Shr") == 0 || strcmp(op, "ShrU") == 0) {
            uint32_t sh = 0;
            if (sc->spec->policy.shift_oob == SHIFT_MASK) {
                sh = (uint32_t)(ur & (uint64_t)(bits - 1u));
            } else {
                if (ur >= (uint64_t)bits) return false;
                sh = (uint32_t)ur;
            }
            if (strcmp(op, "Shl") == 0) {
                uint64_t shifted = (sh == 0) ? ul : (ul << sh);
                *out = sema_trunc_int_to_type((int64_t)shifted, ct, sc->ptr_bytes);
                return true;
            }
            if (strcmp(op, "Shr") == 0 && is_s) {
                int64_t res_s = l;
                if (sh > 0) {
                    if (l < 0) {
                        res_s = (int64_t)(((uint64_t)l >> sh) | (~0ULL << (64u - sh)));
                    } else {
                        res_s = (int64_t)((uint64_t)l >> sh);
                    }
                }
                *out = sema_trunc_int_to_type(res_s, ct, sc->ptr_bytes);
                return true;
            }
            uint64_t shifted = (sh == 0) ? ul : (ul >> sh);
            *out = sema_trunc_int_to_type((int64_t)shifted, ct, sc->ptr_bytes);
            return true;
        }
        if (strcmp(op, "RotL") == 0) {
            uint32_t sh = (uint32_t)(ur & (uint64_t)(bits - 1u));
            uint64_t rot = (sh == 0) ? ul : ((ul << sh) | (ul >> (bits - sh)));
            *out = sema_trunc_int_to_type((int64_t)rot, ct, sc->ptr_bytes);
            return true;
        }
        if (strcmp(op, "RotR") == 0) {
            uint32_t sh = (uint32_t)(ur & (uint64_t)(bits - 1u));
            uint64_t rot = (sh == 0) ? ul : ((ul >> sh) | (ul << (bits - sh)));
            *out = sema_trunc_int_to_type((int64_t)rot, ct, sc->ptr_bytes);
            return true;
        }
        if (strcmp(op, "Min") == 0) {
            *out = is_s ? ((l < r) ? l : r)
                        : sema_trunc_int_to_type((int64_t)((ul < ur) ? ul : ur), ct, sc->ptr_bytes);
            return true;
        }
        if (strcmp(op, "Max") == 0) {
            *out = is_s ? ((l > r) ? l : r)
                        : sema_trunc_int_to_type((int64_t)((ul > ur) ? ul : ur), ct, sc->ptr_bytes);
            return true;
        }
        if (strcmp(op, "Eq") == 0) { *out = (ul == ur) ? 1 : 0; return true; }
        if (strcmp(op, "Ne") == 0) { *out = (ul != ur) ? 1 : 0; return true; }
        if (strcmp(op, "Lt") == 0) { *out = (is_s ? (l < r)  : (ul < ur))  ? 1 : 0; return true; }
        if (strcmp(op, "Le") == 0) { *out = (is_s ? (l <= r) : (ul <= ur)) ? 1 : 0; return true; }
        if (strcmp(op, "Gt") == 0) { *out = (is_s ? (l > r)  : (ul > ur))  ? 1 : 0; return true; }
        if (strcmp(op, "Ge") == 0) { *out = (is_s ? (l >= r) : (ul >= ur)) ? 1 : 0; return true; }
        return false;
    }
    case NODE_SIZEOF:
    case NODE_ALIGNOF: {
        if (!sc->types_ready) return false;
        if (n->nkids > 0 && n->kids[0]) {
            Type *t = NULL;
            if (n->kids[0]->kind >= NODE_TY_VOID && n->kids[0]->kind <= NODE_TY_INFER) {
                t = sema_resolve_type_node(sc, n->kids[0]);
            } else if (n->kids[0]->kind == NODE_IDENT && n->kids[0]->nkids > 0) {
                SymEntry *e = sema_lookup(sc, n->kids[0]->kids[0]->tag);
                if (e) t = e->ty;
            }
            if (t) {
                if (!t->layout_done) {
                    bool saved_defer = sc->defer_layout;
                    sc->defer_layout = false;
                    sema_compute_layout(sc, t);
                    sc->defer_layout = saved_defer;
                }
                if (!t->layout_done) return false;
                *out = (int64_t)(n->kind == NODE_ALIGNOF ? t->align : t->size);
                return true;
            }
        }
        return false;
    }
    case NODE_OFFSETOF: {
        if (!sc->types_ready) return false;
        if (n->nkids >= 2 && n->kids[0] && n->kids[1] && n->kids[1]->tag) {
            Type *t = NULL;
            if (n->kids[0]->kind >= NODE_TY_VOID && n->kids[0]->kind <= NODE_TY_INFER) {
                t = sema_resolve_type_node(sc, n->kids[0]);
            } else if (n->kids[0]->kind == NODE_IDENT && n->kids[0]->nkids > 0) {
                SymEntry *e = sema_lookup(sc, n->kids[0]->kids[0]->tag);
                if (e) t = e->ty;
            } else if (n->kids[0]->kind == NODE_STR && n->kids[0]->tag) {
                SymEntry *e = sema_lookup(sc, n->kids[0]->tag);
                if (e) t = e->ty;
            }
            if (t) {
                bool saved_defer = sc->defer_layout;
                sc->defer_layout = false;
                FieldPath fp;
                bool found = sema_find_field_path(sc, t, n->kids[1]->tag, &fp);
                sc->defer_layout = saved_defer;
                if (found) {
                    *out = (int64_t)fp.byte_offset;
                    return true;
                }
            }
        }
        return false;
    }
    default:
        return false;
    }
}

static double sema_int_to_float_val(int64_t iv, const Type *ty, uint32_t target_bits) {
    bool is_u = (ty && !sema_int_type_signed(ty));
    if (target_bits == 32) {
        float fv = is_u ? (float)(uint64_t)iv : (float)iv;
        return (double)fv;
    }
    return is_u ? (double)(uint64_t)iv : (double)iv;
}

bool sema_eval_const_float_as(SemaCtx *sc, const Node *n, uint32_t target_bits, double *out) {
    if (!n || n->kind == NODE_NONE) { *out = 0.0; return true; }
    switch ((int)n->kind) {
    case NODE_LIT_FLOAT:
        if (n->nkids > 0 && n->kids[0]) {
            double v = n->kids[0]->fval;
            *out = (target_bits == 32) ? (double)(float)v : v;
            return true;
        }
        return false;
    case NODE_FLOAT: {
        double v = n->fval;
        *out = (target_bits == 32) ? (double)(float)v : v;
        return true;
    }
    case NODE_IDENT:
        if (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
            SymEntry *se = sema_lookup(sc, n->kids[0]->tag);
            if (se && se->kind == SYM_CONST && se->has_const_val && se->ty) {
                if (se->ty->kind == TY_FLOAT) {
                    double v = se->const_fval;
                    *out = (target_bits == 32) ? (double)(float)v : v;
                    return true;
                }
                if (sema_type_is_int_like(se->ty) && sema_int_width_foldable(se->ty, sc->ptr_bytes)) {
                    *out = sema_int_to_float_val(se->const_ival, se->ty, target_bits);
                    return true;
                }
            }
            if (se && se->kind == SYM_ENUM_VAL && se->has_const_val) {
                *out = sema_int_to_float_val(se->const_ival, se->ty, target_bits);
                return true;
            }
        }
        return false;
    case NODE_CAST: {
        if (n->nkids < 2) return false;
        Type *dst = sema_resolve_type_node(sc, n->kids[0]);
        Type *src_ty = sema_const_expr_type(sc, n->kids[1]);
        double v = 0.0;
        if (src_ty && src_ty->kind == TY_FLOAT) {
            if (!sema_eval_const_float(sc, n->kids[1], &v)) return false;
            if (dst && dst->kind == TY_FLOAT && dst->bits == 32) v = (double)(float)v;
        } else {
            int64_t iv = 0;
            if (!sema_eval_const_int(sc, n->kids[1], &iv)) return false;
            uint32_t conv_bits = (dst && dst->kind == TY_FLOAT) ? dst->bits : 64;
            v = sema_int_to_float_val(iv, src_ty, conv_bits);
        }
        if (dst && sema_type_is_int_like(dst)) {
            if (!sema_int_width_foldable(dst, sc->ptr_bytes)) return false;
            int64_t iv = sema_float_to_int_sat(v, dst, sc->ptr_bytes);
            v = sema_int_to_float_val(iv, dst, target_bits);
        } else if (target_bits == 32) {
            v = (double)(float)v;
        }
        *out = v;
        return true;
    }
    case NODE_TERNARY: {
        bool c = false;
        if (n->nkids < 3 || !sema_eval_const_cond(sc, n->kids[0], &c)) return false;
        return sema_eval_const_float_as(sc, c ? n->kids[1] : n->kids[2], target_bits, out);
    }
    case NODE_UNOP: {
        if (n->nkids < 2 || !n->kids[0] || !n->kids[0]->tag) return false;
        const char *op = n->kids[0]->tag;
        Type *rt = sema_const_expr_type(sc, n->kids[1]);
        if (rt && rt->kind == TY_FLOAT) {
            double sub = 0.0;
            if (!sema_eval_const_float(sc, n->kids[1], &sub)) return false;
            double v = 0.0;
            if (strcmp(op, "Neg") == 0) {
                v = (rt->bits == 32) ? (double)(-(float)sub) : -sub;
            } else if (strcmp(op, "Pos") == 0) {
                v = (rt->bits == 32) ? (double)(float)sub : sub;
            } else {
                return false;
            }
            *out = (target_bits == 32) ? (double)(float)v : v;
            return true;
        }
        int64_t iv = 0;
        if (sema_eval_const_int(sc, n, &iv)) {
            *out = sema_int_to_float_val(iv, sema_const_expr_type(sc, n), target_bits);
            return true;
        }
        return false;
    }
    case NODE_BINOP: {
        if (n->nkids < 3 || !n->kids[0] || !n->kids[0]->tag) return false;
        const char *op = n->kids[0]->tag;
        Type *lt = sema_const_expr_type(sc, n->kids[1]);
        Type *rt = sema_const_expr_type(sc, n->kids[2]);
        Type *ct = (strcmp(op, "FDiv") == 0) ? sc->ty_f64 : sema_common_arith_type(sc, lt, rt);
        if (!ct || ct->kind != TY_FLOAT) {
            int64_t iv = 0;
            if (!sema_eval_const_int(sc, n, &iv)) return false;
            *out = sema_int_to_float_val(iv, sema_const_expr_type(sc, n), target_bits);
            return true;
        }
        bool is_f32 = (ct->bits == 32);
        double lf = 0.0, rf = 0.0;
        if (!sema_eval_const_float_as(sc, n->kids[1], ct->bits, &lf) ||
            !sema_eval_const_float_as(sc, n->kids[2], ct->bits, &rf)) return false;
        double v = 0.0;
        if (strcmp(op, "Add") == 0) {
            v = is_f32 ? (double)((float)lf + (float)rf) : (lf + rf);
        } else if (strcmp(op, "Sub") == 0) {
            v = is_f32 ? (double)((float)lf - (float)rf) : (lf - rf);
        } else if (strcmp(op, "Mul") == 0) {
            v = is_f32 ? (double)((float)lf * (float)rf) : (lf * rf);
        } else if (strcmp(op, "Div") == 0 || strcmp(op, "FDiv") == 0) {
            v = is_f32 ? (double)((float)lf / (float)rf) : (lf / rf);
        } else if (strcmp(op, "Rem") == 0) {
            v = is_f32 ? (double)(float)fmod((double)(float)lf, (double)(float)rf) : fmod(lf, rf);
        } else if (strcmp(op, "Min") == 0) {
            v = is_f32 ? (double)fminf((float)lf, (float)rf) : fmin(lf, rf);
        } else if (strcmp(op, "Max") == 0) {
            v = is_f32 ? (double)fmaxf((float)lf, (float)rf) : fmax(lf, rf);
        } else {
            return false;
        }
        *out = (target_bits == 32) ? (double)(float)v : v;
        return true;
    }
    default: {
        int64_t iv = 0;
        if (sema_eval_const_int(sc, n, &iv)) {
            *out = sema_int_to_float_val(iv, sema_const_expr_type(sc, n), target_bits);
            return true;
        }
        return false;
    }
    }
}

bool sema_eval_const_float(SemaCtx *sc, const Node *n, double *out) {
    return sema_eval_const_float_as(sc, n, 64, out);
}

Type *sema_common_arith_type(SemaCtx *sc, Type *a, Type *b) {
    if (!a) return b ? b : sc->ty_i32;
    if (!b) return a;
    if (a->kind == TY_FLOAT || b->kind == TY_FLOAT) {
        if ((a->kind == TY_FLOAT && a->bits == 64) || (b->kind == TY_FLOAT && b->bits == 64)) {
            return sc->ty_f64;
        }
        if (a->kind == TY_FLOAT && b->kind == TY_FLOAT) {
            return (a->bits == 16 && b->bits == 16) ? sc->ty_f16 : sc->ty_f32;
        }
        return sc->ty_f64;
    }
    uint32_t abits = 32;
    bool asigned = true;
    if (a->kind == TY_INT || a->kind == TY_ENUM) { abits = a->bits ? a->bits : 32; asigned = a->is_signed; }
    else if (a->kind == TY_IPTR) { abits = sc->ptr_bytes * 8; asigned = a->is_signed; }
    else if (a->kind == TY_PTR || a->kind == TY_FUNC) { abits = sc->ptr_bytes * 8; asigned = false; }
    else if (a->kind == TY_BOOL) { abits = 8; asigned = false; }

    uint32_t bbits = 32;
    bool bsigned = true;
    if (b->kind == TY_INT || b->kind == TY_ENUM) { bbits = b->bits ? b->bits : 32; bsigned = b->is_signed; }
    else if (b->kind == TY_IPTR) { bbits = sc->ptr_bytes * 8; bsigned = b->is_signed; }
    else if (b->kind == TY_PTR || b->kind == TY_FUNC) { bbits = sc->ptr_bytes * 8; bsigned = false; }
    else if (b->kind == TY_BOOL) { bbits = 8; bsigned = false; }

    uint32_t mbits = abits > bbits ? abits : bbits;
    if (mbits < 32 && sc->spec->policy.implicit_widen) mbits = 32;
    bool is_s = true;
    if ((abits == mbits && !asigned) || (bbits == mbits && !bsigned)) {
        is_s = false;
    }
    if ((a->kind == TY_IPTR || b->kind == TY_IPTR) && mbits <= sc->ptr_bytes * 8) {
        return is_s ? sc->ty_iptr_s : sc->ty_iptr_u;
    }
    if (mbits == 128) return is_s ? sc->ty_i128 : sc->ty_u128;
    if (mbits == 64) return is_s ? sc->ty_i64 : sc->ty_u64;
    if (mbits == 32) return is_s ? sc->ty_i32 : sc->ty_u32;
    if (mbits == 16) return is_s ? sc->ty_i16 : sc->ty_u16;
    return is_s ? sc->ty_i8 : sc->ty_u8;
}

static bool is_builtin_ci(const SemaCtx *sc, const char *name, const char *target) {
    (void)sc;
    if (!name || !target) return false;
    while (*name && *target) {
        if (tolower((unsigned char)*name) != tolower((unsigned char)*target)) return false;
        name++;
        target++;
    }
    return *name == '\0' && *target == '\0';
}

const char *boot_legacy_pascal_intrinsic(const char *nm, int8_t *out_req_args) {
    static const struct {
        const char *pascal_name;
        const char *intrinsic_op;
        int8_t req_args;
    } MAP[] = {
        { "writeln",     "Println",    -1 },
        { "write",       "Print",      -1 },
        { "abs",         "Abs",         1 },
        { "sqrt",        "Sqrt",        1 },
        { "floor",       "Floor",       1 },
        { "ceil",        "Ceil",        1 },
        { "round",       "Round",       1 },
        { "trunc",       "Trunc",       1 },
        { "low",         "Low",         1 },
        { "high",        "High",        1 },
        { "length",      "Len",         1 },
        { "getmem",      "Alloc",       1 },
        { "freemem",     "Free",        1 },
        { "zeromem",     "MemZero",     2 },
        { "doubletostr", "FloatToStr",  1 },
        { "inttostr",    "IntToStr",    1 },
        { "strtodouble", "StrToFloat",  1 },
        { "strtoint",    "StrToInt",    1 },
        { "paramcount",  "ArgCount",    0 },
        { "paramstr",    "ArgStr",      1 },
    };
    if (!nm) return NULL;
    for (size_t i = 0; i < sizeof(MAP) / sizeof(MAP[0]); i++) {
        if (is_builtin_ci(NULL, nm, MAP[i].pascal_name)) {
            if (out_req_args) *out_req_args = MAP[i].req_args;
            return MAP[i].intrinsic_op;
        }
    }
    return NULL;
}

static Type *sema_infer_intrinsic_op(SemaCtx *sc, const char *op, Node *args) {
    uint32_t nargs = (args && args->kind == NODE_LIST) ? args->nkids : 0;
    if (strcmp(op, "Print") == 0 || strcmp(op, "Println") == 0 ||
        strcmp(op, "Free") == 0 || strcmp(op, "MemZero") == 0 ||
        strcmp(op, "MemCopy") == 0 || strcmp(op, "MemMove") == 0 ||
        strcmp(op, "Exit") == 0) {
        return sc->ty_void;
    }
    if (strcmp(op, "MemCmp") == 0 || strcmp(op, "ArgCount") == 0) return sc->ty_i32;
    if (strcmp(op, "Sqrt") == 0 || strcmp(op, "StrToFloat") == 0) return sc->ty_f64;
    if (strcmp(op, "High") == 0 && nargs >= 1) {
        Node *arg = args->kids[0];
        Type *at = NULL;
        if (arg->kind >= NODE_TY_VOID && arg->kind <= NODE_TY_INFER) {
            at = sema_resolve_type_node(sc, arg);
        } else if (arg->kind == NODE_IDENT && arg->nkids > 0) {
            SymEntry *te = sema_lookup(sc, arg->kids[0]->tag);
            if (te) at = te->ty;
        }
        if (!at) at = sema_infer_expr(sc, arg);
        if (at && ((at->kind == TY_INT && !at->is_signed && at->bits == 64) ||
                   (at->kind == TY_IPTR && !at->is_signed && sc->ptr_bytes == 8))) {
            return sc->ty_u64;
        }
        return sc->ty_i64;
    }
    if (strcmp(op, "Floor") == 0 || strcmp(op, "Ceil") == 0 ||
        strcmp(op, "Round") == 0 || strcmp(op, "Trunc") == 0 ||
        strcmp(op, "Len") == 0 || strcmp(op, "Low") == 0 ||
        strcmp(op, "High") == 0 || strcmp(op, "StrToInt") == 0) {
        return sc->ty_i64;
    }
    if (strcmp(op, "Alloc") == 0 || strcmp(op, "Realloc") == 0) return sc->ty_ptr_void;
    if (strcmp(op, "IntToStr") == 0 || strcmp(op, "FloatToStr") == 0 ||
        strcmp(op, "ArgStr") == 0) {
        return sc->ty_string;
    }
    if (nargs >= 1) {
        Type *t = sema_infer_expr(sc, args->kids[0]);
        if (nargs >= 2 && (strcmp(op, "Min") == 0 || strcmp(op, "Max") == 0)) {
            t = sema_common_arith_type(sc, t, sema_infer_expr(sc, args->kids[1]));
        }
        return t;
    }
    return sc->ty_i32;
}

Type *sema_infer_expr(SemaCtx *sc, Node *expr) {
    if (!expr) return sc->ty_void;
    Type *res = sc->ty_i32;

    switch ((int)expr->kind) {
    case NODE_LIT_INT:
    case NODE_INT:
        res = sema_int_lit_type(sc, expr);
        break;
    case NODE_LIT_FLOAT:
    case NODE_FLOAT:
        res = sc->ty_f64;
        break;
    case NODE_LIT_STR:
    case NODE_STR:
        res = sc->ty_string;
        break;
    case NODE_LIT_CHAR:
        res = sc->ty_u8;
        break;
    case NODE_LIT_BOOL:
    case NODE_BOOL:
        res = sc->ty_bool;
        break;
    case NODE_LIT_NULL:
        res = sc->ty_ptr_void;
        break;
    case NODE_IDENT: {
        const char *nm = (expr->nkids > 0 && expr->kids[0]) ? expr->kids[0]->tag : "";
        const char *cn = sema_canon(sc, nm);
        SymEntry *e = sema_lookup_local(sc, nm);
        if (e && e->ty) {
            res = e->ty;
        } else {
            /* Check implicit Self.field before globals inside record methods */
            SymEntry *self = sema_lookup_local(sc, "self");
            bool found_field = false;
            if (self && self->kind == SYM_PARAM && self->ty && self->ty->kind == TY_PTR && self->ty->elem &&
                (self->ty->elem->kind == TY_STRUCT || self->ty->elem->kind == TY_UNION)) {
                FieldPath fp;
                if (sema_find_field_path(sc, self->ty->elem, nm, &fp)) {
                    res = fp.field_ty;
                    found_field = true;
                }
            }
            (void)cn;
            if (!found_field) {
                SymEntry *ge = sema_lookup_global(sc, nm);
                res = (ge && ge->ty) ? ge->ty : sc->ty_i32;
            }
        }
        break;
    }
    case NODE_QUAL: {
        if (expr->nkids >= 2 && expr->kids[0] && expr->kids[0]->tag) {
            SymEntry *te = sema_lookup(sc, expr->kids[0]->tag);
            if (te && te->kind == SYM_TYPE && te->ty && te->ty->kind == TY_ENUM) {
                res = te->ty;
                break;
            }
        }
        const char *q = boot_mangle_name(sc->spec, expr);
        SymEntry *e = sema_lookup(sc, q);
        if (e && e->ty) res = e->ty;
        else res = sc->ty_i32;
        break;
    }
    case NODE_ADDR_OF: {
        Type *inner = (expr->nkids > 0) ? sema_infer_expr(sc, expr->kids[0]) : sc->ty_void;
        res = sema_make_ptr(sc, inner);
        break;
    }
    case NODE_DEREF:
    case NODE_VOLATILE_LOAD: {
        Type *inner = (expr->nkids > 0) ? sema_infer_expr(sc, expr->kids[0]) : sc->ty_ptr_void;
        res = (inner && inner->kind == TY_PTR && inner->elem) ? inner->elem : sc->ty_i32;
        break;
    }
    case NODE_TUPLE_GET: {
        Type *bt = (expr->nkids > 0) ? sema_infer_expr(sc, expr->kids[0]) : NULL;
        if (bt && bt->kind == TY_PTR && sc->spec->policy.auto_deref_field && bt->elem) {
            bt = bt->elem;
        }
        int64_t idx = 0;
        if (expr->nkids > 1 && expr->kids[1]) {
            if (!sema_eval_const_int(sc, expr->kids[1], &idx)) idx = expr->kids[1]->ival;
        }
        if (bt && (bt->kind == TY_STRUCT || bt->kind == TY_UNION) &&
            idx >= 0 && (uint32_t)idx < bt->nfields) {
            res = bt->fields[(uint32_t)idx].ty;
        } else {
            res = sc->ty_i32;
        }
        break;
    }
    case NODE_TUPLE_LIT: {
        Node *els = (expr->nkids > 0) ? expr->kids[0] : NULL;
        uint32_t nf = (els && els->kind == NODE_LIST) ? els->nkids : 0;
        Type *tt = type_new(sc->arena, TY_STRUCT);
        tt->nfields = nf;
        tt->fields = (TypeField *)boot_arena_alloc(sc->arena, sizeof(TypeField) * (nf ? nf : 1), _Alignof(TypeField));
        for (uint32_t i = 0; i < nf; i++) {
            char fn[32];
            snprintf(fn, sizeof(fn), "_%u", i);
            tt->fields[i].name = intern_s(&sc->spec->intern, fn);
            tt->fields[i].ty = sema_infer_expr(sc, els->kids[i]);
            tt->fields[i].index = i;
        }
        res = sema_register_anon_type(sc, tt, "__tuple");
        break;
    }
    case NODE_LAMBDA: {
        Type *ft = type_new(sc->arena, TY_FUNC);
        Node *ps = (expr->nkids > 0) ? expr->kids[0] : NULL;
        if (ps && ps->kind == NODE_LIST && ps->nkids > 0) {
            ft->nparams = ps->nkids;
            ft->params = (TypeParam *)boot_arena_alloc(sc->arena, sizeof(TypeParam) * ps->nkids, _Alignof(TypeParam));
            for (uint32_t i = 0; i < ps->nkids; i++) {
                Node *pr = ps->kids[i];
                if (pr && pr->kind == NODE_PARAM && pr->nkids >= 2) {
                    ft->params[i].name = pr->kids[0] ? pr->kids[0]->tag : "";
                    ft->params[i].ty = sema_resolve_type_node(sc, pr->kids[1]);
                    ft->params[i].by_ref = (pr->nkids > 2 && pr->kids[2] && pr->kids[2]->tag &&
                                            strcmp(pr->kids[2]->tag, "ByRef") == 0);
                } else {
                    ft->params[i].name = "";
                    ft->params[i].ty = sema_resolve_type_node(sc, pr);
                }
            }
        }
        ft->ret = (expr->nkids > 1 && expr->kids[1] && expr->kids[1]->kind != NODE_TY_INFER &&
                   expr->kids[1]->kind != NODE_NONE)
                  ? sema_resolve_type_node(sc, expr->kids[1])
                  : sc->ty_void;
        if (expr->nkids > 3 && expr->kids[3] && expr->kids[3]->tag) {
            if (strcmp(expr->kids[3]->tag, "C") == 0) ft->cc = CC_C;
            else if (strcmp(expr->kids[3]->tag, "Internal") == 0) ft->cc = CC_INTERNAL;
            else ft->cc = sc->spec->policy.default_cc;
        } else {
            ft->cc = sc->spec->policy.default_cc;
        }
        ft->size = sc->ptr_bytes;
        ft->align = sc->ptr_bytes;
        ft->layout_done = true;
        res = ft;
        break;
    }
    case NODE_FIELD: {
        /* Scoped/qualified enum item access: EnumName.Item */
        if (expr->nkids >= 2 && expr->kids[0] && expr->kids[0]->kind == NODE_IDENT &&
            expr->kids[0]->nkids > 0 && expr->kids[0]->kids[0] && expr->kids[0]->kids[0]->tag) {
            SymEntry *te = sema_lookup(sc, expr->kids[0]->kids[0]->tag);
            if (te && te->kind == SYM_TYPE && te->ty && te->ty->kind == TY_ENUM) {
                res = te->ty;
                break;
            }
        }
        Type *bt = (expr->nkids > 0) ? sema_infer_expr(sc, expr->kids[0]) : NULL;
        const char *fn = (expr->nkids > 1 && expr->kids[1]) ? expr->kids[1]->tag : "";
        if (bt && bt->kind == TY_PTR && sc->spec->policy.auto_deref_field && bt->elem) {
            bt = bt->elem;
        }
        if (bt && bt->kind == TY_SLICE) {
            if (is_builtin_ci(sc, fn, "ptr") || is_builtin_ci(sc, fn, "pointer")) {
                res = sema_make_ptr(sc, bt->elem);
            } else if (is_builtin_ci(sc, fn, "len") || is_builtin_ci(sc, fn, "length")) {
                res = sc->ty_iptr_s;
            } else {
                res = sc->ty_iptr_s;
            }
        } else if (bt && bt->kind == TY_STRING && sc->spec->policy.string_repr == STR_SLICE) {
            if (is_builtin_ci(sc, fn, "ptr") || is_builtin_ci(sc, fn, "pointer")) {
                res = sema_make_ptr(sc, sc->ty_u8);
            } else {
                res = sc->ty_iptr_s;
            }
        } else if (bt && bt->kind == TY_ARRAY && is_builtin_ci(sc, fn, "length")) {
            res = sc->ty_iptr_u;
        } else if (bt && (bt->kind == TY_STRUCT || bt->kind == TY_UNION)) {
            FieldPath fp;
            if (sema_find_field_path(sc, bt, fn, &fp)) {
                res = fp.field_ty;
            } else {
                res = sc->ty_i32;
            }
        } else {
            res = sc->ty_i32;
        }
        break;
    }
    case NODE_INDEX: {
        Type *bt = (expr->nkids > 0) ? sema_infer_expr(sc, expr->kids[0]) : NULL;
        if (expr->nkids > 1) (void)sema_infer_expr(sc, expr->kids[1]);
        if (bt && (bt->kind == TY_ARRAY || bt->kind == TY_PTR || bt->kind == TY_SLICE) && bt->elem) {
            res = bt->elem;
        } else if (bt && bt->kind == TY_STRING) {
            res = sc->ty_u8;
        } else {
            res = sc->ty_i32;
        }
        break;
    }
    case NODE_CAST:
    case NODE_BITCAST: {
        if (expr->nkids > 1) (void)sema_infer_expr(sc, expr->kids[1]);
        res = (expr->nkids > 0) ? sema_resolve_type_node(sc, expr->kids[0]) : sc->ty_i32;
        break;
    }
    case NODE_SIZEOF:
    case NODE_ALIGNOF:
    case NODE_OFFSETOF:
        res = sc->ty_i64;
        break;
    case NODE_ASSIGN_EXPR:
        if (expr->nkids > 1) (void)sema_infer_expr(sc, expr->kids[1]);
        res = (expr->nkids > 0) ? sema_infer_expr(sc, expr->kids[0]) : sc->ty_i32;
        break;
    case NODE_COMPOUND_ASSIGN:
        if (expr->nkids > 2) (void)sema_infer_expr(sc, expr->kids[2]);
        res = (expr->nkids > 1) ? sema_infer_expr(sc, expr->kids[1]) : sc->ty_i32;
        break;
    case NODE_STEP_EXPR:
        res = (expr->nkids > 1) ? sema_infer_expr(sc, expr->kids[1]) : sc->ty_i32;
        break;
    case NODE_TERNARY: {
        if (expr->nkids > 0) (void)sema_infer_expr(sc, expr->kids[0]);
        Type *tt = (expr->nkids > 1) ? sema_infer_expr(sc, expr->kids[1]) : sc->ty_void;
        Type *et = (expr->nkids > 2) ? sema_infer_expr(sc, expr->kids[2]) : sc->ty_void;
        if (sc->spec->policy.array_decay) {
            if (tt && tt->kind == TY_ARRAY) tt = sema_make_ptr(sc, tt->elem);
            if (et && et->kind == TY_ARRAY) et = sema_make_ptr(sc, et->elem);
        }
        if (tt == et) res = tt;
        else if (tt->kind == TY_PTR && et->kind == TY_PTR) {
            res = (tt->elem && tt->elem->kind != TY_VOID) ? tt : et;
        } else if (tt->kind == TY_STRUCT || tt->kind == TY_UNION || tt->kind == TY_ARRAY ||
                   tt->kind == TY_SLICE || tt->kind == TY_STRING || tt->kind == TY_FUNC) {
            res = tt;
        } else if (et->kind == TY_STRUCT || et->kind == TY_UNION || et->kind == TY_ARRAY ||
                   et->kind == TY_SLICE || et->kind == TY_STRING || et->kind == TY_FUNC) {
            res = et;
        } else if (tt->kind == TY_BOOL && et->kind == TY_BOOL) {
            res = sc->ty_bool;
        } else {
            res = sema_common_arith_type(sc, tt, et);
        }
        break;
    }
    case NODE_BLOCK_EXPR: {
        sema_push_scope(sc);
        Node *stmts = (expr->nkids > 0) ? expr->kids[0] : NULL;
        if (stmts && stmts->kind == NODE_LIST) {
            for (uint32_t i = 0; i < stmts->nkids; i++) {
                Node *st = stmts->kids[i];
                if (st && (st->kind == NODE_LET || st->kind == NODE_STATIC_LET) &&
                    st->nkids >= 3 && st->kids[0] && st->kids[0]->tag) {
                    Type *vt = NULL;
                    if (st->kids[1] && st->kids[1]->kind != NODE_TY_INFER && st->kids[1]->kind != NODE_NONE) {
                        vt = sema_resolve_type_node(sc, st->kids[1]);
                        if (vt && vt->kind == TY_ARRAY && vt->is_unsized && st->kids[2]) {
                            vt = sema_resolve_unsized_array(sc, vt, st->kids[2]);
                        }
                    } else if (st->kids[2] && st->kids[2]->kind != NODE_NONE) {
                        vt = sema_infer_expr(sc, st->kids[2]);
                    }
                    if (!vt) vt = sc->ty_i32;
                    sema_define(sc, st->kids[0]->tag, SYM_VAR, vt);
                }
            }
        }
        res = (expr->nkids > 1 && expr->kids[1] && expr->kids[1]->kind != NODE_NONE)
              ? sema_infer_expr(sc, expr->kids[1])
              : sc->ty_void;
        sema_pop_scope(sc);
        break;
    }
    case NODE_ARRAY_LIT: {
        Node *elems = (expr->nkids > 0) ? expr->kids[0] : NULL;
        uint32_t n = (elems && elems->kind == NODE_LIST) ? elems->nkids : 0;
        Type *et = (n > 0) ? sema_infer_expr(sc, elems->kids[0]) : sc->ty_i32;
        for (uint32_t i = 1; i < n; i++) (void)sema_infer_expr(sc, elems->kids[i]);
        res = sema_make_array(sc, et, 0, (int64_t)n);
        break;
    }
    case NODE_STRUCT_LIT: {
        res = (expr->nkids > 0) ? sema_resolve_type_node(sc, expr->kids[0]) : sc->ty_i32;
        if (expr->nkids > 1 && expr->kids[1] && expr->kids[1]->kind == NODE_LIST) {
            for (uint32_t i = 0; i < expr->kids[1]->nkids; i++) {
                Node *fi = expr->kids[1]->kids[i];
                if (fi && fi->kind == NODE_FIELD_INIT && fi->nkids > 1) {
                    (void)sema_infer_expr(sc, fi->kids[1]);
                } else if (fi) {
                    (void)sema_infer_expr(sc, fi);
                }
            }
        }
        break;
    }
    case NODE_SLICE_LIT: {
        Type *et = (expr->nkids > 0) ? sema_resolve_type_node(sc, expr->kids[0]) : sc->ty_u8;
        if (expr->nkids > 1) (void)sema_infer_expr(sc, expr->kids[1]);
        if (expr->nkids > 2) (void)sema_infer_expr(sc, expr->kids[2]);
        res = sema_make_slice(sc, et);
        break;
    }
    case NODE_SLICE_EXPR: {
        Type *bt = (expr->nkids > 0) ? sema_infer_expr(sc, expr->kids[0]) : NULL;
        if (expr->nkids > 1) (void)sema_infer_expr(sc, expr->kids[1]);
        if (expr->nkids > 2) (void)sema_infer_expr(sc, expr->kids[2]);
        if (bt && (bt->kind == TY_ARRAY || bt->kind == TY_SLICE || bt->kind == TY_PTR) && bt->elem) {
            res = sema_make_slice(sc, bt->elem);
        } else {
            res = sema_make_slice(sc, sc->ty_u8);
        }
        break;
    }
    case NODE_INTRINSIC: {
        const char *op = (expr->nkids > 0 && expr->kids[0] && expr->kids[0]->tag) ? expr->kids[0]->tag : "";
        Node *args = (expr->nkids > 1) ? expr->kids[1] : NULL;
        uint32_t nargs = (args && args->kind == NODE_LIST) ? args->nkids : 0;
        for (uint32_t i = 0; i < nargs; i++) (void)sema_infer_expr(sc, args->kids[i]);
        res = sema_infer_intrinsic_op(sc, op, args);
        break;
    }
    case NODE_UNOP: {
        const char *op = (expr->nkids > 0 && expr->kids[0]) ? expr->kids[0]->tag : "";
        Type *rt = (expr->nkids > 1) ? sema_infer_expr(sc, expr->kids[1]) : sc->ty_i32;
        if (strcmp(op, "LogNot") == 0) {
            if (sc->spec->policy.logical_ops == LOG_TRUTHY) {
                res = sc->ty_bool;
            } else {
                res = (rt && rt->kind == TY_BOOL) ? sc->ty_bool : rt;
            }
        } else {
            res = rt;
        }
        break;
    }
    case NODE_BINOP: {
        const char *op = (expr->nkids > 0 && expr->kids[0]) ? expr->kids[0]->tag : "";
        Type *lt = (expr->nkids > 1) ? sema_infer_expr(sc, expr->kids[1]) : sc->ty_i32;
        Type *rt = (expr->nkids > 2) ? sema_infer_expr(sc, expr->kids[2]) : sc->ty_i32;
        Type *lt_eff = (sc->spec->policy.array_decay && lt && lt->kind == TY_ARRAY) ? sema_make_ptr(sc, lt->elem) : lt;
        Type *rt_eff = (sc->spec->policy.array_decay && rt && rt->kind == TY_ARRAY) ? sema_make_ptr(sc, rt->elem) : rt;
        if (strcmp(op, "Eq") == 0 || strcmp(op, "Ne") == 0 ||
            strcmp(op, "Lt") == 0 || strcmp(op, "Le") == 0 ||
            strcmp(op, "Gt") == 0 || strcmp(op, "Ge") == 0) {
            res = sc->ty_bool;
        } else if (strcmp(op, "LogAnd") == 0 || strcmp(op, "LogOr") == 0) {
            if (sc->spec->policy.logical_ops == LOG_TRUTHY ||
                (lt && lt->kind == TY_BOOL && rt && rt->kind == TY_BOOL)) {
                res = sc->ty_bool;
            } else {
                res = sema_common_arith_type(sc, lt, rt);
            }
        } else if (strcmp(op, "FDiv") == 0) {
            res = sc->ty_f64;
        } else if (strcmp(op, "Add") == 0 && ((lt && lt->kind == TY_STRING) || (rt && rt->kind == TY_STRING))) {
            res = sc->ty_string;
        } else if ((strcmp(op, "Add") == 0 || strcmp(op, "Sub") == 0) && lt_eff && lt_eff->kind == TY_PTR) {
            res = (rt_eff && rt_eff->kind == TY_PTR && strcmp(op, "Sub") == 0) ? sc->ty_iptr_s : lt_eff;
        } else if (strcmp(op, "Add") == 0 && rt_eff && rt_eff->kind == TY_PTR && lt_eff &&
                   (lt_eff->kind == TY_INT || lt_eff->kind == TY_IPTR || lt_eff->kind == TY_ENUM || lt_eff->kind == TY_BOOL)) {
            res = rt_eff;
        } else {
            res = sema_common_arith_type(sc, lt, rt);
        }
        break;
    }
    case NODE_CALL: {
        Node *callee = (expr->nkids > 0) ? expr->kids[0] : NULL;
        Node *args = (expr->nkids > 1) ? expr->kids[1] : NULL;
        if (args && args->kind == NODE_LIST) {
            for (uint32_t i = 0; i < args->nkids; i++) {
                (void)sema_infer_expr(sc, args->kids[i]);
            }
        }
        if (callee && callee->kind == NODE_IDENT && callee->nkids > 0 && callee->kids[0]) {
            const char *nm = callee->kids[0]->tag;
            SymEntry *e = sema_lookup(sc, nm);
            if (e && e->kind == SYM_TYPE && e->ty) {
                /* Pascal type cast syntax: Int32(x), PChar(buf), Pointer(x) */
                res = e->ty;
                break;
            }
            if (e && e->kind == SYM_FUNC && e->ty && e->ty->kind == TY_FUNC) {
                res = e->ty->ret ? e->ty->ret : sc->ty_void;
                break;
            }
            if (e && e->ty) {
                if (e->ty->kind == TY_FUNC && e->ty->ret) {
                    res = e->ty->ret;
                    break;
                }
                if (e->ty->kind == TY_PTR && e->ty->elem && e->ty->elem->kind == TY_FUNC && e->ty->elem->ret) {
                    res = e->ty->elem->ret;
                    break;
                }
            }
            /* Allow calling global function when shadowed by local return variable (Pascal-S `f := f(n-1)`) */
            SymEntry *ge = sema_lookup_global(sc, nm);
            if (ge && ge->kind == SYM_FUNC && ge->ty && ge->ty->kind == TY_FUNC) {
                res = ge->ty->ret ? ge->ty->ret : sc->ty_void;
                break;
            }
            if (sc->spec->policy.legacy_pascal_builtins && !e) {
                const char *iop = boot_legacy_pascal_intrinsic(nm, NULL);
                if (iop) {
                    res = sema_infer_intrinsic_op(sc, iop, args);
                    break;
                }
                if (is_builtin_ci(sc, nm, "inc") || is_builtin_ci(sc, nm, "dec")) {
                    res = sc->ty_void;
                    break;
                }
                if (is_builtin_ci(sc, nm, "sizeof") || is_builtin_ci(sc, nm, "ord")) {
                    res = sc->ty_i64;
                    break;
                }
                if (is_builtin_ci(sc, nm, "chr")) {
                    res = sc->ty_u8;
                    break;
                }
            } /* legacy_pascal_builtins */
        } else if (callee && callee->kind == NODE_QUAL) {
            const char *qn = boot_mangle_name(sc->spec, callee);
            SymEntry *e = sema_lookup(sc, qn);
            if (e && e->kind == SYM_FUNC && e->ty && e->ty->kind == TY_FUNC) {
                res = e->ty->ret ? e->ty->ret : sc->ty_void;
                break;
            }
            if (e && e->ty) {
                if (e->ty->kind == TY_FUNC && e->ty->ret) {
                    res = e->ty->ret;
                    break;
                }
                if (e->ty->kind == TY_PTR && e->ty->elem && e->ty->elem->kind == TY_FUNC && e->ty->elem->ret) {
                    res = e->ty->elem->ret;
                    break;
                }
            }
        } else if (callee) {
            Type *ct = sema_infer_expr(sc, callee);
            if (ct && ct->kind == TY_FUNC && ct->ret) res = ct->ret;
            else if (ct && ct->kind == TY_PTR && ct->elem && ct->elem->kind == TY_FUNC && ct->elem->ret) {
                res = ct->elem->ret;
            }
        }
        break;
    }
    default:
        if (expr->kind >= NODE_TY_VOID && expr->kind <= NODE_TY_INFER) {
            res = sema_resolve_type_node(sc, expr);
        } else {
            res = sc->ty_i32;
        }
        break;
    }

    return res;
}

static bool sema_eval_const_decl(SemaCtx *sc, Node *d, bool update_type, bool allow_reeval) {
    if (!d || d->kind != NODE_CONST_DECL || d->nkids < 3 || !d->kids[0]) return false;
    SymEntry *ce = sema_lookup_global(sc, d->kids[0]->tag);
    Type *ct = (d->kids[1] && d->kids[1]->kind != NODE_TY_INFER && d->kids[1]->kind != NODE_NONE)
               ? sema_resolve_type_node(sc, d->kids[1])
               : sema_infer_expr(sc, d->kids[2]);
    if (!ce) {
        ce = sema_define(sc, d->kids[0]->tag, SYM_CONST, ct);
    } else if (update_type) {
        ce->kind = SYM_CONST;
        ce->ty = ct;
    }
    bool changed = false;
    if (!ce->has_const_val || allow_reeval) {
        if (ct && ct->kind == TY_FLOAT) {
            double fv = 0.0;
            if (sema_eval_const_float_as(sc, d->kids[2], ct->bits, &fv)) {
                if (!ce->has_const_val || ce->const_fval != fv) {
                    changed = true;
                }
                ce->const_fval = fv;
                ce->has_const_val = true;
            }
        } else {
            int64_t iv = 0;
            if (sema_eval_const_int(sc, d->kids[2], &iv)) {
                iv = sema_trunc_int_to_type(iv, ct, sc->ptr_bytes);
                if (!ce->has_const_val || ce->const_ival != iv) {
                    changed = true;
                }
                ce->const_ival = iv;
                ce->has_const_val = true;
            } else if (!ce->has_const_val) {
                if (d->kids[2] && d->kids[2]->kind == NODE_LIT_STR && d->kids[2]->nkids > 0 && d->kids[2]->kids[0]) {
                    const char *s = d->kids[2]->kids[0]->tag ? d->kids[2]->kids[0]->tag : "";
                    ce->const_sval = s;
                    ce->const_slen = (d->kids[2]->kids[0]->ival > 0) ? (size_t)d->kids[2]->kids[0]->ival : strlen(s);
                    ce->has_const_val = true;
                    changed = true;
                }
            }
        }
    }
    return changed;
}

static bool sema_eval_enum_decl(SemaCtx *sc, Node *d) {
    if (!d || d->kind != NODE_TYPE_ENUM || d->nkids < 2 || !d->kids[0]) return false;
    SymEntry *ese = sema_lookup_global(sc, d->kids[0]->tag);
    if (!ese || !ese->ty || ese->ty->kind != TY_ENUM) return false;
    Type *et = ese->ty;
    Node *items = d->kids[1];
    int64_t next_val = 0;
    bool have_next = true;
    bool have_any = false;
    bool changed = false;
    int64_t lo = 0, hi = 0;
    uint32_t item_count = (items && items->kind == NODE_LIST) ? items->nkids : 0;
    if (item_count > 0 && (!et->enum_items || et->n_enum_items < item_count)) {
        et->enum_items = (TypeEnumItem *)boot_arena_alloc(sc->arena, sizeof(TypeEnumItem) * item_count, _Alignof(TypeEnumItem));
    }
    uint32_t out_n = 0;
    if (items && items->kind == NODE_LIST) {
        for (uint32_t k = 0; k < items->nkids; k++) {
            Node *it = items->kids[k];
            if (!it || it->kind != NODE_ENUM_ITEM || it->nkids < 1 || !it->kids[0]) continue;
            int64_t ev = 0;
            bool ok = false;
            if (it->nkids > 1 && it->kids[1] && it->kids[1]->kind != NODE_NONE) {
                ok = sema_eval_const_int(sc, it->kids[1], &ev);
                have_next = ok;
            } else if (have_next) {
                ev = next_val;
                ok = true;
            }
            if (ok) {
                if (out_n >= et->n_enum_items || et->enum_items[out_n].val != ev ||
                    et->enum_items[out_n].name != it->kids[0]->tag) {
                    changed = true;
                }
                et->enum_items[out_n].name = it->kids[0]->tag;
                et->enum_items[out_n].val = ev;
                out_n++;
                if (!et->is_scoped) {
                    SymEntry *ee = sema_lookup_global(sc, it->kids[0]->tag);
                    if (!ee) {
                        ee = sema_define(sc, it->kids[0]->tag, SYM_ENUM_VAL, et);
                    } else {
                        ee->kind = SYM_ENUM_VAL;
                        ee->ty = et;
                    }
                    if (!ee->has_const_val || ee->const_ival != ev) {
                        changed = true;
                    }
                    ee->const_ival = ev;
                    ee->has_const_val = true;
                }
                if (!have_any) {
                    lo = ev;
                    hi = ev;
                    have_any = true;
                } else {
                    if (ev < lo) lo = ev;
                    if (ev > hi) hi = ev;
                }
                next_val = (int64_t)((uint64_t)ev + 1ULL);
            }
        }
    }
    et->n_enum_items = out_n;
    if (have_any) {
        et->enum_lo = lo;
        et->enum_hi = hi;
    }
    return changed;
}

static void sema_populate_aliases_and_structs(SemaCtx *sc, Node *decls) {
    /* Type aliases (multi-pass for out-of-order alias chains) */
    for (int pass = 0; pass < 4; pass++) {
        for (uint32_t i = 0; i < decls->nkids; i++) {
            Node *d = decls->kids[i];
            if (d && d->kind == NODE_TYPE_ALIAS && d->nkids >= 2 && d->kids[0]) {
                Type *t = sema_resolve_type_node(sc, d->kids[1]);
                sema_define(sc, d->kids[0]->tag, SYM_TYPE, t);
            }
        }
    }

    /* Populate struct/union fields (multi-pass for struct inheritance `base`) */
    for (int spass = 0; spass < 4; spass++) {
        for (uint32_t i = 0; i < decls->nkids; i++) {
            Node *d = decls->kids[i];
            if (!d) continue;
            if ((d->kind == NODE_TYPE_STRUCT || d->kind == NODE_TYPE_UNION) && d->nkids >= 2 && d->kids[0]) {
                SymEntry *se = sema_lookup_global(sc, d->kids[0]->tag);
                if (!se || !se->ty) continue;
                Type *st = se->ty;
                Type *base_st = NULL;
                if (d->kind == NODE_TYPE_STRUCT && d->nkids >= 4 && d->kids[3] && d->kids[3]->kind != NODE_NONE) {
                    Type *bt = sema_resolve_type_node(sc, d->kids[3]);
                    if (bt && bt->kind == TY_STRUCT) base_st = bt;
                }
                uint32_t base_nf = base_st ? base_st->nfields : 0;
                Node *fl = d->kids[1];
                uint32_t own_nf = 0;
                if (fl && fl->kind == NODE_LIST) {
                    for (uint32_t k = 0; k < fl->nkids; k++) {
                        if (fl->kids[k] && fl->kids[k]->kind == NODE_FIELD_DECL) own_nf++;
                    }
                }
                uint32_t nf = base_nf + own_nf;
                st->nfields = nf;
                st->fields = (TypeField *)boot_arena_alloc(sc->arena, sizeof(TypeField) * (nf ? nf : 1), _Alignof(TypeField));
                uint32_t idx = 0;
                for (uint32_t k = 0; k < base_nf; k++) {
                    st->fields[idx] = base_st->fields[k];
                    st->fields[idx].index = idx;
                    idx++;
                }
                if (fl && fl->kind == NODE_LIST) {
                    for (uint32_t k = 0; k < fl->nkids; k++) {
                        Node *f = fl->kids[k];
                        if (f && f->kind == NODE_FIELD_DECL && f->nkids >= 2) {
                            const char *fnm = (f->kids[0] && f->kids[0]->kind != NODE_NONE && f->kids[0]->tag)
                                              ? f->kids[0]->tag : "";
                            st->fields[idx].name = fnm;
                            st->fields[idx].ty = sema_resolve_type_node(sc, f->kids[1]);
                            st->fields[idx].index = idx;
                            idx++;
                        }
                    }
                }
            }
        }
    }
}

static void sema_compute_all_layouts(SemaCtx *sc, Node *decls) {
    for (uint32_t i = 0; i < decls->nkids; i++) {
        Node *d = decls->kids[i];
        if (!d || d->nkids < 1 || !d->kids[0]) continue;
        if (d->kind == NODE_TYPE_STRUCT || d->kind == NODE_TYPE_UNION || d->kind == NODE_TYPE_ALIAS) {
            SymEntry *se = sema_lookup_global(sc, d->kids[0]->tag);
            if (se && se->ty) sema_compute_layout(sc, se->ty);
        }
    }
    for (uint32_t i = 0; i < sc->n_anon_types; i++) {
        sema_compute_layout(sc, sc->anon_types[i]);
    }
}

bool sema_collect_decls(SemaCtx *sc, Node *mod, FILE *err) {
    (void)err;
    if (!mod || mod->kind != NODE_MODULE || mod->nkids < 1 || !mod->kids[0]) return true;
    Node *decls = mod->kids[0];
    if (decls->kind != NODE_LIST) return true;

    /* Reset anonymous types on (re-)collection and defer aggregate layout until fields are populated */
    sc->n_anon_types = 0;
    sc->defer_layout = true;
    sc->types_ready = false;
    sc->unresolved_array_bound = false;

    /* Pass 1a: Pre-declare struct, union, and enum shells */
    for (uint32_t i = 0; i < decls->nkids; i++) {
        Node *d = decls->kids[i];
        if (!d) continue;
        if (d->kind == NODE_TYPE_STRUCT && d->nkids >= 2 && d->kids[0]) {
            Type *st = type_new(sc->arena, TY_STRUCT);
            st->name = d->kids[0]->tag;
            st->is_packed = (d->nkids > 2 && d->kids[2] && d->kids[2]->ival != 0);
            sema_define(sc, st->name, SYM_TYPE, st);
        } else if (d->kind == NODE_TYPE_UNION && d->nkids >= 2 && d->kids[0]) {
            Type *ut = type_new(sc->arena, TY_UNION);
            ut->name = d->kids[0]->tag;
            sema_define(sc, ut->name, SYM_TYPE, ut);
        } else if (d->kind == NODE_TYPE_ENUM && d->nkids >= 2 && d->kids[0]) {
            Type *et = type_new(sc->arena, TY_ENUM);
            et->name = d->kids[0]->tag;
            et->bits = 32; et->is_signed = true;
            if (d->nkids > 2 && d->kids[2] && d->kids[2]->kind != NODE_NONE) {
                Type *bt = sema_resolve_type_node(sc, d->kids[2]);
                if (bt && bt->kind == TY_INT) {
                    et->bits = bt->bits;
                    et->is_signed = bt->is_signed;
                }
            }
            et->is_scoped = (d->nkids > 3 && d->kids[3] && d->kids[3]->ival != 0);
            et->size = (et->bits + 7) / 8; et->align = et->size; et->layout_done = true;
            sema_define(sc, et->name, SYM_TYPE, et);
        }
    }

    /* Pass 1b: Multi-pass constant & enum evaluation for forward/cross-module references */
    for (int cpass = 0; cpass < 8; cpass++) {
        bool changed = false;
        for (uint32_t i = 0; i < decls->nkids; i++) {
            Node *d = decls->kids[i];
            if (!d) continue;
            if (d->kind == NODE_CONST_DECL && d->nkids >= 3 && d->kids[0]) {
                if (sema_eval_const_decl(sc, d, true, true)) changed = true;
            } else if (d->kind == NODE_TYPE_ENUM && d->nkids >= 2 && d->kids[0]) {
                if (sema_eval_enum_decl(sc, d)) changed = true;
            }
        }
        if (!changed) break;
    }

    /* Pass 1.5 & 2: Type aliases and struct/union fields (while defer_layout is active) */
    sema_populate_aliases_and_structs(sc, decls);

    /* Now enable layout and compute initial layouts for all structs, unions, aliases, and anon types */
    sc->defer_layout = false;
    sema_compute_all_layouts(sc, decls);
    sc->types_ready = true;

    /* Pass 2.5: Bounded fixed-point over ConstDecl/TypeEnum (SizeOf/AlignOf, TypeAlias) and aggregate layouts */
    uint64_t *old_sz = NULL;
    uint64_t *old_al = NULL;
    if (decls->nkids > 0) {
        old_sz = (uint64_t *)calloc(decls->nkids, sizeof(uint64_t));
        old_al = (uint64_t *)calloc(decls->nkids, sizeof(uint64_t));
        if (!old_sz || !old_al) abort();
    }
    bool need_repopulate = sc->unresolved_array_bound;
    for (int fpass = 0; fpass < 8; fpass++) {
        bool any_const_changed = false;
        for (int cpass = 0; cpass < 4; cpass++) {
            bool inner_changed = false;
            for (uint32_t i = 0; i < decls->nkids; i++) {
                Node *d = decls->kids[i];
                if (!d) continue;
                if (d->kind == NODE_CONST_DECL && d->nkids >= 3 && d->kids[0]) {
                    if (sema_eval_const_decl(sc, d, true, true)) inner_changed = true;
                } else if (d->kind == NODE_TYPE_ENUM && d->nkids >= 2 && d->kids[0]) {
                    if (sema_eval_enum_decl(sc, d)) inner_changed = true;
                }
            }
            if (inner_changed) any_const_changed = true;
            else break;
        }
        if (!any_const_changed && !need_repopulate) break;

        for (uint32_t i = 0; i < decls->nkids; i++) {
            Node *d = decls->kids[i];
            old_sz[i] = 0;
            old_al[i] = 0;
            if (d && (d->kind == NODE_TYPE_STRUCT || d->kind == NODE_TYPE_UNION || d->kind == NODE_TYPE_ALIAS) &&
                d->nkids >= 1 && d->kids[0]) {
                SymEntry *se = sema_lookup_global(sc, d->kids[0]->tag);
                if (se && se->ty) {
                    old_sz[i] = se->ty->size;
                    old_al[i] = se->ty->align;
                }
            }
        }

        sc->n_anon_types = 0;
        sc->unresolved_array_bound = false;
        sc->defer_layout = true;
        sema_populate_aliases_and_structs(sc, decls);
        for (uint32_t i = 0; i < decls->nkids; i++) {
            Node *d = decls->kids[i];
            if (!d || d->nkids < 1 || !d->kids[0]) continue;
            if (d->kind == NODE_TYPE_STRUCT || d->kind == NODE_TYPE_UNION || d->kind == NODE_TYPE_ALIAS) {
                SymEntry *se = sema_lookup_global(sc, d->kids[0]->tag);
                if (se && se->ty &&
                    (se->ty->kind == TY_STRUCT || se->ty->kind == TY_UNION || se->ty->kind == TY_ARRAY)) {
                    se->ty->layout_done = false;
                }
            }
        }
        for (uint32_t i = 0; i < sc->n_anon_types; i++) {
            sc->anon_types[i]->layout_done = false;
        }
        sc->defer_layout = false;
        sema_compute_all_layouts(sc, decls);

        bool any_layout_changed = false;
        for (uint32_t i = 0; i < decls->nkids; i++) {
            Node *d = decls->kids[i];
            if (d && (d->kind == NODE_TYPE_STRUCT || d->kind == NODE_TYPE_UNION || d->kind == NODE_TYPE_ALIAS) &&
                d->nkids >= 1 && d->kids[0]) {
                SymEntry *se = sema_lookup_global(sc, d->kids[0]->tag);
                if (se && se->ty && (se->ty->size != old_sz[i] || se->ty->align != old_al[i])) {
                    any_layout_changed = true;
                    break;
                }
            }
        }
        need_repopulate = any_layout_changed;
    }
    free(old_sz);
    free(old_al);

    /* Pass 3: Register globals, externs, and functions */
    for (uint32_t i = 0; i < decls->nkids; i++) {
        Node *d = decls->kids[i];
        if (!d) continue;
        if (d->kind == NODE_GLOBAL && d->nkids >= 2 && d->kids[0]) {
            Node *ginit = (d->nkids > 2 && d->kids[2] && d->kids[2]->kind != NODE_NONE) ? d->kids[2] : NULL;
            Type *gt = NULL;
            if (d->kids[1] && d->kids[1]->kind != NODE_TY_INFER && d->kids[1]->kind != NODE_NONE) {
                gt = sema_resolve_type_node(sc, d->kids[1]);
                if (gt && gt->kind == TY_ARRAY && gt->is_unsized && ginit) {
                    gt = sema_resolve_unsized_array(sc, gt, ginit);
                }
            } else if (ginit) {
                gt = sema_infer_expr(sc, ginit);
            }
            if (!gt) gt = sc->ty_i32;
            sema_compute_layout(sc, gt);
            SymEntry *ge = sema_define(sc, d->kids[0]->tag, SYM_GLOBAL, gt);
            ge->is_const = (d->nkids > 3 && d->kids[3] && d->kids[3]->ival != 0);
        } else if ((d->kind == NODE_FUNC || d->kind == NODE_EXTERN) && d->nkids >= 4 && d->kids[0]) {
            const char *fname = boot_mangle_name(sc->spec, d->kids[0]);
            Type *ft = type_new(sc->arena, TY_FUNC);
            Node *ps = (d->kind == NODE_FUNC) ? d->kids[1] : d->kids[2];
            Node *rt = (d->kind == NODE_FUNC) ? d->kids[2] : d->kids[3];
            Node *cc = (d->kind == NODE_FUNC) ? (d->nkids > 4 ? d->kids[4] : NULL)
                                              : (d->nkids > 4 ? d->kids[4] : NULL);
            if (ps && ps->kind == NODE_LIST && ps->nkids > 0) {
                ft->nparams = ps->nkids;
                ft->params = (TypeParam *)boot_arena_alloc(sc->arena, sizeof(TypeParam) * ps->nkids, _Alignof(TypeParam));
                for (uint32_t k = 0; k < ps->nkids; k++) {
                    Node *pr = ps->kids[k];
                    if (pr && pr->kind == NODE_PARAM && pr->nkids >= 2) {
                        ft->params[k].name = pr->kids[0] ? pr->kids[0]->tag : "";
                        ft->params[k].ty = sema_resolve_type_node(sc, pr->kids[1]);
                        ft->params[k].by_ref = (pr->nkids > 2 && pr->kids[2] && pr->kids[2]->tag &&
                                                strcmp(pr->kids[2]->tag, "ByRef") == 0);
                    } else {
                        ft->params[k].name = "";
                        ft->params[k].ty = sema_resolve_type_node(sc, pr);
                        ft->params[k].by_ref = false;
                    }
                }
            }
            ft->ret = sema_resolve_type_node(sc, rt);
            if (cc && cc->tag && strcmp(cc->tag, "C") == 0) ft->cc = CC_C;
            else if (cc && cc->tag && strcmp(cc->tag, "Internal") == 0) ft->cc = CC_INTERNAL;
            else ft->cc = (d->kind == NODE_EXTERN) ? CC_C : sc->spec->policy.default_cc;

            if (d->kind == NODE_EXTERN && d->nkids > 5 && d->kids[5] && d->kids[5]->ival != 0) {
                ft->is_varargs = true;
            }
            ft->size = sc->ptr_bytes;
            ft->align = sc->ptr_bytes;
            ft->layout_done = true;

            SymEntry *fe = sema_define(sc, fname, SYM_FUNC, ft);
            if (d->kind == NODE_EXTERN && d->kids[1] && d->kids[1]->tag && d->kids[1]->tag[0]) {
                fe->pir_name = d->kids[1]->tag;
            } else {
                fe->pir_name = fname;
            }
        }
    }
    return true;
}

bool sema_check_module(SemaCtx *sc, Node *mod, FILE *err) {
    /* Re-initialize cleanly before re-collecting declarations so removed/rewritten decls leave no stale entries */
    sema_init(sc, sc->spec, sc->ptr_bytes);
    return sema_collect_decls(sc, mod, err);
}
