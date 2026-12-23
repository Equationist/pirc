/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * Universal ELF32 & ELF64 Linker Plugin (LE & BE, REL & RELA, ET_EXEC & raw binary).
 * Supports all 23 native PIR architectures, GNU -T linker scripts, GOT/TOC/TLS synthesis,
 * PPC64 ELFv2 local entry points, RISC-V PCREL_LO12 pairing, and MIPS HI16/LO16 pairing.
 */

#include "ld/ld.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * ELF Object Parser (ELF32 & ELF64, LE & BE, REL & RELA)
 * ========================================================================= */

bool pir_ld_elf_parse_obj(PirLdCtx *ctx, PirLdObj *obj) {
    const uint8_t *raw = obj->raw;
    size_t len = obj->raw_len;
    if (len < 52u) {
        pir_ld_error(ctx, "'%s': truncated ELF header", obj->path);
        return false;
    }
    uint8_t cls  = raw[4];
    uint8_t data = raw[5];
    if ((cls != ELF_CLASS_32 && cls != ELF_CLASS_64) ||
        (data != ELF_DATA_LSB && data != ELF_DATA_MSB)) {
        pir_ld_error(ctx, "'%s': invalid ELF class/endianness", obj->path);
        return false;
    }
    bool is_64 = (cls == ELF_CLASS_64);
    bool be    = (data == ELF_DATA_MSB);
    if (is_64 && len < 64u) {
        pir_ld_error(ctx, "'%s': truncated ELF64 header", obj->path);
        return false;
    }

    uint16_t e_type    = pir_buf_read_u16(raw + 16u, be);
    uint16_t e_machine = pir_buf_read_u16(raw + 18u, be);
    uint64_t e_shoff   = is_64 ? pir_buf_read_u64(raw + 40u, be)
                               : (uint64_t)pir_buf_read_u32(raw + 32u, be);
    uint32_t e_flags   = pir_buf_read_u32(raw + (is_64 ? 48u : 36u), be);
    uint16_t e_shentsz = pir_buf_read_u16(raw + (is_64 ? 58u : 46u), be);
    uint16_t e_shnum16 = pir_buf_read_u16(raw + (is_64 ? 60u : 48u), be);
    uint16_t e_shstr16 = pir_buf_read_u16(raw + (is_64 ? 62u : 50u), be);

    if (e_type != ELF_ET_REL) {
        pir_ld_error(ctx, "'%s': expected ET_REL relocatable object (got type %u)", obj->path, e_type);
        return false;
    }

    if (ctx->elf_machine == 0u) {
        ctx->is_64       = is_64;
        ctx->is_be       = be;
        ctx->elf_machine = e_machine;
        ctx->elf_osabi   = raw[7];
        ctx->elf_flags   = e_flags;
    } else if (ctx->elf_machine != e_machine || ctx->is_64 != is_64 || ctx->is_be != be) {
        pir_ld_error(ctx, "'%s': incompatible ELF architecture/class/endianness", obj->path);
        return false;
    } else if (ctx->elf_machine == ELF_EM_RISCV) {
        /* Merge RISC-V e_flags: OR EF_RISCV_RVC and preserve EF_RISCV_RVE/float ABI. */
        ctx->elf_flags |= (e_flags & (EF_RISCV_RVC | EF_RISCV_RVE));
        if ((ctx->elf_flags & 0x6u) == 0u && (e_flags & 0x6u) != 0u) {
            ctx->elf_flags |= (e_flags & 0x6u);
        }
    } else if (ctx->elf_flags == 0u && e_flags != 0u) {
        ctx->elf_flags = e_flags;
    }

    uint32_t shnum = e_shnum16;
    uint32_t shstrndx = e_shstr16;
    if (e_shoff == 0u || e_shentsz < (is_64 ? 64u : 40u)) {
        return true; /* Empty object */
    }
    if (!pir_range_ok(len, e_shoff, (uint64_t)e_shentsz)) {
        pir_ld_error(ctx, "'%s': section header table out of bounds", obj->path);
        return false;
    }
    if (shnum == 0u) {
        const uint8_t *sh0 = raw + e_shoff;
        uint64_t shnum64 = is_64 ? pir_buf_read_u64(sh0 + 32u, be)
                                 : (uint64_t)pir_buf_read_u32(sh0 + 20u, be);
        if (shnum64 > UINT32_MAX) {
            pir_ld_error(ctx, "'%s': section count overflow", obj->path);
            return false;
        }
        shnum = (uint32_t)shnum64;
    }
    if (shstrndx == ELF_SHN_XINDEX) {
        const uint8_t *sh0 = raw + e_shoff;
        shstrndx = pir_buf_read_u32(sh0 + (is_64 ? 40u : 24u), be);
    }
    uint64_t sht_bytes = 0u;
    if (shnum == 0u || !pir_mul_u64_ok((uint64_t)shnum, (uint64_t)e_shentsz, &sht_bytes) ||
        !pir_range_ok(len, e_shoff, sht_bytes)) {
        pir_ld_error(ctx, "'%s': section headers exceed file size", obj->path);
        return false;
    }

    /* Locate shstrtab */
    const uint8_t *shstr = NULL;
    size_t shstr_sz = 0u;
    if (shstrndx < shnum) {
        const uint8_t *ss = raw + e_shoff + (uint64_t)shstrndx * e_shentsz;
        uint64_t off = is_64 ? pir_buf_read_u64(ss + 24u, be) : (uint64_t)pir_buf_read_u32(ss + 16u, be);
        uint64_t sz  = is_64 ? pir_buf_read_u64(ss + 32u, be) : (uint64_t)pir_buf_read_u32(ss + 20u, be);
        if (pir_range_ok(len, off, sz)) {
            shstr    = raw + off;
            shstr_sz = (size_t)sz;
        }
    }

    obj->sec_len = shnum;
    obj->secs    = (PirLdInSec *)calloc(shnum, sizeof(PirLdInSec));
    if (!obj->secs) abort();

    uint32_t symtab_idx = 0u;
    uint32_t strtab_idx = 0u;
    uint32_t xindex_idx = 0u;

    typedef struct {
        uint32_t sh_type;
        uint64_t sh_offset;
        uint64_t sh_size;
        uint32_t sh_link;
        uint32_t sh_info;
        uint64_t sh_entsize;
    } RawShdr;
    RawShdr *rsh = (RawShdr *)calloc(shnum, sizeof(RawShdr));
    if (!rsh) abort();

    for (uint32_t i = 0u; i < shnum; ++i) {
        const uint8_t *sh = raw + e_shoff + (uint64_t)i * e_shentsz;
        uint32_t name_off = pir_buf_read_u32(sh + 0u, be);
        uint32_t stype    = pir_buf_read_u32(sh + 4u, be);
        uint64_t sflags   = is_64 ? pir_buf_read_u64(sh + 8u, be)  : (uint64_t)pir_buf_read_u32(sh + 8u, be);
        uint64_t soff     = is_64 ? pir_buf_read_u64(sh + 24u, be) : (uint64_t)pir_buf_read_u32(sh + 16u, be);
        uint64_t ssz      = is_64 ? pir_buf_read_u64(sh + 32u, be) : (uint64_t)pir_buf_read_u32(sh + 20u, be);
        uint32_t slink    = pir_buf_read_u32(sh + (is_64 ? 40u : 24u), be);
        uint32_t sinfo    = pir_buf_read_u32(sh + (is_64 ? 44u : 28u), be);
        uint64_t salign   = is_64 ? pir_buf_read_u64(sh + 48u, be) : (uint64_t)pir_buf_read_u32(sh + 32u, be);
        uint64_t sentsz   = is_64 ? pir_buf_read_u64(sh + 56u, be) : (uint64_t)pir_buf_read_u32(sh + 36u, be);

        rsh[i].sh_type    = stype;
        rsh[i].sh_offset  = soff;
        rsh[i].sh_size    = ssz;
        rsh[i].sh_link    = slink;
        rsh[i].sh_info    = sinfo;
        rsh[i].sh_entsize = sentsz;

        PirLdInSec *s = &obj->secs[i];
        s->name      = pir_strtab_dup(shstr, shstr_sz, (size_t)name_off);
        s->size      = ssz;
        s->align     = salign > 0u ? salign : 1u;
        s->fmt_type  = stype;
        s->fmt_flags = sflags;
        s->out_sec   = -1;

        uint32_t fl = 0u;
        if (sflags & ELF_SHF_ALLOC)     fl |= LD_SEC_ALLOC;
        if (sflags & ELF_SHF_WRITE)     fl |= LD_SEC_WRITE;
        if (sflags & ELF_SHF_EXECINSTR) fl |= LD_SEC_EXEC;
        if (sflags & ELF_SHF_TLS)       fl |= LD_SEC_TLS;
        if (stype == ELF_SHT_NOBITS)    fl |= LD_SEC_NOBITS;
        if (stype == ELF_SHT_INIT_ARRAY) fl |= LD_SEC_INIT_ARRAY;
        if (stype == ELF_SHT_FINI_ARRAY) fl |= LD_SEC_FINI_ARRAY;
        s->flags = fl;

        if (stype != ELF_SHT_NOBITS && stype != ELF_SHT_NULL && ssz > 0u) {
            if (!pir_range_ok(len, soff, ssz)) {
                pir_ld_error(ctx, "'%s': section '%s' exceeds file size", obj->path, s->name);
                free(rsh);
                return false;
            }
            s->data = raw + soff;
        }

        if (stype == ELF_SHT_SYMTAB) {
            symtab_idx = i;
            strtab_idx = slink;
        } else if (stype == ELF_SHT_SYMTAB_SHNDX) {
            xindex_idx = i;
        }
    }

    /* Parse symbol table */
    if (symtab_idx != 0u && strtab_idx < shnum) {
        const RawShdr *st = &rsh[symtab_idx];
        const RawShdr *sr = &rsh[strtab_idx];
        uint64_t min_sym_entsz = is_64 ? 24u : 16u;
        uint64_t entsz = st->sh_entsize ? st->sh_entsize : min_sym_entsz;
        if (entsz < min_sym_entsz || !pir_range_ok(len, st->sh_offset, st->sh_size)) {
            pir_ld_error(ctx, "'%s': invalid SHT_SYMTAB bounds or entry size", obj->path);
            free(rsh);
            return false;
        }
        uint64_t nsyms64 = st->sh_size / entsz;
        if (nsyms64 > UINT32_MAX) {
            pir_ld_error(ctx, "'%s': symbol count overflow", obj->path);
            free(rsh);
            return false;
        }
        uint32_t nsyms = (uint32_t)nsyms64;
        const uint8_t *str_data = pir_range_ok(len, sr->sh_offset, sr->sh_size)
                                  ? (raw + sr->sh_offset) : NULL;
        size_t str_sz = str_data ? (size_t)sr->sh_size : 0u;
        const uint8_t *xidx_data = (xindex_idx != 0u &&
                                    pir_range_ok(len, rsh[xindex_idx].sh_offset, rsh[xindex_idx].sh_size))
                                   ? (raw + rsh[xindex_idx].sh_offset) : NULL;

        obj->sym_len = nsyms;
        obj->syms    = (PirLdInSym *)calloc(nsyms ? nsyms : 1u, sizeof(PirLdInSym));
        if (!obj->syms) abort();

        for (uint32_t k = 0u; k < nsyms; ++k) {
            const uint8_t *se = raw + st->sh_offset + (uint64_t)k * entsz;
            uint32_t st_name, st_shndx;
            uint8_t  st_info, st_other;
            uint64_t st_val, st_sz;
            if (is_64) {
                st_name  = pir_buf_read_u32(se + 0u, be);
                st_info  = se[4];
                st_other = se[5];
                st_shndx = pir_buf_read_u16(se + 6u, be);
                st_val   = pir_buf_read_u64(se + 8u, be);
                st_sz    = pir_buf_read_u64(se + 16u, be);
            } else {
                st_name  = pir_buf_read_u32(se + 0u, be);
                st_val   = (uint64_t)pir_buf_read_u32(se + 4u, be);
                st_sz    = (uint64_t)pir_buf_read_u32(se + 8u, be);
                st_info  = se[12];
                st_other = se[13];
                st_shndx = pir_buf_read_u16(se + 14u, be);
            }
            if (st_shndx == ELF_SHN_XINDEX && xidx_data && (uint64_t)(k + 1u) * 4u <= rsh[xindex_idx].sh_size) {
                st_shndx = pir_buf_read_u32(xidx_data + (uint64_t)k * 4u, be);
            }
            uint8_t bind = st_info >> 4u;
            uint8_t type = st_info & 0xFu;

            PirLdInSym *sy = &obj->syms[k];
            sy->name          = pir_strtab_dup(str_data, str_sz, (size_t)st_name);
            sy->sec_idx       = UINT32_MAX;
            sy->value         = st_val;
            sy->size          = st_sz;
            sy->elf_other     = st_other;
            sy->alias_sym_idx = UINT32_MAX;
            sy->global_idx    = UINT32_MAX;
            sy->is_func       = (type == ELF_STT_FUNC);
            sy->is_tls        = (type == ELF_STT_TLS);
            sy->is_hidden     = ((st_other & 3u) == ELF_STV_HIDDEN);
            sy->bind          = (bind == ELF_STB_LOCAL) ? LD_BIND_LOCAL
                              : (bind == ELF_STB_WEAK)  ? LD_BIND_WEAK : LD_BIND_GLOBAL;

            if (type == ELF_STT_SECTION && st_shndx < shnum) {
                sy->kind    = LD_SYM_SECTION;
                sy->sec_idx = st_shndx;
            } else if (st_shndx == ELF_SHN_UNDEF) {
                sy->kind = LD_SYM_UNDEF;
            } else if (st_shndx == ELF_SHN_ABS) {
                sy->kind = LD_SYM_ABS;
            } else if (st_shndx == ELF_SHN_COMMON) {
                sy->kind = LD_SYM_COMMON;
            } else if (st_shndx < shnum) {
                sy->kind    = LD_SYM_DEF;
                sy->sec_idx = st_shndx;
            } else {
                sy->kind = LD_SYM_UNDEF;
            }
        }
    }

    /* Parse SHT_RELA and SHT_REL relocation sections */
    bool is_mips64 = (is_64 && e_machine == ELF_EM_MIPS);
    for (uint32_t i = 0u; i < shnum; ++i) {
        const RawShdr *rs = &rsh[i];
        if (rs->sh_type != ELF_SHT_RELA && rs->sh_type != ELF_SHT_REL) continue;
        if (rs->sh_info >= shnum) continue;
        PirLdInSec *ts = &obj->secs[rs->sh_info];
        bool is_rela = (rs->sh_type == ELF_SHT_RELA);
        uint64_t min_rel_entsz = is_64 ? (is_rela ? 24u : 16u) : (is_rela ? 12u : 8u);
        uint64_t entsz = rs->sh_entsize ? rs->sh_entsize : min_rel_entsz;
        if (entsz < min_rel_entsz || !pir_range_ok(len, rs->sh_offset, rs->sh_size)) {
            pir_ld_error(ctx, "'%s': invalid relocation section bounds or entry size", obj->path);
            free(rsh);
            return false;
        }
        uint64_t nrel = rs->sh_size / entsz;

        for (uint64_t ri = 0u; ri < nrel; ++ri) {
            const uint8_t *re = raw + rs->sh_offset + ri * entsz;
            PirLdReloc r;
            memset(&r, 0, sizeof(r));
            r.has_addend  = is_rela;
            if (is_64) {
                r.offset = pir_buf_read_u64(re + 0u, be);
                if (is_mips64) {
                    /* Elf64_Mips_Rela: uint32 r_sym; uint8 r_ssym, r_type3, r_type2, r_type */
                    r.sym_idx = pir_buf_read_u32(re + 8u, be);
                    r.type    = re[15];
                } else {
                    uint64_t info = pir_buf_read_u64(re + 8u, be);
                    r.sym_idx = (uint32_t)(info >> 32u);
                    r.type    = (uint32_t)(info & 0xFFFFFFFFu);
                }
                if (is_rela) r.addend = (int64_t)pir_buf_read_u64(re + 16u, be);
            } else {
                r.offset = (uint64_t)pir_buf_read_u32(re + 0u, be);
                uint32_t info = pir_buf_read_u32(re + 4u, be);
                r.sym_idx = info >> 8u;
                r.type    = info & 0xFFu;
                if (is_rela) r.addend = (int64_t)(int32_t)pir_buf_read_u32(re + 8u, be);
            }
            pir_ld_insec_add_reloc(ts, &r);
        }
    }

    free(rsh);
    return true;
}

/* =========================================================================
 * GOT Synthesis & Relocation Analysis
 * ========================================================================= */

typedef struct {
    uint32_t obj_idx;
    uint32_t sym_idx;   /* Local symbol if global_idx == UINT32_MAX */
    uint32_t global_idx;
    bool     is_tprel;
    uint32_t slot_idx;
} ElfGotEntry;

typedef struct {
    ElfGotEntry *items;
    uint32_t     len;
    uint32_t     cap;
    int32_t      out_sec;
    uint64_t     out_off;
    uint64_t     vaddr;
} ElfGotTable;

static int reloc_needs_got(uint16_t machine, uint32_t rtype) {
    /* Returns: 0 = no GOT, 1 = normal address GOT, 2 = TLS TPOFF/TPREL GOT */
    switch (machine) {
        case ELF_EM_X86_64:
            if (rtype == R_X86_64_GOTPCREL || rtype == R_X86_64_GOTPCRELX ||
                rtype == R_X86_64_REX_GOTPCRELX) return 1;
            if (rtype == R_X86_64_GOTTPOFF) return 2;
            return 0;
        case ELF_EM_AARCH64:
            if (rtype == R_AARCH64_ADR_GOT_PAGE || rtype == R_AARCH64_LD64_GOT_LO12_NC) return 1;
            if (rtype == R_AARCH64_TLSIE_ADR_GOTTPREL_PAGE21 ||
                rtype == R_AARCH64_TLSIE_LD64_GOTTPREL_LO12_NC) return 2;
            return 0;
        case ELF_EM_RISCV:
            if (rtype == 20u) return 1; /* R_RISCV_GOT_HI20 */
            return 0;
        case ELF_EM_LOONGARCH:
            if (rtype == 75u || rtype == 76u) return 1; /* R_LARCH_GOT_PC_HI20/LO12 */
            return 0;
        case ELF_EM_386:
            if (rtype == 3u || rtype == 43u) return 1; /* R_386_GOT32 / GOT32X */
            return 0;
        default:
            return 0;
    }
}

static uint32_t got_get_or_add(ElfGotTable *gt, uint32_t obj_idx, uint32_t sym_idx,
                               uint32_t global_idx, bool is_tprel) {
    for (uint32_t i = 0u; i < gt->len; ++i) {
        const ElfGotEntry *e = &gt->items[i];
        if (e->is_tprel != is_tprel) continue;
        if (global_idx != UINT32_MAX) {
            if (e->global_idx == global_idx) return i;
        } else {
            if (e->global_idx == UINT32_MAX && e->obj_idx == obj_idx && e->sym_idx == sym_idx) {
                return i;
            }
        }
    }
    if (gt->len == gt->cap) {
        uint32_t nc = gt->cap ? gt->cap * 2u : 32u;
        gt->items = (ElfGotEntry *)realloc(gt->items, (size_t)nc * sizeof(ElfGotEntry));
        if (!gt->items) abort();
        gt->cap = nc;
    }
    uint32_t idx = gt->len++;
    gt->items[idx].obj_idx    = obj_idx;
    gt->items[idx].sym_idx    = sym_idx;
    gt->items[idx].global_idx = global_idx;
    gt->items[idx].is_tprel   = is_tprel;
    gt->items[idx].slot_idx   = idx;
    return idx;
}

static void collect_got_entries(PirLdCtx *ctx, ElfGotTable *gt) {
    memset(gt, 0, sizeof(*gt));
    gt->out_sec = -1;
    for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
        const PirLdObj *o = &ctx->objs[oi];
        for (uint32_t si = 0u; si < o->sec_len; ++si) {
            const PirLdInSec *s = &o->secs[si];
            if ((s->flags & LD_SEC_ALLOC) == 0u || (s->flags & LD_SEC_DISCARD)) continue;
            for (uint32_t ri = 0u; ri < s->reloc_len; ++ri) {
                const PirLdReloc *r = &s->relocs[ri];
                int gk = reloc_needs_got(ctx->elf_machine, r->type);
                if (gk == 0 || r->sym_idx >= o->sym_len) continue;
                const PirLdInSym *sy = &o->syms[r->sym_idx];
                (void)got_get_or_add(gt, oi, r->sym_idx, sy->global_idx, gk == 2);
            }
        }
    }
}

/* =========================================================================
 * Default Built-in Section Layout (when no -T linker script is specified)
 * ========================================================================= */

typedef enum {
    ELF_TP_BASE = 0,       /* TP = base (RISC-V, LoongArch, default) */
    ELF_TP_MINUS_ALIGN16,  /* TP = base - max(align, 16) (AArch64) */
    ELF_TP_MINUS_8,        /* TP = base - 8 (ARM32) */
    ELF_TP_PLUS_7000,      /* TP = base + 0x7000 (PPC, PPC64, MIPS) */
    ELF_TP_PLUS_SIZE,      /* TP = base + tsize (x86-64, i386, SPARC, SPARC64, m68k) */
    ELF_TP_ZERO,           /* TP = 0 (s390x bare-metal) */
} ElfTpModel;

typedef struct {
    uint16_t   e_machine;
    uint64_t   base_addr;  /* UINT64_MAX => 0x400000 (64-bit) / 0x10000 (32-bit) */
    uint64_t   sec_align;  /* Default inter-section alignment */
    ElfTpModel tp_model;
} ElfMachineLayout;

static const ElfMachineLayout ELF_MACHINE_LAYOUTS[] = {
    { ELF_EM_S390,      UINT64_C(0x00020000), 4096u, ELF_TP_ZERO },
    { ELF_EM_SPARC,     UINT64_C(0x40000000),   16u, ELF_TP_PLUS_SIZE },
    { ELF_EM_SPARCV9,   UINT64_MAX,             16u, ELF_TP_PLUS_SIZE },
    { ELF_EM_XTENSA,    UINT64_C(0x40000000),   16u, ELF_TP_BASE },
    { ELF_EM_MSP430,    UINT64_C(0x0200),        2u, ELF_TP_BASE },
    { ELF_EM_DSPIC,     UINT64_C(0x0400),        4u, ELF_TP_BASE },
    { ELF_EM_MOS,       UINT64_C(0x0400),        2u, ELF_TP_BASE },
    { ELF_EM_386,       UINT64_C(0x00010000),   16u, ELF_TP_PLUS_SIZE },
    { ELF_EM_AVR,       UINT64_C(0x0000),        2u, ELF_TP_BASE },
    { ELF_EM_8051,      UINT64_C(0x0000),        2u, ELF_TP_BASE },
    { ELF_EM_MCHP_PIC,  UINT64_C(0x0000),        2u, ELF_TP_BASE },
    { ELF_EM_Z80,       UINT64_C(0x0000),        2u, ELF_TP_BASE },
    { ELF_EM_STM8,      UINT64_C(0x8000),        2u, ELF_TP_BASE },
    { ELF_EM_AARCH64,   UINT64_MAX,             16u, ELF_TP_MINUS_ALIGN16 },
    { ELF_EM_ARM,       UINT64_MAX,             16u, ELF_TP_MINUS_8 },
    { ELF_EM_PPC,       UINT64_MAX,             16u, ELF_TP_PLUS_7000 },
    { ELF_EM_PPC64,     UINT64_MAX,             16u, ELF_TP_PLUS_7000 },
    { ELF_EM_MIPS,      UINT64_MAX,             16u, ELF_TP_PLUS_7000 },
    { ELF_EM_X86_64,    UINT64_MAX,             16u, ELF_TP_PLUS_SIZE },
    { ELF_EM_68K,       UINT64_MAX,             16u, ELF_TP_PLUS_SIZE },
    { ELF_EM_RISCV,     UINT64_MAX,             16u, ELF_TP_BASE },
    { ELF_EM_LOONGARCH, UINT64_MAX,             16u, ELF_TP_BASE },
};

static ElfMachineLayout elf_machine_layout(const PirLdCtx *ctx) {
    ElfMachineLayout ly = {
        ctx->elf_machine,
        ctx->is_64 ? UINT64_C(0x00400000) : UINT64_C(0x00010000),
        16u,
        ELF_TP_BASE
    };
    for (size_t i = 0u; i < sizeof(ELF_MACHINE_LAYOUTS) / sizeof(ELF_MACHINE_LAYOUTS[0]); ++i) {
        if (ELF_MACHINE_LAYOUTS[i].e_machine == ctx->elf_machine) {
            ly = ELF_MACHINE_LAYOUTS[i];
            if (ly.base_addr == UINT64_MAX) {
                ly.base_addr = ctx->is_64 ? UINT64_C(0x00400000) : UINT64_C(0x00010000);
            }
            break;
        }
    }
    if (ctx->elf_machine == ELF_EM_386 && (ctx->elf_flags & EF_I8086_REAL) != 0u) {
        ly.base_addr = UINT64_C(0x0100);
        ly.sec_align = 2u;
    }
    return ly;
}

static uint64_t elf_default_base_addr(const PirLdCtx *ctx) {
    if (ctx->has_base_addr) return ctx->base_addr;
    return elf_machine_layout(ctx).base_addr;
}

static bool elf_should_map_phdrs(const PirLdCtx *ctx) {
    if (!ctx || ctx->script || ctx->has_base_addr || ctx->oformat == LD_OFORMAT_BINARY) return false;
    uint64_t base_va = elf_default_base_addr(ctx);
    if (base_va < UINT64_C(0x10000)) return false;
    if (ctx->elf_machine == ELF_EM_S390 || ctx->elf_machine == ELF_EM_SPARC ||
        ctx->elf_machine == ELF_EM_XTENSA) {
        return false;
    }
    return true;
}

static bool is_startup_text(const char *name) {
    return strcmp(name, ".vectors") == 0 ||
           strcmp(name, ".multiboot") == 0 ||
           strcmp(name, ".text.vectors") == 0 ||
           strcmp(name, ".text.boot") == 0 ||
           strncmp(name, ".text.startup", 13u) == 0;
}

static void elf_default_layout(PirLdCtx *ctx, ElfGotTable *got) {
    uint32_t o_init_fn = pir_ld_add_out_sec(ctx, ".init",          NULL, LD_SEC_ALLOC | LD_SEC_EXEC);
    uint32_t o_text    = pir_ld_add_out_sec(ctx, ".text",          NULL, LD_SEC_ALLOC | LD_SEC_EXEC);
    uint32_t o_fini_fn = pir_ld_add_out_sec(ctx, ".fini",          NULL, LD_SEC_ALLOC | LD_SEC_EXEC);
    uint32_t o_rodata  = pir_ld_add_out_sec(ctx, ".rodata",        NULL, LD_SEC_ALLOC);
    uint32_t o_preinit = pir_ld_add_out_sec(ctx, ".preinit_array", NULL, LD_SEC_ALLOC | LD_SEC_WRITE);
    uint32_t o_init    = pir_ld_add_out_sec(ctx, ".init_array",    NULL, LD_SEC_ALLOC | LD_SEC_WRITE);
    uint32_t o_fini    = pir_ld_add_out_sec(ctx, ".fini_array",    NULL, LD_SEC_ALLOC | LD_SEC_WRITE);
    uint32_t o_data    = pir_ld_add_out_sec(ctx, ".data",          NULL, LD_SEC_ALLOC | LD_SEC_WRITE);
    int32_t  o_got     = -1;
    if (got && got->len > 0u) {
        uint64_t ptr_sz = ctx->is_64 ? 8u : 4u;
        o_got = (int32_t)pir_ld_add_out_sec(ctx, ".got", NULL, LD_SEC_ALLOC | LD_SEC_WRITE);
        got->out_sec = o_got;
        got->out_off = pir_ld_osec_append(&ctx->out_secs[o_got], NULL,
                                          (uint64_t)got->len * ptr_sz, ptr_sz, false);
    }
    uint32_t o_tdata  = pir_ld_add_out_sec(ctx, ".tdata",  NULL, LD_SEC_ALLOC | LD_SEC_WRITE | LD_SEC_TLS);
    uint32_t o_tbss   = pir_ld_add_out_sec(ctx, ".tbss",   NULL, LD_SEC_ALLOC | LD_SEC_WRITE | LD_SEC_TLS | LD_SEC_NOBITS);
    uint32_t o_bss    = pir_ld_add_out_sec(ctx, ".bss",    NULL, LD_SEC_ALLOC | LD_SEC_WRITE | LD_SEC_NOBITS);

    uint64_t min_align = (ctx->elf_machine == ELF_EM_S390) ? 2u : 1u;

    /* Pass 0: startup sections first; Pass 1: all other allocatable sections */
    for (int pass = 0; pass < 2; ++pass) {
        for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
            PirLdObj *o = &ctx->objs[oi];
            for (uint32_t si = 0u; si < o->sec_len; ++si) {
                PirLdInSec *s = &o->secs[si];
                if ((s->flags & LD_SEC_ALLOC) == 0u || (s->flags & LD_SEC_DISCARD)) continue;
                bool startup = is_startup_text(s->name);
                if ((pass == 0) != startup) continue;

                uint32_t dst;
                if (s->flags & LD_SEC_TLS) {
                    dst = (s->flags & LD_SEC_NOBITS) ? o_tbss : o_tdata;
                } else if (s->flags & LD_SEC_NOBITS) {
                    dst = o_bss;
                } else if (s->flags & LD_SEC_EXEC) {
                    if (strcmp(s->name, ".init") == 0) dst = o_init_fn;
                    else if (strcmp(s->name, ".fini") == 0) dst = o_fini_fn;
                    else dst = o_text;
                } else if (strncmp(s->name, ".preinit_array", 14u) == 0) {
                    dst = o_preinit;
                } else if (strncmp(s->name, ".init_array", 11u) == 0) {
                    dst = o_init;
                } else if (strncmp(s->name, ".fini_array", 11u) == 0) {
                    dst = o_fini;
                } else if (s->flags & LD_SEC_WRITE) {
                    dst = o_data;
                } else {
                    dst = o_rodata;
                }
                uint64_t al = s->align > min_align ? s->align : min_align;
                PirLdOutSec *os = &ctx->out_secs[dst];
                uint64_t off = pir_ld_osec_append(os, (os->is_noload) ? NULL : s->data,
                                                  s->size, al, os->is_noload);
                s->out_sec = (int32_t)dst;
                s->out_off = off;
            }
        }
    }

    /* Place COMMON symbols in .bss */
    for (uint32_t i = 0u; i < ctx->global_len; ++i) {
        PirLdGlobal *g = &ctx->globals[i];
        if (g->state != LD_G_COMMON) continue;
        uint64_t al = g->common_align > min_align ? g->common_align : min_align;
        uint64_t off = pir_ld_osec_append(&ctx->out_secs[o_bss], NULL, g->common_size, al, true);
        g->out_sec = (int32_t)o_bss;
        g->out_off = off;
    }

    /* Assign VMAs & LMAs */
    ElfMachineLayout mly = elf_machine_layout(ctx);
    uint64_t base_va   = ctx->has_base_addr ? ctx->base_addr : mly.base_addr;
    uint64_t sec_align = mly.sec_align;
    uint64_t cur_va = elf_should_map_phdrs(ctx) ? (base_va + UINT64_C(0x1000)) : base_va;
    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        PirLdOutSec *os = &ctx->out_secs[i];
        uint64_t al = os->align > sec_align ? os->align : sec_align;
        if (i > 0u) cur_va = pir_align_up_u64(cur_va, al);
        os->vaddr     = cur_va;
        os->lma       = cur_va;
        os->has_vaddr = true;
        os->has_lma   = true;
        cur_va += os->len;
    }
    if (got && o_got >= 0) {
        got->vaddr = ctx->out_secs[o_got].vaddr + got->out_off;
    }

    /* Update input section VMAs */
    for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
        PirLdObj *o = &ctx->objs[oi];
        for (uint32_t si = 0u; si < o->sec_len; ++si) {
            PirLdInSec *s = &o->secs[si];
            if (s->out_sec >= 0) {
                s->vaddr = ctx->out_secs[s->out_sec].vaddr + s->out_off;
                s->lma   = ctx->out_secs[s->out_sec].lma   + s->out_off;
            }
        }
    }

    /* Provide standard & bare-metal linker symbols */
    uint64_t bss_start = ctx->out_secs[o_bss].vaddr;
    uint64_t bss_end   = pir_align_up_u64(bss_start + ctx->out_secs[o_bss].len, 16u);
    pir_ld_define_linker_sym(ctx, "__preinit_array_start", ctx->out_secs[o_preinit].vaddr, true);
    pir_ld_define_linker_sym(ctx, "__preinit_array_end",   ctx->out_secs[o_preinit].vaddr + ctx->out_secs[o_preinit].len, true);
    pir_ld_define_linker_sym(ctx, "__init_array_start",    ctx->out_secs[o_init].vaddr, true);
    pir_ld_define_linker_sym(ctx, "__init_array_end",      ctx->out_secs[o_init].vaddr + ctx->out_secs[o_init].len, true);
    pir_ld_define_linker_sym(ctx, "__fini_array_start",    ctx->out_secs[o_fini].vaddr, true);
    pir_ld_define_linker_sym(ctx, "__fini_array_end",      ctx->out_secs[o_fini].vaddr + ctx->out_secs[o_fini].len, true);
    pir_ld_define_linker_sym(ctx, "__tdata_start", ctx->out_secs[o_tdata].vaddr, true);
    pir_ld_define_linker_sym(ctx, "__tdata_end",   ctx->out_secs[o_tdata].vaddr + ctx->out_secs[o_tdata].len, true);
    pir_ld_define_linker_sym(ctx, "__tbss_start",  ctx->out_secs[o_tbss].vaddr, true);
    pir_ld_define_linker_sym(ctx, "__tbss_end",    ctx->out_secs[o_tbss].vaddr + ctx->out_secs[o_tbss].len, true);
    pir_ld_define_linker_sym(ctx, "__bss_start",   bss_start, true);
    pir_ld_define_linker_sym(ctx, "__bss_end",     bss_end, true);
    pir_ld_define_linker_sym(ctx, "_edata",        ctx->out_secs[o_data].vaddr + ctx->out_secs[o_data].len, true);
    pir_ld_define_linker_sym(ctx, "_end",          bss_end, true);
    pir_ld_define_linker_sym(ctx, "__heap_start",  pir_align_up_u64(bss_end, 4096u), true);

    if (ctx->elf_machine == ELF_EM_S390) {
        pir_ld_define_linker_sym(ctx, "__heap_end",  UINT64_C(0x03800000), true);
        pir_ld_define_linker_sym(ctx, "__stack_top", UINT64_C(0x03FF0000), true);
    } else if (ctx->elf_machine == ELF_EM_SPARC) {
        pir_ld_define_linker_sym(ctx, "__heap_end",  UINT64_C(0x43000000), true);
        pir_ld_define_linker_sym(ctx, "_stack_top",  UINT64_C(0x43FF0000), true);
    }
}

static bool osec_append_collides(const PirLdCtx *ctx, int32_t ti, uint64_t add_len, uint64_t align) {
    const PirLdOutSec *os = &ctx->out_secs[ti];
    uint64_t al = align ? align : 1u;
    uint64_t new_v_end = pir_align_up_u64(os->vaddr + os->len, al) + add_len;
    uint64_t new_l_end = pir_align_up_u64(os->lma   + os->len, al) + add_len;
    for (uint32_t k = 0u; k < ctx->out_sec_len; ++k) {
        if ((int32_t)k == ti) continue;
        const PirLdOutSec *ok = &ctx->out_secs[k];
        if (!ok->has_vaddr) continue;
        if (ok->vaddr >= os->vaddr && ok->vaddr < new_v_end) {
            if (ok->len > 0u || (int32_t)k > ti) return true;
        }
        if (!os->is_noload && !ok->is_noload && ok->has_lma &&
            ok->lma >= os->lma && ok->lma < new_l_end) {
            if (ok->len > 0u || (int32_t)k > ti) return true;
        }
    }
    return false;
}

static uint32_t elf_append_new_out_sec(PirLdCtx *ctx, const char *name, uint32_t flags, uint64_t align) {
    uint64_t max_va = 0u, max_lma = 0u;
    uint32_t load_phdr = 0u;
    bool has_prev_noload = false;
    for (uint32_t k = 0u; k < ctx->out_sec_len; ++k) {
        const PirLdOutSec *os = &ctx->out_secs[k];
        if (os->is_noload) has_prev_noload = true;
        if (os->has_vaddr && os->vaddr + os->len > max_va) {
            max_va = os->vaddr + os->len;
        }
        if (!os->is_noload && os->has_lma && os->lma + os->len > max_lma) {
            max_lma = os->lma + os->len;
            load_phdr = os->phdr_mask;
        }
    }
    bool flat_mapped = (ctx->out_sec_len > 0u && ctx->out_secs[0].vaddr == ctx->out_secs[0].lma);
    uint64_t base_al = align ? align : 1u;
    uint64_t va_al   = base_al;
    /* If a PROGBITS section follows any NOLOAD section, it starts a new PT_LOAD;
     * page-align VMA (and LMA when flat-mapped) so adjacent PT_LOAD segments never share a 4 KiB page. */
    if (has_prev_noload && (flags & LD_SEC_NOBITS) == 0u && va_al < 0x1000u) {
        va_al = 0x1000u;
    }
    uint64_t new_va = pir_align_up_u64(max_va, va_al);
    uint64_t new_lma;
    if ((flags & LD_SEC_NOBITS) == 0u && flat_mapped && max_lma <= new_va) {
        new_lma = new_va;
    } else {
        new_lma = pir_align_up_u64(max_lma, base_al);
    }
    uint32_t idx = pir_ld_add_out_sec(ctx, name, NULL, flags);
    PirLdOutSec *nos = &ctx->out_secs[idx];
    nos->vaddr     = new_va;
    nos->lma       = new_lma;
    nos->has_vaddr = true;
    nos->has_lma   = true;
    nos->phdr_mask = load_phdr;
    return idx;
}

/* Place any remaining unmatched allocatable sections or GOT after script/default layout */
static void place_unmatched_and_got(PirLdCtx *ctx, ElfGotTable *gt) {
    /* Place any remaining allocatable input sections not matched by script.
     * Pass 0 places non-TBSS sections (including .tdata) before Pass 1 (.tbss)
     * so .tdata precedes .tbss contiguously for PT_TLS / elf_tls_layout. */
    for (int pass = 0; pass < 2; ++pass) {
        for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
            PirLdObj *o = &ctx->objs[oi];
            for (uint32_t si = 0u; si < o->sec_len; ++si) {
                PirLdInSec *s = &o->secs[si];
                if (s->out_sec >= 0 || (s->flags & LD_SEC_DISCARD)) continue;
                if ((s->flags & LD_SEC_ALLOC) == 0u || s->size == 0u) continue;
                bool is_tbss = (s->flags & LD_SEC_TLS) != 0u && (s->flags & LD_SEC_NOBITS) != 0u;
                if ((pass == 0) == is_tbss) continue;

                const char *target_name;
                if (s->flags & LD_SEC_TLS) {
                    target_name = (s->flags & LD_SEC_NOBITS) ? ".tbss" : ".tdata";
                } else {
                    target_name = (s->flags & LD_SEC_NOBITS) ? ".bss"
                                : (s->flags & LD_SEC_EXEC)   ? ".text"
                                : (s->flags & LD_SEC_WRITE)  ? ".data"
                                                             : ".rodata";
                }
                int32_t ti = pir_ld_find_out_sec(ctx, target_name);
                if (ti >= 0 && osec_append_collides(ctx, ti, s->size, s->align)) {
                    ti = -1;
                }
                if (ti < 0) {
                    if (s->flags & LD_SEC_TLS) {
                        uint32_t tflags = LD_SEC_ALLOC | LD_SEC_WRITE | LD_SEC_TLS |
                                          ((s->flags & LD_SEC_NOBITS) ? LD_SEC_NOBITS : 0u);
                        ti = (int32_t)elf_append_new_out_sec(ctx, target_name, tflags, s->align);
                    } else {
                        /* Reuse existing orphan section with the same name if safe, else append new one */
                        int32_t ex = pir_ld_find_out_sec(ctx, s->name);
                        if (ex >= 0 && !osec_append_collides(ctx, ex, s->size, s->align)) {
                            ti = ex;
                        } else {
                            ti = (int32_t)elf_append_new_out_sec(ctx, s->name, s->flags, s->align);
                        }
                    }
                }
                PirLdOutSec *os = &ctx->out_secs[ti];
                uint64_t off = pir_ld_osec_append(os, os->is_noload ? NULL : s->data,
                                                  s->size, s->align, os->is_noload);
                os->flags |= (s->flags & (LD_SEC_WRITE | LD_SEC_EXEC | LD_SEC_TLS));
                s->out_sec = ti;
                s->out_off = off;
                s->vaddr   = os->vaddr + off;
                s->lma     = os->lma   + off;
            }
        }
    }

    /* Synthesize GOT if needed and not already placed by default layout */
    if (gt->len > 0u && gt->out_sec < 0) {
        uint64_t ptr_sz = ctx->is_64 ? 8u : 4u;
        uint64_t got_bytes = (uint64_t)gt->len * ptr_sz;
        int32_t di = pir_ld_find_out_sec(ctx, ".data");
        if (di < 0) di = pir_ld_find_out_sec(ctx, ".rodata");
        if (di < 0 && ctx->out_sec_len > 0u) di = 0;
        if (di >= 0 && !ctx->out_secs[di].is_noload &&
            !osec_append_collides(ctx, di, got_bytes, ptr_sz)) {
            PirLdOutSec *dos = &ctx->out_secs[di];
            gt->out_sec = di;
            gt->out_off = pir_ld_osec_append(dos, NULL, got_bytes, ptr_sz, false);
            gt->vaddr   = dos->vaddr + gt->out_off;
        } else {
            uint32_t gi = elf_append_new_out_sec(ctx, ".got", LD_SEC_ALLOC | LD_SEC_WRITE, ptr_sz);
            PirLdOutSec *gos = &ctx->out_secs[gi];
            gt->out_sec = (int32_t)gi;
            gt->out_off = pir_ld_osec_append(gos, NULL, got_bytes, ptr_sz, false);
            gt->vaddr   = gos->vaddr + gt->out_off;
        }
    }
}

/* =========================================================================
 * Symbol Address Resolution & Relocation Application
 * ========================================================================= */

static uint64_t elf_resolve_in_sym(PirLdCtx *ctx, const PirLdObj *obj, uint32_t sym_idx,
                                   uint8_t *out_elf_other, bool *out_ok) {
    if (out_elf_other) *out_elf_other = 0u;
    if (sym_idx >= obj->sym_len) {
        pir_ld_error(ctx, "'%s': relocation references invalid symbol index %u", obj->path, sym_idx);
        *out_ok = false;
        return 0u;
    }
    const PirLdInSym *sy = &obj->syms[sym_idx];
    if (sy->kind == LD_SYM_ABS) return sy->value;
    if (sy->bind == LD_BIND_LOCAL || sy->kind == LD_SYM_SECTION) {
        if (sy->sec_idx < obj->sec_len) {
            const PirLdInSec *s = &obj->secs[sy->sec_idx];
            if (out_elf_other) *out_elf_other = sy->elf_other;
            if (s->out_sec >= 0) return s->vaddr + sy->value;
        }
        return sy->value;
    }
    if (sy->global_idx < ctx->global_len) {
        const PirLdGlobal *g = &ctx->globals[sy->global_idx];
        if (out_elf_other) *out_elf_other = g->elf_other;
        if (g->state == LD_G_DEFINED || g->state == LD_G_COMMON ||
            g->state == LD_G_ABS || g->state == LD_G_LINKER) {
            return g->value;
        }
        if (sy->bind == LD_BIND_WEAK || ctx->allow_undef) {
            return 0u;
        }
    }
    if (sy->bind == LD_BIND_WEAK || ctx->allow_undef) return 0u;
    pir_ld_error(ctx, "undefined symbol '%s' referenced from '%s'", sy->name, obj->path);
    *out_ok = false;
    return 0u;
}

static uint64_t ppc64_local_entry_offset(uint8_t st_other) {
    static const uint64_t TAB[8] = { 0u, 0u, 4u, 8u, 16u, 32u, 64u, 0u };
    return TAB[(st_other >> 5u) & 7u];
}

typedef struct {
    bool     has_tls;
    uint64_t vaddr;
    uint64_t paddr;
    uint64_t filesz;
    uint64_t memsz;
    uint64_t align;
    int32_t  first_sec;
    int32_t  last_sec;
} ElfTlsLayout;

static ElfTlsLayout elf_tls_layout(const PirLdCtx *ctx) {
    ElfTlsLayout tl;
    memset(&tl, 0, sizeof(tl));
    tl.first_sec = -1;
    tl.last_sec  = -1;

    int32_t td = pir_ld_find_out_sec(ctx, ".tdata");
    int32_t tb = pir_ld_find_out_sec(ctx, ".tbss");
    bool has_td = (td >= 0 && ctx->out_secs[td].len > 0u);
    bool has_tb = (tb >= 0 && ctx->out_secs[tb].len > 0u);
    if (!has_td && !has_tb) return tl;

    tl.has_tls   = true;
    tl.first_sec = has_td ? td : tb;
    tl.last_sec  = has_tb ? tb : td;
    tl.vaddr     = ctx->out_secs[tl.first_sec].vaddr;
    tl.paddr     = ctx->out_secs[tl.first_sec].lma;
    tl.filesz    = has_td ? ctx->out_secs[td].len : 0u;
    uint64_t end = has_tb ? (ctx->out_secs[tb].vaddr + ctx->out_secs[tb].len)
                          : (ctx->out_secs[td].vaddr + ctx->out_secs[td].len);
    tl.memsz     = (end > tl.vaddr) ? (end - tl.vaddr) : tl.filesz;

    uint64_t align = 1u;
    if (has_td && ctx->out_secs[td].align > align) align = ctx->out_secs[td].align;
    if (has_tb && ctx->out_secs[tb].align > align) align = ctx->out_secs[tb].align;
    tl.align = align;
    return tl;
}

static bool elf_compute_tls(const PirLdCtx *ctx, uint64_t *out_base,
                            uint64_t *out_size, uint64_t *out_tp) {
    ElfTlsLayout tl = elf_tls_layout(ctx);
    if (!tl.has_tls) {
        *out_base = 0u;
        *out_size = 0u;
        *out_tp   = 0u;
        return false;
    }
    uint64_t base  = tl.vaddr;
    uint64_t align = tl.align;
    uint64_t tsize = pir_align_up_u64(tl.memsz, align);

    *out_base = base;
    *out_size = tsize;

    switch (elf_machine_layout(ctx).tp_model) {
        case ELF_TP_BASE:          *out_tp = base; break;
        case ELF_TP_MINUS_ALIGN16: *out_tp = base - (align > 16u ? align : 16u); break;
        case ELF_TP_MINUS_8:       *out_tp = base - 8u; break;
        case ELF_TP_PLUS_7000:     *out_tp = base + 0x7000u; break;
        case ELF_TP_PLUS_SIZE:     *out_tp = base + tsize; break;
        case ELF_TP_ZERO:          *out_tp = 0u; break;
    }
    return true;
}

/* =========================================================================
 * ELF Executable / Raw Binary Output Emission
 * ========================================================================= */

static bool elf_emit_raw_binary(PirLdCtx *ctx) {
    uint64_t min_lma = UINT64_MAX;
    uint64_t max_lma = 0u;
    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        const PirLdOutSec *os = &ctx->out_secs[i];
        if (os->is_noload || os->len == 0u) continue;
        if (os->lma < min_lma) min_lma = os->lma;
        if (os->lma + os->len > max_lma) max_lma = os->lma + os->len;
    }
    if (min_lma == UINT64_MAX || max_lma <= min_lma) {
        return pir_obj_write_file(ctx->output_path, NULL, 0u);
    }
    size_t sz = (size_t)(max_lma - min_lma);
    uint8_t *img = (uint8_t *)calloc(1u, sz);
    if (!img) abort();
    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        const PirLdOutSec *os = &ctx->out_secs[i];
        if (os->is_noload || os->len == 0u || !os->buf) continue;
        memcpy(img + (size_t)(os->lma - min_lma), os->buf, (size_t)os->len);
    }
    bool ok = pir_obj_write_file(ctx->output_path, img, sz);
    free(img);
    if (!ok) pir_ld_error(ctx, "cannot write binary output '%s'", ctx->output_path);
    return ok;
}

typedef struct {
    uint32_t type;
    uint32_t flags;
    uint64_t offset;
    uint64_t vaddr;
    uint64_t paddr;
    uint64_t filesz;
    uint64_t memsz;
    uint64_t align;
    int32_t  first_sec;
    int32_t  last_sec;
    uint32_t script_bit;
} ElfPhdrRec;

static bool elf_emit_executable(PirLdCtx *ctx, uint64_t entry_va) {
    bool is_64 = ctx->is_64;
    bool be    = ctx->is_be;
    uint64_t ehdr_sz = is_64 ? 64u : 52u;
    uint64_t phdr_sz = is_64 ? 56u : 32u;

    /* Build Program Headers */
    ElfPhdrRec phdrs[64];
    memset(phdrs, 0, sizeof(phdrs));
    uint32_t nphdrs = 0u;

    if (ctx->script && pir_ld_script_has_phdrs(ctx->script)) {
        uint32_t sp_cnt = pir_ld_script_phdr_count(ctx->script);
        for (uint32_t pi = 0u; pi < sp_cnt && nphdrs < 64u; ++pi) {
            uint32_t ptype = 0u, pflags = 0u;
            (void)pir_ld_script_get_phdr(ctx->script, pi, &ptype, &pflags);
            uint32_t bit = (pi < 32u) ? (1u << pi) : 0u;
            if (bit == 0u) continue;
            uint64_t vmin = UINT64_MAX, pmin = UINT64_MAX;
            uint64_t vmax = 0u, fmax = 0u, max_al = 1u;
            int32_t first = -1, last = -1;
            for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
                const PirLdOutSec *os = &ctx->out_secs[i];
                if ((os->phdr_mask & bit) == 0u) continue;
                if (first < 0) first = (int32_t)i;
                last = (int32_t)i;
                if (os->vaddr < vmin) vmin = os->vaddr;
                if (os->lma   < pmin) pmin = os->lma;
                if (os->vaddr + os->len > vmax) vmax = os->vaddr + os->len;
                if (!os->is_noload && os->vaddr + os->len > fmax) fmax = os->vaddr + os->len;
                if (os->align > max_al) max_al = os->align;
            }
            if (first < 0) continue;
            ElfPhdrRec *ph = &phdrs[nphdrs++];
            ph->type       = ptype;
            ph->flags      = pflags;
            ph->vaddr      = vmin;
            ph->paddr      = pmin;
            ph->filesz     = (fmax > vmin) ? (fmax - vmin) : 0u;
            ph->memsz      = (vmax > vmin) ? (vmax - vmin) : 0u;
            ph->align      = (ptype == ELF_PT_TLS) ? max_al : 0x1000u;
            ph->first_sec  = first;
            ph->last_sec   = last;
            ph->script_bit = bit;
        }
    } else {
        int32_t phdr_rec_idx = -1;
        int32_t hdr_load_idx = -1;
        if (elf_should_map_phdrs(ctx)) {
            uint64_t base_va = elf_default_base_addr(ctx);
            phdr_rec_idx = (int32_t)nphdrs;
            ElfPhdrRec *pph = &phdrs[nphdrs++];
            pph->type      = ELF_PT_PHDR;
            pph->flags     = ELF_PF_R;
            pph->offset    = ehdr_sz;
            pph->vaddr     = base_va + ehdr_sz;
            pph->paddr     = base_va + ehdr_sz;
            pph->align     = is_64 ? 8u : 4u;
            pph->first_sec = -1;
            pph->last_sec  = -1;

            hdr_load_idx = (int32_t)nphdrs;
            ElfPhdrRec *hl = &phdrs[nphdrs++];
            hl->type       = ELF_PT_LOAD;
            hl->flags      = ELF_PF_R;
            hl->offset     = 0u;
            hl->vaddr      = base_va;
            hl->paddr      = base_va;
            hl->align      = 0x1000u;
            hl->first_sec  = -1;
            hl->last_sec   = -1;
        }
        /* Group contiguous output sections with matching (VMA - LMA) delta into PT_LOAD segments */
        uint32_t i = 0u;
        while (i < ctx->out_sec_len && nphdrs < 61u) {
            const PirLdOutSec *os0 = &ctx->out_secs[i];
            if (os0->len == 0u) { i++; continue; }
            int64_t delta = (int64_t)(os0->vaddr - os0->lma);
            uint32_t j = i;
            uint64_t vmin = os0->vaddr;
            uint64_t pmin = os0->lma;
            uint64_t vmax = os0->vaddr + os0->len;
            uint64_t fmax = os0->is_noload ? vmin : vmax;
            uint32_t flags = ELF_PF_R | ELF_PF_W | ELF_PF_X;
            bool seen_noload = os0->is_noload;

            while (j + 1u < ctx->out_sec_len) {
                const PirLdOutSec *nxt = &ctx->out_secs[j + 1u];
                if (nxt->len == 0u) { j++; continue; }
                int64_t ndelta = (int64_t)(nxt->vaddr - nxt->lma);
                /* Start new PT_LOAD if LMA-VMA delta changes, or non-noload follows noload,
                 * or huge address gap (> 1 MiB) */
                if (ndelta != delta) break;
                if (seen_noload && !nxt->is_noload) break;
                if (nxt->vaddr < vmax || (nxt->vaddr - vmax) > 0x100000u) break;
                j++;
                if (nxt->is_noload) seen_noload = true;
                if (nxt->vaddr + nxt->len > vmax) vmax = nxt->vaddr + nxt->len;
                if (!nxt->is_noload && nxt->vaddr + nxt->len > fmax) fmax = nxt->vaddr + nxt->len;
            }
            ElfPhdrRec *ph = &phdrs[nphdrs++];
            ph->type      = ELF_PT_LOAD;
            ph->flags     = flags;
            ph->vaddr     = vmin;
            ph->paddr     = pmin;
            ph->filesz    = (fmax > vmin) ? (fmax - vmin) : 0u;
            ph->memsz     = (vmax > vmin) ? (vmax - vmin) : 0u;
            ph->align     = 0x1000u;
            ph->first_sec = (int32_t)i;
            ph->last_sec  = (int32_t)j;
            i = j + 1u;
        }
        /* Add PT_TLS using unified elf_tls_layout() */
        ElfTlsLayout tl = elf_tls_layout(ctx);
        if (tl.has_tls && nphdrs < 63u) {
            ElfPhdrRec *ph = &phdrs[nphdrs++];
            ph->type      = ELF_PT_TLS;
            ph->flags     = ELF_PF_R;
            ph->vaddr     = tl.vaddr;
            ph->paddr     = tl.paddr;
            ph->filesz    = tl.filesz;
            ph->memsz     = tl.memsz;
            ph->align     = tl.align;
            ph->first_sec = tl.first_sec;
            ph->last_sec  = tl.last_sec;
        }
        if (phdr_rec_idx >= 0 && nphdrs < 64u) {
            ElfPhdrRec *gs = &phdrs[nphdrs++];
            gs->type       = ELF_PT_GNU_STACK;
            gs->flags      = ELF_PF_R | ELF_PF_W;
            gs->align      = 16u;
            gs->first_sec  = -1;
            gs->last_sec   = -1;
        }
        if (phdr_rec_idx >= 0) {
            uint64_t ph_bytes = (uint64_t)nphdrs * phdr_sz;
            phdrs[phdr_rec_idx].filesz = ph_bytes;
            phdrs[phdr_rec_idx].memsz  = ph_bytes;
            phdrs[hdr_load_idx].filesz = ehdr_sz + ph_bytes;
            phdrs[hdr_load_idx].memsz  = ehdr_sz + ph_bytes;
        }
    }

    /* Layout file offsets for PT_LOAD segments & sections */
    PirByteBuf file = { 0 };
    uint64_t hdr_total = ehdr_sz + (uint64_t)nphdrs * phdr_sz;
    pir_bb_zeros(&file, (size_t)hdr_total);

    for (uint32_t p = 0u; p < nphdrs; ++p) {
        ElfPhdrRec *ph = &phdrs[p];
        if (ph->type != ELF_PT_LOAD || ph->first_sec < 0) continue;
        /* Preserve (file_off % 4096) == (vaddr % 4096) for ELF loaders & QEMU */
        uint64_t cur = pir_align_up_u64((uint64_t)file.len, 0x1000u);
        uint64_t page_rem = ph->vaddr & 0xFFFu;
        uint64_t seg_off = cur + page_rem;
        if (seg_off < (uint64_t)file.len) seg_off += 0x1000u;
        pir_bb_zeros(&file, (size_t)(seg_off - (uint64_t)file.len));
        ph->offset = seg_off;
        pir_bb_zeros(&file, (size_t)ph->filesz);

        for (int32_t si = ph->first_sec; si <= ph->last_sec && si >= 0; ++si) {
            PirLdOutSec *os = &ctx->out_secs[si];
            if (ctx->script && pir_ld_script_has_phdrs(ctx->script)) {
                /* Only copy sections belonging to this PT_LOAD */
                if ((os->phdr_mask & ph->script_bit) == 0u) continue;
            }
            uint64_t rel = os->vaddr - ph->vaddr;
            os->file_off = seg_off + rel;
            if (!os->is_noload && os->len > 0u && os->buf && rel + os->len <= ph->filesz) {
                memcpy(file.data + (size_t)(seg_off + rel), os->buf, (size_t)os->len);
            }
        }
    }

    /* Update PT_TLS file offset from its first section */
    for (uint32_t p = 0u; p < nphdrs; ++p) {
        if (phdrs[p].type == ELF_PT_TLS && phdrs[p].first_sec >= 0) {
            phdrs[p].offset = ctx->out_secs[phdrs[p].first_sec].file_off;
        }
    }

    /* Build minimal section header table (.shstrtab + output sections) for readelf/objdump inspection */
    PirByteBuf shstrtab = { 0 };
    pir_bb_strtab_add(&shstrtab, "");
    uint32_t *sec_name_off = (uint32_t *)calloc(ctx->out_sec_len + 1u, sizeof(uint32_t));
    if (!sec_name_off) abort();
    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        sec_name_off[i] = pir_bb_strtab_add(&shstrtab, ctx->out_secs[i].name);
    }
    uint32_t shstr_name_off = pir_bb_strtab_add(&shstrtab, ".shstrtab");

    uint64_t shstr_off = (uint64_t)file.len;
    pir_bb_append(&file, shstrtab.data, shstrtab.len);
    pir_bb_align(&file, is_64 ? 8u : 4u);
    uint64_t shoff = (uint64_t)file.len;

    uint32_t shstrndx = 1u + ctx->out_sec_len;
    uint32_t total_sh = shstrndx + 1u;
    pir_elf_emit_shdr(&file, is_64, be, 0u, ELF_SHT_NULL, 0u, 0u, 0u, 0u, 0u, 0u, 0u, 0u);
    for (uint32_t i = 0u; i < ctx->out_sec_len; ++i) {
        const PirLdOutSec *os = &ctx->out_secs[i];
        uint32_t sht = os->is_noload ? ELF_SHT_NOBITS : ELF_SHT_PROGBITS;
        uint64_t shf = ELF_SHF_ALLOC;
        if (os->flags & LD_SEC_WRITE) shf |= ELF_SHF_WRITE;
        if (os->flags & LD_SEC_EXEC)  shf |= ELF_SHF_EXECINSTR;
        if (os->flags & LD_SEC_TLS)   shf |= ELF_SHF_TLS;
        pir_elf_emit_shdr(&file, is_64, be, sec_name_off[i], sht, shf,
                          os->vaddr, os->file_off, os->len, 0u, 0u,
                          os->align ? os->align : 1u, 0u);
    }
    pir_elf_emit_shdr(&file, is_64, be, shstr_name_off, ELF_SHT_STRTAB, 0u, 0u,
                      shstr_off, (uint64_t)shstrtab.len, 0u, 0u, 1u, 0u);

    /* Patch ELF Header + Program Headers at offset 0 */
    PirByteBuf hdr = { 0 };
    pir_elf_emit_ehdr(&hdr, is_64, be, ctx->elf_osabi, ELF_ET_EXEC, ctx->elf_machine,
                      entry_va, ehdr_sz, shoff, ctx->elf_flags,
                      (uint16_t)nphdrs, (uint16_t)total_sh, (uint16_t)shstrndx);
    for (uint32_t p = 0u; p < nphdrs; ++p) {
        const ElfPhdrRec *ph = &phdrs[p];
        pir_elf_emit_phdr(&hdr, is_64, be, ph->type, ph->flags, ph->offset,
                          ph->vaddr, ph->paddr, ph->filesz, ph->memsz, ph->align);
    }
    memcpy(file.data, hdr.data, hdr.len);

    bool ok = pir_obj_write_exec_file(ctx->output_path, file.data, file.len);
    if (!ok) pir_ld_error(ctx, "cannot write ELF executable '%s'", ctx->output_path);

    free(hdr.data);
    free(sec_name_off);
    free(shstrtab.data);
    free(file.data);
    return ok;
}

/* =========================================================================
 * ELF Link Entry Point
 * ========================================================================= */

bool pir_ld_elf_link(PirLdCtx *ctx) {
    pir_ld_gc_sections(ctx);

    ElfGotTable got;
    collect_got_entries(ctx, &got);

    if (ctx->script) {
        if (!pir_ld_script_layout(ctx, ctx->script)) {
            free(got.items);
            return false;
        }
    } else {
        elf_default_layout(ctx, &got);
    }
    place_unmatched_and_got(ctx, &got);

    /* Finalize all global symbol addresses */
    pir_ld_finalize_global_addrs(ctx, false);

    /* Compute TLS layout, GOT, TOC, GP */
    uint64_t tls_base = 0u, tls_size = 0u, tp = 0u;
    (void)elf_compute_tls(ctx, &tls_base, &tls_size, &tp);

    uint64_t got_va = got.vaddr;
    if (got_va == 0u) {
        int32_t di = pir_ld_find_out_sec(ctx, ".data");
        if (di >= 0) got_va = ctx->out_secs[di].vaddr;
    }
    pir_ld_define_linker_sym(ctx, "_GLOBAL_OFFSET_TABLE_", got_va, true);

    uint64_t toc_va = 0u;
    uint32_t toc_gi = pir_ld_global_find(ctx, "__toc_start");
    if (toc_gi != UINT32_MAX && ctx->globals[toc_gi].state != LD_G_UNDEF) {
        toc_va = ctx->globals[toc_gi].value + 0x8000u;
    } else {
        toc_va = got_va + 0x8000u;
    }
    pir_ld_define_linker_sym(ctx, ".TOC.", toc_va, true);

    uint64_t gp_va = got_va + 0x7FF0u;
    uint32_t gp_gi = pir_ld_global_find(ctx, "_gp");
    if (gp_gi != UINT32_MAX && ctx->globals[gp_gi].state != LD_G_UNDEF) {
        gp_va = ctx->globals[gp_gi].value;
    } else {
        pir_ld_define_linker_sym(ctx, "_gp", gp_va, true);
    }
    pir_ld_define_linker_sym(ctx, "__global_pointer$", gp_va, true);

    /* Populate synthesized GOT entries */
    bool ok = true;
    uint64_t ptr_sz = ctx->is_64 ? 8u : 4u;
    if (got.len > 0u && (got.out_sec < 0 || !ctx->out_secs[got.out_sec].buf)) {
        pir_ld_error(ctx, "failed to allocate GOT output section");
        ok = false;
    } else {
        for (uint32_t i = 0u; i < got.len; ++i) {
            const ElfGotEntry *e = &got.items[i];
            uint64_t S = 0u;
            if (e->global_idx != UINT32_MAX) {
                const PirLdGlobal *g = &ctx->globals[e->global_idx];
                if (g->state != LD_G_UNDEF) {
                    S = g->value;
                } else if (g->referenced && !g->is_weak && !ctx->allow_undef) {
                    pir_ld_error(ctx, "undefined symbol '%s' referenced via GOT", g->name);
                    ok = false;
                }
            } else {
                S = elf_resolve_in_sym(ctx, &ctx->objs[e->obj_idx], e->sym_idx, NULL, &ok);
            }
            uint64_t val = e->is_tprel ? (uint64_t)((int64_t)S - (int64_t)tp) : S;
            uint8_t *slot_ptr = ctx->out_secs[got.out_sec].buf + got.out_off + (uint64_t)i * ptr_sz;
            if (ctx->is_64) pir_buf_patch_u64(slot_ptr, val, ctx->is_be);
            else            pir_buf_patch_u32(slot_ptr, (uint32_t)val, ctx->is_be);
        }
    }

    /* Apply all relocations */
    for (uint32_t oi = 0u; oi < ctx->obj_len; ++oi) {
        const PirLdObj *o = &ctx->objs[oi];
        for (uint32_t si = 0u; si < o->sec_len; ++si) {
            const PirLdInSec *ts = &o->secs[si];
            if (ts->out_sec < 0 || ts->reloc_len == 0u) continue;
            PirLdOutSec *os = &ctx->out_secs[ts->out_sec];
            if (os->is_noload || !os->buf) continue;

            bool relocs_sorted = false;
            if (ctx->elf_machine == ELF_EM_RISCV && ts->reloc_len > 1u) {
                relocs_sorted = true;
                for (uint32_t k = 1u; k < ts->reloc_len; ++k) {
                    if (ts->relocs[k].offset < ts->relocs[k - 1u].offset) {
                        relocs_sorted = false;
                        break;
                    }
                }
            }

            for (uint32_t ri = 0u; ri < ts->reloc_len; ++ri) {
                const PirLdReloc *r = &ts->relocs[ri];
                if (r->offset > ts->size) {
                    pir_ld_error(ctx, "'%s': reloc offset out of section bounds", o->path);
                    ok = false;
                    continue;
                }
                uint8_t st_other = 0u;
                uint64_t S = elf_resolve_in_sym(ctx, o, r->sym_idx, &st_other, &ok);
                uint64_t P = ts->vaddr + r->offset;
                int64_t  A = r->addend;
                uint64_t G = 0u;

                /* Lookup GOT slot address if relocation uses GOT */
                int gk = reloc_needs_got(ctx->elf_machine, r->type);
                if (gk != 0 && r->sym_idx < o->sym_len) {
                    const PirLdInSym *sy = &o->syms[r->sym_idx];
                    uint32_t slot = got_get_or_add(&got, oi, r->sym_idx, sy->global_idx, gk == 2);
                    G = got.vaddr + (uint64_t)slot * ptr_sz;
                }

                /* PPC64 ELFv2: local-TOC calls enter at local entry point (skip r12->r2 prologue) */
                if (ctx->elf_machine == ELF_EM_PPC64 && r->type == 10u /* R_PPC64_REL24 */) {
                    S += ppc64_local_entry_offset(st_other);
                }

                /* RISC-V PCREL_LO12_I / PCREL_LO12_S: look up paired AUIPC relocation at address S */
                if (ctx->elf_machine == ELF_EM_RISCV && (r->type == 24u || r->type == 25u)) {
                    uint64_t auipc_va = (uint64_t)((int64_t)S + A);
                    const PirLdReloc *hr = NULL;
                    if (auipc_va >= ts->vaddr) {
                        uint64_t target_off = auipc_va - ts->vaddr;
                        if (relocs_sorted) {
                            uint32_t lo = 0u, hi = ts->reloc_len;
                            while (lo < hi) {
                                uint32_t mid = lo + (hi - lo) / 2u;
                                if (ts->relocs[mid].offset < target_off) lo = mid + 1u;
                                else                                     hi = mid;
                            }
                            for (uint32_t k = lo; k < ts->reloc_len && ts->relocs[k].offset == target_off; ++k) {
                                if (ts->relocs[k].type == 23u || ts->relocs[k].type == 20u) {
                                    hr = &ts->relocs[k];
                                    break;
                                }
                            }
                        } else {
                            for (uint32_t k = ri; k > 0u; --k) {
                                const PirLdReloc *cand = &ts->relocs[k - 1u];
                                if (cand->offset == target_off && (cand->type == 23u || cand->type == 20u)) {
                                    hr = cand;
                                    break;
                                }
                            }
                            if (!hr) {
                                for (uint32_t k = ri; k < ts->reloc_len; ++k) {
                                    const PirLdReloc *cand = &ts->relocs[k];
                                    if (cand->offset == target_off && (cand->type == 23u || cand->type == 20u)) {
                                        hr = cand;
                                        break;
                                    }
                                }
                            }
                        }
                    }
                    bool found_hi = false;
                    if (hr) {
                        if (hr->type == 23u /* R_RISCV_PCREL_HI20 */) {
                            uint64_t hs = elf_resolve_in_sym(ctx, o, hr->sym_idx, NULL, &ok);
                            S = (uint64_t)((int64_t)hs + hr->addend - (int64_t)auipc_va);
                            found_hi = true;
                        } else if (hr->type == 20u /* R_RISCV_GOT_HI20 */) {
                            if (hr->sym_idx >= o->sym_len) {
                                pir_ld_error(ctx, "'%s': R_RISCV_GOT_HI20 invalid symbol index %u", o->path, hr->sym_idx);
                                ok = false;
                            } else {
                                const PirLdInSym *hsy = &o->syms[hr->sym_idx];
                                uint32_t slot = got_get_or_add(&got, oi, hr->sym_idx, hsy->global_idx, false);
                                uint64_t hg = got.vaddr + (uint64_t)slot * ptr_sz;
                                S = (uint64_t)((int64_t)hg - (int64_t)auipc_va);
                                found_hi = true;
                            }
                        }
                    }
                    if (!found_hi) {
                        pir_ld_error(ctx, "'%s': R_RISCV_PCREL_LO12 has no paired AUIPC reloc", o->path);
                        ok = false;
                        continue;
                    }
                }

                /* MIPS32 SHT_REL R_MIPS_HI16: combine implicit addend with paired R_MIPS_LO16 */
                if (ctx->elf_machine == ELF_EM_MIPS && !r->has_addend && r->type == 5u) {
                    if (!pir_ld_reloc_in_bounds(ctx, o, r->offset, 4u, ts->size)) {
                        ok = false;
                        continue;
                    }
                    uint8_t *hi_loc = os->buf + ts->out_off + r->offset;
                    uint32_t hi_ins = pir_buf_read_u32(hi_loc, ctx->is_be);
                    int64_t ahl = (int64_t)((uint64_t)(hi_ins & 0xFFFFu) << 16u);
                    for (uint32_t li = ri + 1u; li < ts->reloc_len; ++li) {
                        const PirLdReloc *lr = &ts->relocs[li];
                        if (lr->type == 6u && lr->sym_idx == r->sym_idx) {
                            if (!pir_ld_reloc_in_bounds(ctx, o, lr->offset, 4u, ts->size)) {
                                ok = false;
                                break;
                            }
                            uint8_t *lo_loc = os->buf + ts->out_off + lr->offset;
                            uint32_t lo_ins = pir_buf_read_u32(lo_loc, ctx->is_be);
                            ahl += (int64_t)(int16_t)(lo_ins & 0xFFFFu);
                            break;
                        }
                    }
                    A = ahl;
                }

                uint64_t dst_off = ts->out_off + r->offset;
                uint8_t *loc     = os->buf + dst_off;
                uint64_t sec_rem = ts->size - r->offset;
                uint64_t out_rem = (os->len > dst_off) ? (os->len - dst_off) : 0u;
                uint64_t loc_max = (sec_rem < out_rem) ? sec_rem : out_rem;
                if (!pir_ld_elf_apply_reloc(ctx, o, ts, r, S, P, A, G, got_va, tp,
                                            gp_va, toc_va, tls_base, tls_size, loc, loc_max)) {
                    ok = false;
                }
            }
        }
    }

    free(got.items);
    if (!ok) return false;

    /* Determine entry point */
    uint64_t entry_va = 0u;
    uint32_t egi = pir_ld_find_entry_global(ctx, false);
    if (egi == UINT32_MAX && ctx->entry_name) {
        uint32_t mgi = pir_ld_global_find(ctx, "main");
        if (mgi != UINT32_MAX && ctx->globals[mgi].state != LD_G_UNDEF) egi = mgi;
    }
    if (egi != UINT32_MAX) {
        entry_va = ctx->globals[egi].value;
    } else if (ctx->out_sec_len > 0u) {
        entry_va = ctx->out_secs[0].vaddr;
    }

    if (ctx->oformat == LD_OFORMAT_BINARY) {
        return elf_emit_raw_binary(ctx);
    }
    return elf_emit_executable(ctx, entry_va);
}
