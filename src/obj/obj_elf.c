/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Universal ELF32 & ELF64 Relocatable Object Writer (LE & BE, REL & RELA)
 * Supports all 23 native PIR architectures across Linux / BSD / Bare-Metal.
 * ELF constants and header writers live in obj/obj_fmt.h + obj/obj_io.c.
 * ========================================================================= */

typedef struct {
    uint16_t e_machine;
    bool     is_64;
    bool     use_rel;     /* true => SHT_REL (implicit addend); false => SHT_RELA */
    bool     is_mips64;   /* true => MIPS64 ELF64 packed r_info layout */
    bool     is_thumb;    /* true => set bit 0 on STT_FUNC st_value */
    uint32_t e_flags;
    uint32_t r_abs64;
    uint32_t r_abs32;
    uint32_t r_abs16;
    uint32_t r_abs16_pm;
    uint32_t r_rel32;
} ElfArchInfo;

static const ElfArchInfo ELF_ARCH_TABLE[] = {
    [PIR_ARCH_X86_64]      = { ELF_EM_X86_64,    true,  false, false, false, 0u,                       R_X86_64_64,     R_X86_64_32,   0u,            0u,            R_X86_64_PC32 },
    [PIR_ARCH_ARM64]       = { ELF_EM_AARCH64,   true,  false, false, false, 0u,                       R_AARCH64_ABS64, R_AARCH64_ABS32, 0u,          0u,            R_AARCH64_PREL32 },
    [PIR_ARCH_RV64]        = { ELF_EM_RISCV,     true,  false, false, false, 0x4u,                     2u,              1u,            0u,            0u,            57u },
    [PIR_ARCH_RV32]        = { ELF_EM_RISCV,     false, false, false, false, 0u,                       0u,              1u,            0u,            0u,            57u },
    [PIR_ARCH_RV32EC]      = { ELF_EM_RISCV,     false, false, false, false, EF_RISCV_RVC | EF_RISCV_RVE, 0u,           1u,            0u,            0u,            57u },
    [PIR_ARCH_LOONGARCH64] = { ELF_EM_LOONGARCH, true,  false, false, false, 0x43u,                    2u,              1u,            0u,            0u,            99u },
    [PIR_ARCH_I386]        = { ELF_EM_386,       false, true,  false, false, 0u,                       0u,              1u,            0u,            0u,            2u },
    [PIR_ARCH_ARM32]       = { ELF_EM_ARM,       false, true,  false, false, 0x05000000u,              0u,              2u,            0u,            0u,            3u },
    [PIR_ARCH_THUMB2]      = { ELF_EM_ARM,       false, true,  false, true,  0x05000000u,              0u,              2u,            0u,            0u,            3u },
    [PIR_ARCH_THUMB1]      = { ELF_EM_ARM,       false, true,  false, true,  0x05000000u,              0u,              2u,            0u,            0u,            3u },
    [PIR_ARCH_PPC64]       = { ELF_EM_PPC64,     true,  false, false, false, 2u,                       38u,             1u,            0u,            0u,            26u },
    [PIR_ARCH_PPC32]       = { ELF_EM_PPC,       false, false, false, false, 0u,                       0u,              1u,            0u,            0u,            26u },
    [PIR_ARCH_MIPS64]      = { ELF_EM_MIPS,      true,  false, true,  false, 0x80000000u,              18u,             2u,            0u,            0u,            248u },
    [PIR_ARCH_MIPS32]      = { ELF_EM_MIPS,      false, true,  false, false, 0x70001000u,              0u,              2u,            0u,            0u,            248u },
    [PIR_ARCH_SPARC64]     = { ELF_EM_SPARCV9,   true,  false, false, false, 0u,                       32u,             3u,            0u,            0u,            6u },
    [PIR_ARCH_SPARC32]     = { ELF_EM_SPARC,     false, false, false, false, 0u,                       0u,              3u,            0u,            0u,            6u },
    [PIR_ARCH_S390X]       = { ELF_EM_S390,      true,  false, false, false, 0u,                       22u,             4u,            0u,            0u,            5u },
    [PIR_ARCH_M68K]        = { ELF_EM_68K,       false, false, false, false, 0u,                       0u,              1u,            0u,            0u,            4u },
    [PIR_ARCH_AVR]         = { ELF_EM_AVR,       false, false, false, false, 0x33u,                    0u,              1u,            4u,            5u,            36u },
    [PIR_ARCH_MSP430]      = { ELF_EM_MSP430,    false, false, false, false, 0u,                       0u,              1u,            5u,            0u,            0u },
    [PIR_ARCH_XTENSA]      = { ELF_EM_XTENSA,    false, false, false, false, 0u,                       0u,              1u,            0u,            0u,            14u },
    [PIR_ARCH_I8051]       = { ELF_EM_8051,      false, false, false, false, 0u,                       0u,              1u,            2u,            0u,            0u },
    [PIR_ARCH_STM8]        = { ELF_EM_STM8,      false, false, false, false, 0u,                       0u,              4u,            2u,            0u,            0u },
    [PIR_ARCH_PIC18]       = { ELF_EM_MCHP_PIC,  false, false, false, false, 18u,                      0u,              1u,            2u,            0u,            0u },
    [PIR_ARCH_PIC16]       = { ELF_EM_MCHP_PIC,  false, false, false, false, 16u,                      0u,              1u,            2u,            0u,            0u },
    [PIR_ARCH_Z80]         = { ELF_EM_Z80,       false, false, false, false, 0u,                       0u,              6u,            4u,            0u,            0u },
    [PIR_ARCH_MOS6502]     = { ELF_EM_MOS,       false, false, false, false, 0x0001u,                  0u,              5u,            2u,            0u,            0u },
    [PIR_ARCH_MOS65C02]    = { ELF_EM_MOS,       false, false, false, false, 0x0002u,                  0u,              5u,            2u,            0u,            0u },
    [PIR_ARCH_MOS65816]    = { ELF_EM_MOS,       false, false, false, false, 0x0010u,                  0u,              5u,            2u,            0u,            0u },
    [PIR_ARCH_I8086]       = { ELF_EM_386,       false, false, false, false, EF_I8086_REAL,            0u,              1u,            R_386_16,      0u,            2u },
    [PIR_ARCH_PIC24]       = { ELF_EM_DSPIC,     false, false, false, false, 0u,                       0u,              R_DSPIC_32,    R_DSPIC_16,    R_DSPIC_16_PM, 0u },
};

static bool get_elf_arch_info(const PirTargetSpec *target, ElfArchInfo *out) {
    size_t idx = (size_t)target->arch;
    if (idx >= sizeof(ELF_ARCH_TABLE) / sizeof(ELF_ARCH_TABLE[0]) ||
        ELF_ARCH_TABLE[idx].e_machine == 0u) {
        return false;
    }
    *out = ELF_ARCH_TABLE[idx];
    if (target->arch == PIR_ARCH_RV32) {
        out->e_flags = (target->caps.has_rvc ? EF_RISCV_RVC : 0u)
                     | (target->caps.has_hw_f64 ? EF_RISCV_FLOAT_ABI_DOUBLE
                        : (target->caps.has_hw_fp ? EF_RISCV_FLOAT_ABI_SINGLE : 0u));
    }
    return true;
}

static uint32_t strtab_add_concat(PirByteBuf *st, const char *a, const char *b) {
    if (st->len == 0u) pir_bb_u8(st, 0u);
    uint32_t off = (uint32_t)st->len;
    pir_bb_append(st, a, strlen(a));
    pir_bb_append(st, b, strlen(b) + 1u);
    return off;
}

static void emit_elf_sym(PirByteBuf *out, PirByteBuf *shndx_out, bool is_64, bool be,
                         uint32_t st_name, uint8_t st_info,
                         uint8_t st_other, uint32_t full_shndx,
                         uint64_t st_value, uint64_t st_size) {
    uint16_t st_shndx;
    uint32_t ext_shndx = ELF_SHN_UNDEF;
    if (full_shndx >= ELF_SHN_LORESERVE) {
        st_shndx  = (uint16_t)ELF_SHN_XINDEX;
        ext_shndx = full_shndx;
    } else {
        st_shndx = (uint16_t)full_shndx;
    }
    if (shndx_out) {
        pir_bb_u32(shndx_out, ext_shndx, be);
    }
    if (is_64) {
        pir_bb_u32(out, st_name, be);
        pir_bb_u8(out, st_info);
        pir_bb_u8(out, st_other);
        pir_bb_u16(out, st_shndx, be);
        pir_bb_u64(out, st_value, be);
        pir_bb_u64(out, st_size, be);
    } else {
        pir_bb_u32(out, st_name, be);
        pir_bb_u32(out, (uint32_t)st_value, be);
        pir_bb_u32(out, (uint32_t)st_size, be);
        pir_bb_u8(out, st_info);
        pir_bb_u8(out, st_other);
        pir_bb_u16(out, st_shndx, be);
    }
}

static const uint32_t ELF_A64_RELOC_MAP[] = {
    [PIR_REL_ABS64]             = R_AARCH64_ABS64,
    [PIR_REL_ABS32]             = R_AARCH64_ABS32,
    [PIR_REL_REL32]             = R_AARCH64_PREL32,
    [PIR_REL_A64_CALL26]        = R_AARCH64_CALL26,
    [PIR_REL_A64_JUMP26]        = R_AARCH64_JUMP26,
    [PIR_REL_A64_ADR_PREL_PG21] = R_AARCH64_ADR_PREL_PG_HI21,
    [PIR_REL_A64_ADD_LO12]      = R_AARCH64_ADD_ABS_LO12_NC,
    [PIR_REL_A64_LDST32_LO12]   = R_AARCH64_LDST32_ABS_LO12_NC,
    [PIR_REL_A64_LDST64_LO12]   = R_AARCH64_LDST64_ABS_LO12_NC,
    [PIR_REL_A64_GOT_PG21]      = R_AARCH64_ADR_GOT_PAGE,
    [PIR_REL_A64_GOT_LO12]      = R_AARCH64_LD64_GOT_LO12_NC,
    [PIR_REL_A64_TLS_IE_PG21]   = R_AARCH64_TLSIE_ADR_GOTTPREL_PAGE21,
    [PIR_REL_A64_TLS_IE_LO12]   = R_AARCH64_TLSIE_LD64_GOTTPREL_LO12_NC,
    [PIR_REL_A64_TLS_LE_HI12]   = R_AARCH64_TLSLE_ADD_TPREL_HI12,
    [PIR_REL_A64_TLS_LE_LO12]   = R_AARCH64_TLSLE_ADD_TPREL_LO12_NC,
};

static const struct { uint32_t rtype; int8_t adj; } ELF_X64_RELOC_MAP[] = {
    [PIR_REL_ABS64]        = { R_X86_64_64,            0 },
    [PIR_REL_ABS32]        = { R_X86_64_32,            0 },
    [PIR_REL_REL32]        = { R_X86_64_PC32,          0 },
    [PIR_REL_X64_PC32]     = { R_X86_64_PC32,         -4 },
    [PIR_REL_X64_PC32_1]   = { R_X86_64_PC32,         -5 },
    [PIR_REL_X64_PC32_2]   = { R_X86_64_PC32,         -6 },
    [PIR_REL_X64_PC32_4]   = { R_X86_64_PC32,         -8 },
    [PIR_REL_X64_PLT32]    = { R_X86_64_PLT32,        -4 },
    [PIR_REL_X64_GOTPCREL] = { R_X86_64_REX_GOTPCRELX,-4 },
    [PIR_REL_X64_TPOFF32]  = { R_X86_64_TPOFF32,       0 },
    [PIR_REL_X64_GOTTPOFF] = { R_X86_64_GOTTPOFF,     -4 },
};

static uint32_t elf_reloc_type(const ElfArchInfo *ai, PirArch arch,
                               const PirObjReloc *r, int64_t *addend_io) {
    if (r->kind == PIR_REL_ELF_RAW) return r->raw_type;
    size_t k = (size_t)r->kind;
    if (arch == PIR_ARCH_ARM64) {
        return (k < sizeof(ELF_A64_RELOC_MAP) / sizeof(ELF_A64_RELOC_MAP[0]))
               ? ELF_A64_RELOC_MAP[k] : 0u;
    }
    if (arch == PIR_ARCH_X86_64) {
        if (k >= sizeof(ELF_X64_RELOC_MAP) / sizeof(ELF_X64_RELOC_MAP[0]) ||
            ELF_X64_RELOC_MAP[k].rtype == 0u) {
            return 0u;
        }
        *addend_io += ELF_X64_RELOC_MAP[k].adj;
        return ELF_X64_RELOC_MAP[k].rtype;
    }
    switch ((unsigned)r->kind) {
        case PIR_REL_ABS64:    return ai->r_abs64;
        case PIR_REL_ABS32:    return ai->r_abs32;
        case PIR_REL_ABS16:    return ai->r_abs16;
        case PIR_REL_ABS16_PM: return ai->r_abs16_pm ? ai->r_abs16_pm : ai->r_abs16;
        case PIR_REL_REL32:    return ai->r_rel32;
        default:               return 0u;
    }
}

static void elf_sec_type_and_entsize(const PirObjSec *s, uint32_t ptr_bytes,
                                     uint32_t *out_sht, uint64_t *out_entsz) {
    if (s->is_nobits) {
        *out_sht   = ELF_SHT_NOBITS;
        *out_entsz = 0u;
        return;
    }
    if (s->kind == PIR_SEC_INIT_ARRAY || pir_obj_sec_is_prefix(s->name, ".init_array")) {
        *out_sht   = ELF_SHT_INIT_ARRAY;
        *out_entsz = (uint64_t)ptr_bytes;
        return;
    }
    if (s->kind == PIR_SEC_FINI_ARRAY || pir_obj_sec_is_prefix(s->name, ".fini_array")) {
        *out_sht   = ELF_SHT_FINI_ARRAY;
        *out_entsz = (uint64_t)ptr_bytes;
        return;
    }
    if (pir_obj_sec_is_prefix(s->name, ".preinit_array")) {
        *out_sht   = ELF_SHT_PREINIT_ARRAY;
        *out_entsz = (uint64_t)ptr_bytes;
        return;
    }
    *out_sht   = ELF_SHT_PROGBITS;
    *out_entsz = 0u;
}

bool pir_obj_write_elf(const PirObj *obj, const PirTargetSpec *target, const char *output_path) {
    ElfArchInfo ai;
    if (!get_elf_arch_info(target, &ai)) return false;

    bool is_64      = ai.is_64;
    bool be         = target->is_big_endian;
    bool emit_note  = (target->os != PIR_OS_BAREMETAL);
    uint32_t ptr_al = is_64 ? 8u : 4u;
    uint32_t nsec   = obj->sec_len;

    /* Lazy copy-on-write buffers: untouched sections (e.g. all ELF64 RELA) are never cloned. */
    uint8_t **sec_copies = (uint8_t **)calloc(nsec + 1u, sizeof(uint8_t *));
    if (!sec_copies) abort();

    PirByteBuf shstrtab        = { 0 };
    PirByteBuf strtab          = { 0 };
    PirByteBuf symtab          = { 0 };
    PirByteBuf symtab_shndx_bb = { 0 };
    bool need_symtab_shndx = (nsec >= ELF_SHN_LORESERVE);
    PirByteBuf *shndx_out  = need_symtab_shndx ? &symtab_shndx_bb : NULL;
    pir_bb_strtab_add(&shstrtab, "");
    pir_bb_strtab_add(&strtab, "");

    /* Build ELF symbol table:
     *   [0] NULL
     *   [1 .. nsec] section symbols (STT_SECTION, STB_LOCAL)
     *   locals from obj->syms
     *   globals/weaks/undefs from obj->syms
     */
    uint32_t *sym_map = (uint32_t *)calloc(obj->sym_len + 1u, sizeof(uint32_t));
    if (!sym_map) abort();

    emit_elf_sym(&symtab, shndx_out, is_64, be, 0u, 0u, 0u, 0u, 0u, 0u); /* [0] STN_UNDEF */
    for (uint32_t i = 0u; i < nsec; ++i) {
        emit_elf_sym(&symtab, shndx_out, is_64, be, 0u,
                     (uint8_t)((ELF_STB_LOCAL << 4u) | ELF_STT_SECTION),
                     ELF_STV_DEFAULT, i + 1u, 0u, 0u);
    }
    uint32_t elf_sym_count = 1u + nsec;

    bool reloc_ok = true;

    /* Pass 1: defined LOCAL symbols */
    for (uint32_t i = 0u; i < obj->sym_len; ++i) {
        const PirObjSym *sy = &obj->syms[i];
        if (!sy->is_defined || sy->bind != PIR_SYM_LOCAL) continue;
        if (sy->sec_idx >= nsec) {
            reloc_ok = false;
            break;
        }
        uint32_t name_off = pir_bb_strtab_add(&strtab, sy->name);
        uint8_t stt = (sy->type == PIR_SYM_FUNC)   ? ELF_STT_FUNC
                    : (sy->type == PIR_SYM_OBJECT) ? ELF_STT_OBJECT
                    : (sy->type == PIR_SYM_TLS)    ? ELF_STT_TLS : ELF_STT_NOTYPE;
        uint64_t val = sy->offset;
        if (ai.is_thumb && sy->type == PIR_SYM_FUNC) val |= 1u;
        uint8_t st_other = (uint8_t)(ELF_STV_DEFAULT | (sy->elf_other & 0xFCu));
        emit_elf_sym(&symtab, shndx_out, is_64, be, name_off,
                     (uint8_t)((ELF_STB_LOCAL << 4u) | stt),
                     st_other, sy->sec_idx + 1u, val, sy->size);
        sym_map[i] = elf_sym_count++;
    }
    uint32_t first_global = elf_sym_count;

    /* Pass 2: GLOBAL / WEAK / HIDDEN / UNDEF symbols */
    for (uint32_t i = 0u; i < obj->sym_len && reloc_ok; ++i) {
        const PirObjSym *sy = &obj->syms[i];
        if (sy->is_defined && sy->bind == PIR_SYM_LOCAL) continue;
        if (sy->is_defined && sy->sec_idx >= nsec) {
            reloc_ok = false;
            break;
        }
        uint32_t name_off = pir_bb_strtab_add(&strtab, sy->name);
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
        uint32_t full_shndx = sy->is_defined ? (sy->sec_idx + 1u) : 0u;
        uint64_t val        = sy->is_defined ? sy->offset : 0u;
        if (sy->is_defined && ai.is_thumb && sy->type == PIR_SYM_FUNC) val |= 1u;
        uint8_t st_other = (uint8_t)(stv | (sy->elf_other & 0xFCu));
        emit_elf_sym(&symtab, shndx_out, is_64, be, name_off,
                     (uint8_t)((stb << 4u) | stt),
                     st_other, full_shndx, val, sy->is_defined ? sy->size : 0u);
        sym_map[i] = elf_sym_count++;
    }

    /* Build per-section .rela / .rel buffers */
    PirByteBuf *rel_bufs = (PirByteBuf *)calloc(nsec + 1u, sizeof(PirByteBuf));
    if (!rel_bufs) abort();
    uint32_t n_rel_secs = 0u;
    for (uint32_t si = 0u; si < nsec && reloc_ok; ++si) {
        const PirObjSec *s = &obj->secs[si];
        for (uint32_t ri = 0u; ri < s->reloc_len; ++ri) {
            const PirObjReloc *r = &s->relocs[ri];
            if (r->sym_idx >= obj->sym_len) {
                reloc_ok = false;
                break;
            }
            int64_t addend = r->addend;
            if (r->kind == PIR_REL_REL32 && r->sub_sym_idx != UINT32_MAX) {
                uint8_t *mut = s->is_nobits ? NULL : pir_obj_sec_mutable(obj, sec_copies, si);
                PirObjRel32Result rr = pir_obj_resolve_rel32_sub(
                    obj, si, mut, r, be, ai.is_thumb, &addend);
                if (rr == PIR_REL32_ERROR) {
                    reloc_ok = false;
                    break;
                }
                if (rr == PIR_REL32_RESOLVED) {
                    continue;
                }
            }
            uint64_t min_width = 0u;
            if (r->kind == PIR_REL_ABS64) {
                min_width = 8u;
            } else if (r->kind == PIR_REL_ABS32 || r->kind == PIR_REL_REL32) {
                min_width = 4u;
            } else if (r->kind == PIR_REL_ABS16 || r->kind == PIR_REL_ABS16_PM) {
                min_width = 2u;
            }
            const uint8_t *ro_data = sec_copies[si] ? sec_copies[si] : s->data;
            if (min_width > 0u && !pir_obj_sec_in_bounds(s, ro_data, r->offset, min_width)) {
                reloc_ok = false;
                break;
            }
            uint32_t rtype = elf_reloc_type(&ai, target->arch, r, &addend);
            if (rtype == 0u) {
                reloc_ok = false;
                break;
            }
            uint32_t esym = sym_map[r->sym_idx];

            if (is_64) {
                /* ELF64 SHT_RELA (24 bytes) */
                pir_bb_u64(&rel_bufs[si], r->offset, be);
                if (ai.is_mips64) {
                    /* Elf64_Mips_Rela: uint32 r_sym; uint8 r_ssym, r_type3, r_type2, r_type */
                    pir_bb_u32(&rel_bufs[si], esym, be);
                    pir_bb_u8(&rel_bufs[si], 0u);
                    pir_bb_u8(&rel_bufs[si], 0u);
                    pir_bb_u8(&rel_bufs[si], 0u);
                    pir_bb_u8(&rel_bufs[si], (uint8_t)(rtype & 0xFFu));
                } else {
                    pir_bb_u64(&rel_bufs[si], ((uint64_t)esym << 32u) | (uint64_t)rtype, be);
                }
                pir_bb_u64(&rel_bufs[si], (uint64_t)addend, be);
            } else {
                if (r->offset > UINT32_MAX || esym > 0xFFFFFFu) {
                    reloc_ok = false;
                    break;
                }
                if (ai.use_rel) {
                    /* ELF32 SHT_REL (8 bytes): patch explicit addend for generic 32-bit data relocs */
                    if (r->kind == PIR_REL_ABS32 || r->kind == PIR_REL_REL32) {
                        if (addend != 0) {
                            uint8_t *mut = s->is_nobits ? NULL : pir_obj_sec_mutable(obj, sec_copies, si);
                            uint32_t cur = 0u;
                            if (addend < INT32_MIN || addend > INT32_MAX ||
                                !pir_obj_sec_read_u32(s, mut, r->offset, be, &cur)) {
                                reloc_ok = false;
                                break;
                            }
                            int64_t sum = (int64_t)(int32_t)cur + addend;
                            if (sum < INT32_MIN || sum > INT32_MAX ||
                                !pir_obj_patch_sec_u32(s, mut, r->offset,
                                                       (uint32_t)(int32_t)sum, be)) {
                                reloc_ok = false;
                                break;
                            }
                        }
                    } else if (addend != 0) {
                        reloc_ok = false;
                        break;
                    }
                    pir_bb_u32(&rel_bufs[si], (uint32_t)r->offset, be);
                    pir_bb_u32(&rel_bufs[si], ((esym & 0xFFFFFFu) << 8u) | (rtype & 0xFFu), be);
                } else {
                    /* ELF32 SHT_RELA (12 bytes) */
                    if (addend < INT32_MIN || addend > INT32_MAX) {
                        reloc_ok = false;
                        break;
                    }
                    pir_bb_u32(&rel_bufs[si], (uint32_t)r->offset, be);
                    pir_bb_u32(&rel_bufs[si], ((esym & 0xFFFFFFu) << 8u) | (rtype & 0xFFu), be);
                    pir_bb_u32(&rel_bufs[si], (uint32_t)(int32_t)addend, be);
                }
            }
        }
        if (rel_bufs[si].len > 0u) n_rel_secs++;
    }

    uint32_t *sec_name_off = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    uint32_t *rel_name_off = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    uint64_t *sec_file_off = (uint64_t *)calloc(nsec + 1u, sizeof(uint64_t));
    uint64_t *rel_file_off = (uint64_t *)calloc(nsec + 1u, sizeof(uint64_t));
    if (!sec_name_off || !rel_name_off || !sec_file_off || !rel_file_off) abort();

    PirByteBuf file = { 0 };
    bool ok = false;

    if (reloc_ok) {
        uint32_t next_shndx        = 1u + nsec;
        uint32_t note_shndx        = emit_note ? next_shndx++ : 0u;
        uint32_t rel_base_idx      = next_shndx;
        (void)note_shndx;
        uint32_t symtab_shndx      = rel_base_idx + n_rel_secs;
        uint32_t next_meta_shndx   = symtab_shndx + 1u;
        uint32_t symtab_xidx_shndx = need_symtab_shndx ? next_meta_shndx++ : 0u;
        (void)symtab_xidx_shndx;
        uint32_t strtab_shndx      = next_meta_shndx++;
        uint32_t shstrtab_shndx    = next_meta_shndx++;
        uint32_t total_shdrs       = next_meta_shndx;

        /* Populate shstrtab names */
        for (uint32_t i = 0u; i < nsec; ++i) {
            sec_name_off[i] = pir_bb_strtab_add(&shstrtab, obj->secs[i].name);
        }
        uint32_t note_name_off = emit_note ? pir_bb_strtab_add(&shstrtab, ".note.GNU-stack") : 0u;
        const char *rel_pfx = (!is_64 && ai.use_rel) ? ".rel" : ".rela";
        for (uint32_t i = 0u; i < nsec; ++i) {
            if (rel_bufs[i].len > 0u) {
                rel_name_off[i] = strtab_add_concat(&shstrtab, rel_pfx, obj->secs[i].name);
            }
        }
        uint32_t symtab_name_off      = pir_bb_strtab_add(&shstrtab, ".symtab");
        uint32_t symtab_xidx_name_off = need_symtab_shndx ? pir_bb_strtab_add(&shstrtab, ".symtab_shndx") : 0u;
        uint32_t strtab_name_off      = pir_bb_strtab_add(&shstrtab, ".strtab");
        uint32_t shstrtab_name_off    = pir_bb_strtab_add(&shstrtab, ".shstrtab");

        /* Assemble final ELF file buffer */
        uint16_t ehdr_sz = is_64 ? 64u : 52u;
        pir_bb_zeros(&file, ehdr_sz); /* Reserve Elf_Ehdr */

        for (uint32_t i = 0u; i < nsec; ++i) {
            const PirObjSec *s = &obj->secs[i];
            if (!s->is_nobits) {
                pir_bb_align(&file, s->align > 1u ? (size_t)s->align : 1u);
                sec_file_off[i] = (uint64_t)file.len;
                if (s->len > 0u) {
                    const uint8_t *sdata = sec_copies[i] ? sec_copies[i] : s->data;
                    if (sdata) pir_bb_append(&file, sdata, (size_t)s->len);
                    else       pir_bb_zeros(&file, (size_t)s->len);
                }
            } else {
                sec_file_off[i] = (uint64_t)file.len;
            }
        }
        uint64_t note_file_off = (uint64_t)file.len;

        for (uint32_t i = 0u; i < nsec; ++i) {
            if (rel_bufs[i].len > 0u) {
                pir_bb_align(&file, ptr_al);
                rel_file_off[i] = (uint64_t)file.len;
                pir_bb_append(&file, rel_bufs[i].data, rel_bufs[i].len);
            }
        }

        pir_bb_align(&file, ptr_al);
        uint64_t symtab_file_off = (uint64_t)file.len;
        pir_bb_append(&file, symtab.data, symtab.len);

        uint64_t symtab_xidx_file_off = 0u;
        if (need_symtab_shndx) {
            pir_bb_align(&file, 4u);
            symtab_xidx_file_off = (uint64_t)file.len;
            pir_bb_append(&file, symtab_shndx_bb.data, symtab_shndx_bb.len);
        }

        uint64_t strtab_file_off = (uint64_t)file.len;
        pir_bb_append(&file, strtab.data, strtab.len);

        uint64_t shstrtab_file_off = (uint64_t)file.len;
        pir_bb_append(&file, shstrtab.data, shstrtab.len);

        pir_bb_align(&file, ptr_al);
        uint64_t shoff = (uint64_t)file.len;

        /* Emit Section Header Table (with gABI extended numbering in shdr[0] when >= 0xFF00) */
        uint64_t sh0_size = (total_shdrs >= ELF_SHN_LORESERVE) ? (uint64_t)total_shdrs : 0u;
        uint32_t sh0_link = (shstrtab_shndx >= ELF_SHN_LORESERVE) ? shstrtab_shndx : 0u;
        pir_elf_emit_shdr(&file, is_64, be, 0u, ELF_SHT_NULL, 0u, 0u, 0u, sh0_size, sh0_link, 0u, 0u, 0u);
        for (uint32_t i = 0u; i < nsec; ++i) {
            const PirObjSec *s = &obj->secs[i];
            uint32_t sht = ELF_SHT_PROGBITS;
            uint64_t entsz = 0u;
            elf_sec_type_and_entsize(s, target->ptr_bytes, &sht, &entsz);
            uint64_t shf = ELF_SHF_ALLOC;
            if (s->is_write) shf |= ELF_SHF_WRITE;
            if (s->is_exec)  shf |= ELF_SHF_EXECINSTR;
            if (s->is_tls)   shf |= ELF_SHF_TLS;
            pir_elf_emit_shdr(&file, is_64, be, sec_name_off[i], sht, shf, 0u, sec_file_off[i], s->len,
                              0u, 0u, (uint64_t)(s->align ? s->align : 1u), entsz);
        }
        if (emit_note) {
            pir_elf_emit_shdr(&file, is_64, be, note_name_off, ELF_SHT_PROGBITS, 0u, 0u,
                              note_file_off, 0u, 0u, 0u, 1u, 0u);
        }
        uint32_t rel_sht   = (!is_64 && ai.use_rel) ? ELF_SHT_REL : ELF_SHT_RELA;
        uint64_t rel_entsz = is_64 ? 24u : (ai.use_rel ? 8u : 12u);
        for (uint32_t i = 0u; i < nsec; ++i) {
            if (rel_bufs[i].len > 0u) {
                pir_elf_emit_shdr(&file, is_64, be, rel_name_off[i], rel_sht, ELF_SHF_INFO_LINK, 0u,
                                  rel_file_off[i], (uint64_t)rel_bufs[i].len,
                                  symtab_shndx, i + 1u, ptr_al, rel_entsz);
            }
        }
        pir_elf_emit_shdr(&file, is_64, be, symtab_name_off, ELF_SHT_SYMTAB, 0u, 0u, symtab_file_off,
                          (uint64_t)symtab.len, strtab_shndx, first_global, ptr_al, is_64 ? 24u : 16u);
        if (need_symtab_shndx) {
            pir_elf_emit_shdr(&file, is_64, be, symtab_xidx_name_off, ELF_SHT_SYMTAB_SHNDX, 0u, 0u,
                              symtab_xidx_file_off, (uint64_t)symtab_shndx_bb.len, symtab_shndx, 0u, 4u, 4u);
        }
        pir_elf_emit_shdr(&file, is_64, be, strtab_name_off, ELF_SHT_STRTAB, 0u, 0u, strtab_file_off,
                          (uint64_t)strtab.len, 0u, 0u, 1u, 0u);
        pir_elf_emit_shdr(&file, is_64, be, shstrtab_name_off, ELF_SHT_STRTAB, 0u, 0u, shstrtab_file_off,
                          (uint64_t)shstrtab.len, 0u, 0u, 1u, 0u);

        /* Patch Elf_Ehdr at offset 0 */
        uint8_t osabi = (target->os == PIR_OS_FREEBSD)    ? 9u
                      : (target->os == PIR_OS_OPENBSD)    ? 12u
                      : (target->arch == PIR_ARCH_MSP430) ? 255u
                                                          : 0u;
        uint32_t eflags = obj->has_elf_flags ? obj->elf_flags : ai.e_flags;
        PirByteBuf hdr = { 0 };
        pir_elf_emit_ehdr(&hdr, is_64, be, osabi, ELF_ET_REL, ai.e_machine,
                          0u, 0u, shoff, eflags, 0u,
                          (total_shdrs >= ELF_SHN_LORESERVE) ? 0u : (uint16_t)total_shdrs,
                          (shstrtab_shndx >= ELF_SHN_LORESERVE)
                              ? (uint16_t)ELF_SHN_XINDEX : (uint16_t)shstrtab_shndx);
        memcpy(file.data, hdr.data, ehdr_sz);
        free(hdr.data);

        ok = pir_obj_write_file(output_path, file.data, file.len);
    }

    pir_obj_free_section_clones(sec_copies, nsec);
    for (uint32_t i = 0u; i < nsec; ++i) {
        free(rel_bufs[i].data);
    }
    free(rel_bufs);
    free(sym_map);
    free(sec_name_off);
    free(rel_name_off);
    free(sec_file_off);
    free(rel_file_off);
    free(shstrtab.data);
    free(strtab.data);
    free(symtab.data);
    free(symtab_shndx_bb.data);
    free(file.data);
    return ok;
}
