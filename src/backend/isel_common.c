/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "backend/backend.h"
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
        for (uint32_t i = 0u; i < ni; ++i) out->alloca_slot[i] = UINT32_MAX;
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op == PIR_OP_ALLOCA_PTR) {
                    uint64_t sz = ins->imm_u64 > 0u ? ins->imm_u64 : 1u;
                    uint32_t al = ins->align > 0u ? ins->align : default_alloca_align;
                    out->alloca_slot[iid] = mfunc_add_slot(mf, sz, al, false);
                } else if (ins->op == PIR_OP_ALLOCA_DYN) {
                    mf->has_alloca_dyn = true;
                }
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
    if (ty.kind == PIR_TYPE_VECTOR) return (uint8_t)(pir_vec_bits(ty.u.vec) / 8u);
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
 * Pre-Pass Analysis: Pure-DCE, Demanded-Bits (32-bit), & DIV/REM Pairing
 * ========================================================================= */

bool pir_isel_is_pure_dce_op(const PirInst *inst) {
    switch ((unsigned)inst->op) {
        case PIR_OP_TRUNC:
        case PIR_OP_ZEXT:
        case PIR_OP_SEXT:
        case PIR_OP_PTR_ADD:
            return true;
        case PIR_OP_SHL:
            return (inst->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u;
        case PIR_OP_ADD:
        case PIR_OP_SUB:
        case PIR_OP_MUL:
            return (inst->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u;
        default:
            return false;
    }
}

bool pir_isel_div_rem_flags_compat(bool is_signed, uint32_t div_flags, uint32_t rem_flags) {
    bool div_div0_trap = (div_flags & PIR_FLAG_UNSAFE) == 0u;
    bool rem_div0_trap = (rem_flags & PIR_FLAG_UNSAFE) == 0u;
    if (rem_div0_trap && !div_div0_trap) return false;
    if (is_signed) {
        bool div_ovf_trap = (div_flags & (PIR_FLAG_WRAP | PIR_FLAG_UNSAFE)) == 0u;
        bool rem_ovf_trap = (rem_flags & (PIR_FLAG_WRAP | PIR_FLAG_UNSAFE)) == 0u;
        if (rem_ovf_trap && !div_ovf_trap) return false;
    }
    return true;
}

static PirValueId isel_canon_val(const PirValueId *alias, uint32_t nv, PirValueId v) {
    if (!alias || v >= nv) return v;
    while (alias[v] != v && alias[v] < nv) v = alias[v];
    return v;
}

static bool isel_eval_const_u32_fn(const PirFunction *fn, const PirValueId *alias,
                                   const PirOperand *op, uint32_t *out) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out = pir_isel_eval_imm_u32(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && op->u.val < fn->values.len) {
        PirValueId v = isel_canon_val(alias, fn->values.len, op->u.val);
        PirInstId did = fn->values.data[v].def_inst;
        if (did != PIR_INVALID_ID && did < fn->insts.len) {
            const PirInst *d = &fn->insts.data[did];
            if (d->op == PIR_OP_CONST && d->operand_count >= 1u &&
                d->operands[0].kind == PIR_OPER_IMM_INT) {
                *out = pir_isel_eval_imm_u32(&d->operands[0]);
                return true;
            }
        }
    }
    return false;
}

static uint32_t isel_demanded_carry_mask(uint32_t m) {
    if (m == 0u) return 0u;
    m |= m >> 1u;
    m |= m >> 2u;
    m |= m >> 4u;
    m |= m >> 8u;
    m |= m >> 16u;
    return m;
}

static uint32_t isel_width_mask32(PirType ty) {
    uint8_t w = isel_scalar_bytes(ty, 4u);
    if (w == 1u) return 0xFFu;
    if (w == 2u) return 0xFFFFu;
    return 0xFFFFFFFFu;
}

static void isel_propagate_bt_demand(const PirFunction *fn, const PirValueId *alias,
                                     const PirBranchTarget *bt, uint32_t *dem, bool *changed) {
    if (bt->target >= fn->blocks.len) return;
    const PirBlock *tb = &fn->blocks.data[bt->target];
    uint32_t nv = fn->values.len;
    for (uint32_t a = 0u; a < bt->arg_count && a < tb->params.len; ++a) {
        if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
            PirValueId pv = isel_canon_val(alias, nv, tb->params.data[a]);
            PirValueId av = isel_canon_val(alias, nv, bt->args[a].u.val);
            uint32_t pd = (pv < nv) ? dem[pv] : 0xFFFFFFFFu;
            if ((dem[av] | pd) != dem[av]) {
                dem[av] |= pd;
                *changed = true;
            }
        }
    }
}

void pir_isel_compute_demanded_bits32(const PirFunction *fn,
                                      const PirValueId *val_alias,
                                      const uint8_t *inst_skip,
                                      uint32_t *out_demanded) {
    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;
    if (nv == 0u) return;
    memset(out_demanded, 0, (size_t)nv * sizeof(uint32_t));
    if (nb == 0u) return;

    uint32_t max_iters = (nb < 64u) ? 256u : (nb * 4u + 64u);
    if (max_iters > 4096u) max_iters = 4096u;
    bool converged = false;

    for (uint32_t iter = 0u; iter < max_iters; ++iter) {
        bool changed = false;
        bool rev = ((iter & 1u) == 0u);
        for (uint32_t bi = 0u; bi < nb; ++bi) {
            uint32_t b = rev ? (nb - 1u - bi) : bi;
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = blk->insts.len; j > 0u; --j) {
                PirInstId iid = blk->insts.data[j - 1u];
                if (inst_skip && inst_skip[iid]) continue;
                const PirInst *inst = &fn->insts.data[iid];

                uint32_t dm = 0xFFFFFFFFu;
                if (inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv) {
                    PirValueId rv0 = isel_canon_val(val_alias, nv, inst->results[0]);
                    dm = out_demanded[rv0];
                    if (inst->results[1] != PIR_INVALID_ID && inst->results[1] < nv) {
                        PirValueId rv1 = isel_canon_val(val_alias, nv, inst->results[1]);
                        dm |= out_demanded[rv1];
                    }
                }

                uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                            : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
                for (uint32_t t = 0u; t < nt; ++t) {
                    isel_propagate_bt_demand(fn, val_alias, &inst->targets[t], out_demanded, &changed);
                }
                for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                    isel_propagate_bt_demand(fn, val_alias, &inst->switch_cases[k].target, out_demanded, &changed);
                }

                uint32_t op_dm[4] = { 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu, 0xFFFFFFFFu };
                switch ((unsigned)inst->op) {
                    case PIR_OP_TRUNC:
                        op_dm[0] = dm & isel_width_mask32(inst->ty);
                        break;
                    case PIR_OP_ZEXT:
                        op_dm[0] = dm & isel_width_mask32(inst->operands[0].type);
                        break;
                    case PIR_OP_SEXT: {
                        uint32_t wm = isel_width_mask32(inst->operands[0].type);
                        op_dm[0] = ((dm & ~wm) == 0u) ? (dm & wm) : wm;
                        break;
                    }
                    case PIR_OP_ADD:
                    case PIR_OP_SUB:
                    case PIR_OP_MUL:
                        if ((inst->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                            uint32_t cm = isel_demanded_carry_mask(dm);
                            op_dm[0] = cm;
                            op_dm[1] = cm;
                        }
                        break;
                    case PIR_OP_AND: {
                        uint32_t k0 = 0u, k1 = 0u;
                        bool h0 = isel_eval_const_u32_fn(fn, val_alias, &inst->operands[0], &k0);
                        bool h1 = isel_eval_const_u32_fn(fn, val_alias, &inst->operands[1], &k1);
                        op_dm[0] = h1 ? (dm & k1) : dm;
                        op_dm[1] = h0 ? (dm & k0) : dm;
                        break;
                    }
                    case PIR_OP_OR:
                    case PIR_OP_XOR:
                        op_dm[0] = dm;
                        op_dm[1] = dm;
                        break;
                    case PIR_OP_SHL:
                        if ((inst->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                            uint32_t bits = (uint32_t)isel_scalar_bytes(inst->ty, 4u) * 8u;
                            uint32_t sh = 0u;
                            if (isel_eval_const_u32_fn(fn, val_alias, &inst->operands[1], &sh) &&
                                sh < bits && sh < 32u) {
                                op_dm[0] = dm >> sh;
                            } else {
                                op_dm[0] = isel_demanded_carry_mask(dm);
                            }
                        }
                        break;
                    case PIR_OP_SELECT:
                        op_dm[0] = 0xFFFFFFFFu;
                        if (!pir_isel_is_fp_type(inst->ty)) {
                            op_dm[1] = dm;
                            op_dm[2] = dm;
                        }
                        break;
                    case PIR_OP_STORE:
                    case PIR_OP_ATOMIC_STORE:
                        if (!pir_isel_is_fp_type(inst->ty)) {
                            op_dm[0] = isel_width_mask32(inst->ty);
                        }
                        op_dm[1] = 0xFFFFFFFFu;
                        break;
                    case PIR_OP_RET:
                        if (inst->operand_count == 1u &&
                            (fn->attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u) {
                            PirType rty = pir_fn_ret_type(fn, 0u);
                            if (rty.kind == PIR_TYPE_SCALAR &&
                                (rty.u.scalar == PIR_SCALAR_I8 || rty.u.scalar == PIR_SCALAR_I16)) {
                                op_dm[0] = (rty.u.scalar == PIR_SCALAR_I8) ? 0xFFu : 0xFFFFu;
                            }
                        }
                        break;
                    default:
                        break;
                }

                for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                    if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                        PirValueId ov = isel_canon_val(val_alias, nv, inst->operands[k].u.val);
                        uint32_t d = (k < 4u) ? op_dm[k] : 0xFFFFFFFFu;
                        if ((out_demanded[ov] | d) != out_demanded[ov]) {
                            out_demanded[ov] |= d;
                            changed = true;
                        }
                    }
                }
            }
        }
        if (!changed) {
            converged = true;
            break;
        }
    }

    if (!converged) {
        for (uint32_t v = 0u; v < nv; ++v) out_demanded[v] = 0xFFFFFFFFu;
    } else if (val_alias) {
        for (uint32_t v = 0u; v < nv; ++v) {
            PirValueId cv = isel_canon_val(val_alias, nv, v);
            if (cv != v) out_demanded[v] = out_demanded[cv];
        }
    }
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
            PirValueId sv_id = aop->u.val;
            MVReg sv = val_vreg[sv_id];
            if (sv == dvreg) continue;
            bool folded_imm = false;
            if (dvi->rclass == MREG_CLASS_GP && sv_id < fn->values.len) {
                PirInstId cdid = fn->values.data[sv_id].def_inst;
                if (cdid != PIR_INVALID_ID) {
                    const PirInst *cins = &fn->insts.data[cdid];
                    if (cins->op == PIR_OP_CONST && cins->operand_count == 1u &&
                        cins->operands[0].kind == PIR_OPER_IMM_INT) {
                        uint64_t bits = pir_isel_eval_imm_u64(&cins->operands[0]);
                        uint64_t m = (dvi->byte_size <= 4u) ? (bits & 0xFFFFFFFFu) : bits;
                        bool one_insn = ((m & ~UINT64_C(0xFFFF)) == 0u) ||
                                        (dvi->byte_size <= 4u && (m >> 16u) == 0xFFFFu) ||
                                        (dvi->byte_size == 8u && (~m & ~UINT64_C(0xFFFF)) == 0u);
                        if (one_insn) {
                            ents[cnt].src_is_imm = true;
                            ents[cnt].imm_bits   = bits;
                            folded_imm = true;
                        }
                    }
                }
            }
            if (!folded_imm) {
                ents[cnt].src = sv;
            }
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
    PIR_VEC_PUSH(&mf->blocks.data[tramp].insts, minst_make_1(jmp_op, 0u, loc, mop_block(dst_mb)));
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

void pir_frame_emit_rv_add_off(MInstVec *out, uint8_t ptr_w, int64_t simm_min, int64_t simm_max,
                               MPReg dst, MPReg base, int64_t off, MPReg scratch, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            PIR_VEC_PUSH(out, minst_make_2(MI_RV32_MV, ptr_w, loc,
                                           mop_preg_def(dst), mop_preg_use(base)));
        }
        return;
    }
    if (off >= simm_min && off <= simm_max) {
        PIR_VEC_PUSH(out, minst_make_3(MI_RV32_ADDI, ptr_w, loc,
                                       mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
        return;
    }
    PIR_VEC_PUSH(out, minst_make_2(MI_RV32_LI, ptr_w, loc, mop_preg_def(scratch), mop_imm(off)));
    PIR_VEC_PUSH(out, minst_make_3(MI_RV32_ADD, ptr_w, loc,
                                   mop_preg_def(dst), mop_preg_use(base), mop_preg_use(scratch)));
}

void pir_frame_emit_rv_mem_off(MInstVec *out, uint8_t ptr_w, int64_t simm_min, int64_t simm_max,
                               bool is_load, bool is_fp, MPReg reg, MPReg base, int64_t off,
                               uint8_t width, MPReg addr_scratch, uint32_t loc) {
    MOpcode op = is_load ? (is_fp ? MI_RV32_FLD : MI_RV32_LD)
                         : (is_fp ? MI_RV32_FST : MI_RV32_ST);
    uint8_t mw = (ptr_w == 8u) ? (is_fp ? ((width == 4u) ? 4u : 8u) : 8u) : width;
    bool mark_signed = (ptr_w == 8u);
    if (off >= simm_min && off <= simm_max) {
        MInst m = minst_make_3(op, mw, loc,
                               is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                               mop_preg_use(base), mop_imm(off));
        if (mark_signed) m.is_signed = true;
        PIR_VEC_PUSH(out, m);
        return;
    }
    MPReg addr = (ptr_w == 8u && is_load && !is_fp && reg != base) ? reg : addr_scratch;
    pir_frame_emit_rv_add_off(out, ptr_w, simm_min, simm_max, addr, base, off, addr, loc);
    MInst m = minst_make_3(op, mw, loc,
                           is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                           mop_preg_use(addr), mop_imm(0));
    if (mark_signed) m.is_signed = true;
    PIR_VEC_PUSH(out, m);
}

static void sparc_emit_slot_mem(MInstVec *out, bool is_load, uint8_t ptr_w,
                                MPReg reg, MPReg base, int64_t off, uint8_t w,
                                bool is_signed, uint8_t align_w, uint32_t loc) {
    bool is_fp = (reg >= 32u && reg < 64u);
    if (is_fp) {
        MInst m = minst_make_3(is_load ? MI_T2_VLD : MI_T2_VST, (w == 8u) ? 8u : 4u, loc,
                               is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                               mop_preg_use(base), mop_imm(off));
        m.aux_width = align_w;
        PIR_VEC_PUSH(out, m);
        return;
    }
    uint8_t mw = (w == 1u || w == 2u || w == 4u || (ptr_w == 8u && w == 8u)) ? w : ptr_w;
    MInst m = minst_make_3(is_load ? MI_T2_LD : MI_T2_ST, mw, loc,
                           is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                           mop_preg_use(base), mop_imm(off));
    if (is_load) m.is_signed = is_signed;
    m.aux_width = align_w;
    PIR_VEC_PUSH(out, m);
}

bool pir_frame_lower_sparc(MFunc *mf, bool is_64) {
    const uint8_t  ptr_w        = is_64 ? 8u : 4u;
    const int64_t  stack_bias   = is_64 ? 2047 : 0;
    const uint32_t max_align    = is_64 ? 16u : 8u;
    const uint64_t out_hdr      = is_64 ? 176u : 92u;
    const uint64_t min_out_area = is_64 ? 176u : 96u;
    const int64_t  inarg_base   = stack_bias + (is_64 ? 128 : 68);
    const int64_t  outarg_base  = stack_bias + (int64_t)out_hdr;

    uint64_t cur = 8u;
    pir_frame_layout_slots_neg(mf, &cur, stack_bias, ptr_w, max_align, 64u);
    uint64_t local_sz = pir_frame_align_up_u64(cur, 16u);
    uint64_t out_area = pir_frame_align_up_u64(out_hdr + mf->max_out_args_bytes, 16u);
    if (out_area < min_out_area) out_area = min_out_area;
    uint64_t frame_sz = pir_frame_align_up_u64(out_area + local_sz, 16u);
    mf->local_frame_size = frame_sz;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            MInst sv = minst_make_1(MI_T2_PUSH, ptr_w, 0u, mop_imm(-(int64_t)frame_sz));
            sv.aux_id = 1u;
            PIR_VEC_PUSH(&out, sv);
            if (mf->is_variadic) {
                for (uint32_t r = 0u; r < 6u; ++r) {
                    sparc_emit_slot_mem(&out, false, ptr_w, SPARC_I(r), SPARC_FP_REG,
                                        inarg_base + (int64_t)(r * (uint32_t)ptr_w),
                                        ptr_w, false, 0u, 0u);
                }
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) {
                continue;
            } else if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg, s = ins.ops[1].u.preg;
                if (d != s) {
                    bool is_fp = (d >= 32u && d < 64u);
                    PIR_VEC_PUSH(&out, minst_make_2(is_fp ? MI_T2_VMOV_F : MI_T2_MOV,
                                                    is_fp ? ((ins.width == 8u) ? 8u : 4u) : ptr_w,
                                                    loc, mop_preg_def(d), mop_preg_use(s)));
                }
            } else if (ins.op == MI_LOAD_SLOT || ins.op == MI_STORE_SLOT) {
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM)
                                ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                sparc_emit_slot_mem(&out, ins.op == MI_LOAD_SLOT, ptr_w,
                                    ins.ops[0].u.preg, SPARC_FP_REG, off, ins.width,
                                    ins.is_signed, ins.aux_width, loc);
            } else if (ins.op == MI_FRAME_ADDR) {
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM)
                                ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                PIR_VEC_PUSH(&out, minst_make_3(MI_T2_ADDI, ptr_w, loc,
                                                mop_preg_def(ins.ops[0].u.preg),
                                                mop_preg_use(SPARC_FP_REG), mop_imm(off)));
            } else if (ins.op == MI_LOAD_INARG) {
                sparc_emit_slot_mem(&out, true, ptr_w, ins.ops[0].u.preg, SPARC_FP_REG,
                                    inarg_base + ins.ops[1].u.imm, ins.width, false, 0u, loc);
            } else if (ins.op == MI_STORE_OUTARG) {
                sparc_emit_slot_mem(&out, false, ptr_w, ins.ops[0].u.preg, SPARC_SP,
                                    outarg_base + ins.ops[1].u.imm, ins.width, false, 0u, loc);
            } else if (ins.op == MI_T2_ADJ_SP && ins.op_count == 3u) {
                ins.aux_id = (uint32_t)(stack_bias + (int64_t)out_area);
                PIR_VEC_PUSH(&out, ins);
            } else if (ins.op == MI_VA_START) {
                int64_t va_off = inarg_base + (int64_t)mf->va_fixed_stack_bytes;
                PIR_VEC_PUSH(&out, minst_make_2(MI_VA_START, ptr_w, loc,
                                                mop_preg_use(ins.ops[0].u.preg), mop_imm(va_off)));
            } else if (ins.op == MI_T2_RET) {
                /* Fold preceding GP return-reg mov/li/add/addi into `ret; restore` delay slot. */
                if (out.len > 0u) {
                    MInst prev = out.data[out.len - 1u];
                    if (prev.op_count >= 2u && prev.ops[0].kind == MOP_PREG &&
                        prev.ops[0].u.preg >= SPARC_I(0u) && prev.ops[0].u.preg <= SPARC_I(5u)) {
                        MPReg ret_dst = SPARC_O((uint32_t)(prev.ops[0].u.preg - SPARC_I(0u)));
                        if (prev.op == MI_T2_MOV && prev.op_count == 2u &&
                            prev.ops[1].kind == MOP_PREG) {
                            out.len--;
                            if (prev.ops[1].u.preg != prev.ops[0].u.preg) {
                                ins.op_count = 3u;
                                ins.ops[0] = mop_preg_def(ret_dst);
                                ins.ops[1] = mop_preg_use(SPARC_G0);
                                ins.ops[2] = mop_preg_use(prev.ops[1].u.preg);
                            }
                        } else if (prev.op == MI_T2_LI && prev.op_count == 2u &&
                                   prev.ops[1].kind == MOP_IMM) {
                            int64_t imm = is_64 ? prev.ops[1].u.imm
                                                : (int64_t)(int32_t)(uint32_t)prev.ops[1].u.imm;
                            if (imm >= -4096 && imm <= 4095) {
                                out.len--;
                                ins.op_count = 3u;
                                ins.ops[0] = mop_preg_def(ret_dst);
                                ins.ops[1] = mop_preg_use(SPARC_G0);
                                ins.ops[2] = mop_imm(imm);
                            }
                        } else if (prev.op == MI_T2_ADD && prev.op_count == 3u &&
                                   prev.ops[1].kind == MOP_PREG && prev.ops[2].kind == MOP_PREG) {
                            out.len--;
                            ins.op_count = 3u;
                            ins.ops[0] = mop_preg_def(ret_dst);
                            ins.ops[1] = mop_preg_use(prev.ops[1].u.preg);
                            ins.ops[2] = mop_preg_use(prev.ops[2].u.preg);
                        } else if (prev.op == MI_T2_ADDI && prev.op_count == 3u &&
                                   prev.ops[1].kind == MOP_PREG && prev.ops[2].kind == MOP_IMM) {
                            int64_t imm = is_64 ? prev.ops[2].u.imm
                                                : (int64_t)(int32_t)(uint32_t)prev.ops[2].u.imm;
                            if (imm >= -4096 && imm <= 4095) {
                                out.len--;
                                ins.op_count = 3u;
                                ins.ops[0] = mop_preg_def(ret_dst);
                                ins.ops[1] = mop_preg_use(prev.ops[1].u.preg);
                                ins.ops[2] = mop_imm(imm);
                            }
                        }
                    }
                }
                PIR_VEC_PUSH(&out, ins);
            } else {
                PIR_VEC_PUSH(&out, ins);
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }
    return true;
}

void pir_a64_emit_mov_imm(MInstVec *out, MOperand dst_def, MOperand dst_defuse,
                          uint64_t val, uint8_t width, uint32_t loc) {
    if (width <= 4u) {
        val &= 0xFFFFFFFFu;
        uint16_t lo = (uint16_t)(val & 0xFFFFu);
        uint16_t hi = (uint16_t)((val >> 16u) & 0xFFFFu);
        if (hi == 0xFFFFu) {
            MInst m = minst_make_2(MI_A64_MOVN, 4u, loc, dst_def, mop_imm((uint16_t)(~lo)));
            m.aux_width = 0u;
            PIR_VEC_PUSH(out, m);
            return;
        }
        MInst m = minst_make_2(MI_A64_MOVZ, 4u, loc, dst_def, mop_imm(lo));
        m.aux_width = 0u;
        PIR_VEC_PUSH(out, m);
        if (hi != 0u) {
            MInst k = minst_make_2(MI_A64_MOVK, 4u, loc, dst_defuse, mop_imm(hi));
            k.aux_width = 16u;
            PIR_VEC_PUSH(out, k);
        }
        return;
    }
    uint16_t chunks[4] = {
        (uint16_t)(val & 0xFFFFu),
        (uint16_t)((val >> 16u) & 0xFFFFu),
        (uint16_t)((val >> 32u) & 0xFFFFu),
        (uint16_t)((val >> 48u) & 0xFFFFu)
    };
    uint32_t zcnt = 0u, fcnt = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (chunks[i] == 0u) zcnt++;
        if (chunks[i] == 0xFFFFu) fcnt++;
    }
    bool use_movn = (fcnt > zcnt);
    uint16_t skip = use_movn ? 0xFFFFu : 0u;
    bool first = true;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (chunks[i] == skip && !(first && i == 3u)) continue;
        if (first) {
            MInst m = minst_make_2(use_movn ? MI_A64_MOVN : MI_A64_MOVZ, 8u, loc,
                                   dst_def, mop_imm(use_movn ? (uint16_t)(~chunks[i]) : chunks[i]));
            m.aux_width = (uint8_t)(i * 16u);
            PIR_VEC_PUSH(out, m);
            first = false;
        } else {
            MInst k = minst_make_2(MI_A64_MOVK, 8u, loc, dst_defuse, mop_imm(chunks[i]));
            k.aux_width = (uint8_t)(i * 16u);
            PIR_VEC_PUSH(out, k);
        }
    }
}
