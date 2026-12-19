/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 *
 * ELF32 & ELF64 Relocation Engine across all 23 native PIR architectures:
 *   x86_64, AArch64, RISC-V 64/32, LoongArch64, i386, ARM32/Thumb-2/Thumb-1,
 *   PPC64/PPC32, MIPS64/MIPS32, SPARC64/SPARC32, s390x, m68k,
 *   AVR, MSP430, Xtensa, PIC18, PIC16, 8051.
 */

#include "ld/ld.h"

#include <inttypes.h>
#include <stdio.h>

static int64_t sign_ext(uint64_t v, unsigned bits) {
    uint64_t m = UINT64_C(1) << (bits - 1u);
    return (int64_t)((v ^ m) - m);
}

static bool need_bytes(PirLdCtx *ctx, const PirLdObj *obj, uint64_t loc_max, uint64_t n) {
    if (loc_max < n) {
        pir_ld_error(ctx, "relocation out of section bounds in '%s'", obj->path);
        return false;
    }
    return true;
}

/* Check value fits in signed OR unsigned `bits`-bit range: [-2^(bits-1), 2^bits - 1]. */
static bool check_surange(PirLdCtx *ctx, const PirLdObj *obj, int64_t val, unsigned bits) {
    if (bits > 0u && bits < 64u) {
        int64_t min_v = -(int64_t)(UINT64_C(1) << (bits - 1u));
        int64_t max_v = (int64_t)((UINT64_C(1) << bits) - 1u);
        if (val < min_v || val > max_v) {
            pir_ld_error(ctx, "'%s': relocation overflow: value %" PRId64
                         " out of %u-bit signed/unsigned range",
                         obj ? obj->path : "<unknown>", val, bits);
            return false;
        }
    }
    return true;
}

/* ---- x86-64 (EM_X86_64 = 62) ---- */
static bool reloc_x86_64(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                         uint64_t S, uint64_t P, int64_t A, uint64_t G, uint64_t TP,
                         uint8_t *loc, uint64_t loc_max) {
    switch (rtype) {
        case R_X86_64_NONE: return true;
        case R_X86_64_64:
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, (uint64_t)((int64_t)S + A), false);
            return true;
        case R_X86_64_PC32:
        case R_X86_64_PLT32: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)S + A - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 32u, 0u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)diff, false);
            return true;
        }
        case R_X86_64_GOTPCREL:
        case R_X86_64_GOTPCRELX:
        case R_X86_64_REX_GOTPCRELX:
        case R_X86_64_GOTTPOFF: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)G + A - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 32u, 0u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)diff, false);
            return true;
        }
        case R_X86_64_32: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint64_t val = (uint64_t)((int64_t)S + A);
            if (!pir_ld_check_urange(ctx, obj, val, 32u, 0u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)val, false);
            return true;
        }
        case R_X86_64_32S: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t val = (int64_t)S + A;
            if (!pir_ld_check_srange(ctx, obj, val, 32u, 0u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)val, false);
            return true;
        }
        case R_X86_64_16: {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            uint64_t val = (uint64_t)((int64_t)S + A);
            if (!pir_ld_check_urange(ctx, obj, val, 16u, 0u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)val, false);
            return true;
        }
        case R_X86_64_PC16: {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            int64_t diff = (int64_t)S + A - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 16u, 0u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)diff, false);
            return true;
        }
        case R_X86_64_8: {
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            uint64_t val = (uint64_t)((int64_t)S + A);
            if (!pir_ld_check_urange(ctx, obj, val, 8u, 0u)) return false;
            loc[0] = (uint8_t)val;
            return true;
        }
        case R_X86_64_PC8: {
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            int64_t diff = (int64_t)S + A - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 8u, 0u)) return false;
            loc[0] = (uint8_t)diff;
            return true;
        }
        case R_X86_64_TPOFF32: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)S + A - (int64_t)TP;
            if (!pir_ld_check_srange(ctx, obj, diff, 32u, 0u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)diff, false);
            return true;
        }
        case R_X86_64_PC64:
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, (uint64_t)((int64_t)S + A - (int64_t)P), false);
            return true;
        default:
            pir_ld_error(ctx, "unsupported x86_64 reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- AArch64 (EM_AARCH64 = 183) ---- */
static void a64_patch_adrp(uint8_t *loc, uint64_t target, uint64_t P) {
    uint32_t insn = pir_buf_read_u32(loc, false);
    int64_t delta = (int64_t)(target & ~UINT64_C(0xFFF)) - (int64_t)(P & ~UINT64_C(0xFFF));
    uint32_t imm21 = (uint32_t)(delta >> 12) & 0x1FFFFFu;
    insn = (insn & 0x9F00001Fu) | ((imm21 & 3u) << 29u) | (((imm21 >> 2u) & 0x7FFFFu) << 5u);
    pir_buf_patch_u32(loc, insn, false);
}

static void a64_patch_lo12(uint8_t *loc, uint64_t val, unsigned shift) {
    uint32_t insn = pir_buf_read_u32(loc, false);
    uint32_t imm12 = (uint32_t)((val & 0xFFFu) >> shift);
    insn = (insn & ~(0xFFFu << 10u)) | (imm12 << 10u);
    pir_buf_patch_u32(loc, insn, false);
}

static bool reloc_aarch64(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                          uint64_t S, uint64_t P, int64_t A, uint64_t G, uint64_t TP,
                          uint8_t *loc, uint64_t loc_max) {
    uint64_t SA = (uint64_t)((int64_t)S + A);
    switch (rtype) {
        case R_AARCH64_NONE: return true;
        case R_AARCH64_ABS64:
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, SA, false);
            return true;
        case R_AARCH64_ABS32:
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            if (!check_surange(ctx, obj, (int64_t)SA, 32u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)SA, false);
            return true;
        case R_AARCH64_ABS16:
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            if (!check_surange(ctx, obj, (int64_t)SA, 16u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)SA, false);
            return true;
        case R_AARCH64_PREL64:
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, (uint64_t)((int64_t)SA - (int64_t)P), false);
            return true;
        case R_AARCH64_PREL32: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 32u, 0u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)diff, false);
            return true;
        }
        case R_AARCH64_PREL16: {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            int64_t diff = (int64_t)SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 16u, 0u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)diff, false);
            return true;
        }
        case R_AARCH64_ADR_PREL_LO21: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 21u, 0u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, false);
            uint32_t imm21 = (uint32_t)diff & 0x1FFFFFu;
            insn = (insn & 0x9F00001Fu) | ((imm21 & 3u) << 29u) | (((imm21 >> 2u) & 0x7FFFFu) << 5u);
            pir_buf_patch_u32(loc, insn, false);
            return true;
        }
        case R_AARCH64_ADR_PREL_PG_HI21: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t delta = (int64_t)(SA & ~UINT64_C(0xFFF)) - (int64_t)(P & ~UINT64_C(0xFFF));
            if (!pir_ld_check_srange(ctx, obj, delta, 33u, 0xFFFu)) return false;
            a64_patch_adrp(loc, SA, P);
            return true;
        }
        case R_AARCH64_ADR_PREL_PG_HI21_NC:
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            a64_patch_adrp(loc, SA, P);
            return true;
        case R_AARCH64_ADD_ABS_LO12_NC:
        case R_AARCH64_LDST8_ABS_LO12_NC:
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            a64_patch_lo12(loc, SA, 0u);
            return true;
        case R_AARCH64_LDST16_ABS_LO12_NC:
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            a64_patch_lo12(loc, SA, 1u);
            return true;
        case R_AARCH64_LDST32_ABS_LO12_NC:
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            a64_patch_lo12(loc, SA, 2u);
            return true;
        case R_AARCH64_LDST64_ABS_LO12_NC:
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            a64_patch_lo12(loc, SA, 3u);
            return true;
        case R_AARCH64_LDST128_ABS_LO12_NC:
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            a64_patch_lo12(loc, SA, 4u);
            return true;
        case R_AARCH64_JUMP26:
        case R_AARCH64_CALL26: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff_b = (int64_t)SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff_b, 28u, 3u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, false);
            int64_t diff = diff_b >> 2;
            insn = (insn & 0xFC000000u) | ((uint32_t)diff & 0x03FFFFFFu);
            pir_buf_patch_u32(loc, insn, false);
            return true;
        }
        case R_AARCH64_CONDBR19: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff_b = (int64_t)SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff_b, 21u, 3u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, false);
            int64_t diff = diff_b >> 2;
            insn = (insn & 0xFF00001Fu) | (((uint32_t)diff & 0x7FFFFu) << 5u);
            pir_buf_patch_u32(loc, insn, false);
            return true;
        }
        case R_AARCH64_ADR_GOT_PAGE:
        case R_AARCH64_TLSIE_ADR_GOTTPREL_PAGE21:
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            a64_patch_adrp(loc, G, P);
            return true;
        case R_AARCH64_LD64_GOT_LO12_NC:
        case R_AARCH64_TLSIE_LD64_GOTTPREL_LO12_NC:
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            a64_patch_lo12(loc, G, 3u);
            return true;
        case R_AARCH64_TLSLE_ADD_TPREL_HI12: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint64_t tpoff = (uint64_t)((int64_t)SA - (int64_t)TP);
            uint32_t insn = pir_buf_read_u32(loc, false);
            uint32_t imm12 = (uint32_t)((tpoff >> 12u) & 0xFFFu);
            insn = (insn & ~(0xFFFu << 10u)) | (imm12 << 10u);
            pir_buf_patch_u32(loc, insn, false);
            return true;
        }
        case R_AARCH64_TLSLE_ADD_TPREL_LO12:
        case R_AARCH64_TLSLE_ADD_TPREL_LO12_NC: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint64_t tpoff = (uint64_t)((int64_t)SA - (int64_t)TP);
            a64_patch_lo12(loc, tpoff, 0u);
            return true;
        }
        default:
            pir_ld_error(ctx, "unsupported AArch64 reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- RISC-V 32 & 64 (EM_RISCV = 243) ---- */
static void rv_patch_utype(uint8_t *loc, int64_t val) {
    uint32_t insn = pir_buf_read_u32(loc, false);
    uint32_t hi = (uint32_t)(val + 0x800) & 0xFFFFF000u;
    pir_buf_patch_u32(loc, (insn & 0x00000FFFu) | hi, false);
}

static void rv_patch_itype(uint8_t *loc, int64_t val) {
    uint32_t insn = pir_buf_read_u32(loc, false);
    uint32_t lo = (uint32_t)val & 0xFFFu;
    pir_buf_patch_u32(loc, (insn & 0x000FFFFFu) | (lo << 20u), false);
}

static void rv_patch_stype(uint8_t *loc, int64_t val) {
    uint32_t insn = pir_buf_read_u32(loc, false);
    uint32_t lo = (uint32_t)val & 0xFFFu;
    insn = (insn & 0x01FFF07Fu) | ((lo & 0x1Fu) << 7u) | (((lo >> 5u) & 0x7Fu) << 25u);
    pir_buf_patch_u32(loc, insn, false);
}

static bool reloc_riscv(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                        uint64_t S, uint64_t P, int64_t A, uint64_t G, uint64_t TP,
                        uint8_t *loc, uint64_t loc_max) {
    int64_t SA = (int64_t)S + A;
    switch (rtype) {
        case 0u:  /* R_RISCV_NONE */
        case 32u: /* R_RISCV_TPREL_ADD */
        case 43u: /* R_RISCV_ALIGN */
        case 51u: /* R_RISCV_RELAX */
            return true;
        case 1u:  /* R_RISCV_32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            if (ctx->is_64 && !pir_ld_check_urange(ctx, obj, (uint64_t)SA, 32u, 0u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)SA, false);
            return true;
        case 2u:  /* R_RISCV_64 */
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, (uint64_t)SA, false);
            return true;
        case 16u: /* R_RISCV_BRANCH */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 13u, 1u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, false);
            uint32_t v = (uint32_t)diff;
            insn = (insn & 0x01FFF07Fu)
                 | (((v >> 12u) & 1u) << 31u)
                 | (((v >> 5u) & 0x3Fu) << 25u)
                 | (((v >> 1u) & 0xFu) << 8u)
                 | (((v >> 11u) & 1u) << 7u);
            pir_buf_patch_u32(loc, insn, false);
            return true;
        }
        case 17u: /* R_RISCV_JAL */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 21u, 1u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, false);
            uint32_t v = (uint32_t)diff;
            insn = (insn & 0x00000FFFu)
                 | (((v >> 20u) & 1u) << 31u)
                 | (((v >> 1u) & 0x3FFu) << 21u)
                 | (((v >> 11u) & 1u) << 20u)
                 | (((v >> 12u) & 0xFFu) << 12u);
            pir_buf_patch_u32(loc, insn, false);
            return true;
        }
        case 18u: /* R_RISCV_CALL */
        case 19u: /* R_RISCV_CALL_PLT */ {
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            int64_t diff = SA - (int64_t)P;
            if (ctx->is_64 && !pir_ld_check_srange(ctx, obj, diff + 0x800, 32u, 0u)) return false;
            rv_patch_utype(loc, diff);
            rv_patch_itype(loc + 4u, diff);
            return true;
        }
        case 20u: /* R_RISCV_GOT_HI20 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            rv_patch_utype(loc, (int64_t)G - (int64_t)P);
            return true;
        case 23u: /* R_RISCV_PCREL_HI20 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            rv_patch_utype(loc, SA - (int64_t)P);
            return true;
        case 24u: /* R_RISCV_PCREL_LO12_I (caller pre-resolves S = target - auipc_pc) */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            rv_patch_itype(loc, (int64_t)S);
            return true;
        case 25u: /* R_RISCV_PCREL_LO12_S */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            rv_patch_stype(loc, (int64_t)S);
            return true;
        case 26u: /* R_RISCV_HI20 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            rv_patch_utype(loc, SA);
            return true;
        case 27u: /* R_RISCV_LO12_I */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            rv_patch_itype(loc, SA);
            return true;
        case 28u: /* R_RISCV_LO12_S */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            rv_patch_stype(loc, SA);
            return true;
        case 29u: /* R_RISCV_TPREL_HI20 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            rv_patch_utype(loc, SA - (int64_t)TP);
            return true;
        case 30u: /* R_RISCV_TPREL_LO12_I */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            rv_patch_itype(loc, SA - (int64_t)TP);
            return true;
        case 31u: /* R_RISCV_TPREL_LO12_S */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            rv_patch_stype(loc, SA - (int64_t)TP);
            return true;
        case 33u: /* R_RISCV_ADD8 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)(loc[0] + (uint8_t)SA);
            return true;
        case 34u: /* R_RISCV_ADD16 */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)(pir_buf_read_u16(loc, false) + (uint16_t)SA), false);
            return true;
        case 35u: /* R_RISCV_ADD32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, pir_buf_read_u32(loc, false) + (uint32_t)SA, false);
            return true;
        case 36u: /* R_RISCV_ADD64 */
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, pir_buf_read_u64(loc, false) + (uint64_t)SA, false);
            return true;
        case 37u: /* R_RISCV_SUB8 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)(loc[0] - (uint8_t)SA);
            return true;
        case 38u: /* R_RISCV_SUB16 */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)(pir_buf_read_u16(loc, false) - (uint16_t)SA), false);
            return true;
        case 39u: /* R_RISCV_SUB32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, pir_buf_read_u32(loc, false) - (uint32_t)SA, false);
            return true;
        case 40u: /* R_RISCV_SUB64 */
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, pir_buf_read_u64(loc, false) - (uint64_t)SA, false);
            return true;
        case 44u: /* R_RISCV_RVC_BRANCH */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            int64_t diff = SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 9u, 1u)) return false;
            uint16_t insn = pir_buf_read_u16(loc, false);
            uint32_t v = (uint32_t)diff;
            insn = (uint16_t)((insn & 0xE383u)
                 | (((v >> 8u) & 1u) << 12u)
                 | (((v >> 3u) & 3u) << 10u)
                 | (((v >> 6u) & 3u) << 5u)
                 | (((v >> 1u) & 3u) << 3u)
                 | (((v >> 5u) & 1u) << 2u));
            pir_buf_patch_u16(loc, insn, false);
            return true;
        }
        case 45u: /* R_RISCV_RVC_JUMP */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            int64_t diff = SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 12u, 1u)) return false;
            uint16_t insn = pir_buf_read_u16(loc, false);
            uint32_t v = (uint32_t)diff;
            insn = (uint16_t)((insn & 0xE003u)
                 | (((v >> 11u) & 1u) << 12u)
                 | (((v >> 4u) & 1u) << 11u)
                 | (((v >> 8u) & 3u) << 9u)
                 | (((v >> 10u) & 1u) << 8u)
                 | (((v >> 6u) & 1u) << 7u)
                 | (((v >> 7u) & 1u) << 6u)
                 | (((v >> 1u) & 7u) << 3u)
                 | (((v >> 5u) & 1u) << 2u));
            pir_buf_patch_u16(loc, insn, false);
            return true;
        }
        case 52u: /* R_RISCV_SUB6 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)((loc[0] & 0xC0u) | (((uint8_t)(loc[0] - (uint8_t)SA)) & 0x3Fu));
            return true;
        case 53u: /* R_RISCV_SET6 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)((loc[0] & 0xC0u) | ((uint8_t)SA & 0x3Fu));
            return true;
        case 54u: /* R_RISCV_SET8 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)SA;
            return true;
        case 55u: /* R_RISCV_SET16 */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)SA, false);
            return true;
        case 56u: /* R_RISCV_SET32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)SA, false);
            return true;
        case 57u: /* R_RISCV_32_PCREL */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = SA - (int64_t)P;
            if (ctx->is_64 && !pir_ld_check_srange(ctx, obj, diff, 32u, 0u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)diff, false);
            return true;
        }
        default:
            pir_ld_error(ctx, "unsupported RISC-V reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- LoongArch64 (EM_LOONGARCH = 258) ---- */
static void larch_patch_pcala_hi20(uint8_t *loc, uint64_t target, uint64_t P) {
    uint32_t insn = pir_buf_read_u32(loc, false);
    int64_t hi = (int64_t)((target + 0x800u) & ~UINT64_C(0xFFF)) - (int64_t)(P & ~UINT64_C(0xFFF));
    uint32_t imm20 = (uint32_t)(hi >> 12) & 0xFFFFFu;
    pir_buf_patch_u32(loc, (insn & 0xFE00001Fu) | (imm20 << 5u), false);
}

static bool reloc_loongarch(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                            uint64_t S, uint64_t P, int64_t A, uint64_t G, uint64_t TP,
                            uint8_t *loc, uint64_t loc_max) {
    uint64_t SA = (uint64_t)((int64_t)S + A);
    switch (rtype) {
        case 0u:   /* R_LARCH_NONE */
        case 100u: /* R_LARCH_RELAX */
        case 102u: /* R_LARCH_ALIGN */
        case 122u: /* R_LARCH_TLS_LE_ADD_R */
            return true;
        case 1u:   /* R_LARCH_32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            if (ctx->is_64 && !pir_ld_check_urange(ctx, obj, SA, 32u, 0u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)SA, false);
            return true;
        case 2u:   /* R_LARCH_64 */
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, SA, false);
            return true;
        case 64u:  /* R_LARCH_B16 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 18u, 3u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, false);
            uint32_t imm16 = (uint32_t)(diff >> 2) & 0xFFFFu;
            pir_buf_patch_u32(loc, (insn & 0xFC0003FFu) | (imm16 << 10u), false);
            return true;
        }
        case 65u:  /* R_LARCH_B21 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 23u, 3u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, false);
            uint32_t imm21 = (uint32_t)(diff >> 2) & 0x1FFFFFu;
            pir_buf_patch_u32(loc, (insn & 0xFC0003E0u) | ((imm21 & 0xFFFFu) << 10u) | ((imm21 >> 16u) & 0x1Fu), false);
            return true;
        }
        case 66u:  /* R_LARCH_B26 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 28u, 3u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, false);
            uint32_t imm26 = (uint32_t)(diff >> 2) & 0x03FFFFFFu;
            pir_buf_patch_u32(loc, (insn & 0xFC000000u) | ((imm26 & 0xFFFFu) << 10u) | ((imm26 >> 16u) & 0x3FFu), false);
            return true;
        }
        case 67u:  /* R_LARCH_ABS_HI20 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, false);
            pir_buf_patch_u32(loc, (insn & 0xFE00001Fu) | (((uint32_t)(SA >> 12u) & 0xFFFFFu) << 5u), false);
            return true;
        }
        case 68u:  /* R_LARCH_ABS_LO12 */
        case 72u:  /* R_LARCH_PCALA_LO12 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, false);
            pir_buf_patch_u32(loc, (insn & 0xFFC003FFu) | (((uint32_t)SA & 0xFFFu) << 10u), false);
            return true;
        }
        case 71u:  /* R_LARCH_PCALA_HI20 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            larch_patch_pcala_hi20(loc, SA, P);
            return true;
        case 75u:  /* R_LARCH_GOT_PC_HI20 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            larch_patch_pcala_hi20(loc, G, P);
            return true;
        case 76u:  /* R_LARCH_GOT_PC_LO12 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, false);
            pir_buf_patch_u32(loc, (insn & 0xFFC003FFu) | (((uint32_t)G & 0xFFFu) << 10u), false);
            return true;
        }
        case 79u:  /* R_LARCH_TLS_LE_HI20 (paired with zero-extended ori: no +0x800) */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint64_t tpoff = (uint64_t)((int64_t)SA - (int64_t)TP);
            uint32_t insn = pir_buf_read_u32(loc, false);
            pir_buf_patch_u32(loc, (insn & 0xFE00001Fu) | (((uint32_t)(tpoff >> 12u) & 0xFFFFFu) << 5u), false);
            return true;
        }
        case 121u: /* R_LARCH_TLS_LE_HI20_R (paired with sign-extended addi/ld/st: +0x800) */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint64_t tpoff = (uint64_t)((int64_t)SA - (int64_t)TP);
            uint32_t insn = pir_buf_read_u32(loc, false);
            pir_buf_patch_u32(loc, (insn & 0xFE00001Fu) | (((uint32_t)((tpoff + 0x800u) >> 12u) & 0xFFFFFu) << 5u), false);
            return true;
        }
        case 80u:  /* R_LARCH_TLS_LE_LO12 */
        case 123u: /* R_LARCH_TLS_LE_LO12_R */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint64_t tpoff = (uint64_t)((int64_t)SA - (int64_t)TP);
            uint32_t insn = pir_buf_read_u32(loc, false);
            pir_buf_patch_u32(loc, (insn & 0xFFC003FFu) | (((uint32_t)tpoff & 0xFFFu) << 10u), false);
            return true;
        }
        case 99u:  /* R_LARCH_32_PCREL */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)SA - (int64_t)P;
            if (ctx->is_64 && !pir_ld_check_srange(ctx, obj, diff, 32u, 0u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)diff, false);
            return true;
        }
        case 103u: /* R_LARCH_PCREL20_S2 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 22u, 3u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, false);
            uint32_t imm20 = (uint32_t)(diff >> 2) & 0xFFFFFu;
            pir_buf_patch_u32(loc, (insn & 0xFE00001Fu) | (imm20 << 5u), false);
            return true;
        }
        case 105u: /* R_LARCH_ADD6 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)((loc[0] & 0xC0u) | (((uint8_t)(loc[0] + (uint8_t)SA)) & 0x3Fu));
            return true;
        case 106u: /* R_LARCH_SUB6 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)((loc[0] & 0xC0u) | (((uint8_t)(loc[0] - (uint8_t)SA)) & 0x3Fu));
            return true;
        case 109u: /* R_LARCH_64_PCREL */ {
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, (uint64_t)((int64_t)SA - (int64_t)P), false);
            return true;
        }
        case 110u: /* R_LARCH_CALL36 (pcaddu18i + jirl 38-bit PC-relative call pair) */ {
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            int64_t diff = (int64_t)SA - (int64_t)P;
            if (diff > INT64_MAX - INT64_C(0x20000)) {
                pir_ld_error(ctx, "LoongArch CALL36 relocation overflow in '%s'", obj->path);
                return false;
            }
            int64_t adj = diff + INT64_C(0x20000);
            if (!pir_ld_check_srange(ctx, obj, adj, 38u, 3u)) return false;
            uint32_t hi20  = (uint32_t)((uint64_t)adj >> 18u) & 0xFFFFFu;
            uint32_t lo16  = (uint32_t)((uint64_t)diff >> 2u) & 0xFFFFu;
            uint32_t insn0 = pir_buf_read_u32(loc, false);
            uint32_t insn1 = pir_buf_read_u32(loc + 4u, false);
            pir_buf_patch_u32(loc,      (insn0 & 0xFE00001Fu) | (hi20 << 5u),  false);
            pir_buf_patch_u32(loc + 4u, (insn1 & 0xFC0003FFu) | (lo16 << 10u), false);
            return true;
        }
        case 47u:  /* R_LARCH_ADD8 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)(loc[0] + (uint8_t)SA);
            return true;
        case 48u:  /* R_LARCH_ADD16 */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)(pir_buf_read_u16(loc, false) + (uint16_t)SA), false);
            return true;
        case 49u:  /* R_LARCH_ADD24 */ {
            if (!need_bytes(ctx, obj, loc_max, 3u)) return false;
            uint32_t v = (uint32_t)loc[0] | ((uint32_t)loc[1] << 8u) | ((uint32_t)loc[2] << 16u);
            v += (uint32_t)SA;
            loc[0] = (uint8_t)(v & 0xFFu);
            loc[1] = (uint8_t)((v >> 8u) & 0xFFu);
            loc[2] = (uint8_t)((v >> 16u) & 0xFFu);
            return true;
        }
        case 50u:  /* R_LARCH_ADD32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, pir_buf_read_u32(loc, false) + (uint32_t)SA, false);
            return true;
        case 51u:  /* R_LARCH_ADD64 */
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, pir_buf_read_u64(loc, false) + SA, false);
            return true;
        case 52u:  /* R_LARCH_SUB8 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)(loc[0] - (uint8_t)SA);
            return true;
        case 53u:  /* R_LARCH_SUB16 */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)(pir_buf_read_u16(loc, false) - (uint16_t)SA), false);
            return true;
        case 54u:  /* R_LARCH_SUB24 */ {
            if (!need_bytes(ctx, obj, loc_max, 3u)) return false;
            uint32_t v = (uint32_t)loc[0] | ((uint32_t)loc[1] << 8u) | ((uint32_t)loc[2] << 16u);
            v -= (uint32_t)SA;
            loc[0] = (uint8_t)(v & 0xFFu);
            loc[1] = (uint8_t)((v >> 8u) & 0xFFu);
            loc[2] = (uint8_t)((v >> 16u) & 0xFFu);
            return true;
        }
        case 55u:  /* R_LARCH_SUB32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, pir_buf_read_u32(loc, false) - (uint32_t)SA, false);
            return true;
        case 56u:  /* R_LARCH_SUB64 */
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, pir_buf_read_u64(loc, false) - SA, false);
            return true;
        default:
            pir_ld_error(ctx, "unsupported LoongArch reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- i386 & i8086 Real Mode (EM_386 = 3) ---- */
static bool reloc_i386(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype, bool has_addend,
                       uint64_t S, uint64_t P, int64_t A, uint64_t G, uint64_t GOT, uint64_t TP,
                       uint8_t *loc, uint64_t loc_max) {
    if (rtype == 0u) return true;
    /* 16-bit / 8-bit IA-16 / i8086 relocations */
    if (rtype == R_386_16 || rtype == R_386_PC16) {
        if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
        int64_t add = has_addend ? A : (int64_t)(int16_t)pir_buf_read_u16(loc, false);
        int64_t val = (rtype == R_386_16) ? ((int64_t)S + add)
                                          : ((int64_t)S + add - (int64_t)P);
        pir_buf_patch_u16(loc, (uint16_t)val, false);
        return true;
    }
    if (rtype == R_386_8 || rtype == R_386_PC8) {
        if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
        int64_t add = has_addend ? A : (int64_t)(int8_t)loc[0];
        int64_t val = (rtype == R_386_8) ? ((int64_t)S + add)
                                         : ((int64_t)S + add - (int64_t)P);
        loc[0] = (uint8_t)val;
        return true;
    }
    if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
    int64_t add = has_addend ? A : (int64_t)(int32_t)pir_buf_read_u32(loc, false);
    switch (rtype) {
        case 1u:  /* R_386_32 */
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + add), false);
            return true;
        case 2u:  /* R_386_PC32 */
        case 4u:  /* R_386_PLT32 */
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + add - (int64_t)P), false);
            return true;
        case 3u:  /* R_386_GOT32 */
        case 43u: /* R_386_GOT32X */
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)G + add - (int64_t)GOT), false);
            return true;
        case 9u:  /* R_386_GOTOFF */
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + add - (int64_t)GOT), false);
            return true;
        case 10u: /* R_386_GOTPC */
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)GOT + add - (int64_t)P), false);
            return true;
        case 14u: /* R_386_TLS_TPOFF */
        case 17u: /* R_386_TLS_LE */
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + add - (int64_t)TP), false);
            return true;
        case 37u: /* R_386_TLS_LE_32 */
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)TP - ((int64_t)S + add)), false);
            return true;
        default:
            pir_ld_error(ctx, "unsupported i386 reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- ARM32 / Thumb-2 / Thumb-1 (EM_ARM = 40) ---- */
static bool reloc_arm32(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype, bool has_addend,
                        uint64_t S, uint64_t P, int64_t A, uint64_t TP,
                        uint8_t *loc, uint64_t loc_max) {
    switch (rtype) {
        case 0u:  /* R_ARM_NONE */
        case 40u: /* R_ARM_V4BX */
            return true;
        case 2u:  /* R_ARM_ABS32 */
        case 38u: /* R_ARM_TARGET1 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t add = has_addend ? A : (int64_t)(int32_t)pir_buf_read_u32(loc, false);
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + add), false);
            return true;
        }
        case 3u:  /* R_ARM_REL32 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t add = has_addend ? A : (int64_t)(int32_t)pir_buf_read_u32(loc, false);
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + add - (int64_t)P), false);
            return true;
        }
        case 10u: /* R_ARM_THM_CALL (Thumb BL / BLX) */
        case 30u: /* R_ARM_THM_JUMP24 (Thumb-2 B.W) */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint16_t hw1 = pir_buf_read_u16(loc, false);
            uint16_t hw2 = pir_buf_read_u16(loc + 2u, false);
            int64_t add = A;
            if (!has_addend) {
                uint32_t s_bit = (hw1 >> 10u) & 1u;
                uint32_t j1    = (hw2 >> 13u) & 1u;
                uint32_t j2    = (hw2 >> 11u) & 1u;
                uint32_t i1    = (~(j1 ^ s_bit)) & 1u;
                uint32_t i2    = (~(j2 ^ s_bit)) & 1u;
                uint32_t imm   = (s_bit << 24u) | (i1 << 23u) | (i2 << 22u)
                               | (((uint32_t)hw1 & 0x3FFu) << 12u)
                               | (((uint32_t)hw2 & 0x7FFu) << 1u);
                add = sign_ext(imm, 25u);
            }
            bool target_is_thumb = (S & 1u) != 0u;
            uint64_t target = S & ~UINT64_C(1);
            int64_t diff = (int64_t)target + add - (int64_t)P;
            if (rtype == 10u && !target_is_thumb && (hw2 & 0x1000u) != 0u) {
                /* Convert BL to BLX targeting ARM code (align P+4 down to 4) */
                hw2 &= (uint16_t)~0x1000u;
                diff = (int64_t)target + add - (int64_t)(P & ~UINT64_C(3));
            }
            if (!pir_ld_check_srange(ctx, obj, diff, 25u, 1u)) return false;
            uint32_t u = (uint32_t)diff;
            uint32_t s_bit = (u >> 24u) & 1u;
            uint32_t i1    = (u >> 23u) & 1u;
            uint32_t i2    = (u >> 22u) & 1u;
            uint32_t j1    = (~(i1 ^ s_bit)) & 1u;
            uint32_t j2    = (~(i2 ^ s_bit)) & 1u;
            hw1 = (uint16_t)((hw1 & 0xF800u) | (s_bit << 10u) | ((u >> 12u) & 0x3FFu));
            hw2 = (uint16_t)((hw2 & 0xD000u) | (j1 << 13u) | (j2 << 11u) | ((u >> 1u) & 0x7FFu));
            pir_buf_patch_u16(loc, hw1, false);
            pir_buf_patch_u16(loc + 2u, hw2, false);
            return true;
        }
        case 1u:  /* R_ARM_PC24 (ARMv4T/v5TE B / BL) */
        case 28u: /* R_ARM_CALL */
        case 29u: /* R_ARM_JUMP24 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, false);
            int64_t add = has_addend ? A : (sign_ext(insn & 0x00FFFFFFu, 24u) * 4);
            bool target_is_thumb = (S & 1u) != 0u;
            uint64_t target = S & ~UINT64_C(1);
            int64_t diff = (int64_t)target + add - (int64_t)P;
            if (rtype == 28u && target_is_thumb && (insn & 0xFF000000u) == 0xEB000000u) {
                /* BL -> BLX (imm) */
                if (!pir_ld_check_srange(ctx, obj, diff, 26u, 1u)) return false;
                uint32_t h = (uint32_t)((diff >> 1) & 1);
                insn = 0xFA000000u | (h << 24u) | ((uint32_t)(diff >> 2) & 0x00FFFFFFu);
            } else {
                if (!pir_ld_check_srange(ctx, obj, diff, 26u, 3u)) return false;
                insn = (insn & 0xFF000000u) | ((uint32_t)(diff >> 2) & 0x00FFFFFFu);
            }
            pir_buf_patch_u32(loc, insn, false);
            return true;
        }
        case 42u: /* R_ARM_PREL31 (31-bit PC-relative offset in .ARM.exidx) */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t orig = pir_buf_read_u32(loc, false);
            int64_t add = has_addend ? A : sign_ext(orig & 0x7FFFFFFFu, 31u);
            uint32_t val = (uint32_t)((int64_t)S + add - (int64_t)P);
            pir_buf_patch_u32(loc, (orig & 0x80000000u) | (val & 0x7FFFFFFFu), false);
            return true;
        }
        case 43u: /* R_ARM_MOVW_ABS_NC */
        case 44u: /* R_ARM_MOVT_ABS */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, false);
            int64_t add = A;
            if (!has_addend) {
                uint32_t imm = ((insn & 0xF0000u) >> 4u) | (insn & 0xFFFu);
                add = sign_ext(imm, 16u);
            }
            uint32_t val = (uint32_t)((int64_t)S + add);
            uint32_t imm16 = (rtype == 44u) ? (val >> 16u) : (val & 0xFFFFu);
            insn = (insn & 0xFFF0F000u) | ((imm16 & 0xF000u) << 4u) | (imm16 & 0xFFFu);
            pir_buf_patch_u32(loc, insn, false);
            return true;
        }
        case 47u: /* R_ARM_THM_MOVW_ABS_NC */
        case 48u: /* R_ARM_THM_MOVT_ABS */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint16_t hw1 = pir_buf_read_u16(loc, false);
            uint16_t hw2 = pir_buf_read_u16(loc + 2u, false);
            int64_t add = A;
            if (!has_addend) {
                uint32_t imm = (((uint32_t)hw1 & 0xFu) << 12u)
                             | ((((uint32_t)hw1 >> 10u) & 1u) << 11u)
                             | ((((uint32_t)hw2 >> 12u) & 7u) << 8u)
                             | ((uint32_t)hw2 & 0xFFu);
                add = sign_ext(imm, 16u);
            }
            uint32_t val = (uint32_t)((int64_t)S + add);
            uint32_t imm16 = (rtype == 48u) ? (val >> 16u) : (val & 0xFFFFu);
            hw1 = (uint16_t)((hw1 & 0xFBF0u) | (((imm16 >> 11u) & 1u) << 10u) | ((imm16 >> 12u) & 0xFu));
            hw2 = (uint16_t)((hw2 & 0x8F00u) | (((imm16 >> 8u) & 7u) << 12u) | (imm16 & 0xFFu));
            pir_buf_patch_u16(loc, hw1, false);
            pir_buf_patch_u16(loc + 2u, hw2, false);
            return true;
        }
        case 102u: /* R_ARM_THM_JUMP11 (16-bit Thumb B <label>) */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            uint16_t hw = pir_buf_read_u16(loc, false);
            int64_t add = has_addend ? A : (sign_ext((uint32_t)(hw & 0x07FFu), 11u) * 2);
            int64_t diff = (int64_t)(S & ~UINT64_C(1)) + add - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 12u, 1u)) return false;
            hw = (uint16_t)((hw & 0xF800u) | ((uint16_t)((uint32_t)(diff >> 1)) & 0x07FFu));
            pir_buf_patch_u16(loc, hw, false);
            return true;
        }
        case 103u: /* R_ARM_THM_JUMP8 (16-bit Thumb B<cc> <label>) */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            uint16_t hw = pir_buf_read_u16(loc, false);
            int64_t add = has_addend ? A : (sign_ext((uint32_t)(hw & 0x00FFu), 8u) * 2);
            int64_t diff = (int64_t)(S & ~UINT64_C(1)) + add - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 9u, 1u)) return false;
            hw = (uint16_t)((hw & 0xFF00u) | ((uint16_t)((uint32_t)(diff >> 1)) & 0x00FFu));
            pir_buf_patch_u16(loc, hw, false);
            return true;
        }
        case 108u: /* R_ARM_TLS_LE32 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t add = has_addend ? A : (int64_t)(int32_t)pir_buf_read_u32(loc, false);
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + add - (int64_t)TP), false);
            return true;
        }
        default:
            pir_ld_error(ctx, "unsupported ARM32/Thumb reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- PowerPC 32 & 64 (EM_PPC = 20, EM_PPC64 = 21) ---- */
static uint16_t ppc_ha(uint64_t v) { return (uint16_t)((v + 0x8000u) >> 16u); }

static bool reloc_ppc(PirLdCtx *ctx, const PirLdObj *obj, bool is_64, bool be,
                      uint32_t rtype, uint64_t S, uint64_t P, int64_t A,
                      uint64_t TP, uint64_t TOC, uint8_t *loc, uint64_t loc_max) {
    uint64_t SA = (uint64_t)((int64_t)S + A);
    switch (rtype) {
        case 0u: return true;
        case 1u: /* R_PPC_ADDR32 / R_PPC64_ADDR32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)SA, be);
            return true;
        case 3u: /* R_PPC_ADDR16 */
        case 4u: /* R_PPC_ADDR16_LO */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)SA, be);
            return true;
        case 5u: /* R_PPC_ADDR16_HI */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)(SA >> 16u), be);
            return true;
        case 6u: /* R_PPC_ADDR16_HA */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, ppc_ha(SA), be);
            return true;
        case 10u: /* R_PPC_REL24 / R_PPC64_REL24 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff_s = (int64_t)SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff_s, 26u, 3u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, be);
            uint32_t diff = (uint32_t)diff_s;
            insn = (insn & 0xFC000003u) | (diff & 0x03FFFFFCu);
            pir_buf_patch_u32(loc, insn, be);
            return true;
        }
        case 11u: /* R_PPC_REL14 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff_s = (int64_t)SA - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff_s, 16u, 3u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, be);
            uint32_t diff = (uint32_t)diff_s;
            insn = (insn & 0xFFFF0003u) | (diff & 0x0000FFFCu);
            pir_buf_patch_u32(loc, insn, be);
            return true;
        }
        case 26u: /* R_PPC_REL32 / R_PPC64_REL32 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff_s = (int64_t)SA - (int64_t)P;
            if (is_64 && !pir_ld_check_srange(ctx, obj, diff_s, 32u, 0u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)diff_s, be);
            return true;
        }
        case 38u: /* R_PPC64_ADDR64 */
            if (!is_64 || !need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, SA, be);
            return true;
        case 47u: /* R_PPC64_TOC16 */
        case 48u: /* R_PPC64_TOC16_LO */
        case 63u: /* R_PPC64_TOC16_DS */
        case 64u: /* R_PPC64_TOC16_LO_DS */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            uint16_t v = (uint16_t)((int64_t)SA - (int64_t)TOC);
            if (rtype == 63u || rtype == 64u) {
                uint16_t cur = pir_buf_read_u16(loc, be);
                v = (uint16_t)((cur & 3u) | (v & 0xFFFCu));
            }
            pir_buf_patch_u16(loc, v, be);
            return true;
        }
        case 49u: /* R_PPC64_TOC16_HI */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)(((uint64_t)((int64_t)SA - (int64_t)TOC)) >> 16u), be);
            return true;
        case 50u: /* R_PPC64_TOC16_HA */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, ppc_ha((uint64_t)((int64_t)SA - (int64_t)TOC)), be);
            return true;
        case 51u: /* R_PPC64_TOC */
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, TOC, be);
            return true;
        case 69u: /* R_PPC_TPREL16 */
        case 70u: /* R_PPC_TPREL16_LO / R_PPC64_TPREL16_LO */
        case 95u: /* R_PPC64_TPREL16_DS */
        case 96u: /* R_PPC64_TPREL16_LO_DS */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            uint16_t v = (uint16_t)((int64_t)SA - (int64_t)TP);
            if (rtype == 95u || rtype == 96u) {
                uint16_t cur = pir_buf_read_u16(loc, be);
                v = (uint16_t)((cur & 3u) | (v & 0xFFFCu));
            }
            pir_buf_patch_u16(loc, v, be);
            return true;
        }
        case 71u: /* R_PPC_TPREL16_HI */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)(((uint64_t)((int64_t)SA - (int64_t)TP)) >> 16u), be);
            return true;
        case 72u: /* R_PPC_TPREL16_HA / R_PPC64_TPREL16_HA */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, ppc_ha((uint64_t)((int64_t)SA - (int64_t)TP)), be);
            return true;
        case 249u: /* R_PPC64_REL16 */
        case 250u: /* R_PPC64_REL16_LO */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)((int64_t)SA - (int64_t)P), be);
            return true;
        case 251u: /* R_PPC64_REL16_HI */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)(((uint64_t)((int64_t)SA - (int64_t)P)) >> 16u), be);
            return true;
        case 252u: /* R_PPC64_REL16_HA */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, ppc_ha((uint64_t)((int64_t)SA - (int64_t)P)), be);
            return true;
        default:
            pir_ld_error(ctx, "unsupported PowerPC reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- MIPS 32 & 64 (EM_MIPS = 8) ---- */
static bool reloc_mips(PirLdCtx *ctx, const PirLdObj *obj, bool be, bool has_addend,
                       uint32_t rtype, uint64_t S, uint64_t P, int64_t A,
                       uint64_t TP, uint64_t GP, uint8_t *loc, uint64_t loc_max) {
    switch (rtype) {
        case 0u: return true; /* R_MIPS_NONE */
        case 2u: /* R_MIPS_32 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t add = has_addend ? A : (int64_t)(int32_t)pir_buf_read_u32(loc, be);
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + add), be);
            return true;
        }
        case 4u: /* R_MIPS_26 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, be);
            int64_t add = has_addend ? A : (int64_t)((insn & 0x03FFFFFFu) << 2u);
            uint32_t targ = (uint32_t)((int64_t)S + add);
            insn = (insn & 0xFC000000u) | ((targ >> 2u) & 0x03FFFFFFu);
            pir_buf_patch_u32(loc, insn, be);
            return true;
        }
        case 5u: /* R_MIPS_HI16 (caller passes combined AHL in A for SHT_REL) */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, be);
            uint64_t val = (uint64_t)((int64_t)S + A);
            uint32_t hi = (uint32_t)((val + 0x8000u) >> 16u) & 0xFFFFu;
            pir_buf_patch_u32(loc, (insn & 0xFFFF0000u) | hi, be);
            return true;
        }
        case 6u: /* R_MIPS_LO16 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, be);
            int64_t add = has_addend ? A : (int64_t)(int16_t)(insn & 0xFFFFu);
            uint32_t lo = (uint32_t)((int64_t)S + add) & 0xFFFFu;
            pir_buf_patch_u32(loc, (insn & 0xFFFF0000u) | lo, be);
            return true;
        }
        case 7u: /* R_MIPS_GPREL16 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, be);
            int64_t add = has_addend ? A : (int64_t)(int16_t)(insn & 0xFFFFu);
            uint32_t v = (uint32_t)((int64_t)S + add - (int64_t)GP) & 0xFFFFu;
            pir_buf_patch_u32(loc, (insn & 0xFFFF0000u) | v, be);
            return true;
        }
        case 10u: /* R_MIPS_PC16 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, be);
            int64_t add = has_addend ? A : ((int64_t)(int16_t)(insn & 0xFFFFu) * 4);
            int64_t diff = (int64_t)S + add - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 18u, 3u)) return false;
            uint32_t v = (uint32_t)(diff >> 2) & 0xFFFFu;
            pir_buf_patch_u32(loc, (insn & 0xFFFF0000u) | v, be);
            return true;
        }
        case 18u: /* R_MIPS_64 */ {
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            int64_t add = has_addend ? A : (int64_t)pir_buf_read_u64(loc, be);
            pir_buf_patch_u64(loc, (uint64_t)((int64_t)S + add), be);
            return true;
        }
        case 28u: /* R_MIPS_HIGHER */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, be);
            uint64_t val = (uint64_t)((int64_t)S + A);
            uint32_t v = (uint32_t)((val + UINT64_C(0x80008000)) >> 32u) & 0xFFFFu;
            pir_buf_patch_u32(loc, (insn & 0xFFFF0000u) | v, be);
            return true;
        }
        case 29u: /* R_MIPS_HIGHEST */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, be);
            uint64_t val = (uint64_t)((int64_t)S + A);
            uint32_t v = (uint32_t)((val + UINT64_C(0x800080008000)) >> 48u) & 0xFFFFu;
            pir_buf_patch_u32(loc, (insn & 0xFFFF0000u) | v, be);
            return true;
        }
        case 49u: /* R_MIPS_TLS_TPREL_HI16 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, be);
            int64_t add = has_addend ? A : (int64_t)(int16_t)(insn & 0xFFFFu);
            uint64_t tp = (uint64_t)((int64_t)S + add - (int64_t)TP);
            pir_buf_patch_u32(loc, (insn & 0xFFFF0000u) | ((uint32_t)((tp + 0x8000u) >> 16u) & 0xFFFFu), be);
            return true;
        }
        case 50u: /* R_MIPS_TLS_TPREL_LO16 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, be);
            int64_t add = has_addend ? A : (int64_t)(int16_t)(insn & 0xFFFFu);
            uint64_t tp = (uint64_t)((int64_t)S + add - (int64_t)TP);
            pir_buf_patch_u32(loc, (insn & 0xFFFF0000u) | ((uint32_t)tp & 0xFFFFu), be);
            return true;
        }
        case 248u: /* R_MIPS_PC32 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t add = has_addend ? A : (int64_t)(int32_t)pir_buf_read_u32(loc, be);
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + add - (int64_t)P), be);
            return true;
        }
        default:
            pir_ld_error(ctx, "unsupported MIPS reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- SPARC 32 & 64 (EM_SPARC = 2, EM_SPARCV9 = 43) ---- */
static bool reloc_sparc(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                        uint64_t S, uint64_t P, int64_t A, uint64_t TP,
                        uint8_t *loc, uint64_t loc_max) {
    uint64_t val = (uint64_t)((int64_t)S + A);
    switch (rtype) {
        case 0u: return true;
        case 1u: /* R_SPARC_8 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)val;
            return true;
        case 2u:  /* R_SPARC_16 */
        case 55u: /* R_SPARC_UA16 */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)val, true);
            return true;
        case 3u:  /* R_SPARC_32 */
        case 23u: /* R_SPARC_UA32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)val, true);
            return true;
        case 6u:  /* R_SPARC_DISP32 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)val - (int64_t)P;
            if (ctx->is_64 && !pir_ld_check_srange(ctx, obj, diff, 32u, 0u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)diff, true);
            return true;
        }
        case 7u:  /* R_SPARC_WDISP30 */
        case 18u: /* R_SPARC_WPLT30 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)val - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, ctx->is_64 ? 32u : 0u, 3u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            uint32_t disp = (uint32_t)(diff >> 2);
            pir_buf_patch_u32(loc, (insn & 0xC0000000u) | (disp & 0x3FFFFFFFu), true);
            return true;
        }
        case 8u:  /* R_SPARC_WDISP22 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)val - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 24u, 3u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            uint32_t disp = (uint32_t)(diff >> 2);
            pir_buf_patch_u32(loc, (insn & 0xFFC00000u) | (disp & 0x003FFFFFu), true);
            return true;
        }
        case 9u:  /* R_SPARC_HI22 */
        case 36u: /* R_SPARC_LM22 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            pir_buf_patch_u32(loc, (insn & 0xFFC00000u) | ((uint32_t)(val >> 10u) & 0x003FFFFFu), true);
            return true;
        }
        case 10u: /* R_SPARC_22 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            pir_buf_patch_u32(loc, (insn & 0xFFC00000u) | ((uint32_t)val & 0x003FFFFFu), true);
            return true;
        }
        case 11u: /* R_SPARC_13 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            pir_buf_patch_u32(loc, (insn & 0xFFFFE000u) | ((uint32_t)val & 0x00001FFFu), true);
            return true;
        }
        case 12u: /* R_SPARC_LO10 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            pir_buf_patch_u32(loc, (insn & 0xFFFFFC00u) | ((uint32_t)val & 0x000003FFu), true);
            return true;
        }
        case 16u: /* R_SPARC_PC10 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            uint64_t diff = (uint64_t)((int64_t)val - (int64_t)P);
            pir_buf_patch_u32(loc, (insn & 0xFFFFFC00u) | ((uint32_t)diff & 0x000003FFu), true);
            return true;
        }
        case 17u: /* R_SPARC_PC22 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            uint64_t diff = (uint64_t)((int64_t)val - (int64_t)P);
            pir_buf_patch_u32(loc, (insn & 0xFFC00000u) | ((uint32_t)(diff >> 10u) & 0x003FFFFFu), true);
            return true;
        }
        case 32u: /* R_SPARC_64 */
        case 54u: /* R_SPARC_UA64 */
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, val, true);
            return true;
        case 34u: /* R_SPARC_HH22 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            pir_buf_patch_u32(loc, (insn & 0xFFC00000u) | ((uint32_t)(val >> 42u) & 0x003FFFFFu), true);
            return true;
        }
        case 35u: /* R_SPARC_HM10 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            pir_buf_patch_u32(loc, (insn & 0xFFFFFC00u) | ((uint32_t)(val >> 32u) & 0x000003FFu), true);
            return true;
        }
        case 40u: /* R_SPARC_WDISP16 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)val - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 18u, 3u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            uint32_t disp = (uint32_t)(diff >> 2);
            pir_buf_patch_u32(loc, (insn & 0xFFCFC000u) | (((disp >> 14u) & 3u) << 20u) | (disp & 0x3FFFu), true);
            return true;
        }
        case 41u: /* R_SPARC_WDISP19 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)val - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 21u, 3u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            uint32_t disp = (uint32_t)(diff >> 2);
            pir_buf_patch_u32(loc, (insn & 0xFFF80000u) | (disp & 0x0007FFFFu), true);
            return true;
        }
        case 46u: /* R_SPARC_DISP64 */
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, (uint64_t)((int64_t)val - (int64_t)P), true);
            return true;
        case 48u: /* R_SPARC_HIX22 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            pir_buf_patch_u32(loc, (insn & 0xFFC00000u) | ((uint32_t)((~val) >> 10u) & 0x003FFFFFu), true);
            return true;
        }
        case 49u: /* R_SPARC_LOX10 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            pir_buf_patch_u32(loc, (insn & 0xFFFFE000u) | 0x1C00u | ((uint32_t)val & 0x000003FFu), true);
            return true;
        }
        case 50u: /* R_SPARC_H44 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            pir_buf_patch_u32(loc, (insn & 0xFFC00000u) | ((uint32_t)(val >> 22u) & 0x003FFFFFu), true);
            return true;
        }
        case 51u: /* R_SPARC_M44 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            pir_buf_patch_u32(loc, (insn & 0xFFFFFC00u) | ((uint32_t)(val >> 12u) & 0x000003FFu), true);
            return true;
        }
        case 52u: /* R_SPARC_L44 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t insn = pir_buf_read_u32(loc, true);
            pir_buf_patch_u32(loc, (insn & 0xFFFFF000u) | ((uint32_t)val & 0x00000FFFu), true);
            return true;
        }
        case 72u: /* R_SPARC_TLS_LE_HIX22 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint64_t tpoff = (uint64_t)((int64_t)val - (int64_t)TP);
            uint32_t insn = pir_buf_read_u32(loc, true);
            pir_buf_patch_u32(loc, (insn & 0xFFC00000u) | ((uint32_t)((~tpoff) >> 10u) & 0x003FFFFFu), true);
            return true;
        }
        case 73u: /* R_SPARC_TLS_LE_LOX10 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint64_t tpoff = (uint64_t)((int64_t)val - (int64_t)TP);
            uint32_t insn = pir_buf_read_u32(loc, true);
            pir_buf_patch_u32(loc, (insn & 0xFFFFE000u) | 0x1C00u | ((uint32_t)tpoff & 0x000003FFu), true);
            return true;
        }
        default:
            pir_ld_error(ctx, "unsupported SPARC reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- IBM s390x (EM_S390 = 22) ---- */
static bool reloc_s390x(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                        uint64_t S, uint64_t P, int64_t A, uint64_t TP,
                        uint8_t *loc, uint64_t loc_max) {
    switch (rtype) {
        case 0u: return true;
        case 3u: /* R_390_16 */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)((int64_t)S + A), true);
            return true;
        case 4u: /* R_390_32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + A), true);
            return true;
        case 5u: /* R_390_PC32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + A - (int64_t)P), true);
            return true;
        case 16u: /* R_390_PC16 */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)((int64_t)S + A - (int64_t)P), true);
            return true;
        case 17u: /* R_390_PC16DBL */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            int64_t diff = (int64_t)S + A - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 17u, 1u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)(diff >> 1), true);
            return true;
        }
        case 19u: /* R_390_PC32DBL */
        case 20u: /* R_390_PLT32DBL */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff = (int64_t)S + A - (int64_t)P;
            if (!pir_ld_check_srange(ctx, obj, diff, 33u, 1u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)(diff >> 1), true);
            return true;
        }
        case 22u: /* R_390_64 */
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, (uint64_t)((int64_t)S + A), true);
            return true;
        case 23u: /* R_390_PC64 */
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, (uint64_t)((int64_t)S + A - (int64_t)P), true);
            return true;
        case 51u: /* R_390_TLS_LE64 */
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            pir_buf_patch_u64(loc, (uint64_t)((int64_t)S + A - (int64_t)TP), true);
            return true;
        default:
            pir_ld_error(ctx, "unsupported s390x reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- Motorola 68000 (EM_68K = 4) ---- */
static bool reloc_m68k(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                       uint64_t S, uint64_t P, int64_t A, uint64_t TP,
                       uint8_t *loc, uint64_t loc_max) {
    switch (rtype) {
        case 0u: return true;
        case 1u: /* R_68K_32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + A), true);
            return true;
        case 2u: /* R_68K_16 */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)((int64_t)S + A), true);
            return true;
        case 4u: /* R_68K_PC32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + A - (int64_t)P), true);
            return true;
        case 5u: /* R_68K_PC16 */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)((int64_t)S + A - (int64_t)P), true);
            return true;
        case 37u: /* R_68K_TLS_LE32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)S + A - (int64_t)TP), true);
            return true;
        default:
            pir_ld_error(ctx, "unsupported m68k reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- AVR (EM_AVR = 83) ---- */
static void avr_patch_ldi(uint8_t *loc, uint8_t k) {
    uint16_t insn = pir_buf_read_u16(loc, false);
    insn = (uint16_t)((insn & 0xF0F0u) | (((uint16_t)k & 0xF0u) << 4u) | ((uint16_t)k & 0x0Fu));
    pir_buf_patch_u16(loc, insn, false);
}

static bool reloc_avr(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                      uint64_t S, uint64_t P, int64_t A, uint8_t *loc, uint64_t loc_max) {
    uint64_t SA = (uint64_t)((int64_t)S + A);
    switch (rtype) {
        case 0u: return true;
        case 1u: /* R_AVR_32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)SA, false);
            return true;
        case 2u: /* R_AVR_7_PCREL */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            int64_t diff = ((int64_t)SA - (int64_t)P) - 2;
            if (!pir_ld_check_srange(ctx, obj, diff, 8u, 1u)) return false;
            uint16_t insn = pir_buf_read_u16(loc, false);
            int64_t off = diff >> 1;
            pir_buf_patch_u16(loc, (uint16_t)((insn & 0xFC07u) | (((uint16_t)off & 0x7Fu) << 3u)), false);
            return true;
        }
        case 3u: /* R_AVR_13_PCREL */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            int64_t diff = ((int64_t)SA - (int64_t)P) - 2;
            if (!pir_ld_check_srange(ctx, obj, diff, 13u, 1u)) return false;
            uint16_t insn = pir_buf_read_u16(loc, false);
            int64_t off = diff >> 1;
            pir_buf_patch_u16(loc, (uint16_t)((insn & 0xF000u) | ((uint16_t)off & 0x0FFFu)), false);
            return true;
        }
        case 4u: /* R_AVR_16 */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)SA, false);
            return true;
        case 5u: /* R_AVR_16_PM */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)(SA >> 1u), false);
            return true;
        case 6u: /* R_AVR_LO8_LDI */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            avr_patch_ldi(loc, (uint8_t)(SA & 0xFFu));
            return true;
        case 7u: /* R_AVR_HI8_LDI */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            avr_patch_ldi(loc, (uint8_t)((SA >> 8u) & 0xFFu));
            return true;
        case 8u: /* R_AVR_HH8_LDI */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            avr_patch_ldi(loc, (uint8_t)((SA >> 16u) & 0xFFu));
            return true;
        case 9u: /* R_AVR_LO8_LDI_NEG */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            avr_patch_ldi(loc, (uint8_t)((uint64_t)(-(int64_t)SA) & 0xFFu));
            return true;
        case 10u: /* R_AVR_HI8_LDI_NEG */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            avr_patch_ldi(loc, (uint8_t)(((uint64_t)(-(int64_t)SA) >> 8u) & 0xFFu));
            return true;
        case 12u: /* R_AVR_LO8_LDI_PM */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            avr_patch_ldi(loc, (uint8_t)((SA >> 1u) & 0xFFu));
            return true;
        case 13u: /* R_AVR_HI8_LDI_PM */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            avr_patch_ldi(loc, (uint8_t)((SA >> 9u) & 0xFFu));
            return true;
        case 18u: /* R_AVR_CALL (22-bit word address in 32-bit CALL/JMP) */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint16_t hw1 = pir_buf_read_u16(loc, false);
            uint32_t w = (uint32_t)(SA >> 1u);
            hw1 = (uint16_t)((hw1 & 0xFE0Eu) | (((w >> 17u) & 0x1Fu) << 4u) | ((w >> 16u) & 1u));
            pir_buf_patch_u16(loc, hw1, false);
            pir_buf_patch_u16(loc + 2u, (uint16_t)(w & 0xFFFFu), false);
            return true;
        }
        case 36u: /* R_AVR_32_PCREL */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)SA - (int64_t)P), false);
            return true;
        default:
            pir_ld_error(ctx, "unsupported AVR reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- MSP430 (EM_MSP430 = 105) ---- */
static bool reloc_msp430(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                         uint64_t S, uint64_t P, int64_t A, uint8_t *loc, uint64_t loc_max) {
    uint64_t SA = (uint64_t)((int64_t)S + A);
    switch (rtype) {
        case 0u: return true;
        case 1u: /* R_MSP430_32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)SA, false);
            return true;
        case 2u: /* R_MSP430_10_PCREL */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            int64_t diff = ((int64_t)SA - (int64_t)P) - 2;
            if (!pir_ld_check_srange(ctx, obj, diff, 11u, 1u)) return false;
            uint16_t insn = pir_buf_read_u16(loc, false);
            int64_t off = diff >> 1;
            pir_buf_patch_u16(loc, (uint16_t)((insn & 0xFC00u) | ((uint16_t)off & 0x03FFu)), false);
            return true;
        }
        case 3u: /* R_MSP430_16 */
        case 5u: /* R_MSP430_16_BYTE */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)SA, false);
            return true;
        case 4u: /* R_MSP430_16_PCREL */
        case 6u: /* R_MSP430_16_PCREL_BYTE */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)((int64_t)SA - (int64_t)P), false);
            return true;
        default:
            pir_ld_error(ctx, "unsupported MSP430 reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- Xtensa (EM_XTENSA = 94) ---- */
static bool reloc_xtensa(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                         uint64_t S, uint64_t P, int64_t A, uint8_t *loc, uint64_t loc_max) {
    uint64_t SA = (uint64_t)((int64_t)S + A);
    switch (rtype) {
        case 0u: return true;
        case 1u: /* R_XTENSA_32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)SA, false);
            return true;
        case 14u: /* R_XTENSA_32_PCREL */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)((int64_t)SA - (int64_t)P), false);
            return true;
        case 20u: /* R_XTENSA_SLOT0_OP (CALL0 / J / L32R) */ {
            if (!need_bytes(ctx, obj, loc_max, 3u)) return false;
            uint32_t insn = (uint32_t)loc[0] | ((uint32_t)loc[1] << 8u) | ((uint32_t)loc[2] << 16u);
            uint32_t op0 = insn & 0xFu;
            if (op0 == 5u) {
                /* CALL0: target = ((P & ~3) + 4) + (imm18 << 2) */
                int64_t base = (int64_t)((P + 4u) & ~UINT64_C(3));
                uint32_t imm18 = (uint32_t)(((int64_t)SA - base) >> 2) & 0x3FFFFu;
                insn = (insn & 0x3Fu) | (imm18 << 6u);
            } else if (op0 == 6u && ((insn >> 4u) & 3u) == 0u) {
                /* J: target = P + 4 + imm18 */
                uint32_t imm18 = (uint32_t)((int64_t)SA - (int64_t)(P + 4u)) & 0x3FFFFu;
                insn = (insn & 0x3Fu) | (imm18 << 6u);
            } else if (op0 == 1u) {
                /* L32R: target = ((P + 3) & ~3) + (sign_ext(imm16) << 2) */
                int64_t base = (int64_t)((P + 3u) & ~UINT64_C(3));
                uint32_t imm16 = (uint32_t)(((int64_t)SA - base) >> 2) & 0xFFFFu;
                insn = (insn & 0xFFu) | (imm16 << 8u);
            }
            loc[0] = (uint8_t)(insn & 0xFFu);
            loc[1] = (uint8_t)((insn >> 8u) & 0xFFu);
            loc[2] = (uint8_t)((insn >> 16u) & 0xFFu);
            return true;
        }
        default:
            pir_ld_error(ctx, "unsupported Xtensa reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- PIC18 & PIC16 (EM_MCHP_PIC = 204) ---- */
static bool reloc_pic(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                      uint64_t S, int64_t A, uint8_t *loc, uint64_t loc_max) {
    uint64_t SA = (uint64_t)((int64_t)S + A);
    switch (rtype) {
        case 0u: return true;
        case 1u: /* ABS32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)SA, false);
            return true;
        case 2u: /* ABS16 */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)SA, false);
            return true;
        case 10u: /* R_PIC18_CALL20 */
        case 11u: /* R_PIC18_GOTO20 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t w = (uint32_t)(SA >> 1u);
            uint16_t hw1 = pir_buf_read_u16(loc, false);
            uint16_t hw2 = pir_buf_read_u16(loc + 2u, false);
            hw1 = (uint16_t)((hw1 & 0xFF00u) | (w & 0xFFu));
            hw2 = (uint16_t)((hw2 & 0xF000u) | ((w >> 8u) & 0xFFFu));
            pir_buf_patch_u16(loc, hw1, false);
            pir_buf_patch_u16(loc + 2u, hw2, false);
            return true;
        }
        case 12u: /* R_PIC18_LO8 */
        case 23u: /* R_PIC16_LO8 */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            uint16_t hw = pir_buf_read_u16(loc, false);
            pir_buf_patch_u16(loc, (uint16_t)((hw & 0xFF00u) | (SA & 0xFFu)), false);
            return true;
        }
        case 13u: /* R_PIC18_HI8 */
        case 24u: /* R_PIC16_HI8 */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            uint16_t hw = pir_buf_read_u16(loc, false);
            pir_buf_patch_u16(loc, (uint16_t)((hw & 0xFF00u) | ((SA >> 8u) & 0xFFu)), false);
            return true;
        }
        case 14u: /* R_PIC18_LFSR12 */ {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint16_t hw1 = pir_buf_read_u16(loc, false);
            uint16_t hw2 = pir_buf_read_u16(loc + 2u, false);
            hw1 = (uint16_t)((hw1 & 0xFFF0u) | ((SA >> 8u) & 0xFu));
            hw2 = (uint16_t)((hw2 & 0xFF00u) | (SA & 0xFFu));
            pir_buf_patch_u16(loc, hw1, false);
            pir_buf_patch_u16(loc + 2u, hw2, false);
            return true;
        }
        case 20u: /* R_PIC16_CALL11 */
        case 21u: /* R_PIC16_GOTO11 */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            uint16_t hw = pir_buf_read_u16(loc, false);
            uint32_t w = (uint32_t)(SA >> 1u);
            pir_buf_patch_u16(loc, (uint16_t)((hw & 0xF800u) | (w & 0x07FFu)), false);
            return true;
        }
        case 22u: /* R_PIC16_MOVLP */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            uint16_t hw = pir_buf_read_u16(loc, false);
            uint32_t w = (uint32_t)(SA >> 1u);
            pir_buf_patch_u16(loc, (uint16_t)((hw & 0xFF80u) | ((w >> 8u) & 0x7Fu)), false);
            return true;
        }
        default:
            pir_ld_error(ctx, "unsupported PIC reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- Intel 8051 (EM_8051 = 165) ---- */
static bool reloc_i8051(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                        uint64_t S, int64_t A, uint8_t *loc, uint64_t loc_max) {
    uint64_t SA = (uint64_t)((int64_t)S + A);
    switch (rtype) {
        case 0u: return true;
        case 1u: /* ABS32 */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)SA, false);
            return true;
        case 2u: /* ABS16 LE */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)SA, false);
            return true;
        case 10u: /* R_8051_16_BE */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)SA, true);
            return true;
        case 11u: /* R_8051_LO8 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)(SA & 0xFFu);
            return true;
        case 12u: /* R_8051_HI8 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)((SA >> 8u) & 0xFFu);
            return true;
        default:
            pir_ld_error(ctx, "unsupported 8051 reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- STMicroelectronics STM8 (EM_STM8 = 186, Big-Endian) ---- */
static bool reloc_stm8(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                       uint64_t S, uint64_t P, int64_t A, uint8_t *loc, uint64_t loc_max) {
    uint64_t SA = (uint64_t)((int64_t)S + A);
    switch (rtype) {
        case 0u: /* R_STM8_NONE */
            return true;
        case 1u: /* R_STM8_8 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)(SA & 0xFFu);
            return true;
        case 2u: /* R_STM8_16 (big-endian) */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)SA, true);
            return true;
        case 3u: /* R_STM8_24 (big-endian) */
            if (!need_bytes(ctx, obj, loc_max, 3u)) return false;
            loc[0] = (uint8_t)((SA >> 16u) & 0xFFu);
            loc[1] = (uint8_t)((SA >> 8u)  & 0xFFu);
            loc[2] = (uint8_t)(SA & 0xFFu);
            return true;
        case 4u: /* R_STM8_32 (big-endian) */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)SA, true);
            return true;
        case 7u: /* R_STM8_PCREL8 */ {
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            int64_t rel = (int64_t)SA - (int64_t)(P + 1u);
            if (rel < -128 || rel > 127) {
                pir_ld_error(ctx, "STM8 PCREL8 out of range (%" PRId64 ") in '%s'", rel, obj->path);
                return false;
            }
            loc[0] = (uint8_t)(int8_t)rel;
            return true;
        }
        default:
            pir_ld_error(ctx, "unsupported STM8 reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- Zilog Z80 (EM_Z80 = 220) ---- */
static bool reloc_z80(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                      uint64_t S, uint64_t P, int64_t A, uint8_t *loc, uint64_t loc_max) {
    uint64_t SA = (uint64_t)((int64_t)S + A);
    switch (rtype) {
        case 0u: return true; /* R_Z80_NONE */
        case 1u: /* R_Z80_8 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)(SA & 0xFFu);
            return true;
        case 2u: /* R_Z80_8_DIS */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)(SA & 0xFFu);
            return true;
        case 3u: /* R_Z80_8_PCREL */ {
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            int64_t d = (int64_t)SA - (int64_t)(P + 1u);
            if (d < -128 || d > 127) {
                pir_ld_error(ctx, "R_Z80_8_PCREL overflow (%lld) in '%s'",
                             (long long)d, obj->path);
                return false;
            }
            loc[0] = (uint8_t)(int8_t)d;
            return true;
        }
        case 4u: /* R_Z80_16 (LE) */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)SA, false);
            return true;
        case 6u: /* R_Z80_32 (LE) */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)SA, false);
            return true;
        case 7u: /* R_Z80_BYTE0 (LO8) */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)(SA & 0xFFu);
            return true;
        case 8u: /* R_Z80_BYTE1 (HI8) */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)((SA >> 8u) & 0xFFu);
            return true;
        default:
            pir_ld_error(ctx, "unsupported Z80 reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- MOS 6502 / 65C02 / 65816 (EM_MOS = 6502) ---- */
static bool reloc_mos65(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                        uint64_t S, uint64_t P, int64_t A, uint8_t *loc, uint64_t loc_max) {
    uint64_t SA = (uint64_t)((int64_t)S + A);
    switch (rtype) {
        case 0u: return true; /* R_MOS_NONE */
        case 1u: /* R_MOS_IMM8 / ADDR8 */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)(SA & 0xFFu);
            return true;
        case 2u: /* R_MOS_ADDR16 (LE) */
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)SA, false);
            return true;
        case 3u: /* R_MOS_ADDR16_LO */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)(SA & 0xFFu);
            return true;
        case 4u: /* R_MOS_ADDR16_HI */
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            loc[0] = (uint8_t)((SA >> 8u) & 0xFFu);
            return true;
        case 5u: /* R_MOS_ABS32 (LE) */
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)SA, false);
            return true;
        case 6u: /* R_MOS_PCREL_8 */ {
            if (!need_bytes(ctx, obj, loc_max, 1u)) return false;
            int64_t d = (int64_t)SA - (int64_t)(P + 1u);
            if (d < -128 || d > 127) {
                pir_ld_error(ctx, "R_MOS_PCREL_8 overflow (%lld) in '%s'",
                             (long long)d, obj->path);
                return false;
            }
            loc[0] = (uint8_t)(int8_t)d;
            return true;
        }
        case 7u: /* R_MOS_PCREL_16 */ {
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            int64_t d = (int64_t)SA - (int64_t)(P + 2u);
            if (d < -32768 || d > 32767) {
                pir_ld_error(ctx, "R_MOS_PCREL_16 overflow (%lld) in '%s'",
                             (long long)d, obj->path);
                return false;
            }
            pir_buf_patch_u16(loc, (uint16_t)(int16_t)d, false);
            return true;
        }
        default:
            pir_ld_error(ctx, "unsupported MOS 65xx reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* ---- Microchip PIC24 / dsPIC (EM_DSPIC = 118) ---- */
static bool reloc_pic24(PirLdCtx *ctx, const PirLdObj *obj, uint32_t rtype,
                        uint64_t S, uint64_t P, int64_t A, uint8_t *loc, uint64_t loc_max) {
    uint64_t SA = (uint64_t)((int64_t)S + A);
    switch (rtype) {
        case R_DSPIC_NONE: return true;
        case R_DSPIC_32:
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            pir_buf_patch_u32(loc, (uint32_t)SA, false);
            return true;
        case R_DSPIC_16:
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)(SA & 0xFFFFu), false);
            return true;
        case R_DSPIC_16_PM:
            if (!need_bytes(ctx, obj, loc_max, 2u)) return false;
            pir_buf_patch_u16(loc, (uint16_t)((SA >> 1u) & 0xFFFFu), false);
            return true;
        case R_DSPIC_MOV_IMM16:
        case R_DSPIC_MOV_IMM16_PM: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t val = (rtype == R_DSPIC_MOV_IMM16_PM)
                           ? (uint32_t)((SA >> 1u) & 0xFFFFu)
                           : (uint32_t)(SA & 0xFFFFu);
            uint32_t iw = pir_buf_read_u32(loc, false);
            iw = (iw & 0xFFF0000Fu) | ((val & 0xFFFFu) << 4u);
            pir_buf_patch_u32(loc, iw, false);
            return true;
        }
        case R_DSPIC_CALL23: {
            if (!need_bytes(ctx, obj, loc_max, 8u)) return false;
            uint32_t pc = (uint32_t)(SA >> 1u);
            uint32_t w0 = pir_buf_read_u32(loc, false);
            uint32_t w1 = pir_buf_read_u32(loc + 4u, false);
            w0 = (w0 & 0xFFFF0000u) | (pc & 0xFFFEu);
            w1 = (w1 & 0xFFFFFF80u) | ((pc >> 16u) & 0x7Fu);
            pir_buf_patch_u32(loc, w0, false);
            pir_buf_patch_u32(loc + 4u, w1, false);
            return true;
        }
        case R_DSPIC_PCREL16: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            int64_t diff_bytes = (int64_t)SA - (int64_t)(P + 4u);
            int64_t disp = diff_bytes / 4;
            if (disp < -32768 || disp > 32767) {
                pir_ld_error(ctx, "R_DSPIC_PCREL16 overflow (%lld) in '%s'",
                             (long long)disp, obj->path);
                return false;
            }
            uint32_t iw = pir_buf_read_u32(loc, false);
            iw = (iw & 0xFFFF0000u) | ((uint32_t)(uint16_t)(int16_t)disp);
            pir_buf_patch_u32(loc, iw, false);
            return true;
        }
        case R_DSPIC_FILE13: {
            if (!need_bytes(ctx, obj, loc_max, 4u)) return false;
            uint32_t iw = pir_buf_read_u32(loc, false);
            iw = (iw & 0xFFFFE000u) | (uint32_t)(SA & 0x1FFFu);
            pir_buf_patch_u32(loc, iw, false);
            return true;
        }
        default:
            pir_ld_error(ctx, "unsupported PIC24/dsPIC reloc %u in '%s'", rtype, obj->path);
            return false;
    }
}

/* =========================================================================
 * Unified ELF Relocation Dispatch
 * ========================================================================= */

bool pir_ld_elf_apply_reloc(PirLdCtx *ctx, const PirLdObj *obj, const PirLdInSec *ts,
                            const PirLdReloc *r, uint64_t S, uint64_t P, int64_t A,
                            uint64_t G, uint64_t GOT, uint64_t TP, uint64_t GP,
                            uint64_t TOC, uint64_t TLS_BASE, uint64_t TLS_SIZE,
                            uint8_t *loc, uint64_t loc_max) {
    (void)ts; (void)TLS_BASE; (void)TLS_SIZE;
    switch (ctx->elf_machine) {
        case ELF_EM_X86_64:
            return reloc_x86_64(ctx, obj, r->type, S, P, A, G, TP, loc, loc_max);
        case ELF_EM_AARCH64:
            return reloc_aarch64(ctx, obj, r->type, S, P, A, G, TP, loc, loc_max);
        case ELF_EM_RISCV:
            return reloc_riscv(ctx, obj, r->type, S, P, A, G, TP, loc, loc_max);
        case ELF_EM_LOONGARCH:
            return reloc_loongarch(ctx, obj, r->type, S, P, A, G, TP, loc, loc_max);
        case ELF_EM_386:
            return reloc_i386(ctx, obj, r->type, r->has_addend, S, P, A, G, GOT, TP, loc, loc_max);
        case ELF_EM_ARM:
            return reloc_arm32(ctx, obj, r->type, r->has_addend, S, P, A, TP, loc, loc_max);
        case ELF_EM_PPC:
        case ELF_EM_PPC64:
            return reloc_ppc(ctx, obj, ctx->is_64, ctx->is_be, r->type, S, P, A, TP, TOC, loc, loc_max);
        case ELF_EM_MIPS:
            return reloc_mips(ctx, obj, ctx->is_be, r->has_addend, r->type, S, P, A, TP, GP, loc, loc_max);
        case ELF_EM_SPARC:
        case ELF_EM_SPARCV9:
            return reloc_sparc(ctx, obj, r->type, S, P, A, TP, loc, loc_max);
        case ELF_EM_S390:
            return reloc_s390x(ctx, obj, r->type, S, P, A, TP, loc, loc_max);
        case ELF_EM_68K:
            return reloc_m68k(ctx, obj, r->type, S, P, A, TP, loc, loc_max);
        case ELF_EM_AVR:
            return reloc_avr(ctx, obj, r->type, S, P, A, loc, loc_max);
        case ELF_EM_MSP430:
            return reloc_msp430(ctx, obj, r->type, S, P, A, loc, loc_max);
        case ELF_EM_XTENSA:
            return reloc_xtensa(ctx, obj, r->type, S, P, A, loc, loc_max);
        case ELF_EM_MCHP_PIC:
            return reloc_pic(ctx, obj, r->type, S, A, loc, loc_max);
        case ELF_EM_8051:
            return reloc_i8051(ctx, obj, r->type, S, A, loc, loc_max);
        case ELF_EM_STM8:
            return reloc_stm8(ctx, obj, r->type, S, P, A, loc, loc_max);
        case ELF_EM_Z80:
            return reloc_z80(ctx, obj, r->type, S, P, A, loc, loc_max);
        case ELF_EM_MOS:
            return reloc_mos65(ctx, obj, r->type, S, P, A, loc, loc_max);
        case ELF_EM_DSPIC:
            return reloc_pic24(ctx, obj, r->type, S, P, A, loc, loc_max);
        default:
            pir_ld_error(ctx, "unsupported ELF machine %u in '%s'", ctx->elf_machine, obj->path);
            return false;
    }
}
