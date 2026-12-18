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
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    uint32_t             cur_blk;
    const uint32_t      *blk_redir;
    const bool          *blk_skip;
    bool                 need_branch_relax;
    T2Fixup             *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
} T2EncCtx;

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
    return ctx->obj->secs[ctx->cur_sec].len;
}

static void emit16(T2EncCtx *ctx, uint16_t hw) {
    pir_obj_emit_u16_le(ctx->obj, ctx->cur_sec, hw);
}

static void emit32_t2(T2EncCtx *ctx, uint16_t hw1, uint16_t hw2) {
    pir_obj_emit_u16_le(ctx->obj, ctx->cur_sec, hw1);
    pir_obj_emit_u16_le(ctx->obj, ctx->cur_sec, hw2);
}

static void patch32_t2(T2EncCtx *ctx, uint32_t sec_idx, uint64_t pos, uint16_t hw1, uint16_t hw2) {
    pir_obj_patch_u16_le(ctx->obj, sec_idx, pos, hw1);
    pir_obj_patch_u16_le(ctx->obj, sec_idx, pos + 2u, hw2);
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

static bool t2_encode_mod_imm(uint32_t v, uint32_t *out_imm12) {
    if (v <= 0xFFu) {
        *out_imm12 = v;
        return true;
    }
    if ((v & 0xFF00FF00u) == 0u && (v & 0xFFu) == ((v >> 16u) & 0xFFu)) {
        *out_imm12 = 0x100u | (v & 0xFFu);
        return true;
    }
    if ((v & 0x00FF00FFu) == 0u && ((v >> 8u) & 0xFFu) == ((v >> 24u) & 0xFFu)) {
        *out_imm12 = 0x200u | ((v >> 8u) & 0xFFu);
        return true;
    }
    uint32_t b = v & 0xFFu;
    if (v == (b | (b << 8u) | (b << 16u) | (b << 24u))) {
        *out_imm12 = 0x300u | b;
        return true;
    }
    uint32_t clz = 0u;
    for (uint32_t bit = 31u; bit > 0u; --bit) {
        if ((v & (UINT32_C(1) << bit)) != 0u) break;
        clz++;
    }
    if (clz <= 23u && (v & ~(UINT32_C(0xFF000000) >> clz)) == 0u) {
        uint32_t rot = clz + 8u;
        uint32_t abcdefg = ((v << clz) >> 24u) & 0x7Fu;
        *out_imm12 = (rot << 7u) | abcdefg;
        return true;
    }
    return false;
}

static bool t2_is_mod_imm(uint32_t v) {
    uint32_t dummy = 0u;
    return t2_encode_mod_imm(v, &dummy);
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

static void enc_add_imm32(T2EncCtx *ctx, uint32_t dst, uint32_t src, int64_t imm) {
    int32_t s32 = (int32_t)imm;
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

static void enc_push_mask(T2EncCtx *ctx, uint32_t mask) {
    if (mask == 0u) return;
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

static void enc_b_block(T2EncCtx *ctx, uint32_t tgt_blk) {
    uint64_t pos = cur_pos(ctx);
    enc_b_w(ctx, 0);
    add_fixup(ctx, T2_FIX_B24, ctx->cur_sec, pos, tgt_blk, 0u, 0u);
}

static void enc_bcc_block(T2EncCtx *ctx, MCond cc, uint32_t tgt_blk) {
    if (!ctx->need_branch_relax) {
        uint32_t c = arm_cond(cc);
        uint64_t pos = cur_pos(ctx);
        enc_bcc_w(ctx, c, 0);
        add_fixup(ctx, T2_FIX_BCC20, ctx->cur_sec, pos, tgt_blk, c, 0u);
    } else {
        uint32_t inv = arm_cond(pir_asm_invert_cond(cc));
        enc_bcc_w(ctx, inv, 4); /* skip over 4-byte b.w */
        enc_b_block(ctx, tgt_blk);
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
        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FDIV:
        case MI_T2_FNEG: case MI_T2_FABS: case MI_T2_FSQRT: case MI_T2_FCVT_F2F:
        case MI_T2_DMB: case MI_T2_B: case MI_T2_CALL:
        case MI_T2_RET: case MI_T2_TRAP:
            return 4u;
        case MI_T2_ADD: case MI_T2_SUB:
            return (mi->aux_id == 6u) ? 8u : 4u;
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
    const PirTargetSpec *target = ctx->target;

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_T2_LI:
            enc_li32(ctx, gnum(ins->ops[0].u.preg), (uint32_t)ins->ops[1].u.imm);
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
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, sname, false);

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
                pir_obj_emit_u32_le(ctx->obj, ctx->cur_sec, 0u);
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, wp, sym, R_ARM_TLS_LE32, 0);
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
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, sym, R_ARM_THM_MOVW_ABS_NC, 0);
                uint64_t p1 = cur_pos(ctx);
                enc_movt(ctx, rd, a16);
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, R_ARM_THM_MOVT_ABS, 0);
            } else {
                uint64_t p0 = cur_pos(ctx);
                enc_movw(ctx, rd, 0u);
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p0, sym, R_ARM_THM_MOVW_ABS_NC, 0);
                uint64_t p1 = cur_pos(ctx);
                enc_movt(ctx, rd, 0u);
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p1, sym, R_ARM_THM_MOVT_ABS, 0);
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
            return true;
        }

        case MI_T2_ADJ_SP:
            enc_add_imm32(ctx, 13u, 13u, ins->ops[0].u.imm);
            return true;

        case MI_T2_ADD: {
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
            if (d != s) {
                enc_li32(ctx, d, imm);
                enc_dp_shifted(ctx, op4, 0u, s, d, d, 0u, 0u);
            } else {
                uint32_t tmp = pick_tmp_num(d, s);
                enc_li32(ctx, tmp, imm);
                enc_dp_shifted(ctx, op4, 0u, s, d, tmp, 0u, 0u);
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
            uint32_t tv  = gnum(ins->ops[3].u.preg);
            uint32_t fv  = gnum(ins->ops[4].u.preg);
            if (tv == fv) {
                if (d != tv) enc_mov_rr(ctx, d, tv);
                return true;
            }
            if (ins->ops[2].kind == MOP_IMM) {
                enc_cmp_imm32(ctx, lhs, (uint32_t)ins->ops[2].u.imm);
            } else {
                enc_cmp_rr(ctx, lhs, gnum(ins->ops[2].u.preg));
            }
            MCond cc  = (MCond)ins->aux_id;
            MCond inv = pir_asm_invert_cond(cc);
            if (d == tv) {
                enc_it(ctx, inv);
                enc_mov_rr(ctx, d, fv);
            } else if (d == fv) {
                enc_it(ctx, cc);
                enc_mov_rr(ctx, d, tv);
            } else {
                enc_ite(ctx, cc);
                enc_mov_rr(ctx, d, tv);
                enc_mov_rr(ctx, d, fv);
            }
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
                enc_li32(ctx, 12u, (uint32_t)(bits & 0xFFFFFFFFu));
                enc_li32(ctx, 11u, (uint32_t)((bits >> 32u) & 0xFFFFFFFFu));
                /* vmov d, r12, r11 */
                emit32_t2(ctx, (uint16_t)(0xEC40u | 11u),
                               (uint16_t)((12u << 12u) | 0x0B10u | dnum(dr)));
            } else {
                uint32_t sd = snum(dr);
                enc_li32(ctx, 12u, (uint32_t)(bits & 0xFFFFFFFFu));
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
            if (pir_arm_has_lda_stl(ctx->target)) {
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
            if (pir_arm_has_lda_stl(ctx->target)) {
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
            enc_b_block(ctx, redir_blk(ctx, ins->ops[0].u.block_id));
            return true;

        case MI_T2_BC:
        case MI_T2_BCI:
        case MI_T2_TST_BR: {
            MCond cc = MCOND_EQ;
            if (!enc_cond_cmp(ctx, ins, &cc)) return false;
            enc_bcc_block(ctx, cc, redir_blk(ctx, ins->ops[3].u.block_id));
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
            enc_bcc_block(ctx, cc, redir_blk(ctx, ins->ops[3].u.block_id));
            return true;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z: {
            MCond cc = MCOND_EQ;
            if (!enc_cond_cmp(ctx, ins, &cc)) return false;
            enc_bcc_block(ctx, cc, redir_blk(ctx, ins->ops[1].u.block_id));
            return true;
        }

        case MI_T2_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
            uint64_t pos = cur_pos(ctx);
            /* bl #-4: 0xF7FF 0xFFFE (standard ELF32 SHT_REL implicit addend) */
            emit32_t2(ctx, 0xF7FFu, 0xFFFEu);
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym, R_ARM_THM_CALL, 0);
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
            enc_bcc_block(ctx, MCOND_CS, def_b);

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
                    pir_obj_emit_u8(ctx->obj, ctx->cur_sec, 0u);
                    uint32_t tb = redir_blk(ctx, jt->targets[k]);
                    if (tb > ctx->cur_blk) {
                        add_fixup(ctx, T2_FIX_TBB_ENTRY, ctx->cur_sec, ep, tb, 0u, jt_base);
                    }
                }
                if ((cur_pos(ctx) & 1u) != 0u) {
                    pir_obj_emit_u8(ctx->obj, ctx->cur_sec, 0u);
                }
                if (nbwd > 0u) {
                    uint64_t *tr_pos = (uint64_t *)malloc((size_t)nbwd * sizeof(uint64_t));
                    if (!tr_pos) abort();
                    for (uint32_t ti = 0u; ti < nbwd; ++ti) {
                        tr_pos[ti] = cur_pos(ctx);
                        enc_b_block(ctx, bwd_tgts[ti]);
                    }
                    for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                        uint32_t tb = redir_blk(ctx, jt->targets[k]);
                        if (tb <= ctx->cur_blk) {
                            uint32_t ti = 0u;
                            while (ti < nbwd && bwd_tgts[ti] != tb) ti++;
                            ctx->obj->secs[ctx->cur_sec].data[jt_base + k] =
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
                        enc_b_block(ctx, bwd_tgts[ti]);
                    }
                    for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                        uint32_t tb = redir_blk(ctx, jt->targets[k]);
                        if (tb <= ctx->cur_blk) {
                            uint32_t ti = 0u;
                            while (ti < nbwd && bwd_tgts[ti] != tb) ti++;
                            pir_obj_patch_u16_le(ctx->obj, ctx->cur_sec, jt_base + (uint64_t)k * 2u,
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
                pir_obj_emit_u32_le(ctx->obj, ctx->cur_sec, 0u);
                add_fixup(ctx, T2_FIX_JT_ABS32, ctx->cur_sec, ep,
                          redir_blk(ctx, jt->targets[k]), 0u, 0u);
            }
            return true;
        }

        case MI_T2_RET:
            emit16(ctx, 0x4770u); /* bx lr */
            return true;

        case MI_T2_TRAP: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, "__pir_t2_trap", false);
            uint64_t pos = cur_pos(ctx);
            emit32_t2(ctx, 0xF7FFu, 0xFFFEu);
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym, R_ARM_THM_CALL, 0);
            return true;
        }

        default:
            return false;
    }
}

/* =========================================================================
 * CodeEmitter Vtable Implementation
 * ========================================================================= */

static PirObjSymBind t2_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool t2_obj_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    T2EncCtx *ctx = (T2EncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool t2_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    T2EncCtx *ctx = (T2EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx = mf->fn_index;
    ctx->fix_len    = 0u;

    uint64_t est_bytes = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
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
    ctx->blk_redir = blk_redir;
    ctx->blk_skip  = blk_skip;

    /* Align function entry to 4 bytes using clean Thumb NOP padding if needed. */
    if ((cur_pos(ctx) & 1u) != 0u) {
        pir_obj_emit_u8(ctx->obj, ctx->cur_sec, 0u);
    }
    if ((cur_pos(ctx) & 2u) != 0u) {
        emit16(ctx, 0xBF00u);
    }
    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 4u);

    uint64_t fn_start = cur_pos(ctx);
    /* obj_elf.c automatically sets bit 0 on STT_FUNC st_value for PIR_ARCH_THUMB2. */
    uint32_t fn_sym   = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, t2_bind(fn->linkage), PIR_SYM_FUNC);

    uint64_t *blk_off = (uint64_t *)calloc((size_t)mf->blocks.len + 1u, sizeof(uint64_t));
    if (!blk_off) abort();

    bool ok = true;
    for (uint32_t b = 0u; b < mf->blocks.len && ok; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        ctx->cur_blk = b;
        blk_off[b]   = cur_pos(ctx);

        uint32_t next_live = UINT32_MAX;
        for (uint32_t nb = b + 1u; nb < mf->blocks.len; ++nb) {
            if (!blk_skip || !blk_skip[nb]) { next_live = nb; break; }
        }

        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_T2_B && j + 1u == blk->insts.len &&
                ins->op_count >= 1u && ins->ops[0].kind == MOP_BLOCK &&
                redir_blk(ctx, ins->ops[0].u.block_id) == next_live) {
                continue;
            }
            ok = encode_inst(ctx, mf, ins);
        }
    }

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
        } else if (fx->kind == T2_FIX_TBB_ENTRY) {
            if (dst < fx->jt_base || ((dst - fx->jt_base) & 1u) != 0u ||
                ((dst - fx->jt_base) >> 1u) > 255u) {
                ok = false;
                break;
            }
            ctx->obj->secs[fx->sec_idx].data[fx->pos] = (uint8_t)((dst - fx->jt_base) >> 1u);
        } else if (fx->kind == T2_FIX_TBH_ENTRY) {
            if (dst < fx->jt_base || ((dst - fx->jt_base) & 1u) != 0u ||
                ((dst - fx->jt_base) >> 1u) > 65535u) {
                ok = false;
                break;
            }
            pir_obj_patch_u16_le(ctx->obj, fx->sec_idx, fx->pos,
                                 (uint16_t)((dst - fx->jt_base) >> 1u));
        } else if (fx->kind == T2_FIX_JT_ABS32) {
            if (fn_base_sym == UINT32_MAX) {
                char base_lbl[64];
                snprintf(base_lbl, sizeof(base_lbl), ".Lfn_base_%u", ctx->cur_fn_idx);
                fn_base_sym = pir_obj_define_sym(ctx->obj, base_lbl, true, ctx->cur_sec,
                                                 fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
            }
            /* Set Thumb bit 0 via +1 relative to even NOTYPE base anchor. */
            int64_t add = (int64_t)(dst - fn_start) + 1;
            pir_obj_add_reloc(ctx->obj, fx->sec_idx, fx->pos, fn_base_sym, PIR_REL_ABS32, add);
        }
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    free(blk_off);
    ctx->blk_redir = NULL;
    ctx->blk_skip  = NULL;
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool t2_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    T2EncCtx *ctx = (T2EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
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
    ctx->obj    = obj;
    ctx->target = target;
    em->ctx                = ctx;
    em->emit_module_header = t2_obj_emit_header;
    em->emit_function      = t2_obj_emit_function;
    em->emit_globals       = t2_obj_emit_globals;
    em->emit_module_footer = t2_obj_emit_footer;
}
