/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "boot/boot.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Thompson NFA Regex Engine (exact longest-match, linear time)
 * ========================================================================= */

typedef enum {
    NFA_SPLIT = 0,
    NFA_LIT,
    NFA_ANY,
    NFA_CLASS,
    NFA_MATCH
} NfaOp;

typedef struct {
    NfaOp    op;
    uint8_t  ch;
    bool     negated;
    uint8_t  bitmap[32];
    int32_t  out1;
    int32_t  out2;
} NfaState;

struct RxNfa {
    NfaState *states;
    uint32_t  count;
    int32_t   start;
};

static void bitmap_set(uint8_t bm[32], unsigned char c) {
    bm[c >> 3] |= (uint8_t)(1u << (c & 7u));
}

static bool bitmap_test(const uint8_t bm[32], unsigned char c) {
    return (bm[c >> 3] & (uint8_t)(1u << (c & 7u))) != 0u;
}

static void bitmap_add_escape(uint8_t bm[32], char esc) {
    switch (esc) {
    case 's':
        bitmap_set(bm, ' '); bitmap_set(bm, '\t');
        bitmap_set(bm, '\n'); bitmap_set(bm, '\r');
        bitmap_set(bm, '\f'); bitmap_set(bm, '\v');
        break;
    case 'S':
        for (int c = 0; c < 256; ++c) {
            if (!(c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\f' || c == '\v')) {
                bitmap_set(bm, (unsigned char)c);
            }
        }
        break;
    case 'd':
        for (int c = '0'; c <= '9'; ++c) bitmap_set(bm, (unsigned char)c);
        break;
    case 'D':
        for (int c = 0; c < 256; ++c) {
            if (!(c >= '0' && c <= '9')) bitmap_set(bm, (unsigned char)c);
        }
        break;
    case 'w':
        for (int c = '0'; c <= '9'; ++c) bitmap_set(bm, (unsigned char)c);
        for (int c = 'A'; c <= 'Z'; ++c) bitmap_set(bm, (unsigned char)c);
        for (int c = 'a'; c <= 'z'; ++c) bitmap_set(bm, (unsigned char)c);
        bitmap_set(bm, '_');
        break;
    case 'W':
        for (int c = 0; c < 256; ++c) {
            if (!((c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') ||
                  (c >= 'a' && c <= 'z') || c == '_')) {
                bitmap_set(bm, (unsigned char)c);
            }
        }
        break;
    case 'n': bitmap_set(bm, '\n'); break;
    case 'r': bitmap_set(bm, '\r'); break;
    case 't': bitmap_set(bm, '\t'); break;
    case 'f': bitmap_set(bm, '\f'); break;
    default:  bitmap_set(bm, (unsigned char)esc); break;
    }
}

typedef struct {
    PirArena   *arena;
    const char *p;
    char       *err;
    size_t      err_cap;
    bool        failed;
} RxParser;

static RxNode *rx_new(RxParser *rp, RxKind kind) {
    RxNode *n = PIR_ARENA_NEW(rp->arena, RxNode);
    memset(n, 0, sizeof(*n));
    n->kind = kind;
    return n;
}

static RxNode *rx_parse_alt(RxParser *rp);

static int rx_hex_val(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static unsigned char rx_parse_escape_char(const char **pp) {
    char c = **pp;
    if (c == '\0') return '\\';
    (*pp)++;
    switch (c) {
    case 'n': return '\n';
    case 'r': return '\r';
    case 't': return '\t';
    case 'f': return '\f';
    case 'v': return '\v';
    case '0': return '\0';
    case 'x': {
        int h1 = (**pp) ? rx_hex_val(**pp) : -1;
        int h2 = (h1 >= 0 && (*pp)[1]) ? rx_hex_val((*pp)[1]) : -1;
        if (h1 >= 0 && h2 >= 0) {
            (*pp) += 2;
            return (unsigned char)((h1 << 4) | h2);
        }
        return 'x';
    }
    default:  return (unsigned char)c;
    }
}

static RxNode *rx_parse_class(RxParser *rp) {
    RxNode *n = rx_new(rp, RX_CLASS);
    if (*rp->p == '^') {
        n->negated = true;
        rp->p++;
    }
    bool first = true;
    while (*rp->p && (*rp->p != ']' || first)) {
        first = false;
        if (*rp->p == '\\' && rp->p[1]) {
            rp->p++;
            char esc = *rp->p;
            if (esc == 's' || esc == 'S' || esc == 'd' || esc == 'D' || esc == 'w' || esc == 'W') {
                rp->p++;
                bitmap_add_escape(n->bitmap, esc);
            } else {
                unsigned char c1 = rx_parse_escape_char(&rp->p);
                if (rp->p[0] == '-' && rp->p[1] && rp->p[1] != ']') {
                    rp->p++;
                    unsigned char c2 = (*rp->p == '\\') ? (rp->p++, rx_parse_escape_char(&rp->p))
                                                        : (unsigned char)(*rp->p++);
                    for (unsigned c = c1; c <= c2; ++c) bitmap_set(n->bitmap, (unsigned char)c);
                } else {
                    bitmap_set(n->bitmap, c1);
                }
            }
        } else {
            unsigned char c1 = (unsigned char)(*rp->p++);
            if (rp->p[0] == '-' && rp->p[1] && rp->p[1] != ']') {
                rp->p++;
                unsigned char c2 = (*rp->p == '\\') ? (rp->p++, rx_parse_escape_char(&rp->p))
                                                    : (unsigned char)(*rp->p++);
                for (unsigned c = c1; c <= c2; ++c) bitmap_set(n->bitmap, (unsigned char)c);
            } else {
                bitmap_set(n->bitmap, c1);
            }
        }
    }
    if (*rp->p != ']') {
        rp->failed = true;
        snprintf(rp->err, rp->err_cap, "unterminated regex character class");
        return NULL;
    }
    rp->p++;
    return n;
}

static RxNode *rx_parse_atom(RxParser *rp) {
    char c = *rp->p;
    if (c == '\0' || c == '|' || c == ')') {
        return rx_new(rp, RX_EMPTY);
    }
    if (c == '(') {
        rp->p++;
        RxNode *inner = rx_parse_alt(rp);
        if (rp->failed) return NULL;
        if (*rp->p != ')') {
            rp->failed = true;
            snprintf(rp->err, rp->err_cap, "unterminated regex group '('");
            return NULL;
        }
        rp->p++;
        return inner;
    }
    if (c == '[') {
        rp->p++;
        return rx_parse_class(rp);
    }
    if (c == '.') {
        rp->p++;
        return rx_new(rp, RX_ANY);
    }
    if (c == '\\') {
        rp->p++;
        char esc = *rp->p;
        if (!esc) {
            rp->failed = true;
            snprintf(rp->err, rp->err_cap, "trailing backslash in regex");
            return NULL;
        }
        if (esc == 's' || esc == 'S' || esc == 'd' || esc == 'D' || esc == 'w' || esc == 'W') {
            rp->p++;
            RxNode *n = rx_new(rp, RX_CLASS);
            bitmap_add_escape(n->bitmap, esc);
            return n;
        }
        RxNode *n = rx_new(rp, RX_LIT);
        n->ch = rx_parse_escape_char(&rp->p);
        return n;
    }
    rp->p++;
    RxNode *n = rx_new(rp, RX_LIT);
    n->ch = (unsigned char)c;
    return n;
}

static RxNode *rx_parse_repeat(RxParser *rp) {
    RxNode *n = rx_parse_atom(rp);
    if (rp->failed || !n) return NULL;
    while (*rp->p == '*' || *rp->p == '+' || *rp->p == '?') {
        char q = *rp->p++;
        RxNode *w = rx_new(rp, q == '*' ? RX_STAR : (q == '+' ? RX_PLUS : RX_OPT));
        w->a = n;
        n = w;
    }
    return n;
}

static RxNode *rx_parse_seq(RxParser *rp) {
    RxNode *acc = NULL;
    while (*rp->p && *rp->p != '|' && *rp->p != ')') {
        RxNode *item = rx_parse_repeat(rp);
        if (rp->failed) return NULL;
        if (!acc) {
            acc = item;
        } else {
            RxNode *s = rx_new(rp, RX_SEQ);
            s->a = acc;
            s->b = item;
            acc = s;
        }
    }
    return acc ? acc : rx_new(rp, RX_EMPTY);
}

static RxNode *rx_parse_alt(RxParser *rp) {
    RxNode *acc = rx_parse_seq(rp);
    if (rp->failed) return NULL;
    while (*rp->p == '|') {
        rp->p++;
        RxNode *rhs = rx_parse_seq(rp);
        if (rp->failed) return NULL;
        RxNode *alt = rx_new(rp, RX_ALT);
        alt->a = acc;
        alt->b = rhs;
        acc = alt;
    }
    return acc;
}

/* Compile RxNode -> flat Thompson NFA */
typedef struct {
    PIR_VEC(NfaState) states;
} NfaBuilder;

typedef struct {
    int32_t start;
    int32_t end;
} NfaFrag;

static int32_t nfa_add(NfaBuilder *b, NfaOp op) {
    NfaState st;
    memset(&st, 0, sizeof(st));
    st.op   = op;
    st.out1 = -1;
    st.out2 = -1;
    int32_t id = (int32_t)b->states.len;
    PIR_VEC_PUSH(&b->states, st);
    return id;
}

static NfaFrag nfa_build(NfaBuilder *b, const RxNode *n) {
    NfaFrag f = { -1, -1 };
    switch (n->kind) {
    case RX_EMPTY: {
        int32_t s = nfa_add(b, NFA_SPLIT);
        f.start = s;
        f.end   = s;
        return f;
    }
    case RX_LIT: {
        int32_t s = nfa_add(b, NFA_LIT);
        b->states.data[s].ch = n->ch;
        f.start = s;
        f.end   = s;
        return f;
    }
    case RX_ANY: {
        int32_t s = nfa_add(b, NFA_ANY);
        f.start = s;
        f.end   = s;
        return f;
    }
    case RX_CLASS: {
        int32_t s = nfa_add(b, NFA_CLASS);
        b->states.data[s].negated = n->negated;
        memcpy(b->states.data[s].bitmap, n->bitmap, 32u);
        f.start = s;
        f.end   = s;
        return f;
    }
    case RX_SEQ: {
        NfaFrag fa = nfa_build(b, n->a);
        NfaFrag fb = nfa_build(b, n->b);
        b->states.data[fa.end].out1 = fb.start;
        f.start = fa.start;
        f.end   = fb.end;
        return f;
    }
    case RX_ALT: {
        NfaFrag fa = nfa_build(b, n->a);
        NfaFrag fb = nfa_build(b, n->b);
        int32_t s  = nfa_add(b, NFA_SPLIT);
        int32_t e  = nfa_add(b, NFA_SPLIT);
        b->states.data[s].out1      = fa.start;
        b->states.data[s].out2      = fb.start;
        b->states.data[fa.end].out1 = e;
        b->states.data[fb.end].out1 = e;
        f.start = s;
        f.end   = e;
        return f;
    }
    case RX_OPT: {
        NfaFrag fa = nfa_build(b, n->a);
        int32_t s  = nfa_add(b, NFA_SPLIT);
        int32_t e  = nfa_add(b, NFA_SPLIT);
        b->states.data[s].out1      = fa.start;
        b->states.data[s].out2      = e;
        b->states.data[fa.end].out1 = e;
        f.start = s;
        f.end   = e;
        return f;
    }
    case RX_STAR: {
        NfaFrag fa = nfa_build(b, n->a);
        int32_t s  = nfa_add(b, NFA_SPLIT);
        int32_t e  = nfa_add(b, NFA_SPLIT);
        b->states.data[s].out1      = fa.start;
        b->states.data[s].out2      = e;
        b->states.data[fa.end].out1 = s;
        f.start = s;
        f.end   = e;
        return f;
    }
    case RX_PLUS: {
        NfaFrag fa = nfa_build(b, n->a);
        int32_t s  = nfa_add(b, NFA_SPLIT);
        int32_t e  = nfa_add(b, NFA_SPLIT);
        b->states.data[fa.end].out1 = s;
        b->states.data[s].out1      = fa.start;
        b->states.data[s].out2      = e;
        f.start = fa.start;
        f.end   = e;
        return f;
    }
    }
    return f;
}

RxNode *boot_rx_compile(PirArena *arena, const char *pat, char *err, size_t err_cap) {
    RxParser rp;
    rp.arena   = arena;
    rp.p       = pat;
    rp.err     = err;
    rp.err_cap = err_cap;
    rp.failed  = false;

    RxNode *root = rx_parse_alt(&rp);
    if (rp.failed || !root) return NULL;
    if (*rp.p != '\0') {
        snprintf(err, err_cap, "unexpected character '%c' in regex", *rp.p);
        return NULL;
    }

    NfaBuilder b = { { NULL, 0u, 0u } };
    NfaFrag frag = nfa_build(&b, root);
    int32_t m    = nfa_add(&b, NFA_MATCH);
    b.states.data[frag.end].out1 = m;

    RxNfa *nfa  = PIR_ARENA_NEW(arena, RxNfa);
    nfa->count  = b.states.len;
    nfa->start  = frag.start;
    nfa->states = PIR_ARENA_NEW_ARRAY(arena, NfaState, b.states.len);
    memcpy(nfa->states, b.states.data, (size_t)b.states.len * sizeof(NfaState));
    PIR_VEC_FREE(&b.states);

    root->nfa = nfa;
    return root;
}

typedef struct {
    int32_t  *list;
    uint32_t  len;
    uint32_t *seen;
    uint32_t  gen;
} NfaSet;

static void nfa_add_state(const RxNfa *nfa, NfaSet *set, int32_t s) {
    if (s < 0 || (uint32_t)s >= nfa->count) return;
    if (set->seen[s] == set->gen) return;
    set->seen[s] = set->gen;
    const NfaState *st = &nfa->states[s];
    if (st->op == NFA_SPLIT) {
        if (st->out1 >= 0) nfa_add_state(nfa, set, st->out1);
        if (st->out2 >= 0) nfa_add_state(nfa, set, st->out2);
    } else {
        set->list[set->len++] = s;
    }
}

/* Returns match length (> 0) or 0 if no match (or empty match) */
static size_t rx_match_longest(const RxNode *root, const char *s, size_t max_len) {
    if (!root || !root->nfa) return 0u;
    const RxNfa *nfa = root->nfa;
    uint32_t n = nfa->count;

    int32_t  stack_c[256], stack_n[256];
    uint32_t stack_sc[256], stack_sn[256];
    int32_t  *clist = (n <= 256u) ? stack_c : (int32_t *)malloc((size_t)n * sizeof(int32_t));
    int32_t  *nlist = (n <= 256u) ? stack_n : (int32_t *)malloc((size_t)n * sizeof(int32_t));
    uint32_t *cseen = (n <= 256u) ? stack_sc : (uint32_t *)calloc((size_t)n, sizeof(uint32_t));
    uint32_t *nseen = (n <= 256u) ? stack_sn : (uint32_t *)calloc((size_t)n, sizeof(uint32_t));
    if (n <= 256u) {
        memset(cseen, 0, (size_t)n * sizeof(uint32_t));
        memset(nseen, 0, (size_t)n * sizeof(uint32_t));
    }

    NfaSet cur  = { clist, 0u, cseen, 1u };
    NfaSet next = { nlist, 0u, nseen, 1u };
    nfa_add_state(nfa, &cur, nfa->start);

    size_t best = 0u;
    for (size_t i = 0u; i <= max_len; ++i) {
        for (uint32_t k = 0u; k < cur.len; ++k) {
            if (nfa->states[cur.list[k]].op == NFA_MATCH) {
                if (i > best) best = i;
            }
        }
        if (i == max_len || cur.len == 0u) break;

        unsigned char c = (unsigned char)s[i];
        next.len = 0u;
        next.gen++;
        for (uint32_t k = 0u; k < cur.len; ++k) {
            const NfaState *st = &nfa->states[cur.list[k]];
            bool matched = false;
            switch (st->op) {
            case NFA_LIT:
                matched = (c == st->ch);
                break;
            case NFA_ANY:
                matched = (c != '\n' && c != '\r');
                break;
            case NFA_CLASS: {
                bool in = bitmap_test(st->bitmap, c);
                matched = st->negated ? !in : in;
                break;
            }
            case NFA_SPLIT:
            case NFA_MATCH:
                break;
            }
            if (matched && st->out1 >= 0) {
                nfa_add_state(nfa, &next, st->out1);
            }
        }
        NfaSet tmp = cur;
        cur  = next;
        next = tmp;
    }

    if (n > 256u) {
        free(clist);
        free(nlist);
        free(cseen);
        free(nseen);
    }
    return best;
}

/* =========================================================================
 * Spec-Driven Source Lexer (with Conditional Compilation Directives)
 * ========================================================================= */

static bool eq_str(const char *a, size_t alen, const char *b, bool ci) {
    if (!b) return false;
    size_t blen = strlen(b);
    if (alen != blen) return false;
    if (!ci) return memcmp(a, b, alen) == 0;
    for (size_t i = 0u; i < alen; ++i) {
        if (tolower((unsigned char)a[i]) != tolower((unsigned char)b[i])) return false;
    }
    return true;
}

static bool starts_with_str(const char *s, size_t rem, const char *lit, bool ci) {
    if (!lit || !lit[0]) return false;
    size_t n = strlen(lit);
    if (rem < n) return false;
    if (!ci) return memcmp(s, lit, n) == 0;
    for (size_t i = 0u; i < n; ++i) {
        if (tolower((unsigned char)s[i]) != tolower((unsigned char)lit[i])) return false;
    }
    return true;
}

typedef struct {
    PIR_VEC(const char *) names;
    bool ci;
} DirDefSet;

static bool dir_def_has(const DirDefSet *ds, const char *name, size_t len) {
    for (uint32_t i = 0u; i < ds->names.len; ++i) {
        if (eq_str(name, len, ds->names.data[i], ds->ci)) return true;
    }
    return false;
}

static void dir_def_add(DirDefSet *ds, PirArena *arena, const char *name, size_t len) {
    if (dir_def_has(ds, name, len)) return;
    PIR_VEC_PUSH(&ds->names, pir_arena_strndup(arena, name, len));
}

static void dir_def_del(DirDefSet *ds, const char *name, size_t len) {
    for (uint32_t i = 0u; i < ds->names.len; ++i) {
        if (eq_str(name, len, ds->names.data[i], ds->ci)) {
            ds->names.data[i] = ds->names.data[ds->names.len - 1u];
            ds->names.len--;
            return;
        }
    }
}

static void advance_pos(const char *s, size_t n, uint32_t *line, uint32_t *col) {
    for (size_t i = 0u; i < n; ++i) {
        if (s[i] == '\n') {
            (*line)++;
            *col = 1u;
        } else {
            (*col)++;
        }
    }
}

static void ts_push(SrcTokenStream *ts, SrcToken tok) {
    if (ts->len == ts->cap) {
        uint32_t ncap = (ts->cap == 0u) ? 256u : ts->cap * 2u;
        SrcToken *nt  = (SrcToken *)realloc(ts->tokens, (size_t)ncap * sizeof(SrcToken));
        if (!nt) abort();
        ts->tokens = nt;
        ts->cap    = ncap;
    }
    ts->tokens[ts->len++] = tok;
}

static bool is_keyword(const BootLexSpec *lex, const char *text, size_t len) {
    for (uint32_t i = 0u; i < lex->keywords.len; ++i) {
        if (eq_str(text, len, lex->keywords.data[i], lex->case_insensitive)) {
            return true;
        }
    }
    return false;
}

static bool tok_ctx_list_matches(const BootLexSpec *lex,
                                 const BootTokCtxItem *items, uint32_t count,
                                 const SrcToken *prev, uint32_t cur_line) {
    size_t plen = prev ? strlen(prev->text) : 0u;
    for (uint32_t i = 0u; i < count; ++i) {
        const BootTokCtxItem *it = &items[i];
        switch (it->kind) {
        case BCTX_SOF:
            if (!prev) return true;
            break;
        case BCTX_NL:
            if (!prev || prev->line < cur_line) return true;
            break;
        case BCTX_TOKEN:
            if (prev && prev->kind == it->kind_id) return true;
            break;
        case BCTX_LIT:
            if (!prev) break;
            if (prev->kind == STOK_PUNCT) {
                if (strcmp(prev->text, it->text) == 0) return true;
            } else {
                /* Matches both reserved keywords (STOK_KW) and soft keywords (IDENT) */
                if (eq_str(prev->text, plen, it->text, lex->case_insensitive)) return true;
            }
            break;
        }
    }
    return false;
}

static bool tok_ctx_allows(const BootLexSpec *lex, const BootTokRule *tr,
                           const SrcTokenStream *out, uint32_t cur_line,
                           size_t pos, size_t prev_end_pos) {
    const SrcToken *prev = (out->len > 0u) ? &out->tokens[out->len - 1u] : NULL;
    if (tr->line_start && prev && prev->line == cur_line) return false;
    if (tr->no_space && (!prev || prev_end_pos != pos)) return false;
    if (tr->after_count > 0u &&
        !tok_ctx_list_matches(lex, tr->after_items, tr->after_count, prev, cur_line)) {
        return false;
    }
    if (tr->not_after_count > 0u &&
        tok_ctx_list_matches(lex, tr->not_after_items, tr->not_after_count, prev, cur_line)) {
        return false;
    }
    return true;
}

static bool at_line_start(const char *src, size_t pos) {
    size_t i = pos;
    while (i > 0u) {
        char c = src[i - 1u];
        if (c == '\n') return true;
        if (c != ' ' && c != '\t' && c != '\r') return false;
        i--;
    }
    return true;
}

/* Returns 1 if skipped (sets *out_len), 0 if did not match, -1 on unterminated comment */
static int try_skip_rule(const BootSkipRule *sr, const char *cur, size_t rem, size_t *out_len) {
    if (sr->kind == SKIP_REGEX) {
        size_t m = rx_match_longest(sr->rx, cur, rem);
        if (m > 0u) {
            *out_len = m;
            return 1;
        }
        return 0;
    }
    size_t olen = strlen(sr->open_str);
    if (rem < olen || memcmp(cur, sr->open_str, olen) != 0) return 0;

    const char *iopen = sr->inner_open_str ? sr->inner_open_str : sr->open_str;
    size_t iolen = strlen(iopen);
    size_t clen  = strlen(sr->close_str);
    size_t off   = olen;
    int depth    = 1;
    while (off < rem && depth > 0) {
        if (sr->quote_chars && strchr(sr->quote_chars, cur[off]) != NULL) {
            char q = cur[off++];
            while (off < rem && cur[off] != q) {
                if (cur[off] == '\\' && off + 1u < rem) off += 2u;
                else off++;
            }
            if (off < rem) off++;
        } else if (sr->kind == SKIP_NESTED && rem - off >= iolen &&
                   memcmp(cur + off, iopen, iolen) == 0) {
            depth++;
            off += iolen;
        } else if (rem - off >= clen &&
                   memcmp(cur + off, sr->close_str, clen) == 0) {
            depth--;
            off += clen;
        } else {
            off++;
        }
    }
    if (depth > 0) return -1;
    *out_len = off;
    return 1;
}

bool boot_lex_source(const BootSpec *spec,
                     const BootDefine *defines, uint32_t define_count,
                     const char *filename, uint32_t file_id,
                     const char *src, PirArena *arena,
                     SrcTokenStream *out, char *err, size_t err_cap) {
    memset(out, 0, sizeof(*out));
    out->filename = filename;
    out->file_id  = file_id;

    const BootLexSpec *lex  = &spec->lex;
    const BootDirectives *d = &lex->dirs;

    DirDefSet defs;
    memset(&defs, 0, sizeof(defs));
    defs.ci = d->enabled ? d->case_insensitive : lex->case_insensitive;
    for (uint32_t i = 0u; i < define_count; ++i) {
        dir_def_add(&defs, arena, defines[i].name, strlen(defines[i].name));
    }

    bool cond_active[64];
    bool cond_parent[64];
    bool cond_taken[64];
    bool cond_else[64];
    uint32_t cond_depth = 0u;
    bool active = true;

    size_t total = strlen(src);
    size_t pos   = 0u;
    size_t prev_end_pos = (size_t)-1;
    uint32_t line = 1u;
    uint32_t col  = 1u;

    while (pos < total) {
        size_t rem = total - pos;
        const char *cur = src + pos;

        /* 1. Conditional compilation directives (always scanned, even when inactive) */
        if (d->enabled && d->prefix &&
            (!d->line_start || at_line_start(src, pos)) &&
            starts_with_str(cur, rem, d->prefix, d->case_insensitive)) {
            size_t plen = strlen(d->prefix);
            size_t slen = (d->suffix && d->suffix[0]) ? strlen(d->suffix) : 1u;
            size_t end_off = plen;
            bool found_end = false;
            while (pos + end_off < total) {
                if (d->suffix && d->suffix[0] == '\n') {
                    if (src[pos + end_off] == '\n') {
                        found_end = true;
                        break;
                    }
                } else if (d->suffix && starts_with_str(src + pos + end_off, total - (pos + end_off),
                                                        d->suffix, d->case_insensitive)) {
                    found_end = true;
                    break;
                }
                end_off++;
            }
            const char *body     = cur + plen;
            size_t      body_len = end_off - plen;
            size_t      consume  = found_end ? (end_off + slen) : end_off;

            /* Trim whitespace and split into cmd + arg */
            size_t bi = 0u;
            while (bi < body_len && isspace((unsigned char)body[bi])) bi++;
            size_t cmd_s = bi;
            while (bi < body_len && !isspace((unsigned char)body[bi])) bi++;
            size_t cmd_len = bi - cmd_s;
            while (bi < body_len && isspace((unsigned char)body[bi])) bi++;
            size_t arg_s = bi;
            while (bi < body_len && !isspace((unsigned char)body[bi])) bi++;
            size_t arg_len = bi - arg_s;

            if (d->kw_ifdef && eq_str(body + cmd_s, cmd_len, d->kw_ifdef, d->case_insensitive)) {
                if (cond_depth >= 64u) {
                    snprintf(err, err_cap, "%s:%u:%u: conditional nesting too deep", filename, line, col);
                    PIR_VEC_FREE(&defs.names);
                    boot_token_stream_free(out);
                    return false;
                }
                bool cond = active && (arg_len > 0u) && dir_def_has(&defs, body + arg_s, arg_len);
                cond_parent[cond_depth] = active;
                cond_active[cond_depth] = cond;
                cond_taken[cond_depth]  = cond;
                cond_else[cond_depth]   = false;
                cond_depth++;
                active = cond;
                advance_pos(cur, consume, &line, &col);
                pos += consume;
                continue;
            }
            if (d->kw_ifndef && eq_str(body + cmd_s, cmd_len, d->kw_ifndef, d->case_insensitive)) {
                if (cond_depth >= 64u) {
                    snprintf(err, err_cap, "%s:%u:%u: conditional nesting too deep", filename, line, col);
                    PIR_VEC_FREE(&defs.names);
                    boot_token_stream_free(out);
                    return false;
                }
                bool cond = active && (arg_len > 0u) && !dir_def_has(&defs, body + arg_s, arg_len);
                cond_parent[cond_depth] = active;
                cond_active[cond_depth] = cond;
                cond_taken[cond_depth]  = cond;
                cond_else[cond_depth]   = false;
                cond_depth++;
                active = cond;
                advance_pos(cur, consume, &line, &col);
                pos += consume;
                continue;
            }
            if (d->kw_elif && eq_str(body + cmd_s, cmd_len, d->kw_elif, d->case_insensitive)) {
                if (cond_depth == 0u || cond_else[cond_depth - 1u]) {
                    snprintf(err, err_cap, "%s:%u:%u: unexpected elif directive", filename, line, col);
                    PIR_VEC_FREE(&defs.names);
                    boot_token_stream_free(out);
                    return false;
                }
                bool p_act = cond_parent[cond_depth - 1u];
                bool taken = cond_taken[cond_depth - 1u];
                bool cond  = p_act && !taken && (arg_len > 0u) &&
                             dir_def_has(&defs, body + arg_s, arg_len);
                if (cond) cond_taken[cond_depth - 1u] = true;
                cond_active[cond_depth - 1u] = cond;
                active = cond;
                advance_pos(cur, consume, &line, &col);
                pos += consume;
                continue;
            }
            if (d->kw_else && eq_str(body + cmd_s, cmd_len, d->kw_else, d->case_insensitive)) {
                if (cond_depth == 0u || cond_else[cond_depth - 1u]) {
                    snprintf(err, err_cap, "%s:%u:%u: unexpected else directive", filename, line, col);
                    PIR_VEC_FREE(&defs.names);
                    boot_token_stream_free(out);
                    return false;
                }
                cond_else[cond_depth - 1u]   = true;
                bool p_act = cond_parent[cond_depth - 1u];
                bool taken = cond_taken[cond_depth - 1u];
                cond_active[cond_depth - 1u] = p_act && !taken;
                cond_taken[cond_depth - 1u]  = true;
                active = cond_active[cond_depth - 1u];
                advance_pos(cur, consume, &line, &col);
                pos += consume;
                continue;
            }
            if (d->kw_endif && eq_str(body + cmd_s, cmd_len, d->kw_endif, d->case_insensitive)) {
                if (cond_depth == 0u) {
                    snprintf(err, err_cap, "%s:%u:%u: unexpected endif directive", filename, line, col);
                    PIR_VEC_FREE(&defs.names);
                    boot_token_stream_free(out);
                    return false;
                }
                cond_depth--;
                active = (cond_depth == 0u) ? true : cond_active[cond_depth - 1u];
                advance_pos(cur, consume, &line, &col);
                pos += consume;
                continue;
            }
            if (d->kw_define && eq_str(body + cmd_s, cmd_len, d->kw_define, d->case_insensitive)) {
                if (active && arg_len > 0u) {
                    dir_def_add(&defs, arena, body + arg_s, arg_len);
                }
                advance_pos(cur, consume, &line, &col);
                pos += consume;
                continue;
            }
            if (d->kw_undef && eq_str(body + cmd_s, cmd_len, d->kw_undef, d->case_insensitive)) {
                if (active && arg_len > 0u) {
                    dir_def_del(&defs, body + arg_s, arg_len);
                }
                advance_pos(cur, consume, &line, &col);
                pos += consume;
                continue;
            }
            /* Unknown compiler directive (e.g. {$MODE ...}) -> skip cleanly */
            advance_pos(cur, consume, &line, &col);
            pos += consume;
            continue;
        }

        /* 2. Skip rules (whitespace, line/block/nested comments — also skip comments in inactive branches) */
        bool skipped = false;
        for (uint32_t i = 0u; i < lex->skips.len; ++i) {
            const BootSkipRule *sr = &lex->skips.data[i];
            size_t slen = 0u;
            int r = try_skip_rule(sr, cur, rem, &slen);
            if (r < 0) {
                snprintf(err, err_cap, "%s:%u:%u: unterminated comment '%s'",
                         filename, line, col, sr->open_str);
                PIR_VEC_FREE(&defs.names);
                boot_token_stream_free(out);
                return false;
            }
            if (r > 0) {
                advance_pos(cur, slen, &line, &col);
                pos += slen;
                skipped = true;
                break;
            }
        }
        if (skipped) continue;

        /* 3. If inside inactive conditional branch, advance 1 char */
        if (!active) {
            advance_pos(cur, 1u, &line, &col);
            pos++;
            continue;
        }

        /* 4. Longest match across token regexes (honoring context guards) and punctuation */
        size_t   best_len   = 0u;
        uint32_t best_kind  = 0u;
        bool     best_is_kw = false;

        for (uint32_t i = 0u; i < lex->tokens.len; ++i) {
            const BootTokRule *tr = &lex->tokens.data[i];
            if (!tr->rx) continue; /* synthetic layout token (INDENT/DEDENT/NEWLINE) */
            if (!tok_ctx_allows(lex, tr, out, line, pos, prev_end_pos)) continue;
            size_t m = rx_match_longest(tr->rx, cur, rem);
            if (m <= best_len) continue;
            if (tr->followed_by &&
                rx_match_longest(tr->followed_by, cur + m, rem - m) == 0u) {
                continue;
            }
            if (tr->not_followed_by &&
                rx_match_longest(tr->not_followed_by, cur + m, rem - m) > 0u) {
                continue;
            }
            best_len  = m;
            best_kind = tr->kind_id;
        }

        for (uint32_t i = 0u; i < lex->puncts.len; ++i) {
            size_t plen = lex->puncts.data[i].len;
            if (plen <= best_len) break; /* sorted longest-first */
            if (plen <= rem && memcmp(cur, lex->puncts.data[i].text, plen) == 0) {
                best_len  = plen;
                best_kind = STOK_PUNCT;
                break;
            }
        }

        if (best_len == 0u) {
            snprintf(err, err_cap, "%s:%u:%u: unexpected character '%c' (0x%02x)",
                     filename, line, col,
                     isprint((unsigned char)*cur) ? *cur : '?',
                     (unsigned)(unsigned char)*cur);
            PIR_VEC_FREE(&defs.names);
            boot_token_stream_free(out);
            return false;
        }

        if (best_kind >= STOK_TOKEN_BASE && is_keyword(lex, cur, best_len)) {
            best_is_kw = true;
        }

        SrcToken tok;
        tok.kind    = best_is_kw ? STOK_KW : best_kind;
        tok.text    = pir_arena_strndup(arena, cur, best_len);
        tok.file_id = file_id;
        tok.line    = line;
        tok.col     = col;
        ts_push(out, tok);

        advance_pos(cur, best_len, &line, &col);
        pos += best_len;
        prev_end_pos = pos;
    }

    if (cond_depth > 0u) {
        snprintf(err, err_cap, "%s:%u:%u: unterminated conditional directive", filename, line, col);
        PIR_VEC_FREE(&defs.names);
        boot_token_stream_free(out);
        return false;
    }

    if (lex->layout.enabled && out->len > 0u) {
        const BootLayoutSpec *ly = &lex->layout;
        SrcToken *raw = out->tokens;
        uint32_t  raw_len = out->len;
        out->tokens = NULL;
        out->len    = 0u;
        out->cap    = 0u;

        uint32_t indent_stack[256];
        uint32_t sp = 0u;
        indent_stack[sp++] = raw[0].col;
        int32_t bracket_depth = 0;
        SrcToken prev = raw[0];
        bool have_prev = false;

        for (uint32_t i = 0u; i < raw_len; ++i) {
            SrcToken t = raw[i];
            if (have_prev && t.line != prev.line && bracket_depth == 0) {
                bool cont = false;
                size_t prev_len = strlen(prev.text);
                for (uint32_t ci = 0u; ci < ly->continue_after.len; ++ci) {
                    if (eq_str(prev.text, prev_len, ly->continue_after.data[ci], lex->case_insensitive)) {
                        cont = true;
                        break;
                    }
                }
                if (!cont) {
                    if (ly->newline_kind != 0u) {
                        SrcToken nl_tok = { ly->newline_kind, "\n", file_id, prev.line, prev.col };
                        ts_push(out, nl_tok);
                    }
                    if (t.col > indent_stack[sp - 1u]) {
                        if (sp >= 256u) {
                            free(raw);
                            snprintf(err, err_cap, "%s:%u:%u: indentation nesting too deep",
                                     filename, t.line, t.col);
                            PIR_VEC_FREE(&defs.names);
                            boot_token_stream_free(out);
                            return false;
                        }
                        indent_stack[sp++] = t.col;
                        if (ly->indent_kind != 0u) {
                            SrcToken ind_tok = { ly->indent_kind, "", file_id, t.line, t.col };
                            ts_push(out, ind_tok);
                        }
                    } else if (t.col < indent_stack[sp - 1u]) {
                        while (sp > 1u && t.col < indent_stack[sp - 1u]) {
                            sp--;
                            if (ly->dedent_kind != 0u) {
                                SrcToken ded_tok = { ly->dedent_kind, "", file_id, t.line, t.col };
                                ts_push(out, ded_tok);
                            }
                        }
                    }
                }
            }

            ts_push(out, t);

            for (uint32_t bi = 0u; bi < ly->open_brackets.len; ++bi) {
                if (strcmp(t.text, ly->open_brackets.data[bi]) == 0) {
                    bracket_depth++;
                    break;
                }
                if (strcmp(t.text, ly->close_brackets.data[bi]) == 0) {
                    if (bracket_depth > 0) bracket_depth--;
                    break;
                }
            }
            prev = t;
            have_prev = true;
        }

        if (have_prev && ly->newline_kind != 0u) {
            SrcToken nl_tok = { ly->newline_kind, "\n", file_id, prev.line, prev.col };
            ts_push(out, nl_tok);
        }
        while (sp > 1u) {
            sp--;
            if (ly->dedent_kind != 0u) {
                SrcToken ded_tok = { ly->dedent_kind, "", file_id, line, col };
                ts_push(out, ded_tok);
            }
        }
        free(raw);
    }

    SrcToken eof_tok = { STOK_EOF, "", file_id, line, col };
    ts_push(out, eof_tok);
    PIR_VEC_FREE(&defs.names);
    return true;
}

void boot_token_stream_free(SrcTokenStream *ts) {
    free(ts->tokens);
    ts->tokens = NULL;
    ts->len    = 0u;
    ts->cap    = 0u;
}
