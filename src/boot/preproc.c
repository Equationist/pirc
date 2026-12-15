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

static bool pp_is_macro_defined(const PpCtx *ctx, const char *name) {
    if (!name || !name[0]) return false;
    if (pp_find_macro(ctx, name) >= 0) return true;
    if (strcmp(name, "__LINE__") == 0 ||
        strcmp(name, "__FILE__") == 0 ||
        strcmp(name, "__DATE__") == 0 ||
        strcmp(name, "__TIME__") == 0 ||
        strcmp(name, "__STDC__") == 0 ||
        strcmp(name, "__STDC_VERSION__") == 0) {
        return true;
    }
    return false;
}

static void pp_skip_ws_and_comments(const char *s, size_t *pos) {
    size_t p = *pos;
    for (;;) {
        while (s[p] == ' ' || s[p] == '\t' || s[p] == '\r' || s[p] == '\n') p++;
        if (s[p] == '/' && s[p + 1] == '/') {
            while (s[p] != '\0' && s[p] != '\n') p++;
            continue;
        }
        if (s[p] == '/' && s[p + 1] == '*') {
            p += 2;
            while (s[p] != '\0' && !(s[p] == '*' && s[p + 1] == '/')) p++;
            if (s[p] == '*') p += 2;
            continue;
        }
        break;
    }
    *pos = p;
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

typedef struct PpChunk {
    char *text;
    size_t len;
    size_t cap;
    const char *hide[32];
    uint32_t nhide;
} PpChunk;

typedef struct PpChunkList {
    PpChunk *items;
    uint32_t count;
    uint32_t cap;
} PpChunkList;

static void pp_cl_init(PpChunkList *cl) {
    cl->items = NULL;
    cl->count = 0;
    cl->cap = 0;
}

static void pp_cl_free(PpChunkList *cl) {
    for (uint32_t i = 0; i < cl->count; i++) {
        free(cl->items[i].text);
    }
    free(cl->items);
    cl->items = NULL;
    cl->count = 0;
    cl->cap = 0;
}

static bool pp_hide_eq(const char *const *a, uint32_t na, const char *const *b, uint32_t nb) {
    if (na != nb) return false;
    for (uint32_t i = 0; i < na; i++) {
        if (a[i] != b[i] && strcmp(a[i], b[i]) != 0) return false;
    }
    return true;
}

static void pp_cl_putn(PpChunkList *cl, const char *s, size_t n,
                       const char *const *hide, uint32_t nhide) {
    if (n == 0) return;
    if (nhide > 32) nhide = 32;
    if (cl->count > 0 && pp_hide_eq(cl->items[cl->count - 1].hide, cl->items[cl->count - 1].nhide, hide, nhide)) {
        PpChunk *c = &cl->items[cl->count - 1];
        if (c->len + n + 1 > c->cap) {
            while (c->len + n + 1 > c->cap) c->cap = c->cap ? c->cap * 2 : 64;
            c->text = (char *)realloc(c->text, c->cap);
            if (!c->text) abort();
        }
        memcpy(c->text + c->len, s, n);
        c->len += n;
        c->text[c->len] = '\0';
        return;
    }
    if (cl->count >= cl->cap) {
        cl->cap = cl->cap ? cl->cap * 2 : 8;
        cl->items = (PpChunk *)realloc(cl->items, sizeof(PpChunk) * cl->cap);
        if (!cl->items) abort();
    }
    PpChunk *c = &cl->items[cl->count++];
    c->cap = n + 1 < 32 ? 32 : n + 1;
    c->text = (char *)malloc(c->cap);
    if (!c->text) abort();
    memcpy(c->text, s, n);
    c->text[n] = '\0';
    c->len = n;
    c->nhide = nhide;
    if (nhide > 0 && hide) memcpy(c->hide, hide, sizeof(const char *) * nhide);
}

static void pp_cl_putc(PpChunkList *cl, char ch, const char *const *hide, uint32_t nhide) {
    pp_cl_putn(cl, &ch, 1, hide, nhide);
}

static void pp_cl_puts(PpChunkList *cl, const char *s, const char *const *hide, uint32_t nhide) {
    pp_cl_putn(cl, s, strlen(s), hide, nhide);
}

static void pp_cl_rtrim_spaces(PpChunkList *cl) {
    while (cl->count > 0) {
        PpChunk *c = &cl->items[cl->count - 1];
        while (c->len > 0 && (c->text[c->len - 1] == ' ' || c->text[c->len - 1] == '\t')) {
            c->len--;
            c->text[c->len] = '\0';
        }
        if (c->len == 0) {
            free(c->text);
            cl->count--;
        } else {
            break;
        }
    }
}

static char *pp_cl_flatten(const PpChunkList *cl) {
    PpBuf out;
    ppbuf_init(&out);
    for (uint32_t i = 0; i < cl->count; i++) {
        ppbuf_putn(&out, cl->items[i].text, cl->items[i].len);
    }
    return out.data;
}

static char *pp_cl_trim_str(const PpChunkList *cl) {
    char *flat = pp_cl_flatten(cl);
    char *res = pp_trim(flat, strlen(flat));
    free(flat);
    return res;
}

static uint32_t hide_union_sets(const char **dst,
                                const char *const *a, uint32_t na,
                                const char *const *b, uint32_t nb) {
    uint32_t n = 0;
    for (uint32_t i = 0; i < na && n < 32; i++) {
        if (!hide_contains(dst, n, a[i])) dst[n++] = a[i];
    }
    for (uint32_t i = 0; i < nb && n < 32; i++) {
        if (!hide_contains(dst, n, b[i])) dst[n++] = b[i];
    }
    return n;
}

static void pp_subst_func_macro_chunks(PpCtx *ctx, const MacroDef *m,
                                       char **raw_args, const PpChunkList *exp_args, uint32_t nargs,
                                       const char *const *base_hide, uint32_t nbase_hide,
                                       PpChunkList *out) {
    const char *b = m->body;
    size_t i = 0;
    while (b[i] != '\0') {
        if (b[i] == '"' || b[i] == '\'') {
            size_t s = i;
            char q = b[i++];
            while (b[i] != '\0' && b[i] != q) {
                if (b[i] == '\\' && b[i + 1] != '\0') i++;
                i++;
            }
            if (b[i] == q) i++;
            pp_cl_putn(out, b + s, i - s, base_hide, nbase_hide);
            continue;
        }
        if (b[i] == '/' && b[i + 1] == '*') {
            i += 2;
            while (b[i] != '\0' && !(b[i] == '*' && b[i + 1] == '/')) i++;
            if (b[i] == '*') i += 2;
            pp_cl_putc(out, ' ', base_hide, nbase_hide);
            continue;
        }
        /* Token paste ## */
        if (b[i] == '#' && b[i + 1] == '#') {
            pp_cl_rtrim_spaces(out);
            i += 2;
            pp_skip_ws_and_comments(b, &i);
            if (is_id_start(b[i])) {
                size_t s = i;
                while (is_id_char(b[i])) i++;
                int32_t pi = pp_find_param(m, b + s, i - s);
                if (pi >= 0 && (uint32_t)pi < nargs) {
                    pp_cl_puts(out, raw_args[pi], base_hide, nbase_hide);
                } else {
                    pp_cl_putn(out, b + s, i - s, base_hide, nbase_hide);
                }
            }
            continue;
        }
        /* Stringify #param */
        if (b[i] == '#') {
            size_t j = i + 1;
            pp_skip_ws_and_comments(b, &j);
            if (is_id_start(b[j])) {
                size_t s = j;
                while (is_id_char(b[j])) j++;
                int32_t pi = pp_find_param(m, b + s, j - s);
                if (pi >= 0 && (uint32_t)pi < nargs) {
                    PpBuf sb;
                    ppbuf_init(&sb);
                    pp_stringify(&sb, raw_args[pi]);
                    pp_cl_putn(out, sb.data, sb.len, base_hide, nbase_hide);
                    ppbuf_free(&sb);
                    i = j;
                    continue;
                }
            }
            pp_cl_putc(out, b[i++], base_hide, nbase_hide);
            continue;
        }
        if (is_id_start(b[i])) {
            size_t s = i;
            while (is_id_char(b[i])) i++;
            int32_t pi = pp_find_param(m, b + s, i - s);
            if (pi >= 0 && (uint32_t)pi < nargs) {
                /* Check if immediately followed by ## (use raw unexpanded arg) */
                size_t la = i;
                pp_skip_ws_and_comments(b, &la);
                if (b[la] == '#' && b[la + 1] == '#') {
                    pp_cl_puts(out, raw_args[pi], base_hide, nbase_hide);
                } else {
                    const PpChunkList *ea = &exp_args[pi];
                    for (uint32_t ci = 0; ci < ea->count; ci++) {
                        const char *uh[32];
                        uint32_t nuh = hide_union_sets(uh, ea->items[ci].hide, ea->items[ci].nhide,
                                                       base_hide, nbase_hide);
                        pp_cl_putn(out, ea->items[ci].text, ea->items[ci].len, uh, nuh);
                    }
                }
            } else {
                pp_cl_putn(out, b + s, i - s, base_hide, nbase_hide);
            }
            continue;
        }
        pp_cl_putc(out, b[i++], base_hide, nbase_hide);
    }
    (void)ctx;
}

typedef struct PpSeg {
    char *buf;
    size_t pos;
    const char *hide[32];
    uint32_t nhide;
} PpSeg;

typedef struct PpStream {
    PpSeg *segs;
    uint32_t nsegs;
    uint32_t cap;
} PpStream;

static void ps_init_empty(PpStream *ps) {
    ps->segs = NULL;
    ps->nsegs = 0;
    ps->cap = 0;
}

static void ps_destroy(PpStream *ps) {
    for (uint32_t i = 0; i < ps->nsegs; i++) {
        free(ps->segs[i].buf);
    }
    free(ps->segs);
    ps->segs = NULL;
    ps->nsegs = 0;
    ps->cap = 0;
}

static void ps_pop_empty(PpStream *ps) {
    while (ps->nsegs > 0 && ps->segs[ps->nsegs - 1].buf[ps->segs[ps->nsegs - 1].pos] == '\0') {
        free(ps->segs[ps->nsegs - 1].buf);
        ps->nsegs--;
    }
}

static bool ps_push(PpStream *ps, const char *text, const char *const *hide, uint32_t nhide) {
    if (!text || text[0] == '\0') return true;
    if (ps->nsegs >= 4096) return false;
    if (ps->nsegs >= ps->cap) {
        ps->cap = ps->cap ? ps->cap * 2 : 32;
        ps->segs = (PpSeg *)realloc(ps->segs, sizeof(PpSeg) * ps->cap);
        if (!ps->segs) abort();
    }
    PpSeg *s = &ps->segs[ps->nsegs++];
    s->buf = pp_strndup(text, strlen(text));
    s->pos = 0;
    s->nhide = nhide < 32 ? nhide : 32;
    if (s->nhide > 0 && hide) memcpy(s->hide, hide, sizeof(const char *) * s->nhide);
    return true;
}

static bool ps_push_chunks(PpStream *ps, const PpChunkList *cl) {
    if (cl->count > 4096 || ps->nsegs + cl->count > 4096) return false;
    for (uint32_t i = cl->count; i > 0; i--) {
        const PpChunk *c = &cl->items[i - 1];
        if (!ps_push(ps, c->text, c->hide, c->nhide)) return false;
    }
    return true;
}

static char ps_peekc(PpStream *ps) {
    ps_pop_empty(ps);
    if (ps->nsegs == 0) return '\0';
    PpSeg *s = &ps->segs[ps->nsegs - 1];
    return s->buf[s->pos];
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
 * whitespace/comments followed by a balanced `(...)` argument list (ignoring comments/strings). */
static bool ps_peek_has_call_args(const PpStream *ps) {
    int32_t si = (int32_t)ps->nsegs - 1;
    size_t pos = (si >= 0) ? ps->segs[si].pos : 0;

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
        if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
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
            if (c2 == '/') {
                for (;;) {
                    PS_ADV(c2);
                    if (c2 == '\0' || c2 == '\n') break;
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
            if (c2 == '/') {
                for (;;) {
                    PS_ADV(c2);
                    if (c2 == '\0' || c2 == '\n') break;
                }
                continue;
            }
            si = save_si;
            pos = save_pos;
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

static void pp_expand_chunks(PpCtx *ctx, const PpChunkList *input,
                             const char *cur_file, uint32_t cur_line,
                             PpChunkList *out) {
    PpStream ps;
    ps_init_empty(&ps);
    if (!ps_push_chunks(&ps, input)) {
        for (uint32_t ci = 0; ci < input->count; ci++) {
            pp_cl_putn(out, input->items[ci].text, input->items[ci].len,
                       input->items[ci].hide, input->items[ci].nhide);
        }
        ps_destroy(&ps);
        return;
    }

    for (;;) {
        ps_pop_empty(&ps);
        if (ps.nsegs == 0) break;
        PpSeg *seg = &ps.segs[ps.nsegs - 1];
        const char *sbuf = seg->buf;
        size_t i = seg->pos;

        /* Preserve strings and char literals verbatim */
        if (sbuf[i] == '"' || sbuf[i] == '\'') {
            size_t s = i;
            char q = sbuf[i++];
            while (sbuf[i] != '\0' && sbuf[i] != q) {
                if (sbuf[i] == '\\' && sbuf[i + 1] != '\0') i++;
                i++;
            }
            if (sbuf[i] == q) i++;
            pp_cl_putn(out, sbuf + s, i - s, seg->hide, seg->nhide);
            seg->pos = i;
            continue;
        }
        /* Preserve // and block comments */
        if (sbuf[i] == '/' && sbuf[i + 1] == '/') {
            size_t s = i;
            while (sbuf[i] != '\0' && sbuf[i] != '\n') i++;
            pp_cl_putn(out, sbuf + s, i - s, seg->hide, seg->nhide);
            seg->pos = i;
            continue;
        }
        if (sbuf[i] == '/' && sbuf[i + 1] == '*') {
            size_t s = i;
            i += 2;
            while (sbuf[i] != '\0' && !(sbuf[i] == '*' && sbuf[i + 1] == '/')) i++;
            if (sbuf[i] == '*') i += 2;
            pp_cl_putn(out, sbuf + s, i - s, seg->hide, seg->nhide);
            seg->pos = i;
            continue;
        }
        if (is_id_start(sbuf[i])) {
            size_t s = i;
            while (is_id_char(sbuf[i])) i++;
            size_t nlen = i - s;
            seg->pos = i;

            /* Save this identifier's hide-set before any segment pop/push */
            const char *name_hide[32];
            uint32_t name_nhide = seg->nhide;
            if (name_nhide > 0) memcpy(name_hide, seg->hide, sizeof(const char *) * name_nhide);

            if (nlen == 8 && memcmp(sbuf + s, "__LINE__", 8) == 0) {
                char lbuf[32];
                snprintf(lbuf, sizeof(lbuf), "%u", cur_line);
                pp_cl_puts(out, lbuf, name_hide, name_nhide);
                continue;
            }
            if (nlen == 8 && memcmp(sbuf + s, "__FILE__", 8) == 0) {
                PpBuf sb;
                ppbuf_init(&sb);
                pp_stringify(&sb, cur_file ? cur_file : "");
                pp_cl_putn(out, sb.data, sb.len, name_hide, name_nhide);
                ppbuf_free(&sb);
                continue;
            }
            if (nlen == 8 && memcmp(sbuf + s, "__DATE__", 8) == 0) {
                pp_cl_puts(out, "\"Jan  1 2026\"", name_hide, name_nhide);
                continue;
            }
            if (nlen == 8 && memcmp(sbuf + s, "__TIME__", 8) == 0) {
                pp_cl_puts(out, "\"00:00:00\"", name_hide, name_nhide);
                continue;
            }
            if (nlen == 8 && memcmp(sbuf + s, "__STDC__", 8) == 0) {
                pp_cl_puts(out, "1", name_hide, name_nhide);
                continue;
            }
            if (nlen == 16 && memcmp(sbuf + s, "__STDC_VERSION__", 16) == 0) {
                pp_cl_puts(out, "199901L", name_hide, name_nhide);
                continue;
            }

            char *name = pp_strndup(sbuf + s, nlen);
            int32_t mi = (!hide_contains(name_hide, name_nhide, name)) ? pp_find_macro(ctx, name) : -1;
            if (mi < 0) {
                pp_cl_putn(out, name, nlen, name_hide, name_nhide);
                free(name);
                continue;
            }
            const MacroDef *m = &ctx->macros[mi];
            if (!m->is_func) {
                const char *next_hide[32];
                uint32_t next_nhide = hide_union(next_hide, name_hide, name_nhide, m->name);
                if (!ps_push(&ps, m->body, next_hide, next_nhide)) {
                    pp_cl_puts(out, m->body, next_hide, next_nhide);
                }
                free(name);
                continue;
            }
            /* Function-like macro: rescan across segment boundaries for `(...)` */
            if (!ps_peek_has_call_args(&ps)) {
                pp_cl_putn(out, name, nlen, name_hide, name_nhide);
                free(name);
                continue;
            }

            /* Consume whitespace, optional comments, and opening '(' */
            char ch = '\0';
            for (;;) {
                ch = ps_getc(&ps, NULL, NULL);
                if (ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n') continue;
                if (ch == '/') {
                    char c2 = ps_peekc(&ps);
                    if (c2 == '*') {
                        (void)ps_getc(&ps, NULL, NULL);
                        char prev = '\0';
                        for (;;) {
                            c2 = ps_getc(&ps, NULL, NULL);
                            if (c2 == '\0') break;
                            if (prev == '*' && c2 == '/') break;
                            prev = c2;
                        }
                        continue;
                    }
                    if (c2 == '/') {
                        (void)ps_getc(&ps, NULL, NULL);
                        for (;;) {
                            c2 = ps_getc(&ps, NULL, NULL);
                            if (c2 == '\0' || c2 == '\n') break;
                        }
                        continue;
                    }
                }
                break;
            }

            /* Collect raw arguments up to matching ')' across segments, preserving per-token hidesets */
            PpChunkList raw_chunks[32];
            char *raw_args[32];
            PpChunkList exp_args[32];
            uint32_t nargs = 0;
            int depth = 1;
            PpChunkList cur_arg;
            pp_cl_init(&cur_arg);
            const char *rparen_hide[32];
            uint32_t rparen_nhide = 0;

            while (depth > 0) {
                const char *const *ch_hide_ptr = NULL;
                uint32_t ch_nhide = 0;
                ch = ps_getc(&ps, &ch_hide_ptr, &ch_nhide);
                if (ch == '\0') break;
                const char *local_hide[32];
                uint32_t local_nhide = ch_nhide < 32 ? ch_nhide : 32;
                if (local_nhide > 0 && ch_hide_ptr) memcpy(local_hide, ch_hide_ptr, sizeof(const char *) * local_nhide);

                if (ch == '"' || ch == '\'') {
                    char q = ch;
                    pp_cl_putc(&cur_arg, ch, local_hide, local_nhide);
                    for (;;) {
                        ch = ps_getc(&ps, NULL, NULL);
                        if (ch == '\0') break;
                        pp_cl_putc(&cur_arg, ch, local_hide, local_nhide);
                        if (ch == '\\') {
                            ch = ps_getc(&ps, NULL, NULL);
                            if (ch == '\0') break;
                            pp_cl_putc(&cur_arg, ch, local_hide, local_nhide);
                            continue;
                        }
                        if (ch == q) break;
                    }
                    continue;
                }
                if (ch == '/') {
                    char c2 = ps_peekc(&ps);
                    if (c2 == '*') {
                        (void)ps_getc(&ps, NULL, NULL);
                        char prev = '\0';
                        for (;;) {
                            c2 = ps_getc(&ps, NULL, NULL);
                            if (c2 == '\0') break;
                            if (prev == '*' && c2 == '/') break;
                            prev = c2;
                        }
                        pp_cl_putc(&cur_arg, ' ', local_hide, local_nhide);
                        continue;
                    }
                    if (c2 == '/') {
                        (void)ps_getc(&ps, NULL, NULL);
                        for (;;) {
                            c2 = ps_getc(&ps, NULL, NULL);
                            if (c2 == '\0' || c2 == '\n') break;
                        }
                        pp_cl_putc(&cur_arg, ' ', local_hide, local_nhide);
                        continue;
                    }
                }
                if (ch == '\r' || ch == '\n') {
                    pp_cl_putc(&cur_arg, ' ', local_hide, local_nhide);
                    continue;
                }
                if (ch == '(') {
                    depth++;
                    pp_cl_putc(&cur_arg, ch, local_hide, local_nhide);
                    continue;
                }
                if (ch == ')') {
                    depth--;
                    if (depth == 0) {
                        rparen_nhide = local_nhide;
                        if (rparen_nhide > 0) memcpy(rparen_hide, local_hide, sizeof(const char *) * rparen_nhide);
                        if (nargs > 0 || m->nparams > 0) {
                            if (nargs < 32) {
                                raw_chunks[nargs] = cur_arg;
                                raw_args[nargs] = pp_cl_trim_str(&cur_arg);
                                nargs++;
                                pp_cl_init(&cur_arg);
                            }
                        }
                        break;
                    }
                    pp_cl_putc(&cur_arg, ch, local_hide, local_nhide);
                    continue;
                }
                if (ch == ',' && depth == 1) {
                    if (nargs < 32) {
                        raw_chunks[nargs] = cur_arg;
                        raw_args[nargs] = pp_cl_trim_str(&cur_arg);
                        nargs++;
                        pp_cl_init(&cur_arg);
                    } else {
                        pp_cl_free(&cur_arg);
                    }
                    continue;
                }
                pp_cl_putc(&cur_arg, ch, local_hide, local_nhide);
            }
            pp_cl_free(&cur_arg);

            for (uint32_t k = 0; k < nargs; k++) {
                pp_cl_init(&exp_args[k]);
                pp_expand_chunks(ctx, &raw_chunks[k], cur_file, cur_line, &exp_args[k]);
            }
            const char *next_hide[32];
            uint32_t next_nhide = hide_intersect_add(next_hide, name_hide, name_nhide,
                                                     rparen_hide, rparen_nhide, m->name);
            PpChunkList sub_chunks;
            pp_cl_init(&sub_chunks);
            pp_subst_func_macro_chunks(ctx, m, raw_args, exp_args, nargs,
                                       next_hide, next_nhide, &sub_chunks);
            for (uint32_t k = 0; k < nargs; k++) {
                pp_cl_free(&raw_chunks[k]);
                free(raw_args[k]);
                pp_cl_free(&exp_args[k]);
            }
            if (!ps_push_chunks(&ps, &sub_chunks)) {
                for (uint32_t ci = 0; ci < sub_chunks.count; ci++) {
                    pp_cl_putn(out, sub_chunks.items[ci].text, sub_chunks.items[ci].len,
                               sub_chunks.items[ci].hide, sub_chunks.items[ci].nhide);
                }
            }
            pp_cl_free(&sub_chunks);
            free(name);
            continue;
        }
        pp_cl_putc(out, sbuf[i++], seg->hide, seg->nhide);
        seg->pos = i;
    }

    ps_destroy(&ps);
}

static char *pp_expand_text(PpCtx *ctx, const char *text,
                            const char *cur_file, uint32_t cur_line,
                            const char **hide, uint32_t nhide) {
    PpChunkList in_cl, out_cl;
    pp_cl_init(&in_cl);
    pp_cl_init(&out_cl);
    if (text && text[0] != '\0') {
        pp_cl_putn(&in_cl, text, strlen(text), hide, nhide);
    }
    pp_expand_chunks(ctx, &in_cl, cur_file, cur_line, &out_cl);
    char *res = pp_cl_flatten(&out_cl);
    pp_cl_free(&in_cl);
    pp_cl_free(&out_cl);
    return res;
}

/* ========================================================================= */
/* C #if / #elif Constant Expression Evaluator                               */
/* ========================================================================= */

typedef struct IfEval {
    const char *s;
    size_t pos;
    PpCtx *ctx;
    const char *cur_file;
    uint32_t cur_line;
    bool failed;
} IfEval;

typedef struct IfVal {
    uint64_t u;
    bool is_unsigned;
} IfVal;

static void ie_error(IfEval *e, const char *msg) {
    if (!e->failed) {
        fprintf(e->ctx->err, "%s:%u: preprocess error: %s\n",
                e->cur_file ? e->cur_file : "<input>", e->cur_line, msg);
        e->failed = true;
        e->ctx->failed = true;
    }
}

static void ie_skip(IfEval *e) {
    pp_skip_ws_and_comments(e->s, &e->pos);
}

static IfVal ie_parse_expr(IfEval *e);

static IfVal ie_parse_primary(IfEval *e) {
    ie_skip(e);
    if (e->s[e->pos] == '(') {
        e->pos++;
        IfVal v = ie_parse_expr(e);
        ie_skip(e);
        if (e->s[e->pos] == ')') {
            e->pos++;
        } else {
            ie_error(e, "missing ')' in #if expression");
        }
        return v;
    }
    if (e->s[e->pos] == '\'') {
        e->pos++;
        uint64_t v = 0;
        if (e->s[e->pos] == '\0' || e->s[e->pos] == '\'') {
            ie_error(e, "empty or unterminated character constant in #if expression");
            return (IfVal){ 0u, false };
        }
        if (e->s[e->pos] == '\\') {
            e->pos++;
            if (e->s[e->pos] == '\0') {
                ie_error(e, "unterminated escape in character constant in #if expression");
                return (IfVal){ 0u, false };
            }
            char c = e->s[e->pos++];
            if (c == 'n') v = (unsigned char)'\n';
            else if (c == 'r') v = (unsigned char)'\r';
            else if (c == 't') v = (unsigned char)'\t';
            else if (c == 'a') v = (unsigned char)'\a';
            else if (c == 'b') v = (unsigned char)'\b';
            else if (c == 'f') v = (unsigned char)'\f';
            else if (c == 'v') v = (unsigned char)'\v';
            else if (c == '\\') v = (unsigned char)'\\';
            else if (c == '\'') v = (unsigned char)'\'';
            else if (c == '"') v = (unsigned char)'"';
            else if (c == '?') v = (unsigned char)'?';
            else if (c == 'x') {
                if (!isxdigit((unsigned char)e->s[e->pos])) {
                    ie_error(e, "invalid hex escape in character constant in #if expression");
                    return (IfVal){ 0u, false };
                }
                v = 0;
                while (isxdigit((unsigned char)e->s[e->pos])) {
                    char hc = e->s[e->pos++];
                    uint64_t d = (hc >= '0' && hc <= '9') ? (uint64_t)(hc - '0')
                               : (hc >= 'a' && hc <= 'f') ? (uint64_t)(hc - 'a' + 10)
                                                          : (uint64_t)(hc - 'A' + 10);
                    v = (v << 4) | d;
                }
            } else if (c >= '0' && c <= '7') {
                v = (uint64_t)(c - '0');
                for (int od = 0; od < 2 && e->s[e->pos] >= '0' && e->s[e->pos] <= '7'; od++) {
                    v = (v << 3) | (uint64_t)(e->s[e->pos++] - '0');
                }
            } else {
                v = (unsigned char)c;
            }
        } else {
            v = (unsigned char)e->s[e->pos++];
        }
        if (e->s[e->pos] != '\'') {
            ie_error(e, "unterminated character constant in #if expression");
            return (IfVal){ 0u, false };
        }
        e->pos++;
        return (IfVal){ v, false };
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
    ie_error(e, "expected operand in #if expression");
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
        if (e->s[e->pos] == ':') {
            e->pos++;
        } else {
            ie_error(e, "missing ':' in ternary #if expression");
        }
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
                pp_skip_ws_and_comments(expr, &j);
                bool paren = false;
                if (expr[j] == '(') {
                    paren = true;
                    j++;
                    pp_skip_ws_and_comments(expr, &j);
                }
                size_t ns = j;
                if (is_id_start(expr[j])) {
                    while (is_id_char(expr[j])) j++;
                }
                if (j == ns) {
                    fprintf(ctx->err, "%s:%u: preprocess error: expected macro name after 'defined'\n",
                            cur_file ? cur_file : "<input>", cur_line);
                    ctx->failed = true;
                    ppbuf_free(&pre);
                    return false;
                }
                char *mname = pp_strndup(expr + ns, j - ns);
                bool is_def = pp_is_macro_defined(ctx, mname);
                free(mname);
                if (paren) {
                    pp_skip_ws_and_comments(expr, &j);
                    if (expr[j] != ')') {
                        fprintf(ctx->err, "%s:%u: preprocess error: missing ')' after 'defined(...'\n",
                                cur_file ? cur_file : "<input>", cur_line);
                        ctx->failed = true;
                        ppbuf_free(&pre);
                        return false;
                    }
                    j++;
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
    ev.ctx = ctx;
    ev.cur_file = cur_file;
    ev.cur_line = cur_line;
    ev.failed = false;
    IfVal val = ie_parse_expr(&ev);
    ie_skip(&ev);
    if (!ev.failed && ev.s[ev.pos] != '\0') {
        fprintf(ctx->err, "%s:%u: preprocess error: unexpected trailing token '%s' in #if expression\n",
                cur_file ? cur_file : "<input>", cur_line, ev.s + ev.pos);
        ctx->failed = true;
    }
    free(exp);
    return val.u != 0u;
}

static bool pp_ident_resolves_to_func_macro(const PpCtx *ctx, const char *name) {
    char cur_buf[128];
    const char *cur = name;
    for (int hop = 0; hop < 8; hop++) {
        int32_t mi = pp_find_macro(ctx, cur);
        if (mi < 0) return false;
        const MacroDef *m = &ctx->macros[mi];
        if (m->is_func) return true;
        size_t p = 0;
        pp_skip_ws_and_comments(m->body, &p);
        if (!is_id_start(m->body[p])) return false;
        size_t s = p;
        while (is_id_char(m->body[p])) p++;
        size_t idlen = p - s;
        pp_skip_ws_and_comments(m->body, &p);
        if (m->body[p] != '\0') return false;
        if (idlen >= sizeof(cur_buf)) return false;
        char next_buf[128];
        memcpy(next_buf, m->body + s, idlen);
        next_buf[idlen] = '\0';
        if (strcmp(next_buf, cur) == 0) return false;
        memcpy(cur_buf, next_buf, idlen + 1);
        cur = cur_buf;
    }
    return false;
}

/* Returns true if `s` contains an unclosed function-like macro call `MACRO(...` */
static bool pp_has_unclosed_macro_call(const PpCtx *ctx, const char *s, const char *next_src) {
    size_t i = 0;
    while (s[i] != '\0') {
        if (s[i] == '"' || s[i] == '\'') {
            char q = s[i++];
            while (s[i] != '\0' && s[i] != q) {
                if (s[i] == '\\' && s[i + 1] != '\0') i++;
                i++;
            }
            if (s[i] == q) i++;
            continue;
        }
        if (s[i] == '/' && s[i + 1] == '/') {
            while (s[i] != '\0' && s[i] != '\n') i++;
            continue;
        }
        if (s[i] == '/' && s[i + 1] == '*') {
            i += 2;
            while (s[i] != '\0' && !(s[i] == '*' && s[i + 1] == '/')) i++;
            if (s[i] == '*') i += 2;
            continue;
        }
        if (is_id_start(s[i])) {
            size_t st = i;
            while (is_id_char(s[i])) i++;
            size_t len = i - st;
            if (len < 128) {
                char nm[128];
                memcpy(nm, s + st, len);
                nm[len] = '\0';
                if (pp_ident_resolves_to_func_macro(ctx, nm)) {
                    size_t j = i;
                    pp_skip_ws_and_comments(s, &j);
                    if (s[j] == '(') {
                        int depth = 1;
                        j++;
                        while (s[j] != '\0' && depth > 0) {
                            if (s[j] == '"' || s[j] == '\'') {
                                char q = s[j++];
                                while (s[j] != '\0' && s[j] != q) {
                                    if (s[j] == '\\' && s[j + 1] != '\0') j++;
                                    j++;
                                }
                                if (s[j] == q) j++;
                                continue;
                            }
                            if (s[j] == '/' && s[j + 1] == '/') {
                                while (s[j] != '\0' && s[j] != '\n') j++;
                                continue;
                            }
                            if (s[j] == '/' && s[j + 1] == '*') {
                                j += 2;
                                while (s[j] != '\0' && !(s[j] == '*' && s[j + 1] == '/')) j++;
                                if (s[j] == '*') j += 2;
                                continue;
                            }
                            if (s[j] == '(') depth++;
                            else if (s[j] == ')') depth--;
                            j++;
                        }
                        if (depth > 0) return true;
                        continue;
                    } else if (s[j] == '\0' && next_src) {
                        size_t k = 0;
                        while (next_src[k] == ' ' || next_src[k] == '\t') k++;
                        if (next_src[k] == '(') return true;
                    }
                }
            }
            continue;
        }
        i++;
    }
    return false;
}

static void pp_read_logical_line(const char *src, size_t *pos, uint32_t *line,
                                 uint32_t *joined_lines, PpBuf *lbuf) {
    size_t i = *pos;
    while (src[i] != '\0') {
        if (src[i] == '\\' && src[i + 1] == '\r' && src[i + 2] == '\n') {
            i += 3; (*line)++; (*joined_lines)++; continue;
        }
        if (src[i] == '\\' && src[i + 1] == '\n') {
            i += 2; (*line)++; (*joined_lines)++; continue;
        }
        if (src[i] == '\r' && src[i + 1] == '\n') { i += 2; (*line)++; break; }
        if (src[i] == '\n') { i++; (*line)++; break; }
        ppbuf_putc(lbuf, src[i++]);
    }
    *pos = i;
}

static bool pp_update_block_comment_state(const char *ls, bool in_comment) {
    for (size_t k = 0; ls[k] != '\0'; k++) {
        if (in_comment) {
            if (ls[k] == '*' && ls[k + 1] == '/') { in_comment = false; k++; }
        } else if (ls[k] == '"' || ls[k] == '\'') {
            char q = ls[k++];
            while (ls[k] != '\0' && ls[k] != q) {
                if (ls[k] == '\\' && ls[k + 1] != '\0') k++;
                k++;
            }
            if (ls[k] == '\0') break;
        } else if (ls[k] == '/' && ls[k + 1] == '/') {
            while (ls[k] != '\0' && ls[k] != '\n') k++;
            if (ls[k] == '\0') break;
        } else if (ls[k] == '/' && ls[k + 1] == '*') {
            in_comment = true;
            k++;
        }
    }
    return in_comment;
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
        pp_read_logical_line(src, &i, &line, &joined_lines, &lbuf);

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
                pp_skip_ws_and_comments(ls, &p);
                size_t ns = p;
                while (is_id_char(ls[p])) p++;
                char *mname = pp_strndup(ls + ns, p - ns);
                bool cond = pp_is_macro_defined(ctx, mname);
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
            const char *expand_src = lbuf.data;
            size_t prefix_len = 0;
            bool still_in_comment_entire_line = false;
            if (in_block_comment) {
                const char *close = strstr(lbuf.data, "*/");
                if (!close) {
                    still_in_comment_entire_line = true;
                } else {
                    prefix_len = (size_t)((close + 2) - lbuf.data);
                    ppbuf_putn(out, lbuf.data, prefix_len);
                    in_block_comment = false;
                    expand_src = lbuf.data + prefix_len;
                }
            }
            if (still_in_comment_entire_line) {
                ppbuf_puts(out, lbuf.data);
                ppbuf_putc(out, '\n');
                for (uint32_t j = 0; j < joined_lines; j++) ppbuf_putc(out, '\n');
            } else {
                /* Join subsequent non-directive lines when a function-like macro invocation spans lines */
                in_block_comment = pp_update_block_comment_state(expand_src, false);
                while (src[i] != '\0' && pp_has_unclosed_macro_call(ctx, lbuf.data + prefix_len, src + i)) {
                    if (!in_block_comment) {
                        size_t pk = i;
                        while (src[pk] == ' ' || src[pk] == '\t') pk++;
                        if (src[pk] == '#') break;
                    }
                    ppbuf_putc(&lbuf, '\n');
                    size_t added_off = lbuf.len;
                    joined_lines++;
                    pp_read_logical_line(src, &i, &line, &joined_lines, &lbuf);
                    in_block_comment = pp_update_block_comment_state(lbuf.data + added_off, in_block_comment);
                }
                char *exp = pp_expand_text(ctx, lbuf.data + prefix_len, filename, line_start, NULL, 0);
                uint32_t exp_nls = 0;
                for (const char *ep = exp; *ep; ep++) {
                    if (*ep == '\n') exp_nls++;
                }
                ppbuf_puts(out, exp);
                free(exp);
                uint32_t want_nls = 1u + joined_lines;
                if (want_nls > exp_nls) {
                    for (uint32_t j = 0; j < want_nls - exp_nls; j++) ppbuf_putc(out, '\n');
                }
            }
        } else {
            in_block_comment = pp_update_block_comment_state(lbuf.data, in_block_comment);
            ppbuf_putc(out, '\n');
            for (uint32_t j = 0; j < joined_lines; j++) ppbuf_putc(out, '\n');
        }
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

        if (src[i] == '{') {
            if (active) ppbuf_putc(out, src[i]);
            i++;
            while (src[i] != '\0' && src[i] != '}') {
                if (src[i] == '\n') { line++; ppbuf_putc(out, '\n'); }
                else if (active) ppbuf_putc(out, src[i]);
                i++;
            }
            if (src[i] == '}') {
                if (active) ppbuf_putc(out, '}');
                i++;
            }
            continue;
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
