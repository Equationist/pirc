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
    uint8_t   *load_signed_ext; /* i8/i16 load fused with sext -> lb/lh */
    uint8_t   *load_zext32;     /* i32 load fused with zext.i64 -> lwu */
} Rv64ISelCtx;

static uint8_t rv64_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_I32: case PIR_SCALAR_F32: return 4u;
            case PIR_SCALAR_I64: case PIR_SCALAR_F64: case PIR_SCALAR_PTR:
            case PIR_SCALAR_VOID: case PIR_SCALAR_I128: case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST:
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

static void emit_li(Rv64ISelCtx *c, MVReg dst, uint64_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_RV32_LI, 8u, loc, mop_vreg_def(dst), mop_imm((int64_t)val)));
}

static void emit_copy(Rv64ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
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
        emit(c, minst_make_3(MI_RV32_ANDI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(src), mop_imm(0xFF)));
        return;
    }
    uint32_t sh = 64u - (uint32_t)from_w * 8u;
    MVReg t = new_gp(c);
    emit(c, minst_make_3(MI_RV32_SLLI, 8u, loc, mop_vreg_def(t), mop_vreg_use(src), mop_imm((int64_t)sh)));
    emit(c, minst_make_3(is_signed ? MI_RV32_SRAI : MI_RV32_SRLI, 8u, loc,
        mop_vreg_def(dst), mop_vreg_use(t), mop_imm((int64_t)sh)));
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls) {
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_func = sm.is_func; *out_is_tls = sm.is_tls;
}

static void emit_sym_addr(Rv64ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    if (is_tls) {
        emit(c, minst_make_2(MI_RV32_TLS_ADDR, 8u, loc,
            mop_vreg_def(dst), mop_sym(name, 0, false, true, false)));
        if (offset != 0) {
            MVReg t = new_gp(c);
            emit_copy(c, t, dst, 8u, loc);
            if (offset >= -2048 && offset <= 2047) {
                MInst ad = minst_make_3(MI_RV32_ADDI, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(t), mop_imm(offset));
                emit(c, ad);
            } else {
                MVReg ov = new_gp(c); emit_li(c, ov, (uint64_t)offset, loc);
                emit(c, minst_make_3(MI_RV32_ADD, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(t), mop_vreg_use(ov)));
            }
        }
        return;
    }
    emit(c, minst_make_2(MI_RV32_SYM_ADDR, 8u, loc,
        mop_vreg_def(dst), mop_sym(name, is_func ? 0 : offset, is_func, false, false)));
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit_copy(c, t, dst, 8u, loc);
        MVReg ov = new_gp(c); emit_li(c, ov, (uint64_t)offset, loc);
        emit(c, minst_make_3(MI_RV32_ADD, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_vreg_use(ov)));
    }
}

static void emit_load_imm_fp(Rv64ISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    if ((w == 4u && (bits & 0xFFFFFFFFu) == 0u) || (w == 8u && bits == 0u)) {
        emit(c, minst_make_2(MI_RV32_FMV_W_X, w, loc, mop_vreg_def(dst), mop_preg_use(RV32_ZERO)));
        return;
    }
    MVReg g = new_gp(c);
    emit_li(c, g, (w == 4u) ? (uint64_t)(int64_t)(int32_t)(uint32_t)bits : bits, loc);
    emit(c, minst_make_2(MI_RV32_FMV_W_X, w, loc, mop_vreg_def(dst), mop_vreg_use(g)));
}

static MVReg mat_op(Rv64ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            uint64_t v = pir_isel_eval_imm_u64(op);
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

static bool rv64_op_is_zero_int(const PirOperand *op) {
    return op->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u64(op) == 0u;
}

static bool rv64_is_already_zext_subword(const Rv64ISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w != 1u && w != 2u) return false;
    uint64_t mask = (w == 1u) ? 0xFFu : 0xFFFFu;
    if (op->kind == PIR_OPER_IMM_INT) {
        return pir_isel_eval_imm_u64(op) <= mask;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    switch ((unsigned)d->op) {
        case PIR_OP_LOAD:
            return rv64_val_width(d->ty) <= w && !c->load_signed_ext[diid];
        case PIR_OP_ATOMIC_LOAD:
            return rv64_val_width(d->ty) <= w;
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            return true;
        case PIR_OP_ZEXT:
            return rv64_val_width(d->operands[0].type) <= w;
        case PIR_OP_AND:
            if (d->operands[1].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u64(&d->operands[1]) <= mask) {
                return true;
            }
            if (d->operands[0].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u64(&d->operands[0]) <= mask) {
                return true;
            }
            return false;
        case PIR_OP_CONST:
            return d->operands[0].kind == PIR_OPER_IMM_INT &&
                   pir_isel_eval_imm_u64(&d->operands[0]) <= mask;
        default:
            return false;
    }
}

static bool rv64_is_already_sext_i32(const Rv64ISelCtx *c, const PirOperand *op) {
    if (op->kind == PIR_OPER_IMM_INT) return true;
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    uint8_t dw = rv64_val_width(d->ty);
    switch ((unsigned)d->op) {
        case PIR_OP_LOAD:
            return (dw == 4u && !c->load_zext32[diid]) || dw < 4u;
        case PIR_OP_ATOMIC_LOAD:
            return dw <= 4u;
        case PIR_OP_ADD: case PIR_OP_SUB: case PIR_OP_MUL:
        case PIR_OP_DIV_S: case PIR_OP_DIV_U: case PIR_OP_REM_S: case PIR_OP_REM_U:
        case PIR_OP_SHL: case PIR_OP_SHR: case PIR_OP_SAR:
        case PIR_OP_AND: case PIR_OP_OR: case PIR_OP_XOR:
        case PIR_OP_TRUNC: case PIR_OP_PTRTOINT:
            return dw == 4u;
        case PIR_OP_ZEXT: case PIR_OP_SEXT:
            return dw == 4u && rv64_val_width(d->operands[0].type) < 4u;
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            return true;
        case PIR_OP_FPTOSI:
            return dw <= 4u;
        case PIR_OP_CONST:
            return dw == 4u && d->operands[0].kind == PIR_OPER_IMM_INT;
        default:
            return false;
    }
}

static MVReg mat_ext(Rv64ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (w < 8u && op->kind == PIR_OPER_IMM_INT) {
        uint64_t raw = pir_isel_eval_imm_u64(op);
        uint64_t v = (w == 1u) ? (is_signed ? (uint64_t)(int64_t)(int8_t)raw  : (raw & 0xFFu))
                   : (w == 2u) ? (is_signed ? (uint64_t)(int64_t)(int16_t)raw : (raw & 0xFFFFu))
                               : (is_signed ? (uint64_t)(int64_t)(int32_t)raw : (raw & 0xFFFFFFFFu));
        MVReg r = new_gp(c);
        emit_li(c, r, v, loc);
        return r;
    }
    if (w < 4u && !is_signed && rv64_is_already_zext_subword(c, op, w)) {
        return mat_op(c, op, loc);
    }
    if (w < 4u && is_signed && op->kind == PIR_OPER_VAL && c->val_def_inst) {
        PirInstId diid = c->val_def_inst[op->u.val];
        if (diid != PIR_INVALID_ID && c->fn->insts.data[diid].op == PIR_OP_LOAD &&
            c->load_signed_ext[diid] && rv64_val_width(c->fn->insts.data[diid].ty) == w) {
            return mat_op(c, op, loc);
        }
    }
    if (w == 4u && is_signed && rv64_is_already_sext_i32(c, op)) {
        return mat_op(c, op, loc);
    }
    if (w == 4u && !is_signed && op->kind == PIR_OPER_VAL && c->val_def_inst) {
        PirInstId diid = c->val_def_inst[op->u.val];
        if (diid != PIR_INVALID_ID && c->fn->insts.data[diid].op == PIR_OP_LOAD &&
            c->load_zext32[diid]) {
            return mat_op(c, op, loc);
        }
    }
    MVReg v = mat_op(c, op, loc);
    if (w >= 8u) return v;
    MVReg e = new_gp(c);
    emit_ext(c, e, v, w, is_signed, loc);
    return e;
}

static bool rv64_resolve_mem_addr(const Rv64ISelCtx *c, const PirOperand *ptr_op,
                                  uint32_t *out_slot, const PirOperand **out_base_op,
                                  int64_t *out_disp) {
    *out_slot    = UINT32_MAX;
    *out_base_op = ptr_op;
    *out_disp    = 0;
    if (ptr_op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[ptr_op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    if (d->op == PIR_OP_ALLOCA_PTR && c->alloca_slot && c->alloca_slot[diid] != UINT32_MAX) {
        *out_slot = c->alloca_slot[diid];
        *out_disp = 0;
        return true;
    }
    if (d->op == PIR_OP_PTR_ADD && d->operands[0].kind == PIR_OPER_VAL &&
        d->operands[1].kind == PIR_OPER_IMM_INT) {
        uint8_t idx_w = rv64_val_width(d->ty);
        uint64_t raw = pir_isel_eval_imm_u64(&d->operands[1]);
        int64_t imm = (idx_w == 4u) ? (int64_t)(int32_t)(uint32_t)raw : (int64_t)raw;
        if (imm >= -2048 && imm <= 2047) {
            PirInstId biid = c->val_def_inst[d->operands[0].u.val];
            if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                *out_slot = c->alloca_slot[biid];
                *out_disp = imm;
                return true;
            }
            *out_base_op = &d->operands[0];
            *out_disp    = imm;
            return true;
        }
    }
    return false;
}

static bool rv64_cmp_imm_fits(PirOpcode op, int64_t imm, uint8_t w) {
    if (op == PIR_OP_CMP_EQ || op == PIR_OP_CMP_NE) {
        /* Uses ADDI -imm (works on both RV64 and LoongArch64!). */
        return imm >= -2047 && imm <= 2048;
    }
    if (op == PIR_OP_CMP_LT_S || op == PIR_OP_CMP_GE_S) {
        return imm >= -2048 && imm <= 2047;
    }
    if (op == PIR_OP_CMP_LE_S || op == PIR_OP_CMP_GT_S) {
        if ((w == 4u && imm == INT32_MAX) || (w == 8u && imm == INT64_MAX)) return false;
        return imm >= -2048 && imm <= 2046;
    }
    if (op == PIR_OP_CMP_LT_U || op == PIR_OP_CMP_GE_U) {
        return (uint64_t)imm <= 2047u;
    }
    if (op == PIR_OP_CMP_LE_U || op == PIR_OP_CMP_GT_U) {
        return (uint64_t)imm <= 2046u;
    }
    return false;
}

static bool rv64_try_cmp_const(const Rv64ISelCtx *c, const PirOperand *op, uint8_t w,
                               bool is_s, int64_t *out_imm, PirInstId *out_ciid) {
    if (out_ciid) *out_ciid = PIR_INVALID_ID;
    uint64_t raw = 0u;
    if (op->kind == PIR_OPER_IMM_INT) {
        raw = pir_isel_eval_imm_u64(op);
    } else if (op->kind == PIR_OPER_VAL && c->val_def_inst) {
        PirInstId ciid = c->val_def_inst[op->u.val];
        if (ciid != PIR_INVALID_ID && c->fn->insts.data[ciid].op == PIR_OP_CONST &&
            c->fn->insts.data[ciid].operands[0].kind == PIR_OPER_IMM_INT &&
            c->val_uses[op->u.val] == 1u) {
            raw = pir_isel_eval_imm_u64(&c->fn->insts.data[ciid].operands[0]);
            if (out_ciid) *out_ciid = ciid;
        } else {
            return false;
        }
    } else {
        return false;
    }
    if (w == 1u)      *out_imm = is_s ? (int64_t)(int8_t)raw  : (int64_t)(uint8_t)raw;
    else if (w == 2u) *out_imm = is_s ? (int64_t)(int16_t)raw : (int64_t)(uint16_t)raw;
    else if (w == 4u) *out_imm = is_s ? (int64_t)(int32_t)raw : (int64_t)(uint32_t)raw;
    else              *out_imm = (int64_t)raw;
    return true;
}

static void rv64_analyze_fusion(Rv64ISelCtx *c) {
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
    c->load_zext32     = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    uint32_t *ptr_folded = (uint32_t *)calloc((size_t)ni + 1u, sizeof(uint32_t));
    if (!c->val_def_inst || !c->val_def_blk || !c->val_uses ||
        !c->inst_fused || !c->is_fusion_root || !c->load_signed_ext ||
        !c->load_zext32 || !ptr_folded) abort();

    for (uint32_t v = 0u; v <= nv; ++v) {
        c->val_def_inst[v] = PIR_INVALID_ID;
        c->val_def_blk[v]  = UINT32_MAX;
    }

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

    /* Pass 2a: sext/zext(load), ptr_add/alloca address folding, cmp/fcmp + br fusion. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];

            if (inst->op == PIR_OP_SEXT && inst->operand_count == 1u &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId lv = inst->operands[0].u.val;
                PirInstId liid = c->val_def_inst[lv];
                if (liid != PIR_INVALID_ID && c->val_uses[lv] == 1u && !c->is_fusion_root[liid]) {
                    const PirInst *ld = &fn->insts.data[liid];
                    if (ld->op == PIR_OP_LOAD && rv64_val_width(ld->ty) < 4u &&
                        !pir_isel_is_fp_type(ld->ty)) {
                        c->load_signed_ext[liid] = 1u;
                    }
                }
            } else if (inst->op == PIR_OP_ZEXT && inst->operand_count == 1u &&
                       inst->operands[0].kind == PIR_OPER_VAL &&
                       rv64_val_width(inst->operands[0].type) == 4u &&
                       rv64_val_width(inst->ty) == 8u) {
                PirValueId lv = inst->operands[0].u.val;
                PirInstId liid = c->val_def_inst[lv];
                if (liid != PIR_INVALID_ID && c->val_uses[lv] == 1u && !c->is_fusion_root[liid]) {
                    const PirInst *ld = &fn->insts.data[liid];
                    if (ld->op == PIR_OP_LOAD && rv64_val_width(ld->ty) == 4u &&
                        !pir_isel_is_fp_type(ld->ty)) {
                        c->load_zext32[liid] = 1u;
                    }
                }
            }

            if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                if (pop->kind == PIR_OPER_VAL) {
                    PirInstId piid = c->val_def_inst[pop->u.val];
                    if (piid != PIR_INVALID_ID) {
                        const PirInst *pi = &fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[piid] != UINT32_MAX) {
                            ptr_folded[piid]++;
                        } else if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                                   pi->operands[1].kind == PIR_OPER_IMM_INT) {
                            uint8_t idx_w = rv64_val_width(pi->ty);
                            uint64_t raw = pir_isel_eval_imm_u64(&pi->operands[1]);
                            int64_t imm = (idx_w == 4u) ? (int64_t)(int32_t)(uint32_t)raw : (int64_t)raw;
                            if (imm >= -2048 && imm <= 2047) {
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
                    if ((cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) ||
                        (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE &&
                         cmp->op != PIR_OP_FCMP_ONE && cmp->op != PIR_OP_FCMP_UEQ)) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }
        }
    }

    /* Pass 2b: suppress PTR_ADD whose every use folded into LOAD/STORE, then ALLOCA_PTR. */
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_PTR_ADD && inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
            if (inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId biid = c->val_def_inst[inst->operands[0].u.val];
                if (biid != PIR_INVALID_ID && fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR) {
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

    /* Pass 2c: fuse single-use same-block PIR_OP_CONST into standalone CMP_* when immediate fits. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (c->inst_fused[iid]) continue;
            if (inst->op >= PIR_OP_CMP_EQ && inst->op <= PIR_OP_CMP_GE_U) {
                uint8_t w = rv64_val_width(inst->ty);
                bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                             inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S ||
                             (w == 4u && (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE)));
                int64_t imm = 0;
                PirInstId ciid = PIR_INVALID_ID;
                if (rv64_try_cmp_const(c, &inst->operands[1], w, is_s, &imm, &ciid) &&
                    ciid != PIR_INVALID_ID && c->val_def_blk[inst->operands[1].u.val] == b &&
                    rv64_cmp_imm_fits(inst->op, imm, w)) {
                    c->inst_fused[ciid] = 1u;
                }
            }
        }
    }

    free(ptr_folded);
}

static void emit_trap_if_cmp_op(Rv64ISelCtx *c, MCond cc, MOperand lhs, MOperand rhs, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
        lhs, rhs, mop_cond(cc), mop_block(trap_mb)));

    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(cont_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_RV32_UNIMP, 8u, loc));

    c->cur_mblk = cont_mb;
}

static void emit_trap_if_cmp(Rv64ISelCtx *c, MCond cc, MVReg lhs, MVReg rhs, uint32_t loc) {
    emit_trap_if_cmp_op(c, cc, mop_vreg_use(lhs), mop_vreg_use(rhs), loc);
}

static void emit_trap_if_nz(Rv64ISelCtx *c, MVReg cond, uint32_t loc) {
    emit_trap_if_cmp_op(c, MCOND_NE, mop_vreg_use(cond), mop_preg_use(RV32_ZERO), loc);
}

static void emit_select(Rv64ISelCtx *c, MVReg dst, MVReg cond, MVReg tv, MVReg fv,
                        bool is_fp, uint8_t w, uint32_t loc) {
    uint32_t t_mb = mfunc_new_block(c->mf, NULL);
    uint32_t f_mb = mfunc_new_block(c->mf, NULL);
    uint32_t m_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
        mop_vreg_use(cond), mop_preg_use(RV32_ZERO), mop_cond(MCOND_NE), mop_block(t_mb)));

    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);

    uint8_t cw = is_fp ? w : 8u;
    c->cur_mblk = t_mb;
    emit_copy(c, dst, tv, cw, loc);
    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(m_mb)));
    mfunc_add_edge(c->mf, t_mb, m_mb);

    c->cur_mblk = f_mb;
    emit_copy(c, dst, fv, cw, loc);
    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(m_mb)));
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

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((Rv64ISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(Rv64ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

static uint32_t resolve_edge_target(Rv64ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                        c->val_vreg, bt, MI_RV32_J, loc, mat_op_cb, c);
}

static void emit_mem_at_off(Rv64ISelCtx *c, bool is_load, bool is_fp, uint8_t w, bool is_signed,
                            MVReg val, MVReg base, uint64_t off, uint32_t loc) {
    MVReg addr = base;
    int64_t imm = (int64_t)off;
    if (off > 2047u) {
        MVReg off_r = new_gp(c);
        emit_li(c, off_r, off, loc);
        addr = new_gp(c);
        emit(c, minst_make_3(MI_RV32_ADD, 8u, loc,
            mop_vreg_def(addr), mop_vreg_use(base), mop_vreg_use(off_r)));
        imm = 0;
    }
    MOpcode op = is_load ? (is_fp ? MI_RV32_FLD : MI_RV32_LD)
                         : (is_fp ? MI_RV32_FST : MI_RV32_ST);
    MInst m = minst_make_3(op, w, loc,
        is_load ? mop_vreg_def(val) : mop_vreg_use(val), mop_vreg_use(addr), mop_imm(imm));
    m.is_signed = is_signed;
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
            emit(c, minst_make_3(MI_RV32_SRLI, 8u, loc,
                mop_vreg_def(nxt), mop_vreg_use(cur_v), mop_imm((int64_t)(chunk * 8u))));
            cur_v = nxt;
        }
    }
}

static void rv64_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    if (pir_isel_is_fp_type(ty)) {
        *out_rc    = MREG_CLASS_FP;
        *out_bytes = rv64_val_width(ty);
    } else {
        *out_rc    = MREG_CLASS_GP;
        *out_bytes = 8u;
    }
}

/* =========================================================================
 * Calls (Direct, Indirect, LP64D Multi-Reg Returns, Variadic GP Promotion)
 * ========================================================================= */

static void isel_call(Rv64ISelCtx *c, const PirInst *inst, uint32_t loc) {
    c->mf->has_calls = true;
    bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);

    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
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
        arg_fp[i] = pir_isel_is_fp_type(aop->type);
        arg_w[i]  = rv64_val_width(aop->type);

        uint32_t pi = (first_arg - 1u) + i;
        uint32_t al = aop->call_stack_align;
        if (al == 0u && callee_params && pi < callee_param_count) al = callee_params[pi].abi_stack_align;
        arg_al[i] = al;

        arg_fs[i] = aop->call_force_stack ||
                    (callee_params && pi < callee_param_count && callee_params[pi].abi_force_stack);

        /* LP64D: i32 args default to sign-extension to 64 bits unless zeroext is explicitly set;
         * i8/i16 respect signext/zeroext. */
        if (!arg_fp[i] && arg_w[i] < 8u) {
            uint32_t pattr = (callee_params && pi < callee_param_count) ? callee_params[pi].attrs : 0u;
            bool sext = ((arg_w[i] == 4u) && ((pattr & PIR_PATTR_ZEROEXT) == 0u)) ||
                        ((pattr & PIR_PATTR_SIGNEXT) != 0u);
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
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 8u, loc, mop_imm((int64_t)out_bytes)));
    }

    for (uint32_t i = 0u; i < nargs; ++i) {
        if (locs[i].soff < 0) continue;
        emit(c, minst_make_2(MI_STORE_OUTARG, locs[i].byte_size, loc,
            mop_vreg_use(arg_v[i]), mop_imm(locs[i].soff)));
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
                emit(c, minst_make_2(MI_RV32_FMV_X_W, arg_w[i], loc,
                    mop_vreg_def(src_g), mop_vreg_use(arg_v[i])));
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
        uint64_t offs[8] = {0u};
        pir_isel_compute_multi_ret_offsets(&cabi_ret, 8u, offs);
        uint32_t g_idx = 0u, f_idx = 0u;
        MVReg rvs[4];
        bool  rfp[4];
        uint8_t rw[4];
        for (uint32_t k = 0u; k < cabi_ret.reg_count && k < 4u; ++k) {
            rfp[k] = pir_isel_is_fp_type(cabi_ret.regs[k]);
            rw[k]  = rv64_val_width(cabi_ret.regs[k]);
            if (rfp[k]) {
                rvs[k] = new_fp(c, rw[k]);
                MInst cp = minst_make_2(MI_COPY, rw[k], loc,
                    mop_vreg_def(rvs[k]), mop_preg_use(RV32_FP(10u + f_idx++)));
                emit(c, cp);
            } else {
                rvs[k] = new_gp(c);
                emit(c, minst_make_2(MI_COPY, 8u, loc,
                    mop_vreg_def(rvs[k]), mop_preg_use(RV32_GP(10u + g_idx++))));
            }
        }
        for (uint32_t k = 0u; k < cabi_ret.reg_count && k < 4u; ++k) {
            emit_multi_ret_store(c, rvs[k], rfp[k], rw[k], multi_ret_buf, offs[k], cabi_ret.agg_size, loc);
        }
    } else if (pir_inst_result_count(inst) > 0u) {
        uint32_t rc = pir_inst_result_count(inst);
        uint32_t g_idx = 0u, f_idx = 0u;
        for (uint32_t k = 0u; k < rc; ++k) {
            PirValueId rvid = pir_inst_result(inst, k);
            if (rvid == PIR_INVALID_ID) continue;
            PirType rt = c->fn->values.data[rvid].type;
            MVReg dst = c->val_vreg[rvid];
            if (pir_isel_is_fp_type(rt)) {
                MInst cp = minst_make_2(MI_COPY, rv64_val_width(rt), loc,
                    mop_vreg_def(dst), mop_preg_use(RV32_FP(10u + f_idx++)));
                emit(c, cp);
            } else {
                emit(c, minst_make_2(MI_COPY, 8u, loc,
                    mop_vreg_def(dst), mop_preg_use(RV32_GP(10u + g_idx++))));
            }
        }
    }

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 8u, loc, mop_imm((int64_t)out_bytes)));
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

    if (!(inst->flags & PIR_FLAG_UNSAFE)) {
        emit_trap_if_cmp_op(c, MCOND_EQ, mop_vreg_use(b), mop_preg_use(RV32_ZERO), loc);

        if (is_s && !(inst->flags & PIR_FLAG_WRAP)) {
            uint64_t min_v = (w == 1u) ? UINT64_C(0xFFFFFFFFFFFFFF80)
                           : (w == 2u) ? UINT64_C(0xFFFFFFFFFFFF8000)
                           : (w == 4u) ? UINT64_C(0xFFFFFFFF80000000)
                                       : UINT64_C(0x8000000000000000);
            MVReg min_r = new_gp(c); emit_li(c, min_r, min_v, loc);
            MVReg d1 = new_gp(c), d2 = new_gp(c), both = new_gp(c);
            emit(c, minst_make_3(MI_RV32_XOR, 8u, loc, mop_vreg_def(d1), mop_vreg_use(a), mop_vreg_use(min_r)));
            emit(c, minst_make_3(MI_RV32_ADDI, 8u, loc, mop_vreg_def(d2), mop_vreg_use(b), mop_imm(1)));
            emit(c, minst_make_3(MI_RV32_OR, 8u, loc, mop_vreg_def(both), mop_vreg_use(d1), mop_vreg_use(d2)));
            emit_trap_if_cmp_op(c, MCOND_EQ, mop_vreg_use(both), mop_preg_use(RV32_ZERO), loc);
        }
    }

    /* RISC-V div/divw/rem/remw natively produce MIN_INT / 0 for MIN_INT / -1 (matches [wrap])! */
    MOpcode mop = is_rem ? (is_s ? MI_RV32_REM : MI_RV32_REMU)
                         : (is_s ? MI_RV32_DIV : MI_RV32_DIVU);
    uint8_t opw = (w <= 4u) ? 4u : 8u;
    emit(c, minst_make_3(mop, opw, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
}

/* =========================================================================
 * Main Instruction Selection Dispatcher
 * ========================================================================= */

static void isel_inst(Rv64ISelCtx *c, PirInstId iid, const PirInst *inst) {
    if (c->inst_fused && c->inst_fused[iid]) return;
    uint32_t loc = inst->loc_idx;

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name,
                              inst->operands[0].u.sym.offset, loc);
            } else if (pir_isel_is_fp_type(inst->ty)) {
                emit_load_imm_fp(c, dst, inst->operands[0].u.imm_float.bits,
                                 rv64_val_width(inst->ty), loc);
            } else {
                uint64_t v = pir_isel_eval_imm_u64(&inst->operands[0]);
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
            emit(c, minst_make_3(MI_FRAME_ADDR, 8u, loc,
                mop_vreg_def(dst), mop_slot(c->alloca_slot[iid]), mop_imm(0)));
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
                MInst a1 = minst_make_3(MI_RV32_ADDI, 8u, loc,
                    mop_vreg_def(t1), mop_vreg_use(sz), mop_imm((int64_t)(al - 1u)));
                emit(c, a1);
            } else {
                MVReg al_m1 = new_gp(c);
                emit_li(c, al_m1, (uint64_t)(al - 1u), loc);
                emit(c, minst_make_3(MI_RV32_ADD, 8u, loc,
                    mop_vreg_def(t1), mop_vreg_use(sz), mop_vreg_use(al_m1)));
            }

            MVReg mask_r = new_gp(c); emit_li(c, mask_r, UINT64_C(0) - (uint64_t)al, loc);
            MVReg asz = new_gp(c);
            emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
                mop_vreg_def(asz), mop_vreg_use(t1), mop_vreg_use(mask_r)));

            MVReg sp0 = new_gp(c);
            emit(c, minst_make_2(MI_RV32_MOV_SP, 8u, loc, mop_vreg_def(sp0), mop_preg_use(RV32_SP)));

            MVReg sp1 = new_gp(c);
            emit(c, minst_make_3(MI_RV32_SUB, 8u, loc,
                mop_vreg_def(sp1), mop_vreg_use(sp0), mop_vreg_use(asz)));

            if (al > 16u) {
                MVReg sp2 = new_gp(c);
                emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
                    mop_vreg_def(sp2), mop_vreg_use(sp1), mop_vreg_use(mask_r)));
                sp1 = sp2;
            }

            emit(c, minst_make_2(MI_RV32_MOV_SP, 8u, loc, mop_preg_def(RV32_SP), mop_vreg_use(sp1)));
            emit_copy(c, dst, sp1, 8u, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit(c, minst_make_2(MI_RV32_MOV_SP, 8u, loc, mop_vreg_def(dst), mop_preg_use(RV32_SP)));
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg s = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_RV32_MOV_SP, 8u, loc, mop_preg_def(RV32_SP), mop_vreg_use(s)));
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 8u, loc, mop_vreg_use(ap)));
            return;
        }

        case PIR_OP_VA_END:
            return;

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            uint8_t idx_w = rv64_val_width(inst->ty);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t raw = pir_isel_eval_imm_u64(&inst->operands[1]);
                int64_t imm = (idx_w == 4u) ? (int64_t)(int32_t)(uint32_t)raw : (int64_t)raw;
                if (imm == 0) { emit_copy(c, dst, base, 8u, loc); return; }
                if (imm >= -2048 && imm <= 2047) {
                    MInst ad = minst_make_3(MI_RV32_ADDI, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_imm(imm));
                    emit(c, ad);
                    return;
                }
            }
            MVReg off = (idx_w < 8u) ? mat_ext(c, &inst->operands[1], idx_w, true, loc)
                                     : mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(MI_RV32_ADD, 8u, loc,
                mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off)));
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = rv64_val_width(inst->ty);
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            bool is_s  = (!is_fp) &&
                         ((w == 4u && !(c->load_zext32 && c->load_zext32[iid])) ||
                          (w < 4u  &&  (c->load_signed_ext && c->load_signed_ext[iid])));
            uint32_t slot = UINT32_MAX;
            const PirOperand *base_op = &inst->operands[0];
            int64_t disp = 0;
            rv64_resolve_mem_addr(c, &inst->operands[0], &slot, &base_op, &disp);
            if (slot != UINT32_MAX) {
                MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                    mop_vreg_def(dst), mop_slot(slot), mop_imm(disp));
                ld.is_signed = is_s;
                emit(c, ld);
                return;
            }
            MVReg ptr = mat_op(c, base_op, loc);
            if (is_fp) {
                emit(c, minst_make_3(MI_RV32_FLD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(disp)));
            } else {
                MInst ld = minst_make_3(MI_RV32_LD, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(disp));
                ld.is_signed = is_s;
                emit(c, ld);
            }
            return;
        }

        case PIR_OP_STORE: {
            uint8_t w = rv64_val_width(inst->ty);
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            bool store_zero = (!is_fp && rv64_op_is_zero_int(&inst->operands[0]));
            MOperand val_op = store_zero ? mop_preg_use(RV32_ZERO)
                                         : mop_vreg_use(mat_op(c, &inst->operands[0], loc));
            uint32_t slot = UINT32_MAX;
            const PirOperand *base_op = &inst->operands[1];
            int64_t disp = 0;
            rv64_resolve_mem_addr(c, &inst->operands[1], &slot, &base_op, &disp);
            if (slot != UINT32_MAX) {
                emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                    val_op, mop_slot(slot), mop_imm(disp)));
                return;
            }
            MVReg ptr = mat_op(c, base_op, loc);
            emit(c, minst_make_3(is_fp ? MI_RV32_FST : MI_RV32_ST, w, loc,
                val_op, mop_vreg_use(ptr), mop_imm(disp)));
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
                if (!is_add && rv64_op_is_zero_int(&inst->operands[0])) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_3(MI_RV32_SUB, opw, loc,
                        mop_vreg_def(dst), mop_preg_use(RV32_ZERO), mop_vreg_use(rhs)));
                    return;
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    int64_t imm = (int64_t)pir_isel_eval_imm_u64(&inst->operands[1]);
                    if (w == 4u) imm = (int64_t)(int32_t)imm;
                    if (is_add) {
                        if (imm >= -2048 && imm <= 2047) {
                            emit(c, minst_make_3(MI_RV32_ADDI, opw, loc,
                                mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                            return;
                        }
                    } else if (imm >= -2047 && imm <= 2048) {
                        emit(c, minst_make_3(MI_RV32_ADDI, opw, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(-imm)));
                        return;
                    }
                }
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst m = minst_make_3(is_add ? MI_RV32_ADD : MI_RV32_SUB, opw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, m);
                return;
            }

            MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
            MVReg raw = new_gp(c);
            emit(c, minst_make_3(is_add ? MI_RV32_ADD : MI_RV32_SUB, 8u, loc,
                mop_vreg_def(raw), mop_vreg_use(lhs), mop_vreg_use(rhs)));

            if (w < 8u) {
                MVReg ext_r = new_gp(c);
                emit_ext(c, ext_r, raw, w, trap_s, loc);
                emit_trap_if_cmp(c, MCOND_NE, raw, ext_r, loc);
            } else if (trap_u) {
                emit_trap_if_cmp(c, MCOND_CC, is_add ? raw : lhs, is_add ? lhs : rhs, loc);
            } else {
                MVReg x1 = new_gp(c), x2 = new_gp(c), ov = new_gp(c);
                emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
                    mop_vreg_def(x1), mop_vreg_use(is_add ? raw : lhs), mop_vreg_use(is_add ? lhs : rhs)));
                emit(c, minst_make_3(MI_RV32_XOR, 8u, loc,
                    mop_vreg_def(x2), mop_vreg_use(raw), mop_vreg_use(is_add ? rhs : lhs)));
                emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
                    mop_vreg_def(ov), mop_vreg_use(x1), mop_vreg_use(x2)));
                emit_trap_if_cmp_op(c, MCOND_LT, mop_vreg_use(ov), mop_preg_use(RV32_ZERO), loc);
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
                MInst ml = minst_make_3(MI_RV32_MUL, (w == 4u) ? 4u : 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, ml);
                return;
            }

            MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
            if (w < 8u) {
                MVReg raw = new_gp(c);
                emit(c, minst_make_3(MI_RV32_MUL, 8u, loc,
                    mop_vreg_def(raw), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                MVReg ext_r = new_gp(c);
                emit_ext(c, ext_r, raw, w, trap_s, loc);
                emit_trap_if_cmp(c, MCOND_NE, raw, ext_r, loc);
                if (w == 4u) emit_ext(c, dst, raw, 4u, true, loc);
                else         emit_copy(c, dst, raw, 8u, loc);
            } else {
                MVReg lo = new_gp(c), hi = new_gp(c);
                emit(c, minst_make_3(MI_RV32_MUL, 8u, loc,
                    mop_vreg_def(lo), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(trap_s ? MI_RV32_MULH : MI_RV32_MULHU, 8u, loc,
                    mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                if (trap_u) {
                    emit_trap_if_cmp_op(c, MCOND_NE, mop_vreg_use(hi), mop_preg_use(RV32_ZERO), loc);
                } else {
                    MVReg sgn = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_SRAI, 8u, loc,
                        mop_vreg_def(sgn), mop_vreg_use(lo), mop_imm(63)));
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
                emit(c, minst_make_3(MI_RV32_MUL, 8u, loc,
                    mop_vreg_def(prod), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                if (w == 4u) emit_ext(c, dlo, prod, 4u, true, loc);
                else         emit_copy(c, dlo, prod, 8u, loc);
                emit(c, minst_make_3(is_s ? MI_RV32_SRAI : MI_RV32_SRLI, 8u, loc,
                    mop_vreg_def(dhi), mop_vreg_use(prod), mop_imm((int64_t)(w * 8u))));
                if (w == 4u) {
                    MVReg t = new_gp(c);
                    emit_copy(c, t, dhi, 8u, loc);
                    emit_ext(c, dhi, t, 4u, true, loc);
                }
            } else {
                MVReg lo = new_gp(c), hi = new_gp(c);
                emit(c, minst_make_3(MI_RV32_MUL, 8u, loc,
                    mop_vreg_def(lo), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(is_s ? MI_RV32_MULH : MI_RV32_MULHU, 8u, loc,
                    mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs)));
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
            bool lhs_sext = (w == 4u) && rv64_is_already_sext_i32(c, &inst->operands[0]);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint64_t raw = pir_isel_eval_imm_u64(&inst->operands[1]);
                int64_t imm = (w == 4u) ? (int64_t)(int32_t)(uint32_t)raw : (int64_t)raw;
                bool fits_bit = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64)
                                ? (raw <= 4095u)
                                : (imm >= -2048 && imm <= 2047);
                if (fits_bit) {
                    int64_t enc = (c->target && c->target->arch == PIR_ARCH_LOONGARCH64)
                                  ? (int64_t)raw : imm;
                    bool need_sext = (w == 4u) && !lhs_sext;
                    MVReg out_r = need_sext ? new_gp(c) : dst;
                    MOpcode mop = (inst->op == PIR_OP_AND) ? MI_RV32_ANDI
                                : (inst->op == PIR_OP_OR)  ? MI_RV32_ORI : MI_RV32_XORI;
                    emit(c, minst_make_3(mop, 8u, loc, mop_vreg_def(out_r), mop_vreg_use(lhs), mop_imm(enc)));
                    if (need_sext) emit_ext(c, dst, out_r, 4u, true, loc);
                    return;
                }
            }
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            bool need_sext = (w == 4u) && !(lhs_sext && rv64_is_already_sext_i32(c, &inst->operands[1]));
            MVReg out_r = need_sext ? new_gp(c) : dst;
            MOpcode mop = (inst->op == PIR_OP_AND) ? MI_RV32_AND
                        : (inst->op == PIR_OP_OR)  ? MI_RV32_OR : MI_RV32_XOR;
            emit(c, minst_make_3(mop, 8u, loc, mop_vreg_def(out_r), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            if (need_sext) emit_ext(c, dst, out_r, 4u, true, loc);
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
                uint64_t sh = pir_isel_eval_imm_u64(&inst->operands[1]);
                if (inst->flags & PIR_FLAG_TRAP) {
                    if (sh >= bits) { emit(c, minst_make(MI_RV32_UNIMP, 8u, loc)); return; }
                } else {
                    sh &= (uint64_t)(bits - 1u);
                }
                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLLI
                            : is_sar ? MI_RV32_SRAI : MI_RV32_SRLI;
                emit(c, minst_make_3(mop, opw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)sh)));
            } else {
                MVReg rhs = (inst->flags & PIR_FLAG_TRAP)
                            ? mat_ext(c, &inst->operands[1], w, false, loc)
                            : mat_op(c, &inst->operands[1], loc);
                if (inst->flags & PIR_FLAG_TRAP) {
                    MVReg lim = new_gp(c); emit_li(c, lim, bits, loc);
                    emit_trap_if_cmp(c, MCOND_CS, rhs, lim, loc);
                }
                MVReg shv = rhs;
                if (w < 4u) {
                    shv = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_ANDI, 8u, loc,
                        mop_vreg_def(shv), mop_vreg_use(rhs), mop_imm((int64_t)(bits - 1u))));
                }

                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLL
                            : is_sar ? MI_RV32_SRA : MI_RV32_SRL;
                emit(c, minst_make_3(mop, opw, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(shv)));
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

        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = rv64_val_width(inst->operands[0].type);
            if (sw < 8u) {
                MVReg ext_r = mat_ext(c, &inst->operands[0], sw, false, loc);
                emit_copy(c, dst, ext_r, 8u, loc);
            } else {
                MVReg src = mat_op(c, &inst->operands[0], loc);
                emit_copy(c, dst, src, 8u, loc);
            }
            return;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = rv64_val_width(inst->operands[0].type);
            bool is_s = (inst->op == PIR_OP_SEXT);
            /* mat_ext already produces a full 64-bit sign/zero-extended value (for sw < 4,
             * the result is already canonical 64-bit & sign-extended i32; no second addiw!). */
            MVReg ext_r = mat_ext(c, &inst->operands[0], sw, is_s, loc);
            emit_copy(c, dst, ext_r, 8u, loc);
            return;
        }

        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            bool dst_fp = pir_isel_is_fp_type(inst->ty);
            bool src_fp = pir_isel_is_fp_type(inst->operands[0].type);
            uint8_t w   = rv64_val_width(inst->ty);
            if (!dst_fp && !src_fp) {
                emit_copy(c, dst, src, 8u, loc);
            } else if (dst_fp && src_fp) {
                emit_copy(c, dst, src, w, loc);
            } else if (dst_fp && !src_fp) {
                emit(c, minst_make_2(MI_RV32_FMV_W_X, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            } else {
                emit(c, minst_make_2(MI_RV32_FMV_X_W, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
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
            emit(c, minst_make_3(mop, w, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_FNEG:
        case PIR_OP_FABS:
        case PIR_OP_FSQRT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MOpcode fop = (inst->op == PIR_OP_FNEG) ? MI_RV32_FNEG
                        : (inst->op == PIR_OP_FABS) ? MI_RV32_FABS : MI_RV32_FSQRT;
            emit(c, minst_make_2(fop, rv64_val_width(inst->ty), loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_FPEXT:
        case PIR_OP_FPTRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MOpcode mop = (inst->op == PIR_OP_FPEXT) ? MI_RV32_FCVT_D_S : MI_RV32_FCVT_S_D;
            emit(c, minst_make_2(mop, rv64_val_width(inst->ty), loc, mop_vreg_def(dst), mop_vreg_use(src)));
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
                    emit(c, minst_make_2(MI_RV32_FCVT_D_S, 8u, loc, mop_vreg_def(fd), mop_vreg_use(src)));
                }
                MVReg ord = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FEQ, 8u, loc,
                    mop_vreg_def(ord), mop_vreg_use(fd), mop_vreg_use(fd)));
                emit_trap_if_cmp_op(c, MCOND_EQ, mop_vreg_use(ord), mop_preg_use(RV32_ZERO), loc);

                PirFptoiBounds b = pir_isel_fptoi_bounds(is_s, dw);
                MVReg v_lo = new_fp(c, 8u), v_hi = new_fp(c, 8u);
                emit_load_imm_fp(c, v_lo, b.lo_f64_bits, 8u, loc);
                emit_load_imm_fp(c, v_hi, b.hi_f64_bits, 8u, loc);

                MVReg bad_lo = new_gp(c), bad_hi = new_gp(c);
                emit(c, minst_make_3(b.lo_use_lt ? MI_RV32_FLT : MI_RV32_FLE, 8u, loc,
                    mop_vreg_def(bad_lo), mop_vreg_use(fd), mop_vreg_use(v_lo)));
                emit_trap_if_nz(c, bad_lo, loc);

                emit(c, minst_make_3(MI_RV32_FLE, 8u, loc,
                    mop_vreg_def(bad_hi), mop_vreg_use(v_hi), mop_vreg_use(fd)));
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

            /* Default & [sat]: RISC-V saturates non-NaN; NaN must map to 0 (branchless)! */
            MVReg ord = new_gp(c);
            emit(c, minst_make_3(MI_RV32_FEQ, fw, loc,
                mop_vreg_def(ord), mop_vreg_use(src), mop_vreg_use(src)));

            MVReg raw = new_gp(c);
            MInst cv = minst_make(is_s ? MI_RV32_FCVT_W_F : MI_RV32_FCVT_WU_F, fw, loc);
            cv.aux_width = (dw == 8u) ? 8u : 4u;
            cv.op_count  = 2u; cv.ops[0] = mop_vreg_def(raw); cv.ops[1] = mop_vreg_use(src);
            emit(c, cv);

            MVReg mask = new_gp(c);
            emit(c, minst_make_3(MI_RV32_SUB, 8u, loc,
                mop_vreg_def(mask), mop_preg_use(RV32_ZERO), mop_vreg_use(ord)));
            MVReg clean = (dw < 4u) ? new_gp(c) : dst;
            emit(c, minst_make_3(MI_RV32_AND, 8u, loc,
                mop_vreg_def(clean), mop_vreg_use(raw), mop_vreg_use(mask)));

            if (dw < 4u) {
                uint64_t mn = is_s ? (dw == 1u ? UINT64_C(0xFFFFFFFFFFFFFF80) : UINT64_C(0xFFFFFFFFFFFF8000)) : 0u;
                uint64_t mx = is_s ? (dw == 1u ? 127u : 32767u) : (dw == 1u ? 255u : 65535u);
                MVReg rmn = new_gp(c), rmx = new_gp(c);
                emit_li(c, rmn, mn, loc); emit_li(c, rmx, mx, loc);
                MVReg c_lo = new_gp(c), t1 = new_gp(c), c_hi = new_gp(c);
                emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
                    mop_vreg_def(c_lo), mop_vreg_use(clean), mop_vreg_use(rmn)));
                emit_select(c, t1, c_lo, rmn, clean, false, 8u, loc);
                emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
                    mop_vreg_def(c_hi), mop_vreg_use(rmx), mop_vreg_use(t1)));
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
            /* For EQ/NE on i32, signed extension avoids 2-insn zext (slli 32 + srli 32)! */
            bool ext_s = is_s || (w == 4u && (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE));
            MVReg lhs = mat_ext(c, &inst->operands[0], w, ext_s, loc);

            int64_t imm = 0;
            PirInstId ciid = PIR_INVALID_ID;
            bool has_imm = rv64_try_cmp_const(c, &inst->operands[1], w, ext_s, &imm, &ciid) &&
                           (ciid == PIR_INVALID_ID || c->inst_fused[ciid]) &&
                           rv64_cmp_imm_fits(inst->op, imm, w);
            if (has_imm) {
                if (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) {
                    MOpcode zop = (inst->op == PIR_OP_CMP_EQ) ? MI_RV32_SEQZ : MI_RV32_SNEZ;
                    if (imm == 0) {
                        emit(c, minst_make_2(zop, 8u, loc, mop_vreg_def(dst), mop_vreg_use(lhs)));
                    } else {
                        MVReg df = new_gp(c);
                        emit(c, minst_make_3(MI_RV32_ADDI, 8u, loc,
                            mop_vreg_def(df), mop_vreg_use(lhs), mop_imm(-imm)));
                        emit(c, minst_make_2(zop, 8u, loc, mop_vreg_def(dst), mop_vreg_use(df)));
                    }
                } else if (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LT_U) {
                    emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                } else if (inst->op == PIR_OP_CMP_GE_S || inst->op == PIR_OP_CMP_GE_U) {
                    MVReg t = new_gp(c);
                    emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 8u, loc,
                        mop_vreg_def(t), mop_vreg_use(lhs), mop_imm(imm)));
                    emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
                } else if (inst->op == PIR_OP_CMP_LE_S || inst->op == PIR_OP_CMP_LE_U) {
                    if (!is_s && imm == 0) {
                        emit(c, minst_make_2(MI_RV32_SEQZ, 8u, loc, mop_vreg_def(dst), mop_vreg_use(lhs)));
                    } else {
                        emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 8u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm + 1)));
                    }
                } else { /* GT_S / GT_U */
                    if (imm == 0) {
                        if (is_s) {
                            emit(c, minst_make_3(MI_RV32_SLT, 8u, loc,
                                mop_vreg_def(dst), mop_preg_use(RV32_ZERO), mop_vreg_use(lhs)));
                        } else {
                            emit(c, minst_make_2(MI_RV32_SNEZ, 8u, loc, mop_vreg_def(dst), mop_vreg_use(lhs)));
                        }
                    } else {
                        MVReg t = new_gp(c);
                        emit(c, minst_make_3(is_s ? MI_RV32_SLTI : MI_RV32_SLTIU, 8u, loc,
                            mop_vreg_def(t), mop_vreg_use(lhs), mop_imm(imm + 1)));
                        emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
                    }
                }
                return;
            }

            MVReg rhs = mat_ext(c, &inst->operands[1], w, ext_s, loc);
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
            } else { /* GE_S / GE_U */
                MVReg t = new_gp(c);
                emit(c, minst_make_3(is_s ? MI_RV32_SLT : MI_RV32_SLTU, 8u, loc,
                    mop_vreg_def(t), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(1)));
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
                emit(c, minst_make_3(MI_RV32_FEQ, fw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            } else if (inst->op == PIR_OP_FCMP_OLT) {
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            } else if (inst->op == PIR_OP_FCMP_OLE) {
                emit(c, minst_make_3(MI_RV32_FLE, fw, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            } else if (inst->op == PIR_OP_FCMP_OGT) {
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(dst), mop_vreg_use(rhs), mop_vreg_use(lhs)));
            } else if (inst->op == PIR_OP_FCMP_OGE) {
                emit(c, minst_make_3(MI_RV32_FLE, fw, loc,
                    mop_vreg_def(dst), mop_vreg_use(rhs), mop_vreg_use(lhs)));
            } else if (inst->op == PIR_OP_FCMP_ONE) {
                MVReg lt = new_gp(c), gt = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(lt), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(gt), mop_vreg_use(rhs), mop_vreg_use(lhs)));
                emit(c, minst_make_3(MI_RV32_OR, 8u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lt), mop_vreg_use(gt)));
            } else if (inst->op == PIR_OP_FCMP_UNE) {
                MVReg eq = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FEQ, fw, loc,
                    mop_vreg_def(eq), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(eq), mop_imm(1)));
            } else if (inst->op == PIR_OP_FCMP_ULT) {
                MVReg ge = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FLE, fw, loc,
                    mop_vreg_def(ge), mop_vreg_use(rhs), mop_vreg_use(lhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(ge), mop_imm(1)));
            } else if (inst->op == PIR_OP_FCMP_ULE) {
                MVReg gt = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(gt), mop_vreg_use(rhs), mop_vreg_use(lhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(gt), mop_imm(1)));
            } else if (inst->op == PIR_OP_FCMP_UGT) {
                MVReg le = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FLE, fw, loc,
                    mop_vreg_def(le), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(le), mop_imm(1)));
            } else if (inst->op == PIR_OP_FCMP_UGE) {
                MVReg lt = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(lt), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(lt), mop_imm(1)));
            } else { /* UEQ = !ONE */
                MVReg lt = new_gp(c), gt = new_gp(c), ne = new_gp(c);
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(lt), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_RV32_FLT, fw, loc,
                    mop_vreg_def(gt), mop_vreg_use(rhs), mop_vreg_use(lhs)));
                emit(c, minst_make_3(MI_RV32_OR, 8u, loc,
                    mop_vreg_def(ne), mop_vreg_use(lt), mop_vreg_use(gt)));
                emit(c, minst_make_3(MI_RV32_XORI, 8u, loc, mop_vreg_def(dst), mop_vreg_use(ne), mop_imm(1)));
            }
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            emit_select(c, dst, cond, tv, fv, pir_isel_is_fp_type(inst->ty), rv64_val_width(inst->ty), loc);
            return;
        }

        case PIR_OP_FENCE: {
            if (inst->order != PIR_ORDER_RELAXED) {
                MInst f = minst_make(MI_RV32_FENCE, 8u, loc);
                f.aux_id = (uint32_t)inst->order;
                emit(c, f);
            }
            return;
        }

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            uint8_t w = rv64_val_width(inst->ty);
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
            uint8_t w = rv64_val_width(inst->ty);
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

            MVReg p_dst = new_gp(c); c->mf->vregs.data[p_dst].fixed_preg = RV32_A0;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = RV32_A1;
            MVReg p_val = new_gp(c); c->mf->vregs.data[p_val].fixed_preg = RV32_A2;
            MPCopyEntry ents[2];
            ents[0].dst = p_ptr; ents[0].src_is_imm = false; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 8u;
            ents[1].dst = p_val; ents[1].src_is_imm = false; ents[1].src = val; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 8u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
            MInst pc = minst_make(MI_PCOPY, 8u, loc); pc.aux_id = pid; emit(c, pc);

            MInst ar = minst_make_3(MI_RV32_ATOMIC_RMW, rv64_val_width(inst->ty), loc,
                mop_vreg_def_ec(p_dst), mop_vreg_use(p_ptr), mop_vreg_use(p_val));
            ar.aux_id   = (uint32_t)inst->rmw_op;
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
            emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(dst_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            return;
        }

        case PIR_OP_BR: {
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);

            if (c->is_fusion_root && c->is_fusion_root[iid] && inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                    uint8_t w = rv64_val_width(cmp->ty);
                    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                    bool ext_s = is_s || (w == 4u && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE));
                    MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                    MOperand lo = rv64_op_is_zero_int(&cmp->operands[0])
                                  ? mop_preg_use(RV32_ZERO)
                                  : mop_vreg_use(mat_ext(c, &cmp->operands[0], w, ext_s, loc));
                    MOperand ro = rv64_op_is_zero_int(&cmp->operands[1])
                                  ? mop_preg_use(RV32_ZERO)
                                  : mop_vreg_use(mat_ext(c, &cmp->operands[1], w, ext_s, loc));
                    emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
                        lo, ro, mop_cond(cc), mop_block(t_mb)));
                    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    return;
                }
                if (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE) {
                    uint8_t fw = rv64_val_width(cmp->ty);
                    MVReg a = mat_op(c, &cmp->operands[0], loc);
                    MVReg b = mat_op(c, &cmp->operands[1], loc);
                    MVReg tmp = new_gp(c);
                    MOpcode fop = MI_RV32_FEQ;
                    bool swap_ab = false;
                    bool invert = false;
                    switch ((unsigned)cmp->op) {
                        case PIR_OP_FCMP_OEQ: fop = MI_RV32_FEQ; break;
                        case PIR_OP_FCMP_OLT: fop = MI_RV32_FLT; break;
                        case PIR_OP_FCMP_OLE: fop = MI_RV32_FLE; break;
                        case PIR_OP_FCMP_OGT: fop = MI_RV32_FLT; swap_ab = true; break;
                        case PIR_OP_FCMP_OGE: fop = MI_RV32_FLE; swap_ab = true; break;
                        case PIR_OP_FCMP_UNE: fop = MI_RV32_FEQ; invert = true; break;
                        case PIR_OP_FCMP_UGT: fop = MI_RV32_FLE; invert = true; break;
                        case PIR_OP_FCMP_UGE: fop = MI_RV32_FLT; invert = true; break;
                        case PIR_OP_FCMP_ULT: fop = MI_RV32_FLE; swap_ab = true; invert = true; break;
                        case PIR_OP_FCMP_ULE: fop = MI_RV32_FLT; swap_ab = true; invert = true; break;
                        default: break;
                    }
                    emit(c, minst_make_3(fop, fw, loc, mop_vreg_def(tmp),
                        mop_vreg_use(swap_ab ? b : a), mop_vreg_use(swap_ab ? a : b)));
                    emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
                        mop_vreg_use(tmp), mop_preg_use(RV32_ZERO),
                        mop_cond(invert ? MCOND_EQ : MCOND_NE), mop_block(t_mb)));
                    emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    return;
                }
            }

            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
                mop_vreg_use(cond), mop_preg_use(RV32_ZERO), mop_cond(MCOND_NE), mop_block(t_mb)));

            emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(f_mb)));

            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            return;
        }

        case PIR_OP_SWITCH: {
            uint8_t w = rv64_val_width(inst->ty);
            MVReg val = mat_ext(c, &inst->operands[0], w, true, loc);
            uint32_t nc = inst->switch_case_count;
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);

            PirSwitchPlan plan = pir_isel_plan_switch(inst, false, 256u, 4u, 0u);
            if (plan.use_jtable) {
                uint32_t *cmblks = (uint32_t *)malloc((size_t)nc * sizeof(uint32_t));
                if (!cmblks) abort();
                for (uint32_t k = 0u; k < nc; ++k) {
                    cmblks[k] = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                }
                uint32_t jtid = pir_isel_build_jtable(c->mf, inst, &plan, def_mb, cmblks);
                free(cmblks);
                MVReg idx = val;
                if (plan.min_val != 0) {
                    idx = new_gp(c);
                    if (plan.min_val >= -2047 && plan.min_val <= 2048) {
                        emit(c, minst_make_3(MI_RV32_ADDI, 8u, loc,
                            mop_vreg_def(idx), mop_vreg_use(val), mop_imm(-plan.min_val)));
                    } else {
                        MVReg mv_r = new_gp(c); emit_li(c, mv_r, (uint64_t)plan.min_val, loc);
                        emit(c, minst_make_3(MI_RV32_SUB, 8u, loc,
                            mop_vreg_def(idx), mop_vreg_use(val), mop_vreg_use(mv_r)));
                    }
                }
                emit(c, minst_make_3(MI_RV32_SWITCH_TBL, 8u, loc,
                    mop_vreg_use(idx), mop_jtable(jtid), mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                const MJTable *jt = &c->mf->jtables.data[jtid];
                for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                    if (jt->targets[s] != def_mb) mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[s]);
                }
            } else {
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint64_t cv = (uint64_t)pir_isel_switch_case_s64(&inst->switch_cases[k], inst->ty);
                    uint32_t tgt = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    if (cv == 0u) {
                        emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
                            mop_vreg_use(val), mop_preg_use(RV32_ZERO), mop_cond(MCOND_EQ), mop_block(tgt)));
                    } else {
                        MVReg kv = new_gp(c); emit_li(c, kv, cv, loc);
                        emit(c, minst_make_4(MI_RV32_BCC, 8u, loc,
                            mop_vreg_use(val), mop_vreg_use(kv), mop_cond(MCOND_EQ), mop_block(tgt)));
                    }
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt);
                }
                emit(c, minst_make_1(MI_RV32_J, 8u, loc, mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            return;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_vreg != MVREG_NONE) {
                uint64_t offs[8] = {0u};
                pir_isel_compute_multi_ret_offsets(&c->fn->cabi_ret, 8u, offs);
                uint32_t rc = c->fn->cabi_ret.reg_count;
                MVReg rvs[4];
                bool  rfp[4];
                uint8_t rw[4];
                for (uint32_t k = 0u; k < rc && k < 4u; ++k) {
                    rfp[k] = pir_isel_is_fp_type(c->fn->cabi_ret.regs[k]);
                    rw[k]  = rv64_val_width(c->fn->cabi_ret.regs[k]);
                    rvs[k] = rfp[k] ? new_fp(c, rw[k]) : new_gp(c);
                    emit_mem_at_off(c, true, rfp[k], rw[k], (rw[k] == 4u),
                                    rvs[k], c->multi_ret_vreg, offs[k], loc);
                }
                uint32_t g_idx = 0u, f_idx = 0u;
                for (uint32_t k = 0u; k < rc && k < 4u; ++k) {
                    emit(c, minst_make_2(MI_COPY, rfp[k] ? rw[k] : 8u, loc,
                        mop_preg_def(rfp[k] ? RV32_FP(10u + f_idx++) : RV32_GP(10u + g_idx++)), mop_vreg_use(rvs[k])));
                }
            } else if (inst->operand_count >= 1u) {
                uint32_t nret = inst->operand_count;
                MVReg rvs[4];
                MPReg rregs[4];
                uint8_t rws[4];
                uint32_t g_idx = 0u, f_idx = 0u;
                for (uint32_t k = 0u; k < nret && k < 4u; ++k) {
                    PirType rty = pir_fn_ret_type(c->fn, k);
                    uint8_t rw  = rv64_val_width(rty);
                    if (pir_isel_is_fp_type(rty)) {
                        rvs[k]   = mat_op(c, &inst->operands[k], loc);
                        rregs[k] = RV32_FP(10u + f_idx++);
                        rws[k]   = rw;
                    } else {
                        bool sext = (nret == 1u)
                                    ? (((rw == 4u) && ((c->fn->attrs & PIR_FATTR_RET_ZEROEXT) == 0u)) ||
                                       ((c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u))
                                    : (rw == 4u);
                        rvs[k]   = mat_ext(c, &inst->operands[k], rw, sext, loc);
                        rregs[k] = RV32_GP(10u + g_idx++);
                        rws[k]   = 8u;
                    }
                }
                for (uint32_t k = 0u; k < nret && k < 4u; ++k) {
                    emit(c, minst_make_2(MI_COPY, rws[k], loc, mop_preg_def(rregs[k]), mop_vreg_use(rvs[k])));
                }
            }
            emit(c, minst_make(MI_RV32_RET, 8u, loc));
            return;
        }

        case PIR_OP_ASSUME:
        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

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
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_RESUME:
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

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, rv64_vreg_spec, true, PIR_ISEL_ALLOCA_BY_INST, 8u, &maps);
    ctx.val_vreg    = maps.val_vreg;
    ctx.alloca_slot = maps.alloca_slot;
    ctx.blk_map     = maps.blk_map;
    rv64_analyze_fusion(&ctx);

    ctx.cur_mblk = ctx.blk_map[0];

    uint32_t first_p = 0u;
    if (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && fn->param_count >= 1u) {
        uint64_t rsz = fn->cabi_ret.agg_size > 0u ? ((fn->cabi_ret.agg_size + 7u) & ~UINT64_C(7)) : 16u;
        uint32_t ral = fn->cabi_ret.agg_align >= 8u ? fn->cabi_ret.agg_align : 8u;
        uint32_t rslot = mfunc_add_slot(out_mf, rsz, ral, false);
        ctx.multi_ret_vreg = ctx.val_vreg[fn->params[0].val_id];
        emit(&ctx, minst_make_3(MI_FRAME_ADDR, 8u, 0u,
            mop_vreg_def(ctx.multi_ret_vreg), mop_slot(rslot), mop_imm(0)));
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
            p_fp[i] = pir_isel_is_fp_type(pd->type);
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

        /* Copy incoming GP (a0..a7) and FP (fa0..fa7) directly with register hints. */
        for (uint32_t i = 0u; i < np; ++i) {
            const PirParamDecl *pd = &fn->params[first_p + i];
            MVReg dst = ctx.val_vreg[pd->val_id];
            if (ploc[i].fp_reg >= 0) {
                MPReg src_p = RV32_FP(10u + (uint32_t)ploc[i].fp_reg);
                out_mf->vregs.data[dst].hint_preg = src_p;
                emit(&ctx, minst_make_2(MI_COPY, p_w[i], 0u, mop_vreg_def(dst), mop_preg_use(src_p)));
            } else if (ploc[i].gp_reg >= 0) {
                MPReg src_p = RV32_GP(10u + (uint32_t)ploc[i].gp_reg);
                if (p_fp[i]) {
                    emit(&ctx, minst_make_2(MI_RV32_FMV_W_X, p_w[i], 0u,
                        mop_vreg_def(dst), mop_preg_use(src_p)));
                } else {
                    out_mf->vregs.data[dst].hint_preg = src_p;
                    emit(&ctx, minst_make_2(MI_COPY, 8u, 0u, mop_vreg_def(dst), mop_preg_use(src_p)));
                }
            } else if (ploc[i].soff >= 0) {
                emit(&ctx, minst_make_2(MI_LOAD_INARG, ploc[i].byte_size, 0u,
                    mop_vreg_def(dst), mop_imm(ploc[i].soff)));
            }
        }

        free(p_fp); free(p_w); free(p_al); free(p_fs); free(ploc);
    }

    for (uint32_t i = 0u; i < maps.blk_order_len && ctx.ok; ++i) {
        uint32_t b = maps.blk_order[i];
        ctx.cur_mblk = ctx.blk_map[b];
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ctx.ok; ++j) {
            PirInstId iid = blk->insts.data[j];
            isel_inst(&ctx, iid, &fn->insts.data[iid]);
        }
    }

    free(ctx.val_def_inst);
    free(ctx.val_def_blk);
    free(ctx.val_uses);
    free(ctx.inst_fused);
    free(ctx.is_fusion_root);
    free(ctx.load_signed_ext);
    free(ctx.load_zext32);
    pir_isel_free_func_maps(&maps);
    return ctx.ok;
}
