/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPARC 64-bit Big-Endian (SPARCv9) Instruction Selection (LIR -> MIR).
 *
 * Reuses MI_T2_* opcodes with 64-bit semantics (width = 1, 2, 4, 8).
 * Follows the exact SPARCv9 System V 64-bit ABI:
 *   - Unified 8-byte parameter slots (slot 0, 1, 2, ...):
 *       * GP/ptr in slot k: %o(k) (callee %i(k)) if k < 6, else stack [%fp+2175+k*8].
 *       * Non-variadic f64 in slot k: %f(2*k) if k < 16, else stack.
 *       * Non-variadic f32 in slot k: %f(2*k + 1) (odd single reg) if k < 16, else stack [slot+4].
 *       * Packed f32 struct pairs (abi_group_words == 2 or 4): %f(2*k), %f(2*k+1).
 *       * Variadic anonymous args (all scalar types including promoted f64): GP %o(k) / stack.
 *   - Returns:
 *       * Scalar int/ptr: %i0 (caller %o0).
 *       * Scalar f32/f64: %f0.
 *       * Multi-value returns (2..8 regs, <=32B): offset off -> %f(off/4) for FP, %i(off/8) for GP.
 *       * SRET (>32B): hidden ptr in slot 0 (%i0 / %o0), normal `ret; restore`.
 */

#include "backend/backend.h"
#include "backend/isel_common.h"
#include "analysis/cfg.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    const PirModule     *mod;
    const PirFunction   *fn;
    const PirTargetSpec *target;
    MFunc               *mf;
    PirDiag             *diag;
    MVReg               *val_vreg;
    uint32_t            *alloca_slot;
    uint32_t            *blk_map;
    uint32_t             cur_mblk;
    bool                 ok;

    /* O(N) fusion & value-use metadata */
    PirIselIntAnalysis ia;
    PirInstId *val_def_inst;
    uint32_t  *val_def_blk;
    uint32_t  *val_uses;
    uint8_t   *inst_fused;
    uint8_t   *is_fusion_root;
    PirInstId *div_for_rem;
} Sparc64ISelCtx;

static bool sp64_fits_simm13(int64_t v) {
    return v >= -4096 && v <= 4095;
}

static bool sp64_fits_simm11(int64_t v) {
    return v >= -1024 && v <= 1023;
}

static MCond sp64_swap_cond(MCond cc) {
    switch ((unsigned)cc) {
        case MCOND_LT: return MCOND_GT;
        case MCOND_LE: return MCOND_GE;
        case MCOND_GT: return MCOND_LT;
        case MCOND_GE: return MCOND_LE;
        case MCOND_CC: return MCOND_HI;
        case MCOND_LS: return MCOND_CS;
        case MCOND_HI: return MCOND_CC;
        case MCOND_CS: return MCOND_LS;
        default:       return cc;
    }
}

static bool sp64_op_is_zero_int(const PirOperand *op) {
    return op->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u64(op) == 0u;
}

static int64_t sp64_ext_imm64(const PirOperand *op, uint8_t w, bool is_signed) {
    uint64_t raw = pir_isel_eval_imm_u64(op);
    if (w == 1u) return is_signed ? (int64_t)(int8_t)raw  : (int64_t)(raw & 0xFFu);
    if (w == 2u) return is_signed ? (int64_t)(int16_t)raw : (int64_t)(raw & 0xFFFFu);
    if (w == 4u) return is_signed ? (int64_t)(int32_t)raw : (int64_t)(raw & 0xFFFFFFFFu);
    return (int64_t)raw;
}

static int64_t sp64_ptr_add_imm(const PirInst *pa) {
    uint64_t raw = pir_isel_eval_imm_u64(&pa->operands[1]);
    if (pa->ty.kind == PIR_TYPE_SCALAR && pa->ty.u.scalar == PIR_SCALAR_I32) {
        return (int64_t)(int32_t)(uint32_t)raw;
    }
    return (int64_t)raw;
}

static bool sp64_mem_is_unaligned(uint8_t w, uint32_t align) {
    return align > 0u && align < w;
}

static uint8_t sp64_val_width(PirType t) {
    if (t.kind != PIR_TYPE_SCALAR) return 8u;
    switch (t.u.scalar) {
        case PIR_SCALAR_I8:   return 1u;
        case PIR_SCALAR_I16:  return 2u;
        case PIR_SCALAR_I32:  return 4u;
        case PIR_SCALAR_I64:  return 8u;
        case PIR_SCALAR_F32:  return 4u;
        case PIR_SCALAR_F64:  return 8u;
        case PIR_SCALAR_PTR:  return 8u;
        case PIR_SCALAR_VOID: return 0u;
        case PIR_SCALAR_I128:
        case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST: return 8u;
    }
    return 8u;
}

static void emit(Sparc64ISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(Sparc64ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 8u);
}

static MVReg new_fp(Sparc64ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes == 8u ? 8u : 4u);
}

static void emit_li(Sparc64ISelCtx *c, MVReg dst, uint64_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_LI, 8u, loc, mop_vreg_def(dst), mop_imm((int64_t)val)));
}

static void emit_copy(Sparc64ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_copy_v2p(Sparc64ISelCtx *c, MPReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_preg_def(dst), mop_vreg_use(src)));
}

static void emit_copy_p2v(Sparc64ISelCtx *c, MVReg dst, MPReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_preg_use(src)));
}

static void emit_ext(Sparc64ISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
    if (from_w >= 8u) {
        emit_copy(c, dst, src, 8u, loc);
        return;
    }
    MInst e = minst_make_2(MI_T2_EXT, from_w, loc, mop_vreg_def(dst), mop_vreg_use(src));
    e.is_signed = is_signed;
    emit(c, e);
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls) {
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_func = sm.is_func; *out_is_tls = sm.is_tls;
}

static void emit_sym_addr(Sparc64ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    emit(c, minst_make_2(MI_T2_SYM_ADDR, 8u, loc,
        mop_vreg_def(dst), mop_sym(name, is_func ? 0 : offset, is_func, is_tls, false)));
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit_copy(c, t, dst, 8u, loc);
        emit(c, minst_make_3(MI_T2_ADDI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(offset)));
    }
}

static void emit_load_imm_fp(Sparc64ISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_LOAD_IMM_FP, w, loc, mop_vreg_def(dst), mop_imm((int64_t)bits)));
}

static MVReg mat_op(Sparc64ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, pir_isel_eval_imm_u64(op), loc);
            return r;
        }
        case PIR_OPER_IMM_FLOAT: {
            uint8_t w = (op->type.kind == PIR_TYPE_SCALAR && op->type.u.scalar == PIR_SCALAR_F64) ? 8u : 4u;
            MVReg r = new_fp(c, w);
            emit_load_imm_fp(c, r, op->u.imm_float.bits, w, loc);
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

static PirValueId sp64_canon_val(const Sparc64ISelCtx *c, PirValueId v) {
    return (c->ia.val_alias && v < c->ia.nv) ? c->ia.val_alias[v] : v;
}

static bool sp64_same_int_op(const Sparc64ISelCtx *c, const PirOperand *a, const PirOperand *b) {
    if (a->kind != b->kind) return false;
    if (a->kind == PIR_OPER_VAL) {
        return sp64_canon_val(c, a->u.val) == sp64_canon_val(c, b->u.val);
    }
    if (a->kind == PIR_OPER_IMM_INT) {
        return pir_isel_eval_imm_u64(a) == pir_isel_eval_imm_u64(b);
    }
    return false;
}

static bool sp64_op_has_zext(const Sparc64ISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w >= 8u) return true;
    if (op->kind == PIR_OPER_IMM_INT) {
        uint64_t mask = (w == 1u) ? UINT64_C(0xFF)
                      : (w == 2u) ? UINT64_C(0xFFFF) : UINT64_C(0xFFFFFFFF);
        return pir_isel_eval_imm_u64(op) <= mask;
    }
    if (op->kind == PIR_OPER_VAL && c->ia.props && op->u.val < c->ia.nv) {
        PirValueId cv = sp64_canon_val(c, op->u.val);
        if (pir_vprop_has_zext(c->ia.props[cv], w)) return true;
    }
    return false;
}

static bool sp64_op_has_sext(const Sparc64ISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w >= 8u) return true;
    if (op->kind == PIR_OPER_IMM_INT) {
        int64_t sv = (int64_t)pir_isel_eval_imm_u64(op);
        if (w == 1u) return sv >= INT8_MIN  && sv <= INT8_MAX;
        if (w == 2u) return sv >= INT16_MIN && sv <= INT16_MAX;
        if (w == 4u) return sv >= INT32_MIN && sv <= INT32_MAX;
        return true;
    }
    if (op->kind == PIR_OPER_VAL && c->ia.props && op->u.val < c->ia.nv) {
        PirValueId cv = sp64_canon_val(c, op->u.val);
        if (pir_vprop_has_sext(c->ia.props[cv], w)) return true;
    }
    return false;
}

static bool sp64_op_needs_ext(const Sparc64ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed) {
    if (w >= 8u || op->kind == PIR_OPER_IMM_INT) return false;
    return is_signed ? !sp64_op_has_sext(c, op, w) : !sp64_op_has_zext(c, op, w);
}

static MVReg mat_ext(Sparc64ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (w < 8u && op->kind == PIR_OPER_IMM_INT) {
        MVReg r = new_gp(c);
        emit_li(c, r, (uint64_t)sp64_ext_imm64(op, w, is_signed), loc);
        return r;
    }
    if (w < 8u && (is_signed ? sp64_op_has_sext(c, op, w) : sp64_op_has_zext(c, op, w))) {
        return mat_op(c, op, loc);
    }
    MVReg v = mat_op(c, op, loc);
    if (w >= 8u) return v;
    MVReg r = new_gp(c);
    emit_ext(c, r, v, w, is_signed, loc);
    return r;
}

static bool sp64_can_fuse_cmp_select(const Sparc64ISelCtx *c, const PirInst *sel, const PirInst *cmp) {
    if (pir_isel_is_fp_type(sel->ty)) return false;
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U) return false;
    uint8_t cw = sp64_val_width(cmp->operands[0].type);
    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
    bool imm_s = is_s || (cw == 4u && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE));

    bool op1_imm = (cmp->operands[1].kind == PIR_OPER_IMM_INT &&
                    sp64_fits_simm13(sp64_ext_imm64(&cmp->operands[1], cw, imm_s)));
    bool op0_imm = (!op1_imm && cmp->operands[0].kind == PIR_OPER_IMM_INT &&
                    sp64_fits_simm13(sp64_ext_imm64(&cmp->operands[0], cw, imm_s)));
    const PirOperand *lhs_op = op0_imm ? &cmp->operands[1] : &cmp->operands[0];
    const PirOperand *rhs_op = op0_imm ? &cmp->operands[0] : &cmp->operands[1];
    bool rhs_is_imm = (op1_imm || op0_imm);

    PirValueId seen[4];
    uint32_t nseen = 0u;
    uint32_t distinct = 0u;

    const PirOperand *gp_ops[4];
    bool gp_fresh[4];
    uint32_t ngp = 0u;

    gp_ops[ngp] = lhs_op;
    gp_fresh[ngp] = (cw != 4u) && sp64_op_needs_ext(c, lhs_op, cw, is_s);
    ngp++;

    if (!rhs_is_imm) {
        gp_ops[ngp] = rhs_op;
        gp_fresh[ngp] = (cw != 4u) && sp64_op_needs_ext(c, rhs_op, cw, is_s);
        ngp++;
    }

    const PirOperand *tv = &sel->operands[1];
    if (!(tv->kind == PIR_OPER_IMM_INT && sp64_fits_simm11((int64_t)pir_isel_eval_imm_u64(tv)))) {
        gp_ops[ngp] = tv;
        gp_fresh[ngp] = false;
        ngp++;
    }

    const PirOperand *fv = &sel->operands[2];
    if (!(fv->kind == PIR_OPER_IMM_INT && sp64_fits_simm11((int64_t)pir_isel_eval_imm_u64(fv)))) {
        gp_ops[ngp] = fv;
        gp_fresh[ngp] = false;
        ngp++;
    }

    for (uint32_t k = 0u; k < ngp; ++k) {
        if (gp_fresh[k] || gp_ops[k]->kind != PIR_OPER_VAL) {
            distinct++;
            continue;
        }
        PirValueId v = sp64_canon_val(c, gp_ops[k]->u.val);
        bool dup = false;
        for (uint32_t m = 0u; m < nseen; ++m) {
            if (seen[m] == v) { dup = true; break; }
        }
        if (!dup) {
            if (nseen < 4u) seen[nseen++] = v;
            distinct++;
        }
    }
    return distinct <= 3u;
}

static void sp64_analyze_fusion(Sparc64ISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;

    c->val_def_inst    = (PirInstId *)malloc(((size_t)nv + 1u) * sizeof(PirInstId));
    c->val_def_blk     = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    c->val_uses        = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    c->inst_fused      = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->is_fusion_root  = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    c->div_for_rem     = (PirInstId *)malloc(((size_t)ni + 1u) * sizeof(PirInstId));
    uint32_t *ptr_folded  = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
    uint8_t  *val_is_base = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    if (!c->val_def_inst || !c->val_def_blk || !c->val_uses ||
        !c->inst_fused || !c->is_fusion_root || !c->div_for_rem || !ptr_folded || !val_is_base) abort();

    if (c->ia.inst_fused && ni > 0u) {
        memcpy(c->inst_fused, c->ia.inst_fused, (size_t)ni * sizeof(uint8_t));
    }
    for (uint32_t v = 0u; v <= nv; ++v) {
        c->val_def_inst[v] = PIR_INVALID_ID;
        c->val_def_blk[v]  = UINT32_MAX;
    }
    for (uint32_t i = 0u; i <= ni; ++i) {
        c->div_for_rem[i] = PIR_INVALID_ID;
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            uint32_t rc = pir_inst_result_count(inst);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId rv = pir_inst_result(inst, r);
                if (rv != PIR_INVALID_ID && rv < nv) {
                    c->val_def_inst[rv] = iid;
                    c->val_def_blk[rv]  = b;
                }
            }
            for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                    c->val_uses[sp64_canon_val(c, inst->operands[k].u.val)]++;
                }
            }
            uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                        : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < inst->targets[t].arg_count; ++a) {
                    if (inst->targets[t].args[a].kind == PIR_OPER_VAL &&
                        inst->targets[t].args[a].u.val < nv) {
                        c->val_uses[sp64_canon_val(c, inst->targets[t].args[a].u.val)]++;
                    }
                }
            }
            for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                const PirBranchTarget *bt = &inst->switch_cases[k].target;
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                        c->val_uses[sp64_canon_val(c, bt->args[a].u.val)]++;
                    }
                }
            }
        }
    }

    /* Pass 2b: mem address folding, cmp/fcmp+br, cmp+select, same-block div+rem CSE */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];

            if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                PirType mty = (inst->op == PIR_OP_LOAD) ? inst->ty : inst->operands[0].type;
                uint8_t mw  = sp64_val_width(mty);
                if (!sp64_mem_is_unaligned(mw, inst->align)) {
                    const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                    if (pop->kind == PIR_OPER_VAL) {
                        PirValueId pv = sp64_canon_val(c, pop->u.val);
                        PirInstId piid = c->val_def_inst[pv];
                        if (piid != PIR_INVALID_ID) {
                            const PirInst *pi = &fn->insts.data[piid];
                            if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                                c->alloca_slot[pv] != UINT32_MAX) {
                                ptr_folded[piid]++;
                            } else if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                                       pi->operands[1].kind == PIR_OPER_IMM_INT) {
                                PirIselConstPtrChain chain;
                                pir_isel_trace_const_ptr_chain(fn, c->ia.val_alias, c->val_def_inst, pv,
                                                               -4096, 4095, NULL, NULL, NULL, &chain);
                                if (chain.steps > 0u) {
                                    ptr_folded[piid]++;
                                    PirInstId biid = c->val_def_inst[chain.base_val];
                                    bool is_al = (biid != PIR_INVALID_ID &&
                                                  fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                                  c->alloca_slot && c->alloca_slot[chain.base_val] != UINT32_MAX);
                                    if (!is_al && chain.base_val < nv) val_is_base[chain.base_val] = 1u;
                                }
                            } else if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                                       pi->operands[1].kind == PIR_OPER_VAL) {
                                ptr_folded[piid]++;
                            }
                        }
                    }
                }
            }

            if (inst->op == PIR_OP_BR && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = sp64_canon_val(c, inst->operands[0].u.val);
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                    c->val_uses[cv] == 1u && !c->inst_fused[ciid] && !c->is_fusion_root[ciid]) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if ((cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) ||
                        (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE)) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }

            if (inst->op == PIR_OP_SELECT && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = sp64_canon_val(c, inst->operands[0].u.val);
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                    c->val_uses[cv] == 1u && !c->inst_fused[ciid] && !c->is_fusion_root[ciid]) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if (sp64_can_fuse_cmp_select(c, inst, cmp)) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }

            /* Same-block DIV + REM fusion: reuse quotient q (saves 2nd 28-cycle sdivx/udivx). */
            if (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U) {
                PirOpcode want_div = (inst->op == PIR_OP_REM_S) ? PIR_OP_DIV_S : PIR_OP_DIV_U;
                uint32_t start = (j > 32u) ? (j - 32u) : 0u;
                for (uint32_t k = j; k > start; --k) {
                    PirInstId diid = blk->insts.data[k - 1u];
                    const PirInst *di = &fn->insts.data[diid];
                    if (di->op == want_div && di->results[0] != PIR_INVALID_ID &&
                        di->ty.kind == inst->ty.kind &&
                        di->ty.u.scalar == inst->ty.u.scalar &&
                        sp64_same_int_op(c, &di->operands[0], &inst->operands[0]) &&
                        sp64_same_int_op(c, &di->operands[1], &inst->operands[1]) &&
                        pir_isel_div_rem_flags_compat(inst->op == PIR_OP_REM_S, di->flags, inst->flags)) {
                        c->div_for_rem[iid] = diid;
                        break;
                    }
                }
            }
        }
    }

    /* Pass 2c: suppress PTR_ADD chain & ALLOCA_PTR whose every use folded into LOAD/STORE. */
    for (uint32_t pass = 0u; pass < 8u; ++pass) {
        bool prog = false;
        for (uint32_t iid = 0u; iid < ni; ++iid) {
            if (c->inst_fused[iid]) continue;
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_PTR_ADD && inst->results[0] != PIR_INVALID_ID &&
                !val_is_base[sp64_canon_val(c, inst->results[0])] &&
                c->val_uses[inst->results[0]] > 0u &&
                ptr_folded[iid] == c->val_uses[inst->results[0]]) {
                c->inst_fused[iid] = 1u;
                prog = true;
                if (inst->operands[0].kind == PIR_OPER_VAL &&
                    inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    PirValueId bv = sp64_canon_val(c, inst->operands[0].u.val);
                    PirInstId biid = c->val_def_inst[bv];
                    if (biid != PIR_INVALID_ID &&
                        ((fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                          c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) ||
                         fn->insts.data[biid].op == PIR_OP_PTR_ADD)) {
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
        if (inst->op == PIR_OP_ALLOCA_PTR && inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
        }
    }

    free(ptr_folded);
    free(val_is_base);
}

static void sp64_free_fusion(Sparc64ISelCtx *c) {
    pir_isel_int_analysis_free(&c->ia);
    free(c->val_def_inst);
    free(c->val_def_blk);
    free(c->val_uses);
    free(c->inst_fused);
    free(c->is_fusion_root);
    free(c->div_for_rem);
    c->val_def_inst   = NULL;
    c->val_def_blk    = NULL;
    c->val_uses       = NULL;
    c->inst_fused     = NULL;
    c->is_fusion_root = NULL;
    c->div_for_rem    = NULL;
}

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((Sparc64ISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(Sparc64ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

static uint32_t resolve_edge_target(Sparc64ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                        c->val_vreg, bt, MI_T2_B, loc, mat_op_cb, c);
}

static void emit_fp_to_gp(Sparc64ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_VMOV_S2G, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_gp_to_fp(Sparc64ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_VMOV_G2S, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_bc_trap(Sparc64ISelCtx *c, MVReg a, MVReg b, MCond cond, uint32_t loc) {
    uint32_t b_trap = mfunc_new_block(c->mf, "trap");
    uint32_t b_ok   = mfunc_new_block(c->mf, "trap_ok");
    emit(c, minst_make_4(MI_T2_BC, 8u, loc,
        mop_vreg_use(a), mop_vreg_use(b), mop_cond(cond), mop_block(b_trap)));
    emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(b_ok)));
    mfunc_add_edge(c->mf, c->cur_mblk, b_trap);
    mfunc_add_edge(c->mf, c->cur_mblk, b_ok);
    c->cur_mblk = b_trap;
    MInst tr = minst_make(MI_T2_TRAP, 8u, loc);
    emit(c, tr);
    c->cur_mblk = b_ok;
}

static void emit_bci_trap(Sparc64ISelCtx *c, MVReg a, int64_t imm, MCond cond, uint32_t loc) {
    uint32_t b_trap = mfunc_new_block(c->mf, "trap");
    uint32_t b_ok   = mfunc_new_block(c->mf, "trap_ok");
    emit(c, minst_make_4(MI_T2_BCI, 8u, loc,
        mop_vreg_use(a), mop_imm(imm), mop_cond(cond), mop_block(b_trap)));
    emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(b_ok)));
    mfunc_add_edge(c->mf, c->cur_mblk, b_trap);
    mfunc_add_edge(c->mf, c->cur_mblk, b_ok);
    c->cur_mblk = b_trap;
    MInst tr = minst_make(MI_T2_TRAP, 8u, loc);
    emit(c, tr);
    c->cur_mblk = b_ok;
}

static void emit_div_ovf_trap(Sparc64ISelCtx *c, MVReg a, MVReg b, uint8_t w, uint32_t loc) {
    uint64_t min_u = (w == 1u) ? (uint64_t)(int64_t)INT8_MIN
                   : (w == 2u) ? (uint64_t)(int64_t)INT16_MIN
                   : (w == 4u) ? (uint64_t)(int64_t)INT32_MIN
                               : (uint64_t)INT64_MIN;
    MVReg cmin = new_gp(c), cm1 = new_gp(c);
    MVReg d1 = new_gp(c), d2 = new_gp(c), both = new_gp(c);
    emit_li(c, cmin, min_u, loc);
    emit_li(c, cm1, UINT64_MAX, loc);
    emit(c, minst_make_3(MI_T2_XOR, 8u, loc, mop_vreg_def(d1), mop_vreg_use(a), mop_vreg_use(cmin)));
    emit(c, minst_make_3(MI_T2_XOR, 8u, loc, mop_vreg_def(d2), mop_vreg_use(b), mop_vreg_use(cm1)));
    emit(c, minst_make_3(MI_T2_OR, 8u, loc, mop_vreg_def(both), mop_vreg_use(d1), mop_vreg_use(d2)));
    emit_bci_trap(c, both, 0, MCOND_EQ, loc);
}

static void emit_arith_trap(Sparc64ISelCtx *c, PirOpcode op, MVReg dst,
                            const PirOperand *op0, const PirOperand *op1,
                            uint8_t w, bool is_signed, uint32_t loc) {
    MVReg a = mat_ext(c, op0, w, is_signed, loc);
    MVReg b = mat_ext(c, op1, w, is_signed, loc);
    MOpcode mop = (op == PIR_OP_ADD) ? MI_T2_ADD
                : (op == PIR_OP_SUB) ? MI_T2_SUB : MI_T2_MUL;
    emit(c, minst_make_3(mop, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));

    if (w < 8u) {
        MVReg chk = new_gp(c);
        emit_ext(c, chk, dst, w, is_signed, loc);
        emit_bc_trap(c, dst, chk, MCOND_NE, loc);
        return;
    }
    if (op == PIR_OP_MUL) {
        /* 64-bit mul overflow check: if a != 0, catch (-1 * INT64_MIN) for signed,
         * then verify (dst / a) == b via hardware sdivx/udivx. */
        uint32_t b_nz = mfunc_new_block(c->mf, "mul_nz");
        uint32_t b_ok = mfunc_new_block(c->mf, "mul_ok");
        emit(c, minst_make_2(MI_T2_BR_Z, 8u, loc, mop_vreg_use(a), mop_block(b_ok)));
        emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(b_nz)));
        mfunc_add_edge(c->mf, c->cur_mblk, b_ok);
        mfunc_add_edge(c->mf, c->cur_mblk, b_nz);

        c->cur_mblk = b_nz;
        if (is_signed) {
            emit_div_ovf_trap(c, b, a, 8u, loc);
        }
        MVReg q = new_gp(c);
        MInst dv = minst_make_3(MI_T2_DIV, 8u, loc, mop_vreg_def(q), mop_vreg_use(dst), mop_vreg_use(a));
        dv.is_signed = is_signed;
        emit(c, dv);
        emit_bc_trap(c, q, b, MCOND_NE, loc);
        emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(b_ok)));
        mfunc_add_edge(c->mf, c->cur_mblk, b_ok);

        c->cur_mblk = b_ok;
        return;
    }
    if (!is_signed) {
        if (op == PIR_OP_ADD) emit_bc_trap(c, dst, a, MCOND_CC, loc);
        else                  emit_bc_trap(c, a, b, MCOND_CC, loc);
        return;
    }
    bool is_add = (op == PIR_OP_ADD);
    MVReg x1 = new_gp(c), x2 = new_gp(c), x3 = new_gp(c);
    emit(c, minst_make_3(MI_T2_XOR, 8u, loc, mop_vreg_def(x1),
        mop_vreg_use(is_add ? dst : a), mop_vreg_use(is_add ? a : b)));
    emit(c, minst_make_3(MI_T2_XOR, 8u, loc, mop_vreg_def(x2),
        mop_vreg_use(is_add ? dst : a), mop_vreg_use(is_add ? b : dst)));
    emit(c, minst_make_3(MI_T2_AND, 8u, loc, mop_vreg_def(x3), mop_vreg_use(x1), mop_vreg_use(x2)));
    emit_bci_trap(c, x3, 0, MCOND_LT, loc);
}

static uint32_t sp64_group_layout(uint32_t start_slot, uint32_t gw, const uint8_t *kw,
                                  uint32_t *out_slot, uint32_t *out_sub) {
    uint32_t cur_slot = start_slot;
    uint32_t cur_sub  = 0u;
    for (uint32_t k = 0u; k < gw; ++k) {
        out_slot[k] = cur_slot;
        out_sub[k]  = cur_sub;
        if (kw[k] == 8u) {
            cur_slot++;
            cur_sub = 0u;
        } else if (cur_sub == 0u && k + 1u < gw && kw[k + 1u] == 4u) {
            cur_sub = 4u;
        } else {
            cur_slot++;
            cur_sub = 0u;
        }
    }
    return cur_slot;
}

static void isel_call(Sparc64ISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_ind                       = csig.is_ind;
    bool is_variadic                  = csig.is_variadic;
    const PirParamDecl *callee_params = csig.params;
    uint32_t callee_param_count       = csig.param_count;
    PirType ret_ty                    = csig.ret_type;

    uint32_t first_arg = 1u;

    MVReg ind_target = MVREG_NONE;
    if (is_ind) {
        ind_target = mat_op(c, &inst->operands[0], loc);
    }

    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;
    uint32_t eff_fixed = callee_param_count;

    MVReg *arg_vregs = NULL;
    if (nargs > 0u) {
        arg_vregs = (MVReg *)malloc((size_t)nargs * sizeof(MVReg));
        if (!arg_vregs) abort();
        /* Pass 0: materialize & pre-convert all args (f32->f64, fp->gp for variadics, sext/zext)
         * BEFORE Pass 2 writes any physical %o0..%o5 / %f0..%f31 regs so regalloc cannot
         * clobber an already-populated arg reg with a conversion temporary! */
        uint32_t p0_slot = 0u;
        for (uint32_t i = 0u; i < nargs; ++i) {
            const PirOperand *op = &inst->operands[first_arg + i];
            const PirParamDecl *pd = (callee_params && i < callee_param_count) ? &callee_params[i] : NULL;
            bool is_va_anon = is_variadic && (i >= eff_fixed);
            bool fp = pir_isel_is_fp_type(op->type);
            uint8_t aw = sp64_val_width(op->type);

            uint32_t sa = (op->call_stack_align >= 16u) ? op->call_stack_align
                        : (!is_va_anon && pd && pd->abi_stack_align >= 16u) ? pd->abi_stack_align : 0u;
            if (sa >= 16u && (p0_slot & 1u) != 0u) p0_slot++;

            uint32_t gw = (op->call_group_words >= 2u) ? op->call_group_words
                        : (!is_va_anon && pd && pd->abi_group_words >= 2u) ? pd->abi_group_words : 0u;
            if (gw >= 2u && gw <= 4u && i + gw <= nargs) {
                uint8_t kw[4];
                uint32_t gslots[4], gsubs[4];
                for (uint32_t k = 0u; k < gw; ++k) {
                    kw[k] = sp64_val_width(inst->operands[first_arg + i + k].type);
                }
                p0_slot = sp64_group_layout(p0_slot, gw, kw, gslots, gsubs);
                for (uint32_t k = 0u; k < gw; ++k) {
                    const PirOperand *gop = &inst->operands[first_arg + i + k];
                    bool gfp = pir_isel_is_fp_type(gop->type);
                    MVReg gv = mat_op(c, gop, loc);
                    if (gfp && is_va_anon && gslots[k] < 6u) {
                        MVReg gpr = new_gp(c);
                        emit_fp_to_gp(c, gpr, gv, kw[k], loc);
                        gv = gpr;
                        if (kw[k] == 4u && gsubs[k] == 0u) {
                            MVReg shv = new_gp(c);
                            emit(c, minst_make_3(MI_T2_SHLI, 8u, loc,
                                mop_vreg_def(shv), mop_vreg_use(gv), mop_imm(32)));
                            gv = shv;
                        }
                    } else if (!gfp && kw[k] == 4u && gslots[k] < 6u) {
                        MVReg ev = new_gp(c);
                        if (gsubs[k] == 0u) {
                            emit(c, minst_make_3(MI_T2_SHLI, 8u, loc,
                                mop_vreg_def(ev), mop_vreg_use(gv), mop_imm(32)));
                        } else {
                            emit_ext(c, ev, gv, 4u, false, loc);
                        }
                        gv = ev;
                    }
                    arg_vregs[i + k] = gv;
                }
                /* If two GP elements (or variadic FP->GP elements) share the same
                 * 64-bit GP slot < 6, OR-merge them into one vreg so Pass 2 copies once. */
                for (uint32_t k = 0u; k < gw; ++k) {
                    if (arg_vregs[i + k] == MVREG_NONE) continue;
                    bool gfp_k = pir_isel_is_fp_type(inst->operands[first_arg + i + k].type);
                    if ((gfp_k && !is_va_anon) || gslots[k] >= 6u) continue;
                    for (uint32_t m = k + 1u; m < gw; ++m) {
                        if (arg_vregs[i + m] == MVREG_NONE) continue;
                        bool gfp_m = pir_isel_is_fp_type(inst->operands[first_arg + i + m].type);
                        if ((gfp_m && !is_va_anon) || gslots[m] != gslots[k]) continue;
                        MVReg merged = new_gp(c);
                        emit(c, minst_make_3(MI_T2_OR, 8u, loc,
                            mop_vreg_def(merged),
                            mop_vreg_use(arg_vregs[i + k]),
                            mop_vreg_use(arg_vregs[i + m])));
                        arg_vregs[i + k] = merged;
                        arg_vregs[i + m] = MVREG_NONE;
                    }
                }
                i += gw - 1u;
                continue;
            }
            MVReg v = mat_op(c, op, loc);
            if (is_va_anon && fp) {
                bool raw_f32_byval = (aw == 4u && op->call_stack_align == 4u);
                if (aw == 4u && !raw_f32_byval) {
                    MVReg f64r = new_fp(c, 8u);
                    MInst cv = minst_make_2(MI_T2_FCVT_F2F, 8u, loc, mop_vreg_def(f64r), mop_vreg_use(v));
                    cv.aux_width = 4u;
                    emit(c, cv);
                    v = f64r;
                }
                if (p0_slot < 6u) {
                    MVReg gpr = new_gp(c);
                    if (raw_f32_byval) {
                        emit_fp_to_gp(c, gpr, v, 4u, loc);
                        MVReg shv = new_gp(c);
                        emit(c, minst_make_3(MI_T2_SHLI, 8u, loc,
                            mop_vreg_def(shv), mop_vreg_use(gpr), mop_imm(32)));
                        v = shv;
                    } else {
                        emit_fp_to_gp(c, gpr, v, 8u, loc);
                        v = gpr;
                    }
                }
            } else if (!fp && aw < 8u) {
                if (p0_slot >= 6u || (pd && (pd->attrs & (PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u)) {
                    bool sext = pd && ((pd->attrs & PIR_PATTR_SIGNEXT) != 0u);
                    if (!(sext ? sp64_op_has_sext(c, op, aw) : sp64_op_has_zext(c, op, aw))) {
                        MVReg ev = new_gp(c);
                        emit_ext(c, ev, v, aw, sext, loc);
                        v = ev;
                    }
                }
            }
            arg_vregs[i] = v;
            p0_slot++;
        }
    }

    /* Pass 1: stack overflow args */
    uint32_t slot = 0u;
    uint64_t max_out = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *op = &inst->operands[first_arg + i];
        const PirParamDecl *pd = (callee_params && i < callee_param_count) ? &callee_params[i] : NULL;
        bool is_va_anon = is_variadic && (i >= eff_fixed);
        bool fp = pir_isel_is_fp_type(op->type);
        uint8_t aw = sp64_val_width(op->type);

        uint32_t sa = (op->call_stack_align >= 16u) ? op->call_stack_align
                    : (!is_va_anon && pd && pd->abi_stack_align >= 16u) ? pd->abi_stack_align : 0u;
        if (sa >= 16u && (slot & 1u) != 0u) slot++;

        uint32_t gw = (op->call_group_words >= 2u) ? op->call_group_words
                    : (!is_va_anon && pd && pd->abi_group_words >= 2u) ? pd->abi_group_words : 0u;
        if (gw >= 2u && gw <= 4u && i + gw <= nargs) {
            uint8_t kw[4];
            uint32_t gslots[4], gsubs[4];
            for (uint32_t k = 0u; k < gw; ++k) {
                kw[k] = sp64_val_width(inst->operands[first_arg + i + k].type);
            }
            slot = sp64_group_layout(slot, gw, kw, gslots, gsubs);
            for (uint32_t k = 0u; k < gw; ++k) {
                bool gfp = pir_isel_is_fp_type(inst->operands[first_arg + i + k].type);
                uint32_t reg_lim = (gfp && !is_va_anon) ? 16u : 6u;
                if (gslots[k] >= reg_lim) {
                    uint64_t soff = (uint64_t)(gslots[k] - 6u) * 8u + gsubs[k];
                    emit(c, minst_make_2(MI_STORE_OUTARG, kw[k], loc,
                        mop_vreg_use(arg_vregs[i + k]), mop_imm((int64_t)soff)));
                    uint64_t end_off = ((uint64_t)(gslots[k] - 6u) + 1u) * 8u;
                    if (end_off > max_out) max_out = end_off;
                }
            }
            i += gw - 1u;
            continue;
        }

        if (is_va_anon && fp) {
            bool raw_f32_byval = (aw == 4u && op->call_stack_align == 4u);
            if (slot >= 6u) {
                uint64_t soff = (uint64_t)(slot - 6u) * 8u;
                emit(c, minst_make_2(MI_STORE_OUTARG, raw_f32_byval ? 4u : 8u, loc,
                    mop_vreg_use(arg_vregs[i]), mop_imm((int64_t)soff)));
                if (soff + 8u > max_out) max_out = soff + 8u;
            }
            slot++;
            continue;
        }

        if (fp) {
            bool f32_lo = (aw == 4u) &&
                          ((op->call_stack_align == 4u) || (pd && pd->abi_stack_align == 4u));
            uint32_t sub = (aw == 4u && !f32_lo) ? 4u : 0u;
            if (slot >= 16u) {
                uint64_t soff = (uint64_t)(slot - 6u) * 8u + sub;
                emit(c, minst_make_2(MI_STORE_OUTARG, aw, loc,
                    mop_vreg_use(arg_vregs[i]), mop_imm((int64_t)soff)));
                uint64_t end_off = ((uint64_t)(slot - 6u) + 1u) * 8u;
                if (end_off > max_out) max_out = end_off;
            }
            slot++;
            continue;
        }

        if (slot >= 6u) {
            uint64_t soff = (uint64_t)(slot - 6u) * 8u;
            emit(c, minst_make_2(MI_STORE_OUTARG, 8u, loc,
                mop_vreg_use(arg_vregs[i]), mop_imm((int64_t)soff)));
            if (soff + 8u > max_out) max_out = soff + 8u;
        }
        slot++;
    }
    if (max_out > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = max_out;

    /* Pass 2: pure vreg->preg copies into %o0..%o5 and %f0..%f31 (no new vregs created here!) */
    slot = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *op = &inst->operands[first_arg + i];
        const PirParamDecl *pd = (callee_params && i < callee_param_count) ? &callee_params[i] : NULL;
        bool is_va_anon = is_variadic && (i >= eff_fixed);
        bool fp = pir_isel_is_fp_type(op->type);
        uint8_t aw = sp64_val_width(op->type);

        uint32_t sa = (op->call_stack_align >= 16u) ? op->call_stack_align
                    : (!is_va_anon && pd && pd->abi_stack_align >= 16u) ? pd->abi_stack_align : 0u;
        if (sa >= 16u && (slot & 1u) != 0u) slot++;

        uint32_t gw = (op->call_group_words >= 2u) ? op->call_group_words
                    : (!is_va_anon && pd && pd->abi_group_words >= 2u) ? pd->abi_group_words : 0u;
        if (gw >= 2u && gw <= 4u && i + gw <= nargs) {
            uint8_t kw[4];
            uint32_t gslots[4], gsubs[4];
            for (uint32_t k = 0u; k < gw; ++k) {
                kw[k] = sp64_val_width(inst->operands[first_arg + i + k].type);
            }
            slot = sp64_group_layout(slot, gw, kw, gslots, gsubs);
            for (uint32_t k = 0u; k < gw; ++k) {
                if (arg_vregs[i + k] == MVREG_NONE) continue;
                bool gfp = pir_isel_is_fp_type(inst->operands[first_arg + i + k].type);
                if (gfp && !is_va_anon) {
                    if (gslots[k] < 16u) {
                        MPReg fpreg = SPARC_F(gslots[k] * 2u + (gsubs[k] / 4u));
                        emit_copy_v2p(c, fpreg, arg_vregs[i + k], kw[k], loc);
                    }
                } else if (gslots[k] < 6u) {
                    emit_copy_v2p(c, SPARC_O(gslots[k]), arg_vregs[i + k], 8u, loc);
                }
            }
            i += gw - 1u;
            continue;
        }

        if (is_va_anon && fp) {
            if (slot < 6u) {
                emit_copy_v2p(c, SPARC_O(slot), arg_vregs[i], 8u, loc);
            }
            slot++;
            continue;
        }

        if (fp) {
            bool f32_lo = (aw == 4u) &&
                          ((op->call_stack_align == 4u) || (pd && pd->abi_stack_align == 4u));
            if (slot < 16u) {
                MPReg fpreg = (aw == 4u && !f32_lo) ? SPARC_F(slot * 2u + 1u) : SPARC_F(slot * 2u);
                emit_copy_v2p(c, fpreg, arg_vregs[i], aw, loc);
            }
            slot++;
            continue;
        }

        if (slot < 6u) {
            emit_copy_v2p(c, SPARC_O(slot), arg_vregs[i], 8u, loc);
        }
        slot++;
    }

    if (is_ind) {
        MInst cl = minst_make_1(MI_T2_CALL_IND, 8u, loc, mop_vreg_use(ind_target));
        cl.is_call = true;
        emit(c, cl);
    } else {
        MInst cl = minst_make_1(MI_T2_CALL, 8u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        cl.is_call = true;
        emit(c, cl);
    }

    /* Collect return value(s) */
    uint32_t rc = pir_inst_result_count(inst);
    if (rc >= 2u) {
        if (rc > 8u) rc = 8u;
        uint64_t offs[8];
        PirType  rts[8];
        uint8_t  rws[8];
        MVReg    raws[8];
        uint64_t off = 0u;
        for (uint32_t k = 0u; k < rc; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            PirType rt = (rvid != PIR_INVALID_ID) ? c->fn->values.data[rvid].type
                       : csig.callee_fn  ? pir_fn_ret_type(csig.callee_fn, k)
                       : csig.callee_sig ? pir_sig_ret_type(csig.callee_sig, k)
                       : pir_type_scalar(PIR_SCALAR_I64);
            uint8_t rw = sp64_val_width(rt);
            if (rw == 0u) rw = 8u;
            off = (off + (uint64_t)rw - 1u) & ~((uint64_t)rw - 1u);
            offs[k] = off;
            rts[k]  = rt;
            rws[k]  = rw;
            off += (uint64_t)rw;
        }
        for (uint32_t k = 0u; k < rc; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            if (rvid == PIR_INVALID_ID) { raws[k] = MVREG_NONE; continue; }
            MVReg dst = c->val_vreg[rvid];
            if (pir_isel_is_fp_type(rts[k])) {
                emit_copy_p2v(c, dst, SPARC_F((uint32_t)(offs[k] / 4u)), rws[k], loc);
                raws[k] = dst;
            } else if (rws[k] == 4u && (offs[k] % 8u) == 0u) {
                raws[k] = new_gp(c);
                emit_copy_p2v(c, raws[k], SPARC_O((uint32_t)(offs[k] / 8u)), 8u, loc);
            } else {
                emit_copy_p2v(c, dst, SPARC_O((uint32_t)(offs[k] / 8u)), 8u, loc);
                raws[k] = dst;
            }
        }
        for (uint32_t k = 0u; k < rc; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            if (rvid == PIR_INVALID_ID) continue;
            if (!pir_isel_is_fp_type(rts[k]) && rws[k] == 4u && (offs[k] % 8u) == 0u) {
                emit(c, minst_make_3(MI_T2_LSRI, 8u, loc,
                    mop_vreg_def(c->val_vreg[rvid]), mop_vreg_use(raws[k]), mop_imm(32)));
            }
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (pir_isel_is_fp_type(ret_ty)) {
            if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) {
                c->mf->vregs.data[dst].hint_preg = SPARC_F(0u);
            }
            emit_copy_p2v(c, dst, SPARC_F(0u), sp64_val_width(ret_ty), loc);
        } else {
            if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) {
                c->mf->vregs.data[dst].hint_preg = SPARC_O(0u);
            }
            emit_copy_p2v(c, dst, SPARC_O(0u), 8u, loc);
        }
    }

    free(arg_vregs);
}

static void isel_inst(Sparc64ISelCtx *c, PirInstId iid, const PirInst *inst) {
    if (c->inst_fused && c->inst_fused[iid]) return;
    uint32_t loc = inst->loc_idx;
    uint8_t  w   = sp64_val_width(inst->ty);

    switch ((int)inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            const PirOperand *op = &inst->operands[0];
            if (op->kind == PIR_OPER_IMM_FLOAT ||
                (op->kind == PIR_OPER_UNDEF && pir_isel_is_fp_type(inst->ty))) {
                emit_load_imm_fp(c, dst, op->kind == PIR_OPER_IMM_FLOAT ? op->u.imm_float.bits : 0u, w, loc);
            } else if (op->kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, op->u.sym.name, op->u.sym.offset, loc);
            } else if (op->kind == PIR_OPER_VAL) {
                emit_copy(c, dst, c->val_vreg[op->u.val], pir_isel_is_fp_type(inst->ty) ? w : 8u, loc);
            } else {
                emit_li(c, dst, pir_isel_eval_imm_u64(op), loc);
            }
            break;
        }

        case PIR_OP_COPY: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, pir_isel_is_fp_type(inst->ty) ? w : 8u, loc);
            break;
        }

        case PIR_OP_ADDR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            break;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit_copy_p2v(c, dst, SPARC_SP, 8u, loc);
            break;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy_v2p(c, SPARC_SP, src, 8u, loc);
            break;
        }

        case PIR_OP_ALLOCA_PTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint32_t sid = c->alloca_slot[inst->results[0]];
            emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc, mop_vreg_def(dst), mop_slot(sid), mop_imm(0)));
            break;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t szw = sp64_val_width(inst->operands[0].type);
            MVReg sz  = (szw < 8u) ? mat_ext(c, &inst->operands[0], szw, false, loc)
                                   : mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_3(MI_T2_ADJ_SP, 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(sz), mop_imm((int64_t)(inst->align > 16u ? inst->align : 16u))));
            break;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = sp64_ptr_add_imm(inst);
                if (imm == 0) {
                    emit_copy(c, dst, base, 8u, loc);
                } else {
                    MInst ad = minst_make_3(MI_T2_ADDI, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_imm(imm));
                    emit(c, ad);
                }
            } else {
                uint8_t ow = (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_I32)
                             ? 4u : sp64_val_width(inst->operands[1].type);
                MVReg off = mat_ext(c, &inst->operands[1], ow, true, loc);
                emit(c, minst_make_3(MI_T2_ADD, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off)));
            }
            break;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            bool is_s  = (!is_fp && c->ia.load_signed_ext && iid < c->ia.ni &&
                          c->ia.load_signed_ext[iid] != 0u);
            uint8_t al = (inst->align > 0u && inst->align < 255u) ? (uint8_t)inst->align : w;
            if (!sp64_mem_is_unaligned(w, inst->align) &&
                inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                PirValueId pv = sp64_canon_val(c, inst->operands[0].u.val);
                PirInstId piid = c->val_def_inst[pv];
                if (piid != PIR_INVALID_ID) {
                    const PirInst *pi = &c->fn->insts.data[piid];
                    if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                        c->alloca_slot[pv] != UINT32_MAX) {
                        MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                            mop_vreg_def(dst), mop_slot(c->alloca_slot[pv]), mop_imm(0));
                        ld.is_signed = is_s;
                        emit(c, ld);
                        break;
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_IMM_INT) {
                        PirIselConstPtrChain chain;
                        pir_isel_trace_const_ptr_chain(c->fn, c->ia.val_alias, c->val_def_inst, pv,
                                                       -4096, 4095, NULL, NULL, NULL, &chain);
                        if (chain.steps > 0u) {
                            PirValueId bv = chain.base_val;
                            PirInstId biid = c->val_def_inst[bv];
                            if (biid != PIR_INVALID_ID &&
                                c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                                MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                                    mop_vreg_def(dst), mop_slot(c->alloca_slot[bv]), mop_imm(chain.disp));
                                ld.is_signed = is_s;
                                emit(c, ld);
                                break;
                            }
                            const PirOperand *bop = &c->fn->insts.data[chain.chain_iids[chain.steps - 1u]].operands[0];
                            MVReg base = mat_op(c, bop, loc);
                            MInst ld = minst_make_3(is_fp ? MI_T2_VLD : MI_T2_LD, w, loc,
                                mop_vreg_def(dst), mop_vreg_use(base), mop_imm(chain.disp));
                            ld.is_signed = is_s;
                            ld.aux_width = al;
                            emit(c, ld);
                            break;
                        }
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_VAL &&
                        c->inst_fused && c->inst_fused[piid]) {
                        MVReg base = mat_op(c, &pi->operands[0], loc);
                        uint8_t ow = (pi->ty.kind == PIR_TYPE_SCALAR && pi->ty.u.scalar == PIR_SCALAR_I32)
                                     ? 4u : sp64_val_width(pi->operands[1].type);
                        MVReg idx  = mat_ext(c, &pi->operands[1], ow, true, loc);
                        MInst ld = minst_make_4(MI_T2_LD_IDX, w, loc,
                            mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(idx), mop_imm(0));
                        ld.is_signed = is_s;
                        ld.aux_id    = is_fp ? 1u : 0u;
                        emit(c, ld);
                        break;
                    }
                }
            }
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            if (is_fp) {
                MInst ld = minst_make_3(MI_T2_VLD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
                ld.aux_width = al;
                emit(c, ld);
            } else {
                MInst ld = minst_make_3(MI_T2_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
                ld.is_signed = is_s;
                ld.aux_width = al;
                emit(c, ld);
            }
            break;
        }

        case PIR_OP_STORE: {
            bool is_fp = pir_isel_is_fp_type(inst->operands[0].type);
            uint8_t sw = sp64_val_width(inst->operands[0].type);
            uint8_t al = (inst->align > 0u && inst->align < 255u) ? (uint8_t)inst->align : sw;
            bool store_g0 = (!is_fp && sp64_op_is_zero_int(&inst->operands[0])) ||
                            (is_fp && inst->operands[0].kind == PIR_OPER_IMM_FLOAT &&
                             ((sw == 4u && (inst->operands[0].u.imm_float.bits & 0xFFFFFFFFu) == 0u) ||
                              (sw == 8u && inst->operands[0].u.imm_float.bits == 0u)));
            MOperand val_op = store_g0 ? mop_preg_use(SPARC_G0)
                                       : mop_vreg_use(mat_op(c, &inst->operands[0], loc));
            bool emit_fp_st = is_fp && !store_g0;

            if (!sp64_mem_is_unaligned(sw, inst->align) &&
                inst->operands[1].kind == PIR_OPER_VAL && c->val_def_inst) {
                PirValueId pv = sp64_canon_val(c, inst->operands[1].u.val);
                PirInstId piid = c->val_def_inst[pv];
                if (piid != PIR_INVALID_ID) {
                    const PirInst *pi = &c->fn->insts.data[piid];
                    if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                        c->alloca_slot[pv] != UINT32_MAX) {
                        emit(c, minst_make_3(MI_STORE_SLOT, sw, loc,
                            val_op, mop_slot(c->alloca_slot[pv]), mop_imm(0)));
                        break;
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_IMM_INT) {
                        PirIselConstPtrChain chain;
                        pir_isel_trace_const_ptr_chain(c->fn, c->ia.val_alias, c->val_def_inst, pv,
                                                       -4096, 4095, NULL, NULL, NULL, &chain);
                        if (chain.steps > 0u) {
                            PirValueId bv = chain.base_val;
                            PirInstId biid = c->val_def_inst[bv];
                            if (biid != PIR_INVALID_ID &&
                                c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                                emit(c, minst_make_3(MI_STORE_SLOT, sw, loc,
                                    val_op, mop_slot(c->alloca_slot[bv]), mop_imm(chain.disp)));
                                break;
                            }
                            const PirOperand *bop = &c->fn->insts.data[chain.chain_iids[chain.steps - 1u]].operands[0];
                            MVReg base = mat_op(c, bop, loc);
                            MInst st = minst_make_3(emit_fp_st ? MI_T2_VST : MI_T2_ST, sw, loc,
                                val_op, mop_vreg_use(base), mop_imm(chain.disp));
                            st.aux_width = al;
                            emit(c, st);
                            break;
                        }
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_VAL &&
                        c->inst_fused && c->inst_fused[piid]) {
                        MVReg base = mat_op(c, &pi->operands[0], loc);
                        uint8_t ow = (pi->ty.kind == PIR_TYPE_SCALAR && pi->ty.u.scalar == PIR_SCALAR_I32)
                                     ? 4u : sp64_val_width(pi->operands[1].type);
                        MVReg idx  = mat_ext(c, &pi->operands[1], ow, true, loc);
                        MInst st = minst_make_4(MI_T2_ST_IDX, sw, loc,
                            val_op, mop_vreg_use(base), mop_vreg_use(idx), mop_imm(0));
                        st.aux_id = emit_fp_st ? 1u : 0u;
                        emit(c, st);
                        break;
                    }
                }
            }
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            MInst st = minst_make_3(emit_fp_st ? MI_T2_VST : MI_T2_ST, sw, loc,
                val_op, mop_vreg_use(ptr), mop_imm(0));
            st.aux_width = al;
            emit(c, st);
            break;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_add = (inst->op == PIR_OP_ADD);
            if ((inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                emit_arith_trap(c, inst->op, dst, &inst->operands[0], &inst->operands[1],
                                w, (inst->flags & PIR_FLAG_TRAP_S) != 0u, loc);
                break;
            }
            if (!is_add && sp64_op_is_zero_int(&inst->operands[0])) {
                MVReg b = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_2(MI_T2_NEG, 8u, loc, mop_vreg_def(dst), mop_vreg_use(b)));
                break;
            }
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)pir_isel_eval_imm_u64(&inst->operands[1]);
                MVReg a = mat_op(c, &inst->operands[0], loc);
                if (imm == 0) {
                    emit_copy(c, dst, a, 8u, loc);
                    break;
                }
                if (is_add && sp64_fits_simm13(imm)) {
                    emit(c, minst_make_3(MI_T2_ADDI, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(a), mop_imm(imm)));
                    break;
                }
                if (!is_add && imm != INT64_MIN && sp64_fits_simm13(-imm)) {
                    emit(c, minst_make_3(MI_T2_ADDI, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(a), mop_imm(-imm)));
                    break;
                }
                if (!is_add && sp64_fits_simm13(imm)) {
                    emit(c, minst_make_3(MI_T2_SUB, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(a), mop_imm(imm)));
                    break;
                }
                MVReg b = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
                break;
            }
            if (is_add && inst->operands[0].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)pir_isel_eval_imm_u64(&inst->operands[0]);
                if (imm == 0) {
                    MVReg b = mat_op(c, &inst->operands[1], loc);
                    emit_copy(c, dst, b, 8u, loc);
                    break;
                }
                if (sp64_fits_simm13(imm)) {
                    MVReg b = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_3(MI_T2_ADDI, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(b), mop_imm(imm)));
                    break;
                }
            }
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
            break;
        }

        case PIR_OP_MUL: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if ((inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                emit_arith_trap(c, PIR_OP_MUL, dst, &inst->operands[0], &inst->operands[1],
                                w, (inst->flags & PIR_FLAG_TRAP_S) != 0u, loc);
                break;
            }
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)pir_isel_eval_imm_u64(&inst->operands[1]);
                if (sp64_fits_simm13(imm)) {
                    MVReg a = mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_3(MI_T2_MUL, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(a), mop_imm(imm)));
                    break;
                }
            } else if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)pir_isel_eval_imm_u64(&inst->operands[0]);
                if (sp64_fits_simm13(imm)) {
                    MVReg b = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_3(MI_T2_MUL, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(b), mop_imm(imm)));
                    break;
                }
            }
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(MI_T2_MUL, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
            break;
        }

        case PIR_OP_AND: case PIR_OP_OR: case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MOpcode mop  = (inst->op == PIR_OP_AND) ? MI_T2_AND
                         : (inst->op == PIR_OP_OR)  ? MI_T2_OR : MI_T2_XOR;
            MOpcode mopi = (inst->op == PIR_OP_AND) ? MI_T2_ANDI
                         : (inst->op == PIR_OP_OR)  ? MI_T2_ORI : MI_T2_XORI;
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)pir_isel_eval_imm_u64(&inst->operands[1]);
                if (sp64_fits_simm13(imm)) {
                    MVReg a = mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_3(mopi, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_imm(imm)));
                    break;
                }
            } else if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)pir_isel_eval_imm_u64(&inst->operands[0]);
                if (sp64_fits_simm13(imm)) {
                    MVReg b = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_3(mopi, 8u, loc, mop_vreg_def(dst), mop_vreg_use(b), mop_imm(imm)));
                    break;
                }
            }
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(mop, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
            break;
        }

        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_shl = (inst->op == PIR_OP_SHL);
            bool is_sar = (inst->op == PIR_OP_SAR);
            bool is_32  = (w == 4u);
            uint32_t bits = (uint32_t)w * 8u;
            uint64_t mask = (uint64_t)(bits - 1u);
            /* SPARCv9 32-bit srl/sra ignore upper 32 bits, zero/sign-extend result to 64 bits,
             * and mask variable shift counts to 5 bits in hardware. */
            MVReg a = (is_shl || is_32) ? mat_op(c, &inst->operands[0], loc)
                                        : mat_ext(c, &inst->operands[0], w, is_sar, loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t raw = pir_isel_eval_imm_u64(&inst->operands[1]);
                if (w == 1u) raw &= 0xFFu;
                else if (w == 2u) raw &= 0xFFFFu;
                else if (w == 4u) raw &= 0xFFFFFFFFu;
                if ((inst->flags & PIR_FLAG_TRAP) != 0u && raw >= bits) {
                    MInst tr = minst_make(MI_T2_TRAP, 8u, loc);
                    emit(c, tr);
                    emit_li(c, dst, 0u, loc);
                    break;
                }
                uint32_t sh = (uint32_t)(raw & mask);
                if (sh == 0u && (is_shl || !is_32)) {
                    emit_copy(c, dst, a, 8u, loc);
                } else {
                    MOpcode sop = is_shl ? MI_T2_SHLI : is_sar ? MI_T2_ASRI : MI_T2_LSRI;
                    uint8_t sw  = (!is_shl && is_32) ? 4u : 8u;
                    emit(c, minst_make_3(sop, sw, loc,
                        mop_vreg_def(dst), mop_vreg_use(a), mop_imm((int64_t)sh)));
                }
                break;
            }
            MVReg b = ((inst->flags & PIR_FLAG_TRAP) != 0u)
                    ? mat_ext(c, &inst->operands[1], w, false, loc)
                    : mat_op(c, &inst->operands[1], loc);
            if ((inst->flags & PIR_FLAG_TRAP) != 0u) {
                emit_bci_trap(c, b, (int64_t)bits, MCOND_CS, loc);
            }
            MVReg cnt = b;
            if (w < 4u) {
                cnt = new_gp(c);
                emit(c, minst_make_3(MI_T2_ANDI, 8u, loc,
                    mop_vreg_def(cnt), mop_vreg_use(b), mop_imm((int64_t)mask)));
            }
            MOpcode mop = is_shl ? MI_T2_SHL : is_sar ? MI_T2_ASR : MI_T2_LSR;
            emit(c, minst_make_3(mop, is_32 ? 4u : 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(cnt)));
            break;
        }

        case PIR_OP_DIV_S: case PIR_OP_DIV_U:
        case PIR_OP_REM_S: case PIR_OP_REM_U: {
            bool is_s = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
            MVReg dst = c->val_vreg[inst->results[0]];
            if (is_rem && c->div_for_rem && c->div_for_rem[iid] != PIR_INVALID_ID) {
                const PirInst *di = &c->fn->insts.data[c->div_for_rem[iid]];
                MVReg a = mat_ext(c, &inst->operands[0], w, is_s, loc);
                MVReg q = c->val_vreg[di->results[0]];
                MVReg p = new_gp(c);
                if (inst->operands[1].kind == PIR_OPER_IMM_INT &&
                    sp64_fits_simm13(sp64_ext_imm64(&inst->operands[1], w, is_s))) {
                    int64_t imm = sp64_ext_imm64(&inst->operands[1], w, is_s);
                    emit(c, minst_make_3(MI_T2_MUL, 8u, loc, mop_vreg_def(p), mop_vreg_use(q), mop_imm(imm)));
                } else {
                    MVReg b = mat_ext(c, &inst->operands[1], w, is_s, loc);
                    emit(c, minst_make_3(MI_T2_MUL, 8u, loc, mop_vreg_def(p), mop_vreg_use(q), mop_vreg_use(b)));
                }
                emit(c, minst_make_3(MI_T2_SUB, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(p)));
                break;
            }
            MVReg a = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg b = mat_ext(c, &inst->operands[1], w, is_s, loc);
            if (is_s && (inst->flags & (PIR_FLAG_WRAP | PIR_FLAG_UNSAFE)) == 0u) {
                emit_div_ovf_trap(c, a, b, w, loc);
            }
            MVReg q = is_rem ? new_gp(c) : dst;
            MInst dv = minst_make_3(MI_T2_DIV, 8u, loc, mop_vreg_def(q), mop_vreg_use(a), mop_vreg_use(b));
            dv.is_signed = is_s;
            emit(c, dv);
            if (is_rem) {
                MVReg p = new_gp(c);
                emit(c, minst_make_3(MI_T2_MUL, 8u, loc, mop_vreg_def(p), mop_vreg_use(q), mop_vreg_use(b)));
                emit(c, minst_make_3(MI_T2_SUB, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(p)));
            }
            break;
        }

        case PIR_OP_TRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if ((w == 1u || w == 2u) && c->ia.demanded &&
                pir_isel_demanded_within_bytes(c->ia.demanded, c->ia.nv,
                                               sp64_canon_val(c, inst->results[0]), w)) {
                MVReg src = mat_op(c, &inst->operands[0], loc);
                emit_copy(c, dst, src, 8u, loc);
            } else {
                MVReg ext_r = mat_ext(c, &inst->operands[0], w, false, loc);
                emit_copy(c, dst, ext_r, 8u, loc);
            }
            break;
        }

        case PIR_OP_ZEXT: case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = sp64_val_width(inst->operands[0].type);
            MVReg ext_r = mat_ext(c, &inst->operands[0], sw, inst->op == PIR_OP_SEXT, loc);
            emit_copy(c, dst, ext_r, 8u, loc);
            break;
        }

        case PIR_OP_PTRTOINT: case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = sp64_val_width(inst->operands[0].type);
            MVReg a = (inst->op == PIR_OP_INTTOPTR && sw < 8u)
                    ? mat_ext(c, &inst->operands[0], sw, false, loc)
                    : mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, a, 8u, loc);
            break;
        }

        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            bool dst_fp = pir_isel_is_fp_type(inst->ty);
            bool src_fp = pir_isel_is_fp_type(inst->operands[0].type);
            if (dst_fp && !src_fp) {
                emit_gp_to_fp(c, dst, a, w, loc);
            } else if (!dst_fp && src_fp) {
                emit_fp_to_gp(c, dst, a, sp64_val_width(inst->operands[0].type), loc);
            } else {
                emit_copy(c, dst, a, dst_fp ? w : 8u, loc);
            }
            break;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t cw = sp64_val_width(inst->operands[0].type);
            bool is_32 = (cw == 4u);
            uint8_t cmp_w = is_32 ? 4u : 8u;
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            bool imm_s = is_s || (is_32 && (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE));
            MCond cc = pir_isel_icmp_to_mcond(inst->op);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = sp64_ext_imm64(&inst->operands[1], cw, imm_s);
                if (sp64_fits_simm13(imm)) {
                    MVReg a = is_32 ? mat_op(c, &inst->operands[0], loc)
                                    : mat_ext(c, &inst->operands[0], cw, is_s, loc);
                    emit(c, minst_make_4(MI_T2_CMPI_SET, cmp_w, loc,
                        mop_vreg_def(dst), mop_vreg_use(a), mop_imm(imm), mop_cond(cc)));
                    break;
                }
            } else if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                int64_t imm = sp64_ext_imm64(&inst->operands[0], cw, imm_s);
                if (sp64_fits_simm13(imm)) {
                    MVReg b = is_32 ? mat_op(c, &inst->operands[1], loc)
                                    : mat_ext(c, &inst->operands[1], cw, is_s, loc);
                    emit(c, minst_make_4(MI_T2_CMPI_SET, cmp_w, loc,
                        mop_vreg_def(dst), mop_vreg_use(b), mop_imm(imm), mop_cond(sp64_swap_cond(cc))));
                    break;
                }
            }
            MVReg a = is_32 ? mat_op(c, &inst->operands[0], loc)
                            : mat_ext(c, &inst->operands[0], cw, is_s, loc);
            MVReg b = is_32 ? mat_op(c, &inst->operands[1], loc)
                            : mat_ext(c, &inst->operands[1], cw, is_s, loc);
            emit(c, minst_make_4(MI_T2_CMP_SET, cmp_w, loc,
                mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b), mop_cond(cc)));
            break;
        }

        case PIR_OP_SELECT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (c->is_fusion_root && c->is_fusion_root[iid] && inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId ciid = c->val_def_inst[sp64_canon_val(c, inst->operands[0].u.val)];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                uint8_t cw = sp64_val_width(cmp->operands[0].type);
                bool is_32 = (cw == 4u);
                bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                             cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                bool imm_s = is_s || (is_32 && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE));
                MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                bool op1_imm = (cmp->operands[1].kind == PIR_OPER_IMM_INT &&
                                sp64_fits_simm13(sp64_ext_imm64(&cmp->operands[1], cw, imm_s)));
                bool op0_imm = (!op1_imm && cmp->operands[0].kind == PIR_OPER_IMM_INT &&
                                sp64_fits_simm13(sp64_ext_imm64(&cmp->operands[0], cw, imm_s)));
                MVReg lhs;
                MOperand rop;
                if (op1_imm) {
                    lhs = is_32 ? mat_op(c, &cmp->operands[0], loc)
                                : mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                    rop = mop_imm(sp64_ext_imm64(&cmp->operands[1], cw, imm_s));
                } else if (op0_imm) {
                    lhs = is_32 ? mat_op(c, &cmp->operands[1], loc)
                                : mat_ext(c, &cmp->operands[1], cw, is_s, loc);
                    rop = mop_imm(sp64_ext_imm64(&cmp->operands[0], cw, imm_s));
                    cc  = sp64_swap_cond(cc);
                } else {
                    lhs = is_32 ? mat_op(c, &cmp->operands[0], loc)
                                : mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                    rop = mop_vreg_use(is_32 ? mat_op(c, &cmp->operands[1], loc)
                                             : mat_ext(c, &cmp->operands[1], cw, is_s, loc));
                }
                MOperand tv_op;
                if (inst->operands[1].kind == PIR_OPER_IMM_INT &&
                    sp64_fits_simm11((int64_t)pir_isel_eval_imm_u64(&inst->operands[1]))) {
                    tv_op = mop_imm((int64_t)pir_isel_eval_imm_u64(&inst->operands[1]));
                } else {
                    tv_op = mop_vreg_use(mat_op(c, &inst->operands[1], loc));
                }
                MOperand fv_op;
                if (inst->operands[2].kind == PIR_OPER_IMM_INT &&
                    sp64_fits_simm11((int64_t)pir_isel_eval_imm_u64(&inst->operands[2]))) {
                    fv_op = mop_imm((int64_t)pir_isel_eval_imm_u64(&inst->operands[2]));
                } else {
                    fv_op = mop_vreg_use(mat_op(c, &inst->operands[2], loc));
                }
                MInst cs = minst_make(MI_T2_CMP_SELECT, is_32 ? 4u : 8u, loc);
                cs.aux_id   = (uint32_t)cc;
                cs.op_count = 5u;
                cs.ops[0]   = mop_vreg_def(dst);
                cs.ops[1]   = mop_vreg_use(lhs);
                cs.ops[2]   = rop;
                cs.ops[3]   = tv_op;
                cs.ops[4]   = fv_op;
                emit(c, cs);
                break;
            }
            MVReg cond = mat_op(c, &inst->operands[0], loc);
            MVReg tv = mat_op(c, &inst->operands[1], loc);
            MVReg fv = mat_op(c, &inst->operands[2], loc);
            bool fp = pir_isel_is_fp_type(inst->ty);
            emit(c, minst_make_4(fp ? MI_T2_FSELECT : MI_T2_SELECT, fp ? w : 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv)));
            break;
        }

        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            MOpcode mop = (inst->op == PIR_OP_FADD) ? MI_T2_FADD
                        : (inst->op == PIR_OP_FSUB) ? MI_T2_FSUB
                        : (inst->op == PIR_OP_FMUL) ? MI_T2_FMUL : MI_T2_FDIV;
            emit(c, minst_make_3(mop, w, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
            break;
        }

        case PIR_OP_FNEG:
        case PIR_OP_FABS:
        case PIR_OP_FSQRT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MOpcode fop = (inst->op == PIR_OP_FNEG) ? MI_T2_FNEG
                        : (inst->op == PIR_OP_FABS) ? MI_T2_FABS : MI_T2_FSQRT;
            emit(c, minst_make_2(fop, w, loc, mop_vreg_def(dst), mop_vreg_use(a)));
            break;
        }

        case PIR_OP_FPEXT: case PIR_OP_FPTRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MInst m = minst_make_2(MI_T2_FCVT_F2F, w, loc, mop_vreg_def(dst), mop_vreg_use(a));
            m.aux_width = sp64_val_width(inst->operands[0].type);
            emit(c, m);
            break;
        }

        case PIR_OP_SITOFP: case PIR_OP_UITOFP: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = sp64_val_width(inst->operands[0].type);
            bool is_s = (inst->op == PIR_OP_SITOFP);
            MVReg a = mat_ext(c, &inst->operands[0], sw, is_s, loc);
            MInst m = minst_make_2(MI_T2_FCVT_I2F, w, loc, mop_vreg_def(dst), mop_vreg_use(a));
            m.is_signed = is_s;
            m.aux_width = 8u;
            emit(c, m);
            break;
        }

        case PIR_OP_FPTOSI: case PIR_OP_FPTOUI: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MInst m = minst_make_2(MI_T2_FCVT_F2I, w, loc, mop_vreg_def(dst), mop_vreg_use(a));
            m.is_signed = (inst->op == PIR_OP_FPTOSI);
            m.aux_width = sp64_val_width(inst->operands[0].type);
            m.aux_id    = (uint32_t)pir_isel_fptoi_mode(inst->flags);
            emit(c, m);
            break;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE:
        case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            uint32_t unord = 0u;
            MCond mc = pir_isel_fcmp_to_mcond(inst->op, &unord);
            MInst fc = minst_make_4(MI_T2_FCMP_SET, sp64_val_width(inst->operands[0].type), loc,
                mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b), mop_cond(mc));
            fc.aux_id   = unord;
            emit(c, fc);
            break;
        }

        case PIR_OP_FENCE: {
            MInst mb = minst_make(MI_T2_DMB, 0u, loc);
            emit(c, mb);
            break;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make_3(MI_T2_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.is_signed = false;
            ld.aux_width = w;
            emit(c, ld);
            MInst mb = minst_make(MI_T2_DMB, 0u, loc);
            emit(c, mb);
            break;
        }

        case PIR_OP_ATOMIC_STORE: {
            uint8_t sw = sp64_val_width(inst->operands[0].type);
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            MInst mb1 = minst_make(MI_T2_DMB, 0u, loc);
            emit(c, mb1);
            MInst st = minst_make_3(MI_T2_ST, sw, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0));
            st.aux_width = sw;
            emit(c, st);
            MInst mb2 = minst_make(MI_T2_DMB, 0u, loc);
            emit(c, mb2);
            break;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            MInst rmw = minst_make_3(MI_T2_ATOMIC_RMW, w, loc,
                mop_vreg_def(dst), mop_vreg_use(ptr), mop_vreg_use(val));
            rmw.aux_id = (uint32_t)inst->rmw_op;
            emit(c, rmw);
            break;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg old_r = c->val_vreg[inst->results[0]];
            MVReg ok_r  = c->val_vreg[inst->results[1]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg exp = mat_op(c, &inst->operands[1], loc);
            MVReg des = mat_op(c, &inst->operands[2], loc);
            MInst cas = minst_make(MI_T2_ATOMIC_CAS, w, loc);
            cas.op_count = 5u;
            cas.ops[0] = mop_vreg_def(old_r);
            cas.ops[1] = mop_vreg_def(ok_r);
            cas.ops[2] = mop_vreg_use(ptr);
            cas.ops[3] = mop_vreg_use(exp);
            cas.ops[4] = mop_vreg_use(des);
            emit(c, cas);
            break;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            isel_call(c, inst, loc);
            break;

        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET: {
            c->mf->has_calls = true;
            MVReg r0 = mat_op(c, &inst->operands[0], loc);
            MVReg r1 = mat_op(c, &inst->operands[1], loc);
            MVReg r2 = mat_op(c, &inst->operands[2], loc);
            emit_copy_v2p(c, SPARC_O(0u), r0, 8u, loc);
            emit_copy_v2p(c, SPARC_O(1u), r1, 8u, loc);
            emit_copy_v2p(c, SPARC_O(2u), r2, 8u, loc);
            const char *nm = (inst->op == PIR_OP_MEMCPY) ? "memcpy"
                           : (inst->op == PIR_OP_MEMMOVE) ? "memmove" : "memset";
            MInst cl = minst_make_1(MI_T2_CALL, 8u, loc, mop_sym(nm, 0, true, false, false));
            cl.is_call = true;
            emit(c, cl);
            break;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 8u, loc, mop_vreg_use(ap)));
            break;
        }

        case PIR_OP_VA_END:
            break;

        case PIR_OP_VA_COPY: {
            MVReg dst = mat_op(c, &inst->operands[0], loc);
            MVReg src = mat_op(c, &inst->operands[1], loc);
            MVReg tmp = new_gp(c);
            emit(c, minst_make_3(MI_T2_LD, 8u, loc, mop_vreg_def(tmp), mop_vreg_use(src), mop_imm(0)));
            emit(c, minst_make_3(MI_T2_ST, 8u, loc, mop_vreg_use(tmp), mop_vreg_use(dst), mop_imm(0)));
            break;
        }

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(dst_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            break;
        }

        case PIR_OP_BR: {
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);

            if (c->is_fusion_root && c->is_fusion_root[iid] && inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId ciid = c->val_def_inst[sp64_canon_val(c, inst->operands[0].u.val)];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                    uint8_t cw = sp64_val_width(cmp->operands[0].type);
                    bool is_32 = (cw == 4u);
                    uint8_t cmp_w = is_32 ? 4u : 8u;
                    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                    bool imm_s = is_s || (is_32 && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE));
                    MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                    bool emitted_br = false;
                    if (cmp->operands[1].kind == PIR_OPER_IMM_INT) {
                        int64_t imm = sp64_ext_imm64(&cmp->operands[1], cw, imm_s);
                        if (sp64_fits_simm13(imm)) {
                            MVReg a = is_32 ? mat_op(c, &cmp->operands[0], loc)
                                            : mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                            if (imm == 0 && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE)) {
                                emit(c, minst_make_2(cmp->op == PIR_OP_CMP_EQ ? MI_T2_BR_Z : MI_T2_BR_NZ,
                                    cmp_w, loc, mop_vreg_use(a), mop_block(t_mb)));
                            } else {
                                emit(c, minst_make_4(MI_T2_BCI, cmp_w, loc,
                                    mop_vreg_use(a), mop_imm(imm), mop_cond(cc), mop_block(t_mb)));
                            }
                            emitted_br = true;
                        }
                    } else if (cmp->operands[0].kind == PIR_OPER_IMM_INT) {
                        int64_t imm = sp64_ext_imm64(&cmp->operands[0], cw, imm_s);
                        if (sp64_fits_simm13(imm)) {
                            MVReg b = is_32 ? mat_op(c, &cmp->operands[1], loc)
                                            : mat_ext(c, &cmp->operands[1], cw, is_s, loc);
                            MCond scc = sp64_swap_cond(cc);
                            if (imm == 0 && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE)) {
                                emit(c, minst_make_2(cmp->op == PIR_OP_CMP_EQ ? MI_T2_BR_Z : MI_T2_BR_NZ,
                                    cmp_w, loc, mop_vreg_use(b), mop_block(t_mb)));
                            } else {
                                emit(c, minst_make_4(MI_T2_BCI, cmp_w, loc,
                                    mop_vreg_use(b), mop_imm(imm), mop_cond(scc), mop_block(t_mb)));
                            }
                            emitted_br = true;
                        }
                    }
                    if (!emitted_br) {
                        MVReg a = is_32 ? mat_op(c, &cmp->operands[0], loc)
                                        : mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                        MVReg b = is_32 ? mat_op(c, &cmp->operands[1], loc)
                                        : mat_ext(c, &cmp->operands[1], cw, is_s, loc);
                        emit(c, minst_make_4(MI_T2_BC, cmp_w, loc,
                            mop_vreg_use(a), mop_vreg_use(b), mop_cond(cc), mop_block(t_mb)));
                    }
                    emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    break;
                }
                if (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE) {
                    MVReg a = mat_op(c, &cmp->operands[0], loc);
                    MVReg b = mat_op(c, &cmp->operands[1], loc);
                    uint32_t unord = 0u;
                    MCond mc = pir_isel_fcmp_to_mcond(cmp->op, &unord);
                    MInst fbc = minst_make_4(MI_T2_FBC, sp64_val_width(cmp->operands[0].type), loc,
                        mop_vreg_use(a), mop_vreg_use(b), mop_cond(mc), mop_block(t_mb));
                    fbc.aux_id = unord;
                    emit(c, fbc);
                    emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    break;
                }
            }

            uint8_t cw = sp64_val_width(inst->operands[0].type);
            MVReg cond = mat_ext(c, &inst->operands[0], cw, false, loc);
            emit(c, minst_make_2(MI_T2_BR_NZ, 8u, loc, mop_vreg_use(cond), mop_block(t_mb)));
            emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(f_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            break;
        }

        case PIR_OP_SWITCH: {
            uint8_t cw = sp64_val_width(inst->operands[0].type);
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t nc = inst->switch_case_count;
            PirSwitchPlan plan = pir_target_plan_switch(c->target, inst);
            MVReg val = mat_ext(c, &inst->operands[0], cw, plan.use_jtable ? plan.use_signed : false, loc);

            if (plan.use_jtable) {
                uint32_t *cmblks = (uint32_t *)malloc((size_t)nc * sizeof(uint32_t));
                if (!cmblks) abort();
                for (uint32_t k = 0u; k < nc; ++k) {
                    cmblks[k] = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                }
                uint32_t jtid = pir_isel_build_jtable(c->mf, inst, &plan, def_mb, cmblks);
                free(cmblks);

                MVReg idx = new_gp(c);
                if (plan.min_val == 0) {
                    emit_copy(c, idx, val, 8u, loc);
                } else {
                    emit(c, minst_make_3(MI_T2_ADDI, 8u, loc,
                        mop_vreg_def(idx), mop_vreg_use(val), mop_imm(-plan.min_val)));
                }
                if (sp64_fits_simm13((int64_t)plan.span)) {
                    emit(c, minst_make_4(MI_T2_BCI, 8u, loc,
                        mop_vreg_use(idx), mop_imm((int64_t)plan.span), mop_cond(MCOND_CS), mop_block(def_mb)));
                } else {
                    MVReg lim = new_gp(c); emit_li(c, lim, plan.span, loc);
                    emit(c, minst_make_4(MI_T2_BC, 8u, loc,
                        mop_vreg_use(idx), mop_vreg_use(lim), mop_cond(MCOND_CS), mop_block(def_mb)));
                }

                emit(c, minst_make_2(MI_T2_SWITCH_TBL, 8u, loc, mop_vreg_use(idx), mop_jtable(jtid)));

                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                const MJTable *jt = &c->mf->jtables.data[jtid];
                for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                    mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[e]);
                }
            } else {
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint32_t tgt_mb = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    uint64_t rk = pir_isel_switch_case_u64(&inst->switch_cases[k], inst->ty);
                    if (sp64_fits_simm13((int64_t)rk)) {
                        emit(c, minst_make_4(MI_T2_BCI, 8u, loc,
                            mop_vreg_use(val), mop_imm((int64_t)rk), mop_cond(MCOND_EQ), mop_block(tgt_mb)));
                    } else {
                        MVReg kv_r = new_gp(c); emit_li(c, kv_r, rk, loc);
                        emit(c, minst_make_4(MI_T2_BC, 8u, loc,
                            mop_vreg_use(val), mop_vreg_use(kv_r), mop_cond(MCOND_EQ), mop_block(tgt_mb)));
                    }
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt_mb);
                }
                emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            break;
        }

        case PIR_OP_RET: {
            if (inst->operand_count >= 2u) {
                uint32_t rc = inst->operand_count;
                if (rc > 8u) rc = 8u;
                uint64_t offs[8];
                PirType  rts[8];
                uint8_t  rws[8];
                MVReg    rvs[8];
                MVReg    gp_slots[4] = { MVREG_NONE, MVREG_NONE, MVREG_NONE, MVREG_NONE };
                uint64_t off = 0u;
                for (uint32_t k = 0u; k < rc; ++k) {
                    PirType rt = pir_fn_ret_type(c->fn, k);
                    uint8_t rw = sp64_val_width(rt);
                    if (rw == 0u) rw = 8u;
                    off = (off + (uint64_t)rw - 1u) & ~((uint64_t)rw - 1u);
                    offs[k] = off;
                    rts[k]  = rt;
                    rws[k]  = rw;
                    MVReg rv = mat_op(c, &inst->operands[k], loc);
                    if (!pir_isel_is_fp_type(rt)) {
                        uint32_t gslot = (uint32_t)(off / 8u);
                        if (rw == 4u && (off % 8u) == 0u) {
                            MVReg shv = new_gp(c);
                            emit(c, minst_make_3(MI_T2_SHLI, 8u, loc,
                                mop_vreg_def(shv), mop_vreg_use(rv), mop_imm(32)));
                            rv = shv;
                        }
                        if (gslot < 4u) {
                            if (gp_slots[gslot] != MVREG_NONE) {
                                MVReg lo = rv;
                                if (rw < 8u) {
                                    lo = new_gp(c);
                                    emit_ext(c, lo, rv, rw, false, loc);
                                }
                                MVReg merged = new_gp(c);
                                emit(c, minst_make_3(MI_T2_OR, 8u, loc,
                                    mop_vreg_def(merged), mop_vreg_use(gp_slots[gslot]), mop_vreg_use(lo)));
                                gp_slots[gslot] = merged;
                            } else {
                                gp_slots[gslot] = rv;
                            }
                        }
                    }
                    rvs[k] = rv;
                    off += (uint64_t)rw;
                }
                for (uint32_t k = 0u; k < rc; ++k) {
                    if (pir_isel_is_fp_type(rts[k])) {
                        emit_copy_v2p(c, SPARC_F((uint32_t)(offs[k] / 4u)), rvs[k], rws[k], loc);
                    }
                }
                for (uint32_t s = 0u; s < 4u; ++s) {
                    if (gp_slots[s] != MVREG_NONE) {
                        emit_copy_v2p(c, SPARC_I(s), gp_slots[s], 8u, loc);
                    }
                }
            } else if (inst->operand_count > 0u) {
                PirType rty = c->fn->ret_type;
                if (pir_isel_is_fp_type(rty)) {
                    MVReg rv = mat_op(c, &inst->operands[0], loc);
                    emit_copy_v2p(c, SPARC_F(0u), rv, sp64_val_width(rty), loc);
                } else {
                    uint8_t rw = sp64_val_width(rty);
                    MVReg rv = (rw < 8u &&
                                (c->fn->attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u)
                             ? mat_ext(c, &inst->operands[0], rw,
                                       (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u, loc)
                             : mat_op(c, &inst->operands[0], loc);
                    emit_copy_v2p(c, SPARC_I(0u), rv, 8u, loc);
                }
            }
            MInst rt = minst_make(MI_T2_RET, 8u, loc);
            emit(c, rt);
            break;
        }

        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            break;

        case PIR_OP_UNREACHABLE:
        case PIR_OP_TRAP: {
            MInst tr = minst_make(MI_T2_TRAP, 8u, loc);
            emit(c, tr);
            break;
        }

        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        default:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "sparc64 isel: unsupported LIR opcode %d", (int)inst->op);
            c->ok = false;
            break;
    }
}

static const PirMirLsr32Ops SPARC64_LSR_OPS = {
    .op_j          = MI_T2_B,
    .op_bcc        = MI_T2_BC,
    .op_bci        = MI_T2_BCI,
    .op_br_z       = MI_T2_BR_Z,
    .op_br_nz      = MI_T2_BR_NZ,
    .op_switch_tbl = MI_T2_SWITCH_TBL,
    .op_li         = MI_T2_LI,
    .op_add        = MI_T2_ADD,
    .op_addi       = MI_T2_ADDI,
    .op_slli       = MI_T2_SHLI,
    .op_mul        = MI_T2_MUL,
    .op_seqz       = MI_NOP,
    .op_cmpi_set   = MI_T2_CMPI_SET,
    .zero_preg     = MREG_NONE,
    .bcc_cond_op   = 2u,
    .bcc_lhs_op    = 0u,
    .bcc_rhs_op    = 1u,
    .ptr_width     = 8u,
    .op_cmp        = MI_NOP,
    .op_cmpi       = MI_NOP
};

static void sparc64_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    if (pir_isel_is_fp_type(ty)) {
        *out_rc = MREG_CLASS_FP; *out_bytes = sp64_val_width(ty);
    } else {
        *out_rc = MREG_CLASS_GP; *out_bytes = 8u;
    }
}

bool pir_sparc64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                           const PirTargetSpec *target, MFunc *mf, PirDiag *diag) {
    mfunc_init(mf, fn, fn_index, target);

    Sparc64ISelCtx c;
    memset(&c, 0, sizeof(c));
    c.mod            = mod;
    c.fn             = fn;
    c.target         = target;
    c.mf             = mf;
    c.diag           = diag;
    c.ok             = true;

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(mf, fn, sparc64_vreg_spec, true, PIR_ISEL_ALLOCA_BY_VAL, 8u, &maps);
    c.val_vreg    = maps.val_vreg;
    c.alloca_slot = maps.alloca_slot;
    c.blk_map     = maps.blk_map;

    pir_isel_int_analysis_run(fn, false, &c.ia);
    for (uint32_t v = 0u; v < fn->values.len; ++v) {
        if (c.ia.val_alias && c.ia.val_alias[v] < fn->values.len) {
            c.val_vreg[v] = c.val_vreg[c.ia.val_alias[v]];
        }
    }
    sp64_analyze_fusion(&c);

    c.cur_mblk = c.blk_map[0];

    uint32_t slot = 0u;
    for (uint32_t i = 0u; i < fn->param_count; ++i) {
        const PirParamDecl *pd = &fn->params[i];
        bool fp = pir_isel_is_fp_type(pd->type);
        uint8_t pw = sp64_val_width(pd->type);

        if (pd->abi_stack_align >= 16u && (slot & 1u) != 0u) slot++;

        if (pd->abi_group_words >= 2u && pd->abi_group_words <= 4u &&
            i + pd->abi_group_words <= fn->param_count) {
            uint32_t gw = pd->abi_group_words;
            uint8_t kw[4];
            uint32_t gslots[4], gsubs[4];
            for (uint32_t k = 0u; k < gw; ++k) {
                kw[k] = sp64_val_width(fn->params[i + k].type);
            }
            slot = sp64_group_layout(slot, gw, kw, gslots, gsubs);
            for (uint32_t k = 0u; k < gw; ++k) {
                const PirParamDecl *gp = &fn->params[i + k];
                MVReg rv = c.val_vreg[gp->val_id];
                bool gfp = pir_isel_is_fp_type(gp->type);
                if (gfp) {
                    if (gslots[k] < 16u) {
                        MPReg fpreg = SPARC_F(gslots[k] * 2u + (gsubs[k] / 4u));
                        if (gsubs[k] == 0u && gslots[k] <= 12u) mf->vregs.data[rv].hint_preg = fpreg;
                        emit_copy_p2v(&c, rv, fpreg, kw[k], 0u);
                    } else {
                        int64_t ioff = (int64_t)(gslots[k] * 8u + gsubs[k]);
                        emit(&c, minst_make_2(MI_LOAD_INARG, kw[k], 0u, mop_vreg_def(rv), mop_imm(ioff)));
                    }
                } else {
                    if (gslots[k] < 6u) {
                        if (kw[k] == 4u && gsubs[k] == 0u) {
                            MVReg raw = new_gp(&c);
                            emit_copy_p2v(&c, raw, SPARC_I(gslots[k]), 8u, 0u);
                            emit(&c, minst_make_3(MI_T2_LSRI, 8u, 0u,
                                mop_vreg_def(rv), mop_vreg_use(raw), mop_imm(32)));
                        } else {
                            mf->vregs.data[rv].hint_preg = SPARC_I(gslots[k]);
                            emit_copy_p2v(&c, rv, SPARC_I(gslots[k]), 8u, 0u);
                        }
                    } else {
                        int64_t ioff = (int64_t)(gslots[k] * 8u + gsubs[k]);
                        emit(&c, minst_make_2(MI_LOAD_INARG, kw[k], 0u, mop_vreg_def(rv), mop_imm(ioff)));
                    }
                }
            }
            i += gw - 1u;
            continue;
        }

        MVReg pv = c.val_vreg[pd->val_id];
        if (fp) {
            bool f32_lo = (pw == 4u && pd->abi_stack_align == 4u);
            uint32_t sub = (pw == 4u && !f32_lo) ? 4u : 0u;
            if (slot < 16u) {
                MPReg fpreg = SPARC_F(slot * 2u + (sub / 4u));
                if ((pw == 8u || f32_lo) && slot <= 12u) {
                    mf->vregs.data[pv].hint_preg = fpreg;
                }
                emit_copy_p2v(&c, pv, fpreg, pw, 0u);
            } else {
                int64_t ioff = (int64_t)(slot * 8u + sub);
                emit(&c, minst_make_2(MI_LOAD_INARG, pw, 0u, mop_vreg_def(pv), mop_imm(ioff)));
            }
            slot++;
            continue;
        }

        if (slot < 6u) {
            mf->vregs.data[pv].hint_preg = SPARC_I(slot);
            emit_copy_p2v(&c, pv, SPARC_I(slot), 8u, 0u);
        } else {
            int64_t ioff = (int64_t)(slot * 8u) + (int64_t)(8u - pw);
            MInst ld = minst_make_2(MI_LOAD_INARG, pw, 0u, mop_vreg_def(pv), mop_imm(ioff));
            ld.is_signed = (pw < 8u && (pd->attrs & PIR_PATTR_SIGNEXT) != 0u);
            emit(&c, ld);
        }
        slot++;
    }

    mf->is_variadic          = fn->is_variadic;
    mf->va_fixed_gp          = slot;
    mf->va_fixed_stack_bytes = (uint64_t)slot * 8u;

    for (uint32_t r = 0u; r < maps.rpo_len && c.ok; ++r) {
        uint32_t pb = maps.blk_order[r];
        c.cur_mblk = c.blk_map[pb];
        const PirBlock *blk = &fn->blocks.data[pb];
        for (uint32_t j = 0u; j < blk->insts.len && c.ok; ++j) {
            PirInstId iid = blk->insts.data[j];
            isel_inst(&c, iid, &fn->insts.data[iid]);
        }
    }

    if (c.ok && c.ia.props) {
        uint32_t init_vregs = mf->vregs.len;
        uint8_t *vreg_u16 = (uint8_t *)calloc((size_t)init_vregs + 1u, sizeof(uint8_t));
        if (!vreg_u16) abort();
        for (uint32_t v = 0u; v < fn->values.len; ++v) {
            PirValueId cv = sp64_canon_val(&c, v);
            if ((c.ia.props[cv] & PIR_VPROP_U16_BOUNDED) != 0u && c.val_vreg[v] < init_vregs) {
                vreg_u16[c.val_vreg[v]] = 1u;
            }
        }
        pir_mir_opt_lsr32(mf, &SPARC64_LSR_OPS, vreg_u16, init_vregs);
        free(vreg_u16);
    }

    sp64_free_fusion(&c);
    pir_isel_free_func_maps(&maps);
    return c.ok;
}
