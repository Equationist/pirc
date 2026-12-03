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

#define COFF_SYM_CLASS_EXTERNAL 2u
#define COFF_SYM_CLASS_STATIC   3u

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

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} CBuf;

static void cb_reserve(CBuf *b, size_t extra) {
    size_t need = b->len + extra;
    if (need <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2u : 512u;
    while (nc < need) nc *= 2u;
    uint8_t *nd = (uint8_t *)realloc(b->data, nc);
    if (!nd) abort();
    b->data = nd;
    b->cap  = nc;
}

static void cb_append(CBuf *b, const void *src, size_t n) {
    if (n == 0u) return;
    cb_reserve(b, n);
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void cb_zeros(CBuf *b, size_t n) {
    if (n == 0u) return;
    cb_reserve(b, n);
    memset(b->data + b->len, 0, n);
    b->len += n;
}

static void cb_u8(CBuf *b, uint8_t v) { cb_append(b, &v, 1u); }

static void cb_u16(CBuf *b, uint16_t v) {
    uint8_t p[2] = { (uint8_t)(v & 0xFFu), (uint8_t)((v >> 8u) & 0xFFu) };
    cb_append(b, p, 2u);
}

static void cb_u32(CBuf *b, uint32_t v) {
    uint8_t p[4] = {
        (uint8_t)(v & 0xFFu), (uint8_t)((v >> 8u) & 0xFFu),
        (uint8_t)((v >> 16u) & 0xFFu), (uint8_t)((v >> 24u) & 0xFFu)
    };
    cb_append(b, p, 4u);
}

static void cb_align(CBuf *b, size_t al) {
    if (al <= 1u) return;
    size_t rem = b->len & (al - 1u);
    if (rem != 0u) cb_zeros(b, al - rem);
}

static void cb_patch_le32(uint8_t *buf, uint64_t off, uint32_t v) {
    buf[off + 0u] = (uint8_t)(v & 0xFFu);
    buf[off + 1u] = (uint8_t)((v >> 8u) & 0xFFu);
    buf[off + 2u] = (uint8_t)((v >> 16u) & 0xFFu);
    buf[off + 3u] = (uint8_t)((v >> 24u) & 0xFFu);
}

static void cb_patch_le64(uint8_t *buf, uint64_t off, uint64_t v) {
    cb_patch_le32(buf, off, (uint32_t)(v & 0xFFFFFFFFu));
    cb_patch_le32(buf, off + 4u, (uint32_t)(v >> 32u));
}

static uint32_t coff_str_add(CBuf *st, const char *s) {
    if (st->len == 0u) cb_u32(st, 4u); /* placeholder for 4-byte total size */
    uint32_t off = (uint32_t)st->len;
    cb_append(st, s, strlen(s) + 1u);
    return off;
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
    CBuf strtab = { 0 };
    cb_u32(&strtab, 4u); /* size placeholder */

    uint8_t **sec_copies = (uint8_t **)calloc(nsec + 1u, sizeof(uint8_t *));
    bool     *sec_nobits = (bool *)calloc(nsec + 1u, sizeof(bool));
    const char **sec_names = (const char **)calloc(nsec + 1u, sizeof(const char *));
    uint32_t *sec_flags  = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    if (!sec_copies || !sec_nobits || !sec_names || !sec_flags) abort();

    for (uint32_t i = 0u; i < nsec; ++i) {
        const PirObjSec *s = &obj->secs[i];
        coff_sec_name_and_flags(s, &sec_names[i], &sec_flags[i], &sec_nobits[i]);
        if (!sec_nobits[i] && s->len > 0u) {
            sec_copies[i] = (uint8_t *)calloc(1u, (size_t)s->len);
            if (!sec_copies[i]) abort();
            if (!s->is_nobits && s->data) {
                memcpy(sec_copies[i], s->data, (size_t)s->len);
            }
        }
    }

    /* Build COFF symbol table (18 bytes per IMAGE_SYMBOL, 1-to-1 with obj->syms) */
    CBuf symtab = { 0 };
    for (uint32_t i = 0u; i < obj->sym_len; ++i) {
        const PirObjSym *sy = &obj->syms[i];
        size_t nlen = strlen(sy->name);
        if (nlen <= 8u) {
            uint8_t nm[8] = { 0 };
            memcpy(nm, sy->name, nlen);
            cb_append(&symtab, nm, 8u);
        } else {
            uint32_t soff = coff_str_add(&strtab, sy->name);
            cb_u32(&symtab, 0u);
            cb_u32(&symtab, soff);
        }
        cb_u32(&symtab, sy->is_defined ? (uint32_t)sy->offset : 0u);
        cb_u16(&symtab, sy->is_defined ? (uint16_t)(sy->sec_idx + 1u) : 0u);
        cb_u16(&symtab, (sy->type == PIR_SYM_FUNC) ? 0x0020u : 0x0000u);
        uint8_t sclass = (sy->is_defined && sy->bind == PIR_SYM_LOCAL)
                             ? COFF_SYM_CLASS_STATIC
                             : COFF_SYM_CLASS_EXTERNAL;
        cb_u8(&symtab, sclass);
        cb_u8(&symtab, 0u); /* NumberOfAuxSymbols */
    }

    /* Build per-section COFF relocation tables (10 bytes each) */
    CBuf *rel_bufs = (CBuf *)calloc(nsec + 1u, sizeof(CBuf));
    uint32_t *rel_counts = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    if (!rel_bufs || !rel_counts) abort();

    for (uint32_t si = 0u; si < nsec; ++si) {
        const PirObjSec *s = &obj->secs[si];
        for (uint32_t ri = 0u; ri < s->reloc_len; ++ri) {
            const PirObjReloc *r = &s->relocs[ri];
            if (r->kind == PIR_REL_REL32 && r->sub_sym_idx != UINT32_MAX) {
                const PirObjSym *a = &obj->syms[r->sym_idx];
                const PirObjSym *b = &obj->syms[r->sub_sym_idx];
                if (a->is_defined && b->is_defined && a->sec_idx == b->sec_idx) {
                    int32_t delta = (int32_t)((int64_t)a->offset + r->addend - (int64_t)b->offset);
                    cb_patch_le32(sec_copies[si], r->offset, (uint32_t)delta);
                    continue;
                }
            }
            uint16_t rtype = coff_reloc_type(target->arch, r->kind);
            if (rtype == 0u) continue;
            /* Patch in-place addend for data / x86-64 PC-relative relocs */
            if (r->kind == PIR_REL_ABS64) {
                cb_patch_le64(sec_copies[si], r->offset, (uint64_t)r->addend);
            } else if (r->kind == PIR_REL_ABS32 || r->kind == PIR_REL_X64_PC32 ||
                       r->kind == PIR_REL_X64_PLT32 || r->kind == PIR_REL_X64_SECREL) {
                cb_patch_le32(sec_copies[si], r->offset, (uint32_t)(int32_t)r->addend);
            }
            cb_u32(&rel_bufs[si], (uint32_t)r->offset);
            cb_u32(&rel_bufs[si], r->sym_idx);
            cb_u16(&rel_bufs[si], rtype);
            rel_counts[si]++;
        }
    }

    /* Section name encoding (for names > 8 chars, "/<offset>" in strtab) */
    char (*sec_hdr_names)[8] = (char (*)[8])calloc(nsec + 1u, 8u);
    if (!sec_hdr_names) abort();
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
    cb_patch_le32(strtab.data, 0u, (uint32_t)strtab.len);

    /* Assemble final COFF file:
     *   IMAGE_FILE_HEADER (20)
     *   IMAGE_SECTION_HEADER * nsec (40 * nsec)
     *   Section raw data + relocations
     *   Symbol table
     *   String table
     */
    uint32_t header_size = 20u + 40u * nsec;
    uint32_t *sec_raw_off = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    uint32_t *sec_rel_off = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    if (!sec_raw_off || !sec_rel_off) abort();

    CBuf body = { 0 };
    for (uint32_t i = 0u; i < nsec; ++i) {
        const PirObjSec *s = &obj->secs[i];
        if (!sec_nobits[i] && s->len > 0u) {
            cb_align(&body, 4u);
            sec_raw_off[i] = header_size + (uint32_t)body.len;
            cb_append(&body, sec_copies[i], (size_t)s->len);
        }
        if (rel_counts[i] > 0u) {
            cb_align(&body, 4u);
            sec_rel_off[i] = header_size + (uint32_t)body.len;
            if (rel_counts[i] >= 0xFFFFu) {
                /* Extended relocation count sentinel */
                cb_u32(&body, rel_counts[i] + 1u);
                cb_u32(&body, 0u);
                cb_u16(&body, 0u);
                sec_flags[i] |= COFF_SCN_LNK_NRELOC_OVFL;
            }
            cb_append(&body, rel_bufs[i].data, rel_bufs[i].len);
        }
    }

    cb_align(&body, 4u);
    uint32_t symtab_off = header_size + (uint32_t)body.len;
    cb_append(&body, symtab.data, symtab.len);
    cb_append(&body, strtab.data, strtab.len);

    CBuf out = { 0 };
    /* IMAGE_FILE_HEADER (20 bytes) */
    cb_u16(&out, machine);
    cb_u16(&out, (uint16_t)nsec);
    cb_u32(&out, 0u); /* TimeDateStamp */
    cb_u32(&out, obj->sym_len > 0u ? symtab_off : 0u);
    cb_u32(&out, obj->sym_len);
    cb_u16(&out, 0u); /* SizeOfOptionalHeader */
    cb_u16(&out, 0u); /* Characteristics */

    /* IMAGE_SECTION_HEADERs (40 bytes each) */
    for (uint32_t i = 0u; i < nsec; ++i) {
        const PirObjSec *s = &obj->secs[i];
        cb_append(&out, sec_hdr_names[i], 8u);
        cb_u32(&out, 0u); /* VirtualSize = 0 for COFF objects */
        cb_u32(&out, 0u); /* VirtualAddress = 0 */
        cb_u32(&out, (uint32_t)s->len);
        cb_u32(&out, sec_raw_off[i]);
        cb_u32(&out, sec_rel_off[i]);
        cb_u32(&out, 0u); /* PointerToLinenumbers */
        cb_u16(&out, rel_counts[i] >= 0xFFFFu ? 0xFFFFu : (uint16_t)rel_counts[i]);
        cb_u16(&out, 0u); /* NumberOfLinenumbers */
        cb_u32(&out, sec_flags[i]);
    }

    cb_append(&out, body.data, body.len);

    FILE *fp = fopen(output_path, "wb");
    bool ok = false;
    if (fp) {
        ok = (fwrite(out.data, 1u, out.len, fp) == out.len);
        if (fclose(fp) != 0) ok = false;
    }

    for (uint32_t i = 0u; i < nsec; ++i) {
        free(sec_copies[i]);
        free(rel_bufs[i].data);
    }
    free(sec_copies);
    free(sec_nobits);
    free(sec_names);
    free(sec_flags);
    free(sec_hdr_names);
    free(sec_raw_off);
    free(sec_rel_off);
    free(rel_bufs);
    free(rel_counts);
    free(strtab.data);
    free(symtab.data);
    free(body.data);
    free(out.data);
    return ok;
}
