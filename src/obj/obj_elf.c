/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * ELF64 Relocatable Object Writer (AArch64 & x86-64, Linux / BSD / Bare-Metal)
 * ========================================================================= */

#define ELF_ET_REL      1u
#define ELF_EM_X86_64   62u
#define ELF_EM_AARCH64  183u

#define ELF_SHT_NULL       0u
#define ELF_SHT_PROGBITS   1u
#define ELF_SHT_SYMTAB     2u
#define ELF_SHT_STRTAB     3u
#define ELF_SHT_RELA       4u
#define ELF_SHT_NOBITS     8u
#define ELF_SHT_INIT_ARRAY 14u
#define ELF_SHT_FINI_ARRAY 15u

#define ELF_SHF_WRITE      1u
#define ELF_SHF_ALLOC      2u
#define ELF_SHF_EXECINSTR  4u
#define ELF_SHF_INFO_LINK  0x40u
#define ELF_SHF_TLS        0x400u

#define ELF_STB_LOCAL   0u
#define ELF_STB_GLOBAL  1u
#define ELF_STB_WEAK    2u

#define ELF_STT_NOTYPE  0u
#define ELF_STT_OBJECT  1u
#define ELF_STT_FUNC    2u
#define ELF_STT_SECTION 3u
#define ELF_STT_TLS     6u

#define ELF_STV_DEFAULT 0u
#define ELF_STV_HIDDEN  2u

/* AArch64 ELF relocations */
#define R_AARCH64_ABS64                       257u
#define R_AARCH64_ABS32                       258u
#define R_AARCH64_PREL32                      261u
#define R_AARCH64_ADR_PREL_PG_HI21            275u
#define R_AARCH64_ADD_ABS_LO12_NC             277u
#define R_AARCH64_JUMP26                      282u
#define R_AARCH64_CALL26                      283u
#define R_AARCH64_LDST32_ABS_LO12_NC          285u
#define R_AARCH64_LDST64_ABS_LO12_NC          286u
#define R_AARCH64_ADR_GOT_PAGE                311u
#define R_AARCH64_LD64_GOT_LO12_NC            312u
#define R_AARCH64_TLSIE_ADR_GOTTPREL_PAGE21   541u
#define R_AARCH64_TLSIE_LD64_GOTTPREL_LO12_NC 542u
#define R_AARCH64_TLSLE_ADD_TPREL_HI12        549u
#define R_AARCH64_TLSLE_ADD_TPREL_LO12_NC     551u

/* x86-64 ELF relocations */
#define R_X86_64_64             1u
#define R_X86_64_PC32           2u
#define R_X86_64_PLT32          4u
#define R_X86_64_GOTPCREL       9u
#define R_X86_64_32             10u
#define R_X86_64_GOTTPOFF       22u
#define R_X86_64_TPOFF32        23u
#define R_X86_64_REX_GOTPCRELX  42u

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} ByteBuf;

static void bb_reserve(ByteBuf *b, size_t extra) {
    size_t need = b->len + extra;
    if (need <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2u : 512u;
    while (nc < need) nc *= 2u;
    uint8_t *nd = (uint8_t *)realloc(b->data, nc);
    if (!nd) abort();
    b->data = nd;
    b->cap  = nc;
}

static void bb_append(ByteBuf *b, const void *src, size_t n) {
    if (n == 0u) return;
    bb_reserve(b, n);
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void bb_zeros(ByteBuf *b, size_t n) {
    if (n == 0u) return;
    bb_reserve(b, n);
    memset(b->data + b->len, 0, n);
    b->len += n;
}

static void bb_u8(ByteBuf *b, uint8_t v) { bb_append(b, &v, 1u); }

static void bb_u16(ByteBuf *b, uint16_t v) {
    uint8_t p[2] = { (uint8_t)(v & 0xFFu), (uint8_t)((v >> 8u) & 0xFFu) };
    bb_append(b, p, 2u);
}

static void bb_u32(ByteBuf *b, uint32_t v) {
    uint8_t p[4] = {
        (uint8_t)(v & 0xFFu), (uint8_t)((v >> 8u) & 0xFFu),
        (uint8_t)((v >> 16u) & 0xFFu), (uint8_t)((v >> 24u) & 0xFFu)
    };
    bb_append(b, p, 4u);
}

static void bb_u64(ByteBuf *b, uint64_t v) {
    bb_u32(b, (uint32_t)(v & 0xFFFFFFFFu));
    bb_u32(b, (uint32_t)(v >> 32u));
}

static void bb_align(ByteBuf *b, size_t al) {
    if (al <= 1u) return;
    size_t rem = b->len & (al - 1u);
    if (rem != 0u) bb_zeros(b, al - rem);
}

static uint32_t strtab_add(ByteBuf *st, const char *s) {
    if (st->len == 0u) bb_u8(st, 0u);
    uint32_t off = (uint32_t)st->len;
    bb_append(st, s, strlen(s) + 1u);
    return off;
}

static void emit_shdr(ByteBuf *out, uint32_t sh_name, uint32_t sh_type,
                      uint64_t sh_flags, uint64_t sh_addr, uint64_t sh_offset,
                      uint64_t sh_size, uint32_t sh_link, uint32_t sh_info,
                      uint64_t sh_addralign, uint64_t sh_entsize) {
    bb_u32(out, sh_name);
    bb_u32(out, sh_type);
    bb_u64(out, sh_flags);
    bb_u64(out, sh_addr);
    bb_u64(out, sh_offset);
    bb_u64(out, sh_size);
    bb_u32(out, sh_link);
    bb_u32(out, sh_info);
    bb_u64(out, sh_addralign);
    bb_u64(out, sh_entsize);
}

static void emit_elf_sym(ByteBuf *out, uint32_t st_name, uint8_t st_info,
                         uint8_t st_other, uint16_t st_shndx,
                         uint64_t st_value, uint64_t st_size) {
    bb_u32(out, st_name);
    bb_u8(out, st_info);
    bb_u8(out, st_other);
    bb_u16(out, st_shndx);
    bb_u64(out, st_value);
    bb_u64(out, st_size);
}

static uint32_t elf_reloc_type(PirArch arch, PirObjRelocKind kind, int64_t *addend_io) {
    if (arch == PIR_ARCH_ARM64) {
        switch ((unsigned)kind) {
            case PIR_REL_ABS64:             return R_AARCH64_ABS64;
            case PIR_REL_ABS32:             return R_AARCH64_ABS32;
            case PIR_REL_REL32:             return R_AARCH64_PREL32;
            case PIR_REL_A64_CALL26:        return R_AARCH64_CALL26;
            case PIR_REL_A64_JUMP26:        return R_AARCH64_JUMP26;
            case PIR_REL_A64_ADR_PREL_PG21: return R_AARCH64_ADR_PREL_PG_HI21;
            case PIR_REL_A64_ADD_LO12:      return R_AARCH64_ADD_ABS_LO12_NC;
            case PIR_REL_A64_LDST32_LO12:   return R_AARCH64_LDST32_ABS_LO12_NC;
            case PIR_REL_A64_LDST64_LO12:   return R_AARCH64_LDST64_ABS_LO12_NC;
            case PIR_REL_A64_GOT_PG21:      return R_AARCH64_ADR_GOT_PAGE;
            case PIR_REL_A64_GOT_LO12:      return R_AARCH64_LD64_GOT_LO12_NC;
            case PIR_REL_A64_TLS_IE_PG21:   return R_AARCH64_TLSIE_ADR_GOTTPREL_PAGE21;
            case PIR_REL_A64_TLS_IE_LO12:   return R_AARCH64_TLSIE_LD64_GOTTPREL_LO12_NC;
            case PIR_REL_A64_TLS_LE_HI12:   return R_AARCH64_TLSLE_ADD_TPREL_HI12;
            case PIR_REL_A64_TLS_LE_LO12:   return R_AARCH64_TLSLE_ADD_TPREL_LO12_NC;
            default:                        return 0u;
        }
    }
    if (arch == PIR_ARCH_X86_64) {
        switch ((unsigned)kind) {
            case PIR_REL_ABS64:        return R_X86_64_64;
            case PIR_REL_ABS32:        return R_X86_64_32;
            case PIR_REL_REL32:        return R_X86_64_PC32;
            case PIR_REL_X64_PC32:     *addend_io -= 4; return R_X86_64_PC32;
            case PIR_REL_X64_PLT32:    *addend_io -= 4; return R_X86_64_PLT32;
            case PIR_REL_X64_GOTPCREL: *addend_io -= 4; return R_X86_64_REX_GOTPCRELX;
            case PIR_REL_X64_TPOFF32:  return R_X86_64_TPOFF32;
            case PIR_REL_X64_GOTTPOFF: *addend_io -= 4; return R_X86_64_GOTTPOFF;
            default:                   return 0u;
        }
    }
    return 0u;
}

bool pir_obj_write_elf(const PirObj *obj, const PirTargetSpec *target, const char *output_path) {
    uint16_t e_machine = (target->arch == PIR_ARCH_ARM64)  ? ELF_EM_AARCH64
                       : (target->arch == PIR_ARCH_X86_64) ? ELF_EM_X86_64
                       : 0u;
    if (e_machine == 0u) return false;

    uint32_t nsec = obj->sec_len;

    /* Copy mutable section bytes so in-place resolved REL32 deltas don't mutate const PirObj. */
    uint8_t **sec_copies = (uint8_t **)calloc(nsec + 1u, sizeof(uint8_t *));
    if (!sec_copies) abort();
    for (uint32_t i = 0u; i < nsec; ++i) {
        if (!obj->secs[i].is_nobits && obj->secs[i].len > 0u) {
            sec_copies[i] = (uint8_t *)malloc((size_t)obj->secs[i].len);
            if (!sec_copies[i]) abort();
            memcpy(sec_copies[i], obj->secs[i].data, (size_t)obj->secs[i].len);
        }
    }

    /* ELF section numbering:
     *   0                      : SHT_NULL
     *   1 .. nsec              : user sections (obj->secs[0 .. nsec-1])
     *   nsec + 1               : .note.GNU-stack
     *   rela sections          : one per user section that has >= 1 emitted ELF reloc
     *   symtab_shndx           : .symtab
     *   strtab_shndx           : .strtab
     *   shstrtab_shndx         : .shstrtab
     */
    ByteBuf shstrtab = { 0 };
    ByteBuf strtab   = { 0 };
    ByteBuf symtab   = { 0 };
    strtab_add(&shstrtab, "");
    strtab_add(&strtab, "");

    /* Build ELF symbol table:
     *   [0] NULL
     *   [1 .. nsec] section symbols (STT_SECTION, STB_LOCAL)
     *   locals from obj->syms
     *   globals/weaks/undefs from obj->syms
     */
    uint32_t *sym_map = (uint32_t *)calloc(obj->sym_len + 1u, sizeof(uint32_t));
    if (!sym_map) abort();

    emit_elf_sym(&symtab, 0u, 0u, 0u, 0u, 0u, 0u); /* [0] STN_UNDEF */
    for (uint32_t i = 0u; i < nsec; ++i) {
        emit_elf_sym(&symtab, 0u, (uint8_t)((ELF_STB_LOCAL << 4u) | ELF_STT_SECTION),
                     ELF_STV_DEFAULT, (uint16_t)(i + 1u), 0u, 0u);
    }
    uint32_t elf_sym_count = 1u + nsec;

    /* Pass 1: defined LOCAL symbols */
    for (uint32_t i = 0u; i < obj->sym_len; ++i) {
        const PirObjSym *sy = &obj->syms[i];
        if (!sy->is_defined || sy->bind != PIR_SYM_LOCAL) continue;
        uint32_t name_off = strtab_add(&strtab, sy->name);
        uint8_t stt = (sy->type == PIR_SYM_FUNC)   ? ELF_STT_FUNC
                    : (sy->type == PIR_SYM_OBJECT) ? ELF_STT_OBJECT
                    : (sy->type == PIR_SYM_TLS)    ? ELF_STT_TLS : ELF_STT_NOTYPE;
        emit_elf_sym(&symtab, name_off, (uint8_t)((ELF_STB_LOCAL << 4u) | stt),
                     ELF_STV_DEFAULT, (uint16_t)(sy->sec_idx + 1u), sy->offset, sy->size);
        sym_map[i] = elf_sym_count++;
    }
    uint32_t first_global = elf_sym_count;

    /* Pass 2: GLOBAL / WEAK / HIDDEN / UNDEF symbols */
    for (uint32_t i = 0u; i < obj->sym_len; ++i) {
        const PirObjSym *sy = &obj->syms[i];
        if (sy->is_defined && sy->bind == PIR_SYM_LOCAL) continue;
        uint32_t name_off = strtab_add(&strtab, sy->name);
        uint8_t stb = ELF_STB_GLOBAL;
        uint8_t stv = ELF_STV_DEFAULT;
        if (sy->bind == PIR_SYM_WEAK || sy->bind == PIR_SYM_WEAK_UNDEF) {
            stb = ELF_STB_WEAK;
        } else if (sy->bind == PIR_SYM_HIDDEN) {
            stb = ELF_STB_GLOBAL;
            stv = ELF_STV_HIDDEN;
        }
        uint8_t stt = (sy->type == PIR_SYM_FUNC)   ? ELF_STT_FUNC
                    : (sy->type == PIR_SYM_OBJECT) ? ELF_STT_OBJECT
                    : (sy->type == PIR_SYM_TLS)    ? ELF_STT_TLS : ELF_STT_NOTYPE;
        uint16_t shndx = sy->is_defined ? (uint16_t)(sy->sec_idx + 1u) : 0u;
        emit_elf_sym(&symtab, name_off, (uint8_t)((stb << 4u) | stt),
                     stv, shndx, sy->is_defined ? sy->offset : 0u,
                     sy->is_defined ? sy->size : 0u);
        sym_map[i] = elf_sym_count++;
    }

    /* Build per-section .rela buffers */
    ByteBuf *rela_bufs = (ByteBuf *)calloc(nsec + 1u, sizeof(ByteBuf));
    if (!rela_bufs) abort();
    uint32_t n_rela_secs = 0u;
    for (uint32_t si = 0u; si < nsec; ++si) {
        const PirObjSec *s = &obj->secs[si];
        for (uint32_t ri = 0u; ri < s->reloc_len; ++ri) {
            const PirObjReloc *r = &s->relocs[ri];
            int64_t addend = r->addend;
            if (r->kind == PIR_REL_REL32 && r->sub_sym_idx != UINT32_MAX) {
                const PirObjSym *a = &obj->syms[r->sym_idx];
                const PirObjSym *b = &obj->syms[r->sub_sym_idx];
                if (a->is_defined && b->is_defined && a->sec_idx == b->sec_idx) {
                    int32_t delta = (int32_t)((int64_t)a->offset + addend - (int64_t)b->offset);
                    uint32_t u = (uint32_t)delta;
                    sec_copies[si][r->offset + 0u] = (uint8_t)(u & 0xFFu);
                    sec_copies[si][r->offset + 1u] = (uint8_t)((u >> 8u) & 0xFFu);
                    sec_copies[si][r->offset + 2u] = (uint8_t)((u >> 16u) & 0xFFu);
                    sec_copies[si][r->offset + 3u] = (uint8_t)((u >> 24u) & 0xFFu);
                    continue;
                }
                if (b->is_defined && b->sec_idx == si) {
                    addend += (int64_t)r->offset - (int64_t)b->offset;
                }
            }
            uint32_t rtype = elf_reloc_type(target->arch, r->kind, &addend);
            if (rtype == 0u) continue;
            uint32_t esym = sym_map[r->sym_idx];
            bb_u64(&rela_bufs[si], r->offset);
            bb_u64(&rela_bufs[si], ((uint64_t)esym << 32u) | (uint64_t)rtype);
            bb_u64(&rela_bufs[si], (uint64_t)addend);
        }
        if (rela_bufs[si].len > 0u) n_rela_secs++;
    }

    uint32_t note_shndx     = 1u + nsec;
    uint32_t rela_base_idx  = note_shndx + 1u;
    uint32_t symtab_shndx   = rela_base_idx + n_rela_secs;
    uint32_t strtab_shndx   = symtab_shndx + 1u;
    uint32_t shstrtab_shndx = strtab_shndx + 1u;
    uint32_t total_shdrs    = shstrtab_shndx + 1u;

    /* Populate shstrtab names */
    uint32_t *sec_name_off  = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    uint32_t *rela_name_off = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    if (!sec_name_off || !rela_name_off) abort();
    for (uint32_t i = 0u; i < nsec; ++i) {
        sec_name_off[i] = strtab_add(&shstrtab, obj->secs[i].name);
    }
    uint32_t note_name_off = strtab_add(&shstrtab, ".note.GNU-stack");
    for (uint32_t i = 0u; i < nsec; ++i) {
        if (rela_bufs[i].len > 0u) {
            char rname[128];
            snprintf(rname, sizeof(rname), ".rela%s", obj->secs[i].name);
            rela_name_off[i] = strtab_add(&shstrtab, rname);
        }
    }
    uint32_t symtab_name_off   = strtab_add(&shstrtab, ".symtab");
    uint32_t strtab_name_off   = strtab_add(&shstrtab, ".strtab");
    uint32_t shstrtab_name_off = strtab_add(&shstrtab, ".shstrtab");

    /* Assemble final ELF file buffer */
    ByteBuf file = { 0 };
    bb_zeros(&file, 64u); /* Reserve Elf64_Ehdr */

    uint64_t *sec_file_off  = (uint64_t *)calloc(nsec + 1u, sizeof(uint64_t));
    uint64_t *rela_file_off = (uint64_t *)calloc(nsec + 1u, sizeof(uint64_t));
    if (!sec_file_off || !rela_file_off) abort();

    for (uint32_t i = 0u; i < nsec; ++i) {
        const PirObjSec *s = &obj->secs[i];
        if (!s->is_nobits) {
            bb_align(&file, s->align > 1u ? (size_t)s->align : 1u);
            sec_file_off[i] = (uint64_t)file.len;
            if (s->len > 0u) bb_append(&file, sec_copies[i], (size_t)s->len);
        } else {
            sec_file_off[i] = (uint64_t)file.len;
        }
    }
    uint64_t note_file_off = (uint64_t)file.len;

    for (uint32_t i = 0u; i < nsec; ++i) {
        if (rela_bufs[i].len > 0u) {
            bb_align(&file, 8u);
            rela_file_off[i] = (uint64_t)file.len;
            bb_append(&file, rela_bufs[i].data, rela_bufs[i].len);
        }
    }

    bb_align(&file, 8u);
    uint64_t symtab_file_off = (uint64_t)file.len;
    bb_append(&file, symtab.data, symtab.len);

    uint64_t strtab_file_off = (uint64_t)file.len;
    bb_append(&file, strtab.data, strtab.len);

    uint64_t shstrtab_file_off = (uint64_t)file.len;
    bb_append(&file, shstrtab.data, shstrtab.len);

    bb_align(&file, 8u);
    uint64_t shoff = (uint64_t)file.len;

    /* Emit Section Header Table */
    emit_shdr(&file, 0u, ELF_SHT_NULL, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
    for (uint32_t i = 0u; i < nsec; ++i) {
        const PirObjSec *s = &obj->secs[i];
        uint32_t sht = s->is_nobits                    ? ELF_SHT_NOBITS
                     : (s->kind == PIR_SEC_INIT_ARRAY) ? ELF_SHT_INIT_ARRAY
                     : (s->kind == PIR_SEC_FINI_ARRAY) ? ELF_SHT_FINI_ARRAY
                                                       : ELF_SHT_PROGBITS;
        uint64_t shf = ELF_SHF_ALLOC;
        if (s->is_write) shf |= ELF_SHF_WRITE;
        if (s->is_exec)  shf |= ELF_SHF_EXECINSTR;
        if (s->is_tls)   shf |= ELF_SHF_TLS;
        uint64_t entsz = (s->kind == PIR_SEC_INIT_ARRAY || s->kind == PIR_SEC_FINI_ARRAY) ? 8u : 0u;
        emit_shdr(&file, sec_name_off[i], sht, shf, 0u, sec_file_off[i], s->len,
                  0u, 0u, (uint64_t)(s->align ? s->align : 1u), entsz);
    }
    emit_shdr(&file, note_name_off, ELF_SHT_PROGBITS, 0u, 0u, note_file_off, 0u, 0u, 0u, 1u, 0u);
    for (uint32_t i = 0u; i < nsec; ++i) {
        if (rela_bufs[i].len > 0u) {
            emit_shdr(&file, rela_name_off[i], ELF_SHT_RELA, ELF_SHF_INFO_LINK, 0u,
                      rela_file_off[i], (uint64_t)rela_bufs[i].len,
                      symtab_shndx, i + 1u, 8u, 24u);
        }
    }
    emit_shdr(&file, symtab_name_off, ELF_SHT_SYMTAB, 0u, 0u, symtab_file_off,
              (uint64_t)symtab.len, strtab_shndx, first_global, 8u, 24u);
    emit_shdr(&file, strtab_name_off, ELF_SHT_STRTAB, 0u, 0u, strtab_file_off,
              (uint64_t)strtab.len, 0u, 0u, 1u, 0u);
    emit_shdr(&file, shstrtab_name_off, ELF_SHT_STRTAB, 0u, 0u, shstrtab_file_off,
              (uint64_t)shstrtab.len, 0u, 0u, 1u, 0u);

    /* Patch Elf64_Ehdr at offset 0 */
    ByteBuf hdr = { 0 };
    uint8_t ident[16] = {
        0x7Fu, 'E', 'L', 'F',
        2u, /* ELFCLASS64 */
        1u, /* ELFDATA2LSB */
        1u, /* EV_CURRENT */
        (uint8_t)(target->os == PIR_OS_FREEBSD ? 9u
                : target->os == PIR_OS_OPENBSD ? 12u
                : 0u), /* EI_OSABI */
        0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u
    };
    bb_append(&hdr, ident, 16u);
    bb_u16(&hdr, ELF_ET_REL);
    bb_u16(&hdr, e_machine);
    bb_u32(&hdr, 1u); /* EV_CURRENT */
    bb_u64(&hdr, 0u); /* e_entry */
    bb_u64(&hdr, 0u); /* e_phoff */
    bb_u64(&hdr, shoff);
    bb_u32(&hdr, 0u); /* e_flags */
    bb_u16(&hdr, 64u); /* e_ehsize */
    bb_u16(&hdr, 0u);  /* e_phentsize */
    bb_u16(&hdr, 0u);  /* e_phnum */
    bb_u16(&hdr, 64u); /* e_shentsize */
    bb_u16(&hdr, (uint16_t)total_shdrs);
    bb_u16(&hdr, (uint16_t)shstrtab_shndx);
    memcpy(file.data, hdr.data, 64u);
    free(hdr.data);

    FILE *fp = fopen(output_path, "wb");
    bool ok = false;
    if (fp) {
        ok = (fwrite(file.data, 1u, file.len, fp) == file.len);
        if (fclose(fp) != 0) ok = false;
    }

    for (uint32_t i = 0u; i < nsec; ++i) {
        free(sec_copies[i]);
        free(rela_bufs[i].data);
    }
    free(sec_copies);
    free(rela_bufs);
    free(sym_map);
    free(sec_name_off);
    free(rela_name_off);
    free(sec_file_off);
    free(rela_file_off);
    free(shstrtab.data);
    free(strtab.data);
    free(symtab.data);
    free(file.data);
    return ok;
}
