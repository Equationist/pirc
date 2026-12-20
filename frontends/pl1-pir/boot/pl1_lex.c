/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * pl1boot lexer, arena allocator, and %include preprocessor.
 */
#include "pl1boot.h"

#include <ctype.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================= */
/* Arena & String Helpers                                                    */
/* ========================================================================= */

void arena_init(Arena *a) {
    a->head = NULL;
}

void arena_free(Arena *a) {
    ArenaChunk *c = a->head;
    while (c) {
        ArenaChunk *nx = c->next;
        free(c);
        c = nx;
    }
    a->head = NULL;
}

void *arena_alloc(Arena *a, size_t size) {
    if (size == 0) size = 1;
    size = (size + 7u) & ~(size_t)7u;
    ArenaChunk *c = a->head;
    if (!c || c->used + size > c->cap) {
        size_t cap = size > 131072u ? size : 131072u;
        ArenaChunk *nc = (ArenaChunk *)calloc(1, sizeof(ArenaChunk) + cap);
        if (!nc) {
            fprintf(stderr, "pl1boot: out of memory\n");
            exit(1);
        }
        nc->cap = cap;
        nc->used = 0;
        nc->next = a->head;
        a->head = nc;
        c = nc;
    }
    void *p = c->data + c->used;
    c->used += size;
    return p;
}

char *arena_strdup(Arena *a, const char *s, size_t len) {
    char *p = (char *)arena_alloc(a, len + 1);
    if (len > 0) memcpy(p, s, len);
    p[len] = '\0';
    return p;
}

bool str_ieq(const char *a, const char *b) {
    if (!a || !b) return false;
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static char *mangle_with_prefix(Arena *a, const char *prefix, const char *name) {
    size_t plen = strlen(prefix);
    size_t nlen = strlen(name);
    char *out = (char *)arena_alloc(a, plen + nlen * 2 + 2);
    memcpy(out, prefix, plen);
    size_t j = plen;
    for (size_t i = 0; i < nlen; i++) {
        char c = name[i];
        if (c == '$') {
            out[j++] = '_';
            out[j++] = '_';
        } else {
            out[j++] = c;
        }
    }
    out[j] = '\0';
    return out;
}

char *pl1_mangle_entry(Arena *a, const char *name) {
    if (strncmp(name, "__pl1_", 6) == 0) {
        return arena_strdup(a, name, strlen(name));
    }
    return mangle_with_prefix(a, "pl1_", name);
}

char *pl1_mangle_ext_static(Arena *a, const char *name) {
    return mangle_with_prefix(a, "pl1_ext_", name);
}

/* ========================================================================= */
/* TokenList Push                                                            */
/* ========================================================================= */

static void tok_push(TokenList *tl, Token t) {
    if (tl->len >= tl->cap) {
        size_t ncap = tl->cap ? tl->cap * 2 : 4096;
        Token *nd = (Token *)realloc(tl->data, ncap * sizeof(Token));
        if (!nd) {
            fprintf(stderr, "pl1boot: out of memory (tokens)\n");
            exit(1);
        }
        tl->data = nd;
        tl->cap = ncap;
    }
    tl->data[tl->len++] = t;
}

/* ========================================================================= */
/* File Reading (Binary-Safe)                                                */
/* ========================================================================= */

static char *read_entire_file(Arena *a, const char *path, size_t *out_len) {
    FILE *f = fopen(path, "rb");
    if (!f) return NULL;
    if (fseek(f, 0, SEEK_END) != 0) {
        fclose(f);
        return NULL;
    }
    long sz = ftell(f);
    if (sz < 0) {
        fclose(f);
        return NULL;
    }
    rewind(f);
    char *buf = (char *)arena_alloc(a, (size_t)sz + 2);
    size_t nr = fread(buf, 1, (size_t)sz, f);
    fclose(f);
    buf[nr] = '\0';
    *out_len = nr;
    return buf;
}

static char *find_include_path(Arena *a, const char *inc_name, const IncDirs *incs,
                               const char *cur_file) {
    char cand[1024];
    /* Try explicit -I directories first */
    for (int32_t pass = 0; pass < 2; pass++) {
        const char *suf = (pass == 0) ? ".incl.pl1" : "";
        if (incs) {
            for (int32_t i = 0; i < incs->count; i++) {
                int n = snprintf(cand, sizeof(cand), "%s/%s%s", incs->dirs[i], inc_name, suf);
                if (n > 0 && (size_t)n < sizeof(cand)) {
                    FILE *f = fopen(cand, "rb");
                    if (f) {
                        fclose(f);
                        return arena_strdup(a, cand, (size_t)n);
                    }
                }
            }
        }
        /* Try directory of current file */
        if (cur_file) {
            const char *slash = strrchr(cur_file, '/');
            if (slash) {
                size_t dlen = (size_t)(slash - cur_file);
                int n = snprintf(cand, sizeof(cand), "%.*s/%s%s", (int)dlen, cur_file, inc_name, suf);
                if (n > 0 && (size_t)n < sizeof(cand)) {
                    FILE *f = fopen(cand, "rb");
                    if (f) {
                        fclose(f);
                        return arena_strdup(a, cand, (size_t)n);
                    }
                }
            }
        }
        /* Try current working directory */
        int n = snprintf(cand, sizeof(cand), "%s%s", inc_name, suf);
        if (n > 0 && (size_t)n < sizeof(cand)) {
            FILE *f = fopen(cand, "rb");
            if (f) {
                fclose(f);
                return arena_strdup(a, cand, (size_t)n);
            }
        }
    }
    return NULL;
}

/* ========================================================================= */
/* Bit-Literal Expansion                                                     */
/* ========================================================================= */

static char *expand_bit_literal(Arena *a, const char *raw, size_t raw_len,
                                int32_t radix_bits, size_t *out_len) {
    size_t max_bits = raw_len * (size_t)radix_bits;
    char *bits = (char *)arena_alloc(a, max_bits + 1);
    size_t pos = 0;
    for (size_t i = 0; i < raw_len; i++) {
        unsigned char c = (unsigned char)raw[i];
        if (c == '_') continue;
        int val = 0;
        if (c >= '0' && c <= '9') val = c - '0';
        else if (c >= 'a' && c <= 'f') val = 10 + (c - 'a');
        else if (c >= 'A' && c <= 'F') val = 10 + (c - 'A');
        else continue;
        for (int b = radix_bits - 1; b >= 0; b--) {
            bits[pos++] = ((val >> b) & 1) ? '1' : '0';
        }
    }
    bits[pos] = '\0';
    *out_len = pos;
    return bits;
}

/* ========================================================================= */
/* Recursive Lexer (Handles %include Inline)                                 */
/* ========================================================================= */

static bool is_ident_start(unsigned char c) {
    return isalpha(c) || c == '_' || c == '$';
}

static bool is_ident_cont(unsigned char c) {
    return isalnum(c) || c == '_' || c == '$';
}

static bool lex_buffer(Arena *a, const char *buf, size_t len, const char *filename,
                       const IncDirs *incs, int32_t depth, TokenList *out) {
    if (depth > 32) {
        fprintf(stderr, "pl1boot: %%include recursion limit exceeded in %s\n", filename);
        return false;
    }
    size_t i = 0;
    int32_t line = 1;

    while (i < len) {
        unsigned char c = (unsigned char)buf[i];

        /* Whitespace (including form-feed \x0c and vertical tab) */
        if (c == ' ' || c == '\t' || c == '\r' || c == '\f' || c == '\v') {
            i++;
            continue;
        }
        if (c == '\n') {
            line++;
            i++;
            continue;
        }

        /* Block comment */
        if (c == '/' && i + 1 < len && buf[i + 1] == '*') {
            i += 2;
            while (i + 1 < len && !(buf[i] == '*' && buf[i + 1] == '/')) {
                if (buf[i] == '\n') line++;
                i++;
            }
            if (i + 1 < len) i += 2;
            continue;
        }

        /* Preprocessor directives: %include, %page, %skip, etc. */
        if (c == '%') {
            i++;
            while (i < len && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r' || buf[i] == '\n')) {
                if (buf[i] == '\n') line++;
                i++;
            }
            size_t kw_start = i;
            while (i < len && is_ident_cont((unsigned char)buf[i])) i++;
            char *kw = arena_strdup(a, buf + kw_start, i - kw_start);
            if (str_ieq(kw, "include")) {
                while (i < len && (buf[i] == ' ' || buf[i] == '\t' || buf[i] == '\r' || buf[i] == '\n')) {
                    if (buf[i] == '\n') line++;
                    i++;
                }
                size_t nm_start = i;
                while (i < len && buf[i] != ';' && buf[i] != ' ' && buf[i] != '\t' &&
                       buf[i] != '\r' && buf[i] != '\n') {
                    i++;
                }
                char *inc_name = arena_strdup(a, buf + nm_start, i - nm_start);
                while (i < len && buf[i] != ';') {
                    if (buf[i] == '\n') line++;
                    i++;
                }
                if (i < len && buf[i] == ';') i++;

                /* Strip optional quotes around include name */
                size_t ilen = strlen(inc_name);
                if (ilen >= 2 && (inc_name[0] == '"' || inc_name[0] == '\'')) {
                    inc_name = arena_strdup(a, inc_name + 1, ilen - 2);
                }

                char *inc_path = find_include_path(a, inc_name, incs, filename);
                if (!inc_path) {
                    fprintf(stderr, "pl1boot: %s:%d: cannot find %%include %s\n",
                            filename, line, inc_name);
                    return false;
                }
                size_t inc_len = 0;
                char *inc_buf = read_entire_file(a, inc_path, &inc_len);
                if (!inc_buf) {
                    fprintf(stderr, "pl1boot: %s:%d: cannot read %s\n",
                            filename, line, inc_path);
                    return false;
                }
                if (!lex_buffer(a, inc_buf, inc_len, inc_path, incs, depth + 1, out)) {
                    return false;
                }
                continue;
            } else {
                /* Skip %page; %skip; %nolist; %list; etc. */
                while (i < len && buf[i] != ';') {
                    if (buf[i] == '\n') line++;
                    i++;
                }
                if (i < len && buf[i] == ';') i++;
                continue;
            }
        }

        /* String or bit-string literal ("..." or '...') */
        if (c == '"' || c == '\'') {
            char quote = (char)c;
            int32_t start_line = line;
            i++;
            /* First pass: collect unescaped bytes into temporary buffer */
            size_t cap = 64;
            size_t slen = 0;
            char *tmp = (char *)malloc(cap);
            if (!tmp) exit(1);
            while (i < len) {
                if (buf[i] == quote) {
                    if (i + 1 < len && buf[i + 1] == quote) {
                        if (slen + 1 >= cap) {
                            cap *= 2;
                            tmp = (char *)realloc(tmp, cap);
                            if (!tmp) exit(1);
                        }
                        tmp[slen++] = quote;
                        i += 2;
                        continue;
                    }
                    i++;
                    break;
                }
                if (buf[i] == '\n') line++;
                if (slen + 1 >= cap) {
                    cap *= 2;
                    tmp = (char *)realloc(tmp, cap);
                    if (!tmp) exit(1);
                }
                tmp[slen++] = buf[i++];
            }
            /* Check for bit-string suffix: b, b1, b2, b3, b4 */
            if (i < len && (buf[i] == 'b' || buf[i] == 'B') &&
                (i + 1 >= len || !is_ident_cont((unsigned char)buf[i + 1]) ||
                 (buf[i + 1] >= '1' && buf[i + 1] <= '4' &&
                  (i + 2 >= len || !is_ident_cont((unsigned char)buf[i + 2]))))) {
                int32_t rbits = 1;
                i++;
                if (i < len && buf[i] >= '1' && buf[i] <= '4' &&
                    (i + 1 >= len || !is_ident_cont((unsigned char)buf[i + 1]))) {
                    rbits = buf[i] - '0';
                    i++;
                }
                size_t blen = 0;
                char *bits = expand_bit_literal(a, tmp, slen, rbits, &blen);
                free(tmp);
                Token t;
                memset(&t, 0, sizeof(t));
                t.kind = TOK_BIT;
                t.text = bits;
                t.len = blen;
                t.line = start_line;
                t.file = filename;
                tok_push(out, t);
            } else {
                char *s = arena_strdup(a, tmp, slen);
                free(tmp);
                Token t;
                memset(&t, 0, sizeof(t));
                t.kind = TOK_STR;
                t.text = s;
                t.len = slen;
                t.line = start_line;
                t.file = filename;
                tok_push(out, t);
            }
            continue;
        }

        /* Numeric literal */
        if (isdigit(c) || (c == '.' && i + 1 < len && isdigit((unsigned char)buf[i + 1]))) {
            size_t start = i;
            bool is_float = false;
            while (i < len && (isdigit((unsigned char)buf[i]) || buf[i] == '_')) i++;
            if (i < len && buf[i] == '.' && !(i + 1 < len && buf[i + 1] == '.')) {
                is_float = true;
                i++;
                while (i < len && (isdigit((unsigned char)buf[i]) || buf[i] == '_')) i++;
            }
            if (i < len && (buf[i] == 'e' || buf[i] == 'E' || buf[i] == 'f' || buf[i] == 'F')) {
                char expc = buf[i];
                size_t save = i;
                i++;
                if (i < len && (buf[i] == '+' || buf[i] == '-')) i++;
                if (i < len && isdigit((unsigned char)buf[i])) {
                    if (expc == 'e' || expc == 'E') is_float = true;
                    while (i < len && isdigit((unsigned char)buf[i])) i++;
                } else {
                    i = save;
                }
            }
            /* Optional binary integer suffix `b` (e.g. 101b), or octal `o` */
            bool is_bin = false;
            bool is_oct = false;
            if (!is_float && i < len && (buf[i] == 'b' || buf[i] == 'B') &&
                (i + 1 >= len || !is_ident_cont((unsigned char)buf[i + 1]))) {
                is_bin = true;
                i++;
            } else if (!is_float && i < len && (buf[i] == 'o' || buf[i] == 'O') &&
                       (i + 1 >= len || !is_ident_cont((unsigned char)buf[i + 1]))) {
                is_oct = true;
                i++;
            }
            /* Strip optional imaginary 'i' or precision suffix 'p'/'d' if not ident */
            size_t num_len = i - start;
            char *txt = arena_strdup(a, buf + start, num_len);
            /* Copy without underscores for strtoll/strtod */
            char clean[128];
            size_t cl = 0;
            for (size_t k = 0; k < num_len && cl + 1 < sizeof(clean); k++) {
                if (txt[k] == '_') continue;
                if ((is_bin || is_oct) && k == num_len - 1) continue;
                if (txt[k] == 'f' || txt[k] == 'F') {
                    clean[cl++] = 'e';
                    is_float = true;
                } else {
                    clean[cl++] = txt[k];
                }
            }
            clean[cl] = '\0';

            Token t;
            memset(&t, 0, sizeof(t));
            t.text = txt;
            t.len = num_len;
            t.line = line;
            t.file = filename;
            if (is_float) {
                t.kind = TOK_FLOAT;
                t.fval = strtod(clean, NULL);
            } else {
                t.kind = TOK_INT;
                int base = is_bin ? 2 : (is_oct ? 8 : 10);
                t.ival = (int64_t)strtoll(clean, NULL, base);
            }
            tok_push(out, t);
            continue;
        }

        /* Identifier */
        if (is_ident_start(c)) {
            size_t start = i;
            i++;
            while (i < len && is_ident_cont((unsigned char)buf[i])) i++;
            Token t;
            memset(&t, 0, sizeof(t));
            t.kind = TOK_IDENT;
            t.text = arena_strdup(a, buf + start, i - start);
            t.len = i - start;
            t.line = line;
            t.file = filename;
            tok_push(out, t);
            continue;
        }

        /* Two-character operators */
        Token t;
        memset(&t, 0, sizeof(t));
        t.line = line;
        t.file = filename;
        if (i + 1 < len) {
            char c2 = buf[i + 1];
            if (c == '-' && c2 == '>') { t.kind = TOK_ARROW; t.text = "->"; t.len = 2; i += 2; tok_push(out, t); continue; }
            if (c == '|' && c2 == '|') { t.kind = TOK_CONCAT; t.text = "||"; t.len = 2; i += 2; tok_push(out, t); continue; }
            if (c == '*' && c2 == '*') { t.kind = TOK_POW; t.text = "**"; t.len = 2; i += 2; tok_push(out, t); continue; }
            if ((c == '^' || c == '~') && c2 == '=') { t.kind = TOK_NE; t.text = "^="; t.len = 2; i += 2; tok_push(out, t); continue; }
            if ((c == '^' || c == '~') && c2 == '>') { t.kind = TOK_LE; t.text = "<="; t.len = 2; i += 2; tok_push(out, t); continue; }
            if ((c == '^' || c == '~') && c2 == '<') { t.kind = TOK_GE; t.text = ">="; t.len = 2; i += 2; tok_push(out, t); continue; }
            if (c == '<' && c2 == '=') { t.kind = TOK_LE; t.text = "<="; t.len = 2; i += 2; tok_push(out, t); continue; }
            if (c == '>' && c2 == '=') { t.kind = TOK_GE; t.text = ">="; t.len = 2; i += 2; tok_push(out, t); continue; }
        }

        /* Single-character punctuators */
        i++;
        t.len = 1;
        switch (c) {
            case ';': t.kind = TOK_SEMI;   t.text = ";"; break;
            case ':': t.kind = TOK_COLON;  t.text = ":"; break;
            case ',': t.kind = TOK_COMMA;  t.text = ","; break;
            case '.': t.kind = TOK_DOT;    t.text = "."; break;
            case '(': t.kind = TOK_LPAREN; t.text = "("; break;
            case ')': t.kind = TOK_RPAREN; t.text = ")"; break;
            case '+': t.kind = TOK_PLUS;   t.text = "+"; break;
            case '-': t.kind = TOK_MINUS;  t.text = "-"; break;
            case '*': t.kind = TOK_STAR;   t.text = "*"; break;
            case '/': t.kind = TOK_SLASH;  t.text = "/"; break;
            case '&': t.kind = TOK_AND;    t.text = "&"; break;
            case '|': t.kind = TOK_OR;     t.text = "|"; break;
            case '^':
            case '~': t.kind = TOK_NOT;    t.text = "^"; break;
            case '=': t.kind = TOK_EQ;     t.text = "="; break;
            case '<': t.kind = TOK_LT;     t.text = "<"; break;
            case '>': t.kind = TOK_GT;     t.text = ">"; break;
            default:
                fprintf(stderr, "pl1boot: %s:%d: unexpected character 0x%02x\n",
                        filename, line, (unsigned)c);
                return false;
        }
        tok_push(out, t);
    }
    return true;
}

bool pl1_lex_file(Arena *a, const char *path, const IncDirs *incs, TokenList *out) {
    memset(out, 0, sizeof(*out));
    size_t len = 0;
    char *buf = read_entire_file(a, path, &len);
    if (!buf) {
        fprintf(stderr, "pl1boot: cannot open '%s'\n", path);
        return false;
    }
    if (!lex_buffer(a, buf, len, path, incs, 0, out)) {
        return false;
    }
    Token eof;
    memset(&eof, 0, sizeof(eof));
    eof.kind = TOK_EOF;
    eof.text = "";
    eof.file = path;
    tok_push(out, eof);
    return true;
}
