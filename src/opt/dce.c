/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "opt/opt.h"

#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "lower/lower.h"

static bool inst_is_live_root(const PirModule *mod, const PirFunction *fn, const PirInst *ins) {
    uint32_t eff = pir_inst_effects(mod, fn, ins);
    if ((eff & (PIR_EFF_CONTROL_FLOW | PIR_EFF_MAY_TRAP | PIR_EFF_MAY_WRITE_MEM |
                PIR_EFF_MEM_BARRIER)) != 0u) {
        return true;
    }
    if ((eff & PIR_EFF_HAS_UB_FLAG) != 0u) {
        /* UB-only overflow flags on pure integer arithmetic (like nsw/nuw)
         * have no observable side effects and may be eliminated when dead. */
        if ((ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB || ins->op == PIR_OP_MUL) &&
            (eff & PIR_EFF_PURE_HOISTABLE) != 0u) {
            return false;
        }
        return true;
    }
    return false;
}

typedef struct {
    PirFunction  *fn;
    bool         *inst_live;
    bool         *val_live;
    PirValueIdVec val_wl;
} DceCtx;

static void mark_val(DceCtx *ctx, PirValueId v) {
    if (v < ctx->fn->values.len && !ctx->val_live[v]) {
        ctx->val_live[v] = true;
        PIR_VEC_PUSH(&ctx->val_wl, v);
    }
}

static void mark_inst(DceCtx *ctx, PirInstId iid) {
    if (iid >= ctx->fn->insts.len || ctx->inst_live[iid]) return;
    ctx->inst_live[iid] = true;
    const PirInst *ins = &ctx->fn->insts.data[iid];
    for (uint32_t i = 0u; i < ins->operand_count; ++i) {
        if (ins->operands[i].kind == PIR_OPER_VAL) {
            mark_val(ctx, ins->operands[i].u.val);
        }
    }
}

static void mark_edge_arg(DceCtx *ctx, const PirBranchTarget *bt, PirBlockId dest, uint32_t pidx) {
    if (bt->target == dest && pidx < bt->arg_count && bt->args[pidx].kind == PIR_OPER_VAL) {
        mark_val(ctx, bt->args[pidx].u.val);
    }
}

static void compact_target_args(PirModule *mod, PirBranchTarget *bt,
                                const bool *val_live, const bool *reachable,
                                const PirValueIdVec *orig_params,
                                uint32_t nblks) {
    if (bt->target >= nblks || !reachable[bt->target] || bt->arg_count == 0u) return;
    const PirValueIdVec *op = &orig_params[bt->target];
    uint32_t keep_cnt = 0u;
    for (uint32_t k = 0u; k < op->len && k < bt->arg_count; ++k) {
        if (val_live[op->data[k]]) keep_cnt++;
    }
    if (keep_cnt == bt->arg_count) return;
    if (keep_cnt == 0u) {
        bt->args = NULL;
        bt->arg_count = 0u;
        return;
    }
    PirOperand *nargs = pir_alloc_ops(mod, keep_cnt);
    uint32_t dst = 0u;
    for (uint32_t k = 0u; k < op->len && k < bt->arg_count; ++k) {
        if (val_live[op->data[k]]) {
            nargs[dst++] = bt->args[k];
        }
    }
    bt->args = nargs;
    bt->arg_count = dst;
}

/* Deduplicate block parameters that receive identical non-undef incoming operands
 * across every reachable predecessor edge, letting DCE sweep the redundant copies. */
static bool dce_dedup_block_params(PirFunction *fn, const PirCfg *cfg) {
    uint32_t nvals = fn->values.len;
    if (nvals == 0u) return false;
    PirValueId *alias = NULL;
    bool any = false;

    for (uint32_t b = 1u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        uint32_t np = blk->params.len;
        if (np < 2u || cfg->preds[b].len == 0u) continue;

        for (uint32_t j = 1u; j < np; ++j) {
            PirValueId pj = blk->params.data[j];
            if (pj >= nvals) continue;
            for (uint32_t i = 0u; i < j; ++i) {
                PirValueId pi = blk->params.data[i];
                if (pi >= nvals) continue;
                if (alias && alias[pi] != PIR_INVALID_ID) continue;
                if (!pir_type_eq(fn->values.data[pi].type, fn->values.data[pj].type)) continue;

                bool all_match = true;
                bool saw_edge  = false;
                for (uint32_t pe = 0u; pe < cfg->preds[b].len && all_match; ++pe) {
                    PirBlockId pb = cfg->preds[b].data[pe];
                    if (!cfg->reachable[pb]) continue;
                    const PirBlock *pblk = &fn->blocks.data[pb];
                    if (pblk->insts.len == 0u) { all_match = false; break; }
                    const PirInst *term = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                    uint32_t nt = pir_inst_target_count(term);
                    for (uint32_t ti = 0u; ti < nt; ++ti) {
                        const PirBranchTarget *bt = pir_inst_target_const(term, ti);
                        if (bt->target != b) continue;
                        saw_edge = true;
                        if (bt->arg_count != np ||
                            bt->args[i].kind == PIR_OPER_UNDEF ||
                            !pir_operand_eq_exact(bt->args[i], bt->args[j])) {
                            all_match = false;
                            break;
                        }
                    }
                }
                if (all_match && saw_edge) {
                    if (!alias) {
                        alias = (PirValueId *)malloc(nvals * sizeof(PirValueId));
                        if (!alias) abort();
                        for (uint32_t v = 0u; v < nvals; ++v) alias[v] = PIR_INVALID_ID;
                    }
                    alias[pj] = pi;
                    any = true;
                    break;
                }
            }
        }
    }

    if (any) {
        pir_fn_apply_val_alias(fn, alias, nvals);
    }
    free(alias);
    return any;
}

bool pir_opt_dce_ex(PirModule *mod, PirFunction *fn) {
    if (fn->blocks.len == 0u) return false;

    PirCfg cfg;
    pir_cfg_build(&cfg, fn);
    bool changed = dce_dedup_block_params(fn, &cfg);

    DceCtx ctx;
    ctx.fn        = fn;
    ctx.inst_live = (bool *)calloc(fn->insts.len + 1u, sizeof(bool));
    ctx.val_live  = (bool *)calloc(fn->values.len + 1u, sizeof(bool));
    ctx.val_wl.data = NULL; ctx.val_wl.len = 0u; ctx.val_wl.cap = 0u;
    if (!ctx.inst_live || !ctx.val_live) abort();

    /* 1. Seed with side-effecting / trapping / terminator roots in reachable blocks.
     * Also preserve any reachable definitions still referenced by unreachable blocks
     * so the IR stays verifier-clean if unreachable blocks remain before simplify_cfg. */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (!cfg.reachable[b]) {
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind == PIR_OPER_VAL) mark_val(&ctx, ins->operands[k].u.val);
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                        if (bt->args[k].kind == PIR_OPER_VAL) {
                            mark_val(&ctx, bt->args[k].u.val);
                        }
                    }
                }
            }
            continue;
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (inst_is_live_root(mod, fn, &fn->insts.data[iid])) {
                mark_inst(&ctx, iid);
            }
        }
    }

    /* 2. Propagate liveness backwards through SSA defs and block-param edges. */
    while (ctx.val_wl.len > 0u) {
        PirValueId v = ctx.val_wl.data[--ctx.val_wl.len];
        const PirValueDef *vd = &fn->values.data[v];
        if (vd->def_block == PIR_INVALID_ID) continue; /* Function param */
        if (vd->def_inst != PIR_INVALID_ID) {
            mark_inst(&ctx, vd->def_inst);
        } else if (vd->def_block < fn->blocks.len && cfg.reachable[vd->def_block]) {
            PirBlockId db = vd->def_block;
            uint32_t pidx = PIR_INVALID_ID;
            const PirBlock *dblk = &fn->blocks.data[db];
            for (uint32_t k = 0u; k < dblk->params.len; ++k) {
                if (dblk->params.data[k] == v) { pidx = k; break; }
            }
            if (pidx == PIR_INVALID_ID) continue;
            for (uint32_t pi = 0u; pi < cfg.preds[db].len; ++pi) {
                PirBlockId p = cfg.preds[db].data[pi];
                const PirBlock *pb = &fn->blocks.data[p];
                if (pb->insts.len == 0u) continue;
                const PirInst *term = &fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
                uint32_t nt = pir_inst_target_count(term);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    mark_edge_arg(&ctx, pir_inst_target_const(term, ti), db, pidx);
                }
            }
        }
    }

    /* 2b. Strict non-semantic debug invariant: preserve dbg_declare/dbg_value without
     * keeping dead defining instructions alive; rewrite eliminated operands to undef. */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!cfg.reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            PirInst *ins = &fn->insts.data[iid];
            if (!pir_inst_is_dbg(ins)) continue;
            ctx.inst_live[iid] = true;
            if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL) {
                PirValueId v = ins->operands[0].u.val;
                if (v < fn->values.len) {
                    const PirValueDef *vd = &fn->values.data[v];
                    bool is_fn_param = (vd->def_block == PIR_INVALID_ID);
                    bool def_alive   = is_fn_param || ctx.val_live[v];
                    if (!def_alive && vd->def_inst != PIR_INVALID_ID &&
                        vd->def_inst < fn->insts.len && ctx.inst_live[vd->def_inst]) {
                        const PirInst *dins = &fn->insts.data[vd->def_inst];
                        bool stripped_hi = ((dins->op == PIR_OP_MUL_WIDE_U || dins->op == PIR_OP_MUL_WIDE_S ||
                                             dins->op == PIR_OP_ADD_OVF_S  || dins->op == PIR_OP_ADD_OVF_U  ||
                                             dins->op == PIR_OP_SUB_OVF_S  || dins->op == PIR_OP_SUB_OVF_U  ||
                                             dins->op == PIR_OP_MUL_OVF_S  || dins->op == PIR_OP_MUL_OVF_U) &&
                                            dins->results[0] != PIR_INVALID_ID &&
                                            dins->results[1] == v);
                        if (!stripped_hi) def_alive = true;
                    }
                    if (!def_alive) {
                        pir_dbg_value_set_undef(ins, vd->type);
                        changed = true;
                    }
                }
            }
        }
    }

    /* 3. Snapshot original block params, sweep dead insts & unused block params. */
    uint32_t nblks = fn->blocks.len;
    PirValueIdVec *orig_params = (PirValueIdVec *)calloc(nblks, sizeof(PirValueIdVec));
    if (!orig_params) abort();

    for (uint32_t b = 0u; b < nblks; ++b) {
        PirBlock *blk = &fn->blocks.data[b];
        if (!cfg.reachable[b]) continue;

        /* Copy original param list for edge arg compaction */
        for (uint32_t k = 0u; k < blk->params.len; ++k) {
            PIR_VEC_PUSH(&orig_params[b], blk->params.data[k]);
        }
        uint32_t pout = 0u;
        for (uint32_t k = 0u; k < blk->params.len; ++k) {
            PirValueId pv = blk->params.data[k];
            if (ctx.val_live[pv]) {
                fn->values.data[pv].param_index = pout;
                blk->params.data[pout++] = pv;
            }
        }
        if (pout != blk->params.len) changed = true;
        blk->params.len = pout;

        uint32_t iout = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (ctx.inst_live[iid]) {
                PirInst *ins = &fn->insts.data[iid];
                if ((ins->op == PIR_OP_MUL_WIDE_U || ins->op == PIR_OP_MUL_WIDE_S ||
                     ins->op == PIR_OP_ADD_OVF_S  || ins->op == PIR_OP_ADD_OVF_U  ||
                     ins->op == PIR_OP_SUB_OVF_S  || ins->op == PIR_OP_SUB_OVF_U  ||
                     ins->op == PIR_OP_MUL_OVF_S  || ins->op == PIR_OP_MUL_OVF_U) &&
                    ins->results[0] != PIR_INVALID_ID &&
                    ins->results[1] != PIR_INVALID_ID &&
                    ins->results[1] < fn->values.len &&
                    !ctx.val_live[ins->results[1]]) {
                    PirValueId dead_hi = ins->results[1];
                    ins->op           = (ins->op == PIR_OP_ADD_OVF_S || ins->op == PIR_OP_ADD_OVF_U) ? PIR_OP_ADD
                                      : (ins->op == PIR_OP_SUB_OVF_S || ins->op == PIR_OP_SUB_OVF_U) ? PIR_OP_SUB
                                                                                                      : PIR_OP_MUL;
                    ins->flags        = PIR_FLAG_NONE;
                    ins->results[1]   = PIR_INVALID_ID;
                    ins->result_count = 0u;
                    fn->values.data[dead_hi].def_inst  = PIR_INVALID_ID;
                    fn->values.data[dead_hi].def_block = PIR_INVALID_ID;
                    changed = true;
                }
                blk->insts.data[iout++] = iid;
            }
        }
        if (iout != blk->insts.len) changed = true;
        blk->insts.len = iout;
    }

    /* 4. Compact terminator argument lists (including from unreachable blocks targeting
     * reachable blocks) to match surviving block parameters. */
    for (uint32_t b = 0u; b < nblks; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        uint32_t nt = pir_inst_target_count(term);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            compact_target_args(mod, pir_inst_target(term, ti),
                                ctx.val_live, cfg.reachable, orig_params, nblks);
        }
    }

    for (uint32_t b = 0u; b < nblks; ++b) PIR_VEC_FREE(&orig_params[b]);
    free(orig_params);
    PIR_VEC_FREE(&ctx.val_wl);
    free(ctx.val_live);
    free(ctx.inst_live);
    pir_cfg_destroy(&cfg);
    return changed;
}

void pir_opt_dce(PirModule *mod, PirFunction *fn) {
    (void)pir_opt_dce_ex(mod, fn);
}
