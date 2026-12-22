/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * ARM 32-bit (ARMv7-A A32 + IDIV + VFPv3-D16 / soft-float) Direct ELF32
 * Machine-Code Encoder.
 */

#include "backend/asm_common.h"
#include "backend/arm32/arm32_common.h"
#include "backend/backend.h"
#include "obj/obj.h"
#include "target/target.h"

#include <stdlib.h>
#include <string.h>

/* Standard ARM ELF32 SHT_REL relocation types (implicit addends in insn/word) */
#define R_ARM_CALL        28u
#define R_ARM_MOVW_ABS_NC 43u
#define R_ARM_MOVT_ABS    44u
#define R_ARM_TLS_LE32    108u

/* ARM32 A32 condition codes (bits [31:28]) */
#define ARM_CC_EQ 0x0u
#define ARM_CC_NE 0x1u
#define ARM_CC_CS 0x2u
#define ARM_CC_CC 0x3u
#define ARM_CC_MI 0x4u
#define ARM_CC_PL 0x5u
#define ARM_CC_VS 0x6u
#define ARM_CC_VC 0x7u
#define ARM_CC_HI 0x8u
#define ARM_CC_LS 0x9u
#define ARM_CC_GE 0xAu
#define ARM_CC_LT 0xBu
#define ARM_CC_GT 0xCu
#define ARM_CC_LE 0xDu
#define ARM_CC_AL 0xEu

/* ARM32 data-processing opcodes (bits [24:21]) */
#define ARM_DP_AND 0x0u
#define ARM_DP_EOR 0x1u
#define ARM_DP_SUB 0x2u
#define ARM_DP_RSB 0x3u
#define ARM_DP_ADD 0x4u
#define ARM_DP_ADC 0x5u
#define ARM_DP_SBC 0x6u
#define ARM_DP_TST 0x8u
#define ARM_DP_CMP 0xAu
#define ARM_DP_CMN 0xBu
#define ARM_DP_ORR 0xCu
#define ARM_DP_MOV 0xDu
#define ARM_DP_BIC 0xEu
#define ARM_DP_MVN 0xFu

/* ARM32 barrel-shifter types (bits [6:5]) */
#define ARM_SH_LSL 0u
#define ARM_SH_LSR 1u
#define ARM_SH_ASR 2u
#define ARM_SH_ROR 3u

typedef enum {
    ARM32_FIX_B24 = 0,     /* b / b<cc> 24-bit signed word offset (PC = pos + 8) */
    ARM32_FIX_JT_ENTRY,    /* inline PC-relative jump-table word: dst - jt_pc_base */
} Arm32FixKind;

typedef struct {
    Arm32FixKind kind;
    uint32_t     sec_idx;
    uint64_t     pos;
    uint32_t     target_b;
    uint64_t     jt_pc_base; /* PC value at `add pc, pc, tbl` for JT entries */
} Arm32Fixup;

typedef enum {
    ARM32_LIT_CONST = 0,
    ARM32_LIT_SYM,
} Arm32LitKind;

typedef struct {
    Arm32LitKind kind;
    uint32_t     val;
    uint32_t     sym_idx;
    int64_t      addend;
    uint64_t     emitted_pos;
} Arm32LitEntry;

typedef struct {
    uint64_t ldr_pos;
    uint32_t rt;
    uint32_t ent_idx;
} Arm32LitRef;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    bool                *blk_skip;
    Arm32Fixup          *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
    Arm32LitEntry       *lit_ents;
    uint32_t             lit_ent_len;
    uint32_t             lit_ent_cap;
    Arm32LitRef         *lit_refs;
    uint32_t             lit_ref_len;
    uint32_t             lit_ref_cap;
    uint64_t             lit_first_pos;
    bool                 lit_err;
} Arm32EncCtx;

static uint32_t gp_num(MPReg r) { return t2_reg_num(r) & 15u; }
static uint32_t d_num(MPReg r)  { return t2_reg_num(r) & 15u; }
static uint32_t s_lo(MPReg r)   { return t2_s_lo(r) & 31u; }
static uint32_t s_hi(MPReg r)   { return t2_s_hi(r) & 31u; }

static uint32_t redir_blk(const Arm32EncCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static uint64_t cur_pos(const Arm32EncCtx *ctx) {
    return ctx->obj->secs[ctx->cur_sec].len;
}

static void emit32(Arm32EncCtx *ctx, uint32_t w) {
    pir_obj_emit_u32_le(ctx->obj, ctx->cur_sec, w);
}

static void add_fixup(Arm32EncCtx *ctx, Arm32FixKind kind, uint32_t sec_idx,
                      uint64_t pos, uint32_t target_b, uint64_t jt_pc_base) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        Arm32Fixup *nf = (Arm32Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(Arm32Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    Arm32Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind       = kind;
    fx->sec_idx    = sec_idx;
    fx->pos        = pos;
    fx->target_b   = target_b;
    fx->jt_pc_base = jt_pc_base;
}

static MPReg pick_tmp(MPReg avoid1, MPReg avoid2) {
    return arm32_pick_tmp(avoid1, avoid2);
}

static uint32_t arm_cond(MCond c) {
    switch (c) {
        case MCOND_EQ: return ARM_CC_EQ;
        case MCOND_NE: return ARM_CC_NE;
        case MCOND_CS: return ARM_CC_CS;
        case MCOND_CC: return ARM_CC_CC;
        case MCOND_MI: return ARM_CC_MI;
        case MCOND_PL: return ARM_CC_PL;
        case MCOND_VS: return ARM_CC_VS;
        case MCOND_VC: return ARM_CC_VC;
        case MCOND_HI: return ARM_CC_HI;
        case MCOND_LS: return ARM_CC_LS;
        case MCOND_GE: return ARM_CC_GE;
        case MCOND_LT: return ARM_CC_LT;
        case MCOND_GT: return ARM_CC_GT;
        case MCOND_LE: return ARM_CC_LE;
        case MCOND_P:  return ARM_CC_VS;
        case MCOND_NP: return ARM_CC_VC;
    }
    return ARM_CC_EQ;
}

static bool arm32_shift_type(uint32_t aux_id, uint32_t *out_sh) {
    switch (aux_id) {
        case 1u: *out_sh = ARM_SH_LSL; return true;
        case 2u: *out_sh = ARM_SH_LSR; return true;
        case 3u: *out_sh = ARM_SH_ASR; return true;
        case 4u: *out_sh = ARM_SH_ROR; return true;
        default: return false;
    }
}

/* =========================================================================
 * Core ARMv7-A A32 & VFPv3-D16 Instruction Encoders
 * ========================================================================= */

static uint32_t arm_dp_imm(uint32_t cc, uint32_t op, uint32_t s,
                           uint32_t rn, uint32_t rd, uint32_t imm12) {
    return (cc << 28u) | (1u << 25u) | (op << 21u) | (s << 20u)
         | ((rn & 15u) << 16u) | ((rd & 15u) << 12u) | (imm12 & 0xFFFu);
}

static uint32_t arm_dp_reg(uint32_t cc, uint32_t op, uint32_t s,
                           uint32_t rn, uint32_t rd, uint32_t rm,
                           uint32_t sh_type, uint32_t sh_imm5) {
    return (cc << 28u) | (op << 21u) | (s << 20u)
         | ((rn & 15u) << 16u) | ((rd & 15u) << 12u)
         | ((sh_imm5 & 31u) << 7u) | ((sh_type & 3u) << 5u) | (rm & 15u);
}

static uint32_t arm_dp_reg_shreg(uint32_t cc, uint32_t op, uint32_t s,
                                 uint32_t rn, uint32_t rd, uint32_t rm,
                                 uint32_t sh_type, uint32_t rs) {
    return (cc << 28u) | (op << 21u) | (s << 20u)
         | ((rn & 15u) << 16u) | ((rd & 15u) << 12u)
         | ((rs & 15u) << 8u) | ((sh_type & 3u) << 5u) | (1u << 4u) | (rm & 15u);
}

static uint32_t arm_shift_reg(uint32_t cc, uint32_t s, uint32_t rd,
                              uint32_t rm, uint32_t rs, uint32_t sh_type) {
    return (cc << 28u) | (ARM_DP_MOV << 21u) | (s << 20u)
         | ((rd & 15u) << 12u) | ((rs & 15u) << 8u)
         | ((sh_type & 3u) << 5u) | (1u << 4u) | (rm & 15u);
}

static uint32_t arm_mov_reg(uint32_t cc, uint32_t s, uint32_t rd, uint32_t rm) {
    return arm_dp_reg(cc, ARM_DP_MOV, s, 0u, rd, rm, 0u, 0u);
}

static uint32_t arm_movw(uint32_t cc, uint32_t rd, uint16_t imm16) {
    return (cc << 28u) | 0x03000000u
         | ((((uint32_t)imm16 >> 12u) & 0xFu) << 16u)
         | ((rd & 15u) << 12u)
         | ((uint32_t)imm16 & 0xFFFu);
}

static uint32_t arm_movt(uint32_t cc, uint32_t rd, uint16_t imm16) {
    return (cc << 28u) | 0x03400000u
         | ((((uint32_t)imm16 >> 12u) & 0xFu) << 16u)
         | ((rd & 15u) << 12u)
         | ((uint32_t)imm16 & 0xFFFu);
}

static uint32_t arm_mul(uint32_t rd, uint32_t rn, uint32_t rm) {
    return (ARM_CC_AL << 28u) | 0x00000090u
         | ((rd & 15u) << 16u) | ((rm & 15u) << 8u) | (rn & 15u);
}

static uint32_t arm_mla(uint32_t rd, uint32_t rn, uint32_t rm, uint32_t ra) {
    return (ARM_CC_AL << 28u) | 0x00200090u
         | ((rd & 15u) << 16u) | ((ra & 15u) << 12u)
         | ((rm & 15u) << 8u) | (rn & 15u);
}

static uint32_t arm_mls(uint32_t rd, uint32_t rn, uint32_t rm, uint32_t ra) {
    return (ARM_CC_AL << 28u) | 0x00600090u
         | ((rd & 15u) << 16u) | ((ra & 15u) << 12u)
         | ((rm & 15u) << 8u) | (rn & 15u);
}

static uint32_t arm_smmul(uint32_t rd, uint32_t rn, uint32_t rm) {
    return (ARM_CC_AL << 28u) | 0x0750F010u
         | ((rd & 15u) << 16u) | ((rm & 15u) << 8u) | (rn & 15u);
}

static uint32_t arm_smlabb(uint32_t rd, uint32_t rn, uint32_t rm, uint32_t ra) {
    return (ARM_CC_AL << 28u) | 0x01000080u
         | ((rd & 15u) << 16u) | ((ra & 15u) << 12u)
         | ((rm & 15u) << 8u) | (rn & 15u);
}

static uint32_t arm_mull(bool is_signed, uint32_t rdlo, uint32_t rdhi,
                         uint32_t rn, uint32_t rm) {
    uint32_t op = is_signed ? 0x00C00090u : 0x00800090u;
    return (ARM_CC_AL << 28u) | op
         | ((rdhi & 15u) << 16u) | ((rdlo & 15u) << 12u)
         | ((rm & 15u) << 8u) | (rn & 15u);
}

static uint32_t arm_div(bool is_signed, uint32_t rd, uint32_t rn, uint32_t rm) {
    uint32_t op = is_signed ? 0x0710F010u : 0x0730F010u;
    return (ARM_CC_AL << 28u) | op
         | ((rd & 15u) << 16u) | ((rm & 15u) << 8u) | (rn & 15u);
}

static uint32_t arm_ext(uint8_t width, bool is_signed, uint32_t rd, uint32_t rm) {
    uint32_t base = (width == 1u) ? (is_signed ? 0xE6AF0070u : 0xE6EF0070u)
                                  : (is_signed ? 0xE6BF0070u : 0xE6FF0070u);
    return base | ((rd & 15u) << 12u) | (rm & 15u);
}

static uint32_t arm_clz(uint32_t rd, uint32_t rm) {
    return 0xE16F0F10u | ((rd & 15u) << 12u) | (rm & 15u);
}

static uint32_t arm_rbit(uint32_t rd, uint32_t rm) {
    return 0xE6FF0F30u | ((rd & 15u) << 12u) | (rm & 15u);
}

static uint32_t arm_rev(uint32_t rd, uint32_t rm) {
    return 0xE6BF0F30u | ((rd & 15u) << 12u) | (rm & 15u);
}

static uint32_t arm_rev16(uint32_t rd, uint32_t rm) {
    return 0xE6BF0FB0u | ((rd & 15u) << 12u) | (rm & 15u);
}

static uint32_t arm_ubfx(uint32_t rd, uint32_t rn, uint32_t lsb, uint32_t width) {
    return 0xE7E00050u | (((width - 1u) & 31u) << 16u)
         | ((rd & 15u) << 12u) | ((lsb & 31u) << 7u) | (rn & 15u);
}

static uint32_t arm_usat(uint32_t rd, uint32_t sat_imm, uint32_t rn) {
    return 0xE6E00010u | ((sat_imm & 31u) << 16u) | ((rd & 15u) << 12u) | (rn & 15u);
}

static uint32_t arm_ssat(uint32_t rd, uint32_t sat, uint32_t rn, uint32_t asr_sh) {
    uint32_t sh_bits = (asr_sh > 0u) ? (((asr_sh & 31u) << 7u) | (1u << 6u)) : 0u;
    return 0xE6A00010u | (((sat - 1u) & 31u) << 16u)
         | ((rd & 15u) << 12u) | sh_bits | (rn & 15u);
}

static uint32_t arm_b_delta(uint32_t cc, int32_t byte_delta) {
    uint32_t imm24 = ((uint32_t)(byte_delta - 8) >> 2u) & 0x00FFFFFFu;
    return (cc << 28u) | 0x0A000000u | imm24;
}

static void emit_branch_block(Arm32EncCtx *ctx, uint32_t cc, uint32_t target_b) {
    uint64_t pos = cur_pos(ctx);
    emit32(ctx, (cc << 28u) | 0x0A000000u);
    add_fixup(ctx, ARM32_FIX_B24, ctx->cur_sec, pos, target_b, 0u);
}

static void emit_push_mask(Arm32EncCtx *ctx, uint32_t mask) {
    mask &= 0xFFFFu;
    if (mask == 0u) return;
    if ((mask & (mask - 1u)) == 0u) {
        uint32_t r = 0u;
        while (((mask >> r) & 1u) == 0u) r++;
        emit32(ctx, 0xE52D0004u | (r << 12u)); /* str r, [sp, #-4]! */
    } else {
        emit32(ctx, 0xE92D0000u | mask);       /* push {reglist} */
    }
}

static void emit_pop_mask(Arm32EncCtx *ctx, uint32_t mask) {
    mask &= 0xFFFFu;
    if (mask == 0u) return;
    if ((mask & (mask - 1u)) == 0u) {
        uint32_t r = 0u;
        while (((mask >> r) & 1u) == 0u) r++;
        emit32(ctx, 0xE49D0004u | (r << 12u)); /* ldr r, [sp], #4 */
    } else {
        emit32(ctx, 0xE8BD0000u | mask);       /* pop {reglist} */
    }
}

static void emit_ldst_imm(Arm32EncCtx *ctx, bool is_load, uint8_t width, bool is_signed,
                          uint32_t rt, uint32_t rn, int64_t disp, bool is_postinc) {
    uint32_t p_bit = is_postinc ? 0u : 1u;
    uint32_t u_bit = (disp >= 0) ? 1u : 0u;
    uint32_t l_bit = is_load ? 1u : 0u;
    uint32_t abs_d = (disp >= 0) ? (uint32_t)disp : (uint32_t)(-(int64_t)disp);
    if (width == 2u || (is_load && width == 1u && is_signed)) {
        uint32_t op2 = !is_load ? 0xBu : (width == 1u) ? 0xDu : (is_signed ? 0xFu : 0xBu);
        uint32_t w = (ARM_CC_AL << 28u) | (p_bit << 24u) | (u_bit << 23u)
                   | (1u << 22u) | (l_bit << 20u)
                   | ((rn & 15u) << 16u) | ((rt & 15u) << 12u)
                   | (((abs_d >> 4u) & 0xFu) << 8u) | (op2 << 4u) | (abs_d & 0xFu);
        emit32(ctx, w);
    } else {
        uint32_t b_bit = (width == 1u) ? 1u : 0u;
        uint32_t w = (ARM_CC_AL << 28u) | (1u << 26u) | (p_bit << 24u) | (u_bit << 23u)
                   | (b_bit << 22u) | (l_bit << 20u)
                   | ((rn & 15u) << 16u) | ((rt & 15u) << 12u) | (abs_d & 0xFFFu);
        emit32(ctx, w);
    }
}

static bool emit_ldst_reg(Arm32EncCtx *ctx, bool is_load, uint8_t width, bool is_signed,
                          uint32_t rt, uint32_t rn, uint32_t rm, uint32_t sh, bool is_postinc) {
    uint32_t p_bit = is_postinc ? 0u : 1u;
    uint32_t l_bit = is_load ? 1u : 0u;
    if (width == 2u || (is_load && width == 1u && is_signed)) {
        uint32_t op2 = !is_load ? 0xBu : (width == 1u) ? 0xDu : (is_signed ? 0xFu : 0xBu);
        if (sh != 0u) {
            if (is_postinc) return false;
            if (is_load) {
                uint32_t tmp = (rt != rn && rt != rm) ? rt : gp_num(pick_tmp(T2_GP(rn), T2_GP(rm)));
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADD, 0u, rn, tmp, rm, ARM_SH_LSL, sh));
                emit_ldst_imm(ctx, true, width, is_signed, rt, tmp, 0, false);
                return true;
            }
            uint32_t tmp = 16u;
            if (12u != rt && 12u != rn && 12u != rm) tmp = 12u;
            else if (11u != rt && 11u != rn && 11u != rm) tmp = 11u;
            else if (10u != rt && 10u != rn && 10u != rm) tmp = 10u;
            if (tmp < 16u) {
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADD, 0u, rn, tmp, rm, ARM_SH_LSL, sh));
                emit_ldst_imm(ctx, false, width, false, rt, tmp, 0, false);
            } else {
                emit_push_mask(ctx, 1u << 0u);
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADD, 0u, rn, 0u, rm, ARM_SH_LSL, sh));
                emit_ldst_imm(ctx, false, width, false, rt, 0u, 0, false);
                emit_pop_mask(ctx, 1u << 0u);
            }
            return true;
        }
        uint32_t w = (ARM_CC_AL << 28u) | (p_bit << 24u) | (1u << 23u) | (l_bit << 20u)
                   | ((rn & 15u) << 16u) | ((rt & 15u) << 12u) | (op2 << 4u) | (rm & 15u);
        emit32(ctx, w);
        return true;
    } else {
        uint32_t b_bit = (width == 1u) ? 1u : 0u;
        uint32_t w = (ARM_CC_AL << 28u) | (3u << 25u) | (p_bit << 24u) | (1u << 23u)
                   | (b_bit << 22u) | (l_bit << 20u)
                   | ((rn & 15u) << 16u) | ((rt & 15u) << 12u)
                   | ((sh & 31u) << 7u) | (rm & 15u);
        emit32(ctx, w);
        return true;
    }
}

/* ---- VFPv3-D16 encoders ---- */

static void vfp_split(bool is64, uint32_t reg, uint32_t *out_hi, uint32_t *out_lo) {
    if (is64) {
        *out_hi = (reg >> 4u) & 1u;
        *out_lo = reg & 15u;
    } else {
        *out_hi = reg & 1u;
        *out_lo = (reg >> 1u) & 15u;
    }
}

static void emit_vldst(Arm32EncCtx *ctx, bool is_load, bool is64,
                       uint32_t vreg, uint32_t rn, int32_t disp) {
    uint32_t d_bit = 0u, vd = 0u;
    vfp_split(is64, vreg, &d_bit, &vd);
    uint32_t u_bit = (disp >= 0) ? 1u : 0u;
    uint32_t abs_d = (disp >= 0) ? (uint32_t)disp : (uint32_t)(-(int64_t)disp);
    uint32_t imm8  = (abs_d >> 2u) & 0xFFu;
    uint32_t l_bit = is_load ? 1u : 0u;
    uint32_t w = 0xED000A00u | (u_bit << 23u) | (d_bit << 22u) | (l_bit << 20u)
               | ((rn & 15u) << 16u) | (vd << 12u) | (is64 ? 0x100u : 0u) | imm8;
    emit32(ctx, w);
}

static void emit_vmov_f(Arm32EncCtx *ctx, uint32_t cc, bool is64, uint32_t vd_reg, uint32_t vm_reg) {
    uint32_t d_bit = 0u, vd = 0u, m_bit = 0u, vm = 0u;
    vfp_split(is64, vd_reg, &d_bit, &vd);
    vfp_split(is64, vm_reg, &m_bit, &vm);
    uint32_t w = (cc << 28u) | 0x0EB00A40u | (d_bit << 22u) | (vd << 12u)
               | (is64 ? 0x100u : 0u) | (m_bit << 5u) | vm;
    emit32(ctx, w);
}

static void emit_vmov_gs(Arm32EncCtx *ctx, bool is_s2g, uint32_t sreg, uint32_t rt) {
    uint32_t n_bit = 0u, vn = 0u;
    vfp_split(false, sreg, &n_bit, &vn);
    uint32_t w = 0xEE000A10u | (is_s2g ? (1u << 20u) : 0u)
               | (vn << 16u) | ((rt & 15u) << 12u) | (n_bit << 7u);
    emit32(ctx, w);
}

static void emit_vmov_gd(Arm32EncCtx *ctx, bool is_d2g, uint32_t dreg, uint32_t rt, uint32_t rt2) {
    uint32_t m_bit = 0u, vm = 0u;
    vfp_split(true, dreg, &m_bit, &vm);
    uint32_t w = 0xEC400B10u | (is_d2g ? (1u << 20u) : 0u)
               | ((rt2 & 15u) << 16u) | ((rt & 15u) << 12u) | (m_bit << 5u) | vm;
    emit32(ctx, w);
}

static void emit_vfp_binop(Arm32EncCtx *ctx, uint32_t base, bool is64,
                           uint32_t vd_reg, uint32_t vn_reg, uint32_t vm_reg) {
    uint32_t d_bit = 0u, vd = 0u, n_bit = 0u, vn = 0u, m_bit = 0u, vm = 0u;
    vfp_split(is64, vd_reg, &d_bit, &vd);
    vfp_split(is64, vn_reg, &n_bit, &vn);
    vfp_split(is64, vm_reg, &m_bit, &vm);
    uint32_t w = base | (d_bit << 22u) | (vn << 16u) | (vd << 12u)
               | (is64 ? 0x100u : 0u) | (n_bit << 7u) | (m_bit << 5u) | vm;
    emit32(ctx, w);
}

static void emit_vfp_unop(Arm32EncCtx *ctx, uint32_t base, bool is64,
                          uint32_t vd_reg, uint32_t vm_reg) {
    uint32_t d_bit = 0u, vd = 0u, m_bit = 0u, vm = 0u;
    vfp_split(is64, vd_reg, &d_bit, &vd);
    vfp_split(is64, vm_reg, &m_bit, &vm);
    uint32_t w = base | (d_bit << 22u) | (vd << 12u)
               | (is64 ? 0x100u : 0u) | (m_bit << 5u) | vm;
    emit32(ctx, w);
}

static void emit_vcmp(Arm32EncCtx *ctx, bool is64, uint32_t vd_reg, uint32_t vm_reg) {
    emit_vfp_unop(ctx, 0xEEB40A40u, is64, vd_reg, vm_reg);
}

/* =========================================================================
 * Per-Function Inline Literal Pool (ARMv4T / ARMv5TE / ARMv6)
 * ========================================================================= */

static uint32_t add_lit_entry(Arm32EncCtx *ctx, const Arm32LitEntry *e) {
    for (uint32_t i = 0u; i < ctx->lit_ent_len; ++i) {
        const Arm32LitEntry *cur = &ctx->lit_ents[i];
        if (cur->kind != e->kind) continue;
        if (e->kind == ARM32_LIT_CONST && cur->val == e->val) return i;
        if (e->kind == ARM32_LIT_SYM && cur->sym_idx == e->sym_idx && cur->addend == e->addend) return i;
    }
    if (ctx->lit_ent_len == ctx->lit_ent_cap) {
        uint32_t nc = ctx->lit_ent_cap ? ctx->lit_ent_cap * 2u : 32u;
        Arm32LitEntry *ne = (Arm32LitEntry *)realloc(ctx->lit_ents, (size_t)nc * sizeof(Arm32LitEntry));
        if (!ne) abort();
        ctx->lit_ents    = ne;
        ctx->lit_ent_cap = nc;
    }
    uint32_t idx = ctx->lit_ent_len++;
    ctx->lit_ents[idx] = *e;
    return idx;
}

static void emit_ldr_lit(Arm32EncCtx *ctx, uint32_t rt, const Arm32LitEntry *e) {
    uint64_t pos = cur_pos(ctx);
    if (ctx->lit_ref_len == 0u) {
        ctx->lit_first_pos = pos;
    }
    uint32_t ent_idx = add_lit_entry(ctx, e);
    if (ctx->lit_ref_len == ctx->lit_ref_cap) {
        uint32_t nc = ctx->lit_ref_cap ? ctx->lit_ref_cap * 2u : 32u;
        Arm32LitRef *nr = (Arm32LitRef *)realloc(ctx->lit_refs, (size_t)nc * sizeof(Arm32LitRef));
        if (!nr) abort();
        ctx->lit_refs    = nr;
        ctx->lit_ref_cap = nc;
    }
    Arm32LitRef *rf = &ctx->lit_refs[ctx->lit_ref_len++];
    rf->ldr_pos = pos;
    rf->rt      = rt & 15u;
    rf->ent_idx = ent_idx;
    emit32(ctx, 0xE59F0000u | ((rt & 15u) << 12u)); /* ldr rt, [pc, #0] placeholder */
}

static void emit_ldr_lit_const(Arm32EncCtx *ctx, uint32_t rt, uint32_t val) {
    Arm32LitEntry e;
    memset(&e, 0, sizeof(e));
    e.kind = ARM32_LIT_CONST;
    e.val  = val;
    emit_ldr_lit(ctx, rt, &e);
}

static void emit_ldr_lit_sym(Arm32EncCtx *ctx, uint32_t rt, uint32_t sym_idx, int64_t addend) {
    Arm32LitEntry e;
    memset(&e, 0, sizeof(e));
    e.kind    = ARM32_LIT_SYM;
    e.sym_idx = sym_idx;
    e.addend  = addend;
    emit_ldr_lit(ctx, rt, &e);
}

static void flush_litpool(Arm32EncCtx *ctx, bool after_uncond) {
    if (ctx->lit_ref_len == 0u) return;
    uint64_t b_skip_pos = 0u;
    if (!after_uncond) {
        b_skip_pos = cur_pos(ctx);
        emit32(ctx, arm_b_delta(ARM_CC_AL, 8));
    }
    for (uint32_t i = 0u; i < ctx->lit_ent_len; ++i) {
        Arm32LitEntry *e = &ctx->lit_ents[i];
        e->emitted_pos = cur_pos(ctx);
        if (e->kind == ARM32_LIT_CONST) {
            emit32(ctx, e->val);
        } else {
            emit32(ctx, 0u);
            pir_obj_add_reloc(ctx->obj, ctx->cur_sec, e->emitted_pos,
                              e->sym_idx, PIR_REL_ABS32, e->addend);
        }
    }
    for (uint32_t i = 0u; i < ctx->lit_ref_len; ++i) {
        const Arm32LitRef *rf = &ctx->lit_refs[i];
        uint64_t target_pos = ctx->lit_ents[rf->ent_idx].emitted_pos;
        uint64_t pc = rf->ldr_pos + 8u;
        if (target_pos < pc || target_pos - pc > 4095u) {
            ctx->lit_err = true;
            continue;
        }
        uint32_t off = (uint32_t)(target_pos - pc);
        pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, rf->ldr_pos,
                             0xE59F0000u | (rf->rt << 12u) | off);
    }
    if (!after_uncond) {
        uint64_t end_pos = cur_pos(ctx);
        pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, b_skip_pos,
                             arm_b_delta(ARM_CC_AL, (int32_t)((int64_t)end_pos - (int64_t)b_skip_pos)));
    }
    ctx->lit_ent_len   = 0u;
    ctx->lit_ref_len   = 0u;
    ctx->lit_first_pos = 0u;
}

static void maybe_flush_litpool(Arm32EncCtx *ctx, bool after_uncond) {
    if (ctx->lit_ref_len == 0u) return;
    uint64_t worst_end = cur_pos(ctx) + 8u + (uint64_t)ctx->lit_ent_len * 4u;
    uint64_t span = (worst_end > ctx->lit_first_pos) ? (worst_end - ctx->lit_first_pos) : 0u;
    uint64_t limit = after_uncond ? 2000u : 2800u;
    if (span >= limit) {
        flush_litpool(ctx, after_uncond);
    }
}

static void emit_dmb(Arm32EncCtx *ctx) {
    PirArmIsa isa = pir_arm_effective_isa(ctx->target);
    if (isa == PIR_ARM_ISA_V6) {
        emit32(ctx, 0xE3A0C000u); /* mov r12, #0 */
        emit32(ctx, 0xEE07CFBAu); /* mcr p15, 0, r12, c7, c10, 5 */
    } else if (isa == PIR_ARM_ISA_V5TE) {
        emit32(ctx, 0xE3A0C000u); /* mov r12, #0 */
        emit32(ctx, 0xEE07CF9Au); /* mcr p15, 0, r12, c7, c10, 4 */
    } else if (isa == PIR_ARM_ISA_V4T) {
        emit32(ctx, 0xE1A00000u); /* mov r0, r0 (nop) */
    } else {
        emit32(ctx, 0xF57FF05Bu); /* dmb ish */
    }
}

/* =========================================================================
 * Multi-Instruction Materialization & Helper Sequences
 * ========================================================================= */

static void emit_li32(Arm32EncCtx *ctx, MPReg dst, uint32_t val) {
    uint32_t d = gp_num(dst);
    uint32_t imm12 = 0u;
    if (arm32_encode_imm12(val, &imm12)) {
        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, d, imm12));
        return;
    }
    if (arm32_encode_imm12(~val, &imm12)) {
        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_MVN, 0u, 0u, d, imm12));
        return;
    }
    if (pir_arm_has_movw_movt(ctx->target)) {
        uint16_t lo = (uint16_t)(val & 0xFFFFu);
        uint16_t hi = (uint16_t)((val >> 16u) & 0xFFFFu);
        emit32(ctx, arm_movw(ARM_CC_AL, d, lo));
        if (hi != 0u) {
            emit32(ctx, arm_movt(ARM_CC_AL, d, hi));
        }
        return;
    }
    uint32_t a = 0u, b = 0u, ea = 0u, eb = 0u;
    if (arm32_split_imm12_pair(val, &a, &b) &&
        arm32_encode_imm12(a, &ea) && arm32_encode_imm12(b, &eb)) {
        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, d, ea));
        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_ORR, 0u, d, d, eb));
        return;
    }
    if (arm32_split_imm12_pair(~val, &a, &b) &&
        arm32_encode_imm12(a, &ea) && arm32_encode_imm12(b, &eb)) {
        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_MVN, 0u, 0u, d, ea));
        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_BIC, 0u, d, d, eb));
        return;
    }
    emit_ldr_lit_const(ctx, d, val);
}

static void emit_cmp_imm32(Arm32EncCtx *ctx, MPReg lhs, uint32_t imm) {
    uint32_t rn = gp_num(lhs);
    uint32_t imm12 = 0u;
    if (arm32_encode_imm12(imm, &imm12)) {
        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMP, 1u, rn, 0u, imm12));
    } else if (imm != 0u && arm32_encode_imm12(0u - imm, &imm12)) {
        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMN, 1u, rn, 0u, imm12));
    } else {
        MPReg tmp = pick_tmp(lhs, lhs);
        emit_li32(ctx, tmp, imm);
        emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_CMP, 1u, rn, 0u, gp_num(tmp), 0u, 0u));
    }
}

static void emit_add_imm32(Arm32EncCtx *ctx, MPReg dst, MPReg src, int64_t imm) {
    uint32_t d = gp_num(dst), s = gp_num(src);
    int32_t s32 = (int32_t)imm;
    if (s32 == 0) {
        if (dst != src) emit32(ctx, arm_mov_reg(ARM_CC_AL, 0u, d, s));
        return;
    }
    uint32_t imm12 = 0u;
    if (s32 > 0 && arm32_encode_imm12((uint32_t)s32, &imm12)) {
        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_ADD, 0u, s, d, imm12));
        return;
    }
    if (s32 < 0) {
        uint32_t mag = (uint32_t)(-(int64_t)s32);
        if (arm32_encode_imm12(mag, &imm12)) {
            emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_SUB, 0u, s, d, imm12));
            return;
        }
    }
    if (dst != src && dst != T2_SP) {
        emit_li32(ctx, dst, (uint32_t)s32);
        emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADD, 0u, s, d, d, 0u, 0u));
        return;
    }
    MPReg tmp = pick_tmp(dst, src);
    emit_li32(ctx, tmp, (uint32_t)s32);
    emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADD, 0u, s, d, gp_num(tmp), 0u, 0u));
}

/* Emit comparison for a conditional branch MIR instruction, returning condition in *out_cc. */
static void arm32_emit_cond_cmp(Arm32EncCtx *ctx, const MInst *ins, MCond *out_cc) {
    switch ((unsigned)ins->op) {
        case MI_T2_BC:
            *out_cc = ins->ops[2].u.cond;
            if (ins->aux_id == 1u && ins->op_count == 6u) {
                uint32_t hi_rn = gp_num(ins->ops[4].u.preg);
                if (ins->ops[5].kind == MOP_IMM) {
                    uint32_t hi_imm = (uint32_t)ins->ops[5].u.imm;
                    uint32_t imm12 = 0u;
                    if (arm32_encode_imm12(hi_imm, &imm12)) {
                        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMP, 1u, hi_rn, 0u, imm12));
                    } else if (hi_imm != 0u && arm32_encode_imm12(0u - hi_imm, &imm12)) {
                        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMN, 1u, hi_rn, 0u, imm12));
                    } else {
                        MPReg tmp = pick_tmp(ins->ops[4].u.preg, ins->ops[0].u.preg);
                        emit_li32(ctx, tmp, hi_imm);
                        emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_CMP, 1u, hi_rn, 0u, gp_num(tmp), 0u, 0u));
                    }
                } else {
                    emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_CMP, 1u,
                                           hi_rn, 0u,
                                           gp_num(ins->ops[5].u.preg), 0u, 0u));
                }
                uint32_t lo_rn = gp_num(ins->ops[0].u.preg);
                if (ins->ops[1].kind == MOP_IMM) {
                    uint32_t lo_imm = (uint32_t)ins->ops[1].u.imm;
                    uint32_t imm12 = 0u;
                    if (arm32_encode_imm12(lo_imm, &imm12)) {
                        emit32(ctx, arm_dp_imm(ARM_CC_EQ, ARM_DP_CMP, 1u, lo_rn, 0u, imm12));
                    } else if (lo_imm != 0u && arm32_encode_imm12(0u - lo_imm, &imm12)) {
                        emit32(ctx, arm_dp_imm(ARM_CC_EQ, ARM_DP_CMN, 1u, lo_rn, 0u, imm12));
                    } else {
                        MPReg tmp = pick_tmp(ins->ops[0].u.preg, ins->ops[4].u.preg);
                        emit_li32(ctx, tmp, lo_imm);
                        emit32(ctx, arm_dp_reg(ARM_CC_EQ, ARM_DP_CMP, 1u, lo_rn, 0u, gp_num(tmp), 0u, 0u));
                    }
                } else {
                    emit32(ctx, arm_dp_reg(ARM_CC_EQ, ARM_DP_CMP, 1u, lo_rn, 0u,
                                           gp_num(ins->ops[1].u.preg), 0u, 0u));
                }
            } else if (ins->aux_id == 2u && ins->op_count == 6u) {
                uint32_t lo_rn = gp_num(ins->ops[0].u.preg);
                if (ins->ops[1].kind == MOP_IMM) {
                    uint32_t lo_imm = (uint32_t)ins->ops[1].u.imm;
                    uint32_t imm12 = 0u;
                    if (arm32_encode_imm12(lo_imm, &imm12)) {
                        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMP, 1u, lo_rn, 0u, imm12));
                    } else if (lo_imm != 0u && arm32_encode_imm12(0u - lo_imm, &imm12)) {
                        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMN, 1u, lo_rn, 0u, imm12));
                    } else {
                        MPReg tmp = pick_tmp(ins->ops[0].u.preg, ins->ops[4].u.preg);
                        emit_li32(ctx, tmp, lo_imm);
                        emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_CMP, 1u, lo_rn, 0u, gp_num(tmp), 0u, 0u));
                    }
                } else {
                    emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_CMP, 1u,
                                           lo_rn, 0u,
                                           gp_num(ins->ops[1].u.preg), 0u, 0u));
                }
                uint32_t hi_rn = gp_num(ins->ops[4].u.preg);
                if (ins->ops[5].kind == MOP_IMM) {
                    uint32_t hi_imm = (uint32_t)ins->ops[5].u.imm;
                    uint32_t imm12 = 0u;
                    if (arm32_encode_imm12(hi_imm, &imm12)) {
                        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_SBC, 1u, hi_rn, 12u, imm12));
                    } else {
                        MPReg tmp = pick_tmp(ins->ops[4].u.preg, ins->ops[4].u.preg);
                        emit_li32(ctx, tmp, hi_imm);
                        emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_SBC, 1u, hi_rn, 12u, gp_num(tmp), 0u, 0u));
                    }
                } else {
                    emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_SBC, 1u, hi_rn, 12u,
                                           gp_num(ins->ops[5].u.preg), 0u, 0u));
                }
            } else {
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_CMP, 1u,
                                       gp_num(ins->ops[0].u.preg), 0u,
                                       gp_num(ins->ops[1].u.preg), 0u, 0u));
            }
            return;

        case MI_T2_BCI:
            *out_cc = ins->ops[2].u.cond;
            emit_cmp_imm32(ctx, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm);
            return;

        case MI_T2_FBC:
            *out_cc = ins->ops[2].u.cond;
            if (ins->width == 8u) {
                emit_vcmp(ctx, true, d_num(ins->ops[0].u.preg), d_num(ins->ops[1].u.preg));
            } else {
                emit_vcmp(ctx, false, s_lo(ins->ops[0].u.preg), s_lo(ins->ops[1].u.preg));
            }
            emit32(ctx, 0xEEF1FA10u); /* vmrs APSR_nzcv, FPSCR */
            return;

        case MI_T2_TST_BR: {
            MPReg lhs = ins->ops[0].u.preg;
            uint32_t rn = gp_num(lhs);
            *out_cc = ins->ops[2].u.cond;
            if (ins->ops[1].kind == MOP_IMM) {
                uint32_t imm = (uint32_t)ins->ops[1].u.imm;
                uint32_t imm12 = 0u;
                if (arm32_encode_imm12(imm, &imm12)) {
                    emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_TST, 1u, rn, 0u, imm12));
                } else {
                    MPReg tmp = pick_tmp(lhs, lhs);
                    emit_li32(ctx, tmp, imm);
                    emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_TST, 1u, rn, 0u, gp_num(tmp), 0u, 0u));
                }
            } else {
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_TST, 1u, rn, 0u,
                                       gp_num(ins->ops[1].u.preg), 0u, 0u));
            }
            return;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z:
            *out_cc = (ins->op == MI_T2_BR_NZ) ? MCOND_NE : MCOND_EQ;
            emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMP, 1u, gp_num(ins->ops[0].u.preg), 0u, 0u));
            return;

        default:
            *out_cc = MCOND_EQ;
            return;
    }
}

/* =========================================================================
 * Main MIR Instruction Encoder
 * ========================================================================= */

static bool encode_inst(Arm32EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_T2_LI:
            emit_li32(ctx, ins->ops[0].u.preg, (uint32_t)ins->ops[1].u.imm);
            return true;

        case MI_T2_MOV: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) emit32(ctx, arm_mov_reg(ARM_CC_AL, 0u, gp_num(d), gp_num(s)));
            return true;
        }

        case MI_T2_SYM_ADDR: {
            MPReg rd = ins->ops[0].u.preg;
            uint32_t d = gp_num(rd);
            const char *sname = ins->ops[1].u.sym.name;
            int64_t off = ins->ops[1].u.sym.offset;
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, sname, false);

            if (ins->ops[1].u.sym.is_tls && pir_target_has_native_tls(ctx->target)) {
                MPReg tp = pick_tmp(rd, T2_SP);
                uint32_t tp_r = gp_num(tp);
                emit32(ctx, 0xEE1D0F70u | (tp_r << 12u)); /* mrc p15, 0, tp, c13, c0, 3 */
                emit32(ctx, 0xE59F0000u | (d << 12u));    /* ldr d, [pc, #0] (reads +8) */
                emit32(ctx, 0xEA000000u);                 /* b +8 (skips .word) */
                uint64_t wpos = cur_pos(ctx);
                emit32(ctx, 0u);                          /* .word sym(TPOFF) */
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, wpos, sym, R_ARM_TLS_LE32, 0);
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADD, 0u, tp_r, d, d, 0u, 0u));
                if (off != 0) emit_add_imm32(ctx, rd, rd, off);
                return true;
            }

            if (!pir_arm_has_movw_movt(ctx->target)) {
                emit_ldr_lit_sym(ctx, d, sym, off);
                return true;
            }

            /* ARM ELF32 SHT_REL R_ARM_MOVW_ABS_NC / R_ARM_MOVT_ABS take a signed 16-bit
             * implicit addend in the instruction's imm16 field. For offsets outside
             * [-32768, 32767], emit addend 0 and fold with emit_add_imm32. */
            uint16_t imm_add = 0u;
            int64_t  rem_off = 0;
            if (off >= -32768 && off <= 32767) {
                imm_add = (uint16_t)(int16_t)off;
            } else {
                rem_off = off;
            }
            uint64_t p_lo = cur_pos(ctx);
            emit32(ctx, arm_movw(ARM_CC_AL, d, imm_add));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p_lo, sym, R_ARM_MOVW_ABS_NC, 0);
            uint64_t p_hi = cur_pos(ctx);
            emit32(ctx, arm_movt(ARM_CC_AL, d, imm_add));
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p_hi, sym, R_ARM_MOVT_ABS, 0);
            if (rem_off != 0) emit_add_imm32(ctx, rd, rd, rem_off);
            return true;
        }

        case MI_T2_LD: {
            MPReg dst = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            int64_t lim = (ins->width == 2u || (ins->width == 1u && ins->is_signed)) ? 255 : 4095;
            if (disp >= -lim && disp <= lim) {
                emit_ldst_imm(ctx, true, ins->width, ins->is_signed,
                              gp_num(dst), gp_num(base), disp, false);
            } else if (dst != base) {
                emit_add_imm32(ctx, dst, base, disp);
                emit_ldst_imm(ctx, true, ins->width, ins->is_signed,
                              gp_num(dst), gp_num(dst), 0, false);
            } else {
                MPReg tmp = pick_tmp(dst, base);
                emit_add_imm32(ctx, tmp, base, disp);
                emit_ldst_imm(ctx, true, ins->width, ins->is_signed,
                              gp_num(dst), gp_num(tmp), 0, false);
            }
            return true;
        }

        case MI_T2_ST: {
            MPReg src = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            int64_t lim = (ins->width == 2u) ? 255 : 4095;
            if (disp >= -lim && disp <= lim) {
                emit_ldst_imm(ctx, false, ins->width, false,
                              gp_num(src), gp_num(base), disp, false);
            } else {
                MPReg tmp = pick_tmp(src, base);
                emit_add_imm32(ctx, tmp, base, disp);
                emit_ldst_imm(ctx, false, ins->width, false,
                              gp_num(src), gp_num(tmp), 0, false);
            }
            return true;
        }

        case MI_T2_LD_IDX:
            return emit_ldst_reg(ctx, true, ins->width, ins->is_signed,
                                 gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                                 gp_num(ins->ops[2].u.preg), (uint32_t)ins->ops[3].u.imm, false);

        case MI_T2_ST_IDX:
            return emit_ldst_reg(ctx, false, ins->width, false,
                                 gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                                 gp_num(ins->ops[2].u.preg), (uint32_t)ins->ops[3].u.imm, false);

        case MI_T2_PUSH:
            emit_push_mask(ctx, (uint32_t)ins->ops[0].u.imm);
            return true;

        case MI_T2_POP:
            emit_pop_mask(ctx, (uint32_t)ins->ops[0].u.imm);
            if (((uint32_t)ins->ops[0].u.imm & (1u << 15u)) != 0u) {
                maybe_flush_litpool(ctx, true);
            }
            return true;

        case MI_T2_VPUSH:
        case MI_T2_VPOP: {
            uint32_t first = (uint32_t)ins->ops[0].u.imm;
            uint32_t cnt   = (uint32_t)ins->ops[1].u.imm;
            if (cnt == 0u) return true;
            uint32_t d_bit = (first >> 4u) & 1u;
            uint32_t vd    = first & 15u;
            uint32_t base  = (ins->op == MI_T2_VPUSH) ? 0xED2D0B00u : 0xECBD0B00u;
            emit32(ctx, base | (d_bit << 22u) | (vd << 12u) | ((cnt * 2u) & 0xFFu));
            return true;
        }

        case MI_T2_ADJ_SP:
            emit_add_imm32(ctx, T2_SP, T2_SP, ins->ops[0].u.imm);
            return true;

        case MI_T2_ADD: {
            if (ins->aux_id == 6u && ins->op_count == 6u) {
                uint32_t dlo = gp_num(ins->ops[0].u.preg), dhi = gp_num(ins->ops[1].u.preg);
                uint32_t alo = gp_num(ins->ops[2].u.preg), blo = gp_num(ins->ops[3].u.preg);
                uint32_t ahi = gp_num(ins->ops[4].u.preg);
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADD, 1u, alo, dlo, blo, 0u, 0u));
                if (ins->ops[5].kind == MOP_IMM) {
                    uint32_t imm = (uint32_t)ins->ops[5].u.imm;
                    uint32_t imm12 = 0u;
                    if (arm32_encode_imm12(imm, &imm12)) {
                        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_ADC, 0u, ahi, dhi, imm12));
                    } else {
                        MPReg tmp = pick_tmp(ins->ops[4].u.preg, ins->ops[1].u.preg);
                        emit_li32(ctx, tmp, imm);
                        emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADC, 0u, ahi, dhi,
                                               gp_num(tmp), 0u, 0u));
                    }
                } else {
                    emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADC, 0u, ahi, dhi,
                                           gp_num(ins->ops[5].u.preg), 0u, 0u));
                }
                return true;
            }
            uint32_t sh_t = 0u;
            uint32_t sh_a = (arm32_shift_type(ins->aux_id, &sh_t) && ins->aux_width > 0u)
                            ? (uint32_t)ins->aux_width : 0u;
            emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADD, 0u,
                                   gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg),
                                   gp_num(ins->ops[2].u.preg), sh_a ? sh_t : 0u, sh_a));
            return true;
        }

        case MI_T2_ADDI: {
            if (ins->aux_id == 1u) {
                MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
                uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                uint32_t imm12 = 0u;
                if (arm32_encode_imm12(imm, &imm12)) {
                    emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_RSB, 0u, gp_num(s), gp_num(d), imm12));
                } else {
                    MPReg tmp = pick_tmp(d, s);
                    emit_li32(ctx, tmp, imm);
                    emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_SUB, 0u,
                                           gp_num(tmp), gp_num(d), gp_num(s), 0u, 0u));
                }
                return true;
            }
            emit_add_imm32(ctx, ins->ops[0].u.preg, ins->ops[1].u.preg, ins->ops[2].u.imm);
            return true;
        }

        case MI_T2_SUB: {
            if (ins->aux_id == 6u && ins->op_count == 6u) {
                uint32_t dlo = gp_num(ins->ops[0].u.preg), dhi = gp_num(ins->ops[1].u.preg);
                uint32_t alo = gp_num(ins->ops[2].u.preg), blo = gp_num(ins->ops[3].u.preg);
                uint32_t ahi = gp_num(ins->ops[4].u.preg);
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_SUB, 1u, alo, dlo, blo, 0u, 0u));
                if (ins->ops[5].kind == MOP_IMM) {
                    uint32_t imm = (uint32_t)ins->ops[5].u.imm;
                    uint32_t imm12 = 0u;
                    if (arm32_encode_imm12(imm, &imm12)) {
                        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_SBC, 0u, ahi, dhi, imm12));
                    } else {
                        MPReg tmp = pick_tmp(ins->ops[4].u.preg, ins->ops[1].u.preg);
                        emit_li32(ctx, tmp, imm);
                        emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_SBC, 0u, ahi, dhi,
                                               gp_num(tmp), 0u, 0u));
                    }
                } else {
                    emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_SBC, 0u, ahi, dhi,
                                           gp_num(ins->ops[5].u.preg), 0u, 0u));
                }
                return true;
            }
            if (ins->aux_id == 7u && ins->aux_width > 0u) {
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_RSB, 0u,
                                       gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg),
                                       gp_num(ins->ops[2].u.preg), ARM_SH_LSL, ins->aux_width));
                return true;
            }
            uint32_t sh_t = 0u;
            uint32_t sh_a = (arm32_shift_type(ins->aux_id, &sh_t) && ins->aux_width > 0u)
                            ? (uint32_t)ins->aux_width : 0u;
            emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_SUB, 0u,
                                   gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg),
                                   gp_num(ins->ops[2].u.preg), sh_a ? sh_t : 0u, sh_a));
            return true;
        }

        case MI_T2_NEG:
            emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_RSB, 0u,
                                   gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg), 0u));
            return true;

        case MI_T2_MUL: {
            MPReg rd = ins->ops[0].u.preg, rn = ins->ops[1].u.preg, rm = ins->ops[2].u.preg;
            if (ins->aux_id == 1u) {
                emit32(ctx, arm_smmul(gp_num(rd), gp_num(rn), gp_num(rm)));
            } else {
                if (!pir_arm_has_sxt_uxt(ctx->target) && rd == rn) {
                    if (rd != rm) {
                        MPReg sw = rn; rn = rm; rm = sw;
                    } else {
                        MPReg tmp = pick_tmp(rd, rd);
                        emit32(ctx, arm_mov_reg(ARM_CC_AL, 0u, gp_num(tmp), gp_num(rn)));
                        rn = tmp;
                    }
                }
                emit32(ctx, arm_mul(gp_num(rd), gp_num(rn), gp_num(rm)));
            }
            return true;
        }

        case MI_T2_MLA: {
            MPReg rd = ins->ops[0].u.preg, rn = ins->ops[1].u.preg;
            MPReg rm = ins->ops[2].u.preg, ra = ins->ops[3].u.preg;
            if (ins->aux_id == 1u) {
                emit32(ctx, arm_smlabb(gp_num(rd), gp_num(rn), gp_num(rm), gp_num(ra)));
            } else {
                if (!pir_arm_has_sxt_uxt(ctx->target) && rd == rn) {
                    if (rd != rm) {
                        MPReg sw = rn; rn = rm; rm = sw;
                    } else {
                        MPReg tmp = pick_tmp(rd, ra);
                        emit32(ctx, arm_mov_reg(ARM_CC_AL, 0u, gp_num(tmp), gp_num(rn)));
                        rn = tmp;
                    }
                }
                emit32(ctx, arm_mla(gp_num(rd), gp_num(rn), gp_num(rm), gp_num(ra)));
            }
            return true;
        }

        case MI_T2_MLS:
            emit32(ctx, arm_mls(gp_num(ins->ops[0].u.preg),
                                gp_num(ins->ops[1].u.preg),
                                gp_num(ins->ops[2].u.preg),
                                gp_num(ins->ops[3].u.preg)));
            return true;

        case MI_T2_MUL_WIDE: {
            MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
            MPReg lhs = ins->ops[2].u.preg, rhs = ins->ops[3].u.preg;
            MPReg real_dlo = (dlo == dhi) ? pick_tmp(dhi, lhs) : dlo;
            if (!pir_arm_has_sxt_uxt(ctx->target) && (lhs == real_dlo || lhs == dhi)) {
                if (rhs != real_dlo && rhs != dhi) {
                    MPReg sw = lhs; lhs = rhs; rhs = sw;
                } else {
                    MPReg tmp = pick_tmp(real_dlo, dhi);
                    emit32(ctx, arm_mov_reg(ARM_CC_AL, 0u, gp_num(tmp), gp_num(lhs)));
                    lhs = tmp;
                }
            }
            emit32(ctx, arm_mull(ins->is_signed, gp_num(real_dlo), gp_num(dhi),
                                 gp_num(lhs), gp_num(rhs)));
            return true;
        }

        case MI_T2_DIV:
            emit32(ctx, arm_div(ins->is_signed, gp_num(ins->ops[0].u.preg),
                                gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg)));
            return true;

        case MI_T2_AND:
        case MI_T2_OR:
        case MI_T2_XOR: {
            uint32_t dp_op = (ins->op == MI_T2_AND && ins->aux_lane2 == 1u) ? ARM_DP_BIC
                           : (ins->op == MI_T2_AND) ? ARM_DP_AND
                           : (ins->op == MI_T2_OR)  ? ARM_DP_ORR : ARM_DP_EOR;
            uint32_t sh_t = 0u;
            uint32_t sh_a = (arm32_shift_type(ins->aux_id, &sh_t) && ins->aux_width > 0u)
                            ? (uint32_t)ins->aux_width : 0u;
            emit32(ctx, arm_dp_reg(ARM_CC_AL, dp_op, 0u,
                                   gp_num(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg),
                                   gp_num(ins->ops[2].u.preg), sh_a ? sh_t : 0u, sh_a));
            return true;
        }

        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t dn = gp_num(d), sn = gp_num(s);
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            uint32_t imm12 = 0u;
            if (ins->op == MI_T2_ANDI) {
                if (imm == 0xFFu && pir_arm_has_sxt_uxt(ctx->target)) {
                    emit32(ctx, arm_ext(1u, false, dn, sn));
                    return true;
                }
                if (imm == 0xFFFFu) {
                    if (pir_arm_has_sxt_uxt(ctx->target)) {
                        emit32(ctx, arm_ext(2u, false, dn, sn));
                    } else {
                        emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, dn, sn, ARM_SH_LSL, 16u));
                        emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, dn, dn, ARM_SH_LSR, 16u));
                    }
                    return true;
                }
                if (arm32_encode_imm12(imm, &imm12)) {
                    emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_AND, 0u, sn, dn, imm12));
                    return true;
                }
                if (arm32_encode_imm12(~imm, &imm12)) {
                    emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_BIC, 0u, sn, dn, imm12));
                    return true;
                }
                if (pir_arm_has_ubfx(ctx->target) && imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u) {
                    uint32_t w = 0u, t = imm;
                    while (t != 0u) { w++; t >>= 1u; }
                    emit32(ctx, arm_ubfx(dn, sn, 0u, w));
                    return true;
                }
            }
            if (ins->op == MI_T2_XORI && imm == 0xFFFFFFFFu) {
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_MVN, 0u, 0u, dn, sn, 0u, 0u));
                return true;
            }
            uint32_t dp_op = (ins->op == MI_T2_ANDI) ? ARM_DP_AND
                           : (ins->op == MI_T2_ORI)  ? ARM_DP_ORR : ARM_DP_EOR;
            if (arm32_encode_imm12(imm, &imm12)) {
                emit32(ctx, arm_dp_imm(ARM_CC_AL, dp_op, 0u, sn, dn, imm12));
            } else {
                MPReg tmp = pick_tmp(d, s);
                emit_li32(ctx, tmp, imm);
                emit32(ctx, arm_dp_reg(ARM_CC_AL, dp_op, 0u, sn, dn, gp_num(tmp), 0u, 0u));
            }
            return true;
        }

        case MI_T2_SHL:
            emit32(ctx, arm_shift_reg(ARM_CC_AL, 0u, gp_num(ins->ops[0].u.preg),
                                      gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg),
                                      ARM_SH_LSL));
            return true;

        case MI_T2_LSR:
            emit32(ctx, arm_shift_reg(ARM_CC_AL, 0u, gp_num(ins->ops[0].u.preg),
                                      gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg),
                                      (ins->aux_id == 1u) ? ARM_SH_ROR : ARM_SH_LSR));
            return true;

        case MI_T2_ASR:
            emit32(ctx, arm_shift_reg(ARM_CC_AL, 0u, gp_num(ins->ops[0].u.preg),
                                      gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg),
                                      ARM_SH_ASR));
            return true;

        case MI_T2_SHLI:
        case MI_T2_LSRI:
        case MI_T2_ASRI: {
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (sh == 0u) {
                if (d != s) emit32(ctx, arm_mov_reg(ARM_CC_AL, 0u, gp_num(d), gp_num(s)));
            } else {
                uint32_t sh_t = (ins->op == MI_T2_LSRI && ins->aux_id == 1u) ? ARM_SH_ROR
                              : (ins->op == MI_T2_SHLI) ? ARM_SH_LSL
                              : (ins->op == MI_T2_LSRI) ? ARM_SH_LSR : ARM_SH_ASR;
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_MOV, 0u, 0u,
                                       gp_num(d), gp_num(s), sh_t, sh));
            }
            return true;
        }

        case MI_T2_EXT: {
            uint32_t dn = gp_num(ins->ops[0].u.preg), sn = gp_num(ins->ops[1].u.preg);
            if (pir_arm_has_sxt_uxt(ctx->target)) {
                emit32(ctx, arm_ext(ins->width, ins->is_signed, dn, sn));
            } else if (ins->width == 1u && !ins->is_signed) {
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_AND, 0u, sn, dn, 0xFFu));
            } else if (ins->width == 1u && ins->is_signed) {
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, dn, sn, ARM_SH_LSL, 24u));
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, dn, dn, ARM_SH_ASR, 24u));
            } else if (ins->is_signed) {
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, dn, sn, ARM_SH_LSL, 16u));
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, dn, dn, ARM_SH_ASR, 16u));
            } else {
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, dn, sn, ARM_SH_LSL, 16u));
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, dn, dn, ARM_SH_LSR, 16u));
            }
            return true;
        }

        case MI_T2_BITOP: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            uint32_t dn = gp_num(d), sn = gp_num(s);
            if (ins->aux_id == 0u) {
                emit32(ctx, arm_clz(dn, sn));
            } else if (ins->aux_id == 1u) {
                if (pir_arm_has_rbit(ctx->target)) {
                    emit32(ctx, arm_rbit(dn, sn));
                    emit32(ctx, arm_clz(dn, dn));
                } else {
                    uint32_t tn = gp_num(pick_tmp(d, s));
                    emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_RSB, 0u, sn, tn, 0u));
                    emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_AND, 0u, sn, tn, tn, 0u, 0u));
                    emit32(ctx, arm_clz(tn, tn));
                    emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMP, 1u, sn, 0u, 0u));
                    emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_RSB, 0u, tn, dn, 31u));
                    emit32(ctx, arm_dp_imm(ARM_CC_EQ, ARM_DP_MOV, 0u, 0u, dn, 32u));
                }
            } else if (ins->aux_id == 2u) {
                if (ins->width == 2u) {
                    emit32(ctx, arm_rev16(dn, sn));
                    emit32(ctx, arm_ext(2u, false, dn, dn));
                } else {
                    emit32(ctx, arm_rev(dn, sn));
                }
            } else if (ins->aux_id == 3u) {
                emit32(ctx, arm_rbit(dn, sn));
            } else if (ins->aux_id == 5u) {
                uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                emit32(ctx, arm_ubfx(dn, sn, imm & 0xFFu, (imm >> 8u) & 0xFFu));
            } else if (ins->aux_id == 6u) {
                emit32(ctx, arm_usat(dn, (uint32_t)ins->ops[2].u.imm, sn));
            } else if (ins->aux_id == 7u) {
                uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                emit32(ctx, arm_ssat(dn, imm & 0xFFu, sn, (imm >> 8u) & 0xFFu));
            } else {
                static const MPReg CANDS[4] = { T2_R12, T2_R11, T2_R10, T2_R0 };
                MPReg t0 = MREG_NONE, t1 = MREG_NONE;
                for (uint32_t k = 0u; k < 4u; ++k) {
                    if (CANDS[k] != d && CANDS[k] != s) {
                        if (t0 == MREG_NONE) t0 = CANDS[k];
                        else { t1 = CANDS[k]; break; }
                    }
                }
                uint32_t save_mask = 0u;
                if (t0 != T2_R12) save_mask |= (1u << t2_reg_num(t0));
                if (t1 != T2_R12) save_mask |= (1u << t2_reg_num(t1));
                if (save_mask != 0u) emit_push_mask(ctx, save_mask);
                uint32_t a = gp_num(t0), b = gp_num(t1);
                if (d != s) emit32(ctx, arm_mov_reg(ARM_CC_AL, 0u, dn, sn));
                emit_li32(ctx, t0, 0x55555555u);
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_AND, 0u, a, b, dn, ARM_SH_LSR, 1u));
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_SUB, 0u, dn, dn, b, 0u, 0u));
                emit_li32(ctx, t0, 0x33333333u);
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_AND, 0u, dn, b, a, 0u, 0u));
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_AND, 0u, a, dn, dn, ARM_SH_LSR, 2u));
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADD, 0u, dn, dn, b, 0u, 0u));
                emit_li32(ctx, t0, 0x0F0F0F0Fu);
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADD, 0u, dn, dn, dn, ARM_SH_LSR, 4u));
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_AND, 0u, dn, dn, a, 0u, 0u));
                emit_li32(ctx, t0, 0x01010101u);
                emit32(ctx, arm_mul(dn, a, dn));
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, dn, dn, ARM_SH_LSR, 24u));
                if (save_mask != 0u) emit_pop_mask(ctx, save_mask);
            }
            return true;
        }

        case MI_T2_CMP_SET: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            MCond cc = ins->ops[3].u.cond;
            MCond inv = pir_asm_invert_cond(cc);
            emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_CMP, 1u,
                                   gp_num(ins->ops[1].u.preg), 0u,
                                   gp_num(ins->ops[2].u.preg), 0u, 0u));
            emit32(ctx, arm_dp_imm(arm_cond(cc), ARM_DP_MOV, 0u, 0u, d, 1u));
            emit32(ctx, arm_dp_imm(arm_cond(inv), ARM_DP_MOV, 0u, 0u, d, 0u));
            return true;
        }

        case MI_T2_CMPI_SET: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            MCond cc = ins->ops[3].u.cond;
            MCond inv = pir_asm_invert_cond(cc);
            emit_cmp_imm32(ctx, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
            emit32(ctx, arm_dp_imm(arm_cond(cc), ARM_DP_MOV, 0u, 0u, d, 1u));
            emit32(ctx, arm_dp_imm(arm_cond(inv), ARM_DP_MOV, 0u, 0u, d, 0u));
            return true;
        }

        case MI_T2_SELECT: {
            MPReg dr = ins->ops[0].u.preg, tr = ins->ops[2].u.preg, fr = ins->ops[3].u.preg;
            uint32_t d = gp_num(dr), c = gp_num(ins->ops[1].u.preg);
            if (tr == fr) {
                if (dr != tr) emit32(ctx, arm_mov_reg(ARM_CC_AL, 0u, d, gp_num(tr)));
                return true;
            }
            emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMP, 1u, c, 0u, 0u));
            if (dr != tr) emit32(ctx, arm_mov_reg(ARM_CC_NE, 0u, d, gp_num(tr)));
            if (dr != fr) emit32(ctx, arm_mov_reg(ARM_CC_EQ, 0u, d, gp_num(fr)));
            return true;
        }

        case MI_T2_CMP_SELECT: {
            MPReg dr = ins->ops[0].u.preg, lhs = ins->ops[1].u.preg;
            const MOperand *top = &ins->ops[3], *fop = &ins->ops[4];
            MCond cc = (MCond)ins->aux_id;
            MCond inv = pir_asm_invert_cond(cc);
            bool same_arms = (top->kind == fop->kind) &&
                             (top->kind == MOP_IMM ? (top->u.imm == fop->u.imm)
                                                   : (top->u.preg == fop->u.preg));
            if (same_arms) {
                if (top->kind == MOP_IMM) {
                    emit_li32(ctx, dr, (uint32_t)top->u.imm);
                } else if (dr != top->u.preg) {
                    emit32(ctx, arm_mov_reg(ARM_CC_AL, 0u, gp_num(dr), gp_num(top->u.preg)));
                }
                return true;
            }
            if (ins->aux_id2 == 1u) {
                if (ins->ops[2].kind == MOP_IMM) {
                    uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                    uint32_t imm12 = 0u;
                    if (arm32_encode_imm12(imm, &imm12)) {
                        emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_TST, 1u, gp_num(lhs), 0u, imm12));
                    } else {
                        MPReg tmp = pick_tmp(lhs, lhs);
                        emit_li32(ctx, tmp, imm);
                        emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_TST, 1u,
                                               gp_num(lhs), 0u, gp_num(tmp), 0u, 0u));
                    }
                } else {
                    emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_TST, 1u,
                                           gp_num(lhs), 0u, gp_num(ins->ops[2].u.preg), 0u, 0u));
                }
            } else if (ins->ops[2].kind == MOP_IMM) {
                emit_cmp_imm32(ctx, lhs, (uint32_t)ins->ops[2].u.imm);
            } else {
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_CMP, 1u,
                                       gp_num(lhs), 0u, gp_num(ins->ops[2].u.preg), 0u, 0u));
            }
            if (top->kind == MOP_IMM) {
                uint32_t imm = (uint32_t)top->u.imm, imm12 = 0u;
                if (arm32_encode_imm12(imm, &imm12)) {
                    emit32(ctx, arm_dp_imm(arm_cond(cc), ARM_DP_MOV, 0u, 0u, gp_num(dr), imm12));
                } else if (arm32_encode_imm12(~imm, &imm12)) {
                    emit32(ctx, arm_dp_imm(arm_cond(cc), ARM_DP_MVN, 0u, 0u, gp_num(dr), imm12));
                } else {
                    return false;
                }
            } else if (dr != top->u.preg) {
                emit32(ctx, arm_mov_reg(arm_cond(cc), 0u, gp_num(dr), gp_num(top->u.preg)));
            }
            if (fop->kind == MOP_IMM) {
                uint32_t imm = (uint32_t)fop->u.imm, imm12 = 0u;
                if (arm32_encode_imm12(imm, &imm12)) {
                    emit32(ctx, arm_dp_imm(arm_cond(inv), ARM_DP_MOV, 0u, 0u, gp_num(dr), imm12));
                } else if (arm32_encode_imm12(~imm, &imm12)) {
                    emit32(ctx, arm_dp_imm(arm_cond(inv), ARM_DP_MVN, 0u, 0u, gp_num(dr), imm12));
                } else {
                    return false;
                }
            } else if (dr != fop->u.preg) {
                emit32(ctx, arm_mov_reg(arm_cond(inv), 0u, gp_num(dr), gp_num(fop->u.preg)));
            }
            return true;
        }

        case MI_T2_VLD: {
            MPReg dst = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool is64 = (ins->width == 8u);
            uint32_t vr = is64 ? d_num(dst) : s_lo(dst);
            if (disp >= -1020 && disp <= 1020 && (disp & 3) == 0) {
                emit_vldst(ctx, true, is64, vr, gp_num(base), (int32_t)disp);
            } else {
                MPReg tmp = pick_tmp(base, T2_SP);
                emit_push_mask(ctx, 1u << t2_reg_num(tmp));
                emit_add_imm32(ctx, tmp, base, (base == T2_SP) ? (disp + 4) : disp);
                emit_vldst(ctx, true, is64, vr, gp_num(tmp), 0);
                emit_pop_mask(ctx, 1u << t2_reg_num(tmp));
            }
            return true;
        }

        case MI_T2_VST: {
            MPReg src = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            bool is64 = (ins->width == 8u);
            uint32_t vr = is64 ? d_num(src) : s_lo(src);
            if (disp >= -1020 && disp <= 1020 && (disp & 3) == 0) {
                emit_vldst(ctx, false, is64, vr, gp_num(base), (int32_t)disp);
            } else {
                MPReg tmp = pick_tmp(base, T2_SP);
                emit_push_mask(ctx, 1u << t2_reg_num(tmp));
                emit_add_imm32(ctx, tmp, base, (base == T2_SP) ? (disp + 4) : disp);
                emit_vldst(ctx, false, is64, vr, gp_num(tmp), 0);
                emit_pop_mask(ctx, 1u << t2_reg_num(tmp));
            }
            return true;
        }

        case MI_T2_VMOV_F: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) {
                if (ins->width == 8u) emit_vmov_f(ctx, ARM_CC_AL, true, d_num(d), d_num(s));
                else                  emit_vmov_f(ctx, ARM_CC_AL, false, s_lo(d), s_lo(s));
            }
            return true;
        }

        case MI_T2_LOAD_IMM_FP: {
            MPReg d = ins->ops[0].u.preg;
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            if (ins->width == 8u) {
                emit_li32(ctx, T2_R12, (uint32_t)(bits & 0xFFFFFFFFu));
                emit_li32(ctx, T2_R11, (uint32_t)((bits >> 32u) & 0xFFFFFFFFu));
                emit_vmov_gd(ctx, false, d_num(d), 12u, 11u);
            } else {
                emit_li32(ctx, T2_R12, (uint32_t)(bits & 0xFFFFFFFFu));
                emit_vmov_gs(ctx, false, s_lo(d), 12u);
            }
            return true;
        }

        case MI_T2_VMOV_G2S:
            emit_vmov_gs(ctx, false, s_lo(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return true;

        case MI_T2_VMOV_S2G:
            emit_vmov_gs(ctx, true, s_lo(ins->ops[1].u.preg), gp_num(ins->ops[0].u.preg));
            return true;

        case MI_T2_VMOV_G2D:
            emit_vmov_gd(ctx, false, d_num(ins->ops[0].u.preg),
                         gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg));
            return true;

        case MI_T2_VMOV_D2G:
            emit_vmov_gd(ctx, true, d_num(ins->ops[2].u.preg),
                         gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return true;

        case MI_T2_PACK_S2: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (d == b && d != a) {
                emit_vmov_f(ctx, ARM_CC_AL, false, 30u, s_lo(b));
                emit_vmov_f(ctx, ARM_CC_AL, false, s_lo(d), s_lo(a));
                emit_vmov_f(ctx, ARM_CC_AL, false, s_hi(d), 30u);
            } else {
                if (d != a) emit_vmov_f(ctx, ARM_CC_AL, false, s_lo(d), s_lo(a));
                emit_vmov_f(ctx, ARM_CC_AL, false, s_hi(d), s_lo(b));
            }
            return true;
        }

        case MI_T2_UNPACK_S: {
            uint32_t d_s = s_lo(ins->ops[0].u.preg);
            uint32_t s_s = s_lo(ins->ops[1].u.preg) + (uint32_t)(ins->aux_width & 1u);
            if (d_s != s_s) emit_vmov_f(ctx, ARM_CC_AL, false, d_s, s_s);
            return true;
        }

        case MI_T2_FADD:
        case MI_T2_FSUB:
        case MI_T2_FMUL:
        case MI_T2_FDIV: {
            uint32_t base = (ins->op == MI_T2_FADD) ? 0xEE300A00u
                          : (ins->op == MI_T2_FSUB) ? 0xEE300A40u
                          : (ins->op == MI_T2_FMUL) ? 0xEE200A00u : 0xEE800A00u;
            bool is64 = (ins->width == 8u);
            uint32_t vd = is64 ? d_num(ins->ops[0].u.preg) : s_lo(ins->ops[0].u.preg);
            uint32_t vn = is64 ? d_num(ins->ops[1].u.preg) : s_lo(ins->ops[1].u.preg);
            uint32_t vm = is64 ? d_num(ins->ops[2].u.preg) : s_lo(ins->ops[2].u.preg);
            emit_vfp_binop(ctx, base, is64, vd, vn, vm);
            return true;
        }

        case MI_T2_FNEG:
        case MI_T2_FABS:
        case MI_T2_FSQRT: {
            uint32_t base = (ins->op == MI_T2_FNEG) ? 0xEEB10A40u
                          : (ins->op == MI_T2_FABS) ? 0xEEB00AC0u : 0xEEB10AC0u;
            bool is64 = (ins->width == 8u);
            uint32_t vd = is64 ? d_num(ins->ops[0].u.preg) : s_lo(ins->ops[0].u.preg);
            uint32_t vm = is64 ? d_num(ins->ops[1].u.preg) : s_lo(ins->ops[1].u.preg);
            emit_vfp_unop(ctx, base, is64, vd, vm);
            return true;
        }

        case MI_T2_FCVT_F2F: {
            uint32_t d_bit = 0u, vd = 0u, m_bit = 0u, vm = 0u;
            if (ins->width == 8u) {
                /* vcvt.f64.f32 dD, sM */
                vfp_split(true,  d_num(ins->ops[0].u.preg), &d_bit, &vd);
                vfp_split(false, s_lo(ins->ops[1].u.preg),  &m_bit, &vm);
                emit32(ctx, 0xEEB70AC0u | (d_bit << 22u) | (vd << 12u) | (m_bit << 5u) | vm);
            } else {
                /* vcvt.f32.f64 sD, dM */
                vfp_split(false, s_lo(ins->ops[0].u.preg),  &d_bit, &vd);
                vfp_split(true,  d_num(ins->ops[1].u.preg), &m_bit, &vm);
                emit32(ctx, 0xEEB70BC0u | (d_bit << 22u) | (vd << 12u) | (m_bit << 5u) | vm);
            }
            return true;
        }

        case MI_T2_FCVT_I2F: {
            emit_vmov_gs(ctx, false, 30u, gp_num(ins->ops[1].u.preg));
            bool is64 = (ins->width == 8u);
            uint32_t d_bit = 0u, vd = 0u, m_bit = 0u, vm = 0u;
            vfp_split(is64, is64 ? d_num(ins->ops[0].u.preg) : s_lo(ins->ops[0].u.preg), &d_bit, &vd);
            vfp_split(false, 30u, &m_bit, &vm);
            uint32_t w = 0xEEB80A40u | (d_bit << 22u) | (vd << 12u)
                       | (is64 ? 0x100u : 0u) | (ins->is_signed ? 0x80u : 0u)
                       | (m_bit << 5u) | vm;
            emit32(ctx, w);
            return true;
        }

        case MI_T2_FCVT_F2I: {
            bool is64 = (ins->width == 8u);
            uint32_t d_bit = 0u, vd = 0u, m_bit = 0u, vm = 0u;
            vfp_split(false, 30u, &d_bit, &vd);
            vfp_split(is64, is64 ? d_num(ins->ops[1].u.preg) : s_lo(ins->ops[1].u.preg), &m_bit, &vm);
            uint32_t w = 0xEEBC0AC0u | (d_bit << 22u) | (ins->is_signed ? 0x10000u : 0u)
                       | (vd << 12u) | (is64 ? 0x100u : 0u) | (m_bit << 5u) | vm;
            emit32(ctx, w);
            emit_vmov_gs(ctx, true, 30u, gp_num(ins->ops[0].u.preg));
            return true;
        }

        case MI_T2_FCMP_SET: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            if (ins->width == 8u) {
                emit_vcmp(ctx, true, d_num(ins->ops[1].u.preg), d_num(ins->ops[2].u.preg));
            } else {
                emit_vcmp(ctx, false, s_lo(ins->ops[1].u.preg), s_lo(ins->ops[2].u.preg));
            }
            emit32(ctx, 0xEEF1FA10u); /* vmrs APSR_nzcv, FPSCR */
            if (ins->aux_id == 2u) {
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, d, 0u));
                emit32(ctx, arm_dp_imm(ARM_CC_VC, ARM_DP_MOV, 0u, 0u, d, 1u));
                emit32(ctx, arm_dp_imm(ARM_CC_EQ, ARM_DP_MOV, 0u, 0u, d, 0u));
            } else if (ins->aux_id == 1u) {
                MCond cc = ins->ops[3].u.cond;
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, d, 0u));
                emit32(ctx, arm_dp_imm(ARM_CC_VS, ARM_DP_MOV, 0u, 0u, d, 1u));
                emit32(ctx, arm_dp_imm(arm_cond(cc), ARM_DP_MOV, 0u, 0u, d, 1u));
            } else {
                MCond cc = ins->ops[3].u.cond;
                MCond inv = pir_asm_invert_cond(cc);
                emit32(ctx, arm_dp_imm(arm_cond(cc), ARM_DP_MOV, 0u, 0u, d, 1u));
                emit32(ctx, arm_dp_imm(arm_cond(inv), ARM_DP_MOV, 0u, 0u, d, 0u));
            }
            return true;
        }

        case MI_T2_FSELECT: {
            MPReg d = ins->ops[0].u.preg, c = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMP, 1u, gp_num(c), 0u, 0u));
            if (ins->width == 8u) {
                emit_vmov_f(ctx, ARM_CC_NE, true, d_num(d), d_num(tv));
                emit_vmov_f(ctx, ARM_CC_EQ, true, d_num(d), d_num(fv));
            } else {
                emit_vmov_f(ctx, ARM_CC_NE, false, s_lo(d), s_lo(tv));
                emit_vmov_f(ctx, ARM_CC_EQ, false, s_lo(d), s_lo(fv));
            }
            return true;
        }

        case MI_T2_DMB:
            emit_dmb(ctx);
            return true;

        case MI_T2_ATOMIC_LD:
            emit_ldst_imm(ctx, true, ins->width, false,
                          gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), 0, false);
            emit_dmb(ctx);
            return true;

        case MI_T2_ATOMIC_ST:
            emit_dmb(ctx);
            emit_ldst_imm(ctx, false, ins->width, false,
                          gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), 0, false);
            emit_dmb(ctx);
            return true;

        case MI_T2_ATOMIC_RMW: {
            uint32_t d = gp_num(ins->ops[0].u.preg);
            uint32_t p = gp_num(ins->ops[1].u.preg);
            uint32_t v = gp_num(ins->ops[2].u.preg);
            uint32_t t_nv = 12u, t_st = 11u;
            if (!pir_arm_has_ldrex(ctx->target)) {
                /* ARMv4T / ARMv5TE: CPSR IRQ/FIQ-masked critical section */
                emit32(ctx, 0xE10FA000u); /* mrs r10, cpsr */
                emit32(ctx, 0xE38AB0C0u); /* orr r11, r10, #0xC0 */
                emit32(ctx, 0xE121F00Bu); /* msr cpsr_c, r11 */
                emit_ldst_imm(ctx, true, ins->width, false, d, p, 0, false);
                switch ((PirRmwOp)ins->aux_id) {
                    case PIR_RMW_XCHG: emit32(ctx, arm_mov_reg(ARM_CC_AL, 0u, 12u, v)); break;
                    case PIR_RMW_ADD:  emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADD, 0u, d, 12u, v, 0u, 0u)); break;
                    case PIR_RMW_SUB:  emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_SUB, 0u, d, 12u, v, 0u, 0u)); break;
                    case PIR_RMW_AND:  emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_AND, 0u, d, 12u, v, 0u, 0u)); break;
                    case PIR_RMW_OR:   emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ORR, 0u, d, 12u, v, 0u, 0u)); break;
                    case PIR_RMW_XOR:  emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_EOR, 0u, d, 12u, v, 0u, 0u)); break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                emit_ldst_imm(ctx, false, ins->width, false, 12u, p, 0, false);
                emit32(ctx, 0xE121F00Au); /* msr cpsr_c, r10 */
                return true;
            }
            if (!pir_arm_has_ldrex_subword(ctx->target) && ins->width < 4u) {
                /* Base ARMv6: word-aligned 32-bit ldrex/strex for 1B/2B */
                emit_dmb(ctx);
                emit_push_mask(ctx, (1u << 5u) | (1u << 6u));
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_BIC, 0u, p, 10u, 3u));
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_AND, 0u, p, 11u, 3u));
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, 11u, 11u, ARM_SH_LSL, 3u));
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, 5u, 0xFFu));
                if (ins->width == 2u) {
                    uint32_t hi8 = 0u;
                    arm32_encode_imm12(0xFF00u, &hi8);
                    emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_ORR, 0u, 5u, 5u, hi8));
                }
                emit32(ctx, arm_shift_reg(ARM_CC_AL, 0u, 5u, 5u, 11u, ARM_SH_LSL));
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, 0xE1900F9Fu | (10u << 16u) | (6u << 12u)); /* ldrex r6, [r10] */
                emit32(ctx, arm_shift_reg(ARM_CC_AL, 0u, d, 6u, 11u, ARM_SH_LSR));
                emit32(ctx, arm_ext(ins->width, false, d, d));
                switch ((PirRmwOp)ins->aux_id) {
                    case PIR_RMW_XCHG: emit32(ctx, arm_mov_reg(ARM_CC_AL, 0u, 12u, v)); break;
                    case PIR_RMW_ADD:  emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADD, 0u, d, 12u, v, 0u, 0u)); break;
                    case PIR_RMW_SUB:  emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_SUB, 0u, d, 12u, v, 0u, 0u)); break;
                    case PIR_RMW_AND:  emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_AND, 0u, d, 12u, v, 0u, 0u)); break;
                    case PIR_RMW_OR:   emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ORR, 0u, d, 12u, v, 0u, 0u)); break;
                    case PIR_RMW_XOR:  emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_EOR, 0u, d, 12u, v, 0u, 0u)); break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                emit32(ctx, arm_ext(ins->width, false, 12u, 12u));
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_BIC, 0u, 6u, 6u, 5u, 0u, 0u));
                emit32(ctx, arm_dp_reg_shreg(ARM_CC_AL, ARM_DP_ORR, 0u, 6u, 6u, 12u, ARM_SH_LSL, 11u));
                emit32(ctx, 0xE1800F90u | (10u << 16u) | (12u << 12u) | 6u); /* strex r12, r6, [r10] */
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMP, 1u, 12u, 0u, 0u));
                int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
                emit32(ctx, arm_b_delta(ARM_CC_NE, back));
                emit_pop_mask(ctx, (1u << 5u) | (1u << 6u));
                emit_dmb(ctx);
                return true;
            }
            uint32_t ldx_base = (ins->width == 1u) ? 0xE1D00F9Fu
                              : (ins->width == 2u) ? 0xE1F00F9Fu : 0xE1900F9Fu;
            uint32_t stx_base = (ins->width == 1u) ? 0xE1C00F90u
                              : (ins->width == 2u) ? 0xE1E00F90u : 0xE1800F90u;
            emit_dmb(ctx);
            uint64_t lp_pos = cur_pos(ctx);
            emit32(ctx, ldx_base | (p << 16u) | (d << 12u));
            switch ((PirRmwOp)ins->aux_id) {
                case PIR_RMW_XCHG: emit32(ctx, arm_mov_reg(ARM_CC_AL, 0u, t_nv, v)); break;
                case PIR_RMW_ADD:  emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADD, 0u, d, t_nv, v, 0u, 0u)); break;
                case PIR_RMW_SUB:  emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_SUB, 0u, d, t_nv, v, 0u, 0u)); break;
                case PIR_RMW_AND:  emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_AND, 0u, d, t_nv, v, 0u, 0u)); break;
                case PIR_RMW_OR:   emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ORR, 0u, d, t_nv, v, 0u, 0u)); break;
                case PIR_RMW_XOR:  emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_EOR, 0u, d, t_nv, v, 0u, 0u)); break;
                case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
            }
            emit32(ctx, stx_base | (p << 16u) | (t_st << 12u) | t_nv);
            emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMP, 1u, t_st, 0u, 0u));
            int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
            emit32(ctx, arm_b_delta(ARM_CC_NE, back));
            emit_dmb(ctx);
            return true;
        }

        case MI_T2_ATOMIC_CAS: {
            uint32_t d_old = gp_num(ins->ops[0].u.preg);
            uint32_t d_ok  = gp_num(ins->ops[1].u.preg);
            uint32_t p     = gp_num(ins->ops[2].u.preg);
            uint32_t exp   = gp_num(ins->ops[3].u.preg);
            uint32_t des   = gp_num(ins->ops[4].u.preg);
            if (!pir_arm_has_ldrex(ctx->target)) {
                /* ARMv4T / ARMv5TE: CPSR IRQ/FIQ-masked CAS */
                emit32(ctx, 0xE10FA000u); /* mrs r10, cpsr */
                emit32(ctx, 0xE38AB0C0u); /* orr r11, r10, #0xC0 */
                emit32(ctx, 0xE121F00Bu); /* msr cpsr_c, r11 */
                emit_ldst_imm(ctx, true, ins->width, false, d_old, p, 0, false);
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_CMP, 1u, d_old, 0u, exp, 0u, 0u));
                if (ins->width == 1u) {
                    emit32(ctx, (ARM_CC_EQ << 28u) | 0x05C00000u | (p << 16u) | (des << 12u)); /* strbeq */
                } else if (ins->width == 2u) {
                    emit32(ctx, (ARM_CC_EQ << 28u) | 0x01C000B0u | (p << 16u) | (des << 12u)); /* strheq */
                } else {
                    emit32(ctx, (ARM_CC_EQ << 28u) | 0x05800000u | (p << 16u) | (des << 12u)); /* streq */
                }
                emit32(ctx, arm_dp_imm(ARM_CC_EQ, ARM_DP_MOV, 0u, 0u, d_ok, 1u));
                emit32(ctx, arm_dp_imm(ARM_CC_NE, ARM_DP_MOV, 0u, 0u, d_ok, 0u));
                emit32(ctx, 0xE121F00Au); /* msr cpsr_c, r10 */
                return true;
            }
            if (!pir_arm_has_ldrex_subword(ctx->target) && ins->width < 4u) {
                /* Base ARMv6: word-aligned 32-bit ldrex/strex CAS for 1B/2B */
                emit_dmb(ctx);
                emit_push_mask(ctx, (1u << 5u) | (1u << 6u));
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_BIC, 0u, p, 10u, 3u));
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_AND, 0u, p, 11u, 3u));
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, 11u, 11u, ARM_SH_LSL, 3u));
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, 5u, 0xFFu));
                if (ins->width == 2u) {
                    uint32_t hi8 = 0u;
                    arm32_encode_imm12(0xFF00u, &hi8);
                    emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_ORR, 0u, 5u, 5u, hi8));
                }
                emit32(ctx, arm_shift_reg(ARM_CC_AL, 0u, 5u, 5u, 11u, ARM_SH_LSL));
                uint64_t lp_pos = cur_pos(ctx);
                emit32(ctx, 0xE1900F9Fu | (10u << 16u) | (6u << 12u)); /* ldrex r6, [r10] */
                emit32(ctx, arm_shift_reg(ARM_CC_AL, 0u, d_old, 6u, 11u, ARM_SH_LSR));
                emit32(ctx, arm_ext(ins->width, false, d_old, d_old));
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_CMP, 1u, d_old, 0u, exp, 0u, 0u));
                uint64_t bne_fail_pos = cur_pos(ctx);
                emit32(ctx, arm_b_delta(ARM_CC_NE, 8));
                emit32(ctx, arm_ext(ins->width, false, 12u, des));
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_BIC, 0u, 6u, 6u, 5u, 0u, 0u));
                emit32(ctx, arm_dp_reg_shreg(ARM_CC_AL, ARM_DP_ORR, 0u, 6u, 6u, 12u, ARM_SH_LSL, 11u));
                emit32(ctx, 0xE1800F90u | (10u << 16u) | (12u << 12u) | 6u); /* strex r12, r6, [r10] */
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMP, 1u, 12u, 0u, 0u));
                int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
                emit32(ctx, arm_b_delta(ARM_CC_NE, back));
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, d_ok, 1u));
                uint64_t b_done_pos = cur_pos(ctx);
                emit32(ctx, arm_b_delta(ARM_CC_AL, 8));
                uint64_t fail_pos = cur_pos(ctx);
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bne_fail_pos,
                                     arm_b_delta(ARM_CC_NE, (int32_t)((int64_t)fail_pos - (int64_t)bne_fail_pos)));
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, d_ok, 0u));
                uint64_t done_pos = cur_pos(ctx);
                pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, b_done_pos,
                                     arm_b_delta(ARM_CC_AL, (int32_t)((int64_t)done_pos - (int64_t)b_done_pos)));
                emit_pop_mask(ctx, (1u << 5u) | (1u << 6u));
                emit_dmb(ctx);
                return true;
            }
            uint32_t ldx_base = (ins->width == 1u) ? 0xE1D00F9Fu
                              : (ins->width == 2u) ? 0xE1F00F9Fu : 0xE1900F9Fu;
            uint32_t stx_base = (ins->width == 1u) ? 0xE1C00F90u
                              : (ins->width == 2u) ? 0xE1E00F90u : 0xE1800F90u;
            emit_dmb(ctx);
            uint64_t lp_pos = cur_pos(ctx);
            emit32(ctx, ldx_base | (p << 16u) | (d_old << 12u));
            emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_CMP, 1u, d_old, 0u, exp, 0u, 0u));
            uint64_t bne_fail_pos = cur_pos(ctx);
            emit32(ctx, arm_b_delta(ARM_CC_NE, 8));
            emit32(ctx, stx_base | (p << 16u) | (12u << 12u) | des);
            emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMP, 1u, 12u, 0u, 0u));
            int32_t back = (int32_t)((int64_t)lp_pos - (int64_t)cur_pos(ctx));
            emit32(ctx, arm_b_delta(ARM_CC_NE, back));
            emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, d_ok, 1u));
            uint64_t b_done_pos = cur_pos(ctx);
            emit32(ctx, arm_b_delta(ARM_CC_AL, 8));
            uint64_t fail_pos = cur_pos(ctx);
            pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, bne_fail_pos,
                                 arm_b_delta(ARM_CC_NE, (int32_t)((int64_t)fail_pos - (int64_t)bne_fail_pos)));
            if (pir_arm_has_ldrex_subword(ctx->target)) {
                emit32(ctx, 0xF57FF01Fu); /* clrex */
            }
            emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_MOV, 0u, 0u, d_ok, 0u));
            uint64_t done_pos = cur_pos(ctx);
            pir_obj_patch_u32_le(ctx->obj, ctx->cur_sec, b_done_pos,
                                 arm_b_delta(ARM_CC_AL, (int32_t)((int64_t)done_pos - (int64_t)b_done_pos)));
            emit_dmb(ctx);
            return true;
        }

        case MI_T2_B:
            emit_branch_block(ctx, ARM_CC_AL, redir_blk(ctx, ins->ops[0].u.block_id));
            maybe_flush_litpool(ctx, true);
            return true;

        case MI_T2_BC:
        case MI_T2_BCI:
        case MI_T2_FBC:
        case MI_T2_TST_BR: {
            MCond cc = MCOND_EQ;
            arm32_emit_cond_cmp(ctx, ins, &cc);
            emit_branch_block(ctx, arm_cond(cc), redir_blk(ctx, ins->ops[3].u.block_id));
            return true;
        }

        case MI_T2_BR_NZ:
        case MI_T2_BR_Z: {
            MCond cc = MCOND_EQ;
            arm32_emit_cond_cmp(ctx, ins, &cc);
            emit_branch_block(ctx, arm_cond(cc), redir_blk(ctx, ins->ops[1].u.block_id));
            return true;
        }

        case MI_T2_CALL: {
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
            uint64_t p = cur_pos(ctx);
            emit32(ctx, 0xEBFFFFFEu); /* bl <sym> (SHT_REL implicit addend -8) */
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, p, sym, R_ARM_CALL, 0);
            return true;
        }

        case MI_T2_CALL_IND: {
            MPReg rm = ins->ops[0].u.preg;
            if (pir_arm_has_blx(ctx->target)) {
                emit32(ctx, 0xE12FFF30u | gp_num(rm)); /* blx rm */
            } else if (rm == T2_LR) {
                emit32(ctx, arm_mov_reg(ARM_CC_AL, 0u, 12u, 14u)); /* mov r12, lr */
                emit32(ctx, 0xE1A0E00Fu);                          /* mov lr, pc */
                emit32(ctx, 0xE12FFF1Cu);                          /* bx r12 */
            } else {
                emit32(ctx, 0xE1A0E00Fu);                          /* mov lr, pc */
                emit32(ctx, 0xE12FFF10u | gp_num(rm));             /* bx rm */
            }
            return true;
        }

        case MI_T2_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            MPReg tbl = pick_tmp(idx, idx);
            uint32_t idx_r = gp_num(idx), tbl_r = gp_num(tbl);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            if (ctx->lit_ref_len > 0u) {
                uint64_t proj_end = cur_pos(ctx) + 32u + (uint64_t)jt->num_entries * 4u + (uint64_t)ctx->lit_ent_len * 4u;
                if (proj_end > ctx->lit_first_pos && proj_end - ctx->lit_first_pos >= 3200u) {
                    flush_litpool(ctx, false);
                }
            }
            uint32_t imm12 = 0u;
            if (arm32_encode_imm12(jt->num_entries, &imm12)) {
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_CMP, 1u, idx_r, 0u, imm12));
            } else {
                emit_li32(ctx, tbl, jt->num_entries);
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_CMP, 1u, idx_r, 0u, tbl_r, 0u, 0u));
            }
            emit_branch_block(ctx, ARM_CC_CS, def_b);
            /* PIC/PIE-safe inline PC-relative jump table (0 relocations!):
             *   P+0: ldr tbl, [pc, idx, lsl #2]   (pc = P+8 -> reads table[idx])
             *   P+4: add pc, pc, tbl              (pc = P+12 -> jumps to (P+12) + table[idx])
             *   P+8: .word target_k - (P+12)
             */
            emit_ldst_reg(ctx, true, 4u, false, tbl_r, 15u, idx_r, 2u, false);
            uint64_t add_pc_pos = cur_pos(ctx);
            emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_ADD, 0u, 15u, 15u, tbl_r, 0u, 0u));
            uint64_t jt_pc_base = add_pc_pos + 8u;
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                uint64_t ep = cur_pos(ctx);
                emit32(ctx, 0u);
                add_fixup(ctx, ARM32_FIX_JT_ENTRY, ctx->cur_sec, ep,
                          redir_blk(ctx, jt->targets[k]), jt_pc_base);
            }
            maybe_flush_litpool(ctx, true);
            return true;
        }

        case MI_T2_RET:
            emit32(ctx, 0xE12FFF1Eu); /* bx lr */
            maybe_flush_litpool(ctx, true);
            return true;

        case MI_T2_TRAP:
            emit32(ctx, 0xE7F000F0u); /* udf #0 */
            maybe_flush_litpool(ctx, true);
            return true;

        default:
            return false;
    }
}

/* =========================================================================
 * ARM32 Liveness, Local Load-Use Scheduler & Peephole Optimizations
 * (Matches arm32_asm.c so direct ELF32 output preserves all codegen wins)
 * ========================================================================= */

static bool arm32_try_emit_pred_alu_select(Arm32EncCtx *ctx, const MInst *alu, const MInst *sel,
                                           uint64_t live_after_sel) {
    if (sel->op != MI_T2_CMP_SELECT || sel->op_count < 5u) return false;
    if (sel->ops[3].kind != MOP_PREG || sel->ops[4].kind != MOP_PREG) return false;
    MPReg dr  = sel->ops[0].u.preg;
    MPReg lhs = sel->ops[1].u.preg;
    MPReg tr  = sel->ops[3].u.preg;
    MPReg fr  = sel->ops[4].u.preg;
    if (dr >= 16u || dr == T2_SP || dr == T2_PC) return false;
    if (alu->op_count < 3u || alu->ops[0].kind != MOP_PREG || alu->ops[1].kind != MOP_PREG) return false;

    MPReg tmp = alu->ops[0].u.preg;
    if (tmp >= 16u || tmp == T2_SP || tmp == T2_PC || tmp == dr || tmp == lhs) return false;
    if (sel->ops[2].kind == MOP_PREG) {
        if (tmp == sel->ops[2].u.preg) return false;
    } else if (sel->ops[2].kind == MOP_IMM) {
        uint32_t cv = (uint32_t)sel->ops[2].u.imm;
        if (sel->aux_id2 == 1u) {
            if (!arm32_is_imm12(cv)) return false;
        } else if (!arm32_is_imm12(cv) && !(cv != 0u && arm32_is_imm12(0u - cv))) {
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
    uint32_t ecc = arm_cond(eff_cc);
    uint32_t alu_word = 0u;

    switch ((unsigned)alu->op) {
        case MI_T2_ADD: case MI_T2_SUB:
        case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR: {
            if (alu->aux_id == 6u || alu->ops[2].kind != MOP_PREG) return false;
            MPReg s2 = alu->ops[2].u.preg;
            if (s2 >= 16u || s2 == T2_SP || s2 == T2_PC) return false;
            if (alu->op == MI_T2_SUB && alu->aux_id == 7u && alu->aux_width > 0u) {
                alu_word = arm_dp_reg(ecc, ARM_DP_RSB, 0u, gp_num(s1), gp_num(dr),
                                      gp_num(s2), ARM_SH_LSL, alu->aux_width);
            } else {
                uint32_t dp_op = (alu->op == MI_T2_AND && alu->aux_lane2 == 1u) ? ARM_DP_BIC
                               : (alu->op == MI_T2_ADD) ? ARM_DP_ADD
                               : (alu->op == MI_T2_SUB) ? ARM_DP_SUB
                               : (alu->op == MI_T2_AND) ? ARM_DP_AND
                               : (alu->op == MI_T2_OR)  ? ARM_DP_ORR : ARM_DP_EOR;
                uint32_t sh_t = 0u;
                uint32_t sh_a = (arm32_shift_type(alu->aux_id, &sh_t) && alu->aux_width > 0u)
                                ? (uint32_t)alu->aux_width : 0u;
                alu_word = arm_dp_reg(ecc, dp_op, 0u, gp_num(s1), gp_num(dr),
                                      gp_num(s2), sh_a ? sh_t : 0u, sh_a);
            }
            break;
        }
        case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI: {
            if (alu->ops[2].kind != MOP_IMM) return false;
            uint32_t imm = (uint32_t)alu->ops[2].u.imm;
            uint32_t imm12 = 0u;
            if (!arm32_encode_imm12(imm, &imm12)) return false;
            uint32_t dp_op = (alu->op == MI_T2_ANDI) ? ARM_DP_AND
                           : (alu->op == MI_T2_ORI)  ? ARM_DP_ORR : ARM_DP_EOR;
            alu_word = arm_dp_imm(ecc, dp_op, 0u, gp_num(s1), gp_num(dr), imm12);
            break;
        }
        case MI_T2_ADDI: {
            if (alu->aux_id != 0u || alu->ops[2].kind != MOP_IMM) return false;
            int32_t s32 = (int32_t)alu->ops[2].u.imm;
            if (s32 == 0 || s32 == INT32_MIN) return false;
            uint32_t mag = (s32 < 0) ? (uint32_t)(-(int64_t)s32) : (uint32_t)s32;
            uint32_t imm12 = 0u;
            if (!arm32_encode_imm12(mag, &imm12)) return false;
            uint32_t dp_op = (s32 > 0) ? ARM_DP_ADD : ARM_DP_SUB;
            alu_word = arm_dp_imm(ecc, dp_op, 0u, gp_num(s1), gp_num(dr), imm12);
            break;
        }
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI: {
            if (alu->ops[2].kind != MOP_IMM) return false;
            uint32_t sh = (uint32_t)alu->ops[2].u.imm & 31u;
            if (sh == 0u) return false;
            uint32_t sh_t = (alu->op == MI_T2_LSRI && alu->aux_id == 1u) ? ARM_SH_ROR
                          : (alu->op == MI_T2_SHLI) ? ARM_SH_LSL
                          : (alu->op == MI_T2_LSRI) ? ARM_SH_LSR : ARM_SH_ASR;
            alu_word = arm_dp_reg(ecc, ARM_DP_MOV, 0u, 0u, gp_num(dr), gp_num(s1), sh_t, sh);
            break;
        }
        default:
            return false;
    }

    if (sel->aux_id2 == 1u) {
        if (sel->ops[2].kind == MOP_IMM) {
            uint32_t imm12 = 0u;
            if (!arm32_encode_imm12((uint32_t)sel->ops[2].u.imm, &imm12)) return false;
            emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_TST, 1u, gp_num(lhs), 0u, imm12));
        } else {
            emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_TST, 1u,
                                   gp_num(lhs), 0u, gp_num(sel->ops[2].u.preg), 0u, 0u));
        }
    } else if (sel->ops[2].kind == MOP_IMM) {
        emit_cmp_imm32(ctx, lhs, (uint32_t)sel->ops[2].u.imm);
    } else {
        emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_CMP, 1u,
                               gp_num(lhs), 0u, gp_num(sel->ops[2].u.preg), 0u, 0u));
    }
    emit32(ctx, alu_word);
    return true;
}

static bool arm32_try_emit_flag_setting_alu(Arm32EncCtx *ctx, const MInst *alu,
                                            MPReg want_r, bool need_signed) {
    if (alu->op_count < 3u || alu->ops[0].kind != MOP_PREG || alu->ops[0].u.preg != want_r) return false;
    if (want_r >= 16u || want_r == T2_SP || want_r == T2_PC) return false;
    uint32_t dn = gp_num(want_r);

    switch ((unsigned)alu->op) {
        case MI_T2_ADD: case MI_T2_SUB: {
            if (need_signed || alu->aux_id == 6u || alu->ops[2].kind != MOP_PREG) return false;
            if (alu->op == MI_T2_SUB && alu->aux_id == 7u && alu->aux_width > 0u) {
                emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_RSB, 1u,
                                       gp_num(alu->ops[1].u.preg), dn,
                                       gp_num(alu->ops[2].u.preg), ARM_SH_LSL, alu->aux_width));
                return true;
            }
            uint32_t dp_op = (alu->op == MI_T2_ADD) ? ARM_DP_ADD : ARM_DP_SUB;
            uint32_t sh_t = 0u;
            uint32_t sh_a = (arm32_shift_type(alu->aux_id, &sh_t) && alu->aux_width > 0u)
                            ? (uint32_t)alu->aux_width : 0u;
            emit32(ctx, arm_dp_reg(ARM_CC_AL, dp_op, 1u,
                                   gp_num(alu->ops[1].u.preg), dn,
                                   gp_num(alu->ops[2].u.preg), sh_a ? sh_t : 0u, sh_a));
            return true;
        }
        case MI_T2_ADDI: {
            if (need_signed || alu->aux_id != 0u || alu->ops[2].kind != MOP_IMM) return false;
            int32_t s32 = (int32_t)alu->ops[2].u.imm;
            if (s32 == 0 || s32 == INT32_MIN) return false;
            uint32_t mag = (s32 < 0) ? (uint32_t)(-(int64_t)s32) : (uint32_t)s32;
            uint32_t imm12 = 0u;
            if (!arm32_encode_imm12(mag, &imm12)) return false;
            uint32_t dp_op = (s32 > 0) ? ARM_DP_ADD : ARM_DP_SUB;
            emit32(ctx, arm_dp_imm(ARM_CC_AL, dp_op, 1u, gp_num(alu->ops[1].u.preg), dn, imm12));
            return true;
        }
        case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR: {
            if (alu->ops[2].kind != MOP_PREG) return false;
            uint32_t dp_op = (alu->op == MI_T2_AND && alu->aux_lane2 == 1u) ? ARM_DP_BIC
                           : (alu->op == MI_T2_AND) ? ARM_DP_AND
                           : (alu->op == MI_T2_OR)  ? ARM_DP_ORR : ARM_DP_EOR;
            uint32_t sh_t = 0u;
            uint32_t sh_a = (arm32_shift_type(alu->aux_id, &sh_t) && alu->aux_width > 0u)
                            ? (uint32_t)alu->aux_width : 0u;
            emit32(ctx, arm_dp_reg(ARM_CC_AL, dp_op, 1u,
                                   gp_num(alu->ops[1].u.preg), dn,
                                   gp_num(alu->ops[2].u.preg), sh_a ? sh_t : 0u, sh_a));
            return true;
        }
        case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI: {
            if (alu->ops[2].kind != MOP_IMM) return false;
            uint32_t imm = (uint32_t)alu->ops[2].u.imm;
            uint32_t imm12 = 0u;
            if (alu->op == MI_T2_ANDI && !arm32_is_imm12(imm) && arm32_encode_imm12(~imm, &imm12)) {
                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_BIC, 1u, gp_num(alu->ops[1].u.preg), dn, imm12));
                return true;
            }
            if (!arm32_encode_imm12(imm, &imm12)) return false;
            uint32_t dp_op = (alu->op == MI_T2_ANDI) ? ARM_DP_AND
                           : (alu->op == MI_T2_ORI)  ? ARM_DP_ORR : ARM_DP_EOR;
            emit32(ctx, arm_dp_imm(ARM_CC_AL, dp_op, 1u, gp_num(alu->ops[1].u.preg), dn, imm12));
            return true;
        }
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI: {
            uint32_t sh = (uint32_t)alu->ops[2].u.imm & 31u;
            if (sh == 0u) return false;
            uint32_t sh_t = (alu->op == MI_T2_LSRI && alu->aux_id == 1u) ? ARM_SH_ROR
                          : (alu->op == MI_T2_SHLI) ? ARM_SH_LSL
                          : (alu->op == MI_T2_LSRI) ? ARM_SH_LSR : ARM_SH_ASR;
            emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_MOV, 1u, 0u, dn,
                                   gp_num(alu->ops[1].u.preg), sh_t, sh));
            return true;
        }
        default:
            return false;
    }
}

static bool arm32_try_emit_phi_backedge(Arm32EncCtx *ctx, const MFunc *mf,
                                        const MInst *insts, uint32_t ninst, uint32_t b,
                                        uint32_t next_live, const uint64_t *live_in,
                                        uint32_t j, uint32_t nxt, uint8_t *skip,
                                        bool is_elided_cmp, MCond elided_cc, uint32_t elided_t_raw) {
    const MInst *ins = &insts[j];
    uint32_t exit_blk = 0u;
    uint64_t clob_mask = 0u;
    if (is_elided_cmp) {
        exit_blk = redir_blk(ctx, elided_t_raw);
    } else {
        uint8_t tgt_idx = 0u;
        if (ins->op == MI_T2_FBC || !arm32_is_cond_br(ins->op, &tgt_idx) ||
            ins->op_count <= tgt_idx || ins->ops[tgt_idx].kind != MOP_BLOCK) {
            return false;
        }
        exit_blk  = redir_blk(ctx, ins->ops[tgt_idx].u.block_id);
        clob_mask = arm32_cond_cmp_clobber_mask(ins);
    }
    if (exit_blk <= b || exit_blk >= mf->blocks.len) return false;

    const MInst *copy_arr = insts;
    uint32_t copy_start = nxt;
    uint32_t copy_end_n = ninst;
    uint32_t edge_blk   = UINT32_MAX;
    bool consume_nxt_br = false;

    if (nxt == ninst) {
        if (next_live < mf->blocks.len && next_live > b && next_live != exit_blk &&
            (!ctx->blk_skip || !ctx->blk_skip[next_live]) &&
            mf->blocks.data[next_live].preds.len == 1u &&
            mf->blocks.data[next_live].preds.data[0] == b) {
            edge_blk = next_live;
        } else {
            return false;
        }
    } else if (insts[nxt].op == MI_T2_B && insts[nxt].op_count >= 1u &&
               insts[nxt].ops[0].kind == MOP_BLOCK) {
        uint32_t after_nxt = nxt + 1u;
        while (after_nxt < ninst && skip[after_nxt]) after_nxt++;
        if (after_nxt == ninst) {
            uint32_t cand = redir_blk(ctx, insts[nxt].ops[0].u.block_id);
            if (cand < mf->blocks.len && cand > b && cand != exit_blk &&
                (!ctx->blk_skip || !ctx->blk_skip[cand]) &&
                mf->blocks.data[cand].preds.len == 1u &&
                mf->blocks.data[cand].preds.data[0] == b) {
                edge_blk = cand;
                consume_nxt_br = true;
            }
        }
    }

    if (edge_blk != UINT32_MAX) {
        copy_arr   = mf->blocks.data[edge_blk].insts.data;
        copy_start = 0u;
        copy_end_n = mf->blocks.data[edge_blk].insts.len;
    }

    uint32_t ncopy = 0u;
    uint64_t dst_mask = 0u, use_mask = 0u;
    uint32_t p = copy_start;
    while (p < copy_end_n) {
        if ((edge_blk == UINT32_MAX && skip[p]) || copy_arr[p].op == MI_NOP) {
            p++;
            continue;
        }
        const MInst *ci = &copy_arr[p];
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
            dst_mask |= arm32_preg_bit(d, wfp);
            use_mask |= arm32_preg_bit(s, wfp);
            ncopy++;
        }
        p++;
    }
    if (ncopy == 0u || p >= copy_end_n) return false;
    const MInst *tail_b = &copy_arr[p];
    if (tail_b->op != MI_T2_B || tail_b->op_count < 1u || tail_b->ops[0].kind != MOP_BLOCK) return false;
    uint32_t after_b = p + 1u;
    while (after_b < copy_end_n &&
           (edge_blk == UINT32_MAX ? skip[after_b] != 0u : copy_arr[after_b].op == MI_NOP)) {
        after_b++;
    }
    if (after_b != copy_end_n) return false;

    uint32_t loop_blk = redir_blk(ctx, tail_b->ops[0].u.block_id);
    if (loop_blk > b) return false;
    if ((dst_mask & live_in[exit_blk]) != 0u) return false;
    if ((clob_mask & use_mask) != 0u) return false;

    MCond cc = elided_cc;
    if (!is_elided_cmp) {
        arm32_emit_cond_cmp(ctx, ins, &cc);
    }
    for (uint32_t q = copy_start; q < p; ++q) {
        if (edge_blk == UINT32_MAX && skip[q]) continue;
        if (copy_arr[q].op == MI_NOP) continue;
        (void)encode_inst(ctx, mf, &copy_arr[q]);
        if (edge_blk == UINT32_MAX) skip[q] = 1u;
    }
    emit_branch_block(ctx, arm_cond(pir_asm_invert_cond(cc)), loop_blk);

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
        emit_branch_block(ctx, ARM_CC_AL, exit_blk);
    }
    return true;
}

/* =========================================================================
 * PirCodeEmitter Vtable Implementation
 * ========================================================================= */

static PirObjSymBind arm32_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool arm32_obj_emit_header(PirCodeEmitter *em, const PirModule *mod,
                                  const PirTargetSpec *target) {
    (void)mod; (void)target;
    Arm32EncCtx *ctx = (Arm32EncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool arm32_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    Arm32EncCtx *ctx = (Arm32EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx = mf->fn_index;
    ctx->fix_len    = 0u;

    uint32_t nb = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    if (!blk_skip && nb > 0u) {
        blk_skip = (bool *)calloc((size_t)nb, sizeof(bool));
        if (!blk_skip) abort();
    }
    ctx->blk_redir = blk_redir;
    ctx->blk_skip  = blk_skip;

    uint64_t ret_live = arm32_ret_live_mask(mf);
    uint64_t *live_in = arm32_compute_live_in(mf, ret_live);

    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 4u);
    uint64_t fn_start = cur_pos(ctx);
    uint32_t fn_sym   = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, arm32_bind(fn->linkage), PIR_SYM_FUNC);

    uint64_t *blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    if (!blk_off) abort();

    ctx->lit_ent_len   = 0u;
    ctx->lit_ref_len   = 0u;
    ctx->lit_first_pos = 0u;
    ctx->lit_err       = false;

    bool ok = true;
    for (uint32_t b = 0u; b < nb && ok; ++b) {
        if (b > 0u && blk_skip && blk_skip[b]) continue;
        blk_off[b] = cur_pos(ctx);

        uint32_t next_live = b + 1u;
        while (next_live < nb && blk_skip && blk_skip[next_live]) next_live++;

        const MBlock *blk = &mf->blocks.data[b];
        uint32_t ninst = blk->insts.len;
        MInst    inst_buf[256];
        uint8_t  skip_buf[256];
        uint64_t live_after_buf[256];
        MInst    *insts      = inst_buf;
        uint8_t  *skip       = skip_buf;
        uint64_t *live_after = live_after_buf;
        if (ninst > 256u) {
            insts      = (MInst *)malloc((size_t)ninst * sizeof(MInst));
            skip       = (uint8_t *)calloc((size_t)ninst, sizeof(uint8_t));
            live_after = (uint64_t *)malloc((size_t)ninst * sizeof(uint64_t));
            if (!insts || !skip || !live_after) abort();
        } else if (ninst > 0u) {
            memset(skip_buf, 0, (size_t)ninst);
        }
        if (ninst > 0u) {
            memcpy(insts, blk->insts.data, (size_t)ninst * sizeof(MInst));
        }

        arm32_schedule_load_use(insts, ninst);

        uint64_t live = 0u;
        for (uint32_t s = 0u; s < blk->succs.len; ++s) {
            uint32_t sb = blk->succs.data[s];
            if (sb < nb) live |= live_in[sb];
        }
        for (uint32_t j = ninst; j-- > 0u; ) {
            const MInst *ins = &insts[j];
            if (ins->op == MI_T2_SWITCH_TBL && ins->op_count >= 2u &&
                ins->ops[1].kind == MOP_JTABLE) {
                const MJTable *jt = &mf->jtables.data[ins->ops[1].u.jtable_id];
                if (jt->default_blk < nb) live |= live_in[jt->default_blk];
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    if (jt->targets[k] < nb) live |= live_in[jt->targets[k]];
                }
            }
            live_after[j] = live;
            live = arm32_live_step_inst(ins, live, ret_live);
        }

        for (uint32_t j = 0u; j < ninst && ok; ++j) {
            if (skip[j]) continue;
            maybe_flush_litpool(ctx, false);
            const MInst *ins = &insts[j];

            /* 1. Dead pure instruction elimination (skip only if ALL defined regs are dead). */
            if (arm32_is_pure_def_op(ins->op) && ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def) {
                bool wfp = (ins->width == 8u);
                bool all_dead = true;
                for (uint8_t dk = 0u; dk < ins->op_count; ++dk) {
                    if (ins->ops[dk].kind == MOP_PREG && ins->ops[dk].is_def) {
                        MPReg dr = ins->ops[dk].u.preg;
                        if (dr == T2_SP || dr == T2_PC ||
                            (live_after[j] & arm32_preg_bit(dr, wfp)) != 0u) {
                            all_dead = false;
                            break;
                        }
                    }
                }
                if (all_dead) continue;
            }

            /* 2. Fallthrough elimination for final unconditional branch. */
            if (ins->op == MI_T2_B && j + 1u == ninst) {
                if (redir_blk(ctx, ins->ops[0].u.block_id) == next_live) continue;
            }

            /* 3. Post-increment rle_decode peephole (5-insn). */
            if (pir_arm_has_sxt_uxt(ctx->target) && j + 4u < ninst &&
                ins->op == MI_T2_EXT && !ins->is_signed && ins->width == 2u &&
                !skip[j + 1u] && !skip[j + 2u] && !skip[j + 3u] && !skip[j + 4u]) {
                const MInst *i1 = &insts[j + 1u];
                const MInst *i2 = &insts[j + 2u];
                const MInst *i3 = &insts[j + 3u];
                const MInst *i4 = &insts[j + 4u];
                MPReg r = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
                if (i1->op == MI_T2_ADDI && i1->aux_id == 0u && i1->ops[0].u.preg == r && i1->ops[1].u.preg == r && i1->ops[2].u.imm == 1 &&
                    i2->op == MI_T2_MOV  && i2->ops[1].u.preg == r && i2->ops[0].u.preg != r &&
                    i3->op == MI_T2_ADDI && i3->aux_id == 0u && i3->ops[0].u.preg == r && i3->ops[1].u.preg == r && i3->ops[2].u.imm == -1 &&
                    i4->op == MI_T2_EXT  && !i4->is_signed && i4->width == 2u &&
                    i4->ops[0].u.preg == r && i4->ops[1].u.preg == r) {
                    emit32(ctx, arm_ext(2u, false, gp_num(r), gp_num(s)));
                    emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_ADD, 0u, gp_num(r),
                                           gp_num(i2->ops[0].u.preg), 1u));
                    skip[j + 1u] = skip[j + 2u] = skip[j + 3u] = skip[j + 4u] = 1u;
                    continue;
                }
            }

            /* 3b. 4-insn post-inc rle_decode peephole. */
            if (pir_arm_has_sxt_uxt(ctx->target) && j + 3u < ninst &&
                ins->op == MI_T2_ADDI && ins->aux_id == 0u && ins->ops[2].u.imm == 1 &&
                !skip[j + 1u] && !skip[j + 2u] && !skip[j + 3u]) {
                const MInst *i1 = &insts[j + 1u];
                const MInst *i2 = &insts[j + 2u];
                const MInst *i3 = &insts[j + 3u];
                MPReg r = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
                if (r != s &&
                    i1->op == MI_T2_MOV  && i1->ops[1].u.preg == r && i1->ops[0].u.preg != r &&
                    i2->op == MI_T2_ADDI && i2->aux_id == 0u && i2->ops[0].u.preg == r &&
                    i2->ops[1].u.preg == r && i2->ops[2].u.imm == -1 &&
                    i3->op == MI_T2_EXT  && !i3->is_signed && i3->width == 2u &&
                    i3->ops[0].u.preg == r && i3->ops[1].u.preg == r) {
                    MPReg s2 = i1->ops[0].u.preg;
                    emit32(ctx, arm_ext(2u, false, gp_num(r), gp_num(s)));
                    emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_ADD, 0u, gp_num(s), gp_num(s2), 1u));
                    skip[j + 1u] = skip[j + 2u] = skip[j + 3u] = 1u;
                    continue;
                }
            }

            /* 4. Bit-test immediate select (ANDI + LI + LI + [CMP_]SELECT). */
            if (j + 3u < ninst && ins->op == MI_T2_ANDI &&
                !skip[j + 1u] && !skip[j + 2u] && !skip[j + 3u]) {
                uint32_t mask = (uint32_t)ins->ops[2].u.imm;
                uint32_t mask_imm12 = 0u;
                MPReg d = ins->ops[0].u.preg, src = ins->ops[1].u.preg;
                const MInst *i1 = &insts[j + 1u];
                const MInst *i2 = &insts[j + 2u];
                const MInst *i3 = &insts[j + 3u];
                if (arm32_encode_imm12(mask, &mask_imm12) && i1->op == MI_T2_LI && i2->op == MI_T2_LI) {
                    bool ok_sel = false;
                    MPReg tv = MREG_NONE, fv = MREG_NONE;
                    if (i3->op == MI_T2_SELECT && i3->ops[0].u.preg == d && i3->ops[1].u.preg == d) {
                        ok_sel = true; tv = i3->ops[2].u.preg; fv = i3->ops[3].u.preg;
                    } else if (i3->op == MI_T2_CMP_SELECT && i3->aux_id2 == 0u &&
                               i3->ops[3].kind == MOP_PREG && i3->ops[4].kind == MOP_PREG &&
                               i3->ops[0].u.preg == d &&
                               i3->ops[1].u.preg == d && i3->ops[2].kind == MOP_IMM &&
                               i3->ops[2].u.imm == 0 &&
                               ((MCond)i3->aux_id == MCOND_NE || (MCond)i3->aux_id == MCOND_EQ)) {
                        ok_sel = true;
                        if ((MCond)i3->aux_id == MCOND_NE) { tv = i3->ops[3].u.preg; fv = i3->ops[4].u.preg; }
                        else                               { tv = i3->ops[4].u.preg; fv = i3->ops[3].u.preg; }
                    }
                    if (ok_sel) {
                        MPReg r1 = i1->ops[0].u.preg, r2 = i2->ops[0].u.preg;
                        if (r1 != r2 && r1 != d && r2 != d &&
                            ((tv == r1 && fv == r2) || (tv == r2 && fv == r1)) &&
                            (live_after[j + 3u] & ((UINT64_C(1) << r1) | (UINT64_C(1) << r2))) == 0u) {
                            uint32_t tv_imm = (tv == r1) ? (uint32_t)i1->ops[1].u.imm : (uint32_t)i2->ops[1].u.imm;
                            uint32_t fv_imm = (fv == r1) ? (uint32_t)i1->ops[1].u.imm : (uint32_t)i2->ops[1].u.imm;
                            uint32_t tv_enc = 0u, fv_enc = 0u;
                            if (arm32_encode_imm12(tv_imm, &tv_enc) && arm32_encode_imm12(fv_imm, &fv_enc)) {
                                emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_TST, 1u, gp_num(src), 0u, mask_imm12));
                                emit32(ctx, arm_dp_imm(ARM_CC_NE, ARM_DP_MOV, 0u, 0u, gp_num(d), tv_enc));
                                emit32(ctx, arm_dp_imm(ARM_CC_EQ, ARM_DP_MOV, 0u, 0u, gp_num(d), fv_enc));
                                skip[j + 1u] = skip[j + 2u] = skip[j + 3u] = 1u;
                                continue;
                            }
                        }
                    }
                }
            }

            /* 5. Post-increment load/store folding. */
            if ((ins->op == MI_T2_LD || ins->op == MI_T2_ST) &&
                ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0) {
                MPReg rt = ins->ops[0].u.preg, rn = ins->ops[1].u.preg;
                bool is_ld = (ins->op == MI_T2_LD);
                if (rn != T2_SP && rn != T2_PC && rn != T2_R12 && rn != T2_R11 && rn != T2_R10 && rt != rn) {
                    int64_t lim = (ins->width == 2u || (is_ld && ins->width == 1u && ins->is_signed)) ? 255 : 4095;
                    for (uint32_t k = j + 1u; k < ninst && k <= j + 6u; ++k) {
                        if (skip[k]) continue;
                        const MInst *cand = &insts[k];
                        if (cand->op == MI_T2_ADDI && cand->aux_id == 0u &&
                            cand->ops[0].u.preg == rn && cand->ops[1].u.preg == rn &&
                            cand->ops[2].kind == MOP_IMM &&
                            cand->ops[2].u.imm >= -lim && cand->ops[2].u.imm <= lim &&
                            cand->ops[2].u.imm != 0) {
                            emit_ldst_imm(ctx, is_ld, ins->width, is_ld && ins->is_signed,
                                          gp_num(rt), gp_num(rn), cand->ops[2].u.imm, true);
                            skip[k] = 1u;
                            goto next_inst;
                        }
                        if (cand->op == MI_T2_ADD && cand->aux_id == 0u &&
                            cand->ops[0].u.preg == rn &&
                            (cand->ops[1].u.preg == rn || cand->ops[2].u.preg == rn)) {
                            MPReg rm = (cand->ops[1].u.preg == rn) ? cand->ops[2].u.preg : cand->ops[1].u.preg;
                            if (rm != rn && rm != T2_SP && rm != T2_PC && (!is_ld || rm != rt)) {
                                bool rm_mod = false;
                                for (uint32_t m = j + 1u; m < k; ++m) {
                                    if (skip[m]) continue;
                                    for (uint8_t opi = 0u; opi < insts[m].op_count; ++opi) {
                                        if (insts[m].ops[opi].kind == MOP_PREG &&
                                            insts[m].ops[opi].is_def && insts[m].ops[opi].u.preg == rm) {
                                            rm_mod = true; break;
                                        }
                                    }
                                    if (rm_mod) break;
                                }
                                if (!rm_mod) {
                                    emit_ldst_reg(ctx, is_ld, ins->width, is_ld && ins->is_signed,
                                                  gp_num(rt), gp_num(rn), gp_num(rm), 0u, true);
                                    skip[k] = 1u;
                                    goto next_inst;
                                }
                            }
                        }
                        if (arm32_inst_stops_postinc_scan(cand, rn)) break;
                    }
                }
            }

            /* 5b. Adjacent 8-byte-aligned even-register pair -> ARMv5TE+ LDRD / STRD. */
            if (j + 1u < ninst && !skip[j + 1u] &&
                (ins->op == MI_T2_LD || ins->op == MI_T2_ST)) {
                bool is_ld = false;
                MPReg rt = 0u, rn = 0u;
                int64_t off = 0;
                if (arm32_match_ldrd_strd(ctx->target, ins, &insts[j + 1u],
                                          &is_ld, &rt, &rn, &off)) {
                    uint32_t U = (off >= 0) ? 1u : 0u;
                    uint32_t imm8 = (uint32_t)(off >= 0 ? off : -off) & 0xFFu;
                    uint32_t op = is_ld ? 0x000000D0u : 0x000000F0u;
                    emit32(ctx, 0xE1400000u | (U << 23u) | (gp_num(rn) << 16u) | (gp_num(rt) << 12u)
                              | ((imm8 & 0xF0u) << 4u) | op | (imm8 & 0xFu));
                    skip[j + 1u] = 1u;
                    goto next_inst;
                }
            }

            /* 6. Predicated ALU over MI_T2_CMP_SELECT. */
            if (j + 1u < ninst && !skip[j + 1u] && insts[j + 1u].op == MI_T2_CMP_SELECT) {
                if (arm32_try_emit_pred_alu_select(ctx, ins, &insts[j + 1u], live_after[j + 1u])) {
                    skip[j + 1u] = 1u;
                    continue;
                }
            }

            /* 7. Coalesce consecutive MI_T2_CMP_SELECT sharing identical compare. */
            if (ins->op == MI_T2_CMP_SELECT && j + 1u < ninst && !skip[j + 1u] &&
                ins->aux_id2 == insts[j + 1u].aux_id2 &&
                ins->ops[3].kind == MOP_PREG && ins->ops[4].kind == MOP_PREG &&
                insts[j + 1u].ops[3].kind == MOP_PREG && insts[j + 1u].ops[4].kind == MOP_PREG &&
                arm32_cmp_select_same_cmp(ins, &insts[j + 1u])) {
                const MInst *sel2 = &insts[j + 1u];
                if (ins->aux_id2 == 1u) {
                    if (ins->ops[2].kind == MOP_IMM) {
                        uint32_t imm = (uint32_t)ins->ops[2].u.imm, imm12 = 0u;
                        if (arm32_encode_imm12(imm, &imm12)) {
                            emit32(ctx, arm_dp_imm(ARM_CC_AL, ARM_DP_TST, 1u,
                                                   gp_num(ins->ops[1].u.preg), 0u, imm12));
                        } else {
                            MPReg tmp = pick_tmp(ins->ops[1].u.preg, ins->ops[1].u.preg);
                            emit_li32(ctx, tmp, imm);
                            emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_TST, 1u,
                                                   gp_num(ins->ops[1].u.preg), 0u, gp_num(tmp), 0u, 0u));
                        }
                    } else {
                        emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_TST, 1u,
                                               gp_num(ins->ops[1].u.preg), 0u,
                                               gp_num(ins->ops[2].u.preg), 0u, 0u));
                    }
                } else if (ins->ops[2].kind == MOP_IMM) {
                    emit_cmp_imm32(ctx, ins->ops[1].u.preg, (uint32_t)ins->ops[2].u.imm);
                } else {
                    emit32(ctx, arm_dp_reg(ARM_CC_AL, ARM_DP_CMP, 1u,
                                           gp_num(ins->ops[1].u.preg), 0u,
                                           gp_num(ins->ops[2].u.preg), 0u, 0u));
                }
                for (int si = 0; si < 2; ++si) {
                    const MInst *s = (si == 0) ? ins : sel2;
                    MPReg dr = s->ops[0].u.preg, tr = s->ops[3].u.preg, fr = s->ops[4].u.preg;
                    MCond cc = (MCond)s->aux_id;
                    MCond inv = pir_asm_invert_cond(cc);
                    if (dr != tr) emit32(ctx, arm_mov_reg(arm_cond(cc), 0u, gp_num(dr), gp_num(tr)));
                    if (dr != fr) emit32(ctx, arm_mov_reg(arm_cond(inv), 0u, gp_num(dr), gp_num(fr)));
                }
                skip[j + 1u] = 1u;
                continue;
            }

            /* 7b. Hoist flag-setting countdown before independent non-flag-setting ALU. */
            if (j + 2u < ninst && !skip[j + 1u] && !skip[j + 2u] &&
                !arm32_inst_clobbers_flags(ins) &&
                (ins->op == MI_T2_MLA || ins->op == MI_T2_MLS || ins->op == MI_T2_MUL ||
                 ins->op == MI_T2_ADD || ins->op == MI_T2_SUB || ins->op == MI_T2_AND ||
                 ins->op == MI_T2_OR  || ins->op == MI_T2_XOR)) {
                const MInst *alu2 = &insts[j + 1u];
                const MInst *br   = &insts[j + 2u];
                bool is_z_br = (br->op == MI_T2_BR_Z || br->op == MI_T2_BR_NZ);
                bool is_bci0 = (br->op == MI_T2_BCI && br->ops[1].kind == MOP_IMM &&
                                br->ops[1].u.imm == 0 &&
                                (br->ops[2].u.cond == MCOND_EQ || br->ops[2].u.cond == MCOND_NE ||
                                 br->ops[2].u.cond == MCOND_LT || br->ops[2].u.cond == MCOND_GE));
                if (is_z_br || is_bci0) {
                    uint64_t d1 = 0u, u1 = 0u, d2 = 0u, u2 = 0u;
                    bool l1 = false, s1 = false, b1 = false, l2 = false, s2 = false, b2 = false;
                    if (arm32_sched_inst_masks(ins, &d1, &u1, &l1, &s1, &b1) && !b1 &&
                        arm32_sched_inst_masks(alu2, &d2, &u2, &l2, &s2, &b2) && !b2 &&
                        ((d1 & (u2 | d2)) == 0u) && ((u1 & d2) == 0u)) {
                        MPReg want_r = br->ops[0].u.preg;
                        MCond cc = is_z_br ? ((br->op == MI_T2_BR_NZ) ? MCOND_NE : MCOND_EQ) : br->ops[2].u.cond;
                        bool need_signed = (cc == MCOND_LT || cc == MCOND_GE);
                        uint32_t t_raw = is_z_br ? br->ops[1].u.block_id : br->ops[3].u.block_id;
                        if (arm32_try_emit_flag_setting_alu(ctx, alu2, want_r, need_signed)) {
                            ok = encode_inst(ctx, mf, ins);
                            MCond eff_cc = (cc == MCOND_LT) ? MCOND_MI : (cc == MCOND_GE) ? MCOND_PL : cc;
                            uint32_t after_br = j + 3u;
                            while (after_br < ninst && skip[after_br]) after_br++;
                            if (arm32_try_emit_phi_backedge(ctx, mf, insts, ninst, b, next_live, live_in,
                                                            j + 2u, after_br, skip, true, eff_cc, t_raw)) {
                                skip[j + 1u] = skip[j + 2u] = 1u;
                                continue;
                            }
                            if (after_br < ninst && insts[after_br].op == MI_T2_B && after_br + 1u == ninst) {
                                uint32_t t_true  = redir_blk(ctx, t_raw);
                                uint32_t t_false = redir_blk(ctx, insts[after_br].ops[0].u.block_id);
                                if (t_true == next_live || (t_false <= b && (t_true > b || t_false == b))) {
                                    emit_branch_block(ctx, arm_cond(pir_asm_invert_cond(eff_cc)), t_false);
                                    if (t_true != next_live) {
                                        emit_branch_block(ctx, ARM_CC_AL, t_true);
                                    }
                                    skip[j + 1u] = skip[j + 2u] = skip[after_br] = 1u;
                                    continue;
                                }
                            }
                            emit_branch_block(ctx, arm_cond(eff_cc), redir_blk(ctx, t_raw));
                            skip[j + 1u] = skip[j + 2u] = 1u;
                            continue;
                        }
                    }
                }
            }

            /* 8. Flag-setting ALU + `cmp r, #0` elision. */
            if (j + 1u < ninst && !skip[j + 1u]) {
                const MInst *br = &insts[j + 1u];
                bool is_z_br = (br->op == MI_T2_BR_Z || br->op == MI_T2_BR_NZ);
                bool is_bci0 = (br->op == MI_T2_BCI && br->ops[1].kind == MOP_IMM &&
                                br->ops[1].u.imm == 0 &&
                                (br->ops[2].u.cond == MCOND_EQ || br->ops[2].u.cond == MCOND_NE ||
                                 br->ops[2].u.cond == MCOND_LT || br->ops[2].u.cond == MCOND_GE));
                if (is_z_br || is_bci0) {
                    MPReg want_r = br->ops[0].u.preg;
                    MCond cc = is_z_br ? ((br->op == MI_T2_BR_NZ) ? MCOND_NE : MCOND_EQ) : br->ops[2].u.cond;
                    bool need_signed = (cc == MCOND_LT || cc == MCOND_GE);
                    uint32_t t_raw = is_z_br ? br->ops[1].u.block_id : br->ops[3].u.block_id;
                    if (arm32_try_emit_flag_setting_alu(ctx, ins, want_r, need_signed)) {
                        MCond eff_cc = (cc == MCOND_LT) ? MCOND_MI : (cc == MCOND_GE) ? MCOND_PL : cc;
                        uint32_t after_br = j + 2u;
                        while (after_br < ninst && skip[after_br]) after_br++;
                        if (arm32_try_emit_phi_backedge(ctx, mf, insts, ninst, b, next_live, live_in,
                                                        j + 1u, after_br, skip, true, eff_cc, t_raw)) {
                            skip[j + 1u] = 1u;
                            continue;
                        }
                        if (after_br < ninst && insts[after_br].op == MI_T2_B && after_br + 1u == ninst) {
                            uint32_t t_true  = redir_blk(ctx, t_raw);
                            uint32_t t_false = redir_blk(ctx, insts[after_br].ops[0].u.block_id);
                            if (t_true == next_live || (t_false <= b && t_true > b)) {
                                emit_branch_block(ctx, arm_cond(pir_asm_invert_cond(eff_cc)), t_false);
                                if (t_true != next_live) {
                                    emit_branch_block(ctx, ARM_CC_AL, t_true);
                                }
                                skip[j + 1u] = skip[after_br] = 1u;
                                continue;
                            }
                        }
                        emit_branch_block(ctx, arm_cond(eff_cc), redir_blk(ctx, t_raw));
                        skip[j + 1u] = 1u;
                        continue;
                    }
                }
            }

            /* 9. Conditional branch optimizations: phi-copy backedge & branch inversion. */
            uint8_t br_tgt_idx = 0u;
            if (arm32_is_cond_br(ins->op, &br_tgt_idx)) {
                uint32_t nxt_idx = j + 1u;
                while (nxt_idx < ninst && skip[nxt_idx]) nxt_idx++;

                if (arm32_try_emit_phi_backedge(ctx, mf, insts, ninst, b, next_live, live_in,
                                                j, nxt_idx, skip, false, MCOND_EQ, 0u)) {
                    continue;
                }

                if (nxt_idx < ninst && insts[nxt_idx].op == MI_T2_B) {
                    uint32_t after_b = nxt_idx + 1u;
                    while (after_b < ninst && skip[after_b]) after_b++;
                    if (after_b == ninst) {
                        uint32_t t_true  = redir_blk(ctx, ins->ops[br_tgt_idx].u.block_id);
                        uint32_t t_false = redir_blk(ctx, insts[nxt_idx].ops[0].u.block_id);
                        if (t_true == next_live || (t_false <= b && t_true > b)) {
                            MCond cc = MCOND_EQ;
                            arm32_emit_cond_cmp(ctx, ins, &cc);
                            emit_branch_block(ctx, arm_cond(pir_asm_invert_cond(cc)), t_false);
                            if (t_true != next_live) {
                                emit_branch_block(ctx, ARM_CC_AL, t_true);
                            }
                            skip[nxt_idx] = 1u;
                            continue;
                        }
                    }
                }
            }

            ok = encode_inst(ctx, mf, ins);
        next_inst:;
        }

        if (insts != inst_buf) free(insts);
        if (skip != skip_buf) free(skip);
        if (live_after != live_after_buf) free(live_after);
    }

    flush_litpool(ctx, true);
    if (ctx->lit_err) ok = false;

    /* Resolve intra-function branch & inline jump-table fixups */
    for (uint32_t fi = 0u; fi < ctx->fix_len && ok; ++fi) {
        const Arm32Fixup *fx = &ctx->fixups[fi];
        uint64_t dst = blk_off[fx->target_b];
        if (fx->kind == ARM32_FIX_B24) {
            int64_t rel = (int64_t)dst - (int64_t)fx->pos - 8;
            if ((rel & 3) != 0 || rel < -33554432 || rel > 33554428) {
                ok = false;
                break;
            }
            const uint8_t *p = ctx->obj->secs[fx->sec_idx].data + fx->pos;
            uint32_t orig = (uint32_t)p[0] | ((uint32_t)p[1] << 8u)
                          | ((uint32_t)p[2] << 16u) | ((uint32_t)p[3] << 24u);
            uint32_t imm24 = ((uint32_t)(int32_t)rel >> 2u) & 0x00FFFFFFu;
            pir_obj_patch_u32_le(ctx->obj, fx->sec_idx, fx->pos, (orig & 0xFF000000u) | imm24);
        } else if (fx->kind == ARM32_FIX_JT_ENTRY) {
            int32_t delta = (int32_t)((int64_t)dst - (int64_t)fx->jt_pc_base);
            pir_obj_patch_u32_le(ctx->obj, fx->sec_idx, fx->pos, (uint32_t)delta);
        }
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    free(blk_off);
    free(live_in);
    ctx->blk_redir = NULL;
    ctx->blk_skip  = NULL;
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool arm32_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                   const PirTargetSpec *target) {
    Arm32EncCtx *ctx = (Arm32EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool arm32_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                  const PirTargetSpec *target) {
    (void)mod; (void)target;
    Arm32EncCtx *ctx = (Arm32EncCtx *)em->ctx;
    free(ctx->fixups);
    free(ctx->lit_ents);
    free(ctx->lit_refs);
    ctx->fixups      = NULL;
    ctx->fix_len     = 0u;
    ctx->fix_cap     = 0u;
    ctx->lit_ents    = NULL;
    ctx->lit_ent_len = 0u;
    ctx->lit_ent_cap = 0u;
    ctx->lit_refs    = NULL;
    ctx->lit_ref_len = 0u;
    ctx->lit_ref_cap = 0u;
    return true;
}

void pir_arm32_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    Arm32EncCtx *ctx = (Arm32EncCtx *)calloc(1u, sizeof(Arm32EncCtx));
    if (!ctx) abort();
    ctx->obj    = obj;
    ctx->target = target;
    em->ctx                = ctx;
    em->emit_module_header = arm32_obj_emit_header;
    em->emit_function      = arm32_obj_emit_function;
    em->emit_globals       = arm32_obj_emit_globals;
    em->emit_module_footer = arm32_obj_emit_footer;
}
