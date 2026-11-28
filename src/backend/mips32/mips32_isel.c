/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * MIPS 32-bit (MIPS32r2 BE/LE, O32 ABI) Instruction Selection (LIR -> MIR).
 *
 * Reuses MI_RV32_* opcodes with MIPS_GP / MIPS_FP physical registers.
 * Supports both Big-Endian (mips-unknown-elf) and Little-Endian (mipsel-unknown-elf).
 */

#include "backend/backend.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "lower/lower.h"
#include "opt/opt.h"

static MRegClass mips32_rclass(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR &&
        (ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64)) {
        return MREG_CLASS_FP;
    }
    return MREG_CLASS_GP;
}

static uint8_t mips32_vreg_bytes(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_F64) {
        return 8u;
    }
    return 4u;
}

static uint8_t mips32_mem_bytes(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_I32:
            case PIR_SCALAR_F32:
            case PIR_SCALAR_PTR: return 4u;
            case PIR_SCALAR_F64: return 8u;
            case PIR_SCALAR_VOID:
            case PIR_SCALAR_I64:
            case PIR_SCALAR_I128:
            case PIR_SCALAR_VALIST: return 0u;
        }
    }
    return 4u;
}

static uint32_t eval_imm_u32(const PirOperand *op) {
    uint64_t v = op->u.imm_int.lo;
    if (op->u.imm_int.is_negative) {
        v = UINT64_C(0) - v;
    }
    return (uint32_t)(v & 0xFFFFFFFFu);
}

static uint64_t align_up_u64(uint64_t v, uint64_t al) {
    return (v + al - 1u) & ~(al - 1u);
}

static bool fits_simm16(int64_t v) {
    return v >= -32768 && v <= 32767;
}

static bool fits_uimm16(uint32_t v) {
    return v <= 65535u;
}

typedef struct {
    const PirModule     *mod;
    const PirFunction   *fn;
    const PirTargetSpec *target;
    MFunc               *mf;
    PirDiag             *diag;

    MVReg               *val_vreg;
    uint32_t            *pir_to_mblk;
    uint32_t             cur_mblk;
    uint32_t             multi_ret_slot;
    uint32_t             f64_xfer_slot;
    MVReg                sret_vreg;
} Mips32ISelCtx;

static MBlock *cur_blk(Mips32ISelCtx *c) {
    return &c->mf->blocks.data[c->cur_mblk];
}

static void emit(Mips32ISelCtx *c, MInst ins) {
    mblock_push(cur_blk(c), ins);
}

static MVReg new_gp(Mips32ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 4u);
}

static MVReg new_fp(Mips32ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes);
}

static MVReg new_vreg_for_type(Mips32ISelCtx *c, PirType ty) {
    return mfunc_new_vreg(c->mf, mips32_rclass(ty), mips32_vreg_bytes(ty));
}

static uint32_t get_f64_xfer_slot(Mips32ISelCtx *c) {
    if (c->f64_xfer_slot == UINT32_MAX) {
        c->f64_xfer_slot = mfunc_add_slot(c->mf, 8u, 8u, false);
    }
    return c->f64_xfer_slot;
}

static void emit_copy(Mips32ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    MInst cp = minst_make(MI_COPY, w, loc);
    cp.op_count = 2u; cp.ops[0] = mop_vreg_def(dst); cp.ops[1] = mop_vreg_use(src);
    emit(c, cp);
}

static void emit_li(Mips32ISelCtx *c, MVReg dst, int32_t val, uint32_t loc) {
    MInst li = minst_make(MI_RV32_LI, 4u, loc);
    li.op_count = 2u; li.ops[0] = mop_vreg_def(dst); li.ops[1] = mop_imm((int64_t)val);
    emit(c, li);
}

static void emit_imm_fp(Mips32ISelCtx *c, MVReg dst, uint64_t bits, uint8_t width, uint32_t loc) {
    if (width == 4u) {
        MVReg gp = new_gp(c);
        emit_li(c, gp, (int32_t)(uint32_t)(bits & 0xFFFFFFFFu), loc);
        MInst mv = minst_make(MI_RV32_FMV_W_X, 4u, loc);
        mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_vreg_use(gp);
        emit(c, mv);
    } else {
        MInst lf = minst_make(MI_RV32_LOAD_IMM_F64, 8u, loc);
        lf.op_count = 2u; lf.ops[0] = mop_vreg_def(dst); lf.ops[1] = mop_imm((int64_t)bits);
        emit(c, lf);
    }
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls, bool *out_use_got) {
    *out_is_func = false;
    *out_is_tls  = false;
    *out_use_got = false;
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        if (strcmp(g->name, name) == 0) {
            *out_is_tls  = (g->seg == PIR_GSEG_TLS);
            *out_use_got = (g->linkage == PIR_LINK_EXTERN || g->linkage == PIR_LINK_WEAK);
            return;
        }
    }
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        const PirFunction *f = &mod->funcs.data[i];
        if (strcmp(f->name, name) == 0) {
            *out_is_func = true;
            *out_use_got = (f->linkage == PIR_LINK_EXTERN || f->linkage == PIR_LINK_WEAK);
            return;
        }
    }
    *out_use_got = true;
}

static void emit_sym_addr(Mips32ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false, use_got = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls, &use_got);

    MVReg base = (offset != 0) ? new_gp(c) : dst;
    MInst a = minst_make(is_tls ? MI_RV32_TLS_ADDR : MI_RV32_SYM_ADDR, 4u, loc);
    a.op_count = 2u;
    a.ops[0]   = mop_vreg_def(base);
    a.ops[1]   = mop_sym(name, 0, is_func, is_tls, use_got);
    emit(c, a);

    if (offset != 0) {
        int32_t off32 = (int32_t)offset;
        if (fits_simm16(off32)) {
            MInst ad = minst_make(MI_RV32_ADDI, 4u, loc);
            ad.op_count = 3u; ad.ops[0] = mop_vreg_def(dst); ad.ops[1] = mop_vreg_use(base);
            ad.ops[2] = mop_imm(off32);
            emit(c, ad);
        } else {
            MVReg off_r = new_gp(c);
            emit_li(c, off_r, off32, loc);
            MInst ad = minst_make(MI_RV32_ADD, 4u, loc);
            ad.op_count = 3u; ad.ops[0] = mop_vreg_def(dst); ad.ops[1] = mop_vreg_use(base);
            ad.ops[2] = mop_vreg_use(off_r);
            emit(c, ad);
        }
    }
}

static MVReg mat_op(Mips32ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, (int32_t)eval_imm_u32(op), loc);
            return r;
        }
        case PIR_OPER_IMM_FLOAT: {
            uint8_t w = mips32_vreg_bytes(op->type);
            MVReg fp = new_fp(c, w);
            emit_imm_fp(c, fp, op->u.imm_float.bits, w, loc);
            return fp;
        }
        case PIR_OPER_SYM: {
            MVReg r = new_gp(c);
            emit_sym_addr(c, r, op->u.sym.name, op->u.sym.offset, loc);
            return r;
        }
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            abort();
    }
    abort();
}

static MVReg emit_sext_sub(Mips32ISelCtx *c, MVReg src, uint8_t bits, uint32_t loc) {
    uint8_t sh = (uint8_t)(32u - bits);
    MVReg t = new_gp(c);
    MInst s1 = minst_make(MI_RV32_SLLI, 4u, loc);
    s1.op_count = 3u; s1.ops[0] = mop_vreg_def(t); s1.ops[1] = mop_vreg_use(src); s1.ops[2] = mop_imm(sh);
    emit(c, s1);
    MVReg r = new_gp(c);
    MInst s2 = minst_make(MI_RV32_SRAI, 4u, loc);
    s2.op_count = 3u; s2.ops[0] = mop_vreg_def(r); s2.ops[1] = mop_vreg_use(t); s2.ops[2] = mop_imm(sh);
    emit(c, s2);
    return r;
}

static MVReg emit_zext_sub(Mips32ISelCtx *c, MVReg src, uint8_t bits, uint32_t loc) {
    MVReg r = new_gp(c);
    MInst a = minst_make(MI_RV32_ANDI, 4u, loc);
    a.op_count = 3u; a.ops[0] = mop_vreg_def(r); a.ops[1] = mop_vreg_use(src);
    a.ops[2] = mop_imm(bits == 8u ? 0xFF : 0xFFFF);
    emit(c, a);
    return r;
}

static MVReg normalize_int(Mips32ISelCtx *c, MVReg src, PirType ty, bool is_signed, uint32_t loc) {
    if (ty.kind != PIR_TYPE_SCALAR) return src;
    if (ty.u.scalar == PIR_SCALAR_I8) {
        return is_signed ? emit_sext_sub(c, src, 8u, loc) : emit_zext_sub(c, src, 8u, loc);
    }
    if (ty.u.scalar == PIR_SCALAR_I16) {
        return is_signed ? emit_sext_sub(c, src, 16u, loc) : emit_zext_sub(c, src, 16u, loc);
    }
    return src;
}

static void emit_bcc_trap(Mips32ISelCtx *c, MCond cond, MVReg rs1, MVReg rs2, uint32_t loc) {
    uint32_t trap_blk = mfunc_new_block(c->mf, "trap");
    uint32_t ok_blk   = mfunc_new_block(c->mf, "ok");

    MInst br = minst_make(MI_RV32_BCC, 4u, loc);
    br.op_count = 4u;
    br.ops[0] = mop_cond(cond);
    br.ops[1] = mop_vreg_use(rs1);
    br.ops[2] = (rs2 == MVREG_NONE) ? mop_preg_use(MIPS_ZERO) : mop_vreg_use(rs2);
    br.ops[3] = mop_block(trap_blk);
    emit(c, br);

    MInst j_ok = minst_make(MI_RV32_J, 4u, loc);
    j_ok.op_count = 1u; j_ok.ops[0] = mop_block(ok_blk);
    emit(c, j_ok);

    mfunc_add_edge(c->mf, c->cur_mblk, trap_blk);
    mfunc_add_edge(c->mf, c->cur_mblk, ok_blk);

    MInst tr = minst_make(MI_RV32_UNIMP, 4u, loc);
    mblock_push(&c->mf->blocks.data[trap_blk], tr);

    c->cur_mblk = ok_blk;
}

static void emit_copy_bytes_mem(Mips32ISelCtx *c, MVReg dst_base, uint64_t dst_off,
                                MVReg src_base, uint64_t src_off, uint64_t nbytes, uint32_t loc) {
    for (uint64_t bi = 0u; bi < nbytes; ++bi) {
        MVReg b = new_gp(c);
        MInst lb = minst_make(MI_RV32_LD, 1u, loc);
        lb.is_signed = false;
        lb.op_count = 3u; lb.ops[0] = mop_vreg_def(b);
        lb.ops[1] = mop_vreg_use(src_base); lb.ops[2] = mop_imm((int64_t)(src_off + bi));
        emit(c, lb);
        MInst sb = minst_make(MI_RV32_ST, 1u, loc);
        sb.op_count = 3u; sb.ops[0] = mop_vreg_use(b);
        sb.ops[1] = mop_vreg_use(dst_base); sb.ops[2] = mop_imm((int64_t)(dst_off + bi));
        emit(c, sb);
    }
}

static void emit_branch_pcopy(Mips32ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    if (bt->arg_count == 0u) return;
    const PirBlock *dst_blk = &c->fn->blocks.data[bt->target];
    uint32_t n = bt->arg_count;
    MPCopyEntry *entries = (MPCopyEntry *)calloc(n, sizeof(MPCopyEntry));
    if (!entries) abort();

    uint32_t count = 0u;
    for (uint32_t k = 0u; k < n; ++k) {
        PirValueId dv = dst_blk->params.data[k];
        MVReg dst_r   = c->val_vreg[dv];
        PirType dty   = c->fn->values.data[dv].type;
        const PirOperand *src = &bt->args[k];

        MPCopyEntry *e = &entries[count++];
        e->dst       = dst_r;
        e->rclass    = mips32_rclass(dty);
        e->byte_size = mips32_vreg_bytes(dty);

        if (src->kind == PIR_OPER_VAL) {
            e->src_is_imm = false;
            e->src        = c->val_vreg[src->u.val];
        } else if (src->kind == PIR_OPER_IMM_INT) {
            e->src_is_imm = true;
            e->imm_bits   = eval_imm_u32(src);
        } else if (src->kind == PIR_OPER_IMM_FLOAT) {
            e->src_is_imm = true;
            e->imm_bits   = src->u.imm_float.bits;
        } else if (src->kind == PIR_OPER_SYM) {
            MVReg tmp = new_gp(c);
            emit_sym_addr(c, tmp, src->u.sym.name, src->u.sym.offset, loc);
            e->src_is_imm = false;
            e->src        = tmp;
        }
    }

    uint32_t pc_id = mfunc_add_pcopy(c->mf, entries, count);
    free(entries);

    MInst pc = minst_make(MI_PCOPY, 4u, loc);
    pc.aux_id = pc_id;
    emit(c, pc);
}

static uint32_t resolve_edge_target(Mips32ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    uint32_t dst_b = c->pir_to_mblk[bt->target];
    if (bt->arg_count == 0u) return dst_b;
    uint32_t saved_blk = c->cur_mblk;
    uint32_t edge_blk  = mfunc_new_block(c->mf, "edge");
    c->cur_mblk = edge_blk;
    emit_branch_pcopy(c, bt, loc);
    MInst j = minst_make(MI_RV32_J, 4u, loc);
    j.op_count = 1u; j.ops[0] = mop_block(dst_b);
    emit(c, j);
    mfunc_add_edge(c->mf, edge_blk, dst_b);
    c->cur_mblk = saved_blk;
    return edge_blk;
}

static bool try_isel_pure_math_call(Mips32ISelCtx *c, const PirInst *inst, uint32_t loc) {
    if (!pir_inst_is_pure_math_call(c->mod, c->fn, inst)) return false;
    const char *cn = inst->operands[0].u.sym.name;
    MVReg dst = c->val_vreg[inst->results[0]];
    MVReg src = mat_op(c, &inst->operands[1], loc);
    uint8_t w = (strcmp(cn, "sqrtf") == 0 || strcmp(cn, "fabsf") == 0) ? 4u : 8u;
    MOpcode op = (strcmp(cn, "sqrt") == 0 || strcmp(cn, "sqrtf") == 0)
                 ? MI_RV32_FSQRT : MI_RV32_FABS;
    MInst mi = minst_make(op, w, loc);
    mi.op_count = 2u; mi.ops[0] = mop_vreg_def(dst); mi.ops[1] = mop_vreg_use(src);
    emit(c, mi);
    return true;
}

static void emit_f64_to_gp_pair(Mips32ISelCtx *c, MVReg fval, MVReg *out_w0, MVReg *out_w1, uint32_t loc) {
    uint32_t sl = get_f64_xfer_slot(c);
    MInst st = minst_make(MI_STORE_SLOT, 8u, loc);
    st.op_count = 2u; st.ops[0] = mop_vreg_use(fval); st.ops[1] = mop_slot(sl);
    emit(c, st);
    MVReg addr = new_gp(c);
    MInst fa = minst_make(MI_FRAME_ADDR, 4u, loc);
    fa.op_count = 3u; fa.ops[0] = mop_vreg_def(addr); fa.ops[1] = mop_slot(sl); fa.ops[2] = mop_imm(0);
    emit(c, fa);
    *out_w0 = new_gp(c);
    *out_w1 = new_gp(c);
    MInst l0 = minst_make(MI_RV32_LD, 4u, loc);
    l0.op_count = 3u; l0.ops[0] = mop_vreg_def(*out_w0); l0.ops[1] = mop_vreg_use(addr); l0.ops[2] = mop_imm(0);
    emit(c, l0);
    MInst l1 = minst_make(MI_RV32_LD, 4u, loc);
    l1.op_count = 3u; l1.ops[0] = mop_vreg_def(*out_w1); l1.ops[1] = mop_vreg_use(addr); l1.ops[2] = mop_imm(4);
    emit(c, l1);
}

static void emit_multi_ret_offsets(Mips32ISelCtx *c, const PirCabiRetInfo *cr, uint64_t out_offs[4]) {
    uint64_t cur_off = 0u;
    for (uint32_t k = 0u; k < cr->reg_count && k < 4u; ++k) {
        if (cr->has_reg_offsets) {
            out_offs[k] = cr->reg_offsets[k];
        } else {
            PirTypeLayout rly = pir_type_layout(c->mod, c->target, cr->regs[k]);
            cur_off = align_up_u64(cur_off, rly.align);
            out_offs[k] = cur_off;
            cur_off += rly.size;
        }
    }
}

/* Load an unaligned 32-bit word of `nbytes` (1..4) from `base + off`, zero-padded in trailing bytes. */
static MVReg load_byval_word(Mips32ISelCtx *c, MVReg base, uint64_t off, uint64_t rem,
                             uint32_t base_align, uint32_t loc) {
    if (rem >= 4u && base_align >= 4u && (off % 4u) == 0u && fits_simm16((int64_t)off)) {
        MVReg w = new_gp(c);
        MInst ld = minst_make(MI_RV32_LD, 4u, loc);
        ld.op_count = 3u; ld.ops[0] = mop_vreg_def(w);
        ld.ops[1] = mop_vreg_use(base); ld.ops[2] = mop_imm((int64_t)off);
        emit(c, ld);
        return w;
    }
    uint64_t nb = rem < 4u ? rem : 4u;
    MVReg acc = new_gp(c);
    emit_li(c, acc, 0, loc);
    for (uint64_t bi = 0u; bi < nb; ++bi) {
        MVReg ptr = base;
        int64_t boff = (int64_t)(off + bi);
        if (!fits_simm16(boff)) {
            MVReg ov = new_gp(c);
            emit_li(c, ov, (int32_t)boff, loc);
            ptr = new_gp(c);
            MInst ad = minst_make(MI_RV32_ADD, 4u, loc);
            ad.op_count = 3u; ad.ops[0] = mop_vreg_def(ptr); ad.ops[1] = mop_vreg_use(base); ad.ops[2] = mop_vreg_use(ov);
            emit(c, ad);
            boff = 0;
        }
        MVReg bv = new_gp(c);
        MInst lb = minst_make(MI_RV32_LD, 1u, loc);
        lb.is_signed = false;
        lb.op_count = 3u; lb.ops[0] = mop_vreg_def(bv);
        lb.ops[1] = mop_vreg_use(ptr); lb.ops[2] = mop_imm(boff);
        emit(c, lb);
        uint32_t sh = c->target->is_big_endian ? (uint32_t)((3u - bi) * 8u) : (uint32_t)(bi * 8u);
        MVReg sv = bv;
        if (sh > 0u) {
            sv = new_gp(c);
            MInst sl = minst_make(MI_RV32_SLLI, 4u, loc);
            sl.op_count = 3u; sl.ops[0] = mop_vreg_def(sv); sl.ops[1] = mop_vreg_use(bv); sl.ops[2] = mop_imm((int64_t)sh);
            emit(c, sl);
        }
        MVReg nxt = new_gp(c);
        MInst orr = minst_make(MI_RV32_OR, 4u, loc);
        orr.op_count = 3u; orr.ops[0] = mop_vreg_def(nxt); orr.ops[1] = mop_vreg_use(acc); orr.ops[2] = mop_vreg_use(sv);
        emit(c, orr);
        acc = nxt;
    }
    return acc;
}

static void isel_call(Mips32ISelCtx *c, const PirInst *inst, uint32_t loc) {
    bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);
    if (!is_ind && try_isel_pure_math_call(c, inst, loc)) {
        return;
    }

    c->mf->has_calls = true;

    PirType ret_ty = inst->ty;
    bool is_variadic = false;
    uint32_t fixed_params = inst->operand_count - 1u;
    const PirParamDecl *callee_params = NULL;
    uint32_t callee_param_count = 0u;
    PirCabiRetInfo cabi_ret;
    memset(&cabi_ret, 0, sizeof(cabi_ret));

    if (is_ind) {
        const PirSigDef *sig = &c->mod->sigs.data[inst->sig_id];
        is_variadic        = sig->is_variadic;
        fixed_params       = sig->param_count;
        callee_params      = sig->params;
        callee_param_count = sig->param_count;
        cabi_ret           = sig->cabi_ret;
    } else {
        const PirFunction *cal = &c->mod->funcs.data[inst->operands[0].u.sym.id];
        is_variadic        = cal->is_variadic;
        fixed_params       = cal->param_count;
        callee_params      = cal->params;
        callee_param_count = cal->param_count;
        cabi_ret           = cal->cabi_ret;
    }

    uint32_t nargs = inst->operand_count - 1u;
    bool has_multi_out = (cabi_ret.kind == PIR_CABI_RET_MULTI_REG) && nargs > 0u;
    MVReg hidden_out_v = MVREG_NONE;
    uint32_t arg_start = 0u;
    if (has_multi_out) {
        hidden_out_v = mat_op(c, &inst->operands[1], loc);
        arg_start = 1u;
    }

    MVReg ind_target_v = MVREG_NONE;
    if (is_ind) {
        ind_target_v = mat_op(c, &inst->operands[0], loc);
    }

    typedef struct {
        MVReg    vreg;
        MVReg    vreg_hi;
        bool     is_f64_gp;
        bool     in_reg;
        bool     is_byval_inline;
        uint64_t byval_size;
        uint32_t byval_align;
        uint32_t byval_start_slot;
        MPReg    preg;
        MPReg    preg_hi;
        uint64_t stk_off;
        uint8_t  width;
        bool     is_fp;
        MVReg   *byval_words;
        uint32_t byval_nwords;
    } CallArgPlan;

    CallArgPlan *plans = nargs ? (CallArgPlan *)calloc(nargs, sizeof(CallArgPlan)) : NULL;
    if (nargs && !plans) abort();

    /* O32: 16-byte mandatory caller argument home area at 0($sp)..12($sp). */
    uint32_t gp_idx    = 0u;
    uint32_t fp_idx    = 0u;
    bool     fp_locked = false;
    uint64_t stk_off   = 16u;

    for (uint32_t i = arg_start; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[1u + i];
        PirType aty = aop->type;
        bool is_va_arg = is_variadic && (i >= fixed_params);
        CallArgPlan *pl = &plans[i];

        if (aop->call_byval_size > 0u) {
            fp_locked = true;
            MVReg src_ptr = mat_op(c, aop, loc);
            uint32_t al = aop->call_byval_align >= 8u ? 8u : 4u;
            uint32_t start_slot = 0u;
            if (gp_idx < 4u) {
                if (al >= 8u && (gp_idx & 1u) != 0u) gp_idx++;
                start_slot = gp_idx;
            } else {
                stk_off = align_up_u64(stk_off, al);
                start_slot = (uint32_t)(stk_off / 4u);
            }
            uint32_t nwords = (uint32_t)((aop->call_byval_size + 3u) / 4u);
            pl->is_byval_inline  = true;
            pl->byval_size       = aop->call_byval_size;
            pl->byval_align      = al;
            pl->byval_start_slot = start_slot;
            pl->byval_nwords     = nwords;
            pl->byval_words      = nwords ? (MVReg *)malloc(nwords * sizeof(MVReg)) : NULL;
            if (nwords && !pl->byval_words) abort();
            for (uint32_t w = 0u; w < nwords; ++w) {
                uint64_t off = (uint64_t)w * 4u;
                uint64_t rem = aop->call_byval_size - off;
                pl->byval_words[w] = load_byval_word(c, src_ptr, off, rem, aop->call_byval_align, loc);
            }
            uint32_t end_slot = start_slot + nwords;
            gp_idx = (end_slot < 4u) ? end_slot : 4u;
            if ((uint64_t)end_slot * 4u > stk_off) {
                stk_off = (uint64_t)end_slot * 4u;
            }
            continue;
        }

        bool promote_f32 = is_va_arg &&
                           aty.kind == PIR_TYPE_SCALAR &&
                           aty.u.scalar == PIR_SCALAR_F32 &&
                           !aop->call_no_f32_promote;

        MVReg v = mat_op(c, aop, loc);
        if (promote_f32) {
            MVReg d = new_fp(c, 8u);
            MInst cv = minst_make(MI_RV32_FCVT_D_S, 8u, loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(d); cv.ops[1] = mop_vreg_use(v);
            emit(c, cv);
            v = d;
            aty = pir_type_scalar(PIR_SCALAR_F64);
        }

        if (aty.kind == PIR_TYPE_SCALAR && aty.u.scalar == PIR_SCALAR_F32) {
            pl->width = 4u;
            pl->is_fp = true;
            pl->vreg  = v;
            if (!is_va_arg && !fp_locked && fp_idx < 2u) {
                pl->in_reg = true;
                pl->preg   = MIPS_FP(12u + fp_idx * 2u);
                fp_idx++;
                if (gp_idx < 4u) gp_idx++;
            } else {
                fp_locked = true;
                if (gp_idx < 4u) {
                    MVReg gv = new_gp(c);
                    MInst mv = minst_make(MI_RV32_FMV_X_W, 4u, loc);
                    mv.op_count = 2u; mv.ops[0] = mop_vreg_def(gv); mv.ops[1] = mop_vreg_use(v);
                    emit(c, mv);
                    pl->vreg   = gv;
                    pl->is_fp  = false;
                    pl->in_reg = true;
                    pl->preg   = MIPS_GP(4u + gp_idx++);
                } else {
                    pl->in_reg  = false;
                    pl->stk_off = stk_off;
                    stk_off += 4u;
                }
            }
        } else if (aty.kind == PIR_TYPE_SCALAR && aty.u.scalar == PIR_SCALAR_F64) {
            pl->width = 8u;
            pl->is_fp = true;
            pl->vreg  = v;
            if (gp_idx < 4u && (gp_idx & 1u) != 0u) gp_idx++;
            if (!is_va_arg && !fp_locked && fp_idx < 2u) {
                pl->in_reg = true;
                pl->preg   = MIPS_FP(12u + fp_idx * 2u);
                fp_idx++;
                gp_idx = (gp_idx + 2u <= 4u) ? (gp_idx + 2u) : 4u;
            } else {
                fp_locked = true;
                if (gp_idx + 2u <= 4u) {
                    MVReg vw0 = MVREG_NONE, vw1 = MVREG_NONE;
                    emit_f64_to_gp_pair(c, v, &vw0, &vw1, loc);
                    pl->vreg      = vw0;
                    pl->vreg_hi   = vw1;
                    pl->is_fp     = false;
                    pl->is_f64_gp = true;
                    pl->in_reg    = true;
                    pl->preg      = MIPS_GP(4u + gp_idx);
                    pl->preg_hi   = MIPS_GP(4u + gp_idx + 1u);
                    gp_idx += 2u;
                } else {
                    gp_idx = 4u;
                    stk_off = align_up_u64(stk_off, 8u);
                    pl->in_reg  = false;
                    pl->stk_off = stk_off;
                    stk_off += 8u;
                }
            }
        } else {
            fp_locked = true;
            if (aty.kind == PIR_TYPE_SCALAR &&
                (aty.u.scalar == PIR_SCALAR_I8 || aty.u.scalar == PIR_SCALAR_I16)) {
                uint32_t pattr = (!is_va_arg && callee_params && i < callee_param_count)
                                 ? callee_params[i].attrs : 0u;
                if ((pattr & PIR_PATTR_SIGNEXT) != 0u) {
                    v = normalize_int(c, v, aty, true, loc);
                } else if ((pattr & PIR_PATTR_ZEROEXT) != 0u || is_va_arg) {
                    v = normalize_int(c, v, aty, false, loc);
                }
            }
            pl->width = 4u;
            pl->is_fp = false;
            pl->vreg  = v;
            if (aop->call_stack_align >= 8u && gp_idx < 4u && (gp_idx & 1u) != 0u) {
                gp_idx++;
            }
            if (gp_idx < 4u && !aop->call_force_stack) {
                pl->in_reg = true;
                pl->preg   = MIPS_GP(4u + gp_idx++);
            } else {
                uint64_t al = (aop->call_stack_align > 4u) ? (uint64_t)aop->call_stack_align : 4u;
                stk_off = align_up_u64(stk_off, al);
                pl->in_reg  = false;
                pl->stk_off = stk_off;
                stk_off += 4u;
            }
        }
    }

    uint64_t call_out_bytes = align_up_u64(stk_off, 16u);
    if (call_out_bytes > c->mf->max_out_args_bytes) {
        c->mf->max_out_args_bytes = call_out_bytes;
    }

    if (call_out_bytes > 0u) {
        MInst adj_d = minst_make(MI_CALL_ADJ_DOWN, 4u, loc);
        adj_d.op_count = 1u; adj_d.ops[0] = mop_imm((int64_t)call_out_bytes);
        emit(c, adj_d);
    }

    /* Emit stack outgoing stores first. */
    for (uint32_t i = arg_start; i < nargs; ++i) {
        const CallArgPlan *pl = &plans[i];
        if (pl->is_byval_inline) {
            for (uint32_t w = 0u; w < pl->byval_nwords; ++w) {
                uint32_t slot = pl->byval_start_slot + w;
                if (slot >= 4u) {
                    MInst st = minst_make(MI_STORE_OUTARG, 4u, loc);
                    st.op_count = 2u; st.ops[0] = mop_vreg_use(pl->byval_words[w]);
                    st.ops[1] = mop_imm((int64_t)slot * 4);
                    emit(c, st);
                }
            }
        } else if (!pl->in_reg) {
            MInst st = minst_make(MI_STORE_OUTARG, pl->width, loc);
            st.op_count = 2u; st.ops[0] = mop_vreg_use(pl->vreg); st.ops[1] = mop_imm((int64_t)pl->stk_off);
            emit(c, st);
        }
    }

    /* Indirect call target in $25 ($t9) (MIPS PIC/standard convention, never $a0..$a3!). */
    if (is_ind) {
        MInst mv = minst_make(MI_COPY, 4u, loc);
        mv.op_count = 2u; mv.ops[0] = mop_preg_def(MIPS_T9); mv.ops[1] = mop_vreg_use(ind_target_v);
        emit(c, mv);
    }

    /* Copy register arguments into $a0..$a3 and $f12/$f14. */
    for (uint32_t i = arg_start; i < nargs; ++i) {
        CallArgPlan *pl = &plans[i];
        if (pl->is_byval_inline) {
            for (uint32_t w = 0u; w < pl->byval_nwords; ++w) {
                uint32_t slot = pl->byval_start_slot + w;
                if (slot < 4u) {
                    MInst cp = minst_make(MI_COPY, 4u, loc);
                    cp.op_count = 2u; cp.ops[0] = mop_preg_def(MIPS_GP(4u + slot));
                    cp.ops[1] = mop_vreg_use(pl->byval_words[w]);
                    emit(c, cp);
                }
            }
            free(pl->byval_words);
        } else if (pl->in_reg) {
            MInst cp = minst_make(MI_COPY, pl->is_f64_gp ? 4u : pl->width, loc);
            cp.op_count = 2u; cp.ops[0] = mop_preg_def(pl->preg); cp.ops[1] = mop_vreg_use(pl->vreg);
            emit(c, cp);
            if (pl->is_f64_gp) {
                MInst cp2 = minst_make(MI_COPY, 4u, loc);
                cp2.op_count = 2u; cp2.ops[0] = mop_preg_def(pl->preg_hi); cp2.ops[1] = mop_vreg_use(pl->vreg_hi);
                emit(c, cp2);
            }
        }
    }
    free(plans);

    if (is_ind) {
        MInst call = minst_make(MI_RV32_CALL_IND, 4u, loc);
        call.is_call  = true;
        call.op_count = 1u;
        call.ops[0]   = mop_preg_use(MIPS_T9);
        emit(c, call);
    } else {
        const PirFunction *cal = &c->mod->funcs.data[inst->operands[0].u.sym.id];
        MInst call = minst_make(MI_RV32_CALL, 4u, loc);
        call.is_call  = true;
        call.op_count = 1u;
        call.ops[0]   = mop_sym(cal->name, 0, true, false, false);
        emit(c, call);
    }

    if (call_out_bytes > 0u) {
        MInst adj_u = minst_make(MI_CALL_ADJ_UP, 4u, loc);
        adj_u.op_count = 1u; adj_u.ops[0] = mop_imm((int64_t)call_out_bytes);
        emit(c, adj_u);
    }

    /* Multi-reg return (i64 in $v0:$v1). */
    if (cabi_ret.kind == PIR_CABI_RET_MULTI_REG && hidden_out_v != MVREG_NONE) {
        uint32_t rg = 0u, rf = 0u;
        MVReg saved_v[4];
        uint8_t saved_w[4];
        bool saved_fp[4];
        uint64_t saved_off[4];
        emit_multi_ret_offsets(c, &cabi_ret, saved_off);
        for (uint32_t k = 0u; k < cabi_ret.reg_count; ++k) {
            PirType rt = cabi_ret.regs[k];
            saved_fp[k] = (mips32_rclass(rt) == MREG_CLASS_FP);
            saved_w[k]  = mips32_mem_bytes(rt);
            MPReg pr = saved_fp[k] ? MIPS_FP(rf++ * 2u) : MIPS_GP(2u + rg++);
            saved_v[k] = new_vreg_for_type(c, rt);
            MInst cp = minst_make(MI_COPY, mips32_vreg_bytes(rt), loc);
            cp.op_count = 2u; cp.ops[0] = mop_vreg_def(saved_v[k]); cp.ops[1] = mop_preg_use(pr);
            emit(c, cp);
        }
        uint32_t agg_al = cabi_ret.agg_align > 0u ? cabi_ret.agg_align : 1u;
        for (uint32_t k = 0u; k < cabi_ret.reg_count; ++k) {
            uint64_t off = saved_off[k];
            uint64_t rem = (cabi_ret.agg_size > off) ? (cabi_ret.agg_size - off) : 0u;
            bool unaligned = (saved_w[k] > 1u) && ((off % saved_w[k]) != 0u || agg_al < saved_w[k]);
            if (!saved_fp[k] && (rem < saved_w[k] || unaligned)) {
                uint64_t nbytes = (rem < saved_w[k]) ? rem : saved_w[k];
                for (uint64_t bi = 0u; bi < nbytes; ++bi) {
                    uint32_t sh = c->target->is_big_endian ? (uint32_t)((3u - bi) * 8u) : (uint32_t)(bi * 8u);
                    MVReg bv = saved_v[k];
                    if (sh > 0u) {
                        MVReg tmp = new_gp(c);
                        MInst sr = minst_make(MI_RV32_SRLI, 4u, loc);
                        sr.op_count = 3u; sr.ops[0] = mop_vreg_def(tmp); sr.ops[1] = mop_vreg_use(saved_v[k]);
                        sr.ops[2] = mop_imm((int64_t)sh);
                        emit(c, sr);
                        bv = tmp;
                    }
                    MInst sb = minst_make(MI_RV32_ST, 1u, loc);
                    sb.op_count = 3u; sb.ops[0] = mop_vreg_use(bv);
                    sb.ops[1] = mop_vreg_use(hidden_out_v); sb.ops[2] = mop_imm((int64_t)(off + bi));
                    emit(c, sb);
                }
            } else if (saved_fp[k] && unaligned) {
                uint32_t sl = get_f64_xfer_slot(c);
                MInst st = minst_make(MI_STORE_SLOT, saved_w[k], loc);
                st.op_count = 2u; st.ops[0] = mop_vreg_use(saved_v[k]); st.ops[1] = mop_slot(sl);
                emit(c, st);
                MVReg saddr = new_gp(c);
                MInst fa = minst_make(MI_FRAME_ADDR, 4u, loc);
                fa.op_count = 3u; fa.ops[0] = mop_vreg_def(saddr); fa.ops[1] = mop_slot(sl); fa.ops[2] = mop_imm(0);
                emit(c, fa);
                emit_copy_bytes_mem(c, hidden_out_v, off, saddr, 0u, saved_w[k], loc);
            } else {
                MInst st = minst_make(saved_fp[k] ? MI_RV32_FST : MI_RV32_ST, saved_w[k], loc);
                st.op_count = 3u;
                st.ops[0] = mop_vreg_use(saved_v[k]);
                st.ops[1] = mop_vreg_use(hidden_out_v);
                st.ops[2] = mop_imm((int64_t)off);
                emit(c, st);
            }
        }
        return;
    }

    if (inst->results[0] != PIR_INVALID_ID &&
        !(ret_ty.kind == PIR_TYPE_SCALAR && ret_ty.u.scalar == PIR_SCALAR_VOID)) {
        MVReg dst = c->val_vreg[inst->results[0]];
        MPReg rpreg = (mips32_rclass(ret_ty) == MREG_CLASS_FP) ? MIPS_FP(0u) : MIPS_V0;
        MInst cp = minst_make(MI_COPY, mips32_vreg_bytes(ret_ty), loc);
        cp.op_count = 2u; cp.ops[0] = mop_vreg_def(dst); cp.ops[1] = mop_preg_use(rpreg);
        emit(c, cp);
    }
}

static void isel_inst(Mips32ISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_IMM_FLOAT) {
                emit_imm_fp(c, dst, inst->operands[0].u.imm_float.bits, mips32_vreg_bytes(inst->ty), loc);
            } else if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            } else {
                emit_li(c, dst, (int32_t)eval_imm_u32(&inst->operands[0]), loc);
            }
            return;
        }

        case PIR_OP_ADDR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            return;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            MVReg dst = c->val_vreg[inst->results[0]];
            PirScalarType sc = inst->ty.u.scalar;
            bool is_add = (inst->op == PIR_OP_ADD);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    int32_t imm = (int32_t)eval_imm_u32(&inst->operands[1]);
                    int64_t adj = is_add ? (int64_t)imm : -(int64_t)imm;
                    if (fits_simm16(adj)) {
                        MInst ai = minst_make(MI_RV32_ADDI, 4u, loc);
                        ai.op_count = 3u; ai.ops[0] = mop_vreg_def(dst);
                        ai.ops[1] = mop_vreg_use(lhs); ai.ops[2] = mop_imm(adj);
                        emit(c, ai);
                        return;
                    }
                }
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst mi = minst_make(is_add ? MI_RV32_ADD : MI_RV32_SUB, 4u, loc);
                mi.op_count = 3u; mi.ops[0] = mop_vreg_def(dst);
                mi.ops[1] = mop_vreg_use(lhs); mi.ops[2] = mop_vreg_use(rhs);
                emit(c, mi);
                return;
            }

            MVReg lhs = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, trap_s, loc);
            MVReg rhs = normalize_int(c, mat_op(c, &inst->operands[1], loc), inst->ty, trap_s, loc);
            MInst mi = minst_make(is_add ? MI_RV32_ADD : MI_RV32_SUB, 4u, loc);
            mi.op_count = 3u; mi.ops[0] = mop_vreg_def(dst);
            mi.ops[1] = mop_vreg_use(lhs); mi.ops[2] = mop_vreg_use(rhs);
            emit(c, mi);

            if (sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16) {
                uint8_t bits = (sc == PIR_SCALAR_I8) ? 8u : 16u;
                MVReg chk = trap_s ? emit_sext_sub(c, dst, bits, loc) : emit_zext_sub(c, dst, bits, loc);
                emit_bcc_trap(c, MCOND_NE, dst, chk, loc);
            } else if (trap_u) {
                if (is_add) {
                    emit_bcc_trap(c, MCOND_CC, dst, lhs, loc);
                } else {
                    emit_bcc_trap(c, MCOND_CC, lhs, rhs, loc);
                }
            } else {
                MVReg x1 = new_gp(c), x2 = new_gp(c), x3 = new_gp(c);
                MInst e1 = minst_make(MI_RV32_XOR, 4u, loc);
                e1.op_count = 3u; e1.ops[0] = mop_vreg_def(x1);
                e1.ops[1] = mop_vreg_use(is_add ? dst : lhs);
                e1.ops[2] = mop_vreg_use(is_add ? lhs : rhs);
                emit(c, e1);
                MInst e2 = minst_make(MI_RV32_XOR, 4u, loc);
                e2.op_count = 3u; e2.ops[0] = mop_vreg_def(x2);
                e2.ops[1] = mop_vreg_use(is_add ? dst : lhs);
                e2.ops[2] = mop_vreg_use(is_add ? rhs : dst);
                emit(c, e2);
                MInst a3 = minst_make(MI_RV32_AND, 4u, loc);
                a3.op_count = 3u; a3.ops[0] = mop_vreg_def(x3);
                a3.ops[1] = mop_vreg_use(x1); a3.ops[2] = mop_vreg_use(x2);
                emit(c, a3);
                emit_bcc_trap(c, MCOND_LT, x3, MVREG_NONE, loc);
            }
            return;
        }

        case PIR_OP_MUL: {
            MVReg dst = c->val_vreg[inst->results[0]];
            PirScalarType sc = inst->ty.u.scalar;
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            MVReg lhs = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, trap_s, loc);
            MVReg rhs = normalize_int(c, mat_op(c, &inst->operands[1], loc), inst->ty, trap_s, loc);

            MInst mul = minst_make(MI_RV32_MUL, 4u, loc);
            mul.op_count = 3u; mul.ops[0] = mop_vreg_def(dst);
            mul.ops[1] = mop_vreg_use(lhs); mul.ops[2] = mop_vreg_use(rhs);
            emit(c, mul);

            if (!trap_s && !trap_u) return;

            if (sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16) {
                uint8_t bits = (sc == PIR_SCALAR_I8) ? 8u : 16u;
                MVReg chk = trap_s ? emit_sext_sub(c, dst, bits, loc) : emit_zext_sub(c, dst, bits, loc);
                emit_bcc_trap(c, MCOND_NE, dst, chk, loc);
            } else if (trap_u) {
                MVReg hi = new_gp(c);
                MInst mh = minst_make(MI_RV32_MULHU, 4u, loc);
                mh.op_count = 3u; mh.ops[0] = mop_vreg_def(hi);
                mh.ops[1] = mop_vreg_use(lhs); mh.ops[2] = mop_vreg_use(rhs);
                emit(c, mh);
                emit_bcc_trap(c, MCOND_NE, hi, MVREG_NONE, loc);
            } else {
                MVReg hi = new_gp(c), sgn = new_gp(c);
                MInst mh = minst_make(MI_RV32_MULH, 4u, loc);
                mh.op_count = 3u; mh.ops[0] = mop_vreg_def(hi);
                mh.ops[1] = mop_vreg_use(lhs); mh.ops[2] = mop_vreg_use(rhs);
                emit(c, mh);
                MInst sr = minst_make(MI_RV32_SRAI, 4u, loc);
                sr.op_count = 3u; sr.ops[0] = mop_vreg_def(sgn);
                sr.ops[1] = mop_vreg_use(dst); sr.ops[2] = mop_imm(31);
                emit(c, sr);
                emit_bcc_trap(c, MCOND_NE, hi, sgn, loc);
            }
            return;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            MVReg rlo = c->val_vreg[inst->results[0]];
            MVReg rhi = c->val_vreg[inst->results[1]];
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MInst mlo = minst_make(MI_RV32_MUL, 4u, loc);
            mlo.op_count = 3u; mlo.ops[0] = mop_vreg_def(rlo);
            mlo.ops[1] = mop_vreg_use(lhs); mlo.ops[2] = mop_vreg_use(rhs);
            emit(c, mlo);
            MInst mhi = minst_make(inst->op == PIR_OP_MUL_WIDE_S ? MI_RV32_MULH : MI_RV32_MULHU, 4u, loc);
            mhi.op_count = 3u; mhi.ops[0] = mop_vreg_def(rhi);
            mhi.ops[1] = mop_vreg_use(lhs); mhi.ops[2] = mop_vreg_use(rhs);
            emit(c, mhi);
            return;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
            MVReg lhs = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, is_s, loc);
            MVReg rhs = normalize_int(c, mat_op(c, &inst->operands[1], loc), inst->ty, is_s, loc);

            if (!(inst->flags & PIR_FLAG_UNSAFE)) {
                emit_bcc_trap(c, MCOND_EQ, rhs, MVREG_NONE, loc);
                if (is_s && !(inst->flags & PIR_FLAG_WRAP)) {
                    int32_t min_v = (inst->ty.u.scalar == PIR_SCALAR_I8)  ? INT8_MIN
                                  : (inst->ty.u.scalar == PIR_SCALAR_I16) ? INT16_MIN
                                                                          : INT32_MIN;
                    MVReg cmin = new_gp(c), cm1 = new_gp(c);
                    MVReg d1 = new_gp(c), d2 = new_gp(c), both = new_gp(c);
                    emit_li(c, cmin, min_v, loc);
                    emit_li(c, cm1, -1, loc);
                    MInst x1 = minst_make(MI_RV32_XOR, 4u, loc);
                    x1.op_count = 3u; x1.ops[0] = mop_vreg_def(d1); x1.ops[1] = mop_vreg_use(lhs); x1.ops[2] = mop_vreg_use(cmin);
                    emit(c, x1);
                    MInst x2 = minst_make(MI_RV32_XOR, 4u, loc);
                    x2.op_count = 3u; x2.ops[0] = mop_vreg_def(d2); x2.ops[1] = mop_vreg_use(rhs); x2.ops[2] = mop_vreg_use(cm1);
                    emit(c, x2);
                    MInst o1 = minst_make(MI_RV32_OR, 4u, loc);
                    o1.op_count = 3u; o1.ops[0] = mop_vreg_def(both); o1.ops[1] = mop_vreg_use(d1); o1.ops[2] = mop_vreg_use(d2);
                    emit(c, o1);
                    emit_bcc_trap(c, MCOND_EQ, both, MVREG_NONE, loc);
                }
            }

            if (is_s && (inst->flags & PIR_FLAG_WRAP) && inst->ty.u.scalar == PIR_SCALAR_I32) {
                /* Guard INT32_MIN / -1 explicitly since MIPS hardware div is UNPREDICTABLE on overflow. */
                MVReg cmin = new_gp(c), cm1 = new_gp(c);
                MVReg d1 = new_gp(c), d2 = new_gp(c), both = new_gp(c);
                emit_li(c, cmin, INT32_MIN, loc);
                emit_li(c, cm1, -1, loc);
                MInst x1 = minst_make(MI_RV32_XOR, 4u, loc);
                x1.op_count = 3u; x1.ops[0] = mop_vreg_def(d1); x1.ops[1] = mop_vreg_use(lhs); x1.ops[2] = mop_vreg_use(cmin);
                emit(c, x1);
                MInst x2 = minst_make(MI_RV32_XOR, 4u, loc);
                x2.op_count = 3u; x2.ops[0] = mop_vreg_def(d2); x2.ops[1] = mop_vreg_use(rhs); x2.ops[2] = mop_vreg_use(cm1);
                emit(c, x2);
                MInst o1 = minst_make(MI_RV32_OR, 4u, loc);
                o1.op_count = 3u; o1.ops[0] = mop_vreg_def(both); o1.ops[1] = mop_vreg_use(d1); o1.ops[2] = mop_vreg_use(d2);
                emit(c, o1);

                uint32_t ovf_blk = mfunc_new_block(c->mf, "div_ovf");
                uint32_t nrm_blk = mfunc_new_block(c->mf, "div_nrm");
                uint32_t dn_blk  = mfunc_new_block(c->mf, "div_dn");

                MInst br = minst_make(MI_RV32_BCC, 4u, loc);
                br.op_count = 4u; br.ops[0] = mop_cond(MCOND_EQ);
                br.ops[1] = mop_vreg_use(both); br.ops[2] = mop_preg_use(MIPS_ZERO); br.ops[3] = mop_block(ovf_blk);
                emit(c, br);
                MInst jn = minst_make(MI_RV32_J, 4u, loc);
                jn.op_count = 1u; jn.ops[0] = mop_block(nrm_blk);
                emit(c, jn);
                mfunc_add_edge(c->mf, c->cur_mblk, ovf_blk);
                mfunc_add_edge(c->mf, c->cur_mblk, nrm_blk);

                c->cur_mblk = ovf_blk;
                emit_li(c, dst, is_rem ? 0 : INT32_MIN, loc);
                MInst jd1 = minst_make(MI_RV32_J, 4u, loc);
                jd1.op_count = 1u; jd1.ops[0] = mop_block(dn_blk);
                emit(c, jd1);
                mfunc_add_edge(c->mf, ovf_blk, dn_blk);

                c->cur_mblk = nrm_blk;
                MInst dv = minst_make(is_rem ? MI_RV32_REM : MI_RV32_DIV, 4u, loc);
                dv.op_count = 3u; dv.ops[0] = mop_vreg_def(dst);
                dv.ops[1] = mop_vreg_use(lhs); dv.ops[2] = mop_vreg_use(rhs);
                emit(c, dv);
                MInst jd2 = minst_make(MI_RV32_J, 4u, loc);
                jd2.op_count = 1u; jd2.ops[0] = mop_block(dn_blk);
                emit(c, jd2);
                mfunc_add_edge(c->mf, nrm_blk, dn_blk);

                c->cur_mblk = dn_blk;
                return;
            }

            MOpcode dop = is_s ? (is_rem ? MI_RV32_REM : MI_RV32_DIV)
                               : (is_rem ? MI_RV32_REMU : MI_RV32_DIVU);
            MInst dv = minst_make(dop, 4u, loc);
            dv.op_count = 3u; dv.ops[0] = mop_vreg_def(dst);
            dv.ops[1] = mop_vreg_use(lhs); dv.ops[2] = mop_vreg_use(rhs);
            emit(c, dv);
            return;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t uimm = eval_imm_u32(&inst->operands[1]);
                if (fits_uimm16(uimm)) {
                    MOpcode iop = (inst->op == PIR_OP_AND) ? MI_RV32_ANDI
                                : (inst->op == PIR_OP_OR)  ? MI_RV32_ORI : MI_RV32_XORI;
                    MInst bi = minst_make(iop, 4u, loc);
                    bi.op_count = 3u; bi.ops[0] = mop_vreg_def(dst);
                    bi.ops[1] = mop_vreg_use(lhs); bi.ops[2] = mop_imm((int64_t)uimm);
                    emit(c, bi);
                    return;
                }
            }
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MOpcode rop = (inst->op == PIR_OP_AND) ? MI_RV32_AND
                        : (inst->op == PIR_OP_OR)  ? MI_RV32_OR : MI_RV32_XOR;
            MInst br = minst_make(rop, 4u, loc);
            br.op_count = 3u; br.ops[0] = mop_vreg_def(dst);
            br.ops[1] = mop_vreg_use(lhs); br.ops[2] = mop_vreg_use(rhs);
            emit(c, br);
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 4u);
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            if (inst->op == PIR_OP_SHR) {
                lhs = normalize_int(c, lhs, inst->ty, false, loc);
            } else if (inst->op == PIR_OP_SAR) {
                lhs = normalize_int(c, lhs, inst->ty, true, loc);
            }
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t sh = eval_imm_u32(&inst->operands[1]);
                if (inst->ty.u.scalar == PIR_SCALAR_I8)  sh &= 0xFFu;
                if (inst->ty.u.scalar == PIR_SCALAR_I16) sh &= 0xFFFFu;
                if ((inst->flags & PIR_FLAG_TRAP) && sh >= bits) {
                    MInst tr = minst_make(MI_RV32_UNIMP, 4u, loc);
                    emit(c, tr);
                    emit_li(c, dst, 0, loc);
                    return;
                }
                sh &= (bits - 1u);
                MOpcode sop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLLI
                            : (inst->op == PIR_OP_SHR) ? MI_RV32_SRLI : MI_RV32_SRAI;
                MInst si = minst_make(sop, 4u, loc);
                si.op_count = 3u; si.ops[0] = mop_vreg_def(dst);
                si.ops[1] = mop_vreg_use(lhs); si.ops[2] = mop_imm((int64_t)sh);
                emit(c, si);
                return;
            }
            MVReg rhs = normalize_int(c, mat_op(c, &inst->operands[1], loc), inst->ty, false, loc);
            if (inst->flags & PIR_FLAG_TRAP) {
                MVReg lim = new_gp(c);
                emit_li(c, lim, (int32_t)bits, loc);
                emit_bcc_trap(c, MCOND_CS, rhs, lim, loc);
            }
            if (bits < 32u) {
                MVReg m = new_gp(c);
                MInst a = minst_make(MI_RV32_ANDI, 4u, loc);
                a.op_count = 3u; a.ops[0] = mop_vreg_def(m);
                a.ops[1] = mop_vreg_use(rhs); a.ops[2] = mop_imm((int64_t)(bits - 1u));
                emit(c, a);
                rhs = m;
            }
            MOpcode sop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLL
                        : (inst->op == PIR_OP_SHR) ? MI_RV32_SRL : MI_RV32_SRA;
            MInst sr = minst_make(sop, 4u, loc);
            sr.op_count = 3u; sr.ops[0] = mop_vreg_def(dst);
            sr.ops[1] = mop_vreg_use(lhs); sr.ops[2] = mop_vreg_use(rhs);
            emit(c, sr);
            return;
        }

        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            uint8_t w = mips32_vreg_bytes(inst->ty);
            MOpcode op = (inst->op == PIR_OP_FADD) ? MI_RV32_FADD
                       : (inst->op == PIR_OP_FSUB) ? MI_RV32_FSUB
                       : (inst->op == PIR_OP_FMUL) ? MI_RV32_FMUL : MI_RV32_FDIV;
            MInst fi = minst_make(op, w, loc);
            fi.op_count = 3u; fi.ops[0] = mop_vreg_def(dst);
            fi.ops[1] = mop_vreg_use(lhs); fi.ops[2] = mop_vreg_use(rhs);
            emit(c, fi);
            return;
        }

        case PIR_OP_FNEG: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst fi = minst_make(MI_RV32_FNEG, mips32_vreg_bytes(inst->ty), loc);
            fi.op_count = 2u; fi.ops[0] = mop_vreg_def(dst); fi.ops[1] = mop_vreg_use(src);
            emit(c, fi);
            return;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LT_U:
        case PIR_OP_CMP_LE_S: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GT_U:
        case PIR_OP_CMP_GE_S: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            MVReg lhs = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, is_s, loc);
            MVReg rhs = normalize_int(c, mat_op(c, &inst->operands[1], loc), inst->ty, is_s, loc);

            if (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) {
                MVReg xr = new_gp(c);
                MInst x = minst_make(MI_RV32_XOR, 4u, loc);
                x.op_count = 3u; x.ops[0] = mop_vreg_def(xr);
                x.ops[1] = mop_vreg_use(lhs); x.ops[2] = mop_vreg_use(rhs);
                emit(c, x);
                MInst s = minst_make(inst->op == PIR_OP_CMP_EQ ? MI_RV32_SEQZ : MI_RV32_SNEZ, 4u, loc);
                s.op_count = 2u; s.ops[0] = mop_vreg_def(dst); s.ops[1] = mop_vreg_use(xr);
                emit(c, s);
            } else if (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LT_U) {
                MInst s = minst_make(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 4u, loc);
                s.op_count = 3u; s.ops[0] = mop_vreg_def(dst);
                s.ops[1] = mop_vreg_use(lhs); s.ops[2] = mop_vreg_use(rhs);
                emit(c, s);
            } else if (inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GT_U) {
                MInst s = minst_make(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 4u, loc);
                s.op_count = 3u; s.ops[0] = mop_vreg_def(dst);
                s.ops[1] = mop_vreg_use(rhs); s.ops[2] = mop_vreg_use(lhs);
                emit(c, s);
            } else if (inst->op == PIR_OP_CMP_LE_S || inst->op == PIR_OP_CMP_LE_U) {
                MVReg t = new_gp(c);
                MInst s = minst_make(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 4u, loc);
                s.op_count = 3u; s.ops[0] = mop_vreg_def(t);
                s.ops[1] = mop_vreg_use(rhs); s.ops[2] = mop_vreg_use(lhs);
                emit(c, s);
                MInst iv = minst_make(MI_RV32_XORI, 4u, loc);
                iv.op_count = 3u; iv.ops[0] = mop_vreg_def(dst);
                iv.ops[1] = mop_vreg_use(t); iv.ops[2] = mop_imm(1);
                emit(c, iv);
            } else {
                MVReg t = new_gp(c);
                MInst s = minst_make(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 4u, loc);
                s.op_count = 3u; s.ops[0] = mop_vreg_def(t);
                s.ops[1] = mop_vreg_use(lhs); s.ops[2] = mop_vreg_use(rhs);
                emit(c, s);
                MInst iv = minst_make(MI_RV32_XORI, 4u, loc);
                iv.op_count = 3u; iv.ops[0] = mop_vreg_def(dst);
                iv.ops[1] = mop_vreg_use(t); iv.ops[2] = mop_imm(1);
                emit(c, iv);
            }
            return;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE:
        case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg a   = mat_op(c, &inst->operands[0], loc);
            MVReg b   = mat_op(c, &inst->operands[1], loc);
            uint8_t w = mips32_vreg_bytes(inst->ty);

            if (inst->op == PIR_OP_FCMP_OEQ || inst->op == PIR_OP_FCMP_OLT || inst->op == PIR_OP_FCMP_OLE) {
                MOpcode fop = (inst->op == PIR_OP_FCMP_OEQ) ? MI_RV32_FEQ
                            : (inst->op == PIR_OP_FCMP_OLT) ? MI_RV32_FLT : MI_RV32_FLE;
                MInst fc = minst_make(fop, w, loc);
                fc.op_count = 3u; fc.ops[0] = mop_vreg_def(dst); fc.ops[1] = mop_vreg_use(a); fc.ops[2] = mop_vreg_use(b);
                emit(c, fc);
            } else if (inst->op == PIR_OP_FCMP_OGT || inst->op == PIR_OP_FCMP_OGE) {
                MInst fc = minst_make(inst->op == PIR_OP_FCMP_OGT ? MI_RV32_FLT : MI_RV32_FLE, w, loc);
                fc.op_count = 3u; fc.ops[0] = mop_vreg_def(dst); fc.ops[1] = mop_vreg_use(b); fc.ops[2] = mop_vreg_use(a);
                emit(c, fc);
            } else if (inst->op == PIR_OP_FCMP_ONE) {
                MVReg t1 = new_gp(c), t2 = new_gp(c);
                MInst f1 = minst_make(MI_RV32_FLT, w, loc);
                f1.op_count = 3u; f1.ops[0] = mop_vreg_def(t1); f1.ops[1] = mop_vreg_use(a); f1.ops[2] = mop_vreg_use(b);
                emit(c, f1);
                MInst f2 = minst_make(MI_RV32_FLT, w, loc);
                f2.op_count = 3u; f2.ops[0] = mop_vreg_def(t2); f2.ops[1] = mop_vreg_use(b); f2.ops[2] = mop_vreg_use(a);
                emit(c, f2);
                MInst o = minst_make(MI_RV32_OR, 4u, loc);
                o.op_count = 3u; o.ops[0] = mop_vreg_def(dst); o.ops[1] = mop_vreg_use(t1); o.ops[2] = mop_vreg_use(t2);
                emit(c, o);
            } else if (inst->op == PIR_OP_FCMP_UNE || inst->op == PIR_OP_FCMP_UGT || inst->op == PIR_OP_FCMP_UGE) {
                MVReg t = new_gp(c);
                MOpcode fop = (inst->op == PIR_OP_FCMP_UNE) ? MI_RV32_FEQ
                            : (inst->op == PIR_OP_FCMP_UGT) ? MI_RV32_FLE : MI_RV32_FLT;
                MInst fc = minst_make(fop, w, loc);
                fc.op_count = 3u; fc.ops[0] = mop_vreg_def(t); fc.ops[1] = mop_vreg_use(a); fc.ops[2] = mop_vreg_use(b);
                emit(c, fc);
                MInst iv = minst_make(MI_RV32_XORI, 4u, loc);
                iv.op_count = 3u; iv.ops[0] = mop_vreg_def(dst); iv.ops[1] = mop_vreg_use(t); iv.ops[2] = mop_imm(1);
                emit(c, iv);
            } else if (inst->op == PIR_OP_FCMP_ULT || inst->op == PIR_OP_FCMP_ULE) {
                MVReg t = new_gp(c);
                MInst fc = minst_make(inst->op == PIR_OP_FCMP_ULT ? MI_RV32_FLE : MI_RV32_FLT, w, loc);
                fc.op_count = 3u; fc.ops[0] = mop_vreg_def(t); fc.ops[1] = mop_vreg_use(b); fc.ops[2] = mop_vreg_use(a);
                emit(c, fc);
                MInst iv = minst_make(MI_RV32_XORI, 4u, loc);
                iv.op_count = 3u; iv.ops[0] = mop_vreg_def(dst); iv.ops[1] = mop_vreg_use(t); iv.ops[2] = mop_imm(1);
                emit(c, iv);
            } else {
                MVReg eq = new_gp(c), oa = new_gp(c), ob = new_gp(c), ord = new_gp(c), unord = new_gp(c);
                MInst fe = minst_make(MI_RV32_FEQ, w, loc);
                fe.op_count = 3u; fe.ops[0] = mop_vreg_def(eq); fe.ops[1] = mop_vreg_use(a); fe.ops[2] = mop_vreg_use(b);
                emit(c, fe);
                MInst fa = minst_make(MI_RV32_FEQ, w, loc);
                fa.op_count = 3u; fa.ops[0] = mop_vreg_def(oa); fa.ops[1] = mop_vreg_use(a); fa.ops[2] = mop_vreg_use(a);
                emit(c, fa);
                MInst fb = minst_make(MI_RV32_FEQ, w, loc);
                fb.op_count = 3u; fb.ops[0] = mop_vreg_def(ob); fb.ops[1] = mop_vreg_use(b); fb.ops[2] = mop_vreg_use(b);
                emit(c, fb);
                MInst an = minst_make(MI_RV32_AND, 4u, loc);
                an.op_count = 3u; an.ops[0] = mop_vreg_def(ord); an.ops[1] = mop_vreg_use(oa); an.ops[2] = mop_vreg_use(ob);
                emit(c, an);
                MInst iv = minst_make(MI_RV32_XORI, 4u, loc);
                iv.op_count = 3u; iv.ops[0] = mop_vreg_def(unord); iv.ops[1] = mop_vreg_use(ord); iv.ops[2] = mop_imm(1);
                emit(c, iv);
                MInst orr = minst_make(MI_RV32_OR, 4u, loc);
                orr.op_count = 3u; orr.ops[0] = mop_vreg_def(dst); orr.ops[1] = mop_vreg_use(eq); orr.ops[2] = mop_vreg_use(unord);
                emit(c, orr);
            }
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg cond = normalize_int(c, mat_op(c, &inst->operands[0], loc),
                                       pir_type_scalar(PIR_SCALAR_I8), false, loc);
            MVReg tv = mat_op(c, &inst->operands[1], loc);
            MVReg fv = mat_op(c, &inst->operands[2], loc);
            uint8_t w = mips32_vreg_bytes(inst->ty);

            uint32_t f_blk = mfunc_new_block(c->mf, "sel_f");
            uint32_t d_blk = mfunc_new_block(c->mf, "sel_d");

            emit_copy(c, dst, tv, w, loc);
            MInst br = minst_make(MI_RV32_BCC, 4u, loc);
            br.op_count = 4u; br.ops[0] = mop_cond(MCOND_EQ);
            br.ops[1] = mop_vreg_use(cond); br.ops[2] = mop_preg_use(MIPS_ZERO);
            br.ops[3] = mop_block(f_blk);
            emit(c, br);

            MInst jd = minst_make(MI_RV32_J, 4u, loc);
            jd.op_count = 1u; jd.ops[0] = mop_block(d_blk);
            emit(c, jd);

            mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
            mfunc_add_edge(c->mf, c->cur_mblk, d_blk);

            c->cur_mblk = f_blk;
            emit_copy(c, dst, fv, w, loc);
            MInst jd2 = minst_make(MI_RV32_J, 4u, loc);
            jd2.op_count = 1u; jd2.ops[0] = mop_block(d_blk);
            emit(c, jd2);
            mfunc_add_edge(c->mf, f_blk, d_blk);

            c->cur_mblk = d_blk;
            return;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            PirScalarType src_sc = inst->operands[0].type.u.scalar;
            MVReg norm = src;
            if (src_sc == PIR_SCALAR_I8) {
                norm = (inst->op == PIR_OP_SEXT) ? emit_sext_sub(c, src, 8u, loc) : emit_zext_sub(c, src, 8u, loc);
            } else if (src_sc == PIR_SCALAR_I16) {
                norm = (inst->op == PIR_OP_SEXT) ? emit_sext_sub(c, src, 16u, loc) : emit_zext_sub(c, src, 16u, loc);
            }
            emit_copy(c, dst, norm, 4u, loc);
            return;
        }

        case PIR_OP_TRUNC:
        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, 4u, loc);
            return;
        }

        case PIR_OP_FPEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst cv = minst_make(MI_RV32_FCVT_D_S, 8u, loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            return;
        }

        case PIR_OP_FPTRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst cv = minst_make(MI_RV32_FCVT_S_D, 4u, loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            return;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_s = (inst->op == PIR_OP_SITOFP);
            MVReg src = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->operands[0].type, is_s, loc);
            MInst cv = minst_make(is_s ? MI_RV32_FCVT_F_W : MI_RV32_FCVT_F_WU, mips32_vreg_bytes(inst->ty), loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            return;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            uint8_t fw = mips32_vreg_bytes(inst->operands[0].type);
            bool is_s = (inst->op == PIR_OP_FPTOSI);
            PirScalarType dsc = inst->ty.u.scalar;

            if (inst->flags & PIR_FLAG_UNSAFE) {
                MInst cv = minst_make(is_s ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, fw, loc);
                cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
                emit(c, cv);
                return;
            }

            /* Promote f32 -> f64 for exact IEEE-754 bounds checks & clamping. */
            MVReg fd = src;
            if (fw == 4u) {
                fd = new_fp(c, 8u);
                MInst ext = minst_make(MI_RV32_FCVT_D_S, 8u, loc);
                ext.op_count = 2u; ext.ops[0] = mop_vreg_def(fd); ext.ops[1] = mop_vreg_use(src);
                emit(c, ext);
            }

            if (inst->flags & PIR_FLAG_TRAP) {
                MVReg ord = new_gp(c);
                MInst fe = minst_make(MI_RV32_FEQ, 8u, loc);
                fe.op_count = 3u; fe.ops[0] = mop_vreg_def(ord); fe.ops[1] = mop_vreg_use(fd); fe.ops[2] = mop_vreg_use(fd);
                emit(c, fe);
                emit_bcc_trap(c, MCOND_EQ, ord, MVREG_NONE, loc);

                uint64_t lo_bits = 0u, hi_bits = 0u;
                if (is_s) {
                    if (dsc == PIR_SCALAR_I8)       { lo_bits = 0xC060200000000000ULL; hi_bits = 0x4060000000000000ULL; }
                    else if (dsc == PIR_SCALAR_I16) { lo_bits = 0xC0E0002000000000ULL; hi_bits = 0x40E0000000000000ULL; }
                    else                            { lo_bits = 0xC1E0000000200000ULL; hi_bits = 0x41E0000000000000ULL; }
                } else {
                    lo_bits = 0xBFF0000000000000ULL;
                    if (dsc == PIR_SCALAR_I8)       hi_bits = 0x4070000000000000ULL;
                    else if (dsc == PIR_SCALAR_I16) hi_bits = 0x40F0000000000000ULL;
                    else                            hi_bits = 0x41F0000000000000ULL;
                }
                MVReg fl = new_fp(c, 8u), fh = new_fp(c, 8u);
                emit_imm_fp(c, fl, lo_bits, 8u, loc);
                emit_imm_fp(c, fh, hi_bits, 8u, loc);
                MVReg bad_lo = new_gp(c), bad_hi = new_gp(c);
                MInst cl = minst_make(MI_RV32_FLE, 8u, loc);
                cl.op_count = 3u; cl.ops[0] = mop_vreg_def(bad_lo); cl.ops[1] = mop_vreg_use(fd); cl.ops[2] = mop_vreg_use(fl);
                emit(c, cl);
                emit_bcc_trap(c, MCOND_NE, bad_lo, MVREG_NONE, loc);
                MInst ch = minst_make(MI_RV32_FLE, 8u, loc);
                ch.op_count = 3u; ch.ops[0] = mop_vreg_def(bad_hi); ch.ops[1] = mop_vreg_use(fh); ch.ops[2] = mop_vreg_use(fd);
                emit(c, ch);
                emit_bcc_trap(c, MCOND_NE, bad_hi, MVREG_NONE, loc);

                MInst cv = minst_make(is_s ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, 8u, loc);
                cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(fd);
                emit(c, cv);
                return;
            }

            /* Saturating [sat]: NaN -> 0, <= lo -> lo, >= hi -> hi, else exact trunc.w.d / f2u. */
            uint64_t lo_f = 0u, hi_f = 0u;
            int32_t  lo_i = 0,  hi_i = 0;
            if (is_s) {
                if (dsc == PIR_SCALAR_I8) {
                    lo_f = 0xC060000000000000ULL; hi_f = 0x405FC00000000000ULL; lo_i = INT8_MIN;  hi_i = INT8_MAX;
                } else if (dsc == PIR_SCALAR_I16) {
                    lo_f = 0xC0E0000000000000ULL; hi_f = 0x40DFFFC000000000ULL; lo_i = INT16_MIN; hi_i = INT16_MAX;
                } else {
                    lo_f = 0xC1E0000000000000ULL; hi_f = 0x41DFFFFFFFC00000ULL; lo_i = INT32_MIN; hi_i = INT32_MAX;
                }
            } else {
                lo_f = 0x0000000000000000ULL; lo_i = 0;
                if (dsc == PIR_SCALAR_I8) {
                    hi_f = 0x406FE00000000000ULL; hi_i = 255;
                } else if (dsc == PIR_SCALAR_I16) {
                    hi_f = 0x40EFFFE000000000ULL; hi_i = 65535;
                } else {
                    hi_f = 0x41EFFFFFFFE00000ULL; hi_i = (int32_t)0xFFFFFFFFu;
                }
            }

            uint32_t blk_nan = mfunc_new_block(c->mf, "fsat_nan");
            uint32_t blk_c1  = mfunc_new_block(c->mf, "fsat_c1");
            uint32_t blk_lo  = mfunc_new_block(c->mf, "fsat_lo");
            uint32_t blk_c2  = mfunc_new_block(c->mf, "fsat_c2");
            uint32_t blk_hi  = mfunc_new_block(c->mf, "fsat_hi");
            uint32_t blk_ok  = mfunc_new_block(c->mf, "fsat_ok");
            uint32_t blk_dn  = mfunc_new_block(c->mf, "fsat_dn");

            MVReg ord = new_gp(c);
            MInst fe = minst_make(MI_RV32_FEQ, 8u, loc);
            fe.op_count = 3u; fe.ops[0] = mop_vreg_def(ord); fe.ops[1] = mop_vreg_use(fd); fe.ops[2] = mop_vreg_use(fd);
            emit(c, fe);
            MInst b0 = minst_make(MI_RV32_BCC, 4u, loc);
            b0.op_count = 4u; b0.ops[0] = mop_cond(MCOND_EQ);
            b0.ops[1] = mop_vreg_use(ord); b0.ops[2] = mop_preg_use(MIPS_ZERO); b0.ops[3] = mop_block(blk_nan);
            emit(c, b0);
            MInst j0 = minst_make(MI_RV32_J, 4u, loc);
            j0.op_count = 1u; j0.ops[0] = mop_block(blk_c1);
            emit(c, j0);
            mfunc_add_edge(c->mf, c->cur_mblk, blk_nan);
            mfunc_add_edge(c->mf, c->cur_mblk, blk_c1);

            c->cur_mblk = blk_nan;
            emit_li(c, dst, 0, loc);
            MInst jn = minst_make(MI_RV32_J, 4u, loc);
            jn.op_count = 1u; jn.ops[0] = mop_block(blk_dn);
            emit(c, jn);
            mfunc_add_edge(c->mf, blk_nan, blk_dn);

            c->cur_mblk = blk_c1;
            MVReg fl = new_fp(c, 8u), is_lo = new_gp(c);
            emit_imm_fp(c, fl, lo_f, 8u, loc);
            MInst cl = minst_make(MI_RV32_FLE, 8u, loc);
            cl.op_count = 3u; cl.ops[0] = mop_vreg_def(is_lo); cl.ops[1] = mop_vreg_use(fd); cl.ops[2] = mop_vreg_use(fl);
            emit(c, cl);
            MInst b1 = minst_make(MI_RV32_BCC, 4u, loc);
            b1.op_count = 4u; b1.ops[0] = mop_cond(MCOND_NE);
            b1.ops[1] = mop_vreg_use(is_lo); b1.ops[2] = mop_preg_use(MIPS_ZERO); b1.ops[3] = mop_block(blk_lo);
            emit(c, b1);
            MInst j1 = minst_make(MI_RV32_J, 4u, loc);
            j1.op_count = 1u; j1.ops[0] = mop_block(blk_c2);
            emit(c, j1);
            mfunc_add_edge(c->mf, blk_c1, blk_lo);
            mfunc_add_edge(c->mf, blk_c1, blk_c2);

            c->cur_mblk = blk_lo;
            emit_li(c, dst, lo_i, loc);
            MInst jl = minst_make(MI_RV32_J, 4u, loc);
            jl.op_count = 1u; jl.ops[0] = mop_block(blk_dn);
            emit(c, jl);
            mfunc_add_edge(c->mf, blk_lo, blk_dn);

            c->cur_mblk = blk_c2;
            MVReg fh = new_fp(c, 8u), is_hi = new_gp(c);
            emit_imm_fp(c, fh, hi_f, 8u, loc);
            MInst ch = minst_make(MI_RV32_FLE, 8u, loc);
            ch.op_count = 3u; ch.ops[0] = mop_vreg_def(is_hi); ch.ops[1] = mop_vreg_use(fh); ch.ops[2] = mop_vreg_use(fd);
            emit(c, ch);
            MInst b2 = minst_make(MI_RV32_BCC, 4u, loc);
            b2.op_count = 4u; b2.ops[0] = mop_cond(MCOND_NE);
            b2.ops[1] = mop_vreg_use(is_hi); b2.ops[2] = mop_preg_use(MIPS_ZERO); b2.ops[3] = mop_block(blk_hi);
            emit(c, b2);
            MInst j2 = minst_make(MI_RV32_J, 4u, loc);
            j2.op_count = 1u; j2.ops[0] = mop_block(blk_ok);
            emit(c, j2);
            mfunc_add_edge(c->mf, blk_c2, blk_hi);
            mfunc_add_edge(c->mf, blk_c2, blk_ok);

            c->cur_mblk = blk_hi;
            emit_li(c, dst, hi_i, loc);
            MInst jh = minst_make(MI_RV32_J, 4u, loc);
            jh.op_count = 1u; jh.ops[0] = mop_block(blk_dn);
            emit(c, jh);
            mfunc_add_edge(c->mf, blk_hi, blk_dn);

            c->cur_mblk = blk_ok;
            MInst cv = minst_make(is_s ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, 8u, loc);
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(fd);
            emit(c, cv);
            MInst jok = minst_make(MI_RV32_J, 4u, loc);
            jok.op_count = 1u; jok.ops[0] = mop_block(blk_dn);
            emit(c, jok);
            mfunc_add_edge(c->mf, blk_ok, blk_dn);

            c->cur_mblk = blk_dn;
            return;
        }

        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MRegClass dc = mips32_rclass(inst->ty);
            if (inst->operands[0].kind == PIR_OPER_IMM_INT && dc == MREG_CLASS_FP) {
                uint64_t raw = inst->operands[0].u.imm_int.is_negative
                               ? (UINT64_C(0) - inst->operands[0].u.imm_int.lo)
                               : inst->operands[0].u.imm_int.lo;
                emit_imm_fp(c, dst, raw, mips32_vreg_bytes(inst->ty), loc);
                return;
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MRegClass sc = c->mf->vregs.data[src].rclass;
            if (dc == sc) {
                emit_copy(c, dst, src, mips32_vreg_bytes(inst->ty), loc);
            } else if (dc == MREG_CLASS_FP && sc == MREG_CLASS_GP) {
                MInst mv = minst_make(MI_RV32_FMV_W_X, 4u, loc);
                mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_vreg_use(src);
                emit(c, mv);
            } else {
                MInst mv = minst_make(MI_RV32_FMV_X_W, 4u, loc);
                mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_vreg_use(src);
                emit(c, mv);
            }
            return;
        }

        case PIR_OP_ALLOCA_PTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint64_t sz = inst->imm_u64 > 0u ? inst->imm_u64 : 1u;
            uint32_t al = inst->align > 0u ? inst->align : 1u;
            uint32_t sid = mfunc_add_slot(c->mf, sz, al, false);
            MInst fa = minst_make(MI_FRAME_ADDR, 4u, loc);
            fa.op_count = 3u; fa.ops[0] = mop_vreg_def(dst); fa.ops[1] = mop_slot(sid); fa.ops[2] = mop_imm(0);
            emit(c, fa);
            return;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg sz  = mat_op(c, &inst->operands[0], loc);
            uint32_t al = inst->align > 16u ? inst->align : 16u;

            MVReg sp_cur = new_gp(c), sp_sub = new_gp(c), sp_new = new_gp(c), mr = new_gp(c);
            MInst gsp = minst_make(MI_RV32_MOV_SP, 4u, loc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_vreg_def(sp_cur);
            emit(c, gsp);

            MInst sub = minst_make(MI_RV32_SUB, 4u, loc);
            sub.op_count = 3u; sub.ops[0] = mop_vreg_def(sp_sub);
            sub.ops[1] = mop_vreg_use(sp_cur); sub.ops[2] = mop_vreg_use(sz);
            emit(c, sub);

            /* MIPS andi is unsigned 16-bit, so always load negative mask into reg. */
            emit_li(c, mr, -(int32_t)al, loc);
            MInst an = minst_make(MI_RV32_AND, 4u, loc);
            an.op_count = 3u; an.ops[0] = mop_vreg_def(sp_new);
            an.ops[1] = mop_vreg_use(sp_sub); an.ops[2] = mop_vreg_use(mr);
            emit(c, an);

            MInst ssp = minst_make(MI_RV32_MOV_SP, 4u, loc);
            ssp.aux_id = 1u; ssp.op_count = 1u; ssp.ops[0] = mop_vreg_use(sp_new);
            emit(c, ssp);

            emit_copy(c, dst, sp_new, 4u, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MInst gsp = minst_make(MI_RV32_MOV_SP, 4u, loc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_vreg_def(dst);
            emit(c, gsp);
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst ssp = minst_make(MI_RV32_MOV_SP, 4u, loc);
            ssp.aux_id = 1u; ssp.op_count = 1u; ssp.ops[0] = mop_vreg_use(src);
            emit(c, ssp);
            return;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int32_t imm = (int32_t)eval_imm_u32(&inst->operands[1]);
                if (fits_simm16(imm)) {
                    MInst ai = minst_make(MI_RV32_ADDI, 4u, loc);
                    ai.op_count = 3u; ai.ops[0] = mop_vreg_def(dst);
                    ai.ops[1] = mop_vreg_use(base); ai.ops[2] = mop_imm(imm);
                    emit(c, ai);
                    return;
                }
            }
            MVReg off = mat_op(c, &inst->operands[1], loc);
            MInst ad = minst_make(MI_RV32_ADD, 4u, loc);
            ad.op_count = 3u; ad.ops[0] = mop_vreg_def(dst);
            ad.ops[1] = mop_vreg_use(base); ad.ops[2] = mop_vreg_use(off);
            emit(c, ad);
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = mips32_mem_bytes(inst->ty);
            bool is_fp = (mips32_rclass(inst->ty) == MREG_CLASS_FP);
            if (inst->align > 0u && inst->align < w && w > 1u) {
                /* Strict alignment on MIPS32: byte-copy through aligned transfer slot. */
                uint32_t sl = get_f64_xfer_slot(c);
                MVReg saddr = new_gp(c);
                MInst fa = minst_make(MI_FRAME_ADDR, 4u, loc);
                fa.op_count = 3u; fa.ops[0] = mop_vreg_def(saddr); fa.ops[1] = mop_slot(sl); fa.ops[2] = mop_imm(0);
                emit(c, fa);
                emit_copy_bytes_mem(c, saddr, 0u, ptr, 0u, w, loc);
                MInst ld = minst_make(is_fp ? MI_RV32_FLD : MI_RV32_LD, w, loc);
                ld.is_signed = false;
                ld.op_count = 3u; ld.ops[0] = mop_vreg_def(dst);
                ld.ops[1] = mop_vreg_use(saddr); ld.ops[2] = mop_imm(0);
                emit(c, ld);
                return;
            }
            MInst ld = minst_make(is_fp ? MI_RV32_FLD : MI_RV32_LD, w, loc);
            ld.is_signed = false;
            ld.op_count = 3u; ld.ops[0] = mop_vreg_def(dst);
            ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
            emit(c, ld);
            return;
        }

        case PIR_OP_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = mips32_mem_bytes(inst->ty);
            bool is_fp = (mips32_rclass(inst->ty) == MREG_CLASS_FP);
            if (inst->align > 0u && inst->align < w && w > 1u) {
                uint32_t sl = get_f64_xfer_slot(c);
                MVReg saddr = new_gp(c);
                MInst fa = minst_make(MI_FRAME_ADDR, 4u, loc);
                fa.op_count = 3u; fa.ops[0] = mop_vreg_def(saddr); fa.ops[1] = mop_slot(sl); fa.ops[2] = mop_imm(0);
                emit(c, fa);
                MInst st = minst_make(is_fp ? MI_RV32_FST : MI_RV32_ST, w, loc);
                st.op_count = 3u; st.ops[0] = mop_vreg_use(val);
                st.ops[1] = mop_vreg_use(saddr); st.ops[2] = mop_imm(0);
                emit(c, st);
                emit_copy_bytes_mem(c, ptr, 0u, saddr, 0u, w, loc);
                return;
            }
            MInst st = minst_make(is_fp ? MI_RV32_FST : MI_RV32_ST, w, loc);
            st.op_count = 3u; st.ops[0] = mop_vreg_use(val);
            st.ops[1] = mop_vreg_use(ptr); st.ops[2] = mop_imm(0);
            emit(c, st);
            return;
        }

        case PIR_OP_FENCE: {
            MInst f = minst_make(MI_RV32_FENCE, 4u, loc);
            f.aux_id = (uint32_t)inst->order;
            emit(c, f);
            return;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = mips32_mem_bytes(inst->ty);
            if (inst->order == PIR_ORDER_SEQ_CST) {
                MInst f0 = minst_make(MI_RV32_FENCE, 4u, loc);
                f0.aux_id = (uint32_t)PIR_ORDER_SEQ_CST;
                emit(c, f0);
            }
            MInst ld = minst_make(MI_RV32_LD, w, loc);
            ld.is_signed = false;
            ld.op_count = 3u; ld.ops[0] = mop_vreg_def(dst);
            ld.ops[1] = mop_vreg_use(ptr); ld.ops[2] = mop_imm(0);
            emit(c, ld);
            if (inst->order == PIR_ORDER_ACQUIRE || inst->order == PIR_ORDER_SEQ_CST) {
                MInst f1 = minst_make(MI_RV32_FENCE, 4u, loc);
                f1.aux_id = (uint32_t)PIR_ORDER_ACQUIRE;
                emit(c, f1);
            }
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = mips32_mem_bytes(inst->ty);
            if (inst->order == PIR_ORDER_RELEASE || inst->order == PIR_ORDER_SEQ_CST) {
                MInst f0 = minst_make(MI_RV32_FENCE, 4u, loc);
                f0.aux_id = (uint32_t)PIR_ORDER_RELEASE;
                emit(c, f0);
            }
            MInst st = minst_make(MI_RV32_ST, w, loc);
            st.op_count = 3u; st.ops[0] = mop_vreg_use(val);
            st.ops[1] = mop_vreg_use(ptr); st.ops[2] = mop_imm(0);
            emit(c, st);
            if (inst->order == PIR_ORDER_SEQ_CST) {
                MInst f1 = minst_make(MI_RV32_FENCE, 4u, loc);
                f1.aux_id = (uint32_t)PIR_ORDER_SEQ_CST;
                emit(c, f1);
            }
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            uint8_t w = mips32_mem_bytes(inst->ty);
            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = MIPS_T0;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = MIPS_T1;
            MVReg p_val = new_gp(c); c->mf->vregs.data[p_val].fixed_preg = MIPS_T2;

            emit_copy(c, p_ptr, ptr, 4u, loc);
            emit_copy(c, p_val, val, 4u, loc);

            MInst rmw = minst_make(MI_RV32_ATOMIC_RMW, w, loc);
            rmw.aux_id   = (uint32_t)inst->rmw_op;
            rmw.aux_id2  = (uint32_t)inst->order;
            rmw.op_count = 3u;
            rmw.ops[0]   = mop_vreg_def_ec(p_old);
            rmw.ops[1]   = mop_vreg_use(p_ptr);
            rmw.ops[2]   = mop_vreg_use(p_val);
            emit(c, rmw);

            emit_copy(c, dst, p_old, 4u, loc);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg old_v = c->val_vreg[inst->results[0]];
            MVReg ok_v  = c->val_vreg[inst->results[1]];
            MVReg ptr   = mat_op(c, &inst->operands[0], loc);
            MVReg exp_v = mat_op(c, &inst->operands[1], loc);
            MVReg des_v = mat_op(c, &inst->operands[2], loc);
            uint8_t w   = mips32_mem_bytes(inst->ty);
            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = MIPS_T0;
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = MIPS_T1;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = MIPS_T2;
            MVReg p_exp = new_gp(c); c->mf->vregs.data[p_exp].fixed_preg = MIPS_T3;
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = MIPS_T4;

            emit_copy(c, p_ptr, ptr, 4u, loc);
            emit_copy(c, p_exp, exp_v, 4u, loc);
            emit_copy(c, p_des, des_v, 4u, loc);

            MInst cas = minst_make(MI_RV32_ATOMIC_CAS, w, loc);
            cas.aux_id   = (uint32_t)inst->order;
            cas.aux_id2  = (uint32_t)inst->fail_order;
            cas.op_count = 5u;
            cas.ops[0]   = mop_vreg_def_ec(p_old);
            cas.ops[1]   = mop_vreg_def_ec(p_ok);
            cas.ops[2]   = mop_vreg_use(p_ptr);
            cas.ops[3]   = mop_vreg_use(p_exp);
            cas.ops[4]   = mop_vreg_use(p_des);
            emit(c, cas);

            emit_copy(c, old_v, p_old, 4u, loc);
            emit_copy(c, ok_v, p_ok, 4u, loc);
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            MInst vs = minst_make(MI_VA_START, 4u, loc);
            vs.op_count = 1u; vs.ops[0] = mop_vreg_use(ap);
            emit(c, vs);
            return;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            isel_call(c, inst, loc);
            return;

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_b = c->pir_to_mblk[inst->targets[0].target];
            MInst j = minst_make(MI_RV32_J, 4u, loc);
            j.op_count = 1u; j.ops[0] = mop_block(dst_b);
            emit(c, j);
            mfunc_add_edge(c->mf, c->cur_mblk, dst_b);
            return;
        }

        case PIR_OP_BR: {
            MVReg cond = normalize_int(c, mat_op(c, &inst->operands[0], loc),
                                       pir_type_scalar(PIR_SCALAR_I8), false, loc);
            uint32_t t_blk = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_blk = resolve_edge_target(c, &inst->targets[1], loc);
            MInst br = minst_make(MI_RV32_BCC, 4u, loc);
            br.op_count = 4u; br.ops[0] = mop_cond(MCOND_NE);
            br.ops[1] = mop_vreg_use(cond); br.ops[2] = mop_preg_use(MIPS_ZERO);
            br.ops[3] = mop_block(t_blk);
            emit(c, br);
            MInst jf = minst_make(MI_RV32_J, 4u, loc);
            jf.op_count = 1u; jf.ops[0] = mop_block(f_blk);
            emit(c, jf);
            mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
            mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
            return;
        }

        case PIR_OP_SWITCH: {
            MVReg val = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, true, loc);
            uint32_t nc = inst->switch_case_count;
            uint32_t def_b = resolve_edge_target(c, &inst->targets[0], loc);

            bool use_tbl = false;
            int64_t min_k = 0, max_k = 0;
            if (nc >= 4u) {
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint32_t raw = (uint32_t)(inst->switch_cases[k].is_negative
                                              ? (UINT64_C(0) - inst->switch_cases[k].case_lo)
                                              : inst->switch_cases[k].case_lo);
                    int64_t sv = (inst->ty.u.scalar == PIR_SCALAR_I8)  ? (int64_t)(int8_t)raw
                               : (inst->ty.u.scalar == PIR_SCALAR_I16) ? (int64_t)(int16_t)raw
                                                                       : (int64_t)(int32_t)raw;
                    if (k == 0u || sv < min_k) min_k = sv;
                    if (k == 0u || sv > max_k) max_k = sv;
                }
                if (max_k >= min_k && (uint64_t)(max_k - min_k) < 128u) {
                    use_tbl = true;
                }
            }

            if (use_tbl) {
                uint32_t span = (uint32_t)(max_k - min_k) + 1u;
                uint32_t *targs = (uint32_t *)malloc(span * sizeof(uint32_t));
                if (!targs) abort();
                for (uint32_t i = 0u; i < span; ++i) targs[i] = def_b;
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint32_t raw = (uint32_t)(inst->switch_cases[k].is_negative
                                              ? (UINT64_C(0) - inst->switch_cases[k].case_lo)
                                              : inst->switch_cases[k].case_lo);
                    int64_t sv = (inst->ty.u.scalar == PIR_SCALAR_I8)  ? (int64_t)(int8_t)raw
                               : (inst->ty.u.scalar == PIR_SCALAR_I16) ? (int64_t)(int16_t)raw
                                                                       : (int64_t)(int32_t)raw;
                    uint32_t tb = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    targs[(uint32_t)(sv - min_k)] = tb;
                }
                uint32_t jt_id = mfunc_add_jtable(c->mf, min_k, span, targs, def_b);
                MVReg p_val = new_gp(c);
                c->mf->vregs.data[p_val].fixed_preg = MIPS_T0;
                emit_copy(c, p_val, val, 4u, loc);
                MInst st = minst_make(MI_RV32_SWITCH_TBL, 4u, loc);
                st.op_count = 3u;
                st.ops[0] = mop_vreg_use(p_val);
                st.ops[1] = mop_jtable(jt_id);
                st.ops[2] = mop_block(def_b);
                emit(c, st);
                mfunc_add_edge(c->mf, c->cur_mblk, def_b);
                for (uint32_t i = 0u; i < span; ++i) {
                    mfunc_add_edge(c->mf, c->cur_mblk, targs[i]);
                }
                free(targs);
                return;
            }

            for (uint32_t k = 0u; k < nc; ++k) {
                uint32_t raw = (uint32_t)(inst->switch_cases[k].is_negative
                                          ? (UINT64_C(0) - inst->switch_cases[k].case_lo)
                                          : inst->switch_cases[k].case_lo);
                int32_t sv = (inst->ty.u.scalar == PIR_SCALAR_I8)  ? (int32_t)(int8_t)raw
                           : (inst->ty.u.scalar == PIR_SCALAR_I16) ? (int32_t)(int16_t)raw
                                                                   : (int32_t)raw;
                MVReg kv = new_gp(c);
                emit_li(c, kv, sv, loc);
                uint32_t tb = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                MInst br = minst_make(MI_RV32_BCC, 4u, loc);
                br.op_count = 4u; br.ops[0] = mop_cond(MCOND_EQ);
                br.ops[1] = mop_vreg_use(val); br.ops[2] = mop_vreg_use(kv); br.ops[3] = mop_block(tb);
                emit(c, br);
                mfunc_add_edge(c->mf, c->cur_mblk, tb);
            }
            MInst jd = minst_make(MI_RV32_J, 4u, loc);
            jd.op_count = 1u; jd.ops[0] = mop_block(def_b);
            emit(c, jd);
            mfunc_add_edge(c->mf, c->cur_mblk, def_b);
            return;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_slot != UINT32_MAX) {
                MVReg base = new_gp(c);
                MInst fa = minst_make(MI_FRAME_ADDR, 4u, loc);
                fa.op_count = 3u; fa.ops[0] = mop_vreg_def(base);
                fa.ops[1] = mop_slot(c->multi_ret_slot); fa.ops[2] = mop_imm(0);
                emit(c, fa);

                uint32_t rg = 0u, rf = 0u;
                uint64_t offs[4];
                emit_multi_ret_offsets(c, &c->fn->cabi_ret, offs);
                uint32_t agg_al = c->fn->cabi_ret.agg_align > 0u ? c->fn->cabi_ret.agg_align : 1u;
                MVReg loaded[4];
                MPReg dst_pr[4];
                uint8_t lw[4];
                for (uint32_t k = 0u; k < c->fn->cabi_ret.reg_count; ++k) {
                    PirType rt = c->fn->cabi_ret.regs[k];
                    bool is_fp = (mips32_rclass(rt) == MREG_CLASS_FP);
                    uint8_t mw = mips32_mem_bytes(rt);
                    lw[k] = mips32_vreg_bytes(rt);
                    loaded[k] = new_vreg_for_type(c, rt);
                    dst_pr[k] = is_fp ? MIPS_FP(rf++ * 2u) : MIPS_GP(2u + rg++);
                    bool unaligned = (mw > 1u) && ((offs[k] % mw) != 0u || agg_al < mw);
                    if (unaligned) {
                        uint32_t sl = get_f64_xfer_slot(c);
                        MVReg saddr = new_gp(c);
                        MInst sfa = minst_make(MI_FRAME_ADDR, 4u, loc);
                        sfa.op_count = 3u; sfa.ops[0] = mop_vreg_def(saddr);
                        sfa.ops[1] = mop_slot(sl); sfa.ops[2] = mop_imm(0);
                        emit(c, sfa);
                        emit_copy_bytes_mem(c, saddr, 0u, base, offs[k], mw, loc);
                        MInst ld = minst_make(MI_LOAD_SLOT, mw, loc);
                        ld.op_count = 2u; ld.ops[0] = mop_vreg_def(loaded[k]); ld.ops[1] = mop_slot(sl);
                        emit(c, ld);
                    } else {
                        MInst ld = minst_make(is_fp ? MI_RV32_FLD : MI_RV32_LD, mw, loc);
                        ld.is_signed = false;
                        ld.op_count = 3u; ld.ops[0] = mop_vreg_def(loaded[k]);
                        ld.ops[1] = mop_vreg_use(base); ld.ops[2] = mop_imm((int64_t)offs[k]);
                        emit(c, ld);
                    }
                }
                for (uint32_t k = 0u; k < c->fn->cabi_ret.reg_count; ++k) {
                    MInst cp = minst_make(MI_COPY, lw[k], loc);
                    cp.op_count = 2u; cp.ops[0] = mop_preg_def(dst_pr[k]); cp.ops[1] = mop_vreg_use(loaded[k]);
                    emit(c, cp);
                }
            } else if (c->fn->cabi_ret.kind == PIR_CABI_RET_SRET_RAX && c->sret_vreg != MVREG_NONE) {
                MInst cp = minst_make(MI_COPY, 4u, loc);
                cp.op_count = 2u; cp.ops[0] = mop_preg_def(MIPS_V0); cp.ops[1] = mop_vreg_use(c->sret_vreg);
                emit(c, cp);
            } else if (inst->operand_count == 1u) {
                MVReg rv = mat_op(c, &inst->operands[0], loc);
                if (inst->ty.kind == PIR_TYPE_SCALAR &&
                    (inst->ty.u.scalar == PIR_SCALAR_I8 || inst->ty.u.scalar == PIR_SCALAR_I16)) {
                    if ((c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u) {
                        rv = normalize_int(c, rv, inst->ty, true, loc);
                    } else if ((c->fn->attrs & PIR_FATTR_RET_ZEROEXT) != 0u) {
                        rv = normalize_int(c, rv, inst->ty, false, loc);
                    }
                }
                MPReg rpreg = (mips32_rclass(inst->ty) == MREG_CLASS_FP) ? MIPS_FP(0u) : MIPS_V0;
                MInst cp = minst_make(MI_COPY, mips32_vreg_bytes(inst->ty), loc);
                cp.op_count = 2u; cp.ops[0] = mop_preg_def(rpreg); cp.ops[1] = mop_vreg_use(rv);
                emit(c, cp);
            }
            MInst ret = minst_make(MI_RV32_RET, 4u, loc);
            emit(c, ret);
            return;
        }

        case PIR_OP_TRAP: {
            MInst tr = minst_make(MI_RV32_UNIMP, 4u, loc);
            emit(c, tr);
            return;
        }

        case PIR_OP_UNREACHABLE:
            return;

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_POPCNT: case PIR_OP_BSWAP:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF: case PIR_OP_VA_COPY: case PIR_OP_VA_END:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "MIPS32 ISel: unexpected unlegalized opcode %d", (int)inst->op);
            return;
    }
}

bool pir_mips32_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                          const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);

    Mips32ISelCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod            = mod;
    ctx.fn             = fn;
    ctx.target         = target;
    ctx.mf             = out_mf;
    ctx.diag           = diag;
    ctx.multi_ret_slot = UINT32_MAX;
    ctx.f64_xfer_slot  = UINT32_MAX;
    ctx.sret_vreg      = MVREG_NONE;

    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;
    ctx.val_vreg    = nv ? (MVReg *)malloc(nv * sizeof(MVReg)) : NULL;
    ctx.pir_to_mblk = nb ? (uint32_t *)malloc(nb * sizeof(uint32_t)) : NULL;
    if ((nv && !ctx.val_vreg) || (nb && !ctx.pir_to_mblk)) abort();

    for (uint32_t v = 0u; v < nv; ++v) {
        ctx.val_vreg[v] = new_vreg_for_type(&ctx, fn->values.data[v].type);
    }

    PirCfg cfg;
    pir_cfg_build(&cfg, fn);
    uint32_t *blk_order = nb ? (uint32_t *)malloc(nb * sizeof(uint32_t)) : NULL;
    bool *seen = nb ? (bool *)calloc(nb, sizeof(bool)) : NULL;
    if (nb && (!blk_order || !seen)) abort();
    uint32_t ord_len = 0u;
    for (uint32_t i = 0u; i < cfg.rpo_len; ++i) {
        uint32_t b = cfg.rpo[i];
        if (b < nb && !seen[b]) {
            seen[b] = true;
            blk_order[ord_len++] = b;
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        if (!seen[b]) blk_order[ord_len++] = b;
    }
    free(seen);
    pir_cfg_destroy(&cfg);

    for (uint32_t i = 0u; i < ord_len; ++i) {
        uint32_t pb = blk_order[i];
        ctx.pir_to_mblk[pb] = mfunc_new_block(out_mf, fn->blocks.data[pb].label);
    }

    if (nb > 0u) {
        ctx.cur_mblk = ctx.pir_to_mblk[0];
        bool has_multi_out = (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
        uint32_t p_start = 0u;
        if (has_multi_out && fn->param_count > 0u) {
            uint64_t rsz = fn->cabi_ret.agg_size > 0u ? fn->cabi_ret.agg_size : 8u;
            if (rsz < 8u) rsz = 8u;
            uint32_t ral = fn->cabi_ret.agg_align > 0u ? fn->cabi_ret.agg_align : 4u;
            if (ral < 4u) ral = 4u;
            ctx.multi_ret_slot = mfunc_add_slot(out_mf, rsz, ral, false);
            if (fn->params[0].val_id != PIR_INVALID_ID) {
                MInst fa = minst_make(MI_FRAME_ADDR, 4u, 0u);
                fa.op_count = 3u;
                fa.ops[0] = mop_vreg_def(ctx.val_vreg[fn->params[0].val_id]);
                fa.ops[1] = mop_slot(ctx.multi_ret_slot);
                fa.ops[2] = mop_imm(0);
                emit(&ctx, fa);
            }
            p_start = 1u;
        }

        uint32_t gp_idx    = 0u;
        uint32_t fp_idx    = 0u;
        bool     fp_locked = false;
        uint64_t in_stk_off = 16u;

        for (uint32_t i = p_start; i < fn->param_count; ++i) {
            const PirParamDecl *pd = &fn->params[i];
            PirType pt = pd->type;
            MVReg dst = (pd->val_id != PIR_INVALID_ID) ? ctx.val_vreg[pd->val_id] : MVREG_NONE;

            if (pd->abi_byval_size > 0u) {
                fp_locked = true;
                uint32_t al = pd->abi_byval_align >= 8u ? 8u : 4u;
                uint32_t nwords = (uint32_t)((pd->abi_byval_size + 3u) / 4u);
                uint32_t start_slot = 0u;
                if (gp_idx < 4u) {
                    if (al >= 8u && (gp_idx & 1u) != 0u) gp_idx++;
                    start_slot = gp_idx;
                } else {
                    in_stk_off = align_up_u64(in_stk_off, al);
                    start_slot = (uint32_t)(in_stk_off / 4u);
                }
                MVReg base_v = (dst != MVREG_NONE) ? dst : new_gp(&ctx);
                if (start_slot < 4u || dst != MVREG_NONE) {
                    MInst ia = minst_make(MI_INARG_ADDR, 4u, 0u);
                    ia.op_count = 2u; ia.ops[0] = mop_vreg_def(base_v);
                    ia.ops[1] = mop_imm((int64_t)start_slot * 4);
                    emit(&ctx, ia);
                    for (uint32_t w = 0u; w < nwords && (start_slot + w) < 4u; ++w) {
                        MInst st = minst_make(MI_RV32_ST, 4u, 0u);
                        st.op_count = 3u;
                        st.ops[0] = mop_preg_use(MIPS_GP(4u + start_slot + w));
                        st.ops[1] = mop_vreg_use(base_v);
                        st.ops[2] = mop_imm((int64_t)w * 4);
                        emit(&ctx, st);
                    }
                }
                uint32_t end_slot = start_slot + nwords;
                gp_idx = (end_slot < 4u) ? end_slot : 4u;
                if ((uint64_t)end_slot * 4u > in_stk_off) {
                    in_stk_off = (uint64_t)end_slot * 4u;
                }
                continue;
            }

            if (pt.kind == PIR_TYPE_SCALAR && pt.u.scalar == PIR_SCALAR_F32) {
                if (!fp_locked && fp_idx < 2u) {
                    MPReg src_p = MIPS_FP(12u + fp_idx * 2u);
                    fp_idx++;
                    if (gp_idx < 4u) gp_idx++;
                    if (dst != MVREG_NONE) {
                        out_mf->vregs.data[dst].hint_preg = src_p;
                        MInst cp = minst_make(MI_COPY, 4u, 0u);
                        cp.op_count = 2u; cp.ops[0] = mop_vreg_def(dst); cp.ops[1] = mop_preg_use(src_p);
                        emit(&ctx, cp);
                    }
                } else {
                    fp_locked = true;
                    if (gp_idx < 4u) {
                        MPReg src_p = MIPS_GP(4u + gp_idx++);
                        if (dst != MVREG_NONE) {
                            MInst mv = minst_make(MI_RV32_FMV_W_X, 4u, 0u);
                            mv.op_count = 2u; mv.ops[0] = mop_vreg_def(dst); mv.ops[1] = mop_preg_use(src_p);
                            emit(&ctx, mv);
                        }
                    } else {
                        if (dst != MVREG_NONE) {
                            MInst ld = minst_make(MI_LOAD_INARG, 4u, 0u);
                            ld.op_count = 2u; ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_imm((int64_t)in_stk_off);
                            emit(&ctx, ld);
                        }
                        in_stk_off += 4u;
                    }
                }
            } else if (pt.kind == PIR_TYPE_SCALAR && pt.u.scalar == PIR_SCALAR_F64) {
                if (gp_idx < 4u && (gp_idx & 1u) != 0u) gp_idx++;
                if (!fp_locked && fp_idx < 2u) {
                    MPReg src_p = MIPS_FP(12u + fp_idx * 2u);
                    fp_idx++;
                    gp_idx = (gp_idx + 2u <= 4u) ? (gp_idx + 2u) : 4u;
                    if (dst != MVREG_NONE) {
                        out_mf->vregs.data[dst].hint_preg = src_p;
                        MInst cp = minst_make(MI_COPY, 8u, 0u);
                        cp.op_count = 2u; cp.ops[0] = mop_vreg_def(dst); cp.ops[1] = mop_preg_use(src_p);
                        emit(&ctx, cp);
                    }
                } else {
                    fp_locked = true;
                    if (gp_idx + 2u <= 4u) {
                        MPReg pw0 = MIPS_GP(4u + gp_idx);
                        MPReg pw1 = MIPS_GP(4u + gp_idx + 1u);
                        gp_idx += 2u;
                        if (dst != MVREG_NONE) {
                            uint32_t sl = get_f64_xfer_slot(&ctx);
                            MVReg addr = new_gp(&ctx);
                            MInst fa = minst_make(MI_FRAME_ADDR, 4u, 0u);
                            fa.op_count = 3u; fa.ops[0] = mop_vreg_def(addr); fa.ops[1] = mop_slot(sl); fa.ops[2] = mop_imm(0);
                            emit(&ctx, fa);
                            MInst s0 = minst_make(MI_RV32_ST, 4u, 0u);
                            s0.op_count = 3u; s0.ops[0] = mop_preg_use(pw0); s0.ops[1] = mop_vreg_use(addr); s0.ops[2] = mop_imm(0);
                            emit(&ctx, s0);
                            MInst s1 = minst_make(MI_RV32_ST, 4u, 0u);
                            s1.op_count = 3u; s1.ops[0] = mop_preg_use(pw1); s1.ops[1] = mop_vreg_use(addr); s1.ops[2] = mop_imm(4);
                            emit(&ctx, s1);
                            MInst ld = minst_make(MI_LOAD_SLOT, 8u, 0u);
                            ld.op_count = 2u; ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_slot(sl);
                            emit(&ctx, ld);
                        }
                    } else {
                        gp_idx = 4u;
                        in_stk_off = align_up_u64(in_stk_off, 8u);
                        if (dst != MVREG_NONE) {
                            MInst ld = minst_make(MI_LOAD_INARG, 8u, 0u);
                            ld.op_count = 2u; ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_imm((int64_t)in_stk_off);
                            emit(&ctx, ld);
                        }
                        in_stk_off += 8u;
                    }
                }
            } else {
                fp_locked = true;
                if (pd->abi_stack_align >= 8u && gp_idx < 4u && (gp_idx & 1u) != 0u) {
                    gp_idx++;
                }
                if (gp_idx < 4u && !pd->abi_force_stack) {
                    MPReg src_p = MIPS_GP(4u + gp_idx++);
                    if (dst != MVREG_NONE) {
                        out_mf->vregs.data[dst].hint_preg = src_p;
                        MInst cp = minst_make(MI_COPY, 4u, 0u);
                        cp.op_count = 2u; cp.ops[0] = mop_vreg_def(dst); cp.ops[1] = mop_preg_use(src_p);
                        emit(&ctx, cp);
                    } else if (i == 0u && fn->cabi_ret.kind == PIR_CABI_RET_SRET_RAX) {
                        dst = new_gp(&ctx);
                        MInst cp = minst_make(MI_COPY, 4u, 0u);
                        cp.op_count = 2u; cp.ops[0] = mop_vreg_def(dst); cp.ops[1] = mop_preg_use(src_p);
                        emit(&ctx, cp);
                    }
                } else {
                    uint64_t al = (pd->abi_stack_align > 4u) ? (uint64_t)pd->abi_stack_align : 4u;
                    in_stk_off = align_up_u64(in_stk_off, al);
                    if (dst != MVREG_NONE) {
                        MInst ld = minst_make(MI_LOAD_INARG, 4u, 0u);
                        ld.op_count = 2u; ld.ops[0] = mop_vreg_def(dst); ld.ops[1] = mop_imm((int64_t)in_stk_off);
                        emit(&ctx, ld);
                    }
                    in_stk_off += 4u;
                }
                if (i == 0u && fn->cabi_ret.kind == PIR_CABI_RET_SRET_RAX) {
                    ctx.sret_vreg = dst;
                }
            }
        }

        out_mf->va_fixed_gp          = gp_idx;
        out_mf->va_fixed_fp          = fp_idx;
        out_mf->va_fixed_stack_bytes = in_stk_off;
    }

    for (uint32_t i = 0u; i < ord_len; ++i) {
        uint32_t pb = blk_order[i];
        const PirBlock *blk = &fn->blocks.data[pb];
        ctx.cur_mblk = ctx.pir_to_mblk[pb];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            isel_inst(&ctx, &fn->insts.data[blk->insts.data[j]]);
            if (diag->error_count > 0u) break;
        }
        if (diag->error_count > 0u) break;
    }

    free(blk_order);
    free(ctx.val_vreg);
    free(ctx.pir_to_mblk);
    return diag->error_count == 0u;
}
