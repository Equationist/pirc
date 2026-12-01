/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * ARM Thumb-2 (ARMv7E-M, Cortex-M7 FPv5-D16 / Cortex-M3/M4) Instruction Selection (LIR -> MIR).
 *
 * All LIR values after i64 (+ optional soft-float) legalization are i8, i16, i32, ptr, f32, or f64.
 * GP vregs hold 32-bit values in r0..r12; FP vregs hold f32 (low lane s(2*k)) or f64 in d0..d15.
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
    uint8_t   *load_signed_ext;
} T2ISelCtx;

static uint8_t t2_val_width(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  return 1u;
            case PIR_SCALAR_I16: return 2u;
            case PIR_SCALAR_F64: return 8u;
            case PIR_SCALAR_I32: case PIR_SCALAR_F32: case PIR_SCALAR_PTR:
            case PIR_SCALAR_VOID: case PIR_SCALAR_I64: case PIR_SCALAR_I128:
            case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST:
                return 4u;
        }
    }
    return 4u;
}

static void emit(T2ISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(T2ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 4u);
}

static MVReg new_fp(T2ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes);
}

static void emit_li(T2ISelCtx *c, MVReg dst, uint32_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_LI, 4u, loc, mop_vreg_def(dst), mop_imm((int64_t)(int32_t)val)));
}

static void emit_copy(T2ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_ext(T2ISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
    if (from_w >= 4u) {
        emit_copy(c, dst, src, 4u, loc);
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

static void emit_sym_addr(T2ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
    bool is_func = false, is_tls = false;
    lookup_symbol_meta(c->mod, name, &is_func, &is_tls);
    emit(c, minst_make_2(MI_T2_SYM_ADDR, 4u, loc,
        mop_vreg_def(dst), mop_sym(name, is_func ? 0 : offset, is_func, is_tls, false)));
    if (is_func && offset != 0) {
        MVReg t = new_gp(c);
        emit_copy(c, t, dst, 4u, loc);
        emit(c, minst_make_3(MI_T2_ADDI, 4u, loc, mop_vreg_def(dst), mop_vreg_use(t), mop_imm(offset)));
    }
}

static void emit_load_imm_fp(T2ISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_LOAD_IMM_FP, w, loc, mop_vreg_def(dst), mop_imm((int64_t)bits)));
}

static MVReg mat_op(T2ISelCtx *c, const PirOperand *op, uint32_t loc) {
    switch (op->kind) {
        case PIR_OPER_VAL:
            return c->val_vreg[op->u.val];
        case PIR_OPER_IMM_INT: {
            MVReg r = new_gp(c);
            emit_li(c, r, pir_isel_eval_imm_u32(op), loc);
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

static bool t2_op_is_zero_int(const PirOperand *op) {
    return op->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op) == 0u;
}

static bool t2_is_already_zext_subword(const T2ISelCtx *c, const PirOperand *op, uint8_t w) {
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
            return !pir_isel_is_fp_type(d->ty) && t2_val_width(d->ty) <= w && !c->load_signed_ext[diid];
        case PIR_OP_ATOMIC_LOAD:
            return t2_val_width(d->ty) <= w;
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            return true;
        case PIR_OP_ZEXT:
            return t2_val_width(d->operands[0].type) <= w;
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

static MVReg mat_ext(T2ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (w < 4u && op->kind == PIR_OPER_IMM_INT) {
        uint32_t raw = pir_isel_eval_imm_u32(op);
        uint32_t v = (w == 1u) ? (is_signed ? (uint32_t)(int32_t)(int8_t)raw : (raw & 0xFFu))
                               : (is_signed ? (uint32_t)(int32_t)(int16_t)raw : (raw & 0xFFFFu));
        MVReg r = new_gp(c);
        emit_li(c, r, v, loc);
        return r;
    }
    if (w < 4u && !is_signed && t2_is_already_zext_subword(c, op, w)) {
        return mat_op(c, op, loc);
    }
    if (w < 4u && is_signed && op->kind == PIR_OPER_VAL && c->val_def_inst) {
        PirInstId diid = c->val_def_inst[op->u.val];
        if (diid != PIR_INVALID_ID && c->fn->insts.data[diid].op == PIR_OP_LOAD &&
            c->load_signed_ext[diid] && t2_val_width(c->fn->insts.data[diid].ty) == w) {
            return mat_op(c, op, loc);
        }
    }
    MVReg v = mat_op(c, op, loc);
    if (w >= 4u) return v;
    MVReg e = new_gp(c);
    emit_ext(c, e, v, w, is_signed, loc);
    return e;
}

static bool t2_imm_disp_fits(const T2ISelCtx *c, bool is_fp, uint8_t w, bool is_signed, int64_t disp) {
    if (is_fp) {
        return disp >= -1020 && disp <= 1020 && (disp & 3) == 0;
    }
    if (c->target->arch == PIR_ARCH_THUMB1) {
        if (disp < 0) return false;
        if (w == 4u) return disp <= 124 && (disp & 3) == 0;
        if (w == 2u) return disp <= 62  && (disp & 1) == 0;
        return disp <= 31;
    }
    if (c->target->arch == PIR_ARCH_ARM32) {
        int64_t lim = (w == 2u || (w == 1u && is_signed)) ? 255 : 4095;
        return disp >= -lim && disp <= lim;
    }
    return disp >= -255 && disp <= 4095;
}

static bool t2_idx_shift_allowed(const T2ISelCtx *c, uint8_t w, bool is_signed, uint32_t sh) {
    if (sh > 3u) return false;
    if (c->target->arch == PIR_ARCH_THUMB1) return sh == 0u;
    if (c->target->arch == PIR_ARCH_ARM32 && sh > 0u) {
        /* ARM32 ldrh/ldrsh/ldrsb/strh do not support shifted register index. */
        if (w == 2u || (w == 1u && is_signed)) return false;
    }
    return true;
}

static bool t2_try_match_idx_ptr_add(const T2ISelCtx *c, PirInstId paiid, uint8_t w, bool is_signed,
                                     const PirOperand **out_base, const PirOperand **out_idx,
                                     uint32_t *out_sh, PirInstId *out_shl_iid) {
    const PirInst *pa = &c->fn->insts.data[paiid];
    if (pa->op != PIR_OP_PTR_ADD || pa->operands[0].kind != PIR_OPER_VAL ||
        pa->operands[1].kind != PIR_OPER_VAL) {
        return false;
    }
    *out_base    = &pa->operands[0];
    *out_idx     = &pa->operands[1];
    *out_sh      = 0u;
    *out_shl_iid = PIR_INVALID_ID;
    PirValueId iv = pa->operands[1].u.val;
    PirInstId siid = c->val_def_inst[iv];
    if (siid != PIR_INVALID_ID && c->fn->insts.data[siid].op == PIR_OP_SHL &&
        c->fn->insts.data[siid].operands[0].kind == PIR_OPER_VAL &&
        c->fn->insts.data[siid].operands[1].kind == PIR_OPER_IMM_INT &&
        t2_val_width(c->fn->insts.data[siid].ty) == 4u &&
        !(c->fn->insts.data[siid].flags & PIR_FLAG_TRAP)) {
        uint32_t sh = pir_isel_eval_imm_u32(&c->fn->insts.data[siid].operands[1]) & 31u;
        if (sh >= 1u && sh <= 3u && t2_idx_shift_allowed(c, w, is_signed, sh)) {
            *out_idx     = &c->fn->insts.data[siid].operands[0];
            *out_sh      = sh;
            *out_shl_iid = siid;
            return true;
        }
    }
    return t2_idx_shift_allowed(c, w, is_signed, 0u);
}

static uint32_t t2_count_distinct_gp_uses(const PirOperand *ops, uint32_t n) {
    PirValueId seen[4];
    uint32_t nseen = 0u;
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind != PIR_OPER_VAL) {
            /* A non-imm operand like sym or materialised imm creates a fresh vreg. */
            if (ops[i].kind != PIR_OPER_IMM_INT) nseen++;
            else nseen++;
            continue;
        }
        bool dup = false;
        for (uint32_t j = 0u; j < nseen && j < 4u; ++j) {
            if (seen[j] == ops[i].u.val) { dup = true; break; }
        }
        if (!dup) {
            if (nseen < 4u) seen[nseen] = ops[i].u.val;
            nseen++;
        }
    }
    return nseen;
}

static bool t2_can_fuse_cmp_select(const T2ISelCtx *c, const PirInst *sel, const PirInst *cmp) {
    if (pir_isel_is_fp_type(sel->ty)) return false;
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U) return false;
    /* Distinct GP vregs used by MI_T2_CMP_SELECT MUST be <= 3 (DESC_THUMB2 has 3 GP scratches). */
    bool rhs_imm = (cmp->operands[1].kind == PIR_OPER_IMM_INT);
    PirOperand ops[4];
    uint32_t n = 0u;
    ops[n++] = cmp->operands[0];
    if (!rhs_imm) ops[n++] = cmp->operands[1];
    ops[n++] = sel->operands[1];
    ops[n++] = sel->operands[2];
    /* If sub-word cmp needs extension into a fresh vreg, conservatively add 1. */
    uint8_t cw = t2_val_width(cmp->ty);
    if (cw < 4u) {
        bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                     cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
        if (is_s || !t2_is_already_zext_subword(c, &cmp->operands[0], cw)) return false;
        if (!rhs_imm && !t2_is_already_zext_subword(c, &cmp->operands[1], cw)) return false;
    }
    return t2_count_distinct_gp_uses(ops, n) <= 3u;
}

static void t2_analyze_fusion(T2ISelCtx *c) {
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

    /* Pass 2a: sext(load i8/i16) -> ldrsb/ldrsh (must run before mem-addr folding so is_signed is known!). */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];
            if (inst->op == PIR_OP_SEXT && inst->operand_count == 1u &&
                inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId lv = inst->operands[0].u.val;
                PirInstId liid = c->val_def_inst[lv];
                if (liid != PIR_INVALID_ID && c->val_uses[lv] == 1u) {
                    const PirInst *ld = &fn->insts.data[liid];
                    uint8_t lw = t2_val_width(ld->ty);
                    bool t1_unaligned = (c->target->arch == PIR_ARCH_THUMB1 &&
                                         ld->align > 0u && ld->align < lw && lw > 1u);
                    if (ld->op == PIR_OP_LOAD && !pir_isel_is_fp_type(ld->ty) &&
                        lw < 4u && !t1_unaligned) {
                        c->load_signed_ext[liid] = 1u;
                    }
                }
            }
        }
    }

    /* Pass 2b: mem address folding, cmp/fcmp/tst+br, cmp+select, and mla/mls fusion. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];

            if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                bool is_fp = pir_isel_is_fp_type(inst->ty);
                uint8_t w  = t2_val_width(inst->ty);
                bool is_s  = (!is_fp && inst->op == PIR_OP_LOAD && c->load_signed_ext[iid] != 0u);
                bool fp_unaligned = (is_fp && inst->align > 0u && inst->align < 4u);
                bool t1_unaligned = (!is_fp && c->target->arch == PIR_ARCH_THUMB1 &&
                                     inst->align > 0u && inst->align < w && w > 1u);
                if (!fp_unaligned && !t1_unaligned) {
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
                                int32_t imm = (int32_t)pir_isel_eval_imm_u32(&pi->operands[1]);
                                if (t2_imm_disp_fits(c, is_fp, w, is_s, (int64_t)imm)) {
                                    ptr_folded[piid]++;
                                }
                            } else if (!is_fp && pi->op == PIR_OP_PTR_ADD &&
                                       pi->operands[0].kind == PIR_OPER_VAL &&
                                       pi->operands[1].kind == PIR_OPER_VAL) {
                                const PirOperand *mb, *mi;
                                uint32_t msh = 0u;
                                PirInstId mshl = PIR_INVALID_ID;
                                if (t2_try_match_idx_ptr_add(c, piid, w, is_s, &mb, &mi, &msh, &mshl)) {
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
                        /* Also check CMP_EQ/NE(AND(a, b/#imm), 0) -> MI_T2_TST_BR! */
                        if ((cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE) &&
                            t2_op_is_zero_int(&cmp->operands[1]) &&
                            cmp->operands[0].kind == PIR_OPER_VAL) {
                            PirValueId av = cmp->operands[0].u.val;
                            PirInstId aiid = c->val_def_inst[av];
                            uint8_t cw = t2_val_width(cmp->ty);
                            if (aiid != PIR_INVALID_ID && c->val_def_blk[av] == b &&
                                c->val_uses[av] == 1u && !c->inst_fused[aiid] &&
                                !c->is_fusion_root[aiid] &&
                                fn->insts.data[aiid].op == PIR_OP_AND) {
                                const PirInst *an = &fn->insts.data[aiid];
                                uint32_t mask = (cw == 1u) ? 0xFFu : (cw == 2u) ? 0xFFFFu : 0xFFFFFFFFu;
                                bool safe_w = (cw == 4u) ||
                                              (an->operands[1].kind == PIR_OPER_IMM_INT &&
                                               pir_isel_eval_imm_u32(&an->operands[1]) <= mask);
                                if (safe_w) {
                                    c->inst_fused[aiid] = 1u;
                                }
                            }
                        }
                    } else if (c->target->caps.has_hw_fp &&
                               cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE &&
                               cmp->op != PIR_OP_FCMP_ONE && cmp->op != PIR_OP_FCMP_UEQ) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }

            if (inst->op == PIR_OP_SELECT && inst->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = inst->operands[0].u.val;
                PirInstId ciid = c->val_def_inst[cv];
                if (ciid != PIR_INVALID_ID && c->val_def_blk[cv] == b &&
                    c->val_uses[cv] == 1u && !c->inst_fused[ciid] && !c->is_fusion_root[ciid]) {
                    const PirInst *cmp = &fn->insts.data[ciid];
                    if (t2_can_fuse_cmp_select(c, inst, cmp)) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }

            /* MLA / MLS fusion (Thumb-2 & ARM32 only; ARMv6-M lacks mla/mls). */
            if (c->target->arch != PIR_ARCH_THUMB1 &&
                (inst->op == PIR_OP_ADD || inst->op == PIR_OP_SUB) &&
                !(inst->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) &&
                !c->is_fusion_root[iid]) {
                uint32_t start_k = (inst->op == PIR_OP_ADD) ? 0u : 1u;
                for (uint32_t k = start_k; k < 2u; ++k) {
                    if (inst->operands[k].kind != PIR_OPER_VAL) continue;
                    PirValueId mv = inst->operands[k].u.val;
                    PirInstId miid = c->val_def_inst[mv];
                    if (miid != PIR_INVALID_ID && c->val_def_blk[mv] == b &&
                        c->val_uses[mv] == 1u && !c->inst_fused[miid] && !c->is_fusion_root[miid]) {
                        const PirInst *ml = &fn->insts.data[miid];
                        if (ml->op == PIR_OP_MUL &&
                            !(ml->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U))) {
                            c->inst_fused[miid]    = 1u;
                            c->is_fusion_root[iid] = 1u;
                            break;
                        }
                    }
                }
            }
        }
    }

    /* Pass 2c: suppress PTR_ADD whose every use folded into LOAD/STORE (plus single-use SHL & ALLOCA_PTR). */
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_PTR_ADD && inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
            if (inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId biid = c->val_def_inst[inst->operands[0].u.val];
                if (biid != PIR_INVALID_ID && fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                    inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    ptr_folded[biid]++;
                }
            }
            if (inst->operands[1].kind == PIR_OPER_VAL) {
                PirValueId sv = inst->operands[1].u.val;
                PirInstId siid = c->val_def_inst[sv];
                if (siid != PIR_INVALID_ID && c->val_uses[sv] == 1u &&
                    fn->insts.data[siid].op == PIR_OP_SHL &&
                    fn->insts.data[siid].operands[0].kind == PIR_OPER_VAL &&
                    fn->insts.data[siid].operands[1].kind == PIR_OPER_IMM_INT &&
                    t2_val_width(fn->insts.data[siid].ty) == 4u &&
                    !(fn->insts.data[siid].flags & PIR_FLAG_TRAP)) {
                    uint32_t sh = pir_isel_eval_imm_u32(&fn->insts.data[siid].operands[1]) & 31u;
                    if (sh >= 1u && sh <= 3u && c->target->arch != PIR_ARCH_THUMB1) {
                        /* Only fuse shl if ALL uses of this PTR_ADD are indexed loads/stores that allow sh.
                         * Check: ptr_folded[iid] == val_uses guarantees every use accepted sh! */
                        bool all_ok = true;
                        if (c->target->arch == PIR_ARCH_ARM32) {
                            /* Conservatively verify no halfword/sbyte use on ARM32. */
                            for (uint32_t u = 0u; u < ni; ++u) {
                                const PirInst *ui = &fn->insts.data[u];
                                if (ui->op != PIR_OP_LOAD && ui->op != PIR_OP_STORE) continue;
                                const PirOperand *up = (ui->op == PIR_OP_LOAD) ? &ui->operands[0] : &ui->operands[1];
                                if (up->kind == PIR_OPER_VAL && up->u.val == inst->results[0]) {
                                    uint8_t uw = t2_val_width(ui->ty);
                                    bool us = (ui->op == PIR_OP_LOAD && c->load_signed_ext[u] != 0u);
                                    if (!t2_idx_shift_allowed(c, uw, us, sh)) { all_ok = false; break; }
                                }
                            }
                        }
                        if (all_ok) c->inst_fused[siid] = 1u;
                    }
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

static void emit_trap_if_z(T2ISelCtx *c, MVReg cond, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);
    emit(c, minst_make_2(MI_T2_BR_Z, 4u, loc, mop_vreg_use(cond), mop_block(trap_mb)));
    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);
    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));
    c->cur_mblk = cont_mb;
}

static void emit_trap_if_cmpi(T2ISelCtx *c, MCond cc, MVReg lhs, uint32_t imm, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);
    emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
        mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)imm), mop_cond(cc), mop_block(trap_mb)));
    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(cont_mb)));
    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);
    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));
    c->cur_mblk = cont_mb;
}

static void emit_trap_if_nz(T2ISelCtx *c, MVReg cond, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_2(MI_T2_BR_NZ, 4u, loc, mop_vreg_use(cond), mop_block(trap_mb)));

    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(cont_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));

    c->cur_mblk = cont_mb;
}

static void emit_trap_if_cmp(T2ISelCtx *c, MCond cc, MVReg lhs, MVReg rhs, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_4(MI_T2_BC, 4u, loc,
        mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(trap_mb)));

    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(cont_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));

    c->cur_mblk = cont_mb;
}

/* =========================================================================
 * AAPCS32 / AAPCS32-VFP Argument Placement Planner (Shared: Entry & Calls)
 * ========================================================================= */

typedef struct {
    int8_t  gp_reg;     /* 0..3 if GP arg (or lo word of variadic f64), else -1 */
    int8_t  gp_reg_hi;  /* 1 or 3 for variadic/soft f64 in GP reg pair, else -1 */
    int8_t  vfp_s;      /* 0..15 for hard-float non-variadic f32/f64 (f64 uses even), else -1 */
    int64_t soff;       /* Non-negative stack byte offset if on stack, else -1 */
    uint8_t byte_size;  /* 4 or 8 */
} T2ArgLoc;

static uint64_t t2_plan_args(uint32_t n, bool is_variadic, bool has_hw_fp,
                             const bool *is_fp, const uint8_t *widths,
                             const uint32_t *stk_aligns, const bool *force_stack,
                             const uint8_t *group_words, T2ArgLoc *locs,
                             uint32_t *out_gp_used, uint64_t *out_raw_stk) {
    uint32_t gp_used = 0u;
    uint32_t s_mask  = 0u;
    bool     vfp_spilled = false;
    uint64_t stk_off = 0u;

    for (uint32_t i = 0u; i < n; ) {
        locs[i].gp_reg    = -1;
        locs[i].gp_reg_hi = -1;
        locs[i].vfp_s     = -1;
        locs[i].soff      = -1;
        locs[i].byte_size = (widths[i] == 8u) ? 8u : 4u;

        bool use_vfp = has_hw_fp && !is_variadic && is_fp[i] && (!force_stack || !force_stack[i]);
        if (use_vfp) {
            uint32_t gw = (group_words && group_words[i] >= 2u && i + group_words[i] <= n)
                          ? (uint32_t)group_words[i] : 1u;
            uint32_t slots_per = (widths[i] == 8u) ? 2u : 1u;
            uint32_t tot_slots = gw * slots_per;
            int8_t found_s = -1;
            if (!vfp_spilled && tot_slots <= 16u) {
                uint32_t need = (1u << tot_slots) - 1u;
                for (uint32_t s = 0u; s + tot_slots <= 16u; s += slots_per) {
                    if ((s_mask & (need << s)) == 0u) {
                        s_mask |= (need << s);
                        found_s = (int8_t)s;
                        break;
                    }
                }
            }
            if (found_s >= 0) {
                for (uint32_t k = 0u; k < gw; ++k) {
                    locs[i + k].gp_reg    = -1;
                    locs[i + k].gp_reg_hi = -1;
                    locs[i + k].vfp_s     = (int8_t)((uint32_t)found_s + k * slots_per);
                    locs[i + k].soff      = -1;
                    locs[i + k].byte_size = (widths[i + k] == 8u) ? 8u : 4u;
                }
            } else {
                vfp_spilled = true;
                uint64_t al = (slots_per == 2u) ? 8u : 4u;
                stk_off = (stk_off + al - 1u) & ~(al - 1u);
                for (uint32_t k = 0u; k < gw; ++k) {
                    uint64_t sz = (widths[i + k] == 8u) ? 8u : 4u;
                    locs[i + k].gp_reg    = -1;
                    locs[i + k].gp_reg_hi = -1;
                    locs[i + k].vfp_s     = -1;
                    locs[i + k].soff      = (int64_t)stk_off;
                    locs[i + k].byte_size = (uint8_t)sz;
                    stk_off += sz;
                }
            }
            i += gw;
            continue;
        }

        if (is_fp[i] && !is_variadic && force_stack && force_stack[i]) {
            /* Spilled HFA elements forced directly to stack without consuming GP regs.
             * Per AAPCS32-VFP §6.1.2.1, once any CPRC spills to stack, no later FP arg
             * may backfill remaining VFP registers. */
            vfp_spilled = true;
            uint64_t sz = (widths[i] == 8u) ? 8u : 4u;
            uint64_t al = (stk_aligns && stk_aligns[i] >= 8u) ? 8u : sz;
            stk_off = (stk_off + al - 1u) & ~(al - 1u);
            locs[i].soff = (int64_t)stk_off;
            stk_off += sz;
            i++;
            continue;
        }

        /* GP (or variadic/soft-float FP) argument */
        bool need_al8 = (widths[i] == 8u) || (stk_aligns && stk_aligns[i] >= 8u);
        bool fstk = (force_stack && force_stack[i]);

        if (!fstk && widths[i] == 8u) {
            /* 8-byte scalar (variadic f64): even GP pair r0:r1 or r2:r3, else 8B stack */
            if ((gp_used & 1u) != 0u) gp_used++;
            if (gp_used + 2u <= 4u) {
                locs[i].gp_reg    = (int8_t)gp_used;
                locs[i].gp_reg_hi = (int8_t)(gp_used + 1u);
                gp_used += 2u;
                i++;
                continue;
            }
            gp_used = 4u;
        } else if (!fstk) {
            if (need_al8 && (gp_used & 1u) != 0u) gp_used++;
            if (gp_used < 4u) {
                /* For 8B-aligned split i64 (two consecutive i32s where first has stk_align=8),
                 * ensure we never split across r3 + stack (round to stack if gp_used == 3). */
                locs[i].gp_reg = (int8_t)gp_used;
                gp_used++;
                i++;
                continue;
            }
        }

        uint64_t sz = (widths[i] == 8u) ? 8u : 4u;
        uint64_t al = need_al8 ? 8u : 4u;
        stk_off = (stk_off + al - 1u) & ~(al - 1u);
        locs[i].soff = (int64_t)stk_off;
        stk_off += sz;
        i++;
    }

    if (out_gp_used) *out_gp_used = gp_used;
    if (out_raw_stk) *out_raw_stk = stk_off;
    return (stk_off + 7u) & ~UINT64_C(7);
}

/* =========================================================================
 * Block-Parameter Parallel Copies & Edge Splitting
 * ========================================================================= */

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((T2ISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(T2ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

static uint32_t resolve_edge_target(T2ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                        c->val_vreg, bt, MI_T2_B, loc, mat_op_cb, c);
}

/* =========================================================================
 * Calls (Direct, Indirect, Multi-Reg Returns, VFP s0..s15 Packing)
 * ========================================================================= */

static bool try_inline_t2_mem_call(T2ISelCtx *c, const PirInst *inst, uint32_t loc) {
    if (c->target->arch == PIR_ARCH_THUMB1) return false;
    if (inst->op != PIR_OP_CALL || inst->operand_count != 4u ||
        inst->operands[0].kind != PIR_OPER_SYM || !inst->operands[0].u.sym.name) {
        return false;
    }
    const char *name = inst->operands[0].u.sym.name;
    bool is_cpy = (strcmp(name, "memcpy") == 0);
    bool is_mov = (strcmp(name, "memmove") == 0);
    if (!is_cpy && !is_mov) return false;
    if (inst->operands[3].kind != PIR_OPER_IMM_INT) return false;
    uint32_t n = pir_isel_eval_imm_u32(&inst->operands[3]);
    uint32_t max_n = is_cpy ? 24u : 16u;
    if (n > max_n) return false;

    MVReg dst = mat_op(c, &inst->operands[1], loc);
    MVReg src = mat_op(c, &inst->operands[2], loc);
    if (n > 0u) {
        if (is_cpy) {
            uint32_t off = 0u;
            while (off < n) {
                uint8_t cw = (n - off >= 4u) ? 4u : (n - off >= 2u) ? 2u : 1u;
                MVReg t = new_gp(c);
                MInst ld = minst_make_3(MI_T2_LD, cw, loc,
                    mop_vreg_def(t), mop_vreg_use(src), mop_imm((int64_t)off));
                ld.is_signed = false;
                emit(c, ld);
                emit(c, minst_make_3(MI_T2_ST, cw, loc,
                    mop_vreg_use(t), mop_vreg_use(dst), mop_imm((int64_t)off)));
                off += cw;
            }
        } else {
            /* memmove: load all chunks before storing so overlapping regions are safe. */
            MVReg vals[8];
            uint8_t cws[8];
            uint32_t offs[8];
            uint32_t nc = 0u, off = 0u;
            while (off < n) {
                uint8_t cw = (n - off >= 4u) ? 4u : (n - off >= 2u) ? 2u : 1u;
                vals[nc] = new_gp(c);
                cws[nc]  = cw;
                offs[nc] = off;
                MInst ld = minst_make_3(MI_T2_LD, cw, loc,
                    mop_vreg_def(vals[nc]), mop_vreg_use(src), mop_imm((int64_t)off));
                ld.is_signed = false;
                emit(c, ld);
                off += cw;
                nc++;
            }
            for (uint32_t k = 0u; k < nc; ++k) {
                emit(c, minst_make_3(MI_T2_ST, cws[k], loc,
                    mop_vreg_use(vals[k]), mop_vreg_use(dst), mop_imm((int64_t)offs[k])));
            }
        }
    }
    if (inst->results[0] != PIR_INVALID_ID) {
        emit_copy(c, c->val_vreg[inst->results[0]], dst, 4u, loc);
    }
    return true;
}

static void isel_call(T2ISelCtx *c, const PirInst *inst, uint32_t loc) {
    if (try_inline_t2_mem_call(c, inst, loc)) return;
    c->mf->has_calls = true;
    PirCallSigInfo csig;
    pir_isel_collect_call_sig(c->mod, inst, &csig);
    bool is_ind                       = csig.is_ind;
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

    uint32_t nargs = (inst->operand_count > first_arg) ? (inst->operand_count - first_arg) : 0u;
    MVReg    *arg_v   = nargs ? (MVReg *)calloc(nargs, sizeof(MVReg)) : NULL;
    bool     *arg_fp  = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    uint8_t  *arg_w   = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    uint32_t *arg_al  = nargs ? (uint32_t *)calloc(nargs, sizeof(uint32_t)) : NULL;
    bool     *arg_fs  = nargs ? (bool *)calloc(nargs, sizeof(bool)) : NULL;
    uint8_t  *arg_gw  = nargs ? (uint8_t *)calloc(nargs, sizeof(uint8_t)) : NULL;
    T2ArgLoc *locs    = nargs ? (T2ArgLoc *)calloc(nargs, sizeof(T2ArgLoc)) : NULL;
    if (nargs && (!arg_v || !arg_fp || !arg_w || !arg_al || !arg_fs || !arg_gw || !locs)) abort();

    for (uint32_t i = 0u; i < nargs; ++i) {
        const PirOperand *aop = &inst->operands[first_arg + i];
        arg_v[i]  = mat_op(c, aop, loc);
        arg_fp[i] = pir_isel_is_fp_type(aop->type);
        arg_w[i]  = t2_val_width(aop->type);

        uint32_t pi = (first_arg - 1u) + i;
        uint32_t al = aop->call_stack_align;
        if (al == 0u && callee_params && pi < callee_param_count) al = callee_params[pi].abi_stack_align;
        arg_al[i] = al;

        bool fs = aop->call_force_stack ||
                  (callee_params && pi < callee_param_count && callee_params[pi].abi_force_stack);
        arg_fs[i] = fs;

        uint8_t gw = aop->call_group_words;
        if (gw == 0u && callee_params && pi < callee_param_count) gw = callee_params[pi].abi_group_words;
        arg_gw[i] = gw;

        /* Extend i8/i16 args on C calls according to signext/zeroext (default zeroext). */
        if (!arg_fp[i] && arg_w[i] < 4u) {
            bool sext = (callee_params && pi < callee_param_count &&
                         (callee_params[pi].attrs & PIR_PATTR_SIGNEXT) != 0u);
            arg_v[i] = mat_ext(c, &inst->operands[1u + i], arg_w[i], sext, loc);
            arg_w[i] = 4u;
        }
    }

    uint64_t out_bytes = t2_plan_args(nargs, is_variadic, c->target->caps.has_hw_fp,
                                      arg_fp, arg_w, arg_al, arg_fs, arg_gw, locs, NULL, NULL);
    if (out_bytes > c->mf->max_out_args_bytes) c->mf->max_out_args_bytes = out_bytes;

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_DOWN, 4u, loc, mop_imm((int64_t)out_bytes)));
    }

    /* Emit outgoing stack arg stores first. */
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (locs[i].soff < 0) continue;
        emit(c, minst_make_2(MI_STORE_OUTARG, locs[i].byte_size, loc,
            mop_vreg_use(arg_v[i]), mop_imm(locs[i].soff)));
    }

    MVReg ind_v = MVREG_NONE;
    if (is_ind) {
        ind_v = mat_op(c, &inst->operands[0], loc);
    }

    /* Build parallel copy entries for GP (r0..r3) and VFP (d0..d7) register args. */
    MPCopyEntry *ents = (MPCopyEntry *)calloc(nargs * 2u + 8u, sizeof(MPCopyEntry));
    if (!ents) abort();
    uint32_t nents = 0u;

    /* 1. GP register arguments (including variadic f32/f64 converted to GP!) */
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (locs[i].gp_reg < 0) continue;
        if (arg_fp[i] && arg_w[i] == 8u && locs[i].gp_reg_hi >= 0) {
            MVReg lo_g = new_gp(c), hi_g = new_gp(c);
            MInst mv = minst_make_3(MI_T2_VMOV_D2G, 8u, loc,
                mop_vreg_def(lo_g), mop_vreg_def(hi_g), mop_vreg_use(arg_v[i]));
            emit(c, mv);

            MVReg f0 = new_gp(c); c->mf->vregs.data[f0].fixed_preg = T2_GP((uint32_t)locs[i].gp_reg);
            MVReg f1 = new_gp(c); c->mf->vregs.data[f1].fixed_preg = T2_GP((uint32_t)locs[i].gp_reg_hi);
            ents[nents].dst = f0; ents[nents].src = lo_g; ents[nents].rclass = MREG_CLASS_GP; ents[nents].byte_size = 4u; nents++;
            ents[nents].dst = f1; ents[nents].src = hi_g; ents[nents].rclass = MREG_CLASS_GP; ents[nents].byte_size = 4u; nents++;
        } else if (arg_fp[i] && arg_w[i] == 4u) {
            MVReg g = new_gp(c);
            emit(c, minst_make_2(MI_T2_VMOV_S2G, 4u, loc, mop_vreg_def(g), mop_vreg_use(arg_v[i])));

            MVReg f0 = new_gp(c); c->mf->vregs.data[f0].fixed_preg = T2_GP((uint32_t)locs[i].gp_reg);
            ents[nents].dst = f0; ents[nents].src = g; ents[nents].rclass = MREG_CLASS_GP; ents[nents].byte_size = 4u; nents++;
        } else {
            MVReg f0 = new_gp(c); c->mf->vregs.data[f0].fixed_preg = T2_GP((uint32_t)locs[i].gp_reg);
            ents[nents].dst = f0; ents[nents].src = arg_v[i]; ents[nents].rclass = MREG_CLASS_GP; ents[nents].byte_size = 4u; nents++;
        }
    }

    /* 2. VFP register arguments: group by d0..d7 and pack any even+odd s-register pairs! */
    MVReg d_f64[8];
    MVReg d_s_lo[8], d_s_hi[8];
    for (uint32_t d = 0u; d < 8u; ++d) {
        d_f64[d] = MVREG_NONE;
        d_s_lo[d] = MVREG_NONE;
        d_s_hi[d] = MVREG_NONE;
    }
    for (uint32_t i = 0u; i < nargs; ++i) {
        if (locs[i].vfp_s < 0) continue;
        uint32_t s = (uint32_t)locs[i].vfp_s;
        uint32_t d = s / 2u;
        if (arg_w[i] == 8u) {
            d_f64[d] = arg_v[i];
        } else if ((s & 1u) == 0u) {
            d_s_lo[d] = arg_v[i];
        } else {
            d_s_hi[d] = arg_v[i];
        }
    }
    for (uint32_t d = 0u; d < 8u; ++d) {
        if (d_f64[d] != MVREG_NONE) {
            MVReg fd = new_fp(c, 8u); c->mf->vregs.data[fd].fixed_preg = T2_D(d);
            ents[nents].dst = fd; ents[nents].src = d_f64[d]; ents[nents].rclass = MREG_CLASS_FP; ents[nents].byte_size = 8u; nents++;
        } else if (d_s_hi[d] != MVREG_NONE) {
            MVReg lo_v = (d_s_lo[d] != MVREG_NONE) ? d_s_lo[d] : d_s_hi[d];
            MVReg pk = new_fp(c, 8u);
            emit(c, minst_make_3(MI_T2_PACK_S2, 8u, loc,
                mop_vreg_def_ec(pk), mop_vreg_use(lo_v), mop_vreg_use(d_s_hi[d])));

            MVReg fd = new_fp(c, 8u); c->mf->vregs.data[fd].fixed_preg = T2_D(d);
            ents[nents].dst = fd; ents[nents].src = pk; ents[nents].rclass = MREG_CLASS_FP; ents[nents].byte_size = 8u; nents++;
        } else if (d_s_lo[d] != MVREG_NONE) {
            MVReg fd = new_fp(c, 4u); c->mf->vregs.data[fd].fixed_preg = T2_D(d);
            ents[nents].dst = fd; ents[nents].src = d_s_lo[d]; ents[nents].rclass = MREG_CLASS_FP; ents[nents].byte_size = 4u; nents++;
        }
    }

    if (nents > 0u) {
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, nents);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pid;
        emit(c, pc);
    }
    free(ents);

    if (is_ind) {
        MInst ci = minst_make_1(MI_T2_CALL_IND, 4u, loc, mop_vreg_use(ind_v));
        ci.is_call  = true;
        emit(c, ci);
    } else {
        MInst cl = minst_make_1(MI_T2_CALL, 4u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        cl.is_call  = true;
        emit(c, cl);
    }

    /* Capture return value(s) BEFORE restoring stack! */
    if (cabi_ret.kind == PIR_CABI_RET_MULTI_REG && multi_ret_buf != MVREG_NONE) {
        uint32_t rc = cabi_ret.reg_count;
        if (rc > 4u) rc = 4u;
        bool ret_fp = (rc > 0u && pir_isel_is_fp_type(cabi_ret.regs[0]));
        if (ret_fp && cabi_ret.regs[0].u.scalar == PIR_SCALAR_F32) {
            /* HFA of 2..4 f32 returned in s0..s(rc-1) (packed in d0, d1)! */
            uint32_t nd = (rc + 1u) / 2u;
            MVReg raw_d[2] = { MVREG_NONE, MVREG_NONE };
            for (uint32_t d = 0u; d < nd; ++d) {
                raw_d[d] = new_fp(c, 8u);
                emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(raw_d[d]), mop_preg_use(T2_D(d))));
            }
            for (uint32_t k = 0u; k < rc; ++k) {
                MVReg fv = new_fp(c, 4u);
                MInst up = minst_make(MI_T2_UNPACK_S, 4u, loc);
                up.aux_width = (uint8_t)(k & 1u);
                up.op_count  = 2u; up.ops[0] = mop_vreg_def(fv); up.ops[1] = mop_vreg_use(raw_d[k / 2u]);
                emit(c, up);

                emit(c, minst_make_3(MI_T2_VST, 4u, loc,
                    mop_vreg_use(fv), mop_vreg_use(multi_ret_buf), mop_imm((int64_t)(k * 4u))));
            }
        } else if (ret_fp) {
            /* HFA of 2..4 f64 returned in d0..d(rc-1) */
            MVReg rvs[4];
            for (uint32_t k = 0u; k < rc; ++k) {
                rvs[k] = new_fp(c, 8u);
                emit(c, minst_make_2(MI_COPY, 8u, loc, mop_vreg_def(rvs[k]), mop_preg_use(T2_D(k))));
            }
            for (uint32_t k = 0u; k < rc; ++k) {
                emit(c, minst_make_3(MI_T2_VST, 8u, loc,
                    mop_vreg_use(rvs[k]), mop_vreg_use(multi_ret_buf), mop_imm((int64_t)(k * 8u))));
            }
        } else {
            /* Multi-word GP return (e.g. i64 in r0:r1) */
            MVReg rvs[4];
            for (uint32_t k = 0u; k < rc; ++k) {
                rvs[k] = new_gp(c);
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(rvs[k]), mop_preg_use(T2_GP(k))));
            }
            for (uint32_t k = 0u; k < rc; ++k) {
                emit(c, minst_make_3(MI_T2_ST, 4u, loc,
                    mop_vreg_use(rvs[k]), mop_vreg_use(multi_ret_buf), mop_imm((int64_t)(k * 4u))));
            }
        }
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        uint8_t rw = t2_val_width(inst->ty);
        if (pir_isel_is_fp_type(inst->ty)) {
            if (is_variadic || !c->target->caps.has_hw_fp) {
                if (rw == 8u) {
                    MVReg lo = new_gp(c), hi = new_gp(c);
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(lo), mop_preg_use(T2_R0)));
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(hi), mop_preg_use(T2_R1)));
                    emit(c, minst_make_3(MI_T2_VMOV_G2D, 8u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lo), mop_vreg_use(hi)));
                } else {
                    MVReg g = new_gp(c);
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(g), mop_preg_use(T2_R0)));
                    emit(c, minst_make_2(MI_T2_VMOV_G2S, 4u, loc, mop_vreg_def(dst), mop_vreg_use(g)));
                }
            } else {
                emit(c, minst_make_2(MI_COPY, rw, loc, mop_vreg_def(dst), mop_preg_use(T2_D(0))));
            }
        } else {
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_preg_use(T2_R0)));
        }
    }

    if (out_bytes > 0u) {
        emit(c, minst_make_1(MI_CALL_ADJ_UP, 4u, loc, mop_imm((int64_t)out_bytes)));
    }

    free(arg_v); free(arg_fp); free(arg_w); free(arg_al); free(arg_fs); free(arg_gw); free(locs);
}

/* =========================================================================
 * Integer Division & Remainder (Hardware Thumb-2 sdiv / udiv)
 * ========================================================================= */

static void isel_div_rem(T2ISelCtx *c, const PirInst *inst, uint32_t loc) {
    uint8_t w = t2_val_width(inst->ty);
    bool is_s = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
    bool is_rem = (inst->op == PIR_OP_REM_S || inst->op == PIR_OP_REM_U);
    MVReg dst = c->val_vreg[inst->results[0]];

    MVReg a = mat_ext(c, &inst->operands[0], w, is_s, loc);
    MVReg b = mat_ext(c, &inst->operands[1], w, is_s, loc);

    MVReg is_min_m1 = MVREG_NONE;
    MVReg call_b = b;
    if (!(inst->flags & PIR_FLAG_UNSAFE)) {
        /* Guard against divide-by-zero (always trap). */
        emit_trap_if_z(c, b, loc);

        if (is_s) {
            uint32_t min_v = (w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u;
            MVReg eq_min = new_gp(c);
            emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                mop_vreg_def(eq_min), mop_vreg_use(a), mop_imm((int64_t)(int32_t)min_v), mop_cond(MCOND_EQ)));

            MVReg eq_m1 = new_gp(c);
            emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                mop_vreg_def(eq_m1), mop_vreg_use(b), mop_imm(-1), mop_cond(MCOND_EQ)));

            is_min_m1 = new_gp(c);
            emit(c, minst_make_3(MI_T2_AND, 4u, loc,
                mop_vreg_def(is_min_m1), mop_vreg_use(eq_min), mop_vreg_use(eq_m1)));

            if (inst->flags & PIR_FLAG_WRAP) {
                MVReg one_r = new_gp(c); emit_li(c, one_r, 1u, loc);
                call_b = new_gp(c);
                emit(c, minst_make_4(MI_T2_SELECT, 4u, loc,
                    mop_vreg_def(call_b), mop_vreg_use(is_min_m1), mop_vreg_use(one_r), mop_vreg_use(b)));
            } else {
                emit_trap_if_nz(c, is_min_m1, loc);
            }
        }
    }

    MVReg raw = MVREG_NONE;
    if (!c->target->caps.has_hw_div) {
        /* ARMv6-M (Cortex-M0): lower 32-bit div/rem to EABI __aeabi_{i,u}divmod(r0, r1) -> (r0=q, r1=r). */
        c->mf->has_calls = true;
        MVReg pa = new_gp(c); c->mf->vregs.data[pa].fixed_preg = T2_R0;
        MVReg pb = new_gp(c); c->mf->vregs.data[pb].fixed_preg = T2_R1;
        MPCopyEntry ents[2];
        ents[0].dst = pa; ents[0].src_is_imm = false; ents[0].src = a;      ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
        ents[1].dst = pb; ents[1].src_is_imm = false; ents[1].src = call_b; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
        uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pid;
        emit(c, pc);

        MInst cl = minst_make_1(MI_T2_CALL, 4u, loc,
            mop_sym(is_s ? "__aeabi_idivmod" : "__aeabi_uidivmod", 0, true, false, false));
        cl.is_call  = true;
        emit(c, cl);

        raw = (is_s && (inst->flags & PIR_FLAG_WRAP)) ? new_gp(c) : dst;
        emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(raw), mop_preg_use(is_rem ? T2_R1 : T2_R0)));
    } else {
        MVReg q = is_rem ? new_gp(c) : ((is_s && (inst->flags & PIR_FLAG_WRAP)) ? new_gp(c) : dst);
        MInst dv = minst_make_3(MI_T2_DIV, 4u, loc, mop_vreg_def(q), mop_vreg_use(a), mop_vreg_use(call_b));
        dv.is_signed = is_s;
        emit(c, dv);

        raw = q;
        if (is_rem) {
            raw = (is_s && (inst->flags & PIR_FLAG_WRAP)) ? new_gp(c) : dst;
            if (c->target->arch != PIR_ARCH_THUMB1) {
                emit(c, minst_make_4(MI_T2_MLS, 4u, loc,
                    mop_vreg_def(raw), mop_vreg_use(q), mop_vreg_use(call_b), mop_vreg_use(a)));
            } else {
                MVReg prod = new_gp(c);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(prod), mop_vreg_use(q), mop_vreg_use(call_b)));
                emit(c, minst_make_3(MI_T2_SUB, 4u, loc, mop_vreg_def(raw), mop_vreg_use(a), mop_vreg_use(prod)));
            }
        }
    }

    if (is_s && (inst->flags & PIR_FLAG_WRAP) && is_min_m1 != MVREG_NONE) {
        uint32_t wv_imm = is_rem ? 0u : ((w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u);
        MVReg wv = new_gp(c); emit_li(c, wv, wv_imm, loc);
        emit(c, minst_make_4(MI_T2_SELECT, 4u, loc,
            mop_vreg_def(dst), mop_vreg_use(is_min_m1), mop_vreg_use(wv), mop_vreg_use(raw)));
    }
}

/* =========================================================================
 * Main Instruction Selection Dispatcher
 * ========================================================================= */

static void isel_inst(T2ISelCtx *c, PirInstId iid, const PirInst *inst) {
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
                                 t2_val_width(inst->ty), loc);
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
            uint32_t al = (inst->align > 8u) ? inst->align : 8u;
            if ((al & (al - 1u)) != 0u) al = 8u;

            /* aligned_sz = (sz + al - 1) & ~(al - 1) */
            MVReg t1 = new_gp(c);
            emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                mop_vreg_def(t1), mop_vreg_use(sz), mop_imm((int64_t)(al - 1u))));

            MVReg mask_r = new_gp(c);
            emit_li(c, mask_r, (uint32_t)(0u - al), loc);
            MVReg asz = new_gp(c);
            emit(c, minst_make_3(MI_T2_AND, 4u, loc,
                mop_vreg_def(asz), mop_vreg_use(t1), mop_vreg_use(mask_r)));

            MVReg sp0 = new_gp(c);
            emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_vreg_def(sp0), mop_preg_use(T2_SP)));

            MVReg sp1 = new_gp(c);
            emit(c, minst_make_3(MI_T2_SUB, 4u, loc, mop_vreg_def(sp1), mop_vreg_use(sp0), mop_vreg_use(asz)));

            if (al > 8u) {
                MVReg sp2 = new_gp(c);
                emit(c, minst_make_3(MI_T2_AND, 4u, loc,
                    mop_vreg_def(sp2), mop_vreg_use(sp1), mop_vreg_use(mask_r)));
                sp1 = sp2;
            }

            emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_preg_def(T2_SP), mop_vreg_use(sp1)));
            emit_copy(c, dst, sp1, 4u, loc);
            return;
        }

        case PIR_OP_STACKSAVE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_vreg_def(dst), mop_preg_use(T2_SP)));
            return;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg s = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_preg_def(T2_SP), mop_vreg_use(s)));
            return;
        }

        case PIR_OP_VA_START: {
            MVReg ap_ptr = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_1(MI_VA_START, 4u, loc, mop_vreg_use(ap_ptr)));
            return;
        }

        case PIR_OP_VA_END:
            return;

        case PIR_OP_PTR_ADD: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int32_t imm = (int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (imm == 0) { emit_copy(c, dst, base, 4u, loc); return; }
                MInst ad = minst_make_3(MI_T2_ADDI, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_imm((int64_t)imm));
                emit(c, ad);
            } else {
                MVReg off = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(MI_T2_ADD, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off)));
            }
            return;
        }

        case PIR_OP_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            bool is_s  = (!is_fp && c->load_signed_ext && c->load_signed_ext[iid] != 0u);
            if (is_fp) {
                if (inst->align > 0u && inst->align < 4u) {
                    MVReg ptr = mat_op(c, &inst->operands[0], loc);
                    /* ARMv7E-M vldr requires 4-byte alignment; use unaligned core ldr + vmov. */
                    MVReg lo = new_gp(c);
                    emit(c, minst_make_3(MI_T2_LD, 4u, loc, mop_vreg_def(lo), mop_vreg_use(ptr), mop_imm(0)));
                    if (w == 8u) {
                        MVReg hi = new_gp(c);
                        emit(c, minst_make_3(MI_T2_LD, 4u, loc,
                            mop_vreg_def(hi), mop_vreg_use(ptr), mop_imm(4)));
                        emit(c, minst_make_3(MI_T2_VMOV_G2D, 8u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lo), mop_vreg_use(hi)));
                    } else {
                        emit(c, minst_make_2(MI_T2_VMOV_G2S, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lo)));
                    }
                    return;
                }
                if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                    PirInstId piid = c->val_def_inst[inst->operands[0].u.val];
                    if (piid != PIR_INVALID_ID) {
                        const PirInst *pi = &c->fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[piid] != UINT32_MAX) {
                            emit(c, minst_make_3(MI_LOAD_SLOT, w, loc,
                                mop_vreg_def(dst), mop_slot(c->alloca_slot[piid]), mop_imm(0)));
                            return;
                        }
                        if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                            pi->operands[1].kind == PIR_OPER_IMM_INT) {
                            int32_t imm = (int32_t)pir_isel_eval_imm_u32(&pi->operands[1]);
                            if (t2_imm_disp_fits(c, true, w, false, (int64_t)imm)) {
                                PirInstId biid = c->val_def_inst[pi->operands[0].u.val];
                                if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                    c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                                    emit(c, minst_make_3(MI_LOAD_SLOT, w, loc,
                                        mop_vreg_def(dst), mop_slot(c->alloca_slot[biid]), mop_imm((int64_t)imm)));
                                    return;
                                }
                                MVReg base = mat_op(c, &pi->operands[0], loc);
                                emit(c, minst_make_3(MI_T2_VLD, w, loc,
                                    mop_vreg_def(dst), mop_vreg_use(base), mop_imm((int64_t)imm)));
                                return;
                            }
                        }
                    }
                }
                MVReg ptr = mat_op(c, &inst->operands[0], loc);
                emit(c, minst_make_3(MI_T2_VLD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0)));
            } else if (c->target->arch == PIR_ARCH_THUMB1 &&
                       inst->align > 0u && inst->align < w && w > 1u) {
                MVReg ptr = mat_op(c, &inst->operands[0], loc);
                /* ARMv6-M (Cortex-M0) traps on unaligned ldr/ldrh: assemble LE bytes safely. */
                MVReg acc = new_gp(c);
                MInst l0 = minst_make_3(MI_T2_LD, 1u, loc, mop_vreg_def(acc), mop_vreg_use(ptr), mop_imm(0));
                l0.is_signed = false;
                emit(c, l0);
                for (uint8_t k = 1u; k < w; ++k) {
                    MVReg bk = new_gp(c);
                    MInst lk = minst_make_3(MI_T2_LD, 1u, loc,
                        mop_vreg_def(bk), mop_vreg_use(ptr), mop_imm((int64_t)k));
                    lk.is_signed = false;
                    emit(c, lk);

                    MVReg sh = new_gp(c);
                    emit(c, minst_make_3(MI_T2_SHLI, 4u, loc,
                        mop_vreg_def(sh), mop_vreg_use(bk), mop_imm((int64_t)(k * 8u))));

                    MVReg nxt = (k + 1u == w) ? dst : new_gp(c);
                    emit(c, minst_make_3(MI_T2_OR, 4u, loc,
                        mop_vreg_def(nxt), mop_vreg_use(acc), mop_vreg_use(sh)));
                    acc = nxt;
                }
            } else {
                if (inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                    PirInstId piid = c->val_def_inst[inst->operands[0].u.val];
                    if (piid != PIR_INVALID_ID) {
                        const PirInst *pi = &c->fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[piid] != UINT32_MAX) {
                            MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                                mop_vreg_def(dst), mop_slot(c->alloca_slot[piid]), mop_imm(0));
                            ld.is_signed = is_s;
                            emit(c, ld);
                            return;
                        }
                        if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                            pi->operands[1].kind == PIR_OPER_IMM_INT) {
                            int32_t imm = (int32_t)pir_isel_eval_imm_u32(&pi->operands[1]);
                            if (t2_imm_disp_fits(c, false, w, is_s, (int64_t)imm)) {
                                PirInstId biid = c->val_def_inst[pi->operands[0].u.val];
                                if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                    c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                                    MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                                        mop_vreg_def(dst), mop_slot(c->alloca_slot[biid]), mop_imm((int64_t)imm));
                                    ld.is_signed = is_s;
                                    emit(c, ld);
                                    return;
                                }
                                MVReg base = mat_op(c, &pi->operands[0], loc);
                                MInst ld = minst_make_3(MI_T2_LD, w, loc,
                                    mop_vreg_def(dst), mop_vreg_use(base), mop_imm((int64_t)imm));
                                ld.is_signed = is_s;
                                emit(c, ld);
                                return;
                            }
                        } else if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                                   pi->operands[1].kind == PIR_OPER_VAL) {
                            const PirOperand *mb, *mi;
                            uint32_t msh = 0u;
                            PirInstId mshl = PIR_INVALID_ID;
                            if (t2_try_match_idx_ptr_add(c, piid, w, is_s, &mb, &mi, &msh, &mshl)) {
                                if (mshl != PIR_INVALID_ID && !c->inst_fused[mshl]) {
                                    /* shl wasn't suppressed; use unshifted idx from ptr_add operand 1. */
                                    mi  = &pi->operands[1];
                                    msh = 0u;
                                }
                                MVReg base = mat_op(c, mb, loc);
                                MVReg idx  = mat_op(c, mi, loc);
                                MInst ld = minst_make_4(MI_T2_LD_IDX, w, loc,
                                    mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(idx), mop_imm((int64_t)msh));
                                ld.is_signed = is_s;
                                emit(c, ld);
                                return;
                            }
                        }
                    }
                }
                MVReg ptr = mat_op(c, &inst->operands[0], loc);
                MInst ld = minst_make_3(MI_T2_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
                ld.is_signed = is_s;
                emit(c, ld);
            }
            return;
        }

        case PIR_OP_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            uint8_t w = t2_val_width(inst->ty);
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            if (is_fp) {
                if (inst->align > 0u && inst->align < 4u) {
                    MVReg ptr = mat_op(c, &inst->operands[1], loc);
                    /* ARMv7E-M vstr requires 4-byte alignment; use vmov + unaligned core str. */
                    if (w == 8u) {
                        MVReg lo = new_gp(c), hi = new_gp(c);
                        emit(c, minst_make_3(MI_T2_VMOV_D2G, 8u, loc,
                            mop_vreg_def(lo), mop_vreg_def(hi), mop_vreg_use(val)));
                        emit(c, minst_make_3(MI_T2_ST, 4u, loc,
                            mop_vreg_use(lo), mop_vreg_use(ptr), mop_imm(0)));
                        emit(c, minst_make_3(MI_T2_ST, 4u, loc,
                            mop_vreg_use(hi), mop_vreg_use(ptr), mop_imm(4)));
                    } else {
                        MVReg lo = new_gp(c);
                        emit(c, minst_make_2(MI_T2_VMOV_S2G, 4u, loc, mop_vreg_def(lo), mop_vreg_use(val)));
                        emit(c, minst_make_3(MI_T2_ST, 4u, loc,
                            mop_vreg_use(lo), mop_vreg_use(ptr), mop_imm(0)));
                    }
                    return;
                }
                if (inst->operands[1].kind == PIR_OPER_VAL && c->val_def_inst) {
                    PirInstId piid = c->val_def_inst[inst->operands[1].u.val];
                    if (piid != PIR_INVALID_ID) {
                        const PirInst *pi = &c->fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[piid] != UINT32_MAX) {
                            emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                                mop_vreg_use(val), mop_slot(c->alloca_slot[piid]), mop_imm(0)));
                            return;
                        }
                        if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                            pi->operands[1].kind == PIR_OPER_IMM_INT) {
                            int32_t imm = (int32_t)pir_isel_eval_imm_u32(&pi->operands[1]);
                            if (t2_imm_disp_fits(c, true, w, false, (int64_t)imm)) {
                                PirInstId biid = c->val_def_inst[pi->operands[0].u.val];
                                if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                    c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                                    emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                                        mop_vreg_use(val), mop_slot(c->alloca_slot[biid]), mop_imm((int64_t)imm)));
                                    return;
                                }
                                MVReg base = mat_op(c, &pi->operands[0], loc);
                                emit(c, minst_make_3(MI_T2_VST, w, loc,
                                    mop_vreg_use(val), mop_vreg_use(base), mop_imm((int64_t)imm)));
                                return;
                            }
                        }
                    }
                }
                MVReg ptr = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(MI_T2_VST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
            } else if (c->target->arch == PIR_ARCH_THUMB1 &&
                       inst->align > 0u && inst->align < w && w > 1u) {
                MVReg ptr = mat_op(c, &inst->operands[1], loc);
                /* ARMv6-M (Cortex-M0) traps on unaligned str/strh: emit LE byte stores. */
                for (uint8_t k = 0u; k < w; ++k) {
                    MVReg bk = val;
                    if (k > 0u) {
                        bk = new_gp(c);
                        emit(c, minst_make_3(MI_T2_LSRI, 4u, loc,
                            mop_vreg_def(bk), mop_vreg_use(val), mop_imm((int64_t)(k * 8u))));
                    }
                    emit(c, minst_make_3(MI_T2_ST, 1u, loc,
                        mop_vreg_use(bk), mop_vreg_use(ptr), mop_imm((int64_t)k)));
                }
            } else {
                if (inst->operands[1].kind == PIR_OPER_VAL && c->val_def_inst) {
                    PirInstId piid = c->val_def_inst[inst->operands[1].u.val];
                    if (piid != PIR_INVALID_ID) {
                        const PirInst *pi = &c->fn->insts.data[piid];
                        if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                            c->alloca_slot[piid] != UINT32_MAX) {
                            emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                                mop_vreg_use(val), mop_slot(c->alloca_slot[piid]), mop_imm(0)));
                            return;
                        }
                        if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                            pi->operands[1].kind == PIR_OPER_IMM_INT) {
                            int32_t imm = (int32_t)pir_isel_eval_imm_u32(&pi->operands[1]);
                            if (t2_imm_disp_fits(c, false, w, false, (int64_t)imm)) {
                                PirInstId biid = c->val_def_inst[pi->operands[0].u.val];
                                if (biid != PIR_INVALID_ID && c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                    c->alloca_slot && c->alloca_slot[biid] != UINT32_MAX) {
                                    emit(c, minst_make_3(MI_STORE_SLOT, w, loc,
                                        mop_vreg_use(val), mop_slot(c->alloca_slot[biid]), mop_imm((int64_t)imm)));
                                    return;
                                }
                                MVReg base = mat_op(c, &pi->operands[0], loc);
                                emit(c, minst_make_3(MI_T2_ST, w, loc,
                                    mop_vreg_use(val), mop_vreg_use(base), mop_imm((int64_t)imm)));
                                return;
                            }
                        } else if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                                   pi->operands[1].kind == PIR_OPER_VAL) {
                            const PirOperand *mb, *mi;
                            uint32_t msh = 0u;
                            PirInstId mshl = PIR_INVALID_ID;
                            if (t2_try_match_idx_ptr_add(c, piid, w, false, &mb, &mi, &msh, &mshl)) {
                                if (mshl != PIR_INVALID_ID && !c->inst_fused[mshl]) {
                                    mi  = &pi->operands[1];
                                    msh = 0u;
                                }
                                MVReg base = mat_op(c, mb, loc);
                                MVReg idx  = mat_op(c, mi, loc);
                                emit(c, minst_make_4(MI_T2_ST_IDX, w, loc,
                                    mop_vreg_use(val), mop_vreg_use(base), mop_vreg_use(idx), mop_imm((int64_t)msh)));
                                return;
                            }
                        }
                    }
                }
                MVReg ptr = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(MI_T2_ST, w, loc, mop_vreg_use(val), mop_vreg_use(ptr), mop_imm(0)));
            }
            return;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;
            bool is_add = (inst->op == PIR_OP_ADD);

            if (!trap_s && !trap_u) {
                /* Fused MLA / MLS: add(acc, mul(a, b)) or sub(acc, mul(a, b)) */
                if (c->is_fusion_root && c->is_fusion_root[iid]) {
                    uint32_t start_k = is_add ? 0u : 1u;
                    for (uint32_t k = start_k; k < 2u; ++k) {
                        if (inst->operands[k].kind != PIR_OPER_VAL) continue;
                        PirInstId miid = c->val_def_inst[inst->operands[k].u.val];
                        if (miid != PIR_INVALID_ID && c->inst_fused[miid] &&
                            c->fn->insts.data[miid].op == PIR_OP_MUL) {
                            const PirInst *ml = &c->fn->insts.data[miid];
                            MVReg ma  = mat_op(c, &ml->operands[0], loc);
                            MVReg mb  = mat_op(c, &ml->operands[1], loc);
                            MVReg acc = mat_op(c, &inst->operands[1u - k], loc);
                            emit(c, minst_make_4(is_add ? MI_T2_MLA : MI_T2_MLS, 4u, loc,
                                mop_vreg_def(dst), mop_vreg_use(ma), mop_vreg_use(mb), mop_vreg_use(acc)));
                            return;
                        }
                    }
                }
                if (!is_add && t2_op_is_zero_int(&inst->operands[0])) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_2(MI_T2_NEG, 4u, loc, mop_vreg_def(dst), mop_vreg_use(rhs)));
                    return;
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    uint32_t raw = pir_isel_eval_imm_u32(&inst->operands[1]);
                    if (is_add) {
                        emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)raw)));
                        return;
                    } else if (raw != 0x80000000u) {
                        emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(-(int64_t)(int32_t)raw)));
                        return;
                    }
                }
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst m = minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, m);
                return;
            }

            /* Trapping overflow check */
            MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
            MVReg raw = new_gp(c);
            emit(c, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                mop_vreg_def(raw), mop_vreg_use(lhs), mop_vreg_use(rhs)));

            if (w < 4u) {
                MVReg ext_r = new_gp(c);
                emit_ext(c, ext_r, raw, w, trap_s, loc);
                emit_trap_if_cmp(c, MCOND_NE, raw, ext_r, loc);
            } else if (trap_u) {
                emit_trap_if_cmp(c, MCOND_CC, is_add ? raw : lhs, is_add ? lhs : rhs, loc);
            } else {
                /* Signed 32-bit overflow:
                 * add: ((raw ^ lhs) & (raw ^ rhs)) < 0
                 * sub: ((lhs ^ rhs) & (raw ^ lhs)) < 0 */
                MVReg x1 = new_gp(c), x2 = new_gp(c), ov = new_gp(c);
                emit(c, minst_make_3(MI_T2_XOR, 4u, loc,
                    mop_vreg_def(x1), mop_vreg_use(is_add ? raw : lhs), mop_vreg_use(is_add ? lhs : rhs)));
                emit(c, minst_make_3(MI_T2_XOR, 4u, loc,
                    mop_vreg_def(x2), mop_vreg_use(raw), mop_vreg_use(is_add ? rhs : lhs)));
                emit(c, minst_make_3(MI_T2_AND, 4u, loc,
                    mop_vreg_def(ov), mop_vreg_use(x1), mop_vreg_use(x2)));
                emit_trap_if_cmpi(c, MCOND_LT, ov, 0u, loc);
            }
            emit_copy(c, dst, raw, 4u, loc);
            return;
        }

        case PIR_OP_MUL: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst ml = minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, ml);
                return;
            }

            MVReg lhs = mat_ext(c, &inst->operands[0], w, trap_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, trap_s, loc);
            if (w < 4u) {
                MVReg raw = new_gp(c);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(raw), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                MVReg ext_r = new_gp(c);
                emit_ext(c, ext_r, raw, w, trap_s, loc);
                emit_trap_if_cmp(c, MCOND_NE, raw, ext_r, loc);
                emit_copy(c, dst, raw, 4u, loc);
            } else {
                MVReg lo = new_gp(c), hi = new_gp(c);
                MVReg p_lhs = new_gp(c); c->mf->vregs.data[p_lhs].fixed_preg = T2_R0;
                MVReg p_rhs = new_gp(c); c->mf->vregs.data[p_rhs].fixed_preg = T2_R1;
                MVReg p_rlo = new_gp(c); c->mf->vregs.data[p_rlo].fixed_preg = T2_R2;
                MVReg p_rhi = new_gp(c); c->mf->vregs.data[p_rhi].fixed_preg = T2_R3;
                MPCopyEntry ents[2];
                memset(ents, 0, sizeof(ents));
                ents[0].dst = p_lhs; ents[0].src = lhs; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
                ents[1].dst = p_rhs; ents[1].src = rhs; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
                MInst pc = minst_make(MI_PCOPY, 4u, loc);
                pc.aux_id = mfunc_add_pcopy(c->mf, ents, 2u);
                emit(c, pc);
                MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                    mop_vreg_def_ec(p_rlo), mop_vreg_def_ec(p_rhi), mop_vreg_use(p_lhs), mop_vreg_use(p_rhs));
                mw.is_signed = trap_s;
                emit(c, mw);
                emit_copy(c, lo, p_rlo, 4u, loc);
                emit_copy(c, hi, p_rhi, 4u, loc);
                if (trap_u) {
                    emit_trap_if_nz(c, hi, loc);
                } else {
                    MVReg sgn = new_gp(c);
                    emit(c, minst_make_3(MI_T2_ASRI, 4u, loc,
                        mop_vreg_def(sgn), mop_vreg_use(lo), mop_imm(31)));
                    emit_trap_if_cmp(c, MCOND_NE, hi, sgn, loc);
                }
                emit_copy(c, dst, lo, 4u, loc);
            }
            return;
        }

        case PIR_OP_MUL_WIDE_U:
        case PIR_OP_MUL_WIDE_S: {
            bool is_s = (inst->op == PIR_OP_MUL_WIDE_S);
            uint8_t w = t2_val_width(inst->ty);
            MVReg dlo = c->val_vreg[inst->results[0]];
            MVReg dhi = c->val_vreg[inst->results[1]];
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);
            if (w < 4u) {
                MVReg prod = new_gp(c);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(prod), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit_copy(c, dlo, prod, 4u, loc);
                emit(c, minst_make_3(is_s ? MI_T2_ASRI : MI_T2_LSRI, 4u, loc,
                    mop_vreg_def(dhi), mop_vreg_use(prod), mop_imm((int64_t)(w * 8u))));
            } else {
                MVReg p_lhs = new_gp(c); c->mf->vregs.data[p_lhs].fixed_preg = T2_R0;
                MVReg p_rhs = new_gp(c); c->mf->vregs.data[p_rhs].fixed_preg = T2_R1;
                MVReg p_rlo = new_gp(c); c->mf->vregs.data[p_rlo].fixed_preg = T2_R2;
                MVReg p_rhi = new_gp(c); c->mf->vregs.data[p_rhi].fixed_preg = T2_R3;
                MPCopyEntry ents[2];
                memset(ents, 0, sizeof(ents));
                ents[0].dst = p_lhs; ents[0].src = lhs; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
                ents[1].dst = p_rhs; ents[1].src = rhs; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
                MInst pc = minst_make(MI_PCOPY, 4u, loc);
                pc.aux_id = mfunc_add_pcopy(c->mf, ents, 2u);
                emit(c, pc);
                MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                    mop_vreg_def_ec(p_rlo), mop_vreg_def_ec(p_rhi), mop_vreg_use(p_lhs), mop_vreg_use(p_rhs));
                mw.is_signed = is_s;
                emit(c, mw);
                emit_copy(c, dlo, p_rlo, 4u, loc);
                emit_copy(c, dhi, p_rhi, 4u, loc);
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
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                MOpcode mop = (inst->op == PIR_OP_AND) ? MI_T2_ANDI
                            : (inst->op == PIR_OP_OR)  ? MI_T2_ORI : MI_T2_XORI;
                MInst m = minst_make_3(mop, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[1])));
                emit(c, m);
            } else {
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MOpcode mop = (inst->op == PIR_OP_AND) ? MI_T2_AND
                            : (inst->op == PIR_OP_OR)  ? MI_T2_OR : MI_T2_XOR;
                emit(c, minst_make_3(mop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            }
            return;
        }

        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            uint32_t bits = (uint32_t)w * 8u;
            bool is_sar = (inst->op == PIR_OP_SAR);
            bool is_shr = (inst->op == PIR_OP_SHR || is_sar);
            MVReg lhs = is_shr ? mat_ext(c, &inst->operands[0], w, is_sar, loc)
                               : mat_op(c, &inst->operands[0], loc);

            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t sh = pir_isel_eval_imm_u32(&inst->operands[1]);
                if (inst->flags & PIR_FLAG_TRAP) {
                    if (sh >= bits) { emit(c, minst_make(MI_T2_TRAP, 4u, loc)); return; }
                } else {
                    sh &= (bits - 1u);
                }
                if (sh == 0u) { emit_copy(c, dst, lhs, 4u, loc); return; }
                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_T2_SHLI
                            : is_sar ? MI_T2_ASRI : MI_T2_LSRI;
                emit(c, minst_make_3(mop, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)sh)));
            } else {
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                if (inst->flags & PIR_FLAG_TRAP) {
                    MVReg lim = new_gp(c); emit_li(c, lim, bits, loc);
                    emit_trap_if_cmp(c, MCOND_CS, rhs, lim, loc);
                }
                MVReg shv = new_gp(c);
                emit(c, minst_make_3(MI_T2_ANDI, 4u, loc,
                    mop_vreg_def(shv), mop_vreg_use(rhs), mop_imm((int64_t)(bits - 1u))));

                MOpcode mop = (inst->op == PIR_OP_SHL) ? MI_T2_SHL
                            : is_sar ? MI_T2_ASR : MI_T2_LSR;
                emit(c, minst_make_3(mop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(shv)));
            }
            return;
        }

        case PIR_OP_CLZ: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            MVReg src = mat_ext(c, &inst->operands[0], w, false, loc);
            MVReg raw = (w < 4u) ? new_gp(c) : dst;
            MInst b = minst_make(MI_T2_BITOP, 4u, loc);
            b.aux_id = 0u; b.op_count = 2u; b.ops[0] = mop_vreg_def(raw); b.ops[1] = mop_vreg_use(src);
            emit(c, b);
            if (w < 4u) {
                emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(raw), mop_imm(-(int64_t)(32u - w * 8u))));
            }
            return;
        }

        case PIR_OP_CTZ: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            MVReg src = mat_ext(c, &inst->operands[0], w, false, loc);
            if (w < 4u) {
                MVReg sent = new_gp(c);
                emit(c, minst_make_3(MI_T2_ORI, 4u, loc,
                    mop_vreg_def(sent), mop_vreg_use(src), mop_imm((int64_t)(1u << (w * 8u)))));
                src = sent;
            }
            MInst b = minst_make(MI_T2_BITOP, 4u, loc);
            b.aux_id = 1u; b.op_count = 2u; b.ops[0] = mop_vreg_def(dst); b.ops[1] = mop_vreg_use(src);
            emit(c, b);
            return;
        }

        case PIR_OP_BSWAP: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            if (w == 1u) { emit_copy(c, dst, src, 4u, loc); return; }
            MInst b = minst_make(MI_T2_BITOP, w, loc);
            b.aux_id = 2u; b.op_count = 2u; b.ops[0] = mop_vreg_def(dst); b.ops[1] = mop_vreg_use(src);
            emit(c, b);
            return;
        }

        case PIR_OP_POPCNT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            MVReg src = mat_ext(c, &inst->operands[0], w, false, loc);
            MInst b = minst_make(MI_T2_BITOP, 4u, loc);
            b.aux_id = 4u; b.op_count = 2u; b.ops[0] = mop_vreg_def_ec(dst); b.ops[1] = mop_vreg_use(src);
            emit(c, b);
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

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = t2_val_width(inst->operands[0].type);
            MVReg ext_r = mat_ext(c, &inst->operands[0], sw, inst->op == PIR_OP_SEXT, loc);
            emit_copy(c, dst, ext_r, 4u, loc);
            return;
        }

        case PIR_OP_BITCAST: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            bool dst_fp = pir_isel_is_fp_type(inst->ty);
            bool src_fp = pir_isel_is_fp_type(inst->operands[0].type);
            if (!dst_fp && !src_fp) {
                emit_copy(c, dst, src, 4u, loc);
            } else if (dst_fp && src_fp) {
                emit_copy(c, dst, src, t2_val_width(inst->ty), loc);
            } else if (dst_fp && !src_fp) {
                /* i32 -> f32 */
                emit(c, minst_make_2(MI_T2_VMOV_G2S, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            } else {
                /* f32 -> i32 */
                emit(c, minst_make_2(MI_T2_VMOV_S2G, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            }
            return;
        }

        case PIR_OP_FADD:
        case PIR_OP_FSUB:
        case PIR_OP_FMUL:
        case PIR_OP_FDIV: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MOpcode mop = (inst->op == PIR_OP_FADD) ? MI_T2_FADD
                        : (inst->op == PIR_OP_FSUB) ? MI_T2_FSUB
                        : (inst->op == PIR_OP_FMUL) ? MI_T2_FMUL : MI_T2_FDIV;
            emit(c, minst_make_3(mop, w, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            return;
        }

        case PIR_OP_FNEG:
        case PIR_OP_FABS:
        case PIR_OP_FSQRT: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            MVReg src = mat_op(c, &inst->operands[0], loc);
            MOpcode fop = (inst->op == PIR_OP_FNEG) ? MI_T2_FNEG
                        : (inst->op == PIR_OP_FABS) ? MI_T2_FABS : MI_T2_FSQRT;
            emit(c, minst_make_2(fop, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_FPEXT:
        case PIR_OP_FPTRUNC: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_FCVT_F2F, t2_val_width(inst->ty), loc,
                mop_vreg_def(dst), mop_vreg_use(src)));
            return;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            bool is_s = (inst->op == PIR_OP_SITOFP);
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t sw = t2_val_width(inst->operands[0].type);
            MVReg src = mat_ext(c, &inst->operands[0], sw, is_s, loc);
            MInst f = minst_make(MI_T2_FCVT_I2F, t2_val_width(inst->ty), loc);
            f.is_signed = is_s;
            f.op_count  = 2u; f.ops[0] = mop_vreg_def(dst); f.ops[1] = mop_vreg_use(src);
            emit(c, f);
            return;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            bool is_s   = (inst->op == PIR_OP_FPTOSI);
            bool is_trp = (inst->flags & PIR_FLAG_TRAP) != 0u;
            bool is_sat = (inst->flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) == 0u;
            uint8_t dw  = t2_val_width(inst->ty);
            uint8_t fw  = t2_val_width(inst->operands[0].type);
            MVReg dst   = c->val_vreg[inst->results[0]];
            MVReg src   = mat_op(c, &inst->operands[0], loc);

            if (is_trp) {
                /* Promote f32 -> f64 so exclusive integer bounds are exact. */
                MVReg fd = src;
                if (fw == 4u) {
                    fd = new_fp(c, 8u);
                    emit(c, minst_make_2(MI_T2_FCVT_F2F, 8u, loc, mop_vreg_def(fd), mop_vreg_use(src)));
                }
                /* Trap on NaN: unordered or ne -> trap. */
                MVReg unord = new_gp(c);
                MInst fc = minst_make(MI_T2_FCMP_SET, 8u, loc);
                fc.op_count = 4u; fc.ops[0] = mop_vreg_def(unord);
                fc.ops[1] = mop_vreg_use(fd); fc.ops[2] = mop_vreg_use(fd);
                fc.ops[3] = mop_cond(MCOND_NE);
                fc.aux_id = 1u; /* unordered_true */
                emit(c, fc);
                emit_trap_if_nz(c, unord, loc);

                /* Truncation toward zero: valid iff lo_excl < fd < hi_excl (all exact in f64). */
                PirFptoiBounds b = pir_isel_fptoi_bounds(is_s, dw);
                MVReg v_lo = new_fp(c, 8u), v_hi = new_fp(c, 8u);
                emit_load_imm_fp(c, v_lo, b.lo_f64_bits, 8u, loc);
                emit_load_imm_fp(c, v_hi, b.hi_f64_bits, 8u, loc);

                MVReg bad_lo = new_gp(c), bad_hi = new_gp(c);
                emit(c, minst_make_4(MI_T2_FCMP_SET, 8u, loc,
                    mop_vreg_def(bad_lo), mop_vreg_use(fd), mop_vreg_use(v_lo), mop_cond(MCOND_LS)));
                emit_trap_if_nz(c, bad_lo, loc);

                emit(c, minst_make_4(MI_T2_FCMP_SET, 8u, loc,
                    mop_vreg_def(bad_hi), mop_vreg_use(fd), mop_vreg_use(v_hi), mop_cond(MCOND_GE)));
                emit_trap_if_nz(c, bad_hi, loc);
            }

            /* VFP vcvt.{s32,u32}.{f32,f64} natively saturates to 32-bit range & NaN->0! */
            MVReg raw = (dw < 4u && is_sat) ? new_gp(c) : dst;
            MInst cv = minst_make_2(MI_T2_FCVT_F2I, fw, loc, mop_vreg_def(raw), mop_vreg_use(src));
            cv.is_signed = is_s;
            cv.aux_id    = is_sat ? 1u : 0u;
            emit(c, cv);

            if (dw < 4u && is_sat) {
                uint32_t mn = is_s ? (dw == 1u ? 0xFFFFFF80u : 0xFFFF8000u) : 0u;
                uint32_t mx = is_s ? (dw == 1u ? 127u : 32767u) : (dw == 1u ? 255u : 65535u);
                MVReg rmn = new_gp(c), rmx = new_gp(c);
                emit_li(c, rmn, mn, loc); emit_li(c, rmx, mx, loc);
                MVReg c_lo = new_gp(c), t1 = new_gp(c), c_hi = new_gp(c);

                emit(c, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                    mop_vreg_def(c_lo), mop_vreg_use(raw), mop_vreg_use(rmn), mop_cond(is_s ? MCOND_LT : MCOND_CC)));
                emit(c, minst_make_4(MI_T2_SELECT, 4u, loc,
                    mop_vreg_def(t1), mop_vreg_use(c_lo), mop_vreg_use(rmn), mop_vreg_use(raw)));

                emit(c, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                    mop_vreg_def(c_hi), mop_vreg_use(t1), mop_vreg_use(rmx), mop_cond(is_s ? MCOND_GT : MCOND_HI)));
                emit(c, minst_make_4(MI_T2_SELECT, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(c_hi), mop_vreg_use(rmx), mop_vreg_use(t1)));
            }
            return;
        }

        case PIR_OP_CMP_EQ: case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t w = t2_val_width(inst->ty);
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            MVReg lhs = mat_ext(c, &inst->operands[0], w, is_s, loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                uint32_t raw = pir_isel_eval_imm_u32(&inst->operands[1]);
                uint32_t imm = (w == 1u) ? (is_s ? (uint32_t)(int32_t)(int8_t)raw  : (raw & 0xFFu))
                             : (w == 2u) ? (is_s ? (uint32_t)(int32_t)(int16_t)raw : (raw & 0xFFFFu))
                                         : raw;
                emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs),
                    mop_imm((int64_t)(int32_t)imm), mop_cond(pir_isel_icmp_to_mcond(inst->op))));
                return;
            }
            MVReg rhs = mat_ext(c, &inst->operands[1], w, is_s, loc);
            emit(c, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(pir_isel_icmp_to_mcond(inst->op))));
            return;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            MVReg dst = c->val_vreg[inst->results[0]];
            uint8_t fw = t2_val_width(inst->ty);
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            MCond cc = MCOND_EQ;
            uint32_t unord_true = 0u;
            if (inst->op == PIR_OP_FCMP_OEQ)      { cc = MCOND_EQ; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_OLT) { cc = MCOND_MI; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_OLE) { cc = MCOND_LS; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_OGT) { cc = MCOND_GT; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_OGE) { cc = MCOND_GE; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_UNE) { cc = MCOND_NE; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_ULT) { cc = MCOND_LT; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_ULE) { cc = MCOND_LE; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_UGT) { cc = MCOND_HI; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_UGE) { cc = MCOND_PL; unord_true = 0u; }
            else if (inst->op == PIR_OP_FCMP_ONE) { cc = MCOND_NE; unord_true = 2u; }
            else if (inst->op == PIR_OP_FCMP_UEQ) { cc = MCOND_EQ; unord_true = 1u; }
            MInst fc = minst_make_4(MI_T2_FCMP_SET, fw, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc));
            fc.aux_id   = unord_true;
            emit(c, fc);
            return;
        }

        case PIR_OP_SELECT: {
            MVReg dst  = c->val_vreg[inst->results[0]];
            if (c->is_fusion_root && c->is_fusion_root[iid] && inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                uint8_t cw = t2_val_width(cmp->ty);
                bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                             cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                MVReg lhs = mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                MOperand rop;
                if (cmp->operands[1].kind == PIR_OPER_IMM_INT) {
                    uint32_t raw = pir_isel_eval_imm_u32(&cmp->operands[1]);
                    uint32_t imm = (cw == 1u) ? (is_s ? (uint32_t)(int32_t)(int8_t)raw  : (raw & 0xFFu))
                                 : (cw == 2u) ? (is_s ? (uint32_t)(int32_t)(int16_t)raw : (raw & 0xFFFFu))
                                              : raw;
                    rop = mop_imm((int64_t)(int32_t)imm);
                } else {
                    rop = mop_vreg_use(mat_ext(c, &cmp->operands[1], cw, is_s, loc));
                }
                MVReg tv = mat_op(c, &inst->operands[1], loc);
                MVReg fv = mat_op(c, &inst->operands[2], loc);
                MInst cs = minst_make(MI_T2_CMP_SELECT, 4u, loc);
                cs.aux_id   = (uint32_t)pir_isel_icmp_to_mcond(cmp->op);
                cs.op_count = 5u;
                cs.ops[0]   = mop_vreg_def(dst);
                cs.ops[1]   = mop_vreg_use(lhs);
                cs.ops[2]   = rop;
                cs.ops[3]   = mop_vreg_use(tv);
                cs.ops[4]   = mop_vreg_use(fv);
                emit(c, cs);
                return;
            }
            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            if (pir_isel_is_fp_type(inst->ty)) {
                MInst sl = minst_make_4(MI_T2_FSELECT, t2_val_width(inst->ty), loc,
                    mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv));
                emit(c, sl);
            } else {
                emit(c, minst_make_4(MI_T2_SELECT, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv)));
            }
            return;
        }

        case PIR_OP_FENCE:
            emit(c, minst_make(MI_T2_DMB, 4u, loc));
            return;

        case PIR_OP_ATOMIC_LOAD: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_ATOMIC_LD, t2_val_width(inst->ty), loc,
                mop_vreg_def(dst), mop_vreg_use(ptr)));
            return;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_2(MI_T2_ATOMIC_ST, t2_val_width(inst->ty), loc,
                mop_vreg_use(val), mop_vreg_use(ptr)));
            return;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg dst = c->val_vreg[inst->results[0]];
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);

            /* Pin operands to r0..r2 via MI_PCOPY so r12/r11 scratches never collide with spills. */
            MVReg p_dst = new_gp(c); c->mf->vregs.data[p_dst].fixed_preg = T2_R0;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = T2_R1;
            MVReg p_val = new_gp(c); c->mf->vregs.data[p_val].fixed_preg = T2_R2;
            MPCopyEntry ents[2];
            ents[0].dst = p_ptr; ents[0].src_is_imm = false; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
            ents[1].dst = p_val; ents[1].src_is_imm = false; ents[1].src = val; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 2u);
            MInst pc = minst_make(MI_PCOPY, 4u, loc); pc.aux_id = pid; emit(c, pc);

            MInst ar = minst_make_3(MI_T2_ATOMIC_RMW, t2_val_width(inst->ty), loc,
                mop_vreg_def_ec(p_dst), mop_vreg_use(p_ptr), mop_vreg_use(p_val));
            ar.aux_id   = (uint32_t)inst->rmw_op;
            emit(c, ar);
            emit_copy(c, dst, p_dst, 4u, loc);
            return;
        }

        case PIR_OP_ATOMIC_CMPXCHG: {
            MVReg d_old = c->val_vreg[inst->results[0]];
            MVReg d_ok  = c->val_vreg[inst->results[1]];
            uint8_t w = t2_val_width(inst->ty);
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg exp = mat_ext(c, &inst->operands[1], w, false, loc);
            MVReg des = mat_op(c, &inst->operands[2], loc);

            /* Pin operands to r0..r4 via MI_PCOPY so r12 scratch never collides with spills. */
            MVReg p_old = new_gp(c); c->mf->vregs.data[p_old].fixed_preg = T2_R0;
            MVReg p_ok  = new_gp(c); c->mf->vregs.data[p_ok].fixed_preg  = T2_R1;
            MVReg p_ptr = new_gp(c); c->mf->vregs.data[p_ptr].fixed_preg = T2_R2;
            MVReg p_exp = new_gp(c); c->mf->vregs.data[p_exp].fixed_preg = T2_R3;
            MVReg p_des = new_gp(c); c->mf->vregs.data[p_des].fixed_preg = T2_R4;
            MPCopyEntry ents[3];
            ents[0].dst = p_ptr; ents[0].src_is_imm = false; ents[0].src = ptr; ents[0].rclass = MREG_CLASS_GP; ents[0].byte_size = 4u;
            ents[1].dst = p_exp; ents[1].src_is_imm = false; ents[1].src = exp; ents[1].rclass = MREG_CLASS_GP; ents[1].byte_size = 4u;
            ents[2].dst = p_des; ents[2].src_is_imm = false; ents[2].src = des; ents[2].rclass = MREG_CLASS_GP; ents[2].byte_size = 4u;
            uint32_t pid = mfunc_add_pcopy(c->mf, ents, 3u);
            MInst pc = minst_make(MI_PCOPY, 4u, loc); pc.aux_id = pid; emit(c, pc);

            MInst ac = minst_make(MI_T2_ATOMIC_CAS, w, loc);
            ac.op_count = 5u;
            ac.ops[0] = mop_vreg_def_ec(p_old);
            ac.ops[1] = mop_vreg_def_ec(p_ok);
            ac.ops[2] = mop_vreg_use(p_ptr);
            ac.ops[3] = mop_vreg_use(p_exp);
            ac.ops[4] = mop_vreg_use(p_des);
            emit(c, ac);
            emit_copy(c, d_old, p_old, 4u, loc);
            emit_copy(c, d_ok,  p_ok,  4u, loc);
            return;
        }

        case PIR_OP_CALL:
        case PIR_OP_CALL_INDIRECT:
            isel_call(c, inst, loc);
            return;

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(dst_mb)));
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
                    /* Check TST fusion: CMP_EQ/NE(AND(a, b/#imm), 0) */
                    if ((cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE) &&
                        t2_op_is_zero_int(&cmp->operands[1]) &&
                        cmp->operands[0].kind == PIR_OPER_VAL) {
                        PirInstId aiid = c->val_def_inst[cmp->operands[0].u.val];
                        if (aiid != PIR_INVALID_ID && c->inst_fused[aiid] &&
                            c->fn->insts.data[aiid].op == PIR_OP_AND) {
                            const PirInst *an = &c->fn->insts.data[aiid];
                            MVReg al = mat_op(c, &an->operands[0], loc);
                            MOperand ar = (an->operands[1].kind == PIR_OPER_IMM_INT)
                                          ? mop_imm((int64_t)(int32_t)pir_isel_eval_imm_u32(&an->operands[1]))
                                          : mop_vreg_use(mat_op(c, &an->operands[1], loc));
                            emit(c, minst_make_4(MI_T2_TST_BR, 4u, loc,
                                mop_vreg_use(al), ar,
                                mop_cond(cmp->op == PIR_OP_CMP_EQ ? MCOND_EQ : MCOND_NE),
                                mop_block(t_mb)));
                            emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));
                            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                            return;
                        }
                    }
                    uint8_t cw = t2_val_width(cmp->ty);
                    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                    MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                    MVReg lhs = mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                    if (cmp->operands[1].kind == PIR_OPER_IMM_INT) {
                        uint32_t raw = pir_isel_eval_imm_u32(&cmp->operands[1]);
                        uint32_t imm = (cw == 1u) ? (is_s ? (uint32_t)(int32_t)(int8_t)raw  : (raw & 0xFFu))
                                     : (cw == 2u) ? (is_s ? (uint32_t)(int32_t)(int16_t)raw : (raw & 0xFFFFu))
                                                  : raw;
                        if (imm == 0u && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE)) {
                            emit(c, minst_make_2(cmp->op == PIR_OP_CMP_EQ ? MI_T2_BR_Z : MI_T2_BR_NZ,
                                4u, loc, mop_vreg_use(lhs), mop_block(t_mb)));
                        } else {
                            emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                                mop_vreg_use(lhs), mop_imm((int64_t)(int32_t)imm),
                                mop_cond(cc), mop_block(t_mb)));
                        }
                    } else {
                        MVReg rhs = mat_ext(c, &cmp->operands[1], cw, is_s, loc);
                        emit(c, minst_make_4(MI_T2_BC, 4u, loc,
                            mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(t_mb)));
                    }
                    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    return;
                }
                if (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE) {
                    uint8_t fw = t2_val_width(cmp->ty);
                    MVReg lhs = mat_op(c, &cmp->operands[0], loc);
                    MVReg rhs = mat_op(c, &cmp->operands[1], loc);
                    MCond cc = MCOND_EQ;
                    if (cmp->op == PIR_OP_FCMP_OEQ)      cc = MCOND_EQ;
                    else if (cmp->op == PIR_OP_FCMP_OLT) cc = MCOND_MI;
                    else if (cmp->op == PIR_OP_FCMP_OLE) cc = MCOND_LS;
                    else if (cmp->op == PIR_OP_FCMP_OGT) cc = MCOND_GT;
                    else if (cmp->op == PIR_OP_FCMP_OGE) cc = MCOND_GE;
                    else if (cmp->op == PIR_OP_FCMP_UNE) cc = MCOND_NE;
                    else if (cmp->op == PIR_OP_FCMP_ULT) cc = MCOND_LT;
                    else if (cmp->op == PIR_OP_FCMP_ULE) cc = MCOND_LE;
                    else if (cmp->op == PIR_OP_FCMP_UGT) cc = MCOND_HI;
                    else if (cmp->op == PIR_OP_FCMP_UGE) cc = MCOND_PL;
                    emit(c, minst_make_4(MI_T2_FBC, fw, loc,
                        mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(t_mb)));
                    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    return;
                }
            }

            MVReg cond = mat_ext(c, &inst->operands[0], 1u, false, loc);
            emit(c, minst_make_2(MI_T2_BR_NZ, 4u, loc, mop_vreg_use(cond), mop_block(t_mb)));

            emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));

            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            return;
        }

        case PIR_OP_SWITCH: {
            uint8_t w = t2_val_width(inst->ty);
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
                    emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                        mop_vreg_def(idx), mop_vreg_use(val), mop_imm(-plan.min_val)));
                }
                emit(c, minst_make_2(MI_T2_SWITCH_TBL, 4u, loc, mop_vreg_use(idx), mop_jtable(jtid)));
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
                        emit(c, minst_make_2(MI_T2_BR_Z, 4u, loc, mop_vreg_use(val), mop_block(tgt)));
                    } else {
                        emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                            mop_vreg_use(val), mop_imm((int64_t)(int32_t)cv), mop_cond(MCOND_EQ), mop_block(tgt)));
                    }
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt);
                }
                emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            return;
        }

        case PIR_OP_RET: {
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_vreg != MVREG_NONE) {
                uint32_t rc = c->fn->cabi_ret.reg_count;
                if (rc > 4u) rc = 4u;
                bool ret_fp = (rc > 0u && pir_isel_is_fp_type(c->fn->cabi_ret.regs[0]));
                if (ret_fp && c->fn->cabi_ret.regs[0].u.scalar == PIR_SCALAR_F32) {
                    MVReg fvs[4];
                    for (uint32_t k = 0u; k < rc; ++k) {
                        fvs[k] = new_fp(c, 4u);
                        emit(c, minst_make_3(MI_T2_VLD, 4u, loc,
                            mop_vreg_def(fvs[k]), mop_vreg_use(c->multi_ret_vreg), mop_imm((int64_t)(k * 4u))));
                    }
                    uint32_t nd = (rc + 1u) / 2u;
                    MVReg pks[2] = { MVREG_NONE, MVREG_NONE };
                    for (uint32_t d = 0u; d < nd; ++d) {
                        if (d * 2u + 1u < rc) {
                            pks[d] = new_fp(c, 8u);
                            emit(c, minst_make_3(MI_T2_PACK_S2, 8u, loc,
                                mop_vreg_def_ec(pks[d]), mop_vreg_use(fvs[d * 2u]), mop_vreg_use(fvs[d * 2u + 1u])));
                        } else {
                            pks[d] = fvs[d * 2u];
                        }
                    }
                    for (uint32_t d = 0u; d < nd; ++d) {
                        uint8_t w = (d * 2u + 1u < rc) ? 8u : 4u;
                        emit(c, minst_make_2(MI_COPY, w, loc, mop_preg_def(T2_D(d)), mop_vreg_use(pks[d])));
                    }
                } else if (ret_fp) {
                    MVReg fvs[4];
                    for (uint32_t k = 0u; k < rc; ++k) {
                        fvs[k] = new_fp(c, 8u);
                        emit(c, minst_make_3(MI_T2_VLD, 8u, loc,
                            mop_vreg_def(fvs[k]), mop_vreg_use(c->multi_ret_vreg), mop_imm((int64_t)(k * 8u))));
                    }
                    for (uint32_t k = 0u; k < rc; ++k) {
                        emit(c, minst_make_2(MI_COPY, 8u, loc, mop_preg_def(T2_D(k)), mop_vreg_use(fvs[k])));
                    }
                } else {
                    MVReg gvs[4];
                    for (uint32_t k = 0u; k < rc; ++k) {
                        gvs[k] = new_gp(c);
                        emit(c, minst_make_3(MI_T2_LD, 4u, loc,
                            mop_vreg_def(gvs[k]), mop_vreg_use(c->multi_ret_vreg), mop_imm((int64_t)(k * 4u))));
                    }
                    for (uint32_t k = 0u; k < rc; ++k) {
                        emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(T2_GP(k)), mop_vreg_use(gvs[k])));
                    }
                }
            } else if (inst->operand_count >= 1u) {
                uint8_t rw = t2_val_width(c->fn->ret_type);
                if (pir_isel_is_fp_type(c->fn->ret_type)) {
                    MVReg rv = mat_op(c, &inst->operands[0], loc);
                    if (c->fn->is_variadic || !c->target->caps.has_hw_fp) {
                        if (rw == 8u) {
                            MVReg lo = new_gp(c), hi = new_gp(c);
                            emit(c, minst_make_3(MI_T2_VMOV_D2G, 8u, loc,
                                mop_vreg_def(lo), mop_vreg_def(hi), mop_vreg_use(rv)));
                            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(T2_R0), mop_vreg_use(lo)));
                            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(T2_R1), mop_vreg_use(hi)));
                        } else {
                            MVReg g = new_gp(c);
                            emit(c, minst_make_2(MI_T2_VMOV_S2G, 4u, loc, mop_vreg_def(g), mop_vreg_use(rv)));
                            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(T2_R0), mop_vreg_use(g)));
                        }
                    } else {
                        emit(c, minst_make_2(MI_COPY, rw, loc, mop_preg_def(T2_D(0)), mop_vreg_use(rv)));
                    }
                } else {
                    bool sext = (c->fn->attrs & PIR_FATTR_RET_SIGNEXT) != 0u;
                    MVReg rv = mat_ext(c, &inst->operands[0], rw, sext, loc);
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(T2_R0), mop_vreg_use(rv)));
                }
            }
            emit(c, minst_make(MI_T2_RET, 4u, loc));
            return;
        }

        case PIR_OP_ASSUME:
        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            return;

        case PIR_OP_TRAP:
        case PIR_OP_UNREACHABLE:
            emit(c, minst_make(MI_T2_TRAP, 4u, loc));
            return;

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
        case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
        case PIR_OP_ALLOCA: case PIR_OP_FIELD_PTR: case PIR_OP_ELEM_PTR:
        case PIR_OP_MEMCPY: case PIR_OP_MEMMOVE: case PIR_OP_MEMSET:
        case PIR_OP_VA_COPY: case PIR_OP_VA_ARG: case PIR_OP_VA_ARG_BUF:
        case PIR_OP_INVOKE: case PIR_OP_INVOKE_INDIRECT: case PIR_OP_RESUME:
            pir_diag_error(c->diag, inst->src_line, 0u,
                           "Thumb-2 ISel: unsupported LIR opcode %u", (unsigned)inst->op);
            c->ok = false;
            return;
    }
}

/* =========================================================================
 * Entry Function Driver
 * ========================================================================= */

static void thumb2_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    if (pir_isel_is_fp_type(ty)) {
        *out_rc = MREG_CLASS_FP; *out_bytes = t2_val_width(ty);
    } else {
        *out_rc = MREG_CLASS_GP; *out_bytes = 4u;
    }
}

bool pir_thumb2_isel_func(const PirModule *mod, const PirFunction *fn, uint32_t fn_index,
                          const PirTargetSpec *target, MFunc *out_mf, PirDiag *diag) {
    mfunc_init(out_mf, fn, fn_index, target);
    out_mf->is_variadic = fn->is_variadic;

    T2ISelCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod            = mod;
    ctx.fn             = fn;
    ctx.target         = target;
    ctx.mf             = out_mf;
    ctx.diag           = diag;
    ctx.ok             = true;
    ctx.multi_ret_vreg = MVREG_NONE;

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(out_mf, fn, thumb2_vreg_spec, true, PIR_ISEL_ALLOCA_BY_INST, 4u, &maps);
    ctx.val_vreg    = maps.val_vreg;
    ctx.alloca_slot = maps.alloca_slot;
    ctx.blk_map     = maps.blk_map;
    t2_analyze_fusion(&ctx);

    ctx.cur_mblk = ctx.blk_map[0];

    /* Emit entry parameter materialization. */
    uint32_t first_p = 0u;
    if (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && fn->param_count >= 1u) {
        uint64_t rsz = fn->cabi_ret.agg_size > 0u ? fn->cabi_ret.agg_size : 16u;
        uint32_t ral = fn->cabi_ret.agg_align >= 4u ? fn->cabi_ret.agg_align : 4u;
        uint32_t rslot = mfunc_add_slot(out_mf, rsz, ral, false);
        ctx.multi_ret_vreg = ctx.val_vreg[fn->params[0].val_id];
        emit(&ctx, minst_make_3(MI_FRAME_ADDR, 4u, 0u,
            mop_vreg_def(ctx.multi_ret_vreg), mop_slot(rslot), mop_imm(0)));
        first_p = 1u;
    }

    uint32_t np = (fn->param_count > first_p) ? (fn->param_count - first_p) : 0u;
    if (np > 0u) {
        bool     *p_fp = (bool *)calloc(np, sizeof(bool));
        uint8_t  *p_w  = (uint8_t *)calloc(np, sizeof(uint8_t));
        uint32_t *p_al = (uint32_t *)calloc(np, sizeof(uint32_t));
        bool     *p_fs = (bool *)calloc(np, sizeof(bool));
        uint8_t  *p_gw = (uint8_t *)calloc(np, sizeof(uint8_t));
        T2ArgLoc *ploc = (T2ArgLoc *)calloc(np, sizeof(T2ArgLoc));
        if (!p_fp || !p_w || !p_al || !p_fs || !p_gw || !ploc) abort();

        for (uint32_t i = 0u; i < np; ++i) {
            const PirParamDecl *pd = &fn->params[first_p + i];
            p_fp[i] = pir_isel_is_fp_type(pd->type);
            p_w[i]  = t2_val_width(pd->type);
            p_al[i] = pd->abi_stack_align;
            p_fs[i] = pd->abi_force_stack;
            p_gw[i] = pd->abi_group_words;
        }
        uint32_t gp_used = 0u;
        uint64_t raw_stk = 0u;
        (void)t2_plan_args(np, fn->is_variadic, target->caps.has_hw_fp,
                           p_fp, p_w, p_al, p_fs, p_gw, ploc, &gp_used, &raw_stk);
        out_mf->va_fixed_gp          = gp_used;
        out_mf->va_fixed_stack_bytes = raw_stk;

        /* 1. Capture GP register params first (r0..r3). */
        MVReg gp_cap[4] = { MVREG_NONE, MVREG_NONE, MVREG_NONE, MVREG_NONE };
        for (uint32_t r = 0u; r < 4u; ++r) {
            bool needed = false;
            for (uint32_t i = 0u; i < np; ++i) {
                if (ploc[i].gp_reg == (int8_t)r || ploc[i].gp_reg_hi == (int8_t)r) { needed = true; break; }
            }
            if (needed) {
                gp_cap[r] = new_gp(&ctx);
                emit(&ctx, minst_make_2(MI_COPY, 4u, 0u, mop_vreg_def(gp_cap[r]), mop_preg_use(T2_GP(r))));
            }
        }

        /* 2. Capture VFP register params (d0..d7) simultaneously before unpacking! */
        MVReg d_cap[8];
        uint8_t d_cap_w[8];
        for (uint32_t d = 0u; d < 8u; ++d) { d_cap[d] = MVREG_NONE; d_cap_w[d] = 0u; }
        for (uint32_t i = 0u; i < np; ++i) {
            if (ploc[i].vfp_s < 0) continue;
            uint32_t s = (uint32_t)ploc[i].vfp_s;
            uint32_t d = s / 2u;
            uint8_t need_w = (p_w[i] == 8u || (s & 1u) != 0u) ? 8u : 4u;
            if (need_w > d_cap_w[d]) d_cap_w[d] = need_w;
        }
        for (uint32_t d = 0u; d < 8u; ++d) {
            if (d_cap_w[d] > 0u) {
                d_cap[d] = new_fp(&ctx, d_cap_w[d]);
                emit(&ctx, minst_make_2(MI_COPY, d_cap_w[d], 0u,
                    mop_vreg_def(d_cap[d]), mop_preg_use(T2_D(d))));
            }
        }

        /* 3. Distribute captured regs & load incoming stack params. */
        for (uint32_t i = 0u; i < np; ++i) {
            const PirParamDecl *pd = &fn->params[first_p + i];
            MVReg dst = ctx.val_vreg[pd->val_id];
            if (ploc[i].gp_reg >= 0) {
                if (p_fp[i] && p_w[i] == 8u && ploc[i].gp_reg_hi >= 0) {
                    MInst mv = minst_make_3(MI_T2_VMOV_G2D, 8u, 0u,
                        mop_vreg_def(dst), mop_vreg_use(gp_cap[ploc[i].gp_reg]), mop_vreg_use(gp_cap[ploc[i].gp_reg_hi]));
                    emit(&ctx, mv);
                } else if (p_fp[i] && p_w[i] == 4u) {
                    emit(&ctx, minst_make_2(MI_T2_VMOV_G2S, 4u, 0u,
                        mop_vreg_def(dst), mop_vreg_use(gp_cap[ploc[i].gp_reg])));
                } else {
                    emit_copy(&ctx, dst, gp_cap[ploc[i].gp_reg], 4u, 0u);
                }
            } else if (ploc[i].vfp_s >= 0) {
                uint32_t s = (uint32_t)ploc[i].vfp_s;
                uint32_t d = s / 2u;
                if (p_w[i] == 8u) {
                    emit_copy(&ctx, dst, d_cap[d], 8u, 0u);
                } else if (d_cap_w[d] == 4u && (s & 1u) == 0u) {
                    emit_copy(&ctx, dst, d_cap[d], 4u, 0u);
                } else {
                    MInst up = minst_make_2(MI_T2_UNPACK_S, 4u, 0u, mop_vreg_def(dst), mop_vreg_use(d_cap[d]));
                    up.aux_width = (uint8_t)(s & 1u);
                    emit(&ctx, up);
                }
            } else if (ploc[i].soff >= 0) {
                emit(&ctx, minst_make_2(MI_LOAD_INARG, ploc[i].byte_size, 0u,
                    mop_vreg_def(dst), mop_imm(ploc[i].soff)));
            }
        }

        free(p_fp); free(p_w); free(p_al); free(p_fs); free(p_gw); free(ploc);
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
    pir_isel_free_func_maps(&maps);
    return ctx.ok;
}
