/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"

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
    out->ret_type    = inst->ty;

    if (!out->is_ind && inst->operand_count >= 1u &&
        inst->operands[0].kind == PIR_OPER_SYM) {
        const PirFunction *cf = NULL;
        if (inst->operands[0].u.sym.is_func &&
            inst->operands[0].u.sym.id < mod->funcs.len) {
            cf = &mod->funcs.data[inst->operands[0].u.sym.id];
        } else if (inst->operands[0].u.sym.name) {
            const char *cname = inst->operands[0].u.sym.name;
            for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
                const PirFunction *cand = &mod->funcs.data[fi];
                if (cand->name && strcmp(cand->name, cname) == 0) {
                    cf = cand;
                    break;
                }
            }
        }
        if (cf) {
            out->callee_fn   = cf;
            out->is_variadic = cf->is_variadic;
            out->fixed_count = cf->param_count;
            out->ret_type    = cf->ret_type;
            out->params      = cf->params;
            out->param_count = cf->param_count;
            out->cabi_ret    = cf->cabi_ret;
        }
        if (inst->sig_id < mod->sigs.len) {
            const PirSigDef *sig = &mod->sigs.data[inst->sig_id];
            out->callee_sig  = sig;
            out->is_variadic = sig->is_variadic;
            out->fixed_count = sig->param_count;
            out->ret_type    = sig->ret_type;
            out->params      = sig->params;
            out->param_count = sig->param_count;
            out->cabi_ret    = sig->cabi_ret;
        }
    } else if (out->is_ind && inst->sig_id < mod->sigs.len) {
        const PirSigDef *sig = &mod->sigs.data[inst->sig_id];
        out->callee_sig  = sig;
        out->is_variadic = sig->is_variadic;
        out->fixed_count = sig->param_count;
        out->ret_type    = sig->ret_type;
        out->params      = sig->params;
        out->param_count = sig->param_count;
        out->cabi_ret    = sig->cabi_ret;
    }
}

void pir_isel_init_func_maps(MFunc *mf, const PirFunction *fn,
                             PirIselVregSpecFn vreg_spec, bool use_rpo,
                             PirIselAllocaMode alloca_mode, uint32_t default_alloca_align,
                             PirIselFuncMaps *out) {
    memset(out, 0, sizeof(*out));
    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;
    uint32_t ni = fn->insts.len;

    out->val_vreg  = (MVReg *)malloc(((size_t)nv + 1u) * sizeof(MVReg));
    out->blk_map   = (uint32_t *)malloc(((size_t)nb + 1u) * sizeof(uint32_t));
    out->blk_order = nb ? (uint32_t *)malloc((size_t)nb * sizeof(uint32_t)) : NULL;
    if (!out->val_vreg || !out->blk_map || (nb && !out->blk_order)) abort();

    for (uint32_t v = 0u; v < nv; ++v) {
        MRegClass rc = MREG_CLASS_GP;
        uint8_t bytes = 0u;
        vreg_spec(fn->values.data[v].type, &rc, &bytes);
        out->val_vreg[v] = (bytes > 0u) ? mfunc_new_vreg(mf, rc, bytes) : MVREG_NONE;
    }

    if (use_rpo && nb > 0u) {
        PirCfg cfg;
        pir_cfg_build(&cfg, fn);
        bool *seen = (bool *)calloc(nb, sizeof(bool));
        if (!seen) abort();
        uint32_t ord = 0u;
        for (uint32_t r = 0u; r < cfg.rpo_len; ++r) {
            uint32_t pb = cfg.rpo[r];
            if (pb < nb && !seen[pb]) {
                seen[pb] = true;
                out->blk_order[ord++] = pb;
            }
        }
        out->rpo_len = ord;
        for (uint32_t b = 0u; b < nb; ++b) {
            if (!seen[b]) out->blk_order[ord++] = b;
        }
        free(seen);
        pir_cfg_destroy(&cfg);
        out->blk_order_len = ord;
    } else {
        for (uint32_t b = 0u; b < nb; ++b) out->blk_order[b] = b;
        out->blk_order_len = nb;
        out->rpo_len       = nb;
    }

    for (uint32_t i = 0u; i < out->blk_order_len; ++i) {
        uint32_t pb = out->blk_order[i];
        out->blk_map[pb] = mfunc_new_block(mf, fn->blocks.data[pb].label);
    }

    if (alloca_mode == PIR_ISEL_ALLOCA_BY_VAL) {
        out->alloca_slot = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
        if (!out->alloca_slot) abort();
        for (uint32_t v = 0u; v < nv; ++v) out->alloca_slot[v] = UINT32_MAX;
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] != PIR_INVALID_ID) {
                    uint64_t sz = ins->imm_u64 > 0u ? ins->imm_u64 : 1u;
                    uint32_t al = ins->align > 0u ? ins->align : default_alloca_align;
                    out->alloca_slot[ins->results[0]] = mfunc_add_slot(mf, sz, al, false);
                }
            }
        }
    } else if (alloca_mode == PIR_ISEL_ALLOCA_BY_INST) {
        out->alloca_slot = (uint32_t *)malloc(((size_t)ni + 1u) * sizeof(uint32_t));
        if (!out->alloca_slot) abort();
        for (uint32_t i = 0u; i < ni; ++i) {
            out->alloca_slot[i] = UINT32_MAX;
            const PirInst *ins = &fn->insts.data[i];
            if (ins->op == PIR_OP_ALLOCA_PTR) {
                uint64_t sz = ins->imm_u64 > 0u ? ins->imm_u64 : 1u;
                uint32_t al = ins->align > 0u ? ins->align : default_alloca_align;
                out->alloca_slot[i] = mfunc_add_slot(mf, sz, al, false);
            } else if (ins->op == PIR_OP_ALLOCA_DYN) {
                mf->has_alloca_dyn = true;
            }
        }
    }
}

void pir_isel_free_func_maps(PirIselFuncMaps *maps) {
    free(maps->val_vreg);
    free(maps->alloca_slot);
    free(maps->blk_map);
    free(maps->blk_order);
    memset(maps, 0, sizeof(*maps));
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
        case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST:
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
 * Symbol Metadata Lookup
 * ========================================================================= */

PirSymMeta pir_isel_lookup_sym(const PirModule *mod, const char *name) {
    PirSymMeta sm;
    memset(&sm, 0, sizeof(sm));
    if (!mod || !name) {
        sm.use_got = true;
        return sm;
    }
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        if (strcmp(g->name, name) == 0) {
            sm.is_tls   = (g->seg == PIR_GSEG_TLS);
            sm.use_got  = (g->linkage == PIR_LINK_EXTERN || g->linkage == PIR_LINK_WEAK);
            sm.is_local = (g->linkage == PIR_LINK_INTERNAL);
            return sm;
        }
    }
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        const PirFunction *f = &mod->funcs.data[i];
        if (strcmp(f->name, name) == 0) {
            sm.is_func  = true;
            sm.use_got  = (f->linkage == PIR_LINK_EXTERN || f->linkage == PIR_LINK_WEAK);
            sm.is_local = (f->linkage == PIR_LINK_INTERNAL);
            return sm;
        }
    }
    for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
        const PirAlias *al = &mod->aliases.data[i];
        if (strcmp(al->name, name) == 0) {
            sm = pir_isel_lookup_sym(mod, al->target);
            sm.use_got  = (al->linkage == PIR_LINK_WEAK);
            sm.is_local = (al->linkage == PIR_LINK_INTERNAL);
            return sm;
        }
    }
    /* Unknown symbol (e.g. runtime helper libcall): assume extern GOT. */
    sm.use_got = true;
    return sm;
}

/* =========================================================================
 * Switch Case Decoding & Overflow-Safe Jump-Table Planning
 * ========================================================================= */

static uint64_t switch_type_mask(PirType ty) {
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_I8)  return UINT64_C(0xFF);
        if (ty.u.scalar == PIR_SCALAR_I16) return UINT64_C(0xFFFF);
        if (ty.u.scalar == PIR_SCALAR_I32) return UINT64_C(0xFFFFFFFF);
    }
    return ~UINT64_C(0);
}

uint64_t pir_isel_switch_case_u64(const PirSwitchCase *sc, PirType ty) {
    uint64_t raw = sc->is_negative ? (UINT64_C(0) - sc->case_lo) : sc->case_lo;
    return raw & switch_type_mask(ty);
}

int64_t pir_isel_switch_case_s64(const PirSwitchCase *sc, PirType ty) {
    uint64_t uv = pir_isel_switch_case_u64(sc, ty);
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_I8)  return (int64_t)(int8_t)uv;
        if (ty.u.scalar == PIR_SCALAR_I16) return (int64_t)(int16_t)uv;
        if (ty.u.scalar == PIR_SCALAR_I32) return (int64_t)(int32_t)uv;
    }
    return (int64_t)uv;
}

PirSwitchPlan pir_isel_plan_switch(const PirInst *inst, bool allow_unsigned,
                                   uint32_t max_span, uint32_t max_density_mul,
                                   uint32_t density_add) {
    PirSwitchPlan plan;
    memset(&plan, 0, sizeof(plan));
    uint32_t nc = inst->switch_case_count;
    if (nc < 4u || max_span == 0u) return plan;

    uint64_t u_min = 0u, u_max = 0u;
    int64_t  s_min = 0,  s_max = 0;
    for (uint32_t i = 0u; i < nc; ++i) {
        uint64_t uv = pir_isel_switch_case_u64(&inst->switch_cases[i], inst->ty);
        int64_t  sv = pir_isel_switch_case_s64(&inst->switch_cases[i], inst->ty);
        if (i == 0u || uv < u_min) u_min = uv;
        if (i == 0u || uv > u_max) u_max = uv;
        if (i == 0u || sv < s_min) s_min = sv;
        if (i == 0u || sv > s_max) s_max = sv;
    }

    uint64_t u_diff = u_max - u_min;
    uint64_t s_diff = (uint64_t)s_max - (uint64_t)s_min;
    uint64_t max_lim = (uint64_t)nc * (uint64_t)max_density_mul + (uint64_t)density_add;
    bool u_ok = allow_unsigned && (u_diff < (uint64_t)max_span) && ((u_diff + 1u) <= max_lim);
    bool s_ok = (s_diff < (uint64_t)max_span) && ((s_diff + 1u) <= max_lim);

    if (u_ok && (!s_ok || u_diff <= s_diff)) {
        plan.use_jtable = true;
        plan.use_signed = false;
        plan.min_val    = (int64_t)u_min;
        plan.span       = (uint32_t)(u_diff + 1u);
    } else if (s_ok) {
        plan.use_jtable = true;
        plan.use_signed = true;
        plan.min_val    = s_min;
        plan.span       = (uint32_t)(s_diff + 1u);
    }
    return plan;
}

uint32_t pir_isel_build_jtable(MFunc *mf, const PirInst *inst, const PirSwitchPlan *plan,
                               uint32_t def_mblk, const uint32_t *case_mblks) {
    uint32_t *targs = (uint32_t *)malloc((size_t)plan->span * sizeof(uint32_t));
    if (!targs) abort();
    for (uint32_t i = 0u; i < plan->span; ++i) targs[i] = def_mblk;
    for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
        uint64_t idx;
        if (plan->use_signed) {
            int64_t sv = pir_isel_switch_case_s64(&inst->switch_cases[k], inst->ty);
            idx = (uint64_t)sv - (uint64_t)plan->min_val;
        } else {
            uint64_t uv = pir_isel_switch_case_u64(&inst->switch_cases[k], inst->ty);
            idx = uv - (uint64_t)plan->min_val;
        }
        if (idx < (uint64_t)plan->span) {
            targs[idx] = case_mblks[k];
        }
    }
    uint32_t jtid = mfunc_add_jtable(mf, plan->min_val, plan->span, targs, def_mblk);
    free(targs);
    return jtid;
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

void pir_frame_layout_slots_neg(MFunc *mf, uint64_t *cur_depth, int64_t fp_bias,
                                uint32_t default_align, uint32_t max_align,
                                uint64_t small_first_bytes) {
    uint64_t cur = *cur_depth;
    uint32_t npass = (small_first_bytes > 0u) ? 2u : 1u;
    for (uint32_t pass = 0u; pass < npass; ++pass) {
        for (uint32_t i = 0u; i < mf->slots.len; ++i) {
            MStackSlot *sl = &mf->slots.data[i];
            uint64_t sz = sl->size > 0u ? sl->size : 1u;
            if (small_first_bytes > 0u && ((pass == 0u) != (sz <= small_first_bytes))) {
                continue;
            }
            uint64_t al = sl->align > 0u ? (uint64_t)sl->align : (uint64_t)default_align;
            if (al < 1u) al = 1u;
            if (max_align > 0u && al > (uint64_t)max_align) al = (uint64_t)max_align;
            cur = pir_frame_align_up_u64(cur + sz, al);
            sl->fp_offset = fp_bias - (int64_t)cur;
        }
    }
    *cur_depth = cur;
}
