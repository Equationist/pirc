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

    /* O(N) fusion & value-use metadata */
    PirInstId *val_def_inst;
    uint32_t  *val_def_blk;
    uint32_t  *val_uses;
    uint8_t   *inst_fused;
    uint8_t   *is_fusion_root;
    uint8_t   *load_signed_ext;
} AvrISelCtx;

static uint8_t avr_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_I8) return 1u;
    return 2u;
}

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
    c->load_signed_ext = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    uint32_t *ptr_folded = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
    if (!c->val_def_inst || !c->val_def_blk || !c->val_uses ||
        !c->inst_fused || !c->is_fusion_root || !c->load_signed_ext || !ptr_folded) abort();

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
            const PirInst *inst = &fn->insts.data[iid];

            if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                if (!avr_is_progmem_ptr(pop) && pop->kind == PIR_OPER_VAL) {
                    uint8_t w = avr_val_width(inst->ty);
                    PirInstId piid = c->val_def_inst[pop->u.val];
                    if (piid != PIR_INVALID_ID) {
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
                    if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }
        }
    }

    /* Pass 2c: suppress PTR_ADD & ALLOCA_PTR whose every use folded into LOAD/STORE. */
    for (uint32_t iid = 0u; iid < ni; ++iid) {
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
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_ALLOCA_PTR && inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
        }
    }

    free(ptr_folded);
}

static void avr_free_fusion(AvrISelCtx *c) {
    free(c->val_def_inst);
    free(c->val_def_blk);
    free(c->val_uses);
    free(c->inst_fused);
    free(c->is_fusion_root);
    free(c->load_signed_ext);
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

static void isel_inst(AvrISelCtx *c, PirInstId iid, const PirInst *inst) {
    if (c->inst_fused && c->inst_fused[iid]) return;
    uint32_t loc = inst->loc_idx;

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
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            if (!has_trap && inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint16_t imm = pir_isel_eval_imm_u16(&inst->operands[1]);
                int16_t simm = is_add ? (int16_t)imm : (int16_t)(uint16_t)(0u - imm);
                emit(c, minst_make_3(MI_AVR_ADDI, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)simm)));
                return;
            }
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
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                MOpcode op = (inst->op == PIR_OP_AND) ? MI_AVR_ANDI
                           : (inst->op == PIR_OP_OR)  ? MI_AVR_ORI : MI_AVR_XORI;
                MInst ins = minst_make_3(op, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)pir_isel_eval_imm_u16(&inst->operands[1])));
                emit(c, ins);
            } else {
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
                const PirInst *cmp = &c->fn->insts.data[ciid];
                uint8_t cw = avr_val_width(cmp->ty);
                MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                const PirOperand *op_l = &cmp->operands[0];
                const PirOperand *op_r = &cmp->operands[1];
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
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG) {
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
    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, avr_vreg_spec, false, PIR_ISEL_ALLOCA_BY_INST, 1u, &maps);
    c.val_vreg    = maps.val_vreg;
    c.alloca_slot = maps.alloca_slot;
    c.blk_map     = maps.blk_map;

    /* Emit entry parameter marshaling in block 0. */
    c.cur_mblk = c.blk_map[0];
    uint32_t start_p = 0u;
    if (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && fn->param_count >= 1u) {
        uint64_t rsz = fn->cabi_ret.agg_size > 0u ? fn->cabi_ret.agg_size : (uint64_t)fn->cabi_ret.reg_count * 2u;
        uint32_t rslot = mfunc_add_slot(out_mf, rsz, 1u, false);
        c.multi_ret_vreg = c.val_vreg[fn->params[0].val_id];
        emit(&c, minst_make_3(MI_FRAME_ADDR, 2u, 0u,
            mop_vreg_def(c.multi_ret_vreg), mop_slot(rslot), mop_imm(0)));
        start_p = 1u;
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

    /* O(N) pre-scan fusion analysis (alloca/ptr_add address folding, cmp+br, sext(load i8)). */
    avr_analyze_fusion(&c);

    /* Select instructions for every PIR block. */
    for (uint32_t b = 0u; b < nb && c.ok; ++b) {
        c.cur_mblk = c.blk_map[b];
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && c.ok; ++j) {
            PirInstId iid = blk->insts.data[j];
            isel_inst(&c, iid, &fn->insts.data[iid]);
        }
    }

    avr_free_fusion(&c);
    pir_isel_free_func_maps(&maps);
    return c.ok;
}
