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

static uint16_t eval_imm_u16(const PirOperand *op) {
    uint64_t raw = op->u.imm_int.is_negative ? (UINT64_C(0) - op->u.imm_int.lo) : op->u.imm_int.lo;
    return (uint16_t)(raw & 0xFFFFu);
}

static void emit_li(MspISelCtx *c, MVReg dst, uint16_t val, uint32_t loc) {
    MInst li = minst_make(MI_AVR_LI, 2u, loc);
    li.op_count = 2u;
    li.ops[0]   = mop_vreg_def(dst);
    li.ops[1]   = mop_imm((int64_t)val);
    emit(c, li);
}

static void emit_copy(MspISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    MInst cp = minst_make(MI_COPY, 2u, loc);
    cp.op_count = 2u;
    cp.ops[0]   = mop_vreg_def(dst);
    cp.ops[1]   = mop_vreg_use(src);
    emit(c, cp);
}

static void emit_zext8(MspISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    MInst z = minst_make(MI_AVR_ZEXT8, 2u, loc);
    z.op_count = 2u;
    z.ops[0]   = mop_vreg_def(dst);
    z.ops[1]   = mop_vreg_use(src);
    emit(c, z);
}

static void emit_sext8(MspISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    MInst s = minst_make(MI_AVR_SEXT8, 2u, loc);
    s.op_count = 2u;
    s.ops[0]   = mop_vreg_def(dst);
    s.ops[1]   = mop_vreg_use(src);
    emit(c, s);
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

static void emit_sym_addr(MspISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    MInst sa = minst_make(MI_AVR_SYM_ADDR, 2u, loc);
    sa.op_count = 2u;
    sa.ops[0]   = mop_vreg_def(dst);
    sa.ops[1]   = mop_sym(name, is_func ? 0 : offset, is_func, is_tls, false);
    emit(c, sa);
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit_copy(c, t, dst, loc);
        MInst ad = minst_make(MI_AVR_ADDI, 2u, loc);
        ad.op_count = 3u;
        ad.ops[0] = mop_vreg_def(dst);
        ad.ops[1] = mop_vreg_use(t);
        ad.ops[2] = mop_imm((int64_t)(int16_t)offset);
        emit(c, ad);
    }
}

static MVReg mat_op(MspISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, eval_imm_u16(op), loc);
            return r;
        }
        case PIR_OPER_SYM: {
            MVReg r = new_gp(c);
            emit_sym_addr(c, r, op->u.sym.name, op->u.sym.offset, loc);
            return r;
        }
        case PIR_OPER_IMM_FLOAT:
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            break;
    }
    return new_gp(c);
}

static MVReg mat_ext16(MspISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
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

    MInst bc = minst_make(MI_AVR_BR_CMP, 2u, loc);
    bc.op_count = 4u;
    bc.ops[0]   = mop_vreg_use(lhs);
    bc.ops[1]   = mop_vreg_use(rhs);
    bc.ops[2]   = mop_cond(cc);
    bc.ops[3]   = mop_block(b_trap);
    emit(c, bc);

    MInst j = minst_make(MI_AVR_JMP, 2u, loc);
    j.op_count = 1u; j.ops[0] = mop_block(b_ok);
    emit(c, j);
    mfunc_add_edge(c->mf, c->cur_mblk, b_trap);
    mfunc_add_edge(c->mf, c->cur_mblk, b_ok);

    c->cur_mblk = b_trap;
    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));

    c->cur_mblk = b_ok;
}

static void emit_trap_if_nz(MspISelCtx *c, MVReg cond, uint32_t loc) {
    uint32_t b_trap = mfunc_new_block(c->mf, NULL);
    uint32_t b_ok   = mfunc_new_block(c->mf, NULL);

    MInst br = minst_make(MI_AVR_BR_NZ, 2u, loc);
    br.op_count = 2u;
    br.ops[0]   = mop_vreg_use(cond);
    br.ops[1]   = mop_block(b_trap);
    emit(c, br);

    MInst j = minst_make(MI_AVR_JMP, 2u, loc);
    j.op_count = 1u; j.ops[0] = mop_block(b_ok);
    emit(c, j);
    mfunc_add_edge(c->mf, c->cur_mblk, b_trap);
    mfunc_add_edge(c->mf, c->cur_mblk, b_ok);

    c->cur_mblk = b_trap;
    emit(c, minst_make(MI_AVR_TRAP, 2u, loc));

    c->cur_mblk = b_ok;
}

static void emit_branch_pcopy(MspISelCtx *c, const PirBranchTarget *tgt, uint32_t loc) {
    if (tgt->arg_count == 0u) return;
    const PirBlock *tb = &c->fn->blocks.data[tgt->target];
    MPCopyEntry *ents = (MPCopyEntry *)calloc(tgt->arg_count, sizeof(MPCopyEntry));
    if (!ents) abort();
    uint32_t n = 0u;
    for (uint32_t i = 0u; i < tgt->arg_count; ++i) {
        PirValueId pv = tb->params.data[i];
        MVReg dst = c->val_vreg[pv];
        const PirOperand *arg = &tgt->args[i];
        if (arg->kind == PIR_OPER_IMM_INT) {
            ents[n].dst        = dst;
            ents[n].src        = MVREG_NONE;
            ents[n].rclass     = MREG_CLASS_GP;
            ents[n].byte_size  = 2u;
            ents[n].src_is_imm = true;
            ents[n].imm_bits   = (uint64_t)eval_imm_u16(arg);
            n++;
        } else {
            MVReg src = mat_op(c, arg, loc);
            if (src != dst) {
                ents[n].dst       = dst;
                ents[n].src       = src;
                ents[n].rclass    = MREG_CLASS_GP;
                ents[n].byte_size = 2u;
                n++;
            }
        }
    }
    if (n > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, n);
        MInst pc = minst_make(MI_PCOPY, 2u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }
    free(ents);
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

    PirCabiRetInfo cabi_ret;
    memset(&cabi_ret, 0, sizeof(cabi_ret));
    bool is_variadic = false;
    PirType ret_ty = inst->ty;
    const PirParamDecl *cal_params = NULL;
    uint32_t cal_param_cnt = 0u;

    if (!is_ind && inst->operands[0].u.sym.is_func &&
        inst->operands[0].u.sym.id < c->mod->funcs.len) {
        const PirFunction *cal = &c->mod->funcs.data[inst->operands[0].u.sym.id];
        cabi_ret      = cal->cabi_ret;
        is_variadic   = cal->is_variadic;
        ret_ty        = cal->ret_type;
        cal_params    = cal->params;
        cal_param_cnt = cal->param_count;
    } else if (is_ind && inst->sig_id < c->mod->sigs.len) {
        const PirSigDef *sig = &c->mod->sigs.data[inst->sig_id];
        cabi_ret      = sig->cabi_ret;
        is_variadic   = sig->is_variadic;
        ret_ty        = sig->ret_type;
        cal_params    = sig->params;
        cal_param_cnt = sig->param_count;
    }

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
        MInst dn = minst_make(MI_CALL_ADJ_DOWN, 2u, loc);
        dn.op_count = 1u; dn.ops[0] = mop_imm((int64_t)out_bytes);
        emit(c, dn);
    }

    /* 1. Store stack arguments and inline byval copies first. */
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (arg_regs[i] != MREG_NONE) continue;
        if (byval_sz[i] > 0u) {
            MInst cp = minst_make(MI_COPY_OUTARG_MEM, 2u, loc);
            cp.aux_id   = (uint32_t)byval_sz[i];
            cp.op_count = 2u;
            cp.ops[0]   = mop_vreg_use(arg_vregs[i]);
            cp.ops[1]   = mop_imm(arg_off[i]);
            emit(c, cp);
        } else {
            MInst st = minst_make(MI_STORE_OUTARG, 2u, loc);
            st.op_count = 2u;
            st.ops[0]   = mop_vreg_use(arg_vregs[i]);
            st.ops[1]   = mop_imm(arg_off[i]);
            emit(c, st);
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
        MInst ic = minst_make(MI_AVR_ICALL, 2u, loc);
        ic.is_call  = true;
        ic.op_count = 1u;
        ic.ops[0]   = mop_vreg_use(ind_v);
        emit(c, ic);
    } else {
        MInst cl = minst_make(MI_AVR_CALL, 2u, loc);
        cl.is_call  = true;
        cl.op_count = 1u;
        cl.ops[0]   = mop_sym(inst->operands[0].u.sym.name, 0, true, false, false);
        emit(c, cl);
    }

    if (out_bytes > 0u) {
        MInst up = minst_make(MI_CALL_ADJ_UP, 2u, loc);
        up.op_count = 1u; up.ops[0] = mop_imm((int64_t)out_bytes);
        emit(c, up);
    }

    /* 3. Capture return value(s) from r12..r15. */
    if (is_multi_ret) {
        uint32_t rc = cabi_ret.reg_count;
        if (rc > 4u) rc = 4u;
        MVReg rvs[4];
        for (uint32_t k = 0u; k < rc; ++k) {
            rvs[k] = new_gp(c);
            MInst cp = minst_make(MI_COPY, 2u, loc);
            cp.op_count = 2u;
            cp.ops[0]   = mop_vreg_def(rvs[k]);
            cp.ops[1]   = mop_preg_use(MSP_ARG_REGS[k]);
            emit(c, cp);
        }
        uint64_t off = 0u;
        for (uint32_t k = 0u; k < rc; ++k) {
            uint8_t rw = msp_val_width(cabi_ret.regs[k]);
            MInst st = minst_make(MI_AVR_ST, rw, loc);
            st.aux_width = rw;
            st.op_count  = 3u;
            st.ops[0]    = mop_vreg_use(rvs[k]);
            st.ops[1]    = mop_vreg_use(multi_buf);
            st.ops[2]    = mop_imm((int64_t)off);
            emit(c, st);
            off += rw;
        }
    } else if (inst->results[0] != PIR_INVALID_ID &&
               !(ret_ty.kind == PIR_TYPE_SCALAR && ret_ty.u.scalar == PIR_SCALAR_VOID)) {
        MInst cp = minst_make(MI_COPY, 2u, loc);
        cp.op_count = 2u;
        cp.ops[0]   = mop_vreg_def(c->val_vreg[inst->results[0]]);
        cp.ops[1]   = mop_preg_use(MSP_R12);
        emit(c, cp);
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
        MVReg z = new_gp(c);
        emit_li(c, z, 0u, loc);
        emit_trap_if_cmp(c, b, z, MCOND_EQ, loc);
    }

    MVReg is_min_m1 = MVREG_NONE;
    MVReg call_b = b;
    if (is_s && !(inst->flags & PIR_FLAG_UNSAFE)) {
        uint16_t min_u = (w == 1u) ? (uint16_t)0xFF80u : (uint16_t)0x8000u;
        MVReg min_r = new_gp(c), m1_r = new_gp(c);
        emit_li(c, min_r, min_u, loc);
        emit_li(c, m1_r, 0xFFFFu, loc);
        MVReg eq_min = new_gp(c), eq_m1 = new_gp(c);
        MInst c1 = minst_make(MI_AVR_CMP_SET, 2u, loc);
        c1.op_count = 4u; c1.ops[0] = mop_vreg_def_ec(eq_min); c1.ops[1] = mop_vreg_use(a);
        c1.ops[2] = mop_vreg_use(min_r); c1.ops[3] = mop_cond(MCOND_EQ);
        emit(c, c1);
        MInst c2 = minst_make(MI_AVR_CMP_SET, 2u, loc);
        c2.op_count = 4u; c2.ops[0] = mop_vreg_def_ec(eq_m1); c2.ops[1] = mop_vreg_use(b);
        c2.ops[2] = mop_vreg_use(m1_r); c2.ops[3] = mop_cond(MCOND_EQ);
        emit(c, c2);
        is_min_m1 = new_gp(c);
        MInst an = minst_make(MI_AVR_AND, 2u, loc);
        an.op_count = 3u; an.ops[0] = mop_vreg_def(is_min_m1);
        an.ops[1] = mop_vreg_use(eq_min); an.ops[2] = mop_vreg_use(eq_m1);
        emit(c, an);
        if (inst->flags & PIR_FLAG_WRAP) {
            MVReg one_r = new_gp(c);
            emit_li(c, one_r, 1u, loc);
            call_b = new_gp(c);
            MInst sl = minst_make(MI_AVR_SELECT, 2u, loc);
            sl.op_count = 4u; sl.ops[0] = mop_vreg_def_ec(call_b);
            sl.ops[1] = mop_vreg_use(is_min_m1); sl.ops[2] = mop_vreg_use(one_r); sl.ops[3] = mop_vreg_use(b);
            emit(c, sl);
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
    MInst cl = minst_make(MI_AVR_CALL, 2u, loc);
    cl.is_call  = true;
    cl.op_count = 1u;
    cl.ops[0]   = mop_sym(hname, 0, true, false, false);
    emit(c, cl);

    MVReg res = (is_min_m1 != MVREG_NONE && (inst->flags & PIR_FLAG_WRAP)) ? new_gp(c) : dst;
    MInst cp = minst_make(MI_COPY, 2u, loc);
    cp.op_count = 2u; cp.ops[0] = mop_vreg_def(res); cp.ops[1] = mop_preg_use(MSP_R12);
    emit(c, cp);

    if (is_min_m1 != MVREG_NONE && (inst->flags & PIR_FLAG_WRAP)) {
        MVReg wrap_v = new_gp(c);
        emit_li(c, wrap_v, is_rem ? 0u : ((w == 1u) ? (uint16_t)0xFF80u : (uint16_t)0x8000u), loc);
        MInst sl = minst_make(MI_AVR_SELECT, 2u, loc);
        sl.op_count = 4u; sl.ops[0] = mop_vreg_def_ec(dst);
        sl.ops[1] = mop_vreg_use(is_min_m1); sl.ops[2] = mop_vreg_use(wrap_v); sl.ops[3] = mop_vreg_use(res);
        emit(c, sl);
    }
}

static void isel_inst(MspISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name,
                              inst->operands[0].u.sym.offset, loc);
            } else {
                emit_li(c, dst, eval_imm_u16(&inst->operands[0]), loc);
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
            MInst fa = minst_make(MI_FRAME_ADDR, 2u, loc);
            fa.op_count = 2u;
            fa.ops[0]   = mop_vreg_def(dst);
            fa.ops[1]   = mop_slot(sid);
            emit(c, fa);
            return;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg sz  = mat_op(c, &inst->operands[0], loc);
            uint32_t al = inst->align >= 2u ? inst->align : 2u;

            /* Round size up to al (power of 2 >= 2), subtract from SP, mask SP to al. */
            MVReg rsz = new_gp(c);
            MInst ad = minst_make(MI_AVR_ADDI, 2u, loc);
            ad.op_count = 3u; ad.ops[0] = mop_vreg_def(rsz); ad.ops[1] = mop_vreg_use(sz);
            ad.ops[2] = mop_imm((int64_t)(al - 1u));
            emit(c, ad);

            MVReg asz = new_gp(c);
            MInst an = minst_make(MI_AVR_ANDI, 2u, loc);
            an.op_count = 3u; an.ops[0] = mop_vreg_def(asz); an.ops[1] = mop_vreg_use(rsz);
            an.ops[2] = mop_imm((int64_t)(uint16_t)(~(al - 1u)));
            emit(c, an);

            MVReg sp0 = new_gp(c);
            MInst insp = minst_make(MI_AVR_IN_SP, 2u, loc);
            insp.op_count = 1u; insp.ops[0] = mop_vreg_def(sp0);
            emit(c, insp);

            MVReg sp1 = new_gp(c);
            MInst sb = minst_make(MI_AVR_SUB, 2u, loc);
            sb.op_count = 3u; sb.ops[0] = mop_vreg_def(sp1); sb.ops[1] = mop_vreg_use(sp0); sb.ops[2] = mop_vreg_use(asz);
            emit(c, sb);

            MVReg sp2 = sp1;
            if (al > 2u) {
                sp2 = new_gp(c);
                MInst ma = minst_make(MI_AVR_ANDI, 2u, loc);
                ma.op_count = 3u; ma.ops[0] = mop_vreg_def(sp2); ma.ops[1] = mop_vreg_use(sp1);
                ma.ops[2] = mop_imm((int64_t)(uint16_t)(~(al - 1u)));
                emit(c, ma);
            }

            MInst osp = minst_make(MI_AVR_OUT_SP, 2u, loc);
            osp.op_count = 1u; osp.ops[0] = mop_vreg_use(sp2);
            emit(c, osp);
            emit_copy(c, dst, sp2, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MInst ins_sp = minst_make(MI_AVR_IN_SP, 2u, loc);
            ins_sp.op_count = 1u; ins_sp.ops[0] = mop_vreg_def(dst);
            emit(c, ins_sp);
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg spv = mat_op(c, &inst->operands[0], loc);
            MInst osp = minst_make(MI_AVR_OUT_SP, 2u, loc);
            osp.op_count = 1u; osp.ops[0] = mop_vreg_use(spv);
            emit(c, osp);
            return;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int16_t off = (int16_t)eval_imm_u16(&inst->operands[1]);
                if (off == 0) {
                    emit_copy(c, dst, base, loc);
                } else {
                    MInst ai = minst_make(MI_AVR_ADDI, 2u, loc);
                    ai.op_count = 3u;
                    ai.ops[0]   = mop_vreg_def(dst);
                    ai.ops[1]   = mop_vreg_use(base);
                    ai.ops[2]   = mop_imm((int64_t)off);
                    emit(c, ai);
                }
            } else {
                MVReg idx = mat_op(c, &inst->operands[1], loc);
                MInst ad = minst_make(MI_AVR_ADD, 2u, loc);
                ad.op_count = 3u;
                ad.ops[0]   = mop_vreg_def(dst);
                ad.ops[1]   = mop_vreg_use(base);
                ad.ops[2]   = mop_vreg_use(idx);
                emit(c, ad);
            }
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = msp_val_width(inst->ty);
            MInst ld = minst_make(MI_AVR_LD, w, loc);
            ld.aux_width = (w == 2u && inst->align == 1u) ? 1u : w;
            ld.op_count  = 3u;
            ld.ops[0]    = mop_vreg_def(dst);
            ld.ops[1]    = mop_vreg_use(ptr);
            ld.ops[2]    = mop_imm(0);
            emit(c, ld);
            return;
        }

        case PIR_OP_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = msp_val_width(inst->ty);
            MInst st = minst_make(MI_AVR_ST, w, loc);
            st.aux_width = (w == 2u && inst->align == 1u) ? 1u : w;
            st.op_count  = 3u;
            st.ops[0]    = mop_vreg_use(val);
            st.ops[1]    = mop_vreg_use(ptr);
            st.ops[2]    = mop_imm(0);
            emit(c, st);
            return;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = msp_val_width(inst->ty);
            MInst ld = minst_make(MI_AVR_ATOMIC_LD, w, loc);
            ld.op_count = 2u; ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_vreg_use(ptr);
            emit(c, ld);
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = msp_val_width(inst->ty);
            MInst st = minst_make(MI_AVR_ATOMIC_ST, w, loc);
            st.op_count = 2u; st.ops[0] = mop_vreg_use(val); st.ops[1] = mop_vreg_use(ptr);
            emit(c, st);
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            uint8_t w = msp_val_width(inst->ty);
            MInst rmw = minst_make(MI_AVR_ATOMIC_RMW, w, loc);
            rmw.aux_id   = (uint32_t)inst->rmw_op;
            rmw.op_count = 3u;
            rmw.ops[0]   = mop_vreg_def_ec(dst);
            rmw.ops[1]   = mop_vreg_use(ptr);
            rmw.ops[2]   = mop_vreg_use(val);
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
            MVReg lhs   = (trap_s || trap_u) ? mat_ext16(c, &inst->operands[0], w, trap_s, loc)
                                             : mat_op(c, &inst->operands[0], loc);
            MVReg rhs   = (trap_s || trap_u) ? mat_ext16(c, &inst->operands[1], w, trap_s, loc)
                                             : mat_op(c, &inst->operands[1], loc);
            MInst al = minst_make(is_sub ? MI_AVR_SUB : MI_AVR_ADD, 2u, loc);
            al.op_count = 3u;
            al.ops[0] = mop_vreg_def(dst); al.ops[1] = mop_vreg_use(lhs); al.ops[2] = mop_vreg_use(rhs);
            emit(c, al);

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
                    MVReg t1 = new_gp(c), t2 = new_gp(c), ov = new_gp(c), z = new_gp(c);
                    MInst x1 = minst_make(MI_AVR_XOR, 2u, loc);
                    x1.op_count = 3u; x1.ops[0] = mop_vreg_def(t1);
                    x1.ops[1] = mop_vreg_use(dst); x1.ops[2] = mop_vreg_use(lhs);
                    emit(c, x1);
                    MInst x2 = minst_make(MI_AVR_XOR, 2u, loc);
                    x2.op_count = 3u; x2.ops[0] = mop_vreg_def(t2);
                    x2.ops[1] = mop_vreg_use(is_sub ? lhs : dst); x2.ops[2] = mop_vreg_use(rhs);
                    emit(c, x2);
                    MInst an = minst_make(MI_AVR_AND, 2u, loc);
                    an.op_count = 3u; an.ops[0] = mop_vreg_def(ov);
                    an.ops[1] = mop_vreg_use(t1); an.ops[2] = mop_vreg_use(t2);
                    emit(c, an);
                    emit_li(c, z, 0u, loc);
                    emit_trap_if_cmp(c, ov, z, MCOND_LT, loc);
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
                /* 16x16->32 widening multiply via MI_AVR_MUL_WIDE to check overflow. */
                MVReg dhi = new_gp(c);
                MInst mw = minst_make(MI_AVR_MUL_WIDE, 2u, loc);
                mw.is_signed = trap_s;
                mw.op_count  = 4u;
                mw.ops[0]    = mop_vreg_def_ec(dst);
                mw.ops[1]    = mop_vreg_def_ec(dhi);
                mw.ops[2]    = mop_vreg_use(lhs);
                mw.ops[3]    = mop_vreg_use(rhs);
                emit(c, mw);
                if (trap_u) {
                    emit_trap_if_nz(c, dhi, loc);
                } else {
                    MVReg sgn = new_gp(c);
                    MInst sh = minst_make(MI_AVR_SARI, 2u, loc);
                    sh.op_count = 3u; sh.ops[0] = mop_vreg_def(sgn);
                    sh.ops[1] = mop_vreg_use(dst); sh.ops[2] = mop_imm(15);
                    emit(c, sh);
                    emit_trap_if_cmp(c, dhi, sgn, MCOND_NE, loc);
                }
                return;
            }
            MInst ml = minst_make(MI_AVR_MUL, 2u, loc);
            ml.op_count = 3u;
            ml.ops[0] = mop_vreg_def_ec(dst); ml.ops[1] = mop_vreg_use(lhs); ml.ops[2] = mop_vreg_use(rhs);
            emit(c, ml);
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
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                MOpcode op = (inst->op == PIR_OP_AND) ? MI_AVR_ANDI
                           : (inst->op == PIR_OP_OR)  ? MI_AVR_ORI : MI_AVR_XORI;
                MInst al = minst_make(op, 2u, loc);
                al.op_count = 3u;
                al.ops[0] = mop_vreg_def(dst);
                al.ops[1] = mop_vreg_use(lhs);
                al.ops[2] = mop_imm((int64_t)eval_imm_u16(&inst->operands[1]));
                emit(c, al);
            } else {
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MOpcode op = (inst->op == PIR_OP_AND) ? MI_AVR_AND
                           : (inst->op == PIR_OP_OR)  ? MI_AVR_OR : MI_AVR_XOR;
                MInst al = minst_make(op, 2u, loc);
                al.op_count = 3u;
                al.ops[0] = mop_vreg_def(dst);
                al.ops[1] = mop_vreg_use(lhs);
                al.ops[2] = mop_vreg_use(rhs);
                emit(c, al);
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
            MVReg amt   = mat_ext16(c, &inst->operands[1], w, false, loc);
            if (trap_s) {
                MVReg lim = new_gp(c);
                emit_li(c, lim, bw, loc);
                emit_trap_if_cmp(c, amt, lim, MCOND_CS, loc);
            }
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint16_t s = eval_imm_u16(&inst->operands[1]) & (bw - 1u);
                if (s == 0u) {
                    emit_copy(c, dst, lhs, loc);
                } else {
                    MOpcode op = (inst->op == PIR_OP_SHL) ? MI_AVR_SHLI
                               : (inst->op == PIR_OP_SHR) ? MI_AVR_SHRI : MI_AVR_SARI;
                    MInst sh = minst_make(op, 2u, loc);
                    sh.op_count = 3u;
                    sh.ops[0] = mop_vreg_def(dst); sh.ops[1] = mop_vreg_use(lhs); sh.ops[2] = mop_imm((int64_t)s);
                    emit(c, sh);
                }
            } else {
                MVReg sm = new_gp(c);
                MInst an = minst_make(MI_AVR_ANDI, 2u, loc);
                an.op_count = 3u; an.ops[0] = mop_vreg_def(sm); an.ops[1] = mop_vreg_use(amt);
                an.ops[2] = mop_imm((int64_t)(bw - 1u));
                emit(c, an);
                MOpcode op = (inst->op == PIR_OP_SHL) ? MI_AVR_SHL
                           : (inst->op == PIR_OP_SHR) ? MI_AVR_SHR : MI_AVR_SAR;
                MInst sh = minst_make(op, 2u, loc);
                sh.op_count = 3u;
                sh.ops[0] = mop_vreg_def_ec(dst); sh.ops[1] = mop_vreg_use(lhs); sh.ops[2] = mop_vreg_use(sm);
                emit(c, sh);
            }
            return;
        }

        case PIR_OP_ZEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = msp_val_width(inst->operands[0].type);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (sw == 1u) emit_zext8(c, dst, src, loc);
            else          emit_copy(c, dst, src, loc);
            return;
        }

        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = msp_val_width(inst->operands[0].type);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (sw == 1u) emit_sext8(c, dst, src, loc);
            else          emit_copy(c, dst, src, loc);
            return;
        }

        case PIR_OP_TRUNC:
        case PIR_OP_BITCAST:
        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, loc);
            return;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = msp_val_width(inst->operands[0].type);
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            MVReg lhs = mat_ext16(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext16(c, &inst->operands[1], w, is_s, loc);
            MCond cc = (inst->op == PIR_OP_CMP_EQ)   ? MCOND_EQ
                     : (inst->op == PIR_OP_CMP_NE)   ? MCOND_NE
                     : (inst->op == PIR_OP_CMP_LT_S) ? MCOND_LT
                     : (inst->op == PIR_OP_CMP_LE_S) ? MCOND_LE
                     : (inst->op == PIR_OP_CMP_GT_S) ? MCOND_GT
                     : (inst->op == PIR_OP_CMP_GE_S) ? MCOND_GE
                     : (inst->op == PIR_OP_CMP_LT_U) ? MCOND_CC
                     : (inst->op == PIR_OP_CMP_LE_U) ? MCOND_LS
                     : (inst->op == PIR_OP_CMP_GT_U) ? MCOND_HI : MCOND_CS;
            MInst cm = minst_make(MI_AVR_CMP_SET, 2u, loc);
            cm.op_count = 4u;
            cm.ops[0] = mop_vreg_def_ec(dst);
            cm.ops[1] = mop_vreg_use(lhs);
            cm.ops[2] = mop_vreg_use(rhs);
            cm.ops[3] = mop_cond(cc);
            emit(c, cm);
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg cond = mat_ext16(c, &inst->operands[0], 1u, false, loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            MInst sl = minst_make(MI_AVR_SELECT, 2u, loc);
            sl.op_count = 4u;
            sl.ops[0] = mop_vreg_def_ec(dst);
            sl.ops[1] = mop_vreg_use(cond);
            sl.ops[2] = mop_vreg_use(tv);
            sl.ops[3] = mop_vreg_use(fv);
            emit(c, sl);
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            MInst va = minst_make(MI_VA_START, 2u, loc);
            va.op_count = 1u; va.ops[0] = mop_vreg_use(ap);
            emit(c, va);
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
            MInst j = minst_make(MI_AVR_JMP, 2u, loc);
            j.op_count = 1u; j.ops[0] = mop_block(tb);
            emit(c, j);
            mfunc_add_edge(c->mf, c->cur_mblk, tb);
            return;
        }

        case PIR_OP_BR: {
            MVReg cond = mat_ext16(c, &inst->operands[0], 1u, false, loc);
            uint32_t t_mb = c->blk_map[inst->targets[0].target];
            uint32_t f_mb = c->blk_map[inst->targets[1].target];
            bool t_args = (inst->targets[0].arg_count > 0u);
            bool f_args = (inst->targets[1].arg_count > 0u);
            uint32_t t_tr = t_args ? mfunc_new_block(c->mf, NULL) : t_mb;
            uint32_t f_tr = f_args ? mfunc_new_block(c->mf, NULL) : f_mb;

            MInst br = minst_make(MI_AVR_BR_NZ, 2u, loc);
            br.op_count = 2u; br.ops[0] = mop_vreg_use(cond); br.ops[1] = mop_block(t_tr);
            emit(c, br);
            MInst jf = minst_make(MI_AVR_JMP, 2u, loc);
            jf.op_count = 1u; jf.ops[0] = mop_block(f_tr);
            emit(c, jf);
            mfunc_add_edge(c->mf, c->cur_mblk, t_tr);
            mfunc_add_edge(c->mf, c->cur_mblk, f_tr);

            if (t_args) {
                c->cur_mblk = t_tr;
                emit_branch_pcopy(c, &inst->targets[0], loc);
                MInst jt = minst_make(MI_AVR_JMP, 2u, loc);
                jt.op_count = 1u; jt.ops[0] = mop_block(t_mb);
                emit(c, jt);
                mfunc_add_edge(c->mf, t_tr, t_mb);
            }
            if (f_args) {
                c->cur_mblk = f_tr;
                emit_branch_pcopy(c, &inst->targets[1], loc);
                MInst j2 = minst_make(MI_AVR_JMP, 2u, loc);
                j2.op_count = 1u; j2.ops[0] = mop_block(f_mb);
                emit(c, j2);
                mfunc_add_edge(c->mf, f_tr, f_mb);
            }
            return;
        }

        case PIR_OP_SWITCH: {
            uint8_t w = msp_val_width(inst->ty);
            MVReg val = mat_ext16(c, &inst->operands[0], w, false, loc);
            uint32_t def_mb = c->blk_map[inst->targets[0].target];
            uint32_t ncases = inst->switch_case_count;

            if (ncases >= 4u) {
                uint16_t min_v = 0xFFFFu, max_v = 0u;
                bool ok_tbl = true;
                for (uint32_t k = 0u; k < ncases; ++k) {
                    if (inst->switch_cases[k].is_negative ||
                        inst->switch_cases[k].target.arg_count > 0u) {
                        ok_tbl = false;
                        break;
                    }
                    uint16_t cv = (uint16_t)(inst->switch_cases[k].case_lo & 0xFFFFu);
                    if (cv < min_v) min_v = cv;
                    if (cv > max_v) max_v = cv;
                }
                if (inst->targets[0].arg_count > 0u) ok_tbl = false;
                uint32_t span = ok_tbl ? ((uint32_t)max_v - (uint32_t)min_v + 1u) : 0u;
                if (ok_tbl && span >= 4u && span <= 256u && span <= ncases * 2u) {
                    uint32_t *targs = (uint32_t *)malloc(span * sizeof(uint32_t));
                    if (!targs) abort();
                    for (uint32_t s = 0u; s < span; ++s) targs[s] = def_mb;
                    for (uint32_t k = 0u; k < ncases; ++k) {
                        uint32_t idx = (uint32_t)(inst->switch_cases[k].case_lo & 0xFFFFu) - (uint32_t)min_v;
                        targs[idx] = c->blk_map[inst->switch_cases[k].target.target];
                    }
                    MVReg idx_v = val;
                    if (min_v != 0u) {
                        idx_v = new_gp(c);
                        MInst sb = minst_make(MI_AVR_ADDI, 2u, loc);
                        sb.op_count = 3u;
                        sb.ops[0] = mop_vreg_def(idx_v);
                        sb.ops[1] = mop_vreg_use(val);
                        sb.ops[2] = mop_imm(-(int64_t)min_v);
                        emit(c, sb);
                    }
                    uint32_t jtid = mfunc_add_jtable(c->mf, (int64_t)min_v, span, targs, def_mb);
                    free(targs);
                    MInst sw = minst_make(MI_AVR_SWITCH_TBL, 2u, loc);
                    sw.op_count = 2u; sw.ops[0] = mop_vreg_use(idx_v); sw.ops[1] = mop_jtable(jtid);
                    emit(c, sw);
                    mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                    for (uint32_t k = 0u; k < ncases; ++k) {
                        mfunc_add_edge(c->mf, c->cur_mblk, c->blk_map[inst->switch_cases[k].target.target]);
                    }
                    return;
                }
            }

            uint32_t orig_mb = c->cur_mblk;
            for (uint32_t k = 0u; k < ncases; ++k) {
                uint16_t cv = (uint16_t)((inst->switch_cases[k].is_negative
                                          ? (UINT64_C(0) - inst->switch_cases[k].case_lo)
                                          : inst->switch_cases[k].case_lo) & 0xFFFFu);
                if (w == 1u) cv &= 0xFFu;
                uint32_t t_mb = c->blk_map[inst->switch_cases[k].target.target];
                uint32_t dest = t_mb;
                if (inst->switch_cases[k].target.arg_count > 0u) {
                    dest = mfunc_new_block(c->mf, NULL);
                    c->cur_mblk = dest;
                    emit_branch_pcopy(c, &inst->switch_cases[k].target, loc);
                    MInst jt = minst_make(MI_AVR_JMP, 2u, loc);
                    jt.op_count = 1u; jt.ops[0] = mop_block(t_mb);
                    emit(c, jt);
                    mfunc_add_edge(c->mf, dest, t_mb);
                    c->cur_mblk = orig_mb;
                }
                MVReg kv = new_gp(c);
                emit_li(c, kv, cv, loc);
                MInst bc = minst_make(MI_AVR_BR_CMP, 2u, loc);
                bc.op_count = 4u;
                bc.ops[0] = mop_vreg_use(val); bc.ops[1] = mop_vreg_use(kv);
                bc.ops[2] = mop_cond(MCOND_EQ); bc.ops[3] = mop_block(dest);
                emit(c, bc);
                mfunc_add_edge(c->mf, orig_mb, dest);
            }
            emit_branch_pcopy(c, &inst->targets[0], loc);
            MInst jd = minst_make(MI_AVR_JMP, 2u, loc);
            jd.op_count = 1u; jd.ops[0] = mop_block(def_mb);
            emit(c, jd);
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
                    MInst ld = minst_make(MI_AVR_LD, rw, loc);
                    ld.aux_width = rw;
                    ld.op_count  = 3u;
                    ld.ops[0]    = mop_vreg_def(lvs[k]);
                    ld.ops[1]    = mop_vreg_use(c->multi_ret_vreg);
                    ld.ops[2]    = mop_imm((int64_t)off);
                    emit(c, ld);
                    off += rw;
                }
                for (uint32_t k = 0u; k < rc; ++k) {
                    MInst cp = minst_make(MI_COPY, 2u, loc);
                    cp.op_count = 2u;
                    cp.ops[0]   = mop_preg_def(MSP_ARG_REGS[k]);
                    cp.ops[1]   = mop_vreg_use(lvs[k]);
                    emit(c, cp);
                }
            } else if (inst->operand_count > 0u) {
                MVReg rv = mat_op(c, &inst->operands[0], loc);
                MInst cp = minst_make(MI_COPY, 2u, loc);
                cp.op_count = 2u;
                cp.ops[0]   = mop_preg_def(MSP_R12);
                cp.ops[1]   = mop_vreg_use(rv);
                emit(c, cp);
            }
            emit(c, minst_make(MI_AVR_RET, 2u, loc));
            return;
        }

        case PIR_OP_TRAP:
            emit(c, minst_make(MI_AVR_TRAP, 2u, loc));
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
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "MSP430 isel: unlowered opcode %u in @%s",
                           (unsigned)inst->op, c->fn->name);
            c->ok = false;
            return;
    }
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
    ctx.val_vreg    = nv ? (MVReg *)malloc(nv * sizeof(MVReg)) : NULL;
    ctx.alloca_slot = nv ? (uint32_t *)malloc(nv * sizeof(uint32_t)) : NULL;
    ctx.blk_map     = nb ? (uint32_t *)malloc(nb * sizeof(uint32_t)) : NULL;
    if ((nv && (!ctx.val_vreg || !ctx.alloca_slot)) || (nb && !ctx.blk_map)) abort();

    for (uint32_t v = 0u; v < nv; ++v) {
        ctx.val_vreg[v]    = new_gp(&ctx);
        ctx.alloca_slot[v] = UINT32_MAX;
    }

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

    for (uint32_t b = 0u; b < nb; ++b) {
        ctx.blk_map[b] = mfunc_new_block(out_mf, fn->blocks.data[b].label);
    }

    /* Emit incoming parameter loads at entry block 0. */
    ctx.cur_mblk = ctx.blk_map[0];
    bool is_multi_ret = (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    uint32_t first_p = is_multi_ret ? 1u : 0u;
    if (is_multi_ret && fn->param_count > 0u) {
        uint32_t sz = fn->cabi_ret.agg_size ? (uint32_t)((fn->cabi_ret.agg_size + 1u) & ~(uint64_t)1u) : 4u;
        uint32_t sid = mfunc_add_slot(out_mf, sz, 2u, false);
        ctx.multi_ret_vreg = ctx.val_vreg[fn->params[0].val_id];
        MInst fa = minst_make(MI_FRAME_ADDR, 2u, 0u);
        fa.op_count = 2u; fa.ops[0] = mop_vreg_def(ctx.multi_ret_vreg); fa.ops[1] = mop_slot(sid);
        emit(&ctx, fa);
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
            MInst cp = minst_make(MI_COPY, 2u, 0u);
            cp.op_count = 2u; cp.ops[0] = mop_vreg_def(dst); cp.ops[1] = mop_preg_use(p_regs[i]);
            emit(&ctx, cp);
        } else if (byval_sz[i] > 0u) {
            MInst ia = minst_make(MI_INARG_ADDR, 2u, 0u);
            ia.op_count = 2u; ia.ops[0] = mop_vreg_def(dst); ia.ops[1] = mop_imm(p_offs[i]);
            emit(&ctx, ia);
        } else {
            MInst ld = minst_make(MI_LOAD_INARG, 2u, 0u);
            ld.op_count = 2u; ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_imm(p_offs[i]);
            emit(&ctx, ld);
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
            isel_inst(&ctx, &fn->insts.data[pb->insts.data[j]]);
        }
    }

    free(ctx.val_vreg);
    free(ctx.alloca_slot);
    free(ctx.blk_map);
    return ctx.ok;
}
