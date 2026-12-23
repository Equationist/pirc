/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/asm_common.h"

/* =========================================================================
 * Mach-O 64-bit Relocatable Object Writer (macOS ARM64 & x86-64)
 * Mach-O constants live in obj/obj_fmt.h.
 * ========================================================================= */

static bool macho_copy_trimmed(char *dst, size_t cap, const char *s, size_t len) {
    while (len > 0u && (*s == ' ' || *s == '\t')) { s++; len--; }
    while (len > 0u && (s[len - 1u] == ' ' || s[len - 1u] == '\t')) { len--; }
    if (len >= cap) {
        if (cap > 0u) {
            memcpy(dst, s, cap - 1u);
            dst[cap - 1u] = '\0';
        }
        return false;
    }
    memcpy(dst, s, len);
    dst[len] = '\0';
    return true;
}

static bool macho_parse_sec_type(const char *t, uint32_t *out) {
    static const struct { const char *name; uint32_t val; } TYPES[] = {
        { "regular",                MACHO_S_REGULAR },
        { "zerofill",               MACHO_S_ZEROFILL },
        { "cstring_literals",       MACHO_S_CSTRING_LITERALS },
        { "4byte_literals",         MACHO_S_4BYTE_LITERALS },
        { "8byte_literals",         MACHO_S_8BYTE_LITERALS },
        { "16byte_literals",        MACHO_S_16BYTE_LITERALS },
        { "mod_init_funcs",         MACHO_S_MOD_INIT_FUNC_PTRS },
        { "mod_term_funcs",         MACHO_S_MOD_TERM_FUNC_PTRS },
        { "coalesced",              MACHO_S_COALESCED },
        { "thread_local_regular",   MACHO_S_THREAD_LOCAL_REGULAR },
        { "thread_local_zerofill",  MACHO_S_THREAD_LOCAL_ZEROFILL },
        { "thread_local_variables", MACHO_S_THREAD_LOCAL_VARIABLES },
    };
    for (size_t i = 0u; i < sizeof(TYPES) / sizeof(TYPES[0]); ++i) {
        if (strcmp(t, TYPES[i].name) == 0) {
            *out = TYPES[i].val;
            return true;
        }
    }
    return false;
}

static uint32_t macho_parse_sec_attrs(const char *a) {
    static const struct { const char *name; uint32_t bit; } ATTRS[] = {
        { "pure_instructions", MACHO_S_ATTR_PURE_INSTS },
        { "some_instructions", MACHO_S_ATTR_SOME_INSTS },
        { "no_dead_strip",     MACHO_S_ATTR_NO_DEAD_STRIP },
        { "live_support",      MACHO_S_ATTR_LIVE_SUPPORT },
        { "strip_static_syms", MACHO_S_ATTR_STRIP_STATIC_SYMS },
        { "debug",             MACHO_S_ATTR_DEBUG },
    };
    uint32_t flags = 0u;
    const char *p = a;
    while (*p) {
        const char *bar = strchr(p, '+');
        size_t len = bar ? (size_t)(bar - p) : strlen(p);
        char tok[32];
        (void)macho_copy_trimmed(tok, sizeof(tok), p, len);
        for (size_t i = 0u; i < sizeof(ATTRS) / sizeof(ATTRS[0]); ++i) {
            if (strcmp(tok, ATTRS[i].name) == 0) {
                flags |= ATTRS[i].bit;
                break;
            }
        }
        if (!bar) break;
        p = bar + 1;
    }
    return flags;
}

static bool macho_sec_info(const PirObjSec *s, char seg[17], char sec[17], uint32_t *flags) {
    static const struct {
        const char *seg;
        const char *sec;
        uint32_t    flags;
        uint32_t    nobits_flags;
    } STD_SECS[] = {
        [PIR_SEC_TEXT]       = { "__TEXT", "__text",          MACHO_S_REGULAR | MACHO_S_ATTR_PURE_INSTS | MACHO_S_ATTR_SOME_INSTS, 0u },
        [PIR_SEC_RODATA]     = { "__TEXT", "__const",         MACHO_S_REGULAR,                0u },
        [PIR_SEC_DATA]       = { "__DATA", "__data",          MACHO_S_REGULAR,                0u },
        [PIR_SEC_BSS]        = { "__DATA", "__bss",           MACHO_S_REGULAR,                MACHO_S_ZEROFILL },
        [PIR_SEC_TDATA]      = { "__DATA", "__thread_data",   MACHO_S_THREAD_LOCAL_REGULAR,   0u },
        [PIR_SEC_TBSS]       = { "__DATA", "__thread_bss",    MACHO_S_THREAD_LOCAL_REGULAR,   MACHO_S_THREAD_LOCAL_ZEROFILL },
        [PIR_SEC_TLV_VARS]   = { "__DATA", "__thread_vars",   MACHO_S_THREAD_LOCAL_VARIABLES, 0u },
        [PIR_SEC_INIT_ARRAY] = { "__DATA", "__mod_init_func", MACHO_S_MOD_INIT_FUNC_PTRS,     0u },
        [PIR_SEC_FINI_ARRAY] = { "__DATA", "__mod_term_func", MACHO_S_MOD_TERM_FUNC_PTRS,     0u },
    };
    memset(seg, 0, 17u);
    memset(sec, 0, 17u);
    if (s->kind != PIR_SEC_CUSTOM && (size_t)s->kind < sizeof(STD_SECS) / sizeof(STD_SECS[0])) {
        const char *sn = STD_SECS[s->kind].seg;
        const char *sc = STD_SECS[s->kind].sec;
        snprintf(seg, 17u, "%s", sn);
        snprintf(sec, 17u, "%s", sc);
        *flags = (s->is_nobits && STD_SECS[s->kind].nobits_flags != 0u)
                 ? STD_SECS[s->kind].nobits_flags
                 : STD_SECS[s->kind].flags;
        return true;
    }
    if (s->kind == PIR_SEC_CUSTOM) {
            const char *c1 = strchr(s->name, ',');
            if (c1) {
                if (!macho_copy_trimmed(seg, 17u, s->name, (size_t)(c1 - s->name)) || seg[0] == '\0') {
                    fprintf(stderr, "error: Mach-O segment name in '%s' is empty or exceeds 16 bytes\n", s->name);
                    return false;
                }
                const char *p2 = c1 + 1;
                const char *c2 = strchr(p2, ',');
                if (!macho_copy_trimmed(sec, 17u, p2, c2 ? (size_t)(c2 - p2) : strlen(p2)) || sec[0] == '\0') {
                    fprintf(stderr, "error: Mach-O section name in '%s' is empty or exceeds 16 bytes\n", s->name);
                    return false;
                }
                uint32_t f_type = 0u;
                bool has_explicit_type = false;
                uint32_t f_attrs = 0u;
                if (c2) {
                    const char *p3 = c2 + 1;
                    const char *c3 = strchr(p3, ',');
                    char type_buf[32];
                    (void)macho_copy_trimmed(type_buf, sizeof(type_buf), p3, c3 ? (size_t)(c3 - p3) : strlen(p3));
                    if (type_buf[0] != '\0') {
                        has_explicit_type = macho_parse_sec_type(type_buf, &f_type);
                        if (!has_explicit_type) f_attrs |= macho_parse_sec_attrs(type_buf);
                    }
                    if (c3) {
                        f_attrs |= macho_parse_sec_attrs(c3 + 1);
                    }
                }
                if (has_explicit_type) {
                    if (s->is_exec) f_attrs |= (MACHO_S_ATTR_PURE_INSTS | MACHO_S_ATTR_SOME_INSTS);
                    *flags = f_type | f_attrs;
                    return true;
                }
                if (s->is_exec) {
                    *flags = MACHO_S_REGULAR | MACHO_S_ATTR_PURE_INSTS | MACHO_S_ATTR_SOME_INSTS | f_attrs;
                } else if (s->is_tls) {
                    *flags = (s->is_nobits ? MACHO_S_THREAD_LOCAL_ZEROFILL : MACHO_S_THREAD_LOCAL_REGULAR) | f_attrs;
                } else if (s->is_nobits && strcmp(seg, "__TEXT") != 0) {
                    *flags = MACHO_S_ZEROFILL | f_attrs;
                } else {
                    *flags = MACHO_S_REGULAR | f_attrs;
                }
                return true;
            }
            const char *mseg = NULL, *msec = NULL, *mtype = NULL;
            if (pir_asm_map_elf_to_macho_sec(s->name, s->is_exec, s->is_write, s->is_nobits,
                                             &mseg, &msec, &mtype)) {
                snprintf(seg, 17u, "%s", mseg);
                snprintf(sec, 17u, "%s", msec);
                if (mtype && strcmp(mtype, "mod_init_funcs") == 0) {
                    *flags = MACHO_S_MOD_INIT_FUNC_PTRS;
                } else if (mtype && strcmp(mtype, "mod_term_funcs") == 0) {
                    *flags = MACHO_S_MOD_TERM_FUNC_PTRS;
                } else if (mtype && strcmp(mtype, "zerofill") == 0) {
                    *flags = MACHO_S_ZEROFILL;
                } else if (s->is_exec || (mtype && strcmp(mtype, "regular,pure_instructions") == 0)) {
                    *flags = MACHO_S_REGULAR | MACHO_S_ATTR_PURE_INSTS | MACHO_S_ATTR_SOME_INSTS;
                } else {
                    *flags = MACHO_S_REGULAR;
                }
                return true;
            }
            size_t nlen = strlen(s->name);
            if (nlen == 0u || nlen > 16u) {
                fprintf(stderr, "error: Mach-O custom section name '%s' is empty or exceeds 16 bytes\n", s->name);
                return false;
            }
            snprintf(seg, 17u, "%s", s->is_exec ? "__TEXT" : "__DATA");
            snprintf(sec, 17u, "%s", s->name);
            if (s->is_exec) {
                *flags = MACHO_S_REGULAR | MACHO_S_ATTR_PURE_INSTS | MACHO_S_ATTR_SOME_INSTS;
            } else if (s->is_tls) {
                *flags = s->is_nobits ? MACHO_S_THREAD_LOCAL_ZEROFILL : MACHO_S_THREAD_LOCAL_REGULAR;
            } else {
                *flags = s->is_nobits ? MACHO_S_ZEROFILL : MACHO_S_REGULAR;
            }
            return true;
    }
    snprintf(seg, 17u, "__DATA");
    snprintf(sec, 17u, "__data");
    *flags = MACHO_S_REGULAR;
    return true;
}

static bool macho_sec_is_zerofill(const PirObjSec *s, bool *out_zf) {
    char seg[17], sec[17];
    uint32_t flags = 0u;
    if (!macho_sec_info(s, seg, sec, &flags)) return false;
    uint32_t stype = flags & 0xFFu;
    *out_zf = (stype == MACHO_S_ZEROFILL || stype == MACHO_S_THREAD_LOCAL_ZEROFILL);
    return true;
}

static uint32_t macho_str_add(PirByteBuf *st, const char *name, bool raw_name) {
    if (st->len == 0u) pir_bb_u8(st, 0u);
    uint32_t off = (uint32_t)st->len;
    if (!raw_name) pir_bb_u8(st, '_');
    pir_bb_append(st, name, strlen(name) + 1u);
    return off;
}

static void emit_nlist64(PirByteBuf *out, uint32_t n_strx, uint8_t n_type,
                         uint8_t n_sect, uint16_t n_desc, uint64_t n_value) {
    pir_bb_u32_le(out, n_strx);
    pir_bb_u8(out, n_type);
    pir_bb_u8(out, n_sect);
    pir_bb_u16_le(out, n_desc);
    pir_bb_u64_le(out, n_value);
}

static void emit_macho_reloc(PirByteBuf *out, uint32_t r_address, uint32_t r_symbolnum,
                             uint32_t r_pcrel, uint32_t r_length,
                             uint32_t r_extern, uint32_t r_type) {
    uint32_t word1 = (r_symbolnum & 0x00FFFFFFu)
                   | ((r_pcrel & 1u) << 24u)
                   | ((r_length & 3u) << 25u)
                   | ((r_extern & 1u) << 27u)
                   | ((r_type & 0xFu) << 28u);
    pir_bb_u32_le(out, r_address);
    pir_bb_u32_le(out, word1);
}

static bool macho_patch_u32_cow(const PirObj *obj, uint8_t **sec_copies, const bool *sec_zf,
                                uint32_t si, uint64_t off, uint32_t v) {
    const PirObjSec *s = &obj->secs[si];
    if (sec_zf[si] || off > s->len || 4u > s->len - off) return false;
    const uint8_t *ro = sec_copies[si] ? sec_copies[si] : (!s->is_nobits ? s->data : NULL);
    uint32_t cur = ro ? pir_buf_read_u32(ro + off, false) : 0u;
    if (cur == v) return true;
    return pir_obj_patch_sec_u32(s, pir_obj_sec_mutable(obj, sec_copies, si), off, v, false);
}

static bool macho_patch_u64_cow(const PirObj *obj, uint8_t **sec_copies, const bool *sec_zf,
                                uint32_t si, uint64_t off, uint64_t v) {
    const PirObjSec *s = &obj->secs[si];
    if (sec_zf[si] || off > s->len || 8u > s->len - off) return false;
    const uint8_t *ro = sec_copies[si] ? sec_copies[si] : (!s->is_nobits ? s->data : NULL);
    uint64_t cur = ro ? pir_buf_read_u64(ro + off, false) : 0u;
    if (cur == v) return true;
    return pir_obj_patch_sec_u64(s, pir_obj_sec_mutable(obj, sec_copies, si), off, v, false);
}

static const struct {
    uint8_t rtype;
    uint8_t pcrel;
    bool    allow_addend;
    bool    valid;
} MACHO_A64_RELOC_MAP[] = {
    [PIR_REL_A64_CALL26]        = { ARM64_RELOC_BRANCH26,           1u, false, true },
    [PIR_REL_A64_JUMP26]        = { ARM64_RELOC_BRANCH26,           1u, false, true },
    [PIR_REL_A64_ADR_PREL_PG21] = { ARM64_RELOC_PAGE21,             1u, true,  true },
    [PIR_REL_A64_ADD_LO12]      = { ARM64_RELOC_PAGEOFF12,          0u, true,  true },
    [PIR_REL_A64_LDST32_LO12]   = { ARM64_RELOC_PAGEOFF12,          0u, true,  true },
    [PIR_REL_A64_LDST64_LO12]   = { ARM64_RELOC_PAGEOFF12,          0u, true,  true },
    [PIR_REL_A64_GOT_PG21]      = { ARM64_RELOC_GOT_LOAD_PAGE21,    1u, false, true },
    [PIR_REL_A64_GOT_LO12]      = { ARM64_RELOC_GOT_LOAD_PAGEOFF12, 0u, false, true },
    [PIR_REL_A64_TLVP_PG21]     = { ARM64_RELOC_TLVP_LOAD_PAGE21,   1u, false, true },
    [PIR_REL_A64_TLVP_LO12]     = { ARM64_RELOC_TLVP_LOAD_PAGEOFF12,0u, false, true },
};

static const struct {
    uint8_t rtype;
    uint8_t pcrel;
    int8_t  extra;
    bool    valid;
} MACHO_X64_RELOC_MAP[] = {
    [PIR_REL_ABS32]        = { X86_64_RELOC_UNSIGNED, 0u, 0, true },
    [PIR_REL_X64_PLT32]    = { X86_64_RELOC_BRANCH,   1u, 0, true },
    [PIR_REL_X64_PC32]     = { X86_64_RELOC_SIGNED,   1u, 0, true },
    [PIR_REL_X64_PC32_1]   = { X86_64_RELOC_SIGNED_1, 1u, 1, true },
    [PIR_REL_X64_PC32_2]   = { X86_64_RELOC_SIGNED_2, 1u, 2, true },
    [PIR_REL_X64_PC32_4]   = { X86_64_RELOC_SIGNED_4, 1u, 4, true },
    [PIR_REL_X64_GOTPCREL] = { X86_64_RELOC_GOT_LOAD, 1u, 0, true },
    [PIR_REL_X64_TLV]      = { X86_64_RELOC_TLV,      1u, 0, true },
};

bool pir_obj_write_macho(const PirObj *obj, const PirTargetSpec *target, const char *output_path) {
    bool is_arm64 = (target->arch == PIR_ARCH_ARM64);
    bool is_x64   = (target->arch == PIR_ARCH_X86_64);
    if (!is_arm64 && !is_x64) return false;

    uint32_t nsec = obj->sec_len;
    if (nsec > 255u) return false; /* Mach-O nlist_64.n_sect is 1-byte (1..255) */
    if (obj->sym_len > 0x00FFFFFFu) return false; /* Mach-O r_symbolnum is 24-bit */

    /* Reorder sections so all file-backed sections precede zerofill sections, as required by Mach-O. */
    uint32_t *sec_order  = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    uint32_t *old_to_new = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    uint64_t *sec_vmaddr = (uint64_t *)calloc(nsec + 1u, sizeof(uint64_t));
    uint32_t *sec_p2al   = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    bool     *sec_zf     = (bool *)calloc(nsec + 1u, sizeof(bool));
    if (!sec_order || !old_to_new || !sec_vmaddr || !sec_p2al || !sec_zf) abort();

    uint32_t out_n = 0u;
    bool reloc_ok = true;
    for (uint32_t oi = 0u; oi < nsec; ++oi) {
        if (!macho_sec_is_zerofill(&obj->secs[oi], &sec_zf[oi])) {
            reloc_ok = false;
            break;
        }
        if (!sec_zf[oi]) {
            old_to_new[oi] = out_n;
            sec_order[out_n++] = oi;
        }
    }
    for (uint32_t oi = 0u; oi < nsec && reloc_ok; ++oi) {
        if (sec_zf[oi]) {
            old_to_new[oi] = out_n;
            sec_order[out_n++] = oi;
        }
    }

    uint8_t **sec_copies = (uint8_t **)calloc(nsec + 1u, sizeof(uint8_t *));
    if (!sec_copies) abort();

    uint64_t cur_vm = 0u;
    uint64_t max_file_al = 16u;
    for (uint32_t ni = 0u; ni < nsec && reloc_ok; ++ni) {
        uint32_t oi = sec_order[ni];
        const PirObjSec *s = &obj->secs[oi];
        uint32_t al = s->align > 0u ? s->align : 1u;
        uint32_t p2 = pir_log2_align_u32(al);
        if (p2 > 30u) p2 = 30u;
        sec_p2al[oi] = p2;
        uint64_t mask = (UINT64_C(1) << p2) - 1u;
        if (cur_vm > UINT64_MAX - mask) {
            reloc_ok = false;
            break;
        }
        cur_vm = (cur_vm + mask) & ~mask;
        sec_vmaddr[oi] = cur_vm;
        if (s->len > UINT64_MAX - cur_vm) {
            reloc_ok = false;
            break;
        }
        cur_vm += s->len;
        if (!sec_zf[oi]) {
            uint64_t sec_al = UINT64_C(1) << p2;
            if (sec_al > max_file_al) max_file_al = sec_al;
        }
    }
    uint64_t vmsize = cur_vm;

    /* Order symbols as required by LC_DYSYMTAB:
     *   1. Local defined symbols
     *   2. External defined symbols (GLOBAL, WEAK, HIDDEN)
     *   3. Undefined external symbols
     */
    PirByteBuf strtab = { 0 };
    PirByteBuf symtab = { 0 };
    pir_bb_u8(&strtab, 0u);
    uint32_t *sym_map = (uint32_t *)calloc(obj->sym_len + 1u, sizeof(uint32_t));
    if (!sym_map) abort();

    uint32_t n_local = 0u, n_extdef = 0u, n_undef = 0u;
    uint32_t cur_sym = 0u;

    for (uint32_t i = 0u; i < obj->sym_len && reloc_ok; ++i) {
        const PirObjSym *sy = &obj->syms[i];
        if (!sy->is_defined || sy->bind != PIR_SYM_LOCAL) continue;
        if (sy->sec_idx >= nsec) {
            reloc_ok = false;
            break;
        }
        uint32_t sx = macho_str_add(&strtab, sy->name, sy->raw_name);
        emit_nlist64(&symtab, sx, MACHO_N_SECT, (uint8_t)(old_to_new[sy->sec_idx] + 1u), 0u,
                     sec_vmaddr[sy->sec_idx] + sy->offset);
        sym_map[i] = cur_sym++;
        n_local++;
    }
    for (uint32_t i = 0u; i < obj->sym_len && reloc_ok; ++i) {
        const PirObjSym *sy = &obj->syms[i];
        if (!sy->is_defined || sy->bind == PIR_SYM_LOCAL) continue;
        if (sy->sec_idx >= nsec) {
            reloc_ok = false;
            break;
        }
        uint32_t sx = macho_str_add(&strtab, sy->name, sy->raw_name);
        uint8_t ntype = MACHO_N_SECT | MACHO_N_EXT;
        uint16_t ndesc = 0u;
        if (sy->bind == PIR_SYM_HIDDEN) ntype |= MACHO_N_PEXT;
        if (sy->bind == PIR_SYM_WEAK)   ndesc |= MACHO_N_WEAK_DEF;
        emit_nlist64(&symtab, sx, ntype, (uint8_t)(old_to_new[sy->sec_idx] + 1u), ndesc,
                     sec_vmaddr[sy->sec_idx] + sy->offset);
        sym_map[i] = cur_sym++;
        n_extdef++;
    }
    for (uint32_t i = 0u; i < obj->sym_len && reloc_ok; ++i) {
        const PirObjSym *sy = &obj->syms[i];
        if (sy->is_defined) continue;
        uint32_t sx = macho_str_add(&strtab, sy->name, sy->raw_name);
        uint16_t ndesc = (sy->bind == PIR_SYM_WEAK_UNDEF) ? MACHO_N_WEAK_REF : 0u;
        emit_nlist64(&symtab, sx, MACHO_N_UNDF | MACHO_N_EXT, 0u, ndesc, 0u);
        sym_map[i] = cur_sym++;
        n_undef++;
    }
    pir_bb_align(&strtab, 4u);

    /* Build per-section Mach-O relocation arrays */
    PirByteBuf *rel_bufs = (PirByteBuf *)calloc(nsec + 1u, sizeof(PirByteBuf));
    if (!rel_bufs) abort();

    for (uint32_t si = 0u; si < nsec && reloc_ok; ++si) {
        const PirObjSec *s = &obj->secs[si];
        for (uint32_t ri = 0u; ri < s->reloc_len; ++ri) {
            const PirObjReloc *r = &s->relocs[ri];
            if (r->sym_idx >= obj->sym_len || r->offset > UINT32_MAX) {
                reloc_ok = false;
                break;
            }
            uint32_t msym = sym_map[r->sym_idx];
            uint32_t addr = (uint32_t)r->offset;

            if (r->kind == PIR_REL_REL32 && r->sub_sym_idx != UINT32_MAX) {
                if (r->sub_sym_idx >= obj->sym_len ||
                    r->addend < INT32_MIN || r->addend > INT32_MAX) {
                    reloc_ok = false;
                    break;
                }
                if (r->sym_idx == r->sub_sym_idx) {
                    if (!macho_patch_u32_cow(obj, sec_copies, sec_zf, si, r->offset,
                                             (uint32_t)(int32_t)r->addend)) {
                        reloc_ok = false;
                        break;
                    }
                    continue;
                }
                const PirObjSym *a = &obj->syms[r->sym_idx];
                const PirObjSym *b = &obj->syms[r->sub_sym_idx];
                if (!a->is_defined || !b->is_defined) {
                    reloc_ok = false;
                    break;
                }
                /* Under MH_SUBSECTIONS_VIA_SYMBOLS, distinct symbols form independent atoms even
                 * within the same section; always emit SUBTRACTOR + UNSIGNED so ld64 can relocate. */
                if (!macho_patch_u32_cow(obj, sec_copies, sec_zf, si, r->offset,
                                         (uint32_t)(int32_t)r->addend)) {
                    reloc_ok = false;
                    break;
                }
                uint32_t sub_type = is_arm64 ? ARM64_RELOC_SUBTRACTOR : X86_64_RELOC_SUBTRACTOR;
                emit_macho_reloc(&rel_bufs[si], addr, sym_map[r->sub_sym_idx], 0u, 2u, 1u, sub_type);
                emit_macho_reloc(&rel_bufs[si], addr, msym, 0u, 2u, 1u, 0u);
                continue;
            }

            if (r->kind == PIR_REL_ABS64) {
                if (!macho_patch_u64_cow(obj, sec_copies, sec_zf, si, r->offset, (uint64_t)r->addend)) {
                    reloc_ok = false;
                    break;
                }
                emit_macho_reloc(&rel_bufs[si], addr, msym, 0u, 3u, 1u,
                                 is_arm64 ? ARM64_RELOC_UNSIGNED : X86_64_RELOC_UNSIGNED);
                continue;
            }

            size_t rk = (size_t)r->kind;
            if (is_arm64) {
                if (r->kind == PIR_REL_ABS32) {
                    if (r->addend < INT32_MIN || r->addend > INT32_MAX ||
                        !macho_patch_u32_cow(obj, sec_copies, sec_zf, si, r->offset,
                                             (uint32_t)(int32_t)r->addend)) {
                        reloc_ok = false;
                        break;
                    }
                    emit_macho_reloc(&rel_bufs[si], addr, msym, 0u, 2u, 1u, ARM64_RELOC_UNSIGNED);
                } else if (rk < sizeof(MACHO_A64_RELOC_MAP) / sizeof(MACHO_A64_RELOC_MAP[0]) &&
                           MACHO_A64_RELOC_MAP[rk].valid) {
                    if (sec_zf[si] || r->offset > s->len || 4u > s->len - r->offset) {
                        reloc_ok = false;
                        break;
                    }
                    if (r->addend != 0) {
                        if (!MACHO_A64_RELOC_MAP[rk].allow_addend ||
                            r->addend < -(INT64_C(1) << 23) ||
                            r->addend > ((INT64_C(1) << 23) - 1)) {
                            reloc_ok = false;
                            break;
                        }
                        emit_macho_reloc(&rel_bufs[si], addr,
                                         (uint32_t)(int32_t)r->addend & 0xFFFFFFu,
                                         0u, 2u, 0u, ARM64_RELOC_ADDEND);
                    }
                    emit_macho_reloc(&rel_bufs[si], addr, msym,
                                     MACHO_A64_RELOC_MAP[rk].pcrel, 2u, 1u,
                                     MACHO_A64_RELOC_MAP[rk].rtype);
                } else {
                    reloc_ok = false;
                    break;
                }
            } else {
                /* x86-64 Mach-O */
                if (rk >= sizeof(MACHO_X64_RELOC_MAP) / sizeof(MACHO_X64_RELOC_MAP[0]) ||
                    !MACHO_X64_RELOC_MAP[rk].valid) {
                    reloc_ok = false;
                    break;
                }
                int64_t patch_val = r->addend - MACHO_X64_RELOC_MAP[rk].extra;
                if (patch_val < INT32_MIN || patch_val > INT32_MAX ||
                    !macho_patch_u32_cow(obj, sec_copies, sec_zf, si, r->offset,
                                         (uint32_t)(int32_t)patch_val)) {
                    reloc_ok = false;
                    break;
                }
                emit_macho_reloc(&rel_bufs[si], addr, msym,
                                 MACHO_X64_RELOC_MAP[rk].pcrel, 2u, 1u,
                                 MACHO_X64_RELOC_MAP[rk].rtype);
            }
            if (!reloc_ok) break;
        }
    }

    uint32_t *sec_fileoff = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    uint32_t *rel_fileoff = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    if (!sec_fileoff || !rel_fileoff) abort();

    PirByteBuf body = { 0 };
    PirByteBuf out  = { 0 };
    bool ok = false;

    if (reloc_ok && strtab.len <= UINT32_MAX) {
        /* Compute layout:
         *   mach_header_64 (32)
         *   LC_SEGMENT_64 (72 + 80 * nsec)
         *   LC_BUILD_VERSION (24)
         *   LC_SYMTAB (24)
         *   LC_DYSYMTAB (80)
         *   section data (aligned to max_file_al so sec_fileoff - seg_fileoff == sec_vmaddr)
         *   relocation entries (aligned to 4)
         *   symtab (aligned to 8)
         *   strtab
         */
        uint32_t seg_cmdsize   = 72u + 80u * nsec;
        uint32_t build_cmdsize = 24u;
        uint32_t sym_cmdsize   = 24u;
        uint32_t dysym_cmdsize = 80u;
        uint32_t sizeofcmds    = seg_cmdsize + build_cmdsize + sym_cmdsize + dysym_cmdsize;

        uint32_t data_base = 32u + sizeofcmds;
        uint64_t seg_fileoff = ((uint64_t)data_base + (max_file_al - 1u)) & ~(max_file_al - 1u);
        pir_bb_zeros(&body, (size_t)(seg_fileoff - (uint64_t)data_base));

        bool layout_ok = true;
        for (uint32_t ni = 0u; ni < nsec && layout_ok; ++ni) {
            uint32_t oi = sec_order[ni];
            const PirObjSec *s = &obj->secs[oi];
            if (!sec_zf[oi]) {
                if (sec_vmaddr[oi] > UINT64_MAX - seg_fileoff) {
                    layout_ok = false;
                    break;
                }
                uint64_t target_off = seg_fileoff + sec_vmaddr[oi];
                if (target_off > UINT32_MAX) {
                    layout_ok = false;
                    break;
                }
                uint64_t cur_off = (uint64_t)data_base + (uint64_t)body.len;
                if (target_off > cur_off) {
                    pir_bb_zeros(&body, (size_t)(target_off - cur_off));
                }
                sec_fileoff[oi] = (uint32_t)target_off;
                if (s->len > 0u) {
                    const uint8_t *sdata = sec_copies[oi] ? sec_copies[oi]
                                         : (!s->is_nobits ? s->data : NULL);
                    if (sdata) pir_bb_append(&body, sdata, (size_t)s->len);
                    else       pir_bb_zeros(&body, (size_t)s->len);
                }
            }
        }
        uint64_t seg_filesize = ((uint64_t)data_base + (uint64_t)body.len) - seg_fileoff;

        for (uint32_t ni = 0u; ni < nsec && layout_ok; ++ni) {
            uint32_t oi = sec_order[ni];
            if (rel_bufs[oi].len > 0u) {
                if ((rel_bufs[oi].len / 8u) > UINT32_MAX) {
                    layout_ok = false;
                    break;
                }
                size_t abs_pos = (size_t)data_base + body.len;
                size_t rem = abs_pos & 3u;
                if (rem != 0u) pir_bb_zeros(&body, 4u - rem);
                uint64_t rpos = (uint64_t)data_base + (uint64_t)body.len;
                if (rpos > UINT32_MAX) {
                    layout_ok = false;
                    break;
                }
                rel_fileoff[oi] = (uint32_t)rpos;
                pir_bb_append(&body, rel_bufs[oi].data, rel_bufs[oi].len);
            }
        }

        {
            size_t abs_pos = (size_t)data_base + body.len;
            size_t rem = abs_pos & 7u;
            if (rem != 0u) pir_bb_zeros(&body, 8u - rem);
        }
        uint64_t symoff64 = (uint64_t)data_base + (uint64_t)body.len;
        if (symoff64 > UINT32_MAX) layout_ok = false;
        uint32_t symoff = (uint32_t)symoff64;
        pir_bb_append(&body, symtab.data, symtab.len);

        uint64_t stroff64 = (uint64_t)data_base + (uint64_t)body.len;
        if (stroff64 > UINT32_MAX) layout_ok = false;
        uint32_t stroff = (uint32_t)stroff64;
        pir_bb_append(&body, strtab.data, strtab.len);

        if (layout_ok) {
            /* Emit header + load commands */
            pir_bb_u32_le(&out, MACHO_MAGIC_64);
            pir_bb_u32_le(&out, is_arm64 ? MACHO_CPU_TYPE_ARM64 : MACHO_CPU_TYPE_X86_64);
            pir_bb_u32_le(&out, is_arm64 ? MACHO_CPU_SUBTYPE_ARM64_ALL : MACHO_CPU_SUBTYPE_X86_64_ALL);
            pir_bb_u32_le(&out, MACHO_MH_OBJECT);
            pir_bb_u32_le(&out, 4u); /* ncmds */
            pir_bb_u32_le(&out, sizeofcmds);
            pir_bb_u32_le(&out, MACHO_MH_SUBSECTIONS_VIA_SYM);
            pir_bb_u32_le(&out, 0u); /* reserved */

            /* 1. LC_SEGMENT_64 */
            pir_bb_u32_le(&out, MACHO_LC_SEGMENT_64);
            pir_bb_u32_le(&out, seg_cmdsize);
            pir_bb_fixed16(&out, ""); /* unnamed segment for MH_OBJECT */
            pir_bb_u64_le(&out, 0u);  /* vmaddr */
            pir_bb_u64_le(&out, vmsize);
            pir_bb_u64_le(&out, seg_fileoff);
            pir_bb_u64_le(&out, seg_filesize);
            pir_bb_u32_le(&out, 7u); /* maxprot = rwx */
            pir_bb_u32_le(&out, 7u); /* initprot = rwx */
            pir_bb_u32_le(&out, nsec);
            pir_bb_u32_le(&out, 0u); /* flags */

            for (uint32_t ni = 0u; ni < nsec; ++ni) {
                uint32_t oi = sec_order[ni];
                const PirObjSec *s = &obj->secs[oi];
                char seg[17], sec[17];
                uint32_t flags = 0u;
                (void)macho_sec_info(s, seg, sec, &flags);
                pir_bb_fixed16(&out, sec);
                pir_bb_fixed16(&out, seg);
                pir_bb_u64_le(&out, sec_vmaddr[oi]);
                pir_bb_u64_le(&out, s->len);
                pir_bb_u32_le(&out, sec_fileoff[oi]);
                pir_bb_u32_le(&out, sec_p2al[oi]);
                pir_bb_u32_le(&out, rel_fileoff[oi]);
                pir_bb_u32_le(&out, (uint32_t)(rel_bufs[oi].len / 8u));
                pir_bb_u32_le(&out, flags);
                pir_bb_u32_le(&out, 0u); /* reserved1 */
                pir_bb_u32_le(&out, 0u); /* reserved2 */
                pir_bb_u32_le(&out, 0u); /* reserved3 */
            }

            /* 2. LC_BUILD_VERSION (macOS 14.0 minos, 14.0 sdk) */
            pir_bb_u32_le(&out, MACHO_LC_BUILD_VERSION);
            pir_bb_u32_le(&out, build_cmdsize);
            pir_bb_u32_le(&out, MACHO_PLATFORM_MACOS);
            pir_bb_u32_le(&out, 0x000E0000u); /* minos 14.0.0 */
            pir_bb_u32_le(&out, 0x000E0000u); /* sdk 14.0.0 */
            pir_bb_u32_le(&out, 0u);          /* ntools */

            /* 3. LC_SYMTAB */
            pir_bb_u32_le(&out, MACHO_LC_SYMTAB);
            pir_bb_u32_le(&out, sym_cmdsize);
            pir_bb_u32_le(&out, symoff);
            pir_bb_u32_le(&out, n_local + n_extdef + n_undef);
            pir_bb_u32_le(&out, stroff);
            pir_bb_u32_le(&out, (uint32_t)strtab.len);

            /* 4. LC_DYSYMTAB */
            pir_bb_u32_le(&out, MACHO_LC_DYSYMTAB);
            pir_bb_u32_le(&out, dysym_cmdsize);
            pir_bb_u32_le(&out, 0u);                 /* ilocalsym */
            pir_bb_u32_le(&out, n_local);            /* nlocalsym */
            pir_bb_u32_le(&out, n_local);            /* iextdefsym */
            pir_bb_u32_le(&out, n_extdef);           /* nextdefsym */
            pir_bb_u32_le(&out, n_local + n_extdef); /* iundefsym */
            pir_bb_u32_le(&out, n_undef);            /* nundefsym */
            pir_bb_zeros(&out, 48u);                 /* remaining 12 uint32_t fields = 0 */

            pir_bb_append(&out, body.data, body.len);
            ok = pir_obj_write_file(output_path, out.data, out.len);
        }
    }

    pir_obj_free_section_clones(sec_copies, nsec);
    for (uint32_t i = 0u; i < nsec; ++i) {
        free(rel_bufs[i].data);
    }
    free(sec_order);
    free(old_to_new);
    free(sec_vmaddr);
    free(sec_p2al);
    free(sec_zf);
    free(sym_map);
    free(rel_bufs);
    free(sec_fileoff);
    free(rel_fileoff);
    free(strtab.data);
    free(symtab.data);
    free(body.data);
    free(out.data);
    return ok;
}
