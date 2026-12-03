/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * MIPS 64-bit (MIPS64r2 BE/LE, N64 ABI) Instruction Selection (LIR -> MIR).
 *
 * Reuses MI_RV32_* opcodes with 64-bit width semantics (width=4 emits 32-bit
 * sign-extending ops addu/subu/sll/mul/div; width=8 emits 64-bit daddu/dsubu/
 * dsll/dmult/ddiv; aux_width selects 32 vs 64 on fcvt).
 * Supports both Big-Endian (mips64-unknown-elf) and Little-Endian (mips64el-unknown-elf).
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "lower/lower.h"
#include "opt/opt.h"

static MRegClass mips64_rclass(PirType ty) {
    if (ty.kind == PIR_TYPE_VECTOR) return MREG_CLASS_FP;
    if (ty.kind == PIR_TYPE_SCALAR &&
        (ty.u.scalar == PIR_SCALAR_F32 || ty.u.scalar == PIR_SCALAR_F64)) {
        return MREG_CLASS_FP;
    }
    return MREG_CLASS_GP;
}

static uint8_t mips64_vreg_bytes(PirType ty) {
    if (ty.kind == PIR_TYPE_VECTOR) return 16u;
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_F32) return 4u;
    return 8u;
}

static uint8_t mips64_mem_bytes(PirType ty) {
    if (ty.kind == PIR_TYPE_VECTOR) {
        return (uint8_t)(pir_vec_bits(ty.u.vec) / 8u);
    }
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_I32:
            case PIR_SCALAR_F32: return 4u;
            case PIR_SCALAR_I64:
            case PIR_SCALAR_F64:
            case PIR_SCALAR_PTR: return 8u;
            case PIR_SCALAR_VOID:
            case PIR_SCALAR_I128:
            case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST: return 0u;
        }
    }
    return 8u;
}

static bool fits_simm16(int64_t v) {
    return v >= -32768 && v <= 32767;
}

static bool fits_uimm16(uint64_t v) {
    return v <= 65535u;
}

typedef struct {
    const PirModule     *mod;
    const PirFunction   *fn;
    const PirTargetSpec *target;
    MFunc               *mf;
    PirDiag             *diag;

    MVReg               *val_vreg;
    uint32_t            *alloca_slot;
    uint32_t            *pir_to_mblk;
    const PirInst      **val_def;
    uint32_t            *val_def_blk;
    uint32_t            *use_count;
    bool                *skip_inst;
    PirIselIntAnalysis   ia;
    uint32_t             cur_pblk;
    uint32_t             cur_mblk;
    uint32_t             multi_ret_slot;
    uint32_t             xfer_slot;
    uint32_t             vec_xfer_slot;
    MVReg                sret_vreg;
} Mips64ISelCtx;

static PirValueId mips64_canon_val(const Mips64ISelCtx *c, PirValueId v) {
    if (c->ia.val_alias && v < c->ia.nv) return c->ia.val_alias[v];
    return v;
}

static uint8_t mips64_op_vprop(const Mips64ISelCtx *c, const PirOperand *op) {
    if (op->kind == PIR_OPER_VAL && c->ia.props && op->u.val < c->ia.nv) {
        return c->ia.props[mips64_canon_val(c, op->u.val)];
    }
    return 0u;
}

static bool mips64_is_icmp(PirOpcode op) {
    return op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U;
}

static bool mips64_is_fcmp(PirOpcode op) {
    return op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE;
}

static bool mips64_is_bool_val(const Mips64ISelCtx *c, const PirOperand *op) {
    if (op->kind != PIR_OPER_VAL || !c->val_def) return false;
    const PirInst *d = c->val_def[mips64_canon_val(c, op->u.val)];
    return d && (mips64_is_icmp(d->op) || mips64_is_fcmp(d->op));
}

static int64_t mips64_norm_imm64(uint64_t raw, PirType ty, bool is_signed) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_I8) {
            return is_signed ? (int64_t)(int8_t)(uint8_t)raw : (int64_t)(raw & 0xFFu);
        }
        if (ty.u.scalar == PIR_SCALAR_I16) {
            return is_signed ? (int64_t)(int16_t)(uint16_t)raw : (int64_t)(raw & 0xFFFFu);
        }
        if (ty.u.scalar == PIR_SCALAR_I32) {
            return is_signed ? (int64_t)(int32_t)(uint32_t)raw : (int64_t)(raw & 0xFFFFFFFFULL);
        }
    }
    return (int64_t)raw;
}

static MBlock *cur_blk(Mips64ISelCtx *c) {
    return &c->mf->blocks.data[c->cur_mblk];
}

static void emit(Mips64ISelCtx *c, MInst ins) {
    mblock_push(cur_blk(c), ins);
}

static MVReg new_gp(Mips64ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 8u);
}

static MVReg new_fp(Mips64ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes);
}

static MVReg new_vreg_for_type(Mips64ISelCtx *c, PirType ty) {
    return mfunc_new_vreg(c->mf, mips64_rclass(ty), mips64_vreg_bytes(ty));
}

static uint32_t get_xfer_slot(Mips64ISelCtx *c) {
    if (c->xfer_slot == UINT32_MAX) {
        c->xfer_slot = mfunc_add_slot(c->mf, 8u, 8u, false);
    }
    return c->xfer_slot;
}

static uint32_t get_vec_xfer_slot(Mips64ISelCtx *c) {
    if (c->vec_xfer_slot == UINT32_MAX) {
        c->vec_xfer_slot = mfunc_add_slot(c->mf, 16u, 16u, false);
    }
    return c->vec_xfer_slot;
}

static void emit_copy(Mips64ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_li(Mips64ISelCtx *c, MVReg dst, int64_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_RV32_LI, 8u, loc, mop_vreg_def(dst), mop_imm(val)));
}

static void emit_imm_fp(Mips64ISelCtx *c, MVReg dst, uint64_t bits, uint8_t width, uint32_t loc) {
    if (width == 4u) {
        uint32_t b32 = (uint32_t)(bits & 0xFFFFFFFFu);
        if (b32 == 0u) {
            emit(c, minst_make_2(MI_RV32_FMV_W_X, 4u, loc, mop_vreg_def(dst), mop_preg_use(MIPS_ZERO)));
            return;
        }
        MVReg gp = new_gp(c);
        emit_li(c, gp, (int64_t)(int32_t)b32, loc);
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

static void emit_sym_addr(Mips64ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false, use_got = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls, &use_got);

    MVReg base = (offset != 0) ? new_gp(c) : dst;
    emit(c, minst_make_2(is_tls ? MI_RV32_TLS_ADDR : MI_RV32_SYM_ADDR, 8u, loc,
        mop_vreg_def(base), mop_sym(name, 0, is_func, is_tls, use_got)));

    if (offset != 0) {
        if (fits_simm16(offset)) {
            MInst ad = minst_make_3(MI_RV32_ADDI, 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_imm(offset));
            emit(c, ad);
        } else {
            MVReg off_r = new_gp(c);
            emit_li(c, off_r, offset, loc);
            emit(c, minst_make_3(MI_RV32_ADD, 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off_r)));
        }
    }
}

static MVReg mat_op(Mips64ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            uint64_t v = pir_isel_eval_imm_u64(op);
            emit_li(c, r, (int64_t)v, loc);
            return r;
        }
        case PIR_OPER_IMM_FLOAT: {
            uint8_t w = mips64_vreg_bytes(op->type);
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
            if (op->type.kind == PIR_TYPE_VECTOR) {
                c->mf->has_vec = true;
                MVReg r = new_fp(c, 16u);
                emit(c, minst_make_1(MI_VEC_ZERO, 16u, loc, mop_vreg_def(r)));
                return r;
            }
            PirOperand z = pir_isel_undef_to_zero_op(op);
            return mat_op(c, &z, loc);
        }
        case PIR_OPER_INVOKE_RET:
        case PIR_OPER_INVOKE_EXN:
            abort();
    }
    abort();
}

static MVReg emit_sext_bits(Mips64ISelCtx *c, MVReg src, uint8_t bits, uint32_t loc) {
    if (bits >= 64u) return src;
    if (bits == 32u) {
        MVReg r = new_gp(c);
        MInst s = minst_make(MI_RV32_SLLI, 4u, loc); /* sll r, src, 0 -> canonical sign-ext 32->64 */
        s.op_count = 3u; s.ops[0] = mop_vreg_def(r); s.ops[1] = mop_vreg_use(src); s.ops[2] = mop_imm(0);
        emit(c, s);
        return r;
    }
    MVReg r = new_gp(c);
    MInst e = minst_make_2(MI_T2_EXT, (uint8_t)(bits / 8u), loc, mop_vreg_def(r), mop_vreg_use(src));
    e.is_signed = true;
    emit(c, e);
    return r;
}

static MVReg emit_zext_bits(Mips64ISelCtx *c, MVReg src, uint8_t bits, uint32_t loc) {
    if (bits >= 64u) return src;
    if (bits == 8u || bits == 16u) {
        MVReg r = new_gp(c);
        emit(c, minst_make_3(MI_RV32_ANDI, 8u, loc,
            mop_vreg_def(r), mop_vreg_use(src), mop_imm(bits == 8u ? 0xFF : 0xFFFF)));
        return r;
    }
    /* 32-bit zero-extend: single MIPS64r2 `dext r, src, 0, 32` */
    MVReg r = new_gp(c);
    MInst e = minst_make_2(MI_T2_EXT, 4u, loc, mop_vreg_def(r), mop_vreg_use(src));
    e.is_signed = false;
    emit(c, e);
    return r;
}

static MVReg normalize_val_int(Mips64ISelCtx *c, MVReg src, const PirOperand *op,
                               PirType ty, bool is_signed, uint32_t loc) {
    if (ty.kind != PIR_TYPE_SCALAR) return src;
    uint8_t w = mips64_mem_bytes(ty);
    if (w != 1u && w != 2u && w != 4u) return src;
    if (op) {
        uint8_t p = mips64_op_vprop(c, op);
        if (is_signed ? pir_vprop_has_sext(p, w) : pir_vprop_has_zext(p, w)) {
            return src;
        }
    }
    return is_signed ? emit_sext_bits(c, src, (uint8_t)(w * 8u), loc)
                     : emit_zext_bits(c, src, (uint8_t)(w * 8u), loc);
}

static MVReg mat_norm_int(Mips64ISelCtx *c, const PirOperand *op, PirType ty, bool is_signed, uint32_t loc) {
    if (op->kind == PIR_OPER_IMM_INT) {
        MVReg r = new_gp(c);
        emit_li(c, r, mips64_norm_imm64(pir_isel_eval_imm_u64(op), ty, is_signed), loc);
        return r;
    }
    return normalize_val_int(c, mat_op(c, op, loc), op, ty, is_signed, loc);
}

static bool mips64_cmp_use_signed(const Mips64ISelCtx *c, PirOpcode op, PirType ty,
                                  const PirOperand *lhs, const PirOperand *rhs) {
    if (op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_LE_S ||
        op == PIR_OP_CMP_GT_S || op == PIR_OP_CMP_GE_S) {
        return true;
    }
    if (op != PIR_OP_CMP_EQ && op != PIR_OP_CMP_NE) return false;
    if (ty.kind != PIR_TYPE_SCALAR) return false;
    uint8_t w = mips64_mem_bytes(ty);
    if (w != 1u && w != 2u && w != 4u) return false;
    uint8_t lp = mips64_op_vprop(c, lhs);
    uint8_t rp = mips64_op_vprop(c, rhs);
    bool l_sext = (lhs->kind == PIR_OPER_IMM_INT) || pir_vprop_has_sext(lp, w);
    bool r_sext = (rhs->kind == PIR_OPER_IMM_INT) || pir_vprop_has_sext(rp, w);
    bool l_zext = (lhs->kind == PIR_OPER_IMM_INT) || pir_vprop_has_zext(lp, w);
    bool r_zext = (rhs->kind == PIR_OPER_IMM_INT) || pir_vprop_has_zext(rp, w);
    uint32_t s_cost = (!l_sext ? 1u : 0u) + (!r_sext ? 1u : 0u);
    uint32_t z_cost = (!l_zext ? 1u : 0u) + (!r_zext ? 1u : 0u);
    return s_cost < z_cost;
}

static bool mips64_match_rotr(const Mips64ISelCtx *c, const PirInst *or_ins,
                              PirValueId *out_src, uint32_t *out_rsh,
                              uint32_t *out_sh1_idx, uint32_t *out_sh2_idx) {
    if (or_ins->op != PIR_OP_OR || or_ins->operand_count != 2u) return false;
    if (or_ins->ty.kind != PIR_TYPE_SCALAR) return false;
    PirScalarType sc = or_ins->ty.u.scalar;
    if (sc != PIR_SCALAR_I32 && sc != PIR_SCALAR_I64) return false;
    uint32_t bits = (sc == PIR_SCALAR_I32) ? 32u : 64u;
    if (or_ins->operands[0].kind != PIR_OPER_VAL || or_ins->operands[1].kind != PIR_OPER_VAL) return false;
    PirValueId v0 = mips64_canon_val(c, or_ins->operands[0].u.val);
    PirValueId v1 = mips64_canon_val(c, or_ins->operands[1].u.val);
    if (!c->val_def || v0 >= c->fn->values.len || v1 >= c->fn->values.len) return false;
    const PirInst *d0 = c->val_def[v0];
    const PirInst *d1 = c->val_def[v1];
    if (!d0 || !d1) return false;
    const PirInst *shr = NULL, *shl = NULL;
    if (d0->op == PIR_OP_SHR && d1->op == PIR_OP_SHL)      { shr = d0; shl = d1; }
    else if (d0->op == PIR_OP_SHL && d1->op == PIR_OP_SHR) { shl = d0; shr = d1; }
    else return false;
    if ((shr->flags & PIR_FLAG_TRAP) != 0u || (shl->flags & PIR_FLAG_TRAP) != 0u) return false;
    if (shr->ty.kind != PIR_TYPE_SCALAR || shr->ty.u.scalar != sc ||
        shl->ty.kind != PIR_TYPE_SCALAR || shl->ty.u.scalar != sc) return false;
    if (shr->operands[0].kind != PIR_OPER_VAL || shl->operands[0].kind != PIR_OPER_VAL ||
        shr->operands[1].kind != PIR_OPER_IMM_INT || shl->operands[1].kind != PIR_OPER_IMM_INT) {
        return false;
    }
    PirValueId x0 = mips64_canon_val(c, shr->operands[0].u.val);
    PirValueId x1 = mips64_canon_val(c, shl->operands[0].u.val);
    if (x0 != x1) return false;
    uint64_t rsh = pir_isel_eval_imm_u64(&shr->operands[1]);
    uint64_t lsh = pir_isel_eval_imm_u64(&shl->operands[1]);
    if (rsh == 0u || rsh >= bits || lsh == 0u || lsh >= bits || (rsh + lsh) != bits) return false;
    *out_src = x0;
    *out_rsh = (uint32_t)rsh;
    *out_sh1_idx = (uint32_t)(d0 - c->fn->insts.data);
    *out_sh2_idx = (uint32_t)(d1 - c->fn->insts.data);
    return true;
}

static void mips64_resolve_addr(Mips64ISelCtx *c, const PirOperand *op,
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
        const PirInst *def = c->val_def ? c->val_def[v] : NULL;
        if (def && def->op == PIR_OP_PTR_ADD && def->operands[1].kind == PIR_OPER_IMM_INT) {
            int64_t off = (int64_t)pir_isel_eval_imm_u64(&def->operands[1]);
            if (def->operands[0].kind == PIR_OPER_VAL && c->alloca_slot &&
                c->alloca_slot[def->operands[0].u.val] != UINT32_MAX && fits_simm16(off)) {
                *out_slot = c->alloca_slot[def->operands[0].u.val];
                *out_off  = off;
                return;
            }
            if (c->val_def_blk[v] == c->cur_pblk && c->use_count[v] == 1u && fits_simm16(off)) {
                *out_base = mat_op(c, &def->operands[0], loc);
                *out_off  = off;
                return;
            }
        }
    }
    *out_base = mat_op(c, op, loc);
}

static void emit_mips64_aligned_load(Mips64ISelCtx *c, MVReg dst, const PirOperand *ptr_op,
                                     uint8_t w, bool is_fp, bool is_signed, uint32_t loc) {
    uint32_t slot = UINT32_MAX;
    MVReg base = MVREG_NONE;
    int64_t off = 0;
    mips64_resolve_addr(c, ptr_op, &slot, &base, &off, loc);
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

static void emit_bcc_trap(Mips64ISelCtx *c, MCond cond, MVReg rs1, MVReg rs2, uint32_t loc) {
    uint32_t trap_blk = mfunc_new_block(c->mf, "trap");
    uint32_t ok_blk   = mfunc_new_block(c->mf, "ok");

    emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
        mop_cond(cond), mop_vreg_use(rs1), (rs2 == MVREG_NONE) ? mop_preg_use(MIPS_ZERO) : mop_vreg_use(rs2), mop_block(trap_blk)));

    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(ok_blk)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_blk);
    mfunc_add_edge(c->mf, c->cur_mblk, ok_blk);

    MInst tr = minst_make(MI_RV32_UNIMP, 8u, loc);
    mblock_push(&c->mf->blocks.data[trap_blk], tr);

    c->cur_mblk = ok_blk;
}

static void emit_copy_bytes_mem(Mips64ISelCtx *c, MVReg dst_base, uint64_t dst_off,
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
    return mat_op((Mips64ISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(Mips64ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

static uint32_t resolve_edge_target(Mips64ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->pir_to_mblk, &c->cur_mblk,
                                        c->val_vreg, bt, MI_RV32_J, loc, mat_op_cb, c);
}

static void mips64_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    *out_rc    = mips64_rclass(ty);
    *out_bytes = mips64_vreg_bytes(ty);
}

static MVReg load_byval_word64(Mips64ISelCtx *c, MVReg base, uint64_t off, uint64_t rem,
                               uint32_t base_align, uint32_t loc) {
    if (rem >= 8u && base_align >= 8u && (off % 8u) == 0u && fits_simm16((int64_t)off)) {
        MVReg w = new_gp(c);
        emit(c, minst_make_3(MI_RV32_LD, 8u, loc, mop_vreg_def(w), mop_vreg_use(base), mop_imm((int64_t)off)));
        return w;
    }
    uint64_t nb = rem < 8u ? rem : 8u;
    MVReg acc = new_gp(c);
    emit_li(c, acc, 0, loc);
    for (uint64_t bi = 0u; bi < nb; ++bi) {
        MVReg ptr = base;
        int64_t boff = (int64_t)(off + bi);
        if (!fits_simm16(boff)) {
            MVReg ov = new_gp(c);
            emit_li(c, ov, boff, loc);
            ptr = new_gp(c);
            emit(c, minst_make_3(MI_RV32_ADD, 8u, loc,
                mop_vreg_def(ptr), mop_vreg_use(base), mop_vreg_use(ov)));
            boff = 0;
        }
        MVReg bv = new_gp(c);
        MInst lb = minst_make_3(MI_RV32_LD, 1u, loc, mop_vreg_def(bv), mop_vreg_use(ptr), mop_imm(boff));
        lb.is_signed = false;
        emit(c, lb);
        uint32_t sh = c->target->is_big_endian ? (uint32_t)((7u - bi) * 8u) : (uint32_t)(bi * 8u);
        MVReg sv = bv;
        if (sh > 0u) {
            sv = new_gp(c);
            emit(c, minst_make_3(MI_RV32_SLLI, 8u, loc,
                mop_vreg_def(sv), mop_vreg_use(bv), mop_imm((int64_t)sh)));
        }
        MVReg nxt = new_gp(c);
        emit(c, minst_make_3(MI_RV32_OR, 8u, loc, mop_vreg_def(nxt), mop_vreg_use(acc), mop_vreg_use(sv)));
        acc = nxt;
    }
    return acc;
}

static void isel_call(Mips64ISelCtx *c, const PirInst *inst, uint32_t loc) {
    bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);

    c->mf->has_calls = true;

    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    PirType ret_ty                 = inst->ty;
    bool is_variadic               = csig.is_variadic;
    uint32_t fixed_params          = csig.fixed_count;
    const PirParamDecl *callee_params = csig.params;
    uint32_t callee_param_count    = csig.param_count;
    PirCabiRetInfo cabi_ret        = csig.cabi_ret;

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
        bool     in_reg;
        bool     is_byval_inline;
        uint32_t byval_start_slot;
        uint32_t byval_nslots;
        MVReg   *byval_words;
        MPReg    preg;
        uint64_t stk_off;
        uint8_t  width;
        bool     is_fp;
    } CallArgPlan;

    CallArgPlan *plans = nargs ? (CallArgPlan *)calloc(nargs, sizeof(CallArgPlan)) : NULL;
    if (nargs && !plans) abort();

    /* N64: 8 unified 8-byte arg slots ($a0..$a7 or $f12..$f19); overflow starts at 0($sp). */
    uint32_t slot    = 0u;
    uint64_t stk_off = 0u;

    for (uint32_t i = arg_start; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[1u + i];
        PirType aty = aop->type;
        bool is_va_arg = is_variadic && (i >= fixed_params);
        CallArgPlan *pl = &plans[i];

        if (aop->call_byval_size > 0u) {
            MVReg src_ptr = mat_op(c, aop, loc);
            uint32_t al = (aop->call_byval_align >= 16u) ? 16u : 8u;
            uint32_t start_slot = 0u;
            if (slot < 8u) {
                start_slot = slot;
            } else {
                stk_off = pir_frame_align_up_u64(stk_off, al);
                start_slot = 8u + (uint32_t)(stk_off / 8u);
            }
            uint32_t nslots = (uint32_t)((aop->call_byval_size + 7u) / 8u);
            pl->is_byval_inline  = true;
            pl->byval_start_slot = start_slot;
            pl->byval_nslots     = nslots;
            pl->byval_words      = nslots ? (MVReg *)malloc(nslots * sizeof(MVReg)) : NULL;
            if (nslots && !pl->byval_words) abort();
            for (uint32_t w = 0u; w < nslots; ++w) {
                uint64_t off = (uint64_t)w * 8u;
                uint64_t rem = aop->call_byval_size - off;
                pl->byval_words[w] = load_byval_word64(c, src_ptr, off, rem, aop->call_byval_align, loc);
            }
            uint32_t end_slot = start_slot + nslots;
            slot = (end_slot < 8u) ? end_slot : 8u;
            if (end_slot > 8u) {
                uint64_t end_stk = (uint64_t)(end_slot - 8u) * 8u;
                if (end_stk > stk_off) stk_off = end_stk;
            }
            continue;
        }

        if (aty.kind == PIR_TYPE_VECTOR) {
            c->mf->has_vec = true;
            MVecArr arr = pir_isel_vec_to_arr(aty.u.vec);
            uint8_t mb = pir_isel_vec_arr_mem_bytes(arr);
            uint32_t nwords = (mb == 16u) ? 2u : 1u;
            MVReg vv = mat_op(c, aop, loc);
            if (nwords == 2u) {
                if (is_va_arg) {
                    if (slot < 8u) slot = (slot + 1u) & ~1u;
                    if (slot >= 8u) stk_off = pir_frame_align_up_u64(stk_off, 16u);
                } else if (slot >= 8u || aop->call_force_stack) {
                    stk_off = pir_frame_align_up_u64(stk_off, 16u);
                }
            } else if (slot >= 8u || aop->call_force_stack) {
                uint64_t al = (aop->call_stack_align > 8u) ? (uint64_t)aop->call_stack_align : 8u;
                stk_off = pir_frame_align_up_u64(stk_off, al);
            }
            uint32_t start_slot = (slot < 8u && !aop->call_force_stack)
                                ? slot
                                : (8u + (uint32_t)(stk_off / 8u));
            pl->is_byval_inline  = true;
            pl->byval_start_slot = start_slot;
            pl->byval_nslots     = nwords;
            pl->byval_words      = (MVReg *)malloc((size_t)nwords * sizeof(MVReg));
            if (!pl->byval_words) abort();
            for (uint32_t w = 0u; w < nwords; ++w) {
                MVReg gw = new_gp(c);
                MInst tg = minst_make_3(MI_VEC_TO_GP, mb, loc,
                    mop_vreg_def(gw), mop_vreg_use(vv), mop_imm((int64_t)w));
                tg.arr = arr;
                emit(c, tg);
                pl->byval_words[w] = gw;
            }
            uint32_t end_slot = start_slot + nwords;
            slot = (end_slot < 8u) ? end_slot : 8u;
            if (end_slot > 8u) {
                uint64_t end_stk = (uint64_t)(end_slot - 8u) * 8u;
                if (end_stk > stk_off) stk_off = end_stk;
            }
            continue;
        }

        if (aty.kind == PIR_TYPE_SCALAR &&
            (aty.u.scalar == PIR_SCALAR_F32 || aty.u.scalar == PIR_SCALAR_F64)) {
            MVReg v = mat_op(c, aop, loc);
            uint8_t fw = (aty.u.scalar == PIR_SCALAR_F32) ? 4u : 8u;
            if (slot < 8u) {
                if (is_va_arg) {
                    /* Variadic FP arg passes in GP $a(slot) via dmfc1 / mfc1! */
                    MVReg gv = new_gp(c);
                    emit(c, minst_make_2(MI_RV32_FMV_X_W, fw, loc, mop_vreg_def(gv), mop_vreg_use(v)));
                    pl->vreg   = gv;
                    pl->width  = 8u;
                    pl->is_fp  = false;
                    pl->in_reg = true;
                    pl->preg   = MIPS_GP(4u + slot++);
                } else {
                    pl->vreg   = v;
                    pl->width  = fw;
                    pl->is_fp  = true;
                    pl->in_reg = true;
                    pl->preg   = MIPS_FP(12u + slot++);
                }
            } else {
                pl->vreg    = v;
                pl->width   = fw;
                pl->is_fp   = true;
                pl->in_reg  = false;
                pl->stk_off = stk_off;
                stk_off += 8u;
            }
        } else {
            MVReg v = MVREG_NONE;
            if (aty.kind == PIR_TYPE_SCALAR &&
                (aty.u.scalar == PIR_SCALAR_I8 || aty.u.scalar == PIR_SCALAR_I16 ||
                 aty.u.scalar == PIR_SCALAR_I32)) {
                uint32_t pattr = (!is_va_arg && callee_params && i < callee_param_count)
                                 ? callee_params[i].attrs : 0u;
                if ((pattr & PIR_PATTR_ZEROEXT) != 0u) {
                    v = mat_norm_int(c, aop, aty, false, loc);
                } else if ((pattr & PIR_PATTR_SIGNEXT) != 0u || aty.u.scalar == PIR_SCALAR_I32) {
                    v = mat_norm_int(c, aop, aty, true, loc);
                } else if (is_va_arg) {
                    v = mat_norm_int(c, aop, aty, false, loc);
                } else {
                    v = mat_op(c, aop, loc);
                }
            } else {
                v = mat_op(c, aop, loc);
            }
            pl->vreg  = v;
            pl->width = 8u;
            pl->is_fp = false;
            if (slot < 8u && !aop->call_force_stack) {
                pl->in_reg = true;
                pl->preg   = MIPS_GP(4u + slot++);
            } else {
                uint64_t al = (aop->call_stack_align > 8u) ? (uint64_t)aop->call_stack_align : 8u;
                stk_off = pir_frame_align_up_u64(stk_off, al);
                pl->in_reg  = false;
                pl->stk_off = stk_off;
                stk_off += 8u;
            }
        }
    }

    uint64_t call_out_bytes = pir_frame_align_up_u64(stk_off, 16u);
    if (call_out_bytes > c->mf->max_out_args_bytes) {
        c->mf->max_out_args_bytes = call_out_bytes;
    }

    if (call_out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 8u, loc, mop_imm((int64_t)call_out_bytes)));
    }

    /* Emit stack outgoing stores first. */
    for (uint32_t i = arg_start; i < nargs; ++i) {
        const CallArgPlan *pl = &plans[i];
        if (pl->is_byval_inline) {
            for (uint32_t w = 0u; w < pl->byval_nslots; ++w) {
                uint32_t sl = pl->byval_start_slot + w;
                if (sl >= 8u) {
                    MInst st = minst_make_2(MI_STORE_OUTARG, 8u, loc,
                        mop_vreg_use(pl->byval_words[w]), mop_imm((int64_t)(sl - 8u) * 8));
                    emit(c, st);
                }
            }
        } else if (!pl->in_reg) {
            emit(c, minst_make_2(MI_STORE_OUTARG, pl->width, loc,
                mop_vreg_use(pl->vreg), mop_imm((int64_t)pl->stk_off)));
        }
    }

    if (is_ind) {
        emit(c, minst_make_2(MI_COPY, 8u, loc, mop_preg_def(MIPS_T9), mop_vreg_use(ind_target_v)));
    }

    /* Copy register arguments into $a0..$a7 / $f12..$f19. */
    for (uint32_t i = arg_start; i < nargs; ++i) {
        CallArgPlan *pl = &plans[i];
        if (pl->is_byval_inline) {
            for (uint32_t w = 0u; w < pl->byval_nslots; ++w) {
                uint32_t sl = pl->byval_start_slot + w;
                if (sl < 8u) {
                    MInst cp = minst_make_2(MI_COPY, 8u, loc,
                        mop_preg_def(MIPS_GP(4u + sl)), mop_vreg_use(pl->byval_words[w]));
                    emit(c, cp);
                }
            }
            free(pl->byval_words);
        } else if (pl->in_reg) {
            emit(c, minst_make_2(MI_COPY, pl->width, loc, mop_preg_def(pl->preg), mop_vreg_use(pl->vreg)));
        }
    }
    free(plans);

    if (is_ind) {
        MInst call = minst_make_1(MI_RV32_CALL_IND, 8u, loc, mop_preg_use(MIPS_T9));
        call.is_call  = true;
        emit(c, call);
    } else {
        const PirFunction *cal = &c->mod->funcs.data[inst->operands[0].u.sym.id];
        MInst call = minst_make_1(MI_RV32_CALL, 8u, loc, mop_sym(cal->name, 0, true, false, false));
        call.is_call  = true;
        emit(c, call);
    }

    if (call_out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 8u, loc, mop_imm((int64_t)call_out_bytes)));
    }

    /* Multi-reg return ($v0:$v1 for i128/S16, or $f0:$f2 for {f32,f32}/{f64,f64}). */
    if (cabi_ret.kind == PIR_CABI_RET_MULTI_REG && hidden_out_v != MVREG_NONE) {
        uint32_t rg = 0u, rf = 0u;
        MVReg saved_v[4];
        uint8_t saved_w[4];
        bool saved_fp[4];
        uint64_t saved_off[8];
        pir_isel_compute_multi_ret_offsets(&cabi_ret, 8u, saved_off);
        for (uint32_t k = 0u; k < cabi_ret.reg_count; ++k) {
            PirType rt = cabi_ret.regs[k];
            saved_fp[k] = (mips64_rclass(rt) == MREG_CLASS_FP);
            saved_w[k]  = mips64_mem_bytes(rt);
            MPReg pr = saved_fp[k] ? MIPS_FP(rf++ * 2u) : MIPS_GP(2u + rg++);
            saved_v[k] = new_vreg_for_type(c, rt);
            emit(c, minst_make_2(MI_COPY, mips64_vreg_bytes(rt), loc,
                mop_vreg_def(saved_v[k]), mop_preg_use(pr)));
        }
        uint32_t agg_al = cabi_ret.agg_align > 0u ? cabi_ret.agg_align : 1u;
        for (uint32_t k = 0u; k < cabi_ret.reg_count; ++k) {
            uint64_t off = saved_off[k];
            uint64_t rem = (cabi_ret.agg_size > off) ? (cabi_ret.agg_size - off) : 0u;
            bool unaligned = (saved_w[k] > 1u) && ((off % saved_w[k]) != 0u || agg_al < saved_w[k]);
            if (!saved_fp[k] && (rem < saved_w[k] || unaligned)) {
                uint64_t nbytes = (rem < saved_w[k]) ? rem : saved_w[k];
                for (uint64_t bi = 0u; bi < nbytes; ++bi) {
                    uint32_t sh = c->target->is_big_endian ? (uint32_t)((7u - bi) * 8u) : (uint32_t)(bi * 8u);
                    MVReg bv = saved_v[k];
                    if (sh > 0u) {
                        MVReg tmp = new_gp(c);
                        emit(c, minst_make_3(MI_RV32_SRLI, 8u, loc,
                            mop_vreg_def(tmp), mop_vreg_use(saved_v[k]), mop_imm((int64_t)sh)));
                        bv = tmp;
                    }
                    emit(c, minst_make_3(MI_RV32_ST, 1u, loc,
                        mop_vreg_use(bv), mop_vreg_use(hidden_out_v), mop_imm((int64_t)(off + bi))));
                }
            } else if (saved_fp[k] && unaligned) {
                uint32_t sl = get_xfer_slot(c);
                emit(c, minst_make_2(MI_STORE_SLOT, saved_w[k], loc, mop_vreg_use(saved_v[k]), mop_slot(sl)));
                MVReg saddr = new_gp(c);
                emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc, mop_vreg_def(saddr), mop_slot(sl), mop_imm(0)));
                emit_copy_bytes_mem(c, hidden_out_v, off, saddr, 0u, saved_w[k], loc);
            } else {
                emit(c, minst_make_3(saved_fp[k] ? MI_RV32_FST : MI_RV32_ST, saved_w[k], loc,
                    mop_vreg_use(saved_v[k]), mop_vreg_use(hidden_out_v), mop_imm((int64_t)off)));
            }
        }
        return;
    }

    if (inst->results[0] != PIR_INVALID_ID &&
        !(ret_ty.kind == PIR_TYPE_SCALAR && ret_ty.u.scalar == PIR_SCALAR_VOID)) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (ret_ty.kind == PIR_TYPE_VECTOR) {
            c->mf->has_vec = true;
            MVecArr arr = pir_isel_vec_to_arr(ret_ty.u.vec);
            uint8_t mb = pir_isel_vec_arr_mem_bytes(arr);
            MVReg lo = new_gp(c);
            emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(lo), mop_preg_use(MIPS_V0)));
            if (mb == 16u) {
                MVReg hi = new_gp(c);
                emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(hi), mop_preg_use(MIPS_V1)));
                MInst fg = minst_make_3(MI_VEC_FROM_GP, 16u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lo), mop_vreg_use(hi));
                fg.arr = arr;
                emit(c, fg);
            } else {
                MInst fg = minst_make_2(MI_VEC_FROM_GP, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lo));
                fg.arr = arr;
                emit(c, fg);
            }
        } else {
            MPReg rpreg = (mips64_rclass(ret_ty) == MREG_CLASS_FP) ? MIPS_FP(0u) : MIPS_V0;
            emit(c, minst_make_2(MI_COPY, mips64_vreg_bytes(ret_ty), loc, mop_vreg_def(dst), mop_preg_use(rpreg)));
        }
    }
}

static void mips64_emit_scalar_div_rem(Mips64ISelCtx *c, PirOpcode op, PirType el_ty,
                                       uint32_t flags, MVReg lhs, MVReg rhs, MVReg dst, uint32_t loc) {
    PirScalarType sc = el_ty.u.scalar;
    bool is_s   = (op == PIR_OP_DIV_S || op == PIR_OP_REM_S);
    bool is_rem = (op == PIR_OP_REM_S || op == PIR_OP_REM_U);
    uint8_t opw = (sc == PIR_SCALAR_I64) ? 8u : 4u;

    if (!(flags & PIR_FLAG_UNSAFE)) {
        emit_bcc_trap(c, MCOND_EQ, rhs, MVREG_NONE, loc);
        if (is_s && !(flags & PIR_FLAG_WRAP)) {
            int64_t min_v = (sc == PIR_SCALAR_I8)  ? INT8_MIN
                          : (sc == PIR_SCALAR_I16) ? INT16_MIN
                          : (sc == PIR_SCALAR_I32) ? INT32_MIN
                                                   : INT64_MIN;
            MVReg cmin = new_gp(c), cm1 = new_gp(c);
            MVReg d1 = new_gp(c), d2 = new_gp(c), both = new_gp(c);
            emit_li(c, cmin, min_v, loc);
            emit_li(c, cm1, -1, loc);
            emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
                mop_vreg_def(d1), mop_vreg_use(lhs), mop_vreg_use(cmin)));
            emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
                mop_vreg_def(d2), mop_vreg_use(rhs), mop_vreg_use(cm1)));
            emit(c, minst_make_3(MI_RV32_OR, 8u, loc,
                mop_vreg_def(both), mop_vreg_use(d1), mop_vreg_use(d2)));
            emit_bcc_trap(c, MCOND_EQ, both, MVREG_NONE, loc);
        }
    }

    if (is_s && (flags & PIR_FLAG_WRAP) && (sc == PIR_SCALAR_I32 || sc == PIR_SCALAR_I64)) {
        int64_t min_v = (sc == PIR_SCALAR_I32) ? (int64_t)INT32_MIN : INT64_MIN;
        MVReg cmin = new_gp(c), cm1 = new_gp(c);
        MVReg d1 = new_gp(c), d2 = new_gp(c), both = new_gp(c);
        emit_li(c, cmin, min_v, loc);
        emit_li(c, cm1, -1, loc);
        emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
            mop_vreg_def(d1), mop_vreg_use(lhs), mop_vreg_use(cmin)));
        emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
            mop_vreg_def(d2), mop_vreg_use(rhs), mop_vreg_use(cm1)));
        emit(c, minst_make_3(MI_RV32_OR, 8u, loc,
            mop_vreg_def(both), mop_vreg_use(d1), mop_vreg_use(d2)));

        uint32_t ovf_blk = mfunc_new_block(c->mf, "div_ovf");
        uint32_t nrm_blk = mfunc_new_block(c->mf, "div_nrm");
        uint32_t dn_blk  = mfunc_new_block(c->mf, "div_dn");

        emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
            mop_cond(MCOND_EQ), mop_vreg_use(both), mop_preg_use(MIPS_ZERO), mop_block(ovf_blk)));
        emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(nrm_blk)));
        mfunc_add_edge(c->mf, c->cur_mblk, ovf_blk);
        mfunc_add_edge(c->mf, c->cur_mblk, nrm_blk);

        c->cur_mblk = ovf_blk;
        emit_li(c, dst, is_rem ? 0 : min_v, loc);
        emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(dn_blk)));
        mfunc_add_edge(c->mf, ovf_blk, dn_blk);

        c->cur_mblk = nrm_blk;
        emit(c, minst_make_3(is_rem ? MI_RV32_REM : MI_RV32_DIV, opw, loc,
            mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
        emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(dn_blk)));
        mfunc_add_edge(c->mf, nrm_blk, dn_blk);

        c->cur_mblk = dn_blk;
        return;
    }

    uint8_t div_w = (sc == PIR_SCALAR_I64 || !is_s) ? 8u : 4u;
    MOpcode dop = is_s ? (is_rem ? MI_RV32_REM : MI_RV32_DIV)
                       : (is_rem ? MI_RV32_REMU : MI_RV32_DIVU);
    emit(c, minst_make_3(dop, div_w, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
}

static void mips64_emit_scalar_itofp_cb(void *vctx, bool is_signed, PirType src_ty, PirType dst_ty,
                                        MVReg src, MVReg dst, uint32_t loc) {
    Mips64ISelCtx *c = (Mips64ISelCtx *)vctx;
    uint8_t int_w = (src_ty.kind == PIR_TYPE_SCALAR && src_ty.u.scalar == PIR_SCALAR_I64) ? 8u : 4u;
    MInst cv = minst_make(is_signed ? MI_RV32_FCVT_F_W : MI_RV32_FCVT_F_WU, mips64_vreg_bytes(dst_ty), loc);
    cv.aux_width = int_w;
    cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
    emit(c, cv);
}

static void mips64_emit_scalar_fptoi(Mips64ISelCtx *c, bool is_s, PirType src_ty, PirType dst_ty,
                                     uint32_t flags, MVReg src, MVReg dst, uint32_t loc) {
    uint8_t fw = mips64_vreg_bytes(src_ty);
    PirScalarType dsc = dst_ty.u.scalar;
    uint8_t int_w = (dsc == PIR_SCALAR_I64) ? 8u : 4u;

    if (flags & PIR_FLAG_UNSAFE) {
        MInst cv = minst_make(is_s ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, fw, loc);
        cv.aux_width = int_w;
        cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
        emit(c, cv);
        return;
    }

    MVReg fd = src;
    if (fw == 4u) {
        fd = new_fp(c, 8u);
        emit(c, minst_make_2(MI_RV32_FCVT_D_S, 8u, loc, mop_vreg_def(fd), mop_vreg_use(src)));
    }

    if (flags & PIR_FLAG_TRAP) {
        MVReg ord = new_gp(c);
        emit(c, minst_make_3(MI_RV32_FEQ, 8u, loc,
            mop_vreg_def(ord), mop_vreg_use(fd), mop_vreg_use(fd)));
        emit_bcc_trap(c, MCOND_EQ, ord, MVREG_NONE, loc);

        uint8_t dw = (dsc == PIR_SCALAR_I8) ? 1u : (dsc == PIR_SCALAR_I16) ? 2u
                   : (dsc == PIR_SCALAR_I32) ? 4u : 8u;
        PirFptoiBounds b = pir_isel_fptoi_bounds(is_s, dw);
        MVReg fl = new_fp(c, 8u), fh = new_fp(c, 8u);
        emit_imm_fp(c, fl, b.lo_f64_bits, 8u, loc);
        emit_imm_fp(c, fh, b.hi_f64_bits, 8u, loc);
        MVReg bad_lo = new_gp(c), bad_hi = new_gp(c);
        emit(c, minst_make_3(b.lo_use_lt ? MI_RV32_FLT : MI_RV32_FLE, 8u, loc,
            mop_vreg_def(bad_lo), mop_vreg_use(fd), mop_vreg_use(fl)));
        emit_bcc_trap(c, MCOND_NE, bad_lo, MVREG_NONE, loc);
        emit(c, minst_make_3(MI_RV32_FLE, 8u, loc,
            mop_vreg_def(bad_hi), mop_vreg_use(fh), mop_vreg_use(fd)));
        emit_bcc_trap(c, MCOND_NE, bad_hi, MVREG_NONE, loc);

        MInst cv = minst_make(is_s ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, 8u, loc);
        cv.aux_width = int_w;
        cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(fd);
        emit(c, cv);
        return;
    }

    uint64_t lo_f = 0u, hi_f = 0u;
    int64_t  lo_i = 0,  hi_i = 0;
    if (is_s) {
        if (dsc == PIR_SCALAR_I8) {
            lo_f = 0xC060000000000000ULL; hi_f = 0x405FC00000000000ULL; lo_i = INT8_MIN;  hi_i = INT8_MAX;
        } else if (dsc == PIR_SCALAR_I16) {
            lo_f = 0xC0E0000000000000ULL; hi_f = 0x40DFFFC000000000ULL; lo_i = INT16_MIN; hi_i = INT16_MAX;
        } else if (dsc == PIR_SCALAR_I32) {
            lo_f = 0xC1E0000000000000ULL; hi_f = 0x41DFFFFFFFC00000ULL; lo_i = INT32_MIN; hi_i = INT32_MAX;
        } else {
            lo_f = 0xC3E0000000000000ULL; hi_f = 0x43E0000000000000ULL; lo_i = INT64_MIN; hi_i = INT64_MAX;
        }
    } else {
        lo_f = 0x0000000000000000ULL; lo_i = 0;
        if (dsc == PIR_SCALAR_I8) {
            hi_f = 0x406FE00000000000ULL; hi_i = 255;
        } else if (dsc == PIR_SCALAR_I16) {
            hi_f = 0x40EFFFE000000000ULL; hi_i = 65535;
        } else if (dsc == PIR_SCALAR_I32) {
            hi_f = 0x41EFFFFFFFE00000ULL; hi_i = (int64_t)(int32_t)0xFFFFFFFFu;
        } else {
            hi_f = 0x43F0000000000000ULL; hi_i = (int64_t)UINT64_MAX;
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
    emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
        mop_cond(MCOND_EQ), mop_vreg_use(ord), mop_preg_use(MIPS_ZERO), mop_block(blk_nan)));
    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(blk_c1)));
    mfunc_add_edge(c->mf, c->cur_mblk, blk_nan);
    mfunc_add_edge(c->mf, c->cur_mblk, blk_c1);

    c->cur_mblk = blk_nan;
    emit_li(c, dst, 0, loc);
    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(blk_dn)));
    mfunc_add_edge(c->mf, blk_nan, blk_dn);

    c->cur_mblk = blk_c1;
    MVReg fl = new_fp(c, 8u), is_lo = new_gp(c);
    emit_imm_fp(c, fl, lo_f, 8u, loc);
    emit(c, minst_make_3(MI_RV32_FLE, 8u, loc,
        mop_vreg_def(is_lo), mop_vreg_use(fd), mop_vreg_use(fl)));
    emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
        mop_cond(MCOND_NE), mop_vreg_use(is_lo), mop_preg_use(MIPS_ZERO), mop_block(blk_lo)));
    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(blk_c2)));
    mfunc_add_edge(c->mf, blk_c1, blk_lo);
    mfunc_add_edge(c->mf, blk_c1, blk_c2);

    c->cur_mblk = blk_lo;
    emit_li(c, dst, lo_i, loc);
    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(blk_dn)));
    mfunc_add_edge(c->mf, blk_lo, blk_dn);

    c->cur_mblk = blk_c2;
    MVReg fh = new_fp(c, 8u), is_hi = new_gp(c);
    emit_imm_fp(c, fh, hi_f, 8u, loc);
    emit(c, minst_make_3(MI_RV32_FLE, 8u, loc,
        mop_vreg_def(is_hi), mop_vreg_use(fh), mop_vreg_use(fd)));
    emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
        mop_cond(MCOND_NE), mop_vreg_use(is_hi), mop_preg_use(MIPS_ZERO), mop_block(blk_hi)));
    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(blk_ok)));
    mfunc_add_edge(c->mf, blk_c2, blk_hi);
    mfunc_add_edge(c->mf, blk_c2, blk_ok);

    c->cur_mblk = blk_hi;
    emit_li(c, dst, hi_i, loc);
    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(blk_dn)));
    mfunc_add_edge(c->mf, blk_hi, blk_dn);

    c->cur_mblk = blk_ok;
    MInst cv = minst_make(is_s ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, 8u, loc);
    cv.aux_width = int_w;
    cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(fd);
    emit(c, cv);
    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(blk_dn)));
    mfunc_add_edge(c->mf, blk_ok, blk_dn);

    c->cur_mblk = blk_dn;
}

static bool mips64_try_isel_vec(Mips64ISelCtx *c, const PirInst *inst, uint32_t loc) {
    if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE ||
        inst->op == PIR_OP_CALL || inst->op == PIR_OP_CALL_INDIRECT ||
        inst->op == PIR_OP_RET) {
        return false;
    }
    bool dst_is_vec = (inst->ty.kind == PIR_TYPE_VECTOR);
    bool op0_is_vec = (inst->operand_count >= 1u && inst->operands[0].type.kind == PIR_TYPE_VECTOR);
    if (!dst_is_vec && !op0_is_vec &&
        inst->op != PIR_OP_SPLAT && inst->op != PIR_OP_EXTRACT &&
        inst->op != PIR_OP_INSERT && inst->op != PIR_OP_SHUFFLE) {
        return false;
    }

    c->mf->has_vec = true;
    MVReg dst0 = (inst->results[0] != PIR_INVALID_ID) ? c->val_vreg[inst->results[0]] : MVREG_NONE;

    /* Vector DIV/REM: scalarize per lane keeping c->cur_mblk synchronized across trap/ovf blocks. */
    if (dst_is_vec && (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_DIV_U ||
                       inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U)) {
        PirVecType vt = inst->ty.u.vec;
        MVecArr arr = pir_isel_vec_to_arr(vt);
        PirType el_ty = pir_type_scalar(pir_vec_elem_scalar(vt));
        uint32_t lanes = pir_vec_lanes(vt);
        bool is_s = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
        MVReg va = mat_op(c, &inst->operands[0], loc);
        MVReg vb = mat_op(c, &inst->operands[1], loc);
        MVReg acc = MVREG_NONE;
        for (uint32_t l = 0u; l < lanes; ++l) {
            MVReg la = new_gp(c), lb = new_gp(c), lr = new_gp(c);
            MInst ea = minst_make_3(MI_VEC_EXTRACT, 16u, loc, mop_vreg_def(la), mop_vreg_use(va), mop_imm((int64_t)l));
            ea.arr = arr; ea.is_signed = is_s; emit(c, ea);
            MInst eb = minst_make_3(MI_VEC_EXTRACT, 16u, loc, mop_vreg_def(lb), mop_vreg_use(vb), mop_imm((int64_t)l));
            eb.arr = arr; eb.is_signed = is_s; emit(c, eb);
            mips64_emit_scalar_div_rem(c, inst->op, el_ty, inst->flags, la, lb, lr, loc);
            MVReg nxt = (l + 1u == lanes) ? dst0 : new_fp(c, 16u);
            if (l == 0u) {
                MInst sp = minst_make_2(MI_VEC_SPLAT, 16u, loc, mop_vreg_def(nxt), mop_vreg_use(lr));
                sp.arr = arr; emit(c, sp);
            } else {
                MInst ii = minst_make_4(MI_VEC_INSERT, 16u, loc, mop_vreg_def(nxt), mop_vreg_use(acc),
                                        mop_vreg_use(lr), mop_imm((int64_t)l));
                ii.arr = arr; emit(c, ii);
            }
            acc = nxt;
        }
        return true;
    }

    /* Vector FPTOSI/FPTOUI (non-unsafe or mixed width): scalarize per lane keeping c->cur_mblk synced. */
    if (dst_is_vec && (inst->op == PIR_OP_FPTOSI || inst->op == PIR_OP_FPTOUI)) {
        PirVecType svt = inst->operands[0].type.u.vec;
        PirVecType dvt = inst->ty.u.vec;
        uint32_t sb = pir_scalar_bits(pir_vec_elem_scalar(svt), 8u);
        uint32_t db = pir_scalar_bits(pir_vec_elem_scalar(dvt), 8u);
        if (!(sb == db && (sb == 32u || sb == 64u) && (inst->flags & PIR_FLAG_UNSAFE) != 0u)) {
            bool is_s = (inst->op == PIR_OP_FPTOSI);
            PirType sel_ty = pir_type_scalar(pir_vec_elem_scalar(svt));
            PirType del_ty = pir_type_scalar(pir_vec_elem_scalar(dvt));
            MVecArr sarr = pir_isel_vec_to_arr(svt);
            MVecArr darr = pir_isel_vec_to_arr(dvt);
            uint32_t lanes = pir_vec_lanes(dvt);
            uint8_t sw = (uint8_t)(sb / 8u);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MVReg acc = MVREG_NONE;
            for (uint32_t l = 0u; l < lanes; ++l) {
                MVReg ls = new_fp(c, sw);
                MVReg ld = new_gp(c);
                MInst ex = minst_make_3(MI_VEC_EXTRACT, 16u, loc, mop_vreg_def(ls), mop_vreg_use(src), mop_imm((int64_t)l));
                ex.arr = sarr; ex.aux_id = 1u; emit(c, ex);
                mips64_emit_scalar_fptoi(c, is_s, sel_ty, del_ty, inst->flags, ls, ld, loc);
                MVReg nxt = (l + 1u == lanes) ? dst0 : new_fp(c, 16u);
                if (l == 0u) {
                    MInst sp = minst_make_2(MI_VEC_SPLAT, 16u, loc, mop_vreg_def(nxt), mop_vreg_use(ld));
                    sp.arr = darr; emit(c, sp);
                } else {
                    MInst ii = minst_make_4(MI_VEC_INSERT, 16u, loc, mop_vreg_def(nxt), mop_vreg_use(acc),
                                            mop_vreg_use(ld), mop_imm((int64_t)l));
                    ii.arr = darr; emit(c, ii);
                }
                acc = nxt;
            }
            return true;
        }
    }

    /* Scalar-condition vector select: broadcast scalar cond != 0 to all-1s/0s mask, then MI_VEC_SELECT. */
    if (dst_is_vec && inst->op == PIR_OP_SELECT &&
        inst->operands[0].type.kind == PIR_TYPE_SCALAR) {
        MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
        MVReg cond = mat_op(c, &inst->operands[0], loc);
        if (!mips64_is_bool_val(c, &inst->operands[0])) {
            cond = normalize_val_int(c, cond, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I8), false, loc);
        }
        MVReg nz = new_gp(c), mask_gp = new_gp(c), mask_v = new_fp(c, 16u);
        emit(c, minst_make_2(MI_RV32_SNEZ, 8u, loc, mop_vreg_def(nz), mop_vreg_use(cond)));
        emit(c, minst_make_3(MI_RV32_SUB, 8u, loc, mop_vreg_def(mask_gp), mop_preg_use(MIPS_ZERO), mop_vreg_use(nz)));
        MInst sp = minst_make_2(MI_VEC_SPLAT, 16u, loc, mop_vreg_def(mask_v), mop_vreg_use(mask_gp));
        sp.arr = MARR_2D;
        emit(c, sp);
        MVReg tv = mat_op(c, &inst->operands[1], loc);
        MVReg fv = mat_op(c, &inst->operands[2], loc);
        MInst sel = minst_make_4(MI_VEC_SELECT, 16u, loc, mop_vreg_def(dst0),
                                 mop_vreg_use(mask_v), mop_vreg_use(tv), mop_vreg_use(fv));
        sel.arr = arr;
        emit(c, sel);
        return true;
    }

    /* Big-Endian vector bitcast with differing element widths: re-interpret through 16B stack slot / GP. */
    if (inst->op == PIR_OP_BITCAST && c->target->is_big_endian) {
        PirType sty = inst->operands[0].type;
        if (dst_is_vec && op0_is_vec) {
            MVecArr sarr = pir_isel_vec_to_arr(sty.u.vec);
            MVecArr darr = pir_isel_vec_to_arr(inst->ty.u.vec);
            if (pir_isel_vec_arr_elem_bytes(sarr) != pir_isel_vec_arr_elem_bytes(darr)) {
                MVReg src = mat_op(c, &inst->operands[0], loc);
                uint32_t sl = get_vec_xfer_slot(c);
                MVReg saddr = new_gp(c);
                emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc, mop_vreg_def(saddr), mop_slot(sl), mop_imm(0)));
                MInst st = minst_make_3(MI_VEC_ST, pir_isel_vec_arr_mem_bytes(sarr), loc,
                    mop_vreg_use(src), mop_vreg_use(saddr), mop_imm(0));
                st.arr = sarr;
                emit(c, st);
                MInst ld = minst_make_3(MI_VEC_LD, pir_isel_vec_arr_mem_bytes(darr), loc,
                    mop_vreg_def(dst0), mop_vreg_use(saddr), mop_imm(0));
                ld.arr = darr;
                emit(c, ld);
                return true;
            }
        } else if (dst_is_vec && sty.kind == PIR_TYPE_SCALAR && pir_scalar_is_float(sty.u.scalar)) {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MVReg gp = new_gp(c);
            emit(c, minst_make_2(MI_RV32_FMV_X_W, 8u, loc, mop_vreg_def(gp), mop_vreg_use(src)));
            MInst fg = minst_make_2(MI_VEC_FROM_GP, 8u, loc, mop_vreg_def(dst0), mop_vreg_use(gp));
            fg.arr = pir_isel_vec_to_arr(inst->ty.u.vec);
            emit(c, fg);
            return true;
        } else if (op0_is_vec && inst->ty.kind == PIR_TYPE_SCALAR && pir_scalar_is_float(inst->ty.u.scalar)) {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MVReg gp = new_gp(c);
            MInst tg = minst_make_3(MI_VEC_TO_GP, 8u, loc, mop_vreg_def(gp), mop_vreg_use(src), mop_imm(0));
            tg.arr = pir_isel_vec_to_arr(sty.u.vec);
            emit(c, tg);
            emit(c, minst_make_2(MI_RV32_FMV_W_X, 8u, loc, mop_vreg_def(dst0), mop_vreg_use(gp)));
            return true;
        }
    }

    PirVecIselHooks vh;
    memset(&vh, 0, sizeof(vh));
    vh.mf               = c->mf;
    vh.fn               = c->fn;
    vh.cur_mblk         = c->cur_mblk;
    vh.ctx              = c;
    vh.mat_op           = mat_op_cb;
    vh.emit_scalar_itofp = mips64_emit_scalar_itofp_cb;
    return pir_isel_emit_vec_inst(&vh, inst, dst0, loc);
}

static void isel_inst(Mips64ISelCtx *c, const PirInst *inst) {
    uint32_t loc = inst->loc_idx;

    if (mips64_try_isel_vec(c, inst, loc)) {
        return;
    }

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_IMM_FLOAT) {
                emit_imm_fp(c, dst, inst->operands[0].u.imm_float.bits, mips64_vreg_bytes(inst->ty), loc);
            } else if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            } else {
                uint64_t v = pir_isel_eval_imm_u64(&inst->operands[0]);
                emit_li(c, dst, (int64_t)v, loc);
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
            uint8_t opw = (sc == PIR_SCALAR_I64 || sc == PIR_SCALAR_PTR) ? 8u : 4u;
            bool is_add = (inst->op == PIR_OP_ADD);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                if (!is_add && inst->operands[0].kind == PIR_OPER_IMM_INT &&
                    pir_isel_eval_imm_u64(&inst->operands[0]) == 0u) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_3(MI_RV32_SUB, opw, loc,
                        mop_vreg_def(dst), mop_preg_use(MIPS_ZERO), mop_vreg_use(rhs)));
                    return;
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    int64_t imm = (opw == 4u)
                                  ? (int64_t)(int32_t)(uint32_t)pir_isel_eval_imm_u64(&inst->operands[1])
                                  : (int64_t)pir_isel_eval_imm_u64(&inst->operands[1]);
                    if (imm != INT64_MIN) {
                        int64_t adj = is_add ? imm : -imm;
                        if (fits_simm16(adj)) {
                            emit(c, minst_make_3(MI_RV32_ADDI, opw, loc,
                                mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(adj)));
                            return;
                        }
                    }
                }
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst mi = minst_make_3(is_add ? MI_RV32_ADD : MI_RV32_SUB, opw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, mi);
                return;
            }

            MVReg lhs = mat_norm_int(c, &inst->operands[0], inst->ty, trap_s, loc);
            MVReg rhs = mat_norm_int(c, &inst->operands[1], inst->ty, trap_s, loc);
            bool need_sext32 = (trap_u && sc == PIR_SCALAR_I32);
            MVReg res = need_sext32 ? new_gp(c) : dst;
            emit(c, minst_make_3(is_add ? MI_RV32_ADD : MI_RV32_SUB, 8u, loc,
                mop_vreg_def(res), mop_vreg_use(lhs), mop_vreg_use(rhs)));

            if (sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16 || sc == PIR_SCALAR_I32) {
                uint8_t bits = (sc == PIR_SCALAR_I8) ? 8u : (sc == PIR_SCALAR_I16) ? 16u : 32u;
                MVReg chk = trap_s ? emit_sext_bits(c, res, bits, loc) : emit_zext_bits(c, res, bits, loc);
                emit_bcc_trap(c, MCOND_NE, res, chk, loc);
                if (need_sext32) {
                    MVReg s = emit_sext_bits(c, res, 32u, loc);
                    emit_copy(c, dst, s, 8u, loc);
                }
            } else if (trap_u) {
                if (is_add) emit_bcc_trap(c, MCOND_CC, res, lhs, loc);
                else        emit_bcc_trap(c, MCOND_CC, lhs, rhs, loc);
            } else {
                MVReg x1 = new_gp(c), x2 = new_gp(c), x3 = new_gp(c);
                emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
                    mop_vreg_def(x1), mop_vreg_use(is_add ? res : lhs), mop_vreg_use(is_add ? lhs : rhs)));
                emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
                    mop_vreg_def(x2), mop_vreg_use(is_add ? res : lhs), mop_vreg_use(is_add ? rhs : res)));
                emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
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
            uint8_t opw = (sc == PIR_SCALAR_I64 || trap_s || trap_u) ? 8u : 4u;

            MVReg lhs = (trap_s || trap_u)
                        ? mat_norm_int(c, &inst->operands[0], inst->ty, trap_s, loc)
                        : mat_op(c, &inst->operands[0], loc);
            MVReg rhs = (trap_s || trap_u)
                        ? mat_norm_int(c, &inst->operands[1], inst->ty, trap_s, loc)
                        : mat_op(c, &inst->operands[1], loc);

            bool need_sext32 = (trap_u && sc == PIR_SCALAR_I32);
            MVReg res = need_sext32 ? new_gp(c) : dst;
            emit(c, minst_make_3(MI_RV32_MUL, opw, loc,
                mop_vreg_def(res), mop_vreg_use(lhs), mop_vreg_use(rhs)));

            if (!trap_s && !trap_u) return;

            if (sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16 || sc == PIR_SCALAR_I32) {
                uint8_t bits = (sc == PIR_SCALAR_I8) ? 8u : (sc == PIR_SCALAR_I16) ? 16u : 32u;
                MVReg chk = trap_s ? emit_sext_bits(c, res, bits, loc) : emit_zext_bits(c, res, bits, loc);
                emit_bcc_trap(c, MCOND_NE, res, chk, loc);
                if (need_sext32) {
                    MVReg s = emit_sext_bits(c, res, 32u, loc);
                    emit_copy(c, dst, s, 8u, loc);
                }
            } else if (trap_u) {
                MVReg hi = new_gp(c);
                MInst mh = minst_make_3(MI_RV32_MULHU, 8u, loc,
                    mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, mh);
                emit_bcc_trap(c, MCOND_NE, hi, MVREG_NONE, loc);
            } else {
                MVReg hi = new_gp(c), sgn = new_gp(c);
                emit(c, minst_make_3(MI_RV32_MULH, 8u, loc,
                    mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_SRAI, 8u, loc,
                    mop_vreg_def(sgn), mop_vreg_use(res), mop_imm(63)));
                emit_bcc_trap(c, MCOND_NE, hi, sgn, loc);
            }
            return;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            MVReg rlo = c->val_vreg[inst->results[0]];
            MVReg rhi = c->val_vreg[inst->results[1]];
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            MVReg lhs = mat_norm_int(c, &inst->operands[0], inst->ty, is_s, loc);
            MVReg rhs = mat_norm_int(c, &inst->operands[1], inst->ty, is_s, loc);
            if (inst->ty.u.scalar == PIR_SCALAR_I64) {
                MInst mw = minst_make_4(MI_T2_MUL_WIDE, 8u, loc,
                    mop_vreg_def(rlo), mop_vreg_def(rhi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                mw.is_signed = is_s;
                emit(c, mw);
            } else {
                uint32_t bits = pir_scalar_bits(inst->ty.u.scalar, 8u);
                MVReg prod = new_gp(c);
                emit(c, minst_make_3(MI_RV32_MUL, 8u, loc,
                    mop_vreg_def(prod), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit_copy(c, rlo, prod, 8u, loc);
                emit(c, minst_make_3(is_s ? MI_RV32_SRAI : MI_RV32_SRLI, 8u, loc,
                    mop_vreg_def(rhi), mop_vreg_use(prod), mop_imm((int64_t)bits)));
            }
            return;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_s = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            MVReg lhs = mat_norm_int(c, &inst->operands[0], inst->ty, is_s, loc);
            MVReg rhs = mat_norm_int(c, &inst->operands[1], inst->ty, is_s, loc);
            mips64_emit_scalar_div_rem(c, inst->op, inst->ty, inst->flags, lhs, rhs, dst, loc);
            return;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->op == PIR_OP_OR) {
                PirValueId rx = PIR_INVALID_ID;
                uint32_t rsh = 0u, i0 = 0u, i1 = 0u;
                if (mips64_match_rotr(c, inst, &rx, &rsh, &i0, &i1)) {
                    uint8_t rw = (inst->ty.u.scalar == PIR_SCALAR_I32) ? 4u : 8u;
                    MInst ro = minst_make_3(MI_RV32_SRLI, rw, loc,
                        mop_vreg_def(dst), mop_vreg_use(c->val_vreg[rx]), mop_imm((int64_t)rsh));
                    ro.aux_id = 1u; /* MIPS64r2 rotr / drotr / drotr32 */
                    emit(c, ro);
                    return;
                }
            }
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t uimm = pir_isel_eval_imm_u64(&inst->operands[1]);
                if (fits_uimm16(uimm)) {
                    MOpcode iop = (inst->op == PIR_OP_AND) ? MI_RV32_ANDI
                                : (inst->op == PIR_OP_OR)  ? MI_RV32_ORI : MI_RV32_XORI;
                    emit(c, minst_make_3(iop, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)uimm)));
                    return;
                }
            }
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MOpcode rop = (inst->op == PIR_OP_AND) ? MI_RV32_AND
                        : (inst->op == PIR_OP_OR)  ? MI_RV32_OR : MI_RV32_XOR;
            emit(c, minst_make_3(rop, 8u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            PirScalarType sc = inst->ty.u.scalar;
            uint32_t bits = pir_scalar_bits(sc, 8u);
            uint8_t opw = (sc == PIR_SCALAR_I64) ? 8u : 4u;
            MVReg lhs = (inst->op == PIR_OP_SHR)
                        ? mat_norm_int(c, &inst->operands[0], inst->ty, false, loc)
                        : (inst->op == PIR_OP_SAR)
                        ? mat_norm_int(c, &inst->operands[0], inst->ty, true, loc)
                        : mat_op(c, &inst->operands[0], loc);

            /* For 32-bit SHR on MIPS64, zero-extended lhs + 64-bit dsrl/dsrlv is exact; srl works too if bit 31 handled. */
            if (sc != PIR_SCALAR_I64 && inst->op == PIR_OP_SHR) opw = 8u;
            if (sc == PIR_SCALAR_I8 || sc == PIR_SCALAR_I16)    opw = 8u;

            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t sh = pir_isel_eval_imm_u64(&inst->operands[1]);
                if (sc == PIR_SCALAR_I8)  sh &= 0xFFu;
                if (sc == PIR_SCALAR_I16) sh &= 0xFFFFu;
                if (sc == PIR_SCALAR_I32) sh &= 0xFFFFFFFFu;
                if ((inst->flags & PIR_FLAG_TRAP) && sh >= bits) {
                    MInst tr = minst_make(MI_RV32_UNIMP, 8u, loc);
                    emit(c, tr);
                    emit_li(c, dst, 0, loc);
                    return;
                }
                sh &= (bits - 1u);
                MOpcode sop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLLI
                            : (inst->op == PIR_OP_SHR) ? MI_RV32_SRLI : MI_RV32_SRAI;
                emit(c, minst_make_3(sop, opw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)sh)));
                return;
            }
            MVReg rhs = (inst->flags & PIR_FLAG_TRAP)
                        ? mat_norm_int(c, &inst->operands[1], inst->ty, false, loc)
                        : mat_op(c, &inst->operands[1], loc);
            if (inst->flags & PIR_FLAG_TRAP) {
                MVReg lim = new_gp(c);
                emit_li(c, lim, (int64_t)bits, loc);
                emit_bcc_trap(c, MCOND_CS, rhs, lim, loc);
            }
            if (bits < 64u) {
                MVReg m = new_gp(c);
                emit(c, minst_make_3(MI_RV32_ANDI, 8u, loc,
                    mop_vreg_def(m), mop_vreg_use(rhs), mop_imm((int64_t)(bits - 1u))));
                rhs = m;
            }
            MOpcode sop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLL
                        : (inst->op == PIR_OP_SHR) ? MI_RV32_SRL : MI_RV32_SRA;
            emit(c, minst_make_3(sop, opw, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            uint8_t w = mips64_vreg_bytes(inst->ty);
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
            emit(c, minst_make_2(fop, mips64_vreg_bytes(inst->ty), loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LT_U:
        case PIR_OP_CMP_LE_S: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GT_U:
        case PIR_OP_CMP_GE_S: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            bool is_s = mips64_cmp_use_signed(c, inst->op, inst->ty,
                                              &inst->operands[0], &inst->operands[1]);
            MVReg lhs = mat_norm_int(c, &inst->operands[0], inst->ty, is_s, loc);

            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = mips64_norm_imm64(pir_isel_eval_imm_u64(&inst->operands[1]), inst->ty, is_s);
                if ((inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) && imm == 0) {
                    emit(c, minst_make_2(inst->op == PIR_OP_CMP_EQ ? MI_RV32_SEQZ : MI_RV32_SNEZ, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs)));
                    return;
                }
                if (inst->op == PIR_OP_CMP_LT_S && fits_simm16(imm)) {
                    emit(c, minst_make_3(MI_RV32_SLTI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                    return;
                }
                if (inst->op == PIR_OP_CMP_GE_S && fits_simm16(imm)) {
                    MVReg t = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_SLTI, 8u, loc, mop_vreg_def(t), mop_vreg_use(lhs), mop_imm(imm)));
                    emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
                    return;
                }
                if (inst->op == PIR_OP_CMP_LT_U && imm >= 0 && imm <= 32767) {
                    emit(c, minst_make_3(MI_RV32_SLTIU, 8u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                    return;
                }
                if (inst->op == PIR_OP_CMP_GE_U && imm >= 0 && imm <= 32767) {
                    MVReg t = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_SLTIU, 8u, loc, mop_vreg_def(t), mop_vreg_use(lhs), mop_imm(imm)));
                    emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
                    return;
                }
            }

            MVReg rhs = mat_norm_int(c, &inst->operands[1], inst->ty, is_s, loc);

            if (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) {
                MVReg xr = new_gp(c);
                emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
                    mop_vreg_def(xr), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_2(inst->op == PIR_OP_CMP_EQ ? MI_RV32_SEQZ : MI_RV32_SNEZ, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(xr)));
            } else if (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LT_U) {
                emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            } else if (inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GT_U) {
                emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(rhs), mop_vreg_use(lhs)));
            } else if (inst->op == PIR_OP_CMP_LE_S || inst->op == PIR_OP_CMP_LE_U) {
                MVReg t = new_gp(c);
                emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
                    mop_vreg_def(t), mop_vreg_use(rhs), mop_vreg_use(lhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
            } else {
                MVReg t = new_gp(c);
                emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
                    mop_vreg_def(t), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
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
            uint8_t w = mips64_vreg_bytes(inst->ty);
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
            MVReg cond = mat_op(c, &inst->operands[0], loc);
            if (!mips64_is_bool_val(c, &inst->operands[0])) {
                cond = normalize_val_int(c, cond, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I8), false, loc);
            }
            MVReg tv = mat_op(c, &inst->operands[1], loc);
            MVReg fv = mat_op(c, &inst->operands[2], loc);
            bool is_fp = (mips64_rclass(inst->ty) == MREG_CLASS_FP);
            uint8_t w = mips64_vreg_bytes(inst->ty);
            emit(c, minst_make_4(is_fp ? MI_T2_FSELECT : MI_T2_SELECT, w, loc,
                mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv)));
            return;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg norm = mat_norm_int(c, &inst->operands[0], inst->operands[0].type, (inst->op == PIR_OP_SEXT), loc);
            emit_copy(c, dst, norm, 8u, loc);
            return;
        }

        case PIR_OP_TRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_I32) {
                MVReg s = normalize_val_int(c, src, &inst->operands[0], inst->ty, true, loc);
                emit_copy(c, dst, s, 8u, loc);
            } else {
                emit_copy(c, dst, src, 8u, loc);
            }
            return;
        }

        case PIR_OP_PTRTOINT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (inst->ty.kind == PIR_TYPE_SCALAR && inst->ty.u.scalar == PIR_SCALAR_I32) {
                src = normalize_val_int(c, src, &inst->operands[0], inst->ty, true, loc);
            }
            emit_copy(c, dst, src, 8u, loc);
            return;
        }

        case PIR_OP_INTTOPTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_norm_int(c, &inst->operands[0], inst->operands[0].type, false, loc);
            emit_copy(c, dst, src, 8u, loc);
            return;
        }

        case PIR_OP_ADDRSPACECAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, 8u, loc);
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
            PirType sty = inst->operands[0].type;
            uint8_t int_w = (sty.kind == PIR_TYPE_SCALAR && sty.u.scalar == PIR_SCALAR_I64) ? 8u : 4u;
            MVReg src = mat_norm_int(c, &inst->operands[0], sty, is_s, loc);
            MInst cv = minst_make(is_s ? MI_RV32_FCVT_F_W : MI_RV32_FCVT_F_WU, mips64_vreg_bytes(inst->ty), loc);
            cv.aux_width = int_w;
            cv.op_count = 2u; cv.ops[0] = mop_vreg_def(dst); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);
            return;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            mips64_emit_scalar_fptoi(c, (inst->op == PIR_OP_FPTOSI),
                                     inst->operands[0].type, inst->ty, inst->flags, src, dst, loc);
            return;
        }

        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MRegClass dc = mips64_rclass(inst->ty);
            uint8_t bw = mips64_mem_bytes(inst->ty);
            if (inst->operands[0].kind == PIR_OPER_IMM_INT && dc == MREG_CLASS_FP) {
                emit_imm_fp(c, dst, pir_isel_eval_imm_u64(&inst->operands[0]), bw, loc);
                return;
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MRegClass sc = c->mf->vregs.data[src].rclass;
            if (dc == sc) {
                emit_copy(c, dst, src, mips64_vreg_bytes(inst->ty), loc);
            } else if (dc == MREG_CLASS_FP && sc == MREG_CLASS_GP) {
                emit(c, minst_make_2(MI_RV32_FMV_W_X, bw, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            } else {
                emit(c, minst_make_2(MI_RV32_FMV_X_W, bw, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            }
            return;
        }

        case PIR_OP_ALLOCA_PTR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint32_t sid = c->alloca_slot[inst->results[0]];
            emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc, mop_vreg_def(dst), mop_slot(sid), mop_imm(0)));
            return;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg sz  = mat_op(c, &inst->operands[0], loc);
            uint32_t al = inst->align > 16u ? inst->align : 16u;

            MVReg sp_cur = new_gp(c), sp_sub = new_gp(c), sp_new = new_gp(c), mr = new_gp(c);
            MInst gsp = minst_make(MI_RV32_MOV_SP, 8u, loc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_vreg_def(sp_cur);
            emit(c, gsp);

            emit(c, minst_make_3(MI_RV32_SUB, 8u, loc,
                mop_vreg_def(sp_sub), mop_vreg_use(sp_cur), mop_vreg_use(sz)));

            emit_li(c, mr, -(int64_t)al, loc);
            emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
                mop_vreg_def(sp_new), mop_vreg_use(sp_sub), mop_vreg_use(mr)));

            MInst ssp = minst_make(MI_RV32_MOV_SP, 8u, loc);
            ssp.aux_id = 1u; ssp.op_count = 1u; ssp.ops[0] = mop_vreg_use(sp_new);
            emit(c, ssp);

            emit_copy(c, dst, sp_new, 8u, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MInst gsp = minst_make(MI_RV32_MOV_SP, 8u, loc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_vreg_def(dst);
            emit(c, gsp);
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MInst ssp = minst_make(MI_RV32_MOV_SP, 8u, loc);
            ssp.aux_id = 1u; ssp.op_count = 1u; ssp.ops[0] = mop_vreg_use(src);
            emit(c, ssp);
            return;
        }

        case PIR_OP_PTR_ADD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)pir_isel_eval_imm_u64(&inst->operands[1]);
                if (inst->operands[0].kind == PIR_OPER_VAL && c->alloca_slot &&
                    c->alloca_slot[inst->operands[0].u.val] != UINT32_MAX) {
                    emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc,
                        mop_vreg_def(dst), mop_slot(c->alloca_slot[inst->operands[0].u.val]), mop_imm(imm)));
                    return;
                }
                MVReg base = mat_op(c, &inst->operands[0], loc);
                if (fits_simm16(imm)) {
                    emit(c, minst_make_3(MI_RV32_ADDI, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_imm(imm)));
                    return;
                }
            }
            MVReg base = mat_op(c, &inst->operands[0], loc);
            MVReg off = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(MI_RV32_ADD, 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off)));
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                c->mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                uint8_t mb = pir_isel_vec_arr_mem_bytes(arr);
                if (mb == 8u && inst->align > 0u && inst->align < 8u) {
                    MVReg ptr = mat_op(c, &inst->operands[0], loc);
                    uint32_t sl = get_vec_xfer_slot(c);
                    MVReg saddr = new_gp(c);
                    emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc, mop_vreg_def(saddr), mop_slot(sl), mop_imm(0)));
                    emit_copy_bytes_mem(c, saddr, 0u, ptr, 0u, 8u, loc);
                    MInst ld = minst_make_3(MI_VEC_LD, 8u, loc, mop_vreg_def(dst), mop_vreg_use(saddr), mop_imm(0));
                    ld.arr = arr;
                    emit(c, ld);
                    return;
                }
                uint32_t slot = UINT32_MAX;
                MVReg base = MVREG_NONE;
                int64_t off = 0;
                mips64_resolve_addr(c, &inst->operands[0], &slot, &base, &off, loc);
                if (slot != UINT32_MAX) {
                    MVReg saddr = new_gp(c);
                    emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc, mop_vreg_def(saddr), mop_slot(slot), mop_imm(off)));
                    MInst ld = minst_make_3(MI_VEC_LD, mb, loc, mop_vreg_def(dst), mop_vreg_use(saddr), mop_imm(0));
                    ld.arr = arr;
                    emit(c, ld);
                } else {
                    MInst ld = minst_make_3(MI_VEC_LD, mb, loc, mop_vreg_def(dst), mop_vreg_use(base), mop_imm(off));
                    ld.arr = arr;
                    emit(c, ld);
                }
                return;
            }
            uint8_t w = mips64_mem_bytes(inst->ty);
            bool is_fp = (mips64_rclass(inst->ty) == MREG_CLASS_FP);
            uint32_t iid = (uint32_t)(inst - c->fn->insts.data);
            bool load_sgn = (!is_fp && c->ia.load_signed_ext && iid < c->ia.ni &&
                             c->ia.load_signed_ext[iid] != 0u);
            if (inst->align > 0u && inst->align < w && w > 1u) {
                MVReg ptr = mat_op(c, &inst->operands[0], loc);
                uint32_t sl = get_xfer_slot(c);
                MVReg saddr = new_gp(c);
                emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc, mop_vreg_def(saddr), mop_slot(sl), mop_imm(0)));
                emit_copy_bytes_mem(c, saddr, 0u, ptr, 0u, w, loc);
                MInst ld = minst_make_3(is_fp ? MI_RV32_FLD : MI_RV32_LD, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(saddr), mop_imm(0));
                ld.is_signed = load_sgn;
                emit(c, ld);
                return;
            }
            emit_mips64_aligned_load(c, dst, &inst->operands[0], w, is_fp, load_sgn, loc);
            return;
        }

        case PIR_OP_STORE: {
            if (inst->ty.kind == PIR_TYPE_VECTOR) {
                c->mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                uint8_t mb = pir_isel_vec_arr_mem_bytes(arr);
                MVReg val = mat_op(c, &inst->operands[0], loc);
                if (mb == 8u && inst->align > 0u && inst->align < 8u) {
                    MVReg ptr = mat_op(c, &inst->operands[1], loc);
                    uint32_t sl = get_vec_xfer_slot(c);
                    MVReg saddr = new_gp(c);
                    emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc, mop_vreg_def(saddr), mop_slot(sl), mop_imm(0)));
                    MInst st = minst_make_3(MI_VEC_ST, 8u, loc, mop_vreg_use(val), mop_vreg_use(saddr), mop_imm(0));
                    st.arr = arr;
                    emit(c, st);
                    emit_copy_bytes_mem(c, ptr, 0u, saddr, 0u, 8u, loc);
                    return;
                }
                uint32_t slot = UINT32_MAX;
                MVReg base = MVREG_NONE;
                int64_t off = 0;
                mips64_resolve_addr(c, &inst->operands[1], &slot, &base, &off, loc);
                if (slot != UINT32_MAX) {
                    MVReg saddr = new_gp(c);
                    emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc, mop_vreg_def(saddr), mop_slot(slot), mop_imm(off)));
                    MInst st = minst_make_3(MI_VEC_ST, mb, loc, mop_vreg_use(val), mop_vreg_use(saddr), mop_imm(0));
                    st.arr = arr;
                    emit(c, st);
                } else {
                    MInst st = minst_make_3(MI_VEC_ST, mb, loc, mop_vreg_use(val), mop_vreg_use(base), mop_imm(off));
                    st.arr = arr;
                    emit(c, st);
                }
                return;
            }
            uint8_t w = mips64_mem_bytes(inst->ty);
            bool is_fp = (mips64_rclass(inst->ty) == MREG_CLASS_FP);
            if (inst->align > 0u && inst->align < w && w > 1u) {
                MVReg val = mat_op(c, &inst->operands[0], loc);
                MVReg ptr = mat_op(c, &inst->operands[1], loc);
                uint32_t sl = get_xfer_slot(c);
                MVReg saddr = new_gp(c);
                emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc, mop_vreg_def(saddr), mop_slot(sl), mop_imm(0)));
                MInst st = minst_make_3(is_fp ? MI_RV32_FST : MI_RV32_ST, w, loc,
                    mop_vreg_use(val), mop_vreg_use(saddr), mop_imm(0));
                emit(c, st);
                emit_copy_bytes_mem(c, ptr, 0u, saddr, 0u, w, loc);
                return;
            }
            bool zero_store = (!is_fp && inst->operands[0].kind == PIR_OPER_IMM_INT &&
                               pir_isel_eval_imm_u64(&inst->operands[0]) == 0u);
            MOperand vop = zero_store ? mop_preg_use(MIPS_ZERO) : mop_vreg_use(mat_op(c, &inst->operands[0], loc));
            uint32_t slot = UINT32_MAX;
            MVReg base = MVREG_NONE;
            int64_t off = 0;
            mips64_resolve_addr(c, &inst->operands[1], &slot, &base, &off, loc);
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
            MInst f = minst_make(MI_RV32_FENCE, 8u, loc);
            f.aux_id = (uint32_t)inst->order;
            emit(c, f);
            return;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = mips64_mem_bytes(inst->ty);
            if (inst->order == PIR_ORDER_SEQ_CST) {
                MInst f0 = minst_make(MI_RV32_FENCE, 8u, loc);
                f0.aux_id = (uint32_t)PIR_ORDER_SEQ_CST;
                emit(c, f0);
            }
            MInst ld = minst_make_3(MI_RV32_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.is_signed = (w == 4u);
            emit(c, ld);
            if (inst->order == PIR_ORDER_ACQUIRE || inst->order == PIR_ORDER_SEQ_CST) {
                MInst f1 = minst_make(MI_RV32_FENCE, 8u, loc);
                f1.aux_id = (uint32_t)PIR_ORDER_ACQUIRE;
                emit(c, f1);
            }
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t w = mips64_mem_bytes(inst->ty);
            if (inst->order == PIR_ORDER_RELEASE || inst->order == PIR_ORDER_SEQ_CST) {
                MInst f0 = minst_make(MI_RV32_FENCE, 8u, loc);
                f0.aux_id = (uint32_t)PIR_ORDER_RELEASE;
                emit(c, f0);
            }
            emit(c, minst_make_3(MI_RV32_ST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
            if (inst->order == PIR_ORDER_SEQ_CST) {
                MInst f1 = minst_make(MI_RV32_FENCE, 8u, loc);
                f1.aux_id = (uint32_t)PIR_ORDER_SEQ_CST;
                emit(c, f1);
            }
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            uint8_t w = mips64_mem_bytes(inst->ty);
            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = MIPS_T0;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = MIPS_T1;
            MVReg p_val = new_gp(c); c->mf->vregs.data[p_val].fixed_preg = MIPS_T2;

            emit_copy(c, p_ptr, ptr, 8u, loc);
            emit_copy(c, p_val, val, 8u, loc);

            MInst rmw = minst_make_3(MI_RV32_ATOMIC_RMW, w, loc,
                mop_vreg_def_ec(p_old), mop_vreg_use(p_ptr), mop_vreg_use(p_val));
            rmw.aux_id   = (uint32_t)inst->rmw_op;
            rmw.aux_id2  = (uint32_t)inst->order;
            emit(c, rmw);

            emit_copy(c, dst, p_old, 8u, loc);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg old_v = c->val_vreg[inst->results[0]];
            MVReg ok_v  = c->val_vreg[inst->results[1]];
            MVReg ptr   = mat_op(c, &inst->operands[0], loc);
            MVReg exp_v = mat_op(c, &inst->operands[1], loc);
            MVReg des_v = mat_op(c, &inst->operands[2], loc);
            uint8_t w   = mips64_mem_bytes(inst->ty);
            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = MIPS_T0;
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = MIPS_T1;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = MIPS_T2;
            MVReg p_exp = new_gp(c); c->mf->vregs.data[p_exp].fixed_preg = MIPS_T3;
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = MIPS_T4;

            emit_copy(c, p_ptr, ptr, 8u, loc);
            emit_copy(c, p_exp, exp_v, 8u, loc);
            emit_copy(c, p_des, des_v, 8u, loc);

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

            emit_copy(c, old_v, p_old, 8u, loc);
            emit_copy(c, ok_v, p_ok, 8u, loc);
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 8u, loc, mop_vreg_use(ap)));
            return;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            isel_call(c, inst, loc);
            return;

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_b = c->pir_to_mblk[inst->targets[0].target];
            emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(dst_b)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_b);
            return;
        }

        case PIR_OP_BR: {
            uint32_t t_blk = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_blk = resolve_edge_target(c, &inst->targets[1], loc);
            if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def && c->skip_inst) {
                PirValueId cv = mips64_canon_val(c, inst->operands[0].u.val);
                const PirInst *cdef = (cv < c->fn->values.len) ? c->val_def[cv] : NULL;
                if (cdef && c->skip_inst[(uint32_t)(cdef - c->fn->insts.data)]) {
                    if (mips64_is_icmp(cdef->op)) {
                        bool is_s = mips64_cmp_use_signed(c, cdef->op, cdef->ty,
                                                          &cdef->operands[0], &cdef->operands[1]);
                        MCond mc = pir_isel_icmp_to_mcond(cdef->op);
                        MVReg lhs = mat_norm_int(c, &cdef->operands[0], cdef->ty, is_s, loc);
                        if (cdef->operands[1].kind == PIR_OPER_IMM_INT) {
                            int64_t imm = mips64_norm_imm64(pir_isel_eval_imm_u64(&cdef->operands[1]), cdef->ty, is_s);
                            if (imm == 0) {
                                emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
                                    mop_cond(mc), mop_vreg_use(lhs), mop_preg_use(MIPS_ZERO), mop_block(t_blk)));
                                emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_blk)));
                                mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
                                mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
                                return;
                            }
                            if ((mc == MCOND_LT || mc == MCOND_GE) && fits_simm16(imm)) {
                                emit(c, minst_make_4(MI_T2_BCI, 8u, loc,
                                    mop_vreg_use(lhs), mop_imm(imm), mop_cond(mc), mop_block(t_blk)));
                                emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_blk)));
                                mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
                                mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
                                return;
                            }
                            if ((mc == MCOND_CC || mc == MCOND_CS) && imm >= 0 && imm <= 32767) {
                                emit(c, minst_make_4(MI_T2_BCI, 8u, loc,
                                    mop_vreg_use(lhs), mop_imm(imm), mop_cond(mc), mop_block(t_blk)));
                                emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_blk)));
                                mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
                                mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
                                return;
                            }
                        }
                        MVReg rhs = mat_norm_int(c, &cdef->operands[1], cdef->ty, is_s, loc);
                        emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
                            mop_cond(mc), mop_vreg_use(lhs), mop_vreg_use(rhs), mop_block(t_blk)));
                        emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_blk)));
                        mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
                        mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
                        return;
                    }
                    if (mips64_is_fcmp(cdef->op)) {
                        MVReg fa = mat_op(c, &cdef->operands[0], loc);
                        MVReg fb = mat_op(c, &cdef->operands[1], loc);
                        uint32_t unord = 0u;
                        MCond mc = pir_isel_fcmp_to_mcond(cdef->op, &unord);
                        MInst fbc = minst_make_4(MI_T2_FBC, mips64_vreg_bytes(cdef->ty), loc,
                            mop_vreg_use(fa), mop_vreg_use(fb), mop_cond(mc), mop_block(t_blk));
                        fbc.aux_id = unord;
                        emit(c, fbc);
                        emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_blk)));
                        mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
                        mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
                        return;
                    }
                }
            }
            MVReg cond = mat_op(c, &inst->operands[0], loc);
            if (!mips64_is_bool_val(c, &inst->operands[0])) {
                cond = normalize_val_int(c, cond, &inst->operands[0], pir_type_scalar(PIR_SCALAR_I8), false, loc);
            }
            emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
                mop_cond(MCOND_NE), mop_vreg_use(cond), mop_preg_use(MIPS_ZERO), mop_block(t_blk)));
            emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_blk)));
            mfunc_add_edge(c->mf, c->cur_mblk, t_blk);
            mfunc_add_edge(c->mf, c->cur_mblk, f_blk);
            return;
        }

        case PIR_OP_SWITCH: {
            MVReg val = mat_norm_int(c, &inst->operands[0], inst->ty, true, loc);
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
                emit_copy(c, p_val, val, 8u, loc);
                emit(c, minst_make_3(MI_RV32_SWITCH_TBL, 8u, loc,
                    mop_vreg_use(p_val), mop_jtable(jt_id), mop_block(def_b)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_b);
                const MJTable *jt = &c->mf->jtables.data[jt_id];
                for (uint32_t i = 0u; i < jt->num_entries; ++i) {
                    mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[i]);
                }
                return;
            }

            for (uint32_t k = 0u; k < nc; ++k) {
                int64_t sv = pir_isel_switch_case_s64(&inst->switch_cases[k], inst->ty);
                MVReg kv = new_gp(c);
                emit_li(c, kv, sv, loc);
                uint32_t tb = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
                    mop_cond(MCOND_EQ), mop_vreg_use(val), mop_vreg_use(kv), mop_block(tb)));
                mfunc_add_edge(c->mf, c->cur_mblk, tb);
            }
            emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(def_b)));
            mfunc_add_edge(c->mf, c->cur_mblk, def_b);
            return;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_slot != UINT32_MAX) {
                MVReg base = new_gp(c);
                emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc,
                    mop_vreg_def(base), mop_slot(c->multi_ret_slot), mop_imm(0)));

                uint32_t rg = 0u, rf = 0u;
                uint64_t offs[8];
                pir_isel_compute_multi_ret_offsets(&c->fn->cabi_ret, 8u, offs);
                uint32_t agg_al = c->fn->cabi_ret.agg_align > 0u ? c->fn->cabi_ret.agg_align : 1u;
                MVReg loaded[4];
                MPReg dst_pr[4];
                uint8_t lw[4];
                for (uint32_t k = 0u; k < c->fn->cabi_ret.reg_count; ++k) {
                    PirType rt = c->fn->cabi_ret.regs[k];
                    bool is_fp = (mips64_rclass(rt) == MREG_CLASS_FP);
                    uint8_t mw = mips64_mem_bytes(rt);
                    lw[k] = mips64_vreg_bytes(rt);
                    loaded[k] = new_vreg_for_type(c, rt);
                    dst_pr[k] = is_fp ? MIPS_FP(rf++ * 2u) : MIPS_GP(2u + rg++);
                    bool unaligned = (mw > 1u) && ((offs[k] % mw) != 0u || agg_al < mw);
                    if (unaligned) {
                        uint32_t sl = get_xfer_slot(c);
                        MVReg saddr = new_gp(c);
                        emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc,
                            mop_vreg_def(saddr), mop_slot(sl), mop_imm(0)));
                        emit_copy_bytes_mem(c, saddr, 0u, base, offs[k], mw, loc);
                        emit(c, minst_make_2(MI_LOAD_SLOT, mw, loc, mop_vreg_def(loaded[k]), mop_slot(sl)));
                    } else {
                        MInst ld = minst_make_3(is_fp ? MI_RV32_FLD : MI_RV32_LD, mw, loc,
                            mop_vreg_def(loaded[k]), mop_vreg_use(base), mop_imm((int64_t)offs[k]));
                        ld.is_signed = (mw == 4u);
                        emit(c, ld);
                    }
                }
                for (uint32_t k = 0u; k < c->fn->cabi_ret.reg_count; ++k) {
                    emit(c, minst_make_2(MI_COPY, lw[k], loc,
                        mop_preg_def(dst_pr[k]), mop_vreg_use(loaded[k])));
                }
            } else if (c->fn->cabi_ret.kind == PIR_CABI_RET_SRET_RAX && c->sret_vreg != MVREG_NONE) {
                emit(c, minst_make_2(MI_COPY, 8u, loc, mop_preg_def(MIPS_V0), mop_vreg_use(c->sret_vreg)));
            } else if (inst->operand_count == 1u) {
                if (inst->ty.kind == PIR_TYPE_VECTOR) {
                    c->mf->has_vec = true;
                    MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                    uint8_t mb = pir_isel_vec_arr_mem_bytes(arr);
                    MVReg rv = mat_op(c, &inst->operands[0], loc);
                    MVReg lo = new_gp(c);
                    MInst tg0 = minst_make_3(MI_VEC_TO_GP, mb, loc,
                        mop_vreg_def(lo), mop_vreg_use(rv), mop_imm(0));
                    tg0.arr = arr;
                    emit(c, tg0);
                    if (mb == 16u) {
                        MVReg hi = new_gp(c);
                        MInst tg1 = minst_make_3(MI_VEC_TO_GP, 16u, loc,
                            mop_vreg_def(hi), mop_vreg_use(rv), mop_imm(1));
                        tg1.arr = arr;
                        emit(c, tg1);
                        emit(c, minst_make_2(MI_COPY, 8u, loc, mop_preg_def(MIPS_V0), mop_vreg_use(lo)));
                        emit(c, minst_make_2(MI_COPY, 8u, loc, mop_preg_def(MIPS_V1), mop_vreg_use(hi)));
                    } else {
                        emit(c, minst_make_2(MI_COPY, 8u, loc, mop_preg_def(MIPS_V0), mop_vreg_use(lo)));
                    }
                } else {
                    MVReg rv = MVREG_NONE;
                    if (inst->ty.kind == PIR_TYPE_SCALAR &&
                        (inst->ty.u.scalar == PIR_SCALAR_I8 || inst->ty.u.scalar == PIR_SCALAR_I16 ||
                         inst->ty.u.scalar == PIR_SCALAR_I32)) {
                        if ((c->fn->attrs & PIR_FATTR_RET_ZEROEXT) != 0u) {
                            rv = mat_norm_int(c, &inst->operands[0], inst->ty, false, loc);
                        } else if ((c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u || inst->ty.u.scalar == PIR_SCALAR_I32) {
                            rv = mat_norm_int(c, &inst->operands[0], inst->ty, true, loc);
                        } else {
                            rv = mat_op(c, &inst->operands[0], loc);
                        }
                    } else {
                        rv = mat_op(c, &inst->operands[0], loc);
                    }
                    MPReg rpreg = (mips64_rclass(inst->ty) == MREG_CLASS_FP) ? MIPS_FP(0u) : MIPS_V0;
                    emit(c, minst_make_2(MI_COPY, mips64_vreg_bytes(inst->ty), loc,
                        mop_preg_def(rpreg), mop_vreg_use(rv)));
                }
            }
            MInst ret = minst_make(MI_RV32_RET, 8u, loc);
            emit(c, ret);
            return;
        }

        case PIR_OP_TRAP: {
            MInst tr = minst_make(MI_RV32_UNIMP, 8u, loc);
            emit(c, tr);
            return;
        }

        case PIR_OP_ASSUME:
        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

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
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "MIPS64 ISel: unexpected unlegalized opcode %d", (int)inst->op);
            return;
    }
}

static bool mips64_is_aligned_mem(const PirInst *ins) {
    uint8_t w = mips64_mem_bytes(ins->ty);
    if (ins->ty.kind == PIR_TYPE_VECTOR && w == 16u) return true;
    return !(ins->align > 0u && ins->align < w && w > 1u);
}

static void mips64_prescan_fusion(Mips64ISelCtx *c) {
    const PirFunction *fn = c->fn;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    if (nv == 0u || ni == 0u) return;

    c->val_def     = (const PirInst **)calloc(nv, sizeof(const PirInst *));
    c->val_def_blk = (uint32_t *)calloc(nv, sizeof(uint32_t));
    c->use_count   = (uint32_t *)calloc(nv, sizeof(uint32_t));
    c->skip_inst   = (bool *)calloc(ni, sizeof(bool));
    bool *addr_taken = (bool *)calloc(nv, sizeof(bool));
    bool *used_by_ptradd = (bool *)calloc(nv, sizeof(bool));
    if (!c->val_def || !c->val_def_blk || !c->use_count || !c->skip_inst ||
        !addr_taken || !used_by_ptradd) abort();

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            uint32_t iid = blk->insts.data[j];
            if (c->ia.inst_fused && iid < c->ia.ni && c->ia.inst_fused[iid]) continue;
            const PirInst *ins = &fn->insts.data[iid];
            for (uint32_t r = 0u; r < 2u; ++r) {
                if (ins->results[r] != PIR_INVALID_ID && ins->results[r] < nv) {
                    c->val_def[ins->results[r]]     = ins;
                    c->val_def_blk[ins->results[r]] = b;
                }
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nv) {
                    PirValueId v = mips64_canon_val(c, ins->operands[k].u.val);
                    c->use_count[v]++;
                    if (ins->op == PIR_OP_PTR_ADD && k == 0u) used_by_ptradd[v] = true;
                    bool direct_mem = ((ins->op == PIR_OP_LOAD && k == 0u && mips64_is_aligned_mem(ins)) ||
                                       (ins->op == PIR_OP_STORE && k == 1u && mips64_is_aligned_mem(ins)) ||
                                       (ins->op == PIR_OP_PTR_ADD && k == 0u &&
                                        ins->operands[1].kind == PIR_OPER_IMM_INT &&
                                        fits_simm16((int64_t)pir_isel_eval_imm_u64(&ins->operands[1]))));
                    if (!direct_mem) addr_taken[v] = true;
                }
            }
            uint32_t nt = (ins->op == PIR_OP_BR) ? 2u
                        : (ins->op == PIR_OP_JMP || ins->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                for (uint32_t a = 0u; a < ins->targets[t].arg_count; ++a) {
                    if (ins->targets[t].args[a].kind == PIR_OPER_VAL && ins->targets[t].args[a].u.val < nv) {
                        PirValueId av = mips64_canon_val(c, ins->targets[t].args[a].u.val);
                        c->use_count[av]++;
                        addr_taken[av] = true;
                    }
                }
            }
            for (uint32_t s = 0u; s < ins->switch_case_count; ++s) {
                for (uint32_t a = 0u; a < ins->switch_cases[s].target.arg_count; ++a) {
                    if (ins->switch_cases[s].target.args[a].kind == PIR_OPER_VAL &&
                        ins->switch_cases[s].target.args[a].u.val < nv) {
                        PirValueId av = mips64_canon_val(c, ins->switch_cases[s].target.args[a].u.val);
                        c->use_count[av]++;
                        addr_taken[av] = true;
                    }
                }
            }
        }
    }

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            uint32_t idx = blk->insts.data[j];
            if (c->ia.inst_fused && idx < c->ia.ni && c->ia.inst_fused[idx]) continue;
            const PirInst *ins = &fn->insts.data[idx];

            if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] < nv && !addr_taken[ins->results[0]]) {
                c->skip_inst[idx] = true;
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operands[1].kind == PIR_OPER_IMM_INT &&
                ins->results[0] < nv && !addr_taken[ins->results[0]] && !used_by_ptradd[ins->results[0]]) {
                int64_t off = (int64_t)pir_isel_eval_imm_u64(&ins->operands[1]);
                if (fits_simm16(off) && ins->operands[0].kind == PIR_OPER_VAL && c->alloca_slot &&
                    c->alloca_slot[ins->operands[0].u.val] != UINT32_MAX) {
                    c->skip_inst[idx] = true;
                }
            }
            if ((ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE) && mips64_is_aligned_mem(ins)) {
                const PirOperand *pop = (ins->op == PIR_OP_LOAD) ? &ins->operands[0] : &ins->operands[1];
                if (pop->kind == PIR_OPER_VAL && pop->u.val < nv) {
                    PirValueId pv = mips64_canon_val(c, pop->u.val);
                    const PirInst *pdef = c->val_def[pv];
                    if (pdef && pdef->op == PIR_OP_PTR_ADD && pdef->operands[1].kind == PIR_OPER_IMM_INT &&
                        c->val_def_blk[pv] == b && c->use_count[pv] == 1u &&
                        fits_simm16((int64_t)pir_isel_eval_imm_u64(&pdef->operands[1]))) {
                        c->skip_inst[(uint32_t)(pdef - fn->insts.data)] = true;
                    }
                }
            }
            if (ins->op == PIR_OP_OR) {
                PirValueId rx = PIR_INVALID_ID;
                uint32_t rsh = 0u, i0 = 0u, i1 = 0u;
                if (mips64_match_rotr(c, ins, &rx, &rsh, &i0, &i1)) {
                    PirValueId v0 = mips64_canon_val(c, ins->operands[0].u.val);
                    PirValueId v1 = mips64_canon_val(c, ins->operands[1].u.val);
                    if (c->val_def_blk[v0] == b && c->use_count[v0] == 1u) c->skip_inst[i0] = true;
                    if (c->val_def_blk[v1] == b && c->use_count[v1] == 1u) c->skip_inst[i1] = true;
                }
            }
            if (ins->op == PIR_OP_BR && ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv) {
                PirValueId cv = mips64_canon_val(c, ins->operands[0].u.val);
                const PirInst *cdef = c->val_def[cv];
                if (cdef && c->val_def_blk[cv] == b && c->use_count[cv] == 1u &&
                    (mips64_is_icmp(cdef->op) || mips64_is_fcmp(cdef->op))) {
                    c->skip_inst[(uint32_t)(cdef - fn->insts.data)] = true;
                }
            }
        }
    }

    free(addr_taken);
    free(used_by_ptradd);
}

static const PirMirLsr32Ops MIPS64_LSR_OPS = {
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
    .ptr_width     = 8u,
    .op_cmp        = MI_NOP,
    .op_cmpi       = MI_NOP
};

bool pir_mips64_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                          const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);

    Mips64ISelCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod            = mod;
    ctx.fn             = fn;
    ctx.target         = target;
    ctx.mf             = out_mf;
    ctx.diag           = diag;
    ctx.multi_ret_slot = UINT32_MAX;
    ctx.xfer_slot      = UINT32_MAX;
    ctx.vec_xfer_slot  = UINT32_MAX;
    ctx.sret_vreg      = MVREG_NONE;

    pir_isel_int_analysis_run(fn, true, &ctx.ia);
    /* Integer extension/truncation analysis is scalar-only; never alias or fuse vector ops. */
    if (ctx.ia.val_alias) {
        for (uint32_t v = 0u; v < fn->values.len && v < ctx.ia.nv; ++v) {
            if (fn->values.data[v].type.kind == PIR_TYPE_VECTOR) {
                ctx.ia.val_alias[v] = v;
            }
        }
    }
    if (ctx.ia.inst_fused) {
        for (uint32_t i = 0u; i < fn->insts.len && i < ctx.ia.ni; ++i) {
            const PirInst *ins = &fn->insts.data[i];
            if (ins->ty.kind == PIR_TYPE_VECTOR ||
                (ins->operand_count >= 1u && ins->operands[0].type.kind == PIR_TYPE_VECTOR)) {
                ctx.ia.inst_fused[i] = 0u;
            }
        }
    }

    uint32_t nb = fn->blocks.len;
    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, mips64_vreg_spec, true, PIR_ISEL_ALLOCA_BY_VAL, 8u, &maps);
    ctx.val_vreg    = maps.val_vreg;
    ctx.alloca_slot = maps.alloca_slot;
    ctx.pir_to_mblk = maps.blk_map;
    for (uint32_t v = 0u; v < fn->values.len; ++v) {
        if (ctx.ia.val_alias && ctx.ia.val_alias[v] != v) {
            ctx.val_vreg[v] = ctx.val_vreg[ctx.ia.val_alias[v]];
        }
    }
    mips64_prescan_fusion(&ctx);

    if (nb > 0u) {
        ctx.cur_mblk = ctx.pir_to_mblk[0];
        bool has_multi_out = (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
        uint32_t p_start = 0u;
        if (has_multi_out && fn->param_count > 0u) {
            uint64_t rsz = fn->cabi_ret.agg_size > 0u ? fn->cabi_ret.agg_size : 16u;
            if (rsz < 16u) rsz = 16u;
            uint32_t ral = fn->cabi_ret.agg_align > 0u ? fn->cabi_ret.agg_align : 8u;
            if (ral < 8u) ral = 8u;
            ctx.multi_ret_slot = mfunc_add_slot(out_mf, rsz, ral, false);
            if (fn->params[0].val_id != PIR_INVALID_ID) {
                emit(&ctx, minst_make_3(MI_FRAME_ADDR, 8u, 0u,
                    mop_vreg_def(ctx.val_vreg[fn->params[0].val_id]), mop_slot(ctx.multi_ret_slot), mop_imm(0)));
            }
            p_start = 1u;
        }

        uint32_t slot = 0u;
        uint64_t in_stk_off = 0u;

        for (uint32_t i = p_start; i < fn->param_count; ++i) {
            const PirParamDecl *pd = &fn->params[i];
            PirType pt = pd->type;
            MVReg dst = (pd->val_id != PIR_INVALID_ID) ? ctx.val_vreg[pd->val_id] : MVREG_NONE;

            if (pd->abi_byval_size > 0u) {
                uint32_t al = (pd->abi_byval_align >= 16u) ? 16u : 8u;
                uint32_t nslots = (uint32_t)((pd->abi_byval_size + 7u) / 8u);
                int64_t addr_off = 0;
                uint32_t end_slot = 0u;
                if (slot < 8u) {
                    addr_off = -(int64_t)((8u - slot) * 8u);
                    end_slot = slot + nslots;
                } else {
                    in_stk_off = pir_frame_align_up_u64(in_stk_off, al);
                    addr_off = (int64_t)in_stk_off;
                    end_slot = 8u + (uint32_t)(in_stk_off / 8u) + nslots;
                }
                if (dst != MVREG_NONE || addr_off < 0) {
                    MVReg target_v = (dst != MVREG_NONE) ? dst : new_gp(&ctx);
                    emit(&ctx, minst_make_2(MI_INARG_ADDR, 8u, 0u, mop_vreg_def(target_v), mop_imm(addr_off)));
                }
                slot = (end_slot < 8u) ? end_slot : 8u;
                if (end_slot > 8u) {
                    uint64_t end_stk = (uint64_t)(end_slot - 8u) * 8u;
                    if (end_stk > in_stk_off) in_stk_off = end_stk;
                }
                continue;
            }

            if (pt.kind == PIR_TYPE_VECTOR) {
                out_mf->has_vec = true;
                MVecArr arr = pir_isel_vec_to_arr(pt.u.vec);
                uint8_t mb = pir_isel_vec_arr_mem_bytes(arr);
                uint32_t nwords = (mb == 16u) ? 2u : 1u;
                if (slot >= 8u || pd->abi_force_stack) {
                    uint64_t al = (mb == 16u) ? 16u
                                : ((pd->abi_stack_align > 8u) ? (uint64_t)pd->abi_stack_align : 8u);
                    in_stk_off = pir_frame_align_up_u64(in_stk_off, al);
                }
                MVReg words[2] = { MVREG_NONE, MVREG_NONE };
                for (uint32_t w = 0u; w < nwords; ++w) {
                    if (slot < 8u && !pd->abi_force_stack) {
                        MPReg src_p = MIPS_GP(4u + slot++);
                        if (dst != MVREG_NONE) {
                            words[w] = new_gp(&ctx);
                            emit(&ctx, minst_make_2(MI_COPY, 8u, 0u, mop_vreg_def(words[w]), mop_preg_use(src_p)));
                        }
                    } else {
                        if (dst != MVREG_NONE) {
                            words[w] = new_gp(&ctx);
                            emit(&ctx, minst_make_2(MI_LOAD_INARG, 8u, 0u,
                                mop_vreg_def(words[w]), mop_imm((int64_t)in_stk_off)));
                        }
                        in_stk_off += 8u;
                    }
                }
                if (dst != MVREG_NONE) {
                    MInst fg = (nwords == 2u)
                        ? minst_make_3(MI_VEC_FROM_GP, 16u, 0u,
                            mop_vreg_def(dst), mop_vreg_use(words[0]), mop_vreg_use(words[1]))
                        : minst_make_2(MI_VEC_FROM_GP, 8u, 0u,
                            mop_vreg_def(dst), mop_vreg_use(words[0]));
                    fg.arr = arr;
                    emit(&ctx, fg);
                }
                continue;
            }

            if (pt.kind == PIR_TYPE_SCALAR &&
                (pt.u.scalar == PIR_SCALAR_F32 || pt.u.scalar == PIR_SCALAR_F64)) {
                uint8_t fw = (pt.u.scalar == PIR_SCALAR_F32) ? 4u : 8u;
                if (slot < 8u) {
                    MPReg src_p = MIPS_FP(12u + slot++);
                    if (dst != MVREG_NONE) {
                        out_mf->vregs.data[dst].hint_preg = src_p;
                        emit(&ctx, minst_make_2(MI_COPY, fw, 0u, mop_vreg_def(dst), mop_preg_use(src_p)));
                    }
                } else {
                    if (dst != MVREG_NONE) {
                        emit(&ctx, minst_make_2(MI_LOAD_INARG, fw, 0u,
                            mop_vreg_def(dst), mop_imm((int64_t)in_stk_off)));
                    }
                    in_stk_off += 8u;
                }
            } else {
                if (slot < 8u && !pd->abi_force_stack) {
                    MPReg src_p = MIPS_GP(4u + slot++);
                    if (dst != MVREG_NONE) {
                        out_mf->vregs.data[dst].hint_preg = src_p;
                        emit(&ctx, minst_make_2(MI_COPY, 8u, 0u, mop_vreg_def(dst), mop_preg_use(src_p)));
                    } else if (i == 0u && fn->cabi_ret.kind == PIR_CABI_RET_SRET_RAX) {
                        dst = new_gp(&ctx);
                        emit(&ctx, minst_make_2(MI_COPY, 8u, 0u, mop_vreg_def(dst), mop_preg_use(src_p)));
                    }
                } else {
                    uint64_t al = (pd->abi_stack_align > 8u) ? (uint64_t)pd->abi_stack_align : 8u;
                    in_stk_off = pir_frame_align_up_u64(in_stk_off, al);
                    if (dst != MVREG_NONE) {
                        emit(&ctx, minst_make_2(MI_LOAD_INARG, 8u, 0u,
                            mop_vreg_def(dst), mop_imm((int64_t)in_stk_off)));
                    }
                    in_stk_off += 8u;
                }
                if (i == 0u && fn->cabi_ret.kind == PIR_CABI_RET_SRET_RAX) {
                    ctx.sret_vreg = dst;
                }
            }
        }

        out_mf->va_fixed_gp          = slot;
        out_mf->va_fixed_fp          = slot;
        out_mf->va_fixed_stack_bytes = in_stk_off;
    }

    for (uint32_t i = 0u; i < maps.blk_order_len; ++i) {
        uint32_t pb = maps.blk_order[i];
        const PirBlock *blk = &fn->blocks.data[pb];
        ctx.cur_pblk = pb;
        ctx.cur_mblk = ctx.pir_to_mblk[pb];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            uint32_t idx = blk->insts.data[j];
            if ((ctx.skip_inst && ctx.skip_inst[idx]) ||
                (ctx.ia.inst_fused && idx < ctx.ia.ni && ctx.ia.inst_fused[idx])) {
                continue;
            }
            isel_inst(&ctx, &fn->insts.data[idx]);
            if (diag->error_count > 0u) break;
        }
        if (diag->error_count > 0u) break;
    }

    if (diag->error_count == 0u && ctx.ia.props) {
        uint32_t init_vregs = out_mf->vregs.len;
        uint8_t *vreg_u16 = (uint8_t *)calloc((size_t)init_vregs + 1u, sizeof(uint8_t));
        if (!vreg_u16) abort();
        for (uint32_t v = 0u; v < fn->values.len; ++v) {
            if ((ctx.ia.props[mips64_canon_val(&ctx, v)] & PIR_VPROP_U16_BOUNDED) != 0u &&
                ctx.val_vreg[v] < init_vregs) {
                vreg_u16[ctx.val_vreg[v]] = 1u;
            }
        }
        pir_mir_opt_lsr32(out_mf, &MIPS64_LSR_OPS, vreg_u16, init_vregs);
        free(vreg_u16);
    }

    free((void *)ctx.val_def);
    free(ctx.val_def_blk);
    free(ctx.use_count);
    free(ctx.skip_inst);
    pir_isel_int_analysis_free(&ctx.ia);
    pir_isel_free_func_maps(&maps);
    return diag->error_count == 0u;
}
