/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

/* =========================================================================
 * Immediate Evaluation
 * ========================================================================= */

uint64_t pir_isel_eval_imm_u64(const PirOperand *op) {
    if (op->kind == PIR_OPER_IMM_INT) {
        return op->u.imm_int.is_negative ? (UINT64_C(0) - op->u.imm_int.lo) : op->u.imm_int.lo;
    }
    if (op->kind == PIR_OPER_IMM_FLOAT) {
        return op->u.imm_float.bits;
    }
    return 0u;
}

/* =========================================================================
 * Float-to-Integer Mode & Exact IEEE-754 f64 Bounds
 * ========================================================================= */

PirFptoiMode pir_isel_fptoi_mode(uint32_t inst_flags) {
    if ((inst_flags & PIR_FLAG_TRAP) != 0u)   return PIR_FPTOI_TRAP;
    if ((inst_flags & PIR_FLAG_UNSAFE) != 0u) return PIR_FPTOI_UNSAFE;
    return PIR_FPTOI_SAT;
}

PirFptoiBounds pir_isel_fptoi_bounds(bool is_signed, uint8_t dst_width) {
    PirFptoiBounds b;
    memset(&b, 0, sizeof(b));
    if (is_signed) {
        if (dst_width == 1u) {
            b.lo_f64_bits = UINT64_C(0xC060200000000000); /* -129.0 (excl) */
            b.hi_f64_bits = UINT64_C(0x4060000000000000); /*  128.0 (excl) */
            b.lo_use_lt   = false;
            b.sat_min     = UINT64_C(0xFFFFFFFFFFFFFF80);
            b.sat_max     = UINT64_C(127);
        } else if (dst_width == 2u) {
            b.lo_f64_bits = UINT64_C(0xC0E0002000000000); /* -32769.0 (excl) */
            b.hi_f64_bits = UINT64_C(0x40E0000000000000); /*  32768.0 (excl) */
            b.lo_use_lt   = false;
            b.sat_min     = UINT64_C(0xFFFFFFFFFFFF8000);
            b.sat_max     = UINT64_C(32767);
        } else if (dst_width == 4u) {
            b.lo_f64_bits = UINT64_C(0xC1E0000000200000); /* -2147483649.0 (excl) */
            b.hi_f64_bits = UINT64_C(0x41E0000000000000); /*  2147483648.0 (excl) */
            b.lo_use_lt   = false;
            b.sat_min     = UINT64_C(0xFFFFFFFF80000000);
            b.sat_max     = UINT64_C(0x7FFFFFFF);
        } else {
            b.lo_f64_bits = UINT64_C(0xC3E0000000000000); /* -2^63 (incl; ULP=2048) */
            b.hi_f64_bits = UINT64_C(0x43E0000000000000); /*  2^63 (excl) */
            b.lo_use_lt   = true;
            b.sat_min     = UINT64_C(0x8000000000000000);
            b.sat_max     = UINT64_C(0x7FFFFFFFFFFFFFFF);
        }
    } else {
        b.lo_f64_bits = UINT64_C(0xBFF0000000000000); /* -1.0 (excl: -0.999 -> 0 is valid!) */
        b.lo_use_lt   = false;
        b.sat_min     = 0u;
        if (dst_width == 1u) {
            b.hi_f64_bits = UINT64_C(0x4070000000000000); /* 256.0 */
            b.sat_max     = UINT64_C(255);
        } else if (dst_width == 2u) {
            b.hi_f64_bits = UINT64_C(0x40F0000000000000); /* 65536.0 */
            b.sat_max     = UINT64_C(65535);
        } else if (dst_width == 4u) {
            b.hi_f64_bits = UINT64_C(0x41F0000000000000); /* 2^32 */
            b.sat_max     = UINT64_C(0xFFFFFFFF);
        } else {
            b.hi_f64_bits = UINT64_C(0x43F0000000000000); /* 2^64 */
            b.sat_max     = UINT64_MAX;
        }
    }
    return b;
}

/* =========================================================================
 * Comparison Opcode -> MCond Tables
 * ========================================================================= */

MCond pir_isel_icmp_to_mcond(PirOpcode op) {
    switch ((unsigned)op) {
        case PIR_OP_CMP_EQ:   return MCOND_EQ;
        case PIR_OP_CMP_NE:   return MCOND_NE;
        case PIR_OP_CMP_LT_S: return MCOND_LT;
        case PIR_OP_CMP_LE_S: return MCOND_LE;
        case PIR_OP_CMP_GT_S: return MCOND_GT;
        case PIR_OP_CMP_GE_S: return MCOND_GE;
        case PIR_OP_CMP_LT_U: return MCOND_CC;
        case PIR_OP_CMP_LE_U: return MCOND_LS;
        case PIR_OP_CMP_GT_U: return MCOND_HI;
        case PIR_OP_CMP_GE_U: return MCOND_CS;
        default:              return MCOND_EQ;
    }
}

MCond pir_isel_fcmp_to_mcond(PirOpcode op, uint32_t *out_unord) {
    uint32_t unord = 0u;
    MCond cc = MCOND_EQ;
    switch ((unsigned)op) {
        case PIR_OP_FCMP_OEQ: cc = MCOND_EQ; unord = 0u; break;
        case PIR_OP_FCMP_ONE: cc = MCOND_NE; unord = 0u; break;
        case PIR_OP_FCMP_OLT: cc = MCOND_LT; unord = 0u; break;
        case PIR_OP_FCMP_OLE: cc = MCOND_LE; unord = 0u; break;
        case PIR_OP_FCMP_OGT: cc = MCOND_GT; unord = 0u; break;
        case PIR_OP_FCMP_OGE: cc = MCOND_GE; unord = 0u; break;
        case PIR_OP_FCMP_UEQ: cc = MCOND_EQ; unord = 1u; break;
        case PIR_OP_FCMP_UNE: cc = MCOND_NE; unord = 1u; break;
        case PIR_OP_FCMP_ULT: cc = MCOND_LT; unord = 1u; break;
        case PIR_OP_FCMP_ULE: cc = MCOND_LE; unord = 1u; break;
        case PIR_OP_FCMP_UGT: cc = MCOND_GT; unord = 1u; break;
        case PIR_OP_FCMP_UGE: cc = MCOND_GE; unord = 1u; break;
        default: break;
    }
    if (out_unord) *out_unord = unord;
    return cc;
}

/* =========================================================================
 * Call Signature & Multi-Return Helpers
 * ========================================================================= */

void pir_isel_collect_call_sig(const PirModule *mod, const PirInst *inst,
                               PirCallSigInfo *out) {
    memset(out, 0, sizeof(*out));
    out->is_ind      = (inst->op == PIR_OP_CALL_INDIRECT);
    out->nargs       = (inst->operand_count > 1u) ? (inst->operand_count - 1u) : 0u;
    out->fixed_count = out->nargs;

    if (!out->is_ind && inst->operand_count >= 1u &&
        inst->operands[0].kind == PIR_OPER_SYM && inst->operands[0].u.sym.name) {
        const char *cname = inst->operands[0].u.sym.name;
        for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
            const PirFunction *cf = &mod->funcs.data[fi];
            if (cf->name && strcmp(cf->name, cname) == 0) {
                out->callee_fn   = cf;
                out->is_variadic = cf->is_variadic;
                out->fixed_count = cf->param_count;
                out->params      = cf->params;
                out->param_count = cf->param_count;
                if (cf->cabi_ret.kind != PIR_CABI_RET_NONE) out->cabi_ret = &cf->cabi_ret;
                break;
            }
        }
    } else if (out->is_ind && inst->sig_id < mod->sigs.len) {
        const PirSigDef *sig = &mod->sigs.data[inst->sig_id];
        out->is_variadic = sig->is_variadic;
        out->fixed_count = sig->param_count;
        out->params      = sig->params;
        out->param_count = sig->param_count;
        if (sig->cabi_ret.kind != PIR_CABI_RET_NONE) out->cabi_ret = &sig->cabi_ret;
    }
}

static uint8_t isel_scalar_bytes(PirType ty, uint8_t ptr_bytes) {
    if (ty.kind != PIR_TYPE_SCALAR) return ptr_bytes;
    switch (ty.u.scalar) {
        case PIR_SCALAR_I8:   return 1u;
        case PIR_SCALAR_I16:  return 2u;
        case PIR_SCALAR_I32:
        case PIR_SCALAR_F32:  return 4u;
        case PIR_SCALAR_I64:
        case PIR_SCALAR_F64:  return 8u;
        case PIR_SCALAR_I128: return 16u;
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_VALIST:
        case PIR_SCALAR_VOID: return ptr_bytes;
    }
    return ptr_bytes;
}

uint64_t pir_isel_compute_multi_ret_offsets(const PirCabiRetInfo *cr,
                                            uint8_t ptr_bytes,
                                            uint64_t out_offs[8]) {
    uint64_t cur = 0u;
    uint32_t np = (cr->reg_count <= 8u) ? cr->reg_count : 8u;
    for (uint32_t k = 0u; k < np; ++k) {
        uint8_t pw = isel_scalar_bytes(cr->regs[k], ptr_bytes);
        if (cr->has_reg_offsets) {
            out_offs[k] = cr->reg_offsets[k];
            uint64_t end = out_offs[k] + pw;
            if (end > cur) cur = end;
        } else {
            cur = pir_frame_align_up_u64(cur, pw);
            out_offs[k] = cur;
            cur += pw;
        }
    }
    return cur;
}

/* =========================================================================
 * Parallel-Copy Branch Argument Lowering
 * ========================================================================= */

void pir_isel_emit_branch_pcopy(MFunc *mf, const PirFunction *fn, uint32_t cur_mblk,
                                const MVReg *val_vreg, const PirBranchTarget *bt,
                                uint32_t loc, PirIselMatOpFn mat_op, void *mat_ctx) {
    if (bt->arg_count == 0u) return;
    const PirBlock *dst_blk = &fn->blocks.data[bt->target];
    MPCopyEntry *ents = (MPCopyEntry *)calloc(bt->arg_count, sizeof(MPCopyEntry));
    if (!ents) abort();
    uint32_t cnt = 0u;

    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        PirValueId dv = dst_blk->params.data[k];
        const PirOperand *aop = &bt->args[k];
        MVReg dvreg = val_vreg[dv];
        const MVRegInfo *dvi = &mf->vregs.data[dvreg];
        ents[cnt].dst       = dvreg;
        ents[cnt].rclass    = dvi->rclass;
        ents[cnt].byte_size = dvi->byte_size;

        if (aop->kind == PIR_OPER_VAL) {
            MVReg sv = val_vreg[aop->u.val];
            if (sv == dvreg) continue;
            ents[cnt].src = sv;
        } else if (aop->kind == PIR_OPER_IMM_INT && dvi->rclass == MREG_CLASS_GP) {
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = pir_isel_eval_imm_u64(aop);
        } else if (aop->kind == PIR_OPER_IMM_FLOAT && dvi->rclass == MREG_CLASS_FP) {
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = aop->u.imm_float.bits;
        } else {
            ents[cnt].src = mat_op(mat_ctx, aop, loc);
        }
        cnt++;
    }

    if (cnt > 0u) {
        uint32_t pcid = mfunc_add_pcopy(mf, ents, cnt);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pcid;
        PIR_VEC_PUSH(&mf->blocks.data[cur_mblk].insts, pc);
    }
    free(ents);
}

uint32_t pir_isel_resolve_edge_target(MFunc *mf, const PirFunction *fn,
                                      const uint32_t *blk_map, uint32_t *cur_mblk,
                                      const MVReg *val_vreg, const PirBranchTarget *bt,
                                      MOpcode jmp_op, uint32_t loc,
                                      PirIselMatOpFn mat_op, void *mat_ctx) {
    uint32_t dst_mb = blk_map[bt->target];
    if (bt->arg_count == 0u) return dst_mb;
    uint32_t tramp = mfunc_new_block(mf, NULL);
    uint32_t saved = *cur_mblk;
    *cur_mblk = tramp;
    pir_isel_emit_branch_pcopy(mf, fn, tramp, val_vreg, bt, loc, mat_op, mat_ctx);
    MInst j = minst_make(jmp_op, 0u, loc);
    j.op_count = 1u;
    j.ops[0]   = mop_block(dst_mb);
    PIR_VEC_PUSH(&mf->blocks.data[tramp].insts, j);
    mfunc_add_edge(mf, tramp, dst_mb);
    *cur_mblk = saved;
    return tramp;
}

/* =========================================================================
 * Shared Frame Lowering Utilities
 * ========================================================================= */

void pir_frame_layout_slots_neg(MFunc *mf, uint64_t *cur_depth) {
    uint64_t cur = *cur_depth;
    for (uint32_t i = 0u; i < mf->slots.len; ++i) {
        MStackSlot *sl = &mf->slots.data[i];
        uint64_t al = sl->align ? sl->align : 1u;
        uint64_t sz = sl->size  ? sl->size  : 1u;
        cur += sz;
        cur = pir_frame_align_up_u64(cur, al);
        sl->fp_offset = -(int64_t)cur;
    }
    *cur_depth = cur;
}
