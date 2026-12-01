/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "opt/opt.h"

#include <stdlib.h>
#include <string.h>

#include "analysis/alias.h"
#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "analysis/loops.h"
#include "lower/lower.h"

static bool op_is_invariant(const PirFunction *fn, const PirLoop *lp, PirOperand op) {
    if (op.kind != PIR_OPER_VAL) return true;
    if (op.u.val >= fn->values.len) return false;
    PirBlockId db = fn->values.data[op.u.val].def_block;
    if (db == PIR_INVALID_ID) return true; /* Function parameter */
    if (db >= lp->num_blocks) return true;
    return !lp->in_loop[db];
}

static bool all_ops_invariant(const PirFunction *fn, const PirLoop *lp, const PirInst *ins) {
    for (uint32_t i = 0u; i < ins->operand_count; ++i) {
        if (!op_is_invariant(fn, lp, ins->operands[i])) return false;
    }
    return true;
}

static uint32_t loop_scan_effects(const PirModule *mod, const PirFunction *fn, const PirLoop *lp) {
    uint32_t eff = PIR_EFF_NONE;
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            eff |= pir_inst_effects(mod, fn, &fn->insts.data[blk->insts.data[j]]);
        }
    }
    return eff;
}

static bool alloca_init_dominates(const PirFunction *fn, const PirDom *dom,
                                  PirBlockId target_blk, PirInstId alloca_id,
                                  uint64_t load_off, uint32_t load_sz, uint8_t ptr_bytes) {
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (b == target_blk || !pir_dom_dominates(dom, b, target_blk)) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *st = &fn->insts.data[blk->insts.data[j]];
            if (st->op != PIR_OP_STORE || st->operand_count != 2u) continue;
            uint32_t ssz = pir_type_bits(st->ty, ptr_bytes) / 8u;
            if (ssz < load_sz) continue;
            PirPtrInfo spi = pir_alias_decompose(fn, st->operands[1], ptr_bytes);
            if (spi.kind == PIR_PTR_ALLOCA && spi.obj_id == alloca_id &&
                spi.has_offset && spi.offset >= 0 &&
                (uint64_t)spi.offset <= load_off &&
                load_off - (uint64_t)spi.offset <= (uint64_t)(ssz - load_sz)) {
                return true;
            }
        }
    }
    return false;
}

static bool load_is_safe_to_hoist(const PirModule *mod, const PirFunction *fn,
                                  const PirTargetSpec *target, const PirDom *dom,
                                  const PirLoop *lp, PirBlockId b, uint32_t inst_idx,
                                  const PirInst *ins, bool has_barrier) {
    if (ins->op != PIR_OP_LOAD || (ins->flags & PIR_FLAG_VOLATILE) || has_barrier) return false;
    if (!op_is_invariant(fn, lp, ins->operands[0])) return false;

    uint32_t lsz = pir_type_bits(ins->ty, target->ptr_bytes) / 8u;
    if (lsz == 0u) return false;

    /* Verify no store inside the loop may alias this load. */
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *st = &fn->insts.data[blk->insts.data[j]];
            if (st->op == PIR_OP_STORE) {
                uint32_t ssz = pir_type_bits(st->ty, target->ptr_bytes) / 8u;
                if (pir_alias_query(fn, ins->operands[0], lsz, st->operands[1], ssz, target->ptr_bytes) != PIR_ALIAS_NO) {
                    return false;
                }
            }
        }
    }

    /* Dereference safety: a header load is guaranteed to execute on loop entry only if
     * no preceding instruction in the header can trap, diverge, or exit. Otherwise, only
     * provably in-bounds loads from known stack allocas or defined globals are safe to
     * speculate; `restrict` (noalias) pointer parameters may be NULL or out-of-bounds. */
    if (b == lp->header) {
        const PirBlock *hblk = &fn->blocks.data[b];
        bool preceded_by_hazard = false;
        for (uint32_t k = 0u; k < inst_idx; ++k) {
            if ((pir_inst_effects(mod, fn, &fn->insts.data[hblk->insts.data[k]]) & PIR_EFF_MAY_TRAP) != 0u) {
                preceded_by_hazard = true;
                break;
            }
        }
        if (!preceded_by_hazard) return true;
    }
    PirPtrInfo pi = pir_alias_decompose(fn, ins->operands[0], target->ptr_bytes);
    if (pi.kind == PIR_PTR_GLOBAL && pi.has_offset && pi.offset >= 0 && pi.global_name) {
        for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
            const PirGlobal *g = &mod->globals.data[gi];
            if (g->name && strcmp(g->name, pi.global_name) == 0) {
                if (g->linkage != PIR_LINK_WEAK) {
                    PirTypeLayout gly;
                    memset(&gly, 0, sizeof(gly));
                    gly.align = 1u;
                    if (g->has_type) gly = pir_type_layout(mod, target, g->type);
                    uint64_t gsz = g->flat_size > 0u ? g->flat_size : gly.size;
                    uint32_t ga  = g->align ? g->align : gly.align;
                    if (gsz > 0u &&
                        (uint64_t)pi.offset <= gsz &&
                        (uint64_t)lsz <= gsz - (uint64_t)pi.offset &&
                        (ins->align <= 1u ||
                         (ga >= ins->align && ((uint64_t)pi.offset % ins->align) == 0u))) {
                        return true;
                    }
                }
                break;
            }
        }
    }
    if (pi.kind == PIR_PTR_ALLOCA && pi.has_offset && pi.offset >= 0 &&
        pi.obj_id < fn->insts.len && fn->insts.data[pi.obj_id].op == PIR_OP_ALLOCA_PTR) {
        const PirInst *al = &fn->insts.data[pi.obj_id];
        if ((uint64_t)pi.offset <= al->imm_u64 &&
            (uint64_t)lsz <= al->imm_u64 - (uint64_t)pi.offset &&
            (ins->align <= 1u ||
             (al->align >= ins->align && ((uint64_t)pi.offset % ins->align) == 0u)) &&
            alloca_init_dominates(fn, dom, lp->header, pi.obj_id,
                                  (uint64_t)pi.offset, lsz, target->ptr_bytes)) {
            return true;
        }
    }
    return false;
}

static uint32_t licm_scalar_int_bits(PirType ty) {
    if (ty.kind != PIR_TYPE_SCALAR || !pir_scalar_is_int(ty.u.scalar)) return 0u;
    uint32_t b = pir_scalar_bits(ty.u.scalar, 8u);
    return (b <= 64u) ? b : 0u;
}

static uint64_t licm_mask_bits(uint32_t bits) {
    return (bits >= 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - UINT64_C(1));
}

static int64_t licm_sext_bits(uint64_t v, uint32_t bits) {
    if (bits >= 64u) return (int64_t)v;
    uint64_t sign = UINT64_C(1) << (bits - 1u);
    v &= licm_mask_bits(bits);
    if ((v & sign) != 0u) v |= ~licm_mask_bits(bits);
    return (int64_t)v;
}

static bool licm_has_trap_flag(uint32_t flags) {
    return (flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u;
}

static PirInstId licm_insert_before_term(PirFunction *fn, PirBlockId blk_id, PirInst new_ins) {
    PirInstId iid = pir_fn_append_inst(fn, NULL, new_ins);
    PirInstIdVec *dst = &fn->blocks.data[blk_id].insts;
    PIR_VEC_PUSH(dst, iid);
    if (dst->len >= 2u) {
        PirInstId term = dst->data[dst->len - 2u];
        dst->data[dst->len - 2u] = iid;
        dst->data[dst->len - 1u] = term;
    }
    const PirInst *ins = &fn->insts.data[iid];
    uint32_t rc = pir_inst_result_count(ins);
    for (uint32_t r = 0u; r < rc; ++r) {
        PirValueId rv = pir_inst_result(ins, r);
        if (rv != PIR_INVALID_ID) fn->values.data[rv].def_block = blk_id;
    }
    return iid;
}

static PirInstId licm_insert_at(PirFunction *fn, PirBlockId blk_id, uint32_t pos, PirInst new_ins) {
    PirInstId iid = pir_fn_append_inst(fn, NULL, new_ins);
    PirInstIdVec *dst = &fn->blocks.data[blk_id].insts;
    PIR_VEC_PUSH(dst, iid);
    for (uint32_t k = dst->len - 1u; k > pos; --k) {
        dst->data[k] = dst->data[k - 1u];
    }
    dst->data[pos] = iid;
    const PirInst *ins = &fn->insts.data[iid];
    uint32_t rc = pir_inst_result_count(ins);
    for (uint32_t r = 0u; r < rc; ++r) {
        PirValueId rv = pir_inst_result(ins, r);
        if (rv != PIR_INVALID_ID) fn->values.data[rv].def_block = blk_id;
    }
    return iid;
}

static void licm_remove_inst_at(PirFunction *fn, PirBlockId blk_id, uint32_t pos) {
    PirInstIdVec *list = &fn->blocks.data[blk_id].insts;
    if (pos >= list->len) return;
    PirInstId iid = list->data[pos];
    const PirInst *ins = &fn->insts.data[iid];
    uint32_t rc = pir_inst_result_count(ins);
    for (uint32_t r = 0u; r < rc; ++r) {
        PirValueId rv = pir_inst_result(ins, r);
        if (rv != PIR_INVALID_ID && rv < fn->values.len) {
            fn->values.data[rv].def_inst  = PIR_INVALID_ID;
            fn->values.data[rv].def_block = PIR_INVALID_ID;
        }
    }
    for (uint32_t k = pos; k + 1u < list->len; ++k) {
        list->data[k] = list->data[k + 1u];
    }
    list->len--;
}

static void licm_append_edge_arg(PirModule *mod, PirBranchTarget *bt, PirOperand arg) {
    uint32_t old_n = bt->arg_count;
    PirOperand *na = pir_alloc_ops(mod, old_n + 1u);
    for (uint32_t k = 0u; k < old_n; ++k) {
        na[k] = bt->args[k];
    }
    na[old_n]     = arg;
    bt->args      = na;
    bt->arg_count = old_n + 1u;
}

static bool licm_match_add_inv_var(const PirModule *mod, const PirFunction *fn, const PirLoop *lp,
                                   const PirInst *add_ins, PirType idx_ty,
                                   PirOperand *inv_out, PirOperand *var_out) {
    if (add_ins->op != PIR_OP_ADD || add_ins->operand_count != 2u) return false;
    if (!pir_type_eq(add_ins->ty, idx_ty) || licm_has_trap_flag(add_ins->flags)) return false;

    PirOperand o0 = add_ins->operands[0];
    PirOperand o1 = add_ins->operands[1];
    bool inv0 = op_is_invariant(fn, lp, o0);
    bool inv1 = op_is_invariant(fn, lp, o1);
    if (inv0 == inv1) return false;

    PirOperand inv_op = inv0 ? o0 : o1;
    PirOperand var_op = inv0 ? o1 : o0;
    if (inv_op.kind == PIR_OPER_UNDEF || pir_op_is_tls_sym(mod, &inv_op)) return false;
    if (var_op.kind != PIR_OPER_VAL) return false;
    if (!pir_type_eq(inv_op.type, idx_ty) || !pir_type_eq(var_op.type, idx_ty)) return false;

    uint64_t cv = 0u;
    if (pir_op_const_int(fn, inv_op, &cv) && cv == 0u) return false;

    *inv_out = inv_op;
    *var_out = var_op;
    return true;
}

/* Count distinct GP/pointer values live into lp (defined outside lp and used inside lp)
 * plus GP/pointer header block parameters, to cap base-splitting on GP-constrained Thumb-2. */
static uint32_t licm_count_loop_gp_pressure(const PirFunction *fn, const PirLoop *lp) {
    uint32_t nv = fn->values.len;
    bool *seen = (bool *)calloc(nv, sizeof(bool));
    if (!seen) abort();
    uint32_t cnt = 0u;
    const PirBlock *hblk = &fn->blocks.data[lp->header];
    for (uint32_t p = 0u; p < hblk->params.len; ++p) {
        PirValueId pv = hblk->params.data[p];
        if (pv < nv && !seen[pv] && !pir_type_is_float(fn->values.data[pv].type) &&
            fn->values.data[pv].type.kind != PIR_TYPE_VECTOR) {
            seen[pv] = true;
            cnt++;
        }
    }
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind != PIR_OPER_VAL) continue;
                PirValueId v = ins->operands[k].u.val;
                if (v >= nv || seen[v]) continue;
                if (pir_type_is_float(fn->values.data[v].type) ||
                    fn->values.data[v].type.kind == PIR_TYPE_VECTOR) continue;
                if (op_is_invariant(fn, lp, ins->operands[k])) {
                    seen[v] = true;
                    cnt++;
                }
            }
        }
    }
    free(seen);
    return cnt;
}

/* Loop-Invariant Base Splitting:
 * Split ptr_add(base, (inv + var) [<< k | * inv_S]) into:
 *   preheader: inv_base = ptr_add(base, inv [<< k | * inv_S])
 *   in-loop:   ptr_add(inv_base, var [<< k | * inv_S]) */
static bool licm_try_split_inv_base(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                                    const PirCfg *cfg, PirLoop *lp, PirBlockId b,
                                    uint32_t *j_io, uint32_t *split_count_io, bool *rebuilt_needed) {
    if (target && target->arch == PIR_ARCH_THUMB2 && *split_count_io >= 2u) return false;
    PirInstId iid = fn->blocks.data[b].insts.data[*j_io];
    const PirInst *ins = &fn->insts.data[iid];
    if (ins->op != PIR_OP_PTR_ADD || ins->operand_count != 2u) return false;
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return false;

    uint32_t pbits = licm_scalar_int_bits(ins->ty);
    if (!target || pbits == 0u || pbits != (uint32_t)target->ptr_bytes * 8u) return false;

    PirOperand base_op = ins->operands[0];
    PirOperand off_op  = ins->operands[1];
    if (base_op.kind == PIR_OPER_UNDEF || pir_op_is_tls_sym(mod, &base_op)) return false;
    if (!op_is_invariant(fn, lp, base_op)) return false;
    if (off_op.kind != PIR_OPER_VAL || op_is_invariant(fn, lp, off_op)) return false;
    if (off_op.u.val >= fn->values.len) return false;

    PirInstId def_id = fn->values.data[off_op.u.val].def_inst;
    if (def_id == PIR_INVALID_ID || def_id >= fn->insts.len) return false;
    const PirInst *def = &fn->insts.data[def_id];
    if (!pir_type_eq(def->ty, ins->ty) || licm_has_trap_flag(def->flags)) return false;

    enum { SPLIT_NONE = 0, SPLIT_SHL = 1, SPLIT_MUL = 2 } skind = SPLIT_NONE;
    PirOperand inv_op;
    PirOperand var_op;
    PirOperand scale_op;
    memset(&inv_op, 0, sizeof(inv_op));
    memset(&var_op, 0, sizeof(var_op));
    memset(&scale_op, 0, sizeof(scale_op));
    uint32_t shift_k = 0u;
    bool matched = false;

    if (licm_match_add_inv_var(mod, fn, lp, def, ins->ty, &inv_op, &var_op)) {
        skind   = SPLIT_NONE;
        matched = true;
    } else if (def->op == PIR_OP_SHL && def->operand_count == 2u) {
        uint64_t sh = 0u;
        if (def->operands[0].kind == PIR_OPER_VAL &&
            pir_op_const_int(fn, def->operands[1], &sh) && sh >= 1u && sh <= 3u &&
            def->operands[0].u.val < fn->values.len) {
            PirInstId aid = fn->values.data[def->operands[0].u.val].def_inst;
            if (aid != PIR_INVALID_ID && aid < fn->insts.len &&
                licm_match_add_inv_var(mod, fn, lp, &fn->insts.data[aid], ins->ty, &inv_op, &var_op)) {
                skind   = SPLIT_SHL;
                shift_k = (uint32_t)sh;
                matched = true;
            }
        }
    } else if (def->op == PIR_OP_MUL && def->operand_count == 2u) {
        for (int side = 0; side < 2 && !matched; ++side) {
            PirOperand sop = def->operands[side];
            PirOperand aop = def->operands[1 - side];
            if (!op_is_invariant(fn, lp, sop) || sop.kind == PIR_OPER_UNDEF ||
                pir_op_is_tls_sym(mod, &sop) || !pir_type_eq(sop.type, ins->ty)) {
                continue;
            }
            uint64_t sc = 0u;
            if (pir_op_const_int(fn, sop, &sc) && (sc == 0u || sc == 1u)) continue;
            if (aop.kind != PIR_OPER_VAL || aop.u.val >= fn->values.len) continue;
            PirInstId aid = fn->values.data[aop.u.val].def_inst;
            if (aid != PIR_INVALID_ID && aid < fn->insts.len &&
                licm_match_add_inv_var(mod, fn, lp, &fn->insts.data[aid], ins->ty, &inv_op, &var_op)) {
                skind    = SPLIT_MUL;
                scale_op = sop;
                matched  = true;
            }
        }
    }
    if (!matched) return false;
    if (target && target->arch == PIR_ARCH_THUMB2 && licm_count_loop_gp_pressure(fn, lp) >= 8u) {
        return false;
    }

    PirType  idx_ty   = ins->ty;
    PirType  ptr_ty   = fn->values.data[ins->results[0]].type;
    uint32_t src_line = ins->src_line;
    uint32_t loc_idx  = ins->loc_idx;

    uint32_t prev_nblks = fn->blocks.len;
    PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
    if (pre == PIR_INVALID_ID) return false;

    /* Emit inv_off and inv_base in preheader. */
    PirOperand inv_off_op = inv_op;
    if (skind == SPLIT_SHL) {
        PirValueId sh_v = pir_fn_new_val(mod, fn, "inv_sh", idx_ty, pre, PIR_INVALID_ID, 0u);
        PirInst sh = pir_make_inst(PIR_OP_SHL, idx_ty, src_line, loc_idx);
        sh.operand_count = 2u;
        sh.operands      = pir_alloc_ops(mod, 2u);
        sh.operands[0]   = inv_op;
        sh.operands[1]   = pir_op_imm_i(shift_k, false, idx_ty);
        sh.results[0]    = sh_v;
        licm_insert_before_term(fn, pre, sh);
        inv_off_op = pir_op_val(sh_v, idx_ty);
    } else if (skind == SPLIT_MUL) {
        PirValueId ml_v = pir_fn_new_val(mod, fn, "inv_ml", idx_ty, pre, PIR_INVALID_ID, 0u);
        PirInst ml = pir_make_inst(PIR_OP_MUL, idx_ty, src_line, loc_idx);
        ml.operand_count = 2u;
        ml.operands      = pir_alloc_ops(mod, 2u);
        ml.operands[0]   = inv_op;
        ml.operands[1]   = scale_op;
        ml.results[0]    = ml_v;
        licm_insert_before_term(fn, pre, ml);
        inv_off_op = pir_op_val(ml_v, idx_ty);
    }

    PirValueId inv_base_v = pir_fn_new_val(mod, fn, "inv_bp", ptr_ty, pre, PIR_INVALID_ID, 0u);
    PirInst iba = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, src_line, loc_idx);
    iba.flags         = PIR_FLAG_NONE;
    iba.operand_count = 2u;
    iba.operands      = pir_alloc_ops(mod, 2u);
    iba.operands[0]   = base_op;
    iba.operands[1]   = inv_off_op;
    iba.results[0]    = inv_base_v;
    licm_insert_before_term(fn, pre, iba);

    /* Emit var_off right before the ptr_add inside the loop. */
    PirOperand var_off_op = var_op;
    if (skind == SPLIT_SHL) {
        PirValueId vsh_v = pir_fn_new_val(mod, fn, "var_sh", idx_ty, b, PIR_INVALID_ID, 0u);
        PirInst vsh = pir_make_inst(PIR_OP_SHL, idx_ty, src_line, loc_idx);
        vsh.operand_count = 2u;
        vsh.operands      = pir_alloc_ops(mod, 2u);
        vsh.operands[0]   = var_op;
        vsh.operands[1]   = pir_op_imm_i(shift_k, false, idx_ty);
        vsh.results[0]    = vsh_v;
        licm_insert_at(fn, b, *j_io, vsh);
        (*j_io)++;
        var_off_op = pir_op_val(vsh_v, idx_ty);
    } else if (skind == SPLIT_MUL) {
        PirValueId vml_v = pir_fn_new_val(mod, fn, "var_ml", idx_ty, b, PIR_INVALID_ID, 0u);
        PirInst vml = pir_make_inst(PIR_OP_MUL, idx_ty, src_line, loc_idx);
        vml.operand_count = 2u;
        vml.operands      = pir_alloc_ops(mod, 2u);
        vml.operands[0]   = var_op;
        vml.operands[1]   = scale_op;
        vml.results[0]    = vml_v;
        licm_insert_at(fn, b, *j_io, vml);
        (*j_io)++;
        var_off_op = pir_op_val(vml_v, idx_ty);
    }

    PirInst *mut_ins = &fn->insts.data[iid];
    mut_ins->operands[0] = pir_op_val(inv_base_v, ptr_ty);
    mut_ins->operands[1] = var_off_op;
    mut_ins->flags &= ~(uint32_t)PIR_FLAG_INBOUNDS;

    if (fn->blocks.len != prev_nblks) {
        *rebuilt_needed = true;
    }
    return true;
}

static void licm_count_ops_uses(uint32_t *uses, uint32_t nvals, const PirOperand *ops, uint32_t n) {
    for (uint32_t k = 0u; k < n; ++k) {
        if (ops[k].kind == PIR_OPER_VAL && ops[k].u.val < nvals) {
            uses[ops[k].u.val]++;
        }
    }
}

static uint32_t *licm_build_use_counts(const PirFunction *fn) {
    uint32_t nvals = fn->values.len;
    uint32_t *uses = (uint32_t *)calloc(nvals ? nvals : 1u, sizeof(uint32_t));
    if (!uses) abort();
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            licm_count_ops_uses(uses, nvals, ins->operands, ins->operand_count);
            licm_count_ops_uses(uses, nvals, ins->targets[0].args, ins->targets[0].arg_count);
            licm_count_ops_uses(uses, nvals, ins->targets[1].args, ins->targets[1].arg_count);
            for (uint32_t c = 0u; c < ins->switch_case_count; ++c) {
                licm_count_ops_uses(uses, nvals, ins->switch_cases[c].target.args,
                                    ins->switch_cases[c].target.arg_count);
            }
        }
    }
    return uses;
}

/* Clean up dead pure non-trapping instructions inside lp after pointer strength reduction
 * so Rule 4c immediately observes exact remaining uses of the integer IV. */
static void licm_cleanup_dead_loop_insts(const PirModule *mod, PirFunction *fn, const PirLoop *lp) {
    bool progress = true;
    while (progress) {
        progress = false;
        uint32_t *uses = licm_build_use_counts(fn);
        uint32_t nvals = fn->values.len;
        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            uint32_t j = 0u;
            while (j + 1u < fn->blocks.data[b].insts.len) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                uint32_t eff = pir_inst_effects(mod, fn, ins);
                if ((eff & (PIR_EFF_MAY_TRAP | PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER |
                            PIR_EFF_REAL_CALL | PIR_EFF_CONTROL_FLOW)) == 0u &&
                    ins->op != PIR_OP_DBG_DECLARE && ins->op != PIR_OP_DBG_VALUE) {
                    uint32_t rc = pir_inst_result_count(ins);
                    bool any_used = false;
                    for (uint32_t r = 0u; r < rc; ++r) {
                        PirValueId rv = pir_inst_result(ins, r);
                        if (rv < nvals && uses[rv] > 0u) {
                            any_used = true;
                            break;
                        }
                    }
                    if (rc > 0u && !any_used) {
                        licm_remove_inst_at(fn, b, j);
                        progress = true;
                        continue;
                    }
                }
                j++;
            }
        }
        free(uses);
    }
}

static PirOperand licm_resolve_preheader_init(const PirFunction *fn, const PirCfg *cfg,
                                              PirBlockId pre, PirOperand op) {
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        const PirValueDef *vd = &fn->values.data[op.u.val];
        if (vd->def_inst == PIR_INVALID_ID && vd->def_block == pre &&
            pre < cfg->num_blocks && cfg->preds[pre].len == 1u) {
            PirBlockId p = cfg->preds[pre].data[0];
            const PirBlock *pb = &fn->blocks.data[p];
            if (pb->insts.len > 0u) {
                const PirInst *pt = &fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
                const PirBranchTarget *edge = NULL;
                if (pt->op == PIR_OP_JMP && pt->targets[0].target == pre) {
                    edge = &pt->targets[0];
                } else if (pt->op == PIR_OP_BR) {
                    bool m0 = (pt->targets[0].target == pre);
                    bool m1 = (pt->targets[1].target == pre);
                    if (m0 != m1) edge = m0 ? &pt->targets[0] : &pt->targets[1];
                }
                if (edge && vd->param_index < edge->arg_count) {
                    return edge->args[vd->param_index];
                }
            }
        }
    }
    return op;
}

static bool licm_invert_cmp(PirOpcode op, PirOpcode *out) {
    if (op == PIR_OP_CMP_EQ)   { *out = PIR_OP_CMP_NE;   return true; }
    if (op == PIR_OP_CMP_NE)   { *out = PIR_OP_CMP_EQ;   return true; }
    if (op == PIR_OP_CMP_LT_S) { *out = PIR_OP_CMP_GE_S; return true; }
    if (op == PIR_OP_CMP_LE_S) { *out = PIR_OP_CMP_GT_S; return true; }
    if (op == PIR_OP_CMP_GT_S) { *out = PIR_OP_CMP_LE_S; return true; }
    if (op == PIR_OP_CMP_GE_S) { *out = PIR_OP_CMP_LT_S; return true; }
    if (op == PIR_OP_CMP_LT_U) { *out = PIR_OP_CMP_GE_U; return true; }
    if (op == PIR_OP_CMP_LE_U) { *out = PIR_OP_CMP_GT_U; return true; }
    if (op == PIR_OP_CMP_GT_U) { *out = PIR_OP_CMP_LE_U; return true; }
    if (op == PIR_OP_CMP_GE_U) { *out = PIR_OP_CMP_LT_U; return true; }
    return false;
}

static bool licm_swap_cmp(PirOpcode op, PirOpcode *out) {
    if (op == PIR_OP_CMP_EQ)   { *out = PIR_OP_CMP_EQ;   return true; }
    if (op == PIR_OP_CMP_NE)   { *out = PIR_OP_CMP_NE;   return true; }
    if (op == PIR_OP_CMP_LT_S) { *out = PIR_OP_CMP_GT_S; return true; }
    if (op == PIR_OP_CMP_LE_S) { *out = PIR_OP_CMP_GE_S; return true; }
    if (op == PIR_OP_CMP_GT_S) { *out = PIR_OP_CMP_LT_S; return true; }
    if (op == PIR_OP_CMP_GE_S) { *out = PIR_OP_CMP_LE_S; return true; }
    if (op == PIR_OP_CMP_LT_U) { *out = PIR_OP_CMP_GT_U; return true; }
    if (op == PIR_OP_CMP_LE_U) { *out = PIR_OP_CMP_GE_U; return true; }
    if (op == PIR_OP_CMP_GT_U) { *out = PIR_OP_CMP_LT_U; return true; }
    if (op == PIR_OP_CMP_GE_U) { *out = PIR_OP_CMP_LE_U; return true; }
    return false;
}

/* Prove inv_limit >= 1 (signed if need_signed_pos, else unsigned != 0) on entry to out_blk. */
static bool licm_limit_proven_positive(const PirFunction *fn, const PirCfg *cfg,
                                       PirBlockId out_blk, uint32_t out_side, bool out_is_br,
                                       PirOperand inv_limit, PirType iv_ty, uint32_t iv_bits,
                                       bool need_signed_pos) {
    uint64_t mask = licm_mask_bits(iv_bits);
    uint64_t lc = 0u;
    if (pir_op_const_int(fn, inv_limit, &lc)) {
        if (need_signed_pos) return licm_sext_bits(lc, iv_bits) >= 1;
        return (lc & mask) >= 1u;
    }

    /* Check guard BR either directly at out_blk (when out_blk is BR -> header) or
     * walking up single-predecessor blocks from out_blk. */
    PirBlockId cur = out_blk;
    for (uint32_t hop = 0u; hop < 4u; ++hop) {
        PirBlockId gblk = PIR_INVALID_ID;
        uint32_t taken_side = 0u;
        if (hop == 0u && out_is_br) {
            gblk = out_blk;
            taken_side = out_side;
        } else {
            if (cur >= cfg->num_blocks || cfg->preds[cur].len != 1u) break;
            PirBlockId pred = cfg->preds[cur].data[0];
            const PirBlock *pb = &fn->blocks.data[pred];
            if (pb->insts.len == 0u) break;
            const PirInst *pt = &fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
            if (pt->op == PIR_OP_JMP && pt->targets[0].target == cur) {
                cur = pred;
                continue;
            }
            if (pt->op == PIR_OP_BR) {
                bool m0 = (pt->targets[0].target == cur);
                bool m1 = (pt->targets[1].target == cur);
                if (m0 != m1) {
                    gblk = pred;
                    taken_side = m0 ? 0u : 1u;
                }
            }
            if (gblk == PIR_INVALID_ID) break;
            cur = pred;
        }

        const PirBlock *gb = &fn->blocks.data[gblk];
        const PirInst *gt = &fn->insts.data[gb->insts.data[gb->insts.len - 1u]];
        if (gt->op == PIR_OP_BR && gt->operand_count == 1u &&
            gt->operands[0].kind == PIR_OPER_VAL && gt->operands[0].u.val < fn->values.len) {
            PirInstId cid = fn->values.data[gt->operands[0].u.val].def_inst;
            if (cid != PIR_INVALID_ID && cid < fn->insts.len) {
                const PirInst *gc = &fn->insts.data[cid];
                if (gc->operand_count == 2u && pir_type_eq(gc->ty, iv_ty)) {
                    PirOpcode gop = gc->op;
                    bool ok_cmp = true;
                    if (taken_side == 1u) ok_cmp = licm_invert_cmp(gop, &gop);
                    if (ok_cmp) {
                        uint64_t kv = 0u;
                        bool matched = false;
                        if (pir_operand_eq_exact(gc->operands[0], inv_limit) &&
                            pir_op_const_int(fn, gc->operands[1], &kv)) {
                            matched = true;
                        } else if (pir_operand_eq_exact(gc->operands[1], inv_limit) &&
                                   pir_op_const_int(fn, gc->operands[0], &kv) &&
                                   licm_swap_cmp(gop, &gop)) {
                            matched = true;
                        }
                        if (matched) {
                            int64_t sK  = licm_sext_bits(kv, iv_bits);
                            uint64_t uK = kv & mask;
                            if (need_signed_pos) {
                                if ((gop == PIR_OP_CMP_GT_S && sK >= 0) ||
                                    (gop == PIR_OP_CMP_GE_S && sK >= 1) ||
                                    (gop == PIR_OP_CMP_EQ   && sK >= 1)) {
                                    return true;
                                }
                            } else {
                                if ((gop == PIR_OP_CMP_NE   && uK == 0u) ||
                                    (gop == PIR_OP_CMP_GT_U) ||
                                    (gop == PIR_OP_CMP_GE_U && uK >= 1u) ||
                                    (gop == PIR_OP_CMP_GT_S && sK >= 0) ||
                                    (gop == PIR_OP_CMP_GE_S && sK >= 1) ||
                                    (gop == PIR_OP_CMP_EQ   && uK != 0u)) {
                                    return true;
                                }
                            }
                        }
                    }
                }
            }
        }
        if (hop == 0u && out_is_br) {
            /* Also allow checking pred of out_blk on next hop if out_blk wasn't the limit guard. */
            continue;
        }
    }
    return false;
}

static bool licm_match_mul_iv(const PirModule *mod, const PirFunction *fn, const PirLoop *lp,
                              const PirInst *mul_ins, PirValueId iv, PirType iv_ty,
                              PirOperand *stride_out) {
    if (mul_ins->op != PIR_OP_MUL || mul_ins->operand_count != 2u) return false;
    if (!pir_type_eq(mul_ins->ty, iv_ty) || licm_has_trap_flag(mul_ins->flags)) return false;
    for (int side = 0; side < 2; ++side) {
        PirOperand a = mul_ins->operands[side];
        PirOperand s = mul_ins->operands[1 - side];
        if (a.kind == PIR_OPER_VAL && a.u.val == iv &&
            op_is_invariant(fn, lp, s) && s.kind != PIR_OPER_UNDEF &&
            !pir_op_is_tls_sym(mod, &s) && pir_type_eq(s.type, iv_ty)) {
            uint64_t sc = 0u;
            if (pir_op_const_int(fn, s, &sc) && sc == 0u) return false;
            *stride_out = s;
            return true;
        }
    }
    return false;
}

static bool licm_check_rule_4b_mem_use(const PirFunction *fn, const PirLoop *lp,
                                       PirBlockId latch_blk, PirValueId v) {
    uint32_t total_uses = 0u;
    bool has_fp_mem = false;
    bool single_latch_int_mem = false;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind != PIR_OPER_VAL || ins->operands[k].u.val != v) continue;
                total_uses++;
                bool is_mem = (ins->op == PIR_OP_LOAD && k == 0u) ||
                              (ins->op == PIR_OP_STORE && k == 1u);
                if (is_mem && b < lp->num_blocks && lp->in_loop[b]) {
                    if (pir_type_is_float(ins->ty)) {
                        has_fp_mem = true;
                    } else if (b == latch_blk) {
                        single_latch_int_mem = true;
                    }
                }
            }
            for (uint32_t s = 0u; s < 2u; ++s) {
                for (uint32_t k = 0u; k < ins->targets[s].arg_count; ++k) {
                    if (ins->targets[s].args[k].kind == PIR_OPER_VAL &&
                        ins->targets[s].args[k].u.val == v) {
                        total_uses++;
                    }
                }
            }
            for (uint32_t c = 0u; c < ins->switch_case_count; ++c) {
                for (uint32_t k = 0u; k < ins->switch_cases[c].target.arg_count; ++k) {
                    if (ins->switch_cases[c].target.args[k].kind == PIR_OPER_VAL &&
                        ins->switch_cases[c].target.args[k].u.val == v) {
                        total_uses++;
                    }
                }
            }
        }
    }
    if (has_fp_mem) return true;
    return (total_uses == 1u && single_latch_int_mem);
}

typedef struct {
    PirInstId  pa_iid;
    PirBlockId pa_blk;
    PirOperand inv_base;
    PirOperand inv_stride;
    PirOperand inv_off;
    uint32_t   shift_k;
    bool       is_rule_4a;
    bool       has_inv_off;
    PirType    ptr_ty;
    uint32_t   src_line;
    uint32_t   loc_idx;
    uint32_t   group_id;
} IvPtrCand;

typedef struct {
    PirOperand inv_base;
    PirOperand inv_stride;
    PirOperand inv_off;
    uint32_t   shift_k;
    bool       is_rule_4a;
    bool       has_inv_off;
    PirType    ptr_ty;
    uint32_t   src_line;
    uint32_t   loc_idx;
    bool       enabled;
} IvPtrGroup;

/* Affine Loop-Pointer IV Strength Reduction (Rules 4a, 4b, 4c). */
static bool licm_try_iv_sr(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                           const PirCfg *cfg, PirLoopInfo *li, uint32_t loop_idx,
                           bool has_call, bool *rebuilt_needed) {
    PirLoop *lp = &li->loops.data[loop_idx];
    PirBlockId h = lp->header;
    if (!target || h == 0u || h >= fn->blocks.len) return false;
    if (fn->blocks.data[h].params.len == 0u) return false;

    /* Scan EVERY block in fn (including unreachable blocks) to ensure exact edge inventory to h. */
    uint32_t out_edges  = 0u;
    uint32_t back_edges = 0u;
    PirBlockId out_blk   = PIR_INVALID_ID;
    uint32_t   out_side  = 0u;
    PirOpcode  out_op    = PIR_OP_JMP;
    PirBlockId latch_blk = PIR_INVALID_ID;
    uint32_t   latch_side = 0u;
    PirOpcode  latch_op   = PIR_OP_JMP;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        bool in_lp = (b < lp->num_blocks && lp->in_loop[b]);

        if (term->op == PIR_OP_JMP) {
            if (term->targets[0].target == h) {
                if (!cfg->reachable[b]) return false;
                if (in_lp) {
                    back_edges++;
                    latch_blk  = b;
                    latch_side = 0u;
                    latch_op   = PIR_OP_JMP;
                } else {
                    out_edges++;
                    out_blk  = b;
                    out_side = 0u;
                    out_op   = PIR_OP_JMP;
                }
            }
        } else if (term->op == PIR_OP_BR) {
            bool m0 = (term->targets[0].target == h);
            bool m1 = (term->targets[1].target == h);
            if (m0 && m1) return false;
            if (m0 || m1) {
                if (!cfg->reachable[b]) return false;
                uint32_t s = m0 ? 0u : 1u;
                if (in_lp) {
                    back_edges++;
                    latch_blk  = b;
                    latch_side = s;
                    latch_op   = PIR_OP_BR;
                } else {
                    out_edges++;
                    out_blk  = b;
                    out_side = s;
                    out_op   = PIR_OP_BR;
                }
            }
        } else {
            if (term->targets[0].target == h || term->targets[1].target == h) return false;
            for (uint32_t c = 0u; c < term->switch_case_count; ++c) {
                if (term->switch_cases[c].target.target == h) return false;
            }
        }
    }

    if (back_edges != 1u || out_edges == 0u) return false;

    bool is_innermost = true;
    for (uint32_t oi = 0u; oi < li->loops.len; ++oi) {
        if (oi != loop_idx && li->loops.data[oi].header < lp->num_blocks &&
            lp->in_loop[li->loops.data[oi].header]) {
            is_innermost = false;
            break;
        }
    }

    bool is_t2 = (target->arch == PIR_ARCH_THUMB2);
    bool is_top_tested = (h != latch_blk &&
                          fn->blocks.data[h].insts.len > 0u &&
                          fn->insts.data[fn->blocks.data[h].insts.data[fn->blocks.data[h].insts.len - 1u]].op == PIR_OP_BR &&
                          latch_op == PIR_OP_JMP);

    bool any_changed = false;
    uint32_t orig_nparams = fn->blocks.data[h].params.len;

    for (uint32_t pidx = 0u; pidx < orig_nparams; ++pidx) {
        PirValueId iv = fn->blocks.data[h].params.data[pidx];
        PirType iv_ty = fn->values.data[iv].type;
        uint32_t iv_bits = licm_scalar_int_bits(iv_ty);
        if (iv_bits == 0u || iv_bits != (uint32_t)target->ptr_bytes * 8u) continue;

        PirInstId latch_term_id = fn->blocks.data[latch_blk].insts.data[fn->blocks.data[latch_blk].insts.len - 1u];
        const PirBranchTarget *latch_bt = &fn->insts.data[latch_term_id].targets[latch_side];
        if (pidx >= latch_bt->arg_count) continue;
        PirOperand iv_back_op = latch_bt->args[pidx];
        if (iv_back_op.kind != PIR_OPER_VAL || iv_back_op.u.val >= fn->values.len) continue;

        PirValueId iv_next_val = iv_back_op.u.val;
        PirBlockId iv_next_blk = fn->values.data[iv_next_val].def_block;
        if (iv_next_blk >= lp->num_blocks || !lp->in_loop[iv_next_blk]) continue;
        PirInstId iv_next_id = fn->values.data[iv_next_val].def_inst;
        if (iv_next_id == PIR_INVALID_ID || iv_next_id >= fn->insts.len) continue;
        const PirInst *iv_next_ins = &fn->insts.data[iv_next_id];
        if (iv_next_ins->op != PIR_OP_ADD || iv_next_ins->operand_count != 2u) continue;
        if (!pir_type_eq(iv_next_ins->ty, iv_ty) || licm_has_trap_flag(iv_next_ins->flags)) continue;

        uint64_t step_const = 0u;
        bool step_ok = false;
        if (iv_next_ins->operands[0].kind == PIR_OPER_VAL &&
            iv_next_ins->operands[0].u.val == iv &&
            pir_op_const_int(fn, iv_next_ins->operands[1], &step_const)) {
            step_ok = true;
        } else if (iv_next_ins->operands[1].kind == PIR_OPER_VAL &&
                   iv_next_ins->operands[1].u.val == iv &&
                   pir_op_const_int(fn, iv_next_ins->operands[0], &step_const)) {
            step_ok = true;
        }
        uint64_t iv_mask = licm_mask_bits(iv_bits);
        step_const &= iv_mask;
        if (!step_ok || step_const < 1u || step_const > 16u) continue;

        /* Collect Rule 4a and Rule 4b pointer candidates driven by iv. */
        PIR_VEC(IvPtrCand)  cands  = {0};
        PIR_VEC(IvPtrGroup) groups = {0};
        uint32_t n_4a_groups = 0u;
        uint32_t n_4b_groups = 0u;

        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
                PirInstId pa_iid = blk->insts.data[j];
                const PirInst *pa = &fn->insts.data[pa_iid];
                if (pa->op != PIR_OP_PTR_ADD || pa->operand_count != 2u) continue;
                if (pa->results[0] == PIR_INVALID_ID || pa->results[1] != PIR_INVALID_ID) continue;
                if (!pir_type_eq(pa->ty, iv_ty)) continue;
                if (pa->operands[0].kind != PIR_OPER_VAL ||
                    !op_is_invariant(fn, lp, pa->operands[0]) ||
                    pir_op_is_tls_sym(mod, &pa->operands[0])) {
                    continue;
                }
                if (pa->operands[1].kind != PIR_OPER_VAL || pa->operands[1].u.val >= fn->values.len) {
                    continue;
                }

                IvPtrCand cand;
                memset(&cand, 0, sizeof(cand));
                cand.pa_iid   = pa_iid;
                cand.pa_blk   = b;
                cand.inv_base = pa->operands[0];
                cand.ptr_ty   = fn->values.data[pa->results[0]].type;
                cand.src_line = pa->src_line;
                cand.loc_idx  = pa->loc_idx;

                bool matched = false;
                PirValueId off_v = pa->operands[1].u.val;

                /* Rule 4a: mul(iv, inv_stride) [+ inv_off] [<< k] */
                PirInstId def_id = fn->values.data[off_v].def_inst;
                if (def_id != PIR_INVALID_ID && def_id < fn->insts.len) {
                    const PirInst *def = &fn->insts.data[def_id];
                    if (pir_type_eq(def->ty, iv_ty) && !licm_has_trap_flag(def->flags)) {
                        /* Unwrap optional outer shl(..., k) with 1 <= k <= 3. */
                        const PirInst *core = def;
                        uint32_t sh_k = 0u;
                        bool sh_ok = true;
                        if (def->op == PIR_OP_SHL && def->operand_count == 2u) {
                            uint64_t sh = 0u;
                            if (def->operands[0].kind == PIR_OPER_VAL &&
                                def->operands[0].u.val < fn->values.len &&
                                pir_op_const_int(fn, def->operands[1], &sh) &&
                                sh >= 1u && sh <= 3u) {
                                PirInstId cid = fn->values.data[def->operands[0].u.val].def_inst;
                                if (cid != PIR_INVALID_ID && cid < fn->insts.len) {
                                    core = &fn->insts.data[cid];
                                    sh_k = (uint32_t)sh;
                                } else {
                                    sh_ok = false;
                                }
                            } else {
                                sh_ok = false;
                            }
                        }

                        if (sh_ok && pir_type_eq(core->ty, iv_ty) && !licm_has_trap_flag(core->flags)) {
                            PirOperand stride_op;
                            if (licm_match_mul_iv(mod, fn, lp, core, iv, iv_ty, &stride_op)) {
                                cand.is_rule_4a  = true;
                                cand.inv_stride  = stride_op;
                                cand.shift_k     = sh_k;
                                cand.has_inv_off = false;
                                matched = true;
                            } else if (core->op == PIR_OP_ADD && core->operand_count == 2u) {
                                for (int side = 0; side < 2 && !matched; ++side) {
                                    PirOperand mop = core->operands[side];
                                    PirOperand iop = core->operands[1 - side];
                                    if (!op_is_invariant(fn, lp, iop) || iop.kind == PIR_OPER_UNDEF ||
                                        pir_op_is_tls_sym(mod, &iop) || !pir_type_eq(iop.type, iv_ty)) {
                                        continue;
                                    }
                                    if (mop.kind != PIR_OPER_VAL || mop.u.val >= fn->values.len) continue;
                                    PirInstId mid = fn->values.data[mop.u.val].def_inst;
                                    if (mid != PIR_INVALID_ID && mid < fn->insts.len &&
                                        licm_match_mul_iv(mod, fn, lp, &fn->insts.data[mid], iv, iv_ty, &stride_op)) {
                                        cand.is_rule_4a  = true;
                                        cand.inv_stride  = stride_op;
                                        cand.inv_off     = iop;
                                        cand.has_inv_off = true;
                                        cand.shift_k     = sh_k;
                                        matched = true;
                                    }
                                }
                            }
                        }
                    }
                }

                /* Rule 4b (Thumb-2 only, simple innermost loop without calls):
                 * ptr_add(inv_base, shl(iv, 1..3)) or ptr_add(inv_base, iv) used by load/store. */
                if (!matched && is_t2 && is_innermost && !has_call &&
                    licm_check_rule_4b_mem_use(fn, lp, latch_blk, pa->results[0])) {
                    if (off_v == iv) {
                        cand.is_rule_4a = false;
                        cand.shift_k    = 0u;
                        matched = true;
                    } else if (def_id != PIR_INVALID_ID && def_id < fn->insts.len) {
                        const PirInst *def = &fn->insts.data[def_id];
                        uint64_t sh = 0u;
                        if (def->op == PIR_OP_SHL && def->operand_count == 2u &&
                            pir_type_eq(def->ty, iv_ty) && !licm_has_trap_flag(def->flags) &&
                            def->operands[0].kind == PIR_OPER_VAL && def->operands[0].u.val == iv &&
                            pir_op_const_int(fn, def->operands[1], &sh) && sh >= 1u && sh <= 3u) {
                            cand.is_rule_4a = false;
                            cand.shift_k    = (uint32_t)sh;
                            matched = true;
                        }
                    }
                }

                if (!matched) continue;

                /* Deduplicate into groups by (base, kind, stride, off, shift_k, ptr_ty). */
                uint32_t gid = PIR_INVALID_ID;
                for (uint32_t gi = 0u; gi < groups.len; ++gi) {
                    const IvPtrGroup *gr = &groups.data[gi];
                    if (gr->is_rule_4a == cand.is_rule_4a &&
                        gr->shift_k == cand.shift_k &&
                        gr->has_inv_off == cand.has_inv_off &&
                        pir_type_eq(gr->ptr_ty, cand.ptr_ty) &&
                        pir_operand_eq_exact(gr->inv_base, cand.inv_base) &&
                        (!gr->is_rule_4a || pir_operand_eq_exact(gr->inv_stride, cand.inv_stride)) &&
                        (!gr->has_inv_off || pir_operand_eq_exact(gr->inv_off, cand.inv_off))) {
                        gid = gi;
                        break;
                    }
                }
                if (gid == PIR_INVALID_ID) {
                    IvPtrGroup gr;
                    memset(&gr, 0, sizeof(gr));
                    gr.inv_base    = cand.inv_base;
                    gr.inv_stride  = cand.inv_stride;
                    gr.inv_off     = cand.inv_off;
                    gr.shift_k     = cand.shift_k;
                    gr.is_rule_4a  = cand.is_rule_4a;
                    gr.has_inv_off = cand.has_inv_off;
                    gr.ptr_ty      = cand.ptr_ty;
                    gr.src_line    = cand.src_line;
                    gr.loc_idx     = cand.loc_idx;
                    gr.enabled     = true;
                    gid = groups.len;
                    PIR_VEC_PUSH(&groups, gr);
                    if (gr.is_rule_4a) n_4a_groups++;
                    else               n_4b_groups++;
                }
                cand.group_id = gid;
                PIR_VEC_PUSH(&cands, cand);
            }
        }

        /* Enforce Rule 4a/4b group caps and loop_rotate 8-param budget. */
        bool allow_4b = (n_4b_groups > 0u && n_4a_groups + n_4b_groups <= 3u);
        uint32_t enabled_4a = 0u;
        uint32_t enabled_total = 0u;
        uint32_t cur_nparams = fn->blocks.data[h].params.len;
        for (uint32_t gi = 0u; gi < groups.len; ++gi) {
            bool keep = false;
            if (groups.data[gi].is_rule_4a) {
                if (enabled_4a < 4u) {
                    keep = true;
                    enabled_4a++;
                }
            } else if (allow_4b) {
                keep = true;
            }
            if (keep && is_top_tested && cur_nparams + enabled_total + 1u > 8u) {
                keep = false;
            }
            groups.data[gi].enabled = keep;
            if (keep) enabled_total++;
        }

        if (enabled_total > 0u) {
            /* Need a dedicated single-successor JMP preheader to emit p_init / p_step. */
            if (out_edges != 1u || out_op != PIR_OP_JMP) {
                uint32_t prev_nblks = fn->blocks.len;
                PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
                PIR_VEC_FREE(&groups);
                PIR_VEC_FREE(&cands);
                if (pre != PIR_INVALID_ID && fn->blocks.len != prev_nblks) {
                    *rebuilt_needed = true;
                    return true;
                }
                return any_changed;
            }

            PirBlockId pre = out_blk;
            PirInstId pre_term_id = fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u];
            PirOperand orig_init_op = fn->insts.data[pre_term_id].targets[0].args[pidx];
            PirOperand resolved_init = licm_resolve_preheader_init(fn, cfg, pre, orig_init_op);
            uint64_t init_const = 0u;
            bool init_is_const = pir_op_const_int(fn, resolved_init, &init_const);
            init_const &= iv_mask;
            bool init_is_zero = (init_is_const && init_const == 0u);

            for (uint32_t gi = 0u; gi < groups.len; ++gi) {
                if (!groups.data[gi].enabled) continue;
                const IvPtrGroup gr = groups.data[gi];

                /* 1. Compute p_init in preheader. */
                PirOperand p_init_op = gr.inv_base;
                if (gr.is_rule_4a) {
                    if (!init_is_zero || gr.has_inv_off) {
                        PirOperand elem_op;
                        if (init_is_zero) {
                            elem_op = gr.inv_off;
                        } else {
                            PirValueId m_v = pir_fn_new_val(mod, fn, "ivm", iv_ty, pre, PIR_INVALID_ID, 0u);
                            PirInst ml = pir_make_inst(PIR_OP_MUL, iv_ty, gr.src_line, gr.loc_idx);
                            ml.operand_count = 2u;
                            ml.operands      = pir_alloc_ops(mod, 2u);
                            ml.operands[0]   = orig_init_op;
                            ml.operands[1]   = gr.inv_stride;
                            ml.results[0]    = m_v;
                            licm_insert_before_term(fn, pre, ml);
                            elem_op = pir_op_val(m_v, iv_ty);
                            if (gr.has_inv_off) {
                                PirValueId a_v = pir_fn_new_val(mod, fn, "iva", iv_ty, pre, PIR_INVALID_ID, 0u);
                                PirInst ad = pir_make_inst(PIR_OP_ADD, iv_ty, gr.src_line, gr.loc_idx);
                                ad.operand_count = 2u;
                                ad.operands      = pir_alloc_ops(mod, 2u);
                                ad.operands[0]   = elem_op;
                                ad.operands[1]   = gr.inv_off;
                                ad.results[0]    = a_v;
                                licm_insert_before_term(fn, pre, ad);
                                elem_op = pir_op_val(a_v, iv_ty);
                            }
                        }
                        PirOperand byte_op = elem_op;
                        if (gr.shift_k > 0u) {
                            PirValueId s_v = pir_fn_new_val(mod, fn, "ivs", iv_ty, pre, PIR_INVALID_ID, 0u);
                            PirInst sh = pir_make_inst(PIR_OP_SHL, iv_ty, gr.src_line, gr.loc_idx);
                            sh.operand_count = 2u;
                            sh.operands      = pir_alloc_ops(mod, 2u);
                            sh.operands[0]   = elem_op;
                            sh.operands[1]   = pir_op_imm_i(gr.shift_k, false, iv_ty);
                            sh.results[0]    = s_v;
                            licm_insert_before_term(fn, pre, sh);
                            byte_op = pir_op_val(s_v, iv_ty);
                        }
                        PirValueId pi_v = pir_fn_new_val(mod, fn, "ivp0", gr.ptr_ty, pre, PIR_INVALID_ID, 0u);
                        PirInst pi = pir_make_inst(PIR_OP_PTR_ADD, iv_ty, gr.src_line, gr.loc_idx);
                        pi.operand_count = 2u;
                        pi.operands      = pir_alloc_ops(mod, 2u);
                        pi.operands[0]   = gr.inv_base;
                        pi.operands[1]   = byte_op;
                        pi.results[0]    = pi_v;
                        licm_insert_before_term(fn, pre, pi);
                        p_init_op = pir_op_val(pi_v, gr.ptr_ty);
                    }
                } else {
                    if (!init_is_zero) {
                        PirOperand byte_op = orig_init_op;
                        if (init_is_const) {
                            uint64_t bo = (init_const << gr.shift_k) & iv_mask;
                            byte_op = pir_op_imm_i(bo, false, iv_ty);
                        } else if (gr.shift_k > 0u) {
                            PirValueId s_v = pir_fn_new_val(mod, fn, "ivs", iv_ty, pre, PIR_INVALID_ID, 0u);
                            PirInst sh = pir_make_inst(PIR_OP_SHL, iv_ty, gr.src_line, gr.loc_idx);
                            sh.operand_count = 2u;
                            sh.operands      = pir_alloc_ops(mod, 2u);
                            sh.operands[0]   = orig_init_op;
                            sh.operands[1]   = pir_op_imm_i(gr.shift_k, false, iv_ty);
                            sh.results[0]    = s_v;
                            licm_insert_before_term(fn, pre, sh);
                            byte_op = pir_op_val(s_v, iv_ty);
                        }
                        PirValueId pi_v = pir_fn_new_val(mod, fn, "ivp0", gr.ptr_ty, pre, PIR_INVALID_ID, 0u);
                        PirInst pi = pir_make_inst(PIR_OP_PTR_ADD, iv_ty, gr.src_line, gr.loc_idx);
                        pi.operand_count = 2u;
                        pi.operands      = pir_alloc_ops(mod, 2u);
                        pi.operands[0]   = gr.inv_base;
                        pi.operands[1]   = byte_op;
                        pi.results[0]    = pi_v;
                        licm_insert_before_term(fn, pre, pi);
                        p_init_op = pir_op_val(pi_v, gr.ptr_ty);
                    }
                }

                /* 2. Compute p_step (constant immediate for 4b, preheader value for 4a). */
                PirOperand p_step_op;
                if (gr.is_rule_4a) {
                    PirOperand cur_s = gr.inv_stride;
                    uint32_t total_sh = gr.shift_k;
                    if (step_const > 1u) {
                        if ((step_const & (step_const - 1u)) == 0u) {
                            uint32_t lg = 0u;
                            while ((step_const >> lg) > 1u) lg++;
                            total_sh += lg;
                        } else {
                            PirValueId sm_v = pir_fn_new_val(mod, fn, "ivsm", iv_ty, pre, PIR_INVALID_ID, 0u);
                            PirInst sm = pir_make_inst(PIR_OP_MUL, iv_ty, gr.src_line, gr.loc_idx);
                            sm.operand_count = 2u;
                            sm.operands      = pir_alloc_ops(mod, 2u);
                            sm.operands[0]   = cur_s;
                            sm.operands[1]   = pir_op_imm_i(step_const, false, iv_ty);
                            sm.results[0]    = sm_v;
                            licm_insert_before_term(fn, pre, sm);
                            cur_s = pir_op_val(sm_v, iv_ty);
                        }
                    }
                    if (total_sh > 0u && total_sh < iv_bits) {
                        PirValueId ss_v = pir_fn_new_val(mod, fn, "ivst", iv_ty, pre, PIR_INVALID_ID, 0u);
                        PirInst ss = pir_make_inst(PIR_OP_SHL, iv_ty, gr.src_line, gr.loc_idx);
                        ss.operand_count = 2u;
                        ss.operands      = pir_alloc_ops(mod, 2u);
                        ss.operands[0]   = cur_s;
                        ss.operands[1]   = pir_op_imm_i(total_sh, false, iv_ty);
                        ss.results[0]    = ss_v;
                        licm_insert_before_term(fn, pre, ss);
                        cur_s = pir_op_val(ss_v, iv_ty);
                    }
                    p_step_op = cur_s;
                } else {
                    uint64_t step_bytes = (step_const << gr.shift_k) & iv_mask;
                    p_step_op = pir_op_imm_i(step_bytes, false, iv_ty);
                }

                /* 3. Add pointer block parameter p to header h. */
                uint32_t new_pidx = fn->blocks.data[h].params.len;
                PirValueId p_val = pir_fn_new_val(mod, fn, "ivp", gr.ptr_ty, h, PIR_INVALID_ID, new_pidx);
                PIR_VEC_PUSH(&fn->blocks.data[h].params, p_val);

                /* 4. Emit p_next = ptr_add(p, p_step) right before latch terminator. */
                PirValueId pn_val = pir_fn_new_val(mod, fn, "ivpn", gr.ptr_ty, latch_blk, PIR_INVALID_ID, 0u);
                PirInst pn = pir_make_inst(PIR_OP_PTR_ADD, iv_ty, gr.src_line, gr.loc_idx);
                pn.operand_count = 2u;
                pn.operands      = pir_alloc_ops(mod, 2u);
                pn.operands[0]   = pir_op_val(p_val, gr.ptr_ty);
                pn.operands[1]   = p_step_op;
                pn.results[0]    = pn_val;
                licm_insert_before_term(fn, latch_blk, pn);

                /* 5. Append matching args to preheader edge and back-edge. */
                PirInstId cur_pre_tid   = fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u];
                PirInstId cur_latch_tid = fn->blocks.data[latch_blk].insts.data[fn->blocks.data[latch_blk].insts.len - 1u];
                licm_append_edge_arg(mod, &fn->insts.data[cur_pre_tid].targets[0], p_init_op);
                licm_append_edge_arg(mod, &fn->insts.data[cur_latch_tid].targets[latch_side],
                                     pir_op_val(pn_val, gr.ptr_ty));

                /* 6. Replace all candidate ptr_adds in this group with p_val and remove them. */
                for (uint32_t ci = 0u; ci < cands.len; ++ci) {
                    if (cands.data[ci].group_id != gi) continue;
                    PirInstId pa_iid = cands.data[ci].pa_iid;
                    PirBlockId pa_blk = cands.data[ci].pa_blk;
                    PirValueId old_v = fn->insts.data[pa_iid].results[0];
                    pir_fn_replace_val_uses(fn, old_v, p_val);
                    const PirInstIdVec *bl = &fn->blocks.data[pa_blk].insts;
                    for (uint32_t k = 0u; k < bl->len; ++k) {
                        if (bl->data[k] == pa_iid) {
                            licm_remove_inst_at(fn, pa_blk, k);
                            break;
                        }
                    }
                }
                any_changed = true;
            }

            /* Remove now-dead pure indexing arithmetic inside lp so Rule 4c sees exact IV uses. */
            licm_cleanup_dead_loop_insts(mod, fn, lp);
        }

        PIR_VEC_FREE(&groups);
        PIR_VEC_FREE(&cands);

        /* Rule 4c (Thumb-2 only): Countdown IV when iv is solely used for rotated latch loop control. */
        if (is_t2 && out_edges == 1u && latch_op == PIR_OP_BR && step_const == 1u) {
            PirInstId out_tid = fn->blocks.data[out_blk].insts.data[fn->blocks.data[out_blk].insts.len - 1u];
            if (pidx >= fn->insts.data[out_tid].targets[out_side].arg_count) continue;
            PirOperand init_op = fn->insts.data[out_tid].targets[out_side].args[pidx];
            PirOperand rinit   = (out_op == PIR_OP_JMP)
                                     ? licm_resolve_preheader_init(fn, cfg, out_blk, init_op)
                                     : init_op;
            uint64_t ic = 0u;
            if (!pir_op_const_int(fn, rinit, &ic) || (ic & iv_mask) != 0u) continue;

            PirInstId lt_id = fn->blocks.data[latch_blk].insts.data[fn->blocks.data[latch_blk].insts.len - 1u];
            const PirInst *lt = &fn->insts.data[lt_id];
            if (lt->operand_count != 1u || lt->operands[0].kind != PIR_OPER_VAL ||
                lt->operands[0].u.val >= fn->values.len) {
                continue;
            }
            PirValueId cond_val = lt->operands[0].u.val;
            PirInstId cmp_id = fn->values.data[cond_val].def_inst;
            if (cmp_id == PIR_INVALID_ID || cmp_id >= fn->insts.len) continue;
            const PirInst *cmp = &fn->insts.data[cmp_id];
            if (cmp->operand_count != 2u || !pir_type_eq(cmp->ty, iv_ty)) continue;

            /* Normalize cmp with latch_side so we know if loop continues while iv_next < / != limit. */
            PirOpcode norm_op = cmp->op;
            if (latch_side == 1u) {
                if (!licm_invert_cmp(norm_op, &norm_op)) continue;
            }
            PirOperand inv_limit;
            bool cmp_ok = false;
            if (cmp->operands[0].kind == PIR_OPER_VAL && cmp->operands[0].u.val == iv_next_val) {
                inv_limit = cmp->operands[1];
                cmp_ok = true;
            } else if (cmp->operands[1].kind == PIR_OPER_VAL && cmp->operands[1].u.val == iv_next_val &&
                       licm_swap_cmp(norm_op, &norm_op)) {
                inv_limit = cmp->operands[0];
                cmp_ok = true;
            }
            if (!cmp_ok) continue;

            bool need_signed_pos = false;
            if (norm_op == PIR_OP_CMP_LT_S) {
                need_signed_pos = true;
            } else if (norm_op == PIR_OP_CMP_LT_U || norm_op == PIR_OP_CMP_NE) {
                need_signed_pos = false;
            } else {
                continue;
            }

            if (!op_is_invariant(fn, lp, inv_limit) || inv_limit.kind == PIR_OPER_UNDEF ||
                pir_op_is_tls_sym(mod, &inv_limit) || !pir_type_eq(inv_limit.type, iv_ty)) {
                continue;
            }

            /* Verify exact use counts across entire function (no other uses inside or outside loop). */
            uint32_t *uses = licm_build_use_counts(fn);
            uint32_t nv = fn->values.len;
            bool exact_uses = (iv < nv && uses[iv] == 1u) &&
                              (iv_next_val < nv && uses[iv_next_val] == 2u) &&
                              (cond_val < nv && uses[cond_val] == 1u);
            free(uses);
            if (!exact_uses) continue;

            /* Verify inv_limit >= 1 is proven on entry to the loop. */
            if (!licm_limit_proven_positive(fn, cfg, out_blk, out_side, (out_op == PIR_OP_BR),
                                            inv_limit, iv_ty, iv_bits, need_signed_pos)) {
                continue;
            }

            /* Transform IV in place to countdown rem = inv_limit -> 0. */
            fn->insts.data[out_tid].targets[out_side].args[pidx] = inv_limit;

            PirInst *mut_step = &fn->insts.data[iv_next_id];
            mut_step->op          = PIR_OP_SUB;
            mut_step->flags       = PIR_FLAG_WRAP;
            mut_step->operands[0] = pir_op_val(iv, iv_ty);
            mut_step->operands[1] = pir_op_imm_i(1u, false, iv_ty);

            PirInst *mut_cmp = &fn->insts.data[cmp_id];
            mut_cmp->op          = (latch_side == 0u) ? PIR_OP_CMP_NE : PIR_OP_CMP_EQ;
            mut_cmp->flags       = PIR_FLAG_NONE;
            mut_cmp->operands[0] = pir_op_val(iv_next_val, iv_ty);
            mut_cmp->operands[1] = pir_op_imm_i(0u, false, iv_ty);

            any_changed = true;
        }
    }

    return any_changed;
}

static void hoist_inst(PirFunction *fn, PirBlockId from_b, uint32_t idx, PirBlockId pre) {
    PirInstIdVec *src = &fn->blocks.data[from_b].insts;
    PirInstId iid = src->data[idx];
    for (uint32_t k = idx; k + 1u < src->len; ++k) {
        src->data[k] = src->data[k + 1u];
    }
    src->len--;

    /* Insert before preheader's terminator. */
    PirInstIdVec *dst = &fn->blocks.data[pre].insts;
    PIR_VEC_PUSH(dst, iid);
    if (dst->len >= 2u) {
        PirInstId term = dst->data[dst->len - 2u];
        dst->data[dst->len - 2u] = iid;
        dst->data[dst->len - 1u] = term;
    }

    PirInst *ins = &fn->insts.data[iid];
    pir_inst_clear_spec_flags(ins);
    uint32_t rc = pir_inst_result_count(ins);
    for (uint32_t r = 0u; r < rc; ++r) {
        PirValueId rv = pir_inst_result(ins, r);
        if (rv != PIR_INVALID_ID) fn->values.data[rv].def_block = pre;
    }
}

void pir_opt_licm(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (fn->blocks.len == 0u) return;

    for (uint32_t round = 0u; round < 64u; ++round) {
        PirCfg cfg;
        PirDom dom;
        PirLoopInfo li;
        pir_cfg_build(&cfg, fn);
        pir_dom_build(&dom, &cfg);
        pir_loops_build(&li, &cfg, &dom);

        bool rebuilt_needed = false;
        bool hoisted_any    = false;

        /* Sort loop indices innermost-first (smallest block count first). */
        uint32_t nl = li.loops.len;
        uint32_t *order = nl ? (uint32_t *)malloc(nl * sizeof(uint32_t)) : NULL;
        if (nl && !order) abort();
        for (uint32_t i = 0u; i < nl; ++i) order[i] = i;
        for (uint32_t i = 0u; i < nl; ++i) {
            for (uint32_t j = i + 1u; j < nl; ++j) {
                if (li.loops.data[order[j]].blocks.len < li.loops.data[order[i]].blocks.len) {
                    uint32_t tmp = order[i];
                    order[i] = order[j];
                    order[j] = tmp;
                }
            }
        }

        for (uint32_t oi = 0u; oi < nl && !rebuilt_needed; ++oi) {
            PirLoop *lp = &li.loops.data[order[oi]];
            uint32_t leff    = loop_scan_effects(mod, fn, lp);
            bool has_barrier = (leff & PIR_EFF_MEM_BARRIER) != 0u;
            bool has_call    = (leff & PIR_EFF_REAL_CALL) != 0u;

            bool loop_changed = true;
            uint32_t split_count = 0u;
            while (loop_changed) {
                loop_changed = false;
                for (uint32_t ri = 0u; ri < cfg.rpo_len; ++ri) {
                    PirBlockId b = cfg.rpo[ri];
                    if (b >= lp->num_blocks || !lp->in_loop[b]) continue;

                    uint32_t j = 0u;
                    while (j + 1u < fn->blocks.data[b].insts.len) {
                        PirInstId iid = fn->blocks.data[b].insts.data[j];
                        const PirInst *ins = &fn->insts.data[iid];
                        bool can_hoist = false;

                        if ((pir_inst_effects(mod, fn, ins) & PIR_EFF_PURE_HOISTABLE) != 0u &&
                            all_ops_invariant(fn, lp, ins)) {
                            /* 128-bit vector regs are caller-saved on AAPCS64 and SysV x64, and
                             * trivial constants / symbol addresses / constant-offset ptr_add are
                             * cheaper to fold or rematerialize than to hold in callee-saved regs
                             * or spill slots across a call. */
                            bool is_const_ptr_add = (ins->op == PIR_OP_PTR_ADD &&
                                                     ins->operand_count == 2u &&
                                                     ins->operands[1].kind == PIR_OPER_IMM_INT);
                            if (!(has_call && (ins->ty.kind == PIR_TYPE_VECTOR ||
                                               ins->op == PIR_OP_CONST ||
                                               ins->op == PIR_OP_ADDR ||
                                               is_const_ptr_add))) {
                                can_hoist = true;
                            }
                        } else if (load_is_safe_to_hoist(mod, fn, target, &dom, lp, b, j, ins, has_barrier)) {
                            can_hoist = true;
                        }

                        if (can_hoist) {
                            uint32_t prev_nblks = fn->blocks.len;
                            PirBlockId pre = pir_loop_ensure_preheader(mod, fn, &cfg, lp);
                            if (pre == PIR_INVALID_ID) {
                                j++;
                                continue;
                            }
                            hoist_inst(fn, b, j, pre);
                            hoisted_any  = true;
                            loop_changed = true;
                            if (fn->blocks.len != prev_nblks) {
                                /* A new preheader block was inserted; rebuild CFG/dom/loops. */
                                rebuilt_needed = true;
                                break;
                            }
                            continue;
                        }

                        if (licm_try_split_inv_base(mod, fn, target, &cfg, lp, b, &j, &split_count, &rebuilt_needed)) {
                            split_count++;
                            hoisted_any  = true;
                            loop_changed = true;
                            if (rebuilt_needed) break;
                            j++;
                            continue;
                        }
                        j++;
                    }
                    if (rebuilt_needed) break;
                }
                if (rebuilt_needed) break;
            }
        }

        /* After hoisting and invariant-base splitting stabilize, run affine IV pointer
         * strength reduction (Rules 4a, 4b) and countdown IV rewrite (Rule 4c). */
        if (!rebuilt_needed && !hoisted_any) {
            for (uint32_t oi = 0u; oi < nl && !rebuilt_needed; ++oi) {
                uint32_t lidx = order[oi];
                uint32_t leff = loop_scan_effects(mod, fn, &li.loops.data[lidx]);
                bool has_call = (leff & PIR_EFF_REAL_CALL) != 0u;
                if (licm_try_iv_sr(mod, fn, target, &cfg, &li, lidx, has_call, &rebuilt_needed)) {
                    hoisted_any = true;
                }
            }
        }

        free(order);
        pir_loops_destroy(&li);
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);

        if (!rebuilt_needed && !hoisted_any) break;
    }
}
