/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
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
 *       * MULTI_REG (2..4 regs, <=32B): offset off -> %f(off/4) for FP, %i(off/8) for GP.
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
    MVReg                multi_ret_vreg;
    bool                 ok;
} Sparc64ISelCtx;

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

static MVReg mat_ext(Sparc64ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    MVReg v = mat_op(c, op, loc);
    if (w >= 8u) return v;
    MVReg r = new_gp(c);
    emit_ext(c, r, v, w, is_signed, loc);
    return r;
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

static void isel_call(Sparc64ISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_ind                       = csig.is_ind;
    PirCabiRetInfo cabi_ret           = csig.cabi_ret;
    bool is_variadic                  = csig.is_variadic;
    const PirParamDecl *callee_params = csig.params;
    uint32_t callee_param_count       = csig.param_count;
    PirType ret_ty                    = csig.ret_type;

    bool is_multi_ret = (cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    uint32_t first_arg = is_multi_ret ? 2u : 1u;
    MVReg ret_buf = MVREG_NONE;
    if (is_multi_ret && inst->operand_count >= 2u) {
        ret_buf = mat_op(c, &inst->operands[1], loc);
    }

    MVReg ind_target = MVREG_NONE;
    if (is_ind) {
        ind_target = mat_op(c, &inst->operands[0], loc);
    }

    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;
    uint32_t eff_fixed = is_multi_ret
                         ? (callee_param_count > 0u ? callee_param_count - 1u : 0u)
                         : callee_param_count;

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
            uint32_t pi = is_multi_ret ? (i + 1u) : i;
            const PirParamDecl *pd = (callee_params && pi < callee_param_count) ? &callee_params[pi] : NULL;
            bool is_va_anon = is_variadic && (i >= eff_fixed);
            bool fp = pir_isel_is_fp_type(op->type);
            uint8_t aw = sp64_val_width(op->type);

            MVReg v = mat_op(c, op, loc);
            if (!is_va_anon && fp && aw == 4u && pd &&
                (pd->abi_group_words == 2u || pd->abi_group_words == 4u) &&
                i + pd->abi_group_words <= nargs) {
                uint32_t gw = pd->abi_group_words;
                arg_vregs[i] = v;
                for (uint32_t k = 1u; k < gw; ++k) {
                    arg_vregs[i + k] = mat_op(c, &inst->operands[first_arg + i + k], loc);
                }
                p0_slot += (gw + 1u) / 2u;
                i += gw - 1u;
                continue;
            }
            if (is_va_anon && fp) {
                if (aw == 4u) {
                    MVReg f64r = new_fp(c, 8u);
                    MInst cv = minst_make_2(MI_T2_FCVT_F2F, 8u, loc, mop_vreg_def(f64r), mop_vreg_use(v));
                    cv.aux_width = 4u;
                    emit(c, cv);
                    v = f64r;
                }
                if (p0_slot < 6u) {
                    MVReg gpr = new_gp(c);
                    emit_fp_to_gp(c, gpr, v, 8u, loc);
                    v = gpr;
                }
            } else if (!fp && aw < 8u) {
                if (p0_slot >= 6u || (pd && (pd->attrs & (PIR_PATTR_SIGNEXT | PIR_PATTR_ZEROEXT)) != 0u)) {
                    MVReg ev = new_gp(c);
                    bool sext = pd && ((pd->attrs & PIR_PATTR_SIGNEXT) != 0u);
                    emit_ext(c, ev, v, aw, sext, loc);
                    v = ev;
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
        uint32_t pi = is_multi_ret ? (i + 1u) : i;
        const PirParamDecl *pd = (callee_params && pi < callee_param_count) ? &callee_params[pi] : NULL;
        bool is_va_anon = is_variadic && (i >= eff_fixed);
        bool fp = pir_isel_is_fp_type(op->type);
        uint8_t aw = sp64_val_width(op->type);

        if (!is_va_anon && fp && aw == 4u && pd &&
            (pd->abi_group_words == 2u || pd->abi_group_words == 4u) &&
            i + pd->abi_group_words <= nargs) {
            uint32_t gw = pd->abi_group_words;
            for (uint32_t k = 0u; k < gw; k += 2u) {
                if (slot >= 16u) {
                    uint64_t soff = (uint64_t)(slot - 6u) * 8u;
                    emit(c, minst_make_2(MI_STORE_OUTARG, 4u, loc,
                        mop_vreg_use(arg_vregs[i + k]), mop_imm((int64_t)soff)));
                    if (k + 1u < gw) {
                        emit(c, minst_make_2(MI_STORE_OUTARG, 4u, loc,
                            mop_vreg_use(arg_vregs[i + k + 1u]), mop_imm((int64_t)(soff + 4u))));
                    }
                    if (soff + 8u > max_out) max_out = soff + 8u;
                }
                slot++;
            }
            i += gw - 1u;
            continue;
        }

        if (is_va_anon && fp) {
            if (slot >= 6u) {
                uint64_t soff = (uint64_t)(slot - 6u) * 8u;
                emit(c, minst_make_2(MI_STORE_OUTARG, 8u, loc,
                    mop_vreg_use(arg_vregs[i]), mop_imm((int64_t)soff)));
                if (soff + 8u > max_out) max_out = soff + 8u;
            }
            slot++;
            continue;
        }

        if (fp) {
            if (slot >= 16u) {
                uint64_t soff = (uint64_t)(slot - 6u) * 8u + (aw == 4u ? 4u : 0u);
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
        uint32_t pi = is_multi_ret ? (i + 1u) : i;
        const PirParamDecl *pd = (callee_params && pi < callee_param_count) ? &callee_params[pi] : NULL;
        bool is_va_anon = is_variadic && (i >= eff_fixed);
        bool fp = pir_isel_is_fp_type(op->type);
        uint8_t aw = sp64_val_width(op->type);

        if (!is_va_anon && fp && aw == 4u && pd &&
            (pd->abi_group_words == 2u || pd->abi_group_words == 4u) &&
            i + pd->abi_group_words <= nargs) {
            uint32_t gw = pd->abi_group_words;
            for (uint32_t k = 0u; k < gw; k += 2u) {
                if (slot < 16u) {
                    emit_copy_v2p(c, SPARC_F(slot * 2u), arg_vregs[i + k], 4u, loc);
                    if (k + 1u < gw) {
                        emit_copy_v2p(c, SPARC_F(slot * 2u + 1u), arg_vregs[i + k + 1u], 4u, loc);
                    }
                }
                slot++;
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
            if (slot < 16u) {
                MPReg fpreg = (aw == 4u) ? SPARC_F(slot * 2u + 1u) : SPARC_F(slot * 2u);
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
    if (is_multi_ret && ret_buf != MVREG_NONE) {
        MVReg ret_vs[4];
        for (uint32_t k = 0u; k < cabi_ret.reg_count; ++k) {
            PirType rt = cabi_ret.regs[k];
            uint8_t rw = sp64_val_width(rt);
            uint64_t off = cabi_ret.has_reg_offsets ? cabi_ret.reg_offsets[k] : (uint64_t)k * 8u;
            if (pir_isel_is_fp_type(rt)) {
                ret_vs[k] = new_fp(c, rw);
                emit_copy_p2v(c, ret_vs[k], SPARC_F((uint32_t)(off / 4u)), rw, loc);
            } else {
                ret_vs[k] = new_gp(c);
                emit_copy_p2v(c, ret_vs[k], SPARC_O((uint32_t)(off / 8u)), 8u, loc);
            }
        }
        for (uint32_t k = 0u; k < cabi_ret.reg_count; ++k) {
            PirType rt = cabi_ret.regs[k];
            uint8_t rw = sp64_val_width(rt);
            uint64_t off = cabi_ret.has_reg_offsets ? cabi_ret.reg_offsets[k] : (uint64_t)k * 8u;
            if (pir_isel_is_fp_type(rt)) {
                MInst st = minst_make_3(MI_T2_VST, rw, loc,
                    mop_vreg_use(ret_vs[k]), mop_vreg_use(ret_buf), mop_imm((int64_t)off));
                st.aux_width = (cabi_ret.agg_align >= rw && (off % rw) == 0u) ? rw : 1u;
                emit(c, st);
            } else {
                uint64_t rem = (cabi_ret.agg_size > off) ? (cabi_ret.agg_size - off) : 0u;
                if (rem >= 8u) {
                    MInst st = minst_make_3(MI_T2_ST, 8u, loc,
                        mop_vreg_use(ret_vs[k]), mop_vreg_use(ret_buf), mop_imm((int64_t)off));
                    st.aux_width = (cabi_ret.agg_align >= 8u && (off % 8u) == 0u) ? 8u : 1u;
                    emit(c, st);
                } else {
                    for (uint64_t bi = 0u; bi < rem; ++bi) {
                        MVReg shv = new_gp(c);
                        MVReg sreg = new_gp(c);
                        emit_li(c, sreg, (7u - bi) * 8u, loc);
                        emit(c, minst_make_3(MI_T2_LSR, 8u, loc,
                            mop_vreg_def(shv), mop_vreg_use(ret_vs[k]), mop_vreg_use(sreg)));
                        MInst sb = minst_make_3(MI_T2_ST, 1u, loc,
                            mop_vreg_use(shv), mop_vreg_use(ret_buf), mop_imm((int64_t)(off + bi)));
                        sb.aux_width = 1u;
                        emit(c, sb);
                    }
                }
            }
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (pir_isel_is_fp_type(ret_ty)) {
            emit_copy_p2v(c, dst, SPARC_F(0u), sp64_val_width(ret_ty), loc);
        } else {
            emit_copy_p2v(c, dst, SPARC_O(0u), 8u, loc);
        }
    }

    free(arg_vregs);
}

static void isel_inst(Sparc64ISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;
    uint8_t  w   = sp64_val_width(inst->ty);

    switch ((int)inst->op) {
        case PIR_OP_CONST:
        case PIR_OP_ADDR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, pir_isel_is_fp_type(inst->ty) ? w : 8u, loc);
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
            MVReg sz  = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_3(MI_T2_ADJ_SP, 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(sz), mop_imm((int64_t)(inst->align > 16u ? inst->align : 16u))));
            break;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)pir_isel_eval_imm_u64(&inst->operands[1]);
                MInst ad = minst_make_3(MI_T2_ADDI, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_imm(imm));
                emit(c, ad);
            } else {
                uint8_t ow = sp64_val_width(inst->operands[1].type);
                MVReg off = mat_ext(c, &inst->operands[1], ow, true, loc);
                emit(c, minst_make_3(MI_T2_ADD, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off)));
            }
            break;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t al = (inst->align > 0u && inst->align < 255u) ? (uint8_t)inst->align : w;
            if (pir_isel_is_fp_type(inst->ty)) {
                MInst ld = minst_make_3(MI_T2_VLD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
                ld.aux_width = al;
                emit(c, ld);
            } else {
                MInst ld = minst_make_3(MI_T2_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
                ld.is_signed = false;
                ld.aux_width = al;
                emit(c, ld);
            }
            break;
        }

        case PIR_OP_STORE: {
            uint8_t sw = sp64_val_width(inst->operands[0].type);
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t al = (inst->align > 0u && inst->align < 255u) ? (uint8_t)inst->align : sw;
            if (pir_isel_is_fp_type(inst->operands[0].type)) {
                MInst st = minst_make_3(MI_T2_VST, sw, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0));
                st.aux_width = al;
                emit(c, st);
            } else {
                MInst st = minst_make_3(MI_T2_ST, sw, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0));
                st.aux_width = al;
                emit(c, st);
            }
            break;
        }

        case PIR_OP_ADD: case PIR_OP_SUB: case PIR_OP_MUL:
        case PIR_OP_AND: case PIR_OP_OR:  case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            MOpcode mop = (inst->op == PIR_OP_ADD) ? MI_T2_ADD
                        : (inst->op == PIR_OP_SUB) ? MI_T2_SUB
                        : (inst->op == PIR_OP_MUL) ? MI_T2_MUL
                        : (inst->op == PIR_OP_AND) ? MI_T2_AND
                        : (inst->op == PIR_OP_OR)  ? MI_T2_OR : MI_T2_XOR;
            emit(c, minst_make_3(mop, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
            break;
        }

        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = (inst->op == PIR_OP_SHR) ? mat_ext(c, &inst->operands[0], w, false, loc)
                    : (inst->op == PIR_OP_SAR) ? mat_ext(c, &inst->operands[0], w, true, loc)
                                               : mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            uint64_t mask = (w == 1u) ? 7u : (w == 2u) ? 15u : (w == 4u) ? 31u : 63u;
            MVReg mreg = new_gp(c); emit_li(c, mreg, mask, loc);
            MVReg cnt = new_gp(c);
            emit(c, minst_make_3(MI_T2_AND, 8u, loc, mop_vreg_def(cnt), mop_vreg_use(b), mop_vreg_use(mreg)));
            MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_T2_SHL
                        : (inst->op == PIR_OP_SHR) ? MI_T2_LSR : MI_T2_ASR;
            emit(c, minst_make_3(mop, 8u, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(cnt)));
            break;
        }

        case PIR_OP_DIV_S: case PIR_OP_DIV_U:
        case PIR_OP_REM_S: case PIR_OP_REM_U: {
            bool is_s = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg b = mat_ext(c, &inst->operands[1], w, is_s, loc);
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
            MVReg a = mat_op(c, &inst->operands[0], loc);
            emit_ext(c, dst, a, w, false, loc);
            break;
        }

        case PIR_OP_ZEXT: case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            uint8_t sw = sp64_val_width(inst->operands[0].type);
            emit_ext(c, dst, a, sw, inst->op == PIR_OP_SEXT, loc);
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
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            MVReg a = mat_ext(c, &inst->operands[0], cw, is_s, loc);
            MVReg b = mat_ext(c, &inst->operands[1], cw, is_s, loc);
            emit(c, minst_make_4(MI_T2_CMP_SET, 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b), mop_cond(pir_isel_icmp_to_mcond(inst->op))));
            break;
        }

        case PIR_OP_SELECT: {
            MVReg dst = c->val_vreg[inst->results[0]];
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

        case PIR_OP_FNEG: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_FNEG, w, loc, mop_vreg_def(dst), mop_vreg_use(a)));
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
            uint8_t cw = sp64_val_width(inst->operands[0].type);
            MVReg cond = mat_ext(c, &inst->operands[0], cw, false, loc);
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);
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
            PirSwitchPlan plan = (cw <= 4u) ? pir_isel_plan_switch(inst, true, 1025u, 2u, 16u)
                                            : (PirSwitchPlan){0};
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
                MVReg lim = new_gp(c); emit_li(c, lim, plan.span, loc);
                emit(c, minst_make_4(MI_T2_BC, 8u, loc,
                    mop_vreg_use(idx), mop_vreg_use(lim), mop_cond(MCOND_CS), mop_block(def_mb)));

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
                    MVReg kv_r = new_gp(c); emit_li(c, kv_r, rk, loc);
                    emit(c, minst_make_4(MI_T2_BC, 8u, loc,
                        mop_vreg_use(val), mop_vreg_use(kv_r), mop_cond(MCOND_EQ), mop_block(tgt_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt_mb);
                }
                emit(c, minst_make_1(MI_T2_B, 8u, loc, mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            break;
        }

        case PIR_OP_RET: {
            const PirCabiRetInfo *cr = &c->fn->cabi_ret;
            if (cr->kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_vreg != MVREG_NONE) {
                MVReg ret_vs[4];
                for (uint32_t k = 0u; k < cr->reg_count; ++k) {
                    PirType rt = cr->regs[k];
                    uint8_t rw = sp64_val_width(rt);
                    uint64_t off = cr->has_reg_offsets ? cr->reg_offsets[k] : (uint64_t)k * 8u;
                    if (pir_isel_is_fp_type(rt)) {
                        ret_vs[k] = new_fp(c, rw);
                        MInst ld = minst_make_3(MI_T2_VLD, rw, loc,
                            mop_vreg_def(ret_vs[k]), mop_vreg_use(c->multi_ret_vreg), mop_imm((int64_t)off));
                        ld.aux_width = (cr->agg_align >= rw && (off % rw) == 0u) ? rw : 1u;
                        emit(c, ld);
                    } else {
                        MVReg tmp = new_gp(c);
                        uint64_t rem = (cr->agg_size > off) ? (cr->agg_size - off) : 0u;
                        if (rem >= 8u) {
                            MInst ld = minst_make_3(MI_T2_LD, 8u, loc,
                                mop_vreg_def(tmp), mop_vreg_use(c->multi_ret_vreg), mop_imm((int64_t)off));
                            ld.aux_width = (cr->agg_align >= 8u && (off % 8u) == 0u) ? 8u : 1u;
                            emit(c, ld);
                        } else {
                            emit_li(c, tmp, 0u, loc);
                            for (uint64_t bi = 0u; bi < rem; ++bi) {
                                MVReg bv = new_gp(c);
                                MInst lb = minst_make_3(MI_T2_LD, 1u, loc,
                                    mop_vreg_def(bv), mop_vreg_use(c->multi_ret_vreg), mop_imm((int64_t)(off + bi)));
                                lb.aux_width = 1u;
                                emit(c, lb);
                                MVReg sreg = new_gp(c);
                                emit_li(c, sreg, (7u - bi) * 8u, loc);
                                MVReg shv = new_gp(c);
                                emit(c, minst_make_3(MI_T2_SHL, 8u, loc,
                                    mop_vreg_def(shv), mop_vreg_use(bv), mop_vreg_use(sreg)));
                                MVReg nxt = new_gp(c);
                                emit(c, minst_make_3(MI_T2_OR, 8u, loc,
                                    mop_vreg_def(nxt), mop_vreg_use(tmp), mop_vreg_use(shv)));
                                tmp = nxt;
                            }
                        }
                        ret_vs[k] = tmp;
                    }
                }
                for (uint32_t k = 0u; k < cr->reg_count; ++k) {
                    PirType rt = cr->regs[k];
                    uint8_t rw = sp64_val_width(rt);
                    uint64_t off = cr->has_reg_offsets ? cr->reg_offsets[k] : (uint64_t)k * 8u;
                    if (pir_isel_is_fp_type(rt)) {
                        emit_copy_v2p(c, SPARC_F((uint32_t)(off / 4u)), ret_vs[k], rw, loc);
                    } else {
                        emit_copy_v2p(c, SPARC_I((uint32_t)(off / 8u)), ret_vs[k], 8u, loc);
                    }
                }
            } else if (inst->operand_count > 0u) {
                PirType rty = c->fn->ret_type;
                MVReg rv = mat_op(c, &inst->operands[0], loc);
                if (pir_isel_is_fp_type(rty)) {
                    emit_copy_v2p(c, SPARC_F(0u), rv, sp64_val_width(rty), loc);
                } else {
                    uint8_t rw = sp64_val_width(rty);
                    if (rw < 8u &&
                        (c->fn->attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u) {
                        MVReg ev = new_gp(c);
                        emit_ext(c, ev, rv, rw, (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u, loc);
                        rv = ev;
                    }
                    emit_copy_v2p(c, SPARC_I(0u), rv, 8u, loc);
                }
            }
            MInst rt = minst_make(MI_T2_RET, 8u, loc);
            emit(c, rt);
            break;
        }

        case PIR_OP_ASSUME:
        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            break;

        case PIR_OP_UNREACHABLE:
        case PIR_OP_TRAP: {
            MInst tr = minst_make(MI_T2_TRAP, 8u, loc);
            emit(c, tr);
            break;
        }

        case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FABS: case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FSQRT: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        default:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "sparc64 isel: unsupported LIR opcode %d", (int)inst->op);
            c->ok = false;
            break;
    }
}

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
    c.multi_ret_vreg = MVREG_NONE;
    c.ok             = true;

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(mf, fn, sparc64_vreg_spec, true, PIR_ISEL_ALLOCA_BY_VAL, 8u, &maps);
    c.val_vreg    = maps.val_vreg;
    c.alloca_slot = maps.alloca_slot;
    c.blk_map     = maps.blk_map;

    c.cur_mblk = c.blk_map[0];
    bool is_multi_ret = (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    uint32_t first_p  = is_multi_ret ? 1u : 0u;

    if (is_multi_ret && fn->param_count >= 1u) {
        uint64_t rsz = fn->cabi_ret.agg_size > 0u ? fn->cabi_ret.agg_size : 32u;
        uint32_t ral = fn->cabi_ret.agg_align > 8u ? fn->cabi_ret.agg_align : 8u;
        uint32_t rsid = mfunc_add_slot(mf, rsz, ral, false);
        MVReg bv = c.val_vreg[fn->params[0].val_id];
        emit(&c, minst_make_3(MI_FRAME_ADDR, 8u, 0u, mop_vreg_def(bv), mop_slot(rsid), mop_imm(0)));
        c.multi_ret_vreg = bv;
    }

    uint32_t slot = 0u;
    for (uint32_t i = first_p; i < fn->param_count; ++i) {
        const PirParamDecl *pd = &fn->params[i];
        bool fp = pir_isel_is_fp_type(pd->type);
        uint8_t pw = sp64_val_width(pd->type);

        if (fp && pw == 4u && (pd->abi_group_words == 2u || pd->abi_group_words == 4u) &&
            i + pd->abi_group_words <= fn->param_count) {
            uint32_t gw = pd->abi_group_words;
            for (uint32_t k = 0u; k < gw; k += 2u) {
                MVReg r0 = c.val_vreg[fn->params[i + k].val_id];
                if (slot < 16u) {
                    emit_copy_p2v(&c, r0, SPARC_F(slot * 2u), 4u, 0u);
                    if (k + 1u < gw) {
                        MVReg r1 = c.val_vreg[fn->params[i + k + 1u].val_id];
                        emit_copy_p2v(&c, r1, SPARC_F(slot * 2u + 1u), 4u, 0u);
                    }
                } else {
                    int64_t ioff = (int64_t)(slot * 8u);
                    emit(&c, minst_make_2(MI_LOAD_INARG, 4u, 0u, mop_vreg_def(r0), mop_imm(ioff)));
                    if (k + 1u < gw) {
                        MVReg r1 = c.val_vreg[fn->params[i + k + 1u].val_id];
                        emit(&c, minst_make_2(MI_LOAD_INARG, 4u, 0u, mop_vreg_def(r1), mop_imm(ioff + 4)));
                    }
                }
                slot++;
            }
            i += gw - 1u;
            continue;
        }

        MVReg pv = c.val_vreg[pd->val_id];
        if (fp) {
            if (slot < 16u) {
                MPReg fpreg = (pw == 4u) ? SPARC_F(slot * 2u + 1u) : SPARC_F(slot * 2u);
                emit_copy_p2v(&c, pv, fpreg, pw, 0u);
            } else {
                int64_t ioff = (int64_t)(slot * 8u) + (pw == 4u ? 4 : 0);
                emit(&c, minst_make_2(MI_LOAD_INARG, pw, 0u, mop_vreg_def(pv), mop_imm(ioff)));
            }
            slot++;
            continue;
        }

        if (slot < 6u) {
            emit_copy_p2v(&c, pv, SPARC_I(slot), 8u, 0u);
        } else {
            int64_t ioff = (int64_t)(slot * 8u) + (int64_t)(8u - pw);
            emit(&c, minst_make_2(MI_LOAD_INARG, pw, 0u, mop_vreg_def(pv), mop_imm(ioff)));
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
            isel_inst(&c, &fn->insts.data[blk->insts.data[j]]);
        }
    }

    pir_isel_free_func_maps(&maps);
    return c.ok;
}
