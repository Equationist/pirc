/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Declarative source preprocessor for pirboot (`preprocess = C | Pascal`).
 * Supports C (#include, #define/#undef object & function-like macros, #ifdef/
 * #ifndef/#if/#elif/#else/#endif, #error, #pragma/#line) and Pascal
 * ({$I}/{$INCLUDE}, {$DEFINE}/{$UNDEF}, {$IFDEF}/{$IFNDEF}/{$ELSE}/{$ENDIF}).
 */

#include "boot/boot.h"

#include <ctype.h>
#include <errno.h>
#include <stdlib.h>
#include <string.h>

/* ========================================================================= */
/* Growable String Buffer                                                    */
/* ========================================================================= */

typedef struct PpBuf {
    char *data;
    size_t len;
    size_t cap;
} PpBuf;

static void ppbuf_init(PpBuf *b) {
    b->cap = 256;
    b->data = (char *)malloc(b->cap);
    if (!b->data) abort();
    b->data[0] = '\0';
    b->len = 0;
}

static void ppbuf_reserve(PpBuf *b, size_t extra) {
    if (b->len + extra + 1 <= b->cap) return;
    while (b->len + extra + 1 > b->cap) b->cap *= 2;
    b->data = (char *)realloc(b->data, b->cap);
    if (!b->data) abort();
}

static void ppbuf_putc(PpBuf *b, char c) {
    ppbuf_reserve(b, 1);
    b->data[b->len++] = c;
    b->data[b->len] = '\0';
}

static void ppbuf_putn(PpBuf *b, const char *s, size_t n) {
    if (n == 0) return;
    ppbuf_reserve(b, n);
    memcpy(b->data + b->len, s, n);
    b->len += n;
    b->data[b->len] = '\0';
}

static void ppbuf_puts(PpBuf *b, const char *s) {
    ppbuf_putn(b, s, strlen(s));
}

static void ppbuf_free(PpBuf *b) {
    free(b->data);
    b->data = NULL;
    b->len = 0;
    b->cap = 0;
}

static char *pp_strndup(const char *s, size_t n) {
    char *p = (char *)malloc(n + 1);
    if (!p) abort();
    if (n > 0) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

static char *pp_strdup(const char *s) {
    return pp_strndup(s, strlen(s));
}

static bool is_id_start(char c) {
    return isalpha((unsigned char)c) || c == '_';
}

static bool is_id_char(char c) {
    return isalnum((unsigned char)c) || c == '_';
}

static bool pp_ci_eq(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

/* ========================================================================= */
/* Macro Table & Preprocessor Context                                        */
/* ========================================================================= */

typedef struct MacroDef {
    char *name;
    bool is_func;
    char **params;
    uint32_t nparams;
    char *body;
} MacroDef;

typedef struct CondFrame {
    bool parent_active;
    bool active;
    bool any_taken;
    bool saw_else;
} CondFrame;

typedef struct PpCtx {
    PmlSpec *spec;
    const PreprocOpts *opts;
    FILE *err;
    bool case_insensitive;
    MacroDef *macros;
    uint32_t nmacros;
    uint32_t cap_macros;
    bool failed;
} PpCtx;

static void pp_free_macro(MacroDef *m) {
    free(m->name);
    for (uint32_t i = 0; i < m->nparams; i++) free(m->params[i]);
    free(m->params);
    free(m->body);
}

static void pp_ctx_destroy(PpCtx *ctx) {
    for (uint32_t i = 0; i < ctx->nmacros; i++) {
        pp_free_macro(&ctx->macros[i]);
    }
    free(ctx->macros);
    ctx->macros = NULL;
    ctx->nmacros = 0;
    ctx->cap_macros = 0;
}

static int32_t pp_find_macro(const PpCtx *ctx, const char *name) {
    for (uint32_t i = 0; i < ctx->nmacros; i++) {
        if (ctx->case_insensitive) {
            if (pp_ci_eq(ctx->macros[i].name, name)) return (int32_t)i;
        } else {
            if (strcmp(ctx->macros[i].name, name) == 0) return (int32_t)i;
        }
    }
    return -1;
}

static void pp_define_macro(PpCtx *ctx, const char *name, bool is_func,
                            char **params, uint32_t nparams, const char *body) {
    int32_t idx = pp_find_macro(ctx, name);
    if (idx >= 0) {
        pp_free_macro(&ctx->macros[idx]);
        ctx->macros[idx].name = pp_strdup(name);
        ctx->macros[idx].is_func = is_func;
        ctx->macros[idx].params = params;
        ctx->macros[idx].nparams = nparams;
        ctx->macros[idx].body = pp_strdup(body ? body : "");
        return;
    }
    if (ctx->nmacros >= ctx->cap_macros) {
        ctx->cap_macros = ctx->cap_macros ? ctx->cap_macros * 2 : 32;
        ctx->macros = (MacroDef *)realloc(ctx->macros, sizeof(MacroDef) * ctx->cap_macros);
        if (!ctx->macros) abort();
    }
    MacroDef *m = &ctx->macros[ctx->nmacros++];
    m->name = pp_strdup(name);
    m->is_func = is_func;
    m->params = params;
    m->nparams = nparams;
    m->body = pp_strdup(body ? body : "");
}

static void pp_undef_macro(PpCtx *ctx, const char *name) {
    int32_t idx = pp_find_macro(ctx, name);
    if (idx < 0) return;
    pp_free_macro(&ctx->macros[idx]);
    uint32_t u = (uint32_t)idx;
    if (u + 1 < ctx->nmacros) {
        ctx->macros[u] = ctx->macros[ctx->nmacros - 1];
    }
    ctx->nmacros--;
}

static char *pp_resolve_include(const PpCtx *ctx, const char *cur_file,
                                const char *inc_name, bool is_system,
                                char *resolved_buf, size_t resolved_cap) {
    if (!inc_name || !inc_name[0]) return NULL;
    if (inc_name[0] == '/') {
        int wn = snprintf(resolved_buf, resolved_cap, "%s", inc_name);
        if (wn < 0 || (size_t)wn >= resolved_cap) return NULL;
        FILE *f = fopen(resolved_buf, "rb");
        if (f) { fclose(f); return boot_read_file(resolved_buf, ctx->err); }
        return NULL;
    }
    if (!is_system && cur_file) {
        const char *slash = strrchr(cur_file, '/');
        if (slash) {
            size_t dlen = (size_t)(slash - cur_file);
            if (dlen + 1 + strlen(inc_name) + 1 < resolved_cap) {
                memcpy(resolved_buf, cur_file, dlen);
                resolved_buf[dlen] = '/';
                strcpy(resolved_buf + dlen + 1, inc_name);
                FILE *f = fopen(resolved_buf, "rb");
                if (f) { fclose(f); return boot_read_file(resolved_buf, ctx->err); }
            }
        } else {
            int wn = snprintf(resolved_buf, resolved_cap, "%s", inc_name);
            if (wn >= 0 && (size_t)wn < resolved_cap) {
                FILE *f = fopen(resolved_buf, "rb");
                if (f) { fclose(f); return boot_read_file(resolved_buf, ctx->err); }
            }
        }
    }
    if (ctx->opts) {
        for (uint32_t i = 0; i < ctx->opts->n_include_dirs; i++) {
            const char *dir = ctx->opts->include_dirs[i];
            if (!dir || !dir[0]) continue;
            int wn = snprintf(resolved_buf, resolved_cap, "%s/%s", dir, inc_name);
            if (wn < 0 || (size_t)wn >= resolved_cap) continue;
            FILE *f = fopen(resolved_buf, "rb");
            if (f) { fclose(f); return boot_read_file(resolved_buf, ctx->err); }
        }
    }
    return NULL;
}

/* ========================================================================= */
/* C Macro Expansion (with hide-set recursion guard, # and ##)               */
/* ========================================================================= */

static bool hide_contains(const char *const *hide, uint32_t nhide, const char *name) {
    for (uint32_t i = 0; i < nhide; i++) {
        if (strcmp(hide[i], name) == 0) return true;
    }
    return false;
}

static char *pp_expand_text(PpCtx *ctx, const char *text,
                            const char *cur_file, uint32_t cur_line,
                            const char **hide, uint32_t nhide);

static void pp_stringify(PpBuf *out, const char *arg) {
    const char *p = arg;
    while (*p == ' ' || *p == '\t') p++;
    size_t len = strlen(p);
    while (len > 0 && (p[len - 1] == ' ' || p[len - 1] == '\t')) len--;
    ppbuf_putc(out, '"');
    for (size_t i = 0; i < len; i++) {
        if (p[i] == '"' || p[i] == '\\') ppbuf_putc(out, '\\');
        ppbuf_putc(out, p[i]);
    }
    ppbuf_putc(out, '"');
}

static char *pp_trim(const char *s, size_t n) {
    while (n > 0 && (*s == ' ' || *s == '\t' || *s == '\r' || *s == '\n')) { s++; n--; }
    while (n > 0 && (s[n - 1] == ' ' || s[n - 1] == '\t' || s[n - 1] == '\r' || s[n - 1] == '\n')) n--;
    return pp_strndup(s, n);
}

static int32_t pp_find_param(const MacroDef *m, const char *name, size_t len) {
    for (uint32_t i = 0; i < m->nparams; i++) {
        if (strlen(m->params[i]) == len && memcmp(m->params[i], name, len) == 0) {
            return (int32_t)i;
        }
    }
    return -1;
}

static char *pp_subst_func_macro(PpCtx *ctx, const MacroDef *m,
                                 char **raw_args, char **exp_args, uint32_t nargs) {
    PpBuf out;
    ppbuf_init(&out);
    const char *b = m->body;
    size_t i = 0;
    while (b[i] != '\0') {
        if (b[i] == '"' || b[i] == '\'') {
            char q = b[i];
            ppbuf_putc(&out, b[i++]);
            while (b[i] != '\0' && b[i] != q) {
                if (b[i] == '\\' && b[i + 1] != '\0') {
                    ppbuf_putc(&out, b[i++]);
                }
                ppbuf_putc(&out, b[i++]);
            }
            if (b[i] == q) ppbuf_putc(&out, b[i++]);
            continue;
        }
        /* Token paste ## */
        if (b[i] == '#' && b[i + 1] == '#') {
            while (out.len > 0 && (out.data[out.len - 1] == ' ' || out.data[out.len - 1] == '\t')) {
                out.len--;
                out.data[out.len] = '\0';
            }
            i += 2;
            while (b[i] == ' ' || b[i] == '\t') i++;
            if (is_id_start(b[i])) {
                size_t s = i;
                while (is_id_char(b[i])) i++;
                int32_t pi = pp_find_param(m, b + s, i - s);
                if (pi >= 0 && (uint32_t)pi < nargs) {
                    ppbuf_puts(&out, raw_args[pi]);
                } else {
                    ppbuf_putn(&out, b + s, i - s);
                }
            }
            continue;
        }
        /* Stringify #param */
        if (b[i] == '#') {
            size_t j = i + 1;
            while (b[j] == ' ' || b[j] == '\t') j++;
            if (is_id_start(b[j])) {
                size_t s = j;
                while (is_id_char(b[j])) j++;
                int32_t pi = pp_find_param(m, b + s, j - s);
                if (pi >= 0 && (uint32_t)pi < nargs) {
                    pp_stringify(&out, raw_args[pi]);
                    i = j;
                    continue;
                }
            }
            ppbuf_putc(&out, b[i++]);
            continue;
        }
        if (is_id_start(b[i])) {
            size_t s = i;
            while (is_id_char(b[i])) i++;
            int32_t pi = pp_find_param(m, b + s, i - s);
            if (pi >= 0 && (uint32_t)pi < nargs) {
                /* Check if immediately followed by ## (use raw unexpanded arg) */
                size_t la = i;
                while (b[la] == ' ' || b[la] == '\t') la++;
                if (b[la] == '#' && b[la + 1] == '#') {
                    ppbuf_puts(&out, raw_args[pi]);
                } else {
                    ppbuf_puts(&out, exp_args[pi]);
                }
            } else {
                ppbuf_putn(&out, b + s, i - s);
            }
            continue;
        }
        ppbuf_putc(&out, b[i++]);
    }
    (void)ctx;
    return out.data;
}

typedef struct PpSeg {
    char *buf;
    size_t pos;
    const char *hide[32];
    uint32_t nhide;
} PpSeg;

typedef struct PpStream {
    PpSeg segs[128];
    uint32_t nsegs;
} PpStream;

static void ps_init(PpStream *ps, const char *text, const char **hide, uint32_t nhide) {
    ps->nsegs = 0;
    if (!text || text[0] == '\0') return;
    PpSeg *s = &ps->segs[ps->nsegs++];
    s->buf = pp_strndup(text, strlen(text));
    s->pos = 0;
    s->nhide = nhide < 32 ? nhide : 32;
    if (s->nhide > 0 && hide) memcpy(s->hide, hide, sizeof(const char *) * s->nhide);
}

static void ps_destroy(PpStream *ps) {
    for (uint32_t i = 0; i < ps->nsegs; i++) {
        free(ps->segs[i].buf);
    }
    ps->nsegs = 0;
}

static void ps_pop_empty(PpStream *ps) {
    while (ps->nsegs > 0 && ps->segs[ps->nsegs - 1].buf[ps->segs[ps->nsegs - 1].pos] == '\0') {
        free(ps->segs[ps->nsegs - 1].buf);
        ps->nsegs--;
    }
}

static bool ps_push(PpStream *ps, const char *text, const char *const *hide, uint32_t nhide) {
    if (!text || text[0] == '\0') return true;
    if (ps->nsegs >= 128) return false;
    PpSeg *s = &ps->segs[ps->nsegs++];
    s->buf = pp_strndup(text, strlen(text));
    s->pos = 0;
    s->nhide = nhide < 32 ? nhide : 32;
    if (s->nhide > 0 && hide) memcpy(s->hide, hide, sizeof(const char *) * s->nhide);
    return true;
}

static char ps_getc(PpStream *ps, const char *const **out_hide, uint32_t *out_nhide) {
    ps_pop_empty(ps);
    if (ps->nsegs == 0) {
        if (out_hide) *out_hide = NULL;
        if (out_nhide) *out_nhide = 0;
        return '\0';
    }
    PpSeg *s = &ps->segs[ps->nsegs - 1];
    if (out_hide) *out_hide = s->hide;
    if (out_nhide) *out_nhide = s->nhide;
    return s->buf[s->pos++];
}

/* Non-mutating lookahead: checks whether the remaining stream begins with optional
 * spaces/tabs followed by a balanced `(...)` argument list. */
static bool ps_peek_has_call_args(const PpStream *ps) {
    int32_t si = (int32_t)ps->nsegs - 1;
    size_t pos = (si >= 0) ? ps->segs[si].pos : 0;

    /* Helper macro to advance (si, pos) across segment boundaries */
    #define PS_ADV(cvar) do { \
        (cvar) = '\0'; \
        while (si >= 0) { \
            if (ps->segs[si].buf[pos] != '\0') { \
                (cvar) = ps->segs[si].buf[pos++]; \
                break; \
            } \
            si--; \
            if (si >= 0) pos = ps->segs[si].pos; \
        } \
    } while (0)

    char c = '\0';
    for (;;) {
        PS_ADV(c);
        if (c == ' ' || c == '\t') continue;
        if (c == '/') {
            int32_t save_si = si;
            size_t save_pos = pos;
            char c2 = '\0';
            PS_ADV(c2);
            if (c2 == '*') {
                char prev = '\0';
                for (;;) {
                    PS_ADV(c2);
                    if (c2 == '\0') return false;
                    if (prev == '*' && c2 == '/') break;
                    prev = c2;
                }
                continue;
            }
            si = save_si;
            pos = save_pos;
        }
        break;
    }
    if (c != '(') {
        return false;
    }

    int depth = 1;
    while (depth > 0) {
        PS_ADV(c);
        if (c == '\0') return false;
        if (c == '"' || c == '\'') {
            char q = c;
            for (;;) {
                PS_ADV(c);
                if (c == '\0') return false;
                if (c == '\\') {
                    PS_ADV(c);
                    if (c == '\0') return false;
                    continue;
                }
                if (c == q) break;
            }
            continue;
        }
        if (c == '(') depth++;
        else if (c == ')') depth--;
    }
    #undef PS_ADV
    return true;
}

static uint32_t hide_union(const char **dst, const char *const *base, uint32_t nbase, const char *add) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < nbase && n < 32; i++) {
        dst[n++] = base[i];
    }
    if (add && !hide_contains(dst, n, add) && n < 32) {
        dst[n++] = add;
    }
    return n;
}

static uint32_t hide_intersect_add(const char **dst,
                                   const char *const *a, uint32_t na,
                                   const char *const *b, uint32_t nb,
                                   const char *add) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < na && n < 32; i++) {
        if (hide_contains(b, nb, a[i]) && !hide_contains(dst, n, a[i])) {
            dst[n++] = a[i];
        }
    }
    if (add && !hide_contains(dst, n, add) && n < 32) {
        dst[n++] = add;
    }
    return n;
}

static char *pp_expand_text(PpCtx *ctx, const char *text,
                            const char *cur_file, uint32_t cur_line,
                            const char **hide, uint32_t nhide) {
    PpBuf out;
    ppbuf_init(&out);
    PpStream ps;
    ps_init(&ps, text, hide, nhide);

    for (;;) {
        ps_pop_empty(&ps);
        if (ps.nsegs == 0) break;
        PpSeg *seg = &ps.segs[ps.nsegs - 1];
        const char *sbuf = seg->buf;
        size_t i = seg->pos;

        /* Preserve strings and char literals verbatim */
        if (sbuf[i] == '"' || sbuf[i] == '\'') {
            char q = sbuf[i];
            ppbuf_putc(&out, sbuf[i++]);
            while (sbuf[i] != '\0' && sbuf[i] != q) {
                if (sbuf[i] == '\\' && sbuf[i + 1] != '\0') {
                    ppbuf_putc(&out, sbuf[i++]);
                }
                ppbuf_putc(&out, sbuf[i++]);
            }
            if (sbuf[i] == q) ppbuf_putc(&out, sbuf[i++]);
            seg->pos = i;
            continue;
        }
        /* Preserve // and block comments */
        if (sbuf[i] == '/' && sbuf[i + 1] == '/') {
            while (sbuf[i] != '\0' && sbuf[i] != '\n') ppbuf_putc(&out, sbuf[i++]);
            seg->pos = i;
            continue;
        }
        if (sbuf[i] == '/' && sbuf[i + 1] == '*') {
            ppbuf_putc(&out, sbuf[i++]);
            ppbuf_putc(&out, sbuf[i++]);
            while (sbuf[i] != '\0' && !(sbuf[i] == '*' && sbuf[i + 1] == '/')) {
                ppbuf_putc(&out, sbuf[i++]);
            }
            if (sbuf[i] == '*') { ppbuf_putc(&out, sbuf[i++]); ppbuf_putc(&out, sbuf[i++]); }
            seg->pos = i;
            continue;
        }
        if (is_id_start(sbuf[i])) {
            size_t s = i;
            while (is_id_char(sbuf[i])) i++;
            size_t nlen = i - s;
            seg->pos = i;

            if (nlen == 8 && memcmp(sbuf + s, "__LINE__", 8) == 0) {
                char lbuf[32];
                snprintf(lbuf, sizeof(lbuf), "%u", cur_line);
                ppbuf_puts(&out, lbuf);
                continue;
            }
            if (nlen == 8 && memcmp(sbuf + s, "__FILE__", 8) == 0) {
                pp_stringify(&out, cur_file ? cur_file : "");
                continue;
            }

            /* Save this identifier's hide-set before any segment pop/push */
            const char *name_hide[32];
            uint32_t name_nhide = seg->nhide;
            if (name_nhide > 0) memcpy(name_hide, seg->hide, sizeof(const char *) * name_nhide);

            char *name = pp_strndup(sbuf + s, nlen);
            int32_t mi = (!hide_contains(name_hide, name_nhide, name)) ? pp_find_macro(ctx, name) : -1;
            if (mi < 0) {
                ppbuf_putn(&out, name, nlen);
                free(name);
                continue;
            }
            const MacroDef *m = &ctx->macros[mi];
            if (!m->is_func) {
                const char *next_hide[32];
                uint32_t next_nhide = hide_union(next_hide, name_hide, name_nhide, m->name);
                if (!ps_push(&ps, m->body, next_hide, next_nhide)) {
                    ppbuf_puts(&out, m->body);
                }
                free(name);
                continue;
            }
            /* Function-like macro: rescan across segment boundaries for `(...)` */
            if (!ps_peek_has_call_args(&ps)) {
                ppbuf_putn(&out, name, nlen);
                free(name);
                continue;
            }

            /* Consume spaces/tabs, optional block comments, and opening '(' */
            const char *const *lp_hide_ptr = NULL;
            uint32_t lp_nhide = 0;
            char ch = '\0';
            for (;;) {
                ch = ps_getc(&ps, &lp_hide_ptr, &lp_nhide);
                if (ch == ' ' || ch == '\t') continue;
                if (ch == '/') {
                    char c2 = ps_getc(&ps, NULL, NULL);
                    if (c2 == '*') {
                        char prev = '\0';
                        for (;;) {
                            c2 = ps_getc(&ps, NULL, NULL);
                            if (c2 == '\0') break;
                            if (prev == '*' && c2 == '/') break;
                            prev = c2;
                        }
                        continue;
                    }
                }
                break;
            }
            const char *arg_hide[32];
            uint32_t arg_nhide = lp_nhide < 32 ? lp_nhide : 32;
            if (arg_nhide > 0 && lp_hide_ptr) memcpy(arg_hide, lp_hide_ptr, sizeof(const char *) * arg_nhide);

            /* Collect raw arguments up to matching ')' across segments */
            char *raw_args[32];
            char *exp_args[32];
            uint32_t nargs = 0;
            int depth = 1;
            PpBuf cur_arg;
            ppbuf_init(&cur_arg);
            const char *rparen_hide[32];
            uint32_t rparen_nhide = 0;

            while (depth > 0) {
                const char *const *ch_hide_ptr = NULL;
                uint32_t ch_nhide = 0;
                ch = ps_getc(&ps, &ch_hide_ptr, &ch_nhide);
                if (ch == '\0') break;
                if (ch == '"' || ch == '\'') {
                    char q = ch;
                    ppbuf_putc(&cur_arg, ch);
                    for (;;) {
                        ch = ps_getc(&ps, NULL, NULL);
                        if (ch == '\0') break;
                        ppbuf_putc(&cur_arg, ch);
                        if (ch == '\\') {
                            ch = ps_getc(&ps, NULL, NULL);
                            if (ch == '\0') break;
                            ppbuf_putc(&cur_arg, ch);
                            continue;
                        }
                        if (ch == q) break;
                    }
                    continue;
                }
                if (ch == '(') {
                    depth++;
                    ppbuf_putc(&cur_arg, ch);
                    continue;
                }
                if (ch == ')') {
                    depth--;
                    if (depth == 0) {
                        rparen_nhide = ch_nhide < 32 ? ch_nhide : 32;
                        if (rparen_nhide > 0 && ch_hide_ptr) {
                            memcpy(rparen_hide, ch_hide_ptr, sizeof(const char *) * rparen_nhide);
                        }
                        if (nargs > 0 || m->nparams > 0) {
                            if (nargs < 32) raw_args[nargs++] = pp_trim(cur_arg.data, cur_arg.len);
                        }
                        break;
                    }
                    ppbuf_putc(&cur_arg, ch);
                    continue;
                }
                if (ch == ',' && depth == 1) {
                    if (nargs < 32) raw_args[nargs++] = pp_trim(cur_arg.data, cur_arg.len);
                    cur_arg.len = 0;
                    cur_arg.data[0] = '\0';
                    continue;
                }
                ppbuf_putc(&cur_arg, ch);
            }
            ppbuf_free(&cur_arg);

            for (uint32_t k = 0; k < nargs; k++) {
                exp_args[k] = pp_expand_text(ctx, raw_args[k], cur_file, cur_line, arg_hide, arg_nhide);
            }
            char *sub = pp_subst_func_macro(ctx, m, raw_args, exp_args, nargs);
            for (uint32_t k = 0; k < nargs; k++) {
                free(raw_args[k]);
                free(exp_args[k]);
            }
            const char *next_hide[32];
            uint32_t next_nhide = hide_intersect_add(next_hide, name_hide, name_nhide,
                                                     rparen_hide, rparen_nhide, m->name);
            if (!ps_push(&ps, sub, next_hide, next_nhide)) {
                ppbuf_puts(&out, sub);
            }
            free(sub);
            free(name);
            continue;
        }
        ppbuf_putc(&out, sbuf[i++]);
        seg->pos = i;
    }

    ps_destroy(&ps);
    return out.data;
}

/* ========================================================================= */
/* C #if / #elif Constant Expression Evaluator                               */
/* ========================================================================= */

typedef struct IfEval {
    const char *s;
    size_t pos;
} IfEval;

typedef struct IfVal {
    uint64_t u;
    bool is_unsigned;
} IfVal;

static void ie_skip(IfEval *e) {
    for (;;) {
        while (e->s[e->pos] == ' ' || e->s[e->pos] == '\t') e->pos++;
        if (e->s[e->pos] == '/' && e->s[e->pos + 1] == '/') {
            while (e->s[e->pos] != '\0') e->pos++;
            break;
        }
        if (e->s[e->pos] == '/' && e->s[e->pos + 1] == '*') {
            e->pos += 2;
            while (e->s[e->pos] != '\0' && !(e->s[e->pos] == '*' && e->s[e->pos + 1] == '/')) {
                e->pos++;
            }
            if (e->s[e->pos] == '*') e->pos += 2;
            continue;
        }
        break;
    }
}

static IfVal ie_parse_expr(IfEval *e);

static IfVal ie_parse_primary(IfEval *e) {
    ie_skip(e);
    if (e->s[e->pos] == '(') {
        e->pos++;
        IfVal v = ie_parse_expr(e);
        ie_skip(e);
        if (e->s[e->pos] == ')') e->pos++;
        return v;
    }
    if (e->s[e->pos] == '\'') {
        e->pos++;
        int64_t v = 0;
        if (e->s[e->pos] == '\\' && e->s[e->pos + 1] != '\0') {
            e->pos++;
            char c = e->s[e->pos++];
            if (c == 'n') v = '\n';
            else if (c == 'r') v = '\r';
            else if (c == 't') v = '\t';
            else if (c == '0') v = 0;
            else v = (unsigned char)c;
        } else if (e->s[e->pos] != '\0') {
            v = (unsigned char)e->s[e->pos++];
        }
        if (e->s[e->pos] == '\'') e->pos++;
        return (IfVal){ (uint64_t)v, false };
    }
    if (isdigit((unsigned char)e->s[e->pos])) {
        const char *start = e->s + e->pos;
        char *endp = NULL;
        uint64_t v = 0;
        if (start[0] == '0' && (start[1] == 'b' || start[1] == 'B')) {
            v = (uint64_t)strtoull(start + 2, &endp, 2);
        } else {
            v = (uint64_t)strtoull(start, &endp, 0);
        }
        if (endp) e->pos = (size_t)(endp - e->s);
        bool has_u = false;
        while (e->s[e->pos] == 'u' || e->s[e->pos] == 'U' ||
               e->s[e->pos] == 'l' || e->s[e->pos] == 'L') {
            if (e->s[e->pos] == 'u' || e->s[e->pos] == 'U') has_u = true;
            e->pos++;
        }
        bool is_uns = has_u || (v > (uint64_t)INT64_MAX);
        return (IfVal){ v, is_uns };
    }
    if (is_id_start(e->s[e->pos])) {
        size_t s = e->pos;
        while (is_id_char(e->s[e->pos])) e->pos++;
        size_t n = e->pos - s;
        if (n == 4 && memcmp(e->s + s, "true", 4) == 0) return (IfVal){ 1u, false };
        return (IfVal){ 0u, false }; /* undefined identifiers evaluate to 0 in C #if */
    }
    return (IfVal){ 0u, false };
}

static IfVal ie_parse_unary(IfEval *e) {
    ie_skip(e);
    if (e->s[e->pos] == '!') {
        e->pos++;
        IfVal v = ie_parse_unary(e);
        return (IfVal){ v.u == 0u ? 1u : 0u, false };
    }
    if (e->s[e->pos] == '~') {
        e->pos++;
        IfVal v = ie_parse_unary(e);
        return (IfVal){ ~v.u, v.is_unsigned };
    }
    if (e->s[e->pos] == '-') {
        e->pos++;
        IfVal v = ie_parse_unary(e);
        return (IfVal){ 0ULL - v.u, v.is_unsigned };
    }
    if (e->s[e->pos] == '+') {
        e->pos++;
        return ie_parse_unary(e);
    }
    return ie_parse_primary(e);
}

static IfVal ie_parse_mul(IfEval *e) {
    IfVal v = ie_parse_unary(e);
    for (;;) {
        ie_skip(e);
        char c = e->s[e->pos];
        if (c == '*') {
            e->pos++;
            IfVal r = ie_parse_unary(e);
            v.u = v.u * r.u;
            v.is_unsigned = v.is_unsigned || r.is_unsigned;
        } else if (c == '/' || c == '%') {
            e->pos++;
            IfVal r = ie_parse_unary(e);
            bool uns = v.is_unsigned || r.is_unsigned;
            if (r.u == 0u) {
                v = (IfVal){ 0u, uns };
            } else if (uns) {
                v = (IfVal){ (c == '/') ? (v.u / r.u) : (v.u % r.u), true };
            } else {
                int64_t ls = (int64_t)v.u;
                int64_t rs = (int64_t)r.u;
                if (ls == INT64_MIN && rs == -1) {
                    v = (IfVal){ (c == '/') ? (uint64_t)INT64_MIN : 0u, false };
                } else {
                    v = (IfVal){ (uint64_t)((c == '/') ? (ls / rs) : (ls % rs)), false };
                }
            }
        } else break;
    }
    return v;
}

static IfVal ie_parse_add(IfEval *e) {
    IfVal v = ie_parse_mul(e);
    for (;;) {
        ie_skip(e);
        char c = e->s[e->pos];
        if (c == '+' || c == '-') {
            e->pos++;
            IfVal r = ie_parse_mul(e);
            v.u = (c == '+') ? (v.u + r.u) : (v.u - r.u);
            v.is_unsigned = v.is_unsigned || r.is_unsigned;
        } else break;
    }
    return v;
}

static IfVal ie_parse_shift(IfEval *e) {
    IfVal v = ie_parse_add(e);
    for (;;) {
        ie_skip(e);
        if (e->s[e->pos] == '<' && e->s[e->pos + 1] == '<') {
            e->pos += 2;
            IfVal r = ie_parse_add(e);
            uint32_t sh = (uint32_t)(r.u & 63u);
            v.u = (sh == 0u) ? v.u : (v.u << sh);
        } else if (e->s[e->pos] == '>' && e->s[e->pos + 1] == '>') {
            e->pos += 2;
            IfVal r = ie_parse_add(e);
            uint32_t sh = (uint32_t)(r.u & 63u);
            if (sh > 0u) {
                if (v.is_unsigned) {
                    v.u >>= sh;
                } else {
                    int64_t ls = (int64_t)v.u;
                    if (ls < 0) {
                        v.u = (v.u >> sh) | (~0ULL << (64u - sh));
                    } else {
                        v.u >>= sh;
                    }
                }
            }
        } else break;
    }
    return v;
}

static IfVal ie_parse_rel(IfEval *e) {
    IfVal v = ie_parse_shift(e);
    for (;;) {
        ie_skip(e);
        int op = 0; /* 1:<, 2:<=, 3:>, 4:>= */
        if (e->s[e->pos] == '<' && e->s[e->pos + 1] == '=') { e->pos += 2; op = 2; }
        else if (e->s[e->pos] == '>' && e->s[e->pos + 1] == '=') { e->pos += 2; op = 4; }
        else if (e->s[e->pos] == '<') { e->pos++; op = 1; }
        else if (e->s[e->pos] == '>') { e->pos++; op = 3; }
        else break;
        IfVal r = ie_parse_shift(e);
        bool uns = v.is_unsigned || r.is_unsigned;
        bool res = false;
        if (uns) {
            if (op == 1) res = (v.u < r.u);
            else if (op == 2) res = (v.u <= r.u);
            else if (op == 3) res = (v.u > r.u);
            else res = (v.u >= r.u);
        } else {
            int64_t ls = (int64_t)v.u;
            int64_t rs = (int64_t)r.u;
            if (op == 1) res = (ls < rs);
            else if (op == 2) res = (ls <= rs);
            else if (op == 3) res = (ls > rs);
            else res = (ls >= rs);
        }
        v = (IfVal){ res ? 1u : 0u, false };
    }
    return v;
}

static IfVal ie_parse_eq(IfEval *e) {
    IfVal v = ie_parse_rel(e);
    for (;;) {
        ie_skip(e);
        if (e->s[e->pos] == '=' && e->s[e->pos + 1] == '=') {
            e->pos += 2;
            IfVal r = ie_parse_rel(e);
            v = (IfVal){ (v.u == r.u) ? 1u : 0u, false };
        } else if (e->s[e->pos] == '!' && e->s[e->pos + 1] == '=') {
            e->pos += 2;
            IfVal r = ie_parse_rel(e);
            v = (IfVal){ (v.u != r.u) ? 1u : 0u, false };
        } else break;
    }
    return v;
}

static IfVal ie_parse_bitand(IfEval *e) {
    IfVal v = ie_parse_eq(e);
    for (;;) {
        ie_skip(e);
        if (e->s[e->pos] == '&' && e->s[e->pos + 1] != '&') {
            e->pos++;
            IfVal r = ie_parse_eq(e);
            v = (IfVal){ v.u & r.u, v.is_unsigned || r.is_unsigned };
        } else break;
    }
    return v;
}

static IfVal ie_parse_bitxor(IfEval *e) {
    IfVal v = ie_parse_bitand(e);
    for (;;) {
        ie_skip(e);
        if (e->s[e->pos] == '^') {
            e->pos++;
            IfVal r = ie_parse_bitand(e);
            v = (IfVal){ v.u ^ r.u, v.is_unsigned || r.is_unsigned };
        } else break;
    }
    return v;
}

static IfVal ie_parse_bitor(IfEval *e) {
    IfVal v = ie_parse_bitxor(e);
    for (;;) {
        ie_skip(e);
        if (e->s[e->pos] == '|' && e->s[e->pos + 1] != '|') {
            e->pos++;
            IfVal r = ie_parse_bitxor(e);
            v = (IfVal){ v.u | r.u, v.is_unsigned || r.is_unsigned };
        } else break;
    }
    return v;
}

static IfVal ie_parse_logand(IfEval *e) {
    IfVal v = ie_parse_bitor(e);
    for (;;) {
        ie_skip(e);
        if (e->s[e->pos] == '&' && e->s[e->pos + 1] == '&') {
            e->pos += 2;
            IfVal r = ie_parse_bitor(e);
            v = (IfVal){ (v.u != 0u && r.u != 0u) ? 1u : 0u, false };
        } else break;
    }
    return v;
}

static IfVal ie_parse_logor(IfEval *e) {
    IfVal v = ie_parse_logand(e);
    for (;;) {
        ie_skip(e);
        if (e->s[e->pos] == '|' && e->s[e->pos + 1] == '|') {
            e->pos += 2;
            IfVal r = ie_parse_logand(e);
            v = (IfVal){ (v.u != 0u || r.u != 0u) ? 1u : 0u, false };
        } else break;
    }
    return v;
}

static IfVal ie_parse_ternary(IfEval *e) {
    IfVal c = ie_parse_logor(e);
    ie_skip(e);
    if (e->s[e->pos] == '?') {
        e->pos++;
        IfVal t = ie_parse_expr(e);
        ie_skip(e);
        if (e->s[e->pos] == ':') e->pos++;
        IfVal f = ie_parse_ternary(e);
        bool uns = t.is_unsigned || f.is_unsigned;
        return (IfVal){ c.u != 0u ? t.u : f.u, uns };
    }
    return c;
}

static IfVal ie_parse_expr(IfEval *e) {
    IfVal v = ie_parse_ternary(e);
    for (;;) {
        ie_skip(e);
        if (e->s[e->pos] == ',') {
            e->pos++;
            v = ie_parse_ternary(e);
        } else break;
    }
    return v;
}

static bool pp_eval_if_expr(PpCtx *ctx, const char *expr, const char *cur_file, uint32_t cur_line) {
    /* Resolve `defined(X)` and `defined X` before macro expansion */
    PpBuf pre;
    ppbuf_init(&pre);
    size_t i = 0;
    while (expr[i] != '\0') {
        if (expr[i] == '/' && expr[i + 1] == '/') {
            break;
        }
        if (expr[i] == '/' && expr[i + 1] == '*') {
            i += 2;
            while (expr[i] != '\0' && !(expr[i] == '*' && expr[i + 1] == '/')) i++;
            if (expr[i] == '*') i += 2;
            ppbuf_putc(&pre, ' ');
            continue;
        }
        if (expr[i] == '\'' || expr[i] == '"') {
            char q = expr[i];
            ppbuf_putc(&pre, expr[i++]);
            while (expr[i] != '\0' && expr[i] != q) {
                if (expr[i] == '\\' && expr[i + 1] != '\0') ppbuf_putc(&pre, expr[i++]);
                ppbuf_putc(&pre, expr[i++]);
            }
            if (expr[i] == q) ppbuf_putc(&pre, expr[i++]);
            continue;
        }
        if (is_id_start(expr[i])) {
            size_t s = i;
            while (is_id_char(expr[i])) i++;
            if (i - s == 7 && memcmp(expr + s, "defined", 7) == 0) {
                size_t j = i;
                while (expr[j] == ' ' || expr[j] == '\t') j++;
                bool paren = false;
                if (expr[j] == '(') { paren = true; j++; while (expr[j] == ' ' || expr[j] == '\t') j++; }
                size_t ns = j;
                while (is_id_char(expr[j])) j++;
                char *mname = pp_strndup(expr + ns, j - ns);
                bool is_def = (pp_find_macro(ctx, mname) >= 0);
                free(mname);
                if (paren) {
                    while (expr[j] == ' ' || expr[j] == '\t') j++;
                    if (expr[j] == ')') j++;
                }
                ppbuf_putc(&pre, is_def ? '1' : '0');
                i = j;
                continue;
            }
            ppbuf_putn(&pre, expr + s, i - s);
            continue;
        }
        ppbuf_putc(&pre, expr[i++]);
    }
    char *exp = pp_expand_text(ctx, pre.data, cur_file, cur_line, NULL, 0);
    ppbuf_free(&pre);

    IfEval ev;
    ev.s = exp;
    ev.pos = 0;
    IfVal val = ie_parse_expr(&ev);
    free(exp);
    return val.u != 0u;
}

/* ========================================================================= */
/* C Preprocessor Driver                                                     */
/* ========================================================================= */

static bool pp_run_c(PpCtx *ctx, const char *src, const char *filename,
                     uint32_t depth, PpBuf *out) {
    if (depth > 32) {
        fprintf(ctx->err, "%s: preprocess error: #include nesting depth exceeded (max 32)\n", filename);
        ctx->failed = true;
        return false;
    }

    CondFrame conds[64];
    uint32_t nconds = 0;
    bool in_block_comment = false;
    uint32_t line = 1;
    size_t i = 0;

    while (src[i] != '\0' && !ctx->failed) {
        /* Read one logical line (joining backslash-newline continuations) */
        PpBuf lbuf;
        ppbuf_init(&lbuf);
        uint32_t line_start = line;
        uint32_t joined_lines = 0;
        while (src[i] != '\0') {
            if (src[i] == '\\' && src[i + 1] == '\r' && src[i + 2] == '\n') {
                i += 3; line++; joined_lines++; continue;
            }
            if (src[i] == '\\' && src[i + 1] == '\n') {
                i += 2; line++; joined_lines++; continue;
            }
            if (src[i] == '\r' && src[i + 1] == '\n') { i += 2; line++; break; }
            if (src[i] == '\n') { i++; line++; break; }
            ppbuf_putc(&lbuf, src[i++]);
        }

        bool active = (nconds == 0) ? true : conds[nconds - 1].active;
        const char *ls = lbuf.data;
        size_t p = 0;
        while (ls[p] == ' ' || ls[p] == '\t') p++;

        if (!in_block_comment && ls[p] == '#') {
            p++;
            while (ls[p] == ' ' || ls[p] == '\t') p++;
            size_t ds = p;
            while (is_id_char(ls[p])) p++;
            char *dir = pp_strndup(ls + ds, p - ds);
            while (ls[p] == ' ' || ls[p] == '\t') p++;

            if (strcmp(dir, "ifdef") == 0 || strcmp(dir, "ifndef") == 0) {
                size_t ns = p;
                while (is_id_char(ls[p])) p++;
                char *mname = pp_strndup(ls + ns, p - ns);
                bool cond = (pp_find_macro(ctx, mname) >= 0);
                if (strcmp(dir, "ifndef") == 0) cond = !cond;
                free(mname);
                if (nconds < 64) {
                    conds[nconds].parent_active = active;
                    conds[nconds].active = active && cond;
                    conds[nconds].any_taken = conds[nconds].active;
                    conds[nconds].saw_else = false;
                    nconds++;
                }
            } else if (strcmp(dir, "if") == 0) {
                bool cond = active ? pp_eval_if_expr(ctx, ls + p, filename, line_start) : false;
                if (nconds < 64) {
                    conds[nconds].parent_active = active;
                    conds[nconds].active = active && cond;
                    conds[nconds].any_taken = conds[nconds].active;
                    conds[nconds].saw_else = false;
                    nconds++;
                }
            } else if (strcmp(dir, "elif") == 0) {
                if (nconds > 0 && !conds[nconds - 1].saw_else) {
                    CondFrame *cf = &conds[nconds - 1];
                    if (cf->parent_active && !cf->any_taken) {
                        bool cond = pp_eval_if_expr(ctx, ls + p, filename, line_start);
                        cf->active = cond;
                        if (cond) cf->any_taken = true;
                    } else {
                        cf->active = false;
                    }
                }
            } else if (strcmp(dir, "else") == 0) {
                if (nconds > 0 && !conds[nconds - 1].saw_else) {
                    CondFrame *cf = &conds[nconds - 1];
                    cf->saw_else = true;
                    cf->active = cf->parent_active && !cf->any_taken;
                    if (cf->active) cf->any_taken = true;
                }
            } else if (strcmp(dir, "endif") == 0) {
                if (nconds > 0) nconds--;
            } else if (active) {
                if (strcmp(dir, "define") == 0) {
                    size_t ns = p;
                    while (is_id_char(ls[p])) p++;
                    if (p > ns) {
                        char *mname = pp_strndup(ls + ns, p - ns);
                        bool is_func = false;
                        char **params = NULL;
                        uint32_t nparams = 0;
                        if (ls[p] == '(') {
                            is_func = true;
                            p++;
                            char *plist[32];
                            while (ls[p] != '\0' && ls[p] != ')') {
                                while (ls[p] == ' ' || ls[p] == '\t') p++;
                                if (ls[p] == ')') break;
                                size_t ps = p;
                                while (is_id_char(ls[p])) p++;
                                if (p > ps && nparams < 32) {
                                    plist[nparams++] = pp_strndup(ls + ps, p - ps);
                                }
                                while (ls[p] == ' ' || ls[p] == '\t') p++;
                                if (ls[p] == ',') p++;
                                else if (ls[p] != ')') break;
                            }
                            if (ls[p] == ')') p++;
                            if (nparams > 0) {
                                params = (char **)malloc(sizeof(char *) * nparams);
                                if (!params) abort();
                                memcpy(params, plist, sizeof(char *) * nparams);
                            }
                        }
                        while (ls[p] == ' ' || ls[p] == '\t') p++;
                        /* Strip trailing // comment from macro body */
                        const char *body_start = ls + p;
                        size_t blen = strlen(body_start);
                        for (size_t k = 0; k + 1 < blen; k++) {
                            if (body_start[k] == '"' || body_start[k] == '\'') {
                                char q = body_start[k++];
                                while (k < blen && body_start[k] != q) {
                                    if (body_start[k] == '\\' && k + 1 < blen) k++;
                                    k++;
                                }
                            } else if (body_start[k] == '/' && body_start[k + 1] == '/') {
                                blen = k;
                                break;
                            }
                        }
                        char *body = pp_trim(body_start, blen);
                        pp_define_macro(ctx, mname, is_func, params, nparams, body);
                        free(body);
                        free(mname);
                    }
                } else if (strcmp(dir, "undef") == 0) {
                    size_t ns = p;
                    while (is_id_char(ls[p])) p++;
                    char *mname = pp_strndup(ls + ns, p - ns);
                    pp_undef_macro(ctx, mname);
                    free(mname);
                } else if (strcmp(dir, "include") == 0) {
                    char *inc_arg = pp_expand_text(ctx, ls + p, filename, line_start, NULL, 0);
                    const char *q = inc_arg;
                    while (*q == ' ' || *q == '\t') q++;
                    bool is_sys = false;
                    char end_ch = '"';
                    if (*q == '<') { is_sys = true; end_ch = '>'; q++; }
                    else if (*q == '"') { q++; }
                    const char *es = strchr(q, end_ch);
                    if (es) {
                        char *inc_path = pp_strndup(q, (size_t)(es - q));
                        char resolved[1024];
                        char *ibuf = pp_resolve_include(ctx, filename, inc_path, is_sys,
                                                        resolved, sizeof(resolved));
                        if (ibuf) {
                            pp_run_c(ctx, ibuf, resolved, depth + 1, out);
                            free(ibuf);
                        } else if (!(is_sys && ctx->spec->lexer.ignore_system_includes)) {
                            fprintf(ctx->err, "%s:%u: preprocess error: cannot open include '%s'\n",
                                    filename, line_start, inc_path);
                            ctx->failed = true;
                        }
                        free(inc_path);
                    }
                    free(inc_arg);
                } else if (strcmp(dir, "error") == 0) {
                    fprintf(ctx->err, "%s:%u: #error %s\n", filename, line_start, ls + p);
                    ctx->failed = true;
                }
                /* #pragma, #line, empty # -> ignored cleanly */
            }
            free(dir);
            ppbuf_putc(out, '\n');
            for (uint32_t j = 0; j < joined_lines; j++) ppbuf_putc(out, '\n');
            ppbuf_free(&lbuf);
            continue;
        }

        if (active) {
            /* Update block-comment tracking across lines */
            bool line_started_in_comment = in_block_comment;
            for (size_t k = 0; ls[k] != '\0'; k++) {
                if (in_block_comment) {
                    if (ls[k] == '*' && ls[k + 1] == '/') { in_block_comment = false; k++; }
                } else if (ls[k] == '"' || ls[k] == '\'') {
                    char q = ls[k++];
                    while (ls[k] != '\0' && ls[k] != q) {
                        if (ls[k] == '\\' && ls[k + 1] != '\0') k++;
                        k++;
                    }
                    if (ls[k] == '\0') break;
                } else if (ls[k] == '/' && ls[k + 1] == '/') {
                    break;
                } else if (ls[k] == '/' && ls[k + 1] == '*') {
                    in_block_comment = true;
                    k++;
                }
            }
            if (line_started_in_comment) {
                ppbuf_puts(out, ls);
            } else {
                char *exp = pp_expand_text(ctx, ls, filename, line_start, NULL, 0);
                ppbuf_puts(out, exp);
                free(exp);
            }
        }
        ppbuf_putc(out, '\n');
        for (uint32_t j = 0; j < joined_lines; j++) ppbuf_putc(out, '\n');
        ppbuf_free(&lbuf);
    }
    return !ctx->failed;
}

/* ========================================================================= */
/* Pascal Preprocessor Driver ({$I}, {$DEFINE}, {$UNDEF}, {$IFDEF}/{$ENDIF}) */
/* ========================================================================= */

static bool pp_run_pascal(PpCtx *ctx, const char *src, const char *filename,
                          uint32_t depth, PpBuf *out) {
    if (depth > 32) {
        fprintf(ctx->err, "%s: preprocess error: {$I} nesting depth exceeded (max 32)\n", filename);
        ctx->failed = true;
        return false;
    }

    CondFrame conds[64];
    uint32_t nconds = 0;
    uint32_t line = 1;
    size_t i = 0;

    while (src[i] != '\0' && !ctx->failed) {
        bool active = (nconds == 0) ? true : conds[nconds - 1].active;
        if (src[i] == '{' && src[i + 1] == '$') {
            size_t start = i + 2;
            uint32_t dline = line;
            size_t j = start;
            while (src[j] != '\0' && src[j] != '}') {
                if (src[j] == '\n') line++;
                j++;
            }
            if (src[j] == '}') {
                size_t k = start;
                while (k < j && (src[k] == ' ' || src[k] == '\t')) k++;
                size_t ds = k;
                while (k < j && is_id_char(src[k])) k++;
                char *dir = pp_strndup(src + ds, k - ds);
                while (k < j && (src[k] == ' ' || src[k] == '\t')) k++;
                char *arg = pp_trim(src + k, j - k);

                bool handled = false;
                if (pp_ci_eq(dir, "ifdef") || pp_ci_eq(dir, "ifndef")) {
                    bool cond = (pp_find_macro(ctx, arg) >= 0);
                    if (pp_ci_eq(dir, "ifndef")) cond = !cond;
                    if (nconds < 64) {
                        conds[nconds].parent_active = active;
                        conds[nconds].active = active && cond;
                        conds[nconds].any_taken = conds[nconds].active;
                        conds[nconds].saw_else = false;
                        nconds++;
                    }
                    handled = true;
                } else if (pp_ci_eq(dir, "else")) {
                    if (nconds > 0 && !conds[nconds - 1].saw_else) {
                        CondFrame *cf = &conds[nconds - 1];
                        cf->saw_else = true;
                        cf->active = cf->parent_active && !cf->any_taken;
                        if (cf->active) cf->any_taken = true;
                    }
                    handled = true;
                } else if (pp_ci_eq(dir, "endif")) {
                    if (nconds > 0) nconds--;
                    handled = true;
                } else if (active && pp_ci_eq(dir, "define")) {
                    pp_define_macro(ctx, arg, false, NULL, 0, "1");
                    handled = true;
                } else if (active && pp_ci_eq(dir, "undef")) {
                    pp_undef_macro(ctx, arg);
                    handled = true;
                } else if (active && (pp_ci_eq(dir, "i") || pp_ci_eq(dir, "include"))) {
                    const char *p = arg;
                    size_t plen = strlen(p);
                    if (plen >= 2 && ((p[0] == '\'' && p[plen - 1] == '\'') ||
                                      (p[0] == '"' && p[plen - 1] == '"'))) {
                        p++; plen -= 2;
                    }
                    char *inc_path = pp_strndup(p, plen);
                    char resolved[1024];
                    char *ibuf = pp_resolve_include(ctx, filename, inc_path, false,
                                                    resolved, sizeof(resolved));
                    if (ibuf) {
                        pp_run_pascal(ctx, ibuf, resolved, depth + 1, out);
                        free(ibuf);
                    } else {
                        fprintf(ctx->err, "%s:%u: preprocess error: cannot open include '%s'\n",
                                filename, dline, inc_path);
                        ctx->failed = true;
                    }
                    free(inc_path);
                    handled = true;
                }

                free(dir);
                free(arg);
                if (handled) {
                    /* Preserve newlines inside directive */
                    for (size_t c = i; c <= j; c++) {
                        if (src[c] == '\n') ppbuf_putc(out, '\n');
                    }
                    i = j + 1;
                    continue;
                }
            }
        }

        if (src[i] == '(' && src[i + 1] == '*') {
            if (active) { ppbuf_putc(out, src[i]); ppbuf_putc(out, src[i + 1]); }
            i += 2;
            while (src[i] != '\0' && !(src[i] == '*' && src[i + 1] == ')')) {
                if (src[i] == '\n') { line++; ppbuf_putc(out, '\n'); }
                else if (active) ppbuf_putc(out, src[i]);
                i++;
            }
            if (src[i] == '*') {
                if (active) { ppbuf_putc(out, '*'); ppbuf_putc(out, ')'); }
                i += 2;
            }
            continue;
        }
        if (src[i] == '\'' && active) {
            ppbuf_putc(out, src[i++]);
            while (src[i] != '\0') {
                if (src[i] == '\'' && src[i + 1] == '\'') {
                    ppbuf_putc(out, src[i++]);
                    ppbuf_putc(out, src[i++]);
                    continue;
                }
                if (src[i] == '\'') { ppbuf_putc(out, src[i++]); break; }
                if (src[i] == '\n') line++;
                ppbuf_putc(out, src[i++]);
            }
            continue;
        }
        if (src[i] == '/' && src[i + 1] == '/') {
            while (src[i] != '\0' && src[i] != '\n') {
                if (active) ppbuf_putc(out, src[i]);
                i++;
            }
            continue;
        }
        if (src[i] == '\n') {
            line++;
            ppbuf_putc(out, '\n');
            i++;
            continue;
        }
        if (active) ppbuf_putc(out, src[i]);
        i++;
    }
    return !ctx->failed;
}

/* ========================================================================= */
/* Public Entry Point                                                        */
/* ========================================================================= */

char *boot_preprocess_source(PmlSpec *spec, const char *src, const char *filename,
                             const PreprocOpts *opts, FILE *err) {
    if (!spec || spec->lexer.preprocess == PREPROC_NONE) {
        return pp_strdup(src ? src : "");
    }

    PpCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.spec = spec;
    ctx.opts = opts;
    ctx.err = err;
    ctx.case_insensitive = (spec->lexer.preprocess == PREPROC_PASCAL) || !spec->policy.case_sensitive;

    pp_define_macro(&ctx, "__PIRBOOT__", false, NULL, 0, "1");
    if (opts) {
        for (uint32_t i = 0; i < opts->n_defines; i++) {
            const char *d = opts->defines[i];
            if (!d || !d[0]) continue;
            const char *eq = strchr(d, '=');
            if (eq) {
                char *nm = pp_strndup(d, (size_t)(eq - d));
                pp_define_macro(&ctx, nm, false, NULL, 0, eq + 1);
                free(nm);
            } else {
                pp_define_macro(&ctx, d, false, NULL, 0, "1");
            }
        }
    }

    PpBuf out;
    ppbuf_init(&out);
    bool ok = false;
    if (spec->lexer.preprocess == PREPROC_C) {
        ok = pp_run_c(&ctx, src, filename, 0, &out);
    } else if (spec->lexer.preprocess == PREPROC_PASCAL) {
        ok = pp_run_pascal(&ctx, src, filename, 0, &out);
    }

    pp_ctx_destroy(&ctx);
    if (!ok) {
        ppbuf_free(&out);
        return NULL;
    }
    return out.data;
}
