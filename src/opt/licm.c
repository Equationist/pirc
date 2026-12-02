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

static bool *licm_build_nonescaping_allocas(const PirModule *mod, const PirFunction *fn) {
    uint32_t ninsts = fn->insts.len;
    uint32_t nvals  = fn->values.len;
    bool *non_esc = (bool *)calloc(ninsts > 0u ? ninsts : 1u, sizeof(bool));
    if (!non_esc) abort();
    if (ninsts == 0u || nvals == 0u) return non_esc;

    bool has_any = false;
    PirInstId *root_a = (PirInstId *)malloc(nvals * sizeof(PirInstId));
    if (!root_a) abort();
    for (uint32_t v = 0u; v < nvals; ++v) root_a[v] = PIR_INVALID_ID;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] < nvals) {
                root_a[ins->results[0]] = iid;
                non_esc[iid] = true;
                has_any = true;
            }
        }
    }
    if (!has_any) { free(root_a); return non_esc; }

    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if ((ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_BITCAST) &&
                    ins->results[0] < nvals && root_a[ins->results[0]] == PIR_INVALID_ID &&
                    ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals &&
                    root_a[ins->operands[0].u.val] != PIR_INVALID_ID) {
                    root_a[ins->results[0]] = root_a[ins->operands[0].u.val];
                    changed = true;
                }
            }
        }
    }

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_JMP || ins->op == PIR_OP_BR ||
                ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT) {
                uint32_t nt = (ins->op == PIR_OP_JMP) ? 1u : 2u;
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    for (uint32_t ai = 0u; ai < ins->targets[ti].arg_count; ++ai) {
                        PirOperand op = ins->targets[ti].args[ai];
                        if (op.kind == PIR_OPER_VAL && op.u.val < nvals && root_a[op.u.val] != PIR_INVALID_ID) {
                            non_esc[root_a[op.u.val]] = false;
                        }
                    }
                }
            } else if (ins->op == PIR_OP_SWITCH) {
                for (uint32_t ai = 0u; ai < ins->targets[0].arg_count; ++ai) {
                    PirOperand op = ins->targets[0].args[ai];
                    if (op.kind == PIR_OPER_VAL && op.u.val < nvals && root_a[op.u.val] != PIR_INVALID_ID) {
                        non_esc[root_a[op.u.val]] = false;
                    }
                }
                for (uint32_t ci = 0u; ci < ins->switch_case_count; ++ci) {
                    for (uint32_t ai = 0u; ai < ins->switch_cases[ci].target.arg_count; ++ai) {
                        PirOperand op = ins->switch_cases[ci].target.args[ai];
                        if (op.kind == PIR_OPER_VAL && op.u.val < nvals && root_a[op.u.val] != PIR_INVALID_ID) {
                            non_esc[root_a[op.u.val]] = false;
                        }
                    }
                }
            }
            if (ins->op == PIR_OP_LOAD) continue;
            if (ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_BITCAST) {
                if (ins->operand_count >= 2u && ins->operands[1].kind == PIR_OPER_VAL &&
                    ins->operands[1].u.val < nvals && root_a[ins->operands[1].u.val] != PIR_INVALID_ID) {
                    non_esc[root_a[ins->operands[1].u.val]] = false;
                }
                continue;
            }
            if (ins->op == PIR_OP_STORE) {
                /* Storing the address itself escapes the alloca; storing TO it does not. */
                if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals && root_a[ins->operands[0].u.val] != PIR_INVALID_ID) {
                    non_esc[root_a[ins->operands[0].u.val]] = false;
                }
                continue;
            }
            if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
                ins->operands[0].kind == PIR_OPER_SYM && ins->operands[0].u.sym.is_func &&
                ins->operands[0].u.sym.id < mod->funcs.len) {
                const char *cn = mod->funcs.data[ins->operands[0].u.sym.id].name;
                if (cn && (strcmp(cn, "memset") == 0 || strcmp(cn, "memcpy") == 0 ||
                           strcmp(cn, "memmove") == 0 || strcmp(cn, "memcmp") == 0)) {
                    /* Standard non-capturing memory intrinsics. */
                    continue;
                }
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                PirOperand op = ins->operands[k];
                if (op.kind == PIR_OPER_VAL && op.u.val < nvals && root_a[op.u.val] != PIR_INVALID_ID) {
                    non_esc[root_a[op.u.val]] = false;
                }
            }
        }
    }
    free(root_a);
    return non_esc;
}

static PirAliasResult licm_alias_query(const PirFunction *fn, const bool *non_esc_allocas,
                                       PirOperand p1, uint32_t sz1,
                                       PirOperand p2, uint32_t sz2, uint8_t ptr_bytes) {
    PirAliasResult ar = pir_alias_query(fn, p1, sz1, p2, sz2, ptr_bytes);
    if (ar != PIR_ALIAS_MAY || !non_esc_allocas) return ar;
    PirPtrInfo a = pir_alias_decompose(fn, p1, ptr_bytes);
    PirPtrInfo b = pir_alias_decompose(fn, p2, ptr_bytes);
    if (a.kind == PIR_PTR_ALLOCA && a.obj_id < fn->insts.len && non_esc_allocas[a.obj_id] &&
        !(b.kind == PIR_PTR_ALLOCA && b.obj_id == a.obj_id)) {
        return PIR_ALIAS_NO;
    }
    if (b.kind == PIR_PTR_ALLOCA && b.obj_id < fn->insts.len && non_esc_allocas[b.obj_id] &&
        !(a.kind == PIR_PTR_ALLOCA && a.obj_id == b.obj_id)) {
        return PIR_ALIAS_NO;
    }
    return ar;
}

static bool load_is_safe_to_hoist(const PirModule *mod, const PirFunction *fn,
                                  const PirTargetSpec *target, const PirDom *dom,
                                  const PirLoop *lp, PirBlockId b, uint32_t inst_idx,
                                  const PirInst *ins, bool has_barrier,
                                  const bool *non_esc_allocas) {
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
                if (licm_alias_query(fn, non_esc_allocas, ins->operands[0], lsz,
                                     st->operands[1], ssz, target->ptr_bytes) != PIR_ALIAS_NO) {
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

static bool licm_find_single_latch(const PirCfg *cfg, const PirLoop *lp, PirBlockId *latch_out) {
    PirBlockId found = PIR_INVALID_ID;
    for (uint32_t pi = 0u; pi < cfg->preds[lp->header].len; ++pi) {
        PirBlockId p = cfg->preds[lp->header].data[pi];
        if (p < lp->num_blocks && lp->in_loop[p]) {
            if (found != PIR_INVALID_ID) return false;
            found = p;
        }
    }
    if (found == PIR_INVALID_ID) return false;
    *latch_out = found;
    return true;
}

static bool licm_get_header_edge_arg(const PirFunction *fn, PirBlockId pred, PirBlockId hdr,
                                     uint32_t pidx, PirOperand *out) {
    const PirBlock *pblk = &fn->blocks.data[pred];
    if (pblk->insts.len == 0u) return false;
    const PirInst *term = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
    uint32_t nt = (term->op == PIR_OP_JMP) ? 1u : (term->op == PIR_OP_BR ? 2u : 0u);
    for (uint32_t ti = 0u; ti < nt; ++ti) {
        if (term->targets[ti].target == hdr && pidx < term->targets[ti].arg_count) {
            *out = term->targets[ti].args[pidx];
            return true;
        }
    }
    return false;
}

/* Check if a loop header guarantees at least one trip (e.g. for (i=0; i<40; i++))
 * by checking whether preheader init satisfies the header entry branch statically. */
static bool licm_loop_proven_at_least_one_trip(const PirFunction *fn,
                                               const PirLoop *lp, PirBlockId pre) {
    const PirBlock *hblk = &fn->blocks.data[lp->header];
    if (hblk->insts.len == 0u) return false;
    const PirInst *term = &fn->insts.data[hblk->insts.data[hblk->insts.len - 1u]];
    if (term->op == PIR_OP_JMP) return true;
    if (term->op != PIR_OP_BR || term->operand_count < 1u) return false;
    bool t_in = term->targets[0].target < lp->num_blocks && lp->in_loop[term->targets[0].target];
    bool f_in = term->targets[1].target < lp->num_blocks && lp->in_loop[term->targets[1].target];
    if (t_in && f_in) return true;
    if (!t_in && !f_in) return false;
    if (term->operands[0].kind != PIR_OPER_VAL || term->operands[0].u.val >= fn->values.len) return false;
    PirInstId cid = fn->values.data[term->operands[0].u.val].def_inst;
    if (cid == PIR_INVALID_ID || fn->values.data[term->operands[0].u.val].def_block != lp->header) return false;
    const PirInst *cmp = &fn->insts.data[cid];
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U || cmp->operand_count != 2u) return false;
    uint32_t bits = licm_scalar_int_bits(cmp->ty);
    if (bits == 0u) return false;

    /* Resolve both operands at preheader entry (header params -> preheader edge arg). */
    uint64_t vals[2] = {0u, 0u};
    for (int side = 0; side < 2; ++side) {
        PirOperand op = cmp->operands[side];
        if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len &&
            fn->values.data[op.u.val].def_inst == PIR_INVALID_ID &&
            fn->values.data[op.u.val].def_block == lp->header) {
            if (!licm_get_header_edge_arg(fn, pre, lp->header, fn->values.data[op.u.val].param_index, &op)) {
                return false;
            }
        }
        uint64_t cv = 0u;
        if (op.kind == PIR_OPER_IMM_INT) {
            cv = op.u.imm_int.is_negative ? (0u - op.u.imm_int.lo) : op.u.imm_int.lo;
        } else if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
            PirInstId did = fn->values.data[op.u.val].def_inst;
            if (did != PIR_INVALID_ID && fn->insts.data[did].op == PIR_OP_CONST &&
                fn->insts.data[did].operand_count == 1u &&
                fn->insts.data[did].operands[0].kind == PIR_OPER_IMM_INT) {
                const PirOperand *im = &fn->insts.data[did].operands[0];
                cv = im->u.imm_int.is_negative ? (0u - im->u.imm_int.lo) : im->u.imm_int.lo;
            } else {
                return false;
            }
        } else {
            return false;
        }
        vals[side] = cv & licm_mask_bits(bits);
    }
    int64_t sa = licm_sext_bits(vals[0], bits), sb = licm_sext_bits(vals[1], bits);
    bool cond_true = false;
    if (cmp->op == PIR_OP_CMP_EQ)        cond_true = (vals[0] == vals[1]);
    else if (cmp->op == PIR_OP_CMP_NE)   cond_true = (vals[0] != vals[1]);
    else if (cmp->op == PIR_OP_CMP_LT_S) cond_true = (sa < sb);
    else if (cmp->op == PIR_OP_CMP_LE_S) cond_true = (sa <= sb);
    else if (cmp->op == PIR_OP_CMP_GT_S) cond_true = (sa > sb);
    else if (cmp->op == PIR_OP_CMP_GE_S) cond_true = (sa >= sb);
    else if (cmp->op == PIR_OP_CMP_LT_U) cond_true = (vals[0] < vals[1]);
    else if (cmp->op == PIR_OP_CMP_LE_U) cond_true = (vals[0] <= vals[1]);
    else if (cmp->op == PIR_OP_CMP_GT_U) cond_true = (vals[0] > vals[1]);
    else if (cmp->op == PIR_OP_CMP_GE_U) cond_true = (vals[0] >= vals[1]);
    else return false;
    return cond_true ? t_in : f_in;
}

/* Loop-carried store-to-load forwarding (Case A: alias-free, keeps store in loop, e.g. matmult-int)
 * and full invariant memory scalar promotion (Case B: sinks store to unique exit, e.g. xgboost). */
static bool licm_try_promote_inv_mem(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                                     const PirCfg *cfg, const PirDom *dom, PirLoopInfo *li,
                                     uint32_t lidx, bool has_barrier, bool has_call,
                                     const bool *non_esc_allocas, bool *rebuilt_needed) {
    PirLoop *lp = &li->loops.data[lidx];
    if (has_barrier || has_call) return false;
    PirBlockId latch = PIR_INVALID_ID;
    if (!licm_find_single_latch(cfg, lp, &latch)) return false;

    /* Check if header has a unique exit block (for Case B store sinking). */
    PirBlockId unique_exit = PIR_INVALID_ID;
    bool can_sink_exit = true;
    for (uint32_t bi = 0u; bi < lp->blocks.len && can_sink_exit; ++bi) {
        PirBlockId b = lp->blocks.data[bi];
        for (uint32_t si = 0u; si < cfg->succs[b].len; ++si) {
            PirBlockId dst = cfg->succs[b].data[si];
            if (dst < lp->num_blocks && lp->in_loop[dst]) continue;
            if (unique_exit == PIR_INVALID_ID) {
                unique_exit = dst;
            } else if (unique_exit != dst) {
                can_sink_exit = false;
                break;
            }
        }
    }
    if (unique_exit == PIR_INVALID_ID) can_sink_exit = false;
    if (can_sink_exit) {
        /* Every predecessor of unique_exit must be inside lp, and exit must have no params
         * (or we insert before any use, at start of unique_exit). */
        for (uint32_t pi = 0u; pi < cfg->preds[unique_exit].len; ++pi) {
            PirBlockId p = cfg->preds[unique_exit].data[pi];
            if (p >= lp->num_blocks || !lp->in_loop[p]) {
                can_sink_exit = false;
                break;
            }
        }
    }

    /* Mark blocks inside strictly nested child loops (cannot promote stores inside inner loops here). */
    bool *in_child = (bool *)calloc(fn->blocks.len, sizeof(bool));
    if (!in_child) abort();
    for (uint32_t ci = 0u; ci < li->loops.len; ++ci) {
        if (ci == lidx) continue;
        const PirLoop *cl = &li->loops.data[ci];
        if (cl->header < lp->num_blocks && lp->in_loop[cl->header] && cl->blocks.len < lp->blocks.len) {
            for (uint32_t bi = 0u; bi < cl->blocks.len; ++bi) {
                in_child[cl->blocks.data[bi]] = true;
            }
        }
    }

    bool promoted = false;
    for (uint32_t bi = 0u; bi < lp->blocks.len && !promoted; ++bi) {
        PirBlockId sb = lp->blocks.data[bi];
        if (in_child[sb]) continue;
        /* Store must execute unconditionally on every backedge iteration. */
        if (!pir_dom_dominates(dom, sb, latch)) continue;
        const PirBlock *sblk = &fn->blocks.data[sb];

        for (uint32_t sj = 0u; sj < sblk->insts.len && !promoted; ++sj) {
            PirInstId st_id = sblk->insts.data[sj];
            const PirInst *st = &fn->insts.data[st_id];
            if (st->op != PIR_OP_STORE || (st->flags & PIR_FLAG_VOLATILE) != 0u) continue;
            if (st->ty.kind != PIR_TYPE_SCALAR || st->operand_count < 2u) continue;
            PirOperand ptr = st->operands[1];
            if (!op_is_invariant(fn, lp, ptr)) continue;
            uint32_t ssz = pir_type_bits(st->ty, target->ptr_bytes) / 8u;
            if (ssz == 0u) continue;

            /* Verify NO other store in lp may alias ptr. */
            bool other_store_aliases = false;
            for (uint32_t bi2 = 0u; bi2 < lp->blocks.len && !other_store_aliases; ++bi2) {
                const PirBlock *b2 = &fn->blocks.data[lp->blocks.data[bi2]];
                for (uint32_t j2 = 0u; j2 < b2->insts.len; ++j2) {
                    PirInstId iid2 = b2->insts.data[j2];
                    if (iid2 == st_id) continue;
                    const PirInst *i2 = &fn->insts.data[iid2];
                    if (i2->op == PIR_OP_STORE) {
                        uint32_t s2 = pir_type_bits(i2->ty, target->ptr_bytes) / 8u;
                        if (licm_alias_query(fn, non_esc_allocas, ptr, ssz, i2->operands[1], s2,
                                             target->ptr_bytes) != PIR_ALIAS_NO) {
                            other_store_aliases = true;
                            break;
                        }
                    }
                }
            }
            if (other_store_aliases) continue;

            /* Collect all MUST-alias loads of same type occurring before st on every path,
             * and check whether any other load may alias ptr (blocks Case B store sinking). */
            bool can_sink_this = can_sink_exit;
            uint32_t must_load_count = 0u;
            bool bad_load = false;
            for (uint32_t bi2 = 0u; bi2 < lp->blocks.len && !bad_load; ++bi2) {
                PirBlockId b2id = lp->blocks.data[bi2];
                const PirBlock *b2 = &fn->blocks.data[b2id];
                for (uint32_t j2 = 0u; j2 < b2->insts.len; ++j2) {
                    const PirInst *i2 = &fn->insts.data[b2->insts.data[j2]];
                    if (i2->op != PIR_OP_LOAD) continue;
                    uint32_t lsz = pir_type_bits(i2->ty, target->ptr_bytes) / 8u;
                    PirAliasResult ar = licm_alias_query(fn, non_esc_allocas, ptr, ssz,
                                                         i2->operands[0], lsz, target->ptr_bytes);
                    if (ar == PIR_ALIAS_NO) continue;
                    if (ar == PIR_ALIAS_MUST && pir_type_eq(i2->ty, st->ty) &&
                        (i2->flags & PIR_FLAG_VOLATILE) == 0u && !in_child[b2id]) {
                        /* Load must happen strictly before st in the same iteration. */
                        bool before_st = (b2id == sb) ? (j2 < sj)
                                                      : (pir_dom_dominates(dom, b2id, sb) && !pir_dom_dominates(dom, sb, b2id));
                        if (before_st) {
                            must_load_count++;
                            continue;
                        }
                    }
                    if (ar == PIR_ALIAS_MAY || ar == PIR_ALIAS_MUST) {
                        can_sink_this = false;
                        if (ar == PIR_ALIAS_MUST && b2id == sb && j2 > sj) {
                            /* Load after store in same iteration: skip for simplicity. */
                            bad_load = true;
                            break;
                        }
                    }
                }
            }
            if (bad_load || must_load_count == 0u) continue;

            /* Ensure preheader exists. */
            uint32_t prev_nblks = fn->blocks.len;
            PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
            if (pre == PIR_INVALID_ID) continue;
            if (fn->blocks.len != prev_nblks) {
                *rebuilt_needed = true;
                free(in_child);
                return true;
            }

            /* Try to forward an existing store in preheader to ptr (zero speculation & saves a load!). */
            PirOperand init_op;
            memset(&init_op, 0, sizeof(init_op));
            bool has_init = false;
            {
                const PirBlock *pblk = &fn->blocks.data[pre];
                for (uint32_t pj = pblk->insts.len; pj > 0u; --pj) {
                    const PirInst *pi = &fn->insts.data[pblk->insts.data[pj - 1u]];
                    if (pi->op == PIR_OP_STORE && (pi->flags & PIR_FLAG_VOLATILE) == 0u &&
                        pir_type_eq(pi->ty, st->ty)) {
                        uint32_t psz = pir_type_bits(pi->ty, target->ptr_bytes) / 8u;
                        PirAliasResult ar = licm_alias_query(fn, non_esc_allocas, ptr, ssz,
                                                             pi->operands[1], psz, target->ptr_bytes);
                        if (ar == PIR_ALIAS_MUST) {
                            init_op = pi->operands[0];
                            has_init = true;
                            break;
                        }
                        if (ar != PIR_ALIAS_NO) break;
                    } else if ((pir_inst_effects(mod, fn, pi) & PIR_EFF_MEM_BARRIER) != 0u) {
                        break;
                    }
                }
            }

            /* Otherwise emit a preheader load if proven safe to dereference. */
            if (!has_init) {
                bool deref_safe = licm_loop_proven_at_least_one_trip(fn, lp, pre);
                if (!deref_safe && sb == lp->header) deref_safe = true;
                if (!deref_safe) continue;

                PirValueId lv = pir_fn_new_val(mod, fn, "lprom_init", st->ty, pre, PIR_INVALID_ID, 0u);
                PirInst lins = pir_make_inst(PIR_OP_LOAD, st->ty, st->src_line, st->loc_idx);
                lins.align         = st->align;
                lins.operand_count = 1u;
                lins.operands      = pir_alloc_ops(mod, 1u);
                lins.operands[0]   = ptr;
                lins.results[0]    = lv;
                licm_insert_before_term(fn, pre, lins);
                init_op = pir_op_val(lv, st->ty);
                has_init = true;
            }
            if (!has_init) continue;

            /* Re-fetch st after potential vector realloc. */
            st = &fn->insts.data[st_id];
            PirType sty     = st->ty;
            uint32_t salign = st->align;
            uint32_t sline  = st->src_line;
            uint32_t sloc   = st->loc_idx;
            PirOperand stored_val = st->operands[0];

            /* Add loop-carried block parameter on lp->header. */
            PirBlock *hblk = &fn->blocks.data[lp->header];
            uint32_t pidx = hblk->params.len;
            PirValueId acc_v = pir_fn_new_val(mod, fn, "lprom", sty, lp->header, PIR_INVALID_ID, pidx);
            PIR_VEC_PUSH(&hblk->params, acc_v);

            /* Wire preheader -> header edge with init_op, latch -> header edge with stored_val. */
            PirBlock *pblk = &fn->blocks.data[pre];
            PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
            uint32_t pnt = (pterm->op == PIR_OP_JMP) ? 1u : 2u;
            for (uint32_t ti = 0u; ti < pnt; ++ti) {
                if (pterm->targets[ti].target == lp->header) {
                    licm_append_edge_arg(mod, &pterm->targets[ti], init_op);
                }
            }
            PirBlock *lblk = &fn->blocks.data[latch];
            PirInst *lterm = &fn->insts.data[lblk->insts.data[lblk->insts.len - 1u]];
            uint32_t lnt = (lterm->op == PIR_OP_JMP) ? 1u : 2u;
            for (uint32_t ti = 0u; ti < lnt; ++ti) {
                if (lterm->targets[ti].target == lp->header) {
                    licm_append_edge_arg(mod, &lterm->targets[ti], stored_val);
                }
            }

            /* Replace all qualifying MUST-alias loads with acc_v. */
            uint32_t nvals_now = fn->values.len;
            PirValueId *alias = (PirValueId *)malloc(nvals_now * sizeof(PirValueId));
            if (!alias) abort();
            for (uint32_t v = 0u; v < nvals_now; ++v) alias[v] = PIR_INVALID_ID;

            for (uint32_t bi2 = 0u; bi2 < lp->blocks.len; ++bi2) {
                PirBlockId b2id = lp->blocks.data[bi2];
                PirBlock *b2 = &fn->blocks.data[b2id];
                uint32_t out = 0u;
                for (uint32_t j2 = 0u; j2 < b2->insts.len; ++j2) {
                    PirInstId iid2 = b2->insts.data[j2];
                    const PirInst *i2 = &fn->insts.data[iid2];
                    if (i2->op == PIR_OP_LOAD && (i2->flags & PIR_FLAG_VOLATILE) == 0u &&
                        pir_type_eq(i2->ty, sty) && !in_child[b2id]) {
                        uint32_t lsz = pir_type_bits(i2->ty, target->ptr_bytes) / 8u;
                        bool before_st = (b2id == sb) ? (j2 < sj)
                                                      : (pir_dom_dominates(dom, b2id, sb) && !pir_dom_dominates(dom, sb, b2id));
                        if (before_st &&
                            licm_alias_query(fn, non_esc_allocas, ptr, ssz, i2->operands[0], lsz,
                                             target->ptr_bytes) == PIR_ALIAS_MUST) {
                            alias[i2->results[0]] = acc_v;
                            continue;
                        }
                    }
                    b2->insts.data[out++] = iid2;
                }
                b2->insts.len = out;
            }
            pir_fn_apply_val_alias(fn, alias, nvals_now);
            free(alias);

            /* Case B: if no other load in lp may alias ptr AND exit is unique and all exits
             * happen from header (where acc_v holds the latest value) or after st, sink store! */
            if (can_sink_this) {
                bool exit_val_is_acc = true;
                for (uint32_t pi = 0u; pi < cfg->preds[unique_exit].len; ++pi) {
                    PirBlockId ep = cfg->preds[unique_exit].data[pi];
                    if (ep != lp->header) { exit_val_is_acc = false; break; }
                }
                if (exit_val_is_acc) {
                    /* Remove st_id from sb and insert store(acc_v, ptr) at start of unique_exit. */
                    PirBlock *sblk_mut = &fn->blocks.data[sb];
                    for (uint32_t k = 0u; k < sblk_mut->insts.len; ++k) {
                        if (sblk_mut->insts.data[k] == st_id) {
                            licm_remove_inst_at(fn, sb, k);
                            break;
                        }
                    }
                    PirInst exit_st = pir_make_inst(PIR_OP_STORE, sty, sline, sloc);
                    exit_st.align         = salign;
                    exit_st.operand_count = 2u;
                    exit_st.operands      = pir_alloc_ops(mod, 2u);
                    exit_st.operands[0]   = pir_op_val(acc_v, sty);
                    exit_st.operands[1]   = ptr;
                    licm_insert_at(fn, unique_exit, 0u, exit_st);
                }
            }

            promoted = true;
        }
    }

    free(in_child);
    return promoted;
}

/* Fold a loop-invariant offset into a pointer IV's initial value:
 * if pointer IV %p (init=%base, step=ptr_add(%p, C)) is ONLY used in the loop by its step
 * and by ptr_add(%p, %inv) with the exact same loop-invariant offset %inv, shift %p's init
 * to ptr_add(%base, %inv) and replace ptr_add(%p, %inv) with %p. */
static bool licm_try_shift_ptr_iv_inv_off(PirModule *mod, PirFunction *fn,
                                          const PirCfg *cfg, PirLoop *lp,
                                          bool *rebuilt_needed) {
    PirBlockId latch = PIR_INVALID_ID;
    if (!licm_find_single_latch(cfg, lp, &latch)) return false;
    const PirBlock *hblk = &fn->blocks.data[lp->header];
    if (hblk->params.len == 0u) return false;

    const PirBlock *lblk = &fn->blocks.data[latch];
    if (lblk->insts.len == 0u) return false;
    const PirInst *lterm = &fn->insts.data[lblk->insts.data[lblk->insts.len - 1u]];
    uint32_t lnt = (lterm->op == PIR_OP_JMP) ? 1u : (lterm->op == PIR_OP_BR ? 2u : 0u);
    int latch_ti = -1;
    for (uint32_t ti = 0u; ti < lnt; ++ti) {
        if (lterm->targets[ti].target == lp->header) { latch_ti = (int)ti; break; }
    }
    if (latch_ti < 0) return false;

    bool changed = false;
    for (uint32_t pidx = 0u; pidx < hblk->params.len; ++pidx) {
        PirValueId pv = hblk->params.data[pidx];
        PirType pty = fn->values.data[pv].type;
        if (!(pty.kind == PIR_TYPE_SCALAR && pty.u.scalar == PIR_SCALAR_PTR)) continue;
        if (pidx >= lterm->targets[latch_ti].arg_count) continue;
        PirOperand step_op = lterm->targets[latch_ti].args[pidx];
        if (step_op.kind != PIR_OPER_VAL || step_op.u.val >= fn->values.len) continue;
        PirInstId step_id = fn->values.data[step_op.u.val].def_inst;
        if (step_id == PIR_INVALID_ID) continue;
        const PirInst *step_ins = &fn->insts.data[step_id];
        if (step_ins->op != PIR_OP_PTR_ADD || step_ins->operand_count != 2u) continue;
        if (!(step_ins->operands[0].kind == PIR_OPER_VAL && step_ins->operands[0].u.val == pv)) continue;
        if (!op_is_invariant(fn, lp, step_ins->operands[1])) continue;

        /* Verify pv is not used outside lp and every use inside lp (other than step_id) is
         * ptr_add(pv, inv) with the exact same invariant offset inv and same ptr_add type. */
        bool ok = true;
        bool has_inv = false;
        PirOperand inv_off;
        PirType inv_ty;
        memset(&inv_off, 0, sizeof(inv_off));
        memset(&inv_ty, 0, sizeof(inv_ty));

        for (uint32_t b = 0u; b < fn->blocks.len && ok; ++b) {
            bool in_l = (b < lp->num_blocks && lp->in_loop[b]);
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                /* Check branch args */
                if (ins->op == PIR_OP_JMP || ins->op == PIR_OP_BR ||
                    ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT) {
                    uint32_t nt = (ins->op == PIR_OP_JMP) ? 1u : 2u;
                    for (uint32_t ti = 0u; ti < nt; ++ti) {
                        for (uint32_t ai = 0u; ai < ins->targets[ti].arg_count; ++ai) {
                            PirOperand ao = ins->targets[ti].args[ai];
                            if (ao.kind == PIR_OPER_VAL && ao.u.val == pv) { ok = false; break; }
                        }
                    }
                } else if (ins->op == PIR_OP_SWITCH) {
                    ok = false; break;
                }
                if (!ok) break;
                bool uses_pv = false;
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val == pv) {
                        uses_pv = true;
                        break;
                    }
                }
                if (!uses_pv) continue;
                if (!in_l) { ok = false; break; }
                if (iid == step_id) continue;
                if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
                    ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val == pv &&
                    !(ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val == pv) &&
                    op_is_invariant(fn, lp, ins->operands[1]) &&
                    ins->operands[1].kind == PIR_OPER_VAL) {
                    if (!has_inv) {
                        inv_off = ins->operands[1];
                        inv_ty  = ins->ty;
                        has_inv = true;
                    } else if (!pir_operand_eq_exact(inv_off, ins->operands[1]) || !pir_type_eq(inv_ty, ins->ty)) {
                        ok = false;
                    }
                } else {
                    ok = false;
                }
            }
        }
        if (!ok || !has_inv) continue;

        uint32_t prev_nblks = fn->blocks.len;
        PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
        if (pre == PIR_INVALID_ID) continue;
        if (fn->blocks.len != prev_nblks) {
            *rebuilt_needed = true;
            return true;
        }

        /* Emit shifted init = ptr_add(old_init, inv_off) in preheader. */
        PirBlock *pblk = &fn->blocks.data[pre];
        PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
        uint32_t pnt = (pterm->op == PIR_OP_JMP) ? 1u : 2u;
        int pre_ti = -1;
        for (uint32_t ti = 0u; ti < pnt; ++ti) {
            if (pterm->targets[ti].target == lp->header) { pre_ti = (int)ti; break; }
        }
        if (pre_ti < 0 || pidx >= pterm->targets[pre_ti].arg_count) continue;
        PirOperand old_init = pterm->targets[pre_ti].args[pidx];
        PirValueId new_init_v = pir_fn_new_val(mod, fn, "ivs_base", pty, pre, PIR_INVALID_ID, 0u);
        PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, inv_ty, step_ins->src_line, step_ins->loc_idx);
        pa.flags         = PIR_FLAG_NONE;
        pa.operand_count = 2u;
        pa.operands      = pir_alloc_ops(mod, 2u);
        pa.operands[0]   = old_init;
        pa.operands[1]   = inv_off;
        pa.results[0]    = new_init_v;
        licm_insert_before_term(fn, pre, pa);
        /* Re-fetch pterm after vector push. */
        pterm = &fn->insts.data[fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u]];
        pterm->targets[pre_ti].args[pidx] = pir_op_val(new_init_v, pty);

        /* Clear inbounds on step_id since pointer is now shifted. */
        fn->insts.data[step_id].flags &= ~(uint32_t)PIR_FLAG_INBOUNDS;

        /* Alias every ptr_add(pv, inv_off) in lp to pv and delete it. */
        uint32_t nvals_now = fn->values.len;
        PirValueId *alias = (PirValueId *)malloc(nvals_now * sizeof(PirValueId));
        if (!alias) abort();
        for (uint32_t v = 0u; v < nvals_now; ++v) alias[v] = PIR_INVALID_ID;
        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
            uint32_t out = 0u;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if (iid != step_id && ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
                    ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val == pv &&
                    pir_operand_eq_exact(ins->operands[1], inv_off)) {
                    alias[ins->results[0]] = pv;
                    continue;
                }
                blk->insts.data[out++] = iid;
            }
            blk->insts.len = out;
        }
        pir_fn_apply_val_alias(fn, alias, nvals_now);
        free(alias);
        changed = true;
        break;
    }
    return changed;
}

/* Sink instructions defined in an inner loop's preheader past the inner loop into its
 * unique exit block when they are unused inside the inner loop (reduces register pressure
 * and eliminates spills across hot inner loops, e.g. xgboost leaf_ptr / tree_sizes[idx]). */
static bool licm_try_sink_past_inner_loop(const PirModule *mod, PirFunction *fn,
                                          const PirCfg *cfg, const PirDom *dom,
                                          const PirLoop *lp) {
    /* Find single preheader block jumping directly into lp->header. */
    PirBlockId pre = PIR_INVALID_ID;
    for (uint32_t pi = 0u; pi < cfg->preds[lp->header].len; ++pi) {
        PirBlockId p = cfg->preds[lp->header].data[pi];
        if (p < lp->num_blocks && lp->in_loop[p]) continue;
        if (pre != PIR_INVALID_ID) return false;
        pre = p;
    }
    if (pre == PIR_INVALID_ID || cfg->succs[pre].len != 1u) return false;

    /* Find unique exit block whose only preds are in lp. */
    PirBlockId exit_b = PIR_INVALID_ID;
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        PirBlockId b = lp->blocks.data[bi];
        for (uint32_t si = 0u; si < cfg->succs[b].len; ++si) {
            PirBlockId dst = cfg->succs[b].data[si];
            if (dst < lp->num_blocks && lp->in_loop[dst]) continue;
            if (exit_b == PIR_INVALID_ID) exit_b = dst;
            else if (exit_b != dst) return false;
        }
    }
    if (exit_b == PIR_INVALID_ID) return false;
    for (uint32_t pi = 0u; pi < cfg->preds[exit_b].len; ++pi) {
        PirBlockId p = cfg->preds[exit_b].data[pi];
        if (p >= lp->num_blocks || !lp->in_loop[p]) return false;
    }

    /* Check whether lp has any memory writes / calls (determines if loads can sink). */
    uint32_t leff = loop_scan_effects(mod, fn, lp);
    bool lp_readonly = ((leff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL)) == 0u);

    /* Walk preheader backwards so sinking a load allows sinking its address calculation too. */
    bool sank_any = false;
    PirBlock *pblk = &fn->blocks.data[pre];
    for (uint32_t k = pblk->insts.len; k > 1u; --k) {
        uint32_t idx = k - 2u;
        PirInstId iid = pblk->insts.data[idx];
        const PirInst *ins = &fn->insts.data[iid];
        if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) continue;
        bool ok_op = false;
        if ((pir_inst_effects(mod, fn, ins) & PIR_EFF_PURE_HOISTABLE) != 0u &&
            ins->op != PIR_OP_CONST && ins->op != PIR_OP_ADDR) {
            ok_op = true;
        } else if (lp_readonly && ins->op == PIR_OP_LOAD && (ins->flags & PIR_FLAG_VOLATILE) == 0u) {
            ok_op = true;
        }
        if (!ok_op) continue;

        /* Verify every use of ins->results[0] is strictly outside lp AND dominated by exit_b. */
        PirValueId rv = ins->results[0];
        bool has_use = false;
        bool all_in_exit_dom = true;
        for (uint32_t b = 0u; b < fn->blocks.len && all_in_exit_dom; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len && all_in_exit_dom; ++j) {
                const PirInst *ui = &fn->insts.data[blk->insts.data[j]];
                bool used_here = false;
                for (uint32_t m = 0u; m < ui->operand_count; ++m) {
                    if (ui->operands[m].kind == PIR_OPER_VAL && ui->operands[m].u.val == rv) {
                        used_here = true;
                        break;
                    }
                }
                if (!used_here && (ui->op == PIR_OP_JMP || ui->op == PIR_OP_BR ||
                                   ui->op == PIR_OP_INVOKE || ui->op == PIR_OP_INVOKE_INDIRECT)) {
                    uint32_t nt = (ui->op == PIR_OP_JMP) ? 1u : 2u;
                    for (uint32_t ti = 0u; ti < nt && !used_here; ++ti) {
                        for (uint32_t ai = 0u; ai < ui->targets[ti].arg_count; ++ai) {
                            if (ui->targets[ti].args[ai].kind == PIR_OPER_VAL &&
                                ui->targets[ti].args[ai].u.val == rv) {
                                used_here = true;
                                break;
                            }
                        }
                    }
                }
                if (!used_here && ui->op == PIR_OP_SWITCH) {
                    for (uint32_t ci = 0u; ci < ui->switch_case_count && !used_here; ++ci) {
                        for (uint32_t ai = 0u; ai < ui->switch_cases[ci].target.arg_count; ++ai) {
                            if (ui->switch_cases[ci].target.args[ai].kind == PIR_OPER_VAL &&
                                ui->switch_cases[ci].target.args[ai].u.val == rv) {
                                used_here = true;
                                break;
                            }
                        }
                    }
                }
                if (used_here) {
                    has_use = true;
                    if ((b < lp->num_blocks && lp->in_loop[b]) || !pir_dom_dominates(dom, exit_b, b)) {
                        all_in_exit_dom = false;
                    }
                }
            }
        }
        if (!has_use || !all_in_exit_dom) continue;

        /* Move iid from pre[idx] to exit_b[0]. */
        licm_remove_inst_at(fn, pre, idx);
        PirBlock *eblk = &fn->blocks.data[exit_b];
        PIR_VEC_PUSH(&eblk->insts, iid);
        for (uint32_t m = eblk->insts.len - 1u; m > 0u; --m) {
            eblk->insts.data[m] = eblk->insts.data[m - 1u];
        }
        eblk->insts.data[0] = iid;
        fn->values.data[rv].def_inst  = iid;
        fn->values.data[rv].def_block = exit_b;
        sank_any = true;
    }
    return sank_any;
}

/* Strip redundant trunc.i8/i16 + zext.i32 on bounded unit-increment loop counters
 * (e.g. `for (uint8_t i = 0; i < 8; i++)` in CoreMark crcu16) so Rule 4c converts them
 * to countdown `subs; bne` loops. */
static bool licm_widen_bounded_subword_iv(PirFunction *fn, const PirCfg *cfg, const PirLoop *lp) {
    PirBlockId latch = PIR_INVALID_ID;
    if (!licm_find_single_latch(cfg, lp, &latch)) return false;
    PirBlockId hdr   = lp->header;
    const PirBlock *hblk = &fn->blocks.data[hdr];
    if (hblk->params.len == 0u) return false;

    /* Find single preheader pred and single latch backedge. */
    PirBlockId pre = PIR_INVALID_ID;
    for (uint32_t pi = 0u; pi < cfg->preds[hdr].len; ++pi) {
        PirBlockId p = cfg->preds[hdr].data[pi];
        if (p < lp->num_blocks && lp->in_loop[p]) continue;
        if (pre != PIR_INVALID_ID) return false;
        pre = p;
    }
    if (pre == PIR_INVALID_ID) return false;

    /* Find exit branch in latch (or latch's unique pred when latch is an edge-split trampoline). */
    PirBlockId br_blk = latch;
    if (fn->blocks.data[latch].insts.len == 1u &&
        fn->insts.data[fn->blocks.data[latch].insts.data[0]].op == PIR_OP_JMP &&
        cfg->preds[latch].len == 1u) {
        PirBlockId pp = cfg->preds[latch].data[0];
        if (pp < lp->num_blocks && lp->in_loop[pp]) br_blk = pp;
    }
    const PirBlock *bblk = &fn->blocks.data[br_blk];
    if (bblk->insts.len == 0u) return false;
    const PirInst *bterm = &fn->insts.data[bblk->insts.data[bblk->insts.len - 1u]];
    if (bterm->op != PIR_OP_BR || bterm->operand_count < 1u ||
        bterm->operands[0].kind != PIR_OPER_VAL) return false;
    PirInstId cid = fn->values.data[bterm->operands[0].u.val].def_inst;
    if (cid == PIR_INVALID_ID) return false;
    const PirInst *cmp = &fn->insts.data[cid];
    if (cmp->operand_count != 2u || cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U) return false;
    uint32_t cbits = licm_scalar_int_bits(cmp->ty);
    if (cbits != 32u) return false;

    bool t_in = bterm->targets[0].target < lp->num_blocks && lp->in_loop[bterm->targets[0].target];
    bool f_in = bterm->targets[1].target < lp->num_blocks && lp->in_loop[bterm->targets[1].target];
    if (t_in == f_in) return false;

    const PirBlock *lblk = &fn->blocks.data[latch];
    const PirInst *lterm = &fn->insts.data[lblk->insts.data[lblk->insts.len - 1u]];
    uint32_t lnt = (lterm->op == PIR_OP_JMP) ? 1u : (lterm->op == PIR_OP_BR ? 2u : 0u);
    int latch_ti = -1;
    for (uint32_t ti = 0u; ti < lnt; ++ti) {
        if (lterm->targets[ti].target == hdr) { latch_ti = (int)ti; break; }
    }
    if (latch_ti < 0) return false;

    for (uint32_t pidx = 0u; pidx < hblk->params.len; ++pidx) {
        PirValueId iv = hblk->params.data[pidx];
        if (!pir_type_eq(fn->values.data[iv].type, cmp->ty)) continue;
        if (pidx >= lterm->targets[latch_ti].arg_count) continue;
        PirOperand back_op = lterm->targets[latch_ti].args[pidx];
        if (back_op.kind != PIR_OPER_VAL || back_op.u.val >= fn->values.len) continue;
        PirValueId zext_v = back_op.u.val;
        PirInstId zid = fn->values.data[zext_v].def_inst;
        if (zid == PIR_INVALID_ID) continue;
        const PirInst *zins = &fn->insts.data[zid];
        if (zins->op != PIR_OP_ZEXT || zins->operand_count != 1u ||
            zins->operands[0].kind != PIR_OPER_VAL) continue;
        uint32_t narrow_bits = licm_scalar_int_bits(zins->operands[0].type);
        if (narrow_bits != 8u && narrow_bits != 16u) continue;
        uint64_t narrow_max = (UINT64_C(1) << narrow_bits) - 1u;

        PirInstId tid = fn->values.data[zins->operands[0].u.val].def_inst;
        if (tid == PIR_INVALID_ID) continue;
        const PirInst *tins = &fn->insts.data[tid];
        if (tins->op != PIR_OP_TRUNC || tins->operand_count != 1u ||
            tins->operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId step_v = tins->operands[0].u.val;
        PirInstId sid = fn->values.data[step_v].def_inst;
        if (sid == PIR_INVALID_ID) continue;
        const PirInst *sins = &fn->insts.data[sid];
        uint64_t step_k = 0u;
        bool is_inc = false, is_dec = false;
        if (sins->op == PIR_OP_ADD && sins->operand_count == 2u &&
            sins->operands[0].kind == PIR_OPER_VAL && sins->operands[0].u.val == iv &&
            sins->operands[1].kind == PIR_OPER_IMM_INT && !sins->operands[1].u.imm_int.is_negative) {
            step_k = sins->operands[1].u.imm_int.lo;
            is_inc = (step_k == 1u);
        } else if (sins->op == PIR_OP_SUB && sins->operand_count == 2u &&
                   sins->operands[0].kind == PIR_OPER_VAL && sins->operands[0].u.val == iv &&
                   sins->operands[1].kind == PIR_OPER_IMM_INT && !sins->operands[1].u.imm_int.is_negative) {
            step_k = sins->operands[1].u.imm_int.lo;
            is_dec = (step_k == 1u);
        }
        if (!is_inc && !is_dec) continue;

        /* Check preheader init is constant c0 in valid range. */
        PirOperand init_op;
        if (!licm_get_header_edge_arg(fn, pre, hdr, pidx, &init_op)) continue;
        uint64_t c0 = 0u;
        bool has_c0 = false;
        if (init_op.kind == PIR_OPER_IMM_INT && !init_op.u.imm_int.is_negative) {
            c0 = init_op.u.imm_int.lo; has_c0 = true;
        } else if (init_op.kind == PIR_OPER_VAL && init_op.u.val < fn->values.len) {
            PirInstId idid = fn->values.data[init_op.u.val].def_inst;
            if (idid != PIR_INVALID_ID && fn->insts.data[idid].op == PIR_OP_CONST &&
                fn->insts.data[idid].operand_count == 1u &&
                fn->insts.data[idid].operands[0].kind == PIR_OPER_IMM_INT &&
                !fn->insts.data[idid].operands[0].u.imm_int.is_negative) {
                c0 = fn->insts.data[idid].operands[0].u.imm_int.lo;
                has_c0 = true;
            }
        }
        if (!has_c0) continue;

        /* Check cmp tests zext_v against constant limit C. */
        PirOpcode cop = cmp->op;
        uint64_t lim = 0u;
        bool cmp_ok = false;
        if (cmp->operands[0].kind == PIR_OPER_VAL && cmp->operands[0].u.val == zext_v &&
            cmp->operands[1].kind == PIR_OPER_IMM_INT && !cmp->operands[1].u.imm_int.is_negative) {
            lim = cmp->operands[1].u.imm_int.lo;
            cmp_ok = true;
        }
        if (!cmp_ok) continue;
        PirOpcode exit_op = cop;
        if (t_in) {
            if (!licm_invert_cmp(cop, &exit_op)) continue;
        }
        if (is_inc) {
            if (c0 >= narrow_max || lim <= c0 || lim > narrow_max) continue;
            if (!(exit_op == PIR_OP_CMP_GE_S || exit_op == PIR_OP_CMP_GE_U || exit_op == PIR_OP_CMP_EQ)) continue;
        } else {
            /* Countdown: c0 in [1, narrow_max], step = iv - 1, exits when zext_v == 0 or <= 0. */
            if (c0 == 0u || c0 > narrow_max || lim != 0u) continue;
            if (!(exit_op == PIR_OP_CMP_EQ || exit_op == PIR_OP_CMP_LE_S || exit_op == PIR_OP_CMP_LE_U)) continue;
        }

        /* Proven: step_v takes values c0+1 .. lim <= narrow_max, so zext(trunc(step_v)) == step_v! */
        uint32_t nvals = fn->values.len;
        PirValueId *alias = (PirValueId *)malloc(nvals * sizeof(PirValueId));
        if (!alias) abort();
        for (uint32_t v = 0u; v < nvals; ++v) alias[v] = PIR_INVALID_ID;
        alias[zext_v] = step_v;
        pir_fn_apply_val_alias(fn, alias, nvals);
        free(alias);
        return true;
    }
    return false;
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

        bool *non_esc_allocas = licm_build_nonescaping_allocas(mod, fn);

        for (uint32_t oi = 0u; oi < nl && !rebuilt_needed; ++oi) {
            PirLoop *lp = &li.loops.data[order[oi]];
            uint32_t leff    = loop_scan_effects(mod, fn, lp);
            bool has_barrier = (leff & PIR_EFF_MEM_BARRIER) != 0u;
            bool has_call    = (leff & PIR_EFF_REAL_CALL) != 0u;
            uint32_t gp_pres = (has_call && target->arch == PIR_ARCH_THUMB2)
                               ? licm_count_loop_gp_pressure(fn, lp) : 99u;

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
                             * or spill slots across a call. On Thumb-2, hoisting PIR_OP_ADDR into
                             * a free callee-saved reg saves movw+movt every iter (e.g. crc32). */
                            bool is_const_ptr_add = (ins->op == PIR_OP_PTR_ADD &&
                                                     ins->operand_count == 2u &&
                                                     ins->operands[1].kind == PIR_OPER_IMM_INT);
                            bool skip_addr = (ins->op == PIR_OP_ADDR &&
                                              !(target->arch == PIR_ARCH_THUMB2 && gp_pres < 7u));
                            if (!(has_call && (ins->ty.kind == PIR_TYPE_VECTOR ||
                                               ins->op == PIR_OP_CONST ||
                                               skip_addr ||
                                               is_const_ptr_add))) {
                                can_hoist = true;
                            }
                        } else if (load_is_safe_to_hoist(mod, fn, target, &dom, lp, b, j, ins,
                                                          has_barrier, non_esc_allocas)) {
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

        /* After hoisting and invariant-base splitting stabilize, run invariant memory promotion,
         * bounded subword IV widening, affine IV pointer SR, pointer IV offset shift, and
         * inner-loop preheader code sinking. */
        if (!rebuilt_needed && !hoisted_any) {
            for (uint32_t oi = 0u; oi < nl && !rebuilt_needed; ++oi) {
                uint32_t lidx = order[oi];
                uint32_t leff = loop_scan_effects(mod, fn, &li.loops.data[lidx]);
                bool has_barrier = (leff & PIR_EFF_MEM_BARRIER) != 0u;
                bool has_call    = (leff & PIR_EFF_REAL_CALL) != 0u;
                if (licm_try_promote_inv_mem(mod, fn, target, &cfg, &dom, &li, lidx,
                                             has_barrier, has_call, non_esc_allocas, &rebuilt_needed)) {
                    hoisted_any = true;
                    break;
                }
                if (licm_widen_bounded_subword_iv(fn, &cfg, &li.loops.data[lidx])) {
                    hoisted_any = true;
                }
                if (licm_try_iv_sr(mod, fn, target, &cfg, &li, lidx, has_call, &rebuilt_needed)) {
                    hoisted_any = true;
                }
                if (!rebuilt_needed &&
                    licm_try_shift_ptr_iv_inv_off(mod, fn, &cfg, &li.loops.data[lidx], &rebuilt_needed)) {
                    hoisted_any = true;
                }
                if (!rebuilt_needed &&
                    licm_try_sink_past_inner_loop(mod, fn, &cfg, &dom, &li.loops.data[lidx])) {
                    hoisted_any = true;
                }
            }
        }

        free(non_esc_allocas);
        free(order);
        pir_loops_destroy(&li);
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);

        if (!rebuilt_needed && !hoisted_any) break;
    }
}
