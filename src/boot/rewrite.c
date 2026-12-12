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

static Node *env_lookup(const EnvBinding *env, uint32_t nenv, const char *name) {
    for (uint32_t i = 0; i < nenv; i++) {
        if (env[i].name == name || strcmp(env[i].name, name) == 0) {
            return env[i].val;
        }
    }
    return NULL;
}

static const char *resolve_gensym(PmlSpec *spec, const char *base,
                                  uint32_t *counter,
                                  const char **gs_keys, const char **gs_vals, uint32_t *n_gs) {
    for (uint32_t i = 0; i < *n_gs; i++) {
        if (gs_keys[i] == base || strcmp(gs_keys[i], base) == 0) {
            return gs_vals[i];
        }
    }
    char buf[128];
    uint32_t id = (*counter)++;
    snprintf(buf, sizeof(buf), "__g%u_%s", id, base);
    const char *fresh = intern_s(&spec->intern, buf);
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
    Node *lhs = env_lookup(me->items, me->count, g->var_name);
    if (!lhs) return false;
    MatchEnv snap = *me;
    bool hit = pat_match(spec, g->cmp_pat, lhs, &snap);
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
    uint32_t gs_counter = 0;
    const uint32_t max_iters = 512;
    for (uint32_t iter = 0; iter < max_iters; iter++) {
        bool changed = false;
        *root = rewrite_structural_node(spec, *root, &gs_counter, &changed);
        if (!changed) return true;
    }
    fprintf(err, "pirboot: structural rewrite did not reach fixed point after %u iterations\n", max_iters);
    return false;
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

static Node *rewrite_typed_node(PmlSpec *spec, SemaCtx *sema, Node *n,
                                uint32_t *gs_counter, bool *changed) {
    if (!n) return NULL;

    /* Maintain lexical scopes for accurate typeof(e) in type-shape guards */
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
        return n;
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
        return n;
    }

    if (n->kind == NODE_BLOCK) {
        sema_push_scope(sema);
        if (n->nkids > 0 && n->kids[0]) {
            n->kids[0] = rewrite_typed_node(spec, sema, n->kids[0], gs_counter, changed);
        }
        sema_pop_scope(sema);
        return n;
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
        return n;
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
        return n;
    }

    if (n->kind == NODE_LET && n->nkids >= 3) {
        if (n->kids[2]) {
            n->kids[2] = rewrite_typed_node(spec, sema, n->kids[2], gs_counter, changed);
        }
        Type *vt = NULL;
        if (n->kids[1] && n->kids[1]->kind != NODE_TY_INFER && n->kids[1]->kind != NODE_NONE) {
            vt = sema_resolve_type_node(sema, n->kids[1]);
        } else if (n->kids[2] && n->kids[2]->kind != NODE_NONE) {
            vt = sema_infer_expr(sema, n->kids[2]);
        }
        if (!vt) vt = sema->ty_i32;
        if (n->kids[0] && n->kids[0]->tag) {
            sema_define(sema, n->kids[0]->tag, SYM_VAR, vt);
        }
        return n;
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

    /* Try matching type-guarded rules (supports chained `when a : T1 and b != p`) */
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

bool boot_rewrite_typed(PmlSpec *spec, SemaCtx *sema, Node **root, FILE *err) {
    if (!has_typed_rules(spec)) return true;
    uint32_t gs_counter = 10000;
    const uint32_t max_iters = 128;
    for (uint32_t iter = 0; iter < max_iters; iter++) {
        bool changed = false;
        *root = rewrite_typed_node(spec, sema, *root, &gs_counter, &changed);
        if (!changed) return true;
        /* Run structural rewrites on any newly created sugar nodes */
        if (!boot_rewrite_structural(spec, root, err)) return false;
    }
    fprintf(err, "pirboot: type-aware rewrite did not reach fixed point after %u iterations\n", max_iters);
    return false;
}

/* ========================================================================= */
/* Hoisting Pass: Non-Capturing Lambdas & Nested Block Declarations          */
/* ========================================================================= */

typedef struct HoistCtx {
    PmlSpec *spec;
    NodeVec hoisted_types;
    NodeVec hoisted_funcs;
    uint32_t lambda_counter;
} HoistCtx;

static Node *hoist_walk(HoistCtx *ctx, Node *n, bool in_block) {
    if (!n) return NULL;
    BootArena *a = &ctx->spec->arena;

    /* First recurse into children */
    if (n->kind == NODE_BLOCK || n->kind == NODE_BLOCK_EXPR) {
        Node *stmts = (n->nkids > 0) ? n->kids[0] : NULL;
        if (stmts && stmts->kind == NODE_LIST) {
            for (uint32_t i = 0; i < stmts->nkids; i++) {
                Node *st = stmts->kids[i];
                if (!st) continue;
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
        return n;
    }

    for (uint32_t i = 0; i < n->nkids; i++) {
        if (n->kids[i]) {
            n->kids[i] = hoist_walk(ctx, n->kids[i], in_block);
        }
    }

    if (n->kind == NODE_LAMBDA) {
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

    return n;
}

bool boot_hoist_nested(PmlSpec *spec, Node **root, FILE *err) {
    (void)err;
    if (!root || !*root || (*root)->kind != NODE_MODULE) return true;
    Node *mod = *root;
    if (mod->nkids == 0 || !mod->kids[0] || mod->kids[0]->kind != NODE_LIST) return true;

    HoistCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.spec = spec;

    /* Find existing max __lambda_N index so repeated hoisting never collides */
    Node *decls = mod->kids[0];
    for (uint32_t i = 0; i < decls->nkids; i++) {
        Node *d = decls->kids[i];
        if (d && d->kind == NODE_FUNC && d->nkids > 0 && d->kids[0] && d->kids[0]->tag &&
            strncmp(d->kids[0]->tag, "__lambda_", 9) == 0) {
            uint32_t idx = (uint32_t)strtoul(d->kids[0]->tag + 9, NULL, 10);
            if (idx + 1 > ctx.lambda_counter) ctx.lambda_counter = idx + 1;
        }
    }

    for (uint32_t i = 0; i < decls->nkids; i++) {
        if (decls->kids[i]) {
            decls->kids[i] = hoist_walk(&ctx, decls->kids[i], false);
        }
    }

    if (ctx.hoisted_types.count > 0 || ctx.hoisted_funcs.count > 0) {
        uint32_t total = ctx.hoisted_types.count + decls->nkids + ctx.hoisted_funcs.count;
        Node *nl = node_new(&spec->arena, NODE_LIST, total);
        nl->line = decls->line;
        nl->col = decls->col;
        uint32_t pos = 0;
        for (uint32_t i = 0; i < ctx.hoisted_types.count; i++) nl->kids[pos++] = ctx.hoisted_types.data[i];
        for (uint32_t i = 0; i < decls->nkids; i++) nl->kids[pos++] = decls->kids[i];
        for (uint32_t i = 0; i < ctx.hoisted_funcs.count; i++) nl->kids[pos++] = ctx.hoisted_funcs.data[i];
        mod->kids[0] = nl;
    }

    free(ctx.hoisted_types.data);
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
