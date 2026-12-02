/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "opt/opt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "lower/lower.h"

static bool target_eq(const PirBranchTarget *a, const PirBranchTarget *b) {
    if (a->target != b->target || a->arg_count != b->arg_count) return false;
    for (uint32_t i = 0u; i < a->arg_count; ++i) {
        if (!pir_operand_eq_exact(a->args[i], b->args[i])) return false;
    }
    return true;
}

static uint64_t int_width_mask(PirType ty) {
    if (ty.kind != PIR_TYPE_SCALAR) return UINT64_MAX;
    uint32_t bits = pir_scalar_bits(ty.u.scalar, 8u);
    if (bits == 0u || bits >= 64u) return UINT64_MAX;
    return (1ULL << bits) - 1ULL;
}

static bool fold_const_terminators(PirFunction *fn) {
    bool changed = false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        if (term->op == PIR_OP_BR) {
            uint64_t cv = 0u;
            if (pir_op_const_int(fn, term->operands[0], &cv)) {
                uint32_t taken = ((cv & 0xffu) != 0u) ? 0u : 1u;
                PirBranchTarget chosen = term->targets[taken];
                term->op = PIR_OP_JMP;
                term->operand_count = 0u;
                term->operands = NULL;
                term->targets[0] = chosen;
                memset(&term->targets[1], 0, sizeof(term->targets[1]));
                term->targets[1].target = PIR_INVALID_ID;
                changed = true;
            } else if (target_eq(&term->targets[0], &term->targets[1])) {
                term->op = PIR_OP_JMP;
                term->operand_count = 0u;
                term->operands = NULL;
                memset(&term->targets[1], 0, sizeof(term->targets[1]));
                term->targets[1].target = PIR_INVALID_ID;
                changed = true;
            }
        } else if (term->op == PIR_OP_SWITCH) {
            uint64_t cv = 0u;
            if (pir_op_const_int(fn, term->operands[0], &cv)) {
                uint64_t mask = int_width_mask(term->ty);
                uint64_t mv   = cv & mask;
                PirBranchTarget chosen = term->targets[0];
                for (uint32_t c = 0u; c < term->switch_case_count; ++c) {
                    uint64_t kv = term->switch_cases[c].is_negative
                                  ? (0u - term->switch_cases[c].case_lo)
                                  : term->switch_cases[c].case_lo;
                    if ((kv & mask) == mv) {
                        chosen = term->switch_cases[c].target;
                        break;
                    }
                }
                term->op = PIR_OP_JMP;
                term->ty = pir_type_scalar(PIR_SCALAR_VOID);
                term->operand_count = 0u;
                term->operands = NULL;
                term->targets[0] = chosen;
                memset(&term->targets[1], 0, sizeof(term->targets[1]));
                term->targets[1].target = PIR_INVALID_ID;
                term->switch_cases = NULL;
                term->switch_case_count = 0u;
                changed = true;
            }
        }
    }
    return changed;
}

static bool prune_unreachable_blocks(PirFunction *fn, const PirCfg *cfg) {
    uint32_t n = fn->blocks.len;
    bool any_dead = false;
    for (uint32_t b = 0u; b < n; ++b) {
        if (!cfg->reachable[b]) {
            any_dead = true;
            break;
        }
    }
    if (!any_dead) return false;

    PirBlockId *remap = (PirBlockId *)malloc(n * sizeof(PirBlockId));
    if (!remap) abort();
    uint32_t dst = 0u;
    for (uint32_t b = 0u; b < n; ++b) {
        if (cfg->reachable[b]) {
            remap[b] = dst;
            if (dst != b) {
                fn->blocks.data[dst] = fn->blocks.data[b];
            }
            dst++;
        } else {
            remap[b] = PIR_INVALID_ID;
            PIR_VEC_FREE(&fn->blocks.data[b].params);
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
        }
    }
    fn->blocks.len = dst;

    for (uint32_t v = 0u; v < fn->values.len; ++v) {
        PirBlockId db = fn->values.data[v].def_block;
        if (db != PIR_INVALID_ID && db < n) {
            fn->values.data[v].def_block = remap[db];
        }
    }
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        if (term->op == PIR_OP_JMP) {
            if (term->targets[0].target < n) term->targets[0].target = remap[term->targets[0].target];
        } else if (term->op == PIR_OP_BR || term->op == PIR_OP_INVOKE ||
                   term->op == PIR_OP_INVOKE_INDIRECT) {
            if (term->targets[0].target < n) term->targets[0].target = remap[term->targets[0].target];
            if (term->targets[1].target < n) term->targets[1].target = remap[term->targets[1].target];
        } else if (term->op == PIR_OP_SWITCH) {
            if (term->targets[0].target < n) term->targets[0].target = remap[term->targets[0].target];
            for (uint32_t c = 0u; c < term->switch_case_count; ++c) {
                PirBlockId t = term->switch_cases[c].target.target;
                if (t < n) {
                    term->switch_cases[c].target.target = remap[t];
                }
            }
        }
    }
    free(remap);
    return true;
}

static void remap_ops_arr(PirOperand *ops, uint32_t n, const PirValueId *remap, uint32_t nvals) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL && ops[i].u.val < nvals) {
            ops[i].u.val = remap[ops[i].u.val];
        }
    }
}

static bool merge_single_pred(PirModule *mod, PirFunction *fn, const PirCfg *cfg) {
    uint32_t nblks = fn->blocks.len;
    uint32_t nvals = fn->values.len;
    bool *merged = (bool *)calloc(nblks + 1u, sizeof(bool));
    PirValueId *remap = (PirValueId *)malloc((nvals + 1u) * sizeof(PirValueId));
    if (!merged || !remap) abort();
    for (uint32_t v = 0u; v < nvals; ++v) remap[v] = v;

    bool any_merged = false;
    bool any_remap  = false;
    for (uint32_t a = 0u; a < nblks; ++a) {
        if (!cfg->reachable[a] || merged[a]) continue;
        PirBlockId cur = a;
        for (;;) {
            PirBlock *ba = &fn->blocks.data[a];
            if (ba->insts.len == 0u) break;
            PirInst *term = &fn->insts.data[ba->insts.data[ba->insts.len - 1u]];
            if (term->op != PIR_OP_JMP) break;

            PirBlockId b = term->targets[0].target;
            if (b == 0u || b == a || b >= nblks || merged[b]) break;
            if (cfg->preds[b].len != 1u || cfg->preds[b].data[0] != cur) break;

            /* Pop jmp from A and save its arguments. */
            PirBranchTarget jmp_bt = term->targets[0];
            ba->insts.len--;

            /* Bind B's block params to A's jump arguments. */
            uint32_t nparams  = fn->blocks.data[b].params.len;
            uint32_t src_line = fn->blocks.data[b].src_line;
            for (uint32_t k = 0u; k < nparams; ++k) {
                PirValueId pv = fn->blocks.data[b].params.data[k];
                PirOperand arg = jmp_bt.args[k];
                if (arg.kind == PIR_OPER_VAL) {
                    PirValueId rv = arg.u.val;
                    for (uint32_t s = 0u; s < nvals && rv < nvals && remap[rv] != rv; ++s) {
                        rv = remap[rv];
                    }
                    if (pv < nvals) {
                        remap[pv] = rv;
                        any_remap = true;
                    }
                } else {
                    PirType pty = fn->values.data[pv].type;
                    PirOpcode cop = (arg.kind == PIR_OPER_SYM) ? PIR_OP_ADDR : PIR_OP_CONST;
                    PirInst ci = pir_make_inst(cop, pty, src_line, 0u);
                    ci.operands = pir_alloc_ops(mod, 1u);
                    ci.operands[0] = arg;
                    ci.operand_count = 1u;
                    ci.results[0] = pv;
                    fn->values.data[pv].def_block = a;
                    fn->values.data[pv].param_index = 0u;
                    pir_fn_append_inst(fn, &fn->blocks.data[a].insts, ci);
                }
            }

            /* Move B's instructions into A. */
            uint32_t nb = fn->blocks.data[b].insts.len;
            for (uint32_t j = 0u; j < nb; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PIR_VEC_PUSH(&fn->blocks.data[a].insts, iid);
                const PirInst *ins = &fn->insts.data[iid];
                uint32_t rc = pir_inst_result_count(ins);
                for (uint32_t r = 0u; r < rc; ++r) {
                    PirValueId rv = pir_inst_result(ins, r);
                    if (rv != PIR_INVALID_ID) fn->values.data[rv].def_block = a;
                }
            }
            fn->blocks.data[b].params.len = 0u;
            fn->blocks.data[b].insts.len  = 0u;
            merged[b]  = true;
            any_merged = true;
            cur        = b;
        }
    }

    if (any_remap) {
        for (uint32_t v = 0u; v < nvals; ++v) {
            PirValueId r = remap[v];
            for (uint32_t s = 0u; s < nvals && r < nvals && remap[r] != r; ++s) {
                r = remap[r];
            }
            remap[v] = r;
        }
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                remap_ops_arr(ins->operands, ins->operand_count, remap, nvals);
                remap_ops_arr(ins->targets[0].args, ins->targets[0].arg_count, remap, nvals);
                remap_ops_arr(ins->targets[1].args, ins->targets[1].arg_count, remap, nvals);
                for (uint32_t c = 0u; c < ins->switch_case_count; ++c) {
                    remap_ops_arr(ins->switch_cases[c].target.args,
                                  ins->switch_cases[c].target.arg_count, remap, nvals);
                }
            }
        }
    }

    free(remap);
    free(merged);
    return any_merged;
}

static bool args_dominate_all(const PirFunction *fn, const PirBranchTarget *bt) {
    for (uint32_t i = 0u; i < bt->arg_count; ++i) {
        if (bt->args[i].kind == PIR_OPER_VAL) {
            PirValueId v = bt->args[i].u.val;
            if (v >= fn->values.len || fn->values.data[v].def_block != PIR_INVALID_ID) {
                return false;
            }
        }
    }
    return true;
}

static PirBranchTarget clone_branch_target(PirModule *mod, PirBranchTarget bt) {
    PirBranchTarget copy = bt;
    if (bt.arg_count > 0u && bt.args) {
        copy.args = pir_alloc_ops(mod, bt.arg_count);
        memcpy(copy.args, bt.args, bt.arg_count * sizeof(PirOperand));
    } else {
        copy.args = NULL;
    }
    return copy;
}

static bool val_used_in_inst(const PirInst *ins, PirValueId v);
static bool val_used_in_ops(const PirOperand *ops, uint32_t n, PirValueId v);

static PirBranchTarget subst_branch_target_params(PirModule *mod, const PirBranchTarget *dst,
                                                  const PirValueId *params, uint32_t nparams,
                                                  const PirOperand *in_args) {
    PirBranchTarget out;
    out.target    = dst->target;
    out.arg_count = dst->arg_count;
    if (dst->arg_count > 0u && dst->args) {
        out.args = pir_alloc_ops(mod, dst->arg_count);
        for (uint32_t a = 0u; a < dst->arg_count; ++a) {
            PirOperand op = dst->args[a];
            if (op.kind == PIR_OPER_VAL) {
                for (uint32_t k = 0u; k < nparams; ++k) {
                    if (op.u.val == params[k]) {
                        op = in_args[k];
                        break;
                    }
                }
            }
            out.args[a] = op;
        }
    } else {
        out.args = NULL;
    }
    return out;
}

static bool thread_empty_jumps(PirModule *mod, PirFunction *fn, const PirCfg *cfg) {
    bool changed = false;
    for (uint32_t b = 1u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        PirBlock *bb = &fn->blocks.data[b];
        if (bb->params.len > 16u || bb->insts.len != 1u) continue;
        PirInst *jmp = &fn->insts.data[bb->insts.data[0]];
        if (jmp->op != PIR_OP_JMP) continue;
        PirBlockId c = jmp->targets[0].target;
        if (c == b || c == 0u) continue;

        uint32_t nparams = bb->params.len;
        if (nparams == 0u) {
            if (!args_dominate_all(fn, &jmp->targets[0])) continue;
        } else {
            /* Ensure every argument to c is either one of b's params or a value
             * strictly dominating b (def_block != b), and that none of b's params
             * are used directly outside b. */
            bool ok = true;
            for (uint32_t a = 0u; a < jmp->targets[0].arg_count; ++a) {
                PirOperand op = jmp->targets[0].args[a];
                if (op.kind == PIR_OPER_VAL) {
                    if (op.u.val >= fn->values.len) { ok = false; break; }
                    if (fn->values.data[op.u.val].def_block == b) {
                        bool is_param = false;
                        for (uint32_t k = 0u; k < nparams; ++k) {
                            if (bb->params.data[k] == op.u.val) { is_param = true; break; }
                        }
                        if (!is_param) { ok = false; break; }
                    }
                }
            }
            for (uint32_t ob = 0u; ob < fn->blocks.len && ok; ++ob) {
                if (!cfg->reachable[ob] || ob == b) continue;
                const PirBlock *oblk = &fn->blocks.data[ob];
                for (uint32_t j = 0u; j < oblk->insts.len && ok; ++j) {
                    const PirInst *oins = &fn->insts.data[oblk->insts.data[j]];
                    for (uint32_t k = 0u; k < nparams; ++k) {
                        if (val_used_in_inst(oins, bb->params.data[k])) { ok = false; break; }
                    }
                }
            }
            if (!ok) continue;
        }

        for (uint32_t pi = 0u; pi < cfg->preds[b].len; ++pi) {
            PirBlockId p = cfg->preds[b].data[pi];
            if (p == b || !cfg->reachable[p]) continue;
            PirBlock *bp = &fn->blocks.data[p];
            if (bp->insts.len == 0u) continue;
            PirInst *pt = &fn->insts.data[bp->insts.data[bp->insts.len - 1u]];
            if (pt->op == PIR_OP_JMP) {
                if (pt->targets[0].target == b && pt->targets[0].arg_count == nparams) {
                    pt->targets[0] = (nparams == 0u)
                        ? clone_branch_target(mod, jmp->targets[0])
                        : subst_branch_target_params(mod, &jmp->targets[0], bb->params.data,
                                                     nparams, pt->targets[0].args);
                    changed = true;
                }
            } else if (pt->op == PIR_OP_BR) {
                if (pt->targets[0].target == b && pt->targets[0].arg_count == nparams) {
                    pt->targets[0] = (nparams == 0u)
                        ? clone_branch_target(mod, jmp->targets[0])
                        : subst_branch_target_params(mod, &jmp->targets[0], bb->params.data,
                                                     nparams, pt->targets[0].args);
                    changed = true;
                }
                if (pt->targets[1].target == b && pt->targets[1].arg_count == nparams) {
                    pt->targets[1] = (nparams == 0u)
                        ? clone_branch_target(mod, jmp->targets[0])
                        : subst_branch_target_params(mod, &jmp->targets[0], bb->params.data,
                                                     nparams, pt->targets[1].args);
                    changed = true;
                }
            } else if (pt->op == PIR_OP_SWITCH) {
                if (pt->targets[0].target == b && pt->targets[0].arg_count == nparams) {
                    pt->targets[0] = (nparams == 0u)
                        ? clone_branch_target(mod, jmp->targets[0])
                        : subst_branch_target_params(mod, &jmp->targets[0], bb->params.data,
                                                     nparams, pt->targets[0].args);
                    changed = true;
                }
                for (uint32_t sc = 0u; sc < pt->switch_case_count; ++sc) {
                    if (pt->switch_cases[sc].target.target == b &&
                        pt->switch_cases[sc].target.arg_count == nparams) {
                        pt->switch_cases[sc].target = (nparams == 0u)
                            ? clone_branch_target(mod, jmp->targets[0])
                            : subst_branch_target_params(mod, &jmp->targets[0], bb->params.data,
                                                         nparams, pt->switch_cases[sc].target.args);
                        changed = true;
                    }
                }
            }
        }
    }
    return changed;
}

static bool is_pure_speculatable_alu(const PirModule *mod, const PirFunction *fn,
                                     const PirInst *ins, bool allow_cmp) {
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return false;
    if (ins->ty.kind != PIR_TYPE_SCALAR) return false;
    if ((pir_inst_effects(mod, fn, ins) & PIR_EFF_PURE_HOISTABLE) == 0u) return false;
    /* Never speculatively hoist symbol operands (e.g., weak extern TLS or GOT loads). */
    for (uint32_t k = 0u; k < ins->operand_count; ++k) {
        if (ins->operands[k].kind == PIR_OPER_SYM) return false;
    }

    PirOpcode op = ins->op;
    if (op == PIR_OP_CONST || op == PIR_OP_SELECT ||
        op == PIR_OP_ADD || op == PIR_OP_SUB || op == PIR_OP_MUL ||
        op == PIR_OP_AND || op == PIR_OP_OR || op == PIR_OP_XOR ||
        op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR ||
        op == PIR_OP_ZEXT || op == PIR_OP_SEXT || op == PIR_OP_TRUNC ||
        op == PIR_OP_FADD || op == PIR_OP_FSUB ||
        op == PIR_OP_FMUL || op == PIR_OP_FNEG || op == PIR_OP_SITOFP ||
        op == PIR_OP_UITOFP || op == PIR_OP_FPEXT || op == PIR_OP_FPTRUNC ||
        op == PIR_OP_BITCAST || op == PIR_OP_PTR_ADD) {
        return true;
    }
    if (allow_cmp && ((op >= PIR_OP_CMP_EQ && op <= PIR_OP_CMP_GE_U) ||
                      (op >= PIR_OP_FCMP_OEQ && op <= PIR_OP_FCMP_UGE))) {
        return true;
    }
    return false;
}

/* If-convert trivial triangle/diamond branches into branchless select instructions:
 *   B: br %cond, .S, .M(f_args)     where .S has 0..3 pure ALU insts and jumps to .M(t_args)
 *   (or mirrored: br %cond, .M(t_args), .S where .S jumps to .M(f_args))
 * into:
 *   B: <hoisted pure ALU insts>; %sel_k = select %cond, t_arg_k, f_arg_k; jmp .M(...) */
static void replace_val_in_block(PirFunction *fn, PirBlockId bid, PirValueId old_v, PirValueId new_v);
static bool inst_same_for_prefix_hoist(const PirModule *mod, const PirFunction *fn,
                                       const PirInst *a, const PirInst *b) {
    if (a->op != b->op || !pir_type_eq(a->ty, b->ty) || a->flags != b->flags ||
        a->align != b->align || a->order != b->order || a->imm_u64 != b->imm_u64 ||
        a->operand_count != b->operand_count ||
        a->results[1] != PIR_INVALID_ID || b->results[1] != PIR_INVALID_ID) {
        return false;
    }
    if ((a->flags & PIR_FLAG_VOLATILE) != 0u) return false;
    bool ok_op = ((pir_inst_effects(mod, fn, a) & PIR_EFF_PURE_HOISTABLE) != 0u) ||
                 (a->op == PIR_OP_LOAD) || (a->op == PIR_OP_PTR_ADD);
    if (!ok_op) return false;
    for (uint32_t k = 0u; k < a->operand_count; ++k) {
        if (!pir_operand_eq_exact(a->operands[k], b->operands[k])) return false;
    }
    return true;
}

static void hoist_spec_range(PirFunction *fn, PirBlockId dst, PirBlockId src,
                             uint32_t begin, uint32_t end, uint32_t skip_idx) {
    for (uint32_t j = begin; j < end; ++j) {
        if (j == skip_idx) continue;
        PirInstId siid = fn->blocks.data[src].insts.data[j];
        PirInst *sins = &fn->insts.data[siid];
        pir_inst_clear_spec_flags(sins);
        PIR_VEC_PUSH(&fn->blocks.data[dst].insts, siid);
        if (sins->results[0] != PIR_INVALID_ID) {
            fn->values.data[sins->results[0]].def_block = dst;
        }
    }
}

static void emit_ifc_merge_jmp(PirModule *mod, PirFunction *fn, PirBlockId b, PirBlockId mblk,
                               PirOperand cond_op, PirBranchTarget t_bt, PirBranchTarget f_bt,
                               uint32_t sline, uint32_t sloc) {
    uint32_t nparams = fn->blocks.data[mblk].params.len;
    PirOperand *margs = nparams ? pir_alloc_ops(mod, nparams) : NULL;
    for (uint32_t k = 0u; k < nparams; ++k) {
        if (pir_operand_eq_exact(t_bt.args[k], f_bt.args[k])) {
            margs[k] = t_bt.args[k];
        } else {
            PirType pty = fn->values.data[fn->blocks.data[mblk].params.data[k]].type;
            PirValueId sv = pir_fn_new_val(mod, fn, "ifc", pty, b, PIR_INVALID_ID, 0u);
            PirInst sel = pir_make_inst(PIR_OP_SELECT, pty, sline, sloc);
            sel.operands = pir_alloc_ops(mod, 3u);
            sel.operands[0] = cond_op;
            sel.operands[1] = t_bt.args[k];
            sel.operands[2] = f_bt.args[k];
            sel.operand_count = 3u;
            sel.results[0] = sv;
            pir_fn_append_inst(fn, &fn->blocks.data[b].insts, sel);
            margs[k] = pir_op_val(sv, pty);
        }
    }
    PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, sloc);
    jmp.targets[0].target    = mblk;
    jmp.targets[0].args      = margs;
    jmp.targets[0].arg_count = nparams;
    pir_fn_append_inst(fn, &fn->blocks.data[b].insts, jmp);
}

static bool try_diamond_prefix_and_mem_ifc(PirModule *mod, PirFunction *fn,
                                           PirBlockId b, PirBlockId t0, PirBlockId t1) {
    if (fn->blocks.data[t0].params.len != 0u || fn->blocks.data[t1].params.len != 0u) return false;
    uint32_t tl = fn->blocks.data[t0].insts.len;
    uint32_t fl = fn->blocks.data[t1].insts.len;
    if (tl < 1u || fl < 1u || tl > 12u || fl > 12u) return false;

    const PirInst *tjmp = &fn->insts.data[fn->blocks.data[t0].insts.data[tl - 1u]];
    const PirInst *fjmp = &fn->insts.data[fn->blocks.data[t1].insts.data[fl - 1u]];
    if (tjmp->op != PIR_OP_JMP || fjmp->op != PIR_OP_JMP) return false;
    PirBlockId mblk = tjmp->targets[0].target;
    if (mblk != fjmp->targets[0].target || mblk == b || mblk == 0u) return false;
    uint32_t nparams = fn->blocks.data[mblk].params.len;
    if (tjmp->targets[0].arg_count != nparams || fjmp->targets[0].arg_count != nparams) return false;

    /* 1. Common prefix hoisting: identical leading non-volatile pure/load/ptr_add insts
     *    execute unconditionally on both paths -> hoist into B right before its br. */
    bool hoisted_prefix = false;
    while (fn->blocks.data[t0].insts.len > 1u && fn->blocks.data[t1].insts.len > 1u) {
        PirInstId tiid = fn->blocks.data[t0].insts.data[0];
        PirInstId fiid = fn->blocks.data[t1].insts.data[0];
        const PirInst *ti = &fn->insts.data[tiid];
        const PirInst *fi = &fn->insts.data[fiid];
        if (!inst_same_for_prefix_hoist(mod, fn, ti, fi)) break;

        PirValueId tres = ti->results[0];
        PirValueId fres = fi->results[0];
        PirBlock *bb = &fn->blocks.data[b];
        PirInstId bterm_id = bb->insts.data[bb->insts.len - 1u];
        bb->insts.data[bb->insts.len - 1u] = tiid;
        PIR_VEC_PUSH(&bb->insts, bterm_id);
        if (tres != PIR_INVALID_ID) fn->values.data[tres].def_block = b;

        PirBlock *tb = &fn->blocks.data[t0];
        memmove(&tb->insts.data[0], &tb->insts.data[1], (tb->insts.len - 1u) * sizeof(PirInstId));
        tb->insts.len--;
        PirBlock *fb = &fn->blocks.data[t1];
        memmove(&fb->insts.data[0], &fb->insts.data[1], (fb->insts.len - 1u) * sizeof(PirInstId));
        fb->insts.len--;
        if (fres != PIR_INVALID_ID && tres != PIR_INVALID_ID) {
            replace_val_in_block(fn, t1, fres, tres);
        }
        hoisted_prefix = true;
    }
    if (hoisted_prefix) return true;

    uint32_t nt = fn->blocks.data[t0].insts.len - 1u;
    uint32_t nf = fn->blocks.data[t1].insts.len - 1u;
    if (nt > 6u || nf > 6u || nparams > 4u) return false;

    const PirInst *bterm = &fn->insts.data[fn->blocks.data[b].insts.data[fn->blocks.data[b].insts.len - 1u]];
    PirOperand cond_op = bterm->operands[0];
    uint32_t sline = bterm->src_line;
    uint32_t sloc  = bterm->loc_idx;

    /* 2. Same-address store merge: both arms end with a non-volatile store to the exact same addr
     *    (preceded by 0..5 pure speculatable ALU insts) and jmp .M. */
    if (nt >= 1u && nf >= 1u) {
        PirInstId tst_id = fn->blocks.data[t0].insts.data[nt - 1u];
        PirInstId fst_id = fn->blocks.data[t1].insts.data[nf - 1u];
        const PirInst *tst = &fn->insts.data[tst_id];
        const PirInst *fst = &fn->insts.data[fst_id];
        if (tst->op == PIR_OP_STORE && fst->op == PIR_OP_STORE &&
            (tst->flags & PIR_FLAG_VOLATILE) == 0u && (fst->flags & PIR_FLAG_VOLATILE) == 0u &&
            tst->ty.kind == PIR_TYPE_SCALAR && pir_type_eq(tst->ty, fst->ty) &&
            tst->align == fst->align &&
            pir_operand_eq_exact(tst->operands[1], fst->operands[1]) &&
            tst->operands[0].kind != PIR_OPER_SYM && fst->operands[0].kind != PIR_OPER_SYM) {
            bool ok = true;
            for (uint32_t j = 0u; j + 1u < nt && ok; ++j) {
                if (!is_pure_speculatable_alu(mod, fn, &fn->insts.data[fn->blocks.data[t0].insts.data[j]], false)) ok = false;
            }
            for (uint32_t j = 0u; j + 1u < nf && ok; ++j) {
                if (!is_pure_speculatable_alu(mod, fn, &fn->insts.data[fn->blocks.data[t1].insts.data[j]], false)) ok = false;
            }
            for (uint32_t k = 0u; k < nparams && ok; ++k) {
                if (fn->values.data[fn->blocks.data[mblk].params.data[k]].type.kind != PIR_TYPE_SCALAR ||
                    tjmp->targets[0].args[k].kind == PIR_OPER_SYM ||
                    fjmp->targets[0].args[k].kind == PIR_OPER_SYM) {
                    ok = false;
                }
            }
            if (ok) {
                PirType sty = tst->ty;
                uint32_t salign = tst->align;
                PirOperand saddr = tst->operands[1];
                PirOperand tv_op = tst->operands[0];
                PirOperand fv_op = fst->operands[0];
                PirBranchTarget t_bt = tjmp->targets[0];
                PirBranchTarget f_bt = fjmp->targets[0];

                /* If tv = sub(x, y) and fv = add(x, y) (or vice versa), emit add(x, select(cond, -y, y))
                 * so LICM hoists the signed delta and loop_vec vectorizes the loop! */
                bool is_add_sub_pair = false;
                bool sub_on_true = false;
                PirOperand as_x, as_y;
                memset(&as_x, 0, sizeof(as_x));
                memset(&as_y, 0, sizeof(as_y));
                if (nt == 2u && nf == 2u && pir_type_is_int(sty) &&
                    tv_op.kind == PIR_OPER_VAL && fv_op.kind == PIR_OPER_VAL) {
                    const PirInst *ti0 = &fn->insts.data[fn->blocks.data[t0].insts.data[0]];
                    const PirInst *fi0 = &fn->insts.data[fn->blocks.data[t1].insts.data[0]];
                    if (ti0->results[0] == tv_op.u.val && fi0->results[0] == fv_op.u.val &&
                        (ti0->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
                        (fi0->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
                        pir_type_eq(ti0->ty, sty) && pir_type_eq(fi0->ty, sty)) {
                        if (ti0->op == PIR_OP_SUB && fi0->op == PIR_OP_ADD &&
                            pir_operand_eq_exact(ti0->operands[0], fi0->operands[0]) &&
                            pir_operand_eq_exact(ti0->operands[1], fi0->operands[1])) {
                            is_add_sub_pair = true; sub_on_true = true;
                            as_x = ti0->operands[0]; as_y = ti0->operands[1];
                        } else if (ti0->op == PIR_OP_ADD && fi0->op == PIR_OP_SUB &&
                                   pir_operand_eq_exact(ti0->operands[0], fi0->operands[0]) &&
                                   pir_operand_eq_exact(ti0->operands[1], fi0->operands[1])) {
                            is_add_sub_pair = true; sub_on_true = false;
                            as_x = ti0->operands[0]; as_y = ti0->operands[1];
                        }
                    }
                }

                fn->blocks.data[b].insts.len--;
                PirValueId store_val = PIR_INVALID_ID;
                if (is_add_sub_pair) {
                    PirValueId neg_y = pir_fn_new_val(mod, fn, "ifn", sty, b, PIR_INVALID_ID, 0u);
                    PirInst ineg = pir_make_inst(PIR_OP_SUB, sty, sline, sloc);
                    ineg.flags = PIR_FLAG_WRAP;
                    ineg.operands = pir_alloc_ops(mod, 2u);
                    ineg.operands[0] = pir_op_imm_i(0u, false, sty);
                    ineg.operands[1] = as_y;
                    ineg.operand_count = 2u;
                    ineg.results[0] = neg_y;
                    pir_fn_append_inst(fn, &fn->blocks.data[b].insts, ineg);

                    PirValueId delta = pir_fn_new_val(mod, fn, "ifd", sty, b, PIR_INVALID_ID, 0u);
                    PirInst isel = pir_make_inst(PIR_OP_SELECT, sty, sline, sloc);
                    isel.operands = pir_alloc_ops(mod, 3u);
                    isel.operands[0] = cond_op;
                    isel.operands[1] = sub_on_true ? pir_op_val(neg_y, sty) : as_y;
                    isel.operands[2] = sub_on_true ? as_y : pir_op_val(neg_y, sty);
                    isel.operand_count = 3u;
                    isel.results[0] = delta;
                    pir_fn_append_inst(fn, &fn->blocks.data[b].insts, isel);

                    store_val = pir_fn_new_val(mod, fn, "ifa", sty, b, PIR_INVALID_ID, 0u);
                    PirInst iadd = pir_make_inst(PIR_OP_ADD, sty, sline, sloc);
                    iadd.flags = PIR_FLAG_WRAP;
                    iadd.operands = pir_alloc_ops(mod, 2u);
                    iadd.operands[0] = as_x;
                    iadd.operands[1] = pir_op_val(delta, sty);
                    iadd.operand_count = 2u;
                    iadd.results[0] = store_val;
                    pir_fn_append_inst(fn, &fn->blocks.data[b].insts, iadd);
                } else {
                    hoist_spec_range(fn, b, t0, 0u, nt - 1u, UINT32_MAX);
                    hoist_spec_range(fn, b, t1, 0u, nf - 1u, UINT32_MAX);
                    store_val = pir_fn_new_val(mod, fn, "ifs", sty, b, PIR_INVALID_ID, 0u);
                    PirInst isel = pir_make_inst(PIR_OP_SELECT, sty, sline, sloc);
                    isel.operands = pir_alloc_ops(mod, 3u);
                    isel.operands[0] = cond_op;
                    isel.operands[1] = tv_op;
                    isel.operands[2] = fv_op;
                    isel.operand_count = 3u;
                    isel.results[0] = store_val;
                    pir_fn_append_inst(fn, &fn->blocks.data[b].insts, isel);
                }

                PirInst st = pir_make_inst(PIR_OP_STORE, sty, sline, sloc);
                st.align = salign;
                st.operands = pir_alloc_ops(mod, 2u);
                st.operands[0] = pir_op_val(store_val, sty);
                st.operands[1] = saddr;
                st.operand_count = 2u;
                pir_fn_append_inst(fn, &fn->blocks.data[b].insts, st);

                fn->blocks.data[t0].insts.len = 0u;
                fn->blocks.data[t1].insts.len = 0u;
                emit_ifc_merge_jmp(mod, fn, b, mblk, cond_op, t_bt, f_bt, sline, sloc);
                return true;
            }
        }
    }

    return false;
}

static bool scan_diamond_load_arm(const PirModule *mod, const PirFunction *fn,
                                  const PirBlock *blk, uint32_t *load_idx_out) {
    uint32_t n = blk->insts.len - 1u;
    uint32_t lidx = UINT32_MAX;
    PirValueId lres = PIR_INVALID_ID;
    for (uint32_t j = 0u; j < n; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (ins->op == PIR_OP_LOAD) {
            if (lidx != UINT32_MAX || (ins->flags & PIR_FLAG_VOLATILE) != 0u ||
                ins->operand_count != 1u ||
                ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) {
                return false;
            }
            lidx = j;
            lres = ins->results[0];
        } else {
            if ((pir_inst_effects(mod, fn, ins) & PIR_EFF_PURE_HOISTABLE) == 0u ||
                ins->results[1] != PIR_INVALID_ID) {
                return false;
            }
            if (lres != PIR_INVALID_ID && val_used_in_inst(ins, lres)) {
                return false;
            }
        }
    }
    if (lidx == UINT32_MAX) return false;
    *load_idx_out = lidx;
    return true;
}

static bool try_sink_diamond_load(PirModule *mod, PirFunction *fn, const PirCfg *cfg,
                                  PirBlockId b, PirBlockId t0, PirBlockId t1) {
    const PirBlock *tb = &fn->blocks.data[t0];
    const PirBlock *fb = &fn->blocks.data[t1];
    if (tb->params.len != 0u || fb->params.len != 0u) return false;
    if (tb->insts.len < 2u || tb->insts.len > 6u || fb->insts.len < 2u || fb->insts.len > 6u) {
        return false;
    }
    uint32_t nt = tb->insts.len - 1u;
    uint32_t nf = fb->insts.len - 1u;
    const PirInst *tjmp = &fn->insts.data[tb->insts.data[nt]];
    const PirInst *fjmp = &fn->insts.data[fb->insts.data[nf]];
    if (tjmp->op != PIR_OP_JMP || fjmp->op != PIR_OP_JMP) return false;
    PirBlockId mblk = tjmp->targets[0].target;
    if (mblk != fjmp->targets[0].target || mblk == b || mblk == 0u ||
        mblk == t0 || mblk == t1 || mblk >= cfg->num_blocks) {
        return false;
    }
    uint32_t nparams = fn->blocks.data[mblk].params.len;
    if (nparams == 0u || nparams > 4u ||
        tjmp->targets[0].arg_count != nparams || fjmp->targets[0].arg_count != nparams) {
        return false;
    }

    uint32_t lt_idx = UINT32_MAX, lf_idx = UINT32_MAX;
    if (!scan_diamond_load_arm(mod, fn, tb, &lt_idx) ||
        !scan_diamond_load_arm(mod, fn, fb, &lf_idx)) {
        return false;
    }
    const PirInst *ld_t = &fn->insts.data[tb->insts.data[lt_idx]];
    const PirInst *ld_f = &fn->insts.data[fb->insts.data[lf_idx]];
    if (!pir_type_eq(ld_t->ty, ld_f->ty) || ld_t->align != ld_f->align ||
        ld_t->flags != ld_f->flags) {
        return false;
    }
    PirOperand ptr_t = ld_t->operands[0];
    PirOperand ptr_f = ld_f->operands[0];
    if (pir_op_is_tls_sym(mod, &ptr_t) || pir_op_is_tls_sym(mod, &ptr_f)) return false;
    PirType pt_t = (ptr_t.kind == PIR_OPER_VAL && ptr_t.u.val < fn->values.len)
                   ? fn->values.data[ptr_t.u.val].type : ptr_t.type;
    PirType pt_f = (ptr_f.kind == PIR_OPER_VAL && ptr_f.u.val < fn->values.len)
                   ? fn->values.data[ptr_f.u.val].type : ptr_f.type;
    if (pt_t.kind != PIR_TYPE_SCALAR || pt_t.u.scalar != PIR_SCALAR_PTR || !pir_type_eq(pt_t, pt_f)) {
        return false;
    }
    if ((ptr_t.kind == PIR_OPER_SYM || ptr_f.kind == PIR_OPER_SYM) && pt_t.addrspace != 0u) {
        return false;
    }

    PirValueId ld_t_res = ld_t->results[0];
    PirValueId ld_f_res = ld_f->results[0];
    bool has_load_pair = false;
    for (uint32_t k = 0u; k < nparams; ++k) {
        PirOperand ta = tjmp->targets[0].args[k];
        PirOperand fa = fjmp->targets[0].args[k];
        bool is_t_ld = (ta.kind == PIR_OPER_VAL && ta.u.val == ld_t_res);
        bool is_f_ld = (fa.kind == PIR_OPER_VAL && fa.u.val == ld_f_res);
        if (is_t_ld && is_f_ld) {
            has_load_pair = true;
            continue;
        }
        if (pir_operand_eq_exact(ta, fa)) continue;
        if (fn->values.data[fn->blocks.data[mblk].params.data[k]].type.kind != PIR_TYPE_SCALAR ||
            ta.kind == PIR_OPER_SYM || fa.kind == PIR_OPER_SYM) {
            return false;
        }
    }
    if (!has_load_pair) return false;

    PirType load_ty     = ld_t->ty;
    uint32_t load_align = ld_t->align;
    uint32_t load_flags = ld_t->flags;
    PirBranchTarget t_bt = clone_branch_target(mod, tjmp->targets[0]);
    PirBranchTarget f_bt = clone_branch_target(mod, fjmp->targets[0]);
    const PirInst *bterm = &fn->insts.data[fn->blocks.data[b].insts.data[fn->blocks.data[b].insts.len - 1u]];
    PirOperand cond_op = bterm->operands[0];
    uint32_t sline = bterm->src_line;
    uint32_t sloc  = bterm->loc_idx;

    /* Factor shared ptr_add(base_t, off) / ptr_add(base_f, off) into
     * ptr_add(select(cond, base_t, base_f), off) so backends fold [base, off] addressing. */
    bool factored_ptr_add = false;
    PirOperand pa_bt, pa_bf, pa_off;
    PirType pa_idx_ty;
    memset(&pa_bt, 0, sizeof(pa_bt));
    memset(&pa_bf, 0, sizeof(pa_bf));
    memset(&pa_off, 0, sizeof(pa_off));
    memset(&pa_idx_ty, 0, sizeof(pa_idx_ty));
    if (nt == 2u && nf == 2u && lt_idx == 1u && lf_idx == 1u &&
        ptr_t.kind == PIR_OPER_VAL && ptr_f.kind == PIR_OPER_VAL) {
        const PirInst *pt_ins = &fn->insts.data[tb->insts.data[0]];
        const PirInst *pf_ins = &fn->insts.data[fb->insts.data[0]];
        if (pt_ins->op == PIR_OP_PTR_ADD && pf_ins->op == PIR_OP_PTR_ADD &&
            pt_ins->operand_count == 2u && pf_ins->operand_count == 2u &&
            pt_ins->results[0] == ptr_t.u.val && pf_ins->results[0] == ptr_f.u.val &&
            pir_type_eq(pt_ins->ty, pf_ins->ty) &&
            pir_operand_eq_exact(pt_ins->operands[1], pf_ins->operands[1]) &&
            !pir_op_is_tls_sym(mod, &pt_ins->operands[0]) &&
            !pir_op_is_tls_sym(mod, &pf_ins->operands[0])) {
            bool used_elsewhere = false;
            for (uint32_t k = 0u; k < nparams; ++k) {
                PirOperand ta = t_bt.args[k];
                PirOperand fa = f_bt.args[k];
                if ((ta.kind == PIR_OPER_VAL && ta.u.val == ptr_t.u.val) ||
                    (fa.kind == PIR_OPER_VAL && fa.u.val == ptr_f.u.val)) {
                    used_elsewhere = true;
                    break;
                }
            }
            if (!used_elsewhere) {
                pa_bt     = pt_ins->operands[0];
                pa_bf     = pf_ins->operands[0];
                pa_off    = pt_ins->operands[1];
                pa_idx_ty = pt_ins->ty;
                factored_ptr_add = true;
            }
        }
    }

    fn->blocks.data[b].insts.len--;
    if (!factored_ptr_add) {
        hoist_spec_range(fn, b, t0, 0u, nt, lt_idx);
        hoist_spec_range(fn, b, t1, 0u, nf, lf_idx);
    } else {
        ptr_t = pa_bt;
        ptr_f = pa_bf;
    }

    if (ptr_t.kind == PIR_OPER_SYM) {
        PirValueId av = pir_fn_new_val(mod, fn, "dla", pt_t, b, PIR_INVALID_ID, 0u);
        PirInst ai = pir_make_inst(PIR_OP_ADDR, pt_t, sline, sloc);
        ai.operands = pir_alloc_ops(mod, 1u);
        ai.operands[0] = ptr_t;
        ai.operand_count = 1u;
        ai.results[0] = av;
        pir_fn_append_inst(fn, &fn->blocks.data[b].insts, ai);
        ptr_t = pir_op_val(av, pt_t);
    }
    if (ptr_f.kind == PIR_OPER_SYM) {
        PirValueId av = pir_fn_new_val(mod, fn, "dla", pt_f, b, PIR_INVALID_ID, 0u);
        PirInst ai = pir_make_inst(PIR_OP_ADDR, pt_f, sline, sloc);
        ai.operands = pir_alloc_ops(mod, 1u);
        ai.operands[0] = ptr_f;
        ai.operand_count = 1u;
        ai.results[0] = av;
        pir_fn_append_inst(fn, &fn->blocks.data[b].insts, ai);
        ptr_f = pir_op_val(av, pt_f);
    }

    PirOperand load_ptr = ptr_t;
    if (!pir_operand_eq_exact(ptr_t, ptr_f)) {
        PirValueId sp = pir_fn_new_val(mod, fn, "dlp", pt_t, b, PIR_INVALID_ID, 0u);
        PirInst sel = pir_make_inst(PIR_OP_SELECT, pt_t, sline, sloc);
        sel.operands = pir_alloc_ops(mod, 3u);
        sel.operands[0] = cond_op;
        sel.operands[1] = ptr_t;
        sel.operands[2] = ptr_f;
        sel.operand_count = 3u;
        sel.results[0] = sp;
        pir_fn_append_inst(fn, &fn->blocks.data[b].insts, sel);
        load_ptr = pir_op_val(sp, pt_t);
    }
    if (factored_ptr_add) {
        PirValueId pav = pir_fn_new_val(mod, fn, "dpa", pt_t, b, PIR_INVALID_ID, 0u);
        PirInst pai = pir_make_inst(PIR_OP_PTR_ADD, pa_idx_ty, sline, sloc);
        pai.operands = pir_alloc_ops(mod, 2u);
        pai.operands[0] = load_ptr;
        pai.operands[1] = pa_off;
        pai.operand_count = 2u;
        pai.results[0] = pav;
        pir_fn_append_inst(fn, &fn->blocks.data[b].insts, pai);
        load_ptr = pir_op_val(pav, pt_t);
    }

    PirValueId lv = pir_fn_new_val(mod, fn, "dlv", load_ty, b, PIR_INVALID_ID, 0u);
    PirInst ld = pir_make_inst(PIR_OP_LOAD, load_ty, sline, sloc);
    ld.flags = load_flags;
    ld.align = load_align;
    ld.operands = pir_alloc_ops(mod, 1u);
    ld.operands[0] = load_ptr;
    ld.operand_count = 1u;
    ld.results[0] = lv;
    pir_fn_append_inst(fn, &fn->blocks.data[b].insts, ld);

    for (uint32_t k = 0u; k < nparams; ++k) {
        if (t_bt.args[k].kind == PIR_OPER_VAL && t_bt.args[k].u.val == ld_t_res) {
            t_bt.args[k] = pir_op_val(lv, load_ty);
        }
        if (f_bt.args[k].kind == PIR_OPER_VAL && f_bt.args[k].u.val == ld_f_res) {
            f_bt.args[k] = pir_op_val(lv, load_ty);
        }
    }

    fn->blocks.data[t0].insts.len = 0u;
    fn->blocks.data[t1].insts.len = 0u;
    emit_ifc_merge_jmp(mod, fn, b, mblk, cond_op, t_bt, f_bt, sline, sloc);
    return true;
}

static bool if_convert_diamonds(PirModule *mod, PirFunction *fn, const PirCfg *cfg) {
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        PirBlock *bb = &fn->blocks.data[b];
        if (bb->insts.len == 0u) continue;
        PirInstId term_id = bb->insts.data[bb->insts.len - 1u];
        PirInst *term = &fn->insts.data[term_id];
        if (term->op != PIR_OP_BR) continue;

        PirBlockId t0 = term->targets[0].target;
        PirBlockId t1 = term->targets[1].target;
        if (t0 >= fn->blocks.len || t1 >= fn->blocks.len) continue;
        /* Degenerate same-target branch `br cond, .M(a...), .M(b...)` produced by empty-block
         * forwarding -> fold directly into select(cond, a_k, b_k) + jmp .M! */
        if (t0 == t1) {
            if (t0 == 0u || t0 == b) continue;
            uint32_t nparams = fn->blocks.data[t0].params.len;
            if (nparams == 0u || nparams > 4u ||
                term->targets[0].arg_count != nparams ||
                term->targets[1].arg_count != nparams) {
                continue;
            }
            bool ok = true;
            for (uint32_t k = 0u; k < nparams; ++k) {
                if (pir_operand_eq_exact(term->targets[0].args[k], term->targets[1].args[k])) continue;
                PirType pty = fn->values.data[fn->blocks.data[t0].params.data[k]].type;
                if (pty.kind != PIR_TYPE_SCALAR ||
                    term->targets[0].args[k].kind == PIR_OPER_SYM ||
                    term->targets[1].args[k].kind == PIR_OPER_SYM) {
                    ok = false;
                    break;
                }
            }
            if (ok) {
                PirOperand cond_op = term->operands[0];
                PirBranchTarget t_bt = term->targets[0];
                PirBranchTarget f_bt = term->targets[1];
                uint32_t sline = term->src_line;
                uint32_t sloc  = term->loc_idx;
                fn->blocks.data[b].insts.len--;
                emit_ifc_merge_jmp(mod, fn, b, t0, cond_op, t_bt, f_bt, sline, sloc);
                return true;
            }
            continue;
        }

        for (int side_idx = 0; side_idx < 2; ++side_idx) {
            PirBlockId sblk = (side_idx == 0) ? t0 : t1;
            PirBlockId mblk = (side_idx == 0) ? t1 : t0;
            if (sblk == 0u || sblk == b || mblk == 0u || mblk == b) continue;
            if (cfg->preds[sblk].len != 1u || cfg->preds[sblk].data[0] != b) continue;

            const PirBlock *sb = &fn->blocks.data[sblk];
            if (sb->params.len != 0u || sb->insts.len == 0u || sb->insts.len > 6u) continue;
            uint32_t n_alu = sb->insts.len - 1u;
            const PirInst *sjmp = &fn->insts.data[sb->insts.data[n_alu]];
            if (sjmp->op != PIR_OP_JMP || sjmp->targets[0].target != mblk) continue;

            bool has_select = false;
            for (uint32_t j = 0u; j < n_alu; ++j) {
                if (fn->insts.data[sb->insts.data[j]].op == PIR_OP_SELECT) {
                    has_select = true;
                    break;
                }
            }
            bool allow_tri_cmp = (has_select && n_alu <= 5u && fn->blocks.data[mblk].params.len == 1u);
            bool alu_ok = true;
            uint32_t store_idx = UINT32_MAX;
            for (uint32_t j = 0u; j < n_alu; ++j) {
                const PirInst *sins = &fn->insts.data[sb->insts.data[j]];
                if (sins->op == PIR_OP_STORE && store_idx == UINT32_MAX &&
                    (sins->flags & PIR_FLAG_VOLATILE) == 0u &&
                    sins->ty.kind == PIR_TYPE_SCALAR && sins->operand_count == 2u &&
                    sins->operands[0].kind != PIR_OPER_SYM &&
                    sins->operands[1].kind != PIR_OPER_SYM) {
                    store_idx = j;
                } else if (!is_pure_speculatable_alu(mod, fn, sins, allow_tri_cmp)) {
                    alu_ok = false;
                    break;
                }
            }
            if (store_idx != UINT32_MAX && allow_tri_cmp) {
                for (uint32_t j = 0u; j < n_alu; ++j) {
                    if (j != store_idx && !is_pure_speculatable_alu(mod, fn, &fn->insts.data[sb->insts.data[j]], false)) {
                        alu_ok = false;
                        break;
                    }
                }
            }
            if (!alu_ok) continue;

            /* If S has a conditional store, verify B already unconditionally wrote the
             * exact same address with >= align and no intervening write/call/barrier/trap
             * (strictly UB-free & C11 data-race-free store speculation). */
            PirOperand old_store_val;
            memset(&old_store_val, 0, sizeof(old_store_val));
            PirOperand new_store_val;
            memset(&new_store_val, 0, sizeof(new_store_val));
            PirOperand store_ptr;
            memset(&store_ptr, 0, sizeof(store_ptr));
            PirType store_ty = pir_type_scalar(PIR_SCALAR_VOID);
            uint32_t store_align = 0u;
            if (store_idx != UINT32_MAX) {
                const PirInst *st = &fn->insts.data[sb->insts.data[store_idx]];
                store_ty      = st->ty;
                store_align   = st->align;
                new_store_val = st->operands[0];
                store_ptr     = st->operands[1];
                bool found_prev = false;
                for (uint32_t pj = bb->insts.len - 1u; pj > 0u; --pj) {
                    const PirInst *prev = &fn->insts.data[bb->insts.data[pj - 1u]];
                    if (prev->op == PIR_OP_STORE &&
                        (prev->flags & PIR_FLAG_VOLATILE) == 0u &&
                        prev->operand_count == 2u &&
                        pir_type_eq(prev->ty, store_ty) &&
                        prev->align >= store_align &&
                        prev->operands[0].kind != PIR_OPER_SYM &&
                        pir_operand_eq_exact(prev->operands[1], store_ptr)) {
                        old_store_val = prev->operands[0];
                        found_prev = true;
                        break;
                    }
                    uint32_t eff = pir_inst_effects(mod, fn, prev);
                    if ((eff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER |
                                PIR_EFF_REAL_CALL | PIR_EFF_MAY_TRAP)) != 0u) {
                        break;
                    }
                }
                if (!found_prev) continue;
            }

            PirBranchTarget t_bt = (side_idx == 0) ? sjmp->targets[0] : term->targets[0];
            PirBranchTarget f_bt = (side_idx == 0) ? term->targets[1] : sjmp->targets[0];
            uint32_t nparams = fn->blocks.data[mblk].params.len;
            if (t_bt.arg_count != nparams || f_bt.arg_count != nparams) continue;
            if (nparams > 4u) continue;

            bool ok = true;
            for (uint32_t k = 0u; k < nparams; ++k) {
                PirType pty = fn->values.data[fn->blocks.data[mblk].params.data[k]].type;
                if (pty.kind != PIR_TYPE_SCALAR) { ok = false; break; }
                if (t_bt.args[k].kind == PIR_OPER_SYM || f_bt.args[k].kind == PIR_OPER_SYM) {
                    ok = false;
                    break;
                }
            }
            if (!ok) continue;

            /* Pop br from B, hoist S's pure ALU insts into B, emit optional select+store,
             * emit param selects, then jmp .M. */
            PirOperand cond_op = term->operands[0];
            uint32_t sline = term->src_line;
            uint32_t sloc  = term->loc_idx;
            fn->blocks.data[b].insts.len--;
            hoist_spec_range(fn, b, sblk, 0u, n_alu, store_idx);
            fn->blocks.data[sblk].insts.len = 0u;

            if (store_idx != UINT32_MAX) {
                PirOperand st_val = new_store_val;
                if (!pir_operand_eq_exact(new_store_val, old_store_val)) {
                    PirValueId sv = pir_fn_new_val(mod, fn, "ifs", store_ty, b, PIR_INVALID_ID, 0u);
                    PirInst sel = pir_make_inst(PIR_OP_SELECT, store_ty, sline, sloc);
                    sel.operands = pir_alloc_ops(mod, 3u);
                    sel.operands[0] = cond_op;
                    sel.operands[1] = (side_idx == 0) ? new_store_val : old_store_val;
                    sel.operands[2] = (side_idx == 0) ? old_store_val : new_store_val;
                    sel.operand_count = 3u;
                    sel.results[0] = sv;
                    pir_fn_append_inst(fn, &fn->blocks.data[b].insts, sel);
                    st_val = pir_op_val(sv, store_ty);
                }
                PirInst st = pir_make_inst(PIR_OP_STORE, store_ty, sline, sloc);
                st.align         = store_align;
                st.operands      = pir_alloc_ops(mod, 2u);
                st.operands[0]   = st_val;
                st.operands[1]   = store_ptr;
                st.operand_count = 2u;
                pir_fn_append_inst(fn, &fn->blocks.data[b].insts, st);
            }

            emit_ifc_merge_jmp(mod, fn, b, mblk, cond_op, t_bt, f_bt, sline, sloc);
            return true;
        }

        /* Also handle symmetric 2-sided diamonds:
         *   B: br %cond, .T, .F  where both .T and .F have single pred B, 0..3 pure ALU insts,
         *      and both jump to the same merge block .M! */
        if (t0 != 0u && t0 != b && t1 != 0u && t1 != b &&
            cfg->preds[t0].len == 1u && cfg->preds[t0].data[0] == b &&
            cfg->preds[t1].len == 1u && cfg->preds[t1].data[0] == b) {
            const PirBlock *tb = &fn->blocks.data[t0];
            const PirBlock *fb = &fn->blocks.data[t1];
            if (tb->params.len == 0u && fb->params.len == 0u &&
                tb->insts.len >= 1u && tb->insts.len <= 4u &&
                fb->insts.len >= 1u && fb->insts.len <= 4u) {
                uint32_t nt = tb->insts.len - 1u;
                uint32_t nf = fb->insts.len - 1u;
                const PirInst *tjmp = &fn->insts.data[tb->insts.data[nt]];
                const PirInst *fjmp = &fn->insts.data[fb->insts.data[nf]];
                if (tjmp->op == PIR_OP_JMP && fjmp->op == PIR_OP_JMP &&
                    tjmp->targets[0].target == fjmp->targets[0].target &&
                    tjmp->targets[0].target != b && tjmp->targets[0].target != 0u) {
                    PirBlockId mblk = tjmp->targets[0].target;
                    uint32_t nparams = fn->blocks.data[mblk].params.len;
                    bool ok = (tjmp->targets[0].arg_count == nparams &&
                               fjmp->targets[0].arg_count == nparams &&
                               nparams <= 4u);
                    bool allow_dia_cmp = (nt + nf <= 3u && nparams <= 2u);
                    for (uint32_t j = 0u; j < nt && ok; ++j) {
                        if (!is_pure_speculatable_alu(mod, fn, &fn->insts.data[tb->insts.data[j]], allow_dia_cmp)) ok = false;
                    }
                    for (uint32_t j = 0u; j < nf && ok; ++j) {
                        if (!is_pure_speculatable_alu(mod, fn, &fn->insts.data[fb->insts.data[j]], allow_dia_cmp)) ok = false;
                    }
                    for (uint32_t k = 0u; k < nparams && ok; ++k) {
                        if (fn->values.data[fn->blocks.data[mblk].params.data[k]].type.kind != PIR_TYPE_SCALAR ||
                            tjmp->targets[0].args[k].kind == PIR_OPER_SYM ||
                            fjmp->targets[0].args[k].kind == PIR_OPER_SYM) {
                            ok = false;
                        }
                    }
                    if (ok) {
                        PirBranchTarget t_bt = tjmp->targets[0];
                        PirBranchTarget f_bt = fjmp->targets[0];
                        PirOperand cond_op   = term->operands[0];
                        uint32_t sline       = term->src_line;
                        uint32_t sloc        = term->loc_idx;
                        fn->blocks.data[b].insts.len--;
                        hoist_spec_range(fn, b, t0, 0u, nt, UINT32_MAX);
                        hoist_spec_range(fn, b, t1, 0u, nf, UINT32_MAX);
                        fn->blocks.data[t0].insts.len = 0u;
                        fn->blocks.data[t1].insts.len = 0u;
                        emit_ifc_merge_jmp(mod, fn, b, mblk, cond_op, t_bt, f_bt, sline, sloc);
                        return true;
                    }
                }
            }
            if (try_diamond_prefix_and_mem_ifc(mod, fn, b, t0, t1)) {
                return true;
            }
            if (try_sink_diamond_load(mod, fn, cfg, b, t0, t1)) {
                return true;
            }
        }
    }
    return false;
}

static PirOperand subst_blk_param_op(PirOperand op, const PirBlock *blk, const PirBranchTarget *edge) {
    if (op.kind != PIR_OPER_VAL) return op;
    for (uint32_t k = 0u; k < blk->params.len && k < edge->arg_count; ++k) {
        if (blk->params.data[k] == op.u.val) return edge->args[k];
    }
    return op;
}

/* Tail-duplicate tiny 1-arithmetic-inst + jmp latch blocks (e.g. for_inc after switch/if)
 * into their jmp-only predecessors, eliminating an extra unconditional branch per loop iter. */
static bool tail_dup_tiny_jmp_blocks(PirModule *mod, PirFunction *fn, const PirCfg *cfg) {
    for (uint32_t b = 1u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        const PirBlock *bb = &fn->blocks.data[b];
        if (bb->insts.len != 2u || bb->params.len > 8u) continue;
        uint32_t npreds = cfg->preds[b].len;
        if (npreds < 2u || npreds > 16u) continue;

        const PirInst *i0   = &fn->insts.data[bb->insts.data[0]];
        const PirInst *bjmp = &fn->insts.data[bb->insts.data[1]];
        if (bjmp->op != PIR_OP_JMP || bjmp->targets[0].target == b) continue;
        if ((i0->op != PIR_OP_ADD && i0->op != PIR_OP_SUB &&
             i0->op != PIR_OP_TRUNC && i0->op != PIR_OP_ZEXT && i0->op != PIR_OP_SEXT) ||
            i0->ty.kind != PIR_TYPE_SCALAR ||
            (i0->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
            i0->results[0] == PIR_INVALID_ID || i0->results[1] != PIR_INVALID_ID) {
            continue;
        }

        /* Ensure predecessors end in JMP B (or BR targeting B for paramless 1-cast blocks). */
        bool is_paramless_cast = (bb->params.len == 0u &&
                                  (i0->op == PIR_OP_TRUNC || i0->op == PIR_OP_ZEXT || i0->op == PIR_OP_SEXT));
        bool all_ok = true;
        for (uint32_t pi = 0u; pi < npreds; ++pi) {
            PirBlockId p = cfg->preds[b].data[pi];
            if (p == b || p >= fn->blocks.len) { all_ok = false; break; }
            const PirBlock *pb = &fn->blocks.data[p];
            if (pb->insts.len == 0u) { all_ok = false; break; }
            const PirInst *pt = &fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
            if (pt->op == PIR_OP_JMP && pt->targets[0].target == b &&
                pt->targets[0].arg_count == bb->params.len) {
                continue;
            }
            if (is_paramless_cast && pt->op == PIR_OP_BR &&
                ((pt->targets[0].target == b && pt->targets[0].arg_count == 0u) ||
                 (pt->targets[1].target == b && pt->targets[1].arg_count == 0u))) {
                continue;
            }
            all_ok = false;
            break;
        }
        if (!all_ok) continue;

        /* Ensure neither i0's result nor B's params are referenced outside B. */
        PirValueId i0_res = i0->results[0];
        bool escaped = false;
        for (uint32_t ob = 0u; ob < fn->blocks.len && !escaped; ++ob) {
            if (ob == b || !cfg->reachable[ob]) continue;
            const PirBlock *oblk = &fn->blocks.data[ob];
            for (uint32_t j = 0u; j < oblk->insts.len && !escaped; ++j) {
                const PirInst *oins = &fn->insts.data[oblk->insts.data[j]];
                for (uint32_t k = 0u; k < oins->operand_count; ++k) {
                    if (oins->operands[k].kind != PIR_OPER_VAL) continue;
                    PirValueId uv = oins->operands[k].u.val;
                    if (uv == i0_res) { escaped = true; break; }
                    for (uint32_t pk = 0u; pk < bb->params.len; ++pk) {
                        if (uv == bb->params.data[pk]) { escaped = true; break; }
                    }
                }
                for (uint32_t t = 0u; t < 2u && !escaped; ++t) {
                    for (uint32_t k = 0u; k < oins->targets[t].arg_count; ++k) {
                        if (oins->targets[t].args[k].kind != PIR_OPER_VAL) continue;
                        PirValueId uv = oins->targets[t].args[k].u.val;
                        if (uv == i0_res) { escaped = true; break; }
                        for (uint32_t pk = 0u; pk < bb->params.len; ++pk) {
                            if (uv == bb->params.data[pk]) { escaped = true; break; }
                        }
                    }
                }
                for (uint32_t sc = 0u; sc < oins->switch_case_count && !escaped; ++sc) {
                    for (uint32_t k = 0u; k < oins->switch_cases[sc].target.arg_count; ++k) {
                        if (oins->switch_cases[sc].target.args[k].kind != PIR_OPER_VAL) continue;
                        PirValueId uv = oins->switch_cases[sc].target.args[k].u.val;
                        if (uv == i0_res) { escaped = true; break; }
                        for (uint32_t pk = 0u; pk < bb->params.len; ++pk) {
                            if (uv == bb->params.data[pk]) { escaped = true; break; }
                        }
                    }
                }
            }
        }
        if (escaped) continue;

        /* Snapshot B's inst0, jmp target, and params before mutating fn->insts. */
        PirInst orig_i0   = *i0;
        PirBranchTarget dst_bt = bjmp->targets[0];
        uint32_t dst_argc = dst_bt.arg_count;
        uint32_t b_sline  = bjmp->src_line;
        uint32_t b_loc    = bjmp->loc_idx;

        for (uint32_t pi = 0u; pi < npreds; ++pi) {
            PirBlockId p = cfg->preds[b].data[pi];
            bool dup_pred = false;
            for (uint32_t pj = 0u; pj < pi; ++pj) {
                if (cfg->preds[b].data[pj] == p) { dup_pred = true; break; }
            }
            if (dup_pred) continue;
            PirBlock *pb = &fn->blocks.data[p];
            PirInstId ptid = pb->insts.data[pb->insts.len - 1u];
            PirOpcode ptop = fn->insts.data[ptid].op;
            PirBranchTarget p_edge = fn->insts.data[ptid].targets[0];
            pb->insts.len--;

            PirValueId nv = pir_fn_new_val(mod, fn, "td", orig_i0.ty, p, PIR_INVALID_ID, 0u);
            PirInst ci = pir_make_inst(orig_i0.op, orig_i0.ty, orig_i0.src_line, orig_i0.loc_idx);
            ci.flags = orig_i0.flags;
            ci.operands = pir_alloc_ops(mod, orig_i0.operand_count);
            ci.operand_count = orig_i0.operand_count;
            for (uint32_t k = 0u; k < orig_i0.operand_count; ++k) {
                ci.operands[k] = (ptop == PIR_OP_JMP)
                    ? subst_blk_param_op(orig_i0.operands[k], &fn->blocks.data[b], &p_edge)
                    : orig_i0.operands[k];
            }
            ci.results[0] = nv;
            pir_fn_append_inst(fn, &fn->blocks.data[p].insts, ci);

            PirBranchTarget new_bt;
            memset(&new_bt, 0, sizeof(new_bt));
            new_bt.target    = dst_bt.target;
            new_bt.arg_count = dst_argc;
            if (dst_argc > 0u) {
                new_bt.args = pir_alloc_ops(mod, dst_argc);
                for (uint32_t k = 0u; k < dst_argc; ++k) {
                    PirOperand a = dst_bt.args[k];
                    if (a.kind == PIR_OPER_VAL && a.u.val == i0_res) {
                        new_bt.args[k] = pir_op_val(nv, orig_i0.ty);
                    } else if (ptop == PIR_OP_JMP) {
                        new_bt.args[k] = subst_blk_param_op(a, &fn->blocks.data[b], &p_edge);
                    } else {
                        new_bt.args[k] = a;
                    }
                }
            }

            if (ptop == PIR_OP_JMP) {
                PirInst nj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), b_sline, b_loc);
                nj.targets[0] = new_bt;
                pir_fn_append_inst(fn, &fn->blocks.data[p].insts, nj);
            } else {
                PirInst *br = &fn->insts.data[ptid];
                if (br->targets[0].target == b) br->targets[0] = new_bt;
                if (br->targets[1].target == b) br->targets[1] = clone_branch_target(mod, new_bt);
                PIR_VEC_PUSH(&fn->blocks.data[p].insts, ptid);
            }
        }
        return true;
    }
    return false;
}

static uint32_t count_val_uses_in_fn(const PirFunction *fn, PirValueId v) {
    uint32_t cnt = 0u;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val == v) cnt++;
            }
            for (uint32_t t = 0u; t < 2u; ++t) {
                for (uint32_t k = 0u; k < ins->targets[t].arg_count; ++k) {
                    if (ins->targets[t].args[k].kind == PIR_OPER_VAL &&
                        ins->targets[t].args[k].u.val == v) cnt++;
                }
            }
            for (uint32_t sc = 0u; sc < ins->switch_case_count; ++sc) {
                for (uint32_t k = 0u; k < ins->switch_cases[sc].target.arg_count; ++k) {
                    if (ins->switch_cases[sc].target.args[k].kind == PIR_OPER_VAL &&
                        ins->switch_cases[sc].target.args[k].u.val == v) cnt++;
                }
            }
        }
    }
    return cnt;
}

static bool match_self_call_inst(const PirFunction *fn, const PirInst *ins) {
    return ins->op == PIR_OP_CALL &&
           ins->operand_count == 1u + fn->param_count &&
           ins->operands[0].kind == PIR_OPER_SYM &&
           ins->operands[0].u.sym.name != NULL &&
           strcmp(ins->operands[0].u.sym.name, fn->name) == 0 &&
           ins->results[1] == PIR_INVALID_ID;
}

static bool match_acc_tail_block(const PirFunction *fn, const PirBlock *blk,
                                 PirOpcode *out_op, PirOperand *out_other) {
    if (blk->insts.len < 3u) return false;
    if (fn->ret_type.kind != PIR_TYPE_SCALAR || !pir_scalar_is_int(fn->ret_type.u.scalar) ||
        fn->ret_type.u.scalar == PIR_SCALAR_I128) {
        return false;
    }
    const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
    const PirInst *comb = &fn->insts.data[blk->insts.data[blk->insts.len - 2u]];
    const PirInst *call = &fn->insts.data[blk->insts.data[blk->insts.len - 3u]];
    if (term->op != PIR_OP_RET || term->operand_count != 1u ||
        term->operands[0].kind != PIR_OPER_VAL ||
        term->operands[0].u.val != comb->results[0]) {
        return false;
    }
    if ((comb->op != PIR_OP_ADD && comb->op != PIR_OP_MUL) ||
        !pir_type_eq(comb->ty, fn->ret_type) ||
        (comb->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        comb->operand_count != 2u || comb->results[1] != PIR_INVALID_ID) {
        return false;
    }
    if (!match_self_call_inst(fn, call) || call->results[0] == PIR_INVALID_ID) return false;
    PirValueId cr = call->results[0];
    bool op0_is_c = (comb->operands[0].kind == PIR_OPER_VAL && comb->operands[0].u.val == cr);
    bool op1_is_c = (comb->operands[1].kind == PIR_OPER_VAL && comb->operands[1].u.val == cr);
    if (op0_is_c == op1_is_c) return false; /* must be used on exactly one side */
    if (count_val_uses_in_fn(fn, cr) != 1u) return false;
    if (count_val_uses_in_fn(fn, comb->results[0]) != 1u) return false;
    if (out_op)    *out_op    = comb->op;
    if (out_other) *out_other = op0_is_c ? comb->operands[1] : comb->operands[0];
    return true;
}

static bool match_direct_tail_block(const PirFunction *fn, const PirBlock *blk) {
    if (blk->insts.len < 2u) return false;
    const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
    const PirInst *call = &fn->insts.data[blk->insts.data[blk->insts.len - 2u]];
    if (!match_self_call_inst(fn, call)) return false;

    if (term->op == PIR_OP_RET) {
        bool void_ret = (term->operand_count == 0u && call->results[0] == PIR_INVALID_ID);
        bool val_ret  = (term->operand_count == 1u &&
                         term->operands[0].kind == PIR_OPER_VAL &&
                         term->operands[0].u.val == call->results[0]);
        return void_ret || val_ret;
    }
    if (term->op == PIR_OP_JMP) {
        PirBlockId dst = term->targets[0].target;
        if (dst >= fn->blocks.len) return false;
        const PirBlock *rblk = &fn->blocks.data[dst];
        if (rblk->insts.len != 1u) return false;
        const PirInst *rterm = &fn->insts.data[rblk->insts.data[0]];
        if (rterm->op != PIR_OP_RET) return false;
        if (call->results[0] == PIR_INVALID_ID) {
            return rblk->params.len == 0u && term->targets[0].arg_count == 0u &&
                   rterm->operand_count == 0u;
        }
        return rblk->params.len == 1u && term->targets[0].arg_count == 1u &&
               term->targets[0].args[0].kind == PIR_OPER_VAL &&
               term->targets[0].args[0].u.val == call->results[0] &&
               rterm->operand_count == 1u &&
               rterm->operands[0].kind == PIR_OPER_VAL &&
               rterm->operands[0].u.val == rblk->params.data[0] &&
               count_val_uses_in_fn(fn, call->results[0]) == 1u;
    }
    return false;
}

static bool eliminate_self_tail_calls(PirModule *mod, PirFunction *fn) {
    if (!fn->is_defined || fn->blocks.len == 0u || fn->is_variadic ||
        fn->linkage == PIR_LINK_WEAK ||
        fn->cabi_ret.kind != PIR_CABI_RET_NONE || !fn->name || fn->param_count > 6u) {
        return false;
    }
    for (uint32_t k = 0u; k < fn->param_count; ++k) {
        if (fn->params[k].abi_byval_size > 0u) return false;
    }
    /* Only safe when the function has no stack allocas / setjmp that could alias across iterations. */
    bool has_direct_tail = false;
    bool has_acc_tail    = false;
    PirOpcode acc_op     = PIR_OP_ADD;
    bool acc_op_set      = false;
    bool acc_conflict    = false;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_ALLOCA_DYN ||
                ins->op == PIR_OP_STACKSAVE || ins->op == PIR_OP_STACKRESTORE ||
                ins->op == PIR_OP_VA_START) {
                return false;
            }
            if (pir_call_is_returns_twice(mod, ins)) {
                return false;
            }
        }
        if (match_direct_tail_block(fn, blk)) {
            has_direct_tail = true;
        }
        PirOpcode bop = PIR_OP_ADD;
        if (match_acc_tail_block(fn, blk, &bop, NULL)) {
            if (!acc_op_set) { acc_op = bop; acc_op_set = true; }
            else if (acc_op != bop) { acc_conflict = true; }
            has_acc_tail = true;
        }
    }
    if (acc_conflict) has_acc_tail = false;
    if (!has_direct_tail && !has_acc_tail) return false;

    bool use_acc = has_acc_tail;
    uint32_t np = fn->param_count;
    uint32_t lp_argc = np + (use_acc ? 1u : 0u);
    PirBlockId body_bid = pir_fn_new_block(mod, fn, "tco_loop", fn->blocks.data[0].src_line);
    fn->blocks.data[body_bid].insts = fn->blocks.data[0].insts;

    PirValueId *new_params = np ? (PirValueId *)malloc(np * sizeof(PirValueId)) : NULL;
    if (np && !new_params) abort();

    for (uint32_t k = 0u; k < np; ++k) {
        PirType pty = fn->params[k].type;
        PirValueId bp = pir_fn_new_val(mod, fn, "tco_p", pty, body_bid, PIR_INVALID_ID, k);
        new_params[k] = bp;
        PIR_VEC_PUSH(&fn->blocks.data[body_bid].params, bp);
    }

    PirValueId acc_param = PIR_INVALID_ID;
    if (use_acc) {
        acc_param = pir_fn_new_val(mod, fn, "tco_acc", fn->ret_type, body_bid, PIR_INVALID_ID, np);
        PIR_VEC_PUSH(&fn->blocks.data[body_bid].params, acc_param);
    }

    /* Update def_block of instructions moved from blocks[0] to body_bid. */
    for (uint32_t j = 0u; j < fn->blocks.data[body_bid].insts.len; ++j) {
        PirInst *ins = &fn->insts.data[fn->blocks.data[body_bid].insts.data[j]];
        uint32_t rc = pir_inst_result_count(ins);
        for (uint32_t r = 0u; r < rc; ++r) {
            PirValueId rv = pir_inst_result(ins, r);
            if (rv != PIR_INVALID_ID) fn->values.data[rv].def_block = body_bid;
        }
    }

    /* Replace all uses of fn->params[k] across all existing blocks (1..body_bid) with new_params[k]. */
    fn->blocks.data[0].insts.data = NULL;
    fn->blocks.data[0].insts.len  = 0u;
    fn->blocks.data[0].insts.cap  = 0u;
    for (uint32_t k = 0u; k < np; ++k) {
        pir_fn_replace_val_uses(fn, fn->params[k].val_id, new_params[k]);
    }

    /* Populate new entry block[0]: jmp .tco_loop(%orig_p0, ..., [acc_init]) */
    PirInst ej = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), fn->src_line, 0u);
    ej.targets[0].target    = body_bid;
    ej.targets[0].arg_count = lp_argc;
    if (lp_argc > 0u) {
        ej.targets[0].args = pir_alloc_ops(mod, lp_argc);
        for (uint32_t k = 0u; k < np; ++k) {
            ej.targets[0].args[k] = pir_op_val(fn->params[k].val_id, fn->params[k].type);
        }
        if (use_acc) {
            uint64_t id_val = (acc_op == PIR_OP_MUL) ? 1u : 0u;
            ej.targets[0].args[np] = pir_op_imm_i(id_val, false, fn->ret_type);
        }
    }
    pir_fn_append_inst(fn, &fn->blocks.data[0].insts, ej);

    /* Pre-classify all blocks BEFORE mutating any block so rewriting an earlier block
     * (e.g., turning a 1-inst shared ret block into 2 insts) cannot perturb matching of
     * later blocks. */
    uint32_t nblks = fn->blocks.len;
    uint8_t *bkind = (uint8_t *)calloc(nblks, sizeof(uint8_t));
    PirOperand *acc_other = (PirOperand *)calloc(nblks, sizeof(PirOperand));
    if (!bkind || !acc_other) abort();

    for (uint32_t b = 1u; b < nblks; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        PirOpcode bop = PIR_OP_ADD;
        PirOperand oop;
        memset(&oop, 0, sizeof(oop));
        if (use_acc && match_acc_tail_block(fn, blk, &bop, &oop) && bop == acc_op) {
            bkind[b] = 1u;
            acc_other[b] = oop;
        } else if (match_direct_tail_block(fn, blk)) {
            bkind[b] = 2u;
        } else if (use_acc) {
            const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            if (term->op == PIR_OP_RET && term->operand_count == 1u) {
                bkind[b] = 3u;
            }
        }
    }

    /* Rewrite direct self-tail calls, accumulator self-tail calls, and base-case returns. */
    for (uint32_t b = 1u; b < nblks; ++b) {
        PirBlock *blk = &fn->blocks.data[b];
        if (bkind[b] == 1u) {
            /* Case 1: Accumulator self-tail call (`call; add/mul; ret`) */
            PirInstId cid = blk->insts.data[blk->insts.len - 3u];
            PirInst call_copy = fn->insts.data[cid];

            PirValueId nacc = pir_fn_new_val(mod, fn, "tco_a", fn->ret_type, b, PIR_INVALID_ID, 0u);
            PirInst ains = pir_make_inst(acc_op, fn->ret_type, call_copy.src_line, call_copy.loc_idx);
            ains.flags         = PIR_FLAG_WRAP;
            ains.operands      = pir_alloc_ops(mod, 2u);
            ains.operands[0]   = pir_op_val(acc_param, fn->ret_type);
            ains.operands[1]   = acc_other[b];
            ains.operand_count = 2u;
            ains.results[0]    = nacc;

            PirOperand *jargs = pir_alloc_ops(mod, lp_argc);
            for (uint32_t k = 0u; k < np; ++k) {
                PirOperand a = call_copy.operands[1u + k];
                pir_op_strip_call_meta(&a);
                jargs[k] = a;
            }
            jargs[np] = pir_op_val(nacc, fn->ret_type);

            PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID),
                                        call_copy.src_line, call_copy.loc_idx);
            jmp.targets[0].target    = body_bid;
            jmp.targets[0].arg_count = lp_argc;
            jmp.targets[0].args      = jargs;

            blk->insts.len -= 3u;
            pir_fn_append_inst(fn, &fn->blocks.data[b].insts, ains);
            pir_fn_append_inst(fn, &fn->blocks.data[b].insts, jmp);
        } else if (bkind[b] == 2u) {
            /* Case 2: Direct self-tail call (`call; ret` or `call; jmp .ret_blk`) */
            PirInstId cid = blk->insts.data[blk->insts.len - 2u];
            PirInst call_copy = fn->insts.data[cid];
            PirOperand *jargs = lp_argc ? pir_alloc_ops(mod, lp_argc) : NULL;
            for (uint32_t k = 0u; k < np; ++k) {
                PirOperand a = call_copy.operands[1u + k];
                pir_op_strip_call_meta(&a);
                jargs[k] = a;
            }
            if (use_acc) jargs[np] = pir_op_val(acc_param, fn->ret_type);
            PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID),
                                        call_copy.src_line, call_copy.loc_idx);
            jmp.targets[0].target    = body_bid;
            jmp.targets[0].arg_count = lp_argc;
            jmp.targets[0].args      = jargs;
            blk->insts.len -= 2u;
            pir_fn_append_inst(fn, &fn->blocks.data[b].insts, jmp);
        } else if (bkind[b] == 3u) {
            /* Case 3: Base-case `ret %v` when using accumulator -> combine `%v` with `%tco_acc`! */
            PirInstId tid = blk->insts.data[blk->insts.len - 1u];
            PirInst term_copy = fn->insts.data[tid];
            PirValueId fin = pir_fn_new_val(mod, fn, "tco_r", fn->ret_type, b, PIR_INVALID_ID, 0u);
            PirInst comb = pir_make_inst(acc_op, fn->ret_type, term_copy.src_line, term_copy.loc_idx);
            comb.flags         = PIR_FLAG_WRAP;
            comb.operands      = pir_alloc_ops(mod, 2u);
            comb.operands[0]   = term_copy.operands[0];
            comb.operands[1]   = pir_op_val(acc_param, fn->ret_type);
            comb.operand_count = 2u;
            comb.results[0]    = fin;

            PirInst nret = pir_make_inst(PIR_OP_RET, fn->ret_type, term_copy.src_line, term_copy.loc_idx);
            nret.operands      = pir_alloc_ops(mod, 1u);
            nret.operands[0]   = pir_op_val(fin, fn->ret_type);
            nret.operand_count = 1u;

            blk->insts.len -= 1u;
            pir_fn_append_inst(fn, &fn->blocks.data[b].insts, comb);
            pir_fn_append_inst(fn, &fn->blocks.data[b].insts, nret);
        }
    }

    free(acc_other);
    free(bkind);
    free(new_params);
    return true;
}

static bool simplify_hints_and_noreturn(PirModule *mod, PirFunction *fn) {
    bool changed = false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        PirBlock *blk = &fn->blocks.data[b];
        uint32_t out_n = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if ((ins->op == PIR_OP_TRAP_IF || ins->op == PIR_OP_ASSUME) &&
                ins->operand_count == 1u) {
                uint64_t cv = 0u;
                if (pir_op_const_int(fn, ins->operands[0], &cv)) {
                    cv &= 0xFFu;
                    if (ins->op == PIR_OP_TRAP_IF && cv == 0u) {
                        changed = true;
                        continue; /* trap_if 0 -> no-op */
                    }
                    if (ins->op == PIR_OP_ASSUME && cv != 0u) {
                        changed = true;
                        continue; /* assume 1 -> no-op */
                    }
                    if (ins->op == PIR_OP_TRAP_IF && cv != 0u) {
                        uint32_t ln = ins->src_line, lc = ins->loc_idx;
                        blk->insts.len = out_n;
                        PirInst tr = pir_make_inst(PIR_OP_TRAP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
                        pir_fn_append_inst(fn, &blk->insts, tr);
                        changed = true;
                        goto next_blk;
                    }
                }
            }
            blk->insts.data[out_n++] = iid;
            if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT) &&
                j + 1u < blk->insts.len) {
                uint32_t cattrs = 0u;
                if (ins->sig_id < mod->sigs.len) {
                    cattrs = mod->sigs.data[ins->sig_id].attrs;
                } else if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
                           ins->operands[0].kind == PIR_OPER_SYM &&
                           ins->operands[0].u.sym.is_func &&
                           ins->operands[0].u.sym.id < mod->funcs.len) {
                    cattrs = mod->funcs.data[ins->operands[0].u.sym.id].attrs;
                }
                if ((cattrs & PIR_FATTR_NORETURN) != 0u) {
                    if (j + 2u == blk->insts.len &&
                        fn->insts.data[blk->insts.data[j + 1u]].op == PIR_OP_UNREACHABLE) {
                        blk->insts.data[out_n++] = blk->insts.data[j + 1u];
                        blk->insts.len = out_n;
                        goto next_blk;
                    }
                    uint32_t ln = ins->src_line, lc = ins->loc_idx;
                    blk->insts.len = out_n;
                    PirInst unr = pir_make_inst(PIR_OP_UNREACHABLE, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
                    pir_fn_append_inst(fn, &blk->insts, unr);
                    changed = true;
                    goto next_blk;
                }
            }
        }
        blk->insts.len = out_n;
    next_blk:;
    }
    return changed;
}

static bool eval_const_bool_block(const PirFunction *fn, PirBlockId m, uint32_t param_idx,
                                  uint64_t pval, bool *out_taken) {
    const PirBlock *mb = &fn->blocks.data[m];
    if (param_idx >= mb->params.len || mb->insts.len == 0u || mb->insts.len > 3u) return false;
    PirValueId cur_v = mb->params.data[param_idx];
    PirType cur_ty = fn->values.data[cur_v].type;
    if (cur_ty.kind != PIR_TYPE_SCALAR || !pir_scalar_is_int(cur_ty.u.scalar)) return false;
    uint32_t cur_bits = pir_scalar_bits(cur_ty.u.scalar, 8u);
    if (cur_bits == 0u || cur_bits > 64u) return false;
    uint64_t cur_val = (cur_bits == 64u) ? pval : (pval & ((UINT64_C(1) << cur_bits) - 1u));

    for (uint32_t j = 0u; j + 1u < mb->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[mb->insts.data[j]];
        if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return false;
        if ((ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT || ins->op == PIR_OP_TRUNC) &&
            ins->operand_count == 1u && ins->operands[0].kind == PIR_OPER_VAL &&
            ins->operands[0].u.val == cur_v && ins->ty.kind == PIR_TYPE_SCALAR &&
            pir_scalar_is_int(ins->ty.u.scalar)) {
            uint32_t db = pir_scalar_bits(ins->ty.u.scalar, 8u);
            if (db == 0u || db > 64u) return false;
            uint64_t dmask = (db == 64u) ? UINT64_MAX : ((UINT64_C(1) << db) - 1u);
            if (ins->op == PIR_OP_SEXT && cur_bits < 64u && (cur_val & (UINT64_C(1) << (cur_bits - 1u)))) {
                cur_val = (cur_val | ~((UINT64_C(1) << cur_bits) - 1u)) & dmask;
            } else {
                cur_val &= dmask;
            }
            cur_v    = ins->results[0];
            cur_bits = db;
            continue;
        }
        if ((ins->op == PIR_OP_CMP_NE || ins->op == PIR_OP_CMP_EQ) &&
            ins->operand_count == 2u && ins->ty.kind == PIR_TYPE_SCALAR &&
            pir_scalar_is_int(ins->ty.u.scalar)) {
            uint64_t c = 0u;
            bool matched = false;
            if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val == cur_v &&
                pir_op_const_int(fn, ins->operands[1], &c)) {
                matched = true;
            } else if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val == cur_v &&
                       pir_op_const_int(fn, ins->operands[0], &c)) {
                matched = true;
            }
            if (!matched) return false;
            uint64_t cmask = (cur_bits == 64u) ? UINT64_MAX : ((UINT64_C(1) << cur_bits) - 1u);
            bool eq = ((cur_val & cmask) == (c & cmask));
            cur_val  = (ins->op == PIR_OP_CMP_EQ) ? (eq ? 1u : 0u) : (eq ? 0u : 1u);
            cur_v    = ins->results[0];
            cur_bits = 8u;
            continue;
        }
        return false;
    }

    const PirInst *mterm = &fn->insts.data[mb->insts.data[mb->insts.len - 1u]];
    if (mterm->op != PIR_OP_BR || mterm->operands[0].kind != PIR_OPER_VAL ||
        mterm->operands[0].u.val != cur_v) {
        return false;
    }
    *out_taken = ((cur_val & 0xFFu) != 0u);
    return true;
}

/* Jump-thread constant arguments into 1..8-param boolean merge blocks (e.g. short-circuit
 * && / || .land_end and multi-value flag+payload merges like luaV_fastget / tonumberns). */
static bool thread_const_param_branches(PirModule *mod, PirFunction *fn, const PirCfg *cfg) {
    bool changed = false;
    PirDom dom;
    bool dom_built = false;

    for (uint32_t m = 1u; m < fn->blocks.len; ++m) {
        if (!cfg->reachable[m]) continue;
        const PirBlock *mb = &fn->blocks.data[m];
        uint32_t nparams = mb->params.len;
        if (nparams == 0u || nparams > 8u || mb->insts.len == 0u || mb->insts.len > 3u) continue;
        const PirInst *mterm = &fn->insts.data[mb->insts.data[mb->insts.len - 1u]];
        if (mterm->op != PIR_OP_BR) continue;
        PirBlockId t0 = mterm->targets[0].target;
        PirBlockId t1 = mterm->targets[1].target;
        if (t0 == m || t1 == m || t0 == t1) continue;

        uint32_t k_cond = UINT32_MAX;
        for (uint32_t pk = 0u; pk < nparams; ++pk) {
            bool dummy = false;
            if (eval_const_bool_block(fn, m, pk, 0u, &dummy)) {
                k_cond = pk;
                break;
            }
        }
        if (k_cond == UINT32_MAX) continue;

        /* Non-terminator inst results in m must never escape m or enter m's target args.
         * Block params of m may either (a) have zero external uses outside m (except target
         * args, which we substitute), OR (b) have ALL external uses strictly dominated by
         * one single-pred successor other_blk, in which case we ONLY thread edges targeting
         * the opposite side so m remains the sole dominator of other_blk. */
        PirValueId mres[2];
        uint32_t nres = 0u;
        for (uint32_t j = 0u; j + 1u < mb->insts.len; ++j) {
            mres[nres++] = fn->insts.data[mb->insts.data[j]].results[0];
        }
        bool escaped = false;
        for (uint32_t k = 0u; k < nres && !escaped; ++k) {
            if (val_used_in_ops(mterm->targets[0].args, mterm->targets[0].arg_count, mres[k]) ||
                val_used_in_ops(mterm->targets[1].args, mterm->targets[1].arg_count, mres[k])) {
                escaped = true;
            }
        }
        bool any_param_ext = false;
        bool all_dom_t0 = (t0 < cfg->num_blocks && cfg->preds[t0].len == 1u && cfg->preds[t0].data[0] == m);
        bool all_dom_t1 = (t1 < cfg->num_blocks && cfg->preds[t1].len == 1u && cfg->preds[t1].data[0] == m);
        for (uint32_t ob = 0u; ob < fn->blocks.len && !escaped; ++ob) {
            if (!cfg->reachable[ob] || ob == m) continue;
            const PirBlock *oblk = &fn->blocks.data[ob];
            for (uint32_t j = 0u; j < oblk->insts.len && !escaped; ++j) {
                const PirInst *oins = &fn->insts.data[oblk->insts.data[j]];
                for (uint32_t k = 0u; k < nres; ++k) {
                    if (val_used_in_inst(oins, mres[k])) { escaped = true; break; }
                }
                if (escaped) break;
                for (uint32_t pk = 0u; pk < nparams; ++pk) {
                    if (val_used_in_inst(oins, mb->params.data[pk])) {
                        any_param_ext = true;
                        if (!all_dom_t0 && !all_dom_t1) {
                            escaped = true;
                            break;
                        }
                        if (!dom_built) {
                            pir_dom_build(&dom, cfg);
                            dom_built = true;
                        }
                        if (all_dom_t0 && !pir_dom_dominates(&dom, t0, ob)) all_dom_t0 = false;
                        if (all_dom_t1 && !pir_dom_dominates(&dom, t1, ob)) all_dom_t1 = false;
                        if (!all_dom_t0 && !all_dom_t1) {
                            escaped = true;
                            break;
                        }
                    }
                }
            }
        }
        if (escaped) continue;

        int allowed_side = -1;
        if (any_param_ext) {
            if (all_dom_t0)      allowed_side = 1;
            else if (all_dom_t1) allowed_side = 0;
            else continue;
        }

        bool m_changed = false;
        for (uint32_t pi = 0u; pi < cfg->preds[m].len; ++pi) {
            PirBlockId pb = cfg->preds[m].data[pi];
            if (pb == m || !cfg->reachable[pb]) continue;
            const PirBlock *pblk = &fn->blocks.data[pb];
            if (pblk->insts.len == 0u) continue;
            PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
            uint32_t ntg = (pterm->op == PIR_OP_JMP) ? 1u : (pterm->op == PIR_OP_BR) ? 2u : 0u;
            for (uint32_t t = 0u; t < ntg; ++t) {
                PirBranchTarget *bt = &pterm->targets[t];
                if (bt->target != m || bt->arg_count != nparams) continue;
                uint64_t cv = 0u;
                bool taken = false;
                if (!pir_op_const_int(fn, bt->args[k_cond], &cv)) continue;
                if (!eval_const_bool_block(fn, m, k_cond, cv, &taken)) continue;
                int side = taken ? 0 : 1;
                if (allowed_side >= 0 && side != allowed_side) continue;
                const PirBranchTarget *dst = &mterm->targets[side];
                *bt = subst_branch_target_params(mod, dst, mb->params.data, nparams, bt->args);
                m_changed = true;
                changed = true;
            }
        }
        if (m_changed) break; /* Rebuild CFG/dom cleanly before threading further blocks. */
    }

    if (dom_built) pir_dom_destroy(&dom);
    return changed;
}

void pir_opt_simplify_cfg(PirModule *mod, PirFunction *fn) {
    if (fn->blocks.len == 0u) return;
    (void)simplify_hints_and_noreturn(mod, fn);
    {
        PirCfg init_cfg;
        pir_cfg_build(&init_cfg, fn);
        (void)prune_unreachable_blocks(fn, &init_cfg);
        pir_cfg_destroy(&init_cfg);
    }
    (void)eliminate_self_tail_calls(mod, fn);
    for (uint32_t iter = 0u; iter < 1024u; ++iter) {
        bool changed = false;
        if (fold_const_terminators(fn)) changed = true;

        PirCfg cfg;
        pir_cfg_build(&cfg, fn);
        if (prune_unreachable_blocks(fn, &cfg)) {
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (if_convert_diamonds(mod, fn, &cfg)) {
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (merge_single_pred(mod, fn, &cfg)) {
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (tail_dup_tiny_jmp_blocks(mod, fn, &cfg)) {
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (thread_const_param_branches(mod, fn, &cfg)) {
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (thread_empty_jumps(mod, fn, &cfg)) {
            changed = true;
        }
        pir_cfg_destroy(&cfg);
        if (!changed) break;
    }
    /* Always prune any blocks emptied on the final iteration (e.g., if the cap was hit). */
    {
        PirCfg final_cfg;
        pir_cfg_build(&final_cfg, fn);
        (void)prune_unreachable_blocks(fn, &final_cfg);
        pir_cfg_destroy(&final_cfg);
    }
}

static void split_one_edge(PirModule *mod, PirFunction *fn, PirInstId term_id,
                           int slot_kind, uint32_t idx, PirBlockId dest) {
    PirBlockId e = pir_fn_new_block(mod, fn, "edge", fn->insts.data[term_id].src_line);

    PirBranchTarget *bt = NULL;
    if (slot_kind == 0) {
        bt = &fn->insts.data[term_id].targets[idx];
    } else {
        bt = &fn->insts.data[term_id].switch_cases[idx].target;
    }

    PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID),
                                fn->insts.data[term_id].src_line, 0u);
    jmp.targets[0].target    = dest;
    jmp.targets[0].args      = bt->args;
    jmp.targets[0].arg_count = bt->arg_count;

    bt->target    = e;
    bt->args      = NULL;
    bt->arg_count = 0u;

    pir_fn_append_inst(fn, &fn->blocks.data[e].insts, jmp);
}

void pir_opt_edge_split(PirModule *mod, PirFunction *fn) {
    if (fn->blocks.len == 0u) return;
    PirCfg cfg;
    pir_cfg_build(&cfg, fn);

    uint32_t orig_n = fn->blocks.len;
    for (uint32_t a = 0u; a < orig_n; ++a) {
        if (!cfg.reachable[a]) continue;
        PirBlock *ba = &fn->blocks.data[a];
        if (ba->insts.len == 0u) continue;
        PirInstId term_id = ba->insts.data[ba->insts.len - 1u];
        PirOpcode op = fn->insts.data[term_id].op;

        if (op == PIR_OP_BR) {
            for (uint32_t s = 0u; s < 2u; ++s) {
                PirBlockId dst = fn->insts.data[term_id].targets[s].target;
                if (dst < orig_n && cfg.preds[dst].len > 1u) {
                    split_one_edge(mod, fn, term_id, 0, s, dst);
                }
            }
        } else if (op == PIR_OP_SWITCH && fn->insts.data[term_id].switch_case_count > 0u) {
            PirBlockId def_dst = fn->insts.data[term_id].targets[0].target;
            if (def_dst < orig_n && cfg.preds[def_dst].len > 1u) {
                split_one_edge(mod, fn, term_id, 0, 0u, def_dst);
            }
            uint32_t nc = fn->insts.data[term_id].switch_case_count;
            for (uint32_t c = 0u; c < nc; ++c) {
                PirBlockId cdst = fn->insts.data[term_id].switch_cases[c].target.target;
                if (cdst < orig_n && cfg.preds[cdst].len > 1u) {
                    split_one_edge(mod, fn, term_id, 1, c, cdst);
                }
            }
        }
    }

    pir_cfg_destroy(&cfg);
}

/* =========================================================================
 * General Single-Body Loop Rotation (Top-Tested -> Bottom-Tested)
 * =========================================================================
 * Transforms:
 *   H(%h...): <0..3 pure cmp/alu>; br %c, .B, .E(exit_args)
 *   B:        <body>; jmp .H(next_args)
 * into:
 *   H(%h...): <0..3 pure cmp/alu>; br %c, .B(%h...), .E(exit_args)
 *   B(%b...): <body[h->b]>; <cloned cmp/alu[h->next]>; br %c', .B(next_args), .E(exit_args[h->next])
 * Eliminating 1 unconditional branch per inner-loop iteration!
 */

static bool val_used_in_ops(const PirOperand *ops, uint32_t n, PirValueId v) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL && ops[i].u.val == v) return true;
    }
    return false;
}

static bool val_used_in_inst(const PirInst *ins, PirValueId v) {
    if (val_used_in_ops(ins->operands, ins->operand_count, v)) return true;
    if (val_used_in_ops(ins->targets[0].args, ins->targets[0].arg_count, v)) return true;
    if (val_used_in_ops(ins->targets[1].args, ins->targets[1].arg_count, v)) return true;
    for (uint32_t sc = 0u; sc < ins->switch_case_count; ++sc) {
        if (val_used_in_ops(ins->switch_cases[sc].target.args,
                            ins->switch_cases[sc].target.arg_count, v)) {
            return true;
        }
    }
    return false;
}

static void replace_val_in_ops(PirOperand *ops, uint32_t n, PirValueId old_v, PirValueId new_v) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL && ops[i].u.val == old_v) {
            ops[i].u.val = new_v;
        }
    }
}

static void replace_val_in_block(PirFunction *fn, PirBlockId bid, PirValueId old_v, PirValueId new_v) {
    const PirBlock *blk = &fn->blocks.data[bid];
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        replace_val_in_ops(ins->operands, ins->operand_count, old_v, new_v);
        replace_val_in_ops(ins->targets[0].args, ins->targets[0].arg_count, old_v, new_v);
        replace_val_in_ops(ins->targets[1].args, ins->targets[1].arg_count, old_v, new_v);
        for (uint32_t sc = 0u; sc < ins->switch_case_count; ++sc) {
            replace_val_in_ops(ins->switch_cases[sc].target.args,
                               ins->switch_cases[sc].target.arg_count, old_v, new_v);
        }
    }
}

static PirOperand map_rot_op(PirOperand op,
                             const PirValueId *h_params, const PirValueId *next_vals, uint32_t nparams,
                             const PirValueId *h_res, const PirValueId *c_res, uint32_t n_alu) {
    if (op.kind != PIR_OPER_VAL) return op;
    for (uint32_t k = 0u; k < nparams; ++k) {
        if (op.u.val == h_params[k]) {
            op.u.val = next_vals[k];
            return op;
        }
    }
    for (uint32_t m = 0u; m < n_alu; ++m) {
        if (op.u.val == h_res[m]) {
            op.u.val = c_res[m];
            return op;
        }
    }
    return op;
}

static bool try_rotate_one_loop(PirModule *mod, PirFunction *fn, const PirCfg *cfg, const PirDom *dom) {
    for (uint32_t h = 1u; h < fn->blocks.len; ++h) {
        if (!cfg->reachable[h] || cfg->preds[h].len < 2u) continue;
        const PirBlock *hb = &fn->blocks.data[h];
        if (hb->insts.len == 0u || hb->insts.len > 6u || hb->params.len > 8u) continue;

        uint32_t n_alu = hb->insts.len - 1u;
        const PirInst *hterm = &fn->insts.data[hb->insts.data[n_alu]];
        if (hterm->op != PIR_OP_BR) continue;

        bool alu_ok = true;
        uint32_t n_loads = 0u;
        for (uint32_t j = 0u; j < n_alu; ++j) {
            const PirInst *hi = &fn->insts.data[hb->insts.data[j]];
            if (is_pure_speculatable_alu(mod, fn, hi, true)) continue;
            if (hi->op == PIR_OP_LOAD && (hi->flags & PIR_FLAG_VOLATILE) == 0u &&
                hi->ty.kind == PIR_TYPE_SCALAR &&
                hi->results[0] != PIR_INVALID_ID && hi->results[1] == PIR_INVALID_ID &&
                n_loads == 0u) {
                n_loads++;
                continue;
            }
            alu_ok = false;
            break;
        }
        if (!alu_ok) continue;

        /* Find the unique backedge latch L (predecessor of H dominated by H). */
        PirBlockId latch = PIR_INVALID_ID;
        bool multi_latch = false;
        for (uint32_t pi = 0u; pi < cfg->preds[h].len; ++pi) {
            PirBlockId p = cfg->preds[h].data[pi];
            if (pir_dom_dominates(dom, h, p)) {
                if (latch != PIR_INVALID_ID) { multi_latch = true; break; }
                latch = p;
            }
        }
        if (multi_latch || latch == PIR_INVALID_ID || latch == h) continue;

        const PirBlock *lb = &fn->blocks.data[latch];
        if (lb->insts.len == 0u) continue;
        const PirInst *lterm = &fn->insts.data[lb->insts.data[lb->insts.len - 1u]];
        if (lterm->op != PIR_OP_JMP || lterm->targets[0].target != h) continue;
        uint32_t nparams = hb->params.len;
        if (lterm->targets[0].arg_count != nparams) continue;

        for (int body_side = 0; body_side < 2; ++body_side) {
            int exit_side = 1 - body_side;
            PirBlockId b = hterm->targets[body_side].target;
            PirBlockId e = hterm->targets[exit_side].target;
            if (b == 0u || b == h || b == e || b >= fn->blocks.len) continue;
            if (e == 0u || e == h || e >= fn->blocks.len) continue;
            if (hterm->targets[body_side].arg_count != 0u) continue;
            if (cfg->preds[b].len != 1u || cfg->preds[b].data[0] != h) continue;
            if (!pir_dom_dominates(dom, b, latch)) continue;
            if (fn->blocks.data[b].params.len != 0u || fn->blocks.data[b].insts.len == 0u) continue;

            /* Check 1: H's instruction results and block params used outside {H} U dom(B) may be
             *          threaded through new params on E when E has H as its sole pred.
             *          Results used inside dom(B) (e.g. header zext/sext) are threaded as params on B. */
            bool escaped = false;
            bool param_ext_used[8] = { false, false, false, false, false, false, false, false };
            bool alu_ext_used[6]   = { false, false, false, false, false, false };
            bool alu_in_b[6]       = { false, false, false, false, false, false };
            uint32_t n_ext_params  = 0u;
            uint32_t n_ext_alu     = 0u;
            uint32_t n_alu_in_b    = 0u;
            bool e_single_pred = (cfg->preds[e].len == 1u && cfg->preds[e].data[0] == h);
            PirValueId h_res[6];
            for (uint32_t j = 0u; j < n_alu; ++j) {
                h_res[j] = fn->insts.data[hb->insts.data[j]].results[0];
                if (val_used_in_ops(hterm->targets[exit_side].args,
                                    hterm->targets[exit_side].arg_count, h_res[j])) {
                    escaped = true;
                    break;
                }
            }
            for (uint32_t ob = 0u; ob < fn->blocks.len && !escaped; ++ob) {
                if (!cfg->reachable[ob] || ob == h) continue;
                bool in_body = pir_dom_dominates(dom, b, ob);
                const PirBlock *oblk = &fn->blocks.data[ob];
                for (uint32_t j = 0u; j < oblk->insts.len && !escaped; ++j) {
                    const PirInst *oins = &fn->insts.data[oblk->insts.data[j]];
                    for (uint32_t m = 0u; m < n_alu; ++m) {
                        if (val_used_in_inst(oins, h_res[m])) {
                            if (in_body) {
                                if (!alu_in_b[m]) {
                                    alu_in_b[m] = true;
                                    n_alu_in_b++;
                                }
                            } else {
                                if (!e_single_pred) {
                                    escaped = true;
                                    break;
                                }
                                if (!alu_ext_used[m]) {
                                    alu_ext_used[m] = true;
                                    n_ext_alu++;
                                }
                            }
                        }
                    }
                    if (!escaped && !in_body) {
                        for (uint32_t pk = 0u; pk < nparams; ++pk) {
                            if (val_used_in_inst(oins, hb->params.data[pk])) {
                                if (!e_single_pred) {
                                    escaped = true;
                                    break;
                                }
                                if (!param_ext_used[pk]) {
                                    param_ext_used[pk] = true;
                                    n_ext_params++;
                                }
                            }
                        }
                    }
                }
            }
            if (escaped || nparams + n_alu_in_b > 8u) continue;

            /* Snapshot H metadata before mutating fn vectors. */
            PirValueId h_params[8];
            PirType    h_ptys[8];
            for (uint32_t k = 0u; k < nparams; ++k) {
                h_params[k] = hb->params.data[k];
                h_ptys[k]   = fn->values.data[h_params[k]].type;
            }
            PirInst h_alu_snap[6];
            for (uint32_t j = 0u; j < n_alu; ++j) {
                h_alu_snap[j] = fn->insts.data[hb->insts.data[j]];
            }
            PirInst hterm_snap = *hterm;
            PirInstId hterm_id = hb->insts.data[n_alu];

            /* 0. If any H params or H ALU results are used outside {H} U dom(B), thread through E. */
            if (n_ext_params + n_ext_alu > 0u) {
                uint32_t old_e_argc = hterm_snap.targets[exit_side].arg_count;
                uint32_t new_e_argc = old_e_argc + n_ext_params + n_ext_alu;
                PirOperand *new_h_eargs = pir_alloc_ops(mod, new_e_argc);
                for (uint32_t k = 0u; k < old_e_argc; ++k) {
                    new_h_eargs[k] = hterm_snap.targets[exit_side].args[k];
                }
                uint32_t cur_slot = old_e_argc;
                for (uint32_t pk = 0u; pk < nparams; ++pk) {
                    if (!param_ext_used[pk]) continue;
                    PirValueId ep = pir_fn_new_val(mod, fn, "lre", h_ptys[pk], e, PIR_INVALID_ID,
                                                   fn->blocks.data[e].params.len);
                    PIR_VEC_PUSH(&fn->blocks.data[e].params, ep);
                    new_h_eargs[cur_slot++] = pir_op_val(h_params[pk], h_ptys[pk]);
                    for (uint32_t ob = 0u; ob < fn->blocks.len; ++ob) {
                        if (ob != h && !pir_dom_dominates(dom, b, ob)) {
                            replace_val_in_block(fn, ob, h_params[pk], ep);
                        }
                    }
                }
                for (uint32_t m = 0u; m < n_alu; ++m) {
                    if (!alu_ext_used[m]) continue;
                    PirType rty = fn->values.data[h_res[m]].type;
                    PirValueId ep = pir_fn_new_val(mod, fn, "lrea", rty, e, PIR_INVALID_ID,
                                                   fn->blocks.data[e].params.len);
                    PIR_VEC_PUSH(&fn->blocks.data[e].params, ep);
                    new_h_eargs[cur_slot++] = pir_op_val(h_res[m], rty);
                    for (uint32_t ob = 0u; ob < fn->blocks.len; ++ob) {
                        if (ob != h && !pir_dom_dominates(dom, b, ob)) {
                            replace_val_in_block(fn, ob, h_res[m], ep);
                        }
                    }
                }
                fn->insts.data[hterm_id].targets[exit_side].args      = new_h_eargs;
                fn->insts.data[hterm_id].targets[exit_side].arg_count = new_e_argc;
                hterm_snap.targets[exit_side].args      = new_h_eargs;
                hterm_snap.targets[exit_side].arg_count = new_e_argc;
            }

            /* 1. Give B fresh block params matching H's params + any header ALU used in dom(B). */
            uint32_t total_b_params = nparams + n_alu_in_b;
            for (uint32_t k = 0u; k < nparams; ++k) {
                PirValueId bp = pir_fn_new_val(mod, fn, "lr", h_ptys[k], b, PIR_INVALID_ID, k);
                PIR_VEC_PUSH(&fn->blocks.data[b].params, bp);
                for (uint32_t ob = 0u; ob < fn->blocks.len; ++ob) {
                    if (cfg->reachable[ob] && pir_dom_dominates(dom, b, ob)) {
                        replace_val_in_block(fn, ob, h_params[k], bp);
                    }
                }
            }
            for (uint32_t m = 0u; m < n_alu; ++m) {
                if (!alu_in_b[m]) continue;
                PirType rty = fn->values.data[h_res[m]].type;
                PirValueId bp = pir_fn_new_val(mod, fn, "lra", rty, b, PIR_INVALID_ID,
                                               fn->blocks.data[b].params.len);
                PIR_VEC_PUSH(&fn->blocks.data[b].params, bp);
                for (uint32_t ob = 0u; ob < fn->blocks.len; ++ob) {
                    if (cfg->reachable[ob] && pir_dom_dominates(dom, b, ob)) {
                        replace_val_in_block(fn, ob, h_res[m], bp);
                    }
                }
            }

            /* 2. Update H's branch edge to B to pass H's params + header ALU values. */
            if (total_b_params > 0u) {
                PirOperand *h_to_b = pir_alloc_ops(mod, total_b_params);
                uint32_t bi = 0u;
                for (uint32_t k = 0u; k < nparams; ++k) {
                    h_to_b[bi++] = pir_op_val(h_params[k], h_ptys[k]);
                }
                for (uint32_t m = 0u; m < n_alu; ++m) {
                    if (!alu_in_b[m]) continue;
                    h_to_b[bi++] = pir_op_val(h_res[m], fn->values.data[h_res[m]].type);
                }
                fn->insts.data[hterm_id].targets[body_side].args      = h_to_b;
                fn->insts.data[hterm_id].targets[body_side].arg_count = total_b_params;
            }

            /* 3. Snapshot L's next_args and pop L's jmp H. */
            PirInstId lterm_id = fn->blocks.data[latch].insts.data[fn->blocks.data[latch].insts.len - 1u];
            PirOperand next_ops[8];
            for (uint32_t k = 0u; k < nparams; ++k) {
                next_ops[k] = fn->insts.data[lterm_id].targets[0].args[k];
            }
            fn->blocks.data[latch].insts.len--;

            /* Materialize any non-VAL next_ops via PIR_OP_CONST so cloned H insts always have VALs. */
            PirValueId next_vals[8];
            for (uint32_t k = 0u; k < nparams; ++k) {
                if (next_ops[k].kind == PIR_OPER_VAL) {
                    next_vals[k] = next_ops[k].u.val;
                } else {
                    PirOpcode cop = (next_ops[k].kind == PIR_OPER_SYM) ? PIR_OP_ADDR : PIR_OP_CONST;
                    PirValueId cv = pir_fn_new_val(mod, fn, "lrc", h_ptys[k], latch, PIR_INVALID_ID, 0u);
                    PirInst ci = pir_make_inst(cop, h_ptys[k], hterm_snap.src_line, hterm_snap.loc_idx);
                    ci.operands = pir_alloc_ops(mod, 1u);
                    ci.operands[0] = next_ops[k];
                    ci.operands[0].type = h_ptys[k];
                    ci.operand_count = 1u;
                    ci.results[0] = cv;
                    pir_fn_append_inst(fn, &fn->blocks.data[latch].insts, ci);
                    next_vals[k] = cv;
                }
            }

            /* 4. Clone H's condition instructions into end of L with h_params -> next_vals. */
            PirValueId c_res[6];
            for (uint32_t j = 0u; j < n_alu; ++j) {
                PirInst ci = h_alu_snap[j];
                PirType rty = fn->values.data[h_res[j]].type;
                PirValueId rv = pir_fn_new_val(mod, fn, "lri", rty, latch, PIR_INVALID_ID, 0u);
                c_res[j] = rv;
                ci.operands = ci.operand_count ? pir_alloc_ops(mod, ci.operand_count) : NULL;
                for (uint32_t opi = 0u; opi < ci.operand_count; ++opi) {
                    ci.operands[opi] = map_rot_op(h_alu_snap[j].operands[opi],
                                                  h_params, next_vals, nparams,
                                                  h_res, c_res, j);
                }
                ci.results[0] = rv;
                ci.results[1] = PIR_INVALID_ID;
                pir_fn_append_inst(fn, &fn->blocks.data[latch].insts, ci);
            }

            /* 5. Emit rotated bottom-tested BR at end of L: back to B(next_ops, c_res) or exit E. */
            PirInst nbr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID),
                                        hterm_snap.src_line, hterm_snap.loc_idx);
            nbr.operands = pir_alloc_ops(mod, 1u);
            nbr.operands[0] = map_rot_op(hterm_snap.operands[0],
                                         h_params, next_vals, nparams,
                                         h_res, c_res, n_alu);
            nbr.operand_count = 1u;

            nbr.targets[body_side].target    = b;
            nbr.targets[body_side].arg_count = total_b_params;
            if (total_b_params > 0u) {
                nbr.targets[body_side].args = pir_alloc_ops(mod, total_b_params);
                uint32_t bi = 0u;
                for (uint32_t k = 0u; k < nparams; ++k) {
                    nbr.targets[body_side].args[bi++] = next_ops[k];
                }
                for (uint32_t m = 0u; m < n_alu; ++m) {
                    if (!alu_in_b[m]) continue;
                    nbr.targets[body_side].args[bi++] = pir_op_val(c_res[m], fn->values.data[c_res[m]].type);
                }
            }

            uint32_t e_argc = hterm_snap.targets[exit_side].arg_count;
            nbr.targets[exit_side].target    = e;
            nbr.targets[exit_side].arg_count = e_argc;
            if (e_argc > 0u) {
                nbr.targets[exit_side].args = pir_alloc_ops(mod, e_argc);
                for (uint32_t k = 0u; k < e_argc; ++k) {
                    nbr.targets[exit_side].args[k] = map_rot_op(
                        hterm_snap.targets[exit_side].args[k],
                        h_params, next_vals, nparams,
                        h_res, c_res, n_alu);
                }
            }
            pir_fn_append_inst(fn, &fn->blocks.data[latch].insts, nbr);
            return true;
        }
    }
    return false;
}

void pir_opt_loop_rotate(PirModule *mod, PirFunction *fn) {
    if (fn->blocks.len < 2u) return;
    for (uint32_t iter = 0u; iter < 64u; ++iter) {
        PirCfg cfg;
        PirDom dom;
        pir_cfg_build(&cfg, fn);
        pir_dom_build(&dom, &cfg);
        bool changed = try_rotate_one_loop(mod, fn, &cfg, &dom);
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);
        if (!changed) break;
    }
}
