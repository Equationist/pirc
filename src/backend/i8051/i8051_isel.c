/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Intel 8051 / MCS-51 (i8051-unknown-elf) Instruction Selection (LIR -> MIR).
 *
 * All LIR values after soft-float + i64 + i32 legalization are i8, i16, or ptr (16-bit).
 * Reuses MI_AVR_* 16-bit MIR opcodes with 8051 IRAM register pairs I8051_GP(0..15),
 * preserving width=1 on native 8-bit ALU/shift/compare/load/store/mul operations.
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
    I8051_SYNTH_NONE = 0,
    I8051_SYNTH_CMP,
    I8051_SYNTH_PROMO_LOAD,
    I8051_SYNTH_PROMO_STORE,
    I8051_SYNTH_UDIVMOD_LEAD,
    I8051_SYNTH_SEL_ALUI
} I8051SynthKind;

typedef struct {
    I8051SynthKind kind;
    PirOperand     op0;
    PirOperand     op1;
    MCond          cc;
    uint8_t        width;
    bool           is_signed;
    uint32_t       promo_id;
} I8051SynthInfo;

typedef struct {
    MVReg    vreg;
    uint8_t  width;
    bool     init_in_entry;
    MPReg    hint_preg;
} I8051PromoSlot;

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

    MVReg     multi_ret_vreg;
    bool      multi_ret_promoted;
    MVReg     multi_ret_pregs[4];

    PirInstId      *val_def_inst;
    uint32_t       *val_def_blk;
    uint32_t       *val_uses;
    uint8_t        *inst_fused;
    uint8_t        *is_fusion_root;
    I8051SynthInfo *inst_synth;
    I8051PromoSlot *promo_slots;
    uint32_t        promo_count;
} I8051ISelCtx;

static const MPReg I8051_ARG_REGS[4] = { I8051_R0, I8051_R1, I8051_R2, I8051_R3 };

static uint8_t i8051_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_I8) return 1u;
    return 2u;
}

static void emit(I8051ISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(I8051ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 2u);
}

static void emit_li(I8051ISelCtx *c, MVReg dst, uint16_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_AVR_LI, 2u, loc, mop_vreg_def(dst), mop_imm((int64_t)val)));
}

static void emit_copy(I8051ISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_zext8(I8051ISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_AVR_ZEXT8, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_sext8(I8051ISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_AVR_SEXT8, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_sym_addr(I8051ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    PirSymMeta sm = pir_isel_lookup_sym(c->mod, name);
    if (sm.is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit(c, minst_make_2(MI_AVR_SYM_ADDR, 2u, loc,
            mop_vreg_def(t), mop_sym(name, 0, true, sm.is_tls, false)));
        emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
            mop_vreg_def(dst), mop_vreg_use(t), mop_imm((int64_t)(int16_t)offset)));
    } else {
        emit(c, minst_make_2(MI_AVR_SYM_ADDR, 2u, loc,
            mop_vreg_def(dst), mop_sym(name, offset, sm.is_func, sm.is_tls, false)));
    }
}

static uint16_t i8051_ext_imm16(const PirOperand *op, uint8_t w, bool is_signed) {
    uint16_t raw = pir_isel_eval_imm_u16(op);
    if (w == 1u) {
        return is_signed ? (uint16_t)(int16_t)(int8_t)(raw & 0xFFu) : (raw & 0xFFu);
    }
    return raw;
}

static MCond i8051_inv_cond(MCond cc) {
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
    return cc;
}

static bool i8051_pir_op_eq(const PirOperand *a, const PirOperand *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == PIR_OPER_VAL) return a->u.val == b->u.val;
    if (a->kind == PIR_OPER_IMM_INT) {
        return (pir_isel_eval_imm_u16(a) == pir_isel_eval_imm_u16(b));
    }
    return false;
}

static MCond i8051_swap_cond(MCond cc) {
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

/* Return true if the 16-bit register pair holding `op` is guaranteed to have high byte == 0. */
static bool i8051_is_already_zext8(const I8051ISelCtx *c, const PirOperand *op) {
    if (op->kind == PIR_OPER_IMM_INT) {
        return pir_isel_eval_imm_u16(op) <= 0xFFu;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirValueId vid = op->u.val;
    PirInstId diid = c->val_def_inst[vid];
    if (diid == PIR_INVALID_ID) return false;
    if (c->inst_synth && c->inst_synth[diid].kind != I8051_SYNTH_NONE) {
        I8051SynthKind sk = c->inst_synth[diid].kind;
        if (sk == I8051_SYNTH_CMP) return true;
        if (sk == I8051_SYNTH_PROMO_LOAD) return c->inst_synth[diid].width == 1u;
        return false;
    }
    const PirInst *d = &c->fn->insts.data[diid];
    switch ((unsigned)d->op) {
        case PIR_OP_LOAD:
        case PIR_OP_ATOMIC_LOAD:
        case PIR_OP_ATOMIC_RMW:
            return i8051_val_width(d->ty) == 1u;
        case PIR_OP_ATOMIC_CMPXCHG:
            return (vid == d->results[1]) || (i8051_val_width(d->ty) == 1u);
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
        case PIR_OP_ZEXT:
            return true;
        case PIR_OP_AND:
            if (i8051_val_width(d->ty) == 2u) {
                if (d->operands[1].kind == PIR_OPER_IMM_INT &&
                    pir_isel_eval_imm_u16(&d->operands[1]) <= 0xFFu) return true;
                if (d->operands[0].kind == PIR_OPER_IMM_INT &&
                    pir_isel_eval_imm_u16(&d->operands[0]) <= 0xFFu) return true;
            }
            return false;
        case PIR_OP_CONST:
            return d->operands[0].kind == PIR_OPER_IMM_INT &&
                   pir_isel_eval_imm_u16(&d->operands[0]) <= 0xFFu;
        case PIR_OP_SHR:
            return i8051_val_width(d->ty) == 2u &&
                   d->operands[1].kind == PIR_OPER_IMM_INT &&
                   (pir_isel_eval_imm_u16(&d->operands[1]) & 15u) >= 8u;
        default:
            return false;
    }
}

static MVReg mat_op(I8051ISelCtx *c, const PirOperand *op, uint32_t loc) {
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

static MVReg mat_ext16(I8051ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (w == 1u && op->kind == PIR_OPER_IMM_INT) {
        MVReg r = new_gp(c);
        emit_li(c, r, i8051_ext_imm16(op, 1u, is_signed), loc);
        return r;
    }
    if (w == 1u && !is_signed && i8051_is_already_zext8(c, op)) {
        return mat_op(c, op, loc);
    }
    MVReg v = mat_op(c, op, loc);
    if (w >= 2u) return v;
    MVReg e = new_gp(c);
    if (is_signed) emit_sext8(c, e, v, loc);
    else           emit_zext8(c, e, v, loc);
    return e;
}

static void emit_trap_if_cmp(I8051ISelCtx *c, MVReg lhs, MVReg rhs, MCond cc, uint32_t loc) {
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

static void emit_trap_if_cmp_imm(I8051ISelCtx *c, MVReg lhs, uint16_t imm, MCond cc, uint32_t loc) {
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

static void emit_trap_if_nz(I8051ISelCtx *c, MVReg cond, uint8_t width, uint32_t loc) {
    uint32_t b_trap = mfunc_new_block(c->mf, NULL);
    uint32_t b_ok   = mfunc_new_block(c->mf, NULL);
    emit(c, minst_make_2(MI_AVR_BR_NZ, width, loc, mop_vreg_use(cond), mop_block(b_trap)));
    emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(b_ok)));
    mfunc_add_edge(c->mf, c->cur_mblk, b_trap);
    mfunc_add_edge(c->mf, c->cur_mblk, b_ok);
    c->cur_mblk = b_trap;
    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));
    c->cur_mblk = b_ok;
}

static bool i8051_op_is_imm16(const PirOperand *op, uint16_t val) {
    return op->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u16(op) == val;
}

static bool i8051_same_op(const PirOperand *a, const PirOperand *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == PIR_OPER_VAL) return a->u.val == b->u.val;
    if (a->kind == PIR_OPER_IMM_INT) return pir_isel_eval_imm_u16(a) == pir_isel_eval_imm_u16(b);
    return false;
}

static const PirInst *i8051_def_of(const I8051ISelCtx *c, const PirOperand *op, PirOpcode expected) {
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return NULL;
    PirInstId iid = c->val_def_inst[op->u.val];
    if (iid == PIR_INVALID_ID) return NULL;
    const PirInst *d = &c->fn->insts.data[iid];
    if (d->op != expected) return NULL;
    if ((d->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return NULL;
    return d;
}

static bool i8051_match_and_imm16(const I8051ISelCtx *c, const PirOperand *op, uint16_t imm, PirOperand *out_x) {
    const PirInst *d = i8051_def_of(c, op, PIR_OP_AND);
    if (!d || i8051_val_width(d->ty) != 2u) return false;
    if (i8051_op_is_imm16(&d->operands[1], imm)) { *out_x = d->operands[0]; return true; }
    if (i8051_op_is_imm16(&d->operands[0], imm)) { *out_x = d->operands[1]; return true; }
    return false;
}

static bool i8051_match_sar15(const I8051ISelCtx *c, const PirOperand *op, PirOperand *out_x) {
    const PirInst *d = i8051_def_of(c, op, PIR_OP_SAR);
    if (!d || i8051_val_width(d->ty) != 2u) return false;
    if (d->operands[1].kind == PIR_OPER_IMM_INT) {
        uint16_t raw = pir_isel_eval_imm_u16(&d->operands[1]);
        if ((d->flags & PIR_FLAG_TRAP) ? (raw == 15u) : ((raw & 15u) == 15u)) {
            *out_x = d->operands[0];
            return true;
        }
    }
    return false;
}

static bool i8051_match_sext32_cmp(const I8051ISelCtx *c, const PirInst *inst,
                                   MCond *out_cc, PirOperand *out_a, PirOperand *out_b) {
    if ((inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) &&
        i8051_val_width(inst->operands[0].type) == 2u) {
        for (uint32_t side = 0u; side < 2u; ++side) {
            if (!i8051_op_is_imm16(&inst->operands[1u - side], 0u)) continue;
            PirOperand x;
            if (i8051_match_and_imm16(c, &inst->operands[side], 0x8000u, &x)) {
                *out_cc = (inst->op == PIR_OP_CMP_NE) ? MCOND_LT : MCOND_GE;
                *out_a  = x;
                *out_b  = inst->operands[1u - side];
                return true;
            }
            if (i8051_match_sar15(c, &inst->operands[side], &x)) {
                *out_cc = (inst->op == PIR_OP_CMP_EQ) ? MCOND_GE : MCOND_LT;
                *out_a  = x;
                *out_b  = inst->operands[1u - side];
                return true;
            }
        }
    }
    if ((inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_GE_S) &&
        i8051_val_width(inst->operands[0].type) == 2u &&
        i8051_op_is_imm16(&inst->operands[1], 0u)) {
        PirOperand x;
        if (i8051_match_sar15(c, &inst->operands[0], &x)) {
            *out_cc = (inst->op == PIR_OP_CMP_LT_S) ? MCOND_LT : MCOND_GE;
            *out_a  = x;
            *out_b  = inst->operands[1];
            return true;
        }
    }
    if (inst->op == PIR_OP_AND && i8051_val_width(inst->ty) == 1u) {
        for (uint32_t side = 0u; side < 2u; ++side) {
            const PirInst *c_lo = i8051_def_of(c, &inst->operands[side], PIR_OP_CMP_EQ);
            const PirInst *c_hi = i8051_def_of(c, &inst->operands[1u - side], PIR_OP_CMP_EQ);
            if (!c_lo || !c_hi || i8051_val_width(c_lo->operands[0].type) != 2u ||
                i8051_val_width(c_hi->operands[0].type) != 2u) continue;
            PirOperand a_hi, b_hi;
            if (!i8051_match_sar15(c, &c_hi->operands[0], &a_hi)) continue;
            if (!i8051_match_sar15(c, &c_hi->operands[1], &b_hi)) continue;
            if ((i8051_same_op(&c_lo->operands[0], &a_hi) && i8051_same_op(&c_lo->operands[1], &b_hi)) ||
                (i8051_same_op(&c_lo->operands[0], &b_hi) && i8051_same_op(&c_lo->operands[1], &a_hi))) {
                *out_cc = MCOND_EQ;
                *out_a  = a_hi;
                *out_b  = b_hi;
                return true;
            }
        }
    }
    if (inst->op == PIR_OP_OR && i8051_val_width(inst->ty) == 1u) {
        for (uint32_t side = 0u; side < 2u; ++side) {
            const PirInst *c_gt = i8051_def_of(c, &inst->operands[side], PIR_OP_CMP_GT_S);
            const PirInst *c_eq = i8051_def_of(c, &inst->operands[1u - side], PIR_OP_CMP_EQ);
            if (!c_gt || !c_eq || i8051_val_width(c_gt->operands[0].type) != 2u ||
                i8051_val_width(c_eq->operands[0].type) != 2u) continue;
            PirOperand a1, a2;
            if (i8051_op_is_imm16(&c_gt->operands[1], 0u) && i8051_op_is_imm16(&c_eq->operands[1], 0u) &&
                i8051_match_sar15(c, &c_gt->operands[0], &a1) &&
                i8051_match_sar15(c, &c_eq->operands[0], &a2) && i8051_same_op(&a1, &a2)) {
                *out_cc = MCOND_GE;
                *out_a  = a1;
                *out_b  = c_gt->operands[1];
                return true;
            }
        }
        for (uint32_t side = 0u; side < 2u; ++side) {
            const PirInst *c_lo = i8051_def_of(c, &inst->operands[side], PIR_OP_CMP_NE);
            const PirInst *c_hi = i8051_def_of(c, &inst->operands[1u - side], PIR_OP_CMP_NE);
            if (!c_lo || !c_hi || i8051_val_width(c_lo->operands[0].type) != 2u ||
                i8051_val_width(c_hi->operands[0].type) != 2u) continue;
            PirOperand a_hi, b_hi;
            if (!i8051_match_sar15(c, &c_hi->operands[0], &a_hi)) continue;
            if (!i8051_match_sar15(c, &c_hi->operands[1], &b_hi)) continue;
            if ((i8051_same_op(&c_lo->operands[0], &a_hi) && i8051_same_op(&c_lo->operands[1], &b_hi)) ||
                (i8051_same_op(&c_lo->operands[0], &b_hi) && i8051_same_op(&c_lo->operands[1], &a_hi))) {
                *out_cc = MCOND_NE;
                *out_a  = a_hi;
                *out_b  = b_hi;
                return true;
            }
        }
        for (uint32_t side = 0u; side < 2u; ++side) {
            const PirInst *c_hi = NULL;
            bool hi_is_lt = false;
            if ((c_hi = i8051_def_of(c, &inst->operands[side], PIR_OP_CMP_LT_S)) != NULL) {
                hi_is_lt = true;
            } else if ((c_hi = i8051_def_of(c, &inst->operands[side], PIR_OP_CMP_GT_S)) != NULL) {
                hi_is_lt = false;
            } else {
                continue;
            }
            if (i8051_val_width(c_hi->operands[0].type) != 2u) continue;
            const PirInst *and_i = i8051_def_of(c, &inst->operands[1u - side], PIR_OP_AND);
            if (!and_i) continue;

            PirOperand a_op, b_op;
            bool a_is_sar = i8051_match_sar15(c, &c_hi->operands[0], &a_op);
            bool b_is_sar = i8051_match_sar15(c, &c_hi->operands[1], &b_op);
            if (!a_is_sar && !b_is_sar) continue;

            for (uint32_t aside = 0u; aside < 2u; ++aside) {
                const PirInst *c_eq = i8051_def_of(c, &and_i->operands[aside], PIR_OP_CMP_EQ);
                if (!c_eq || i8051_val_width(c_eq->operands[0].type) != 2u) continue;
                bool eq_matches =
                    (i8051_same_op(&c_eq->operands[0], &c_hi->operands[0]) &&
                     i8051_same_op(&c_eq->operands[1], &c_hi->operands[1])) ||
                    (i8051_same_op(&c_eq->operands[0], &c_hi->operands[1]) &&
                     i8051_same_op(&c_eq->operands[1], &c_hi->operands[0]));
                if (!eq_matches) continue;

                const PirOperand *lo_ref = &and_i->operands[1u - aside];
                if (lo_ref->kind != PIR_OPER_VAL) continue;
                PirInstId liid = c->val_def_inst[lo_ref->u.val];
                if (liid == PIR_INVALID_ID) continue;
                const PirInst *c_lo = &c->fn->insts.data[liid];
                if (c_lo->op < PIR_OP_CMP_LT_U || c_lo->op > PIR_OP_CMP_GE_U ||
                    i8051_val_width(c_lo->operands[0].type) != 2u) continue;

                PirOperand eff_a = a_op, eff_b = b_op;
                if (!a_is_sar) {
                    if (c_hi->operands[0].kind != PIR_OPER_IMM_INT) continue;
                    uint16_t hi_imm = pir_isel_eval_imm_u16(&c_hi->operands[0]);
                    if (hi_imm != 0u && hi_imm != 0xFFFFu) continue;
                    if (i8051_same_op(&c_lo->operands[1], &b_op) && c_lo->operands[0].kind == PIR_OPER_IMM_INT) {
                        uint16_t lo_imm = pir_isel_eval_imm_u16(&c_lo->operands[0]);
                        if (((lo_imm & 0x8000u) ? 0xFFFFu : 0u) != hi_imm) continue;
                        eff_a = c_lo->operands[0];
                    } else if (i8051_same_op(&c_lo->operands[0], &b_op) && c_lo->operands[1].kind == PIR_OPER_IMM_INT) {
                        uint16_t lo_imm = pir_isel_eval_imm_u16(&c_lo->operands[1]);
                        if (((lo_imm & 0x8000u) ? 0xFFFFu : 0u) != hi_imm) continue;
                        eff_a = c_lo->operands[1];
                    } else continue;
                }
                if (!b_is_sar) {
                    if (c_hi->operands[1].kind != PIR_OPER_IMM_INT) continue;
                    uint16_t hi_imm = pir_isel_eval_imm_u16(&c_hi->operands[1]);
                    if (hi_imm != 0u && hi_imm != 0xFFFFu) continue;
                    if (i8051_same_op(&c_lo->operands[0], &a_op) && c_lo->operands[1].kind == PIR_OPER_IMM_INT) {
                        uint16_t lo_imm = pir_isel_eval_imm_u16(&c_lo->operands[1]);
                        if (((lo_imm & 0x8000u) ? 0xFFFFu : 0u) != hi_imm) continue;
                        eff_b = c_lo->operands[1];
                    } else if (i8051_same_op(&c_lo->operands[1], &a_op) && c_lo->operands[0].kind == PIR_OPER_IMM_INT) {
                        uint16_t lo_imm = pir_isel_eval_imm_u16(&c_lo->operands[0]);
                        if (((lo_imm & 0x8000u) ? 0xFFFFu : 0u) != hi_imm) continue;
                        eff_b = c_lo->operands[0];
                    } else continue;
                }

                MCond lo_cc = pir_isel_icmp_to_mcond(c_lo->op);
                if (i8051_same_op(&c_lo->operands[0], &eff_a) && i8051_same_op(&c_lo->operands[1], &eff_b)) {
                    /* direct */
                } else if (i8051_same_op(&c_lo->operands[0], &eff_b) && i8051_same_op(&c_lo->operands[1], &eff_a)) {
                    lo_cc = i8051_swap_cond(lo_cc);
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

static bool i8051_inst_is_pure(const PirInst *inst) {
    if ((inst->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U | PIR_FLAG_VOLATILE)) != 0u) {
        return false;
    }
    switch ((unsigned)inst->op) {
        case PIR_OP_CONST: case PIR_OP_ADDR: case PIR_OP_ALLOCA_PTR:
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
    bool       is_multi_ret;
    bool       escaped;
    uint8_t    n_fields;
    uint8_t    f_off[8];
    uint8_t    f_w[8];
    uint32_t   f_promo_id[8];
} I8051PromoCand;

static void i8051_promote_allocas(I8051ISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;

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
    I8051PromoCand *cands = (I8051PromoCand *)calloc(max_cands, sizeof(I8051PromoCand));
    int32_t *val_cand = (int32_t *)malloc(((size_t)nv + 1u) * sizeof(int32_t));
    int16_t *val_off  = (int16_t *)calloc((size_t)nv + 1u, sizeof(int16_t));
    if (!cands || !val_cand || !val_off) abort();
    for (uint32_t v = 0u; v <= nv; ++v) val_cand[v] = -1;

    uint32_t nc = 0u;
    bool is_mr = (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && fn->param_count > 0u &&
                  fn->cabi_ret.reg_count >= 1u && fn->cabi_ret.reg_count <= 4u);
    if (is_mr) {
        PirValueId mrv = fn->params[0].val_id;
        I8051PromoCand *cd = &cands[nc];
        cd->base_val = mrv;
        cd->is_multi_ret = true;
        uint64_t off = 0u;
        for (uint32_t k = 0u; k < fn->cabi_ret.reg_count; ++k) {
            uint8_t rw = i8051_val_width(fn->cabi_ret.regs[k]);
            cd->f_off[cd->n_fields] = (uint8_t)off;
            cd->f_w[cd->n_fields]   = rw;
            cd->n_fields++;
            off += rw;
        }
        val_cand[mrv] = (int32_t)nc;
        val_off[mrv]  = 0;
        nc++;
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_ALLOCA_PTR && ins->imm_u64 > 0u && ins->imm_u64 <= 8u && b == 0u) {
                PirValueId v = ins->results[0];
                I8051PromoCand *cd = &cands[nc];
                cd->base_val = v;
                val_cand[v] = (int32_t)nc;
                val_off[v]  = 0;
                nc++;
            } else if (ins->op == PIR_OP_PTR_ADD && ins->operands[0].kind == PIR_OPER_VAL &&
                       ins->operands[1].kind == PIR_OPER_IMM_INT) {
                PirValueId bv = ins->operands[0].u.val;
                if (val_cand[bv] >= 0) {
                    int16_t off = (int16_t)(val_off[bv] + (int16_t)pir_isel_eval_imm_u16(&ins->operands[1]));
                    if (off >= 0 && off < 16) {
                        val_cand[ins->results[0]] = val_cand[bv];
                        val_off[ins->results[0]]  = off;
                    } else {
                        cands[val_cand[bv]].escaped = true;
                    }
                }
            }
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_PTR_ADD && ins->operands[0].kind == PIR_OPER_VAL &&
                ins->operands[1].kind == PIR_OPER_IMM_INT && val_cand[ins->results[0]] >= 0) {
                continue;
            }
            if ((ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) &&
                (ins->flags & PIR_FLAG_VOLATILE) == 0u) {
                uint32_t pop_idx = (ins->op == PIR_OP_LOAD) ? 0u : 1u;
                if (ins->op == PIR_OP_STORE && ins->operands[0].kind == PIR_OPER_VAL &&
                    val_cand[ins->operands[0].u.val] >= 0) {
                    cands[val_cand[ins->operands[0].u.val]].escaped = true;
                }
                if (ins->operands[pop_idx].kind == PIR_OPER_VAL &&
                    val_cand[ins->operands[pop_idx].u.val] >= 0) {
                    I8051PromoCand *cd = &cands[val_cand[ins->operands[pop_idx].u.val]];
                    int16_t off = val_off[ins->operands[pop_idx].u.val];
                    uint8_t w = i8051_val_width(ins->ty);
                    bool found = false;
                    for (uint8_t f = 0u; f < cd->n_fields; ++f) {
                        if (cd->f_off[f] == (uint8_t)off && cd->f_w[f] == w) {
                            found = true;
                            break;
                        }
                        if ((int16_t)cd->f_off[f] < off + (int16_t)w &&
                            off < (int16_t)(cd->f_off[f] + cd->f_w[f])) {
                            cd->escaped = true;
                            found = true;
                            break;
                        }
                    }
                    if (!found) {
                        if (cd->is_multi_ret || cd->n_fields >= 8u) {
                            cd->escaped = true;
                        } else {
                            cd->f_off[cd->n_fields] = (uint8_t)off;
                            cd->f_w[cd->n_fields]   = w;
                            cd->n_fields++;
                        }
                    }
                    continue;
                }
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && val_cand[ins->operands[k].u.val] >= 0) {
                    cands[val_cand[ins->operands[k].u.val]].escaped = true;
                }
            }
            uint32_t nt = (ins->op == PIR_OP_BR) ? 2u
                        : (ins->op == PIR_OP_JMP || ins->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < ins->targets[t].arg_count; ++a) {
                    if (ins->targets[t].args[a].kind == PIR_OPER_VAL &&
                        val_cand[ins->targets[t].args[a].u.val] >= 0) {
                        cands[val_cand[ins->targets[t].args[a].u.val]].escaped = true;
                    }
                }
            }
            for (uint32_t k = 0u; k < ins->switch_case_count; ++k) {
                const PirBranchTarget *bt = &ins->switch_cases[k].target;
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && val_cand[bt->args[a].u.val] >= 0) {
                        cands[val_cand[bt->args[a].u.val]].escaped = true;
                    }
                }
            }
        }
    }

    uint32_t total_slots = 0u;
    for (uint32_t ci = 0u; ci < nc; ++ci) {
        if (cands[ci].escaped || cands[ci].n_fields == 0u) continue;
        if (!cands[ci].is_multi_ret && cands[ci].n_fields > 4u) {
            cands[ci].escaped = true;
            continue;
        }
        total_slots += cands[ci].n_fields;
    }
    if (total_slots == 0u) {
        free(cands); free(val_cand); free(val_off);
        return;
    }

    c->promo_slots = (I8051PromoSlot *)calloc(total_slots, sizeof(I8051PromoSlot));
    if (!c->promo_slots) abort();
    for (uint32_t ci = 0u; ci < nc; ++ci) {
        I8051PromoCand *cd = &cands[ci];
        if (cd->escaped || cd->n_fields == 0u) continue;
        for (uint8_t f = 0u; f < cd->n_fields; ++f) {
            uint32_t pid = c->promo_count++;
            cd->f_promo_id[f] = pid;
            MVReg v = new_gp(c);
            c->promo_slots[pid].vreg = v;
            c->promo_slots[pid].width = cd->f_w[f];
            c->promo_slots[pid].hint_preg = cd->is_multi_ret ? I8051_ARG_REGS[f] : MREG_NONE;
            if (cd->is_multi_ret) {
                c->mf->vregs.data[v].hint_preg = I8051_ARG_REGS[f];
                c->multi_ret_pregs[f] = v;
            }
        }
        if (cd->is_multi_ret) c->multi_ret_promoted = true;
        if (!cd->is_multi_ret && c->val_def_inst[cd->base_val] != PIR_INVALID_ID) {
            c->inst_fused[c->val_def_inst[cd->base_val]] = 1u;
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_PTR_ADD && val_cand[ins->results[0]] >= 0 &&
                !cands[val_cand[ins->results[0]]].escaped) {
                c->inst_fused[iid] = 1u;
                continue;
            }
            if (ins->op == PIR_OP_LOAD && ins->operands[0].kind == PIR_OPER_VAL &&
                val_cand[ins->operands[0].u.val] >= 0 &&
                !cands[val_cand[ins->operands[0].u.val]].escaped) {
                const I8051PromoCand *cd = &cands[val_cand[ins->operands[0].u.val]];
                uint8_t off = (uint8_t)val_off[ins->operands[0].u.val];
                for (uint8_t f = 0u; f < cd->n_fields; ++f) {
                    if (cd->f_off[f] == off) {
                        c->inst_synth[iid].kind     = I8051_SYNTH_PROMO_LOAD;
                        c->inst_synth[iid].promo_id = cd->f_promo_id[f];
                        c->inst_synth[iid].width    = cd->f_w[f];
                        break;
                    }
                }
            } else if (ins->op == PIR_OP_STORE && ins->operands[1].kind == PIR_OPER_VAL &&
                       val_cand[ins->operands[1].u.val] >= 0 &&
                       !cands[val_cand[ins->operands[1].u.val]].escaped) {
                const I8051PromoCand *cd = &cands[val_cand[ins->operands[1].u.val]];
                uint8_t off = (uint8_t)val_off[ins->operands[1].u.val];
                for (uint8_t f = 0u; f < cd->n_fields; ++f) {
                    if (cd->f_off[f] == off) {
                        uint32_t pid = cd->f_promo_id[f];
                        c->inst_synth[iid].kind     = I8051_SYNTH_PROMO_STORE;
                        c->inst_synth[iid].promo_id = pid;
                        c->inst_synth[iid].op0      = ins->operands[0];
                        c->inst_synth[iid].width    = cd->f_w[f];
                        if (b == 0u) c->promo_slots[pid].init_in_entry = true;
                        break;
                    }
                }
            }
        }
    }

    free(cands);
    free(val_cand);
    free(val_off);
}

static void i8051_analyze_fusion(I8051ISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;

    c->val_def_inst   = (PirInstId *)malloc(((size_t)nv + 1u) * sizeof(PirInstId));
    c->val_def_blk    = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    c->val_uses       = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    c->inst_fused     = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->is_fusion_root = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->inst_synth     = (I8051SynthInfo *)calloc((size_t)ni + 1u, sizeof(I8051SynthInfo));
    if (!c->val_def_inst || !c->val_def_blk || !c->val_uses ||
        !c->inst_fused || !c->is_fusion_root || !c->inst_synth) abort();

    for (uint32_t v = 0u; v <= nv; ++v) {
        c->val_def_inst[v] = PIR_INVALID_ID;
        c->val_def_blk[v]  = UINT32_MAX;
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            for (uint32_t r = 0u; r < 2u; ++r) {
                if (inst->results[r] != PIR_INVALID_ID && inst->results[r] < nv) {
                    c->val_def_inst[inst->results[r]] = iid;
                    c->val_def_blk[inst->results[r]]  = b;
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

    i8051_promote_allocas(c);

    /* Allocate stack slots for non-promoted allocas. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_ALLOCA_PTR) {
                uint32_t sz = (uint32_t)(inst->imm_u64 > 0u ? inst->imm_u64 : 2u);
                uint32_t al = inst->align >= 2u ? inst->align : 2u;
                c->alloca_slot[inst->results[0]] = mfunc_add_slot(c->mf, sz, al, false);
            }
        }
    }

    /* Fold 32-bit sign-extended comparisons into native 16-bit compares, plus
     * boolean-inversion folding (cmp_eq/ne.i8(cmp, 0)), fused udivmod16, and
     * conditional in-place ALU-imm select fusion! */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid] || c->inst_synth[iid].kind != I8051_SYNTH_NONE) continue;
            const PirInst *inst = &fn->insts.data[iid];
            MCond cc = MCOND_EQ;
            PirOperand a_op, b_op;
            if (i8051_match_sext32_cmp(c, inst, &cc, &a_op, &b_op)) {
                c->inst_synth[iid].kind      = I8051_SYNTH_CMP;
                c->inst_synth[iid].cc        = cc;
                c->inst_synth[iid].op0       = a_op;
                c->inst_synth[iid].op1       = b_op;
                c->inst_synth[iid].width     = 2u;
                c->inst_synth[iid].is_signed = true;
                continue;
            }
            /* Fold cmp_eq.i8(x, 0) / cmp_ne.i8(x, 0) where x is a single-use same-block CMP! */
            if ((inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) &&
                i8051_val_width(inst->operands[0].type) == 1u) {
                const PirOperand *vop = NULL;
                if (inst->operands[0].kind == PIR_OPER_VAL &&
                    inst->operands[1].kind == PIR_OPER_IMM_INT &&
                    (pir_isel_eval_imm_u16(&inst->operands[1]) & 0xFFu) == 0u) {
                    vop = &inst->operands[0];
                } else if (inst->operands[1].kind == PIR_OPER_VAL &&
                           inst->operands[0].kind == PIR_OPER_IMM_INT &&
                           (pir_isel_eval_imm_u16(&inst->operands[0]) & 0xFFu) == 0u) {
                    vop = &inst->operands[1];
                }
                if (vop) {
                    PirValueId cv = vop->u.val;
                    PirInstId ciid = c->val_def_inst[cv];
                    if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                        c->val_uses[cv] == 1u && !c->inst_fused[ciid]) {
                        bool inv = (inst->op == PIR_OP_CMP_EQ);
                        if (c->inst_synth[ciid].kind == I8051_SYNTH_CMP) {
                            I8051SynthInfo prev = c->inst_synth[ciid];
                            c->inst_fused[ciid]       = 1u;
                            c->inst_synth[iid]        = prev;
                            c->inst_synth[iid].cc     = inv ? i8051_inv_cond(prev.cc) : prev.cc;
                            continue;
                        }
                        const PirInst *cmp = &fn->insts.data[ciid];
                        if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                            MCond rcc = pir_isel_icmp_to_mcond(cmp->op);
                            bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                                         cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                            c->inst_fused[ciid]          = 1u;
                            c->inst_synth[iid].kind      = I8051_SYNTH_CMP;
                            c->inst_synth[iid].cc        = inv ? i8051_inv_cond(rcc) : rcc;
                            c->inst_synth[iid].op0       = cmp->operands[0];
                            c->inst_synth[iid].op1       = cmp->operands[1];
                            c->inst_synth[iid].width     = i8051_val_width(cmp->operands[0].type);
                            c->inst_synth[iid].is_signed = is_s;
                            continue;
                        }
                    }
                }
            }
            /* Fuse same-block DIV_U + REM_U on identical i16 operands into ONE __udivhi3 call! */
            if (inst->op == PIR_OP_DIV_U && i8051_val_width(inst->ty) == 2u) {
                for (uint32_t k = j + 1u; k < blk->insts.len; ++k) {
                    PirInstId kiid = blk->insts.data[k];
                    if (c->inst_fused[kiid]) continue;
                    const PirInst *ki = &fn->insts.data[kiid];
                    if (ki->op == PIR_OP_REM_U && i8051_val_width(ki->ty) == 2u &&
                        i8051_pir_op_eq(&inst->operands[0], &ki->operands[0]) &&
                        i8051_pir_op_eq(&inst->operands[1], &ki->operands[1]) &&
                        (((inst->flags & PIR_FLAG_UNSAFE) == 0u) ||
                         ((ki->flags & PIR_FLAG_UNSAFE) != 0u))) {
                        c->inst_fused[kiid]           = 1u;
                        c->inst_synth[iid].kind       = I8051_SYNTH_UDIVMOD_LEAD;
                        c->inst_synth[iid].promo_id   = ki->results[0];
                        break;
                    }
                }
                if (c->inst_synth[iid].kind == I8051_SYNTH_UDIVMOD_LEAD) continue;
            }
            /* Fuse SELECT(cond, alu_imm(base, imm), base) -> conditional in-place ALU-imm! */
            if (inst->op == PIR_OP_SELECT) {
                uint8_t sw = i8051_val_width(inst->ty);
                for (int arm = 0; arm < 2; ++arm) {
                    const PirOperand *mod_op  = (arm == 0) ? &inst->operands[1] : &inst->operands[2];
                    const PirOperand *base_op = (arm == 0) ? &inst->operands[2] : &inst->operands[1];
                    if (mod_op->kind != PIR_OPER_VAL || base_op->kind != PIR_OPER_VAL) continue;
                    PirValueId mv = mod_op->u.val;
                    PirInstId miid = c->val_def_inst[mv];
                    if (miid == PIR_INVALID_ID || c->val_def_blk[mv] != b ||
                        c->val_uses[mv] != 1u || c->inst_fused[miid]) continue;
                    const PirInst *mi = &fn->insts.data[miid];
                    uint32_t akind = 0u;
                    if (mi->op == PIR_OP_XOR)      akind = 1u;
                    else if (mi->op == PIR_OP_OR)  akind = 2u;
                    else if (mi->op == PIR_OP_AND) akind = 3u;
                    if (akind == 0u || i8051_val_width(mi->ty) != sw) continue;
                    const PirOperand *imm_op = NULL;
                    if (i8051_pir_op_eq(&mi->operands[0], base_op) &&
                        mi->operands[1].kind == PIR_OPER_IMM_INT) {
                        imm_op = &mi->operands[1];
                    } else if (i8051_pir_op_eq(&mi->operands[1], base_op) &&
                               mi->operands[0].kind == PIR_OPER_IMM_INT) {
                        imm_op = &mi->operands[0];
                    }
                    if (!imm_op) continue;
                    c->inst_fused[miid]         = 1u;
                    c->inst_synth[iid].kind     = I8051_SYNTH_SEL_ALUI;
                    c->inst_synth[iid].op0      = *base_op;
                    c->inst_synth[iid].op1      = *imm_op;
                    c->inst_synth[iid].width    = sw;
                    c->inst_synth[iid].promo_id = (akind << 1u) | (uint32_t)arm;

                    /* Upgrade to MSB-carry-shift idiom (e.g. CRC-16/LFSR):
                     *   cond = ((x & 0x8000) != 0) [or == 0]
                     *   sh   = x << 1  (used only by alu_imm and this select!)
                     *   res  = select(cond, sh OP imm, sh)
                     * -> shift x<<1 in place and branch directly on hardware carry flag C! */
                    if (sw == 2u && inst->operands[0].kind == PIR_OPER_VAL) {
                        PirValueId shv = base_op->u.val;
                        PirInstId shiid = c->val_def_inst[shv];
                        PirValueId cv = inst->operands[0].u.val;
                        PirInstId ciid = c->val_def_inst[cv];
                        if (shiid != PIR_INVALID_ID && c->val_def_blk[shv] == b &&
                            c->val_uses[shv] == 2u && !c->inst_fused[shiid] &&
                            ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                            c->val_uses[cv] == 1u && !c->inst_fused[ciid]) {
                            const PirInst *shi = &fn->insts.data[shiid];
                            const PirInst *ci  = &fn->insts.data[ciid];
                            if (shi->op == PIR_OP_SHL && shi->operands[0].kind == PIR_OPER_VAL &&
                                shi->operands[1].kind == PIR_OPER_IMM_INT &&
                                ((shi->flags & PIR_FLAG_TRAP)
                                    ? (pir_isel_eval_imm_u16(&shi->operands[1]) == 1u)
                                    : ((pir_isel_eval_imm_u16(&shi->operands[1]) & 15u) == 1u)) &&
                                (ci->op == PIR_OP_CMP_NE || ci->op == PIR_OP_CMP_EQ) &&
                                ci->operands[0].kind == PIR_OPER_VAL &&
                                ci->operands[1].kind == PIR_OPER_IMM_INT &&
                                pir_isel_eval_imm_u16(&ci->operands[1]) == 0u) {
                                PirValueId av = ci->operands[0].u.val;
                                PirInstId aiid = c->val_def_inst[av];
                                if (aiid != PIR_INVALID_ID && c->val_def_blk[av] == b &&
                                    c->val_uses[av] == 1u && !c->inst_fused[aiid]) {
                                    const PirInst *ai = &fn->insts.data[aiid];
                                    if (ai->op == PIR_OP_AND &&
                                        ai->operands[0].kind == PIR_OPER_VAL &&
                                        ai->operands[0].u.val == shi->operands[0].u.val &&
                                        ai->operands[1].kind == PIR_OPER_IMM_INT &&
                                        pir_isel_eval_imm_u16(&ai->operands[1]) == 0x8000u) {
                                        uint32_t inv_c = (uint32_t)arm ^ ((ci->op == PIR_OP_CMP_EQ) ? 1u : 0u);
                                        c->inst_fused[shiid]        = 1u;
                                        c->inst_fused[ciid]         = 1u;
                                        c->inst_fused[aiid]         = 1u;
                                        c->inst_synth[iid].op0      = shi->operands[0];
                                        c->inst_synth[iid].promo_id = 0x10u | (akind << 1u) | inv_c;
                                    }
                                }
                            }
                        }
                    }
                    break;
                }
            }
        }
    }

    /* Fuse single-use same-block CMP into BR, and fold PTR_ADD(base, imm) into LOAD/STORE. */
    uint32_t *ptr_folded = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    if (!ptr_folded) abort();
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_BR && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b && c->val_uses[cv] == 1u &&
                    !c->inst_fused[ciid]) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if ((cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) ||
                        c->inst_synth[ciid].kind == I8051_SYNTH_CMP) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            } else if ((inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) &&
                       c->inst_synth[iid].kind == I8051_SYNTH_NONE) {
                const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                if (pop->kind == PIR_OPER_VAL) {
                    PirValueId pv = pop->u.val;
                    PirInstId piid = c->val_def_inst[pv];
                    if (piid != PIR_INVALID_ID && !c->inst_fused[piid]) {
                        const PirInst *pi = &fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot[pv] != UINT32_MAX) {
                            ptr_folded[pv]++;
                        } else if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                                   pi->operands[1].kind == PIR_OPER_IMM_INT) {
                            ptr_folded[pv]++;
                        }
                    }
                }
            }
        }
    }
    for (uint32_t v = 0u; v < nv; ++v) {
        if (ptr_folded[v] > 0u && ptr_folded[v] == c->val_uses[v]) {
            PirInstId piid = c->val_def_inst[v];
            if (piid != PIR_INVALID_ID) c->inst_fused[piid] = 1u;
        }
    }

    /* Fixed-point DCE for pure instructions whose results became unused after fusion. */
    uint32_t *rem_uses = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    if (!rem_uses) abort();
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            const I8051SynthInfo *si = &c->inst_synth[iid];
            if (si->kind == I8051_SYNTH_PROMO_LOAD) {
                /* no value operands */
            } else if (si->kind == I8051_SYNTH_PROMO_STORE) {
                if (si->op0.kind == PIR_OPER_VAL && si->op0.u.val < nv) rem_uses[si->op0.u.val]++;
            } else if (si->kind == I8051_SYNTH_CMP) {
                if (si->op0.kind == PIR_OPER_VAL && si->op0.u.val < nv) rem_uses[si->op0.u.val]++;
                if (si->op1.kind == PIR_OPER_VAL && si->op1.u.val < nv) rem_uses[si->op1.u.val]++;
            } else if (si->kind == I8051_SYNTH_SEL_ALUI) {
                if ((si->promo_id & 0x10u) == 0u &&
                    inst->operands[0].kind == PIR_OPER_VAL && inst->operands[0].u.val < nv) {
                    rem_uses[inst->operands[0].u.val]++;
                }
                if (si->op0.kind == PIR_OPER_VAL && si->op0.u.val < nv) rem_uses[si->op0.u.val]++;
            } else if (c->is_fusion_root[iid]) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                const I8051SynthInfo *csi = &c->inst_synth[ciid];
                if (csi->kind == I8051_SYNTH_CMP) {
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
                if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                    const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                    if (pop->kind == PIR_OPER_VAL) {
                        PirInstId piid = c->val_def_inst[pop->u.val];
                        if (piid != PIR_INVALID_ID && c->inst_fused[piid] &&
                            fn->insts.data[piid].op == PIR_OP_PTR_ADD &&
                            fn->insts.data[piid].operands[0].kind == PIR_OPER_VAL) {
                            rem_uses[fn->insts.data[piid].operands[0].u.val]++;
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
    bool dce_changed = true;
    while (dce_changed) {
        dce_changed = false;
        for (uint32_t b = nb; b-- > 0u; ) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = blk->insts.len; j-- > 0u; ) {
                PirInstId iid = blk->insts.data[j];
                if (c->inst_fused[iid]) continue;
                const PirInst *inst = &fn->insts.data[iid];
                const I8051SynthInfo *si = &c->inst_synth[iid];
                if (si->kind == I8051_SYNTH_PROMO_STORE || si->kind == I8051_SYNTH_PROMO_LOAD ||
                    si->kind == I8051_SYNTH_UDIVMOD_LEAD) continue;
                if (si->kind == I8051_SYNTH_NONE && !i8051_inst_is_pure(inst)) continue;
                if (inst->results[0] == PIR_INVALID_ID || inst->results[1] != PIR_INVALID_ID) continue;
                if (rem_uses[inst->results[0]] != 0u) continue;
                c->inst_fused[iid] = 1u;
                dce_changed = true;
                if (si->kind == I8051_SYNTH_CMP) {
                    if (si->op0.kind == PIR_OPER_VAL && rem_uses[si->op0.u.val] > 0u) rem_uses[si->op0.u.val]--;
                    if (si->op1.kind == PIR_OPER_VAL && rem_uses[si->op1.u.val] > 0u) rem_uses[si->op1.u.val]--;
                } else if (si->kind == I8051_SYNTH_SEL_ALUI) {
                    if ((si->promo_id & 0x10u) == 0u &&
                        inst->operands[0].kind == PIR_OPER_VAL && rem_uses[inst->operands[0].u.val] > 0u) {
                        rem_uses[inst->operands[0].u.val]--;
                    }
                    if (si->op0.kind == PIR_OPER_VAL && rem_uses[si->op0.u.val] > 0u) rem_uses[si->op0.u.val]--;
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
}

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((I8051ISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(I8051ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

/* =========================================================================
 * Intel 8051 ABI Argument Placement Planner
 * ========================================================================= */

static uint64_t i8051_plan_args(uint32_t nargs, bool is_variadic,
                                const uint64_t *byval_sz, const uint8_t *group_words,
                                MPReg *out_reg, int64_t *out_stk_off) {
    uint32_t gp_idx = 0u;
    uint64_t stk_off = 0u;
    for (uint32_t i = 0u; i < nargs; ) {
        if (byval_sz && byval_sz[i] > 0u) {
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
                if (out_reg) out_reg[i + k] = I8051_ARG_REGS[gp_idx++];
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

static void emit_call_inst(I8051ISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;
    bool is_ind  = (inst->op == PIR_OP_CALL_INDIRECT);

    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    PirCabiRetInfo cabi_ret        = csig.cabi_ret;
    bool is_variadic               = csig.is_variadic;
    PirType ret_ty                 = csig.ret_type;
    const PirParamDecl *cal_params = csig.params;
    uint32_t cal_param_cnt         = csig.param_count;

    bool is_multi_ret = (cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    uint32_t first_arg = is_multi_ret ? 2u : 1u;
    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;

    MVReg multi_buf = MVREG_NONE;
    if (is_multi_ret) {
        multi_buf = mat_op(c, &inst->operands[1], loc);
    }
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
        uint32_t pi = is_multi_ret ? (i + 1u) : i;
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
    uint64_t out_bytes = i8051_plan_args(nargs, is_variadic, byval_sz, grp_words, arg_regs, arg_off);
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 2u, loc, mop_imm((int64_t)out_bytes)));
    }

    for (uint32_t i = 0u; i < nargs; ++i) {
        if (arg_regs[i] != MREG_NONE) continue;
        if (byval_sz[i] > 0u) {
            MInst cp = minst_make_2(MI_COPY_OUTARG_MEM, 2u, loc,
                mop_vreg_use(arg_vregs[i]), mop_imm(arg_off[i]));
            cp.aux_id = (uint32_t)byval_sz[i];
            emit(c, cp);
        } else {
            emit(c, minst_make_2(MI_STORE_OUTARG, 2u, loc, mop_vreg_use(arg_vregs[i]), mop_imm(arg_off[i])));
        }
    }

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
        /* Pin indirect call target in R10 (caller-saved GP, disjoint from R0..R3,
         * pcopy_cyc_gp=R11, and pcopy_slot_gp=R12) so MI_PCOPY cycle-breaking
         * cannot clobber the call target. */
        ind_v = new_gp(c);
        c->mf->vregs.data[ind_v].fixed_preg = I8051_R10;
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

    if (is_ind) {
        MInst ic = minst_make_1(MI_AVR_ICALL, 2u, loc, mop_vreg_use(ind_v));
        ic.is_call = true;
        emit(c, ic);
    } else {
        MInst cl = minst_make_1(MI_AVR_CALL, 2u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        cl.is_call = true;
        emit(c, cl);
    }

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 2u, loc, mop_imm((int64_t)out_bytes)));
    }

    if (is_multi_ret) {
        uint32_t rc = cabi_ret.reg_count;
        if (rc > 4u) rc = 4u;
        MVReg rvs[4];
        for (uint32_t k = 0u; k < rc; ++k) {
            rvs[k] = new_gp(c);
            emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(rvs[k]), mop_preg_use(I8051_ARG_REGS[k])));
        }
        uint64_t off = 0u;
        for (uint32_t k = 0u; k < rc; ++k) {
            uint8_t rw = i8051_val_width(cabi_ret.regs[k]);
            MInst st = minst_make_3(MI_AVR_ST, rw, loc,
                mop_vreg_use(rvs[k]), mop_vreg_use(multi_buf), mop_imm((int64_t)off));
            st.aux_width = rw;
            emit(c, st);
            off += rw;
        }
    } else if (inst->results[0] != PIR_INVALID_ID &&
               !(ret_ty.kind == PIR_TYPE_SCALAR && ret_ty.u.scalar == PIR_SCALAR_VOID)) {
        MVReg rv = c->val_vreg[inst->results[0]];
        if (c->mf->vregs.data[rv].hint_preg == MREG_NONE) {
            c->mf->vregs.data[rv].hint_preg = I8051_R0;
        }
        emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(rv), mop_preg_use(I8051_R0)));
    }

    free(byval_sz);
    free(grp_words);
    free(arg_regs);
    free(arg_off);
    free(arg_vregs);
}

static void isel_div_rem(I8051ISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    uint8_t w   = i8051_val_width(inst->ty);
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
        emit(c, minst_make_3(MI_AVR_AND, 1u, loc,
            mop_vreg_def(is_min_m1), mop_vreg_use(eq_min), mop_vreg_use(eq_m1)));
        if (inst->flags & PIR_FLAG_WRAP) {
            MVReg one_r = new_gp(c);
            emit_li(c, one_r, 1u, loc);
            call_b = new_gp(c);
            emit(c, minst_make_4(MI_AVR_SELECT, 2u, loc,
                mop_vreg_def(call_b), mop_vreg_use(is_min_m1), mop_vreg_use(one_r), mop_vreg_use(b)));
        } else {
            emit_trap_if_nz(c, is_min_m1, 1u, loc);
        }
    }

    MVReg pa = new_gp(c); c->mf->vregs.data[pa].fixed_preg = I8051_R0;
    MVReg pb = new_gp(c); c->mf->vregs.data[pb].fixed_preg = I8051_R1;
    MPCopyEntry ents[2];
    memset(ents, 0, sizeof(ents));
    ents[0].dst = pa; ents[0].src = a;      ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
    ents[1].dst = pb; ents[1].src = call_b; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
    uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
    MInst pc = minst_make(MI_PCOPY, 2u, loc); pc.aux_id = pid; emit(c, pc);

    const char *hname = is_s ? (is_rem ? "__modhi3" : "__divhi3")
                             : (is_rem ? "__umodhi3" : "__udivhi3");
    MInst cl = minst_make_1(MI_AVR_CALL, 2u, loc, mop_sym(hname, 0, true, false, false));
    cl.is_call = true;
    emit(c, cl);

    MVReg res = (is_min_m1 != MVREG_NONE && (inst->flags & PIR_FLAG_WRAP)) ? new_gp(c) : dst;
    if (c->mf->vregs.data[res].hint_preg == MREG_NONE) {
        c->mf->vregs.data[res].hint_preg = I8051_R0;
    }
    emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(res), mop_preg_use(I8051_R0)));

    if (is_min_m1 != MVREG_NONE && (inst->flags & PIR_FLAG_WRAP)) {
        MVReg wrap_v = new_gp(c);
        emit_li(c, wrap_v, is_rem ? 0u : ((w == 1u) ? (uint16_t)0xFF80u : (uint16_t)0x8000u), loc);
        emit(c, minst_make_4(MI_AVR_SELECT, 2u, loc,
            mop_vreg_def(dst), mop_vreg_use(is_min_m1), mop_vreg_use(wrap_v), mop_vreg_use(res)));
    }
}

static bool i8051_try_eval_const16(const I8051ISelCtx *c, const PirOperand *op, uint16_t *out_val) {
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

static void i8051_emit_mul(I8051ISelCtx *c, MVReg dst, uint8_t w,
                           const PirOperand *op0, const PirOperand *op1, uint32_t loc) {
    uint16_t c0 = 0u, c1 = 0u;
    bool has_c0 = i8051_try_eval_const16(c, op0, &c0);
    bool has_c1 = i8051_try_eval_const16(c, op1, &c1);
    if (has_c0 && has_c1) {
        uint16_t r = (uint16_t)(c0 * c1);
        emit_li(c, dst, (w == 1u) ? (r & 0xFFu) : r, loc);
        return;
    }
    if (has_c0 || has_c1) {
        uint16_t k = has_c1 ? c1 : c0;
        if (w == 1u) k &= 0xFFu;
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
        if ((w == 2u && k == 0xFFFFu) || (w == 1u && k == 0xFFu)) {
            MVReg z = new_gp(c);
            emit_li(c, z, 0u, loc);
            emit(c, minst_make_3(MI_AVR_SUB, w, loc,
                mop_vreg_def(dst), mop_vreg_use(z), mop_vreg_use(x)));
            return;
        }
        if ((k & (uint16_t)(k - 1u)) == 0u) {
            uint16_t sh = 0u;
            while (((uint16_t)(1u << sh)) != k && sh < 15u) sh++;
            emit(c, minst_make_3(MI_AVR_SHLI, w, loc,
                mop_vreg_def(dst), mop_vreg_use(x), mop_imm((int64_t)sh)));
            return;
        }
        if (k == 3u) {
            MVReg t = new_gp(c);
            emit(c, minst_make_3(MI_AVR_SHLI, w, loc,
                mop_vreg_def(t), mop_vreg_use(x), mop_imm(1)));
            emit(c, minst_make_3(MI_AVR_ADD, w, loc,
                mop_vreg_def(dst), mop_vreg_use(t), mop_vreg_use(x)));
            return;
        }
    }

    MVReg lhs = mat_op(c, op0, loc);
    MVReg rhs = mat_op(c, op1, loc);
    /* Inline hardware MUL AB (8 MC for w=1, 29 MC for w=2, zero clobber issues). */
    emit(c, minst_make_3(MI_AVR_MUL, w, loc,
        mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
}

static void i8051_emit_cmp_set(I8051ISelCtx *c, MVReg dst, uint8_t w, bool is_s,
                               const PirOperand *op0, const PirOperand *op1,
                               MCond cc, uint32_t loc) {
    if (op1->kind == PIR_OPER_IMM_INT) {
        MVReg lhs = mat_op(c, op0, loc);
        uint16_t imm = i8051_ext_imm16(op1, w, is_s);
        emit(c, minst_make_4(MI_AVR_CMP_SET, w, loc,
            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm), mop_cond(cc)));
    } else if (op0->kind == PIR_OPER_IMM_INT) {
        MVReg lhs = mat_op(c, op1, loc);
        uint16_t imm = i8051_ext_imm16(op0, w, is_s);
        emit(c, minst_make_4(MI_AVR_CMP_SET, w, loc,
            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm),
            mop_cond(i8051_swap_cond(cc))));
    } else {
        MVReg lhs = mat_op(c, op0, loc);
        MVReg rhs = mat_op(c, op1, loc);
        emit(c, minst_make_4(MI_AVR_CMP_SET, w, loc,
            mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc)));
    }
}

static void isel_inst(I8051ISelCtx *c, PirInstId iid, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;

    if (c->inst_synth && c->inst_synth[iid].kind != I8051_SYNTH_NONE) {
        const I8051SynthInfo *si = &c->inst_synth[iid];
        switch (si->kind) {
            case I8051_SYNTH_CMP: {
                MVReg dst = c->val_vreg[inst->results[0]];
                uint8_t cw = si->width ? si->width : 2u;
                i8051_emit_cmp_set(c, dst, cw, si->is_signed, &si->op0, &si->op1, si->cc, loc);
                return;
            }
            case I8051_SYNTH_UDIVMOD_LEAD: {
                isel_div_rem(c, inst, loc);
                MVReg rem_v = c->val_vreg[si->promo_id];
                if (c->mf->vregs.data[rem_v].hint_preg == MREG_NONE) {
                    c->mf->vregs.data[rem_v].hint_preg = I8051_R2;
                }
                emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(rem_v), mop_preg_use(I8051_R2)));
                return;
            }
            case I8051_SYNTH_SEL_ALUI: {
                MVReg dst  = c->val_vreg[inst->results[0]];
                MVReg base = mat_op(c, &si->op0, loc);
                uint16_t imm = pir_isel_eval_imm_u16(&si->op1);
                if (c->mf->vregs.data[dst].hint_preg == MREG_NONE &&
                    c->mf->vregs.data[base].hint_preg != MREG_NONE) {
                    c->mf->vregs.data[dst].hint_preg = c->mf->vregs.data[base].hint_preg;
                }
                if ((si->promo_id & 0x10u) != 0u) {
                    /* MSB-carry-shift mode: no cond vreg needed (branch directly on hardware CY)! */
                    MInst sel = minst_make_3(MI_AVR_SELECT, si->width, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_imm((int64_t)imm));
                    sel.aux_id = si->promo_id;
                    emit(c, sel);
                } else {
                    MVReg cond = mat_op(c, &inst->operands[0], loc);
                    MInst sel = minst_make_4(MI_AVR_SELECT, si->width, loc,
                        mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(base),
                        mop_imm((int64_t)imm));
                    sel.aux_id = si->promo_id;
                    emit(c, sel);
                }
                return;
            }
            case I8051_SYNTH_PROMO_LOAD: {
                MVReg dst = c->val_vreg[inst->results[0]];
                emit_copy(c, dst, c->promo_slots[si->promo_id].vreg, loc);
                return;
            }
            case I8051_SYNTH_PROMO_STORE: {
                MVReg pv = c->promo_slots[si->promo_id].vreg;
                if (si->op0.kind == PIR_OPER_IMM_INT) {
                    uint16_t iv = pir_isel_eval_imm_u16(&si->op0);
                    if (si->width == 1u) iv &= 0xFFu;
                    emit_li(c, pv, iv, loc);
                } else {
                    MVReg val = mat_op(c, &si->op0, loc);
                    if (si->width == 1u && !i8051_is_already_zext8(c, &si->op0)) {
                        emit_zext8(c, pv, val, loc);
                    } else {
                        emit_copy(c, pv, val, loc);
                    }
                }
                return;
            }
            case I8051_SYNTH_NONE:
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
            uint8_t w = i8051_val_width(inst->ty);
            if (inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId pv = inst->operands[0].u.val;
                PirInstId piid = c->val_def_inst[pv];
                if (piid != PIR_INVALID_ID) {
                    const PirInst *pi = &c->fn->insts.data[piid];
                    if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                        c->alloca_slot[pv] != UINT32_MAX) {
                        MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                            mop_vreg_def(dst), mop_slot(c->alloca_slot[pv]), mop_imm(0));
                        ld.aux_width = w;
                        emit(c, ld);
                        return;
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_IMM_INT) {
                        int16_t off = (int16_t)pir_isel_eval_imm_u16(&pi->operands[1]);
                        PirValueId bv = pi->operands[0].u.val;
                        PirInstId biid = c->val_def_inst[bv];
                        if (biid != PIR_INVALID_ID &&
                            c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                            c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                            MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                                mop_vreg_def(dst), mop_slot(c->alloca_slot[bv]), mop_imm((int64_t)off));
                            ld.aux_width = w;
                            emit(c, ld);
                            return;
                        }
                        MVReg base = mat_op(c, &pi->operands[0], loc);
                        MInst ld = minst_make_3(MI_AVR_LD, w, loc,
                            mop_vreg_def(dst), mop_vreg_use(base), mop_imm((int64_t)off));
                        ld.aux_width = w;
                        emit(c, ld);
                        return;
                    }
                }
            }
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make_3(MI_AVR_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.aux_width = w;
            emit(c, ld);
            return;
        }

        case PIR_OP_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            uint8_t w = i8051_val_width(inst->ty);
            if (inst->operands[1].kind == PIR_OPER_VAL) {
                PirValueId pv = inst->operands[1].u.val;
                PirInstId piid = c->val_def_inst[pv];
                if (piid != PIR_INVALID_ID) {
                    const PirInst *pi = &c->fn->insts.data[piid];
                    if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                        c->alloca_slot[pv] != UINT32_MAX) {
                        MInst st = minst_make_3(MI_STORE_SLOT, w, loc,
                            mop_vreg_use(val), mop_slot(c->alloca_slot[pv]), mop_imm(0));
                        st.aux_width = w;
                        emit(c, st);
                        return;
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_IMM_INT) {
                        int16_t off = (int16_t)pir_isel_eval_imm_u16(&pi->operands[1]);
                        PirValueId bv = pi->operands[0].u.val;
                        PirInstId biid = c->val_def_inst[bv];
                        if (biid != PIR_INVALID_ID &&
                            c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                            c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                            MInst st = minst_make_3(MI_STORE_SLOT, w, loc,
                                mop_vreg_use(val), mop_slot(c->alloca_slot[bv]), mop_imm((int64_t)off));
                            st.aux_width = w;
                            emit(c, st);
                            return;
                        }
                        MVReg base = mat_op(c, &pi->operands[0], loc);
                        MInst st = minst_make_3(MI_AVR_ST, w, loc,
                            mop_vreg_use(val), mop_vreg_use(base), mop_imm((int64_t)off));
                        st.aux_width = w;
                        emit(c, st);
                        return;
                    }
                }
            }
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            MInst st = minst_make_3(MI_AVR_ST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0));
            st.aux_width = w;
            emit(c, st);
            return;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = i8051_val_width(inst->ty);
            emit(c, minst_make_2(MI_AVR_ATOMIC_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr)));
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = i8051_val_width(inst->ty);
            emit(c, minst_make_2(MI_AVR_ATOMIC_ST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr)));
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            uint8_t w = i8051_val_width(inst->ty);
            MInst rmw = minst_make_3(MI_AVR_ATOMIC_RMW, w, loc,
                mop_vreg_def_ec(dst), mop_vreg_use(ptr), mop_vreg_use(val));
            rmw.aux_id = (uint32_t)inst->rmw_op;
            emit(c, rmw);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg d_old = c->val_vreg[inst->results[0]];
            MVReg d_ok  = c->val_vreg[inst->results[1]];
            MVReg ptr   = mat_op(c, &inst->operands[0], loc);
            uint8_t w   = i8051_val_width(inst->ty);
            MVReg exp   = mat_ext16(c, &inst->operands[1], w, false, loc);
            MVReg des   = mat_op(c, &inst->operands[2], loc);

            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = I8051_R0;
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = I8051_R1;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = I8051_R2;
            MVReg p_exp = new_gp(c); c->mf->vregs.data[p_exp].fixed_preg = I8051_R3;
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = I8051_R4;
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
            uint8_t w   = i8051_val_width(inst->ty);
            bool trap_s = ((inst->flags & PIR_FLAG_TRAP_S) != 0u);
            bool trap_u = ((inst->flags & PIR_FLAG_TRAP_U) != 0u);
            bool is_sub = (inst->op == PIR_OP_SUB);

            if (!trap_s && !trap_u) {
                if (inst->operands[0].kind == PIR_OPER_IMM_INT &&
                    inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    uint16_t a = pir_isel_eval_imm_u16(&inst->operands[0]);
                    uint16_t b = pir_isel_eval_imm_u16(&inst->operands[1]);
                    uint16_t r = is_sub ? (uint16_t)(a - b) : (uint16_t)(a + b);
                    emit_li(c, dst, (w == 1u) ? (r & 0xFFu) : r, loc);
                    return;
                }
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    MVReg lhs = mat_op(c, &inst->operands[0], loc);
                    uint16_t raw = pir_isel_eval_imm_u16(&inst->operands[1]);
                    int16_t imm = is_sub ? (int16_t)(0u - raw) : (int16_t)raw;
                    if (w == 1u) imm = (int16_t)(int8_t)(imm & 0xFF);
                    if (imm == 0) emit_copy(c, dst, lhs, loc);
                    else emit(c, minst_make_3(MI_AVR_ADDI, w, loc,
                              mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm)));
                    return;
                }
                if (!is_sub && inst->operands[0].kind == PIR_OPER_IMM_INT) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    int16_t imm = (int16_t)pir_isel_eval_imm_u16(&inst->operands[0]);
                    if (w == 1u) imm = (int16_t)(int8_t)(imm & 0xFF);
                    if (imm == 0) emit_copy(c, dst, rhs, loc);
                    else emit(c, minst_make_3(MI_AVR_ADDI, w, loc,
                              mop_vreg_def(dst), mop_vreg_use(rhs), mop_imm((int64_t)imm)));
                    return;
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(is_sub ? MI_AVR_SUB : MI_AVR_ADD, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                return;
            }

            MVReg lhs = mat_ext16(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext16(c, &inst->operands[1], w, trap_s, loc);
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
            uint8_t w   = i8051_val_width(inst->ty);
            bool trap_s = ((inst->flags & PIR_FLAG_TRAP_S) != 0u);
            bool trap_u = ((inst->flags & PIR_FLAG_TRAP_U) != 0u);
            if (!trap_s && !trap_u) {
                i8051_emit_mul(c, dst, w, &inst->operands[0], &inst->operands[1], loc);
                return;
            }
            MVReg lhs = mat_ext16(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext16(c, &inst->operands[1], w, trap_s, loc);
            if (w == 2u) {
                MVReg dhi = new_gp(c);
                MInst mw = minst_make_4(MI_AVR_MUL_WIDE, 2u, loc,
                    mop_vreg_def(dst), mop_vreg_def(dhi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                mw.is_signed = trap_s;
                emit(c, mw);
                if (trap_u) {
                    emit_trap_if_nz(c, dhi, 2u, loc);
                } else {
                    MVReg sgn = new_gp(c);
                    emit(c, minst_make_3(MI_AVR_SARI, 2u, loc,
                        mop_vreg_def(sgn), mop_vreg_use(dst), mop_imm(15)));
                    emit_trap_if_cmp(c, dhi, sgn, MCOND_NE, loc);
                }
                return;
            }
            emit(c, minst_make_3(MI_AVR_MUL, 2u, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            MVReg chk = new_gp(c);
            if (trap_s) emit_sext8(c, chk, dst, loc);
            else        emit_zext8(c, chk, dst, loc);
            emit_trap_if_cmp(c, chk, dst, MCOND_NE, loc);
            return;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            uint8_t w = i8051_val_width(inst->ty);
            MVReg dlo = c->val_vreg[inst->results[0]];
            MVReg dhi = c->val_vreg[inst->results[1]];
            MVReg lhs = mat_ext16(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext16(c, &inst->operands[1], w, is_s, loc);
            if (w == 1u) {
                /* 8x8 -> 16 split into (lo_byte, hi_byte) */
                MVReg prod = new_gp(c);
                emit(c, minst_make_3(MI_AVR_MUL, 2u, loc,
                    mop_vreg_def(prod), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit_copy(c, dlo, prod, loc);
                emit(c, minst_make_3(MI_AVR_SHRI, 2u, loc,
                    mop_vreg_def(dhi), mop_vreg_use(prod), mop_imm(8)));
            } else {
                MInst mw = minst_make_4(MI_AVR_MUL_WIDE, 2u, loc,
                    mop_vreg_def(dlo), mop_vreg_def(dhi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                mw.is_signed = is_s;
                emit(c, mw);
            }
            return;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = i8051_val_width(inst->ty);
            if (inst->operands[0].kind == PIR_OPER_IMM_INT &&
                inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint16_t a = pir_isel_eval_imm_u16(&inst->operands[0]);
                uint16_t b = pir_isel_eval_imm_u16(&inst->operands[1]);
                uint16_t r = (inst->op == PIR_OP_AND) ? (uint16_t)(a & b)
                           : (inst->op == PIR_OP_OR)  ? (uint16_t)(a | b) : (uint16_t)(a ^ b);
                emit_li(c, dst, (w == 1u) ? (r & 0xFFu) : r, loc);
                return;
            }
            if (inst->operands[1].kind == PIR_OPER_IMM_INT ||
                inst->operands[0].kind == PIR_OPER_IMM_INT) {
                bool rhs_imm = (inst->operands[1].kind == PIR_OPER_IMM_INT);
                MVReg reg_v = mat_op(c, rhs_imm ? &inst->operands[0] : &inst->operands[1], loc);
                uint16_t imm = pir_isel_eval_imm_u16(rhs_imm ? &inst->operands[1] : &inst->operands[0]);
                if (w == 1u) imm &= 0xFFu;
                MOpcode op = (inst->op == PIR_OP_AND) ? MI_AVR_ANDI
                           : (inst->op == PIR_OP_OR)  ? MI_AVR_ORI : MI_AVR_XORI;
                emit(c, minst_make_3(op, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(reg_v), mop_imm((int64_t)imm)));
            } else {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MOpcode op = (inst->op == PIR_OP_AND) ? MI_AVR_AND
                           : (inst->op == PIR_OP_OR)  ? MI_AVR_OR : MI_AVR_XOR;
                emit(c, minst_make_3(op, w, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            }
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg dst   = c->val_vreg[inst->results[0]];
            uint8_t w   = i8051_val_width(inst->ty);
            uint16_t bw = (uint16_t)w * 8u;
            bool trap_s = ((inst->flags & PIR_FLAG_TRAP) != 0u);
            MVReg lhs   = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint16_t raw = i8051_ext_imm16(&inst->operands[1], w, false);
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
                    emit(c, minst_make_3(op, w, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)s)));
                }
            } else {
                MVReg amt = mat_ext16(c, &inst->operands[1], w, false, loc);
                if (trap_s) {
                    emit_trap_if_cmp_imm(c, amt, bw, MCOND_CS, loc);
                }
                MVReg sm = new_gp(c);
                emit(c, minst_make_3(MI_AVR_ANDI, 1u, loc,
                    mop_vreg_def(sm), mop_vreg_use(amt), mop_imm((int64_t)(bw - 1u))));
                MOpcode op = (inst->op == PIR_OP_SHL) ? MI_AVR_SHL
                           : (inst->op == PIR_OP_SHR) ? MI_AVR_SHR : MI_AVR_SAR;
                emit(c, minst_make_3(op, w, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(sm)));
            }
            return;
        }

        case PIR_OP_ZEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = i8051_val_width(inst->operands[0].type);
            if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                emit_li(c, dst, i8051_ext_imm16(&inst->operands[0], sw, false), loc);
                return;
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (sw == 1u && !i8051_is_already_zext8(c, &inst->operands[0])) {
                emit_zext8(c, dst, src, loc);
            } else {
                emit_copy(c, dst, src, loc);
            }
            return;
        }

        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = i8051_val_width(inst->operands[0].type);
            if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                emit_li(c, dst, i8051_ext_imm16(&inst->operands[0], sw, true), loc);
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
            uint8_t w = i8051_val_width(inst->operands[0].type);
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            MCond cc = pir_isel_icmp_to_mcond(inst->op);
            i8051_emit_cmp_set(c, dst, w, is_s, &inst->operands[0], &inst->operands[1], cc, loc);
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg cond = mat_op(c, &inst->operands[0], loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            uint8_t w  = i8051_val_width(inst->ty);
            emit(c, minst_make_4(MI_AVR_SELECT, w, loc,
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
                if (c->inst_synth && c->inst_synth[ciid].kind == I8051_SYNTH_CMP) {
                    const I8051SynthInfo *csi = &c->inst_synth[ciid];
                    uint8_t cw = csi->width ? csi->width : 2u;
                    if (csi->op1.kind == PIR_OPER_IMM_INT) {
                        MVReg lhs = mat_op(c, &csi->op0, loc);
                        uint16_t imm = i8051_ext_imm16(&csi->op1, cw, csi->is_signed);
                        emit(c, minst_make_4(MI_AVR_BR_CMP, cw, loc,
                            mop_vreg_use(lhs), mop_imm((int64_t)imm), mop_cond(csi->cc), mop_block(t_tr)));
                    } else if (csi->op0.kind == PIR_OPER_IMM_INT) {
                        MVReg lhs = mat_op(c, &csi->op1, loc);
                        uint16_t imm = i8051_ext_imm16(&csi->op0, cw, csi->is_signed);
                        emit(c, minst_make_4(MI_AVR_BR_CMP, cw, loc,
                            mop_vreg_use(lhs), mop_imm((int64_t)imm),
                            mop_cond(i8051_swap_cond(csi->cc)), mop_block(t_tr)));
                    } else {
                        MVReg lhs = mat_op(c, &csi->op0, loc);
                        MVReg rhs = mat_op(c, &csi->op1, loc);
                        emit(c, minst_make_4(MI_AVR_BR_CMP, cw, loc,
                            mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(csi->cc), mop_block(t_tr)));
                    }
                } else {
                    const PirInst *cmp = &c->fn->insts.data[ciid];
                    uint8_t cw = i8051_val_width(cmp->operands[0].type);
                    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                    MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                    if (cmp->operands[1].kind == PIR_OPER_IMM_INT) {
                        MVReg lhs = mat_op(c, &cmp->operands[0], loc);
                        uint16_t imm = i8051_ext_imm16(&cmp->operands[1], cw, is_s);
                        emit(c, minst_make_4(MI_AVR_BR_CMP, cw, loc,
                            mop_vreg_use(lhs), mop_imm((int64_t)imm), mop_cond(cc), mop_block(t_tr)));
                    } else if (cmp->operands[0].kind == PIR_OPER_IMM_INT) {
                        MVReg lhs = mat_op(c, &cmp->operands[1], loc);
                        uint16_t imm = i8051_ext_imm16(&cmp->operands[0], cw, is_s);
                        emit(c, minst_make_4(MI_AVR_BR_CMP, cw, loc,
                            mop_vreg_use(lhs), mop_imm((int64_t)imm),
                            mop_cond(i8051_swap_cond(cc)), mop_block(t_tr)));
                    } else {
                        MVReg lhs = mat_op(c, &cmp->operands[0], loc);
                        MVReg rhs = mat_op(c, &cmp->operands[1], loc);
                        emit(c, minst_make_4(MI_AVR_BR_CMP, cw, loc,
                            mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(t_tr)));
                    }
                }
            } else {
                MVReg cond = mat_op(c, &inst->operands[0], loc);
                emit(c, minst_make_2(MI_AVR_BR_NZ, 1u, loc, mop_vreg_use(cond), mop_block(t_tr)));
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
            uint8_t w = i8051_val_width(inst->ty);
            /* 8051 JMP @A+DPTR over 3-byte LJMP entries supports up to 85 dense entries (85*3 = 255). */
            PirSwitchPlan plan = pir_target_plan_switch(c->target, inst);
            MVReg val = mat_ext16(c, &inst->operands[0], w, plan.use_jtable && plan.use_signed, loc);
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

            if (plan.use_jtable) {
                uint32_t jtid = pir_isel_build_jtable(c->mf, inst, &plan, def_mb, case_mbs);
                MVReg idx_v = val;
                if (plan.min_val != 0) {
                    int16_t neg_min = (int16_t)(uint16_t)(0u - (uint16_t)plan.min_val);
                    idx_v = new_gp(c);
                    emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                        mop_vreg_def(idx_v), mop_vreg_use(val), mop_imm((int64_t)neg_min)));
                }
                emit(c, minst_make_2(MI_AVR_SWITCH_TBL, (w == 1u && plan.min_val == 0) ? 1u : 2u,
                    loc, mop_vreg_use(idx_v), mop_jtable(jtid)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                for (uint32_t k = 0u; k < ncases; ++k) {
                    mfunc_add_edge(c->mf, c->cur_mblk, case_mbs[k]);
                }
                free(case_mbs);
                return;
            }

            uint32_t orig_mb = c->cur_mblk;
            for (uint32_t k = 0u; k < ncases; ++k) {
                uint16_t cv = (uint16_t)pir_isel_switch_case_u64(&inst->switch_cases[k], inst->ty);
                emit(c, minst_make_4(MI_AVR_BR_CMP, w, loc,
                    mop_vreg_use(val), mop_imm((int64_t)cv), mop_cond(MCOND_EQ), mop_block(case_mbs[k])));
                mfunc_add_edge(c->mf, orig_mb, case_mbs[k]);
            }
            free(case_mbs);
            emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(def_mb)));
            mfunc_add_edge(c->mf, orig_mb, def_mb);
            return;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_promoted) {
                uint32_t rc = c->fn->cabi_ret.reg_count;
                if (rc > 4u) rc = 4u;
                for (uint32_t k = 0u; k < rc; ++k) {
                    emit(c, minst_make_2(MI_COPY, 2u, loc,
                        mop_preg_def(I8051_ARG_REGS[k]), mop_vreg_use(c->multi_ret_pregs[k])));
                }
            } else if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_vreg != MVREG_NONE) {
                uint32_t rc = c->fn->cabi_ret.reg_count;
                if (rc > 4u) rc = 4u;
                MVReg lvs[4];
                uint64_t off = 0u;
                for (uint32_t k = 0u; k < rc; ++k) {
                    uint8_t rw = i8051_val_width(c->fn->cabi_ret.regs[k]);
                    lvs[k] = new_gp(c);
                    MInst ld = minst_make_3(MI_AVR_LD, rw, loc,
                        mop_vreg_def(lvs[k]), mop_vreg_use(c->multi_ret_vreg), mop_imm((int64_t)off));
                    ld.aux_width = rw;
                    emit(c, ld);
                    off += rw;
                }
                for (uint32_t k = 0u; k < rc; ++k) {
                    emit(c, minst_make_2(MI_COPY, 2u, loc,
                        mop_preg_def(I8051_ARG_REGS[k]), mop_vreg_use(lvs[k])));
                }
            } else if (inst->operand_count > 0u) {
                if (inst->operands[0].kind == PIR_OPER_VAL) {
                    MVReg rvid = c->val_vreg[inst->operands[0].u.val];
                    if (c->mf->vregs.data[rvid].hint_preg == MREG_NONE) {
                        c->mf->vregs.data[rvid].hint_preg = I8051_R0;
                    }
                }
                MVReg rv = mat_op(c, &inst->operands[0], loc);
                emit(c, minst_make_2(MI_COPY, 2u, loc, mop_preg_def(I8051_R0), mop_vreg_use(rv)));
            }
            emit(c, minst_make(MI_AVR_RET, 2u, loc));
            return;
        }

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            emit(c, minst_make(MI_AVR_TRAP, 2u, loc));
            return;

        case PIR_OP_ASSUME:
        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U:
            isel_div_rem(c, inst, loc);
            return;

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U: case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: case PIR_OP_FNEG:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE: case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE: case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
        case PIR_OP_FPEXT: case PIR_OP_FPTRUNC:
        case PIR_OP_SITOFP: case PIR_OP_UITOFP: case PIR_OP_FPTOSI: case PIR_OP_FPTOUI:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF: case PIR_OP_VA_COPY:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_TRAP_IF:
        case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FABS: case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FSQRT: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "I8051 isel: unlowered opcode %u in @%s",
                           (unsigned)inst->op, c->fn->name);
            c->ok = false;
            return;
    }
}

static void i8051_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    (void)ty;
    *out_rc    = MREG_CLASS_GP;
    *out_bytes = 2u;
}

bool pir_i8051_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                         const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);
    out_mf->is_variadic = fn->is_variadic;

    I8051ISelCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod    = mod;
    ctx.fn     = fn;
    ctx.target = target;
    ctx.mf     = out_mf;
    ctx.diag   = diag;
    ctx.ok     = true;
    ctx.multi_ret_vreg = MVREG_NONE;

    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;
    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, i8051_vreg_spec, false, PIR_ISEL_ALLOCA_NONE, 2u, &maps);
    ctx.val_vreg    = maps.val_vreg;
    ctx.blk_map     = maps.blk_map;
    ctx.alloca_slot = nv ? (uint32_t *)malloc(nv * sizeof(uint32_t)) : NULL;
    if (nv && !ctx.alloca_slot) abort();
    for (uint32_t v = 0u; v < nv; ++v) ctx.alloca_slot[v] = UINT32_MAX;

    i8051_analyze_fusion(&ctx);

    ctx.cur_mblk = ctx.blk_map[0];
    bool is_multi_ret = (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    uint32_t first_p = is_multi_ret ? 1u : 0u;

    uint32_t np = (fn->param_count > first_p) ? (fn->param_count - first_p) : 0u;
    uint64_t *byval_sz  = np ? (uint64_t *)calloc(np, sizeof(uint64_t)) : NULL;
    uint8_t  *grp_words = np ? (uint8_t *)calloc(np, sizeof(uint8_t)) : NULL;
    MPReg    *p_regs    = np ? (MPReg *)calloc(np, sizeof(MPReg)) : NULL;
    int64_t  *p_offs    = np ? (int64_t *)calloc(np, sizeof(int64_t)) : NULL;
    if (np && (!byval_sz || !grp_words || !p_regs || !p_offs)) abort();

    for (uint32_t i = 0u; i < np; ++i) {
        byval_sz[i] = fn->params[first_p + i].abi_byval_size;
        if (fn->params[first_p + i].abi_group_words >= 2u) {
            grp_words[i] = fn->params[first_p + i].abi_group_words;
        }
    }
    uint64_t fixed_stk = i8051_plan_args(np, fn->is_variadic, byval_sz, grp_words, p_regs, p_offs);
    out_mf->va_fixed_stack_bytes = (uint32_t)fixed_stk;

    /* Copy incoming ABI register args FIRST, then stack args, then multi_ret_vreg
     * and uninitialized promoted scalar slots so arg regs do not spuriously interfere. */
    for (uint32_t i = 0u; i < np; ++i) {
        if (p_regs[i] == MREG_NONE) continue;
        MVReg dst = ctx.val_vreg[fn->params[first_p + i].val_id];
        out_mf->vregs.data[dst].hint_preg = p_regs[i];
        emit(&ctx, minst_make_2(MI_COPY, 2u, 0u, mop_vreg_def(dst), mop_preg_use(p_regs[i])));
    }
    for (uint32_t i = 0u; i < np; ++i) {
        if (p_regs[i] != MREG_NONE) continue;
        MVReg dst = ctx.val_vreg[fn->params[first_p + i].val_id];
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

    if (is_multi_ret && fn->param_count > 0u && !ctx.multi_ret_promoted) {
        uint32_t sz = fn->cabi_ret.agg_size ? (uint32_t)((fn->cabi_ret.agg_size + 1u) & ~(uint64_t)1u) : 4u;
        uint32_t sid = mfunc_add_slot(out_mf, sz, 2u, false);
        ctx.multi_ret_vreg = ctx.val_vreg[fn->params[0].val_id];
        emit(&ctx, minst_make_2(MI_FRAME_ADDR, 2u, 0u, mop_vreg_def(ctx.multi_ret_vreg), mop_slot(sid)));
    }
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
    free(ctx.inst_synth);
    free(ctx.promo_slots);
    free(ctx.alloca_slot);
    pir_isel_free_func_maps(&maps);
    return ctx.ok;
}
