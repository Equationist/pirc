/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * pl1boot contextual recursive-descent parser for Multics PL/I.
 * Zero reserved keywords; supports factored declarations, level structures,
 * like/refer/defined/based, label arrays, multi-entry procedures, and all
 * Multics PL/I control/expression constructs.
 */
#include "pl1boot.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

typedef struct Parser {
    Pl1Compiler     *cc;
    Arena           *a;
    const Token     *toks;
    size_t           len;
    size_t           pos;
} Parser;

static const Token *peek(Parser *p, size_t off) {
    size_t idx = p->pos + off;
    if (idx >= p->len) return &p->toks[p->len - 1];
    return &p->toks[idx];
}

static const Token *cur(Parser *p) { return peek(p, 0); }

static const Token *advance(Parser *p) {
    const Token *t = cur(p);
    if (p->pos + 1 < p->len) p->pos++;
    return t;
}

static bool at(Parser *p, TokKind k) { return cur(p)->kind == k; }

static bool at_kw(Parser *p, const char *kw) {
    return cur(p)->kind == TOK_IDENT && str_ieq(cur(p)->text, kw);
}

static bool match(Parser *p, TokKind k) {
    if (at(p, k)) { advance(p); return true; }
    return false;
}

static bool match_kw(Parser *p, const char *kw) {
    if (at_kw(p, kw)) { advance(p); return true; }
    return false;
}

static void parse_err(Parser *p, const char *msg) {
    const Token *t = cur(p);
    fprintf(stderr, "pl1boot: %s:%d: parse error near '%s': %s\n",
            t->file ? t->file : "<input>", t->line,
            t->text ? t->text : "<eof>", msg);
    p->cc->error_count++;
}

static void skip_to_semi(Parser *p) {
    while (!at(p, TOK_EOF) && !at(p, TOK_SEMI)) advance(p);
    match(p, TOK_SEMI);
}

static void skip_balanced_parens(Parser *p) {
    if (!match(p, TOK_LPAREN)) return;
    int depth = 1;
    while (!at(p, TOK_EOF) && depth > 0) {
        if (at(p, TOK_LPAREN)) depth++;
        else if (at(p, TOK_RPAREN)) depth--;
        advance(p);
    }
}

Type *pl1_new_type(Arena *a, TypeKind k) {
    Type *ty = (Type *)arena_alloc(a, sizeof(Type));
    ty->kind = k;
    return ty;
}

static Expr *new_expr(Parser *p, ExprKind k, int32_t line) {
    Expr *e = (Expr *)arena_alloc(p->a, sizeof(Expr));
    e->kind = k;
    e->line = line;
    return e;
}

static Stmt *new_stmt(Parser *p, StmtKind k, int32_t line) {
    Stmt *s = (Stmt *)arena_alloc(p->a, sizeof(Stmt));
    s->kind = k;
    s->line = line;
    return s;
}

/* Forward declarations */
static Expr *parse_expr(Parser *p);
static Expr *parse_ref(Parser *p);
static Stmt *parse_stmt(Parser *p);
static void  parse_type_attrs(Parser *p, DclNode *dn, bool stop_at_rparen);

/* ========================================================================= */
/* Expressions (Full PL/I Precedence + Replicated Strings + -> / . / ())     */
/* ========================================================================= */

static Expr *parse_postfix(Parser *p, Expr *base) {
    for (;;) {
        if (at(p, TOK_DOT)) {
            int32_t line = cur(p)->line;
            advance(p);
            if (!at(p, TOK_IDENT)) {
                parse_err(p, "expected member name after '.'");
                break;
            }
            Expr *q = new_expr(p, EX_QUAL, line);
            q->lhs = base;
            q->field = advance(p)->text;
            base = q;
        } else if (at(p, TOK_ARROW)) {
            int32_t line = cur(p)->line;
            advance(p);
            if (!at(p, TOK_IDENT)) {
                parse_err(p, "expected identifier after '->'");
                break;
            }
            Expr *rhs = new_expr(p, EX_IDENT, cur(p)->line);
            rhs->sval = advance(p)->text;
            Expr *pq = new_expr(p, EX_PTR_QUAL, line);
            pq->lhs = base;
            pq->rhs = rhs;
            base = pq;
        } else if (at(p, TOK_LPAREN)) {
            int32_t line = cur(p)->line;
            advance(p);
            Expr *call = new_expr(p, EX_CALL, line);
            call->lhs = base;
            Expr *tmp_args[256];
            int32_t na = 0;
            if (!at(p, TOK_RPAREN)) {
                do {
                    Expr *arg;
                    if (at(p, TOK_STAR) && (peek(p, 1)->kind == TOK_COMMA || peek(p, 1)->kind == TOK_RPAREN)) {
                        arg = new_expr(p, EX_STAR, cur(p)->line);
                        advance(p);
                    } else {
                        arg = parse_expr(p);
                    }
                    if (na < 256) tmp_args[na++] = arg;
                } while (match(p, TOK_COMMA));
            }
            if (!match(p, TOK_RPAREN)) parse_err(p, "expected ')' after arguments");
            if (na > 0) {
                call->args = (Expr **)arena_alloc(p->a, (size_t)na * sizeof(Expr *));
                memcpy(call->args, tmp_args, (size_t)na * sizeof(Expr *));
                call->nargs = na;
            }
            base = call;
        } else {
            break;
        }
    }
    return base;
}

/* Replicated string/bit literal: (N)"abc" or (N)"0"b */
static bool is_replicated_string_ahead(Parser *p) {
    if (!at(p, TOK_LPAREN)) return false;
    size_t i = 1;
    int depth = 1;
    while (p->pos + i < p->len && depth > 0) {
        TokKind k = peek(p, i)->kind;
        if (k == TOK_LPAREN) depth++;
        else if (k == TOK_RPAREN) depth--;
        i++;
    }
    if (depth != 0) return false;
    TokKind after = peek(p, i)->kind;
    return after == TOK_STR || after == TOK_BIT;
}

static Expr *parse_primary(Parser *p) {
    const Token *t = cur(p);
    if (t->kind == TOK_INT) {
        advance(p);
        Expr *e = new_expr(p, EX_INT, t->line);
        e->ival = t->ival;
        return e;
    }
    if (t->kind == TOK_FLOAT) {
        advance(p);
        Expr *e = new_expr(p, EX_FLOAT, t->line);
        e->fval = t->fval;
        return e;
    }
    if (t->kind == TOK_STR) {
        advance(p);
        Expr *e = new_expr(p, EX_STR, t->line);
        e->sval = t->text;
        e->slen = t->len;
        return e;
    }
    if (t->kind == TOK_BIT) {
        advance(p);
        Expr *e = new_expr(p, EX_BIT, t->line);
        e->sval = t->text;
        e->slen = t->len;
        return e;
    }
    if (t->kind == TOK_IDENT) {
        advance(p);
        Expr *e = new_expr(p, EX_IDENT, t->line);
        e->sval = t->text;
        e->slen = t->len;
        return parse_postfix(p, e);
    }
    if (t->kind == TOK_LPAREN) {
        if (is_replicated_string_ahead(p)) {
            int32_t line = t->line;
            advance(p); /* '(' */
            Expr *rep_e = parse_expr(p);
            match(p, TOK_RPAREN);
            const Token *lit = advance(p);
            int64_t rep = (rep_e->kind == EX_INT) ? rep_e->ival : 1;
            if (rep < 0) rep = 0;
            size_t total = (size_t)rep * lit->len;
            char *buf = (char *)arena_alloc(p->a, total + 1);
            for (int64_t k = 0; k < rep; k++) {
                if (lit->len > 0) memcpy(buf + (size_t)k * lit->len, lit->text, lit->len);
            }
            buf[total] = '\0';
            Expr *e = new_expr(p, lit->kind == TOK_BIT ? EX_BIT : EX_STR, line);
            e->sval = buf;
            e->slen = total;
            return e;
        }
        int32_t line = t->line;
        advance(p);
        Expr *inner = parse_expr(p);
        if (!match(p, TOK_RPAREN)) parse_err(p, "expected ')'");
        Expr *par = new_expr(p, EX_PAREN, line);
        par->lhs = inner;
        return parse_postfix(p, par);
    }
    if (t->kind == TOK_STAR) {
        advance(p);
        return new_expr(p, EX_STAR, t->line);
    }
    parse_err(p, "expected expression");
    if (!at(p, TOK_EOF) && !at(p, TOK_SEMI) && !at(p, TOK_RPAREN)) advance(p);
    return new_expr(p, EX_INT, t->line);
}

static Expr *parse_unary_pow(Parser *p) {
    const Token *t = cur(p);
    if (t->kind == TOK_PLUS || t->kind == TOK_MINUS || t->kind == TOK_NOT) {
        advance(p);
        Expr *u = new_expr(p, EX_UNOP, t->line);
        u->uop = (t->kind == TOK_PLUS) ? UOP_POS : (t->kind == TOK_MINUS ? UOP_NEG : UOP_NOT);
        u->lhs = parse_unary_pow(p);
        return u;
    }
    Expr *lhs = parse_primary(p);
    if (at(p, TOK_POW)) {
        int32_t line = cur(p)->line;
        advance(p);
        Expr *b = new_expr(p, EX_BINOP, line);
        b->bop = BOP_POW;
        b->lhs = lhs;
        b->rhs = parse_unary_pow(p);
        return b;
    }
    return lhs;
}

static Expr *parse_mul(Parser *p) {
    Expr *lhs = parse_unary_pow(p);
    while (at(p, TOK_STAR) || at(p, TOK_SLASH)) {
        const Token *t = advance(p);
        Expr *b = new_expr(p, EX_BINOP, t->line);
        b->bop = (t->kind == TOK_STAR) ? BOP_MUL : BOP_DIV;
        b->lhs = lhs;
        b->rhs = parse_unary_pow(p);
        lhs = b;
    }
    return lhs;
}

static Expr *parse_add(Parser *p) {
    Expr *lhs = parse_mul(p);
    while (at(p, TOK_PLUS) || at(p, TOK_MINUS)) {
        const Token *t = advance(p);
        Expr *b = new_expr(p, EX_BINOP, t->line);
        b->bop = (t->kind == TOK_PLUS) ? BOP_ADD : BOP_SUB;
        b->lhs = lhs;
        b->rhs = parse_mul(p);
        lhs = b;
    }
    return lhs;
}

static Expr *parse_concat(Parser *p) {
    Expr *lhs = parse_add(p);
    while (at(p, TOK_CONCAT)) {
        const Token *t = advance(p);
        Expr *b = new_expr(p, EX_BINOP, t->line);
        b->bop = BOP_CONCAT;
        b->lhs = lhs;
        b->rhs = parse_add(p);
        lhs = b;
    }
    return lhs;
}

static Expr *parse_cmp(Parser *p) {
    Expr *lhs = parse_concat(p);
    while (at(p, TOK_EQ) || at(p, TOK_NE) || at(p, TOK_LT) ||
           at(p, TOK_LE) || at(p, TOK_GT) || at(p, TOK_GE)) {
        const Token *t = advance(p);
        Expr *b = new_expr(p, EX_BINOP, t->line);
        if (t->kind == TOK_EQ) b->bop = BOP_EQ;
        else if (t->kind == TOK_NE) b->bop = BOP_NE;
        else if (t->kind == TOK_LT) b->bop = BOP_LT;
        else if (t->kind == TOK_LE) b->bop = BOP_LE;
        else if (t->kind == TOK_GT) b->bop = BOP_GT;
        else b->bop = BOP_GE;
        b->lhs = lhs;
        b->rhs = parse_concat(p);
        lhs = b;
    }
    return lhs;
}

static Expr *parse_and(Parser *p) {
    Expr *lhs = parse_cmp(p);
    while (at(p, TOK_AND)) {
        const Token *t = advance(p);
        Expr *b = new_expr(p, EX_BINOP, t->line);
        b->bop = BOP_AND;
        b->lhs = lhs;
        b->rhs = parse_cmp(p);
        lhs = b;
    }
    return lhs;
}

static Expr *parse_expr(Parser *p) {
    Expr *lhs = parse_and(p);
    while (at(p, TOK_OR)) {
        const Token *t = advance(p);
        Expr *b = new_expr(p, EX_BINOP, t->line);
        b->bop = BOP_OR;
        b->lhs = lhs;
        b->rhs = parse_and(p);
        lhs = b;
    }
    return lhs;
}

static Expr *parse_ref(Parser *p) {
    if (!at(p, TOK_IDENT)) {
        parse_err(p, "expected identifier in reference");
        return new_expr(p, EX_IDENT, cur(p)->line);
    }
    const Token *t = advance(p);
    Expr *e = new_expr(p, EX_IDENT, t->line);
    e->sval = t->text;
    e->slen = t->len;
    return parse_postfix(p, e);
}

/* ========================================================================= */
/* Declarations (Factored DCL, Levels, Dimensions, Attributes, Initial)      */
/* ========================================================================= */

static DimSpec *parse_dim_list(Parser *p, int32_t *out_ndims, bool *out_refer, Expr **out_refer_expr) {
    DimSpec tmp[16];
    int32_t nd = 0;
    match(p, TOK_LPAREN);
    do {
        DimSpec ds;
        memset(&ds, 0, sizeof(ds));
        if (at(p, TOK_STAR)) {
            advance(p);
            ds.is_star = true;
            ds.c_lo = 1;
        } else {
            Expr *e1 = parse_expr(p);
            if (match(p, TOK_COLON)) {
                ds.lo = e1;
                if (at(p, TOK_STAR)) {
                    advance(p);
                    ds.is_star = true;
                } else {
                    ds.hi = parse_expr(p);
                }
            } else {
                ds.lo = NULL;
                ds.hi = e1;
                ds.c_lo = 1;
            }
            if (match_kw(p, "refer")) {
                match(p, TOK_LPAREN);
                Expr *rf = parse_ref(p);
                match(p, TOK_RPAREN);
                if (out_refer) *out_refer = true;
                if (out_refer_expr) *out_refer_expr = rf;
            }
        }
        if (nd < 16) tmp[nd++] = ds;
    } while (match(p, TOK_COMMA));
    match(p, TOK_RPAREN);
    *out_ndims = nd;
    if (nd == 0) return NULL;
    DimSpec *arr = (DimSpec *)arena_alloc(p->a, (size_t)nd * sizeof(DimSpec));
    memcpy(arr, tmp, (size_t)nd * sizeof(DimSpec));
    return arr;
}

static InitItem *parse_init_list(Parser *p, int32_t *out_n) {
    InitItem *items = NULL;
    int32_t cap = 0, n = 0;
    if (!match(p, TOK_LPAREN)) {
        *out_n = 0;
        return NULL;
    }
    if (!at(p, TOK_RPAREN)) {
        do {
            InitItem it;
            memset(&it, 0, sizeof(it));
            it.rep = 1;
            /* Check for replication factor: (expr) item */
            if (at(p, TOK_LPAREN)) {
                /* Look ahead past matching ')' to see if followed by ',' or ')' (parenthesized expr)
                   or by another token (replication factor: (8) 0 or (8)(1)"   0" or (4)(1, 2)) */
                size_t save = p->pos;
                skip_balanced_parens(p);
                TokKind after = cur(p)->kind;
                p->pos = save;
                if (after != TOK_COMMA && after != TOK_RPAREN &&
                    after != TOK_STAR && after != TOK_SLASH &&
                    after != TOK_CONCAT && after != TOK_AND && after != TOK_OR) {
                    advance(p); /* '(' */
                    Expr *re = parse_expr(p);
                    match(p, TOK_RPAREN);
                    it.rep_expr = re;
                    if (re->kind == EX_INT) it.rep = re->ival;
                    else it.rep = -1;
                    if (at(p, TOK_LPAREN) && !is_replicated_string_ahead(p)) {
                        /* Nested replicated init list: (8) ((1) "0") or (4) (0, 1) */
                        size_t s2 = p->pos;
                        skip_balanced_parens(p);
                        TokKind a2 = cur(p)->kind;
                        p->pos = s2;
                        if (a2 == TOK_COMMA || a2 == TOK_RPAREN) {
                            it.sub = parse_init_list(p, &it.nsub);
                        } else {
                            /* Double replication: (8) (1) "         0" */
                            advance(p);
                            Expr *re2 = parse_expr(p);
                            match(p, TOK_RPAREN);
                            int64_t r2 = (re2->kind == EX_INT) ? re2->ival : 1;
                            if (it.rep >= 0) it.rep *= r2;
                            it.val = parse_expr(p);
                        }
                    } else {
                        it.val = parse_expr(p);
                    }
                } else {
                    it.val = parse_expr(p);
                }
            } else if (at(p, TOK_STAR) && (peek(p, 1)->kind == TOK_COMMA || peek(p, 1)->kind == TOK_RPAREN)) {
                advance(p);
                it.val = new_expr(p, EX_STAR, cur(p)->line);
            } else {
                it.val = parse_expr(p);
            }
            if (n >= cap) {
                int32_t nc = cap ? cap * 2 : 16;
                InitItem *ni = (InitItem *)arena_alloc(p->a, (size_t)nc * sizeof(InitItem));
                if (n > 0) memcpy(ni, items, (size_t)n * sizeof(InitItem));
                items = ni;
                cap = nc;
            }
            items[n++] = it;
        } while (match(p, TOK_COMMA));
    }
    match(p, TOK_RPAREN);
    *out_n = n;
    return items;
}

static Type *parse_descriptor_type(Parser *p) {
    DclNode tmp;
    memset(&tmp, 0, sizeof(tmp));
    tmp.ty = pl1_new_type(p->a, TY_UNKNOWN);
    /* Optional leading level number (e.g. `1 structure unaligned, 2 bit(8), ...`) */
    int64_t lvl = 0;
    if (at(p, TOK_INT)) {
        lvl = cur(p)->ival;
        advance(p);
    }
    if (at(p, TOK_LPAREN)) {
        tmp.ty->dims = parse_dim_list(p, &tmp.ty->ndims, NULL, NULL);
    }
    parse_type_attrs(p, &tmp, true);
    if (tmp.is_like) {
        tmp.ty->like_target = tmp.like_target;
    }
    if (lvl == 1) {
        tmp.ty->kind = TY_STRUCT;
        while (at(p, TOK_COMMA) && peek(p, 1)->kind == TOK_INT && peek(p, 1)->ival > 1) {
            advance(p); /* ',' */
            advance(p); /* subfield level > 1 */
            DclNode sub;
            memset(&sub, 0, sizeof(sub));
            sub.ty = pl1_new_type(p->a, TY_UNKNOWN);
            if (at(p, TOK_LPAREN)) {
                sub.ty->dims = parse_dim_list(p, &sub.ty->ndims, NULL, NULL);
            }
            parse_type_attrs(p, &sub, true);
        }
    }
    return tmp.ty;
}

static void parse_type_attrs(Parser *p, DclNode *dn, bool stop_at_rparen) {
    Type *ty = dn->ty;
    bool has_fixed = false, has_float = false, has_bin = false, has_dec = false;
    bool saw_prec = false;
    int32_t prec = 0, scale = 0;

    while (!at(p, TOK_EOF) && !at(p, TOK_SEMI) && !at(p, TOK_COMMA)) {
        if (stop_at_rparen && at(p, TOK_RPAREN)) break;
        if (!at(p, TOK_IDENT)) {
            if (at(p, TOK_LPAREN) && !stop_at_rparen) {
                /* Leading/stray dimensions */
                bool ref_flag = false;
                Expr *ref_ex = NULL;
                int32_t nd = 0;
                DimSpec *ds = parse_dim_list(p, &nd, &ref_flag, &ref_ex);
                if (ty->ndims == 0) {
                    ty->dims = ds;
                    ty->ndims = nd;
                }
                if (ref_flag) { ty->has_refer = true; ty->refer_expr = ref_ex; }
                continue;
            }
            break;
        }

        const char *kw = cur(p)->text;
        if (str_ieq(kw, "fixed")) {
            advance(p);
            has_fixed = true;
        } else if (str_ieq(kw, "float")) {
            advance(p);
            has_float = true;
        } else if (str_ieq(kw, "binary") || str_ieq(kw, "bin")) {
            advance(p);
            has_bin = true;
        } else if (str_ieq(kw, "decimal") || str_ieq(kw, "dec")) {
            advance(p);
            has_dec = true;
        } else if (str_ieq(kw, "real") || str_ieq(kw, "complex") || str_ieq(kw, "cplx") ||
                   str_ieq(kw, "signed") || str_ieq(kw, "nonvarying") || str_ieq(kw, "nonvar") ||
                   str_ieq(kw, "connected") || str_ieq(kw, "conn") ||
                   str_ieq(kw, "reducible") || str_ieq(kw, "red") ||
                   str_ieq(kw, "irreducible") || str_ieq(kw, "irred") ||
                   str_ieq(kw, "local") || str_ieq(kw, "structure") ||
                   str_ieq(kw, "stream") || str_ieq(kw, "record") ||
                   str_ieq(kw, "input") || str_ieq(kw, "output") ||
                   str_ieq(kw, "update") || str_ieq(kw, "print") ||
                   str_ieq(kw, "sequential") || str_ieq(kw, "direct") ||
                   str_ieq(kw, "keyed") || str_ieq(kw, "transient")) {
            advance(p);
            continue;
        } else if (str_ieq(kw, "unsigned") || str_ieq(kw, "uns")) {
            advance(p);
            ty->is_unsigned = true;
        } else if (str_ieq(kw, "precision") || str_ieq(kw, "prec")) {
            advance(p);
        } else if (str_ieq(kw, "bit")) {
            advance(p);
            ty->kind = TY_BIT;
            ty->c_len = 1;
            if (match(p, TOK_LPAREN)) {
                if (at(p, TOK_STAR)) {
                    advance(p);
                    ty->is_star_len = true;
                } else {
                    ty->len_expr = parse_expr(p);
                    if (ty->len_expr->kind == EX_INT) ty->c_len = ty->len_expr->ival;
                    if (match_kw(p, "refer")) {
                        match(p, TOK_LPAREN);
                        ty->refer_expr = parse_ref(p);
                        ty->has_refer = true;
                        match(p, TOK_RPAREN);
                    }
                }
                match(p, TOK_RPAREN);
            }
            continue;
        } else if (str_ieq(kw, "character") || str_ieq(kw, "char")) {
            advance(p);
            ty->kind = TY_CHAR;
            ty->c_len = 1;
            if (match(p, TOK_LPAREN)) {
                if (at(p, TOK_STAR)) {
                    advance(p);
                    ty->is_star_len = true;
                } else {
                    ty->len_expr = parse_expr(p);
                    if (ty->len_expr->kind == EX_INT) ty->c_len = ty->len_expr->ival;
                    if (match_kw(p, "refer")) {
                        match(p, TOK_LPAREN);
                        ty->refer_expr = parse_ref(p);
                        ty->has_refer = true;
                        match(p, TOK_RPAREN);
                    }
                }
                match(p, TOK_RPAREN);
            }
            continue;
        } else if (str_ieq(kw, "varying") || str_ieq(kw, "var")) {
            advance(p);
            ty->is_varying = true;
            continue;
        } else if (str_ieq(kw, "pointer") || str_ieq(kw, "ptr")) {
            advance(p);
            ty->kind = TY_PTR;
            continue;
        } else if (str_ieq(kw, "offset")) {
            advance(p);
            ty->kind = TY_OFFSET;
            if (at(p, TOK_LPAREN)) skip_balanced_parens(p);
            continue;
        } else if (str_ieq(kw, "area")) {
            advance(p);
            ty->kind = TY_AREA;
            if (at(p, TOK_LPAREN)) skip_balanced_parens(p);
            continue;
        } else if (str_ieq(kw, "label")) {
            advance(p);
            ty->kind = TY_LABEL;
            dn->is_label_attr = true;
            if (at(p, TOK_LPAREN)) skip_balanced_parens(p);
            continue;
        } else if (str_ieq(kw, "entry")) {
            advance(p);
            ty->kind = TY_ENTRY;
            dn->is_entry_attr = true;
            if (match(p, TOK_LPAREN)) {
                Type *ptys[64];
                int32_t np = 0;
                if (!at(p, TOK_RPAREN)) {
                    do {
                        Type *pt = parse_descriptor_type(p);
                        if (np < 64) ptys[np++] = pt;
                    } while (match(p, TOK_COMMA));
                }
                match(p, TOK_RPAREN);
                if (np > 0) {
                    dn->param_tys = (Type **)arena_alloc(p->a, (size_t)np * sizeof(Type *));
                    memcpy(dn->param_tys, ptys, (size_t)np * sizeof(Type *));
                    dn->nparam_tys = np;
                }
            }
            continue;
        } else if (str_ieq(kw, "returns")) {
            advance(p);
            dn->has_returns = true;
            if (match(p, TOK_LPAREN)) {
                dn->ret_ty = parse_descriptor_type(p);
                match(p, TOK_RPAREN);
            }
            continue;
        } else if (str_ieq(kw, "file")) {
            advance(p);
            ty->kind = TY_FILE;
            continue;
        } else if (str_ieq(kw, "format")) {
            advance(p);
            ty->kind = TY_FORMAT;
            continue;
        } else if (str_ieq(kw, "condition") || str_ieq(kw, "cond")) {
            advance(p);
            ty->kind = TY_CONDITION;
            continue;
        } else if (str_ieq(kw, "picture") || str_ieq(kw, "pic")) {
            advance(p);
            ty->kind = TY_PICTURE;
            if (at(p, TOK_STR)) {
                const Token *st = advance(p);
                /* Compute approximate display length of picture string */
                int64_t plen = 0;
                for (size_t i = 0; i < st->len; i++) {
                    if (st->text[i] == '(') {
                        size_t j = i + 1;
                        int64_t r = 0;
                        while (j < st->len && isdigit((unsigned char)st->text[j])) {
                            r = r * 10 + (st->text[j] - '0');
                            j++;
                        }
                        if (j < st->len && st->text[j] == ')' && j + 1 < st->len) {
                            plen += r;
                            i = j + 1;
                            continue;
                        }
                    }
                    if (st->text[i] != 'v' && st->text[i] != 'V') plen++;
                }
                ty->c_len = plen > 0 ? plen : 1;
            }
            continue;
        } else if (str_ieq(kw, "aligned")) {
            advance(p);
            ty->is_aligned = true;
            continue;
        } else if (str_ieq(kw, "unaligned") || str_ieq(kw, "unal")) {
            advance(p);
            ty->is_unaligned = true;
            continue;
        } else if (str_ieq(kw, "automatic") || str_ieq(kw, "auto")) {
            advance(p);
            dn->is_auto = true;
            continue;
        } else if (str_ieq(kw, "static")) {
            advance(p);
            dn->is_static = true;
            continue;
        } else if (str_ieq(kw, "internal") || str_ieq(kw, "int")) {
            advance(p);
            dn->is_internal = true;
            continue;
        } else if (str_ieq(kw, "external") || str_ieq(kw, "ext")) {
            advance(p);
            dn->is_external = true;
            continue;
        } else if (str_ieq(kw, "based")) {
            advance(p);
            dn->is_based = true;
            if (match(p, TOK_LPAREN)) {
                dn->based_ptr = parse_expr(p);
                match(p, TOK_RPAREN);
            }
            continue;
        } else if (str_ieq(kw, "defined") || str_ieq(kw, "def")) {
            advance(p);
            dn->is_defined = true;
            if (match(p, TOK_LPAREN)) {
                dn->defined_ref = parse_ref(p);
                match(p, TOK_RPAREN);
            } else if (at(p, TOK_IDENT)) {
                dn->defined_ref = parse_ref(p);
            }
            continue;
        } else if (str_ieq(kw, "position") || str_ieq(kw, "pos")) {
            advance(p);
            if (match(p, TOK_LPAREN)) {
                dn->pos_expr = parse_expr(p);
                match(p, TOK_RPAREN);
            }
            continue;
        } else if (str_ieq(kw, "controlled") || str_ieq(kw, "ctl") || str_ieq(kw, "parameter") || str_ieq(kw, "parm")) {
            advance(p);
            continue;
        } else if (str_ieq(kw, "builtin")) {
            advance(p);
            dn->is_builtin = true;
            continue;
        } else if (str_ieq(kw, "variable")) {
            advance(p);
            dn->is_variable = true;
            continue;
        } else if (str_ieq(kw, "options")) {
            advance(p);
            if (match(p, TOK_LPAREN)) {
                while (!at(p, TOK_EOF) && !at(p, TOK_RPAREN)) {
                    if (at_kw(p, "constant")) dn->is_constant = true;
                    else if (at_kw(p, "variable")) dn->is_options_var = true;
                    else if (at_kw(p, "main")) dn->is_options_main = true;
                    advance(p);
                    match(p, TOK_COMMA);
                }
                match(p, TOK_RPAREN);
            }
            continue;
        } else if (str_ieq(kw, "environment") || str_ieq(kw, "env")) {
            advance(p);
            if (at(p, TOK_LPAREN)) skip_balanced_parens(p);
            continue;
        } else if (str_ieq(kw, "dimension") || str_ieq(kw, "dim")) {
            advance(p);
            if (at(p, TOK_LPAREN)) {
                bool rf = false;
                Expr *rfe = NULL;
                int32_t nd = 0;
                DimSpec *ds = parse_dim_list(p, &nd, &rf, &rfe);
                ty->dims = ds;
                ty->ndims = nd;
                if (rf) { ty->has_refer = true; ty->refer_expr = rfe; }
            }
            continue;
        } else if (str_ieq(kw, "like")) {
            advance(p);
            dn->is_like = true;
            /* Collect dotted name e.g. a.b.c */
            char buf[256];
            size_t bl = 0;
            if (at(p, TOK_IDENT)) {
                const Token *id = advance(p);
                size_t l = id->len < 250 ? id->len : 250;
                memcpy(buf, id->text, l);
                bl = l;
                while (match(p, TOK_DOT) && at(p, TOK_IDENT)) {
                    if (bl + 1 < 255) buf[bl++] = '.';
                    const Token *id2 = advance(p);
                    size_t l2 = id2->len;
                    if (bl + l2 >= 255) l2 = 254 - bl;
                    memcpy(buf + bl, id2->text, l2);
                    bl += l2;
                }
            }
            buf[bl] = '\0';
            dn->like_target = arena_strdup(p->a, buf, bl);
            continue;
        } else if (str_ieq(kw, "initial") || str_ieq(kw, "init")) {
            advance(p);
            if (at(p, TOK_LPAREN)) {
                dn->inits = parse_init_list(p, &dn->ninits);
            }
            continue;
        } else if (str_ieq(kw, "generic")) {
            advance(p);
            if (at(p, TOK_LPAREN)) skip_balanced_parens(p);
            continue;
        } else {
            break;
        }

        /* Optional precision (p[, q]) immediately following fixed/float/bin/dec/unsigned */
        if (at(p, TOK_LPAREN)) {
            advance(p);
            Expr *pe = parse_expr(p);
            saw_prec = true;
            if (pe->kind == EX_INT) prec = (int32_t)pe->ival;
            if (match(p, TOK_COMMA)) {
                Expr *se = parse_expr(p);
                if (se->kind == EX_INT) scale = (int32_t)se->ival;
                else if (se->kind == EX_UNOP && se->uop == UOP_NEG && se->lhs->kind == EX_INT)
                    scale = -(int32_t)se->lhs->ival;
                else if (se->kind == EX_UNOP && se->uop == UOP_POS && se->lhs->kind == EX_INT)
                    scale = (int32_t)se->lhs->ival;
            }
            match(p, TOK_RPAREN);
        }
    }

    if (has_fixed || has_float || has_bin || has_dec) {
        if (has_float) {
            ty->kind = has_dec ? TY_FLOAT_DEC : TY_FLOAT_BIN;
            ty->prec = saw_prec ? prec : (has_dec ? 10 : 27);
        } else {
            /* In Multics PL/I, `fixed` alone or `fixed(17)` defaults to `fixed bin`! */
            ty->kind = has_dec ? TY_FIXED_DEC : TY_FIXED_BIN;
            ty->prec = saw_prec ? prec : (has_dec ? 7 : 17);
            ty->scale = scale;
        }
    }
}

static void merge_dcl_attrs(Parser *p, DclNode *dst, const DclNode *src) {
    if (src->ty->kind != TY_UNKNOWN && dst->ty->kind == TY_UNKNOWN) {
        int32_t saved_nd = dst->ty->ndims;
        DimSpec *saved_dims = dst->ty->dims;
        bool saved_al = dst->ty->is_aligned;
        bool saved_un = dst->ty->is_unaligned;
        bool saved_var = dst->ty->is_varying;
        *dst->ty = *src->ty;
        if (saved_nd > 0) {
            dst->ty->ndims = saved_nd;
            dst->ty->dims = saved_dims;
        }
        if (saved_al) dst->ty->is_aligned = true;
        if (saved_un) dst->ty->is_unaligned = true;
        if (saved_var) dst->ty->is_varying = true;
    } else {
        if (src->ty->is_aligned && !dst->ty->is_unaligned) dst->ty->is_aligned = true;
        if (src->ty->is_unaligned && !dst->ty->is_aligned) dst->ty->is_unaligned = true;
        if (src->ty->is_varying) dst->ty->is_varying = true;
        if (src->ty->is_unsigned) dst->ty->is_unsigned = true;
        if (src->ty->ndims > 0 && dst->ty->ndims == 0) {
            dst->ty->ndims = src->ty->ndims;
            dst->ty->dims = src->ty->dims;
        }
        if (src->ty->prec > 0 && dst->ty->prec == 0) {
            dst->ty->prec = src->ty->prec;
            dst->ty->scale = src->ty->scale;
        }
    }
    if (src->is_external) dst->is_external = true;
    if (src->is_internal) dst->is_internal = true;
    if (src->is_static) dst->is_static = true;
    if (src->is_auto) dst->is_auto = true;
    if (src->is_based) {
        dst->is_based = true;
        if (!dst->based_ptr) dst->based_ptr = src->based_ptr;
    }
    if (src->is_defined) {
        dst->is_defined = true;
        if (!dst->defined_ref) dst->defined_ref = src->defined_ref;
    }
    if (src->is_builtin) dst->is_builtin = true;
    if (src->is_constant) dst->is_constant = true;
    if (src->is_variable) dst->is_variable = true;
    if (src->is_options_var) dst->is_options_var = true;
    if (src->is_options_main) dst->is_options_main = true;
    if (src->is_entry_attr) {
        dst->is_entry_attr = true;
        if (!dst->param_tys && src->param_tys) {
            dst->param_tys = src->param_tys;
            dst->nparam_tys = src->nparam_tys;
        }
    }
    if (src->is_label_attr) dst->is_label_attr = true;
    if (src->has_returns && !dst->has_returns) {
        dst->has_returns = true;
        dst->ret_ty = src->ret_ty;
    }
    if (src->is_like && !dst->is_like) {
        dst->is_like = true;
        dst->like_target = src->like_target;
    }
    if (src->ninits > 0 && dst->ninits == 0) {
        dst->inits = src->inits;
        dst->ninits = src->ninits;
    }
    (void)p;
}

typedef struct DclVec {
    DclNode *data;
    int32_t  len;
    int32_t  cap;
} DclVec;

static void dclvec_push(Arena *a, DclVec *v, DclNode dn) {
    if (v->len >= v->cap) {
        int32_t nc = v->cap ? v->cap * 2 : 32;
        DclNode *nd = (DclNode *)arena_alloc(a, (size_t)nc * sizeof(DclNode));
        if (v->len > 0) memcpy(nd, v->data, (size_t)v->len * sizeof(DclNode));
        v->data = nd;
        v->cap = nc;
    }
    v->data[v->len++] = dn;
}

static void parse_dcl_item(Parser *p, int32_t inherited_level, DclVec *out) {
    int32_t level = inherited_level;
    if (at(p, TOK_INT)) {
        level = (int32_t)advance(p)->ival;
    }
    if (match(p, TOK_LPAREN)) {
        int32_t start_idx = out->len;
        do {
            parse_dcl_item(p, level, out);
        } while (match(p, TOK_COMMA));
        match(p, TOK_RPAREN);

        DclNode shared;
        memset(&shared, 0, sizeof(shared));
        shared.ty = pl1_new_type(p->a, TY_UNKNOWN);
        if (at(p, TOK_LPAREN)) {
            bool rf = false;
            Expr *rfe = NULL;
            shared.ty->dims = parse_dim_list(p, &shared.ty->ndims, &rf, &rfe);
            if (rf) { shared.ty->has_refer = true; shared.ty->refer_expr = rfe; }
        }
        parse_type_attrs(p, &shared, true);
        for (int32_t i = start_idx; i < out->len; i++) {
            /* Deep-copy Type per item so later sema mutation doesn't alias */
            Type *cp = pl1_new_type(p->a, out->data[i].ty->kind);
            *cp = *out->data[i].ty;
            out->data[i].ty = cp;
            merge_dcl_attrs(p, &out->data[i], &shared);
        }
        return;
    }

    DclNode dn;
    memset(&dn, 0, sizeof(dn));
    dn.level = level;
    dn.line = cur(p)->line;
    dn.ty = pl1_new_type(p->a, TY_UNKNOWN);
    if (at(p, TOK_IDENT)) {
        dn.name = advance(p)->text;
    } else {
        parse_err(p, "expected identifier in declaration");
        return;
    }
    /* Optional leading dimension list right after identifier */
    if (at(p, TOK_LPAREN)) {
        bool rf = false;
        Expr *rfe = NULL;
        dn.ty->dims = parse_dim_list(p, &dn.ty->ndims, &rf, &rfe);
        if (rf) { dn.ty->has_refer = true; dn.ty->refer_expr = rfe; }
    }
    parse_type_attrs(p, &dn, true);
    dclvec_push(p->a, out, dn);
}

static Stmt *parse_dcl_stmt(Parser *p, int32_t line) {
    advance(p); /* dcl / declare */
    DclVec vec;
    memset(&vec, 0, sizeof(vec));
    do {
        parse_dcl_item(p, 0, &vec);
    } while (match(p, TOK_COMMA));
    if (!match(p, TOK_SEMI)) {
        parse_err(p, "expected ';' after declare statement");
        skip_to_semi(p);
    }
    Stmt *s = new_stmt(p, ST_DCL, line);
    s->dcls = vec.data;
    s->ndcls = vec.len;
    return s;
}

/* ========================================================================= */
/* Statement Disambiguation & Parsing                                        */
/* ========================================================================= */

/* Scan forward at paren depth 0 up to ';' looking for `=` or `then` */
static bool has_top_level_eq(Parser *p, bool stop_at_then) {
    size_t i = 0;
    int depth = 0;
    while (p->pos + i < p->len) {
        const Token *t = peek(p, i);
        if (t->kind == TOK_EOF || t->kind == TOK_SEMI) return false;
        if (t->kind == TOK_LPAREN) depth++;
        else if (t->kind == TOK_RPAREN) { if (depth > 0) depth--; }
        else if (depth == 0) {
            if (stop_at_then && t->kind == TOK_IDENT && str_ieq(t->text, "then")) return false;
            if (t->kind == TOK_EQ) return true;
        }
        i++;
    }
    return false;
}

static bool has_top_level_kw(Parser *p, const char *kw) {
    size_t i = 0;
    int depth = 0;
    while (p->pos + i < p->len) {
        const Token *t = peek(p, i);
        if (t->kind == TOK_EOF || t->kind == TOK_SEMI) return false;
        if (t->kind == TOK_LPAREN) depth++;
        else if (t->kind == TOK_RPAREN) { if (depth > 0) depth--; }
        else if (depth == 0 && t->kind == TOK_IDENT && str_ieq(t->text, kw)) return true;
        i++;
    }
    return false;
}

static bool starts_with_assign_target(Parser *p) {
    /* True if cur() is immediately followed by `=`, `,` (with `=` later), `.` or `->` or `(` leading to `=` */
    const Token *t1 = peek(p, 1);
    if (t1->kind == TOK_EQ || t1->kind == TOK_DOT || t1->kind == TOK_ARROW) return true;
    if (t1->kind == TOK_COMMA && has_top_level_eq(p, false)) return true;
    if (t1->kind == TOK_LPAREN) {
        size_t save = p->pos;
        advance(p);
        skip_balanced_parens(p);
        TokKind after = cur(p)->kind;
        bool is_eq = (after == TOK_EQ || after == TOK_DOT || after == TOK_ARROW ||
                      (after == TOK_COMMA && has_top_level_eq(p, false)));
        p->pos = save;
        return is_eq;
    }
    return false;
}

static void parse_stmt_list_until_end(Parser *p, Stmt ***out_body, int32_t *out_n,
                                      const char **out_end_label, bool allow_eof) {
    Stmt **arr = NULL;
    int32_t cap = 0, n = 0;
    while (!at(p, TOK_EOF)) {
        /* Check if next statement (after optional label/cond prefixes) is `end` */
        size_t save = p->pos;
        /* Skip condition prefixes (a, b): */
        while (at(p, TOK_LPAREN)) {
            size_t s2 = p->pos;
            skip_balanced_parens(p);
            if (at(p, TOK_COLON)) { advance(p); continue; }
            p->pos = s2;
            break;
        }
        /* Check labels before `end` */
        bool has_label = false;
        while (at(p, TOK_IDENT)) {
            if (peek(p, 1)->kind == TOK_COLON) {
                has_label = true;
                advance(p); advance(p);
            } else if (peek(p, 1)->kind == TOK_LPAREN) {
                size_t s2 = p->pos;
                advance(p);
                skip_balanced_parens(p);
                if (at(p, TOK_COLON)) {
                    has_label = true;
                    advance(p);
                } else {
                    p->pos = s2;
                    break;
                }
            } else {
                break;
            }
        }
        if (at_kw(p, "end") && !starts_with_assign_target(p)) {
            if (has_label) {
                /* Labeled `end`: preserve the label on an empty ST_NULL inside the block before closing! */
                p->pos = save;
                /* Emit labeled null stmt, then consume `end` */
                Stmt *lbl_st = new_stmt(p, ST_NULL, cur(p)->line);
                LabelPrefix lbuf[16];
                int32_t nl = 0;
                while (at(p, TOK_LPAREN)) {
                    size_t s2 = p->pos;
                    skip_balanced_parens(p);
                    if (at(p, TOK_COLON)) { advance(p); continue; }
                    p->pos = s2;
                    break;
                }
                while (at(p, TOK_IDENT)) {
                    if (peek(p, 1)->kind == TOK_COLON) {
                        if (nl < 16) {
                            lbuf[nl].name = advance(p)->text;
                            lbuf[nl].has_sub = false;
                            lbuf[nl].sub_val = 0;
                            nl++;
                        } else advance(p);
                        advance(p);
                    } else if (peek(p, 1)->kind == TOK_LPAREN) {
                        size_t s2 = p->pos;
                        const char *lnm = advance(p)->text;
                        advance(p);
                        int64_t sv = 0;
                        bool neg = match(p, TOK_MINUS);
                        if (at(p, TOK_INT)) sv = advance(p)->ival;
                        if (neg) sv = -sv;
                        if (match(p, TOK_RPAREN) && match(p, TOK_COLON)) {
                            if (nl < 16) {
                                lbuf[nl].name = lnm;
                                lbuf[nl].has_sub = true;
                                lbuf[nl].sub_val = sv;
                                nl++;
                            }
                        } else {
                            p->pos = s2;
                            break;
                        }
                    } else break;
                }
                lbl_st->labels = (LabelPrefix *)arena_alloc(p->a, (size_t)nl * sizeof(LabelPrefix));
                memcpy(lbl_st->labels, lbuf, (size_t)nl * sizeof(LabelPrefix));
                lbl_st->nlabels = nl;
                if (n >= cap) {
                    int32_t nc = cap ? cap * 2 : 32;
                    Stmt **na = (Stmt **)arena_alloc(p->a, (size_t)nc * sizeof(Stmt *));
                    if (n > 0) memcpy(na, arr, (size_t)n * sizeof(Stmt *));
                    arr = na;
                    cap = nc;
                }
                arr[n++] = lbl_st;
            }
            /* Consume `end [label];` */
            advance(p); /* end */
            if (at(p, TOK_IDENT)) {
                const char *el = advance(p)->text;
                if (out_end_label) *out_end_label = el;
            }
            match(p, TOK_SEMI);
            *out_body = arr;
            *out_n = n;
            return;
        }
        p->pos = save;
        Stmt *st = parse_stmt(p);
        if (st) {
            if (n >= cap) {
                int32_t nc = cap ? cap * 2 : 32;
                Stmt **na = (Stmt **)arena_alloc(p->a, (size_t)nc * sizeof(Stmt *));
                if (n > 0) memcpy(na, arr, (size_t)n * sizeof(Stmt *));
                arr = na;
                cap = nc;
            }
            arr[n++] = st;
        }
    }
    if (!allow_eof) parse_err(p, "unexpected EOF before 'end'");
    *out_body = arr;
    *out_n = n;
}

static void parse_proc_header(Parser *p, Stmt *s) {
    /* Optional parameter list (p1, p2, ...) */
    if (match(p, TOK_LPAREN)) {
        const char *ptmp[64];
        int32_t np = 0;
        if (!at(p, TOK_RPAREN)) {
            do {
                if (at(p, TOK_IDENT) && np < 64) ptmp[np++] = advance(p)->text;
                else advance(p);
            } while (match(p, TOK_COMMA));
        }
        match(p, TOK_RPAREN);
        if (np > 0) {
            s->params = (const char **)arena_alloc(p->a, (size_t)np * sizeof(const char *));
            memcpy(s->params, ptmp, (size_t)np * sizeof(const char *));
            s->nparams = np;
        }
    }
    /* Optional options(...) / returns(...) / recursive / reducible / etc. before ';' */
    while (!at(p, TOK_EOF) && !at(p, TOK_SEMI)) {
        if (match_kw(p, "returns")) {
            s->has_returns = true;
            if (match(p, TOK_LPAREN)) {
                s->ret_ty = parse_descriptor_type(p);
                match(p, TOK_RPAREN);
            }
        } else if (match_kw(p, "options")) {
            if (match(p, TOK_LPAREN)) {
                while (!at(p, TOK_EOF) && !at(p, TOK_RPAREN)) {
                    if (at_kw(p, "variable")) s->is_options_var = true;
                    else if (at_kw(p, "main")) s->is_options_main = true;
                    advance(p);
                    match(p, TOK_COMMA);
                }
                match(p, TOK_RPAREN);
            }
        } else if (match_kw(p, "recursive")) {
            s->is_recursive = true;
        } else {
            advance(p);
        }
    }
    match(p, TOK_SEMI);
}

/* Check if a `do` statement's `end <label>;` closes an outer block too (multi-closure `end outer;`) */
static bool matches_any_label(const Stmt *s, const char *lbl) {
    if (!lbl) return false;
    for (int32_t i = 0; i < s->nlabels; i++) {
        if (strcmp(s->labels[i].name, lbl) == 0) return true;
    }
    return false;
}

static Stmt *parse_do_stmt(Parser *p, int32_t line, LabelPrefix *lbls, int32_t nlbls) {
    advance(p); /* do */
    Stmt *s;
    if (match(p, TOK_SEMI)) {
        s = new_stmt(p, ST_DO_SIMPLE, line);
    } else if (match_kw(p, "while")) {
        s = new_stmt(p, ST_DO_WHILE, line);
        match(p, TOK_LPAREN);
        s->cond = parse_expr(p);
        match(p, TOK_RPAREN);
        match(p, TOK_SEMI);
    } else {
        s = new_stmt(p, ST_DO_ITER, line);
        s->do_var = parse_ref(p);
        if (!match(p, TOK_EQ)) parse_err(p, "expected '=' in iterative do");
        DoSpec specs[32];
        int32_t ns = 0;
        do {
            DoSpec sp;
            memset(&sp, 0, sizeof(sp));
            sp.init = parse_expr(p);
            for (;;) {
                if (match_kw(p, "to")) {
                    sp.to = parse_expr(p);
                } else if (match_kw(p, "by")) {
                    sp.by = parse_expr(p);
                } else if (match_kw(p, "repeat")) {
                    sp.repeat = parse_expr(p);
                } else if (match_kw(p, "while")) {
                    match(p, TOK_LPAREN);
                    sp.while_cond = parse_expr(p);
                    match(p, TOK_RPAREN);
                } else if (match_kw(p, "until")) {
                    match(p, TOK_LPAREN);
                    sp.until_cond = parse_expr(p);
                    match(p, TOK_RPAREN);
                } else {
                    break;
                }
            }
            if (ns < 32) specs[ns++] = sp;
        } while (match(p, TOK_COMMA));
        match(p, TOK_SEMI);
        s->do_specs = (DoSpec *)arena_alloc(p->a, (size_t)ns * sizeof(DoSpec));
        memcpy(s->do_specs, specs, (size_t)ns * sizeof(DoSpec));
        s->ndo_specs = ns;
    }
    s->labels = lbls;
    s->nlabels = nlbls;
    const char *el = NULL;
    parse_stmt_list_until_end(p, &s->body, &s->nbody, &el, false);
    s->end_label = el;
    (void)matches_any_label;
    return s;
}

static Stmt *parse_stmt(Parser *p) {
    int32_t line = cur(p)->line;

    /* 1. Skip condition prefixes: `(nofixedoverflow, nosize):` */
    while (at(p, TOK_LPAREN)) {
        size_t save = p->pos;
        skip_balanced_parens(p);
        if (at(p, TOK_COLON)) {
            advance(p);
            continue;
        }
        p->pos = save;
        break;
    }

    /* 2. Collect label prefixes: `foo:`, `action(3):` */
    LabelPrefix lbuf[16];
    int32_t nl = 0;
    while (at(p, TOK_IDENT)) {
        if (peek(p, 1)->kind == TOK_COLON) {
            if (nl < 16) {
                lbuf[nl].name = advance(p)->text;
                lbuf[nl].has_sub = false;
                lbuf[nl].sub_val = 0;
                nl++;
            } else advance(p);
            advance(p);
        } else if (peek(p, 1)->kind == TOK_LPAREN) {
            size_t save = p->pos;
            const char *lnm = advance(p)->text;
            advance(p); /* '(' */
            bool neg = match(p, TOK_MINUS);
            if (!neg) match(p, TOK_PLUS);
            if (at(p, TOK_INT)) {
                int64_t sv = advance(p)->ival;
                if (neg) sv = -sv;
                if (match(p, TOK_RPAREN) && match(p, TOK_COLON)) {
                    if (nl < 16) {
                        lbuf[nl].name = lnm;
                        lbuf[nl].has_sub = true;
                        lbuf[nl].sub_val = sv;
                        nl++;
                    }
                    continue;
                }
            }
            p->pos = save;
            break;
        } else {
            break;
        }
    }

    LabelPrefix *lbls = NULL;
    if (nl > 0) {
        lbls = (LabelPrefix *)arena_alloc(p->a, (size_t)nl * sizeof(LabelPrefix));
        memcpy(lbls, lbuf, (size_t)nl * sizeof(LabelPrefix));
    }

    /* 3. Null statement */
    if (match(p, TOK_SEMI)) {
        Stmt *s = new_stmt(p, ST_NULL, line);
        s->labels = lbls;
        s->nlabels = nl;
        return s;
    }

    /* 4. Contextual keyword dispatch */
    if ((at_kw(p, "dcl") || at_kw(p, "declare")) && !starts_with_assign_target(p)) {
        Stmt *s = parse_dcl_stmt(p, line);
        s->labels = lbls;
        s->nlabels = nl;
        return s;
    }

    if ((at_kw(p, "default") || at_kw(p, "dft")) && !starts_with_assign_target(p)) {
        skip_to_semi(p);
        Stmt *s = new_stmt(p, ST_NULL, line);
        s->labels = lbls;
        s->nlabels = nl;
        return s;
    }

    if ((at_kw(p, "proc") || at_kw(p, "procedure")) && !starts_with_assign_target(p)) {
        advance(p);
        Stmt *s = new_stmt(p, ST_PROC, line);
        s->labels = lbls;
        s->nlabels = nl;
        parse_proc_header(p, s);
        const char *el = NULL;
        parse_stmt_list_until_end(p, &s->body, &s->nbody, &el, false);
        s->end_label = el;
        return s;
    }

    if (at_kw(p, "entry") && !starts_with_assign_target(p)) {
        advance(p);
        Stmt *s = new_stmt(p, ST_ENTRY, line);
        s->labels = lbls;
        s->nlabels = nl;
        parse_proc_header(p, s);
        return s;
    }

    if (at_kw(p, "begin") && !starts_with_assign_target(p)) {
        advance(p);
        while (!at(p, TOK_EOF) && !at(p, TOK_SEMI)) advance(p);
        match(p, TOK_SEMI);
        Stmt *s = new_stmt(p, ST_BEGIN, line);
        s->labels = lbls;
        s->nlabels = nl;
        const char *el = NULL;
        parse_stmt_list_until_end(p, &s->body, &s->nbody, &el, false);
        s->end_label = el;
        return s;
    }

    if (at_kw(p, "do") && !starts_with_assign_target(p)) {
        return parse_do_stmt(p, line, lbls, nl);
    }

    if (at_kw(p, "if") && peek(p, 1)->kind != TOK_EQ && has_top_level_kw(p, "then")) {
        advance(p); /* if */
        Stmt *s = new_stmt(p, ST_IF, line);
        s->labels = lbls;
        s->nlabels = nl;
        s->cond = parse_expr(p);
        if (!match_kw(p, "then")) parse_err(p, "expected 'then' in if statement");
        s->then_stmt = parse_stmt(p);
        if (at_kw(p, "else") && !starts_with_assign_target(p)) {
            advance(p);
            s->else_stmt = parse_stmt(p);
        }
        return s;
    }

    if (at_kw(p, "call") && !starts_with_assign_target(p)) {
        advance(p);
        Stmt *s = new_stmt(p, ST_CALL, line);
        s->labels = lbls;
        s->nlabels = nl;
        s->expr = parse_ref(p);
        match(p, TOK_SEMI);
        return s;
    }

    if ((at_kw(p, "goto") && !starts_with_assign_target(p)) ||
        (at_kw(p, "go") && peek(p, 1)->kind == TOK_IDENT && str_ieq(peek(p, 1)->text, "to"))) {
        if (at_kw(p, "go")) { advance(p); advance(p); }
        else advance(p);
        Stmt *s = new_stmt(p, ST_GOTO, line);
        s->labels = lbls;
        s->nlabels = nl;
        s->expr = parse_expr(p);
        match(p, TOK_SEMI);
        return s;
    }

    if (at_kw(p, "return") && !starts_with_assign_target(p)) {
        advance(p);
        Stmt *s = new_stmt(p, ST_RETURN, line);
        s->labels = lbls;
        s->nlabels = nl;
        if (match(p, TOK_LPAREN)) {
            s->expr = parse_expr(p);
            match(p, TOK_RPAREN);
        }
        match(p, TOK_SEMI);
        return s;
    }

    if ((at_kw(p, "allocate") || at_kw(p, "alloc")) && !starts_with_assign_target(p)) {
        advance(p);
        Stmt *s = new_stmt(p, ST_ALLOC, line);
        s->labels = lbls;
        s->nlabels = nl;
        s->alloc_var = parse_ref(p);
        while (!at(p, TOK_EOF) && !at(p, TOK_SEMI)) {
            if (match_kw(p, "in")) {
                match(p, TOK_LPAREN);
                s->alloc_in = parse_expr(p);
                match(p, TOK_RPAREN);
            } else if (match_kw(p, "set")) {
                match(p, TOK_LPAREN);
                s->alloc_set = parse_ref(p);
                match(p, TOK_RPAREN);
            } else {
                advance(p);
            }
        }
        match(p, TOK_SEMI);
        return s;
    }

    if (at_kw(p, "free") && !starts_with_assign_target(p)) {
        advance(p);
        Stmt *s = new_stmt(p, ST_FREE, line);
        s->labels = lbls;
        s->nlabels = nl;
        s->alloc_var = parse_ref(p);
        while (!at(p, TOK_EOF) && !at(p, TOK_SEMI)) {
            if (match_kw(p, "in")) {
                match(p, TOK_LPAREN);
                s->alloc_in = parse_expr(p);
                match(p, TOK_RPAREN);
            } else advance(p);
        }
        match(p, TOK_SEMI);
        return s;
    }

    if (at_kw(p, "leave") && !starts_with_assign_target(p)) {
        advance(p);
        Stmt *s = new_stmt(p, ST_LEAVE, line);
        s->labels = lbls;
        s->nlabels = nl;
        if (at(p, TOK_IDENT)) s->expr = parse_ref(p);
        match(p, TOK_SEMI);
        return s;
    }

    if (at_kw(p, "stop") && !starts_with_assign_target(p)) {
        advance(p);
        Stmt *s = new_stmt(p, ST_STOP, line);
        s->labels = lbls;
        s->nlabels = nl;
        match(p, TOK_SEMI);
        return s;
    }

    if (at_kw(p, "on") && !starts_with_assign_target(p)) {
        advance(p);
        Stmt *s = new_stmt(p, ST_ON, line);
        s->labels = lbls;
        s->nlabels = nl;
        if (at(p, TOK_IDENT)) {
            s->cond_name = advance(p)->text;
            if (at(p, TOK_LPAREN)) skip_balanced_parens(p);
        }
        while (match(p, TOK_COMMA)) {
            if (at(p, TOK_IDENT)) advance(p);
            if (at(p, TOK_LPAREN)) skip_balanced_parens(p);
        }
        match_kw(p, "snap");
        if (match_kw(p, "system")) {
            match(p, TOK_SEMI);
        } else {
            s->on_unit = parse_stmt(p);
        }
        return s;
    }

    if (at_kw(p, "revert") && !starts_with_assign_target(p)) {
        advance(p);
        Stmt *s = new_stmt(p, ST_REVERT, line);
        s->labels = lbls;
        s->nlabels = nl;
        if (at(p, TOK_IDENT)) s->cond_name = advance(p)->text;
        skip_to_semi(p);
        return s;
    }

    if (at_kw(p, "signal") && !starts_with_assign_target(p)) {
        advance(p);
        Stmt *s = new_stmt(p, ST_SIGNAL, line);
        s->labels = lbls;
        s->nlabels = nl;
        if (at(p, TOK_IDENT)) s->cond_name = advance(p)->text;
        skip_to_semi(p);
        return s;
    }

    if ((at_kw(p, "put") || at_kw(p, "get")) && !starts_with_assign_target(p)) {
        bool is_put = at_kw(p, "put");
        advance(p);
        Stmt *s = new_stmt(p, is_put ? ST_PUT : ST_GET, line);
        s->labels = lbls;
        s->nlabels = nl;
        while (!at(p, TOK_EOF) && !at(p, TOK_SEMI)) {
            if (match_kw(p, "file") || match_kw(p, "string")) {
                if (at(p, TOK_LPAREN)) skip_balanced_parens(p);
            } else if (match_kw(p, "skip")) {
                s->io_skip = true;
                if (match(p, TOK_LPAREN)) {
                    s->io_skip_expr = parse_expr(p);
                    match(p, TOK_RPAREN);
                }
            } else if (match_kw(p, "page") || match_kw(p, "line")) {
                s->io_skip = true;
                if (at(p, TOK_LPAREN)) skip_balanced_parens(p);
            } else if (match_kw(p, "list")) {
                s->io_list = true;
                if (match(p, TOK_LPAREN)) {
                    Expr *tmp[64];
                    int32_t ni = 0;
                    if (!at(p, TOK_RPAREN)) {
                        do {
                            Expr *it = parse_expr(p);
                            if (ni < 64) tmp[ni++] = it;
                        } while (match(p, TOK_COMMA));
                    }
                    match(p, TOK_RPAREN);
                    s->io_items = (Expr **)arena_alloc(p->a, (size_t)ni * sizeof(Expr *));
                    memcpy(s->io_items, tmp, (size_t)ni * sizeof(Expr *));
                    s->nio_items = ni;
                }
            } else if (match_kw(p, "edit")) {
                s->io_edit = true;
                if (match(p, TOK_LPAREN)) {
                    Expr *tmp[64];
                    int32_t ni = 0;
                    if (!at(p, TOK_RPAREN)) {
                        do {
                            Expr *it = parse_expr(p);
                            if (ni < 64) tmp[ni++] = it;
                        } while (match(p, TOK_COMMA));
                    }
                    match(p, TOK_RPAREN);
                    s->io_items = (Expr **)arena_alloc(p->a, (size_t)ni * sizeof(Expr *));
                    memcpy(s->io_items, tmp, (size_t)ni * sizeof(Expr *));
                    s->nio_items = ni;
                }
                if (at(p, TOK_LPAREN)) skip_balanced_parens(p);
            } else {
                advance(p);
            }
        }
        match(p, TOK_SEMI);
        return s;
    }

    /* 5. Assignment statement: lhs1, lhs2, ... = rhs [, by name]; */
    Stmt *s = new_stmt(p, ST_ASSIGN, line);
    s->labels = lbls;
    s->nlabels = nl;
    Expr *lhs_tmp[64];
    int32_t nlhs = 0;
    do {
        Expr *l = parse_ref(p);
        if (nlhs < 64) lhs_tmp[nlhs++] = l;
    } while (match(p, TOK_COMMA));
    s->lhs_list = (Expr **)arena_alloc(p->a, (size_t)nlhs * sizeof(Expr *));
    memcpy(s->lhs_list, lhs_tmp, (size_t)nlhs * sizeof(Expr *));
    s->nlhs = nlhs;

    if (!match(p, TOK_EQ)) {
        parse_err(p, "expected '=' in assignment statement");
        skip_to_semi(p);
        return s;
    }
    s->rhs = parse_expr(p);
    if (match(p, TOK_COMMA)) {
        if (match_kw(p, "by") && match_kw(p, "name")) s->by_name = true;
    }
    if (!match(p, TOK_SEMI)) {
        parse_err(p, "expected ';' after assignment");
        skip_to_semi(p);
    }
    return s;
}

Stmt *pl1_parse_unit(Pl1Compiler *cc, const TokenList *toks) {
    Parser p;
    p.cc = cc;
    p.a = &cc->arena;
    p.toks = toks->data;
    p.len = toks->len;
    p.pos = 0;

    Stmt *root = parse_stmt(&p);
    if (!root || root->kind != ST_PROC) {
        parse_err(&p, "compilation unit must be a procedure");
        return NULL;
    }
    return root;
}
