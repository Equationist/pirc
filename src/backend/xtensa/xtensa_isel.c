/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Xtensa (32-bit Little-Endian, Call0 ABI, soft-float) Instruction Selection (LIR -> MIR).
 *
 * Reuses MI_RV32_* integer/branch/call/atomic MIR opcodes with Xtensa physical registers
 * (XT_A2..XT_A7 args/rets, XT_A12..XT_A14 callee-saved, XT_FP=a15, XT_SP=a1, XT_RA=a0).
 *
 * Preconditions enforced by middle-end lowering & LIR verifier:
 *   - ptr_bytes == 4, max_int_bits == 32, max_simd_bits == 0, has_hw_fp == false
 *   - No f32/f64, no i64, no i128, no vectors, no aggregates, no HIR ops
 *   - Bitops, mul_wide, ovf ops, add_carry/sub_borrow already legalized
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
    MVReg     multi_ret_vreg;

    /* O(N) fusion & value-use metadata */
    PirInstId *val_def_inst;
    uint32_t  *val_def_blk;
    uint32_t  *val_uses;
    uint8_t   *inst_fused;
    uint8_t   *is_fusion_root;
    uint8_t   *load_signed_ext;
} XtISelCtx;

static uint8_t xt_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_I32: case PIR_SCALAR_F32: case PIR_SCALAR_PTR:
            case PIR_SCALAR_VOID: case PIR_SCALAR_I64: case PIR_SCALAR_I128:
            case PIR_SCALAR_F64: case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST:
                return 4u;
        }
    }
    return 4u;
}

static void emit(XtISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(XtISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 4u);
}

static void emit_li(XtISelCtx *c, MVReg dst, uint32_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_RV32_LI, 4u, loc, mop_vreg_def(dst), mop_imm((int64_t)(int32_t)val)));
}

static void emit_copy(XtISelCtx *c, MVReg dst, MVReg src, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_bin(XtISelCtx *c, MOpcode op, MVReg d, MVReg a, MVReg b, uint32_t loc) {
    emit(c, minst_make_3(op, 4u, loc, mop_vreg_def(d), mop_vreg_use(a), mop_vreg_use(b)));
}

static void emit_shi(XtISelCtx *c, MOpcode op, MVReg d, MVReg a, int64_t sh, uint32_t loc) {
    emit(c, minst_make_3(op, 4u, loc, mop_vreg_def(d), mop_vreg_use(a), mop_imm(sh)));
}

static bool xt_is_extui_mask(uint32_t mask) {
    return mask >= 1u && mask <= 0xFFFFu && (mask & (mask + 1u)) == 0u;
}

static bool xt_mem_disp_fits(int32_t disp, uint8_t w) {
    if (disp < 0) return false;
    if (w == 1u) return disp <= 255;
    if (w == 2u) return disp <= 510 && (disp & 1) == 0;
    return disp <= 1020 && (disp & 3) == 0;
}

static bool xt_op_is_zero_for_w(const PirOperand *op, uint8_t w) {
    if (op->kind != PIR_OPER_IMM_INT) return false;
    uint32_t v = pir_isel_eval_imm_u32(op);
    if (w == 1u) v &= 0xFFu;
    else if (w == 2u) v &= 0xFFFFu;
    return v == 0u;
}

static void emit_ext(XtISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
    if (from_w >= 4u) {
        emit_copy(c, dst, src, loc);
        return;
    }
    int64_t sh = (from_w == 1u) ? 24 : 16;
    if (is_signed) {
        MVReg t = new_gp(c);
        emit_shi(c, MI_RV32_SLLI, t, src, sh, loc);
        emit_shi(c, MI_RV32_SRAI, dst, t, sh, loc);
    } else {
        uint32_t mask = (from_w == 1u) ? 0xFFu : 0xFFFFu;
        emit_shi(c, MI_RV32_ANDI, dst, src, (int64_t)(uint64_t)mask, loc);
    }
}

static void lookup_symbol_meta(const PirModule *mod, const char *name,
                               bool *out_is_func, bool *out_is_tls) {
    PirSymMeta sm = pir_isel_lookup_sym(mod, name);
    *out_is_func = sm.is_func; *out_is_tls = sm.is_tls;
}

static void emit_sym_addr(XtISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    MVReg base = (is_func && offset != 0) ? new_gp(c) : dst;
    emit(c, minst_make_2(MI_RV32_SYM_ADDR, 4u, loc,
        mop_vreg_def(base), mop_sym(name, is_func ? 0 : offset, is_func, is_tls, false)));
    if (is_func && offset != 0) {
        emit_shi(c, MI_RV32_ADDI, dst, base, offset, loc);
    }
}

static bool xt_is_already_zext_subword(const XtISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w != 1u && w != 2u) return false;
    uint32_t mask = (w == 1u) ? 0xFFu : 0xFFFFu;
    if (op->kind == PIR_OPER_IMM_INT) {
        return pir_isel_eval_imm_u32(op) <= mask;
    }
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    switch ((unsigned)d->op) {
        case PIR_OP_LOAD:
            return xt_val_width(d->ty) <= w && (!c->load_signed_ext || !c->load_signed_ext[diid]);
        case PIR_OP_ATOMIC_LOAD:
            return xt_val_width(d->ty) <= w;
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
            return true;
        case PIR_OP_ZEXT:
            return xt_val_width(d->operands[0].type) <= w;
        case PIR_OP_AND:
            if (d->operands[1].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u32(&d->operands[1]) <= mask) {
                return true;
            }
            if (d->operands[0].kind == PIR_OPER_IMM_INT &&
                pir_isel_eval_imm_u32(&d->operands[0]) <= mask) {
                return true;
            }
            return false;
        case PIR_OP_CONST:
            return d->operands[0].kind == PIR_OPER_IMM_INT &&
                   pir_isel_eval_imm_u32(&d->operands[0]) <= mask;
        default:
            return false;
    }
}

static bool xt_is_already_sext_subword(const XtISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w != 1u && w != 2u) return false;
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst || !c->load_signed_ext) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    return d->op == PIR_OP_LOAD && c->load_signed_ext[diid] != 0u && xt_val_width(d->ty) == w;
}

static bool xt_resolve_mem_addr(const XtISelCtx *c, const PirOperand *ptr_op, uint8_t w,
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
        int32_t imm = (int32_t)pir_isel_eval_imm_u32(&d->operands[1]);
        if (xt_mem_disp_fits(imm, w)) {
            PirInstId biid = c->val_def_inst[d->operands[0].u.val];
            if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                *out_slot = c->alloca_slot[biid];
                *out_disp = (int64_t)imm;
                return true;
            }
            *out_base_op = &d->operands[0];
            *out_disp    = (int64_t)imm;
            return true;
        }
    }
    return false;
}

static void xt_analyze_fusion(XtISelCtx *c) {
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

    /* Pass 1: record def inst/block and total use count for every value. */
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

    /* Pass 2a: sext(load i8/i16), aligned alloca/ptr_add folding, and cmp + br fusion. */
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
                    if (ld->op == PIR_OP_LOAD &&
                        (ld->ty.u.scalar == PIR_SCALAR_I8 || ld->ty.u.scalar == PIR_SCALAR_I16)) {
                        uint8_t lw = xt_val_width(ld->ty);
                        if (ld->align == 0u || ld->align >= lw) {
                            c->load_signed_ext[liid] = 1u;
                        }
                    }
                }
            }

            if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                uint8_t mw = xt_val_width(inst->ty);
                bool aligned = (inst->align == 0u || inst->align >= mw || mw <= 1u);
                if (aligned) {
                    const PirOperand *pop = (inst->op == PIR_OP_LOAD)
                                            ? &inst->operands[0] : &inst->operands[1];
                    if (pop->kind == PIR_OPER_VAL) {
                        PirInstId piid = c->val_def_inst[pop->u.val];
                        if (piid != PIR_INVALID_ID) {
                            const PirInst *pi = &fn->insts.data[piid];
                            if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                                c->alloca_slot[piid] != UINT32_MAX) {
                                ptr_folded[piid]++;
                            } else if (pi->op == PIR_OP_PTR_ADD &&
                                       pi->operands[0].kind == PIR_OPER_VAL &&
                                       pi->operands[1].kind == PIR_OPER_IMM_INT) {
                                int32_t disp = (int32_t)pir_isel_eval_imm_u32(&pi->operands[1]);
                                if (xt_mem_disp_fits(disp, mw)) {
                                    ptr_folded[piid]++;
                                }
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

    free(ptr_folded);
}

static MVReg mat_op(XtISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, pir_isel_eval_imm_u32(op), loc);
            return r;
        }
        case PIR_OPER_IMM_FLOAT: {
            MVReg r = new_gp(c);
            emit_li(c, r, (uint32_t)(op->u.imm_float.bits & 0xFFFFFFFFu), loc);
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
        case PIR_OPER_INVOKE_EXN: {
            MVReg r = new_gp(c);
            emit_li(c, r, 0u, loc);
            return r;
        }
    }
    MVReg r = new_gp(c);
    emit_li(c, r, 0u, loc);
    return r;
}

static MVReg mat_ext(XtISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (w < 4u) {
        if (op->kind == PIR_OPER_IMM_INT) {
            uint32_t raw = pir_isel_eval_imm_u32(op);
            uint32_t ext = (w == 1u)
                           ? (is_signed ? (uint32_t)(int32_t)(int8_t)raw  : (uint32_t)(uint8_t)raw)
                           : (is_signed ? (uint32_t)(int32_t)(int16_t)raw : (uint32_t)(uint16_t)raw);
            MVReg r = new_gp(c);
            emit_li(c, r, ext, loc);
            return r;
        }
        if (!is_signed && xt_is_already_zext_subword(c, op, w)) {
            return mat_op(c, op, loc);
        }
        if (is_signed && xt_is_already_sext_subword(c, op, w)) {
            return mat_op(c, op, loc);
        }
    }
    MVReg raw = mat_op(c, op, loc);
    if (w >= 4u) return raw;
    MVReg ex = new_gp(c);
    emit_ext(c, ex, raw, w, is_signed, loc);
    return ex;
}

/* Branchless select: dst = (cond != 0) ? tv : fv */
static void emit_select(XtISelCtx *c, MVReg dst, MVReg cond, MVReg tv, MVReg fv, uint32_t loc) {
    MVReg nz = new_gp(c);
    emit(c, minst_make_2(MI_RV32_SNEZ, 4u, loc, mop_vreg_def(nz), mop_vreg_use(cond)));

    MVReg z = new_gp(c); emit_li(c, z, 0u, loc);
    MVReg mask = new_gp(c); emit_bin(c, MI_RV32_SUB, mask, z, nz, loc);
    MVReg diff = new_gp(c); emit_bin(c, MI_RV32_XOR, diff, tv, fv, loc);
    MVReg part = new_gp(c); emit_bin(c, MI_RV32_AND, part, diff, mask, loc);
    emit_bin(c, MI_RV32_XOR, dst, fv, part, loc);
}

static void emit_cmp_set(XtISelCtx *c, PirOpcode op, MVReg dst, MVReg a, MVReg b, uint32_t loc) {
    if (op == PIR_OP_CMP_EQ || op == PIR_OP_CMP_NE) {
        MVReg t = new_gp(c);
        emit_bin(c, MI_RV32_XOR, t, a, b, loc);
        emit(c, minst_make_2((op == PIR_OP_CMP_EQ) ? MI_RV32_SEQZ : MI_RV32_SNEZ, 4u, loc,
            mop_vreg_def(dst), mop_vreg_use(t)));
    } else if (op == PIR_OP_CMP_LT_S) {
        emit_bin(c, MI_RV32_SLT, dst, a, b, loc);
    } else if (op == PIR_OP_CMP_GT_S) {
        emit_bin(c, MI_RV32_SLT, dst, b, a, loc);
    } else if (op == PIR_OP_CMP_LE_S || op == PIR_OP_CMP_GE_S) {
        MVReg t = new_gp(c);
        emit_bin(c, MI_RV32_SLT, t, (op == PIR_OP_CMP_LE_S) ? b : a, (op == PIR_OP_CMP_LE_S) ? a : b, loc);
        emit(c, minst_make_2(MI_RV32_SEQZ, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t)));
    } else if (op == PIR_OP_CMP_LT_U) {
        emit_bin(c, MI_RV32_SLTU, dst, a, b, loc);
    } else if (op == PIR_OP_CMP_GT_U) {
        emit_bin(c, MI_RV32_SLTU, dst, b, a, loc);
    } else if (op == PIR_OP_CMP_LE_U || op == PIR_OP_CMP_GE_U) {
        MVReg t = new_gp(c);
        emit_bin(c, MI_RV32_SLTU, t, (op == PIR_OP_CMP_LE_U) ? b : a, (op == PIR_OP_CMP_LE_U) ? a : b, loc);
        emit(c, minst_make_2(MI_RV32_SEQZ, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t)));
    } else {
        emit_li(c, dst, 0u, loc);
    }
}

/* =========================================================================
 * Branch Argument Parallel Copies & Edge Splitting
 * ========================================================================= */

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((XtISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(XtISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

static uint32_t resolve_edge_target(XtISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                        c->val_vreg, bt, MI_RV32_J, loc, mat_op_cb, c);
}

/* =========================================================================
 * Xtensa Call0 ABI Argument Planner (6 GP regs a2..a7, 4B slots, 8B align)
 * ========================================================================= */

typedef struct {
    bool     in_reg;
    uint8_t  reg_idx; /* 0..5 -> a2..a7 */
    uint64_t stk_off;
} XtArgLoc;

static uint64_t xt_plan_args(uint32_t n, const uint32_t *aligns, const bool *force_stack,
                             XtArgLoc *out, uint32_t *out_gp_used) {
    uint32_t gp = 0u;
    uint64_t stk = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        uint32_t al = (aligns && aligns[i] >= 8u) ? 8u : 4u;
        bool fs = (force_stack && force_stack[i]);
        if (!fs && al >= 8u && gp < 6u && (gp & 1u) != 0u) gp++;
        if (!fs && gp < 6u) {
            out[i].in_reg  = true;
            out[i].reg_idx = (uint8_t)gp;
            out[i].stk_off = 0u;
            gp++;
        } else {
            gp = 6u;
            stk = pir_frame_align_up_u64(stk, al);
            out[i].in_reg  = false;
            out[i].reg_idx = 0u;
            out[i].stk_off = stk;
            stk += 4u;
        }
    }
    if (out_gp_used) *out_gp_used = gp;
    return stk;
}

static void isel_call(XtISelCtx *c, const PirInst *inst, uint32_t loc) {
    bool is_ind = (inst->op == PIR_OP_CALL_INDIRECT);
    c->mf->has_calls = true;

    MVReg ind_v = MVREG_NONE;
    if (is_ind) ind_v = mat_op(c, &inst->operands[0], loc);

    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    PirCabiRetInfo cabi_ret           = csig.cabi_ret;
    const PirParamDecl *callee_params = csig.params;
    uint32_t callee_param_count       = csig.param_count;

    uint32_t first_arg = 1u;
    MVReg multi_ret_buf = MVREG_NONE;
    if (cabi_ret.kind == PIR_CABI_RET_MULTI_REG && inst->operand_count >= 2u) {
        multi_ret_buf = mat_op(c, &inst->operands[1], loc);
        first_arg = 2u;
    }

    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;
    MVReg    *arg_v  = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    uint32_t *arg_al = nargs ? (uint32_t *)calloc(nargs, sizeof(uint32_t)) : NULL;
    bool     *arg_fs = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    XtArgLoc *locs   = nargs ? (XtArgLoc *)calloc(nargs, sizeof(XtArgLoc)) : NULL;
    if (nargs && (!arg_v || !arg_al || !arg_fs || !locs)) abort();

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        arg_v[i] = mat_op(c, aop, loc);
        uint8_t aw = xt_val_width(aop->type);
        uint32_t pi = (first_arg - 1u) + i;

        uint32_t al = aop->call_stack_align;
        if (al == 0u && callee_params && pi < callee_param_count) al = callee_params[pi].abi_stack_align;
        arg_al[i] = al;

        bool fs = aop->call_force_stack ||
                  (callee_params && pi < callee_param_count && callee_params[pi].abi_force_stack);
        arg_fs[i] = fs;

        if (aw < 4u) {
            bool sext = (callee_params && pi < callee_param_count &&
                         (callee_params[pi].attrs & PIR_PATTR_SIGNEXT) != 0u);
            MVReg wv = new_gp(c);
            emit_ext(c, wv, arg_v[i], aw, sext, loc);
            arg_v[i] = wv;
        }
    }

    uint64_t out_bytes = xt_plan_args(nargs, arg_al, arg_fs, locs, NULL);
    uint64_t out_aligned = pir_frame_align_up_u64(out_bytes, 16u);
    if (c->mf->has_alloca_dyn) {
        if (out_aligned > 0u) {
            emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 4u, loc, mop_imm((int64_t)out_aligned)));
        }
    } else if (out_aligned > c->mf->max_out_args_bytes) {
        c->mf->max_out_args_bytes = out_aligned;
    }

    for (uint32_t i = 0u; i < nargs; ++i) {
        if (!locs[i].in_reg) {
            emit(c, minst_make_2(MI_STORE_OUTARG, 4u, loc,
                mop_vreg_use(arg_v[i]), mop_imm((int64_t)locs[i].stk_off)));
        }
    }

    MPCopyEntry *ents = (MPCopyEntry *)calloc(nargs + 2u, sizeof(MPCopyEntry));
    if (!ents) abort();
    uint32_t nents = 0u;
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (locs[i].in_reg) {
            MVReg p = new_gp(c);
            c->mf->vregs.data[p].fixed_preg = XT_A(2u + locs[i].reg_idx);
            ents[nents].dst        = p;
            ents[nents].src_is_imm = false;
            ents[nents].src        = arg_v[i];
            ents[nents].rclass     = MREG_CLASS_GP;
            ents[nents].byte_size  = 4u;
            nents++;
        }
    }
    if (is_ind) {
        MVReg t = new_gp(c);
        c->mf->vregs.data[t].fixed_preg = XT_SCRATCH_GP0;
        ents[nents].dst        = t;
        ents[nents].src_is_imm = false;
        ents[nents].src        = ind_v;
        ents[nents].rclass     = MREG_CLASS_GP;
        ents[nents].byte_size  = 4u;
        nents++;
        ind_v = t;
    }
    if (nents > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, nents);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }
    free(ents);

    if (is_ind) {
        MInst ci = minst_make_1(MI_RV32_CALL_IND, 4u, loc, mop_vreg_use(ind_v));
        ci.is_call  = true;
        emit(c, ci);
    } else {
        MInst cl = minst_make_1(MI_RV32_CALL, 4u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        cl.is_call  = true;
        emit(c, cl);
    }

    if (cabi_ret.kind == PIR_CABI_RET_MULTI_REG && multi_ret_buf != MVREG_NONE) {
        uint32_t rc = cabi_ret.reg_count;
        if (rc > 4u) rc = 4u;
        MVReg rvs[4];
        for (uint32_t k = 0u; k < rc; ++k) {
            rvs[k] = new_gp(c);
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(rvs[k]), mop_preg_use(XT_A(2u + k))));
        }
        uint32_t total_sz = cabi_ret.agg_size ? (uint32_t)cabi_ret.agg_size : (rc * 4u);
        bool unaligned = (cabi_ret.agg_align > 0u && cabi_ret.agg_align < 4u);
        for (uint32_t k = 0u; k < rc; ++k) {
            uint32_t off0 = k * 4u;
            uint32_t chunk = (total_sz > off0) ? (total_sz - off0) : 0u;
            if (chunk > 4u) chunk = 4u;
            if (!unaligned && chunk == 4u) {
                MInst st = minst_make_3(MI_RV32_ST, 4u, loc,
                    mop_vreg_use(rvs[k]), mop_vreg_use(multi_ret_buf), mop_imm((int64_t)off0));
                emit(c, st);
            } else {
                for (uint32_t b = 0u; b < chunk; ++b) {
                    MVReg bk = rvs[k];
                    if (b > 0u) {
                        bk = new_gp(c);
                        emit_shi(c, MI_RV32_SRLI, bk, rvs[k], (int64_t)(b * 8u), loc);
                    }
                    emit(c, minst_make_3(MI_RV32_ST, 1u, loc,
                        mop_vreg_use(bk), mop_vreg_use(multi_ret_buf), mop_imm((int64_t)(off0 + b))));
                }
            }
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) {
            c->mf->vregs.data[dst].hint_preg = XT_A2;
        }
        emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_preg_use(XT_A2)));
    }

    if (c->mf->has_alloca_dyn && out_aligned > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 4u, loc, mop_imm((int64_t)out_aligned)));
    }

    free(arg_v); free(arg_al); free(arg_fs); free(locs);
}

/* =========================================================================
 * Trap, Overflow-Mul, & Div/Rem Helpers
 * ========================================================================= */

static void emit_trap_if_cmp(XtISelCtx *c, MCond cc, MVReg a, MVReg b, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    MOperand rb = (b == MVREG_NONE) ? mop_imm(0) : mop_vreg_use(b);
    emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
        mop_cond(cc), mop_vreg_use(a), rb, mop_block(trap_mb)));

    emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_RV32_UNIMP, 4u, loc));

    c->cur_mblk = cont_mb;
}

/* Compute high 32 bits of 32x32 -> 64 multiply using 16-bit splits (no muluh/mulsh required). */
static MVReg emit_mul_hi32(XtISelCtx *c, MVReg a, MVReg b, bool is_signed, uint32_t loc) {
    MVReg al = new_gp(c); emit_shi(c, MI_RV32_ANDI, al, a, 0xFFFF, loc);
    MVReg ah = new_gp(c); emit_shi(c, MI_RV32_SRLI, ah, a, 16, loc);
    MVReg bl = new_gp(c); emit_shi(c, MI_RV32_ANDI, bl, b, 0xFFFF, loc);
    MVReg bh = new_gp(c); emit_shi(c, MI_RV32_SRLI, bh, b, 16, loc);

    MVReg p0 = new_gp(c); emit_bin(c, MI_RV32_MUL, p0, al, bl, loc);
    MVReg p1 = new_gp(c); emit_bin(c, MI_RV32_MUL, p1, al, bh, loc);
    MVReg p2 = new_gp(c); emit_bin(c, MI_RV32_MUL, p2, ah, bl, loc);
    MVReg p3 = new_gp(c); emit_bin(c, MI_RV32_MUL, p3, ah, bh, loc);

    MVReg p0h = new_gp(c); emit_shi(c, MI_RV32_SRLI, p0h, p0, 16, loc);
    MVReg p1l = new_gp(c); emit_shi(c, MI_RV32_ANDI, p1l, p1, 0xFFFF, loc);
    MVReg p2l = new_gp(c); emit_shi(c, MI_RV32_ANDI, p2l, p2, 0xFFFF, loc);
    MVReg m0  = new_gp(c); emit_bin(c, MI_RV32_ADD,  m0,  p0h, p1l, loc);
    MVReg mid = new_gp(c); emit_bin(c, MI_RV32_ADD,  mid, m0,  p2l, loc);

    MVReg p1h  = new_gp(c); emit_shi(c, MI_RV32_SRLI, p1h,  p1,  16, loc);
    MVReg p2h  = new_gp(c); emit_shi(c, MI_RV32_SRLI, p2h,  p2,  16, loc);
    MVReg midh = new_gp(c); emit_shi(c, MI_RV32_SRLI, midh, mid, 16, loc);

    MVReg h0  = new_gp(c); emit_bin(c, MI_RV32_ADD, h0, p3, p1h, loc);
    MVReg h1  = new_gp(c); emit_bin(c, MI_RV32_ADD, h1, h0, p2h, loc);
    MVReg hiu = new_gp(c); emit_bin(c, MI_RV32_ADD, hiu, h1, midh, loc);

    if (!is_signed) return hiu;
    MVReg sa  = new_gp(c); emit_shi(c, MI_RV32_SRAI, sa, a, 31, loc);
    MVReg sb  = new_gp(c); emit_shi(c, MI_RV32_SRAI, sb, b, 31, loc);
    MVReg ca  = new_gp(c); emit_bin(c, MI_RV32_AND, ca, sa, b, loc);
    MVReg cb  = new_gp(c); emit_bin(c, MI_RV32_AND, cb, sb, a, loc);
    MVReg hs0 = new_gp(c); emit_bin(c, MI_RV32_SUB, hs0, hiu, ca, loc);
    MVReg his = new_gp(c); emit_bin(c, MI_RV32_SUB, his, hs0, cb, loc);
    return his;
}

static void isel_divrem(XtISelCtx *c, const PirInst *inst, uint32_t loc) {
    bool is_s   = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
    bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
    uint8_t w   = xt_val_width(inst->ty);
    MVReg dst   = c->val_vreg[inst->results[0]];
    MVReg a     = mat_ext(c, &inst->operands[0], w, is_s, loc);
    MVReg b     = mat_ext(c, &inst->operands[1], w, is_s, loc);

    emit_trap_if_cmp(c, MCOND_EQ, b, MVREG_NONE, loc);

    MVReg is_min_m1 = MVREG_NONE;
    MVReg call_b = b;
    if (is_s) {
        uint32_t min_v = (w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u;
        MVReg min_r = new_gp(c); emit_li(c, min_r, min_v, loc);
        MVReg m1_r  = new_gp(c); emit_li(c, m1_r, 0xFFFFFFFFu, loc);

        MVReg eq_min = new_gp(c); emit_cmp_set(c, PIR_OP_CMP_EQ, eq_min, a, min_r, loc);
        MVReg eq_m1  = new_gp(c); emit_cmp_set(c, PIR_OP_CMP_EQ, eq_m1, b, m1_r, loc);

        is_min_m1 = new_gp(c);
        emit_bin(c, MI_RV32_AND, is_min_m1, eq_min, eq_m1, loc);

        if (inst->flags & PIR_FLAG_WRAP) {
            MVReg one_r = new_gp(c); emit_li(c, one_r, 1u, loc);
            call_b = new_gp(c);
            emit_select(c, call_b, is_min_m1, one_r, b, loc);
        } else {
            emit_trap_if_cmp(c, MCOND_NE, is_min_m1, MVREG_NONE, loc);
        }
    }

    MVReg raw = (is_s && (inst->flags & PIR_FLAG_WRAP)) ? new_gp(c) : dst;
    MOpcode dop = is_rem ? (is_s ? MI_RV32_REM : MI_RV32_REMU)
                         : (is_s ? MI_RV32_DIV : MI_RV32_DIVU);
    emit_bin(c, dop, raw, a, call_b, loc);

    if (is_s && (inst->flags & PIR_FLAG_WRAP) && is_min_m1 != MVREG_NONE) {
        uint32_t wv_imm = is_rem ? 0u : ((w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u);
        MVReg wv = new_gp(c); emit_li(c, wv, wv_imm, loc);
        emit_select(c, dst, is_min_m1, wv, raw, loc);
    }
}

/* =========================================================================
 * Main Instruction Selection
 * ========================================================================= */

static void isel_inst(XtISelCtx *c, PirInstId iid, const PirInst *inst) {
    if (c->inst_fused && c->inst_fused[iid]) return;
    uint32_t loc = inst->loc_idx;

    switch (inst->op) {
        case PIR_OP_CONST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->operands[0].kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            } else {
                emit_li(c, dst, pir_isel_eval_imm_u32(&inst->operands[0]), loc);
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
            emit(c, minst_make_3(MI_FRAME_ADDR, 4u, loc,
                mop_vreg_def(dst), mop_slot(c->alloca_slot[iid]), mop_imm(0)));
            return;
        }

        case PIR_OP_ALLOCA_DYN: {
            c->mf->has_alloca_dyn = true;
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg sz  = mat_op(c, &inst->operands[0], loc);
            uint32_t al = (inst->align > 16u) ? inst->align : 16u;
            if ((al & (al - 1u)) != 0u) al = 16u;

            MVReg adj = new_gp(c);
            emit_shi(c, MI_RV32_ADDI, adj, sz, (int64_t)(al - 1u), loc);

            MVReg mk = new_gp(c); emit_li(c, mk, (uint32_t)(0u - al), loc);
            MVReg rsz = new_gp(c); emit_bin(c, MI_RV32_AND, rsz, adj, mk, loc);

            MVReg cur_sp = new_gp(c);
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(cur_sp), mop_preg_use(XT_SP)));

            MVReg nsp = new_gp(c);
            emit_bin(c, MI_RV32_SUB, nsp, cur_sp, rsz, loc);
            if (al > 16u) {
                MVReg asp = new_gp(c);
                emit_bin(c, MI_RV32_AND, asp, nsp, mk, loc);
                nsp = asp;
            }
            emit(c, minst_make_2(MI_RV32_MOV_SP, 4u, loc, mop_preg_def(XT_SP), mop_vreg_use(nsp)));
            emit_copy(c, dst, nsp, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_preg_use(XT_SP)));
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg s = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_RV32_MOV_SP, 4u, loc, mop_preg_def(XT_SP), mop_vreg_use(s)));
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 4u, loc, mop_vreg_use(ap)));
            return;
        }

        case PIR_OP_VA_END:
            return;

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int32_t off = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (off == 0) emit_copy(c, dst, base, loc);
                else          emit_shi(c, MI_RV32_ADDI, dst, base, off, loc);
            } else {
                MVReg idx = mat_op(c, &inst->operands[1], loc);
                emit_bin(c, MI_RV32_ADD, dst, base, idx, loc);
            }
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = xt_val_width(inst->ty);
            if (inst->align > 0u && inst->align < w && w > 1u) {
                MVReg ptr = mat_op(c, &inst->operands[0], loc);
                MVReg acc = new_gp(c);
                MInst l0 = minst_make_3(MI_RV32_LD, 1u, loc, mop_vreg_def(acc), mop_vreg_use(ptr), mop_imm(0));
                l0.is_signed = false;
                emit(c, l0);
                for (uint8_t k = 1u; k < w; ++k) {
                    MVReg bk = new_gp(c);
                    MInst lk = minst_make_3(MI_RV32_LD, 1u, loc,
                        mop_vreg_def(bk), mop_vreg_use(ptr), mop_imm((int64_t)k));
                    lk.is_signed = false;
                    emit(c, lk);

                    MVReg sh = new_gp(c);
                    emit_shi(c, MI_RV32_SLLI, sh, bk, (int64_t)(k * 8u), loc);

                    MVReg nxt = (k + 1u == w) ? dst : new_gp(c);
                    emit_bin(c, MI_RV32_OR, nxt, acc, sh, loc);
                    acc = nxt;
                }
            } else {
                bool is_s = (c->load_signed_ext && c->load_signed_ext[iid] != 0u);
                uint32_t slot = UINT32_MAX;
                const PirOperand *base_op = &inst->operands[0];
                int64_t disp = 0;
                xt_resolve_mem_addr(c, &inst->operands[0], w, &slot, &base_op, &disp);
                if (slot != UINT32_MAX) {
                    MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                        mop_vreg_def(dst), mop_slot(slot), mop_imm(disp));
                    ld.is_signed = is_s;
                    emit(c, ld);
                    return;
                }
                MVReg ptr = mat_op(c, base_op, loc);
                MInst ld = minst_make_3(MI_RV32_LD, w, loc,
                    mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(disp));
                ld.is_signed = is_s;
                emit(c, ld);
            }
            return;
        }

        case PIR_OP_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            uint8_t w = xt_val_width(inst->ty);
            if (inst->align > 0u && inst->align < w && w > 1u) {
                MVReg ptr = mat_op(c, &inst->operands[1], loc);
                for (uint8_t k = 0u; k < w; ++k) {
                    MVReg bk = val;
                    if (k > 0u) {
                        bk = new_gp(c);
                        emit_shi(c, MI_RV32_SRLI, bk, val, (int64_t)(k * 8u), loc);
                    }
                    emit(c, minst_make_3(MI_RV32_ST, 1u, loc,
                        mop_vreg_use(bk), mop_vreg_use(ptr), mop_imm((int64_t)k)));
                }
            } else {
                uint32_t slot = UINT32_MAX;
                const PirOperand *base_op = &inst->operands[1];
                int64_t disp = 0;
                xt_resolve_mem_addr(c, &inst->operands[1], w, &slot, &base_op, &disp);
                if (slot != UINT32_MAX) {
                    emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                        mop_vreg_use(val), mop_slot(slot), mop_imm(disp)));
                    return;
                }
                MVReg ptr = mat_op(c, base_op, loc);
                emit(c, minst_make_3(MI_RV32_ST, w, loc,
                    mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(disp)));
            }
            return;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = xt_val_width(inst->ty);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;
            bool is_add = (inst->op == PIR_OP_ADD);

            if (!trap_s && !trap_u) {
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    MVReg lhs = mat_op(c, &inst->operands[0], loc);
                    int32_t imm = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                    int32_t adj = is_add ? imm : (int32_t)(0u - (uint32_t)imm);
                    if (adj == 0) emit_copy(c, dst, lhs, loc);
                    else          emit_shi(c, MI_RV32_ADDI, dst, lhs, (int64_t)adj, loc);
                    return;
                }
                if (is_add && inst->operands[0].kind == PIR_OPER_IMM_INT) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    int32_t imm = (int32_t)pir_isel_eval_imm_u32(&inst->operands[0]);
                    if (imm == 0) emit_copy(c, dst, rhs, loc);
                    else          emit_shi(c, MI_RV32_ADDI, dst, rhs, (int64_t)imm, loc);
                    return;
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                emit_bin(c, is_add ? MI_RV32_ADD : MI_RV32_SUB, dst, lhs, rhs, loc);
                return;
            }

            MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
            MVReg raw = new_gp(c);
            emit_bin(c, is_add ? MI_RV32_ADD : MI_RV32_SUB, raw, lhs, rhs, loc);
            if (w < 4u) {
                MVReg ext_r = new_gp(c);
                emit_ext(c, ext_r, raw, w, trap_s, loc);
                emit_trap_if_cmp(c, MCOND_NE, raw, ext_r, loc);
            } else if (trap_u) {
                emit_trap_if_cmp(c, MCOND_CC, is_add ? raw : lhs, is_add ? lhs : rhs, loc);
            } else {
                MVReg x1 = new_gp(c), x2 = new_gp(c), ov = new_gp(c);
                emit_bin(c, MI_RV32_XOR, x1, is_add ? raw : lhs, is_add ? lhs : rhs, loc);
                emit_bin(c, MI_RV32_XOR, x2, raw, is_add ? rhs : lhs, loc);
                emit_bin(c, MI_RV32_AND, ov, x1, x2, loc);
                emit_trap_if_cmp(c, MCOND_LT, ov, MVREG_NONE, loc);
            }
            emit_copy(c, dst, raw, loc);
            return;
        }

        case PIR_OP_MUL: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = xt_val_width(inst->ty);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                emit_bin(c, MI_RV32_MUL, dst, lhs, rhs, loc);
                return;
            }
            MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
            MVReg lo  = new_gp(c);
            emit_bin(c, MI_RV32_MUL, lo, lhs, rhs, loc);
            if (w < 4u) {
                MVReg ext_r = new_gp(c);
                emit_ext(c, ext_r, lo, w, trap_s, loc);
                emit_trap_if_cmp(c, MCOND_NE, lo, ext_r, loc);
            } else {
                MVReg hi = emit_mul_hi32(c, lhs, rhs, trap_s, loc);
                if (trap_u) {
                    emit_trap_if_cmp(c, MCOND_NE, hi, MVREG_NONE, loc);
                } else {
                    MVReg sgn = new_gp(c);
                    emit_shi(c, MI_RV32_SRAI, sgn, lo, 31, loc);
                    emit_trap_if_cmp(c, MCOND_NE, hi, sgn, loc);
                }
            }
            emit_copy(c, dst, lo, loc);
            return;
        }

        case PIR_OP_DIV_S:
        case PIR_OP_DIV_U:
        case PIR_OP_REM_S:
        case PIR_OP_REM_U:
            isel_divrem(c, inst, loc);
            return;

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            if (inst->op == PIR_OP_AND) {
                const PirOperand *imm_op = NULL;
                const PirOperand *reg_op = NULL;
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    reg_op = &inst->operands[0]; imm_op = &inst->operands[1];
                } else if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                    reg_op = &inst->operands[1]; imm_op = &inst->operands[0];
                }
                if (imm_op) {
                    uint32_t mask = pir_isel_eval_imm_u32(imm_op);
                    if (mask == 0u) {
                        emit_li(c, dst, 0u, loc);
                        return;
                    }
                    if (mask == 0xFFFFFFFFu) {
                        MVReg src = mat_op(c, reg_op, loc);
                        emit_copy(c, dst, src, loc);
                        return;
                    }
                    if (xt_is_extui_mask(mask)) {
                        MVReg src = mat_op(c, reg_op, loc);
                        emit_shi(c, MI_RV32_ANDI, dst, src, (int64_t)(uint64_t)mask, loc);
                        return;
                    }
                }
            }
            MVReg a = mat_op(c, &inst->operands[0], loc);
            MVReg b = mat_op(c, &inst->operands[1], loc);
            MOpcode mop = (inst->op == PIR_OP_AND) ? MI_RV32_AND
                        : (inst->op == PIR_OP_OR)  ? MI_RV32_OR : MI_RV32_XOR;
            emit_bin(c, mop, dst, a, b, loc);
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = xt_val_width(inst->ty);
            uint32_t bits = (uint32_t)w * 8u;
            bool is_sar = (inst->op == PIR_OP_SAR);
            bool is_shr = (inst->op == PIR_OP_SHR || is_sar);
            MVReg lhs = is_shr ? mat_ext(c, &inst->operands[0], w, is_sar, loc)
                               : mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t sh = pir_isel_eval_imm_u32(&inst->operands[1]);
                if (inst->flags & PIR_FLAG_TRAP) {
                    if (sh >= bits) { emit(c, minst_make(MI_RV32_UNIMP, 4u, loc)); return; }
                } else {
                    sh &= (bits - 1u);
                }
                if (sh == 0u) { emit_copy(c, dst, lhs, loc); return; }
                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLLI
                            : is_sar ? MI_RV32_SRAI : MI_RV32_SRLI;
                emit_shi(c, mop, dst, lhs, (int64_t)sh, loc);
            } else {
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                if (inst->flags & PIR_FLAG_TRAP) {
                    MVReg lim = new_gp(c); emit_li(c, lim, bits, loc);
                    emit_trap_if_cmp(c, MCOND_CS, rhs, lim, loc);
                }
                MVReg shv = rhs;
                if (bits < 32u) {
                    shv = new_gp(c);
                    emit_shi(c, MI_RV32_ANDI, shv, rhs, (int64_t)(bits - 1u), loc);
                }
                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_RV32_SLL
                            : is_sar ? MI_RV32_SRA : MI_RV32_SRL;
                emit_bin(c, mop, dst, lhs, shv, loc);
            }
            return;
        }

        case PIR_OP_TRUNC:
        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST:
        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, loc);
            return;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = xt_val_width(inst->operands[0].type);
            bool is_sext = (inst->op == PIR_OP_SEXT);
            if (sw < 4u &&
                ((!is_sext && xt_is_already_zext_subword(c, &inst->operands[0], sw)) ||
                 (is_sext && xt_is_already_sext_subword(c, &inst->operands[0], sw)))) {
                MVReg src = mat_op(c, &inst->operands[0], loc);
                emit_copy(c, dst, src, loc);
                return;
            }
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_ext(c, dst, src, sw, is_sext, loc);
            return;
        }

        case PIR_OP_CMP_EQ:
        case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S:
        case PIR_OP_CMP_LE_S:
        case PIR_OP_CMP_GT_S:
        case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U:
        case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_U:
        case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = xt_val_width(inst->ty);
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            if (inst->op == PIR_OP_CMP_EQ || inst->op == PIR_OP_CMP_NE) {
                MOpcode zop = (inst->op == PIR_OP_CMP_EQ) ? MI_RV32_SEQZ : MI_RV32_SNEZ;
                if (xt_op_is_zero_for_w(&inst->operands[1], w)) {
                    MVReg a = mat_ext(c, &inst->operands[0], w, false, loc);
                    emit(c, minst_make_2(zop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(a)));
                    return;
                }
                if (xt_op_is_zero_for_w(&inst->operands[0], w)) {
                    MVReg b = mat_ext(c, &inst->operands[1], w, false, loc);
                    emit(c, minst_make_2(zop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(b)));
                    return;
                }
            }
            MVReg a = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg b = mat_ext(c, &inst->operands[1], w, is_s, loc);
            emit_cmp_set(c, inst->op, dst, a, b, loc);
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            emit_select(c, dst, cond, tv, fv, loc);
            return;
        }

        case PIR_OP_FENCE:
            emit(c, minst_make(MI_RV32_FENCE, 4u, loc));
            return;

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MInst ld = minst_make_3(MI_RV32_LD, xt_val_width(inst->ty), loc,
                mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
            ld.is_signed = false;
            emit(c, ld);
            emit(c, minst_make(MI_RV32_FENCE, 4u, loc));
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make(MI_RV32_FENCE, 4u, loc));
            emit(c, minst_make_3(MI_RV32_ST, xt_val_width(inst->ty), loc,
                mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
            emit(c, minst_make(MI_RV32_FENCE, 4u, loc));
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            MInst ar = minst_make_3(MI_RV32_ATOMIC_RMW, xt_val_width(inst->ty), loc,
                mop_vreg_def_ec(dst), mop_vreg_use(ptr), mop_vreg_use(val));
            ar.aux_id   = (uint32_t)inst->rmw_op;
            emit(c, ar);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg d_old = c->val_vreg[inst->results[0]];
            MVReg d_ok  = c->val_vreg[inst->results[1]];
            uint8_t w = xt_val_width(inst->ty);
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg exp = mat_ext(c, &inst->operands[1], w, false, loc);
            MVReg des = mat_op(c, &inst->operands[2], loc);

            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = XT_A2;
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = XT_A3;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = XT_A4;
            MVReg p_exp = new_gp(c); c->mf->vregs.data[p_exp].fixed_preg = XT_A5;
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = XT_A6;
            MPCopyEntry ents[3];
            ents[0].dst = p_ptr; ents[0].src_is_imm = false; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
            ents[1].dst = p_exp; ents[1].src_is_imm = false; ents[1].src = exp; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
            ents[2].dst = p_des; ents[2].src_is_imm = false; ents[2].src = des; ents[2].rclass = MREG_CLASS_GP; ents[2].byte_size = 4u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 3u);
            MInst pc = minst_make(MI_PCOPY, 4u, loc); pc.aux_id = pid; emit(c, pc);

            MInst ac = minst_make(MI_RV32_ATOMIC_CAS, w, loc);
            ac.op_count = 5u;
            ac.ops[0] = mop_vreg_def_ec(p_old);
            ac.ops[1] = mop_vreg_def_ec(p_ok);
            ac.ops[2] = mop_vreg_use(p_ptr);
            ac.ops[3] = mop_vreg_use(p_exp);
            ac.ops[4] = mop_vreg_use(p_des);
            emit(c, ac);
            emit_copy(c, d_old, p_old, loc);
            emit_copy(c, d_ok,  p_ok,  loc);
            return;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            isel_call(c, inst, loc);
            return;

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(dst_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            return;
        }

        case PIR_OP_BR: {
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);

            if (c->is_fusion_root && c->is_fusion_root[iid] && inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                uint8_t cw = xt_val_width(cmp->ty);
                bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                             cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                bool lhs_zero = xt_op_is_zero_for_w(&cmp->operands[0], cw);
                bool rhs_zero = xt_op_is_zero_for_w(&cmp->operands[1], cw);
                MOperand lo, ro;
                if (rhs_zero) {
                    lo = mop_vreg_use(mat_ext(c, &cmp->operands[0], cw, is_s, loc));
                    ro = mop_imm(0);
                } else if (lhs_zero) {
                    lo = mop_imm(0);
                    ro = mop_vreg_use(mat_ext(c, &cmp->operands[1], cw, is_s, loc));
                } else {
                    lo = mop_vreg_use(mat_ext(c, &cmp->operands[0], cw, is_s, loc));
                    ro = mop_vreg_use(mat_ext(c, &cmp->operands[1], cw, is_s, loc));
                }
                emit(c, minst_make_4(MI_RV32_BCC, 4u, loc, mop_cond(cc), lo, ro, mop_block(t_mb)));
                emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                return;
            }

            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                mop_cond(MCOND_NE), mop_vreg_use(cond), mop_imm(0), mop_block(t_mb)));

            emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(f_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            return;
        }

        case PIR_OP_SWITCH: {
            uint8_t w = xt_val_width(inst->ty);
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
                    emit_shi(c, MI_RV32_ADDI, idx, val, -plan.min_val, loc);
                }
                emit(c, minst_make_2(MI_RV32_SWITCH_TBL, 4u, loc, mop_vreg_use(idx), mop_jtable(jtid)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                const MJTable *jt = &c->mf->jtables.data[jtid];
                for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                    if (jt->targets[s] != def_mb) mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[s]);
                }
            } else {
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint32_t cv = (uint32_t)pir_isel_switch_case_s64(&inst->switch_cases[k], inst->ty);
                    uint32_t tgt = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    if (cv == 0u) {
                        emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                            mop_cond(MCOND_EQ), mop_vreg_use(val), mop_imm(0), mop_block(tgt)));
                    } else {
                        MVReg kv = new_gp(c); emit_li(c, kv, cv, loc);
                        emit(c, minst_make_4(MI_RV32_BCC, 4u, loc,
                            mop_cond(MCOND_EQ), mop_vreg_use(val), mop_vreg_use(kv), mop_block(tgt)));
                    }
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt);
                }
                emit(c, minst_make_1(MI_RV32_J, 4u, loc, mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            return;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_vreg != MVREG_NONE) {
                uint32_t rc = c->fn->cabi_ret.reg_count;
                if (rc > 4u) rc = 4u;
                MVReg gvs[4];
                for (uint32_t k = 0u; k < rc; ++k) {
                    gvs[k] = new_gp(c);
                    emit(c, minst_make_3(MI_RV32_LD, 4u, loc,
                        mop_vreg_def(gvs[k]), mop_vreg_use(c->multi_ret_vreg), mop_imm((int64_t)(k * 4u))));
                }
                for (uint32_t k = 0u; k < rc; ++k) {
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(XT_A(2u + k)), mop_vreg_use(gvs[k])));
                }
            } else if (inst->operand_count >= 1u) {
                uint8_t rw = xt_val_width(c->fn->ret_type);
                bool sext = (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u;
                MVReg rv = mat_ext(c, &inst->operands[0], rw, sext, loc);
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(XT_A2), mop_vreg_use(rv)));
            }
            emit(c, minst_make(MI_RV32_RET, 4u, loc));
            return;
        }

        case PIR_OP_ASSUME:
        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            emit(c, minst_make(MI_RV32_UNIMP, 4u, loc));
            return;

        case PIR_OP_MUL_WIDE_U: case PIR_OP_MUL_WIDE_S:
        case PIR_OP_CLZ: case PIR_OP_CTZ: case PIR_OP_BSWAP: case PIR_OP_POPCNT:
        case PIR_OP_FADD: case PIR_OP_FSUB: case PIR_OP_FMUL: case PIR_OP_FDIV: case PIR_OP_FNEG:
        case PIR_OP_FPEXT: case PIR_OP_FPTRUNC:
        case PIR_OP_SITOFP: case PIR_OP_UITOFP: case PIR_OP_FPTOSI: case PIR_OP_FPTOUI:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
        case PIR_OP_ADD_OVF_S: case PIR_OP_ADD_OVF_U:
        case PIR_OP_SUB_OVF_S: case PIR_OP_SUB_OVF_U:
        case PIR_OP_MUL_OVF_S: case PIR_OP_MUL_OVF_U:
        case PIR_OP_ADD_CARRY: case PIR_OP_SUB_BORROW:
        case PIR_OP_SPLAT: case PIR_OP_EXTRACT: case PIR_OP_INSERT: case PIR_OP_SHUFFLE:
        case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FABS: case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FSQRT: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_VA_COPY: case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "Xtensa ISel: unsupported LIR opcode %u", (unsigned)inst->op);
            c->ok = false;
            return;
    }
}

static void xtensa_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    (void)ty;
    *out_rc    = MREG_CLASS_GP;
    *out_bytes = 4u;
}

bool pir_xtensa_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                          const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);

    XtISelCtx c;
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
    pir_isel_init_func_maps(out_mf, fn, xtensa_vreg_spec, true, PIR_ISEL_ALLOCA_BY_INST, 4u, &maps);
    c.val_vreg    = maps.val_vreg;
    c.alloca_slot = maps.alloca_slot;
    c.blk_map     = maps.blk_map;
    xt_analyze_fusion(&c);

    if (nb > 0u) {
        c.cur_mblk = c.blk_map[0];
        uint32_t start_p = 0u;
        if (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && fn->param_count > 0u) {
            uint64_t rsz = fn->cabi_ret.agg_size ? pir_frame_align_up_u64(fn->cabi_ret.agg_size, 4u) : 16u;
            uint32_t ral = fn->cabi_ret.agg_align >= 4u ? fn->cabi_ret.agg_align : 4u;
            uint32_t slot = mfunc_add_slot(out_mf, rsz, ral, false);
            c.multi_ret_vreg = c.val_vreg[fn->params[0].val_id];
            emit(&c, minst_make_3(MI_FRAME_ADDR, 4u, 0u,
                mop_vreg_def(c.multi_ret_vreg), mop_slot(slot), mop_imm(0)));
            start_p = 1u;
        }

        uint32_t np = (fn->param_count > start_p) ? (fn->param_count - start_p) : 0u;
        uint32_t *p_al = np ? (uint32_t *)calloc(np, sizeof(uint32_t)) : NULL;
        bool     *p_fs = np ? (bool *)calloc(np, sizeof(bool)) : NULL;
        XtArgLoc *ploc = np ? (XtArgLoc *)calloc(np, sizeof(XtArgLoc)) : NULL;
        if (np && (!p_al || !p_fs || !ploc)) abort();

        for (uint32_t i = 0u; i < np; ++i) {
            const PirParamDecl *pd = &fn->params[start_p + i];
            p_al[i] = pd->abi_stack_align;
            p_fs[i] = pd->abi_force_stack;
        }
        uint32_t gp_used = 0u;
        uint64_t fixed_stk = xt_plan_args(np, p_al, p_fs, ploc, &gp_used);
        out_mf->is_variadic          = fn->is_variadic;
        out_mf->va_fixed_gp          = gp_used;
        out_mf->va_fixed_stack_bytes = (uint32_t)fixed_stk;

        for (uint32_t i = 0u; i < np; ++i) {
            PirValueId pvid = fn->params[start_p + i].val_id;
            if (pvid == PIR_INVALID_ID) continue;
            MVReg dst = c.val_vreg[pvid];
            if (ploc[i].in_reg) {
                MPReg src_p = XT_A(2u + ploc[i].reg_idx);
                out_mf->vregs.data[dst].hint_preg = src_p;
                emit(&c, minst_make_2(MI_COPY, 4u, 0u,
                    mop_vreg_def(dst), mop_preg_use(src_p)));
            } else {
                emit(&c, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                    mop_vreg_def(dst), mop_imm((int64_t)ploc[i].stk_off)));
            }
        }
        free(p_al); free(p_fs); free(ploc);
    }

    for (uint32_t i = 0u; i < maps.blk_order_len && c.ok; ++i) {
        uint32_t pb = maps.blk_order[i];
        c.cur_mblk = c.blk_map[pb];
        const PirBlock *blk = &fn->blocks.data[pb];
        for (uint32_t j = 0u; j < blk->insts.len && c.ok; ++j) {
            PirInstId iid = blk->insts.data[j];
            isel_inst(&c, iid, &fn->insts.data[iid]);
        }
    }

    free(c.val_def_inst);
    free(c.val_def_blk);
    free(c.val_uses);
    free(c.inst_fused);
    free(c.is_fusion_root);
    free(c.load_signed_ext);
    pir_isel_free_func_maps(&maps);
    return c.ok;
}
