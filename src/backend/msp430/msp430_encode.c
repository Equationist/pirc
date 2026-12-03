/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * TI MSP430 (16-bit Von Neumann, msp430-unknown-elf) Direct ELF32
 * Little-Endian Machine-Code Encoder.
 *
 * Consumes MIR produced by pir_msp430_isel_func + pir_regalloc_run +
 * pir_msp430_frame_lower and emits native MSP430 16-bit machine code
 * directly into PirObj (ELF32 LE, EM_MSP430=105, EI_OSABI=255, SHT_RELA,
 * R_MSP430_16_BYTE=5 via PIR_REL_ABS16).
 *
 * Features full parity with msp430_asm.c:
 *   - Format I dual-operand (mov/add/addc/subc/sub/cmp/bit/bic/bis/xor/and)
 *     in word and byte (.b) forms with CG1(r2)/CG2(r3) constant generators
 *     (#0, #1, #2, #4, #8, #-1)
 *   - Format II single-operand (rrc/swpb/rra/sxt/push/call/reti)
 *   - Format III jumps (jnz/jz/jnc/jc/jn/jge/jl/jmp) with signed 10-bit
 *     word offsets and automatic 2-pass relaxation to `br #target`
 *   - Emulated instructions (clr/tst/inc/incd/dec/decd/inv/adc/sbc/rla/rlc/
 *     clrc/setc/dint/eint/nop/pop/ret/br)
 *   - Inline switch jump tables (`mov jt(rT), r0` + `.word` entries)
 *   - Full inter-block liveness & peephole folding (carry-chain fusion,
 *     memory-operand ALU/CMP folding, post-increment loads, imm-to-mem stores,
 *     branch inversion and fallthrough elision)
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* MSP430 Format I (double-operand) 4-bit opcodes (bits 15..12) */
#define MSP_OP_MOV   4u
#define MSP_OP_ADD   5u
#define MSP_OP_ADDC  6u
#define MSP_OP_SUBC  7u
#define MSP_OP_SUB   8u
#define MSP_OP_CMP   9u
#define MSP_OP_DADD  10u
#define MSP_OP_BIT   11u
#define MSP_OP_BIC   12u
#define MSP_OP_BIS   13u
#define MSP_OP_XOR   14u
#define MSP_OP_AND   15u

/* MSP430 Format II (single-operand) 3-bit opcodes (bits 9..7) */
#define MSP_OP2_RRC  0u
#define MSP_OP2_SWPB 1u
#define MSP_OP2_RRA  2u
#define MSP_OP2_SXT  3u
#define MSP_OP2_PUSH 4u
#define MSP_OP2_CALL 5u
#define MSP_OP2_RETI 6u

/* MSP430 Format III (jump) 3-bit condition codes (bits 12..10) */
typedef enum {
    MSP_JNZ = 0u, /* jne */
    MSP_JZ  = 1u, /* jeq */
    MSP_JNC = 2u, /* jlo */
    MSP_JC  = 3u, /* jhs */
    MSP_JN  = 4u, /* jn  */
    MSP_JGE = 5u, /* jge */
    MSP_JL  = 6u, /* jl  */
    MSP_JMP = 7u, /* jmp */
} MspJcc;

typedef enum {
    MSP_FIX_JMP10 = 0,     /* Format III 10-bit signed word-offset jump to target_b */
    MSP_FIX_ABS16_BLK,     /* 16-bit R_MSP430_16_BYTE -> fn_base + (blk_off[target_b] - fn_start) */
    MSP_FIX_ABS16_OFF,     /* 16-bit R_MSP430_16_BYTE -> fn_base + addend */
} MspFixKind;

typedef struct {
    MspFixKind kind;
    uint32_t   sec_idx;
    uint64_t   pos;
    MspJcc     cc;
    uint32_t   target_b;
    int64_t    addend;
} MspFixup;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    uint64_t             fn_start;
    const uint32_t      *blk_redir;
    const uint32_t      *blk_est_off;
    uint32_t             cur_blk;
    uint32_t             relax_level; /* 0 = estimate-based short/far, 1 = force all block jumps far */
    bool                 encode_err;

    MspFixup            *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
} MspEncCtx;

/* =========================================================================
 * Low-Level Helpers & Instruction Encoders
 * ========================================================================= */

static uint32_t rnum(MPReg r) {
    return (uint32_t)r & 15u;
}

static MPReg pick_tmp(MPReg a, MPReg b, MPReg c) {
    static const MPReg CANDS[3] = { MSP_R11, MSP_R10, MSP_R9 };
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (CANDS[i] != a && CANDS[i] != b && CANDS[i] != c) return CANDS[i];
    }
    return MREG_NONE;
}

static uint32_t redir_blk(const MspEncCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static uint64_t cur_pos(const MspEncCtx *ctx) {
    return ctx->obj->secs[ctx->cur_sec].len;
}

static void emit16(MspEncCtx *ctx, uint16_t w) {
    pir_obj_emit_u16_le(ctx->obj, ctx->cur_sec, w);
}

static void add_fixup(MspEncCtx *ctx, MspFixKind kind, uint64_t pos,
                      MspJcc cc, uint32_t target_b, int64_t addend) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        MspFixup *nf = (MspFixup *)realloc(ctx->fixups, (size_t)nc * sizeof(MspFixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    MspFixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = kind;
    fx->sec_idx  = ctx->cur_sec;
    fx->pos      = pos;
    fx->cc       = cc;
    fx->target_b = target_b;
    fx->addend   = addend;
}

/* Encode constant generator (CG1=r2 / CG2=r3) or immediate word (@PC+, r0 as=3). */
static void msp_imm_src(uint16_t imm, bool bw, uint32_t *out_sreg,
                        uint32_t *out_as, bool *out_has_ext, uint16_t *out_ext) {
    if (bw) imm &= 0xFFu;
    if (imm == 0u) {
        *out_sreg = 3u; *out_as = 0u; *out_has_ext = false; *out_ext = 0u;
    } else if (imm == 1u) {
        *out_sreg = 3u; *out_as = 1u; *out_has_ext = false; *out_ext = 0u;
    } else if (imm == 2u) {
        *out_sreg = 3u; *out_as = 2u; *out_has_ext = false; *out_ext = 0u;
    } else if (imm == 4u) {
        *out_sreg = 2u; *out_as = 2u; *out_has_ext = false; *out_ext = 0u;
    } else if (imm == 8u) {
        *out_sreg = 2u; *out_as = 3u; *out_has_ext = false; *out_ext = 0u;
    } else if ((!bw && imm == 0xFFFFu) || (bw && imm == 0xFFu)) {
        *out_sreg = 3u; *out_as = 3u; *out_has_ext = false; *out_ext = 0u;
    } else {
        *out_sreg = 0u; *out_as = 3u; *out_has_ext = true;  *out_ext = imm;
    }
}

/* Format I base opcode word: [15:12]=op, [11:8]=sreg, [7]=ad, [6]=bw, [5:4]=as, [3:0]=dreg */
static void emit_f1(MspEncCtx *ctx, uint32_t op, uint32_t sreg, uint32_t ad,
                    bool bw, uint32_t as, uint32_t dreg) {
    uint16_t w = (uint16_t)(((op & 15u) << 12u) |
                            ((sreg & 15u) << 8u) |
                            ((ad & 1u) << 7u) |
                            ((bw ? 1u : 0u) << 6u) |
                            ((as & 3u) << 4u) |
                            (dreg & 15u));
    emit16(ctx, w);
}

/* op[.b] rSrc, rDst */
static void emit_f1_rr(MspEncCtx *ctx, uint32_t op, bool bw, MPReg src, MPReg dst) {
    emit_f1(ctx, op, rnum(src), 0u, bw, 0u, rnum(dst));
}

/* op[.b] #imm, rDst */
static void emit_f1_ir(MspEncCtx *ctx, uint32_t op, bool bw, uint16_t imm, MPReg dst) {
    uint32_t sreg = 0u, as = 0u;
    bool has_ext = false;
    uint16_t ext = 0u;
    msp_imm_src(imm, bw, &sreg, &as, &has_ext, &ext);
    emit_f1(ctx, op, sreg, 0u, bw, as, rnum(dst));
    if (has_ext) emit16(ctx, ext);
}

/* op[.b] #imm, disp(rBase) (src ext word precedes dst disp word) */
static void emit_f1_im(MspEncCtx *ctx, uint32_t op, bool bw, uint16_t imm,
                       MPReg base, int16_t disp) {
    uint32_t sreg = 0u, as = 0u;
    bool has_ext = false;
    uint16_t ext = 0u;
    msp_imm_src(imm, bw, &sreg, &as, &has_ext, &ext);
    emit_f1(ctx, op, sreg, 1u, bw, as, rnum(base));
    if (has_ext) emit16(ctx, ext);
    emit16(ctx, (uint16_t)disp);
}

/* op[.b] rSrc, disp(rBase) */
static void emit_f1_rm(MspEncCtx *ctx, uint32_t op, bool bw, MPReg src,
                       MPReg base, int16_t disp) {
    emit_f1(ctx, op, rnum(src), 1u, bw, 0u, rnum(base));
    emit16(ctx, (uint16_t)disp);
}

/* op[.b] @rBase (when disp==0 and base not PC/SR/CG) or disp(rBase), rDst */
static void emit_f1_mr(MspEncCtx *ctx, uint32_t op, bool bw, MPReg base,
                       int16_t disp, MPReg dst) {
    if (disp == 0 && base != MSP_PC && base != MSP_SR && base != MSP_CG) {
        emit_f1(ctx, op, rnum(base), 0u, bw, 2u, rnum(dst));
    } else {
        emit_f1(ctx, op, rnum(base), 0u, bw, 1u, rnum(dst));
        emit16(ctx, (uint16_t)disp);
    }
}

/* op[.b] @rBase+, rDst */
static void emit_f1_postinc_r(MspEncCtx *ctx, uint32_t op, bool bw, MPReg base, MPReg dst) {
    emit_f1(ctx, op, rnum(base), 0u, bw, 3u, rnum(dst));
}

/* op[.b] sdisp(sbase), ddisp(dbase) (used for rla/rlc on stack slots) */
static void emit_f1_mm(MspEncCtx *ctx, uint32_t op, bool bw,
                       MPReg sbase, int16_t sdisp, MPReg dbase, int16_t ddisp) {
    emit_f1(ctx, op, rnum(sbase), 1u, bw, 1u, rnum(dbase));
    emit16(ctx, (uint16_t)sdisp);
    emit16(ctx, (uint16_t)ddisp);
}

/* Format II single-operand: 0001 00 | op2[2:0] | bw | as[1:0] | reg[3:0] */
static void emit_f2_r(MspEncCtx *ctx, uint32_t op2, bool bw, MPReg reg) {
    uint16_t w = (uint16_t)(0x1000u |
                            ((op2 & 7u) << 7u) |
                            ((bw ? 1u : 0u) << 6u) |
                            (rnum(reg) & 15u));
    emit16(ctx, w);
}

static void emit_f2_m(MspEncCtx *ctx, uint32_t op2, bool bw, MPReg base, int16_t disp) {
    uint16_t w = (uint16_t)(0x1000u |
                            ((op2 & 7u) << 7u) |
                            ((bw ? 1u : 0u) << 6u) |
                            (1u << 4u) |
                            (rnum(base) & 15u));
    emit16(ctx, w);
    emit16(ctx, (uint16_t)disp);
}

/* call #sym (Format II CALL, as=3, reg=PC + R_MSP430_16_BYTE) */
static void emit_call_sym(MspEncCtx *ctx, const char *name) {
    emit16(ctx, 0x12B0u);
    uint64_t pos = cur_pos(ctx);
    emit16(ctx, 0u);
    uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, name, false);
    pir_obj_add_reloc(ctx->obj, ctx->cur_sec, pos, sym, PIR_REL_ABS16, 0);
}

/* Emulated instruction helpers */
static void emit_clr(MspEncCtx *ctx, MPReg r)  { emit_f1_ir(ctx, MSP_OP_MOV,  false, 0u,      r); }
static void emit_tst(MspEncCtx *ctx, MPReg r)  { emit_f1_ir(ctx, MSP_OP_CMP,  false, 0u,      r); }
static void emit_inc(MspEncCtx *ctx, MPReg r)  { emit_f1_ir(ctx, MSP_OP_ADD,  false, 1u,      r); }
static void emit_dec(MspEncCtx *ctx, MPReg r)  { emit_f1_ir(ctx, MSP_OP_SUB,  false, 1u,      r); }
static void emit_inv(MspEncCtx *ctx, MPReg r)  { emit_f1_ir(ctx, MSP_OP_XOR,  false, 0xFFFFu, r); }
static void emit_adc(MspEncCtx *ctx, MPReg r)  { emit_f1_ir(ctx, MSP_OP_ADDC, false, 0u,      r); }
static void emit_rla(MspEncCtx *ctx, MPReg r)  { emit_f1_rr(ctx, MSP_OP_ADD,  false, r,       r); }
static void emit_rlc(MspEncCtx *ctx, MPReg r)  { emit_f1_rr(ctx, MSP_OP_ADDC, false, r,       r); }
static void emit_pop(MspEncCtx *ctx, MPReg r)  { emit_f1_postinc_r(ctx, MSP_OP_MOV, false, MSP_SP, r); }
static void emit_clrc(MspEncCtx *ctx)          { emit16(ctx, 0xC312u); } /* bic #1, r2 */
static void emit_dint(MspEncCtx *ctx)          { emit16(ctx, 0xC232u); } /* bic #8, r2 */
static void emit_nop(MspEncCtx *ctx)           { emit16(ctx, 0x4303u); } /* mov #0, r3 */
static void emit_ret(MspEncCtx *ctx)           { emit16(ctx, 0x4130u); } /* mov @r1+, r0 */

/* Format III jump encoding: 001 | cc[2:0] | word_off[9:0] */
static uint16_t msp_encode_jcc(MspJcc cc, int32_t word_off) {
    return (uint16_t)(0x2000u |
                      (((uint32_t)cc & 7u) << 10u) |
                      ((uint32_t)word_off & 0x03FFu));
}

static uint64_t emit_local_jcc_fwd(MspEncCtx *ctx, MspJcc cc) {
    uint64_t pos = cur_pos(ctx);
    emit16(ctx, msp_encode_jcc(cc, 0));
    return pos;
}

static bool patch_jcc_target(MspEncCtx *ctx, uint64_t jpos, MspJcc cc, uint64_t target_pos) {
    int64_t delta = (int64_t)target_pos - (int64_t)(jpos + 2u);
    if ((delta & 1) != 0 || delta < -1024 || delta > 1022) {
        return false;
    }
    int32_t woff = (int32_t)(delta >> 1);
    pir_obj_patch_u16_le(ctx->obj, ctx->cur_sec, jpos, msp_encode_jcc(cc, woff));
    return true;
}

static void patch_local_jcc_here(MspEncCtx *ctx, uint64_t jpos, MspJcc cc) {
    if (!patch_jcc_target(ctx, jpos, cc, cur_pos(ctx))) {
        ctx->encode_err = true;
    }
}

static void emit_local_jcc_back(MspEncCtx *ctx, MspJcc cc, uint64_t target_pos) {
    uint64_t jpos = cur_pos(ctx);
    int64_t delta = (int64_t)target_pos - (int64_t)(jpos + 2u);
    if ((delta & 1) != 0 || delta < -1024 || delta > 1022) {
        ctx->encode_err = true;
        emit16(ctx, msp_encode_jcc(cc, 0));
        return;
    }
    emit16(ctx, msp_encode_jcc(cc, (int32_t)(delta >> 1)));
}

/* =========================================================================
 * Block Jump & Comparison Helpers
 * ========================================================================= */

static bool msp_can_short_jump(const MspEncCtx *ctx, uint32_t tgt_blk) {
    if (ctx->relax_level > 0u || !ctx->blk_est_off) return false;
    uint32_t dist;
    if (tgt_blk > ctx->cur_blk) {
        dist = ctx->blk_est_off[tgt_blk] - ctx->blk_est_off[ctx->cur_blk];
    } else {
        dist = ctx->blk_est_off[ctx->cur_blk + 1u] - ctx->blk_est_off[tgt_blk];
    }
    return dist <= 980u;
}

static void emit_br_blk(MspEncCtx *ctx, uint32_t tgt_blk) {
    /* br #target == mov #target, r0 (0x4030 + R_MSP430_16_BYTE) */
    emit16(ctx, 0x4030u);
    uint64_t pos = cur_pos(ctx);
    emit16(ctx, 0u);
    add_fixup(ctx, MSP_FIX_ABS16_BLK, pos, MSP_JMP, tgt_blk, 0);
}

static void emit_jump_blk(MspEncCtx *ctx, uint32_t tgt_blk) {
    if (msp_can_short_jump(ctx, tgt_blk)) {
        uint64_t pos = cur_pos(ctx);
        emit16(ctx, msp_encode_jcc(MSP_JMP, 0));
        add_fixup(ctx, MSP_FIX_JMP10, pos, MSP_JMP, tgt_blk, 0);
    } else {
        emit_br_blk(ctx, tgt_blk);
    }
}

static void emit_cond_jump_blk(MspEncCtx *ctx, MspJcc true_j, MspJcc inv_j, uint32_t tgt_blk) {
    if (msp_can_short_jump(ctx, tgt_blk)) {
        uint64_t pos = cur_pos(ctx);
        emit16(ctx, msp_encode_jcc(true_j, 0));
        add_fixup(ctx, MSP_FIX_JMP10, pos, true_j, tgt_blk, 0);
    } else {
        /* j<inv_j> +4 (word_off=+2 skips 4-byte `br #target`); br #target */
        emit16(ctx, msp_encode_jcc(inv_j, 2));
        emit_br_blk(ctx, tgt_blk);
    }
}

typedef enum {
    MSP_CMP_IMM_NORMAL = 0,
    MSP_CMP_IMM_ALWAYS_TRUE,
    MSP_CMP_IMM_ALWAYS_FALSE
} MspCmpImmKind;

static MspCmpImmKind msp_prepare_cmp_imm(MCond cc, uint16_t imm, uint16_t *out_imm,
                                         MspJcc *out_true_j, MspJcc *out_inv_j) {
    *out_imm    = imm;
    *out_true_j = MSP_JZ;
    *out_inv_j  = MSP_JNZ;
    switch ((unsigned)cc) {
        case MCOND_EQ:
            *out_true_j = MSP_JZ;  *out_inv_j = MSP_JNZ;
            return MSP_CMP_IMM_NORMAL;
        case MCOND_NE:
            *out_true_j = MSP_JNZ; *out_inv_j = MSP_JZ;
            return MSP_CMP_IMM_NORMAL;
        case MCOND_LT:
            if (imm == 0x8000u) return MSP_CMP_IMM_ALWAYS_FALSE;
            *out_true_j = MSP_JL;  *out_inv_j = MSP_JGE;
            return MSP_CMP_IMM_NORMAL;
        case MCOND_GE:
            if (imm == 0x8000u) return MSP_CMP_IMM_ALWAYS_TRUE;
            *out_true_j = MSP_JGE; *out_inv_j = MSP_JL;
            return MSP_CMP_IMM_NORMAL;
        case MCOND_GT:
            if (imm == 0x7FFFu) return MSP_CMP_IMM_ALWAYS_FALSE;
            *out_imm = (uint16_t)(imm + 1u);
            *out_true_j = MSP_JGE; *out_inv_j = MSP_JL;
            return MSP_CMP_IMM_NORMAL;
        case MCOND_LE:
            if (imm == 0x7FFFu) return MSP_CMP_IMM_ALWAYS_TRUE;
            *out_imm = (uint16_t)(imm + 1u);
            *out_true_j = MSP_JL;  *out_inv_j = MSP_JGE;
            return MSP_CMP_IMM_NORMAL;
        case MCOND_CC:
            if (imm == 0u) return MSP_CMP_IMM_ALWAYS_FALSE;
            *out_true_j = MSP_JNC; *out_inv_j = MSP_JC;
            return MSP_CMP_IMM_NORMAL;
        case MCOND_CS:
            if (imm == 0u) return MSP_CMP_IMM_ALWAYS_TRUE;
            *out_true_j = MSP_JC;  *out_inv_j = MSP_JNC;
            return MSP_CMP_IMM_NORMAL;
        case MCOND_HI:
            if (imm == 0xFFFFu) return MSP_CMP_IMM_ALWAYS_FALSE;
            if (imm == 0u) {
                *out_imm = 0u;
                *out_true_j = MSP_JNZ; *out_inv_j = MSP_JZ;
                return MSP_CMP_IMM_NORMAL;
            }
            *out_imm = (uint16_t)(imm + 1u);
            *out_true_j = MSP_JC;  *out_inv_j = MSP_JNC;
            return MSP_CMP_IMM_NORMAL;
        case MCOND_LS:
            if (imm == 0xFFFFu) return MSP_CMP_IMM_ALWAYS_TRUE;
            if (imm == 0u) {
                *out_imm = 0u;
                *out_true_j = MSP_JZ;  *out_inv_j = MSP_JNZ;
                return MSP_CMP_IMM_NORMAL;
            }
            *out_imm = (uint16_t)(imm + 1u);
            *out_true_j = MSP_JNC; *out_inv_j = MSP_JC;
            return MSP_CMP_IMM_NORMAL;
        default:
            return MSP_CMP_IMM_NORMAL;
    }
}

static void msp_reg_cmp_jcc(MCond cc, bool *out_swap, MspJcc *out_true_j, MspJcc *out_inv_j) {
    *out_swap = (cc == MCOND_GT || cc == MCOND_LE || cc == MCOND_HI || cc == MCOND_LS);
    switch ((unsigned)cc) {
        case MCOND_EQ: *out_true_j = MSP_JZ;  *out_inv_j = MSP_JNZ; break;
        case MCOND_NE: *out_true_j = MSP_JNZ; *out_inv_j = MSP_JZ;  break;
        case MCOND_LT: *out_true_j = MSP_JL;  *out_inv_j = MSP_JGE; break;
        case MCOND_GE: *out_true_j = MSP_JGE; *out_inv_j = MSP_JL;  break;
        case MCOND_GT: *out_true_j = MSP_JL;  *out_inv_j = MSP_JGE; break;
        case MCOND_LE: *out_true_j = MSP_JGE; *out_inv_j = MSP_JL;  break;
        case MCOND_CC: *out_true_j = MSP_JNC; *out_inv_j = MSP_JC;  break;
        case MCOND_CS: *out_true_j = MSP_JC;  *out_inv_j = MSP_JNC; break;
        case MCOND_HI: *out_true_j = MSP_JNC; *out_inv_j = MSP_JC;  break;
        case MCOND_LS: *out_true_j = MSP_JC;  *out_inv_j = MSP_JNC; break;
        default:       *out_true_j = MSP_JZ;  *out_inv_j = MSP_JNZ; break;
    }
}

static void emit_cmp_jcc(MspEncCtx *ctx, MPReg lhs, const MOperand *rhs_op,
                         MCond cc, uint32_t tgt_blk) {
    if (rhs_op->kind == MOP_IMM) {
        uint16_t cmp_imm = 0u;
        MspJcc true_j = MSP_JZ, inv_j = MSP_JNZ;
        MspCmpImmKind k = msp_prepare_cmp_imm(cc, (uint16_t)(rhs_op->u.imm & 0xFFFF),
                                              &cmp_imm, &true_j, &inv_j);
        if (k == MSP_CMP_IMM_ALWAYS_FALSE) return;
        if (k == MSP_CMP_IMM_ALWAYS_TRUE) {
            emit_jump_blk(ctx, tgt_blk);
            return;
        }
        emit_f1_ir(ctx, MSP_OP_CMP, false, cmp_imm, lhs);
        emit_cond_jump_blk(ctx, true_j, inv_j, tgt_blk);
        return;
    }

    MPReg rhs = rhs_op->u.preg;
    bool swap = false;
    MspJcc true_j = MSP_JZ, inv_j = MSP_JNZ;
    msp_reg_cmp_jcc(cc, &swap, &true_j, &inv_j);
    if (swap) emit_f1_rr(ctx, MSP_OP_CMP, false, lhs, rhs);
    else      emit_f1_rr(ctx, MSP_OP_CMP, false, rhs, lhs);
    emit_cond_jump_blk(ctx, true_j, inv_j, tgt_blk);
}

/* =========================================================================
 * Single MIR Instruction Encoder
 * ========================================================================= */

static void encode_inst(MspEncCtx *ctx, const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_AVR_LI: {
            uint16_t v = (uint16_t)(ins->ops[1].u.imm & 0xFFFF);
            emit_f1_ir(ctx, MSP_OP_MOV, false, v, ins->ops[0].u.preg);
            return;
        }

        case MI_AVR_MOV: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) emit_f1_rr(ctx, MSP_OP_MOV, false, s, d);
            return;
        }

        case MI_AVR_SYM_ADDR: {
            MPReg d = ins->ops[0].u.preg;
            int64_t off = ins->ops[1].u.sym.offset;
            /* mov #sym+off, d -> Format I MOV, sreg=PC(0), ad=0, bw=0, as=3 */
            emit_f1(ctx, MSP_OP_MOV, 0u, 0u, false, 3u, rnum(d));
            uint64_t pos = cur_pos(ctx);
            emit16(ctx, 0u);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            pir_obj_add_reloc(ctx->obj, ctx->cur_sec, pos, sym, PIR_REL_ABS16, off);
            return;
        }

        case MI_AVR_LD: {
            MPReg d = ins->ops[0].u.preg, b = ins->ops[1].u.preg;
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            if (ins->width == 1u) {
                emit_f1_mr(ctx, MSP_OP_MOV, true, b, disp, d);
            } else if (ins->aux_width == 1u) {
                /* Unaligned 16-bit load: lo = [b+disp], hi = [b+disp+1], d = lo | (hi << 8). */
                MPReg t = pick_tmp(d, b, MREG_NONE);
                int16_t disp_hi = (int16_t)(disp + 1);
                emit_f1_mr(ctx, MSP_OP_MOV, true, b, disp_hi, t);
                emit_f2_r(ctx, MSP_OP2_SWPB, false, t);
                emit_f1_mr(ctx, MSP_OP_MOV, true, b, disp, d);
                emit_f1_rr(ctx, MSP_OP_BIS, false, t, d);
            } else {
                emit_f1_mr(ctx, MSP_OP_MOV, false, b, disp, d);
            }
            return;
        }

        case MI_AVR_ST: {
            MPReg s = ins->ops[0].u.preg, b = ins->ops[1].u.preg;
            int16_t disp = (int16_t)ins->ops[2].u.imm;
            if (ins->width == 1u) {
                emit_f1_rm(ctx, MSP_OP_MOV, true, s, b, disp);
            } else if (ins->aux_width == 1u) {
                /* Unaligned 16-bit store: [b+disp] = lo(s), [b+disp+1] = hi(s). */
                MPReg t = pick_tmp(s, b, MREG_NONE);
                int16_t disp_hi = (int16_t)(disp + 1);
                emit_f1_rm(ctx, MSP_OP_MOV, true, s, b, disp);
                emit_f1_rr(ctx, MSP_OP_MOV, false, s, t);
                emit_f2_r(ctx, MSP_OP2_SWPB, false, t);
                emit_f1_rm(ctx, MSP_OP_MOV, true, t, b, disp_hi);
            } else {
                emit_f1_rm(ctx, MSP_OP_MOV, false, s, b, disp);
            }
            return;
        }

        case MI_AVR_PUSH:
            emit_f2_r(ctx, MSP_OP2_PUSH, false, ins->ops[0].u.preg);
            return;

        case MI_AVR_POP:
            emit_pop(ctx, ins->ops[0].u.preg);
            return;

        case MI_AVR_IN_SP:
            emit_f1_rr(ctx, MSP_OP_MOV, false, MSP_SP, ins->ops[0].u.preg);
            return;

        case MI_AVR_OUT_SP:
            emit_f1_rr(ctx, MSP_OP_MOV, false, ins->ops[0].u.preg, MSP_SP);
            return;

        case MI_AVR_ADJ_SP: {
            int32_t d = (int32_t)ins->ops[0].u.imm;
            if (d > 0) {
                emit_f1_ir(ctx, MSP_OP_ADD, false, (uint16_t)d, MSP_SP);
            } else if (d < 0) {
                emit_f1_ir(ctx, MSP_OP_SUB, false, (uint16_t)(-(int64_t)d), MSP_SP);
            }
            return;
        }

        case MI_AVR_ADD:
        case MI_AVR_SUB:
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if ((ins->op == MI_AVR_SUB || ins->op == MI_AVR_XOR) && a == b) {
                emit_clr(ctx, d);
                return;
            }
            if (ins->op == MI_AVR_ADD && d == a && a == b) {
                emit_rla(ctx, d);
                return;
            }
            uint32_t op = (ins->op == MI_AVR_ADD) ? MSP_OP_ADD
                        : (ins->op == MI_AVR_SUB) ? MSP_OP_SUB
                        : (ins->op == MI_AVR_AND) ? MSP_OP_AND
                        : (ins->op == MI_AVR_OR)  ? MSP_OP_BIS : MSP_OP_XOR;
            if (d == a) {
                emit_f1_rr(ctx, op, false, b, d);
            } else if (d == b && ins->op != MI_AVR_SUB) {
                emit_f1_rr(ctx, op, false, a, d);
            } else if (d == b) {
                /* d = a - d */
                MPReg t = pick_tmp(d, a, MREG_NONE);
                emit_f1_rr(ctx, MSP_OP_MOV, false, d, t);
                emit_f1_rr(ctx, MSP_OP_MOV, false, a, d);
                emit_f1_rr(ctx, MSP_OP_SUB, false, t, d);
            } else {
                emit_f1_rr(ctx, MSP_OP_MOV, false, a, d);
                emit_f1_rr(ctx, op, false, b, d);
            }
            return;
        }

        case MI_AVR_ADDI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            int16_t imm = (int16_t)ins->ops[2].u.imm;
            if (d != a) emit_f1_rr(ctx, MSP_OP_MOV, false, a, d);
            if (imm > 0) {
                emit_f1_ir(ctx, MSP_OP_ADD, false, (uint16_t)imm, d);
            } else if (imm < 0) {
                emit_f1_ir(ctx, MSP_OP_SUB, false, (uint16_t)(-(int32_t)imm), d);
            }
            return;
        }

        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint16_t imm = (uint16_t)(ins->ops[2].u.imm & 0xFFFF);
            if (ins->op == MI_AVR_ANDI && imm == 0u) {
                emit_clr(ctx, d);
                return;
            }
            if (ins->op == MI_AVR_ANDI && imm == 0xFFu) {
                emit_f1_rr(ctx, MSP_OP_MOV, true, a, d);
                return;
            }
            if (ins->op == MI_AVR_ORI && imm == 0xFFFFu) {
                emit_f1_ir(ctx, MSP_OP_MOV, false, 0xFFFFu, d);
                return;
            }
            if (d != a) emit_f1_rr(ctx, MSP_OP_MOV, false, a, d);
            if ((ins->op == MI_AVR_ANDI && imm == 0xFFFFu) ||
                ((ins->op == MI_AVR_ORI || ins->op == MI_AVR_XORI) && imm == 0u)) {
                return;
            }
            if (ins->op == MI_AVR_ANDI) {
                uint16_t nimm = (uint16_t)~imm;
                if (nimm == 1u || nimm == 2u || nimm == 4u || nimm == 8u) {
                    emit_f1_ir(ctx, MSP_OP_BIC, false, nimm, d);
                    return;
                }
            }
            if (ins->op == MI_AVR_XORI && imm == 0xFFFFu) {
                emit_inv(ctx, d);
                return;
            }
            uint32_t op = (ins->op == MI_AVR_ANDI) ? MSP_OP_AND
                        : (ins->op == MI_AVR_ORI)  ? MSP_OP_BIS : MSP_OP_XOR;
            emit_f1_ir(ctx, op, false, imm, d);
            return;
        }

        case MI_AVR_MUL: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            MPReg ta = pick_tmp(d, b, MREG_NONE);
            MPReg tb = pick_tmp(d, ta, MREG_NONE);
            if (ta == a && tb == b) {
                /* already in place */
            } else if (tb == a) {
                emit_f1_rr(ctx, MSP_OP_MOV, false, a, d);
                emit_f1_rr(ctx, MSP_OP_MOV, false, b, tb);
                emit_f1_rr(ctx, MSP_OP_MOV, false, d, ta);
            } else {
                if (ta != a) emit_f1_rr(ctx, MSP_OP_MOV, false, a, ta);
                if (tb != b) emit_f1_rr(ctx, MSP_OP_MOV, false, b, tb);
            }
            emit_clr(ctx, d);
            uint64_t lp_pos = cur_pos(ctx);
            emit_f1_ir(ctx, MSP_OP_BIT, false, 1u, tb);
            uint64_t j_sk = emit_local_jcc_fwd(ctx, MSP_JZ);
            emit_f1_rr(ctx, MSP_OP_ADD, false, ta, d);
            patch_local_jcc_here(ctx, j_sk, MSP_JZ);
            emit_rla(ctx, ta);
            emit_clrc(ctx);
            emit_f2_r(ctx, MSP_OP2_RRC, false, tb);
            emit_local_jcc_back(ctx, MSP_JNZ, lp_pos);
            return;
        }

        case MI_AVR_MUL_WIDE: {
            MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
            MPReg lhs = ins->ops[2].u.preg, rhs = ins->ops[3].u.preg;
            emit_f2_r(ctx, MSP_OP2_PUSH, false, lhs);
            emit_f2_r(ctx, MSP_OP2_PUSH, false, rhs);
            emit_f1_ir(ctx, MSP_OP_SUB, false, 4u, MSP_SP);
            /* 0(r1) = mul_hi, 2(r1) = sign_neg, 4(r1) = rhs, 6(r1) = lhs */
            emit_f1_im(ctx, MSP_OP_MOV, false, 0u, MSP_SP, 0);
            emit_f1_im(ctx, MSP_OP_MOV, false, 0u, MSP_SP, 2);
            if (ins->is_signed) {
                emit_f1_im(ctx, MSP_OP_CMP, false, 0u, MSP_SP, 6);
                uint64_t j_p1 = emit_local_jcc_fwd(ctx, MSP_JGE);
                emit_f1_im(ctx, MSP_OP_XOR, false, 0xFFFFu, MSP_SP, 6);
                emit_f1_im(ctx, MSP_OP_ADD, false, 1u,      MSP_SP, 6);
                emit_f1_im(ctx, MSP_OP_XOR, false, 1u,      MSP_SP, 2);
                patch_local_jcc_here(ctx, j_p1, MSP_JGE);

                emit_f1_im(ctx, MSP_OP_CMP, false, 0u, MSP_SP, 4);
                uint64_t j_p2 = emit_local_jcc_fwd(ctx, MSP_JGE);
                emit_f1_im(ctx, MSP_OP_XOR, false, 0xFFFFu, MSP_SP, 4);
                emit_f1_im(ctx, MSP_OP_ADD, false, 1u,      MSP_SP, 4);
                emit_f1_im(ctx, MSP_OP_XOR, false, 1u,      MSP_SP, 2);
                patch_local_jcc_here(ctx, j_p2, MSP_JGE);
            }
            emit_clr(ctx, dlo);
            emit_clr(ctx, dhi);
            uint64_t lp_pos = cur_pos(ctx);
            emit_f1_im(ctx, MSP_OP_BIT, false, 1u, MSP_SP, 4);
            uint64_t j_sk = emit_local_jcc_fwd(ctx, MSP_JZ);
            emit_f1_mr(ctx, MSP_OP_ADD,  false, MSP_SP, 6, dlo);
            emit_f1_mr(ctx, MSP_OP_ADDC, false, MSP_SP, 0, dhi);
            patch_local_jcc_here(ctx, j_sk, MSP_JZ);
            emit_f1_mm(ctx, MSP_OP_ADD,  false, MSP_SP, 6, MSP_SP, 6);
            emit_f1_mm(ctx, MSP_OP_ADDC, false, MSP_SP, 0, MSP_SP, 0);
            emit_clrc(ctx);
            emit_f2_m(ctx, MSP_OP2_RRC, false, MSP_SP, 4);
            emit_local_jcc_back(ctx, MSP_JNZ, lp_pos);
            if (ins->is_signed) {
                emit_f1_im(ctx, MSP_OP_CMP, false, 0u, MSP_SP, 2);
                uint64_t j_dn = emit_local_jcc_fwd(ctx, MSP_JZ);
                emit_inv(ctx, dlo);
                emit_inv(ctx, dhi);
                emit_inc(ctx, dlo);
                emit_adc(ctx, dhi);
                patch_local_jcc_here(ctx, j_dn, MSP_JZ);
            }
            emit_f1_ir(ctx, MSP_OP_ADD, false, 8u, MSP_SP);
            return;
        }

        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            uint32_t s = (uint32_t)ins->ops[2].u.imm & 15u;
            if (d != a) emit_f1_rr(ctx, MSP_OP_MOV, false, a, d);
            if (s == 15u) {
                if (ins->op == MI_AVR_SARI) {
                    emit_rla(ctx, d);
                    emit_f1_rr(ctx, MSP_OP_SUBC, false, d, d);
                    emit_inv(ctx, d);
                    return;
                }
                if (ins->op == MI_AVR_SHRI) {
                    emit_rla(ctx, d);
                    emit_clr(ctx, d);
                    emit_adc(ctx, d);
                    return;
                }
                if (ins->op == MI_AVR_SHLI) {
                    emit_f2_r(ctx, MSP_OP2_RRC, false, d);
                    emit_clr(ctx, d);
                    emit_f2_r(ctx, MSP_OP2_RRC, false, d);
                    return;
                }
            }
            if (ins->op == MI_AVR_SHRI && s >= 8u) {
                emit_f2_r(ctx, MSP_OP2_SWPB, false, d);
                emit_f1_rr(ctx, MSP_OP_MOV, true, d, d);
                s -= 8u;
            } else if (ins->op == MI_AVR_SHLI && s >= 8u) {
                emit_f2_r(ctx, MSP_OP2_SWPB, false, d);
                emit_f1_ir(ctx, MSP_OP_AND, false, 0xFF00u, d);
                s -= 8u;
            } else if (ins->op == MI_AVR_SARI && s >= 8u) {
                emit_f2_r(ctx, MSP_OP2_SWPB, false, d);
                emit_f2_r(ctx, MSP_OP2_SXT, false, d);
                s -= 8u;
            }
            for (uint32_t k = 0u; k < s; ++k) {
                if (ins->op == MI_AVR_SHLI) {
                    emit_rla(ctx, d);
                } else if (ins->op == MI_AVR_SHRI) {
                    emit_clrc(ctx);
                    emit_f2_r(ctx, MSP_OP2_RRC, false, d);
                } else {
                    emit_f2_r(ctx, MSP_OP2_RRA, false, d);
                }
            }
            return;
        }

        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, cnt = ins->ops[2].u.preg;
            MPReg tc = pick_tmp(d, a, MREG_NONE);
            if (tc != cnt) emit_f1_rr(ctx, MSP_OP_MOV, false, cnt, tc);
            if (d != a)    emit_f1_rr(ctx, MSP_OP_MOV, false, a, d);
            emit_f1_ir(ctx, MSP_OP_AND, false, 15u, tc);
            uint64_t j_dn = emit_local_jcc_fwd(ctx, MSP_JZ);
            uint64_t lp_pos = cur_pos(ctx);
            if (ins->op == MI_AVR_SHL) {
                emit_rla(ctx, d);
            } else if (ins->op == MI_AVR_SHR) {
                emit_clrc(ctx);
                emit_f2_r(ctx, MSP_OP2_RRC, false, d);
            } else {
                emit_f2_r(ctx, MSP_OP2_RRA, false, d);
            }
            emit_dec(ctx, tc);
            emit_local_jcc_back(ctx, MSP_JNZ, lp_pos);
            patch_local_jcc_here(ctx, j_dn, MSP_JZ);
            return;
        }

        case MI_AVR_FSHR16I: {
            /* d = (a >> k) | (b << (16 - k)), ops[1]=b (hi), ops[2]=a (lo), ops[3]=k (1..15). */
            MPReg d = ins->ops[0].u.preg, b = ins->ops[1].u.preg, a = ins->ops[2].u.preg;
            uint32_t k = (uint32_t)ins->ops[3].u.imm & 15u;
            if (k == 8u && d == a && d == b) {
                emit_f2_r(ctx, MSP_OP2_SWPB, false, d);
                return;
            }
            MPReg t = pick_tmp(d, a, b);
            if (t == MREG_NONE) t = MSP_R12;
            emit_f2_r(ctx, MSP_OP2_PUSH, false, t);
            if (k == 8u) {
                emit_f1_rr(ctx, MSP_OP_MOV, true, b, t);
                emit_f2_r(ctx, MSP_OP2_SWPB, false, t);
                if (d != a) emit_f1_rr(ctx, MSP_OP_MOV, false, a, d);
                emit_f2_r(ctx, MSP_OP2_SWPB, false, d);
                emit_f1_rr(ctx, MSP_OP_MOV, true, d, d);
                emit_f1_rr(ctx, MSP_OP_BIS, false, t, d);
            } else if (k >= 1u && k <= 4u) {
                emit_f1_rr(ctx, MSP_OP_MOV, false, b, t);
                if (d != a) emit_f1_rr(ctx, MSP_OP_MOV, false, a, d);
                for (uint32_t i = 0u; i < k; ++i) {
                    emit_f2_r(ctx, MSP_OP2_RRC, false, t);
                    emit_f2_r(ctx, MSP_OP2_RRC, false, d);
                }
            } else if (k >= 12u && k <= 15u) {
                uint32_t s = 16u - k;
                emit_f1_rr(ctx, MSP_OP_MOV, false, a, t);
                if (d != b) emit_f1_rr(ctx, MSP_OP_MOV, false, b, d);
                for (uint32_t i = 0u; i < s; ++i) {
                    emit_rla(ctx, t);
                    emit_rlc(ctx, d);
                }
            } else if (k >= 5u && k <= 7u) {
                uint32_t s = 8u - k;
                if (d == a && d == b) {
                    emit_f1_rr(ctx, MSP_OP_MOV, false, a, t);
                    emit_f2_r(ctx, MSP_OP2_SWPB, false, t);
                    emit_f2_r(ctx, MSP_OP2_SWPB, false, d);
                } else {
                    bool push_a = (d == a);
                    if (push_a) emit_f2_r(ctx, MSP_OP2_PUSH, false, d);
                    emit_f1_rr(ctx, MSP_OP_MOV, true, b, t);
                    emit_f2_r(ctx, MSP_OP2_SWPB, false, t);
                    if (d != a) emit_f1_rr(ctx, MSP_OP_MOV, false, a, d);
                    emit_f2_r(ctx, MSP_OP2_SWPB, false, d);
                    emit_f1_rr(ctx, MSP_OP_MOV, true, d, d);
                    emit_f1_rr(ctx, MSP_OP_BIS, false, t, d);
                    if (push_a) {
                        emit_pop(ctx, t);
                        emit_f2_r(ctx, MSP_OP2_SWPB, false, t);
                    } else {
                        emit_f1_rr(ctx, MSP_OP_MOV, false, a, t);
                        emit_f2_r(ctx, MSP_OP2_SWPB, false, t);
                    }
                }
                for (uint32_t i = 0u; i < s; ++i) {
                    emit_rla(ctx, t);
                    emit_rlc(ctx, d);
                }
            } else {
                /* 9 <= k <= 11 */
                uint32_t r = k - 8u;
                if (d == a && d == b) {
                    emit_f1_rr(ctx, MSP_OP_MOV, false, b, t);
                    emit_f2_r(ctx, MSP_OP2_SWPB, false, t);
                    emit_f2_r(ctx, MSP_OP2_SWPB, false, d);
                } else {
                    bool push_b = (d == b);
                    if (push_b) emit_f2_r(ctx, MSP_OP2_PUSH, false, d);
                    emit_f1_rr(ctx, MSP_OP_MOV, true, b, t);
                    emit_f2_r(ctx, MSP_OP2_SWPB, false, t);
                    if (d != a) emit_f1_rr(ctx, MSP_OP_MOV, false, a, d);
                    emit_f2_r(ctx, MSP_OP2_SWPB, false, d);
                    emit_f1_rr(ctx, MSP_OP_MOV, true, d, d);
                    emit_f1_rr(ctx, MSP_OP_BIS, false, t, d);
                    if (push_b) {
                        emit_pop(ctx, t);
                        emit_f2_r(ctx, MSP_OP2_SWPB, false, t);
                    } else {
                        emit_f1_rr(ctx, MSP_OP_MOV, false, b, t);
                        emit_f2_r(ctx, MSP_OP2_SWPB, false, t);
                    }
                }
                for (uint32_t i = 0u; i < r; ++i) {
                    emit_f2_r(ctx, MSP_OP2_RRC, false, t);
                    emit_f2_r(ctx, MSP_OP2_RRC, false, d);
                }
            }
            emit_pop(ctx, t);
            return;
        }

        case MI_AVR_ADD_CY: {
            MPReg d = ins->ops[0].u.preg, h0 = ins->ops[1].u.preg;
            MPReg ca = ins->ops[2].u.preg, cb = ins->ops[3].u.preg;
            emit_f1_rr(ctx, MSP_OP_CMP, false, cb, ca);
            if (d != h0) emit_f1_rr(ctx, MSP_OP_MOV, false, h0, d);
            if (ins->is_signed) {
                emit_f1_ir(ctx, MSP_OP_SUBC, false, 0u, d);
            } else {
                uint64_t j_sk = emit_local_jcc_fwd(ctx, MSP_JC);
                emit_inc(ctx, d);
                patch_local_jcc_here(ctx, j_sk, MSP_JC);
            }
            return;
        }

        case MI_AVR_SEXT8: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            if (d != a) emit_f1_rr(ctx, MSP_OP_MOV, false, a, d);
            emit_f2_r(ctx, MSP_OP2_SXT, false, d);
            return;
        }

        case MI_AVR_ZEXT8: {
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg;
            emit_f1_rr(ctx, MSP_OP_MOV, true, a, d);
            return;
        }

        case MI_AVR_CMP_SET: {
            MPReg d = ins->ops[0].u.preg, lhs = ins->ops[1].u.preg;
            MCond cc = ins->ops[3].u.cond;
            MspJcc j_true = MSP_JZ;
            if (ins->ops[2].kind == MOP_IMM) {
                uint16_t cmp_imm = 0u;
                MspJcc j_inv = MSP_JNZ;
                MspCmpImmKind k = msp_prepare_cmp_imm(cc, (uint16_t)(ins->ops[2].u.imm & 0xFFFF),
                                                      &cmp_imm, &j_true, &j_inv);
                (void)j_inv;
                if (k == MSP_CMP_IMM_ALWAYS_FALSE) {
                    emit_clr(ctx, d);
                    return;
                }
                if (k == MSP_CMP_IMM_ALWAYS_TRUE) {
                    emit_f1_ir(ctx, MSP_OP_MOV, false, 1u, d);
                    return;
                }
                if (cmp_imm == 0u && j_true == MSP_JL) {
                    if (d != lhs) emit_f1_rr(ctx, MSP_OP_MOV, false, lhs, d);
                    emit_rla(ctx, d);
                    emit_clr(ctx, d);
                    emit_adc(ctx, d);
                    return;
                }
                emit_f1_ir(ctx, MSP_OP_CMP, false, cmp_imm, lhs);
            } else {
                MPReg rhs = ins->ops[2].u.preg;
                bool swap = false;
                MspJcc j_inv = MSP_JNZ;
                msp_reg_cmp_jcc(cc, &swap, &j_true, &j_inv);
                (void)j_inv;
                if (swap) emit_f1_rr(ctx, MSP_OP_CMP, false, lhs, rhs);
                else      emit_f1_rr(ctx, MSP_OP_CMP, false, rhs, lhs);
            }
            if (j_true == MSP_JC) {
                emit_clr(ctx, d);
                emit_adc(ctx, d);
                return;
            }
            if (j_true == MSP_JNC) {
                emit_clr(ctx, d);
                emit_f1_ir(ctx, MSP_OP_SUBC, false, 0u, d);
                emit_f1_ir(ctx, MSP_OP_AND,  false, 1u, d);
                return;
            }
            emit_f1_ir(ctx, MSP_OP_MOV, false, 1u, d);
            uint64_t j_cm = emit_local_jcc_fwd(ctx, j_true);
            emit_clr(ctx, d);
            patch_local_jcc_here(ctx, j_cm, j_true);
            return;
        }

        case MI_AVR_SELECT: {
            MPReg d = ins->ops[0].u.preg, cond = ins->ops[1].u.preg;
            MPReg tv = ins->ops[2].u.preg, fv = ins->ops[3].u.preg;
            if (d == tv && d == fv) return;
            emit_tst(ctx, cond);
            if (d == fv) {
                uint64_t j_d = emit_local_jcc_fwd(ctx, MSP_JZ);
                emit_f1_rr(ctx, MSP_OP_MOV, false, tv, d);
                patch_local_jcc_here(ctx, j_d, MSP_JZ);
                return;
            }
            if (d == tv) {
                uint64_t j_d = emit_local_jcc_fwd(ctx, MSP_JNZ);
                emit_f1_rr(ctx, MSP_OP_MOV, false, fv, d);
                patch_local_jcc_here(ctx, j_d, MSP_JNZ);
                return;
            }
            uint64_t j_f = emit_local_jcc_fwd(ctx, MSP_JZ);
            emit_f1_rr(ctx, MSP_OP_MOV, false, tv, d);
            uint64_t j_d = emit_local_jcc_fwd(ctx, MSP_JMP);
            patch_local_jcc_here(ctx, j_f, MSP_JZ);
            emit_f1_rr(ctx, MSP_OP_MOV, false, fv, d);
            patch_local_jcc_here(ctx, j_d, MSP_JMP);
            return;
        }

        case MI_AVR_ATOMIC_LD: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            bool bw = (ins->width == 1u);
            emit_f2_r(ctx, MSP_OP2_PUSH, false, MSP_SR);
            emit_dint(ctx);
            emit_nop(ctx);
            emit_f1_mr(ctx, MSP_OP_MOV, bw, p, 0, d);
            emit_pop(ctx, MSP_SR);
            return;
        }

        case MI_AVR_ATOMIC_ST: {
            MPReg v = ins->ops[0].u.preg, p = ins->ops[1].u.preg;
            bool bw = (ins->width == 1u);
            emit_f2_r(ctx, MSP_OP2_PUSH, false, MSP_SR);
            emit_dint(ctx);
            emit_nop(ctx);
            emit_f1_rm(ctx, MSP_OP_MOV, bw, v, p, 0);
            emit_pop(ctx, MSP_SR);
            return;
        }

        case MI_AVR_ATOMIC_RMW: {
            MPReg d = ins->ops[0].u.preg, p = ins->ops[1].u.preg, v = ins->ops[2].u.preg;
            bool bw = (ins->width == 1u);
            emit_f2_r(ctx, MSP_OP2_PUSH, false, MSP_SR);
            emit_dint(ctx);
            emit_nop(ctx);
            emit_f1_mr(ctx, MSP_OP_MOV, bw, p, 0, d);
            if ((PirRmwOp)ins->aux_id == PIR_RMW_XCHG) {
                emit_f1_rm(ctx, MSP_OP_MOV, bw, v, p, 0);
                emit_pop(ctx, MSP_SR);
                return;
            }
            MPReg nv = pick_tmp(d, p, v);
            bool save_r12 = (nv == MREG_NONE);
            if (save_r12) {
                nv = MSP_R12;
                emit_f2_r(ctx, MSP_OP2_PUSH, false, MSP_R12);
            }
            emit_f1_rr(ctx, MSP_OP_MOV, false, d, nv);
            switch ((unsigned)ins->aux_id) {
                case PIR_RMW_ADD:
                    emit_f1_rr(ctx, MSP_OP_ADD, false, v, nv);
                    break;
                case PIR_RMW_SUB:
                    emit_f1_rr(ctx, MSP_OP_SUB, false, v, nv);
                    break;
                case PIR_RMW_AND:
                    emit_f1_rr(ctx, MSP_OP_AND, false, v, nv);
                    break;
                case PIR_RMW_OR:
                    emit_f1_rr(ctx, MSP_OP_BIS, false, v, nv);
                    break;
                case PIR_RMW_XOR:
                    emit_f1_rr(ctx, MSP_OP_XOR, false, v, nv);
                    break;
                case PIR_RMW_NAND:
                    emit_f1_rr(ctx, MSP_OP_AND, false, v, nv);
                    emit_inv(ctx, nv);
                    break;
                case PIR_RMW_MIN_S:
                case PIR_RMW_MAX_S:
                case PIR_RMW_MIN_U:
                case PIR_RMW_MAX_U: {
                    MspJcc j_keep = ((PirRmwOp)ins->aux_id == PIR_RMW_MIN_S) ? MSP_JL
                                  : ((PirRmwOp)ins->aux_id == PIR_RMW_MAX_S) ? MSP_JGE
                                  : ((PirRmwOp)ins->aux_id == PIR_RMW_MIN_U) ? MSP_JNC : MSP_JC;
                    emit_f1_rr(ctx, MSP_OP_CMP, bw, v, nv);
                    uint64_t j_rmw = emit_local_jcc_fwd(ctx, j_keep);
                    emit_f1_rr(ctx, MSP_OP_MOV, false, v, nv);
                    patch_local_jcc_here(ctx, j_rmw, j_keep);
                    break;
                }
                case PIR_RMW_XCHG:
                default:
                    emit_f1_rr(ctx, MSP_OP_MOV, false, v, nv);
                    break;
            }
            emit_f1_rm(ctx, MSP_OP_MOV, bw, nv, p, 0);
            if (save_r12) {
                emit_pop(ctx, MSP_R12);
            }
            emit_pop(ctx, MSP_SR);
            return;
        }

        case MI_AVR_ATOMIC_CAS: {
            MPReg d_old = ins->ops[0].u.preg, d_ok = ins->ops[1].u.preg;
            MPReg p = ins->ops[2].u.preg, exp = ins->ops[3].u.preg, des = ins->ops[4].u.preg;
            bool bw = (ins->width == 1u);
            emit_f2_r(ctx, MSP_OP2_PUSH, false, MSP_SR);
            emit_dint(ctx);
            emit_nop(ctx);
            emit_f1_mr(ctx, MSP_OP_MOV, bw, p, 0, d_old);
            emit_f1_rr(ctx, MSP_OP_CMP, false, exp, d_old);
            uint64_t j_f = emit_local_jcc_fwd(ctx, MSP_JNZ);
            emit_f1_rm(ctx, MSP_OP_MOV, bw, des, p, 0);
            emit_f1_ir(ctx, MSP_OP_MOV, false, 1u, d_ok);
            uint64_t j_d = emit_local_jcc_fwd(ctx, MSP_JMP);
            patch_local_jcc_here(ctx, j_f, MSP_JNZ);
            emit_clr(ctx, d_ok);
            patch_local_jcc_here(ctx, j_d, MSP_JMP);
            emit_pop(ctx, MSP_SR);
            return;
        }

        case MI_AVR_JMP:
            emit_jump_blk(ctx, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z: {
            uint32_t tb = redir_blk(ctx, ins->ops[1].u.block_id);
            emit_tst(ctx, ins->ops[0].u.preg);
            emit_cond_jump_blk(ctx,
                               (ins->op == MI_AVR_BR_NZ) ? MSP_JNZ : MSP_JZ,
                               (ins->op == MI_AVR_BR_NZ) ? MSP_JZ  : MSP_JNZ,
                               tb);
            return;
        }

        case MI_AVR_BR_CMP:
            emit_cmp_jcc(ctx, ins->ops[0].u.preg, &ins->ops[1],
                         ins->ops[2].u.cond,
                         redir_blk(ctx, ins->ops[3].u.block_id));
            return;

        case MI_AVR_CALL:
            emit_call_sym(ctx, ins->ops[0].u.sym.name);
            return;

        case MI_AVR_ICALL:
            emit_f2_r(ctx, MSP_OP2_CALL, false, ins->ops[0].u.preg);
            return;

        case MI_AVR_SWITCH_TBL: {
            MPReg idx = ins->ops[0].u.preg;
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b = redir_blk(ctx, jt->default_blk);
            MPReg t = pick_tmp(idx, MREG_NONE, MREG_NONE);
            emit_f1_ir(ctx, MSP_OP_CMP, false, (uint16_t)jt->num_entries, idx);
            emit_cond_jump_blk(ctx, MSP_JC, MSP_JNC, def_b);
            emit_f1_rr(ctx, MSP_OP_MOV, false, idx, t);
            emit_rla(ctx, t);
            /* mov jt_addr(t), r0  (Format I MOV, sreg=t, ad=0, bw=0, as=1, dreg=r0) */
            emit_f1(ctx, MSP_OP_MOV, rnum(t), 0u, false, 1u, rnum(MSP_PC));
            uint64_t jt_ref_pos = cur_pos(ctx);
            emit16(ctx, 0u);
            pir_obj_sec_align(ctx->obj, ctx->cur_sec, 2u);
            uint64_t jt_pos = cur_pos(ctx);
            add_fixup(ctx, MSP_FIX_ABS16_OFF, jt_ref_pos, MSP_JMP, 0u,
                      (int64_t)(jt_pos - ctx->fn_start));
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                uint64_t ent_pos = cur_pos(ctx);
                emit16(ctx, 0u);
                add_fixup(ctx, MSP_FIX_ABS16_BLK, ent_pos, MSP_JMP,
                          redir_blk(ctx, jt->targets[k]), 0);
            }
            return;
        }

        case MI_AVR_RET:
            emit_ret(ctx);
            return;

        case MI_AVR_TRAP:
            /* Illegal 16-bit opcode 0x0000 -> caught by MSP430 simulator/trap handler (exit 132). */
            emit16(ctx, 0x0000u);
            return;

        default:
            pir_asm_unexpected_op("msp430", ins->op);
    }
}

/* =========================================================================
 * Size Estimation, Register Liveness, and Peephole Folding
 * ========================================================================= */

static uint32_t msp_est_inst_bytes(const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:             return 0u;
        case MI_AVR_MOV:
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_IN_SP:
        case MI_AVR_OUT_SP:
        case MI_AVR_ICALL:
        case MI_AVR_RET:
        case MI_AVR_ZEXT8:
        case MI_AVR_TRAP:        return 2u;
        case MI_AVR_LI:
        case MI_AVR_SYM_ADDR:
        case MI_AVR_ADJ_SP:
        case MI_AVR_ADD:
        case MI_AVR_AND:
        case MI_AVR_OR:
        case MI_AVR_XOR:
        case MI_AVR_SEXT8:
        case MI_AVR_JMP:
        case MI_AVR_CALL:        return 4u;
        case MI_AVR_LD:
            return (ins->width == 2u && ins->aux_width == 1u) ? 14u : 4u;
        case MI_AVR_ST:
            return (ins->width == 2u && ins->aux_width == 1u) ? 16u : 4u;
        case MI_AVR_SUB:
        case MI_AVR_ADDI:
        case MI_AVR_ANDI:
        case MI_AVR_ORI:
        case MI_AVR_XORI:        return 6u;
        case MI_AVR_BR_NZ:
        case MI_AVR_BR_Z:        return 8u;
        case MI_AVR_BR_CMP:      return 10u;
        case MI_AVR_ATOMIC_LD:
        case MI_AVR_ATOMIC_ST:   return 14u;
        case MI_AVR_CMP_SET:
        case MI_AVR_SELECT:      return 12u;
        case MI_AVR_SHLI:
        case MI_AVR_SHRI:
        case MI_AVR_SARI: {
            uint32_t s = (uint32_t)ins->ops[2].u.imm & 15u;
            uint32_t b = (ins->ops[0].u.preg != ins->ops[1].u.preg) ? 2u : 0u;
            if (s == 15u) return b + 6u;
            if (s >= 8u) {
                b += (ins->op == MI_AVR_SHLI) ? 6u : 4u;
                s -= 8u;
            }
            b += s * ((ins->op == MI_AVR_SHRI) ? 4u : 2u);
            return b;
        }
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:         return 20u;
        case MI_AVR_FSHR16I:     return 40u;
        case MI_AVR_ADD_CY:      return 8u;
        case MI_AVR_MUL:         return 24u;
        case MI_AVR_ATOMIC_CAS:  return 28u;
        case MI_AVR_ATOMIC_RMW:  return 36u;
        case MI_AVR_MUL_WIDE:    return 112u;
        case MI_AVR_SWITCH_TBL: {
            uint32_t jtid = ins->ops[1].u.jtable_id;
            uint32_t nent = (jtid < mf->jtables.len) ? mf->jtables.data[jtid].num_entries : 0u;
            return 22u + nent * 2u;
        }
        default:                 return 16u;
    }
}

static uint16_t msp_enc_inst_reads(const MInst *ins) {
    if (ins->op == MI_NOP) return 0u;
    uint16_t mask = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use) {
            mask |= (uint16_t)(1u << ((uint32_t)ins->ops[k].u.preg & 15u));
        }
    }
    switch ((unsigned)ins->op) {
        case MI_AVR_CALL:
        case MI_AVR_ICALL:
            mask |= (uint16_t)((1u << MSP_R12) | (1u << MSP_R13) | (1u << MSP_R14) |
                               (1u << MSP_R15) | (1u << MSP_SP));
            break;
        case MI_AVR_RET:
            mask |= 0xF7F2u;
            break;
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_ADJ_SP:
        case MI_AVR_IN_SP:
            mask |= (uint16_t)(1u << MSP_SP);
            break;
        case MI_AVR_TRAP:
            mask = 0xFFFFu;
            break;
        default:
            break;
    }
    return mask;
}

static uint16_t msp_enc_inst_writes(const MInst *ins) {
    if (ins->op == MI_NOP) return 0u;
    uint16_t mask = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
            mask |= (uint16_t)(1u << ((uint32_t)ins->ops[k].u.preg & 15u));
        }
    }
    switch ((unsigned)ins->op) {
        case MI_AVR_CALL:
        case MI_AVR_ICALL:
            mask |= (uint16_t)((1u << MSP_R11) | (1u << MSP_R12) | (1u << MSP_R13) |
                               (1u << MSP_R14) | (1u << MSP_R15));
            break;
        case MI_AVR_OUT_SP:
        case MI_AVR_ADJ_SP:
            mask |= (uint16_t)(1u << MSP_SP);
            break;
        default:
            break;
    }
    return mask;
}

static bool msp_try_encode_mem_cmp_br(MspEncCtx *ctx, const MInst *ld,
                                      const MInst *br, MCond cc, uint32_t tgt_blk) {
    if (ld->op != MI_AVR_LD || ld->width != 2u || ld->aux_width == 1u) return false;
    if (br->op != MI_AVR_BR_CMP || br->ops[1].kind != MOP_PREG) return false;
    MPReg rT = ld->ops[0].u.preg, rB = ld->ops[1].u.preg;
    int16_t disp = (int16_t)ld->ops[2].u.imm;
    MPReg lhs = br->ops[0].u.preg, rhs = br->ops[1].u.preg;
    if (lhs == rhs) return false;

    bool swap = false;
    MspJcc true_j = MSP_JZ, inv_j = MSP_JNZ;
    msp_reg_cmp_jcc(cc, &swap, &true_j, &inv_j);
    MPReg cmp_src = swap ? lhs : rhs;
    MPReg cmp_dst = swap ? rhs : lhs;
    if (cmp_src != rT || cmp_dst == rT) return false;

    emit_f1_mr(ctx, MSP_OP_CMP, false, rB, disp, cmp_dst);
    emit_cond_jump_blk(ctx, true_j, inv_j, tgt_blk);
    return true;
}

/* =========================================================================
 * Function Emission Pass (with 2-Pass Jump Relaxation)
 * ========================================================================= */

static bool msp_emit_function_pass(MspEncCtx *ctx, const MFunc *mf,
                                   const bool *blk_skip, const uint16_t *blk_out,
                                   uint64_t *actual_blk_off) {
    uint32_t nb = mf->blocks.len;

    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        ctx->cur_blk = b;
        actual_blk_off[b] = cur_pos(ctx);

        uint32_t next_b = UINT32_MAX;
        for (uint32_t nb_i = b + 1u; nb_i < nb; ++nb_i) {
            if (!blk_skip || !blk_skip[nb_i]) { next_b = nb_i; break; }
        }

        const MBlock *blk = &mf->blocks.data[b];
        uint32_t n = blk->insts.len;
        if (n == 0u) continue;

        uint16_t *live_after = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
        if (!live_after) abort();
        uint16_t live = blk_out[b];
        for (uint32_t j = n; j-- > 0u; ) {
            const MInst *ins = &blk->insts.data[j];
            live_after[j] = live;
            if (ins->op == MI_NOP) continue;
            live = (uint16_t)((live & (uint16_t)~msp_enc_inst_writes(ins)) | msp_enc_inst_reads(ins));
        }

        uint32_t last_idx = UINT32_MAX, prev_idx = UINT32_MAX;
        for (uint32_t j = n; j-- > 0u; ) {
            if (blk->insts.data[j].op == MI_NOP) continue;
            if (last_idx == UINT32_MAX) last_idx = j;
            else { prev_idx = j; break; }
        }

        bool invert_br = false;
        bool skip_last_jmp = false;
        uint32_t inv_tgt_blk = UINT32_MAX;
        if (last_idx != UINT32_MAX && blk->insts.data[last_idx].op == MI_AVR_JMP) {
            uint32_t f_b = redir_blk(ctx, blk->insts.data[last_idx].ops[0].u.block_id);
            if (f_b == next_b) {
                skip_last_jmp = true;
            } else if (prev_idx != UINT32_MAX) {
                MOpcode pop = blk->insts.data[prev_idx].op;
                if (pop == MI_AVR_BR_CMP || pop == MI_AVR_BR_NZ || pop == MI_AVR_BR_Z) {
                    uint32_t t_op_idx = (pop == MI_AVR_BR_CMP) ? 3u : 1u;
                    uint32_t t_b = redir_blk(ctx, blk->insts.data[prev_idx].ops[t_op_idx].u.block_id);
                    if (t_b == next_b) {
                        invert_br = true;
                        inv_tgt_blk = f_b;
                        skip_last_jmp = true;
                    }
                }
            }
        }

        for (uint32_t j = 0u; j < n; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (skip_last_jmp && j == last_idx) continue;

            uint32_t k = j + 1u;
            while (k < n && (blk->insts.data[k].op == MI_NOP || (skip_last_jmp && k == last_idx))) k++;
            const MInst *nxt = (k < n) ? &blk->insts.data[k] : NULL;

            /* Peephole 0: 32-bit ADD/SUB carry-chain fusion */
            if (nxt && (ins->op == MI_AVR_ADD || ins->op == MI_AVR_SUB) && nxt->op == ins->op) {
                uint32_t k2 = k + 1u;
                while (k2 < n && (blk->insts.data[k2].op == MI_NOP || (skip_last_jmp && k2 == last_idx))) k2++;
                if (k2 < n && blk->insts.data[k2].op == MI_AVR_ADD_CY) {
                    const MInst *i2 = &blk->insts.data[k2];
                    MPReg d_lo = ins->ops[0].u.preg, a_lo = ins->ops[1].u.preg, b_lo = ins->ops[2].u.preg;
                    MPReg h0   = nxt->ops[0].u.preg, a_hi = nxt->ops[1].u.preg, b_hi = nxt->ops[2].u.preg;
                    MPReg d_hi = i2->ops[0].u.preg,  h0_2 = i2->ops[1].u.preg;
                    MPReg ca   = i2->ops[2].u.preg,  cb   = i2->ops[3].u.preg;
                    bool h0_ok = (d_hi == h0) ||
                                 ((live_after[k2] & (uint16_t)(1u << ((uint32_t)h0 & 15u))) == 0u);
                    if (ins->op == MI_AVR_ADD && !i2->is_signed && h0_2 == h0 && h0_ok &&
                        ca == d_lo && (cb == a_lo || cb == b_lo) && cb != d_lo &&
                        h0 != ca && h0 != cb &&
                        d_lo != a_hi && d_lo != b_hi && d_hi != d_lo) {
                        if (d_lo == a_lo) {
                            emit_f1_rr(ctx, MSP_OP_ADD, false, b_lo, d_lo);
                        } else if (d_lo == b_lo) {
                            emit_f1_rr(ctx, MSP_OP_ADD, false, a_lo, d_lo);
                        } else {
                            emit_f1_rr(ctx, MSP_OP_MOV, false, a_lo, d_lo);
                            emit_f1_rr(ctx, MSP_OP_ADD, false, b_lo, d_lo);
                        }
                        if (d_hi == a_hi) {
                            emit_f1_rr(ctx, MSP_OP_ADDC, false, b_hi, d_hi);
                        } else if (d_hi == b_hi) {
                            emit_f1_rr(ctx, MSP_OP_ADDC, false, a_hi, d_hi);
                        } else {
                            emit_f1_rr(ctx, MSP_OP_MOV,  false, a_hi, d_hi);
                            emit_f1_rr(ctx, MSP_OP_ADDC, false, b_hi, d_hi);
                        }
                        j = k2;
                        continue;
                    }
                    if (ins->op == MI_AVR_SUB && i2->is_signed && h0_2 == h0 && h0_ok &&
                        ca == a_lo && cb == b_lo && a_lo != b_lo &&
                        d_lo != a_lo && d_lo != b_lo &&
                        h0 != a_lo && h0 != b_lo &&
                        d_lo != a_hi && d_lo != b_hi && d_hi != d_lo) {
                        bool need_sub_t = (d_hi == b_hi && d_hi != a_hi);
                        MPReg sub_t = need_sub_t ? pick_tmp(d_hi, a_hi, MREG_NONE) : MSP_R11;
                        bool sub_t_ok = !need_sub_t ||
                                        (sub_t != MREG_NONE &&
                                         (sub_t == MSP_R11 ||
                                          (mf->used_callee_gp_mask & (1u << sub_t)) != 0u));
                        if (sub_t_ok) {
                            if (d_lo != a_lo) {
                                emit_f1_rr(ctx, MSP_OP_MOV, false, a_lo, d_lo);
                            }
                            emit_f1_rr(ctx, MSP_OP_SUB, false, b_lo, d_lo);
                            if (d_hi == a_hi) {
                                emit_f1_rr(ctx, MSP_OP_SUBC, false, b_hi, d_hi);
                            } else if (d_hi != b_hi) {
                                emit_f1_rr(ctx, MSP_OP_MOV,  false, a_hi, d_hi);
                                emit_f1_rr(ctx, MSP_OP_SUBC, false, b_hi, d_hi);
                            } else {
                                emit_f1_rr(ctx, MSP_OP_MOV,  false, d_hi, sub_t);
                                emit_f1_rr(ctx, MSP_OP_MOV,  false, a_hi, d_hi);
                                emit_f1_rr(ctx, MSP_OP_SUBC, false, sub_t, d_hi);
                            }
                            j = k2;
                            continue;
                        }
                    }
                }
            }

            /* Peephole 1: LD(w=2, aligned, rT, disp(rB)) + ALU(rD, ...) with rT dead */
            if (nxt && ins->op == MI_AVR_LD && ins->width == 2u && ins->aux_width != 1u &&
                (nxt->op == MI_AVR_ADD || nxt->op == MI_AVR_SUB || nxt->op == MI_AVR_AND ||
                 nxt->op == MI_AVR_OR  || nxt->op == MI_AVR_XOR)) {
                MPReg rT = ins->ops[0].u.preg, rB = ins->ops[1].u.preg;
                int16_t disp = (int16_t)ins->ops[2].u.imm;
                MPReg d = nxt->ops[0].u.preg, a = nxt->ops[1].u.preg, b_r = nxt->ops[2].u.preg;
                bool rT_dead = (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u;
                uint32_t op = (nxt->op == MI_AVR_ADD) ? MSP_OP_ADD
                            : (nxt->op == MI_AVR_SUB) ? MSP_OP_SUB
                            : (nxt->op == MI_AVR_AND) ? MSP_OP_AND
                            : (nxt->op == MI_AVR_OR)  ? MSP_OP_BIS : MSP_OP_XOR;
                if (rT_dead && ((d == a && b_r == rT && d != rT) ||
                                (nxt->op != MI_AVR_SUB && d == b_r && a == rT && d != rT))) {
                    emit_f1_mr(ctx, op, false, rB, disp, d);
                    j = k;
                    continue;
                }
                if (rT_dead && d != a && d != b_r) {
                    if (a == rT && b_r != rT) {
                        emit_f1_mr(ctx, MSP_OP_MOV, false, rB, disp, d);
                        emit_f1_rr(ctx, op, false, b_r, d);
                        j = k;
                        continue;
                    }
                    if (nxt->op != MI_AVR_SUB && b_r == rT && a != rT) {
                        emit_f1_mr(ctx, MSP_OP_MOV, false, rB, disp, d);
                        emit_f1_rr(ctx, op, false, a, d);
                        j = k;
                        continue;
                    }
                }
            }

            /* Peephole 1b: LD(w=2, aligned, rT, disp(rB)) + unary/imm op(rD, rT, ...) with rT dead */
            if (nxt && ins->op == MI_AVR_LD && ins->width == 2u && ins->aux_width != 1u &&
                (nxt->op == MI_AVR_ADDI || nxt->op == MI_AVR_ANDI || nxt->op == MI_AVR_ORI ||
                 nxt->op == MI_AVR_XORI || nxt->op == MI_AVR_SHLI || nxt->op == MI_AVR_SHRI ||
                 nxt->op == MI_AVR_SARI || nxt->op == MI_AVR_SEXT8)) {
                MPReg rT = ins->ops[0].u.preg, rB = ins->ops[1].u.preg;
                int16_t disp = (int16_t)ins->ops[2].u.imm;
                MPReg d = nxt->ops[0].u.preg, a = nxt->ops[1].u.preg;
                bool rT_dead = (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u;
                if (rT_dead && a == rT && d != rT) {
                    emit_f1_mr(ctx, MSP_OP_MOV, false, rB, disp, d);
                    MInst in_place = *nxt;
                    in_place.ops[1].u.preg = d;
                    encode_inst(ctx, mf, &in_place);
                    j = k;
                    continue;
                }
            }

            /* Peephole 2: LD(w=2, aligned, rT, disp(rB)) + BR_CMP(rD, rT) with rT dead */
            if (nxt && ins->op == MI_AVR_LD && ins->width == 2u && ins->aux_width != 1u &&
                nxt->op == MI_AVR_BR_CMP && nxt->ops[1].kind == MOP_PREG) {
                MPReg rT = ins->ops[0].u.preg;
                bool rT_dead = (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u;
                if (rT_dead) {
                    MCond cc = nxt->ops[2].u.cond;
                    uint32_t tb = redir_blk(ctx, nxt->ops[3].u.block_id);
                    if (invert_br && k == prev_idx) {
                        cc = pir_asm_invert_cond(cc);
                        tb = inv_tgt_blk;
                    }
                    if (msp_try_encode_mem_cmp_br(ctx, ins, nxt, cc, tb)) {
                        j = k;
                        continue;
                    }
                }
            }

            /* Peephole 3: LD(disp=0, aligned, rD, @rP) + ADDI(rP, rP, w) -> mov(.b) @rP+, rD */
            if (nxt && ins->op == MI_AVR_LD && (ins->width == 1u || ins->aux_width != 1u) &&
                ins->ops[2].u.imm == 0 && nxt->op == MI_AVR_ADDI) {
                MPReg rD = ins->ops[0].u.preg, rP = ins->ops[1].u.preg;
                if (rD != rP && rP != MSP_PC && rP != MSP_SP && rP != MSP_SR && rP != MSP_CG &&
                    nxt->ops[0].u.preg == rP && nxt->ops[1].u.preg == rP &&
                    (int16_t)nxt->ops[2].u.imm == (int16_t)ins->width) {
                    emit_f1_postinc_r(ctx, MSP_OP_MOV, ins->width == 1u, rP, rD);
                    j = k;
                    continue;
                }
            }

            /* Peephole 4: LI(rT, imm) + ST(aligned, rT, disp(rB)) with rT dead -> mov(.b) #imm, disp(rB) */
            if (nxt && ins->op == MI_AVR_LI && nxt->op == MI_AVR_ST &&
                (nxt->width == 1u || nxt->aux_width != 1u)) {
                MPReg rT = ins->ops[0].u.preg;
                MPReg st_s = nxt->ops[0].u.preg, st_b = nxt->ops[1].u.preg;
                if (st_s == rT && st_b != rT &&
                    (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u) {
                    uint16_t iv = (uint16_t)(ins->ops[1].u.imm & 0xFFFF);
                    int16_t disp = (int16_t)nxt->ops[2].u.imm;
                    emit_f1_im(ctx, MSP_OP_MOV, nxt->width == 1u, iv, st_b, disp);
                    j = k;
                    continue;
                }
            }

            /* Inverted conditional branch before elided JMP */
            if (invert_br && j == prev_idx) {
                if (ins->op == MI_AVR_BR_CMP) {
                    emit_cmp_jcc(ctx, ins->ops[0].u.preg, &ins->ops[1],
                                 pir_asm_invert_cond(ins->ops[2].u.cond),
                                 inv_tgt_blk);
                    continue;
                }
                if (ins->op == MI_AVR_BR_NZ || ins->op == MI_AVR_BR_Z) {
                    emit_tst(ctx, ins->ops[0].u.preg);
                    emit_cond_jump_blk(ctx,
                                       (ins->op == MI_AVR_BR_NZ) ? MSP_JZ  : MSP_JNZ,
                                       (ins->op == MI_AVR_BR_NZ) ? MSP_JNZ : MSP_JZ,
                                       inv_tgt_blk);
                    continue;
                }
            }

            encode_inst(ctx, mf, ins);
        }

        free(live_after);
    }

    return !ctx->encode_err;
}

/* =========================================================================
 * PirCodeEmitter Callbacks & Entry Point
 * ========================================================================= */

static PirObjSymBind msp_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool msp_obj_emit_header(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    MspEncCtx *ctx = (MspEncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool msp_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    MspEncCtx *ctx = (MspEncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx = mf->fn_index;

    uint32_t nb = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_AVR_JMP, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    uint32_t *blk_est_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint64_t *actual_blk_off = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    if (!blk_est_off || !actual_blk_off) abort();
    uint32_t cur_off = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        blk_est_off[b] = cur_off;
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            cur_off += msp_est_inst_bytes(mf, &blk->insts.data[j]);
        }
    }
    blk_est_off[nb] = cur_off;
    ctx->blk_est_off = blk_est_off;

    /* Inter-block physical register liveness (backward fixed-point over CFG). */
    uint16_t *blk_use = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    uint16_t *blk_def = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    uint16_t *blk_in  = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    uint16_t *blk_out = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    if (!blk_use || !blk_def || !blk_in || !blk_out) abort();
    const uint16_t non_scratch_mask =
        (uint16_t)(0xFFFFu & ~((1u << MSP_R9) | (1u << MSP_R10) | (1u << MSP_R11)));
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint16_t u = 0u, d = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            u |= (uint16_t)(msp_enc_inst_reads(ins) & (uint16_t)~d);
            d |= msp_enc_inst_writes(ins);
        }
        blk_use[b] = u;
        blk_def[b] = d;
        blk_in[b]  = u;
    }
    bool live_changed = true;
    while (live_changed) {
        live_changed = false;
        for (uint32_t b = nb; b-- > 0u; ) {
            const MBlock *blk = &mf->blocks.data[b];
            uint16_t out_m = 0u;
            if (blk->succs.len > 0u) {
                for (uint32_t si = 0u; si < blk->succs.len; ++si) {
                    uint32_t sb = blk->succs.data[si];
                    if (sb < nb) out_m |= blk_in[sb];
                }
            } else {
                bool ends_term = false;
                for (uint32_t j = blk->insts.len; j-- > 0u; ) {
                    MOpcode op = blk->insts.data[j].op;
                    if (op == MI_NOP) continue;
                    ends_term = (op == MI_AVR_RET || op == MI_AVR_TRAP);
                    break;
                }
                if (!ends_term) out_m = non_scratch_mask;
            }
            out_m &= non_scratch_mask;
            uint16_t in_m = (uint16_t)(blk_use[b] | (out_m & (uint16_t)~blk_def[b]));
            if (out_m != blk_out[b] || in_m != blk_in[b]) {
                blk_out[b] = out_m;
                blk_in[b]  = in_m;
                live_changed = true;
            }
        }
    }

    /* MSP430 instructions are 16-bit word-aligned. */
    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 2u);
    uint64_t fn_start = cur_pos(ctx);
    ctx->fn_start     = fn_start;
    uint32_t fn_sym   = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, msp_bind(fn->linkage), PIR_SYM_FUNC);
    uint32_t sec_start_relocs = ctx->obj->secs[ctx->cur_sec].reloc_len;

    bool ok = false;
    for (uint32_t rlvl = 0u; rlvl < 2u; ++rlvl) {
        ctx->obj->secs[ctx->cur_sec].len       = fn_start;
        ctx->obj->secs[ctx->cur_sec].reloc_len = sec_start_relocs;
        ctx->fix_len     = 0u;
        ctx->encode_err  = false;
        ctx->relax_level = rlvl;
        if (nb > 0u) {
            memset(actual_blk_off, 0, ((size_t)nb + 1u) * sizeof(uint64_t));
        }

        if (!msp_emit_function_pass(ctx, mf, blk_skip, blk_out, actual_blk_off)) {
            ok = false;
            break;
        }

        /* Patch all 10-bit signed word-offset Format III block jumps; retry relaxed on overflow. */
        bool jmp_overflow = false;
        for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
            const MspFixup *fx = &ctx->fixups[fi];
            if (fx->kind != MSP_FIX_JMP10) continue;
            if (!patch_jcc_target(ctx, fx->pos, fx->cc, actual_blk_off[fx->target_b])) {
                jmp_overflow = true;
            }
        }
        if (jmp_overflow) {
            continue;
        }

        /* Emit R_MSP430_16_BYTE relocations for far jumps and switch jump tables via local anchor. */
        uint32_t fn_base_sym = UINT32_MAX;
        for (uint32_t fi = 0u; fi < ctx->fix_len; ++fi) {
            const MspFixup *fx = &ctx->fixups[fi];
            if (fx->kind != MSP_FIX_ABS16_BLK && fx->kind != MSP_FIX_ABS16_OFF) continue;
            if (fn_base_sym == UINT32_MAX) {
                char bname[64];
                snprintf(bname, sizeof(bname), ".Lfn%u", ctx->cur_fn_idx);
                fn_base_sym = pir_obj_define_sym(ctx->obj, bname, true, ctx->cur_sec,
                                                 fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
            }
            if (fx->kind == MSP_FIX_ABS16_BLK) {
                int64_t add = (int64_t)(actual_blk_off[fx->target_b] - fn_start);
                pir_obj_add_reloc(ctx->obj, fx->sec_idx, fx->pos, fn_base_sym, PIR_REL_ABS16, add);
            } else {
                pir_obj_add_reloc(ctx->obj, fx->sec_idx, fx->pos, fn_base_sym, PIR_REL_ABS16, fx->addend);
            }
        }

        ok = true;
        break;
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    ctx->blk_redir   = NULL;
    ctx->blk_est_off = NULL;
    free(blk_use);
    free(blk_def);
    free(blk_in);
    free(blk_out);
    free(blk_est_off);
    free(actual_blk_off);
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool msp_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                                 const PirTargetSpec *target) {
    MspEncCtx *ctx = (MspEncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool msp_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                                const PirTargetSpec *target) {
    (void)mod;
    (void)target;
    MspEncCtx *ctx = (MspEncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups  = NULL;
    ctx->fix_len = 0u;
    ctx->fix_cap = 0u;
    return true;
}

void pir_msp430_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target);

void pir_msp430_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    MspEncCtx *ctx = (MspEncCtx *)calloc(1u, sizeof(MspEncCtx));
    if (!ctx) abort();
    ctx->obj               = obj;
    ctx->target            = target;
    em->ctx                = ctx;
    em->emit_module_header = msp_obj_emit_header;
    em->emit_function      = msp_obj_emit_function;
    em->emit_globals       = msp_obj_emit_globals;
    em->emit_module_footer = msp_obj_emit_footer;
}
