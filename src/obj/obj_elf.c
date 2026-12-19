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

static bool get_elf_arch_info(const PirTargetSpec *target, ElfArchInfo *out) {
    memset(out, 0, sizeof(*out));
    switch ((unsigned)target->arch) {
        case PIR_ARCH_X86_64:
            out->e_machine = ELF_EM_X86_64;
            out->is_64     = true;
            out->r_abs64   = R_X86_64_64;
            out->r_abs32   = R_X86_64_32;
            out->r_rel32   = R_X86_64_PC32;
            return true;
        case PIR_ARCH_ARM64:
            out->e_machine = ELF_EM_AARCH64;
            out->is_64     = true;
            out->r_abs64   = R_AARCH64_ABS64;
            out->r_abs32   = R_AARCH64_ABS32;
            out->r_rel32   = R_AARCH64_PREL32;
            return true;
        case PIR_ARCH_RV64:
            out->e_machine = ELF_EM_RISCV;
            out->is_64     = true;
            out->e_flags   = 0x4u; /* EF_RISCV_FLOAT_ABI_DOUBLE */
            out->r_abs64   = 2u;   /* R_RISCV_64 */
            out->r_abs32   = 1u;   /* R_RISCV_32 */
            out->r_rel32   = 57u;  /* R_RISCV_32_PCREL */
            return true;
        case PIR_ARCH_RV32:
            out->e_machine = ELF_EM_RISCV;
            out->is_64     = false;
            out->e_flags   = (target->caps.has_rvc ? EF_RISCV_RVC : 0u)
                           | (target->caps.has_hw_f64 ? EF_RISCV_FLOAT_ABI_DOUBLE
                              : (target->caps.has_hw_fp ? EF_RISCV_FLOAT_ABI_SINGLE : 0u));
            out->r_abs32   = 1u;   /* R_RISCV_32 */
            out->r_rel32   = 57u;  /* R_RISCV_32_PCREL */
            return true;
        case PIR_ARCH_RV32EC:
            out->e_machine = ELF_EM_RISCV;
            out->is_64     = false;
            out->e_flags   = EF_RISCV_RVC | EF_RISCV_RVE;
            out->r_abs32   = 1u;   /* R_RISCV_32 */
            out->r_rel32   = 57u;  /* R_RISCV_32_PCREL */
            return true;
        case PIR_ARCH_LOONGARCH64:
            out->e_machine = ELF_EM_LOONGARCH;
            out->is_64     = true;
            out->e_flags   = 0x43u; /* EF_LARCH_ABI_DOUBLE_FLOAT | EF_LARCH_OBJABI_V1 */
            out->r_abs64   = 2u;    /* R_LARCH_64 */
            out->r_abs32   = 1u;    /* R_LARCH_32 */
            out->r_rel32   = 99u;   /* R_LARCH_32_PCREL */
            return true;
        case PIR_ARCH_I386:
            out->e_machine = ELF_EM_386;
            out->is_64     = false;
            out->use_rel   = true;
            out->r_abs32   = 1u;    /* R_386_32 */
            out->r_rel32   = 2u;    /* R_386_PC32 */
            return true;
        case PIR_ARCH_ARM32:
            out->e_machine = ELF_EM_ARM;
            out->is_64     = false;
            out->use_rel   = true;
            out->e_flags   = 0x05000000u; /* EF_ARM_EABI_VER5 */
            out->r_abs32   = 2u;          /* R_ARM_ABS32 */
            out->r_rel32   = 3u;          /* R_ARM_REL32 */
            return true;
        case PIR_ARCH_THUMB2:
        case PIR_ARCH_THUMB1:
            out->e_machine = ELF_EM_ARM;
            out->is_64     = false;
            out->use_rel   = true;
            out->is_thumb  = true;
            out->e_flags   = 0x05000000u; /* EF_ARM_EABI_VER5 */
            out->r_abs32   = 2u;          /* R_ARM_ABS32 */
            out->r_rel32   = 3u;          /* R_ARM_REL32 */
            return true;
        case PIR_ARCH_PPC64:
            out->e_machine = ELF_EM_PPC64;
            out->is_64     = true;
            out->e_flags   = 2u; /* EF_PPC64_ABI_V2 */
            out->r_abs64   = 38u; /* R_PPC64_ADDR64 */
            out->r_abs32   = 1u;  /* R_PPC64_ADDR32 */
            out->r_rel32   = 26u; /* R_PPC64_REL32 */
            return true;
        case PIR_ARCH_PPC32:
            out->e_machine = ELF_EM_PPC;
            out->is_64     = false;
            out->r_abs32   = 1u;  /* R_PPC_ADDR32 */
            out->r_rel32   = 26u; /* R_PPC_REL32 */
            return true;
        case PIR_ARCH_MIPS64:
            out->e_machine = ELF_EM_MIPS;
            out->is_64     = true;
            out->is_mips64 = true;
            out->e_flags   = 0x80000000u; /* EF_MIPS_ARCH_64R2 */
            out->r_abs64   = 18u;         /* R_MIPS_64 */
            out->r_abs32   = 2u;          /* R_MIPS_32 */
            out->r_rel32   = 248u;        /* R_MIPS_PC32 */
            return true;
        case PIR_ARCH_MIPS32:
            out->e_machine = ELF_EM_MIPS;
            out->is_64     = false;
            out->use_rel   = true;
            out->e_flags   = 0x70001000u; /* EF_MIPS_ARCH_32R2 | EF_MIPS_ABI_O32 */
            out->r_abs32   = 2u;          /* R_MIPS_32 */
            out->r_rel32   = 248u;        /* R_MIPS_PC32 */
            return true;
        case PIR_ARCH_SPARC64:
            out->e_machine = ELF_EM_SPARCV9;
            out->is_64     = true;
            out->r_abs64   = 32u; /* R_SPARC_64 */
            out->r_abs32   = 3u;  /* R_SPARC_32 */
            out->r_rel32   = 6u;  /* R_SPARC_DISP32 */
            return true;
        case PIR_ARCH_SPARC32:
            out->e_machine = ELF_EM_SPARC;
            out->is_64     = false;
            out->r_abs32   = 3u; /* R_SPARC_32 */
            out->r_rel32   = 6u; /* R_SPARC_DISP32 */
            return true;
        case PIR_ARCH_S390X:
            out->e_machine = ELF_EM_S390;
            out->is_64     = true;
            out->r_abs64   = 22u; /* R_390_64 */
            out->r_abs32   = 4u;  /* R_390_32 */
            out->r_rel32   = 5u;  /* R_390_PC32 */
            return true;
        case PIR_ARCH_M68K:
            out->e_machine = ELF_EM_68K;
            out->is_64     = false;
            out->r_abs32   = 1u; /* R_68K_32 */
            out->r_rel32   = 4u; /* R_68K_PC32 */
            return true;
        case PIR_ARCH_AVR:
            out->e_machine  = ELF_EM_AVR;
            out->is_64      = false;
            out->e_flags    = 0x33u; /* EF_AVR_ARCH_AVR51 (ATmega1280) */
            out->r_abs32    = 1u;    /* R_AVR_32 */
            out->r_abs16    = 4u;    /* R_AVR_16 */
            out->r_abs16_pm = 5u;    /* R_AVR_16_PM */
            out->r_rel32    = 36u;   /* R_AVR_32_PCREL */
            return true;
        case PIR_ARCH_MSP430:
            out->e_machine = ELF_EM_MSP430;
            out->is_64     = false;
            out->r_abs32   = 1u; /* R_MSP430_32 */
            out->r_abs16   = 5u; /* R_MSP430_16_BYTE */
            out->r_rel32   = 0u; /* No 32-bit PC-rel reloc on MSP430 */
            return true;
        case PIR_ARCH_XTENSA:
            out->e_machine = ELF_EM_XTENSA;
            out->is_64     = false;
            out->r_abs32   = 1u;  /* R_XTENSA_32 */
            out->r_rel32   = 14u; /* R_XTENSA_32_PCREL */
            return true;
        case PIR_ARCH_I8051:
            out->e_machine = ELF_EM_8051;
            out->is_64     = false;
            out->r_abs32   = 1u;
            out->r_abs16   = 2u;
            out->r_rel32   = 0u;
            return true;
        case PIR_ARCH_STM8:
            out->e_machine = ELF_EM_STM8;
            out->is_64     = false;
            out->r_abs32   = 4u; /* R_STM8_32 */
            out->r_abs16   = 2u; /* R_STM8_16 */
            out->r_rel32   = 0u;
            return true;
        case PIR_ARCH_PIC18:
            out->e_machine = ELF_EM_MCHP_PIC;
            out->is_64     = false;
            out->e_flags   = 18u;
            out->r_abs32   = 1u;
            out->r_abs16   = 2u;
            out->r_rel32   = 0u;
            return true;
        case PIR_ARCH_PIC16:
            out->e_machine = ELF_EM_MCHP_PIC;
            out->is_64     = false;
            out->e_flags   = 16u;
            out->r_abs32   = 1u;
            out->r_abs16   = 2u;
            out->r_rel32   = 0u;
            return true;
        case PIR_ARCH_Z80:
            out->e_machine = ELF_EM_Z80;
            out->is_64     = false;
            out->r_abs32   = 6u; /* R_Z80_32 */
            out->r_abs16   = 4u; /* R_Z80_16 */
            out->r_rel32   = 0u;
            return true;
        case PIR_ARCH_MOS6502:
            out->e_machine = ELF_EM_MOS;
            out->is_64     = false;
            out->e_flags   = 0x0001u; /* EF_MOS_ARCH_6502 */
            out->r_abs32   = 5u;      /* R_MOS_ABS32 */
            out->r_abs16   = 2u;      /* R_MOS_ADDR16 */
            out->r_rel32   = 0u;
            return true;
        case PIR_ARCH_MOS65C02:
            out->e_machine = ELF_EM_MOS;
            out->is_64     = false;
            out->e_flags   = 0x0002u; /* EF_MOS_ARCH_65C02 */
            out->r_abs32   = 5u;
            out->r_abs16   = 2u;
            out->r_rel32   = 0u;
            return true;
        case PIR_ARCH_MOS65816:
            out->e_machine = ELF_EM_MOS;
            out->is_64     = false;
            out->e_flags   = 0x0010u; /* EF_MOS_ARCH_W65816 */
            out->r_abs32   = 5u;
            out->r_abs16   = 2u;
            out->r_rel32   = 0u;
            return true;
        case PIR_ARCH_I8086:
            out->e_machine = ELF_EM_386;
            out->is_64     = false;
            out->use_rel   = false; /* SHT_RELA preserves full addends for R_386_16 / R_386_PC16 */
            out->e_flags   = EF_I8086_REAL;
            out->r_abs32   = 1u;          /* R_386_32 */
            out->r_abs16   = R_386_16;    /* 20 */
            out->r_rel32   = 2u;          /* R_386_PC32 */
            return true;
        case PIR_ARCH_PIC24:
            out->e_machine  = ELF_EM_DSPIC;
            out->is_64      = false;
            out->r_abs32    = R_DSPIC_32;
            out->r_abs16    = R_DSPIC_16;
            out->r_abs16_pm = R_DSPIC_16_PM;
            out->r_rel32    = 0u;
            return true;
        default:
            return false;
    }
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

static uint32_t elf_reloc_type(const ElfArchInfo *ai, PirArch arch,
                               const PirObjReloc *r, int64_t *addend_io) {
    if (r->kind == PIR_REL_ELF_RAW) {
        return r->raw_type;
    }
    if (arch == PIR_ARCH_ARM64) {
        switch ((unsigned)r->kind) {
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
        switch ((unsigned)r->kind) {
            case PIR_REL_ABS64:        return R_X86_64_64;
            case PIR_REL_ABS32:        return R_X86_64_32;
            case PIR_REL_REL32:        return R_X86_64_PC32;
            case PIR_REL_X64_PC32:     *addend_io -= 4; return R_X86_64_PC32;
            case PIR_REL_X64_PC32_1:   *addend_io -= 5; return R_X86_64_PC32;
            case PIR_REL_X64_PC32_2:   *addend_io -= 6; return R_X86_64_PC32;
            case PIR_REL_X64_PC32_4:   *addend_io -= 8; return R_X86_64_PC32;
            case PIR_REL_X64_PLT32:    *addend_io -= 4; return R_X86_64_PLT32;
            case PIR_REL_X64_GOTPCREL: *addend_io -= 4; return R_X86_64_REX_GOTPCRELX;
            case PIR_REL_X64_TPOFF32:  return R_X86_64_TPOFF32;
            case PIR_REL_X64_GOTTPOFF: *addend_io -= 4; return R_X86_64_GOTTPOFF;
            default:                   return 0u;
        }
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

    /* Copy mutable section bytes so in-place resolved REL32 / SHT_REL addends don't mutate const PirObj. */
    uint8_t **sec_copies = pir_obj_clone_sections(obj, NULL);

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
                PirObjRel32Result rr = pir_obj_resolve_rel32_sub(
                    obj, si, sec_copies[si], r, be, ai.is_thumb, &addend);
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
            if (min_width > 0u && !pir_obj_sec_in_bounds(s, sec_copies[si], r->offset, min_width)) {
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
                            uint32_t cur = 0u;
                            if (addend < INT32_MIN || addend > INT32_MAX ||
                                !pir_obj_sec_read_u32(s, sec_copies[si], r->offset, be, &cur)) {
                                reloc_ok = false;
                                break;
                            }
                            int64_t sum = (int64_t)(int32_t)cur + addend;
                            if (sum < INT32_MIN || sum > INT32_MAX ||
                                !pir_obj_patch_sec_u32(s, sec_copies[si], r->offset,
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
                if (s->len > 0u) pir_bb_append(&file, sec_copies[i], (size_t)s->len);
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
