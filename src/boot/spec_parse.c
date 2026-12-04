/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "boot/boot.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Spec Lexer (for .pbl specification files)
 * ========================================================================= */

typedef enum {
    ST_EOF = 0,
    ST_IDENT,
    ST_INT,
    ST_FLOAT,
    ST_STR,
    ST_REGEX,     /* /.../ */
    ST_LBRACE,    /* { */
    ST_RBRACE,    /* } */
    ST_LPAREN,    /* ( */
    ST_RPAREN,    /* ) */
    ST_LBRACK,    /* [ */
    ST_RBRACK,    /* ] */
    ST_COMMA,     /* , */
    ST_SEMI,      /* ; */
    ST_COLON,     /* : */
    ST_COLONEQ,   /* := */
    ST_ARROW,     /* -> */
    ST_DOT,       /* . */
    ST_DOTDOT,    /* .. */
    ST_PIPE,      /* | */
    ST_OROR,      /* || */
    ST_AMP,       /* & */
    ST_ANDAND,    /* && */
    ST_BANG,      /* ! */
    ST_NE,        /* != */
    ST_EQ,        /* = */
    ST_EQEQ,      /* == */
    ST_LT,        /* < */
    ST_LE,        /* <= */
    ST_GT,        /* > */
    ST_GE,        /* >= */
    ST_PLUS,      /* + */
    ST_PLUSEQ,    /* += */
    ST_MINUS,     /* - */
    ST_MINUSEQ,   /* -= */
    ST_STAR,      /* * */
    ST_STAREQ,    /* *= */
    ST_SLASH,     /* / */
    ST_SLASHEQ,   /* /= */
    ST_PERCENT,   /* % */
    ST_PERCENTEQ, /* %= */
    ST_QMARK,     /* ? */
    ST_QMARKQMARK,/* ?? */
    ST_AT         /* @ */
} SpecTokKind;

typedef struct {
    SpecTokKind kind;
    const char *text;
    size_t      len;
    int64_t     ival;
    double      fval;
    uint32_t    line;
    bool        newline_before;
} SpecTok;

typedef struct {
    BootSpec   *spec;
    PirArena   *arena;
    const char *path;
    const char *src;
    size_t      pos;
    size_t      len;
    uint32_t    line;
    SpecTok     cur;
    bool        has_cur;
    bool        allow_regex;
    bool        failed;
    char       *err;
    size_t      err_cap;
} SpecParser;

static void sp_error(SpecParser *sp, const char *msg) {
    if (sp->failed) return;
    sp->failed = true;
    snprintf(sp->err, sp->err_cap, "%s:%u: %s",
             sp->path ? sp->path : "<spec>", sp->line, msg);
}

static void sp_skip_ws(SpecParser *sp, bool *saw_nl) {
    *saw_nl = false;
    while (sp->pos < sp->len) {
        char c = sp->src[sp->pos];
        if (c == '\n') {
            *saw_nl = true;
            sp->line++;
            sp->pos++;
        } else if (c == ' ' || c == '\t' || c == '\r') {
            sp->pos++;
        } else if (c == '/' && sp->pos + 1u < sp->len && sp->src[sp->pos + 1u] == '/') {
            sp->pos += 2u;
            while (sp->pos < sp->len && sp->src[sp->pos] != '\n') sp->pos++;
        } else {
            break;
        }
    }
}

static char *sp_unescape_str(PirArena *arena, const char *s, size_t len, size_t *out_len) {
    BootStrBuf sb;
    boot_sb_init(&sb);
    for (size_t i = 0u; i < len; ++i) {
        if (s[i] == '\\' && i + 1u < len) {
            i++;
            switch (s[i]) {
            case 'n':  boot_sb_append_c(&sb, '\n'); break;
            case 'r':  boot_sb_append_c(&sb, '\r'); break;
            case 't':  boot_sb_append_c(&sb, '\t'); break;
            case 'f':  boot_sb_append_c(&sb, '\f'); break;
            case 'v':  boot_sb_append_c(&sb, '\v'); break;
            case '0':  boot_sb_append_c(&sb, '\0'); break;
            case '\\': boot_sb_append_c(&sb, '\\'); break;
            case '"':  boot_sb_append_c(&sb, '"');  break;
            case '$':  boot_sb_append(&sb, "\\$");  break; /* preserve escaped \$ for interp */
            default:   boot_sb_append_c(&sb, s[i]); break;
            }
        } else {
            boot_sb_append_c(&sb, s[i]);
        }
    }
    if (out_len) *out_len = sb.len;
    char *res = pir_arena_strndup(arena, sb.data ? sb.data : "", sb.len);
    boot_sb_free(&sb);
    return res;
}

static void sp_next_tok(SpecParser *sp) {
    bool nl = false;
    sp_skip_ws(sp, &nl);
    sp->cur.newline_before = nl;
    sp->cur.line           = sp->line;
    sp->cur.ival           = 0;
    sp->cur.fval           = 0.0;
    sp->has_cur            = true;

    if (sp->pos >= sp->len) {
        sp->cur.kind = ST_EOF;
        sp->cur.text = "";
        sp->cur.len  = 0u;
        return;
    }

    const char *p = sp->src + sp->pos;
    char c = p[0];
    char n = (sp->pos + 1u < sp->len) ? p[1] : '\0';

    /* Regex literal (only when lexer expects one) */
    if (c == '/' && sp->allow_regex) {
        size_t start = sp->pos + 1u;
        sp->pos++;
        while (sp->pos < sp->len && sp->src[sp->pos] != '/') {
            if (sp->src[sp->pos] == '\\' && sp->pos + 1u < sp->len) {
                sp->pos += 2u;
            } else {
                if (sp->src[sp->pos] == '\n') sp->line++;
                sp->pos++;
            }
        }
        if (sp->pos >= sp->len) {
            sp_error(sp, "unterminated regex literal");
            sp->cur.kind = ST_EOF;
            return;
        }
        size_t rlen = sp->pos - start;
        sp->pos++; /* consume closing / */
        sp->cur.kind = ST_REGEX;
        sp->cur.text = pir_arena_strndup(sp->arena, sp->src + start, rlen);
        sp->cur.len  = rlen;
        return;
    }

    /* String literal */
    if (c == '"') {
        size_t start = sp->pos + 1u;
        sp->pos++;
        while (sp->pos < sp->len && sp->src[sp->pos] != '"') {
            if (sp->src[sp->pos] == '\\' && sp->pos + 1u < sp->len) {
                sp->pos += 2u;
            } else {
                if (sp->src[sp->pos] == '\n') sp->line++;
                sp->pos++;
            }
        }
        if (sp->pos >= sp->len) {
            sp_error(sp, "unterminated string literal");
            sp->cur.kind = ST_EOF;
            return;
        }
        size_t slen = sp->pos - start;
        sp->pos++; /* closing " */
        sp->cur.kind = ST_STR;
        size_t ulen = 0u;
        sp->cur.text = sp_unescape_str(sp->arena, sp->src + start, slen, &ulen);
        sp->cur.len  = ulen;
        return;
    }

    /* Identifier (including $lhs / $rhs / $op) */
    if (isalpha((unsigned char)c) || c == '_' || c == '$') {
        size_t start = sp->pos++;
        while (sp->pos < sp->len &&
               (isalnum((unsigned char)sp->src[sp->pos]) || sp->src[sp->pos] == '_')) {
            sp->pos++;
        }
        size_t ilen = sp->pos - start;
        sp->cur.kind = ST_IDENT;
        sp->cur.text = pir_arena_strndup(sp->arena, sp->src + start, ilen);
        sp->cur.len  = ilen;
        return;
    }

    /* Number */
    if (isdigit((unsigned char)c)) {
        size_t start = sp->pos;
        if (c == '0' && (n == 'x' || n == 'X')) {
            sp->pos += 2u;
            while (sp->pos < sp->len && isxdigit((unsigned char)sp->src[sp->pos])) sp->pos++;
            char *txt = pir_arena_strndup(sp->arena, sp->src + start, sp->pos - start);
            sp->cur.kind = ST_INT;
            sp->cur.text = txt;
            sp->cur.len  = sp->pos - start;
            sp->cur.ival = (int64_t)strtoull(txt, NULL, 16);
            return;
        }
        while (sp->pos < sp->len && isdigit((unsigned char)sp->src[sp->pos])) sp->pos++;
        bool is_flt = false;
        if (sp->pos + 1u < sp->len && sp->src[sp->pos] == '.' &&
            isdigit((unsigned char)sp->src[sp->pos + 1u])) {
            is_flt = true;
            sp->pos++;
            while (sp->pos < sp->len && isdigit((unsigned char)sp->src[sp->pos])) sp->pos++;
        }
        char *txt = pir_arena_strndup(sp->arena, sp->src + start, sp->pos - start);
        sp->cur.text = txt;
        sp->cur.len  = sp->pos - start;
        if (is_flt) {
            sp->cur.kind = ST_FLOAT;
            sp->cur.fval = strtod(txt, NULL);
        } else {
            sp->cur.kind = ST_INT;
            sp->cur.ival = strtoll(txt, NULL, 10);
        }
        return;
    }

    /* 2-char puncts */
    if (c == ':' && n == '=') { sp->pos += 2u; sp->cur.kind = ST_COLONEQ; sp->cur.text = ":="; sp->cur.len = 2u; return; }
    if (c == '-' && n == '>') { sp->pos += 2u; sp->cur.kind = ST_ARROW;   sp->cur.text = "->"; sp->cur.len = 2u; return; }
    if (c == '.' && n == '.') { sp->pos += 2u; sp->cur.kind = ST_DOTDOT;  sp->cur.text = ".."; sp->cur.len = 2u; return; }
    if (c == '|' && n == '|') { sp->pos += 2u; sp->cur.kind = ST_OROR;    sp->cur.text = "||"; sp->cur.len = 2u; return; }
    if (c == '&' && n == '&') { sp->pos += 2u; sp->cur.kind = ST_ANDAND;  sp->cur.text = "&&"; sp->cur.len = 2u; return; }
    if (c == '!' && n == '=') { sp->pos += 2u; sp->cur.kind = ST_NE;      sp->cur.text = "!="; sp->cur.len = 2u; return; }
    if (c == '=' && n == '=') { sp->pos += 2u; sp->cur.kind = ST_EQEQ;    sp->cur.text = "=="; sp->cur.len = 2u; return; }
    if (c == '<' && n == '=') { sp->pos += 2u; sp->cur.kind = ST_LE;      sp->cur.text = "<="; sp->cur.len = 2u; return; }
    if (c == '>' && n == '=') { sp->pos += 2u; sp->cur.kind = ST_GE;      sp->cur.text = ">="; sp->cur.len = 2u; return; }
    if (c == '+' && n == '=') { sp->pos += 2u; sp->cur.kind = ST_PLUSEQ;     sp->cur.text = "+="; sp->cur.len = 2u; return; }
    if (c == '-' && n == '=') { sp->pos += 2u; sp->cur.kind = ST_MINUSEQ;    sp->cur.text = "-="; sp->cur.len = 2u; return; }
    if (c == '*' && n == '=') { sp->pos += 2u; sp->cur.kind = ST_STAREQ;     sp->cur.text = "*="; sp->cur.len = 2u; return; }
    if (c == '/' && n == '=') { sp->pos += 2u; sp->cur.kind = ST_SLASHEQ;    sp->cur.text = "/="; sp->cur.len = 2u; return; }
    if (c == '%' && n == '=') { sp->pos += 2u; sp->cur.kind = ST_PERCENTEQ;  sp->cur.text = "%="; sp->cur.len = 2u; return; }
    if (c == '?' && n == '?') { sp->pos += 2u; sp->cur.kind = ST_QMARKQMARK; sp->cur.text = "??"; sp->cur.len = 2u; return; }

    /* 1-char puncts */
    sp->pos++;
    sp->cur.len = 1u;
    switch (c) {
    case '{': sp->cur.kind = ST_LBRACE;  sp->cur.text = "{"; return;
    case '}': sp->cur.kind = ST_RBRACE;  sp->cur.text = "}"; return;
    case '(': sp->cur.kind = ST_LPAREN;  sp->cur.text = "("; return;
    case ')': sp->cur.kind = ST_RPAREN;  sp->cur.text = ")"; return;
    case '[': sp->cur.kind = ST_LBRACK;  sp->cur.text = "["; return;
    case ']': sp->cur.kind = ST_RBRACK;  sp->cur.text = "]"; return;
    case ',': sp->cur.kind = ST_COMMA;   sp->cur.text = ","; return;
    case ';': sp->cur.kind = ST_SEMI;    sp->cur.text = ";"; return;
    case ':': sp->cur.kind = ST_COLON;   sp->cur.text = ":"; return;
    case '.': sp->cur.kind = ST_DOT;     sp->cur.text = "."; return;
    case '|': sp->cur.kind = ST_PIPE;    sp->cur.text = "|"; return;
    case '&': sp->cur.kind = ST_AMP;     sp->cur.text = "&"; return;
    case '!': sp->cur.kind = ST_BANG;    sp->cur.text = "!"; return;
    case '=': sp->cur.kind = ST_EQ;      sp->cur.text = "="; return;
    case '<': sp->cur.kind = ST_LT;      sp->cur.text = "<"; return;
    case '>': sp->cur.kind = ST_GT;      sp->cur.text = ">"; return;
    case '+': sp->cur.kind = ST_PLUS;    sp->cur.text = "+"; return;
    case '-': sp->cur.kind = ST_MINUS;   sp->cur.text = "-"; return;
    case '*': sp->cur.kind = ST_STAR;    sp->cur.text = "*"; return;
    case '/': sp->cur.kind = ST_SLASH;   sp->cur.text = "/"; return;
    case '%': sp->cur.kind = ST_PERCENT; sp->cur.text = "%"; return;
    case '?': sp->cur.kind = ST_QMARK;   sp->cur.text = "?"; return;
    case '@': sp->cur.kind = ST_AT;      sp->cur.text = "@"; return;
    default: {
        char buf[64];
        snprintf(buf, sizeof(buf), "unexpected character '%c' in spec", c);
        sp_error(sp, buf);
        sp->cur.kind = ST_EOF;
        sp->cur.text = "";
        return;
    }
    }
}

static SpecTok *sp_peek(SpecParser *sp) {
    if (!sp->has_cur) sp_next_tok(sp);
    return &sp->cur;
}

static void sp_bump(SpecParser *sp) {
    sp->has_cur = false;
}

static bool sp_is_kw(SpecParser *sp, const char *kw) {
    SpecTok *t = sp_peek(sp);
    return t->kind == ST_IDENT && strcmp(t->text, kw) == 0;
}

static bool sp_eat(SpecParser *sp, SpecTokKind k) {
    if (sp_peek(sp)->kind == k) {
        sp_bump(sp);
        return true;
    }
    return false;
}

static bool sp_eat_kw(SpecParser *sp, const char *kw) {
    if (sp_is_kw(sp, kw)) {
        sp_bump(sp);
        return true;
    }
    return false;
}

static bool sp_expect(SpecParser *sp, SpecTokKind k, const char *what) {
    if (sp_eat(sp, k)) return true;
    char buf[128];
    snprintf(buf, sizeof(buf), "expected %s, got '%s'", what, sp_peek(sp)->text);
    sp_error(sp, buf);
    return false;
}

static const char *sp_expect_ident(SpecParser *sp, const char *what) {
    SpecTok *t = sp_peek(sp);
    if (t->kind != ST_IDENT) {
        char buf[128];
        snprintf(buf, sizeof(buf), "expected %s, got '%s'", what, t->text);
        sp_error(sp, buf);
        return "";
    }
    const char *s = t->text;
    sp_bump(sp);
    return s;
}

static const char *sp_expect_str(SpecParser *sp, const char *what) {
    SpecTok *t = sp_peek(sp);
    if (t->kind != ST_STR) {
        char buf[128];
        snprintf(buf, sizeof(buf), "expected %s string, got '%s'", what, t->text);
        sp_error(sp, buf);
        return "";
    }
    const char *s = t->text;
    sp_bump(sp);
    return s;
}

/* Peek ahead without disturbing parser state */
static SpecTok sp_peek2(SpecParser *sp) {
    SpecTok saved_cur = sp->cur;
    bool    saved_has = sp->has_cur;
    size_t  saved_pos = sp->pos;
    uint32_t saved_ln = sp->line;

    (void)sp_peek(sp);
    sp->has_cur = false;
    SpecTok second = *sp_peek(sp);

    sp->cur     = saved_cur;
    sp->has_cur = saved_has;
    sp->pos     = saved_pos;
    sp->line    = saved_ln;
    return second;
}

/* Scan raw balanced `{ ... }` for `pir { ... }` / `pir_module { ... }` */
static const char *sp_scan_raw_braces(SpecParser *sp, size_t *out_len) {
    if (!sp_expect(sp, ST_LBRACE, "'{'")) {
        if (out_len) *out_len = 0u;
        return "";
    }
    /* sp->pos is right after '{' (since sp_expect consumed ST_LBRACE and set has_cur=false) */
    size_t start = sp->pos;
    int depth = 1;
    while (sp->pos < sp->len && depth > 0) {
        char c = sp->src[sp->pos];
        if (c == '\n') {
            sp->line++;
            sp->pos++;
        } else if (c == '"') {
            sp->pos++;
            while (sp->pos < sp->len && sp->src[sp->pos] != '"') {
                if (sp->src[sp->pos] == '\\' && sp->pos + 1u < sp->len) {
                    sp->pos += 2u;
                } else {
                    if (sp->src[sp->pos] == '\n') sp->line++;
                    sp->pos++;
                }
            }
            if (sp->pos < sp->len) sp->pos++;
        } else if (c == '$' && sp->pos + 1u < sp->len && sp->src[sp->pos + 1u] == '(') {
            sp->pos += 2u;
            int pdepth = 1;
            while (sp->pos < sp->len && pdepth > 0) {
                char pc = sp->src[sp->pos++];
                if (pc == '\n') sp->line++;
                else if (pc == '(') pdepth++;
                else if (pc == ')') pdepth--;
                else if (pc == '"') {
                    while (sp->pos < sp->len && sp->src[sp->pos] != '"') {
                        if (sp->src[sp->pos] == '\\' && sp->pos + 1u < sp->len) sp->pos += 2u;
                        else { if (sp->src[sp->pos] == '\n') sp->line++; sp->pos++; }
                    }
                    if (sp->pos < sp->len) sp->pos++;
                }
            }
        } else if (c == '{') {
            depth++;
            sp->pos++;
        } else if (c == '}') {
            depth--;
            if (depth == 0) break;
            sp->pos++;
        } else {
            sp->pos++;
        }
    }
    if (depth != 0) {
        sp_error(sp, "unterminated pir { ... } block");
        if (out_len) *out_len = 0u;
        return "";
    }
    size_t rlen = sp->pos - start;
    sp->pos++; /* consume closing '}' */
    sp->has_cur = false;
    if (out_len) *out_len = rlen;
    return pir_arena_strndup(sp->arena, sp->src + start, rlen);
}

/* =========================================================================
 * Pattern, Expression, and Statement Parsing
 * ========================================================================= */

static BootExpr *sp_parse_expr(SpecParser *sp);
static BootExpr *sp_parse_block_expr(SpecParser *sp);
static BootPat  *sp_parse_pat(SpecParser *sp);

/* Pre-compile string / pir { ... } templates containing $(...) or \$ once at parse time */
static BootTmpl *sp_compile_tmpl(SpecParser *sp, const char *raw, size_t raw_len, uint32_t line) {
    PIR_VEC(BootTmplPart) parts = {0};
    BootStrBuf lit;
    boot_sb_init(&lit);

    size_t i = 0u;
    while (i < raw_len) {
        if (raw[i] == '\\' && i + 1u < raw_len && raw[i + 1u] == '$') {
            boot_sb_append_c(&lit, '$');
            i += 2u;
        } else if (raw[i] == '$' && i + 1u < raw_len && raw[i + 1u] == '(') {
            if (lit.len > 0u) {
                BootTmplPart pt;
                pt.lit     = pir_arena_strndup(sp->arena, lit.data, lit.len);
                pt.lit_len = (uint32_t)lit.len;
                pt.expr    = NULL;
                PIR_VEC_PUSH(&parts, pt);
                boot_sb_clear(&lit);
            }
            i += 2u;
            size_t es = i;
            int depth = 1;
            while (i < raw_len && depth > 0) {
                char c = raw[i];
                if (c == '(') depth++;
                else if (c == ')') {
                    depth--;
                    if (depth == 0) break;
                } else if (c == '"') {
                    i++;
                    while (i < raw_len && raw[i] != '"') {
                        if (raw[i] == '\\' && i + 1u < raw_len) i += 2u;
                        else i++;
                    }
                }
                if (i < raw_len) i++;
            }
            if (depth != 0) {
                boot_sb_free(&lit);
                PIR_VEC_FREE(&parts);
                sp_error(sp, "unterminated $(...) interpolation");
                return NULL;
            }
            size_t elen = i - es;
            i++; /* consume ')' */

            SpecParser sub;
            memset(&sub, 0, sizeof(sub));
            sub.spec    = sp->spec;
            sub.arena   = sp->arena;
            sub.path    = sp->path;
            sub.src     = raw + es;
            sub.len     = elen;
            sub.line    = line;
            sub.err     = sp->err;
            sub.err_cap = sp->err_cap;
            BootExpr *e = sp_parse_expr(&sub);
            if (sub.failed || !e) {
                sp->failed = true;
                boot_sb_free(&lit);
                PIR_VEC_FREE(&parts);
                return NULL;
            }
            BootTmplPart pt;
            pt.lit     = NULL;
            pt.lit_len = 0u;
            pt.expr    = e;
            PIR_VEC_PUSH(&parts, pt);
        } else {
            boot_sb_append_c(&lit, raw[i++]);
        }
    }
    if (lit.len > 0u) {
        BootTmplPart pt;
        pt.lit     = pir_arena_strndup(sp->arena, lit.data, lit.len);
        pt.lit_len = (uint32_t)lit.len;
        pt.expr    = NULL;
        PIR_VEC_PUSH(&parts, pt);
    }
    boot_sb_free(&lit);

    BootTmpl *t = PIR_ARENA_NEW(sp->arena, BootTmpl);
    t->count = parts.len;
    t->parts = NULL;
    if (parts.len > 0u) {
        t->parts = PIR_ARENA_NEW_ARRAY(sp->arena, BootTmplPart, parts.len);
        memcpy(t->parts, parts.data, (size_t)parts.len * sizeof(BootTmplPart));
    }
    PIR_VEC_FREE(&parts);
    return t;
}

static BootExpr *new_expr(SpecParser *sp, BootExprKind k, uint32_t line) {
    BootExpr *e = PIR_ARENA_NEW(sp->arena, BootExpr);
    memset(e, 0, sizeof(*e));
    e->kind = k;
    e->line = line;
    return e;
}

static BootStmt *new_stmt(SpecParser *sp, BootStmtKind k, uint32_t line) {
    BootStmt *s = PIR_ARENA_NEW(sp->arena, BootStmt);
    memset(s, 0, sizeof(*s));
    s->kind = k;
    s->line = line;
    return s;
}

static BootPat *new_pat(SpecParser *sp, BootPatKind k) {
    BootPat *p = PIR_ARENA_NEW(sp->arena, BootPat);
    memset(p, 0, sizeof(*p));
    p->kind = k;
    return p;
}

static BootPat *sp_parse_pat_atom(SpecParser *sp) {
    SpecTok *t = sp_peek(sp);
    if (t->kind == ST_IDENT) {
        if (strcmp(t->text, "_") == 0) {
            sp_bump(sp);
            return new_pat(sp, BPAT_WILD);
        }
        if (strcmp(t->text, "nil") == 0) {
            sp_bump(sp);
            return new_pat(sp, BPAT_NIL);
        }
        if (strcmp(t->text, "true") == 0 || strcmp(t->text, "false") == 0) {
            BootPat *p = new_pat(sp, BPAT_BOOL);
            p->bval = (strcmp(t->text, "true") == 0);
            sp_bump(sp);
            return p;
        }
        const char *name = t->text;
        sp_bump(sp);
        if (sp_eat(sp, ST_AT)) {
            BootPat *sub = sp_parse_pat_atom(sp);
            if (sp->failed) return NULL;
            BootPat *p = new_pat(sp, BPAT_AS);
            p->name      = name;
            p->sub       = PIR_ARENA_NEW_ARRAY(sp->arena, BootPat *, 1u);
            p->sub[0]    = sub;
            p->sub_count = 1u;
            return p;
        }
        if (sp_eat(sp, ST_LPAREN)) {
            BootPat *p = new_pat(sp, BPAT_NODE);
            p->name = name;
            PIR_VEC(BootPat *) subs = {0};
            if (!sp_eat(sp, ST_RPAREN)) {
                for (;;) {
                    BootPat *sub = sp_parse_pat(sp);
                    if (sp->failed) { PIR_VEC_FREE(&subs); return NULL; }
                    PIR_VEC_PUSH(&subs, sub);
                    if (!sp_eat(sp, ST_COMMA)) break;
                    if (sp_peek(sp)->kind == ST_RPAREN) break;
                }
                sp_expect(sp, ST_RPAREN, "')'");
            }
            if (subs.len > 0u) {
                p->sub = PIR_ARENA_NEW_ARRAY(sp->arena, BootPat *, subs.len);
                memcpy(p->sub, subs.data, (size_t)subs.len * sizeof(BootPat *));
                p->sub_count = subs.len;
            }
            PIR_VEC_FREE(&subs);
            return p;
        }
        BootPat *p = new_pat(sp, BPAT_VAR);
        p->name = name;
        return p;
    }
    if (t->kind == ST_INT || t->kind == ST_MINUS) {
        int64_t sign = 1;
        if (t->kind == ST_MINUS) {
            sign = -1;
            sp_bump(sp);
            t = sp_peek(sp);
            if (t->kind != ST_INT) {
                sp_error(sp, "expected integer after '-' in pattern");
                return NULL;
            }
        }
        BootPat *p = new_pat(sp, BPAT_INT);
        p->ival = sign * t->ival;
        sp_bump(sp);
        return p;
    }
    if (t->kind == ST_STR) {
        BootPat *p = new_pat(sp, BPAT_STR);
        p->name = t->text;
        sp_bump(sp);
        return p;
    }
    if (sp_eat(sp, ST_LBRACK)) {
        BootPat *p = new_pat(sp, BPAT_LIST);
        PIR_VEC(BootPat *) subs = {0};
        if (!sp_eat(sp, ST_RBRACK)) {
            for (;;) {
                if (sp_eat(sp, ST_DOTDOT)) {
                    BootPat *rest = new_pat(sp, BPAT_VAR);
                    rest->name = sp_expect_ident(sp, "rest variable");
                    PIR_VEC_PUSH(&subs, rest);
                    p->has_rest = true;
                    break;
                }
                BootPat *sub = sp_parse_pat(sp);
                if (sp->failed) { PIR_VEC_FREE(&subs); return NULL; }
                PIR_VEC_PUSH(&subs, sub);
                if (!sp_eat(sp, ST_COMMA)) break;
                if (sp_peek(sp)->kind == ST_RBRACK) break;
            }
            sp_expect(sp, ST_RBRACK, "']'");
        }
        if (subs.len > 0u) {
            p->sub = PIR_ARENA_NEW_ARRAY(sp->arena, BootPat *, subs.len);
            memcpy(p->sub, subs.data, (size_t)subs.len * sizeof(BootPat *));
            p->sub_count = subs.len;
        }
        PIR_VEC_FREE(&subs);
        return p;
    }
    if (sp_eat(sp, ST_LBRACE)) {
        BootPat *p = new_pat(sp, BPAT_MAP);
        PIR_VEC(const char *) keys = {0};
        PIR_VEC(BootPat *)    subs = {0};
        if (!sp_eat(sp, ST_RBRACE)) {
            for (;;) {
                SpecTok *kt = sp_peek(sp);
                if (kt->kind != ST_IDENT && kt->kind != ST_STR) {
                    sp_error(sp, "expected map pattern key");
                    PIR_VEC_FREE(&keys);
                    PIR_VEC_FREE(&subs);
                    return NULL;
                }
                const char *k = kt->text;
                sp_bump(sp);
                BootPat *sub = NULL;
                if (sp_eat(sp, ST_COLON)) {
                    sub = sp_parse_pat(sp);
                } else {
                    /* Shorthand `{ kind, size }` binds `kind` and `size` */
                    sub = new_pat(sp, BPAT_VAR);
                    sub->name = k;
                }
                if (sp->failed) { PIR_VEC_FREE(&keys); PIR_VEC_FREE(&subs); return NULL; }
                PIR_VEC_PUSH(&keys, k);
                PIR_VEC_PUSH(&subs, sub);
                if (!sp_eat(sp, ST_COMMA)) break;
                if (sp_peek(sp)->kind == ST_RBRACE) break;
            }
            sp_expect(sp, ST_RBRACE, "'}'");
        }
        if (subs.len > 0u) {
            p->map_keys = PIR_ARENA_NEW_ARRAY(sp->arena, const char *, keys.len);
            memcpy(p->map_keys, keys.data, (size_t)keys.len * sizeof(const char *));
            p->sub = PIR_ARENA_NEW_ARRAY(sp->arena, BootPat *, subs.len);
            memcpy(p->sub, subs.data, (size_t)subs.len * sizeof(BootPat *));
            p->sub_count = subs.len;
        }
        PIR_VEC_FREE(&keys);
        PIR_VEC_FREE(&subs);
        return p;
    }
    sp_error(sp, "expected pattern");
    return NULL;
}

static BootPat *sp_parse_pat(SpecParser *sp) {
    BootPat *first = sp_parse_pat_atom(sp);
    if (sp->failed || !first) return NULL;
    if (sp_peek(sp)->kind != ST_PIPE) return first;

    PIR_VEC(BootPat *) alts = {0};
    PIR_VEC_PUSH(&alts, first);
    while (sp_eat(sp, ST_PIPE)) {
        BootPat *next = sp_parse_pat_atom(sp);
        if (sp->failed) { PIR_VEC_FREE(&alts); return NULL; }
        PIR_VEC_PUSH(&alts, next);
    }
    BootPat *orp = new_pat(sp, BPAT_OR);
    orp->sub = PIR_ARENA_NEW_ARRAY(sp->arena, BootPat *, alts.len);
    memcpy(orp->sub, alts.data, (size_t)alts.len * sizeof(BootPat *));
    orp->sub_count = alts.len;
    PIR_VEC_FREE(&alts);
    return orp;
}

static bool sp_looks_like_map_lit(SpecParser *sp) {
    /* Current token is '{'. Empty `{}` or `{ key : ... }` -> map literal. */
    SpecTok t2 = sp_peek2(sp);
    if (t2.kind == ST_RBRACE) return true;
    if (t2.kind == ST_IDENT || t2.kind == ST_STR) {
        /* Peek 3rd token */
        SpecTok  sc = sp->cur;
        bool     sh = sp->has_cur;
        size_t   sp0 = sp->pos;
        uint32_t sl = sp->line;

        sp_bump(sp); /* consume { */
        (void)sp_peek(sp);
        sp_bump(sp); /* consume key */
        SpecTok t3 = *sp_peek(sp);

        sp->cur     = sc;
        sp->has_cur = sh;
        sp->pos     = sp0;
        sp->line    = sl;
        return t3.kind == ST_COLON;
    }
    return false;
}

static BootExpr *sp_parse_if_expr(SpecParser *sp) {
    uint32_t ln = sp_peek(sp)->line;
    sp_eat_kw(sp, "if");
    BootExpr *cond = sp_parse_expr(sp);
    BootExpr *then_b = sp_parse_block_expr(sp);
    BootExpr *else_b = NULL;
    if (sp_eat_kw(sp, "else")) {
        if (sp_is_kw(sp, "if")) {
            else_b = sp_parse_if_expr(sp);
        } else {
            else_b = sp_parse_block_expr(sp);
        }
    }
    BootExpr *e = new_expr(sp, BEXPR_IF, ln);
    e->u.op.lhs   = cond;
    e->u.op.rhs   = then_b;
    e->u.op.third = else_b;
    return e;
}

static BootExpr *sp_parse_atom(SpecParser *sp) {
    SpecTok *t = sp_peek(sp);
    uint32_t ln = t->line;

    if (t->kind == ST_INT) {
        BootExpr *e = new_expr(sp, BEXPR_INT, ln);
        e->u.i = t->ival;
        sp_bump(sp);
        return e;
    }
    if (t->kind == ST_FLOAT) {
        BootExpr *e = new_expr(sp, BEXPR_FLOAT, ln);
        e->u.f = t->fval;
        sp_bump(sp);
        return e;
    }
    if (t->kind == ST_STR) {
        BootExpr *e = new_expr(sp, BEXPR_STR, ln);
        const char *raw = t->text;
        size_t rlen = t->len;
        sp_bump(sp);
        e->u.str.s   = raw;
        e->u.str.len = (uint32_t)rlen;
        if (memchr(raw, '$', rlen) != NULL) {
            e->u.str.tmpl = sp_compile_tmpl(sp, raw, rlen, ln);
        }
        return e;
    }
    if (sp_eat(sp, ST_LPAREN)) {
        BootExpr *e = sp_parse_expr(sp);
        sp_expect(sp, ST_RPAREN, "')'");
        return e;
    }
    if (sp_eat(sp, ST_LBRACK)) {
        BootExpr *e = new_expr(sp, BEXPR_LIST, ln);
        PIR_VEC(BootExpr *) items = {0};
        if (!sp_eat(sp, ST_RBRACK)) {
            for (;;) {
                BootExpr *it = sp_parse_expr(sp);
                if (sp->failed) { PIR_VEC_FREE(&items); return NULL; }
                PIR_VEC_PUSH(&items, it);
                if (!sp_eat(sp, ST_COMMA)) break;
                if (sp_peek(sp)->kind == ST_RBRACK) break;
            }
            sp_expect(sp, ST_RBRACK, "']'");
        }
        if (items.len > 0u) {
            e->u.list.items = PIR_ARENA_NEW_ARRAY(sp->arena, BootExpr *, items.len);
            memcpy(e->u.list.items, items.data, (size_t)items.len * sizeof(BootExpr *));
            e->u.list.count = items.len;
        }
        PIR_VEC_FREE(&items);
        return e;
    }
    if (t->kind == ST_LBRACE) {
        if (sp_looks_like_map_lit(sp)) {
            sp_bump(sp); /* { */
            BootExpr *e = new_expr(sp, BEXPR_MAP, ln);
            PIR_VEC(BootMapLitItem) items = {0};
            if (!sp_eat(sp, ST_RBRACE)) {
                for (;;) {
                    SpecTok *kt = sp_peek(sp);
                    if (kt->kind != ST_IDENT && kt->kind != ST_STR) {
                        sp_error(sp, "expected map key");
                        PIR_VEC_FREE(&items);
                        return NULL;
                    }
                    const char *k = kt->text;
                    sp_bump(sp);
                    sp_expect(sp, ST_COLON, "':'");
                    BootExpr *v = sp_parse_expr(sp);
                    if (sp->failed) { PIR_VEC_FREE(&items); return NULL; }
                    BootMapLitItem item = { k, v };
                    PIR_VEC_PUSH(&items, item);
                    if (!sp_eat(sp, ST_COMMA)) break;
                    if (sp_peek(sp)->kind == ST_RBRACE) break;
                }
                sp_expect(sp, ST_RBRACE, "'}'");
            }
            if (items.len > 0u) {
                e->u.map.items = PIR_ARENA_NEW_ARRAY(sp->arena, BootMapLitItem, items.len);
                memcpy(e->u.map.items, items.data, (size_t)items.len * sizeof(BootMapLitItem));
                e->u.map.count = items.len;
            }
            PIR_VEC_FREE(&items);
            return e;
        }
        return sp_parse_block_expr(sp);
    }
    if (t->kind == ST_IDENT) {
        if (strcmp(t->text, "nil") == 0)   { sp_bump(sp); return new_expr(sp, BEXPR_NIL, ln); }
        if (strcmp(t->text, "true") == 0)  { sp_bump(sp); BootExpr *e = new_expr(sp, BEXPR_BOOL, ln); e->u.b = true; return e; }
        if (strcmp(t->text, "false") == 0) { sp_bump(sp); BootExpr *e = new_expr(sp, BEXPR_BOOL, ln); e->u.b = false; return e; }
        if (strcmp(t->text, "if") == 0)    { return sp_parse_if_expr(sp); }
        if (strcmp(t->text, "match") == 0) {
            sp_bump(sp);
            BootExpr *scrut = sp_parse_expr(sp);
            sp_expect(sp, ST_LBRACE, "'{'");
            PIR_VEC(BootMatchArm) arms = {0};
            while (!sp->failed && sp_peek(sp)->kind != ST_RBRACE && sp_peek(sp)->kind != ST_EOF) {
                sp_eat(sp, ST_PIPE); /* optional leading | OCaml style */
                BootPat *pat = sp_parse_pat(sp);
                BootExpr *guard = NULL;
                if (sp_eat_kw(sp, "when")) guard = sp_parse_expr(sp);
                sp_expect(sp, ST_ARROW, "'->'");
                BootExpr *body = sp_parse_expr(sp);
                sp_eat(sp, ST_COMMA);
                sp_eat(sp, ST_SEMI);
                BootMatchArm arm = { pat, guard, body };
                PIR_VEC_PUSH(&arms, arm);
            }
            sp_expect(sp, ST_RBRACE, "'}'");
            BootExpr *e = new_expr(sp, BEXPR_MATCH, ln);
            e->u.match.scrut = scrut;
            if (arms.len > 0u) {
                e->u.match.arms = PIR_ARENA_NEW_ARRAY(sp->arena, BootMatchArm, arms.len);
                memcpy(e->u.match.arms, arms.data, (size_t)arms.len * sizeof(BootMatchArm));
                e->u.match.arm_count = arms.len;
            }
            PIR_VEC_FREE(&arms);
            return e;
        }
        const char *name = t->text;
        sp_bump(sp);
        if (sp_peek(sp)->kind == ST_LPAREN && !sp_peek(sp)->newline_before) {
            sp_bump(sp);
            PIR_VEC(BootExpr *) args = {0};
            if (!sp_eat(sp, ST_RPAREN)) {
                for (;;) {
                    BootExpr *a = sp_parse_expr(sp);
                    if (sp->failed) { PIR_VEC_FREE(&args); return NULL; }
                    PIR_VEC_PUSH(&args, a);
                    if (!sp_eat(sp, ST_COMMA)) break;
                    if (sp_peek(sp)->kind == ST_RPAREN) break;
                }
                sp_expect(sp, ST_RPAREN, "')'");
            }
            bool is_node = (name[0] >= 'A' && name[0] <= 'Z');
            BootExpr *e = new_expr(sp, is_node ? BEXPR_NODE : BEXPR_CALL, ln);
            e->u.call.name = name;
            if (args.len > 0u) {
                e->u.call.args = PIR_ARENA_NEW_ARRAY(sp->arena, BootExpr *, args.len);
                memcpy(e->u.call.args, args.data, (size_t)args.len * sizeof(BootExpr *));
                e->u.call.arg_count = args.len;
            }
            PIR_VEC_FREE(&args);
            return e;
        }
        BootExpr *e = new_expr(sp, BEXPR_VAR, ln);
        e->u.s = name;
        return e;
    }

    char buf[128];
    snprintf(buf, sizeof(buf), "unexpected token '%s' in expression", t->text);
    sp_error(sp, buf);
    return NULL;
}

static BootExpr *sp_parse_postfix(SpecParser *sp) {
    BootExpr *e = sp_parse_atom(sp);
    while (!sp->failed && e) {
        SpecTok *t = sp_peek(sp);
        if (t->newline_before) break;
        if (sp_eat(sp, ST_LBRACK)) {
            BootExpr *idx = sp_parse_expr(sp);
            sp_expect(sp, ST_RBRACK, "']'");
            BootExpr *n = new_expr(sp, BEXPR_INDEX, t->line);
            n->u.access.base = e;
            n->u.access.idx  = idx;
            e = n;
        } else if (sp_eat(sp, ST_DOT)) {
            const char *fld = sp_expect_ident(sp, "field name");
            BootExpr *n = new_expr(sp, BEXPR_FIELD, t->line);
            n->u.access.base  = e;
            n->u.access.field = fld;
            e = n;
        } else {
            break;
        }
    }
    return e;
}

static BootExpr *sp_parse_unary(SpecParser *sp) {
    SpecTok *t = sp_peek(sp);
    if (t->kind == ST_BANG || t->kind == ST_MINUS) {
        const char *op = t->text;
        uint32_t ln = t->line;
        sp_bump(sp);
        BootExpr *rhs = sp_parse_unary(sp);
        BootExpr *e = new_expr(sp, BEXPR_UNOP, ln);
        e->u.op.op  = op;
        e->u.op.lhs = rhs;
        return e;
    }
    return sp_parse_postfix(sp);
}

static int binop_prec(SpecTokKind k) {
    if (k == ST_STAR || k == ST_SLASH || k == ST_PERCENT) return 50;
    if (k == ST_PLUS || k == ST_MINUS) return 40;
    if (k == ST_LT || k == ST_LE || k == ST_GT || k == ST_GE) return 30;
    if (k == ST_EQEQ || k == ST_NE) return 25;
    if (k == ST_ANDAND) return 15;
    if (k == ST_OROR) return 10;
    if (k == ST_QMARKQMARK) return 5;
    return -1;
}

static BootExpr *sp_parse_binop(SpecParser *sp, int min_prec) {
    BootExpr *lhs = sp_parse_unary(sp);
    while (!sp->failed && lhs) {
        SpecTok *t = sp_peek(sp);
        if (t->newline_before && t->kind == ST_MINUS) break; /* avoid `-x` on next line */
        int prec = binop_prec(t->kind);
        if (prec < min_prec) break;
        const char *op = t->text;
        uint32_t ln = t->line;
        sp_bump(sp);
        BootExpr *rhs = sp_parse_binop(sp, prec + 1);
        BootExpr *n = new_expr(sp, BEXPR_BINOP, ln);
        n->u.op.op  = op;
        n->u.op.lhs = lhs;
        n->u.op.rhs = rhs;
        lhs = n;
    }
    return lhs;
}

static BootExpr *sp_parse_expr(SpecParser *sp) {
    BootExpr *e = sp_parse_binop(sp, 1);
    if (!sp->failed && sp_peek(sp)->kind == ST_QMARK && !sp_peek(sp)->newline_before) {
        uint32_t ln = sp_peek(sp)->line;
        sp_bump(sp);
        BootExpr *t_e = sp_parse_expr(sp);
        sp_expect(sp, ST_COLON, "':'");
        BootExpr *f_e = sp_parse_expr(sp);
        BootExpr *ter = new_expr(sp, BEXPR_TERNARY, ln);
        ter->u.op.lhs   = e;
        ter->u.op.rhs   = t_e;
        ter->u.op.third = f_e;
        return ter;
    }
    return e;
}

static BootStmt *sp_parse_stmt(SpecParser *sp) {
    SpecTok *t = sp_peek(sp);
    uint32_t ln = t->line;

    if (sp_eat_kw(sp, "let")) {
        BootPat *pat = sp_parse_pat(sp);
        sp_expect(sp, ST_EQ, "'='");
        BootExpr *init = sp_parse_expr(sp);
        BootStmt *s = new_stmt(sp, BSTMT_LET, ln);
        s->u.let_s.pat  = pat;
        s->u.let_s.init = init;
        return s;
    }
    if (sp_eat_kw(sp, "return")) {
        BootStmt *s = new_stmt(sp, BSTMT_RETURN, ln);
        SpecTok *nt = sp_peek(sp);
        if (!nt->newline_before && nt->kind != ST_RBRACE && nt->kind != ST_SEMI && nt->kind != ST_EOF) {
            s->u.expr = sp_parse_expr(sp);
        }
        return s;
    }
    if (sp_eat_kw(sp, "break"))    return new_stmt(sp, BSTMT_BREAK, ln);
    if (sp_eat_kw(sp, "continue")) return new_stmt(sp, BSTMT_CONTINUE, ln);
    if (sp_eat_kw(sp, "while")) {
        BootExpr *cond = sp_parse_expr(sp);
        BootExpr *body = sp_parse_block_expr(sp);
        BootStmt *s = new_stmt(sp, BSTMT_WHILE, ln);
        s->u.while_s.cond = cond;
        s->u.while_s.body = body;
        return s;
    }
    if (sp_eat_kw(sp, "for")) {
        BootPat *pat  = sp_parse_pat(sp);
        BootPat *pat2 = NULL;
        if (sp_eat(sp, ST_COMMA)) {
            pat2 = sp_parse_pat(sp);
        }
        if (!sp_eat_kw(sp, "in")) sp_error(sp, "expected 'in' in for loop");
        BootExpr *iter     = sp_parse_expr(sp);
        BootExpr *iter_end = NULL;
        if (sp_eat(sp, ST_DOTDOT)) {
            iter_end = sp_parse_expr(sp);
        }
        BootExpr *body = sp_parse_block_expr(sp);
        BootStmt *s = new_stmt(sp, BSTMT_FOR, ln);
        s->u.for_s.pat      = pat;
        s->u.for_s.pat2     = pat2;
        s->u.for_s.iter     = iter;
        s->u.for_s.iter_end = iter_end;
        s->u.for_s.body     = body;
        return s;
    }
    if (sp_eat_kw(sp, "scope")) {
        BootStmt *s = new_stmt(sp, BSTMT_SCOPE, ln);
        s->u.expr = sp_parse_block_expr(sp);
        return s;
    }
    if (sp_eat_kw(sp, "with")) {
        if (!sp_eat_kw(sp, "ctx")) sp_error(sp, "expected 'ctx' after 'with'");
        sp_expect(sp, ST_LPAREN, "'('");
        PIR_VEC(BootMapLitItem) items = {0};
        if (!sp_eat(sp, ST_RPAREN)) {
            for (;;) {
                const char *k = sp_expect_ident(sp, "ctx key");
                sp_expect(sp, ST_COLON, "':'");
                BootExpr *v = sp_parse_expr(sp);
                if (sp->failed) { PIR_VEC_FREE(&items); return NULL; }
                BootMapLitItem it = { k, v };
                PIR_VEC_PUSH(&items, it);
                if (!sp_eat(sp, ST_COMMA)) break;
                if (sp_peek(sp)->kind == ST_RPAREN) break;
            }
            sp_expect(sp, ST_RPAREN, "')'");
        }
        BootExpr *body = sp_parse_block_expr(sp);
        BootStmt *s = new_stmt(sp, BSTMT_WITH_CTX, ln);
        if (items.len > 0u) {
            s->u.with_ctx.items = PIR_ARENA_NEW_ARRAY(sp->arena, BootMapLitItem, items.len);
            memcpy(s->u.with_ctx.items, items.data, (size_t)items.len * sizeof(BootMapLitItem));
            s->u.with_ctx.count = items.len;
        }
        s->u.with_ctx.body = body;
        PIR_VEC_FREE(&items);
        return s;
    }
    if (sp_is_kw(sp, "pir") && sp_peek2(sp).kind == ST_LBRACE) {
        sp_bump(sp);
        BootStmt *s = new_stmt(sp, BSTMT_PIR, ln);
        size_t rlen = 0u;
        const char *raw = sp_scan_raw_braces(sp, &rlen);
        s->u.pir_s.tmpl = sp_compile_tmpl(sp, raw, rlen, ln);
        return s;
    }
    if (sp_is_kw(sp, "pir_module") && sp_peek2(sp).kind == ST_LBRACE) {
        sp_bump(sp);
        BootStmt *s = new_stmt(sp, BSTMT_PIR_MODULE, ln);
        size_t rlen = 0u;
        const char *raw = sp_scan_raw_braces(sp, &rlen);
        s->u.pir_s.tmpl = sp_compile_tmpl(sp, raw, rlen, ln);
        return s;
    }
    if (sp_is_kw(sp, "pir_decl_once") && sp_peek2(sp).kind == ST_LPAREN) {
        sp_bump(sp);
        sp_expect(sp, ST_LPAREN, "'('");
        BootExpr *key = sp_parse_expr(sp);
        sp_expect(sp, ST_RPAREN, "')'");
        BootStmt *s = new_stmt(sp, BSTMT_PIR_DECL_ONCE, ln);
        s->u.pir_s.key  = key;
        size_t rlen = 0u;
        const char *raw = sp_scan_raw_braces(sp, &rlen);
        s->u.pir_s.tmpl = sp_compile_tmpl(sp, raw, rlen, ln);
        return s;
    }
    if (sp_is_kw(sp, "pir_func") && sp_peek2(sp).kind == ST_LPAREN) {
        sp_bump(sp);
        sp_expect(sp, ST_LPAREN, "'('");
        BootExpr *hdr = sp_parse_expr(sp);
        sp_expect(sp, ST_RPAREN, "')'");
        BootExpr *body = sp_parse_block_expr(sp);
        BootStmt *s = new_stmt(sp, BSTMT_PIR_FUNC, ln);
        s->u.pir_s.key  = hdr;
        s->u.pir_s.body = body;
        return s;
    }
    if (sp_is_kw(sp, "block") && sp_peek2(sp).kind == ST_LPAREN) {
        sp_bump(sp);
        sp_expect(sp, ST_LPAREN, "'('");
        BootExpr *lbl = sp_parse_expr(sp);
        sp_expect(sp, ST_RPAREN, "')'");
        BootExpr *body = sp_parse_block_expr(sp);
        BootStmt *s = new_stmt(sp, BSTMT_BLOCK_LBL, ln);
        s->u.pir_s.key  = lbl;
        s->u.pir_s.body = body;
        return s;
    }

    BootExpr *e = sp_parse_expr(sp);
    if (sp->failed) return NULL;

    SpecTok *nt = sp_peek(sp);
    if (!nt->newline_before &&
        (nt->kind == ST_EQ || nt->kind == ST_PLUSEQ || nt->kind == ST_MINUSEQ ||
         nt->kind == ST_STAREQ || nt->kind == ST_SLASHEQ || nt->kind == ST_PERCENTEQ)) {
        SpecTokKind ak = nt->kind;
        sp_bump(sp);
        BootExpr *rhs = sp_parse_expr(sp);
        if (ak != ST_EQ) {
            BootExpr *bin = new_expr(sp, BEXPR_BINOP, ln);
            bin->u.op.op  = (ak == ST_PLUSEQ)  ? "+" :
                            (ak == ST_MINUSEQ) ? "-" :
                            (ak == ST_STAREQ)  ? "*" :
                            (ak == ST_SLASHEQ) ? "/" : "%";
            bin->u.op.lhs = e;
            bin->u.op.rhs = rhs;
            rhs = bin;
        }
        BootStmt *s = new_stmt(sp, BSTMT_ASSIGN, ln);
        s->u.assign.target = e;
        s->u.assign.val    = rhs;
        return s;
    }

    BootStmt *s = new_stmt(sp, BSTMT_EXPR, ln);
    s->u.expr = e;
    return s;
}

static BootExpr *sp_parse_block_expr(SpecParser *sp) {
    uint32_t ln = sp_peek(sp)->line;
    sp_expect(sp, ST_LBRACE, "'{'");
    PIR_VEC(BootStmt *) stmts = {0};
    while (!sp->failed && sp_peek(sp)->kind != ST_RBRACE && sp_peek(sp)->kind != ST_EOF) {
        while (sp_eat(sp, ST_SEMI)) {}
        if (sp_peek(sp)->kind == ST_RBRACE) break;
        BootStmt *st = sp_parse_stmt(sp);
        if (sp->failed) break;
        PIR_VEC_PUSH(&stmts, st);
        sp_eat(sp, ST_SEMI);
    }
    sp_expect(sp, ST_RBRACE, "'}'");
    BootExpr *blk = new_expr(sp, BEXPR_BLOCK, ln);
    if (stmts.len > 0u) {
        blk->u.block.stmts = PIR_ARENA_NEW_ARRAY(sp->arena, BootStmt *, stmts.len);
        memcpy(blk->u.block.stmts, stmts.data, (size_t)stmts.len * sizeof(BootStmt *));
        blk->u.block.stmt_count = stmts.len;
    }
    PIR_VEC_FREE(&stmts);
    return blk;
}

/* =========================================================================
 * PEG + Pratt Grammar Parsing
 * ========================================================================= */

static PegExpr *new_peg(SpecParser *sp, PegKind k) {
    PegExpr *p = PIR_ARENA_NEW(&sp->spec->arena, PegExpr);
    memset(p, 0, sizeof(*p));
    p->kind     = k;
    p->rule_idx = -1;
    return p;
}

static PegExpr *sp_parse_peg_choice(SpecParser *sp);
static PegExpr *sp_parse_peg_seq_no_action(SpecParser *sp);

static PegExpr *sp_parse_pratt(SpecParser *sp) {
    sp_expect(sp, ST_LPAREN, "'('");
    PegExpr *atom = sp_parse_peg_choice(sp);
    sp_expect(sp, ST_RPAREN, "')'");
    sp_expect(sp, ST_LBRACE, "'{'");

    PIR_VEC(PrattClause) clauses = {0};
    while (!sp->failed && sp_peek(sp)->kind != ST_RBRACE && sp_peek(sp)->kind != ST_EOF) {
        PrattClause cl;
        memset(&cl, 0, sizeof(cl));
        const char *kw = sp_expect_ident(sp, "pratt clause (prefix/postfix/left/right/infix_left/infix_right)");
        if (sp->failed) break;

        SpecTok *pt = sp_peek(sp);
        if (pt->kind != ST_INT) {
            sp_error(sp, "expected integer precedence in pratt clause");
            break;
        }
        cl.prec = (int32_t)pt->ival;
        sp_bump(sp);
        sp_expect(sp, ST_COLON, "':'");

        if (strcmp(kw, "left") == 0 || strcmp(kw, "right") == 0) {
            cl.kind = (strcmp(kw, "left") == 0) ? PRATT_LEFT : PRATT_RIGHT;
            PIR_VEC(const char *) ops = {0};
            for (;;) {
                const char *op = sp_expect_str(sp, "operator");
                if (sp->failed) break;
                PIR_VEC_PUSH(&ops, op);
                if (!sp_eat(sp, ST_PIPE)) break;
            }
            if (ops.len > 0u) {
                cl.ops = PIR_ARENA_NEW_ARRAY(&sp->spec->arena, const char *, ops.len);
                memcpy(cl.ops, ops.data, (size_t)ops.len * sizeof(const char *));
                cl.op_count = ops.len;
            }
            PIR_VEC_FREE(&ops);
        } else if (strcmp(kw, "prefix") == 0) {
            /* Distinguish op-list `"-" | "!" -> ...` vs general PEG prefix */
            bool is_op_list = false;
            if (sp_peek(sp)->kind == ST_STR) {
                SpecTok t2 = sp_peek2(sp);
                if (t2.kind == ST_PIPE || t2.kind == ST_ARROW) is_op_list = true;
            }
            if (is_op_list) {
                cl.kind = PRATT_PREFIX_OP;
                PIR_VEC(const char *) ops = {0};
                for (;;) {
                    const char *op = sp_expect_str(sp, "prefix operator");
                    if (sp->failed) break;
                    PIR_VEC_PUSH(&ops, op);
                    if (!sp_eat(sp, ST_PIPE)) break;
                }
                if (ops.len > 0u) {
                    cl.ops = PIR_ARENA_NEW_ARRAY(&sp->spec->arena, const char *, ops.len);
                    memcpy(cl.ops, ops.data, (size_t)ops.len * sizeof(const char *));
                    cl.op_count = ops.len;
                }
                PIR_VEC_FREE(&ops);
            } else {
                cl.kind = PRATT_PREFIX_PEG;
                cl.peg  = sp_parse_peg_seq_no_action(sp);
            }
        } else if (strcmp(kw, "postfix") == 0) {
            cl.kind = PRATT_POSTFIX;
            cl.peg  = sp_parse_peg_seq_no_action(sp);
        } else if (strcmp(kw, "infix_left") == 0) {
            cl.kind = PRATT_INFIX_LEFT;
            cl.peg  = sp_parse_peg_seq_no_action(sp);
        } else if (strcmp(kw, "infix_right") == 0) {
            cl.kind = PRATT_INFIX_RIGHT;
            cl.peg  = sp_parse_peg_seq_no_action(sp);
        } else {
            sp_error(sp, "unknown pratt clause kind");
            break;
        }

        sp_expect(sp, ST_ARROW, "'->'");
        cl.action = sp_parse_expr(sp);
        sp_eat(sp, ST_SEMI);
        PIR_VEC_PUSH(&clauses, cl);
    }
    sp_expect(sp, ST_RBRACE, "'}'");

    PegExpr *pe = new_peg(sp, PEG_PRATT);
    pe->pratt_atom = atom;
    if (clauses.len > 0u) {
        pe->pratt_clauses = PIR_ARENA_NEW_ARRAY(&sp->spec->arena, PrattClause, clauses.len);
        memcpy(pe->pratt_clauses, clauses.data, (size_t)clauses.len * sizeof(PrattClause));
        pe->pratt_count = clauses.len;
    }
    PIR_VEC_FREE(&clauses);
    return pe;
}

static PegExpr *sp_parse_peg_primary(SpecParser *sp) {
    SpecTok *t = sp_peek(sp);
    if (t->kind == ST_STR) {
        PegExpr *p = new_peg(sp, PEG_LIT);
        p->text = t->text;
        sp_bump(sp);
        return p;
    }
    if (sp_eat(sp, ST_LPAREN)) {
        PegExpr *inner = sp_parse_peg_choice(sp);
        sp_expect(sp, ST_RPAREN, "')'");
        return inner;
    }
    if (t->kind == ST_IDENT) {
        if (strcmp(t->text, "pratt") == 0) {
            sp_bump(sp);
            return sp_parse_pratt(sp);
        }
        if (strcmp(t->text, "sep_by") == 0 || strcmp(t->text, "sep_by1") == 0 ||
            strcmp(t->text, "sep_end_by") == 0 || strcmp(t->text, "sep_end_by1") == 0) {
            bool allow_empty    = (strcmp(t->text, "sep_by") == 0 || strcmp(t->text, "sep_end_by") == 0);
            bool allow_trailing = (strcmp(t->text, "sep_end_by") == 0 || strcmp(t->text, "sep_end_by1") == 0);
            sp_bump(sp);
            sp_expect(sp, ST_LPAREN, "'('");
            PegExpr *item = sp_parse_peg_choice(sp);
            sp_expect(sp, ST_COMMA, "','");
            PegExpr *sep = sp_parse_peg_choice(sp);
            sp_expect(sp, ST_RPAREN, "')'");
            PegExpr *p = new_peg(sp, PEG_SEP_BY);
            p->subs = PIR_ARENA_NEW_ARRAY(&sp->spec->arena, PegExpr *, 2u);
            p->subs[0]        = item;
            p->subs[1]        = sep;
            p->sub_count      = 2u;
            p->allow_empty    = allow_empty;
            p->allow_trailing = allow_trailing;
            return p;
        }
        PegExpr *p = new_peg(sp, PEG_RULE);
        p->text = t->text;
        sp_bump(sp);
        if (!sp_peek(sp)->newline_before && sp_eat(sp, ST_AT)) {
            SpecTok *pt = sp_peek(sp);
            if (pt->kind != ST_INT) {
                sp_error(sp, "expected integer precedence after '@'");
                return NULL;
            }
            p->min_prec = (int32_t)pt->ival;
            sp_bump(sp);
        }
        return p;
    }
    sp_error(sp, "expected grammar expression");
    return NULL;
}

static PegExpr *sp_parse_peg_unary(SpecParser *sp) {
    if (sp_eat(sp, ST_AMP)) {
        PegExpr *sub = sp_parse_peg_unary(sp);
        PegExpr *p = new_peg(sp, PEG_AND);
        p->subs = PIR_ARENA_NEW_ARRAY(&sp->spec->arena, PegExpr *, 1u);
        p->subs[0] = sub; p->sub_count = 1u;
        return p;
    }
    if (sp_eat(sp, ST_BANG)) {
        PegExpr *sub = sp_parse_peg_unary(sp);
        PegExpr *p = new_peg(sp, PEG_NOT);
        p->subs = PIR_ARENA_NEW_ARRAY(&sp->spec->arena, PegExpr *, 1u);
        p->subs[0] = sub; p->sub_count = 1u;
        return p;
    }
    /* Optional bind `name:expr` */
    if (sp_peek(sp)->kind == ST_IDENT && sp_peek2(sp).kind == ST_COLON) {
        const char *bname = sp_peek(sp)->text;
        sp_bump(sp);
        sp_expect(sp, ST_COLON, "':'");
        PegExpr *sub = sp_parse_peg_unary(sp);
        PegExpr *p = new_peg(sp, PEG_BIND);
        p->text = bname;
        p->subs = PIR_ARENA_NEW_ARRAY(&sp->spec->arena, PegExpr *, 1u);
        p->subs[0] = sub; p->sub_count = 1u;
        return p;
    }
    PegExpr *p = sp_parse_peg_primary(sp);
    while (!sp->failed && p) {
        SpecTok *nt = sp_peek(sp);
        if (nt->newline_before) break;
        if (nt->kind == ST_QMARK || nt->kind == ST_STAR || nt->kind == ST_PLUS) {
            PegKind pk = (nt->kind == ST_QMARK) ? PEG_OPT :
                         (nt->kind == ST_STAR)  ? PEG_STAR : PEG_PLUS;
            sp_bump(sp);
            PegExpr *w = new_peg(sp, pk);
            w->subs = PIR_ARENA_NEW_ARRAY(&sp->spec->arena, PegExpr *, 1u);
            w->subs[0] = p; w->sub_count = 1u;
            p = w;
        } else {
            break;
        }
    }
    return p;
}

static bool sp_starts_peg_item(SpecParser *sp) {
    SpecTok *t = sp_peek(sp);
    if (t->kind == ST_STR || t->kind == ST_LPAREN || t->kind == ST_AMP || t->kind == ST_BANG) {
        return true;
    }
    if (t->kind == ST_IDENT) {
        /* Next grammar rule starts with `ident :=` */
        if (sp_peek2(sp).kind == ST_COLONEQ) return false;
        return true;
    }
    return false;
}

static PegExpr *sp_parse_peg_seq_no_action(SpecParser *sp) {
    PIR_VEC(PegExpr *) items = {0};
    while (!sp->failed && sp_starts_peg_item(sp)) {
        PegExpr *it = sp_parse_peg_unary(sp);
        if (sp->failed) break;
        PIR_VEC_PUSH(&items, it);
    }
    if (items.len == 0u) {
        sp_error(sp, "empty grammar sequence");
        PIR_VEC_FREE(&items);
        return NULL;
    }
    PegExpr *seq = new_peg(sp, PEG_SEQ);
    seq->subs = PIR_ARENA_NEW_ARRAY(&sp->spec->arena, PegExpr *, items.len);
    memcpy(seq->subs, items.data, (size_t)items.len * sizeof(PegExpr *));
    seq->sub_count = items.len;
    PIR_VEC_FREE(&items);
    return seq;
}

static PegExpr *sp_parse_peg_branch(SpecParser *sp) {
    PegExpr *seq = sp_parse_peg_seq_no_action(sp);
    if (sp->failed || !seq) return NULL;
    if (sp_eat(sp, ST_ARROW)) {
        seq->action = sp_parse_expr(sp);
    }
    return seq;
}

static PegExpr *sp_parse_peg_choice(SpecParser *sp) {
    PegExpr *first = sp_parse_peg_branch(sp);
    if (sp->failed || !first) return NULL;
    if (sp_peek(sp)->kind != ST_PIPE) return first;

    PIR_VEC(PegExpr *) alts = {0};
    PIR_VEC_PUSH(&alts, first);
    while (sp_eat(sp, ST_PIPE)) {
        PegExpr *alt = sp_parse_peg_branch(sp);
        if (sp->failed) break;
        PIR_VEC_PUSH(&alts, alt);
    }
    PegExpr *ch = new_peg(sp, PEG_CHOICE);
    ch->subs = PIR_ARENA_NEW_ARRAY(&sp->spec->arena, PegExpr *, alts.len);
    memcpy(ch->subs, alts.data, (size_t)alts.len * sizeof(PegExpr *));
    ch->sub_count = alts.len;
    PIR_VEC_FREE(&alts);
    return ch;
}

/* =========================================================================
 * Top-Level Sections
 * ========================================================================= */

static void sp_parse_ctx_items(SpecParser *sp, BootTokCtxItem **out_items, uint32_t *out_count) {
    sp_expect(sp, ST_LPAREN, "'('");
    PIR_VEC(BootTokCtxItem) items = {0};
    while (!sp->failed && sp_peek(sp)->kind != ST_RPAREN && sp_peek(sp)->kind != ST_EOF) {
        BootTokCtxItem it;
        memset(&it, 0, sizeof(it));
        if (sp_peek(sp)->kind == ST_STR) {
            it.kind = BCTX_LIT;
            it.text = sp_peek(sp)->text;
            sp_bump(sp);
        } else if (sp_peek(sp)->kind == ST_IDENT) {
            const char *id = sp_peek(sp)->text;
            sp_bump(sp);
            if (strcmp(id, "SOF") == 0) {
                it.kind = BCTX_SOF;
            } else if (strcmp(id, "NL") == 0) {
                it.kind = BCTX_NL;
            } else {
                it.kind = BCTX_TOKEN;
                it.text = id;
            }
        } else {
            sp_error(sp, "expected token name, SOF, NL, or string literal in after/not_after");
            break;
        }
        PIR_VEC_PUSH(&items, it);
        if (!sp_eat(sp, ST_COMMA)) break;
    }
    sp_expect(sp, ST_RPAREN, "')'");
    if (items.len > 0u) {
        uint32_t prev = *out_count;
        uint32_t total = prev + items.len;
        BootTokCtxItem *arr = PIR_ARENA_NEW_ARRAY(&sp->spec->arena, BootTokCtxItem, total);
        if (prev > 0u) memcpy(arr, *out_items, (size_t)prev * sizeof(BootTokCtxItem));
        memcpy(arr + prev, items.data, (size_t)items.len * sizeof(BootTokCtxItem));
        *out_items = arr;
        *out_count = total;
    }
    PIR_VEC_FREE(&items);
}

static RxNode *sp_parse_paren_regex(SpecParser *sp, const char *what) {
    sp_expect(sp, ST_LPAREN, "'('");
    sp->allow_regex = true;
    SpecTok *rt = sp_peek(sp);
    sp->allow_regex = false;
    if (rt->kind != ST_REGEX) {
        char buf[128];
        snprintf(buf, sizeof(buf), "expected /regex/ in %s(...)", what);
        sp_error(sp, buf);
        return NULL;
    }
    const char *rpat = rt->text;
    sp_bump(sp);
    sp_expect(sp, ST_RPAREN, "')'");
    RxNode *rx = boot_rx_compile(&sp->spec->arena, rpat, sp->err, sp->err_cap);
    if (!rx) sp->failed = true;
    return rx;
}

static void sp_parse_lexer_section(SpecParser *sp) {
    sp_expect(sp, ST_LBRACE, "'{'");
    while (!sp->failed && sp_peek(sp)->kind != ST_RBRACE && sp_peek(sp)->kind != ST_EOF) {
        if (sp_eat_kw(sp, "case_insensitive")) {
            if (sp_eat_kw(sp, "true")) sp->spec->lex.case_insensitive = true;
            else if (sp_eat_kw(sp, "false")) sp->spec->lex.case_insensitive = false;
            else sp_error(sp, "expected true or false after case_insensitive");
        } else if (sp_eat_kw(sp, "skip")) {
            BootSkipRule sr;
            memset(&sr, 0, sizeof(sr));
            sp->allow_regex = true;
            SpecTok *rt = sp_peek(sp);
            sp->allow_regex = false;
            if (rt->kind == ST_REGEX) {
                const char *rpat = rt->text;
                sp_bump(sp);
                sr.kind = SKIP_REGEX;
                sr.rx   = boot_rx_compile(&sp->spec->arena, rpat, sp->err, sp->err_cap);
                if (!sr.rx) { sp->failed = true; break; }
            } else if (sp_eat_kw(sp, "block") || sp_is_kw(sp, "nested")) {
                bool is_nested = sp_eat_kw(sp, "nested");
                sr.kind = is_nested ? SKIP_NESTED : SKIP_BLOCK;
                sp_expect(sp, ST_LPAREN, "'('");
                sr.open_str = sp_expect_str(sp, "comment open");
                sp_expect(sp, ST_COMMA, "','");
                const char *s2 = sp_expect_str(sp, "comment close");
                if (is_nested && sp_eat(sp, ST_COMMA)) {
                    sr.inner_open_str = s2;
                    sr.close_str      = sp_expect_str(sp, "comment close");
                } else {
                    sr.inner_open_str = sr.open_str;
                    sr.close_str      = s2;
                }
                sp_expect(sp, ST_RPAREN, "')'");
                if (!sp_peek(sp)->newline_before && sp_eat_kw(sp, "quotes")) {
                    sp_expect(sp, ST_LPAREN, "'('");
                    sr.quote_chars = sp_expect_str(sp, "quote chars");
                    sp_expect(sp, ST_RPAREN, "')'");
                }
            } else {
                sp_error(sp, "expected /regex/, block(...), or nested(...) after skip");
                break;
            }
            PIR_VEC_PUSH(&sp->spec->lex.skips, sr);
        } else if (sp_eat_kw(sp, "token")) {
            const char *tname = sp_expect_ident(sp, "token name");
            sp->allow_regex = true;
            SpecTok *rt = sp_peek(sp);
            sp->allow_regex = false;
            if (rt->kind != ST_REGEX) {
                sp_error(sp, "expected /regex/ after token name");
                break;
            }
            const char *rpat = rt->text;
            sp_bump(sp);
            RxNode *rx = boot_rx_compile(&sp->spec->arena, rpat, sp->err, sp->err_cap);
            if (!rx) { sp->failed = true; break; }
            BootTokRule tr;
            memset(&tr, 0, sizeof(tr));
            tr.name    = tname;
            tr.rx      = rx;
            tr.kind_id = (uint32_t)STOK_TOKEN_BASE + sp->spec->lex.tokens.len;
            while (!sp->failed && !sp_peek(sp)->newline_before) {
                if (sp_eat_kw(sp, "after")) {
                    sp_parse_ctx_items(sp, &tr.after_items, &tr.after_count);
                } else if (sp_eat_kw(sp, "not_after")) {
                    sp_parse_ctx_items(sp, &tr.not_after_items, &tr.not_after_count);
                } else if (sp_eat_kw(sp, "followed_by")) {
                    tr.followed_by = sp_parse_paren_regex(sp, "followed_by");
                } else if (sp_eat_kw(sp, "not_followed_by")) {
                    tr.not_followed_by = sp_parse_paren_regex(sp, "not_followed_by");
                } else if (sp_eat_kw(sp, "line_start")) {
                    tr.line_start = true;
                } else if (sp_eat_kw(sp, "no_space")) {
                    tr.no_space = true;
                } else {
                    break;
                }
            }
            PIR_VEC_PUSH(&sp->spec->lex.tokens, tr);
        } else if (sp_eat_kw(sp, "keywords")) {
            for (;;) {
                const char *kw = sp_expect_str(sp, "keyword");
                if (sp->failed) break;
                PIR_VEC_PUSH(&sp->spec->lex.keywords, kw);
                if (!sp_eat(sp, ST_COMMA)) break;
            }
        } else if (sp_eat_kw(sp, "punct")) {
            for (;;) {
                const char *pu = sp_expect_str(sp, "punctuation");
                if (sp->failed) break;
                BootPunct bp = { pu, strlen(pu) };
                PIR_VEC_PUSH(&sp->spec->lex.puncts, bp);
                if (!sp_eat(sp, ST_COMMA)) break;
            }
        } else if (sp_eat_kw(sp, "layout")) {
            BootLayoutSpec *ly = &sp->spec->lex.layout;
            ly->enabled = true;
            sp_expect(sp, ST_LBRACE, "'{'");
            while (!sp->failed && sp_peek(sp)->kind != ST_RBRACE && sp_peek(sp)->kind != ST_EOF) {
                if (sp_eat_kw(sp, "indent") || sp_is_kw(sp, "dedent") || sp_is_kw(sp, "newline")) {
                    uint32_t *dst = &ly->indent_kind;
                    if (sp_eat_kw(sp, "dedent"))       dst = &ly->dedent_kind;
                    else if (sp_eat_kw(sp, "newline")) dst = &ly->newline_kind;
                    const char *tname = sp_expect_ident(sp, "layout token name");
                    if (sp->failed) break;
                    BootTokRule tr;
                    memset(&tr, 0, sizeof(tr));
                    tr.name    = tname;
                    tr.rx      = NULL;
                    tr.kind_id = (uint32_t)STOK_TOKEN_BASE + sp->spec->lex.tokens.len;
                    PIR_VEC_PUSH(&sp->spec->lex.tokens, tr);
                    *dst = tr.kind_id;
                } else if (sp_eat_kw(sp, "brackets")) {
                    for (;;) {
                        const char *op = sp_expect_str(sp, "open bracket");
                        if (sp->failed) break;
                        sp_expect(sp, ST_COMMA, "','");
                        const char *cl = sp_expect_str(sp, "close bracket");
                        if (sp->failed) break;
                        PIR_VEC_PUSH(&ly->open_brackets, op);
                        PIR_VEC_PUSH(&ly->close_brackets, cl);
                        if (!sp_eat(sp, ST_COMMA)) break;
                    }
                } else if (sp_eat_kw(sp, "continue_after")) {
                    for (;;) {
                        const char *ca = sp_expect_str(sp, "continuation token");
                        if (sp->failed) break;
                        PIR_VEC_PUSH(&ly->continue_after, ca);
                        if (!sp_eat(sp, ST_COMMA)) break;
                    }
                } else {
                    sp_error(sp, "unexpected item in layout block");
                    break;
                }
                sp_eat(sp, ST_SEMI);
            }
            sp_expect(sp, ST_RBRACE, "'}'");
        } else {
            sp_error(sp, "unexpected item in lexer section");
            break;
        }
        sp_eat(sp, ST_SEMI);
    }
    sp_expect(sp, ST_RBRACE, "'}'");
}

static void sp_parse_directives_section(SpecParser *sp) {
    sp_expect(sp, ST_LBRACE, "'{'");
    BootDirectives *d = &sp->spec->lex.dirs;
    d->enabled = true;
    while (!sp->failed && sp_peek(sp)->kind != ST_RBRACE && sp_peek(sp)->kind != ST_EOF) {
        if (sp_eat_kw(sp, "case_insensitive")) {
            if (sp_eat_kw(sp, "true")) d->case_insensitive = true;
            else if (sp_eat_kw(sp, "false")) d->case_insensitive = false;
            else sp_error(sp, "expected true or false");
        } else if (sp_eat_kw(sp, "line_start")) {
            if (sp_eat_kw(sp, "true")) d->line_start = true;
            else if (sp_eat_kw(sp, "false")) d->line_start = false;
            else sp_error(sp, "expected true or false");
        } else if (sp_eat_kw(sp, "prefix")) {
            d->prefix = sp_expect_str(sp, "directive prefix");
        } else if (sp_eat_kw(sp, "suffix")) {
            d->suffix = sp_expect_str(sp, "directive suffix");
        } else if (sp_eat_kw(sp, "ifdef")) {
            d->kw_ifdef = sp_expect_str(sp, "ifdef keyword");
        } else if (sp_eat_kw(sp, "ifndef")) {
            d->kw_ifndef = sp_expect_str(sp, "ifndef keyword");
        } else if (sp_eat_kw(sp, "elif") || sp_eat_kw(sp, "elseif")) {
            d->kw_elif = sp_expect_str(sp, "elif keyword");
        } else if (sp_eat_kw(sp, "else")) {
            d->kw_else = sp_expect_str(sp, "else keyword");
        } else if (sp_eat_kw(sp, "endif")) {
            d->kw_endif = sp_expect_str(sp, "endif keyword");
        } else if (sp_eat_kw(sp, "define")) {
            d->kw_define = sp_expect_str(sp, "define keyword");
        } else if (sp_eat_kw(sp, "undef")) {
            d->kw_undef = sp_expect_str(sp, "undef keyword");
        } else {
            sp_error(sp, "unexpected item in directives section");
            break;
        }
        sp_eat(sp, ST_SEMI);
    }
    sp_expect(sp, ST_RBRACE, "'}'");
}

static void sp_parse_grammar_section(SpecParser *sp) {
    sp_expect(sp, ST_LBRACE, "'{'");
    while (!sp->failed && sp_peek(sp)->kind != ST_RBRACE && sp_peek(sp)->kind != ST_EOF) {
        const char *rname = sp_expect_ident(sp, "grammar rule name");
        sp_expect(sp, ST_COLONEQ, "':='");
        PegExpr *body = sp_parse_peg_choice(sp);
        sp_eat(sp, ST_SEMI);
        BootGramRule gr = { rname, body };
        PIR_VEC_PUSH(&sp->spec->grammar, gr);
    }
    sp_expect(sp, ST_RBRACE, "'}'");
}

static void sp_parse_rewrite_section(SpecParser *sp) {
    sp_expect(sp, ST_LBRACE, "'{'");
    while (!sp->failed && sp_peek(sp)->kind != ST_RBRACE && sp_peek(sp)->kind != ST_EOF) {
        BootPat *pat = sp_parse_pat(sp);
        BootExpr *guard = NULL;
        if (sp_eat_kw(sp, "when")) guard = sp_parse_expr(sp);
        sp_expect(sp, ST_ARROW, "'->'");
        BootExpr *rep = sp_parse_expr(sp);
        sp_eat(sp, ST_SEMI);
        BootRewriteRule rw = { pat, guard, rep };
        PIR_VEC_PUSH(&sp->spec->rewrites, rw);
    }
    sp_expect(sp, ST_RBRACE, "'}'");
}

static void sp_parse_pipeline_section(SpecParser *sp) {
    sp_expect(sp, ST_LBRACE, "'{'");
    while (!sp->failed && sp_peek(sp)->kind != ST_RBRACE && sp_peek(sp)->kind != ST_EOF) {
        if (!sp_eat_kw(sp, "pass")) {
            sp_error(sp, "expected 'pass' in pipeline");
            break;
        }
        const char *pname = sp_expect_ident(sp, "pass name");
        sp_eat(sp, ST_SEMI);
        PIR_VEC_PUSH(&sp->spec->pipeline, pname);
    }
    sp_expect(sp, ST_RBRACE, "'}'");
}

static void sp_parse_table_decl(SpecParser *sp) {
    const char *name = sp_expect_ident(sp, "table name");
    sp_expect(sp, ST_EQ, "'='");
    bool scoped = false;
    if (sp_eat_kw(sp, "scoped_map")) scoped = true;
    else if (sp_eat_kw(sp, "map"))   scoped = false;
    else sp_error(sp, "expected 'map' or 'scoped_map'");
    sp_eat(sp, ST_SEMI);
    BootTableDecl td = { name, scoped };
    PIR_VEC_PUSH(&sp->spec->tables, td);
}

static void sp_parse_var_decl(SpecParser *sp) {
    const char *name = sp_expect_ident(sp, "global var name");
    sp_expect(sp, ST_EQ, "'='");
    BootExpr *init = sp_parse_expr(sp);
    sp_eat(sp, ST_SEMI);
    BootGlobalDecl gd = { name, init };
    PIR_VEC_PUSH(&sp->spec->globals, gd);
}

static bool sp_parse_top_items(SpecParser *sp);

static char *sp_read_file(const char *path) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) { fclose(f); return NULL; }
    long sz = ftell(f);
    if (sz < 0) { fclose(f); return NULL; }
    rewind(f);
    char *buf = (char *)malloc((size_t)sz + 1u);
    if (!buf) { fclose(f); return NULL; }
    size_t got = fread(buf, 1u, (size_t)sz, f);
    buf[got] = '\0';
    fclose(f);
    return buf;
}

static void sp_parse_include(SpecParser *sp) {
    const char *rel = sp_expect_str(sp, "include path");
    sp_eat(sp, ST_SEMI);
    if (sp->failed || !rel[0]) return;

    const char *full = rel;
    if (rel[0] != '/' && sp->path) {
        const char *sl = strrchr(sp->path, '/');
        if (sl) {
            BootStrBuf sb;
            boot_sb_init(&sb);
            boot_sb_append_n(&sb, sp->path, (size_t)(sl - sp->path) + 1u);
            boot_sb_append(&sb, rel);
            full = pir_arena_strndup(sp->arena, sb.data, sb.len);
            boot_sb_free(&sb);
        }
    }

    for (uint32_t i = 0u; i < sp->spec->included_paths.len; ++i) {
        if (strcmp(sp->spec->included_paths.data[i], full) == 0) return;
    }
    PIR_VEC_PUSH(&sp->spec->included_paths, pir_arena_strdup(sp->arena, full));

    char *inc_src = sp_read_file(full);
    if (!inc_src) {
        char buf[256];
        snprintf(buf, sizeof(buf), "cannot open included spec '%s'", full);
        sp_error(sp, buf);
        return;
    }

    SpecParser sub;
    memset(&sub, 0, sizeof(sub));
    sub.spec    = sp->spec;
    sub.arena   = sp->arena;
    sub.path    = full;
    sub.src     = inc_src;
    sub.len     = strlen(inc_src);
    sub.line    = 1u;
    sub.err     = sp->err;
    sub.err_cap = sp->err_cap;
    if (!sp_parse_top_items(&sub)) {
        sp->failed = true;
    }
    free(inc_src);
}

static void sp_parse_func_decl(SpecParser *sp) {
    const char *name = sp_expect_ident(sp, "function name");
    sp_expect(sp, ST_LPAREN, "'('");
    PIR_VEC(const char *) params = {0};
    if (!sp_eat(sp, ST_RPAREN)) {
        for (;;) {
            const char *pn = sp_expect_ident(sp, "parameter name");
            if (sp->failed) break;
            PIR_VEC_PUSH(&params, pn);
            if (!sp_eat(sp, ST_COMMA)) break;
            if (sp_peek(sp)->kind == ST_RPAREN) break;
        }
        sp_expect(sp, ST_RPAREN, "')'");
    }
    sp_eat(sp, ST_ARROW); /* optional -> before { ... } or required before expr */
    BootExpr *body = sp_parse_expr(sp);
    sp_eat(sp, ST_SEMI);
    BootFuncDecl fd;
    fd.name        = name;
    fd.params      = NULL;
    fd.param_count = params.len;
    if (params.len > 0u) {
        fd.params = PIR_ARENA_NEW_ARRAY(&sp->spec->arena, const char *, params.len);
        memcpy(fd.params, params.data, (size_t)params.len * sizeof(const char *));
    }
    fd.body = body;
    PIR_VEC_FREE(&params);
    PIR_VEC_PUSH(&sp->spec->funcs, fd);
}

static void sp_parse_rule_decl(SpecParser *sp) {
    const char *mode = sp_expect_ident(sp, "rule mode");
    PIR_VEC(BootPat *) pats = {0};
    if (sp_eat(sp, ST_LPAREN)) {
        if (!sp_eat(sp, ST_RPAREN)) {
            for (;;) {
                BootPat *p = sp_parse_pat(sp);
                if (sp->failed) break;
                PIR_VEC_PUSH(&pats, p);
                if (!sp_eat(sp, ST_COMMA)) break;
                if (sp_peek(sp)->kind == ST_RPAREN) break;
            }
            sp_expect(sp, ST_RPAREN, "')'");
        }
    } else {
        BootPat *p = sp_parse_pat(sp);
        if (!sp->failed) PIR_VEC_PUSH(&pats, p);
    }
    BootExpr *guard = NULL;
    if (sp_eat_kw(sp, "when")) guard = sp_parse_expr(sp);
    sp_eat(sp, ST_ARROW);
    BootExpr *body = sp_parse_expr(sp);
    sp_eat(sp, ST_SEMI);

    BootRuleClause rc;
    rc.mode      = mode;
    rc.pats      = NULL;
    rc.pat_count = pats.len;
    if (pats.len > 0u) {
        rc.pats = PIR_ARENA_NEW_ARRAY(&sp->spec->arena, BootPat *, pats.len);
        memcpy(rc.pats, pats.data, (size_t)pats.len * sizeof(BootPat *));
    }
    rc.guard = guard;
    rc.body  = body;
    PIR_VEC_FREE(&pats);
    PIR_VEC_PUSH(&sp->spec->rules, rc);
}

/* =========================================================================
 * Post-Parse Resolution (Auto-Register Puncts, Resolve Token/Rule Refs)
 * ========================================================================= */

static void add_punct_if_needed(BootSpec *spec, const char *lit) {
    if (!lit || !lit[0]) return;
    unsigned char c0 = (unsigned char)lit[0];
    if (isalpha(c0) || c0 == '_') return; /* keyword or soft keyword */
    for (uint32_t i = 0u; i < spec->lex.puncts.len; ++i) {
        if (strcmp(spec->lex.puncts.data[i].text, lit) == 0) return;
    }
    BootPunct bp = { lit, strlen(lit) };
    PIR_VEC_PUSH(&spec->lex.puncts, bp);
}

static bool resolve_peg(BootSpec *spec, PegExpr *e, char *err, size_t err_cap) {
    if (!e) return true;
    switch (e->kind) {
    case PEG_LIT:
        add_punct_if_needed(spec, e->text);
        return true;
    case PEG_TOKEN:
        return true;
    case PEG_RULE: {
        for (uint32_t i = 0u; i < spec->lex.tokens.len; ++i) {
            if (strcmp(spec->lex.tokens.data[i].name, e->text) == 0) {
                e->kind     = PEG_TOKEN;
                e->tok_kind = spec->lex.tokens.data[i].kind_id;
                return true;
            }
        }
        for (uint32_t i = 0u; i < spec->grammar.len; ++i) {
            if (strcmp(spec->grammar.data[i].name, e->text) == 0) {
                e->rule_idx = (int32_t)i;
                return true;
            }
        }
        snprintf(err, err_cap, "unknown grammar rule or token '%s'", e->text);
        return false;
    }
    case PEG_SEQ:
    case PEG_CHOICE:
    case PEG_OPT:
    case PEG_STAR:
    case PEG_PLUS:
    case PEG_AND:
    case PEG_NOT:
    case PEG_BIND:
    case PEG_SEP_BY:
        for (uint32_t i = 0u; i < e->sub_count; ++i) {
            if (!resolve_peg(spec, e->subs[i], err, err_cap)) return false;
        }
        return true;
    case PEG_PRATT:
        if (!resolve_peg(spec, e->pratt_atom, err, err_cap)) return false;
        for (uint32_t i = 0u; i < e->pratt_count; ++i) {
            PrattClause *cl = &e->pratt_clauses[i];
            for (uint32_t k = 0u; k < cl->op_count; ++k) {
                add_punct_if_needed(spec, cl->ops[k]);
            }
            if (cl->peg && !resolve_peg(spec, cl->peg, err, err_cap)) return false;
        }
        return true;
    }
    return true;
}

static bool resolve_ctx_list(BootSpec *spec, BootTokCtxItem *items, uint32_t count,
                             char *err, size_t err_cap) {
    for (uint32_t j = 0u; j < count; ++j) {
        BootTokCtxItem *it = &items[j];
        if (it->kind != BCTX_TOKEN) continue;
        bool found = false;
        for (uint32_t k = 0u; k < spec->lex.tokens.len; ++k) {
            if (strcmp(spec->lex.tokens.data[k].name, it->text) == 0) {
                it->kind_id = spec->lex.tokens.data[k].kind_id;
                found = true;
                break;
            }
        }
        if (!found) {
            snprintf(err, err_cap, "unknown token '%s' in after/not_after guard", it->text);
            return false;
        }
    }
    return true;
}

static void resolve_expr_calls(BootSpec *spec, BootExpr *e);
static void resolve_stmt_calls(BootSpec *spec, BootStmt *s);

static void resolve_tmpl_calls(BootSpec *spec, BootTmpl *t) {
    if (!t) return;
    for (uint32_t i = 0u; i < t->count; ++i) {
        if (t->parts[i].expr) resolve_expr_calls(spec, t->parts[i].expr);
    }
}

static void resolve_expr_calls(BootSpec *spec, BootExpr *e) {
    if (!e) return;
    switch (e->kind) {
    case BEXPR_NIL:
    case BEXPR_BOOL:
    case BEXPR_INT:
    case BEXPR_FLOAT:
    case BEXPR_VAR:
        break;
    case BEXPR_STR:
        resolve_tmpl_calls(spec, e->u.str.tmpl);
        break;
    case BEXPR_LIST:
        for (uint32_t i = 0u; i < e->u.list.count; ++i) resolve_expr_calls(spec, e->u.list.items[i]);
        break;
    case BEXPR_MAP:
        for (uint32_t i = 0u; i < e->u.map.count; ++i) resolve_expr_calls(spec, e->u.map.items[i].val);
        break;
    case BEXPR_NODE:
        for (uint32_t i = 0u; i < e->u.call.arg_count; ++i) resolve_expr_calls(spec, e->u.call.args[i]);
        break;
    case BEXPR_CALL: {
        for (uint32_t i = 0u; i < e->u.call.arg_count; ++i) resolve_expr_calls(spec, e->u.call.args[i]);
        int32_t bid = boot_builtin_lookup(e->u.call.name);
        if (bid >= 0) {
            e->u.call.target_kind = BCALL_BUILTIN;
            e->u.call.target_idx  = bid;
            break;
        }
        bool found = false;
        for (uint32_t i = 0u; i < spec->funcs.len; ++i) {
            if (strcmp(spec->funcs.data[i].name, e->u.call.name) == 0) {
                e->u.call.target_kind = BCALL_FUNC;
                e->u.call.target_idx  = (int32_t)i;
                found = true;
                break;
            }
        }
        if (found) break;
        for (uint32_t i = 0u; i < spec->rule_groups.len; ++i) {
            if (strcmp(spec->rule_groups.data[i].mode, e->u.call.name) == 0) {
                e->u.call.target_kind = BCALL_RULE;
                e->u.call.target_idx  = (int32_t)i;
                break;
            }
        }
        break;
    }
    case BEXPR_INDEX:
    case BEXPR_FIELD:
        resolve_expr_calls(spec, e->u.access.base);
        resolve_expr_calls(spec, e->u.access.idx);
        break;
    case BEXPR_UNOP:
    case BEXPR_BINOP:
    case BEXPR_TERNARY:
    case BEXPR_IF:
        resolve_expr_calls(spec, e->u.op.lhs);
        resolve_expr_calls(spec, e->u.op.rhs);
        resolve_expr_calls(spec, e->u.op.third);
        break;
    case BEXPR_MATCH:
        resolve_expr_calls(spec, e->u.match.scrut);
        for (uint32_t i = 0u; i < e->u.match.arm_count; ++i) {
            resolve_expr_calls(spec, e->u.match.arms[i].guard);
            resolve_expr_calls(spec, e->u.match.arms[i].body);
        }
        break;
    case BEXPR_BLOCK:
        for (uint32_t i = 0u; i < e->u.block.stmt_count; ++i) resolve_stmt_calls(spec, e->u.block.stmts[i]);
        resolve_expr_calls(spec, e->u.block.tail);
        break;
    }
}

static void resolve_stmt_calls(BootSpec *spec, BootStmt *s) {
    if (!s) return;
    switch (s->kind) {
    case BSTMT_EXPR:
    case BSTMT_RETURN:
    case BSTMT_SCOPE:
        resolve_expr_calls(spec, s->u.expr);
        break;
    case BSTMT_LET:
        resolve_expr_calls(spec, s->u.let_s.init);
        break;
    case BSTMT_ASSIGN:
        resolve_expr_calls(spec, s->u.assign.target);
        resolve_expr_calls(spec, s->u.assign.val);
        break;
    case BSTMT_IF:
        resolve_expr_calls(spec, s->u.if_s.cond);
        resolve_expr_calls(spec, s->u.if_s.then_b);
        resolve_expr_calls(spec, s->u.if_s.else_b);
        break;
    case BSTMT_WHILE:
        resolve_expr_calls(spec, s->u.while_s.cond);
        resolve_expr_calls(spec, s->u.while_s.body);
        break;
    case BSTMT_FOR:
        resolve_expr_calls(spec, s->u.for_s.iter);
        resolve_expr_calls(spec, s->u.for_s.iter_end);
        resolve_expr_calls(spec, s->u.for_s.body);
        break;
    case BSTMT_BREAK:
    case BSTMT_CONTINUE:
        break;
    case BSTMT_WITH_CTX:
        for (uint32_t i = 0u; i < s->u.with_ctx.count; ++i) {
            resolve_expr_calls(spec, s->u.with_ctx.items[i].val);
        }
        resolve_expr_calls(spec, s->u.with_ctx.body);
        break;
    case BSTMT_PIR:
    case BSTMT_PIR_MODULE:
    case BSTMT_PIR_DECL_ONCE:
        resolve_expr_calls(spec, s->u.pir_s.key);
        resolve_tmpl_calls(spec, s->u.pir_s.tmpl);
        break;
    case BSTMT_PIR_FUNC:
    case BSTMT_BLOCK_LBL:
        resolve_expr_calls(spec, s->u.pir_s.key);
        resolve_expr_calls(spec, s->u.pir_s.body);
        break;
    }
}

static void resolve_peg_action_calls(BootSpec *spec, PegExpr *e) {
    if (!e) return;
    if (e->action) resolve_expr_calls(spec, e->action);
    for (uint32_t i = 0u; i < e->sub_count; ++i) {
        resolve_peg_action_calls(spec, e->subs[i]);
    }
    if (e->kind == PEG_PRATT) {
        resolve_peg_action_calls(spec, e->pratt_atom);
        for (uint32_t i = 0u; i < e->pratt_count; ++i) {
            resolve_peg_action_calls(spec, e->pratt_clauses[i].peg);
            resolve_expr_calls(spec, e->pratt_clauses[i].action);
        }
    }
}

static void build_rule_groups(BootSpec *spec) {
    for (uint32_t i = 0u; i < spec->rules.len; ++i) {
        const char *mode = spec->rules.data[i].mode;
        bool seen = false;
        for (uint32_t g = 0u; g < spec->rule_groups.len; ++g) {
            if (strcmp(spec->rule_groups.data[g].mode, mode) == 0) {
                seen = true;
                break;
            }
        }
        if (seen) continue;
        PIR_VEC(uint32_t) idxs = {0};
        for (uint32_t j = i; j < spec->rules.len; ++j) {
            if (strcmp(spec->rules.data[j].mode, mode) == 0) {
                PIR_VEC_PUSH(&idxs, j);
            }
        }
        BootRuleGroup rg;
        rg.mode           = mode;
        rg.count          = idxs.len;
        rg.clause_indices = PIR_ARENA_NEW_ARRAY(&spec->arena, uint32_t, idxs.len);
        memcpy(rg.clause_indices, idxs.data, (size_t)idxs.len * sizeof(uint32_t));
        PIR_VEC_FREE(&idxs);
        PIR_VEC_PUSH(&spec->rule_groups, rg);
    }
}

static int cmp_punct_desc(const void *a, const void *b) {
    const BootPunct *pa = (const BootPunct *)a;
    const BootPunct *pb = (const BootPunct *)b;
    if (pa->len != pb->len) return (pb->len > pa->len) ? 1 : -1;
    return strcmp(pa->text, pb->text);
}

static bool sp_parse_top_items(SpecParser *sp) {
    while (!sp->failed && sp_peek(sp)->kind != ST_EOF) {
        if (sp_eat_kw(sp, "lexer"))           sp_parse_lexer_section(sp);
        else if (sp_eat_kw(sp, "directives")) sp_parse_directives_section(sp);
        else if (sp_eat_kw(sp, "grammar"))    sp_parse_grammar_section(sp);
        else if (sp_eat_kw(sp, "rewrite"))    sp_parse_rewrite_section(sp);
        else if (sp_eat_kw(sp, "pipeline"))   sp_parse_pipeline_section(sp);
        else if (sp_eat_kw(sp, "table"))      sp_parse_table_decl(sp);
        else if (sp_eat_kw(sp, "var"))        sp_parse_var_decl(sp);
        else if (sp_eat_kw(sp, "include"))    sp_parse_include(sp);
        else if (sp_eat_kw(sp, "func"))       sp_parse_func_decl(sp);
        else if (sp_eat_kw(sp, "rule"))       sp_parse_rule_decl(sp);
        else {
            char buf[128];
            snprintf(buf, sizeof(buf), "unexpected top-level token '%s'", sp_peek(sp)->text);
            sp_error(sp, buf);
            break;
        }
    }
    return !sp->failed;
}

bool boot_spec_parse(BootSpec *spec, const char *path, const char *src, char *err, size_t err_cap) {
    memset(spec, 0, sizeof(*spec));
    pir_arena_init(&spec->arena, 65536u);
    spec->spec_path = pir_arena_strdup(&spec->arena, path ? path : "<spec>");
    if (path) {
        PIR_VEC_PUSH(&spec->included_paths, spec->spec_path);
    }

    SpecParser sp;
    memset(&sp, 0, sizeof(sp));
    sp.spec    = spec;
    sp.arena   = &spec->arena;
    sp.path    = path;
    sp.src     = src;
    sp.len     = strlen(src);
    sp.line    = 1u;
    sp.err     = err;
    sp.err_cap = err_cap;

    if (!sp_parse_top_items(&sp)) {
        boot_spec_destroy(spec);
        return false;
    }

    /* Resolve after/not_after token references across all lexer sections */
    for (uint32_t i = 0u; i < spec->lex.tokens.len; ++i) {
        BootTokRule *tr = &spec->lex.tokens.data[i];
        if (!resolve_ctx_list(spec, tr->after_items, tr->after_count, err, err_cap) ||
            !resolve_ctx_list(spec, tr->not_after_items, tr->not_after_count, err, err_cap)) {
            boot_spec_destroy(spec);
            return false;
        }
    }

    /* Warn on user functions shadowing builtins or duplicate function names */
    for (uint32_t i = 0u; i < spec->funcs.len; ++i) {
        const char *fn = spec->funcs.data[i].name;
        if (boot_builtin_lookup(fn) >= 0) {
            fprintf(stderr, "pirboot: warning: %s: func '%s' is shadowed by builtin of the same name\n",
                    spec->spec_path, fn);
        }
        for (uint32_t j = 0u; j < i; ++j) {
            if (strcmp(spec->funcs.data[j].name, fn) == 0) {
                fprintf(stderr, "pirboot: warning: %s: duplicate func '%s' (first definition wins)\n",
                        spec->spec_path, fn);
                break;
            }
        }
    }

    for (uint32_t i = 0u; i < spec->grammar.len; ++i) {
        if (!resolve_peg(spec, spec->grammar.data[i].body, err, err_cap)) {
            boot_spec_destroy(spec);
            return false;
        }
    }

    if (spec->lex.puncts.len > 1u) {
        qsort(spec->lex.puncts.data, spec->lex.puncts.len, sizeof(BootPunct), cmp_punct_desc);
    }

    build_rule_groups(spec);

    /* Pre-resolve all call targets (builtin / func / rule group) */
    for (uint32_t i = 0u; i < spec->grammar.len; ++i) {
        resolve_peg_action_calls(spec, spec->grammar.data[i].body);
    }
    for (uint32_t i = 0u; i < spec->rewrites.len; ++i) {
        resolve_expr_calls(spec, spec->rewrites.data[i].guard);
        resolve_expr_calls(spec, spec->rewrites.data[i].replacement);
    }
    for (uint32_t i = 0u; i < spec->globals.len; ++i) {
        resolve_expr_calls(spec, spec->globals.data[i].init);
    }
    for (uint32_t i = 0u; i < spec->funcs.len; ++i) {
        resolve_expr_calls(spec, spec->funcs.data[i].body);
    }
    for (uint32_t i = 0u; i < spec->rules.len; ++i) {
        resolve_expr_calls(spec, spec->rules.data[i].guard);
        resolve_expr_calls(spec, spec->rules.data[i].body);
    }
    return true;
}

BootExpr *boot_spec_parse_expr_str(PirArena *arena, const char *src, char *err, size_t err_cap) {
    SpecParser sp;
    memset(&sp, 0, sizeof(sp));
    sp.arena   = arena;
    sp.path    = "<interp>";
    sp.src     = src ? src : "";
    sp.len     = strlen(sp.src);
    sp.line    = 1u;
    sp.err     = err;
    sp.err_cap = err_cap;
    BootExpr *e = sp_parse_expr(&sp);
    if (sp.failed) return NULL;
    return e;
}

void boot_spec_destroy(BootSpec *spec) {
    PIR_VEC_FREE(&spec->lex.skips);
    PIR_VEC_FREE(&spec->lex.tokens);
    PIR_VEC_FREE(&spec->lex.keywords);
    PIR_VEC_FREE(&spec->lex.puncts);
    PIR_VEC_FREE(&spec->lex.layout.open_brackets);
    PIR_VEC_FREE(&spec->lex.layout.close_brackets);
    PIR_VEC_FREE(&spec->lex.layout.continue_after);
    PIR_VEC_FREE(&spec->grammar);
    PIR_VEC_FREE(&spec->rewrites);
    PIR_VEC_FREE(&spec->tables);
    PIR_VEC_FREE(&spec->globals);
    PIR_VEC_FREE(&spec->pipeline);
    PIR_VEC_FREE(&spec->funcs);
    PIR_VEC_FREE(&spec->rules);
    PIR_VEC_FREE(&spec->rule_groups);
    PIR_VEC_FREE(&spec->included_paths);
    pir_arena_destroy(&spec->arena);
}
