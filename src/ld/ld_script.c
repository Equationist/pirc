/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * GNU ld Linker Script Parser & Evaluator (-T <script.ld>)
 * Supports ENTRY, MEMORY, PHDRS, SECTIONS, PROVIDE, /DISCARD/, NOLOAD,
 * KEEP, AT(), AT>, >REGION, :PHDR, wildcard input specs, COMMON, `. +=`,
 * and full integer/symbol expressions (ALIGN, ORIGIN, LENGTH, LOADADDR, ADDR, SIZEOF).
 */

#include "ld/ld.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Script AST Structures
 * ========================================================================= */

typedef enum {
    EXPR_NUM = 0,
    EXPR_DOT,
    EXPR_SYM,
    EXPR_UNARY,
    EXPR_BINARY,
    EXPR_CALL,
} ScExprKind;

typedef struct ScExpr ScExpr;
struct ScExpr {
    ScExprKind kind;
    uint64_t   num;
    char      *name;
    int        op;     /* '+', '-', '*', '/', '&', '|', '^', '~', '<'(<<), '>'(>>) */
    ScExpr    *lhs;
    ScExpr    *rhs;
};

typedef struct {
    char    *name;
    ScExpr  *origin_expr;
    ScExpr  *length_expr;
    uint64_t origin;
    uint64_t length;
    uint64_t cur_vma;
    uint64_t cur_lma;
    bool     has_lma_cursor;
} ScMemRegion;

typedef struct {
    char    *name;
    uint32_t type;   /* ELF_PT_LOAD / ELF_PT_TLS / ... */
    uint32_t flags;
    bool     has_flags;
} ScPhdr;

typedef enum {
    SITEM_ASSIGN = 0,
    SITEM_DOT_ADD,
    SITEM_INPUT_SEC,
} ScSecItemKind;

typedef struct {
    ScSecItemKind kind;
    char         *sym_name;     /* SITEM_ASSIGN */
    bool          provide_only; /* SITEM_ASSIGN */
    bool          is_keep;      /* SITEM_INPUT_SEC wrapped in KEEP(...) */
    ScExpr       *expr;         /* SITEM_ASSIGN / SITEM_DOT_ADD */
    char        **patterns;     /* SITEM_INPUT_SEC */
    uint32_t      pat_len;
} ScSecItem;

typedef enum {
    STMT_ASSIGN = 0,
    STMT_OUTSEC,
} ScStmtKind;

typedef struct {
    ScStmtKind kind;
    /* STMT_ASSIGN */
    char      *sym_name;
    bool       provide_only;
    ScExpr    *expr;
    /* STMT_OUTSEC */
    char      *sec_name;
    ScExpr    *vma_expr;
    ScExpr    *lma_expr;
    ScExpr    *align_expr;
    bool       is_noload;
    bool       is_discard;
    char      *vma_region;
    char      *lma_region;
    uint32_t   phdr_mask;
    ScSecItem *items;
    uint32_t   item_len;
} ScStmt;

struct PirLdScript {
    char        *entry_name;
    ScMemRegion *regions;
    uint32_t     region_len;
    ScPhdr      *phdrs;
    uint32_t     phdr_len;
    ScStmt      *stmts;
    uint32_t     stmt_len;
    ScStmt      *top_assigns;
    uint32_t     top_assign_len;
};

/* =========================================================================
 * AST Destruction
 * ========================================================================= */

static void free_expr(ScExpr *e) {
    if (!e) return;
    free(e->name);
    free_expr(e->lhs);
    free_expr(e->rhs);
    free(e);
}

static void free_stmt(ScStmt *st) {
    free(st->sym_name);
    free_expr(st->expr);
    free(st->sec_name);
    free_expr(st->vma_expr);
    free_expr(st->lma_expr);
    free_expr(st->align_expr);
    free(st->vma_region);
    free(st->lma_region);
    for (uint32_t i = 0u; i < st->item_len; ++i) {
        free(st->items[i].sym_name);
        free_expr(st->items[i].expr);
        for (uint32_t p = 0u; p < st->items[i].pat_len; ++p) {
            free(st->items[i].patterns[p]);
        }
        free(st->items[i].patterns);
    }
    free(st->items);
}

void pir_ld_script_destroy(PirLdScript *sc) {
    if (!sc) return;
    free(sc->entry_name);
    for (uint32_t i = 0u; i < sc->region_len; ++i) {
        free(sc->regions[i].name);
        free_expr(sc->regions[i].origin_expr);
        free_expr(sc->regions[i].length_expr);
    }
    free(sc->regions);
    for (uint32_t i = 0u; i < sc->phdr_len; ++i) free(sc->phdrs[i].name);
    free(sc->phdrs);
    for (uint32_t i = 0u; i < sc->stmt_len; ++i) free_stmt(&sc->stmts[i]);
    free(sc->stmts);
    for (uint32_t i = 0u; i < sc->top_assign_len; ++i) free_stmt(&sc->top_assigns[i]);
    free(sc->top_assigns);
    free(sc);
}

/* =========================================================================
 * Lexer
 * ========================================================================= */

typedef enum {
    TK_EOF = 0,
    TK_IDENT,
    TK_NUM,
    TK_LBRACE,
    TK_RBRACE,
    TK_LPAREN,
    TK_RPAREN,
    TK_COLON,
    TK_SEMI,
    TK_COMMA,
    TK_EQ,
    TK_PLUSEQ,
    TK_PLUS,
    TK_MINUS,
    TK_STAR,
    TK_SLASH,
    TK_AMP,
    TK_PIPE,
    TK_CARET,
    TK_TILDE,
    TK_SHL,
    TK_SHR,
    TK_GT,
} ScTokKind;

typedef struct {
    ScTokKind kind;
    char     *text;
    uint64_t  num;
    uint32_t  line;
} ScTok;

typedef struct {
    const char *src;
    size_t      len;
    size_t      pos;
    uint32_t    line;
    ScTok       cur;
    PirLdCtx   *ctx;
    const char *path;
    bool        err;
} ScParser;

static bool is_ident_char(char c) {
    return isalpha((unsigned char)c) || c == '_' || c == '.' || c == '$';
}

static void sc_skip_ws(ScParser *p) {
    for (;;) {
        while (p->pos < p->len) {
            char c = p->src[p->pos];
            if (c == '\n') { p->line++; p->pos++; }
            else if (c == ' ' || c == '\t' || c == '\r') { p->pos++; }
            else break;
        }
        if (p->pos + 1u < p->len && p->src[p->pos] == '/' && p->src[p->pos + 1u] == '*') {
            p->pos += 2u;
            while (p->pos + 1u < p->len &&
                   !(p->src[p->pos] == '*' && p->src[p->pos + 1u] == '/')) {
                if (p->src[p->pos] == '\n') p->line++;
                p->pos++;
            }
            if (p->pos + 1u < p->len) p->pos += 2u;
            continue;
        }
        if (p->pos < p->len && p->src[p->pos] == '#') {
            while (p->pos < p->len && p->src[p->pos] != '\n') p->pos++;
            continue;
        }
        break;
    }
}

static void sc_next_mode(ScParser *p, bool allow_glob_ident) {
    free(p->cur.text);
    p->cur.text = NULL;
    p->cur.num  = 0u;
    sc_skip_ws(p);
    p->cur.line = p->line;
    if (p->pos >= p->len) {
        p->cur.kind = TK_EOF;
        return;
    }
    char c = p->src[p->pos];
    /* Special token `/DISCARD/` */
    if (c == '/' && p->pos + 9u <= p->len && memcmp(p->src + p->pos, "/DISCARD/", 9u) == 0) {
        p->cur.kind = TK_IDENT;
        p->cur.text = pir_ld_strdup("/DISCARD/");
        p->pos += 9u;
        return;
    }
    if (c == '{') { p->cur.kind = TK_LBRACE; p->pos++; return; }
    if (c == '}') { p->cur.kind = TK_RBRACE; p->pos++; return; }
    if (c == '(') { p->cur.kind = TK_LPAREN; p->pos++; return; }
    if (c == ')') { p->cur.kind = TK_RPAREN; p->pos++; return; }
    if (c == ';') { p->cur.kind = TK_SEMI;   p->pos++; return; }

    /* Glob pattern mode inside `*( ... )` */
    if (allow_glob_ident) {
        size_t start = p->pos;
        while (p->pos < p->len) {
            char ch = p->src[p->pos];
            if (isspace((unsigned char)ch) || ch == ')' || ch == '(' ||
                ch == '{' || ch == '}' || ch == ';') {
                break;
            }
            p->pos++;
        }
        p->cur.kind = TK_IDENT;
        p->cur.text = pir_ld_strndup(p->src + start, p->pos - start);
        return;
    }

    if (c == ':') { p->cur.kind = TK_COLON;  p->pos++; return; }
    if (c == ',') { p->cur.kind = TK_COMMA;  p->pos++; return; }
    if (c == '=') { p->cur.kind = TK_EQ;     p->pos++; return; }
    if (c == '~') { p->cur.kind = TK_TILDE;  p->pos++; return; }
    if (c == '&') { p->cur.kind = TK_AMP;    p->pos++; return; }
    if (c == '|') { p->cur.kind = TK_PIPE;   p->pos++; return; }
    if (c == '^') { p->cur.kind = TK_CARET;  p->pos++; return; }
    if (c == '+' && p->pos + 1u < p->len && p->src[p->pos + 1u] == '=') {
        p->cur.kind = TK_PLUSEQ; p->pos += 2u; return;
    }
    if (c == '+') { p->cur.kind = TK_PLUS;  p->pos++; return; }
    if (c == '-') { p->cur.kind = TK_MINUS; p->pos++; return; }
    if (c == '<' && p->pos + 1u < p->len && p->src[p->pos + 1u] == '<') {
        p->cur.kind = TK_SHL; p->pos += 2u; return;
    }
    if (c == '>' && p->pos + 1u < p->len && p->src[p->pos + 1u] == '>') {
        p->cur.kind = TK_SHR; p->pos += 2u; return;
    }
    if (c == '>') { p->cur.kind = TK_GT; p->pos++; return; }
    if (c == '*') { p->cur.kind = TK_STAR;  p->pos++; return; }
    if (c == '/') { p->cur.kind = TK_SLASH; p->pos++; return; }

    /* Numbers (hex / oct / dec + optional K/M/G) */
    if (isdigit((unsigned char)c)) {
        size_t start = p->pos;
        uint64_t val = 0u;
        if (c == '0' && p->pos + 1u < p->len &&
            (p->src[p->pos + 1u] == 'x' || p->src[p->pos + 1u] == 'X')) {
            p->pos += 2u;
            while (p->pos < p->len && isxdigit((unsigned char)p->src[p->pos])) {
                char h = p->src[p->pos++];
                uint64_t d = (h >= '0' && h <= '9') ? (uint64_t)(h - '0')
                           : (h >= 'a' && h <= 'f') ? (uint64_t)(h - 'a' + 10)
                                                    : (uint64_t)(h - 'A' + 10);
                val = (val << 4u) | d;
            }
        } else if (c == '0' && p->pos + 1u < p->len &&
                   p->src[p->pos + 1u] >= '0' && p->src[p->pos + 1u] <= '7') {
            p->pos++;
            while (p->pos < p->len && p->src[p->pos] >= '0' && p->src[p->pos] <= '7') {
                val = (val << 3u) | (uint64_t)(p->src[p->pos++] - '0');
            }
        } else {
            while (p->pos < p->len && isdigit((unsigned char)p->src[p->pos])) {
                val = val * 10u + (uint64_t)(p->src[p->pos++] - '0');
            }
        }
        if (p->pos < p->len) {
            char suf = p->src[p->pos];
            if (suf == 'K' || suf == 'k')      { val *= 1024u; p->pos++; }
            else if (suf == 'M' || suf == 'm') { val *= 1024u * 1024u; p->pos++; }
            else if (suf == 'G' || suf == 'g') { val *= 1024u * 1024u * 1024u; p->pos++; }
        }
        p->cur.kind = TK_NUM;
        p->cur.num  = val;
        p->cur.text = pir_ld_strndup(p->src + start, p->pos - start);
        return;
    }

    if (is_ident_char(c)) {
        size_t start = p->pos++;
        while (p->pos < p->len) {
            char ch = p->src[p->pos];
            if (isalnum((unsigned char)ch) || ch == '_' || ch == '.' || ch == '$') {
                p->pos++;
            } else {
                break;
            }
        }
        p->cur.kind = TK_IDENT;
        p->cur.text = pir_ld_strndup(p->src + start, p->pos - start);
        return;
    }

    pir_ld_error(p->ctx, "%s:%u: unexpected character '%c'", p->path, p->line, c);
    p->err = true;
    p->pos++;
    p->cur.kind = TK_EOF;
}

static void sc_next(ScParser *p) { sc_next_mode(p, false); }

static bool sc_is_kw(const ScParser *p, const char *kw) {
    return p->cur.kind == TK_IDENT && p->cur.text && strcmp(p->cur.text, kw) == 0;
}

static bool sc_expect(ScParser *p, ScTokKind k, const char *what) {
    if (p->cur.kind != k) {
        pir_ld_error(p->ctx, "%s:%u: expected %s", p->path, p->cur.line, what);
        p->err = true;
        return false;
    }
    sc_next(p);
    return true;
}

/* =========================================================================
 * Recursive-Descent Expression Parser
 * ========================================================================= */

static ScExpr *new_expr(ScExprKind k) {
    ScExpr *e = (ScExpr *)calloc(1u, sizeof(ScExpr));
    if (!e) abort();
    e->kind = k;
    return e;
}

static ScExpr *parse_expr(ScParser *p);

static ScExpr *parse_primary(ScParser *p) {
    if (p->cur.kind == TK_NUM) {
        ScExpr *e = new_expr(EXPR_NUM);
        e->num = p->cur.num;
        sc_next(p);
        return e;
    }
    if (p->cur.kind == TK_LPAREN) {
        sc_next(p);
        ScExpr *e = parse_expr(p);
        (void)sc_expect(p, TK_RPAREN, "')'");
        return e;
    }
    if (p->cur.kind == TK_MINUS || p->cur.kind == TK_TILDE || p->cur.kind == TK_PLUS) {
        int op = (p->cur.kind == TK_MINUS) ? '-' : (p->cur.kind == TK_TILDE ? '~' : '+');
        sc_next(p);
        ScExpr *e = new_expr(EXPR_UNARY);
        e->op  = op;
        e->lhs = parse_primary(p);
        return e;
    }
    if (p->cur.kind == TK_IDENT) {
        char *id = pir_ld_strdup(p->cur.text);
        sc_next(p);
        if (strcmp(id, ".") == 0) {
            free(id);
            return new_expr(EXPR_DOT);
        }
        if (p->cur.kind == TK_LPAREN) {
            sc_next(p);
            ScExpr *e = new_expr(EXPR_CALL);
            e->name = id;
            e->lhs  = parse_expr(p);
            if (p->cur.kind == TK_COMMA) {
                sc_next(p);
                e->rhs = parse_expr(p);
            }
            (void)sc_expect(p, TK_RPAREN, "')'");
            return e;
        }
        ScExpr *e = new_expr(EXPR_SYM);
        e->name = id;
        return e;
    }
    pir_ld_error(p->ctx, "%s:%u: expected expression", p->path, p->cur.line);
    p->err = true;
    return new_expr(EXPR_NUM);
}

static ScExpr *parse_mul(ScParser *p) {
    ScExpr *e = parse_primary(p);
    while (p->cur.kind == TK_STAR || p->cur.kind == TK_SLASH) {
        int op = (p->cur.kind == TK_STAR) ? '*' : '/';
        sc_next(p);
        ScExpr *b = new_expr(EXPR_BINARY);
        b->op = op; b->lhs = e; b->rhs = parse_primary(p);
        e = b;
    }
    return e;
}

static ScExpr *parse_add(ScParser *p) {
    ScExpr *e = parse_mul(p);
    while (p->cur.kind == TK_PLUS || p->cur.kind == TK_MINUS) {
        int op = (p->cur.kind == TK_PLUS) ? '+' : '-';
        sc_next(p);
        ScExpr *b = new_expr(EXPR_BINARY);
        b->op = op; b->lhs = e; b->rhs = parse_mul(p);
        e = b;
    }
    return e;
}

static ScExpr *parse_shift(ScParser *p) {
    ScExpr *e = parse_add(p);
    while (p->cur.kind == TK_SHL || p->cur.kind == TK_SHR) {
        int op = (p->cur.kind == TK_SHL) ? '<' : '>';
        sc_next(p);
        ScExpr *b = new_expr(EXPR_BINARY);
        b->op = op; b->lhs = e; b->rhs = parse_add(p);
        e = b;
    }
    return e;
}

static ScExpr *parse_bitand(ScParser *p) {
    ScExpr *e = parse_shift(p);
    while (p->cur.kind == TK_AMP) {
        sc_next(p);
        ScExpr *b = new_expr(EXPR_BINARY);
        b->op = '&'; b->lhs = e; b->rhs = parse_shift(p);
        e = b;
    }
    return e;
}

static ScExpr *parse_bitxor(ScParser *p) {
    ScExpr *e = parse_bitand(p);
    while (p->cur.kind == TK_CARET) {
        sc_next(p);
        ScExpr *b = new_expr(EXPR_BINARY);
        b->op = '^'; b->lhs = e; b->rhs = parse_bitand(p);
        e = b;
    }
    return e;
}

static ScExpr *parse_bitor(ScParser *p) {
    ScExpr *e = parse_bitxor(p);
    while (p->cur.kind == TK_PIPE) {
        sc_next(p);
        ScExpr *b = new_expr(EXPR_BINARY);
        b->op = '|'; b->lhs = e; b->rhs = parse_bitxor(p);
        e = b;
    }
    return e;
}

static ScExpr *parse_expr(ScParser *p) { return parse_bitor(p); }

/* =========================================================================
 * Script Grammar Parsing
 * ========================================================================= */

static int32_t find_phdr_idx(const PirLdScript *sc, const char *name) {
    for (uint32_t i = 0u; i < sc->phdr_len; ++i) {
        if (strcmp(sc->phdrs[i].name, name) == 0) return (int32_t)i;
    }
    return -1;
}

static void parse_memory_block(ScParser *p, PirLdScript *sc) {
    if (!sc_expect(p, TK_LBRACE, "'{' after MEMORY")) return;
    while (!p->err && p->cur.kind != TK_RBRACE && p->cur.kind != TK_EOF) {
        if (p->cur.kind != TK_IDENT) {
            pir_ld_error(p->ctx, "%s:%u: expected memory region name", p->path, p->cur.line);
            p->err = true;
            return;
        }
        char *rname = pir_ld_strdup(p->cur.text);
        sc_next(p);
        if (p->cur.kind == TK_LPAREN) {
            /* Skip optional attributes like (rwx) */
            sc_next(p);
            while (p->cur.kind != TK_RPAREN && p->cur.kind != TK_EOF) sc_next(p);
            (void)sc_expect(p, TK_RPAREN, "')'");
        }
        (void)sc_expect(p, TK_COLON, "':' in MEMORY region");
        ScExpr *org = NULL;
        ScExpr *len = NULL;
        for (int k = 0; k < 2 && !p->err; ++k) {
            if (sc_is_kw(p, "ORIGIN") || sc_is_kw(p, "org") || sc_is_kw(p, "o")) {
                sc_next(p);
                (void)sc_expect(p, TK_EQ, "'='");
                org = parse_expr(p);
            } else if (sc_is_kw(p, "LENGTH") || sc_is_kw(p, "len") || sc_is_kw(p, "l")) {
                sc_next(p);
                (void)sc_expect(p, TK_EQ, "'='");
                len = parse_expr(p);
            }
            if (p->cur.kind == TK_COMMA) sc_next(p);
        }
        uint32_t idx = sc->region_len++;
        sc->regions = (ScMemRegion *)realloc(sc->regions, (size_t)sc->region_len * sizeof(ScMemRegion));
        if (!sc->regions) abort();
        memset(&sc->regions[idx], 0, sizeof(ScMemRegion));
        sc->regions[idx].name        = rname;
        sc->regions[idx].origin_expr = org;
        sc->regions[idx].length_expr = len;
    }
    (void)sc_expect(p, TK_RBRACE, "'}' after MEMORY");
}

static void parse_phdrs_block(ScParser *p, PirLdScript *sc) {
    if (!sc_expect(p, TK_LBRACE, "'{' after PHDRS")) return;
    while (!p->err && p->cur.kind != TK_RBRACE && p->cur.kind != TK_EOF) {
        if (p->cur.kind != TK_IDENT) {
            pir_ld_error(p->ctx, "%s:%u: expected phdr name", p->path, p->cur.line);
            p->err = true;
            return;
        }
        char *pname = pir_ld_strdup(p->cur.text);
        sc_next(p);
        uint32_t ptype = ELF_PT_LOAD;
        if (sc_is_kw(p, "PT_NULL"))      ptype = ELF_PT_NULL;
        else if (sc_is_kw(p, "PT_LOAD")) ptype = ELF_PT_LOAD;
        else if (sc_is_kw(p, "PT_TLS"))  ptype = ELF_PT_TLS;
        else if (sc_is_kw(p, "PT_NOTE")) ptype = ELF_PT_NOTE;
        else if (sc_is_kw(p, "PT_PHDR")) ptype = ELF_PT_PHDR;
        else if (p->cur.kind == TK_NUM)  ptype = (uint32_t)p->cur.num;
        sc_next(p);

        uint32_t pflags = ELF_PF_R | ELF_PF_W | ELF_PF_X;
        bool has_flags = false;
        while (!p->err && p->cur.kind != TK_SEMI && p->cur.kind != TK_RBRACE && p->cur.kind != TK_EOF) {
            if (sc_is_kw(p, "FLAGS")) {
                sc_next(p);
                if (sc_expect(p, TK_LPAREN, "'('")) {
                    if (p->cur.kind == TK_NUM) {
                        pflags = (uint32_t)p->cur.num;
                        has_flags = true;
                    }
                    sc_next(p);
                    (void)sc_expect(p, TK_RPAREN, "')'");
                }
            } else {
                sc_next(p);
            }
        }
        if (p->cur.kind == TK_SEMI) sc_next(p);
        uint32_t idx = sc->phdr_len++;
        sc->phdrs = (ScPhdr *)realloc(sc->phdrs, (size_t)sc->phdr_len * sizeof(ScPhdr));
        if (!sc->phdrs) abort();
        sc->phdrs[idx].name      = pname;
        sc->phdrs[idx].type      = ptype;
        sc->phdrs[idx].flags     = pflags;
        sc->phdrs[idx].has_flags = has_flags;
    }
    (void)sc_expect(p, TK_RBRACE, "'}' after PHDRS");
}

static void parse_input_sec_spec(ScParser *p, ScStmt *st, bool is_keep) {
    /* Expect `*` followed by `( pat1 pat2 ... )` */
    if (p->cur.kind == TK_STAR || sc_is_kw(p, "*")) sc_next(p);
    if (p->cur.kind != TK_LPAREN) {
        pir_ld_error(p->ctx, "%s:%u: expected '(' in input section spec", p->path, p->cur.line);
        p->err = true;
        return;
    }
    /* Lex tokens inside `*( ... )` in glob mode so patterns like `*text*` stay intact */
    sc_next_mode(p, true);

    ScSecItem item;
    memset(&item, 0, sizeof(item));
    item.kind    = SITEM_INPUT_SEC;
    item.is_keep = is_keep;

    while (!p->err && p->cur.kind != TK_RPAREN && p->cur.kind != TK_EOF) {
        if (p->cur.kind == TK_IDENT && p->cur.text) {
            uint32_t pi = item.pat_len++;
            item.patterns = (char **)realloc(item.patterns, (size_t)item.pat_len * sizeof(char *));
            if (!item.patterns) abort();
            item.patterns[pi] = pir_ld_strdup(p->cur.text);
        }
        sc_next_mode(p, true);
    }
    (void)sc_expect(p, TK_RPAREN, "')' in input section spec");

    uint32_t ii = st->item_len++;
    st->items = (ScSecItem *)realloc(st->items, (size_t)st->item_len * sizeof(ScSecItem));
    if (!st->items) abort();
    st->items[ii] = item;
}

static void add_stmt(ScStmt **arr, uint32_t *len, const ScStmt *st) {
    uint32_t idx = (*len)++;
    *arr = (ScStmt *)realloc(*arr, (size_t)(*len) * sizeof(ScStmt));
    if (!*arr) abort();
    (*arr)[idx] = *st;
}

static void parse_provide_stmt(ScParser *p, ScStmt *out_st) {
    memset(out_st, 0, sizeof(*out_st));
    out_st->kind = STMT_ASSIGN;
    out_st->provide_only = true;
    sc_next(p); /* consume PROVIDE */
    (void)sc_expect(p, TK_LPAREN, "'(' after PROVIDE");
    if (p->cur.kind == TK_IDENT && p->cur.text) {
        out_st->sym_name = pir_ld_strdup(p->cur.text);
        sc_next(p);
    }
    (void)sc_expect(p, TK_EQ, "'=' in PROVIDE");
    out_st->expr = parse_expr(p);
    (void)sc_expect(p, TK_RPAREN, "')' after PROVIDE");
    if (p->cur.kind == TK_SEMI) sc_next(p);
}

static void parse_sections_block(ScParser *p, PirLdScript *sc) {
    if (!sc_expect(p, TK_LBRACE, "'{' after SECTIONS")) return;
    while (!p->err && p->cur.kind != TK_RBRACE && p->cur.kind != TK_EOF) {
        if (sc_is_kw(p, "PROVIDE")) {
            ScStmt st;
            parse_provide_stmt(p, &st);
            add_stmt(&sc->stmts, &sc->stmt_len, &st);
            continue;
        }
        if (p->cur.kind != TK_IDENT || !p->cur.text) {
            pir_ld_error(p->ctx, "%s:%u: unexpected token in SECTIONS", p->path, p->cur.line);
            p->err = true;
            return;
        }
        char *first = pir_ld_strdup(p->cur.text);
        sc_next(p);

        /* Assignment: `sym = expr;` or `. = expr;` or `. += expr;` */
        if (p->cur.kind == TK_EQ || p->cur.kind == TK_PLUSEQ) {
            bool is_pluseq = (p->cur.kind == TK_PLUSEQ);
            sc_next(p);
            ScExpr *rhs = parse_expr(p);
            if (is_pluseq) {
                ScExpr *add = new_expr(EXPR_BINARY);
                add->op  = '+';
                add->lhs = (strcmp(first, ".") == 0) ? new_expr(EXPR_DOT) : new_expr(EXPR_SYM);
                if (add->lhs->kind == EXPR_SYM) add->lhs->name = pir_ld_strdup(first);
                add->rhs = rhs;
                rhs = add;
            }
            (void)sc_expect(p, TK_SEMI, "';' after assignment");
            ScStmt st;
            memset(&st, 0, sizeof(st));
            st.kind     = STMT_ASSIGN;
            st.sym_name = first;
            st.expr     = rhs;
            add_stmt(&sc->stmts, &sc->stmt_len, &st);
            continue;
        }

        /* Output section definition: `sec_name [vma_expr] [(NOLOAD)] : [AT(lma)] [ALIGN(n)] { ... } [>reg] [AT>reg] [:phdr]` */
        ScStmt st;
        memset(&st, 0, sizeof(st));
        st.kind       = STMT_OUTSEC;
        st.sec_name   = first;
        st.is_discard = (strcmp(first, "/DISCARD/") == 0);

        /* Optional VMA expression or (NOLOAD) before ':' */
        while (!p->err && p->cur.kind != TK_COLON && p->cur.kind != TK_EOF) {
            if (p->cur.kind == TK_LPAREN) {
                sc_next(p);
                if (sc_is_kw(p, "NOLOAD")) {
                    st.is_noload = true;
                    sc_next(p);
                    (void)sc_expect(p, TK_RPAREN, "')'");
                } else {
                    /* Parenthesized VMA expression */
                    ScExpr *e = parse_expr(p);
                    (void)sc_expect(p, TK_RPAREN, "')'");
                    st.vma_expr = e;
                }
            } else {
                st.vma_expr = parse_expr(p);
            }
        }
        if (!sc_expect(p, TK_COLON, "':' after section name")) {
            free_stmt(&st);
            return;
        }

        /* Optional AT(expr) and ALIGN(expr) before '{' */
        while (!p->err && p->cur.kind != TK_LBRACE && p->cur.kind != TK_EOF) {
            if (sc_is_kw(p, "AT")) {
                sc_next(p);
                (void)sc_expect(p, TK_LPAREN, "'(' after AT");
                st.lma_expr = parse_expr(p);
                (void)sc_expect(p, TK_RPAREN, "')' after AT");
            } else if (sc_is_kw(p, "ALIGN")) {
                sc_next(p);
                (void)sc_expect(p, TK_LPAREN, "'(' after ALIGN");
                st.align_expr = parse_expr(p);
                (void)sc_expect(p, TK_RPAREN, "')' after ALIGN");
            } else {
                sc_next(p);
            }
        }
        if (!sc_expect(p, TK_LBRACE, "'{' for section body")) {
            free_stmt(&st);
            return;
        }

        /* Section body items */
        while (!p->err && p->cur.kind != TK_RBRACE && p->cur.kind != TK_EOF) {
            if (sc_is_kw(p, "KEEP")) {
                sc_next(p);
                (void)sc_expect(p, TK_LPAREN, "'(' after KEEP");
                parse_input_sec_spec(p, &st, true);
                (void)sc_expect(p, TK_RPAREN, "')' after KEEP");
            } else if (p->cur.kind == TK_STAR) {
                parse_input_sec_spec(p, &st, false);
            } else if (sc_is_kw(p, "PROVIDE")) {
                ScStmt tmp;
                parse_provide_stmt(p, &tmp);
                ScSecItem it;
                memset(&it, 0, sizeof(it));
                it.kind         = SITEM_ASSIGN;
                it.sym_name     = tmp.sym_name; tmp.sym_name = NULL;
                it.provide_only = true;
                it.expr         = tmp.expr; tmp.expr = NULL;
                uint32_t ii = st.item_len++;
                st.items = (ScSecItem *)realloc(st.items, (size_t)st.item_len * sizeof(ScSecItem));
                if (!st.items) abort();
                st.items[ii] = it;
            } else if (p->cur.kind == TK_IDENT && p->cur.text) {
                char *nm = pir_ld_strdup(p->cur.text);
                sc_next(p);
                if (p->cur.kind == TK_EQ || p->cur.kind == TK_PLUSEQ) {
                    bool is_peq = (p->cur.kind == TK_PLUSEQ);
                    sc_next(p);
                    ScExpr *ex = parse_expr(p);
                    (void)sc_expect(p, TK_SEMI, "';'");
                    ScSecItem it;
                    memset(&it, 0, sizeof(it));
                    if (is_peq && strcmp(nm, ".") == 0) {
                        it.kind = SITEM_DOT_ADD;
                        it.expr = ex;
                        free(nm);
                    } else {
                        it.kind     = SITEM_ASSIGN;
                        it.sym_name = nm;
                        if (is_peq) {
                            ScExpr *add = new_expr(EXPR_BINARY);
                            add->op  = '+';
                            add->lhs = new_expr(EXPR_SYM);
                            add->lhs->name = pir_ld_strdup(nm);
                            add->rhs = ex;
                            it.expr  = add;
                        } else {
                            it.expr = ex;
                        }
                    }
                    uint32_t ii = st.item_len++;
                    st.items = (ScSecItem *)realloc(st.items, (size_t)st.item_len * sizeof(ScSecItem));
                    if (!st.items) abort();
                    st.items[ii] = it;
                } else {
                    free(nm);
                }
            } else if (p->cur.kind == TK_SEMI) {
                sc_next(p);
            } else {
                sc_next(p);
            }
        }
        (void)sc_expect(p, TK_RBRACE, "'}' after section body");

        /* Trailing `>REGION`, `AT > REGION` / `AT> REGION`, `:phdr` */
        while (!p->err) {
            if (p->cur.kind == TK_GT) {
                sc_next(p);
                if (p->cur.kind == TK_IDENT && p->cur.text) {
                    free(st.vma_region);
                    st.vma_region = pir_ld_strdup(p->cur.text);
                    sc_next(p);
                }
            } else if (sc_is_kw(p, "AT")) {
                sc_next(p);
                if (p->cur.kind == TK_GT) {
                    sc_next(p);
                    if (p->cur.kind == TK_IDENT && p->cur.text) {
                        free(st.lma_region);
                        st.lma_region = pir_ld_strdup(p->cur.text);
                        sc_next(p);
                    }
                }
            } else if (p->cur.kind == TK_COLON) {
                sc_next(p);
                if (p->cur.kind == TK_IDENT && p->cur.text) {
                    int32_t pi = find_phdr_idx(sc, p->cur.text);
                    if (pi >= 0 && pi < 32) st.phdr_mask |= (1u << (uint32_t)pi);
                    sc_next(p);
                }
            } else {
                break;
            }
        }

        add_stmt(&sc->stmts, &sc->stmt_len, &st);
    }
    (void)sc_expect(p, TK_RBRACE, "'}' after SECTIONS");
}

PirLdScript *pir_ld_script_parse(PirLdCtx *ctx, const char *path) {
    size_t len = 0u;
    uint8_t *raw = pir_obj_read_file(path, &len);
    if (!raw) {
        pir_ld_error(ctx, "cannot open linker script '%s'", path);
        return NULL;
    }

    PirLdScript *sc = (PirLdScript *)calloc(1u, sizeof(PirLdScript));
    if (!sc) abort();

    ScParser p;
    memset(&p, 0, sizeof(p));
    p.src  = (const char *)raw;
    p.len  = len;
    p.line = 1u;
    p.ctx  = ctx;
    p.path = path;
    sc_next(&p);

    while (!p.err && p.cur.kind != TK_EOF) {
        if (sc_is_kw(&p, "ENTRY")) {
            sc_next(&p);
            (void)sc_expect(&p, TK_LPAREN, "'(' after ENTRY");
            if (p.cur.kind == TK_IDENT && p.cur.text) {
                free(sc->entry_name);
                sc->entry_name = pir_ld_strdup(p.cur.text);
                sc_next(&p);
            }
            (void)sc_expect(&p, TK_RPAREN, "')' after ENTRY");
            if (p.cur.kind == TK_SEMI) sc_next(&p);
        } else if (sc_is_kw(&p, "MEMORY")) {
            sc_next(&p);
            parse_memory_block(&p, sc);
        } else if (sc_is_kw(&p, "PHDRS")) {
            sc_next(&p);
            parse_phdrs_block(&p, sc);
        } else if (sc_is_kw(&p, "SECTIONS")) {
            sc_next(&p);
            parse_sections_block(&p, sc);
        } else if (sc_is_kw(&p, "PROVIDE")) {
            ScStmt st;
            parse_provide_stmt(&p, &st);
            add_stmt(&sc->top_assigns, &sc->top_assign_len, &st);
        } else if (p.cur.kind == TK_IDENT && p.cur.text) {
            char *nm = pir_ld_strdup(p.cur.text);
            sc_next(&p);
            if (p.cur.kind == TK_EQ) {
                sc_next(&p);
                ScStmt st;
                memset(&st, 0, sizeof(st));
                st.kind     = STMT_ASSIGN;
                st.sym_name = nm;
                st.expr     = parse_expr(&p);
                if (p.cur.kind == TK_SEMI) sc_next(&p);
                add_stmt(&sc->top_assigns, &sc->top_assign_len, &st);
            } else {
                /* Skip unknown directive like OUTPUT_FORMAT(...) */
                free(nm);
                if (p.cur.kind == TK_LPAREN) {
                    int depth = 1;
                    sc_next(&p);
                    while (depth > 0 && p.cur.kind != TK_EOF) {
                        if (p.cur.kind == TK_LPAREN) depth++;
                        else if (p.cur.kind == TK_RPAREN) depth--;
                        sc_next(&p);
                    }
                }
            }
        } else {
            sc_next(&p);
        }
    }

    free(p.cur.text);
    free(raw);
    if (p.err) {
        pir_ld_script_destroy(sc);
        return NULL;
    }
    return sc;
}

/* =========================================================================
 * Expression Evaluation & Section Layout Execution
 * ========================================================================= */

static ScMemRegion *find_region(PirLdScript *sc, const char *name) {
    if (!name) return NULL;
    for (uint32_t i = 0u; i < sc->region_len; ++i) {
        if (strcmp(sc->regions[i].name, name) == 0) return &sc->regions[i];
    }
    return NULL;
}

static uint64_t eval_expr(PirLdCtx *ctx, PirLdScript *sc, const ScExpr *e, uint64_t dot) {
    if (!e) return 0u;
    switch (e->kind) {
        case EXPR_NUM: return e->num;
        case EXPR_DOT: return dot;
        case EXPR_SYM: {
            uint32_t gi = pir_ld_global_find(ctx, e->name);
            if (gi != UINT32_MAX) return ctx->globals[gi].value;
            return 0u;
        }
        case EXPR_UNARY: {
            uint64_t v = eval_expr(ctx, sc, e->lhs, dot);
            if (e->op == '-') return 0u - v;
            if (e->op == '~') return ~v;
            return v;
        }
        case EXPR_BINARY: {
            uint64_t l = eval_expr(ctx, sc, e->lhs, dot);
            uint64_t r = eval_expr(ctx, sc, e->rhs, dot);
            switch (e->op) {
                case '+': return l + r;
                case '-': return l - r;
                case '*': return l * r;
                case '/': return r ? (l / r) : 0u;
                case '&': return l & r;
                case '|': return l | r;
                case '^': return l ^ r;
                case '<': return l << (r & 63u);
                case '>': return l >> (r & 63u);
                default:  return 0u;
            }
        }
        case EXPR_CALL: {
            if (strcmp(e->name, "ALIGN") == 0) {
                if (e->rhs) {
                    uint64_t v = eval_expr(ctx, sc, e->lhs, dot);
                    uint64_t a = eval_expr(ctx, sc, e->rhs, dot);
                    return pir_align_up_u64(v, a);
                }
                uint64_t a = eval_expr(ctx, sc, e->lhs, dot);
                return pir_align_up_u64(dot, a);
            }
            if (strcmp(e->name, "ORIGIN") == 0 && e->lhs && e->lhs->name) {
                ScMemRegion *r = find_region(sc, e->lhs->name);
                return r ? r->origin : 0u;
            }
            if (strcmp(e->name, "LENGTH") == 0 && e->lhs && e->lhs->name) {
                ScMemRegion *r = find_region(sc, e->lhs->name);
                return r ? r->length : 0u;
            }
            if (strcmp(e->name, "LOADADDR") == 0 && e->lhs && e->lhs->name) {
                int32_t oi = pir_ld_find_out_sec(ctx, e->lhs->name);
                return oi >= 0 ? ctx->out_secs[oi].lma : 0u;
            }
            if (strcmp(e->name, "ADDR") == 0 && e->lhs && e->lhs->name) {
                int32_t oi = pir_ld_find_out_sec(ctx, e->lhs->name);
                return oi >= 0 ? ctx->out_secs[oi].vaddr : 0u;
            }
            if (strcmp(e->name, "SIZEOF") == 0 && e->lhs && e->lhs->name) {
                int32_t oi = pir_ld_find_out_sec(ctx, e->lhs->name);
                return oi >= 0 ? ctx->out_secs[oi].len : 0u;
            }
            return 0u;
        }
    }
    return 0u;
}

static bool place_commons_into(PirLdCtx *ctx, uint32_t osec_idx, uint64_t sec_vaddr) {
    PirLdOutSec *os = &ctx->out_secs[osec_idx];
    for (uint32_t i = 0u; i < ctx->global_len; ++i) {
        PirLdGlobal *g = &ctx->globals[i];
        if (g->state != LD_G_COMMON || g->out_sec >= 0) continue;
        uint64_t al = g->common_align > 0u ? g->common_align : 1u;
        uint64_t cur_va = sec_vaddr + os->len;
        uint64_t aligned_va = pir_align_up_u64(cur_va, al);
        uint64_t pad = aligned_va - cur_va;
        if (pad > 0u) (void)pir_ld_osec_append(os, NULL, pad, 1u, os->is_noload);
        if (al > os->align) os->align = al;
        uint64_t off = pir_ld_osec_append(os, NULL, g->common_size, 1u, os->is_noload);
        g->out_sec = (int32_t)osec_idx;
        g->out_off = off;
        g->value   = sec_vaddr + off;
    }
    return true;
}

static bool script_matches_any_rule(const PirLdScript *sc, const char *sec_name) {
    for (uint32_t si = 0u; si < sc->stmt_len; ++si) {
        const ScStmt *st = &sc->stmts[si];
        if (st->kind != STMT_OUTSEC) continue;
        for (uint32_t ii = 0u; ii < st->item_len; ++ii) {
            const ScSecItem *it = &st->items[ii];
            if (it->kind != SITEM_INPUT_SEC) continue;
            for (uint32_t p = 0u; p < it->pat_len; ++p) {
                if (strcmp(it->patterns[p], "COMMON") != 0 &&
                    pir_ld_glob_match(it->patterns[p], sec_name)) {
                    return true;
                }
            }
        }
    }
    return false;
}

static const char *orphan_target_sec(const PirLdInSec *s) {
    if (s->flags & LD_SEC_TLS)    return (s->flags & LD_SEC_NOBITS) ? ".tbss" : ".tdata";
    if (s->flags & LD_SEC_NOBITS) return ".bss";
    if (s->flags & LD_SEC_EXEC)   return ".text";
    if (s->flags & LD_SEC_WRITE)  return ".data";
    return ".rodata";
}

bool pir_ld_script_layout(PirLdCtx *ctx, PirLdScript *sc) {
    if (!ctx->entry_name && sc->entry_name) {
        ctx->entry_name = pir_ld_strdup(sc->entry_name);
    }

    /* Evaluate MEMORY regions */
    for (uint32_t i = 0u; i < sc->region_len; ++i) {
        ScMemRegion *r = &sc->regions[i];
        r->origin  = eval_expr(ctx, sc, r->origin_expr, 0u);
        r->length  = eval_expr(ctx, sc, r->length_expr, 0u);
        r->cur_vma = r->origin;
        r->cur_lma = r->origin;
    }

    /* Evaluate top-level PROVIDE / symbol assignments */
    for (uint32_t i = 0u; i < sc->top_assign_len; ++i) {
        const ScStmt *st = &sc->top_assigns[i];
        uint64_t v = eval_expr(ctx, sc, st->expr, 0u);
        pir_ld_define_linker_sym(ctx, st->sym_name, v, st->provide_only);
    }

    uint64_t dot = 0u;
    int64_t  cur_lma_delta = 0; /* tracks VMA - LMA offset after explicit AT(lma) */
    bool     have_lma_delta = false;

    for (uint32_t si = 0u; si < sc->stmt_len; ++si) {
        const ScStmt *st = &sc->stmts[si];
        if (st->kind == STMT_ASSIGN) {
            uint64_t v = eval_expr(ctx, sc, st->expr, dot);
            if (strcmp(st->sym_name, ".") == 0) {
                dot = v;
            } else {
                pir_ld_define_linker_sym(ctx, st->sym_name, v, st->provide_only);
            }
            continue;
        }

        /* STMT_OUTSEC */
        if (st->is_discard) {
            for (uint32_t ii = 0u; ii < st->item_len; ++ii) {
                const ScSecItem *it = &st->items[ii];
                if (it->kind != SITEM_INPUT_SEC) continue;
                for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
                    PirLdObj *o = &ctx->objs[oi];
                    for (uint32_t k = 0u; k < o->sec_len; ++k) {
                        PirLdInSec *s = &o->secs[k];
                        if (s->out_sec >= 0 || (s->flags & LD_SEC_DISCARD)) continue;
                        for (uint32_t p = 0u; p < it->pat_len; ++p) {
                            if (pir_ld_glob_match(it->patterns[p], s->name)) {
                                s->flags |= LD_SEC_DISCARD;
                                break;
                            }
                        }
                    }
                }
            }
            continue;
        }

        ScMemRegion *vreg = find_region(sc, st->vma_region);
        ScMemRegion *lreg = find_region(sc, st->lma_region);

        /* Determine initial VMA */
        uint64_t sec_vma;
        if (st->vma_expr) {
            sec_vma = eval_expr(ctx, sc, st->vma_expr, dot);
        } else if (vreg) {
            if (dot > vreg->cur_vma && dot >= vreg->origin &&
                dot <= vreg->origin + vreg->length) {
                sec_vma = dot;
            } else {
                sec_vma = vreg->cur_vma;
            }
        } else {
            sec_vma = dot;
        }

        uint64_t req_align = st->align_expr ? eval_expr(ctx, sc, st->align_expr, sec_vma) : 1u;
        if (req_align < 1u) req_align = 1u;

        /* Pre-scan max alignment of matching input sections & COMMON symbols */
        uint64_t max_in_align = req_align;
        for (uint32_t ii = 0u; ii < st->item_len; ++ii) {
            const ScSecItem *it = &st->items[ii];
            if (it->kind != SITEM_INPUT_SEC) continue;
            bool has_common = false;
            for (uint32_t p = 0u; p < it->pat_len; ++p) {
                if (strcmp(it->patterns[p], "COMMON") == 0) {
                    has_common = true;
                    break;
                }
            }
            if (has_common) {
                for (uint32_t gi = 0u; gi < ctx->global_len; ++gi) {
                    const PirLdGlobal *g = &ctx->globals[gi];
                    if (g->state == LD_G_COMMON && g->out_sec < 0 && g->common_align > max_in_align) {
                        max_in_align = g->common_align;
                    }
                }
            }
            for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
                PirLdObj *o = &ctx->objs[oi];
                for (uint32_t k = 0u; k < o->sec_len; ++k) {
                    PirLdInSec *s = &o->secs[k];
                    if (s->out_sec >= 0 || (s->flags & LD_SEC_DISCARD)) continue;
                    if ((s->flags & LD_SEC_ALLOC) == 0u) continue;
                    for (uint32_t p = 0u; p < it->pat_len; ++p) {
                        if (strcmp(it->patterns[p], "COMMON") != 0 &&
                            pir_ld_glob_match(it->patterns[p], s->name)) {
                            if (s->align > max_in_align) max_in_align = s->align;
                            break;
                        }
                    }
                }
            }
        }
        sec_vma = pir_align_up_u64(sec_vma, max_in_align);

        /* Determine LMA */
        uint64_t sec_lma;
        if (st->lma_expr) {
            sec_lma = eval_expr(ctx, sc, st->lma_expr, sec_vma);
            cur_lma_delta  = (int64_t)(sec_vma - sec_lma);
            have_lma_delta = true;
        } else if (lreg) {
            sec_lma = pir_align_up_u64(lreg->cur_lma, max_in_align);
        } else if (have_lma_delta) {
            sec_lma = sec_vma - (uint64_t)cur_lma_delta;
        } else {
            sec_lma = sec_vma;
        }

        uint32_t oflags = LD_SEC_ALLOC | (st->is_noload ? LD_SEC_NOBITS : 0u);
        if (strcmp(st->sec_name, ".tdata") == 0 || strcmp(st->sec_name, ".tbss") == 0) {
            oflags |= LD_SEC_TLS;
        }
        uint32_t osec_idx = pir_ld_add_out_sec(ctx, st->sec_name, NULL, oflags);
        PirLdOutSec *os = &ctx->out_secs[osec_idx];
        os->vaddr     = sec_vma;
        os->lma       = sec_lma;
        os->has_vaddr = true;
        os->has_lma   = true;
        os->align     = max_in_align;
        os->is_noload = st->is_noload;
        os->phdr_mask = st->phdr_mask;

        uint64_t sec_dot = sec_vma;
        for (uint32_t ii = 0u; ii < st->item_len; ++ii) {
            const ScSecItem *it = &st->items[ii];
            if (it->kind == SITEM_DOT_ADD) {
                uint64_t delta = eval_expr(ctx, sc, it->expr, sec_dot);
                (void)pir_ld_osec_append(os, NULL, delta, 1u, os->is_noload);
                sec_dot = sec_vma + os->len;
                continue;
            }
            if (it->kind == SITEM_ASSIGN) {
                uint64_t val = eval_expr(ctx, sc, it->expr, sec_dot);
                if (strcmp(it->sym_name, ".") == 0) {
                    if (val > sec_dot) {
                        (void)pir_ld_osec_append(os, NULL, val - sec_dot, 1u, os->is_noload);
                    }
                    sec_dot = sec_vma + os->len;
                } else {
                    pir_ld_define_linker_sym(ctx, it->sym_name, val, it->provide_only);
                }
                continue;
            }
            /* SITEM_INPUT_SEC: match all patterns in order across objects */
            for (uint32_t p = 0u; p < it->pat_len; ++p) {
                if (strcmp(it->patterns[p], "COMMON") == 0) {
                    place_commons_into(ctx, osec_idx, sec_vma);
                    sec_dot = sec_vma + os->len;
                    continue;
                }
                for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
                    PirLdObj *o = &ctx->objs[oi];
                    for (uint32_t k = 0u; k < o->sec_len; ++k) {
                        PirLdInSec *s = &o->secs[k];
                        if (s->out_sec >= 0 || (s->flags & LD_SEC_DISCARD)) continue;
                        if ((s->flags & LD_SEC_ALLOC) == 0u) continue;
                        if (!pir_ld_glob_match(it->patterns[p], s->name)) continue;

                        uint64_t in_al = s->align > 0u ? s->align : 1u;
                        bool nobits = os->is_noload || ((s->flags & LD_SEC_NOBITS) != 0u);
                        uint64_t off = pir_ld_osec_append(os, nobits ? NULL : s->data,
                                                          s->size, in_al, os->is_noload);
                        s->out_sec = (int32_t)osec_idx;
                        s->out_off = off;
                        s->vaddr   = sec_vma + off;
                        s->lma     = sec_lma + off;
                        os->flags |= (s->flags & (LD_SEC_WRITE | LD_SEC_EXEC | LD_SEC_TLS));
                        sec_dot    = sec_vma + os->len;
                    }
                }
            }
        }

        /* Place orphan allocatable input sections whose class matches this output section
         * BEFORE advancing dot / region cursors so subsequent sections & __heap_start never collide. */
        if (strcmp(st->sec_name, ".text") == 0 || strcmp(st->sec_name, ".rodata") == 0 ||
            strcmp(st->sec_name, ".data") == 0 || strcmp(st->sec_name, ".bss") == 0 ||
            strcmp(st->sec_name, ".tdata") == 0 || strcmp(st->sec_name, ".tbss") == 0) {
            for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
                PirLdObj *o = &ctx->objs[oi];
                for (uint32_t k = 0u; k < o->sec_len; ++k) {
                    PirLdInSec *s = &o->secs[k];
                    if (s->out_sec >= 0 || (s->flags & LD_SEC_DISCARD)) continue;
                    if ((s->flags & LD_SEC_ALLOC) == 0u || s->size == 0u) continue;
                    if (strcmp(orphan_target_sec(s), st->sec_name) != 0) continue;
                    if (script_matches_any_rule(sc, s->name)) continue;

                    uint64_t in_al = s->align > 0u ? s->align : 1u;
                    bool nobits = os->is_noload || ((s->flags & LD_SEC_NOBITS) != 0u);
                    uint64_t off = pir_ld_osec_append(os, nobits ? NULL : s->data,
                                                      s->size, in_al, os->is_noload);
                    s->out_sec = (int32_t)osec_idx;
                    s->out_off = off;
                    s->vaddr   = sec_vma + off;
                    s->lma     = sec_lma + off;
                    os->flags |= (s->flags & (LD_SEC_WRITE | LD_SEC_EXEC | LD_SEC_TLS));
                }
            }
        }

        dot = sec_vma + os->len;
        if (vreg) {
            vreg->cur_vma = dot;
            if (!lreg && !st->lma_expr) {
                vreg->cur_lma = sec_lma + os->len;
            }
        }
        if (lreg) {
            lreg->cur_lma = sec_lma + os->len;
        }
    }

    return true;
}

const char *pir_ld_script_entry_name(const PirLdScript *sc) {
    return (sc && sc->entry_name && sc->entry_name[0]) ? sc->entry_name : NULL;
}

bool pir_ld_script_sec_is_kept(const PirLdScript *sc, const char *sec_name) {
    if (!sc || !sec_name) return false;
    for (uint32_t si = 0u; si < sc->stmt_len; ++si) {
        const ScStmt *st = &sc->stmts[si];
        if (st->kind != STMT_OUTSEC || st->is_discard) continue;
        for (uint32_t ii = 0u; ii < st->item_len; ++ii) {
            const ScSecItem *it = &st->items[ii];
            if (it->kind != SITEM_INPUT_SEC || !it->is_keep) continue;
            for (uint32_t p = 0u; p < it->pat_len; ++p) {
                if (strcmp(it->patterns[p], "COMMON") != 0 &&
                    pir_ld_glob_match(it->patterns[p], sec_name)) {
                    return true;
                }
            }
        }
    }
    return false;
}

bool pir_ld_script_has_phdrs(const PirLdScript *sc) {
    return sc && sc->phdr_len > 0u;
}

uint32_t pir_ld_script_phdr_count(const PirLdScript *sc) {
    return sc ? sc->phdr_len : 0u;
}

bool pir_ld_script_get_phdr(const PirLdScript *sc, uint32_t idx,
                            uint32_t *out_type, uint32_t *out_flags) {
    if (!sc || idx >= sc->phdr_len) return false;
    if (out_type)  *out_type  = sc->phdrs[idx].type;
    if (out_flags) *out_flags = sc->phdrs[idx].flags;
    return true;
}
