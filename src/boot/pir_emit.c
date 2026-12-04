/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "boot/boot.h"

#include <ctype.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * BootStrBuf
 * ========================================================================= */

static void boot_sb_reserve(BootStrBuf *sb, size_t extra) {
    if (sb->len + extra + 1u <= sb->cap) return;
    size_t ncap = (sb->cap == 0u) ? 256u : sb->cap * 2u;
    while (ncap < sb->len + extra + 1u) {
        if (ncap > SIZE_MAX / 2u) abort();
        ncap *= 2u;
    }
    char *nd = (char *)realloc(sb->data, ncap);
    if (!nd) {
        fprintf(stderr, "pirboot: out of memory\n");
        abort();
    }
    sb->data = nd;
    sb->cap  = ncap;
}

void boot_sb_init(BootStrBuf *sb) {
    sb->data = NULL;
    sb->len  = 0u;
    sb->cap  = 0u;
}

void boot_sb_free(BootStrBuf *sb) {
    free(sb->data);
    sb->data = NULL;
    sb->len  = 0u;
    sb->cap  = 0u;
}

void boot_sb_clear(BootStrBuf *sb) {
    sb->len = 0u;
    if (sb->data) sb->data[0] = '\0';
}

void boot_sb_append_n(BootStrBuf *sb, const char *s, size_t n) {
    if (n == 0u) return;
    boot_sb_reserve(sb, n);
    memcpy(sb->data + sb->len, s, n);
    sb->len += n;
    sb->data[sb->len] = '\0';
}

void boot_sb_append(BootStrBuf *sb, const char *s) {
    if (!s) return;
    boot_sb_append_n(sb, s, strlen(s));
}

void boot_sb_append_c(BootStrBuf *sb, char c) {
    boot_sb_reserve(sb, 1u);
    sb->data[sb->len++] = c;
    sb->data[sb->len]   = '\0';
}

void boot_sb_appendf(BootStrBuf *sb, const char *fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    int needed = vsnprintf(NULL, 0, fmt, ap);
    va_end(ap);
    if (needed <= 0) return;
    boot_sb_reserve(sb, (size_t)needed);
    va_start(ap, fmt);
    vsnprintf(sb->data + sb->len, (size_t)needed + 1u, fmt, ap);
    va_end(ap);
    sb->len += (size_t)needed;
}

/* =========================================================================
 * PIR Emitter
 * ========================================================================= */

static uint64_t intern_hash_bytes(const char *bytes, size_t len) {
    uint64_t h = 14695981039346656037ULL;
    for (size_t i = 0u; i < len; ++i) {
        h ^= (uint8_t)bytes[i];
        h *= 1099511628211ULL;
    }
    return h ? h : 1ULL;
}

static void intern_table_free(BootInternTable *t) {
    free(t->entries);
    free(t->buckets);
    memset(t, 0, sizeof(*t));
}

static void intern_table_rehash(BootInternTable *t, uint32_t ncap) {
    uint32_t *nb = (uint32_t *)calloc((size_t)ncap, sizeof(uint32_t));
    if (!nb) abort();
    uint32_t mask = ncap - 1u;
    for (uint32_t i = 0u; i < t->len; ++i) {
        uint32_t idx = (uint32_t)t->entries[i].hash & mask;
        while (nb[idx] != 0u) idx = (idx + 1u) & mask;
        nb[idx] = i + 1u;
    }
    free(t->buckets);
    t->buckets    = nb;
    t->bucket_cap = ncap;
}

static const char *intern_table_find(const BootInternTable *t, const char *bytes, size_t len, uint64_t hash) {
    if (t->bucket_cap == 0u) return NULL;
    uint32_t mask = t->bucket_cap - 1u;
    uint32_t idx  = (uint32_t)hash & mask;
    while (t->buckets[idx] != 0u) {
        const BootInternEntry *e = &t->entries[t->buckets[idx] - 1u];
        if (e->hash == hash && e->len == len && (len == 0u || memcmp(e->bytes, bytes, len) == 0)) {
            return e->sym;
        }
        idx = (idx + 1u) & mask;
    }
    return NULL;
}

static void intern_table_insert(BootInternTable *t, PirArena *arena,
                                const char *bytes, size_t len, uint64_t hash, const char *sym) {
    if (t->len == t->cap) {
        uint32_t ncap = (t->cap == 0u) ? 32u : t->cap * 2u;
        BootInternEntry *ne = (BootInternEntry *)realloc(t->entries, (size_t)ncap * sizeof(BootInternEntry));
        if (!ne) abort();
        t->entries = ne;
        t->cap     = ncap;
    }
    if (t->bucket_cap == 0u || t->len * 2u >= t->bucket_cap) {
        intern_table_rehash(t, (t->bucket_cap == 0u) ? 64u : t->bucket_cap * 2u);
    }
    uint32_t eid = t->len++;
    t->entries[eid].bytes = pir_arena_strndup(arena, bytes ? bytes : "", len);
    t->entries[eid].len   = len;
    t->entries[eid].sym   = sym;
    t->entries[eid].hash  = hash;

    uint32_t mask = t->bucket_cap - 1u;
    uint32_t idx  = (uint32_t)hash & mask;
    while (t->buckets[idx] != 0u) idx = (idx + 1u) & mask;
    t->buckets[idx] = eid + 1u;
}

static PirFuncFrame *cur_func_frame(PirEmitter *em) {
    return (em->func_stack.len > 0u) ? &em->func_stack.data[em->func_stack.len - 1u] : NULL;
}

void pir_emit_init(PirEmitter *em, PirArena *arena) {
    memset(em, 0, sizeof(*em));
    em->arena = arena;
    boot_sb_init(&em->header_buf);
    boot_sb_init(&em->module_buf);
    boot_sb_init(&em->data_buf);
    boot_sb_init(&em->funcs_buf);
    pir_symset_init(&em->decl_once, 64u);
}

void pir_emit_destroy(PirEmitter *em) {
    boot_sb_free(&em->header_buf);
    boot_sb_free(&em->module_buf);
    boot_sb_free(&em->data_buf);
    boot_sb_free(&em->funcs_buf);
    for (uint32_t i = 0u; i < em->func_stack.len; ++i) {
        boot_sb_free(&em->func_stack.data[i].entry_allocas);
        boot_sb_free(&em->func_stack.data[i].func_body);
    }
    PIR_VEC_FREE(&em->func_stack);
    pir_symset_destroy(&em->decl_once);
    intern_table_free(&em->str_interns);
    intern_table_free(&em->cstr_interns);
}

const char *pir_emit_fresh(PirEmitter *em, const char *prefix) {
    char buf[128];
    const char *p = (prefix && prefix[0]) ? prefix : "%t";
    int n = snprintf(buf, sizeof(buf), "%s%llu", p, (unsigned long long)(em->fresh_counter++));
    if (n < 0) n = 0;
    return pir_arena_strndup(em->arena, buf, (size_t)n);
}

static bool line_starts_with_kw(const char *s, size_t len, const char *kw) {
    size_t klen = strlen(kw);
    if (len < klen) return false;
    if (memcmp(s, kw, klen) != 0) return false;
    if (len == klen) return true;
    unsigned char next = (unsigned char)s[klen];
    return !(isalnum(next) || next == '_');
}

/* Strip trailing `// ...` comment outside quotes for structural checks */
static size_t line_code_len(const char *s, size_t len) {
    bool in_str = false;
    for (size_t i = 0u; i < len; ++i) {
        if (s[i] == '"' && (i == 0u || s[i - 1u] != '\\')) {
            in_str = !in_str;
        } else if (!in_str && s[i] == '/' && i + 1u < len && s[i + 1u] == '/') {
            size_t cl = i;
            while (cl > 0u && (s[cl - 1u] == ' ' || s[cl - 1u] == '\t')) cl--;
            return cl;
        }
    }
    return len;
}

static bool is_pir_terminator_line(const char *s, size_t len) {
    if (line_starts_with_kw(s, len, "ret") ||
        line_starts_with_kw(s, len, "jmp") ||
        line_starts_with_kw(s, len, "br") ||
        line_starts_with_kw(s, len, "switch") ||
        line_starts_with_kw(s, len, "trap") ||
        line_starts_with_kw(s, len, "unreachable") ||
        line_starts_with_kw(s, len, "tailcall") ||
        line_starts_with_kw(s, len, "tailcall_indirect") ||
        line_starts_with_kw(s, len, "invoke") ||
        line_starts_with_kw(s, len, "invoke_indirect") ||
        line_starts_with_kw(s, len, "resume")) {
        return true;
    }
    /* Result-bearing invoke / invoke_indirect: `%r = invoke ...` */
    if (len > 0u && s[0] == '%') {
        for (size_t i = 1u; i < len; ++i) {
            if (s[i] == '=') {
                size_t j = i + 1u;
                while (j < len && (s[j] == ' ' || s[j] == '\t')) j++;
                return line_starts_with_kw(s + j, len - j, "invoke") ||
                       line_starts_with_kw(s + j, len - j, "invoke_indirect");
            }
        }
    }
    return false;
}

void pir_emit_module_text(PirEmitter *em, const char *text) {
    if (!text) return;
    /* Route `target` and `file` directives to header_buf so they always come first */
    const char *p = text;
    while (*p) {
        const char *ls = p;
        while (*p && *p != '\n' && *p != '\r') p++;
        const char *le = p;
        if (*p == '\r') p++;
        if (*p == '\n') p++;

        while (ls < le && (*ls == ' ' || *ls == '\t')) ls++;
        while (le > ls && (le[-1] == ' ' || le[-1] == '\t')) le--;
        size_t len = (size_t)(le - ls);
        if (len == 0u) continue;

        BootStrBuf *dst = &em->module_buf;
        if (line_starts_with_kw(ls, len, "target") || line_starts_with_kw(ls, len, "file")) {
            dst = &em->header_buf;
        }
        boot_sb_append_n(dst, ls, len);
        boot_sb_append_c(dst, '\n');
    }
}

bool pir_emit_decl_once(PirEmitter *em, const char *key, const char *text) {
    if (!key) return false;
    const char *interned = pir_arena_strdup(em->arena, key);
    if (!pir_symset_insert(&em->decl_once, interned)) {
        return false;
    }
    pir_emit_module_text(em, text);
    return true;
}

static void append_pir_escaped_bytes(BootStrBuf *sb, const char *bytes, size_t len) {
    boot_sb_append_c(sb, '"');
    for (size_t i = 0u; i < len; ++i) {
        unsigned char c = (unsigned char)bytes[i];
        if (c == '\\') {
            boot_sb_append(sb, "\\\\");
        } else if (c == '"') {
            boot_sb_append(sb, "\\\"");
        } else if (c == '\n') {
            boot_sb_append(sb, "\\n");
        } else if (c == '\r') {
            boot_sb_append(sb, "\\r");
        } else if (c == '\t') {
            boot_sb_append(sb, "\\t");
        } else if (c == '\0') {
            boot_sb_append(sb, "\\0");
        } else if (c >= 0x20u && c <= 0x7Eu) {
            boot_sb_append_c(sb, (char)c);
        } else {
            boot_sb_appendf(sb, "\\x%02x", (unsigned)c);
        }
    }
    boot_sb_append_c(sb, '"');
}

const char *pir_emit_intern_str(PirEmitter *em, const char *bytes, size_t len, bool nul_term) {
    BootInternTable *tab = nul_term ? &em->cstr_interns : &em->str_interns;
    uint64_t hash = intern_hash_bytes(bytes ? bytes : "", len);
    const char *existing = intern_table_find(tab, bytes ? bytes : "", len, hash);
    if (existing) return existing;

    const char *sym = pir_emit_fresh(em, nul_term ? "@__cstr_" : "@__str_");
    intern_table_insert(tab, em->arena, bytes ? bytes : "", len, hash, sym);

    boot_sb_appendf(&em->data_buf, "%s = data align 1 { ", sym);
    if (len == 0u) {
        boot_sb_append(&em->data_buf, "0");
    } else {
        append_pir_escaped_bytes(&em->data_buf, bytes, len);
        if (nul_term) {
            boot_sb_append(&em->data_buf, ", 0");
        }
    }
    boot_sb_append(&em->data_buf, " }\n");
    return sym;
}

void pir_emit_func_begin(PirEmitter *em, const char *header) {
    PirFuncFrame frame;
    memset(&frame, 0, sizeof(frame));
    frame.func_header = pir_arena_strdup(em->arena, header ? header : "func @anon() -> void");
    boot_sb_init(&frame.entry_allocas);
    boot_sb_init(&frame.func_body);
    frame.terminated = false;
    PIR_VEC_PUSH(&em->func_stack, frame);
}

void pir_emit_func_end(PirEmitter *em) {
    if (em->func_stack.len == 0u) return;
    PirFuncFrame frame = em->func_stack.data[--em->func_stack.len];
    boot_sb_append(&em->funcs_buf, frame.func_header);
    boot_sb_append(&em->funcs_buf, " {\n.entry:\n");
    if (frame.entry_allocas.len > 0u) {
        boot_sb_append_n(&em->funcs_buf, frame.entry_allocas.data, frame.entry_allocas.len);
    }
    if (frame.func_body.len > 0u) {
        boot_sb_append_n(&em->funcs_buf, frame.func_body.data, frame.func_body.len);
    }
    boot_sb_append(&em->funcs_buf, "}\n\n");
    boot_sb_free(&frame.entry_allocas);
    boot_sb_free(&frame.func_body);
}

const char *pir_emit_alloca_entry(PirEmitter *em, const char *pir_ty, int64_t align) {
    const char *slot = pir_emit_fresh(em, "%slot_");
    PirFuncFrame *f = cur_func_frame(em);
    if (!f) return slot;
    if (align > 0) {
        boot_sb_appendf(&f->entry_allocas, "    %s = alloca %s, align %lld\n",
                        slot, pir_ty, (long long)align);
    } else {
        boot_sb_appendf(&f->entry_allocas, "    %s = alloca %s\n", slot, pir_ty);
    }
    return slot;
}

const char *pir_emit_alloca_bytes(PirEmitter *em, int64_t nbytes, int64_t align) {
    const char *slot = pir_emit_fresh(em, "%slot_");
    PirFuncFrame *f = cur_func_frame(em);
    if (!f) return slot;
    if (align <= 0) align = 1;
    boot_sb_appendf(&f->entry_allocas, "    %s = alloca.ptr %lld, align %lld\n",
                    slot, (long long)nbytes, (long long)align);
    return slot;
}

void pir_emit_inst_text(PirEmitter *em, const char *text) {
    PirFuncFrame *f = cur_func_frame(em);
    if (!f || !text) return;
    const char *p = text;
    bool in_switch_block = false;
    while (*p) {
        const char *ls = p;
        while (*p && *p != '\n' && *p != '\r') p++;
        const char *le = p;
        if (*p == '\r') p++;
        if (*p == '\n') p++;

        while (ls < le && (*ls == ' ' || *ls == '\t')) ls++;
        while (le > ls && (le[-1] == ' ' || le[-1] == '\t')) le--;
        size_t len = (size_t)(le - ls);
        if (len == 0u) continue;
        size_t clen = line_code_len(ls, len);

        /* Basic block label inside pir { ... } re-opens reachability */
        if (clen > 1u && ls[0] == '.' && ls[clen - 1u] == ':' && !in_switch_block) {
            boot_sb_append_n(&f->func_body, ls, len);
            boot_sb_append_c(&f->func_body, '\n');
            f->terminated = false;
            continue;
        }

        /* Allow continuation lines of multi-line switch [...] */
        if (in_switch_block) {
            boot_sb_append(&f->func_body, "    ");
            boot_sb_append_n(&f->func_body, ls, len);
            boot_sb_append_c(&f->func_body, '\n');
            for (size_t i = 0u; i < clen; ++i) {
                if (ls[i] == ']') {
                    in_switch_block = false;
                    f->terminated   = true;
                    break;
                }
            }
            continue;
        }

        if (f->terminated) {
            continue;
        }

        boot_sb_append(&f->func_body, "    ");
        boot_sb_append_n(&f->func_body, ls, len);
        boot_sb_append_c(&f->func_body, '\n');

        if (clen > 0u && line_starts_with_kw(ls, clen, "switch")) {
            bool closed = false;
            for (size_t i = 0u; i < clen; ++i) {
                if (ls[i] == ']') closed = true;
            }
            if (closed) {
                f->terminated = true;
            } else {
                in_switch_block = true;
            }
        } else if (clen > 0u && is_pir_terminator_line(ls, clen)) {
            f->terminated = true;
        }
    }
}

void pir_emit_label(PirEmitter *em, const char *lbl) {
    PirFuncFrame *f = cur_func_frame(em);
    if (!f || !lbl) return;
    if (lbl[0] != '.') boot_sb_append_c(&f->func_body, '.');
    boot_sb_append(&f->func_body, lbl);
    size_t n = strlen(lbl);
    if (n == 0u || lbl[n - 1u] != ':') {
        boot_sb_append_c(&f->func_body, ':');
    }
    boot_sb_append_c(&f->func_body, '\n');
    f->terminated = false;
}

void pir_emit_fallthrough(PirEmitter *em, const char *lbl) {
    PirFuncFrame *f = cur_func_frame(em);
    if (!f || f->terminated || !lbl) return;
    if (lbl[0] == '.') {
        boot_sb_appendf(&f->func_body, "    jmp %s\n", lbl);
    } else {
        boot_sb_appendf(&f->func_body, "    jmp .%s\n", lbl);
    }
    f->terminated = true;
}

bool pir_emit_is_terminated(const PirEmitter *em) {
    if (em->func_stack.len == 0u) return false;
    return em->func_stack.data[em->func_stack.len - 1u].terminated;
}

void pir_emit_write_module(const PirEmitter *em, FILE *out) {
    if (em->header_buf.len > 0u) {
        fwrite(em->header_buf.data, 1u, em->header_buf.len, out);
        fputc('\n', out);
    }
    if (em->module_buf.len > 0u) {
        fwrite(em->module_buf.data, 1u, em->module_buf.len, out);
        fputc('\n', out);
    }
    if (em->data_buf.len > 0u) {
        fwrite(em->data_buf.data, 1u, em->data_buf.len, out);
        fputc('\n', out);
    }
    if (em->funcs_buf.len > 0u) {
        fwrite(em->funcs_buf.data, 1u, em->funcs_buf.len, out);
    }
}
