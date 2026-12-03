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

void pir_emit_init(PirEmitter *em, PirArena *arena) {
    memset(em, 0, sizeof(*em));
    em->arena = arena;
    boot_sb_init(&em->header_buf);
    boot_sb_init(&em->module_buf);
    boot_sb_init(&em->data_buf);
    boot_sb_init(&em->funcs_buf);
    boot_sb_init(&em->entry_allocas);
    boot_sb_init(&em->func_body);
    pir_symset_init(&em->decl_once, 64u);
}

void pir_emit_destroy(PirEmitter *em) {
    boot_sb_free(&em->header_buf);
    boot_sb_free(&em->module_buf);
    boot_sb_free(&em->data_buf);
    boot_sb_free(&em->funcs_buf);
    boot_sb_free(&em->entry_allocas);
    boot_sb_free(&em->func_body);
    pir_symset_destroy(&em->decl_once);
    PIR_VEC_FREE(&em->str_interns);
    PIR_VEC_FREE(&em->cstr_interns);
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

static bool is_pir_terminator_line(const char *s, size_t len) {
    return line_starts_with_kw(s, len, "ret") ||
           line_starts_with_kw(s, len, "jmp") ||
           line_starts_with_kw(s, len, "br") ||
           line_starts_with_kw(s, len, "switch") ||
           line_starts_with_kw(s, len, "trap") ||
           line_starts_with_kw(s, len, "unreachable") ||
           line_starts_with_kw(s, len, "tailcall") ||
           line_starts_with_kw(s, len, "tailcall_indirect") ||
           line_starts_with_kw(s, len, "invoke") ||
           line_starts_with_kw(s, len, "invoke_indirect") ||
           line_starts_with_kw(s, len, "resume");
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
    /* Encode key with explicit length so embedded NULs are distinct */
    BootStrBuf kbuf;
    boot_sb_init(&kbuf);
    boot_sb_appendf(&kbuf, "%zu:", len);
    for (size_t i = 0u; i < len; ++i) {
        boot_sb_appendf(&kbuf, "%02x", (unsigned char)bytes[i]);
    }
    const char *key = pir_arena_strndup(em->arena, kbuf.data ? kbuf.data : "", kbuf.len);
    boot_sb_free(&kbuf);

    BootInternEntry *arr = nul_term ? em->cstr_interns.data : em->str_interns.data;
    uint32_t count       = nul_term ? em->cstr_interns.len  : em->str_interns.len;
    for (uint32_t i = 0u; i < count; ++i) {
        if (strcmp(arr[i].key, key) == 0) {
            return arr[i].sym;
        }
    }

    const char *sym = pir_emit_fresh(em, nul_term ? "@__cstr_" : "@__str_");
    BootInternEntry ent;
    ent.key = key;
    ent.sym = sym;
    if (nul_term) {
        PIR_VEC_PUSH(&em->cstr_interns, ent);
    } else {
        PIR_VEC_PUSH(&em->str_interns, ent);
    }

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
    em->in_func     = true;
    em->func_header = pir_arena_strdup(em->arena, header ? header : "func @anon() -> void");
    boot_sb_clear(&em->entry_allocas);
    boot_sb_clear(&em->func_body);
    em->terminated  = false;
}

void pir_emit_func_end(PirEmitter *em) {
    if (!em->in_func) return;
    boot_sb_append(&em->funcs_buf, em->func_header);
    boot_sb_append(&em->funcs_buf, " {\n.entry:\n");
    if (em->entry_allocas.len > 0u) {
        boot_sb_append_n(&em->funcs_buf, em->entry_allocas.data, em->entry_allocas.len);
    }
    if (em->func_body.len > 0u) {
        boot_sb_append_n(&em->funcs_buf, em->func_body.data, em->func_body.len);
    }
    boot_sb_append(&em->funcs_buf, "}\n\n");
    em->in_func    = false;
    em->terminated = false;
}

const char *pir_emit_alloca_entry(PirEmitter *em, const char *pir_ty, int64_t align) {
    const char *slot = pir_emit_fresh(em, "%slot_");
    if (align > 0) {
        boot_sb_appendf(&em->entry_allocas, "    %s = alloca %s, align %lld\n",
                        slot, pir_ty, (long long)align);
    } else {
        boot_sb_appendf(&em->entry_allocas, "    %s = alloca %s\n", slot, pir_ty);
    }
    return slot;
}

const char *pir_emit_alloca_bytes(PirEmitter *em, int64_t nbytes, int64_t align) {
    const char *slot = pir_emit_fresh(em, "%slot_");
    if (align <= 0) align = 1;
    boot_sb_appendf(&em->entry_allocas, "    %s = alloca.ptr %lld, align %lld\n",
                    slot, (long long)nbytes, (long long)align);
    return slot;
}

void pir_emit_inst_text(PirEmitter *em, const char *text) {
    if (!em->in_func || !text) return;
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

        /* Basic block label inside pir { ... } re-opens reachability */
        if (ls[0] == '.' && le[-1] == ':' && !in_switch_block) {
            boot_sb_append_n(&em->func_body, ls, len);
            boot_sb_append_c(&em->func_body, '\n');
            em->terminated = false;
            continue;
        }

        /* Allow continuation lines of multi-line switch [...] */
        if (in_switch_block) {
            boot_sb_append(&em->func_body, "    ");
            boot_sb_append_n(&em->func_body, ls, len);
            boot_sb_append_c(&em->func_body, '\n');
            for (size_t i = 0u; i < len; ++i) {
                if (ls[i] == ']') {
                    in_switch_block = false;
                    em->terminated  = true;
                    break;
                }
            }
            continue;
        }

        if (em->terminated) {
            continue;
        }

        boot_sb_append(&em->func_body, "    ");
        boot_sb_append_n(&em->func_body, ls, len);
        boot_sb_append_c(&em->func_body, '\n');

        if (line_starts_with_kw(ls, len, "switch")) {
            bool closed = false;
            for (size_t i = 0u; i < len; ++i) {
                if (ls[i] == ']') closed = true;
            }
            if (closed) {
                em->terminated = true;
            } else {
                in_switch_block = true;
            }
        } else if (is_pir_terminator_line(ls, len)) {
            em->terminated = true;
        }
    }
}

void pir_emit_label(PirEmitter *em, const char *lbl) {
    if (!em->in_func || !lbl) return;
    if (lbl[0] != '.') boot_sb_append_c(&em->func_body, '.');
    boot_sb_append(&em->func_body, lbl);
    size_t n = strlen(lbl);
    if (n == 0u || lbl[n - 1u] != ':') {
        boot_sb_append_c(&em->func_body, ':');
    }
    boot_sb_append_c(&em->func_body, '\n');
    em->terminated = false;
}

void pir_emit_fallthrough(PirEmitter *em, const char *lbl) {
    if (!em->in_func || em->terminated || !lbl) return;
    if (lbl[0] == '.') {
        boot_sb_appendf(&em->func_body, "    jmp %s\n", lbl);
    } else {
        boot_sb_appendf(&em->func_body, "    jmp .%s\n", lbl);
    }
    em->terminated = true;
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
