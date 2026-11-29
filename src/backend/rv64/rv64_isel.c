/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * RISC-V 64-bit (RV64IMAFD / LP64D) Instruction Selection (LIR -> MIR).
 *
 * Reuses RV32 physical registers (x0..x31, f0..f31) and MI_RV32_* opcodes with
 * 64-bit XLEN=8 width semantics (width=4 emits *w 32-bit sign-extending ops,
 * width=8 emits full 64-bit ops, aux_width selects w vs l on fcvt).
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

    /* Hidden multi-reg return buffer vreg (for PIR_CABI_RET_MULTI_REG). */
    MVReg     multi_ret_vreg;
} Rv64ISelCtx;

static bool rv64_is_fp_type(PirType ty) {
    return ty.kind == PIR_TYPE_SCALAR &&
           (ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64);
}

static uint8_t rv64_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_I32: case PIR_SCALAR_F32: return 4u;
            case PIR_SCALAR_I64: case PIR_SCALAR_F64: case PIR_SCALAR_PTR:
            case PIR_SCALAR_VOID: case PIR_SCALAR_I128: case PIR_SCALAR_VALIST:
                return 8u;
        }
    }
    return 8u;
}

static void emit(Rv64ISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(Rv64ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 8u);
}

static MVReg new_fp(Rv64ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes);
}

static uint64_t eval_imm_u64(const PirOperand *op) {
    return op->u.imm_int.is_negative ? (UINT64_C(0) - op->u.imm_int.lo) : op->u.imm_int.lo;
}

static void emit_li(Rv64ISelCtx *c, MVReg dst, uint64_t val, uint32_t loc) {
    MInst li = minst_make(MI_RV32_LI, 8u, loc);
    li.op_count = 2u;
    li.ops[0]   = mop_vreg_def(dst);
    li.ops[1]   = mop_imm((int64_t)val);
    emit(c, li);
}

static void emit_copy(Rv64ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    MInst cp = minst_make(MI_COPY, w, loc);
    cp.op_count = 2u;
    cp.ops[0]   = mop_vreg_def(dst);
    cp.ops[1]   = mop_vreg_use(src);
    emit(c, cp);
}

static void emit_ext(Rv64ISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
    if (from_w >= 8u) {
        emit_copy(c, dst, src, 8u, loc);
        return;
    }
    if (from_w == 4u && is_signed) {
        MInst sw = minst_make(MI_RV32_ADDI, 4u, loc); /* addiw dst, src, 0 */
        sw.op_count = 3u;
        sw.ops[0] = mop_vreg_def(dst); sw.ops[1] = mop_vreg_use(src); sw.ops[2] = mop_imm(0);
        emit(c, sw);
        return;
    }
    if (from_w == 1u && !is_signed) {
        MInst an = minst_make(MI_RV32_ANDI, 8u, loc);
        an.op_count = 3u;
        an.ops[0] = mop_vreg_def(dst); an.ops[1] = mop_vreg_use(src); an.ops[2] = mop_imm(0xFF);
        emit(c, an);
        return;
    }
    uint32_t sh = 64u - (uint32_t)from_w * 8u;
    MVReg t = new_gp(c);
    MInst s1 = minst_make(MI_RV32_SLLI, 8u, loc);
    s1.op_count = 3u; s1.ops[0] = mop_vreg_def(t); s1.ops[1] = mop_vreg_use(src); s1.ops[2] = mop_imm((int64_t)sh);
    emit(c, s1);
    MInst s2 = minst_make(is_signed ? MI_RV32_SRAI : MI_RV32_SRLI, 8u, loc);
    s2.op_count = 3u; s2.ops[0] = mop_vreg_def(dst); s2.ops[1] = mop_vreg_use(t); s2.ops[2] = mop_imm((int64_t)sh);
    emit(c, s2);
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

static void emit_sym_addr(Rv64ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    if (is_tls) {
        MInst ta = minst_make(MI_RV32_TLS_ADDR, 8u, loc);
        ta.op_count = 2u;
        ta.ops[0]   = mop_vreg_def(dst);
        ta.ops[1]   = mop_sym(name, 0, false, true, false);
        emit(c, ta);
        if (offset != 0) {
            MVReg t = new_gp(c);
            emit_copy(c, t, dst, 8u, loc);
            if (offset >= -2048 && offset <= 2047) {
                MInst ad = minst_make(MI_RV32_ADDI, 8u, loc);
                ad.op_count = 3u; ad.ops[0] = mop_vreg_def(dst);
                ad.ops[1] = mop_vreg_use(t); ad.ops[2] = mop_imm(offset);
                emit(c, ad);
            } else {
                MVReg ov = new_gp(c); emit_li(c, ov, (uint64_t)offset, loc);
                MInst ad = minst_make(MI_RV32_ADD, 8u, loc);
                ad.op_count = 3u; ad.ops[0] = mop_vreg_def(dst);
                ad.ops[1] = mop_vreg_use(t); ad.ops[2] = mop_vreg_use(ov);
                emit(c, ad);
            }
        }
        return;
    }
    MInst sa = minst_make(MI_RV32_SYM_ADDR, 8u, loc);
    sa.op_count = 2u;
    sa.ops[0]   = mop_vreg_def(dst);
    sa.ops[1]   = mop_sym(name, is_func ? 0 : offset, is_func, false, false);
    emit(c, sa);
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit_copy(c, t, dst, 8u, loc);
        MVReg ov = new_gp(c); emit_li(c, ov, (uint64_t)offset, loc);
        MInst ad = minst_make(MI_RV32_ADD, 8u, loc);
        ad.op_count = 3u; ad.ops[0] = mop_vreg_def(dst);
        ad.ops[1] = mop_vreg_use(t); ad.ops[2] = mop_vreg_use(ov);
        emit(c, ad);
    }
}

static void emit_load_imm_fp(Rv64ISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    MVReg g = new_gp(c);
    emit_li(c, g, (w == 4u) ? (uint64_t)(int64_t)(int32_t)(uint32_t)bits : bits, loc);
    MInst mv = minst_make(MI_RV32_FMV_W_X, w, loc);
    mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_vreg_use(g);
    emit(c, mv);
}

static MVReg mat_op(Rv64ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            uint64_t v = eval_imm_u64(op);
            uint8_t w = rv64_val_width(op->type);
            if (w == 4u) v = (uint64_t)(int64_t)(int32_t)(uint32_t)v;
            emit_li(c, r, v, loc);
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

static MVReg mat_ext(Rv64ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    MVReg v = mat_op(c, op, loc);
    if (w >= 8u) return v;
    MVReg e = new_gp(c);
    emit_ext(c, e, v, w, is_signed, loc);
    return e;
}

static void emit_trap_if_cmp(Rv64ISelCtx *c, MCond cc, MVReg lhs, MVReg rhs, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    MInst br = minst_make(MI_RV32_BCC, 8u, loc);
    br.op_count = 4u;
    br.ops[0] = mop_vreg_use(lhs);
    br.ops[1] = mop_vreg_use(rhs);
    br.ops[2] = mop_cond(cc);
    br.ops[3] = mop_block(trap_mb);
    emit(c, br);

    MInst jc = minst_make(MI_RV32_J, 8u, loc);
    jc.op_count = 1u; jc.ops[0] = mop_block(cont_mb);
    emit(c, jc);

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_RV32_UNIMP, 8u, loc));

    c->cur_mblk = cont_mb;
}

static void emit_trap_if_nz(Rv64ISelCtx *c, MVReg cond, uint32_t loc) {
    MVReg zr = new_gp(c); emit_li(c, zr, 0u, loc);
    emit_trap_if_cmp(c, MCOND_NE, cond, zr, loc);
}

static void emit_select(Rv64ISelCtx *c, MVReg dst, MVReg cond, MVReg tv, MVReg fv,
                        bool is_fp, uint8_t w, uint32_t loc) {
    uint32_t t_mb = mfunc_new_block(c->mf, NULL);
    uint32_t f_mb = mfunc_new_block(c->mf, NULL);
    uint32_t m_mb = mfunc_new_block(c->mf, NULL);

    MVReg zr = new_gp(c); emit_li(c, zr, 0u, loc);
    MInst br = minst_make(MI_RV32_BCC, 8u, loc);
    br.op_count = 4u; br.ops[0] = mop_vreg_use(cond); br.ops[1] = mop_vreg_use(zr);
    br.ops[2] = mop_cond(MCOND_NE); br.ops[3] = mop_block(t_mb);
    emit(c, br);

    MInst jf = minst_make(MI_RV32_J, 8u, loc);
    jf.op_count = 1u; jf.ops[0] = mop_block(f_mb);
    emit(c, jf);

    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);

    uint8_t cw = is_fp ? w : 8u;
    c->cur_mblk = t_mb;
    emit_copy(c, dst, tv, cw, loc);
    MInst jt = minst_make(MI_RV32_J, 8u, loc);
    jt.op_count = 1u; jt.ops[0] = mop_block(m_mb);
    emit(c, jt);
    mfunc_add_edge(c->mf, t_mb, m_mb);

    c->cur_mblk = f_mb;
    emit_copy(c, dst, fv, cw, loc);
    MInst je = minst_make(MI_RV32_J, 8u, loc);
    je.op_count = 1u; je.ops[0] = mop_block(m_mb);
    emit(c, je);
    mfunc_add_edge(c->mf, f_mb, m_mb);

    c->cur_mblk = m_mb;
}

/* =========================================================================
 * LP64D Argument Placement Planner (Shared by Entry Params & Call Sites)
 * ========================================================================= */

typedef struct {
    int8_t  gp_reg;     /* 0..7 for a0..a7, else -1 */
    int8_t  fp_reg;     /* 0..7 for fa0..fa7, else -1 */
    int64_t soff;       /* Stack offset >= 0 if spilled, else -1 */
    uint8_t byte_size;  /* 4 or 8 */
} Rv64ArgLoc;

static uint64_t rv64_plan_args(uint32_t n, uint32_t fixed_n, bool is_variadic,
                               const bool *is_fp, const uint8_t *widths,
                               const uint32_t *stk_aligns, const bool *force_stack,
                               Rv64ArgLoc *locs, uint32_t *out_gp_used,
                               uint64_t *out_raw_stk) {
    uint32_t gp_used = 0u;
    uint32_t fp_used = 0u;
    uint64_t stk_off = 0u;

    for (uint32_t i = 0u; i < n; ++i) {
        locs[i].gp_reg    = -1;
        locs[i].fp_reg    = -1;
        locs[i].soff      = -1;
        locs[i].byte_size = is_fp[i] ? widths[i] : 8u;

        bool is_va_pos = is_variadic && (i >= fixed_n);
        bool fstk      = (force_stack && force_stack[i]);
        bool need_al16 = (stk_aligns && stk_aligns[i] >= 16u);

        if (is_fp[i] && !is_va_pos && !fstk && fp_used < 8u) {
            locs[i].fp_reg = (int8_t)fp_used++;
            continue;
        }

        /* GP arg (or FP arg in variadic position / after fa0..fa7 exhausted).
         * Per RISC-V ELF psABI LP64D: 2*XLEN (16B) alignment skips an odd GP reg ONLY
         * in variadic argument positions; fixed args use consecutive GP regs (e.g. a1:a2
         * or a7 + 0(sp)) and align to 16B only when spilled fully to the stack. */
        if (!fstk) {
            if (is_va_pos && need_al16 && (gp_used & 1u) != 0u) gp_used++;
            if (gp_used < 8u) {
                locs[i].gp_reg = (int8_t)gp_used++;
                continue;
            }
        }

        uint64_t al = need_al16 ? 16u : 8u;
        stk_off = (stk_off + al - 1u) & ~(al - 1u);
        locs[i].soff = (int64_t)stk_off;
        stk_off += 8u;
    }

    if (out_gp_used) *out_gp_used = gp_used;
    if (out_raw_stk) *out_raw_stk = stk_off;
    return (stk_off + 15u) & ~UINT64_C(15);
}

/* =========================================================================
 * Block-Parameter Parallel Copies & Edge Splitting
 * ========================================================================= */

static void emit_branch_pcopy(Rv64ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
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
            uint64_t v = eval_imm_u64(aop);
            if (rv64_val_width(aop->type) == 4u) v = (uint64_t)(int64_t)(int32_t)(uint32_t)v;
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = v;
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
        MInst pc = minst_make(MI_PCOPY, 8u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }
    free(ents);
}

static uint32_t resolve_edge_target(Rv64ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    uint32_t dst_mb = c->blk_map[bt->target];
    if (bt->arg_count == 0u) return dst_mb;
    uint32_t tramp = mfunc_new_block(c->mf, NULL);
    uint32_t saved = c->cur_mblk;
    c->cur_mblk = tramp;
    emit_branch_pcopy(c, bt, loc);
    MInst j = minst_make(MI_RV32_J, 8u, loc);
    j.op_count = 1u; j.ops[0] = mop_block(dst_mb);
    emit(c, j);
    mfunc_add_edge(c->mf, tramp, dst_mb);
    c->cur_mblk = saved;
    return tramp;
}

static void emit_mem_at_off(Rv64ISelCtx *c, bool is_load, bool is_fp, uint8_t w, bool is_signed,
                            MVReg val, MVReg base, uint64_t off, uint32_t loc) {
    MVReg addr = base;
    int64_t imm = (int64_t)off;
    if (off > 2047u) {
        MVReg off_r = new_gp(c);
        emit_li(c, off_r, off, loc);
        addr = new_gp(c);
        MInst ad = minst_make(MI_RV32_ADD, 8u, loc);
        ad.op_count = 3u; ad.ops[0] = mop_vreg_def(addr);
        ad.ops[1] = mop_vreg_use(base); ad.ops[2] = mop_vreg_use(off_r);
        emit(c, ad);
        imm = 0;
    }
    MOpcode op = is_load ? (is_fp ? MI_RV32_FLD : MI_RV32_LD)
                         : (is_fp ? MI_RV32_FST : MI_RV32_ST);
    MInst m = minst_make(op, w, loc);
    m.is_signed = is_signed;
    m.op_count  = 3u;
    m.ops[0] = is_load ? mop_vreg_def(val) : mop_vreg_use(val);
    m.ops[1] = mop_vreg_use(addr);
    m.ops[2] = mop_imm(imm);
    emit(c, m);
}

static void emit_multi_ret_store(Rv64ISelCtx *c, MVReg val, bool is_fp, uint8_t rw,
                                 MVReg base, uint64_t off, uint64_t agg_size, uint32_t loc) {
    if (is_fp || agg_size == 0u || off + (uint64_t)rw <= agg_size) {
        emit_mem_at_off(c, false, is_fp, rw, false, val, base, off, loc);
        return;
    }
    uint64_t rem = (off < agg_size) ? (agg_size - off) : 0u;
    MVReg cur_v = val;
    uint64_t cur_off = off;
    while (rem > 0u) {
        uint8_t chunk = (rem >= 4u) ? 4u : (rem >= 2u) ? 2u : 1u;
        emit_mem_at_off(c, false, false, chunk, false, cur_v, base, cur_off, loc);
        rem -= chunk;
        cur_off += chunk;
        if (rem > 0u) {
            MVReg nxt = new_gp(c);
            MInst sh = minst_make(MI_RV32_SRLI, 8u, loc);
            sh.op_count = 3u; sh.ops[0] = mop_vreg_def(nxt);
            sh.ops[1] = mop_vreg_use(cur_v); sh.ops[2] = mop_imm((int64_t)(chunk * 8u));
            emit(c, sh);
            cur_v = nxt;
        }
    }
}

static void compute_multi_ret_offsets(const PirCabiRetInfo *cr, uint64_t out_offs[4]) {
    if (cr->has_reg_offsets) {
        for (uint32_t k = 0u; k < cr->reg_count && k < 4u; ++k) out_offs[k] = cr->reg_offsets[k];
        return;
    }
    uint64_t pos = 0u;
    for (uint32_t k = 0u; k < cr->reg_count && k < 4u; ++k) {
        uint64_t sz = (uint64_t)rv64_val_width(cr->regs[k]);
        pos = (pos + sz - 1u) & ~(sz - 1u);
        out_offs[k] = pos;
        pos += sz;
    }
}

/* =========================================================================
 * Calls (Direct, Indirect, LP64D Multi-Reg Returns, Variadic GP Promotion)
 * ========================================================================= */

static void isel_call(Rv64ISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);

    PirCabiRetInfo cabi_ret;
    memset(&cabi_ret, 0, sizeof(cabi_ret));
    bool is_variadic = false;
    const PirParamDecl *callee_params = NULL;
    uint32_t callee_param_count = 0u;

    if (!is_ind && inst->operands[0].u.sym.is_func &&
        inst->operands[0].u.sym.id < c->mod->funcs.len) {
        const PirFunction *cal = &c->mod->funcs.data[inst->operands[0].u.sym.id];
        cabi_ret           = cal->cabi_ret;
        is_variadic        = cal->is_variadic;
        callee_params      = cal->params;
        callee_param_count = cal->param_count;
    } else if (is_ind && inst->sig_id < c->mod->sigs.len) {
        const PirSigDef *sig = &c->mod->sigs.data[inst->sig_id];
        cabi_ret           = sig->cabi_ret;
        is_variadic        = sig->is_variadic;
        callee_params      = sig->params;
        callee_param_count = sig->param_count;
    }

    uint32_t first_arg = 1u;
    MVReg multi_ret_buf = MVREG_NONE;
    if (cabi_ret.kind == PIR_CABI_RET_MULTI_REG && inst->operand_count >= 2u) {
        multi_ret_buf = mat_op(c, &inst->operands[1], loc);
        first_arg = 2u;
    }

    uint32_t fixed_n = (callee_param_count >= (first_arg - 1u))
                       ? (callee_param_count - (first_arg - 1u)) : 0u;
    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;

    MVReg      *arg_v  = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    bool       *arg_fp = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    uint8_t    *arg_w  = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    uint32_t   *arg_al = nargs ? (uint32_t *)calloc(nargs, sizeof(uint32_t)) : NULL;
    bool       *arg_fs = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    Rv64ArgLoc *locs   = nargs ? (Rv64ArgLoc *)calloc(nargs, sizeof(Rv64ArgLoc)) : NULL;
    if (nargs && (!arg_v || !arg_fp || !arg_w || !arg_al || !arg_fs || !locs)) abort();

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        arg_v[i]  = mat_op(c, aop, loc);
        arg_fp[i] = rv64_is_fp_type(aop->type);
        arg_w[i]  = rv64_val_width(aop->type);

        uint32_t pi = (first_arg - 1u) + i;
        uint32_t al = aop->call_stack_align;
        if (al == 0u && callee_params && pi < callee_param_count) al = callee_params[pi].abi_stack_align;
        arg_al[i] = al;

        arg_fs[i] = aop->call_force_stack ||
                    (callee_params && pi < callee_param_count && callee_params[pi].abi_force_stack);

        /* C variadic default promotion: f32 -> f64 in variadic positions. */
        if (is_variadic && i >= fixed_n && arg_fp[i] && arg_w[i] == 4u && !aop->call_no_f32_promote) {
            MVReg dv = new_fp(c, 8u);
            MInst cv = minst_make(MI_RV32_FCVT_D_S, 8u, loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dv); cv.ops[1] = mop_vreg_use(arg_v[i]);
            emit(c, cv);
            arg_v[i] = dv;
            arg_w[i] = 8u;
        }

        /* LP64D: i32 args are always sign-extended to 64 bits; i8/i16 respect signext/zeroext. */
        if (!arg_fp[i] && arg_w[i] < 8u) {
            bool sext = (arg_w[i] == 4u) ||
                        (callee_params && pi < callee_param_count &&
                         (callee_params[pi].attrs & PIR_PATTR_SIGNEXT) != 0u);
            MVReg wv = new_gp(c);
            emit_ext(c, wv, arg_v[i], arg_w[i], sext, loc);
            arg_v[i] = wv;
            arg_w[i] = 8u;
        }
    }

    uint64_t out_bytes = rv64_plan_args(nargs, fixed_n, is_variadic,
                                        arg_fp, arg_w, arg_al, arg_fs, locs, NULL, NULL);
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    if (out_bytes > 0u) {
        MInst adj = minst_make(MI_CALL_ADJ_DOWN, 8u, loc);
        adj.op_count = 1u; adj.ops[0] = mop_imm((int64_t)out_bytes);
        emit(c, adj);
    }

    for (uint32_t i = 0u; i < nargs; ++i) {
        if (locs[i].soff < 0) continue;
        MInst st = minst_make(MI_STORE_OUTARG, locs[i].byte_size, loc);
        st.op_count = 2u;
        st.ops[0]   = mop_vreg_use(arg_v[i]);
        st.ops[1]   = mop_imm(locs[i].soff);
        emit(c, st);
    }

    MVReg ind_v = MVREG_NONE;
    if (is_ind) ind_v = mat_op(c, &inst->operands[0], loc);

    MPCopyEntry *ents = nargs ? (MPCopyEntry *)calloc(nargs, sizeof(MPCopyEntry)) : NULL;
    if (nargs && !ents) abort();
    uint32_t nents = 0u;

    for (uint32_t i = 0u; i < nargs; ++i) {
        if (locs[i].fp_reg >= 0) {
            MVReg fd = new_fp(c, arg_w[i]);
            c->mf->vregs.data[fd].fixed_preg = RV32_FP(10u + (uint32_t)locs[i].fp_reg);
            ents[nents].dst = fd; ents[nents].src = arg_v[i];
            ents[nents].rclass = MREG_CLASS_FP; ents[nents].byte_size = arg_w[i];
            nents++;
        } else if (locs[i].gp_reg >= 0) {
            MVReg src_g = arg_v[i];
            if (arg_fp[i]) {
                src_g = new_gp(c);
                MInst mv = minst_make(MI_RV32_FMV_X_W, arg_w[i], loc);
                mv.op_count = 2u; mv.ops[0] = mop_vreg_def(src_g); mv.ops[1] = mop_vreg_use(arg_v[i]);
                emit(c, mv);
            }
            MVReg fd = new_gp(c);
            c->mf->vregs.data[fd].fixed_preg = RV32_GP(10u + (uint32_t)locs[i].gp_reg);
            ents[nents].dst = fd; ents[nents].src = src_g;
            ents[nents].rclass = MREG_CLASS_GP; ents[nents].byte_size = 8u;
            nents++;
        }
    }

    if (nents > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, nents);
        MInst pc = minst_make(MI_PCOPY, 8u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }
    free(ents);

    if (is_ind) {
        MInst ci = minst_make(MI_RV32_CALL_IND, 8u, loc);
        ci.is_call = true; ci.op_count = 1u; ci.ops[0] = mop_vreg_use(ind_v);
        emit(c, ci);
    } else {
        MInst cl = minst_make(MI_RV32_CALL, 8u, loc);
        cl.is_call = true; cl.op_count = 1u;
        cl.ops[0]  = mop_sym(inst->operands[0].u.sym.name, 0, true, false, false);
        emit(c, cl);
    }

    if (cabi_ret.kind == PIR_CABI_RET_MULTI_REG && multi_ret_buf != MVREG_NONE) {
        uint64_t offs[4] = {0u, 0u, 0u, 0u};
        compute_multi_ret_offsets(&cabi_ret, offs);
        uint32_t g_idx = 0u, f_idx = 0u;
        MVReg rvs[4];
        bool  rfp[4];
        uint8_t rw[4];
        for (uint32_t k = 0u; k < cabi_ret.reg_count && k < 4u; ++k) {
            rfp[k] = rv64_is_fp_type(cabi_ret.regs[k]);
            rw[k]  = rv64_val_width(cabi_ret.regs[k]);
            if (rfp[k]) {
                rvs[k] = new_fp(c, rw[k]);
                MInst cp = minst_make(MI_COPY, rw[k], loc);
                cp.op_count = 2u; cp.ops[0] = mop_vreg_def(rvs[k]);
                cp.ops[1] = mop_preg_use(RV32_FP(10u + f_idx++));
                emit(c, cp);
            } else {
                rvs[k] = new_gp(c);
                MInst cp = minst_make(MI_COPY, 8u, loc);
                cp.op_count = 2u; cp.ops[0] = mop_vreg_def(rvs[k]);
                cp.ops[1] = mop_preg_use(RV32_GP(10u + g_idx++));
                emit(c, cp);
            }
        }
        for (uint32_t k = 0u; k < cabi_ret.reg_count && k < 4u; ++k) {
            emit_multi_ret_store(c, rvs[k], rfp[k], rw[k], multi_ret_buf, offs[k], cabi_ret.agg_size, loc);
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (rv64_is_fp_type(inst->ty)) {
            MInst cp = minst_make(MI_COPY, rv64_val_width(inst->ty), loc);
            cp.op_count = 2u; cp.ops[0] = mop_vreg_def(dst); cp.ops[1] = mop_preg_use(RV32_FA0);
            emit(c, cp);
        } else {
            MInst cp = minst_make(MI_COPY, 8u, loc);
            cp.op_count = 2u; cp.ops[0] = mop_vreg_def(dst); cp.ops[1] = mop_preg_use(RV32_A0);
            emit(c, cp);
        }
    }

    if (out_bytes > 0u) {
        MInst adj = minst_make(MI_CALL_ADJ_UP, 8u, loc);
        adj.op_count = 1u; adj.ops[0] = mop_imm((int64_t)out_bytes);
        emit(c, adj);
    }

    free(arg_v); free(arg_fp); free(arg_w); free(arg_al); free(arg_fs); free(locs);
}

/* =========================================================================
 * Integer Division & Remainder (RV64M div/divu/rem/remu & divw/divuw/remw/remuw)
 * ========================================================================= */

static void isel_div_rem(Rv64ISelCtx *c, const PirInst *inst, uint32_t loc) {
    uint8_t w = rv64_val_width(inst->ty);
    bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
    bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
    MVReg dst = c->val_vreg[inst->results[0]];

    MVReg a = mat_ext(c, &inst->operands[0], w, is_s, loc);
    MVReg b = mat_ext(c, &inst->operands[1], w, is_s, loc);

    MVReg zr = new_gp(c); emit_li(c, zr, 0u, loc);
    emit_trap_if_cmp(c, MCOND_EQ, b, zr, loc);

    if (is_s && !(inst->flags & PIR_FLAG_WRAP)) {
        uint64_t min_v = (w == 1u) ? UINT64_C(0xFFFFFFFFFFFFFF80)
                       : (w == 2u) ? UINT64_C(0xFFFFFFFFFFFF8000)
                       : (w == 4u) ? UINT64_C(0xFFFFFFFF80000000)
                                   : UINT64_C(0x8000000000000000);
        MVReg min_r = new_gp(c); emit_li(c, min_r, min_v, loc);
        MVReg m1_r  = new_gp(c); emit_li(c, m1_r, UINT64_C(0xFFFFFFFFFFFFFFFF), loc);

        MVReg d1 = new_gp(c), d2 = new_gp(c), e1 = new_gp(c), e2 = new_gp(c), both = new_gp(c);
        MInst x1 = minst_make(MI_RV32_XOR, 8u, loc);
        x1.op_count = 3u; x1.ops[0] = mop_vreg_def(d1); x1.ops[1] = mop_vreg_use(a); x1.ops[2] = mop_vreg_use(min_r);
        emit(c, x1);
        MInst s1 = minst_make(MI_RV32_SEQZ, 8u, loc);
        s1.op_count = 2u; s1.ops[0] = mop_vreg_def(e1); s1.ops[1] = mop_vreg_use(d1);
        emit(c, s1);

        MInst x2 = minst_make(MI_RV32_XOR, 8u, loc);
        x2.op_count = 3u; x2.ops[0] = mop_vreg_def(d2); x2.ops[1] = mop_vreg_use(b); x2.ops[2] = mop_vreg_use(m1_r);
        emit(c, x2);
        MInst s2 = minst_make(MI_RV32_SEQZ, 8u, loc);
        s2.op_count = 2u; s2.ops[0] = mop_vreg_def(e2); s2.ops[1] = mop_vreg_use(d2);
        emit(c, s2);

        MInst an = minst_make(MI_RV32_AND, 8u, loc);
        an.op_count = 3u; an.ops[0] = mop_vreg_def(both); an.ops[1] = mop_vreg_use(e1); an.ops[2] = mop_vreg_use(e2);
        emit(c, an);
        emit_trap_if_nz(c, both, loc);
    }

    /* RISC-V div/divw/rem/remw natively produce MIN_INT / 0 for MIN_INT / -1 (matches [wrap])! */
    MOpcode mop = is_rem ? (is_s ? MI_RV32_REM : MI_RV32_REMU)
                         : (is_s ? MI_RV32_DIV : MI_RV32_DIVU);
    uint8_t opw = (w <= 4u) ? 4u : 8u;
    MInst dv = minst_make(mop, opw, loc);
    dv.op_count = 3u;
    dv.ops[0] = mop_vreg_def(dst); dv.ops[1] = mop_vreg_use(a); dv.ops[2] = mop_vreg_use(b);
    emit(c, dv);
}

/* =========================================================================
 * Main Instruction Selection Dispatcher
 * ========================================================================= */

static void isel_inst(Rv64ISelCtx *c, PirInstId iid, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name,
                              inst->operands[0].u.sym.offset, loc);
            } else if (rv64_is_fp_type(inst->ty)) {
                emit_load_imm_fp(c, dst, inst->operands[0].u.imm_float.bits,
                                 rv64_val_width(inst->ty), loc);
            } else {
                uint64_t v = eval_imm_u64(&inst->operands[0]);
                if (rv64_val_width(inst->ty) == 4u) v = (uint64_t)(int64_t)(int32_t)(uint32_t)v;
                emit_li(c, dst, v, loc);
            }
            return;
        }

        case PIR_OP_ADDR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            return;
        }

        case PIR_OP_ALLOCA_PTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MInst fa = minst_make(MI_FRAME_ADDR, 8u, loc);
            fa.op_count = 3u;
            fa.ops[0] = mop_vreg_def(dst);
            fa.ops[1] = mop_slot(c->alloca_slot[iid]);
            fa.ops[2] = mop_imm(0);
            emit(c, fa);
            return;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t szw = rv64_val_width(inst->operands[0].type);
            MVReg sz  = (szw < 8u) ? mat_ext(c, &inst->operands[0], szw, false, loc)
                                   : mat_op(c, &inst->operands[0], loc);
            uint32_t al = (inst->align > 16u) ? inst->align : 16u;
            if ((al & (al - 1u)) != 0u) al = 16u;

            MVReg t1 = new_gp(c);
            if (al - 1u <= 2047u) {
                MInst a1 = minst_make(MI_RV32_ADDI, 8u, loc);
                a1.op_count = 3u; a1.ops[0] = mop_vreg_def(t1);
                a1.ops[1] = mop_vreg_use(sz); a1.ops[2] = mop_imm((int64_t)(al - 1u));
                emit(c, a1);
            } else {
                MVReg al_m1 = new_gp(c);
                emit_li(c, al_m1, (uint64_t)(al - 1u), loc);
                MInst a1 = minst_make(MI_RV32_ADD, 8u, loc);
                a1.op_count = 3u; a1.ops[0] = mop_vreg_def(t1);
                a1.ops[1] = mop_vreg_use(sz); a1.ops[2] = mop_vreg_use(al_m1);
                emit(c, a1);
            }

            MVReg mask_r = new_gp(c); emit_li(c, mask_r, UINT64_C(0) - (uint64_t)al, loc);
            MVReg asz = new_gp(c);
            MInst an = minst_make(MI_RV32_AND, 8u, loc);
            an.op_count = 3u; an.ops[0] = mop_vreg_def(asz);
            an.ops[1] = mop_vreg_use(t1); an.ops[2] = mop_vreg_use(mask_r);
            emit(c, an);

            MVReg sp0 = new_gp(c);
            MInst m0 = minst_make(MI_RV32_MOV_SP, 8u, loc);
            m0.op_count = 2u; m0.ops[0] = mop_vreg_def(sp0); m0.ops[1] = mop_preg_use(RV32_SP);
            emit(c, m0);

            MVReg sp1 = new_gp(c);
            MInst sb = minst_make(MI_RV32_SUB, 8u, loc);
            sb.op_count = 3u; sb.ops[0] = mop_vreg_def(sp1);
            sb.ops[1] = mop_vreg_use(sp0); sb.ops[2] = mop_vreg_use(asz);
            emit(c, sb);

            if (al > 16u) {
                MVReg sp2 = new_gp(c);
                MInst aln = minst_make(MI_RV32_AND, 8u, loc);
                aln.op_count = 3u; aln.ops[0] = mop_vreg_def(sp2);
                aln.ops[1] = mop_vreg_use(sp1); aln.ops[2] = mop_vreg_use(mask_r);
                emit(c, aln);
                sp1 = sp2;
            }

            MInst wsp = minst_make(MI_RV32_MOV_SP, 8u, loc);
            wsp.op_count = 2u; wsp.ops[0] = mop_preg_def(RV32_SP); wsp.ops[1] = mop_vreg_use(sp1);
            emit(c, wsp);
            emit_copy(c, dst, sp1, 8u, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MInst m = minst_make(MI_RV32_MOV_SP, 8u, loc);
            m.op_count = 2u; m.ops[0] = mop_vreg_def(dst); m.ops[1] = mop_preg_use(RV32_SP);
            emit(c, m);
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg s = mat_op(c, &inst->operands[0], loc);
            MInst m = minst_make(MI_RV32_MOV_SP, 8u, loc);
            m.op_count = 2u; m.ops[0] = mop_preg_def(RV32_SP); m.ops[1] = mop_vreg_use(s);
            emit(c, m);
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            MInst vs = minst_make(MI_VA_START, 8u, loc);
            vs.op_count = 1u; vs.ops[0] = mop_vreg_use(ap);
            emit(c, vs);
            return;
        }

        case PIR_OP_VA_END:
            return;

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            uint8_t idx_w = rv64_val_width(inst->ty);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t raw = eval_imm_u64(&inst->operands[1]);
                int64_t imm = (idx_w == 4u) ? (int64_t)(int32_t)(uint32_t)raw : (int64_t)raw;
                if (imm == 0) { emit_copy(c, dst, base, 8u, loc); return; }
                if (imm >= -2048 && imm <= 2047) {
                    MInst ad = minst_make(MI_RV32_ADDI, 8u, loc);
                    ad.op_count = 3u; ad.ops[0] = mop_vreg_def(dst);
                    ad.ops[1] = mop_vreg_use(base); ad.ops[2] = mop_imm(imm);
                    emit(c, ad);
                    return;
                }
            }
            MVReg off = (idx_w < 8u) ? mat_ext(c, &inst->operands[1], idx_w, true, loc)
                                     : mat_op(c, &inst->operands[1], loc);
            MInst ad = minst_make(MI_RV32_ADD, 8u, loc);
            ad.op_count = 3u; ad.ops[0] = mop_vreg_def(dst);
            ad.ops[1] = mop_vreg_use(base); ad.ops[2] = mop_vreg_use(off);
            emit(c, ad);
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = rv64_val_width(inst->ty);
            if (rv64_is_fp_type(inst->ty)) {
                MInst ld = minst_make(MI_RV32_FLD, w, loc);
                ld.op_count = 3u; ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
                emit(c, ld);
            } else {
                MInst ld = minst_make(MI_RV32_LD, w, loc);
                ld.is_signed = (w == 4u); /* lw sign-extends 32b in LP64D; lbu/lhu zero-extend */
                ld.op_count  = 3u; ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
                emit(c, ld);
            }
            return;
        }

        case PIR_OP_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = rv64_val_width(inst->ty);
            MInst st = minst_make(rv64_is_fp_type(inst->ty) ? MI_RV32_FST : MI_RV32_ST, w, loc);
            st.op_count = 3u; st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_vreg_use(ptr); st.ops[2] = mop_imm(0);
            emit(c, st);
            return;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv64_val_width(inst->ty);
            uint8_t opw = (w == 4u) ? 4u : 8u;
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;
            bool is_add = (inst->op == PIR_OP_ADD);

            if (!trap_s && !trap_u) {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                if (is_add && inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    int64_t imm = (int64_t)eval_imm_u64(&inst->operands[1]);
                    if (w == 4u) imm = (int64_t)(int32_t)imm;
                    if (imm >= -2048 && imm <= 2047) {
                        MInst m = minst_make(MI_RV32_ADDI, opw, loc);
                        m.op_count = 3u; m.ops[0] = mop_vreg_def(dst);
                        m.ops[1] = mop_vreg_use(lhs); m.ops[2] = mop_imm(imm);
                        emit(c, m);
                        return;
                    }
                }
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst m = minst_make(is_add ? MI_RV32_ADD : MI_RV32_SUB, opw, loc);
                m.op_count = 3u; m.ops[0] = mop_vreg_def(dst);
                m.ops[1] = mop_vreg_use(lhs); m.ops[2] = mop_vreg_use(rhs);
                emit(c, m);
                return;
            }

            MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
            MVReg raw = new_gp(c);
            MInst m = minst_make(is_add ? MI_RV32_ADD : MI_RV32_SUB, 8u, loc);
            m.op_count = 3u; m.ops[0] = mop_vreg_def(raw); m.ops[1] = mop_vreg_use(lhs); m.ops[2] = mop_vreg_use(rhs);
            emit(c, m);

            if (w < 8u) {
                MVReg ext_r = new_gp(c);
                emit_ext(c, ext_r, raw, w, trap_s, loc);
                emit_trap_if_cmp(c, MCOND_NE, raw, ext_r, loc);
            } else if (trap_u) {
                emit_trap_if_cmp(c, MCOND_CC, is_add ? raw : lhs, is_add ? lhs : rhs, loc);
            } else {
                MVReg x1 = new_gp(c), x2 = new_gp(c), ov = new_gp(c), zr = new_gp(c);
                MInst i1 = minst_make(MI_RV32_XOR, 8u, loc);
                i1.op_count = 3u; i1.ops[0] = mop_vreg_def(x1);
                i1.ops[1] = mop_vreg_use(is_add ? raw : lhs); i1.ops[2] = mop_vreg_use(is_add ? lhs : rhs);
                emit(c, i1);
                MInst i2 = minst_make(MI_RV32_XOR, 8u, loc);
                i2.op_count = 3u; i2.ops[0] = mop_vreg_def(x2);
                i2.ops[1] = mop_vreg_use(raw); i2.ops[2] = mop_vreg_use(is_add ? rhs : lhs);
                emit(c, i2);
                MInst i3 = minst_make(MI_RV32_AND, 8u, loc);
                i3.op_count = 3u; i3.ops[0] = mop_vreg_def(ov); i3.ops[1] = mop_vreg_use(x1); i3.ops[2] = mop_vreg_use(x2);
                emit(c, i3);
                emit_li(c, zr, 0u, loc);
                emit_trap_if_cmp(c, MCOND_LT, ov, zr, loc);
            }
            if (w == 4u) emit_ext(c, dst, raw, 4u, true, loc);
            else         emit_copy(c, dst, raw, 8u, loc);
            return;
        }

        case PIR_OP_MUL: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv64_val_width(inst->ty);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst ml = minst_make(MI_RV32_MUL, (w == 4u) ? 4u : 8u, loc);
                ml.op_count = 3u; ml.ops[0] = mop_vreg_def(dst);
                ml.ops[1] = mop_vreg_use(lhs); ml.ops[2] = mop_vreg_use(rhs);
                emit(c, ml);
                return;
            }

            MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
            if (w < 8u) {
                MVReg raw = new_gp(c);
                MInst ml = minst_make(MI_RV32_MUL, 8u, loc);
                ml.op_count = 3u; ml.ops[0] = mop_vreg_def(raw);
                ml.ops[1] = mop_vreg_use(lhs); ml.ops[2] = mop_vreg_use(rhs);
                emit(c, ml);
                MVReg ext_r = new_gp(c);
                emit_ext(c, ext_r, raw, w, trap_s, loc);
                emit_trap_if_cmp(c, MCOND_NE, raw, ext_r, loc);
                if (w == 4u) emit_ext(c, dst, raw, 4u, true, loc);
                else         emit_copy(c, dst, raw, 8u, loc);
            } else {
                MVReg lo = new_gp(c), hi = new_gp(c);
                MInst m1 = minst_make(MI_RV32_MUL, 8u, loc);
                m1.op_count = 3u; m1.ops[0] = mop_vreg_def(lo); m1.ops[1] = mop_vreg_use(lhs); m1.ops[2] = mop_vreg_use(rhs);
                emit(c, m1);
                MInst m2 = minst_make(trap_s ? MI_RV32_MULH : MI_RV32_MULHU, 8u, loc);
                m2.op_count = 3u; m2.ops[0] = mop_vreg_def(hi); m2.ops[1] = mop_vreg_use(lhs); m2.ops[2] = mop_vreg_use(rhs);
                emit(c, m2);
                if (trap_u) {
                    MVReg zr = new_gp(c); emit_li(c, zr, 0u, loc);
                    emit_trap_if_cmp(c, MCOND_NE, hi, zr, loc);
                } else {
                    MVReg sgn = new_gp(c);
                    MInst sh = minst_make(MI_RV32_SRAI, 8u, loc);
                    sh.op_count = 3u; sh.ops[0] = mop_vreg_def(sgn); sh.ops[1] = mop_vreg_use(lo); sh.ops[2] = mop_imm(63);
                    emit(c, sh);
                    emit_trap_if_cmp(c, MCOND_NE, hi, sgn, loc);
                }
                emit_copy(c, dst, lo, 8u, loc);
            }
            return;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            uint8_t w = rv64_val_width(inst->ty);
            MVReg dlo = c->val_vreg[inst->results[0]];
            MVReg dhi = c->val_vreg[inst->results[1]];
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);
            if (w < 8u) {
                MVReg prod = new_gp(c);
                MInst ml = minst_make(MI_RV32_MUL, 8u, loc);
                ml.op_count = 3u; ml.ops[0] = mop_vreg_def(prod); ml.ops[1] = mop_vreg_use(lhs); ml.ops[2] = mop_vreg_use(rhs);
                emit(c, ml);
                if (w == 4u) emit_ext(c, dlo, prod, 4u, true, loc);
                else         emit_copy(c, dlo, prod, 8u, loc);
                MInst sh = minst_make(is_s ? MI_RV32_SRAI : MI_RV32_SRLI, 8u, loc);
                sh.op_count = 3u; sh.ops[0] = mop_vreg_def(dhi); sh.ops[1] = mop_vreg_use(prod);
                sh.ops[2] = mop_imm((int64_t)(w * 8u));
                emit(c, sh);
                if (w == 4u) {
                    MVReg t = new_gp(c);
                    emit_copy(c, t, dhi, 8u, loc);
                    emit_ext(c, dhi, t, 4u, true, loc);
                }
            } else {
                MVReg lo = new_gp(c), hi = new_gp(c);
                MInst m1 = minst_make(MI_RV32_MUL, 8u, loc);
                m1.op_count = 3u; m1.ops[0] = mop_vreg_def(lo); m1.ops[1] = mop_vreg_use(lhs); m1.ops[2] = mop_vreg_use(rhs);
                emit(c, m1);
                MInst m2 = minst_make(is_s ? MI_RV32_MULH : MI_RV32_MULHU, 8u, loc);
                m2.op_count = 3u; m2.ops[0] = mop_vreg_def(hi); m2.ops[1] = mop_vreg_use(lhs); m2.ops[2] = mop_vreg_use(rhs);
                emit(c, m2);
                emit_copy(c, dlo, lo, 8u, loc);
                emit_copy(c, dhi, hi, 8u, loc);
            }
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
            uint8_t w = rv64_val_width(inst->ty);
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg out_r = (w == 4u) ? new_gp(c) : dst;
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)eval_imm_u64(&inst->operands[1]);
                if (w == 4u) imm = (int64_t)(int32_t)imm;
                if (imm >= -2048 && imm <= 2047) {
                    MOpcode mop = (inst->op == PIR_OP_AND) ? MI_RV32_ANDI
                                : (inst->op == PIR_OP_OR)  ? MI_RV32_ORI : MI_RV32_XORI;
                    MInst m = minst_make(mop, 8u, loc);
                    m.op_count = 3u; m.ops[0] = mop_vreg_def(out_r);
                    m.ops[1] = mop_vreg_use(lhs); m.ops[2] = mop_imm(imm);
                    emit(c, m);
                    if (w == 4u) emit_ext(c, dst, out_r, 4u, true, loc);
                    return;
                }
            }
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MOpcode mop = (inst->op == PIR_OP_AND) ? MI_RV32_AND
                        : (inst->op == PIR_OP_OR)  ? MI_RV32_OR : MI_RV32_XOR;
            MInst m = minst_make(mop, 8u, loc);
            m.op_count = 3u; m.ops[0] = mop_vreg_def(out_r);
            m.ops[1] = mop_vreg_use(lhs); m.ops[2] = mop_vreg_use(rhs);
            emit(c, m);
            if (w == 4u) emit_ext(c, dst, out_r, 4u, true, loc);
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv64_val_width(inst->ty);
            uint32_t bits = (uint32_t)w * 8u;
            bool is_sar = (inst->op == PIR_OP_SAR);
            bool is_shr = (inst->op == PIR_OP_SHR || is_sar);
            MVReg lhs = (is_shr && w < 4u) ? mat_ext(c, &inst->operands[0], w, is_sar, loc)
                                           : mat_op(c, &inst->operands[0], loc);
            uint8_t opw = (w == 4u) ? 4u : 8u;

            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t sh = eval_imm_u64(&inst->operands[1]);
                if (inst->flags & PIR_FLAG_TRAP) {
                    if (sh >= bits) { emit(c, minst_make(MI_RV32_UNIMP, 8u, loc)); return; }
                } else {
                    sh &= (uint64_t)(bits - 1u);
                }
                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLLI
                            : is_sar ? MI_RV32_SRAI : MI_RV32_SRLI;
                MInst m = minst_make(mop, opw, loc);
                m.op_count = 3u; m.ops[0] = mop_vreg_def(dst);
                m.ops[1] = mop_vreg_use(lhs); m.ops[2] = mop_imm((int64_t)sh);
                emit(c, m);
            } else {
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                if (inst->flags & PIR_FLAG_TRAP) {
                    MVReg lim = new_gp(c); emit_li(c, lim, bits, loc);
                    emit_trap_if_cmp(c, MCOND_CS, rhs, lim, loc);
                }
                MVReg shv = new_gp(c);
                MInst mk = minst_make(MI_RV32_ANDI, 8u, loc);
                mk.op_count = 3u; mk.ops[0] = mop_vreg_def(shv);
                mk.ops[1] = mop_vreg_use(rhs); mk.ops[2] = mop_imm((int64_t)(bits - 1u));
                emit(c, mk);

                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLL
                            : is_sar ? MI_RV32_SRA : MI_RV32_SRL;
                MInst m = minst_make(mop, opw, loc);
                m.op_count = 3u; m.ops[0] = mop_vreg_def(dst);
                m.ops[1] = mop_vreg_use(lhs); m.ops[2] = mop_vreg_use(shv);
                emit(c, m);
            }
            return;
        }

        case PIR_OP_TRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (rv64_val_width(inst->ty) == 4u) emit_ext(c, dst, src, 4u, true, loc);
            else                                emit_copy(c, dst, src, 8u, loc);
            return;
        }

        case PIR_OP_PTRTOINT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (rv64_val_width(inst->ty) == 4u) emit_ext(c, dst, src, 4u, true, loc);
            else                                emit_copy(c, dst, src, 8u, loc);
            return;
        }

        case PIR_OP_INTTOPTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = rv64_val_width(inst->operands[0].type);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (sw < 8u) emit_ext(c, dst, src, sw, false, loc);
            else         emit_copy(c, dst, src, 8u, loc);
            return;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = rv64_val_width(inst->operands[0].type);
            uint8_t dw = rv64_val_width(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MVReg tmp = (dw == 4u) ? new_gp(c) : dst;
            emit_ext(c, tmp, src, sw, inst->op == PIR_OP_SEXT, loc);
            if (dw == 4u) emit_ext(c, dst, tmp, 4u, true, loc);
            return;
        }

        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            bool dst_fp = rv64_is_fp_type(inst->ty);
            bool src_fp = rv64_is_fp_type(inst->operands[0].type);
            uint8_t w   = rv64_val_width(inst->ty);
            if (!dst_fp && !src_fp) {
                emit_copy(c, dst, src, 8u, loc);
            } else if (dst_fp && src_fp) {
                emit_copy(c, dst, src, w, loc);
            } else if (dst_fp && !src_fp) {
                MInst mv = minst_make(MI_RV32_FMV_W_X, w, loc);
                mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_vreg_use(src);
                emit(c, mv);
            } else {
                MInst mv = minst_make(MI_RV32_FMV_X_W, w, loc);
                mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_vreg_use(src);
                emit(c, mv);
            }
            return;
        }

        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv64_val_width(inst->ty);
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MOpcode mop = (inst->op == PIR_OP_FADD) ? MI_RV32_FADD
                        : (inst->op == PIR_OP_FSUB) ? MI_RV32_FSUB
                        : (inst->op == PIR_OP_FMUL) ? MI_RV32_FMUL : MI_RV32_FDIV;
            MInst f = minst_make(mop, w, loc);
            f.op_count = 3u; f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(lhs); f.ops[2] = mop_vreg_use(rhs);
            emit(c, f);
            return;
        }

        case PIR_OP_FNEG: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst f = minst_make(MI_RV32_FNEG, rv64_val_width(inst->ty), loc);
            f.op_count = 2u; f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(src);
            emit(c, f);
            return;
        }

        case PIR_OP_FPEXT:
        case PIR_OP_FPTRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MOpcode mop = (inst->op == PIR_OP_FPEXT) ? MI_RV32_FCVT_D_S : MI_RV32_FCVT_S_D;
            MInst f = minst_make(mop, rv64_val_width(inst->ty), loc);
            f.op_count = 2u; f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(src);
            emit(c, f);
            return;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            bool is_s = (inst->op == PIR_OP_SITOFP);
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = rv64_val_width(inst->operands[0].type);
            uint8_t fw = rv64_val_width(inst->ty);
            MVReg src = mat_ext(c, &inst->operands[0], sw, is_s, loc);
            MInst f = minst_make(is_s ? MI_RV32_FCVT_F_W : MI_RV32_FCVT_F_WU, fw, loc);
            f.aux_width = (sw == 8u) ? 8u : 4u;
            f.op_count  = 2u; f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(src);
            emit(c, f);
            return;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            bool is_s   = (inst->op == PIR_OP_FPTOSI);
            bool is_trp = (inst->flags & PIR_FLAG_TRAP) != 0u;
            bool is_uns = (inst->flags & PIR_FLAG_UNSAFE) != 0u;
            uint8_t dw  = rv64_val_width(inst->ty);
            uint8_t fw  = rv64_val_width(inst->operands[0].type);
            MVReg dst   = c->val_vreg[inst->results[0]];
            MVReg src   = mat_op(c, &inst->operands[0], loc);

            if (is_trp) {
                /* Promote f32 -> f64 so exclusive integer bounds for i8/i16/i32/u32 are exact. */
                MVReg fd = src;
                if (fw == 4u) {
                    fd = new_fp(c, 8u);
                    MInst ext = minst_make(MI_RV32_FCVT_D_S, 8u, loc);
                    ext.op_count = 2u; ext.ops[0] = mop_vreg_def(fd); ext.ops[1] = mop_vreg_use(src);
                    emit(c, ext);
                }
                MVReg ord = new_gp(c);
                MInst fq = minst_make(MI_RV32_FEQ, 8u, loc);
                fq.op_count = 3u; fq.ops[0] = mop_vreg_def(ord); fq.ops[1] = mop_vreg_use(fd); fq.ops[2] = mop_vreg_use(fd);
                emit(c, fq);
                MVReg zr = new_gp(c); emit_li(c, zr, 0u, loc);
                emit_trap_if_cmp(c, MCOND_EQ, ord, zr, loc);

                /* Truncation toward zero: valid iff lo_bound <(=) fd < hi_excl.
                 * For signed i64, -2^63 - 1 rounds to -2^63 in f64, so check fd < -2^63 (FLT);
                 * for all narrower signed types and all unsigned types, lo_excl is exact in f64 (FLE). */
                uint64_t lo_b = 0u, hi_b = 0u;
                bool lo_use_lt = false;
                if (is_s) {
                    if (dw == 1u)      { lo_b = 0xC060200000000000ULL; /* -129.0 */        hi_b = 0x4060000000000000ULL; /* 128.0 */ }
                    else if (dw == 2u) { lo_b = 0xC0E0002000000000ULL; /* -32769.0 */      hi_b = 0x40E0000000000000ULL; /* 32768.0 */ }
                    else if (dw == 4u) { lo_b = 0xC1E0000000200000ULL; /* -2147483649.0 */ hi_b = 0x41E0000000000000ULL; /* 2147483648.0 */ }
                    else               { lo_b = 0xC3E0000000000000ULL; /* -2^63 */         hi_b = 0x43E0000000000000ULL; /* 2^63 */ lo_use_lt = true; }
                } else {
                    lo_b = 0xBFF0000000000000ULL; /* -1.0 */
                    if (dw == 1u)      hi_b = 0x4070000000000000ULL; /* 256.0 */
                    else if (dw == 2u) hi_b = 0x40F0000000000000ULL; /* 65536.0 */
                    else if (dw == 4u) hi_b = 0x41F0000000000000ULL; /* 2^32 */
                    else               hi_b = 0x43F0000000000000ULL; /* 2^64 */
                }
                MVReg v_lo = new_fp(c, 8u), v_hi = new_fp(c, 8u);
                emit_load_imm_fp(c, v_lo, lo_b, 8u, loc);
                emit_load_imm_fp(c, v_hi, hi_b, 8u, loc);

                MVReg bad_lo = new_gp(c), bad_hi = new_gp(c);
                MInst cl = minst_make(lo_use_lt ? MI_RV32_FLT : MI_RV32_FLE, 8u, loc);
                cl.op_count = 3u; cl.ops[0] = mop_vreg_def(bad_lo); cl.ops[1] = mop_vreg_use(fd); cl.ops[2] = mop_vreg_use(v_lo);
                emit(c, cl);
                emit_trap_if_nz(c, bad_lo, loc);

                MInst ch = minst_make(MI_RV32_FLE, 8u, loc);
                ch.op_count = 3u; ch.ops[0] = mop_vreg_def(bad_hi); ch.ops[1] = mop_vreg_use(v_hi); ch.ops[2] = mop_vreg_use(fd);
                emit(c, ch);
                emit_trap_if_nz(c, bad_hi, loc);

                MInst cv = minst_make(is_s ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, fw, loc);
                cv.aux_width = (dw == 8u) ? 8u : 4u;
                cv.op_count  = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
                emit(c, cv);
                return;
            }

            if (is_uns) {
                MInst cv = minst_make(is_s ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, fw, loc);
                cv.aux_width = (dw == 8u) ? 8u : 4u;
                cv.op_count  = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
                emit(c, cv);
                return;
            }

            /* Default & [sat]: RISC-V saturates non-NaN; NaN must map to 0! */
            MVReg ord = new_gp(c);
            MInst fq = minst_make(MI_RV32_FEQ, fw, loc);
            fq.op_count = 3u; fq.ops[0] = mop_vreg_def(ord); fq.ops[1] = mop_vreg_use(src); fq.ops[2] = mop_vreg_use(src);
            emit(c, fq);

            MVReg raw = new_gp(c);
            MInst cv = minst_make(is_s ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, fw, loc);
            cv.aux_width = (dw == 8u) ? 8u : 4u;
            cv.op_count  = 2u; cv.ops[0] = mop_vreg_def(raw); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);

            MVReg zr = new_gp(c); emit_li(c, zr, 0u, loc);
            MVReg clean = (dw < 4u) ? new_gp(c) : dst;
            emit_select(c, clean, ord, raw, zr, false, 8u, loc);

            if (dw < 4u) {
                uint64_t mn = is_s ? (dw == 1u ? UINT64_C(0xFFFFFFFFFFFFFF80) : UINT64_C(0xFFFFFFFFFFFF8000)) : 0u;
                uint64_t mx = is_s ? (dw == 1u ? 127u : 32767u) : (dw == 1u ? 255u : 65535u);
                MVReg rmn = new_gp(c), rmx = new_gp(c);
                emit_li(c, rmn, mn, loc); emit_li(c, rmx, mx, loc);
                MVReg c_lo = new_gp(c), t1 = new_gp(c), c_hi = new_gp(c);
                MInst m1 = minst_make(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc);
                m1.op_count = 3u; m1.ops[0] = mop_vreg_def(c_lo); m1.ops[1] = mop_vreg_use(clean); m1.ops[2] = mop_vreg_use(rmn);
                emit(c, m1);
                emit_select(c, t1, c_lo, rmn, clean, false, 8u, loc);
                MInst m2 = minst_make(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc);
                m2.op_count = 3u; m2.ops[0] = mop_vreg_def(c_hi); m2.ops[1] = mop_vreg_use(rmx); m2.ops[2] = mop_vreg_use(t1);
                emit(c, m2);
                emit_select(c, dst, c_hi, rmx, t1, false, 8u, loc);
            }
            return;
        }

        case PIR_OP_CMP_EQ: case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv64_val_width(inst->ty);
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);
            if (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) {
                MVReg xr = new_gp(c);
                MInst x = minst_make(MI_RV32_XOR, 8u, loc);
                x.op_count = 3u; x.ops[0] = mop_vreg_def(xr); x.ops[1] = mop_vreg_use(lhs); x.ops[2] = mop_vreg_use(rhs);
                emit(c, x);
                MInst s = minst_make(inst->op == PIR_OP_CMP_EQ ? MI_RV32_SEQZ : MI_RV32_SNEZ, 8u, loc);
                s.op_count = 2u; s.ops[0] = mop_vreg_def(dst); s.ops[1] = mop_vreg_use(xr);
                emit(c, s);
            } else if (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LT_U) {
                MInst s = minst_make(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc);
                s.op_count = 3u; s.ops[0] = mop_vreg_def(dst); s.ops[1] = mop_vreg_use(lhs); s.ops[2] = mop_vreg_use(rhs);
                emit(c, s);
            } else if (inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GT_U) {
                MInst s = minst_make(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc);
                s.op_count = 3u; s.ops[0] = mop_vreg_def(dst); s.ops[1] = mop_vreg_use(rhs); s.ops[2] = mop_vreg_use(lhs);
                emit(c, s);
            } else if (inst->op == PIR_OP_CMP_LE_S || inst->op == PIR_OP_CMP_LE_U) {
                MVReg t = new_gp(c);
                MInst s = minst_make(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc);
                s.op_count = 3u; s.ops[0] = mop_vreg_def(t); s.ops[1] = mop_vreg_use(rhs); s.ops[2] = mop_vreg_use(lhs);
                emit(c, s);
                MInst inv = minst_make(MI_RV32_XORI, 8u, loc);
                inv.op_count = 3u; inv.ops[0] = mop_vreg_def(dst); inv.ops[1] = mop_vreg_use(t); inv.ops[2] = mop_imm(1);
                emit(c, inv);
            } else { /* GE_S / GE_U */
                MVReg t = new_gp(c);
                MInst s = minst_make(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc);
                s.op_count = 3u; s.ops[0] = mop_vreg_def(t); s.ops[1] = mop_vreg_use(lhs); s.ops[2] = mop_vreg_use(rhs);
                emit(c, s);
                MInst inv = minst_make(MI_RV32_XORI, 8u, loc);
                inv.op_count = 3u; inv.ops[0] = mop_vreg_def(dst); inv.ops[1] = mop_vreg_use(t); inv.ops[2] = mop_imm(1);
                emit(c, inv);
            }
            return;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t fw = rv64_val_width(inst->ty);
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            if (inst->op == PIR_OP_FCMP_OEQ) {
                MInst f = minst_make(MI_RV32_FEQ, fw, loc);
                f.op_count = 3u; f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(lhs); f.ops[2] = mop_vreg_use(rhs);
                emit(c, f);
            } else if (inst->op == PIR_OP_FCMP_OLT) {
                MInst f = minst_make(MI_RV32_FLT, fw, loc);
                f.op_count = 3u; f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(lhs); f.ops[2] = mop_vreg_use(rhs);
                emit(c, f);
            } else if (inst->op == PIR_OP_FCMP_OLE) {
                MInst f = minst_make(MI_RV32_FLE, fw, loc);
                f.op_count = 3u; f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(lhs); f.ops[2] = mop_vreg_use(rhs);
                emit(c, f);
            } else if (inst->op == PIR_OP_FCMP_OGT) {
                MInst f = minst_make(MI_RV32_FLT, fw, loc);
                f.op_count = 3u; f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(rhs); f.ops[2] = mop_vreg_use(lhs);
                emit(c, f);
            } else if (inst->op == PIR_OP_FCMP_OGE) {
                MInst f = minst_make(MI_RV32_FLE, fw, loc);
                f.op_count = 3u; f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(rhs); f.ops[2] = mop_vreg_use(lhs);
                emit(c, f);
            } else if (inst->op == PIR_OP_FCMP_ONE) {
                MVReg lt = new_gp(c), gt = new_gp(c);
                MInst f1 = minst_make(MI_RV32_FLT, fw, loc);
                f1.op_count = 3u; f1.ops[0] = mop_vreg_def(lt); f1.ops[1] = mop_vreg_use(lhs); f1.ops[2] = mop_vreg_use(rhs);
                emit(c, f1);
                MInst f2 = minst_make(MI_RV32_FLT, fw, loc);
                f2.op_count = 3u; f2.ops[0] = mop_vreg_def(gt); f2.ops[1] = mop_vreg_use(rhs); f2.ops[2] = mop_vreg_use(lhs);
                emit(c, f2);
                MInst o = minst_make(MI_RV32_OR, 8u, loc);
                o.op_count = 3u; o.ops[0] = mop_vreg_def(dst); o.ops[1] = mop_vreg_use(lt); o.ops[2] = mop_vreg_use(gt);
                emit(c, o);
            } else if (inst->op == PIR_OP_FCMP_UNE) {
                MVReg eq = new_gp(c);
                MInst f = minst_make(MI_RV32_FEQ, fw, loc);
                f.op_count = 3u; f.ops[0] = mop_vreg_def(eq); f.ops[1] = mop_vreg_use(lhs); f.ops[2] = mop_vreg_use(rhs);
                emit(c, f);
                MInst x = minst_make(MI_RV32_XORI, 8u, loc);
                x.op_count = 3u; x.ops[0] = mop_vreg_def(dst); x.ops[1] = mop_vreg_use(eq); x.ops[2] = mop_imm(1);
                emit(c, x);
            } else if (inst->op == PIR_OP_FCMP_ULT) {
                MVReg ge = new_gp(c);
                MInst f = minst_make(MI_RV32_FLE, fw, loc);
                f.op_count = 3u; f.ops[0] = mop_vreg_def(ge); f.ops[1] = mop_vreg_use(rhs); f.ops[2] = mop_vreg_use(lhs);
                emit(c, f);
                MInst x = minst_make(MI_RV32_XORI, 8u, loc);
                x.op_count = 3u; x.ops[0] = mop_vreg_def(dst); x.ops[1] = mop_vreg_use(ge); x.ops[2] = mop_imm(1);
                emit(c, x);
            } else if (inst->op == PIR_OP_FCMP_ULE) {
                MVReg gt = new_gp(c);
                MInst f = minst_make(MI_RV32_FLT, fw, loc);
                f.op_count = 3u; f.ops[0] = mop_vreg_def(gt); f.ops[1] = mop_vreg_use(rhs); f.ops[2] = mop_vreg_use(lhs);
                emit(c, f);
                MInst x = minst_make(MI_RV32_XORI, 8u, loc);
                x.op_count = 3u; x.ops[0] = mop_vreg_def(dst); x.ops[1] = mop_vreg_use(gt); x.ops[2] = mop_imm(1);
                emit(c, x);
            } else if (inst->op == PIR_OP_FCMP_UGT) {
                MVReg le = new_gp(c);
                MInst f = minst_make(MI_RV32_FLE, fw, loc);
                f.op_count = 3u; f.ops[0] = mop_vreg_def(le); f.ops[1] = mop_vreg_use(lhs); f.ops[2] = mop_vreg_use(rhs);
                emit(c, f);
                MInst x = minst_make(MI_RV32_XORI, 8u, loc);
                x.op_count = 3u; x.ops[0] = mop_vreg_def(dst); x.ops[1] = mop_vreg_use(le); x.ops[2] = mop_imm(1);
                emit(c, x);
            } else if (inst->op == PIR_OP_FCMP_UGE) {
                MVReg lt = new_gp(c);
                MInst f = minst_make(MI_RV32_FLT, fw, loc);
                f.op_count = 3u; f.ops[0] = mop_vreg_def(lt); f.ops[1] = mop_vreg_use(lhs); f.ops[2] = mop_vreg_use(rhs);
                emit(c, f);
                MInst x = minst_make(MI_RV32_XORI, 8u, loc);
                x.op_count = 3u; x.ops[0] = mop_vreg_def(dst); x.ops[1] = mop_vreg_use(lt); x.ops[2] = mop_imm(1);
                emit(c, x);
            } else { /* UEQ = !ONE */
                MVReg lt = new_gp(c), gt = new_gp(c), ne = new_gp(c);
                MInst f1 = minst_make(MI_RV32_FLT, fw, loc);
                f1.op_count = 3u; f1.ops[0] = mop_vreg_def(lt); f1.ops[1] = mop_vreg_use(lhs); f1.ops[2] = mop_vreg_use(rhs);
                emit(c, f1);
                MInst f2 = minst_make(MI_RV32_FLT, fw, loc);
                f2.op_count = 3u; f2.ops[0] = mop_vreg_def(gt); f2.ops[1] = mop_vreg_use(rhs); f2.ops[2] = mop_vreg_use(lhs);
                emit(c, f2);
                MInst o = minst_make(MI_RV32_OR, 8u, loc);
                o.op_count = 3u; o.ops[0] = mop_vreg_def(ne); o.ops[1] = mop_vreg_use(lt); o.ops[2] = mop_vreg_use(gt);
                emit(c, o);
                MInst x = minst_make(MI_RV32_XORI, 8u, loc);
                x.op_count = 3u; x.ops[0] = mop_vreg_def(dst); x.ops[1] = mop_vreg_use(ne); x.ops[2] = mop_imm(1);
                emit(c, x);
            }
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            emit_select(c, dst, cond, tv, fv, rv64_is_fp_type(inst->ty), rv64_val_width(inst->ty), loc);
            return;
        }

        case PIR_OP_FENCE:
            emit(c, minst_make(MI_RV32_FENCE, 8u, loc));
            return;

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = rv64_val_width(inst->ty);
            emit(c, minst_make(MI_RV32_FENCE, 8u, loc));
            MInst ld = minst_make(MI_RV32_LD, w, loc);
            ld.is_signed = (w == 4u);
            ld.op_count  = 3u; ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
            emit(c, ld);
            emit(c, minst_make(MI_RV32_FENCE, 8u, loc));
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = rv64_val_width(inst->ty);
            emit(c, minst_make(MI_RV32_FENCE, 8u, loc));
            MInst st = minst_make(MI_RV32_ST, w, loc);
            st.op_count = 3u; st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_vreg_use(ptr); st.ops[2] = mop_imm(0);
            emit(c, st);
            emit(c, minst_make(MI_RV32_FENCE, 8u, loc));
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);

            MVReg p_dst = new_gp(c); c->mf->vregs.data[p_dst].fixed_preg = RV32_A0;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = RV32_A1;
            MVReg p_val = new_gp(c); c->mf->vregs.data[p_val].fixed_preg = RV32_A2;
            MPCopyEntry ents[2];
            ents[0].dst = p_ptr; ents[0].src_is_imm = false; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 8u;
            ents[1].dst = p_val; ents[1].src_is_imm = false; ents[1].src = val; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 8u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
            MInst pc = minst_make(MI_PCOPY, 8u, loc); pc.aux_id = pid; emit(c, pc);

            MInst ar = minst_make(MI_RV32_ATOMIC_RMW, rv64_val_width(inst->ty), loc);
            ar.aux_id   = (uint32_t)inst->rmw_op;
            ar.op_count = 3u;
            ar.ops[0] = mop_vreg_def_ec(p_dst);
            ar.ops[1] = mop_vreg_use(p_ptr);
            ar.ops[2] = mop_vreg_use(p_val);
            emit(c, ar);
            emit_copy(c, dst, p_dst, 8u, loc);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg d_old = c->val_vreg[inst->results[0]];
            MVReg d_ok  = c->val_vreg[inst->results[1]];
            uint8_t w   = rv64_val_width(inst->ty);
            MVReg ptr   = mat_op(c, &inst->operands[0], loc);
            MVReg exp   = (w == 4u) ? mat_ext(c, &inst->operands[1], 4u, true, loc)
                                    : mat_ext(c, &inst->operands[1], w, false, loc);
            MVReg des   = mat_op(c, &inst->operands[2], loc);

            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = RV32_A0;
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = RV32_A1;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = RV32_A2;
            MVReg p_exp = new_gp(c); c->mf->vregs.data[p_exp].fixed_preg = RV32_A3;
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = RV32_A4;
            MPCopyEntry ents[3];
            ents[0].dst = p_ptr; ents[0].src_is_imm = false; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 8u;
            ents[1].dst = p_exp; ents[1].src_is_imm = false; ents[1].src = exp; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 8u;
            ents[2].dst = p_des; ents[2].src_is_imm = false; ents[2].src = des; ents[2].rclass = MREG_CLASS_GP; ents[2].byte_size = 8u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 3u);
            MInst pc = minst_make(MI_PCOPY, 8u, loc); pc.aux_id = pid; emit(c, pc);

            MInst ac = minst_make(MI_RV32_ATOMIC_CAS, w, loc);
            ac.op_count = 5u;
            ac.ops[0] = mop_vreg_def_ec(p_old);
            ac.ops[1] = mop_vreg_def_ec(p_ok);
            ac.ops[2] = mop_vreg_use(p_ptr);
            ac.ops[3] = mop_vreg_use(p_exp);
            ac.ops[4] = mop_vreg_use(p_des);
            emit(c, ac);
            emit_copy(c, d_old, p_old, 8u, loc);
            emit_copy(c, d_ok,  p_ok,  8u, loc);
            return;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            isel_call(c, inst, loc);
            return;

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            MInst j = minst_make(MI_RV32_J, 8u, loc);
            j.op_count = 1u; j.ops[0] = mop_block(dst_mb);
            emit(c, j);
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            return;
        }

        case PIR_OP_BR: {
            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);

            MVReg zr = new_gp(c); emit_li(c, zr, 0u, loc);
            MInst br = minst_make(MI_RV32_BCC, 8u, loc);
            br.op_count = 4u; br.ops[0] = mop_vreg_use(cond); br.ops[1] = mop_vreg_use(zr);
            br.ops[2] = mop_cond(MCOND_NE); br.ops[3] = mop_block(t_mb);
            emit(c, br);

            MInst j = minst_make(MI_RV32_J, 8u, loc);
            j.op_count = 1u; j.ops[0] = mop_block(f_mb);
            emit(c, j);

            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            return;
        }

        case PIR_OP_SWITCH: {
            uint8_t w = rv64_val_width(inst->ty);
            MVReg val = mat_ext(c, &inst->operands[0], w, true, loc);
            uint32_t nc = inst->switch_case_count;
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);

            int64_t min_v = INT64_MAX, max_v = INT64_MIN;
            bool overflow = false;
            for (uint32_t k = 0u; k < nc; ++k) {
                int64_t raw_cv = inst->switch_cases[k].is_negative
                                 ? (int64_t)(UINT64_C(0) - inst->switch_cases[k].case_lo)
                                 : (int64_t)inst->switch_cases[k].case_lo;
                int64_t cv = (w == 1u) ? (int64_t)(int8_t)raw_cv
                           : (w == 2u) ? (int64_t)(int16_t)raw_cv
                           : (w == 4u) ? (int64_t)(int32_t)raw_cv : raw_cv;
                if (cv < min_v) min_v = cv;
                if (cv > max_v) max_v = cv;
            }
            uint64_t span = 0u;
            if (nc > 0u) {
                uint64_t diff = (uint64_t)max_v - (uint64_t)min_v;
                if (diff >= 256u) overflow = true;
                else span = diff + 1u;
            }
            bool use_tbl = (!overflow && nc >= 4u && span <= 256u && span <= (uint64_t)nc * 4u);

            if (use_tbl) {
                uint32_t *tbl = (uint32_t *)malloc(span * sizeof(uint32_t));
                if (!tbl) abort();
                for (uint64_t s = 0u; s < span; ++s) tbl[s] = def_mb;
                for (uint32_t k = 0u; k < nc; ++k) {
                    int64_t raw_cv = inst->switch_cases[k].is_negative
                                     ? (int64_t)(UINT64_C(0) - inst->switch_cases[k].case_lo)
                                     : (int64_t)inst->switch_cases[k].case_lo;
                    int64_t cv = (w == 1u) ? (int64_t)(int8_t)raw_cv
                               : (w == 2u) ? (int64_t)(int16_t)raw_cv
                               : (w == 4u) ? (int64_t)(int32_t)raw_cv : raw_cv;
                    uint32_t tgt = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    tbl[(uint64_t)cv - (uint64_t)min_v] = tgt;
                }
                uint32_t jtid = mfunc_add_jtable(c->mf, min_v, (uint32_t)span, tbl, def_mb);
                MVReg idx = val;
                if (min_v != 0) {
                    idx = new_gp(c);
                    MVReg mv_r = new_gp(c); emit_li(c, mv_r, (uint64_t)min_v, loc);
                    MInst sb = minst_make(MI_RV32_SUB, 8u, loc);
                    sb.op_count = 3u; sb.ops[0] = mop_vreg_def(idx);
                    sb.ops[1] = mop_vreg_use(val); sb.ops[2] = mop_vreg_use(mv_r);
                    emit(c, sb);
                }
                MInst st = minst_make(MI_RV32_SWITCH_TBL, 8u, loc);
                st.op_count = 3u; st.ops[0] = mop_vreg_use(idx); st.ops[1] = mop_jtable(jtid);
                st.ops[2] = mop_block(def_mb);
                emit(c, st);
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                for (uint64_t s = 0u; s < span; ++s) {
                    if (tbl[s] != def_mb) mfunc_add_edge(c->mf, c->cur_mblk, tbl[s]);
                }
                free(tbl);
            } else {
                for (uint32_t k = 0u; k < nc; ++k) {
                    int64_t raw_cv = inst->switch_cases[k].is_negative
                                     ? (int64_t)(UINT64_C(0) - inst->switch_cases[k].case_lo)
                                     : (int64_t)inst->switch_cases[k].case_lo;
                    uint64_t cv = (w == 1u) ? (uint64_t)(int64_t)(int8_t)raw_cv
                                : (w == 2u) ? (uint64_t)(int64_t)(int16_t)raw_cv
                                : (w == 4u) ? (uint64_t)(int64_t)(int32_t)raw_cv : (uint64_t)raw_cv;
                    uint32_t tgt = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    MVReg kv = new_gp(c); emit_li(c, kv, cv, loc);
                    MInst br = minst_make(MI_RV32_BCC, 8u, loc);
                    br.op_count = 4u; br.ops[0] = mop_vreg_use(val); br.ops[1] = mop_vreg_use(kv);
                    br.ops[2] = mop_cond(MCOND_EQ); br.ops[3] = mop_block(tgt);
                    emit(c, br);
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt);
                }
                MInst j = minst_make(MI_RV32_J, 8u, loc);
                j.op_count = 1u; j.ops[0] = mop_block(def_mb);
                emit(c, j);
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            return;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_vreg != MVREG_NONE) {
                uint64_t offs[4] = {0u, 0u, 0u, 0u};
                compute_multi_ret_offsets(&c->fn->cabi_ret, offs);
                uint32_t rc = c->fn->cabi_ret.reg_count;
                MVReg rvs[4];
                bool  rfp[4];
                uint8_t rw[4];
                for (uint32_t k = 0u; k < rc && k < 4u; ++k) {
                    rfp[k] = rv64_is_fp_type(c->fn->cabi_ret.regs[k]);
                    rw[k]  = rv64_val_width(c->fn->cabi_ret.regs[k]);
                    rvs[k] = rfp[k] ? new_fp(c, rw[k]) : new_gp(c);
                    emit_mem_at_off(c, true, rfp[k], rw[k], (rw[k] == 4u),
                                    rvs[k], c->multi_ret_vreg, offs[k], loc);
                }
                uint32_t g_idx = 0u, f_idx = 0u;
                for (uint32_t k = 0u; k < rc && k < 4u; ++k) {
                    MInst cp = minst_make(MI_COPY, rfp[k] ? rw[k] : 8u, loc);
                    cp.op_count = 2u;
                    cp.ops[0] = mop_preg_def(rfp[k] ? RV32_FP(10u + f_idx++) : RV32_GP(10u + g_idx++));
                    cp.ops[1] = mop_vreg_use(rvs[k]);
                    emit(c, cp);
                }
            } else if (inst->operand_count >= 1u) {
                uint8_t rw = rv64_val_width(c->fn->ret_type);
                if (rv64_is_fp_type(c->fn->ret_type)) {
                    MVReg rv = mat_op(c, &inst->operands[0], loc);
                    MInst cp = minst_make(MI_COPY, rw, loc);
                    cp.op_count = 2u; cp.ops[0] = mop_preg_def(RV32_FA0); cp.ops[1] = mop_vreg_use(rv);
                    emit(c, cp);
                } else {
                    bool sext = (rw == 4u) || ((c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u);
                    MVReg rv = mat_ext(c, &inst->operands[0], rw, sext, loc);
                    MInst cp = minst_make(MI_COPY, 8u, loc);
                    cp.op_count = 2u; cp.ops[0] = mop_preg_def(RV32_A0); cp.ops[1] = mop_vreg_use(rv);
                    emit(c, cp);
                }
            }
            emit(c, minst_make(MI_RV32_RET, 8u, loc));
            return;
        }

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            emit(c, minst_make(MI_RV32_UNIMP, 8u, loc));
            return;

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_VA_COPY: case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "RV64 ISel: unsupported LIR opcode %u", (unsigned)inst->op);
            c->ok = false;
            return;
    }
}

/* =========================================================================
 * Entry Function Driver
 * ========================================================================= */

bool pir_rv64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                        const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);
    out_mf->is_variadic = fn->is_variadic;

    Rv64ISelCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod            = mod;
    ctx.fn             = fn;
    ctx.target         = target;
    ctx.mf             = out_mf;
    ctx.diag           = diag;
    ctx.ok             = true;
    ctx.multi_ret_vreg = MVREG_NONE;

    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;

    ctx.val_vreg    = nv ? (MVReg *)malloc(nv * sizeof(MVReg)) : NULL;
    ctx.alloca_slot = ni ? (uint32_t *)malloc(ni * sizeof(uint32_t)) : NULL;
    ctx.blk_map     = nb ? (uint32_t *)malloc(nb * sizeof(uint32_t)) : NULL;
    if ((nv && !ctx.val_vreg) || (ni && !ctx.alloca_slot) || (nb && !ctx.blk_map)) abort();

    for (uint32_t v = 0u; v < nv; ++v) {
        PirType ty = fn->values.data[v].type;
        if (rv64_is_fp_type(ty)) {
            ctx.val_vreg[v] = mfunc_new_vreg(out_mf, MREG_CLASS_FP, rv64_val_width(ty));
        } else {
            ctx.val_vreg[v] = mfunc_new_vreg(out_mf, MREG_CLASS_GP, 8u);
        }
    }

    for (uint32_t i = 0u; i < ni; ++i) {
        const PirInst *ins = &fn->insts.data[i];
        ctx.alloca_slot[i] = UINT32_MAX;
        if (ins->op == PIR_OP_ALLOCA_PTR) {
            uint64_t sz = ins->imm_u64 > 0u ? ins->imm_u64 : 1u;
            uint32_t al = ins->align > 0u ? ins->align : 8u;
            ctx.alloca_slot[i] = mfunc_add_slot(out_mf, sz, al, false);
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        ctx.blk_map[b] = mfunc_new_block(out_mf, fn->blocks.data[b].label);
    }

    ctx.cur_mblk = ctx.blk_map[0];

    uint32_t first_p = 0u;
    if (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && fn->param_count >= 1u) {
        uint64_t rsz = fn->cabi_ret.agg_size > 0u ? ((fn->cabi_ret.agg_size + 7u) & ~UINT64_C(7)) : 16u;
        uint32_t ral = fn->cabi_ret.agg_align >= 8u ? fn->cabi_ret.agg_align : 8u;
        uint32_t rslot = mfunc_add_slot(out_mf, rsz, ral, false);
        ctx.multi_ret_vreg = ctx.val_vreg[fn->params[0].val_id];
        MInst fa = minst_make(MI_FRAME_ADDR, 8u, 0u);
        fa.op_count = 3u; fa.ops[0] = mop_vreg_def(ctx.multi_ret_vreg);
        fa.ops[1] = mop_slot(rslot); fa.ops[2] = mop_imm(0);
        emit(&ctx, fa);
        first_p = 1u;
    }

    uint32_t np = (fn->param_count > first_p) ? (fn->param_count - first_p) : 0u;
    if (np > 0u) {
        bool       *p_fp = (bool *)calloc(np, sizeof(bool));
        uint8_t    *p_w  = (uint8_t *)calloc(np, sizeof(uint8_t));
        uint32_t   *p_al = (uint32_t *)calloc(np, sizeof(uint32_t));
        bool       *p_fs = (bool *)calloc(np, sizeof(bool));
        Rv64ArgLoc *ploc = (Rv64ArgLoc *)calloc(np, sizeof(Rv64ArgLoc));
        if (!p_fp || !p_w || !p_al || !p_fs || !ploc) abort();

        for (uint32_t i = 0u; i < np; ++i) {
            const PirParamDecl *pd = &fn->params[first_p + i];
            p_fp[i] = rv64_is_fp_type(pd->type);
            p_w[i]  = rv64_val_width(pd->type);
            p_al[i] = pd->abi_stack_align;
            p_fs[i] = pd->abi_force_stack;
        }
        uint32_t gp_used = 0u;
        uint64_t raw_stk = 0u;
        (void)rv64_plan_args(np, np, fn->is_variadic,
                             p_fp, p_w, p_al, p_fs, ploc, &gp_used, &raw_stk);
        out_mf->va_fixed_gp          = gp_used;
        out_mf->va_fixed_stack_bytes = raw_stk;

        /* Capture incoming GP (a0..a7) and FP (fa0..fa7) registers simultaneously. */
        MVReg gp_cap[8], fp_cap[8];
        for (uint32_t r = 0u; r < 8u; ++r) { gp_cap[r] = MVREG_NONE; fp_cap[r] = MVREG_NONE; }
        for (uint32_t i = 0u; i < np; ++i) {
            if (ploc[i].gp_reg >= 0 && gp_cap[ploc[i].gp_reg] == MVREG_NONE) {
                gp_cap[ploc[i].gp_reg] = new_gp(&ctx);
                MInst cp = minst_make(MI_COPY, 8u, 0u);
                cp.op_count = 2u; cp.ops[0] = mop_vreg_def(gp_cap[ploc[i].gp_reg]);
                cp.ops[1] = mop_preg_use(RV32_GP(10u + (uint32_t)ploc[i].gp_reg));
                emit(&ctx, cp);
            }
            if (ploc[i].fp_reg >= 0 && fp_cap[ploc[i].fp_reg] == MVREG_NONE) {
                fp_cap[ploc[i].fp_reg] = new_fp(&ctx, p_w[i]);
                MInst cp = minst_make(MI_COPY, p_w[i], 0u);
                cp.op_count = 2u; cp.ops[0] = mop_vreg_def(fp_cap[ploc[i].fp_reg]);
                cp.ops[1] = mop_preg_use(RV32_FP(10u + (uint32_t)ploc[i].fp_reg));
                emit(&ctx, cp);
            }
        }

        for (uint32_t i = 0u; i < np; ++i) {
            const PirParamDecl *pd = &fn->params[first_p + i];
            MVReg dst = ctx.val_vreg[pd->val_id];
            if (ploc[i].fp_reg >= 0) {
                emit_copy(&ctx, dst, fp_cap[ploc[i].fp_reg], p_w[i], 0u);
            } else if (ploc[i].gp_reg >= 0) {
                if (p_fp[i]) {
                    MInst mv = minst_make(MI_RV32_FMV_W_X, p_w[i], 0u);
                    mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst);
                    mv.ops[1] = mop_vreg_use(gp_cap[ploc[i].gp_reg]);
                    emit(&ctx, mv);
                } else {
                    emit_copy(&ctx, dst, gp_cap[ploc[i].gp_reg], 8u, 0u);
                }
            } else if (ploc[i].soff >= 0) {
                MInst ld = minst_make(MI_LOAD_INARG, ploc[i].byte_size, 0u);
                ld.op_count = 2u; ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_imm(ploc[i].soff);
                emit(&ctx, ld);
            }
        }

        free(p_fp); free(p_w); free(p_al); free(p_fs); free(ploc);
    }

    for (uint32_t b = 0u; b < nb && ctx.ok; ++b) {
        ctx.cur_mblk = ctx.blk_map[b];
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ctx.ok; ++j) {
            PirInstId iid = blk->insts.data[j];
            isel_inst(&ctx, iid, &fn->insts.data[iid]);
        }
    }

    free(ctx.val_vreg);
    free(ctx.alloca_slot);
    free(ctx.blk_map);
    return ctx.ok;
}
