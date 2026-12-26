/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * ARM Thumb-2 (ARMv7E-M, Cortex-M7 FPv5-D16 / Cortex-M3/M4) Direct ELF32
 * Machine-Code Encoder.
 *
 * Emits 16-bit Thumb and 32-bit Thumb-2 (two 16-bit LE halfwords: hw1 then hw2)
 * instructions plus VFPv5-D16 scalar floating-point instructions directly into
 * PirObj with ELF32 SHT_REL relocations (implicit addends encoded in-place).
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/thumb2/thumb2_common.h"
#include "obj/obj.h"
#include "target/target.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard ARM ELF32 SHT_REL relocation types (verified via clang/llvm-readelf) */
#define R_ARM_THM_CALL          10u
#define R_ARM_THM_JUMP24        30u
#define R_ARM_THM_MOVW_ABS_NC   47u
#define R_ARM_THM_MOVT_ABS      48u
#define R_ARM_TLS_LE32          108u

typedef enum {
    T2_FIX_B24 = 0,       /* 32-bit unconditional B.W (T4, +/-16 MiB) */
    T2_FIX_BCC20,         /* 32-bit conditional B<cc>.W (T3, +/-1 MiB) */
    T2_FIX_B11,           /* 16-bit unconditional B (T2, +/-2046 B) */
    T2_FIX_B8,            /* 16-bit conditional B<cc> (T1, +/-254 B) */
    T2_FIX_CBZ,           /* 16-bit forward CBZ/CBNZ (T1, 0..126 B) */
    T2_FIX_TBB_ENTRY,     /* 8-bit halfword delta entry in TBB table */
    T2_FIX_TBH_ENTRY,     /* 16-bit halfword delta entry in TBH table */
    T2_FIX_JT_ABS32,      /* 32-bit Thumb address entry in fallback jump table */
} T2FixKind;

typedef struct {
    T2FixKind kind;
    uint32_t  sec_idx;
    uint64_t  pos;
    uint32_t  target_b;
    uint32_t  cond;       /* ARM 4-bit condition for T2_FIX_BCC20 */
    uint64_t  jt_base;    /* Base address immediately after tbb/tbh */
} T2Fixup;

typedef struct {
    PirObjBaseCtx        base;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    uint32_t             cur_blk;
    const uint32_t      *blk_redir;
    bool                *blk_skip;
    const uint64_t      *blk_off;
    uint64_t             cur_post_max_bytes;
    bool                 need_branch_relax;
    bool                 r12_valid;
    uint32_t             r12_val;
    bool                 r12_sp_valid;
    int32_t              r12_sp_off;
    T2Fixup             *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
} T2EncCtx;

static inline void t2_inv_r12(T2EncCtx *ctx) {
    ctx->r12_valid    = false;
    ctx->r12_sp_valid = false;
}

static inline uint32_t gnum(MPReg r) { return t2_reg_num(r) & 15u; }
static inline uint32_t dnum(MPReg r) { return t2_reg_num(r) & 15u; }
static inline uint32_t snum(MPReg r) {
    if (r >= 48u) return ((uint32_t)(r - 48u) * 2u + 1u) & 31u;
    return t2_s_lo(r) & 31u;
}
static inline bool is_lo(uint32_t r) { return r <= 7u; }

static uint32_t pick_tmp_num(uint32_t avoid1, uint32_t avoid2) {
    if (12u != avoid1 && 12u != avoid2) return 12u;
    if (11u != avoid1 && 11u != avoid2) return 11u;
    abort();
}

static uint32_t redir_blk(const T2EncCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static uint64_t cur_pos(const T2EncCtx *ctx) {
    return ctx->base.obj->secs[ctx->cur_sec].len;
}

static void emit16(T2EncCtx *ctx, uint16_t hw) {
    pir_obj_emit_u16_le(ctx->base.obj, ctx->cur_sec, hw);
}

static void emit32_t2(T2EncCtx *ctx, uint16_t hw1, uint16_t hw2) {
    pir_obj_emit_u16_le(ctx->base.obj, ctx->cur_sec, hw1);
    pir_obj_emit_u16_le(ctx->base.obj, ctx->cur_sec, hw2);
}

static void patch32_t2(T2EncCtx *ctx, uint32_t sec_idx, uint64_t pos, uint16_t hw1, uint16_t hw2) {
    pir_obj_patch_u16_le(ctx->base.obj, sec_idx, pos, hw1);
    pir_obj_patch_u16_le(ctx->base.obj, sec_idx, pos + 2u, hw2);
}

static void add_fixup(T2EncCtx *ctx, T2FixKind kind, uint32_t sec_idx,
                      uint64_t pos, uint32_t target_b, uint32_t cond, uint64_t jt_base) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        T2Fixup *nf = (T2Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(T2Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    T2Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = kind;
    fx->sec_idx  = sec_idx;
    fx->pos      = pos;
    fx->target_b = target_b;
    fx->cond     = cond;
    fx->jt_base  = jt_base;
}

/* =========================================================================
 * Condition Codes & Modified Immediates
 * ========================================================================= */

static uint32_t arm_cond(MCond c) {
    switch (c) {
        case MCOND_EQ: return 0x0u;
        case MCOND_NE: return 0x1u;
        case MCOND_CS: return 0x2u;
        case MCOND_CC: return 0x3u;
        case MCOND_MI: return 0x4u;
        case MCOND_PL: return 0x5u;
        case MCOND_VS: return 0x6u;
        case MCOND_VC: return 0x7u;
        case MCOND_HI: return 0x8u;
        case MCOND_LS: return 0x9u;
        case MCOND_GE: return 0xAu;
        case MCOND_LT: return 0xBu;
        case MCOND_GT: return 0xCu;
        case MCOND_LE: return 0xDu;
        case MCOND_P:  return 0x6u;
        case MCOND_NP: return 0x7u;
    }
    return 0x0u;
}

static bool t2_vfp_imm8(uint64_t bits, bool is64, uint8_t *out_imm8) {
    if (!is64) {
        switch ((uint32_t)(bits & 0xFFFFFFFFu)) {
            case 0x3F800000u: *out_imm8 = 0x70u; return true; /*  1.0  */
            case 0xBF800000u: *out_imm8 = 0xF0u; return true; /* -1.0  */
            case 0x40000000u: *out_imm8 = 0x00u; return true; /*  2.0  */
            case 0xC0000000u: *out_imm8 = 0x80u; return true; /* -2.0  */
            case 0x3F000000u: *out_imm8 = 0x60u; return true; /*  0.5  */
            case 0xBF000000u: *out_imm8 = 0xE0u; return true; /* -0.5  */
            case 0x40400000u: *out_imm8 = 0x08u; return true; /*  3.0  */
            case 0xC0400000u: *out_imm8 = 0x88u; return true; /* -3.0  */
            case 0x40800000u: *out_imm8 = 0x10u; return true; /*  4.0  */
            case 0xC0800000u: *out_imm8 = 0x90u; return true; /* -4.0  */
            case 0x3E800000u: *out_imm8 = 0x50u; return true; /*  0.25 */
            case 0xBE800000u: *out_imm8 = 0xD0u; return true; /* -0.25 */
            default: return false;
        }
    }
    switch (bits) {
        case UINT64_C(0x3FF0000000000000): *out_imm8 = 0x70u; return true;
        case UINT64_C(0xBFF0000000000000): *out_imm8 = 0xF0u; return true;
        case UINT64_C(0x4000000000000000): *out_imm8 = 0x00u; return true;
        case UINT64_C(0xC000000000000000): *out_imm8 = 0x80u; return true;
        case UINT64_C(0x3FE0000000000000): *out_imm8 = 0x60u; return true;
        case UINT64_C(0xBFE0000000000000): *out_imm8 = 0xE0u; return true;
        case UINT64_C(0x4008000000000000): *out_imm8 = 0x08u; return true;
        case UINT64_C(0xC008000000000000): *out_imm8 = 0x88u; return true;
        case UINT64_C(0x4010000000000000): *out_imm8 = 0x10u; return true;
        case UINT64_C(0xC010000000000000): *out_imm8 = 0x90u; return true;
        case UINT64_C(0x3FD0000000000000): *out_imm8 = 0x50u; return true;
        case UINT64_C(0xBFD0000000000000): *out_imm8 = 0xD0u; return true;
        default: return false;
    }
}

/* =========================================================================
 * Core Thumb-2 / VFPv5-D16 Instruction Encoders
 * ========================================================================= */

/* 32-bit data processing (modified immediate): i:imm3:imm8 = imm12 */
static void enc_dp_mod_imm(T2EncCtx *ctx, uint32_t op4, uint32_t set_flags,
                           uint32_t rn, uint32_t rd, uint32_t imm12) {
    uint32_t i    = (imm12 >> 11u) & 1u;
    uint32_t imm3 = (imm12 >> 8u) & 7u;
    uint32_t imm8 = imm12 & 0xFFu;
    uint16_t hw1  = (uint16_t)(0xF000u | (i << 10u) | (op4 << 5u) | (set_flags << 4u) | (rn & 15u));
    uint16_t hw2  = (uint16_t)((imm3 << 12u) | ((rd & 15u) << 8u) | imm8);
    emit32_t2(ctx, hw1, hw2);
}

/* 32-bit data processing (shifted register): sh_type 0=LSL, 1=LSR, 2=ASR, 3=ROR */
static void enc_dp_shifted(T2EncCtx *ctx, uint32_t op4, uint32_t set_flags,
                           uint32_t rn, uint32_t rd, uint32_t rm,
                           uint32_t sh_type, uint32_t sh_imm) {
    uint32_t imm3 = (sh_imm >> 2u) & 7u;
    uint32_t imm2 = sh_imm & 3u;
    uint16_t hw1  = (uint16_t)(0xEA00u | (op4 << 5u) | (set_flags << 4u) | (rn & 15u));
    uint16_t hw2  = (uint16_t)((imm3 << 12u) | ((rd & 15u) << 8u) | (imm2 << 6u)
                               | ((sh_type & 3u) << 4u) | (rm & 15u));
    emit32_t2(ctx, hw1, hw2);
}

static void enc_movw(T2EncCtx *ctx, uint32_t rd, uint16_t imm16) {
    uint32_t imm4 = ((uint32_t)imm16 >> 12u) & 0xFu;
    uint32_t i    = ((uint32_t)imm16 >> 11u) & 1u;
    uint32_t imm3 = ((uint32_t)imm16 >> 8u) & 7u;
    uint32_t imm8 = (uint32_t)imm16 & 0xFFu;
    emit32_t2(ctx, (uint16_t)(0xF240u | (i << 10u) | imm4),
                   (uint16_t)((imm3 << 12u) | ((rd & 15u) << 8u) | imm8));
}

static void enc_movt(T2EncCtx *ctx, uint32_t rd, uint16_t imm16) {
    uint32_t imm4 = ((uint32_t)imm16 >> 12u) & 0xFu;
    uint32_t i    = ((uint32_t)imm16 >> 11u) & 1u;
    uint32_t imm3 = ((uint32_t)imm16 >> 8u) & 7u;
    uint32_t imm8 = (uint32_t)imm16 & 0xFFu;
    emit32_t2(ctx, (uint16_t)(0xF2C0u | (i << 10u) | imm4),
                   (uint16_t)((imm3 << 12u) | ((rd & 15u) << 8u) | imm8));
}

static void enc_addw_subw(T2EncCtx *ctx, bool is_sub, uint32_t rd, uint32_t rn, uint32_t imm12) {
    uint32_t i    = (imm12 >> 11u) & 1u;
    uint32_t imm3 = (imm12 >> 8u) & 7u;
    uint32_t imm8 = imm12 & 0xFFu;
    uint16_t base = is_sub ? 0xF2A0u : 0xF200u;
    emit32_t2(ctx, (uint16_t)(base | (i << 10u) | (rn & 15u)),
                   (uint16_t)((imm3 << 12u) | ((rd & 15u) << 8u) | imm8));
}

static void enc_mov_rr(T2EncCtx *ctx, uint32_t rd, uint32_t rm) {
    emit16(ctx, (uint16_t)(0x4600u | (((rd >> 3u) & 1u) << 7u) | ((rm & 15u) << 3u) | (rd & 7u)));
}

static void enc_cmp_rr(T2EncCtx *ctx, uint32_t rn, uint32_t rm) {
    if (is_lo(rn) && is_lo(rm)) {
        emit16(ctx, (uint16_t)(0x4280u | (rm << 3u) | rn));
    } else {
        emit16(ctx, (uint16_t)(0x4500u | (((rn >> 3u) & 1u) << 7u) | ((rm & 15u) << 3u) | (rn & 7u)));
    }
}

static bool enc_cmp_mod_imm(T2EncCtx *ctx, uint32_t rn, uint32_t imm) {
    if (is_lo(rn) && imm <= 255u) {
        emit16(ctx, (uint16_t)(0x2800u | (rn << 8u) | imm));
        return true;
    }
    uint32_t imm12 = 0u;
    if (t2_encode_mod_imm(imm, &imm12)) {
        enc_dp_mod_imm(ctx, 0xDu, 1u, rn, 15u, imm12);
        return true;
    }
    return false;
}

static void enc_it(T2EncCtx *ctx, MCond c) {
    uint32_t cc = arm_cond(c);
    emit16(ctx, (uint16_t)(0xBF00u | (cc << 4u) | 0x8u));
}

static void enc_ite(T2EncCtx *ctx, MCond c) {
    uint32_t cc = arm_cond(c);
    uint32_t mask = ((cc & 1u) == 0u) ? 0xCu : 0x4u;
    emit16(ctx, (uint16_t)(0xBF00u | (cc << 4u) | mask));
}

static void enc_itt(T2EncCtx *ctx, MCond c) {
    uint32_t cc = arm_cond(c);
    uint32_t mask = ((cc & 1u) == 0u) ? 0x4u : 0xCu;
    emit16(ctx, (uint16_t)(0xBF00u | (cc << 4u) | mask));
}

static void t2_enc_mov_op_in_it(T2EncCtx *ctx, uint32_t d, const MOperand *src) {
    if (src->kind == MOP_IMM) {
        uint32_t imm = (uint32_t)src->u.imm;
        if (is_lo(d) && imm <= 255u) {
            emit16(ctx, (uint16_t)(0x2000u | (d << 8u) | imm));
        } else {
            uint32_t imm12 = 0u;
            t2_encode_mod_imm(imm, &imm12);
            enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, d, imm12);
        }
    } else {
        enc_mov_rr(ctx, d, gnum(src->u.preg));
    }
}

static void t2_enc_cmp_select_body(T2EncCtx *ctx, const MInst *ins) {
    MPReg dr = ins->ops[0].u.preg;
    uint32_t d = gnum(dr);
    const MOperand *top = &ins->ops[3];
    const MOperand *fop = &ins->ops[4];
    MCond cc    = (MCond)ins->aux_id;
    MCond inv   = pir_asm_invert_cond(cc);
    if (top->kind == MOP_PREG && top->u.preg == dr) {
        enc_it(ctx, inv);
        t2_enc_mov_op_in_it(ctx, d, fop);
    } else if (fop->kind == MOP_PREG && fop->u.preg == dr) {
        enc_it(ctx, cc);
        t2_enc_mov_op_in_it(ctx, d, top);
    } else {
        enc_ite(ctx, cc);
        t2_enc_mov_op_in_it(ctx, d, top);
        t2_enc_mov_op_in_it(ctx, d, fop);
    }
}

static void enc_li32(T2EncCtx *ctx, uint32_t rd, uint32_t val) {
    if (val <= 255u && is_lo(rd)) {
        emit16(ctx, (uint16_t)(0x2000u | (rd << 8u) | val));
        return;
    }
    uint32_t imm12 = 0u;
    if (t2_encode_mod_imm(val, &imm12)) {
        enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, rd, imm12); /* mov.w rd, #val */
        return;
    }
    if (t2_encode_mod_imm(~val, &imm12)) {
        enc_dp_mod_imm(ctx, 0x3u, 0u, 15u, rd, imm12); /* mvn.w rd, #~val */
        return;
    }
    uint16_t lo = (uint16_t)(val & 0xFFFFu);
    uint16_t hi = (uint16_t)((val >> 16u) & 0xFFFFu);
    enc_movw(ctx, rd, lo);
    if (hi != 0u) {
        enc_movt(ctx, rd, hi);
    }
}

static void enc_li32_cached(T2EncCtx *ctx, uint32_t rd, uint32_t val) {
    if (rd == 12u) {
        if (ctx->r12_valid && ctx->r12_val == val) {
            return;
        }
        uint32_t dummy = 0u;
        if (ctx->r12_valid && !t2_encode_mod_imm(val, &dummy) && !t2_encode_mod_imm(~val, &dummy) &&
            (ctx->r12_val & 0xFFFFu) == (val & 0xFFFFu)) {
            enc_movt(ctx, 12u, (uint16_t)((val >> 16u) & 0xFFFFu));
            ctx->r12_val      = val;
            ctx->r12_sp_valid = false;
            return;
        }
        enc_li32(ctx, 12u, val);
        ctx->r12_valid    = true;
        ctx->r12_val      = val;
        ctx->r12_sp_valid = false;
        return;
    }
    enc_li32(ctx, rd, val);
}

static void enc_tst_imm32(T2EncCtx *ctx, uint32_t lhs, uint32_t imm) {
    uint32_t imm12 = 0u;
    if (t2_encode_mod_imm(imm, &imm12)) {
        enc_dp_mod_imm(ctx, 0x0u, 1u, lhs, 15u, imm12); /* tst.w lhs, #imm */
    } else {
        uint32_t tmp = pick_tmp_num(lhs, lhs);
        enc_li32_cached(ctx, tmp, imm);
        enc_dp_shifted(ctx, 0x0u, 1u, lhs, 15u, tmp, 0u, 0u);
    }
}

static void enc_adds_subs_imm32(T2EncCtx *ctx, uint32_t dst, uint32_t src, int32_t s32) {
    if (is_lo(dst) && is_lo(src)) {
        if (s32 > 0 && s32 <= 7) {
            emit16(ctx, (uint16_t)(0x1C00u | ((uint32_t)s32 << 6u) | (src << 3u) | dst));
            return;
        }
        if (s32 < 0 && s32 >= -7) {
            emit16(ctx, (uint16_t)(0x1E00u | ((uint32_t)(-s32) << 6u) | (src << 3u) | dst));
            return;
        }
        if (dst == src && s32 > 0 && s32 <= 255) {
            emit16(ctx, (uint16_t)(0x3000u | (dst << 8u) | (uint32_t)s32));
            return;
        }
        if (dst == src && s32 < 0 && s32 >= -255) {
            emit16(ctx, (uint16_t)(0x3800u | (dst << 8u) | (uint32_t)(-s32)));
            return;
        }
    }
    uint32_t imm12 = 0u;
    if (s32 > 0) {
        (void)t2_encode_mod_imm((uint32_t)s32, &imm12);
        enc_dp_mod_imm(ctx, 0x8u, 1u, src, dst, imm12); /* adds.w */
    } else {
        uint32_t mag = (uint32_t)(-(int64_t)s32);
        (void)t2_encode_mod_imm(mag, &imm12);
        enc_dp_mod_imm(ctx, 0xDu, 1u, src, dst, imm12); /* subs.w */
    }
}

/* True iff `ins` can be emitted in a flag-setting (S=1) Thumb-2 form setting N=bit31(dst)
 * and Z=(dst==0) without clobbering r12/scratch regs or using SP/PC. */
static bool t2_can_emit_setflags_alu(const MInst *ins, MPReg *out_dst, bool *out_grew_to_32) {
    if (ins->is_call || ins->is_volatile || ins->op_count < 3u) return false;
    if (ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG) return false;
    MPReg dst = ins->ops[0].u.preg;
    MPReg src = ins->ops[1].u.preg;
    if (dst >= 16u || dst == T2_SP || dst == T2_PC ||
        src >= 16u || src == T2_SP || src == T2_PC) {
        return false;
    }
    *out_dst        = dst;
    *out_grew_to_32 = false;

    switch ((unsigned)ins->op) {
        case MI_T2_ADDI: {
            if (ins->aux_id != 0u || ins->ops[2].kind != MOP_IMM) return false;
            int32_t s32 = (int32_t)ins->ops[2].u.imm;
            return t2_common_can_emit_adds_subs_imm32(dst, src, s32);
        }
        case MI_T2_ADD:
        case MI_T2_SUB: {
            if (ins->aux_id == 6u || ins->aux_id == 8u) return false;
            if (ins->aux_id > 4u &&
                !(ins->op == MI_T2_SUB && ins->aux_id == 7u && ins->aux_width > 0u)) {
                return false;
            }
            if (ins->ops[2].kind != MOP_PREG) return false;
            MPReg rhs = ins->ops[2].u.preg;
            if (rhs >= 16u || rhs == T2_SP || rhs == T2_PC) return false;
            if (ins->op == MI_T2_ADD && ins->aux_id == 0u &&
                !(is_lo(gnum(dst)) && is_lo(gnum(src)) && is_lo(gnum(rhs))) &&
                (dst == src || dst == rhs)) {
                *out_grew_to_32 = true; /* 16-bit add hi-reg does not set flags; adds.w is 32-bit */
            }
            return true;
        }
        case MI_T2_AND:
        case MI_T2_OR:
        case MI_T2_XOR: {
            if (ins->aux_id > 4u) return false;
            if (ins->ops[2].kind != MOP_PREG) return false;
            MPReg rhs = ins->ops[2].u.preg;
            if (rhs >= 16u || rhs == T2_SP || rhs == T2_PC) return false;
            return true;
        }
        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            if (ins->ops[2].kind != MOP_IMM) return false;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (t2_is_mod_imm(imm)) {
                if (ins->op == MI_T2_ANDI && imm == 0xFFu &&
                    is_lo(gnum(dst)) && is_lo(gnum(src))) {
                    *out_grew_to_32 = true; /* uxtb is 16-bit; ands.w #0xff is 32-bit */
                }
                return true;
            }
            return (ins->op == MI_T2_ANDI && t2_is_mod_imm(~imm));
        }
        default:
            return false;
    }
}

static void t2_enc_setflags_alu(T2EncCtx *ctx, const MInst *ins) {
    uint32_t d = gnum(ins->ops[0].u.preg);
    uint32_t a = gnum(ins->ops[1].u.preg);
    switch ((unsigned)ins->op) {
        case MI_T2_ADDI:
            enc_adds_subs_imm32(ctx, d, a, (int32_t)ins->ops[2].u.imm);
            return;
        case MI_T2_ADD:
        case MI_T2_SUB: {
            uint32_t b = gnum(ins->ops[2].u.preg);
            uint32_t op4 = (ins->op == MI_T2_ADD) ? 0x8u : 0xDu;
            if (ins->op == MI_T2_SUB && ins->aux_id == 7u && ins->aux_width > 0u) {
                enc_dp_shifted(ctx, 0xEu, 1u, a, d, b, 0u, ins->aux_width); /* rsbs.w */
            } else if (ins->aux_id >= 1u && ins->aux_id <= 4u && ins->aux_width > 0u) {
                enc_dp_shifted(ctx, op4, 1u, a, d, b, ins->aux_id - 1u, ins->aux_width);
            } else if (is_lo(d) && is_lo(a) && is_lo(b)) {
                uint16_t hw = (ins->op == MI_T2_ADD) ? 0x1800u : 0x1A00u;
                emit16(ctx, (uint16_t)(hw | (b << 6u) | (a << 3u) | d));
            } else {
                enc_dp_shifted(ctx, op4, 1u, a, d, b, 0u, 0u);
            }
            return;
        }
        case MI_T2_AND:
        case MI_T2_OR:
        case MI_T2_XOR: {
            uint32_t b = gnum(ins->ops[2].u.preg);
            bool has_sh = (ins->aux_id >= 1u && ins->aux_id <= 4u && ins->aux_width > 0u);
            if (ins->op == MI_T2_AND && ins->aux_lane2 == 1u) {
                if (has_sh) {
                    enc_dp_shifted(ctx, 0x1u, 1u, a, d, b, ins->aux_id - 1u, ins->aux_width);
                } else if (d == a && is_lo(d) && is_lo(b)) {
                    emit16(ctx, (uint16_t)(0x4380u | (b << 3u) | d)); /* bics */
                } else {
                    enc_dp_shifted(ctx, 0x1u, 1u, a, d, b, 0u, 0u);   /* bics.w */
                }
                return;
            }
            uint32_t op4 = (ins->op == MI_T2_AND) ? 0x0u : (ins->op == MI_T2_OR) ? 0x2u : 0x4u;
            if (has_sh) {
                enc_dp_shifted(ctx, op4, 1u, a, d, b, ins->aux_id - 1u, ins->aux_width);
            } else if (is_lo(d) && is_lo(a) && is_lo(b) && (d == a || d == b)) {
                uint32_t other = (d == a) ? b : a;
                uint16_t hw = (ins->op == MI_T2_AND) ? 0x4000u
                            : (ins->op == MI_T2_OR)  ? 0x4300u : 0x4040u;
                emit16(ctx, (uint16_t)(hw | (other << 3u) | d));
            } else {
                enc_dp_shifted(ctx, op4, 1u, a, d, b, 0u, 0u);
            }
            return;
        }
        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            uint32_t imm12 = 0u;
            if (t2_encode_mod_imm(imm, &imm12)) {
                uint32_t op4 = (ins->op == MI_T2_ANDI) ? 0x0u
                             : (ins->op == MI_T2_ORI)  ? 0x2u : 0x4u;
                enc_dp_mod_imm(ctx, op4, 1u, a, d, imm12);
            } else if (ins->op == MI_T2_ANDI && t2_encode_mod_imm(~imm, &imm12)) {
                enc_dp_mod_imm(ctx, 0x1u, 1u, a, d, imm12); /* bics.w */
            }
            return;
        }
        default:
            return;
    }
}

static bool t2_enc_inst_safe_for_shift_scan(const MInst *mid, MPReg d, MPReg s) {
    if (mid->is_call || mid->is_volatile) return false;
    switch ((unsigned)mid->op) {
        case MI_T2_B: case MI_T2_BC: case MI_T2_BCI: case MI_T2_TST_BR:
        case MI_T2_FBC: case MI_T2_BR_Z: case MI_T2_BR_NZ: case MI_T2_RET:
        case MI_T2_CALL: case MI_T2_CALL_IND: case MI_T2_TRAP: case MI_T2_SWITCH_TBL:
        case MI_T2_PUSH: case MI_T2_POP: case MI_T2_DMB:
        case MI_T2_ATOMIC_LD: case MI_T2_ATOMIC_ST:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
            return false;
        default:
            break;
    }
    if (t2_common_inst_touches_reg(mid, d)) return false;
    for (uint8_t k = 0u; k < mid->op_count; ++k) {
        if (mid->ops[k].kind == MOP_PREG && mid->ops[k].is_def && mid->ops[k].u.preg == s) {
            return false;
        }
    }
    if ((s == T2_R12 || s == T2_R11 || d == T2_R12 || d == T2_R11) &&
        !t2_common_preserves_r12(mid)) {
        return false;
    }
    return true;
}

static void enc_ld_postinc(T2EncCtx *ctx, uint32_t rt, uint32_t rn, int32_t k,
                           uint8_t width, bool is_signed) {
    uint32_t u_bit = (k >= 0) ? 1u : 0u;
    uint32_t mag   = (uint32_t)(k >= 0 ? k : -k) & 0xFFu;
    uint16_t op = (width == 1u) ? (is_signed ? 0xF910u : 0xF810u)
                : (width == 2u) ? (is_signed ? 0xF930u : 0xF830u)
                                : 0xF850u;
    emit32_t2(ctx, (uint16_t)(op | (rn & 15u)),
                   (uint16_t)(((rt & 15u) << 12u) | 0x0900u | (u_bit << 9u) | mag));
}

static void enc_st_postinc(T2EncCtx *ctx, uint32_t rt, uint32_t rn, int32_t k, uint8_t width) {
    uint32_t u_bit = (k >= 0) ? 1u : 0u;
    uint32_t mag   = (uint32_t)(k >= 0 ? k : -k) & 0xFFu;
    uint16_t op = (width == 1u) ? 0xF800u : (width == 2u) ? 0xF820u : 0xF840u;
    emit32_t2(ctx, (uint16_t)(op | (rn & 15u)),
                   (uint16_t)(((rt & 15u) << 12u) | 0x0900u | (u_bit << 9u) | mag));
}

static void enc_vldm_vstm_s1_ia(T2EncCtx *ctx, bool is_load, uint32_t sd, uint32_t rn) {
    uint16_t base = is_load ? 0xECB0u : 0xECA0u;
    emit32_t2(ctx, (uint16_t)(base | ((sd & 1u) << 6u) | (rn & 15u)),
                   (uint16_t)(((sd >> 1u) << 12u) | 0x0A01u));
}

static void enc_vldm_vstm_d1_ia(T2EncCtx *ctx, bool is_load, uint32_t dd, uint32_t rn) {
    uint16_t base = is_load ? 0xECB0u : 0xECA0u;
    emit32_t2(ctx, (uint16_t)(base | (rn & 15u)),
                   (uint16_t)(((dd & 15u) << 12u) | 0x0B02u));
}

static MCond t2_enc_ovf_alu_cond(const MInst *ins) {
    if (ins->is_signed) return MCOND_VS;
    return (ins->op == MI_T2_ADD) ? MCOND_CS : MCOND_CC;
}

static bool enc_ovf_alu(T2EncCtx *ctx, const MInst *ins) {
    bool is_add = (ins->op == MI_T2_ADD);
    uint32_t d = gnum(ins->ops[0].u.preg), a = gnum(ins->ops[2].u.preg);
    if (ins->ops[3].kind == MOP_IMM) {
        uint32_t imm = (uint32_t)ins->ops[3].u.imm;
        if (imm >= 1u && imm <= 7u && is_lo(d) && is_lo(a)) {
            uint16_t op16 = is_add ? 0x1C00u : 0x1E00u;
            emit16(ctx, (uint16_t)(op16 | (imm << 6u) | (a << 3u) | d));
        } else if (imm >= 1u && imm <= 255u && is_lo(d) && d == a) {
            uint16_t op16 = is_add ? 0x3000u : 0x3800u;
            emit16(ctx, (uint16_t)(op16 | (d << 8u) | imm));
        } else {
            uint32_t imm12 = 0u;
            if (!t2_encode_mod_imm(imm, &imm12)) return false;
            enc_dp_mod_imm(ctx, is_add ? 0x8u : 0xDu, 1u, a, d, imm12);
        }
    } else {
        uint32_t b = gnum(ins->ops[3].u.preg);
        if (is_lo(d) && is_lo(a) && is_lo(b)) {
            uint16_t op16 = is_add ? 0x1800u : 0x1A00u;
            emit16(ctx, (uint16_t)(op16 | (b << 6u) | (a << 3u) | d));
        } else {
            enc_dp_shifted(ctx, is_add ? 0x8u : 0xDu, 1u, a, d, b, 0u, 0u);
        }
    }
    return true;
}

static void enc_tail_b_sym(T2EncCtx *ctx, const char *name) {
    uint32_t sym = pir_obj_find_or_add_sym(ctx->base.obj, name, false);
    uint64_t pos = cur_pos(ctx);
    emit32_t2(ctx, 0xF7FFu, 0xBFFEu); /* b.w #-4 (implicit ELF32 SHT_REL addend) */
    pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, pos, sym, R_ARM_THM_JUMP24, 0);
}

static void enc_cmp_imm32(T2EncCtx *ctx, uint32_t lhs, uint32_t imm) {
    uint32_t imm12 = 0u;
    if (t2_encode_mod_imm(imm, &imm12)) {
        enc_cmp_mod_imm(ctx, lhs, imm);
    } else if (imm != 0u && t2_encode_mod_imm(0u - imm, &imm12)) {
        enc_dp_mod_imm(ctx, 0x8u, 1u, lhs, 15u, imm12); /* cmn.w lhs, #-imm */
    } else {
        uint32_t tmp = pick_tmp_num(lhs, lhs);
        enc_li32(ctx, tmp, imm);
        enc_cmp_rr(ctx, lhs, tmp);
    }
}

static void enc_add_imm32_raw(T2EncCtx *ctx, uint32_t dst, uint32_t src, int32_t s32) {
    if (s32 == 0) {
        if (dst != src) enc_mov_rr(ctx, dst, src);
        return;
    }
    if (dst == 13u && src == 13u) {
        if (s32 > 0 && s32 <= 508 && (s32 & 3) == 0) {
            emit16(ctx, (uint16_t)(0xB000u | ((uint32_t)s32 >> 2u)));
            return;
        }
        if (s32 < 0 && s32 >= -508 && ((-s32) & 3) == 0) {
            emit16(ctx, (uint16_t)(0xB080u | ((uint32_t)(-s32) >> 2u)));
            return;
        }
    }
    if (src == 13u && is_lo(dst) && s32 > 0 && s32 <= 1020 && (s32 & 3) == 0) {
        emit16(ctx, (uint16_t)(0xA800u | (dst << 8u) | ((uint32_t)s32 >> 2u)));
        return;
    }
    if (is_lo(dst) && is_lo(src)) {
        if (s32 > 0 && s32 <= 7) {
            emit16(ctx, (uint16_t)(0x1C00u | ((uint32_t)s32 << 6u) | (src << 3u) | dst));
            return;
        }
        if (s32 < 0 && s32 >= -7) {
            emit16(ctx, (uint16_t)(0x1E00u | ((uint32_t)(-s32) << 6u) | (src << 3u) | dst));
            return;
        }
        if (dst == src && s32 > 0 && s32 <= 255) {
            emit16(ctx, (uint16_t)(0x3000u | (dst << 8u) | (uint32_t)s32));
            return;
        }
        if (dst == src && s32 < 0 && s32 >= -255) {
            emit16(ctx, (uint16_t)(0x3800u | (dst << 8u) | (uint32_t)(-s32)));
            return;
        }
    }
    if (s32 > 0 && s32 <= 4095) {
        enc_addw_subw(ctx, false, dst, src, (uint32_t)s32);
        return;
    }
    if (s32 < 0 && s32 >= -4095) {
        enc_addw_subw(ctx, true, dst, src, (uint32_t)(-s32));
        return;
    }
    uint32_t imm12 = 0u;
    if (s32 > 0 && t2_encode_mod_imm((uint32_t)s32, &imm12)) {
        enc_dp_mod_imm(ctx, 0x8u, 0u, src, dst, imm12); /* add.w */
        return;
    }
    if (s32 < 0) {
        uint32_t mag = (uint32_t)(-(int64_t)s32);
        if (t2_encode_mod_imm(mag, &imm12)) {
            enc_dp_mod_imm(ctx, 0xDu, 0u, src, dst, imm12); /* sub.w */
            return;
        }
    }
    if (dst != src && dst != 13u) {
        enc_li32(ctx, dst, (uint32_t)s32);
        enc_dp_shifted(ctx, 0x8u, 0u, src, dst, dst, 0u, 0u); /* add.w dst, src, dst */
        return;
    }
    uint32_t tmp = pick_tmp_num(dst, src);
    enc_li32(ctx, tmp, (uint32_t)s32);
    enc_dp_shifted(ctx, 0x8u, 0u, src, dst, tmp, 0u, 0u); /* add.w dst, src, tmp */
}

static void enc_add_imm32(T2EncCtx *ctx, uint32_t dst, uint32_t src, int64_t imm) {
    int32_t s32 = (int32_t)imm;
    if (dst == 12u && src == 13u && ctx->r12_sp_valid && ctx->r12_sp_off == s32) {
        return;
    }
    enc_add_imm32_raw(ctx, dst, src, s32);
    if (dst == 13u) {
        ctx->r12_sp_valid = false;
    }
    if (dst == 12u && src == 13u) {
        ctx->r12_valid    = false;
        ctx->r12_sp_valid = true;
        ctx->r12_sp_off   = s32;
    } else if (dst == 12u) {
        t2_inv_r12(ctx);
    }
}

static void enc_push_mask(T2EncCtx *ctx, uint32_t mask) {
    if (mask == 0u) return;
    ctx->r12_sp_valid = false;
    if ((mask & ~0x40FFu) == 0u) {
        emit16(ctx, (uint16_t)(0xB400u | (((mask >> 14u) & 1u) << 8u) | (mask & 0xFFu)));
        return;
    }
    if ((mask & (mask - 1u)) == 0u) {
        /* Single high register: ARMv7-M PUSH.W requires >=2 regs, so emit STR.W rt, [sp, #-4]! */
        uint32_t r = 0u;
        while (((mask >> r) & 1u) == 0u && r < 15u) r++;
        emit32_t2(ctx, 0xF84Du, (uint16_t)((r << 12u) | 0x0D04u));
        return;
    }
    emit32_t2(ctx, 0xE92Du, (uint16_t)(mask & 0x5FFFu));
}

static void enc_pop_mask(T2EncCtx *ctx, uint32_t mask) {
    if (mask == 0u) return;
    ctx->r12_sp_valid = false;
    if ((mask & (1u << 12u)) != 0u) ctx->r12_valid = false;
    if ((mask & ~0x80FFu) == 0u) {
        emit16(ctx, (uint16_t)(0xBC00u | (((mask >> 15u) & 1u) << 8u) | (mask & 0xFFu)));
        return;
    }
    if ((mask & (mask - 1u)) == 0u) {
        /* Single high register: emit LDR.W rt, [sp], #4 */
        uint32_t r = 0u;
        while (((mask >> r) & 1u) == 0u && r < 15u) r++;
        emit32_t2(ctx, 0xF85Du, (uint16_t)((r << 12u) | 0x0B04u));
        return;
    }
    emit32_t2(ctx, 0xE8BDu, (uint16_t)(mask & 0xDFFFu));
}

static void enc_ld_imm(T2EncCtx *ctx, uint32_t rt, uint32_t rn, int32_t disp,
                       uint8_t width, bool is_signed) {
    if (disp >= 0) {
        uint32_t u = (uint32_t)disp;
        if (width == 4u && is_lo(rt) && rn == 13u && (u & 3u) == 0u && u <= 1020u) {
            emit16(ctx, (uint16_t)(0x9800u | (rt << 8u) | (u >> 2u)));
            return;
        }
        if (width == 4u && is_lo(rt) && is_lo(rn) && (u & 3u) == 0u && u <= 124u) {
            emit16(ctx, (uint16_t)(0x6800u | ((u >> 2u) << 6u) | (rn << 3u) | rt));
            return;
        }
        if (width == 2u && !is_signed && is_lo(rt) && is_lo(rn) && (u & 1u) == 0u && u <= 62u) {
            emit16(ctx, (uint16_t)(0x8800u | ((u >> 1u) << 6u) | (rn << 3u) | rt));
            return;
        }
        if (width == 1u && !is_signed && is_lo(rt) && is_lo(rn) && u <= 31u) {
            emit16(ctx, (uint16_t)(0x7800u | (u << 6u) | (rn << 3u) | rt));
            return;
        }
        uint16_t op = (width == 1u) ? (is_signed ? 0xF990u : 0xF890u)
                    : (width == 2u) ? (is_signed ? 0xF9B0u : 0xF8B0u)
                                    : 0xF8D0u;
        emit32_t2(ctx, (uint16_t)(op | (rn & 15u)), (uint16_t)(((rt & 15u) << 12u) | (u & 0xFFFu)));
    } else {
        uint32_t mag = (uint32_t)(-disp) & 0xFFu;
        uint16_t op = (width == 1u) ? (is_signed ? 0xF910u : 0xF810u)
                    : (width == 2u) ? (is_signed ? 0xF930u : 0xF830u)
                                    : 0xF850u;
        emit32_t2(ctx, (uint16_t)(op | (rn & 15u)), (uint16_t)(((rt & 15u) << 12u) | 0x0C00u | mag));
    }
}

static void enc_st_imm(T2EncCtx *ctx, uint32_t rt, uint32_t rn, int32_t disp, uint8_t width) {
    if (disp >= 0) {
        uint32_t u = (uint32_t)disp;
        if (width == 4u && is_lo(rt) && rn == 13u && (u & 3u) == 0u && u <= 1020u) {
            emit16(ctx, (uint16_t)(0x9000u | (rt << 8u) | (u >> 2u)));
            return;
        }
        if (width == 4u && is_lo(rt) && is_lo(rn) && (u & 3u) == 0u && u <= 124u) {
            emit16(ctx, (uint16_t)(0x6000u | ((u >> 2u) << 6u) | (rn << 3u) | rt));
            return;
        }
        if (width == 2u && is_lo(rt) && is_lo(rn) && (u & 1u) == 0u && u <= 62u) {
            emit16(ctx, (uint16_t)(0x8000u | ((u >> 1u) << 6u) | (rn << 3u) | rt));
            return;
        }
        if (width == 1u && is_lo(rt) && is_lo(rn) && u <= 31u) {
            emit16(ctx, (uint16_t)(0x7000u | (u << 6u) | (rn << 3u) | rt));
            return;
        }
        uint16_t op = (width == 1u) ? 0xF880u : (width == 2u) ? 0xF8A0u : 0xF8C0u;
        emit32_t2(ctx, (uint16_t)(op | (rn & 15u)), (uint16_t)(((rt & 15u) << 12u) | (u & 0xFFFu)));
    } else {
        uint32_t mag = (uint32_t)(-disp) & 0xFFu;
        uint16_t op = (width == 1u) ? 0xF800u : (width == 2u) ? 0xF820u : 0xF840u;
        emit32_t2(ctx, (uint16_t)(op | (rn & 15u)), (uint16_t)(((rt & 15u) << 12u) | 0x0C00u | mag));
    }
}

static void enc_ext(T2EncCtx *ctx, uint32_t rd, uint32_t rm, uint8_t width, bool is_signed) {
    if (is_lo(rd) && is_lo(rm)) {
        uint16_t op = (width == 1u) ? (is_signed ? 0xB240u : 0xB2C0u)
                                    : (is_signed ? 0xB200u : 0xB280u);
        emit16(ctx, (uint16_t)(op | (rm << 3u) | rd));
    } else {
        uint16_t op = (width == 1u) ? (is_signed ? 0xFA4Fu : 0xFA5Fu)
                                    : (is_signed ? 0xFA0Fu : 0xFA1Fu);
        emit32_t2(ctx, op, (uint16_t)(0xF080u | ((rd & 15u) << 8u) | (rm & 15u)));
    }
}

static void enc_vmov_f32(T2EncCtx *ctx, uint32_t sd, uint32_t sm) {
    emit32_t2(ctx, (uint16_t)(0xEEB0u | ((sd & 1u) << 6u)),
                   (uint16_t)(((sd >> 1u) << 12u) | 0x0A40u | ((sm & 1u) << 5u) | (sm >> 1u)));
}

static void enc_vmov_f64(T2EncCtx *ctx, uint32_t dd, uint32_t dm) {
    emit32_t2(ctx, 0xEEB0u, (uint16_t)(((dd & 15u) << 12u) | 0x0B40u | (dm & 15u)));
}

static void enc_vldr_vstr(T2EncCtx *ctx, bool is_load, bool is64,
                          uint32_t vreg, uint32_t rn, int32_t disp) {
    uint32_t u_bit = (disp >= 0) ? 1u : 0u;
    uint32_t imm8  = ((uint32_t)(disp >= 0 ? disp : -disp) >> 2u) & 0xFFu;
    uint16_t base  = is_load ? 0xED10u : 0xED00u;
    if (is64) {
        emit32_t2(ctx, (uint16_t)(base | (u_bit << 7u) | (rn & 15u)),
                       (uint16_t)(((vreg & 15u) << 12u) | 0x0B00u | imm8));
    } else {
        uint32_t d_bit = vreg & 1u;
        uint32_t vd    = (vreg >> 1u) & 15u;
        emit32_t2(ctx, (uint16_t)(base | (u_bit << 7u) | (d_bit << 6u) | (rn & 15u)),
                       (uint16_t)((vd << 12u) | 0x0A00u | imm8));
    }
}

/* Encode 32-bit B.W (T4, imm = target - (pos + 4)) */
static void make_b_w(int32_t imm, uint16_t *out_hw1, uint16_t *out_hw2) {
    uint32_t u     = (uint32_t)imm;
    uint32_t s     = (u >> 24u) & 1u;
    uint32_t i1    = (u >> 23u) & 1u;
    uint32_t i2    = (u >> 22u) & 1u;
    uint32_t j1    = (~(i1 ^ s)) & 1u;
    uint32_t j2    = (~(i2 ^ s)) & 1u;
    uint32_t imm10 = (u >> 12u) & 0x3FFu;
    uint32_t imm11 = (u >> 1u) & 0x7FFu;
    *out_hw1 = (uint16_t)(0xF000u | (s << 10u) | imm10);
    *out_hw2 = (uint16_t)(0x9000u | (j1 << 13u) | (j2 << 11u) | imm11);
}

/* Encode 32-bit B<cc>.W (T3, imm = target - (pos + 4)) */
static void make_bcc_w(uint32_t cond, int32_t imm, uint16_t *out_hw1, uint16_t *out_hw2) {
    uint32_t u     = (uint32_t)imm;
    uint32_t s     = (u >> 20u) & 1u;
    uint32_t j2    = (u >> 19u) & 1u;
    uint32_t j1    = (u >> 18u) & 1u;
    uint32_t imm6  = (u >> 12u) & 0x3Fu;
    uint32_t imm11 = (u >> 1u) & 0x7FFu;
    *out_hw1 = (uint16_t)(0xF000u | (s << 10u) | ((cond & 15u) << 6u) | imm6);
    *out_hw2 = (uint16_t)(0x8000u | (j1 << 13u) | (j2 << 11u) | imm11);
}

static void enc_b_w(T2EncCtx *ctx, int32_t imm) {
    uint16_t hw1 = 0u, hw2 = 0u;
    make_b_w(imm, &hw1, &hw2);
    emit32_t2(ctx, hw1, hw2);
}

static void enc_bcc_w(T2EncCtx *ctx, uint32_t cond, int32_t imm) {
    uint16_t hw1 = 0u, hw2 = 0u;
    make_bcc_w(cond, imm, &hw1, &hw2);
    emit32_t2(ctx, hw1, hw2);
}

static uint64_t t2_inst_max_bytes(const MFunc *mf, const MInst *mi);

/* Conservative upper bound on emitted bytes between the end of the current
 * branch in `from_blk` (including `post_bytes` remaining in `from_blk`) and
 * the entry of forward target block `tgt_blk`. Returns UINT64_MAX if not a
 * safe forward branch. */
static uint64_t t2_max_fwd_bytes(const T2EncCtx *ctx, const MFunc *mf,
                                 uint32_t from_blk, uint64_t post_bytes, uint32_t tgt_blk) {
    if (!mf || ctx->need_branch_relax || tgt_blk <= from_blk || tgt_blk >= mf->blocks.len) {
        return UINT64_MAX;
    }
    uint64_t total = post_bytes;
    for (uint32_t bi = from_blk + 1u; bi < tgt_blk; ++bi) {
        if (ctx->blk_skip && ctx->blk_skip[bi]) continue;
        const MBlock *mb = &mf->blocks.data[bi];
        bool has_cond_br = false;
        for (uint32_t ii = 0u; ii < mb->insts.len; ++ii) {
            const MInst *mi = &mb->insts.data[ii];
            total += t2_inst_max_bytes(mf, mi);
            uint8_t dummy = 0u;
            if (arm_is_cond_br(mi->op, &dummy)) has_cond_br = true;
        }
        /* Account for CFG IT-block or phi-backedge hoisting up to 4 insns (<=16B) from a later block. */
        if (has_cond_br) total += 16u;
        if (total > 4096u) return total;
    }
    return total;
}

static uint64_t t2_remaining_blk_max_bytes(const MFunc *mf, const MBlock *blk,
                                           uint32_t after_j, const uint8_t *skip) {
    uint64_t total = 0u;
    for (uint32_t ri = after_j + 1u; ri < blk->insts.len; ++ri) {
        if (skip && skip[ri]) continue;
        total += t2_inst_max_bytes(mf, &blk->insts.data[ri]);
    }
    return total;
}

static void enc_b_block(T2EncCtx *ctx, const MFunc *mf, uint32_t tgt_blk) {
    uint64_t pos = cur_pos(ctx);
    if (ctx->blk_off && tgt_blk <= ctx->cur_blk) {
        int64_t delta = (int64_t)ctx->blk_off[tgt_blk] - (int64_t)(pos + 4u);
        if ((delta & 1) == 0 && delta >= -2048 && delta <= 2046) {
            emit16(ctx, (uint16_t)(0xE000u | (((uint32_t)(int32_t)delta >> 1u) & 0x7FFu)));
            return;
        }
    } else if (mf && t2_max_fwd_bytes(ctx, mf, ctx->cur_blk, ctx->cur_post_max_bytes, tgt_blk) <= 2048u) {
        emit16(ctx, 0xE000u);
        add_fixup(ctx, T2_FIX_B11, ctx->cur_sec, pos, tgt_blk, 0u, 0u);
        return;
    }
    enc_b_w(ctx, 0);
    add_fixup(ctx, T2_FIX_B24, ctx->cur_sec, pos, tgt_blk, 0u, 0u);
}

static void enc_bcc_block(T2EncCtx *ctx, const MFunc *mf, MCond cc, uint32_t tgt_blk) {
    uint32_t c = arm_cond(cc);
    uint64_t pos = cur_pos(ctx);
    if (ctx->blk_off && tgt_blk <= ctx->cur_blk) {
        int64_t delta = (int64_t)ctx->blk_off[tgt_blk] - (int64_t)(pos + 4u);
        if ((delta & 1) == 0 && delta >= -256 && delta <= 254) {
            emit16(ctx, (uint16_t)(0xD000u | (c << 8u) | (((uint32_t)(int32_t)delta >> 1u) & 0xFFu)));
            return;
        }
    } else if (mf && t2_max_fwd_bytes(ctx, mf, ctx->cur_blk, ctx->cur_post_max_bytes, tgt_blk) <= 256u) {
        emit16(ctx, (uint16_t)(0xD000u | (c << 8u)));
        add_fixup(ctx, T2_FIX_B8, ctx->cur_sec, pos, tgt_blk, c, 0u);
        return;
    }
    if (!ctx->need_branch_relax) {
        enc_bcc_w(ctx, c, 0);
        add_fixup(ctx, T2_FIX_BCC20, ctx->cur_sec, pos, tgt_blk, c, 0u);
    } else {
        uint32_t inv = arm_cond(pir_asm_invert_cond(cc));
        enc_bcc_w(ctx, inv, 4); /* skip over 4-byte b.w */
        enc_b_block(ctx, mf, tgt_blk);
    }
}

/* =========================================================================
 * Conservative Per-Instruction Byte Upper Bound (for TBB / TBH Selection)
 * ========================================================================= */

static uint64_t t2_inst_max_bytes(const MFunc *mf, const MInst *mi) {
    switch ((unsigned)mi->op) {
        case MI_NOP:
            return 0u;
        case MI_T2_MOV: case MI_T2_NEG:
        case MI_T2_MUL: case MI_T2_MLA: case MI_T2_MLS: case MI_T2_MUL_WIDE:
        case MI_T2_DIV: case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
        case MI_T2_EXT: case MI_T2_LD_IDX: case MI_T2_ST_IDX:
        case MI_T2_PUSH: case MI_T2_POP: case MI_T2_VPUSH: case MI_T2_VPOP:
        case MI_T2_VMOV_F: case MI_T2_VMOV_G2S: case MI_T2_VMOV_S2G:
        case MI_T2_VMOV_G2D: case MI_T2_VMOV_D2G: case MI_T2_UNPACK_S:
        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FDIV: case MI_T2_FMADD:
        case MI_T2_FNEG: case MI_T2_FABS: case MI_T2_FSQRT: case MI_T2_FCVT_F2F:
        case MI_T2_DMB: case MI_T2_B: case MI_T2_CALL:
        case MI_T2_RET: case MI_T2_TRAP:
            return 4u;
        case MI_T2_ADD: case MI_T2_SUB:
            return (mi->aux_id == 8u) ? 16u : (mi->aux_id == 6u) ? 8u : 4u;
        case MI_T2_LI: {
            uint32_t v = (uint32_t)mi->ops[1].u.imm;
            return (t2_is_mod_imm(v) || t2_is_mod_imm(~v)) ? 4u : 8u;
        }
        case MI_T2_SYM_ADDR: {
            if (mi->ops[1].u.sym.is_tls) return 36u;
            int64_t off = mi->ops[1].u.sym.offset;
            return (off >= -32768 && off <= 32767) ? 8u : 20u;
        }
        case MI_T2_BC:
            return (mi->aux_id != 0u) ? 20u : 12u;
        case MI_T2_BR_Z: case MI_T2_BR_NZ: case MI_T2_CALL_IND:
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I: case MI_T2_ATOMIC_LD:
            return 12u;
        case MI_T2_LD: {
            int64_t disp = mi->ops[2].u.imm;
            return (disp >= -255 && disp <= 4095) ? 4u : 16u;
        }
        case MI_T2_ST: {
            int64_t disp = mi->ops[2].u.imm;
            return (disp >= -255 && disp <= 4095) ? 4u : 24u;
        }
        case MI_T2_ADDI: {
            if (mi->aux_id == 1u) return 4u;
            int32_t s32 = (int32_t)mi->ops[2].u.imm;
            if (s32 >= -4095 && s32 <= 4095) return 4u;
            uint32_t mag = (s32 < 0) ? (uint32_t)(-(int64_t)s32) : (uint32_t)s32;
            return t2_is_mod_imm(mag) ? 4u : 12u;
        }
        case MI_T2_ADJ_SP: {
            int32_t s32 = (int32_t)mi->ops[0].u.imm;
            return (s32 >= -4095 && s32 <= 4095) ? 4u : 12u;
        }
        case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI: {
            uint32_t imm = (uint32_t)mi->ops[2].u.imm;
            if (t2_is_mod_imm(imm)) return 4u;
            if (mi->op != MI_T2_XORI && t2_is_mod_imm(~imm)) return 4u;
            if (mi->op == MI_T2_XORI && imm == 0xFFFFFFFFu) return 4u;
            if (mi->op == MI_T2_ANDI && (imm == 0xFFu || imm == 0xFFFFu ||
                (imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u))) return 4u;
            return t2_is_mod_imm(~imm) ? 8u : 12u;
        }
        case MI_T2_BCI: {
            uint32_t imm = (uint32_t)mi->ops[1].u.imm;
            return (t2_is_mod_imm(imm) || (imm != 0u && t2_is_mod_imm(0u - imm))) ? 12u : 20u;
        }
        case MI_T2_TST_BR: {
            if (mi->ops[1].kind != MOP_IMM) return 12u;
            uint32_t imm = (uint32_t)mi->ops[1].u.imm;
            return t2_is_mod_imm(imm) ? 12u : 20u;
        }
        case MI_T2_FBC: case MI_T2_ATOMIC_ST: case MI_T2_PACK_S2:
        case MI_T2_SELECT: case MI_T2_FSELECT:
            return 16u;
        case MI_T2_CMP_SET: case MI_T2_CMPI_SET: case MI_T2_CMP_SELECT:
            return 24u;
        case MI_T2_VLD: case MI_T2_VST: {
            int64_t disp = mi->ops[2].u.imm;
            return (disp >= -1020 && disp <= 1020 && (disp & 3) == 0) ? 4u : 24u;
        }
        case MI_T2_LOAD_IMM_FP: case MI_T2_FCMP_SET:
            return 24u;
        case MI_T2_BITOP:
            return (mi->aux_id == 4u) ? 96u : (mi->aux_id >= 5u ? 4u : 8u);
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
            return 96u;
        case MI_T2_SWITCH_TBL:
            return 32u + (uint64_t)mf->jtables.data[mi->ops[1].u.jtable_id].num_entries * 8u;
        default:
            return 16u;
    }
}

/* =========================================================================
 * Helper: Emit Condition Compare for Conditional Branches
 * ========================================================================= */

static bool enc_cond_cmp(T2EncCtx *ctx, const MInst *ins, MCond *out_cc) {
    switch ((unsigned)ins->op) {
        case MI_T2_BC:
            *out_cc = ins->ops[2].u.cond;
            if (ins->aux_id == 1u && ins->op_count == 6u) {
                uint32_t ahi = gnum(ins->ops[4].u.preg);
                uint32_t alo = gnum(ins->ops[0].u.preg);
                if (ins->ops[5].kind == MOP_IMM) {
                    enc_cmp_imm32(ctx, ahi, (uint32_t)ins->ops[5].u.imm);
                } else {
                    enc_cmp_rr(ctx, ahi, gnum(ins->ops[5].u.preg));
                }
                enc_it(ctx, MCOND_EQ);
                if (ins->ops[1].kind == MOP_IMM) {
                    if (!enc_cmp_mod_imm(ctx, alo, (uint32_t)ins->ops[1].u.imm)) return false;
                } else {
                    enc_cmp_rr(ctx, alo, gnum(ins->ops[1].u.preg));
                }
            } else if (ins->aux_id == 2u && ins->op_count == 6u) {
                uint32_t alo = gnum(ins->ops[0].u.preg);
                uint32_t ahi = gnum(ins->ops[4].u.preg);
                if (ins->ops[1].kind == MOP_IMM) {
                    enc_cmp_imm32(ctx, alo, (uint32_t)ins->ops[1].u.imm);
                } else {
                    enc_cmp_rr(ctx, alo, gnum(ins->ops[1].u.preg));
                }
                if (ins->ops[5].kind == MOP_IMM) {
                    uint32_t imm12 = 0u;
                    if (!t2_encode_mod_imm((uint32_t)ins->ops[5].u.imm, &imm12)) return false;
                    enc_dp_mod_imm(ctx, 0xBu, 1u, ahi, 12u, imm12); /* sbcs r12, ahi, #imm */
                } else {
                    enc_dp_shifted(ctx, 0xBu, 1u, ahi, 12u, gnum(ins->ops[5].u.preg), 0u, 0u); /* sbcs.w r12, ahi, bhi */
                }
            } else {
                enc_cmp_rr(ctx, gnum(ins->ops[0].u.preg), gnum(ins->ops[1].u.preg));
            }
            return true;

        case MI_T2_BCI:
            *out_cc = ins->ops[2].u.cond;
            enc_cmp_imm32(ctx, gnum(ins->ops[0].u.preg), (uint32_t)ins->ops[1].u.imm);
            return true;

        case MI_T2_TST_BR: {
            uint32_t lhs = gnum(ins->ops[0].u.preg);
            *out_cc = ins->ops[2].u.cond;
            if (ins->ops[1].kind == MOP_IMM) {
                uint32_t imm = (uint32_t)ins->ops[1].u.imm;
                uint32_t imm12 = 0u;
                if (t2_encode_mod_imm(imm, &imm12)) {
                    enc_dp_mod_imm(ctx, 0x0u, 1u, lhs, 15u, imm12); /* tst.w lhs, #imm */
                } else {
                    uint32_t tmp = pick_tmp_num(lhs, lhs);
                    enc_li32(ctx, tmp, imm);
                    enc_dp_shifted(ctx, 0x0u, 1u, lhs, 15u, tmp, 0u, 0u); /* tst.w lhs, tmp */
                }
            } else {
                uint32_t rhs = gnum(ins->ops[1].u.preg);
                if (is_lo(lhs) && is_lo(rhs)) {
                    emit16(ctx, (uint16_t)(0x4200u | (rhs << 3u) | lhs));
                } else {
                    enc_dp_shifted(ctx, 0x0u, 1u, lhs, 15u, rhs, 0u, 0u);
                }
            }
            return true;
        }

        case MI_T2_FBC:
            *out_cc = ins->ops[2].u.cond;
            if (ins->width == 8u) {
                uint32_t dd = dnum(ins->ops[0].u.preg), dm = dnum(ins->ops[1].u.preg);
                emit32_t2(ctx, 0xEEB4u, (uint16_t)((dd << 12u) | 0x0B40u | dm));
            } else {
                uint32_t sd = snum(ins->ops[0].u.preg), sm = snum(ins->ops[1].u.preg);
                emit32_t2(ctx, (uint16_t)(0xEEB4u | ((sd & 1u) << 6u)),
                               (uint16_t)(((sd >> 1u) << 12u) | 0x0A40u | ((sm & 1u) << 5u) | (sm >> 1u)));
            }
            emit32_t2(ctx, 0xEEF1u, 0xFA10u); /* vmrs APSR_nzcv, FPSCR */
            return true;

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z:
            *out_cc = (ins->op == MI_T2_BR_NZ) ? MCOND_NE : MCOND_EQ;
            (void)enc_cmp_mod_imm(ctx, gnum(ins->ops[0].u.preg), 0u);
            return true;

        default:
            *out_cc = MCOND_EQ;
            return true;
    }
}

/* =========================================================================
 * Main MIR Instruction Encoder
 * ========================================================================= */

static bool encode_inst(T2EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    const PirTargetSpec *target = ctx->base.target;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_T2_LI:
            enc_li32_cached(ctx, gnum(ins->ops[0].u.preg), (uint32_t)ins->ops[1].u.imm);
            return true;

        case MI_T2_MOV: {
            uint32_t d = gnum(ins->ops[0].u.preg), s = gnum(ins->ops[1].u.preg);
            if (d != s) enc_mov_rr(ctx, d, s);
            return true;
        }

        case MI_T2_SYM_ADDR: {
            uint32_t rd = gnum(ins->ops[0].u.preg);
            const char *sname = ins->ops[1].u.sym.name;
            int64_t off = ins->ops[1].u.sym.offset;
            uint32_t sym = pir_obj_find_or_add_sym(ctx->base.obj, sname, false);

            if (ins->ops[1].u.sym.is_tls && pir_target_has_native_tls(target)) {
                uint32_t tp = pick_tmp_num(rd, 13u);
                /* mrc p15, 0, tp, c13, c0, 3 */
                emit32_t2(ctx, 0xEE1Du, (uint16_t)((tp << 12u) | 0x0F70u));
                /* Inline 4-byte aligned literal pool word with R_ARM_TLS_LE32 */
                uint64_t ldr_pos  = cur_pos(ctx);
                bool     need_pad = (((ldr_pos + 8u) & 3u) != 0u);
                uint64_t pool_pos = ldr_pos + (need_pad ? 10u : 8u);
                uint64_t pc_base  = (ldr_pos + 4u) & ~UINT64_C(3);
                uint32_t ldr_imm  = (uint32_t)(pool_pos - pc_base);
                int32_t  b_imm    = (int32_t)((pool_pos + 4u) - (ldr_pos + 8u));
                /* ldr.w rd, [pc, #ldr_imm] */
                emit32_t2(ctx, 0xF8DFu, (uint16_t)((rd << 12u) | (ldr_imm & 0xFFFu)));
                /* b.w end */
                enc_b_w(ctx, b_imm);
                if (need_pad) emit16(ctx, 0xBF00u); /* nop pad to 4-byte boundary */
                uint64_t wp = cur_pos(ctx);
                pir_obj_emit_u32_le(ctx->base.obj, ctx->cur_sec, 0u);
                pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, wp, sym, R_ARM_TLS_LE32, 0);
                /* add.w rd, tp, rd */
                enc_dp_shifted(ctx, 0x8u, 0u, tp, rd, rd, 0u, 0u);
                if (off != 0) enc_add_imm32(ctx, rd, rd, off);
                return true;
            }

            /* ELF32 SHT_REL R_ARM_THM_MOVW_ABS_NC / R_ARM_THM_MOVT_ABS carry a signed 16-bit
             * implicit addend in imm16 (both MOVW and MOVT encode the same 16-bit addend). */
            if (off >= -32768 && off <= 32767) {
                uint16_t a16 = (uint16_t)(int16_t)off;
                uint64_t p0 = cur_pos(ctx);
                enc_movw(ctx, rd, a16);
                pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p0, sym, R_ARM_THM_MOVW_ABS_NC, 0);
                uint64_t p1 = cur_pos(ctx);
                enc_movt(ctx, rd, a16);
                pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p1, sym, R_ARM_THM_MOVT_ABS, 0);
            } else {
                uint64_t p0 = cur_pos(ctx);
                enc_movw(ctx, rd, 0u);
                pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p0, sym, R_ARM_THM_MOVW_ABS_NC, 0);
                uint64_t p1 = cur_pos(ctx);
                enc_movt(ctx, rd, 0u);
                pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, p1, sym, R_ARM_THM_MOVT_ABS, 0);
                enc_add_imm32(ctx, rd, rd, off);
            }
            return true;
        }

        case MI_T2_LD: {
            uint32_t dst = gnum(ins->ops[0].u.preg), base = gnum(ins->ops[1].u.preg);
            int64_t disp = ins->ops[2].u.imm;
            if (disp >= -255 && disp <= 4095) {
                enc_ld_imm(ctx, dst, base, (int32_t)disp, ins->width, ins->is_signed);
            } else if (dst != base) {
                enc_add_imm32(ctx, dst, base, disp);
                enc_ld_imm(ctx, dst, dst, 0, ins->width, ins->is_signed);
            } else {
                uint32_t tmp = pick_tmp_num(dst, base);
                enc_add_imm32(ctx, tmp, base, disp);
                enc_ld_imm(ctx, dst, tmp, 0, ins->width, ins->is_signed);
            }
            return true;
        }

        case MI_T2_ST: {
            uint32_t src = gnum(ins->ops[0].u.preg), base = gnum(ins->ops[1].u.preg);
            int64_t disp = ins->ops[2].u.imm;
            if (disp >= -255 && disp <= 4095) {
                enc_st_imm(ctx, src, base, (int32_t)disp, ins->width);
            } else {
                uint32_t tmp = (src != 0u && base != 0u) ? 0u
                             : (src != 1u && base != 1u) ? 1u : 2u;
                enc_push_mask(ctx, 1u << tmp);
                enc_add_imm32(ctx, tmp, base, (base == 13u) ? (disp + 4) : disp);
                enc_st_imm(ctx, src, tmp, 0, ins->width);
                enc_pop_mask(ctx, 1u << tmp);
            }
            return true;
        }

        case MI_T2_LD_IDX: {
            uint32_t dst  = gnum(ins->ops[0].u.preg);
            uint32_t base = gnum(ins->ops[1].u.preg);
            uint32_t idx  = gnum(ins->ops[2].u.preg);
            uint32_t sh   = (uint32_t)ins->ops[3].u.imm & 3u;
            if (sh == 0u && is_lo(dst) && is_lo(base) && is_lo(idx)) {
                uint16_t op = (ins->width == 1u) ? (ins->is_signed ? 0x5600u : 0x5C00u)
                            : (ins->width == 2u) ? (ins->is_signed ? 0x5E00u : 0x5A00u)
                                                 : 0x5800u;
                emit16(ctx, (uint16_t)(op | (idx << 6u) | (base << 3u) | dst));
            } else {
                uint16_t op = (ins->width == 1u) ? (ins->is_signed ? 0xF910u : 0xF810u)
                            : (ins->width == 2u) ? (ins->is_signed ? 0xF930u : 0xF830u)
                                                 : 0xF850u;
                emit32_t2(ctx, (uint16_t)(op | base),
                               (uint16_t)((dst << 12u) | (sh << 4u) | idx));
            }
            return true;
        }

        case MI_T2_ST_IDX: {
            uint32_t src  = gnum(ins->ops[0].u.preg);
            uint32_t base = gnum(ins->ops[1].u.preg);
            uint32_t idx  = gnum(ins->ops[2].u.preg);
            uint32_t sh   = (uint32_t)ins->ops[3].u.imm & 3u;
            if (sh == 0u && is_lo(src) && is_lo(base) && is_lo(idx)) {
                uint16_t op = (ins->width == 1u) ? 0x5400u
                            : (ins->width == 2u) ? 0x5200u : 0x5000u;
                emit16(ctx, (uint16_t)(op | (idx << 6u) | (base << 3u) | src));
            } else {
                uint16_t op = (ins->width == 1u) ? 0xF800u
                            : (ins->width == 2u) ? 0xF820u : 0xF840u;
                emit32_t2(ctx, (uint16_t)(op | base),
                               (uint16_t)((src << 12u) | (sh << 4u) | idx));
            }
            return true;
        }

        case MI_T2_PUSH:
            enc_push_mask(ctx, (uint32_t)ins->ops[0].u.imm);
            return true;

        case MI_T2_POP:
            enc_pop_mask(ctx, (uint32_t)ins->ops[0].u.imm);
            return true;

        case MI_T2_VPUSH:
        case MI_T2_VPOP: {
            uint32_t first = (uint32_t)ins->ops[0].u.imm & 15u;
            uint32_t cnt   = (uint32_t)ins->ops[1].u.imm;
            uint16_t hw1   = (ins->op == MI_T2_VPUSH) ? 0xED2Du : 0xECBDu;
            uint16_t hw2   = (uint16_t)((first << 12u) | 0x0B00u | ((cnt * 2u) & 0xFFu));
            emit32_t2(ctx, hw1, hw2);
            ctx->r12_sp_valid = false;
            return true;
        }

        case MI_T2_ADJ_SP:
            enc_add_imm32(ctx, 13u, 13u, ins->ops[0].u.imm);
            return true;

        case MI_T2_ADD: {
            if (ins->aux_id == 8u && ins->op_count == 4u) {
                uint32_t dov = gnum(ins->ops[1].u.preg);
                MCond cc = t2_enc_ovf_alu_cond(ins);
                if (!enc_ovf_alu(ctx, ins)) return false;
                enc_ite(ctx, cc);
                if (is_lo(dov)) {
                    emit16(ctx, (uint16_t)(0x2000u | (dov << 8u) | 1u));
                    emit16(ctx, (uint16_t)(0x2000u | (dov << 8u) | 0u));
                } else {
                    enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, dov, 1u);
                    enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, dov, 0u);
                }
                return true;
            }
            if (ins->aux_id == 6u && ins->op_count == 6u) {
                uint32_t dlo = gnum(ins->ops[0].u.preg), dhi = gnum(ins->ops[1].u.preg);
                uint32_t alo = gnum(ins->ops[2].u.preg);
                uint32_t ahi = gnum(ins->ops[4].u.preg);
                if (ins->ops[3].kind == MOP_IMM) {
                    uint32_t imm = (uint32_t)ins->ops[3].u.imm;
                    if (is_lo(dlo) && is_lo(alo) && imm <= 7u) {
                        emit16(ctx, (uint16_t)(0x1C00u | (imm << 6u) | (alo << 3u) | dlo));
                    } else if (is_lo(dlo) && dlo == alo && imm <= 255u) {
                        emit16(ctx, (uint16_t)(0x3000u | (dlo << 8u) | imm));
                    } else {
                        uint32_t imm12 = 0u;
                        if (!t2_encode_mod_imm(imm, &imm12)) return false;
                        enc_dp_mod_imm(ctx, 0x8u, 1u, alo, dlo, imm12);
                    }
                } else {
                    uint32_t blo = gnum(ins->ops[3].u.preg);
                    if (is_lo(dlo) && is_lo(alo) && is_lo(blo)) {
                        emit16(ctx, (uint16_t)(0x1800u | (blo << 6u) | (alo << 3u) | dlo));
                    } else {
                        enc_dp_shifted(ctx, 0x8u, 1u, alo, dlo, blo, 0u, 0u);
                    }
                }
                if (ins->ops[5].kind == MOP_IMM) {
                    uint32_t imm12 = 0u;
                    if (!t2_encode_mod_imm((uint32_t)ins->ops[5].u.imm, &imm12)) return false;
                    enc_dp_mod_imm(ctx, 0xAu, 0u, ahi, dhi, imm12); /* adc dhi, ahi, #imm */
                } else {
                    enc_dp_shifted(ctx, 0xAu, 0u, ahi, dhi, gnum(ins->ops[5].u.preg), 0u, 0u);
                }
                return true;
            }
            uint32_t d = gnum(ins->ops[0].u.preg), a = gnum(ins->ops[1].u.preg), b = gnum(ins->ops[2].u.preg);
            if (ins->aux_id >= 1u && ins->aux_id <= 4u && ins->aux_width > 0u) {
                enc_dp_shifted(ctx, 0x8u, 0u, a, d, b, ins->aux_id - 1u, ins->aux_width);
            } else if (is_lo(d) && is_lo(a) && is_lo(b)) {
                emit16(ctx, (uint16_t)(0x1800u | (b << 6u) | (a << 3u) | d));
            } else if (d == a && d != 13u && b != 13u) {
                emit16(ctx, (uint16_t)(0x4400u | (((d >> 3u) & 1u) << 7u) | (b << 3u) | (d & 7u)));
            } else if (d == b && d != 13u && a != 13u) {
                emit16(ctx, (uint16_t)(0x4400u | (((d >> 3u) & 1u) << 7u) | (a << 3u) | (d & 7u)));
            } else {
                enc_dp_shifted(ctx, 0x8u, 0u, a, d, b, 0u, 0u);
            }
            return true;
        }

        case MI_T2_ADDI: {
            uint32_t d = gnum(ins->ops[0].u.preg), s = gnum(ins->ops[1].u.preg);
            if (ins->aux_id == 1u) {
                uint32_t imm12 = 0u;
                if (!t2_encode_mod_imm((uint32_t)ins->ops[2].u.imm, &imm12)) return false;
                enc_dp_mod_imm(ctx, 0xEu, 0u, s, d, imm12); /* rsb.w d, s, #imm */
                return true;
            }
            enc_add_imm32(ctx, d, s, ins->ops[2].u.imm);
            return true;
        }

        case MI_T2_SUB: {
            if (ins->aux_id == 8u && ins->op_count == 4u) {
                uint32_t dov = gnum(ins->ops[1].u.preg);
                MCond cc = t2_enc_ovf_alu_cond(ins);
                if (!enc_ovf_alu(ctx, ins)) return false;
                enc_ite(ctx, cc);
                if (is_lo(dov)) {
                    emit16(ctx, (uint16_t)(0x2000u | (dov << 8u) | 1u));
                    emit16(ctx, (uint16_t)(0x2000u | (dov << 8u) | 0u));
                } else {
                    enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, dov, 1u);
                    enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, dov, 0u);
                }
                return true;
            }
            if (ins->aux_id == 6u && ins->op_count == 6u) {
                uint32_t dlo = gnum(ins->ops[0].u.preg), dhi = gnum(ins->ops[1].u.preg);
                uint32_t alo = gnum(ins->ops[2].u.preg);
                uint32_t ahi = gnum(ins->ops[4].u.preg);
                if (ins->ops[3].kind == MOP_IMM) {
                    uint32_t imm = (uint32_t)ins->ops[3].u.imm;
                    if (is_lo(dlo) && is_lo(alo) && imm <= 7u) {
                        emit16(ctx, (uint16_t)(0x1E00u | (imm << 6u) | (alo << 3u) | dlo));
                    } else if (is_lo(dlo) && dlo == alo && imm <= 255u) {
                        emit16(ctx, (uint16_t)(0x3800u | (dlo << 8u) | imm));
                    } else {
                        uint32_t imm12 = 0u;
                        if (!t2_encode_mod_imm(imm, &imm12)) return false;
                        enc_dp_mod_imm(ctx, 0xDu, 1u, alo, dlo, imm12);
                    }
                } else {
                    uint32_t blo = gnum(ins->ops[3].u.preg);
                    if (is_lo(dlo) && is_lo(alo) && is_lo(blo)) {
                        emit16(ctx, (uint16_t)(0x1A00u | (blo << 6u) | (alo << 3u) | dlo));
                    } else {
                        enc_dp_shifted(ctx, 0xDu, 1u, alo, dlo, blo, 0u, 0u);
                    }
                }
                if (ins->ops[5].kind == MOP_IMM) {
                    uint32_t imm12 = 0u;
                    if (!t2_encode_mod_imm((uint32_t)ins->ops[5].u.imm, &imm12)) return false;
                    enc_dp_mod_imm(ctx, 0xBu, 0u, ahi, dhi, imm12); /* sbc dhi, ahi, #imm */
                } else {
                    enc_dp_shifted(ctx, 0xBu, 0u, ahi, dhi, gnum(ins->ops[5].u.preg), 0u, 0u);
                }
                return true;
            }
            uint32_t d = gnum(ins->ops[0].u.preg), a = gnum(ins->ops[1].u.preg), b = gnum(ins->ops[2].u.preg);
            if (ins->aux_id == 7u && ins->aux_width > 0u) {
                enc_dp_shifted(ctx, 0xEu, 0u, a, d, b, 0u, ins->aux_width); /* rsb.w d, a, b, lsl #k */
            } else if (ins->aux_id >= 1u && ins->aux_id <= 4u && ins->aux_width > 0u) {
                enc_dp_shifted(ctx, 0xDu, 0u, a, d, b, ins->aux_id - 1u, ins->aux_width);
            } else if (is_lo(d) && is_lo(a) && is_lo(b)) {
                emit16(ctx, (uint16_t)(0x1A00u | (b << 6u) | (a << 3u) | d));
            } else {
                enc_dp_shifted(ctx, 0xDu, 0u, a, d, b, 0u, 0u);
            }
            return true;
        }

        case MI_T2_NEG: {
            uint32_t d = gnum(ins->ops[0].u.preg), s = gnum(ins->ops[1].u.preg);
            if (is_lo(d) && is_lo(s)) {
                emit16(ctx, (uint16_t)(0x4240u | (s << 3u) | d)); /* rsbs d, s, #0 */
            } else {
                enc_dp_mod_imm(ctx, 0xEu, 0u, s, d, 0u);          /* rsb.w d, s, #0 */
            }
            return true;
        }

        case MI_T2_MUL: {
            uint32_t d = gnum(ins->ops[0].u.preg), a = gnum(ins->ops[1].u.preg), b = gnum(ins->ops[2].u.preg);
            if (ins->aux_id == 1u) {
                emit32_t2(ctx, (uint16_t)(0xFB50u | a), (uint16_t)(0xF000u | (d << 8u) | b)); /* smmul */
                return true;
            }
            if (is_lo(d) && is_lo(a) && is_lo(b) && (d == a || d == b)) {
                uint32_t other = (d == a) ? b : a;
                emit16(ctx, (uint16_t)(0x4340u | (other << 3u) | d)); /* muls d, other, d */
            } else {
                emit32_t2(ctx, (uint16_t)(0xFB00u | a), (uint16_t)(0xF000u | (d << 8u) | b)); /* mul */
            }
            return true;
        }

        case MI_T2_MLA: {
            uint32_t d  = gnum(ins->ops[0].u.preg);
            uint32_t a  = gnum(ins->ops[1].u.preg);
            uint32_t b  = gnum(ins->ops[2].u.preg);
            uint32_t ra = gnum(ins->ops[3].u.preg);
            uint16_t op = (ins->aux_id == 1u) ? 0xFB10u : 0xFB00u; /* smlabb / mla */
            emit32_t2(ctx, (uint16_t)(op | a), (uint16_t)((ra << 12u) | (d << 8u) | b));
            return true;
        }

        case MI_T2_MLS: {
            uint32_t d  = gnum(ins->ops[0].u.preg);
            uint32_t a  = gnum(ins->ops[1].u.preg);
            uint32_t b  = gnum(ins->ops[2].u.preg);
            uint32_t ra = gnum(ins->ops[3].u.preg);
            emit32_t2(ctx, (uint16_t)(0xFB00u | a), (uint16_t)((ra << 12u) | (d << 8u) | 0x0010u | b));
            return true;
        }

        case MI_T2_MUL_WIDE: {
            uint32_t dlo = gnum(ins->ops[0].u.preg), dhi = gnum(ins->ops[1].u.preg);
            uint32_t lhs = gnum(ins->ops[2].u.preg), rhs = gnum(ins->ops[3].u.preg);
            if (dlo == dhi) dlo = (dhi == 12u) ? 11u : 12u;
            uint16_t op = ins->is_signed ? 0xFB80u : 0xFBA0u; /* smull / umull */
            emit32_t2(ctx, (uint16_t)(op | lhs), (uint16_t)((dlo << 12u) | (dhi << 8u) | rhs));
            return true;
        }

        case MI_T2_DIV: {
            uint32_t d = gnum(ins->ops[0].u.preg), a = gnum(ins->ops[1].u.preg), b = gnum(ins->ops[2].u.preg);
            uint16_t op = ins->is_signed ? 0xFB90u : 0xFBB0u; /* sdiv / udiv */
            emit32_t2(ctx, (uint16_t)(op | a), (uint16_t)(0xF0F0u | (d << 8u) | b));
            return true;
        }

        case MI_T2_AND:
        case MI_T2_OR:
        case MI_T2_XOR: {
            uint32_t d = gnum(ins->ops[0].u.preg), a = gnum(ins->ops[1].u.preg), b = gnum(ins->ops[2].u.preg);
            bool has_sh = (ins->aux_id >= 1u && ins->aux_id <= 4u && ins->aux_width > 0u);
            if (ins->op == MI_T2_AND && ins->aux_lane2 == 1u) {
                if (has_sh) {
                    enc_dp_shifted(ctx, 0x1u, 0u, a, d, b, ins->aux_id - 1u, ins->aux_width);
                } else if (d == a && is_lo(d) && is_lo(b)) {
                    emit16(ctx, (uint16_t)(0x4380u | (b << 3u) | d)); /* bics */
                } else {
                    enc_dp_shifted(ctx, 0x1u, 0u, a, d, b, 0u, 0u);   /* bic.w */
                }
                return true;
            }
            uint32_t op4 = (ins->op == MI_T2_AND) ? 0x0u : (ins->op == MI_T2_OR) ? 0x2u : 0x4u;
            if (has_sh) {
                enc_dp_shifted(ctx, op4, 0u, a, d, b, ins->aux_id - 1u, ins->aux_width);
            } else if (is_lo(d) && is_lo(a) && is_lo(b) && (d == a || d == b)) {
                uint32_t other = (d == a) ? b : a;
                uint16_t op16  = (ins->op == MI_T2_AND) ? 0x4000u
                               : (ins->op == MI_T2_OR)  ? 0x4300u : 0x4040u;
                emit16(ctx, (uint16_t)(op16 | (other << 3u) | d));
            } else {
                enc_dp_shifted(ctx, op4, 0u, a, d, b, 0u, 0u);
            }
            return true;
        }

        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            uint32_t d = gnum(ins->ops[0].u.preg), s = gnum(ins->ops[1].u.preg);
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            uint32_t imm12 = 0u;
            if (ins->op == MI_T2_ANDI) {
                if (imm == 0xFFu) {
                    enc_ext(ctx, d, s, 1u, false);
                    return true;
                }
                if (imm == 0xFFFFu) {
                    enc_ext(ctx, d, s, 2u, false);
                    return true;
                }
                if (t2_encode_mod_imm(imm, &imm12)) {
                    enc_dp_mod_imm(ctx, 0x0u, 0u, s, d, imm12); /* and.w */
                    return true;
                }
                if (t2_encode_mod_imm(~imm, &imm12)) {
                    enc_dp_mod_imm(ctx, 0x1u, 0u, s, d, imm12); /* bic.w */
                    return true;
                }
                if (imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u) {
                    uint32_t w = 0u, t = imm;
                    while (t != 0u) { w++; t >>= 1u; }
                    emit32_t2(ctx, (uint16_t)(0xF3C0u | s),
                                   (uint16_t)((d << 8u) | ((w - 1u) & 0x1Fu))); /* ubfx d, s, #0, #w */
                    return true;
                }
            } else if (ins->op == MI_T2_ORI) {
                if (t2_encode_mod_imm(imm, &imm12)) {
                    enc_dp_mod_imm(ctx, 0x2u, 0u, s, d, imm12); /* orr.w */
                    return true;
                }
                if (t2_encode_mod_imm(~imm, &imm12)) {
                    enc_dp_mod_imm(ctx, 0x3u, 0u, s, d, imm12); /* orn.w */
                    return true;
                }
            } else { /* MI_T2_XORI */
                if (imm == 0xFFFFFFFFu) {
                    if (is_lo(d) && is_lo(s)) {
                        emit16(ctx, (uint16_t)(0x43C0u | (s << 3u) | d)); /* mvns */
                    } else {
                        enc_dp_shifted(ctx, 0x3u, 0u, 15u, d, s, 0u, 0u); /* mvn.w */
                    }
                    return true;
                }
                if (t2_encode_mod_imm(imm, &imm12)) {
                    enc_dp_mod_imm(ctx, 0x4u, 0u, s, d, imm12); /* eor.w */
                    return true;
                }
            }
            uint32_t op4 = (ins->op == MI_T2_ANDI) ? 0x0u : (ins->op == MI_T2_ORI) ? 0x2u : 0x4u;
            if (ctx->r12_valid && ctx->r12_val == imm && s != 12u && d != 12u) {
                enc_dp_shifted(ctx, op4, 0u, s, d, 12u, 0u, 0u);
            } else if (d != s) {
                enc_li32_cached(ctx, d, imm);
                enc_dp_shifted(ctx, op4, 0u, s, d, d, 0u, 0u);
                if (d == 12u) t2_inv_r12(ctx);
            } else {
                uint32_t tmp = pick_tmp_num(d, s);
                enc_li32_cached(ctx, tmp, imm);
                enc_dp_shifted(ctx, op4, 0u, s, d, tmp, 0u, 0u);
                if (d == 12u) t2_inv_r12(ctx);
            }
            return true;
        }

        case MI_T2_SHL:
        case MI_T2_LSR:
        case MI_T2_ASR: {
            uint32_t d = gnum(ins->ops[0].u.preg), a = gnum(ins->ops[1].u.preg), b = gnum(ins->ops[2].u.preg);
            bool is_ror = (ins->op == MI_T2_LSR && ins->aux_id == 1u);
            if (d == a && is_lo(d) && is_lo(b)) {
                uint16_t op16 = is_ror ? 0x41C0u
                              : (ins->op == MI_T2_SHL) ? 0x4080u
                              : (ins->op == MI_T2_LSR) ? 0x40C0u : 0x4100u;
                emit16(ctx, (uint16_t)(op16 | (b << 3u) | d));
            } else {
                uint32_t st = is_ror ? 3u
                            : (ins->op == MI_T2_SHL) ? 0u
                            : (ins->op == MI_T2_LSR) ? 1u : 2u;
                emit32_t2(ctx, (uint16_t)(0xFA00u | (st << 5u) | a),
                               (uint16_t)(0xF000u | (d << 8u) | b));
            }
            return true;
        }

        case MI_T2_SHLI:
        case MI_T2_LSRI:
        case MI_T2_ASRI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            uint32_t d = gnum(ins->ops[0].u.preg), s = gnum(ins->ops[1].u.preg);
            bool is_ror = (ins->op == MI_T2_LSRI && ins->aux_id == 1u);
            if (sh == 0u) {
                if (d != s) enc_mov_rr(ctx, d, s);
            } else if (is_ror) {
                enc_dp_shifted(ctx, 0x2u, 0u, 15u, d, s, 3u, sh); /* ror.w */
            } else if (is_lo(d) && is_lo(s)) {
                uint16_t op16 = (ins->op == MI_T2_SHLI) ? 0x0000u
                              : (ins->op == MI_T2_LSRI) ? 0x0800u : 0x1000u;
                emit16(ctx, (uint16_t)(op16 | (sh << 6u) | (s << 3u) | d));
            } else {
                uint32_t st = (ins->op == MI_T2_SHLI) ? 0u
                            : (ins->op == MI_T2_LSRI) ? 1u : 2u;
                enc_dp_shifted(ctx, 0x2u, 0u, 15u, d, s, st, sh);
            }
            return true;
        }

        case MI_T2_EXT:
            enc_ext(ctx, gnum(ins->ops[0].u.preg), gnum(ins->ops[1].u.preg), ins->width, ins->is_signed);
            return true;

        case MI_T2_BITOP: {
            uint32_t d = gnum(ins->ops[0].u.preg), s = gnum(ins->ops[1].u.preg);
            if (ins->aux_id == 0u) {
                emit32_t2(ctx, (uint16_t)(0xFAB0u | s), (uint16_t)(0xF080u | (d << 8u) | s)); /* clz */
            } else if (ins->aux_id == 1u) {
                emit32_t2(ctx, (uint16_t)(0xFA90u | s), (uint16_t)(0xF0A0u | (d << 8u) | s)); /* rbit */
                emit32_t2(ctx, (uint16_t)(0xFAB0u | d), (uint16_t)(0xF080u | (d << 8u) | d)); /* clz */
            } else if (ins->aux_id == 2u) {
                if (ins->width == 2u) {
                    if (is_lo(d) && is_lo(s)) emit16(ctx, (uint16_t)(0xBA40u | (s << 3u) | d));
                    else emit32_t2(ctx, (uint16_t)(0xFA90u | s), (uint16_t)(0xF090u | (d << 8u) | s));
                    enc_ext(ctx, d, d, 2u, false);
                } else {
                    if (is_lo(d) && is_lo(s)) emit16(ctx, (uint16_t)(0xBA00u | (s << 3u) | d));
                    else emit32_t2(ctx, (uint16_t)(0xFA90u | s), (uint16_t)(0xF080u | (d << 8u) | s));
                }
            } else if (ins->aux_id == 3u) {
                emit32_t2(ctx, (uint16_t)(0xFA90u | s), (uint16_t)(0xF0A0u | (d << 8u) | s)); /* rbit */
            } else if (ins->aux_id == 5u) {
                uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                uint32_t lsb = imm & 0x1Fu;
                uint32_t w   = (imm >> 8u) & 0xFFu;
                uint32_t imm3 = (lsb >> 2u) & 7u;
                uint32_t imm2 = lsb & 3u;
                emit32_t2(ctx, (uint16_t)(0xF3C0u | s),
                               (uint16_t)((imm3 << 12u) | (d << 8u) | (imm2 << 6u) | ((w - 1u) & 0x1Fu)));
            } else if (ins->aux_id == 6u) {
                uint32_t sat = (uint32_t)ins->ops[2].u.imm & 0x1Fu;
                emit32_t2(ctx, (uint16_t)(0xF380u | s), (uint16_t)((d << 8u) | sat)); /* usat */
            } else if (ins->aux_id == 7u) {
                uint32_t imm  = (uint32_t)ins->ops[2].u.imm;
                uint32_t sat  = imm & 0xFFu;
                uint32_t sh   = (imm >> 8u) & 0x1Fu;
                uint32_t satm = (sat - 1u) & 0x1Fu;
                uint32_t imm3 = (sh >> 2u) & 7u;
                uint32_t imm2 = sh & 3u;
                uint16_t hw1  = (sh != 0u) ? (uint16_t)(0xF320u | s) : (uint16_t)(0xF300u | s);
                emit32_t2(ctx, hw1, (uint16_t)((imm3 << 12u) | (d << 8u) | (imm2 << 6u) | satm)); /* ssat */
            } else {
                /* SWAR 32-bit popcount using two temps distinct from d and s. */
                static const uint32_t CANDS[4] = { 12u, 11u, 10u, 0u };
                uint32_t a = 99u, b = 99u;
                for (uint32_t k = 0u; k < 4u; ++k) {
                    if (CANDS[k] != d && CANDS[k] != s) {
                        if (a == 99u) a = CANDS[k];
                        else { b = CANDS[k]; break; }
                    }
                }
                uint32_t save_mask = 0u;
                if (a != 12u) save_mask |= (1u << a);
                if (b != 12u) save_mask |= (1u << b);
                if (save_mask != 0u) enc_push_mask(ctx, save_mask);
                if (d != s) enc_mov_rr(ctx, d, s);
                enc_li32(ctx, a, 0x55555555u);
                enc_dp_shifted(ctx, 0x0u, 0u, a, b, d, 1u, 1u);   /* and.w b, a, d, lsr #1 */
                enc_dp_shifted(ctx, 0xDu, 0u, d, d, b, 0u, 0u);   /* sub.w d, d, b */
                enc_li32(ctx, a, 0x33333333u);
                enc_dp_shifted(ctx, 0x0u, 0u, d, b, a, 0u, 0u);   /* and.w b, d, a */
                enc_dp_shifted(ctx, 0x0u, 0u, a, d, d, 1u, 2u);   /* and.w d, a, d, lsr #2 */
                enc_dp_shifted(ctx, 0x8u, 0u, d, d, b, 0u, 0u);   /* add.w d, d, b */
                enc_li32(ctx, a, 0x0F0F0F0Fu);
                enc_dp_shifted(ctx, 0x8u, 0u, d, d, d, 1u, 4u);   /* add.w d, d, d, lsr #4 */
                enc_dp_shifted(ctx, 0x0u, 0u, d, d, a, 0u, 0u);   /* and.w d, d, a */
                enc_li32(ctx, a, 0x01010101u);
                emit32_t2(ctx, (uint16_t)(0xFB00u | d), (uint16_t)(0xF000u | (d << 8u) | a)); /* mul */
                enc_dp_shifted(ctx, 0x2u, 0u, 15u, d, d, 1u, 24u); /* lsr.w d, d, #24 */
                if (save_mask != 0u) enc_pop_mask(ctx, save_mask);
            }
            return true;
        }

        case MI_T2_CMP_SET:
        case MI_T2_CMPI_SET: {
            uint32_t d = gnum(ins->ops[0].u.preg);
            MCond cc = ins->ops[3].u.cond;
            if (ins->op == MI_T2_CMP_SET) {
                enc_cmp_rr(ctx, gnum(ins->ops[1].u.preg), gnum(ins->ops[2].u.preg));
            } else {
                enc_cmp_imm32(ctx, gnum(ins->ops[1].u.preg), (uint32_t)ins->ops[2].u.imm);
            }
            enc_ite(ctx, cc);
            if (is_lo(d)) {
                emit16(ctx, (uint16_t)(0x2000u | (d << 8u) | 1u));
                emit16(ctx, (uint16_t)(0x2000u | (d << 8u) | 0u));
            } else {
                enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, d, 1u);
                enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, d, 0u);
            }
            return true;
        }

        case MI_T2_SELECT: {
            uint32_t d  = gnum(ins->ops[0].u.preg);
            uint32_t c  = gnum(ins->ops[1].u.preg);
            uint32_t tv = gnum(ins->ops[2].u.preg);
            uint32_t fv = gnum(ins->ops[3].u.preg);
            if (tv == fv) {
                if (d != tv) enc_mov_rr(ctx, d, tv);
                return true;
            }
            enc_cmp_mod_imm(ctx, c, 0u);
            if (d == tv) {
                enc_it(ctx, MCOND_EQ);
                enc_mov_rr(ctx, d, fv);
            } else if (d == fv) {
                enc_it(ctx, MCOND_NE);
                enc_mov_rr(ctx, d, tv);
            } else {
                enc_ite(ctx, MCOND_NE);
                enc_mov_rr(ctx, d, tv);
                enc_mov_rr(ctx, d, fv);
            }
            return true;
        }

        case MI_T2_CMP_SELECT: {
            uint32_t d   = gnum(ins->ops[0].u.preg);
            uint32_t lhs = gnum(ins->ops[1].u.preg);
            if (t2_common_op_same(&ins->ops[3], &ins->ops[4])) {
                if (ins->ops[3].kind == MOP_IMM) {
                    enc_li32(ctx, d, (uint32_t)ins->ops[3].u.imm);
                } else {
                    uint32_t tv = gnum(ins->ops[3].u.preg);
                    if (d != tv) enc_mov_rr(ctx, d, tv);
                }
                return true;
            }
            if (ins->aux_id2 == 1u) {
                if (ins->ops[2].kind == MOP_IMM) {
                    enc_tst_imm32(ctx, lhs, (uint32_t)ins->ops[2].u.imm);
                } else {
                    uint32_t rhs = gnum(ins->ops[2].u.preg);
                    if (is_lo(lhs) && is_lo(rhs)) {
                        emit16(ctx, (uint16_t)(0x4200u | (rhs << 3u) | lhs));
                    } else {
                        enc_dp_shifted(ctx, 0x0u, 1u, lhs, 15u, rhs, 0u, 0u);
                    }
                }
            } else if (ins->ops[2].kind == MOP_IMM) {
                enc_cmp_imm32(ctx, lhs, (uint32_t)ins->ops[2].u.imm);
            } else {
                enc_cmp_rr(ctx, lhs, gnum(ins->ops[2].u.preg));
            }
            t2_enc_cmp_select_body(ctx, ins);
            return true;
        }

        case MI_T2_VLD:
        case MI_T2_VST: {
            bool is_load = (ins->op == MI_T2_VLD);
            bool is64    = (ins->width == 8u);
            uint32_t vr  = is64 ? dnum(ins->ops[0].u.preg) : snum(ins->ops[0].u.preg);
            uint32_t base = gnum(ins->ops[1].u.preg);
            int64_t disp  = ins->ops[2].u.imm;
            if (disp >= -1020 && disp <= 1020 && (disp & 3) == 0) {
                enc_vldr_vstr(ctx, is_load, is64, vr, base, (int32_t)disp);
            } else {
                uint32_t tmp = pick_tmp_num(base, 13u);
                enc_push_mask(ctx, 1u << tmp);
                enc_add_imm32(ctx, tmp, base, (base == 13u) ? (disp + 4) : disp);
                enc_vldr_vstr(ctx, is_load, is64, vr, tmp, 0);
                enc_pop_mask(ctx, 1u << tmp);
            }
            return true;
        }

        case MI_T2_VMOV_F: {
            MPReg dr = ins->ops[0].u.preg, sr = ins->ops[1].u.preg;
            if (dr != sr) {
                if (ins->width == 8u) enc_vmov_f64(ctx, dnum(dr), dnum(sr));
                else                  enc_vmov_f32(ctx, snum(dr), snum(sr));
            }
            return true;
        }

        case MI_T2_LOAD_IMM_FP: {
            MPReg dr = ins->ops[0].u.preg;
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            bool is64 = (ins->width == 8u);
            uint8_t imm8 = 0u;
            if (t2_vfp_imm8(bits, is64, &imm8)) {
                uint32_t hi4 = ((uint32_t)imm8 >> 4u) & 0xFu;
                uint32_t lo4 = (uint32_t)imm8 & 0xFu;
                if (is64) {
                    emit32_t2(ctx, (uint16_t)(0xEEB0u | hi4),
                                   (uint16_t)((dnum(dr) << 12u) | 0x0B00u | lo4));
                } else {
                    uint32_t sd = snum(dr);
                    emit32_t2(ctx, (uint16_t)(0xEEB0u | ((sd & 1u) << 6u) | hi4),
                                   (uint16_t)(((sd >> 1u) << 12u) | 0x0A00u | lo4));
                }
                return true;
            }
            if (is64) {
                enc_li32_cached(ctx, 12u, (uint32_t)(bits & 0xFFFFFFFFu));
                enc_li32(ctx, 11u, (uint32_t)((bits >> 32u) & 0xFFFFFFFFu));
                /* vmov d, r12, r11 */
                emit32_t2(ctx, (uint16_t)(0xEC40u | 11u),
                               (uint16_t)((12u << 12u) | 0x0B10u | dnum(dr)));
            } else {
                uint32_t sd = snum(dr);
                enc_li32_cached(ctx, 12u, (uint32_t)(bits & 0xFFFFFFFFu));
                /* vmov s, r12 */
                emit32_t2(ctx, (uint16_t)(0xEE00u | (sd >> 1u)),
                               (uint16_t)((12u << 12u) | 0x0A10u | ((sd & 1u) << 7u)));
            }
            return true;
        }

        case MI_T2_VMOV_G2S: {
            uint32_t sn = snum(ins->ops[0].u.preg), rt = gnum(ins->ops[1].u.preg);
            emit32_t2(ctx, (uint16_t)(0xEE00u | (sn >> 1u)),
                           (uint16_t)((rt << 12u) | 0x0A10u | ((sn & 1u) << 7u)));
            return true;
        }

        case MI_T2_VMOV_S2G: {
            uint32_t rt = gnum(ins->ops[0].u.preg), sn = snum(ins->ops[1].u.preg);
            emit32_t2(ctx, (uint16_t)(0xEE10u | (sn >> 1u)),
                           (uint16_t)((rt << 12u) | 0x0A10u | ((sn & 1u) << 7u)));
            return true;
        }

        case MI_T2_VMOV_G2D: {
            uint32_t dm  = dnum(ins->ops[0].u.preg);
            uint32_t rt  = gnum(ins->ops[1].u.preg);
            uint32_t rt2 = gnum(ins->ops[2].u.preg);
            emit32_t2(ctx, (uint16_t)(0xEC40u | rt2),
                           (uint16_t)((rt << 12u) | 0x0B10u | dm));
            return true;
        }

        case MI_T2_VMOV_D2G: {
            uint32_t rt  = gnum(ins->ops[0].u.preg);
            uint32_t rt2 = gnum(ins->ops[1].u.preg);
            uint32_t dm  = dnum(ins->ops[2].u.preg);
            emit32_t2(ctx, (uint16_t)(0xEC50u | rt2),
                           (uint16_t)((rt << 12u) | 0x0B10u | dm));
            return true;
        }

        case MI_T2_PACK_S2: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (d == b && d != a) {
                enc_vmov_f32(ctx, 30u, t2_s_lo(b));
                enc_vmov_f32(ctx, t2_s_lo(d), t2_s_lo(a));
                enc_vmov_f32(ctx, t2_s_hi(d), 30u);
            } else {
                if (d != a) enc_vmov_f32(ctx, t2_s_lo(d), t2_s_lo(a));
                enc_vmov_f32(ctx, t2_s_hi(d), t2_s_lo(b));
            }
            return true;
        }

        case MI_T2_UNPACK_S: {
            uint32_t d_s = t2_s_lo(ins->ops[0].u.preg);
            uint32_t s_s = t2_s_lo(ins->ops[1].u.preg) + (uint32_t)(ins->aux_width & 1u);
            if (d_s != s_s) enc_vmov_f32(ctx, d_s, s_s);
            return true;
        }

        case MI_T2_FADD:
        case MI_T2_FSUB:
        case MI_T2_FMUL:
        case MI_T2_FDIV: {
            uint16_t op1 = (ins->op == MI_T2_FADD) ? 0xEE30u
                         : (ins->op == MI_T2_FSUB) ? 0xEE30u
                         : (ins->op == MI_T2_FMUL) ? 0xEE20u : 0xEE80u;
            uint16_t sub_bit = (ins->op == MI_T2_FSUB) ? 0x0040u : 0x0000u;
            if (ins->width == 8u) {
                uint32_t dd = dnum(ins->ops[0].u.preg);
                uint32_t dn = dnum(ins->ops[1].u.preg);
                uint32_t dm = dnum(ins->ops[2].u.preg);
                emit32_t2(ctx, (uint16_t)(op1 | dn),
                               (uint16_t)((dd << 12u) | 0x0B00u | sub_bit | dm));
            } else {
                uint32_t sd = snum(ins->ops[0].u.preg);
                uint32_t sn = snum(ins->ops[1].u.preg);
                uint32_t sm = snum(ins->ops[2].u.preg);
                emit32_t2(ctx, (uint16_t)(op1 | ((sd & 1u) << 6u) | (sn >> 1u)),
                               (uint16_t)(((sd >> 1u) << 12u) | 0x0A00u | sub_bit
                                          | ((sn & 1u) << 7u) | ((sm & 1u) << 5u) | (sm >> 1u)));
            }
            return true;
        }

        case MI_T2_FMADD: {
            /* aux_id: 0=vfma (+a*b+acc, 0xEEA0 op3=0), 1=vfms (-a*b+acc, 0xEEA0 op3=1),
             *         2=vfnma (-a*b-acc, 0xEE90 op3=1), 3=vfnms (+a*b-acc, 0xEE90 op3=0) */
            uint32_t kind = ins->aux_id & 3u;
            uint16_t op1 = (kind < 2u) ? 0xEEA0u : 0xEE90u;
            uint16_t op3 = (kind == 1u || kind == 2u) ? 0x0040u : 0x0000u;
            if (ins->width == 8u) {
                uint32_t dd = dnum(ins->ops[0].u.preg);
                uint32_t dn = dnum(ins->ops[1].u.preg);
                uint32_t dm = dnum(ins->ops[2].u.preg);
                emit32_t2(ctx, (uint16_t)(op1 | dn),
                               (uint16_t)((dd << 12u) | 0x0B00u | op3 | dm));
            } else {
                uint32_t sd = snum(ins->ops[0].u.preg);
                uint32_t sn = snum(ins->ops[1].u.preg);
                uint32_t sm = snum(ins->ops[2].u.preg);
                emit32_t2(ctx, (uint16_t)(op1 | ((sd & 1u) << 6u) | (sn >> 1u)),
                               (uint16_t)(((sd >> 1u) << 12u) | 0x0A00u | op3
                                          | ((sn & 1u) << 7u) | ((sm & 1u) << 5u) | (sm >> 1u)));
            }
            return true;
        }

        case MI_T2_FNEG:
        case MI_T2_FABS:
        case MI_T2_FSQRT: {
            uint16_t op1 = (ins->op == MI_T2_FABS) ? 0xEEB0u : 0xEEB1u;
            uint16_t op2 = (ins->op == MI_T2_FNEG) ? 0x0040u : 0x00C0u;
            if (ins->width == 8u) {
                uint32_t dd = dnum(ins->ops[0].u.preg), dm = dnum(ins->ops[1].u.preg);
                emit32_t2(ctx, op1, (uint16_t)((dd << 12u) | 0x0B00u | op2 | dm));
            } else {
                uint32_t sd = snum(ins->ops[0].u.preg), sm = snum(ins->ops[1].u.preg);
                emit32_t2(ctx, (uint16_t)(op1 | ((sd & 1u) << 6u)),
                               (uint16_t)(((sd >> 1u) << 12u) | 0x0A00u | op2
                                          | ((sm & 1u) << 5u) | (sm >> 1u)));
            }
            return true;
        }

        case MI_T2_FCVT_F2F:
            if (ins->width == 8u) {
                /* vcvt.f64.f32 dd, sm */
                uint32_t dd = dnum(ins->ops[0].u.preg), sm = snum(ins->ops[1].u.preg);
                emit32_t2(ctx, 0xEEB7u,
                               (uint16_t)((dd << 12u) | 0x0AC0u | ((sm & 1u) << 5u) | (sm >> 1u)));
            } else {
                /* vcvt.f32.f64 sd, dm */
                uint32_t sd = snum(ins->ops[0].u.preg), dm = dnum(ins->ops[1].u.preg);
                emit32_t2(ctx, (uint16_t)(0xEEB7u | ((sd & 1u) << 6u)),
                               (uint16_t)(((sd >> 1u) << 12u) | 0x0BC0u | dm));
            }
            return true;

        case MI_T2_FCVT_I2F: {
            uint32_t rs = gnum(ins->ops[1].u.preg);
            /* vmov s30, rs (s30: Vn=15, N=0) */
            emit32_t2(ctx, 0xEE0Fu, (uint16_t)((rs << 12u) | 0x0A10u));
            uint16_t sign_bit = ins->is_signed ? 0x00C0u : 0x0040u;
            if (ins->width == 8u) {
                /* vcvt.f64.{s32,u32} dd, s30 */
                uint32_t dd = dnum(ins->ops[0].u.preg);
                emit32_t2(ctx, 0xEEB8u, (uint16_t)((dd << 12u) | 0x0B00u | sign_bit | 15u));
            } else {
                /* vcvt.f32.{s32,u32} sd, s30 */
                uint32_t sd = snum(ins->ops[0].u.preg);
                emit32_t2(ctx, (uint16_t)(0xEEB8u | ((sd & 1u) << 6u)),
                               (uint16_t)(((sd >> 1u) << 12u) | 0x0A00u | sign_bit | 15u));
            }
            return true;
        }

        case MI_T2_FCVT_F2I: {
            uint16_t op1 = ins->is_signed ? 0xEEBDu : 0xEEBCu;
            /* s30: Vd=15, D=0; opc=1 (RTZ) => 0x00C0 */
            if (ins->width == 8u) {
                uint32_t dm = dnum(ins->ops[1].u.preg);
                emit32_t2(ctx, op1, (uint16_t)(0xFBC0u | dm));
            } else {
                uint32_t sm = snum(ins->ops[1].u.preg);
                emit32_t2(ctx, op1, (uint16_t)(0xFAC0u | ((sm & 1u) << 5u) | (sm >> 1u)));
            }
            /* vmov rd, s30 */
            uint32_t rd = gnum(ins->ops[0].u.preg);
            emit32_t2(ctx, 0xEE1Fu, (uint16_t)((rd << 12u) | 0x0A10u));
            return true;
        }

        case MI_T2_FCMP_SET: {
            uint32_t d = gnum(ins->ops[0].u.preg);
            if (ins->width == 8u) {
                uint32_t dd = dnum(ins->ops[1].u.preg), dm = dnum(ins->ops[2].u.preg);
                emit32_t2(ctx, 0xEEB4u, (uint16_t)((dd << 12u) | 0x0B40u | dm));
            } else {
                uint32_t sd = snum(ins->ops[1].u.preg), sm = snum(ins->ops[2].u.preg);
                emit32_t2(ctx, (uint16_t)(0xEEB4u | ((sd & 1u) << 6u)),
                               (uint16_t)(((sd >> 1u) << 12u) | 0x0A40u | ((sm & 1u) << 5u) | (sm >> 1u)));
            }
            /* vmrs APSR_nzcv, FPSCR */
            emit32_t2(ctx, 0xEEF1u, 0xFA10u);
            if (ins->aux_id == 2u) {
                /* ONE: !VS && NE (use 32-bit mov.w so flags are never clobbered!) */
                enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, d, 0u);
                enc_it(ctx, MCOND_VC);
                enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, d, 1u);
                enc_it(ctx, MCOND_EQ);
                enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, d, 0u);
            } else if (ins->aux_id == 1u) {
                /* UEQ / unord_true: VS || cc */
                MCond cc = ins->ops[3].u.cond;
                enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, d, 0u);
                enc_it(ctx, MCOND_VS);
                enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, d, 1u);
                enc_it(ctx, cc);
                enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, d, 1u);
            } else {
                MCond cc = ins->ops[3].u.cond;
                enc_ite(ctx, cc);
                enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, d, 1u);
                enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, d, 0u);
            }
            return true;
        }

        case MI_T2_FSELECT: {
            MPReg d = ins->ops[0].u.preg, c = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            bool is64 = (ins->width == 8u);
            if (tv == fv) {
                if (d != tv) {
                    if (is64) enc_vmov_f64(ctx, dnum(d), dnum(tv));
                    else      enc_vmov_f32(ctx, snum(d), snum(tv));
                }
                return true;
            }
            enc_cmp_mod_imm(ctx, gnum(c), 0u);
            if (d == tv) {
                enc_it(ctx, MCOND_EQ);
                if (is64) enc_vmov_f64(ctx, dnum(d), dnum(fv));
                else      enc_vmov_f32(ctx, snum(d), snum(fv));
            } else if (d == fv) {
                enc_it(ctx, MCOND_NE);
                if (is64) enc_vmov_f64(ctx, dnum(d), dnum(tv));
                else      enc_vmov_f32(ctx, snum(d), snum(tv));
            } else {
                enc_ite(ctx, MCOND_NE);
                if (is64) {
                    enc_vmov_f64(ctx, dnum(d), dnum(tv));
                    enc_vmov_f64(ctx, dnum(d), dnum(fv));
                } else {
                    enc_vmov_f32(ctx, snum(d), snum(tv));
                    enc_vmov_f32(ctx, snum(d), snum(fv));
                }
            }
            return true;
        }

        case MI_T2_DMB:
            emit32_t2(ctx, 0xF3BFu, 0x8F5Bu); /* dmb ish */
            return true;

        case MI_T2_ATOMIC_LD: {
            uint32_t rt = gnum(ins->ops[0].u.preg), rn = gnum(ins->ops[1].u.preg);
            if (pir_arm_has_lda_stl(ctx->base.target)) {
                uint16_t sub = (ins->width == 1u) ? 0x0F8Fu : (ins->width == 2u) ? 0x0F9Fu : 0x0FAFu;
                emit32_t2(ctx, (uint16_t)(0xE8D0u | rn), (uint16_t)((rt << 12u) | sub));
                return true;
            }
            uint16_t op = (ins->width == 1u) ? 0xF890u : (ins->width == 2u) ? 0xF8B0u : 0xF8D0u;
            emit32_t2(ctx, (uint16_t)(op | rn), (uint16_t)(rt << 12u));
            emit32_t2(ctx, 0xF3BFu, 0x8F5Bu); /* dmb ish */
            return true;
        }

        case MI_T2_ATOMIC_ST: {
            uint32_t rt = gnum(ins->ops[0].u.preg), rn = gnum(ins->ops[1].u.preg);
            if (pir_arm_has_lda_stl(ctx->base.target)) {
                uint16_t sub = (ins->width == 1u) ? 0x0F8Fu : (ins->width == 2u) ? 0x0F9Fu : 0x0FAFu;
                emit32_t2(ctx, (uint16_t)(0xE8C0u | rn), (uint16_t)((rt << 12u) | sub));
                return true;
            }
            uint16_t op = (ins->width == 1u) ? 0xF880u : (ins->width == 2u) ? 0xF8A0u : 0xF8C0u;
            emit32_t2(ctx, 0xF3BFu, 0x8F5Bu); /* dmb ish */
            emit32_t2(ctx, (uint16_t)(op | rn), (uint16_t)(rt << 12u));
            emit32_t2(ctx, 0xF3BFu, 0x8F5Bu); /* dmb ish */
            return true;
        }

        case MI_T2_ATOMIC_RMW: {
            uint32_t d = gnum(ins->ops[0].u.preg);
            uint32_t p = gnum(ins->ops[1].u.preg);
            uint32_t v = gnum(ins->ops[2].u.preg);
            const uint32_t t_nv = 12u, t_st = 11u;
            emit32_t2(ctx, 0xF3BFu, 0x8F5Bu); /* dmb ish */
            uint64_t lp_pos = cur_pos(ctx);
            if (ins->width == 1u)      emit32_t2(ctx, (uint16_t)(0xE8D0u | p), (uint16_t)((d << 12u) | 0x0F4Fu));
            else if (ins->width == 2u) emit32_t2(ctx, (uint16_t)(0xE8D0u | p), (uint16_t)((d << 12u) | 0x0F5Fu));
            else                       emit32_t2(ctx, (uint16_t)(0xE850u | p), (uint16_t)((d << 12u) | 0x0F00u));
            switch ((PirRmwOp)ins->aux_id) {
                case PIR_RMW_XCHG: enc_mov_rr(ctx, t_nv, v); break;
                case PIR_RMW_ADD:  enc_dp_shifted(ctx, 0x8u, 0u, d, t_nv, v, 0u, 0u); break;
                case PIR_RMW_SUB:  enc_dp_shifted(ctx, 0xDu, 0u, d, t_nv, v, 0u, 0u); break;
                case PIR_RMW_AND:  enc_dp_shifted(ctx, 0x0u, 0u, d, t_nv, v, 0u, 0u); break;
                case PIR_RMW_OR:   enc_dp_shifted(ctx, 0x2u, 0u, d, t_nv, v, 0u, 0u); break;
                case PIR_RMW_XOR:  enc_dp_shifted(ctx, 0x4u, 0u, d, t_nv, v, 0u, 0u); break;
                case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
            }
            if (ins->width == 1u)      emit32_t2(ctx, (uint16_t)(0xE8C0u | p), (uint16_t)((t_nv << 12u) | 0x0F40u | t_st));
            else if (ins->width == 2u) emit32_t2(ctx, (uint16_t)(0xE8C0u | p), (uint16_t)((t_nv << 12u) | 0x0F50u | t_st));
            else                       emit32_t2(ctx, (uint16_t)(0xE840u | p), (uint16_t)((t_nv << 12u) | (t_st << 8u)));
            enc_cmp_mod_imm(ctx, t_st, 0u);
            int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)(cur_pos(ctx) + 4u));
            enc_bcc_w(ctx, arm_cond(MCOND_NE), back);
            emit32_t2(ctx, 0xF3BFu, 0x8F5Bu); /* dmb ish */
            return true;
        }

        case MI_T2_ATOMIC_CAS: {
            uint32_t d_old = gnum(ins->ops[0].u.preg);
            uint32_t d_ok  = gnum(ins->ops[1].u.preg);
            uint32_t p     = gnum(ins->ops[2].u.preg);
            uint32_t exp   = gnum(ins->ops[3].u.preg);
            uint32_t des   = gnum(ins->ops[4].u.preg);
            emit32_t2(ctx, 0xF3BFu, 0x8F5Bu); /* dmb ish */
            uint64_t lp_pos = cur_pos(ctx);
            if (ins->width == 1u)      emit32_t2(ctx, (uint16_t)(0xE8D0u | p), (uint16_t)((d_old << 12u) | 0x0F4Fu));
            else if (ins->width == 2u) emit32_t2(ctx, (uint16_t)(0xE8D0u | p), (uint16_t)((d_old << 12u) | 0x0F5Fu));
            else                       emit32_t2(ctx, (uint16_t)(0xE850u | p), (uint16_t)((d_old << 12u) | 0x0F00u));
            enc_cmp_rr(ctx, d_old, exp);
            uint64_t fail_br_pos = cur_pos(ctx);
            enc_bcc_w(ctx, arm_cond(MCOND_NE), 0); /* bne.w fail */
            if (ins->width == 1u)      emit32_t2(ctx, (uint16_t)(0xE8C0u | p), (uint16_t)((des << 12u) | 0x0F40u | 12u));
            else if (ins->width == 2u) emit32_t2(ctx, (uint16_t)(0xE8C0u | p), (uint16_t)((des << 12u) | 0x0F50u | 12u));
            else                       emit32_t2(ctx, (uint16_t)(0xE840u | p), (uint16_t)((des << 12u) | (12u << 8u)));
            enc_cmp_mod_imm(ctx, 12u, 0u);
            int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)(cur_pos(ctx) + 4u));
            enc_bcc_w(ctx, arm_cond(MCOND_NE), back);
            enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, d_ok, 1u); /* mov.w d_ok, #1 */
            uint64_t done_br_pos = cur_pos(ctx);
            enc_b_w(ctx, 0); /* b.w done */
            uint64_t fail_pos = cur_pos(ctx);
            {
                uint16_t hw1 = 0u, hw2 = 0u;
                make_bcc_w(arm_cond(MCOND_NE), (int32_t)((int64_t)fail_pos - (int64_t)(fail_br_pos + 4u)), &hw1, &hw2);
                patch32_t2(ctx, ctx->cur_sec, fail_br_pos, hw1, hw2);
            }
            emit32_t2(ctx, 0xF3BFu, 0x8F2Fu); /* clrex */
            enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, d_ok, 0u); /* mov.w d_ok, #0 */
            uint64_t done_pos = cur_pos(ctx);
            {
                uint16_t hw1 = 0u, hw2 = 0u;
                make_b_w((int32_t)((int64_t)done_pos - (int64_t)(done_br_pos + 4u)), &hw1, &hw2);
                patch32_t2(ctx, ctx->cur_sec, done_br_pos, hw1, hw2);
            }
            emit32_t2(ctx, 0xF3BFu, 0x8F5Bu); /* dmb ish */
            return true;
        }

        case MI_T2_B:
            enc_b_block(ctx, mf, redir_blk(ctx, ins->ops[0].u.block_id));
            return true;

        case MI_T2_BC:
        case MI_T2_BCI:
        case MI_T2_TST_BR: {
            MCond cc = MCOND_EQ;
            if (!enc_cond_cmp(ctx, ins, &cc)) return false;
            enc_bcc_block(ctx, mf, cc, redir_blk(ctx, ins->ops[3].u.block_id));
            return true;
        }

        case MI_T2_FBC: {
            MCond cc = ins->ops[2].u.cond;
            if (ins->width == 8u) {
                uint32_t dd = dnum(ins->ops[0].u.preg), dm = dnum(ins->ops[1].u.preg);
                emit32_t2(ctx, 0xEEB4u, (uint16_t)((dd << 12u) | 0x0B40u | dm));
            } else {
                uint32_t sd = snum(ins->ops[0].u.preg), sm = snum(ins->ops[1].u.preg);
                emit32_t2(ctx, (uint16_t)(0xEEB4u | ((sd & 1u) << 6u)),
                               (uint16_t)(((sd >> 1u) << 12u) | 0x0A40u | ((sm & 1u) << 5u) | (sm >> 1u)));
            }
            emit32_t2(ctx, 0xEEF1u, 0xFA10u); /* vmrs APSR_nzcv, FPSCR */
            enc_bcc_block(ctx, mf, cc, redir_blk(ctx, ins->ops[3].u.block_id));
            return true;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z: {
            uint32_t rn = gnum(ins->ops[0].u.preg);
            uint32_t tgt_blk = redir_blk(ctx, ins->ops[1].u.block_id);
            if (is_lo(rn) &&
                t2_max_fwd_bytes(ctx, mf, ctx->cur_blk, ctx->cur_post_max_bytes, tgt_blk) <= 128u) {
                uint64_t pos = cur_pos(ctx);
                uint16_t base = (ins->op == MI_T2_BR_NZ) ? 0xB900u : 0xB100u;
                emit16(ctx, (uint16_t)(base | rn));
                add_fixup(ctx, T2_FIX_CBZ, ctx->cur_sec, pos, tgt_blk, 0u, 0u);
                return true;
            }
            MCond cc = MCOND_EQ;
            if (!enc_cond_cmp(ctx, ins, &cc)) return false;
            enc_bcc_block(ctx, mf, cc, tgt_blk);
            return true;
        }

        case MI_T2_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->base.obj, ins->ops[0].u.sym.name, false);
            uint64_t pos = cur_pos(ctx);
            /* bl #-4: 0xF7FF 0xFFFE (standard ELF32 SHT_REL implicit addend) */
            emit32_t2(ctx, 0xF7FFu, 0xFFFEu);
            pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, pos, sym, R_ARM_THM_CALL, 0);
            return true;
        }

        case MI_T2_CALL_IND: {
            uint32_t fnr = gnum(ins->ops[0].u.preg);
            if (fnr == 14u) {
                enc_mov_rr(ctx, 12u, 14u);
                emit16(ctx, (uint16_t)(0x4780u | (12u << 3u)));
            } else {
                emit16(ctx, (uint16_t)(0x4780u | (fnr << 3u)));
            }
            return true;
        }

        case MI_T2_SWITCH_TBL: {
            uint32_t idx  = gnum(ins->ops[0].u.preg);
            uint32_t tmp  = pick_tmp_num(idx, idx);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);

            enc_cmp_imm32(ctx, idx, jt->num_entries);
            enc_bcc_block(ctx, NULL, MCOND_CS, def_b);

            uint32_t max_fwd_tgt = ctx->cur_blk;
            uint32_t *bwd_tgts   = NULL;
            uint32_t nbwd        = 0u;
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                uint32_t tb = redir_blk(ctx, jt->targets[k]);
                if (tb > ctx->cur_blk) {
                    if (tb > max_fwd_tgt) max_fwd_tgt = tb;
                } else {
                    bool seen = false;
                    for (uint32_t q = 0u; q < nbwd; ++q) {
                        if (bwd_tgts[q] == tb) { seen = true; break; }
                    }
                    if (!seen) {
                        if (!bwd_tgts) {
                            bwd_tgts = (uint32_t *)malloc((size_t)jt->num_entries * sizeof(uint32_t));
                            if (!bwd_tgts) abort();
                        }
                        bwd_tgts[nbwd++] = tb;
                    }
                }
            }

            uint64_t max_bytes = 0u;
            for (uint32_t bi = ctx->cur_blk + 1u; bi < max_fwd_tgt && bi < mf->blocks.len; ++bi) {
                if (ctx->blk_skip && ctx->blk_skip[bi]) continue;
                const MBlock *mb = &mf->blocks.data[bi];
                for (uint32_t ii = 0u; ii < mb->insts.len; ++ii) {
                    max_bytes += t2_inst_max_bytes(mf, &mb->insts.data[ii]);
                }
            }
            uint64_t tramp_bytes = (uint64_t)nbwd * 4u;

            if (max_bytes + (uint64_t)jt->num_entries + 2u + tramp_bytes <= 480u) {
                /* Compact TBB [pc, idx] (1 byte/entry) */
                emit32_t2(ctx, 0xE8DFu, (uint16_t)(0xF000u | idx));
                uint64_t jt_base = cur_pos(ctx);
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    uint64_t ep = cur_pos(ctx);
                    pir_obj_emit_u8(ctx->base.obj, ctx->cur_sec, 0u);
                    uint32_t tb = redir_blk(ctx, jt->targets[k]);
                    if (tb > ctx->cur_blk) {
                        add_fixup(ctx, T2_FIX_TBB_ENTRY, ctx->cur_sec, ep, tb, 0u, jt_base);
                    }
                }
                if ((cur_pos(ctx) & 1u) != 0u) {
                    pir_obj_emit_u8(ctx->base.obj, ctx->cur_sec, 0u);
                }
                if (nbwd > 0u) {
                    uint64_t *tr_pos = (uint64_t *)malloc((size_t)nbwd * sizeof(uint64_t));
                    if (!tr_pos) abort();
                    for (uint32_t ti = 0u; ti < nbwd; ++ti) {
                        tr_pos[ti] = cur_pos(ctx);
                        enc_b_block(ctx, NULL, bwd_tgts[ti]);
                    }
                    for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                        uint32_t tb = redir_blk(ctx, jt->targets[k]);
                        if (tb <= ctx->cur_blk) {
                            uint32_t ti = 0u;
                            while (ti < nbwd && bwd_tgts[ti] != tb) ti++;
                            ctx->base.obj->secs[ctx->cur_sec].data[jt_base + k] =
                                (uint8_t)((tr_pos[ti] - jt_base) >> 1u);
                        }
                    }
                    free(tr_pos);
                }
                free(bwd_tgts);
                return true;
            }

            if (max_bytes + (uint64_t)jt->num_entries * 2u + tramp_bytes <= 120000u) {
                /* Compact TBH [pc, idx, lsl #1] (2 bytes/entry) */
                emit32_t2(ctx, 0xE8DFu, (uint16_t)(0xF010u | idx));
                uint64_t jt_base = cur_pos(ctx);
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    uint64_t ep = cur_pos(ctx);
                    emit16(ctx, 0u);
                    uint32_t tb = redir_blk(ctx, jt->targets[k]);
                    if (tb > ctx->cur_blk) {
                        add_fixup(ctx, T2_FIX_TBH_ENTRY, ctx->cur_sec, ep, tb, 0u, jt_base);
                    }
                }
                if (nbwd > 0u) {
                    uint64_t *tr_pos = (uint64_t *)malloc((size_t)nbwd * sizeof(uint64_t));
                    if (!tr_pos) abort();
                    for (uint32_t ti = 0u; ti < nbwd; ++ti) {
                        tr_pos[ti] = cur_pos(ctx);
                        enc_b_block(ctx, NULL, bwd_tgts[ti]);
                    }
                    for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                        uint32_t tb = redir_blk(ctx, jt->targets[k]);
                        if (tb <= ctx->cur_blk) {
                            uint32_t ti = 0u;
                            while (ti < nbwd && bwd_tgts[ti] != tb) ti++;
                            pir_obj_patch_u16_le(ctx->base.obj, ctx->cur_sec, jt_base + (uint64_t)k * 2u,
                                                 (uint16_t)((tr_pos[ti] - jt_base) >> 1u));
                        }
                    }
                    free(tr_pos);
                }
                free(bwd_tgts);
                return true;
            }
            free(bwd_tgts);

            /* Large function fallback: adr.w tmp, jt; ldr.w pc, [tmp, idx, lsl #2]; .p2align 2; .word target+1 */
            uint64_t adr_pos  = cur_pos(ctx);
            bool     need_pad = (((adr_pos + 8u) & 3u) != 0u);
            uint64_t jt_pos   = adr_pos + (need_pad ? 10u : 8u);
            uint64_t pc_base  = (adr_pos + 4u) & ~UINT64_C(3);
            uint32_t adr_imm  = (uint32_t)(jt_pos - pc_base);
            enc_addw_subw(ctx, false, tmp, 15u, adr_imm);                          /* adr.w tmp, jt */
            emit32_t2(ctx, (uint16_t)(0xF850u | tmp), (uint16_t)(0xF020u | idx));  /* ldr.w pc, [tmp, idx, lsl #2] */
            if (need_pad) emit16(ctx, 0xBF00u);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                uint64_t ep = cur_pos(ctx);
                pir_obj_emit_u32_le(ctx->base.obj, ctx->cur_sec, 0u);
                add_fixup(ctx, T2_FIX_JT_ABS32, ctx->cur_sec, ep,
                          redir_blk(ctx, jt->targets[k]), 0u, 0u);
            }
            return true;
        }

        case MI_T2_RET:
            emit16(ctx, 0x4770u); /* bx lr */
            return true;

        case MI_T2_TRAP: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->base.obj, "__pir_t2_trap", false);
            uint64_t pos = cur_pos(ctx);
            emit32_t2(ctx, 0xF7FFu, 0xFFFEu);
            pir_obj_add_elf_reloc(ctx->base.obj, ctx->cur_sec, pos, sym, R_ARM_THM_CALL, 0);
            return true;
        }

        default:
            return false;
    }
}

/* =========================================================================
 * CodeEmitter Vtable Implementation
 * ========================================================================= */

static bool t2_enc_try_pred_alu_select(T2EncCtx *ctx, const MInst *alu, const MInst *sel,
                                       uint64_t live_after_sel) {
    if (sel->op != MI_T2_CMP_SELECT || sel->op_count < 5u) return false;
    if (sel->ops[3].kind != MOP_PREG || sel->ops[4].kind != MOP_PREG) return false;
    MPReg dr  = sel->ops[0].u.preg;
    MPReg lhs = sel->ops[1].u.preg;
    MPReg tr  = sel->ops[3].u.preg;
    MPReg fr  = sel->ops[4].u.preg;
    bool is_tst = (sel->aux_id2 == 1u);
    if (dr >= 16u || dr == T2_SP || dr == T2_PC) return false;

    if (alu->op_count < 3u || alu->ops[0].kind != MOP_PREG || alu->ops[1].kind != MOP_PREG) {
        return false;
    }
    MPReg tmp = alu->ops[0].u.preg;
    if (tmp >= 16u || tmp == T2_SP || tmp == T2_PC || tmp == dr || tmp == lhs) return false;
    if (sel->ops[2].kind == MOP_PREG) {
        if (tmp == sel->ops[2].u.preg) return false;
    } else if (sel->ops[2].kind == MOP_IMM) {
        uint32_t cv  = (uint32_t)sel->ops[2].u.imm;
        uint32_t neg = (uint32_t)(-(int64_t)(int32_t)cv);
        if (is_tst) {
            if (!t2_is_mod_imm(cv)) return false;
        } else if (!t2_is_mod_imm(cv) && !t2_is_mod_imm(neg)) {
            return false;
        }
    } else {
        return false;
    }
    if ((live_after_sel & (UINT64_C(1) << tmp)) != 0u) return false;

    MCond cc = (MCond)sel->aux_id;
    MCond eff_cc;
    if (dr == fr && tr == tmp) {
        eff_cc = cc;
    } else if (dr == tr && fr == tmp) {
        eff_cc = pir_asm_invert_cond(cc);
    } else {
        return false;
    }

    MPReg s1 = alu->ops[1].u.preg;
    if (s1 >= 16u || s1 == T2_SP || s1 == T2_PC) return false;

    uint32_t d_n = gnum(dr), s1_n = gnum(s1), lhs_n = gnum(lhs);
    uint32_t kind = 0u; /* 1=dp_reg, 2=dp_mod_imm, 3=shift_imm */
    uint32_t op4 = 0u, rm_n = 0u, imm12 = 0u, sh_type = 0u, sh_amt = 0u;
    bool preload_r12 = false;
    uint32_t preload_val = 0u;

    switch ((unsigned)alu->op) {
        case MI_T2_ADD: case MI_T2_SUB:
        case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR: {
            if (alu->aux_id != 0u || alu->aux_lane2 != 0u || alu->ops[2].kind != MOP_PREG) return false;
            MPReg s2 = alu->ops[2].u.preg;
            if (s2 >= 16u || s2 == T2_SP || s2 == T2_PC) return false;
            kind = 1u;
            op4  = (alu->op == MI_T2_ADD) ? 0x8u : (alu->op == MI_T2_SUB) ? 0xDu
                 : (alu->op == MI_T2_AND) ? 0x0u : (alu->op == MI_T2_OR)  ? 0x2u : 0x4u;
            rm_n = gnum(s2);
            break;
        }
        case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI: {
            if (alu->ops[2].kind != MOP_IMM) return false;
            uint32_t imm = (uint32_t)alu->ops[2].u.imm;
            op4 = (alu->op == MI_T2_ANDI) ? 0x0u : (alu->op == MI_T2_ORI) ? 0x2u : 0x4u;
            if (t2_encode_mod_imm(imm, &imm12)) {
                kind = 2u;
            } else {
                uint32_t cmp_imm = (sel->ops[2].kind == MOP_IMM) ? (uint32_t)sel->ops[2].u.imm : 0u;
                bool cmp_uses_r12 = (sel->ops[2].kind == MOP_IMM) &&
                                    !t2_is_mod_imm(cmp_imm) &&
                                    (is_tst || !t2_is_mod_imm((uint32_t)(-(int64_t)(int32_t)cmp_imm)));
                if (cmp_uses_r12 || dr == T2_R12 || lhs == T2_R12 || s1 == T2_R12 ||
                    (sel->ops[2].kind == MOP_PREG && sel->ops[2].u.preg == T2_R12) ||
                    (live_after_sel & (UINT64_C(1) << 12u)) != 0u) {
                    return false;
                }
                preload_r12 = true;
                preload_val = imm;
                kind = 1u;
                rm_n = 12u;
            }
            break;
        }
        case MI_T2_ADDI: {
            if (alu->aux_id != 0u || alu->ops[2].kind != MOP_IMM) return false;
            int32_t s32 = (int32_t)alu->ops[2].u.imm;
            if (s32 == 0 || s32 == INT32_MIN) return false;
            uint32_t mag = (s32 < 0) ? (uint32_t)(-(int64_t)s32) : (uint32_t)s32;
            if (!t2_encode_mod_imm(mag, &imm12)) return false;
            kind = 2u;
            op4  = (s32 > 0) ? 0x8u : 0xDu;
            break;
        }
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI: {
            if (alu->aux_id != 0u || alu->ops[2].kind != MOP_IMM) return false;
            uint32_t sh = (uint32_t)alu->ops[2].u.imm & 31u;
            if (sh == 0u) return false;
            kind    = 3u;
            sh_type = (alu->op == MI_T2_SHLI) ? 0u : (alu->op == MI_T2_LSRI) ? 1u : 2u;
            sh_amt  = sh;
            break;
        }
        default:
            return false;
    }

    if (preload_r12) {
        enc_li32_cached(ctx, 12u, preload_val);
    } else if (d_n == 12u) {
        t2_inv_r12(ctx);
    }

    if (is_tst) {
        if (sel->ops[2].kind == MOP_IMM) {
            enc_tst_imm32(ctx, lhs_n, (uint32_t)sel->ops[2].u.imm);
        } else {
            uint32_t rhs_n = gnum(sel->ops[2].u.preg);
            if (is_lo(lhs_n) && is_lo(rhs_n)) {
                emit16(ctx, (uint16_t)(0x4200u | (rhs_n << 3u) | lhs_n));
            } else {
                enc_dp_shifted(ctx, 0x0u, 1u, lhs_n, 15u, rhs_n, 0u, 0u);
            }
        }
    } else if (sel->ops[2].kind == MOP_IMM) {
        enc_cmp_imm32(ctx, lhs_n, (uint32_t)sel->ops[2].u.imm);
        if (!t2_common_preserves_r12(sel)) t2_inv_r12(ctx);
    } else {
        enc_cmp_rr(ctx, lhs_n, gnum(sel->ops[2].u.preg));
    }

    enc_it(ctx, eff_cc);
    if (kind == 1u) {
        enc_dp_shifted(ctx, op4, 0u, s1_n, d_n, rm_n, 0u, 0u);
    } else if (kind == 2u) {
        enc_dp_mod_imm(ctx, op4, 0u, s1_n, d_n, imm12);
    } else {
        enc_dp_shifted(ctx, 0x2u, 0u, 15u, d_n, s1_n, sh_type, sh_amt); /* lsl/lsr/asr.w */
    }
    return true;
}

static bool t2_enc_try_phi_backedge(T2EncCtx *ctx, const MFunc *mf,
                                    const MBlock *blk, uint32_t b, uint32_t next_live,
                                    const uint64_t *live_in, uint32_t j, uint32_t nxt,
                                    uint8_t *skip,
                                    bool is_elided_cmp, MCond elided_cc, uint32_t elided_t_raw) {
    uint32_t ninst = blk->insts.len;
    const MInst *ins = &blk->insts.data[j];
    uint32_t cond_tgt = 0u;
    uint64_t clob_mask = 0u;
    if (is_elided_cmp) {
        cond_tgt = redir_blk(ctx, elided_t_raw);
    } else {
        uint8_t tgt_idx = 0u;
        if (ins->op == MI_T2_FBC || !arm_is_cond_br(ins->op, &tgt_idx) ||
            ins->op_count <= tgt_idx || ins->ops[tgt_idx].kind != MOP_BLOCK) {
            return false;
        }
        cond_tgt  = redir_blk(ctx, ins->ops[tgt_idx].u.block_id);
        clob_mask = t2_common_cond_cmp_clobber_mask(ins);
    }
    if (cond_tgt <= b || cond_tgt >= mf->blocks.len) return false;

    const MBlock *copy_blk = blk;
    uint32_t copy_start = nxt;
    uint32_t copy_end_n = ninst;
    uint32_t edge_blk   = UINT32_MAX;
    uint32_t exit_blk   = cond_tgt;
    bool consume_nxt_br = false;
    bool invert_loop_cc = true;

    if (nxt == ninst) {
        if (next_live < mf->blocks.len && next_live > b && next_live != cond_tgt &&
            (!ctx->blk_skip || !ctx->blk_skip[next_live]) &&
            mf->blocks.data[next_live].preds.len == 1u &&
            mf->blocks.data[next_live].preds.data[0] == b) {
            edge_blk = next_live;
        } else if (next_live < mf->blocks.len && next_live != cond_tgt &&
                   (!ctx->blk_skip || !ctx->blk_skip[cond_tgt]) &&
                   mf->blocks.data[cond_tgt].preds.len == 1u &&
                   mf->blocks.data[cond_tgt].preds.data[0] == b) {
            edge_blk       = cond_tgt;
            exit_blk       = next_live;
            invert_loop_cc = false;
        } else {
            return false;
        }
    } else if (blk->insts.data[nxt].op == MI_T2_B &&
               blk->insts.data[nxt].op_count >= 1u &&
               blk->insts.data[nxt].ops[0].kind == MOP_BLOCK) {
        uint32_t after_nxt = nxt + 1u;
        while (after_nxt < ninst && skip[after_nxt]) after_nxt++;
        if (after_nxt == ninst) {
            uint32_t cand = redir_blk(ctx, blk->insts.data[nxt].ops[0].u.block_id);
            if (cand < mf->blocks.len && cand > b && cand != cond_tgt &&
                (!ctx->blk_skip || !ctx->blk_skip[cand]) &&
                mf->blocks.data[cand].preds.len == 1u &&
                mf->blocks.data[cand].preds.data[0] == b) {
                edge_blk = cand;
                consume_nxt_br = true;
            } else if (cand < mf->blocks.len && cand != cond_tgt &&
                       (!ctx->blk_skip || !ctx->blk_skip[cond_tgt]) &&
                       mf->blocks.data[cond_tgt].preds.len == 1u &&
                       mf->blocks.data[cond_tgt].preds.data[0] == b) {
                edge_blk       = cond_tgt;
                exit_blk       = cand;
                consume_nxt_br = true;
                invert_loop_cc = false;
            }
        }
    }

    if (edge_blk != UINT32_MAX) {
        copy_blk   = &mf->blocks.data[edge_blk];
        copy_start = 0u;
        copy_end_n = copy_blk->insts.len;
    }

    uint32_t ncopy = 0u;
    uint64_t dst_mask = 0u, use_mask = 0u;
    uint32_t p = copy_start;
    while (p < copy_end_n) {
        if ((edge_blk == UINT32_MAX && skip[p]) || copy_blk->insts.data[p].op == MI_NOP) {
            p++;
            continue;
        }
        const MInst *ci = &copy_blk->insts.data[p];
        bool is_gp_cp = (ci->op == MI_T2_MOV && ci->op_count == 2u &&
                         ci->ops[0].kind == MOP_PREG && ci->ops[1].kind == MOP_PREG &&
                         ci->ops[0].u.preg < 16u && ci->ops[0].u.preg != T2_SP &&
                         ci->ops[0].u.preg != T2_PC);
        bool is_fp_cp = (ci->op == MI_T2_VMOV_F && ci->op_count == 2u &&
                         ci->ops[0].kind == MOP_PREG && ci->ops[1].kind == MOP_PREG);
        if (!is_gp_cp && !is_fp_cp) break;
        MPReg d = ci->ops[0].u.preg, s = ci->ops[1].u.preg;
        if (d != s) {
            if (ncopy >= 4u) return false;
            bool wfp = (is_fp_cp && ci->width == 8u);
            dst_mask |= arm_preg_bit(d, wfp);
            use_mask |= arm_preg_bit(s, wfp);
            ncopy++;
        }
        p++;
    }
    if (ncopy == 0u || p >= copy_end_n) return false;
    const MInst *tail_b = &copy_blk->insts.data[p];
    if (tail_b->op != MI_T2_B || tail_b->op_count < 1u || tail_b->ops[0].kind != MOP_BLOCK) {
        return false;
    }
    uint32_t after_b = p + 1u;
    while (after_b < copy_end_n &&
           (edge_blk == UINT32_MAX ? skip[after_b] != 0u : copy_blk->insts.data[after_b].op == MI_NOP)) {
        after_b++;
    }
    if (after_b != copy_end_n) return false;

    uint32_t loop_blk = redir_blk(ctx, tail_b->ops[0].u.block_id);
    if (loop_blk > b) return false;
    if ((dst_mask & live_in[exit_blk]) != 0u) return false;
    if ((clob_mask & use_mask) != 0u) return false;

    MCond cc = elided_cc;
    if (!is_elided_cmp) {
        if (!enc_cond_cmp(ctx, ins, &cc)) return false;
    }
    for (uint32_t q = copy_start; q < p; ++q) {
        if (edge_blk == UINT32_MAX && skip[q]) continue;
        if (copy_blk->insts.data[q].op == MI_NOP) continue;
        (void)encode_inst(ctx, mf, &copy_blk->insts.data[q]);
        if (edge_blk == UINT32_MAX) skip[q] = 1u;
    }
    MCond loop_cc = invert_loop_cc ? pir_asm_invert_cond(cc) : cc;
    enc_bcc_block(ctx, mf, loop_cc, loop_blk);
    t2_inv_r12(ctx);

    uint32_t fall_blk = next_live;
    if (edge_blk != UINT32_MAX) {
        if (ctx->blk_skip) ctx->blk_skip[edge_blk] = true;
        if (consume_nxt_br) skip[nxt] = 1u;
        if (edge_blk == next_live) {
            fall_blk = next_live + 1u;
            while (fall_blk < mf->blocks.len && ctx->blk_skip && ctx->blk_skip[fall_blk]) {
                fall_blk++;
            }
        }
    } else {
        skip[p] = 1u;
    }
    if (exit_blk != fall_blk) {
        ctx->cur_post_max_bytes = 0u;
        enc_b_block(ctx, mf, exit_blk);
    }
    return true;
}

/* Re-encode an ALU instruction using a 32-bit Thumb-2 non-flag-setting (`S=0`)
 * form so preceding `subs`/`adds` flags survive across it (Peephole C).
 * Caller guarantees `t2_common_can_force_nosetflags_alu(ins, dst)` is true. */
static void encode_inst_nosetflags(T2EncCtx *ctx, const MInst *ins) {
    uint32_t d = gnum(ins->ops[0].u.preg);
    uint32_t a = gnum(ins->ops[1].u.preg);
    switch ((unsigned)ins->op) {
        case MI_T2_ADD:
            enc_dp_shifted(ctx, 0x8u, 0u, a, d, gnum(ins->ops[2].u.preg), 0u, 0u); /* add.w */
            break;
        case MI_T2_SUB:
            enc_dp_shifted(ctx, 0xDu, 0u, a, d, gnum(ins->ops[2].u.preg), 0u, 0u); /* sub.w */
            break;
        case MI_T2_AND:
            enc_dp_shifted(ctx, (ins->aux_lane2 == 1u) ? 0x1u : 0x0u, 0u,
                           a, d, gnum(ins->ops[2].u.preg), 0u, 0u); /* bic.w / and.w */
            break;
        case MI_T2_OR:
            enc_dp_shifted(ctx, 0x2u, 0u, a, d, gnum(ins->ops[2].u.preg), 0u, 0u); /* orr.w */
            break;
        case MI_T2_XOR:
            enc_dp_shifted(ctx, 0x4u, 0u, a, d, gnum(ins->ops[2].u.preg), 0u, 0u); /* eor.w */
            break;
        case MI_T2_ADDI: {
            int32_t s32 = (int32_t)ins->ops[2].u.imm;
            uint32_t imm12 = 0u;
            if (s32 == 0) {
                if (d != a) enc_mov_rr(ctx, d, a);
            } else if (s32 > 0 && s32 <= 4095) {
                enc_addw_subw(ctx, false, d, a, (uint32_t)s32);
            } else if (s32 < 0 && s32 >= -4095) {
                enc_addw_subw(ctx, true, d, a, (uint32_t)(-s32));
            } else if (s32 > 0) {
                (void)t2_encode_mod_imm((uint32_t)s32, &imm12);
                enc_dp_mod_imm(ctx, 0x8u, 0u, a, d, imm12); /* add.w */
            } else {
                uint32_t mag = (uint32_t)(-(int64_t)s32);
                (void)t2_encode_mod_imm(mag, &imm12);
                enc_dp_mod_imm(ctx, 0xDu, 0u, a, d, imm12); /* sub.w */
            }
            break;
        }
        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (ins->op == MI_T2_XORI && imm == 0xFFFFFFFFu) {
                enc_dp_shifted(ctx, 0x3u, 0u, 15u, d, a, 0u, 0u); /* mvn.w */
            } else {
                (void)encode_inst(ctx, NULL, ins);
            }
            break;
        }
        case MI_T2_SHLI:
        case MI_T2_LSRI:
        case MI_T2_ASRI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            bool is_ror = (ins->op == MI_T2_LSRI && ins->aux_id == 1u);
            if (sh == 0u) {
                if (d != a) enc_mov_rr(ctx, d, a);
            } else if (is_ror) {
                enc_dp_shifted(ctx, 0x2u, 0u, 15u, d, a, 3u, sh); /* ror.w */
            } else {
                uint32_t st = (ins->op == MI_T2_SHLI) ? 0u
                            : (ins->op == MI_T2_LSRI) ? 1u : 2u;
                enc_dp_shifted(ctx, 0x2u, 0u, 15u, d, a, st, sh); /* lsl/lsr/asr.w */
            }
            break;
        }
        default:
            abort();
    }
    if (d == 12u) t2_inv_r12(ctx);
}

/* Encode a single Thumb-2 instruction inside an IT block (guaranteed 1-to-1
 * with t2_common_it_inst_slots(), never sets APSR flags, never uses r12 cache). */
static void encode_inst_in_it(T2EncCtx *ctx, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;
        case MI_T2_MOV: {
            uint32_t d = gnum(ins->ops[0].u.preg), s = gnum(ins->ops[1].u.preg);
            if (d != s) enc_mov_rr(ctx, d, s);
            return;
        }
        case MI_T2_LI: {
            uint32_t d = gnum(ins->ops[0].u.preg);
            uint32_t val = (uint32_t)ins->ops[1].u.imm;
            uint32_t imm12 = 0u;
            if (val <= 255u && is_lo(d)) {
                emit16(ctx, (uint16_t)(0x2000u | (d << 8u) | val));
            } else if (t2_encode_mod_imm(val, &imm12)) {
                enc_dp_mod_imm(ctx, 0x2u, 0u, 15u, d, imm12);
            } else if (t2_encode_mod_imm(~val, &imm12)) {
                enc_dp_mod_imm(ctx, 0x3u, 0u, 15u, d, imm12);
            } else {
                enc_movw(ctx, d, (uint16_t)(val & 0xFFFFu));
            }
            return;
        }
        case MI_T2_LD:
            enc_ld_imm(ctx, gnum(ins->ops[0].u.preg), gnum(ins->ops[1].u.preg),
                       (int32_t)ins->ops[2].u.imm, ins->width, ins->is_signed);
            return;
        case MI_T2_ST:
            enc_st_imm(ctx, gnum(ins->ops[0].u.preg), gnum(ins->ops[1].u.preg),
                       (int32_t)ins->ops[2].u.imm, ins->width);
            return;
        case MI_T2_LD_IDX: {
            uint32_t dst = gnum(ins->ops[0].u.preg), base = gnum(ins->ops[1].u.preg);
            uint32_t idx = gnum(ins->ops[2].u.preg), sh = (uint32_t)ins->ops[3].u.imm & 3u;
            if (sh == 0u && is_lo(dst) && is_lo(base) && is_lo(idx)) {
                uint16_t op = (ins->width == 1u) ? (ins->is_signed ? 0x5600u : 0x5C00u)
                            : (ins->width == 2u) ? (ins->is_signed ? 0x5E00u : 0x5A00u)
                                                 : 0x5800u;
                emit16(ctx, (uint16_t)(op | (idx << 6u) | (base << 3u) | dst));
            } else {
                uint16_t op = (ins->width == 1u) ? (ins->is_signed ? 0xF910u : 0xF810u)
                            : (ins->width == 2u) ? (ins->is_signed ? 0xF930u : 0xF830u)
                                                 : 0xF850u;
                emit32_t2(ctx, (uint16_t)(op | base),
                               (uint16_t)((dst << 12u) | (sh << 4u) | idx));
            }
            return;
        }
        case MI_T2_ST_IDX: {
            uint32_t src = gnum(ins->ops[0].u.preg), base = gnum(ins->ops[1].u.preg);
            uint32_t idx = gnum(ins->ops[2].u.preg), sh = (uint32_t)ins->ops[3].u.imm & 3u;
            if (sh == 0u && is_lo(src) && is_lo(base) && is_lo(idx)) {
                uint16_t op = (ins->width == 1u) ? 0x5400u
                            : (ins->width == 2u) ? 0x5200u : 0x5000u;
                emit16(ctx, (uint16_t)(op | (idx << 6u) | (base << 3u) | src));
            } else {
                uint16_t op = (ins->width == 1u) ? 0xF800u
                            : (ins->width == 2u) ? 0xF820u : 0xF840u;
                emit32_t2(ctx, (uint16_t)(op | base),
                               (uint16_t)((src << 12u) | (sh << 4u) | idx));
            }
            return;
        }
        case MI_T2_ADD: {
            uint32_t d = gnum(ins->ops[0].u.preg), a = gnum(ins->ops[1].u.preg), b = gnum(ins->ops[2].u.preg);
            if (ins->aux_id >= 1u && ins->aux_id <= 4u && ins->aux_width > 0u) {
                enc_dp_shifted(ctx, 0x8u, 0u, a, d, b, ins->aux_id - 1u, ins->aux_width);
            } else if (is_lo(d) && is_lo(a) && is_lo(b)) {
                emit16(ctx, (uint16_t)(0x1800u | (b << 6u) | (a << 3u) | d));
            } else if (d == a) {
                emit16(ctx, (uint16_t)(0x4400u | (((d >> 3u) & 1u) << 7u) | (b << 3u) | (d & 7u)));
            } else if (d == b) {
                emit16(ctx, (uint16_t)(0x4400u | (((d >> 3u) & 1u) << 7u) | (a << 3u) | (d & 7u)));
            } else {
                enc_dp_shifted(ctx, 0x8u, 0u, a, d, b, 0u, 0u);
            }
            return;
        }
        case MI_T2_SUB: {
            uint32_t d = gnum(ins->ops[0].u.preg), a = gnum(ins->ops[1].u.preg), b = gnum(ins->ops[2].u.preg);
            if (ins->aux_id == 7u && ins->aux_width > 0u) {
                enc_dp_shifted(ctx, 0xEu, 0u, a, d, b, 0u, ins->aux_width);
            } else if (ins->aux_id >= 1u && ins->aux_id <= 4u && ins->aux_width > 0u) {
                enc_dp_shifted(ctx, 0xDu, 0u, a, d, b, ins->aux_id - 1u, ins->aux_width);
            } else if (is_lo(d) && is_lo(a) && is_lo(b)) {
                emit16(ctx, (uint16_t)(0x1A00u | (b << 6u) | (a << 3u) | d));
            } else {
                enc_dp_shifted(ctx, 0xDu, 0u, a, d, b, 0u, 0u);
            }
            return;
        }
        case MI_T2_ADDI: {
            uint32_t d = gnum(ins->ops[0].u.preg), s = gnum(ins->ops[1].u.preg);
            uint32_t imm12 = 0u;
            if (ins->aux_id == 1u) {
                (void)t2_encode_mod_imm((uint32_t)ins->ops[2].u.imm, &imm12);
                enc_dp_mod_imm(ctx, 0xEu, 0u, s, d, imm12);
                return;
            }
            int32_t s32 = (int32_t)ins->ops[2].u.imm;
            if (s32 == 0) {
                if (d != s) enc_mov_rr(ctx, d, s);
                return;
            }
            if (is_lo(d) && is_lo(s)) {
                if (s32 > 0 && s32 <= 7) {
                    emit16(ctx, (uint16_t)(0x1C00u | ((uint32_t)s32 << 6u) | (s << 3u) | d));
                    return;
                }
                if (s32 < 0 && s32 >= -7) {
                    emit16(ctx, (uint16_t)(0x1E00u | ((uint32_t)(-s32) << 6u) | (s << 3u) | d));
                    return;
                }
                if (d == s && s32 > 0 && s32 <= 255) {
                    emit16(ctx, (uint16_t)(0x3000u | (d << 8u) | (uint32_t)s32));
                    return;
                }
                if (d == s && s32 < 0 && s32 >= -255) {
                    emit16(ctx, (uint16_t)(0x3800u | (d << 8u) | (uint32_t)(-s32)));
                    return;
                }
            }
            if (s32 > 0 && s32 <= 4095) {
                enc_addw_subw(ctx, false, d, s, (uint32_t)s32);
            } else if (s32 < 0 && s32 >= -4095) {
                enc_addw_subw(ctx, true, d, s, (uint32_t)(-s32));
            } else if (s32 > 0) {
                (void)t2_encode_mod_imm((uint32_t)s32, &imm12);
                enc_dp_mod_imm(ctx, 0x8u, 0u, s, d, imm12);
            } else {
                uint32_t mag = (uint32_t)(-(int64_t)s32);
                (void)t2_encode_mod_imm(mag, &imm12);
                enc_dp_mod_imm(ctx, 0xDu, 0u, s, d, imm12);
            }
            return;
        }
        case MI_T2_NEG:
        case MI_T2_AND:
        case MI_T2_OR:
        case MI_T2_XOR:
        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI:
        case MI_T2_SHL:
        case MI_T2_LSR:
        case MI_T2_ASR:
        case MI_T2_SHLI:
        case MI_T2_LSRI:
        case MI_T2_ASRI:
        case MI_T2_EXT:
        case MI_T2_MUL:
        case MI_T2_MLA:
        case MI_T2_MLS:
        case MI_T2_BITOP:
        case MI_T2_VMOV_F:
        case MI_T2_VLD:
        case MI_T2_VST:
        case MI_T2_FADD:
        case MI_T2_FSUB:
        case MI_T2_FMUL:
        case MI_T2_FMADD:
        case MI_T2_FNEG:
        case MI_T2_FABS:
            /* Every allowed case for these ops in t2_common_it_inst_slots() takes
             * the single-instruction, non-flag-setting, non-cached fast path in encode_inst. */
            (void)encode_inst(ctx, NULL, ins);
            return;
        default:
            abort();
    }
}

static bool t2_enc_try_it_cfg(T2EncCtx *ctx, const MFunc *mf, const uint32_t *pred_cnt,
                              uint32_t b, uint32_t next_live,
                              uint32_t j, uint32_t nxt, uint8_t *skip,
                              bool is_elided_cmp, MCond elided_cc, uint32_t elided_t_raw) {
    T2ItCfgPlan plan;
    if (!t2_common_match_it_cfg(mf, ctx->blk_redir, ctx->blk_skip, pred_cnt,
                                b, next_live, j, nxt, skip,
                                is_elided_cmp, elided_cc, elided_t_raw, &plan)) {
        return false;
    }

    const MInst *ins = &mf->blocks.data[b].insts.data[j];
    if (!is_elided_cmp) {
        MCond dummy_cc = MCOND_EQ;
        if (!enc_cond_cmp(ctx, ins, &dummy_cc)) return false;
    }

    emit16(ctx, t2_common_encode_it_hw(arm_cond(plan.first_cond), plan.total_slots,
                                       plan.slot_is_then));

    const MBlock *ab1 = &mf->blocks.data[plan.arm1_blk];
    for (uint32_t k = 0u; k < ab1->insts.len; ++k) {
        const MInst *ai = &ab1->insts.data[k];
        if (ai->op == MI_NOP) continue;
        if (ai->op == MI_T2_B) break;
        encode_inst_in_it(ctx, ai);
    }
    ctx->blk_skip[plan.arm1_blk] = true;

    if (plan.is_diamond) {
        const MBlock *ab2 = &mf->blocks.data[plan.arm2_blk];
        for (uint32_t k = 0u; k < ab2->insts.len; ++k) {
            const MInst *ai = &ab2->insts.data[k];
            if (ai->op == MI_NOP) continue;
            if (ai->op == MI_T2_B) break;
            encode_inst_in_it(ctx, ai);
        }
        ctx->blk_skip[plan.arm2_blk] = true;
    }
    if (plan.consume_nxt_br) skip[nxt] = 1u;
    t2_inv_r12(ctx);
    return true;
}

static bool t2_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    T2EncCtx *ctx = (T2EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    ctx->cur_sec    = pir_obj_begin_func_section(ctx->base.obj, fn, false, 1u);
    ctx->cur_fn_idx = mf->fn_index;
    ctx->fix_len    = 0u;

    uint32_t nb = mf->blocks.len;
    uint64_t est_bytes = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            est_bytes += t2_inst_max_bytes(mf, &blk->insts.data[j]);
        }
    }
    /* T3 conditional B<cc>.W reaches +/-1 MiB; relax to B<!cc>.W +4; B.W for giant functions. */
    ctx->need_branch_relax = (est_bytes > 900000u);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    if (!blk_skip && nb > 0u) {
        blk_skip = (bool *)calloc((size_t)nb, sizeof(bool));
        if (!blk_skip) abort();
    }
    ctx->blk_redir = blk_redir;
    ctx->blk_skip  = blk_skip;

    uint32_t *pred_cnt = t2_common_compute_pred_counts(mf, blk_redir, blk_skip);
    uint64_t *live_in = t2_common_compute_live_in(mf);
    uint32_t tail_ret_mask = 0u;
    bool elide_tail_frame = t2_common_can_elide_tail_frame(mf, &tail_ret_mask);
    bool can_tail_call = (mf->local_frame_size == 0u && mf->max_out_args_bytes == 0u &&
                          !mf->is_variadic && !mf->has_alloca_dyn);

    /* Align function entry to 4 bytes using clean Thumb NOP padding if needed. */
    if ((cur_pos(ctx) & 1u) != 0u) {
        pir_obj_emit_u8(ctx->base.obj, ctx->cur_sec, 0u);
    }
    if ((cur_pos(ctx) & 2u) != 0u) {
        emit16(ctx, 0xBF00u);
    }
    pir_obj_sec_align(ctx->base.obj, ctx->cur_sec, 4u);

    uint64_t fn_start = cur_pos(ctx);
    /* obj_elf.c automatically sets bit 0 on STT_FUNC st_value for PIR_ARCH_THUMB2. */
    uint32_t fn_sym   = pir_obj_define_sym(ctx->base.obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, pir_obj_bind_from_linkage(fn->linkage),
                                           PIR_SYM_FUNC);

    uint64_t *blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    if (!blk_off) abort();
    ctx->blk_off = blk_off;

    bool ok = true;
    for (uint32_t b = 0u; b < nb && ok; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        ctx->cur_blk            = b;
        ctx->cur_post_max_bytes = 0u;
        t2_inv_r12(ctx);
        blk_off[b]              = cur_pos(ctx);

        uint32_t next_live = UINT32_MAX;
        for (uint32_t nb_i = b + 1u; nb_i < nb; ++nb_i) {
            if (!blk_skip || !blk_skip[nb_i]) { next_live = nb_i; break; }
        }

        const MBlock *blk = &mf->blocks.data[b];
        uint32_t ninst = blk->insts.len;
        uint8_t skip_buf[256];
        uint8_t *skip = skip_buf;
        uint64_t live_after_buf[256];
        uint64_t *live_after = live_after_buf;
        if (ninst > 256u) {
            skip = (uint8_t *)calloc((size_t)ninst, sizeof(uint8_t));
            live_after = (uint64_t *)malloc((size_t)ninst * sizeof(uint64_t));
            if (!skip || !live_after) abort();
        } else if (ninst > 0u) {
            memset(skip_buf, 0, (size_t)ninst);
        }
        if (ninst > 0u) {
            uint64_t live = 0u;
            for (uint32_t s = 0u; s < blk->succs.len; ++s) {
                uint32_t sb = blk->succs.data[s];
                if (sb < nb) live |= live_in[sb];
            }
            for (uint32_t k = ninst; k-- > 0u; ) {
                live_after[k] = live;
                live = t2_common_live_step_inst(&blk->insts.data[k], live);
            }
        }

        uint32_t elide_br_idx     = UINT32_MAX;
        MCond    elide_br_cc      = MCOND_EQ;
        uint32_t elide_br_raw     = 0u;
        uint32_t force_wide_idx[2] = { UINT32_MAX, UINT32_MAX };
        uint32_t n_force_wide      = 0u;
        uint32_t fold_sh_idx       = UINT32_MAX;
        MPReg    fold_sh_reg       = 0u;
        MPReg    fold_sh_src       = 0u;
        uint32_t fold_sh_kind      = 0u;
        uint8_t  fold_sh_amt       = 0u;

        for (uint32_t j = 0u; j < ninst && ok; ++j) {
            if (skip[j]) continue;
            const MInst *ins = &blk->insts.data[j];

            if (elide_tail_frame && b == 0u && j == 0u && ins->op == MI_T2_PUSH) {
                continue;
            }

            uint32_t nxt = j + 1u;
            while (nxt < ninst && skip[nxt]) nxt++;

            /* Complete deferred Peephole 0e shifted-ALU fold (e.g. `mov.w ip, r3, lsl #8;
             * bic.w sl, sl, #0xff00; orr.w sl, sl, ip` -> `bic.w ...; orr.w sl, sl, r3, lsl #8`). */
            if (j == fold_sh_idx) {
                fold_sh_idx = UINT32_MAX;
                MInst alu2 = *ins;
                if (alu2.ops[1].u.preg == fold_sh_reg) {
                    MOperand tmp_op = alu2.ops[2];
                    alu2.ops[1] = tmp_op;
                }
                alu2.ops[2]    = mop_preg_use(fold_sh_src);
                alu2.aux_id    = fold_sh_kind;
                alu2.aux_width = fold_sh_amt;
                ok = encode_inst(ctx, mf, &alu2);
                if (alu2.ops[0].u.preg == T2_R12) t2_inv_r12(ctx);
                continue;
            }

            /* Peephole 0a: Dead pure GP def (LI / MOV / EXT whose dst is dead immediately after). */
            if (fold_sh_idx == UINT32_MAX &&
                (ins->op == MI_T2_LI || ins->op == MI_T2_MOV || ins->op == MI_T2_EXT) &&
                ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG) {
                MPReg dr = ins->ops[0].u.preg;
                if (dr < 16u && dr != T2_SP && dr != T2_PC &&
                    (live_after[j] & (UINT64_C(1) << dr)) == 0u) {
                    continue;
                }
            }

            /* Peephole 0b: Dead uxtb rd, rs before byte store strb rd, [...] when rd is dead after. */
            if (elide_br_idx == UINT32_MAX && fold_sh_idx == UINT32_MAX && ins->op == MI_T2_EXT &&
                ins->width == 1u && !ins->is_signed && nxt < ninst &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG) {
                MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
                const MInst *st = &blk->insts.data[nxt];
                if (d < 16u && s < 16u && s != T2_SP && s != T2_PC &&
                    (st->op == MI_T2_ST || st->op == MI_T2_ST_IDX) && st->width == 1u &&
                    st->ops[0].u.preg == d && st->ops[1].u.preg != d &&
                    (st->op == MI_T2_ST || st->ops[2].u.preg != d) &&
                    (live_after[nxt] & (UINT64_C(1) << d)) == 0u) {
                    MInst st2 = *st;
                    st2.ops[0].u.preg = s;
                    bool keep_r12 = t2_common_preserves_r12(&st2);
                    ok = encode_inst(ctx, mf, &st2);
                    if (!keep_r12) t2_inv_r12(ctx);
                    skip[nxt] = 1u;
                    continue;
                }
            }

            /* Peephole 0c: Fold LSLI idx, src, #1..3 into immediately following unshifted LD_IDX/ST_IDX. */
            if (elide_br_idx == UINT32_MAX && fold_sh_idx == UINT32_MAX &&
                ins->op == MI_T2_SHLI && ins->aux_id == 0u &&
                nxt < ninst && ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[2].kind == MOP_IMM) {
                MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
                uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
                const MInst *mem = &blk->insts.data[nxt];
                if (sh >= 1u && sh <= 3u && d < 16u && s < 16u &&
                    s != T2_SP && s != T2_PC &&
                    (mem->op == MI_T2_LD_IDX || mem->op == MI_T2_ST_IDX) &&
                    mem->op_count >= 4u && mem->ops[3].kind == MOP_IMM &&
                    mem->ops[3].u.imm == 0 && mem->ops[2].u.preg == d &&
                    mem->ops[1].u.preg != d &&
                    (mem->op == MI_T2_LD_IDX || mem->ops[0].u.preg != d) &&
                    ((live_after[nxt] & (UINT64_C(1) << d)) == 0u ||
                     (mem->op == MI_T2_LD_IDX && mem->ops[0].u.preg == d))) {
                    MInst mem2 = *mem;
                    mem2.ops[2].u.preg = s;
                    mem2.ops[3].u.imm  = (int64_t)sh;
                    ok = encode_inst(ctx, mf, &mem2);
                    if (mem2.op == MI_T2_LD_IDX && mem2.ops[0].u.preg == T2_R12) {
                        t2_inv_r12(ctx);
                    }
                    skip[nxt] = 1u;
                    continue;
                }
            }

            /* Peephole 0e: Fold dead-after-use SHLI/LSRI/ASRI/RORI into an ALU op within 1..2
             * instructions (e.g. `mov.w ip, r3, lsl #8; bic.w sl, sl, #0xff00; orr.w sl, sl, ip`
             * -> `bic.w sl, sl, #0xff00; orr.w sl, sl, r3, lsl #8`). */
            if (elide_br_idx == UINT32_MAX && fold_sh_idx == UINT32_MAX &&
                ((ins->op == MI_T2_SHLI && ins->aux_id == 0u) ||
                 (ins->op == MI_T2_LSRI && (ins->aux_id == 0u || ins->aux_id == 1u)) ||
                 (ins->op == MI_T2_ASRI && ins->aux_id == 0u)) &&
                nxt < ninst && ins->op_count >= 3u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[2].kind == MOP_IMM) {
                MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
                uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
                if (sh >= 1u && sh <= 31u && d < 16u && s < 16u &&
                    d != T2_SP && d != T2_PC && s != T2_SP && s != T2_PC) {
                    uint32_t sh_kind = (ins->op == MI_T2_SHLI) ? 1u
                                     : (ins->op == MI_T2_ASRI) ? 3u
                                     : (ins->aux_id == 1u)     ? 4u : 2u;
                    uint32_t scan = nxt;
                    uint32_t skipped_mid = 0u;
                    while (scan < ninst) {
                        if (skip[scan]) { scan++; continue; }
                        const MInst *cand = &blk->insts.data[scan];
                        bool is_alu = (cand->op == MI_T2_ADD || cand->op == MI_T2_SUB ||
                                       cand->op == MI_T2_AND || cand->op == MI_T2_OR ||
                                       cand->op == MI_T2_XOR);
                        if (is_alu && cand->aux_id == 0u && cand->op_count == 3u &&
                            cand->ops[0].kind == MOP_PREG && cand->ops[1].kind == MOP_PREG &&
                            cand->ops[2].kind == MOP_PREG &&
                            cand->ops[0].u.preg < 16u && cand->ops[0].u.preg != T2_SP && cand->ops[0].u.preg != T2_PC &&
                            cand->ops[1].u.preg < 16u && cand->ops[1].u.preg != T2_SP && cand->ops[1].u.preg != T2_PC &&
                            cand->ops[2].u.preg < 16u && cand->ops[2].u.preg != T2_SP && cand->ops[2].u.preg != T2_PC &&
                            cand->ops[1].u.preg != cand->ops[2].u.preg &&
                            ((live_after[scan] & (UINT64_C(1) << d)) == 0u ||
                             cand->ops[0].u.preg == d)) {
                            bool comm = (cand->op == MI_T2_ADD || cand->op == MI_T2_OR ||
                                         cand->op == MI_T2_XOR ||
                                         (cand->op == MI_T2_AND && cand->aux_lane2 == 0u));
                            if (cand->ops[2].u.preg == d || (comm && cand->ops[1].u.preg == d)) {
                                fold_sh_idx  = scan;
                                fold_sh_reg  = d;
                                fold_sh_src  = s;
                                fold_sh_kind = sh_kind;
                                fold_sh_amt  = (uint8_t)sh;
                                break;
                            }
                        }
                        if (skipped_mid >= 2u || !t2_enc_inst_safe_for_shift_scan(cand, d, s)) {
                            break;
                        }
                        skipped_mid++;
                        scan++;
                    }
                    if (fold_sh_idx != UINT32_MAX) {
                        continue;
                    }
                }
            }

            /* Peephole 0d: Predicated ALU inside IT block for `<alu> tmp, ...; CMP_SELECT(dr, ..., tmp/dr)`. */
            if (elide_br_idx == UINT32_MAX && fold_sh_idx == UINT32_MAX && nxt < ninst &&
                blk->insts.data[nxt].op == MI_T2_CMP_SELECT &&
                t2_enc_try_pred_alu_select(ctx, ins, &blk->insts.data[nxt], live_after[nxt])) {
                skip[nxt] = 1u;
                continue;
            }

            if (j == elide_br_idx) {
                elide_br_idx = UINT32_MAX;
                n_force_wide = 0u;
                if (t2_enc_try_phi_backedge(ctx, mf, blk, b, next_live, live_in,
                                            j, nxt, skip, true, elide_br_cc, elide_br_raw)) {
                    continue;
                }
                if (t2_enc_try_it_cfg(ctx, mf, pred_cnt, b, next_live,
                                      j, nxt, skip, true, elide_br_cc, elide_br_raw)) {
                    continue;
                }
                uint32_t t_blk = redir_blk(ctx, elide_br_raw);
                uint32_t after_nxt = (nxt < ninst) ? (nxt + 1u) : ninst;
                while (after_nxt < ninst && skip[after_nxt]) after_nxt++;
                if (nxt < ninst && after_nxt == ninst &&
                    blk->insts.data[nxt].op == MI_T2_B &&
                    blk->insts.data[nxt].op_count >= 1u &&
                    blk->insts.data[nxt].ops[0].kind == MOP_BLOCK) {
                    uint32_t f_blk = redir_blk(ctx, blk->insts.data[nxt].ops[0].u.block_id);
                    if (t_blk == next_live) {
                        if (f_blk != next_live) {
                            ctx->cur_post_max_bytes = 0u;
                            enc_bcc_block(ctx, mf, pir_asm_invert_cond(elide_br_cc), f_blk);
                        }
                        t2_inv_r12(ctx);
                        skip[nxt] = 1u;
                        continue;
                    }
                    if (t_blk > b && f_blk <= b) {
                        ctx->cur_post_max_bytes = 4u;
                        enc_bcc_block(ctx, mf, pir_asm_invert_cond(elide_br_cc), f_blk);
                        ctx->cur_post_max_bytes = 0u;
                        enc_b_block(ctx, mf, t_blk);
                        t2_inv_r12(ctx);
                        skip[nxt] = 1u;
                        continue;
                    }
                }
                ctx->cur_post_max_bytes = t2_remaining_blk_max_bytes(mf, blk, j, skip);
                enc_bcc_block(ctx, mf, elide_br_cc, t_blk);
                t2_inv_r12(ctx);
                continue;
            }

            /* Intervening ALU promoted to 32-bit non-flag-setting form for Peephole C. */
            if (elide_br_idx != UINT32_MAX &&
                ((n_force_wide >= 1u && j == force_wide_idx[0]) ||
                 (n_force_wide >= 2u && j == force_wide_idx[1]))) {
                encode_inst_nosetflags(ctx, ins);
                continue;
            }

            /* Peephole A: Pre-increment ADDI rn, rn, #k + LD/ST rd, [rn, #-k] -> post-inc [rn], #k! */
            if (elide_br_idx == UINT32_MAX && fold_sh_idx == UINT32_MAX &&
                ins->op == MI_T2_ADDI && ins->aux_id == 0u && nxt < ninst &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[0].u.preg == ins->ops[1].u.preg) {
                MPReg rn = ins->ops[0].u.preg;
                int64_t k = ins->ops[2].u.imm;
                const MInst *ins1 = &blk->insts.data[nxt];
                if (rn != T2_SP && rn != T2_PC && k >= -255 && k <= 255 && k != 0 &&
                    (ins1->op == MI_T2_LD || ins1->op == MI_T2_ST) &&
                    ins1->ops[1].u.preg == rn && ins1->ops[2].u.imm == -k) {
                    MPReg vr = ins1->ops[0].u.preg;
                    if (vr != rn && vr != T2_SP && vr != T2_PC) {
                        if (ins1->op == MI_T2_LD) {
                            enc_ld_postinc(ctx, gnum(vr), gnum(rn), (int32_t)k, ins1->width, ins1->is_signed);
                        } else {
                            enc_st_postinc(ctx, gnum(vr), gnum(rn), (int32_t)k, ins1->width);
                        }
                        if (rn == T2_R12 || (ins1->op == MI_T2_LD && vr == T2_R12)) {
                            t2_inv_r12(ctx);
                        }
                        skip[nxt] = 1u;
                        continue;
                    }
                }
            }

            /* Peephole B: Zero-offset LD/ST/VLD/VST + later ADDI rn, rn, #k in same block
             * -> single post-increment instruction! */
            if (elide_br_idx == UINT32_MAX && fold_sh_idx == UINT32_MAX &&
                (ins->op == MI_T2_LD || ins->op == MI_T2_ST ||
                 ins->op == MI_T2_VLD || ins->op == MI_T2_VST) &&
                ins->ops[2].u.imm == 0) {
                MPReg rn = ins->ops[1].u.preg;
                MPReg vr = ins->ops[0].u.preg;
                bool is_fp = (ins->op == MI_T2_VLD || ins->op == MI_T2_VST);
                bool regs_ok = (rn != T2_R11 && rn != T2_R12 && rn != T2_SP && rn != T2_PC) &&
                               (is_fp || (vr != rn && vr != T2_SP && vr != T2_PC));
                if (regs_ok) {
                    bool folded = false;
                    for (uint32_t m = j + 1u; m < ninst; ++m) {
                        if (skip[m]) continue;
                        const MInst *cand = &blk->insts.data[m];
                        if (cand->op == MI_T2_ADDI && cand->aux_id == 0u && cand->op_count >= 3u &&
                            cand->ops[0].kind == MOP_PREG && cand->ops[1].kind == MOP_PREG &&
                            cand->ops[0].u.preg == rn && cand->ops[1].u.preg == rn) {
                            int64_t k = cand->ops[2].u.imm;
                            if (!is_fp && k >= -255 && k <= 255 && k != 0) {
                                if (ins->op == MI_T2_LD) {
                                    enc_ld_postinc(ctx, gnum(vr), gnum(rn), (int32_t)k, ins->width, ins->is_signed);
                                } else {
                                    enc_st_postinc(ctx, gnum(vr), gnum(rn), (int32_t)k, ins->width);
                                }
                                if (ins->op == MI_T2_LD && vr == T2_R12) t2_inv_r12(ctx);
                                skip[m] = 1u;
                                folded = true;
                            } else if (is_fp && ins->width == 4u && k == 4) {
                                enc_vldm_vstm_s1_ia(ctx, ins->op == MI_T2_VLD, snum(vr), gnum(rn));
                                skip[m] = 1u;
                                folded = true;
                            } else if (is_fp && ins->width == 8u && k == 8) {
                                enc_vldm_vstm_d1_ia(ctx, ins->op == MI_T2_VLD, dnum(vr), gnum(rn));
                                skip[m] = 1u;
                                folded = true;
                            }
                            break;
                        }
                        if (arm_inst_stops_postinc_scan(cand, rn)) break;
                    }
                    if (folded) continue;
                }
            }

            /* Peephole B2: Fuse adjacent aligned 32-bit load/store pair into Thumb-2 LDRD / STRD! */
            if (elide_br_idx == UINT32_MAX && fold_sh_idx == UINT32_MAX && nxt < ninst &&
                (ins->op == MI_T2_LD || ins->op == MI_T2_ST)) {
                bool is_ld = false;
                MPReg rt = 0u, rt2 = 0u, rn = 0u;
                int64_t off = 0;
                if (t2_common_match_ldrd_strd(ins, &blk->insts.data[nxt],
                                              &is_ld, &rt, &rt2, &rn, &off)) {
                    uint32_t U = (off >= 0) ? 1u : 0u;
                    uint32_t imm8 = (uint32_t)((off >= 0 ? off : -off) >> 2) & 0xFFu;
                    uint32_t L = is_ld ? 1u : 0u;
                    uint16_t hw1 = (uint16_t)(0xE940u | (U << 7u) | (L << 4u) | gnum(rn));
                    uint16_t hw2 = (uint16_t)((gnum(rt) << 12u) | (gnum(rt2) << 8u) | imm8);
                    emit32_t2(ctx, hw1, hw2);
                    if (is_ld && (rt == T2_R12 || rt2 == T2_R12)) t2_inv_r12(ctx);
                    skip[nxt] = 1u;
                    continue;
                }
            }

            /* Peephole C2: Overflow ALU (aux_id==8) or CMP_SET/CMPI_SET whose boolean dst is only
             * consumed by BR_Z/BR_NZ (dead after branch) -> elide ite + mov #1/#0 + cmp #0! */
            if (elide_br_idx == UINT32_MAX && fold_sh_idx == UINT32_MAX && nxt < ninst &&
                (((ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) && ins->aux_id == 8u && ins->op_count == 4u) ||
                 ins->op == MI_T2_CMP_SET || ins->op == MI_T2_CMPI_SET)) {
                bool is_ovf = (ins->op == MI_T2_ADD || ins->op == MI_T2_SUB);
                MPReg d_flag = is_ovf ? ins->ops[1].u.preg : ins->ops[0].u.preg;
                MCond flag_cc = is_ovf ? t2_enc_ovf_alu_cond(ins) : ins->ops[3].u.cond;
                uint32_t scan = nxt;
                uint32_t skipped_mid = 0u;
                bool br_match = false;
                MCond br_cc = MCOND_EQ;
                uint32_t t_raw = 0u;
                while (scan < ninst) {
                    if (skip[scan]) { scan++; continue; }
                    const MInst *br = &blk->insts.data[scan];
                    if ((br->op == MI_T2_BR_Z || br->op == MI_T2_BR_NZ) &&
                        br->ops[0].u.preg == d_flag && br->ops[1].kind == MOP_BLOCK &&
                        d_flag < 16u &&
                        ((live_after[scan] & (UINT64_C(1) << d_flag)) == 0u || br->aux_id == 1u)) {
                        br_match = true;
                        br_cc    = (br->op == MI_T2_BR_NZ) ? flag_cc : pir_asm_invert_cond(flag_cc);
                        t_raw    = br->ops[1].u.block_id;
                        break;
                    }
                    if (skipped_mid >= 4u ||
                        t2_common_inst_touches_reg(br, d_flag) ||
                        !t2_common_inst_preserves_flags_and_reg(br, d_flag)) {
                        break;
                    }
                    skipped_mid++;
                    scan++;
                }
                if (br_match) {
                    if (is_ovf) {
                        if (!enc_ovf_alu(ctx, ins)) { ok = false; break; }
                        if (ins->ops[0].u.preg == T2_R12) t2_inv_r12(ctx);
                    } else if (ins->op == MI_T2_CMP_SET) {
                        enc_cmp_rr(ctx, gnum(ins->ops[1].u.preg), gnum(ins->ops[2].u.preg));
                    } else {
                        enc_cmp_imm32(ctx, gnum(ins->ops[1].u.preg), (uint32_t)ins->ops[2].u.imm);
                        if (!t2_common_preserves_r12(ins)) t2_inv_r12(ctx);
                    }
                    elide_br_idx = scan;
                    elide_br_cc  = br_cc;
                    elide_br_raw = t_raw;
                    n_force_wide = 0u;
                    continue;
                }
            }

            /* Peephole C: Flag-setting ALU (adds/subs/ands/bics/orrs/eors) + zero-compare branch ->
             * elide cmp #0! `cmp rd, #0` always clears V=0 and sets N=bit31(rd), Z=(rd==0), so:
             *   EQ -> EQ, NE -> NE, LT (N!=0) -> MI (N==1), GE (N==0) -> PL (N==0)
             * is 100% bit-exact for all 32-bit results including INT32_MIN.
             * Allows up to 2 intervening ALU ops to be promoted to 32-bit S=0 forms so flags survive. */
            if (elide_br_idx == UINT32_MAX && fold_sh_idx == UINT32_MAX && nxt < ninst) {
                MPReg dst = 0u;
                bool ins_grew_32 = false;
                if (t2_can_emit_setflags_alu(ins, &dst, &ins_grew_32)) {
                    uint32_t scan = nxt;
                    uint32_t skipped_mid = 0u;
                    uint32_t cand_wide[2] = { UINT32_MAX, UINT32_MAX };
                    uint32_t n_cand_wide = 0u;
                    bool br_match = false;
                    bool br_is_cbz_kind = false;
                    MCond br_cc = MCOND_EQ;
                    uint32_t t_raw = 0u;
                    while (scan < ninst) {
                        if (skip[scan]) { scan++; continue; }
                        const MInst *br = &blk->insts.data[scan];
                        if ((br->op == MI_T2_BR_Z || br->op == MI_T2_BR_NZ) &&
                            br->ops[0].u.preg == dst && br->ops[1].kind == MOP_BLOCK) {
                            br_match       = true;
                            br_is_cbz_kind = true;
                            br_cc          = (br->op == MI_T2_BR_Z) ? MCOND_EQ : MCOND_NE;
                            t_raw          = br->ops[1].u.block_id;
                            break;
                        }
                        if (br->op == MI_T2_BCI && br->ops[0].u.preg == dst &&
                            br->ops[1].kind == MOP_IMM && br->ops[1].u.imm == 0 &&
                            br->ops[3].kind == MOP_BLOCK) {
                            MCond raw_cc = br->ops[2].u.cond;
                            if (raw_cc == MCOND_EQ || raw_cc == MCOND_NE) {
                                br_match = true;
                                br_cc    = raw_cc;
                                t_raw    = br->ops[3].u.block_id;
                                break;
                            }
                            if (raw_cc == MCOND_LT || raw_cc == MCOND_GE) {
                                br_match = true;
                                br_cc    = (raw_cc == MCOND_LT) ? MCOND_MI : MCOND_PL;
                                t_raw    = br->ops[3].u.block_id;
                                break;
                            }
                        }
                        if (skipped_mid >= 4u) break;
                        if (t2_common_inst_preserves_flags_and_reg(br, dst)) {
                            skipped_mid++;
                            scan++;
                            continue;
                        }
                        if (n_cand_wide < 2u && t2_common_can_force_nosetflags_alu(br, dst)) {
                            cand_wide[n_cand_wide++] = scan;
                            skipped_mid++;
                            scan++;
                            continue;
                        }
                        break;
                    }
                    /* If promoting ins or 1..2 ALU ops to 32-bit, prefer 16-bit cbz/cbnz when eligible. */
                    if (br_match && (n_cand_wide > 0u || ins_grew_32) &&
                        br_is_cbz_kind && is_lo(gnum(dst))) {
                        uint32_t t_blk = redir_blk(ctx, t_raw);
                        uint64_t rem_b = t2_remaining_blk_max_bytes(mf, blk, scan, skip);
                        if (t2_max_fwd_bytes(ctx, mf, b, rem_b, t_blk) <= 128u) {
                            br_match = false;
                        }
                    }
                    if (br_match) {
                        t2_enc_setflags_alu(ctx, ins);
                        if (dst == T2_R12) t2_inv_r12(ctx);
                        elide_br_idx      = scan;
                        elide_br_cc       = br_cc;
                        elide_br_raw      = t_raw;
                        force_wide_idx[0] = cand_wide[0];
                        force_wide_idx[1] = cand_wide[1];
                        n_force_wide      = n_cand_wide;
                        continue;
                    }
                }
            }

            /* Adjacent MI_T2_CMP_SELECT fusion: elide redundant cmp/tst and merge single-mov pairs! */
            if (ins->op == MI_T2_CMP_SELECT && nxt < ninst &&
                t2_common_cmp_select_same_cmp(ins, &blk->insts.data[nxt])) {
                const MInst *ins1 = &blk->insts.data[nxt];
                uint32_t lhs_n = gnum(ins->ops[1].u.preg);
                if (ins->aux_id2 == 1u) {
                    if (ins->ops[2].kind == MOP_IMM) {
                        enc_tst_imm32(ctx, lhs_n, (uint32_t)ins->ops[2].u.imm);
                    } else {
                        uint32_t rhs_n = gnum(ins->ops[2].u.preg);
                        if (is_lo(lhs_n) && is_lo(rhs_n)) {
                            emit16(ctx, (uint16_t)(0x4200u | (rhs_n << 3u) | lhs_n));
                        } else {
                            enc_dp_shifted(ctx, 0x0u, 1u, lhs_n, 15u, rhs_n, 0u, 0u);
                        }
                    }
                } else if (ins->ops[2].kind == MOP_IMM) {
                    enc_cmp_imm32(ctx, lhs_n, (uint32_t)ins->ops[2].u.imm);
                    if (!t2_common_preserves_r12(ins)) t2_inv_r12(ctx);
                } else {
                    enc_cmp_rr(ctx, lhs_n, gnum(ins->ops[2].u.preg));
                }
                MPReg dr0 = ins->ops[0].u.preg;
                MPReg dr1 = ins1->ops[0].u.preg;
                if (dr0 == T2_R12 || dr1 == T2_R12) t2_inv_r12(ctx);
                bool d0_is_t = (ins->ops[3].kind == MOP_PREG && ins->ops[3].u.preg == dr0);
                bool d0_is_f = (ins->ops[4].kind == MOP_PREG && ins->ops[4].u.preg == dr0);
                bool d1_is_t = (ins1->ops[3].kind == MOP_PREG && ins1->ops[3].u.preg == dr1);
                bool d1_is_f = (ins1->ops[4].kind == MOP_PREG && ins1->ops[4].u.preg == dr1);
                bool single0 = (d0_is_t || d0_is_f);
                bool single1 = (d1_is_t || d1_is_f);
                if (single0 && single1) {
                    MCond cc0 = (MCond)ins->aux_id;
                    MCond cc1 = (MCond)ins1->aux_id;
                    MCond c0  = d0_is_t ? pir_asm_invert_cond(cc0) : cc0;
                    const MOperand *s0 = d0_is_t ? &ins->ops[4] : &ins->ops[3];
                    MCond c1  = d1_is_t ? pir_asm_invert_cond(cc1) : cc1;
                    const MOperand *s1 = d1_is_t ? &ins1->ops[4] : &ins1->ops[3];
                    if (c1 == pir_asm_invert_cond(c0)) {
                        enc_ite(ctx, c0);
                        t2_enc_mov_op_in_it(ctx, gnum(dr0), s0);
                        t2_enc_mov_op_in_it(ctx, gnum(dr1), s1);
                    } else if (c1 == c0) {
                        enc_itt(ctx, c0);
                        t2_enc_mov_op_in_it(ctx, gnum(dr0), s0);
                        t2_enc_mov_op_in_it(ctx, gnum(dr1), s1);
                    } else {
                        t2_enc_cmp_select_body(ctx, ins);
                        t2_enc_cmp_select_body(ctx, ins1);
                    }
                } else {
                    t2_enc_cmp_select_body(ctx, ins);
                    t2_enc_cmp_select_body(ctx, ins1);
                }
                skip[nxt] = 1u;
                const MInst *prev = ins1;
                uint32_t cur_k = nxt + 1u;
                while (cur_k < ninst && skip[cur_k]) cur_k++;
                while (cur_k < ninst && t2_common_cmp_select_same_cmp(prev, &blk->insts.data[cur_k])) {
                    t2_enc_cmp_select_body(ctx, &blk->insts.data[cur_k]);
                    if (blk->insts.data[cur_k].ops[0].u.preg == T2_R12) t2_inv_r12(ctx);
                    skip[cur_k] = 1u;
                    prev = &blk->insts.data[cur_k];
                    cur_k++;
                    while (cur_k < ninst && skip[cur_k]) cur_k++;
                }
                continue;
            }

            /* Tail-call optimization: bl sym; [vpop;] pop {..., pc} / ret -> [vpop; pop {..., lr};] b.w sym */
            if (can_tail_call && ins->op == MI_T2_CALL && ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_SYM && !ins->ops[0].u.sym.is_tls && nxt < ninst) {
                uint32_t after_nxt = nxt + 1u;
                while (after_nxt < ninst && skip[after_nxt]) after_nxt++;
                const MInst *n1 = &blk->insts.data[nxt];
                if (elide_tail_frame && after_nxt == ninst && n1->op == MI_T2_POP &&
                    (uint32_t)n1->ops[0].u.imm == tail_ret_mask) {
                    enc_tail_b_sym(ctx, ins->ops[0].u.sym.name);
                    t2_inv_r12(ctx);
                    skip[nxt] = 1u;
                    continue;
                }
                if (after_nxt == ninst && n1->op == MI_T2_RET) {
                    enc_tail_b_sym(ctx, ins->ops[0].u.sym.name);
                    t2_inv_r12(ctx);
                    skip[nxt] = 1u;
                    continue;
                }
                if (after_nxt == ninst && n1->op == MI_T2_POP) {
                    uint32_t pm = (uint32_t)n1->ops[0].u.imm;
                    if ((pm & (1u << 15u)) != 0u && (pm & 0x100Fu) == 0u) {
                        MInst pop_lr = *n1;
                        pop_lr.ops[0].u.imm = (int64_t)((pm & ~(1u << 15u)) | (1u << 14u));
                        ok = encode_inst(ctx, mf, &pop_lr);
                        enc_tail_b_sym(ctx, ins->ops[0].u.sym.name);
                        t2_inv_r12(ctx);
                        skip[nxt] = 1u;
                        continue;
                    }
                }
                if (n1->op == MI_T2_VPOP && after_nxt < ninst &&
                    blk->insts.data[after_nxt].op == MI_T2_POP) {
                    uint32_t after2 = after_nxt + 1u;
                    while (after2 < ninst && skip[after2]) after2++;
                    uint32_t pm = (uint32_t)blk->insts.data[after_nxt].ops[0].u.imm;
                    if (after2 == ninst && (pm & (1u << 15u)) != 0u && (pm & 0x100Fu) == 0u) {
                        MInst pop_lr = blk->insts.data[after_nxt];
                        pop_lr.ops[0].u.imm = (int64_t)((pm & ~(1u << 15u)) | (1u << 14u));
                        ok = encode_inst(ctx, mf, n1);
                        if (ok) ok = encode_inst(ctx, mf, &pop_lr);
                        enc_tail_b_sym(ctx, ins->ops[0].u.sym.name);
                        t2_inv_r12(ctx);
                        skip[nxt] = 1u;
                        skip[after_nxt] = 1u;
                        continue;
                    }
                }
            }
            if (elide_tail_frame && ins->op == MI_T2_POP &&
                (uint32_t)ins->ops[0].u.imm == tail_ret_mask) {
                emit16(ctx, 0x4770u); /* bx lr */
                t2_inv_r12(ctx);
                continue;
            }

            /* Phi-copy back-edge trampoline elimination. */
            if (t2_enc_try_phi_backedge(ctx, mf, blk, b, next_live, live_in,
                                        j, nxt, skip, false, MCOND_EQ, 0u)) {
                continue;
            }

            /* CFG IT-block if-conversion for forward triangles (1..4 insns) & tiny diamonds. */
            if (t2_enc_try_it_cfg(ctx, mf, pred_cnt, b, next_live,
                                  j, nxt, skip, false, MCOND_EQ, 0u)) {
                continue;
            }

            /* Invert conditional branch followed by trailing MI_T2_B. */
            uint8_t tgt_idx = 0u;
            uint32_t after_nxt = (nxt < ninst) ? (nxt + 1u) : ninst;
            while (after_nxt < ninst && skip[after_nxt]) after_nxt++;
            if (nxt < ninst && after_nxt == ninst &&
                blk->insts.data[nxt].op == MI_T2_B &&
                blk->insts.data[nxt].op_count >= 1u &&
                blk->insts.data[nxt].ops[0].kind == MOP_BLOCK &&
                arm_is_cond_br(ins->op, &tgt_idx) &&
                ins->op_count > tgt_idx &&
                ins->ops[tgt_idx].kind == MOP_BLOCK) {
                uint32_t t_raw   = ins->ops[tgt_idx].u.block_id;
                uint32_t t_blk   = redir_blk(ctx, t_raw);
                uint32_t alt_bid = blk->insts.data[nxt].ops[0].u.block_id;
                uint32_t f_blk   = redir_blk(ctx, alt_bid);
                if (t_blk == next_live) {
                    if (f_blk != next_live) {
                        MInst inv = *ins;
                        if (inv.op == MI_T2_BR_NZ)      inv.op = MI_T2_BR_Z;
                        else if (inv.op == MI_T2_BR_Z)  inv.op = MI_T2_BR_NZ;
                        else                            inv.ops[2].u.cond = pir_asm_invert_cond(inv.ops[2].u.cond);
                        inv.ops[tgt_idx].u.block_id = alt_bid;
                        ctx->cur_post_max_bytes = 0u;
                        ok = encode_inst(ctx, mf, &inv);
                    }
                    t2_inv_r12(ctx);
                    skip[nxt] = 1u;
                    continue;
                }
                if (t_blk > b && f_blk <= b && ins->op != MI_T2_FBC) {
                    MInst inv = *ins;
                    if (inv.op == MI_T2_BR_NZ)      inv.op = MI_T2_BR_Z;
                    else if (inv.op == MI_T2_BR_Z)  inv.op = MI_T2_BR_NZ;
                    else                            inv.ops[2].u.cond = pir_asm_invert_cond(inv.ops[2].u.cond);
                    inv.ops[tgt_idx].u.block_id = alt_bid;
                    ctx->cur_post_max_bytes = 4u;
                    ok = encode_inst(ctx, mf, &inv);
                    ctx->cur_post_max_bytes = 0u;
                    enc_b_block(ctx, mf, t_blk);
                    t2_inv_r12(ctx);
                    skip[nxt] = 1u;
                    continue;
                }
            }

            if (ins->op == MI_T2_B && nxt == ninst &&
                ins->op_count >= 1u && ins->ops[0].kind == MOP_BLOCK &&
                redir_blk(ctx, ins->ops[0].u.block_id) == next_live) {
                continue;
            }

            if (ins->op == MI_T2_B || ins->op == MI_T2_BC || ins->op == MI_T2_BCI ||
                ins->op == MI_T2_TST_BR || ins->op == MI_T2_FBC ||
                ins->op == MI_T2_BR_Z || ins->op == MI_T2_BR_NZ) {
                ctx->cur_post_max_bytes = t2_remaining_blk_max_bytes(mf, blk, j, skip);
            } else {
                ctx->cur_post_max_bytes = 0u;
            }

            bool keep_r12 = t2_common_preserves_r12(ins);
            bool def_r12  = false;
            bool def_sp   = (ins->op == MI_T2_ADJ_SP || ins->op == MI_T2_PUSH || ins->op == MI_T2_POP ||
                             ins->op == MI_T2_VPUSH || ins->op == MI_T2_VPOP);
            for (uint8_t dk = 0u; dk < ins->op_count; ++dk) {
                if (ins->ops[dk].kind == MOP_PREG && ins->ops[dk].is_def) {
                    if (ins->ops[dk].u.preg == T2_R12) def_r12 = true;
                    if (ins->ops[dk].u.preg == T2_SP)  def_sp  = true;
                }
            }
            bool is_r12_sp_addi = (ins->op == MI_T2_ADDI && ins->aux_id == 0u &&
                                   ins->op_count >= 3u &&
                                   ins->ops[0].kind == MOP_PREG && ins->ops[0].u.preg == T2_R12 &&
                                   ins->ops[1].kind == MOP_PREG && ins->ops[1].u.preg == T2_SP &&
                                   ins->ops[2].kind == MOP_IMM);
            ok = encode_inst(ctx, mf, ins);
            if (def_sp) {
                ctx->r12_sp_valid = false;
            }
            if (def_r12 && ins->op != MI_T2_LI && !is_r12_sp_addi) {
                t2_inv_r12(ctx);
            } else if (!keep_r12 && ins->op != MI_T2_LI && !is_r12_sp_addi &&
                       ins->op != MI_T2_LOAD_IMM_FP &&
                       ins->op != MI_T2_ANDI && ins->op != MI_T2_ORI && ins->op != MI_T2_XORI) {
                t2_inv_r12(ctx);
            }
        }

        if (skip != skip_buf) free(skip);
        if (live_after != live_after_buf) free(live_after);
    }
    free(pred_cnt);
    free(live_in);

    uint32_t fn_base_sym = UINT32_MAX;
    for (uint32_t fi = 0u; fi < ctx->fix_len && ok; ++fi) {
        const T2Fixup *fx = &ctx->fixups[fi];
        uint64_t dst = blk_off[fx->target_b];
        if (fx->kind == T2_FIX_B24) {
            int64_t delta = (int64_t)dst - (int64_t)(fx->pos + 4u);
            if (delta < -16777216 || delta > 16777214 || (delta & 1) != 0) {
                ok = false;
                break;
            }
            uint16_t hw1 = 0u, hw2 = 0u;
            make_b_w((int32_t)delta, &hw1, &hw2);
            patch32_t2(ctx, fx->sec_idx, fx->pos, hw1, hw2);
        } else if (fx->kind == T2_FIX_BCC20) {
            int64_t delta = (int64_t)dst - (int64_t)(fx->pos + 4u);
            if (delta < -1048576 || delta > 1048574 || (delta & 1) != 0) {
                ok = false;
                break;
            }
            uint16_t hw1 = 0u, hw2 = 0u;
            make_bcc_w(fx->cond, (int32_t)delta, &hw1, &hw2);
            patch32_t2(ctx, fx->sec_idx, fx->pos, hw1, hw2);
        } else if (fx->kind == T2_FIX_B11) {
            int64_t delta = (int64_t)dst - (int64_t)(fx->pos + 4u);
            if (delta == -2) {
                pir_obj_patch_u16_le(ctx->base.obj, fx->sec_idx, fx->pos, 0xBF00u); /* nop */
            } else if (delta < -2048 || delta > 2046 || (delta & 1) != 0) {
                ok = false;
                break;
            } else {
                uint16_t hw = (uint16_t)(0xE000u | (((uint32_t)(int32_t)delta >> 1u) & 0x7FFu));
                pir_obj_patch_u16_le(ctx->base.obj, fx->sec_idx, fx->pos, hw);
            }
        } else if (fx->kind == T2_FIX_B8) {
            int64_t delta = (int64_t)dst - (int64_t)(fx->pos + 4u);
            if (delta == -2) {
                pir_obj_patch_u16_le(ctx->base.obj, fx->sec_idx, fx->pos, 0xBF00u); /* nop */
            } else if (delta < -256 || delta > 254 || (delta & 1) != 0) {
                ok = false;
                break;
            } else {
                uint16_t hw = (uint16_t)(0xD000u | ((fx->cond & 0xFu) << 8u) |
                                         (((uint32_t)(int32_t)delta >> 1u) & 0xFFu));
                pir_obj_patch_u16_le(ctx->base.obj, fx->sec_idx, fx->pos, hw);
            }
        } else if (fx->kind == T2_FIX_CBZ) {
            int64_t delta = (int64_t)dst - (int64_t)(fx->pos + 4u);
            if (delta == -2) {
                pir_obj_patch_u16_le(ctx->base.obj, fx->sec_idx, fx->pos, 0xBF00u); /* nop */
            } else if (delta < 0 || delta > 126 || (delta & 1) != 0) {
                ok = false;
                break;
            } else {
                const uint8_t *p = ctx->base.obj->secs[fx->sec_idx].data + fx->pos;
                uint16_t orig = (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8u));
                uint32_t imm6 = (uint32_t)delta >> 1u;
                uint32_t ibit = (imm6 >> 5u) & 1u;
                uint32_t imm5 = imm6 & 0x1Fu;
                uint16_t patched = (uint16_t)((orig & 0xFD07u) | (ibit << 9u) | (imm5 << 3u));
                pir_obj_patch_u16_le(ctx->base.obj, fx->sec_idx, fx->pos, patched);
            }
        } else if (fx->kind == T2_FIX_TBB_ENTRY) {
            if (dst < fx->jt_base || ((dst - fx->jt_base) & 1u) != 0u ||
                ((dst - fx->jt_base) >> 1u) > 255u) {
                ok = false;
                break;
            }
            ctx->base.obj->secs[fx->sec_idx].data[fx->pos] = (uint8_t)((dst - fx->jt_base) >> 1u);
        } else if (fx->kind == T2_FIX_TBH_ENTRY) {
            if (dst < fx->jt_base || ((dst - fx->jt_base) & 1u) != 0u ||
                ((dst - fx->jt_base) >> 1u) > 65535u) {
                ok = false;
                break;
            }
            pir_obj_patch_u16_le(ctx->base.obj, fx->sec_idx, fx->pos,
                                 (uint16_t)((dst - fx->jt_base) >> 1u));
        } else if (fx->kind == T2_FIX_JT_ABS32) {
            if (fn_base_sym == UINT32_MAX) {
                char base_lbl[64];
                snprintf(base_lbl, sizeof(base_lbl), ".Lfn_base_%u", ctx->cur_fn_idx);
                fn_base_sym = pir_obj_define_sym(ctx->base.obj, base_lbl, true, ctx->cur_sec,
                                                 fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
            }
            /* Set Thumb bit 0 via +1 relative to even NOTYPE base anchor. */
            int64_t add = (int64_t)(dst - fn_start) + 1;
            pir_obj_add_reloc(ctx->base.obj, fx->sec_idx, fx->pos, fn_base_sym, PIR_REL_ABS32, add);
        }
    }

    pir_obj_set_sym_size(ctx->base.obj, fn_sym, cur_pos(ctx) - fn_start);

    ctx->blk_off   = NULL;
    free(blk_off);
    ctx->blk_redir = NULL;
    ctx->blk_skip  = NULL;
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool t2_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    T2EncCtx *ctx = (T2EncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups  = NULL;
    ctx->fix_len = 0u;
    ctx->fix_cap = 0u;
    return true;
}

void pir_thumb2_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

void pir_thumb2_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    T2EncCtx *ctx = (T2EncCtx *)calloc(1u, sizeof(T2EncCtx));
    if (!ctx) abort();
    pir_obj_std_emitter_setup(em, &ctx->base, obj, target, t2_obj_emit_function);
    em->emit_module_footer = t2_obj_emit_footer;
}
