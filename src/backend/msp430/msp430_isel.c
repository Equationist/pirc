/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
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

    /* O(N) fusion & value-use metadata */
    PirInstId *val_def_inst;
    uint32_t  *val_def_blk;
    uint32_t  *val_uses;
    uint8_t   *inst_fused;
    uint8_t   *is_fusion_root;
} MspISelCtx;

static const MPReg MSP_ARG_REGS[4] = { MSP_R12, MSP_R13, MSP_R14, MSP_R15 };

static uint8_t msp_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_I8) return 1u;
    return 2u;
}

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
    uint32_t *ptr_folded = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
    if (!c->val_def_inst || !c->val_def_blk || !c->val_uses ||
        !c->inst_fused || !c->is_fusion_root || !ptr_folded) abort();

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

    /* Pass 2a: address folding (ALLOCA_PTR / PTR_ADD(base, imm16)) and CMP_* + BR fusion. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];

            if (inst->op == PIR_OP_PTR_ADD && inst->operands[0].kind == PIR_OPER_VAL &&
                inst->operands[1].kind == PIR_OPER_IMM_INT) {
                PirValueId bv = inst->operands[0].u.val;
                PirInstId biid = c->val_def_inst[bv];
                if (biid != PIR_INVALID_ID && fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                    c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                    /* PTR_ADD(ALLOCA_PTR, imm) folds directly into 3-op MI_FRAME_ADDR / slot ops. */
                    ptr_folded[biid]++;
                }
            }

            if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                if (pop->kind == PIR_OPER_VAL) {
                    PirValueId pv = pop->u.val;
                    PirInstId piid = c->val_def_inst[pv];
                    if (piid != PIR_INVALID_ID) {
                        const PirInst *pi = &fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[pv] != UINT32_MAX) {
                            ptr_folded[piid]++;
                        } else if (pi->op == PIR_OP_PTR_ADD &&
                                   pi->operands[0].kind == PIR_OPER_VAL &&
                                   pi->operands[1].kind == PIR_OPER_IMM_INT) {
                            ptr_folded[piid]++;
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
                    if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }
        }
    }

    /* Pass 2b: suppress PTR_ADD & ALLOCA_PTR whose every use folded into mem ops / FRAME_ADDR. */
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        const PirInst *inst = &fn->insts.data[iid];
        if ((inst->op == PIR_OP_PTR_ADD || inst->op == PIR_OP_ALLOCA_PTR) &&
            inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
        }
    }
    free(ptr_folded);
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
        if (cal_params && pi < cal_param_cnt && cal_params[pi].abi_group_words >= 4u) {
            grp_words[i] = cal_params[pi].abi_group_words;
        }
        if (aop->call_group_words >= 4u) {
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
        /* Pin indirect call target in r11 (caller-saved scratch, disjoint from r12..r15). */
        ind_v = new_gp(c);
        c->mf->vregs.data[ind_v].fixed_preg = MSP_R11;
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
        ic.is_call  = true;
        emit(c, ic);
    } else {
        MInst cl = minst_make_1(MI_AVR_CALL, 2u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        cl.is_call  = true;
        emit(c, cl);
    }

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 2u, loc, mop_imm((int64_t)out_bytes)));
    }

    /* 3. Capture return value(s) from r12..r15. */
    if (is_multi_ret) {
        uint32_t rc = cabi_ret.reg_count;
        if (rc > 4u) rc = 4u;
        MVReg rvs[4];
        for (uint32_t k = 0u; k < rc; ++k) {
            rvs[k] = new_gp(c);
            emit(c, minst_make_2(MI_COPY, 2u, loc, mop_vreg_def(rvs[k]), mop_preg_use(MSP_ARG_REGS[k])));
        }
        uint64_t off = 0u;
        for (uint32_t k = 0u; k < rc; ++k) {
            uint8_t rw = msp_val_width(cabi_ret.regs[k]);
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
            c->mf->vregs.data[rv].hint_preg = MSP_R12;
        }
        emit(c, minst_make_2(MI_COPY, 2u, loc,
            mop_vreg_def(rv), mop_preg_use(MSP_R12)));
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

static void isel_inst(MspISelCtx *c, PirInstId iid, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;

    switch (inst->op) {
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
                        int16_t off = (int16_t)pir_isel_eval_imm_u16(&pi->operands[1]);
                        PirValueId bv = pi->operands[0].u.val;
                        PirInstId biid = c->val_def_inst[bv];
                        if (biid != PIR_INVALID_ID &&
                            c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                            c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                            MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                                mop_vreg_def(dst), mop_slot(c->alloca_slot[bv]), mop_imm((int64_t)off));
                            ld.aux_width = aw;
                            emit(c, ld);
                            return;
                        }
                        MVReg base = mat_op(c, &pi->operands[0], loc);
                        MInst ld = minst_make_3(MI_AVR_LD, w, loc,
                            mop_vreg_def(dst), mop_vreg_use(base), mop_imm((int64_t)off));
                        ld.aux_width = aw;
                        emit(c, ld);
                        return;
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
                        int16_t off = (int16_t)pir_isel_eval_imm_u16(&pi->operands[1]);
                        PirValueId bv = pi->operands[0].u.val;
                        PirInstId biid = c->val_def_inst[bv];
                        if (biid != PIR_INVALID_ID &&
                            c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                            c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                            MInst st = minst_make_3(MI_STORE_SLOT, w, loc,
                                mop_vreg_use(val), mop_slot(c->alloca_slot[bv]), mop_imm((int64_t)off));
                            st.aux_width = aw;
                            emit(c, st);
                            return;
                        }
                        MVReg base = mat_op(c, &pi->operands[0], loc);
                        MInst st = minst_make_3(MI_AVR_ST, w, loc,
                            mop_vreg_use(val), mop_vreg_use(base), mop_imm((int64_t)off));
                        st.aux_width = aw;
                        emit(c, st);
                        return;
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
            MVReg lhs   = (trap_s || trap_u) ? mat_ext16(c, &inst->operands[0], w, trap_s, loc)
                                             : mat_op(c, &inst->operands[0], loc);
            MVReg rhs   = (trap_s || trap_u) ? mat_ext16(c, &inst->operands[1], w, trap_s, loc)
                                             : mat_op(c, &inst->operands[1], loc);
            if (w == 2u && (trap_s || trap_u)) {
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
            if (w == 1u && (trap_s || trap_u)) {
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
                uint16_t s = raw & (bw - 1u);
                if (s == 0u) {
                    emit_copy(c, dst, lhs, loc);
                } else {
                    MOpcode op = (inst->op == PIR_OP_SHL) ? MI_AVR_SHLI
                               : (inst->op == PIR_OP_SHR) ? MI_AVR_SHRI : MI_AVR_SARI;
                    emit(c, minst_make_3(op, 2u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)s)));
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
                const PirInst *cmp = &c->fn->insts.data[c->val_def_inst[inst->operands[0].u.val]];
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
            MVReg val = mat_ext16(c, &inst->operands[0], w, false, loc);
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

            PirSwitchPlan plan = pir_isel_plan_switch(inst, false, 256u, 4u, 2u);
            if (plan.use_jtable) {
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
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_vreg != MVREG_NONE) {
                uint32_t rc = c->fn->cabi_ret.reg_count;
                if (rc > 4u) rc = 4u;
                MVReg lvs[4];
                uint64_t off = 0u;
                for (uint32_t k = 0u; k < rc; ++k) {
                    uint8_t rw = msp_val_width(c->fn->cabi_ret.regs[k]);
                    lvs[k] = new_gp(c);
                    MInst ld = minst_make_3(MI_AVR_LD, rw, loc,
                        mop_vreg_def(lvs[k]), mop_vreg_use(c->multi_ret_vreg), mop_imm((int64_t)off));
                    ld.aux_width = rw;
                    emit(c, ld);
                    off += rw;
                }
                for (uint32_t k = 0u; k < rc; ++k) {
                    MInst cp = minst_make_2(MI_COPY, 2u, loc,
                        mop_preg_def(MSP_ARG_REGS[k]), mop_vreg_use(lvs[k]));
                    emit(c, cp);
                }
            } else if (inst->operand_count > 0u) {
                if (inst->operands[0].kind == PIR_OPER_VAL) {
                    MVReg rvid = c->val_vreg[inst->operands[0].u.val];
                    if (c->mf->vregs.data[rvid].hint_preg == MREG_NONE) {
                        c->mf->vregs.data[rvid].hint_preg = MSP_R12;
                    }
                }
                MVReg rv = mat_op(c, &inst->operands[0], loc);
                emit(c, minst_make_2(MI_COPY, 2u, loc, mop_preg_def(MSP_R12), mop_vreg_use(rv)));
            }
            emit(c, minst_make(MI_AVR_RET, 2u, loc));
            return;
        }

        case PIR_OP_TRAP:
            emit(c, minst_make(MI_AVR_TRAP, 2u, loc));
            return;

        case PIR_OP_ASSUME:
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
    ctx.multi_ret_vreg = MVREG_NONE;

    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;
    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, msp430_vreg_spec, false, PIR_ISEL_ALLOCA_NONE, 2u, &maps);
    ctx.val_vreg    = maps.val_vreg;
    ctx.blk_map     = maps.blk_map;
    ctx.alloca_slot = nv ? (uint32_t *)malloc(nv * sizeof(uint32_t)) : NULL;
    if (nv && !ctx.alloca_slot) abort();
    for (uint32_t v = 0u; v < nv; ++v) ctx.alloca_slot[v] = UINT32_MAX;

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *pb = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < pb->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[pb->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] != PIR_INVALID_ID) {
                uint32_t sz = (uint32_t)((ins->imm_u64 + 1u) & ~(uint64_t)1u);
                if (sz == 0u) sz = 2u;
                uint32_t al = ins->align >= 2u ? ins->align : 2u;
                if (al > 2u) al = 2u;
                ctx.alloca_slot[ins->results[0]] = mfunc_add_slot(out_mf, sz, al, false);
            }
        }
    }

    msp_analyze_fusion(&ctx);

    /* Emit incoming parameter loads at entry block 0. */
    ctx.cur_mblk = ctx.blk_map[0];
    bool is_multi_ret = (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    uint32_t first_p = is_multi_ret ? 1u : 0u;
    if (is_multi_ret && fn->param_count > 0u) {
        uint32_t sz = fn->cabi_ret.agg_size ? (uint32_t)((fn->cabi_ret.agg_size + 1u) & ~(uint64_t)1u) : 4u;
        uint32_t sid = mfunc_add_slot(out_mf, sz, 2u, false);
        ctx.multi_ret_vreg = ctx.val_vreg[fn->params[0].val_id];
        emit(&ctx, minst_make_2(MI_FRAME_ADDR, 2u, 0u, mop_vreg_def(ctx.multi_ret_vreg), mop_slot(sid)));
    }

    uint32_t np = (fn->param_count > first_p) ? (fn->param_count - first_p) : 0u;
    uint64_t *byval_sz  = np ? (uint64_t *)calloc(np, sizeof(uint64_t)) : NULL;
    uint8_t  *grp_words = np ? (uint8_t *)calloc(np, sizeof(uint8_t)) : NULL;
    MPReg    *p_regs    = np ? (MPReg *)calloc(np, sizeof(MPReg)) : NULL;
    int64_t  *p_offs    = np ? (int64_t *)calloc(np, sizeof(int64_t)) : NULL;
    if (np && (!byval_sz || !grp_words || !p_regs || !p_offs)) abort();

    for (uint32_t i = 0u; i < np; ++i) {
        byval_sz[i] = fn->params[first_p + i].abi_byval_size;
        if (fn->params[first_p + i].abi_group_words >= 4u) {
            grp_words[i] = fn->params[first_p + i].abi_group_words;
        }
    }
    uint64_t fixed_stk = msp_plan_args(np, fn->is_variadic, byval_sz, grp_words, p_regs, p_offs);
    out_mf->va_fixed_stack_bytes = (uint32_t)fixed_stk;

    for (uint32_t i = 0u; i < np; ++i) {
        MVReg dst = ctx.val_vreg[fn->params[first_p + i].val_id];
        if (p_regs[i] != MREG_NONE) {
            out_mf->vregs.data[dst].hint_preg = p_regs[i];
            emit(&ctx, minst_make_2(MI_COPY, 2u, 0u, mop_vreg_def(dst), mop_preg_use(p_regs[i])));
        } else if (byval_sz[i] > 0u) {
            emit(&ctx, minst_make_2(MI_INARG_ADDR, 2u, 0u, mop_vreg_def(dst), mop_imm(p_offs[i])));
        } else {
            emit(&ctx, minst_make_2(MI_LOAD_INARG, 2u, 0u, mop_vreg_def(dst), mop_imm(p_offs[i])));
        }
    }
    free(byval_sz);
    free(grp_words);
    free(p_regs);
    free(p_offs);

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
    free(ctx.alloca_slot);
    pir_isel_free_func_maps(&maps);
    return ctx.ok;
}
