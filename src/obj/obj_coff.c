/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/asm_common.h"

/* =========================================================================
 * PE/COFF Relocatable Object Writer (Windows x86-64 & ARM64)
 * ========================================================================= */

#define COFF_MACHINE_AMD64  0x8664u
#define COFF_MACHINE_ARM64  0xAA64u

#define COFF_SCN_CNT_CODE               0x00000020u
#define COFF_SCN_CNT_INITIALIZED_DATA   0x00000040u
#define COFF_SCN_CNT_UNINITIALIZED_DATA 0x00000080u
#define COFF_SCN_LNK_NRELOC_OVFL        0x01000000u
#define COFF_SCN_MEM_EXECUTE            0x20000000u
#define COFF_SCN_MEM_READ               0x40000000u
#define COFF_SCN_MEM_WRITE              0x80000000u

#define COFF_SYM_CLASS_EXTERNAL      2u
#define COFF_SYM_CLASS_STATIC        3u
#define COFF_SYM_CLASS_WEAK_EXTERNAL 105u
#define COFF_SYM_ABSOLUTE            0xFFFFu
#define COFF_WEAK_EXTERN_SEARCH_ALIAS 3u

/* AMD64 COFF relocation types */
#define IMAGE_REL_AMD64_ADDR64 0x0001u
#define IMAGE_REL_AMD64_ADDR32 0x0002u
#define IMAGE_REL_AMD64_REL32  0x0004u
#define IMAGE_REL_AMD64_SECREL 0x000Bu

/* ARM64 COFF relocation types */
#define IMAGE_REL_ARM64_ADDR32         0x0001u
#define IMAGE_REL_ARM64_BRANCH26       0x0003u
#define IMAGE_REL_ARM64_PAGEBASE_REL21 0x0004u
#define IMAGE_REL_ARM64_PAGEOFFSET_12A 0x0006u
#define IMAGE_REL_ARM64_PAGEOFFSET_12L 0x0007u
#define IMAGE_REL_ARM64_SECREL_LOW12A  0x0009u
#define IMAGE_REL_ARM64_SECREL_HIGH12A 0x000Au
#define IMAGE_REL_ARM64_ADDR64         0x000Eu
#define IMAGE_REL_ARM64_REL32          0x0011u

static uint32_t coff_str_add(PirByteBuf *st, const char *s) {
    if (st->len == 0u) pir_bb_u32_le(st, 4u); /* placeholder for 4-byte total size */
    uint32_t off = (uint32_t)st->len;
    pir_bb_append(st, s, strlen(s) + 1u);
    return off;
}

static void coff_emit_sym(PirByteBuf *symtab, PirByteBuf *strtab, const char *name,
                          uint32_t value, uint16_t sec_num, uint16_t type,
                          uint8_t sclass, uint8_t naux) {
    size_t nlen = strlen(name);
    if (nlen <= 8u) {
        uint8_t nm[8] = { 0 };
        memcpy(nm, name, nlen);
        pir_bb_append(symtab, nm, 8u);
    } else {
        uint32_t soff = coff_str_add(strtab, name);
        pir_bb_u32_le(symtab, 0u);
        pir_bb_u32_le(symtab, soff);
    }
    pir_bb_u32_le(symtab, value);
    pir_bb_u16_le(symtab, sec_num);
    pir_bb_u16_le(symtab, type);
    pir_bb_u8(symtab, sclass);
    pir_bb_u8(symtab, naux);
}

static char *coff_make_weak_default_name(const char *sym_name, const char *anchor) {
    size_t need = strlen(".weak.") + strlen(sym_name) + strlen(".default.") + strlen(anchor) + 1u;
    char *buf = (char *)malloc(need);
    if (!buf) abort();
    snprintf(buf, need, ".weak.%s.default.%s", sym_name, anchor);
    return buf;
}

static void coff_sec_name_and_flags(const PirObjSec *s, const char **out_name,
                                    uint32_t *out_flags, bool *out_nobits) {
    uint32_t p2 = pir_asm_log2_align(s->align > 0u ? s->align : 1u);
    if (p2 > 13u) p2 = 13u; /* COFF max align = 8192B (14 << 20) */
    uint32_t al_bits = (p2 + 1u) << 20u;
    *out_nobits = s->is_nobits;

    switch (s->kind) {
        case PIR_SEC_TEXT:
            *out_name  = ".text";
            *out_flags = COFF_SCN_CNT_CODE | COFF_SCN_MEM_EXECUTE | COFF_SCN_MEM_READ | al_bits;
            return;
        case PIR_SEC_RODATA:
            *out_name  = ".rdata";
            *out_flags = COFF_SCN_CNT_INITIALIZED_DATA | COFF_SCN_MEM_READ | al_bits;
            return;
        case PIR_SEC_DATA:
            *out_name  = ".data";
            *out_flags = COFF_SCN_CNT_INITIALIZED_DATA | COFF_SCN_MEM_READ | COFF_SCN_MEM_WRITE | al_bits;
            return;
        case PIR_SEC_BSS:
            *out_name  = ".bss";
            *out_flags = COFF_SCN_CNT_UNINITIALIZED_DATA | COFF_SCN_MEM_READ | COFF_SCN_MEM_WRITE | al_bits;
            return;
        case PIR_SEC_TDATA:
        case PIR_SEC_TBSS:
            /* Windows COFF TLS variables live in initialized .tls$ section */
            *out_name   = ".tls$";
            *out_flags  = COFF_SCN_CNT_INITIALIZED_DATA | COFF_SCN_MEM_READ | COFF_SCN_MEM_WRITE | al_bits;
            *out_nobits = false;
            return;
        case PIR_SEC_INIT_ARRAY:
            *out_name  = ".CRT$XCU";
            *out_flags = COFF_SCN_CNT_INITIALIZED_DATA | COFF_SCN_MEM_READ | al_bits;
            return;
        case PIR_SEC_FINI_ARRAY:
            *out_name  = ".CRT$XPU";
            *out_flags = COFF_SCN_CNT_INITIALIZED_DATA | COFF_SCN_MEM_READ | al_bits;
            return;
        case PIR_SEC_TLV_VARS:
        case PIR_SEC_CUSTOM:
            *out_name  = s->name;
            *out_flags = (s->is_exec ? (COFF_SCN_CNT_CODE | COFF_SCN_MEM_EXECUTE)
                                     : (s->is_nobits ? COFF_SCN_CNT_UNINITIALIZED_DATA
                                                     : COFF_SCN_CNT_INITIALIZED_DATA))
                       | COFF_SCN_MEM_READ
                       | (s->is_write ? COFF_SCN_MEM_WRITE : 0u)
                       | al_bits;
            return;
    }
    *out_name  = ".data";
    *out_flags = COFF_SCN_CNT_INITIALIZED_DATA | COFF_SCN_MEM_READ | COFF_SCN_MEM_WRITE | al_bits;
}

static uint16_t coff_reloc_type(PirArch arch, PirObjRelocKind kind) {
    if (arch == PIR_ARCH_X86_64) {
        switch ((unsigned)kind) {
            case PIR_REL_ABS64:        return IMAGE_REL_AMD64_ADDR64;
            case PIR_REL_ABS32:        return IMAGE_REL_AMD64_ADDR32;
            case PIR_REL_REL32:
            case PIR_REL_X64_PC32:
            case PIR_REL_X64_PLT32:
            case PIR_REL_X64_GOTPCREL: return IMAGE_REL_AMD64_REL32;
            case PIR_REL_X64_SECREL:   return IMAGE_REL_AMD64_SECREL;
            default:                   return 0u;
        }
    }
    if (arch == PIR_ARCH_ARM64) {
        switch ((unsigned)kind) {
            case PIR_REL_ABS64:             return IMAGE_REL_ARM64_ADDR64;
            case PIR_REL_ABS32:             return IMAGE_REL_ARM64_ADDR32;
            case PIR_REL_REL32:             return IMAGE_REL_ARM64_REL32;
            case PIR_REL_A64_CALL26:
            case PIR_REL_A64_JUMP26:        return IMAGE_REL_ARM64_BRANCH26;
            case PIR_REL_A64_ADR_PREL_PG21:
            case PIR_REL_A64_GOT_PG21:      return IMAGE_REL_ARM64_PAGEBASE_REL21;
            case PIR_REL_A64_ADD_LO12:      return IMAGE_REL_ARM64_PAGEOFFSET_12A;
            case PIR_REL_A64_LDST32_LO12:
            case PIR_REL_A64_LDST64_LO12:
            case PIR_REL_A64_GOT_LO12:      return IMAGE_REL_ARM64_PAGEOFFSET_12L;
            case PIR_REL_A64_SECREL_HI12:   return IMAGE_REL_ARM64_SECREL_HIGH12A;
            case PIR_REL_A64_SECREL_LO12:   return IMAGE_REL_ARM64_SECREL_LOW12A;
            default:                        return 0u;
        }
    }
    return 0u;
}

bool pir_obj_write_coff(const PirObj *obj, const PirTargetSpec *target, const char *output_path) {
    uint16_t machine = (target->arch == PIR_ARCH_X86_64) ? COFF_MACHINE_AMD64
                     : (target->arch == PIR_ARCH_ARM64)  ? COFF_MACHINE_ARM64
                     : 0u;
    if (machine == 0u) return false;

    uint32_t nsec = obj->sec_len;
    if (nsec > 0xFFFFu) return false;

    PirByteBuf strtab = { 0 };
    pir_bb_u32_le(&strtab, 4u); /* size placeholder */

    bool       *sec_nobits = (bool *)calloc(nsec + 1u, sizeof(bool));
    const char **sec_names = (const char **)calloc(nsec + 1u, sizeof(const char *));
    uint32_t   *sec_flags  = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    if (!sec_nobits || !sec_names || !sec_flags) abort();

    for (uint32_t i = 0u; i < nsec; ++i) {
        coff_sec_name_and_flags(&obj->secs[i], &sec_names[i], &sec_flags[i], &sec_nobits[i]);
    }
    uint8_t **sec_copies = pir_obj_clone_sections(obj, sec_nobits);

    /* Find a unique per-object anchor symbol name for weak-external default aliases. */
    const char *weak_anchor = "obj";
    for (uint32_t i = 0u; i < obj->sym_len; ++i) {
        const PirObjSym *sy = &obj->syms[i];
        if (sy->is_defined && (sy->bind == PIR_SYM_GLOBAL || sy->bind == PIR_SYM_HIDDEN) &&
            sy->name && sy->name[0] != '\0') {
            weak_anchor = sy->name;
            break;
        }
    }

    /* Build COFF symbol table (18 bytes per IMAGE_SYMBOL / AUX entry) with sym_map[]. */
    PirByteBuf symtab = { 0 };
    uint32_t *sym_map = (uint32_t *)calloc(obj->sym_len + 1u, sizeof(uint32_t));
    if (!sym_map) abort();
    uint32_t coff_nsym = 0u;

    for (uint32_t i = 0u; i < obj->sym_len; ++i) {
        const PirObjSym *sy = &obj->syms[i];
        uint16_t sym_type = (sy->type == PIR_SYM_FUNC) ? 0x0020u : 0x0000u;

        if ((!sy->is_defined && sy->bind == PIR_SYM_WEAK_UNDEF) ||
            (sy->is_defined && sy->bind == PIR_SYM_WEAK)) {
            sym_map[i] = coff_nsym;
            uint32_t def_idx = coff_nsym + 2u;
            coff_emit_sym(&symtab, &strtab, sy->name, 0u, 0u, 0u,
                          COFF_SYM_CLASS_WEAK_EXTERNAL, 1u);
            /* Auxiliary Format 3: Weak Externals (TagIndex, Characteristics, 10 zero bytes) */
            pir_bb_u32_le(&symtab, def_idx);
            pir_bb_u32_le(&symtab, COFF_WEAK_EXTERN_SEARCH_ALIAS);
            pir_bb_zeros(&symtab, 10u);

            char *def_name = coff_make_weak_default_name(sy->name, weak_anchor);
            if (sy->is_defined) {
                coff_emit_sym(&symtab, &strtab, def_name, (uint32_t)sy->offset,
                              (uint16_t)(sy->sec_idx + 1u), sym_type,
                              COFF_SYM_CLASS_EXTERNAL, 0u);
            } else {
                coff_emit_sym(&symtab, &strtab, def_name, 0u,
                              COFF_SYM_ABSOLUTE, 0u,
                              COFF_SYM_CLASS_EXTERNAL, 0u);
            }
            free(def_name);
            coff_nsym += 3u;
            continue;
        }

        sym_map[i] = coff_nsym;
        uint8_t sclass = (sy->is_defined && sy->bind == PIR_SYM_LOCAL)
                             ? COFF_SYM_CLASS_STATIC
                             : COFF_SYM_CLASS_EXTERNAL;
        coff_emit_sym(&symtab, &strtab, sy->name,
                      sy->is_defined ? (uint32_t)sy->offset : 0u,
                      sy->is_defined ? (uint16_t)(sy->sec_idx + 1u) : 0u,
                      sym_type, sclass, 0u);
        coff_nsym += 1u;
    }

    /* Build per-section COFF relocation tables (10 bytes each) */
    PirByteBuf *rel_bufs = (PirByteBuf *)calloc(nsec + 1u, sizeof(PirByteBuf));
    uint32_t *rel_counts = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    if (!rel_bufs || !rel_counts) abort();

    bool reloc_ok = true;
    for (uint32_t si = 0u; si < nsec && reloc_ok; ++si) {
        const PirObjSec *s = &obj->secs[si];
        for (uint32_t ri = 0u; ri < s->reloc_len; ++ri) {
            const PirObjReloc *r = &s->relocs[ri];
            if (r->kind == PIR_REL_REL32) {
                if (!sec_copies[si] || r->offset + 4u > s->len) {
                    reloc_ok = false;
                    break;
                }
                if (r->sub_sym_idx != UINT32_MAX) {
                    if (r->sym_idx == r->sub_sym_idx) {
                        pir_buf_patch_u32(sec_copies[si] + r->offset, (uint32_t)(int32_t)r->addend, false);
                        continue;
                    }
                    const PirObjSym *a = &obj->syms[r->sym_idx];
                    const PirObjSym *b = &obj->syms[r->sub_sym_idx];
                    if (a->is_defined && b->is_defined && a->sec_idx == b->sec_idx &&
                        a->bind != PIR_SYM_WEAK && b->bind != PIR_SYM_WEAK) {
                        int32_t delta = (int32_t)((int64_t)a->offset + r->addend - (int64_t)b->offset);
                        pir_buf_patch_u32(sec_copies[si] + r->offset, (uint32_t)delta, false);
                        continue;
                    }
                    if (!b->is_defined || b->sec_idx != si || b->bind == PIR_SYM_WEAK) {
                        reloc_ok = false;
                        break;
                    }
                    /* IMAGE_REL_{AMD64,ARM64}_REL32 computes S - (P + 4) + slot. */
                    int32_t disp = (int32_t)(r->addend + (int64_t)r->offset + 4 - (int64_t)b->offset);
                    pir_buf_patch_u32(sec_copies[si] + r->offset, (uint32_t)disp, false);
                } else {
                    int32_t disp = (int32_t)(r->addend + 4);
                    pir_buf_patch_u32(sec_copies[si] + r->offset, (uint32_t)disp, false);
                }
                uint16_t rtype = coff_reloc_type(target->arch, PIR_REL_REL32);
                if (rtype == 0u) {
                    reloc_ok = false;
                    break;
                }
                pir_bb_u32_le(&rel_bufs[si], (uint32_t)r->offset);
                pir_bb_u32_le(&rel_bufs[si], sym_map[r->sym_idx]);
                pir_bb_u16_le(&rel_bufs[si], rtype);
                rel_counts[si]++;
                continue;
            }

            uint16_t rtype = coff_reloc_type(target->arch, r->kind);
            if (rtype == 0u) {
                reloc_ok = false;
                break;
            }
            /* Patch in-place addend for data / x86-64 PC-relative relocs */
            if (r->kind == PIR_REL_ABS64) {
                pir_buf_patch_u64(sec_copies[si] + r->offset, (uint64_t)r->addend, false);
            } else if (r->kind == PIR_REL_ABS32 || r->kind == PIR_REL_X64_PC32 ||
                       r->kind == PIR_REL_X64_PLT32 || r->kind == PIR_REL_X64_SECREL) {
                pir_buf_patch_u32(sec_copies[si] + r->offset, (uint32_t)(int32_t)r->addend, false);
            }
            pir_bb_u32_le(&rel_bufs[si], (uint32_t)r->offset);
            pir_bb_u32_le(&rel_bufs[si], sym_map[r->sym_idx]);
            pir_bb_u16_le(&rel_bufs[si], rtype);
            rel_counts[si]++;
        }
    }

    char (*sec_hdr_names)[8] = (char (*)[8])calloc(nsec + 1u, 8u);
    uint32_t *sec_raw_off = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    uint32_t *sec_rel_off = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    if (!sec_hdr_names || !sec_raw_off || !sec_rel_off) abort();

    PirByteBuf body = { 0 };
    PirByteBuf out  = { 0 };
    bool ok = false;

    if (reloc_ok) {
        /* Section name encoding (for names > 8 chars, "/<offset>" in strtab) */
        for (uint32_t i = 0u; i < nsec; ++i) {
            size_t nlen = strlen(sec_names[i]);
            if (nlen <= 8u) {
                memcpy(sec_hdr_names[i], sec_names[i], nlen);
            } else {
                uint32_t soff = coff_str_add(&strtab, sec_names[i]);
                char tmp[16];
                snprintf(tmp, sizeof(tmp), "/%u", soff);
                size_t tlen = strlen(tmp);
                if (tlen > 8u) tlen = 8u;
                memcpy(sec_hdr_names[i], tmp, tlen);
            }
        }

        /* Patch string table total byte length at strtab[0..3] */
        pir_buf_patch_u32(strtab.data, (uint32_t)strtab.len, false);

        /* Assemble final COFF file:
         *   IMAGE_FILE_HEADER (20)
         *   IMAGE_SECTION_HEADER * nsec (40 * nsec)
         *   Section raw data + relocations
         *   Symbol table
         *   String table
         */
        uint32_t header_size = 20u + 40u * nsec;

        for (uint32_t i = 0u; i < nsec; ++i) {
            const PirObjSec *s = &obj->secs[i];
            if (!sec_nobits[i] && s->len > 0u) {
                pir_bb_align(&body, 4u);
                sec_raw_off[i] = header_size + (uint32_t)body.len;
                pir_bb_append(&body, sec_copies[i], (size_t)s->len);
            }
            if (rel_counts[i] > 0u) {
                pir_bb_align(&body, 4u);
                sec_rel_off[i] = header_size + (uint32_t)body.len;
                if (rel_counts[i] >= 0xFFFFu) {
                    /* Extended relocation count sentinel */
                    pir_bb_u32_le(&body, rel_counts[i] + 1u);
                    pir_bb_u32_le(&body, 0u);
                    pir_bb_u16_le(&body, 0u);
                    sec_flags[i] |= COFF_SCN_LNK_NRELOC_OVFL;
                }
                pir_bb_append(&body, rel_bufs[i].data, rel_bufs[i].len);
            }
        }

        pir_bb_align(&body, 4u);
        uint32_t symtab_off = header_size + (uint32_t)body.len;
        pir_bb_append(&body, symtab.data, symtab.len);
        pir_bb_append(&body, strtab.data, strtab.len);

        /* IMAGE_FILE_HEADER (20 bytes) */
        pir_bb_u16_le(&out, machine);
        pir_bb_u16_le(&out, (uint16_t)nsec);
        pir_bb_u32_le(&out, 0u); /* TimeDateStamp */
        pir_bb_u32_le(&out, coff_nsym > 0u ? symtab_off : 0u);
        pir_bb_u32_le(&out, coff_nsym);
        pir_bb_u16_le(&out, 0u); /* SizeOfOptionalHeader */
        pir_bb_u16_le(&out, 0u); /* Characteristics */

        /* IMAGE_SECTION_HEADERs (40 bytes each) */
        for (uint32_t i = 0u; i < nsec; ++i) {
            const PirObjSec *s = &obj->secs[i];
            pir_bb_append(&out, sec_hdr_names[i], 8u);
            pir_bb_u32_le(&out, 0u); /* VirtualSize = 0 for COFF objects */
            pir_bb_u32_le(&out, 0u); /* VirtualAddress = 0 */
            pir_bb_u32_le(&out, (uint32_t)s->len);
            pir_bb_u32_le(&out, sec_raw_off[i]);
            pir_bb_u32_le(&out, sec_rel_off[i]);
            pir_bb_u32_le(&out, 0u); /* PointerToLinenumbers */
            pir_bb_u16_le(&out, rel_counts[i] >= 0xFFFFu ? 0xFFFFu : (uint16_t)rel_counts[i]);
            pir_bb_u16_le(&out, 0u); /* NumberOfLinenumbers */
            pir_bb_u32_le(&out, sec_flags[i]);
        }

        pir_bb_append(&out, body.data, body.len);
        ok = pir_obj_write_file(output_path, out.data, out.len);
    }

    pir_obj_free_section_clones(sec_copies, nsec);
    for (uint32_t i = 0u; i < nsec; ++i) {
        free(rel_bufs[i].data);
    }
    free(sec_nobits);
    free(sec_names);
    free(sec_flags);
    free(sec_hdr_names);
    free(sec_raw_off);
    free(sec_rel_off);
    free(sym_map);
    free(rel_bufs);
    free(rel_counts);
    free(strtab.data);
    free(symtab.data);
    free(body.data);
    free(out.data);
    return ok;
}
