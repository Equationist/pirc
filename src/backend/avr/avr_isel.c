/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * AVR 8-bit / 16-bit-pair (ATmega1280, avr-unknown-elf) Instruction Selection (LIR -> MIR).
 *
 * All LIR values after soft-float + i64 + i32 legalization are i8, i16, or ptr (16-bit).
 * Each GP vreg holds a 16-bit AVR register pair r(2p):r(2p+1).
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
    AVR_SYNTH_NONE = 0,
    AVR_SYNTH_CMP,
    AVR_SYNTH_FSHR16I,
    AVR_SYNTH_ADD_CY,
    AVR_SYNTH_PROMO_LOAD,
    AVR_SYNTH_PROMO_STORE
} AvrSynthKind;

typedef struct {
    AvrSynthKind kind;
    PirOperand   op0;
    PirOperand   op1;
    PirOperand   op2;
    MCond        cc;
    uint16_t     imm;
    uint8_t      width;
    bool         is_sub;
    uint32_t     promo_id;
} AvrSynthInfo;

typedef struct {
    MVReg   vreg;
    uint8_t width;
    bool    init_in_entry;
} AvrPromoSlot;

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

    /* Hidden multi-reg return buffer vreg (for PIR_CABI_RET_MULTI_REG). */
    MVReg     multi_ret_vreg;
    bool      multi_ret_promoted;
    MVReg     multi_ret_pregs[4];

    /* O(N) fusion & value-use metadata */
    PirInstId    *val_def_inst;
    uint32_t     *val_def_blk;
    uint32_t     *val_uses;
    uint8_t      *inst_fused;
    uint8_t      *is_fusion_root;
    uint8_t      *ro_pinned_val;
    uint8_t      *load_signed_ext;
    AvrSynthInfo *inst_synth;
    AvrPromoSlot *promo_slots;
    uint32_t      promo_count;
} AvrISelCtx;

static uint8_t avr_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_I8) return 1u;
    return 2u;
}

static bool avr_try_eval_const16(const AvrISelCtx *c, const PirOperand *op, uint16_t *out_val);

static void emit(AvrISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(AvrISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 2u);
}

static void emit_li(AvrISelCtx *c, MVReg dst, uint16_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_AVR_LI, 2u, loc, mop_vreg_def(dst), mop_imm((int64_t)val)));
}

static void emit_copy(AvrISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_zext8(AvrISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_AVR_ZEXT8, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_sext8(AvrISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_AVR_SEXT8, 2u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls) {
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_func = sm.is_func; *out_is_tls = sm.is_tls;
}

static void emit_sym_addr(AvrISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit(c, minst_make_2(MI_AVR_SYM_ADDR, 2u, loc,
            mop_vreg_def(t), mop_sym(name, 0, true, is_tls, false)));
        emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
            mop_vreg_def(dst), mop_vreg_use(t), mop_imm((int64_t)(int16_t)offset)));
        return;
    }
    emit(c, minst_make_2(MI_AVR_SYM_ADDR, 2u, loc,
        mop_vreg_def(dst), mop_sym(name, is_func ? 0 : offset, is_func, is_tls, false)));
}

static void mat_op_into(AvrISelCtx *c, MVReg dst, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            emit_copy(c, dst, c->val_vreg[op->u.val], loc);
            return;
        case PIR_OPER_IMM_INT:
            emit_li(c, dst, pir_isel_eval_imm_u16(op), loc);
            return;
        case PIR_OPER_IMM_FLOAT:
            emit_li(c, dst, (uint16_t)(op->u.imm_float.bits & 0xFFFFu), loc);
            return;
        case PIR_OPER_SYM:
            emit_sym_addr(c, dst, op->u.sym.name, op->u.sym.offset, loc);
            return;
        case PIR_OPER_UNDEF: {
            PirOperand z = pir_isel_undef_to_zero_op(op);
            mat_op_into(c, dst, &z, loc);
            return;
        }
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            emit_li(c, dst, 0u, loc);
            return;
    }
}

static MVReg mat_op(AvrISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, pir_isel_eval_imm_u16(op), loc);
            return r;
        }
        case PIR_OPER_IMM_FLOAT: {
            MVReg r = new_gp(c);
            emit_li(c, r, (uint16_t)(op->u.imm_float.bits & 0xFFFFu), loc);
            return r;
        }
        case PIR_OPER_SYM: {
            MVReg r = new_gp(c);
            emit_sym_addr(c, r, op->u.sym.name, op->u.sym.offset, loc);
            return r;
        }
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

static bool avr_is_progmem_ptr(const PirOperand *op) {
    return op->type.kind == PIR_TYPE_SCALAR &&
           op->type.u.scalar == PIR_SCALAR_PTR &&
           op->type.addrspace != 0u;
}

static MCond avr_swap_mcond(MCond cc) {
    switch (cc) {
        case MCOND_LT: return MCOND_GT;
        case MCOND_GT: return MCOND_LT;
        case MCOND_LE: return MCOND_GE;
        case MCOND_GE: return MCOND_LE;
        case MCOND_CC: return MCOND_HI;
        case MCOND_HI: return MCOND_CC;
        case MCOND_LS: return MCOND_CS;
        case MCOND_CS: return MCOND_LS;
        case MCOND_EQ: case MCOND_NE:
        case MCOND_MI: case MCOND_PL:
        case MCOND_VS: case MCOND_VC:
        case MCOND_P:  case MCOND_NP:
            return cc;
    }
    return cc;
}

static MCond avr_invert_mcond(MCond cc) {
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

static bool avr_can_fold_cmp_imm(const PirOperand *op, uint8_t w, MCond cc) {
    if (op->kind != PIR_OPER_IMM_INT) return false;
    uint16_t imm = pir_isel_eval_imm_u16(op);
    if (w == 1u) return true;
    if (imm == 0u) return true;
    if (cc == MCOND_HI || cc == MCOND_LS) return imm < 255u;
    if (cc == MCOND_GT || cc == MCOND_LE) {
        int16_t simm = (int16_t)imm;
        return simm >= -1 && simm < 255;
    }
    return imm <= 255u;
}

static bool avr_op_is_imm(const PirOperand *op, uint16_t val) {
    return op->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u16(op) == val;
}

static bool avr_same_op(const PirOperand *a, const PirOperand *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == PIR_OPER_VAL) return a->u.val == b->u.val;
    if (a->kind == PIR_OPER_IMM_INT) return pir_isel_eval_imm_u16(a) == pir_isel_eval_imm_u16(b);
    return false;
}

static const PirInst *avr_def_of(const AvrISelCtx *c, const PirOperand *op, PirOpcode expected) {
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return NULL;
    PirInstId iid = c->val_def_inst[op->u.val];
    if (iid == PIR_INVALID_ID) return NULL;
    const PirInst *d = &c->fn->insts.data[iid];
    if (d->op != expected) return NULL;
    if ((d->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) return NULL;
    return d;
}

static bool avr_match_sar15(const AvrISelCtx *c, const PirOperand *op, PirOperand *out_x) {
    const PirInst *d = avr_def_of(c, op, PIR_OP_SAR);
    if (!d || avr_val_width(d->ty) != 2u) return false;
    if (d->operands[1].kind == PIR_OPER_IMM_INT && (pir_isel_eval_imm_u16(&d->operands[1]) & 15u) == 15u) {
        *out_x = d->operands[0];
        return true;
    }
    return false;
}

static bool avr_match_and_imm(const AvrISelCtx *c, const PirOperand *op, uint8_t req_w,
                              uint16_t imm, PirOperand *out_x) {
    const PirInst *d = avr_def_of(c, op, PIR_OP_AND);
    if (!d || avr_val_width(d->ty) != req_w) return false;
    uint16_t mask = (req_w == 1u) ? 0xFFu : 0xFFFFu;
    if (d->operands[1].kind == PIR_OPER_IMM_INT && (pir_isel_eval_imm_u16(&d->operands[1]) & mask) == imm) {
        *out_x = d->operands[0];
        return true;
    }
    if (d->operands[0].kind == PIR_OPER_IMM_INT && (pir_isel_eval_imm_u16(&d->operands[0]) & mask) == imm) {
        *out_x = d->operands[1];
        return true;
    }
    return false;
}

static bool avr_match_sext32_cmp(const AvrISelCtx *c, const PirInst *inst,
                                 MCond *out_cc, uint8_t *out_w,
                                 PirOperand *out_a, PirOperand *out_b) {
    /* 1. cmp_ne/eq(and(X, 0x8000 / 0x80), 0) -> X <s 0 / X >=s 0. */
    if (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) {
        uint8_t cw = avr_val_width(inst->ty);
        uint16_t sbit = (cw == 1u) ? 0x80u : 0x8000u;
        for (uint32_t side = 0u; side < 2u; ++side) {
            if (!avr_op_is_imm(&inst->operands[1u - side], 0u)) continue;
            PirOperand x;
            if (avr_match_and_imm(c, &inst->operands[side], cw, sbit, &x)) {
                *out_cc = (inst->op == PIR_OP_CMP_NE) ? MCOND_LT : MCOND_GE;
                *out_w  = cw;
                *out_a  = x;
                *out_b  = inst->operands[1u - side];
                return true;
            }
            if (cw == 2u && avr_match_sar15(c, &inst->operands[side], &x)) {
                *out_cc = (inst->op == PIR_OP_CMP_EQ) ? MCOND_GE : MCOND_LT;
                *out_w  = 2u;
                *out_a  = x;
                *out_b  = inst->operands[1u - side];
                return true;
            }
        }
    }

    /* 2. cmp_lt_s/ge_s(sar(X,15), 0) -> X <s 0 / X >=s 0. */
    if ((inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_GE_S) &&
        avr_val_width(inst->ty) == 2u && avr_op_is_imm(&inst->operands[1], 0u)) {
        PirOperand x;
        if (avr_match_sar15(c, &inst->operands[0], &x)) {
            *out_cc = (inst->op == PIR_OP_CMP_LT_S) ? MCOND_LT : MCOND_GE;
            *out_w  = 2u;
            *out_a  = x;
            *out_b  = inst->operands[1];
            return true;
        }
    }

    /* 3. and.i8(cmp_eq(A,B), cmp_eq(sar(A,15), sar(B,15))) -> cmp_eq(A, B). */
    if (inst->op == PIR_OP_AND && avr_val_width(inst->ty) == 1u) {
        for (uint32_t side = 0u; side < 2u; ++side) {
            const PirInst *c_lo = avr_def_of(c, &inst->operands[side], PIR_OP_CMP_EQ);
            const PirInst *c_hi = avr_def_of(c, &inst->operands[1u - side], PIR_OP_CMP_EQ);
            if (!c_lo || !c_hi || avr_val_width(c_lo->ty) != 2u || avr_val_width(c_hi->ty) != 2u) continue;
            PirOperand a_hi, b_hi;
            if (!avr_match_sar15(c, &c_hi->operands[0], &a_hi)) continue;
            if (!avr_match_sar15(c, &c_hi->operands[1], &b_hi)) continue;
            if ((avr_same_op(&c_lo->operands[0], &a_hi) && avr_same_op(&c_lo->operands[1], &b_hi)) ||
                (avr_same_op(&c_lo->operands[0], &b_hi) && avr_same_op(&c_lo->operands[1], &a_hi))) {
                *out_cc = MCOND_EQ;
                *out_w  = 2u;
                *out_a  = a_hi;
                *out_b  = b_hi;
                return true;
            }
        }
    }

    /* 4. or.i8(...) patterns for 32-bit sext comparisons. */
    if (inst->op == PIR_OP_OR && avr_val_width(inst->ty) == 1u) {
        for (uint32_t side = 0u; side < 2u; ++side) {
            const PirInst *c_gt = avr_def_of(c, &inst->operands[side], PIR_OP_CMP_GT_S);
            const PirInst *c_eq = avr_def_of(c, &inst->operands[1u - side], PIR_OP_CMP_EQ);
            if (!c_gt || !c_eq || avr_val_width(c_gt->ty) != 2u || avr_val_width(c_eq->ty) != 2u) continue;
            PirOperand a1, a2;
            if (avr_op_is_imm(&c_gt->operands[1], 0u) && avr_op_is_imm(&c_eq->operands[1], 0u) &&
                avr_match_sar15(c, &c_gt->operands[0], &a1) &&
                avr_match_sar15(c, &c_eq->operands[0], &a2) && avr_same_op(&a1, &a2)) {
                *out_cc = MCOND_GE;
                *out_w  = 2u;
                *out_a  = a1;
                *out_b  = c_gt->operands[1];
                return true;
            }
        }
        for (uint32_t side = 0u; side < 2u; ++side) {
            const PirInst *c_lo = avr_def_of(c, &inst->operands[side], PIR_OP_CMP_NE);
            const PirInst *c_hi = avr_def_of(c, &inst->operands[1u - side], PIR_OP_CMP_NE);
            if (!c_lo || !c_hi || avr_val_width(c_lo->ty) != 2u || avr_val_width(c_hi->ty) != 2u) continue;
            PirOperand a_hi, b_hi;
            if (!avr_match_sar15(c, &c_hi->operands[0], &a_hi)) continue;
            if (!avr_match_sar15(c, &c_hi->operands[1], &b_hi)) continue;
            if ((avr_same_op(&c_lo->operands[0], &a_hi) && avr_same_op(&c_lo->operands[1], &b_hi)) ||
                (avr_same_op(&c_lo->operands[0], &b_hi) && avr_same_op(&c_lo->operands[1], &a_hi))) {
                *out_cc = MCOND_NE;
                *out_w  = 2u;
                *out_a  = a_hi;
                *out_b  = b_hi;
                return true;
            }
        }
        for (uint32_t side = 0u; side < 2u; ++side) {
            const PirInst *c_hi = NULL;
            bool hi_is_lt = false;
            if ((c_hi = avr_def_of(c, &inst->operands[side], PIR_OP_CMP_LT_S)) != NULL) {
                hi_is_lt = true;
            } else if ((c_hi = avr_def_of(c, &inst->operands[side], PIR_OP_CMP_GT_S)) != NULL) {
                hi_is_lt = false;
            } else {
                continue;
            }
            if (avr_val_width(c_hi->ty) != 2u) continue;
            const PirInst *and_i = avr_def_of(c, &inst->operands[1u - side], PIR_OP_AND);
            if (!and_i) continue;

            PirOperand a_op, b_op;
            bool a_is_sar = avr_match_sar15(c, &c_hi->operands[0], &a_op);
            bool b_is_sar = avr_match_sar15(c, &c_hi->operands[1], &b_op);
            if (!a_is_sar && !b_is_sar) continue;

            for (uint32_t aside = 0u; aside < 2u; ++aside) {
                const PirInst *c_eq = avr_def_of(c, &and_i->operands[aside], PIR_OP_CMP_EQ);
                if (!c_eq || avr_val_width(c_eq->ty) != 2u) continue;
                bool eq_matches =
                    (avr_same_op(&c_eq->operands[0], &c_hi->operands[0]) &&
                     avr_same_op(&c_eq->operands[1], &c_hi->operands[1])) ||
                    (avr_same_op(&c_eq->operands[0], &c_hi->operands[1]) &&
                     avr_same_op(&c_eq->operands[1], &c_hi->operands[0]));
                if (!eq_matches) continue;

                const PirOperand *lo_ref = &and_i->operands[1u - aside];
                if (lo_ref->kind != PIR_OPER_VAL) continue;
                PirInstId liid = c->val_def_inst[lo_ref->u.val];
                if (liid == PIR_INVALID_ID) continue;
                const PirInst *c_lo = &c->fn->insts.data[liid];
                if (c_lo->op < PIR_OP_CMP_LT_U || c_lo->op > PIR_OP_CMP_GE_U ||
                    avr_val_width(c_lo->ty) != 2u) continue;

                PirOperand eff_a = a_op, eff_b = b_op;
                if (!a_is_sar) {
                    if (c_hi->operands[0].kind != PIR_OPER_IMM_INT) continue;
                    uint16_t hi_imm = pir_isel_eval_imm_u16(&c_hi->operands[0]);
                    if (hi_imm != 0u && hi_imm != 0xFFFFu) continue;
                    if (avr_same_op(&c_lo->operands[1], &b_op) && c_lo->operands[0].kind == PIR_OPER_IMM_INT) {
                        uint16_t lo_imm = pir_isel_eval_imm_u16(&c_lo->operands[0]);
                        if (((lo_imm & 0x8000u) ? 0xFFFFu : 0u) != hi_imm) continue;
                        eff_a = c_lo->operands[0];
                    } else if (avr_same_op(&c_lo->operands[0], &b_op) && c_lo->operands[1].kind == PIR_OPER_IMM_INT) {
                        uint16_t lo_imm = pir_isel_eval_imm_u16(&c_lo->operands[1]);
                        if (((lo_imm & 0x8000u) ? 0xFFFFu : 0u) != hi_imm) continue;
                        eff_a = c_lo->operands[1];
                    } else continue;
                }
                if (!b_is_sar) {
                    if (c_hi->operands[1].kind != PIR_OPER_IMM_INT) continue;
                    uint16_t hi_imm = pir_isel_eval_imm_u16(&c_hi->operands[1]);
                    if (hi_imm != 0u && hi_imm != 0xFFFFu) continue;
                    if (avr_same_op(&c_lo->operands[0], &a_op) && c_lo->operands[1].kind == PIR_OPER_IMM_INT) {
                        uint16_t lo_imm = pir_isel_eval_imm_u16(&c_lo->operands[1]);
                        if (((lo_imm & 0x8000u) ? 0xFFFFu : 0u) != hi_imm) continue;
                        eff_b = c_lo->operands[1];
                    } else if (avr_same_op(&c_lo->operands[1], &a_op) && c_lo->operands[0].kind == PIR_OPER_IMM_INT) {
                        uint16_t lo_imm = pir_isel_eval_imm_u16(&c_lo->operands[0]);
                        if (((lo_imm & 0x8000u) ? 0xFFFFu : 0u) != hi_imm) continue;
                        eff_b = c_lo->operands[0];
                    } else continue;
                }

                MCond lo_cc = pir_isel_icmp_to_mcond(c_lo->op);
                if (avr_same_op(&c_lo->operands[0], &eff_a) && avr_same_op(&c_lo->operands[1], &eff_b)) {
                    /* direct */
                } else if (avr_same_op(&c_lo->operands[0], &eff_b) && avr_same_op(&c_lo->operands[1], &eff_a)) {
                    lo_cc = avr_swap_mcond(lo_cc);
                } else {
                    continue;
                }

                if (hi_is_lt && (lo_cc == MCOND_CC || lo_cc == MCOND_LS)) {
                    *out_cc = (lo_cc == MCOND_CC) ? MCOND_LT : MCOND_LE;
                    *out_w  = 2u;
                    *out_a  = eff_a;
                    *out_b  = eff_b;
                    return true;
                }
                if (!hi_is_lt && (lo_cc == MCOND_HI || lo_cc == MCOND_CS)) {
                    *out_cc = (lo_cc == MCOND_HI) ? MCOND_GT : MCOND_GE;
                    *out_w  = 2u;
                    *out_a  = eff_a;
                    *out_b  = eff_b;
                    return true;
                }
            }
        }
    }
    return false;
}

static bool avr_inst_is_pure(const PirInst *inst) {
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
    PirInstId  chain_insts[5];
    uint8_t    chain_len;
    bool       is_multi_ret;
    bool       escaped;
    uint8_t    n_fields;
    uint8_t    f_off[16];
    uint8_t    f_w[16];
    uint32_t   f_promo_id[16];
} AvrPromoCand;

static void avr_promote_allocas(AvrISelCtx *c) {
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
    AvrPromoCand *cands = (AvrPromoCand *)calloc(max_cands, sizeof(AvrPromoCand));
    int32_t *val_cand = (int32_t *)malloc(((size_t)nv + 1u) * sizeof(int32_t));
    int16_t *val_off  = (int16_t *)calloc((size_t)nv + 1u, sizeof(int16_t));
    uint8_t *inst_is_chain = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    if (!cands || !val_cand || !val_off || !inst_is_chain) abort();
    for (uint32_t v = 0u; v <= nv; ++v) val_cand[v] = -1;

    uint32_t nc = 0u;
    bool is_mr = (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && fn->param_count >= 1u &&
                  fn->cabi_ret.reg_count >= 1u && fn->cabi_ret.reg_count <= 4u);
    if (is_mr) {
        PirValueId mrv = fn->params[0].val_id;
        AvrPromoCand *cd = &cands[nc];
        cd->base_val = mrv;
        cd->is_multi_ret = true;
        uint32_t nregs = fn->cabi_ret.reg_count;
        for (uint32_t k = 0u; k < nregs; ++k) {
            uint64_t byte_off = (uint64_t)k * 2u;
            uint8_t lw = (fn->cabi_ret.agg_size > 0u && byte_off + 1u == fn->cabi_ret.agg_size) ? 1u : 2u;
            cd->f_off[cd->n_fields] = (uint8_t)byte_off;
            cd->f_w[cd->n_fields]   = lw;
            cd->n_fields++;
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
            if (ins->op != PIR_OP_ALLOCA_PTR || ins->results[0] == PIR_INVALID_ID) continue;
            if (ins->imm_u64 > 64u) continue;
            PirValueId rv = ins->results[0];
            AvrPromoCand *cd = &cands[nc];
            cd->base_val = rv;
            cd->chain_insts[0] = iid;
            cd->chain_len = 1u;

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
                    if ((uint16_t)(~k_add) == k_and) {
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

    bool pchanged = true;
    while (pchanged) {
        pchanged = false;
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op != PIR_OP_PTR_ADD || ins->results[0] == PIR_INVALID_ID) continue;
                if (val_cand[ins->results[0]] >= 0) continue;
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[1].kind == PIR_OPER_IMM_INT &&
                    !avr_is_progmem_ptr(&ins->operands[0])) {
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

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (inst_is_chain[iid]) continue;
            if (ins->op == PIR_OP_ASSUME || ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) {
                continue;
            }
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
                if (!avr_is_progmem_ptr(pop) && pop->kind == PIR_OPER_VAL) {
                    int32_t ci = val_cand[pop->u.val];
                    if (ci >= 0) {
                        AvrPromoCand *cd = &cands[ci];
                        uint8_t off = (uint8_t)val_off[pop->u.val];
                        uint8_t w = avr_val_width(ins->ty);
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
                            if (cd->is_multi_ret || cd->n_fields >= 16u) {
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
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL) {
                    int32_t ci = val_cand[ins->operands[k].u.val];
                    if (ci >= 0) cands[ci].escaped = true;
                }
            }
        }
    }

    uint32_t total_fields = 0u;
    for (uint32_t ci = 0u; ci < nc; ++ci) {
        if (!cands[ci].escaped && cands[ci].n_fields > 0u) total_fields += cands[ci].n_fields;
    }
    if (total_fields > 0u) {
        c->promo_slots = (AvrPromoSlot *)calloc(total_fields, sizeof(AvrPromoSlot));
        if (!c->promo_slots) abort();
        uint32_t mr_base_pair = (fn->cabi_ret.reg_count >= 3u) ? 9u : (13u - fn->cabi_ret.reg_count);
        for (uint32_t ci = 0u; ci < nc; ++ci) {
            AvrPromoCand *cd = &cands[ci];
            if (cd->escaped || cd->n_fields == 0u) continue;
            for (uint8_t f = 0u; f < cd->n_fields; ++f) {
                uint32_t pid = c->promo_count++;
                cd->f_promo_id[f] = pid;
                c->promo_slots[pid].vreg = new_gp(c);
                c->promo_slots[pid].width = cd->f_w[f];
                if (cd->is_multi_ret) {
                    c->mf->vregs.data[c->promo_slots[pid].vreg].hint_preg = AVR_PAIR(mr_base_pair + f);
                    c->multi_ret_pregs[f] = c->promo_slots[pid].vreg;
                }
            }
            if (cd->is_multi_ret) {
                c->multi_ret_promoted = true;
            } else {
                for (uint8_t k = 0u; k < cd->chain_len; ++k) {
                    c->inst_fused[cd->chain_insts[k]] = 1u;
                }
            }
        }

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
                uint8_t w = avr_val_width(ins->ty);
                AvrPromoCand *cd = &cands[ci];
                for (uint8_t f = 0u; f < cd->n_fields; ++f) {
                    if (cd->f_off[f] == off && cd->f_w[f] == w) {
                        c->inst_synth[iid].kind = (ins->op == PIR_OP_LOAD) ? AVR_SYNTH_PROMO_LOAD : AVR_SYNTH_PROMO_STORE;
                        c->inst_synth[iid].promo_id = cd->f_promo_id[f];
                        c->inst_synth[iid].width = w;
                        if (ins->op == PIR_OP_STORE) c->inst_synth[iid].op0 = ins->operands[0];
                        break;
                    }
                }
            }
        }

        uint8_t   *seen_load  = (uint8_t *)calloc(c->promo_count, sizeof(uint8_t));
        uint32_t  *store_cnt  = (uint32_t *)calloc(c->promo_count, sizeof(uint32_t));
        PirInstId *only_store = (PirInstId *)malloc(c->promo_count * sizeof(PirInstId));
        if (!seen_load || !store_cnt || !only_store) abort();
        for (uint32_t p = 0u; p < c->promo_count; ++p) only_store[p] = PIR_INVALID_ID;

        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                AvrSynthInfo *si = &c->inst_synth[iid];
                if (si->kind == AVR_SYNTH_PROMO_STORE) {
                    store_cnt[si->promo_id]++;
                    only_store[si->promo_id] = iid;
                }
            }
        }

        const PirBlock *b0 = &fn->blocks.data[0];
        for (uint32_t j = 0u; j < b0->insts.len; ++j) {
            PirInstId iid = b0->insts.data[j];
            AvrSynthInfo *si = &c->inst_synth[iid];
            if (si->kind == AVR_SYNTH_PROMO_LOAD) {
                seen_load[si->promo_id] = 1u;
            } else if (si->kind == AVR_SYNTH_PROMO_STORE) {
                if (!seen_load[si->promo_id]) c->promo_slots[si->promo_id].init_in_entry = true;
            }
        }

        /* Case A: read-only promoted slot stored ONCE in block 0 before any load with a VAL
         * dominating the function -> alias every non-sign-ext load directly to stored vreg! */
        uint8_t *ro_aliased = (uint8_t *)calloc(c->promo_count, sizeof(uint8_t));
        PirValueId *ro_src_val = (PirValueId *)malloc(c->promo_count * sizeof(PirValueId));
        if (!ro_aliased || !ro_src_val) abort();
        for (uint32_t p = 0u; p < c->promo_count; ++p) {
            ro_src_val[p] = PIR_INVALID_ID;
            if (store_cnt[p] != 1u || !c->promo_slots[p].init_in_entry) continue;
            if (c->multi_ret_promoted && p < fn->cabi_ret.reg_count) continue;
            PirInstId siid = only_store[p];
            const AvrSynthInfo *ssi = &c->inst_synth[siid];
            if (ssi->op0.kind != PIR_OPER_VAL) continue;
            PirValueId sv = ssi->op0.u.val;
            if (c->val_def_blk[sv] != UINT32_MAX) {
                if (c->val_def_blk[sv] != 0u) continue;
                PirInstId diid = c->val_def_inst[sv];
                if (diid == PIR_INVALID_ID || c->inst_fused[diid] ||
                    c->inst_synth[diid].kind == AVR_SYNTH_PROMO_LOAD) continue;
            }
            /* Skip if any load of this slot needs load_signed_ext (rare i8 case handled after Pass 2a). */
            if (c->promo_slots[p].width == 1u) continue;
            ro_aliased[p] = 1u;
            ro_src_val[p] = sv;
            c->inst_fused[siid] = 1u;
            c->inst_synth[siid].kind = AVR_SYNTH_NONE;
        }
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                AvrSynthInfo *si = &c->inst_synth[iid];
                if (si->kind == AVR_SYNTH_PROMO_LOAD && ro_aliased[si->promo_id]) {
                    PirValueId lres = fn->insts.data[iid].results[0];
                    if (lres != PIR_INVALID_ID) {
                        PirValueId sv = ro_src_val[si->promo_id];
                        c->val_vreg[lres] = c->val_vreg[sv];
                        c->ro_pinned_val[sv] = 1u;
                        c->inst_fused[iid] = 1u;
                        si->kind = AVR_SYNTH_NONE;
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

static void avr_analyze_fusion(AvrISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;

    c->val_def_inst    = (PirInstId *)malloc(((size_t)nv + 1u) * sizeof(PirInstId));
    c->val_def_blk     = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    c->val_uses        = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    c->inst_fused      = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->is_fusion_root  = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->ro_pinned_val   = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    c->load_signed_ext = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->inst_synth      = (AvrSynthInfo *)calloc((size_t)ni + 1u, sizeof(AvrSynthInfo));
    uint32_t *ptr_folded = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
    if (!c->val_def_inst || !c->val_def_blk || !c->val_uses ||
        !c->inst_fused || !c->is_fusion_root || !c->ro_pinned_val ||
        !c->load_signed_ext || !c->inst_synth || !ptr_folded) abort();

    for (uint32_t v = 0u; v <= nv; ++v) {
        c->val_def_inst[v] = PIR_INVALID_ID;
        c->val_def_blk[v]  = UINT32_MAX;
    }

    /* Pass 1: record def inst/block and value use counts in O(N). */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_ASSUME || inst->op == PIR_OP_DBG_DECLARE ||
                inst->op == PIR_OP_DBG_VALUE) {
                continue;
            }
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

    /* Pass 1.5: promote non-escaping scalar allocas (plain + over-aligned + multi-ret) to vregs. */
    avr_promote_allocas(c);

    /* Allocate stack slots ONLY for non-promoted ALLOCA_PTR instructions. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] != PIR_INVALID_ID) {
                uint64_t sz = ins->imm_u64 > 0u ? ins->imm_u64 : 1u;
                c->alloca_slot[iid] = mfunc_add_slot(c->mf, sz, 1u, false);
            }
        }
    }

    /* Pass 1.8: collapse 32-bit sext comparisons, sign-bit tests, and cmp_eq(cmp, 0). */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid] || c->inst_synth[iid].kind != AVR_SYNTH_NONE) continue;
            const PirInst *inst = &fn->insts.data[iid];
            MCond cc = MCOND_EQ;
            uint8_t cw = 2u;
            PirOperand op_a, op_b;
            if (avr_match_sext32_cmp(c, inst, &cc, &cw, &op_a, &op_b)) {
                c->inst_synth[iid].kind  = AVR_SYNTH_CMP;
                c->inst_synth[iid].cc    = cc;
                c->inst_synth[iid].width = cw;
                c->inst_synth[iid].op0   = op_a;
                c->inst_synth[iid].op1   = op_b;
                continue;
            }
            /* Match 16-bit funnel shift right: or.i16(shr.i16(a, k), shl.i16(b, 16-k)). */
            if (inst->op == PIR_OP_OR && avr_val_width(inst->ty) == 2u &&
                inst->operands[0].kind == PIR_OPER_VAL &&
                inst->operands[1].kind == PIR_OPER_VAL) {
                PirInstId d0 = c->val_def_inst[inst->operands[0].u.val];
                PirInstId d1 = c->val_def_inst[inst->operands[1].u.val];
                if (d0 != PIR_INVALID_ID && d1 != PIR_INVALID_ID &&
                    !c->inst_fused[d0] && !c->inst_fused[d1] &&
                    c->inst_synth[d0].kind == AVR_SYNTH_NONE &&
                    c->inst_synth[d1].kind == AVR_SYNTH_NONE) {
                    const PirInst *i0 = &fn->insts.data[d0];
                    const PirInst *i1 = &fn->insts.data[d1];
                    const PirInst *shr_i = NULL, *shl_i = NULL;
                    if (i0->op == PIR_OP_SHR && i1->op == PIR_OP_SHL) { shr_i = i0; shl_i = i1; }
                    else if (i0->op == PIR_OP_SHL && i1->op == PIR_OP_SHR) { shl_i = i0; shr_i = i1; }
                    if (shr_i && shl_i &&
                        avr_val_width(shr_i->ty) == 2u && avr_val_width(shl_i->ty) == 2u &&
                        (shr_i->flags & PIR_FLAG_TRAP) == 0u && (shl_i->flags & PIR_FLAG_TRAP) == 0u) {
                        uint16_t kr = 0u, kl = 0u;
                        if (avr_try_eval_const16(c, &shr_i->operands[1], &kr) &&
                            avr_try_eval_const16(c, &shl_i->operands[1], &kl)) {
                            kr &= 15u; kl &= 15u;
                            if (kr >= 1u && kr <= 15u && kr + kl == 16u) {
                                c->inst_synth[iid].kind = AVR_SYNTH_FSHR16I;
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
                avr_val_width(inst->ty) == 2u &&
                (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                bool is_sub = (inst->op == PIR_OP_SUB);
                for (uint32_t ci = 0u; ci < (is_sub ? 1u : 2u); ++ci) {
                    uint32_t cy_idx = is_sub ? 1u : (1u - ci);
                    if (inst->operands[cy_idx].kind != PIR_OPER_VAL) continue;
                    PirInstId zid = c->val_def_inst[inst->operands[cy_idx].u.val];
                    if (zid == PIR_INVALID_ID || c->inst_fused[zid] ||
                        c->inst_synth[zid].kind != AVR_SYNTH_NONE) continue;
                    const PirInst *zi = &fn->insts.data[zid];
                    if (zi->op != PIR_OP_ZEXT || zi->operand_count != 1u ||
                        zi->operands[0].kind != PIR_OPER_VAL ||
                        avr_val_width(zi->operands[0].type) != 1u) continue;
                    PirInstId cid = c->val_def_inst[zi->operands[0].u.val];
                    if (cid == PIR_INVALID_ID || c->inst_fused[cid] ||
                        c->inst_synth[cid].kind != AVR_SYNTH_NONE) continue;
                    const PirInst *cmpi = &fn->insts.data[cid];
                    if (cmpi->op == PIR_OP_CMP_LT_U && avr_val_width(cmpi->ty) == 2u) {
                        c->inst_synth[iid].kind   = AVR_SYNTH_ADD_CY;
                        c->inst_synth[iid].op0    = inst->operands[1u - cy_idx];
                        c->inst_synth[iid].op1    = cmpi->operands[0];
                        c->inst_synth[iid].op2    = cmpi->operands[1];
                        c->inst_synth[iid].is_sub = is_sub;
                        break;
                    }
                }
                if (c->inst_synth[iid].kind == AVR_SYNTH_ADD_CY) continue;
            }
            if ((inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) &&
                avr_val_width(inst->ty) == 1u &&
                inst->operands[0].kind == PIR_OPER_VAL &&
                avr_op_is_imm(&inst->operands[1], 0u)) {
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_uses[cv] == 1u && !c->inst_fused[ciid]) {
                    if (c->inst_synth[ciid].kind == AVR_SYNTH_CMP) {
                        AvrSynthInfo sc = c->inst_synth[ciid];
                        c->inst_synth[iid].kind  = AVR_SYNTH_CMP;
                        c->inst_synth[iid].cc    = (inst->op == PIR_OP_CMP_EQ) ? avr_invert_mcond(sc.cc) : sc.cc;
                        c->inst_synth[iid].width = sc.width;
                        c->inst_synth[iid].op0   = sc.op0;
                        c->inst_synth[iid].op1   = sc.op1;
                        continue;
                    }
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                        MCond c0 = pir_isel_icmp_to_mcond(cmp->op);
                        c->inst_synth[iid].kind  = AVR_SYNTH_CMP;
                        c->inst_synth[iid].cc    = (inst->op == PIR_OP_CMP_EQ) ? avr_invert_mcond(c0) : c0;
                        c->inst_synth[iid].width = avr_val_width(cmp->ty);
                        c->inst_synth[iid].op0   = cmp->operands[0];
                        c->inst_synth[iid].op1   = cmp->operands[1];
                        continue;
                    }
                }
            }
        }
    }

    /* Pass 2a: single-use SEXT(LOAD i8) -> signed MI_AVR_LD / MI_LOAD_SLOT. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_SEXT && inst->operand_count == 1u &&
                inst->operands[0].kind == PIR_OPER_VAL &&
                avr_val_width(inst->operands[0].type) == 1u) {
                PirValueId lv = inst->operands[0].u.val;
                PirInstId liid = c->val_def_inst[lv];
                if (liid != PIR_INVALID_ID && c->val_uses[lv] == 1u &&
                    fn->insts.data[liid].op == PIR_OP_LOAD &&
                    avr_val_width(fn->insts.data[liid].ty) == 1u) {
                    c->load_signed_ext[liid] = 1u;
                }
            }
        }
    }

    /* Pass 2b: non-PROGMEM ALLOCA_PTR/PTR_ADD address folding and CMP_* + BR fusion. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];

            if ((inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) &&
                c->inst_synth[iid].kind == AVR_SYNTH_NONE) {
                const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                if (!avr_is_progmem_ptr(pop) && pop->kind == PIR_OPER_VAL) {
                    uint8_t w = avr_val_width(inst->ty);
                    PirInstId piid = c->val_def_inst[pop->u.val];
                    if (piid != PIR_INVALID_ID && !c->inst_fused[piid]) {
                        const PirInst *pi = &fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[piid] != UINT32_MAX) {
                            ptr_folded[piid]++;
                        } else if (pi->op == PIR_OP_PTR_ADD &&
                                   pi->operands[0].kind == PIR_OPER_VAL &&
                                   pi->operands[1].kind == PIR_OPER_IMM_INT &&
                                   !avr_is_progmem_ptr(&pi->operands[0])) {
                            int16_t simm = (int16_t)pir_isel_eval_imm_u16(&pi->operands[1]);
                            PirInstId biid = c->val_def_inst[pi->operands[0].u.val];
                            bool base_is_alloca = (biid != PIR_INVALID_ID &&
                                                   fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                                   c->alloca_slot &&
                                                   c->alloca_slot[biid] != UINT32_MAX);
                            if (base_is_alloca && simm >= 0 && simm <= 8192) {
                                ptr_folded[piid]++;
                            } else if (simm >= 0 && simm <= (int16_t)(63 - (int)(w - 1u))) {
                                ptr_folded[piid]++;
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
                    if (c->inst_synth[ciid].kind == AVR_SYNTH_CMP ||
                        (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U)) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }
        }
    }

    /* Pass 2c: suppress PTR_ADD & ALLOCA_PTR whose every use folded into LOAD/STORE. */
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (c->inst_fused[iid]) continue;
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_PTR_ADD && inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
            if (inst->operands[0].kind == PIR_OPER_VAL &&
                inst->operands[1].kind == PIR_OPER_IMM_INT &&
                !avr_is_progmem_ptr(&inst->operands[0])) {
                int16_t simm = (int16_t)pir_isel_eval_imm_u16(&inst->operands[1]);
                PirInstId biid = c->val_def_inst[inst->operands[0].u.val];
                if (biid != PIR_INVALID_ID && fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                    simm >= 0 && simm <= 8192) {
                    ptr_folded[biid]++;
                }
            }
        }
    }
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (c->inst_fused[iid]) continue;
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_ALLOCA_PTR && inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
        }
    }

    /* Pass 2d: pure dead-code sweep after synthetic comparison rewrites. */
    uint32_t *rem_uses = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    if (!rem_uses) abort();
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            const AvrSynthInfo *si = &c->inst_synth[iid];
            if (si->kind == AVR_SYNTH_PROMO_STORE) {
                if (si->op0.kind == PIR_OPER_VAL && si->op0.u.val < nv) rem_uses[si->op0.u.val]++;
            } else if (si->kind == AVR_SYNTH_CMP || si->kind == AVR_SYNTH_FSHR16I) {
                if (si->op0.kind == PIR_OPER_VAL && si->op0.u.val < nv) rem_uses[si->op0.u.val]++;
                if (si->op1.kind == PIR_OPER_VAL && si->op1.u.val < nv) rem_uses[si->op1.u.val]++;
            } else if (si->kind == AVR_SYNTH_ADD_CY) {
                if (si->op0.kind == PIR_OPER_VAL && si->op0.u.val < nv) rem_uses[si->op0.u.val]++;
                if (si->op1.kind == PIR_OPER_VAL && si->op1.u.val < nv) rem_uses[si->op1.u.val]++;
                if (si->op2.kind == PIR_OPER_VAL && si->op2.u.val < nv) rem_uses[si->op2.u.val]++;
            } else if (si->kind == AVR_SYNTH_PROMO_LOAD) {
                /* no PIR operand uses */
            } else if (c->is_fusion_root[iid] && inst->op == PIR_OP_BR) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                const AvrSynthInfo *csi = &c->inst_synth[ciid];
                if (csi->kind == AVR_SYNTH_CMP) {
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
    for (uint32_t v = 0u; v < nv; ++v) {
        if (c->ro_pinned_val[v]) rem_uses[v]++;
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
                const AvrSynthInfo *si = &c->inst_synth[iid];
                if (si->kind == AVR_SYNTH_PROMO_STORE || si->kind == AVR_SYNTH_PROMO_LOAD) continue;
                if (si->kind == AVR_SYNTH_NONE && !avr_inst_is_pure(inst)) continue;
                if (inst->results[0] == PIR_INVALID_ID || inst->results[1] != PIR_INVALID_ID) continue;
                if (rem_uses[inst->results[0]] != 0u) continue;
                c->inst_fused[iid] = 1u;
                dce_changed = true;
                if (si->kind == AVR_SYNTH_CMP || si->kind == AVR_SYNTH_FSHR16I) {
                    if (si->op0.kind == PIR_OPER_VAL && rem_uses[si->op0.u.val] > 0u) rem_uses[si->op0.u.val]--;
                    if (si->op1.kind == PIR_OPER_VAL && rem_uses[si->op1.u.val] > 0u) rem_uses[si->op1.u.val]--;
                } else if (si->kind == AVR_SYNTH_ADD_CY) {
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

    /* Pass 2e (Case B): intra-block zero-copy aliasing for promoted loads whose result is
     * only used within the same basic block before any store to the same promoted slot. */
    if (c->promo_count > 0u) {
        uint32_t *val_use_blk   = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
        uint32_t *val_max_idx   = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
        uint8_t  *val_fused_use = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        if (!val_use_blk || !val_max_idx || !val_fused_use) abort();
        for (uint32_t v = 0u; v <= nv; ++v) val_use_blk[v] = UINT32_MAX;

        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *inst = &fn->insts.data[iid];
                if (inst->op == PIR_OP_ASSUME || inst->op == PIR_OP_DBG_DECLARE ||
                    inst->op == PIR_OP_DBG_VALUE) continue;
                bool is_f = (c->inst_fused[iid] != 0u);
                const AvrSynthInfo *si = &c->inst_synth[iid];
                if (si->kind == AVR_SYNTH_CMP || si->kind == AVR_SYNTH_PROMO_STORE) {
                    const PirOperand *sops[2] = { &si->op0, &si->op1 };
                    uint32_t ns = (si->kind == AVR_SYNTH_CMP) ? 2u : 1u;
                    for (uint32_t s = 0u; s < ns; ++s) {
                        if (sops[s]->kind == PIR_OPER_VAL && sops[s]->u.val < nv) {
                            PirValueId uv = sops[s]->u.val;
                            if (val_use_blk[uv] == UINT32_MAX) val_use_blk[uv] = b;
                            else if (val_use_blk[uv] != b)     val_use_blk[uv] = UINT32_MAX - 1u;
                            if (j > val_max_idx[uv]) val_max_idx[uv] = j;
                            if (is_f) val_fused_use[uv] = 1u;
                        }
                    }
                }
                if (c->is_fusion_root[iid] && inst->op == PIR_OP_BR &&
                    inst->operands[0].kind == PIR_OPER_VAL) {
                    PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                    if (ciid != PIR_INVALID_ID) {
                        const AvrSynthInfo *csi = &c->inst_synth[ciid];
                        if (csi->kind == AVR_SYNTH_CMP) {
                            const PirOperand *sops[2] = { &csi->op0, &csi->op1 };
                            for (uint32_t s = 0u; s < 2u; ++s) {
                                if (sops[s]->kind == PIR_OPER_VAL && sops[s]->u.val < nv) {
                                    PirValueId uv = sops[s]->u.val;
                                    if (val_use_blk[uv] == UINT32_MAX) val_use_blk[uv] = b;
                                    else if (val_use_blk[uv] != b)     val_use_blk[uv] = UINT32_MAX - 1u;
                                    if (j > val_max_idx[uv]) val_max_idx[uv] = j;
                                }
                            }
                        } else {
                            const PirInst *cmp = &fn->insts.data[ciid];
                            for (uint32_t k = 0u; k < cmp->operand_count; ++k) {
                                if (cmp->operands[k].kind == PIR_OPER_VAL && cmp->operands[k].u.val < nv) {
                                    PirValueId uv = cmp->operands[k].u.val;
                                    if (val_use_blk[uv] == UINT32_MAX) val_use_blk[uv] = b;
                                    else if (val_use_blk[uv] != b)     val_use_blk[uv] = UINT32_MAX - 1u;
                                    if (j > val_max_idx[uv]) val_max_idx[uv] = j;
                                }
                            }
                        }
                    }
                }
                for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                    if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                        PirValueId uv = inst->operands[k].u.val;
                        if (val_use_blk[uv] == UINT32_MAX) val_use_blk[uv] = b;
                        else if (val_use_blk[uv] != b)     val_use_blk[uv] = UINT32_MAX - 1u;
                        if (j > val_max_idx[uv]) val_max_idx[uv] = j;
                        if (is_f) val_fused_use[uv] = 1u;
                    }
                }
                uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                            : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
                for (uint32_t t = 0u; t < nt; ++t) {
                    for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                        if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                            inst->targets[t].args[a].u.val < nv) {
                            PirValueId uv = inst->targets[t].args[a].u.val;
                            if (val_use_blk[uv] == UINT32_MAX) val_use_blk[uv] = b;
                            else if (val_use_blk[uv] != b)     val_use_blk[uv] = UINT32_MAX - 1u;
                            if (j > val_max_idx[uv]) val_max_idx[uv] = j;
                        }
                    }
                }
                for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                    const PirBranchTarget *bt = &inst->switch_cases[k].target;
                    for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                        if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                            PirValueId uv = bt->args[a].u.val;
                            if (val_use_blk[uv] == UINT32_MAX) val_use_blk[uv] = b;
                            else if (val_use_blk[uv] != b)     val_use_blk[uv] = UINT32_MAX - 1u;
                            if (j > val_max_idx[uv]) val_max_idx[uv] = j;
                        }
                    }
                }
            }
        }

        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                if (c->inst_fused[iid] || c->inst_synth[iid].kind != AVR_SYNTH_PROMO_LOAD) continue;
                if (c->load_signed_ext[iid]) continue;
                PirValueId lres = fn->insts.data[iid].results[0];
                if (lres == PIR_INVALID_ID || c->ro_pinned_val[lres] || val_use_blk[lres] != b) continue;
                uint32_t pid = c->inst_synth[iid].promo_id;
                uint32_t lim = val_fused_use[lres] ? blk->insts.len : val_max_idx[lres];
                bool clobbered = false;
                for (uint32_t m = j + 1u; m < lim; ++m) {
                    PirInstId miid = blk->insts.data[m];
                    if (!c->inst_fused[miid] &&
                        c->inst_synth[miid].kind == AVR_SYNTH_PROMO_STORE &&
                        c->inst_synth[miid].promo_id == pid) {
                        clobbered = true;
                        break;
                    }
                }
                if (!clobbered) {
                    c->val_vreg[lres] = c->promo_slots[pid].vreg;
                    c->inst_fused[iid] = 1u;
                    c->inst_synth[iid].kind = AVR_SYNTH_NONE;
                }
            }
        }
        free(val_use_blk);
        free(val_max_idx);
        free(val_fused_use);
    }
}

static void avr_free_fusion(AvrISelCtx *c) {
    free(c->val_def_inst);
    free(c->val_def_blk);
    free(c->val_uses);
    free(c->inst_fused);
    free(c->is_fusion_root);
    free(c->ro_pinned_val);
    free(c->load_signed_ext);
    free(c->inst_synth);
    free(c->promo_slots);
}

/* Emit trap if cond_reg != 0 (width 1) by branching around a synthetic trap block. */
static void emit_trap_if_nz(AvrISelCtx *c, MVReg cond_i8, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_2(MI_AVR_BR_NZ, 1u, loc, mop_vreg_use(cond_i8), mop_block(trap_mb)));

    emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(cont_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));

    c->cur_mblk = cont_mb;
}

/* Emit trap if (lhs <cond> imm) is true. */
static void emit_trap_if_cmp_imm(AvrISelCtx *c, uint8_t w, MCond cc, MVReg lhs, uint16_t imm, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_4(MI_AVR_BR_CMP, w, loc,
        mop_vreg_use(lhs), mop_imm((int64_t)imm), mop_cond(cc), mop_block(trap_mb)));

    emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(cont_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));

    c->cur_mblk = cont_mb;
}

/* Emit trap if (lhs <cond> rhs) is true. */
static void emit_trap_if_cmp(AvrISelCtx *c, uint8_t w, MCond cc, MVReg lhs, MVReg rhs, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_4(MI_AVR_BR_CMP, w, loc,
        mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(trap_mb)));

    emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(cont_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));

    c->cur_mblk = cont_mb;
}

/* =========================================================================
 * AVR Argument Placement Planner (Shared by Entry Params & Call Sites)
 * ========================================================================= */

typedef struct {
    MPReg   preg;   /* AVR_PAIR(4..12) if in register, else MREG_NONE */
    int64_t soff;   /* Non-negative byte offset on stack if on stack, else -1 */
} AvrArgLoc;

static uint64_t avr_plan_args(uint32_t n, bool is_variadic,
                              const uint8_t *arg_w,
                              const uint8_t *group_words, const bool *force_stack,
                              AvrArgLoc *locs) {
    uint64_t stk_off = 0u;
    if (is_variadic) {
        /* AVR C ABI: ALL arguments (fixed + variadic) pass on stack (1-byte stack align). */
        for (uint32_t i = 0u; i < n; ++i) {
            locs[i].preg = MREG_NONE;
            locs[i].soff = (int64_t)stk_off;
            stk_off += (arg_w && arg_w[i] > 0u) ? (uint64_t)arg_w[i] : 2u;
        }
        return stk_off;
    }

    uint32_t next_reg = 26u; /* Pairs allocated top-down from r24:r25 down to r8:r9 */
    for (uint32_t i = 0u; i < n; ) {
        uint32_t gw = (group_words && group_words[i] >= 2u && i + group_words[i] <= n)
                      ? (uint32_t)group_words[i] : 1u;
        bool fstk = (force_stack && force_stack[i]);
        if (!fstk && next_reg >= 8u + 2u * gw) {
            uint32_t base_reg = next_reg - 2u * gw;
            next_reg = base_reg;
            for (uint32_t k = 0u; k < gw; ++k) {
                locs[i + k].preg = AVR_PAIR((base_reg / 2u) + k);
                locs[i + k].soff = -1;
            }
        } else {
            next_reg = 8u; /* Once spilled to stack, all remaining args pass on stack */
            for (uint32_t k = 0u; k < gw; ++k) {
                locs[i + k].preg = MREG_NONE;
                locs[i + k].soff = (int64_t)stk_off;
                stk_off += (arg_w && arg_w[i + k] > 0u) ? (uint64_t)arg_w[i + k] : 2u;
            }
        }
        i += gw;
    }
    return stk_off;
}

/* =========================================================================
 * Block-Parameter Parallel Copies & Edge Splitting
 * ========================================================================= */

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((AvrISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(AvrISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

static uint32_t resolve_edge_target(AvrISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                        c->val_vreg, bt, MI_AVR_JMP, loc, mat_op_cb, c);
}

/* =========================================================================
 * Calls (Direct, Indirect, Multi-Reg Returns, Variadic Stack Args)
 * ========================================================================= */

static void isel_call(AvrISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_ind                       = csig.is_ind;
    PirCabiRetInfo cabi_ret           = csig.cabi_ret;
    bool is_variadic                  = csig.is_variadic;
    const PirParamDecl *callee_params = csig.params;
    uint32_t callee_param_count       = csig.param_count;

    uint32_t first_arg = 1u;
    MVReg multi_ret_buf = MVREG_NONE;
    if (cabi_ret.kind == PIR_CABI_RET_MULTI_REG && inst->operand_count >= 2u) {
        multi_ret_buf = mat_op(c, &inst->operands[1], loc);
        first_arg = 2u;
    }

    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;
    MVReg     *arg_v  = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    uint8_t   *arg_w  = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    uint8_t   *arg_gw = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    bool      *arg_fs = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    AvrArgLoc *locs   = nargs ? (AvrArgLoc *)calloc(nargs, sizeof(AvrArgLoc)) : NULL;
    if (nargs && (!arg_v || !arg_w || !arg_gw || !arg_fs || !locs)) abort();

    uint8_t va_group_rem = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        arg_v[i]  = mat_op(c, aop, loc);
        arg_w[i]  = avr_val_width(aop->type);
        uint32_t pi = (first_arg - 1u) + i;
        uint8_t gw = aop->call_group_words;
        if (gw == 0u && callee_params && pi < callee_param_count) {
            gw = callee_params[pi].abi_group_words;
        }
        arg_gw[i] = gw;
        arg_fs[i] = aop->call_force_stack ||
                    (callee_params && pi < callee_param_count && callee_params[pi].abi_force_stack);

        bool in_va_agg = false;
        if (is_variadic && pi >= callee_param_count) {
            if (va_group_rem == 0u && gw >= 1u) {
                va_group_rem = gw;
            }
            if (va_group_rem > 0u) {
                in_va_agg = true;
                va_group_rem--;
            }
        }

        /* On AVR variadic stack, widen ONLY standalone variadic i8 scalars to 16-bit
         * (C default int promotion); fixed i8 params and bytes unpacked from variadic
         * byval structs occupy 1 byte on the stack. */
        if (is_variadic && pi >= callee_param_count && !in_va_agg && arg_w[i] == 1u) {
            MVReg wv = new_gp(c);
            emit_zext8(c, wv, arg_v[i], loc);
            arg_v[i] = wv;
            arg_w[i] = 2u;
        }
    }

    uint64_t out_bytes = avr_plan_args(nargs, is_variadic, arg_w, arg_gw, arg_fs, locs);
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 2u, loc, mop_imm((int64_t)out_bytes)));
    }

    /* Emit outgoing stack arg stores first. */
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (locs[i].soff < 0) continue;
        emit(c, minst_make_2(MI_STORE_OUTARG, arg_w[i], loc, mop_vreg_use(arg_v[i]), mop_imm(locs[i].soff)));
    }

    MVReg ind_v = MVREG_NONE;
    if (is_ind) {
        ind_v = mat_op(c, &inst->operands[0], loc);
    }

    /* Emit parallel copy for all register arguments (handles cycles and r8..r17 cleanly). */
    uint32_t nreg_args = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (locs[i].preg != MREG_NONE) nreg_args++;
    }
    if (nreg_args > 0u) {
        MPCopyEntry *ents = (MPCopyEntry *)calloc(nreg_args, sizeof(MPCopyEntry));
        if (!ents) abort();
        uint32_t k = 0u;
        for (uint32_t i = 0u; i < nargs; ++i) {
            if (locs[i].preg == MREG_NONE) continue;
            MVReg fv = new_gp(c);
            c->mf->vregs.data[fv].fixed_preg = locs[i].preg;
            ents[k].dst        = fv;
            ents[k].src_is_imm = false;
            ents[k].src        = arg_v[i];
            ents[k].rclass     = MREG_CLASS_GP;
            ents[k].byte_size  = 2u;
            k++;
        }
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, nreg_args);
        MInst pc = minst_make(MI_PCOPY, 2u, loc);
        pc.aux_id = pid;
        emit(c, pc);
        free(ents);
    }

    if (is_ind) {
        MInst ci = minst_make_1(MI_AVR_ICALL, 2u, loc, mop_vreg_use(ind_v));
        ci.is_call  = true;
        emit(c, ci);
    } else {
        MInst cl = minst_make_1(MI_AVR_CALL, 2u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        cl.is_call  = true;
        emit(c, cl);
    }

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 2u, loc, mop_imm((int64_t)out_bytes)));
    }

    free(arg_v);
    free(arg_w);
    free(arg_gw);
    free(arg_fs);
    free(locs);

    /* Capture return value(s). */
    if (cabi_ret.kind == PIR_CABI_RET_MULTI_REG) {
        uint32_t nregs = cabi_ret.reg_count;
        if (nregs > 4u) nregs = 4u;
        /* AVR-GCC / Clang rounds multi-reg return sizes up to powers of 2:
         * 1..2B -> r24.. (pair 12), 3..4B -> r22.. (pair 11), 5..8B -> r18.. (pair 9). */
        uint32_t base_pair = (nregs >= 3u) ? 9u : (13u - nregs);
        MVReg saved[4] = { MVREG_NONE, MVREG_NONE, MVREG_NONE, MVREG_NONE };
        for (uint32_t k = 0u; k < nregs; ++k) {
            saved[k] = new_gp(c);
            emit(c, minst_make_2(MI_COPY, 2u, loc,
                mop_vreg_def(saved[k]), mop_preg_use(AVR_PAIR(base_pair + k))));
        }
        for (uint32_t k = 0u; k < nregs; ++k) {
            uint64_t byte_off = (uint64_t)k * 2u;
            uint8_t sw = (cabi_ret.agg_size > 0u && byte_off + 1u == cabi_ret.agg_size) ? 1u : 2u;
            emit(c, minst_make_3(MI_AVR_ST, sw, loc,
                mop_vreg_use(saved[k]), mop_vreg_use(multi_ret_buf), mop_imm((int64_t)byte_off)));
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        c->mf->vregs.data[dst].hint_preg = AVR_R24R25;
        emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(dst), mop_preg_use(AVR_R24R25)));
    }
}

/* =========================================================================
 * 16-bit & 8-bit Software Division / Remainder via __*hi3 Helpers
 * ========================================================================= */

static void isel_div_rem(AvrISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    uint8_t w = avr_val_width(inst->ty);
    bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
    bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
    MVReg dst = c->val_vreg[inst->results[0]];
    MVReg a   = mat_op(c, &inst->operands[0], loc);
    MVReg b   = mat_op(c, &inst->operands[1], loc);

    if (w == 1u) {
        MVReg ae = new_gp(c), be = new_gp(c);
        if (is_s) { emit_sext8(c, ae, a, loc); emit_sext8(c, be, b, loc); }
        else      { emit_zext8(c, ae, a, loc); emit_zext8(c, be, b, loc); }
        a = ae; b = be;
    }

    if (!(inst->flags & PIR_FLAG_UNSAFE)) {
        emit_trap_if_cmp_imm(c, 2u, MCOND_EQ, b, 0u, loc);
    }

    MVReg is_min_m1 = MVREG_NONE;
    MVReg call_b = b;
    if (is_s && !(inst->flags & PIR_FLAG_UNSAFE)) {
        uint16_t min_u = (w == 1u) ? (uint16_t)0xFF80u : (uint16_t)0x8000u;
        MVReg min_r = new_gp(c), m1_r = new_gp(c);
        emit_li(c, min_r, min_u, loc);
        emit_li(c, m1_r, 0xFFFFu, loc);
        MVReg eq_min = new_gp(c), eq_m1 = new_gp(c);
        emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
            mop_vreg_def(eq_min), mop_vreg_use(a), mop_vreg_use(min_r), mop_cond(MCOND_EQ)));
        emit(c, minst_make_4(MI_AVR_CMP_SET, 2u, loc,
            mop_vreg_def(eq_m1), mop_vreg_use(b), mop_vreg_use(m1_r), mop_cond(MCOND_EQ)));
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
            emit_trap_if_nz(c, is_min_m1, loc);
        }
    }

    const char *hname = (inst->op == PIR_OP_DIV_S) ? "__divhi3"
                      : (inst->op == PIR_OP_DIV_U) ? "__udivhi3"
                      : (inst->op == PIR_OP_REM_S) ? "__modhi3" : "__umodhi3";

    MVReg fa = new_gp(c); c->mf->vregs.data[fa].fixed_preg = AVR_R24R25;
    MVReg fb = new_gp(c); c->mf->vregs.data[fb].fixed_preg = AVR_R22R23;
    MPCopyEntry ents[2];
    ents[0].dst = fa; ents[0].src_is_imm = false; ents[0].src = a;      ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
    ents[1].dst = fb; ents[1].src_is_imm = false; ents[1].src = call_b; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
    uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
    MInst pc = minst_make(MI_PCOPY, 2u, loc);
    pc.aux_id = pid;
    emit(c, pc);

    MInst cl = minst_make_1(MI_AVR_CALL, 2u, loc, mop_sym(hname, 0, true, false, false));
    cl.is_call = true;
    emit(c, cl);

    if (is_s && (inst->flags & PIR_FLAG_WRAP) && is_min_m1 != MVREG_NONE) {
        MVReg raw_res = new_gp(c);
        c->mf->vregs.data[raw_res].hint_preg = AVR_R24R25;
        emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(raw_res), mop_preg_use(AVR_R24R25)));
        MVReg wv = new_gp(c);
        uint16_t wrap_val = is_rem ? 0u : ((w == 1u) ? (uint16_t)0x0080u : (uint16_t)0x8000u);
        emit_li(c, wv, wrap_val, loc);
        emit(c, minst_make_4(MI_AVR_SELECT, 2u, loc,
            mop_vreg_def(dst), mop_vreg_use(is_min_m1), mop_vreg_use(wv), mop_vreg_use(raw_res)));
    } else {
        c->mf->vregs.data[dst].hint_preg = AVR_R24R25;
        emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(dst), mop_preg_use(AVR_R24R25)));
    }
}

/* =========================================================================
 * Instruction Selection Main Dispatcher
 * ========================================================================= */

static void emit_mul_wide_pinned(AvrISelCtx *c, MVReg rlo, MVReg rhi,
                                 MVReg lhs, MVReg rhs, bool is_signed, uint32_t loc) {
    /* Pin all 4 operands to distinct fixed GP pairs so regalloc never needs 4 GP scratches
     * when both early-clobber outputs and both inputs are spilled simultaneously. */
    MVReg p_lhs = new_gp(c); c->mf->vregs.data[p_lhs].fixed_preg = AVR_R24R25;
    MVReg p_rhs = new_gp(c); c->mf->vregs.data[p_rhs].fixed_preg = AVR_R22R23;
    MVReg p_rlo = new_gp(c); c->mf->vregs.data[p_rlo].fixed_preg = AVR_R20R21;
    MVReg p_rhi = new_gp(c); c->mf->vregs.data[p_rhi].fixed_preg = AVR_R18R19;
    MPCopyEntry ents[2];
    ents[0].dst = p_lhs; ents[0].src_is_imm = false; ents[0].src = lhs; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
    ents[1].dst = p_rhs; ents[1].src_is_imm = false; ents[1].src = rhs; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
    uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
    MInst pc = minst_make(MI_PCOPY, 2u, loc);
    pc.aux_id = pid;
    emit(c, pc);

    MInst mw = minst_make_4(MI_AVR_MUL_WIDE, 2u, loc,
        mop_vreg_def_ec(p_rlo), mop_vreg_def_ec(p_rhi), mop_vreg_use(p_lhs), mop_vreg_use(p_rhs));
    mw.is_signed = is_signed;
    emit(c, mw);

    emit_copy(c, rlo, p_rlo, loc);
    emit_copy(c, rhi, p_rhi, loc);
}

static bool avr_try_eval_const16(const AvrISelCtx *c, const PirOperand *op, uint16_t *out_val) {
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

static void avr_emit_cmp_set(AvrISelCtx *c, MVReg dst, uint8_t w, MCond cc,
                             const PirOperand *op_l, const PirOperand *op_r, uint32_t loc) {
    if (op_l->kind == PIR_OPER_IMM_INT && op_r->kind != PIR_OPER_IMM_INT) {
        const PirOperand *tmp = op_l; op_l = op_r; op_r = tmp;
        cc = avr_swap_mcond(cc);
    }
    MVReg lhs = mat_op(c, op_l, loc);
    if (avr_can_fold_cmp_imm(op_r, w, cc)) {
        uint16_t imm = pir_isel_eval_imm_u16(op_r);
        if (w == 1u) imm &= 0xFFu;
        emit(c, minst_make_4(MI_AVR_CMP_SET, w, loc,
            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm), mop_cond(cc)));
    } else {
        MVReg rhs = mat_op(c, op_r, loc);
        emit(c, minst_make_4(MI_AVR_CMP_SET, w, loc,
            mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc)));
    }
}

static void isel_inst(AvrISelCtx *c, PirInstId iid, const PirInst *inst) {
    if (c->inst_fused && c->inst_fused[iid]) return;
    uint32_t loc = inst->loc_idx;

    if (c->inst_synth && c->inst_synth[iid].kind != AVR_SYNTH_NONE) {
        const AvrSynthInfo *si = &c->inst_synth[iid];
        switch (si->kind) {
            case AVR_SYNTH_CMP: {
                MVReg dst = c->val_vreg[inst->results[0]];
                avr_emit_cmp_set(c, dst, si->width, si->cc, &si->op0, &si->op1, loc);
                return;
            }
            case AVR_SYNTH_FSHR16I: {
                MVReg dst = c->val_vreg[inst->results[0]];
                MVReg b_hi = mat_op(c, &si->op0, loc);
                MVReg a_lo = mat_op(c, &si->op1, loc);
                emit(c, minst_make_4(MI_AVR_FSHR16I, 2u, loc,
                    mop_vreg_def(dst), mop_vreg_use(b_hi), mop_vreg_use(a_lo),
                    mop_imm((int64_t)si->imm)));
                return;
            }
            case AVR_SYNTH_ADD_CY: {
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
            case AVR_SYNTH_PROMO_LOAD: {
                MVReg dst = c->val_vreg[inst->results[0]];
                MVReg pv  = c->promo_slots[si->promo_id].vreg;
                if (si->width == 1u && c->load_signed_ext && c->load_signed_ext[iid] != 0u) {
                    emit_sext8(c, dst, pv, loc);
                } else {
                    emit_copy(c, dst, pv, loc);
                }
                return;
            }
            case AVR_SYNTH_PROMO_STORE: {
                MVReg pv = c->promo_slots[si->promo_id].vreg;
                mat_op_into(c, pv, &si->op0, loc);
                return;
            }
            case AVR_SYNTH_NONE:
                break;
        }
    }

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            mat_op_into(c, dst, &inst->operands[0], loc);
            return;
        }

        case PIR_OP_ADDR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            return;
        }

        case PIR_OP_ALLOCA_PTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit(c, minst_make_3(MI_FRAME_ADDR, 2u, loc,
                mop_vreg_def(dst), mop_slot(c->alloca_slot[iid]), mop_imm(0)));
            return;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg sz  = mat_op(c, &inst->operands[0], loc);
            MVReg sp  = new_gp(c);
            emit(c, minst_make_1(MI_AVR_IN_SP, 2u, loc, mop_vreg_def(sp)));
            MVReg nsp = new_gp(c);
            emit(c, minst_make_3(MI_AVR_SUB, 2u, loc, mop_vreg_def(nsp), mop_vreg_use(sp), mop_vreg_use(sz)));
            /* AVR SP points 1 byte below the top of stack -> raw buffer starts at nsp + 1. */
            uint32_t al = inst->align;
            if (al > 1u && (al & (al - 1u)) == 0u && al <= 32768u) {
                MVReg raw_p = new_gp(c);
                emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                    mop_vreg_def(raw_p), mop_vreg_use(nsp), mop_imm(1)));
                MVReg aln_p = new_gp(c);
                emit(c, minst_make_3(MI_AVR_ANDI, 2u, loc,
                    mop_vreg_def(aln_p), mop_vreg_use(raw_p), mop_imm((int64_t)(uint16_t)(~(al - 1u)))));
                MVReg aln_sp = new_gp(c);
                emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                    mop_vreg_def(aln_sp), mop_vreg_use(aln_p), mop_imm(-1)));
                emit(c, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_vreg_use(aln_sp)));
                emit_copy(c, dst, aln_p, loc);
            } else {
                emit(c, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_vreg_use(nsp)));
                emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc, mop_vreg_def(dst), mop_vreg_use(nsp), mop_imm(1)));
            }
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit(c, minst_make_1(MI_AVR_IN_SP, 2u, loc, mop_vreg_def(dst)));
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg sp = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_vreg_use(sp)));
            return;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint16_t off = pir_isel_eval_imm_u16(&inst->operands[1]);
                if (off == 0u) {
                    emit_copy(c, dst, base, loc);
                } else {
                    emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_imm((int64_t)(int16_t)off)));
                }
            } else {
                MVReg off = mat_op(c, &inst->operands[1], loc);
                if (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_I8) {
                    MVReg se = new_gp(c);
                    emit_sext8(c, se, off, loc);
                    off = se;
                }
                emit(c, minst_make_3(MI_AVR_ADD, 2u, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off)));
            }
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = avr_val_width(inst->ty);
            bool is_progmem = avr_is_progmem_ptr(&inst->operands[0]);
            bool is_s = (w == 1u && c->load_signed_ext && c->load_signed_ext[iid] != 0u);
            if (!is_progmem && inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                PirInstId piid = c->val_def_inst[inst->operands[0].u.val];
                if (piid != PIR_INVALID_ID) {
                    const PirInst *pi = &c->fn->insts.data[piid];
                    if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                        c->alloca_slot[piid] != UINT32_MAX) {
                        MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                            mop_vreg_def(dst), mop_slot(c->alloca_slot[piid]), mop_imm(0));
                        ld.is_signed = is_s;
                        emit(c, ld);
                        return;
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_IMM_INT &&
                        !avr_is_progmem_ptr(&pi->operands[0])) {
                        int16_t simm = (int16_t)pir_isel_eval_imm_u16(&pi->operands[1]);
                        PirInstId biid = c->val_def_inst[pi->operands[0].u.val];
                        if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                            c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX &&
                            simm >= 0 && simm <= 8192) {
                            MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                                mop_vreg_def(dst), mop_slot(c->alloca_slot[biid]), mop_imm((int64_t)simm));
                            ld.is_signed = is_s;
                            emit(c, ld);
                            return;
                        }
                        if (simm >= 0 && simm <= (int16_t)(63 - (int)(w - 1u))) {
                            MVReg base = mat_op(c, &pi->operands[0], loc);
                            MInst ld = minst_make_3(MI_AVR_LD, w, loc,
                                mop_vreg_def(dst), mop_vreg_use(base), mop_imm((int64_t)simm));
                            ld.aux_id    = 0u;
                            ld.is_signed = is_s;
                            emit(c, ld);
                            return;
                        }
                    }
                }
            }
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make_3(MI_AVR_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.aux_id    = is_progmem ? 1u : 0u;
            ld.is_signed = is_s;
            emit(c, ld);
            return;
        }

        case PIR_OP_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            uint8_t w = avr_val_width(inst->ty);
            if (!avr_is_progmem_ptr(&inst->operands[1]) &&
                inst->operands[1].kind == PIR_OPER_VAL && c->val_def_inst) {
                PirInstId piid = c->val_def_inst[inst->operands[1].u.val];
                if (piid != PIR_INVALID_ID) {
                    const PirInst *pi = &c->fn->insts.data[piid];
                    if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                        c->alloca_slot[piid] != UINT32_MAX) {
                        emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                            mop_vreg_use(val), mop_slot(c->alloca_slot[piid]), mop_imm(0)));
                        return;
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_IMM_INT &&
                        !avr_is_progmem_ptr(&pi->operands[0])) {
                        int16_t simm = (int16_t)pir_isel_eval_imm_u16(&pi->operands[1]);
                        PirInstId biid = c->val_def_inst[pi->operands[0].u.val];
                        if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                            c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX &&
                            simm >= 0 && simm <= 8192) {
                            emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                                mop_vreg_use(val), mop_slot(c->alloca_slot[biid]), mop_imm((int64_t)simm)));
                            return;
                        }
                        if (simm >= 0 && simm <= (int16_t)(63 - (int)(w - 1u))) {
                            MVReg base = mat_op(c, &pi->operands[0], loc);
                            emit(c, minst_make_3(MI_AVR_ST, w, loc,
                                mop_vreg_use(val), mop_vreg_use(base), mop_imm((int64_t)simm)));
                            return;
                        }
                    }
                }
            }
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(MI_AVR_ST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
            return;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = avr_val_width(inst->ty);
            bool is_add = (inst->op == PIR_OP_ADD);
            bool has_trap = (inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u;
            if (!has_trap && inst->operands[1].kind == PIR_OPER_IMM_INT) {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                uint16_t imm = pir_isel_eval_imm_u16(&inst->operands[1]);
                int16_t simm = is_add ? (int16_t)imm : (int16_t)(uint16_t)(0u - imm);
                emit(c, minst_make_3(MI_AVR_ADDI, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)simm)));
                return;
            }
            if (!has_trap && is_add && inst->operands[0].kind == PIR_OPER_IMM_INT) {
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                int16_t simm = (int16_t)pir_isel_eval_imm_u16(&inst->operands[0]);
                emit(c, minst_make_3(MI_AVR_ADDI, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(rhs), mop_imm((int64_t)simm)));
                return;
            }
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(is_add ? MI_AVR_ADD : MI_AVR_SUB, w, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            if (inst->flags & PIR_FLAG_TRAP_U) {
                if (is_add) emit_trap_if_cmp(c, w, MCOND_CC, dst, lhs, loc);
                else        emit_trap_if_cmp(c, w, MCOND_CC, lhs, rhs, loc);
            } else if (inst->flags & PIR_FLAG_TRAP_S) {
                MVReg x1 = new_gp(c), x2 = new_gp(c), x3 = new_gp(c);
                emit(c, minst_make_3(MI_AVR_XOR, w, loc,
                    mop_vreg_def(x1), mop_vreg_use(is_add ? dst : lhs), mop_vreg_use(is_add ? lhs : rhs)));
                emit(c, minst_make_3(MI_AVR_XOR, w, loc,
                    mop_vreg_def(x2), mop_vreg_use(is_add ? dst : lhs), mop_vreg_use(is_add ? rhs : dst)));
                emit(c, minst_make_3(MI_AVR_AND, w, loc,
                    mop_vreg_def(x3), mop_vreg_use(x1), mop_vreg_use(x2)));
                emit_trap_if_cmp_imm(c, w, MCOND_LT, x3, 0u, loc);
            }
            return;
        }

        case PIR_OP_MUL: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = avr_val_width(inst->ty);
            if ((inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                uint16_t c0 = 0u, c1 = 0u;
                bool has_c0 = avr_try_eval_const16(c, &inst->operands[0], &c0);
                bool has_c1 = avr_try_eval_const16(c, &inst->operands[1], &c1);
                uint16_t mask = (w == 1u) ? 0xFFu : 0xFFFFu;
                if (has_c0 && has_c1) {
                    emit_li(c, dst, (uint16_t)((c0 * c1) & mask), loc);
                    return;
                }
                if (has_c0 || has_c1) {
                    uint16_t k = (has_c1 ? c1 : c0) & mask;
                    const PirOperand *vop = has_c1 ? &inst->operands[0] : &inst->operands[1];
                    if (k == 0u) { emit_li(c, dst, 0u, loc); return; }
                    if (k == 1u) { emit_copy(c, dst, mat_op(c, vop, loc), loc); return; }
                    if (k == mask) {
                        MVReg x = mat_op(c, vop, loc);
                        MVReg z = new_gp(c);
                        emit_li(c, z, 0u, loc);
                        emit(c, minst_make_3(MI_AVR_SUB, w, loc,
                            mop_vreg_def(dst), mop_vreg_use(z), mop_vreg_use(x)));
                        return;
                    }
                    if (k == 2u || k == 4u || k == 8u || (w == 2u && k == 256u)) {
                        int64_t sh = (k == 2u) ? 1 : (k == 4u) ? 2 : (k == 8u) ? 3 : 8;
                        MVReg x = mat_op(c, vop, loc);
                        emit(c, minst_make_3(MI_AVR_SHLI, w, loc,
                            mop_vreg_def(dst), mop_vreg_use(x), mop_imm(sh)));
                        return;
                    }
                    if (w == 2u && k == 3u) {
                        MVReg x = mat_op(c, vop, loc);
                        MVReg t = new_gp(c);
                        emit(c, minst_make_3(MI_AVR_SHLI, 2u, loc,
                            mop_vreg_def(t), mop_vreg_use(x), mop_imm(1)));
                        emit(c, minst_make_3(MI_AVR_ADD, 2u, loc,
                            mop_vreg_def(dst), mop_vreg_use(t), mop_vreg_use(x)));
                        return;
                    }
                }
                /* Sign-mask multiply: x * (y >>s 15) == -(x & (y >>s 15)). */
                PirOperand dummy_x;
                if (w == 2u && (avr_match_sar15(c, &inst->operands[1], &dummy_x) ||
                                avr_match_sar15(c, &inst->operands[0], &dummy_x))) {
                    bool rhs_m = avr_match_sar15(c, &inst->operands[1], &dummy_x);
                    MVReg val_r  = mat_op(c, rhs_m ? &inst->operands[0] : &inst->operands[1], loc);
                    MVReg mask_r = mat_op(c, rhs_m ? &inst->operands[1] : &inst->operands[0], loc);
                    MVReg t = new_gp(c), z = new_gp(c);
                    emit(c, minst_make_3(MI_AVR_AND, 2u, loc,
                        mop_vreg_def(t), mop_vreg_use(val_r), mop_vreg_use(mask_r)));
                    emit_li(c, z, 0u, loc);
                    emit(c, minst_make_3(MI_AVR_SUB, 2u, loc,
                        mop_vreg_def(dst), mop_vreg_use(z), mop_vreg_use(t)));
                    return;
                }
            }
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            if ((inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                bool is_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
                if (w == 2u) {
                    MVReg hi = new_gp(c);
                    emit_mul_wide_pinned(c, dst, hi, lhs, rhs, is_s, loc);
                    if (is_s) {
                        MVReg sgn = new_gp(c);
                        emit(c, minst_make_3(MI_AVR_SARI, 2u, loc,
                            mop_vreg_def(sgn), mop_vreg_use(dst), mop_imm(15)));
                        emit_trap_if_cmp(c, 2u, MCOND_NE, hi, sgn, loc);
                    } else {
                        emit_trap_if_cmp_imm(c, 2u, MCOND_NE, hi, 0u, loc);
                    }
                } else {
                    MVReg a16 = new_gp(c), b16 = new_gp(c), prod = new_gp(c);
                    if (is_s) { emit_sext8(c, a16, lhs, loc); emit_sext8(c, b16, rhs, loc); }
                    else      { emit_zext8(c, a16, lhs, loc); emit_zext8(c, b16, rhs, loc); }
                    emit(c, minst_make_3(MI_AVR_MUL, 2u, loc,
                        mop_vreg_def_ec(prod), mop_vreg_use(a16), mop_vreg_use(b16)));
                    emit_copy(c, dst, prod, loc);
                    MVReg chk = new_gp(c);
                    if (is_s) emit_sext8(c, chk, prod, loc);
                    else      emit_zext8(c, chk, prod, loc);
                    emit_trap_if_cmp(c, 2u, MCOND_NE, prod, chk, loc);
                }
                return;
            }
            emit(c, minst_make_3(MI_AVR_MUL, w, loc,
                mop_vreg_def_ec(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            MVReg rlo = c->val_vreg[inst->results[0]];
            MVReg rhi = c->val_vreg[inst->results[1]];
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            emit_mul_wide_pinned(c, rlo, rhi, lhs, rhs, (inst->op == PIR_OP_MUL_WIDE_S), loc);
            return;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U:
            isel_div_rem(c, inst, loc);
            return;

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = avr_val_width(inst->ty);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT ||
                inst->operands[0].kind == PIR_OPER_IMM_INT) {
                bool rhs_imm = (inst->operands[1].kind == PIR_OPER_IMM_INT);
                MVReg reg_v = mat_op(c, rhs_imm ? &inst->operands[0] : &inst->operands[1], loc);
                MOpcode op = (inst->op == PIR_OP_AND) ? MI_AVR_ANDI
                           : (inst->op == PIR_OP_OR)  ? MI_AVR_ORI : MI_AVR_XORI;
                MInst ins = minst_make_3(op, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(reg_v),
                    mop_imm((int64_t)pir_isel_eval_imm_u16(rhs_imm ? &inst->operands[1] : &inst->operands[0])));
                emit(c, ins);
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
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = avr_val_width(inst->ty);
            uint16_t bits = (w == 1u) ? 8u : 16u;
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint16_t amt = pir_isel_eval_imm_u16(&inst->operands[1]);
                if (w == 1u) amt &= 0xFFu;
                if ((inst->flags & PIR_FLAG_TRAP) && amt >= bits) {
                    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));
                    return;
                }
                amt &= (uint16_t)(bits - 1u);
                if (amt == 0u) {
                    emit_copy(c, dst, lhs, loc);
                    return;
                }
                MOpcode op = (inst->op == PIR_OP_SHL) ? MI_AVR_SHLI
                           : (inst->op == PIR_OP_SHR) ? MI_AVR_SHRI : MI_AVR_SARI;
                emit(c, minst_make_3(op, w, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)amt)));
            } else {
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                if (inst->flags & PIR_FLAG_TRAP) {
                    emit_trap_if_cmp_imm(c, w, MCOND_CS, rhs, bits, loc);
                }
                MVReg masked = new_gp(c);
                emit(c, minst_make_3(MI_AVR_ANDI, 1u, loc,
                    mop_vreg_def(masked), mop_vreg_use(rhs), mop_imm((int64_t)(bits - 1u))));
                MOpcode op = (inst->op == PIR_OP_SHL) ? MI_AVR_SHL
                           : (inst->op == PIR_OP_SHR) ? MI_AVR_SHR : MI_AVR_SAR;
                emit(c, minst_make_3(op, w, loc,
                    mop_vreg_def_ec(dst), mop_vreg_use(lhs), mop_vreg_use(masked)));
            }
            return;
        }

        case PIR_OP_CMP_EQ: case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = avr_val_width(inst->ty);
            MCond cc = pir_isel_icmp_to_mcond(inst->op);
            const PirOperand *op_l = &inst->operands[0];
            const PirOperand *op_r = &inst->operands[1];
            if (op_l->kind == PIR_OPER_IMM_INT && op_r->kind != PIR_OPER_IMM_INT) {
                const PirOperand *tmp = op_l; op_l = op_r; op_r = tmp;
                cc = avr_swap_mcond(cc);
            }
            MVReg lhs = mat_op(c, op_l, loc);
            if (avr_can_fold_cmp_imm(op_r, w, cc)) {
                uint16_t imm = pir_isel_eval_imm_u16(op_r);
                if (w == 1u) imm &= 0xFFu;
                emit(c, minst_make_4(MI_AVR_CMP_SET, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)imm), mop_cond(cc)));
            } else {
                MVReg rhs = mat_op(c, op_r, loc);
                emit(c, minst_make_4(MI_AVR_CMP_SET, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc)));
            }
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg cond = mat_op(c, &inst->operands[0], loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            emit(c, minst_make_4(MI_AVR_SELECT, 2u, loc,
                mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv)));
            return;
        }

        case PIR_OP_ZEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                emit_li(c, dst, (uint16_t)(pir_isel_eval_imm_u16(&inst->operands[0]) & 0xFFu), loc);
                return;
            }
            if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                PirInstId diid = c->val_def_inst[inst->operands[0].u.val];
                if (diid != PIR_INVALID_ID) {
                    const PirInst *d = &c->fn->insts.data[diid];
                    bool already_zext =
                        (d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U) ||
                        (d->op == PIR_OP_ZEXT) ||
                        (d->op == PIR_OP_ATOMIC_CMPXCHG && d->results[1] == inst->operands[0].u.val) ||
                        (d->op == PIR_OP_CONST && d->operands[0].kind == PIR_OPER_IMM_INT &&
                         pir_isel_eval_imm_u16(&d->operands[0]) <= 0xFFu);
                    if (already_zext) {
                        emit_copy(c, dst, c->val_vreg[inst->operands[0].u.val], loc);
                        return;
                    }
                }
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_zext8(c, dst, src, loc);
            return;
        }

        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                uint8_t b8 = (uint8_t)(pir_isel_eval_imm_u16(&inst->operands[0]) & 0xFFu);
                emit_li(c, dst, (uint16_t)(int16_t)(int8_t)b8, loc);
                return;
            }
            if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst && c->load_signed_ext) {
                PirInstId diid = c->val_def_inst[inst->operands[0].u.val];
                if (diid != PIR_INVALID_ID && c->load_signed_ext[diid] != 0u) {
                    emit_copy(c, dst, c->val_vreg[inst->operands[0].u.val], loc);
                    return;
                }
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_sext8(c, dst, src, loc);
            return;
        }

        case PIR_OP_TRUNC:
        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST:
        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            mat_op_into(c, dst, &inst->operands[0], loc);
            return;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = avr_val_width(inst->ty);
            emit(c, minst_make_2(MI_AVR_ATOMIC_LD, w, loc, mop_vreg_def_ec(dst), mop_vreg_use(ptr)));
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = avr_val_width(inst->ty);
            emit(c, minst_make_2(MI_AVR_ATOMIC_ST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr)));
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            uint8_t w = avr_val_width(inst->ty);
            /* Pin to r24:r25, r22:r23, r20:r21 so X/Z scratch never collide. */
            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = AVR_R24R25;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = AVR_R22R23;
            MVReg p_val = new_gp(c); c->mf->vregs.data[p_val].fixed_preg = AVR_R20R21;
            MPCopyEntry ents[2];
            ents[0].dst = p_ptr; ents[0].src_is_imm = false; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
            ents[1].dst = p_val; ents[1].src_is_imm = false; ents[1].src = val; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
            MInst pc = minst_make(MI_PCOPY, 2u, loc); pc.aux_id = pid; emit(c, pc);

            MInst rmw = minst_make_3(MI_AVR_ATOMIC_RMW, w, loc,
                mop_vreg_def_ec(p_old), mop_vreg_use(p_ptr), mop_vreg_use(p_val));
            rmw.aux_id   = (uint32_t)inst->rmw_op;
            emit(c, rmw);
            emit_copy(c, dst, p_old, loc);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg old_v = c->val_vreg[inst->results[0]];
            MVReg ok_v  = c->val_vreg[inst->results[1]];
            MVReg ptr   = mat_op(c, &inst->operands[0], loc);
            MVReg exp_v = mat_op(c, &inst->operands[1], loc);
            MVReg des_v = mat_op(c, &inst->operands[2], loc);
            uint8_t w   = avr_val_width(inst->ty);

            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = AVR_R24R25;
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = AVR_R22R23;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = AVR_R20R21;
            MVReg p_exp = new_gp(c); c->mf->vregs.data[p_exp].fixed_preg = AVR_R18R19;
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = AVR_R14R15;
            MPCopyEntry ents[3];
            ents[0].dst = p_ptr; ents[0].src_is_imm = false; ents[0].src = ptr;   ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 2u;
            ents[1].dst = p_exp; ents[1].src_is_imm = false; ents[1].src = exp_v; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 2u;
            ents[2].dst = p_des; ents[2].src_is_imm = false; ents[2].src = des_v; ents[2].rclass = MREG_CLASS_GP; ents[2].byte_size = 2u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 3u);
            MInst pc = minst_make(MI_PCOPY, 2u, loc); pc.aux_id = pid; emit(c, pc);

            MInst cas = minst_make(MI_AVR_ATOMIC_CAS, w, loc);
            cas.op_count = 5u;
            cas.ops[0] = mop_vreg_def_ec(p_old);
            cas.ops[1] = mop_vreg_def_ec(p_ok);
            cas.ops[2] = mop_vreg_use(p_ptr);
            cas.ops[3] = mop_vreg_use(p_exp);
            cas.ops[4] = mop_vreg_use(p_des);
            emit(c, cas);
            emit_copy(c, old_v, p_old, loc);
            emit_copy(c, ok_v, p_ok, loc);
            return;
        }

        case PIR_OP_FENCE:
            return; /* Single-core AVR is strictly ordered */

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 2u, loc, mop_vreg_use(ap)));
            return;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            isel_call(c, inst, loc);
            return;

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(dst_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            return;
        }

        case PIR_OP_BR: {
            if (c->is_fusion_root && c->is_fusion_root[iid] &&
                inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                uint8_t cw;
                MCond cc;
                const PirOperand *op_l;
                const PirOperand *op_r;
                if (c->inst_synth && c->inst_synth[ciid].kind == AVR_SYNTH_CMP) {
                    const AvrSynthInfo *csi = &c->inst_synth[ciid];
                    cw   = csi->width;
                    cc   = csi->cc;
                    op_l = &csi->op0;
                    op_r = &csi->op1;
                } else {
                    const PirInst *cmp = &c->fn->insts.data[ciid];
                    cw   = avr_val_width(cmp->ty);
                    cc   = pir_isel_icmp_to_mcond(cmp->op);
                    op_l = &cmp->operands[0];
                    op_r = &cmp->operands[1];
                }
                if (op_l->kind == PIR_OPER_IMM_INT && op_r->kind != PIR_OPER_IMM_INT) {
                    const PirOperand *tmp = op_l; op_l = op_r; op_r = tmp;
                    cc = avr_swap_mcond(cc);
                }
                uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
                uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);
                MVReg lhs = mat_op(c, op_l, loc);
                if (avr_can_fold_cmp_imm(op_r, cw, cc)) {
                    uint16_t imm = pir_isel_eval_imm_u16(op_r);
                    if (cw == 1u) imm &= 0xFFu;
                    emit(c, minst_make_4(MI_AVR_BR_CMP, cw, loc,
                        mop_vreg_use(lhs), mop_imm((int64_t)imm), mop_cond(cc), mop_block(t_mb)));
                } else {
                    MVReg rhs = mat_op(c, op_r, loc);
                    emit(c, minst_make_4(MI_AVR_BR_CMP, cw, loc,
                        mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(t_mb)));
                }
                emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(f_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                return;
            }
            MVReg cond = mat_op(c, &inst->operands[0], loc);
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);
            emit(c, minst_make_2(MI_AVR_BR_NZ, 1u, loc, mop_vreg_use(cond), mop_block(t_mb)));
            emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(f_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            return;
        }

        case PIR_OP_SWITCH: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            uint8_t w = avr_val_width(inst->ty);
            uint32_t nc = inst->switch_case_count;
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);

            if (nc == 0u) {
                emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                return;
            }

            /* Sign-extend/zero-extend scrutinee to 16-bit for dense jump table check. */
            PirSwitchPlan plan = pir_isel_plan_switch(inst, false, 128u, 3u, 0u);
            if (plan.use_jtable) {
                MVReg v16 = val;
                if (w == 1u) {
                    v16 = new_gp(c);
                    emit_sext8(c, v16, val, loc);
                }
                uint32_t *cmblks = (uint32_t *)malloc((size_t)nc * sizeof(uint32_t));
                if (!cmblks) abort();
                for (uint32_t k = 0u; k < nc; ++k) {
                    cmblks[k] = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    mfunc_add_edge(c->mf, c->cur_mblk, cmblks[k]);
                }
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                uint32_t jtid = pir_isel_build_jtable(c->mf, inst, &plan, def_mb, cmblks);
                free(cmblks);

                MVReg idx = new_gp(c);
                emit(c, minst_make_3(MI_AVR_ADDI, 2u, loc,
                    mop_vreg_def(idx), mop_vreg_use(v16), mop_imm(-(int64_t)(int16_t)plan.min_val)));

                emit(c, minst_make_3(MI_AVR_SWITCH_TBL, 2u, loc,
                    mop_vreg_use(idx), mop_jtable(jtid), mop_block(def_mb)));
                return;
            }

            /* Sparse switch: compare-and-branch chain. */
            for (uint32_t k = 0u; k < nc; ++k) {
                uint16_t kv = (uint16_t)pir_isel_switch_case_u64(&inst->switch_cases[k], inst->ty);
                if (w == 1u) kv &= 0xFFu;
                uint32_t t_mb = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                if (w == 1u || kv <= 255u) {
                    emit(c, minst_make_4(MI_AVR_BR_CMP, w, loc,
                        mop_vreg_use(val), mop_imm((int64_t)kv), mop_cond(MCOND_EQ), mop_block(t_mb)));
                } else {
                    MVReg kr = new_gp(c);
                    emit_li(c, kr, kv, loc);
                    emit(c, minst_make_4(MI_AVR_BR_CMP, w, loc,
                        mop_vreg_use(val), mop_vreg_use(kr), mop_cond(MCOND_EQ), mop_block(t_mb)));
                }
                mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            }
            emit(c, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(def_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            return;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_promoted) {
                uint32_t nregs = c->fn->cabi_ret.reg_count;
                if (nregs > 4u) nregs = 4u;
                uint32_t base_pair = (nregs >= 3u) ? 9u : (13u - nregs);
                for (uint32_t k = 0u; k < nregs; ++k) {
                    emit(c, minst_make_2(MI_COPY, 2u, loc,
                        mop_preg_def(AVR_PAIR(base_pair + k)), mop_vreg_use(c->multi_ret_pregs[k])));
                }
            } else if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG) {
                uint32_t nregs = c->fn->cabi_ret.reg_count;
                if (nregs > 4u) nregs = 4u;
                uint32_t base_pair = (nregs >= 3u) ? 9u : (13u - nregs);
                MVReg loaded[4] = { MVREG_NONE, MVREG_NONE, MVREG_NONE, MVREG_NONE };
                for (uint32_t k = 0u; k < nregs; ++k) {
                    uint64_t byte_off = (uint64_t)k * 2u;
                    uint8_t lw = (c->fn->cabi_ret.agg_size > 0u && byte_off + 1u == c->fn->cabi_ret.agg_size) ? 1u : 2u;
                    loaded[k] = new_gp(c);
                    emit(c, minst_make_3(MI_AVR_LD, lw, loc,
                        mop_vreg_def(loaded[k]), mop_vreg_use(c->multi_ret_vreg), mop_imm((int64_t)byte_off)));
                }
                for (uint32_t k = 0u; k < nregs; ++k) {
                    MInst cp = minst_make_2(MI_COPY, 2u, loc,
                        mop_preg_def(AVR_PAIR(base_pair + k)), mop_vreg_use(loaded[k]));
                    emit(c, cp);
                }
            } else if (inst->operand_count == 1u) {
                MVReg rv = mat_op(c, &inst->operands[0], loc);
                if (c->mf->vregs.data[rv].hint_preg == MREG_NONE) {
                    c->mf->vregs.data[rv].hint_preg = AVR_R24R25;
                }
                emit(c, minst_make_2(MI_COPY, 2u, loc, mop_preg_def(AVR_R24R25), mop_vreg_use(rv)));
            }
            emit(c, minst_make(MI_AVR_RET, 2u, loc));
            return;
        }

        case PIR_OP_ASSUME:
        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            emit(c, minst_make(MI_AVR_TRAP, 2u, loc));
            return;

        /* Opcodes eliminated before AVR ISel (HIR, soft-float, i64, i32, SIMD, optional ops) */
        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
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
        case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF: case PIR_OP_VA_COPY: case PIR_OP_VA_END:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FABS: case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FSQRT: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "AVR backend: unsupported opcode %u reached ISel", (unsigned)inst->op);
            c->ok = false;
            return;
    }
}

/* =========================================================================
 * Public Entry Point
 * ========================================================================= */

static void avr_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    (void)ty;
    *out_rc    = MREG_CLASS_GP;
    *out_bytes = 2u;
}

bool pir_avr_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                       const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);
    if (!fn->is_defined || fn->blocks.len == 0u) return true;

    AvrISelCtx c;
    memset(&c, 0, sizeof(c));
    c.mod            = mod;
    c.fn             = fn;
    c.target         = target;
    c.mf             = out_mf;
    c.diag           = diag;
    c.ok             = true;
    c.multi_ret_vreg = MVREG_NONE;

    uint32_t nb = fn->blocks.len;
    uint32_t ni = fn->insts.len;
    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, avr_vreg_spec, false, PIR_ISEL_ALLOCA_NONE, 1u, &maps);
    c.val_vreg    = maps.val_vreg;
    c.blk_map     = maps.blk_map;
    c.alloca_slot = ni ? (uint32_t *)malloc(ni * sizeof(uint32_t)) : NULL;
    if (ni && !c.alloca_slot) abort();
    for (uint32_t i = 0u; i < ni; ++i) c.alloca_slot[i] = UINT32_MAX;

    /* O(N) pre-scan fusion & non-escaping scalar alloca promotion BEFORE slot creation. */
    avr_analyze_fusion(&c);

    /* Emit entry parameter marshaling in block 0. */
    c.cur_mblk = c.blk_map[0];
    uint32_t start_p = 0u;
    if (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && fn->param_count >= 1u) {
        if (!c.multi_ret_promoted) {
            uint64_t rsz = fn->cabi_ret.agg_size > 0u ? fn->cabi_ret.agg_size : (uint64_t)fn->cabi_ret.reg_count * 2u;
            uint32_t rslot = mfunc_add_slot(out_mf, rsz, 1u, false);
            c.multi_ret_vreg = c.val_vreg[fn->params[0].val_id];
            emit(&c, minst_make_3(MI_FRAME_ADDR, 2u, 0u,
                mop_vreg_def(c.multi_ret_vreg), mop_slot(rslot), mop_imm(0)));
        }
        start_p = 1u;
    }
    for (uint32_t p = 0u; p < c.promo_count; ++p) {
        if (!c.promo_slots[p].init_in_entry) {
            emit_li(&c, c.promo_slots[p].vreg, 0u, 0u);
        }
    }

    uint32_t np = (fn->param_count > start_p) ? (fn->param_count - start_p) : 0u;
    if (np > 0u) {
        uint8_t   *pw   = (uint8_t *)calloc(np, sizeof(uint8_t));
        uint8_t   *pgw  = (uint8_t *)calloc(np, sizeof(uint8_t));
        bool      *pfs  = (bool *)calloc(np, sizeof(bool));
        AvrArgLoc *locs = (AvrArgLoc *)calloc(np, sizeof(AvrArgLoc));
        if (!pw || !pgw || !pfs || !locs) abort();
        for (uint32_t i = 0u; i < np; ++i) {
            pw[i]  = avr_val_width(fn->params[start_p + i].type);
            pgw[i] = fn->params[start_p + i].abi_group_words;
            pfs[i] = fn->params[start_p + i].abi_force_stack;
        }
        uint64_t fixed_stk = avr_plan_args(np, fn->is_variadic, pw, pgw, pfs, locs);
        out_mf->va_fixed_stack_bytes = fixed_stk;

        /* Copy register arguments first while incoming ABI regs are untouched. */
        for (uint32_t i = 0u; i < np; ++i) {
            if (locs[i].preg == MREG_NONE) continue;
            MVReg dst = c.val_vreg[fn->params[start_p + i].val_id];
            out_mf->vregs.data[dst].hint_preg = locs[i].preg;
            emit(&c, minst_make_2(MI_COPY, 2u, 0u, mop_vreg_def(dst), mop_preg_use(locs[i].preg)));
        }
        for (uint32_t i = 0u; i < np; ++i) {
            if (locs[i].soff < 0) continue;
            MVReg dst = c.val_vreg[fn->params[start_p + i].val_id];
            emit(&c, minst_make_2(MI_LOAD_INARG, pw[i], 0u, mop_vreg_def(dst), mop_imm(locs[i].soff)));
        }
        free(pw);
        free(pgw);
        free(pfs);
        free(locs);
    }

    /* Select instructions for every PIR block. */
    for (uint32_t b = 0u; b < nb && c.ok; ++b) {
        c.cur_mblk = c.blk_map[b];
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && c.ok; ++j) {
            PirInstId iid = blk->insts.data[j];
            isel_inst(&c, iid, &fn->insts.data[iid]);
        }
    }

    free(c.alloca_slot);
    avr_free_fusion(&c);
    pir_isel_free_func_maps(&maps);
    return c.ok;
}
