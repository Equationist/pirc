/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * pl1boot semantic analysis: scope building, declaration hoisting,
 * structure trees, `like` expansion, portable 8/32/64-bit layout computation,
 * partial struct member resolution, and nested-procedure display analysis.
 */
#include "pl1boot.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================= */
/* Scope Management                                                          */
/* ========================================================================= */

static Scope *new_scope(Arena *a, Scope *parent, Stmt *owner, const char *proc_name) {
    Scope *sc = (Scope *)arena_alloc(a, sizeof(Scope));
    sc->parent = parent;
    sc->owner = owner;
    sc->proc_name = proc_name;
    sc->proc_scope = (owner && owner->kind == ST_PROC) ? sc : (parent ? parent->proc_scope : sc);
    sc->depth = parent ? parent->depth + 1 : 0;
    sc->next_label_id = 1;
    if (parent) {
        if (parent->nchildren >= parent->cap_children) {
            int32_t nc = parent->cap_children ? parent->cap_children * 2 : 8;
            Scope **na = (Scope **)arena_alloc(a, (size_t)nc * sizeof(Scope *));
            if (parent->nchildren > 0) memcpy(na, parent->children, (size_t)parent->nchildren * sizeof(Scope *));
            parent->children = na;
            parent->cap_children = nc;
        }
        parent->children[parent->nchildren++] = sc;
    }
    return sc;
}

static void scope_add_sym(Arena *a, Scope *sc, Sym *sym) {
    if (sc->nsyms >= sc->cap_syms) {
        int32_t nc = sc->cap_syms ? sc->cap_syms * 2 : 32;
        Sym **ns = (Sym **)arena_alloc(a, (size_t)nc * sizeof(Sym *));
        if (sc->nsyms > 0) memcpy(ns, sc->syms, (size_t)sc->nsyms * sizeof(Sym *));
        sc->syms = ns;
        sc->cap_syms = nc;
    }
    sc->syms[sc->nsyms++] = sym;
}

static void struct_add_field(Arena *a, Type *st, Sym *fld) {
    if (st->nfields >= st->cap_fields) {
        int32_t nc = st->cap_fields ? st->cap_fields * 2 : 16;
        Sym **nf = (Sym **)arena_alloc(a, (size_t)nc * sizeof(Sym *));
        if (st->nfields > 0) memcpy(nf, st->fields, (size_t)st->nfields * sizeof(Sym *));
        st->fields = nf;
        st->cap_fields = nc;
    }
    st->fields[st->nfields++] = fld;
}

Sym *pl1_scope_lookup_local(Scope *sc, const char *name) {
    if (!sc || !name) return NULL;
    for (int32_t i = 0; i < sc->nsyms; i++) {
        if (strcmp(sc->syms[i]->name, name) == 0) return sc->syms[i];
    }
    return NULL;
}

Sym *pl1_scope_lookup(Scope *sc, const char *name) {
    for (Scope *s = sc; s != NULL; s = s->parent) {
        Sym *found = pl1_scope_lookup_local(s, name);
        if (found) return found;
    }
    return NULL;
}

/* Search for a member name anywhere inside a struct type (handles PL/I partial qualification!) */
static Sym *find_member_rec(Type *st, const char *name, int64_t base_bit_off, int64_t *out_bit_off) {
    if (!st || st->kind != TY_STRUCT) return NULL;
    /* Direct child match first */
    for (int32_t i = 0; i < st->nfields; i++) {
        Sym *f = st->fields[i];
        if (strcmp(f->name, name) == 0) {
            if (out_bit_off) *out_bit_off = base_bit_off + f->bit_offset;
            return f;
        }
    }
    /* Recursive descendant match */
    for (int32_t i = 0; i < st->nfields; i++) {
        Sym *f = st->fields[i];
        if (f->ty && f->ty->kind == TY_STRUCT && f->ty->ndims == 0) {
            Sym *sub = find_member_rec(f->ty, name, base_bit_off + f->bit_offset, out_bit_off);
            if (sub) return sub;
        }
    }
    return NULL;
}

Sym *pl1_resolve_member(Scope *sc, Type *struct_ty, const char *field_name, int64_t *out_bit_off) {
    (void)sc;
    return find_member_rec(struct_ty, field_name, 0, out_bit_off);
}

/* ========================================================================= */
/* Constant Expression Evaluation                                            */
/* ========================================================================= */

bool pl1_eval_const_int(Scope *sc, Expr *e, int64_t *out) {
    if (!e) return false;
    switch (e->kind) {
        case EX_INT:
            *out = e->ival;
            return true;
        case EX_PAREN:
            return pl1_eval_const_int(sc, e->lhs, out);
        case EX_UNOP: {
            int64_t v = 0;
            if (!pl1_eval_const_int(sc, e->lhs, &v)) return false;
            if (e->uop == UOP_POS) { *out = v; return true; }
            if (e->uop == UOP_NEG) { *out = -v; return true; }
            if (e->uop == UOP_NOT) { *out = !v; return true; }
            return false;
        }
        case EX_BINOP: {
            int64_t a = 0, b = 0;
            if (!pl1_eval_const_int(sc, e->lhs, &a) || !pl1_eval_const_int(sc, e->rhs, &b)) return false;
            switch (e->bop) {
                case BOP_ADD: *out = a + b; return true;
                case BOP_SUB: *out = a - b; return true;
                case BOP_MUL: *out = a * b; return true;
                case BOP_DIV: if (b == 0) return false; *out = a / b; return true;
                case BOP_POW: {
                    int64_t r = 1;
                    for (int64_t k = 0; k < b; k++) r *= a;
                    *out = r;
                    return true;
                }
                case BOP_CONCAT:
                case BOP_AND:
                case BOP_OR:
                case BOP_EQ:
                case BOP_NE:
                case BOP_LT:
                case BOP_LE:
                case BOP_GT:
                case BOP_GE:
                    return false;
            }
            return false;
        }
        case EX_IDENT: {
            Sym *s = pl1_scope_lookup(sc, e->sval);
            if (s && (s->sc == SC_CONST || s->sc == SC_STATIC_INT) && s->ninit == 1 && s->init_vals) {
                return pl1_eval_const_int(sc, s->init_vals[0], out);
            }
            return false;
        }
        case EX_CALL: {
            /* Handle compile-time constant builtins: hbound, lbound, dim, length, divide, max, min */
            if (e->lhs && e->lhs->kind == EX_IDENT) {
                const char *fn = e->lhs->sval;
                if (str_ieq(fn, "divide") && e->nargs >= 2) {
                    int64_t a = 0, b = 0;
                    if (pl1_eval_const_int(sc, e->args[0], &a) && pl1_eval_const_int(sc, e->args[1], &b) && b != 0) {
                        *out = a / b;
                        return true;
                    }
                } else if ((str_ieq(fn, "max") || str_ieq(fn, "min")) && e->nargs >= 2) {
                    int64_t acc = 0;
                    if (!pl1_eval_const_int(sc, e->args[0], &acc)) return false;
                    for (int32_t i = 1; i < e->nargs; i++) {
                        int64_t v = 0;
                        if (!pl1_eval_const_int(sc, e->args[i], &v)) return false;
                        if (str_ieq(fn, "max") ? (v > acc) : (v < acc)) acc = v;
                    }
                    *out = acc;
                    return true;
                } else if (str_ieq(fn, "length") && e->nargs == 1) {
                    if (e->args[0]->kind == EX_STR || e->args[0]->kind == EX_BIT) {
                        *out = (int64_t)e->args[0]->slen;
                        return true;
                    }
                    if (e->args[0]->kind == EX_IDENT) {
                        Sym *s = pl1_scope_lookup(sc, e->args[0]->sval);
                        if (s && s->ty && (s->ty->kind == TY_CHAR || s->ty->kind == TY_BIT) && !s->ty->is_varying) {
                            *out = s->ty->c_len;
                            return true;
                        }
                    }
                } else if ((str_ieq(fn, "hbound") || str_ieq(fn, "lbound") || str_ieq(fn, "dim")) &&
                           e->nargs >= 1 && e->args[0]->kind == EX_IDENT) {
                    Sym *s = pl1_scope_lookup(sc, e->args[0]->sval);
                    int64_t d = 1;
                    if (e->nargs >= 2) pl1_eval_const_int(sc, e->args[1], &d);
                    if (s && s->ty && d >= 1 && d <= s->ty->ndims) {
                        DimSpec *ds = &s->ty->dims[d - 1];
                        int64_t lo = ds->lo ? ds->c_lo : 1;
                        int64_t hi = ds->c_hi;
                        if (ds->lo) pl1_eval_const_int(sc, ds->lo, &lo);
                        if (ds->hi) pl1_eval_const_int(sc, ds->hi, &hi);
                        if (str_ieq(fn, "lbound")) { *out = lo; return true; }
                        if (str_ieq(fn, "hbound")) { *out = hi; return true; }
                        if (str_ieq(fn, "dim")) { *out = hi - lo + 1; return true; }
                    }
                }
            }
            return false;
        }
        case EX_FLOAT:
        case EX_STR:
        case EX_BIT:
        case EX_QUAL:
        case EX_PTR_QUAL:
        case EX_STAR:
        case EX_REFER:
            return false;
    }
    return false;
}

/* ========================================================================= */
/* Init Flattening                                                           */
/* ========================================================================= */

typedef struct ExprVec {
    Expr  **data;
    int32_t len;
    int32_t cap;
} ExprVec;

static void exprvec_push(Arena *a, ExprVec *v, Expr *e) {
    if (v->len >= v->cap) {
        int32_t nc = v->cap ? v->cap * 2 : 16;
        Expr **nd = (Expr **)arena_alloc(a, (size_t)nc * sizeof(Expr *));
        if (v->len > 0) memcpy(nd, v->data, (size_t)v->len * sizeof(Expr *));
        v->data = nd;
        v->cap = nc;
    }
    v->data[v->len++] = e;
}

static void flatten_inits(Arena *a, Scope *sc, const InitItem *items, int32_t n, ExprVec *out) {
    for (int32_t i = 0; i < n; i++) {
        int64_t rep = items[i].rep;
        if (rep < 0 && items[i].rep_expr) {
            if (!pl1_eval_const_int(sc, items[i].rep_expr, &rep)) rep = 1;
        }
        if (rep < 0) rep = 0;
        if (rep > 65536) rep = 65536;
        for (int64_t r = 0; r < rep; r++) {
            if (items[i].sub && items[i].nsub > 0) {
                flatten_inits(a, sc, items[i].sub, items[i].nsub, out);
            } else if (items[i].val) {
                exprvec_push(a, out, items[i].val);
            }
        }
    }
}

/* ========================================================================= */
/* Layout Computation (Matches Portable Multics get_size/declare_structure)  */
/* ========================================================================= */

static int64_t align_up(int64_t val, int64_t align) {
    if (align <= 1) return val;
    return (val + align - 1) / align * align;
}

static void eval_type_extents(Scope *sc, Type *ty) {
    if (!ty) return;
    if (ty->len_expr) {
        int64_t v = 0;
        if (pl1_eval_const_int(sc, ty->len_expr, &v)) {
            ty->c_len = v;
        }
    }
    for (int32_t i = 0; i < ty->ndims; i++) {
        DimSpec *ds = &ty->dims[i];
        ds->c_lo = 1;
        if (ds->lo) {
            int64_t v = 1;
            if (pl1_eval_const_int(sc, ds->lo, &v)) ds->c_lo = v;
        }
        if (ds->hi && !ds->is_star) {
            int64_t v = 1;
            if (pl1_eval_const_int(sc, ds->hi, &v)) ds->c_hi = v;
        }
    }
    if (ty->kind == TY_STRUCT) {
        for (int32_t i = 0; i < ty->nfields; i++) {
            eval_type_extents(sc, ty->fields[i]->ty);
        }
    }
}

void pl1_compute_layout(Pl1Compiler *cc, Type *ty) {
    if (!ty || ty->layout_done) return;
    ty->layout_done = true;

    int64_t pb = cc->ptr_bytes; /* 8 on 64-bit, 4 on 32-bit */
    int64_t elem_bits = 0;
    int64_t align = 4;

    switch (ty->kind) {
        case TY_VOID:
            elem_bits = 0;
            align = 1;
            break;
        case TY_UNKNOWN:
        case TY_FIXED_BIN:
            if (ty->scale != 0) {
                elem_bits = 64;
                align = 8;
            } else if (ty->prec > 31) {
                elem_bits = 64;
                align = 8;
            } else {
                elem_bits = 32;
                align = 4;
            }
            break;
        case TY_FLOAT_BIN:
            if (ty->prec > 27) {
                elem_bits = 64;
                align = 8;
            } else {
                elem_bits = 32;
                align = 4;
            }
            break;
        case TY_FIXED_DEC:
        case TY_FLOAT_DEC:
            elem_bits = 64;
            align = 8;
            break;
        case TY_BIT:
            if (ty->is_varying) {
                int64_t nb = (ty->c_len + 7) / 8;
                elem_bits = 32 + nb * 8;
                align = 4;
            } else {
                elem_bits = ty->has_refer ? 0 : (ty->c_len > 0 ? ty->c_len : 1);
                if (ty->is_aligned && !ty->is_unaligned) {
                    align = 4;
                    elem_bits = align_up(elem_bits, 32);
                } else {
                    align = 0; /* bit-packed! */
                }
                ty->is_bit_only = !ty->is_varying;
            }
            break;
        case TY_CHAR:
        case TY_PICTURE:
            if (ty->is_varying) {
                elem_bits = 32 + (ty->c_len > 0 ? ty->c_len : 0) * 8;
                align = 4;
            } else {
                elem_bits = ty->has_refer ? 0 : (ty->c_len > 0 ? ty->c_len : 1) * 8;
                align = (ty->is_aligned && !ty->is_unaligned) ? 4 : 1;
                ty->is_char_only = !ty->is_varying;
            }
            break;
        case TY_PTR:
        case TY_AREA:
        case TY_FILE:
        case TY_FORMAT:
            elem_bits = pb * 8;
            align = pb;
            break;
        case TY_OFFSET:
        case TY_CONDITION:
            elem_bits = 32;
            align = 4;
            break;
        case TY_LABEL:
        case TY_ENTRY:
            elem_bits = pb * 2 * 8; /* 16 bytes on 64-bit */
            align = pb;
            break;
        case TY_STRUCT: {
            int64_t bit_off = 0;
            int64_t max_align = 1;
            bool all_bit = (ty->nfields > 0);
            bool all_char = (ty->nfields > 0);

            for (int32_t i = 0; i < ty->nfields; i++) {
                Sym *f = ty->fields[i];
                pl1_compute_layout(cc, f->ty);
                Type *ft = f->ty;

                if (!ft->is_bit_only || ft->is_varying) all_bit = false;
                if (!ft->is_char_only || ft->is_varying) all_char = false;

                bool pack_bit = (ft->align_bytes == 0) &&
                                ((ft->kind == TY_BIT && !ft->is_varying && !ft->is_aligned) ||
                                 (ft->kind == TY_STRUCT && ft->is_bit_only && !ft->is_aligned));
                if (pack_bit) {
                    f->bit_offset = bit_off;
                    f->byte_offset = bit_off / 8;
                    bit_off += ft->size_bits;
                } else {
                    int64_t fa = ft->align_bytes > 0 ? ft->align_bytes : 1;
                    if (fa > max_align) max_align = fa;
                    bit_off = align_up(bit_off, fa * 8);
                    f->bit_offset = bit_off;
                    f->byte_offset = bit_off / 8;
                    bit_off += ft->size_bits;
                }
            }
            ty->is_bit_only = all_bit;
            ty->is_char_only = all_char;
            if (all_bit && !ty->is_aligned) {
                elem_bits = bit_off;
                align = 0;
            } else {
                if (ty->is_aligned && max_align < 4) max_align = 4;
                align = max_align;
                elem_bits = bit_off;
                if (!all_bit && !all_char) {
                    elem_bits = align_up(elem_bits, align * 8);
                }
            }
            break;
        }
    }

    /* Handle array dimensions (row-major: last dim varies fastest) */
    if (ty->ndims > 0) {
        int64_t stride = elem_bits;
        if (align > 0) stride = align_up(stride, align * 8);
        else if (ty->kind == TY_BIT && ty->is_aligned && !ty->is_unaligned) {
            stride = align_up(stride, 32);
        }
        int64_t total_elems = 1;
        for (int32_t d = ty->ndims - 1; d >= 0; d--) {
            ty->dims[d].stride_bits = stride;
            int64_t cnt = 1;
            if (ty->has_refer || ty->dims[d].is_star) {
                cnt = 0;
            } else {
                cnt = ty->dims[d].c_hi - ty->dims[d].c_lo + 1;
                if (cnt < 0) cnt = 0;
            }
            stride *= cnt;
            total_elems *= cnt;
        }
        (void)total_elems;
        ty->size_bits = stride;
        ty->align_bytes = align > 0 ? align : 1;
        ty->size_bytes = (ty->size_bits + 7) / 8;
        if (ty->align_bytes > 1) ty->size_bytes = align_up(ty->size_bytes, ty->align_bytes);
    } else {
        ty->size_bits = elem_bits;
        ty->align_bytes = align;
        int64_t eff_align = align > 0 ? align : 1;
        ty->size_bytes = (elem_bits + 7) / 8;
        if (eff_align > 1) ty->size_bytes = align_up(ty->size_bytes, eff_align);
    }
}

/* ========================================================================= */
/* `like` Deep Clone                                                         */
/* ========================================================================= */

static Sym *find_like_target(Scope *sc, const char *target) {
    /* Split dotted path a.b.c */
    const char *dot = strchr(target, '.');
    if (!dot) {
        Sym *s = pl1_scope_lookup(sc, target);
        if (s) return s;
        /* Also search fields of any struct in scope */
        for (Scope *cur_sc = sc; cur_sc != NULL; cur_sc = cur_sc->parent) {
            for (int32_t i = 0; i < cur_sc->nsyms; i++) {
                Sym *cand = cur_sc->syms[i];
                if (cand->ty && cand->ty->kind == TY_STRUCT) {
                    Sym *m = find_member_rec(cand->ty, target, 0, NULL);
                    if (m) return m;
                }
            }
        }
        return NULL;
    }
    char first[128];
    size_t fl = (size_t)(dot - target);
    if (fl >= sizeof(first)) fl = sizeof(first) - 1;
    memcpy(first, target, fl);
    first[fl] = '\0';
    Sym *cur_s = pl1_scope_lookup(sc, first);
    if (!cur_s) return NULL;
    const char *p = dot + 1;
    while (*p && cur_s && cur_s->ty && cur_s->ty->kind == TY_STRUCT) {
        const char *nd = strchr(p, '.');
        char seg[128];
        size_t sl = nd ? (size_t)(nd - p) : strlen(p);
        if (sl >= sizeof(seg)) sl = sizeof(seg) - 1;
        memcpy(seg, p, sl);
        seg[sl] = '\0';
        cur_s = find_member_rec(cur_s->ty, seg, 0, NULL);
        p = nd ? nd + 1 : p + sl;
    }
    return cur_s;
}

static Type *clone_type(Arena *a, const Type *src);

static Sym *clone_field(Arena *a, const Sym *src, Sym *new_parent, Scope *owner_scope) {
    Sym *s = (Sym *)arena_alloc(a, sizeof(Sym));
    *s = *src;
    s->parent = new_parent;
    s->owner_scope = owner_scope;
    s->ty = clone_type(a, src->ty);
    if (s->ty->kind == TY_STRUCT) {
        s->ty->fields = NULL;
        s->ty->nfields = 0;
        s->ty->cap_fields = 0;
        for (int32_t i = 0; i < src->ty->nfields; i++) {
            Sym *cf = clone_field(a, src->ty->fields[i], s, owner_scope);
            struct_add_field(a, s->ty, cf);
        }
    }
    return s;
}

static Type *clone_type(Arena *a, const Type *src) {
    Type *t = (Type *)arena_alloc(a, sizeof(Type));
    *t = *src;
    t->layout_done = false;
    if (src->ndims > 0 && src->dims) {
        t->dims = (DimSpec *)arena_alloc(a, (size_t)src->ndims * sizeof(DimSpec));
        memcpy(t->dims, src->dims, (size_t)src->ndims * sizeof(DimSpec));
    }
    return t;
}

static void expand_likes_in_sym(Arena *a, Scope *sc, Sym *s) {
    if (!s) return;
    if (s->like_target && !s->like_expanded) {
        s->like_expanded = true;
        Sym *tgt = find_like_target(sc, s->like_target);
        if (tgt) {
            expand_likes_in_sym(a, sc, tgt);
            if (tgt->ty && tgt->ty->kind == TY_STRUCT) {
                s->ty->kind = TY_STRUCT;
                for (int32_t i = 0; i < tgt->ty->nfields; i++) {
                    Sym *cf = clone_field(a, tgt->ty->fields[i], s, sc);
                    struct_add_field(a, s->ty, cf);
                }
            } else if (tgt->ty) {
                int32_t nd = s->ty->ndims;
                DimSpec *ds = s->ty->dims;
                bool al = s->ty->is_aligned;
                bool un = s->ty->is_unaligned;
                *s->ty = *clone_type(a, tgt->ty);
                if (nd > 0) { s->ty->ndims = nd; s->ty->dims = ds; }
                if (al) s->ty->is_aligned = true;
                if (un) s->ty->is_unaligned = true;
            }
        }
    }
    if (s->ty && s->ty->kind == TY_STRUCT) {
        for (int32_t i = 0; i < s->ty->nfields; i++) {
            expand_likes_in_sym(a, sc, s->ty->fields[i]);
        }
    }
}

/* ========================================================================= */
/* Declaration Processing for a Scope                                        */
/* ========================================================================= */

static StorageClass classify_dcl(const DclNode *dn) {
    if (dn->is_builtin) return SC_BUILTIN;
    if (dn->is_based) return SC_BASED;
    if (dn->is_defined) return SC_DEFINED;
    if (dn->is_entry_attr && !dn->is_variable && !dn->is_static) return SC_ENTRY_EXT;
    if (dn->is_external) return SC_STATIC_EXT;
    if (dn->is_constant && !dn->is_external) return SC_CONST;
    if (dn->is_static) return SC_STATIC_INT;
    if (dn->ty->kind == TY_CONDITION) return SC_CONDITION;
    return SC_AUTO;
}

static void propagate_struct_attrs(Sym *parent) {
    if (!parent || !parent->ty || parent->ty->kind != TY_STRUCT) return;
    for (int32_t i = 0; i < parent->ty->nfields; i++) {
        Sym *f = parent->ty->fields[i];
        /* Inherit aligned/unaligned unless explicitly overridden */
        if (!f->ty->is_aligned && !f->ty->is_unaligned) {
            if (parent->ty->is_unaligned) f->ty->is_unaligned = true;
            else if (parent->ty->is_aligned) {
                /* In PL/I: `1 s aligned, 2 b bit(1)` makes bit(1) unaligned ONLY if not aligned;
                   Wait: in PL/I, `aligned` on a struct propagates to members unless member says `unaligned`!
                   EXCEPT `1 block aligned based, 2 node_type bit(9) unaligned, 2 source_id structure unaligned, 3 file_number bit(8)`
                   where `source_id` is `unaligned` so `file_number` inherits `unaligned`!
                   AND in `v2pl1.pl1`: `1 ca aligned, 2 no_optimize bit(1)` -> `no_optimize` inherits `aligned` or stays `bit(1)`!
                   In fact, in `symbol.incl.pl1`:
                   `2 attributes structure aligned, 3 data_type structure unal, 4 structure bit(1)` -> `data_type` is `unal`, so `structure` inherits `unal`! */
                if (f->ty->kind != TY_BIT && f->ty->kind != TY_CHAR) {
                    f->ty->is_aligned = true;
                }
            }
        }
        propagate_struct_attrs(f);
    }
}

static void process_dcl_stmt(Pl1Compiler *cc, Scope *sc, Stmt *st) {
    Arena *a = &cc->arena;
    Sym *level_stack[64];
    int32_t level_num[64];
    int32_t sp = 0;

    for (int32_t i = 0; i < st->ndcls; i++) {
        DclNode *dn = &st->dcls[i];

        /* Determine if this is a structure parent (next item has strictly greater level) */
        bool is_struct = false;
        if (dn->level > 0 && i + 1 < st->ndcls && st->dcls[i + 1].level > dn->level) {
            is_struct = true;
        }
        if (is_struct) {
            dn->ty->kind = TY_STRUCT;
        } else if (dn->ty->kind == TY_UNKNOWN && !dn->is_like && !dn->is_builtin) {
            if (dn->is_entry_attr || dn->has_returns) dn->ty->kind = TY_ENTRY;
            else if (dn->is_label_attr) dn->ty->kind = TY_LABEL;
            else {
                /* PL/I default typing: I..N -> fixed bin(17), else float bin(27) -- wait:
                   in Multics PL/I, bare `dcl x ext static;` without type is rare, default fixed bin(17) */
                char c0 = dn->name ? (char)tolower((unsigned char)dn->name[0]) : 'i';
                if (c0 >= 'i' && c0 <= 'n') {
                    dn->ty->kind = TY_FIXED_BIN;
                    dn->ty->prec = 17;
                } else {
                    dn->ty->kind = TY_FIXED_BIN;
                    dn->ty->prec = 17;
                }
            }
        }

        Sym *sym = (Sym *)arena_alloc(a, sizeof(Sym));
        sym->name = dn->name;
        sym->ty = dn->ty;
        sym->level = dn->level;
        sym->owner_scope = sc;
        sym->sc = classify_dcl(dn);
        sym->based_ptr = dn->based_ptr;
        sym->defined_ref = dn->defined_ref;
        sym->pos_expr = dn->pos_expr;
        sym->is_entry_var = dn->is_entry_attr && (dn->is_variable || dn->is_static || dn->is_auto || dn->is_based);
        if (dn->is_entry_attr && dn->is_external && !dn->is_variable && !dn->is_static) {
            sym->sc = SC_ENTRY_EXT;
            sym->is_entry_var = false;
        }
        if (dn->is_entry_attr && dn->is_variable && dn->is_external) {
            sym->sc = SC_STATIC_EXT;
            sym->is_entry_var = true;
        }
        if (dn->is_entry_attr && !dn->is_variable && !dn->is_static && !dn->is_auto && !dn->is_based && !dn->is_defined) {
            sym->sc = SC_ENTRY_EXT;
            sym->is_entry_var = false;
        }
        sym->is_label_var = dn->is_label_attr;
        sym->is_options_var = dn->is_options_var;
        sym->is_options_main = dn->is_options_main;
        sym->has_returns = dn->has_returns;
        sym->ret_ty = dn->ret_ty;
        sym->param_tys = dn->param_tys;
        sym->nparam_tys = dn->nparam_tys;
        sym->like_target = dn->is_like ? dn->like_target : NULL;
        sym->is_c_extern = (strncmp(dn->name, "__pl1_", 6) == 0 || strncmp(dn->name, "pl1rt_", 6) == 0);

        if (sym->sc == SC_STATIC_EXT) {
            sym->mangled = pl1_mangle_ext_static(a, sym->name);
        } else if (sym->sc == SC_ENTRY_EXT) {
            sym->mangled = pl1_mangle_entry(a, sym->name);
        }

        /* Pop structure stack down to parent level */
        if (dn->level > 1) {
            while (sp > 0 && level_num[sp - 1] >= dn->level) sp--;
            if (sp > 0) {
                Sym *par = level_stack[sp - 1];
                sym->parent = par;
                struct_add_field(a, par->ty, sym);
            } else {
                scope_add_sym(a, sc, sym);
            }
            if (is_struct && sp < 64) {
                level_stack[sp] = sym;
                level_num[sp] = dn->level;
                sp++;
            }
        } else {
            sp = 0;
            /* Check if redeclaring a parameter or existing local symbol */
            Sym *existing = pl1_scope_lookup_local(sc, sym->name);
            if (existing && existing->sc == SC_PARAM) {
                /* Merge declaration into parameter symbol! */
                int32_t pidx = existing->param_index;
                *existing = *sym;
                existing->sc = SC_PARAM;
                existing->param_index = pidx;
                sym = existing;
            } else if (existing && existing->sc == SC_ENTRY_INT && sym->sc != SC_BASED) {
                /* Keep internal proc symbol unless declaring a based template of same name */
            } else if (!existing || ((existing->sc == SC_ENTRY_EXT || existing->sc == SC_ENTRY_INT) && sym->sc == SC_BASED)) {
                scope_add_sym(a, sc, sym);
            }
            if (dn->level == 1 && sp < 64) {
                level_stack[sp] = sym;
                level_num[sp] = 1;
                sp++;
            }
        }

        /* Save raw init items to flatten after all constants in scope are collected */
        if (dn->ninits > 0) {
            sym->has_init = true;
            /* Temporarily stash InitItem pointer in init_vals[0] via a helper pass right below?
               No, let's flatten immediately if simple, or re-flatten in second pass!
               We store InitItems directly by keeping ST_DCL -> sym link? Easier: flatten now AND
               re-flatten if needed; actually most constants in Multics are declared BEFORE use. */
            ExprVec ev;
            memset(&ev, 0, sizeof(ev));
            flatten_inits(a, sc, dn->inits, dn->ninits, &ev);
            sym->init_vals = ev.data;
            sym->ninit = ev.len;
        }
    }
}

/* ========================================================================= */
/* Collect Labels, Entries, Nested Procs, Declarations Recursively           */
/* ========================================================================= */

static void collect_stmt_list(Pl1Compiler *cc, Scope *sc, Stmt **body, int32_t nbody);

static void register_labels(Pl1Compiler *cc, Scope *sc, Stmt *st) {
    Arena *a = &cc->arena;
    Scope *psc = sc->proc_scope;
    for (int32_t i = 0; i < st->nlabels; i++) {
        LabelPrefix *lp = &st->labels[i];
        /* For ST_PROC / ST_ENTRY, labels name the procedure/entry, not a goto label */
        if (st->kind == ST_PROC || st->kind == ST_ENTRY) continue;
        Sym *existing = pl1_scope_lookup_local(psc, lp->name);
        if (lp->has_sub) {
            if (!existing) {
                Sym *s = (Sym *)arena_alloc(a, sizeof(Sym));
                s->name = lp->name;
                s->sc = SC_LABEL_CONST;
                s->ty = pl1_new_type(a, TY_LABEL);
                s->owner_scope = psc;
                s->is_label_arr = true;
                s->label_lo = (int32_t)lp->sub_val;
                s->label_hi = (int32_t)lp->sub_val;
                s->label_id = psc->next_label_id++;
                scope_add_sym(a, psc, s);
            } else {
                existing->is_label_arr = true;
                if ((int32_t)lp->sub_val < existing->label_lo) existing->label_lo = (int32_t)lp->sub_val;
                if ((int32_t)lp->sub_val > existing->label_hi) existing->label_hi = (int32_t)lp->sub_val;
            }
        } else {
            if (!existing) {
                Sym *s = (Sym *)arena_alloc(a, sizeof(Sym));
                s->name = lp->name;
                s->sc = SC_LABEL_CONST;
                s->ty = pl1_new_type(a, TY_LABEL);
                s->owner_scope = psc;
                s->label_id = psc->next_label_id++;
                scope_add_sym(a, psc, s);
            } else if (existing->sc != SC_LABEL_CONST) {
                /* Don't overwrite */
            }
        }
    }
}

static void add_proc_params(Pl1Compiler *cc, Scope *sc, Stmt *st) {
    Arena *a = &cc->arena;
    for (int32_t i = 0; i < st->nparams; i++) {
        const char *pnm = st->params[i];
        Sym *ex = pl1_scope_lookup_local(sc, pnm);
        if (!ex) {
            Sym *ps = (Sym *)arena_alloc(a, sizeof(Sym));
            ps->name = pnm;
            ps->sc = SC_PARAM;
            ps->ty = pl1_new_type(a, TY_FIXED_BIN);
            ps->ty->prec = 17;
            ps->owner_scope = sc;
            ps->param_index = i + 1;
            scope_add_sym(a, sc, ps);
        } else if (ex->sc == SC_AUTO) {
            ex->sc = SC_PARAM;
            ex->param_index = i + 1;
        }
    }
}

static void collect_stmt(Pl1Compiler *cc, Scope *sc, Stmt *st) {
    if (!st) return;
    Arena *a = &cc->arena;
    register_labels(cc, sc, st);

    switch (st->kind) {
        case ST_DCL:
            process_dcl_stmt(cc, sc, st);
            break;
        case ST_ENTRY: {
            Scope *psc = sc->proc_scope;
            st->entry_idx = psc->nentries + 1;
            Stmt **ne = (Stmt **)arena_alloc(a, (size_t)(psc->nentries + 1) * sizeof(Stmt *));
            if (psc->nentries > 0) memcpy(ne, psc->entries, (size_t)psc->nentries * sizeof(Stmt *));
            ne[psc->nentries] = st;
            psc->entries = ne;
            psc->nentries++;
            add_proc_params(cc, psc, st);
            /* Also register entry name(s) in root scope */
            const char *root_lbl = (psc->owner && psc->owner->nlabels > 0) ? psc->owner->labels[0].name : NULL;
            char seg_base[128];
            seg_base[0] = '\0';
            if (root_lbl) {
                const char *dl = strchr(root_lbl, '$');
                size_t bl = dl ? (size_t)(dl - root_lbl) : strlen(root_lbl);
                if (bl >= sizeof(seg_base)) bl = sizeof(seg_base) - 1;
                memcpy(seg_base, root_lbl, bl);
                seg_base[bl] = '\0';
            }
            Scope *reg_sc = (psc->parent != NULL) ? psc->parent : psc;
            for (int32_t i = 0; i < st->nlabels; i++) {
                const char *enm = st->labels[i].name;
                if (!pl1_scope_lookup_local(reg_sc, enm)) {
                    Sym *es = (Sym *)arena_alloc(a, sizeof(Sym));
                    es->name = enm;
                    es->sc = (psc->parent == NULL) ? SC_ENTRY_EXT : SC_ENTRY_INT;
                    es->ty = pl1_new_type(a, TY_ENTRY);
                    if (psc->parent == NULL && seg_base[0] && !strchr(enm, '$')) {
                        char qnm[256];
                        snprintf(qnm, sizeof(qnm), "%s$%s", seg_base, enm);
                        es->mangled = pl1_mangle_entry(a, qnm);
                    } else if (psc->parent != NULL) {
                        char qnm[256];
                        snprintf(qnm, sizeof(qnm), "%s__e_%s", psc->proc_name, enm);
                        for (char *cp = qnm; *cp; cp++) if (*cp == '$') *cp = '_';
                        es->mangled = arena_strdup(a, qnm, strlen(qnm));
                    } else {
                        es->mangled = pl1_mangle_entry(a, enm);
                    }
                    es->has_returns = st->has_returns;
                    es->ret_ty = st->ret_ty;
                    es->owner_scope = reg_sc;
                    scope_add_sym(a, reg_sc, es);
                }
            }
            break;
        }
        case ST_PROC: {
            sc->proc_scope->has_nested_procs = true;
            const char *nm = (st->nlabels > 0) ? st->labels[0].name : "anon_proc";
            char mname[256];
            snprintf(mname, sizeof(mname), "%s__%s_%d",
                     sc->proc_scope->proc_name, nm, st->line);
            char *mangled = arena_strdup(a, mname, strlen(mname));
            Scope *child = new_scope(a, sc, st, mangled);
            st->scope = child;

            /* Register internal proc symbol in enclosing scope */
            for (int32_t i = 0; i < st->nlabels; i++) {
                Sym *ps = (Sym *)arena_alloc(a, sizeof(Sym));
                ps->name = st->labels[i].name;
                ps->sc = SC_ENTRY_INT;
                ps->ty = pl1_new_type(a, TY_ENTRY);
                ps->mangled = mangled;
                ps->has_returns = st->has_returns;
                ps->ret_ty = st->ret_ty;
                ps->proc_stmt = st;
                ps->owner_scope = sc;
                scope_add_sym(a, sc, ps);
            }
            add_proc_params(cc, child, st);
            collect_stmt_list(cc, child, st->body, st->nbody);
            break;
        }
        case ST_BEGIN: {
            Scope *child = new_scope(a, sc, st, sc->proc_scope->proc_name);
            st->scope = child;
            collect_stmt_list(cc, child, st->body, st->nbody);
            break;
        }
        case ST_DO_SIMPLE:
        case ST_DO_WHILE:
        case ST_DO_ITER:
            collect_stmt_list(cc, sc, st->body, st->nbody);
            break;
        case ST_IF:
            collect_stmt(cc, sc, st->then_stmt);
            collect_stmt(cc, sc, st->else_stmt);
            break;
        case ST_ON:
            collect_stmt(cc, sc, st->on_unit);
            break;
        case ST_NULL:
        case ST_ASSIGN:
        case ST_CALL:
        case ST_GOTO:
        case ST_RETURN:
        case ST_ALLOC:
        case ST_FREE:
        case ST_LEAVE:
        case ST_STOP:
        case ST_REVERT:
        case ST_SIGNAL:
        case ST_PUT:
        case ST_GET:
        case ST_OPEN:
        case ST_CLOSE:
            break;
    }
}

static void collect_stmt_list(Pl1Compiler *cc, Scope *sc, Stmt **body, int32_t nbody) {
    /* Pass 1: process all ST_DCL and ST_ENTRY first so constants & params exist */
    for (int32_t i = 0; i < nbody; i++) {
        if (body[i]->kind == ST_DCL || body[i]->kind == ST_ENTRY) {
            collect_stmt(cc, sc, body[i]);
        }
    }
    /* Pass 2: process remaining statements (nested procs, begins, loops, labels) */
    for (int32_t i = 0; i < nbody; i++) {
        if (body[i]->kind != ST_DCL && body[i]->kind != ST_ENTRY) {
            collect_stmt(cc, sc, body[i]);
        }
    }
}

/* ========================================================================= */
/* Finalize Scope Layouts & Display Frames                                   */
/* ========================================================================= */

static void expand_like_in_type(Arena *a, Scope *sc, Type *ty) {
    if (!ty || !ty->like_target) return;
    const char *lt = ty->like_target;
    ty->like_target = NULL;
    Sym *tgt = find_like_target(sc, lt);
    if (!tgt) return;
    expand_likes_in_sym(a, sc, tgt);
    if (tgt->ty && tgt->ty->kind == TY_STRUCT) {
        ty->kind = TY_STRUCT;
        ty->fields = NULL;
        ty->nfields = 0;
        ty->cap_fields = 0;
        for (int32_t i = 0; i < tgt->ty->nfields; i++) {
            Sym *cf = clone_field(a, tgt->ty->fields[i], NULL, sc);
            struct_add_field(a, ty, cf);
        }
    } else if (tgt->ty) {
        int32_t nd = ty->ndims;
        DimSpec *ds = ty->dims;
        bool al = ty->is_aligned;
        bool un = ty->is_unaligned;
        *ty = *clone_type(a, tgt->ty);
        if (nd > 0) { ty->ndims = nd; ty->dims = ds; }
        if (al) ty->is_aligned = true;
        if (un) ty->is_unaligned = true;
    }
}

static void finalize_scope_types(Pl1Compiler *cc, Scope *sc) {
    Arena *a = &cc->arena;
    /* 1. Expand `like` targets */
    for (int32_t i = 0; i < sc->nsyms; i++) {
        expand_likes_in_sym(a, sc, sc->syms[i]);
    }
    /* 2. Propagate struct attributes & evaluate constant extents & compute layout */
    for (int32_t i = 0; i < sc->nsyms; i++) {
        Sym *s = sc->syms[i];
        propagate_struct_attrs(s);
        eval_type_extents(sc, s->ty);
        pl1_compute_layout(cc, s->ty);
        if (s->ret_ty) {
            expand_like_in_type(a, sc, s->ret_ty);
            eval_type_extents(sc, s->ret_ty);
            pl1_compute_layout(cc, s->ret_ty);
        }
    }
    if (sc->owner && sc->owner->ret_ty) {
        expand_like_in_type(a, sc, sc->owner->ret_ty);
        eval_type_extents(sc, sc->owner->ret_ty);
        pl1_compute_layout(cc, sc->owner->ret_ty);
    }
    for (int32_t i = 0; i < sc->nentries; i++) {
        if (sc->entries[i]->ret_ty) {
            expand_like_in_type(a, sc, sc->entries[i]->ret_ty);
            eval_type_extents(sc, sc->entries[i]->ret_ty);
            pl1_compute_layout(cc, sc->entries[i]->ret_ty);
        }
    }
    /* Populate param_tys for internal procedures (SC_ENTRY_INT) so callers convert varying <-> non-varying cleanly! */
    for (int32_t i = 0; i < sc->nsyms; i++) {
        Sym *s = sc->syms[i];
        if (s->sc == SC_ENTRY_INT && s->proc_stmt && s->proc_stmt->scope && s->proc_stmt->nparams > 0 && s->nparam_tys == 0) {
            int32_t np = s->proc_stmt->nparams;
            s->param_tys = (Type **)arena_alloc(a, (size_t)np * sizeof(Type *));
            s->nparam_tys = np;
            for (int32_t j = 0; j < np; j++) {
                Sym *ps = pl1_scope_lookup_local(s->proc_stmt->scope, s->proc_stmt->params[j]);
                s->param_tys[j] = (ps && ps->ty) ? ps->ty : pl1_new_type(a, TY_UNKNOWN);
            }
        }
    }
    for (int32_t i = 0; i < sc->nchildren; i++) {
        finalize_scope_types(cc, sc->children[i]);
    }
}

/* Mark variables captured by nested procs or used in label-variable assignments */
static void scan_captures_expr(Scope *cur_sc, Expr *e);
static void scan_captures_stmt(Scope *cur_sc, Stmt *st);

static void scan_captures_expr(Scope *cur_sc, Expr *e) {
    if (!e) return;
    if (e->kind == EX_IDENT) {
        Sym *s = pl1_scope_lookup(cur_sc, e->sval);
        if (s && s->owner_scope && s->owner_scope->proc_scope != cur_sc->proc_scope) {
            if (s->sc == SC_AUTO || s->sc == SC_PARAM) {
                s->in_frame = true;
            } else if (s->sc == SC_LABEL_CONST) {
                s->owner_scope->proc_scope->has_nonlocal_targets = true;
            }
        }
        /* If taking address of label constant (assigning to label variable), mark proc as non-local target */
        if (s && s->sc == SC_LABEL_CONST) {
            s->owner_scope->proc_scope->has_nonlocal_targets = true;
        }
        return;
    }
    scan_captures_expr(cur_sc, e->lhs);
    scan_captures_expr(cur_sc, e->rhs);
    for (int32_t i = 0; i < e->nargs; i++) {
        scan_captures_expr(cur_sc, e->args[i]);
    }
}

static void scan_captures_stmt(Scope *cur_sc, Stmt *st) {
    if (!st) return;
    switch (st->kind) {
        case ST_PROC:
            for (int32_t i = 0; i < st->nbody; i++) scan_captures_stmt(st->scope, st->body[i]);
            break;
        case ST_BEGIN:
            for (int32_t i = 0; i < st->nbody; i++) scan_captures_stmt(st->scope, st->body[i]);
            break;
        case ST_DO_SIMPLE:
        case ST_DO_WHILE:
        case ST_DO_ITER:
            scan_captures_expr(cur_sc, st->cond);
            scan_captures_expr(cur_sc, st->do_var);
            for (int32_t i = 0; i < st->ndo_specs; i++) {
                scan_captures_expr(cur_sc, st->do_specs[i].init);
                scan_captures_expr(cur_sc, st->do_specs[i].to);
                scan_captures_expr(cur_sc, st->do_specs[i].by);
                scan_captures_expr(cur_sc, st->do_specs[i].repeat);
                scan_captures_expr(cur_sc, st->do_specs[i].while_cond);
                scan_captures_expr(cur_sc, st->do_specs[i].until_cond);
            }
            for (int32_t i = 0; i < st->nbody; i++) scan_captures_stmt(cur_sc, st->body[i]);
            break;
        case ST_IF:
            scan_captures_expr(cur_sc, st->cond);
            scan_captures_stmt(cur_sc, st->then_stmt);
            scan_captures_stmt(cur_sc, st->else_stmt);
            break;
        case ST_ASSIGN:
            for (int32_t i = 0; i < st->nlhs; i++) scan_captures_expr(cur_sc, st->lhs_list[i]);
            scan_captures_expr(cur_sc, st->rhs);
            break;
        case ST_CALL:
        case ST_RETURN:
            scan_captures_expr(cur_sc, st->expr);
            break;
        case ST_GOTO:
            /* Local goto to constant label doesn't force nonlocal unless across procs;
               Wait: scan_captures_expr marks label if it's in an outer proc! */
            if (st->expr && st->expr->kind == EX_IDENT) {
                Sym *s = pl1_scope_lookup(cur_sc, st->expr->sval);
                if (s && s->owner_scope && s->owner_scope->proc_scope != cur_sc->proc_scope) {
                    s->owner_scope->proc_scope->has_nonlocal_targets = true;
                }
            } else {
                scan_captures_expr(cur_sc, st->expr);
            }
            break;
        case ST_ALLOC:
        case ST_FREE:
            scan_captures_expr(cur_sc, st->alloc_var);
            scan_captures_expr(cur_sc, st->alloc_in);
            scan_captures_expr(cur_sc, st->alloc_set);
            break;
        case ST_PUT:
        case ST_GET:
            for (int32_t i = 0; i < st->nio_items; i++) scan_captures_expr(cur_sc, st->io_items[i]);
            break;
        case ST_NULL:
        case ST_DCL:
        case ST_ENTRY:
        case ST_LEAVE:
        case ST_STOP:
        case ST_ON:
        case ST_REVERT:
        case ST_SIGNAL:
        case ST_OPEN:
        case ST_CLOSE:
            break;
    }
}

/* Compute display frame offsets for every proc scope:
   Offset 0 of every frame stores `ptr parent_frame` (static link chain!) */
static void layout_display_frames(Pl1Compiler *cc, Scope *sc) {
    if (sc->owner && sc->owner->kind == ST_PROC) {
        int64_t off = cc->ptr_bytes; /* slot 0 = parent_env ptr */
        /* Include all SC_AUTO and SC_PARAM in this proc if has_nested_procs, or any in_frame sym */
        for (int32_t i = 0; i < sc->nsyms; i++) {
            Sym *s = sc->syms[i];
            if (s->sc == SC_AUTO) {
                if (sc->has_nested_procs || s->in_frame) {
                    s->in_frame = true;
                    int64_t al = s->ty->align_bytes > 0 ? s->ty->align_bytes : 1;
                    off = align_up(off, al);
                    s->byte_offset = off;
                    int64_t sz = s->ty->size_bytes > 0 ? s->ty->size_bytes : 8;
                    off += sz;
                }
            } else if (s->sc == SC_PARAM) {
                if (sc->has_nested_procs || s->in_frame) {
                    s->in_frame = true;
                    /* Parameter pointer slot in frame */
                    off = align_up(off, cc->ptr_bytes);
                    s->byte_offset = off;
                    off += cc->ptr_bytes * 2; /* ptr to data + i64 desc/len */
                }
            }
        }
        sc->frame_size = align_up(off, 8);
    }
    for (int32_t i = 0; i < sc->nchildren; i++) {
        layout_display_frames(cc, sc->children[i]);
    }
}

bool pl1_sema_unit(Pl1Compiler *cc, Stmt *root) {
    if (!root || root->kind != ST_PROC) return false;
    Arena *a = &cc->arena;
    const char *root_nm = (root->nlabels > 0) ? root->labels[0].name : "main";
    char *mangled = pl1_mangle_entry(a, root_nm);

    Scope *root_sc = new_scope(a, NULL, root, mangled);
    root->scope = root_sc;

    /* Register root proc label(s) as external entries for recursion */
    for (int32_t i = 0; i < root->nlabels; i++) {
        Sym *es = (Sym *)arena_alloc(a, sizeof(Sym));
        es->name = root->labels[i].name;
        es->sc = SC_ENTRY_EXT;
        es->ty = pl1_new_type(a, TY_ENTRY);
        es->mangled = pl1_mangle_entry(a, es->name);
        es->has_returns = root->has_returns;
        es->ret_ty = root->ret_ty;
        es->owner_scope = root_sc;
        scope_add_sym(a, root_sc, es);
    }

    add_proc_params(cc, root_sc, root);
    collect_stmt_list(cc, root_sc, root->body, root->nbody);
    finalize_scope_types(cc, root_sc);
    for (int32_t i = 0; i < root->nbody; i++) {
        scan_captures_stmt(root_sc, root->body[i]);
    }
    layout_display_frames(cc, root_sc);
    return cc->error_count == 0;
}
