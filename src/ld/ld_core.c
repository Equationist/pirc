/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Format-Agnostic Linker Core:
 *   - CLI parsing & input sniffing (ELF / Mach-O / PE-COFF / ar archive / .tbd)
 *   - Universal BSD/GNU/COFF static archive (.a / .lib) reader & fixpoint extractor
 *   - Unified global symbol table & dylib/DLL export index
 *   - Output section merging & top-level link driver
 */

#include "ld/ld.h"

#include <ctype.h>
#include <inttypes.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

/* =========================================================================
 * Utilities & Diagnostics
 * ========================================================================= */

void pir_ld_error(PirLdCtx *ctx, const char *fmt, ...) {
    if (ctx) ctx->had_error = true;
    fprintf(stderr, "pirld: error: ");
    va_list ap;
    va_start(ap, fmt);
    vfprintf(stderr, fmt, ap);
    va_end(ap);
    fputc('\n', stderr);
}

char *pir_ld_strdup(const char *s) {
    if (!s) return NULL;
    size_t n = strlen(s);
    char *p = (char *)malloc(n + 1u);
    if (!p) abort();
    memcpy(p, s, n + 1u);
    return p;
}

char *pir_ld_strndup(const char *s, size_t n) {
    char *p = (char *)malloc(n + 1u);
    if (!p) abort();
    if (n > 0u) memcpy(p, s, n);
    p[n] = '\0';
    return p;
}

bool pir_ld_glob_match(const char *pat, const char *str) {
    if (!pat || !str) return false;
    const char *star_p = NULL;
    const char *star_s = NULL;
    while (*str) {
        if (*pat == '*') {
            star_p = ++pat;
            star_s = str;
        } else if (*pat == '?' || *pat == *str) {
            pat++;
            str++;
        } else if (star_p) {
            pat = star_p;
            str = ++star_s;
        } else {
            return false;
        }
    }
    while (*pat == '*') pat++;
    return *pat == '\0';
}

bool pir_ld_reloc_in_bounds(PirLdCtx *ctx, const PirLdObj *obj,
                            uint64_t off, uint64_t width, uint64_t sec_size) {
    if (off > sec_size || width > sec_size - off) {
        pir_ld_error(ctx, "'%s': relocation at offset 0x%" PRIx64 " (width %" PRIu64
                     ") out of section bounds (size %" PRIu64 ")",
                     obj ? obj->path : "<unknown>", off, width, sec_size);
        return false;
    }
    return true;
}

bool pir_ld_check_srange(PirLdCtx *ctx, const PirLdObj *obj,
                         int64_t val, unsigned bits, uint64_t align_mask) {
    if (align_mask != 0u && (((uint64_t)val & align_mask) != 0u)) {
        pir_ld_error(ctx, "'%s': misaligned relocation value %" PRId64 " (mask 0x%" PRIx64 ")",
                     obj ? obj->path : "<unknown>", val, align_mask);
        return false;
    }
    if (bits > 0u && bits < 64u) {
        int64_t min_v = -(int64_t)(UINT64_C(1) << (bits - 1u));
        int64_t max_v = (int64_t)((UINT64_C(1) << (bits - 1u)) - 1u);
        if (val < min_v || val > max_v) {
            pir_ld_error(ctx, "'%s': relocation overflow: value %" PRId64
                         " out of signed %u-bit range",
                         obj ? obj->path : "<unknown>", val, bits);
            return false;
        }
    }
    return true;
}

bool pir_ld_check_urange(PirLdCtx *ctx, const PirLdObj *obj,
                         uint64_t val, unsigned bits, uint64_t align_mask) {
    if (align_mask != 0u && ((val & align_mask) != 0u)) {
        pir_ld_error(ctx, "'%s': misaligned relocation value 0x%" PRIx64 " (mask 0x%" PRIx64 ")",
                     obj ? obj->path : "<unknown>", val, align_mask);
        return false;
    }
    if (bits > 0u && bits < 64u) {
        uint64_t max_v = (UINT64_C(1) << bits) - 1u;
        if (val > max_v) {
            pir_ld_error(ctx, "'%s': relocation overflow: value 0x%" PRIx64
                         " out of unsigned %u-bit range",
                         obj ? obj->path : "<unknown>", val, bits);
            return false;
        }
    }
    return true;
}

static void strvec_push(char ***arr, uint32_t *len, uint32_t *cap, const char *s) {
    if (*len == *cap) {
        uint32_t nc = *cap ? *cap * 2u : 8u;
        char **na = (char **)realloc(*arr, (size_t)nc * sizeof(char *));
        if (!na) abort();
        *arr = na;
        *cap = nc;
    }
    (*arr)[(*len)++] = pir_ld_strdup(s);
}

/* =========================================================================
 * Context Lifecycle
 * ========================================================================= */

void pir_ld_ctx_init(PirLdCtx *ctx) {
    memset(ctx, 0, sizeof(*ctx));
    ctx->pe_subsystem = PE_SUBSYSTEM_WINDOWS_CUI;
    ctx->macos_minos  = 0x000E0000u; /* macOS 14.0.0 */
    ctx->macos_sdk    = 0x000E0000u;
}

static void ld_obj_free(PirLdObj *o) {
    free(o->path);
    if (o->owns_raw) free(o->raw);
    for (uint32_t s = 0u; s < o->sec_len; ++s) {
        free(o->secs[s].name);
        free(o->secs[s].seg_name);
        free(o->secs[s].relocs);
    }
    free(o->secs);
    for (uint32_t k = 0u; k < o->sym_len; ++k) {
        free(o->syms[k].name);
    }
    free(o->syms);
    free(o->imp_dll);
    free(o->imp_sym);
    free(o->imp_ext_name);
}

void pir_ld_ctx_destroy(PirLdCtx *ctx) {
    if (!ctx) return;
    free(ctx->output_path);
    free(ctx->script_path);
    free(ctx->entry_name);
    free(ctx->syslibroot);
    free(ctx->emulation);
    free(ctx->arch_name);

    for (uint32_t i = 0u; i < ctx->input_len; ++i) free(ctx->input_paths[i]);
    free(ctx->input_paths);
    for (uint32_t i = 0u; i < ctx->lib_dir_len; ++i) free(ctx->lib_dirs[i]);
    free(ctx->lib_dirs);
    for (uint32_t i = 0u; i < ctx->lib_len; ++i) free(ctx->libs[i]);
    free(ctx->libs);
    for (uint32_t i = 0u; i < ctx->wrap_len; ++i) free(ctx->wrap_syms[i]);
    free(ctx->wrap_syms);
    for (uint32_t i = 0u; i < ctx->dll_import_len; ++i) {
        free(ctx->dll_imports[i].dll_name);
        free(ctx->dll_imports[i].sym_name);
    }
    free(ctx->dll_imports);

    for (uint32_t i = 0u; i < ctx->obj_len; ++i) {
        ld_obj_free(&ctx->objs[i]);
    }
    free(ctx->objs);

    for (uint32_t i = 0u; i < ctx->archive_len; ++i) {
        PirLdArchive *a = &ctx->archives[i];
        free(a->path);
        free(a->raw);
        for (uint32_t m = 0u; m < a->member_len; ++m) free(a->members[m].name);
        free(a->members);
        for (uint32_t s = 0u; s < a->sym_len; ++s) free(a->syms[s].name);
        free(a->syms);
    }
    free(ctx->archives);

    for (uint32_t i = 0u; i < ctx->dylib_len; ++i) {
        free(ctx->dylibs[i].install_name);
    }
    free(ctx->dylibs);

    for (uint32_t i = 0u; i < ctx->dylib_export_len; ++i) {
        free(ctx->dylib_exports[i].name);
    }
    free(ctx->dylib_exports);
    free(ctx->dylib_ht);

    for (uint32_t i = 0u; i < ctx->global_len; ++i) {
        free(ctx->globals[i].name);
        free(ctx->globals[i].import_name);
    }
    free(ctx->globals);
    free(ctx->global_ht);

    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        free(ctx->out_secs[i].name);
        free(ctx->out_secs[i].seg_name);
        free(ctx->out_secs[i].buf);
    }
    free(ctx->out_secs);

    if (ctx->script) pir_ld_script_destroy(ctx->script);
    memset(ctx, 0, sizeof(*ctx));
}

/* =========================================================================
 * Global Symbol Table (Open-Addressed Hash Table)
 * ========================================================================= */

static void global_ht_rehash(PirLdCtx *ctx, uint32_t ncap) {
    uint32_t *ht = (uint32_t *)calloc(ncap, sizeof(uint32_t));
    if (!ht) abort();
    uint32_t mask = ncap - 1u;
    for (uint32_t i = 0u; i < ctx->global_len; ++i) {
        uint32_t slot = pir_fnv1a32_str(ctx->globals[i].name) & mask;
        while (ht[slot] != 0u) slot = (slot + 1u) & mask;
        ht[slot] = i + 1u;
    }
    free(ctx->global_ht);
    ctx->global_ht     = ht;
    ctx->global_ht_cap = ncap;
}

uint32_t pir_ld_global_find(const PirLdCtx *ctx, const char *name) {
    if (!name || ctx->global_ht_cap == 0u) return UINT32_MAX;
    uint32_t mask = ctx->global_ht_cap - 1u;
    uint32_t slot = pir_fnv1a32_str(name) & mask;
    while (ctx->global_ht[slot] != 0u) {
        uint32_t idx = ctx->global_ht[slot] - 1u;
        if (strcmp(ctx->globals[idx].name, name) == 0) return idx;
        slot = (slot + 1u) & mask;
    }
    return UINT32_MAX;
}

uint32_t pir_ld_global_get_or_add(PirLdCtx *ctx, const char *name) {
    uint32_t ex = pir_ld_global_find(ctx, name);
    if (ex != UINT32_MAX) return ex;
    if (ctx->global_ht_cap == 0u || (ctx->global_len + 1u) * 2u >= ctx->global_ht_cap) {
        global_ht_rehash(ctx, ctx->global_ht_cap ? ctx->global_ht_cap * 2u : 256u);
    }
    if (ctx->global_len == ctx->global_cap) {
        uint32_t nc = ctx->global_cap ? ctx->global_cap * 2u : 128u;
        PirLdGlobal *ng = (PirLdGlobal *)realloc(ctx->globals, (size_t)nc * sizeof(PirLdGlobal));
        if (!ng) abort();
        ctx->globals    = ng;
        ctx->global_cap = nc;
    }
    uint32_t idx = ctx->global_len++;
    PirLdGlobal *g = &ctx->globals[idx];
    memset(g, 0, sizeof(*g));
    g->name      = pir_ld_strdup(name);
    g->state     = LD_G_UNDEF;
    g->obj_idx   = UINT32_MAX;
    g->sym_idx   = UINT32_MAX;
    g->sec_idx   = UINT32_MAX;
    g->out_sec   = -1;
    g->dylib_idx = UINT32_MAX;
    g->got_slot  = UINT32_MAX;
    g->stub_slot = UINT32_MAX;
    g->tlv_slot  = UINT32_MAX;

    uint32_t mask = ctx->global_ht_cap - 1u;
    uint32_t slot = pir_fnv1a32_str(name) & mask;
    while (ctx->global_ht[slot] != 0u) slot = (slot + 1u) & mask;
    ctx->global_ht[slot] = idx + 1u;
    return idx;
}

PirLdGlobal *pir_ld_define_linker_sym(PirLdCtx *ctx, const char *name, uint64_t val, bool provide_only) {
    uint32_t gi = pir_ld_global_get_or_add(ctx, name);
    PirLdGlobal *g = &ctx->globals[gi];
    if (provide_only && (g->state == LD_G_DEFINED || g->state == LD_G_COMMON || g->state == LD_G_ABS)) {
        return g;
    }
    g->state   = LD_G_LINKER;
    g->value   = val;
    g->is_weak = false;
    return g;
}

void pir_ld_finalize_global_addrs(PirLdCtx *ctx, bool update_insec_vaddr) {
    if (update_insec_vaddr) {
        for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
            PirLdObj *o = &ctx->objs[oi];
            for (uint32_t si = 0u; si < o->sec_len; ++si) {
                PirLdInSec *s = &o->secs[si];
                if (s->out_sec >= 0) {
                    s->vaddr = ctx->out_secs[s->out_sec].vaddr + s->out_off;
                }
            }
        }
    }
    for (uint32_t i = 0u; i < ctx->global_len; ++i) {
        PirLdGlobal *g = &ctx->globals[i];
        if (g->state == LD_G_DEFINED && g->obj_idx < ctx->obj_len) {
            const PirLdObj *o = &ctx->objs[g->obj_idx];
            if (g->sec_idx < o->sec_len && o->secs[g->sec_idx].out_sec >= 0) {
                g->value = o->secs[g->sec_idx].vaddr + o->syms[g->sym_idx].value;
            }
        } else if (g->state == LD_G_COMMON && g->out_sec >= 0) {
            g->value = ctx->out_secs[g->out_sec].vaddr + g->out_off;
        }
    }
}

/* =========================================================================
 * Dylib / DLL Export Registry
 * ========================================================================= */

uint32_t pir_ld_add_dylib(PirLdCtx *ctx, const char *install_name,
                          uint32_t current_ver, uint32_t compat_ver) {
    for (uint32_t i = 0u; i < ctx->dylib_len; ++i) {
        if (strcmp(ctx->dylibs[i].install_name, install_name) == 0) return i;
    }
    if (ctx->dylib_len == ctx->dylib_cap) {
        uint32_t nc = ctx->dylib_cap ? ctx->dylib_cap * 2u : 8u;
        PirLdDylib *nd = (PirLdDylib *)realloc(ctx->dylibs, (size_t)nc * sizeof(PirLdDylib));
        if (!nd) abort();
        ctx->dylibs    = nd;
        ctx->dylib_cap = nc;
    }
    uint32_t idx = ctx->dylib_len++;
    PirLdDylib *d = &ctx->dylibs[idx];
    memset(d, 0, sizeof(*d));
    d->install_name = pir_ld_strdup(install_name);
    d->current_ver  = current_ver ? current_ver : 0x00010000u;
    d->compat_ver   = compat_ver  ? compat_ver  : 0x00010000u;
    return idx;
}

static void dylib_ht_rehash(PirLdCtx *ctx, uint32_t ncap) {
    uint32_t *ht = (uint32_t *)calloc(ncap, sizeof(uint32_t));
    if (!ht) abort();
    uint32_t mask = ncap - 1u;
    for (uint32_t i = 0u; i < ctx->dylib_export_len; ++i) {
        uint32_t slot = pir_fnv1a32_str(ctx->dylib_exports[i].name) & mask;
        while (ht[slot] != 0u) slot = (slot + 1u) & mask;
        ht[slot] = i + 1u;
    }
    free(ctx->dylib_ht);
    ctx->dylib_ht     = ht;
    ctx->dylib_ht_cap = ncap;
}

const PirLdDylibExport *pir_ld_find_dylib_export(const PirLdCtx *ctx, const char *sym_name) {
    if (!sym_name || ctx->dylib_ht_cap == 0u) return NULL;
    uint32_t mask = ctx->dylib_ht_cap - 1u;
    uint32_t slot = pir_fnv1a32_str(sym_name) & mask;
    while (ctx->dylib_ht[slot] != 0u) {
        uint32_t idx = ctx->dylib_ht[slot] - 1u;
        if (strcmp(ctx->dylib_exports[idx].name, sym_name) == 0) {
            return &ctx->dylib_exports[idx];
        }
        slot = (slot + 1u) & mask;
    }
    return NULL;
}

void pir_ld_add_dylib_export(PirLdCtx *ctx, const char *sym_name, uint32_t dylib_idx,
                             uint16_t hint, bool by_ordinal, bool is_data) {
    if (!sym_name || !sym_name[0]) return;
    if (pir_ld_find_dylib_export(ctx, sym_name) != NULL) return;
    if (ctx->dylib_ht_cap == 0u || (ctx->dylib_export_len + 1u) * 2u >= ctx->dylib_ht_cap) {
        dylib_ht_rehash(ctx, ctx->dylib_ht_cap ? ctx->dylib_ht_cap * 2u : 1024u);
    }
    if (ctx->dylib_export_len == ctx->dylib_export_cap) {
        uint32_t nc = ctx->dylib_export_cap ? ctx->dylib_export_cap * 2u : 512u;
        PirLdDylibExport *ne = (PirLdDylibExport *)realloc(
            ctx->dylib_exports, (size_t)nc * sizeof(PirLdDylibExport));
        if (!ne) abort();
        ctx->dylib_exports    = ne;
        ctx->dylib_export_cap = nc;
    }
    uint32_t idx = ctx->dylib_export_len++;
    PirLdDylibExport *e = &ctx->dylib_exports[idx];
    e->name       = pir_ld_strdup(sym_name);
    e->dylib_idx  = dylib_idx;
    e->hint       = hint;
    e->by_ordinal = by_ordinal;
    e->is_data    = is_data;

    uint32_t mask = ctx->dylib_ht_cap - 1u;
    uint32_t slot = pir_fnv1a32_str(sym_name) & mask;
    while (ctx->dylib_ht[slot] != 0u) slot = (slot + 1u) & mask;
    ctx->dylib_ht[slot] = idx + 1u;
}

/* =========================================================================
 * Output Section Helpers
 * ========================================================================= */

uint32_t pir_ld_add_out_sec(PirLdCtx *ctx, const char *name, const char *seg_name, uint32_t flags) {
    if (ctx->out_sec_len == ctx->out_sec_cap) {
        uint32_t nc = ctx->out_sec_cap ? ctx->out_sec_cap * 2u : 16u;
        PirLdOutSec *no = (PirLdOutSec *)realloc(ctx->out_secs, (size_t)nc * sizeof(PirLdOutSec));
        if (!no) abort();
        ctx->out_secs    = no;
        ctx->out_sec_cap = nc;
    }
    uint32_t idx = ctx->out_sec_len++;
    PirLdOutSec *os = &ctx->out_secs[idx];
    memset(os, 0, sizeof(*os));
    os->name     = pir_ld_strdup(name);
    os->seg_name = seg_name ? pir_ld_strdup(seg_name) : NULL;
    os->align    = 1u;
    os->flags    = flags;
    os->is_noload = (flags & LD_SEC_NOBITS) != 0u;
    return idx;
}

int32_t pir_ld_find_out_sec(const PirLdCtx *ctx, const char *name) {
    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        if (strcmp(ctx->out_secs[i].name, name) == 0) return (int32_t)i;
    }
    return -1;
}

void pir_ld_osec_reserve(PirLdOutSec *os, uint64_t need) {
    if (need <= os->cap) return;
    uint64_t max_cap = (uint64_t)SIZE_MAX;
    if (need > max_cap) abort();
    uint64_t nc = os->cap ? os->cap : 4096u;
    while (nc < need) {
        nc = (nc > max_cap / 2u) ? need : (nc * 2u);
    }
    uint8_t *nb = (uint8_t *)realloc(os->buf, (size_t)nc);
    if (!nb) abort();
    os->buf = nb;
    os->cap = nc;
}

uint64_t pir_ld_osec_append(PirLdOutSec *os, const uint8_t *src, uint64_t n,
                            uint64_t align, bool is_nobits) {
    if (align < 1u) align = 1u;
    if (align > os->align) os->align = align;
    uint64_t off  = pir_align_up_u64(os->len, align);
    if (off < os->len || n > UINT64_MAX - off) abort();
    uint64_t pad  = off - os->len;
    uint64_t need = off + n;
    if (!os->is_noload) {
        pir_ld_osec_reserve(os, need);
        if (pad > 0u) memset(os->buf + os->len, 0, (size_t)pad);
        if (n > 0u) {
            if (!is_nobits && src) memcpy(os->buf + off, src, (size_t)n);
            else                   memset(os->buf + off, 0, (size_t)n);
        }
    }
    os->len = need;
    return off;
}

void pir_ld_insec_add_reloc(PirLdInSec *s, const PirLdReloc *r) {
    if (s->reloc_len == s->reloc_cap) {
        uint32_t nc = s->reloc_cap ? s->reloc_cap * 2u : 16u;
        PirLdReloc *nr = (PirLdReloc *)realloc(s->relocs, (size_t)nc * sizeof(PirLdReloc));
        if (!nr) abort();
        s->relocs    = nr;
        s->reloc_cap = nc;
    }
    s->relocs[s->reloc_len++] = *r;
}

/* =========================================================================
 * Object Sniffing, Loading & Symbol Registration
 * ========================================================================= */

static bool is_elf_magic(const uint8_t *raw, size_t len) {
    return len >= 16u && raw[0] == 0x7Fu && raw[1] == 'E' && raw[2] == 'L' && raw[3] == 'F';
}

static bool is_macho64_magic(const uint8_t *raw, size_t len) {
    return len >= 32u && pir_buf_read_u32(raw, false) == MACHO_MAGIC_64;
}

static bool is_ar_magic(const uint8_t *raw, size_t len) {
    return len >= 8u && memcmp(raw, "!<arch>\n", 8u) == 0;
}

static bool is_tbd_magic(const uint8_t *raw, size_t len) {
    return len >= 13u && (memcmp(raw, "--- !tapi-tbd", 13u) == 0 ||
                          (len >= 4u && memcmp(raw, "---\n", 4u) == 0));
}

static bool is_coff_magic(const uint8_t *raw, size_t len) {
    if (len < 20u) return false;
    uint16_t sig1 = pir_buf_read_u16(raw, false);
    uint16_t sig2 = pir_buf_read_u16(raw + 2u, false);
    if (sig1 == 0u && sig2 == 0xFFFFu) return true; /* COFF short import descriptor */
    return sig1 == COFF_MACHINE_AMD64 || sig1 == COFF_MACHINE_ARM64;
}

static const char *ld_resolve_wrap_undef(const PirLdCtx *ctx, const char *name, char **heap_out) {
    *heap_out = NULL;
    if (ctx->wrap_len == 0u || !name) return name;
    bool macho_pfx = (ctx->fmt == LD_FMT_MACHO && name[0] == '_');
    const char *base = macho_pfx ? (name + 1) : name;
    for (uint32_t w = 0u; w < ctx->wrap_len; ++w) {
        const char *ws = ctx->wrap_syms[w];
        if (macho_pfx && ws[0] == '_') ws++;
        if (strcmp(base, ws) == 0) {
            size_t n = strlen(ws);
            const char *pfx = macho_pfx ? "___wrap_" : "__wrap_";
            size_t plen = macho_pfx ? 8u : 7u;
            char *buf = (char *)malloc(plen + n + 1u);
            if (!buf) abort();
            memcpy(buf, pfx, plen);
            memcpy(buf + plen, ws, n + 1u);
            *heap_out = buf;
            return buf;
        }
    }
    if (strncmp(base, "__real_", 7u) == 0) {
        const char *orig = base + 7;
        for (uint32_t w = 0u; w < ctx->wrap_len; ++w) {
            const char *ws = ctx->wrap_syms[w];
            if (macho_pfx && ws[0] == '_') ws++;
            if (strcmp(orig, ws) == 0) {
                if (macho_pfx) {
                    size_t n = strlen(ws);
                    char *buf = (char *)malloc(1u + n + 1u);
                    if (!buf) abort();
                    buf[0] = '_';
                    memcpy(buf + 1u, ws, n + 1u);
                    *heap_out = buf;
                    return buf;
                }
                return orig;
            }
        }
    }
    return name;
}

bool pir_ld_register_obj_symbols(PirLdCtx *ctx, uint32_t obj_idx) {
    PirLdObj *obj = &ctx->objs[obj_idx];

    /* Special case: COFF short import library member */
    if (obj->is_import_stub && obj->imp_dll && obj->imp_sym) {
        uint32_t dylib_idx = pir_ld_add_dylib(ctx, obj->imp_dll, 0u, 0u);
        const char *ext_name = obj->imp_ext_name ? obj->imp_ext_name : obj->imp_sym;
        /* Register both direct symbol (foo) and __imp_foo */
        pir_ld_add_dylib_export(ctx, obj->imp_sym, dylib_idx, obj->imp_hint,
                                obj->imp_by_ordinal, obj->imp_is_data);
        size_t slen = strlen(obj->imp_sym);
        char *imp_n = (char *)malloc(6u + slen + 1u);
        if (!imp_n) abort();
        memcpy(imp_n, "__imp_", 6u);
        memcpy(imp_n + 6u, obj->imp_sym, slen + 1u);
        pir_ld_add_dylib_export(ctx, imp_n, dylib_idx, obj->imp_hint,
                                obj->imp_by_ordinal, true);

        /* Also update already-referenced global entries directly */
        uint32_t gi = pir_ld_global_get_or_add(ctx, obj->imp_sym);
        PirLdGlobal *g = &ctx->globals[gi];
        if (g->state == LD_G_UNDEF) {
            g->state          = LD_G_DYLIB;
            g->dylib_idx      = dylib_idx;
            g->import_name    = pir_ld_strdup(ext_name);
            g->import_hint    = obj->imp_hint;
            g->import_by_ord  = obj->imp_by_ordinal;
            g->import_is_data = obj->imp_is_data;
            g->is_func        = !obj->imp_is_data;
        }
        uint32_t gi2 = pir_ld_global_get_or_add(ctx, imp_n);
        PirLdGlobal *g2 = &ctx->globals[gi2];
        if (g2->state == LD_G_UNDEF) {
            g2->state          = LD_G_DYLIB;
            g2->dylib_idx      = dylib_idx;
            g2->import_name    = pir_ld_strdup(ext_name);
            g2->import_hint    = obj->imp_hint;
            g2->import_by_ord  = obj->imp_by_ordinal;
            g2->import_is_data = true;
        }
        free(imp_n);
        return true;
    }

    for (uint32_t i = 0u; i < obj->sym_len; ++i) {
        PirLdInSym *sy = &obj->syms[i];
        if (sy->bind == LD_BIND_LOCAL || !sy->name || !sy->name[0]) continue;
        char *wrap_buf = NULL;
        const char *gname = (sy->kind == LD_SYM_UNDEF)
                                ? ld_resolve_wrap_undef(ctx, sy->name, &wrap_buf)
                                : sy->name;
        uint32_t gi = pir_ld_global_get_or_add(ctx, gname);
        free(wrap_buf);
        sy->global_idx = gi;
        PirLdGlobal *g = &ctx->globals[gi];

        if (sy->kind == LD_SYM_UNDEF) {
            if (sy->bind != LD_BIND_WEAK) {
                g->referenced = true;
            }
            continue;
        }
        if (sy->kind == LD_SYM_WEAK_ALIAS) {
            /* Handled after symbol registration if no strong def overrides it */
            if (g->state == LD_G_UNDEF) {
                g->is_weak = true;
                g->obj_idx = obj_idx;
                g->sym_idx = i;
            }
            continue;
        }
        if (sy->kind == LD_SYM_COMMON) {
            bool new_weak = (sy->bind == LD_BIND_WEAK);
            if (g->state == LD_G_UNDEF || g->state == LD_G_DYLIB) {
                free(g->import_name);
                g->import_name  = NULL;
                g->dylib_idx    = UINT32_MAX;
                g->state        = LD_G_COMMON;
                g->is_weak      = new_weak;
                g->obj_idx      = obj_idx;
                g->sym_idx      = i;
                g->common_size  = sy->size;
                g->common_align = sy->value > 0u ? sy->value : 1u;
            } else if (g->state == LD_G_COMMON) {
                if (!new_weak) g->is_weak = false;
                if (sy->size > g->common_size) g->common_size = sy->size;
                if (sy->value > g->common_align) g->common_align = sy->value;
            }
            continue;
        }
        if (sy->kind == LD_SYM_ABS || sy->kind == LD_SYM_DEF) {
            bool new_weak = (sy->bind == LD_BIND_WEAK);
            bool new_comdat = (sy->kind == LD_SYM_DEF && sy->sec_idx < obj->sec_len &&
                               ((obj->secs[sy->sec_idx].flags & LD_SEC_COMDAT) != 0u));
            bool replace = false;
            if (g->state == LD_G_UNDEF || g->state == LD_G_COMMON || g->state == LD_G_DYLIB) {
                replace = true;
            } else if (g->state == LD_G_DEFINED || g->state == LD_G_ABS) {
                if (g->is_weak && !new_weak) {
                    replace = true;
                } else if (!g->is_weak && !new_weak) {
                    if (new_comdat) {
                        if (!(g->state == LD_G_DEFINED && g->obj_idx == obj_idx && g->sec_idx == sy->sec_idx)) {
                            obj->secs[sy->sec_idx].flags |= LD_SEC_DISCARD;
                        }
                    } else {
                        pir_ld_error(ctx, "duplicate definition of symbol '%s' in '%s' (first in '%s')",
                                     sy->name, obj->path,
                                     g->obj_idx < ctx->obj_len ? ctx->objs[g->obj_idx].path : "<linker>");
                        return false;
                    }
                } else if (new_comdat) {
                    if (!(g->state == LD_G_DEFINED && g->obj_idx == obj_idx && g->sec_idx == sy->sec_idx)) {
                        obj->secs[sy->sec_idx].flags |= LD_SEC_DISCARD;
                    }
                }
            }
            if (replace) {
                free(g->import_name);
                g->import_name = NULL;
                g->dylib_idx   = UINT32_MAX;
                g->state       = (sy->kind == LD_SYM_ABS) ? LD_G_ABS : LD_G_DEFINED;
                g->is_weak     = new_weak;
                g->is_func     = (sy->kind == LD_SYM_DEF) ? sy->is_func : false;
                g->is_tls      = (sy->kind == LD_SYM_DEF) ? sy->is_tls : false;
                g->is_thumb    = (sy->kind == LD_SYM_DEF) ? sy->is_thumb : false;
                g->is_hidden   = sy->is_hidden;
                g->elf_other   = sy->elf_other;
                g->obj_idx     = obj_idx;
                g->sym_idx     = i;
                g->sec_idx     = (sy->kind == LD_SYM_DEF) ? sy->sec_idx : UINT32_MAX;
                g->value       = sy->value;
            }
        }
    }
    return true;
}

bool pir_ld_load_object_buf(PirLdCtx *ctx, const char *path,
                            uint8_t *raw, size_t raw_len, bool owns_raw) {
    PirLdFmt ofmt = LD_FMT_AUTO;
    if (is_elf_magic(raw, raw_len))          ofmt = LD_FMT_ELF;
    else if (is_macho64_magic(raw, raw_len)) ofmt = LD_FMT_MACHO;
    else if (is_coff_magic(raw, raw_len))    ofmt = LD_FMT_PE;
    else {
        pir_ld_error(ctx, "unrecognized object format in '%s'", path);
        if (owns_raw) free(raw);
        return false;
    }

    /* Mach-O dylib passed directly on CLI? */
    if (ofmt == LD_FMT_MACHO && pir_buf_read_u32(raw + 12u, false) == MACHO_MH_DYLIB) {
        bool ok = pir_ld_macho_load_dylib(ctx, path, raw, raw_len);
        if (owns_raw) free(raw);
        return ok;
    }

    if (ctx->fmt == LD_FMT_AUTO) {
        ctx->fmt = ofmt;
    } else if (ctx->fmt != ofmt) {
        pir_ld_error(ctx, "mixed object formats in '%s'", path);
        if (owns_raw) free(raw);
        return false;
    }

    if (ctx->obj_len == ctx->obj_cap) {
        uint32_t nc = ctx->obj_cap ? ctx->obj_cap * 2u : 16u;
        PirLdObj *no = (PirLdObj *)realloc(ctx->objs, (size_t)nc * sizeof(PirLdObj));
        if (!no) abort();
        ctx->objs    = no;
        ctx->obj_cap = nc;
    }
    uint32_t obj_idx = ctx->obj_len++;
    PirLdObj *obj = &ctx->objs[obj_idx];
    memset(obj, 0, sizeof(*obj));
    obj->path     = pir_ld_strdup(path);
    obj->raw      = raw;
    obj->raw_len  = raw_len;
    obj->owns_raw = owns_raw;
    obj->fmt      = ofmt;

    bool ok = false;
    switch (ofmt) {
        case LD_FMT_ELF:   ok = pir_ld_elf_parse_obj(ctx, obj); break;
        case LD_FMT_MACHO: ok = pir_ld_macho_parse_obj(ctx, obj); break;
        case LD_FMT_PE:    ok = pir_ld_pe_parse_obj(ctx, obj); break;
        case LD_FMT_AUTO:  ok = false; break;
    }
    if (!ok) return false;
    return pir_ld_register_obj_symbols(ctx, obj_idx);
}

/* =========================================================================
 * Universal Static Archive (.a / .lib) Reader & Lazy Fixpoint Extractor
 * Supports GNU `/`, `/SYM64/`, `//`, BSD `__.SYMDEF` / `#1/<len>`, and COFF `.lib`.
 * ========================================================================= */

static void ar_add_member(PirLdArchive *ar, uint64_t offset, uint64_t size, const char *name) {
    if (ar->member_len == ar->member_cap) {
        uint32_t nc = ar->member_cap ? ar->member_cap * 2u : 16u;
        PirLdArMember *nm = (PirLdArMember *)realloc(ar->members, (size_t)nc * sizeof(PirLdArMember));
        if (!nm) abort();
        ar->members    = nm;
        ar->member_cap = nc;
    }
    uint32_t idx = ar->member_len++;
    ar->members[idx].offset    = offset;
    ar->members[idx].size      = size;
    ar->members[idx].name      = pir_ld_strdup(name);
    ar->members[idx].extracted = false;
}

static void ar_add_sym(PirLdArchive *ar, const char *name, uint32_t member_idx) {
    if (ar->sym_len == ar->sym_cap) {
        uint32_t nc = ar->sym_cap ? ar->sym_cap * 2u : 64u;
        PirLdArSym *ns = (PirLdArSym *)realloc(ar->syms, (size_t)nc * sizeof(PirLdArSym));
        if (!ns) abort();
        ar->syms    = ns;
        ar->sym_cap = nc;
    }
    uint32_t idx = ar->sym_len++;
    ar->syms[idx].name       = pir_ld_strdup(name);
    ar->syms[idx].member_idx = member_idx;
}

static uint32_t ar_find_member_by_hdr_off(const uint64_t *hdr_offs, uint32_t member_len, uint64_t hdr_off) {
    uint32_t lo = 0u, hi = member_len;
    while (lo < hi) {
        uint32_t mid = lo + (hi - lo) / 2u;
        if (hdr_offs[mid] == hdr_off) return mid;
        if (hdr_offs[mid] < hdr_off) lo = mid + 1u;
        else                         hi = mid;
    }
    return UINT32_MAX;
}

static uint64_t parse_ar_dec(const uint8_t *p, size_t n) {
    uint64_t v = 0u;
    for (size_t i = 0u; i < n; ++i) {
        if (p[i] == ' ' || p[i] == '\0') break;
        if (p[i] >= '0' && p[i] <= '9') {
            uint64_t d = (uint64_t)(p[i] - '0');
            if (v > (UINT64_MAX - d) / 10u) return UINT64_MAX;
            v = v * 10u + d;
        }
    }
    return v;
}

static bool load_archive(PirLdCtx *ctx, const char *path, uint8_t *raw, size_t raw_len) {
    if (ctx->archive_len == ctx->archive_cap) {
        uint32_t nc = ctx->archive_cap ? ctx->archive_cap * 2u : 8u;
        PirLdArchive *na = (PirLdArchive *)realloc(ctx->archives, (size_t)nc * sizeof(PirLdArchive));
        if (!na) abort();
        ctx->archives    = na;
        ctx->archive_cap = nc;
    }
    PirLdArchive *ar = &ctx->archives[ctx->archive_len++];
    memset(ar, 0, sizeof(*ar));
    ar->path    = pir_ld_strdup(path);
    ar->raw     = raw;
    ar->raw_len = raw_len;

    const uint8_t *gnu_longnames = NULL;
    size_t gnu_longnames_len = 0u;
    const uint8_t *symidx_data = NULL;
    size_t symidx_len = 0u;
    int symidx_kind = 0; /* 1=GNU32, 2=GNU64, 3=BSD */

    uint64_t *hdr_offs = NULL;
    uint32_t  hdr_cap  = 0u;

    /* First pass: enumerate archive members and locate special tables */
    size_t pos = 8u;
    while (pir_range_ok(raw_len, (uint64_t)pos, 60u)) {
        const uint8_t *hdr = raw + pos;
        if (hdr[58] != '`' || hdr[59] != '\n') break;
        uint64_t msize = parse_ar_dec(hdr + 48u, 10u);
        size_t data_off = pos + 60u;
        if (!pir_range_ok(raw_len, (uint64_t)data_off, msize)) break;

        char namebuf[256];
        size_t nlen = 16u;
        while (nlen > 0u && hdr[nlen - 1u] == ' ') nlen--;
        memcpy(namebuf, hdr, nlen);
        namebuf[nlen] = '\0';

        size_t actual_off = data_off;
        uint64_t actual_sz = msize;
        bool is_special = false;

        if (strcmp(namebuf, "/") == 0) {
            is_special = true;
            if (symidx_kind == 0) {
                symidx_data = raw + data_off;
                symidx_len  = (size_t)msize;
                symidx_kind = 1;
            }
        } else if (strcmp(namebuf, "/SYM64/") == 0) {
            is_special = true;
            symidx_data = raw + data_off;
            symidx_len  = (size_t)msize;
            symidx_kind = 2;
        } else if (strcmp(namebuf, "//") == 0) {
            is_special = true;
            gnu_longnames     = raw + data_off;
            gnu_longnames_len = (size_t)msize;
        } else if (strncmp(namebuf, "#1/", 3u) == 0) {
            uint64_t ext_len = parse_ar_dec(hdr + 3u, nlen - 3u);
            if (ext_len > msize) {
                pir_ld_error(ctx, "'%s': corrupt BSD archive extended name length", path);
                free(hdr_offs);
                return false;
            }
            size_t copy_n = (ext_len < sizeof(namebuf) - 1u) ? (size_t)ext_len : (sizeof(namebuf) - 1u);
            memcpy(namebuf, raw + data_off, copy_n);
            namebuf[copy_n] = '\0';
            while (copy_n > 0u && namebuf[copy_n - 1u] == '\0') copy_n--;
            actual_off = data_off + (size_t)ext_len;
            actual_sz  = msize - ext_len;
            if (strcmp(namebuf, "__.SYMDEF") == 0 ||
                strcmp(namebuf, "__.SYMDEF SORTED") == 0) {
                is_special  = true;
                symidx_data = raw + actual_off;
                symidx_len  = (size_t)actual_sz;
                symidx_kind = 3;
            }
        } else if (strcmp(namebuf, "__.SYMDEF") == 0 ||
                   strcmp(namebuf, "__.SYMDEF SORTED") == 0) {
            is_special  = true;
            symidx_data = raw + data_off;
            symidx_len  = (size_t)msize;
            symidx_kind = 3;
        } else if (namebuf[0] == '/' && isdigit((unsigned char)namebuf[1]) && gnu_longnames) {
            uint64_t off = parse_ar_dec(hdr + 1u, nlen - 1u);
            if (off < gnu_longnames_len) {
                size_t k = 0u;
                while (off + k < gnu_longnames_len && k + 1u < sizeof(namebuf) &&
                       gnu_longnames[off + k] != '/' && gnu_longnames[off + k] != '\n' &&
                       gnu_longnames[off + k] != '\0') {
                    namebuf[k] = (char)gnu_longnames[off + k];
                    k++;
                }
                namebuf[k] = '\0';
            }
        } else if (nlen > 0u && namebuf[nlen - 1u] == '/') {
            namebuf[nlen - 1u] = '\0';
        }

        if (!is_special) {
            if (ar->member_len == hdr_cap) {
                uint32_t nc = hdr_cap ? hdr_cap * 2u : 16u;
                uint64_t *nh = (uint64_t *)realloc(hdr_offs, (size_t)nc * sizeof(uint64_t));
                if (!nh) abort();
                hdr_offs = nh;
                hdr_cap  = nc;
            }
            hdr_offs[ar->member_len] = (uint64_t)pos;
            ar_add_member(ar, (uint64_t)actual_off, actual_sz, namebuf);
        }

        pos = data_off + (size_t)msize;
        if ((pos & 1u) != 0u && pos < raw_len) pos++;
    }

    /* Decode symbol index if present (strictly bounds-checked, overflow-free) */
    if (symidx_kind == 1 && symidx_len >= 4u) {
        uint32_t nsym = pir_buf_read_u32(symidx_data, true);
        uint64_t tbl_bytes = 0u;
        if (pir_mul_u64_ok((uint64_t)nsym, 4u, &tbl_bytes) &&
            pir_range_ok(symidx_len, 4u, tbl_bytes)) {
            size_t str_pos = (size_t)(4u + tbl_bytes);
            for (uint32_t i = 0u; i < nsym && str_pos < symidx_len; ++i) {
                const void *nul = memchr(symidx_data + str_pos, '\0', symidx_len - str_pos);
                if (!nul) break;
                size_t slen = (size_t)((const uint8_t *)nul - (symidx_data + str_pos));
                uint32_t moff = pir_buf_read_u32(symidx_data + 4u + (size_t)i * 4u, true);
                uint32_t mi = ar_find_member_by_hdr_off(hdr_offs, ar->member_len, (uint64_t)moff);
                if (mi != UINT32_MAX) {
                    char *sn = pir_strtab_dup(symidx_data, symidx_len, str_pos);
                    ar_add_sym(ar, sn, mi);
                    free(sn);
                }
                str_pos += slen + 1u;
            }
        }
    } else if (symidx_kind == 2 && symidx_len >= 8u) {
        uint64_t nsym = pir_buf_read_u64(symidx_data, true);
        uint64_t tbl_bytes = 0u;
        if (pir_mul_u64_ok(nsym, 8u, &tbl_bytes) &&
            pir_range_ok(symidx_len, 8u, tbl_bytes)) {
            size_t str_pos = (size_t)(8u + tbl_bytes);
            for (uint64_t i = 0u; i < nsym && str_pos < symidx_len; ++i) {
                const void *nul = memchr(symidx_data + str_pos, '\0', symidx_len - str_pos);
                if (!nul) break;
                size_t slen = (size_t)((const uint8_t *)nul - (symidx_data + str_pos));
                uint64_t moff = pir_buf_read_u64(symidx_data + 8u + (size_t)i * 8u, true);
                uint32_t mi = ar_find_member_by_hdr_off(hdr_offs, ar->member_len, moff);
                if (mi != UINT32_MAX) {
                    char *sn = pir_strtab_dup(symidx_data, symidx_len, str_pos);
                    ar_add_sym(ar, sn, mi);
                    free(sn);
                }
                str_pos += slen + 1u;
            }
        }
    } else if (symidx_kind == 3 && symidx_len >= 8u) {
        uint32_t tab_bytes = pir_buf_read_u32(symidx_data, false);
        if (pir_range_ok(symidx_len, 4u, (uint64_t)tab_bytes) &&
            pir_range_ok(symidx_len, 4u + (uint64_t)tab_bytes, 4u)) {
            uint32_t str_bytes = pir_buf_read_u32(symidx_data + 4u + (size_t)tab_bytes, false);
            uint64_t str_base = 8u + (uint64_t)tab_bytes;
            if (pir_range_ok(symidx_len, str_base, (uint64_t)str_bytes)) {
                const uint8_t *strtab = symidx_data + (size_t)str_base;
                uint32_t nsym = tab_bytes / 8u;
                for (uint32_t i = 0u; i < nsym; ++i) {
                    uint32_t strx = pir_buf_read_u32(symidx_data + 4u + (size_t)i * 8u, false);
                    uint32_t moff = pir_buf_read_u32(symidx_data + 8u + (size_t)i * 8u, false);
                    if (strx < str_bytes) {
                        uint32_t mi = ar_find_member_by_hdr_off(hdr_offs, ar->member_len, (uint64_t)moff);
                        if (mi != UINT32_MAX) {
                            char *sn = pir_strtab_dup(strtab, (size_t)str_bytes, (size_t)strx);
                            ar_add_sym(ar, sn, mi);
                            free(sn);
                        }
                    }
                }
            }
        }
    }
    free(hdr_offs);

    /* If archive has no symbol index (e.g. `ar rcS`), synthesize one lazily by scanning members */
    if (ar->sym_len == 0u && ar->member_len > 0u) {
        for (uint32_t m = 0u; m < ar->member_len; ++m) {
            if (!pir_range_ok(ar->raw_len, ar->members[m].offset, ar->members[m].size)) continue;
            uint8_t *mraw = ar->raw + ar->members[m].offset;
            size_t   mlen = (size_t)ar->members[m].size;
            PirLdFmt mfmt = LD_FMT_AUTO;
            if (is_elf_magic(mraw, mlen))          mfmt = LD_FMT_ELF;
            else if (is_macho64_magic(mraw, mlen)) mfmt = LD_FMT_MACHO;
            else if (is_coff_magic(mraw, mlen))    mfmt = LD_FMT_PE;
            else continue;

            PirLdCtx probe;
            pir_ld_ctx_init(&probe);
            PirLdObj tmp_obj;
            memset(&tmp_obj, 0, sizeof(tmp_obj));
            tmp_obj.path     = pir_ld_strdup(ar->members[m].name);
            tmp_obj.raw      = mraw;
            tmp_obj.raw_len  = mlen;
            tmp_obj.owns_raw = false;
            tmp_obj.fmt      = mfmt;

            bool parsed = false;
            switch (mfmt) {
                case LD_FMT_ELF:   parsed = pir_ld_elf_parse_obj(&probe, &tmp_obj); break;
                case LD_FMT_MACHO: parsed = pir_ld_macho_parse_obj(&probe, &tmp_obj); break;
                case LD_FMT_PE:    parsed = pir_ld_pe_parse_obj(&probe, &tmp_obj); break;
                case LD_FMT_AUTO:  break;
            }
            if (parsed) {
                if (tmp_obj.is_import_stub && tmp_obj.imp_sym) {
                    ar_add_sym(ar, tmp_obj.imp_sym, m);
                    size_t slen = strlen(tmp_obj.imp_sym);
                    char *impn = (char *)malloc(6u + slen + 1u);
                    if (!impn) abort();
                    memcpy(impn, "__imp_", 6u);
                    memcpy(impn + 6u, tmp_obj.imp_sym, slen + 1u);
                    ar_add_sym(ar, impn, m);
                    free(impn);
                } else {
                    for (uint32_t k = 0u; k < tmp_obj.sym_len; ++k) {
                        const PirLdInSym *sy = &tmp_obj.syms[k];
                        if (!sy->name || sy->name[0] == '\0') continue;
                        if (sy->bind == LD_BIND_LOCAL) continue;
                        if (sy->kind == LD_SYM_DEF || sy->kind == LD_SYM_ABS || sy->kind == LD_SYM_COMMON) {
                            ar_add_sym(ar, sy->name, m);
                        }
                    }
                }
            }
            ld_obj_free(&tmp_obj);
            pir_ld_ctx_destroy(&probe);
        }
    }

    return true;
}

static bool extract_archive_member(PirLdCtx *ctx, PirLdArchive *ar, uint32_t mi) {
    PirLdArMember *m = &ar->members[mi];
    if (m->extracted) return true;
    m->extracted = true;
    if (!pir_range_ok(ar->raw_len, m->offset, m->size)) {
        pir_ld_error(ctx, "'%s(%s)': archive member out of bounds", ar->path, m->name);
        return false;
    }
    size_t plen = strlen(ar->path) + strlen(m->name) + 4u;
    char *mpath = (char *)malloc(plen);
    if (!mpath) abort();
    snprintf(mpath, plen, "%s(%s)", ar->path, m->name);
    bool ok = pir_ld_load_object_buf(ctx, mpath, ar->raw + m->offset, (size_t)m->size, false);
    free(mpath);
    return ok;
}

bool pir_ld_resolve_archives(PirLdCtx *ctx) {
    bool progress = true;
    while (progress) {
        progress = false;
        for (uint32_t ai = 0u; ai < ctx->archive_len; ++ai) {
            PirLdArchive *ar = &ctx->archives[ai];
            if (ar->sym_len > 0u) {
                for (uint32_t si = 0u; si < ar->sym_len; ++si) {
                    uint32_t mi = ar->syms[si].member_idx;
                    if (ar->members[mi].extracted) continue;
                    uint32_t gi = pir_ld_global_find(ctx, ar->syms[si].name);
                    if (gi != UINT32_MAX && ctx->globals[gi].state == LD_G_UNDEF &&
                        ctx->globals[gi].referenced) {
                        if (!extract_archive_member(ctx, ar, mi)) return false;
                        progress = true;
                    }
                }
            } else {
                /* Archive without symbol index: eagerly load all members on first pass */
                for (uint32_t mi = 0u; mi < ar->member_len; ++mi) {
                    if (ar->members[mi].extracted) continue;
                    if (!extract_archive_member(ctx, ar, mi)) return false;
                    progress = true;
                }
            }
        }
    }
    return true;
}

bool pir_ld_resolve_dylib_symbols(PirLdCtx *ctx) {
    /* Register explicit --dll-import=dll:sym entries first */
    for (uint32_t i = 0u; i < ctx->dll_import_len; ++i) {
        uint32_t didx = pir_ld_add_dylib(ctx, ctx->dll_imports[i].dll_name, 0u, 0u);
        pir_ld_add_dylib_export(ctx, ctx->dll_imports[i].sym_name, didx, 0u, false, false);
        size_t slen = strlen(ctx->dll_imports[i].sym_name);
        char *imp_n = (char *)malloc(6u + slen + 1u);
        if (!imp_n) abort();
        memcpy(imp_n, "__imp_", 6u);
        memcpy(imp_n + 6u, ctx->dll_imports[i].sym_name, slen + 1u);
        pir_ld_add_dylib_export(ctx, imp_n, didx, 0u, false, true);
        free(imp_n);
    }

    for (uint32_t i = 0u; i < ctx->global_len; ++i) {
        PirLdGlobal *g = &ctx->globals[i];
        if (g->state != LD_G_UNDEF) continue;
        const PirLdDylibExport *ex = pir_ld_find_dylib_export(ctx, g->name);
        if (ex) {
            g->state          = LD_G_DYLIB;
            g->dylib_idx      = ex->dylib_idx;
            g->import_hint    = ex->hint;
            g->import_by_ord  = ex->by_ordinal;
            g->import_is_data = ex->is_data;
            if (strncmp(g->name, "__imp_", 6u) == 0) {
                g->import_name = pir_ld_strdup(g->name + 6u);
            } else {
                g->import_name = pir_ld_strdup(g->name);
            }
            ctx->dylibs[ex->dylib_idx].used = true;
        }
    }
    return true;
}

/* =========================================================================
 * Input File & Library Discovery
 * ========================================================================= */

static bool load_input_file(PirLdCtx *ctx, const char *path) {
    size_t len = 0u;
    uint8_t *raw = pir_obj_read_file(path, &len);
    if (!raw) {
        pir_ld_error(ctx, "cannot open input file '%s'", path);
        return false;
    }
    if (is_ar_magic(raw, len)) {
        return load_archive(ctx, path, raw, len);
    }
    if (is_tbd_magic(raw, len)) {
        bool ok = pir_ld_macho_load_tbd(ctx, path, raw, len);
        free(raw);
        return ok;
    }
    return pir_ld_load_object_buf(ctx, path, raw, len, true);
}

static bool try_load_lib_in_dir(PirLdCtx *ctx, const char *dir, const char *name) {
    const char *exts[4];
    size_t nexts = 0u;
    if (ctx->fmt == LD_FMT_MACHO) {
        exts[nexts++] = ".tbd";
        exts[nexts++] = ".dylib";
        exts[nexts++] = ".a";
    } else if (ctx->fmt == LD_FMT_PE) {
        exts[nexts++] = ".lib";
        exts[nexts++] = ".a";
    } else {
        exts[nexts++] = ".a";
    }
    for (size_t e = 0u; e < nexts; ++e) {
        size_t need = strlen(dir) + strlen(name) + 16u;
        char *cand = (char *)malloc(need);
        if (!cand) abort();
        if (ctx->fmt == LD_FMT_PE && strcmp(exts[e], ".lib") == 0) {
            snprintf(cand, need, "%s/%s.lib", dir, name);
        } else {
            snprintf(cand, need, "%s/lib%s%s", dir, name, exts[e]);
        }
        if (access(cand, R_OK) == 0) {
            bool ok = load_input_file(ctx, cand);
            free(cand);
            return ok;
        }
        free(cand);
    }
    return false;
}

static const char *detect_macos_sdk(const PirLdCtx *ctx) {
    if (ctx->syslibroot && ctx->syslibroot[0]) return ctx->syslibroot;
    const char *env_sdk = getenv("SDKROOT");
    if (env_sdk && env_sdk[0] && access(env_sdk, R_OK) == 0) return env_sdk;
    static const char *const CANDS[] = {
        "/Applications/Xcode.app/Contents/Developer/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk",
        "/Library/Developer/CommandLineTools/SDKs/MacOSX.sdk",
    };
    for (size_t i = 0u; i < sizeof(CANDS) / sizeof(CANDS[0]); ++i) {
        if (access(CANDS[i], R_OK) == 0) return CANDS[i];
    }
    return NULL;
}

static bool load_requested_libs(PirLdCtx *ctx) {
    const char *sdk = (ctx->fmt == LD_FMT_MACHO) ? detect_macos_sdk(ctx) : NULL;
    bool loaded_sys = false;
    for (uint32_t i = 0u; i < ctx->lib_len; ++i) {
        const char *lib = ctx->libs[i];
        bool found = false;
        for (uint32_t d = 0u; d < ctx->lib_dir_len && !found; ++d) {
            found = try_load_lib_in_dir(ctx, ctx->lib_dirs[d], lib);
        }
        if (!found && sdk) {
            size_t need = strlen(sdk) + 16u;
            char *usrlib = (char *)malloc(need);
            if (!usrlib) abort();
            snprintf(usrlib, need, "%s/usr/lib", sdk);
            found = try_load_lib_in_dir(ctx, usrlib, lib);
            free(usrlib);
        }
        if (found && (strcmp(lib, "System") == 0 || strcmp(lib, "c") == 0 ||
                      strcmp(lib, "m") == 0 || strcmp(lib, "pthread") == 0)) {
            loaded_sys = true;
        }
        if (!found) {
            /* On macOS, -lm / -lpthread / -lc are all re-exported by libSystem */
            if (ctx->fmt == LD_FMT_MACHO &&
                (strcmp(lib, "m") == 0 || strcmp(lib, "pthread") == 0 || strcmp(lib, "c") == 0)) {
                continue;
            }
            pir_ld_error(ctx, "cannot find library '-l%s'", lib);
            return false;
        }
    }
    /* On macOS Mach-O, always load libSystem.tbd if available so _printf/_malloc/dyld_stub_binder resolve */
    if (ctx->fmt == LD_FMT_MACHO && !loaded_sys && sdk) {
        size_t need = strlen(sdk) + 32u;
        char *systbd = (char *)malloc(need);
        if (!systbd) abort();
        snprintf(systbd, need, "%s/usr/lib/libSystem.B.tbd", sdk);
        if (access(systbd, R_OK) == 0) {
            (void)load_input_file(ctx, systbd);
        }
        free(systbd);
    }
    return true;
}

static bool pe_subsystem_is_efi(uint16_t subsys) {
    return subsys >= PE_SUBSYSTEM_EFI_APPLICATION && subsys <= PE_SUBSYSTEM_EFI_ROM;
}

static bool ld_streq_ci(const char *a, const char *b) {
    while (*a && *b) {
        if (tolower((unsigned char)*a) != tolower((unsigned char)*b)) return false;
        a++;
        b++;
    }
    return *a == '\0' && *b == '\0';
}

static bool parse_pe_subsystem(const char *s, uint16_t *out) {
    if (!s || !s[0]) return false;
    char buf[64];
    const char *comma = strchr(s, ',');
    size_t len = comma ? (size_t)(comma - s) : strlen(s);
    if (len == 0u || len >= sizeof(buf)) return false;
    memcpy(buf, s, len);
    buf[len] = '\0';

    if (ld_streq_ci(buf, "gui") || ld_streq_ci(buf, "windows")) {
        *out = PE_SUBSYSTEM_WINDOWS_GUI;
        return true;
    }
    if (ld_streq_ci(buf, "cui") || ld_streq_ci(buf, "console")) {
        *out = PE_SUBSYSTEM_WINDOWS_CUI;
        return true;
    }
    if (ld_streq_ci(buf, "efi_application") || ld_streq_ci(buf, "efi-application") ||
        ld_streq_ci(buf, "efi_app") || ld_streq_ci(buf, "efi-app")) {
        *out = PE_SUBSYSTEM_EFI_APPLICATION;
        return true;
    }
    if (ld_streq_ci(buf, "efi_boot_service_driver") || ld_streq_ci(buf, "efi-boot-service-driver")) {
        *out = PE_SUBSYSTEM_EFI_BOOT_SERVICE_DRIVER;
        return true;
    }
    if (ld_streq_ci(buf, "efi_runtime_driver") || ld_streq_ci(buf, "efi-runtime-driver")) {
        *out = PE_SUBSYSTEM_EFI_RUNTIME_DRIVER;
        return true;
    }
    if (ld_streq_ci(buf, "efi_rom") || ld_streq_ci(buf, "efi-rom")) {
        *out = PE_SUBSYSTEM_EFI_ROM;
        return true;
    }
    return false;
}

static bool is_gc_root_section(const PirLdCtx *ctx, const PirLdObj *obj, const PirLdInSec *s) {
    if ((s->flags & LD_SEC_ALLOC) == 0u || (s->flags & LD_SEC_DISCARD)) return false;
    if (s->flags & (LD_SEC_INIT_ARRAY | LD_SEC_FINI_ARRAY | LD_SEC_TLS | LD_SEC_TLV_VARS)) return true;
    if (obj->fmt == LD_FMT_MACHO && ((s->fmt_flags & MACHO_S_ATTR_NO_DEAD_STRIP) != 0u)) return true;
    const char *n = s->name;
    if (!n) return false;
    if (ctx->script && pir_ld_script_sec_is_kept(ctx->script, n)) return true;
    return strcmp(n, ".text.boot") == 0 ||
           strcmp(n, ".vectors") == 0 ||
           strcmp(n, ".isr_vector") == 0 ||
           strcmp(n, ".multiboot") == 0 ||
           strcmp(n, ".text.vectors") == 0 ||
           strncmp(n, ".text.startup", 13u) == 0 ||
           strcmp(n, ".init") == 0 ||
           strcmp(n, ".fini") == 0 ||
           strncmp(n, ".init_array", 11u) == 0 ||
           strncmp(n, ".fini_array", 11u) == 0 ||
           strncmp(n, ".preinit_array", 14u) == 0 ||
           strncmp(n, ".ctors", 6u) == 0 ||
           strncmp(n, ".dtors", 6u) == 0 ||
           strncmp(n, ".note", 5u) == 0;
}

void pir_ld_gc_sections(PirLdCtx *ctx) {
    if (!ctx->gc_sections || ctx->obj_len == 0u) return;

    uint32_t *sec_base = (uint32_t *)malloc((size_t)(ctx->obj_len + 1u) * sizeof(uint32_t));
    if (!sec_base) abort();
    uint32_t total = 0u;
    for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
        sec_base[oi] = total;
        total += ctx->objs[oi].sec_len;
    }
    sec_base[ctx->obj_len] = total;
    if (total == 0u) {
        free(sec_base);
        return;
    }

    uint8_t  *live = (uint8_t *)calloc((size_t)total, 1u);
    uint32_t *q_oi = (uint32_t *)malloc((size_t)total * sizeof(uint32_t));
    uint32_t *q_si = (uint32_t *)malloc((size_t)total * sizeof(uint32_t));
    if (!live || !q_oi || !q_si) abort();
    uint32_t q_head = 0u, q_tail = 0u;

    /* Helper macro to mark a section live and enqueue it */
#define GC_MARK(OI_, SI_) do {                                                        \
    uint32_t _oi = (OI_), _si = (SI_);                                                \
    if (_oi < ctx->obj_len && _si < ctx->objs[_oi].sec_len) {                         \
        const PirLdInSec *_s = &ctx->objs[_oi].secs[_si];                             \
        uint32_t _idx = sec_base[_oi] + _si;                                          \
        if ((_s->flags & LD_SEC_ALLOC) && !(_s->flags & LD_SEC_DISCARD) && !live[_idx]) { \
            live[_idx] = 1u;                                                          \
            q_oi[q_tail] = _oi;                                                       \
            q_si[q_tail] = _si;                                                       \
            q_tail++;                                                                 \
        }                                                                             \
    }                                                                                 \
} while (0)

    /* Seed format-aware entry symbol(s) */
    if (ctx->entry_name) {
        uint32_t egi = pir_ld_global_find(ctx, ctx->entry_name);
        if (egi == UINT32_MAX && ctx->fmt == LD_FMT_MACHO && ctx->entry_name[0] != '_') {
            size_t elen = strlen(ctx->entry_name);
            char *tmp = (char *)malloc(elen + 2u);
            if (!tmp) abort();
            tmp[0] = '_';
            memcpy(tmp + 1u, ctx->entry_name, elen + 1u);
            egi = pir_ld_global_find(ctx, tmp);
            free(tmp);
        }
        if (egi != UINT32_MAX && ctx->globals[egi].state == LD_G_DEFINED) {
            GC_MARK(ctx->globals[egi].obj_idx, ctx->globals[egi].sec_idx);
        }
    } else if (ctx->fmt == LD_FMT_MACHO) {
        uint32_t egi = pir_ld_global_find(ctx, "_main");
        if (egi != UINT32_MAX && ctx->globals[egi].state == LD_G_DEFINED) {
            GC_MARK(ctx->globals[egi].obj_idx, ctx->globals[egi].sec_idx);
        }
    } else if (ctx->fmt == LD_FMT_PE) {
        static const char *const PE_ENTRIES[]  = { "mainCRTStartup", "main", "_start", "WinMainCRTStartup" };
        static const char *const EFI_ENTRIES[] = { "efi_main", "EfiMain", "_start", "main" };
        const char *const *entries = pe_subsystem_is_efi(ctx->pe_subsystem) ? EFI_ENTRIES : PE_ENTRIES;
        for (size_t k = 0u; k < 4u; ++k) {
            uint32_t egi = pir_ld_global_find(ctx, entries[k]);
            if (egi != UINT32_MAX && ctx->globals[egi].state == LD_G_DEFINED) {
                GC_MARK(ctx->globals[egi].obj_idx, ctx->globals[egi].sec_idx);
                break;
            }
        }
    } else {
        uint32_t egi = pir_ld_global_find(ctx, "_start");
        if (egi != UINT32_MAX && ctx->globals[egi].state == LD_G_DEFINED) {
            GC_MARK(ctx->globals[egi].obj_idx, ctx->globals[egi].sec_idx);
        } else {
            uint32_t mgi = pir_ld_global_find(ctx, "main");
            if (mgi != UINT32_MAX && ctx->globals[mgi].state == LD_G_DEFINED) {
                GC_MARK(ctx->globals[mgi].obj_idx, ctx->globals[mgi].sec_idx);
            }
        }
    }

    /* Seed root sections (startup, vectors, init/fini arrays, TLS, KEEP(...)) */
    for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
        const PirLdObj *o = &ctx->objs[oi];
        for (uint32_t si = 0u; si < o->sec_len; ++si) {
            if (is_gc_root_section(ctx, o, &o->secs[si])) {
                GC_MARK(oi, si);
            }
        }
    }

    /* If nothing was seeded (e.g. unusual test object), abort GC to avoid emptying image */
    if (q_tail > 0u) {
        while (q_head < q_tail) {
            uint32_t oi = q_oi[q_head];
            uint32_t si = q_si[q_head];
            q_head++;
            const PirLdObj *o = &ctx->objs[oi];
            const PirLdInSec *s = &o->secs[si];
            for (uint32_t ri = 0u; ri < s->reloc_len; ++ri) {
                const PirLdReloc *r = &s->relocs[ri];
                if (o->fmt == LD_FMT_MACHO) {
                    if (ctx->macho_cputype == MACHO_CPU_TYPE_ARM64 && r->type == ARM64_RELOC_ADDEND) {
                        continue;
                    }
                    if (!r->is_extern) {
                        if (r->sym_idx >= 1u && r->sym_idx <= o->sec_len) {
                            GC_MARK(oi, r->sym_idx - 1u);
                        }
                        continue;
                    }
                }
                uint32_t sym_idx = r->sym_idx;
                if (sym_idx >= o->sym_len) continue;
                const PirLdInSym *sy = &o->syms[sym_idx];
                if (sy->global_idx != UINT32_MAX) {
                    const PirLdGlobal *g = &ctx->globals[sy->global_idx];
                    if (g->state == LD_G_DEFINED) {
                        GC_MARK(g->obj_idx, g->sec_idx);
                    }
                } else if (sy->sec_idx < o->sec_len) {
                    GC_MARK(oi, sy->sec_idx);
                }
            }
        }

        /* Sweep unreachable allocatable sections */
        for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
            PirLdObj *o = &ctx->objs[oi];
            for (uint32_t si = 0u; si < o->sec_len; ++si) {
                PirLdInSec *s = &o->secs[si];
                if ((s->flags & LD_SEC_ALLOC) && !live[sec_base[oi] + si]) {
                    s->flags |= LD_SEC_DISCARD;
                }
            }
        }
    }

#undef GC_MARK
    free(q_si);
    free(q_oi);
    free(live);
    free(sec_base);
}

/* =========================================================================
 * Top-Level Link Driver & CLI Argument Parser
 * ========================================================================= */

static bool archive_has_sym(const PirLdCtx *ctx, const char *name) {
    for (uint32_t ai = 0u; ai < ctx->archive_len; ++ai) {
        const PirLdArchive *ar = &ctx->archives[ai];
        for (uint32_t si = 0u; si < ar->sym_len; ++si) {
            if (strcmp(ar->syms[si].name, name) == 0) return true;
        }
    }
    return false;
}

static void seed_entry_for_archives(PirLdCtx *ctx) {
    if (ctx->archive_len == 0u) return;
    if (ctx->entry_name) {
        uint32_t gi = pir_ld_global_find(ctx, ctx->entry_name);
        if (gi == UINT32_MAX || ctx->globals[gi].state == LD_G_UNDEF) {
            if (archive_has_sym(ctx, ctx->entry_name)) {
                gi = pir_ld_global_get_or_add(ctx, ctx->entry_name);
                ctx->globals[gi].referenced = true;
                return;
            }
            if ((ctx->fmt == LD_FMT_MACHO || ctx->fmt == LD_FMT_AUTO) && ctx->entry_name[0] != '_') {
                size_t elen = strlen(ctx->entry_name);
                char *tmp = (char *)malloc(elen + 2u);
                if (!tmp) abort();
                tmp[0] = '_';
                memcpy(tmp + 1u, ctx->entry_name, elen + 1u);
                if (archive_has_sym(ctx, tmp)) {
                    uint32_t ugi = pir_ld_global_get_or_add(ctx, tmp);
                    if (ctx->globals[ugi].state == LD_G_UNDEF) ctx->globals[ugi].referenced = true;
                }
                free(tmp);
            }
        }
        return;
    }

    const char *cands[6];
    size_t ncands = 0u;
    if (ctx->fmt == LD_FMT_MACHO) {
        cands[ncands++] = "_main";
    } else if (ctx->fmt == LD_FMT_PE || pe_subsystem_is_efi(ctx->pe_subsystem)) {
        if (pe_subsystem_is_efi(ctx->pe_subsystem)) {
            cands[ncands++] = "efi_main";
            cands[ncands++] = "EfiMain";
            cands[ncands++] = "_start";
            cands[ncands++] = "main";
        } else {
            cands[ncands++] = "mainCRTStartup";
            cands[ncands++] = "main";
            cands[ncands++] = "_start";
            cands[ncands++] = "WinMainCRTStartup";
        }
    } else if (ctx->fmt == LD_FMT_ELF) {
        cands[ncands++] = "_start";
        cands[ncands++] = "main";
    } else {
        cands[ncands++] = "_start";
        cands[ncands++] = "_main";
        cands[ncands++] = "mainCRTStartup";
        cands[ncands++] = "main";
    }
    for (size_t i = 0u; i < ncands; ++i) {
        uint32_t gi = pir_ld_global_find(ctx, cands[i]);
        if (gi != UINT32_MAX && ctx->globals[gi].state != LD_G_UNDEF) return;
        if (archive_has_sym(ctx, cands[i])) {
            gi = pir_ld_global_get_or_add(ctx, cands[i]);
            ctx->globals[gi].referenced = true;
            return;
        }
    }
}

bool pir_ld_run(PirLdCtx *ctx) {
    if (!ctx->output_path) {
        ctx->output_path = pir_ld_strdup("a.out");
    }
    if (ctx->input_len == 0u) {
        pir_ld_error(ctx, "no input files");
        return false;
    }

    if (ctx->script_path) {
        ctx->script = pir_ld_script_parse(ctx, ctx->script_path);
        if (!ctx->script) return false;
        if (!ctx->entry_name) {
            const char *se = pir_ld_script_entry_name(ctx->script);
            if (se) ctx->entry_name = pir_ld_strdup(se);
        }
    }

    for (uint32_t i = 0u; i < ctx->input_len; ++i) {
        if (!load_input_file(ctx, ctx->input_paths[i])) return false;
    }

    if (!load_requested_libs(ctx)) return false;
    seed_entry_for_archives(ctx);
    if (!pir_ld_resolve_archives(ctx)) return false;
    if (!pir_ld_resolve_dylib_symbols(ctx)) return false;

    if (ctx->obj_len == 0u) {
        pir_ld_error(ctx, "no object files loaded");
        return false;
    }

    switch (ctx->fmt) {
        case LD_FMT_ELF:   return pir_ld_elf_link(ctx);
        case LD_FMT_MACHO: return pir_ld_macho_link(ctx);
        case LD_FMT_PE:    return pir_ld_pe_link(ctx);
        case LD_FMT_AUTO:
            pir_ld_error(ctx, "could not determine output object format");
            return false;
    }
    return false;
}

static void print_ld_usage(void) {
    fprintf(stderr,
            "Usage: pirld [options] <inputs...> -o <output>\n"
            "  -o <file>                 Output executable/image path (also /OUT:<file>)\n"
            "  -T <script.ld>            GNU ld linker script (ELF)\n"
            "  -e <sym> | --entry=<sym>  Entry point symbol (also /ENTRY:<sym>)\n"
            "  -L <dir>                  Add library search directory\n"
            "  -l <name>                 Link static/dynamic library\n"
            "  -m <emulation>            ELF emulation hint (accepted for GNU ld compatibility)\n"
            "  --oformat=binary          Emit flat raw binary image (ELF)\n"
            "  --base=<addr>             Override base virtual address (hex or dec)\n"
            "  --format=elf|macho|pe     Force output format (default: auto-detect)\n"
            "  -arch <arm64|x86_64>      Mach-O architecture hint\n"
            "  -syslibroot <sdk>         macOS SDK root for .tbd/.dylib resolution\n"
            "  -subsystem <console|gui>  PE32+ subsystem (also /SUBSYSTEM:CONSOLE|WINDOWS)\n"
            "  --dll-import=<dll>:<sym>  Declare Windows DLL symbol import (PE32+)\n"
            "  --allow-undef             Allow unresolved undefined symbols (resolve to 0)\n"
            "  --version                 Print version\n");
}

static bool parse_u64_arg(const char *s, uint64_t *out) {
    if (!s || !s[0]) return false;
    char *end = NULL;
    unsigned long long v = strtoull(s, &end, 0);
    if (!end || *end != '\0') return false;
    *out = (uint64_t)v;
    return true;
}

int pir_ld_main_argv(int argc, char **argv) {
    PirLdCtx ctx;
    pir_ld_ctx_init(&ctx);

    for (int i = 1; i < argc; ++i) {
        const char *arg = argv[i];
        if (strcmp(arg, "--version") == 0 || strcmp(arg, "-V") == 0) {
            printf("pirld 1.1.0 (PIR Universal Linker: ELF32/64, Mach-O 64, PE32+)\n");
            pir_ld_ctx_destroy(&ctx);
            return 0;
        } else if (strcmp(arg, "--help") == 0 || strcmp(arg, "-h") == 0) {
            print_ld_usage();
            pir_ld_ctx_destroy(&ctx);
            return 0;
        } else if (strcmp(arg, "-o") == 0) {
            if (i + 1 >= argc) { pir_ld_error(&ctx, "'-o' requires a path"); goto fail; }
            free(ctx.output_path);
            ctx.output_path = pir_ld_strdup(argv[++i]);
        } else if (strncmp(arg, "/OUT:", 5u) == 0 || strncmp(arg, "/out:", 5u) == 0) {
            free(ctx.output_path);
            ctx.output_path = pir_ld_strdup(arg + 5);
        } else if (strcmp(arg, "-T") == 0) {
            if (i + 1 >= argc) { pir_ld_error(&ctx, "'-T' requires a script path"); goto fail; }
            free(ctx.script_path);
            ctx.script_path = pir_ld_strdup(argv[++i]);
        } else if (strncmp(arg, "-T", 2u) == 0 && arg[2] != '\0' &&
                   strncmp(arg, "-Ttext", 6u) != 0) {
            free(ctx.script_path);
            ctx.script_path = pir_ld_strdup(arg + 2);
        } else if (strcmp(arg, "-e") == 0 || strcmp(arg, "--entry") == 0) {
            if (i + 1 >= argc) { pir_ld_error(&ctx, "'-e' requires a symbol"); goto fail; }
            free(ctx.entry_name);
            ctx.entry_name = pir_ld_strdup(argv[++i]);
        } else if (strncmp(arg, "--entry=", 8u) == 0) {
            free(ctx.entry_name);
            ctx.entry_name = pir_ld_strdup(arg + 8);
        } else if (strncmp(arg, "/ENTRY:", 7u) == 0 || strncmp(arg, "/entry:", 7u) == 0) {
            free(ctx.entry_name);
            ctx.entry_name = pir_ld_strdup(arg + 7);
        } else if (strcmp(arg, "-L") == 0) {
            if (i + 1 >= argc) { pir_ld_error(&ctx, "'-L' requires a directory"); goto fail; }
            strvec_push(&ctx.lib_dirs, &ctx.lib_dir_len, &ctx.lib_dir_cap, argv[++i]);
        } else if (strncmp(arg, "-L", 2u) == 0 && arg[2] != '\0') {
            strvec_push(&ctx.lib_dirs, &ctx.lib_dir_len, &ctx.lib_dir_cap, arg + 2);
        } else if (strncmp(arg, "/LIBPATH:", 9u) == 0 || strncmp(arg, "/libpath:", 9u) == 0) {
            strvec_push(&ctx.lib_dirs, &ctx.lib_dir_len, &ctx.lib_dir_cap, arg + 9);
        } else if (strcmp(arg, "-l") == 0) {
            if (i + 1 >= argc) { pir_ld_error(&ctx, "'-l' requires a library name"); goto fail; }
            strvec_push(&ctx.libs, &ctx.lib_len, &ctx.lib_cap, argv[++i]);
        } else if (strncmp(arg, "-l", 2u) == 0 && arg[2] != '\0') {
            strvec_push(&ctx.libs, &ctx.lib_len, &ctx.lib_cap, arg + 2);
        } else if (strcmp(arg, "-m") == 0) {
            if (i + 1 >= argc) { pir_ld_error(&ctx, "'-m' requires an emulation"); goto fail; }
            free(ctx.emulation);
            ctx.emulation = pir_ld_strdup(argv[++i]);
        } else if (strcmp(arg, "-arch") == 0) {
            if (i + 1 >= argc) { pir_ld_error(&ctx, "'-arch' requires an arch name"); goto fail; }
            free(ctx.arch_name);
            ctx.arch_name = pir_ld_strdup(argv[++i]);
        } else if (strcmp(arg, "-syslibroot") == 0) {
            if (i + 1 >= argc) { pir_ld_error(&ctx, "'-syslibroot' requires a path"); goto fail; }
            free(ctx.syslibroot);
            ctx.syslibroot = pir_ld_strdup(argv[++i]);
        } else if (strcmp(arg, "--oformat=binary") == 0) {
            ctx.oformat = LD_OFORMAT_BINARY;
        } else if (strcmp(arg, "--oformat") == 0 && i + 1 < argc) {
            const char *of = argv[++i];
            if (strcmp(of, "binary") == 0) ctx.oformat = LD_OFORMAT_BINARY;
        } else if (strncmp(arg, "--base=", 7u) == 0) {
            if (!parse_u64_arg(arg + 7, &ctx.base_addr)) {
                pir_ld_error(&ctx, "invalid --base value '%s'", arg + 7);
                goto fail;
            }
            ctx.has_base_addr = true;
        } else if (strcmp(arg, "-Ttext") == 0 && i + 1 < argc) {
            if (!parse_u64_arg(argv[++i], &ctx.base_addr)) {
                pir_ld_error(&ctx, "invalid -Ttext address");
                goto fail;
            }
            ctx.has_base_addr = true;
        } else if (strncmp(arg, "-Ttext=", 7u) == 0) {
            if (!parse_u64_arg(arg + 7, &ctx.base_addr)) {
                pir_ld_error(&ctx, "invalid -Ttext= address '%s'", arg + 7);
                goto fail;
            }
            ctx.has_base_addr = true;
        } else if (strncmp(arg, "--format=", 9u) == 0) {
            const char *f = arg + 9;
            if (strcmp(f, "elf") == 0)        ctx.fmt = LD_FMT_ELF;
            else if (strcmp(f, "macho") == 0) ctx.fmt = LD_FMT_MACHO;
            else if (strcmp(f, "pe") == 0)    ctx.fmt = LD_FMT_PE;
            else { pir_ld_error(&ctx, "unknown format '%s'", f); goto fail; }
        } else if (strcmp(arg, "-subsystem") == 0 && i + 1 < argc) {
            const char *s = argv[++i];
            if (!parse_pe_subsystem(s, &ctx.pe_subsystem)) {
                pir_ld_error(&ctx, "unknown PE subsystem '%s'", s);
                goto fail;
            }
        } else if (strncmp(arg, "-subsystem=", 11u) == 0 || strncmp(arg, "--subsystem=", 12u) == 0) {
            const char *s = strchr(arg, '=') + 1;
            if (!parse_pe_subsystem(s, &ctx.pe_subsystem)) {
                pir_ld_error(&ctx, "unknown PE subsystem '%s'", s);
                goto fail;
            }
        } else if (strncmp(arg, "/SUBSYSTEM:", 11u) == 0 || strncmp(arg, "/subsystem:", 11u) == 0) {
            const char *s = arg + 11;
            if (!parse_pe_subsystem(s, &ctx.pe_subsystem)) {
                pir_ld_error(&ctx, "unknown PE subsystem '%s'", s);
                goto fail;
            }
        } else if (strncmp(arg, "--dll-import=", 13u) == 0) {
            const char *spec = arg + 13;
            const char *colon = strchr(spec, ':');
            if (!colon || colon == spec || colon[1] == '\0') {
                pir_ld_error(&ctx, "invalid --dll-import='%s' (expected dll:symbol)", spec);
                goto fail;
            }
            if (ctx.dll_import_len == ctx.dll_import_cap) {
                uint32_t nc = ctx.dll_import_cap ? ctx.dll_import_cap * 2u : 8u;
                ctx.dll_imports = (PirLdDllImportSpec *)realloc(
                    ctx.dll_imports, (size_t)nc * sizeof(PirLdDllImportSpec));
                if (!ctx.dll_imports) abort();
                ctx.dll_import_cap = nc;
            }
            ctx.dll_imports[ctx.dll_import_len].dll_name = pir_ld_strndup(spec, (size_t)(colon - spec));
            ctx.dll_imports[ctx.dll_import_len].sym_name = pir_ld_strdup(colon + 1);
            ctx.dll_import_len++;
        } else if (strcmp(arg, "--allow-undef") == 0 || strcmp(arg, "--allow-shlib-undefined") == 0) {
            ctx.allow_undef = true;
        } else if (strcmp(arg, "-v") == 0 || strcmp(arg, "--verbose") == 0) {
            ctx.verbose = true;
        } else if (strcmp(arg, "--gc-sections") == 0 || strcmp(arg, "-dead_strip") == 0) {
            ctx.gc_sections = true;
        } else if (strncmp(arg, "--wrap=", 7u) == 0) {
            if (arg[7] == '\0') { pir_ld_error(&ctx, "'--wrap=' requires a symbol"); goto fail; }
            strvec_push(&ctx.wrap_syms, &ctx.wrap_len, &ctx.wrap_cap, arg + 7);
        } else if (strcmp(arg, "--wrap") == 0) {
            if (i + 1 >= argc) { pir_ld_error(&ctx, "'--wrap' requires a symbol"); goto fail; }
            strvec_push(&ctx.wrap_syms, &ctx.wrap_len, &ctx.wrap_cap, argv[++i]);
        } else if (strcmp(arg, "-static") == 0 || strcmp(arg, "-Bstatic") == 0 ||
                   strcmp(arg, "--no-relax") == 0 ||
                   strcmp(arg, "-nostdlib") == 0 || strcmp(arg, "-s") == 0 ||
                   strcmp(arg, "--strip-all") == 0 || strcmp(arg, "--build-id=none") == 0 ||
                   strcmp(arg, "-pie") == 0 || strcmp(arg, "-no-pie") == 0 ||
                   strcmp(arg, "/NOLOGO") == 0 ||
                   strcmp(arg, "/nologo") == 0) {
            /* Accepted benign compatibility flags */
        } else if (strcmp(arg, "-platform_version") == 0 && i + 3 < argc) {
            i += 3; /* platform minos sdk */
        } else if (arg[0] == '-' && arg[1] != '\0') {
            pir_ld_error(&ctx, "unknown option '%s'", arg);
            goto fail;
        } else {
            strvec_push(&ctx.input_paths, &ctx.input_len, &ctx.input_cap, arg);
        }
    }

    bool ok = pir_ld_run(&ctx);
    pir_ld_ctx_destroy(&ctx);
    return ok ? 0 : 1;

fail:
    pir_ld_ctx_destroy(&ctx);
    return 1;
}
