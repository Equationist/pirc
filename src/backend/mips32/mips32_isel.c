/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * MIPS 32-bit (MIPS32r2 BE/LE, O32 ABI) Instruction Selection (LIR -> MIR).
 *
 * Reuses MI_RV32_* opcodes with MIPS_GP / MIPS_FP physical registers.
 * Supports both Big-Endian (mips-unknown-elf) and Little-Endian (mipsel-unknown-elf).
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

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
            case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST: return 0u;
        }
    }
    return 4u;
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

    PirIselIntAnalysis   ia;
    MVReg               *val_vreg;
    uint32_t            *alloca_slot;
    uint32_t            *pir_to_mblk;
    const PirInst      **val_def;
    uint32_t            *val_def_blk;
    uint32_t            *use_count;
    uint8_t             *skip_inst;
    uint8_t             *load_signed_ext;
    uint32_t            *val_demanded;
    uint8_t             *ext_elided;
    uint8_t             *val_u16_bounded;
    uint32_t             cur_pblk;
    uint32_t             cur_mblk;
    uint32_t             f64_xfer_slot;
    MVReg                sret_vreg;
} Mips32ISelCtx;

static bool mips32_is_icmp(PirOpcode op) {
    return op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U;
}

static bool mips32_is_fcmp(PirOpcode op) {
    return op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE;
}

static bool mips32_eval_const_u32(const Mips32ISelCtx *c, const PirOperand *op, uint32_t *out_val) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out_val = pir_isel_eval_imm_u32(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && c->val_def && op->u.val < c->fn->values.len) {
        const PirInst *d = c->val_def[op->u.val];
        if (d && d->op == PIR_OP_CONST && d->operands[0].kind == PIR_OPER_IMM_INT) {
            *out_val = pir_isel_eval_imm_u32(&d->operands[0]);
            return true;
        }
    }
    return false;
}

static bool mips32_is_pow2_bit(uint32_t v, uint32_t *out_bit) {
    if (v == 0u || (v & (v - 1u)) != 0u) return false;
    uint32_t k = 0u;
    while ((v >> k) > 1u) k++;
    *out_bit = k;
    return true;
}

static PirValueId mips32_ia_canon(const Mips32ISelCtx *c, PirValueId v) {
    if (c->ia.val_alias && v < c->ia.nv) return c->ia.val_alias[v];
    return v;
}

static bool mips32_is_already_zext_subword(const Mips32ISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w != 1u && w != 2u) return false;
    uint32_t mask = (w == 1u) ? 0xFFu : 0xFFFFu;
    if (op->kind == PIR_OPER_IMM_INT) return pir_isel_eval_imm_u32(op) <= mask;
    if (op->kind != PIR_OPER_VAL || !c->val_def || op->u.val >= c->fn->values.len) return false;
    PirValueId cv = mips32_ia_canon(c, op->u.val);
    if (c->ia.props && cv < c->ia.nv && pir_vprop_has_zext(c->ia.props[cv], w)) return true;
    const PirInst *d = c->val_def[cv];
    if (!d) return false;
    uint32_t diid = (uint32_t)(d - c->fn->insts.data);
    switch ((unsigned)d->op) {
        case PIR_OP_LOAD:
            return mips32_mem_bytes(d->ty) <= w && !(c->load_signed_ext && c->load_signed_ext[diid]);
        case PIR_OP_ATOMIC_LOAD:
            return mips32_mem_bytes(d->ty) <= w;
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            return true;
        case PIR_OP_ZEXT:
            if (c->ext_elided && c->ext_elided[diid]) return false;
            return mips32_mem_bytes(d->operands[0].type) <= w;
        case PIR_OP_AND: {
            uint32_t m = 0u;
            return (mips32_eval_const_u32(c, &d->operands[1], &m) && m <= mask) ||
                   (mips32_eval_const_u32(c, &d->operands[0], &m) && m <= mask);
        }
        case PIR_OP_CONST:
            return d->operands[0].kind == PIR_OPER_IMM_INT &&
                   pir_isel_eval_imm_u32(&d->operands[0]) <= mask;
        default:
            return false;
    }
}

static bool mips32_is_already_sext_subword(const Mips32ISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w != 1u && w != 2u) return false;
    int32_t smin = (w == 1u) ? INT8_MIN : INT16_MIN;
    int32_t smax = (w == 1u) ? INT8_MAX : INT16_MAX;
    if (op->kind == PIR_OPER_IMM_INT) {
        int32_t v = (int32_t)pir_isel_eval_imm_u32(op);
        return v >= smin && v <= smax;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def || op->u.val >= c->fn->values.len) return false;
    PirValueId cv = mips32_ia_canon(c, op->u.val);
    if (c->ia.props && cv < c->ia.nv && pir_vprop_has_sext(c->ia.props[cv], w)) return true;
    const PirInst *d = c->val_def[cv];
    if (!d) return false;
    uint32_t diid = (uint32_t)(d - c->fn->insts.data);
    if (d->op == PIR_OP_LOAD && c->load_signed_ext && c->load_signed_ext[diid] &&
        mips32_mem_bytes(d->ty) <= w) return true;
    if (d->op == PIR_OP_SEXT && !(c->ext_elided && c->ext_elided[diid]) &&
        mips32_mem_bytes(d->operands[0].type) <= w) return true;
    if (d->op == PIR_OP_CONST && d->operands[0].kind == PIR_OPER_IMM_INT) {
        int32_t v = (int32_t)pir_isel_eval_imm_u32(&d->operands[0]);
        return v >= smin && v <= smax;
    }
    if (w == 2u && mips32_is_already_zext_subword(c, op, 1u)) return true;
    return false;
}

static bool mips32_is_bool_val(const Mips32ISelCtx *c, const PirOperand *op) {
    if (op->kind != PIR_OPER_VAL || !c->val_def) return false;
    const PirInst *d = c->val_def[op->u.val];
    return d && (mips32_is_icmp(d->op) || mips32_is_fcmp(d->op));
}

static int32_t mips32_norm_imm32(uint32_t raw, PirType ty, bool is_signed) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_I8) {
        return is_signed ? (int32_t)(int8_t)(uint8_t)raw : (int32_t)(raw & 0xFFu);
    }
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_I16) {
        return is_signed ? (int32_t)(int16_t)(uint16_t)raw : (int32_t)(raw & 0xFFFFu);
    }
    return (int32_t)raw;
}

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

static uint32_t get_f64_xfer_slot(Mips32ISelCtx *c) {
    if (c->f64_xfer_slot == UINT32_MAX) {
        c->f64_xfer_slot = mfunc_add_slot(c->mf, 8u, 8u, false);
    }
    return c->f64_xfer_slot;
}

static void emit_copy(Mips32ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_li(Mips32ISelCtx *c, MVReg dst, int32_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_RV32_LI, 4u, loc, mop_vreg_def(dst), mop_imm((int64_t)val)));
}

static void emit_imm_fp(Mips32ISelCtx *c, MVReg dst, uint64_t bits, uint8_t width, uint32_t loc) {
    if (width == 4u) {
        uint32_t b32 = (uint32_t)(bits & 0xFFFFFFFFu);
        if (b32 == 0u) {
            emit(c, minst_make_2(MI_RV32_FMV_W_X, 4u, loc, mop_vreg_def(dst), mop_preg_use(MIPS_ZERO)));
            return;
        }
        MVReg gp = new_gp(c);
        emit_li(c, gp, (int32_t)b32, loc);
        emit(c, minst_make_2(MI_RV32_FMV_W_X, 4u, loc, mop_vreg_def(dst), mop_vreg_use(gp)));
    } else {
        emit(c, minst_make_2(MI_RV32_LOAD_IMM_F64, 8u, loc, mop_vreg_def(dst), mop_imm((int64_t)bits)));
    }
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls, bool *out_use_got) {
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_func = sm.is_func; *out_is_tls = sm.is_tls; *out_use_got = sm.use_got;
}

static void emit_sym_addr(Mips32ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false, use_got = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls, &use_got);

    MVReg base = (offset != 0) ? new_gp(c) : dst;
    emit(c, minst_make_2(is_tls ? MI_RV32_TLS_ADDR : MI_RV32_SYM_ADDR, 4u, loc,
        mop_vreg_def(base), mop_sym(name, 0, is_func, is_tls, use_got)));

    if (offset != 0) {
        int32_t off32 = (int32_t)offset;
        if (fits_simm16(off32)) {
            MInst ad = minst_make_3(MI_RV32_ADDI, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_imm(off32));
            emit(c, ad);
        } else {
            MVReg off_r = new_gp(c);
            emit_li(c, off_r, off32, loc);
            emit(c, minst_make_3(MI_RV32_ADD, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off_r)));
        }
    }
}

static MVReg mat_op(Mips32ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, (int32_t)pir_isel_eval_imm_u32(op), loc);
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
        case PIR_OPER_UNDEF: {
            PirOperand z = pir_isel_undef_to_zero_op(op);
            return mat_op(c, &z, loc);
        }
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            abort();
    }
    abort();
}

static MVReg emit_sext_sub(Mips32ISelCtx *c, MVReg src, uint8_t bits, uint32_t loc) {
    MVReg r = new_gp(c);
    MInst e = minst_make_2(MI_T2_EXT, (uint8_t)(bits / 8u), loc, mop_vreg_def(r), mop_vreg_use(src));
    e.is_signed = true;
    emit(c, e);
    return r;
}

static MVReg emit_zext_sub(Mips32ISelCtx *c, MVReg src, uint8_t bits, uint32_t loc) {
    MVReg r = new_gp(c);
    emit(c, minst_make_3(MI_RV32_ANDI, 4u, loc,
        mop_vreg_def(r), mop_vreg_use(src), mop_imm(bits == 8u ? 0xFF : 0xFFFF)));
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

static MVReg mat_norm_int(Mips32ISelCtx *c, const PirOperand *op, PirType ty, bool is_signed, uint32_t loc) {
    if (op->kind == PIR_OPER_IMM_INT) {
        MVReg r = new_gp(c);
        emit_li(c, r, mips32_norm_imm32(pir_isel_eval_imm_u32(op), ty, is_signed), loc);
        return r;
    }
    if (ty.kind == PIR_TYPE_SCALAR &&
        (ty.u.scalar == PIR_SCALAR_I8 || ty.u.scalar == PIR_SCALAR_I16)) {
        uint8_t w = (ty.u.scalar == PIR_SCALAR_I8) ? 1u : 2u;
        if (!is_signed && mips32_is_already_zext_subword(c, op, w)) {
            return mat_op(c, op, loc);
        }
        if (is_signed && mips32_is_already_sext_subword(c, op, w)) {
            return mat_op(c, op, loc);
        }
    }
    return normalize_int(c, mat_op(c, op, loc), ty, is_signed, loc);
}

static void mips32_resolve_addr(Mips32ISelCtx *c, const PirOperand *op,
                                uint32_t *out_slot, MVReg *out_base, int64_t *out_off, uint32_t loc) {
    *out_slot = UINT32_MAX;
    *out_base = MVREG_NONE;
    *out_off  = 0;
    if (op->kind == PIR_OPER_VAL) {
        PirValueId v = op->u.val;
        if (c->alloca_slot && c->alloca_slot[v] != UINT32_MAX) {
            *out_slot = c->alloca_slot[v];
            return;
        }
        PirIselConstPtrChain chain;
        pir_isel_trace_const_ptr_chain(c->fn, NULL, NULL, v,
                                       -32768, 32767, NULL, NULL, NULL, &chain);
        if (chain.steps > 0u) {
            if (c->alloca_slot && c->alloca_slot[chain.base_val] != UINT32_MAX) {
                *out_slot = c->alloca_slot[chain.base_val];
                *out_off  = chain.disp;
                return;
            }
            const PirOperand *bop = &c->fn->insts.data[chain.chain_iids[chain.steps - 1u]].operands[0];
            *out_base = mat_op(c, bop, loc);
            *out_off  = chain.disp;
            return;
        }
    }
    *out_base = mat_op(c, op, loc);
}

static void emit_mips32_aligned_load(Mips32ISelCtx *c, MVReg dst, const PirOperand *ptr_op,
                                     uint8_t w, bool is_fp, bool is_signed, uint32_t loc) {
    uint32_t slot = UINT32_MAX;
    MVReg base = MVREG_NONE;
    int64_t off = 0;
    mips32_resolve_addr(c, ptr_op, &slot, &base, &off, loc);
    if (slot != UINT32_MAX) {
        MInst ld = (off != 0)
            ? minst_make_3(MI_LOAD_SLOT, w, loc, mop_vreg_def(dst), mop_slot(slot), mop_imm(off))
            : minst_make_2(MI_LOAD_SLOT, w, loc, mop_vreg_def(dst), mop_slot(slot));
        ld.is_signed = is_signed;
        emit(c, ld);
    } else {
        MInst ld = minst_make_3(is_fp ? MI_RV32_FLD : MI_RV32_LD, w, loc,
            mop_vreg_def(dst), mop_vreg_use(base), mop_imm(off));
        ld.is_signed = is_signed;
        emit(c, ld);
    }
}

static void emit_bcc_trap(Mips32ISelCtx *c, MCond cond, MVReg rs1, MVReg rs2, uint32_t loc) {
    uint32_t trap_blk = mfunc_new_block(c->mf, "trap");
    uint32_t ok_blk   = mfunc_new_block(c->mf, "ok");

    emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
        mop_cond(cond), mop_vreg_use(rs1), (rs2 == MVREG_NONE) ? mop_preg_use(MIPS_ZERO) : mop_vreg_use(rs2), mop_block(trap_blk)));

    emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(ok_blk)));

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
        MInst lb = minst_make_3(MI_RV32_LD, 1u, loc,
            mop_vreg_def(b), mop_vreg_use(src_base), mop_imm((int64_t)(src_off + bi)));
        lb.is_signed = false;
        emit(c, lb);
        emit(c, minst_make_3(MI_RV32_ST, 1u, loc,
            mop_vreg_use(b), mop_vreg_use(dst_base), mop_imm((int64_t)(dst_off + bi))));
    }
}

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((Mips32ISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(Mips32ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

static uint32_t resolve_edge_target(Mips32ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->pir_to_mblk, &c->cur_mblk,
                                        c->val_vreg, bt, MI_RV32_J, loc, mat_op_cb, c);
}

static void emit_f64_to_gp_pair(Mips32ISelCtx *c, MVReg fval, MVReg *out_w0, MVReg *out_w1, uint32_t loc) {
    uint32_t sl = get_f64_xfer_slot(c);
    emit(c, minst_make_2(MI_STORE_SLOT, 8u, loc, mop_vreg_use(fval), mop_slot(sl)));
    MVReg addr = new_gp(c);
    emit(c, minst_make_3(MI_FRAME_ADDR, 4u, loc, mop_vreg_def(addr), mop_slot(sl), mop_imm(0)));
    *out_w0 = new_gp(c);
    *out_w1 = new_gp(c);
    emit(c, minst_make_3(MI_RV32_LD, 4u, loc, mop_vreg_def(*out_w0), mop_vreg_use(addr), mop_imm(0)));
    emit(c, minst_make_3(MI_RV32_LD, 4u, loc, mop_vreg_def(*out_w1), mop_vreg_use(addr), mop_imm(4)));
}

static void mips32_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    *out_rc    = mips32_rclass(ty);
    *out_bytes = mips32_vreg_bytes(ty);
}

/* Load an unaligned 32-bit word of `nbytes` (1..4) from `base + off`, zero-padded in trailing bytes. */
static MVReg load_byval_word(Mips32ISelCtx *c, MVReg base, uint64_t off, uint64_t rem,
                             uint32_t base_align, uint32_t loc) {
    if (rem >= 4u && base_align >= 4u && (off % 4u) == 0u && fits_simm16((int64_t)off)) {
        MVReg w = new_gp(c);
        emit(c, minst_make_3(MI_RV32_LD, 4u, loc, mop_vreg_def(w), mop_vreg_use(base), mop_imm((int64_t)off)));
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
            emit(c, minst_make_3(MI_RV32_ADD, 4u, loc,
                mop_vreg_def(ptr), mop_vreg_use(base), mop_vreg_use(ov)));
            boff = 0;
        }
        MVReg bv = new_gp(c);
        MInst lb = minst_make_3(MI_RV32_LD, 1u, loc, mop_vreg_def(bv), mop_vreg_use(ptr), mop_imm(boff));
        lb.is_signed = false;
        emit(c, lb);
        uint32_t sh = c->target->is_big_endian ? (uint32_t)((3u - bi) * 8u) : (uint32_t)(bi * 8u);
        MVReg sv = bv;
        if (sh > 0u) {
            sv = new_gp(c);
            emit(c, minst_make_3(MI_RV32_SLLI, 4u, loc,
                mop_vreg_def(sv), mop_vreg_use(bv), mop_imm((int64_t)sh)));
        }
        MVReg nxt = new_gp(c);
        emit(c, minst_make_3(MI_RV32_OR, 4u, loc, mop_vreg_def(nxt), mop_vreg_use(acc), mop_vreg_use(sv)));
        acc = nxt;
    }
    return acc;
}

static void isel_call(Mips32ISelCtx *c, const PirInst *inst, uint32_t loc) {
    bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);

    c->mf->has_calls = true;

    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    PirType ret_ty                 = inst->ty;
    bool is_variadic               = csig.is_variadic;
    uint32_t fixed_params          = csig.fixed_count;
    const PirParamDecl *callee_params = csig.params;
    uint32_t callee_param_count    = csig.param_count;

    uint32_t nargs = inst->operand_count - 1u;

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

    for (uint32_t i = 0u; i < nargs; ++i) {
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
                stk_off = pir_frame_align_up_u64(stk_off, al);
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

        MVReg v = mat_op(c, aop, loc);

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
                    emit(c, minst_make_2(MI_RV32_FMV_X_W, 4u, loc, mop_vreg_def(gv), mop_vreg_use(v)));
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
                    stk_off = pir_frame_align_up_u64(stk_off, 8u);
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
                stk_off = pir_frame_align_up_u64(stk_off, al);
                pl->in_reg  = false;
                pl->stk_off = stk_off;
                stk_off += 4u;
            }
        }
    }

    uint64_t call_out_bytes = pir_frame_align_up_u64(stk_off, 16u);
    if (call_out_bytes > c->mf->max_out_args_bytes) {
        c->mf->max_out_args_bytes = call_out_bytes;
    }

    if (call_out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 4u, loc, mop_imm((int64_t)call_out_bytes)));
    }

    /* Emit stack outgoing stores first. */
    for (uint32_t i = 0u; i < nargs; ++i) {
        const CallArgPlan *pl = &plans[i];
        if (pl->is_byval_inline) {
            for (uint32_t w = 0u; w < pl->byval_nwords; ++w) {
                uint32_t slot = pl->byval_start_slot + w;
                if (slot >= 4u) {
                    MInst st = minst_make_2(MI_STORE_OUTARG, 4u, loc,
                        mop_vreg_use(pl->byval_words[w]), mop_imm((int64_t)slot * 4));
                    emit(c, st);
                }
            }
        } else if (!pl->in_reg) {
            emit(c, minst_make_2(MI_STORE_OUTARG, pl->width, loc,
                mop_vreg_use(pl->vreg), mop_imm((int64_t)pl->stk_off)));
        }
    }

    /* Indirect call target in $25 ($t9) (MIPS PIC/standard convention, never $a0..$a3!). */
    if (is_ind) {
        emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(MIPS_T9), mop_vreg_use(ind_target_v)));
    }

    /* Copy register arguments into $a0..$a3 and $f12/$f14. */
    for (uint32_t i = 0u; i < nargs; ++i) {
        CallArgPlan *pl = &plans[i];
        if (pl->is_byval_inline) {
            for (uint32_t w = 0u; w < pl->byval_nwords; ++w) {
                uint32_t slot = pl->byval_start_slot + w;
                if (slot < 4u) {
                    MInst cp = minst_make_2(MI_COPY, 4u, loc,
                        mop_preg_def(MIPS_GP(4u + slot)), mop_vreg_use(pl->byval_words[w]));
                    emit(c, cp);
                }
            }
            free(pl->byval_words);
        } else if (pl->in_reg) {
            emit(c, minst_make_2(MI_COPY, pl->is_f64_gp ? 4u : pl->width, loc,
                mop_preg_def(pl->preg), mop_vreg_use(pl->vreg)));
            if (pl->is_f64_gp) {
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(pl->preg_hi), mop_vreg_use(pl->vreg_hi)));
            }
        }
    }
    free(plans);

    if (is_ind) {
        MInst call = minst_make_1(MI_RV32_CALL_IND, 4u, loc, mop_preg_use(MIPS_T9));
        call.is_call  = true;
        emit(c, call);
    } else {
        const PirFunction *cal = &c->mod->funcs.data[inst->operands[0].u.sym.id];
        MInst call = minst_make_1(MI_RV32_CALL, 4u, loc, mop_sym(cal->name, 0, true, false, false));
        call.is_call  = true;
        emit(c, call);
    }

    if (call_out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 4u, loc, mop_imm((int64_t)call_out_bytes)));
    }

    /* Multi-value return ($v0:$v1 for GP, $f0:$f2 for FP). */
    uint32_t rc = pir_inst_result_count(inst);
    if (rc >= 2u) {
        if (rc > 2u) rc = 2u;
        uint32_t rg = 0u, rf = 0u;
        for (uint32_t k = 0u; k < rc; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            PirType rt = (rvid != PIR_INVALID_ID) ? c->fn->values.data[rvid].type
                       : csig.callee_fn  ? pir_fn_ret_type(csig.callee_fn, k)
                       : csig.callee_sig ? pir_sig_ret_type(csig.callee_sig, k)
                       : pir_type_scalar(PIR_SCALAR_I32);
            bool is_fp = (mips32_rclass(rt) == MREG_CLASS_FP);
            MPReg pr = is_fp ? MIPS_FP(rf++ * 2u) : MIPS_GP(2u + rg++);
            if (rvid != PIR_INVALID_ID) {
                emit(c, minst_make_2(MI_COPY, mips32_vreg_bytes(rt), loc,
                    mop_vreg_def(c->val_vreg[rvid]), mop_preg_use(pr)));
            }
        }
        return;
    }

    if (inst->results[0] != PIR_INVALID_ID &&
        !(ret_ty.kind == PIR_TYPE_SCALAR && ret_ty.u.scalar == PIR_SCALAR_VOID)) {
        MVReg dst = c->val_vreg[inst->results[0]];
        MPReg rpreg = (mips32_rclass(ret_ty) == MREG_CLASS_FP) ? MIPS_FP(0u) : MIPS_V0;
        emit(c, minst_make_2(MI_COPY, mips32_vreg_bytes(ret_ty), loc, mop_vreg_def(dst), mop_preg_use(rpreg)));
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
                emit_li(c, dst, (int32_t)pir_isel_eval_imm_u32(&inst->operands[0]), loc);
            }
            return;
        }

        case PIR_OP_COPY: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, mips32_vreg_bytes(inst->ty), loc);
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
                if (!is_add && inst->operands[0].kind == PIR_OPER_IMM_INT &&
                    pir_isel_eval_imm_u32(&inst->operands[0]) == 0u) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_3(MI_RV32_SUB, 4u, loc,
                        mop_vreg_def(dst), mop_preg_use(MIPS_ZERO), mop_vreg_use(rhs)));
                    return;
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    int32_t imm = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                    int64_t adj = is_add ? (int64_t)imm : -(int64_t)imm;
                    if (fits_simm16(adj)) {
                        emit(c, minst_make_3(MI_RV32_ADDI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(adj)));
                        return;
                    }
                }
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst mi = minst_make_3(is_add ? MI_RV32_ADD : MI_RV32_SUB, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, mi);
                return;
            }

            MVReg lhs = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, trap_s, loc);
            MVReg rhs = normalize_int(c, mat_op(c, &inst->operands[1], loc), inst->ty, trap_s, loc);
            emit(c, minst_make_3(is_add ? MI_RV32_ADD : MI_RV32_SUB, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));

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
                emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                    mop_vreg_def(x1), mop_vreg_use(is_add ? dst : lhs), mop_vreg_use(is_add ? lhs : rhs)));
                emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                    mop_vreg_def(x2), mop_vreg_use(is_add ? dst : lhs), mop_vreg_use(is_add ? rhs : dst)));
                emit(c, minst_make_3(MI_RV32_AND, 4u, loc,
                    mop_vreg_def(x3), mop_vreg_use(x1), mop_vreg_use(x2)));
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

            emit(c, minst_make_3(MI_RV32_MUL, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));

            if (!trap_s && !trap_u) return;

            if (sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16) {
                uint8_t bits = (sc == PIR_SCALAR_I8) ? 8u : 16u;
                MVReg chk = trap_s ? emit_sext_sub(c, dst, bits, loc) : emit_zext_sub(c, dst, bits, loc);
                emit_bcc_trap(c, MCOND_NE, dst, chk, loc);
            } else if (trap_u) {
                MVReg hi = new_gp(c);
                MInst mh = minst_make_3(MI_RV32_MULHU, 4u, loc,
                    mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, mh);
                emit_bcc_trap(c, MCOND_NE, hi, MVREG_NONE, loc);
            } else {
                MVReg hi = new_gp(c), sgn = new_gp(c);
                emit(c, minst_make_3(MI_RV32_MULH, 4u, loc,
                    mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_SRAI, 4u, loc,
                    mop_vreg_def(sgn), mop_vreg_use(dst), mop_imm(31)));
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
            MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                mop_vreg_def(rlo), mop_vreg_def(rhi), mop_vreg_use(lhs), mop_vreg_use(rhs));
            mw.is_signed = (inst->op == PIR_OP_MUL_WIDE_S);
            emit(c, mw);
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
                    emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                        mop_vreg_def(d1), mop_vreg_use(lhs), mop_vreg_use(cmin)));
                    emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                        mop_vreg_def(d2), mop_vreg_use(rhs), mop_vreg_use(cm1)));
                    emit(c, minst_make_3(MI_RV32_OR, 4u, loc,
                        mop_vreg_def(both), mop_vreg_use(d1), mop_vreg_use(d2)));
                    emit_bcc_trap(c, MCOND_EQ, both, MVREG_NONE, loc);
                }
            }

            if (is_s && (inst->flags & PIR_FLAG_WRAP) && inst->ty.u.scalar == PIR_SCALAR_I32) {
                /* Guard INT32_MIN / -1 explicitly since MIPS hardware div is UNPREDICTABLE on overflow. */
                MVReg cmin = new_gp(c), cm1 = new_gp(c);
                MVReg d1 = new_gp(c), d2 = new_gp(c), both = new_gp(c);
                emit_li(c, cmin, INT32_MIN, loc);
                emit_li(c, cm1, -1, loc);
                emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                    mop_vreg_def(d1), mop_vreg_use(lhs), mop_vreg_use(cmin)));
                emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                    mop_vreg_def(d2), mop_vreg_use(rhs), mop_vreg_use(cm1)));
                emit(c, minst_make_3(MI_RV32_OR, 4u, loc,
                    mop_vreg_def(both), mop_vreg_use(d1), mop_vreg_use(d2)));

                uint32_t ovf_blk = mfunc_new_block(c->mf, "div_ovf");
                uint32_t nrm_blk = mfunc_new_block(c->mf, "div_nrm");
                uint32_t dn_blk  = mfunc_new_block(c->mf, "div_dn");

                emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                    mop_cond(MCOND_EQ), mop_vreg_use(both), mop_preg_use(MIPS_ZERO), mop_block(ovf_blk)));
                emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(nrm_blk)));
                mfunc_add_edge(c->mf, c->cur_mblk, ovf_blk);
                mfunc_add_edge(c->mf, c->cur_mblk, nrm_blk);

                c->cur_mblk = ovf_blk;
                emit_li(c, dst, is_rem ? 0 : INT32_MIN, loc);
                emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(dn_blk)));
                mfunc_add_edge(c->mf, ovf_blk, dn_blk);

                c->cur_mblk = nrm_blk;
                emit(c, minst_make_3(is_rem ? MI_RV32_REM : MI_RV32_DIV, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(dn_blk)));
                mfunc_add_edge(c->mf, nrm_blk, dn_blk);

                c->cur_mblk = dn_blk;
                return;
            }

            MOpcode dop = is_s ? (is_rem ? MI_RV32_REM : MI_RV32_DIV)
                               : (is_rem ? MI_RV32_REMU : MI_RV32_DIVU);
            emit(c, minst_make_3(dop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t uimm = pir_isel_eval_imm_u32(&inst->operands[1]);
                if (fits_uimm16(uimm)) {
                    MOpcode iop = (inst->op == PIR_OP_AND) ? MI_RV32_ANDI
                                : (inst->op == PIR_OP_OR)  ? MI_RV32_ORI : MI_RV32_XORI;
                    emit(c, minst_make_3(iop, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)uimm)));
                    return;
                }
            }
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MOpcode rop = (inst->op == PIR_OP_AND) ? MI_RV32_AND
                        : (inst->op == PIR_OP_OR)  ? MI_RV32_OR : MI_RV32_XOR;
            emit(c, minst_make_3(rop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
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
                uint32_t sh = pir_isel_eval_imm_u32(&inst->operands[1]);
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
                emit(c, minst_make_3(sop, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)sh)));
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
                emit(c, minst_make_3(MI_RV32_ANDI, 4u, loc,
                    mop_vreg_def(m), mop_vreg_use(rhs), mop_imm((int64_t)(bits - 1u))));
                rhs = m;
            }
            MOpcode sop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLL
                        : (inst->op == PIR_OP_SHR) ? MI_RV32_SRL : MI_RV32_SRA;
            emit(c, minst_make_3(sop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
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
            emit(c, minst_make_3(op, w, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_FNEG:
        case PIR_OP_FABS:
        case PIR_OP_FSQRT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MOpcode fop = (inst->op == PIR_OP_FNEG) ? MI_RV32_FNEG
                        : (inst->op == PIR_OP_FABS) ? MI_RV32_FABS : MI_RV32_FSQRT;
            emit(c, minst_make_2(fop, mips32_vreg_bytes(inst->ty), loc, mop_vreg_def(dst), mop_vreg_use(src)));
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
            MVReg lhs = mat_norm_int(c, &inst->operands[0], inst->ty, is_s, loc);

            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int32_t imm = mips32_norm_imm32(pir_isel_eval_imm_u32(&inst->operands[1]), inst->ty, is_s);
                if ((inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) && imm == 0) {
                    emit(c, minst_make_2(inst->op == PIR_OP_CMP_EQ ? MI_RV32_SEQZ : MI_RV32_SNEZ, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs)));
                    return;
                }
                if (inst->op == PIR_OP_CMP_LT_S && fits_simm16(imm)) {
                    emit(c, minst_make_3(MI_RV32_SLTI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                    return;
                }
                if (inst->op == PIR_OP_CMP_GE_S && fits_simm16(imm)) {
                    MVReg t = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_SLTI, 4u, loc, mop_vreg_def(t), mop_vreg_use(lhs), mop_imm(imm)));
                    emit(c, minst_make_3(MI_RV32_XORI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
                    return;
                }
                if (inst->op == PIR_OP_CMP_LT_U && imm >= 0 && imm <= 32767) {
                    emit(c, minst_make_3(MI_RV32_SLTIU, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                    return;
                }
                if (inst->op == PIR_OP_CMP_GE_U && imm >= 0 && imm <= 32767) {
                    MVReg t = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_SLTIU, 4u, loc, mop_vreg_def(t), mop_vreg_use(lhs), mop_imm(imm)));
                    emit(c, minst_make_3(MI_RV32_XORI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
                    return;
                }
            }

            MVReg rhs = mat_norm_int(c, &inst->operands[1], inst->ty, is_s, loc);

            if (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) {
                MVReg xr = new_gp(c);
                emit(c, minst_make_3(MI_RV32_XOR, 4u, loc,
                    mop_vreg_def(xr), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_2(inst->op == PIR_OP_CMP_EQ ? MI_RV32_SEQZ : MI_RV32_SNEZ, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(xr)));
            } else if (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LT_U) {
                emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            } else if (inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GT_U) {
                emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(rhs), mop_vreg_use(lhs)));
            } else if (inst->op == PIR_OP_CMP_LE_S || inst->op == PIR_OP_CMP_LE_U) {
                MVReg t = new_gp(c);
                emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 4u, loc,
                    mop_vreg_def(t), mop_vreg_use(rhs), mop_vreg_use(lhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
            } else {
                MVReg t = new_gp(c);
                emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 4u, loc,
                    mop_vreg_def(t), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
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
            MOpcode fop = MI_RV32_FEQ;
            MVReg lhs = a, rhs = b;
            uint32_t aux = 0u; /* bit0: invert(movf), bit1: c.ueq */
            switch ((unsigned)inst->op) {
                case PIR_OP_FCMP_OEQ: fop = MI_RV32_FEQ; aux = 0u; break;
                case PIR_OP_FCMP_UNE: fop = MI_RV32_FEQ; aux = 1u; break;
                case PIR_OP_FCMP_UEQ: fop = MI_RV32_FEQ; aux = 2u; break;
                case PIR_OP_FCMP_ONE: fop = MI_RV32_FEQ; aux = 3u; break;
                case PIR_OP_FCMP_OLT: fop = MI_RV32_FLT; aux = 0u; break;
                case PIR_OP_FCMP_UGE: fop = MI_RV32_FLT; aux = 1u; break;
                case PIR_OP_FCMP_OLE: fop = MI_RV32_FLE; aux = 0u; break;
                case PIR_OP_FCMP_UGT: fop = MI_RV32_FLE; aux = 1u; break;
                case PIR_OP_FCMP_OGT: fop = MI_RV32_FLT; lhs = b; rhs = a; aux = 0u; break;
                case PIR_OP_FCMP_ULE: fop = MI_RV32_FLT; lhs = b; rhs = a; aux = 1u; break;
                case PIR_OP_FCMP_OGE: fop = MI_RV32_FLE; lhs = b; rhs = a; aux = 0u; break;
                case PIR_OP_FCMP_ULT: fop = MI_RV32_FLE; lhs = b; rhs = a; aux = 1u; break;
                default: break;
            }
            MInst fc = minst_make_3(fop, w, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
            fc.aux_id = aux;
            emit(c, fc);
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_fp = (mips32_rclass(inst->ty) == MREG_CLASS_FP);
            uint8_t w = mips32_vreg_bytes(inst->ty);

            /* Fast bit-test select: select(cmp_ne(and(x, 1<<k), 0), imm_C, 0) -> sll; sra 31; andi C!
             * Also fuse cmp_ne(x, 0) / cmp_eq(x, 0) directly into movn/movz without sltu $0, x! */
            if (!is_fp && inst->operands[0].kind == PIR_OPER_VAL && c->val_def && c->skip_inst) {
                const PirInst *cdef = c->val_def[inst->operands[0].u.val];
                if (cdef && c->skip_inst[(uint32_t)(cdef - c->fn->insts.data)] &&
                    (cdef->op == PIR_OP_CMP_NE || cdef->op == PIR_OP_CMP_EQ) &&
                    cdef->operands[1].kind == PIR_OPER_IMM_INT &&
                    pir_isel_eval_imm_u32(&cdef->operands[1]) == 0u) {
                    uint32_t tv_imm = 0u, fv_imm = 0u;
                    bool tv_const = mips32_eval_const_u32(c, &inst->operands[1], &tv_imm);
                    bool fv_const = mips32_eval_const_u32(c, &inst->operands[2], &fv_imm);
                    if (cdef->op == PIR_OP_CMP_NE && fv_const && fv_imm == 0u &&
                        tv_const && fits_uimm16(tv_imm) &&
                        cdef->operands[0].kind == PIR_OPER_VAL) {
                        const PirInst *adef = c->val_def[cdef->operands[0].u.val];
                        if (adef && adef->op == PIR_OP_AND &&
                            c->skip_inst[(uint32_t)(adef - c->fn->insts.data)]) {
                            uint32_t mask = 0u, bit = 0u;
                            PirOperand src_op = {0};
                            bool got = false;
                            if (mips32_eval_const_u32(c, &adef->operands[1], &mask) &&
                                mips32_is_pow2_bit(mask, &bit)) {
                                src_op = adef->operands[0]; got = true;
                            } else if (mips32_eval_const_u32(c, &adef->operands[0], &mask) &&
                                       mips32_is_pow2_bit(mask, &bit)) {
                                src_op = adef->operands[1]; got = true;
                            }
                            if (got) {
                                MVReg sv = mat_op(c, &src_op, loc);
                                MVReg mreg = new_gp(c);
                                if (bit == 31u) {
                                    emit(c, minst_make_3(MI_RV32_SRAI, 4u, loc,
                                        mop_vreg_def(mreg), mop_vreg_use(sv), mop_imm(31)));
                                } else {
                                    MVReg sh = new_gp(c);
                                    emit(c, minst_make_3(MI_RV32_SLLI, 4u, loc,
                                        mop_vreg_def(sh), mop_vreg_use(sv), mop_imm((int64_t)(31u - bit))));
                                    emit(c, minst_make_3(MI_RV32_SRAI, 4u, loc,
                                        mop_vreg_def(mreg), mop_vreg_use(sh), mop_imm(31)));
                                }
                                emit(c, minst_make_3(MI_RV32_ANDI, 4u, loc,
                                    mop_vreg_def(dst), mop_vreg_use(mreg), mop_imm((int64_t)tv_imm)));
                                return;
                            }
                        }
                    }
                    MVReg cond = mat_norm_int(c, &cdef->operands[0], cdef->ty, false, loc);
                    MVReg tv = mat_op(c, &inst->operands[cdef->op == PIR_OP_CMP_NE ? 1u : 2u], loc);
                    MVReg fv = mat_op(c, &inst->operands[cdef->op == PIR_OP_CMP_NE ? 2u : 1u], loc);
                    emit(c, minst_make_4(MI_T2_SELECT, w, loc,
                        mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv)));
                    return;
                }
            }

            MVReg cond = mat_op(c, &inst->operands[0], loc);
            if (!mips32_is_bool_val(c, &inst->operands[0])) {
                cond = normalize_int(c, cond, pir_type_scalar(PIR_SCALAR_I8), false, loc);
            }
            MVReg tv = mat_op(c, &inst->operands[1], loc);
            MVReg fv = mat_op(c, &inst->operands[2], loc);
            emit(c, minst_make_4(is_fp ? MI_T2_FSELECT : MI_T2_SELECT, w, loc,
                mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv)));
            return;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint32_t iid = (uint32_t)(inst - c->fn->insts.data);
            if (c->ext_elided && c->ext_elided[iid]) {
                emit_copy(c, dst, mat_op(c, &inst->operands[0], loc), 4u, loc);
                return;
            }
            PirScalarType src_sc = inst->operands[0].type.u.scalar;
            if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def && c->skip_inst) {
                const PirInst *ldef = c->val_def[inst->operands[0].u.val];
                if (ldef && ldef->op == PIR_OP_LOAD &&
                    c->skip_inst[(uint32_t)(ldef - c->fn->insts.data)]) {
                    uint8_t lw = mips32_mem_bytes(ldef->ty);
                    emit_mips32_aligned_load(c, dst, &ldef->operands[0], lw, false,
                                             inst->op == PIR_OP_SEXT, loc);
                    return;
                }
            }
            MVReg norm = mat_norm_int(c, &inst->operands[0], inst->operands[0].type,
                                      inst->op == PIR_OP_SEXT, loc);
            (void)src_sc;
            emit_copy(c, dst, norm, 4u, loc);
            return;
        }

        case PIR_OP_TRUNC:
        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, 4u, loc);
            return;
        }

        case PIR_OP_FPEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_RV32_FCVT_D_S, 8u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_FPTRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_RV32_FCVT_S_D, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_s = (inst->op == PIR_OP_SITOFP);
            MVReg src = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->operands[0].type, is_s, loc);
            emit(c, minst_make_2(is_s ? MI_RV32_FCVT_F_W : MI_RV32_FCVT_F_WU, mips32_vreg_bytes(inst->ty), loc,
                mop_vreg_def(dst), mop_vreg_use(src)));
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
                emit(c, minst_make_2(is_s ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, fw, loc,
                    mop_vreg_def(dst), mop_vreg_use(src)));
                return;
            }

            /* Promote f32 -> f64 for exact IEEE-754 bounds checks & clamping. */
            MVReg fd = src;
            if (fw == 4u) {
                fd = new_fp(c, 8u);
                emit(c, minst_make_2(MI_RV32_FCVT_D_S, 8u, loc, mop_vreg_def(fd), mop_vreg_use(src)));
            }

            if (inst->flags & PIR_FLAG_TRAP) {
                MVReg ord = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FEQ, 8u, loc,
                    mop_vreg_def(ord), mop_vreg_use(fd), mop_vreg_use(fd)));
                emit_bcc_trap(c, MCOND_EQ, ord, MVREG_NONE, loc);

                uint8_t dw = (dsc == PIR_SCALAR_I8) ? 1u : (dsc == PIR_SCALAR_I16) ? 2u : 4u;
                PirFptoiBounds b = pir_isel_fptoi_bounds(is_s, dw);
                MVReg fl = new_fp(c, 8u), fh = new_fp(c, 8u);
                emit_imm_fp(c, fl, b.lo_f64_bits, 8u, loc);
                emit_imm_fp(c, fh, b.hi_f64_bits, 8u, loc);
                MVReg bad_lo = new_gp(c), bad_hi = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FLE, 8u, loc,
                    mop_vreg_def(bad_lo), mop_vreg_use(fd), mop_vreg_use(fl)));
                emit_bcc_trap(c, MCOND_NE, bad_lo, MVREG_NONE, loc);
                emit(c, minst_make_3(MI_RV32_FLE, 8u, loc,
                    mop_vreg_def(bad_hi), mop_vreg_use(fh), mop_vreg_use(fd)));
                emit_bcc_trap(c, MCOND_NE, bad_hi, MVREG_NONE, loc);

                emit(c, minst_make_2(is_s ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(fd)));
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
            emit(c, minst_make_3(MI_RV32_FEQ, 8u, loc, mop_vreg_def(ord), mop_vreg_use(fd), mop_vreg_use(fd)));
            emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                mop_cond(MCOND_EQ), mop_vreg_use(ord), mop_preg_use(MIPS_ZERO), mop_block(blk_nan)));
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(blk_c1)));
            mfunc_add_edge(c->mf, c->cur_mblk, blk_nan);
            mfunc_add_edge(c->mf, c->cur_mblk, blk_c1);

            c->cur_mblk = blk_nan;
            emit_li(c, dst, 0, loc);
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(blk_dn)));
            mfunc_add_edge(c->mf, blk_nan, blk_dn);

            c->cur_mblk = blk_c1;
            MVReg fl = new_fp(c, 8u), is_lo = new_gp(c);
            emit_imm_fp(c, fl, lo_f, 8u, loc);
            emit(c, minst_make_3(MI_RV32_FLE, 8u, loc,
                mop_vreg_def(is_lo), mop_vreg_use(fd), mop_vreg_use(fl)));
            emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                mop_cond(MCOND_NE), mop_vreg_use(is_lo), mop_preg_use(MIPS_ZERO), mop_block(blk_lo)));
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(blk_c2)));
            mfunc_add_edge(c->mf, blk_c1, blk_lo);
            mfunc_add_edge(c->mf, blk_c1, blk_c2);

            c->cur_mblk = blk_lo;
            emit_li(c, dst, lo_i, loc);
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(blk_dn)));
            mfunc_add_edge(c->mf, blk_lo, blk_dn);

            c->cur_mblk = blk_c2;
            MVReg fh = new_fp(c, 8u), is_hi = new_gp(c);
            emit_imm_fp(c, fh, hi_f, 8u, loc);
            emit(c, minst_make_3(MI_RV32_FLE, 8u, loc,
                mop_vreg_def(is_hi), mop_vreg_use(fh), mop_vreg_use(fd)));
            emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                mop_cond(MCOND_NE), mop_vreg_use(is_hi), mop_preg_use(MIPS_ZERO), mop_block(blk_hi)));
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(blk_ok)));
            mfunc_add_edge(c->mf, blk_c2, blk_hi);
            mfunc_add_edge(c->mf, blk_c2, blk_ok);

            c->cur_mblk = blk_hi;
            emit_li(c, dst, hi_i, loc);
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(blk_dn)));
            mfunc_add_edge(c->mf, blk_hi, blk_dn);

            c->cur_mblk = blk_ok;
            emit(c, minst_make_2(is_s ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(fd)));
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(blk_dn)));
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
                emit(c, minst_make_2(MI_RV32_FMV_W_X, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            } else {
                emit(c, minst_make_2(MI_RV32_FMV_X_W, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            }
            return;
        }

        case PIR_OP_ALLOCA_PTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint32_t sid = c->alloca_slot[inst->results[0]];
            emit(c, minst_make_3(MI_FRAME_ADDR, 4u, loc, mop_vreg_def(dst), mop_slot(sid), mop_imm(0)));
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

            emit(c, minst_make_3(MI_RV32_SUB, 4u, loc,
                mop_vreg_def(sp_sub), mop_vreg_use(sp_cur), mop_vreg_use(sz)));

            /* MIPS andi is unsigned 16-bit, so always load negative mask into reg. */
            emit_li(c, mr, -(int32_t)al, loc);
            emit(c, minst_make_3(MI_RV32_AND, 4u, loc,
                mop_vreg_def(sp_new), mop_vreg_use(sp_sub), mop_vreg_use(mr)));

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
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int32_t imm = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (inst->operands[0].kind == PIR_OPER_VAL && c->alloca_slot &&
                    c->alloca_slot[inst->operands[0].u.val] != UINT32_MAX) {
                    emit(c, minst_make_3(MI_FRAME_ADDR, 4u, loc,
                        mop_vreg_def(dst), mop_slot(c->alloca_slot[inst->operands[0].u.val]), mop_imm((int64_t)imm)));
                    return;
                }
                MVReg base = mat_op(c, &inst->operands[0], loc);
                if (fits_simm16(imm)) {
                    emit(c, minst_make_3(MI_RV32_ADDI, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_imm(imm)));
                    return;
                }
            }
            MVReg base = mat_op(c, &inst->operands[0], loc);
            MVReg off = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(MI_RV32_ADD, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off)));
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = mips32_mem_bytes(inst->ty);
            bool is_fp = (mips32_rclass(inst->ty) == MREG_CLASS_FP);
            uint32_t liid = (uint32_t)(inst - c->fn->insts.data);
            bool is_s = (!is_fp && c->load_signed_ext && c->load_signed_ext[liid] != 0u);
            if (inst->align > 0u && inst->align < w && w > 1u) {
                /* Strict alignment on MIPS32: byte-copy through aligned transfer slot. */
                MVReg ptr = mat_op(c, &inst->operands[0], loc);
                uint32_t sl = get_f64_xfer_slot(c);
                MVReg saddr = new_gp(c);
                emit(c, minst_make_3(MI_FRAME_ADDR, 4u, loc, mop_vreg_def(saddr), mop_slot(sl), mop_imm(0)));
                emit_copy_bytes_mem(c, saddr, 0u, ptr, 0u, w, loc);
                MInst ld = minst_make_3(is_fp ? MI_RV32_FLD : MI_RV32_LD, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(saddr), mop_imm(0));
                ld.is_signed = is_s;
                emit(c, ld);
                return;
            }
            emit_mips32_aligned_load(c, dst, &inst->operands[0], w, is_fp, is_s, loc);
            return;
        }

        case PIR_OP_STORE: {
            uint8_t w = mips32_mem_bytes(inst->ty);
            bool is_fp = (mips32_rclass(inst->ty) == MREG_CLASS_FP);
            if (inst->align > 0u && inst->align < w && w > 1u) {
                MVReg val = mat_op(c, &inst->operands[0], loc);
                MVReg ptr = mat_op(c, &inst->operands[1], loc);
                uint32_t sl = get_f64_xfer_slot(c);
                MVReg saddr = new_gp(c);
                emit(c, minst_make_3(MI_FRAME_ADDR, 4u, loc, mop_vreg_def(saddr), mop_slot(sl), mop_imm(0)));
                MInst st = minst_make_3(is_fp ? MI_RV32_FST : MI_RV32_ST, w, loc,
                    mop_vreg_use(val), mop_vreg_use(saddr), mop_imm(0));
                emit(c, st);
                emit_copy_bytes_mem(c, ptr, 0u, saddr, 0u, w, loc);
                return;
            }
            bool zero_store = (!is_fp && inst->operands[0].kind == PIR_OPER_IMM_INT &&
                               pir_isel_eval_imm_u32(&inst->operands[0]) == 0u);
            MOperand vop = zero_store ? mop_preg_use(MIPS_ZERO) : mop_vreg_use(mat_op(c, &inst->operands[0], loc));
            uint32_t slot = UINT32_MAX;
            MVReg base = MVREG_NONE;
            int64_t off = 0;
            mips32_resolve_addr(c, &inst->operands[1], &slot, &base, &off, loc);
            if (slot != UINT32_MAX) {
                MInst st = (off != 0)
                    ? minst_make_3(MI_STORE_SLOT, w, loc, vop, mop_slot(slot), mop_imm(off))
                    : minst_make_2(MI_STORE_SLOT, w, loc, vop, mop_slot(slot));
                emit(c, st);
            } else {
                emit(c, minst_make_3(is_fp ? MI_RV32_FST : MI_RV32_ST, w, loc,
                    vop, mop_vreg_use(base), mop_imm(off)));
            }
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
            MInst ld = minst_make_3(MI_RV32_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.is_signed = false;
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
            emit(c, minst_make_3(MI_RV32_ST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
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

            MInst rmw = minst_make_3(MI_RV32_ATOMIC_RMW, w, loc,
                mop_vreg_def_ec(p_old), mop_vreg_use(p_ptr), mop_vreg_use(p_val));
            rmw.aux_id   = (uint32_t)inst->rmw_op;
            rmw.aux_id2  = (uint32_t)inst->order;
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
            emit(c, minst_make_1(MI_VA_START, 4u, loc, mop_vreg_use(ap)));
            return;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            isel_call(c, inst, loc);
            return;

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_b = c->pir_to_mblk[inst->targets[0].target];
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(dst_b)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_b);
            return;
        }

        case PIR_OP_BR: {
            uint32_t t_blk = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_blk = resolve_edge_target(c, &inst->targets[1], loc);
            if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def && c->skip_inst) {
                const PirInst *cdef = c->val_def[inst->operands[0].u.val];
                if (cdef && c->skip_inst[(uint32_t)(cdef - c->fn->insts.data)]) {
                    if (mips32_is_icmp(cdef->op)) {
                        bool is_s = (cdef->op == PIR_OP_CMP_LT_S || cdef->op == PIR_OP_CMP_LE_S ||
                                     cdef->op == PIR_OP_CMP_GT_S || cdef->op == PIR_OP_CMP_GE_S);
                        MCond mc = pir_isel_icmp_to_mcond(cdef->op);
                        MVReg lhs = mat_norm_int(c, &cdef->operands[0], cdef->ty, is_s, loc);
                        if (cdef->operands[1].kind == PIR_OPER_IMM_INT) {
                            int32_t imm = mips32_norm_imm32(pir_isel_eval_imm_u32(&cdef->operands[1]), cdef->ty, is_s);
                            if (imm == 0) {
                                emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                                    mop_cond(mc), mop_vreg_use(lhs), mop_preg_use(MIPS_ZERO), mop_block(t_blk)));
                                emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_blk)));
                                mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
                                mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
                                return;
                            }
                            if ((mc == MCOND_LT || mc == MCOND_GE) && fits_simm16(imm)) {
                                emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                                    mop_vreg_use(lhs), mop_imm(imm), mop_cond(mc), mop_block(t_blk)));
                                emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_blk)));
                                mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
                                mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
                                return;
                            }
                            if ((mc == MCOND_CC || mc == MCOND_CS) && imm >= 0 && imm <= 32767) {
                                emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                                    mop_vreg_use(lhs), mop_imm(imm), mop_cond(mc), mop_block(t_blk)));
                                emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_blk)));
                                mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
                                mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
                                return;
                            }
                        }
                        MVReg rhs = mat_norm_int(c, &cdef->operands[1], cdef->ty, is_s, loc);
                        emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                            mop_cond(mc), mop_vreg_use(lhs), mop_vreg_use(rhs), mop_block(t_blk)));
                        emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_blk)));
                        mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
                        mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
                        return;
                    }
                    if (mips32_is_fcmp(cdef->op)) {
                        MVReg fa = mat_op(c, &cdef->operands[0], loc);
                        MVReg fb = mat_op(c, &cdef->operands[1], loc);
                        uint32_t unord = 0u;
                        MCond mc = pir_isel_fcmp_to_mcond(cdef->op, &unord);
                        MInst fbc = minst_make_4(MI_T2_FBC, mips32_vreg_bytes(cdef->ty), loc,
                            mop_vreg_use(fa), mop_vreg_use(fb), mop_cond(mc), mop_block(t_blk));
                        fbc.aux_id = unord;
                        emit(c, fbc);
                        emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_blk)));
                        mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
                        mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
                        return;
                    }
                }
            }
            MVReg cond = mat_op(c, &inst->operands[0], loc);
            if (!mips32_is_bool_val(c, &inst->operands[0])) {
                cond = normalize_int(c, cond, pir_type_scalar(PIR_SCALAR_I8), false, loc);
            }
            emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                mop_cond(MCOND_NE), mop_vreg_use(cond), mop_preg_use(MIPS_ZERO), mop_block(t_blk)));
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_blk)));
            mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
            mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
            return;
        }

        case PIR_OP_SWITCH: {
            MVReg val = normalize_int(c, mat_op(c, &inst->operands[0], loc), inst->ty, true, loc);
            uint32_t nc = inst->switch_case_count;
            uint32_t def_b = resolve_edge_target(c, &inst->targets[0], loc);

            PirSwitchPlan plan = pir_target_plan_switch(c->target, inst);
            if (plan.use_jtable) {
                uint32_t *cmblks = (uint32_t *)malloc((size_t)nc * sizeof(uint32_t));
                if (!cmblks) abort();
                for (uint32_t k = 0u; k < nc; ++k) {
                    cmblks[k] = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                }
                uint32_t jt_id = pir_isel_build_jtable(c->mf, inst, &plan, def_b, cmblks);
                free(cmblks);
                MVReg p_val = new_gp(c);
                c->mf->vregs.data[p_val].fixed_preg = MIPS_T0;
                emit_copy(c, p_val, val, 4u, loc);
                emit(c, minst_make_3(MI_RV32_SWITCH_TBL, 4u, loc,
                    mop_vreg_use(p_val), mop_jtable(jt_id), mop_block(def_b)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_b);
                const MJTable *jt = &c->mf->jtables.data[jt_id];
                for (uint32_t i = 0u; i < jt->num_entries; ++i) {
                    mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[i]);
                }
                return;
            }

            for (uint32_t k = 0u; k < nc; ++k) {
                int32_t sv = (int32_t)pir_isel_switch_case_s64(&inst->switch_cases[k], inst->ty);
                MVReg kv = new_gp(c);
                emit_li(c, kv, sv, loc);
                uint32_t tb = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                    mop_cond(MCOND_EQ), mop_vreg_use(val), mop_vreg_use(kv), mop_block(tb)));
                mfunc_add_edge(c->mf, c->cur_mblk, tb);
            }
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(def_b)));
            mfunc_add_edge(c->mf, c->cur_mblk, def_b);
            return;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_SRET_RAX && c->sret_vreg != MVREG_NONE) {
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(MIPS_V0), mop_vreg_use(c->sret_vreg)));
            } else if (inst->operand_count >= 2u) {
                uint32_t rc = inst->operand_count;
                if (rc > 2u) rc = 2u;
                uint32_t rg = 0u, rf = 0u;
                MVReg rvs[2] = { MVREG_NONE, MVREG_NONE };
                MPReg dst_pr[2];
                uint8_t lw[2];
                for (uint32_t k = 0u; k < rc; ++k) {
                    PirType rt = pir_fn_ret_type(c->fn, k);
                    bool is_fp = (mips32_rclass(rt) == MREG_CLASS_FP);
                    lw[k] = mips32_vreg_bytes(rt);
                    dst_pr[k] = is_fp ? MIPS_FP(rf++ * 2u) : MIPS_GP(2u + rg++);
                    rvs[k] = mat_op(c, &inst->operands[k], loc);
                }
                for (uint32_t k = 0u; k < rc; ++k) {
                    emit(c, minst_make_2(MI_COPY, lw[k], loc,
                        mop_preg_def(dst_pr[k]), mop_vreg_use(rvs[k])));
                }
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
                emit(c, minst_make_2(MI_COPY, mips32_vreg_bytes(inst->ty), loc,
                    mop_preg_def(rpreg), mop_vreg_use(rv)));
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

        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

        case PIR_OP_UNREACHABLE:
            return;

        case PIR_OP_ROTL:
        case PIR_OP_ROTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            bool is_rotl = (inst->op == PIR_OP_ROTL);
            uint32_t c_amt = 0u;
            if (mips32_eval_const_u32(c, &inst->operands[1], &c_amt)) {
                uint32_t sh = c_amt & 31u;
                if (is_rotl) sh = (32u - sh) & 31u;
                if (sh == 0u) {
                    emit_copy(c, dst, lhs, 4u, loc);
                } else {
                    MInst ro = minst_make_3(MI_RV32_SRLI, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)sh));
                    ro.aux_id = 1u; /* rotr */
                    emit(c, ro);
                }
            } else {
                MVReg cnt = mat_op(c, &inst->operands[1], loc);
                if (is_rotl) {
                    MVReg neg = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_SUB, 4u, loc,
                        mop_vreg_def(neg), mop_preg_use(MIPS_ZERO), mop_vreg_use(cnt)));
                    cnt = neg;
                }
                MInst ro = minst_make_3(MI_RV32_SRL, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(cnt));
                ro.aux_id = 1u; /* rotrv */
                emit(c, ro);
            }
            return;
        }

        case PIR_OP_CLZ: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = mips32_mem_bytes(inst->ty);
            MVReg src = mat_norm_int(c, &inst->operands[0], inst->ty, false, loc);
            MVReg res = (w < 4u) ? new_gp(c) : dst;
            MInst cl = minst_make_2(MI_T2_BITOP, 4u, loc, mop_vreg_def(res), mop_vreg_use(src));
            cl.aux_id = 0u; /* clz */
            emit(c, cl);
            if (w < 4u) {
                int32_t adj = (w == 1u) ? -24 : -16;
                emit(c, minst_make_3(MI_RV32_ADDI, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(res), mop_imm(adj)));
            }
            return;
        }

        case PIR_OP_CTZ: {
            /* Branchless CTZ via clz: 32 - clz((x - 1) & ~x [& mask]). */
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = mips32_mem_bytes(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MVReg xm1 = new_gp(c);
            emit(c, minst_make_3(MI_RV32_ADDI, 4u, loc, mop_vreg_def(xm1), mop_vreg_use(src), mop_imm(-1)));
            MVReg m1 = new_gp(c);
            emit_li(c, m1, -1, loc);
            MVReg nx = new_gp(c);
            emit(c, minst_make_3(MI_RV32_XOR, 4u, loc, mop_vreg_def(nx), mop_vreg_use(src), mop_vreg_use(m1)));
            MVReg t = new_gp(c);
            emit(c, minst_make_3(MI_RV32_AND, 4u, loc, mop_vreg_def(t), mop_vreg_use(xm1), mop_vreg_use(nx)));
            if (w < 4u) {
                MVReg tm = new_gp(c);
                emit(c, minst_make_3(MI_RV32_ANDI, 4u, loc,
                    mop_vreg_def(tm), mop_vreg_use(t), mop_imm(w == 1u ? 0xFF : 0xFFFF)));
                t = tm;
            }
            MVReg cl = new_gp(c);
            MInst ci = minst_make_2(MI_T2_BITOP, 4u, loc, mop_vreg_def(cl), mop_vreg_use(t));
            ci.aux_id = 0u; /* clz */
            emit(c, ci);
            MVReg k32 = new_gp(c);
            emit_li(c, k32, 32, loc);
            emit(c, minst_make_3(MI_RV32_SUB, 4u, loc, mop_vreg_def(dst), mop_vreg_use(k32), mop_vreg_use(cl)));
            return;
        }

        case PIR_OP_BSWAP: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = mips32_mem_bytes(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst bs = minst_make_2(MI_T2_BITOP, (w == 2u) ? 2u : 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(src));
            bs.aux_id = 2u; /* wsbh [; rotr 16] */
            emit(c, bs);
            return;
        }

        case PIR_OP_POPCNT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg x = mat_norm_int(c, &inst->operands[0], inst->ty, false, loc);
            MVReg c55 = new_gp(c); emit_li(c, c55, (int32_t)0x55555555u, loc);
            MVReg s1  = new_gp(c); emit(c, minst_make_3(MI_RV32_SRLI, 4u, loc, mop_vreg_def(s1), mop_vreg_use(x), mop_imm(1)));
            MVReg a1  = new_gp(c); emit(c, minst_make_3(MI_RV32_AND, 4u, loc, mop_vreg_def(a1), mop_vreg_use(s1), mop_vreg_use(c55)));
            MVReg x1  = new_gp(c); emit(c, minst_make_3(MI_RV32_SUB, 4u, loc, mop_vreg_def(x1), mop_vreg_use(x), mop_vreg_use(a1)));

            MVReg c33 = new_gp(c); emit_li(c, c33, (int32_t)0x33333333u, loc);
            MVReg l2  = new_gp(c); emit(c, minst_make_3(MI_RV32_AND, 4u, loc, mop_vreg_def(l2), mop_vreg_use(x1), mop_vreg_use(c33)));
            MVReg s2  = new_gp(c); emit(c, minst_make_3(MI_RV32_SRLI, 4u, loc, mop_vreg_def(s2), mop_vreg_use(x1), mop_imm(2)));
            MVReg r2  = new_gp(c); emit(c, minst_make_3(MI_RV32_AND, 4u, loc, mop_vreg_def(r2), mop_vreg_use(s2), mop_vreg_use(c33)));
            MVReg x2  = new_gp(c); emit(c, minst_make_3(MI_RV32_ADD, 4u, loc, mop_vreg_def(x2), mop_vreg_use(l2), mop_vreg_use(r2)));

            MVReg c0f = new_gp(c); emit_li(c, c0f, (int32_t)0x0F0F0F0Fu, loc);
            MVReg s4  = new_gp(c); emit(c, minst_make_3(MI_RV32_SRLI, 4u, loc, mop_vreg_def(s4), mop_vreg_use(x2), mop_imm(4)));
            MVReg t4  = new_gp(c); emit(c, minst_make_3(MI_RV32_ADD, 4u, loc, mop_vreg_def(t4), mop_vreg_use(x2), mop_vreg_use(s4)));
            MVReg x3  = new_gp(c); emit(c, minst_make_3(MI_RV32_AND, 4u, loc, mop_vreg_def(x3), mop_vreg_use(t4), mop_vreg_use(c0f)));

            MVReg c01 = new_gp(c); emit_li(c, c01, (int32_t)0x01010101u, loc);
            MVReg prod = new_gp(c); emit(c, minst_make_3(MI_RV32_MUL, 4u, loc, mop_vreg_def(prod), mop_vreg_use(x3), mop_vreg_use(c01)));
            emit(c, minst_make_3(MI_RV32_SRLI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(prod), mop_imm(24)));
            return;
        }

        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_ICVT_S: case PIR_OP_ICVT_U:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF: case PIR_OP_VA_COPY: case PIR_OP_VA_END:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_BITREV:
        case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "MIPS32 ISel: unexpected unlegalized opcode %d", (int)inst->op);
            return;
    }
}

static bool mips32_is_aligned_mem(const PirInst *ins) {
    uint8_t w = mips32_mem_bytes(ins->ty);
    return !(ins->align > 0u && ins->align < w && w > 1u);
}

static PirValueId mips32_canon_val(const PirValueId *alias, PirValueId v) {
    while (alias[v] != v) v = alias[v];
    return v;
}

static void mips32_recompute_uses(Mips32ISelCtx *c, const PirValueId *alias) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    memset(c->use_count, 0, (size_t)nv * sizeof(uint32_t));
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            uint32_t idx = blk->insts.data[j];
            if (c->skip_inst[idx]) continue;
            const PirInst *ins = &fn->insts.data[idx];
            /* Preserve operands of instructions fused into BR, SELECT, or LOAD/STORE. */
            if (ins->op == PIR_OP_BR && ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                const PirInst *cdef = c->val_def[ins->operands[0].u.val];
                if (cdef && c->skip_inst[(uint32_t)(cdef - fn->insts.data)]) {
                    for (uint32_t k = 0u; k < cdef->operand_count; ++k) {
                        if (cdef->operands[k].kind == PIR_OPER_VAL && cdef->operands[k].u.val < nv) {
                            c->use_count[mips32_canon_val(alias, cdef->operands[k].u.val)]++;
                        }
                    }
                }
            }
            if (ins->op == PIR_OP_SELECT && ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                const PirInst *cdef = c->val_def[ins->operands[0].u.val];
                if (cdef && c->skip_inst[(uint32_t)(cdef - fn->insts.data)]) {
                    if (cdef->operands[0].kind == PIR_OPER_VAL && cdef->operands[0].u.val < nv) {
                        const PirInst *adef = c->val_def[cdef->operands[0].u.val];
                        if (adef && adef->op == PIR_OP_AND &&
                            c->skip_inst[(uint32_t)(adef - fn->insts.data)]) {
                            for (uint32_t k = 0u; k < adef->operand_count; ++k) {
                                if (adef->operands[k].kind == PIR_OPER_VAL && adef->operands[k].u.val < nv) {
                                    c->use_count[mips32_canon_val(alias, adef->operands[k].u.val)]++;
                                }
                            }
                        } else {
                            c->use_count[mips32_canon_val(alias, cdef->operands[0].u.val)]++;
                        }
                    }
                }
            }
            if ((ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) && mips32_is_aligned_mem(ins)) {
                const PirOperand *pop = (ins->op == PIR_OP_LOAD) ? &ins->operands[0] : &ins->operands[1];
                if (pop->kind == PIR_OPER_VAL && pop->u.val < nv) {
                    const PirInst *pdef = c->val_def[mips32_canon_val(alias, pop->u.val)];
                    if (pdef && pdef->op == PIR_OP_PTR_ADD &&
                        c->skip_inst[(uint32_t)(pdef - fn->insts.data)] &&
                        pdef->operands[0].kind == PIR_OPER_VAL && pdef->operands[0].u.val < nv) {
                        c->use_count[mips32_canon_val(alias, pdef->operands[0].u.val)]++;
                    }
                }
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nv) {
                    c->use_count[mips32_canon_val(alias, ins->operands[k].u.val)]++;
                }
            }
            uint32_t nt = (ins->op == PIR_OP_BR) ? 2u
                        : (ins->op == PIR_OP_JMP || ins->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < ins->targets[t].arg_count; ++a) {
                    if (ins->targets[t].args[a].kind == PIR_OPER_VAL && ins->targets[t].args[a].u.val < nv) {
                        c->use_count[mips32_canon_val(alias, ins->targets[t].args[a].u.val)]++;
                    }
                }
            }
            for (uint32_t s = 0u; s < ins->switch_case_count; ++s) {
                for (uint32_t a = 0u; a < ins->switch_cases[s].target.arg_count; ++a) {
                    if (ins->switch_cases[s].target.args[a].kind == PIR_OPER_VAL &&
                        ins->switch_cases[s].target.args[a].u.val < nv) {
                        c->use_count[mips32_canon_val(alias, ins->switch_cases[s].target.args[a].u.val)]++;
                    }
                }
            }
        }
    }
}

static void mips32_prescan_fusion(Mips32ISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;
    if (nv == 0u || ni == 0u) return;

    c->val_def         = (const PirInst **)calloc(nv, sizeof(const PirInst *));
    c->val_def_blk     = (uint32_t *)calloc(nv, sizeof(uint32_t));
    c->use_count       = (uint32_t *)calloc(nv, sizeof(uint32_t));
    c->skip_inst       = (uint8_t *)calloc(ni, sizeof(uint8_t));
    c->load_signed_ext = (uint8_t *)calloc(ni, sizeof(uint8_t));
    c->val_demanded    = (uint32_t *)calloc(nv, sizeof(uint32_t));
    c->ext_elided      = (uint8_t *)calloc(ni, sizeof(uint8_t));
    c->val_u16_bounded = (uint8_t *)calloc(nv, sizeof(uint8_t));
    bool *addr_taken     = (bool *)calloc(nv, sizeof(bool));
    bool *used_by_ptradd = (bool *)calloc(nv, sizeof(bool));
    uint32_t *ptr_folded  = (uint32_t *)calloc(ni, sizeof(uint32_t));
    uint8_t  *val_is_base = (uint8_t *)calloc(nv, sizeof(uint8_t));
    uint32_t *val_def_pos = (uint32_t *)calloc(nv, sizeof(uint32_t));
    PirValueId *alias     = (PirValueId *)malloc(nv * sizeof(PirValueId));
    if (!c->val_def || !c->val_def_blk || !c->use_count || !c->skip_inst ||
        !c->load_signed_ext || !c->val_demanded || !c->ext_elided || !c->val_u16_bounded ||
        !addr_taken || !used_by_ptradd || !ptr_folded || !val_is_base || !val_def_pos || !alias) abort();

    for (uint32_t v = 0u; v < nv; ++v) {
        alias[v] = (c->ia.val_alias && v < c->ia.nv) ? c->ia.val_alias[v] : v;
    }
    if (c->ia.inst_fused) {
        for (uint32_t i = 0u; i < ni && i < c->ia.ni; ++i) {
            if (c->ia.inst_fused[i]) c->skip_inst[i] = 1u;
        }
    }
    if (c->ia.load_signed_ext) {
        for (uint32_t i = 0u; i < ni && i < c->ia.ni; ++i) {
            if (c->ia.load_signed_ext[i]) c->load_signed_ext[i] = 1u;
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            for (uint32_t r = 0u; r < 2u; ++r) {
                if (ins->results[r] != PIR_INVALID_ID && ins->results[r] < nv) {
                    c->val_def[ins->results[r]]     = ins;
                    c->val_def_blk[ins->results[r]] = b;
                    val_def_pos[ins->results[r]]    = j;
                }
            }
        }
    }

    /* Pass 1a: Algebraic identities: (x + C) + (-C) == x and zext_W(trunc_W(zext_W(x))) == x. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            uint32_t idx = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[idx];
            if (inst->results[0] == PIR_INVALID_ID || inst->results[0] >= nv) continue;
            PirValueId res = inst->results[0];

            if ((inst->op == PIR_OP_ADD || inst->op == PIR_OP_SUB) &&
                inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_I32 &&
                !(inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U))) {
                uint32_t c2 = 0u;
                if (inst->operands[0].kind == PIR_OPER_VAL &&
                    mips32_eval_const_u32(c, &inst->operands[1], &c2)) {
                    uint32_t eff2 = (inst->op == PIR_OP_ADD) ? c2 : (0u - c2);
                    PirValueId base = mips32_canon_val(alias, inst->operands[0].u.val);
                    if (eff2 == 0u) {
                        alias[res] = base;
                        c->skip_inst[idx] = true;
                        continue;
                    }
                    const PirInst *bi = c->val_def[base];
                    uint32_t c1 = 0u;
                    if (bi && (bi->op == PIR_OP_ADD || bi->op == PIR_OP_SUB) &&
                        bi->ty.kind == PIR_TYPE_SCALAR && bi->ty.u.scalar == PIR_SCALAR_I32 &&
                        !(bi->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) &&
                        bi->operands[0].kind == PIR_OPER_VAL &&
                        mips32_eval_const_u32(c, &bi->operands[1], &c1)) {
                        uint32_t eff1 = (bi->op == PIR_OP_ADD) ? c1 : (0u - c1);
                        if ((uint32_t)(eff1 + eff2) == 0u) {
                            alias[res] = mips32_canon_val(alias, bi->operands[0].u.val);
                            c->skip_inst[idx] = true;
                            continue;
                        }
                    }
                }
            }

            if (inst->op == PIR_OP_ZEXT && inst->operand_count == 1u &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                uint8_t w = mips32_mem_bytes(inst->operands[0].type);
                if (w == 1u || w == 2u) {
                    PirValueId tv = mips32_canon_val(alias, inst->operands[0].u.val);
                    const PirInst *ti = c->val_def[tv];
                    if (ti && ti->op == PIR_OP_TRUNC && ti->operands[0].kind == PIR_OPER_VAL) {
                        PirValueId srcv = mips32_canon_val(alias, ti->operands[0].u.val);
                        PirOperand tmp_op = {0};
                        tmp_op.kind = PIR_OPER_VAL;
                        tmp_op.u.val = srcv;
                        if (mips32_is_already_zext_subword(c, &tmp_op, w)) {
                            alias[res] = srcv;
                            c->skip_inst[idx] = true;
                            continue;
                        }
                    }
                }
            }
        }
    }

    /* Pass 1b: Single-pred CSE for ptr_add(base, shl(idx, k)). */
    uint32_t *pred_cnt = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *sole_pred = (uint32_t *)malloc(((size_t)nb + 1u) * sizeof(uint32_t));
    if (!pred_cnt || !sole_pred) abort();
    for (uint32_t b = 0u; b < nb; ++b) sole_pred[b] = UINT32_MAX;
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        uint32_t nt = (term->op == PIR_OP_BR) ? 2u
                    : (term->op == PIR_OP_JMP || term->op == PIR_OP_SWITCH) ? 1u : 0u;
        for (uint32_t t = 0u; t < nt; ++t) {
            uint32_t dst = term->targets[t].target;
            if (dst < nb) { pred_cnt[dst]++; sole_pred[dst] = b; }
        }
        for (uint32_t k = 0u; k < term->switch_case_count; ++k) {
            uint32_t dst = term->switch_cases[k].target.target;
            if (dst < nb) { pred_cnt[dst]++; sole_pred[dst] = b; }
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        if (pred_cnt[b] != 1u || sole_pred[b] == b || sole_pred[b] >= nb) continue;
        const PirBlock *pblk = &fn->blocks.data[sole_pred[b]];
        const PirBlock *blk  = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            uint32_t idx = blk->insts.data[j];
            if (c->skip_inst[idx]) continue;
            const PirInst *inst = &fn->insts.data[idx];
            if (inst->op != PIR_OP_PTR_ADD || inst->results[0] == PIR_INVALID_ID) continue;
            if (inst->operands[0].kind != PIR_OPER_VAL || inst->operands[1].kind != PIR_OPER_VAL) continue;
            PirValueId base = mips32_canon_val(alias, inst->operands[0].u.val);
            PirValueId offv = mips32_canon_val(alias, inst->operands[1].u.val);
            const PirInst *sh = c->val_def[offv];
            uint32_t sh_amt = 0u;
            if (!sh || sh->op != PIR_OP_SHL || sh->operands[0].kind != PIR_OPER_VAL ||
                !mips32_eval_const_u32(c, &sh->operands[1], &sh_amt)) continue;
            PirValueId ix = mips32_canon_val(alias, sh->operands[0].u.val);
            for (uint32_t pj = 0u; pj < pblk->insts.len; ++pj) {
                uint32_t pidx = pblk->insts.data[pj];
                if (c->skip_inst[pidx]) continue;
                const PirInst *pi = &fn->insts.data[pidx];
                if (pi->op != PIR_OP_PTR_ADD || pi->results[0] == PIR_INVALID_ID) continue;
                if (pi->operands[0].kind != PIR_OPER_VAL || pi->operands[1].kind != PIR_OPER_VAL) continue;
                if (mips32_canon_val(alias, pi->operands[0].u.val) != base) continue;
                const PirInst *psh = c->val_def[mips32_canon_val(alias, pi->operands[1].u.val)];
                uint32_t psh_amt = 0u;
                if (psh && psh->op == PIR_OP_SHL && psh->operands[0].kind == PIR_OPER_VAL &&
                    mips32_canon_val(alias, psh->operands[0].u.val) == ix &&
                    mips32_eval_const_u32(c, &psh->operands[1], &psh_amt) && psh_amt == sh_amt) {
                    alias[inst->results[0]] = mips32_canon_val(alias, pi->results[0]);
                    c->skip_inst[idx] = true;
                    break;
                }
            }
        }
    }

    /* Pass 1c: Counted-IV non-wrapping zext/sext(trunc_W(iv + 1)) elimination. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->params.len == 0u || blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        if (term->op != PIR_OP_BR || term->operands[0].kind != PIR_OPER_VAL) continue;
        const PirInst *cmp = c->val_def[term->operands[0].u.val];
        if (!cmp || c->val_def_blk[term->operands[0].u.val] != b) continue;
        if (cmp->op != PIR_OP_CMP_GE_S && cmp->op != PIR_OP_CMP_GE_U &&
            cmp->op != PIR_OP_CMP_LT_S && cmp->op != PIR_OP_CMP_LT_U) continue;
        if (cmp->operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId v_next = mips32_canon_val(alias, cmp->operands[0].u.val);
        const PirInst *ext_i = c->val_def[v_next];
        if (!ext_i || c->val_def_blk[v_next] != b) continue;
        if (ext_i->op != PIR_OP_ZEXT && ext_i->op != PIR_OP_SEXT) continue;
        bool is_sext = (ext_i->op == PIR_OP_SEXT);
        uint8_t w = mips32_mem_bytes(ext_i->operands[0].type);
        if ((w != 1u && w != 2u) || ext_i->operands[0].kind != PIR_OPER_VAL) continue;
        const PirInst *tr_i = c->val_def[mips32_canon_val(alias, ext_i->operands[0].u.val)];
        if (!tr_i || tr_i->op != PIR_OP_TRUNC || tr_i->operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId v_add = mips32_canon_val(alias, tr_i->operands[0].u.val);
        const PirInst *add_i = c->val_def[v_add];
        uint32_t step = 0u;
        if (!add_i || c->val_def_blk[v_add] != b || add_i->op != PIR_OP_ADD ||
            (add_i->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) ||
            add_i->operands[0].kind != PIR_OPER_VAL ||
            !mips32_eval_const_u32(c, &add_i->operands[1], &step) || step != 1u) continue;
        PirValueId iv = add_i->operands[0].u.val;
        uint32_t param_idx = UINT32_MAX;
        for (uint32_t pi = 0u; pi < blk->params.len; ++pi) {
            if (blk->params.data[pi] == iv) { param_idx = pi; break; }
        }
        if (param_idx == UINT32_MAX) continue;
        const PirOperand *lim = &cmp->operands[1];
        if (!is_sext ? !mips32_is_already_zext_subword(c, lim, w)
                     : !mips32_is_already_sext_subword(c, lim, w)) continue;

        uint32_t cont_blk = (cmp->op == PIR_OP_CMP_GE_S || cmp->op == PIR_OP_CMP_GE_U)
                            ? term->targets[1].target : term->targets[0].target;
        bool backedge_ok = false;
        if (cont_blk == b) {
            const PirBranchTarget *bt = (cmp->op == PIR_OP_CMP_GE_S || cmp->op == PIR_OP_CMP_GE_U)
                                        ? &term->targets[1] : &term->targets[0];
            if (param_idx < bt->arg_count && bt->args[param_idx].kind == PIR_OPER_VAL &&
                mips32_canon_val(alias, bt->args[param_idx].u.val) == v_next) {
                backedge_ok = true;
            }
        } else if (cont_blk < nb && pred_cnt[cont_blk] == 1u &&
                   fn->blocks.data[cont_blk].insts.len == 1u) {
            const PirInst *ej = &fn->insts.data[fn->blocks.data[cont_blk].insts.data[0]];
            if (ej->op == PIR_OP_JMP && ej->targets[0].target == b &&
                param_idx < ej->targets[0].arg_count &&
                ej->targets[0].args[param_idx].kind == PIR_OPER_VAL &&
                mips32_canon_val(alias, ej->targets[0].args[param_idx].u.val) == v_next) {
                backedge_ok = true;
            }
        }
        if (!backedge_ok) continue;

        int32_t min_c0 = is_sext ? ((w == 1u) ? INT8_MIN : INT16_MIN) : 0;
        int32_t max_c0 = is_sext ? ((w == 1u) ? (INT8_MAX - 1) : (INT16_MAX - 1))
                                 : ((w == 1u) ? 254 : 65534);
        bool all_entries_ok = true;
        uint32_t n_entries = 0u;
        for (uint32_t pb = 0u; pb < nb && all_entries_ok; ++pb) {
            const PirBlock *pblk = &fn->blocks.data[pb];
            if (pblk->insts.len == 0u) continue;
            const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
            uint32_t nt = (pt->op == PIR_OP_BR) ? 2u
                        : (pt->op == PIR_OP_JMP || pt->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                if (pt->targets[t].target != b) continue;
                if (pb == cont_blk || (cont_blk == b && pb == b)) continue;
                if (param_idx >= pt->targets[t].arg_count) { all_entries_ok = false; break; }
                const PirOperand *aop = &pt->targets[t].args[param_idx];
                uint32_t c0_u = 0u;
                bool got_c0 = mips32_eval_const_u32(c, aop, &c0_u);
                if (!got_c0 && aop->kind == PIR_OPER_VAL && pred_cnt[pb] == 1u && sole_pred[pb] < nb) {
                    uint32_t ppidx = UINT32_MAX;
                    for (uint32_t k = 0u; k < pblk->params.len; ++k) {
                        if (pblk->params.data[k] == aop->u.val) { ppidx = k; break; }
                    }
                    if (ppidx != UINT32_MAX) {
                        const PirBlock *gp = &fn->blocks.data[sole_pred[pb]];
                        const PirInst *gpt = &fn->insts.data[gp->insts.data[gp->insts.len - 1u]];
                        uint32_t gnt = (gpt->op == PIR_OP_BR) ? 2u : (gpt->op == PIR_OP_JMP) ? 1u : 0u;
                        for (uint32_t gt = 0u; gt < gnt; ++gt) {
                            if (gpt->targets[gt].target == pb && ppidx < gpt->targets[gt].arg_count) {
                                got_c0 = mips32_eval_const_u32(c, &gpt->targets[gt].args[ppidx], &c0_u);
                            }
                        }
                    }
                }
                int32_t c0_s = (int32_t)c0_u;
                if (!got_c0 || c0_s < min_c0 || c0_s > max_c0) { all_entries_ok = false; break; }
                n_entries++;
            }
            for (uint32_t k = 0u; k < pt->switch_case_count; ++k) {
                if (pt->switch_cases[k].target.target == b) all_entries_ok = false;
            }
        }
        if (all_entries_ok && n_entries > 0u) {
            alias[v_next] = v_add;
            c->skip_inst[(uint32_t)(ext_i - fn->insts.data)] = true;
        }
    }
    free(pred_cnt);
    free(sole_pred);

    for (uint32_t v = 0u; v < nv; ++v) {
        PirValueId r = mips32_canon_val(alias, v);
        if (r != v) c->val_vreg[v] = c->val_vreg[r];
    }

    mips32_recompute_uses(c, alias);
    for (uint32_t pass = 0u; pass < 3u; ++pass) {
        bool any = false;
        for (uint32_t idx = 0u; idx < ni; ++idx) {
            if (c->skip_inst[idx]) continue;
            const PirInst *inst = &fn->insts.data[idx];
            if (inst->results[0] == PIR_INVALID_ID || inst->results[0] >= nv) continue;
            if (c->use_count[mips32_canon_val(alias, inst->results[0])] > 0u) continue;
            if (pir_isel_is_pure_dce_op(inst)) {
                c->skip_inst[idx] = 1u;
                any = true;
            }
        }
        if (!any) break;
        mips32_recompute_uses(c, alias);
    }

    /* Pass 1d: Demanded-bits backward fixed-point to elide dead subword SEXT/ZEXT. */
    pir_isel_compute_demanded_bits32(fn, alias, c->skip_inst, c->val_demanded);

    for (uint32_t idx = 0u; idx < ni; ++idx) {
        if (c->skip_inst[idx]) continue;
        const PirInst *inst = &fn->insts.data[idx];
        if ((inst->op == PIR_OP_SEXT || inst->op == PIR_OP_ZEXT) &&
            inst->operand_count == 1u && inst->operands[0].kind == PIR_OPER_VAL &&
            inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv) {
            uint8_t sw = mips32_mem_bytes(inst->operands[0].type);
            if (sw == 1u || sw == 2u) {
                uint32_t wm = (sw == 1u) ? 0xFFu : 0xFFFFu;
                if ((c->val_demanded[inst->results[0]] & ~wm) == 0u) c->ext_elided[idx] = 1u;
            }
        }
    }

    /* Pass 2a: load_signed_ext (including loads also stored/truncated at <=W),
     * alloca/ptr_add address folding, cmp+br fusion, select+cmp_ne/bittest fusion. */
    uint8_t *load_has_sext = (uint8_t *)calloc(ni, sizeof(uint8_t));
    uint8_t *load_bad_use  = (uint8_t *)calloc(ni, sizeof(uint8_t));
    if (!load_has_sext || !load_bad_use) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            uint32_t idx = blk->insts.data[j];
            if (c->skip_inst[idx]) continue;
            const PirInst *ins = &fn->insts.data[idx];
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind != PIR_OPER_VAL || ins->operands[k].u.val >= nv) continue;
                PirValueId v = mips32_canon_val(alias, ins->operands[k].u.val);
                if (ins->op == PIR_OP_PTR_ADD && k == 0u) used_by_ptradd[v] = true;
                bool direct_mem = ((ins->op == PIR_OP_LOAD && k == 0u && mips32_is_aligned_mem(ins)) ||
                                   (ins->op == PIR_OP_STORE && k == 1u && mips32_is_aligned_mem(ins)) ||
                                   (ins->op == PIR_OP_PTR_ADD && k == 0u &&
                                    ins->operands[1].kind == PIR_OPER_IMM_INT &&
                                    fits_simm16((int32_t)pir_isel_eval_imm_u32(&ins->operands[1]))));
                if (!direct_mem) addr_taken[v] = true;

                const PirInst *ld = c->val_def[v];
                if (ld && ld->op == PIR_OP_LOAD && mips32_rclass(ld->ty) == MREG_CLASS_GP &&
                    mips32_is_aligned_mem(ld)) {
                    uint32_t liid = (uint32_t)(ld - fn->insts.data);
                    uint8_t lw = mips32_mem_bytes(ld->ty);
                    if (lw == 1u || lw == 2u) {
                        if (ins->op == PIR_OP_SEXT && k == 0u) load_has_sext[liid] = 1u;
                        else if (ins->op == PIR_OP_STORE && k == 0u && mips32_mem_bytes(ins->ty) <= lw) {}
                        else if (ins->op == PIR_OP_TRUNC && k == 0u && mips32_mem_bytes(ins->ty) <= lw) {}
                        else load_bad_use[liid] = 1u;
                    }
                }
            }
            uint32_t nt = (ins->op == PIR_OP_BR) ? 2u
                        : (ins->op == PIR_OP_JMP || ins->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < ins->targets[t].arg_count; ++a) {
                    if (ins->targets[t].args[a].kind == PIR_OPER_VAL && ins->targets[t].args[a].u.val < nv) {
                        PirValueId av = mips32_canon_val(alias, ins->targets[t].args[a].u.val);
                        addr_taken[av] = true;
                        const PirInst *ld = c->val_def[av];
                        if (ld && ld->op == PIR_OP_LOAD) load_bad_use[(uint32_t)(ld - fn->insts.data)] = 1u;
                    }
                }
            }
            for (uint32_t s = 0u; s < ins->switch_case_count; ++s) {
                for (uint32_t a = 0u; a < ins->switch_cases[s].target.arg_count; ++a) {
                    if (ins->switch_cases[s].target.args[a].kind == PIR_OPER_VAL &&
                        ins->switch_cases[s].target.args[a].u.val < nv) {
                        PirValueId av = mips32_canon_val(alias, ins->switch_cases[s].target.args[a].u.val);
                        addr_taken[av] = true;
                        const PirInst *ld = c->val_def[av];
                        if (ld && ld->op == PIR_OP_LOAD) load_bad_use[(uint32_t)(ld - fn->insts.data)] = 1u;
                    }
                }
            }
        }
    }
    for (uint32_t idx = 0u; idx < ni; ++idx) {
        if (load_has_sext[idx] && !load_bad_use[idx]) c->load_signed_ext[idx] = 1u;
    }
    for (uint32_t idx = 0u; idx < ni; ++idx) {
        if (c->skip_inst[idx]) continue;
        const PirInst *ins = &fn->insts.data[idx];
        if (ins->op == PIR_OP_SEXT && ins->operand_count == 1u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv &&
            ins->results[0] != PIR_INVALID_ID && ins->results[0] < nv &&
            alias[ins->results[0]] == ins->results[0]) {
            PirValueId lv = mips32_canon_val(alias, ins->operands[0].u.val);
            const PirInst *ld = c->val_def[lv];
            if (ld && ld->op == PIR_OP_LOAD && c->load_signed_ext[(uint32_t)(ld - fn->insts.data)]) {
                c->val_vreg[ins->results[0]] = c->val_vreg[lv];
                c->skip_inst[idx] = true;
            }
        }
    }
    free(load_has_sext);
    free(load_bad_use);

    /* Compute val_u16_bounded AFTER ext_elided & load_signed_ext are finalized. */
    for (uint32_t v = 0u; v < nv; ++v) {
        PirValueId cv = mips32_canon_val(alias, v);
        PirOperand tmp = {0};
        tmp.kind = PIR_OPER_VAL;
        tmp.u.val = cv;
        if (mips32_is_already_zext_subword(c, &tmp, 2u) ||
            (c->ia.props && cv < c->ia.nv && (c->ia.props[cv] & PIR_VPROP_U16_BOUNDED) != 0u)) {
            c->val_u16_bounded[v] = 1u;
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            uint32_t idx = blk->insts.data[j];
            if (c->skip_inst[idx]) continue;
            const PirInst *ins = &fn->insts.data[idx];

            if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] < nv && !addr_taken[ins->results[0]]) {
                c->skip_inst[idx] = true;
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operands[1].kind == PIR_OPER_IMM_INT &&
                ins->results[0] < nv && !addr_taken[ins->results[0]] && !used_by_ptradd[ins->results[0]]) {
                int32_t off = (int32_t)pir_isel_eval_imm_u32(&ins->operands[1]);
                if (fits_simm16(off) && ins->operands[0].kind == PIR_OPER_VAL && c->alloca_slot &&
                    c->alloca_slot[ins->operands[0].u.val] != UINT32_MAX) {
                    c->skip_inst[idx] = true;
                }
            }
            if ((ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) && mips32_is_aligned_mem(ins)) {
                const PirOperand *pop = (ins->op == PIR_OP_LOAD) ? &ins->operands[0] : &ins->operands[1];
                if (pop->kind == PIR_OPER_VAL && pop->u.val < nv) {
                    PirValueId pv = mips32_canon_val(alias, pop->u.val);
                    PirIselConstPtrChain chain;
                    pir_isel_trace_const_ptr_chain(fn, alias, NULL, pv,
                                                   -32768, 32767, NULL, NULL, NULL, &chain);
                    if (chain.steps > 0u) {
                        PirInstId piid = chain.chain_iids[0];
                        ptr_folded[piid]++;
                        if (chain.base_val < nv && (!c->alloca_slot || c->alloca_slot[chain.base_val] == UINT32_MAX)) {
                            val_is_base[chain.base_val] = 1u;
                        }
                    }
                }
            }
            if (ins->op == PIR_OP_BR && ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                PirValueId cv = ins->operands[0].u.val;
                const PirInst *cdef = c->val_def[cv];
                if (cdef && c->val_def_blk[cv] == b && c->use_count[cv] == 1u &&
                    (mips32_is_icmp(cdef->op) || mips32_is_fcmp(cdef->op))) {
                    c->skip_inst[(uint32_t)(cdef - fn->insts.data)] = true;
                }
            }
            /* Fuse single-use cmp_ne(x, 0) / cmp_eq(x, 0) (and bit-test and) into GP SELECT! */
            if (ins->op == PIR_OP_SELECT && mips32_rclass(ins->ty) == MREG_CLASS_GP &&
                ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                PirValueId cv = ins->operands[0].u.val;
                const PirInst *cdef = c->val_def[cv];
                if (cdef && c->val_def_blk[cv] == b && c->use_count[cv] == 1u &&
                    (cdef->op == PIR_OP_CMP_NE || cdef->op == PIR_OP_CMP_EQ) &&
                    cdef->operands[1].kind == PIR_OPER_IMM_INT &&
                    pir_isel_eval_imm_u32(&cdef->operands[1]) == 0u) {
                    c->skip_inst[(uint32_t)(cdef - fn->insts.data)] = true;
                    uint32_t tv_imm = 0u, fv_imm = 0u;
                    if (cdef->op == PIR_OP_CMP_NE &&
                        mips32_eval_const_u32(c, &ins->operands[2], &fv_imm) && fv_imm == 0u &&
                        mips32_eval_const_u32(c, &ins->operands[1], &tv_imm) && fits_uimm16(tv_imm) &&
                        cdef->operands[0].kind == PIR_OPER_VAL && cdef->operands[0].u.val < nv) {
                        PirValueId av = cdef->operands[0].u.val;
                        const PirInst *adef = c->val_def[av];
                        uint32_t mask = 0u, bit = 0u;
                        if (adef && adef->op == PIR_OP_AND && c->val_def_blk[av] == b &&
                            c->use_count[av] == 1u &&
                            ((mips32_eval_const_u32(c, &adef->operands[1], &mask) && mips32_is_pow2_bit(mask, &bit)) ||
                             (mips32_eval_const_u32(c, &adef->operands[0], &mask) && mips32_is_pow2_bit(mask, &bit)))) {
                            c->skip_inst[(uint32_t)(adef - fn->insts.data)] = true;
                        }
                    }
                }
            }
        }
    }

    /* Suppress PTR_ADD chain whose every use folded into aligned LOAD/STORE (including multi-use!). */
    for (uint32_t pass = 0u; pass < 8u; ++pass) {
        bool prog = false;
        for (uint32_t idx = 0u; idx < ni; ++idx) {
            if (c->skip_inst[idx]) continue;
            const PirInst *ins = &fn->insts.data[idx];
            if (ins->op == PIR_OP_PTR_ADD && ins->results[0] != PIR_INVALID_ID && ins->results[0] < nv &&
                !val_is_base[ins->results[0]] &&
                c->use_count[ins->results[0]] > 0u && ptr_folded[idx] == c->use_count[ins->results[0]]) {
                c->skip_inst[idx] = true;
                prog = true;
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv &&
                    ins->operands[1].kind == PIR_OPER_IMM_INT) {
                    PirValueId bv = mips32_canon_val(alias, ins->operands[0].u.val);
                    if (c->val_def[bv] && c->val_def[bv]->op == PIR_OP_PTR_ADD) {
                        uint32_t bi = (uint32_t)(c->val_def[bv] - fn->insts.data);
                        ptr_folded[bi]++;
                    }
                }
            }
        }
        if (!prog) break;
    }

    /* Suppress dead PIR_OP_CONST whose uses were all folded away. */
    mips32_recompute_uses(c, alias);
    for (uint32_t idx = 0u; idx < ni; ++idx) {
        if (c->skip_inst[idx]) continue;
        const PirInst *ins = &fn->insts.data[idx];
        if (ins->op == PIR_OP_CONST && ins->results[0] != PIR_INVALID_ID && ins->results[0] < nv &&
            c->use_count[ins->results[0]] == 0u) {
            c->skip_inst[idx] = true;
        }
    }

    free(addr_taken);
    free(used_by_ptradd);
    free(ptr_folded);
    free(val_is_base);
    free(val_def_pos);
    free(alias);
}

/* =========================================================================
 * Pre-RA MIR Loop Strength Reduction (Pointer IVs & End-Pointer Compare)
 * ========================================================================= */

static const PirMirLsr32Ops MIPS32_LSR_OPS = {
    .op_j          = MI_RV32_J,
    .op_bcc        = MI_RV32_BCC,
    .op_bci        = MI_T2_BCI,
    .op_br_z       = MI_NOP,
    .op_br_nz      = MI_NOP,
    .op_switch_tbl = MI_RV32_SWITCH_TBL,
    .op_li         = MI_RV32_LI,
    .op_add        = MI_RV32_ADD,
    .op_addi       = MI_RV32_ADDI,
    .op_slli       = MI_RV32_SLLI,
    .op_mul        = MI_RV32_MUL,
    .op_seqz       = MI_RV32_SEQZ,
    .op_cmpi_set   = MI_NOP,
    .zero_preg     = MIPS_ZERO,
    .bcc_cond_op   = 0u,
    .bcc_lhs_op    = 1u,
    .bcc_rhs_op    = 2u,
};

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
    ctx.f64_xfer_slot  = UINT32_MAX;
    ctx.sret_vreg      = MVREG_NONE;

    pir_isel_int_analysis_run(fn, false, &ctx.ia);

    uint32_t nb = fn->blocks.len;
    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, mips32_vreg_spec, true, PIR_ISEL_ALLOCA_BY_VAL, 4u, &maps);
    ctx.val_vreg    = maps.val_vreg;
    ctx.alloca_slot = maps.alloca_slot;
    ctx.pir_to_mblk = maps.blk_map;
    for (uint32_t v = 0u; v < fn->values.len; ++v) {
        if (ctx.ia.val_alias && ctx.ia.val_alias[v] != v) {
            ctx.val_vreg[v] = ctx.val_vreg[ctx.ia.val_alias[v]];
        }
    }
    mips32_prescan_fusion(&ctx);

    if (nb > 0u) {
        ctx.cur_mblk = ctx.pir_to_mblk[0];

        uint32_t gp_idx    = 0u;
        uint32_t fp_idx    = 0u;
        bool     fp_locked = false;
        uint64_t in_stk_off = 16u;

        for (uint32_t i = 0u; i < fn->param_count; ++i) {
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
                    in_stk_off = pir_frame_align_up_u64(in_stk_off, al);
                    start_slot = (uint32_t)(in_stk_off / 4u);
                }
                MVReg base_v = (dst != MVREG_NONE) ? dst : new_gp(&ctx);
                if (start_slot < 4u || dst != MVREG_NONE) {
                    emit(&ctx, minst_make_2(MI_INARG_ADDR, 4u, 0u,
                        mop_vreg_def(base_v), mop_imm((int64_t)start_slot * 4)));
                    for (uint32_t w = 0u; w < nwords && (start_slot + w) < 4u; ++w) {
                        emit(&ctx, minst_make_3(MI_RV32_ST, 4u, 0u,
                            mop_preg_use(MIPS_GP(4u + start_slot + w)), mop_vreg_use(base_v), mop_imm((int64_t)w * 4)));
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
                        emit(&ctx, minst_make_2(MI_COPY, 4u, 0u, mop_vreg_def(dst), mop_preg_use(src_p)));
                    }
                } else {
                    fp_locked = true;
                    if (gp_idx < 4u) {
                        MPReg src_p = MIPS_GP(4u + gp_idx++);
                        if (dst != MVREG_NONE) {
                            emit(&ctx, minst_make_2(MI_RV32_FMV_W_X, 4u, 0u,
                                mop_vreg_def(dst), mop_preg_use(src_p)));
                        }
                    } else {
                        if (dst != MVREG_NONE) {
                            emit(&ctx, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                                mop_vreg_def(dst), mop_imm((int64_t)in_stk_off)));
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
                        emit(&ctx, minst_make_2(MI_COPY, 8u, 0u, mop_vreg_def(dst), mop_preg_use(src_p)));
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
                            emit(&ctx, minst_make_3(MI_FRAME_ADDR, 4u, 0u,
                                mop_vreg_def(addr), mop_slot(sl), mop_imm(0)));
                            emit(&ctx, minst_make_3(MI_RV32_ST, 4u, 0u,
                                mop_preg_use(pw0), mop_vreg_use(addr), mop_imm(0)));
                            emit(&ctx, minst_make_3(MI_RV32_ST, 4u, 0u,
                                mop_preg_use(pw1), mop_vreg_use(addr), mop_imm(4)));
                            emit(&ctx, minst_make_2(MI_LOAD_SLOT, 8u, 0u, mop_vreg_def(dst), mop_slot(sl)));
                        }
                    } else {
                        gp_idx = 4u;
                        in_stk_off = pir_frame_align_up_u64(in_stk_off, 8u);
                        if (dst != MVREG_NONE) {
                            emit(&ctx, minst_make_2(MI_LOAD_INARG, 8u, 0u,
                                mop_vreg_def(dst), mop_imm((int64_t)in_stk_off)));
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
                        emit(&ctx, minst_make_2(MI_COPY, 4u, 0u, mop_vreg_def(dst), mop_preg_use(src_p)));
                    } else if (i == 0u && fn->cabi_ret.kind == PIR_CABI_RET_SRET_RAX) {
                        dst = new_gp(&ctx);
                        emit(&ctx, minst_make_2(MI_COPY, 4u, 0u, mop_vreg_def(dst), mop_preg_use(src_p)));
                    }
                } else {
                    uint64_t al = (pd->abi_stack_align > 4u) ? (uint64_t)pd->abi_stack_align : 4u;
                    in_stk_off = pir_frame_align_up_u64(in_stk_off, al);
                    if (dst != MVREG_NONE) {
                        emit(&ctx, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                            mop_vreg_def(dst), mop_imm((int64_t)in_stk_off)));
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

    for (uint32_t i = 0u; i < maps.blk_order_len; ++i) {
        uint32_t pb = maps.blk_order[i];
        const PirBlock *blk = &fn->blocks.data[pb];
        ctx.cur_pblk = pb;
        ctx.cur_mblk = ctx.pir_to_mblk[pb];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            uint32_t idx = blk->insts.data[j];
            if (ctx.skip_inst && ctx.skip_inst[idx]) continue;
            isel_inst(&ctx, &fn->insts.data[idx]);
            if (diag->error_count > 0u) break;
        }
        if (diag->error_count > 0u) break;
    }

    if (diag->error_count == 0u && ctx.val_u16_bounded) {
        uint32_t init_vregs = out_mf->vregs.len;
        uint8_t *vreg_u16 = (uint8_t *)calloc((size_t)init_vregs + 1u, sizeof(uint8_t));
        if (!vreg_u16) abort();
        for (uint32_t v = 0u; v < fn->values.len; ++v) {
            if (ctx.val_u16_bounded[v] && ctx.val_vreg[v] < init_vregs) {
                vreg_u16[ctx.val_vreg[v]] = 1u;
            }
        }
        pir_mir_opt_lsr32(out_mf, &MIPS32_LSR_OPS, vreg_u16, init_vregs);
        free(vreg_u16);
    }

    free((void *)ctx.val_def);
    free(ctx.val_def_blk);
    free(ctx.use_count);
    free(ctx.skip_inst);
    free(ctx.load_signed_ext);
    free(ctx.val_demanded);
    free(ctx.ext_elided);
    free(ctx.val_u16_bounded);
    pir_isel_int_analysis_free(&ctx.ia);
    pir_isel_free_func_maps(&maps);
    return diag->error_count == 0u;
}
