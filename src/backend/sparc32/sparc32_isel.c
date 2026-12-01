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

    /* Hidden multi-reg return buffer vreg (for i64 returns in %i0:%i1). */
    MVReg     multi_ret_vreg;
    /* Hidden sret pointer vreg (for PIR_CABI_RET_SRET_X8 at [%fp+64]). */
    MVReg     sret_ptr_vreg;

    /* O(N) fusion & value-use metadata */
    PirInstId *val_def_inst;
    uint32_t  *val_def_blk;
    uint32_t  *val_uses;
    uint8_t   *inst_fused;
    uint8_t   *is_fusion_root;
    uint8_t   *load_signed_ext;
} Sparc32ISelCtx;

static bool sparc32_fits_simm13(int64_t v) {
    return v >= -4096 && v <= 4095;
}

static MCond sparc32_swap_cond(MCond cc) {
    switch ((unsigned)cc) {
        case MCOND_LT: return MCOND_GT;
        case MCOND_LE: return MCOND_GE;
        case MCOND_GT: return MCOND_LT;
        case MCOND_GE: return MCOND_LE;
        case MCOND_CC: return MCOND_HI;
        case MCOND_LS: return MCOND_CS;
        case MCOND_HI: return MCOND_CC;
        case MCOND_CS: return MCOND_LS;
        default:       return cc;
    }
}

static bool sparc32_op_is_zero_int(const PirOperand *op) {
    return op->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u32(op) == 0u;
}

static int64_t sparc32_ext_imm32(const PirOperand *op, uint8_t w, bool is_signed) {
    uint32_t raw = pir_isel_eval_imm_u32(op);
    uint32_t v = (w == 1u) ? (is_signed ? (uint32_t)(int32_t)(int8_t)raw  : (raw & 0xFFu))
               : (w == 2u) ? (is_signed ? (uint32_t)(int32_t)(int16_t)raw : (raw & 0xFFFFu))
                           : raw;
    return (int64_t)(int32_t)v;
}

static bool sparc32_mem_is_unaligned(bool is_fp, uint8_t w, uint32_t align) {
    if (is_fp) return align > 0u && align < 4u;
    return align > 0u && align < w;
}

static bool sparc32_disp_fits(bool is_fp, uint8_t w, int64_t disp) {
    if (is_fp && w == 8u) return disp >= -4096 && disp <= 4091;
    return sparc32_fits_simm13(disp);
}

static uint8_t sparc_val_width(PirType ty) {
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

static void emit(Sparc32ISelCtx *c, MInst ins) {
    mblock_push(&c->mf->blocks.data[c->cur_mblk], ins);
}

static MVReg new_gp(Sparc32ISelCtx *c) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_GP, 4u);
}

static MVReg new_fp(Sparc32ISelCtx *c, uint8_t bytes) {
    return mfunc_new_vreg(c->mf, MREG_CLASS_FP, bytes);
}

static void emit_li(Sparc32ISelCtx *c, MVReg dst, uint32_t val, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_LI, 4u, loc, mop_vreg_def(dst), mop_imm((int64_t)(int32_t)val)));
}

static void emit_copy(Sparc32ISelCtx *c, MVReg dst, MVReg src, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_COPY, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
}

static void emit_ext(Sparc32ISelCtx *c, MVReg dst, MVReg src, uint8_t from_w, bool is_signed, uint32_t loc) {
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

static void emit_sym_addr(Sparc32ISelCtx *c, MVReg dst, const char *name, int64_t offset, uint32_t loc) {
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

static void emit_load_imm_fp(Sparc32ISelCtx *c, MVReg dst, uint64_t bits, uint8_t w, uint32_t loc) {
    emit(c, minst_make_2(MI_T2_LOAD_IMM_FP, w, loc, mop_vreg_def(dst), mop_imm((int64_t)bits)));
}

static MVReg mat_op(Sparc32ISelCtx *c, const PirOperand *op, uint32_t loc) {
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

static bool sparc32_is_already_zext_subword(const Sparc32ISelCtx *c, const PirOperand *op, uint8_t w) {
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
            return !pir_isel_is_fp_type(d->ty) && sparc_val_width(d->ty) <= w && !c->load_signed_ext[diid];
        case PIR_OP_ATOMIC_LOAD:
            return sparc_val_width(d->ty) <= w;
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE: case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE: case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            return true;
        case PIR_OP_ZEXT:
            return sparc_val_width(d->operands[0].type) <= w;
        case PIR_OP_TRUNC:
            return sparc_val_width(d->ty) <= w;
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

static bool sparc32_is_already_sext_subword(const Sparc32ISelCtx *c, const PirOperand *op, uint8_t w) {
    if (w != 1u && w != 2u) return false;
    if (op->kind != PIR_OPER_VAL || !c->val_def_inst) return false;
    PirInstId diid = c->val_def_inst[op->u.val];
    if (diid == PIR_INVALID_ID) return false;
    const PirInst *d = &c->fn->insts.data[diid];
    return d->op == PIR_OP_LOAD && !pir_isel_is_fp_type(d->ty) &&
           c->load_signed_ext[diid] != 0u && sparc_val_width(d->ty) == w;
}

static bool sparc32_op_needs_ext(const Sparc32ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed) {
    if (w >= 4u || op->kind == PIR_OPER_IMM_INT) return false;
    if (!is_signed && sparc32_is_already_zext_subword(c, op, w)) return false;
    if (is_signed && sparc32_is_already_sext_subword(c, op, w)) return false;
    return true;
}

static MVReg mat_ext(Sparc32ISelCtx *c, const PirOperand *op, uint8_t w, bool is_signed, uint32_t loc) {
    if (w < 4u && op->kind == PIR_OPER_IMM_INT) {
        MVReg r = new_gp(c);
        emit_li(c, r, (uint32_t)(int32_t)sparc32_ext_imm32(op, w, is_signed), loc);
        return r;
    }
    if (w < 4u && !is_signed && sparc32_is_already_zext_subword(c, op, w)) {
        return mat_op(c, op, loc);
    }
    if (w < 4u && is_signed && sparc32_is_already_sext_subword(c, op, w)) {
        return mat_op(c, op, loc);
    }
    MVReg v = mat_op(c, op, loc);
    if (w >= 4u) return v;
    MVReg e = new_gp(c);
    emit_ext(c, e, v, w, is_signed, loc);
    return e;
}

static bool sparc32_can_fuse_cmp_select(const Sparc32ISelCtx *c, const PirInst *sel, const PirInst *cmp) {
    if (pir_isel_is_fp_type(sel->ty)) return false;
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U) return false;
    uint8_t cw = sparc_val_width(cmp->operands[0].type);
    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);

    bool op1_imm = (cmp->operands[1].kind == PIR_OPER_IMM_INT &&
                    sparc32_fits_simm13(sparc32_ext_imm32(&cmp->operands[1], cw, is_s)));
    bool op0_imm = (!op1_imm && cmp->operands[0].kind == PIR_OPER_IMM_INT &&
                    sparc32_fits_simm13(sparc32_ext_imm32(&cmp->operands[0], cw, is_s)));
    const PirOperand *lhs_op = op0_imm ? &cmp->operands[1] : &cmp->operands[0];
    const PirOperand *rhs_op = op0_imm ? &cmp->operands[0] : &cmp->operands[1];
    bool rhs_is_imm = (op1_imm || op0_imm);

    PirValueId seen[4];
    uint32_t nseen = 0u;
    uint32_t distinct = 0u;

    /* Helper lambda-style accounting for each GP operand */
    const PirOperand *gp_ops[4];
    bool gp_fresh[4];
    uint32_t ngp = 0u;

    gp_ops[ngp] = lhs_op;
    gp_fresh[ngp] = sparc32_op_needs_ext(c, lhs_op, cw, is_s);
    ngp++;

    if (!rhs_is_imm) {
        gp_ops[ngp] = rhs_op;
        gp_fresh[ngp] = sparc32_op_needs_ext(c, rhs_op, cw, is_s);
        ngp++;
    }

    const PirOperand *tv = &sel->operands[1];
    if (!(tv->kind == PIR_OPER_IMM_INT && sparc32_fits_simm13((int64_t)(int32_t)pir_isel_eval_imm_u32(tv)))) {
        gp_ops[ngp] = tv;
        gp_fresh[ngp] = false;
        ngp++;
    }

    const PirOperand *fv = &sel->operands[2];
    if (!(fv->kind == PIR_OPER_IMM_INT && sparc32_fits_simm13((int64_t)(int32_t)pir_isel_eval_imm_u32(fv)))) {
        gp_ops[ngp] = fv;
        gp_fresh[ngp] = false;
        ngp++;
    }

    for (uint32_t k = 0u; k < ngp; ++k) {
        if (gp_fresh[k] || gp_ops[k]->kind != PIR_OPER_VAL) {
            distinct++;
            continue;
        }
        PirValueId v = gp_ops[k]->u.val;
        bool dup = false;
        for (uint32_t m = 0u; m < nseen; ++m) {
            if (seen[m] == v) { dup = true; break; }
        }
        if (!dup) {
            if (nseen < 4u) seen[nseen++] = v;
            distinct++;
        }
    }
    return distinct <= 3u;
}

static void sparc32_analyze_fusion(Sparc32ISelCtx *c) {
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

    /* Pass 2a: sext(aligned load i8/i16) -> ldsb/ldsh */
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
                    uint8_t lw = sparc_val_width(ld->ty);
                    if (ld->op == PIR_OP_LOAD && !pir_isel_is_fp_type(ld->ty) &&
                        lw < 4u && !sparc32_mem_is_unaligned(false, lw, ld->align)) {
                        c->load_signed_ext[liid] = 1u;
                    }
                }
            }
        }
    }

    /* Pass 2b: mem address folding, cmp/fcmp+br, cmp+select */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *inst = &fn->insts.data[iid];

            if (inst->op == PIR_OP_LOAD || inst->op == PIR_OP_STORE) {
                PirType mty = (inst->op == PIR_OP_LOAD) ? inst->ty : inst->operands[0].type;
                bool is_fp  = pir_isel_is_fp_type(mty);
                uint8_t mw  = sparc_val_width(mty);
                if (!sparc32_mem_is_unaligned(is_fp, mw, inst->align)) {
                    const PirOperand *pop = (inst->op == PIR_OP_LOAD) ? &inst->operands[0] : &inst->operands[1];
                    if (pop->kind == PIR_OPER_VAL) {
                        PirValueId pv = pop->u.val;
                        PirInstId piid = c->val_def_inst[pv];
                        if (piid != PIR_INVALID_ID) {
                            const PirInst *pi = &fn->insts.data[piid];
                            if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                                c->alloca_slot[pv] != UINT32_MAX) {
                                ptr_folded[piid]++;
                            } else if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                                       pi->operands[1].kind == PIR_OPER_IMM_INT) {
                                int64_t imm = (int64_t)(int32_t)pir_isel_eval_imm_u32(&pi->operands[1]);
                                if (sparc32_disp_fits(is_fp, mw, imm)) {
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
                    if ((cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) ||
                        (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE)) {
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
                    if (sparc32_can_fuse_cmp_select(c, inst, cmp)) {
                        c->inst_fused[ciid]    = 1u;
                        c->is_fusion_root[iid] = 1u;
                    }
                }
            }
        }
    }

    /* Pass 2c: suppress PTR_ADD & ALLOCA_PTR whose every use folded into LOAD/STORE. */
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        const PirInst *inst = &fn->insts.data[iid];
        if (inst->op == PIR_OP_PTR_ADD && inst->results[0] != PIR_INVALID_ID &&
            c->val_uses[inst->results[0]] > 0u &&
            ptr_folded[iid] == c->val_uses[inst->results[0]]) {
            c->inst_fused[iid] = 1u;
            if (inst->operands[0].kind == PIR_OPER_VAL &&
                inst->operands[1].kind == PIR_OPER_IMM_INT) {
                PirValueId bv = inst->operands[0].u.val;
                PirInstId biid = c->val_def_inst[bv];
                if (biid != PIR_INVALID_ID && fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                    c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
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

static void sparc32_free_fusion(Sparc32ISelCtx *c) {
    free(c->val_def_inst);
    free(c->val_def_blk);
    free(c->val_uses);
    free(c->inst_fused);
    free(c->is_fusion_root);
    free(c->load_signed_ext);
    c->val_def_inst    = NULL;
    c->val_def_blk     = NULL;
    c->val_uses        = NULL;
    c->inst_fused      = NULL;
    c->is_fusion_root  = NULL;
    c->load_signed_ext = NULL;
}

static void emit_trap_if_z(Sparc32ISelCtx *c, MVReg cond, uint32_t loc) {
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

static void emit_trap_if_cmpi(Sparc32ISelCtx *c, MCond cc, MVReg lhs, int64_t imm, uint32_t loc) {
    uint32_t trap_mb = mfunc_new_block(c->mf, NULL);
    uint32_t cont_mb = mfunc_new_block(c->mf, NULL);

    emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
        mop_vreg_use(lhs), mop_imm(imm), mop_cond(cc), mop_block(trap_mb)));
    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(cont_mb)));

    mfunc_add_edge(c->mf, c->cur_mblk, trap_mb);
    mfunc_add_edge(c->mf, c->cur_mblk, cont_mb);

    c->cur_mblk = trap_mb;
    emit(c, minst_make(MI_T2_TRAP, 4u, loc));

    c->cur_mblk = cont_mb;
}

static void emit_trap_if_nz(Sparc32ISelCtx *c, MVReg cond, uint32_t loc) {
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

static void emit_trap_if_cmp(Sparc32ISelCtx *c, MCond cc, MVReg lhs, MVReg rhs, uint32_t loc) {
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
 * Block-Parameter Parallel Copies & Edge Splitting
 * ========================================================================= */

static MVReg mat_op_cb(void *ctx, const PirOperand *op, uint32_t loc) {
    return mat_op((Sparc32ISelCtx *)ctx, op, loc);
}

static void emit_branch_pcopy(Sparc32ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    pir_isel_emit_branch_pcopy(c->mf, c->fn, c->cur_mblk, c->val_vreg, bt, loc, mat_op_cb, c);
}

static uint32_t resolve_edge_target(Sparc32ISelCtx *c, const PirBranchTarget *bt, uint32_t loc) {
    return pir_isel_resolve_edge_target(c->mf, c->fn, c->blk_map, &c->cur_mblk,
                                        c->val_vreg, bt, MI_T2_B, loc, mat_op_cb, c);
}

/* =========================================================================
 * Call Lowering (Direct & Indirect, SysV SPARCv8)
 * ========================================================================= */

static void isel_call(Sparc32ISelCtx *c, const PirInst *inst, uint32_t loc) {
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
        bool is_fp = pir_isel_is_fp_type(aop->type);
        uint8_t w  = sparc_val_width(aop->type);
        uint32_t pi = (is_multi_ret || is_sret) ? (i + 1u) : i;
        (void)eff_fixed; (void)is_variadic;

        if (is_fp && w == 4u) {
            MVReg gw = new_gp(c);
            emit(c, minst_make_2(MI_T2_VMOV_S2G, 4u, loc, mop_vreg_def(gw), mop_vreg_use(v)));
            words[nwords++] = gw;
        } else if (is_fp && w == 8u) {
            MVReg hi = new_gp(c);
            MVReg lo = new_gp(c);
            emit(c, minst_make_3(MI_T2_VMOV_D2G, 8u, loc,
                mop_vreg_def(hi), mop_vreg_def(lo), mop_vreg_use(v)));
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
        emit(c, minst_make_2(MI_STORE_OUTARG, 4u, loc, mop_vreg_use(ret_buf), mop_imm(-28)));
    }

    /* 2. Store overflow arguments (word 6+) at [%sp + 92 + (k-6)*4]. */
    for (uint32_t k = 6u; k < nwords; ++k) {
        emit(c, minst_make_2(MI_STORE_OUTARG, 4u, loc,
            mop_vreg_use(words[k]), mop_imm((int64_t)((k - 6u) * 4u))));
    }

    /* 3. Copy words 0..5 into fixed %o0..%o5 right before the call. */
    uint32_t reg_words = nwords < 6u ? nwords : 6u;
    for (uint32_t k = 0u; k < reg_words; ++k) {
        emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(SPARC_O(k)), mop_vreg_use(words[k])));
    }

    uint32_t sret_unimp = is_sret ? (1u + (uint32_t)(cabi_ret.agg_size & 0xFFFu)) : 0u;
    if (is_ind) {
        MInst ci = minst_make_1(MI_T2_CALL_IND, 4u, loc, mop_vreg_use(ind_target));
        ci.is_call  = true;
        ci.aux_id   = sret_unimp;
        emit(c, ci);
    } else {
        MInst cl = minst_make_1(MI_T2_CALL, 4u, loc,
            mop_sym(inst->operands[0].u.sym.name, 0, true, false, false));
        cl.is_call  = true;
        cl.aux_id   = sret_unimp;
        emit(c, cl);
    }

    /* 4. Capture return value(s) */
    if (is_multi_ret && ret_buf != MVREG_NONE) {
        /* Big-endian 64-bit i64 return in %o0:%o1 (%o0=hi at +0, %o1=lo at +4). */
        MVReg r0 = new_gp(c);
        MVReg r1 = new_gp(c);
        emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(r0), mop_preg_use(SPARC_O0)));
        emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(r1), mop_preg_use(SPARC_O1)));

        emit(c, minst_make_3(MI_T2_ST, 4u, loc, mop_vreg_use(r0), mop_vreg_use(ret_buf), mop_imm(0)));
        emit(c, minst_make_3(MI_T2_ST, 4u, loc, mop_vreg_use(r1), mop_vreg_use(ret_buf), mop_imm(4)));
    } else if (inst->results[0] != PIR_INVALID_ID) {
        MVReg dst = c->val_vreg[inst->results[0]];
        if (pir_isel_is_fp_type(ret_ty)) {
            uint8_t fw = sparc_val_width(ret_ty);
            if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) {
                c->mf->vregs.data[dst].hint_preg = SPARC_F(0u);
            }
            emit(c, minst_make_2(MI_COPY, fw, loc, mop_vreg_def(dst), mop_preg_use(SPARC_F(0u))));
        } else {
            if (c->mf->vregs.data[dst].hint_preg == MREG_NONE) {
                c->mf->vregs.data[dst].hint_preg = SPARC_O0;
            }
            emit(c, minst_make_2(MI_COPY, 4u, loc, mop_vreg_def(dst), mop_preg_use(SPARC_O0)));
        }
    }

    free(words);
}

/* =========================================================================
 * Instruction Selection Per LIR Instruction
 * ========================================================================= */

static void isel_inst(Sparc32ISelCtx *c, PirInstId iid, const PirInst *inst) {
    if (c->inst_fused && c->inst_fused[iid]) return;
    uint32_t loc = inst->loc_idx;
    MVReg dst = (inst->results[0] != PIR_INVALID_ID) ? c->val_vreg[inst->results[0]] : MVREG_NONE;
    uint8_t w = sparc_val_width(inst->ty);

    switch (inst->op) {
        case PIR_OP_CONST: {
            const PirOperand *op = &inst->operands[0];
            if (op->kind == PIR_OPER_IMM_FLOAT ||
                (op->kind == PIR_OPER_UNDEF && pir_isel_is_fp_type(inst->ty))) {
                emit_load_imm_fp(c, dst, op->kind == PIR_OPER_IMM_FLOAT ? op->u.imm_float.bits : 0u, w, loc);
            } else if (op->kind == PIR_OPER_SYM) {
                emit_sym_addr(c, dst, op->u.sym.name, op->u.sym.offset, loc);
            } else {
                emit_li(c, dst, pir_isel_eval_imm_u32(op), loc);
            }
            break;
        }

        case PIR_OP_ADDR:
            emit_sym_addr(c, dst, inst->operands[0].u.sym.name, inst->operands[0].u.sym.offset, loc);
            break;

        case PIR_OP_ALLOCA_PTR: {
            uint32_t slot = c->alloca_slot[inst->results[0]];
            emit(c, minst_make_3(MI_FRAME_ADDR, 4u, loc, mop_vreg_def(dst), mop_slot(slot), mop_imm(0)));
            break;
        }

        case PIR_OP_ALLOCA_DYN: {
            MVReg sz = mat_op(c, &inst->operands[0], loc);
            uint32_t al = inst->align > 8u ? inst->align : 8u;
            emit(c, minst_make_3(MI_T2_ADJ_SP, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(sz), mop_imm((int64_t)al)));
            c->mf->has_alloca_dyn = true;
            break;
        }

        case PIR_OP_STACKSAVE: {
            emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_vreg_def(dst), mop_preg_use(SPARC_SP)));
            break;
        }

        case PIR_OP_STACKRESTORE: {
            MVReg sv = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_MOV, 4u, loc, mop_preg_def(SPARC_SP), mop_vreg_use(sv)));
            c->mf->has_alloca_dyn = true;
            break;
        }

        case PIR_OP_PTR_ADD: {
            MVReg base = mat_op(c, &inst->operands[0], loc);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t off = (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (off == 0) {
                    emit_copy(c, dst, base, 4u, loc);
                } else {
                    MInst ad = minst_make_3(MI_T2_ADDI, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(base), mop_imm(off));
                    emit(c, ad);
                }
            } else {
                MVReg off = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(MI_T2_ADD, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(base), mop_vreg_use(off)));
            }
            break;
        }

        case PIR_OP_LOAD: {
            bool is_fp = pir_isel_is_fp_type(inst->ty);
            bool is_s  = (!is_fp && c->load_signed_ext && c->load_signed_ext[iid] != 0u);
            uint8_t al = (inst->align > 0u && inst->align < 16u) ? (uint8_t)inst->align : 0u;
            if (!sparc32_mem_is_unaligned(is_fp, w, inst->align) &&
                inst->operands[0].kind == PIR_OPER_VAL && c->val_def_inst) {
                PirValueId pv = inst->operands[0].u.val;
                PirInstId piid = c->val_def_inst[pv];
                if (piid != PIR_INVALID_ID) {
                    const PirInst *pi = &c->fn->insts.data[piid];
                    if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                        c->alloca_slot[pv] != UINT32_MAX) {
                        MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                            mop_vreg_def(dst), mop_slot(c->alloca_slot[pv]), mop_imm(0));
                        ld.is_signed = is_s;
                        emit(c, ld);
                        break;
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_IMM_INT) {
                        int64_t imm = (int64_t)(int32_t)pir_isel_eval_imm_u32(&pi->operands[1]);
                        if (sparc32_disp_fits(is_fp, w, imm)) {
                            PirValueId bv = pi->operands[0].u.val;
                            PirInstId biid = c->val_def_inst[bv];
                            if (biid != PIR_INVALID_ID &&
                                c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                                MInst ld = minst_make_3(MI_LOAD_SLOT, w, loc,
                                    mop_vreg_def(dst), mop_slot(c->alloca_slot[bv]), mop_imm(imm));
                                ld.is_signed = is_s;
                                emit(c, ld);
                                break;
                            }
                            MVReg base = mat_op(c, &pi->operands[0], loc);
                            MInst ld = minst_make_3(is_fp ? MI_T2_VLD : MI_T2_LD, w, loc,
                                mop_vreg_def(dst), mop_vreg_use(base), mop_imm(imm));
                            ld.is_signed = is_s;
                            ld.aux_width = al;
                            emit(c, ld);
                            break;
                        }
                    }
                }
            }
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            if (is_fp) {
                MInst ld = minst_make_3(MI_T2_VLD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
                ld.aux_width = al;
                emit(c, ld);
            } else {
                MInst ld = minst_make_3(MI_T2_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr), mop_imm(0));
                ld.is_signed = is_s;
                ld.aux_width = al;
                emit(c, ld);
            }
            break;
        }

        case PIR_OP_STORE: {
            bool is_fp = pir_isel_is_fp_type(inst->operands[0].type);
            uint8_t sw = sparc_val_width(inst->operands[0].type);
            uint8_t al = (inst->align > 0u && inst->align < 16u) ? (uint8_t)inst->align : 0u;
            bool store_g0 = (!is_fp && sparc32_op_is_zero_int(&inst->operands[0])) ||
                            (is_fp && sw == 4u && inst->operands[0].kind == PIR_OPER_IMM_FLOAT &&
                             (inst->operands[0].u.imm_float.bits & 0xFFFFFFFFu) == 0u);
            MOperand val_op = store_g0 ? mop_preg_use(SPARC_G0)
                                       : mop_vreg_use(mat_op(c, &inst->operands[0], loc));
            bool emit_fp_st = is_fp && !store_g0;

            if (!sparc32_mem_is_unaligned(is_fp, sw, inst->align) &&
                inst->operands[1].kind == PIR_OPER_VAL && c->val_def_inst) {
                PirValueId pv = inst->operands[1].u.val;
                PirInstId piid = c->val_def_inst[pv];
                if (piid != PIR_INVALID_ID) {
                    const PirInst *pi = &c->fn->insts.data[piid];
                    if (pi->op == PIR_OP_ALLOCA_PTR && c->alloca_slot &&
                        c->alloca_slot[pv] != UINT32_MAX) {
                        emit(c, minst_make_3(MI_STORE_SLOT, sw, loc,
                            val_op, mop_slot(c->alloca_slot[pv]), mop_imm(0)));
                        break;
                    }
                    if (pi->op == PIR_OP_PTR_ADD && pi->operands[0].kind == PIR_OPER_VAL &&
                        pi->operands[1].kind == PIR_OPER_IMM_INT) {
                        int64_t imm = (int64_t)(int32_t)pir_isel_eval_imm_u32(&pi->operands[1]);
                        if (sparc32_disp_fits(is_fp, sw, imm)) {
                            PirValueId bv = pi->operands[0].u.val;
                            PirInstId biid = c->val_def_inst[bv];
                            if (biid != PIR_INVALID_ID &&
                                c->fn->insts.data[biid].op == PIR_OP_ALLOCA_PTR &&
                                c->alloca_slot && c->alloca_slot[bv] != UINT32_MAX) {
                                emit(c, minst_make_3(MI_STORE_SLOT, sw, loc,
                                    val_op, mop_slot(c->alloca_slot[bv]), mop_imm(imm)));
                                break;
                            }
                            MVReg base = mat_op(c, &pi->operands[0], loc);
                            MInst st = minst_make_3(emit_fp_st ? MI_T2_VST : MI_T2_ST, sw, loc,
                                val_op, mop_vreg_use(base), mop_imm(imm));
                            st.aux_width = al;
                            emit(c, st);
                            break;
                        }
                    }
                }
            }
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            MInst st = minst_make_3(emit_fp_st ? MI_T2_VST : MI_T2_ST, sw, loc,
                val_op, mop_vreg_use(ptr), mop_imm(0));
            st.aux_width = al;
            emit(c, st);
            break;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB: {
            bool is_add = (inst->op == PIR_OP_ADD);
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                if (!is_add && sparc32_op_is_zero_int(&inst->operands[0])) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_2(MI_T2_NEG, 4u, loc, mop_vreg_def(dst), mop_vreg_use(rhs)));
                    break;
                }
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    int64_t imm = (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                    MVReg lhs = mat_op(c, &inst->operands[0], loc);
                    if (imm == 0) {
                        emit_copy(c, dst, lhs, 4u, loc);
                        break;
                    }
                    if (is_add && sparc32_fits_simm13(imm)) {
                        emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                        break;
                    }
                    if (!is_add && sparc32_fits_simm13(-imm)) {
                        emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(-imm)));
                        break;
                    }
                    if (!is_add && sparc32_fits_simm13(imm)) {
                        emit(c, minst_make_3(MI_T2_SUB, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                        break;
                    }
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                    break;
                }
                if (is_add && inst->operands[0].kind == PIR_OPER_IMM_INT) {
                    int64_t imm = (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[0]);
                    if (imm == 0) {
                        MVReg rhs = mat_op(c, &inst->operands[1], loc);
                        emit_copy(c, dst, rhs, 4u, loc);
                        break;
                    }
                    if (sparc32_fits_simm13(imm)) {
                        MVReg rhs = mat_op(c, &inst->operands[1], loc);
                        emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(rhs), mop_imm(imm)));
                        break;
                    }
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                MInst op = minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs));
                emit(c, op);
            } else if (trap_u) {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, false, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                MVReg raw = new_gp(c);
                emit(c, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                    mop_vreg_def(raw), mop_vreg_use(lhs), mop_vreg_use(rhs)));

                if (is_add && w == 1u) {
                    emit_trap_if_cmpi(c, MCOND_HI, raw, 255, loc);
                } else if (is_add && w == 2u) {
                    MVReg lim = new_gp(c); emit_li(c, lim, 0xFFFFu, loc);
                    emit_trap_if_cmp(c, MCOND_HI, raw, lim, loc);
                } else if (is_add) {
                    emit_trap_if_cmp(c, MCOND_CC, raw, lhs, loc);
                } else {
                    emit_trap_if_cmp(c, MCOND_CC, lhs, rhs, loc);
                }
                emit_copy(c, dst, raw, 4u, loc);
            } else {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, true, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, true, loc);
                MVReg raw = new_gp(c);
                emit(c, minst_make_3(is_add ? MI_T2_ADD : MI_T2_SUB, 4u, loc,
                    mop_vreg_def(raw), mop_vreg_use(lhs), mop_vreg_use(rhs)));

                if (w < 4u) {
                    MVReg er = new_gp(c);
                    emit_ext(c, er, raw, w, true, loc);
                    emit_trap_if_cmp(c, MCOND_NE, er, raw, loc);
                } else {
                    MVReg t1 = new_gp(c);
                    emit(c, minst_make_3(MI_T2_XOR, 4u, loc,
                        mop_vreg_def(t1), mop_vreg_use(raw), mop_vreg_use(lhs)));
                    MVReg t2 = new_gp(c);
                    emit(c, minst_make_3(MI_T2_XOR, 4u, loc,
                        mop_vreg_def(t2), mop_vreg_use(is_add ? raw : lhs), mop_vreg_use(rhs)));
                    MVReg t3 = new_gp(c);
                    emit(c, minst_make_3(MI_T2_AND, 4u, loc,
                        mop_vreg_def(t3), mop_vreg_use(t1), mop_vreg_use(t2)));
                    emit_trap_if_cmpi(c, MCOND_LT, t3, 0, loc);
                }
                emit_copy(c, dst, raw, 4u, loc);
            }
            break;
        }

        case PIR_OP_MUL: {
            bool trap_s = (inst->flags & PIR_FLAG_TRAP_S) != 0u;
            bool trap_u = (inst->flags & PIR_FLAG_TRAP_U) != 0u;

            if (!trap_s && !trap_u) {
                if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                    int64_t imm = (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                    if (sparc32_fits_simm13(imm)) {
                        MVReg lhs = mat_op(c, &inst->operands[0], loc);
                        emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                        break;
                    }
                } else if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                    int64_t imm = (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[0]);
                    if (sparc32_fits_simm13(imm)) {
                        MVReg rhs = mat_op(c, &inst->operands[1], loc);
                        emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(rhs), mop_imm(imm)));
                        break;
                    }
                }
                MVReg lhs = mat_op(c, &inst->operands[0], loc);
                MVReg rhs = mat_op(c, &inst->operands[1], loc);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
            } else if (trap_u) {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, false, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                MVReg lo = new_gp(c);
                MVReg hi = new_gp(c);
                MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                    mop_vreg_def(lo), mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                mw.is_signed = false;
                emit(c, mw);

                if (w == 1u) {
                    emit_trap_if_cmpi(c, MCOND_HI, lo, 255, loc);
                } else if (w == 2u) {
                    MVReg lim = new_gp(c); emit_li(c, lim, 0xFFFFu, loc);
                    emit_trap_if_cmp(c, MCOND_HI, lo, lim, loc);
                } else {
                    emit_trap_if_nz(c, hi, loc);
                }
                emit_copy(c, dst, lo, 4u, loc);
            } else {
                MVReg lhs = mat_ext(c, &inst->operands[0], w, true, loc);
                MVReg rhs = mat_ext(c, &inst->operands[1], w, true, loc);
                MVReg lo = new_gp(c);
                MVReg hi = new_gp(c);
                MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                    mop_vreg_def(lo), mop_vreg_def(hi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                mw.is_signed = true;
                emit(c, mw);

                if (w < 4u) {
                    MVReg el = new_gp(c);
                    emit_ext(c, el, lo, w, true, loc);
                    emit_trap_if_cmp(c, MCOND_NE, el, lo, loc);
                } else {
                    MVReg sgn = new_gp(c);
                    emit(c, minst_make_3(MI_T2_ASRI, 4u, loc,
                        mop_vreg_def(sgn), mop_vreg_use(lo), mop_imm(31)));
                    emit_trap_if_cmp(c, MCOND_NE, hi, sgn, loc);
                }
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
                MInst mw = minst_make_4(MI_T2_MUL_WIDE, 4u, loc,
                    mop_vreg_def(rlo), mop_vreg_def(rhi), mop_vreg_use(lhs), mop_vreg_use(rhs));
                mw.is_signed = is_s;
                emit(c, mw);
            } else {
                MVReg prod = new_gp(c);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc,
                    mop_vreg_def(prod), mop_vreg_use(lhs), mop_vreg_use(rhs)));
                emit_copy(c, rlo, prod, 4u, loc);
                emit(c, minst_make_3(is_s ? MI_T2_ASRI : MI_T2_LSRI, 4u, loc,
                    mop_vreg_def(rhi), mop_vreg_use(prod), mop_imm((int64_t)(w * 8u))));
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

            emit_trap_if_z(c, rhs, loc);

            if (is_s) {
                uint32_t smin_v = (w == 1u) ? 0xFFFFFF80u : (w == 2u) ? 0xFFFF8000u : 0x80000000u;
                MVReg c1 = new_gp(c);
                if (w == 1u) {
                    emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                        mop_vreg_def(c1), mop_vreg_use(lhs), mop_imm(-128), mop_cond(MCOND_EQ)));
                } else {
                    MVReg vmin = new_gp(c); emit_li(c, vmin, smin_v, loc);
                    emit(c, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                        mop_vreg_def(c1), mop_vreg_use(lhs), mop_vreg_use(vmin), mop_cond(MCOND_EQ)));
                }
                MVReg c2 = new_gp(c);
                emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                    mop_vreg_def(c2), mop_vreg_use(rhs), mop_imm(-1), mop_cond(MCOND_EQ)));
                MVReg both = new_gp(c);
                emit(c, minst_make_3(MI_T2_AND, 4u, loc,
                    mop_vreg_def(both), mop_vreg_use(c1), mop_vreg_use(c2)));
                if ((inst->flags & PIR_FLAG_TRAP) != 0u || (inst->flags & PIR_FLAG_TRAP_S) != 0u) {
                    emit_trap_if_nz(c, both, loc);
                } else {
                    /* SPARCv8 sdiv saturates INT_MIN/-1 to INT_MAX instead of wrapping!
                     * Use safe divisor = 1 when both==1 so wrap mode gives exact INT_MIN / 0! */
                    MVReg one = new_gp(c); emit_li(c, one, 1u, loc);
                    MVReg safe_r = new_gp(c);
                    emit(c, minst_make_4(MI_T2_SELECT, 4u, loc,
                        mop_vreg_def(safe_r), mop_vreg_use(both), mop_vreg_use(one), mop_vreg_use(rhs)));
                    rhs = safe_r;
                }
            }

            MVReg q = is_rem ? new_gp(c) : dst;
            MInst dv = minst_make_3(MI_T2_DIV, 4u, loc, mop_vreg_def(q), mop_vreg_use(lhs), mop_vreg_use(rhs));
            dv.is_signed = is_s;
            emit(c, dv);
            if (is_rem) {
                MVReg p = new_gp(c);
                emit(c, minst_make_3(MI_T2_MUL, 4u, loc, mop_vreg_def(p), mop_vreg_use(q), mop_vreg_use(rhs)));
                emit(c, minst_make_3(MI_T2_SUB, 4u, loc,
                    mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(p)));
            }
            break;
        }

        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR: {
            MOpcode mop  = (inst->op == PIR_OP_AND) ? MI_T2_AND
                         : (inst->op == PIR_OP_OR)  ? MI_T2_OR : MI_T2_XOR;
            MOpcode mopi = (inst->op == PIR_OP_AND) ? MI_T2_ANDI
                         : (inst->op == PIR_OP_OR)  ? MI_T2_ORI : MI_T2_XORI;
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[1]);
                if (sparc32_fits_simm13(imm)) {
                    MVReg lhs = mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_3(mopi, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm)));
                    break;
                }
            } else if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                int64_t imm = (int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[0]);
                if (sparc32_fits_simm13(imm)) {
                    MVReg rhs = mat_op(c, &inst->operands[1], loc);
                    emit(c, minst_make_3(mopi, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(rhs), mop_imm(imm)));
                    break;
                }
            }
            MVReg lhs = mat_op(c, &inst->operands[0], loc);
            MVReg rhs = mat_op(c, &inst->operands[1], loc);
            emit(c, minst_make_3(mop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs)));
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
                uint32_t sh = pir_isel_eval_imm_u32(&inst->operands[1]);
                if ((inst->flags & PIR_FLAG_TRAP) != 0u && sh >= bits) {
                    emit(c, minst_make(MI_T2_TRAP, 4u, loc));
                    emit_li(c, dst, 0u, loc);
                } else {
                    sh &= (bits - 1u);
                    if (sh == 0u) {
                        emit_copy(c, dst, lhs, 4u, loc);
                    } else {
                        MOpcode sop = is_shl ? MI_T2_SHLI : is_sar ? MI_T2_ASRI : MI_T2_LSRI;
                        emit(c, minst_make_3(sop, 4u, loc,
                            mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm((int64_t)sh)));
                    }
                }
            } else {
                MVReg rhs = mat_ext(c, &inst->operands[1], w, false, loc);
                if ((inst->flags & PIR_FLAG_TRAP) != 0u) {
                    emit_trap_if_cmpi(c, MCOND_CS, rhs, (int64_t)bits, loc);
                }
                MVReg cnt = rhs;
                if (w < 4u) {
                    cnt = new_gp(c);
                    emit(c, minst_make_3(MI_T2_ANDI, 4u, loc,
                        mop_vreg_def(cnt), mop_vreg_use(rhs), mop_imm((int64_t)(bits - 1u))));
                }
                MOpcode sop = is_shl ? MI_T2_SHL : is_sar ? MI_T2_ASR : MI_T2_LSR;
                emit(c, minst_make_3(sop, 4u, loc, mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(cnt)));
            }
            break;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S: case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U: case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            bool is_s = (inst->op == PIR_OP_CMP_LT_S || inst->op == PIR_OP_CMP_LE_S ||
                         inst->op == PIR_OP_CMP_GT_S || inst->op == PIR_OP_CMP_GE_S);
            uint8_t cw = sparc_val_width(inst->operands[0].type);
            MCond cc = pir_isel_icmp_to_mcond(inst->op);
            if (inst->operands[1].kind == PIR_OPER_IMM_INT) {
                int64_t imm = sparc32_ext_imm32(&inst->operands[1], cw, is_s);
                if (sparc32_fits_simm13(imm)) {
                    MVReg lhs = mat_ext(c, &inst->operands[0], cw, is_s, loc);
                    emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(lhs), mop_imm(imm), mop_cond(cc)));
                    break;
                }
            } else if (inst->operands[0].kind == PIR_OPER_IMM_INT) {
                int64_t imm = sparc32_ext_imm32(&inst->operands[0], cw, is_s);
                if (sparc32_fits_simm13(imm)) {
                    MVReg rhs = mat_ext(c, &inst->operands[1], cw, is_s, loc);
                    emit(c, minst_make_4(MI_T2_CMPI_SET, 4u, loc,
                        mop_vreg_def(dst), mop_vreg_use(rhs), mop_imm(imm), mop_cond(sparc32_swap_cond(cc))));
                    break;
                }
            }
            MVReg lhs = mat_ext(c, &inst->operands[0], cw, is_s, loc);
            MVReg rhs = mat_ext(c, &inst->operands[1], cw, is_s, loc);
            emit(c, minst_make_4(MI_T2_CMP_SET, 4u, loc,
                mop_vreg_def(dst), mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc)));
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
            emit(c, minst_make_3(fop, w, loc, mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b)));
            break;
        }

        case PIR_OP_FNEG: {
            MVReg a = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_FNEG, w, loc, mop_vreg_def(dst), mop_vreg_use(a)));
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
            MInst fc = minst_make_3(MI_T2_FCMP_SET, fw, loc,
                mop_vreg_def(dst), mop_vreg_use(a), mop_vreg_use(b));
            fc.aux_id   = pred;
            emit(c, fc);
            break;
        }

        case PIR_OP_TRUNC: {
            MVReg ext_r = mat_ext(c, &inst->operands[0], w, false, loc);
            emit_copy(c, dst, ext_r, 4u, loc);
            break;
        }

        case PIR_OP_ZEXT:
        case PIR_OP_SEXT: {
            uint8_t sw = sparc_val_width(inst->operands[0].type);
            MVReg ext_r = mat_ext(c, &inst->operands[0], sw, inst->op == PIR_OP_SEXT, loc);
            emit_copy(c, dst, ext_r, 4u, loc);
            break;
        }

        case PIR_OP_FPEXT:
        case PIR_OP_FPTRUNC: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_FCVT_F2F, w, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            break;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            bool is_s = (inst->op == PIR_OP_SITOFP);
            uint8_t sw = sparc_val_width(inst->operands[0].type);
            MVReg src = mat_ext(c, &inst->operands[0], sw, is_s, loc);
            MInst cv = minst_make_2(MI_T2_FCVT_I2F, w, loc, mop_vreg_def(dst), mop_vreg_use(src));
            cv.is_signed = is_s;
            emit(c, cv);
            break;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            bool is_s         = (inst->op == PIR_OP_FPTOSI);
            PirFptoiMode mode = pir_isel_fptoi_mode(inst->flags);
            uint8_t fw        = sparc_val_width(inst->operands[0].type);
            MVReg src         = mat_op(c, &inst->operands[0], loc);
            MInst cv = minst_make_2(MI_T2_FCVT_F2I, fw, loc, mop_vreg_def(dst), mop_vreg_use(src));
            cv.is_signed = is_s;
            cv.aux_width = w;
            cv.aux_id    = (mode == PIR_FPTOI_TRAP) ? 2u : (mode == PIR_FPTOI_SAT) ? 1u : 0u;
            emit(c, cv);
            break;
        }

        case PIR_OP_PTRTOINT:
        case PIR_OP_INTTOPTR:
        case PIR_OP_ADDRSPACECAST: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            emit_copy(c, dst, src, 4u, loc);
            break;
        }

        case PIR_OP_BITCAST: {
            MVReg src = mat_op(c, &inst->operands[0], loc);
            bool dst_fp = pir_isel_is_fp_type(inst->ty);
            bool src_fp = pir_isel_is_fp_type(inst->operands[0].type);
            if (!dst_fp && !src_fp) {
                emit_copy(c, dst, src, 4u, loc);
            } else if (dst_fp && src_fp) {
                emit_copy(c, dst, src, w, loc);
            } else if (dst_fp && !src_fp) {
                emit(c, minst_make_2(MI_T2_VMOV_G2S, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            } else {
                emit(c, minst_make_2(MI_T2_VMOV_S2G, 4u, loc, mop_vreg_def(dst), mop_vreg_use(src)));
            }
            break;
        }

        case PIR_OP_SELECT: {
            if (c->is_fusion_root && c->is_fusion_root[iid] && inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                uint8_t cw = sparc_val_width(cmp->operands[0].type);
                bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                             cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                bool op1_imm = (cmp->operands[1].kind == PIR_OPER_IMM_INT &&
                                sparc32_fits_simm13(sparc32_ext_imm32(&cmp->operands[1], cw, is_s)));
                bool op0_imm = (!op1_imm && cmp->operands[0].kind == PIR_OPER_IMM_INT &&
                                sparc32_fits_simm13(sparc32_ext_imm32(&cmp->operands[0], cw, is_s)));
                MVReg lhs;
                MOperand rop;
                if (op1_imm) {
                    lhs = mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                    rop = mop_imm(sparc32_ext_imm32(&cmp->operands[1], cw, is_s));
                } else if (op0_imm) {
                    lhs = mat_ext(c, &cmp->operands[1], cw, is_s, loc);
                    rop = mop_imm(sparc32_ext_imm32(&cmp->operands[0], cw, is_s));
                    cc  = sparc32_swap_cond(cc);
                } else {
                    lhs = mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                    rop = mop_vreg_use(mat_ext(c, &cmp->operands[1], cw, is_s, loc));
                }
                MOperand tv_op;
                if (inst->operands[1].kind == PIR_OPER_IMM_INT &&
                    sparc32_fits_simm13((int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[1]))) {
                    tv_op = mop_imm((int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[1]));
                } else {
                    tv_op = mop_vreg_use(mat_op(c, &inst->operands[1], loc));
                }
                MOperand fv_op;
                if (inst->operands[2].kind == PIR_OPER_IMM_INT &&
                    sparc32_fits_simm13((int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[2]))) {
                    fv_op = mop_imm((int64_t)(int32_t)pir_isel_eval_imm_u32(&inst->operands[2]));
                } else {
                    fv_op = mop_vreg_use(mat_op(c, &inst->operands[2], loc));
                }
                MInst cs = minst_make(MI_T2_CMP_SELECT, 4u, loc);
                cs.aux_id   = (uint32_t)cc;
                cs.op_count = 5u;
                cs.ops[0]   = mop_vreg_def(dst);
                cs.ops[1]   = mop_vreg_use(lhs);
                cs.ops[2]   = rop;
                cs.ops[3]   = tv_op;
                cs.ops[4]   = fv_op;
                emit(c, cs);
                break;
            }
            uint8_t cw = sparc_val_width(inst->operands[0].type);
            MVReg cond = mat_ext(c, &inst->operands[0], cw, false, loc);
            MVReg tv   = mat_op(c, &inst->operands[1], loc);
            MVReg fv   = mat_op(c, &inst->operands[2], loc);
            emit(c, minst_make_4(pir_isel_is_fp_type(inst->ty) ? MI_T2_FSELECT : MI_T2_SELECT, w, loc,
                mop_vreg_def(dst), mop_vreg_use(cond), mop_vreg_use(tv), mop_vreg_use(fv)));
            break;
        }

        case PIR_OP_FENCE:
            emit(c, minst_make(MI_T2_DMB, 4u, loc));
            break;

        case PIR_OP_ATOMIC_LOAD: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            emit(c, minst_make_2(MI_T2_ATOMIC_LD, w, loc, mop_vreg_def(dst), mop_vreg_use(ptr)));
            break;
        }

        case PIR_OP_ATOMIC_STORE: {
            MVReg val = mat_op(c, &inst->operands[0], loc);
            MVReg ptr = mat_op(c, &inst->operands[1], loc);
            uint8_t sw = sparc_val_width(inst->operands[0].type);
            emit(c, minst_make_2(MI_T2_ATOMIC_ST, sw, loc, mop_vreg_use(val), mop_vreg_use(ptr)));
            break;
        }

        case PIR_OP_ATOMIC_RMW: {
            MVReg ptr = mat_op(c, &inst->operands[0], loc);
            MVReg val = mat_op(c, &inst->operands[1], loc);
            MInst rmw = minst_make_3(MI_T2_ATOMIC_RMW, w, loc,
                mop_vreg_def(dst), mop_vreg_use(ptr), mop_vreg_use(val));
            rmw.aux_id   = (uint32_t)inst->rmw_op;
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
            emit(c, minst_make_1(MI_VA_START, 4u, loc, mop_vreg_use(ap)));
            break;
        }

        case PIR_OP_JMP: {
            emit_branch_pcopy(c, &inst->targets[0], loc);
            uint32_t dst_mb = c->blk_map[inst->targets[0].target];
            emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(dst_mb)));
            mfunc_add_edge(c->mf, c->cur_mblk, dst_mb);
            break;
        }

        case PIR_OP_BR: {
            uint32_t t_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t f_mb = resolve_edge_target(c, &inst->targets[1], loc);

            if (c->is_fusion_root && c->is_fusion_root[iid] && inst->operands[0].kind == PIR_OPER_VAL) {
                PirInstId ciid = c->val_def_inst[inst->operands[0].u.val];
                const PirInst *cmp = &c->fn->insts.data[ciid];
                if (cmp->op >= PIR_OP_CMP_EQ && cmp->op <= PIR_OP_CMP_GE_U) {
                    uint8_t cw = sparc_val_width(cmp->operands[0].type);
                    bool is_s = (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S ||
                                 cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S);
                    MCond cc = pir_isel_icmp_to_mcond(cmp->op);
                    bool emitted_br = false;
                    if (cmp->operands[1].kind == PIR_OPER_IMM_INT) {
                        int64_t imm = sparc32_ext_imm32(&cmp->operands[1], cw, is_s);
                        if (sparc32_fits_simm13(imm)) {
                            MVReg lhs = mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                            if (imm == 0 && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE)) {
                                emit(c, minst_make_2(cmp->op == PIR_OP_CMP_EQ ? MI_T2_BR_Z : MI_T2_BR_NZ,
                                    4u, loc, mop_vreg_use(lhs), mop_block(t_mb)));
                            } else {
                                emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                                    mop_vreg_use(lhs), mop_imm(imm), mop_cond(cc), mop_block(t_mb)));
                            }
                            emitted_br = true;
                        }
                    } else if (cmp->operands[0].kind == PIR_OPER_IMM_INT) {
                        int64_t imm = sparc32_ext_imm32(&cmp->operands[0], cw, is_s);
                        if (sparc32_fits_simm13(imm)) {
                            MVReg rhs = mat_ext(c, &cmp->operands[1], cw, is_s, loc);
                            MCond scc = sparc32_swap_cond(cc);
                            if (imm == 0 && (cmp->op == PIR_OP_CMP_EQ || cmp->op == PIR_OP_CMP_NE)) {
                                emit(c, minst_make_2(cmp->op == PIR_OP_CMP_EQ ? MI_T2_BR_Z : MI_T2_BR_NZ,
                                    4u, loc, mop_vreg_use(rhs), mop_block(t_mb)));
                            } else {
                                emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                                    mop_vreg_use(rhs), mop_imm(imm), mop_cond(scc), mop_block(t_mb)));
                            }
                            emitted_br = true;
                        }
                    }
                    if (!emitted_br) {
                        MVReg lhs = mat_ext(c, &cmp->operands[0], cw, is_s, loc);
                        MVReg rhs = mat_ext(c, &cmp->operands[1], cw, is_s, loc);
                        emit(c, minst_make_4(MI_T2_BC, 4u, loc,
                            mop_vreg_use(lhs), mop_vreg_use(rhs), mop_cond(cc), mop_block(t_mb)));
                    }
                    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    break;
                }
                if (cmp->op >= PIR_OP_FCMP_OEQ && cmp->op <= PIR_OP_FCMP_UGE) {
                    uint8_t fw = sparc_val_width(cmp->operands[0].type);
                    MVReg a = mat_op(c, &cmp->operands[0], loc);
                    MVReg b = mat_op(c, &cmp->operands[1], loc);
                    uint32_t pred = (uint32_t)(cmp->op - PIR_OP_FCMP_OEQ);
                    MInst fbc = minst_make_4(MI_T2_FBC, fw, loc,
                        mop_vreg_use(a), mop_vreg_use(b), mop_cond(MCOND_EQ), mop_block(t_mb));
                    fbc.aux_id = pred;
                    emit(c, fbc);
                    emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));
                    mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
                    mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
                    break;
                }
            }

            uint8_t cw = sparc_val_width(inst->operands[0].type);
            MVReg cond = mat_ext(c, &inst->operands[0], cw, false, loc);

            emit(c, minst_make_2(MI_T2_BR_NZ, 4u, loc, mop_vreg_use(cond), mop_block(t_mb)));

            emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(f_mb)));

            mfunc_add_edge(c->mf, c->cur_mblk, t_mb);
            mfunc_add_edge(c->mf, c->cur_mblk, f_mb);
            break;
        }

        case PIR_OP_SWITCH: {
            uint8_t cw = sparc_val_width(inst->operands[0].type);
            uint32_t def_mb = resolve_edge_target(c, &inst->targets[0], loc);
            uint32_t nc = inst->switch_case_count;
            PirSwitchPlan plan = pir_isel_plan_switch(inst, true, 1025u, 2u, 16u);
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
                    emit_copy(c, idx, val, 4u, loc);
                } else {
                    emit(c, minst_make_3(MI_T2_ADDI, 4u, loc,
                        mop_vreg_def(idx), mop_vreg_use(val), mop_imm(-plan.min_val)));
                }
                if (sparc32_fits_simm13((int64_t)plan.span)) {
                    emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                        mop_vreg_use(idx), mop_imm((int64_t)plan.span), mop_cond(MCOND_CS), mop_block(def_mb)));
                } else {
                    MVReg lim = new_gp(c); emit_li(c, lim, plan.span, loc);
                    emit(c, minst_make_4(MI_T2_BC, 4u, loc,
                        mop_vreg_use(idx), mop_vreg_use(lim), mop_cond(MCOND_CS), mop_block(def_mb)));
                }

                emit(c, minst_make_2(MI_T2_SWITCH_TBL, 4u, loc, mop_vreg_use(idx), mop_jtable(jtid)));

                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
                const MJTable *jt = &c->mf->jtables.data[jtid];
                for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                    mfunc_add_edge(c->mf, c->cur_mblk, jt->targets[e]);
                }
            } else {
                for (uint32_t k = 0u; k < nc; ++k) {
                    uint32_t tgt_mb = resolve_edge_target(c, &inst->switch_cases[k].target, loc);
                    uint32_t kv = (uint32_t)pir_isel_switch_case_u64(&inst->switch_cases[k], inst->ty);
                    int64_t skv = (int64_t)(int32_t)kv;
                    if (sparc32_fits_simm13(skv)) {
                        emit(c, minst_make_4(MI_T2_BCI, 4u, loc,
                            mop_vreg_use(val), mop_imm(skv), mop_cond(MCOND_EQ), mop_block(tgt_mb)));
                    } else {
                        MVReg kv_r = new_gp(c); emit_li(c, kv_r, kv, loc);
                        emit(c, minst_make_4(MI_T2_BC, 4u, loc,
                            mop_vreg_use(val), mop_vreg_use(kv_r), mop_cond(MCOND_EQ), mop_block(tgt_mb)));
                    }
                    mfunc_add_edge(c->mf, c->cur_mblk, tgt_mb);
                }
                emit(c, minst_make_1(MI_T2_B, 4u, loc, mop_block(def_mb)));
                mfunc_add_edge(c->mf, c->cur_mblk, def_mb);
            }
            break;
        }

        case PIR_OP_RET: {
            MInst rt = minst_make(MI_T2_RET, 4u, loc);
            if (c->fn->cabi_ret.kind == PIR_CABI_RET_SRET_X8 && c->sret_ptr_vreg != MVREG_NONE) {
                /* SPARCv8 struct return: return sret pointer in %i0 and skip caller's `unimp`! */
                emit(c, minst_make_2(MI_COPY, 4u, loc,
                    mop_preg_def(SPARC_I0), mop_vreg_use(c->sret_ptr_vreg)));
                rt.aux_id = 1u;
            } else if (c->fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG && c->multi_ret_vreg != MVREG_NONE) {
                /* Big-endian 64-bit i64 return in %i0 (hi at +0) and %i1 (lo at +4). */
                MVReg r0 = new_gp(c);
                MVReg r1 = new_gp(c);
                emit(c, minst_make_3(MI_T2_LD, 4u, loc,
                    mop_vreg_def(r0), mop_vreg_use(c->multi_ret_vreg), mop_imm(0)));
                emit(c, minst_make_3(MI_T2_LD, 4u, loc,
                    mop_vreg_def(r1), mop_vreg_use(c->multi_ret_vreg), mop_imm(4)));
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(SPARC_I0), mop_vreg_use(r0)));
                emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(SPARC_I1), mop_vreg_use(r1)));
            } else if (inst->operand_count > 0u) {
                PirType rty = c->fn->ret_type;
                if (pir_isel_is_fp_type(rty)) {
                    MVReg v = mat_op(c, &inst->operands[0], loc);
                    uint8_t fw = sparc_val_width(rty);
                    emit(c, minst_make_2(MI_COPY, fw, loc, mop_preg_def(SPARC_F(0u)), mop_vreg_use(v)));
                } else {
                    MVReg v = mat_op(c, &inst->operands[0], loc);
                    emit(c, minst_make_2(MI_COPY, 4u, loc, mop_preg_def(SPARC_I0), mop_vreg_use(v)));
                }
            }
            emit(c, rt);
            break;
        }

        case PIR_OP_ASSUME:
        case PIR_OP_DBG_DECLARE:
        case PIR_OP_DBG_VALUE:
            break;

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
        case PIR_OP_TRAP_IF: case PIR_OP_TAILCALL: case PIR_OP_TAILCALL_INDIRECT:
        case PIR_OP_NEG: case PIR_OP_NOT: case PIR_OP_ABS:
        case PIR_OP_MIN_S: case PIR_OP_MIN_U: case PIR_OP_MAX_S: case PIR_OP_MAX_U:
        case PIR_OP_ADD_SAT_S: case PIR_OP_ADD_SAT_U: case PIR_OP_SUB_SAT_S: case PIR_OP_SUB_SAT_U:
        case PIR_OP_ROTL: case PIR_OP_ROTR: case PIR_OP_BITREV:
        case PIR_OP_FABS: case PIR_OP_FMIN: case PIR_OP_FMAX: case PIR_OP_FSQRT: case PIR_OP_FMA:
        case PIR_OP_FLOOR: case PIR_OP_CEIL: case PIR_OP_FTRUNC: case PIR_OP_ROUND:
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

static void sparc32_vreg_spec(PirType ty, MRegClass *out_rc, uint8_t *out_bytes) {
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_VOID) {
        *out_rc = MREG_CLASS_GP; *out_bytes = 0u;
    } else if (pir_isel_is_fp_type(ty)) {
        *out_rc = MREG_CLASS_FP; *out_bytes = sparc_val_width(ty);
    } else {
        *out_rc = MREG_CLASS_GP; *out_bytes = 4u;
    }
}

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

    PirIselFuncMaps maps;
    pir_isel_init_func_maps(mf, fn, sparc32_vreg_spec, true, PIR_ISEL_ALLOCA_BY_VAL, 4u, &maps);
    c.val_vreg    = maps.val_vreg;
    c.alloca_slot = maps.alloca_slot;
    c.blk_map     = maps.blk_map;
    sparc32_analyze_fusion(&c);

    /* 3. Lower incoming arguments in entry block */
    c.cur_mblk = c.blk_map[0];
    bool is_multi_ret = (fn->cabi_ret.kind == PIR_CABI_RET_MULTI_REG);
    bool is_sret      = (fn->cabi_ret.kind == PIR_CABI_RET_SRET_X8);
    uint32_t first_p  = (is_multi_ret || is_sret) ? 1u : 0u;

    if (is_multi_ret && fn->param_count >= 1u) {
        uint32_t slot = mfunc_add_slot(mf, 8u, 8u, false);
        MVReg bv = c.val_vreg[fn->params[0].val_id];
        emit(&c, minst_make_3(MI_FRAME_ADDR, 4u, 0u, mop_vreg_def(bv), mop_slot(slot), mop_imm(0)));
        c.multi_ret_vreg = bv;
    } else if (is_sret && fn->param_count >= 1u) {
        /* Hidden sret pointer lives at [%fp+64] (inarg_base=68, imm=-4). */
        MVReg sv = c.val_vreg[fn->params[0].val_id];
        emit(&c, minst_make_2(MI_LOAD_INARG, 4u, 0u, mop_vreg_def(sv), mop_imm(-4)));
        c.sret_ptr_vreg = sv;
    }

    uint32_t word_idx = 0u;
    for (uint32_t i = first_p; i < fn->param_count; ++i) {
        const PirParamDecl *pd = &fn->params[i];
        MVReg pv   = c.val_vreg[pd->val_id];
        bool is_fp = pir_isel_is_fp_type(pd->type);
        uint8_t w  = sparc_val_width(pd->type);

        if (is_fp && w == 8u) {
            MVReg hi = new_gp(&c);
            MVReg lo = new_gp(&c);
            if (word_idx < 6u) {
                mf->vregs.data[hi].hint_preg = SPARC_I(word_idx);
                emit(&c, minst_make_2(MI_COPY, 4u, 0u, mop_vreg_def(hi), mop_preg_use(SPARC_I(word_idx))));
            } else {
                emit(&c, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                    mop_vreg_def(hi), mop_imm((int64_t)(word_idx * 4u))));
            }
            word_idx++;
            if (word_idx < 6u) {
                mf->vregs.data[lo].hint_preg = SPARC_I(word_idx);
                emit(&c, minst_make_2(MI_COPY, 4u, 0u, mop_vreg_def(lo), mop_preg_use(SPARC_I(word_idx))));
            } else {
                emit(&c, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                    mop_vreg_def(lo), mop_imm((int64_t)(word_idx * 4u))));
            }
            word_idx++;
            emit(&c, minst_make_3(MI_T2_VMOV_G2D, 8u, 0u,
                mop_vreg_def(pv), mop_vreg_use(hi), mop_vreg_use(lo)));
        } else if (is_fp && w == 4u) {
            MVReg gw = new_gp(&c);
            if (word_idx < 6u) {
                mf->vregs.data[gw].hint_preg = SPARC_I(word_idx);
                emit(&c, minst_make_2(MI_COPY, 4u, 0u, mop_vreg_def(gw), mop_preg_use(SPARC_I(word_idx))));
            } else {
                emit(&c, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                    mop_vreg_def(gw), mop_imm((int64_t)(word_idx * 4u))));
            }
            word_idx++;
            emit(&c, minst_make_2(MI_T2_VMOV_G2S, 4u, 0u, mop_vreg_def(pv), mop_vreg_use(gw)));
        } else {
            if (word_idx < 6u) {
                mf->vregs.data[pv].hint_preg = SPARC_I(word_idx);
                emit(&c, minst_make_2(MI_COPY, 4u, 0u, mop_vreg_def(pv), mop_preg_use(SPARC_I(word_idx))));
            } else {
                emit(&c, minst_make_2(MI_LOAD_INARG, 4u, 0u,
                    mop_vreg_def(pv), mop_imm((int64_t)(word_idx * 4u))));
            }
            word_idx++;
        }
    }

    mf->is_variadic          = fn->is_variadic;
    mf->va_fixed_gp          = word_idx;
    mf->va_fixed_stack_bytes = (uint64_t)word_idx * 4u;

    /* 4. Emit MIR instructions for all reachable blocks in RPO order */
    for (uint32_t r = 0u; r < maps.rpo_len && c.ok; ++r) {
        uint32_t pb = maps.blk_order[r];
        c.cur_mblk = c.blk_map[pb];
        const PirBlock *blk = &fn->blocks.data[pb];
        for (uint32_t j = 0u; j < blk->insts.len && c.ok; ++j) {
            PirInstId iid = blk->insts.data[j];
            isel_inst(&c, iid, &fn->insts.data[iid]);
        }
    }

    sparc32_free_fusion(&c);
    pir_isel_free_func_maps(&maps);
    return c.ok;
}
