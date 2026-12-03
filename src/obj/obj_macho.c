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
 * Mach-O 64-bit Relocatable Object Writer (macOS ARM64 & x86-64)
 * ========================================================================= */

#define MACHO_MAGIC_64               0xFEEDFACFu
#define MACHO_CPU_TYPE_X86_64        0x01000007u
#define MACHO_CPU_TYPE_ARM64         0x0100000Cu
#define MACHO_CPU_SUBTYPE_X86_64_ALL 3u
#define MACHO_CPU_SUBTYPE_ARM64_ALL  0u
#define MACHO_MH_OBJECT              1u
#define MACHO_MH_SUBSECTIONS_VIA_SYM 0x00002000u

#define MACHO_LC_SYMTAB        0x02u
#define MACHO_LC_DYSYMTAB      0x0Bu
#define MACHO_LC_SEGMENT_64    0x19u
#define MACHO_LC_BUILD_VERSION 0x32u

#define MACHO_PLATFORM_MACOS   1u

#define MACHO_S_REGULAR                0x00u
#define MACHO_S_ZEROFILL               0x01u
#define MACHO_S_MOD_INIT_FUNC_PTRS     0x09u
#define MACHO_S_MOD_TERM_FUNC_PTRS     0x0Au
#define MACHO_S_THREAD_LOCAL_REGULAR   0x11u
#define MACHO_S_THREAD_LOCAL_ZEROFILL  0x12u
#define MACHO_S_THREAD_LOCAL_VARIABLES 0x13u
#define MACHO_S_ATTR_PURE_INSTS        0x80000000u
#define MACHO_S_ATTR_SOME_INSTS        0x00000400u

#define MACHO_N_UNDF  0x00u
#define MACHO_N_SECT  0x0Eu
#define MACHO_N_EXT   0x01u
#define MACHO_N_PEXT  0x10u
#define MACHO_N_WEAK_REF 0x0040u
#define MACHO_N_WEAK_DEF 0x0080u

/* ARM64 Mach-O relocation types */
#define ARM64_RELOC_UNSIGNED            0u
#define ARM64_RELOC_SUBTRACTOR          1u
#define ARM64_RELOC_BRANCH26            2u
#define ARM64_RELOC_PAGE21              3u
#define ARM64_RELOC_PAGEOFF12           4u
#define ARM64_RELOC_GOT_LOAD_PAGE21     5u
#define ARM64_RELOC_GOT_LOAD_PAGEOFF12  6u
#define ARM64_RELOC_TLVP_LOAD_PAGE21    8u
#define ARM64_RELOC_TLVP_LOAD_PAGEOFF12 9u
#define ARM64_RELOC_ADDEND              10u

/* x86-64 Mach-O relocation types */
#define X86_64_RELOC_UNSIGNED    0u
#define X86_64_RELOC_SIGNED      1u
#define X86_64_RELOC_BRANCH      2u
#define X86_64_RELOC_GOT_LOAD    3u
#define X86_64_RELOC_SUBTRACTOR  5u
#define X86_64_RELOC_TLV         9u

typedef struct {
    uint8_t *data;
    size_t   len;
    size_t   cap;
} MBuf;

static void mb_reserve(MBuf *b, size_t extra) {
    size_t need = b->len + extra;
    if (need <= b->cap) return;
    size_t nc = b->cap ? b->cap * 2u : 512u;
    while (nc < need) nc *= 2u;
    uint8_t *nd = (uint8_t *)realloc(b->data, nc);
    if (!nd) abort();
    b->data = nd;
    b->cap  = nc;
}

static void mb_append(MBuf *b, const void *src, size_t n) {
    if (n == 0u) return;
    mb_reserve(b, n);
    memcpy(b->data + b->len, src, n);
    b->len += n;
}

static void mb_zeros(MBuf *b, size_t n) {
    if (n == 0u) return;
    mb_reserve(b, n);
    memset(b->data + b->len, 0, n);
    b->len += n;
}

static void mb_u8(MBuf *b, uint8_t v) { mb_append(b, &v, 1u); }

static void mb_u16(MBuf *b, uint16_t v) {
    uint8_t p[2] = { (uint8_t)(v & 0xFFu), (uint8_t)((v >> 8u) & 0xFFu) };
    mb_append(b, p, 2u);
}

static void mb_u32(MBuf *b, uint32_t v) {
    uint8_t p[4] = {
        (uint8_t)(v & 0xFFu), (uint8_t)((v >> 8u) & 0xFFu),
        (uint8_t)((v >> 16u) & 0xFFu), (uint8_t)((v >> 24u) & 0xFFu)
    };
    mb_append(b, p, 4u);
}

static void mb_u64(MBuf *b, uint64_t v) {
    mb_u32(b, (uint32_t)(v & 0xFFFFFFFFu));
    mb_u32(b, (uint32_t)(v >> 32u));
}

static void mb_fixed16(MBuf *b, const char *s) {
    char tmp[16];
    memset(tmp, 0, sizeof(tmp));
    size_t n = strlen(s);
    if (n > 16u) n = 16u;
    memcpy(tmp, s, n);
    mb_append(b, tmp, 16u);
}

static void mb_align(MBuf *b, size_t al) {
    if (al <= 1u) return;
    size_t rem = b->len & (al - 1u);
    if (rem != 0u) mb_zeros(b, al - rem);
}

static void mb_patch_le32(uint8_t *buf, uint64_t off, uint32_t v) {
    buf[off + 0u] = (uint8_t)(v & 0xFFu);
    buf[off + 1u] = (uint8_t)((v >> 8u) & 0xFFu);
    buf[off + 2u] = (uint8_t)((v >> 16u) & 0xFFu);
    buf[off + 3u] = (uint8_t)((v >> 24u) & 0xFFu);
}

static void mb_patch_le64(uint8_t *buf, uint64_t off, uint64_t v) {
    mb_patch_le32(buf, off, (uint32_t)(v & 0xFFFFFFFFu));
    mb_patch_le32(buf, off + 4u, (uint32_t)(v >> 32u));
}

static void macho_sec_info(const PirObjSec *s, char seg[17], char sec[17], uint32_t *flags) {
    memset(seg, 0, 17u);
    memset(sec, 0, 17u);
    switch (s->kind) {
        case PIR_SEC_TEXT:
            snprintf(seg, 17u, "__TEXT");
            snprintf(sec, 17u, "__text");
            *flags = MACHO_S_REGULAR | MACHO_S_ATTR_PURE_INSTS | MACHO_S_ATTR_SOME_INSTS;
            return;
        case PIR_SEC_RODATA:
            snprintf(seg, 17u, "__TEXT");
            snprintf(sec, 17u, "__const");
            *flags = MACHO_S_REGULAR;
            return;
        case PIR_SEC_DATA:
            snprintf(seg, 17u, "__DATA");
            snprintf(sec, 17u, "__data");
            *flags = MACHO_S_REGULAR;
            return;
        case PIR_SEC_BSS:
            snprintf(seg, 17u, "__DATA");
            snprintf(sec, 17u, "__bss");
            *flags = MACHO_S_ZEROFILL;
            return;
        case PIR_SEC_TDATA:
            snprintf(seg, 17u, "__DATA");
            snprintf(sec, 17u, "__thread_data");
            *flags = MACHO_S_THREAD_LOCAL_REGULAR;
            return;
        case PIR_SEC_TBSS:
            snprintf(seg, 17u, "__DATA");
            snprintf(sec, 17u, "__thread_bss");
            *flags = MACHO_S_THREAD_LOCAL_ZEROFILL;
            return;
        case PIR_SEC_TLV_VARS:
            snprintf(seg, 17u, "__DATA");
            snprintf(sec, 17u, "__thread_vars");
            *flags = MACHO_S_THREAD_LOCAL_VARIABLES;
            return;
        case PIR_SEC_INIT_ARRAY:
            snprintf(seg, 17u, "__DATA");
            snprintf(sec, 17u, "__mod_init_func");
            *flags = MACHO_S_MOD_INIT_FUNC_PTRS;
            return;
        case PIR_SEC_FINI_ARRAY:
            snprintf(seg, 17u, "__DATA");
            snprintf(sec, 17u, "__mod_term_func");
            *flags = MACHO_S_MOD_TERM_FUNC_PTRS;
            return;
        case PIR_SEC_CUSTOM: {
            const char *comma = strchr(s->name, ',');
            if (comma) {
                size_t slen = (size_t)(comma - s->name);
                if (slen > 16u) slen = 16u;
                memcpy(seg, s->name, slen);
                snprintf(sec, 17u, "%s", comma + 1);
            } else {
                snprintf(seg, 17u, "%s", s->is_exec ? "__TEXT" : "__DATA");
                snprintf(sec, 17u, "%s", s->name);
            }
            *flags = s->is_exec ? (MACHO_S_REGULAR | MACHO_S_ATTR_PURE_INSTS | MACHO_S_ATTR_SOME_INSTS)
                                : (s->is_nobits ? MACHO_S_ZEROFILL : MACHO_S_REGULAR);
            return;
        }
    }
    snprintf(seg, 17u, "__DATA");
    snprintf(sec, 17u, "__data");
    *flags = MACHO_S_REGULAR;
}

static uint32_t macho_str_add(MBuf *st, const char *name, bool raw_name) {
    if (st->len == 0u) mb_u8(st, 0u);
    uint32_t off = (uint32_t)st->len;
    if (!raw_name) mb_u8(st, '_');
    mb_append(st, name, strlen(name) + 1u);
    return off;
}

static void emit_nlist64(MBuf *out, uint32_t n_strx, uint8_t n_type,
                         uint8_t n_sect, uint16_t n_desc, uint64_t n_value) {
    mb_u32(out, n_strx);
    mb_u8(out, n_type);
    mb_u8(out, n_sect);
    mb_u16(out, n_desc);
    mb_u64(out, n_value);
}

static void emit_macho_reloc(MBuf *out, uint32_t r_address, uint32_t r_symbolnum,
                             uint32_t r_pcrel, uint32_t r_length,
                             uint32_t r_extern, uint32_t r_type) {
    uint32_t word1 = (r_symbolnum & 0x00FFFFFFu)
                   | ((r_pcrel & 1u) << 24u)
                   | ((r_length & 3u) << 25u)
                   | ((r_extern & 1u) << 27u)
                   | ((r_type & 0xFu) << 28u);
    mb_u32(out, r_address);
    mb_u32(out, word1);
}

bool pir_obj_write_macho(const PirObj *obj, const PirTargetSpec *target, const char *output_path) {
    bool is_arm64 = (target->arch == PIR_ARCH_ARM64);
    bool is_x64   = (target->arch == PIR_ARCH_X86_64);
    if (!is_arm64 && !is_x64) return false;

    uint32_t nsec = obj->sec_len;

    /* Copy mutable section data */
    uint8_t **sec_copies = (uint8_t **)calloc(nsec + 1u, sizeof(uint8_t *));
    uint64_t *sec_vmaddr = (uint64_t *)calloc(nsec + 1u, sizeof(uint64_t));
    uint32_t *sec_p2al   = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    if (!sec_copies || !sec_vmaddr || !sec_p2al) abort();

    uint64_t cur_vm = 0u;
    for (uint32_t i = 0u; i < nsec; ++i) {
        const PirObjSec *s = &obj->secs[i];
        uint32_t al = s->align > 0u ? s->align : 1u;
        sec_p2al[i] = pir_asm_log2_align(al);
        uint64_t mask = (UINT64_C(1) << sec_p2al[i]) - 1u;
        cur_vm = (cur_vm + mask) & ~mask;
        sec_vmaddr[i] = cur_vm;
        cur_vm += s->len;
        if (!s->is_nobits && s->len > 0u) {
            sec_copies[i] = (uint8_t *)malloc((size_t)s->len);
            if (!sec_copies[i]) abort();
            memcpy(sec_copies[i], s->data, (size_t)s->len);
        }
    }
    uint64_t vmsize = cur_vm;

    /* Order symbols as required by LC_DYSYMTAB:
     *   1. Local defined symbols
     *   2. External defined symbols (GLOBAL, WEAK, HIDDEN)
     *   3. Undefined external symbols
     */
    MBuf strtab = { 0 };
    MBuf symtab = { 0 };
    mb_u8(&strtab, 0u);
    uint32_t *sym_map = (uint32_t *)calloc(obj->sym_len + 1u, sizeof(uint32_t));
    if (!sym_map) abort();

    uint32_t n_local = 0u, n_extdef = 0u, n_undef = 0u;
    uint32_t cur_sym = 0u;

    for (uint32_t i = 0u; i < obj->sym_len; ++i) {
        const PirObjSym *sy = &obj->syms[i];
        if (!sy->is_defined || sy->bind != PIR_SYM_LOCAL) continue;
        uint32_t sx = macho_str_add(&strtab, sy->name, sy->raw_name);
        emit_nlist64(&symtab, sx, MACHO_N_SECT, (uint8_t)(sy->sec_idx + 1u), 0u,
                     sec_vmaddr[sy->sec_idx] + sy->offset);
        sym_map[i] = cur_sym++;
        n_local++;
    }
    for (uint32_t i = 0u; i < obj->sym_len; ++i) {
        const PirObjSym *sy = &obj->syms[i];
        if (!sy->is_defined || sy->bind == PIR_SYM_LOCAL) continue;
        uint32_t sx = macho_str_add(&strtab, sy->name, sy->raw_name);
        uint8_t ntype = MACHO_N_SECT | MACHO_N_EXT;
        uint16_t ndesc = 0u;
        if (sy->bind == PIR_SYM_HIDDEN) ntype |= MACHO_N_PEXT;
        if (sy->bind == PIR_SYM_WEAK)   ndesc |= MACHO_N_WEAK_DEF;
        emit_nlist64(&symtab, sx, ntype, (uint8_t)(sy->sec_idx + 1u), ndesc,
                     sec_vmaddr[sy->sec_idx] + sy->offset);
        sym_map[i] = cur_sym++;
        n_extdef++;
    }
    for (uint32_t i = 0u; i < obj->sym_len; ++i) {
        const PirObjSym *sy = &obj->syms[i];
        if (sy->is_defined) continue;
        uint32_t sx = macho_str_add(&strtab, sy->name, sy->raw_name);
        uint16_t ndesc = (sy->bind == PIR_SYM_WEAK_UNDEF) ? MACHO_N_WEAK_REF : 0u;
        emit_nlist64(&symtab, sx, MACHO_N_UNDF | MACHO_N_EXT, 0u, ndesc, 0u);
        sym_map[i] = cur_sym++;
        n_undef++;
    }
    mb_align(&strtab, 4u);

    /* Build per-section Mach-O relocation arrays */
    MBuf *rel_bufs = (MBuf *)calloc(nsec + 1u, sizeof(MBuf));
    if (!rel_bufs) abort();

    for (uint32_t si = 0u; si < nsec; ++si) {
        const PirObjSec *s = &obj->secs[si];
        for (uint32_t ri = 0u; ri < s->reloc_len; ++ri) {
            const PirObjReloc *r = &s->relocs[ri];
            uint32_t msym = sym_map[r->sym_idx];
            uint32_t addr = (uint32_t)r->offset;

            if (r->kind == PIR_REL_REL32 && r->sub_sym_idx != UINT32_MAX) {
                const PirObjSym *a = &obj->syms[r->sym_idx];
                const PirObjSym *b = &obj->syms[r->sub_sym_idx];
                if (a->is_defined && b->is_defined && a->sec_idx == b->sec_idx) {
                    int32_t delta = (int32_t)((int64_t)a->offset + r->addend - (int64_t)b->offset);
                    mb_patch_le32(sec_copies[si], r->offset, (uint32_t)delta);
                    continue;
                }
                mb_patch_le32(sec_copies[si], r->offset, (uint32_t)(int32_t)r->addend);
                uint32_t sub_type = is_arm64 ? ARM64_RELOC_SUBTRACTOR : X86_64_RELOC_SUBTRACTOR;
                emit_macho_reloc(&rel_bufs[si], addr, sym_map[r->sub_sym_idx], 0u, 2u, 1u, sub_type);
                emit_macho_reloc(&rel_bufs[si], addr, msym, 0u, 2u, 1u, 0u);
                continue;
            }

            if (is_arm64) {
                switch ((unsigned)r->kind) {
                    case PIR_REL_ABS64:
                        mb_patch_le64(sec_copies[si], r->offset, (uint64_t)r->addend);
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 0u, 3u, 1u, ARM64_RELOC_UNSIGNED);
                        break;
                    case PIR_REL_ABS32:
                        mb_patch_le32(sec_copies[si], r->offset, (uint32_t)(int32_t)r->addend);
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 0u, 2u, 1u, ARM64_RELOC_UNSIGNED);
                        break;
                    case PIR_REL_A64_CALL26:
                    case PIR_REL_A64_JUMP26:
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 1u, 2u, 1u, ARM64_RELOC_BRANCH26);
                        break;
                    case PIR_REL_A64_ADR_PREL_PG21:
                        if (r->addend != 0) {
                            emit_macho_reloc(&rel_bufs[si], addr, (uint32_t)r->addend & 0xFFFFFFu,
                                             0u, 2u, 0u, ARM64_RELOC_ADDEND);
                        }
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 1u, 2u, 1u, ARM64_RELOC_PAGE21);
                        break;
                    case PIR_REL_A64_ADD_LO12:
                    case PIR_REL_A64_LDST32_LO12:
                    case PIR_REL_A64_LDST64_LO12:
                        if (r->addend != 0) {
                            emit_macho_reloc(&rel_bufs[si], addr, (uint32_t)r->addend & 0xFFFFFFu,
                                             0u, 2u, 0u, ARM64_RELOC_ADDEND);
                        }
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 0u, 2u, 1u, ARM64_RELOC_PAGEOFF12);
                        break;
                    case PIR_REL_A64_GOT_PG21:
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 1u, 2u, 1u, ARM64_RELOC_GOT_LOAD_PAGE21);
                        break;
                    case PIR_REL_A64_GOT_LO12:
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 0u, 2u, 1u, ARM64_RELOC_GOT_LOAD_PAGEOFF12);
                        break;
                    case PIR_REL_A64_TLVP_PG21:
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 1u, 2u, 1u, ARM64_RELOC_TLVP_LOAD_PAGE21);
                        break;
                    case PIR_REL_A64_TLVP_LO12:
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 0u, 2u, 1u, ARM64_RELOC_TLVP_LOAD_PAGEOFF12);
                        break;
                    default:
                        break;
                }
            } else {
                /* x86-64 Mach-O */
                switch ((unsigned)r->kind) {
                    case PIR_REL_ABS64:
                        mb_patch_le64(sec_copies[si], r->offset, (uint64_t)r->addend);
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 0u, 3u, 1u, X86_64_RELOC_UNSIGNED);
                        break;
                    case PIR_REL_ABS32:
                        mb_patch_le32(sec_copies[si], r->offset, (uint32_t)(int32_t)r->addend);
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 0u, 2u, 1u, X86_64_RELOC_UNSIGNED);
                        break;
                    case PIR_REL_X64_PLT32:
                        mb_patch_le32(sec_copies[si], r->offset, (uint32_t)(int32_t)r->addend);
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 1u, 2u, 1u, X86_64_RELOC_BRANCH);
                        break;
                    case PIR_REL_X64_PC32:
                        mb_patch_le32(sec_copies[si], r->offset, (uint32_t)(int32_t)r->addend);
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 1u, 2u, 1u, X86_64_RELOC_SIGNED);
                        break;
                    case PIR_REL_X64_GOTPCREL:
                        mb_patch_le32(sec_copies[si], r->offset, (uint32_t)(int32_t)r->addend);
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 1u, 2u, 1u, X86_64_RELOC_GOT_LOAD);
                        break;
                    case PIR_REL_X64_TLV:
                        mb_patch_le32(sec_copies[si], r->offset, (uint32_t)(int32_t)r->addend);
                        emit_macho_reloc(&rel_bufs[si], addr, msym, 1u, 2u, 1u, X86_64_RELOC_TLV);
                        break;
                    default:
                        break;
                }
            }
        }
    }

    /* Compute layout:
     *   mach_header_64 (32)
     *   LC_SEGMENT_64 (72 + 80 * nsec)
     *   LC_BUILD_VERSION (24)
     *   LC_SYMTAB (24)
     *   LC_DYSYMTAB (80)
     *   section data (aligned)
     *   relocation entries (aligned to 4)
     *   symtab (aligned to 8)
     *   strtab
     */
    uint32_t seg_cmdsize   = 72u + 80u * nsec;
    uint32_t build_cmdsize = 24u;
    uint32_t sym_cmdsize   = 24u;
    uint32_t dysym_cmdsize = 80u;
    uint32_t sizeofcmds    = seg_cmdsize + build_cmdsize + sym_cmdsize + dysym_cmdsize;

    uint32_t *sec_fileoff = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    uint32_t *rel_fileoff = (uint32_t *)calloc(nsec + 1u, sizeof(uint32_t));
    if (!sec_fileoff || !rel_fileoff) abort();

    MBuf body = { 0 };
    uint32_t data_base = 32u + sizeofcmds;
    /* Align data_base to 16 bytes for clean section alignment */
    uint32_t header_pad = (16u - (data_base & 15u)) & 15u;
    mb_zeros(&body, header_pad);
    uint32_t seg_fileoff = data_base + header_pad;

    for (uint32_t i = 0u; i < nsec; ++i) {
        const PirObjSec *s = &obj->secs[i];
        if (!s->is_nobits) {
            size_t al = (size_t)1u << sec_p2al[i];
            size_t abs_pos = (size_t)data_base + body.len;
            size_t rem = abs_pos & (al - 1u);
            if (rem != 0u) mb_zeros(&body, al - rem);
            sec_fileoff[i] = (uint32_t)((size_t)data_base + body.len);
            if (s->len > 0u) mb_append(&body, sec_copies[i], (size_t)s->len);
        }
    }
    uint64_t seg_filesize = (uint64_t)((size_t)data_base + body.len) - (uint64_t)seg_fileoff;

    for (uint32_t i = 0u; i < nsec; ++i) {
        if (rel_bufs[i].len > 0u) {
            size_t abs_pos = (size_t)data_base + body.len;
            size_t rem = abs_pos & 3u;
            if (rem != 0u) mb_zeros(&body, 4u - rem);
            rel_fileoff[i] = (uint32_t)((size_t)data_base + body.len);
            mb_append(&body, rel_bufs[i].data, rel_bufs[i].len);
        }
    }

    {
        size_t abs_pos = (size_t)data_base + body.len;
        size_t rem = abs_pos & 7u;
        if (rem != 0u) mb_zeros(&body, 8u - rem);
    }
    uint32_t symoff = (uint32_t)((size_t)data_base + body.len);
    mb_append(&body, symtab.data, symtab.len);

    uint32_t stroff = (uint32_t)((size_t)data_base + body.len);
    mb_append(&body, strtab.data, strtab.len);

    /* Emit header + load commands */
    MBuf out = { 0 };
    mb_u32(&out, MACHO_MAGIC_64);
    mb_u32(&out, is_arm64 ? MACHO_CPU_TYPE_ARM64 : MACHO_CPU_TYPE_X86_64);
    mb_u32(&out, is_arm64 ? MACHO_CPU_SUBTYPE_ARM64_ALL : MACHO_CPU_SUBTYPE_X86_64_ALL);
    mb_u32(&out, MACHO_MH_OBJECT);
    mb_u32(&out, 4u); /* ncmds */
    mb_u32(&out, sizeofcmds);
    mb_u32(&out, MACHO_MH_SUBSECTIONS_VIA_SYM);
    mb_u32(&out, 0u); /* reserved */

    /* 1. LC_SEGMENT_64 */
    mb_u32(&out, MACHO_LC_SEGMENT_64);
    mb_u32(&out, seg_cmdsize);
    mb_fixed16(&out, ""); /* unnamed segment for MH_OBJECT */
    mb_u64(&out, 0u);     /* vmaddr */
    mb_u64(&out, vmsize);
    mb_u64(&out, (uint64_t)seg_fileoff);
    mb_u64(&out, seg_filesize);
    mb_u32(&out, 7u); /* maxprot = rwx */
    mb_u32(&out, 7u); /* initprot = rwx */
    mb_u32(&out, nsec);
    mb_u32(&out, 0u); /* flags */

    for (uint32_t i = 0u; i < nsec; ++i) {
        const PirObjSec *s = &obj->secs[i];
        char seg[17], sec[17];
        uint32_t flags = 0u;
        macho_sec_info(s, seg, sec, &flags);
        mb_fixed16(&out, sec);
        mb_fixed16(&out, seg);
        mb_u64(&out, sec_vmaddr[i]);
        mb_u64(&out, s->len);
        mb_u32(&out, sec_fileoff[i]);
        mb_u32(&out, sec_p2al[i]);
        mb_u32(&out, rel_fileoff[i]);
        mb_u32(&out, (uint32_t)(rel_bufs[i].len / 8u));
        mb_u32(&out, flags);
        mb_u32(&out, 0u); /* reserved1 */
        mb_u32(&out, 0u); /* reserved2 */
        mb_u32(&out, 0u); /* reserved3 */
    }

    /* 2. LC_BUILD_VERSION (macOS 14.0 minos, 14.0 sdk) */
    mb_u32(&out, MACHO_LC_BUILD_VERSION);
    mb_u32(&out, build_cmdsize);
    mb_u32(&out, MACHO_PLATFORM_MACOS);
    mb_u32(&out, 0x000E0000u); /* minos 14.0.0 */
    mb_u32(&out, 0x000E0000u); /* sdk 14.0.0 */
    mb_u32(&out, 0u);          /* ntools */

    /* 3. LC_SYMTAB */
    mb_u32(&out, MACHO_LC_SYMTAB);
    mb_u32(&out, sym_cmdsize);
    mb_u32(&out, symoff);
    mb_u32(&out, n_local + n_extdef + n_undef);
    mb_u32(&out, stroff);
    mb_u32(&out, (uint32_t)strtab.len);

    /* 4. LC_DYSYMTAB */
    mb_u32(&out, MACHO_LC_DYSYMTAB);
    mb_u32(&out, dysym_cmdsize);
    mb_u32(&out, 0u);                /* ilocalsym */
    mb_u32(&out, n_local);           /* nlocalsym */
    mb_u32(&out, n_local);           /* iextdefsym */
    mb_u32(&out, n_extdef);          /* nextdefsym */
    mb_u32(&out, n_local + n_extdef);/* iundefsym */
    mb_u32(&out, n_undef);           /* nundefsym */
    mb_zeros(&out, 48u);             /* remaining 12 uint32_t fields = 0 */

    mb_append(&out, body.data, body.len);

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
    free(sec_vmaddr);
    free(sec_p2al);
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
