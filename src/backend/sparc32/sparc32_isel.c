/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * SPARC 32-bit Big-Endian (SPARCv8, sparc-unknown-elf / sparc-unknown-linux-gnu)
 * Instruction Selection (LIR -> MIR).
 *
 * System V SPARCv8 ABI:
 *   - Up to 6 32-bit argument words in %o0..%o5 (%i0..%i5 after `save`);
 *     overflow words on 4-byte-aligned stack at [%sp+92] / [%fp+92].
 *   - Float (1 word) and double (2 consecutive words) are passed in GP regs/stack.
 *   - Integer returns in %o0 (%i0); 64-bit i64 returns in %o0:%o1 (%o0=hi, %o1=lo).
 *   - Hardware FPU f32 returns in %f0; f64 returns in %f0:%f1.
 *   - Aggregate byval(@T) passed by hidden pointer in 1 GP slot.
 *   - Aggregate retbuf(@T) uses hidden sret pointer at [%sp+64], `unimp <size>`
 *     after call delay slot, and callee returning via `jmp %i7+12; restore` with sret in %i0.
 *   - Reuses MI_T2_* MIR opcodes (zero new MOpcode enum values).
 */

#include "analysis/cfg.h"
#include "backend/backend.h"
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

    /* Hidden multi-reg return buffer vreg (for i64 returns in %i0:%i1). */
    MVReg     multi_ret_vreg;
    /* Hidden sret pointer vreg (for PIR_CABI_RET_SRET_X8 at [%fp+64]). */
    MVReg     sret_ptr_vreg;
} Sparc32ISelCtx;

static bool sparc_is_fp_type(PirType ty) {
    return ty.kind == PIR_TYPE_SCALAR &&
           (ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64);
}

static uint8_t sparc_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_F64: return 8u;
            case PIR_SCALAR_I32: case PIR_SCALAR_F32: case PIR_SCALAR_PTR:
            case PIR_SCALAR_VOID: case PIR_SCALAR_I64: case PIR_SCALAR_I128:
            case PIR_SCALAR_VALIST:
                return 4u;
        }
    }
    return 4u;
}

static void emit(Sparc32ISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(Sparc32ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 4u);
}

static MVReg new_fp(Sparc32ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes);
}

static uint32_t eval_imm_u32(const PirOperand *op) {
    uint64_t raw = op->u.imm_int.is_negative ? (UINT64_C(0) - op->u.imm_int.lo) : op->u.imm_int.lo;
    return (uint32_t)(raw & 0xFFFFFFFFu);
}

static void emit_li(Sparc32ISelCtx *c, MVReg dst, uint32_t val, uint32_t loc) {
    MInst li = minst_make(MI_T2_LI, 4u, loc);
    li.op_count = 2u;
    li.ops[0]   = mop_vreg_def(dst);
    li.ops[1]   = mop_imm((int64_t)(int32_t)val);
    emit(c, li);
}

static void emit_copy(Sparc32ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    MInst cp = minst_make(MI_COPY, w, loc);
    cp.op_count = 2u;
    cp.ops[0]   = mop_vreg_def(dst);
    cp.ops[1]   = mop_vreg_use(src);
    emit(c, cp);
}

static void emit_ext(Sparc32ISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
    if (from_w >= 4u) {
        emit_copy(c, dst, src, 4u, loc);
        return;
    }
    MInst e = minst_make(MI_T2_EXT, from_w, loc);
    e.is_signed = is_signed;
    e.op_count  = 2u;
    e.ops[0]    = mop_vreg_def(dst);
    e.ops[1]    = mop_vreg_use(src);
    emit(c, e);
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls) {
    *out_is_func = false;
    *out_is_tls  = false;
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        if (strcmp(mod->funcs.data[i].name, name) == 0) {
            *out_is_func = true;
            return;
        }
    }
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        if (strcmp(mod->globals.data[i].name, name) == 0) {
            *out_is_tls = (mod->globals.data[i].seg == PIR_GSEG_TLS);
            return;
        }
    }
}

static void emit_sym_addr(Sparc32ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    MInst sa = minst_make(MI_T2_SYM_ADDR, 4u, loc);
    sa.op_count = 2u;
    sa.ops[0]   = mop_vreg_def(dst);
    sa.ops[1]   = mop_sym(name, is_func ? 0 : offset, is_func, is_tls, false);
    emit(c, sa);
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit_copy(c, t, dst, 4u, loc);
        MInst ad = minst_make(MI_T2_ADDI, 4u, loc);
        ad.op_count = 3u;
        ad.ops[0]   = mop_vreg_def(dst);
        ad.ops[1]   = mop_vreg_use(t);
        ad.ops[2]   = mop_imm(offset);
        emit(c, ad);
    }
}

static void emit_load_imm_fp(Sparc32ISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    MInst lf = minst_make(MI_T2_LOAD_IMM_FP, w, loc);
    lf.op_count = 2u;
    lf.ops[0]   = mop_vreg_def(dst);
    lf.ops[1]   = mop_imm((int64_t)bits);
    emit(c, lf);
}

static MVReg mat_op(Sparc32ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, eval_imm_u32(op), loc);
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
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            break;
    }
    return new_gp(c);
}

static MVReg mat_ext(Sparc32ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    MVReg v = mat_op(c, op, loc);
    if (w >= 4u) return v;
    MVReg e = new_gp(c);
    emit_ext(c, e, v, w, is_signed, loc);
    return e;
}

static void emit_trap_if_nz(Sparc32ISelCtx *c, MVReg cond, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    MInst br = minst_make(MI_T2_BR_NZ, 4u, loc);
    br.op_count = 2u; br.ops[0] = mop_vreg_use(cond); br.ops[1] = mop_block(trap_mb);
    emit(c, br);

    MInst jc = minst_make(MI_T2_B, 4u, loc);
    jc.op_count = 1u; jc.ops[0] = mop_block(cont_mb);
    emit(c, jc);

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));

    c->cur_mblk = cont_mb;
}

static void emit_trap_if_cmp(Sparc32ISelCtx *c, MCond cc, MVReg lhs, MVReg rhs, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    MInst br = minst_make(MI_T2_BC, 4u, loc);
    br.op_count = 4u;
    br.ops[0] = mop_vreg_use(lhs);
    br.ops[1] = mop_vreg_use(rhs);
    br.ops[2] = mop_cond(cc);
    br.ops[3] = mop_block(trap_mb);
    emit(c, br);

    MInst jc = minst_make(MI_T2_B, 4u, loc);
    jc.op_count = 1u; jc.ops[0] = mop_block(cont_mb);
    emit(c, jc);

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));

    c->cur_mblk = cont_mb;
}

/* =========================================================================
 * Block-Parameter Parallel Copies & Edge Splitting
 * ========================================================================= */

static void emit_branch_pcopy(Sparc32ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    if (bt->arg_count == 0u) return;
    const PirBlock *dst_blk = &c->fn->blocks.data[bt->target];
    MPCopyEntry *ents = (MPCopyEntry *)calloc(bt->arg_count, sizeof(MPCopyEntry));
    if (!ents) abort();
    uint32_t cnt = 0u;

    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        PirValueId dv = dst_blk->params.data[k];
        const PirOperand *aop = &bt->args[k];
        MVReg dvreg = c->val_vreg[dv];
        const MVRegInfo *dvi = &c->mf->vregs.data[dvreg];
        ents[cnt].dst       = dvreg;
        ents[cnt].rclass    = dvi->rclass;
        ents[cnt].byte_size = dvi->byte_size;
        if (aop->kind == PIR_OPER_IMM_INT && dvi->rclass == MREG_CLASS_GP) {
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = (uint64_t)eval_imm_u32(aop);
        } else if (aop->kind == PIR_OPER_IMM_FLOAT && dvi->rclass == MREG_CLASS_FP) {
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = aop->u.imm_float.bits;
        } else {
            ents[cnt].src_is_imm = false;
            ents[cnt].src        = mat_op(c, aop, loc);
        }
        cnt++;
    }
    if (cnt > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, cnt);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }
    free(ents);
}

static uint32_t resolve_edge_target(Sparc32ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    uint32_t dst_mb = c->blk_map[bt->target];
    if (bt->arg_count == 0u) return dst_mb;
    uint32_t tramp = mfunc_new_block(c->mf, NULL);
    uint32_t saved = c->cur_mblk;
    c->cur_mblk = tramp;
    emit_branch_pcopy(c, bt, loc);
    MInst j = minst_make(MI_T2_B, 4u, loc);
    j.op_count = 1u; j.ops[0] = mop_block(dst_mb);
    emit(c, j);
    mfunc_add_edge(c->mf, tramp, dst_mb);
    c->cur_mblk = saved;
    return tramp;
}

/* =========================================================================
 * Call Lowering (Direct & Indirect, SysV SPARCv8)
 * ========================================================================= */

static void isel_call(Sparc32ISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);

    PirCabiRetInfo cabi_ret;
    memset(&cabi_ret, 0, sizeof(cabi_ret));
    bool is_variadic = false;
    const PirParamDecl *callee_params = NULL;
    uint32_t callee_param_count = 0u;
    PirType ret_ty = inst->ty;

    if (!is_ind && inst->operands[0].u.sym.is_func &&
        inst->operands[0].u.sym.id < c->mod->funcs.len) {
        const PirFunction *cal = &c->mod->funcs.data[inst->operands[0].u.sym.id];
        cabi_ret           = cal->cabi_ret;
        is_variadic        = cal->is_variadic;
        callee_params      = cal->params;
        callee_param_count = cal->param_count;
        ret_ty             = cal->ret_type;
    } else if (is_ind && inst->sig_id < c->mod->sigs.len) {
        const PirSigDef *sig = &c->mod->sigs.data[inst->sig_id];
        cabi_ret           = sig->cabi_ret;
        is_variadic        = sig->is_variadic;
        callee_params      = sig->params;
        callee_param_count = sig->param_count;
        ret_ty             = sig->ret_type;
    }

    bool is_multi_ret = (cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    bool is_sret      = (cabi_ret.kind == PIR_CABI_RET_SRET_X8);
    uint32_t first_arg = (is_multi_ret || is_sret) ? 2u : 1u;
    MVReg ret_buf = MVREG_NONE;
    if ((is_multi_ret || is_sret) && inst->operand_count >= 2u) {
        ret_buf = mat_op(c, &inst->operands[1], loc);
    }

    MVReg ind_target = MVREG_NONE;
    if (is_ind) {
        ind_target = mat_op(c, &inst->operands[0], loc);
    }

    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;
    uint32_t eff_fixed = (is_multi_ret || is_sret)
                         ? (callee_param_count > 0u ? callee_param_count - 1u : 0u)
                         : callee_param_count;

    /* Flatten all arguments into 32-bit GP words (SPARCv8 passes even float/double in GP slots!). */
    uint32_t max_words = nargs * 2u + 2u;
    MVReg   *words = (MVReg *)calloc(max_words, sizeof(MVReg));
    if (!words) abort();
    uint32_t nwords = 0u;

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        MVReg v    = mat_op(c, aop, loc);
        bool is_fp = sparc_is_fp_type(aop->type);
        uint8_t w  = sparc_val_width(aop->type);
        uint32_t pi = (is_multi_ret || is_sret) ? (i + 1u) : i;

        /* C variadic promotion: f32 -> f64 */
        if (is_variadic && i >= eff_fixed && is_fp && w == 4u && !aop->call_no_f32_promote) {
            MVReg dv = new_fp(c, 8u);
            MInst cv = minst_make(MI_T2_FCVT_F2F, 8u, loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dv); cv.ops[1] = mop_vreg_use(v);
            emit(c, cv);
            v = dv;
            w = 8u;
        }

        if (is_fp && w == 4u) {
            MVReg gw = new_gp(c);
            MInst mv = minst_make(MI_T2_VMOV_S2G, 4u, loc);
            mv.op_count = 2u; mv.ops[0] = mop_vreg_def(gw); mv.ops[1] = mop_vreg_use(v);
            emit(c, mv);
            words[nwords++] = gw;
        } else if (is_fp && w == 8u) {
            MVReg hi = new_gp(c);
            MVReg lo = new_gp(c);
            MInst mv = minst_make(MI_T2_VMOV_D2G, 8u, loc);
            mv.op_count = 3u; mv.ops[0] = mop_vreg_def(hi); mv.ops[1] = mop_vreg_def(lo); mv.ops[2] = mop_vreg_use(v);
            emit(c, mv);
            words[nwords++] = hi;
            words[nwords++] = lo;
        } else {
            if (w < 4u) {
                bool sext = (callee_params && pi < callee_param_count &&
                             (callee_params[pi].attrs & PIR_PATTR_SIGNEXT) != 0u);
                MVReg wv = new_gp(c);
                emit_ext(c, wv, v, w, sext, loc);
                v = wv;
            }
            words[nwords++] = v;
        }
    }

    uint64_t stack_words = (nwords > 6u) ? (uint64_t)(nwords - 6u) : 0u;
    uint64_t out_bytes   = (stack_words * 4u + 7u) & ~UINT64_C(7);
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    /* 1. Store hidden sret pointer at [%sp+64] (encoded as MI_STORE_OUTARG imm = -28). */
    if (is_sret && ret_buf != MVREG_NONE) {
        MInst st = minst_make(MI_STORE_OUTARG, 4u, loc);
        st.op_count = 2u; st.ops[0] = mop_vreg_use(ret_buf); st.ops[1] = mop_imm(-28);
        emit(c, st);
    }

    /* 2. Store overflow arguments (word 6+) at [%sp + 92 + (k-6)*4]. */
    for (uint32_t k = 6u; k < nwords; ++k) {
        MInst st = minst_make(MI_STORE_OUTARG, 4u, loc);
        st.op_count = 2u; st.ops[0] = mop_vreg_use(words[k]); st.ops[1] = mop_imm((int64_t)((k - 6u) * 4u));
        emit(c, st);
    }

    /* 3. Copy words 0..5 into fixed %o0..%o5 right before the call. */
    uint32_t reg_words = nwords < 6u ? nwords : 6u;
    for (uint32_t k = 0u; k < reg_words; ++k) {
        MInst cp = minst_make(MI_COPY, 4u, loc);
        cp.op_count = 2u; cp.ops[0] = mop_preg_def(SPARC_O(k)); cp.ops[1] = mop_vreg_use(words[k]);
        emit(c, cp);
    }

    uint32_t sret_unimp = is_sret ? (1u + (uint32_t)(cabi_ret.agg_size & 0xFFFu)) : 0u;
    if (is_ind) {
        MInst ci = minst_make(MI_T2_CALL_IND, 4u, loc);
        ci.is_call  = true;
        ci.aux_id   = sret_unimp;
        ci.op_count = 1u;
        ci.ops[0]   = mop_vreg_use(ind_target);
        emit(c, ci);
    } else {
        MInst cl = minst_make(MI_T2_CALL, 4u, loc);
        cl.is_call  = true;
        cl.aux_id   = sret_unimp;
        cl.op_count = 1u;
        cl.ops[0]   = mop_sym(inst->operands[0].u.sym.name, 0, true, false, false);
        emit(c, cl);
    }

    /* 4. Capture return value(s) */
    if (is_multi_ret && ret_buf != MVREG_NONE) {
        /* Big-endian 64-bit i64 return in %o0:%o1 (%o0=hi at +0, %o1=lo at +4). */
        MVReg r0 = new_gp(c);
        MVReg r1 = new_gp(c);
        MInst c0 = minst_make(MI_COPY, 4u, loc);
        c0.op_count = 2u; c0.ops[0] = mop_vreg_def(r0); c0.ops[1] = mop_preg_use(SPARC_O0);
        emit(c, c0);
        MInst c1 = minst_make(MI_COPY, 4u, loc);
        c1.op_count = 2u; c1.ops[0] = mop_vreg_def(r1); c1.ops[1] = mop_preg_use(SPARC_O1);
        emit(c, c1);

        MInst s0 = minst_make(MI_T2_ST, 4u, loc);
        s0.op_count = 3u; s0.ops[0] = mop_vreg_use(r0); s0.ops[1] = mop_vreg_use(ret_buf); s0.ops[2] = mop_imm(0);
        emit(c, s0);
        MInst s1 = minst_make(MI_T2_ST, 4u, loc);
        s1.op_count = 3u; s1.ops[0] = mop_vreg_use(r1); s1.ops[1] = mop_vreg_use(ret_buf); s1.ops[2] = mop_imm(4);
        emit(c, s1);
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (sparc_is_fp_type(ret_ty)) {
            uint8_t fw = sparc_val_width(ret_ty);
            MInst cp = minst_make(MI_COPY, fw, loc);
            cp.op_count = 2u; cp.ops[0] = mop_vreg_def(dst); cp.ops[1] = mop_preg_use(SPARC_F(0u));
            emit(c, cp);
        } else {
            MInst cp = minst_make(MI_COPY, 4u, loc);
            cp.op_count = 2u; cp.ops[0] = mop_vreg_def(dst); cp.ops[1] = mop_preg_use(SPARC_O0);
            emit(c, cp);
        }
    }

    free(words);
}

/* =========================================================================
 * Instruction Selection Per LIR Instruction
 * ========================================================================= */

static void isel_inst(Sparc32ISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;
    MVReg dst = (inst->results[0] != PIR_INVALID_ID) ? c->val_vreg[inst->results[0]] : MVREG_NONE;
    uint8_t w = sparc_val_width(inst->ty);

    switch (inst->op) {
        case PIR_OP_CONST: {
            const PirOperand *op = &inst->operands[0];
            if (op->kind == PIR_OPER_IMM_FLOAT) {
                emit_load_imm_fp(c, dst, op->u.imm_float.bits, w, loc);
            } else if (op->kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, op->u.sym.name, op->u.sym.offset, loc);
            } else {
                emit_li(c, dst, eval_imm_u32(op), loc);
            }
            break;
        }

        case PIR_OP_ADDR:
            emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            break;

        case PIR_OP_ALLOCA_PTR: {
            uint32_t slot = c->alloca_slot[inst->results[0]];
            MInst fa = minst_make(MI_FRAME_ADDR, 4u, loc);
            fa.op_count = 3u;
            fa.ops[0] = mop_vreg_def(dst); fa.ops[1] = mop_slot(slot); fa.ops[2] = mop_imm(0);
            emit(c, fa);
            break;
        }

        case PIR_OP_ALLOCA_DYN: {
            MVReg sz = mat_op(c, &inst->operands[0], loc);
            uint32_t al = inst->align > 8u ? inst->align : 8u;
            MInst ad = minst_make(MI_T2_ADJ_SP, 4u, loc);
            ad.op_count = 3u;
            ad.ops[0] = mop_vreg_def(dst);
            ad.ops[1] = mop_vreg_use(sz);
            ad.ops[2] = mop_imm((int64_t)al);
            emit(c, ad);
            c->mf->has_alloca_dyn = true;
            break;
        }

        case PIR_OP_STACKSAVE: {
            MInst gsp = minst_make(MI_T2_MOV, 4u, loc);
            gsp.op_count = 2u; gsp.ops[0] = mop_vreg_def(dst); gsp.ops[1] = mop_preg_use(SPARC_SP);
            emit(c, gsp);
            break;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg sv = mat_op(c, &inst->operands[0], loc);
            MInst ssp = minst_make(MI_T2_MOV, 4u, loc);
            ssp.op_count = 2u; ssp.ops[0] = mop_preg_def(SPARC_SP); ssp.ops[1] = mop_vreg_use(sv);
            emit(c, ssp);
            c->mf->has_alloca_dyn = true;
            break;
        }

        case PIR_OP_PTR_ADD: {
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t off = (int64_t)(int32_t)eval_imm_u32(&inst->operands[1]);
                if (off == 0) {
                    emit_copy(c, dst, base, 4u, loc);
                } else {
                    MInst ad = minst_make(MI_T2_ADDI, 4u, loc);
                    ad.op_count = 3u;
                    ad.ops[0] = mop_vreg_def(dst); ad.ops[1] = mop_vreg_use(base); ad.ops[2] = mop_imm(off);
                    emit(c, ad);
                }
            } else {
                MVReg off = mat_op(c, &inst->operands[1], loc);
                MInst ad = minst_make(MI_T2_ADD, 4u, loc);
                ad.op_count = 3u;
                ad.ops[0] = mop_vreg_def(dst); ad.ops[1] = mop_vreg_use(base); ad.ops[2] = mop_vreg_use(off);
                emit(c, ad);
            }
            break;
        }

        case PIR_OP_LOAD: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t al = (inst->align > 0u && inst->align < 16u) ? (uint8_t)inst->align : 0u;
            if (sparc_is_fp_type(inst->ty)) {
                MInst ld = minst_make(MI_T2_VLD, w, loc);
                ld.aux_width = al;
                ld.op_count  = 3u;
                ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
                emit(c, ld);
            } else {
                MInst ld = minst_make(MI_T2_LD, w, loc);
                ld.is_signed = false;
                ld.aux_width = al;
                ld.op_count  = 3u;
                ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
                emit(c, ld);
            }
            break;
        }

        case PIR_OP_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t sw = sparc_val_width(inst->operands[0].type);
            uint8_t al = (inst->align > 0u && inst->align < 16u) ? (uint8_t)inst->align : 0u;
            if (sparc_is_fp_type(inst->operands[0].type)) {
                MInst st = minst_make(MI_T2_VST, sw, loc);
                st.aux_width = al;
                st.op_count  = 3u;
                st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_vreg_use(ptr); st.ops[2] = mop_imm(0);
                emit(c, st);
            } else {
                MInst st = minst_make(MI_T2_ST, sw, loc);
                st.aux_width = al;
                st.op_count  = 3u;
                st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_vreg_use(ptr); st.ops[2] = mop_imm(0);
                emit(c, st);
            }
            break;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            bool is_add = (inst->op == PIR_OP_ADD);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst op = minst_make(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc);
                op.op_count = 3u;
                op.ops[0] = mop_vreg_def(dst); op.ops[1] = mop_vreg_use(lhs); op.ops[2] = mop_vreg_use(rhs);
                emit(c, op);
            } else if (trap_u) {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, false, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                MVReg raw = new_gp(c);
                MInst op = minst_make(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc);
                op.op_count = 3u; op.ops[0] = mop_vreg_def(raw); op.ops[1] = mop_vreg_use(lhs); op.ops[2] = mop_vreg_use(rhs);
                emit(c, op);

                uint32_t max_u = (w == 1u) ? 0xFFu : (w == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
                MVReg ovf = new_gp(c);
                if (is_add && w < 4u) {
                    MVReg lim = new_gp(c); emit_li(c, lim, max_u, loc);
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(raw); cm.ops[2] = mop_vreg_use(lim); cm.ops[3] = mop_cond(MCOND_HI);
                    emit(c, cm);
                } else if (is_add) {
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(raw); cm.ops[2] = mop_vreg_use(lhs); cm.ops[3] = mop_cond(MCOND_CC);
                    emit(c, cm);
                } else {
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(lhs); cm.ops[2] = mop_vreg_use(rhs); cm.ops[3] = mop_cond(MCOND_CC);
                    emit(c, cm);
                }
                emit_trap_if_nz(c, ovf, loc);
                emit_copy(c, dst, raw, 4u, loc);
            } else {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, true, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, true, loc);
                MVReg raw = new_gp(c);
                MInst op = minst_make(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc);
                op.op_count = 3u; op.ops[0] = mop_vreg_def(raw); op.ops[1] = mop_vreg_use(lhs); op.ops[2] = mop_vreg_use(rhs);
                emit(c, op);

                MVReg ovf = new_gp(c);
                if (w < 4u) {
                    MVReg er = new_gp(c);
                    emit_ext(c, er, raw, w, true, loc);
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(er); cm.ops[2] = mop_vreg_use(raw); cm.ops[3] = mop_cond(MCOND_NE);
                    emit(c, cm);
                } else {
                    MVReg t1 = new_gp(c);
                    MInst x1 = minst_make(MI_T2_XOR, 4u, loc);
                    x1.op_count = 3u; x1.ops[0] = mop_vreg_def(t1); x1.ops[1] = mop_vreg_use(raw); x1.ops[2] = mop_vreg_use(lhs);
                    emit(c, x1);
                    MVReg t2 = new_gp(c);
                    MInst x2 = minst_make(MI_T2_XOR, 4u, loc);
                    x2.op_count = 3u; x2.ops[0] = mop_vreg_def(t2);
                    x2.ops[1] = mop_vreg_use(is_add ? raw : lhs);
                    x2.ops[2] = mop_vreg_use(rhs);
                    emit(c, x2);
                    MVReg t3 = new_gp(c);
                    MInst an = minst_make(MI_T2_AND, 4u, loc);
                    an.op_count = 3u; an.ops[0] = mop_vreg_def(t3); an.ops[1] = mop_vreg_use(t1); an.ops[2] = mop_vreg_use(t2);
                    emit(c, an);
                    MVReg zr = new_gp(c); emit_li(c, zr, 0u, loc);
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(t3); cm.ops[2] = mop_vreg_use(zr); cm.ops[3] = mop_cond(MCOND_LT);
                    emit(c, cm);
                }
                emit_trap_if_nz(c, ovf, loc);
                emit_copy(c, dst, raw, 4u, loc);
            }
            break;
        }

        case PIR_OP_MUL: {
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst ml = minst_make(MI_T2_MUL, 4u, loc);
                ml.op_count = 3u;
                ml.ops[0] = mop_vreg_def(dst); ml.ops[1] = mop_vreg_use(lhs); ml.ops[2] = mop_vreg_use(rhs);
                emit(c, ml);
            } else if (trap_u) {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, false, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                MVReg lo = new_gp(c);
                MVReg hi = new_gp(c);
                MInst mw = minst_make(MI_T2_MUL_WIDE, 4u, loc);
                mw.is_signed = false;
                mw.op_count  = 4u;
                mw.ops[0] = mop_vreg_def(lo); mw.ops[1] = mop_vreg_def(hi);
                mw.ops[2] = mop_vreg_use(lhs); mw.ops[3] = mop_vreg_use(rhs);
                emit(c, mw);

                uint32_t max_u = (w == 1u) ? 0xFFu : (w == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
                MVReg ovf = new_gp(c);
                if (w < 4u) {
                    MVReg lim = new_gp(c); emit_li(c, lim, max_u, loc);
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(lo); cm.ops[2] = mop_vreg_use(lim); cm.ops[3] = mop_cond(MCOND_HI);
                    emit(c, cm);
                } else {
                    MVReg zr = new_gp(c); emit_li(c, zr, 0u, loc);
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(hi); cm.ops[2] = mop_vreg_use(zr); cm.ops[3] = mop_cond(MCOND_NE);
                    emit(c, cm);
                }
                emit_trap_if_nz(c, ovf, loc);
                emit_copy(c, dst, lo, 4u, loc);
            } else {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, true, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, true, loc);
                MVReg lo = new_gp(c);
                MVReg hi = new_gp(c);
                MInst mw = minst_make(MI_T2_MUL_WIDE, 4u, loc);
                mw.is_signed = true;
                mw.op_count  = 4u;
                mw.ops[0] = mop_vreg_def(lo); mw.ops[1] = mop_vreg_def(hi);
                mw.ops[2] = mop_vreg_use(lhs); mw.ops[3] = mop_vreg_use(rhs);
                emit(c, mw);

                MVReg ovf = new_gp(c);
                if (w < 4u) {
                    MVReg el = new_gp(c);
                    emit_ext(c, el, lo, w, true, loc);
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(el); cm.ops[2] = mop_vreg_use(lo); cm.ops[3] = mop_cond(MCOND_NE);
                    emit(c, cm);
                } else {
                    MVReg sgn = new_gp(c);
                    MInst sr = minst_make(MI_T2_ASRI, 4u, loc);
                    sr.op_count = 3u; sr.ops[0] = mop_vreg_def(sgn); sr.ops[1] = mop_vreg_use(lo); sr.ops[2] = mop_imm(31);
                    emit(c, sr);
                    MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
                    cm.op_count = 4u; cm.ops[0] = mop_vreg_def(ovf); cm.ops[1] = mop_vreg_use(hi); cm.ops[2] = mop_vreg_use(sgn); cm.ops[3] = mop_cond(MCOND_NE);
                    emit(c, cm);
                }
                emit_trap_if_nz(c, ovf, loc);
                emit_copy(c, dst, lo, 4u, loc);
            }
            break;
        }

        case PIR_OP_MUL_WIDE_S:
        case PIR_OP_MUL_WIDE_U: {
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);
            MVReg rlo = c->val_vreg[inst->results[0]];
            MVReg rhi = c->val_vreg[inst->results[1]];
            if (w == 4u) {
                MInst mw = minst_make(MI_T2_MUL_WIDE, 4u, loc);
                mw.is_signed = is_s;
                mw.op_count  = 4u;
                mw.ops[0] = mop_vreg_def(rlo); mw.ops[1] = mop_vreg_def(rhi);
                mw.ops[2] = mop_vreg_use(lhs); mw.ops[3] = mop_vreg_use(rhs);
                emit(c, mw);
            } else {
                MVReg prod = new_gp(c);
                MInst ml = minst_make(MI_T2_MUL, 4u, loc);
                ml.op_count = 3u; ml.ops[0] = mop_vreg_def(prod); ml.ops[1] = mop_vreg_use(lhs); ml.ops[2] = mop_vreg_use(rhs);
                emit(c, ml);
                emit_copy(c, rlo, prod, 4u, loc);
                MInst sh = minst_make(is_s ? MI_T2_ASRI : MI_T2_LSRI, 4u, loc);
                sh.op_count = 3u; sh.ops[0] = mop_vreg_def(rhi); sh.ops[1] = mop_vreg_use(prod); sh.ops[2] = mop_imm((int64_t)(w * 8u));
                emit(c, sh);
            }
            break;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U: {
            bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);

            MVReg zr = new_gp(c); emit_li(c, zr, 0u, loc);
            emit_trap_if_cmp(c, MCOND_EQ, rhs, zr, loc);

            if (is_s) {
                uint32_t smin_v = (w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u;
                MVReg vmin = new_gp(c); emit_li(c, vmin, smin_v, loc);
                MVReg vm1  = new_gp(c); emit_li(c, vm1, 0xFFFFFFFFu, loc);
                MVReg c1 = new_gp(c);
                MInst m1 = minst_make(MI_T2_CMP_SET, 4u, loc);
                m1.op_count = 4u; m1.ops[0] = mop_vreg_def(c1); m1.ops[1] = mop_vreg_use(lhs); m1.ops[2] = mop_vreg_use(vmin); m1.ops[3] = mop_cond(MCOND_EQ);
                emit(c, m1);
                MVReg c2 = new_gp(c);
                MInst m2 = minst_make(MI_T2_CMP_SET, 4u, loc);
                m2.op_count = 4u; m2.ops[0] = mop_vreg_def(c2); m2.ops[1] = mop_vreg_use(rhs); m2.ops[2] = mop_vreg_use(vm1); m2.ops[3] = mop_cond(MCOND_EQ);
                emit(c, m2);
                MVReg both = new_gp(c);
                MInst ba = minst_make(MI_T2_AND, 4u, loc);
                ba.op_count = 3u; ba.ops[0] = mop_vreg_def(both); ba.ops[1] = mop_vreg_use(c1); ba.ops[2] = mop_vreg_use(c2);
                emit(c, ba);
                if ((inst->flags & PIR_FLAG_TRAP) != 0u || (inst->flags & PIR_FLAG_TRAP_S) != 0u) {
                    emit_trap_if_nz(c, both, loc);
                } else {
                    /* SPARCv8 sdiv saturates INT_MIN/-1 to INT_MAX instead of wrapping!
                     * Use safe divisor = 1 when both==1 so wrap mode gives exact INT_MIN / 0! */
                    MVReg one = new_gp(c); emit_li(c, one, 1u, loc);
                    MVReg safe_r = new_gp(c);
                    MInst sr = minst_make(MI_T2_SELECT, 4u, loc);
                    sr.op_count = 4u; sr.ops[0] = mop_vreg_def(safe_r); sr.ops[1] = mop_vreg_use(both); sr.ops[2] = mop_vreg_use(one); sr.ops[3] = mop_vreg_use(rhs);
                    emit(c, sr);
                    rhs = safe_r;
                }
            }

            MVReg q = is_rem ? new_gp(c) : dst;
            MInst dv = minst_make(MI_T2_DIV, 4u, loc);
            dv.is_signed = is_s;
            dv.op_count  = 3u;
            dv.ops[0] = mop_vreg_def(q); dv.ops[1] = mop_vreg_use(lhs); dv.ops[2] = mop_vreg_use(rhs);
            emit(c, dv);
            if (is_rem) {
                MVReg p = new_gp(c);
                MInst ml = minst_make(MI_T2_MUL, 4u, loc);
                ml.op_count = 3u; ml.ops[0] = mop_vreg_def(p); ml.ops[1] = mop_vreg_use(q); ml.ops[2] = mop_vreg_use(rhs);
                emit(c, ml);
                MInst sb = minst_make(MI_T2_SUB, 4u, loc);
                sb.op_count = 3u; sb.ops[0] = mop_vreg_def(dst); sb.ops[1] = mop_vreg_use(lhs); sb.ops[2] = mop_vreg_use(p);
                emit(c, sb);
            }
            break;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MOpcode mop = (inst->op == PIR_OP_AND) ? MI_T2_AND
                        : (inst->op == PIR_OP_OR)  ? MI_T2_OR : MI_T2_XOR;
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MInst op = minst_make(mop, 4u, loc);
            op.op_count = 3u;
            op.ops[0] = mop_vreg_def(dst); op.ops[1] = mop_vreg_use(lhs); op.ops[2] = mop_vreg_use(rhs);
            emit(c, op);
            break;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            bool is_shl = (inst->op == PIR_OP_SHL);
            bool is_sar = (inst->op == PIR_OP_SAR);
            uint32_t bits = (uint32_t)w * 8u;
            MVReg lhs = is_shl ? mat_op(c, &inst->operands[0], loc)
                               : mat_ext(c, &inst->operands[0], w, is_sar, loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t sh = eval_imm_u32(&inst->operands[1]);
                if ((inst->flags & PIR_FLAG_TRAP) != 0u && sh >= bits) {
                    emit(c, minst_make(MI_T2_TRAP, 4u, loc));
                    emit_li(c, dst, 0u, loc);
                } else {
                    sh &= (bits - 1u);
                    if (sh == 0u) {
                        emit_copy(c, dst, lhs, 4u, loc);
                    } else {
                        MOpcode sop = is_shl ? MI_T2_SHLI : is_sar ? MI_T2_ASRI : MI_T2_LSRI;
                        MInst s = minst_make(sop, 4u, loc);
                        s.op_count = 3u;
                        s.ops[0] = mop_vreg_def(dst); s.ops[1] = mop_vreg_use(lhs); s.ops[2] = mop_imm((int64_t)sh);
                        emit(c, s);
                    }
                }
            } else {
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                if ((inst->flags & PIR_FLAG_TRAP) != 0u) {
                    MVReg lim = new_gp(c); emit_li(c, lim, bits, loc);
                    emit_trap_if_cmp(c, MCOND_CS, rhs, lim, loc);
                }
                MVReg cnt = new_gp(c);
                MInst an = minst_make(MI_T2_ANDI, 4u, loc);
                an.op_count = 3u;
                an.ops[0] = mop_vreg_def(cnt); an.ops[1] = mop_vreg_use(rhs); an.ops[2] = mop_imm((int64_t)(bits - 1u));
                emit(c, an);
                MOpcode sop = is_shl ? MI_T2_SHL : is_sar ? MI_T2_ASR : MI_T2_LSR;
                MInst s = minst_make(sop, 4u, loc);
                s.op_count = 3u;
                s.ops[0] = mop_vreg_def(dst); s.ops[1] = mop_vreg_use(lhs); s.ops[2] = mop_vreg_use(cnt);
                emit(c, s);
            }
            break;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            uint8_t cw = sparc_val_width(inst->operands[0].type);
            MVReg lhs = mat_ext(c, &inst->operands[0], cw, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], cw, is_s, loc);
            MCond cc = MCOND_EQ;
            if      (inst->op == PIR_OP_CMP_EQ)   cc = MCOND_EQ;
            else if (inst->op == PIR_OP_CMP_NE)   cc = MCOND_NE;
            else if (inst->op == PIR_OP_CMP_LT_S) cc = MCOND_LT;
            else if (inst->op == PIR_OP_CMP_LE_S) cc = MCOND_LE;
            else if (inst->op == PIR_OP_CMP_GT_S) cc = MCOND_GT;
            else if (inst->op == PIR_OP_CMP_GE_S) cc = MCOND_GE;
            else if (inst->op == PIR_OP_CMP_LT_U) cc = MCOND_CC;
            else if (inst->op == PIR_OP_CMP_LE_U) cc = MCOND_LS;
            else if (inst->op == PIR_OP_CMP_GT_U) cc = MCOND_HI;
            else if (inst->op == PIR_OP_CMP_GE_U) cc = MCOND_CS;
            MInst cm = minst_make(MI_T2_CMP_SET, 4u, loc);
            cm.op_count = 4u;
            cm.ops[0] = mop_vreg_def(dst); cm.ops[1] = mop_vreg_use(lhs); cm.ops[2] = mop_vreg_use(rhs); cm.ops[3] = mop_cond(cc);
            emit(c, cm);
            break;
        }

        case PIR_OP_FADD:
        case PIR_OP_FSUB:
        case PIR_OP_FMUL:
        case PIR_OP_FDIV: {
            MOpcode fop = (inst->op == PIR_OP_FADD) ? MI_T2_FADD
                        : (inst->op == PIR_OP_FSUB) ? MI_T2_FSUB
                        : (inst->op == PIR_OP_FMUL) ? MI_T2_FMUL : MI_T2_FDIV;
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            MInst f = minst_make(fop, w, loc);
            f.op_count = 3u;
            f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(a); f.ops[2] = mop_vreg_use(b);
            emit(c, f);
            break;
        }

        case PIR_OP_FNEG: {
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MInst f = minst_make(MI_T2_FNEG, w, loc);
            f.op_count = 2u;
            f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(a);
            emit(c, f);
            break;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE:
        case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            uint8_t fw = sparc_val_width(inst->operands[0].type);
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            uint32_t pred = (uint32_t)(inst->op - PIR_OP_FCMP_OEQ);
            MInst fc = minst_make(MI_T2_FCMP_SET, fw, loc);
            fc.aux_id   = pred;
            fc.op_count = 3u;
            fc.ops[0] = mop_vreg_def(dst); fc.ops[1] = mop_vreg_use(a); fc.ops[2] = mop_vreg_use(b);
            emit(c, fc);
            break;
        }

        case PIR_OP_TRUNC: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_ext(c, dst, src, w, false, loc);
            break;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            uint8_t sw = sparc_val_width(inst->operands[0].type);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_ext(c, dst, src, sw, inst->op == PIR_OP_SEXT, loc);
            break;
        }

        case PIR_OP_FPEXT:
        case PIR_OP_FPTRUNC: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst cv = minst_make(MI_T2_FCVT_F2F, w, loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            break;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            bool is_s = (inst->op == PIR_OP_SITOFP);
            uint8_t sw = sparc_val_width(inst->operands[0].type);
            MVReg src = mat_ext(c, &inst->operands[0], sw, is_s, loc);
            MInst cv = minst_make(MI_T2_FCVT_I2F, w, loc);
            cv.is_signed = is_s;
            cv.op_count  = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            break;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            bool is_s   = (inst->op == PIR_OP_FPTOSI);
            bool is_sat = (inst->flags & PIR_FLAG_SAT) != 0u;
            bool is_trp = (inst->flags & PIR_FLAG_TRAP) != 0u;
            uint8_t fw  = sparc_val_width(inst->operands[0].type);
            MVReg src   = mat_op(c, &inst->operands[0], loc);
            MInst cv    = minst_make(MI_T2_FCVT_F2I, fw, loc);
            cv.is_signed = is_s;
            cv.aux_width = w;
            cv.aux_id    = is_trp ? 2u : is_sat ? 1u : 0u;
            cv.op_count  = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            break;
        }

        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, 4u, loc);
            break;
        }

        case PIR_OP_BITCAST: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            bool dst_fp = sparc_is_fp_type(inst->ty);
            bool src_fp = sparc_is_fp_type(inst->operands[0].type);
            if (!dst_fp && !src_fp) {
                emit_copy(c, dst, src, 4u, loc);
            } else if (dst_fp && src_fp) {
                emit_copy(c, dst, src, w, loc);
            } else if (dst_fp && !src_fp) {
                MInst mv = minst_make(MI_T2_VMOV_G2S, 4u, loc);
                mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_vreg_use(src);
                emit(c, mv);
            } else {
                MInst mv = minst_make(MI_T2_VMOV_S2G, 4u, loc);
                mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_vreg_use(src);
                emit(c, mv);
            }
            break;
        }

        case PIR_OP_SELECT: {
            uint8_t cw = sparc_val_width(inst->operands[0].type);
            MVReg cond = mat_ext(c, &inst->operands[0], cw, false, loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            MInst sl   = minst_make(sparc_is_fp_type(inst->ty) ? MI_T2_FSELECT : MI_T2_SELECT, w, loc);
            sl.op_count = 4u;
            sl.ops[0] = mop_vreg_def(dst);
            sl.ops[1] = mop_vreg_use(cond);
            sl.ops[2] = mop_vreg_use(tv);
            sl.ops[3] = mop_vreg_use(fv);
            emit(c, sl);
            break;
        }

        case PIR_OP_FENCE:
            emit(c, minst_make(MI_T2_DMB, 4u, loc));
            break;

        case PIR_OP_ATOMIC_LOAD: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make(MI_T2_ATOMIC_LD, w, loc);
            ld.op_count = 2u; ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr);
            emit(c, ld);
            break;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t sw = sparc_val_width(inst->operands[0].type);
            MInst st = minst_make(MI_T2_ATOMIC_ST, sw, loc);
            st.op_count = 2u; st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_vreg_use(ptr);
            emit(c, st);
            break;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            MInst rmw = minst_make(MI_T2_ATOMIC_RMW, w, loc);
            rmw.aux_id   = (uint32_t)inst->rmw_op;
            rmw.op_count = 3u;
            rmw.ops[0] = mop_vreg_def(dst); rmw.ops[1] = mop_vreg_use(ptr); rmw.ops[2] = mop_vreg_use(val);
            emit(c, rmw);
            break;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg exp = mat_op(c, &inst->operands[1], loc);
            MVReg des = mat_op(c, &inst->operands[2], loc);
            MVReg r_old = c->val_vreg[inst->results[0]];
            MVReg r_ok  = c->val_vreg[inst->results[1]];
            MInst cas = minst_make(MI_T2_ATOMIC_CAS, w, loc);
            cas.op_count = 5u;
            cas.ops[0] = mop_vreg_def(r_old);
            cas.ops[1] = mop_vreg_def(r_ok);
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

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            MInst vs = minst_make(MI_VA_START, 4u, loc);
            vs.op_count = 1u; vs.ops[0] = mop_vreg_use(ap);
            emit(c, vs);
            break;
        }

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            MInst j = minst_make(MI_T2_B, 4u, loc);
            j.op_count = 1u; j.ops[0] = mop_block(dst_mb);
            emit(c, j);
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            break;
        }

        case PIR_OP_BR: {
            uint8_t cw = sparc_val_width(inst->operands[0].type);
            MVReg cond = mat_ext(c, &inst->operands[0], cw, false, loc);
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);

            MInst bn = minst_make(MI_T2_BR_NZ, 4u, loc);
            bn.op_count = 2u; bn.ops[0] = mop_vreg_use(cond); bn.ops[1] = mop_block(t_mb);
            emit(c, bn);

            MInst jf = minst_make(MI_T2_B, 4u, loc);
            jf.op_count = 1u; jf.ops[0] = mop_block(f_mb);
            emit(c, jf);

            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            break;
        }

        case PIR_OP_SWITCH: {
            uint8_t cw = sparc_val_width(inst->operands[0].type);
            MVReg val = mat_ext(c, &inst->operands[0], cw, false, loc);
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t nc = inst->switch_case_count;

            bool use_tbl = false;
            int64_t lo_k = 0, hi_k = 0;
            if (nc >= 4u) {
                uint64_t r0 = inst->switch_cases[0].is_negative
                              ? (UINT64_C(0) - inst->switch_cases[0].case_lo)
                              : inst->switch_cases[0].case_lo;
                lo_k = hi_k = (int64_t)(int32_t)(r0 & 0xFFFFFFFFu);
                for (uint32_t k = 1u; k < nc; ++k) {
                    uint64_t rk = inst->switch_cases[k].is_negative
                                  ? (UINT64_C(0) - inst->switch_cases[k].case_lo)
                                  : inst->switch_cases[k].case_lo;
                    int64_t kv = (int64_t)(int32_t)(rk & 0xFFFFFFFFu);
                    if (kv < lo_k) lo_k = kv;
                    if (kv > hi_k) hi_k = kv;
                }
                int64_t span = hi_k - lo_k;
                if (span >= 0 && (uint64_t)span <= (uint64_t)nc * 2u + 16u && span <= 1024) {
                    use_tbl = true;
                }
            }

            if (use_tbl) {
                uint32_t nent = (uint32_t)(hi_k - lo_k + 1);
                uint32_t *targs = (uint32_t *)malloc((size_t)nent * sizeof(uint32_t));
                if (!targs) abort();
                for (uint32_t e = 0u; e < nent; ++e) targs[e] = def_mb;
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint64_t rk = inst->switch_cases[k].is_negative
                                  ? (UINT64_C(0) - inst->switch_cases[k].case_lo)
                                  : inst->switch_cases[k].case_lo;
                    int64_t kv = (int64_t)(int32_t)(rk & 0xFFFFFFFFu);
                    uint32_t idx = (uint32_t)(kv - lo_k);
                    targs[idx] = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                }
                uint32_t jtid = mfunc_add_jtable(c->mf, lo_k, nent, targs, def_mb);
                free(targs);

                MVReg idx = new_gp(c);
                if (lo_k == 0) {
                    emit_copy(c, idx, val, 4u, loc);
                } else {
                    MInst ad = minst_make(MI_T2_ADDI, 4u, loc);
                    ad.op_count = 3u; ad.ops[0] = mop_vreg_def(idx); ad.ops[1] = mop_vreg_use(val); ad.ops[2] = mop_imm(-lo_k);
                    emit(c, ad);
                }
                MVReg lim = new_gp(c); emit_li(c, lim, nent, loc);
                MInst br = minst_make(MI_T2_BC, 4u, loc);
                br.op_count = 4u;
                br.ops[0] = mop_vreg_use(idx); br.ops[1] = mop_vreg_use(lim);
                br.ops[2] = mop_cond(MCOND_CS); br.ops[3] = mop_block(def_mb);
                emit(c, br);

                MInst sw = minst_make(MI_T2_SWITCH_TBL, 4u, loc);
                sw.op_count = 2u; sw.ops[0] = mop_vreg_use(idx); sw.ops[1] = mop_jtable(jtid);
                emit(c, sw);

                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                const MJTable *jt = &c->mf->jtables.data[jtid];
                for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                    mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[e]);
                }
            } else {
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint32_t tgt_mb = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    uint64_t rk = inst->switch_cases[k].is_negative
                                  ? (UINT64_C(0) - inst->switch_cases[k].case_lo)
                                  : inst->switch_cases[k].case_lo;
                    uint32_t kv = (uint32_t)(rk & 0xFFFFFFFFu);
                    if (cw == 1u) kv &= 0xFFu;
                    else if (cw == 2u) kv &= 0xFFFFu;
                    MVReg kv_r = new_gp(c); emit_li(c, kv_r, kv, loc);
                    MInst br = minst_make(MI_T2_BC, 4u, loc);
                    br.op_count = 4u;
                    br.ops[0] = mop_vreg_use(val); br.ops[1] = mop_vreg_use(kv_r);
                    br.ops[2] = mop_cond(MCOND_EQ); br.ops[3] = mop_block(tgt_mb);
                    emit(c, br);
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt_mb);
                }
                MInst jd = minst_make(MI_T2_B, 4u, loc);
                jd.op_count = 1u; jd.ops[0] = mop_block(def_mb);
                emit(c, jd);
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            break;
        }

        case PIR_OP_RET: {
            MInst rt = minst_make(MI_T2_RET, 4u, loc);
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_SRET_X8 && c->sret_ptr_vreg != MVREG_NONE) {
                /* SPARCv8 struct return: return sret pointer in %i0 and skip caller's `unimp`! */
                MInst cp = minst_make(MI_COPY, 4u, loc);
                cp.op_count = 2u; cp.ops[0] = mop_preg_def(SPARC_I0); cp.ops[1] = mop_vreg_use(c->sret_ptr_vreg);
                emit(c, cp);
                rt.aux_id = 1u;
            } else if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_vreg != MVREG_NONE) {
                /* Big-endian 64-bit i64 return in %i0 (hi at +0) and %i1 (lo at +4). */
                MVReg r0 = new_gp(c);
                MVReg r1 = new_gp(c);
                MInst l0 = minst_make(MI_T2_LD, 4u, loc);
                l0.op_count = 3u; l0.ops[0] = mop_vreg_def(r0); l0.ops[1] = mop_vreg_use(c->multi_ret_vreg); l0.ops[2] = mop_imm(0);
                emit(c, l0);
                MInst l1 = minst_make(MI_T2_LD, 4u, loc);
                l1.op_count = 3u; l1.ops[0] = mop_vreg_def(r1); l1.ops[1] = mop_vreg_use(c->multi_ret_vreg); l1.ops[2] = mop_imm(4);
                emit(c, l1);
                MInst c0 = minst_make(MI_COPY, 4u, loc);
                c0.op_count = 2u; c0.ops[0] = mop_preg_def(SPARC_I0); c0.ops[1] = mop_vreg_use(r0);
                emit(c, c0);
                MInst c1 = minst_make(MI_COPY, 4u, loc);
                c1.op_count = 2u; c1.ops[0] = mop_preg_def(SPARC_I1); c1.ops[1] = mop_vreg_use(r1);
                emit(c, c1);
            } else if (inst->operand_count > 0u) {
                PirType rty = c->fn->ret_type;
                if (sparc_is_fp_type(rty)) {
                    MVReg v = mat_op(c, &inst->operands[0], loc);
                    uint8_t fw = sparc_val_width(rty);
                    MInst cp = minst_make(MI_COPY, fw, loc);
                    cp.op_count = 2u; cp.ops[0] = mop_preg_def(SPARC_F(0u)); cp.ops[1] = mop_vreg_use(v);
                    emit(c, cp);
                } else {
                    MVReg v = mat_op(c, &inst->operands[0], loc);
                    MInst cp = minst_make(MI_COPY, 4u, loc);
                    cp.op_count = 2u; cp.ops[0] = mop_preg_def(SPARC_I0); cp.ops[1] = mop_vreg_use(v);
                    emit(c, cp);
                }
            }
            emit(c, rt);
            break;
        }

        case PIR_OP_UNREACHABLE:
        case PIR_OP_TRAP:
            emit(c, minst_make(MI_T2_TRAP, 4u, loc));
            break;

        /* Legalized / HIR / optional opcodes (never reach LIR on SPARC32) */
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ALLOCA:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF: case PIR_OP_VA_COPY: case PIR_OP_VA_END:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "sparc32 backend: unexpected non-LIR opcode %u", (unsigned)inst->op);
            c->ok = false;
            break;
    }
}

/* =========================================================================
 * Public Entry Point: Function Instruction Selection
 * ========================================================================= */

bool pir_sparc32_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                           const PirTargetSpec *target, MFunc *mf, PirDiag *diag) {
    mfunc_init(mf, fn, fn_index, target);
    Sparc32ISelCtx c;
    memset(&c, 0, sizeof(c));
    c.mod            = mod;
    c.fn             = fn;
    c.target         = target;
    c.mf             = mf;
    c.diag           = diag;
    c.ok             = true;
    c.multi_ret_vreg = MVREG_NONE;
    c.sret_ptr_vreg  = MVREG_NONE;

    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;
    c.val_vreg    = (MVReg *)malloc(((size_t)nv + 1u) * sizeof(MVReg));
    c.alloca_slot = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
    c.blk_map     = (uint32_t *)malloc(((size_t)nb + 1u) * sizeof(uint32_t));
    if (!c.val_vreg || !c.alloca_slot || !c.blk_map) abort();

    for (uint32_t v = 0u; v < nv; ++v) {
        c.val_vreg[v]    = MVREG_NONE;
        c.alloca_slot[v] = UINT32_MAX;
    }

    /* 1. RPO block ordering */
    PirCfg cfg;
    pir_cfg_build(&cfg, fn);
    for (uint32_t r = 0u; r < cfg.rpo_len; ++r) {
        uint32_t pb = cfg.rpo[r];
        c.blk_map[pb] = mfunc_new_block(mf, fn->blocks.data[pb].label);
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        if (!cfg.reachable[b]) {
            c.blk_map[b] = mfunc_new_block(mf, fn->blocks.data[b].label);
        }
    }

    /* 2. Allocate vregs & static alloca slots */
    for (uint32_t v = 0u; v < nv; ++v) {
        PirType ty = fn->values.data[v].type;
        if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_VOID) continue;
        if (sparc_is_fp_type(ty)) {
            c.val_vreg[v] = new_fp(&c, sparc_val_width(ty));
        } else {
            c.val_vreg[v] = new_gp(&c);
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] != PIR_INVALID_ID) {
                uint64_t sz = ins->imm_u64 > 0u ? ins->imm_u64 : 1u;
                uint32_t al = ins->align > 0u ? ins->align : 4u;
                c.alloca_slot[ins->results[0]] = mfunc_add_slot(mf, sz, al, false);
            }
        }
    }

    /* 3. Lower incoming arguments in entry block */
    c.cur_mblk = c.blk_map[0];
    bool is_multi_ret = (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    bool is_sret      = (fn->cabi_ret.kind == PIR_CABI_RET_SRET_X8);
    uint32_t first_p  = (is_multi_ret || is_sret) ? 1u : 0u;

    if (is_multi_ret && fn->param_count >= 1u) {
        uint32_t slot = mfunc_add_slot(mf, 8u, 8u, false);
        MVReg bv = c.val_vreg[fn->params[0].val_id];
        MInst fa = minst_make(MI_FRAME_ADDR, 4u, 0u);
        fa.op_count = 3u; fa.ops[0] = mop_vreg_def(bv); fa.ops[1] = mop_slot(slot); fa.ops[2] = mop_imm(0);
        emit(&c, fa);
        c.multi_ret_vreg = bv;
    } else if (is_sret && fn->param_count >= 1u) {
        /* Hidden sret pointer lives at [%fp+64] (inarg_base=68, imm=-4). */
        MVReg sv = c.val_vreg[fn->params[0].val_id];
        MInst ld = minst_make(MI_LOAD_INARG, 4u, 0u);
        ld.op_count = 2u; ld.ops[0] = mop_vreg_def(sv); ld.ops[1] = mop_imm(-4);
        emit(&c, ld);
        c.sret_ptr_vreg = sv;
    }

    uint32_t word_idx = 0u;
    for (uint32_t i = first_p; i < fn->param_count; ++i) {
        const PirParamDecl *pd = &fn->params[i];
        MVReg pv   = c.val_vreg[pd->val_id];
        bool is_fp = sparc_is_fp_type(pd->type);
        uint8_t w  = sparc_val_width(pd->type);

        if (is_fp && w == 8u) {
            MVReg hi = new_gp(&c);
            MVReg lo = new_gp(&c);
            if (word_idx < 6u) {
                MInst cp = minst_make(MI_COPY, 4u, 0u);
                cp.op_count = 2u; cp.ops[0] = mop_vreg_def(hi); cp.ops[1] = mop_preg_use(SPARC_I(word_idx));
                emit(&c, cp);
            } else {
                MInst ld = minst_make(MI_LOAD_INARG, 4u, 0u);
                ld.op_count = 2u; ld.ops[0] = mop_vreg_def(hi); ld.ops[1] = mop_imm((int64_t)(word_idx * 4u));
                emit(&c, ld);
            }
            word_idx++;
            if (word_idx < 6u) {
                MInst cp = minst_make(MI_COPY, 4u, 0u);
                cp.op_count = 2u; cp.ops[0] = mop_vreg_def(lo); cp.ops[1] = mop_preg_use(SPARC_I(word_idx));
                emit(&c, cp);
            } else {
                MInst ld = minst_make(MI_LOAD_INARG, 4u, 0u);
                ld.op_count = 2u; ld.ops[0] = mop_vreg_def(lo); ld.ops[1] = mop_imm((int64_t)(word_idx * 4u));
                emit(&c, ld);
            }
            word_idx++;
            MInst mv = minst_make(MI_T2_VMOV_G2D, 8u, 0u);
            mv.op_count = 3u; mv.ops[0] = mop_vreg_def(pv); mv.ops[1] = mop_vreg_use(hi); mv.ops[2] = mop_vreg_use(lo);
            emit(&c, mv);
        } else if (is_fp && w == 4u) {
            MVReg gw = new_gp(&c);
            if (word_idx < 6u) {
                MInst cp = minst_make(MI_COPY, 4u, 0u);
                cp.op_count = 2u; cp.ops[0] = mop_vreg_def(gw); cp.ops[1] = mop_preg_use(SPARC_I(word_idx));
                emit(&c, cp);
            } else {
                MInst ld = minst_make(MI_LOAD_INARG, 4u, 0u);
                ld.op_count = 2u; ld.ops[0] = mop_vreg_def(gw); ld.ops[1] = mop_imm((int64_t)(word_idx * 4u));
                emit(&c, ld);
            }
            word_idx++;
            MInst mv = minst_make(MI_T2_VMOV_G2S, 4u, 0u);
            mv.op_count = 2u; mv.ops[0] = mop_vreg_def(pv); mv.ops[1] = mop_vreg_use(gw);
            emit(&c, mv);
        } else {
            if (word_idx < 6u) {
                MInst cp = minst_make(MI_COPY, 4u, 0u);
                cp.op_count = 2u; cp.ops[0] = mop_vreg_def(pv); cp.ops[1] = mop_preg_use(SPARC_I(word_idx));
                emit(&c, cp);
            } else {
                MInst ld = minst_make(MI_LOAD_INARG, 4u, 0u);
                ld.op_count = 2u; ld.ops[0] = mop_vreg_def(pv); ld.ops[1] = mop_imm((int64_t)(word_idx * 4u));
                emit(&c, ld);
            }
            word_idx++;
        }
    }

    mf->is_variadic          = fn->is_variadic;
    mf->va_fixed_gp          = word_idx;
    mf->va_fixed_stack_bytes = (uint64_t)word_idx * 4u;

    /* 4. Emit MIR instructions for all reachable blocks in RPO order */
    for (uint32_t r = 0u; r < cfg.rpo_len && c.ok; ++r) {
        uint32_t pb = cfg.rpo[r];
        c.cur_mblk = c.blk_map[pb];
        const PirBlock *blk = &fn->blocks.data[pb];
        for (uint32_t j = 0u; j < blk->insts.len && c.ok; ++j) {
            isel_inst(&c, &fn->insts.data[blk->insts.data[j]]);
        }
    }

    pir_cfg_destroy(&cfg);
    free(c.val_vreg);
    free(c.alloca_slot);
    free(c.blk_map);
    return c.ok;
}
