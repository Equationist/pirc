/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Configurable source lexer driven by PmlSpec (regex subset, nested comments,
 * Pascal/C strings, case sensitivity, and INDENT/DEDENT layout).
 */

#include "boot/boot.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================= */
/* Lightweight Anchored Regex Subset Matcher                                 */
/* Supports: literal, ., \d/\w/\s/escapes, [a-z_], [^...], *, +, ?, (...), | */
/* ========================================================================= */

static bool re_match_class(const char *pat, size_t *ppos, char ch) {
    size_t p = *ppos + 1; /* skip '[' */
    bool neg = false;
    if (pat[p] == '^') {
        neg = true;
        p++;
    }
    bool hit = false;
    while (pat[p] && pat[p] != ']') {
        char c1 = pat[p++];
        if (c1 == '\\' && pat[p]) c1 = pat[p++];
        if (pat[p] == '-' && pat[p + 1] && pat[p + 1] != ']') {
            p++;
            char c2 = pat[p++];
            if (c2 == '\\' && pat[p]) c2 = pat[p++];
            if ((unsigned char)ch >= (unsigned char)c1 &&
                (unsigned char)ch <= (unsigned char)c2) {
                hit = true;
            }
        } else {
            if (ch == c1) hit = true;
        }
    }
    if (pat[p] == ']') p++;
    *ppos = p;
    return neg ? !hit : hit;
}

static size_t re_skip_atom(const char *pat, size_t p) {
    if (pat[p] == '\\' && pat[p + 1]) return p + 2;
    if (pat[p] == '[') {
        p++;
        if (pat[p] == '^') p++;
        while (pat[p] && pat[p] != ']') {
            if (pat[p] == '\\' && pat[p + 1]) p += 2;
            else p++;
        }
        return pat[p] == ']' ? p + 1 : p;
    }
    if (pat[p] == '(') {
        int depth = 1;
        p++;
        while (pat[p] && depth > 0) {
            if (pat[p] == '\\' && pat[p + 1]) { p += 2; continue; }
            if (pat[p] == '[') { p = re_skip_atom(pat, p); continue; }
            if (pat[p] == '(') depth++;
            else if (pat[p] == ')') depth--;
            p++;
        }
        return p;
    }
    return pat[p] ? p + 1 : p;
}

static bool re_match_single(const char *pat, size_t p, char ch) {
    if (ch == '\0') return false;
    if (pat[p] == '.') return ch != '\n';
    if (pat[p] == '\\' && pat[p + 1]) {
        char e = pat[p + 1];
        if (e == 'd') return isdigit((unsigned char)ch) != 0;
        if (e == 'w') return isalnum((unsigned char)ch) != 0 || ch == '_';
        if (e == 's') return isspace((unsigned char)ch) != 0;
        return ch == e;
    }
    if (pat[p] == '[') {
        size_t tmp = p;
        return re_match_class(pat, &tmp, ch);
    }
    return ch == pat[p];
}

static ptrdiff_t re_match_alt(const char *pat, size_t pstart, size_t pend,
                              const char *src, size_t spos);

/* Match a sequence of quantified atoms [pstart, pend) starting at src[spos],
   returning the longest matched end index or -1. */
static ptrdiff_t re_match_seq(const char *pat, size_t pstart, size_t pend,
                              const char *src, size_t spos) {
    if (pstart >= pend) return (ptrdiff_t)spos;

    size_t atom_end = re_skip_atom(pat, pstart);
    char q = (atom_end < pend && (pat[atom_end] == '*' || pat[atom_end] == '+' || pat[atom_end] == '?'))
             ? pat[atom_end] : '\0';
    size_t next_p = q ? atom_end + 1 : atom_end;

    if (pat[pstart] == '(') {
        /* Grouped sub-expression */
        size_t inner_start = pstart + 1;
        size_t inner_end = atom_end - 1;
        if (q == '\0') {
            ptrdiff_t mid = re_match_alt(pat, inner_start, inner_end, src, spos);
            if (mid < 0) return -1;
            return re_match_seq(pat, next_p, pend, src, (size_t)mid);
        }
        /* Collect greedy repetition positions */
        size_t positions[256];
        size_t npos = 0;
        if (q == '*' || q == '?') positions[npos++] = spos;
        size_t cur = spos;
        size_t max_reps = (q == '?') ? 1 : 255;
        for (size_t r = 0; r < max_reps && npos < 256; r++) {
            ptrdiff_t nxt = re_match_alt(pat, inner_start, inner_end, src, cur);
            if (nxt < 0 || (size_t)nxt == cur) break;
            cur = (size_t)nxt;
            positions[npos++] = cur;
        }
        for (size_t k = npos; k > 0; k--) {
            ptrdiff_t res = re_match_seq(pat, next_p, pend, src, positions[k - 1]);
            if (res >= 0) return res;
        }
        return -1;
    }

    if (q == '\0') {
        if (!re_match_single(pat, pstart, src[spos])) return -1;
        return re_match_seq(pat, next_p, pend, src, spos + 1);
    }

    size_t min_rep = (q == '+') ? 1 : 0;
    size_t max_rep = (q == '?') ? 1 : 4096;
    size_t count = 0;
    while (count < max_rep && re_match_single(pat, pstart, src[spos + count])) {
        count++;
    }
    if (count < min_rep) return -1;
    for (size_t k = count + 1; k > min_rep; k--) {
        ptrdiff_t res = re_match_seq(pat, next_p, pend, src, spos + (k - 1));
        if (res >= 0) return res;
    }
    return -1;
}

static ptrdiff_t re_match_alt(const char *pat, size_t pstart, size_t pend,
                              const char *src, size_t spos) {
    ptrdiff_t best = -1;
    size_t seg_start = pstart;
    int depth = 0;
    for (size_t p = pstart; p <= pend; p++) {
        if (p < pend && pat[p] == '\\' && p + 1 < pend) { p++; continue; }
        if (p < pend && pat[p] == '[') { p = re_skip_atom(pat, p) - 1; continue; }
        if (p < pend && pat[p] == '(') depth++;
        else if (p < pend && pat[p] == ')') depth--;
        else if (p == pend || (pat[p] == '|' && depth == 0)) {
            ptrdiff_t res = re_match_seq(pat, seg_start, p, src, spos);
            if (res > best) best = res;
            seg_start = p + 1;
        }
    }
    return best;
}

static size_t re_match_prefix(const char *pat, const char *src) {
    if (!pat || !pat[0]) return 0;
    ptrdiff_t end = re_match_alt(pat, 0, strlen(pat), src, 0);
    return (end > 0) ? (size_t)end : 0;
}

/* ========================================================================= */
/* Helpers for Integer Parsing & Keyword Lookup                              */
/* ========================================================================= */

static uint64_t parse_int_literal(const char *s, size_t len, bool octal_leading_zero) {
    char buf[128];
    size_t j = 0;
    for (size_t i = 0; i < len && j + 1 < sizeof(buf); i++) {
        if (s[i] != '_' && s[i] != ' ') buf[j++] = s[i];
    }
    buf[j] = '\0';
    if (buf[0] == '$') {
        return (uint64_t)strtoull(buf + 1, NULL, 16);
    }
    if (buf[0] == '0' && (buf[1] == 'x' || buf[1] == 'X')) {
        return (uint64_t)strtoull(buf + 2, NULL, 16);
    }
    if (buf[0] == '0' && (buf[1] == 'b' || buf[1] == 'B')) {
        return (uint64_t)strtoull(buf + 2, NULL, 2);
    }
    if (buf[0] == '0' && (buf[1] == 'o' || buf[1] == 'O')) {
        return (uint64_t)strtoull(buf + 2, NULL, 8);
    }
    if (buf[0] == '%') {
        return (uint64_t)strtoull(buf + 1, NULL, 2);
    }
    /* Algol 68 radix literal: 2r..., 4r..., 8r..., 16r... */
    char *rpos = strchr(buf, 'r');
    if (rpos && rpos > buf && rpos[1] != '\0') {
        bool digits_before = true;
        for (const char *p = buf; p < rpos; p++) {
            if (!isdigit((unsigned char)*p)) { digits_before = false; break; }
        }
        if (digits_before) {
            long base = strtol(buf, NULL, 10);
            if (base == 2 || base == 4 || base == 8 || base == 16) {
                return (uint64_t)strtoull(rpos + 1, NULL, (int)base);
            }
        }
    }
    /* Ada based literal: base#digits# (e.g. 16#FF#, 2#1010#) */
    char *hash1 = strchr(buf, '#');
    if (hash1 && hash1 > buf) {
        long base = strtol(buf, NULL, 10);
        if (base >= 2 && base <= 36) {
            return (uint64_t)strtoull(hash1 + 1, NULL, (int)base);
        }
    }
    /* Modula-2 / Intel / Oberon trailing suffixes:
     *   H/h, X/x -> hexadecimal (0FFH, 22X)
     *   B/b, C/c -> octal (377C, 10000B)
     *   D/d      -> decimal long integer (2147483647D) */
    if (j > 1) {
        char suf = buf[j - 1];
        if (suf == 'H' || suf == 'h' || suf == 'X' || suf == 'x') {
            buf[j - 1] = '\0';
            return (uint64_t)strtoull(buf, NULL, 16);
        }
        if (suf == 'B' || suf == 'b' || suf == 'C' || suf == 'c') {
            buf[j - 1] = '\0';
            return (uint64_t)strtoull(buf, NULL, 8);
        }
        if (suf == 'D' || suf == 'd') {
            buf[j - 1] = '\0';
            return (uint64_t)strtoull(buf, NULL, 10);
        }
    }
    if (octal_leading_zero && buf[0] == '0' && j > 1 && buf[1] >= '0' && buf[1] <= '7') {
        return (uint64_t)strtoull(buf + 1, NULL, 8);
    }
    return (uint64_t)strtoull(buf, NULL, 10);
}

static bool is_valid_char_lit(const char *s, size_t i, char q, EscapeMode mode) {
    if (s[i] != q) return false;
    if (mode == ESC_PASCAL) {
        if (s[i + 1] == q && s[i + 2] == q && s[i + 3] == q) return true;
        return s[i + 1] != '\0' && s[i + 1] != '\n' && s[i + 1] != '\r' &&
               s[i + 1] != q && s[i + 2] == q;
    }
    if (mode == ESC_C && s[i + 1] == '\\') {
        if (s[i + 2] == '\0' || s[i + 2] == '\n' || s[i + 2] == '\r') return false;
        if (s[i + 2] == 'x') {
            size_t k = i + 3;
            int digits = 0;
            while (digits < 2 && isxdigit((unsigned char)s[k])) { k++; digits++; }
            return digits > 0 && s[k] == q;
        }
        if (s[i + 2] >= '0' && s[i + 2] <= '7') {
            size_t k = i + 2;
            int digits = 0;
            while (digits < 3 && s[k] >= '0' && s[k] <= '7') { k++; digits++; }
            return s[k] == q;
        }
        if (s[i + 2] == 'u') {
            size_t k = i + 3;
            int digits = 0;
            while (digits < 4 && isxdigit((unsigned char)s[k])) { k++; digits++; }
            return digits == 4 && s[k] == q;
        }
        return s[i + 3] == q;
    }
    return s[i + 1] != '\0' && s[i + 1] != '\n' && s[i + 1] != '\r' &&
           s[i + 1] != q && s[i + 2] == q;
}

static bool is_keyword(const PmlSpec *spec, const char *canon) {
    for (uint32_t i = 0; i < spec->lexer.n_keywords; i++) {
        if (spec->lexer.keywords[i] == canon || strcmp(spec->lexer.keywords[i], canon) == 0) {
            return true;
        }
    }
    return false;
}

static int32_t find_type_keyword(const PmlSpec *spec, const char *canon) {
    for (uint32_t i = 0; i < spec->ntypes; i++) {
        if (spec->types[i].keyword == canon || strcmp(spec->types[i].keyword, canon) == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

static bool starts_with(const char *s, const char *prefix) {
    size_t len = strlen(prefix);
    return len > 0 && strncmp(s, prefix, len) == 0;
}

static bool match_comment_delim(const char *src, size_t pos, const char *delim) {
    size_t dlen = strlen(delim);
    if (dlen == 0 || strncmp(src + pos, delim, dlen) != 0) return false;
    if (isalpha((unsigned char)delim[0])) {
        bool up = isupper((unsigned char)delim[0]) != 0;
        if (pos > 0 && isalpha((unsigned char)src[pos - 1]) &&
            ((isupper((unsigned char)src[pos - 1]) != 0) == up)) {
            return false;
        }
        bool end_up = isupper((unsigned char)delim[dlen - 1]) != 0;
        if (isalpha((unsigned char)src[pos + dlen]) &&
            ((isupper((unsigned char)src[pos + dlen]) != 0) == end_up)) {
            return false;
        }
    }
    return true;
}

/* ========================================================================= */
/* Source Lexer Driver                                                       */
/* ========================================================================= */

typedef struct TokBuf {
    Token *data;
    uint32_t count;
    uint32_t cap;
} TokBuf;

static void tokbuf_push(TokBuf *tb, Token t) {
    if (tb->count >= tb->cap) {
        tb->cap = tb->cap ? tb->cap * 2 : 512;
        tb->data = (Token *)realloc(tb->data, sizeof(Token) * tb->cap);
        if (!tb->data) abort();
    }
    tb->data[tb->count++] = t;
}

static bool scan_escaped_string(const char *s, size_t *pos, uint32_t *line, uint32_t *col,
                                char quote, EscapeMode mode, bool pascal_hash,
                                char **out_buf, size_t *out_len,
                                const char *filename, FILE *err) {
    size_t cap = 128;
    char *buf = (char *)malloc(cap);
    if (!buf) abort();
    size_t len = 0;
    size_t i = *pos;

    bool more = true;
    while (more) {
        more = false;
        if (s[i] == quote) {
            uint32_t sline = *line, scol = *col;
            i++; (*col)++;
            while (s[i] != '\0') {
                if (s[i] == quote) {
                    if (mode == ESC_PASCAL && s[i + 1] == quote) {
                        if (len + 2 >= cap) { cap *= 2; buf = (char *)realloc(buf, cap); }
                        buf[len++] = quote;
                        i += 2; *col += 2;
                        continue;
                    }
                    i++; (*col)++;
                    goto piece_done;
                }
                char ch = s[i++];
                if (ch == '\n') { (*line)++; *col = 1; } else { (*col)++; }
                if (mode == ESC_C && ch == '\\' && s[i] != '\0') {
                    char e = s[i++]; (*col)++;
                    switch (e) {
                    case 'n': ch = '\n'; break;
                    case 'r': ch = '\r'; break;
                    case 't': ch = '\t'; break;
                    case 'a': ch = '\a'; break;
                    case 'b': ch = '\b'; break;
                    case 'f': ch = '\f'; break;
                    case 'v': ch = '\v'; break;
                    case '\\': ch = '\\'; break;
                    case '"': ch = '"'; break;
                    case '\'': ch = '\''; break;
                    case '?': ch = '?'; break;
                    case '0': case '1': case '2': case '3':
                    case '4': case '5': case '6': case '7': {
                        unsigned val = (unsigned)(e - '0');
                        for (int k = 0; k < 2 && s[i] >= '0' && s[i] <= '7'; k++) {
                            val = val * 8u + (unsigned)(s[i++] - '0');
                            (*col)++;
                        }
                        ch = (char)(val & 0xFFu);
                        break;
                    }
                    case 'x': {
                        unsigned val = 0;
                        for (int k = 0; k < 2 && isxdigit((unsigned char)s[i]); k++) {
                            char h = s[i++]; (*col)++;
                            val = val * 16u + (unsigned)(isdigit((unsigned char)h) ? (h - '0') : (tolower((unsigned char)h) - 'a' + 10));
                        }
                        ch = (char)(val & 0xFFu);
                        break;
                    }
                    case 'u': {
                        unsigned cp = 0;
                        int digits = 0;
                        while (digits < 4 && isxdigit((unsigned char)s[i])) {
                            char h = s[i++]; (*col)++;
                            cp = cp * 16u + (unsigned)(isdigit((unsigned char)h) ? (h - '0') : (tolower((unsigned char)h) - 'a' + 10));
                            digits++;
                        }
                        if (digits == 4) {
                            if (len + 4 >= cap) { cap *= 2; buf = (char *)realloc(buf, cap); if (!buf) abort(); }
                            if (cp < 0x80u) {
                                buf[len++] = (char)cp;
                            } else if (cp < 0x800u) {
                                buf[len++] = (char)(0xC0u | (cp >> 6));
                                buf[len++] = (char)(0x80u | (cp & 0x3Fu));
                            } else {
                                buf[len++] = (char)(0xE0u | (cp >> 12));
                                buf[len++] = (char)(0x80u | ((cp >> 6) & 0x3Fu));
                                buf[len++] = (char)(0x80u | (cp & 0x3Fu));
                            }
                            continue;
                        }
                        ch = 'u';
                        break;
                    }
                    default: ch = e; break;
                    }
                }
                if (len + 2 >= cap) { cap *= 2; buf = (char *)realloc(buf, cap); }
                buf[len++] = ch;
            }
            fprintf(err, "%s:%u:%u: lex error: unterminated string literal\n", filename, sline, scol);
            free(buf);
            return false;
        } else if (pascal_hash && s[i] == '#') {
            i++; (*col)++;
            unsigned val = 0;
            if (s[i] == '$') {
                i++; (*col)++;
                while (isxdigit((unsigned char)s[i])) {
                    char h = s[i++]; (*col)++;
                    val = val * 16 + (unsigned)(isdigit((unsigned char)h) ? (h - '0') : (tolower((unsigned char)h) - 'a' + 10));
                }
            } else {
                while (isdigit((unsigned char)s[i])) {
                    val = val * 10 + (unsigned)(s[i++] - '0');
                    (*col)++;
                }
            }
            if (len + 2 >= cap) { cap *= 2; buf = (char *)realloc(buf, cap); }
            buf[len++] = (char)(val & 0xFFu);
        }
piece_done:
        /* Pascal allows adjacent 'foo'#10'bar' literals */
        if (pascal_hash && (s[i] == quote || (s[i] == '#' && (isdigit((unsigned char)s[i + 1]) || s[i + 1] == '$')))) {
            more = true;
        }
    }

    buf[len] = '\0';
    *pos = i;
    *out_buf = buf;
    *out_len = len;
    return true;
}

bool boot_lex_source(PmlSpec *spec, const char *src, const char *filename,
                     TokenStream *out, FILE *err) {
    TokBuf tb;
    memset(&tb, 0, sizeof(tb));

    const LexerSpec *lx = &spec->lexer;
    const char *ident_re = lx->ident_re ? lx->ident_re : "[A-Za-z_][A-Za-z0-9_]*";
    const char *int_re   = lx->int_re   ? lx->int_re   : "0[xX][0-9A-Fa-f]+|[0-9]+";
    const char *float_re = lx->float_re;

    size_t i = 0;
    uint32_t line = 1;
    uint32_t col = 1;

    /* Indentation state for layout = Indented */
    uint32_t indent_stack[128];
    uint32_t indent_top = 0;
    indent_stack[0] = 0;
    bool at_line_start = (lx->layout == LAYOUT_INDENTED);
    int paren_depth = 0;

    while (src[i] != '\0') {
        /* Handle indentation at start of line in Indented mode */
        if (at_line_start && paren_depth == 0) {
            uint32_t spaces = 0;
            size_t j = i;
            while (src[j] == ' ' || src[j] == '\t') {
                spaces += (src[j] == '\t') ? 4 : 1;
                j++;
            }
            /* Skip blank lines or comment-only lines */
            if (src[j] == '\r' || src[j] == '\n') {
                if (src[j] == '\r') j++;
                if (src[j] == '\n') j++;
                i = j;
                line++;
                col = 1;
                continue;
            }
            bool is_line_cmt = false;
            for (uint32_t c = 0; c < lx->n_line_comments; c++) {
                if (starts_with(src + j, lx->line_comments[c])) {
                    is_line_cmt = true;
                    break;
                }
            }
            if (is_line_cmt) {
                i = j;
                while (src[i] && src[i] != '\n') i++;
                if (src[i] == '\n') { i++; line++; col = 1; }
                continue;
            }
            if (src[j] == '\0') {
                i = j;
                break;
            }
            col += (uint32_t)(j - i);
            i = j;
            at_line_start = false;

            if (spaces > indent_stack[indent_top]) {
                if (indent_top + 1 >= 128) {
                    fprintf(err, "%s:%u:%u: lex error: indentation nesting depth exceeded (max 127)\n",
                            filename, line, col);
                    free(tb.data);
                    return false;
                }
                indent_stack[++indent_top] = spaces;
                Token t; memset(&t, 0, sizeof(t));
                t.kind = TOK_INDENT;
                t.text = intern_s(&spec->intern, "<INDENT>");
                t.canon = t.text;
                t.line = line; t.col = col;
                tokbuf_push(&tb, t);
            } else {
                while (indent_top > 0 && spaces < indent_stack[indent_top]) {
                    indent_top--;
                    Token t; memset(&t, 0, sizeof(t));
                    t.kind = TOK_DEDENT;
                    t.text = intern_s(&spec->intern, "<DEDENT>");
                    t.canon = t.text;
                    t.line = line; t.col = col;
                    tokbuf_push(&tb, t);
                }
            }
        }

        /* Skip horizontal whitespace */
        if (src[i] == ' ' || src[i] == '\t' || src[i] == '\r') {
            i++; col++;
            continue;
        }
        /* Line continuation (e.g. `\` before optional spaces + newline) */
        if (lx->line_continue && lx->line_continue[0] && starts_with(src + i, lx->line_continue)) {
            size_t k = i + strlen(lx->line_continue);
            while (src[k] == ' ' || src[k] == '\t') k++;
            if (src[k] == '\r') k++;
            if (src[k] == '\n') {
                i = k + 1;
                line++;
                col = 1;
                continue;
            }
        }
        if (src[i] == '\n') {
            if ((lx->layout == LAYOUT_INDENTED || lx->layout == LAYOUT_NEWLINES) && paren_depth == 0) {
                if (tb.count > 0 && tb.data[tb.count - 1].kind != TOK_NEWLINE &&
                    tb.data[tb.count - 1].kind != TOK_INDENT) {
                    Token t; memset(&t, 0, sizeof(t));
                    t.kind = TOK_NEWLINE;
                    t.text = intern_s(&spec->intern, "<NEWLINE>");
                    t.canon = t.text;
                    t.line = line; t.col = col;
                    tokbuf_push(&tb, t);
                }
                if (lx->layout == LAYOUT_INDENTED) at_line_start = true;
            }
            i++; line++; col = 1;
            continue;
        }

        /* Line comments */
        bool skipped_comment = false;
        for (uint32_t c = 0; c < lx->n_line_comments; c++) {
            if (starts_with(src + i, lx->line_comments[c])) {
                while (src[i] && src[i] != '\n') { i++; col++; }
                skipped_comment = true;
                break;
            }
        }
        if (skipped_comment) continue;

        /* Block comments */
        for (uint32_t c = 0; c < lx->n_block_comments; c++) {
            const BlockCommentSpec *bc = &lx->block_comments[c];
            size_t olen = strlen(bc->open);
            size_t clen = strlen(bc->close);
            if (match_comment_delim(src, i, bc->open)) {
                uint32_t sline = line, scol = col;
                i += olen; col += (uint32_t)olen;
                int depth = 1;
                while (src[i] && depth > 0) {
                    if (bc->nested && match_comment_delim(src, i, bc->open)) {
                        depth++;
                        i += olen; col += (uint32_t)olen;
                    } else if (match_comment_delim(src, i, bc->close)) {
                        depth--;
                        i += clen; col += (uint32_t)clen;
                    } else {
                        if (src[i] == '\n') { line++; col = 1; } else { col++; }
                        i++;
                    }
                }
                if (depth > 0) {
                    fprintf(err, "%s:%u:%u: lex error: unterminated block comment\n", filename, sline, scol);
                    free(tb.data);
                    return false;
                }
                skipped_comment = true;
                break;
            }
        }
        if (skipped_comment) continue;

        uint32_t tline = line, tcol = col;

        /* String literal(s) (including multi-char raw strings & Pascal #NN char-code literals) */
        const StringLitSpec *matched_sl = NULL;
        for (uint32_t si = 0; si < lx->n_string_lits; si++) {
            const StringLitSpec *sl = &lx->string_lits[si];
            if (sl->open && sl->open[0] && starts_with(src + i, sl->open)) {
                matched_sl = sl;
                break;
            }
            if (sl->pascal_hash && src[i] == '#' &&
                (isdigit((unsigned char)src[i + 1]) || src[i + 1] == '$')) {
                matched_sl = sl;
                break;
            }
        }
        if (matched_sl) {
            char *buf = NULL;
            size_t blen = 0;
            size_t olen = strlen(matched_sl->open);
            size_t clen = strlen(matched_sl->close);
            if (matched_sl->escape == ESC_RAW && (olen > 1 || clen > 1 || matched_sl->open[0] != matched_sl->close[0])) {
                uint32_t sline = line, scol = col;
                i += olen; col += (uint32_t)olen;
                size_t cap = 128;
                buf = (char *)malloc(cap);
                if (!buf) abort();
                bool closed = false;
                while (src[i] != '\0') {
                    if (starts_with(src + i, matched_sl->close)) {
                        i += clen; col += (uint32_t)clen;
                        closed = true;
                        break;
                    }
                    char ch = src[i++];
                    if (ch == '\n') { line++; col = 1; } else { col++; }
                    if (blen + 2 >= cap) { cap *= 2; buf = (char *)realloc(buf, cap); if (!buf) abort(); }
                    buf[blen++] = ch;
                }
                if (!closed) {
                    fprintf(err, "%s:%u:%u: lex error: unterminated raw string literal\n", filename, sline, scol);
                    free(buf);
                    free(tb.data);
                    return false;
                }
                buf[blen] = '\0';
            } else {
                if (!scan_escaped_string(src, &i, &line, &col, matched_sl->open[0],
                                         matched_sl->escape, matched_sl->pascal_hash,
                                         &buf, &blen, filename, err)) {
                    free(tb.data);
                    return false;
                }
            }
            Token t; memset(&t, 0, sizeof(t));
            t.kind = TOK_STRING;
            t.text = intern_n(&spec->intern, buf, blen);
            t.canon = t.text;
            t.ival = (int64_t)blen;
            t.line = tline; t.col = tcol;
            tokbuf_push(&tb, t);
            free(buf);
            continue;
        }

        /* Fallback-safe char literal (only consumes if single char/escape closes on same line) */
        if (lx->char_quote && is_valid_char_lit(src, i, lx->char_quote, lx->char_escape)) {
            char *buf = NULL;
            size_t blen = 0;
            if (!scan_escaped_string(src, &i, &line, &col, lx->char_quote,
                                     lx->char_escape, false,
                                     &buf, &blen, filename, err)) {
                free(tb.data);
                return false;
            }
            Token t; memset(&t, 0, sizeof(t));
            t.kind = TOK_CHAR;
            t.text = intern_n(&spec->intern, buf, blen);
            t.canon = t.text;
            t.ival = (blen > 0) ? (unsigned char)buf[0] : 0;
            t.line = tline; t.col = tcol;
            tokbuf_push(&tb, t);
            free(buf);
            continue;
        }

        /* Custom declarative regex tokens (`token <name> = /regex/`) */
        bool matched_custom = false;
        for (uint32_t ci = 0; ci < lx->n_custom_tokens; ci++) {
            size_t clen = re_match_prefix(lx->custom_tokens[ci].regex, src + i);
            if (clen == 0) continue;
            /* If word-like, let longer identifiers or exact keywords/type keywords win */
            if (isalpha((unsigned char)src[i]) || src[i] == '_') {
                size_t idlen_chk = re_match_prefix(ident_re, src + i);
                if (idlen_chk > clen) continue;
                const char *raw_chk = intern_n(&spec->intern, src + i, clen);
                const char *canon_chk = spec->policy.case_sensitive
                                        ? raw_chk
                                        : intern_lower_n(&spec->intern, src + i, clen);
                if (is_keyword(spec, canon_chk) || find_type_keyword(spec, canon_chk) >= 0) {
                    continue;
                }
            }
            const char *raw = intern_n(&spec->intern, src + i, clen);
            const char *canon = spec->policy.case_sensitive
                                ? raw
                                : intern_lower_n(&spec->intern, src + i, clen);
            Token t; memset(&t, 0, sizeof(t));
            t.kind = TOK_CUSTOM;
            t.text = raw;
            t.canon = canon;
            t.type_idx = ci;
            t.line = tline; t.col = tcol;
            tokbuf_push(&tb, t);
            i += clen; col += (uint32_t)clen;
            matched_custom = true;
            break;
        }
        if (matched_custom) continue;

        /* Float literal (must check before int_lit; avoid consuming `1..5` range!) */
        size_t flen = 0;
        if (float_re) {
            flen = re_match_prefix(float_re, src + i);
        } else if (isdigit((unsigned char)src[i])) {
            size_t k = i;
            while (isdigit((unsigned char)src[k])) k++;
            if (src[k] == '.' && src[k + 1] != '.' && isdigit((unsigned char)src[k + 1])) {
                k++;
                while (isdigit((unsigned char)src[k])) k++;
                if (src[k] == 'e' || src[k] == 'E') {
                    size_t ek = k + 1;
                    if (src[ek] == '+' || src[ek] == '-') ek++;
                    if (isdigit((unsigned char)src[ek])) {
                        while (isdigit((unsigned char)src[ek])) ek++;
                        k = ek;
                    }
                }
                flen = k - i;
            } else if (src[k] == 'e' || src[k] == 'E') {
                size_t ek = k + 1;
                if (src[ek] == '+' || src[ek] == '-') ek++;
                if (isdigit((unsigned char)src[ek])) {
                    while (isdigit((unsigned char)src[ek])) ek++;
                    flen = ek - i;
                }
            }
        }
        if (flen > 0) {
            char fstack[128];
            char *clean = (flen + 1 <= sizeof(fstack)) ? fstack : (char *)malloc(flen + 1);
            if (!clean) abort();
            bool is_hex = (flen >= 2 && src[i] == '0' && (src[i + 1] == 'x' || src[i + 1] == 'X'));
            size_t cl = 0;
            for (size_t k = 0; k < flen; k++) {
                char c = src[i + k];
                if (c == '_') continue;
                if (!is_hex && (c == 'D' || c == 'd')) c = 'e';
                clean[cl++] = c;
            }
            clean[cl] = '\0';
            Token t; memset(&t, 0, sizeof(t));
            t.kind = TOK_FLOAT;
            t.text = intern_n(&spec->intern, src + i, flen);
            t.canon = t.text;
            t.fval = strtod(clean, NULL);
            if (clean != fstack) free(clean);
            t.line = tline; t.col = tcol;
            tokbuf_push(&tb, t);
            i += flen; col += (uint32_t)flen;
            continue;
        }

        /* Int literal */
        size_t ilen = re_match_prefix(int_re, src + i);
        if (ilen > 0) {
            Token t; memset(&t, 0, sizeof(t));
            t.kind = TOK_INT;
            t.text = intern_n(&spec->intern, src + i, ilen);
            t.canon = t.text;
            uint64_t uval = parse_int_literal(src + i, ilen, lx->octal_leading_zero);
            t.ival = (int64_t)uval;
            t.is_unsigned_lit = (uval > (uint64_t)INT64_MAX);
            t.line = tline; t.col = tcol;
            tokbuf_push(&tb, t);
            i += ilen; col += (uint32_t)ilen;
            continue;
        }

        /* Identifier / Keyword / Type Keyword */
        size_t idlen = re_match_prefix(ident_re, src + i);
        if (idlen > 0) {
            const char *raw = intern_n(&spec->intern, src + i, idlen);
            const char *canon = spec->policy.case_sensitive
                                ? raw
                                : intern_lower_n(&spec->intern, src + i, idlen);
            Token t; memset(&t, 0, sizeof(t));
            t.text = raw;
            t.canon = canon;
            t.line = tline; t.col = tcol;

            int32_t tidx = find_type_keyword(spec, canon);
            if (is_keyword(spec, canon)) {
                t.kind = TOK_KEYWORD;
                if (tidx >= 0) t.type_idx = (uint32_t)tidx;
            } else if (tidx >= 0) {
                t.kind = TOK_TYPE_KW;
                t.type_idx = (uint32_t)tidx;
            } else {
                t.kind = TOK_IDENT;
            }
            tokbuf_push(&tb, t);
            i += idlen; col += (uint32_t)idlen;
            continue;
        }

        /* Longest-match punctuator/operator from spec->lexer.symbols */
        const char *matched_sym = NULL;
        for (uint32_t s_idx = 0; s_idx < lx->n_symbols; s_idx++) {
            if (starts_with(src + i, lx->symbols[s_idx])) {
                matched_sym = lx->symbols[s_idx];
                break;
            }
        }
        if (matched_sym) {
            size_t slen = strlen(matched_sym);
            if (slen == 1) {
                if (matched_sym[0] == '(' || matched_sym[0] == '[') paren_depth++;
                else if (matched_sym[0] == ')' || matched_sym[0] == ']') {
                    if (paren_depth > 0) paren_depth--;
                }
            }
            Token t; memset(&t, 0, sizeof(t));
            t.kind = TOK_SYM;
            t.text = matched_sym;
            t.canon = matched_sym;
            t.line = tline; t.col = tcol;
            tokbuf_push(&tb, t);
            i += slen; col += (uint32_t)slen;
            continue;
        }

        /* Fallback single character symbol */
        if (src[i] == '(' || src[i] == '[') paren_depth++;
        else if (src[i] == ')' || src[i] == ']') {
            if (paren_depth > 0) paren_depth--;
        }
        Token t; memset(&t, 0, sizeof(t));
        t.kind = TOK_SYM;
        t.text = intern_n(&spec->intern, src + i, 1);
        t.canon = t.text;
        t.line = tline; t.col = tcol;
        tokbuf_push(&tb, t);
        i++; col++;
    }

    /* Flush trailing NEWLINE and remaining INDENT levels at EOF */
    if (lx->layout == LAYOUT_INDENTED || lx->layout == LAYOUT_NEWLINES) {
        if (tb.count > 0 && tb.data[tb.count - 1].kind != TOK_NEWLINE &&
            tb.data[tb.count - 1].kind != TOK_DEDENT) {
            Token nl; memset(&nl, 0, sizeof(nl));
            nl.kind = TOK_NEWLINE;
            nl.text = intern_s(&spec->intern, "<NEWLINE>");
            nl.canon = nl.text;
            nl.line = line; nl.col = col;
            tokbuf_push(&tb, nl);
        }
        if (lx->layout == LAYOUT_INDENTED) {
            while (indent_top > 0) {
                indent_top--;
                Token dd; memset(&dd, 0, sizeof(dd));
                dd.kind = TOK_DEDENT;
                dd.text = intern_s(&spec->intern, "<DEDENT>");
                dd.canon = dd.text;
                dd.line = line; dd.col = col;
                tokbuf_push(&tb, dd);
            }
        }
    }

    /* Optional adjacent string literal concatenation (C/D/Python `"a" "b"` -> `"ab"`) */
    if (lx->concat_adjacent_strings && tb.count > 1) {
        uint32_t w = 0;
        uint32_t r = 0;
        while (r < tb.count) {
            if (tb.data[r].kind == TOK_STRING && r + 1 < tb.count && tb.data[r + 1].kind == TOK_STRING) {
                size_t total = 0;
                uint32_t end = r;
                while (end < tb.count && tb.data[end].kind == TOK_STRING) {
                    total += (size_t)(tb.data[end].ival > 0 ? tb.data[end].ival : 0);
                    end++;
                }
                char *merged = (char *)malloc(total + 1);
                if (!merged) abort();
                size_t off = 0;
                for (uint32_t k = r; k < end; k++) {
                    size_t kl = (size_t)(tb.data[k].ival > 0 ? tb.data[k].ival : 0);
                    if (kl > 0 && tb.data[k].text) {
                        memcpy(merged + off, tb.data[k].text, kl);
                        off += kl;
                    }
                }
                merged[off] = '\0';
                Token mt = tb.data[r];
                mt.text = intern_n(&spec->intern, merged, off);
                mt.canon = mt.text;
                mt.ival = (int64_t)off;
                free(merged);
                tb.data[w++] = mt;
                r = end;
            } else {
                tb.data[w++] = tb.data[r++];
            }
        }
        tb.count = w;
    }

    Token eof_t; memset(&eof_t, 0, sizeof(eof_t));
    eof_t.kind = TOK_EOF;
    eof_t.text = intern_s(&spec->intern, "<EOF>");
    eof_t.canon = eof_t.text;
    eof_t.line = line; eof_t.col = col;
    tokbuf_push(&tb, eof_t);

    /* Copy into spec arena so TokenStream has arena lifetime */
    out->ntoks = tb.count;
    out->toks = (Token *)boot_arena_alloc(&spec->arena, sizeof(Token) * tb.count, _Alignof(Token));
    memcpy(out->toks, tb.data, sizeof(Token) * tb.count);
    free(tb.data);
    return true;
}
