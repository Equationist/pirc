/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/backend.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/asm_common.h"
#include "obj/obj.h"

/* =========================================================================
 * AArch64 Direct MIR -> Machine-Code Encoder (ELF / Mach-O / PE-COFF)
 * ========================================================================= */

typedef enum {
    A64_FIX_B26 = 0,     /* B target (signed imm26 << 2) */
    A64_FIX_BCOND19,     /* B.cond / CBZ / CBNZ target (signed imm19 << 2 in bits [23:5]) */
    A64_FIX_TBZ14,       /* TBZ / TBNZ target (signed imm14 << 2 in bits [18:5]) */
    A64_FIX_JT_ENTRY,    /* Jump table 32-bit delta: blk_off - jt_off */
    A64_FIX_JT_ENTRY16,  /* Jump table 16-bit scaled delta: (blk_off - jt_off) / 4 */
    A64_FIX_JT_ADRP,     /* Mach-O: ADRP x17, fn_sym + (jt_base - fn_start) */
    A64_FIX_JT_ADD,      /* Mach-O: ADD  x17, x17, fn_sym + (jt_base - fn_start) */
    A64_FIX_JT_ADR,      /* Same-section PC-relative ADR x17, JT (within +-1 MiB) */
} A64FixKind;

typedef struct {
    PirObjBaseCtx        base;
    uint32_t             cur_sec;
    const uint32_t      *blk_redir;
    const uint64_t      *blk_est_start;
    const uint64_t      *blk_est_end;
    uint32_t             cur_blk;
    uint32_t             nblks;
    bool                 need_branch_relax;
    bool                 need_tbz_relax;
    bool                 use_jt16;
    PirObjFixupVec       fixups;    /* Per-function local branch fixups */
    uint32_t            *jt_syms;   /* Per-function jump table symbols */
    uint32_t             jt_count;
} A64EncCtx;

static void a64_add_fixup(A64EncCtx *ctx, A64FixKind kind, uint64_t pos,
                          uint32_t target_b, uint64_t jt_base) {
    pir_obj_fixup_push(&ctx->fixups, (uint32_t)kind, ctx->cur_sec, pos, target_b, jt_base);
}

static uint32_t a64_redir(const A64EncCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static uint64_t a64_pos(const A64EncCtx *ctx) {
    return ctx->base.obj->secs[ctx->cur_sec].len;
}

static void emit32(A64EncCtx *ctx, uint32_t w) {
    pir_obj_emit_u32_le(ctx->base.obj, ctx->cur_sec, w);
}

static uint32_t gp_num(MPReg p) {
    return (p == A64_SP) ? 31u : (a64_reg_num(p) & 31u);
}

static uint32_t fp_num(MPReg p) {
    return a64_reg_num(p) & 31u;
}

static uint32_t sf_bit(uint8_t width) {
    return (width > 4u) ? 1u : 0u;
}

static uint32_t a64_cc(MCond c) {
    if (c == MCOND_P)  return 6u; /* VS */
    if (c == MCOND_NP) return 7u; /* VC */
    return ((uint32_t)c) & 0xFu;
}

static uint32_t a64_cc_inv(MCond c) {
    return a64_cc(c) ^ 1u;
}

/* ---- Logical bitmask immediate encoder (ARMv8-A N:immr:imms) ---- */

static bool a64_encode_bitmask_imm(uint64_t val, uint32_t reg_bits,
                                   uint32_t *out_n, uint32_t *out_immr, uint32_t *out_imms) {
    if (reg_bits == 32u) {
        val &= 0xFFFFFFFFu;
        if (val == 0u || val == 0xFFFFFFFFu) return false;
        val |= (val << 32u);
    } else {
        if (val == 0u || val == UINT64_MAX) return false;
    }

    /* Find smallest repeating element size esize in {2, 4, 8, 16, 32, 64}. */
    uint32_t esize = 64u;
    for (uint32_t sz = 2u; sz <= 64u; sz <<= 1u) {
        uint64_t mask = (sz == 64u) ? UINT64_MAX : ((UINT64_C(1) << sz) - 1u);
        uint64_t pattern = val & mask;
        uint64_t rep = pattern;
        for (uint32_t s = sz; s < 64u; s += sz) rep |= (pattern << s);
        if (rep == val) {
            esize = sz;
            break;
        }
    }

    uint64_t emask = (esize == 64u) ? UINT64_MAX : ((UINT64_C(1) << esize) - 1u);
    uint64_t elem  = val & emask;

    /* Count 1-bits and verify they form a single contiguous run (possibly wrapped). */
    uint32_t ones = 0u;
    for (uint32_t i = 0u; i < esize; ++i) {
        if ((elem >> i) & 1u) ones++;
    }
    if (ones == 0u || ones == esize) return false;

    /* Find rotation r in [0, esize) such that ROR(low `ones` bits, r) == elem. */
    uint64_t base = (ones == 64u) ? UINT64_MAX : ((UINT64_C(1) << ones) - 1u);
    uint32_t rot = 0u;
    bool found = false;
    for (uint32_t r = 0u; r < esize; ++r) {
        uint64_t rot_val = (r == 0u) ? base
            : (((base >> r) | (base << (esize - r))) & emask);
        if (rot_val == elem) {
            rot = r;
            found = true;
            break;
        }
    }
    if (!found) return false;

    uint32_t n_bit  = (esize == 64u) ? 1u : 0u;
    uint32_t prefix = (esize >= 32u) ? 0u : ((~(esize * 2u - 1u)) & 0x3Fu);
    uint32_t imms   = prefix | ((ones - 1u) & (esize - 1u));
    *out_n    = n_bit;
    *out_immr = rot & 0x3Fu;
    *out_imms = imms & 0x3Fu;
    return true;
}

/* ---- Core instruction encoding helpers ---- */

static void enc_movz(A64EncCtx *ctx, uint32_t sf, uint32_t rd, uint16_t imm16, uint32_t shift) {
    uint32_t hw = (shift >> 4u) & 3u;
    emit32(ctx, (sf << 31u) | 0x52800000u | (hw << 21u) | ((uint32_t)imm16 << 5u) | rd);
}

static void enc_movn(A64EncCtx *ctx, uint32_t sf, uint32_t rd, uint16_t imm16, uint32_t shift) {
    uint32_t hw = (shift >> 4u) & 3u;
    emit32(ctx, (sf << 31u) | 0x12800000u | (hw << 21u) | ((uint32_t)imm16 << 5u) | rd);
}

static void enc_movk(A64EncCtx *ctx, uint32_t sf, uint32_t rd, uint16_t imm16, uint32_t shift) {
    uint32_t hw = (shift >> 4u) & 3u;
    emit32(ctx, (sf << 31u) | 0x72800000u | (hw << 21u) | ((uint32_t)imm16 << 5u) | rd);
}

static void enc_mov_rr(A64EncCtx *ctx, uint32_t sf, uint32_t rd, uint32_t rm,
                       bool rd_is_sp, bool rm_is_sp) {
    if (rd_is_sp || rm_is_sp) {
        /* ADD rd, rm, #0 */
        emit32(ctx, (sf << 31u) | 0x11000000u | (rm << 5u) | rd);
    } else {
        /* ORR rd, xzr, rm */
        emit32(ctx, (sf << 31u) | 0x2A0003E0u | (rm << 16u) | rd);
    }
}

static void enc_addsub_imm(A64EncCtx *ctx, uint32_t sf, bool is_sub, bool set_flags,
                           uint32_t rd, uint32_t rn, int64_t imm) {
    if (imm < 0) {
        is_sub = !is_sub;
    }
    uint32_t sh = 0u;
    uint64_t u = (imm < 0) ? (0u - (uint64_t)imm) : (uint64_t)imm;
    if (u > 0xFFFu && (u & 0xFFFu) == 0u && (u >> 12u) <= 0xFFFu) {
        sh = 1u;
        u >>= 12u;
    }
    uint32_t op = (is_sub ? 1u : 0u);
    uint32_t s  = (set_flags ? 1u : 0u);
    emit32(ctx, (sf << 31u) | (op << 30u) | (s << 29u) | 0x11000000u
              | (sh << 22u) | (((uint32_t)u & 0xFFFu) << 10u) | (rn << 5u) | rd);
}

static void enc_addsub_reg(A64EncCtx *ctx, uint32_t sf, bool is_sub, bool set_flags,
                           uint32_t rd, uint32_t rn, uint32_t rm,
                           uint32_t shift_type, uint32_t shift_amt) {
    uint32_t op = is_sub ? 1u : 0u;
    uint32_t s  = set_flags ? 1u : 0u;
    emit32(ctx, (sf << 31u) | (op << 30u) | (s << 29u) | 0x0B000000u
              | ((shift_type & 3u) << 22u) | (rm << 16u) | ((shift_amt & 63u) << 10u)
              | (rn << 5u) | rd);
}

static void enc_addsub_ext(A64EncCtx *ctx, uint32_t sf, bool is_sub, bool set_flags,
                           uint32_t rd, uint32_t rn, uint32_t rm,
                           uint32_t option, uint32_t imm3) {
    uint32_t op = is_sub ? 1u : 0u;
    uint32_t s  = set_flags ? 1u : 0u;
    emit32(ctx, (sf << 31u) | (op << 30u) | (s << 29u) | 0x0B200000u
              | (rm << 16u) | ((option & 7u) << 13u) | ((imm3 & 7u) << 10u)
              | (rn << 5u) | rd);
}

static void a64_ldst_fields(bool is_load, bool is_fp, uint8_t width, bool is_signed,
                            bool is_s64, uint32_t *out_size, uint32_t *out_opc) {
    uint32_t size = (width == 1u) ? 0u : (width == 2u) ? 1u : (width == 4u) ? 2u
                  : (width == 8u) ? 3u : 0u; /* 16B FP uses size=0, opc=2/3 */
    uint32_t opc  = 0u;
    if (is_fp) {
        if (width == 16u) { size = 0u; opc = is_load ? 3u : 2u; }
        else              { opc = is_load ? 1u : 0u; }
    } else if (is_load) {
        if (is_signed && (width == 4u || is_s64)) opc = 2u; /* LDRSB/LDRSH/LDRSW -> 64-bit Xt */
        else if (is_signed && width < 4u)         opc = 3u; /* LDRSB/LDRSH -> 32-bit Wt */
        else                                      opc = 1u;
    }
    *out_size = size;
    *out_opc  = opc;
}

static bool enc_ldr_str_imm_ex(A64EncCtx *ctx, bool is_load, MPReg reg, MPReg base,
                               int64_t off, uint8_t width, bool is_signed, bool is_s64,
                               MAddrMode mode) {
    bool is_fp  = a64_is_fp_preg(reg);
    uint32_t rt = is_fp ? fp_num(reg) : gp_num(reg);
    uint32_t rn = gp_num(base);
    uint32_t size = 0u, opc = 0u;
    a64_ldst_fields(is_load, is_fp, width, is_signed, is_s64, &size, &opc);
    uint32_t vbit = is_fp ? 1u : 0u;

    if (mode == MADDR_POST_INDEX || mode == MADDR_PRE_INDEX) {
        if (off < -256 || off > 255) return false;
        if (!is_fp && rt == rn && rn != 31u) return false; /* CONSTRAINED UNPREDICTABLE */
        uint32_t imm9 = (uint32_t)off & 0x1FFu;
        uint32_t idx_bits = (mode == MADDR_POST_INDEX) ? 0x00000400u : 0x00000C00u;
        emit32(ctx, (size << 30u) | 0x38000000u | idx_bits | (vbit << 26u) | (opc << 22u)
                  | (imm9 << 12u) | (rn << 5u) | rt);
        return true;
    }

    bool use_unscaled = !(off >= 0 && width > 0u && (off % width) == 0 && (off / width) <= 4095);
    if (!use_unscaled) {
        uint32_t imm12 = (uint32_t)(off / width) & 0xFFFu;
        emit32(ctx, (size << 30u) | 0x39000000u | (vbit << 26u) | (opc << 22u)
                  | (imm12 << 10u) | (rn << 5u) | rt);
    } else {
        if (off < -256 || off > 255) return false;
        uint32_t imm9 = (uint32_t)(off & 0x1FF);
        emit32(ctx, (size << 30u) | 0x38000000u | (vbit << 26u) | (opc << 22u)
                  | (imm9 << 12u) | (rn << 5u) | rt);
    }
    return true;
}

static bool enc_ldr_str_imm(A64EncCtx *ctx, bool is_load, MPReg reg, MPReg base,
                            int64_t off, uint8_t width, bool is_signed, MAddrMode mode) {
    return enc_ldr_str_imm_ex(ctx, is_load, reg, base, off, width, is_signed, false, mode);
}

static void enc_ldr_str_reg_ex(A64EncCtx *ctx, bool is_load, MPReg reg, MPReg base,
                               MPReg idx, uint8_t width, bool is_signed, bool is_s64,
                               uint8_t shift_amt, uint8_t ext_mode) {
    bool is_fp  = a64_is_fp_preg(reg);
    uint32_t rt = is_fp ? fp_num(reg) : gp_num(reg);
    uint32_t rn = gp_num(base);
    uint32_t rm = gp_num(idx);
    uint32_t size = 0u, opc = 0u;
    a64_ldst_fields(is_load, is_fp, width, is_signed, is_s64, &size, &opc);
    uint32_t vbit   = is_fp ? 1u : 0u;
    uint32_t option = (ext_mode == 1u) ? 6u /* 110=SXTW */
                    : (ext_mode == 2u) ? 2u /* 010=UXTW */
                                       : 3u;/* 011=LSL(UXTX) */
    uint32_t sbit   = (shift_amt > 0u) ? 1u : 0u;
    emit32(ctx, (size << 30u) | 0x38200800u | (vbit << 26u) | (opc << 22u)
              | (rm << 16u) | (option << 13u) | (sbit << 12u) | (rn << 5u) | rt);
}

static void enc_ldr_str_reg(A64EncCtx *ctx, bool is_load, MPReg reg, MPReg base,
                            MPReg idx, uint8_t width, bool is_signed,
                            uint8_t shift_amt, uint8_t ext_mode) {
    enc_ldr_str_reg_ex(ctx, is_load, reg, base, idx, width, is_signed, false, shift_amt, ext_mode);
}

static bool enc_ldp_stp(A64EncCtx *ctx, bool is_load, MPReg r0, MPReg r1, MPReg base,
                        int64_t off, uint8_t width, MAddrMode mode) {
    bool is_fp  = a64_is_fp_preg(r0);
    uint32_t rt  = is_fp ? fp_num(r0) : gp_num(r0);
    uint32_t rt2 = is_fp ? fp_num(r1) : gp_num(r1);
    uint32_t rn  = gp_num(base);
    uint32_t vbit = is_fp ? 1u : 0u;
    uint32_t opc  = is_fp ? ((width == 4u) ? 0u : (width == 8u) ? 1u : 2u)
                          : ((width > 4u) ? 2u : 0u);
    uint32_t scale = is_fp ? ((width == 4u) ? 2u : (width == 8u) ? 3u : 4u)
                           : ((width > 4u) ? 3u : 2u);
    int64_t step = (int64_t)1 << scale;
    if ((off % step) != 0) return false;
    int64_t scaled = off / step;
    if (scaled < -64 || scaled > 63) return false;
    uint32_t imm7 = (uint32_t)scaled & 0x7Fu;
    uint32_t mode_bits = (mode == MADDR_POST_INDEX) ? 0x00800000u
                       : (mode == MADDR_PRE_INDEX)  ? 0x01800000u
                                                    : 0x01000000u;
    uint32_t lbit = is_load ? 1u : 0u;
    emit32(ctx, (opc << 30u) | 0x28000000u | (vbit << 26u) | mode_bits | (lbit << 22u)
              | (imm7 << 15u) | (rt2 << 10u) | (rn << 5u) | rt);
    return true;
}

static void enc_b_block(A64EncCtx *ctx, uint32_t dst_blk) {
    uint64_t pos = a64_pos(ctx);
    emit32(ctx, 0x14000000u);
    a64_add_fixup(ctx, A64_FIX_B26, pos, dst_blk, 0u);
}

static void enc_bcond_block(A64EncCtx *ctx, MCond c, uint32_t dst_blk) {
    if (ctx->need_branch_relax) {
        /* b.!c .+8; b dst_blk */
        emit32(ctx, 0x54000000u | (2u << 5u) | a64_cc_inv(c));
        enc_b_block(ctx, dst_blk);
    } else {
        uint64_t pos = a64_pos(ctx);
        emit32(ctx, 0x54000000u | a64_cc(c));
        a64_add_fixup(ctx, A64_FIX_BCOND19, pos, dst_blk, 0u);
    }
}

static void enc_cbz_block(A64EncCtx *ctx, uint32_t sf, bool is_nz, uint32_t rt, uint32_t dst_blk) {
    uint32_t op = is_nz ? 1u : 0u;
    if (ctx->need_branch_relax) {
        emit32(ctx, (sf << 31u) | 0x34000000u | ((op ^ 1u) << 24u) | (2u << 5u) | rt);
        enc_b_block(ctx, dst_blk);
    } else {
        uint64_t pos = a64_pos(ctx);
        emit32(ctx, (sf << 31u) | 0x34000000u | (op << 24u) | rt);
        a64_add_fixup(ctx, A64_FIX_BCOND19, pos, dst_blk, 0u);
    }
}

static bool a64_should_relax_tbz(const A64EncCtx *ctx, uint32_t dst_blk) {
    if (ctx->need_tbz_relax || ctx->need_branch_relax) return true;
    if (!ctx->blk_est_start || !ctx->blk_est_end ||
        ctx->cur_blk >= ctx->nblks || dst_blk >= ctx->nblks) {
        return true;
    }
    uint64_t dist = (dst_blk > ctx->cur_blk)
        ? (ctx->blk_est_start[dst_blk] - ctx->blk_est_start[ctx->cur_blk])
        : (ctx->blk_est_end[ctx->cur_blk] - ctx->blk_est_start[dst_blk]);
    return dist >= 7000u;
}

static void enc_tbz_block(A64EncCtx *ctx, bool is_nz, uint32_t rt, uint32_t bit, uint32_t dst_blk) {
    uint32_t b5  = (bit >> 5u) & 1u;
    uint32_t b40 = bit & 31u;
    uint32_t op  = is_nz ? 1u : 0u;
    if (a64_should_relax_tbz(ctx, dst_blk)) {
        emit32(ctx, (b5 << 31u) | 0x36000000u | ((op ^ 1u) << 24u) | (b40 << 19u) | (2u << 5u) | rt);
        enc_b_block(ctx, dst_blk);
    } else {
        uint64_t pos = a64_pos(ctx);
        emit32(ctx, (b5 << 31u) | 0x36000000u | (op << 24u) | (b40 << 19u) | rt);
        a64_add_fixup(ctx, A64_FIX_TBZ14, pos, dst_blk, 0u);
    }
}

/* NEON arrangement Q/size helpers */
static void neon_arr_bits(MVecArr a, uint32_t *out_q, uint32_t *out_size) {
    switch (a) {
        case MARR_8B:  *out_q = 0u; *out_size = 0u; return;
        case MARR_16B: *out_q = 1u; *out_size = 0u; return;
        case MARR_4H:  *out_q = 0u; *out_size = 1u; return;
        case MARR_8H:  *out_q = 1u; *out_size = 1u; return;
        case MARR_2S:  *out_q = 0u; *out_size = 2u; return;
        case MARR_4S:  *out_q = 1u; *out_size = 2u; return;
        case MARR_2D:  *out_q = 1u; *out_size = 3u; return;
        case MARR_NONE:
        case MARR_32B: case MARR_16H: case MARR_8S:  case MARR_4D:
        case MARR_64B: case MARR_32H: case MARR_16S: case MARR_8D:
            *out_q = 1u; *out_size = 0u; return;
    }
    *out_q = 1u; *out_size = 0u;
}

static uint32_t neon_imm5(MVecArr a, uint32_t lane) {
    switch (a) {
        case MARR_8B: case MARR_16B: case MARR_32B: case MARR_64B:
        case MARR_NONE: return ((lane & 15u) << 1u) | 1u;
        case MARR_4H: case MARR_8H:  case MARR_16H: case MARR_32H: return ((lane & 7u)  << 2u) | 2u;
        case MARR_2S: case MARR_4S:  case MARR_8S:  case MARR_16S: return ((lane & 3u)  << 3u) | 4u;
        case MARR_2D: case MARR_4D:  case MARR_8D:                 return ((lane & 1u)  << 4u) | 8u;
    }
    return 1u;
}

static uint32_t neon_imm4_lane(MVecArr a, uint32_t lane) {
    switch (a) {
        case MARR_8B: case MARR_16B: case MARR_32B: case MARR_64B:
        case MARR_NONE: return lane & 15u;
        case MARR_4H: case MARR_8H:  case MARR_16H: case MARR_32H: return (lane & 7u) << 1u;
        case MARR_2S: case MARR_4S:  case MARR_8S:  case MARR_16S: return (lane & 3u) << 2u;
        case MARR_2D: case MARR_4D:  case MARR_8D:                 return (lane & 1u) << 3u;
    }
    return 0u;
}

/* ---- Declarative Opcode Encoding Tables ---- */

static uint32_t a64_neon_base(MOpcode op) {
    static const uint32_t TBL[MI_A64_VEXT - MI_A64_VADD + 1u] = {
        /* 3-reg integer: (u << 29) | 0x0E200400 | (opc << 11) */
        [MI_A64_VADD - MI_A64_VADD]    = 0x0E208400u,
        [MI_A64_VSUB - MI_A64_VADD]    = 0x2E208400u,
        [MI_A64_VMUL - MI_A64_VADD]    = 0x0E209C00u,
        [MI_A64_VCMEQ - MI_A64_VADD]   = 0x2E208C00u,
        [MI_A64_VCMGT - MI_A64_VADD]   = 0x0E203400u,
        [MI_A64_VCMGE - MI_A64_VADD]   = 0x0E203C00u,
        [MI_A64_VCMHI - MI_A64_VADD]   = 0x2E203400u,
        [MI_A64_VCMHS - MI_A64_VADD]   = 0x2E203C00u,
        [MI_A64_VSHL_S - MI_A64_VADD]  = 0x0E204400u,
        [MI_A64_VSHL_U - MI_A64_VADD]  = 0x2E204400u,
        /* 3-reg bitwise */
        [MI_A64_VAND - MI_A64_VADD]    = 0x0E201C00u,
        [MI_A64_VORR - MI_A64_VADD]    = 0x0EA01C00u,
        [MI_A64_VEOR - MI_A64_VADD]    = 0x2E201C00u,
        [MI_A64_VBIT - MI_A64_VADD]    = 0x2EA01C00u,
        /* 3-reg FP */
        [MI_A64_VFADD - MI_A64_VADD]   = 0x0E20D400u,
        [MI_A64_VFSUB - MI_A64_VADD]   = 0x0EA0D400u,
        [MI_A64_VFMUL - MI_A64_VADD]   = 0x2E20DC00u,
        [MI_A64_VFMLA - MI_A64_VADD]   = 0x0E20CC00u,
        [MI_A64_VFDIV - MI_A64_VADD]   = 0x2E20FC00u,
        [MI_A64_VFCMEQ - MI_A64_VADD]  = 0x0E20E400u,
        [MI_A64_VFCMGE - MI_A64_VADD]  = 0x2E20E400u,
        [MI_A64_VFCMGT - MI_A64_VADD]  = 0x2EA0E400u,
        /* 2-reg FP */
        [MI_A64_VFNEG - MI_A64_VADD]   = 0x2EA0F800u,
        [MI_A64_VFABS - MI_A64_VADD]   = 0x0EA0F800u,
        [MI_A64_VSCVTF - MI_A64_VADD]  = 0x0E21D800u,
        [MI_A64_VUCVTF - MI_A64_VADD]  = 0x2E21D800u,
        [MI_A64_VFCVTZS - MI_A64_VADD] = 0x0EA1B800u,
        [MI_A64_VFCVTZU - MI_A64_VADD] = 0x2EA1B800u,
        [MI_A64_VMLA - MI_A64_VADD]    = 0x0E209400u,
        [MI_A64_VUQSUB - MI_A64_VADD]  = 0x2E202C00u,
        [MI_A64_VSMIN - MI_A64_VADD]   = 0x0E206C00u,
        [MI_A64_VSMAX - MI_A64_VADD]   = 0x0E206400u,
        [MI_A64_VUMIN - MI_A64_VADD]   = 0x2E206C00u,
        [MI_A64_VUMAX - MI_A64_VADD]   = 0x2E206400u,
    };
    return TBL[(unsigned)op - MI_A64_VADD];
}

/* ---- Main per-instruction encoder ---- */

static bool a64_encode_inst(A64EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    const PirTargetSpec *target = ctx->base.target;
    uint32_t sf = sf_bit(ins->width);

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_A64_MOVZ:
            enc_movz(ctx, sf, gp_num(ins->ops[0].u.preg),
                     (uint16_t)ins->ops[1].u.imm, ins->aux_width);
            return true;

        case MI_A64_MOVN:
            enc_movn(ctx, sf, gp_num(ins->ops[0].u.preg),
                     (uint16_t)ins->ops[1].u.imm, ins->aux_width);
            return true;

        case MI_A64_MOVK:
            enc_movk(ctx, sf, gp_num(ins->ops[0].u.preg),
                     (uint16_t)ins->ops[1].u.imm, ins->aux_width);
            return true;

        case MI_A64_MOV_RR: {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            enc_mov_rr(ctx, sf, gp_num(d), gp_num(s), d == A64_SP, s == A64_SP);
            return true;
        }

        case MI_A64_MOV_SP: {
            if (ins->aux_id == 3u) {
                uint64_t bytes = (uint64_t)ins->ops[0].u.imm;
                enc_movz(ctx, 1u, 16u, (uint16_t)(bytes & 0xFFFFu), 0u);
                if ((bytes >> 16u) & 0xFFFFu)
                    enc_movk(ctx, 1u, 16u, (uint16_t)((bytes >> 16u) & 0xFFFFu), 16u);
                if ((bytes >> 32u) & 0xFFFFu)
                    enc_movk(ctx, 1u, 16u, (uint16_t)((bytes >> 32u) & 0xFFFFu), 32u);
                if ((bytes >> 48u) & 0xFFFFu)
                    enc_movk(ctx, 1u, 16u, (uint16_t)((bytes >> 48u) & 0xFFFFu), 48u);
                /* 1: cmp x16, #4096; b.ls 2f(+5); sub sp, sp, #4096; ldr x17, [sp]; sub x16, x16, #4096; b 1b(-5) */
                enc_addsub_imm(ctx, 1u, true, true, 31u, 16u, 4096);
                emit32(ctx, 0x54000000u | (5u << 5u) | a64_cc(MCOND_LS));
                enc_addsub_imm(ctx, 1u, true, false, 31u, 31u, 4096);
                enc_ldr_str_imm(ctx, true, A64_GP(17u), A64_SP, 0, 8u, false, MADDR_OFFSET);
                enc_addsub_imm(ctx, 1u, true, false, 16u, 16u, 4096);
                emit32(ctx, 0x14000000u | ((uint32_t)(-5) & 0x03FFFFFFu));
                /* 2: sub sp, sp, x16 (UXTX); ldr x17, [sp] */
                enc_addsub_ext(ctx, 1u, true, false, 31u, 31u, 16u, 3u, 0u);
                enc_ldr_str_imm(ctx, true, A64_GP(17u), A64_SP, 0, 8u, false, MADDR_OFFSET);
                return true;
            }
            uint32_t r0 = gp_num(ins->ops[0].u.preg);
            if (ins->aux_id == 0u) {
                enc_mov_rr(ctx, 1u, r0, 31u, false, true);
            } else if (ins->aux_id == 2u) {
                /* Dynamic alloca stack probe */
                enc_mov_rr(ctx, 1u, 16u, 31u, false, true);       /* mov x16, sp */
                enc_addsub_reg(ctx, 1u, true, true, 31u, 16u, r0, 0u, 0u); /* cmp x16, r0 */
                emit32(ctx, 0x54000000u | (9u << 5u) | a64_cc(MCOND_LS)); /* b.ls 3f (+9) */
                /* 1: */
                enc_addsub_imm(ctx, 1u, true, false, 16u, 16u, 4096); /* sub x16, x16, #4096 */
                enc_addsub_reg(ctx, 1u, true, true, 31u, 16u, r0, 0u, 0u); /* cmp x16, r0 */
                emit32(ctx, 0x54000000u | (4u << 5u) | a64_cc(MCOND_LS)); /* b.ls 2f (+4) */
                enc_mov_rr(ctx, 1u, 31u, 16u, true, false);       /* mov sp, x16 */
                enc_ldr_str_imm(ctx, true, A64_GP(17u), A64_SP, 0, 8u, false, MADDR_OFFSET); /* ldr x17, [sp] */
                emit32(ctx, 0x14000000u | ((uint32_t)(-5) & 0x03FFFFFFu)); /* b 1b (-5) */
                /* 2: */
                enc_mov_rr(ctx, 1u, 31u, r0, true, false);        /* mov sp, r0 */
                enc_ldr_str_imm(ctx, true, A64_GP(17u), A64_SP, 0, 8u, false, MADDR_OFFSET); /* ldr x17, [sp] */
                /* 3: */
                enc_mov_rr(ctx, 1u, 31u, r0, true, false);        /* mov sp, r0 */
            } else {
                enc_mov_rr(ctx, 1u, 31u, r0, true, false);
            }
            return true;
        }

        case MI_A64_ADD_RR: case MI_A64_ADDS_RR:
        case MI_A64_SUB_RR: case MI_A64_SUBS_RR: {
            MPReg d = ins->ops[0].u.preg;
            MPReg n = ins->ops[1].u.preg;
            MPReg m = ins->ops[2].u.preg;
            bool is_sub = (ins->op == MI_A64_SUB_RR || ins->op == MI_A64_SUBS_RR);
            bool set_f  = (ins->op == MI_A64_ADDS_RR || ins->op == MI_A64_SUBS_RR);
            if ((ins->op == MI_A64_ADD_RR || ins->op == MI_A64_SUB_RR) &&
                ((ins->aux_lane2 >= 1u && ins->aux_lane2 <= 3u) || ins->aux_lane2 == 7u)) {
                uint32_t opt = (ins->aux_lane2 == 1u) ? 2u /* UXTW */
                             : (ins->aux_lane2 == 2u) ? 6u /* SXTW */
                             : (ins->aux_lane2 == 3u) ? 0u /* UXTB */
                                                      : 1u;/* UXTH */
                enc_addsub_ext(ctx, sf, is_sub, false, gp_num(d), gp_num(n), gp_num(m),
                               opt, ins->aux_width);
            } else if ((d == A64_SP || n == A64_SP) &&
                       !((ins->op == MI_A64_SUB_RR || ins->op == MI_A64_SUBS_RR) && ins->aux_id == 1u)) {
                /* SP operand requires extended-register encoding (UXTX=3 / UXTW=2). */
                enc_addsub_ext(ctx, sf, is_sub, set_f, gp_num(d), gp_num(n), gp_num(m),
                               sf ? 3u : 2u, ins->aux_width);
            } else {
                uint32_t sh_t = (ins->aux_lane2 == 4u) ? 1u /* LSR */
                              : (ins->aux_lane2 == 5u) ? 2u /* ASR */ : 0u /* LSL */;
                enc_addsub_reg(ctx, sf, is_sub, set_f, gp_num(d), gp_num(n), gp_num(m),
                               sh_t, ins->aux_width);
            }
            return true;
        }

        case MI_A64_ADCS: case MI_A64_SBCS:
        case MI_A64_ADC:  case MI_A64_SBC: {
            uint32_t op    = (ins->op == MI_A64_SBCS || ins->op == MI_A64_SBC) ? 1u : 0u;
            uint32_t set_f = (ins->op == MI_A64_ADCS || ins->op == MI_A64_SBCS) ? 1u : 0u;
            emit32(ctx, (sf << 31u) | (op << 30u) | (set_f << 29u) | 0x1A000000u
                      | (gp_num(ins->ops[2].u.preg) << 16u)
                      | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_EXTR: {
            uint32_t rd   = gp_num(ins->ops[0].u.preg);
            uint32_t rn   = gp_num(ins->ops[1].u.preg);
            uint32_t rm   = gp_num(ins->ops[2].u.preg);
            uint32_t W    = sf ? 64u : 32u;
            uint32_t imms = (uint32_t)ins->ops[3].u.imm & (W - 1u);
            emit32(ctx, (sf << 31u) | 0x13800000u | (sf << 22u)
                      | (rm << 16u) | (imms << 10u) | (rn << 5u) | rd);
            return true;
        }

        case MI_A64_MUL:
            emit32(ctx, (sf << 31u) | 0x1B007C00u
                      | (gp_num(ins->ops[2].u.preg) << 16u)
                      | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;

        case MI_A64_SDIV: case MI_A64_UDIV:
        case MI_A64_LSL_RR: case MI_A64_LSR_RR: case MI_A64_ASR_RR: case MI_A64_ROR_RR: {
            static const uint8_t OP2[MI_A64_ROR_RR - MI_A64_SDIV + 1u] = {
                [MI_A64_SDIV - MI_A64_SDIV]   = 0x03u, [MI_A64_UDIV - MI_A64_SDIV]   = 0x02u,
                [MI_A64_LSL_RR - MI_A64_SDIV] = 0x08u, [MI_A64_LSR_RR - MI_A64_SDIV] = 0x09u,
                [MI_A64_ASR_RR - MI_A64_SDIV] = 0x0Au, [MI_A64_ROR_RR - MI_A64_SDIV] = 0x0Bu,
            };
            uint32_t op2 = OP2[(unsigned)ins->op - MI_A64_SDIV];
            emit32(ctx, (sf << 31u) | 0x1AC00000u | (gp_num(ins->ops[2].u.preg) << 16u)
                      | (op2 << 10u) | (gp_num(ins->ops[1].u.preg) << 5u)
                      | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_AND_RR: case MI_A64_ORR_RR: case MI_A64_EOR_RR: {
            uint32_t opc  = (uint32_t)ins->op - MI_A64_AND_RR;
            uint32_t neg  = (ins->aux_id == 2u) ? 1u : 0u; /* bic/orn/eon */
            static const uint8_t SH_T[7] = { 0u, 0u, 0u, 0u, 1u, 2u, 3u };
            uint32_t sh_t = (ins->aux_width == 0u || ins->aux_lane2 > 6u) ? 0u : SH_T[ins->aux_lane2];
            uint32_t sh_a = (uint32_t)ins->aux_width & 63u;
            emit32(ctx, (sf << 31u) | (opc << 29u) | 0x0A000000u
                      | (sh_t << 22u) | (neg << 21u)
                      | (gp_num(ins->ops[2].u.preg) << 16u)
                      | (sh_a << 10u)
                      | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_ADD_RI: case MI_A64_ADDS_RI:
        case MI_A64_SUB_RI: case MI_A64_SUBS_RI: {
            bool is_sub = (ins->op == MI_A64_SUB_RI || ins->op == MI_A64_SUBS_RI);
            bool set_f  = (ins->op == MI_A64_ADDS_RI || ins->op == MI_A64_SUBS_RI);
            enc_addsub_imm(ctx, sf, is_sub, set_f,
                           gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                           ins->ops[2].u.imm);
            return true;
        }

        case MI_A64_LSL_RI: case MI_A64_LSR_RI: case MI_A64_ASR_RI: case MI_A64_ROR_RI: {
            uint32_t rd = gp_num(ins->ops[0].u.preg);
            uint32_t rn = gp_num(ins->ops[1].u.preg);
            uint32_t W  = sf ? 64u : 32u;
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & (W - 1u);
            if (sh == 0u) {
                enc_mov_rr(ctx, sf, rd, rn, false, false);
                return true;
            }
            if (ins->op == MI_A64_LSL_RI) {
                uint32_t immr = (W - sh) & (W - 1u);
                uint32_t imms = (W - 1u - sh) & 63u;
                emit32(ctx, (sf << 31u) | 0x53000000u | (sf << 22u)
                          | (immr << 16u) | (imms << 10u) | (rn << 5u) | rd);
            } else if (ins->op == MI_A64_LSR_RI) {
                emit32(ctx, (sf << 31u) | 0x53000000u | (sf << 22u)
                          | (sh << 16u) | ((W - 1u) << 10u) | (rn << 5u) | rd);
            } else if (ins->op == MI_A64_ASR_RI) {
                emit32(ctx, (sf << 31u) | 0x13000000u | (sf << 22u)
                          | (sh << 16u) | ((W - 1u) << 10u) | (rn << 5u) | rd);
            } else {
                emit32(ctx, (sf << 31u) | 0x13800000u | (sf << 22u)
                          | (rn << 16u) | (sh << 10u) | (rn << 5u) | rd);
            }
            return true;
        }

        case MI_A64_AND_RI: case MI_A64_ORR_RI: case MI_A64_EOR_RI: {
            uint32_t n = 0u, immr = 0u, imms = 0u;
            if (!a64_encode_bitmask_imm((uint64_t)ins->ops[2].u.imm, sf ? 64u : 32u, &n, &immr, &imms)) {
                return false;
            }
            uint32_t opc = (ins->op == MI_A64_AND_RI) ? 0u
                         : (ins->op == MI_A64_ORR_RI) ? 1u : 2u;
            emit32(ctx, (sf << 31u) | (opc << 29u) | 0x12000000u
                      | (n << 22u) | (immr << 16u) | (imms << 10u)
                      | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_MADD: case MI_A64_MSUB: {
            uint32_t o0 = (ins->op == MI_A64_MSUB) ? 1u : 0u;
            emit32(ctx, (sf << 31u) | 0x1B000000u | (gp_num(ins->ops[2].u.preg) << 16u)
                      | (o0 << 15u) | (gp_num(ins->ops[3].u.preg) << 10u)
                      | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_SMULL: case MI_A64_UMULL: {
            uint32_t u  = (ins->op == MI_A64_UMULL) ? 1u : 0u;
            uint32_t ra = (ins->op_count == 4u) ? gp_num(ins->ops[3].u.preg) : 31u;
            emit32(ctx, 0x9B200000u | (u << 23u) | (gp_num(ins->ops[2].u.preg) << 16u)
                      | (ra << 10u) | (gp_num(ins->ops[1].u.preg) << 5u)
                      | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_SMULH: case MI_A64_UMULH: {
            uint32_t u = (ins->op == MI_A64_UMULH) ? 1u : 0u;
            emit32(ctx, 0x9B407C00u | (u << 23u) | (gp_num(ins->ops[2].u.preg) << 16u)
                      | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_CLZ: case MI_A64_RBIT: case MI_A64_REV: case MI_A64_REV16: {
            static const uint32_t BASE[4] = { 0x5AC01000u, 0x5AC00000u, 0x5AC00800u, 0x5AC00400u };
            uint32_t w = BASE[(unsigned)ins->op - MI_A64_CLZ]
                       | ((ins->op == MI_A64_REV && sf) ? 0x00000400u : 0u);
            emit32(ctx, (sf << 31u) | w
                      | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_SXTB: case MI_A64_SXTH: case MI_A64_SXTW: {
            uint32_t imms = (ins->op == MI_A64_SXTB) ? 7u
                          : (ins->op == MI_A64_SXTH) ? 15u : 31u;
            uint32_t esf  = (ins->op == MI_A64_SXTW) ? 1u : sf;
            emit32(ctx, (esf << 31u) | 0x13000000u | (esf << 22u) | (imms << 10u)
                      | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_UXTB: case MI_A64_UXTH: {
            uint32_t imms = (ins->op == MI_A64_UXTB) ? 7u : 15u;
            /* UXTB/UXTH always use 32-bit UBFM (sf=0, N=0) which zero-extends into Xd! */
            emit32(ctx, 0x53000000u | (imms << 10u)
                      | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_CMP_RR: {
            MPReg n = ins->ops[0].u.preg;
            MPReg m = ins->ops[1].u.preg;
            if (ins->aux_id == 1u) {
                /* ANDS xzr/wzr, rn, rm (TST rn, rm) */
                emit32(ctx, (sf << 31u) | (3u << 29u) | 0x0A000000u
                          | (gp_num(m) << 16u) | (gp_num(n) << 5u) | 31u);
                return true;
            }
            if (n == A64_SP) {
                enc_addsub_ext(ctx, sf, true, true, 31u, 31u, gp_num(m), sf ? 3u : 2u, 0u);
            } else {
                enc_addsub_reg(ctx, sf, true, true, 31u, gp_num(n), gp_num(m), 0u, 0u);
            }
            return true;
        }

        case MI_A64_CMP_RI:
            if (ins->aux_id == 1u) {
                uint32_t n = 0u, immr = 0u, imms = 0u;
                if (!a64_encode_bitmask_imm((uint64_t)ins->ops[1].u.imm, sf ? 64u : 32u, &n, &immr, &imms)) {
                    return false;
                }
                /* ANDS xzr/wzr, rn, #imm (TST rn, #imm) */
                emit32(ctx, (sf << 31u) | (3u << 29u) | 0x12000000u
                          | (n << 22u) | (immr << 16u) | (imms << 10u)
                          | (gp_num(ins->ops[0].u.preg) << 5u) | 31u);
                return true;
            }
            enc_addsub_imm(ctx, sf, true, true, 31u, gp_num(ins->ops[0].u.preg),
                           ins->ops[1].u.imm);
            return true;

        case MI_A64_CCMP: {
            MPReg rn_p = ins->ops[0].u.preg;
            if (rn_p == A64_SP) return false;
            uint32_t rn   = gp_num(rn_p);
            uint32_t cond = a64_cc(ins->ops[2].u.cond);
            uint32_t nzcv = (uint32_t)ins->aux_width & 15u;
            if (ins->ops[1].kind == MOP_IMM) {
                int64_t imm = ins->ops[1].u.imm;
                if (imm < 0 || imm > 31) return false;
                emit32(ctx, (sf << 31u) | 0x7A400800u | (((uint32_t)imm & 31u) << 16u)
                          | (cond << 12u) | (rn << 5u) | nzcv);
            } else {
                MPReg rm_p = ins->ops[1].u.preg;
                if (rm_p == A64_SP) return false;
                uint32_t rm = gp_num(rm_p);
                emit32(ctx, (sf << 31u) | 0x7A400000u | (rm << 16u)
                          | (cond << 12u) | (rn << 5u) | nzcv);
            }
            return true;
        }

        case MI_A64_CMP_SXTW:
            enc_addsub_ext(ctx, 1u, true, true, 31u,
                           gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), 6u, 0u);
            return true;

        case MI_A64_CMP_ASR63:
            enc_addsub_reg(ctx, 1u, true, true, 31u,
                           gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), 2u, 63u);
            return true;

        case MI_A64_CSET:
            /* CSINC rd, xzr, xzr, inv(cond) */
            emit32(ctx, (sf << 31u) | 0x1A9F07E0u | (a64_cc_inv(ins->ops[1].u.cond) << 12u)
                      | gp_num(ins->ops[0].u.preg));
            return true;

        case MI_A64_CSEL: case MI_A64_CSINC: {
            uint32_t o2 = (ins->op == MI_A64_CSINC) ? 1u : 0u;
            emit32(ctx, (sf << 31u) | 0x1A800000u | (gp_num(ins->ops[2].u.preg) << 16u)
                      | (a64_cc(ins->ops[3].u.cond) << 12u) | (o2 << 10u)
                      | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_CNEG: {
            uint32_t rn = gp_num(ins->ops[1].u.preg);
            /* CSNEG rd, rn, rn, inv(cond) */
            emit32(ctx, (sf << 31u) | 0x5A800400u | (rn << 16u)
                      | (a64_cc_inv(ins->ops[2].u.cond) << 12u) | (rn << 5u)
                      | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_UBFX: {
            uint32_t lsb = ins->aux_width;
            uint32_t w   = ins->aux_lane2;
            uint32_t datasize = sf ? 64u : 32u;
            uint32_t immr = (ins->aux_id == 1u)
                          ? ((datasize - lsb) & (datasize - 1u))
                          : (lsb & 63u);
            uint32_t imms = (ins->aux_id == 1u)
                          ? ((w - 1u) & 63u)
                          : ((lsb + w - 1u) & 63u);
            emit32(ctx, (sf << 31u) | 0x53000000u | (sf << 22u)
                      | (immr << 16u) | (imms << 10u)
                      | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_LDR:
            return enc_ldr_str_imm_ex(ctx, true, ins->ops[0].u.preg, ins->ops[1].u.preg,
                                      ins->ops[2].u.imm, ins->width, ins->is_signed,
                                      ins->aux_id2 == 8u, ins->addr_mode);

        case MI_A64_STR:
            return enc_ldr_str_imm(ctx, false, ins->ops[0].u.preg, ins->ops[1].u.preg,
                                   ins->ops[2].u.imm, ins->width, false, ins->addr_mode);

        case MI_A64_LDR_REG:
        case MI_A64_STR_REG:
            enc_ldr_str_reg_ex(ctx, ins->op == MI_A64_LDR_REG,
                               ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg,
                               ins->width, ins->is_signed,
                               ins->op == MI_A64_LDR_REG && ins->aux_id2 == 8u,
                               ins->aux_width, ins->aux_lane2);
            return true;

        case MI_A64_LDP:
        case MI_A64_STP:
            return enc_ldp_stp(ctx, ins->op == MI_A64_LDP,
                               ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.preg,
                               ins->ops[3].u.imm, ins->width, ins->addr_mode);

        case MI_A64_SYM_ADDR: {
            uint32_t rd = gp_num(ins->ops[0].u.preg);
            const char *name = ins->ops[1].u.sym.name;
            if (name && strncmp(name, "__pir_lsda_", 11) == 0) {
                /* Table-driven unwind LSDA requires the assembly emitter path. */
                return false;
            }
            bool use_got     = ins->ops[1].u.sym.use_got;
            uint32_t sym_idx = pir_obj_find_or_add_sym(ctx->base.obj, name, false);
            PirObjFormat fmt = pir_asm_obj_format(target);
            uint64_t p0 = a64_pos(ctx);
            emit32(ctx, 0x90000000u | rd); /* ADRP rd, sym */
            uint64_t p1 = a64_pos(ctx);
            if (use_got && fmt != PIR_OBJ_COFF) {
                /* LDR rd, [rd, :got_lo12:sym] */
                emit32(ctx, 0xF9400000u | (rd << 5u) | rd);
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p0, sym_idx, PIR_REL_A64_GOT_PG21, 0);
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p1, sym_idx, PIR_REL_A64_GOT_LO12, 0);
            } else {
                /* ADD rd, rd, :lo12:sym */
                emit32(ctx, 0x91000000u | (rd << 5u) | rd);
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p0, sym_idx, PIR_REL_A64_ADR_PREL_PG21, 0);
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p1, sym_idx, PIR_REL_A64_ADD_LO12, 0);
            }
            return true;
        }

        case MI_A64_TLS_ADDR: {
            const char *name = ins->ops[1].u.sym.name;
            uint32_t sym_idx = pir_obj_find_or_add_sym(ctx->base.obj, name, false);
            PirObjFormat fmt = pir_asm_obj_format(target);
            if (fmt == PIR_OBJ_MACHO) {
                uint64_t p0 = a64_pos(ctx);
                emit32(ctx, 0x90000000u | 0u);          /* adrp x0, sym@TLVPPAGE */
                uint64_t p1 = a64_pos(ctx);
                emit32(ctx, 0xF9400000u | (0u << 5u));  /* ldr x0, [x0, sym@TLVPPAGEOFF] */
                emit32(ctx, 0xF9400008u);               /* ldr x8, [x0] */
                emit32(ctx, 0xD63F0100u);               /* blr x8 */
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p0, sym_idx, PIR_REL_A64_TLVP_PG21, 0);
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p1, sym_idx, PIR_REL_A64_TLVP_LO12, 0);
            } else if (fmt == PIR_OBJ_COFF) {
                uint32_t rd = gp_num(ins->ops[0].u.preg);
                uint32_t ti_sym = pir_obj_find_or_add_sym(ctx->base.obj, "_tls_index", false);
                uint64_t p0 = a64_pos(ctx);
                emit32(ctx, 0x90000000u | 16u); /* adrp x16, _tls_index */
                uint64_t p1 = a64_pos(ctx);
                emit32(ctx, 0xB9400000u | (16u << 5u) | 16u); /* ldr w16, [x16, :lo12:_tls_index] */
                enc_ldr_str_imm(ctx, true, A64_GP(17u), A64_GP(18u), 88, 8u, false, MADDR_OFFSET); /* ldr x17, [x18, #88] */
                enc_ldr_str_reg(ctx, true, A64_GP(16u), A64_GP(17u), A64_GP(16u), 8u, false, 3u, 0u); /* ldr x16, [x17, x16, lsl #3] */
                uint64_t p2 = a64_pos(ctx);
                emit32(ctx, 0x91400000u | (16u << 5u) | 16u); /* add x16, x16, :secrel_hi12:sym (lsl #12) */
                uint64_t p3 = a64_pos(ctx);
                emit32(ctx, 0x91000000u | (16u << 5u) | rd);  /* add rd, x16, :secrel_lo12:sym */
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p0, ti_sym, PIR_REL_A64_ADR_PREL_PG21, 0);
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p1, ti_sym, PIR_REL_A64_LDST32_LO12, 0);
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p2, sym_idx, PIR_REL_A64_SECREL_HI12, 0);
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p3, sym_idx, PIR_REL_A64_SECREL_LO12, 0);
            } else if (ins->ops[1].u.sym.use_got) {
                uint32_t rd = gp_num(ins->ops[0].u.preg);
                uint64_t p0 = a64_pos(ctx);
                emit32(ctx, 0x90000000u | 16u);               /* adrp x16, :gottprel:sym */
                uint64_t p1 = a64_pos(ctx);
                emit32(ctx, 0xF9400000u | (16u << 5u) | 16u); /* ldr x16, [x16, :gottprel_lo12:sym] */
                emit32(ctx, 0xD53BD040u | rd);                /* mrs rd, TPIDR_EL0 */
                enc_addsub_reg(ctx, 1u, false, false, rd, rd, 16u, 0u, 0u); /* add rd, rd, x16 */
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p0, sym_idx, PIR_REL_A64_TLS_IE_PG21, 0);
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p1, sym_idx, PIR_REL_A64_TLS_IE_LO12, 0);
            } else {
                uint32_t rd = gp_num(ins->ops[0].u.preg);
                emit32(ctx, 0xD53BD040u | rd);                /* mrs rd, TPIDR_EL0 */
                uint64_t p0 = a64_pos(ctx);
                emit32(ctx, 0x91400000u | (rd << 5u) | rd);   /* add rd, rd, :tprel_hi12:sym (lsl #12) */
                uint64_t p1 = a64_pos(ctx);
                emit32(ctx, 0x91000000u | (rd << 5u) | rd);   /* add rd, rd, :tprel_lo12_nc:sym */
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p0, sym_idx, PIR_REL_A64_TLS_LE_HI12, 0);
                pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p1, sym_idx, PIR_REL_A64_TLS_LE_LO12, 0);
            }
            return true;
        }

        case MI_A64_LDAR: {
            uint32_t sz = (ins->width == 1u) ? 0u : (ins->width == 2u) ? 1u
                        : (ins->width == 4u) ? 2u : 3u;
            emit32(ctx, (sz << 30u) | 0x08DFFC00u
                      | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_STLR: {
            uint32_t sz = (ins->width == 1u) ? 0u : (ins->width == 2u) ? 1u
                        : (ins->width == 4u) ? 2u : 3u;
            emit32(ctx, (sz << 30u) | 0x089FFC00u
                      | (gp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_DMB: {
            PirMemOrder ord = (PirMemOrder)ins->aux_id;
            /* DMB ISHLD = 0xD50339BF (CRm=9), DMB ISH = 0xD5033BBF (CRm=11) */
            emit32(ctx, (ord == PIR_ORDER_ACQUIRE) ? 0xD50339BFu : 0xD5033BBFu);
            return true;
        }

        case MI_A64_ATOMIC_RMW: {
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            if (rop != PIR_RMW_ADD && rop != PIR_RMW_SUB && rop != PIR_RMW_AND &&
                rop != PIR_RMW_OR  && rop != PIR_RMW_XOR && rop != PIR_RMW_XCHG) {
                return false;
            }
            uint32_t sz  = (ins->width == 1u) ? 0u : (ins->width == 2u) ? 1u
                         : (ins->width == 4u) ? 2u : 3u;
            uint32_t rsf = (ins->width > 4u) ? 1u : 0u;
            uint32_t r0  = gp_num(ins->ops[0].u.preg);
            uint32_t r1  = gp_num(ins->ops[1].u.preg);
            uint32_t r2  = gp_num(ins->ops[2].u.preg);
            PirMemOrder ord = (PirMemOrder)ins->aux_id2;
            bool acq = (ord == PIR_ORDER_ACQUIRE || ord == PIR_ORDER_ACQ_REL || ord == PIR_ORDER_SEQ_CST);
            bool rel = (ord == PIR_ORDER_RELEASE || ord == PIR_ORDER_ACQ_REL || ord == PIR_ORDER_SEQ_CST);
            /* loop: ld(a)xr r0, [r1] */
            emit32(ctx, (sz << 30u) | 0x085F7C00u | (acq ? (1u << 15u) : 0u) | (r1 << 5u) | r0);
            switch (rop) {
                case PIR_RMW_ADD:  enc_addsub_reg(ctx, rsf, false, false, 16u, r0, r2, 0u, 0u); break;
                case PIR_RMW_SUB:  enc_addsub_reg(ctx, rsf, true,  false, 16u, r0, r2, 0u, 0u); break;
                case PIR_RMW_AND:  emit32(ctx, (rsf << 31u) | 0x0A000000u | (r2 << 16u) | (r0 << 5u) | 16u); break;
                case PIR_RMW_OR:   emit32(ctx, (rsf << 31u) | 0x2A000000u | (r2 << 16u) | (r0 << 5u) | 16u); break;
                case PIR_RMW_XOR:  emit32(ctx, (rsf << 31u) | 0x4A000000u | (r2 << 16u) | (r0 << 5u) | 16u); break;
                case PIR_RMW_XCHG: enc_mov_rr(ctx, rsf, 16u, r2, false, false); break;
                case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S: case PIR_RMW_MAX_U:
                    return false;
            }
            /* st(l)xr w17, r16, [r1] */
            emit32(ctx, (sz << 30u) | 0x08007C00u | (17u << 16u) | (rel ? (1u << 15u) : 0u)
                      | (r1 << 5u) | 16u);
            /* cbnz w17, loop (-3 insts) */
            emit32(ctx, 0x35000000u | (((uint32_t)(-3) & 0x7FFFFu) << 5u) | 17u);
            return true;
        }

        case MI_A64_ATOMIC_CAS: {
            uint32_t sz  = (ins->width == 1u) ? 0u : (ins->width == 2u) ? 1u
                         : (ins->width == 4u) ? 2u : 3u;
            uint32_t rsf = (ins->width > 4u) ? 1u : 0u;
            uint32_t r0  = gp_num(ins->ops[0].u.preg); /* dst_old */
            uint32_t r1  = gp_num(ins->ops[1].u.preg); /* dst_ok */
            uint32_t r2  = gp_num(ins->ops[2].u.preg); /* ptr */
            uint32_t r3  = gp_num(ins->ops[3].u.preg); /* expected */
            uint32_t r4  = gp_num(ins->ops[4].u.preg); /* desired */
            PirMemOrder ord = (PirMemOrder)ins->aux_id;
            bool acq = (ord == PIR_ORDER_ACQUIRE || ord == PIR_ORDER_ACQ_REL || ord == PIR_ORDER_SEQ_CST);
            bool rel = (ord == PIR_ORDER_RELEASE || ord == PIR_ORDER_ACQ_REL || ord == PIR_ORDER_SEQ_CST);
            /* 0: ld(a)xr r0, [r2] */
            emit32(ctx, (sz << 30u) | 0x085F7C00u | (acq ? (1u << 15u) : 0u) | (r2 << 5u) | r0);
            /* 1: cmp r0, r3 */
            enc_addsub_reg(ctx, rsf, true, true, 31u, r0, r3, 0u, 0u);
            /* 2: b.ne fail (+5 -> idx 7) */
            emit32(ctx, 0x54000000u | (5u << 5u) | a64_cc(MCOND_NE));
            /* 3: st(l)xr w16, r4, [r2] */
            emit32(ctx, (sz << 30u) | 0x08007C00u | (16u << 16u) | (rel ? (1u << 15u) : 0u)
                      | (r2 << 5u) | r4);
            /* 4: cbnz w16, loop (-4 -> idx 0) */
            emit32(ctx, 0x35000000u | (((uint32_t)(-4) & 0x7FFFFu) << 5u) | 16u);
            /* 5: movz w(r1), #1 */
            enc_movz(ctx, 0u, r1, 1u, 0u);
            /* 6: b done (+3 -> idx 9) */
            emit32(ctx, 0x14000003u);
            /* 7 (fail): clrex */
            emit32(ctx, 0xD5033F5Fu);
            /* 8: movz w(r1), #0 */
            enc_movz(ctx, 0u, r1, 0u, 0u);
            /* 9 (done): */
            return true;
        }

        /* ---- Scalar Floating-Point ---- */

        case MI_A64_FMOV_RR: {
            uint32_t d = fp_num(ins->ops[0].u.preg);
            uint32_t n = fp_num(ins->ops[1].u.preg);
            /* 0-cycle register-rename vector move: MOV vd.16b, vn.16b (ORR vd.16b, vn.16b, vn.16b) */
            emit32(ctx, 0x4EA01C00u | (n << 16u) | (n << 5u) | d);
            return true;
        }

        case MI_A64_FMOV_IMM: {
            uint32_t ftype = (ins->width == 8u) ? 1u : 0u;
            uint32_t d     = fp_num(ins->ops[0].u.preg);
            int64_t  enc   = ins->ops[1].u.imm;
            if (enc < 0) {
                /* FMOV s/d, wzr/xzr */
                emit32(ctx, (sf << 31u) | 0x1E270000u | (ftype << 22u) | (31u << 5u) | d);
            } else {
                /* FMOV (scalar, immediate) */
                uint32_t imm8 = (uint32_t)enc & 0xFFu;
                emit32(ctx, 0x1E201000u | (ftype << 22u) | (imm8 << 13u) | d);
            }
            return true;
        }

        case MI_A64_FMOV_G2F: {
            uint32_t ftype = (ins->width == 8u) ? 1u : 0u;
            emit32(ctx, (sf << 31u) | 0x1E270000u | (ftype << 22u)
                      | (gp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_FMOV_F2G: {
            uint32_t ftype = (ins->width == 8u) ? 1u : 0u;
            emit32(ctx, (sf << 31u) | 0x1E260000u | (ftype << 22u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_FADD: case MI_A64_FSUB: case MI_A64_FMUL: case MI_A64_FDIV:
        case MI_A64_FMINNM: case MI_A64_FMAXNM: {
            static const uint8_t OPC[MI_A64_FMAXNM - MI_A64_FADD + 1u] = {
                [MI_A64_FADD - MI_A64_FADD]   = 0x2u, [MI_A64_FSUB - MI_A64_FADD]   = 0x3u,
                [MI_A64_FMUL - MI_A64_FADD]   = 0x0u, [MI_A64_FDIV - MI_A64_FADD]   = 0x1u,
                [MI_A64_FMINNM - MI_A64_FADD] = 0x7u, [MI_A64_FMAXNM - MI_A64_FADD] = 0x6u,
            };
            uint32_t ftype = (ins->width == 8u) ? 1u : 0u;
            uint32_t opc   = OPC[(unsigned)ins->op - MI_A64_FADD];
            emit32(ctx, 0x1E200800u | (ftype << 22u) | (fp_num(ins->ops[2].u.preg) << 16u)
                      | (opc << 12u) | (fp_num(ins->ops[1].u.preg) << 5u)
                      | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_FMADD: {
            /* aux_id: 0=fmadd(0,0), 1=fmsub(0,1), 2=fnmsub(1,1), 3=fnmadd(1,0) */
            static const uint32_t BITS[4] = { 0u, 0x00008000u, 0x00208000u, 0x00200000u };
            uint32_t ftype = (ins->width == 8u) ? 1u : 0u;
            uint32_t fb    = (ins->aux_id < 4u) ? BITS[ins->aux_id] : 0u;
            emit32(ctx, 0x1F000000u | (ftype << 22u) | fb
                      | (fp_num(ins->ops[2].u.preg) << 16u)
                      | (fp_num(ins->ops[3].u.preg) << 10u) | (fp_num(ins->ops[1].u.preg) << 5u)
                      | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_FNEG: case MI_A64_FABS: case MI_A64_FSQRT:
        case MI_A64_FRINTM: case MI_A64_FRINTP: case MI_A64_FRINTZ: case MI_A64_FRINTA: {
            static const uint8_t OPC[MI_A64_FRINTA - MI_A64_FNEG + 1u] = {
                [MI_A64_FNEG - MI_A64_FNEG]   = 0x02u, [MI_A64_FABS - MI_A64_FNEG]   = 0x01u,
                [MI_A64_FSQRT - MI_A64_FNEG]  = 0x03u, [MI_A64_FRINTM - MI_A64_FNEG] = 0x0Au,
                [MI_A64_FRINTP - MI_A64_FNEG] = 0x09u, [MI_A64_FRINTZ - MI_A64_FNEG] = 0x0Bu,
                [MI_A64_FRINTA - MI_A64_FNEG] = 0x0Cu,
            };
            uint32_t ftype = (ins->width == 8u) ? 1u : 0u;
            uint32_t opc   = OPC[(unsigned)ins->op - MI_A64_FNEG];
            emit32(ctx, 0x1E204000u | (ftype << 22u) | (opc << 15u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_FCMP: {
            uint32_t ftype = (ins->width == 8u) ? 1u : 0u;
            emit32(ctx, 0x1E202000u | (ftype << 22u) | (fp_num(ins->ops[1].u.preg) << 16u)
                      | (fp_num(ins->ops[0].u.preg) << 5u));
            return true;
        }

        case MI_A64_FCSEL: {
            uint32_t ftype = (ins->width == 8u) ? 1u : 0u;
            emit32(ctx, 0x1E200C00u | (ftype << 22u) | (fp_num(ins->ops[2].u.preg) << 16u)
                      | (a64_cc(ins->ops[3].u.cond) << 12u) | (fp_num(ins->ops[1].u.preg) << 5u)
                      | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_FCVT: {
            /* dst width = ins->width (8->f64 from f32, 4->f32 from f64) */
            uint32_t src_ftype = (ins->width == 8u) ? 0u : 1u;
            uint32_t opc       = (ins->width == 8u) ? 0x05u : 0x04u;
            emit32(ctx, 0x1E204000u | (src_ftype << 22u) | (opc << 15u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_SCVTF: case MI_A64_UCVTF: {
            uint32_t ftype = (ins->width == 8u) ? 1u : 0u;
            uint32_t gsf   = (ins->aux_width > 4u) ? 1u : 0u;
            uint32_t opc   = (ins->op == MI_A64_SCVTF) ? 0x2u : 0x3u;
            emit32(ctx, (gsf << 31u) | 0x1E200000u | (ftype << 22u) | (opc << 16u)
                      | (gp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_FCVTZS: case MI_A64_FCVTZU: {
            uint32_t ftype = (ins->aux_width == 8u) ? 1u : 0u;
            uint32_t opc   = (ins->op == MI_A64_FCVTZS) ? 0x0u : 0x1u;
            uint32_t base  = (ins->aux_id == 1u) ? 0x1E300000u
                           : (ins->aux_id == 2u) ? 0x1E280000u
                                                 : 0x1E380000u;
            emit32(ctx, (sf << 31u) | base | (ftype << 22u) | (opc << 16u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        /* ---- NEON SIMD ---- */

        case MI_A64_VADD: case MI_A64_VSUB: case MI_A64_VMUL: case MI_A64_VUQSUB:
        case MI_A64_VSMIN: case MI_A64_VSMAX: case MI_A64_VUMIN: case MI_A64_VUMAX:
        case MI_A64_VCMEQ: case MI_A64_VCMGT: case MI_A64_VCMGE:
        case MI_A64_VCMHI: case MI_A64_VCMHS:
        case MI_A64_VSHL_S: case MI_A64_VSHL_U: {
            uint32_t q = 0u, sz = 0u;
            neon_arr_bits(ins->arr, &q, &sz);
            if ((ins->op == MI_A64_VSMIN || ins->op == MI_A64_VSMAX ||
                 ins->op == MI_A64_VUMIN || ins->op == MI_A64_VUMAX) && sz == 3u) {
                return false;
            }
            emit32(ctx, a64_neon_base(ins->op) | (q << 30u) | (sz << 22u)
                      | (fp_num(ins->ops[2].u.preg) << 16u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VREV64: {
            uint32_t q = 0u, sz = 0u;
            neon_arr_bits(ins->arr, &q, &sz);
            if (sz == 3u) return false;
            emit32(ctx, 0x0E200800u | (q << 30u) | (sz << 22u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VEXT: {
            uint32_t rd   = fp_num(ins->ops[0].u.preg);
            uint32_t rn   = fp_num(ins->ops[1].u.preg);
            uint32_t rm   = fp_num(ins->ops[2].u.preg);
            uint32_t q    = (ins->width == 8u) ? 0u : 1u;
            uint32_t imm4 = (uint32_t)ins->aux_width & (q ? 0xFu : 0x7u);
            emit32(ctx, 0x2E000000u | (q << 30u) | (rm << 16u) | (imm4 << 11u) | (rn << 5u) | rd);
            return true;
        }

        case MI_A64_VSHL_IMM:
        case MI_A64_VSHR_U_IMM:
        case MI_A64_VSHR_S_IMM: {
            uint32_t q = 0u, sz = 0u;
            neon_arr_bits(ins->arr, &q, &sz);
            uint32_t esize = 8u << sz;
            int64_t sh = ins->ops[2].u.imm;
            uint32_t base = 0u;
            uint32_t immh_immb = 0u;
            if (ins->op == MI_A64_VSHL_IMM) {
                if (sh < 0 || (uint64_t)sh >= (uint64_t)esize) return false;
                base = 0x0F005400u;
                immh_immb = esize + (uint32_t)sh;
            } else {
                if (sh < 1 || (uint64_t)sh > (uint64_t)esize) return false;
                base = (ins->op == MI_A64_VSHR_U_IMM) ? 0x2F000400u : 0x0F000400u;
                immh_immb = 2u * esize - (uint32_t)sh;
            }
            emit32(ctx, (q << 30u) | base | ((immh_immb & 0x7Fu) << 16u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VMLA: {
            uint32_t q = 0u, sz = 0u;
            neon_arr_bits(ins->arr, &q, &sz);
            uint32_t base = ins->aux_id ? 0x2E209400u : 0x0E209400u;
            emit32(ctx, base | (q << 30u) | (sz << 22u)
                      | (fp_num(ins->ops[2].u.preg) << 16u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VSMULL: case MI_A64_VUMULL:
        case MI_A64_VSMLAL: case MI_A64_VUMLAL: {
            uint32_t nsz = (ins->arr == MARR_8H) ? 0u
                         : (ins->arr == MARR_4S) ? 1u : 2u;
            uint32_t base = (ins->op == MI_A64_VSMULL) ? 0x0E20C000u
                          : (ins->op == MI_A64_VUMULL) ? 0x2E20C000u
                          : (ins->op == MI_A64_VSMLAL) ? (ins->aux_id ? 0x0E20A000u : 0x0E208000u)
                                                       : (ins->aux_id ? 0x2E20A000u : 0x2E208000u);
            emit32(ctx, base | (nsz << 22u)
                      | (fp_num(ins->ops[2].u.preg) << 16u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VAND:
            if (ins->aux_id == 1u) {
                /* NEON BIC (vector, immediate): bic vd.{4h,8h,2s,4s}, #imm8 [, lsl #s] */
                uint32_t q = 0u, sz = 0u;
                neon_arr_bits(ins->arr, &q, &sz);
                uint32_t imm8  = (uint32_t)ins->ops[1].u.imm & 0xFFu;
                uint32_t abc   = (imm8 >> 5u) & 7u;
                uint32_t defgh = imm8 & 0x1Fu;
                uint32_t sh    = (uint32_t)(ins->aux_width / 8u) & 3u;
                uint32_t cmode = (sz == 1u) ? (0x9u | ((sh & 1u) << 1u))
                                            : (0x1u | (sh << 1u));
                emit32(ctx, 0x2F000400u | (q << 30u) | (abc << 16u) | (cmode << 12u)
                          | (defgh << 5u) | fp_num(ins->ops[0].u.preg));
                return true;
            }
            /* fall through */
        case MI_A64_VORR: case MI_A64_VEOR: case MI_A64_VBIT: {
            uint32_t q = 0u, sz = 0u;
            neon_arr_bits(ins->arr, &q, &sz);
            (void)sz;
            emit32(ctx, a64_neon_base(ins->op) | (q << 30u)
                      | (fp_num(ins->ops[2].u.preg) << 16u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VFADD: case MI_A64_VFSUB: case MI_A64_VFMUL: case MI_A64_VFMLA: case MI_A64_VFDIV:
        case MI_A64_VFCMEQ: case MI_A64_VFCMGT: case MI_A64_VFCMGE: {
            uint32_t q = 0u, sz = 0u;
            neon_arr_bits(ins->arr, &q, &sz);
            uint32_t fsz  = (sz == 3u) ? 1u : 0u; /* 0=f32, 1=f64 */
            uint32_t base = a64_neon_base(ins->op)
                          | ((ins->op == MI_A64_VFMLA && ins->aux_id) ? 0x00800000u : 0u);
            emit32(ctx, base | (q << 30u) | (fsz << 22u)
                      | (fp_num(ins->ops[2].u.preg) << 16u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VMVN: {
            uint32_t q = 0u, sz = 0u;
            neon_arr_bits(ins->arr, &q, &sz);
            (void)sz;
            emit32(ctx, 0x2E205800u | (q << 30u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VNEG:
        case MI_A64_VABS: {
            uint32_t q = 0u, sz = 0u;
            neon_arr_bits(ins->arr, &q, &sz);
            uint32_t base = (ins->op == MI_A64_VABS) ? 0x0E20B800u : 0x2E20B800u;
            emit32(ctx, base | (q << 30u) | (sz << 22u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VUABDL:
        case MI_A64_VUABAL: {
            uint32_t base = (ins->op == MI_A64_VUABAL) ? 0x2E205000u : 0x2E207000u;
            emit32(ctx, base | (fp_num(ins->ops[2].u.preg) << 16u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VFNEG: case MI_A64_VFABS: case MI_A64_VSCVTF: case MI_A64_VUCVTF:
        case MI_A64_VFCVTZS: case MI_A64_VFCVTZU: {
            uint32_t q = 0u, sz = 0u;
            neon_arr_bits(ins->arr, &q, &sz);
            uint32_t fsz = (sz == 3u) ? 1u : 0u;
            emit32(ctx, a64_neon_base(ins->op) | (q << 30u) | (fsz << 22u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VDUP_GP: {
            uint32_t q = 0u, sz = 0u;
            neon_arr_bits(ins->arr, &q, &sz);
            uint32_t i5 = neon_imm5(ins->arr, 0u);
            emit32(ctx, 0x0E000C00u | (q << 30u) | (i5 << 16u)
                      | (gp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VDUP_LANE: {
            uint32_t q = 0u, sz = 0u;
            neon_arr_bits(ins->arr, &q, &sz);
            uint32_t i5 = neon_imm5(ins->arr, 0u);
            emit32(ctx, 0x0E000400u | (q << 30u) | (i5 << 16u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VUMOV: {
            uint32_t q = (ins->arr == MARR_2D) ? 1u : 0u;
            uint32_t i5 = neon_imm5(ins->arr, ins->aux_width);
            emit32(ctx, 0x0E003C00u | (q << 30u) | (i5 << 16u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VFMOV_LANE: {
            /* DUP (scalar): 0x5E000400 | (imm5<<16) | (rn<<5) | rd */
            uint32_t i5 = neon_imm5(ins->arr, ins->aux_width);
            emit32(ctx, 0x5E000400u | (i5 << 16u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VINS_GP: {
            uint32_t i5 = neon_imm5(ins->arr, ins->aux_width);
            emit32(ctx, 0x4E001C00u | (i5 << 16u)
                      | (gp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VINS_LANE: {
            uint32_t i5 = neon_imm5(ins->arr, ins->aux_width);
            uint32_t i4 = neon_imm4_lane(ins->arr, ins->aux_lane2);
            emit32(ctx, 0x6E000400u | (i5 << 16u) | (i4 << 11u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_A64_VCNT:
            /* CNT Vd.8B, Vn.8B: 0x0E205800 */
            emit32(ctx, 0x0E205800u | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;

        case MI_A64_VADDV: {
            /* ADDV <V><d>, <Vn>.<T>: 0x0E31B800 | (Q<<30) | (size<<22) | (Rn<<5) | Rd */
            MVecArr a = (ins->arr == MARR_NONE) ? MARR_8B : ins->arr;
            uint32_t q = 0u, sz = 0u;
            neon_arr_bits(a, &q, &sz);
            if (sz == 3u || (sz == 2u && q == 0u)) return false;
            emit32(ctx, 0x0E31B800u | (q << 30u) | (sz << 22u)
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_VEC_CVT: {
            static const uint32_t VEC_CVT_BASE[] = {
                [PIR_VCVT_SEXT_B2H]    = 0x0F08A400u, /* sxtl  vD.8h, vN.8b */
                [PIR_VCVT_SEXT_H2W]    = 0x0F10A400u, /* sxtl  vD.4s, vN.4h */
                [PIR_VCVT_SEXT_W2D]    = 0x0F20A400u, /* sxtl  vD.2d, vN.2s */
                [PIR_VCVT_ZEXT_B2H]    = 0x2F08A400u, /* uxtl  vD.8h, vN.8b */
                [PIR_VCVT_ZEXT_H2W]    = 0x2F10A400u, /* uxtl  vD.4s, vN.4h */
                [PIR_VCVT_ZEXT_W2D]    = 0x2F20A400u, /* uxtl  vD.2d, vN.2s */
                [PIR_VCVT_TRUNC_H2B]   = 0x0E212800u, /* xtn   vD.8b, vN.8h */
                [PIR_VCVT_TRUNC_W2H]   = 0x0E612800u, /* xtn   vD.4h, vN.4s */
                [PIR_VCVT_TRUNC_D2W]   = 0x0EA12800u, /* xtn   vD.2s, vN.2d */
                [PIR_VCVT_FPEXT_S2D]   = 0x0E617800u, /* fcvtl vD.2d, vN.2s */
                [PIR_VCVT_FPTRUNC_D2S] = 0x0E616800u, /* fcvtn vD.2s, vN.2d */
            };
            if (ins->aux_id >= sizeof(VEC_CVT_BASE) / sizeof(VEC_CVT_BASE[0]) ||
                VEC_CVT_BASE[ins->aux_id] == 0u) return false;
            emit32(ctx, VEC_CVT_BASE[ins->aux_id]
                      | (fp_num(ins->ops[1].u.preg) << 5u) | fp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_VEC_SHUFFLE: {
            uint32_t rd = fp_num(ins->ops[0].u.preg);
            uint32_t rn = fp_num(ins->ops[1].u.preg);
            uint32_t rm = fp_num(ins->ops[2].u.preg);
            if (ins->aux_id >= 1u && ins->aux_id <= 4u) {
                static const uint32_t OP[4] = { 1u, 5u, 3u, 7u }; /* uzp1, uzp2, zip1, zip2 */
                uint32_t q = 0u, sz = 0u;
                neon_arr_bits(ins->arr, &q, &sz);
                emit32(ctx, 0x0E000800u | (q << 30u) | (sz << 22u)
                          | (rm << 16u) | (OP[ins->aux_id - 1u] << 12u) | (rn << 5u) | rd);
                return true;
            }
            uint32_t q    = (ins->width == 8u) ? 0u : 1u;
            uint32_t imm4 = (uint32_t)ins->aux_width & (q ? 0xFu : 0x7u);
            /* EXT Vd.<8B|16B>, Vn.<8B|16B>, Vm.<8B|16B>, #imm */
            emit32(ctx, 0x2E000000u | (q << 30u) | (rm << 16u) | (imm4 << 11u) | (rn << 5u) | rd);
            return true;
        }

        /* ---- Control Flow ---- */

        case MI_A64_B:
            enc_b_block(ctx, a64_redir(ctx, ins->ops[0].u.block_id));
            return true;

        case MI_A64_BCOND:
            enc_bcond_block(ctx, ins->ops[0].u.cond, a64_redir(ctx, ins->ops[1].u.block_id));
            return true;

        case MI_A64_CBZ:
        case MI_A64_CBNZ:
            enc_cbz_block(ctx, sf, ins->op == MI_A64_CBNZ,
                          gp_num(ins->ops[0].u.preg), a64_redir(ctx, ins->ops[1].u.block_id));
            return true;

        case MI_A64_TBZ:
        case MI_A64_TBNZ:
            enc_tbz_block(ctx, ins->op == MI_A64_TBNZ, gp_num(ins->ops[0].u.preg),
                          (uint32_t)ins->ops[1].u.imm & 63u,
                          a64_redir(ctx, ins->ops[2].u.block_id));
            return true;

        case MI_A64_BL: {
            if (ins->aux_id > 0u) return false; /* Unwind landing-pad LSDA requires asm path */
            uint64_t pos = a64_pos(ctx);
            uint32_t sym_idx = pir_obj_find_or_add_sym(ctx->base.obj, ins->ops[0].u.sym.name, false);
            emit32(ctx, 0x94000000u);
            pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, pos, sym_idx, PIR_REL_A64_CALL26, 0);
            return true;
        }

        case MI_A64_BLR:
            if (ins->aux_id > 0u) return false; /* Unwind landing-pad LSDA requires asm path */
            emit32(ctx, 0xD63F0000u | (gp_num(ins->ops[0].u.preg) << 5u));
            return true;

        case MI_A64_TAIL_B: {
            uint64_t pos = a64_pos(ctx);
            uint32_t sym_idx = pir_obj_find_or_add_sym(ctx->base.obj, ins->ops[0].u.sym.name, false);
            emit32(ctx, 0x14000000u);
            pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, pos, sym_idx, PIR_REL_A64_JUMP26, 0);
            return true;
        }

        case MI_A64_TAIL_BR:
            emit32(ctx, 0xD61F0000u | (gp_num(ins->ops[0].u.preg) << 5u));
            return true;

        case MI_A64_SWITCH_TBL: {
            uint32_t sw_sf = (ins->width == 4u) ? 0u : 1u;
            uint32_t r0   = gp_num(ins->ops[0].u.preg);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t idx_reg = 16u;
            if (jt->min_val == 0) {
                idx_reg = r0;
            } else if (jt->min_val > 0 && jt->min_val <= 4095) {
                enc_addsub_imm(ctx, sw_sf, true, false, 16u, r0, jt->min_val);
            } else if (sw_sf != 0u && jt->min_val < 0 && jt->min_val >= -4095) {
                enc_addsub_imm(ctx, 1u, false, false, 16u, r0, -jt->min_val);
            } else {
                uint64_t mv = (uint64_t)jt->min_val;
                enc_movz(ctx, sw_sf, 17u, (uint16_t)(mv & 0xFFFFu), 0u);
                if ((mv >> 16u) & 0xFFFFu) enc_movk(ctx, sw_sf, 17u, (uint16_t)((mv >> 16u) & 0xFFFFu), 16u);
                if (sw_sf != 0u && ((mv >> 32u) & 0xFFFFu)) enc_movk(ctx, 1u, 17u, (uint16_t)((mv >> 32u) & 0xFFFFu), 32u);
                if (sw_sf != 0u && ((mv >> 48u) & 0xFFFFu)) enc_movk(ctx, 1u, 17u, (uint16_t)((mv >> 48u) & 0xFFFFu), 48u);
                enc_addsub_reg(ctx, sw_sf, true, false, 16u, r0, 17u, 0u, 0u);
            }
            if (!jt->skip_bounds_check) {
                uint32_t max_idx = jt->num_entries - 1u;
                if (max_idx <= 4095u) {
                    enc_addsub_imm(ctx, sw_sf, true, true, 31u, idx_reg, (int64_t)max_idx);
                } else {
                    enc_movz(ctx, sw_sf, 17u, (uint16_t)(max_idx & 0xFFFFu), 0u);
                    if (max_idx >> 16u) enc_movk(ctx, sw_sf, 17u, (uint16_t)(max_idx >> 16u), 16u);
                    enc_addsub_reg(ctx, sw_sf, true, true, 31u, idx_reg, 17u, 0u, 0u);
                }
                enc_bcond_block(ctx, MCOND_HI, a64_redir(ctx, jt->default_blk));
            }

            if (!ctx->need_branch_relax) {
                /* Jump tables are emitted right after the function in the same text section;
                 * within +-1 MiB, a single PC-relative ADR x17 needs zero relocations. */
                uint64_t p0 = a64_pos(ctx);
                emit32(ctx, 0x10000000u | 17u); /* adr x17, JT (patched in fixup loop) */
                a64_add_fixup(ctx, A64_FIX_JT_ADR, p0, jtid, 0u);
            } else {
                /* Load jump table address into x17 via ADRP + ADD.
                 * On Mach-O, relocate against fn_sym + (jt_base - fn_start) so the jump table
                 * remains inside fn_sym's atom under MH_SUBSECTIONS_VIA_SYMBOLS. */
                uint64_t p0 = a64_pos(ctx);
                emit32(ctx, 0x90000000u | 17u); /* adrp x17, JT */
                uint64_t p1 = a64_pos(ctx);
                emit32(ctx, 0x91000000u | (17u << 5u) | 17u); /* add x17, x17, :lo12:JT */
                if (pir_asm_is_macho(target)) {
                    a64_add_fixup(ctx, A64_FIX_JT_ADRP, p0, jtid, 0u);
                    a64_add_fixup(ctx, A64_FIX_JT_ADD,  p1, jtid, 0u);
                } else {
                    uint32_t jt_sym = ctx->jt_syms[jtid];
                    pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p0, jt_sym, PIR_REL_A64_ADR_PREL_PG21, 0);
                    pir_obj_add_reloc(ctx->base.obj, ctx->cur_sec, p1, jt_sym, PIR_REL_A64_ADD_LO12, 0);
                }
            }

            if (ctx->use_jt16) {
                /* ldrsh x16, [x17, idx_reg, {uxtw|lsl} #1]: size=01, opc=10 (Xt), option=2(UXTW)/3(LSL), S=1 */
                emit32(ctx, (sw_sf ? 0x78A07800u : 0x78A05800u)
                          | (idx_reg << 16u) | (17u << 5u) | 16u);
                enc_addsub_reg(ctx, 1u, false, false, 16u, 17u, 16u, 0u, 2u); /* add x16, x17, x16, lsl #2 */
            } else {
                /* ldrsw x16, [x17, idx_reg, {uxtw|lsl} #2]: option=2(UXTW)/3(LSL), S=1 */
                emit32(ctx, (sw_sf ? 0xB8A07800u : 0xB8A05800u)
                          | (idx_reg << 16u) | (17u << 5u) | 16u);
                enc_addsub_reg(ctx, 1u, false, false, 16u, 17u, 16u, 0u, 0u); /* add x16, x17, x16 */
            }
            emit32(ctx, 0xD61F0200u); /* br x16 */
            return true;
        }

        case MI_A64_RET:
            emit32(ctx, 0xD65F03C0u);
            return true;

        case MI_A64_UDF:
            emit32(ctx, 0x00000000u);
            return true;

        default:
            return false;
    }
}

/* ---- PirCodeEmitter vtable callbacks for AArch64 Direct Object Emission ---- */

static uint64_t a64_est_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_A64_SWITCH_TBL:  return 16u;
        case MI_A64_ATOMIC_CAS:  return 10u;
        case MI_A64_ATOMIC_RMW:  return 6u;
        case MI_A64_TLS_ADDR:    return 6u;
        case MI_A64_SYM_ADDR:    return 2u;
        case MI_A64_TBZ:
        case MI_A64_TBNZ:        return 2u;
        case MI_A64_MOV_SP:
            return (ins->aux_id == 2u || ins->aux_id == 3u) ? 14u : 1u;
        default:
            return 1u;
    }
}

static uint64_t a64_build_est_offsets(const MFunc *mf, const bool *blk_skip,
                                      const bool *is_loop_hdr,
                                      uint64_t *blk_est_start, uint64_t *blk_est_end) {
    uint64_t cur = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        if (!blk_skip[b] && b > 0u && is_loop_hdr && is_loop_hdr[b]) {
            cur += 3u; /* Worst-case 16-byte alignment padding (up to 12 bytes = 3 insns) */
        }
        blk_est_start[b] = cur;
        if (!blk_skip[b]) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                cur += a64_est_inst_words(&blk->insts.data[j]);
            }
        }
        blk_est_end[b] = cur;
    }
    uint64_t total = cur;
    for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
        total += (uint64_t)mf->jtables.data[j].num_entries + 1u;
    }
    return total;
}

static bool a64_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    A64EncCtx *ctx = (A64EncCtx *)em->ctx;
    PirObj *obj = ctx->base.obj;
    const PirFunction *fn = mf->pir_fn;
    bool is_macho = pir_asm_is_macho(ctx->base.target);

    ctx->cur_sec = pir_obj_begin_func_section(obj, fn, false, 16u);
    uint64_t fn_start = a64_pos(ctx);
    PirObjSecSnap snap = pir_obj_snap_take(obj, ctx->cur_sec);
    uint32_t fn_sym = pir_obj_define_sym(obj, fn->name, false, ctx->cur_sec, fn_start, 0u,
                                         pir_obj_bind_from_linkage(fn->linkage), PIR_SYM_FUNC);

    uint32_t nblks = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    uint32_t *next_live_tbl = NULL;
    pir_asm_build_blk_redir(mf, MI_A64_B, &blk_redir, &blk_skip);
    pir_asm_build_next_live(mf, blk_redir, &next_live_tbl);
    ctx->blk_redir = blk_redir;
    pir_obj_fixup_clear(&ctx->fixups);

    /* Identify tight inner loop-header blocks (<= 64 insts, no calls) for 16B alignment. */
    bool     *is_loop_hdr  = (bool *)calloc((size_t)nblks + 1u, sizeof(bool));
    uint32_t *blk_inst_pfx = (uint32_t *)calloc((size_t)nblks + 1u, sizeof(uint32_t));
    uint32_t *blk_call_pfx = (uint32_t *)calloc((size_t)nblks + 1u, sizeof(uint32_t));
    if (!is_loop_hdr || !blk_inst_pfx || !blk_call_pfx) abort();
    for (uint32_t b = 0u; b < nblks; ++b) {
        uint32_t ic = 0u, cc = 0u;
        if (!blk_skip[b]) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_NOP) continue;
                ic++;
                if (ins->is_call || ins->op == MI_A64_BL || ins->op == MI_A64_BLR ||
                    ins->op == MI_A64_TLS_ADDR) {
                    cc++;
                }
            }
        }
        blk_inst_pfx[b + 1u] = blk_inst_pfx[b] + ic;
        blk_call_pfx[b + 1u] = blk_call_pfx[b] + cc;
    }
    for (uint32_t b = 0u; b < nblks; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_A64_B || ins->op == MI_A64_BCOND ||
                ins->op == MI_A64_CBZ || ins->op == MI_A64_CBNZ ||
                ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ) {
                uint32_t tgt_idx = (ins->op == MI_A64_B) ? 0u
                                 : (ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ) ? 2u : 1u;
                uint32_t dst = a64_redir(ctx, ins->ops[tgt_idx].u.block_id);
                if (dst > 0u && dst <= b && dst < nblks) {
                    uint32_t loop_insts = blk_inst_pfx[b + 1u] - blk_inst_pfx[dst];
                    uint32_t loop_calls = blk_call_pfx[b + 1u] - blk_call_pfx[dst];
                    if (loop_insts <= 64u && loop_calls == 0u) {
                        is_loop_hdr[dst] = true;
                    }
                }
            }
        }
    }
    free(blk_inst_pfx);
    free(blk_call_pfx);

    /* Pre-create local jump table symbols on ELF/COFF only. On Mach-O, jump tables
     * stay inside fn_sym's atom (no separate l_pir_jt_* symbol under MH_SUBSECTIONS_VIA_SYMBOLS). */
    ctx->jt_count = mf->jtables.len;
    ctx->jt_syms  = (!is_macho && ctx->jt_count)
                        ? (uint32_t *)malloc((size_t)ctx->jt_count * sizeof(uint32_t))
                        : NULL;
    if (!is_macho && ctx->jt_count && !ctx->jt_syms) abort();
    if (!is_macho) {
        for (uint32_t j = 0u; j < ctx->jt_count; ++j) {
            char jname[64];
            snprintf(jname, sizeof(jname), "l_pir_jt_%u_%u", mf->fn_index, j);
            ctx->jt_syms[j] = pir_obj_find_or_add_sym(obj, jname, true);
        }
    }

    uint64_t *jt_offs = ctx->jt_count ? (uint64_t *)calloc(ctx->jt_count, sizeof(uint64_t)) : NULL;
    if (ctx->jt_count && !jt_offs) abort();

    uint64_t *blk_est_start = nblks ? (uint64_t *)calloc(nblks, sizeof(uint64_t)) : NULL;
    uint64_t *blk_est_end   = nblks ? (uint64_t *)calloc(nblks, sizeof(uint64_t)) : NULL;
    if (nblks && (!blk_est_start || !blk_est_end)) abort();

    uint64_t est_insts = a64_build_est_offsets(mf, blk_skip, is_loop_hdr,
                                               blk_est_start, blk_est_end);
    ctx->blk_est_start     = blk_est_start;
    ctx->blk_est_end       = blk_est_end;
    ctx->nblks             = nblks;
    ctx->need_branch_relax = (est_insts * 4u > 524288u);
    ctx->need_tbz_relax    = ctx->need_branch_relax;
    ctx->use_jt16          = (est_insts * 4u < 96000u) && !ctx->need_branch_relax;

    uint64_t *blk_off = nblks ? (uint64_t *)calloc(nblks, sizeof(uint64_t)) : NULL;
    if (nblks && !blk_off) abort();

    bool ok = true;
    for (int attempt = 0; attempt < 4; ++attempt) {
        pir_obj_snap_restore(obj, &snap);
        pir_obj_fixup_clear(&ctx->fixups);
        ok = true;
        bool retry = false;

        for (uint32_t b = 0u; b < nblks && ok; ++b) {
            if (blk_skip[b]) continue;
            ctx->cur_blk = b;
            if (b > 0u && is_loop_hdr[b]) {
                pir_obj_sec_align(obj, ctx->cur_sec, 16u);
            }
            blk_off[b] = a64_pos(ctx);
            const MBlock *blk = &mf->blocks.data[b];
            uint32_t next_live = next_live_tbl ? next_live_tbl[b] : nblks;
            for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
                const MInst *ins = &blk->insts.data[j];
                /* Mirror arm64_asm.c branch-pair inversion optimization */
                if (j + 2u == blk->insts.len &&
                    (ins->op == MI_A64_BCOND || ins->op == MI_A64_CBZ || ins->op == MI_A64_CBNZ ||
                     ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ) &&
                    blk->insts.data[j + 1u].op == MI_A64_B) {
                    uint32_t tgt_idx = (ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ) ? 2u : 1u;
                    uint32_t tdst = a64_redir(ctx, ins->ops[tgt_idx].u.block_id);
                    uint32_t fdst = a64_redir(ctx, blk->insts.data[j + 1u].ops[0].u.block_id);
                    if (tdst == next_live || (fdst == b && tdst != b)) {
                        uint32_t inv_target = (tdst == next_live) ? fdst : b;
                        if (!(tdst == next_live && fdst == next_live)) {
                            MInst inv = *ins;
                            if (inv.op == MI_A64_BCOND)     inv.ops[0].u.cond = pir_asm_invert_cond(inv.ops[0].u.cond);
                            else if (inv.op == MI_A64_CBZ)  inv.op = MI_A64_CBNZ;
                            else if (inv.op == MI_A64_CBNZ) inv.op = MI_A64_CBZ;
                            else if (inv.op == MI_A64_TBZ)  inv.op = MI_A64_TBNZ;
                            else if (inv.op == MI_A64_TBNZ) inv.op = MI_A64_TBZ;
                            inv.ops[tgt_idx].u.block_id = inv_target;
                            ok = a64_encode_inst(ctx, mf, &inv);
                        }
                        if (ok && tdst != next_live) {
                            enc_b_block(ctx, tdst);
                        }
                        break;
                    }
                }
                if (ins->op == MI_A64_B && a64_redir(ctx, ins->ops[0].u.block_id) == next_live) {
                    continue;
                }
                ok = a64_encode_inst(ctx, mf, ins);
            }
        }

        /* Emit PC-relative switch jump tables right after function in text section */
        for (uint32_t j = 0u; j < ctx->jt_count && ok; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            /* 4-byte align each table so (dst_off - jt_base) is an exact multiple of 4. */
            pir_obj_sec_align(obj, ctx->cur_sec, 4u);
            uint64_t jt_base = a64_pos(ctx);
            jt_offs[j] = jt_base;
            if (!is_macho) {
                char jname[64];
                snprintf(jname, sizeof(jname), "l_pir_jt_%u_%u", mf->fn_index, j);
                pir_obj_define_sym(obj, jname, true, ctx->cur_sec, jt_base,
                                   (uint64_t)jt->num_entries * (ctx->use_jt16 ? 2u : 4u),
                                   PIR_SYM_LOCAL, PIR_SYM_OBJECT);
            }
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                uint32_t dst = a64_redir(ctx, jt->targets[k]);
                uint64_t ep  = a64_pos(ctx);
                if (ctx->use_jt16) {
                    pir_obj_emit_u16_le(obj, ctx->cur_sec, (uint16_t)0u);
                    a64_add_fixup(ctx, A64_FIX_JT_ENTRY16, ep, dst, jt_base);
                } else {
                    emit32(ctx, 0u);
                    a64_add_fixup(ctx, A64_FIX_JT_ENTRY, ep, dst, jt_base);
                }
            }
        }

        /* Resolve all intra-function branch & jump-table fixups with strict range checks */
        for (uint32_t fi = 0u; fi < ctx->fixups.len && ok; ++fi) {
            const PirObjFixup *fx = &ctx->fixups.data[fi];
            if (fx->kind == A64_FIX_JT_ADR) {
                uint64_t jt_base = jt_offs[fx->target];
                int64_t rel = (int64_t)jt_base - (int64_t)fx->pos;
                if (rel < -1048576 || rel > 1048575) {
                    if (!ctx->need_branch_relax) {
                        ctx->need_branch_relax = true;
                        ctx->need_tbz_relax    = true;
                        retry = true;
                        break;
                    }
                    ok = false;
                    break;
                }
                uint32_t imm21 = (uint32_t)(int32_t)rel & 0x1FFFFFu;
                uint32_t immlo = imm21 & 3u;
                uint32_t immhi = (imm21 >> 2u) & 0x7FFFFu;
                pir_obj_patch_u32_le(obj, ctx->cur_sec, fx->pos,
                                     0x10000000u | (immlo << 29u) | (immhi << 5u) | 17u);
            } else if (fx->kind == A64_FIX_JT_ADRP || fx->kind == A64_FIX_JT_ADD) {
                uint64_t jt_base = jt_offs[fx->target];
                int64_t addend = (int64_t)(jt_base - fn_start);
                if (addend < -8388608 || addend > 8388607) {
                    /* Mach-O ARM64_RELOC_ADDEND is signed 24-bit; fall back to ADR+NOP if in +-1 MiB. */
                    if (fx->kind == A64_FIX_JT_ADRP) {
                        int64_t rel = (int64_t)jt_base - (int64_t)fx->pos;
                        if (rel < -1048576 || rel > 1048575) {
                            ok = false;
                            break;
                        }
                        uint32_t imm21 = (uint32_t)(int32_t)rel & 0x1FFFFFu;
                        uint32_t immlo = imm21 & 3u;
                        uint32_t immhi = (imm21 >> 2u) & 0x7FFFFu;
                        pir_obj_patch_u32_le(obj, ctx->cur_sec, fx->pos,
                                             0x10000000u | (immlo << 29u) | (immhi << 5u) | 17u);
                        pir_obj_patch_u32_le(obj, ctx->cur_sec, fx->pos + 4u, 0xD503201Fu);
                    }
                } else {
                    PirObjRelocKind rk = (fx->kind == A64_FIX_JT_ADRP)
                        ? PIR_REL_A64_ADR_PREL_PG21
                        : PIR_REL_A64_ADD_LO12;
                    pir_obj_add_reloc(obj, ctx->cur_sec, fx->pos, fn_sym, rk, addend);
                }
            } else if (fx->kind == A64_FIX_JT_ENTRY16) {
                uint64_t dst_off = blk_off[fx->target];
                int64_t delta64 = (int64_t)dst_off - (int64_t)fx->aux;
                if ((delta64 & 3) != 0 || delta64 < -131072 || delta64 > 131068) {
                    if (ctx->use_jt16) {
                        ctx->use_jt16 = false;
                        retry = true;
                        break;
                    }
                    ok = false;
                    break;
                }
                int64_t scaled = delta64 / 4;
                pir_obj_patch_u16_le(obj, ctx->cur_sec, fx->pos, (uint16_t)(int16_t)scaled);
            } else if (fx->kind == A64_FIX_JT_ENTRY) {
                uint64_t dst_off = blk_off[fx->target];
                int64_t delta64 = (int64_t)dst_off - (int64_t)fx->aux;
                if (delta64 < INT32_MIN || delta64 > INT32_MAX) {
                    ok = false;
                    break;
                }
                pir_obj_patch_u32_le(obj, ctx->cur_sec, fx->pos, (uint32_t)(int32_t)delta64);
            } else {
                uint64_t dst_off = blk_off[fx->target];
                int64_t byte_delta = (int64_t)dst_off - (int64_t)fx->pos;
                if ((byte_delta & 3) != 0) {
                    ok = false;
                    break;
                }
                int64_t inst_delta = byte_delta / 4;
                const uint8_t *p = obj->secs[ctx->cur_sec].data + fx->pos;
                uint32_t orig = (uint32_t)p[0] | ((uint32_t)p[1] << 8u)
                              | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
                if (fx->kind == A64_FIX_B26) {
                    if (inst_delta < -33554432 || inst_delta > 33554431) {
                        ok = false;
                        break;
                    }
                    uint32_t patched = (orig & 0xFC000000u) | ((uint32_t)(int32_t)inst_delta & 0x03FFFFFFu);
                    pir_obj_patch_u32_le(obj, ctx->cur_sec, fx->pos, patched);
                } else if (fx->kind == A64_FIX_TBZ14) {
                    if (inst_delta < -8192 || inst_delta > 8191) {
                        if (!ctx->need_tbz_relax) {
                            ctx->need_tbz_relax = true;
                            retry = true;
                            break;
                        }
                        ok = false;
                        break;
                    }
                    uint32_t patched = (orig & 0xFFF8001Fu) | (((uint32_t)(int32_t)inst_delta & 0x3FFFu) << 5u);
                    pir_obj_patch_u32_le(obj, ctx->cur_sec, fx->pos, patched);
                } else {
                    if (inst_delta < -262144 || inst_delta > 262143) {
                        if (!ctx->need_branch_relax) {
                            ctx->need_branch_relax = true;
                            ctx->need_tbz_relax    = true;
                            retry = true;
                            break;
                        }
                        ok = false;
                        break;
                    }
                    uint32_t patched = (orig & 0xFF00001Fu) | (((uint32_t)(int32_t)inst_delta & 0x7FFFFu) << 5u);
                    pir_obj_patch_u32_le(obj, ctx->cur_sec, fx->pos, patched);
                }
            }
        }

        if (!retry) break;
    }

    pir_obj_set_sym_size(obj, fn_sym, a64_pos(ctx) - fn_start);

    pir_obj_fixup_free(&ctx->fixups);
    free(is_loop_hdr);
    free(blk_est_start);
    free(blk_est_end);
    free(jt_offs);
    free(blk_off);
    free(ctx->jt_syms);
    ctx->jt_syms       = NULL;
    ctx->jt_count      = 0u;
    ctx->blk_redir     = NULL;
    ctx->blk_est_start = NULL;
    ctx->blk_est_end   = NULL;
    ctx->nblks         = 0u;
    free(next_live_tbl);
    free(blk_redir);
    free(blk_skip);
    return ok;
}

void pir_arm64_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    A64EncCtx *ctx = (A64EncCtx *)calloc(1u, sizeof(A64EncCtx));
    if (!ctx) abort();
    pir_obj_std_emitter_setup(em, &ctx->base, obj, target, a64_obj_emit_function);
}
