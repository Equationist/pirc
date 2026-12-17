/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Unified static tree template evaluator (eval_tmpl), structural pattern matcher,
 * type-shape guard matcher, and fixed-point rewrite engine.
 */

#include "boot/boot.h"

#include <stdlib.h>
#include <string.h>

/* ========================================================================= */
/* Unified Static Tree Template Evaluator (Grammar Actions & Rewrite RHS)    */
/* ========================================================================= */

typedef struct NodeVec {
    Node **data;
    uint32_t count;
    uint32_t cap;
} NodeVec;

static void nodevec_push(NodeVec *v, Node *n) {
    if (v->count >= v->cap) {
        v->cap = v->cap ? v->cap * 2 : 16;
        v->data = (Node **)realloc(v->data, sizeof(Node *) * v->cap);
        if (!v->data) abort();
    }
    v->data[v->count++] = n;
}

/* Universal splice `..x`: flatten lists recursively, skip NULL/NODE_NONE, else append */
static void splice_into(NodeVec *v, Node *n) {
    if (!n || n->kind == NODE_NONE) return;
    if (n->kind == NODE_LIST) {
        for (uint32_t i = 0; i < n->nkids; i++) {
            splice_into(v, n->kids[i]);
        }
        return;
    }
    nodevec_push(v, n);
}

static const EnvBinding *env_find(const EnvBinding *env, uint32_t nenv, const char *name) {
    for (uint32_t i = 0; i < nenv; i++) {
        if (env[i].name == name || strcmp(env[i].name, name) == 0) {
            return &env[i];
        }
    }
    return NULL;
}

static Node *env_lookup(const EnvBinding *env, uint32_t nenv, const char *name) {
    const EnvBinding *b = env_find(env, nenv, name);
    return b ? b->val : NULL;
}

static const char *resolve_gensym(PmlSpec *spec, const char *base,
                                  uint32_t *counter,
                                  const char **gs_keys, const char **gs_vals, uint32_t *n_gs) {
    for (uint32_t i = 0; i < *n_gs; i++) {
        if (gs_keys[i] == base || strcmp(gs_keys[i], base) == 0) {
            return gs_vals[i];
        }
    }
    uint32_t id = (*counter)++;
    const char *fresh = intern_fmt(&spec->intern, "__g%u_%s", id, base);
    if (*n_gs < 32) {
        gs_keys[*n_gs] = base;
        gs_vals[*n_gs] = fresh;
        (*n_gs)++;
    }
    return fresh;
}

Node *eval_tmpl(PmlSpec *spec, const Tmpl *t,
                const EnvBinding *env, uint32_t nenv,
                uint32_t *gensym_counter,
                const char **gs_keys, const char **gs_vals, uint32_t *n_gs,
                uint32_t line, uint32_t col) {
    if (!t) return NULL;
    BootArena *a = &spec->arena;

    switch (t->kind) {
    case TMPL_VAR:
        return env_lookup(env, nenv, t->name);

    case TMPL_GENSYM: {
        const char *fresh = resolve_gensym(spec, t->name, gensym_counter, gs_keys, gs_vals, n_gs);
        Node *n = node_str(a, fresh);
        n->line = line;
        n->col = col;
        return n;
    }

    case TMPL_STR: {
        Node *n = node_str(a, t->name);
        n->line = line;
        n->col = col;
        return n;
    }

    case TMPL_INT: {
        Node *n = node_int(a, t->ival);
        n->line = line;
        n->col = col;
        return n;
    }

    case TMPL_FLOAT: {
        Node *n = node_float(a, t->fval);
        n->line = line;
        n->col = col;
        return n;
    }

    case TMPL_BOOL: {
        Node *n = node_bool(a, t->ival != 0);
        n->line = line;
        n->col = col;
        return n;
    }

    case TMPL_TAG: {
        Node *bound = env_lookup(env, nenv, t->name);
        if (bound) return bound;
        Node *n = node_tag(a, t->name);
        n->line = line;
        n->col = col;
        return n;
    }

    case TMPL_SPLICE:
        return eval_tmpl(spec, t->kids[0], env, nenv, gensym_counter, gs_keys, gs_vals, n_gs, line, col);

    case TMPL_LIST: {
        NodeVec v;
        memset(&v, 0, sizeof(v));
        for (uint32_t i = 0; i < t->nkids; i++) {
            const Tmpl *el = t->kids[i];
            if (el->kind == TMPL_SPLICE) {
                Node *sv = eval_tmpl(spec, el->kids[0], env, nenv,
                                     gensym_counter, gs_keys, gs_vals, n_gs, line, col);
                splice_into(&v, sv);
            } else {
                Node *ev = eval_tmpl(spec, el, env, nenv,
                                     gensym_counter, gs_keys, gs_vals, n_gs, line, col);
                if (ev) nodevec_push(&v, ev);
            }
        }
        Node *ln = node_new(a, NODE_LIST, v.count);
        ln->line = line;
        ln->col = col;
        if (v.count > 0) memcpy(ln->kids, v.data, sizeof(Node *) * v.count);
        free(v.data);
        return ln;
    }

    case TMPL_NODE: {
        Node *n = node_new(a, t->node_kind, t->nkids);
        n->tag = t->name;
        n->line = line;
        n->col = col;
        for (uint32_t i = 0; i < t->nkids; i++) {
            if (t->kids[i]) {
                n->kids[i] = eval_tmpl(spec, t->kids[i], env, nenv,
                                       gensym_counter, gs_keys, gs_vals, n_gs, line, col);
            }
        }
        return n;
    }

    case TMPL_COALESCE: {
        Node *lv = eval_tmpl(spec, t->kids[0], env, nenv,
                             gensym_counter, gs_keys, gs_vals, n_gs, line, col);
        if (lv && lv->kind != NODE_NONE) return lv;
        return eval_tmpl(spec, t->kids[1], env, nenv,
                         gensym_counter, gs_keys, gs_vals, n_gs, line, col);
    }

    case TMPL_CONCAT: {
        char buf[1024];
        size_t pos = 0;
        buf[0] = '\0';
        for (uint32_t i = 0; i < t->nkids; i++) {
            Node *part = eval_tmpl(spec, t->kids[i], env, nenv,
                                   gensym_counter, gs_keys, gs_vals, n_gs, line, col);
            if (!part) continue;
            const char *s = NULL;
            char numbuf[64];
            if ((part->kind == NODE_STR || part->kind == NODE_TAG) && part->tag) {
                s = part->tag;
            } else if (part->kind == NODE_IDENT && part->nkids > 0 && part->kids[0] && part->kids[0]->tag) {
                s = part->kids[0]->tag;
            } else if (part->kind == NODE_INT) {
                snprintf(numbuf, sizeof(numbuf), "%lld", (long long)part->ival);
                s = numbuf;
            } else if (part->kind == NODE_LIT_STR && part->nkids > 0 && part->kids[0] && part->kids[0]->tag) {
                s = part->kids[0]->tag;
            }
            if (s) {
                size_t slen = strlen(s);
                if (pos + slen + 1 < sizeof(buf)) {
                    memcpy(buf + pos, s, slen);
                    pos += slen;
                    buf[pos] = '\0';
                }
            }
        }
        Node *n = node_str(a, intern_n(&spec->intern, buf, pos));
        n->line = line;
        n->col = col;
        return n;
    }
    }
    return NULL;
}

/* ========================================================================= */
/* Structural Pattern Matcher & Type-Shape Guard Matcher                     */
/* ========================================================================= */

typedef struct MatchEnv {
    EnvBinding items[64];
    uint32_t count;
} MatchEnv;

static bool nodes_equal(const Node *a, const Node *b) {
    if (a == b) return true;
    if (!a || !b) return false;
    if (a->kind != b->kind) return false;
    if (a->kind == NODE_STR || a->kind == NODE_TAG || a->kind == NODE_SUGAR) {
        if (a->tag != b->tag && (!a->tag || !b->tag || strcmp(a->tag, b->tag) != 0)) return false;
    }
    if (a->kind == NODE_INT || a->kind == NODE_BOOL) {
        if (a->ival != b->ival) return false;
    }
    if (a->kind == NODE_FLOAT) {
        uint64_t ba = 0u, bb = 0u;
        memcpy(&ba, &a->fval, sizeof(ba));
        memcpy(&bb, &b->fval, sizeof(bb));
        if (ba != bb) return false;
    }
    if (a->nkids != b->nkids) return false;
    for (uint32_t i = 0; i < a->nkids; i++) {
        if (!nodes_equal(a->kids[i], b->kids[i])) return false;
    }
    return true;
}

static bool env_bind(MatchEnv *me, const char *name, Node *val) {
    for (uint32_t i = 0; i < me->count; i++) {
        if (me->items[i].name == name || strcmp(me->items[i].name, name) == 0) {
            return nodes_equal(me->items[i].val, val);
        }
    }
    if (me->count >= 64) return false;
    me->items[me->count].name = name;
    me->items[me->count].val = val;
    me->count++;
    return true;
}

static bool pat_match(PmlSpec *spec, const Pat *p, Node *n, MatchEnv *me) {
    if (!p) return true;
    switch (p->kind) {
    case PAT_WILD:
        return true;

    case PAT_VAR:
        return env_bind(me, p->name, n);

    case PAT_STR:
        return n && n->kind == NODE_STR && n->tag && strcmp(n->tag, p->name) == 0;

    case PAT_INT:
        return n && n->kind == NODE_INT && n->ival == p->ival;

    case PAT_BOOL:
        return n && n->kind == NODE_BOOL && n->ival == p->ival;

    case PAT_TAG:
        return n && n->kind == NODE_TAG && n->tag && strcmp(n->tag, p->name) == 0;

    case PAT_LIST: {
        if (!n || n->kind != NODE_LIST) return false;
        if (p->has_rest) {
            if (n->nkids < p->nkids) return false;
            uint32_t pre = p->rest_pos;
            uint32_t suf = p->nkids - pre;
            uint32_t rem = n->nkids - p->nkids;
            for (uint32_t i = 0; i < pre; i++) {
                if (!pat_match(spec, p->kids[i], n->kids[i], me)) return false;
            }
            for (uint32_t i = 0; i < suf; i++) {
                if (!pat_match(spec, p->kids[pre + i], n->kids[pre + rem + i], me)) return false;
            }
            if (p->rest_var) {
                Node *mid = node_new(&spec->arena, NODE_LIST, rem);
                mid->line = n->line;
                mid->col = n->col;
                if (rem > 0) memcpy(mid->kids, n->kids + pre, sizeof(Node *) * rem);
                if (!env_bind(me, p->rest_var, mid)) return false;
            }
            return true;
        }
        if (n->nkids != p->nkids) return false;
        for (uint32_t i = 0; i < p->nkids; i++) {
            if (!pat_match(spec, p->kids[i], n->kids[i], me)) return false;
        }
        return true;
    }

    case PAT_NODE: {
        if (!n) {
            return p->node_kind == NODE_NONE;
        }
        if (n->kind != p->node_kind) return false;
        if (p->node_kind == NODE_SUGAR) {
            if (!n->tag || strcmp(n->tag, p->name) != 0) return false;
            if (n->nkids != p->nkids) return false;
        }
        for (uint32_t i = 0; i < p->nkids; i++) {
            Node *child = (i < n->nkids) ? n->kids[i] : NULL;
            if (!pat_match(spec, p->kids[i], child, me)) return false;
        }
        return true;
    }
    }
    return false;
}

static SymEntry *lookup_node_sym(const SemaCtx *sema, const Node *n) {
    if (!sema || !n) return NULL;
    if (n->kind == NODE_STR && n->tag) return sema_lookup(sema, n->tag);
    if (n->kind == NODE_IDENT && n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
        return sema_lookup(sema, n->kids[0]->tag);
    }
    if (n->kind == NODE_TY_NAMED && n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
        return sema_lookup(sema, n->kids[0]->tag);
    }
    return NULL;
}

static bool match_exact_name(PmlSpec *spec, const char *actual, const char *expected) {
    if (!actual) return false;
    if (spec->policy.case_sensitive) return strcmp(actual, expected) == 0;
    const char *a = intern_lower_n(&spec->intern, actual, strlen(actual));
    const char *b = intern_lower_n(&spec->intern, expected, strlen(expected));
    return a == b;
}

static Node *type_to_node(PmlSpec *spec, const Type *ty) {
    BootArena *a = &spec->arena;
    if (!ty) return node_new(a, NODE_TY_INFER, 0);
    switch (ty->kind) {
    case TY_VOID:   return node_new(a, NODE_TY_VOID, 0);
    case TY_BOOL:   return node_new(a, NODE_TY_BOOL, 0);
    case TY_INT: {
        Node *n = node_new(a, NODE_TY_INT, 2);
        n->kids[0] = node_int(a, (int64_t)ty->bits);
        n->kids[1] = node_tag(a, intern_s(&spec->intern, ty->is_signed ? "Signed" : "Unsigned"));
        return n;
    }
    case TY_IPTR: {
        Node *n = node_new(a, NODE_TY_IPTR, 1);
        n->kids[0] = node_tag(a, intern_s(&spec->intern, ty->is_signed ? "Signed" : "Unsigned"));
        return n;
    }
    case TY_FLOAT: {
        Node *n = node_new(a, NODE_TY_FLOAT, 1);
        n->kids[0] = node_int(a, (int64_t)ty->bits);
        return n;
    }
    case TY_PTR: {
        Node *n = node_new(a, NODE_TY_PTR, 1);
        n->kids[0] = type_to_node(spec, ty->elem);
        return n;
    }
    case TY_ARRAY: {
        if (ty->arr_lo != 0) {
            Node *n = node_new(a, NODE_TY_ARRAY_RANGE, 3);
            n->kids[0] = type_to_node(spec, ty->elem);
            n->kids[1] = node_int(a, ty->arr_lo);
            n->kids[2] = node_int(a, ty->arr_lo + ty->arr_len - 1);
            return n;
        }
        Node *n = node_new(a, NODE_TY_ARRAY, 2);
        n->kids[0] = type_to_node(spec, ty->elem);
        n->kids[1] = node_int(a, ty->arr_len);
        return n;
    }
    case TY_SLICE: {
        Node *n = node_new(a, NODE_TY_SLICE, 1);
        n->kids[0] = type_to_node(spec, ty->elem);
        return n;
    }
    case TY_STRING: return node_new(a, NODE_TY_STRING, 0);
    case TY_STRUCT:
    case TY_UNION:
    case TY_ENUM: {
        if (ty->name) {
            Node *n = node_new(a, NODE_TY_NAMED, 1);
            n->kids[0] = node_str(a, ty->name);
            return n;
        }
        return node_new(a, NODE_TY_INFER, 0);
    }
    case TY_FUNC: {
        Node *n = node_new(a, NODE_TY_FUNC, 3);
        Node *pl = node_new(a, NODE_LIST, ty->nparams);
        for (uint32_t i = 0; i < ty->nparams; i++) {
            Node *pr = node_new(a, NODE_PARAM, 3);
            pr->kids[0] = node_str(a, ty->params[i].name ? ty->params[i].name : intern_s(&spec->intern, "_"));
            pr->kids[1] = type_to_node(spec, ty->params[i].ty);
            pr->kids[2] = node_tag(a, intern_s(&spec->intern, ty->params[i].by_ref ? "ByRef" : "ByVal"));
            pl->kids[i] = pr;
        }
        n->kids[0] = pl;
        n->kids[1] = type_to_node(spec, ty->ret);
        n->kids[2] = node_tag(a, intern_s(&spec->intern, ty->cc == CC_C ? "C" : "Internal"));
        return n;
    }
    }
    return node_new(a, NODE_TY_INFER, 0);
}

static bool rule_needs_sema(const RewriteRule *rule) {
    for (const TypeGuard *g = rule->guard; g != NULL; g = g->next) {
        if (g->kind == GUARD_TYPE) return true;
    }
    return false;
}

static bool eval_cmp_guard(PmlSpec *spec, const TypeGuard *g, MatchEnv *me) {
    const EnvBinding *b = env_find(me->items, me->count, g->var_name);
    if (!b) return false;
    MatchEnv snap = *me;
    bool hit = pat_match(spec, g->cmp_pat, b->val, &snap);
    if (g->kind == GUARD_EQ) {
        if (hit) { *me = snap; return true; }
        return false;
    }
    return !hit;
}

static bool type_pat_match(PmlSpec *spec, SemaCtx *sema, const TypePat *tp,
                           const Node *node, const Type *ty, MatchEnv *me) {
    if (!tp) return true;

    switch (tp->kind) {
    case TPAT_ANY:
        return true;
    case TPAT_NOT: {
        MatchEnv snap = *me;
        bool hit = type_pat_match(spec, sema, tp->inner, node, ty, &snap);
        return !hit;
    }
    case TPAT_OR: {
        MatchEnv snap = *me;
        if (type_pat_match(spec, sema, tp->lhs, node, ty, &snap)) {
            *me = snap;
            return true;
        }
        return type_pat_match(spec, sema, tp->rhs, node, ty, me);
    }
    case TPAT_IS_TYPE: {
        if (node && node->kind >= NODE_TY_VOID && node->kind <= NODE_TY_INFER) return true;
        SymEntry *se = lookup_node_sym(sema, node);
        return se != NULL && se->kind == SYM_TYPE;
    }
    case TPAT_IS_FUNC: {
        SymEntry *se = lookup_node_sym(sema, node);
        return se != NULL && se->kind == SYM_FUNC;
    }
    case TPAT_IS_CONST: {
        SymEntry *se = lookup_node_sym(sema, node);
        return se != NULL && (se->kind == SYM_CONST || se->kind == SYM_ENUM_VAL);
    }
    case TPAT_IS_VAR: {
        SymEntry *se = lookup_node_sym(sema, node);
        return se != NULL && (se->kind == SYM_VAR || se->kind == SYM_PARAM || se->kind == SYM_GLOBAL);
    }
    case TPAT_VOID:
        return ty && ty->kind == TY_VOID;
    case TPAT_BOOL:
        return ty && ty->kind == TY_BOOL;
    case TPAT_INT:
        if (!ty || (ty->kind != TY_INT && ty->kind != TY_IPTR)) return false;
        if (tp->match_bits > 0 && (int32_t)ty->bits != tp->match_bits) return false;
        if (tp->match_sign > 0 && !ty->is_signed) return false;
        if (tp->match_sign < 0 && ty->is_signed) return false;
        return true;
    case TPAT_FLOAT:
        if (!ty || ty->kind != TY_FLOAT) return false;
        if (tp->match_bits > 0 && (int32_t)ty->bits != tp->match_bits) return false;
        return true;
    case TPAT_STRING:
        return ty && ty->kind == TY_STRING;
    case TPAT_FUNC:
        return ty && ty->kind == TY_FUNC;
    case TPAT_NUMERIC:
        return ty && (ty->kind == TY_INT || ty->kind == TY_IPTR || ty->kind == TY_FLOAT);
    case TPAT_AGGREGATE:
        return ty && (ty->kind == TY_STRUCT || ty->kind == TY_UNION ||
                      ty->kind == TY_ARRAY || ty->kind == TY_SLICE);
    case TPAT_SCALAR:
        return ty && (ty->kind == TY_BOOL || ty->kind == TY_INT || ty->kind == TY_IPTR ||
                      ty->kind == TY_FLOAT || ty->kind == TY_PTR || ty->kind == TY_ENUM ||
                      ty->kind == TY_FUNC);
    case TPAT_PTR:
        if (!ty || ty->kind != TY_PTR) return false;
        return tp->inner ? type_pat_match(spec, sema, tp->inner, NULL, ty->elem, me) : true;
    case TPAT_SLICE:
        if (!ty || ty->kind != TY_SLICE) return false;
        return tp->inner ? type_pat_match(spec, sema, tp->inner, NULL, ty->elem, me) : true;
    case TPAT_ARRAY:
        if (!ty || ty->kind != TY_ARRAY) return false;
        return tp->inner ? type_pat_match(spec, sema, tp->inner, NULL, ty->elem, me) : true;
    case TPAT_STRUCT:
        if (!ty || ty->kind != TY_STRUCT) return false;
        if (tp->exact_name && !match_exact_name(spec, ty->name, tp->exact_name)) return false;
        if (tp->bind_name && ty->name) {
            return env_bind(me, tp->bind_name, node_str(&spec->arena, ty->name));
        }
        return true;
    case TPAT_UNION:
        if (!ty || ty->kind != TY_UNION) return false;
        if (tp->exact_name && !match_exact_name(spec, ty->name, tp->exact_name)) return false;
        if (tp->bind_name && ty->name) {
            return env_bind(me, tp->bind_name, node_str(&spec->arena, ty->name));
        }
        return true;
    case TPAT_ENUM:
        if (!ty || ty->kind != TY_ENUM) return false;
        if (tp->exact_name && !match_exact_name(spec, ty->name, tp->exact_name)) return false;
        if (tp->bind_name && ty->name) {
            return env_bind(me, tp->bind_name, node_str(&spec->arena, ty->name));
        }
        return true;
    case TPAT_VAR:
        if (!ty) return false;
        if (tp->bind_name) {
            return env_bind(me, tp->bind_name, type_to_node(spec, ty));
        }
        return true;
    }
    return false;
}

/* ========================================================================= */
/* Phase 1: Pure Structural Fixed-Point Rewriter                             */
/* ========================================================================= */

static Node *flatten_list_node(BootArena *a, Node *ln, bool *changed) {
    bool needs_flat = false;
    for (uint32_t i = 0; i < ln->nkids; i++) {
        if (!ln->kids[i] || ln->kids[i]->kind == NODE_LIST || ln->kids[i]->kind == NODE_NONE) {
            needs_flat = true;
            break;
        }
    }
    if (!needs_flat) return ln;
    NodeVec v;
    memset(&v, 0, sizeof(v));
    for (uint32_t i = 0; i < ln->nkids; i++) {
        splice_into(&v, ln->kids[i]);
    }
    Node *res = node_new(a, NODE_LIST, v.count);
    res->line = ln->line;
    res->col = ln->col;
    if (v.count > 0) memcpy(res->kids, v.data, sizeof(Node *) * v.count);
    free(v.data);
    *changed = true;
    return res;
}

static Node *rewrite_structural_node(PmlSpec *spec, Node *n, uint32_t *gs_counter, bool *changed) {
    if (!n) return NULL;

    /* Try matching pure structural rules (no GUARD_TYPE guards) */
    for (uint32_t r = 0; r < spec->nrewrites; r++) {
        const RewriteRule *rule = &spec->rewrites[r];
        if (rule_needs_sema(rule)) continue;
        MatchEnv me;
        me.count = 0;
        if (!pat_match(spec, rule->lhs, n, &me)) continue;
        bool guards_ok = true;
        for (const TypeGuard *g = rule->guard; g != NULL; g = g->next) {
            if (!eval_cmp_guard(spec, g, &me)) { guards_ok = false; break; }
        }
        if (!guards_ok) continue;
        const char *gs_k[32];
        const char *gs_v[32];
        uint32_t n_gs = 0;
        Node *rep = eval_tmpl(spec, rule->rhs, me.items, me.count,
                              gs_counter, gs_k, gs_v, &n_gs, n->line, n->col);
        *changed = true;
        return rep;
    }

    /* Recurse into children */
    for (uint32_t i = 0; i < n->nkids; i++) {
        if (n->kids[i]) {
            n->kids[i] = rewrite_structural_node(spec, n->kids[i], gs_counter, changed);
        }
    }

    if (n->kind == NODE_LIST) {
        n = flatten_list_node(&spec->arena, n, changed);
    }
    return n;
}

bool boot_rewrite_structural(PmlSpec *spec, Node **root, FILE *err) {
    const uint32_t max_iters = 512;
    for (uint32_t iter = 0; iter < max_iters; iter++) {
        bool changed = false;
        *root = rewrite_structural_node(spec, *root, &spec->gensym_counter, &changed);
        if (!changed) return true;
    }
    fprintf(err, "pirboot: structural rewrite did not reach fixed point after %u iterations\n", max_iters);
    return false;
}

/* ========================================================================= */
/* Phase 1.5: Declarative Namespace / Module Mangling Pass                   */
/* ========================================================================= */

typedef struct NsAlias {
    const char *alias;
    const char *target;
} NsAlias;

typedef struct NsFrom {
    const char *sym;
    const char *target;
} NsFrom;

typedef struct NsEnumInfo {
    const char *mod;
    const char *enum_name;
    const char **items;
    uint32_t n_items;
} NsEnumInfo;

typedef struct NsRename {
    const char *orig;
    const char *mangled;
    uint32_t seq;
} NsRename;

typedef struct NsLocal {
    const char *name;
    uint32_t seq;
} NsLocal;

typedef struct NsCtx {
    PmlSpec *spec;
    const char *ns_name;
    const char *cur_prefix;
    const char **top_names;
    uint32_t n_top;
    uint32_t cap_top;
    NsAlias *aliases;
    uint32_t n_aliases;
    NsFrom *froms;
    uint32_t n_froms;
    uint32_t cap_froms;
    NsLocal locals[512];
    uint32_t n_locals;
    NsRename nested[256];
    uint32_t n_nested;
    uint32_t nested_counter;
    uint32_t lex_seq;
} NsCtx;

static const char *ns_mangle(PmlSpec *spec, const char *prefix, const char *name) {
    return intern_fmt(&spec->intern, "%s__%s", prefix, name);
}

static void ns_add_top(NsCtx *ctx, const char *name) {
    if (!name || !name[0]) return;
    if (ctx->n_top >= ctx->cap_top) {
        ctx->cap_top = ctx->cap_top ? ctx->cap_top * 2 : 64;
        ctx->top_names = (const char **)realloc(ctx->top_names, sizeof(const char *) * ctx->cap_top);
        if (!ctx->top_names) abort();
    }
    ctx->top_names[ctx->n_top++] = name;
}

static bool ns_has_top(const NsCtx *ctx, const char *name) {
    for (uint32_t i = 0; i < ctx->n_top; i++) {
        if (match_exact_name(ctx->spec, ctx->top_names[i], name)) return true;
    }
    return false;
}

static void ns_push_local(NsCtx *ctx, const char *name) {
    if (!name || !name[0] || ctx->n_locals >= 512) return;
    ctx->locals[ctx->n_locals].name = name;
    ctx->locals[ctx->n_locals].seq = ++ctx->lex_seq;
    ctx->n_locals++;
}

static uint32_t ns_local_seq(const NsCtx *ctx, const char *name) {
    for (int32_t i = (int32_t)ctx->n_locals - 1; i >= 0; i--) {
        if (match_exact_name(ctx->spec, ctx->locals[i].name, name)) return ctx->locals[i].seq;
    }
    return 0;
}

static const char *ns_lookup_nested_seq(const NsCtx *ctx, const char *name, uint32_t *out_seq) {
    for (int32_t i = (int32_t)ctx->n_nested - 1; i >= 0; i--) {
        if (match_exact_name(ctx->spec, ctx->nested[i].orig, name)) {
            if (out_seq) *out_seq = ctx->nested[i].seq;
            return ctx->nested[i].mangled;
        }
    }
    if (out_seq) *out_seq = 0;
    return NULL;
}

static const char *ns_lookup_nested(const NsCtx *ctx, const char *name) {
    return ns_lookup_nested_seq(ctx, name, NULL);
}

static const char *ns_lookup_alias(const NsCtx *ctx, const char *alias) {
    for (uint32_t i = 0; i < ctx->n_aliases; i++) {
        if (match_exact_name(ctx->spec, ctx->aliases[i].alias, alias)) {
            return ctx->aliases[i].target;
        }
    }
    return NULL;
}

static void ns_add_from(NsCtx *ctx, const char *sym, const char *target) {
    if (!sym || !sym[0] || !target || !target[0]) return;
    if (ctx->n_froms >= ctx->cap_froms) {
        ctx->cap_froms = ctx->cap_froms ? ctx->cap_froms * 2 : 64;
        ctx->froms = (NsFrom *)realloc(ctx->froms, sizeof(NsFrom) * ctx->cap_froms);
        if (!ctx->froms) abort();
    }
    ctx->froms[ctx->n_froms].sym = sym;
    ctx->froms[ctx->n_froms].target = target;
    ctx->n_froms++;
}

static const char *ns_lookup_from(const NsCtx *ctx, const char *sym) {
    for (int32_t i = (int32_t)ctx->n_froms - 1; i >= 0; i--) {
        if (match_exact_name(ctx->spec, ctx->froms[i].sym, sym)) {
            return ctx->froms[i].target;
        }
    }
    return NULL;
}

static Node *ns_rewrite_node(NsCtx *ctx, Node *n, bool top_level);

static void ns_prescan_block_nested(NsCtx *ctx, Node *blk) {
    if (!blk || (blk->kind != NODE_BLOCK && blk->kind != NODE_BLOCK_EXPR)) return;
    Node *stmts = (blk->nkids > 0) ? blk->kids[0] : NULL;
    if (!stmts || stmts->kind != NODE_LIST) return;
    for (uint32_t i = 0; i < stmts->nkids; i++) {
        Node *st = stmts->kids[i];
        if (!st || st->nkids < 1 || !st->kids[0] || !st->kids[0]->tag) continue;
        if (st->kind == NODE_FUNC || st->kind == NODE_TYPE_STRUCT ||
            st->kind == NODE_TYPE_UNION || st->kind == NODE_TYPE_ENUM ||
            st->kind == NODE_TYPE_ALIAS || st->kind == NODE_CONST_DECL) {
            const char *orig = st->kids[0]->tag;
            const char *pbuf = intern_fmt(&ctx->spec->intern, "%s__n%u", ctx->cur_prefix, ctx->nested_counter++);
            const char *mangled = ns_mangle(ctx->spec, pbuf, orig);
            if (ctx->n_nested < 256) {
                ctx->nested[ctx->n_nested].orig = orig;
                ctx->nested[ctx->n_nested].mangled = mangled;
                ctx->nested[ctx->n_nested].seq = ++ctx->lex_seq;
                ctx->n_nested++;
            }
            bool is_scoped = (st->kind == NODE_TYPE_ENUM && st->nkids > 3 && st->kids[3] && st->kids[3]->ival != 0);
            if (st->kind == NODE_TYPE_ENUM && !is_scoped && st->nkids > 1 && st->kids[1] &&
                st->kids[1]->kind == NODE_LIST) {
                Node *items = st->kids[1];
                for (uint32_t k = 0; k < items->nkids; k++) {
                    Node *it = items->kids[k];
                    if (it && it->kind == NODE_ENUM_ITEM && it->nkids >= 1 &&
                        it->kids[0] && it->kids[0]->tag && ctx->n_nested < 256) {
                        const char *eorig = it->kids[0]->tag;
                        ctx->nested[ctx->n_nested].orig = eorig;
                        ctx->nested[ctx->n_nested].mangled = ns_mangle(ctx->spec, pbuf, eorig);
                        ctx->nested[ctx->n_nested].seq = ++ctx->lex_seq;
                        ctx->n_nested++;
                    }
                }
            }
        }
    }
}

static Node *ns_rewrite_node(NsCtx *ctx, Node *n, bool top_level) {
    if (!n) return NULL;
    BootArena *a = &ctx->spec->arena;

    switch (n->kind) {
    case NODE_FUNC: {
        uint32_t saved_locals = ctx->n_locals;
        uint32_t saved_nested = ctx->n_nested;
        const char *saved_prefix = ctx->cur_prefix;
        if (n->nkids > 0 && n->kids[0] && n->kids[0]->kind == NODE_STR && n->kids[0]->tag) {
            const char *orig = n->kids[0]->tag;
            if (top_level) {
                if (!match_exact_name(ctx->spec, orig, "main")) {
                    const char *m = ns_mangle(ctx->spec, ctx->ns_name, orig);
                    n->kids[0] = node_str(a, m);
                    ctx->cur_prefix = m;
                }
            } else {
                const char *m = ns_lookup_nested(ctx, orig);
                if (m) {
                    n->kids[0] = node_str(a, m);
                    ctx->cur_prefix = m;
                }
            }
        }
        /* Rewrite parameter types & push parameter names */
        if (n->nkids > 1 && n->kids[1] && n->kids[1]->kind == NODE_LIST) {
            Node *ps = n->kids[1];
            for (uint32_t i = 0; i < ps->nkids; i++) {
                Node *pr = ps->kids[i];
                if (pr && pr->kind == NODE_PARAM && pr->nkids >= 2) {
                    pr->kids[1] = ns_rewrite_node(ctx, pr->kids[1], false);
                    if (pr->kids[0] && pr->kids[0]->tag) {
                        ns_push_local(ctx, pr->kids[0]->tag);
                    }
                }
            }
        }
        if (n->nkids > 2 && n->kids[2]) {
            n->kids[2] = ns_rewrite_node(ctx, n->kids[2], false);
        }
        if (n->nkids > 3 && n->kids[3]) {
            n->kids[3] = ns_rewrite_node(ctx, n->kids[3], false);
        }
        ctx->n_locals = saved_locals;
        ctx->n_nested = saved_nested;
        ctx->cur_prefix = saved_prefix;
        return n;
    }

    case NODE_EXTERN: {
        if (top_level && n->nkids > 0 && n->kids[0] && n->kids[0]->kind == NODE_STR && n->kids[0]->tag) {
            n->kids[0] = node_str(a, ns_mangle(ctx->spec, ctx->ns_name, n->kids[0]->tag));
        }
        if (n->nkids > 2 && n->kids[2]) n->kids[2] = ns_rewrite_node(ctx, n->kids[2], false);
        if (n->nkids > 3 && n->kids[3]) n->kids[3] = ns_rewrite_node(ctx, n->kids[3], false);
        return n;
    }

    case NODE_GLOBAL:
    case NODE_CONST_DECL:
    case NODE_TYPE_ALIAS:
    case NODE_TYPE_STRUCT:
    case NODE_TYPE_UNION: {
        if (n->nkids > 0 && n->kids[0] && n->kids[0]->kind == NODE_STR && n->kids[0]->tag) {
            const char *orig = n->kids[0]->tag;
            if (top_level) {
                n->kids[0] = node_str(a, ns_mangle(ctx->spec, ctx->ns_name, orig));
            } else {
                const char *m = ns_lookup_nested(ctx, orig);
                if (m) n->kids[0] = node_str(a, m);
            }
        }
        for (uint32_t i = 1; i < n->nkids; i++) {
            if (n->kids[i]) n->kids[i] = ns_rewrite_node(ctx, n->kids[i], false);
        }
        return n;
    }
    case NODE_TYPE_ENUM: {
        bool is_scoped = (n->nkids > 3 && n->kids[3] && n->kids[3]->ival != 0);
        if (n->nkids > 0 && n->kids[0] && n->kids[0]->kind == NODE_STR && n->kids[0]->tag) {
            const char *orig = n->kids[0]->tag;
            if (top_level) {
                n->kids[0] = node_str(a, ns_mangle(ctx->spec, ctx->ns_name, orig));
            } else {
                const char *m = ns_lookup_nested(ctx, orig);
                if (m) n->kids[0] = node_str(a, m);
            }
        }
        if (n->nkids > 2 && n->kids[2]) {
            n->kids[2] = ns_rewrite_node(ctx, n->kids[2], false);
        }
        if (n->nkids > 1 && n->kids[1] && n->kids[1]->kind == NODE_LIST) {
            Node *items = n->kids[1];
            for (uint32_t i = 0; i < items->nkids; i++) {
                Node *it = items->kids[i];
                if (it && it->kind == NODE_ENUM_ITEM && it->nkids >= 1 &&
                    it->kids[0] && it->kids[0]->kind == NODE_STR && it->kids[0]->tag) {
                    if (!is_scoped) {
                        if (top_level) {
                            it->kids[0] = node_str(a, ns_mangle(ctx->spec, ctx->ns_name, it->kids[0]->tag));
                        } else {
                            const char *m = ns_lookup_nested(ctx, it->kids[0]->tag);
                            if (m) it->kids[0] = node_str(a, m);
                        }
                    }
                    if (it->nkids > 1 && it->kids[1]) {
                        it->kids[1] = ns_rewrite_node(ctx, it->kids[1], false);
                    }
                }
            }
        }
        return n;
    }

    case NODE_FIELD_DECL: {
        /* Preserve field name [0]; rewrite field type [1] */
        if (n->nkids > 1 && n->kids[1]) {
            n->kids[1] = ns_rewrite_node(ctx, n->kids[1], false);
        }
        return n;
    }

    case NODE_BLOCK:
    case NODE_BLOCK_EXPR: {
        uint32_t saved_locals = ctx->n_locals;
        uint32_t saved_nested = ctx->n_nested;
        ns_prescan_block_nested(ctx, n);
        for (uint32_t i = 0; i < n->nkids; i++) {
            if (n->kids[i]) n->kids[i] = ns_rewrite_node(ctx, n->kids[i], false);
        }
        ctx->n_locals = saved_locals;
        ctx->n_nested = saved_nested;
        return n;
    }

    case NODE_TRY: {
        if (n->nkids > 0 && n->kids[0]) n->kids[0] = ns_rewrite_node(ctx, n->kids[0], false);
        uint32_t saved_locals = ctx->n_locals;
        uint32_t saved_nested = ctx->n_nested;
        if (n->nkids > 1 && n->kids[1] && n->kids[1]->kind != NODE_NONE && n->kids[1]->tag && n->kids[1]->tag[0]) {
            ns_push_local(ctx, n->kids[1]->tag);
        }
        if (n->nkids > 2 && n->kids[2]) n->kids[2] = ns_rewrite_node(ctx, n->kids[2], false);
        ctx->n_locals = saved_locals;
        ctx->n_nested = saved_nested;
        return n;
    }

    case NODE_LAMBDA: {
        uint32_t saved_locals = ctx->n_locals;
        uint32_t saved_nested = ctx->n_nested;
        if (n->nkids > 0 && n->kids[0] && n->kids[0]->kind == NODE_LIST) {
            Node *ps = n->kids[0];
            for (uint32_t i = 0; i < ps->nkids; i++) {
                Node *pr = ps->kids[i];
                if (pr && pr->kind == NODE_PARAM && pr->nkids >= 2) {
                    pr->kids[1] = ns_rewrite_node(ctx, pr->kids[1], false);
                    if (pr->kids[0] && pr->kids[0]->tag) {
                        ns_push_local(ctx, pr->kids[0]->tag);
                    }
                }
            }
        }
        if (n->nkids > 1 && n->kids[1]) n->kids[1] = ns_rewrite_node(ctx, n->kids[1], false);
        if (n->nkids > 2 && n->kids[2]) n->kids[2] = ns_rewrite_node(ctx, n->kids[2], false);
        ctx->n_locals = saved_locals;
        ctx->n_nested = saved_nested;
        return n;
    }

    case NODE_LET:
    case NODE_STATIC_LET: {
        if (n->nkids > 1 && n->kids[1]) n->kids[1] = ns_rewrite_node(ctx, n->kids[1], false);
        if (n->nkids > 2 && n->kids[2]) n->kids[2] = ns_rewrite_node(ctx, n->kids[2], false);
        if (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
            ns_push_local(ctx, n->kids[0]->tag);
        }
        return n;
    }

    case NODE_OFFSETOF: {
        if (n->nkids > 0 && n->kids[0]) n->kids[0] = ns_rewrite_node(ctx, n->kids[0], false);
        return n;
    }

    case NODE_IDENT: {
        if (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
            const char *nm = n->kids[0]->tag;
            uint32_t lseq = ns_local_seq(ctx, nm);
            uint32_t nseq = 0;
            const char *nested_m = ns_lookup_nested_seq(ctx, nm, &nseq);
            if (nested_m && nseq > lseq) {
                n->orig_name = nm;
                n->kids[0] = node_str(a, nested_m);
            } else if (lseq == 0) {
                if (ns_has_top(ctx, nm)) {
                    n->orig_name = nm;
                    n->kids[0] = node_str(a, ns_mangle(ctx->spec, ctx->ns_name, nm));
                } else {
                    const char *ft = ns_lookup_from(ctx, nm);
                    if (ft) {
                        n->orig_name = nm;
                        n->kids[0] = node_str(a, ns_mangle(ctx->spec, ft, nm));
                    }
                }
            }
        }
        return n;
    }

    case NODE_TY_NAMED: {
        if (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
            const char *nm = n->kids[0]->tag;
            const char *nested_m = ns_lookup_nested(ctx, nm);
            if (nested_m) {
                n->kids[0] = node_str(a, nested_m);
            } else if (ns_has_top(ctx, nm)) {
                n->kids[0] = node_str(a, ns_mangle(ctx->spec, ctx->ns_name, nm));
            } else {
                const char *ft = ns_lookup_from(ctx, nm);
                if (ft) {
                    n->kids[0] = node_str(a, ns_mangle(ctx->spec, ft, nm));
                }
            }
        }
        return n;
    }

    case NODE_FIELD: {
        if (n->nkids >= 2 && n->kids[0] && n->kids[0]->kind == NODE_IDENT &&
            n->kids[0]->nkids > 0 && n->kids[0]->kids[0] && n->kids[0]->kids[0]->tag &&
            n->kids[1] && n->kids[1]->tag) {
            const char *base_nm = n->kids[0]->kids[0]->tag;
            if (ns_local_seq(ctx, base_nm) == 0 && !ns_lookup_nested(ctx, base_nm)) {
                const char *target = ns_lookup_alias(ctx, base_nm);
                if (target) {
                    Node *id = node_new(a, NODE_IDENT, 1);
                    id->line = n->line;
                    id->col = n->col;
                    id->kids[0] = node_str(a, ns_mangle(ctx->spec, target, n->kids[1]->tag));
                    return id;
                }
            }
        }
        if (n->nkids > 0 && n->kids[0]) {
            n->kids[0] = ns_rewrite_node(ctx, n->kids[0], false);
        }
        return n;
    }

    case NODE_QUAL: {
        if (n->nkids >= 2 && n->kids[0] && n->kids[0]->tag && n->kids[1] && n->kids[1]->tag) {
            const char *target = ns_lookup_alias(ctx, n->kids[0]->tag);
            if (target) {
                n->kids[0] = node_str(a, target);
            }
        }
        return n;
    }

    case NODE_TY_FUNC: {
        if (n->nkids > 0 && n->kids[0] && n->kids[0]->kind == NODE_LIST) {
            Node *ps = n->kids[0];
            for (uint32_t i = 0; i < ps->nkids; i++) {
                Node *pr = ps->kids[i];
                if (pr && pr->kind == NODE_PARAM && pr->nkids >= 2) {
                    pr->kids[1] = ns_rewrite_node(ctx, pr->kids[1], false);
                } else {
                    ps->kids[i] = ns_rewrite_node(ctx, pr, false);
                }
            }
        }
        if (n->nkids > 1 && n->kids[1]) {
            n->kids[1] = ns_rewrite_node(ctx, n->kids[1], false);
        }
        return n;
    }

    case NODE_NONE:
    case NODE_LIST:
    case NODE_SUGAR:
    case NODE_STR:
    case NODE_INT:
    case NODE_FLOAT:
    case NODE_BOOL:
    case NODE_TAG:
    case NODE_MODULE:
    case NODE_NAMESPACE:
    case NODE_IMPORT_ALIAS:
    case NODE_IMPORT_FROM:
    case NODE_PARAM:
    case NODE_ENUM_ITEM:
    case NODE_ASM:
    case NODE_IF:
    case NODE_WHILE:
    case NODE_LABELED:
    case NODE_SWITCH:
    case NODE_CASE_ARM:
    case NODE_CASE_VAL:
    case NODE_CASE_RANGE:
    case NODE_LABEL:
    case NODE_GOTO:
    case NODE_FALLTHROUGH:
    case NODE_ASSIGN:
    case NODE_ASSIGN_EXPR:
    case NODE_COMPOUND_ASSIGN:
    case NODE_STEP_EXPR:
    case NODE_EXPR_STMT:
    case NODE_RETURN:
    case NODE_BREAK:
    case NODE_CONTINUE:
    case NODE_DEFER:
    case NODE_WITH:
    case NODE_THROW:
    case NODE_TRAP:
    case NODE_ASSERT:
    case NODE_VOLATILE_STORE:
    case NODE_NOP:
    case NODE_BINOP:
    case NODE_UNOP:
    case NODE_TERNARY:
    case NODE_CALL:
    case NODE_INTRINSIC:
    case NODE_TUPLE_GET:
    case NODE_INDEX:
    case NODE_SLICE_EXPR:
    case NODE_DEREF:
    case NODE_ADDR_OF:
    case NODE_VOLATILE_LOAD:
    case NODE_CAST:
    case NODE_BITCAST:
    case NODE_SIZEOF:
    case NODE_ALIGNOF:
    case NODE_LIT_INT:
    case NODE_LIT_FLOAT:
    case NODE_LIT_STR:
    case NODE_LIT_CHAR:
    case NODE_LIT_BOOL:
    case NODE_LIT_NULL:
    case NODE_ARRAY_LIT:
    case NODE_STRUCT_LIT:
    case NODE_FIELD_INIT:
    case NODE_TUPLE_LIT:
    case NODE_SLICE_LIT:
    case NODE_TY_VOID:
    case NODE_TY_BOOL:
    case NODE_TY_INT:
    case NODE_TY_IPTR:
    case NODE_TY_FLOAT:
    case NODE_TY_PTR:
    case NODE_TY_ARRAY:
    case NODE_TY_ARRAY_RANGE:
    case NODE_TY_SLICE:
    case NODE_TY_STRING:
    case NODE_TY_TUPLE:
    case NODE_TY_STRUCT_ANON:
    case NODE_TY_UNION_ANON:
    case NODE_TY_TYPEOF:
    case NODE_TY_INFER:
    case NODE_KIND_COUNT:
        for (uint32_t i = 0; i < n->nkids; i++) {
            if (n->kids[i]) n->kids[i] = ns_rewrite_node(ctx, n->kids[i], false);
        }
        return n;
    }
    return n;
}

static void ns_collect_enums(const Node *ns, NsEnumInfo **enums, uint32_t *n_enums, uint32_t *cap_enums) {
    if (!ns || ns->kind != NODE_NAMESPACE || ns->nkids < 3) return;
    const char *ns_name = (ns->kids[0] && ns->kids[0]->tag) ? ns->kids[0]->tag : "";
    const Node *decls = ns->kids[2];
    if (!decls || decls->kind != NODE_LIST) return;
    for (uint32_t i = 0; i < decls->nkids; i++) {
        const Node *d = decls->kids[i];
        if (!d || d->kind != NODE_TYPE_ENUM || d->nkids < 2 || !d->kids[0] || !d->kids[0]->tag) continue;
        if (d->nkids > 3 && d->kids[3] && d->kids[3]->ival != 0) continue;
        const Node *items = d->kids[1];
        if (!items || items->kind != NODE_LIST || items->nkids == 0) continue;
        if (*n_enums >= *cap_enums) {
            *cap_enums = *cap_enums ? *cap_enums * 2 : 32;
            *enums = (NsEnumInfo *)realloc(*enums, sizeof(NsEnumInfo) * (*cap_enums));
            if (!*enums) abort();
        }
        NsEnumInfo *ei = &(*enums)[(*n_enums)++];
        ei->mod = ns_name;
        ei->enum_name = d->kids[0]->tag;
        ei->items = (const char **)malloc(sizeof(const char *) * items->nkids);
        if (!ei->items) abort();
        ei->n_items = 0;
        for (uint32_t k = 0; k < items->nkids; k++) {
            const Node *it = items->kids[k];
            if (it && it->kind == NODE_ENUM_ITEM && it->nkids >= 1 && it->kids[0] && it->kids[0]->tag) {
                ei->items[ei->n_items++] = it->kids[0]->tag;
            }
        }
    }
}

static Node *resolve_single_namespace(PmlSpec *spec, Node *ns,
                                      const NsEnumInfo *enums, uint32_t n_enums) {
    if (!ns || ns->kind != NODE_NAMESPACE || ns->nkids < 3) return ns;
    const char *ns_name = (ns->kids[0] && ns->kids[0]->tag) ? ns->kids[0]->tag : "";
    Node *imps = ns->kids[1];
    Node *decls = ns->kids[2];
    if (!decls || decls->kind != NODE_LIST) {
        return node_new(&spec->arena, NODE_LIST, 0);
    }

    NsCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.spec = spec;
    ctx.ns_name = ns_name;
    ctx.cur_prefix = ns_name;

    /* Flatten & collect import aliases and selective FROM imports */
    NodeVec flat_imps;
    memset(&flat_imps, 0, sizeof(flat_imps));
    if (imps) splice_into(&flat_imps, imps);
    if (flat_imps.count > 0) {
        ctx.aliases = (NsAlias *)malloc(sizeof(NsAlias) * flat_imps.count);
        if (!ctx.aliases) abort();
        for (uint32_t i = 0; i < flat_imps.count; i++) {
            Node *im = flat_imps.data[i];
            if (im && im->kind == NODE_IMPORT_ALIAS && im->nkids >= 2 &&
                im->kids[0] && im->kids[0]->tag && im->kids[1] && im->kids[1]->tag) {
                ctx.aliases[ctx.n_aliases].alias = im->kids[0]->tag;
                ctx.aliases[ctx.n_aliases].target = im->kids[1]->tag;
                ctx.n_aliases++;
            } else if (im && im->kind == NODE_IMPORT_FROM && im->nkids >= 2 &&
                       im->kids[0] && im->kids[0]->tag && im->kids[1] && im->kids[1]->tag) {
                const char *target = im->kids[0]->tag;
                const char *sym = im->kids[1]->tag;
                ns_add_from(&ctx, sym, target);
                /* If importing an enum type, also bring its enumerators into unqualified scope */
                for (uint32_t ei = 0; ei < n_enums; ei++) {
                    if (match_exact_name(spec, enums[ei].mod, target) &&
                        match_exact_name(spec, enums[ei].enum_name, sym)) {
                        for (uint32_t k = 0; k < enums[ei].n_items; k++) {
                            ns_add_from(&ctx, enums[ei].items[k], target);
                        }
                    }
                }
            }
        }
    }
    free(flat_imps.data);

    /* Collect all top-level declared names in this namespace (including enum items) */
    for (uint32_t i = 0; i < decls->nkids; i++) {
        Node *d = decls->kids[i];
        if (!d || d->nkids < 1 || !d->kids[0] || !d->kids[0]->tag) continue;
        if (d->kind == NODE_FUNC || d->kind == NODE_EXTERN || d->kind == NODE_GLOBAL ||
            d->kind == NODE_CONST_DECL || d->kind == NODE_TYPE_STRUCT ||
            d->kind == NODE_TYPE_UNION || d->kind == NODE_TYPE_ALIAS ||
            d->kind == NODE_TYPE_ENUM) {
            if (d->kind == NODE_FUNC && match_exact_name(spec, d->kids[0]->tag, "main")) continue;
            ns_add_top(&ctx, d->kids[0]->tag);
            bool is_scoped = (d->kind == NODE_TYPE_ENUM && d->nkids > 3 && d->kids[3] && d->kids[3]->ival != 0);
            if (d->kind == NODE_TYPE_ENUM && !is_scoped && d->nkids > 1 && d->kids[1] &&
                d->kids[1]->kind == NODE_LIST) {
                Node *items = d->kids[1];
                for (uint32_t k = 0; k < items->nkids; k++) {
                    Node *it = items->kids[k];
                    if (it && it->kind == NODE_ENUM_ITEM && it->nkids >= 1 &&
                        it->kids[0] && it->kids[0]->tag) {
                        ns_add_top(&ctx, it->kids[0]->tag);
                    }
                }
            }
        }
    }

    /* Rewrite each declaration in namespace */
    for (uint32_t i = 0; i < decls->nkids; i++) {
        if (decls->kids[i]) {
            decls->kids[i] = ns_rewrite_node(&ctx, decls->kids[i], true);
        }
    }

    free(ctx.top_names);
    free(ctx.aliases);
    free(ctx.froms);
    return decls;
}

bool boot_resolve_namespaces(PmlSpec *spec, Node **root, FILE *err) {
    (void)err;
    if (!root || !*root) return true;
    Node *r = *root;
    if (r->kind == NODE_NAMESPACE) {
        NsEnumInfo *enums = NULL;
        uint32_t n_enums = 0, cap_enums = 0;
        ns_collect_enums(r, &enums, &n_enums, &cap_enums);
        Node *decls = resolve_single_namespace(spec, r, enums, n_enums);
        for (uint32_t i = 0; i < n_enums; i++) free(enums[i].items);
        free(enums);
        Node *mod = node_new(&spec->arena, NODE_MODULE, 1);
        mod->line = r->line;
        mod->col = r->col;
        mod->kids[0] = decls;
        *root = mod;
        return true;
    }
    if (r->kind == NODE_MODULE && r->nkids > 0 && r->kids[0] && r->kids[0]->kind == NODE_LIST) {
        Node *dl = r->kids[0];
        bool has_ns = false;
        for (uint32_t i = 0; i < dl->nkids; i++) {
            if (dl->kids[i] && dl->kids[i]->kind == NODE_NAMESPACE) {
                has_ns = true;
                break;
            }
        }
        if (!has_ns) return true;

        /* 1. Merge split Namespace units sharing the same name (e.g. DEF + MOD) */
        NodeVec merged;
        memset(&merged, 0, sizeof(merged));
        for (uint32_t i = 0; i < dl->nkids; i++) {
            Node *d = dl->kids[i];
            if (!d || d->kind == NODE_NONE) continue;
            if (d->kind == NODE_NAMESPACE && d->nkids >= 3 && d->kids[0] && d->kids[0]->tag) {
                const char *nm = d->kids[0]->tag;
                Node *existing = NULL;
                for (uint32_t k = 0; k < merged.count; k++) {
                    Node *prev = merged.data[k];
                    if (prev && prev->kind == NODE_NAMESPACE && prev->nkids >= 3 &&
                        prev->kids[0] && prev->kids[0]->tag &&
                        match_exact_name(spec, prev->kids[0]->tag, nm)) {
                        existing = prev;
                        break;
                    }
                }
                if (existing) {
                    NodeVec imps_v, decls_v;
                    memset(&imps_v, 0, sizeof(imps_v));
                    memset(&decls_v, 0, sizeof(decls_v));
                    if (existing->kids[1]) splice_into(&imps_v, existing->kids[1]);
                    if (d->kids[1]) splice_into(&imps_v, d->kids[1]);
                    if (existing->kids[2]) splice_into(&decls_v, existing->kids[2]);
                    if (d->kids[2]) splice_into(&decls_v, d->kids[2]);
                    Node *new_imps = node_new(&spec->arena, NODE_LIST, imps_v.count);
                    if (imps_v.count > 0) memcpy(new_imps->kids, imps_v.data, sizeof(Node *) * imps_v.count);
                    Node *new_decls = node_new(&spec->arena, NODE_LIST, decls_v.count);
                    if (decls_v.count > 0) memcpy(new_decls->kids, decls_v.data, sizeof(Node *) * decls_v.count);
                    free(imps_v.data);
                    free(decls_v.data);
                    existing->kids[1] = new_imps;
                    existing->kids[2] = new_decls;
                    continue;
                }
            }
            nodevec_push(&merged, d);
        }

        /* 2. Pre-scan all merged Namespaces for enum definitions */
        NsEnumInfo *enums = NULL;
        uint32_t n_enums = 0, cap_enums = 0;
        for (uint32_t i = 0; i < merged.count; i++) {
            if (merged.data[i] && merged.data[i]->kind == NODE_NAMESPACE) {
                ns_collect_enums(merged.data[i], &enums, &n_enums, &cap_enums);
            }
        }

        /* 3. Resolve each merged Namespace into flat module-level declarations */
        NodeVec flat;
        memset(&flat, 0, sizeof(flat));
        for (uint32_t i = 0; i < merged.count; i++) {
            Node *d = merged.data[i];
            if (d && d->kind == NODE_NAMESPACE) {
                Node *resolved = resolve_single_namespace(spec, d, enums, n_enums);
                splice_into(&flat, resolved);
            } else {
                splice_into(&flat, d);
            }
        }
        for (uint32_t i = 0; i < n_enums; i++) free(enums[i].items);
        free(enums);
        free(merged.data);

        Node *nl = node_new(&spec->arena, NODE_LIST, flat.count);
        nl->line = dl->line;
        nl->col = dl->col;
        if (flat.count > 0) memcpy(nl->kids, flat.data, sizeof(Node *) * flat.count);
        free(flat.data);
        r->kids[0] = nl;
    }
    return true;
}

/* ========================================================================= */
/* Phase 2: Type-Aware Rewriter (with SemaCtx scope tracking)                */
/* ========================================================================= */

static bool has_typed_rules(const PmlSpec *spec) {
    for (uint32_t r = 0; r < spec->nrewrites; r++) {
        if (rule_needs_sema(&spec->rewrites[r])) return true;
    }
    return false;
}

static Node *try_typed_rules_on_node(PmlSpec *spec, SemaCtx *sema, Node *n,
                                     uint32_t *gs_counter, bool *changed) {
    for (uint32_t r = 0; r < spec->nrewrites; r++) {
        const RewriteRule *rule = &spec->rewrites[r];
        if (!rule_needs_sema(rule)) continue;
        MatchEnv me;
        me.count = 0;
        if (!pat_match(spec, rule->lhs, n, &me)) continue;

        bool all_ok = true;
        for (const TypeGuard *g = rule->guard; g != NULL; g = g->next) {
            if (g->kind != GUARD_TYPE) {
                if (!eval_cmp_guard(spec, g, &me)) { all_ok = false; break; }
                continue;
            }
            Node *guarded_node = env_lookup(me.items, me.count, g->var_name);
            if (!guarded_node) { all_ok = false; break; }
            Type *inferred = sema_infer_expr(sema, guarded_node);
            if (!type_pat_match(spec, sema, g->tpat, guarded_node, inferred, &me)) {
                all_ok = false;
                break;
            }
        }
        if (!all_ok) continue;

        const char *gs_k[32];
        const char *gs_v[32];
        uint32_t n_gs = 0;
        Node *rep = eval_tmpl(spec, rule->rhs, me.items, me.count,
                              gs_counter, gs_k, gs_v, &n_gs, n->line, n->col);
        *changed = true;
        return rep;
    }
    return n;
}

static Node *rewrite_typed_node(PmlSpec *spec, SemaCtx *sema, Node *n,
                                uint32_t *gs_counter, bool *changed) {
    if (!n) return NULL;

    /* Maintain lexical scopes for accurate typeof(e) in type-shape guards,
     * while still allowing Phase-2 typed rewrite rules to match scoped nodes. */
    if (n->kind == NODE_FUNC) {
        sema_push_scope(sema);
        Node *params = (n->nkids > 1) ? n->kids[1] : NULL;
        if (params && params->kind == NODE_LIST) {
            for (uint32_t i = 0; i < params->nkids; i++) {
                Node *pr = params->kids[i];
                if (pr && pr->kind == NODE_PARAM && pr->nkids >= 2 && pr->kids[0]) {
                    Type *pt = sema_resolve_type_node(sema, pr->kids[1]);
                    SymEntry *se = sema_define(sema, pr->kids[0]->tag, SYM_PARAM, pt);
                    if (pr->nkids > 2 && pr->kids[2] && pr->kids[2]->kind == NODE_TAG &&
                        strcmp(pr->kids[2]->tag, "ByRef") == 0) {
                        se->is_byref = true;
                    }
                }
            }
        }
        if (n->nkids > 3 && n->kids[3]) {
            n->kids[3] = rewrite_typed_node(spec, sema, n->kids[3], gs_counter, changed);
        }
        sema_pop_scope(sema);
        return try_typed_rules_on_node(spec, sema, n, gs_counter, changed);
    }

    if (n->kind == NODE_LAMBDA) {
        sema_push_scope(sema);
        Node *params = (n->nkids > 0) ? n->kids[0] : NULL;
        if (params && params->kind == NODE_LIST) {
            for (uint32_t i = 0; i < params->nkids; i++) {
                Node *pr = params->kids[i];
                if (pr && pr->kind == NODE_PARAM && pr->nkids >= 2 && pr->kids[0]) {
                    Type *pt = sema_resolve_type_node(sema, pr->kids[1]);
                    SymEntry *se = sema_define(sema, pr->kids[0]->tag, SYM_PARAM, pt);
                    if (pr->nkids > 2 && pr->kids[2] && pr->kids[2]->kind == NODE_TAG &&
                        strcmp(pr->kids[2]->tag, "ByRef") == 0) {
                        se->is_byref = true;
                    }
                }
            }
        }
        if (n->nkids > 2 && n->kids[2]) {
            n->kids[2] = rewrite_typed_node(spec, sema, n->kids[2], gs_counter, changed);
        }
        sema_pop_scope(sema);
        return try_typed_rules_on_node(spec, sema, n, gs_counter, changed);
    }

    if (n->kind == NODE_BLOCK) {
        sema_push_scope(sema);
        if (n->nkids > 0 && n->kids[0]) {
            n->kids[0] = rewrite_typed_node(spec, sema, n->kids[0], gs_counter, changed);
        }
        sema_pop_scope(sema);
        return try_typed_rules_on_node(spec, sema, n, gs_counter, changed);
    }

    if (n->kind == NODE_BLOCK_EXPR) {
        sema_push_scope(sema);
        if (n->nkids > 0 && n->kids[0]) {
            n->kids[0] = rewrite_typed_node(spec, sema, n->kids[0], gs_counter, changed);
        }
        if (n->nkids > 1 && n->kids[1]) {
            n->kids[1] = rewrite_typed_node(spec, sema, n->kids[1], gs_counter, changed);
        }
        sema_pop_scope(sema);
        return try_typed_rules_on_node(spec, sema, n, gs_counter, changed);
    }

    if (n->kind == NODE_TRY) {
        if (n->nkids > 0 && n->kids[0]) {
            n->kids[0] = rewrite_typed_node(spec, sema, n->kids[0], gs_counter, changed);
        }
        sema_push_scope(sema);
        if (n->nkids > 1 && n->kids[1] && n->kids[1]->tag) {
            sema_define(sema, n->kids[1]->tag, SYM_VAR, sema->ty_ptr_void);
        }
        if (n->nkids > 2 && n->kids[2]) {
            n->kids[2] = rewrite_typed_node(spec, sema, n->kids[2], gs_counter, changed);
        }
        sema_pop_scope(sema);
        return try_typed_rules_on_node(spec, sema, n, gs_counter, changed);
    }

    if ((n->kind == NODE_LET || n->kind == NODE_STATIC_LET) && n->nkids >= 3) {
        if (n->kids[2]) {
            n->kids[2] = rewrite_typed_node(spec, sema, n->kids[2], gs_counter, changed);
        }
        Node *rep = try_typed_rules_on_node(spec, sema, n, gs_counter, changed);
        if (rep && (rep->kind == NODE_LET || rep->kind == NODE_STATIC_LET) && rep->nkids >= 3) {
            Type *vt = NULL;
            if (rep->kids[1] && rep->kids[1]->kind != NODE_TY_INFER && rep->kids[1]->kind != NODE_NONE) {
                vt = sema_resolve_type_node(sema, rep->kids[1]);
                if (vt && vt->kind == TY_ARRAY && vt->is_unsized && rep->kids[2]) {
                    vt = sema_resolve_unsized_array(sema, vt, rep->kids[2]);
                }
            } else if (rep->kids[2] && rep->kids[2]->kind != NODE_NONE) {
                vt = sema_infer_expr(sema, rep->kids[2]);
            }
            if (!vt) vt = sema->ty_i32;
            if (rep->kids[0] && rep->kids[0]->tag) {
                sema_define(sema, rep->kids[0]->tag, SYM_VAR, vt);
            }
        }
        return rep;
    }

    /* Recurse children first (bottom-up so inner types/rewrites resolve first) */
    for (uint32_t i = 0; i < n->nkids; i++) {
        if (n->kids[i]) {
            n->kids[i] = rewrite_typed_node(spec, sema, n->kids[i], gs_counter, changed);
        }
    }
    if (n->kind == NODE_LIST) {
        n = flatten_list_node(&spec->arena, n, changed);
    }

    return try_typed_rules_on_node(spec, sema, n, gs_counter, changed);
}

bool boot_rewrite_typed(PmlSpec *spec, SemaCtx *sema, Node **root, FILE *err) {
    if (!has_typed_rules(spec)) return true;
    const uint32_t max_iters = 128;
    for (uint32_t iter = 0; iter < max_iters; iter++) {
        bool changed = false;
        *root = rewrite_typed_node(spec, sema, *root, &spec->gensym_counter, &changed);
        if (!changed) return true;
        /* Run structural rewrites on any newly created sugar nodes */
        if (!boot_rewrite_structural(spec, root, err)) return false;
    }
    fprintf(err, "pirboot: type-aware rewrite did not reach fixed point after %u iterations\n", max_iters);
    return false;
}

/* ========================================================================= */
/* With Desugaring Pass: Lexical Record-Field Opening                        */
/* ========================================================================= */

typedef struct WithFrame {
    const char *ptr_var;
    Type *rec_ty;
    uint32_t local_floor;
} WithFrame;

typedef struct WithCtx {
    PmlSpec *spec;
    SemaCtx *sema;
    FILE *err;
    bool failed;
    WithFrame withs[64];
    uint32_t n_withs;
    uint32_t with_floor;
    const char *locals[512];
    uint32_t n_locals;
    uint32_t with_counter;
} WithCtx;

static bool has_any_with(const Node *n) {
    if (!n) return false;
    if (n->kind == NODE_WITH) return true;
    for (uint32_t i = 0; i < n->nkids; i++) {
        if (has_any_with(n->kids[i])) return true;
    }
    return false;
}

static Node *make_ident_node(BootArena *a, const char *name, uint32_t line, uint32_t col) {
    Node *id = node_new(a, NODE_IDENT, 1);
    id->line = line;
    id->col = col;
    id->kids[0] = node_str(a, name);
    return id;
}

static Node *make_field_of_var(BootArena *a, const char *var_name, bool deref_var,
                               const char *field_name, uint32_t line, uint32_t col) {
    Node *base = make_ident_node(a, var_name, line, col);
    if (deref_var) {
        Node *d = node_new(a, NODE_DEREF, 1);
        d->line = line;
        d->col = col;
        d->kids[0] = base;
        base = d;
    }
    Node *f = node_new(a, NODE_FIELD, 2);
    f->line = line;
    f->col = col;
    f->kids[0] = base;
    f->kids[1] = node_str(a, field_name);
    return f;
}

static void with_preregister_nested_funcs(SemaCtx *sema, const Node *blk) {
    if (!blk || (blk->kind != NODE_BLOCK && blk->kind != NODE_BLOCK_EXPR)) return;
    const Node *stmts = (blk->nkids > 0) ? blk->kids[0] : NULL;
    if (!stmts || stmts->kind != NODE_LIST) return;
    for (uint32_t i = 0; i < stmts->nkids; i++) {
        const Node *st = stmts->kids[i];
        if (!st || st->kind != NODE_FUNC || st->nkids < 4 || !st->kids[0] || !st->kids[0]->tag) continue;
        Type *ft = (Type *)boot_arena_alloc(sema->arena, sizeof(Type), _Alignof(Type));
        memset(ft, 0, sizeof(Type));
        ft->kind = TY_FUNC;
        ft->ret = sema_resolve_type_node(sema, st->kids[2]);
        sema_define(sema, st->kids[0]->tag, SYM_FUNC, ft);
    }
}

static Node *with_walk(WithCtx *ctx, Node *n) {
    if (!n || ctx->failed) return n;
    BootArena *a = &ctx->spec->arena;

    switch ((int)n->kind) {
    case NODE_FUNC: {
        uint32_t saved_locals = ctx->n_locals;
        uint32_t saved_withs = ctx->n_withs;
        sema_push_scope(ctx->sema);
        Node *params = (n->nkids > 1) ? n->kids[1] : NULL;
        if (params && params->kind == NODE_LIST) {
            for (uint32_t i = 0; i < params->nkids; i++) {
                Node *pr = params->kids[i];
                if (pr && pr->kind == NODE_PARAM && pr->nkids >= 2 && pr->kids[0] && pr->kids[0]->tag) {
                    Type *pt = sema_resolve_type_node(ctx->sema, pr->kids[1]);
                    sema_define(ctx->sema, pr->kids[0]->tag, SYM_PARAM, pt);
                    if (ctx->n_locals < 512) ctx->locals[ctx->n_locals++] = pr->kids[0]->tag;
                }
            }
        }
        if (n->nkids > 3 && n->kids[3]) {
            with_preregister_nested_funcs(ctx->sema, n->kids[3]);
            n->kids[3] = with_walk(ctx, n->kids[3]);
        }
        sema_pop_scope(ctx->sema);
        ctx->n_locals = saved_locals;
        ctx->n_withs = saved_withs;
        return n;
    }

    case NODE_BLOCK:
    case NODE_BLOCK_EXPR: {
        uint32_t saved_locals = ctx->n_locals;
        sema_push_scope(ctx->sema);
        for (uint32_t i = 0; i < n->nkids; i++) {
            if (n->kids[i]) n->kids[i] = with_walk(ctx, n->kids[i]);
        }
        sema_pop_scope(ctx->sema);
        ctx->n_locals = saved_locals;
        return n;
    }

    case NODE_TRY: {
        if (n->nkids > 0 && n->kids[0]) n->kids[0] = with_walk(ctx, n->kids[0]);
        uint32_t saved_locals = ctx->n_locals;
        sema_push_scope(ctx->sema);
        if (n->nkids > 1 && n->kids[1] && n->kids[1]->kind != NODE_NONE && n->kids[1]->tag && n->kids[1]->tag[0]) {
            sema_define(ctx->sema, n->kids[1]->tag, SYM_VAR, ctx->sema->ty_ptr_void);
            if (ctx->n_locals < 512) ctx->locals[ctx->n_locals++] = n->kids[1]->tag;
        }
        if (n->nkids > 2 && n->kids[2]) n->kids[2] = with_walk(ctx, n->kids[2]);
        sema_pop_scope(ctx->sema);
        ctx->n_locals = saved_locals;
        return n;
    }

    case NODE_LAMBDA: {
        uint32_t saved_locals = ctx->n_locals;
        uint32_t saved_withs = ctx->n_withs;
        uint32_t saved_floor = ctx->with_floor;
        ctx->with_floor = ctx->n_withs;
        sema_push_scope(ctx->sema);
        Node *params = (n->nkids > 0) ? n->kids[0] : NULL;
        if (params && params->kind == NODE_LIST) {
            for (uint32_t i = 0; i < params->nkids; i++) {
                Node *pr = params->kids[i];
                if (pr && pr->kind == NODE_PARAM && pr->nkids >= 2 && pr->kids[0] && pr->kids[0]->tag) {
                    Type *pt = sema_resolve_type_node(ctx->sema, pr->kids[1]);
                    sema_define(ctx->sema, pr->kids[0]->tag, SYM_PARAM, pt);
                    if (ctx->n_locals < 512) ctx->locals[ctx->n_locals++] = pr->kids[0]->tag;
                }
            }
        }
        if (n->nkids > 2 && n->kids[2]) {
            n->kids[2] = with_walk(ctx, n->kids[2]);
        }
        sema_pop_scope(ctx->sema);
        ctx->n_locals = saved_locals;
        ctx->n_withs = saved_withs;
        ctx->with_floor = saved_floor;
        return n;
    }

    case NODE_LET:
    case NODE_STATIC_LET: {
        if (n->nkids > 2 && n->kids[2]) {
            n->kids[2] = with_walk(ctx, n->kids[2]);
        }
        Type *vt = NULL;
        if (n->nkids > 1 && n->kids[1] && n->kids[1]->kind != NODE_TY_INFER && n->kids[1]->kind != NODE_NONE) {
            vt = sema_resolve_type_node(ctx->sema, n->kids[1]);
        } else if (n->nkids > 2 && n->kids[2] && n->kids[2]->kind != NODE_NONE) {
            vt = sema_infer_expr(ctx->sema, n->kids[2]);
        }
        if (!vt) vt = ctx->sema->ty_i32;
        if (n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
            sema_define(ctx->sema, n->kids[0]->tag, SYM_VAR, vt);
            if (ctx->n_locals < 512) ctx->locals[ctx->n_locals++] = n->kids[0]->tag;
        }
        return n;
    }

    case NODE_WITH: {
        if (n->nkids < 2) return n;
        Node *expr = with_walk(ctx, n->kids[0]);
        Type *wt = sema_infer_expr(ctx->sema, expr);
        Type *rec_ty = NULL;
        Node *ptr_expr = NULL;
        if (wt && wt->kind == TY_PTR && wt->elem &&
            (wt->elem->kind == TY_STRUCT || wt->elem->kind == TY_UNION)) {
            rec_ty = wt->elem;
            ptr_expr = expr;
        } else if (wt && (wt->kind == TY_STRUCT || wt->kind == TY_UNION)) {
            rec_ty = wt;
            ptr_expr = node_new(a, NODE_ADDR_OF, 1);
            ptr_expr->line = n->line;
            ptr_expr->col = n->col;
            ptr_expr->kids[0] = expr;
        } else {
            fprintf(ctx->err, "pirboot:%u:%u: error: With expression must have struct/record type\n",
                    n->line, n->col);
            ctx->failed = true;
            return n;
        }
        char wbuf[64];
        snprintf(wbuf, sizeof(wbuf), "__w%u", ctx->with_counter++);
        const char *wname = intern_s(&ctx->spec->intern, wbuf);

        bool is_anon = (!rec_ty->name || !rec_ty->name[0] ||
                        strncmp(rec_ty->name, "__anon_", 7) == 0 ||
                        strncmp(rec_ty->name, "__tuple_", 8) == 0);
        Node *let_ty = NULL;
        if (is_anon) {
            let_ty = node_new(a, NODE_TY_INFER, 0);
        } else {
            Node *tn_named = node_new(a, NODE_TY_NAMED, 1);
            tn_named->kids[0] = node_str(a, rec_ty->name);
            Node *tn_ptr = node_new(a, NODE_TY_PTR, 1);
            tn_ptr->kids[0] = tn_named;
            let_ty = tn_ptr;
        }

        Node *let_w = node_new(a, NODE_LET, 3);
        let_w->line = n->line;
        let_w->col = n->col;
        let_w->kids[0] = node_str(a, wname);
        let_w->kids[1] = let_ty;
        let_w->kids[2] = ptr_expr;

        if (ctx->n_withs >= 64) {
            fprintf(ctx->err, "pirboot:%u:%u: error: With nesting depth exceeded (max 64)\n",
                    n->line, n->col);
            ctx->failed = true;
            return n;
        }
        sema_push_scope(ctx->sema);
        sema_define(ctx->sema, wname, SYM_VAR, sema_make_ptr(ctx->sema, rec_ty));
        ctx->withs[ctx->n_withs].ptr_var = wname;
        ctx->withs[ctx->n_withs].rec_ty = rec_ty;
        ctx->withs[ctx->n_withs].local_floor = ctx->n_locals;
        ctx->n_withs++;
        Node *body = with_walk(ctx, n->kids[1]);
        ctx->n_withs--;
        sema_pop_scope(ctx->sema);

        Node *stmts = node_new(a, NODE_LIST, 2);
        stmts->kids[0] = let_w;
        stmts->kids[1] = body ? body : node_new(a, NODE_NOP, 0);
        Node *blk = node_new(a, NODE_BLOCK, 1);
        blk->line = n->line;
        blk->col = n->col;
        blk->kids[0] = stmts;
        return blk;
    }

    case NODE_FIELD: {
        if (n->nkids > 0 && n->kids[0]) n->kids[0] = with_walk(ctx, n->kids[0]);
        return n;
    }

    case NODE_IDENT: {
        if (ctx->n_withs > ctx->with_floor && n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
            const char *cand = n->orig_name ? n->orig_name : n->kids[0]->tag;
            const char *ccand = sema_canon(ctx->sema, cand);
            for (int32_t wi = (int32_t)ctx->n_withs - 1; wi >= (int32_t)ctx->with_floor; wi--) {
                const WithFrame *wf = &ctx->withs[wi];
                bool shadowed = false;
                for (uint32_t li = wf->local_floor; li < ctx->n_locals; li++) {
                    if (sema_canon(ctx->sema, ctx->locals[li]) == ccand) {
                        shadowed = true;
                        break;
                    }
                }
                if (shadowed) break;
                FieldPath fp;
                if (sema_find_field_path(ctx->sema, wf->rec_ty, cand, &fp)) {
                    return make_field_of_var(a, wf->ptr_var, true, cand, n->line, n->col);
                }
            }
        }
        return n;
    }

    default:
        for (uint32_t i = 0; i < n->nkids; i++) {
            if (n->kids[i]) n->kids[i] = with_walk(ctx, n->kids[i]);
        }
        return n;
    }
}

bool boot_desugar_with(PmlSpec *spec, SemaCtx *sema, Node **root, FILE *err) {
    if (!root || !*root || !has_any_with(*root)) return true;
    WithCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.spec = spec;
    ctx.sema = sema;
    ctx.err = err;
    *root = with_walk(&ctx, *root);
    return !ctx.failed;
}

/* ========================================================================= */
/* Hoisting Pass: Lexical Display Capture, Lambdas & Nested Declarations     */
/* ========================================================================= */

typedef struct StaticBind {
    const char *local_name;
    const char *global_name; /* NULL means shadowed by local Let/Param */
} StaticBind;

typedef struct HoistCtx {
    PmlSpec *spec;
    NodeVec hoisted_types;
    NodeVec hoisted_globals;
    NodeVec hoisted_funcs;
    uint32_t lambda_counter;
    uint32_t static_counter;
    uint32_t nested_fn_counter;
    const char *seen_fns[512];
    uint32_t n_seen_fns;
    StaticBind static_map[512];
    uint32_t n_statics;
} HoistCtx;

static bool hoist_fn_seen(const HoistCtx *ctx, const char *name) {
    for (uint32_t i = 0; i < ctx->n_seen_fns; i++) {
        if (match_exact_name(ctx->spec, ctx->seen_fns[i], name)) return true;
    }
    return false;
}

static void hoist_fn_mark(HoistCtx *ctx, const char *name) {
    if (ctx->n_seen_fns < 512) {
        ctx->seen_fns[ctx->n_seen_fns++] = name;
    }
}

static const char *hoist_lookup_static(const HoistCtx *ctx, const char *name) {
    for (int32_t i = (int32_t)ctx->n_statics - 1; i >= 0; i--) {
        if (match_exact_name(ctx->spec, ctx->static_map[i].local_name, name)) {
            return ctx->static_map[i].global_name;
        }
    }
    return NULL;
}

typedef struct CapVar {
    const char *name;
    Node *ty_node;
    bool is_param;
    bool is_byref;
    bool captured;
} CapVar;

static bool has_nested_func_rec(const Node *n) {
    if (!n) return false;
    if (n->kind == NODE_FUNC || n->kind == NODE_LAMBDA) return true;
    for (uint32_t i = 0; i < n->nkids; i++) {
        if (has_nested_func_rec(n->kids[i])) return true;
    }
    return false;
}

static bool cap_is_shadowed(PmlSpec *spec, const char **shadows, uint32_t n_shadows, const char *name) {
    for (uint32_t i = 0; i < n_shadows; i++) {
        if (match_exact_name(spec, shadows[i], name)) return true;
    }
    return false;
}

static int32_t cap_find_var(PmlSpec *spec, const CapVar *vars, uint32_t n_vars, const char *name) {
    for (uint32_t i = 0; i < n_vars; i++) {
        if (match_exact_name(spec, vars[i].name, name)) return (int32_t)i;
    }
    return -1;
}

static void cap_scan_rec(PmlSpec *spec, const Node *n, CapVar *vars, uint32_t n_vars,
                         bool in_nested, bool is_root_block,
                         const char **shadows, uint32_t n_shadows) {
    if (!n) return;
    if (n->kind == NODE_FUNC) {
        uint32_t ns = n_shadows;
        const Node *ps = (n->nkids > 1) ? n->kids[1] : NULL;
        if (ps && ps->kind == NODE_LIST) {
            for (uint32_t i = 0; i < ps->nkids; i++) {
                const Node *pr = ps->kids[i];
                if (pr && pr->kind == NODE_PARAM && pr->nkids >= 1 && pr->kids[0] && pr->kids[0]->tag) {
                    if (ns < 512) shadows[ns++] = pr->kids[0]->tag;
                }
            }
        }
        if (n->nkids > 3 && n->kids[3]) {
            cap_scan_rec(spec, n->kids[3], vars, n_vars, true, false, shadows, ns);
        }
        return;
    }
    if (n->kind == NODE_LAMBDA) {
        uint32_t ns = n_shadows;
        const Node *ps = (n->nkids > 0) ? n->kids[0] : NULL;
        if (ps && ps->kind == NODE_LIST) {
            for (uint32_t i = 0; i < ps->nkids; i++) {
                const Node *pr = ps->kids[i];
                if (pr && pr->kind == NODE_PARAM && pr->nkids >= 1 && pr->kids[0] && pr->kids[0]->tag) {
                    if (ns < 512) shadows[ns++] = pr->kids[0]->tag;
                }
            }
        }
        if (n->nkids > 2 && n->kids[2]) {
            cap_scan_rec(spec, n->kids[2], vars, n_vars, true, false, shadows, ns);
        }
        return;
    }
    if (n->kind == NODE_TRY) {
        if (n->nkids > 0 && n->kids[0]) {
            cap_scan_rec(spec, n->kids[0], vars, n_vars, in_nested, false, shadows, n_shadows);
        }
        uint32_t ns = n_shadows;
        if (n->nkids > 1 && n->kids[1] && n->kids[1]->tag && ns < 512) {
            shadows[ns++] = n->kids[1]->tag;
        }
        if (n->nkids > 2 && n->kids[2]) {
            cap_scan_rec(spec, n->kids[2], vars, n_vars, in_nested, false, shadows, ns);
        }
        return;
    }
    if (n->kind == NODE_BLOCK || n->kind == NODE_BLOCK_EXPR) {
        uint32_t ns = n_shadows;
        bool cap_scope = is_root_block || (!in_nested && has_nested_func_rec(n));
        const Node *stmts = (n->nkids > 0) ? n->kids[0] : NULL;
        if (stmts && stmts->kind == NODE_LIST) {
            for (uint32_t i = 0; i < stmts->nkids; i++) {
                const Node *st = stmts->kids[i];
                if (!st) continue;
                if (st->kind == NODE_LET) {
                    if (st->nkids > 2 && st->kids[2]) {
                        cap_scan_rec(spec, st->kids[2], vars, n_vars, in_nested, false, shadows, ns);
                    }
                    if ((in_nested || !cap_scope) && st->nkids > 0 && st->kids[0] && st->kids[0]->tag && ns < 512) {
                        shadows[ns++] = st->kids[0]->tag;
                    }
                } else {
                    cap_scan_rec(spec, st, vars, n_vars, in_nested, false, shadows, ns);
                }
            }
        }
        if (n->kind == NODE_BLOCK_EXPR && n->nkids > 1 && n->kids[1]) {
            cap_scan_rec(spec, n->kids[1], vars, n_vars, in_nested, false, shadows, ns);
        }
        return;
    }
    if (n->kind == NODE_FIELD) {
        if (n->nkids > 0) cap_scan_rec(spec, n->kids[0], vars, n_vars, in_nested, false, shadows, n_shadows);
        return;
    }
    if (n->kind == NODE_IDENT && in_nested && n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
        const char *nm = n->kids[0]->tag;
        if (!cap_is_shadowed(spec, shadows, n_shadows, nm)) {
            int32_t idx = cap_find_var(spec, vars, n_vars, nm);
            if (idx >= 0) vars[idx].captured = true;
        }
        return;
    }
    for (uint32_t i = 0; i < n->nkids; i++) {
        cap_scan_rec(spec, n->kids[i], vars, n_vars, in_nested, false, shadows, n_shadows);
    }
}

static Node *cap_make_access(BootArena *a, const CapVar *cv, const char *disp_name,
                             const char *fr_var, bool in_nested, uint32_t line, uint32_t col) {
    Node *acc = make_field_of_var(a, in_nested ? disp_name : fr_var, in_nested, cv->name, line, col);
    if (cv->is_byref) {
        Node *d = node_new(a, NODE_DEREF, 1);
        d->line = line;
        d->col = col;
        d->kids[0] = acc;
        return d;
    }
    return acc;
}

static Node *cap_rewrite_rec(PmlSpec *spec, Node *n, const CapVar *vars, uint32_t n_vars,
                             const char *disp_name, const char *fr_var,
                             bool in_nested, bool is_root_block,
                             const char **shadows, uint32_t n_shadows) {
    if (!n) return NULL;
    BootArena *a = &spec->arena;
    if (n->kind == NODE_FUNC) {
        uint32_t ns = n_shadows;
        Node *ps = (n->nkids > 1) ? n->kids[1] : NULL;
        if (ps && ps->kind == NODE_LIST) {
            for (uint32_t i = 0; i < ps->nkids; i++) {
                Node *pr = ps->kids[i];
                if (pr && pr->kind == NODE_PARAM && pr->nkids >= 1 && pr->kids[0] && pr->kids[0]->tag) {
                    if (ns < 512) shadows[ns++] = pr->kids[0]->tag;
                }
            }
        }
        if (n->nkids > 3 && n->kids[3]) {
            n->kids[3] = cap_rewrite_rec(spec, n->kids[3], vars, n_vars, disp_name, fr_var,
                                         true, false, shadows, ns);
        }
        return n;
    }
    if (n->kind == NODE_LAMBDA) {
        uint32_t ns = n_shadows;
        Node *ps = (n->nkids > 0) ? n->kids[0] : NULL;
        if (ps && ps->kind == NODE_LIST) {
            for (uint32_t i = 0; i < ps->nkids; i++) {
                Node *pr = ps->kids[i];
                if (pr && pr->kind == NODE_PARAM && pr->nkids >= 1 && pr->kids[0] && pr->kids[0]->tag) {
                    if (ns < 512) shadows[ns++] = pr->kids[0]->tag;
                }
            }
        }
        if (n->nkids > 2 && n->kids[2]) {
            n->kids[2] = cap_rewrite_rec(spec, n->kids[2], vars, n_vars, disp_name, fr_var,
                                         true, false, shadows, ns);
        }
        return n;
    }
    if (n->kind == NODE_TRY) {
        if (n->nkids > 0 && n->kids[0]) {
            n->kids[0] = cap_rewrite_rec(spec, n->kids[0], vars, n_vars, disp_name, fr_var,
                                         in_nested, false, shadows, n_shadows);
        }
        uint32_t ns = n_shadows;
        if (n->nkids > 1 && n->kids[1] && n->kids[1]->tag && ns < 512) {
            shadows[ns++] = n->kids[1]->tag;
        }
        if (n->nkids > 2 && n->kids[2]) {
            n->kids[2] = cap_rewrite_rec(spec, n->kids[2], vars, n_vars, disp_name, fr_var,
                                         in_nested, false, shadows, ns);
        }
        return n;
    }
    if (n->kind == NODE_BLOCK || n->kind == NODE_BLOCK_EXPR) {
        uint32_t ns = n_shadows;
        bool cap_scope = is_root_block || (!in_nested && has_nested_func_rec(n));
        Node *stmts = (n->nkids > 0) ? n->kids[0] : NULL;
        if (stmts && stmts->kind == NODE_LIST) {
            for (uint32_t i = 0; i < stmts->nkids; i++) {
                Node *st = stmts->kids[i];
                if (!st) continue;
                if (st->kind == NODE_LET && st->nkids >= 3 && st->kids[0] && st->kids[0]->tag) {
                    const char *lnm = st->kids[0]->tag;
                    if (st->kids[2]) {
                        st->kids[2] = cap_rewrite_rec(spec, st->kids[2], vars, n_vars, disp_name, fr_var,
                                                      in_nested, false, shadows, ns);
                    }
                    if (!in_nested && cap_scope) {
                        int32_t idx = cap_find_var(spec, vars, n_vars, lnm);
                        if (idx >= 0 && !vars[idx].is_param && vars[idx].captured) {
                            if (st->kids[2] && st->kids[2]->kind != NODE_NONE) {
                                Node *asgn = node_new(a, NODE_ASSIGN, 2);
                                asgn->line = st->line;
                                asgn->col = st->col;
                                asgn->kids[0] = make_field_of_var(a, fr_var, false, vars[idx].name, st->line, st->col);
                                asgn->kids[1] = st->kids[2];
                                stmts->kids[i] = asgn;
                            } else {
                                stmts->kids[i] = node_new(a, NODE_NOP, 0);
                            }
                            continue;
                        }
                    } else if ((in_nested || !cap_scope) && ns < 512) {
                        shadows[ns++] = lnm;
                    }
                } else {
                    stmts->kids[i] = cap_rewrite_rec(spec, st, vars, n_vars, disp_name, fr_var,
                                                     in_nested, false, shadows, ns);
                }
            }
        }
        if (n->kind == NODE_BLOCK_EXPR && n->nkids > 1 && n->kids[1]) {
            n->kids[1] = cap_rewrite_rec(spec, n->kids[1], vars, n_vars, disp_name, fr_var,
                                         in_nested, false, shadows, ns);
        }
        return n;
    }
    if (n->kind == NODE_FIELD) {
        if (n->nkids > 0 && n->kids[0]) {
            n->kids[0] = cap_rewrite_rec(spec, n->kids[0], vars, n_vars, disp_name, fr_var,
                                         in_nested, false, shadows, n_shadows);
        }
        return n;
    }
    if (n->kind == NODE_IDENT && n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
        const char *nm = n->kids[0]->tag;
        if (!cap_is_shadowed(spec, shadows, n_shadows, nm)) {
            int32_t idx = cap_find_var(spec, vars, n_vars, nm);
            if (idx >= 0 && vars[idx].captured) {
                return cap_make_access(a, &vars[idx], disp_name, fr_var, in_nested, n->line, n->col);
            }
        }
        return n;
    }
    for (uint32_t i = 0; i < n->nkids; i++) {
        if (n->kids[i]) {
            n->kids[i] = cap_rewrite_rec(spec, n->kids[i], vars, n_vars, disp_name, fr_var,
                                         in_nested, false, shadows, n_shadows);
        }
    }
    return n;
}

static void cap_collect_lets_rec(PmlSpec *spec, Node *n, CapVar *vars, uint32_t *n_vars) {
    if (!n || *n_vars >= 256) return;
    if (n->kind == NODE_FUNC || n->kind == NODE_LAMBDA) return;
    if (n->kind == NODE_BLOCK || n->kind == NODE_BLOCK_EXPR) {
        if (!has_nested_func_rec(n)) return;
        Node *stmts = (n->nkids > 0) ? n->kids[0] : NULL;
        if (stmts && stmts->kind == NODE_LIST) {
            for (uint32_t i = 0; i < stmts->nkids && *n_vars < 256; i++) {
                Node *st = stmts->kids[i];
                if (!st) continue;
                if (st->kind == NODE_LET && st->nkids >= 2 && st->kids[0] && st->kids[0]->tag &&
                    st->kids[1] && st->kids[1]->kind != NODE_TY_INFER && st->kids[1]->kind != NODE_NONE) {
                    if (cap_find_var(spec, vars, *n_vars, st->kids[0]->tag) < 0) {
                        vars[*n_vars].name = st->kids[0]->tag;
                        vars[*n_vars].ty_node = st->kids[1];
                        vars[*n_vars].is_param = false;
                        vars[*n_vars].is_byref = false;
                        vars[*n_vars].captured = false;
                        (*n_vars)++;
                    }
                } else {
                    cap_collect_lets_rec(spec, st, vars, n_vars);
                }
            }
        }
        return;
    }
    for (uint32_t i = 0; i < n->nkids && *n_vars < 256; i++) {
        if (n->kids[i]) cap_collect_lets_rec(spec, n->kids[i], vars, n_vars);
    }
}

static void capture_func_frame(HoistCtx *ctx, Node *fn) {
    if (!fn || fn->kind != NODE_FUNC || fn->nkids < 4 || !fn->kids[3]) return;
    if (!has_nested_func_rec(fn->kids[3])) return;
    Node *body = fn->kids[3];
    if (body->kind != NODE_BLOCK || body->nkids == 0 || !body->kids[0] ||
        body->kids[0]->kind != NODE_LIST) {
        return;
    }

    CapVar vars[256];
    uint32_t n_vars = 0;

    /* Collect params of fn */
    Node *ps = fn->kids[1];
    if (ps && ps->kind == NODE_LIST) {
        for (uint32_t i = 0; i < ps->nkids && n_vars < 256; i++) {
            Node *pr = ps->kids[i];
            if (pr && pr->kind == NODE_PARAM && pr->nkids >= 2 && pr->kids[0] && pr->kids[0]->tag &&
                pr->kids[1] && pr->kids[1]->kind != NODE_TY_INFER && pr->kids[1]->kind != NODE_NONE) {
                vars[n_vars].name = pr->kids[0]->tag;
                vars[n_vars].ty_node = pr->kids[1];
                vars[n_vars].is_param = true;
                vars[n_vars].is_byref = (pr->nkids > 2 && pr->kids[2] && pr->kids[2]->tag &&
                                         strcmp(pr->kids[2]->tag, "ByRef") == 0);
                vars[n_vars].captured = false;
                n_vars++;
            }
        }
    }

    /* Collect local Let declarations in fn's body and inner blocks containing nested Funcs */
    cap_collect_lets_rec(ctx->spec, body, vars, &n_vars);
    if (n_vars == 0) return;

    const char *shadows[512];
    cap_scan_rec(ctx->spec, body, vars, n_vars, false, true, shadows, 0);

    uint32_t n_cap = 0;
    uint32_t n_cap_params = 0;
    for (uint32_t i = 0; i < n_vars; i++) {
        if (vars[i].captured) {
            n_cap++;
            if (vars[i].is_param) n_cap_params++;
        }
    }
    if (n_cap == 0) return;

    BootArena *a = &ctx->spec->arena;
    const char *fn_name = boot_mangle_name(ctx->spec, fn->kids[0]);
    if (!fn_name || !fn_name[0]) fn_name = "fn";
    const char *frame_name = intern_fmt(&ctx->spec->intern, "__frame_%s", fn_name);
    const char *disp_name = intern_fmt(&ctx->spec->intern, "__disp_%s", fn_name);
    const char *fr_var = intern_s(&ctx->spec->intern, "__fr");
    const char *old_var = intern_s(&ctx->spec->intern, "__old_disp");

    /* 1. Synthesize TypeStruct(__frame_<fn>, fields, false, None) */
    Node *flist = node_new(a, NODE_LIST, n_cap);
    uint32_t fi = 0;
    for (uint32_t i = 0; i < n_vars; i++) {
        if (!vars[i].captured) continue;
        Node *fty = vars[i].ty_node;
        if (vars[i].is_byref) {
            Node *pt = node_new(a, NODE_TY_PTR, 1);
            pt->kids[0] = fty;
            fty = pt;
        }
        Node *fd = node_new(a, NODE_FIELD_DECL, 2);
        fd->line = fn->line;
        fd->col = fn->col;
        fd->kids[0] = node_str(a, vars[i].name);
        fd->kids[1] = fty;
        flist->kids[fi++] = fd;
    }
    Node *ts = node_new(a, NODE_TYPE_STRUCT, 4);
    ts->line = fn->line;
    ts->col = fn->col;
    ts->kids[0] = node_str(a, frame_name);
    ts->kids[1] = flist;
    ts->kids[2] = node_bool(a, false);
    ts->kids[3] = node_new(a, NODE_NONE, 0);
    nodevec_push(&ctx->hoisted_types, ts);

    /* 2. Synthesize Global(__disp_<fn>, Ptr(Named(__frame_<fn>)), LitNull, false, Private) */
    Node *fnamed = node_new(a, NODE_TY_NAMED, 1);
    fnamed->kids[0] = node_str(a, frame_name);
    Node *fptr = node_new(a, NODE_TY_PTR, 1);
    fptr->kids[0] = fnamed;
    Node *gdisp = node_new(a, NODE_GLOBAL, 5);
    gdisp->line = fn->line;
    gdisp->col = fn->col;
    gdisp->kids[0] = node_str(a, disp_name);
    gdisp->kids[1] = fptr;
    gdisp->kids[2] = node_new(a, NODE_LIT_NULL, 0);
    gdisp->kids[3] = node_bool(a, false);
    gdisp->kids[4] = node_tag(a, intern_s(&ctx->spec->intern, "Private"));
    nodevec_push(&ctx->hoisted_globals, gdisp);

    /* 3. Rewrite references in fn's body and all descendant nested functions */
    fn->kids[3] = cap_rewrite_rec(ctx->spec, body, vars, n_vars, disp_name, fr_var,
                                  false, true, shadows, 0);

    /* 4. Prepend frame setup + Defer display restore + param copies to fn's body */
    uint32_t pre = 4 + n_cap_params;
    Node *old_stmts = fn->kids[3]->kids[0];
    Node *new_stmts = node_new(a, NODE_LIST, pre + old_stmts->nkids);
    uint32_t pos = 0;

    /* Let("__fr", Named(frame_name), None) */
    Node *fnamed2 = node_new(a, NODE_TY_NAMED, 1);
    fnamed2->kids[0] = node_str(a, frame_name);
    Node *let_fr = node_new(a, NODE_LET, 3);
    let_fr->line = fn->line;
    let_fr->col = fn->col;
    let_fr->kids[0] = node_str(a, fr_var);
    let_fr->kids[1] = fnamed2;
    let_fr->kids[2] = node_new(a, NODE_NONE, 0);
    new_stmts->kids[pos++] = let_fr;

    /* Let("__old_disp", Ptr(Named(frame_name)), Ident(disp_name)) */
    Node *fnamed3 = node_new(a, NODE_TY_NAMED, 1);
    fnamed3->kids[0] = node_str(a, frame_name);
    Node *fptr2 = node_new(a, NODE_TY_PTR, 1);
    fptr2->kids[0] = fnamed3;
    Node *let_old = node_new(a, NODE_LET, 3);
    let_old->line = fn->line;
    let_old->col = fn->col;
    let_old->kids[0] = node_str(a, old_var);
    let_old->kids[1] = fptr2;
    let_old->kids[2] = make_ident_node(a, disp_name, fn->line, fn->col);
    new_stmts->kids[pos++] = let_old;

    /* Defer(Assign(Ident(disp_name), Ident("__old_disp"))) */
    Node *restore = node_new(a, NODE_ASSIGN, 2);
    restore->line = fn->line;
    restore->col = fn->col;
    restore->kids[0] = make_ident_node(a, disp_name, fn->line, fn->col);
    restore->kids[1] = make_ident_node(a, old_var, fn->line, fn->col);
    Node *def = node_new(a, NODE_DEFER, 1);
    def->line = fn->line;
    def->col = fn->col;
    def->kids[0] = restore;
    new_stmts->kids[pos++] = def;

    /* Assign(Ident(disp_name), AddrOf(Ident("__fr"))) */
    Node *ao_fr = node_new(a, NODE_ADDR_OF, 1);
    ao_fr->line = fn->line;
    ao_fr->col = fn->col;
    ao_fr->kids[0] = make_ident_node(a, fr_var, fn->line, fn->col);
    Node *set_disp = node_new(a, NODE_ASSIGN, 2);
    set_disp->line = fn->line;
    set_disp->col = fn->col;
    set_disp->kids[0] = make_ident_node(a, disp_name, fn->line, fn->col);
    set_disp->kids[1] = ao_fr;
    new_stmts->kids[pos++] = set_disp;

    /* Copy each captured param into __fr */
    for (uint32_t i = 0; i < n_vars; i++) {
        if (!vars[i].captured || !vars[i].is_param) continue;
        Node *rhs = make_ident_node(a, vars[i].name, fn->line, fn->col);
        if (vars[i].is_byref) {
            Node *ao = node_new(a, NODE_ADDR_OF, 1);
            ao->line = fn->line;
            ao->col = fn->col;
            ao->kids[0] = rhs;
            rhs = ao;
        }
        Node *cp = node_new(a, NODE_ASSIGN, 2);
        cp->line = fn->line;
        cp->col = fn->col;
        cp->kids[0] = make_field_of_var(a, fr_var, false, vars[i].name, fn->line, fn->col);
        cp->kids[1] = rhs;
        new_stmts->kids[pos++] = cp;
    }

    for (uint32_t i = 0; i < old_stmts->nkids; i++) {
        new_stmts->kids[pos++] = old_stmts->kids[i];
    }
    fn->kids[3]->kids[0] = new_stmts;
}

static Node *hoist_walk(HoistCtx *ctx, Node *n, bool in_block) {
    if (!n) return NULL;
    BootArena *a = &ctx->spec->arena;

    if (n->kind == NODE_FUNC) {
        capture_func_frame(ctx, n);
        uint32_t saved_statics = ctx->n_statics;
        Node *ps = (n->nkids > 1) ? n->kids[1] : NULL;
        if (ps && ps->kind == NODE_LIST) {
            for (uint32_t i = 0; i < ps->nkids; i++) {
                Node *pr = ps->kids[i];
                if (pr && pr->kind == NODE_PARAM && pr->nkids >= 1 && pr->kids[0] && pr->kids[0]->tag) {
                    if (ctx->n_statics < 512) {
                        ctx->static_map[ctx->n_statics].local_name = pr->kids[0]->tag;
                        ctx->static_map[ctx->n_statics].global_name = NULL;
                        ctx->n_statics++;
                    }
                }
            }
        }
        for (uint32_t i = 0; i < n->nkids; i++) {
            if (n->kids[i]) n->kids[i] = hoist_walk(ctx, n->kids[i], in_block);
        }
        ctx->n_statics = saved_statics;
        return n;
    }

    if (n->kind == NODE_IDENT && ctx->n_statics > 0 && n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
        const char *gname = hoist_lookup_static(ctx, n->kids[0]->tag);
        if (gname) {
            n->kids[0] = node_str(a, gname);
        }
        return n;
    }

    /* First recurse into children */
    if (n->kind == NODE_BLOCK || n->kind == NODE_BLOCK_EXPR) {
        uint32_t saved_statics = ctx->n_statics;
        Node *stmts = (n->nkids > 0) ? n->kids[0] : NULL;
        if (stmts && stmts->kind == NODE_LIST) {
            /* Prescan direct nested Func declarations in this block and disambiguate
               any that collide with an already-defined function name. */
            for (uint32_t i = 0; i < stmts->nkids; i++) {
                Node *st = stmts->kids[i];
                if (st && st->kind == NODE_FUNC && st->nkids > 0 && st->kids[0] && st->kids[0]->tag) {
                    const char *fnm = st->kids[0]->tag;
                    if (hoist_fn_seen(ctx, fnm)) {
                        const char *uniq = intern_fmt(&ctx->spec->intern, "__nested_%u_%s",
                                                      ctx->nested_fn_counter++, fnm);
                        st->kids[0] = node_str(a, uniq);
                        hoist_fn_mark(ctx, uniq);
                        if (ctx->n_statics < 512) {
                            ctx->static_map[ctx->n_statics].local_name = fnm;
                            ctx->static_map[ctx->n_statics].global_name = uniq;
                            ctx->n_statics++;
                        }
                    } else {
                        hoist_fn_mark(ctx, fnm);
                        if (ctx->n_statics < 512) {
                            ctx->static_map[ctx->n_statics].local_name = fnm;
                            ctx->static_map[ctx->n_statics].global_name = NULL;
                            ctx->n_statics++;
                        }
                    }
                }
            }
            for (uint32_t i = 0; i < stmts->nkids; i++) {
                Node *st = stmts->kids[i];
                if (!st) continue;
                if (st->kind == NODE_STATIC_LET && st->nkids >= 3 && st->kids[0] && st->kids[0]->tag) {
                    const char *lname = st->kids[0]->tag;
                    Node *ty = st->kids[1];
                    Node *init = st->kids[2] ? hoist_walk(ctx, st->kids[2], false) : NULL;
                    const char *gname = intern_fmt(&ctx->spec->intern, "__static_%u_%s", ctx->static_counter++, lname);
                    Node *g = node_new(a, NODE_GLOBAL, 5);
                    g->line = st->line;
                    g->col = st->col;
                    g->kids[0] = node_str(a, gname);
                    g->kids[1] = ty;
                    g->kids[2] = init;
                    g->kids[3] = node_bool(a, false);
                    g->kids[4] = node_tag(a, intern_s(&ctx->spec->intern, "Private"));
                    nodevec_push(&ctx->hoisted_globals, g);
                    if (ctx->n_statics < 512) {
                        ctx->static_map[ctx->n_statics].local_name = lname;
                        ctx->static_map[ctx->n_statics].global_name = gname;
                        ctx->n_statics++;
                    }
                    stmts->kids[i] = node_new(a, NODE_NOP, 0);
                    continue;
                }
                if (st->kind == NODE_LET && st->nkids >= 3 && st->kids[0] && st->kids[0]->tag) {
                    if (st->kids[2]) st->kids[2] = hoist_walk(ctx, st->kids[2], false);
                    if (ctx->n_statics < 512) {
                        ctx->static_map[ctx->n_statics].local_name = st->kids[0]->tag;
                        ctx->static_map[ctx->n_statics].global_name = NULL;
                        ctx->n_statics++;
                    }
                    stmts->kids[i] = st;
                    continue;
                }
                st = hoist_walk(ctx, st, true);
                if (st->kind == NODE_FUNC) {
                    nodevec_push(&ctx->hoisted_funcs, st);
                    stmts->kids[i] = node_new(a, NODE_NOP, 0);
                } else if (st->kind == NODE_TYPE_STRUCT || st->kind == NODE_TYPE_UNION ||
                           st->kind == NODE_TYPE_ENUM || st->kind == NODE_TYPE_ALIAS ||
                           st->kind == NODE_CONST_DECL) {
                    nodevec_push(&ctx->hoisted_types, st);
                    stmts->kids[i] = node_new(a, NODE_NOP, 0);
                } else {
                    stmts->kids[i] = st;
                }
            }
        }
        if (n->kind == NODE_BLOCK_EXPR && n->nkids > 1 && n->kids[1]) {
            n->kids[1] = hoist_walk(ctx, n->kids[1], false);
        }
        ctx->n_statics = saved_statics;
        return n;
    }

    if (n->kind == NODE_TRY) {
        if (n->nkids > 0 && n->kids[0]) n->kids[0] = hoist_walk(ctx, n->kids[0], in_block);
        uint32_t saved_statics = ctx->n_statics;
        if (n->nkids > 1 && n->kids[1] && n->kids[1]->kind != NODE_NONE && n->kids[1]->tag && n->kids[1]->tag[0]) {
            if (ctx->n_statics < 512) {
                ctx->static_map[ctx->n_statics].local_name = n->kids[1]->tag;
                ctx->static_map[ctx->n_statics].global_name = NULL;
                ctx->n_statics++;
            }
        }
        if (n->nkids > 2 && n->kids[2]) n->kids[2] = hoist_walk(ctx, n->kids[2], in_block);
        ctx->n_statics = saved_statics;
        return n;
    }

    if (n->kind == NODE_LAMBDA) {
        uint32_t saved_statics = ctx->n_statics;
        if (n->nkids > 0 && n->kids[0]) {
            n->kids[0] = hoist_walk(ctx, n->kids[0], false);
            if (n->kids[0]->kind == NODE_LIST) {
                for (uint32_t i = 0; i < n->kids[0]->nkids; i++) {
                    Node *pr = n->kids[0]->kids[i];
                    if (pr && pr->kind == NODE_PARAM && pr->nkids >= 1 && pr->kids[0] && pr->kids[0]->tag) {
                        if (ctx->n_statics < 512) {
                            ctx->static_map[ctx->n_statics].local_name = pr->kids[0]->tag;
                            ctx->static_map[ctx->n_statics].global_name = NULL;
                            ctx->n_statics++;
                        }
                    }
                }
            }
        }
        if (n->nkids > 1 && n->kids[1]) n->kids[1] = hoist_walk(ctx, n->kids[1], false);
        if (n->nkids > 2 && n->kids[2]) n->kids[2] = hoist_walk(ctx, n->kids[2], false);
        if (n->nkids > 3 && n->kids[3]) n->kids[3] = hoist_walk(ctx, n->kids[3], false);
        ctx->n_statics = saved_statics;

        char lbuf[64];
        snprintf(lbuf, sizeof(lbuf), "__lambda_%u", ctx->lambda_counter++);
        const char *lname = intern_s(&ctx->spec->intern, lbuf);

        Node *params = (n->nkids > 0 && n->kids[0]) ? n->kids[0] : node_new(a, NODE_LIST, 0);
        Node *ret = (n->nkids > 1 && n->kids[1] && n->kids[1]->kind != NODE_NONE &&
                     n->kids[1]->kind != NODE_TY_INFER)
                    ? n->kids[1]
                    : node_new(a, NODE_TY_VOID, 0);
        Node *body = (n->nkids > 2) ? n->kids[2] : NULL;
        Node *cc = (n->nkids > 3 && n->kids[3] && n->kids[3]->kind != NODE_NONE) ? n->kids[3] : NULL;

        if (!body || body->kind != NODE_BLOCK) {
            Node *stmt = NULL;
            if (!body || body->kind == NODE_NONE) {
                stmt = node_new(a, NODE_NOP, 0);
            } else if (ret->kind == NODE_TY_VOID) {
                stmt = node_new(a, NODE_EXPR_STMT, 1);
                stmt->kids[0] = body;
            } else {
                stmt = node_new(a, NODE_RETURN, 1);
                stmt->kids[0] = body;
            }
            Node *sl = node_new(a, NODE_LIST, 1);
            sl->kids[0] = stmt;
            Node *blk = node_new(a, NODE_BLOCK, 1);
            blk->kids[0] = sl;
            blk->line = n->line;
            blk->col = n->col;
            body = blk;
        }

        Node *fn = node_new(a, NODE_FUNC, 6);
        fn->line = n->line;
        fn->col = n->col;
        fn->kids[0] = node_str(a, lname);
        fn->kids[1] = params;
        fn->kids[2] = ret;
        fn->kids[3] = body;
        fn->kids[4] = cc;
        fn->kids[5] = node_tag(a, intern_s(&ctx->spec->intern, "Private"));
        nodevec_push(&ctx->hoisted_funcs, fn);

        Node *id = node_new(a, NODE_IDENT, 1);
        id->line = n->line;
        id->col = n->col;
        id->kids[0] = node_str(a, lname);

        Node *ao = node_new(a, NODE_ADDR_OF, 1);
        ao->line = n->line;
        ao->col = n->col;
        ao->kids[0] = id;
        return ao;
    }

    for (uint32_t i = 0; i < n->nkids; i++) {
        if (n->kids[i]) {
            n->kids[i] = hoist_walk(ctx, n->kids[i], in_block);
        }
    }

    return n;
}

typedef struct LblRename {
    const char *orig;
    const char *uniq;
} LblRename;

static const char *lbl_lookup(PmlSpec *spec, const LblRename *stk, uint32_t n, const char *name) {
    for (int32_t i = (int32_t)n - 1; i >= 0; i--) {
        if (match_exact_name(spec, stk[i].orig, name)) return stk[i].uniq;
    }
    return NULL;
}

static bool func_has_dup_labels_rec(PmlSpec *spec, const Node *n, const char **seen, uint32_t *nseen) {
    if (!n || n->kind == NODE_FUNC || n->kind == NODE_LAMBDA) return false;
    if (n->kind == NODE_LABEL && n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
        const char *nm = n->kids[0]->tag;
        for (uint32_t i = 0; i < *nseen; i++) {
            if (match_exact_name(spec, seen[i], nm)) return true;
        }
        if (*nseen < 256) seen[(*nseen)++] = nm;
        return false;
    }
    for (uint32_t i = 0; i < n->nkids; i++) {
        if (n->kids[i] && func_has_dup_labels_rec(spec, n->kids[i], seen, nseen)) return true;
    }
    return false;
}

static void rename_block_labels_rec(PmlSpec *spec, Node *n, LblRename *stk, uint32_t nstk, uint32_t *ctr) {
    if (!n || n->kind == NODE_FUNC || n->kind == NODE_LAMBDA) return;
    if (n->kind == NODE_BLOCK || n->kind == NODE_BLOCK_EXPR) {
        uint32_t saved = nstk;
        Node *stmts = (n->nkids > 0) ? n->kids[0] : NULL;
        if (stmts && stmts->kind == NODE_LIST) {
            for (uint32_t i = 0; i < stmts->nkids; i++) {
                Node *st = stmts->kids[i];
                if (st && st->kind == NODE_LABEL && st->nkids > 0 && st->kids[0] && st->kids[0]->tag) {
                    const char *orig = st->kids[0]->tag;
                    const char *uniq = intern_fmt(&spec->intern, "__lbl_%u_%s", (*ctr)++, orig);
                    if (nstk < 256) {
                        stk[nstk].orig = orig;
                        stk[nstk].uniq = uniq;
                        nstk++;
                    }
                    st->kids[0] = node_str(&spec->arena, uniq);
                }
            }
            for (uint32_t i = 0; i < stmts->nkids; i++) {
                Node *st = stmts->kids[i];
                if (st && st->kind != NODE_LABEL) {
                    rename_block_labels_rec(spec, st, stk, nstk, ctr);
                }
            }
        }
        if (n->kind == NODE_BLOCK_EXPR && n->nkids > 1 && n->kids[1]) {
            rename_block_labels_rec(spec, n->kids[1], stk, nstk, ctr);
        }
        (void)saved;
        return;
    }
    if (n->kind == NODE_GOTO && n->nkids > 0 && n->kids[0] && n->kids[0]->tag) {
        const char *u = lbl_lookup(spec, stk, nstk, n->kids[0]->tag);
        if (u) n->kids[0] = node_str(&spec->arena, u);
        return;
    }
    for (uint32_t i = 0; i < n->nkids; i++) {
        if (n->kids[i]) rename_block_labels_rec(spec, n->kids[i], stk, nstk, ctr);
    }
}

static void disambiguate_func_labels(PmlSpec *spec, Node *fn) {
    if (!fn || fn->kind != NODE_FUNC || fn->nkids < 4 || !fn->kids[3]) return;
    const char *seen[256];
    uint32_t nseen = 0;
    if (!func_has_dup_labels_rec(spec, fn->kids[3], seen, &nseen)) return;
    LblRename stk[256];
    uint32_t ctr = 0;
    rename_block_labels_rec(spec, fn->kids[3], stk, 0, &ctr);
}

bool boot_hoist_nested(PmlSpec *spec, Node **root, FILE *err) {
    (void)err;
    if (!root || !*root || (*root)->kind != NODE_MODULE) return true;
    Node *mod = *root;
    if (mod->nkids == 0 || !mod->kids[0] || mod->kids[0]->kind != NODE_LIST) return true;

    HoistCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.spec = spec;

    /* Find existing max __lambda_N and __static_N_ indices so repeated hoisting never collides */
    Node *decls = mod->kids[0];
    for (uint32_t i = 0; i < decls->nkids; i++) {
        Node *d = decls->kids[i];
        if (d && d->kind == NODE_FUNC && d->nkids > 0 && d->kids[0] && d->kids[0]->tag) {
            hoist_fn_mark(&ctx, d->kids[0]->tag);
        }
        if (d && d->kind == NODE_FUNC && d->nkids > 0 && d->kids[0] && d->kids[0]->tag &&
            strncmp(d->kids[0]->tag, "__lambda_", 9) == 0) {
            uint32_t idx = (uint32_t)strtoul(d->kids[0]->tag + 9, NULL, 10);
            if (idx + 1 > ctx.lambda_counter) ctx.lambda_counter = idx + 1;
        }
        if (d && d->kind == NODE_GLOBAL && d->nkids > 0 && d->kids[0] && d->kids[0]->tag &&
            strncmp(d->kids[0]->tag, "__static_", 9) == 0) {
            uint32_t idx = (uint32_t)strtoul(d->kids[0]->tag + 9, NULL, 10);
            if (idx + 1 > ctx.static_counter) ctx.static_counter = idx + 1;
        }
    }

    for (uint32_t i = 0; i < decls->nkids; i++) {
        if (decls->kids[i]) {
            decls->kids[i] = hoist_walk(&ctx, decls->kids[i], false);
            if (decls->kids[i] && decls->kids[i]->kind == NODE_FUNC) {
                disambiguate_func_labels(spec, decls->kids[i]);
            }
        }
    }
    for (uint32_t i = 0; i < ctx.hoisted_funcs.count; i++) {
        disambiguate_func_labels(spec, ctx.hoisted_funcs.data[i]);
    }

    if (ctx.hoisted_types.count > 0 || ctx.hoisted_globals.count > 0 || ctx.hoisted_funcs.count > 0) {
        uint32_t total = ctx.hoisted_types.count + ctx.hoisted_globals.count +
                         decls->nkids + ctx.hoisted_funcs.count;
        Node *nl = node_new(&spec->arena, NODE_LIST, total);
        nl->line = decls->line;
        nl->col = decls->col;
        uint32_t pos = 0;
        for (uint32_t i = 0; i < ctx.hoisted_types.count; i++) nl->kids[pos++] = ctx.hoisted_types.data[i];
        for (uint32_t i = 0; i < ctx.hoisted_globals.count; i++) nl->kids[pos++] = ctx.hoisted_globals.data[i];
        for (uint32_t i = 0; i < decls->nkids; i++) nl->kids[pos++] = decls->kids[i];
        for (uint32_t i = 0; i < ctx.hoisted_funcs.count; i++) nl->kids[pos++] = ctx.hoisted_funcs.data[i];
        mod->kids[0] = nl;
    }

    free(ctx.hoisted_types.data);
    free(ctx.hoisted_globals.data);
    free(ctx.hoisted_funcs.data);
    return true;
}

/* ========================================================================= */
/* Post-Rewrite Invariant: Zero NODE_SUGAR Remaining                         */
/* ========================================================================= */

static bool check_no_sugar_rec(const Node *n, FILE *err) {
    if (!n) return true;
    if (n->kind == NODE_SUGAR) {
        fprintf(err, "pirboot:%u:%u: error: unrewritten sugar node @%s remained after rewrite pass\n",
                n->line, n->col, n->tag ? n->tag : "?");
        return false;
    }
    for (uint32_t i = 0; i < n->nkids; i++) {
        if (!check_no_sugar_rec(n->kids[i], err)) return false;
    }
    return true;
}

bool boot_verify_no_sugar(const Node *root, FILE *err) {
    return check_no_sugar_rec(root, err);
}
