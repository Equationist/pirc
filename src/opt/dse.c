/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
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
    PirPtrInfo ptr_info;
    PirOperand val;
    PirType    ty;
    uint32_t   size;
    bool       observed;
} ActiveStore;

typedef struct {
    PirOperand ptr;
    PirPtrInfo ptr_info;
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
    const bool          *block_is_readonly;
    bool                 fn_has_writes;
    uint32_t            *bfs_vis;
    uint32_t             bfs_stamp;
    PirBlockId          *bfs_q;
    bool                *dead_buf;
    uint32_t             dead_cap;
    bool                 changed;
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
static bool dse_idom_path_is_readonly(DseCtx *ctx, PirBlockId b) {
    PirBlockId dom_b = ctx->dom->idom[b];
    if (dom_b == PIR_INVALID_ID) return false;
    if (ctx->cfg->preds[b].len == 1u && ctx->cfg->preds[b].data[0] == dom_b) return true;
    if (!ctx->fn_has_writes) return true;
    uint32_t nb = ctx->fn->blocks.len;
    if (++ctx->bfs_stamp == 0u) {
        memset(ctx->bfs_vis, 0, nb * sizeof(uint32_t));
        ctx->bfs_stamp = 1u;
    }
    uint32_t stamp = ctx->bfs_stamp;
    uint32_t *vis = ctx->bfs_vis;
    PirBlockId *q = ctx->bfs_q;
    uint32_t qh = 0u, qt = 0u;
    /* Do NOT mark vis[b]=stamp up front: if b is a loop header reachable from its own
     * predecessors (backedge or self-loop), b's own writes execute before re-entering b! */
    for (uint32_t i = 0u; i < ctx->cfg->preds[b].len; ++i) {
        PirBlockId p = ctx->cfg->preds[b].data[i];
        if (p == dom_b) continue;
        if (vis[p] != stamp) { vis[p] = stamp; q[qt++] = p; }
    }
    bool ok = true;
    while (qh < qt && ok) {
        PirBlockId cur = q[qh++];
        if (!ctx->block_is_readonly[cur]) { ok = false; break; }
        for (uint32_t i = 0u; i < ctx->cfg->preds[cur].len; ++i) {
            PirBlockId p = ctx->cfg->preds[cur].data[i];
            if (p == dom_b) continue;
            if (vis[p] != stamp) { vis[p] = stamp; q[qt++] = p; }
        }
    }
    return ok;
}

typedef struct {
    const PirTargetSpec *target;
    PirInstId           *init_call;
    PirBlockId          *init_blk;
    uint32_t            *init_pos;
    PirOperand          *init_sym;
} DseRoAllocaCtx;

static bool dse_ro_alloca_filter(const PirModule *mod, const PirFunction *fn,
                                 PirBlockId bid, uint32_t inst_pos, PirInstId iid,
                                 const PirInst *ins, const PirInstId *root_alloca,
                                 const uint32_t *use_count, bool *non_esc, void *user) {
    DseRoAllocaCtx *rctx = (DseRoAllocaCtx *)user;
    uint32_t nvals = fn->values.len;
    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
    bool ret_unused = (ins->results[0] == PIR_INVALID_ID ||
                       (ins->results[0] < nvals && use_count[ins->results[0]] == 0u));
    if ((mk != PIR_STDLIB_MEM_MEMCPY && mk != PIR_STDLIB_MEM_MEMMOVE) || !ret_unused ||
        ins->operands[1].kind != PIR_OPER_VAL || ins->operands[1].u.val >= nvals) {
        return false;
    }
    PirInstId dst_a = root_alloca[ins->operands[1].u.val];
    if (dst_a == PIR_INVALID_ID || fn->insts.data[dst_a].results[0] != ins->operands[1].u.val) {
        return false;
    }
    uint64_t cpy_len = 0u;
    PirOperand len_imm;
    bool has_len = pir_op_const_int_op(fn, ins->operands[3], &len_imm) &&
                   !len_imm.u.imm_int.is_negative &&
                   len_imm.u.imm_int.hi == 0u;
    if (has_len) cpy_len = len_imm.u.imm_int.lo;
    PirOperand src_op = ins->operands[2];
    if (src_op.kind == PIR_OPER_VAL && src_op.u.val < nvals) {
        PirInstId sdid = fn->values.data[src_op.u.val].def_inst;
        if (sdid != PIR_INVALID_ID && fn->insts.data[sdid].op == PIR_OP_ADDR &&
            fn->insts.data[sdid].operand_count == 1u) {
            src_op = fn->insts.data[sdid].operands[0];
        }
    }
    if (src_op.kind != PIR_OPER_SYM || src_op.u.sym.is_func || src_op.u.sym.offset != 0) {
        return false;
    }
    uint32_t gid = pir_mod_find_global(mod, &src_op);
    if (gid == PIR_INVALID_ID) return false;
    const PirGlobal *g = &mod->globals.data[gid];
    uint8_t ptr_b = rctx->target ? rctx->target->ptr_bytes : 8u;
    uint64_t gsz = pir_global_byte_size(g, ptr_b);
    uint64_t asz = fn->insts.data[dst_a].imm_u64;
    uint32_t aalign = fn->insts.data[dst_a].align ? fn->insts.data[dst_a].align : 1u;
    uint32_t galign = g->align ? g->align : 1u;
    if (g->seg != PIR_GSEG_RODATA || g->addrspace != 0u ||
        g->linkage == PIR_LINK_EXTERN || g->linkage == PIR_LINK_WEAK ||
        !has_len || asz == 0u || cpy_len != asz || gsz < asz || galign < aalign) {
        return false;
    }
    if (!non_esc[dst_a] || rctx->init_call[dst_a] != PIR_INVALID_ID) {
        non_esc[dst_a] = false;
        return false;
    }
    rctx->init_call[dst_a] = iid;
    rctx->init_blk[dst_a]  = bid;
    rctx->init_pos[dst_a]  = inst_pos;
    rctx->init_sym[dst_a]  = src_op;
    return true;
}

/* Promote read-only local allocas initialized solely by a full-size memcpy/memmove
 * from a constant global directly to the constant global address. */
static bool dse_promote_readonly_allocas(PirModule *mod, PirFunction *fn, const PirDom *dom,
                                         const PirTargetSpec *target) {
    uint32_t nvals = fn->values.len;
    uint32_t ninsts = fn->insts.len;
    if (nvals == 0u || ninsts == 0u) return false;

    /* Quick scan: find if function has any call to external C memcpy/memmove. */
    bool has_mem_call = false;
    for (uint32_t b = 0u; b < fn->blocks.len && !has_mem_call; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
            if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) {
                has_mem_call = true;
                break;
            }
        }
    }
    if (!has_mem_call) return false;

    PirInstId  *init_call = (PirInstId *)malloc(ninsts * sizeof(PirInstId));
    PirBlockId *init_blk  = (PirBlockId *)malloc(ninsts * sizeof(PirBlockId));
    uint32_t   *init_pos  = (uint32_t *)calloc(ninsts, sizeof(uint32_t));
    PirOperand *init_sym  = (PirOperand *)calloc(ninsts, sizeof(PirOperand));
    if (!init_call || !init_blk || !init_pos || !init_sym) abort();
    for (uint32_t i = 0u; i < ninsts; ++i) {
        init_call[i] = PIR_INVALID_ID;
        init_blk[i]  = PIR_INVALID_ID;
    }

    DseRoAllocaCtx rctx;
    rctx.target    = target;
    rctx.init_call = init_call;
    rctx.init_blk  = init_blk;
    rctx.init_pos  = init_pos;
    rctx.init_sym  = init_sym;

    PirInstId *root_alloca = NULL;
    bool *non_esc = pir_fn_find_nonescaping_allocas(mod, fn, false, dse_ro_alloca_filter,
                                                    &rctx, &root_alloca);

    /* Verify that every LOAD from a candidate alloca is non-volatile and dominated by its init_call. */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op != PIR_OP_LOAD || ins->operand_count < 1u) continue;
            PirOperand op = ins->operands[0];
            if (op.kind != PIR_OPER_VAL || op.u.val >= nvals) continue;
            PirInstId a = root_alloca[op.u.val];
            if (a == PIR_INVALID_ID || !non_esc[a] || init_call[a] == PIR_INVALID_ID) continue;
            if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) {
                non_esc[a] = false;
                continue;
            }
            PirBlockId ib = init_blk[a];
            if (ib == b) {
                if (j <= init_pos[a]) non_esc[a] = false;
            } else if (!pir_dom_dominates(dom, ib, b)) {
                non_esc[a] = false;
            }
        }
    }

    /* Perform promotion: rewrite alloca_ptr -> addr @const_global and delete init_call. */
    bool *del_inst = NULL;
    for (uint32_t i = 0u; i < ninsts; ++i) {
        if (!non_esc[i] || init_call[i] == PIR_INVALID_ID) continue;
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
    bool promoted = (del_inst != NULL);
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
        pir_fn_sanitize_dbg_refs(fn);
    }

    free(non_esc);
    free(root_alloca);
    free(init_call);
    free(init_blk);
    free(init_pos);
    free(init_sym);
    return promoted;
}

/* Eliminate stores/memsets to write-only non-escaping local allocas (e.g. dead static-link
 * capture frames and unused array descriptors left after inlining). Iterates up to 4 rounds
 * so removing pointer stores into a dead capture frame unlocks previously captured allocas. */
static bool dse_eliminate_writeonly_allocas(PirModule *mod, PirFunction *fn,
                                            const PirTargetSpec *target) {
    uint32_t nvals = fn->values.len;
    uint32_t ninsts = fn->insts.len;
    if (nvals == 0u || ninsts == 0u || fn->blocks.len == 0u) return false;
    bool has_entry_alloca = false;
    {
        const PirBlock *eb = &fn->blocks.data[0];
        for (uint32_t j = 0u; j < eb->insts.len; ++j) {
            if (fn->insts.data[eb->insts.data[j]].op == PIR_OP_ALLOCA_PTR) {
                has_entry_alloca = true;
                break;
            }
        }
    }
    if (!has_entry_alloca) return false;
    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;
    bool any_changed = false;

    for (uint32_t round = 0u; round < 4u; ++round) {
        PirInstId *root_alloca = NULL;
        bool *non_esc = pir_fn_find_nonescaping_allocas(mod, fn, true, NULL, NULL, &root_alloca);
        bool any_non_esc = false;
        for (uint32_t i = 0u; i < ninsts; ++i) {
            if (non_esc[i]) { any_non_esc = true; break; }
        }
        if (!any_non_esc) {
            free(non_esc);
            free(root_alloca);
            break;
        }
        uint32_t *use_count = pir_fn_build_use_counts(fn);
        bool *has_write = (bool *)calloc(ninsts, sizeof(bool));
        if (!has_write) abort();

        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op == PIR_OP_DBG_DECLARE) {
                    if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[0].u.val < nvals) {
                        PirInstId a = root_alloca[ins->operands[0].u.val];
                        if (a != PIR_INVALID_ID) non_esc[a] = false;
                    }
                    continue;
                }
                if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    PirInstId a = root_alloca[ins->operands[0].u.val];
                    if (a != PIR_INVALID_ID && non_esc[a]) {
                        bool is_dead_load = (ins->flags & PIR_FLAG_VOLATILE) == 0u &&
                                            (pir_inst_effects(mod, fn, ins) & PIR_EFF_MEM_BARRIER) == 0u &&
                                            ins->results[0] != PIR_INVALID_ID &&
                                            ins->results[0] < nvals &&
                                            use_count[ins->results[0]] == 0u;
                        if (!is_dead_load) non_esc[a] = false;
                    }
                    continue;
                }
                if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u &&
                    ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    PirInstId a = root_alloca[ins->operands[1].u.val];
                    if (a != PIR_INVALID_ID && non_esc[a]) {
                        uint32_t eff = pir_inst_effects(mod, fn, ins);
                        uint32_t ssz = pir_type_bits(ins->ty, ptr_bytes) / 8u;
                        uint64_t asz = fn->insts.data[a].imm_u64;
                        uint32_t aal = fn->insts.data[a].align ? fn->insts.data[a].align : 1u;
                        PirPtrInfo pi = pir_alias_decompose(fn, ins->operands[1], ptr_bytes);
                        bool safe_inbounds =
                            (ins->flags & PIR_FLAG_VOLATILE) == 0u &&
                            (eff & PIR_EFF_MEM_BARRIER) == 0u &&
                            ssz > 0u && asz > 0u &&
                            pi.kind == PIR_PTR_ALLOCA && pi.obj_id == a &&
                            pi.has_offset && pi.offset >= 0 &&
                            (uint64_t)pi.offset <= asz &&
                            (uint64_t)ssz <= asz - (uint64_t)pi.offset &&
                            (ins->align <= 1u ||
                             (aal >= ins->align && ((uint64_t)pi.offset % (uint64_t)ins->align) == 0u));
                        if (!safe_inbounds) {
                            non_esc[a] = false;
                        } else {
                            has_write[a] = true;
                        }
                    }
                    continue;
                }
                if (ins->op == PIR_OP_CALL) {
                    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                    if (mk != PIR_STDLIB_MEM_NONE) {
                        for (uint32_t k = 1u; k < ins->operand_count; ++k) {
                            if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nvals) {
                                PirInstId a = root_alloca[ins->operands[k].u.val];
                                if (a != PIR_INVALID_ID && non_esc[a]) {
                                    if (mk == PIR_STDLIB_MEM_MEMSET && k == 1u &&
                                        ins->operand_count == 4u &&
                                        ins->operands[1].u.val == fn->insts.data[a].results[0]) {
                                        uint64_t len = 0u;
                                        if (pir_op_const_int(fn, ins->operands[3], &len) &&
                                            len <= fn->insts.data[a].imm_u64) {
                                            has_write[a] = true;
                                            continue;
                                        }
                                    }
                                    non_esc[a] = false;
                                }
                            }
                        }
                    }
                }
            }
        }

        bool round_changed = false;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PirBlock *blk = &fn->blocks.data[b];
            uint32_t out = 0u;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                bool kill = false;
                if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u &&
                    ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    PirInstId a = root_alloca[ins->operands[1].u.val];
                    if (a != PIR_INVALID_ID && non_esc[a] && has_write[a]) kill = true;
                } else if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u &&
                           ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    PirInstId a = root_alloca[ins->operands[0].u.val];
                    if (a != PIR_INVALID_ID && non_esc[a] && has_write[a]) kill = true;
                } else if (ins->op == PIR_OP_CALL &&
                           pir_call_stdlib_mem_kind(mod, ins) == PIR_STDLIB_MEM_MEMSET &&
                           ins->operand_count == 4u &&
                           ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    PirInstId a = root_alloca[ins->operands[1].u.val];
                    if (a != PIR_INVALID_ID && non_esc[a] && has_write[a]) kill = true;
                }
                if (!kill) {
                    blk->insts.data[out++] = iid;
                } else {
                    round_changed = true;
                }
            }
            blk->insts.len = out;
        }

        free(has_write);
        free(use_count);
        free(non_esc);
        free(root_alloca);

        if (!round_changed) break;
        any_changed = true;
        pir_fn_sanitize_dbg_refs(fn);
    }

    return any_changed;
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
        if (n > ctx->dead_cap) {
            free(ctx->dead_buf);
            ctx->dead_buf = (bool *)malloc(n * sizeof(bool));
            if (!ctx->dead_buf) abort();
            ctx->dead_cap = n;
        }
        bool *dead = ctx->dead_buf;
        memset(dead, 0, n * sizeof(bool));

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
                PirPtrInfo st_info = pir_alias_decompose(fn, ins->operands[1], ctx->target->ptr_bytes);
                uint32_t dst = 0u;
                for (uint32_t k = 0u; k < active.len; ++k) {
                    PirAliasResult ar = pir_alias_query_cached(
                        ctx->mod,
                        active.data[k].ptr, &active.data[k].ptr_info, active.data[k].size,
                        ins->operands[1], &st_info, ssz, ctx->target->ptr_bytes);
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
                    PirAliasResult ar = pir_alias_query_cached(
                        ctx->mod,
                        loads.data[k].ptr, &loads.data[k].ptr_info, loads.data[k].size,
                        ins->operands[1], &st_info, ssz, ctx->target->ptr_bytes);
                    if (ar == PIR_ALIAS_NO) {
                        loads.data[ldst++] = loads.data[k];
                    }
                }
                loads.len = ldst;

                ActiveStore as;
                as.blk_inst_idx = j;
                as.ptr          = ins->operands[1];
                as.ptr_info     = st_info;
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
                PirPtrInfo ld_info = pir_alias_decompose(fn, ins->operands[0], ctx->target->ptr_bytes);
                bool forwarded = false;
                if (!may_trap) {
                    for (uint32_t k = active.len; k > 0u; --k) {
                        ActiveStore *as = &active.data[k - 1u];
                        PirAliasResult ar = pir_alias_query_cached(
                            ctx->mod,
                            as->ptr, &as->ptr_info, as->size,
                            ins->operands[0], &ld_info, lsz, ctx->target->ptr_bytes);
                        if (ar == PIR_ALIAS_MUST && pir_type_eq(as->ty, ins->ty)) {
                            if (as->val.kind == PIR_OPER_VAL) {
                                ctx->alias[ins->results[0]] = pir_val_alias_resolve(ctx->alias, ctx->nvals, as->val.u.val);
                                dead[j] = true;
                            } else {
                                pir_init_materialize_inst(ctx->mod, ins, ins->ty, as->val);
                                ctx->changed = true;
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
                            PirAliasResult ar = pir_alias_query_cached(
                                ctx->mod,
                                al->ptr, &al->ptr_info, al->size,
                                ins->operands[0], &ld_info, lsz, ctx->target->ptr_bytes);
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
                    al.ptr      = ins->operands[0];
                    al.ptr_info = ld_info;
                    al.val      = ins->results[0];
                    al.ty       = ins->ty;
                    al.size     = lsz;
                    PIR_VEC_PUSH(&loads, al);
                }
            } else {
                if ((eff & PIR_EFF_MEM_BARRIER) != 0u) {
                    active.len = 0u;
                    loads.len  = 0u;
                } else if ((eff & (PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM)) != 0u) {
                    /* Deterministic traps or memory-reading instructions (e.g. readonly
                     * nounwind calls) may observe preceding stores. */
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
        if (out != n) ctx->changed = true;
        blk->insts.len = out;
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

bool pir_opt_dse(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (!mod || !fn || !target || fn->blocks.len == 0u || fn->values.len == 0u) return false;

    bool has_mem = false;
    bool has_alloca = false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirOpcode op = fn->insts.data[blk->insts.data[j]].op;
            if (op == PIR_OP_LOAD || op == PIR_OP_STORE) has_mem = true;
            else if (op == PIR_OP_ALLOCA_PTR)            has_alloca = true;
            if (has_mem && has_alloca) break;
        }
        if (has_mem && has_alloca) break;
    }
    if (!has_mem && !has_alloca) return false;

    PirCfg cfg;
    PirDom dom;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);

    bool promoted = false;
    if (has_alloca) {
        promoted = dse_promote_readonly_allocas(mod, fn, &dom, target);
        if (dse_eliminate_writeonly_allocas(mod, fn, target)) {
            promoted = true;
        }
    }
    if (!has_mem) {
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);
        return promoted;
    }

    uint32_t nb = fn->blocks.len;
    bool *block_is_readonly = (bool *)malloc(nb * sizeof(bool));
    uint32_t *bfs_vis       = (uint32_t *)calloc(nb, sizeof(uint32_t));
    PirBlockId *bfs_q       = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    if (!block_is_readonly || !bfs_vis || !bfs_q) abort();
    bool fn_has_writes = false;
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        bool ro = true;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (dse_inst_may_write(mod, fn, &fn->insts.data[blk->insts.data[j]])) {
                ro            = false;
                fn_has_writes = true;
                break;
            }
        }
        block_is_readonly[b] = ro;
    }

    uint32_t nvals = fn->values.len;
    PirValueId *alias = (PirValueId *)malloc(nvals * sizeof(PirValueId));
    if (!alias) abort();
    for (uint32_t v = 0u; v < nvals; ++v) alias[v] = PIR_INVALID_ID;

    DseCtx ctx;
    memset(&ctx, 0, sizeof(ctx));
    ctx.mod               = mod;
    ctx.fn                = fn;
    ctx.target            = target;
    ctx.cfg               = &cfg;
    ctx.dom               = &dom;
    ctx.alias             = alias;
    ctx.nvals             = nvals;
    ctx.block_is_readonly = block_is_readonly;
    ctx.fn_has_writes     = fn_has_writes;
    ctx.bfs_vis           = bfs_vis;
    ctx.bfs_q             = bfs_q;
    ctx.changed           = promoted;

    dse_walk_dom_tree(&ctx, 0u);

    /* Apply forwarded load aliases across all blocks. */
    if (ctx.changed) {
        pir_fn_apply_val_alias(fn, alias, nvals);
    }

    bool changed = ctx.changed;
    free(ctx.dead_buf);
    free(bfs_q);
    free(bfs_vis);
    free(block_is_readonly);
    free(alias);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
    return changed;
}
