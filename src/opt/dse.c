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
#include "lower/lower.h"

typedef struct {
    uint32_t   blk_inst_idx;
    PirOperand ptr;
    PirOperand val;
    PirType    ty;
    uint32_t   size;
    bool       observed;
} ActiveStore;

typedef struct {
    PirOperand ptr;
    PirValueId val;
    PirType    ty;
    uint32_t   size;
} ActiveLoad;

typedef PIR_VEC(ActiveStore) ActiveStoreVec;
typedef PIR_VEC(ActiveLoad)  ActiveLoadVec;

typedef struct {
    PirModule           *mod;
    PirFunction         *fn;
    const PirTargetSpec *target;
    const PirCfg        *cfg;
    const PirDom        *dom;
    PirValueId          *alias;
    uint32_t             nvals;
    const bool          *blk_may_write;
    bool                 fn_has_writes;
} DseCtx;

static bool dse_inst_may_write(const PirModule *mod, const PirFunction *fn, const PirInst *ins) {
    if (ins->op == PIR_OP_STORE || ins->op == PIR_OP_MEMCPY ||
        ins->op == PIR_OP_MEMMOVE || ins->op == PIR_OP_MEMSET) {
        return true;
    }
    uint32_t eff = pir_inst_effects(mod, fn, ins);
    return (eff & PIR_EFF_MEM_BARRIER) != 0u;
}

/* Return true if every CFG path from idom[b] (exclusive) to b (exclusive) is
 * free of any memory write / barrier, so b can safely inherit idom[b]'s loads. */
static bool dse_idom_path_is_readonly(const DseCtx *ctx, PirBlockId b) {
    PirBlockId dom_b = ctx->dom->idom[b];
    if (dom_b == PIR_INVALID_ID) return false;
    if (ctx->cfg->preds[b].len == 1u && ctx->cfg->preds[b].data[0] == dom_b) return true;
    if (!ctx->fn_has_writes) return true;
    uint32_t nb = ctx->fn->blocks.len;
    bool *vis = (bool *)calloc(nb, sizeof(bool));
    PirBlockId *q = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    if (!vis || !q) abort();
    uint32_t qh = 0u, qt = 0u;
    /* Do NOT mark vis[b]=true up front: if b is a loop header reachable from its own
     * predecessors (backedge or self-loop), b's own writes execute before re-entering b! */
    for (uint32_t i = 0u; i < ctx->cfg->preds[b].len; ++i) {
        PirBlockId p = ctx->cfg->preds[b].data[i];
        if (p == dom_b) continue;
        if (!vis[p]) { vis[p] = true; q[qt++] = p; }
    }
    bool ok = true;
    while (qh < qt && ok) {
        PirBlockId cur = q[qh++];
        if (ctx->blk_may_write[cur]) { ok = false; break; }
        for (uint32_t i = 0u; i < ctx->cfg->preds[cur].len; ++i) {
            PirBlockId p = ctx->cfg->preds[cur].data[i];
            if (p == dom_b) continue;
            if (!vis[p]) { vis[p] = true; q[qt++] = p; }
        }
    }
    free(vis);
    free(q);
    return ok;
}

/* Promote read-only local allocas initialized solely by a full-size memcpy/memmove
 * from a constant global directly to the constant global address. */
static void dse_promote_readonly_allocas(PirModule *mod, PirFunction *fn, const PirDom *dom,
                                         const PirTargetSpec *target) {
    uint32_t nvals = fn->values.len;
    uint32_t ninsts = fn->insts.len;
    if (nvals == 0u || ninsts == 0u) return;

    /* Quick scan: find if function has any call to memcpy/memmove. */
    bool has_mem_call = false;
    for (uint32_t b = 0u; b < fn->blocks.len && !has_mem_call; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_CALL && ins->operand_count == 4u &&
                ins->operands[0].kind == PIR_OPER_SYM && ins->operands[0].u.sym.is_func &&
                ins->operands[0].u.sym.id < mod->funcs.len) {
                const char *cname = mod->funcs.data[ins->operands[0].u.sym.id].name;
                if (cname && (strcmp(cname, "memcpy") == 0 || strcmp(cname, "memmove") == 0)) {
                    has_mem_call = true;
                    break;
                }
            }
        }
    }
    if (!has_mem_call) return;

    /* Map every derived pointer value (alloca -> ptr_add/bitcast) back to its root alloca inst. */
    PirInstId *root_alloca = (PirInstId *)malloc(nvals * sizeof(PirInstId));
    if (!root_alloca) abort();
    for (uint32_t v = 0u; v < nvals; ++v) root_alloca[v] = PIR_INVALID_ID;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] < nvals) {
                root_alloca[ins->results[0]] = iid;
            }
        }
    }
    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if ((ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_BITCAST) &&
                    ins->results[0] < nvals && root_alloca[ins->results[0]] == PIR_INVALID_ID &&
                    ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals &&
                    root_alloca[ins->operands[0].u.val] != PIR_INVALID_ID) {
                    root_alloca[ins->results[0]] = root_alloca[ins->operands[0].u.val];
                    changed = true;
                }
            }
        }
    }

    /* Track each alloca's status: 0=unused, 1=has 1 ro-init, 2=invalid/mutated/escaped. */
    uint8_t   *state     = (uint8_t *)calloc(ninsts, sizeof(uint8_t));
    PirInstId *init_call = (PirInstId *)malloc(ninsts * sizeof(PirInstId));
    PirBlockId *init_blk = (PirBlockId *)malloc(ninsts * sizeof(PirBlockId));
    uint32_t  *init_pos  = (uint32_t *)malloc(ninsts * sizeof(uint32_t));
    PirOperand *init_sym = (PirOperand *)calloc(ninsts, sizeof(PirOperand));
    if (!state || !init_call || !init_blk || !init_pos || !init_sym) abort();
    for (uint32_t i = 0u; i < ninsts; ++i) {
        init_call[i] = PIR_INVALID_ID;
        init_blk[i]  = PIR_INVALID_ID;
        init_pos[i]  = 0u;
    }

    /* Inspect every instruction and branch-target argument use of alloca-derived values. */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_JMP || ins->op == PIR_OP_BR ||
                ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT) {
                uint32_t nt = (ins->op == PIR_OP_JMP) ? 1u : 2u;
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    for (uint32_t ai = 0u; ai < ins->targets[ti].arg_count; ++ai) {
                        PirOperand op = ins->targets[ti].args[ai];
                        if (op.kind == PIR_OPER_VAL && op.u.val < nvals && root_alloca[op.u.val] != PIR_INVALID_ID) {
                            state[root_alloca[op.u.val]] = 2u;
                        }
                    }
                }
            } else if (ins->op == PIR_OP_SWITCH) {
                for (uint32_t ai = 0u; ai < ins->targets[0].arg_count; ++ai) {
                    PirOperand op = ins->targets[0].args[ai];
                    if (op.kind == PIR_OPER_VAL && op.u.val < nvals && root_alloca[op.u.val] != PIR_INVALID_ID) {
                        state[root_alloca[op.u.val]] = 2u;
                    }
                }
                for (uint32_t ci = 0u; ci < ins->switch_case_count; ++ci) {
                    for (uint32_t ai = 0u; ai < ins->switch_cases[ci].target.arg_count; ++ai) {
                        PirOperand op = ins->switch_cases[ci].target.args[ai];
                        if (op.kind == PIR_OPER_VAL && op.u.val < nvals && root_alloca[op.u.val] != PIR_INVALID_ID) {
                            state[root_alloca[op.u.val]] = 2u;
                        }
                    }
                }
            }
            if (ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_BITCAST) {
                if (ins->operand_count >= 2u && ins->operands[1].kind == PIR_OPER_VAL &&
                    ins->operands[1].u.val < nvals && root_alloca[ins->operands[1].u.val] != PIR_INVALID_ID) {
                    state[root_alloca[ins->operands[1].u.val]] = 2u;
                }
                continue;
            }
            if (ins->op == PIR_OP_LOAD) {
                /* Only read through pointer operand 0: allowed. */
                continue;
            }
            /* Check for exact full-size memcpy/memmove(alloca, @const_global, sz). */
            if (ins->op == PIR_OP_CALL && ins->operand_count == 4u &&
                ins->operands[0].kind == PIR_OPER_SYM && ins->operands[0].u.sym.is_func &&
                ins->operands[0].u.sym.id < mod->funcs.len) {
                const char *cname = mod->funcs.data[ins->operands[0].u.sym.id].name;
                if (cname && (strcmp(cname, "memcpy") == 0 || strcmp(cname, "memmove") == 0) &&
                    ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    PirInstId dst_a = root_alloca[ins->operands[1].u.val];
                    if (dst_a != PIR_INVALID_ID &&
                        fn->insts.data[dst_a].results[0] == ins->operands[1].u.val) {
                        uint64_t cpy_len = 0u;
                        bool has_len = false;
                        PirOperand len_op = ins->operands[3];
                        if (len_op.kind == PIR_OPER_IMM_INT && !len_op.u.imm_int.is_negative) {
                            cpy_len = len_op.u.imm_int.lo;
                            has_len = true;
                        } else if (len_op.kind == PIR_OPER_VAL && len_op.u.val < nvals) {
                            PirInstId ldid = fn->values.data[len_op.u.val].def_inst;
                            if (ldid != PIR_INVALID_ID && fn->insts.data[ldid].op == PIR_OP_CONST &&
                                fn->insts.data[ldid].operand_count == 1u &&
                                fn->insts.data[ldid].operands[0].kind == PIR_OPER_IMM_INT &&
                                !fn->insts.data[ldid].operands[0].u.imm_int.is_negative) {
                                cpy_len = fn->insts.data[ldid].operands[0].u.imm_int.lo;
                                has_len = true;
                            }
                        }
                        PirOperand src_op = ins->operands[2];
                        PirOperand sym_op;
                        memset(&sym_op, 0, sizeof(sym_op));
                        bool has_ro_sym = false;
                        if (src_op.kind == PIR_OPER_VAL && src_op.u.val < nvals) {
                            PirInstId sdid = fn->values.data[src_op.u.val].def_inst;
                            if (sdid != PIR_INVALID_ID && fn->insts.data[sdid].op == PIR_OP_ADDR &&
                                fn->insts.data[sdid].operand_count == 1u) {
                                src_op = fn->insts.data[sdid].operands[0];
                            }
                        }
                        if (src_op.kind == PIR_OPER_SYM && !src_op.u.sym.is_func &&
                            src_op.u.sym.offset == 0 && src_op.u.sym.id < mod->globals.len) {
                            const PirGlobal *g = &mod->globals.data[src_op.u.sym.id];
                            uint64_t gsz = g->flat_size;
                            if (gsz == 0u && g->has_type) {
                                gsz = (uint64_t)(pir_type_bits(g->type, target->ptr_bytes) / 8u);
                            }
                            if (gsz == 0u && g->is_braced) {
                                for (uint32_t gi = 0u; gi < g->item_count; ++gi) {
                                    const PirGlobalItem *it = &g->items[gi];
                                    if (it->kind == PIR_GITEM_BYTES || it->kind == PIR_GITEM_ZERO) {
                                        gsz += it->len;
                                    } else {
                                        gsz = 0u;
                                        break;
                                    }
                                }
                            }
                            uint64_t asz = fn->insts.data[dst_a].imm_u64;
                            uint32_t aalign = fn->insts.data[dst_a].align ? fn->insts.data[dst_a].align : 1u;
                            uint32_t galign = g->align ? g->align : 1u;
                            if (g->seg == PIR_GSEG_RODATA && g->addrspace == 0u &&
                                g->linkage != PIR_LINK_EXTERN && g->linkage != PIR_LINK_WEAK &&
                                has_len && asz > 0u && cpy_len == asz &&
                                gsz >= asz && galign >= aalign) {
                                sym_op = src_op;
                                has_ro_sym = true;
                            }
                        }
                        if (has_ro_sym && state[dst_a] == 0u &&
                            !(ins->operands[2].kind == PIR_OPER_VAL && ins->operands[2].u.val < nvals &&
                              root_alloca[ins->operands[2].u.val] == dst_a)) {
                            state[dst_a]     = 1u;
                            init_call[dst_a] = iid;
                            init_blk[dst_a]  = b;
                            init_pos[dst_a]  = j;
                            init_sym[dst_a]  = sym_op;
                            continue;
                        }
                    }
                }
            }
            /* Any other use of an alloca-derived value disqualifies it. */
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                PirOperand op = ins->operands[k];
                if (op.kind == PIR_OPER_VAL && op.u.val < nvals && root_alloca[op.u.val] != PIR_INVALID_ID) {
                    state[root_alloca[op.u.val]] = 2u;
                }
            }
        }
    }

    /* Verify that every LOAD from a candidate alloca is dominated by its init_call. */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op != PIR_OP_LOAD || ins->operand_count < 1u) continue;
            PirOperand op = ins->operands[0];
            if (op.kind != PIR_OPER_VAL || op.u.val >= nvals) continue;
            PirInstId a = root_alloca[op.u.val];
            if (a == PIR_INVALID_ID || state[a] != 1u) continue;
            PirBlockId ib = init_blk[a];
            if (ib == b) {
                if (j <= init_pos[a]) state[a] = 2u;
            } else if (!pir_dom_dominates(dom, ib, b)) {
                state[a] = 2u;
            }
        }
    }

    /* Perform promotion: rewrite alloca_ptr -> addr @const_global and delete init_call. */
    bool *del_inst = NULL;
    for (uint32_t i = 0u; i < ninsts; ++i) {
        if (state[i] != 1u) continue;
        if (!del_inst) {
            del_inst = (bool *)calloc(ninsts, sizeof(bool));
            if (!del_inst) abort();
        }
        PirInst *ains = &fn->insts.data[i];
        ains->op            = PIR_OP_ADDR;
        ains->ty            = pir_type_scalar(PIR_SCALAR_PTR);
        ains->flags         = PIR_FLAG_NONE;
        ains->align         = 0u;
        ains->imm_u64       = 0u;
        ains->operands      = pir_alloc_ops(mod, 1u);
        ains->operands[0]   = init_sym[i];
        ains->operand_count = 1u;
        del_inst[init_call[i]] = true;
    }
    if (del_inst) {
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PirBlock *blk = &fn->blocks.data[b];
            uint32_t out = 0u;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (!del_inst[blk->insts.data[j]]) {
                    blk->insts.data[out++] = blk->insts.data[j];
                }
            }
            blk->insts.len = out;
        }
        free(del_inst);
    }

    free(root_alloca);
    free(state);
    free(init_call);
    free(init_blk);
    free(init_pos);
    free(init_sym);
}

static void dse_process_block(DseCtx *ctx, PirBlockId b, const ActiveLoadVec *parent_loads,
                              ActiveLoadVec *out_loads) {
    PirFunction *fn = ctx->fn;
    PirBlock *blk = &fn->blocks.data[b];
    uint32_t n = blk->insts.len;

    ActiveStoreVec active = {NULL, 0u, 0u};
    ActiveLoadVec  loads  = {NULL, 0u, 0u};

    /* Inherit active loads from idom[b] whenever every CFG path from idom[b] to b
     * is guaranteed write-free (always true for single-predecessor blocks). */
    if (parent_loads && parent_loads->len > 0u && dse_idom_path_is_readonly(ctx, b)) {
        for (uint32_t k = 0u; k < parent_loads->len; ++k) {
            PIR_VEC_PUSH(&loads, parent_loads->data[k]);
        }
    }

    if (n > 0u) {
        bool *dead = (bool *)calloc(n, sizeof(bool));
        if (!dead) abort();

        for (uint32_t j = 0u; j < n; ++j) {
            PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            pir_ops_resolve_alias(ctx->alias, ctx->nvals, ins->operands, ins->operand_count);
            uint32_t eff = pir_inst_effects(ctx->mod, fn, ins);

            if (ins->op == PIR_OP_STORE) {
                if ((eff & PIR_EFF_MEM_BARRIER) != 0u) {
                    active.len = 0u;
                    loads.len  = 0u;
                    continue;
                }
                bool may_trap = (eff & PIR_EFF_MAY_TRAP) != 0u;
                if (may_trap) {
                    for (uint32_t k = 0u; k < active.len; ++k) {
                        active.data[k].observed = true;
                    }
                }
                uint32_t ssz = pir_type_bits(ins->ty, ctx->target->ptr_bytes) / 8u;
                uint32_t dst = 0u;
                for (uint32_t k = 0u; k < active.len; ++k) {
                    PirAliasResult ar = pir_alias_query(fn, active.data[k].ptr, active.data[k].size,
                                                        ins->operands[1], ssz, ctx->target->ptr_bytes);
                    if (ar == PIR_ALIAS_MUST) {
                        if (!active.data[k].observed && active.data[k].size == ssz) {
                            dead[active.data[k].blk_inst_idx] = true;
                        }
                    } else if (ar == PIR_ALIAS_MAY) {
                        /* Partial/unknown overlap: invalidate for forwarding without deleting. */
                    } else {
                        active.data[dst++] = active.data[k];
                    }
                }
                active.len = dst;

                uint32_t ldst = 0u;
                for (uint32_t k = 0u; k < loads.len; ++k) {
                    PirAliasResult ar = pir_alias_query(fn, loads.data[k].ptr, loads.data[k].size,
                                                        ins->operands[1], ssz, ctx->target->ptr_bytes);
                    if (ar == PIR_ALIAS_NO) {
                        loads.data[ldst++] = loads.data[k];
                    }
                }
                loads.len = ldst;

                ActiveStore as;
                as.blk_inst_idx = j;
                as.ptr          = ins->operands[1];
                as.val          = ins->operands[0];
                as.ty           = ins->ty;
                as.size         = ssz;
                as.observed     = may_trap;
                PIR_VEC_PUSH(&active, as);
            } else if (ins->op == PIR_OP_LOAD) {
                if ((eff & PIR_EFF_MEM_BARRIER) != 0u) {
                    active.len = 0u;
                    loads.len  = 0u;
                    continue;
                }
                bool may_trap = (eff & PIR_EFF_MAY_TRAP) != 0u;
                if (may_trap) {
                    for (uint32_t k = 0u; k < active.len; ++k) {
                        active.data[k].observed = true;
                    }
                }
                uint32_t lsz = pir_type_bits(ins->ty, ctx->target->ptr_bytes) / 8u;
                bool forwarded = false;
                if (!may_trap) {
                    for (uint32_t k = active.len; k > 0u; --k) {
                        ActiveStore *as = &active.data[k - 1u];
                        PirAliasResult ar = pir_alias_query(fn, as->ptr, as->size, ins->operands[0], lsz,
                                                            ctx->target->ptr_bytes);
                        if (ar == PIR_ALIAS_MUST && pir_type_eq(as->ty, ins->ty)) {
                            if (as->val.kind == PIR_OPER_VAL) {
                                ctx->alias[ins->results[0]] = pir_val_alias_resolve(ctx->alias, ctx->nvals, as->val.u.val);
                                dead[j] = true;
                            } else {
                                PirOpcode cop = (as->val.kind == PIR_OPER_SYM) ? PIR_OP_ADDR : PIR_OP_CONST;
                                ins->op            = cop;
                                ins->flags         = PIR_FLAG_NONE;
                                ins->align         = 0u;
                                ins->operands      = pir_alloc_ops(ctx->mod, 1u);
                                ins->operands[0]   = as->val;
                                ins->operand_count = 1u;
                            }
                            forwarded = true;
                            break;
                        }
                        if (ar != PIR_ALIAS_NO) {
                            as->observed = true;
                        }
                    }
                    if (!forwarded) {
                        for (uint32_t k = loads.len; k > 0u; --k) {
                            ActiveLoad *al = &loads.data[k - 1u];
                            PirAliasResult ar = pir_alias_query(fn, al->ptr, al->size, ins->operands[0], lsz,
                                                                ctx->target->ptr_bytes);
                            if (ar == PIR_ALIAS_MUST && pir_type_eq(al->ty, ins->ty)) {
                                ctx->alias[ins->results[0]] = pir_val_alias_resolve(ctx->alias, ctx->nvals, al->val);
                                dead[j] = true;
                                forwarded = true;
                                break;
                            }
                        }
                    }
                }
                if (!forwarded) {
                    ActiveLoad al;
                    al.ptr  = ins->operands[0];
                    al.val  = ins->results[0];
                    al.ty   = ins->ty;
                    al.size = lsz;
                    PIR_VEC_PUSH(&loads, al);
                }
            } else {
                if ((eff & PIR_EFF_MEM_BARRIER) != 0u) {
                    active.len = 0u;
                    loads.len  = 0u;
                } else if ((eff & PIR_EFF_MAY_TRAP) != 0u) {
                    /* Deterministic traps may be observed by signal/trap handlers; do not delete
                     * preceding stores that must be visible before the trap fires. */
                    for (uint32_t k = 0u; k < active.len; ++k) {
                        active.data[k].observed = true;
                    }
                }
            }
        }

        uint32_t out = 0u;
        for (uint32_t j = 0u; j < n; ++j) {
            if (!dead[j]) {
                blk->insts.data[out++] = blk->insts.data[j];
            }
        }
        blk->insts.len = out;
        free(dead);
    }

    PIR_VEC_FREE(&active);
    *out_loads = loads;
}

static void dse_walk_dom_tree(DseCtx *ctx, PirBlockId root_b) {
    typedef struct {
        PirBlockId    b;
        uint32_t      next_child;
        bool          entered;
        ActiveLoadVec loads;
    } DseFrame;
    PIR_VEC(DseFrame) stk = {0};
    DseFrame init;
    memset(&init, 0, sizeof(init));
    init.b = root_b;
    PIR_VEC_PUSH(&stk, init);

    while (stk.len > 0u) {
        DseFrame *fr = &stk.data[stk.len - 1u];
        PirBlockId b = fr->b;
        if (!fr->entered) {
            fr->entered = true;
            const ActiveLoadVec *pl = (stk.len >= 2u) ? &stk.data[stk.len - 2u].loads : NULL;
            dse_process_block(ctx, b, pl, &fr->loads);
        }
        if (fr->next_child < ctx->dom->children[b].len) {
            PirBlockId child = ctx->dom->children[b].data[fr->next_child++];
            DseFrame cf;
            memset(&cf, 0, sizeof(cf));
            cf.b = child;
            PIR_VEC_PUSH(&stk, cf);
        } else {
            PIR_VEC_FREE(&fr->loads);
            stk.len--;
        }
    }
    PIR_VEC_FREE(&stk);
}

void pir_opt_dse(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (fn->blocks.len == 0u || fn->values.len == 0u) return;

    PirCfg cfg;
    PirDom dom;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);

    dse_promote_readonly_allocas(mod, fn, &dom, target);

    uint32_t nb = fn->blocks.len;
    bool *blk_may_write = (bool *)calloc(nb, sizeof(bool));
    if (!blk_may_write) abort();
    bool fn_has_writes = false;
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (dse_inst_may_write(mod, fn, &fn->insts.data[blk->insts.data[j]])) {
                blk_may_write[b] = true;
                fn_has_writes    = true;
                break;
            }
        }
    }

    uint32_t nvals = fn->values.len;
    PirValueId *alias = (PirValueId *)malloc(nvals * sizeof(PirValueId));
    if (!alias) abort();
    for (uint32_t v = 0u; v < nvals; ++v) alias[v] = PIR_INVALID_ID;

    DseCtx ctx;
    ctx.mod           = mod;
    ctx.fn            = fn;
    ctx.target        = target;
    ctx.cfg           = &cfg;
    ctx.dom           = &dom;
    ctx.alias         = alias;
    ctx.nvals         = nvals;
    ctx.blk_may_write = blk_may_write;
    ctx.fn_has_writes = fn_has_writes;

    dse_walk_dom_tree(&ctx, 0u);

    /* Apply forwarded load aliases across all blocks. */
    pir_fn_apply_val_alias(fn, alias, nvals);

    free(blk_may_write);
    free(alias);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
}
