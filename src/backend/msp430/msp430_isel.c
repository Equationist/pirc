/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * TI MSP430 (16-bit Von Neumann, msp430-unknown-elf) Instruction Selection (LIR -> MIR).
 *
 * All LIR values after soft-float + i64 + i32 legalization are i8, i16, or ptr (16-bit).
 * Reuses MI_AVR_* 16-bit MIR opcodes with MSP430 physical registers MSP_GP(0..15).
 */

#include "analysis/cfg.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "lower/lower.h"
#include "opt/opt.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

typedef enum {
    MSP_SYNTH_NONE = 0,
    MSP_SYNTH_COPY,
    MSP_SYNTH_SHLI,
    MSP_SYNTH_MUL,
    MSP_SYNTH_CMP,
    MSP_SYNTH_ANDI,
    MSP_SYNTH_FSHR16I,
    MSP_SYNTH_ADD_CY,
    MSP_SYNTH_PROMO_LOAD,
    MSP_SYNTH_PROMO_STORE
} MspSynthKind;

typedef struct {
    MspSynthKind kind;
    PirOperand   op0;
    PirOperand   op1;
    PirOperand   op2;
    uint16_t     imm;
    MCond        cc;
    uint8_t      width;
    bool         is_sub;
    uint32_t     promo_id;
} MspSynthInfo;

typedef struct {
    MVReg    vreg;
    uint8_t  width;
    bool     init_in_entry;
} MspPromoSlot;

typedef struct {
    const PirModule     *mod;
    const PirFunction   *fn;
    const PirTargetSpec *target;
    MFunc               *mf;
    PirDiag             *diag;
    bool                 ok;

    MVReg    *val_vreg;
    uint32_t *alloca_slot;
    uint32_t *blk_map;
    uint32_t  cur_mblk;

    /* O(N) fusion & value-use metadata */
    PirInstId    *val_def_inst;
    uint32_t     *val_def_blk;
    uint32_t     *val_uses;
    uint8_t      *inst_fused;
    uint8_t      *is_fusion_root;
    uint8_t      *ro_pinned_val;
    MspSynthInfo *inst_synth;
    MspPromoSlot *promo_slots;
    uint32_t      promo_count;
} MspISelCtx;

static const MPReg MSP_ARG_REGS[4] = { MSP_R12, MSP_R13, MSP_R14, MSP_R15 };

static uint8_t msp_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_I8) return 1u;
    return 2u;
}

static bool msp_try_eval_const16(const MspISelCtx *c, const PirOperand *op, uint16_t *out_val);

static void emit(MspISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(MspISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 2u);
}

static void emit_li(MspISelCtx *c, MVReg dst, uint16_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_AVR_LI, 2u, loc, mop_vreg_def(dst), mop_imm((int64_t)val)));
}

static void emit_copy(MspISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_zext8(MspISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_AVR_ZEXT8, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_sext8(MspISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_AVR_SEXT8, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls) {
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_func = sm.is_func; *out_is_tls = sm.is_tls;
}

static void emit_sym_addr(MspISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit(c, minst_make_2(MI_AVR_SYM_ADDR, 2u, loc,
            mop_vreg_def(t), mop_sym(name, 0, true, is_tls, false)));
        emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
            mop_vreg_def(dst), mop_vreg_use(t), mop_imm((int64_t)(int16_t)offset)));
    } else {
        emit(c, minst_make_2(MI_AVR_SYM_ADDR, 2u, loc,
            mop_vreg_def(dst), mop_sym(name, offset, is_func, is_tls, false)));
    }
}

static uint16_t msp_ext_imm16(const PirOperand *op, uint8_t w, bool is_signed) {
    uint16_t raw = pir_isel_eval_imm_u16(op);
    if (w == 1u) {
        return is_signed ? (uint16_t)(int16_t)(int8_t)(raw & 0xFFu) : (raw & 0xFFu);
    }
    return raw;
}

static MCond msp_swap_cond(MCond cc) {
    switch (cc) {
        case MCOND_LT: return MCOND_GT;
        case MCOND_LE: return MCOND_GE;
        case MCOND_GT: return MCOND_LT;
        case MCOND_GE: return MCOND_LE;
        case MCOND_CC: return MCOND_HI;
        case MCOND_LS: return MCOND_CS;
        case MCOND_HI: return MCOND_CC;
        case MCOND_CS: return MCOND_LS;
        case MCOND_EQ: case MCOND_NE:
        case MCOND_MI: case MCOND_PL: case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            return cc;
    }
    return cc;
}

static MCond msp_invert_cond(MCond cc) {
    switch (cc) {
        case MCOND_EQ: return MCOND_NE;
        case MCOND_NE: return MCOND_EQ;
        case MCOND_LT: return MCOND_GE;
        case MCOND_GE: return MCOND_LT;
        case MCOND_GT: return MCOND_LE;
        case MCOND_LE: return MCOND_GT;
        case MCOND_CC: return MCOND_CS;
        case MCOND_CS: return MCOND_CC;
        case MCOND_HI: return MCOND_LS;
        case MCOND_LS: return MCOND_HI;
        case MCOND_MI: return MCOND_PL;
        case MCOND_PL: return MCOND_MI;
        case MCOND_VS: return MCOND_VC;
        case MCOND_VC: return MCOND_VS;
        case MCOND_P:  return MCOND_NP;
        case MCOND_NP: return MCOND_P;
    }
    return MCOND_NE;
}

/* Return true if the 16-bit register holding `op` is guaranteed to have bits 15..8 == 0.
 * On MSP430, `mov.b` to a register ALWAYS zeroes the high byte automatically. */
static bool msp_is_already_zext8(const MspISelCtx *c, const PirOperand *op) {
    if (op->kind == PIR_OPER_IMM_INT) {
        return pir_isel_eval_imm_u16(op) <= 0xFFu;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirValueId vid = op->u.val;
    PirInstId diid = c->val_def_inst[vid];
    if (diid == PIR_INVALID_ID) return false;
    if (c->inst_synth && c->inst_synth[diid].kind != MSP_SYNTH_NONE) {
        MspSynthKind sk = c->inst_synth[diid].kind;
        if (sk == MSP_SYNTH_CMP) return true;
        if (sk == MSP_SYNTH_ANDI) return c->inst_synth[diid].imm <= 0xFFu;
        if (sk == MSP_SYNTH_PROMO_LOAD) return c->inst_synth[diid].width == 1u;
        return false;
    }
    const PirInst *d = &c->fn->insts.data[diid];
    switch ((unsigned)d->op) {
        case PIR_OP_LOAD:
        case PIR_OP_ATOMIC_LOAD:
        case PIR_OP_ATOMIC_RMW:
            return msp_val_width(d->ty) == 1u;
        case PIR_OP_ATOMIC_CMPXCHG:
            return (vid == d->results[1]) || (msp_val_width(d->ty) == 1u);
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
        case PIR_OP_ZEXT:
            return true;
        case PIR_OP_AND:
            if (d->operands[1].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u16(&d->operands[1]) <= 0xFFu) {
                return true;
            }
            if (d->operands[0].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u16(&d->operands[0]) <= 0xFFu) {
                return true;
            }
            return false;
        case PIR_OP_CONST:
            return d->operands[0].kind == PIR_OPER_IMM_INT &&
                   pir_isel_eval_imm_u16(&d->operands[0]) <= 0xFFu;
        case PIR_OP_SHR:
            return msp_val_width(d->ty) == 2u &&
                   d->operands[1].kind == PIR_OPER_IMM_INT &&
                   (pir_isel_eval_imm_u16(&d->operands[1]) & 15u) >= 8u;
        default:
            return false;
    }
}

static MVReg mat_op(MspISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, pir_isel_eval_imm_u16(op), loc);
            return r;
        }
        case PIR_OPER_SYM: {
            MVReg r = new_gp(c);
            emit_sym_addr(c, r, op->u.sym.name, op->u.sym.offset, loc);
            return r;
        }
        case PIR_OPER_IMM_FLOAT:
        case PIR_OPER_UNDEF: {
            PirOperand z = pir_isel_undef_to_zero_op(op);
            return mat_op(c, &z, loc);
        }
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            break;
    }
    return new_gp(c);
}

static MVReg mat_ext16(MspISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (w == 1u && op->kind == PIR_OPER_IMM_INT) {
        MVReg r = new_gp(c);
        emit_li(c, r, msp_ext_imm16(op, 1u, is_signed), loc);
        return r;
    }
    if (w == 1u && !is_signed && msp_is_already_zext8(c, op)) {
        return mat_op(c, op, loc);
    }
    MVReg v = mat_op(c, op, loc);
    if (w >= 2u) return v;
    MVReg e = new_gp(c);
    if (is_signed) emit_sext8(c, e, v, loc);
    else           emit_zext8(c, e, v, loc);
    return e;
}

static void emit_trap_if_cmp(MspISelCtx *c, MVReg lhs, MVReg rhs, MCond cc, uint32_t loc) {
    uint32_t b_trap = mfunc_new_block(c->mf, NULL);
    uint32_t b_ok   = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_4(MI_AVR_BR_CMP, 2u, loc,
        mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(b_trap)));

    emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(b_ok)));
    mfunc_add_edge(c->mf, c->cur_mblk, b_trap);
    mfunc_add_edge(c->mf, c->cur_mblk, b_ok);

    c->cur_mblk = b_trap;
    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));

    c->cur_mblk = b_ok;
}

static void emit_trap_if_cmp_imm(MspISelCtx *c, MVReg lhs, uint16_t imm, MCond cc, uint32_t loc) {
    uint32_t b_trap = mfunc_new_block(c->mf, NULL);
    uint32_t b_ok   = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_4(MI_AVR_BR_CMP, 2u, loc,
        mop_vreg_use(lhs), mop_imm((int64_t)imm), mop_cond(cc), mop_block(b_trap)));

    emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(b_ok)));
    mfunc_add_edge(c->mf, c->cur_mblk, b_trap);
    mfunc_add_edge(c->mf, c->cur_mblk, b_ok);

    c->cur_mblk = b_trap;
    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));

    c->cur_mblk = b_ok;
}

static void emit_trap_if_nz(MspISelCtx *c, MVReg cond, uint32_t loc) {
    uint32_t b_trap = mfunc_new_block(c->mf, NULL);
    uint32_t b_ok   = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_2(MI_AVR_BR_NZ, 2u, loc, mop_vreg_use(cond), mop_block(b_trap)));

    emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(b_ok)));
    mfunc_add_edge(c->mf, c->cur_mblk, b_trap);
    mfunc_add_edge(c->mf, c->cur_mblk, b_ok);

    c->cur_mblk = b_trap;
    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));

    c->cur_mblk = b_ok;
}

static bool msp_op_is_imm16(const PirOperand *op, uint16_t val) {
    return op->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u16(op) == val;
}

static bool msp_same_op(const PirOperand *a, const PirOperand *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == PIR_OPER_VAL) return a->u.val == b->u.val;
    if (a->kind == PIR_OPER_IMM_INT) return pir_isel_eval_imm_u16(a) == pir_isel_eval_imm_u16(b);
    return false;
}

static const PirInst *msp_def_of(const MspISelCtx *c, const PirOperand *op, PirOpcode expected) {
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return NULL;
    PirInstId iid = c->val_def_inst[op->u.val];
    if (iid == PIR_INVALID_ID) return NULL;
    const PirInst *d = &c->fn->insts.data[iid];
    if (d->op != expected) return NULL;
    if ((d->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return NULL;
    return d;
}

static bool msp_match_and_imm16(const MspISelCtx *c, const PirOperand *op, uint16_t imm, PirOperand *out_x) {
    const PirInst *d = msp_def_of(c, op, PIR_OP_AND);
    if (!d || msp_val_width(d->ty) != 2u) return false;
    if (msp_op_is_imm16(&d->operands[1], imm)) { *out_x = d->operands[0]; return true; }
    if (msp_op_is_imm16(&d->operands[0], imm)) { *out_x = d->operands[1]; return true; }
    return false;
}

static bool msp_match_shr_imm16(const MspISelCtx *c, const PirOperand *op, uint16_t sh, PirOperand *out_x) {
    const PirInst *d = msp_def_of(c, op, PIR_OP_SHR);
    if (!d || msp_val_width(d->ty) != 2u) return false;
    if (d->operands[1].kind == PIR_OPER_IMM_INT && (pir_isel_eval_imm_u16(&d->operands[1]) & 15u) == sh) {
        *out_x = d->operands[0];
        return true;
    }
    return false;
}

static bool msp_match_shl_imm16(const MspISelCtx *c, const PirOperand *op, uint16_t *out_sh, PirOperand *out_x) {
    const PirInst *d = msp_def_of(c, op, PIR_OP_SHL);
    if (!d || msp_val_width(d->ty) != 2u || d->operands[1].kind != PIR_OPER_IMM_INT) return false;
    *out_sh = pir_isel_eval_imm_u16(&d->operands[1]) & 15u;
    *out_x  = d->operands[0];
    return true;
}

static bool msp_match_sar15(const MspISelCtx *c, const PirOperand *op, PirOperand *out_x) {
    const PirInst *d = msp_def_of(c, op, PIR_OP_SAR);
    if (!d || msp_val_width(d->ty) != 2u) return false;
    if (d->operands[1].kind == PIR_OPER_IMM_INT && (pir_isel_eval_imm_u16(&d->operands[1]) & 15u) == 15u) {
        *out_x = d->operands[0];
        return true;
    }
    return false;
}

/* Match legalize-expanded byte-split 16-bit shift-left (or identity for k == 0):
 *   or(al, shl(add(shr(a, 8), bl), 8)) == X << k  (0 <= k <= 7) */
static bool msp_match_bytesplit_shl(const MspISelCtx *c, const PirInst *inst,
                                    PirOperand *out_x, uint16_t *out_k) {
    if (inst->op != PIR_OP_OR || msp_val_width(inst->ty) != 2u) return false;
    for (uint32_t side = 0u; side < 2u; ++side) {
        const PirOperand *lo_op = &inst->operands[side];
        const PirOperand *hi_op = &inst->operands[1u - side];
        PirOperand s_op;
        uint16_t sh8 = 0u;
        if (!msp_match_shl_imm16(c, hi_op, &sh8, &s_op) || sh8 != 8u) continue;
        const PirInst *add_i = msp_def_of(c, &s_op, PIR_OP_ADD);
        if (!add_i || msp_val_width(add_i->ty) != 2u) continue;
        for (uint32_t aside = 0u; aside < 2u; ++aside) {
            PirOperand a_op;
            if (!msp_match_shr_imm16(c, &add_i->operands[aside], 8u, &a_op)) continue;
            const PirOperand *bl_op = &add_i->operands[1u - aside];

            /* Case k == 0 (identity): a_op == and(X, 255), lo_op == a_op, bl_op == shr(X, 8). */
            PirOperand x_lo, x_hi;
            if (msp_same_op(lo_op, &a_op) &&
                msp_match_and_imm16(c, &a_op, 255u, &x_lo) &&
                msp_match_shr_imm16(c, bl_op, 8u, &x_hi) &&
                msp_same_op(&x_lo, &x_hi)) {
                *out_x = x_lo;
                *out_k = 0u;
                return true;
            }

            /* Case 1 <= k <= 7: lo_op == and(a_op, 255), a_op == shl(and(X,255), k),
             * bl_op == and(shl(shr(X,8), k), 255) (or shl(shr(X,8), k)). */
            PirOperand a_from_lo;
            if (!msp_match_and_imm16(c, lo_op, 255u, &a_from_lo) || !msp_same_op(&a_from_lo, &a_op)) {
                continue;
            }
            PirOperand lo_x;
            uint16_t k1 = 0u;
            if (!msp_match_shl_imm16(c, &a_op, &k1, &lo_x) || k1 < 1u || k1 > 7u) continue;
            if (!msp_match_and_imm16(c, &lo_x, 255u, &x_lo)) continue;

            PirOperand b_op = *bl_op;
            PirOperand b_unmasked;
            if (msp_match_and_imm16(c, bl_op, 255u, &b_unmasked)) b_op = b_unmasked;
            PirOperand hi_x;
            uint16_t k2 = 0u;
            if (!msp_match_shl_imm16(c, &b_op, &k2, &hi_x) || k2 != k1) continue;
            if (!msp_match_shr_imm16(c, &hi_x, 8u, &x_hi)) continue;
            if (!msp_same_op(&x_lo, &x_hi)) continue;

            *out_x = x_lo;
            *out_k = k1;
            return true;
        }
    }
    return false;
}

/* Check if `op` equals `A` or `and(A, 255)`. */
static bool msp_is_val_or_lo8(const MspISelCtx *c, const PirOperand *op, const PirOperand *a) {
    if (msp_same_op(op, a)) return true;
    PirOperand inner;
    return msp_match_and_imm16(c, op, 255u, &inner) && msp_same_op(&inner, a);
}

/* Match legalize-expanded byte-split 16x16->16 multiply:
 *   or(and(mul(A,B), 255), shl(add3(shr(mul(alo,blo),8), and(mul(A,bhi),255), and(mul(B,ahi),255)), 8)) */
static bool msp_match_bytesplit_mul(const MspISelCtx *c, const PirInst *inst,
                                    PirOperand *out_a, PirOperand *out_b) {
    if (inst->op != PIR_OP_OR || msp_val_width(inst->ty) != 2u) return false;
    for (uint32_t side = 0u; side < 2u; ++side) {
        const PirOperand *lo_op = &inst->operands[side];
        const PirOperand *hi_op = &inst->operands[1u - side];
        PirOperand ab_op, s2_op;
        uint16_t sh8 = 0u;
        if (!msp_match_and_imm16(c, lo_op, 255u, &ab_op)) continue;
        if (!msp_match_shl_imm16(c, hi_op, &sh8, &s2_op) || sh8 != 8u) continue;

        /* Collect 3 additive terms from s2_op = add(add(t0, t1), t2). */
        const PirInst *add_top = msp_def_of(c, &s2_op, PIR_OP_ADD);
        if (!add_top || msp_val_width(add_top->ty) != 2u) continue;
        PirOperand terms[3];
        bool got3 = false;
        for (uint32_t ts = 0u; ts < 2u && !got3; ++ts) {
            const PirInst *add_sub = msp_def_of(c, &add_top->operands[ts], PIR_OP_ADD);
            if (add_sub && msp_val_width(add_sub->ty) == 2u) {
                terms[0] = add_sub->operands[0];
                terms[1] = add_sub->operands[1];
                terms[2] = add_top->operands[1u - ts];
                got3 = true;
            }
        }
        if (!got3) continue;

        /* Identify p0h = shr(mul(and(A,255), and(B,255)), 8) among the 3 terms. */
        int p0_idx = -1;
        PirOperand cand_a, cand_b;
        for (int ti = 0; ti < 3; ++ti) {
            PirOperand p0_op;
            if (!msp_match_shr_imm16(c, &terms[ti], 8u, &p0_op)) continue;
            const PirInst *p0_mul = msp_def_of(c, &p0_op, PIR_OP_MUL);
            if (!p0_mul || msp_val_width(p0_mul->ty) != 2u) continue;
            if (msp_match_and_imm16(c, &p0_mul->operands[0], 255u, &cand_a) &&
                msp_match_and_imm16(c, &p0_mul->operands[1], 255u, &cand_b)) {
                p0_idx = ti;
                break;
            }
        }
        if (p0_idx < 0) continue;

        /* Verify ab_op == mul(A_or_alo, B_or_blo) in either order. */
        const PirInst *ab_mul = msp_def_of(c, &ab_op, PIR_OP_MUL);
        if (!ab_mul || msp_val_width(ab_mul->ty) != 2u) continue;
        bool ab_ok = (msp_is_val_or_lo8(c, &ab_mul->operands[0], &cand_a) &&
                      msp_is_val_or_lo8(c, &ab_mul->operands[1], &cand_b)) ||
                     (msp_is_val_or_lo8(c, &ab_mul->operands[0], &cand_b) &&
                      msp_is_val_or_lo8(c, &ab_mul->operands[1], &cand_a));
        if (!ab_ok) continue;

        /* Verify the remaining two terms are and(mul(A_or_alo, shr(B,8)), 255) and
         * and(mul(B_or_blo, shr(A,8)), 255) in either order. */
        bool got_abhi = false, got_bahi = false;
        for (int ti = 0; ti < 3; ++ti) {
            if (ti == p0_idx) continue;
            PirOperand cm_op;
            if (!msp_match_and_imm16(c, &terms[ti], 255u, &cm_op)) continue;
            const PirInst *cm = msp_def_of(c, &cm_op, PIR_OP_MUL);
            if (!cm || msp_val_width(cm->ty) != 2u) continue;
            for (uint32_t ms = 0u; ms < 2u; ++ms) {
                PirOperand hi_base;
                if (!msp_match_shr_imm16(c, &cm->operands[ms], 8u, &hi_base)) continue;
                const PirOperand *other = &cm->operands[1u - ms];
                if (!got_abhi && msp_same_op(&hi_base, &cand_b) && msp_is_val_or_lo8(c, other, &cand_a)) {
                    got_abhi = true;
                    break;
                }
                if (!got_bahi && msp_same_op(&hi_base, &cand_a) && msp_is_val_or_lo8(c, other, &cand_b)) {
                    got_bahi = true;
                    break;
                }
            }
        }
        if (got_abhi && got_bahi) {
            *out_a = cand_a;
            *out_b = cand_b;
            return true;
        }
    }
    return false;
}

/* Match a 32-bit sign-extended 16-bit comparison lowered by i32.c, or bit-15 test,
 * or cmp_eq/ne(cmp, 0) inversion into a direct 16-bit comparison. */
static bool msp_match_sext32_cmp(const MspISelCtx *c, const PirInst *inst,
                                 MCond *out_cc, PirOperand *out_a, PirOperand *out_b) {
    /* 1. cmp_ne/eq(and(X, 0x8000), 0) -> X <s 0 / X >=s 0. */
    if ((inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) &&
        msp_val_width(inst->operands[0].type) == 2u) {
        for (uint32_t side = 0u; side < 2u; ++side) {
            if (!msp_op_is_imm16(&inst->operands[1u - side], 0u)) continue;
            PirOperand x;
            if (msp_match_and_imm16(c, &inst->operands[side], 0x8000u, &x)) {
                *out_cc = (inst->op == PIR_OP_CMP_NE) ? MCOND_LT : MCOND_GE;
                *out_a  = x;
                *out_b  = inst->operands[1u - side];
                return true;
            }
            if (msp_match_sar15(c, &inst->operands[side], &x)) {
                *out_cc = (inst->op == PIR_OP_CMP_EQ) ? MCOND_GE : MCOND_LT;
                *out_a  = x;
                *out_b  = inst->operands[1u - side];
                return true;
            }
        }
    }

    /* 2. cmp_lt_s(sar(X,15), 0) -> X <s 0; cmp_ge_s(sar(X,15), 0) -> X >=s 0. */
    if ((inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_GE_S) &&
        msp_val_width(inst->operands[0].type) == 2u &&
        msp_op_is_imm16(&inst->operands[1], 0u)) {
        PirOperand x;
        if (msp_match_sar15(c, &inst->operands[0], &x)) {
            *out_cc = (inst->op == PIR_OP_CMP_LT_S) ? MCOND_LT : MCOND_GE;
            *out_a  = x;
            *out_b  = inst->operands[1];
            return true;
        }
    }

    /* 3. and.i8(cmp_eq(A,B), cmp_eq(sar(A,15), sar(B,15))) -> cmp_eq(A, B). */
    if (inst->op == PIR_OP_AND && msp_val_width(inst->ty) == 1u) {
        for (uint32_t side = 0u; side < 2u; ++side) {
            const PirInst *c_lo = msp_def_of(c, &inst->operands[side], PIR_OP_CMP_EQ);
            const PirInst *c_hi = msp_def_of(c, &inst->operands[1u - side], PIR_OP_CMP_EQ);
            if (!c_lo || !c_hi || msp_val_width(c_lo->operands[0].type) != 2u ||
                msp_val_width(c_hi->operands[0].type) != 2u) continue;
            PirOperand a_hi, b_hi;
            if (!msp_match_sar15(c, &c_hi->operands[0], &a_hi)) continue;
            if (!msp_match_sar15(c, &c_hi->operands[1], &b_hi)) continue;
            if ((msp_same_op(&c_lo->operands[0], &a_hi) && msp_same_op(&c_lo->operands[1], &b_hi)) ||
                (msp_same_op(&c_lo->operands[0], &b_hi) && msp_same_op(&c_lo->operands[1], &a_hi))) {
                *out_cc = MCOND_EQ;
                *out_a  = a_hi;
                *out_b  = b_hi;
                return true;
            }
        }
    }

    /* 4. or.i8(...) patterns for 32-bit sext comparisons. */
    if (inst->op == PIR_OP_OR && msp_val_width(inst->ty) == 1u) {
        /* 4a. or(cmp_gt_s(sar(A,15), 0), cmp_eq(sar(A,15), 0)) -> A >=s 0. */
        for (uint32_t side = 0u; side < 2u; ++side) {
            const PirInst *c_gt = msp_def_of(c, &inst->operands[side], PIR_OP_CMP_GT_S);
            const PirInst *c_eq = msp_def_of(c, &inst->operands[1u - side], PIR_OP_CMP_EQ);
            if (!c_gt || !c_eq || msp_val_width(c_gt->operands[0].type) != 2u ||
                msp_val_width(c_eq->operands[0].type) != 2u) continue;
            PirOperand a1, a2;
            if (msp_op_is_imm16(&c_gt->operands[1], 0u) && msp_op_is_imm16(&c_eq->operands[1], 0u) &&
                msp_match_sar15(c, &c_gt->operands[0], &a1) &&
                msp_match_sar15(c, &c_eq->operands[0], &a2) && msp_same_op(&a1, &a2)) {
                *out_cc = MCOND_GE;
                *out_a  = a1;
                *out_b  = c_gt->operands[1];
                return true;
            }
        }

        /* 4b. or(cmp_ne(A,B), cmp_ne(sar(A,15), sar(B,15))) -> A != B. */
        for (uint32_t side = 0u; side < 2u; ++side) {
            const PirInst *c_lo = msp_def_of(c, &inst->operands[side], PIR_OP_CMP_NE);
            const PirInst *c_hi = msp_def_of(c, &inst->operands[1u - side], PIR_OP_CMP_NE);
            if (!c_lo || !c_hi || msp_val_width(c_lo->operands[0].type) != 2u ||
                msp_val_width(c_hi->operands[0].type) != 2u) continue;
            PirOperand a_hi, b_hi;
            if (!msp_match_sar15(c, &c_hi->operands[0], &a_hi)) continue;
            if (!msp_match_sar15(c, &c_hi->operands[1], &b_hi)) continue;
            if ((msp_same_op(&c_lo->operands[0], &a_hi) && msp_same_op(&c_lo->operands[1], &b_hi)) ||
                (msp_same_op(&c_lo->operands[0], &b_hi) && msp_same_op(&c_lo->operands[1], &a_hi))) {
                *out_cc = MCOND_NE;
                *out_a  = a_hi;
                *out_b  = b_hi;
                return true;
            }
        }

        /* 4c. or(cmp_lt_s/gt_s(hi_a, hi_b), and(cmp_eq(hi_a, hi_b), cmp_lo_u(A, B))) -> signed 16-bit cmp! */
        for (uint32_t side = 0u; side < 2u; ++side) {
            const PirInst *c_hi = NULL;
            bool hi_is_lt = false;
            if ((c_hi = msp_def_of(c, &inst->operands[side], PIR_OP_CMP_LT_S)) != NULL) {
                hi_is_lt = true;
            } else if ((c_hi = msp_def_of(c, &inst->operands[side], PIR_OP_CMP_GT_S)) != NULL) {
                hi_is_lt = false;
            } else {
                continue;
            }
            if (msp_val_width(c_hi->operands[0].type) != 2u) continue;
            const PirInst *and_i = msp_def_of(c, &inst->operands[1u - side], PIR_OP_AND);
            if (!and_i) continue;

            PirOperand a_op, b_op;
            bool a_is_sar = msp_match_sar15(c, &c_hi->operands[0], &a_op);
            bool b_is_sar = msp_match_sar15(c, &c_hi->operands[1], &b_op);
            if (!a_is_sar && !b_is_sar) continue;

            for (uint32_t aside = 0u; aside < 2u; ++aside) {
                const PirInst *c_eq = msp_def_of(c, &and_i->operands[aside], PIR_OP_CMP_EQ);
                if (!c_eq || msp_val_width(c_eq->operands[0].type) != 2u) continue;
                bool eq_matches =
                    (msp_same_op(&c_eq->operands[0], &c_hi->operands[0]) &&
                     msp_same_op(&c_eq->operands[1], &c_hi->operands[1])) ||
                    (msp_same_op(&c_eq->operands[0], &c_hi->operands[1]) &&
                     msp_same_op(&c_eq->operands[1], &c_hi->operands[0]));
                if (!eq_matches) continue;

                const PirOperand *lo_ref = &and_i->operands[1u - aside];
                if (lo_ref->kind != PIR_OPER_VAL) continue;
                PirInstId liid = c->val_def_inst[lo_ref->u.val];
                if (liid == PIR_INVALID_ID) continue;
                const PirInst *c_lo = &c->fn->insts.data[liid];
                if (c_lo->op < PIR_OP_CMP_LT_U || c_lo->op > PIR_OP_CMP_GE_U ||
                    msp_val_width(c_lo->operands[0].type) != 2u) continue;

                /* If one side of c_hi is constant 0 or 0xFFFF, match constant operand in c_lo with matching sign! */
                PirOperand eff_a = a_op, eff_b = b_op;
                if (!a_is_sar) {
                    if (c_hi->operands[0].kind != PIR_OPER_IMM_INT) continue;
                    uint16_t hi_imm = pir_isel_eval_imm_u16(&c_hi->operands[0]);
                    if (hi_imm != 0u && hi_imm != 0xFFFFu) continue;
                    /* Find the matching constant in c_lo */
                    if (msp_same_op(&c_lo->operands[1], &b_op) && c_lo->operands[0].kind == PIR_OPER_IMM_INT) {
                        uint16_t lo_imm = pir_isel_eval_imm_u16(&c_lo->operands[0]);
                        if (((lo_imm & 0x8000u) ? 0xFFFFu : 0u) != hi_imm) continue;
                        eff_a = c_lo->operands[0];
                    } else if (msp_same_op(&c_lo->operands[0], &b_op) && c_lo->operands[1].kind == PIR_OPER_IMM_INT) {
                        uint16_t lo_imm = pir_isel_eval_imm_u16(&c_lo->operands[1]);
                        if (((lo_imm & 0x8000u) ? 0xFFFFu : 0u) != hi_imm) continue;
                        eff_a = c_lo->operands[1];
                    } else continue;
                }
                if (!b_is_sar) {
                    if (c_hi->operands[1].kind != PIR_OPER_IMM_INT) continue;
                    uint16_t hi_imm = pir_isel_eval_imm_u16(&c_hi->operands[1]);
                    if (hi_imm != 0u && hi_imm != 0xFFFFu) continue;
                    if (msp_same_op(&c_lo->operands[0], &a_op) && c_lo->operands[1].kind == PIR_OPER_IMM_INT) {
                        uint16_t lo_imm = pir_isel_eval_imm_u16(&c_lo->operands[1]);
                        if (((lo_imm & 0x8000u) ? 0xFFFFu : 0u) != hi_imm) continue;
                        eff_b = c_lo->operands[1];
                    } else if (msp_same_op(&c_lo->operands[1], &a_op) && c_lo->operands[0].kind == PIR_OPER_IMM_INT) {
                        uint16_t lo_imm = pir_isel_eval_imm_u16(&c_lo->operands[0]);
                        if (((lo_imm & 0x8000u) ? 0xFFFFu : 0u) != hi_imm) continue;
                        eff_b = c_lo->operands[0];
                    } else continue;
                }

                MCond lo_cc = pir_isel_icmp_to_mcond(c_lo->op);
                if (msp_same_op(&c_lo->operands[0], &eff_a) && msp_same_op(&c_lo->operands[1], &eff_b)) {
                    /* direct */
                } else if (msp_same_op(&c_lo->operands[0], &eff_b) && msp_same_op(&c_lo->operands[1], &eff_a)) {
                    lo_cc = msp_swap_cond(lo_cc);
                } else {
                    continue;
                }

                if (hi_is_lt && (lo_cc == MCOND_CC || lo_cc == MCOND_LS)) {
                    *out_cc = (lo_cc == MCOND_CC) ? MCOND_LT : MCOND_LE;
                    *out_a  = eff_a;
                    *out_b  = eff_b;
                    return true;
                }
                if (!hi_is_lt && (lo_cc == MCOND_HI || lo_cc == MCOND_CS)) {
                    *out_cc = (lo_cc == MCOND_HI) ? MCOND_GT : MCOND_GE;
                    *out_a  = eff_a;
                    *out_b  = eff_b;
                    return true;
                }
            }
        }
    }
    return false;
}

static bool msp_inst_is_pure(const PirInst *inst) {
    if ((inst->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U | PIR_FLAG_VOLATILE)) != 0u) {
        return false;
    }
    switch ((unsigned)inst->op) {
        case PIR_OP_CONST: case PIR_OP_COPY: case PIR_OP_ADDR: case PIR_OP_ALLOCA_PTR:
        case PIR_OP_PTR_ADD: case PIR_OP_ADD: case PIR_OP_SUB: case PIR_OP_MUL:
        case PIR_OP_AND: case PIR_OP_OR: case PIR_OP_XOR:
        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR:
        case PIR_OP_ZEXT: case PIR_OP_SEXT: case PIR_OP_TRUNC:
        case PIR_OP_BITCAST: case PIR_OP_PTRTOINT: case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST: case PIR_OP_SELECT:
        case PIR_OP_CMP_EQ: case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
            return true;
        default:
            return false;
    }
}

typedef struct {
    PirValueId base_val;
    PirInstId  chain_insts[5];
    uint8_t    chain_len;
    bool       escaped;
    uint8_t    n_fields;
    uint8_t    f_off[16];
    uint8_t    f_w[16];
    uint32_t   f_promo_id[16];
} MspPromoCand;

static void msp_promote_allocas(MspISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;

    /* Never promote stack locals in functions calling setjmp (registers may be clobbered on longjmp). */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
                ins->operands[0].kind == PIR_OPER_SYM && ins->operands[0].u.sym.name &&
                strstr(ins->operands[0].u.sym.name, "setjmp") != NULL) {
                return;
            }
        }
    }

    uint32_t max_cands = 1u;
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (fn->insts.data[iid].op == PIR_OP_ALLOCA_PTR) max_cands++;
    }
    MspPromoCand *cands = (MspPromoCand *)calloc(max_cands, sizeof(MspPromoCand));
    int32_t *val_cand = (int32_t *)malloc(((size_t)nv + 1u) * sizeof(int32_t));
    int16_t *val_off  = (int16_t *)calloc((size_t)nv + 1u, sizeof(int16_t));
    uint8_t *inst_is_chain = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    if (!cands || !val_cand || !val_off || !inst_is_chain) abort();
    for (uint32_t v = 0u; v <= nv; ++v) val_cand[v] = -1;

    uint32_t nc = 0u;

    /* Find plain ALLOCA_PTR and over-aligned inttoptr(and(add(ptrtoint(ALLOCA_PTR), K), ~K)) chains. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op != PIR_OP_ALLOCA_PTR || ins->results[0] == PIR_INVALID_ID) continue;
            if (ins->imm_u64 > 64u) continue;
            PirValueId rv = ins->results[0];
            MspPromoCand *cd = &cands[nc];
            cd->base_val = rv;
            cd->chain_insts[0] = iid;
            cd->chain_len = 1u;

            /* Check for over-aligned chain starting right here in the same block. */
            if (c->val_uses[rv] == 1u && j + 4u < blk->insts.len) {
                PirInstId i1 = blk->insts.data[j + 1u];
                PirInstId i2 = blk->insts.data[j + 2u];
                PirInstId i3 = blk->insts.data[j + 3u];
                PirInstId i4 = blk->insts.data[j + 4u];
                const PirInst *p1 = &fn->insts.data[i1];
                const PirInst *p2 = &fn->insts.data[i2];
                const PirInst *p3 = &fn->insts.data[i3];
                const PirInst *p4 = &fn->insts.data[i4];
                if (p1->op == PIR_OP_PTRTOINT && p1->operands[0].kind == PIR_OPER_VAL &&
                    p1->operands[0].u.val == rv && p1->results[0] != PIR_INVALID_ID &&
                    c->val_uses[p1->results[0]] == 1u &&
                    p2->op == PIR_OP_ADD && p2->operands[0].kind == PIR_OPER_VAL &&
                    p2->operands[0].u.val == p1->results[0] &&
                    p2->operands[1].kind == PIR_OPER_IMM_INT && p2->results[0] != PIR_INVALID_ID &&
                    c->val_uses[p2->results[0]] == 1u &&
                    p3->op == PIR_OP_AND && p3->operands[0].kind == PIR_OPER_VAL &&
                    p3->operands[0].u.val == p2->results[0] &&
                    p3->operands[1].kind == PIR_OPER_IMM_INT && p3->results[0] != PIR_INVALID_ID &&
                    c->val_uses[p3->results[0]] == 1u &&
                    p4->op == PIR_OP_INTTOPTR && p4->operands[0].kind == PIR_OPER_VAL &&
                    p4->operands[0].u.val == p3->results[0] && p4->results[0] != PIR_INVALID_ID) {
                    uint16_t k_add = pir_isel_eval_imm_u16(&p2->operands[1]);
                    uint16_t k_and = pir_isel_eval_imm_u16(&p3->operands[1]);
                    if (((uint32_t)k_add ^ (uint32_t)k_and) == 0xFFFFu) {
                        cd->base_val = p4->results[0];
                        cd->chain_insts[1] = i1;
                        cd->chain_insts[2] = i2;
                        cd->chain_insts[3] = i3;
                        cd->chain_insts[4] = i4;
                        cd->chain_len = 5u;
                        inst_is_chain[i1] = 1u;
                        inst_is_chain[i2] = 1u;
                        inst_is_chain[i3] = 1u;
                        inst_is_chain[i4] = 1u;
                    }
                }
            }
            inst_is_chain[iid] = 1u;
            val_cand[cd->base_val] = (int32_t)nc;
            val_off[cd->base_val]  = 0;
            nc++;
        }
    }

    if (nc == 0u) {
        free(cands); free(val_cand); free(val_off); free(inst_is_chain);
        return;
    }

    /* Propagate constant PTR_ADD(base_val, imm) -> (cand, off). */
    bool pchanged = true;
    while (pchanged) {
        pchanged = false;
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op != PIR_OP_PTR_ADD || ins->results[0] == PIR_INVALID_ID) continue;
                if (val_cand[ins->results[0]] >= 0) continue;
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[1].kind == PIR_OPER_IMM_INT) {
                    int32_t ci = val_cand[ins->operands[0].u.val];
                    if (ci >= 0) {
                        int32_t noff = (int32_t)val_off[ins->operands[0].u.val] +
                                       (int32_t)(int16_t)pir_isel_eval_imm_u16(&ins->operands[1]);
                        if (noff >= 0 && noff <= 30) {
                            val_cand[ins->results[0]] = ci;
                            val_off[ins->results[0]]  = (int16_t)noff;
                            pchanged = true;
                        }
                    }
                }
            }
        }
    }

    /* Escape & field-access scan over every instruction and branch/switch argument. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (inst_is_chain[iid]) continue;
            if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) {
                continue;
            }
            /* Branch & switch args escape any candidate pointer passed through them. */
            uint32_t nt = (ins->op == PIR_OP_BR) ? 2u
                        : (ins->op == PIR_OP_JMP || ins->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < ins->targets[t].arg_count; ++a) {
                    if (ins->targets[t].args[a].kind == PIR_OPER_VAL) {
                        int32_t ci = val_cand[ins->targets[t].args[a].u.val];
                        if (ci >= 0) cands[ci].escaped = true;
                    }
                }
            }
            for (uint32_t k = 0u; k < ins->switch_case_count; ++k) {
                const PirBranchTarget *bt = &ins->switch_cases[k].target;
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL) {
                        int32_t ci = val_cand[bt->args[a].u.val];
                        if (ci >= 0) cands[ci].escaped = true;
                    }
                }
            }

            if (ins->op == PIR_OP_PTR_ADD && ins->results[0] != PIR_INVALID_ID &&
                val_cand[ins->results[0]] >= 0) {
                continue;
            }
            if ((ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) &&
                (ins->flags & PIR_FLAG_VOLATILE) == 0u) {
                if (ins->op == PIR_OP_STORE && ins->operands[0].kind == PIR_OPER_VAL) {
                    int32_t vci = val_cand[ins->operands[0].u.val];
                    if (vci >= 0) cands[vci].escaped = true;
                }
                const PirOperand *pop = (ins->op == PIR_OP_LOAD) ? &ins->operands[0] : &ins->operands[1];
                if (pop->kind == PIR_OPER_VAL) {
                    int32_t ci = val_cand[pop->u.val];
                    if (ci >= 0) {
                        MspPromoCand *cd = &cands[ci];
                        uint8_t off = (uint8_t)val_off[pop->u.val];
                        uint8_t w = msp_val_width(ins->ty);
                        bool found = false;
                        for (uint8_t f = 0u; f < cd->n_fields; ++f) {
                            if (cd->f_off[f] == off && cd->f_w[f] == w) {
                                found = true;
                                break;
                            }
                            if ((uint32_t)off < (uint32_t)cd->f_off[f] + (uint32_t)cd->f_w[f] &&
                                (uint32_t)cd->f_off[f] < (uint32_t)off + (uint32_t)w) {
                                cd->escaped = true;
                                found = true;
                                break;
                            }
                        }
                        if (!found) {
                            if (cd->n_fields >= 16u) {
                                cd->escaped = true;
                            } else {
                                cd->f_off[cd->n_fields] = off;
                                cd->f_w[cd->n_fields]   = w;
                                cd->n_fields++;
                            }
                        }
                    }
                }
                continue;
            }
            /* Any other instruction using a candidate pointer causes escape. */
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL) {
                    int32_t ci = val_cand[ins->operands[k].u.val];
                    if (ci >= 0) cands[ci].escaped = true;
                }
            }
        }
    }

    /* Allocate MspPromoSlot entries for every non-escaped candidate with >= 1 field. */
    uint32_t total_fields = 0u;
    for (uint32_t ci = 0u; ci < nc; ++ci) {
        if (!cands[ci].escaped && cands[ci].n_fields > 0u) total_fields += cands[ci].n_fields;
    }
    if (total_fields > 0u) {
        c->promo_slots = (MspPromoSlot *)calloc(total_fields, sizeof(MspPromoSlot));
        if (!c->promo_slots) abort();
        for (uint32_t ci = 0u; ci < nc; ++ci) {
            MspPromoCand *cd = &cands[ci];
            if (cd->escaped || cd->n_fields == 0u) continue;
            for (uint8_t f = 0u; f < cd->n_fields; ++f) {
                uint32_t pid = c->promo_count++;
                cd->f_promo_id[f] = pid;
                c->promo_slots[pid].vreg = new_gp(c);
                c->promo_slots[pid].width = cd->f_w[f];
            }
            for (uint8_t k = 0u; k < cd->chain_len; ++k) {
                c->inst_fused[cd->chain_insts[k]] = 1u;
            }
        }

        /* Mark PTR_ADD, LOAD, STORE instructions for promoted candidates. */
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op == PIR_OP_PTR_ADD && ins->results[0] != PIR_INVALID_ID) {
                    int32_t ci = val_cand[ins->results[0]];
                    if (ci >= 0 && !cands[ci].escaped && cands[ci].n_fields > 0u) {
                        c->inst_fused[iid] = 1u;
                    }
                    continue;
                }
                if (ins->op != PIR_OP_LOAD && ins->op != PIR_OP_STORE) continue;
                const PirOperand *pop = (ins->op == PIR_OP_LOAD) ? &ins->operands[0] : &ins->operands[1];
                if (pop->kind != PIR_OPER_VAL) continue;
                int32_t ci = val_cand[pop->u.val];
                if (ci < 0 || cands[ci].escaped || cands[ci].n_fields == 0u) continue;
                uint8_t off = (uint8_t)val_off[pop->u.val];
                uint8_t w = msp_val_width(ins->ty);
                MspPromoCand *cd = &cands[ci];
                for (uint8_t f = 0u; f < cd->n_fields; ++f) {
                    if (cd->f_off[f] == off && cd->f_w[f] == w) {
                        c->inst_synth[iid].kind = (ins->op == PIR_OP_LOAD) ? MSP_SYNTH_PROMO_LOAD : MSP_SYNTH_PROMO_STORE;
                        c->inst_synth[iid].promo_id = cd->f_promo_id[f];
                        c->inst_synth[iid].width = w;
                        if (ins->op == PIR_OP_STORE) c->inst_synth[iid].op0 = ins->operands[0];
                        break;
                    }
                }
            }
        }

        /* Determine which promoted slots are unconditionally written in block 0 before any read,
         * and identify read-only single-entry-store slots that can zero-copy alias directly. */
        uint8_t   *seen_load   = (uint8_t *)calloc(c->promo_count, sizeof(uint8_t));
        uint32_t  *store_cnt   = (uint32_t *)calloc(c->promo_count, sizeof(uint32_t));
        PirInstId *only_store  = (PirInstId *)malloc(c->promo_count * sizeof(PirInstId));
        if (!seen_load || !store_cnt || !only_store) abort();
        for (uint32_t p = 0u; p < c->promo_count; ++p) only_store[p] = PIR_INVALID_ID;

        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                MspSynthInfo *si = &c->inst_synth[iid];
                if (si->kind == MSP_SYNTH_PROMO_STORE) {
                    store_cnt[si->promo_id]++;
                    only_store[si->promo_id] = iid;
                }
            }
        }

        const PirBlock *b0 = &fn->blocks.data[0];
        for (uint32_t j = 0u; j < b0->insts.len; ++j) {
            PirInstId iid = b0->insts.data[j];
            MspSynthInfo *si = &c->inst_synth[iid];
            if (si->kind == MSP_SYNTH_PROMO_LOAD) {
                seen_load[si->promo_id] = 1u;
            } else if (si->kind == MSP_SYNTH_PROMO_STORE) {
                if (!seen_load[si->promo_id]) c->promo_slots[si->promo_id].init_in_entry = true;
            }
        }

        /* Case A: read-only promoted slot stored ONCE in block 0 before any load with a VAL
         * dominating the function -> alias every load directly to the stored vreg (zero copy!). */
        uint8_t *ro_aliased = (uint8_t *)calloc(c->promo_count, sizeof(uint8_t));
        PirValueId *ro_src_val = (PirValueId *)malloc(c->promo_count * sizeof(PirValueId));
        if (!ro_aliased || !ro_src_val) abort();
        for (uint32_t p = 0u; p < c->promo_count; ++p) {
            ro_src_val[p] = PIR_INVALID_ID;
            if (store_cnt[p] != 1u || !c->promo_slots[p].init_in_entry) continue;
            PirInstId siid = only_store[p];
            const MspSynthInfo *ssi = &c->inst_synth[siid];
            if (ssi->op0.kind != PIR_OPER_VAL) continue;
            PirValueId sv = ssi->op0.u.val;
            /* sv must be a function param (def_blk == UINT32_MAX) or non-promo-load defined in block 0. */
            if (c->val_def_blk[sv] != UINT32_MAX) {
                if (c->val_def_blk[sv] != 0u) continue;
                PirInstId diid = c->val_def_inst[sv];
                if (diid == PIR_INVALID_ID || c->inst_fused[diid] ||
                    c->inst_synth[diid].kind == MSP_SYNTH_PROMO_LOAD) continue;
            }
            if (c->promo_slots[p].width == 1u && !msp_is_already_zext8(c, &ssi->op0)) continue;
            ro_aliased[p] = 1u;
            ro_src_val[p] = sv;
            c->inst_fused[siid] = 1u;
            c->inst_synth[siid].kind = MSP_SYNTH_NONE;
        }
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                MspSynthInfo *si = &c->inst_synth[iid];
                if (si->kind == MSP_SYNTH_PROMO_LOAD && ro_aliased[si->promo_id]) {
                    PirValueId lres = fn->insts.data[iid].results[0];
                    if (lres != PIR_INVALID_ID) {
                        PirValueId sv = ro_src_val[si->promo_id];
                        c->val_vreg[lres] = c->val_vreg[sv];
                        c->ro_pinned_val[sv] = 1u;
                        c->inst_fused[iid] = 1u;
                        si->kind = MSP_SYNTH_NONE;
                    }
                }
            }
        }
        free(ro_aliased);
        free(ro_src_val);
        free(store_cnt);
        free(only_store);
        free(seen_load);
    }

    free(cands);
    free(val_cand);
    free(val_off);
    free(inst_is_chain);
}

static void msp_analyze_fusion(MspISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;

    c->val_def_inst   = (PirInstId *)malloc(((size_t)nv + 1u) * sizeof(PirInstId));
    c->val_def_blk    = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    c->val_uses       = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    c->inst_fused     = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->is_fusion_root = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->ro_pinned_val  = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    c->inst_synth     = (MspSynthInfo *)calloc((size_t)ni + 1u, sizeof(MspSynthInfo));
    uint32_t *ptr_folded  = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
    uint8_t  *val_is_base = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    if (!c->val_def_inst || !c->val_def_blk || !c->val_uses ||
        !c->inst_fused || !c->is_fusion_root || !c->ro_pinned_val ||
        !c->inst_synth || !ptr_folded || !val_is_base) abort();

    for (uint32_t v = 0u; v <= nv; ++v) {
        c->val_def_inst[v] = PIR_INVALID_ID;
        c->val_def_blk[v]  = UINT32_MAX;
    }

    /* Pass 1: record def inst/block and exact use counts across all operands & branch args. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_DBG_DECLARE || inst->op == PIR_OP_DBG_VALUE) continue;
            uint32_t nr = pir_inst_result_count(inst);
            for (uint32_t r = 0u; r < nr; ++r) {
                PirValueId rv = pir_inst_result(inst, r);
                if (rv != PIR_INVALID_ID && rv < nv) {
                    c->val_def_inst[rv] = iid;
                    c->val_def_blk[rv]  = b;
                }
            }
            for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                    c->val_uses[inst->operands[k].u.val]++;
                }
            }
            uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                        : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                    if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                        inst->targets[t].args[a].u.val < nv) {
                        c->val_uses[inst->targets[t].args[a].u.val]++;
                    }
                }
            }
            for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                const PirBranchTarget *bt = &inst->switch_cases[k].target;
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                        c->val_uses[bt->args[a].u.val]++;
                    }
                }
            }
        }
    }

    /* Pass 1.5: promote non-escaping scalar allocas (plain + over-aligned + multi-ret) to vregs. */
    msp_promote_allocas(c);

    /* Allocate stack slots ONLY for non-promoted ALLOCA_PTR instructions. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *pb = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < pb->insts.len; ++j) {
            PirInstId iid = pb->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] != PIR_INVALID_ID) {
                uint32_t sz = (uint32_t)((ins->imm_u64 + 1u) & ~(uint64_t)1u);
                if (sz == 0u) sz = 2u;
                uint32_t al = ins->align >= 2u ? ins->align : 2u;
                if (al > 2u) al = 2u;
                c->alloca_slot[ins->results[0]] = mfunc_add_slot(c->mf, sz, al, false);
            }
        }
    }

    /* Pass 1.8: pattern-match legalize byte-split shift/mul idioms & 32-bit sext comparisons. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid] || c->inst_synth[iid].kind != MSP_SYNTH_NONE) continue;
            const PirInst *inst = &fn->insts.data[iid];

            PirOperand x_op, y_op;
            uint16_t k_sh = 0u;
            MCond cc = MCOND_EQ;
            if (msp_match_bytesplit_shl(c, inst, &x_op, &k_sh)) {
                c->inst_synth[iid].kind = (k_sh == 0u) ? MSP_SYNTH_COPY : MSP_SYNTH_SHLI;
                c->inst_synth[iid].op0  = x_op;
                c->inst_synth[iid].imm  = k_sh;
                continue;
            }
            if (msp_match_bytesplit_mul(c, inst, &x_op, &y_op)) {
                c->inst_synth[iid].kind = MSP_SYNTH_MUL;
                c->inst_synth[iid].op0  = x_op;
                c->inst_synth[iid].op1  = y_op;
                continue;
            }
            /* Deduplicate and(mul(A, Y), 255) against an earlier mul(and(A, 255), Y) in same block
             * (eliminates 2 redundant __mspabi_mpyi calls in 32-bit widening multiply like dot_q15!). */
            if (inst->op == PIR_OP_AND && msp_val_width(inst->ty) == 2u &&
                msp_op_is_imm16(&inst->operands[1], 255u)) {
                const PirInst *mul_i = msp_def_of(c, &inst->operands[0], PIR_OP_MUL);
                if (mul_i && msp_val_width(mul_i->ty) == 2u) {
                    bool found_dup = false;
                    for (uint32_t prev = 0u; prev < j && !found_dup; ++prev) {
                        PirInstId piid = blk->insts.data[prev];
                        if (c->inst_fused[piid]) continue;
                        const PirInst *pm = &fn->insts.data[piid];
                        if (pm->op != PIR_OP_MUL || msp_val_width(pm->ty) != 2u ||
                            pm->results[0] == PIR_INVALID_ID) continue;
                        if ((pm->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) continue;
                        bool match =
                            (msp_is_val_or_lo8(c, &pm->operands[0], &mul_i->operands[0]) &&
                             msp_is_val_or_lo8(c, &pm->operands[1], &mul_i->operands[1])) ||
                            (msp_is_val_or_lo8(c, &pm->operands[0], &mul_i->operands[1]) &&
                             msp_is_val_or_lo8(c, &pm->operands[1], &mul_i->operands[0]));
                        if (match && pm != mul_i) {
                            PirOperand rep;
                            memset(&rep, 0, sizeof(rep));
                            rep.kind = PIR_OPER_VAL;
                            rep.u.val = pm->results[0];
                            rep.type = pm->ty;
                            c->inst_synth[iid].kind = MSP_SYNTH_ANDI;
                            c->inst_synth[iid].op0  = rep;
                            c->inst_synth[iid].imm  = 255u;
                            found_dup = true;
                        }
                    }
                    if (found_dup) continue;
                }
            }
            if (msp_match_sext32_cmp(c, inst, &cc, &x_op, &y_op)) {
                c->inst_synth[iid].kind  = MSP_SYNTH_CMP;
                c->inst_synth[iid].cc    = cc;
                c->inst_synth[iid].op0   = x_op;
                c->inst_synth[iid].op1   = y_op;
                c->inst_synth[iid].width = 2u;
                continue;
            }
            /* Match 16-bit funnel shift right: or.i16(shr.i16(a, k), shl.i16(b, 16-k)). */
            if (inst->op == PIR_OP_OR && msp_val_width(inst->ty) == 2u &&
                inst->operands[0].kind == PIR_OPER_VAL &&
                inst->operands[1].kind == PIR_OPER_VAL) {
                PirInstId d0 = c->val_def_inst[inst->operands[0].u.val];
                PirInstId d1 = c->val_def_inst[inst->operands[1].u.val];
                if (d0 != PIR_INVALID_ID && d1 != PIR_INVALID_ID &&
                    !c->inst_fused[d0] && !c->inst_fused[d1] &&
                    c->inst_synth[d0].kind == MSP_SYNTH_NONE &&
                    c->inst_synth[d1].kind == MSP_SYNTH_NONE) {
                    const PirInst *i0 = &fn->insts.data[d0];
                    const PirInst *i1 = &fn->insts.data[d1];
                    const PirInst *shr_i = NULL, *shl_i = NULL;
                    if (i0->op == PIR_OP_SHR && i1->op == PIR_OP_SHL) { shr_i = i0; shl_i = i1; }
                    else if (i0->op == PIR_OP_SHL && i1->op == PIR_OP_SHR) { shl_i = i0; shr_i = i1; }
                    if (shr_i && shl_i &&
                        msp_val_width(shr_i->ty) == 2u && msp_val_width(shl_i->ty) == 2u &&
                        (shr_i->flags & PIR_FLAG_TRAP) == 0u && (shl_i->flags & PIR_FLAG_TRAP) == 0u) {
                        uint16_t kr = 0u, kl = 0u;
                        if (msp_try_eval_const16(c, &shr_i->operands[1], &kr) &&
                            msp_try_eval_const16(c, &shl_i->operands[1], &kl)) {
                            kr &= 15u; kl &= 15u;
                            if (kr >= 1u && kr <= 15u && kr + kl == 16u) {
                                c->inst_synth[iid].kind = MSP_SYNTH_FSHR16I;
                                c->inst_synth[iid].op0  = shl_i->operands[0]; /* hi (b) */
                                c->inst_synth[iid].op1  = shr_i->operands[0]; /* lo (a) */
                                c->inst_synth[iid].imm  = kr;
                                continue;
                            }
                        }
                    }
                }
            }
            /* Match 32-bit carry/borrow add/sub: add/sub.i16(h0, zext.i16(cmp_lt_u.i16(ca, cb))). */
            if ((inst->op == PIR_OP_ADD || inst->op == PIR_OP_SUB) &&
                msp_val_width(inst->ty) == 2u &&
                (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                bool is_sub = (inst->op == PIR_OP_SUB);
                for (uint32_t ci = 0u; ci < (is_sub ? 1u : 2u); ++ci) {
                    uint32_t cy_idx = is_sub ? 1u : (1u - ci);
                    if (inst->operands[cy_idx].kind != PIR_OPER_VAL) continue;
                    PirInstId zid = c->val_def_inst[inst->operands[cy_idx].u.val];
                    if (zid == PIR_INVALID_ID || c->inst_fused[zid] ||
                        c->inst_synth[zid].kind != MSP_SYNTH_NONE) continue;
                    const PirInst *zi = &fn->insts.data[zid];
                    if (zi->op != PIR_OP_ZEXT || zi->operand_count != 1u ||
                        zi->operands[0].kind != PIR_OPER_VAL ||
                        msp_val_width(zi->operands[0].type) != 1u) continue;
                    PirInstId cid = c->val_def_inst[zi->operands[0].u.val];
                    if (cid == PIR_INVALID_ID || c->inst_fused[cid] ||
                        c->inst_synth[cid].kind != MSP_SYNTH_NONE) continue;
                    const PirInst *cmpi = &fn->insts.data[cid];
                    if (cmpi->op == PIR_OP_CMP_LT_U && msp_val_width(cmpi->ty) == 2u) {
                        c->inst_synth[iid].kind   = MSP_SYNTH_ADD_CY;
                        c->inst_synth[iid].op0    = inst->operands[1u - cy_idx];
                        c->inst_synth[iid].op1    = cmpi->operands[0];
                        c->inst_synth[iid].op2    = cmpi->operands[1];
                        c->inst_synth[iid].is_sub = is_sub;
                        break;
                    }
                }
                if (c->inst_synth[iid].kind == MSP_SYNTH_ADD_CY) continue;
            }
            /* Fold cmp_eq.i8(C, 0) / cmp_ne.i8(C, 0) where C is a single-use 16-bit cmp or synth cmp. */
            if ((inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) &&
                msp_val_width(inst->operands[0].type) == 1u &&
                inst->operands[0].kind == PIR_OPER_VAL &&
                msp_op_is_imm16(&inst->operands[1], 0u)) {
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_uses[cv] == 1u && !c->inst_fused[ciid]) {
                    if (c->inst_synth[ciid].kind == MSP_SYNTH_CMP) {
                        MspSynthInfo sc = c->inst_synth[ciid];
                        c->inst_synth[iid].kind  = MSP_SYNTH_CMP;
                        c->inst_synth[iid].cc    = (inst->op == PIR_OP_CMP_EQ) ? msp_invert_cond(sc.cc) : sc.cc;
                        c->inst_synth[iid].op0   = sc.op0;
                        c->inst_synth[iid].op1   = sc.op1;
                        c->inst_synth[iid].width = sc.width;
                        continue;
                    }
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U &&
                        msp_val_width(cmp->operands[0].type) == 2u) {
                        MCond c0 = pir_isel_icmp_to_mcond(cmp->op);
                        c->inst_synth[iid].kind  = MSP_SYNTH_CMP;
                        c->inst_synth[iid].cc    = (inst->op == PIR_OP_CMP_EQ) ? msp_invert_cond(c0) : c0;
                        c->inst_synth[iid].op0   = cmp->operands[0];
                        c->inst_synth[iid].op1   = cmp->operands[1];
                        c->inst_synth[iid].width = 2u;
                        continue;
                    }
                }
            }
        }
    }

    /* Pass 2a: address folding (ALLOCA_PTR / PTR_ADD(base, imm16)) and CMP_* + BR fusion. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];

            if (inst->op == PIR_OP_PTR_ADD && inst->operands[0].kind == PIR_OPER_VAL &&
                inst->operands[1].kind == PIR_OPER_IMM_INT) {
                PirValueId bv = inst->operands[0].u.val;
                PirInstId biid = c->val_def_inst[bv];
                if (biid != PIR_INVALID_ID && fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                    c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                    ptr_folded[biid]++;
                }
            }

            if ((inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) &&
                c->inst_synth[iid].kind == MSP_SYNTH_NONE) {
                const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                if (pop->kind == PIR_OPER_VAL) {
                    PirValueId pv = pop->u.val;
                    PirInstId piid = c->val_def_inst[pv];
                    if (piid != PIR_INVALID_ID && !c->inst_fused[piid]) {
                        const PirInst *pi = &fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[pv] != UINT32_MAX) {
                            ptr_folded[piid]++;
                        } else if (pi->op == PIR_OP_PTR_ADD &&
                                   pi->operands[0].kind == PIR_OPER_VAL &&
                                   pi->operands[1].kind == PIR_OPER_IMM_INT) {
                            PirIselConstPtrChain chain;
                            pir_isel_trace_const_ptr_chain(fn, NULL, c->val_def_inst, pv,
                                                           -32768, 32767, NULL, NULL, NULL, &chain);
                            if (chain.steps > 0u) {
                                ptr_folded[piid]++;
                                PirInstId biid = c->val_def_inst[chain.base_val];
                                bool is_al = (biid != PIR_INVALID_ID &&
                                              fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                              c->alloca_slot && c->alloca_slot[chain.base_val] != UINT32_MAX);
                                if (!is_al && chain.base_val < nv) val_is_base[chain.base_val] = 1u;
                            }
                        }
                    }
                }
            }

            if (inst->op == PIR_OP_BR && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                    c->val_uses[cv] == 1u && !c->inst_fused[ciid] && !c->is_fusion_root[ciid]) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if (c->inst_synth[ciid].kind == MSP_SYNTH_CMP ||
                        (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U)) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }
        }
    }

    /* Pass 2b: suppress PTR_ADD chain & ALLOCA_PTR whose every use folded into mem ops / FRAME_ADDR. */
    for (uint32_t pass = 0u; pass < 8u; ++pass) {
        bool prog = false;
        for (uint32_t iid = 0u; iid < ni; ++iid) {
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_PTR_ADD &&
                inst->results[0] != PIR_INVALID_ID &&
                !val_is_base[inst->results[0]] &&
                c->val_uses[inst->results[0]] > 0u &&
                ptr_folded[iid] == c->val_uses[inst->results[0]]) {
                c->inst_fused[iid] = 1u;
                prog = true;
                if (inst->operands[0].kind == PIR_OPER_VAL &&
                    inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    PirInstId biid = c->val_def_inst[inst->operands[0].u.val];
                    if (biid != PIR_INVALID_ID && fn->insts.data[biid].op == PIR_OP_PTR_ADD) {
                        ptr_folded[biid]++;
                    }
                }
            }
        }
        if (!prog) break;
    }
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (c->inst_fused[iid]) continue;
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_ALLOCA_PTR &&
            inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
        }
    }

    /* Pass 2c: pure dead-code sweep after synthetic rewrites so replaced byte-split & sext32
     * intermediates disappear cleanly without breaking any live multi-use values. */
    uint32_t *rem_uses = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    if (!rem_uses) abort();
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_DBG_DECLARE || inst->op == PIR_OP_DBG_VALUE) continue;
            const MspSynthInfo *si = &c->inst_synth[iid];
            if (si->kind == MSP_SYNTH_COPY || si->kind == MSP_SYNTH_SHLI ||
                si->kind == MSP_SYNTH_ANDI || si->kind == MSP_SYNTH_PROMO_STORE) {
                if (si->op0.kind == PIR_OPER_VAL && si->op0.u.val < nv) rem_uses[si->op0.u.val]++;
            } else if (si->kind == MSP_SYNTH_MUL || si->kind == MSP_SYNTH_CMP ||
                       si->kind == MSP_SYNTH_FSHR16I) {
                if (si->op0.kind == PIR_OPER_VAL && si->op0.u.val < nv) rem_uses[si->op0.u.val]++;
                if (si->op1.kind == PIR_OPER_VAL && si->op1.u.val < nv) rem_uses[si->op1.u.val]++;
            } else if (si->kind == MSP_SYNTH_ADD_CY) {
                if (si->op0.kind == PIR_OPER_VAL && si->op0.u.val < nv) rem_uses[si->op0.u.val]++;
                if (si->op1.kind == PIR_OPER_VAL && si->op1.u.val < nv) rem_uses[si->op1.u.val]++;
                if (si->op2.kind == PIR_OPER_VAL && si->op2.u.val < nv) rem_uses[si->op2.u.val]++;
            } else if (si->kind == MSP_SYNTH_PROMO_LOAD) {
                /* no PIR operand uses */
            } else if (c->is_fusion_root[iid] && inst->op == PIR_OP_BR) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                const MspSynthInfo *csi = &c->inst_synth[ciid];
                if (csi->kind == MSP_SYNTH_CMP) {
                    if (csi->op0.kind == PIR_OPER_VAL && csi->op0.u.val < nv) rem_uses[csi->op0.u.val]++;
                    if (csi->op1.kind == PIR_OPER_VAL && csi->op1.u.val < nv) rem_uses[csi->op1.u.val]++;
                } else {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    for (uint32_t k = 0u; k < cmp->operand_count; ++k) {
                        if (cmp->operands[k].kind == PIR_OPER_VAL && cmp->operands[k].u.val < nv) {
                            rem_uses[cmp->operands[k].u.val]++;
                        }
                    }
                }
            } else {
                for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                    if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                        rem_uses[inst->operands[k].u.val]++;
                    }
                }
                /* If LOAD/STORE folded a PTR_ADD chain, keep the chain's root base operand alive. */
                if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                    const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                    if (pop->kind == PIR_OPER_VAL) {
                        PirInstId piid = c->val_def_inst[pop->u.val];
                        if (piid != PIR_INVALID_ID && c->inst_fused[piid] &&
                            fn->insts.data[piid].op == PIR_OP_PTR_ADD &&
                            fn->insts.data[piid].operands[0].kind == PIR_OPER_VAL &&
                            fn->insts.data[piid].operands[1].kind == PIR_OPER_IMM_INT) {
                            PirIselConstPtrChain chain;
                            pir_isel_trace_const_ptr_chain(fn, NULL, c->val_def_inst, pop->u.val,
                                                           -32768, 32767, NULL, NULL, NULL, &chain);
                            if (chain.steps > 0u) {
                                PirInstId biid = c->val_def_inst[chain.base_val];
                                bool is_al = (biid != PIR_INVALID_ID &&
                                              fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                              c->alloca_slot &&
                                              c->alloca_slot[chain.base_val] != UINT32_MAX);
                                if (!is_al && chain.base_val < nv) {
                                    rem_uses[chain.base_val]++;
                                }
                            }
                        }
                    }
                }
            }
            uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                        : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                    if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                        inst->targets[t].args[a].u.val < nv) {
                        rem_uses[inst->targets[t].args[a].u.val]++;
                    }
                }
            }
            for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                const PirBranchTarget *bt = &inst->switch_cases[k].target;
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                        rem_uses[bt->args[a].u.val]++;
                    }
                }
            }
        }
    }
    for (uint32_t v = 0u; v < nv; ++v) {
        if (c->ro_pinned_val[v] || val_is_base[v]) rem_uses[v]++;
    }
    bool dce_changed = true;
    while (dce_changed) {
        dce_changed = false;
        for (uint32_t b = nb; b-- > 0u; ) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = blk->insts.len; j-- > 0u; ) {
                PirInstId iid = blk->insts.data[j];
                if (c->inst_fused[iid]) continue;
                const PirInst *inst = &fn->insts.data[iid];
                const MspSynthInfo *si = &c->inst_synth[iid];
                if (si->kind == MSP_SYNTH_PROMO_STORE || si->kind == MSP_SYNTH_PROMO_LOAD) continue;
                if (si->kind == MSP_SYNTH_NONE && !msp_inst_is_pure(inst)) continue;
                if (inst->results[0] == PIR_INVALID_ID || inst->results[1] != PIR_INVALID_ID) continue;
                if (rem_uses[inst->results[0]] != 0u) continue;
                c->inst_fused[iid] = 1u;
                dce_changed = true;
                if (si->kind == MSP_SYNTH_COPY || si->kind == MSP_SYNTH_SHLI || si->kind == MSP_SYNTH_ANDI) {
                    if (si->op0.kind == PIR_OPER_VAL && rem_uses[si->op0.u.val] > 0u) rem_uses[si->op0.u.val]--;
                } else if (si->kind == MSP_SYNTH_MUL || si->kind == MSP_SYNTH_CMP ||
                           si->kind == MSP_SYNTH_FSHR16I) {
                    if (si->op0.kind == PIR_OPER_VAL && rem_uses[si->op0.u.val] > 0u) rem_uses[si->op0.u.val]--;
                    if (si->op1.kind == PIR_OPER_VAL && rem_uses[si->op1.u.val] > 0u) rem_uses[si->op1.u.val]--;
                } else if (si->kind == MSP_SYNTH_ADD_CY) {
                    if (si->op0.kind == PIR_OPER_VAL && rem_uses[si->op0.u.val] > 0u) rem_uses[si->op0.u.val]--;
                    if (si->op1.kind == PIR_OPER_VAL && rem_uses[si->op1.u.val] > 0u) rem_uses[si->op1.u.val]--;
                    if (si->op2.kind == PIR_OPER_VAL && rem_uses[si->op2.u.val] > 0u) rem_uses[si->op2.u.val]--;
                } else {
                    for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                        if (inst->operands[k].kind == PIR_OPER_VAL && rem_uses[inst->operands[k].u.val] > 0u) {
                            rem_uses[inst->operands[k].u.val]--;
                        }
                    }
                }
            }
        }
    }
    free(rem_uses);
    free(ptr_folded);
    free(val_is_base);
}

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((MspISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(MspISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

/* =========================================================================
 * MSP430 ABI Argument Placement Planner (Clang / TI EABI)
 * ========================================================================= */

static uint64_t msp_plan_args(uint32_t nargs, bool is_variadic,
                              const uint64_t *byval_sz, const uint8_t *group_words,
                              MPReg *out_reg, int64_t *out_stk_off) {
    uint32_t gp_idx = 0u;
    uint64_t stk_off = 0u;
    for (uint32_t i = 0u; i < nargs; ) {
        if (byval_sz && byval_sz[i] > 0u) {
            /* Inline byval copy on 2-byte-aligned stack; does NOT consume r12..r15. */
            if (out_reg) out_reg[i] = MREG_NONE;
            if (out_stk_off) out_stk_off[i] = (int64_t)stk_off;
            stk_off += (byval_sz[i] + 1u) & ~(uint64_t)1u;
            i++;
            continue;
        }
        uint32_t gw = (group_words && group_words[i] >= 2u && i + group_words[i] <= nargs)
                      ? (uint32_t)group_words[i] : 1u;
        if (!is_variadic && gp_idx + gw <= 4u) {
            for (uint32_t k = 0u; k < gw; ++k) {
                if (out_reg) out_reg[i + k] = MSP_ARG_REGS[gp_idx++];
                if (out_stk_off) out_stk_off[i + k] = -1;
            }
        } else {
            for (uint32_t k = 0u; k < gw; ++k) {
                if (out_reg) out_reg[i + k] = MREG_NONE;
                if (out_stk_off) out_stk_off[i + k] = (int64_t)stk_off;
                stk_off += 2u;
            }
        }
        i += gw;
    }
    return stk_off;
}

static void emit_call_inst(MspISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;
    bool is_ind  = (inst->op == PIR_OP_CALL_INDIRECT);

    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_variadic               = csig.is_variadic;
    PirType ret_ty                 = csig.ret_type;
    const PirParamDecl *cal_params = csig.params;
    uint32_t cal_param_cnt         = csig.param_count;

    uint32_t first_arg = 1u;
    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;

    MVReg ind_target = MVREG_NONE;
    if (is_ind) {
        ind_target = mat_op(c, &inst->operands[0], loc);
    }

    uint64_t *byval_sz  = nargs ? (uint64_t *)calloc(nargs, sizeof(uint64_t)) : NULL;
    uint8_t  *grp_words = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    MPReg    *arg_regs  = nargs ? (MPReg *)calloc(nargs, sizeof(MPReg)) : NULL;
    int64_t  *arg_off   = nargs ? (int64_t *)calloc(nargs, sizeof(int64_t)) : NULL;
    MVReg    *arg_vregs = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    if (nargs && (!byval_sz || !grp_words || !arg_regs || !arg_off || !arg_vregs)) abort();

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        uint32_t pi = i;
        if (cal_params && pi < cal_param_cnt && cal_params[pi].abi_byval_size > 0u) {
            byval_sz[i] = cal_params[pi].abi_byval_size;
        }
        if (aop->call_byval_size > 0u) {
            byval_sz[i] = aop->call_byval_size;
        }
        if (cal_params && pi < cal_param_cnt && cal_params[pi].abi_group_words >= 2u) {
            grp_words[i] = cal_params[pi].abi_group_words;
        }
        if (aop->call_group_words >= 2u) {
            grp_words[i] = aop->call_group_words;
        }
        arg_vregs[i] = mat_op(c, aop, loc);
    }

    c->mf->has_calls = true;
    uint64_t out_bytes = msp_plan_args(nargs, is_variadic, byval_sz, grp_words, arg_regs, arg_off);
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 2u, loc, mop_imm((int64_t)out_bytes)));
    }

    /* 1. Store stack arguments and inline byval copies first. */
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (arg_regs[i] != MREG_NONE) continue;
        if (byval_sz[i] > 0u) {
            MInst cp = minst_make_2(MI_COPY_OUTARG_MEM, 2u, loc,
                mop_vreg_use(arg_vregs[i]), mop_imm(arg_off[i]));
            cp.aux_id   = (uint32_t)byval_sz[i];
            emit(c, cp);
        } else {
            emit(c, minst_make_2(MI_STORE_OUTARG, 2u, loc, mop_vreg_use(arg_vregs[i]), mop_imm(arg_off[i])));
        }
    }

    /* 2. Move register arguments into fixed r12..r15 (via parallel copy to avoid clobbers). */
    MPCopyEntry reg_ents[5];
    uint32_t nreg = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (arg_regs[i] == MREG_NONE) continue;
        MVReg pv = new_gp(c);
        c->mf->vregs.data[pv].fixed_preg = arg_regs[i];
        memset(&reg_ents[nreg], 0, sizeof(MPCopyEntry));
        reg_ents[nreg].dst       = pv;
        reg_ents[nreg].src       = arg_vregs[i];
        reg_ents[nreg].rclass    = MREG_CLASS_GP;
        reg_ents[nreg].byte_size = 2u;
        nreg++;
    }
    MVReg ind_v = MVREG_NONE;
    if (is_ind) {
        /* Pin indirect call target in r9 (MSP_SCRATCH_GP2: disjoint from r12..r15,
         * pcopy_cyc_gp = r11, and pcopy_slot_gp = r10; msp430_frame.c saves/restores r9). */
        ind_v = new_gp(c);
        c->mf->vregs.data[ind_v].fixed_preg = MSP_R9;
        memset(&reg_ents[nreg], 0, sizeof(MPCopyEntry));
        reg_ents[nreg].dst       = ind_v;
        reg_ents[nreg].src       = ind_target;
        reg_ents[nreg].rclass    = MREG_CLASS_GP;
        reg_ents[nreg].byte_size = 2u;
        nreg++;
    }
    if (nreg > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, reg_ents, nreg);
        MInst pc = minst_make(MI_PCOPY, 2u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }

    uint32_t rc = pir_inst_result_count(inst);
    if (rc == 1u && ret_ty.kind == PIR_TYPE_SCALAR && ret_ty.u.scalar == PIR_SCALAR_VOID) {
        rc = 0u;
    }
    if (rc > 4u) rc = 4u;

    MInst call_ins;
    if (is_ind) {
        call_ins = minst_make_1(MI_AVR_ICALL, 2u, loc, mop_vreg_use(ind_v));
    } else {
        call_ins = minst_make_1(MI_AVR_CALL, 2u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
    }
    call_ins.is_call = true;
    for (uint32_t k = 0u; k < rc; ++k) {
        if (call_ins.op_count < MINST_MAX_OPS) {
            call_ins.ops[call_ins.op_count++] = mop_preg_def(MSP_ARG_REGS[k]);
        }
    }
    emit(c, call_ins);

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 2u, loc, mop_imm((int64_t)out_bytes)));
    }

    /* 3. Capture return value(s) from r12..r15. */
    for (uint32_t k = 0u; k < rc; ++k) {
        PirValueId rvid = pir_inst_result(inst, k);
        if (rvid == PIR_INVALID_ID) continue;
        MVReg rv = c->val_vreg[rvid];
        MPReg rpreg = MSP_ARG_REGS[k];
        if (c->mf->vregs.data[rv].hint_preg == MREG_NONE) {
            c->mf->vregs.data[rv].hint_preg = rpreg;
        }
        emit(c, minst_make_2(MI_COPY, 2u, loc,
            mop_vreg_def(rv), mop_preg_use(rpreg)));
    }

    free(byval_sz);
    free(grp_words);
    free(arg_regs);
    free(arg_off);
    free(arg_vregs);
}

static void isel_div_rem(MspISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    uint8_t w   = msp_val_width(inst->ty);
    bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
    bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
    MVReg dst   = c->val_vreg[inst->results[0]];
    MVReg a     = mat_ext16(c, &inst->operands[0], w, is_s, loc);
    MVReg b     = mat_ext16(c, &inst->operands[1], w, is_s, loc);

    if (!(inst->flags & PIR_FLAG_UNSAFE)) {
        emit_trap_if_cmp_imm(c, b, 0u, MCOND_EQ, loc);
    }

    MVReg is_min_m1 = MVREG_NONE;
    MVReg call_b = b;
    if (is_s && !(inst->flags & PIR_FLAG_UNSAFE)) {
        uint16_t min_u = (w == 1u) ? (uint16_t)0xFF80u : (uint16_t)0x8000u;
        MVReg eq_min = new_gp(c), eq_m1 = new_gp(c);
        emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
            mop_vreg_def(eq_min), mop_vreg_use(a), mop_imm((int64_t)min_u), mop_cond(MCOND_EQ)));
        emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
            mop_vreg_def(eq_m1), mop_vreg_use(b), mop_imm((int64_t)0xFFFFu), mop_cond(MCOND_EQ)));
        is_min_m1 = new_gp(c);
        emit(c, minst_make_3(MI_AVR_AND, 2u, loc,
            mop_vreg_def(is_min_m1), mop_vreg_use(eq_min), mop_vreg_use(eq_m1)));
        if (inst->flags & PIR_FLAG_WRAP) {
            MVReg one_r = new_gp(c);
            emit_li(c, one_r, 1u, loc);
            call_b = new_gp(c);
            emit(c, minst_make_4(MI_AVR_SELECT, 2u, loc,
                mop_vreg_def(call_b), mop_vreg_use(is_min_m1), mop_vreg_use(one_r), mop_vreg_use(b)));
        } else {
            emit_trap_if_nz(c, is_min_m1, loc);
        }
    }

    MVReg pa = new_gp(c); c->mf->vregs.data[pa].fixed_preg = MSP_R12;
    MVReg pb = new_gp(c); c->mf->vregs.data[pb].fixed_preg = MSP_R13;
    MPCopyEntry ents[2];
    memset(ents, 0, sizeof(ents));
    ents[0].dst = pa; ents[0].src = a;      ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
    ents[1].dst = pb; ents[1].src = call_b; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
    uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
    MInst pc = minst_make(MI_PCOPY, 2u, loc); pc.aux_id = pid; emit(c, pc);

    const char *hname = is_s ? (is_rem ? "__modhi3" : "__divhi3")
                             : (is_rem ? "__umodhi3" : "__udivhi3");
    MInst cl = minst_make_1(MI_AVR_CALL, 2u, loc, mop_sym(hname, 0, true, false, false));
    cl.is_call  = true;
    emit(c, cl);

    MVReg res = (is_min_m1 != MVREG_NONE && (inst->flags & PIR_FLAG_WRAP)) ? new_gp(c) : dst;
    emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(res), mop_preg_use(MSP_R12)));

    if (is_min_m1 != MVREG_NONE && (inst->flags & PIR_FLAG_WRAP)) {
        MVReg wrap_v = new_gp(c);
        emit_li(c, wrap_v, is_rem ? 0u : ((w == 1u) ? (uint16_t)0xFF80u : (uint16_t)0x8000u), loc);
        emit(c, minst_make_4(MI_AVR_SELECT, 2u, loc,
            mop_vreg_def(dst), mop_vreg_use(is_min_m1), mop_vreg_use(wrap_v), mop_vreg_use(res)));
    }
}

static bool msp_try_eval_const16(const MspISelCtx *c, const PirOperand *op, uint16_t *out_val) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out_val = pir_isel_eval_imm_u16(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && c->val_def_inst) {
        PirInstId diid = c->val_def_inst[op->u.val];
        if (diid != PIR_INVALID_ID) {
            const PirInst *d = &c->fn->insts.data[diid];
            if (d->op == PIR_OP_CONST && d->operands[0].kind == PIR_OPER_IMM_INT) {
                *out_val = pir_isel_eval_imm_u16(&d->operands[0]);
                return true;
            }
        }
    }
    return false;
}

/* Emit non-trapping 16x16->16 multiply: constant strength reduction, sign-mask reduction,
 * or standard TI EABI `call #__mspabi_mpyi`. */
static void msp_emit_mul16(MspISelCtx *c, MVReg dst, const PirOperand *op0,
                           const PirOperand *op1, uint32_t loc) {
    uint16_t c0 = 0u, c1 = 0u;
    bool has_c0 = msp_try_eval_const16(c, op0, &c0);
    bool has_c1 = msp_try_eval_const16(c, op1, &c1);
    if (has_c0 && has_c1) {
        emit_li(c, dst, (uint16_t)(c0 * c1), loc);
        return;
    }
    if (has_c0 || has_c1) {
        uint16_t k = has_c1 ? c1 : c0;
        const PirOperand *vop = has_c1 ? op0 : op1;
        if (k == 0u) {
            emit_li(c, dst, 0u, loc);
            return;
        }
        MVReg x = mat_op(c, vop, loc);
        if (k == 1u) {
            emit_copy(c, dst, x, loc);
            return;
        }
        if (k == 0xFFFFu) {
            MVReg z = new_gp(c);
            emit_li(c, z, 0u, loc);
            emit(c, minst_make_3(MI_AVR_SUB, 2u, loc,
                mop_vreg_def(dst), mop_vreg_use(z), mop_vreg_use(x)));
            return;
        }
        if ((k & (uint16_t)(k - 1u)) == 0u) {
            uint16_t sh = 0u;
            while (((uint16_t)(1u << sh)) != k && sh < 15u) sh++;
            emit(c, minst_make_3(MI_AVR_SHLI, 2u, loc,
                mop_vreg_def(dst), mop_vreg_use(x), mop_imm((int64_t)sh)));
            return;
        }
        if (k == 3u || k == 5u || k == 9u) {
            int64_t sh = (k == 3u) ? 1 : ((k == 5u) ? 2 : 3);
            MVReg t = new_gp(c);
            emit(c, minst_make_3(MI_AVR_SHLI, 2u, loc,
                mop_vreg_def(t), mop_vreg_use(x), mop_imm(sh)));
            emit(c, minst_make_3(MI_AVR_ADD, 2u, loc,
                mop_vreg_def(dst), mop_vreg_use(t), mop_vreg_use(x)));
            return;
        }
        if (k == 6u || k == 10u) {
            int64_t sh = (k == 6u) ? 1 : 2;
            MVReg t1 = new_gp(c), t2 = new_gp(c);
            emit(c, minst_make_3(MI_AVR_SHLI, 2u, loc,
                mop_vreg_def(t1), mop_vreg_use(x), mop_imm(sh)));
            emit(c, minst_make_3(MI_AVR_ADD, 2u, loc,
                mop_vreg_def(t2), mop_vreg_use(t1), mop_vreg_use(x)));
            emit(c, minst_make_3(MI_AVR_SHLI, 2u, loc,
                mop_vreg_def(dst), mop_vreg_use(t2), mop_imm(1)));
            return;
        }
        if (k == 7u) {
            MVReg t = new_gp(c);
            emit(c, minst_make_3(MI_AVR_SHLI, 2u, loc,
                mop_vreg_def(t), mop_vreg_use(x), mop_imm(3)));
            emit(c, minst_make_3(MI_AVR_SUB, 2u, loc,
                mop_vreg_def(dst), mop_vreg_use(t), mop_vreg_use(x)));
            return;
        }
    }

    /* Sign-mask multiply: x * (y >>s 15) == -(x & (y >>s 15)) (0 or -x). */
    PirOperand dummy_x;
    if (msp_match_sar15(c, op1, &dummy_x) || msp_match_sar15(c, op0, &dummy_x)) {
        bool rhs_mask = msp_match_sar15(c, op1, &dummy_x);
        MVReg val_r  = mat_op(c, rhs_mask ? op0 : op1, loc);
        MVReg mask_r = mat_op(c, rhs_mask ? op1 : op0, loc);
        MVReg t = new_gp(c), z = new_gp(c);
        emit(c, minst_make_3(MI_AVR_AND, 2u, loc,
            mop_vreg_def(t), mop_vreg_use(val_r), mop_vreg_use(mask_r)));
        emit_li(c, z, 0u, loc);
        emit(c, minst_make_3(MI_AVR_SUB, 2u, loc,
            mop_vreg_def(dst), mop_vreg_use(z), mop_vreg_use(t)));
        return;
    }

    MVReg lhs = mat_op(c, op0, loc);
    MVReg rhs = mat_op(c, op1, loc);
    c->mf->has_calls = true;
    MVReg pa = new_gp(c); c->mf->vregs.data[pa].fixed_preg = MSP_R12;
    MVReg pb = new_gp(c); c->mf->vregs.data[pb].fixed_preg = MSP_R13;
    MPCopyEntry ents[2];
    memset(ents, 0, sizeof(ents));
    ents[0].dst = pa; ents[0].src = lhs; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
    ents[1].dst = pb; ents[1].src = rhs; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
    uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
    MInst pc = minst_make(MI_PCOPY, 2u, loc); pc.aux_id = pid; emit(c, pc);

    MInst cl = minst_make_1(MI_AVR_CALL, 2u, loc, mop_sym("__mspabi_mpyi", 0, true, false, false));
    cl.is_call = true;
    emit(c, cl);

    if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) {
        c->mf->vregs.data[dst].hint_preg = MSP_R12;
    }
    emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(dst), mop_preg_use(MSP_R12)));
}

static void msp_emit_cmp16_set(MspISelCtx *c, MVReg dst, const PirOperand *op0,
                               const PirOperand *op1, MCond cc, uint32_t loc) {
    if (op1->kind == PIR_OPER_IMM_INT) {
        MVReg lhs = mat_op(c, op0, loc);
        uint16_t imm = pir_isel_eval_imm_u16(op1);
        emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm), mop_cond(cc)));
    } else if (op0->kind == PIR_OPER_IMM_INT) {
        MVReg lhs = mat_op(c, op1, loc);
        uint16_t imm = pir_isel_eval_imm_u16(op0);
        emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm),
            mop_cond(msp_swap_cond(cc))));
    } else {
        MVReg lhs = mat_op(c, op0, loc);
        MVReg rhs = mat_op(c, op1, loc);
        emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
            mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc)));
    }
}

static void isel_inst(MspISelCtx *c, PirInstId iid, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;

    if (c->inst_synth && c->inst_synth[iid].kind != MSP_SYNTH_NONE) {
        const MspSynthInfo *si = &c->inst_synth[iid];
        switch (si->kind) {
            case MSP_SYNTH_COPY: {
                MVReg dst = c->val_vreg[inst->results[0]];
                MVReg src = mat_op(c, &si->op0, loc);
                emit_copy(c, dst, src, loc);
                return;
            }
            case MSP_SYNTH_SHLI: {
                MVReg dst = c->val_vreg[inst->results[0]];
                MVReg src = mat_op(c, &si->op0, loc);
                emit(c, minst_make_3(MI_AVR_SHLI, 2u, loc,
                    mop_vreg_def(dst), mop_vreg_use(src), mop_imm((int64_t)si->imm)));
                return;
            }
            case MSP_SYNTH_MUL: {
                MVReg dst = c->val_vreg[inst->results[0]];
                msp_emit_mul16(c, dst, &si->op0, &si->op1, loc);
                return;
            }
            case MSP_SYNTH_CMP: {
                MVReg dst = c->val_vreg[inst->results[0]];
                msp_emit_cmp16_set(c, dst, &si->op0, &si->op1, si->cc, loc);
                return;
            }
            case MSP_SYNTH_ANDI: {
                MVReg dst = c->val_vreg[inst->results[0]];
                MVReg src = mat_op(c, &si->op0, loc);
                emit(c, minst_make_3(MI_AVR_ANDI, 2u, loc,
                    mop_vreg_def(dst), mop_vreg_use(src), mop_imm((int64_t)si->imm)));
                return;
            }
            case MSP_SYNTH_FSHR16I: {
                MVReg dst = c->val_vreg[inst->results[0]];
                MVReg b_hi = mat_op(c, &si->op0, loc);
                MVReg a_lo = mat_op(c, &si->op1, loc);
                emit(c, minst_make_4(MI_AVR_FSHR16I, 2u, loc,
                    mop_vreg_def(dst), mop_vreg_use(b_hi), mop_vreg_use(a_lo),
                    mop_imm((int64_t)si->imm)));
                return;
            }
            case MSP_SYNTH_ADD_CY: {
                MVReg dst = c->val_vreg[inst->results[0]];
                MVReg h0  = mat_op(c, &si->op0, loc);
                MVReg ca  = mat_op(c, &si->op1, loc);
                MVReg cb  = mat_op(c, &si->op2, loc);
                MInst ins = minst_make_4(MI_AVR_ADD_CY, 2u, loc,
                    mop_vreg_def(dst), mop_vreg_use(h0), mop_vreg_use(ca), mop_vreg_use(cb));
                ins.is_signed = si->is_sub;
                emit(c, ins);
                return;
            }
            case MSP_SYNTH_PROMO_LOAD: {
                MVReg dst = c->val_vreg[inst->results[0]];
                emit_copy(c, dst, c->promo_slots[si->promo_id].vreg, loc);
                return;
            }
            case MSP_SYNTH_PROMO_STORE: {
                MVReg pv = c->promo_slots[si->promo_id].vreg;
                if (si->op0.kind == PIR_OPER_IMM_INT) {
                    uint16_t iv = pir_isel_eval_imm_u16(&si->op0);
                    if (si->width == 1u) iv &= 0xFFu;
                    emit_li(c, pv, iv, loc);
                } else {
                    MVReg val = mat_op(c, &si->op0, loc);
                    if (si->width == 1u && !msp_is_already_zext8(c, &si->op0)) {
                        emit_zext8(c, pv, val, loc);
                    } else {
                        emit_copy(c, pv, val, loc);
                    }
                }
                return;
            }
            case MSP_SYNTH_NONE:
                break;
        }
    }

    switch ((unsigned)inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name,
                              inst->operands[0].u.sym.offset, loc);
            } else {
                emit_li(c, dst, pir_isel_eval_imm_u16(&inst->operands[0]), loc);
            }
            return;
        }

        case PIR_OP_COPY: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, loc);
            return;
        }

        case PIR_OP_ADDR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit_sym_addr(c, dst, inst->operands[0].u.sym.name,
                          inst->operands[0].u.sym.offset, loc);
            return;
        }

        case PIR_OP_ALLOCA_PTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint32_t sid = c->alloca_slot[inst->results[0]];
            emit(c, minst_make_2(MI_FRAME_ADDR, 2u, loc, mop_vreg_def(dst), mop_slot(sid)));
            return;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg sz  = mat_op(c, &inst->operands[0], loc);
            uint32_t al = inst->align >= 2u ? inst->align : 2u;

            /* Round size up to al (power of 2 >= 2), subtract from SP, mask SP to al. */
            MVReg rsz = new_gp(c);
            emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                mop_vreg_def(rsz), mop_vreg_use(sz), mop_imm((int64_t)(al - 1u))));

            MVReg asz = new_gp(c);
            emit(c, minst_make_3(MI_AVR_ANDI, 2u, loc,
                mop_vreg_def(asz), mop_vreg_use(rsz), mop_imm((int64_t)(uint16_t)(~(al - 1u)))));

            MVReg sp0 = new_gp(c);
            emit(c, minst_make_1(MI_AVR_IN_SP, 2u, loc, mop_vreg_def(sp0)));

            MVReg sp1 = new_gp(c);
            emit(c, minst_make_3(MI_AVR_SUB, 2u, loc,
                mop_vreg_def(sp1), mop_vreg_use(sp0), mop_vreg_use(asz)));

            MVReg sp2 = sp1;
            if (al > 2u) {
                sp2 = new_gp(c);
                emit(c, minst_make_3(MI_AVR_ANDI, 2u, loc,
                    mop_vreg_def(sp2), mop_vreg_use(sp1), mop_imm((int64_t)(uint16_t)(~(al - 1u)))));
            }

            emit(c, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_vreg_use(sp2)));
            emit_copy(c, dst, sp2, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit(c, minst_make_1(MI_AVR_IN_SP, 2u, loc, mop_vreg_def(dst)));
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg spv = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_vreg_use(spv)));
            return;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int16_t off = (int16_t)pir_isel_eval_imm_u16(&inst->operands[1]);
                if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                    uint16_t a = pir_isel_eval_imm_u16(&inst->operands[0]);
                    emit_li(c, dst, (uint16_t)(a + (uint16_t)off), loc);
                    return;
                }
                if (inst->operands[0].kind == PIR_OPER_VAL) {
                    PirValueId bv = inst->operands[0].u.val;
                    PirInstId biid = c->val_def_inst[bv];
                    if (biid != PIR_INVALID_ID &&
                        c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                        c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                        uint32_t sid = c->alloca_slot[bv];
                        emit(c, minst_make_3(MI_FRAME_ADDR, 2u, loc,
                            mop_vreg_def(dst), mop_slot(sid), mop_imm((int64_t)off)));
                        return;
                    }
                }
                MVReg base = mat_op(c, &inst->operands[0], loc);
                if (off == 0) {
                    emit_copy(c, dst, base, loc);
                } else {
                    emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_imm((int64_t)off)));
                }
            } else {
                MVReg base = mat_op(c, &inst->operands[0], loc);
                MVReg idx  = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(MI_AVR_ADD, 2u, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(idx)));
            }
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = msp_val_width(inst->ty);
            uint8_t aw = (w == 2u && inst->align == 1u) ? 1u : w;
            if (inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId pv = inst->operands[0].u.val;
                PirInstId piid = c->val_def_inst[pv];
                if (piid != PIR_INVALID_ID) {
                    const PirInst *pi = &c->fn->insts.data[piid];
                    if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                        c->alloca_slot[pv] != UINT32_MAX) {
                        MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                            mop_vreg_def(dst), mop_slot(c->alloca_slot[pv]), mop_imm(0));
                        ld.aux_width = aw;
                        emit(c, ld);
                        return;
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_IMM_INT) {
                        PirIselConstPtrChain chain;
                        pir_isel_trace_const_ptr_chain(c->fn, NULL, c->val_def_inst, pv,
                                                       -32768, 32767, NULL, NULL, NULL, &chain);
                        if (chain.steps > 0u) {
                            PirValueId bv = chain.base_val;
                            PirInstId biid = c->val_def_inst[bv];
                            if (biid != PIR_INVALID_ID &&
                                c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                                MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                                    mop_vreg_def(dst), mop_slot(c->alloca_slot[bv]), mop_imm(chain.disp));
                                ld.aux_width = aw;
                                emit(c, ld);
                                return;
                            }
                            const PirOperand *bop = &c->fn->insts.data[chain.chain_iids[chain.steps - 1u]].operands[0];
                            MVReg base = mat_op(c, bop, loc);
                            MInst ld = minst_make_3(MI_AVR_LD, w, loc,
                                mop_vreg_def(dst), mop_vreg_use(base), mop_imm(chain.disp));
                            ld.aux_width = aw;
                            emit(c, ld);
                            return;
                        }
                    }
                }
            }
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make_3(MI_AVR_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.aux_width = aw;
            emit(c, ld);
            return;
        }

        case PIR_OP_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            uint8_t w = msp_val_width(inst->ty);
            uint8_t aw = (w == 2u && inst->align == 1u) ? 1u : w;
            if (inst->operands[1].kind == PIR_OPER_VAL) {
                PirValueId pv = inst->operands[1].u.val;
                PirInstId piid = c->val_def_inst[pv];
                if (piid != PIR_INVALID_ID) {
                    const PirInst *pi = &c->fn->insts.data[piid];
                    if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                        c->alloca_slot[pv] != UINT32_MAX) {
                        MInst st = minst_make_3(MI_STORE_SLOT, w, loc,
                            mop_vreg_use(val), mop_slot(c->alloca_slot[pv]), mop_imm(0));
                        st.aux_width = aw;
                        emit(c, st);
                        return;
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_IMM_INT) {
                        PirIselConstPtrChain chain;
                        pir_isel_trace_const_ptr_chain(c->fn, NULL, c->val_def_inst, pv,
                                                       -32768, 32767, NULL, NULL, NULL, &chain);
                        if (chain.steps > 0u) {
                            PirValueId bv = chain.base_val;
                            PirInstId biid = c->val_def_inst[bv];
                            if (biid != PIR_INVALID_ID &&
                                c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                                MInst st = minst_make_3(MI_STORE_SLOT, w, loc,
                                    mop_vreg_use(val), mop_slot(c->alloca_slot[bv]), mop_imm(chain.disp));
                                st.aux_width = aw;
                                emit(c, st);
                                return;
                            }
                            const PirOperand *bop = &c->fn->insts.data[chain.chain_iids[chain.steps - 1u]].operands[0];
                            MVReg base = mat_op(c, bop, loc);
                            MInst st = minst_make_3(MI_AVR_ST, w, loc,
                                mop_vreg_use(val), mop_vreg_use(base), mop_imm(chain.disp));
                            st.aux_width = aw;
                            emit(c, st);
                            return;
                        }
                    }
                }
            }
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            MInst st = minst_make_3(MI_AVR_ST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0));
            st.aux_width = aw;
            emit(c, st);
            return;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = msp_val_width(inst->ty);
            emit(c, minst_make_2(MI_AVR_ATOMIC_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr)));
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = msp_val_width(inst->ty);
            emit(c, minst_make_2(MI_AVR_ATOMIC_ST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr)));
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            uint8_t w = msp_val_width(inst->ty);
            MInst rmw = minst_make_3(MI_AVR_ATOMIC_RMW, w, loc,
                mop_vreg_def_ec(dst), mop_vreg_use(ptr), mop_vreg_use(val));
            rmw.aux_id   = (uint32_t)inst->rmw_op;
            emit(c, rmw);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg d_old = c->val_vreg[inst->results[0]];
            MVReg d_ok  = c->val_vreg[inst->results[1]];
            MVReg ptr   = mat_op(c, &inst->operands[0], loc);
            MVReg exp   = mat_ext16(c, &inst->operands[1], msp_val_width(inst->ty), false, loc);
            MVReg des   = mat_op(c, &inst->operands[2], loc);
            uint8_t w   = msp_val_width(inst->ty);

            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = MSP_R12;
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = MSP_R13;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = MSP_R14;
            MVReg p_exp = new_gp(c); c->mf->vregs.data[p_exp].fixed_preg = MSP_R15;
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = MSP_R5;
            MPCopyEntry ents[3];
            memset(ents, 0, sizeof(ents));
            ents[0].dst = p_ptr; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
            ents[1].dst = p_exp; ents[1].src = exp; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
            ents[2].dst = p_des; ents[2].src = des; ents[2].rclass = MREG_CLASS_GP; ents[2].byte_size = 2u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 3u);
            MInst pc = minst_make(MI_PCOPY, 2u, loc); pc.aux_id = pid; emit(c, pc);

            MInst cas = minst_make(MI_AVR_ATOMIC_CAS, w, loc);
            cas.op_count = 5u;
            cas.ops[0]   = mop_vreg_def_ec(p_old);
            cas.ops[1]   = mop_vreg_def_ec(p_ok);
            cas.ops[2]   = mop_vreg_use(p_ptr);
            cas.ops[3]   = mop_vreg_use(p_exp);
            cas.ops[4]   = mop_vreg_use(p_des);
            emit(c, cas);
            emit_copy(c, d_old, p_old, loc);
            emit_copy(c, d_ok,  p_ok,  loc);
            return;
        }

        case PIR_OP_FENCE:
            return;

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            MVReg dst   = c->val_vreg[inst->results[0]];
            uint8_t w   = msp_val_width(inst->ty);
            bool trap_s = ((inst->flags & PIR_FLAG_TRAP_S) != 0u);
            bool trap_u = ((inst->flags & PIR_FLAG_TRAP_U) != 0u);
            bool is_sub = (inst->op == PIR_OP_SUB);

            if (!trap_s && !trap_u) {
                if (inst->operands[0].kind == PIR_OPER_IMM_INT &&
                    inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    uint16_t a = pir_isel_eval_imm_u16(&inst->operands[0]);
                    uint16_t b = pir_isel_eval_imm_u16(&inst->operands[1]);
                    emit_li(c, dst, is_sub ? (uint16_t)(a - b) : (uint16_t)(a + b), loc);
                    return;
                }
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    MVReg lhs = mat_op(c, &inst->operands[0], loc);
                    uint16_t raw = pir_isel_eval_imm_u16(&inst->operands[1]);
                    int16_t imm = is_sub ? (int16_t)(0u - raw) : (int16_t)raw;
                    if (imm == 0) emit_copy(c, dst, lhs, loc);
                    else emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                              mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm)));
                    return;
                }
                if (!is_sub && inst->operands[0].kind == PIR_OPER_IMM_INT) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    int16_t imm = (int16_t)pir_isel_eval_imm_u16(&inst->operands[0]);
                    if (imm == 0) emit_copy(c, dst, rhs, loc);
                    else emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                              mop_vreg_def(dst), mop_vreg_use(rhs), mop_imm((int64_t)imm)));
                    return;
                }
            }

            if (trap_u && !trap_s) {
                const PirOperand *reg_op = NULL;
                const PirOperand *imm_op = NULL;
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    reg_op = &inst->operands[0]; imm_op = &inst->operands[1];
                } else if (!is_sub && inst->operands[0].kind == PIR_OPER_IMM_INT) {
                    reg_op = &inst->operands[1]; imm_op = &inst->operands[0];
                }
                if (reg_op && imm_op) {
                    MVReg lhs = mat_ext16(c, reg_op, w, false, loc);
                    uint16_t r_u = msp_ext_imm16(imm_op, w, false);
                    int16_t imm = is_sub ? (int16_t)(0u - r_u) : (int16_t)r_u;
                    if (imm == 0) emit_copy(c, dst, lhs, loc);
                    else emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                              mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm)));
                    if (w == 1u) {
                        MVReg chk = new_gp(c);
                        emit_zext8(c, chk, dst, loc);
                        emit_trap_if_cmp(c, chk, dst, MCOND_NE, loc);
                    } else if (!is_sub) {
                        emit_trap_if_cmp(c, dst, lhs, MCOND_CC, loc);
                    } else {
                        emit_trap_if_cmp_imm(c, lhs, r_u, MCOND_CC, loc);
                    }
                    return;
                }
            }

            MVReg lhs   = (trap_s || trap_u) ? mat_ext16(c, &inst->operands[0], w, trap_s, loc)
                                             : mat_op(c, &inst->operands[0], loc);
            MVReg rhs   = (trap_s || trap_u) ? mat_ext16(c, &inst->operands[1], w, trap_s, loc)
                                             : mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(is_sub ? MI_AVR_SUB : MI_AVR_ADD, 2u, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));

            if (trap_u) {
                if (w == 1u) {
                    MVReg chk = new_gp(c);
                    emit_zext8(c, chk, dst, loc);
                    emit_trap_if_cmp(c, chk, dst, MCOND_NE, loc);
                } else if (!is_sub) {
                    emit_trap_if_cmp(c, dst, lhs, MCOND_CC, loc);
                } else {
                    emit_trap_if_cmp(c, lhs, rhs, MCOND_CC, loc);
                }
            } else if (trap_s) {
                if (w == 1u) {
                    MVReg chk = new_gp(c);
                    emit_sext8(c, chk, dst, loc);
                    emit_trap_if_cmp(c, chk, dst, MCOND_NE, loc);
                } else {
                    /* Signed 16-bit overflow:
                     * add: ((dst ^ lhs) & (dst ^ rhs)) < 0
                     * sub: ((lhs ^ rhs) & (dst ^ lhs)) < 0 */
                    MVReg t1 = new_gp(c), t2 = new_gp(c), ov = new_gp(c);
                    emit(c, minst_make_3(MI_AVR_XOR, 2u, loc,
                        mop_vreg_def(t1), mop_vreg_use(dst), mop_vreg_use(lhs)));
                    emit(c, minst_make_3(MI_AVR_XOR, 2u, loc,
                        mop_vreg_def(t2), mop_vreg_use(is_sub ? lhs : dst), mop_vreg_use(rhs)));
                    emit(c, minst_make_3(MI_AVR_AND, 2u, loc,
                        mop_vreg_def(ov), mop_vreg_use(t1), mop_vreg_use(t2)));
                    emit_trap_if_cmp_imm(c, ov, 0u, MCOND_LT, loc);
                }
            }
            return;
        }

        case PIR_OP_MUL: {
            MVReg dst   = c->val_vreg[inst->results[0]];
            uint8_t w   = msp_val_width(inst->ty);
            bool trap_s = ((inst->flags & PIR_FLAG_TRAP_S) != 0u);
            bool trap_u = ((inst->flags & PIR_FLAG_TRAP_U) != 0u);
            if (!trap_s && !trap_u) {
                msp_emit_mul16(c, dst, &inst->operands[0], &inst->operands[1], loc);
                return;
            }
            MVReg lhs   = mat_ext16(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs   = mat_ext16(c, &inst->operands[1], w, trap_s, loc);
            if (w == 2u) {
                /* 16x16->32 widening multiply via MI_AVR_MUL_WIDE to check overflow.
                 * Emitter pushes lhs/rhs first before touching dlo/dhi, so non-EC defs
                 * keep max GP scratch demand <= 2 (instead of 4!). */
                MVReg dhi = new_gp(c);
                MInst mw = minst_make_4(MI_AVR_MUL_WIDE, 2u, loc,
                    mop_vreg_def(dst), mop_vreg_def(dhi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                mw.is_signed = trap_s;
                emit(c, mw);
                if (trap_u) {
                    emit_trap_if_nz(c, dhi, loc);
                } else {
                    MVReg sgn = new_gp(c);
                    emit(c, minst_make_3(MI_AVR_SARI, 2u, loc,
                        mop_vreg_def(sgn), mop_vreg_use(dst), mop_imm(15)));
                    emit_trap_if_cmp(c, dhi, sgn, MCOND_NE, loc);
                }
                return;
            }
            emit(c, minst_make_3(MI_AVR_MUL, 2u, loc,
                mop_vreg_def_ec(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            {
                MVReg chk = new_gp(c);
                if (trap_s) emit_sext8(c, chk, dst, loc);
                else        emit_zext8(c, chk, dst, loc);
                emit_trap_if_cmp(c, chk, dst, MCOND_NE, loc);
            }
            return;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_IMM_INT &&
                inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint16_t a = pir_isel_eval_imm_u16(&inst->operands[0]);
                uint16_t b = pir_isel_eval_imm_u16(&inst->operands[1]);
                uint16_t r = (inst->op == PIR_OP_AND) ? (uint16_t)(a & b)
                           : (inst->op == PIR_OP_OR)  ? (uint16_t)(a | b) : (uint16_t)(a ^ b);
                emit_li(c, dst, r, loc);
                return;
            }
            if (inst->operands[1].kind == PIR_OPER_IMM_INT ||
                inst->operands[0].kind == PIR_OPER_IMM_INT) {
                bool rhs_imm = (inst->operands[1].kind == PIR_OPER_IMM_INT);
                MVReg reg_v = mat_op(c, rhs_imm ? &inst->operands[0] : &inst->operands[1], loc);
                uint16_t imm = pir_isel_eval_imm_u16(rhs_imm ? &inst->operands[1] : &inst->operands[0]);
                MOpcode op = (inst->op == PIR_OP_AND) ? MI_AVR_ANDI
                           : (inst->op == PIR_OP_OR)  ? MI_AVR_ORI : MI_AVR_XORI;
                emit(c, minst_make_3(op, 2u, loc,
                    mop_vreg_def(dst), mop_vreg_use(reg_v), mop_imm((int64_t)imm)));
            } else {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MOpcode op = (inst->op == PIR_OP_AND) ? MI_AVR_AND
                           : (inst->op == PIR_OP_OR)  ? MI_AVR_OR : MI_AVR_XOR;
                emit(c, minst_make_3(op, 2u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            }
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg dst   = c->val_vreg[inst->results[0]];
            uint8_t w   = msp_val_width(inst->ty);
            uint16_t bw = (uint16_t)w * 8u;
            bool is_sar = (inst->op == PIR_OP_SAR);
            bool trap_s = ((inst->flags & PIR_FLAG_TRAP) != 0u);
            MVReg lhs   = (inst->op == PIR_OP_SHL) ? mat_op(c, &inst->operands[0], loc)
                                                   : mat_ext16(c, &inst->operands[0], w, is_sar, loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint16_t raw = msp_ext_imm16(&inst->operands[1], w, false);
                if (trap_s && raw >= bw) {
                    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));
                    return;
                }
                uint16_t s = (uint16_t)(raw & (bw - 1u));
                if (s == 0u) {
                    emit_copy(c, dst, lhs, loc);
                } else {
                    MOpcode op = (inst->op == PIR_OP_SHL) ? MI_AVR_SHLI
                               : (inst->op == PIR_OP_SHR) ? MI_AVR_SHRI : MI_AVR_SARI;
                    /* For i8 SAR by 7, lhs is already sign-extended to 16 bits, so >>s 7 == >>s 15
                     * (3-cycle sign broadcast). For i8 SHR, mark aux_id=1 (high byte known 0). */
                    uint16_t eff_s = (op == MI_AVR_SARI && w == 1u && s == 7u) ? 15u : s;
                    MInst mi = minst_make_3(op, 2u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)eff_s));
                    if (op == MI_AVR_SHRI && w == 1u) {
                        mi.aux_id = 1u;
                    }
                    emit(c, mi);
                }
            } else {
                MVReg amt = mat_ext16(c, &inst->operands[1], w, false, loc);
                if (trap_s) {
                    emit_trap_if_cmp_imm(c, amt, bw, MCOND_CS, loc);
                }
                MVReg sm = new_gp(c);
                emit(c, minst_make_3(MI_AVR_ANDI, 2u, loc,
                    mop_vreg_def(sm), mop_vreg_use(amt), mop_imm((int64_t)(bw - 1u))));
                MOpcode op = (inst->op == PIR_OP_SHL) ? MI_AVR_SHL
                           : (inst->op == PIR_OP_SHR) ? MI_AVR_SHR : MI_AVR_SAR;
                emit(c, minst_make_3(op, 2u, loc, mop_vreg_def_ec(dst), mop_vreg_use(lhs), mop_vreg_use(sm)));
            }
            return;
        }

        case PIR_OP_ZEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = msp_val_width(inst->operands[0].type);
            if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                emit_li(c, dst, msp_ext_imm16(&inst->operands[0], sw, false), loc);
                return;
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (sw == 1u && !msp_is_already_zext8(c, &inst->operands[0])) {
                emit_zext8(c, dst, src, loc);
            } else {
                emit_copy(c, dst, src, loc);
            }
            return;
        }

        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = msp_val_width(inst->operands[0].type);
            if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                emit_li(c, dst, msp_ext_imm16(&inst->operands[0], sw, true), loc);
                return;
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (sw == 1u) emit_sext8(c, dst, src, loc);
            else          emit_copy(c, dst, src, loc);
            return;
        }

        case PIR_OP_TRUNC:
        case PIR_OP_BITCAST:
        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                emit_li(c, dst, pir_isel_eval_imm_u16(&inst->operands[0]), loc);
            } else if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name,
                              inst->operands[0].u.sym.offset, loc);
            } else {
                MVReg src = mat_op(c, &inst->operands[0], loc);
                emit_copy(c, dst, src, loc);
            }
            return;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = msp_val_width(inst->operands[0].type);
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            MCond cc = pir_isel_icmp_to_mcond(inst->op);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                MVReg lhs = mat_ext16(c, &inst->operands[0], w, is_s, loc);
                uint16_t imm = msp_ext_imm16(&inst->operands[1], w, is_s);
                emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm), mop_cond(cc)));
            } else if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                MVReg lhs = mat_ext16(c, &inst->operands[1], w, is_s, loc);
                uint16_t imm = msp_ext_imm16(&inst->operands[0], w, is_s);
                emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm),
                    mop_cond(msp_swap_cond(cc))));
            } else {
                MVReg lhs = mat_ext16(c, &inst->operands[0], w, is_s, loc);
                MVReg rhs = mat_ext16(c, &inst->operands[1], w, is_s, loc);
                emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc)));
            }
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg cond = mat_ext16(c, &inst->operands[0], 1u, false, loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            /* Non-EC dst: emitter tests cond before writing dst, and only writes dst on one path,
             * keeping max GP scratch demand <= 3 (fixes >3 GP scratch registers on spill!). */
            emit(c, minst_make_4(MI_AVR_SELECT, 2u, loc,
                mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv)));
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 2u, loc, mop_vreg_use(ap)));
            return;
        }

        case PIR_OP_VA_END:
            return;

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            emit_call_inst(c, inst);
            return;

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t tb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(tb)));
            mfunc_add_edge(c->mf, c->cur_mblk, tb);
            return;
        }

        case PIR_OP_BR: {
            uint32_t t_mb = c->blk_map[inst->targets[0].target];
            uint32_t f_mb = c->blk_map[inst->targets[1].target];
            bool t_args = (inst->targets[0].arg_count > 0u);
            bool f_args = (inst->targets[1].arg_count > 0u);
            uint32_t t_tr = t_args ? mfunc_new_block(c->mf, NULL) : t_mb;
            uint32_t f_tr = f_args ? mfunc_new_block(c->mf, NULL) : f_mb;

            if (c->is_fusion_root[iid]) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                if (c->inst_synth && c->inst_synth[ciid].kind == MSP_SYNTH_CMP) {
                    const MspSynthInfo *csi = &c->inst_synth[ciid];
                    if (csi->op1.kind == PIR_OPER_IMM_INT) {
                        MVReg lhs = mat_op(c, &csi->op0, loc);
                        uint16_t imm = pir_isel_eval_imm_u16(&csi->op1);
                        emit(c, minst_make_4(MI_AVR_BR_CMP, 2u, loc,
                            mop_vreg_use(lhs), mop_imm((int64_t)imm), mop_cond(csi->cc), mop_block(t_tr)));
                    } else if (csi->op0.kind == PIR_OPER_IMM_INT) {
                        MVReg lhs = mat_op(c, &csi->op1, loc);
                        uint16_t imm = pir_isel_eval_imm_u16(&csi->op0);
                        emit(c, minst_make_4(MI_AVR_BR_CMP, 2u, loc,
                            mop_vreg_use(lhs), mop_imm((int64_t)imm),
                            mop_cond(msp_swap_cond(csi->cc)), mop_block(t_tr)));
                    } else {
                        MVReg lhs = mat_op(c, &csi->op0, loc);
                        MVReg rhs = mat_op(c, &csi->op1, loc);
                        emit(c, minst_make_4(MI_AVR_BR_CMP, 2u, loc,
                            mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(csi->cc), mop_block(t_tr)));
                    }
                } else {
                    const PirInst *cmp = &c->fn->insts.data[ciid];
                    uint8_t cw = msp_val_width(cmp->operands[0].type);
                    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                    MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                    if (cmp->operands[1].kind == PIR_OPER_IMM_INT) {
                        MVReg lhs = mat_ext16(c, &cmp->operands[0], cw, is_s, loc);
                        uint16_t imm = msp_ext_imm16(&cmp->operands[1], cw, is_s);
                        emit(c, minst_make_4(MI_AVR_BR_CMP, 2u, loc,
                            mop_vreg_use(lhs), mop_imm((int64_t)imm), mop_cond(cc), mop_block(t_tr)));
                    } else if (cmp->operands[0].kind == PIR_OPER_IMM_INT) {
                        MVReg lhs = mat_ext16(c, &cmp->operands[1], cw, is_s, loc);
                        uint16_t imm = msp_ext_imm16(&cmp->operands[0], cw, is_s);
                        emit(c, minst_make_4(MI_AVR_BR_CMP, 2u, loc,
                            mop_vreg_use(lhs), mop_imm((int64_t)imm),
                            mop_cond(msp_swap_cond(cc)), mop_block(t_tr)));
                    } else {
                        MVReg lhs = mat_ext16(c, &cmp->operands[0], cw, is_s, loc);
                        MVReg rhs = mat_ext16(c, &cmp->operands[1], cw, is_s, loc);
                        emit(c, minst_make_4(MI_AVR_BR_CMP, 2u, loc,
                            mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(t_tr)));
                    }
                }
            } else {
                MVReg cond = mat_ext16(c, &inst->operands[0], 1u, false, loc);
                emit(c, minst_make_2(MI_AVR_BR_NZ, 2u, loc, mop_vreg_use(cond), mop_block(t_tr)));
            }
            emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(f_tr)));
            mfunc_add_edge(c->mf, c->cur_mblk, t_tr);
            mfunc_add_edge(c->mf, c->cur_mblk, f_tr);

            if (t_args) {
                c->cur_mblk = t_tr;
                emit_branch_pcopy(c, &inst->targets[0], loc);
                emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(t_mb)));
                mfunc_add_edge(c->mf, t_tr, t_mb);
            }
            if (f_args) {
                c->cur_mblk = f_tr;
                emit_branch_pcopy(c, &inst->targets[1], loc);
                emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(f_mb)));
                mfunc_add_edge(c->mf, f_tr, f_mb);
            }
            return;
        }

        case PIR_OP_SWITCH: {
            uint8_t w = msp_val_width(inst->ty);
            uint32_t def_mb = pir_isel_resolve_edge_target(
                c->mf, c->fn, c->blk_map, &c->cur_mblk, c->val_vreg, &inst->targets[0],
                MI_AVR_JMP, loc, mat_op_cb, c);
            uint32_t ncases = inst->switch_case_count;
            uint32_t *case_mbs = ncases ? (uint32_t *)calloc(ncases, sizeof(uint32_t)) : NULL;
            if (ncases && !case_mbs) abort();
            for (uint32_t k = 0u; k < ncases; ++k) {
                case_mbs[k] = pir_isel_resolve_edge_target(
                    c->mf, c->fn, c->blk_map, &c->cur_mblk, c->val_vreg,
                    &inst->switch_cases[k].target, MI_AVR_JMP, loc, mat_op_cb, c);
            }

            PirSwitchPlan plan = pir_target_plan_switch(c->target, inst);
            if (plan.use_jtable) {
                MVReg val = mat_ext16(c, &inst->operands[0], w, plan.use_signed, loc);
                uint32_t jtid = pir_isel_build_jtable(c->mf, inst, &plan, def_mb, case_mbs);
                MVReg idx_v = val;
                if (plan.min_val != 0) {
                    idx_v = new_gp(c);
                    emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                        mop_vreg_def(idx_v), mop_vreg_use(val), mop_imm(-plan.min_val)));
                }
                emit(c, minst_make_2(MI_AVR_SWITCH_TBL, 2u, loc, mop_vreg_use(idx_v), mop_jtable(jtid)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                for (uint32_t k = 0u; k < ncases; ++k) {
                    mfunc_add_edge(c->mf, c->cur_mblk, case_mbs[k]);
                }
                free(case_mbs);
                return;
            }

            MVReg val = mat_ext16(c, &inst->operands[0], w, false, loc);
            uint32_t orig_mb = c->cur_mblk;
            for (uint32_t k = 0u; k < ncases; ++k) {
                uint16_t cv = (uint16_t)pir_isel_switch_case_u64(&inst->switch_cases[k], inst->ty);
                emit(c, minst_make_4(MI_AVR_BR_CMP, 2u, loc,
                    mop_vreg_use(val), mop_imm((int64_t)cv), mop_cond(MCOND_EQ), mop_block(case_mbs[k])));
                mfunc_add_edge(c->mf, orig_mb, case_mbs[k]);
            }
            free(case_mbs);
            emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(def_mb)));
            mfunc_add_edge(c->mf, orig_mb, def_mb);
            return;
        }

        case PIR_OP_RET: {
            uint32_t rc = inst->operand_count;
            if (rc > 4u) rc = 4u;
            MInst ret_ins = minst_make(MI_AVR_RET, 2u, loc);
            if (rc >= 1u) {
                MVReg rvs[4];
                for (uint32_t k = 0u; k < rc; ++k) {
                    if (inst->operands[k].kind == PIR_OPER_VAL) {
                        MVReg rvid = c->val_vreg[inst->operands[k].u.val];
                        if (c->mf->vregs.data[rvid].hint_preg == MREG_NONE) {
                            c->mf->vregs.data[rvid].hint_preg = MSP_ARG_REGS[k];
                        }
                    }
                    rvs[k] = mat_op(c, &inst->operands[k], loc);
                    if (c->mf->vregs.data[rvs[k]].hint_preg == MREG_NONE) {
                        c->mf->vregs.data[rvs[k]].hint_preg = MSP_ARG_REGS[k];
                    }
                }
                for (uint32_t k = 0u; k < rc; ++k) {
                    MPReg rpreg = MSP_ARG_REGS[k];
                    emit(c, minst_make_2(MI_COPY, 2u, loc, mop_preg_def(rpreg), mop_vreg_use(rvs[k])));
                    ret_ins.ops[ret_ins.op_count++] = mop_preg_use(rpreg);
                }
            }
            emit(c, ret_ins);
            return;
        }

        case PIR_OP_TRAP:
            emit(c, minst_make(MI_AVR_TRAP, 2u, loc));
            return;

        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

        case PIR_OP_UNREACHABLE:
            emit(c, minst_make(MI_AVR_TRAP, 2u, loc));
            return;

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U:
            isel_div_rem(c, inst, loc);
            return;

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U: case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_MUL_WIDE_U: case PIR_OP_MUL_WIDE_S:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: case PIR_OP_FNEG:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE: case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE: case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
        case PIR_OP_FPEXT: case PIR_OP_FPTRUNC:
        case PIR_OP_SITOFP: case PIR_OP_UITOFP: case PIR_OP_FPTOSI: case PIR_OP_FPTOUI:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF: case PIR_OP_VA_COPY:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FABS: case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FSQRT: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "MSP430 isel: unlowered opcode %u in @%s",
                           (unsigned)inst->op, c->fn->name);
            c->ok = false;
            return;
    }
}

static void msp430_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    (void)ty;
    *out_rc    = MREG_CLASS_GP;
    *out_bytes = 2u;
}

bool pir_msp430_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                          const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);
    out_mf->is_variadic = fn->is_variadic;

    MspISelCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod    = mod;
    ctx.fn     = fn;
    ctx.target = target;
    ctx.mf     = out_mf;
    ctx.diag   = diag;
    ctx.ok     = true;

    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;
    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, msp430_vreg_spec, false, PIR_ISEL_ALLOCA_NONE, 2u, &maps);
    ctx.val_vreg    = maps.val_vreg;
    ctx.blk_map     = maps.blk_map;
    ctx.alloca_slot = nv ? (uint32_t *)malloc(nv * sizeof(uint32_t)) : NULL;
    if (nv && !ctx.alloca_slot) abort();
    for (uint32_t v = 0u; v < nv; ++v) ctx.alloca_slot[v] = UINT32_MAX;

    msp_analyze_fusion(&ctx);

    /* Emit incoming parameter loads at entry block 0.
     * Copy incoming ABI register args (r12..r15) FIRST before
     * zero-initializing uninitialized promoted scalar slots. */
    ctx.cur_mblk = ctx.blk_map[0];
    uint32_t np = fn->param_count;
    uint64_t *byval_sz  = np ? (uint64_t *)calloc(np, sizeof(uint64_t)) : NULL;
    uint8_t  *grp_words = np ? (uint8_t *)calloc(np, sizeof(uint8_t)) : NULL;
    MPReg    *p_regs    = np ? (MPReg *)calloc(np, sizeof(MPReg)) : NULL;
    int64_t  *p_offs    = np ? (int64_t *)calloc(np, sizeof(int64_t)) : NULL;
    if (np && (!byval_sz || !grp_words || !p_regs || !p_offs)) abort();

    for (uint32_t i = 0u; i < np; ++i) {
        byval_sz[i] = fn->params[i].abi_byval_size;
        if (fn->params[i].abi_group_words >= 2u) {
            grp_words[i] = fn->params[i].abi_group_words;
        }
    }
    uint64_t fixed_stk = msp_plan_args(np, fn->is_variadic, byval_sz, grp_words, p_regs, p_offs);
    out_mf->va_fixed_stack_bytes = (uint32_t)fixed_stk;

    for (uint32_t i = 0u; i < np; ++i) {
        if (p_regs[i] == MREG_NONE) continue;
        MVReg dst = ctx.val_vreg[fn->params[i].val_id];
        out_mf->vregs.data[dst].hint_preg = p_regs[i];
        emit(&ctx, minst_make_2(MI_COPY, 2u, 0u, mop_vreg_def(dst), mop_preg_use(p_regs[i])));
    }
    for (uint32_t i = 0u; i < np; ++i) {
        if (p_regs[i] != MREG_NONE) continue;
        MVReg dst = ctx.val_vreg[fn->params[i].val_id];
        if (byval_sz[i] > 0u) {
            emit(&ctx, minst_make_2(MI_INARG_ADDR, 2u, 0u, mop_vreg_def(dst), mop_imm(p_offs[i])));
        } else {
            emit(&ctx, minst_make_2(MI_LOAD_INARG, 2u, 0u, mop_vreg_def(dst), mop_imm(p_offs[i])));
        }
    }
    free(byval_sz);
    free(grp_words);
    free(p_regs);
    free(p_offs);

    /* Zero-init any promoted scalar slot not guaranteed to be written in block 0 before read. */
    for (uint32_t p = 0u; p < ctx.promo_count; ++p) {
        if (!ctx.promo_slots[p].init_in_entry) {
            emit_li(&ctx, ctx.promo_slots[p].vreg, 0u, 0u);
        }
    }

    for (uint32_t b = 0u; b < nb && ctx.ok; ++b) {
        ctx.cur_mblk = ctx.blk_map[b];
        const PirBlock *pb = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < pb->insts.len && ctx.ok; ++j) {
            PirInstId iid = pb->insts.data[j];
            if (ctx.inst_fused[iid]) continue;
            isel_inst(&ctx, iid, &fn->insts.data[iid]);
        }
    }

    free(ctx.val_def_inst);
    free(ctx.val_def_blk);
    free(ctx.val_uses);
    free(ctx.inst_fused);
    free(ctx.is_fusion_root);
    free(ctx.ro_pinned_val);
    free(ctx.inst_synth);
    free(ctx.promo_slots);
    free(ctx.alloca_slot);
    pir_isel_free_func_maps(&maps);
    return ctx.ok;
}
