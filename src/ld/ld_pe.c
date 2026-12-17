/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * PE32+ / COFF 64-bit Linker Plugin (Windows x86-64 & ARM64):
 *   - Reads COFF .obj files (extended relocs, weak externals, $-grouped sections)
 *     and COFF short import library members (.lib)
 *   - Synthesizes .idata (Import Directory, ILT, IAT, Hint/Name table) & call stubs
 *   - Synthesizes .reloc (DIR64 base relocations for ASLR) & .tls directory (_tls_index)
 *   - Resolves AMD64 & ARM64 COFF relocations and emits valid PE32+ .exe executables
 */

#include "ld/ld.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * COFF Object & Short Import Descriptor Parser
 * ========================================================================= */

static bool parse_coff_short_import(PirLdCtx *ctx, PirLdObj *obj) {
    const uint8_t *raw = obj->raw;
    size_t len = obj->raw_len;
    if (len < 20u) return false;
    uint16_t machine = pir_buf_read_u16(raw + 6u, false);
    uint16_t ord_hint = pir_buf_read_u16(raw + 16u, false);
    uint16_t flags    = pir_buf_read_u16(raw + 18u, false);
    uint16_t imp_type = flags & 3u;           /* 0=CODE, 1=DATA, 2=CONST */
    uint16_t name_ty  = (flags >> 2u) & 7u;   /* 0=ORDINAL, 1=NAME, 2=NO_PREFIX, 3=UNDECORATE */

    if (machine != COFF_MACHINE_AMD64 && machine != COFF_MACHINE_ARM64) {
        pir_ld_error(ctx, "'%s': unsupported COFF import machine 0x%04x", obj->path, machine);
        return false;
    }
    if (ctx->coff_machine == 0u) {
        ctx->is_64        = true;
        ctx->is_be        = false;
        ctx->coff_machine = machine;
    }

    const char *p = (const char *)(raw + 20u);
    const char *end = (const char *)(raw + len);
    const char *sym_start = p;
    while (p < end && *p != '\0') p++;
    if (p >= end) return false;
    size_t sym_len = (size_t)(p - sym_start);
    p++;
    const char *dll_start = p;
    while (p < end && *p != '\0') p++;
    size_t dll_len = (size_t)(p - dll_start);

    obj->is_import_stub = true;
    obj->imp_sym        = pir_ld_strndup(sym_start, sym_len);
    obj->imp_dll        = pir_ld_strndup(dll_start, dll_len);
    obj->imp_hint       = ord_hint;
    obj->imp_by_ordinal = (name_ty == 0u);
    obj->imp_is_data    = (imp_type != 0u);

    /* Compute exported DLL symbol name according to NameType */
    const char *ext = obj->imp_sym;
    if ((name_ty == 2u || name_ty == 3u) && (ext[0] == '?' || ext[0] == '@' || ext[0] == '_')) {
        ext++;
    }
    if (name_ty == 3u) {
        const char *at = strchr(ext, '@');
        obj->imp_ext_name = at ? pir_ld_strndup(ext, (size_t)(at - ext)) : pir_ld_strdup(ext);
    } else {
        obj->imp_ext_name = pir_ld_strdup(ext);
    }
    return true;
}

static char *coff_read_name8(const uint8_t name8[8], const uint8_t *strtab, size_t strtab_sz, bool is_sec) {
    if (is_sec && name8[0] == '/') {
        char num[16];
        memcpy(num, name8 + 1u, 7u);
        num[7] = '\0';
        size_t off = (size_t)strtoull(num, NULL, 10);
        if (strtab && off < strtab_sz) return pir_strtab_dup(strtab, strtab_sz, off);
    }
    if (!is_sec && pir_buf_read_u32(name8, false) == 0u) {
        uint32_t off = pir_buf_read_u32(name8 + 4u, false);
        return pir_strtab_dup(strtab, strtab_sz, (size_t)off);
    }
    size_t n = 8u;
    while (n > 0u && name8[n - 1u] == 0u) n--;
    return pir_ld_strndup((const char *)name8, n);
}

bool pir_ld_pe_parse_obj(PirLdCtx *ctx, PirLdObj *obj) {
    const uint8_t *raw = obj->raw;
    size_t len = obj->raw_len;
    if (len < 20u) {
        pir_ld_error(ctx, "'%s': truncated COFF header", obj->path);
        return false;
    }
    uint16_t sig1 = pir_buf_read_u16(raw, false);
    uint16_t sig2 = pir_buf_read_u16(raw + 2u, false);
    if (sig1 == 0u && sig2 == 0xFFFFu) {
        return parse_coff_short_import(ctx, obj);
    }

    uint16_t machine  = sig1;
    uint16_t nsec     = sig2;
    uint32_t sym_off  = pir_buf_read_u32(raw + 8u, false);
    uint32_t nsyms    = pir_buf_read_u32(raw + 12u, false);
    uint16_t opt_sz   = pir_buf_read_u16(raw + 16u, false);

    if (machine != COFF_MACHINE_AMD64 && machine != COFF_MACHINE_ARM64) {
        pir_ld_error(ctx, "'%s': unsupported COFF machine 0x%04x", obj->path, machine);
        return false;
    }
    if (ctx->coff_machine == 0u) {
        ctx->is_64        = true;
        ctx->is_be        = false;
        ctx->coff_machine = machine;
    } else if (ctx->coff_machine != machine) {
        pir_ld_error(ctx, "'%s': mixed COFF architectures", obj->path);
        return false;
    }

    const uint8_t *strtab = NULL;
    size_t strtab_sz = 0u;
    uint64_t sym_bytes = 0u;
    bool symtab_in_range = (sym_off > 0u) &&
                           pir_mul_u64_ok((uint64_t)nsyms, 18u, &sym_bytes) &&
                           pir_range_ok(len, (uint64_t)sym_off, sym_bytes);
    if (symtab_in_range) {
        uint64_t soff = (uint64_t)sym_off + sym_bytes;
        if (pir_range_ok(len, soff, 4u)) {
            uint32_t ssz = pir_buf_read_u32(raw + (size_t)soff, false);
            if (pir_range_ok(len, soff, (uint64_t)ssz)) {
                strtab    = raw + (size_t)soff;
                strtab_sz = (size_t)ssz;
            }
        }
    }

    uint64_t sec_hdr_off = 20u + (uint64_t)opt_sz;
    uint64_t sec_hdr_bytes = 0u;
    if (!pir_mul_u64_ok((uint64_t)nsec, 40u, &sec_hdr_bytes) ||
        !pir_range_ok(len, sec_hdr_off, sec_hdr_bytes)) {
        pir_ld_error(ctx, "'%s': COFF section headers exceed file size", obj->path);
        return false;
    }

    obj->sec_len = nsec;
    obj->secs    = (PirLdInSec *)calloc(nsec ? nsec : 1u, sizeof(PirLdInSec));
    if (!obj->secs) abort();

    for (uint32_t i = 0u; i < nsec; ++i) {
        const uint8_t *sh = raw + (size_t)sec_hdr_off + (size_t)i * 40u;
        uint32_t raw_sz  = pir_buf_read_u32(sh + 16u, false);
        uint32_t raw_off = pir_buf_read_u32(sh + 20u, false);
        uint32_t rel_off = pir_buf_read_u32(sh + 24u, false);
        uint16_t nrel16  = pir_buf_read_u16(sh + 32u, false);
        uint32_t chars   = pir_buf_read_u32(sh + 36u, false);

        PirLdInSec *s = &obj->secs[i];
        s->name      = coff_read_name8(sh, strtab, strtab_sz, true);
        s->size      = raw_sz;
        uint32_t al_bits = (chars >> 20u) & 0xFu;
        s->align     = al_bits ? (UINT64_C(1) << (al_bits - 1u)) : 1u;
        s->fmt_flags = chars;
        s->orig_idx  = i + 1u; /* 1-based COFF section number */
        s->out_sec   = -1;

        uint32_t fl = LD_SEC_ALLOC;
        if (chars & COFF_SCN_MEM_EXECUTE)            fl |= LD_SEC_EXEC;
        if (chars & COFF_SCN_MEM_WRITE)              fl |= LD_SEC_WRITE;
        if (chars & COFF_SCN_CNT_UNINITIALIZED_DATA) fl |= LD_SEC_NOBITS;
        if (chars & COFF_SCN_LNK_COMDAT)             fl |= LD_SEC_COMDAT;
        if (strncmp(s->name, ".tls", 4u) == 0)       fl |= LD_SEC_TLS;
        if ((chars & (COFF_SCN_LNK_INFO | COFF_SCN_LNK_REMOVE | COFF_SCN_MEM_DISCARDABLE)) != 0u ||
            strcmp(s->name, ".drectve") == 0 || strncmp(s->name, ".debug", 6u) == 0 ||
            strcmp(s->name, ".pdata") == 0 || strcmp(s->name, ".xdata") == 0) {
            fl |= LD_SEC_DISCARD;
        }
        s->flags = fl;

        if ((fl & LD_SEC_NOBITS) == 0u && raw_sz > 0u && raw_off > 0u) {
            if (!pir_range_ok(len, (uint64_t)raw_off, (uint64_t)raw_sz)) {
                pir_ld_error(ctx, "'%s': section '%s' exceeds file size", obj->path, s->name);
                return false;
            }
            s->data = raw + raw_off;
        }

        uint32_t nrel = nrel16;
        uint32_t rstart = 0u;
        if ((chars & COFF_SCN_LNK_NRELOC_OVFL) != 0u && nrel16 == 0xFFFFu) {
            if (!pir_range_ok(len, (uint64_t)rel_off, 10u)) {
                pir_ld_error(ctx, "'%s': extended COFF relocation header out of bounds", obj->path);
                return false;
            }
            nrel   = pir_buf_read_u32(raw + rel_off, false);
            rstart = 1u;
        }
        if (nrel > rstart) {
            uint64_t rel_bytes = 0u;
            if (!pir_mul_u64_ok((uint64_t)nrel, 10u, &rel_bytes) ||
                !pir_range_ok(len, (uint64_t)rel_off, rel_bytes)) {
                pir_ld_error(ctx, "'%s': COFF relocations for '%s' exceed file size", obj->path, s->name);
                return false;
            }
            for (uint32_t ri = rstart; ri < nrel; ++ri) {
                const uint8_t *re = raw + rel_off + (size_t)ri * 10u;
                PirLdReloc r;
                memset(&r, 0, sizeof(r));
                r.offset      = (uint64_t)pir_buf_read_u32(re + 0u, false);
                r.sym_idx     = pir_buf_read_u32(re + 4u, false);
                r.sub_sym_idx = UINT32_MAX;
                r.type        = (uint32_t)pir_buf_read_u16(re + 8u, false);
                pir_ld_insec_add_reloc(s, &r);
            }
        }
    }

    /* Parse COFF symbol table (keep 1-to-1 indexing with raw slots so relocation sym_idx works directly!) */
    if (nsyms > 0u) {
        if (!symtab_in_range) {
            pir_ld_error(ctx, "'%s': COFF symbol table exceeds file size", obj->path);
            return false;
        }
        obj->sym_len = nsyms;
        obj->syms    = (PirLdInSym *)calloc(nsyms, sizeof(PirLdInSym));
        if (!obj->syms) abort();

        for (uint32_t k = 0u; k < nsyms; ++k) {
            const uint8_t *se = raw + sym_off + (size_t)k * 18u;
            uint32_t val    = pir_buf_read_u32(se + 8u, false);
            int16_t  secnum = (int16_t)pir_buf_read_u16(se + 12u, false);
            uint16_t stype  = pir_buf_read_u16(se + 14u, false);
            uint8_t  sclass = se[16];
            uint8_t  naux   = se[17];

            PirLdInSym *sy = &obj->syms[k];
            sy->name          = coff_read_name8(se, strtab, strtab_sz, false);
            sy->sec_idx       = UINT32_MAX;
            sy->value         = val;
            sy->alias_sym_idx = UINT32_MAX;
            sy->global_idx    = UINT32_MAX;
            sy->is_func       = (stype == 0x20u);

            if (sclass == COFF_SYM_CLASS_WEAK_EXTERNAL) {
                sy->bind = LD_BIND_WEAK;
                sy->kind = LD_SYM_WEAK_ALIAS;
                if (naux >= 1u && k + 1u < nsyms) {
                    sy->alias_sym_idx = pir_buf_read_u32(raw + sym_off + (size_t)(k + 1u) * 18u, false);
                }
            } else if (sclass == COFF_SYM_CLASS_EXTERNAL) {
                sy->bind = LD_BIND_GLOBAL;
                if (secnum == 0) {
                    if (val > 0u) {
                        sy->kind  = LD_SYM_COMMON;
                        sy->size  = val;
                        sy->value = 8u;
                    } else {
                        sy->kind = LD_SYM_UNDEF;
                    }
                } else if ((uint16_t)secnum == COFF_SYM_ABSOLUTE) {
                    sy->kind = LD_SYM_ABS;
                } else if (secnum > 0 && (uint32_t)secnum <= obj->sec_len) {
                    sy->kind    = LD_SYM_DEF;
                    sy->sec_idx = (uint32_t)(secnum - 1);
                }
            } else if (sclass == COFF_SYM_CLASS_STATIC || sclass == COFF_SYM_CLASS_LABEL) {
                sy->bind = LD_BIND_LOCAL;
                if (secnum > 0 && (uint32_t)secnum <= obj->sec_len) {
                    sy->kind    = LD_SYM_DEF;
                    sy->sec_idx = (uint32_t)(secnum - 1);
                } else if ((uint16_t)secnum == COFF_SYM_ABSOLUTE) {
                    sy->kind = LD_SYM_ABS;
                }
            } else {
                sy->bind = LD_BIND_LOCAL;
                sy->kind = LD_SYM_UNDEF;
            }

            /* Mark auxiliary slots as empty locals and skip them */
            for (uint8_t a = 1u; a <= naux && k + a < nsyms; ++a) {
                obj->syms[k + a].name          = pir_ld_strdup("");
                obj->syms[k + a].sec_idx       = UINT32_MAX;
                obj->syms[k + a].alias_sym_idx = UINT32_MAX;
                obj->syms[k + a].global_idx    = UINT32_MAX;
            }
            k += naux;
        }
    }
    return true;
}

/* =========================================================================
 * PE32+ Executable Layout, Import Table, Base Relocations & Emission
 * ========================================================================= */

typedef struct {
    uint32_t obj_idx;
    uint32_t sec_idx;
    const char *suffix;
} PeSecRef;

static int cmp_pe_sec_ref(const void *a, const void *b) {
    const PeSecRef *pa = (const PeSecRef *)a;
    const PeSecRef *pb = (const PeSecRef *)b;
    int c = strcmp(pa->suffix, pb->suffix);
    if (c != 0) return c;
    if (pa->obj_idx != pb->obj_idx) return (pa->obj_idx < pb->obj_idx) ? -1 : 1;
    return (pa->sec_idx < pb->sec_idx) ? -1 : (pa->sec_idx > pb->sec_idx) ? 1 : 0;
}

static int cmp_u64_asc(const void *a, const void *b) {
    uint64_t va = *(const uint64_t *)a;
    uint64_t vb = *(const uint64_t *)b;
    return (va < vb) ? -1 : (va > vb) ? 1 : 0;
}

static const char *pe_base_sec_name(const PirLdInSec *s) {
    if (strncmp(s->name, ".text", 5u) == 0)  return ".text";
    if (strncmp(s->name, ".rdata", 6u) == 0 || strncmp(s->name, ".CRT", 4u) == 0 ||
        strncmp(s->name, ".rodata", 7u) == 0) return ".rdata";
    if (strncmp(s->name, ".tls", 4u) == 0)   return ".tls";
    if (strncmp(s->name, ".bss", 4u) == 0)   return ".bss";
    if (strncmp(s->name, ".data", 5u) == 0)  return ".data";
    if (s->flags & LD_SEC_EXEC)   return ".text";
    if (s->flags & LD_SEC_NOBITS) return ".bss";
    if (s->flags & LD_SEC_WRITE)  return ".data";
    return ".rdata";
}

typedef struct {
    uint32_t dylib_idx;
    uint32_t global_idx;
    uint32_t iat_rva;
    uint32_t stub_rva;
    bool     need_stub;
} PeImpEntry;

static const PirLdGlobal *pe_follow_weak_alias(const PirLdCtx *ctx, const PirLdGlobal *g) {
    const PirLdGlobal *cur = g;
    for (unsigned hop = 0u; hop < 16u; ++hop) {
        if (!cur || cur->state != LD_G_UNDEF || !cur->is_weak || cur->obj_idx >= ctx->obj_len) {
            return (hop > 0u) ? cur : NULL;
        }
        const PirLdObj *o = &ctx->objs[cur->obj_idx];
        if (cur->sym_idx >= o->sym_len || o->syms[cur->sym_idx].kind != LD_SYM_WEAK_ALIAS) {
            return NULL;
        }
        uint32_t ali = o->syms[cur->sym_idx].alias_sym_idx;
        if (ali >= o->sym_len || o->syms[ali].global_idx >= ctx->global_len) {
            return NULL;
        }
        const PirLdGlobal *nxt = &ctx->globals[o->syms[ali].global_idx];
        if (nxt == cur) return NULL;
        cur = nxt;
    }
    return NULL;
}

static uint64_t pe_resolve_sym_depth(PirLdCtx *ctx, const PirLdObj *o, uint32_t sym_idx,
                                     const uint32_t *pe_sec_num,
                                     uint32_t *out_sec_num, uint64_t *out_sec_base,
                                     bool *out_is_imp_stub, bool *out_is_abs,
                                     uint32_t *out_gi, bool *ok, unsigned depth) {
    *out_sec_num     = 1u;
    *out_sec_base    = 0u;
    *out_is_imp_stub = false;
    *out_is_abs      = false;
    *out_gi          = UINT32_MAX;
    if (depth >= 16u) {
        pir_ld_error(ctx, "'%s': cyclic COFF weak external alias", o->path);
        *ok = false;
        return 0u;
    }
    if (sym_idx >= o->sym_len) {
        pir_ld_error(ctx, "'%s': invalid COFF symbol index %u", o->path, sym_idx);
        *ok = false;
        return 0u;
    }
    const PirLdInSym *sy = &o->syms[sym_idx];
    if (sy->bind == LD_BIND_LOCAL) {
        if (sy->kind == LD_SYM_ABS) {
            *out_is_abs = true;
            return sy->value;
        }
        if (sy->sec_idx < o->sec_len && o->secs[sy->sec_idx].out_sec >= 0) {
            const PirLdInSec *s = &o->secs[sy->sec_idx];
            int32_t os = s->out_sec;
            *out_sec_num  = (pe_sec_num && pe_sec_num[os] > 0u) ? pe_sec_num[os] : 1u;
            *out_sec_base = ctx->out_secs[os].vaddr;
            return s->vaddr + sy->value;
        }
        return sy->value;
    }
    if (sy->global_idx < ctx->global_len) {
        const PirLdGlobal *g = &ctx->globals[sy->global_idx];
        *out_gi = sy->global_idx;
        if (g->state == LD_G_DEFINED && g->obj_idx < ctx->obj_len) {
            const PirLdObj *do_ = &ctx->objs[g->obj_idx];
            if (g->sec_idx < do_->sec_len && do_->secs[g->sec_idx].out_sec >= 0) {
                int32_t os = do_->secs[g->sec_idx].out_sec;
                *out_sec_num  = (pe_sec_num && pe_sec_num[os] > 0u) ? pe_sec_num[os] : 1u;
                *out_sec_base = ctx->out_secs[os].vaddr;
            }
            return g->value;
        }
        if (g->state == LD_G_COMMON && g->out_sec >= 0) {
            int32_t os = g->out_sec;
            *out_sec_num  = (pe_sec_num && pe_sec_num[os] > 0u) ? pe_sec_num[os] : 1u;
            *out_sec_base = ctx->out_secs[os].vaddr;
            return g->value;
        }
        if (g->state == LD_G_ABS) {
            *out_is_abs = true;
            return g->value;
        }
        if (g->state == LD_G_LINKER) {
            return g->value;
        }
        if (g->state == LD_G_DYLIB) {
            *out_is_imp_stub = true;
            return g->value; /* IAT slot VA or stub VA populated below */
        }
    }
    if (sy->kind == LD_SYM_WEAK_ALIAS && sy->alias_sym_idx < o->sym_len) {
        return pe_resolve_sym_depth(ctx, o, sy->alias_sym_idx, pe_sec_num,
                                    out_sec_num, out_sec_base, out_is_imp_stub, out_is_abs,
                                    out_gi, ok, depth + 1u);
    }
    if (sy->bind == LD_BIND_WEAK || ctx->allow_undef) return 0u;
    pir_ld_error(ctx, "undefined symbol '%s' referenced from '%s'", sy->name, o->path);
    *ok = false;
    return 0u;
}

static uint64_t pe_reloc_width(bool is_arm64, uint32_t rtype) {
    if (!is_arm64) {
        switch (rtype) {
            case IMAGE_REL_AMD64_ABSOLUTE: return 0u;
            case IMAGE_REL_AMD64_ADDR64:   return 8u;
            case IMAGE_REL_AMD64_SECTION:  return 2u;
            default:                       return 4u;
        }
    }
    switch (rtype) {
        case IMAGE_REL_ARM64_ABSOLUTE: return 0u;
        case IMAGE_REL_ARM64_ADDR64:   return 8u;
        case IMAGE_REL_ARM64_SECTION:  return 2u;
        default:                       return 4u;
    }
}

bool pir_ld_pe_link(PirLdCtx *ctx) {
    bool is_arm64 = (ctx->coff_machine == COFF_MACHINE_ARM64);
    uint64_t image_base = ctx->has_base_addr ? ctx->base_addr : UINT64_C(0x140000000);
    const uint64_t sec_align  = 0x1000u;
    const uint64_t file_align = 0x200u;

    /* 1. Resolve COFF weak externals that have no strong definition (deferring COMMON until placed) */
    for (uint32_t i = 0u; i < ctx->global_len; ++i) {
        PirLdGlobal *g = &ctx->globals[i];
        if (g->state != LD_G_UNDEF || !g->is_weak || g->obj_idx >= ctx->obj_len) continue;
        const PirLdGlobal *ag = pe_follow_weak_alias(ctx, g);
        if (!ag || ag->state == LD_G_UNDEF || ag->state == LD_G_COMMON) continue;
        g->state   = ag->state;
        g->obj_idx = ag->obj_idx;
        g->sym_idx = ag->sym_idx;
        g->sec_idx = ag->sec_idx;
        g->value   = ag->value;
        if (ag->state == LD_G_DYLIB) {
            g->dylib_idx      = ag->dylib_idx;
            free(g->import_name);
            g->import_name    = ag->import_name ? pir_ld_strdup(ag->import_name) : NULL;
            g->import_hint    = ag->import_hint;
            g->import_by_ord  = ag->import_by_ord;
            g->import_is_data = ag->import_is_data;
            g->is_func        = ag->is_func;
        }
    }

    /* Run section garbage collection after weak external aliases are resolved */
    pir_ld_gc_sections(ctx);

    /* 2. Collect input sections grouped into .text, .rdata, .data, .tls, .bss (sorted by $ suffix) */
    uint32_t o_text  = pir_ld_add_out_sec(ctx, ".text",  NULL, LD_SEC_ALLOC | LD_SEC_EXEC);
    uint32_t o_rdata = pir_ld_add_out_sec(ctx, ".rdata", NULL, LD_SEC_ALLOC);
    uint32_t o_data  = pir_ld_add_out_sec(ctx, ".data",  NULL, LD_SEC_ALLOC | LD_SEC_WRITE);
    uint32_t o_tls   = pir_ld_add_out_sec(ctx, ".tls",   NULL, LD_SEC_ALLOC | LD_SEC_WRITE | LD_SEC_TLS);
    uint32_t o_bss   = pir_ld_add_out_sec(ctx, ".bss",   NULL, LD_SEC_ALLOC | LD_SEC_WRITE | LD_SEC_NOBITS);

    static const char *const BASE_NAMES[5] = { ".text", ".rdata", ".data", ".tls", ".bss" };
    uint32_t base_osecs[5] = { o_text, o_rdata, o_data, o_tls, o_bss };

    for (int bi = 0; bi < 5; ++bi) {
        PeSecRef *refs = NULL;
        uint32_t rlen = 0u, rcap = 0u;
        for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
            PirLdObj *o = &ctx->objs[oi];
            for (uint32_t si = 0u; si < o->sec_len; ++si) {
                PirLdInSec *s = &o->secs[si];
                if (s->flags & LD_SEC_DISCARD) continue;
                if (strcmp(pe_base_sec_name(s), BASE_NAMES[bi]) != 0) continue;
                const char *dollar = strchr(s->name, '$');
                if (rlen == rcap) {
                    rcap = rcap ? rcap * 2u : 16u;
                    refs = (PeSecRef *)realloc(refs, (size_t)rcap * sizeof(PeSecRef));
                    if (!refs) abort();
                }
                refs[rlen].obj_idx = oi;
                refs[rlen].sec_idx = si;
                refs[rlen].suffix  = dollar ? (dollar + 1) : "";
                rlen++;
            }
        }
        if (rlen > 1u) qsort(refs, rlen, sizeof(PeSecRef), cmp_pe_sec_ref);
        PirLdOutSec *os = &ctx->out_secs[base_osecs[bi]];
        for (uint32_t i = 0u; i < rlen; ++i) {
            PirLdInSec *s = &ctx->objs[refs[i].obj_idx].secs[refs[i].sec_idx];
            bool nobits = (bi == 4) || ((s->flags & LD_SEC_NOBITS) != 0u);
            uint64_t off = pir_ld_osec_append(os, nobits ? NULL : s->data, s->size, s->align, bi == 4);
            s->out_sec = (int32_t)base_osecs[bi];
            s->out_off = off;
        }
        free(refs);
    }

    /* Place COMMON symbols in .bss */
    for (uint32_t i = 0u; i < ctx->global_len; ++i) {
        PirLdGlobal *g = &ctx->globals[i];
        if (g->state != LD_G_COMMON) continue;
        g->out_sec = (int32_t)o_bss;
        g->out_off = pir_ld_osec_append(&ctx->out_secs[o_bss], NULL, g->common_size, g->common_align, true);
    }

    /* Resolve weak aliases targeting COMMON symbols to the target's placed .bss slot */
    for (uint32_t i = 0u; i < ctx->global_len; ++i) {
        PirLdGlobal *g = &ctx->globals[i];
        if (g->state != LD_G_UNDEF || !g->is_weak || g->obj_idx >= ctx->obj_len) continue;
        const PirLdGlobal *ag = pe_follow_weak_alias(ctx, g);
        if (ag && ag->state == LD_G_COMMON && ag->out_sec >= 0) {
            g->state   = LD_G_COMMON;
            g->out_sec = ag->out_sec;
            g->out_off = ag->out_off;
        }
    }

    /* Provide _tls_index in .data if .tls is non-empty or _tls_index is referenced */
    bool has_tls_data = (ctx->out_secs[o_tls].len > 0u);
    bool has_tls      = has_tls_data;
    uint64_t tls_index_off = 0u;
    uint32_t tls_idx_gi = pir_ld_global_find(ctx, "_tls_index");
    if (has_tls || (tls_idx_gi != UINT32_MAX && ctx->globals[tls_idx_gi].state == LD_G_UNDEF)) {
        tls_index_off = pir_ld_osec_append(&ctx->out_secs[o_data], NULL, 4u, 4u, false);
        has_tls = true;
    }

    /* Mark any LD_G_DYLIB global referenced by a live relocation (e.g. same-obj weak alias to import) */
    for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
        const PirLdObj *o = &ctx->objs[oi];
        for (uint32_t si = 0u; si < o->sec_len; ++si) {
            const PirLdInSec *s = &o->secs[si];
            if (s->out_sec < 0) continue;
            for (uint32_t ri = 0u; ri < s->reloc_len; ++ri) {
                uint32_t sym_idx = s->relocs[ri].sym_idx;
                if (sym_idx >= o->sym_len) continue;
                uint32_t gi = o->syms[sym_idx].global_idx;
                if (gi < ctx->global_len && ctx->globals[gi].state == LD_G_DYLIB) {
                    ctx->globals[gi].referenced = true;
                }
            }
        }
    }

    /* 3. Collect referenced DLL imports & reserve stubs in .text */
    PeImpEntry *imps = NULL;
    uint32_t imp_len = 0u, imp_cap = 0u;
    uint32_t stub_sz = is_arm64 ? 12u : 6u;
    for (uint32_t i = 0u; i < ctx->global_len; ++i) {
        PirLdGlobal *g = &ctx->globals[i];
        if (g->state != LD_G_DYLIB || !g->referenced) continue;
        if (imp_len == imp_cap) {
            imp_cap = imp_cap ? imp_cap * 2u : 16u;
            imps = (PeImpEntry *)realloc(imps, (size_t)imp_cap * sizeof(PeImpEntry));
            if (!imps) abort();
        }
        bool is_imp_ptr = (strncmp(g->name, "__imp_", 6u) == 0);
        imps[imp_len].dylib_idx  = g->dylib_idx;
        imps[imp_len].global_idx = i;
        imps[imp_len].need_stub  = !is_imp_ptr && !g->import_is_data;
        imps[imp_len].iat_rva    = 0u;
        imps[imp_len].stub_rva   = 0u;
        if (imps[imp_len].need_stub) {
            uint64_t soff = pir_ld_osec_append(&ctx->out_secs[o_text], NULL, stub_sz,
                                               is_arm64 ? 4u : 1u, false);
            g->stub_slot = (uint32_t)soff; /* store offset within .text */
        }
        ctx->dylibs[g->dylib_idx].used = true;
        imp_len++;
    }

    /* Reserve space for .idata if imports exist, and .reloc placeholder */
    int32_t o_idata = -1;
    if (imp_len > 0u) {
        o_idata = (int32_t)pir_ld_add_out_sec(ctx, ".idata", NULL, LD_SEC_ALLOC | LD_SEC_WRITE);
    }

    /* Reserve IMAGE_TLS_DIRECTORY64 (40 bytes) in .rdata if TLS is active */
    uint64_t tls_dir_off = 0u;
    if (has_tls) {
        tls_dir_off = pir_ld_osec_append(&ctx->out_secs[o_rdata], NULL, 40u, 8u, false);
    }

    /* 4. Assign section RVAs (starting at 0x1000) and VMAs (image_base + RVA) */
    uint64_t cur_rva = sec_align;
    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        PirLdOutSec *os = &ctx->out_secs[i];
        if ((int32_t)i == o_idata) continue; /* laid out right after building .idata */
        if (os->len == 0u) continue;
        cur_rva   = pir_align_up_u64(cur_rva, sec_align);
        os->vaddr = image_base + cur_rva;
        cur_rva  += pir_align_up_u64(os->len, sec_align);
    }

    /* Build .idata (Import Directory Table + ILT + IAT + Hint/Name Table + DLL names) */
    uint32_t idata_rva = 0u, idata_sz = 0u;
    uint32_t iat_rva   = 0u, iat_sz   = 0u;
    if (o_idata >= 0 && imp_len > 0u) {
        cur_rva = pir_align_up_u64(cur_rva, sec_align);
        idata_rva = (uint32_t)cur_rva;
        PirLdOutSec *idos = &ctx->out_secs[o_idata];
        idos->vaddr = image_base + idata_rva;

        /* Build unique DLL list strictly from active imps[] (no empty IMAGE_IMPORT_DESCRIPTOR) */
        uint32_t *used_dlls = (uint32_t *)malloc((size_t)(ctx->dylib_len ? ctx->dylib_len : 1u) * sizeof(uint32_t));
        if (!used_dlls) abort();
        uint32_t ndlls = 0u;
        for (uint32_t d = 0u; d < ctx->dylib_len; ++d) {
            for (uint32_t ii = 0u; ii < imp_len; ++ii) {
                if (imps[ii].dylib_idx == d) {
                    used_dlls[ndlls++] = d;
                    break;
                }
            }
        }

        /* Layout inside .idata:
         *   [0] IMAGE_IMPORT_DESCRIPTOR * (ndlls + 1)  (20 bytes each)
         *   [1] IAT (8 bytes per entry + 8-byte null terminator per DLL)
         *   [2] ILT (mirror of IAT)
         *   [3] DLL name strings + Hint/Name entries
         */
        PirByteBuf id = { 0 };
        uint32_t desc_bytes = (ndlls + 1u) * 20u;
        pir_bb_zeros(&id, desc_bytes);
        pir_bb_align(&id, 8u);
        uint32_t iat_off = (uint32_t)id.len;
        uint32_t total_slots = imp_len + ndlls;
        pir_bb_zeros(&id, (size_t)total_slots * 8u);
        uint32_t ilt_off = (uint32_t)id.len;
        pir_bb_zeros(&id, (size_t)total_slots * 8u);

        iat_rva = idata_rva + iat_off;
        iat_sz  = total_slots * 8u;

        uint32_t cur_slot = 0u;
        for (uint32_t di = 0u; di < ndlls; ++di) {
            uint32_t didx = used_dlls[di];
            uint32_t dll_ilt_rva = idata_rva + ilt_off + cur_slot * 8u;
            uint32_t dll_iat_rva = idata_rva + iat_off + cur_slot * 8u;
            uint32_t dll_name_rva = idata_rva + (uint32_t)id.len;
            pir_bb_append(&id, ctx->dylibs[didx].install_name, strlen(ctx->dylibs[didx].install_name) + 1u);
            pir_bb_align(&id, 2u);

            /* Patch IMAGE_IMPORT_DESCRIPTOR[di] */
            uint8_t *desc = id.data + (size_t)di * 20u;
            pir_buf_patch_u32(desc + 0u,  dll_ilt_rva,  false); /* OriginalFirstThunk */
            pir_buf_patch_u32(desc + 12u, dll_name_rva, false); /* Name */
            pir_buf_patch_u32(desc + 16u, dll_iat_rva,  false); /* FirstThunk */

            for (uint32_t ii = 0u; ii < imp_len; ++ii) {
                if (imps[ii].dylib_idx != didx) continue;
                PirLdGlobal *g = &ctx->globals[imps[ii].global_idx];
                uint64_t thunk_val;
                if (g->import_by_ord) {
                    thunk_val = (UINT64_C(1) << 63u) | (uint64_t)g->import_hint;
                } else {
                    pir_bb_align(&id, 2u);
                    uint32_t hn_rva = idata_rva + (uint32_t)id.len;
                    pir_bb_u16_le(&id, g->import_hint);
                    const char *en = g->import_name ? g->import_name : g->name;
                    pir_bb_append(&id, en, strlen(en) + 1u);
                    thunk_val = (uint64_t)hn_rva;
                }
                pir_buf_patch_u64(id.data + iat_off + (size_t)cur_slot * 8u, thunk_val, false);
                pir_buf_patch_u64(id.data + ilt_off + (size_t)cur_slot * 8u, thunk_val, false);
                imps[ii].iat_rva = idata_rva + iat_off + cur_slot * 8u;
                cur_slot++;
            }
            cur_slot++; /* null terminator */
        }

        (void)pir_ld_osec_append(idos, id.data, id.len, 8u, false);
        idata_sz = (uint32_t)id.len;
        free(id.data);
        free(used_dlls);
        cur_rva += pir_align_up_u64(idos->len, sec_align);
    }

    /* Precompute 1-based PE section numbers for non-empty output sections (matches emitted table) */
    uint32_t *pe_sec_num = (uint32_t *)calloc(ctx->out_sec_len + 2u, sizeof(uint32_t));
    if (!pe_sec_num) abort();
    uint32_t next_pe_sec = 1u;
    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        if (ctx->out_secs[i].len > 0u) pe_sec_num[i] = next_pe_sec++;
    }

    /* 5. Finalize all input section & global addresses, and emit import call stubs */
    for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
        PirLdObj *o = &ctx->objs[oi];
        for (uint32_t si = 0u; si < o->sec_len; ++si) {
            PirLdInSec *s = &o->secs[si];
            if (s->out_sec >= 0) {
                s->vaddr = ctx->out_secs[s->out_sec].vaddr + s->out_off;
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
    if (has_tls) {
        uint64_t tls_idx_va = ctx->out_secs[o_data].vaddr + tls_index_off;
        pir_ld_define_linker_sym(ctx, "_tls_index", tls_idx_va, true);
    }
    pir_ld_define_linker_sym(ctx, "__ImageBase", image_base, true);

    /* Patch import stubs and set imported global VMAs */
    for (uint32_t ii = 0u; ii < imp_len; ++ii) {
        PirLdGlobal *g = &ctx->globals[imps[ii].global_idx];
        uint64_t iat_va = image_base + imps[ii].iat_rva;
        if (imps[ii].need_stub) {
            uint64_t soff = (uint64_t)g->stub_slot;
            uint64_t stub_va = ctx->out_secs[o_text].vaddr + soff;
            uint8_t *p = ctx->out_secs[o_text].buf + soff;
            if (is_arm64) {
                int64_t pd = (int64_t)(iat_va & ~UINT64_C(0xFFF)) - (int64_t)(stub_va & ~UINT64_C(0xFFF));
                uint32_t imm21 = (uint32_t)(pd >> 12) & 0x1FFFFFu;
                uint32_t adrp  = 0x90000010u | ((imm21 & 3u) << 29u) | (((imm21 >> 2u) & 0x7FFFFu) << 5u);
                uint32_t ldr   = 0xF9400210u | ((uint32_t)((iat_va & 0xFFFu) >> 3u) << 10u);
                uint32_t br    = 0xD61F0200u;
                pir_buf_patch_u32(p + 0u, adrp, false);
                pir_buf_patch_u32(p + 4u, ldr,  false);
                pir_buf_patch_u32(p + 8u, br,   false);
            } else {
                p[0] = 0xFFu; p[1] = 0x25u;
                pir_buf_patch_u32(p + 2u, (uint32_t)((int64_t)iat_va - (int64_t)(stub_va + 6u)), false);
            }
            g->value = stub_va;
        } else {
            g->value = iat_va;
        }
    }

    /* 6. Apply COFF relocations & collect DIR64 base relocations */
    uint64_t *baserelocs = NULL;
    uint32_t brel_len = 0u, brel_cap = 0u;
    bool ok = true;

    /* Populate IMAGE_TLS_DIRECTORY64 and record internal VA pointers as base relocs */
    uint32_t tls_dir_rva = 0u;
    if (has_tls) {
        tls_dir_rva = (uint32_t)((ctx->out_secs[o_rdata].vaddr + tls_dir_off) - image_base);
        uint8_t *td = ctx->out_secs[o_rdata].buf + tls_dir_off;
        uint64_t tls_start  = has_tls_data ? ctx->out_secs[o_tls].vaddr : 0u;
        uint64_t tls_end    = has_tls_data ? (tls_start + ctx->out_secs[o_tls].len) : 0u;
        uint64_t tls_idx_va = ctx->out_secs[o_data].vaddr + tls_index_off;
        pir_buf_patch_u64(td + 0u,  tls_start,  false);
        pir_buf_patch_u64(td + 8u,  tls_end,    false);
        pir_buf_patch_u64(td + 16u, tls_idx_va, false);
        pir_buf_patch_u64(td + 24u, 0u,         false); /* AddressOfCallBacks */
        pir_buf_patch_u32(td + 32u, 0u,         false); /* SizeOfZeroFill */
        pir_buf_patch_u32(td + 36u, 0u,         false); /* Characteristics */
        uint64_t first_rel = has_tls_data ? 0u : 2u;
        for (uint64_t k = first_rel; k < 3u; ++k) {
            if (brel_len == brel_cap) {
                brel_cap = brel_cap ? brel_cap * 2u : 32u;
                baserelocs = (uint64_t *)realloc(baserelocs, (size_t)brel_cap * sizeof(uint64_t));
                if (!baserelocs) abort();
            }
            baserelocs[brel_len++] = (uint64_t)tls_dir_rva + k * 8u;
        }
    }

    for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
        const PirLdObj *o = &ctx->objs[oi];
        for (uint32_t si = 0u; si < o->sec_len; ++si) {
            const PirLdInSec *ts = &o->secs[si];
            if (ts->out_sec < 0 || ts->reloc_len == 0u) continue;
            PirLdOutSec *os = &ctx->out_secs[ts->out_sec];
            if (os->is_noload || !os->buf) continue;

            for (uint32_t ri = 0u; ri < ts->reloc_len; ++ri) {
                const PirLdReloc *r = &ts->relocs[ri];
                uint64_t rwidth = pe_reloc_width(is_arm64, r->type);
                if (!pir_ld_reloc_in_bounds(ctx, o, r->offset, rwidth, ts->size)) {
                    ok = false;
                    continue;
                }
                uint32_t sec_num = 1u;
                uint64_t sec_base = 0u;
                bool is_imp = false;
                bool is_abs = false;
                uint32_t gi = UINT32_MAX;
                uint64_t S = pe_resolve_sym_depth(ctx, o, r->sym_idx, pe_sec_num,
                                                  &sec_num, &sec_base, &is_imp, &is_abs,
                                                  &gi, &ok, 0u);
                uint64_t P = ts->vaddr + r->offset;
                uint8_t *loc = os->buf + ts->out_off + r->offset;
                (void)is_imp; (void)gi;

                if (!is_arm64) {
                    /* AMD64 COFF relocations */
                    switch (r->type) {
                        case IMAGE_REL_AMD64_ABSOLUTE: break;
                        case IMAGE_REL_AMD64_ADDR64: {
                            uint64_t add = pir_buf_read_u64(loc, false);
                            pir_buf_patch_u64(loc, S + add, false);
                            if (S != 0u && !is_abs) {
                                if (brel_len == brel_cap) {
                                    brel_cap = brel_cap ? brel_cap * 2u : 32u;
                                    baserelocs = (uint64_t *)realloc(baserelocs, (size_t)brel_cap * sizeof(uint64_t));
                                    if (!baserelocs) abort();
                                }
                                baserelocs[brel_len++] = P - image_base;
                            }
                            break;
                        }
                        case IMAGE_REL_AMD64_ADDR32: {
                            int64_t add = (int64_t)(int32_t)pir_buf_read_u32(loc, false);
                            uint64_t val = S + (uint64_t)add;
                            if (!pir_ld_check_urange(ctx, o, val, 32u, 0u)) { ok = false; break; }
                            pir_buf_patch_u32(loc, (uint32_t)val, false);
                            break;
                        }
                        case IMAGE_REL_AMD64_ADDR32NB: {
                            int64_t add = (int64_t)(int32_t)pir_buf_read_u32(loc, false);
                            uint64_t val = (S - image_base) + (uint64_t)add;
                            if (!pir_ld_check_urange(ctx, o, val, 32u, 0u)) { ok = false; break; }
                            pir_buf_patch_u32(loc, (uint32_t)val, false);
                            break;
                        }
                        case IMAGE_REL_AMD64_REL32:
                        case IMAGE_REL_AMD64_REL32_1:
                        case IMAGE_REL_AMD64_REL32_2:
                        case IMAGE_REL_AMD64_REL32_3:
                        case IMAGE_REL_AMD64_REL32_4:
                        case IMAGE_REL_AMD64_REL32_5: {
                            uint64_t extra = (uint64_t)(r->type - IMAGE_REL_AMD64_REL32);
                            int64_t add = (int64_t)(int32_t)pir_buf_read_u32(loc, false);
                            int64_t diff = (int64_t)S + add - (int64_t)(P + 4u + extra);
                            if (!pir_ld_check_srange(ctx, o, diff, 32u, 0u)) { ok = false; break; }
                            pir_buf_patch_u32(loc, (uint32_t)diff, false);
                            break;
                        }
                        case IMAGE_REL_AMD64_SECTION:
                            pir_buf_patch_u16(loc, (uint16_t)sec_num, false);
                            break;
                        case IMAGE_REL_AMD64_SECREL: {
                            uint32_t add = pir_buf_read_u32(loc, false);
                            pir_buf_patch_u32(loc, (uint32_t)((S - sec_base) + add), false);
                            break;
                        }
                        default:
                            pir_ld_error(ctx, "'%s': unsupported AMD64 COFF reloc %u", o->path, r->type);
                            ok = false;
                            break;
                    }
                } else {
                    /* ARM64 COFF relocations */
                    switch (r->type) {
                        case IMAGE_REL_ARM64_ABSOLUTE: break;
                        case IMAGE_REL_ARM64_ADDR64: {
                            uint64_t add = pir_buf_read_u64(loc, false);
                            pir_buf_patch_u64(loc, S + add, false);
                            if (S != 0u && !is_abs) {
                                if (brel_len == brel_cap) {
                                    brel_cap = brel_cap ? brel_cap * 2u : 32u;
                                    baserelocs = (uint64_t *)realloc(baserelocs, (size_t)brel_cap * sizeof(uint64_t));
                                    if (!baserelocs) abort();
                                }
                                baserelocs[brel_len++] = P - image_base;
                            }
                            break;
                        }
                        case IMAGE_REL_ARM64_ADDR32: {
                            int64_t add = (int64_t)(int32_t)pir_buf_read_u32(loc, false);
                            uint64_t val = S + (uint64_t)add;
                            if (!pir_ld_check_urange(ctx, o, val, 32u, 0u)) { ok = false; break; }
                            pir_buf_patch_u32(loc, (uint32_t)val, false);
                            break;
                        }
                        case IMAGE_REL_ARM64_ADDR32NB: {
                            int64_t add = (int64_t)(int32_t)pir_buf_read_u32(loc, false);
                            uint64_t val = (S - image_base) + (uint64_t)add;
                            if (!pir_ld_check_urange(ctx, o, val, 32u, 0u)) { ok = false; break; }
                            pir_buf_patch_u32(loc, (uint32_t)val, false);
                            break;
                        }
                        case IMAGE_REL_ARM64_REL32: {
                            int64_t add = (int64_t)(int32_t)pir_buf_read_u32(loc, false);
                            int64_t diff = (int64_t)S + add - (int64_t)(P + 4u);
                            if (!pir_ld_check_srange(ctx, o, diff, 32u, 0u)) { ok = false; break; }
                            pir_buf_patch_u32(loc, (uint32_t)diff, false);
                            break;
                        }
                        case IMAGE_REL_ARM64_BRANCH26: {
                            int64_t diff_b = (int64_t)S - (int64_t)P;
                            if (!pir_ld_check_srange(ctx, o, diff_b, 28u, 3u)) { ok = false; break; }
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            int64_t diff = diff_b >> 2;
                            pir_buf_patch_u32(loc, (insn & 0xFC000000u) | ((uint32_t)diff & 0x03FFFFFFu), false);
                            break;
                        }
                        case IMAGE_REL_ARM64_BRANCH19: {
                            int64_t diff_b = (int64_t)S - (int64_t)P;
                            if (!pir_ld_check_srange(ctx, o, diff_b, 21u, 3u)) { ok = false; break; }
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            int64_t diff = diff_b >> 2;
                            pir_buf_patch_u32(loc, (insn & 0xFF00001Fu) | (((uint32_t)diff & 0x7FFFFu) << 5u), false);
                            break;
                        }
                        case IMAGE_REL_ARM64_PAGEBASE_REL21: {
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            uint32_t old21 = ((insn >> 29u) & 3u) | (((insn >> 5u) & 0x7FFFFu) << 2u);
                            int64_t add = (old21 & 0x100000u) ? (int64_t)(int32_t)(old21 | 0xFFE00000u) : (int64_t)old21;
                            uint64_t target = (uint64_t)((int64_t)S + add);
                            int64_t d = (int64_t)(target & ~UINT64_C(0xFFF)) - (int64_t)(P & ~UINT64_C(0xFFF));
                            if (!pir_ld_check_srange(ctx, o, d, 33u, 0xFFFu)) { ok = false; break; }
                            uint32_t imm21 = (uint32_t)(d >> 12) & 0x1FFFFFu;
                            insn = (insn & 0x9F00001Fu) | ((imm21 & 3u) << 29u) | (((imm21 >> 2u) & 0x7FFFFu) << 5u);
                            pir_buf_patch_u32(loc, insn, false);
                            break;
                        }
                        case IMAGE_REL_ARM64_PAGEOFFSET_12A: {
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            uint32_t add = (insn >> 10u) & 0xFFFu;
                            uint32_t imm12 = (uint32_t)((S + add) & 0xFFFu);
                            pir_buf_patch_u32(loc, (insn & ~(0xFFFu << 10u)) | (imm12 << 10u), false);
                            break;
                        }
                        case IMAGE_REL_ARM64_PAGEOFFSET_12L: {
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            unsigned shift = (insn >> 30u) & 3u;
                            if (((insn >> 26u) & 1u) != 0u && ((insn >> 23u) & 1u) != 0u && shift == 0u) shift = 4u;
                            uint32_t add = ((insn >> 10u) & 0xFFFu) << shift;
                            uint32_t imm12 = (uint32_t)(((S + add) & 0xFFFu) >> shift);
                            pir_buf_patch_u32(loc, (insn & ~(0xFFFu << 10u)) | (imm12 << 10u), false);
                            break;
                        }
                        case IMAGE_REL_ARM64_SECREL: {
                            uint32_t add = pir_buf_read_u32(loc, false);
                            pir_buf_patch_u32(loc, (uint32_t)((S - sec_base) + add), false);
                            break;
                        }
                        case IMAGE_REL_ARM64_SECREL_LOW12A: {
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            uint32_t add = (insn >> 10u) & 0xFFFu;
                            uint32_t imm12 = (uint32_t)(((S - sec_base) + add) & 0xFFFu);
                            pir_buf_patch_u32(loc, (insn & ~(0xFFFu << 10u)) | (imm12 << 10u), false);
                            break;
                        }
                        case IMAGE_REL_ARM64_SECREL_HIGH12A: {
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            uint32_t add = ((insn >> 10u) & 0xFFFu) << 12u;
                            uint32_t imm12 = (uint32_t)((((S - sec_base) + add) >> 12u) & 0xFFFu);
                            pir_buf_patch_u32(loc, (insn & ~(0xFFFu << 10u)) | (imm12 << 10u), false);
                            break;
                        }
                        case IMAGE_REL_ARM64_SECREL_LOW12L: {
                            uint32_t insn = pir_buf_read_u32(loc, false);
                            unsigned shift = (insn >> 30u) & 3u;
                            if (((insn >> 26u) & 1u) != 0u && ((insn >> 23u) & 1u) != 0u && shift == 0u) shift = 4u;
                            uint32_t add = ((insn >> 10u) & 0xFFFu) << shift;
                            uint32_t imm12 = (uint32_t)((((S - sec_base) + add) & 0xFFFu) >> shift);
                            pir_buf_patch_u32(loc, (insn & ~(0xFFFu << 10u)) | (imm12 << 10u), false);
                            break;
                        }
                        case IMAGE_REL_ARM64_SECTION:
                            pir_buf_patch_u16(loc, (uint16_t)sec_num, false);
                            break;
                        default:
                            pir_ld_error(ctx, "'%s': unsupported ARM64 COFF reloc %u", o->path, r->type);
                            ok = false;
                            break;
                    }
                }
            }
        }
    }

    free(pe_sec_num);
    if (!ok) {
        free(imps);
        free(baserelocs);
        return false;
    }

    /* 7. Build .reloc (Base Relocation Table) if any DIR64 relocs exist */
    uint32_t reloc_rva = 0u, reloc_sz = 0u;
    if (brel_len > 0u) {
        if (brel_len > 1u) qsort(baserelocs, brel_len, sizeof(uint64_t), cmp_u64_asc);
        PirByteBuf rb = { 0 };
        uint32_t i = 0u;
        while (i < brel_len) {
            uint32_t page = (uint32_t)(baserelocs[i] & ~UINT64_C(0xFFF));
            uint32_t j = i;
            while (j < brel_len && (uint32_t)(baserelocs[j] & ~UINT64_C(0xFFF)) == page) j++;
            uint32_t cnt = j - i;
            uint32_t padded_cnt = (cnt + 1u) & ~1u;
            uint32_t blk_sz = 8u + padded_cnt * 2u;
            pir_bb_u32_le(&rb, page);
            pir_bb_u32_le(&rb, blk_sz);
            for (uint32_t k = i; k < j; ++k) {
                uint16_t ent = (uint16_t)((PE_REL_BASED_DIR64 << 12u) | (uint16_t)(baserelocs[k] & 0xFFFu));
                pir_bb_u16_le(&rb, ent);
            }
            if ((cnt & 1u) != 0u) pir_bb_u16_le(&rb, 0u);
            i = j;
        }
        cur_rva = pir_align_up_u64(cur_rva, sec_align);
        reloc_rva = (uint32_t)cur_rva;
        reloc_sz  = (uint32_t)rb.len;
        uint32_t o_rel = pir_ld_add_out_sec(ctx, ".reloc", NULL, LD_SEC_ALLOC);
        ctx->out_secs[o_rel].vaddr = image_base + reloc_rva;
        (void)pir_ld_osec_append(&ctx->out_secs[o_rel], rb.data, rb.len, 4u, false);
        cur_rva += pir_align_up_u64(rb.len, sec_align);
        free(rb.data);
    }

    /* 8. Resolve Entry Point */
    bool is_efi = (ctx->pe_subsystem >= PE_SUBSYSTEM_EFI_APPLICATION &&
                   ctx->pe_subsystem <= PE_SUBSYSTEM_EFI_ROM);
    uint32_t entry_rva = (ctx->out_secs[o_text].len > 0u)
                         ? (uint32_t)(ctx->out_secs[o_text].vaddr - image_base) : (uint32_t)sec_align;
    static const char *const DEF_ENTRIES[] = { "mainCRTStartup", "main", "_start", "WinMainCRTStartup" };
    static const char *const EFI_ENTRIES[] = { "efi_main", "EfiMain", "_start", "main" };
    const char *const *def_entries = is_efi ? EFI_ENTRIES : DEF_ENTRIES;
    if (ctx->entry_name) {
        uint32_t egi = pir_ld_global_find(ctx, ctx->entry_name);
        if (egi == UINT32_MAX || ctx->globals[egi].state != LD_G_DEFINED) {
            pir_ld_error(ctx, "undefined PE entry symbol '%s'", ctx->entry_name);
            free(imps);
            free(baserelocs);
            return false;
        }
        entry_rva = (uint32_t)(ctx->globals[egi].value - image_base);
    } else {
        for (size_t k = 0u; k < 4u; ++k) {
            uint32_t egi = pir_ld_global_find(ctx, def_entries[k]);
            if (egi != UINT32_MAX && ctx->globals[egi].state == LD_G_DEFINED) {
                entry_rva = (uint32_t)(ctx->globals[egi].value - image_base);
                break;
            }
        }
    }

    /* 9. Emit PE32+ Executable Image */
    uint32_t *active_secs = (uint32_t *)malloc((size_t)(ctx->out_sec_len ? ctx->out_sec_len : 1u) * sizeof(uint32_t));
    if (!active_secs) abort();
    uint32_t nactive = 0u;
    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        if (ctx->out_secs[i].len > 0u) active_secs[nactive++] = i;
    }

    uint32_t dos_sz   = 0x80u;
    uint32_t nt_sz    = 4u + 20u + 240u; /* PE\0\0 + COFF + OptionalHeader64 */
    uint32_t hdr_sz   = (uint32_t)pir_align_up_u64((uint64_t)(dos_sz + nt_sz + nactive * 40u), file_align);
    uint32_t img_size = (uint32_t)pir_align_up_u64(cur_rva, sec_align);

    PirByteBuf out = { 0 };
    /* DOS Header (128 bytes) */
    pir_bb_u8(&out, 'M'); pir_bb_u8(&out, 'Z');
    pir_bb_zeros(&out, 58u);
    pir_bb_u32_le(&out, dos_sz); /* e_lfanew */
    pir_bb_zeros(&out, dos_sz - 64u);

    /* PE Signature + COFF File Header */
    pir_bb_append(&out, "PE\0\0", 4u);
    pir_bb_u16_le(&out, ctx->coff_machine);
    pir_bb_u16_le(&out, (uint16_t)nactive);
    pir_bb_u32_le(&out, 0u); /* TimeDateStamp */
    pir_bb_u32_le(&out, 0u); /* PointerToSymbolTable */
    pir_bb_u32_le(&out, 0u); /* NumberOfSymbols */
    pir_bb_u16_le(&out, 240u); /* SizeOfOptionalHeader */
    pir_bb_u16_le(&out, PE_FILE_EXECUTABLE_IMAGE | PE_FILE_LARGE_ADDRESS_AWARE);

    /* PE32+ Optional Header (240 bytes) */
    uint32_t code_sz = (ctx->out_secs[o_text].len > 0u)
                       ? (uint32_t)pir_align_up_u64(ctx->out_secs[o_text].len, file_align) : 0u;
    uint32_t base_of_code = (ctx->out_secs[o_text].len > 0u)
                            ? (uint32_t)(ctx->out_secs[o_text].vaddr - image_base) : (uint32_t)sec_align;
    pir_bb_u16_le(&out, PE_MAGIC_PE32PLUS);
    pir_bb_u8(&out, 14u); pir_bb_u8(&out, 0u); /* MajorLinkerVersion, MinorLinkerVersion */
    pir_bb_u32_le(&out, code_sz);
    pir_bb_u32_le(&out, 0u); /* SizeOfInitializedData */
    pir_bb_u32_le(&out, 0u); /* SizeOfUninitializedData */
    pir_bb_u32_le(&out, entry_rva);
    pir_bb_u32_le(&out, base_of_code);
    pir_bb_u64_le(&out, image_base);
    pir_bb_u32_le(&out, (uint32_t)sec_align);
    pir_bb_u32_le(&out, (uint32_t)file_align);
    pir_bb_u16_le(&out, 6u); pir_bb_u16_le(&out, 0u); /* OS Version 6.0 */
    pir_bb_u16_le(&out, 0u); pir_bb_u16_le(&out, 0u); /* Image Version */
    pir_bb_u16_le(&out, 6u); pir_bb_u16_le(&out, 0u); /* Subsystem Version 6.0 */
    pir_bb_u32_le(&out, 0u); /* Win32VersionValue */
    pir_bb_u32_le(&out, img_size);
    pir_bb_u32_le(&out, hdr_sz);
    pir_bb_u32_le(&out, 0u); /* CheckSum */
    pir_bb_u16_le(&out, ctx->pe_subsystem);
    uint16_t dll_chars;
    if (is_efi) {
        dll_chars = PE_DLLCHAR_NX_COMPAT | PE_DLLCHAR_DYNAMIC_BASE |
                    (reloc_sz > 0u ? PE_DLLCHAR_HIGH_ENTROPY_VA : 0u);
    } else {
        dll_chars = PE_DLLCHAR_NX_COMPAT | PE_DLLCHAR_TERMINAL_SERVER_AWARE |
                    (reloc_sz > 0u ? (PE_DLLCHAR_DYNAMIC_BASE | PE_DLLCHAR_HIGH_ENTROPY_VA) : 0u);
    }
    pir_bb_u16_le(&out, dll_chars);
    pir_bb_u64_le(&out, UINT64_C(0x100000)); /* SizeOfStackReserve = 1 MiB */
    pir_bb_u64_le(&out, UINT64_C(0x1000));   /* SizeOfStackCommit  = 4 KiB */
    pir_bb_u64_le(&out, UINT64_C(0x100000)); /* SizeOfHeapReserve  = 1 MiB */
    pir_bb_u64_le(&out, UINT64_C(0x1000));   /* SizeOfHeapCommit   = 4 KiB */
    pir_bb_u32_le(&out, 0u);                 /* LoaderFlags */
    pir_bb_u32_le(&out, 16u);                /* NumberOfRvaAndSizes */

    /* 16 Data Directories (8 bytes each) */
    for (uint32_t d = 0u; d < 16u; ++d) {
        if (d == PE_DIR_IMPORT && idata_sz > 0u) {
            pir_bb_u32_le(&out, idata_rva); pir_bb_u32_le(&out, idata_sz);
        } else if (d == PE_DIR_BASERELOC && reloc_sz > 0u) {
            pir_bb_u32_le(&out, reloc_rva); pir_bb_u32_le(&out, reloc_sz);
        } else if (d == PE_DIR_TLS && has_tls) {
            pir_bb_u32_le(&out, tls_dir_rva); pir_bb_u32_le(&out, 40u);
        } else if (d == PE_DIR_IAT && iat_sz > 0u) {
            pir_bb_u32_le(&out, iat_rva); pir_bb_u32_le(&out, iat_sz);
        } else {
            pir_bb_u32_le(&out, 0u); pir_bb_u32_le(&out, 0u);
        }
    }

    /* Compute raw file offsets & emit Section Headers (40 bytes each) */
    uint32_t cur_foff = hdr_sz;
    for (uint32_t ai = 0u; ai < nactive; ++ai) {
        PirLdOutSec *os = &ctx->out_secs[active_secs[ai]];
        uint32_t rva = (uint32_t)(os->vaddr - image_base);
        uint32_t raw_sz = os->is_noload ? 0u : (uint32_t)pir_align_up_u64(os->len, file_align);
        uint32_t foff   = os->is_noload ? 0u : cur_foff;
        os->file_off    = foff;
        cur_foff       += raw_sz;

        uint32_t chars = COFF_SCN_MEM_READ;
        if (os->flags & LD_SEC_EXEC)   chars |= COFF_SCN_CNT_CODE | COFF_SCN_MEM_EXECUTE;
        else if (os->is_noload)        chars |= COFF_SCN_CNT_UNINITIALIZED_DATA;
        else                           chars |= COFF_SCN_CNT_INITIALIZED_DATA;
        if (os->flags & LD_SEC_WRITE)  chars |= COFF_SCN_MEM_WRITE;
        if (strcmp(os->name, ".reloc") == 0) chars |= COFF_SCN_MEM_DISCARDABLE;

        pir_bb_fixed8(&out, os->name);
        pir_bb_u32_le(&out, (uint32_t)os->len); /* VirtualSize */
        pir_bb_u32_le(&out, rva);               /* VirtualAddress */
        pir_bb_u32_le(&out, raw_sz);            /* SizeOfRawData */
        pir_bb_u32_le(&out, foff);              /* PointerToRawData */
        pir_bb_u32_le(&out, 0u);                /* PointerToRelocations */
        pir_bb_u32_le(&out, 0u);                /* PointerToLinenumbers */
        pir_bb_u16_le(&out, 0u);                /* NumberOfRelocations */
        pir_bb_u16_le(&out, 0u);                /* NumberOfLinenumbers */
        pir_bb_u32_le(&out, chars);             /* Characteristics */
    }

    pir_bb_align(&out, file_align);
    for (uint32_t ai = 0u; ai < nactive; ++ai) {
        const PirLdOutSec *os = &ctx->out_secs[active_secs[ai]];
        if (os->is_noload) continue;
        if (os->len > 0u && os->buf) pir_bb_append(&out, os->buf, (size_t)os->len);
        pir_bb_align(&out, file_align);
    }

    ok = pir_obj_write_exec_file(ctx->output_path, out.data, out.len);
    if (!ok) pir_ld_error(ctx, "cannot write PE32+ executable '%s'", ctx->output_path);

    free(active_secs);
    free(out.data);
    free(imps);
    free(baserelocs);
    return ok;
}
