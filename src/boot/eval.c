/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "boot/boot.h"

#include <ctype.h>
#include <math.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Runtime Values & Containers
 * ========================================================================= */

BootVal boot_val_nil(void) {
    BootVal v;
    v.kind = BVAL_NIL;
    v.u.i  = 0;
    return v;
}

BootVal boot_val_bool(bool b) {
    BootVal v;
    v.kind = BVAL_BOOL;
    v.u.b  = b;
    return v;
}

BootVal boot_val_int(int64_t i) {
    BootVal v;
    v.kind = BVAL_INT;
    v.u.i  = i;
    return v;
}

BootVal boot_val_float(double f) {
    BootVal v;
    v.kind = BVAL_FLOAT;
    v.u.f  = f;
    return v;
}

BootVal boot_val_str(const char *s) {
    BootVal v;
    v.kind = BVAL_STR;
    v.u.s  = s ? s : "";
    return v;
}

BootList *boot_list_new(BootEvalCtx *ctx) {
    BootList *l = PIR_ARENA_NEW(&ctx->arena, BootList);
    l->items = NULL;
    l->len   = 0u;
    l->cap   = 0u;
    PIR_VEC_PUSH(&ctx->all_lists, l);
    return l;
}

void boot_list_push(BootList *l, BootVal v) {
    if (l->len == l->cap) {
        uint32_t ncap = (l->cap == 0u) ? 8u : l->cap * 2u;
        BootVal *ni = (BootVal *)realloc(l->items, (size_t)ncap * sizeof(BootVal));
        if (!ni) abort();
        l->items = ni;
        l->cap   = ncap;
    }
    l->items[l->len++] = v;
}

BootMap *boot_map_new(BootEvalCtx *ctx) {
    BootMap *m = PIR_ARENA_NEW(&ctx->arena, BootMap);
    m->entries = NULL;
    m->len     = 0u;
    m->cap     = 0u;
    PIR_VEC_PUSH(&ctx->all_maps, m);
    return m;
}

bool boot_map_get(const BootMap *m, const char *key, BootVal *out) {
    if (!m || !key) return false;
    for (uint32_t i = 0u; i < m->len; ++i) {
        if (strcmp(m->entries[i].key, key) == 0) {
            if (out) *out = m->entries[i].val;
            return true;
        }
    }
    return false;
}

void boot_map_set(BootMap *m, const char *key, BootVal val) {
    if (!m || !key) return;
    for (uint32_t i = 0u; i < m->len; ++i) {
        if (strcmp(m->entries[i].key, key) == 0) {
            m->entries[i].val = val;
            return;
        }
    }
    if (m->len == m->cap) {
        uint32_t ncap = (m->cap == 0u) ? 8u : m->cap * 2u;
        BootMapEntry *ne = (BootMapEntry *)realloc(m->entries, (size_t)ncap * sizeof(BootMapEntry));
        if (!ne) abort();
        m->entries = ne;
        m->cap     = ncap;
    }
    m->entries[m->len].key = key;
    m->entries[m->len].val = val;
    m->len++;
}

bool boot_map_del(BootMap *m, const char *key) {
    if (!m || !key) return false;
    for (uint32_t i = 0u; i < m->len; ++i) {
        if (strcmp(m->entries[i].key, key) == 0) {
            for (uint32_t j = i + 1u; j < m->len; ++j) {
                m->entries[j - 1u] = m->entries[j];
            }
            m->len--;
            return true;
        }
    }
    return false;
}

BootNode *boot_node_new(BootEvalCtx *ctx, const char *tag, uint32_t arg_count,
                        uint32_t file_id, uint32_t line, uint32_t col) {
    BootNode *n = PIR_ARENA_NEW(&ctx->arena, BootNode);
    n->tag       = tag;
    n->arg_count = arg_count;
    n->args      = (arg_count > 0u) ? PIR_ARENA_NEW_ARRAY(&ctx->arena, BootVal, arg_count) : NULL;
    n->file_id   = file_id;
    n->line      = line;
    n->col       = col;
    return n;
}

static bool val_truthy(BootVal v) {
    if (v.kind == BVAL_NIL) return false;
    if (v.kind == BVAL_BOOL) return v.u.b;
    return true;
}

static bool val_equal(BootVal a, BootVal b) {
    if (a.kind != b.kind) {
        if (a.kind == BVAL_INT && b.kind == BVAL_FLOAT) return (double)a.u.i == b.u.f;
        if (a.kind == BVAL_FLOAT && b.kind == BVAL_INT) return a.u.f == (double)b.u.i;
        return false;
    }
    switch (a.kind) {
    case BVAL_NIL:   return true;
    case BVAL_BOOL:  return a.u.b == b.u.b;
    case BVAL_INT:   return a.u.i == b.u.i;
    case BVAL_FLOAT: return a.u.f == b.u.f;
    case BVAL_STR:   return strcmp(a.u.s, b.u.s) == 0;
    case BVAL_LIST:
        if (a.u.list->len != b.u.list->len) return false;
        for (uint32_t i = 0u; i < a.u.list->len; ++i) {
            if (!val_equal(a.u.list->items[i], b.u.list->items[i])) return false;
        }
        return true;
    case BVAL_MAP:
        if (a.u.map->len != b.u.map->len) return false;
        for (uint32_t i = 0u; i < a.u.map->len; ++i) {
            BootVal bv;
            if (!boot_map_get(b.u.map, a.u.map->entries[i].key, &bv)) return false;
            if (!val_equal(a.u.map->entries[i].val, bv)) return false;
        }
        return true;
    case BVAL_NODE:
        if (strcmp(a.u.node->tag, b.u.node->tag) != 0) return false;
        if (a.u.node->arg_count != b.u.node->arg_count) return false;
        for (uint32_t i = 0u; i < a.u.node->arg_count; ++i) {
            if (!val_equal(a.u.node->args[i], b.u.node->args[i])) return false;
        }
        return true;
    }
    return false;
}

static const char *val_to_cstr(BootEvalCtx *ctx, BootVal v) {
    char buf[64];
    switch (v.kind) {
    case BVAL_NIL:   return "nil";
    case BVAL_BOOL:  return v.u.b ? "true" : "false";
    case BVAL_INT:
        snprintf(buf, sizeof(buf), "%lld", (long long)v.u.i);
        return pir_arena_strdup(&ctx->arena, buf);
    case BVAL_FLOAT:
        snprintf(buf, sizeof(buf), "%.17g", v.u.f);
        return pir_arena_strdup(&ctx->arena, buf);
    case BVAL_STR:
        return v.u.s;
    case BVAL_LIST:
        return "<list>";
    case BVAL_MAP:
        return "<map>";
    case BVAL_NODE:
        return v.u.node->tag;
    }
    return "";
}

void boot_dump_val(const BootVal *v, FILE *out, int indent) {
    switch (v->kind) {
    case BVAL_NIL:   fprintf(out, "nil"); break;
    case BVAL_BOOL:  fprintf(out, "%s", v->u.b ? "true" : "false"); break;
    case BVAL_INT:   fprintf(out, "%lld", (long long)v->u.i); break;
    case BVAL_FLOAT: fprintf(out, "%.17g", v->u.f); break;
    case BVAL_STR:   fprintf(out, "\"%s\"", v->u.s); break;
    case BVAL_LIST:
        fprintf(out, "[");
        for (uint32_t i = 0u; i < v->u.list->len; ++i) {
            if (i > 0u) fprintf(out, ", ");
            boot_dump_val(&v->u.list->items[i], out, indent);
        }
        fprintf(out, "]");
        break;
    case BVAL_MAP:
        fprintf(out, "{");
        for (uint32_t i = 0u; i < v->u.map->len; ++i) {
            if (i > 0u) fprintf(out, ", ");
            fprintf(out, "%s: ", v->u.map->entries[i].key);
            boot_dump_val(&v->u.map->entries[i].val, out, indent);
        }
        fprintf(out, "}");
        break;
    case BVAL_NODE:
        fprintf(out, "%s(", v->u.node->tag);
        for (uint32_t i = 0u; i < v->u.node->arg_count; ++i) {
            if (i > 0u) fprintf(out, ", ");
            boot_dump_val(&v->u.node->args[i], out, indent + 2);
        }
        fprintf(out, ")");
        break;
    }
}

/* =========================================================================
 * Context Lifecycle & Table Operations
 * ========================================================================= */

static void table_push_frame(BootEvalCtx *ctx, BootTableInst *ti) {
    if (ti->depth == ti->cap) {
        uint32_t ncap = (ti->cap == 0u) ? 8u : ti->cap * 2u;
        BootMap **nf = (BootMap **)realloc(ti->frames, (size_t)ncap * sizeof(BootMap *));
        if (!nf) abort();
        ti->frames = nf;
        ti->cap    = ncap;
    }
    ti->frames[ti->depth++] = boot_map_new(ctx);
}

static void table_pop_frame(BootTableInst *ti) {
    if (ti->depth > 1u) ti->depth--;
}

static BootTableInst *find_table(BootEvalCtx *ctx, const char *name) {
    for (uint32_t i = 0u; i < ctx->table_count; ++i) {
        if (strcmp(ctx->tables[i].name, name) == 0) return &ctx->tables[i];
    }
    return NULL;
}

static bool table_get(const BootTableInst *ti, const char *key, BootVal *out) {
    for (uint32_t i = ti->depth; i > 0u; --i) {
        if (boot_map_get(ti->frames[i - 1u], key, out)) return true;
    }
    return false;
}

static void table_set(BootEvalCtx *ctx, BootTableInst *ti, const char *key, BootVal val) {
    const char *k = pir_arena_strdup(&ctx->arena, key);
    boot_map_set(ti->frames[ti->depth - 1u], k, val);
}

void boot_eval_init(BootEvalCtx *ctx, BootSpec *spec) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->spec = spec;
    pir_arena_init(&ctx->arena, 65536u);
    pir_emit_init(&ctx->emitter, &ctx->arena);

    ctx->target_triple = "aarch64-apple-darwin";
    ctx->ptr_bytes     = 8u;
    ctx->big_endian    = false;
    ctx->next_file_id  = 1u;

    ctx->table_count = spec->tables.len;
    if (ctx->table_count > 0u) {
        ctx->tables = (BootTableInst *)calloc((size_t)ctx->table_count, sizeof(BootTableInst));
        if (!ctx->tables) abort();
        for (uint32_t i = 0u; i < ctx->table_count; ++i) {
            ctx->tables[i].name   = spec->tables.data[i].name;
            ctx->tables[i].scoped = spec->tables.data[i].scoped;
            table_push_frame(ctx, &ctx->tables[i]);
        }
    }
}

void boot_eval_destroy(BootEvalCtx *ctx) {
    for (uint32_t i = 0u; i < ctx->all_lists.len; ++i) {
        free(ctx->all_lists.data[i]->items);
    }
    PIR_VEC_FREE(&ctx->all_lists);

    for (uint32_t i = 0u; i < ctx->all_maps.len; ++i) {
        free(ctx->all_maps.data[i]->entries);
    }
    PIR_VEC_FREE(&ctx->all_maps);

    for (uint32_t i = 0u; i < ctx->table_count; ++i) {
        free(ctx->tables[i].frames);
    }
    free(ctx->tables);
    free(ctx->ctx_stack);
    PIR_VEC_FREE(&ctx->defines);
    PIR_VEC_FREE(&ctx->search_paths);
    PIR_VEC_FREE(&ctx->parsed_files);
    pir_emit_destroy(&ctx->emitter);
    pir_arena_destroy(&ctx->arena);
}

void boot_eval_add_define(BootEvalCtx *ctx, const char *name, const char *val) {
    BootDefine d;
    d.name = pir_arena_strdup(&ctx->arena, name);
    d.val  = val ? pir_arena_strdup(&ctx->arena, val) : NULL;
    PIR_VEC_PUSH(&ctx->defines, d);
}

void boot_eval_add_search_path(BootEvalCtx *ctx, const char *dir) {
    PIR_VEC_PUSH(&ctx->search_paths, pir_arena_strdup(&ctx->arena, dir));
}

void boot_eval_set_target(BootEvalCtx *ctx, const char *triple) {
    if (!triple || !triple[0]) return;
    ctx->target_triple = pir_arena_strdup(&ctx->arena, triple);
    if (strncmp(triple, "avr", 3) == 0 || strncmp(triple, "msp430", 6) == 0 ||
        strncmp(triple, "i8051", 5) == 0 || strncmp(triple, "pic", 3) == 0) {
        ctx->ptr_bytes = 2u;
    } else if (strncmp(triple, "i386", 4) == 0 || strncmp(triple, "arm-", 4) == 0 ||
               strncmp(triple, "armv", 4) == 0 || strncmp(triple, "thumb", 5) == 0 ||
               strncmp(triple, "riscv32", 7) == 0 || strncmp(triple, "powerpc-", 8) == 0 ||
               strncmp(triple, "m68k", 4) == 0 || strncmp(triple, "sparc-", 6) == 0 ||
               strncmp(triple, "mips-", 5) == 0 || strncmp(triple, "mipsel", 6) == 0 ||
               strncmp(triple, "xtensa", 6) == 0) {
        ctx->ptr_bytes = 4u;
    } else {
        ctx->ptr_bytes = 8u;
    }
    ctx->big_endian = (strncmp(triple, "s390x", 5) == 0 ||
                       strncmp(triple, "m68k", 4) == 0 ||
                       strncmp(triple, "sparc", 5) == 0 ||
                       strncmp(triple, "powerpc-", 8) == 0 ||
                       strncmp(triple, "powerpc64-", 10) == 0 ||
                       strncmp(triple, "mips-", 5) == 0 ||
                       strncmp(triple, "mips64-", 7) == 0);
}

/* =========================================================================
 * Lexical Environment & Control Flow Signals
 * ========================================================================= */

typedef struct EvalEnv EvalEnv;
struct EvalEnv {
    BootMap *vars;
    EvalEnv *parent;
};

typedef enum {
    FLOW_NONE = 0,
    FLOW_RETURN,
    FLOW_BREAK,
    FLOW_CONTINUE,
    FLOW_ERROR
} FlowKind;

typedef struct {
    BootEvalCtx *ctx;
    FlowKind     flow;
    BootVal      ret_val;
    uint32_t     cur_file_id;
    uint32_t     cur_line;
    uint32_t     cur_col;
    char        *err;
    size_t       err_cap;
} Runner;

static void run_err(Runner *r, uint32_t line, const char *msg) {
    if (r->flow == FLOW_ERROR) return;
    r->flow = FLOW_ERROR;
    snprintf(r->err, r->err_cap, "%s:%u: %s",
             r->ctx->spec->spec_path ? r->ctx->spec->spec_path : "<spec>",
             line, msg);
}

static bool env_get(EvalEnv *env, const char *name, BootVal *out) {
    for (EvalEnv *e = env; e != NULL; e = e->parent) {
        if (boot_map_get(e->vars, name, out)) return true;
    }
    return false;
}

static bool env_assign(EvalEnv *env, const char *name, BootVal val) {
    for (EvalEnv *e = env; e != NULL; e = e->parent) {
        if (boot_map_get(e->vars, name, NULL)) {
            boot_map_set(e->vars, name, val);
            return true;
        }
    }
    return false;
}

static BootVal eval_expr(Runner *r, const BootExpr *e, EvalEnv *env);
static BootVal eval_stmt(Runner *r, const BootStmt *s, EvalEnv *env);
static BootVal call_user_or_rule(Runner *r, const char *name, const BootVal *args,
                                 uint32_t arg_count, uint32_t line);

/* =========================================================================
 * Pattern Matching
 * ========================================================================= */

static bool match_pat(BootEvalCtx *ctx, const BootPat *pat, BootVal val, BootMap *binds) {
    switch (pat->kind) {
    case BPAT_WILD:
        return true;
    case BPAT_VAR:
        if (binds && pat->name) boot_map_set(binds, pat->name, val);
        return true;
    case BPAT_NIL:
        return val.kind == BVAL_NIL;
    case BPAT_BOOL:
        return val.kind == BVAL_BOOL && val.u.b == pat->bval;
    case BPAT_INT:
        return val.kind == BVAL_INT && val.u.i == pat->ival;
    case BPAT_STR:
        return val.kind == BVAL_STR && strcmp(val.u.s, pat->name) == 0;
    case BPAT_NODE:
        if (val.kind != BVAL_NODE) return false;
        if (strcmp(val.u.node->tag, pat->name) != 0) return false;
        if (val.u.node->arg_count != pat->sub_count) return false;
        for (uint32_t i = 0u; i < pat->sub_count; ++i) {
            if (!match_pat(ctx, pat->sub[i], val.u.node->args[i], binds)) return false;
        }
        return true;
    case BPAT_LIST: {
        if (val.kind != BVAL_LIST) return false;
        BootList *l = val.u.list;
        if (!pat->has_rest) {
            if (l->len != pat->sub_count) return false;
            for (uint32_t i = 0u; i < pat->sub_count; ++i) {
                if (!match_pat(ctx, pat->sub[i], l->items[i], binds)) return false;
            }
            return true;
        } else {
            uint32_t fixed = pat->sub_count - 1u;
            if (l->len < fixed) return false;
            for (uint32_t i = 0u; i < fixed; ++i) {
                if (!match_pat(ctx, pat->sub[i], l->items[i], binds)) return false;
            }
            BootList *rest = boot_list_new(ctx);
            for (uint32_t i = fixed; i < l->len; ++i) {
                boot_list_push(rest, l->items[i]);
            }
            BootVal rv;
            rv.kind   = BVAL_LIST;
            rv.u.list = rest;
            return match_pat(ctx, pat->sub[fixed], rv, binds);
        }
    }
    case BPAT_OR:
        for (uint32_t i = 0u; i < pat->sub_count; ++i) {
            BootMap *tmp = boot_map_new(ctx);
            if (match_pat(ctx, pat->sub[i], val, tmp)) {
                if (binds) {
                    for (uint32_t k = 0u; k < tmp->len; ++k) {
                        boot_map_set(binds, tmp->entries[k].key, tmp->entries[k].val);
                    }
                }
                return true;
            }
        }
        return false;
    }
    return false;
}

/* =========================================================================
 * String / Template Interpolation ($(expr))
 * ========================================================================= */

static const char *eval_interpolate(Runner *r, const char *tmpl, EvalEnv *env, uint32_t line) {
    if (!tmpl) return "";
    /* Fast path: no '$' in template */
    if (!strchr(tmpl, '$')) return tmpl;

    BootStrBuf sb;
    boot_sb_init(&sb);
    const char *p = tmpl;
    while (*p) {
        if (p[0] == '\\' && p[1] == '$') {
            boot_sb_append_c(&sb, '$');
            p += 2;
        } else if (p[0] == '$' && p[1] == '(') {
            p += 2;
            const char *start = p;
            int depth = 1;
            while (*p && depth > 0) {
                if (*p == '(') depth++;
                else if (*p == ')') {
                    depth--;
                    if (depth == 0) break;
                } else if (*p == '"') {
                    p++;
                    while (*p && *p != '"') {
                        if (*p == '\\' && p[1]) p += 2;
                        else p++;
                    }
                }
                if (*p) p++;
            }
            if (depth != 0) {
                boot_sb_free(&sb);
                run_err(r, line, "unterminated $(...) interpolation");
                return "";
            }
            char *expr_src = pir_arena_strndup(&r->ctx->arena, start, (size_t)(p - start));
            p++; /* consume ')' */
            char perr[256] = {0};
            BootExpr *e = boot_spec_parse_expr_str(&r->ctx->arena, expr_src, perr, sizeof(perr));
            if (!e) {
                boot_sb_free(&sb);
                run_err(r, line, perr[0] ? perr : "invalid expression in $(...)");
                return "";
            }
            BootVal v = eval_expr(r, e, env);
            if (r->flow == FLOW_ERROR) {
                boot_sb_free(&sb);
                return "";
            }
            boot_sb_append(&sb, val_to_cstr(r->ctx, v));
        } else {
            boot_sb_append_c(&sb, *p++);
        }
    }
    const char *res = pir_arena_strndup(&r->ctx->arena, sb.data ? sb.data : "", sb.len);
    boot_sb_free(&sb);
    return res;
}

/* =========================================================================
 * Built-in Standard Library Functions
 * ========================================================================= */

static bool is_pir_bare_ident(const char *s) {
    if (!s || !s[0]) return false;
    unsigned char c0 = (unsigned char)s[0];
    if (!(isalpha(c0) || c0 == '_')) return false;
    for (const char *p = s + 1; *p; ++p) {
        unsigned char c = (unsigned char)*p;
        if (!(isalnum(c) || c == '_')) return false;
    }
    return true;
}

static char *read_entire_file(const char *path) {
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

static int hex_digit(char c) {
    if (c >= '0' && c <= '9') return c - '0';
    if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
    if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
    return -1;
}

static void append_utf8(BootStrBuf *sb, uint32_t cp) {
    if (cp < 0x80u) {
        boot_sb_append_c(sb, (char)cp);
    } else if (cp < 0x800u) {
        boot_sb_append_c(sb, (char)(0xC0u | (cp >> 6)));
        boot_sb_append_c(sb, (char)(0x80u | (cp & 0x3Fu)));
    } else if (cp < 0x10000u) {
        boot_sb_append_c(sb, (char)(0xE0u | (cp >> 12)));
        boot_sb_append_c(sb, (char)(0x80u | ((cp >> 6) & 0x3Fu)));
        boot_sb_append_c(sb, (char)(0x80u | (cp & 0x3Fu)));
    } else if (cp <= 0x10FFFFu) {
        boot_sb_append_c(sb, (char)(0xF0u | (cp >> 18)));
        boot_sb_append_c(sb, (char)(0x80u | ((cp >> 12) & 0x3Fu)));
        boot_sb_append_c(sb, (char)(0x80u | ((cp >> 6) & 0x3Fu)));
        boot_sb_append_c(sb, (char)(0x80u | (cp & 0x3Fu)));
    }
}

static const char *unescape_source_str(PirArena *arena, const char *raw, size_t *out_len) {
    BootStrBuf sb;
    boot_sb_init(&sb);
    size_t n = strlen(raw);
    size_t i = 0u;
    size_t end = n;
    if (n >= 2u && ((raw[0] == '"' && raw[n - 1u] == '"') ||
                    (raw[0] == '\'' && raw[n - 1u] == '\''))) {
        i   = 1u;
        end = n - 1u;
    }
    while (i < end) {
        if (raw[i] == '\\' && i + 1u < end) {
            i++;
            switch (raw[i]) {
            case 'n':  boot_sb_append_c(&sb, '\n'); i++; break;
            case 'r':  boot_sb_append_c(&sb, '\r'); i++; break;
            case 't':  boot_sb_append_c(&sb, '\t'); i++; break;
            case '0':  boot_sb_append_c(&sb, '\0'); i++; break;
            case 'a':  boot_sb_append_c(&sb, '\a'); i++; break;
            case 'b':  boot_sb_append_c(&sb, '\b'); i++; break;
            case 'f':  boot_sb_append_c(&sb, '\f'); i++; break;
            case 'v':  boot_sb_append_c(&sb, '\v'); i++; break;
            case '\\': boot_sb_append_c(&sb, '\\'); i++; break;
            case '"':  boot_sb_append_c(&sb, '"');  i++; break;
            case '\'': boot_sb_append_c(&sb, '\''); i++; break;
            case 'x': {
                i++;
                int h1 = (i < end) ? hex_digit(raw[i]) : -1;
                int h2 = (i + 1u < end) ? hex_digit(raw[i + 1u]) : -1;
                if (h1 >= 0 && h2 >= 0) {
                    boot_sb_append_c(&sb, (char)((h1 << 4) | h2));
                    i += 2u;
                }
                break;
            }
            case 'u':
            case 'U': {
                size_t digits = (raw[i] == 'u') ? 4u : 8u;
                i++;
                uint32_t cp = 0u;
                for (size_t k = 0u; k < digits && i < end; ++k, ++i) {
                    int h = hex_digit(raw[i]);
                    if (h < 0) break;
                    cp = (cp << 4) | (uint32_t)h;
                }
                append_utf8(&sb, cp);
                break;
            }
            default:
                boot_sb_append_c(&sb, raw[i++]);
                break;
            }
        } else {
            boot_sb_append_c(&sb, raw[i++]);
        }
    }
    if (out_len) *out_len = sb.len;
    const char *res = pir_arena_strndup(arena, sb.data ? sb.data : "", sb.len);
    boot_sb_free(&sb);
    return res;
}

static bool try_builtin(Runner *r, const char *name, const BootVal *args,
                        uint32_t argc, uint32_t line, BootVal *out) {
    BootEvalCtx *ctx = r->ctx;

    /* PIR emitter helpers */
    if (strcmp(name, "fresh") == 0) {
        const char *pfx = (argc >= 1u && args[0].kind == BVAL_STR) ? args[0].u.s : "%t";
        *out = boot_val_str(pir_emit_fresh(&ctx->emitter, pfx));
        return true;
    }
    if (strcmp(name, "alloca_entry") == 0) {
        const char *ty = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "i64";
        int64_t al     = (argc >= 2u && args[1].kind == BVAL_INT) ? args[1].u.i : 0;
        *out = boot_val_str(pir_emit_alloca_entry(&ctx->emitter, ty, al));
        return true;
    }
    if (strcmp(name, "alloca_bytes") == 0) {
        int64_t nb = (argc >= 1u && args[0].kind == BVAL_INT) ? args[0].u.i : 0;
        int64_t al = (argc >= 2u && args[1].kind == BVAL_INT) ? args[1].u.i : 1;
        *out = boot_val_str(pir_emit_alloca_bytes(&ctx->emitter, nb, al));
        return true;
    }
    if (strcmp(name, "label") == 0) {
        if (argc >= 1u) pir_emit_label(&ctx->emitter, val_to_cstr(ctx, args[0]));
        *out = boot_val_nil();
        return true;
    }
    if (strcmp(name, "fallthrough") == 0) {
        if (argc >= 1u) pir_emit_fallthrough(&ctx->emitter, val_to_cstr(ctx, args[0]));
        *out = boot_val_nil();
        return true;
    }
    if (strcmp(name, "is_terminated") == 0) {
        *out = boot_val_bool(ctx->emitter.terminated);
        return true;
    }
    if (strcmp(name, "intern_str") == 0 || strcmp(name, "intern_cstr") == 0) {
        bool nul = (strcmp(name, "intern_cstr") == 0);
        const char *s = (argc >= 1u && args[0].kind == BVAL_STR) ? args[0].u.s : "";
        size_t slen = (argc >= 2u && args[1].kind == BVAL_INT) ? (size_t)args[1].u.i : strlen(s);
        *out = boot_val_str(pir_emit_intern_str(&ctx->emitter, s, slen, nul));
        return true;
    }
    if (strcmp(name, "intern_raw_str") == 0) {
        /* Takes a raw quoted source string literal, unescapes it (preserving embedded \0),
         * interns it, and returns { sym: "@.str_N", len: N } */
        const char *raw = (argc >= 1u && args[0].kind == BVAL_STR) ? args[0].u.s : "\"\"";
        size_t ulen = 0u;
        const char *bytes = unescape_source_str(&ctx->arena, raw, &ulen);
        const char *sym   = pir_emit_intern_str(&ctx->emitter, bytes, ulen, false);
        BootMap *m = boot_map_new(ctx);
        boot_map_set(m, "sym", boot_val_str(sym));
        boot_map_set(m, "len", boot_val_int((int64_t)ulen));
        BootVal mv; mv.kind = BVAL_MAP; mv.u.map = m;
        *out = mv;
        return true;
    }
    if (strcmp(name, "pir_sym") == 0) {
        const char *s = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "anon";
        if (s[0] == '@') { *out = boot_val_str(s); return true; }
        BootStrBuf sb;
        boot_sb_init(&sb);
        boot_sb_append_c(&sb, '@');
        if (is_pir_bare_ident(s)) {
            boot_sb_append(&sb, s);
        } else {
            boot_sb_append_c(&sb, '"');
            boot_sb_append(&sb, s);
            boot_sb_append_c(&sb, '"');
        }
        *out = boot_val_str(pir_arena_strndup(&ctx->arena, sb.data, sb.len));
        boot_sb_free(&sb);
        return true;
    }
    if (strcmp(name, "pir_escape") == 0) {
        const char *s = (argc >= 1u && args[0].kind == BVAL_STR) ? args[0].u.s : "";
        size_t slen = strlen(s);
        BootStrBuf sb;
        boot_sb_init(&sb);
        for (size_t i = 0u; i < slen; ++i) {
            unsigned char c = (unsigned char)s[i];
            if (c == '\\')      boot_sb_append(&sb, "\\\\");
            else if (c == '"')  boot_sb_append(&sb, "\\\"");
            else if (c == '\n') boot_sb_append(&sb, "\\n");
            else if (c == '\r') boot_sb_append(&sb, "\\r");
            else if (c == '\t') boot_sb_append(&sb, "\\t");
            else if (c >= 0x20u && c < 0x7fu) boot_sb_append_c(&sb, (char)c);
            else {
                char hexbuf[8];
                snprintf(hexbuf, sizeof(hexbuf), "\\x%02x", (unsigned)c);
                boot_sb_append(&sb, hexbuf);
            }
        }
        *out = boot_val_str(pir_arena_strndup(&ctx->arena, sb.data ? sb.data : "", sb.len));
        boot_sb_free(&sb);
        return true;
    }

    /* Type predicates */
    if (strcmp(name, "is_nil") == 0)   { *out = boot_val_bool(argc >= 1u && args[0].kind == BVAL_NIL); return true; }
    if (strcmp(name, "is_bool") == 0)  { *out = boot_val_bool(argc >= 1u && args[0].kind == BVAL_BOOL); return true; }
    if (strcmp(name, "is_int") == 0)   { *out = boot_val_bool(argc >= 1u && args[0].kind == BVAL_INT); return true; }
    if (strcmp(name, "is_float") == 0) { *out = boot_val_bool(argc >= 1u && args[0].kind == BVAL_FLOAT); return true; }
    if (strcmp(name, "is_str") == 0)   { *out = boot_val_bool(argc >= 1u && args[0].kind == BVAL_STR); return true; }
    if (strcmp(name, "is_list") == 0)  { *out = boot_val_bool(argc >= 1u && args[0].kind == BVAL_LIST); return true; }
    if (strcmp(name, "is_map") == 0)   { *out = boot_val_bool(argc >= 1u && args[0].kind == BVAL_MAP); return true; }
    if (strcmp(name, "is_node") == 0)  { *out = boot_val_bool(argc >= 1u && args[0].kind == BVAL_NODE); return true; }

    /* Node inspection */
    if (strcmp(name, "node_tag") == 0) {
        *out = (argc >= 1u && args[0].kind == BVAL_NODE) ? boot_val_str(args[0].u.node->tag) : boot_val_nil();
        return true;
    }
    if (strcmp(name, "node_line") == 0) {
        *out = boot_val_int((argc >= 1u && args[0].kind == BVAL_NODE) ? (int64_t)args[0].u.node->line : 0);
        return true;
    }
    if (strcmp(name, "node_col") == 0) {
        *out = boot_val_int((argc >= 1u && args[0].kind == BVAL_NODE) ? (int64_t)args[0].u.node->col : 0);
        return true;
    }
    if (strcmp(name, "node_args") == 0) {
        BootList *l = boot_list_new(ctx);
        if (argc >= 1u && args[0].kind == BVAL_NODE) {
            for (uint32_t i = 0u; i < args[0].u.node->arg_count; ++i) {
                boot_list_push(l, args[0].u.node->args[i]);
            }
        }
        BootVal lv; lv.kind = BVAL_LIST; lv.u.list = l;
        *out = lv;
        return true;
    }

    /* Conversions & literals */
    if (strcmp(name, "to_str") == 0) {
        *out = boot_val_str(argc >= 1u ? val_to_cstr(ctx, args[0]) : "");
        return true;
    }
    if (strcmp(name, "parse_int") == 0) {
        if (argc < 1u) { *out = boot_val_int(0); return true; }
        if (args[0].kind == BVAL_INT) { *out = args[0]; return true; }
        const char *s = val_to_cstr(ctx, args[0]);
        int base = (argc >= 2u && args[1].kind == BVAL_INT) ? (int)args[1].u.i : 0;
        /* Strip underscores and handle 0b prefix */
        BootStrBuf sb;
        boot_sb_init(&sb);
        for (const char *p = s; *p; ++p) {
            if (*p != '_') boot_sb_append_c(&sb, *p);
        }
        const char *clean = sb.data ? sb.data : "";
        int64_t val = 0;
        if (base == 0 && clean[0] == '0' && (clean[1] == 'b' || clean[1] == 'B')) {
            val = (int64_t)strtoull(clean + 2, NULL, 2);
        } else if (base == 0 && clean[0] == '0' && (clean[1] == 'o' || clean[1] == 'O')) {
            val = (int64_t)strtoull(clean + 2, NULL, 8);
        } else if (clean[0] == '-') {
            val = strtoll(clean, NULL, base);
        } else {
            val = (int64_t)strtoull(clean, NULL, base);
        }
        boot_sb_free(&sb);
        *out = boot_val_int(val);
        return true;
    }
    if (strcmp(name, "parse_float") == 0) {
        if (argc < 1u) { *out = boot_val_float(0.0); return true; }
        if (args[0].kind == BVAL_FLOAT) { *out = args[0]; return true; }
        if (args[0].kind == BVAL_INT)   { *out = boot_val_float((double)args[0].u.i); return true; }
        *out = boot_val_float(strtod(val_to_cstr(ctx, args[0]), NULL));
        return true;
    }
    if (strcmp(name, "fmt_f32_hex") == 0) {
        double d = (argc >= 1u && args[0].kind == BVAL_FLOAT) ? args[0].u.f :
                   (argc >= 1u && args[0].kind == BVAL_INT)   ? (double)args[0].u.i :
                   (argc >= 1u && args[0].kind == BVAL_STR)   ? strtod(args[0].u.s, NULL) : 0.0;
        float f = (float)d;
        uint32_t bits = 0u;
        memcpy(&bits, &f, sizeof(bits));
        char buf[32];
        snprintf(buf, sizeof(buf), "f32:0x%08x", bits);
        *out = boot_val_str(pir_arena_strdup(&ctx->arena, buf));
        return true;
    }
    if (strcmp(name, "fmt_f64_hex") == 0) {
        double d = (argc >= 1u && args[0].kind == BVAL_FLOAT) ? args[0].u.f :
                   (argc >= 1u && args[0].kind == BVAL_INT)   ? (double)args[0].u.i :
                   (argc >= 1u && args[0].kind == BVAL_STR)   ? strtod(args[0].u.s, NULL) : 0.0;
        uint64_t bits = 0u;
        memcpy(&bits, &d, sizeof(bits));
        char buf[32];
        snprintf(buf, sizeof(buf), "f64:0x%016llx", (unsigned long long)bits);
        *out = boot_val_str(pir_arena_strdup(&ctx->arena, buf));
        return true;
    }
    if (strcmp(name, "unescape") == 0) {
        const char *raw = (argc >= 1u && args[0].kind == BVAL_STR) ? args[0].u.s : "";
        size_t ulen = 0u;
        *out = boot_val_str(unescape_source_str(&ctx->arena, raw, &ulen));
        return true;
    }
    if (strcmp(name, "decode_rune") == 0) {
        const char *raw = (argc >= 1u && args[0].kind == BVAL_STR) ? args[0].u.s : "''";
        size_t ulen = 0u;
        const char *bytes = unescape_source_str(&ctx->arena, raw, &ulen);
        uint32_t cp = 0u;
        if (ulen >= 1u) {
            unsigned char b0 = (unsigned char)bytes[0];
            if (b0 < 0x80u) {
                cp = b0;
            } else if ((b0 & 0xE0u) == 0xC0u && ulen >= 2u) {
                cp = ((uint32_t)(b0 & 0x1Fu) << 6) | (uint32_t)((unsigned char)bytes[1] & 0x3Fu);
            } else if ((b0 & 0xF0u) == 0xE0u && ulen >= 3u) {
                cp = ((uint32_t)(b0 & 0x0Fu) << 12) |
                     ((uint32_t)((unsigned char)bytes[1] & 0x3Fu) << 6) |
                     (uint32_t)((unsigned char)bytes[2] & 0x3Fu);
            } else if ((b0 & 0xF8u) == 0xF0u && ulen >= 4u) {
                cp = ((uint32_t)(b0 & 0x07u) << 18) |
                     ((uint32_t)((unsigned char)bytes[1] & 0x3Fu) << 12) |
                     ((uint32_t)((unsigned char)bytes[2] & 0x3Fu) << 6) |
                     (uint32_t)((unsigned char)bytes[3] & 0x3Fu);
            }
        }
        *out = boot_val_int((int64_t)cp);
        return true;
    }
    if (strcmp(name, "ord") == 0) {
        const char *s = (argc >= 1u && args[0].kind == BVAL_STR) ? args[0].u.s : "";
        *out = boot_val_int(s[0] ? (int64_t)(unsigned char)s[0] : 0);
        return true;
    }
    if (strcmp(name, "chr") == 0) {
        char buf[2] = { (char)(argc >= 1u && args[0].kind == BVAL_INT ? args[0].u.i : 0), '\0' };
        *out = boot_val_str(pir_arena_strndup(&ctx->arena, buf, 1u));
        return true;
    }
    if (strcmp(name, "hex") == 0) {
        int64_t v = (argc >= 1u && args[0].kind == BVAL_INT) ? args[0].u.i : 0;
        char buf[32];
        snprintf(buf, sizeof(buf), "0x%llx", (unsigned long long)v);
        *out = boot_val_str(pir_arena_strdup(&ctx->arena, buf));
        return true;
    }

    /* Length & Strings */
    if (strcmp(name, "len") == 0) {
        if (argc < 1u) { *out = boot_val_int(0); return true; }
        if (args[0].kind == BVAL_STR)  { *out = boot_val_int((int64_t)strlen(args[0].u.s)); return true; }
        if (args[0].kind == BVAL_LIST) { *out = boot_val_int((int64_t)args[0].u.list->len); return true; }
        if (args[0].kind == BVAL_MAP)  { *out = boot_val_int((int64_t)args[0].u.map->len); return true; }
        if (args[0].kind == BVAL_NODE) { *out = boot_val_int((int64_t)args[0].u.node->arg_count); return true; }
        *out = boot_val_int(0);
        return true;
    }
    if (strcmp(name, "substr") == 0) {
        const char *s = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "";
        size_t slen = strlen(s);
        int64_t start = (argc >= 2u && args[1].kind == BVAL_INT) ? args[1].u.i : 0;
        if (start < 0) start = (int64_t)slen + start;
        if (start < 0) start = 0;
        if ((size_t)start > slen) start = (int64_t)slen;
        size_t count = slen - (size_t)start;
        if (argc >= 3u && args[2].kind == BVAL_INT) {
            int64_t req = args[2].u.i;
            if (req < 0) count = 0u;
            else if ((size_t)req < count) count = (size_t)req;
        }
        *out = boot_val_str(pir_arena_strndup(&ctx->arena, s + start, count));
        return true;
    }
    if (strcmp(name, "index_of") == 0) {
        const char *s = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "";
        const char *n = (argc >= 2u) ? val_to_cstr(ctx, args[1]) : "";
        const char *f = strstr(s, n);
        *out = boot_val_int(f ? (int64_t)(f - s) : -1);
        return true;
    }
    if (strcmp(name, "starts_with") == 0) {
        const char *s = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "";
        const char *p = (argc >= 2u) ? val_to_cstr(ctx, args[1]) : "";
        *out = boot_val_bool(strncmp(s, p, strlen(p)) == 0);
        return true;
    }
    if (strcmp(name, "ends_with") == 0) {
        const char *s = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "";
        const char *suf = (argc >= 2u) ? val_to_cstr(ctx, args[1]) : "";
        size_t sl = strlen(s), sufl = strlen(suf);
        *out = boot_val_bool(sl >= sufl && memcmp(s + sl - sufl, suf, sufl) == 0);
        return true;
    }
    if (strcmp(name, "lower") == 0 || strcmp(name, "upper") == 0) {
        bool to_lo = (strcmp(name, "lower") == 0);
        const char *s = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "";
        size_t n = strlen(s);
        char *d = pir_arena_strndup(&ctx->arena, s, n);
        for (size_t i = 0u; i < n; ++i) {
            d[i] = (char)(to_lo ? tolower((unsigned char)d[i]) : toupper((unsigned char)d[i]));
        }
        *out = boot_val_str(d);
        return true;
    }
    if (strcmp(name, "join") == 0) {
        BootStrBuf sb;
        boot_sb_init(&sb);
        const char *sep = (argc >= 2u) ? val_to_cstr(ctx, args[1]) : "";
        if (argc >= 1u && args[0].kind == BVAL_LIST) {
            for (uint32_t i = 0u; i < args[0].u.list->len; ++i) {
                if (i > 0u) boot_sb_append(&sb, sep);
                boot_sb_append(&sb, val_to_cstr(ctx, args[0].u.list->items[i]));
            }
        }
        *out = boot_val_str(pir_arena_strndup(&ctx->arena, sb.data ? sb.data : "", sb.len));
        boot_sb_free(&sb);
        return true;
    }
    if (strcmp(name, "split") == 0) {
        BootList *l = boot_list_new(ctx);
        const char *s   = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "";
        const char *sep = (argc >= 2u) ? val_to_cstr(ctx, args[1]) : "";
        size_t seplen = strlen(sep);
        if (seplen == 0u) {
            boot_list_push(l, boot_val_str(s));
        } else {
            const char *p = s;
            for (;;) {
                const char *f = strstr(p, sep);
                if (!f) {
                    boot_list_push(l, boot_val_str(pir_arena_strdup(&ctx->arena, p)));
                    break;
                }
                boot_list_push(l, boot_val_str(pir_arena_strndup(&ctx->arena, p, (size_t)(f - p))));
                p = f + seplen;
            }
        }
        BootVal lv; lv.kind = BVAL_LIST; lv.u.list = l;
        *out = lv;
        return true;
    }
    if (strcmp(name, "replace") == 0) {
        const char *s   = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "";
        const char *old = (argc >= 2u) ? val_to_cstr(ctx, args[1]) : "";
        const char *rep = (argc >= 3u) ? val_to_cstr(ctx, args[2]) : "";
        size_t olen = strlen(old);
        if (olen == 0u) { *out = boot_val_str(s); return true; }
        BootStrBuf sb;
        boot_sb_init(&sb);
        const char *p = s;
        for (;;) {
            const char *f = strstr(p, old);
            if (!f) { boot_sb_append(&sb, p); break; }
            boot_sb_append_n(&sb, p, (size_t)(f - p));
            boot_sb_append(&sb, rep);
            p = f + olen;
        }
        *out = boot_val_str(pir_arena_strndup(&ctx->arena, sb.data ? sb.data : "", sb.len));
        boot_sb_free(&sb);
        return true;
    }

    /* Collections */
    if (strcmp(name, "push") == 0) {
        if (argc >= 2u && args[0].kind == BVAL_LIST) {
            boot_list_push(args[0].u.list, args[1]);
        }
        *out = (argc >= 1u) ? args[0] : boot_val_nil();
        return true;
    }
    if (strcmp(name, "pop") == 0) {
        if (argc >= 1u && args[0].kind == BVAL_LIST && args[0].u.list->len > 0u) {
            *out = args[0].u.list->items[--args[0].u.list->len];
        } else {
            *out = boot_val_nil();
        }
        return true;
    }
    if (strcmp(name, "has") == 0) {
        if (argc >= 2u && args[0].kind == BVAL_MAP) {
            *out = boot_val_bool(boot_map_get(args[0].u.map, val_to_cstr(ctx, args[1]), NULL));
        } else {
            *out = boot_val_bool(false);
        }
        return true;
    }
    if (strcmp(name, "keys") == 0) {
        BootList *l = boot_list_new(ctx);
        if (argc >= 1u && args[0].kind == BVAL_MAP) {
            for (uint32_t i = 0u; i < args[0].u.map->len; ++i) {
                boot_list_push(l, boot_val_str(args[0].u.map->entries[i].key));
            }
        }
        BootVal lv; lv.kind = BVAL_LIST; lv.u.list = l;
        *out = lv;
        return true;
    }
    if (strcmp(name, "del") == 0) {
        if (argc >= 2u && args[0].kind == BVAL_MAP) {
            boot_map_del(args[0].u.map, val_to_cstr(ctx, args[1]));
        }
        *out = boot_val_nil();
        return true;
    }
    if (strcmp(name, "concat") == 0) {
        BootList *l = boot_list_new(ctx);
        for (uint32_t a = 0u; a < argc; ++a) {
            if (args[a].kind == BVAL_LIST) {
                for (uint32_t i = 0u; i < args[a].u.list->len; ++i) {
                    boot_list_push(l, args[a].u.list->items[i]);
                }
            }
        }
        BootVal lv; lv.kind = BVAL_LIST; lv.u.list = l;
        *out = lv;
        return true;
    }
    if (strcmp(name, "reverse") == 0) {
        BootList *l = boot_list_new(ctx);
        if (argc >= 1u && args[0].kind == BVAL_LIST) {
            for (uint32_t i = args[0].u.list->len; i > 0u; --i) {
                boot_list_push(l, args[0].u.list->items[i - 1u]);
            }
        }
        BootVal lv; lv.kind = BVAL_LIST; lv.u.list = l;
        *out = lv;
        return true;
    }
    if (strcmp(name, "slice") == 0) {
        BootList *l = boot_list_new(ctx);
        if (argc >= 1u && args[0].kind == BVAL_LIST) {
            BootList *src = args[0].u.list;
            int64_t s = (argc >= 2u && args[1].kind == BVAL_INT) ? args[1].u.i : 0;
            int64_t e = (argc >= 3u && args[2].kind == BVAL_INT) ? args[2].u.i : (int64_t)src->len;
            if (s < 0) s = 0;
            if (e > (int64_t)src->len) e = (int64_t)src->len;
            for (int64_t i = s; i < e; ++i) boot_list_push(l, src->items[i]);
        }
        BootVal lv; lv.kind = BVAL_LIST; lv.u.list = l;
        *out = lv;
        return true;
    }
    if (strcmp(name, "copy_map") == 0) {
        BootMap *m = boot_map_new(ctx);
        if (argc >= 1u && args[0].kind == BVAL_MAP) {
            for (uint32_t i = 0u; i < args[0].u.map->len; ++i) {
                boot_map_set(m, args[0].u.map->entries[i].key, args[0].u.map->entries[i].val);
            }
        }
        BootVal mv; mv.kind = BVAL_MAP; mv.u.map = m;
        *out = mv;
        return true;
    }

    /* Bitwise & alignment */
    if (strcmp(name, "bit_and") == 0) { *out = boot_val_int((argc >= 2u) ? (args[0].u.i & args[1].u.i) : 0); return true; }
    if (strcmp(name, "bit_or") == 0)  { *out = boot_val_int((argc >= 2u) ? (args[0].u.i | args[1].u.i) : 0); return true; }
    if (strcmp(name, "bit_xor") == 0) { *out = boot_val_int((argc >= 2u) ? (args[0].u.i ^ args[1].u.i) : 0); return true; }
    if (strcmp(name, "bit_shl") == 0) {
        uint64_t a = (argc >= 1u) ? (uint64_t)args[0].u.i : 0u;
        uint64_t b = (argc >= 2u) ? ((uint64_t)args[1].u.i & 63u) : 0u;
        *out = boot_val_int((int64_t)(a << b));
        return true;
    }
    if (strcmp(name, "bit_shr") == 0) {
        uint64_t a = (argc >= 1u) ? (uint64_t)args[0].u.i : 0u;
        uint64_t b = (argc >= 2u) ? ((uint64_t)args[1].u.i & 63u) : 0u;
        *out = boot_val_int((int64_t)(a >> b));
        return true;
    }
    if (strcmp(name, "bit_not") == 0) { *out = boot_val_int((argc >= 1u) ? ~args[0].u.i : 0); return true; }
    if (strcmp(name, "align_up") == 0) {
        int64_t v = (argc >= 1u && args[0].kind == BVAL_INT) ? args[0].u.i : 0;
        int64_t a = (argc >= 2u && args[1].kind == BVAL_INT && args[1].u.i > 0) ? args[1].u.i : 1;
        int64_t rem = v % a;
        *out = boot_val_int(rem == 0 ? v : (v + (a - rem)));
        return true;
    }

    /* Target, defines, and multi-file parsing */
    if (strcmp(name, "target_triple") == 0)        { *out = boot_val_str(ctx->target_triple); return true; }
    if (strcmp(name, "target_ptr_bytes") == 0)     { *out = boot_val_int((int64_t)ctx->ptr_bytes); return true; }
    if (strcmp(name, "target_is_big_endian") == 0) { *out = boot_val_bool(ctx->big_endian); return true; }
    if (strcmp(name, "source_file") == 0)          { *out = boot_val_str(ctx->source_file ? ctx->source_file : ""); return true; }
    if (strcmp(name, "defined") == 0) {
        const char *k = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "";
        bool found = false;
        for (uint32_t i = 0u; i < ctx->defines.len; ++i) {
            if (strcmp(ctx->defines.data[i].name, k) == 0) { found = true; break; }
        }
        *out = boot_val_bool(found);
        return true;
    }
    if (strcmp(name, "define_val") == 0) {
        const char *k = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "";
        for (uint32_t i = 0u; i < ctx->defines.len; ++i) {
            if (strcmp(ctx->defines.data[i].name, k) == 0) {
                *out = ctx->defines.data[i].val ? boot_val_str(ctx->defines.data[i].val) : boot_val_str("1");
                return true;
            }
        }
        *out = boot_val_nil();
        return true;
    }
    if (strcmp(name, "search_paths") == 0) {
        BootList *l = boot_list_new(ctx);
        for (uint32_t i = 0u; i < ctx->search_paths.len; ++i) {
            boot_list_push(l, boot_val_str(ctx->search_paths.data[i]));
        }
        BootVal lv; lv.kind = BVAL_LIST; lv.u.list = l;
        *out = lv;
        return true;
    }
    if (strcmp(name, "file_exists") == 0) {
        const char *p = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "";
        FILE *f = fopen(p, "rb");
        if (f) { fclose(f); *out = boot_val_bool(true); }
        else   { *out = boot_val_bool(false); }
        return true;
    }
    if (strcmp(name, "dir_of") == 0) {
        const char *p = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "";
        const char *sl = strrchr(p, '/');
        *out = boot_val_str(sl ? pir_arena_strndup(&ctx->arena, p, (size_t)(sl - p)) : ".");
        return true;
    }
    if (strcmp(name, "join_path") == 0) {
        const char *a = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "";
        const char *b = (argc >= 2u) ? val_to_cstr(ctx, args[1]) : "";
        if (!a[0]) { *out = boot_val_str(b); return true; }
        BootStrBuf sb;
        boot_sb_init(&sb);
        boot_sb_append(&sb, a);
        if (a[strlen(a) - 1u] != '/') boot_sb_append_c(&sb, '/');
        boot_sb_append(&sb, b);
        *out = boot_val_str(pir_arena_strndup(&ctx->arena, sb.data, sb.len));
        boot_sb_free(&sb);
        return true;
    }
    if (strcmp(name, "parse_file") == 0) {
        const char *path = (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "";
        const char *rule = (argc >= 2u && args[1].kind == BVAL_STR) ? args[1].u.s : NULL;
        char *fsrc = read_entire_file(path);
        if (!fsrc) {
            char msg[256];
            snprintf(msg, sizeof(msg), "parse_file: cannot open '%s'", path);
            run_err(r, line, msg);
            *out = boot_val_nil();
            return true;
        }
        uint32_t fid = ctx->next_file_id++;
        SrcTokenStream ts;
        char lerr[512] = {0};
        if (!boot_lex_source(ctx->spec, ctx->defines.data, ctx->defines.len,
                             path, fid, fsrc, &ctx->arena, &ts, lerr, sizeof(lerr))) {
            free(fsrc);
            run_err(r, line, lerr);
            *out = boot_val_nil();
            return true;
        }
        BootVal ast = boot_val_nil();
        bool ok = boot_parse_tokens(ctx, &ts, rule, &ast, lerr, sizeof(lerr));
        boot_token_stream_free(&ts);
        free(fsrc);
        if (!ok) {
            run_err(r, line, lerr);
            *out = boot_val_nil();
            return true;
        }
        *out = ast;
        return true;
    }
    if (strcmp(name, "error") == 0) {
        run_err(r, line, (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "spec error");
        *out = boot_val_nil();
        return true;
    }
    if (strcmp(name, "warn") == 0 || strcmp(name, "eprint") == 0) {
        fprintf(stderr, "pirboot: %s\n", (argc >= 1u) ? val_to_cstr(ctx, args[0]) : "");
        *out = boot_val_nil();
        return true;
    }
    return false;
}

/* =========================================================================
 * User Function & Pattern-Matched Rule Dispatch
 * ========================================================================= */

static BootVal call_user_or_rule(Runner *r, const char *name, const BootVal *args,
                                 uint32_t arg_count, uint32_t line) {
    BootVal bres = boot_val_nil();
    if (try_builtin(r, name, args, arg_count, line, &bres)) {
        return bres;
    }

    const BootSpec *spec = r->ctx->spec;

    /* 1. Try user `func` */
    for (uint32_t i = 0u; i < spec->funcs.len; ++i) {
        const BootFuncDecl *fd = &spec->funcs.data[i];
        if (strcmp(fd->name, name) == 0) {
            EvalEnv fenv;
            fenv.vars   = boot_map_new(r->ctx);
            fenv.parent = NULL;
            for (uint32_t p = 0u; p < fd->param_count; ++p) {
                BootVal av = (p < arg_count) ? args[p] : boot_val_nil();
                boot_map_set(fenv.vars, fd->params[p], av);
            }
            BootVal res = eval_expr(r, fd->body, &fenv);
            if (r->flow == FLOW_RETURN) {
                res     = r->ret_val;
                r->flow = FLOW_NONE;
            }
            return res;
        }
    }

    /* 2. Try pattern-matched `rule <name>` clauses in declaration order */
    bool found_mode = false;
    for (uint32_t i = 0u; i < spec->rules.len; ++i) {
        const BootRuleClause *rc = &spec->rules.data[i];
        if (strcmp(rc->mode, name) != 0) continue;
        found_mode = true;
        if (rc->pat_count != arg_count) continue;

        BootMap *binds = boot_map_new(r->ctx);
        bool matched = true;
        for (uint32_t p = 0u; p < rc->pat_count; ++p) {
            if (!match_pat(r->ctx, rc->pats[p], args[p], binds)) {
                matched = false;
                break;
            }
        }
        if (!matched) continue;

        EvalEnv renv;
        renv.vars   = binds;
        renv.parent = NULL;
        if (rc->guard) {
            BootVal gv = eval_expr(r, rc->guard, &renv);
            if (r->flow == FLOW_ERROR) return boot_val_nil();
            if (!val_truthy(gv)) continue;
        }
        BootVal res = eval_expr(r, rc->body, &renv);
        if (r->flow == FLOW_RETURN) {
            res     = r->ret_val;
            r->flow = FLOW_NONE;
        }
        return res;
    }

    char msg[256];
    if (found_mode) {
        snprintf(msg, sizeof(msg), "no matching rule clause for %s(%s)",
                 name, arg_count > 0u ? val_to_cstr(r->ctx, args[0]) : "");
    } else {
        snprintf(msg, sizeof(msg), "undefined function or rule '%s'", name);
    }
    run_err(r, line, msg);
    return boot_val_nil();
}

/* =========================================================================
 * Expression & Statement Evaluation
 * ========================================================================= */

static BootVal materialize_table_map(BootEvalCtx *ctx, const BootTableInst *ti) {
    if (!ti->scoped || ti->depth == 1u) {
        BootVal v;
        v.kind  = BVAL_MAP;
        v.u.map = ti->frames[0];
        return v;
    }
    BootMap *merged = boot_map_new(ctx);
    for (uint32_t d = 0u; d < ti->depth; ++d) {
        BootMap *f = ti->frames[d];
        for (uint32_t i = 0u; i < f->len; ++i) {
            boot_map_set(merged, f->entries[i].key, f->entries[i].val);
        }
    }
    BootVal v;
    v.kind  = BVAL_MAP;
    v.u.map = merged;
    return v;
}

static BootVal materialize_ctx_map(BootEvalCtx *ctx) {
    BootMap *merged = boot_map_new(ctx);
    for (uint32_t d = 0u; d < ctx->ctx_depth; ++d) {
        BootMap *f = ctx->ctx_stack[d];
        for (uint32_t i = 0u; i < f->len; ++i) {
            boot_map_set(merged, f->entries[i].key, f->entries[i].val);
        }
    }
    BootVal v;
    v.kind  = BVAL_MAP;
    v.u.map = merged;
    return v;
}

static BootVal eval_expr(Runner *r, const BootExpr *e, EvalEnv *env) {
    if (!e || r->flow != FLOW_NONE) return boot_val_nil();
    BootEvalCtx *ctx = r->ctx;

    switch (e->kind) {
    case BEXPR_NIL:   return boot_val_nil();
    case BEXPR_BOOL:  return boot_val_bool(e->u.b);
    case BEXPR_INT:   return boot_val_int(e->u.i);
    case BEXPR_FLOAT: return boot_val_float(e->u.f);
    case BEXPR_STR:   return boot_val_str(eval_interpolate(r, e->u.s, env, e->line));
    case BEXPR_VAR: {
        BootVal v;
        if (env_get(env, e->u.s, &v)) return v;
        if (strcmp(e->u.s, "ctx") == 0) return materialize_ctx_map(ctx);
        BootTableInst *ti = find_table(ctx, e->u.s);
        if (ti) return materialize_table_map(ctx, ti);
        char msg[128];
        snprintf(msg, sizeof(msg), "undefined variable '%s'", e->u.s);
        run_err(r, e->line, msg);
        return boot_val_nil();
    }
    case BEXPR_LIST: {
        BootList *l = boot_list_new(ctx);
        for (uint32_t i = 0u; i < e->u.list.count; ++i) {
            BootVal it = eval_expr(r, e->u.list.items[i], env);
            if (r->flow != FLOW_NONE) return boot_val_nil();
            boot_list_push(l, it);
        }
        BootVal v; v.kind = BVAL_LIST; v.u.list = l;
        return v;
    }
    case BEXPR_MAP: {
        BootMap *m = boot_map_new(ctx);
        for (uint32_t i = 0u; i < e->u.map.count; ++i) {
            BootVal it = eval_expr(r, e->u.map.items[i].val, env);
            if (r->flow != FLOW_NONE) return boot_val_nil();
            boot_map_set(m, e->u.map.items[i].key, it);
        }
        BootVal v; v.kind = BVAL_MAP; v.u.map = m;
        return v;
    }
    case BEXPR_NODE: {
        BootNode *n = boot_node_new(ctx, e->u.call.name, e->u.call.arg_count,
                                    r->cur_file_id, r->cur_line, r->cur_col);
        for (uint32_t i = 0u; i < e->u.call.arg_count; ++i) {
            n->args[i] = eval_expr(r, e->u.call.args[i], env);
            if (r->flow != FLOW_NONE) return boot_val_nil();
        }
        BootVal v; v.kind = BVAL_NODE; v.u.node = n;
        return v;
    }
    case BEXPR_CALL: {
        uint32_t n = e->u.call.arg_count;
        BootVal  stack_args[16];
        BootVal *args = (n <= 16u) ? stack_args : (BootVal *)malloc((size_t)n * sizeof(BootVal));
        for (uint32_t i = 0u; i < n; ++i) {
            args[i] = eval_expr(r, e->u.call.args[i], env);
            if (r->flow != FLOW_NONE) {
                if (n > 16u) free(args);
                return boot_val_nil();
            }
        }
        BootVal res = call_user_or_rule(r, e->u.call.name, args, n, e->line);
        if (n > 16u) free(args);
        return res;
    }
    case BEXPR_INDEX: {
        /* Fast path for direct table lookup `tbl[key]` */
        if (e->u.access.base->kind == BEXPR_VAR) {
            BootTableInst *ti = find_table(ctx, e->u.access.base->u.s);
            if (ti && !env_get(env, e->u.access.base->u.s, NULL)) {
                BootVal idx = eval_expr(r, e->u.access.idx, env);
                if (r->flow != FLOW_NONE) return boot_val_nil();
                BootVal res = boot_val_nil();
                if (table_get(ti, val_to_cstr(ctx, idx), &res)) return res;
                return boot_val_nil();
            }
        }
        BootVal base = eval_expr(r, e->u.access.base, env);
        BootVal idx  = eval_expr(r, e->u.access.idx, env);
        if (r->flow != FLOW_NONE) return boot_val_nil();
        if (base.kind == BVAL_LIST && idx.kind == BVAL_INT) {
            int64_t ii = idx.u.i;
            if (ii < 0) ii += (int64_t)base.u.list->len;
            if (ii >= 0 && (uint32_t)ii < base.u.list->len) {
                return base.u.list->items[ii];
            }
            return boot_val_nil();
        }
        if (base.kind == BVAL_MAP) {
            BootVal res = boot_val_nil();
            if (boot_map_get(base.u.map, val_to_cstr(ctx, idx), &res)) return res;
            return boot_val_nil();
        }
        if (base.kind == BVAL_STR && idx.kind == BVAL_INT) {
            size_t slen = strlen(base.u.s);
            int64_t ii = idx.u.i;
            if (ii >= 0 && (size_t)ii < slen) {
                return boot_val_str(pir_arena_strndup(&ctx->arena, base.u.s + ii, 1u));
            }
            return boot_val_str("");
        }
        return boot_val_nil();
    }
    case BEXPR_FIELD: {
        if (e->u.access.base->kind == BEXPR_VAR && strcmp(e->u.access.base->u.s, "ctx") == 0) {
            for (uint32_t d = ctx->ctx_depth; d > 0u; --d) {
                BootVal res = boot_val_nil();
                if (boot_map_get(ctx->ctx_stack[d - 1u], e->u.access.field, &res)) return res;
            }
            return boot_val_nil();
        }
        BootVal base = eval_expr(r, e->u.access.base, env);
        if (r->flow != FLOW_NONE) return boot_val_nil();
        if (base.kind == BVAL_MAP) {
            BootVal res = boot_val_nil();
            if (boot_map_get(base.u.map, e->u.access.field, &res)) return res;
            return boot_val_nil();
        }
        return boot_val_nil();
    }
    case BEXPR_UNOP: {
        BootVal v = eval_expr(r, e->u.op.lhs, env);
        if (r->flow != FLOW_NONE) return boot_val_nil();
        if (strcmp(e->u.op.op, "!") == 0) return boot_val_bool(!val_truthy(v));
        if (strcmp(e->u.op.op, "-") == 0) {
            if (v.kind == BVAL_INT)   return boot_val_int(-v.u.i);
            if (v.kind == BVAL_FLOAT) return boot_val_float(-v.u.f);
        }
        return boot_val_nil();
    }
    case BEXPR_BINOP: {
        if (strcmp(e->u.op.op, "&&") == 0) {
            BootVal lv = eval_expr(r, e->u.op.lhs, env);
            if (r->flow != FLOW_NONE || !val_truthy(lv)) return boot_val_bool(false);
            BootVal rv = eval_expr(r, e->u.op.rhs, env);
            return boot_val_bool(val_truthy(rv));
        }
        if (strcmp(e->u.op.op, "||") == 0) {
            BootVal lv = eval_expr(r, e->u.op.lhs, env);
            if (r->flow != FLOW_NONE) return boot_val_bool(false);
            if (val_truthy(lv)) return boot_val_bool(true);
            BootVal rv = eval_expr(r, e->u.op.rhs, env);
            return boot_val_bool(val_truthy(rv));
        }
        BootVal lv = eval_expr(r, e->u.op.lhs, env);
        BootVal rv = eval_expr(r, e->u.op.rhs, env);
        if (r->flow != FLOW_NONE) return boot_val_nil();

        const char *op = e->u.op.op;
        if (strcmp(op, "==") == 0) return boot_val_bool(val_equal(lv, rv));
        if (strcmp(op, "!=") == 0) return boot_val_bool(!val_equal(lv, rv));

        if (strcmp(op, "+") == 0) {
            if (lv.kind == BVAL_STR || rv.kind == BVAL_STR) {
                const char *sa = val_to_cstr(ctx, lv);
                const char *sb = val_to_cstr(ctx, rv);
                BootStrBuf buf;
                boot_sb_init(&buf);
                boot_sb_append(&buf, sa);
                boot_sb_append(&buf, sb);
                const char *res = pir_arena_strndup(&ctx->arena, buf.data ? buf.data : "", buf.len);
                boot_sb_free(&buf);
                return boot_val_str(res);
            }
            if (lv.kind == BVAL_INT && rv.kind == BVAL_INT) {
                return boot_val_int((int64_t)((uint64_t)lv.u.i + (uint64_t)rv.u.i));
            }
            if (lv.kind == BVAL_FLOAT || rv.kind == BVAL_FLOAT) {
                double a = (lv.kind == BVAL_FLOAT) ? lv.u.f : (double)lv.u.i;
                double b = (rv.kind == BVAL_FLOAT) ? rv.u.f : (double)rv.u.i;
                return boot_val_float(a + b);
            }
            return boot_val_nil();
        }
        if (lv.kind == BVAL_INT && rv.kind == BVAL_INT) {
            int64_t a = lv.u.i, b = rv.u.i;
            if (strcmp(op, "-") == 0)  return boot_val_int((int64_t)((uint64_t)a - (uint64_t)b));
            if (strcmp(op, "*") == 0)  return boot_val_int((int64_t)((uint64_t)a * (uint64_t)b));
            if (strcmp(op, "/") == 0)  return boot_val_int(b != 0 ? a / b : 0);
            if (strcmp(op, "%") == 0)  return boot_val_int(b != 0 ? a % b : 0);
            if (strcmp(op, "<") == 0)  return boot_val_bool(a < b);
            if (strcmp(op, "<=") == 0) return boot_val_bool(a <= b);
            if (strcmp(op, ">") == 0)  return boot_val_bool(a > b);
            if (strcmp(op, ">=") == 0) return boot_val_bool(a >= b);
        }
        if (lv.kind == BVAL_FLOAT || rv.kind == BVAL_FLOAT) {
            double a = (lv.kind == BVAL_FLOAT) ? lv.u.f : (double)lv.u.i;
            double b = (rv.kind == BVAL_FLOAT) ? rv.u.f : (double)rv.u.i;
            if (strcmp(op, "-") == 0)  return boot_val_float(a - b);
            if (strcmp(op, "*") == 0)  return boot_val_float(a * b);
            if (strcmp(op, "/") == 0)  return boot_val_float(a / b);
            if (strcmp(op, "<") == 0)  return boot_val_bool(a < b);
            if (strcmp(op, "<=") == 0) return boot_val_bool(a <= b);
            if (strcmp(op, ">") == 0)  return boot_val_bool(a > b);
            if (strcmp(op, ">=") == 0) return boot_val_bool(a >= b);
        }
        if (lv.kind == BVAL_STR && rv.kind == BVAL_STR) {
            int c = strcmp(lv.u.s, rv.u.s);
            if (strcmp(op, "<") == 0)  return boot_val_bool(c < 0);
            if (strcmp(op, "<=") == 0) return boot_val_bool(c <= 0);
            if (strcmp(op, ">") == 0)  return boot_val_bool(c > 0);
            if (strcmp(op, ">=") == 0) return boot_val_bool(c >= 0);
        }
        return boot_val_nil();
    }
    case BEXPR_TERNARY: {
        BootVal c = eval_expr(r, e->u.op.lhs, env);
        if (r->flow != FLOW_NONE) return boot_val_nil();
        return eval_expr(r, val_truthy(c) ? e->u.op.rhs : e->u.op.third, env);
    }
    case BEXPR_IF: {
        BootVal c = eval_expr(r, e->u.op.lhs, env);
        if (r->flow != FLOW_NONE) return boot_val_nil();
        if (val_truthy(c)) return eval_expr(r, e->u.op.rhs, env);
        if (e->u.op.third) return eval_expr(r, e->u.op.third, env);
        return boot_val_nil();
    }
    case BEXPR_MATCH: {
        BootVal sv = eval_expr(r, e->u.match.scrut, env);
        if (r->flow != FLOW_NONE) return boot_val_nil();
        for (uint32_t i = 0u; i < e->u.match.arm_count; ++i) {
            const BootMatchArm *arm = &e->u.match.arms[i];
            BootMap *binds = boot_map_new(ctx);
            if (!match_pat(ctx, arm->pat, sv, binds)) continue;
            EvalEnv menv;
            menv.vars   = binds;
            menv.parent = env;
            if (arm->guard) {
                BootVal gv = eval_expr(r, arm->guard, &menv);
                if (r->flow != FLOW_NONE) return boot_val_nil();
                if (!val_truthy(gv)) continue;
            }
            return eval_expr(r, arm->body, &menv);
        }
        return boot_val_nil();
    }
    case BEXPR_BLOCK: {
        EvalEnv benv;
        benv.vars   = boot_map_new(ctx);
        benv.parent = env;
        BootVal last = boot_val_nil();
        for (uint32_t i = 0u; i < e->u.block.stmt_count; ++i) {
            last = eval_stmt(r, e->u.block.stmts[i], &benv);
            if (r->flow != FLOW_NONE) return boot_val_nil();
        }
        return last;
    }
    }
    return boot_val_nil();
}

static BootVal eval_stmt(Runner *r, const BootStmt *s, EvalEnv *env) {
    if (!s || r->flow != FLOW_NONE) return boot_val_nil();
    BootEvalCtx *ctx = r->ctx;

    switch (s->kind) {
    case BSTMT_EXPR:
        return eval_expr(r, s->u.expr, env);
    case BSTMT_LET: {
        BootVal v = eval_expr(r, s->u.let_s.init, env);
        if (r->flow != FLOW_NONE) return boot_val_nil();
        if (!match_pat(ctx, s->u.let_s.pat, v, env->vars)) {
            run_err(r, s->line, "pattern match failed in let binding");
        }
        return boot_val_nil();
    }
    case BSTMT_ASSIGN: {
        BootVal v = eval_expr(r, s->u.assign.val, env);
        if (r->flow != FLOW_NONE) return boot_val_nil();
        const BootExpr *tgt = s->u.assign.target;
        if (tgt->kind == BEXPR_VAR) {
            if (!env_assign(env, tgt->u.s, v)) {
                boot_map_set(env->vars, tgt->u.s, v);
            }
            return boot_val_nil();
        }
        if (tgt->kind == BEXPR_INDEX) {
            if (tgt->u.access.base->kind == BEXPR_VAR) {
                BootTableInst *ti = find_table(ctx, tgt->u.access.base->u.s);
                if (ti && !env_get(env, tgt->u.access.base->u.s, NULL)) {
                    BootVal idx = eval_expr(r, tgt->u.access.idx, env);
                    if (r->flow != FLOW_NONE) return boot_val_nil();
                    table_set(ctx, ti, val_to_cstr(ctx, idx), v);
                    return boot_val_nil();
                }
            }
            BootVal base = eval_expr(r, tgt->u.access.base, env);
            BootVal idx  = eval_expr(r, tgt->u.access.idx, env);
            if (r->flow != FLOW_NONE) return boot_val_nil();
            if (base.kind == BVAL_MAP) {
                boot_map_set(base.u.map, pir_arena_strdup(&ctx->arena, val_to_cstr(ctx, idx)), v);
            } else if (base.kind == BVAL_LIST && idx.kind == BVAL_INT) {
                int64_t ii = idx.u.i;
                if (ii >= 0 && (uint32_t)ii < base.u.list->len) {
                    base.u.list->items[ii] = v;
                }
            }
            return boot_val_nil();
        }
        if (tgt->kind == BEXPR_FIELD) {
            BootVal base = eval_expr(r, tgt->u.access.base, env);
            if (r->flow != FLOW_NONE) return boot_val_nil();
            if (base.kind == BVAL_MAP) {
                boot_map_set(base.u.map, tgt->u.access.field, v);
            }
            return boot_val_nil();
        }
        run_err(r, s->line, "invalid assignment target");
        return boot_val_nil();
    }
    case BSTMT_IF: {
        BootVal c = eval_expr(r, s->u.if_s.cond, env);
        if (r->flow != FLOW_NONE) return boot_val_nil();
        if (val_truthy(c)) return eval_expr(r, s->u.if_s.then_b, env);
        if (s->u.if_s.else_b) return eval_expr(r, s->u.if_s.else_b, env);
        return boot_val_nil();
    }
    case BSTMT_WHILE: {
        for (;;) {
            BootVal c = eval_expr(r, s->u.while_s.cond, env);
            if (r->flow != FLOW_NONE || !val_truthy(c)) break;
            eval_expr(r, s->u.while_s.body, env);
            if (r->flow == FLOW_BREAK) { r->flow = FLOW_NONE; break; }
            if (r->flow == FLOW_CONTINUE) { r->flow = FLOW_NONE; continue; }
            if (r->flow != FLOW_NONE) break;
        }
        return boot_val_nil();
    }
    case BSTMT_FOR: {
        BootVal it = eval_expr(r, s->u.for_s.iter, env);
        if (r->flow != FLOW_NONE || it.kind != BVAL_LIST) return boot_val_nil();
        for (uint32_t i = 0u; i < it.u.list->len; ++i) {
            EvalEnv fenv;
            fenv.vars   = boot_map_new(ctx);
            fenv.parent = env;
            if (!match_pat(ctx, s->u.for_s.pat, it.u.list->items[i], fenv.vars)) continue;
            eval_expr(r, s->u.for_s.body, &fenv);
            if (r->flow == FLOW_BREAK) { r->flow = FLOW_NONE; break; }
            if (r->flow == FLOW_CONTINUE) { r->flow = FLOW_NONE; continue; }
            if (r->flow != FLOW_NONE) break;
        }
        return boot_val_nil();
    }
    case BSTMT_RETURN: {
        BootVal rv = s->u.expr ? eval_expr(r, s->u.expr, env) : boot_val_nil();
        if (r->flow == FLOW_NONE) {
            r->ret_val = rv;
            r->flow    = FLOW_RETURN;
        }
        return boot_val_nil();
    }
    case BSTMT_BREAK:
        r->flow = FLOW_BREAK;
        return boot_val_nil();
    case BSTMT_CONTINUE:
        r->flow = FLOW_CONTINUE;
        return boot_val_nil();
    case BSTMT_SCOPE: {
        for (uint32_t i = 0u; i < ctx->table_count; ++i) {
            if (ctx->tables[i].scoped) table_push_frame(ctx, &ctx->tables[i]);
        }
        BootVal res = eval_expr(r, s->u.expr, env);
        for (uint32_t i = 0u; i < ctx->table_count; ++i) {
            if (ctx->tables[i].scoped) table_pop_frame(&ctx->tables[i]);
        }
        return res;
    }
    case BSTMT_WITH_CTX: {
        BootMap *frame = boot_map_new(ctx);
        for (uint32_t i = 0u; i < s->u.with_ctx.count; ++i) {
            BootVal v = eval_expr(r, s->u.with_ctx.items[i].val, env);
            if (r->flow != FLOW_NONE) return boot_val_nil();
            boot_map_set(frame, s->u.with_ctx.items[i].key, v);
        }
        if (ctx->ctx_depth == ctx->ctx_cap) {
            uint32_t ncap = (ctx->ctx_cap == 0u) ? 8u : ctx->ctx_cap * 2u;
            BootMap **ns = (BootMap **)realloc(ctx->ctx_stack, (size_t)ncap * sizeof(BootMap *));
            if (!ns) abort();
            ctx->ctx_stack = ns;
            ctx->ctx_cap   = ncap;
        }
        ctx->ctx_stack[ctx->ctx_depth++] = frame;
        BootVal res = eval_expr(r, s->u.with_ctx.body, env);
        ctx->ctx_depth--;
        return res;
    }
    case BSTMT_PIR: {
        const char *txt = eval_interpolate(r, s->u.pir_s.tmpl, env, s->line);
        if (r->flow == FLOW_NONE) pir_emit_inst_text(&ctx->emitter, txt);
        return boot_val_nil();
    }
    case BSTMT_PIR_MODULE: {
        const char *txt = eval_interpolate(r, s->u.pir_s.tmpl, env, s->line);
        if (r->flow == FLOW_NONE) pir_emit_module_text(&ctx->emitter, txt);
        return boot_val_nil();
    }
    case BSTMT_PIR_DECL_ONCE: {
        BootVal kv = eval_expr(r, s->u.pir_s.key, env);
        if (r->flow != FLOW_NONE) return boot_val_nil();
        const char *key = val_to_cstr(ctx, kv);
        if (!pir_symset_contains(&ctx->emitter.decl_once, key)) {
            const char *txt = eval_interpolate(r, s->u.pir_s.tmpl, env, s->line);
            if (r->flow == FLOW_NONE) pir_emit_decl_once(&ctx->emitter, key, txt);
        }
        return boot_val_nil();
    }
    case BSTMT_PIR_FUNC: {
        BootVal hv = eval_expr(r, s->u.pir_s.key, env);
        if (r->flow != FLOW_NONE) return boot_val_nil();
        pir_emit_func_begin(&ctx->emitter, val_to_cstr(ctx, hv));
        eval_expr(r, s->u.pir_s.body, env);
        pir_emit_func_end(&ctx->emitter);
        return boot_val_nil();
    }
    case BSTMT_BLOCK_LBL: {
        BootVal lv = eval_expr(r, s->u.pir_s.key, env);
        if (r->flow != FLOW_NONE) return boot_val_nil();
        pir_emit_label(&ctx->emitter, val_to_cstr(ctx, lv));
        return eval_expr(r, s->u.pir_s.body, env);
    }
    }
    return boot_val_nil();
}

/* =========================================================================
 * AST Rewriter & Pipeline Entry Points
 * ========================================================================= */

static BootVal rewrite_val(Runner *r, BootVal v) {
    if (r->flow != FLOW_NONE) return v;
    if (v.kind == BVAL_LIST) {
        BootList *nl = boot_list_new(r->ctx);
        for (uint32_t i = 0u; i < v.u.list->len; ++i) {
            boot_list_push(nl, rewrite_val(r, v.u.list->items[i]));
        }
        BootVal out; out.kind = BVAL_LIST; out.u.list = nl;
        return out;
    }
    if (v.kind == BVAL_NODE) {
        BootNode *old = v.u.node;
        BootNode *nn  = boot_node_new(r->ctx, old->tag, old->arg_count,
                                      old->file_id, old->line, old->col);
        for (uint32_t i = 0u; i < old->arg_count; ++i) {
            nn->args[i] = rewrite_val(r, old->args[i]);
        }
        BootVal cur; cur.kind = BVAL_NODE; cur.u.node = nn;

        for (int iter = 0; iter < 16; ++iter) {
            bool changed = false;
            for (uint32_t i = 0u; i < r->ctx->spec->rewrites.len; ++i) {
                const BootRewriteRule *rw = &r->ctx->spec->rewrites.data[i];
                BootMap *binds = boot_map_new(r->ctx);
                if (!match_pat(r->ctx, rw->pat, cur, binds)) continue;
                EvalEnv renv;
                renv.vars   = binds;
                renv.parent = NULL;
                if (rw->guard) {
                    BootVal gv = eval_expr(r, rw->guard, &renv);
                    if (r->flow != FLOW_NONE) return cur;
                    if (!val_truthy(gv)) continue;
                }
                r->cur_file_id = old->file_id;
                r->cur_line    = old->line;
                r->cur_col     = old->col;
                cur = eval_expr(r, rw->replacement, &renv);
                if (r->flow != FLOW_NONE) return cur;
                changed = true;
                break;
            }
            if (!changed) break;
        }
        return cur;
    }
    return v;
}

bool boot_eval_action(BootEvalCtx *ctx, const BootExpr *expr,
                      const BootMap *bindings,
                      uint32_t file_id, uint32_t line, uint32_t col,
                      BootVal *out, char *err, size_t err_cap) {
    Runner r;
    memset(&r, 0, sizeof(r));
    r.ctx         = ctx;
    r.cur_file_id = file_id;
    r.cur_line    = line;
    r.cur_col     = col;
    r.err         = err;
    r.err_cap     = err_cap;

    EvalEnv env;
    env.vars   = (BootMap *)(uintptr_t)bindings; /* read-only in action unless mutated locally */
    if (!env.vars) env.vars = boot_map_new(ctx);
    env.parent = NULL;

    BootVal res = eval_expr(&r, expr, &env);
    if (r.flow == FLOW_ERROR) return false;
    *out = res;
    return true;
}

bool boot_run_pipeline(BootEvalCtx *ctx, BootVal root_ast, char *err, size_t err_cap) {
    Runner r;
    memset(&r, 0, sizeof(r));
    r.ctx     = ctx;
    r.err     = err;
    r.err_cap = err_cap;

    BootVal ast = root_ast;
    if (ctx->spec->rewrites.len > 0u) {
        ast = rewrite_val(&r, ast);
        if (r.flow == FLOW_ERROR) return false;
    }

    for (uint32_t i = 0u; i < ctx->spec->pipeline.len; ++i) {
        const char *pass_name = ctx->spec->pipeline.data[i];
        (void)call_user_or_rule(&r, pass_name, &ast, 1u, 0u);
        if (r.flow == FLOW_ERROR) return false;
    }
    return true;
}
