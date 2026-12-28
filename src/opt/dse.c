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
    uint8_t    tbaa;
    bool       observed;
} ActiveStore;

typedef struct {
    PirOperand ptr;
    PirPtrInfo ptr_info;
    PirValueId val;
    PirType    ty;
    uint32_t   size;
    uint32_t   align;
    uint8_t    tbaa;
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
    bool                *non_cap;
    uint32_t             non_cap_cap;
    uint32_t            *bfs_vis;
    uint32_t             bfs_stamp;
    PirBlockId          *bfs_q;
    bool                *dead_buf;
    uint32_t             dead_cap;
    bool                 changed;
} DseCtx;

static bool dse_ptr_unknown_not_truncated(const PirFunction *fn, const PirPtrInfo *u) {
    if (u->kind != PIR_PTR_UNKNOWN || u->obj_id == PIR_INVALID_ID ||
        u->obj_id >= fn->values.len) {
        return true;
    }
    PirInstId did = fn->values.data[u->obj_id].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return true;
    const PirInst *d = &fn->insts.data[did];
    return d->op != PIR_OP_PTR_ADD && d->op != PIR_OP_COPY &&
           d->op != PIR_OP_ALLOCA_PTR && d->op != PIR_OP_ALLOCA_DYN &&
           !pir_inst_is_ptr_bitcast(d);
}

static bool dse_is_stdlib_nocapture_call(const PirModule *mod, const PirInst *ins) {
    if (!mod || !ins || ins->op != PIR_OP_CALL || ins->sig_id != PIR_INVALID_ID ||
        ins->operand_count < 2u || ins->operands[0].kind != PIR_OPER_SYM ||
        !ins->operands[0].u.sym.is_func || ins->operands[0].u.sym.offset != 0 ||
        !ins->operands[0].u.sym.name) {
        return false;
    }
    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
    if (fi == PIR_INVALID_ID || fi >= mod->funcs.len) return false;
    const PirFunction *callee = &mod->funcs.data[fi];
    if (callee->is_defined || callee->is_weak_extern || callee->cc != PIR_CC_C ||
        callee->is_variadic || !callee->name ||
        (callee->attrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
        return false;
    }
    const char *nm = callee->name;
    return strcmp(nm, "strlen") == 0 || strcmp(nm, "strnlen") == 0 ||
           strcmp(nm, "strcmp") == 0 || strcmp(nm, "strncmp") == 0 ||
           strcmp(nm, "bcmp") == 0;
}

static bool dse_callee_param_nocapture(const PirModule *mod, const PirFunction *callee,
                                       uint32_t param_idx, uint32_t depth);

static bool dse_call_arg_nocapture(const PirModule *mod, const PirInst *ins,
                                   uint32_t arg_op_idx, bool ret_unused, uint32_t depth) {
    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
    if (mk == PIR_STDLIB_MEM_MEMCMP) {
        return arg_op_idx == 1u || arg_op_idx == 2u;
    }
    if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) {
        if (arg_op_idx == 2u) return true;
        return arg_op_idx == 1u && ret_unused;
    }
    if (mk == PIR_STDLIB_MEM_MEMSET) {
        return arg_op_idx == 1u && ret_unused;
    }
    if (dse_is_stdlib_nocapture_call(mod, ins)) {
        return true;
    }
    if (ins->sig_id != PIR_INVALID_ID || ins->operands[0].kind != PIR_OPER_SYM ||
        !ins->operands[0].u.sym.is_func || ins->operands[0].u.sym.offset != 0) {
        return false;
    }
    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
    if (fi == PIR_INVALID_ID || fi >= mod->funcs.len) return false;
    const PirFunction *sub = &mod->funcs.data[fi];
    if ((sub->attrs & PIR_FATTR_READONLY) != 0u &&
        (ret_unused || pir_fn_ret_count(sub) == 0u)) {
        return true;
    }
    if (arg_op_idx == 0u) return false;
    return dse_callee_param_nocapture(mod, sub, arg_op_idx - 1u, depth);
}

static bool dse_callee_param_nocapture(const PirModule *mod, const PirFunction *callee,
                                       uint32_t param_idx, uint32_t depth) {
    if (!mod || !callee || depth >= 2u) return false;
    if (!callee->is_defined || callee->is_weak_extern || callee->linkage == PIR_LINK_WEAK ||
        callee->naked_asm != NULL || callee->is_variadic ||
        (callee->attrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
        return false;
    }
    if (callee->blocks.len == 0u || callee->insts.len > 1024u || callee->values.len == 0u) {
        return false;
    }
    if (param_idx >= callee->param_count) return false;
    if (callee->params[param_idx].abi_kind != PIR_PARAM_NORMAL ||
        callee->params[param_idx].type.kind != PIR_TYPE_SCALAR ||
        callee->params[param_idx].type.u.scalar != PIR_SCALAR_PTR) {
        return false;
    }
    PirValueId pv = callee->params[param_idx].val_id;
    if (pv == PIR_INVALID_ID || pv >= callee->values.len) return false;

    uint32_t nvals = callee->values.len;
    uint8_t stack_taint[256];
    uint8_t *taint = (nvals <= 256u) ? stack_taint : (uint8_t *)calloc(nvals, sizeof(uint8_t));
    if (!taint) abort();
    if (nvals <= 256u) memset(stack_taint, 0, nvals);
    taint[pv] = 1u;

    bool chg = true;
    for (uint32_t it = 0u; it < 12u && chg; ++it) {
        chg = false;
        for (uint32_t b = 0u; b < callee->blocks.len; ++b) {
            const PirBlock *blk = &callee->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
                if (ins->results[0] != PIR_INVALID_ID && ins->results[0] < nvals &&
                    !taint[ins->results[0]]) {
                    if (((ins->op == PIR_OP_COPY || ins->op == PIR_OP_PTR_ADD) &&
                         ins->operand_count >= 1u) ||
                        pir_inst_is_ptr_bitcast(ins)) {
                        if (ins->operands[0].kind == PIR_OPER_VAL &&
                            ins->operands[0].u.val < nvals && taint[ins->operands[0].u.val]) {
                            taint[ins->results[0]] = 1u;
                            chg = true;
                        }
                    } else if (ins->op == PIR_OP_CALL) {
                        PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                        if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE ||
                             mk == PIR_STDLIB_MEM_MEMSET) &&
                            ins->operand_count >= 2u &&
                            ins->operands[1].kind == PIR_OPER_VAL &&
                            ins->operands[1].u.val < nvals && taint[ins->operands[1].u.val]) {
                            taint[ins->results[0]] = 1u;
                            chg = true;
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    if (bt->target >= callee->blocks.len) continue;
                    const PirBlock *tb = &callee->blocks.data[bt->target];
                    for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                        if (bt->args[ai].kind == PIR_OPER_VAL &&
                            bt->args[ai].u.val < nvals && taint[bt->args[ai].u.val]) {
                            if (ai < tb->params.len && tb->params.data[ai] < nvals &&
                                !taint[tb->params.data[ai]]) {
                                taint[tb->params.data[ai]] = 1u;
                                chg = true;
                            }
                        }
                    }
                }
            }
        }
    }
    if (chg) {
        if (taint != stack_taint) free(taint);
        return false;
    }

    bool ok = true;
    for (uint32_t b = 0u; b < callee->blocks.len && ok; ++b) {
        const PirBlock *blk = &callee->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins) || ins->op == PIR_OP_LOAD) continue;
            if ((ins->op == PIR_OP_COPY && ins->operand_count >= 1u) ||
                pir_inst_is_ptr_bitcast(ins)) {
                continue;
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                if (ins->operands[1].kind == PIR_OPER_VAL &&
                    ins->operands[1].u.val < nvals && taint[ins->operands[1].u.val]) {
                    ok = false;
                }
                continue;
            }
            if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u) {
                if (ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals && taint[ins->operands[0].u.val]) {
                    ok = false;
                }
                continue;
            }
            if ((ins->op == PIR_OP_CMP_EQ || ins->op == PIR_OP_CMP_NE) &&
                ins->operand_count == 2u) {
                int64_t cv = 0;
                if ((pir_op_const_i64(callee, ins->operands[0], &cv) && cv == 0) ||
                    (pir_op_const_i64(callee, ins->operands[1], &cv) && cv == 0)) {
                    continue;
                }
            }
            if (ins->op == PIR_OP_CALL) {
                if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals && taint[ins->operands[0].u.val]) {
                    ok = false;
                    continue;
                }
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE ||
                    mk == PIR_STDLIB_MEM_MEMSET) {
                    if (ins->operand_count >= 4u &&
                        ins->operands[3].kind == PIR_OPER_VAL &&
                        ins->operands[3].u.val < nvals && taint[ins->operands[3].u.val]) {
                        ok = false;
                    }
                    if (mk == PIR_STDLIB_MEM_MEMSET && ins->operand_count >= 3u &&
                        ins->operands[2].kind == PIR_OPER_VAL &&
                        ins->operands[2].u.val < nvals && taint[ins->operands[2].u.val]) {
                        ok = false;
                    }
                    continue;
                }
                for (uint32_t k = 1u; k < ins->operand_count && ok; ++k) {
                    if (ins->operands[k].kind == PIR_OPER_VAL &&
                        ins->operands[k].u.val < nvals && taint[ins->operands[k].u.val]) {
                        if (!dse_call_arg_nocapture(mod, ins, k, false, depth + 1u)) {
                            ok = false;
                        }
                    }
                }
                continue;
            }
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL &&
                    ins->operands[k].u.val < nvals && taint[ins->operands[k].u.val]) {
                    ok = false;
                    break;
                }
            }
        }
    }

    if (taint != stack_taint) free(taint);
    return ok;
}

static bool dse_nocapture_call_filter(const PirModule *mod, const PirFunction *fn,
                                      PirBlockId bid, uint32_t inst_pos, PirInstId iid,
                                      const PirInst *ins, const PirInstId *root_alloca,
                                      const uint32_t *use_count, bool *non_esc, void *user) {
    (void)bid;
    (void)inst_pos;
    (void)iid;
    (void)user;
    if (ins->op != PIR_OP_CALL) return false;
    uint32_t nvals = fn->values.len;
    bool ret_unused = (ins->results[0] == PIR_INVALID_ID ||
                       (ins->results[0] < nvals && use_count[ins->results[0]] == 0u));
    if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
        ins->operands[0].u.val < nvals) {
        PirInstId a0 = root_alloca[ins->operands[0].u.val];
        if (a0 != PIR_INVALID_ID) non_esc[a0] = false;
    }
    for (uint32_t k = 1u; k < ins->operand_count; ++k) {
        if (ins->operands[k].kind != PIR_OPER_VAL || ins->operands[k].u.val >= nvals) continue;
        PirInstId a = root_alloca[ins->operands[k].u.val];
        if (a == PIR_INVALID_ID || !non_esc[a]) continue;
        if (!dse_call_arg_nocapture(mod, ins, k, ret_unused, 0u)) {
            non_esc[a] = false;
        }
    }
    return true;
}

static PirAliasResult dse_alias_query_ex(const PirModule *mod, const PirFunction *fn,
                                         const bool *non_cap, uint32_t non_cap_cap,
                                         PirOperand p1, const PirPtrInfo *a, uint32_t sz1,
                                         PirOperand p2, const PirPtrInfo *b, uint32_t sz2,
                                         uint8_t ptr_bytes) {
    PirAliasResult ar = pir_alias_query_cached(mod, p1, a, sz1, p2, b, sz2, ptr_bytes);
    if (ar != PIR_ALIAS_MAY || !non_cap) return ar;
    if (a->kind == PIR_PTR_ALLOCA && a->obj_id < non_cap_cap && non_cap[a->obj_id] &&
        !(b->kind == PIR_PTR_ALLOCA && b->obj_id == a->obj_id) &&
        dse_ptr_unknown_not_truncated(fn, b)) {
        return PIR_ALIAS_NO;
    }
    if (b->kind == PIR_PTR_ALLOCA && b->obj_id < non_cap_cap && non_cap[b->obj_id] &&
        !(a->kind == PIR_PTR_ALLOCA && a->obj_id == b->obj_id) &&
        dse_ptr_unknown_not_truncated(fn, a)) {
        return PIR_ALIAS_NO;
    }
    return ar;
}

static bool dse_ptrs_proven_overlap(const PirModule *mod,
                                    PirOperand p1, const PirPtrInfo *a,
                                    PirOperand p2, const PirPtrInfo *b) {
    if (p1.kind == PIR_OPER_VAL && p2.kind == PIR_OPER_VAL && p1.u.val == p2.u.val) {
        return true;
    }
    if (a->has_offset && b->has_offset &&
        pir_alias_compare_bases(mod, a, b) == PIR_BASE_SAME) {
        return true;
    }
    return false;
}

static PirAliasResult dse_alias_query_cached_tbaa(const PirModule *mod,
                                                  PirOperand p1, const PirPtrInfo *a,
                                                  uint32_t sz1, uint8_t tbaa1,
                                                  PirOperand p2, const PirPtrInfo *b,
                                                  uint32_t sz2, uint8_t tbaa2,
                                                  uint8_t ptr_bytes) {
    PirAliasResult ar = pir_alias_query_cached(mod, p1, a, sz1, p2, b, sz2, ptr_bytes);
    if (ar == PIR_ALIAS_MAY && pir_tbaa_noalias(tbaa1, tbaa2) &&
        !dse_ptrs_proven_overlap(mod, p1, a, p2, b)) {
        return PIR_ALIAS_NO;
    }
    return ar;
}

static PirAliasResult dse_alias_query(const DseCtx *ctx,
                                      PirOperand p1, const PirPtrInfo *a, uint32_t sz1,
                                      PirOperand p2, const PirPtrInfo *b, uint32_t sz2) {
    return dse_alias_query_ex(ctx->mod, ctx->fn, ctx->non_cap, ctx->non_cap_cap,
                              p1, a, sz1, p2, b, sz2, ctx->target->ptr_bytes);
}

static PirAliasResult dse_alias_query_tbaa(const DseCtx *ctx,
                                           PirOperand p1, const PirPtrInfo *a,
                                           uint32_t sz1, uint8_t tbaa1,
                                           PirOperand p2, const PirPtrInfo *b,
                                           uint32_t sz2, uint8_t tbaa2) {
    PirAliasResult ar = dse_alias_query(ctx, p1, a, sz1, p2, b, sz2);
    if (ar == PIR_ALIAS_MAY && pir_tbaa_noalias(tbaa1, tbaa2) &&
        !dse_ptrs_proven_overlap(ctx->mod, p1, a, p2, b)) {
        return PIR_ALIAS_NO;
    }
    return ar;
}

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
    uint32_t            *init_gid;
    uint32_t            *init_need_align;
} DseRoAllocaCtx;

static bool dse_ro_alloca_filter(const PirModule *mod, const PirFunction *fn,
                                 PirBlockId bid, uint32_t inst_pos, PirInstId iid,
                                 const PirInst *ins, const PirInstId *root_alloca,
                                 const uint32_t *use_count, bool *non_esc, void *user) {
    DseRoAllocaCtx *rctx = (DseRoAllocaCtx *)user;
    uint32_t nvals = fn->values.len;
    PirOperand dst_op, src_op, len_op;
    if ((ins->op == PIR_OP_MEMCPY || ins->op == PIR_OP_MEMMOVE) &&
        (ins->flags & PIR_FLAG_VOLATILE) == 0u && ins->operand_count == 3u) {
        dst_op = ins->operands[0];
        src_op = ins->operands[1];
        len_op = ins->operands[2];
    } else {
        PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
        bool ret_unused = (ins->results[0] == PIR_INVALID_ID ||
                           (ins->results[0] < nvals && use_count[ins->results[0]] == 0u));
        if ((mk != PIR_STDLIB_MEM_MEMCPY && mk != PIR_STDLIB_MEM_MEMMOVE) || !ret_unused ||
            ins->unwind_lpad_id != 0u || ins->operand_count != 4u) {
            return false;
        }
        dst_op = ins->operands[1];
        src_op = ins->operands[2];
        len_op = ins->operands[3];
    }
    if (dst_op.kind != PIR_OPER_VAL || dst_op.u.val >= nvals) {
        return false;
    }
    PirInstId dst_a = root_alloca[dst_op.u.val];
    if (dst_a == PIR_INVALID_ID || fn->insts.data[dst_a].results[0] != dst_op.u.val ||
        fn->values.data[dst_op.u.val].type.addrspace != 0u) {
        return false;
    }
    uint64_t cpy_len = 0u;
    PirOperand len_imm;
    bool has_len = pir_op_const_int_op(fn, len_op, &len_imm) &&
                   !len_imm.u.imm_int.is_negative &&
                   len_imm.u.imm_int.hi == 0u;
    if (has_len) cpy_len = len_imm.u.imm_int.lo;
    for (int depth = 0; depth < 4 && src_op.kind == PIR_OPER_VAL && src_op.u.val < nvals; ++depth) {
        PirInstId sdid = fn->values.data[src_op.u.val].def_inst;
        if (sdid == PIR_INVALID_ID) break;
        const PirInst *sd = &fn->insts.data[sdid];
        if ((sd->op == PIR_OP_ADDR || sd->op == PIR_OP_COPY) && sd->operand_count == 1u) {
            src_op = sd->operands[0];
            continue;
        }
        break;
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
    bool can_bump_align = (galign < aalign &&
                           g->linkage == PIR_LINK_INTERNAL &&
                           g->seg == PIR_GSEG_RODATA &&
                           g->section == NULL &&
                           aalign <= 64u &&
                           (aalign & (aalign - 1u)) == 0u);
    if (g->seg != PIR_GSEG_RODATA || g->addrspace != 0u ||
        g->linkage == PIR_LINK_EXTERN || g->linkage == PIR_LINK_WEAK || g->is_weak_extern ||
        !has_len || asz == 0u || cpy_len != asz || gsz < asz ||
        (galign < aalign && !can_bump_align)) {
        return false;
    }
    if (!non_esc[dst_a] || rctx->init_call[dst_a] != PIR_INVALID_ID) {
        non_esc[dst_a] = false;
        return false;
    }
    rctx->init_call[dst_a]       = iid;
    rctx->init_blk[dst_a]        = bid;
    rctx->init_pos[dst_a]        = inst_pos;
    rctx->init_sym[dst_a]        = src_op;
    rctx->init_gid[dst_a]        = gid;
    rctx->init_need_align[dst_a] = can_bump_align ? aalign : 0u;
    return true;
}

/* Promote read-only local allocas initialized solely by a full-size memcpy/memmove
 * from a constant global directly to the constant global address. */
static bool dse_promote_readonly_allocas(PirModule *mod, PirFunction *fn, const PirDom *dom,
                                         const PirTargetSpec *target) {
    uint32_t nvals = fn->values.len;
    uint32_t ninsts = fn->insts.len;
    if (nvals == 0u || ninsts == 0u) return false;

    /* Quick scan: find if function has any memcpy/memmove (intrinsic or C call). */
    bool has_mem_call = false;
    for (uint32_t b = 0u; b < fn->blocks.len && !has_mem_call; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if ((ins->op == PIR_OP_MEMCPY || ins->op == PIR_OP_MEMMOVE) &&
                (ins->flags & PIR_FLAG_VOLATILE) == 0u && ins->operand_count == 3u) {
                has_mem_call = true;
                break;
            }
            PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
            if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) {
                has_mem_call = true;
                break;
            }
        }
    }
    if (!has_mem_call) return false;

    PirInstId  *init_call       = (PirInstId *)malloc(ninsts * sizeof(PirInstId));
    PirBlockId *init_blk        = (PirBlockId *)malloc(ninsts * sizeof(PirBlockId));
    uint32_t   *init_pos        = (uint32_t *)calloc(ninsts, sizeof(uint32_t));
    PirOperand *init_sym        = (PirOperand *)calloc(ninsts, sizeof(PirOperand));
    uint32_t   *init_gid        = (uint32_t *)calloc(ninsts, sizeof(uint32_t));
    uint32_t   *init_need_align = (uint32_t *)calloc(ninsts, sizeof(uint32_t));
    if (!init_call || !init_blk || !init_pos || !init_sym || !init_gid || !init_need_align) {
        abort();
    }
    for (uint32_t i = 0u; i < ninsts; ++i) {
        init_call[i] = PIR_INVALID_ID;
        init_blk[i]  = PIR_INVALID_ID;
        init_gid[i]  = PIR_INVALID_ID;
    }

    DseRoAllocaCtx rctx;
    rctx.target          = target;
    rctx.init_call       = init_call;
    rctx.init_blk        = init_blk;
    rctx.init_pos        = init_pos;
    rctx.init_sym        = init_sym;
    rctx.init_gid        = init_gid;
    rctx.init_need_align = init_need_align;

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
        if (init_need_align[i] > 0u && init_gid[i] < mod->globals.len) {
            PirGlobal *mg = &mod->globals.data[init_gid[i]];
            if (mg->align < init_need_align[i]) mg->align = init_need_align[i];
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
    free(init_gid);
    free(init_need_align);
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

static bool dse_is_rodata_global(const PirModule *mod, const PirPtrInfo *pi) {
    if (!mod || !pi || pi->kind != PIR_PTR_GLOBAL || !pi->global_name) return false;
    uint32_t gid = pir_mod_find_global_by_name(mod, pi->global_name, pi->obj_id, NULL);
    if (gid == PIR_INVALID_ID || gid >= mod->globals.len) return false;
    return mod->globals.data[gid].seg == PIR_GSEG_RODATA;
}

static bool dse_rodata_load_ignores_store(const PirModule *mod,
                                          const PirPtrInfo *ld_pi,
                                          const PirPtrInfo *st_pi) {
    if (!dse_is_rodata_global(mod, ld_pi)) return false;
    if (st_pi->kind == PIR_PTR_GLOBAL &&
        pir_alias_compare_bases(mod, ld_pi, st_pi) == PIR_BASE_SAME) {
        return false;
    }
    return true;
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
                uint8_t st_tbaa = ((ins->flags & PIR_FLAG_VOLATILE) == 0u) ? ins->tbaa : PIR_TBAA_ANY;
                PirPtrInfo st_info = pir_alias_decompose(fn, ins->operands[1], ctx->target->ptr_bytes);
                bool is_rodata_global = dse_is_rodata_global(ctx->mod, &st_info);
                if (!may_trap && (ins->flags & PIR_FLAG_VOLATILE) == 0u &&
                    !is_rodata_global && ssz > 0u && ins->operand_count == 2u &&
                    ins->operands[0].kind == PIR_OPER_VAL) {
                    PirValueId st_v = pir_val_alias_resolve(ctx->alias, ctx->nvals,
                                                            ins->operands[0].u.val);
                    bool redundant_load_store = false;
                    for (uint32_t k = loads.len; k > 0u; --k) {
                        const ActiveLoad *al = &loads.data[k - 1u];
                        PirValueId ld_v = pir_val_alias_resolve(ctx->alias, ctx->nvals, al->val);
                        if (ld_v == st_v && al->size == ssz && pir_type_eq(al->ty, ins->ty) &&
                            (ins->align <= 1u || (al->align > 0u && al->align >= ins->align)) &&
                            dse_alias_query(ctx, al->ptr, &al->ptr_info, al->size,
                                            ins->operands[1], &st_info, ssz) == PIR_ALIAS_MUST) {
                            redundant_load_store = true;
                            break;
                        }
                    }
                    if (redundant_load_store) {
                        dead[j] = true;
                        continue;
                    }
                }
                uint32_t dst = 0u;
                for (uint32_t k = 0u; k < active.len; ++k) {
                    PirAliasResult ar = dse_alias_query_tbaa(
                        ctx,
                        active.data[k].ptr, &active.data[k].ptr_info, active.data[k].size, active.data[k].tbaa,
                        ins->operands[1], &st_info, ssz, st_tbaa);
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
                    if (dse_rodata_load_ignores_store(ctx->mod, &loads.data[k].ptr_info, &st_info)) {
                        loads.data[ldst++] = loads.data[k];
                        continue;
                    }
                    PirAliasResult ar = dse_alias_query_tbaa(
                        ctx,
                        loads.data[k].ptr, &loads.data[k].ptr_info, loads.data[k].size, loads.data[k].tbaa,
                        ins->operands[1], &st_info, ssz, st_tbaa);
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
                as.tbaa         = st_tbaa;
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
                uint8_t ld_tbaa = ((ins->flags & PIR_FLAG_VOLATILE) == 0u) ? ins->tbaa : PIR_TBAA_ANY;
                PirPtrInfo ld_info = pir_alias_decompose(fn, ins->operands[0], ctx->target->ptr_bytes);
                bool ld_is_rodata = dse_is_rodata_global(ctx->mod, &ld_info);
                bool forwarded = false;
                if (!may_trap) {
                    for (uint32_t k = active.len; k > 0u; --k) {
                        ActiveStore *as = &active.data[k - 1u];
                        if (ld_is_rodata &&
                            !(as->ptr_info.kind == PIR_PTR_GLOBAL &&
                              pir_alias_compare_bases(ctx->mod, &as->ptr_info, &ld_info) == PIR_BASE_SAME)) {
                            continue;
                        }
                        PirAliasResult ar = dse_alias_query_tbaa(
                            ctx,
                            as->ptr, &as->ptr_info, as->size, as->tbaa,
                            ins->operands[0], &ld_info, lsz, ld_tbaa);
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
                            PirAliasResult ar = dse_alias_query(
                                ctx,
                                al->ptr, &al->ptr_info, al->size,
                                ins->operands[0], &ld_info, lsz);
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
                    al.align    = ins->align;
                    al.tbaa     = ld_tbaa;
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

/* =========================================================================
 * Intra-Block Adjacent 2-Byte & 4-Byte Byte-Store Merging
 * =========================================================================
 * Merges 2 or 4 adjacent non-volatile `store.i8` instructions writing to
 * contiguous offsets [base + off .. base + off + N - 1] (same base &
 * addrspace, no intervening aliasing loads/stores/calls/barriers/traps):
 *   1. Constant byte stores -> single native-endian `store.i16` / `store.i32`.
 *   2. Byte-splitting of a single integer value `v` (LE or BE order) ->
 *      single `store.i16` / `store.i32` (with `bswap` when opposite target
 *      endianness and `target->caps.has_bitops` is true).
 * Strict alignment:
 *   - `has_fast_unaligned`: emit `align = clamp(proven_align, 1, width)`.
 *   - `!has_fast_unaligned`: merge ONLY when `proven_align >= width`.
 */

typedef enum {
    DSE_DYN_EXT_NONE = 0,
    DSE_DYN_EXT_ZEXT,
    DSE_DYN_EXT_SEXT
} DseDynExtKind;

typedef struct {
    uint32_t  bump_gid;     /* PIR_INVALID_ID if none */
    PirInstId bump_alloca;  /* PIR_INVALID_ID if none */
    uint32_t  bump_align;   /* Alignment to stamp when merge is committed */
} DseAlignBump;

typedef struct {
    uint32_t      blk_pos;
    PirOperand    ptr;
    PirPtrInfo    ptr_info;
    PirOperand    base_op;
    int64_t       base_off;
    bool          has_base_off;
    PirOperand    dyn_base;
    PirOperand    dyn_idx;
    DseDynExtKind dyn_ext;
    int64_t       dyn_off;
    bool          has_dyn_off;
    uint16_t      addrspace;
    uint32_t      align;
    uint8_t       tbaa;
    bool          is_const;
    uint8_t       const_byte;
    bool          is_slice;
    PirValueId    slice_root;
    uint32_t      slice_shift;
    uint32_t      src_line;
    uint32_t      loc_idx;
    bool          consumed;
} DseByteStore;

typedef struct {
    uint32_t     max_pos;
    uint8_t      width;        /* 2 or 4 */
    bool         is_const;
    bool         is_mixed;
    uint64_t     const_packed;
    PirValueId   slice_root;
    bool         need_bswap;
    int32_t      mixed_delta;  /* mem_shift - slice_shift in {-24,-16,-8,0,8,16,24} */
    uint32_t     mixed_keep;   /* bitmask of slice bytes in target i32 */
    uint32_t     mixed_const;  /* OR-ed constant bytes in target i32 */
    uint32_t     store_align;
    DseAlignBump align_bump;
    PirOperand   dst_ptr;
    uint32_t     src_line;
    uint32_t     loc_idx;
} DseStoreMergePlan;

static bool dse_strip_const_ptr_offset(const PirFunction *fn, PirOperand op,
                                       uint8_t ptr_bytes,
                                       PirOperand *base_out, int64_t *off_out) {
    int64_t total = 0;
    for (uint32_t depth = 0u; depth < 16u; ++depth) {
        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) break;
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) break;
        const PirInst *ins = &fn->insts.data[did];
        if ((ins->op == PIR_OP_COPY || ins->op == PIR_OP_ADDR) && ins->operand_count >= 1u) {
            op = ins->operands[0];
            continue;
        }
        if (pir_inst_is_ptr_bitcast(ins)) {
            op = ins->operands[0];
            continue;
        }
        if (ins->op == PIR_OP_PTR_ADD && ins->operand_count >= 2u) {
            int64_t d = 0;
            if (pir_op_const_i64(fn, ins->operands[1], &d)) {
                if (ptr_bytes < 8u) {
                    d = pir_trunc_ptr_offset(d, (uint32_t)ptr_bytes);
                }
                if (!pir_safe_add_i64(total, d, &total)) return false;
                op = ins->operands[0];
                continue;
            }
        }
        break;
    }
    if (op.kind != PIR_OPER_VAL && op.kind != PIR_OPER_SYM) return false;
    if (ptr_bytes <= 2u && (total < -(INT64_C(1) << 14) || total > (INT64_C(1) << 14))) {
        return false;
    }
    if (ptr_bytes == 4u && (total < -(INT64_C(1) << 29) || total > (INT64_C(1) << 29))) {
        return false;
    }
    *base_out = op;
    *off_out  = total;
    return true;
}

/* Decompose pointer `op` of the form `ptr_add(base + C1, ext(idx + C2)) + C3`
 * where `ext` is identity, zext (on [unsafe_u] add), or sext (on [unsafe_s] add),
 * enabling contiguous store widening across partially unrolled byte-fill loops. */
static bool dse_decompose_dyn_ptr_offset(const PirFunction *fn, PirOperand op,
                                         uint8_t ptr_bytes,
                                         PirOperand *base_out, PirOperand *idx_out,
                                         DseDynExtKind *ext_out, int64_t *off_out) {
    PirOperand stripped;
    int64_t outer_off = 0;
    if (!dse_strip_const_ptr_offset(fn, op, ptr_bytes, &stripped, &outer_off)) {
        return false;
    }
    if (stripped.kind != PIR_OPER_VAL || stripped.u.val >= fn->values.len) {
        return false;
    }
    PirInstId did = fn->values.data[stripped.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *pa = &fn->insts.data[did];
    if (pa->op != PIR_OP_PTR_ADD || pa->operand_count != 2u) return false;

    PirOperand base_op;
    int64_t base_off = 0;
    if (!dse_strip_const_ptr_offset(fn, pa->operands[0], ptr_bytes, &base_op, &base_off)) {
        return false;
    }
    int64_t total = 0;
    if (!pir_safe_add_i64(outer_off, base_off, &total)) return false;

    PirOperand idx = pa->operands[1];
    DseDynExtKind ext = DSE_DYN_EXT_NONE;
    uint32_t ptr_bits = (uint32_t)ptr_bytes * 8u;

    for (uint32_t step = 0u; step < 6u; ++step) {
        if (idx.kind != PIR_OPER_VAL || idx.u.val >= fn->values.len) break;
        PirInstId iid = fn->values.data[idx.u.val].def_inst;
        if (iid == PIR_INVALID_ID || iid >= fn->insts.len) break;
        const PirInst *ins = &fn->insts.data[iid];
        if (ins->op == PIR_OP_COPY && ins->operand_count >= 1u) {
            idx = ins->operands[0];
            continue;
        }
        if (ins->op == PIR_OP_ADD && ins->operand_count == 2u &&
            pir_scalar_int_bits(ins->ty) == ptr_bits) {
            int64_t c = 0;
            if (pir_op_const_i64(fn, ins->operands[1], &c)) {
                c = pir_trunc_ptr_offset(c, (uint32_t)ptr_bytes);
                if (c < -4096 || c > 4096 || !pir_safe_add_i64(total, c, &total)) return false;
                idx = ins->operands[0];
                continue;
            }
            if (pir_op_const_i64(fn, ins->operands[0], &c)) {
                c = pir_trunc_ptr_offset(c, (uint32_t)ptr_bytes);
                if (c < -4096 || c > 4096 || !pir_safe_add_i64(total, c, &total)) return false;
                idx = ins->operands[1];
                continue;
            }
        }
        if (ins->op == PIR_OP_SUB && ins->operand_count == 2u &&
            pir_scalar_int_bits(ins->ty) == ptr_bits) {
            int64_t c = 0;
            if (pir_op_const_i64(fn, ins->operands[1], &c)) {
                c = pir_trunc_ptr_offset(c, (uint32_t)ptr_bytes);
                if (c < -4096 || c > 4096 || !pir_safe_add_i64(total, -c, &total)) return false;
                idx = ins->operands[0];
                continue;
            }
        }
        break;
    }

    if (idx.kind == PIR_OPER_VAL && idx.u.val < fn->values.len) {
        PirInstId eid = fn->values.data[idx.u.val].def_inst;
        if (eid != PIR_INVALID_ID && eid < fn->insts.len) {
            const PirInst *eins = &fn->insts.data[eid];
            if ((eins->op == PIR_OP_ZEXT || eins->op == PIR_OP_SEXT) &&
                eins->operand_count == 1u &&
                pir_scalar_int_bits(eins->ty) == ptr_bits &&
                eins->operands[0].kind == PIR_OPER_VAL &&
                eins->operands[0].u.val < fn->values.len) {
                bool is_zext = (eins->op == PIR_OP_ZEXT);
                PirOperand inner = eins->operands[0];
                PirInstId aid = fn->values.data[inner.u.val].def_inst;
                if (aid != PIR_INVALID_ID && aid < fn->insts.len) {
                    const PirInst *ains = &fn->insts.data[aid];
                    uint32_t ibits = pir_scalar_int_bits(ains->ty);
                    if (ains->op == PIR_OP_ADD && ains->operand_count == 2u &&
                        ibits >= 8u && ibits < ptr_bits &&
                        ((is_zext && (ains->flags & PIR_FLAG_UNSAFE_U) != 0u) ||
                         (!is_zext && (ains->flags & PIR_FLAG_UNSAFE_S) != 0u))) {
                        int64_t c = 0;
                        PirOperand other;
                        bool ok_c = false;
                        if (pir_op_const_i64(fn, ains->operands[1], &c)) {
                            other = ains->operands[0];
                            ok_c  = true;
                        } else if (pir_op_const_i64(fn, ains->operands[0], &c)) {
                            other = ains->operands[1];
                            ok_c  = true;
                        }
                        if (ok_c) {
                            c = pir_sext_bits((uint64_t)c, ibits);
                            bool range_ok = is_zext ? (c >= 0 && c <= 4096)
                                                    : (c >= -4096 && c <= 4096);
                            if (range_ok && pir_safe_add_i64(total, c, &total)) {
                                idx = other;
                                ext = is_zext ? DSE_DYN_EXT_ZEXT : DSE_DYN_EXT_SEXT;
                            }
                        }
                    }
                }
                if (ext == DSE_DYN_EXT_NONE) {
                    idx = inner;
                    ext = is_zext ? DSE_DYN_EXT_ZEXT : DSE_DYN_EXT_SEXT;
                }
            }
        }
    }

    if (idx.kind != PIR_OPER_VAL) return false;
    *base_out = base_op;
    *idx_out  = idx;
    *ext_out  = ext;
    *off_out  = total;
    return true;
}

static uint32_t dse_pow2_align_of_u64(uint64_t v, uint32_t cap) {
    if (v == 0u) return cap;
    uint64_t lsb = v & (UINT64_C(0) - v);
    return (lsb < (uint64_t)cap) ? (uint32_t)lsb : cap;
}

static uint32_t dse_ptr_proven_align(const PirModule *mod, const PirFunction *fn,
                                     const PirPtrInfo *pi, uint32_t inst_align) {
    uint32_t al = (inst_align > 0u) ? inst_align : 1u;
    uint32_t base_al = 0u;
    if (pi->kind == PIR_PTR_ALLOCA && pi->obj_id < fn->insts.len) {
        base_al = fn->insts.data[pi->obj_id].align;
        if (base_al == 0u) base_al = 1u;
    } else if (pi->kind == PIR_PTR_GLOBAL && pi->global_name) {
        uint32_t gid = pir_mod_find_global_by_name(mod, pi->global_name, pi->obj_id, NULL);
        if (gid != PIR_INVALID_ID) {
            base_al = mod->globals.data[gid].align;
            if (base_al == 0u) base_al = 1u;
        }
    }
    if (base_al > 1u && (base_al & (base_al - 1u)) == 0u) {
        uint32_t eff = dse_pow2_align_of_u64((uint64_t)pi->offset, base_al);
        if (!pi->has_offset) {
            eff = (pi->stride > 1u) ? dse_pow2_align_of_u64(pi->stride, eff) : 1u;
        }
        if (eff > al) al = eff;
    }
    return al;
}

/* Return the largest power-of-two <= cap (at least 1, cap <= 8) that integer `op`
 * is provably divisible by (handles constants, shifts, muls, masks, adds/subs,
 * casts, and self-loop induction variables such as `u_iv = 0, u_iv + 4`). */
static uint32_t dse_val_proven_mod_align(const PirFunction *fn, PirOperand op,
                                         uint32_t cap, uint32_t depth,
                                         PirValueId *vis, uint32_t vis_len) {
    if (cap <= 1u || depth >= 6u) return 1u;
    uint64_t c = 0u;
    if (pir_op_const_int(fn, op, &c)) {
        return dse_pow2_align_of_u64(c, cap);
    }
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return 1u;
    PirValueId v = op.u.val;
    uint32_t vbits = pir_scalar_int_bits(fn->values.data[v].type);
    if (vbits < 8u) return 1u;

    const PirValueDef *vd = &fn->values.data[v];
    if (vd->def_block == PIR_INVALID_ID) return 1u;
    if (vd->def_inst == PIR_INVALID_ID) {
        for (uint32_t k = 0u; k < vis_len; ++k) {
            if (vis[k] == v) return cap;
        }
        if (vis_len >= 4u) return 1u;
        vis[vis_len] = v;

        PirBlockId tb = vd->def_block;
        uint32_t pidx = vd->param_index;
        uint32_t min_al = cap;
        uint32_t ext_edges = 0u;
        for (uint32_t bi = 0u; bi < fn->blocks.len && min_al > 1u; ++bi) {
            const PirBlock *blk = &fn->blocks.data[bi];
            if (blk->insts.len == 0u) continue;
            const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            uint32_t nt = pir_inst_target_count(term);
            for (uint32_t ti = 0u; ti < nt && min_al > 1u; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(term, ti);
                if (bt->target != tb) continue;
                if (pidx >= bt->arg_count) return 1u;
                PirOperand arg = bt->args[pidx];
                if ((PirBlockId)bi == tb) {
                    PirOperand aop = arg;
                    for (uint32_t cp = 0u; cp < 4u && aop.kind == PIR_OPER_VAL &&
                         aop.u.val < fn->values.len; ++cp) {
                        PirInstId ad = fn->values.data[aop.u.val].def_inst;
                        if (ad == PIR_INVALID_ID || fn->insts.data[ad].op != PIR_OP_COPY ||
                            fn->insts.data[ad].operand_count < 1u) {
                            break;
                        }
                        aop = fn->insts.data[ad].operands[0];
                    }
                    if (aop.kind != PIR_OPER_VAL || aop.u.val >= fn->values.len) return 1u;
                    PirInstId sid = fn->values.data[aop.u.val].def_inst;
                    if (sid == PIR_INVALID_ID || sid >= fn->insts.len) return 1u;
                    const PirInst *sins = &fn->insts.data[sid];
                    uint32_t step_al = 1u;
                    if ((sins->op == PIR_OP_ADD || sins->op == PIR_OP_SUB) &&
                        sins->operand_count == 2u) {
                        if (sins->operands[0].kind == PIR_OPER_VAL &&
                            sins->operands[0].u.val == v) {
                            step_al = dse_val_proven_mod_align(fn, sins->operands[1], min_al,
                                                               depth + 1u, vis, vis_len + 1u);
                        } else if (sins->op == PIR_OP_ADD &&
                                   sins->operands[1].kind == PIR_OPER_VAL &&
                                   sins->operands[1].u.val == v) {
                            step_al = dse_val_proven_mod_align(fn, sins->operands[0], min_al,
                                                               depth + 1u, vis, vis_len + 1u);
                        }
                    }
                    if (step_al < min_al) min_al = step_al;
                } else {
                    ext_edges++;
                    uint32_t ea = dse_val_proven_mod_align(fn, arg, min_al,
                                                           depth + 1u, vis, vis_len + 1u);
                    if (ea < min_al) min_al = ea;
                }
            }
        }
        return (ext_edges > 0u) ? min_al : 1u;
    }

    if (vd->def_inst >= fn->insts.len) return 1u;
    const PirInst *ins = &fn->insts.data[vd->def_inst];
    if ((ins->op == PIR_OP_COPY || ins->op == PIR_OP_ZEXT ||
         ins->op == PIR_OP_SEXT || ins->op == PIR_OP_TRUNC) &&
        ins->operand_count >= 1u) {
        return dse_val_proven_mod_align(fn, ins->operands[0], cap, depth + 1u, vis, vis_len);
    }
    if (ins->op == PIR_OP_SHL && ins->operand_count == 2u) {
        uint64_t sh = 0u;
        if (pir_op_const_int(fn, ins->operands[1], &sh) && sh > 0u && sh < vbits) {
            uint64_t pow2 = (sh >= 31u) ? (uint64_t)cap : (UINT64_C(1) << sh);
            return (pow2 < (uint64_t)cap) ? (uint32_t)pow2 : cap;
        }
    }
    if (ins->op == PIR_OP_MUL && ins->operand_count == 2u) {
        uint64_t mc = 0u;
        if (pir_op_const_int(fn, ins->operands[1], &mc) ||
            pir_op_const_int(fn, ins->operands[0], &mc)) {
            return dse_pow2_align_of_u64(mc, cap);
        }
    }
    if (ins->op == PIR_OP_AND && ins->operand_count == 2u) {
        uint64_t m = 0u;
        if (pir_op_const_int(fn, ins->operands[1], &m) ||
            pir_op_const_int(fn, ins->operands[0], &m)) {
            return dse_pow2_align_of_u64(m, cap);
        }
    }
    if ((ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB) && ins->operand_count == 2u) {
        uint32_t a0 = dse_val_proven_mod_align(fn, ins->operands[0], cap, depth + 1u, vis, vis_len);
        if (a0 <= 1u) return 1u;
        return dse_val_proven_mod_align(fn, ins->operands[1], a0, depth + 1u, vis, vis_len);
    }
    return 1u;
}

static uint32_t dse_ptr_proven_align_ex(const PirModule *mod, const PirFunction *fn,
                                        const PirTargetSpec *target, PirOperand ptr_op,
                                        const PirPtrInfo *pi, uint32_t inst_align,
                                        uint32_t want_width, uint32_t phi_depth,
                                        DseAlignBump *bump_out) {
    if (bump_out) {
        bump_out->bump_gid    = PIR_INVALID_ID;
        bump_out->bump_alloca = PIR_INVALID_ID;
        bump_out->bump_align  = 0u;
    }
    uint32_t al = pi ? dse_ptr_proven_align(mod, fn, pi, inst_align)
                     : ((inst_align > 0u) ? inst_align : 1u);
    if (want_width <= 1u || al >= want_width) return al;

    uint32_t cap = (want_width <= 8u) ? want_width : 8u;
    uint32_t off_al = cap;
    int64_t const_off = 0;
    PirOperand cur = ptr_op;
    uint8_t ptr_b = target ? target->ptr_bytes : 8u;

    for (uint32_t depth = 0u; depth < 16u && off_al > 1u; ++depth) {
        if (cur.kind == PIR_OPER_SYM) {
            if (!cur.u.sym.is_func && cur.u.sym.name) {
                int64_t total_off = 0;
                if (!pir_safe_add_i64(const_off, cur.u.sym.offset, &total_off)) return al;
                uint32_t eff_off = dse_pow2_align_of_u64((uint64_t)total_off, off_al);
                uint32_t gid = pir_mod_find_global(mod, &cur);
                if (gid != PIR_INVALID_ID && gid < mod->globals.len) {
                    const PirGlobal *g = &mod->globals.data[gid];
                    uint32_t base_al = (g->align > 0u) ? g->align : 1u;
                    if ((base_al & (base_al - 1u)) != 0u) base_al = 1u;
                    uint32_t eff = (base_al < eff_off) ? base_al : eff_off;
                    if (eff < want_width && eff_off >= want_width && bump_out &&
                        g->linkage == PIR_LINK_INTERNAL && g->seg == PIR_GSEG_DATA &&
                        !g->is_weak_extern && g->addrspace == 0u && g->section == NULL &&
                        want_width <= 8u && pir_global_byte_size(g, ptr_b) >= (uint64_t)want_width) {
                        bump_out->bump_gid   = gid;
                        bump_out->bump_align = want_width;
                        eff = want_width;
                    }
                    if (eff > al) al = eff;
                }
            }
            return al;
        }
        if (cur.kind != PIR_OPER_VAL || cur.u.val >= fn->values.len) return al;
        PirValueId v = cur.u.val;
        const PirValueDef *vd = &fn->values.data[v];
        if (vd->def_block == PIR_INVALID_ID) return al;
        if (vd->def_inst == PIR_INVALID_ID) {
            /* Pointer IV block param: check external init alignment and self-loop step. */
            if (phi_depth > 0u) return al;
            uint32_t eff_off = dse_pow2_align_of_u64((uint64_t)const_off, off_al);
            if (eff_off <= al) return al;
            PirBlockId tb = vd->def_block;
            uint32_t pidx = vd->param_index;
            uint32_t min_al = eff_off;
            uint32_t ext_edges = 0u;
            DseAlignBump ext_bump = { PIR_INVALID_ID, PIR_INVALID_ID, 0u };
            for (uint32_t bi = 0u; bi < fn->blocks.len && min_al > 1u; ++bi) {
                const PirBlock *blk = &fn->blocks.data[bi];
                if (blk->insts.len == 0u) continue;
                const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
                uint32_t nt = pir_inst_target_count(term);
                for (uint32_t ti = 0u; ti < nt && min_al > 1u; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(term, ti);
                    if (bt->target != tb) continue;
                    if (pidx >= bt->arg_count) return al;
                    PirOperand arg = bt->args[pidx];
                    if ((PirBlockId)bi == tb) {
                        PirOperand base_s;
                        int64_t step_off = 0;
                        uint32_t step_al = 1u;
                        if (dse_strip_const_ptr_offset(fn, arg, ptr_b, &base_s, &step_off) &&
                            base_s.kind == PIR_OPER_VAL && base_s.u.val == v) {
                            step_al = dse_pow2_align_of_u64((uint64_t)step_off, min_al);
                        } else if (arg.kind == PIR_OPER_VAL && arg.u.val < fn->values.len) {
                            PirInstId sid = fn->values.data[arg.u.val].def_inst;
                            if (sid != PIR_INVALID_ID && sid < fn->insts.len) {
                                const PirInst *sins = &fn->insts.data[sid];
                                if (sins->op == PIR_OP_PTR_ADD && sins->operand_count == 2u &&
                                    sins->operands[0].kind == PIR_OPER_VAL &&
                                    sins->operands[0].u.val == v) {
                                    PirValueId vis[4];
                                    step_al = dse_val_proven_mod_align(fn, sins->operands[1],
                                                                       min_al, 0u, vis, 0u);
                                }
                            }
                        }
                        if (step_al < min_al) min_al = step_al;
                    } else {
                        ext_edges++;
                        DseAlignBump cur_bump = { PIR_INVALID_ID, PIR_INVALID_ID, 0u };
                        PirPtrInfo epi = pir_alias_decompose(fn, arg, ptr_b);
                        uint32_t ea = dse_ptr_proven_align_ex(
                            mod, fn, target, arg, &epi, 1u, min_al, phi_depth + 1u,
                            (ext_edges == 1u && bump_out) ? &cur_bump : NULL);
                        if (ea < min_al) min_al = ea;
                        if (ext_edges == 1u) {
                            ext_bump = cur_bump;
                        } else {
                            ext_bump.bump_gid    = PIR_INVALID_ID;
                            ext_bump.bump_alloca = PIR_INVALID_ID;
                            ext_bump.bump_align  = 0u;
                        }
                    }
                }
            }
            if (ext_edges > 0u && min_al > al) {
                if (ext_edges == 1u && bump_out && min_al >= ext_bump.bump_align &&
                    (ext_bump.bump_gid != PIR_INVALID_ID || ext_bump.bump_alloca != PIR_INVALID_ID)) {
                    *bump_out = ext_bump;
                }
                al = min_al;
            }
            return al;
        }
        if (vd->def_inst >= fn->insts.len) return al;
        const PirInst *ins = &fn->insts.data[vd->def_inst];
        if (ins->op == PIR_OP_ALLOCA_PTR) {
            uint32_t eff_off = dse_pow2_align_of_u64((uint64_t)const_off, off_al);
            uint32_t base_al = (ins->align > 0u) ? ins->align : 1u;
            if ((base_al & (base_al - 1u)) != 0u) base_al = 1u;
            uint32_t eff = (base_al < eff_off) ? base_al : eff_off;
            if (eff < want_width && eff_off >= want_width && bump_out &&
                ins->imm_u64 >= (uint64_t)want_width &&
                want_width <= (uint32_t)ptr_b && want_width <= 8u) {
                bump_out->bump_alloca = vd->def_inst;
                bump_out->bump_align  = want_width;
                eff = want_width;
            }
            if (eff > al) al = eff;
            return al;
        }
        if ((ins->op == PIR_OP_COPY || ins->op == PIR_OP_ADDR) && ins->operand_count >= 1u) {
            cur = ins->operands[0];
            continue;
        }
        if (pir_inst_is_ptr_bitcast(ins)) {
            cur = ins->operands[0];
            continue;
        }
        if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
            int64_t d = 0;
            if (pir_op_const_i64(fn, ins->operands[1], &d)) {
                if (ptr_b < 8u) d = pir_trunc_ptr_offset(d, (uint32_t)ptr_b);
                if (!pir_safe_add_i64(const_off, d, &const_off)) return al;
            } else {
                PirValueId vis[4];
                uint32_t dal = dse_val_proven_mod_align(fn, ins->operands[1], off_al, 0u, vis, 0u);
                if (dal < off_al) off_al = dal;
            }
            cur = ins->operands[0];
            continue;
        }
        return al;
    }
    return al;
}

/* Recognize byte extraction `trunc.i8(v)` or `trunc.i8(shr/sar(v, 0|8|16|24))`
 * (allowing redundant `& 0xFF` masks and lossless `copy`/`zext`/`sext`/`trunc`). */
static bool dse_extract_byte_slice(const PirFunction *fn, PirOperand op,
                                   PirValueId *root_out, uint32_t *shift_out) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirValueId cur_v = op.u.val;

    /* Unwrap copy / redundant (& 0xFF) at i8 level. */
    for (uint32_t step = 0u; step < 4u; ++step) {
        PirInstId did = fn->values.data[cur_v].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
        const PirInst *ins = &fn->insts.data[did];
        if (ins->op == PIR_OP_COPY && ins->operand_count >= 1u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len) {
            cur_v = ins->operands[0].u.val;
            continue;
        }
        if (ins->op == PIR_OP_TRUNC && ins->operand_count == 1u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len) {
            cur_v = ins->operands[0].u.val;
            break;
        }
        return false;
    }

    uint32_t cur_bits = pir_scalar_int_bits(fn->values.data[cur_v].type);
    if (cur_bits < 16u || cur_bits > 64u) return false;

    /* Unwrap copy / mask preserving low 8 bits before checking right shift. */
    for (uint32_t step = 0u; step < 4u; ++step) {
        PirInstId did = fn->values.data[cur_v].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) break;
        const PirInst *ins = &fn->insts.data[did];
        if (ins->op == PIR_OP_COPY && ins->operand_count >= 1u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len) {
            cur_v = ins->operands[0].u.val;
            continue;
        }
        if (ins->op == PIR_OP_AND && ins->operand_count == 2u) {
            uint64_t m = 0u;
            if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len &&
                pir_op_const_int(fn, ins->operands[1], &m) && (m & 0xFFu) == 0xFFu) {
                cur_v = ins->operands[0].u.val;
                continue;
            }
            if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < fn->values.len &&
                pir_op_const_int(fn, ins->operands[0], &m) && (m & 0xFFu) == 0xFFu) {
                cur_v = ins->operands[1].u.val;
                continue;
            }
        }
        break;
    }

    uint32_t shift = 0u;
    {
        PirInstId did = fn->values.data[cur_v].def_inst;
        if (did != PIR_INVALID_ID && did < fn->insts.len) {
            const PirInst *ins = &fn->insts.data[did];
            if ((ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR) && ins->operand_count == 2u &&
                ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len) {
                uint64_t sh = 0u;
                uint32_t sbits = pir_scalar_int_bits(ins->ty);
                if (pir_op_const_int(fn, ins->operands[1], &sh) &&
                    (sh == 0u || sh == 8u || sh == 16u || sh == 24u) &&
                    sh + 8u <= (uint64_t)sbits) {
                    shift = (uint32_t)sh;
                    cur_v = ins->operands[0].u.val;
                }
            }
        }
    }

    /* Normalize source through lossless copy, bit-preserving AND mask, ZEXT/SEXT
     * (e.g. C integer promotion of uint16_t before `v >> 8`), and TRUNC. */
    for (uint32_t step = 0u; step < 6u; ++step) {
        PirInstId did = fn->values.data[cur_v].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) break;
        const PirInst *ins = &fn->insts.data[did];
        if (ins->op == PIR_OP_COPY && ins->operand_count >= 1u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len) {
            cur_v = ins->operands[0].u.val;
            continue;
        }
        if (ins->op == PIR_OP_AND && ins->operand_count == 2u) {
            uint64_t m = 0u;
            if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len &&
                pir_op_const_int(fn, ins->operands[1], &m) && ((m >> shift) & 0xFFu) == 0xFFu) {
                cur_v = ins->operands[0].u.val;
                continue;
            }
            if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < fn->values.len &&
                pir_op_const_int(fn, ins->operands[0], &m) && ((m >> shift) & 0xFFu) == 0xFFu) {
                cur_v = ins->operands[1].u.val;
                continue;
            }
        }
        if ((ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT) && ins->operand_count == 1u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len) {
            uint32_t in_bits = pir_scalar_int_bits(fn->values.data[ins->operands[0].u.val].type);
            if (in_bits >= 16u && shift + 8u <= in_bits) {
                cur_v = ins->operands[0].u.val;
                continue;
            }
        }
        if (ins->op == PIR_OP_TRUNC && ins->operand_count == 1u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len) {
            uint32_t out_bits = pir_scalar_int_bits(ins->ty);
            uint32_t in_bits  = pir_scalar_int_bits(fn->values.data[ins->operands[0].u.val].type);
            if (out_bits >= 16u && in_bits <= 64u && shift + 8u <= out_bits) {
                cur_v = ins->operands[0].u.val;
                continue;
            }
        }
        break;
    }

    uint32_t final_bits = pir_scalar_int_bits(fn->values.data[cur_v].type);
    if (final_bits < 16u || final_bits > 64u || shift + 8u > final_bits) return false;
    *root_out  = cur_v;
    *shift_out = shift;
    return true;
}

static bool dse_cands_rel_offset(const PirModule *mod, uint8_t ptr_bytes,
                                 const DseByteStore *a, const DseByteStore *b,
                                 int64_t *diff_out) {
    if (a->addrspace != b->addrspace) return false;
    int64_t diff = 0;
    bool matched = false;
    if (a->ptr_info.has_offset && b->ptr_info.has_offset &&
        pir_alias_compare_bases(mod, &a->ptr_info, &b->ptr_info) == PIR_BASE_SAME) {
        int64_t oa = a->ptr_info.offset;
        int64_t ob = b->ptr_info.offset;
        if (ob >= oa && (uint64_t)ob - (uint64_t)oa <= 3u) {
            diff = (int64_t)((uint64_t)ob - (uint64_t)oa);
            matched = true;
        } else if (oa > ob && (uint64_t)oa - (uint64_t)ob <= 3u) {
            diff = -(int64_t)((uint64_t)oa - (uint64_t)ob);
            matched = true;
        }
        if (matched && ptr_bytes < 8u && (!a->ptr_info.all_inbounds || !b->ptr_info.all_inbounds)) {
            uint64_t mask = pir_ptr_int_mask(ptr_bytes);
            if ((((uint64_t)oa + (uint64_t)diff) & mask) != ((uint64_t)ob & mask)) {
                matched = false;
            }
        }
    }
    if (!matched && a->has_base_off && b->has_base_off &&
        pir_operand_eq_exact(a->base_op, b->base_op)) {
        int64_t oa = a->base_off;
        int64_t ob = b->base_off;
        if (ob >= oa && (uint64_t)ob - (uint64_t)oa <= 3u) {
            diff = (int64_t)((uint64_t)ob - (uint64_t)oa);
            matched = true;
        } else if (oa > ob && (uint64_t)oa - (uint64_t)ob <= 3u) {
            diff = -(int64_t)((uint64_t)oa - (uint64_t)ob);
            matched = true;
        }
    }
    if (!matched && a->has_dyn_off && b->has_dyn_off &&
        a->dyn_ext == b->dyn_ext &&
        pir_operand_eq_exact(a->dyn_base, b->dyn_base) &&
        pir_operand_eq_exact(a->dyn_idx, b->dyn_idx)) {
        int64_t oa = a->dyn_off;
        int64_t ob = b->dyn_off;
        if (ob >= oa && (uint64_t)ob - (uint64_t)oa <= 3u) {
            diff = (int64_t)((uint64_t)ob - (uint64_t)oa);
            matched = true;
        } else if (oa > ob && (uint64_t)oa - (uint64_t)ob <= 3u) {
            diff = -(int64_t)((uint64_t)oa - (uint64_t)ob);
            matched = true;
        }
    }
    if (!matched) return false;
    *diff_out = diff;
    return true;
}

static bool dse_can_merge_window(const PirModule *mod, const PirFunction *fn,
                                 const PirTargetSpec *target, const PirBlock *blk,
                                 const DseByteStore *const *slots, uint8_t width,
                                 uint32_t *max_pos_out) {
    uint32_t min_pos = slots[0]->blk_pos;
    uint32_t max_pos = slots[0]->blk_pos;
    for (uint8_t k = 1u; k < width; ++k) {
        if (slots[k]->blk_pos < min_pos) min_pos = slots[k]->blk_pos;
        if (slots[k]->blk_pos > max_pos) max_pos = slots[k]->blk_pos;
    }
    if (max_pos - min_pos > 64u) return false;

    uint8_t ptr_b = target->ptr_bytes;
    for (uint32_t j = min_pos + 1u; j < max_pos; ++j) {
        bool is_slot = false;
        for (uint8_t k = 0u; k < width; ++k) {
            if (slots[k]->blk_pos == j) { is_slot = true; break; }
        }
        if (is_slot) continue;

        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (pir_inst_is_dbg(ins)) continue;
        uint32_t eff = pir_inst_effects(mod, fn, ins);
        if ((eff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP)) != 0u) return false;

        if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u) {
            uint32_t lsz = pir_type_bits(ins->ty, ptr_b) / 8u;
            if (lsz == 0u) lsz = 1u;
            uint8_t ins_tbaa = ((ins->flags & PIR_FLAG_VOLATILE) == 0u) ? ins->tbaa : PIR_TBAA_ANY;
            PirPtrInfo linfo = pir_alias_decompose(fn, ins->operands[0], ptr_b);
            for (uint8_t k = 0u; k < width; ++k) {
                if (dse_rodata_load_ignores_store(mod, &linfo, &slots[k]->ptr_info)) continue;
                if (dse_alias_query_cached_tbaa(mod, slots[k]->ptr, &slots[k]->ptr_info, 1u, slots[k]->tbaa,
                                                ins->operands[0], &linfo, lsz, ins_tbaa, ptr_b) != PIR_ALIAS_NO) {
                    return false;
                }
            }
        } else if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u) {
            uint32_t ssz = pir_type_bits(ins->ty, ptr_b) / 8u;
            if (ssz == 0u) ssz = 1u;
            uint8_t ins_tbaa = ((ins->flags & PIR_FLAG_VOLATILE) == 0u) ? ins->tbaa : PIR_TBAA_ANY;
            PirPtrInfo sinfo = pir_alias_decompose(fn, ins->operands[1], ptr_b);
            for (uint8_t k = 0u; k < width; ++k) {
                if (dse_alias_query_cached_tbaa(mod, slots[k]->ptr, &slots[k]->ptr_info, 1u, slots[k]->tbaa,
                                                ins->operands[1], &sinfo, ssz, ins_tbaa, ptr_b) != PIR_ALIAS_NO) {
                    return false;
                }
            }
        } else if ((eff & (PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM)) != 0u) {
            return false;
        }
    }

    *max_pos_out = max_pos;
    return true;
}

static bool dse_try_plan_byte_merge(const PirModule *mod, const PirFunction *fn,
                                    const PirTargetSpec *target, const PirBlock *blk,
                                    const DseByteStore *const *slots, uint8_t width,
                                    DseStoreMergePlan *plan_out) {
    DseAlignBump align_bump = { PIR_INVALID_ID, PIR_INVALID_ID, 0u };
    uint32_t proven_al = dse_ptr_proven_align_ex(mod, fn, target, slots[0]->ptr,
                                                 &slots[0]->ptr_info, slots[0]->align,
                                                 (uint32_t)width, 0u, &align_bump);
    uint32_t store_al = 1u;
    if (target->caps.has_fast_unaligned) {
        store_al = (proven_al >= (uint32_t)width) ? (uint32_t)width
                 : (proven_al >= 2u)              ? 2u : 1u;
    } else {
        if (proven_al < (uint32_t)width) return false;
        store_al = (uint32_t)width;
    }

    /* Check Case 1 (all constant bytes) or Case 2 (byte-split of a single integer). */
    bool all_const = true;
    for (uint8_t k = 0u; k < width; ++k) {
        if (!slots[k]->is_const) { all_const = false; break; }
    }

    bool matched_slice = false;
    bool matched_mixed = false;
    bool need_bswap = false;
    int32_t mixed_delta = 0;
    uint32_t mixed_keep = 0u;
    uint32_t mixed_const = 0u;
    PirValueId slice_root = PIR_INVALID_ID;
    if (!all_const) {
        bool all_slice = true;
        slice_root = slots[0]->slice_root;
        for (uint8_t k = 0u; k < width; ++k) {
            if (!slots[k]->is_slice || slots[k]->slice_root != slice_root) {
                all_slice = false;
                break;
            }
        }
        if (all_slice && slice_root < fn->values.len &&
            pir_scalar_int_bits(fn->values.data[slice_root].type) >= (uint32_t)width * 8u) {
            bool is_le = true;
            bool is_be = true;
            for (uint8_t k = 0u; k < width; ++k) {
                if (slots[k]->slice_shift != (uint32_t)k * 8u) is_le = false;
                if (slots[k]->slice_shift != (uint32_t)(width - 1u - k) * 8u) is_be = false;
            }
            if (is_le || is_be) {
                need_bswap = (is_be != target->is_big_endian);
                if (!need_bswap || target->caps.has_bitops) {
                    matched_slice = true;
                }
            }
        }

        /* Case 3: 4-byte mix of >= 2 shifted slices of a single integer + >= 1 constant byte
         * with a uniform target-endian shift delta (e.g. QOI_OP_RGB [0xFE, r, g, b] or
         * RGBA with constant alpha [r, g, b, 0xFF]). */
        if (!matched_slice && width == 4u) {
            PirValueId mroot = PIR_INVALID_ID;
            uint32_t n_sl = 0u;
            uint32_t n_co = 0u;
            bool mix_ok = true;
            bool have_delta = false;
            int32_t delta = 0;
            uint32_t k_mask = 0u;
            uint32_t c_bits = 0u;
            for (uint8_t k = 0u; k < 4u; ++k) {
                uint32_t msh = target->is_big_endian
                               ? (uint32_t)(3u - k) * 8u
                               : (uint32_t)k * 8u;
                if (slots[k]->is_const) {
                    c_bits |= ((uint32_t)slots[k]->const_byte << msh);
                    n_co++;
                } else if (slots[k]->is_slice && slots[k]->slice_shift <= 24u) {
                    if (mroot == PIR_INVALID_ID) {
                        mroot = slots[k]->slice_root;
                    } else if (slots[k]->slice_root != mroot) {
                        mix_ok = false;
                        break;
                    }
                    int32_t d = (int32_t)msh - (int32_t)slots[k]->slice_shift;
                    if (!have_delta) {
                        delta = d;
                        have_delta = true;
                    } else if (d != delta) {
                        mix_ok = false;
                        break;
                    }
                    k_mask |= (0xFFu << msh);
                    n_sl++;
                } else {
                    mix_ok = false;
                    break;
                }
            }
            if (mix_ok && n_sl >= 2u && n_co >= 1u &&
                mroot != PIR_INVALID_ID && mroot < fn->values.len) {
                uint32_t rbits = pir_scalar_int_bits(fn->values.data[mroot].type);
                if (rbits == 16u || rbits == 32u || rbits == 64u) {
                    slice_root    = mroot;
                    mixed_delta   = delta;
                    mixed_keep    = k_mask;
                    mixed_const   = c_bits;
                    matched_mixed = true;
                }
            }
        }
    }
    if (!all_const && !matched_slice && !matched_mixed) return false;

    uint32_t max_pos = 0u;
    if (!dse_can_merge_window(mod, fn, target, blk, slots, width, &max_pos)) {
        return false;
    }

    memset(plan_out, 0, sizeof(*plan_out));
    plan_out->max_pos     = max_pos;
    plan_out->width       = width;
    plan_out->is_const    = all_const;
    plan_out->is_mixed    = matched_mixed;
    plan_out->store_align = store_al;
    plan_out->align_bump  = align_bump;
    plan_out->dst_ptr     = slots[0]->ptr;
    plan_out->src_line    = slots[0]->src_line;
    plan_out->loc_idx     = slots[0]->loc_idx;

    if (all_const) {
        uint64_t packed = 0u;
        for (uint8_t k = 0u; k < width; ++k) {
            uint32_t sh = target->is_big_endian
                          ? (uint32_t)(width - 1u - k) * 8u
                          : (uint32_t)k * 8u;
            packed |= ((uint64_t)slots[k]->const_byte << sh);
        }
        plan_out->const_packed = packed;
    } else if (matched_mixed) {
        plan_out->slice_root  = slice_root;
        plan_out->mixed_delta = mixed_delta;
        plan_out->mixed_keep  = mixed_keep;
        plan_out->mixed_const = mixed_const;
    } else {
        plan_out->slice_root = slice_root;
        plan_out->need_bswap = need_bswap;
    }
    return true;
}

static bool dse_merge_adjacent_byte_stores(PirModule *mod, PirFunction *fn,
                                           const PirTargetSpec *target) {
    if (target->arch == PIR_ARCH_AVR) return false;
    bool allow_i32 = (target->caps.max_int_bits == 0u || target->caps.max_int_bits >= 32u);
    uint8_t ptr_b = target->ptr_bytes;
    bool any_changed = false;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        uint32_t n = fn->blocks.data[b].insts.len;
        if (n < 2u) continue;

        /* Quick scan: count non-volatile store.i8 instructions in this block. */
        uint32_t n_bstore = 0u;
        for (uint32_t j = 0u; j < n; ++j) {
            const PirInst *ins = &fn->insts.data[fn->blocks.data[b].insts.data[j]];
            if (ins->op == PIR_OP_STORE && ins->operand_count == 2u &&
                ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I8 &&
                (ins->flags & PIR_FLAG_VOLATILE) == 0u) {
                n_bstore++;
            }
        }
        if (n_bstore < 2u) continue;

        DseByteStore *cands = (DseByteStore *)calloc(n_bstore, sizeof(DseByteStore));
        if (!cands) abort();
        uint32_t ncands = 0u;

        for (uint32_t j = 0u; j < n; ++j) {
            const PirInst *ins = &fn->insts.data[fn->blocks.data[b].insts.data[j]];
            if (ins->op != PIR_OP_STORE || ins->operand_count != 2u ||
                ins->ty.kind != PIR_TYPE_SCALAR || ins->ty.u.scalar != PIR_SCALAR_I8 ||
                (ins->flags & PIR_FLAG_VOLATILE) != 0u) {
                continue;
            }
            if (ins->operands[1].kind != PIR_OPER_VAL && ins->operands[1].kind != PIR_OPER_SYM) {
                continue;
            }
            uint32_t eff = pir_inst_effects(mod, fn, ins);
            if ((eff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP)) != 0u) continue;

            PirType pty = pir_lower_resolve_ptr_type(mod, fn, ins->operands[1]);
            if (pty.kind != PIR_TYPE_SCALAR || pty.u.scalar != PIR_SCALAR_PTR) continue;
            if (target->readonly_addrspace != 0u && pty.addrspace == target->readonly_addrspace) {
                continue;
            }

            DseByteStore *c = &cands[ncands];
            c->blk_pos      = j;
            c->ptr          = ins->operands[1];
            c->ptr_info     = pir_alias_decompose(fn, ins->operands[1], ptr_b);
            c->has_base_off = dse_strip_const_ptr_offset(fn, ins->operands[1], ptr_b,
                                                         &c->base_op, &c->base_off);
            c->has_dyn_off  = dse_decompose_dyn_ptr_offset(fn, ins->operands[1], ptr_b,
                                                           &c->dyn_base, &c->dyn_idx,
                                                           &c->dyn_ext, &c->dyn_off);
            c->addrspace    = pty.addrspace;
            c->align        = ins->align;
            c->tbaa         = ins->tbaa;
            c->src_line     = ins->src_line;
            c->loc_idx      = ins->loc_idx;

            uint64_t cv = 0u;
            if (pir_op_const_int(fn, ins->operands[0], &cv)) {
                c->is_const   = true;
                c->const_byte = (uint8_t)(cv & 0xFFu);
            } else if (dse_extract_byte_slice(fn, ins->operands[0],
                                              &c->slice_root, &c->slice_shift)) {
                c->is_slice = true;
            } else {
                continue;
            }
            ncands++;
        }

        if (ncands < 2u) {
            free(cands);
            continue;
        }

        DseStoreMergePlan *plans = (DseStoreMergePlan *)malloc(ncands * sizeof(DseStoreMergePlan));
        bool *del_pos = (bool *)calloc(n, sizeof(bool));
        uint32_t *plan_at = (uint32_t *)malloc(n * sizeof(uint32_t));
        if (!plans || !del_pos || !plan_at) abort();
        for (uint32_t j = 0u; j < n; ++j) plan_at[j] = UINT32_MAX;
        uint32_t nplans = 0u;

        const PirBlock *blk_ro = &fn->blocks.data[b];
        for (uint32_t i = 0u; i < ncands; ++i) {
            if (cands[i].consumed) continue;

            /* Collect up to 7 adjacent offset slots [-3 .. +3] around cands[i]. */
            uint32_t rel_slot[7];
            for (uint32_t r = 0u; r < 7u; ++r) rel_slot[r] = UINT32_MAX;
            rel_slot[3] = i;

            for (uint32_t m = i + 1u; m < ncands; ++m) {
                if (cands[m].blk_pos - cands[i].blk_pos > 64u) break;
                if (cands[m].consumed) continue;
                int64_t diff = 0;
                if (!dse_cands_rel_offset(mod, ptr_b, &cands[i], &cands[m], &diff)) continue;
                uint32_t idx = (uint32_t)(diff + 3);
                if (rel_slot[idx] != UINT32_MAX) break; /* duplicate slot write */
                rel_slot[idx] = m;
            }

            bool merged = false;
            DseStoreMergePlan plan;

            /* Prefer 4-byte merge over 2-byte merge when legal on target. */
            if (allow_i32) {
                for (uint32_t s = 0u; s <= 3u && !merged; ++s) {
                    if (rel_slot[s] == UINT32_MAX || rel_slot[s + 1u] == UINT32_MAX ||
                        rel_slot[s + 2u] == UINT32_MAX || rel_slot[s + 3u] == UINT32_MAX) {
                        continue;
                    }
                    const DseByteStore *slots[4] = {
                        &cands[rel_slot[s]],
                        &cands[rel_slot[s + 1u]],
                        &cands[rel_slot[s + 2u]],
                        &cands[rel_slot[s + 3u]]
                    };
                    if (dse_try_plan_byte_merge(mod, fn, target, blk_ro, slots, 4u, &plan)) {
                        for (uint32_t k = 0u; k < 4u; ++k) {
                            uint32_t ci = rel_slot[s + k];
                            cands[ci].consumed = true;
                            del_pos[cands[ci].blk_pos] = true;
                        }
                        plan_at[plan.max_pos] = nplans;
                        plans[nplans++] = plan;
                        merged = true;
                    }
                }
            }

            if (!merged) {
                for (uint32_t s = 2u; s <= 3u && !merged; ++s) {
                    if (rel_slot[s] == UINT32_MAX || rel_slot[s + 1u] == UINT32_MAX) {
                        continue;
                    }
                    const DseByteStore *slots[2] = {
                        &cands[rel_slot[s]],
                        &cands[rel_slot[s + 1u]]
                    };
                    if (dse_try_plan_byte_merge(mod, fn, target, blk_ro, slots, 2u, &plan)) {
                        for (uint32_t k = 0u; k < 2u; ++k) {
                            uint32_t ci = rel_slot[s + k];
                            cands[ci].consumed = true;
                            del_pos[cands[ci].blk_pos] = true;
                        }
                        plan_at[plan.max_pos] = nplans;
                        plans[nplans++] = plan;
                        merged = true;
                    }
                }
            }
        }

        if (nplans > 0u) {
            PirInstIdVec new_insts = {NULL, 0u, 0u};
            pir_inst_vec_reserve(&new_insts, n + nplans * 4u);
            for (uint32_t j = 0u; j < n; ++j) {
                uint32_t pi = plan_at[j];
                if (pi != UINT32_MAX) {
                    const DseStoreMergePlan *p = &plans[pi];
                    if (p->align_bump.bump_gid != PIR_INVALID_ID &&
                        p->align_bump.bump_gid < mod->globals.len &&
                        mod->globals.data[p->align_bump.bump_gid].align < p->align_bump.bump_align) {
                        mod->globals.data[p->align_bump.bump_gid].align = p->align_bump.bump_align;
                    }
                    if (p->align_bump.bump_alloca != PIR_INVALID_ID &&
                        p->align_bump.bump_alloca < fn->insts.len &&
                        fn->insts.data[p->align_bump.bump_alloca].align < p->align_bump.bump_align) {
                        fn->insts.data[p->align_bump.bump_alloca].align = p->align_bump.bump_align;
                    }
                    PirType mty = (p->width == 4u)
                                  ? pir_type_scalar(PIR_SCALAR_I32)
                                  : pir_type_scalar(PIR_SCALAR_I16);
                    PirOperand val_op;
                    if (p->is_const) {
                        val_op = pir_op_imm_i(p->const_packed, false, mty);
                    } else if (p->is_mixed) {
                        PirType rty = fn->values.data[p->slice_root].type;
                        uint32_t rbits = pir_scalar_int_bits(rty);
                        uint32_t poss_bits = 0xFFFFFFFFu;
                        val_op = pir_op_val(p->slice_root, rty);
                        if (rbits > 32u) {
                            PirValueId tv = pir_lower_emit_un(mod, fn, (PirBlockId)b, &new_insts,
                                                              PIR_OP_TRUNC, mty, val_op,
                                                              p->src_line, p->loc_idx,
                                                              PIR_INVALID_ID);
                            val_op = pir_op_val(tv, mty);
                        } else if (rbits < 32u) {
                            PirValueId zv = pir_lower_emit_un(mod, fn, (PirBlockId)b, &new_insts,
                                                              PIR_OP_ZEXT, mty, val_op,
                                                              p->src_line, p->loc_idx,
                                                              PIR_INVALID_ID);
                            val_op = pir_op_val(zv, mty);
                            poss_bits = (1u << rbits) - 1u;
                        }
                        if (p->mixed_delta > 0) {
                            uint32_t sh = (uint32_t)p->mixed_delta;
                            PirValueId sv = pir_lower_emit_bin(mod, fn, (PirBlockId)b, &new_insts,
                                                               PIR_OP_SHL, mty, PIR_FLAG_NONE,
                                                               val_op,
                                                               pir_op_imm_i((uint64_t)sh, false, mty),
                                                               p->src_line, p->loc_idx,
                                                               PIR_INVALID_ID);
                            val_op = pir_op_val(sv, mty);
                            poss_bits <<= sh;
                        } else if (p->mixed_delta < 0) {
                            uint32_t sh = (uint32_t)(-p->mixed_delta);
                            PirValueId sv = pir_lower_emit_bin(mod, fn, (PirBlockId)b, &new_insts,
                                                               PIR_OP_SHR, mty, PIR_FLAG_NONE,
                                                               val_op,
                                                               pir_op_imm_i((uint64_t)sh, false, mty),
                                                               p->src_line, p->loc_idx,
                                                               PIR_INVALID_ID);
                            val_op = pir_op_val(sv, mty);
                            poss_bits >>= sh;
                        }
                        if ((poss_bits & ~p->mixed_keep) != 0u) {
                            PirValueId av = pir_lower_emit_bin(mod, fn, (PirBlockId)b, &new_insts,
                                                               PIR_OP_AND, mty, PIR_FLAG_NONE,
                                                               val_op,
                                                               pir_op_imm_i((uint64_t)p->mixed_keep, false, mty),
                                                               p->src_line, p->loc_idx,
                                                               PIR_INVALID_ID);
                            val_op = pir_op_val(av, mty);
                        }
                        if (p->mixed_const != 0u) {
                            PirValueId ov = pir_lower_emit_bin(mod, fn, (PirBlockId)b, &new_insts,
                                                               PIR_OP_OR, mty, PIR_FLAG_NONE,
                                                               val_op,
                                                               pir_op_imm_i((uint64_t)p->mixed_const, false, mty),
                                                               p->src_line, p->loc_idx,
                                                               PIR_INVALID_ID);
                            val_op = pir_op_val(ov, mty);
                        }
                    } else {
                        PirType rty = fn->values.data[p->slice_root].type;
                        val_op = pir_op_val(p->slice_root, rty);
                        if (pir_scalar_int_bits(rty) > (uint32_t)p->width * 8u) {
                            PirValueId tv = pir_lower_emit_un(mod, fn, (PirBlockId)b, &new_insts,
                                                              PIR_OP_TRUNC, mty, val_op,
                                                              p->src_line, p->loc_idx,
                                                              PIR_INVALID_ID);
                            val_op = pir_op_val(tv, mty);
                        }
                        if (p->need_bswap) {
                            PirValueId bv = pir_lower_emit_un(mod, fn, (PirBlockId)b, &new_insts,
                                                              PIR_OP_BSWAP, mty, val_op,
                                                              p->src_line, p->loc_idx,
                                                              PIR_INVALID_ID);
                            val_op = pir_op_val(bv, mty);
                        }
                    }
                    PirInst st = pir_make_inst(PIR_OP_STORE, mty, p->src_line, p->loc_idx);
                    st.align         = p->store_align;
                    st.tbaa          = PIR_TBAA_ANY; /* Widened merged store must stay aliases-all. */
                    st.operand_count = 2u;
                    st.operands      = pir_alloc_ops(mod, 2u);
                    st.operands[0]   = val_op;
                    st.operands[1]   = p->dst_ptr;
                    pir_fn_append_inst(fn, &new_insts, st);
                } else if (!del_pos[j]) {
                    PIR_VEC_PUSH(&new_insts, fn->blocks.data[b].insts.data[j]);
                }
            }
            free(fn->blocks.data[b].insts.data);
            fn->blocks.data[b].insts = new_insts;
            any_changed = true;
        }

        free(plan_at);
        free(del_pos);
        free(plans);
        free(cands);
    }

    return any_changed;
}

/* =========================================================================
 * Cross-Block Diamond-Arm / Immediate-Successor Dead Store Elimination
 * =========================================================================
 * Kills non-volatile stores in block B that are unobserved in B and
 * unconditionally overwritten at the start of every successor of B (for
 * non-backedge `jmp` / `br` terminators) before any aliasing load, barrier,
 * call, or trap. */

typedef struct {
    PirOperand ptr;
    PirPtrInfo ptr_info;
    uint32_t   size;
    uint8_t    tbaa;
} DseTrailingRead;

static bool dse_store_covers_range(const DseCtx *ctx,
                                   PirOperand dst_ptr, const PirPtrInfo *dst_pi,
                                   uint32_t dst_sz, uint16_t dst_as,
                                   PirOperand cov_ptr, const PirPtrInfo *cov_pi,
                                   uint32_t cov_sz, uint16_t cov_as) {
    if (dst_as != cov_as || dst_sz == 0u || cov_sz < dst_sz) return false;
    if (cov_sz == dst_sz &&
        dse_alias_query(ctx, dst_ptr, dst_pi, dst_sz, cov_ptr, cov_pi, cov_sz) == PIR_ALIAS_MUST) {
        return true;
    }
    if (dst_pi->has_offset && cov_pi->has_offset &&
        pir_alias_compare_bases(ctx->mod, dst_pi, cov_pi) == PIR_BASE_SAME &&
        cov_pi->offset <= dst_pi->offset) {
        uint64_t rel = (uint64_t)dst_pi->offset - (uint64_t)cov_pi->offset;
        if (rel > (uint64_t)cov_sz || (uint64_t)dst_sz > (uint64_t)cov_sz - rel) return false;
        uint8_t ptr_b = ctx->target->ptr_bytes;
        if (ptr_b < 8u && (!dst_pi->all_inbounds || !cov_pi->all_inbounds)) {
            uint64_t mask = pir_ptr_int_mask(ptr_b);
            if ((((uint64_t)cov_pi->offset + rel) & mask) != ((uint64_t)dst_pi->offset & mask)) {
                return false;
            }
        }
        return true;
    }
    return false;
}

static bool dse_path_overwrites_store(const DseCtx *ctx, PirBlockId origin_b, PirBlockId cur_b,
                                      PirOperand st_ptr, const PirPtrInfo *st_pi,
                                      uint32_t st_sz, uint16_t st_as, uint8_t st_tbaa,
                                      uint32_t depth, uint32_t *budget) {
    const PirFunction *fn = ctx->fn;
    if (cur_b >= fn->blocks.len || *budget == 0u) return false;
    (*budget)--;

    const PirBlock *sblk = &fn->blocks.data[cur_b];
    if (sblk->insts.len == 0u) return false;
    uint8_t ptr_b  = ctx->target->ptr_bytes;
    uint32_t ninst = sblk->insts.len;
    uint32_t limit = (ninst < 48u) ? ninst : 48u;

    for (uint32_t k = 0u; k < limit; ++k) {
        const PirInst *sins = &fn->insts.data[sblk->insts.data[k]];
        if (pir_inst_is_dbg(sins)) continue;
        uint32_t seff = pir_inst_effects(ctx->mod, fn, sins);
        if (sins->op == PIR_OP_STORE) {
            if ((seff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP)) != 0u ||
                sins->operand_count < 2u || (sins->flags & PIR_FLAG_VOLATILE) != 0u) {
                return false;
            }
            uint32_t osz = pir_type_bits(sins->ty, ptr_b) / 8u;
            if (osz >= st_sz) {
                PirType opty = pir_lower_resolve_ptr_type(ctx->mod, fn, sins->operands[1]);
                if (opty.kind == PIR_TYPE_SCALAR && opty.u.scalar == PIR_SCALAR_PTR) {
                    PirPtrInfo opi = pir_alias_decompose(fn, sins->operands[1], ptr_b);
                    if (dse_store_covers_range(ctx, st_ptr, st_pi, st_sz, st_as,
                                               sins->operands[1], &opi, osz, opty.addrspace)) {
                        return true;
                    }
                }
            }
        } else if (sins->op == PIR_OP_LOAD) {
            if ((seff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP)) != 0u ||
                sins->operand_count < 1u) {
                return false;
            }
            uint32_t lsz = pir_type_bits(sins->ty, ptr_b) / 8u;
            if (lsz == 0u) return false;
            uint8_t ld_tbaa = ((sins->flags & PIR_FLAG_VOLATILE) == 0u) ? sins->tbaa : PIR_TBAA_ANY;
            PirPtrInfo lpi = pir_alias_decompose(fn, sins->operands[0], ptr_b);
            if (!dse_rodata_load_ignores_store(ctx->mod, &lpi, st_pi) &&
                dse_alias_query_tbaa(ctx, st_ptr, st_pi, st_sz, st_tbaa,
                                     sins->operands[0], &lpi, lsz, ld_tbaa) != PIR_ALIAS_NO) {
                return false;
            }
        } else if ((seff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM)) != 0u) {
            return false;
        }
    }

    /* If we scanned the entire block without an aliasing read or barrier, follow
     * non-backedge JMP/BR successors (up to depth hops) to catch diamond joins. */
    if (depth == 0u || limit < ninst) return false;
    const PirInst *term = &fn->insts.data[sblk->insts.data[ninst - 1u]];
    PirBlockId nexts[2];
    uint32_t nnext = 0u;
    if (term->op == PIR_OP_JMP) {
        nexts[0] = term->targets[0].target;
        nnext = 1u;
    } else if (term->op == PIR_OP_BR) {
        nexts[0] = term->targets[0].target;
        nexts[1] = term->targets[1].target;
        nnext = (nexts[0] == nexts[1]) ? 1u : 2u;
    } else {
        return false;
    }

    for (uint32_t ni = 0u; ni < nnext; ++ni) {
        PirBlockId nb = nexts[ni];
        if (nb >= fn->blocks.len || nb == cur_b || nb == origin_b ||
            pir_dom_dominates(ctx->dom, nb, cur_b) ||
            pir_dom_dominates(ctx->dom, nb, origin_b)) {
            return false;
        }
        if (!dse_path_overwrites_store(ctx, origin_b, nb, st_ptr, st_pi,
                                       st_sz, st_as, st_tbaa, depth - 1u, budget)) {
            return false;
        }
    }
    return true;
}

static bool dse_eliminate_cross_block_stores(DseCtx *ctx) {
    PirFunction *fn = ctx->fn;
    if (fn->blocks.len <= 1u) return false;
    uint8_t ptr_b = ctx->target->ptr_bytes;
    bool any_changed = false;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!ctx->cfg->reachable[b]) continue;
        PirBlock *blk = &fn->blocks.data[b];
        uint32_t n = blk->insts.len;
        if (n < 2u) continue;

        const PirInst *term = &fn->insts.data[blk->insts.data[n - 1u]];
        PirBlockId succs[2];
        uint32_t nsucc = 0u;
        if (term->op == PIR_OP_JMP) {
            succs[0] = term->targets[0].target;
            nsucc = 1u;
        } else if (term->op == PIR_OP_BR) {
            succs[0] = term->targets[0].target;
            succs[1] = term->targets[1].target;
            nsucc = (succs[0] == succs[1]) ? 1u : 2u;
        } else {
            continue;
        }

        bool succs_ok = true;
        for (uint32_t si = 0u; si < nsucc; ++si) {
            /* Never cross a backedge (succ dominating b could rebind succ's block params). */
            if (succs[si] >= fn->blocks.len || succs[si] == b ||
                pir_dom_dominates(ctx->dom, succs[si], b)) {
                succs_ok = false;
                break;
            }
        }
        if (!succs_ok) continue;

        if (n > ctx->dead_cap) {
            free(ctx->dead_buf);
            ctx->dead_buf = (bool *)malloc(n * sizeof(bool));
            if (!ctx->dead_buf) abort();
            ctx->dead_cap = n;
        }
        bool *dead = ctx->dead_buf;
        memset(dead, 0, n * sizeof(bool));

        DseTrailingRead reads_after[32];
        uint32_t nreads = 0u;
        bool blk_killed = false;
        uint32_t scan_budget = 64u;

        for (uint32_t j = n - 1u; j > 0u && scan_budget > 0u; --j) {
            uint32_t pos = j - 1u;
            scan_budget--;
            const PirInst *ins = &fn->insts.data[blk->insts.data[pos]];
            if (pir_inst_is_dbg(ins)) continue;
            uint32_t eff = pir_inst_effects(ctx->mod, fn, ins);

            if (ins->op == PIR_OP_LOAD) {
                if ((eff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP)) != 0u ||
                    ins->operand_count < 1u || nreads >= 32u) {
                    break;
                }
                uint32_t lsz = pir_type_bits(ins->ty, ptr_b) / 8u;
                if (lsz == 0u) break;
                reads_after[nreads].ptr      = ins->operands[0];
                reads_after[nreads].ptr_info = pir_alias_decompose(fn, ins->operands[0], ptr_b);
                reads_after[nreads].size     = lsz;
                reads_after[nreads].tbaa     = ((ins->flags & PIR_FLAG_VOLATILE) == 0u) ? ins->tbaa : PIR_TBAA_ANY;
                nreads++;
            } else if (ins->op == PIR_OP_STORE) {
                if ((eff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP)) != 0u ||
                    (ins->flags & PIR_FLAG_VOLATILE) != 0u || ins->operand_count < 2u) {
                    break;
                }
                uint32_t ssz = pir_type_bits(ins->ty, ptr_b) / 8u;
                if (ssz == 0u) break;
                uint8_t st_tbaa = ins->tbaa;
                PirType pty = pir_lower_resolve_ptr_type(ctx->mod, fn, ins->operands[1]);
                if (pty.kind != PIR_TYPE_SCALAR || pty.u.scalar != PIR_SCALAR_PTR) continue;
                PirPtrInfo spi = pir_alias_decompose(fn, ins->operands[1], ptr_b);

                bool observed = false;
                for (uint32_t rk = 0u; rk < nreads; ++rk) {
                    if (dse_rodata_load_ignores_store(ctx->mod, &reads_after[rk].ptr_info, &spi)) {
                        continue;
                    }
                    if (dse_alias_query_tbaa(ctx, ins->operands[1], &spi, ssz, st_tbaa,
                                             reads_after[rk].ptr, &reads_after[rk].ptr_info,
                                             reads_after[rk].size, reads_after[rk].tbaa) != PIR_ALIAS_NO) {
                        observed = true;
                        break;
                    }
                }
                if (observed) continue;

                bool covered_all = true;
                uint32_t budget = 8u;
                for (uint32_t si = 0u; si < nsucc; ++si) {
                    if (!dse_path_overwrites_store(ctx, (PirBlockId)b, succs[si],
                                                   ins->operands[1], &spi,
                                                   ssz, pty.addrspace, st_tbaa, 2u, &budget)) {
                        covered_all = false;
                        break;
                    }
                }
                if (covered_all) {
                    dead[pos]  = true;
                    blk_killed = true;
                }
            } else if ((eff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM)) != 0u) {
                break;
            }
        }

        if (blk_killed) {
            uint32_t out = 0u;
            for (uint32_t j = 0u; j < n; ++j) {
                if (!dead[j]) blk->insts.data[out++] = blk->insts.data[j];
            }
            blk->insts.len = out;
            any_changed = true;
        }
    }
    return any_changed;
}

/* =========================================================================
 * Cross-Target Adjacent Narrow Constant / Zero Store Coalescing
 * =========================================================================
 * Merges adjacent non-volatile constant integer (and f32 +0.0) stores of
 * widths {1, 2, 4} bytes into wider native integer stores {i16, i32, i64}
 * bounded by target->caps.max_int_bits, target->is_big_endian, and
 * target->caps.has_fast_unaligned / proven alignment. */

typedef struct {
    uint32_t      blk_pos;
    PirOperand    ptr;
    PirPtrInfo    ptr_info;
    PirOperand    base_op;
    int64_t       base_off;
    bool          has_base_off;
    PirOperand    dyn_base;
    PirOperand    dyn_idx;
    DseDynExtKind dyn_ext;
    int64_t       dyn_off;
    bool          has_dyn_off;
    uint16_t      addrspace;
    uint32_t      align;
    uint8_t       tbaa;
    uint8_t       width;    /* 1, 2, or 4 */
    uint8_t       bytes[4]; /* Exact memory bytes in target byte order */
    uint32_t      src_line;
    uint32_t      loc_idx;
    bool          consumed;
} DseConstStore;

typedef struct {
    uint32_t     max_pos;
    uint8_t      width;    /* 2, 4, or 8 */
    uint64_t     const_packed;
    uint32_t     store_align;
    DseAlignBump align_bump;
    PirOperand   dst_ptr;
    uint32_t     src_line;
    uint32_t     loc_idx;
} DseConstMergePlan;

static bool dse_extract_f32_pos_zero(const PirFunction *fn, PirOperand op) {
    if (op.kind == PIR_OPER_IMM_FLOAT) {
        op.type = pir_type_scalar(PIR_SCALAR_F32);
        return pir_imm_float_bits(&op) == 0u;
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did != PIR_INVALID_ID && did < fn->insts.len) {
            const PirInst *d = &fn->insts.data[did];
            if (d->op == PIR_OP_CONST && d->operand_count == 1u &&
                d->operands[0].kind == PIR_OPER_IMM_FLOAT) {
                PirOperand fop = d->operands[0];
                fop.type = pir_type_scalar(PIR_SCALAR_F32);
                return pir_imm_float_bits(&fop) == 0u;
            }
        }
    }
    return false;
}

static bool dse_const_cands_rel_offset(const PirModule *mod, uint8_t ptr_bytes,
                                       const DseConstStore *a, const DseConstStore *b,
                                       uint64_t max_dist, int64_t *diff_out) {
    if (a->addrspace != b->addrspace) return false;
    int64_t diff = 0;
    bool matched = false;
    if (a->ptr_info.has_offset && b->ptr_info.has_offset &&
        pir_alias_compare_bases(mod, &a->ptr_info, &b->ptr_info) == PIR_BASE_SAME) {
        int64_t oa = a->ptr_info.offset;
        int64_t ob = b->ptr_info.offset;
        if (ob >= oa && (uint64_t)ob - (uint64_t)oa <= max_dist) {
            diff = (int64_t)((uint64_t)ob - (uint64_t)oa);
            matched = true;
        } else if (oa > ob && (uint64_t)oa - (uint64_t)ob <= max_dist) {
            diff = -(int64_t)((uint64_t)oa - (uint64_t)ob);
            matched = true;
        }
        if (matched && ptr_bytes < 8u && (!a->ptr_info.all_inbounds || !b->ptr_info.all_inbounds)) {
            uint64_t mask = pir_ptr_int_mask(ptr_bytes);
            if ((((uint64_t)oa + (uint64_t)diff) & mask) != ((uint64_t)ob & mask)) {
                matched = false;
            }
        }
    }
    if (!matched && a->has_base_off && b->has_base_off &&
        pir_operand_eq_exact(a->base_op, b->base_op)) {
        int64_t oa = a->base_off;
        int64_t ob = b->base_off;
        if (ob >= oa && (uint64_t)ob - (uint64_t)oa <= max_dist) {
            diff = (int64_t)((uint64_t)ob - (uint64_t)oa);
            matched = true;
        } else if (oa > ob && (uint64_t)oa - (uint64_t)ob <= max_dist) {
            diff = -(int64_t)((uint64_t)oa - (uint64_t)ob);
            matched = true;
        }
    }
    if (!matched && a->has_dyn_off && b->has_dyn_off &&
        a->dyn_ext == b->dyn_ext &&
        pir_operand_eq_exact(a->dyn_base, b->dyn_base) &&
        pir_operand_eq_exact(a->dyn_idx, b->dyn_idx)) {
        int64_t oa = a->dyn_off;
        int64_t ob = b->dyn_off;
        if (ob >= oa && (uint64_t)ob - (uint64_t)oa <= max_dist) {
            diff = (int64_t)((uint64_t)ob - (uint64_t)oa);
            matched = true;
        } else if (oa > ob && (uint64_t)oa - (uint64_t)ob <= max_dist) {
            diff = -(int64_t)((uint64_t)oa - (uint64_t)ob);
            matched = true;
        }
    }
    if (!matched) return false;
    *diff_out = diff;
    return true;
}

static bool dse_can_merge_const_window(const PirModule *mod, const PirFunction *fn,
                                       const PirTargetSpec *target, const PirBlock *blk,
                                       const DseConstStore *const *members, uint32_t nmem,
                                       uint32_t *max_pos_out) {
    uint32_t min_pos = members[0]->blk_pos;
    uint32_t max_pos = members[0]->blk_pos;
    for (uint32_t k = 1u; k < nmem; ++k) {
        if (members[k]->blk_pos < min_pos) min_pos = members[k]->blk_pos;
        if (members[k]->blk_pos > max_pos) max_pos = members[k]->blk_pos;
    }
    if (max_pos - min_pos > 64u) return false;

    uint8_t ptr_b = target->ptr_bytes;
    for (uint32_t j = min_pos + 1u; j < max_pos; ++j) {
        bool is_mem = false;
        for (uint32_t k = 0u; k < nmem; ++k) {
            if (members[k]->blk_pos == j) { is_mem = true; break; }
        }
        if (is_mem) continue;

        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (pir_inst_is_dbg(ins)) continue;
        uint32_t eff = pir_inst_effects(mod, fn, ins);
        if ((eff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP)) != 0u) return false;

        if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u) {
            uint32_t lsz = pir_type_bits(ins->ty, ptr_b) / 8u;
            if (lsz == 0u) lsz = 1u;
            uint8_t ins_tbaa = ((ins->flags & PIR_FLAG_VOLATILE) == 0u) ? ins->tbaa : PIR_TBAA_ANY;
            PirPtrInfo linfo = pir_alias_decompose(fn, ins->operands[0], ptr_b);
            for (uint32_t k = 0u; k < nmem; ++k) {
                if (dse_rodata_load_ignores_store(mod, &linfo, &members[k]->ptr_info)) continue;
                if (dse_alias_query_cached_tbaa(mod, members[k]->ptr, &members[k]->ptr_info,
                                                members[k]->width, members[k]->tbaa,
                                                ins->operands[0], &linfo, lsz, ins_tbaa, ptr_b) != PIR_ALIAS_NO) {
                    return false;
                }
            }
        } else if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u) {
            uint32_t ssz = pir_type_bits(ins->ty, ptr_b) / 8u;
            if (ssz == 0u) ssz = 1u;
            uint8_t ins_tbaa = ((ins->flags & PIR_FLAG_VOLATILE) == 0u) ? ins->tbaa : PIR_TBAA_ANY;
            PirPtrInfo sinfo = pir_alias_decompose(fn, ins->operands[1], ptr_b);
            for (uint32_t k = 0u; k < nmem; ++k) {
                if (dse_alias_query_cached_tbaa(mod, members[k]->ptr, &members[k]->ptr_info,
                                                members[k]->width, members[k]->tbaa,
                                                ins->operands[1], &sinfo, ssz, ins_tbaa, ptr_b) != PIR_ALIAS_NO) {
                    return false;
                }
            }
        } else if ((eff & (PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM)) != 0u) {
            return false;
        }
    }

    *max_pos_out = max_pos;
    return true;
}

static bool dse_merge_adjacent_const_stores(PirModule *mod, PirFunction *fn,
                                            const PirTargetSpec *target) {
    uint32_t max_int_bits = (target->caps.max_int_bits > 0u)
                            ? (uint32_t)target->caps.max_int_bits : 64u;
    if (target->arch == PIR_ARCH_AVR || max_int_bits < 16u || target->ptr_bytes < 2u) {
        return false;
    }
    uint32_t max_merge_bytes = max_int_bits / 8u;
    if (max_merge_bytes > 8u) max_merge_bytes = 8u;
    uint8_t ptr_b = target->ptr_bytes;
    bool is_be    = target->is_big_endian;
    bool any_changed = false;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        uint32_t n = fn->blocks.data[b].insts.len;
        if (n < 2u) continue;

        uint32_t n_cstore = 0u;
        for (uint32_t j = 0u; j < n; ++j) {
            const PirInst *ins = &fn->insts.data[fn->blocks.data[b].insts.data[j]];
            if (ins->op == PIR_OP_STORE && ins->operand_count == 2u &&
                (ins->flags & PIR_FLAG_VOLATILE) == 0u &&
                ins->ty.kind == PIR_TYPE_SCALAR &&
                (ins->ty.u.scalar == PIR_SCALAR_I8 || ins->ty.u.scalar == PIR_SCALAR_I16 ||
                 ins->ty.u.scalar == PIR_SCALAR_I32 || ins->ty.u.scalar == PIR_SCALAR_F32)) {
                n_cstore++;
            }
        }
        if (n_cstore < 2u) continue;

        DseConstStore *cands = (DseConstStore *)calloc(n_cstore, sizeof(DseConstStore));
        if (!cands) abort();
        uint32_t ncands = 0u;

        for (uint32_t j = 0u; j < n; ++j) {
            const PirInst *ins = &fn->insts.data[fn->blocks.data[b].insts.data[j]];
            if (ins->op != PIR_OP_STORE || ins->operand_count != 2u ||
                (ins->flags & PIR_FLAG_VOLATILE) != 0u || ins->ty.kind != PIR_TYPE_SCALAR) {
                continue;
            }
            uint8_t width = 0u;
            bool is_f32 = false;
            switch (ins->ty.u.scalar) {
                case PIR_SCALAR_I8:  width = 1u; break;
                case PIR_SCALAR_I16: width = 2u; break;
                case PIR_SCALAR_I32: width = 4u; break;
                case PIR_SCALAR_F32: width = 4u; is_f32 = true; break;
                case PIR_SCALAR_VOID:
                case PIR_SCALAR_I64:
                case PIR_SCALAR_I128:
                case PIR_SCALAR_IPTR:
                case PIR_SCALAR_F16:
                case PIR_SCALAR_F64:
                case PIR_SCALAR_PTR:
                case PIR_SCALAR_VALIST:
                    continue;
            }
            if ((uint32_t)width >= max_merge_bytes) continue;
            if (ins->operands[1].kind != PIR_OPER_VAL && ins->operands[1].kind != PIR_OPER_SYM) {
                continue;
            }
            uint32_t eff = pir_inst_effects(mod, fn, ins);
            if ((eff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP)) != 0u) continue;

            PirType pty = pir_lower_resolve_ptr_type(mod, fn, ins->operands[1]);
            if (pty.kind != PIR_TYPE_SCALAR || pty.u.scalar != PIR_SCALAR_PTR) continue;
            if (target->readonly_addrspace != 0u && pty.addrspace == target->readonly_addrspace) {
                continue;
            }

            uint8_t sbytes[4] = { 0u, 0u, 0u, 0u };
            if (is_f32) {
                if (!dse_extract_f32_pos_zero(fn, ins->operands[0])) continue;
            } else {
                uint64_t cv = 0u;
                if (!pir_op_const_int(fn, ins->operands[0], &cv)) continue;
                for (uint8_t bi = 0u; bi < width; ++bi) {
                    uint32_t sh = is_be ? ((uint32_t)(width - 1u - bi) * 8u) : ((uint32_t)bi * 8u);
                    sbytes[bi] = (uint8_t)((cv >> sh) & 0xFFu);
                }
            }

            DseConstStore *c = &cands[ncands++];
            c->blk_pos      = j;
            c->ptr          = ins->operands[1];
            c->ptr_info     = pir_alias_decompose(fn, ins->operands[1], ptr_b);
            c->has_base_off = dse_strip_const_ptr_offset(fn, ins->operands[1], ptr_b,
                                                         &c->base_op, &c->base_off);
            c->has_dyn_off  = dse_decompose_dyn_ptr_offset(fn, ins->operands[1], ptr_b,
                                                           &c->dyn_base, &c->dyn_idx,
                                                           &c->dyn_ext, &c->dyn_off);
            c->addrspace    = pty.addrspace;
            c->align        = ins->align;
            c->tbaa         = ins->tbaa;
            c->width        = width;
            memcpy(c->bytes, sbytes, 4u);
            c->src_line     = ins->src_line;
            c->loc_idx      = ins->loc_idx;
        }

        if (ncands < 2u) {
            free(cands);
            continue;
        }

        DseConstMergePlan *plans = (DseConstMergePlan *)malloc(ncands * sizeof(DseConstMergePlan));
        bool *del_pos = (bool *)calloc(n, sizeof(bool));
        uint32_t *plan_at = (uint32_t *)malloc(n * sizeof(uint32_t));
        if (!plans || !del_pos || !plan_at) abort();
        for (uint32_t j = 0u; j < n; ++j) plan_at[j] = UINT32_MAX;
        uint32_t nplans = 0u;

        const PirBlock *blk_ro = &fn->blocks.data[b];
        uint64_t max_dist = (uint64_t)(max_merge_bytes - 1u);

        for (uint32_t i = 0u; i < ncands; ++i) {
            if (cands[i].consumed) continue;

            typedef struct {
                uint32_t cand_idx;
                int64_t  rel_off;
            } GrpItem;
            GrpItem grp[16];
            uint32_t ngrp = 0u;
            grp[ngrp].cand_idx = i;
            grp[ngrp].rel_off  = 0;
            ngrp++;

            for (uint32_t m = i + 1u; m < ncands && ngrp < 16u; ++m) {
                if (cands[m].blk_pos - cands[i].blk_pos > 64u) break;
                if (cands[m].consumed) continue;
                int64_t diff = 0;
                if (!dse_const_cands_rel_offset(mod, ptr_b, &cands[i], &cands[m],
                                                max_dist, &diff)) {
                    continue;
                }
                /* Stop if cands[m] overlaps any byte already in grp (avoid reordering). */
                bool overlaps = false;
                for (uint32_t g = 0u; g < ngrp; ++g) {
                    int64_t ga = grp[g].rel_off;
                    int64_t gb = ga + (int64_t)cands[grp[g].cand_idx].width;
                    int64_t ma = diff;
                    int64_t mb = ma + (int64_t)cands[m].width;
                    if (ma < gb && ga < mb) { overlaps = true; break; }
                }
                if (overlaps) break;
                grp[ngrp].cand_idx = m;
                grp[ngrp].rel_off  = diff;
                ngrp++;
            }
            if (ngrp < 2u) continue;

            /* Insertion-sort grp by relative offset ascending. */
            for (uint32_t g = 1u; g < ngrp; ++g) {
                GrpItem key = grp[g];
                uint32_t p = g;
                while (p > 0u && grp[p - 1u].rel_off > key.rel_off) {
                    grp[p] = grp[p - 1u];
                    p--;
                }
                grp[p] = key;
            }

            static const uint8_t target_widths[3] = { 8u, 4u, 2u };
            bool merged = false;
            for (uint32_t wi = 0u; wi < 3u && !merged; ++wi) {
                uint8_t W = target_widths[wi];
                if ((uint32_t)W > max_merge_bytes) continue;

                for (uint32_t s = 0u; s < ngrp && !merged; ++s) {
                    int64_t start_off = grp[s].rel_off;
                    int64_t cur_off   = start_off;
                    const DseConstStore *members[8];
                    uint32_t mem_idxs[8];
                    uint32_t nmem = 0u;
                    bool includes_i = false;

                    for (uint32_t g = s; g < ngrp && cur_off < start_off + (int64_t)W; ++g) {
                        if (grp[g].rel_off != cur_off) break;
                        const DseConstStore *cs = &cands[grp[g].cand_idx];
                        if (cur_off + (int64_t)cs->width > start_off + (int64_t)W || nmem >= 8u) {
                            break;
                        }
                        members[nmem]  = cs;
                        mem_idxs[nmem] = grp[g].cand_idx;
                        if (grp[g].cand_idx == i) includes_i = true;
                        nmem++;
                        cur_off += (int64_t)cs->width;
                    }
                    if (!includes_i || nmem < 2u || cur_off != start_off + (int64_t)W) continue;

                    DseAlignBump align_bump = { PIR_INVALID_ID, PIR_INVALID_ID, 0u };
                    uint32_t proven_al = dse_ptr_proven_align_ex(mod, fn, target, members[0]->ptr,
                                                                 &members[0]->ptr_info,
                                                                 members[0]->align,
                                                                 (uint32_t)W, 0u, &align_bump);
                    uint32_t store_al = 1u;
                    if (target->caps.has_fast_unaligned) {
                        store_al = (proven_al >= (uint32_t)W) ? (uint32_t)W : proven_al;
                        if (store_al == 0u || (store_al & (store_al - 1u)) != 0u) store_al = 1u;
                    } else {
                        if (proven_al < (uint32_t)W) continue;
                        store_al = (uint32_t)W;
                    }

                    uint32_t max_pos = 0u;
                    if (!dse_can_merge_const_window(mod, fn, target, blk_ro, members, nmem,
                                                    &max_pos)) {
                        continue;
                    }

                    uint8_t merged_bytes[8];
                    uint32_t bpos = 0u;
                    for (uint32_t k = 0u; k < nmem; ++k) {
                        for (uint8_t bi = 0u; bi < members[k]->width; ++bi) {
                            merged_bytes[bpos++] = members[k]->bytes[bi];
                        }
                    }
                    uint64_t packed = 0u;
                    for (uint8_t k = 0u; k < W; ++k) {
                        uint32_t sh = is_be ? ((uint32_t)(W - 1u - k) * 8u) : ((uint32_t)k * 8u);
                        packed |= ((uint64_t)merged_bytes[k] << sh);
                    }

                    DseConstMergePlan plan;
                    memset(&plan, 0, sizeof(plan));
                    plan.max_pos      = max_pos;
                    plan.width        = W;
                    plan.const_packed = packed;
                    plan.store_align  = store_al;
                    plan.align_bump   = align_bump;
                    plan.dst_ptr      = members[0]->ptr;
                    plan.src_line     = members[0]->src_line;
                    plan.loc_idx      = members[0]->loc_idx;

                    for (uint32_t k = 0u; k < nmem; ++k) {
                        cands[mem_idxs[k]].consumed        = true;
                        del_pos[members[k]->blk_pos]       = true;
                    }
                    plan_at[max_pos] = nplans;
                    plans[nplans++]  = plan;
                    merged = true;
                }
            }
        }

        if (nplans > 0u) {
            PirInstIdVec new_insts = {NULL, 0u, 0u};
            pir_inst_vec_reserve(&new_insts, n);
            for (uint32_t j = 0u; j < n; ++j) {
                uint32_t pi = plan_at[j];
                if (pi != UINT32_MAX) {
                    const DseConstMergePlan *p = &plans[pi];
                    if (p->align_bump.bump_gid != PIR_INVALID_ID &&
                        p->align_bump.bump_gid < mod->globals.len &&
                        mod->globals.data[p->align_bump.bump_gid].align < p->align_bump.bump_align) {
                        mod->globals.data[p->align_bump.bump_gid].align = p->align_bump.bump_align;
                    }
                    if (p->align_bump.bump_alloca != PIR_INVALID_ID &&
                        p->align_bump.bump_alloca < fn->insts.len &&
                        fn->insts.data[p->align_bump.bump_alloca].align < p->align_bump.bump_align) {
                        fn->insts.data[p->align_bump.bump_alloca].align = p->align_bump.bump_align;
                    }
                    PirType mty = (p->width == 8u) ? pir_type_scalar(PIR_SCALAR_I64)
                                : (p->width == 4u) ? pir_type_scalar(PIR_SCALAR_I32)
                                                   : pir_type_scalar(PIR_SCALAR_I16);
                    PirInst st = pir_make_inst(PIR_OP_STORE, mty, p->src_line, p->loc_idx);
                    st.align         = p->store_align;
                    st.tbaa          = PIR_TBAA_ANY; /* Widened coalesced store must stay aliases-all. */
                    st.operand_count = 2u;
                    st.operands      = pir_alloc_ops(mod, 2u);
                    st.operands[0]   = pir_op_imm_i(p->const_packed, false, mty);
                    st.operands[1]   = p->dst_ptr;
                    pir_fn_append_inst(fn, &new_insts, st);
                } else if (!del_pos[j]) {
                    PIR_VEC_PUSH(&new_insts, fn->blocks.data[b].insts.data[j]);
                }
            }
            free(fn->blocks.data[b].insts.data);
            fn->blocks.data[b].insts = new_insts;
            any_changed = true;
        }

        free(plan_at);
        free(del_pos);
        free(plans);
        free(cands);
    }

    return any_changed;
}

/* Recognize halfword extraction `trunc.i16(v)` or `trunc.i16(shr/sar(v, 0|16))`
 * (allowing redundant `& 0xFFFF` masks and lossless `copy`/`zext`/`sext`/`trunc`). */
static bool dse_extract_halfword_slice(const PirFunction *fn, PirOperand op,
                                       PirValueId *root_out, uint32_t *shift_out) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirValueId cur_v = op.u.val;

    for (uint32_t step = 0u; step < 4u; ++step) {
        PirInstId did = fn->values.data[cur_v].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
        const PirInst *ins = &fn->insts.data[did];
        if (ins->op == PIR_OP_COPY && ins->operand_count >= 1u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len) {
            cur_v = ins->operands[0].u.val;
            continue;
        }
        if (ins->op == PIR_OP_TRUNC && ins->operand_count == 1u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len) {
            cur_v = ins->operands[0].u.val;
            break;
        }
        return false;
    }

    uint32_t cur_bits = pir_scalar_int_bits(fn->values.data[cur_v].type);
    if (cur_bits < 32u || cur_bits > 64u) return false;

    for (uint32_t step = 0u; step < 4u; ++step) {
        PirInstId did = fn->values.data[cur_v].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) break;
        const PirInst *ins = &fn->insts.data[did];
        if (ins->op == PIR_OP_COPY && ins->operand_count >= 1u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len) {
            cur_v = ins->operands[0].u.val;
            continue;
        }
        if (ins->op == PIR_OP_AND && ins->operand_count == 2u) {
            uint64_t m = 0u;
            if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len &&
                pir_op_const_int(fn, ins->operands[1], &m) && (m & 0xFFFFu) == 0xFFFFu) {
                cur_v = ins->operands[0].u.val;
                continue;
            }
            if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < fn->values.len &&
                pir_op_const_int(fn, ins->operands[0], &m) && (m & 0xFFFFu) == 0xFFFFu) {
                cur_v = ins->operands[1].u.val;
                continue;
            }
        }
        break;
    }

    uint32_t shift = 0u;
    {
        PirInstId did = fn->values.data[cur_v].def_inst;
        if (did != PIR_INVALID_ID && did < fn->insts.len) {
            const PirInst *ins = &fn->insts.data[did];
            if ((ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR) && ins->operand_count == 2u &&
                ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len) {
                uint64_t sh = 0u;
                uint32_t sbits = pir_scalar_int_bits(ins->ty);
                if (pir_op_const_int(fn, ins->operands[1], &sh) &&
                    (sh == 0u || sh == 16u) && sh + 16u <= (uint64_t)sbits) {
                    shift = (uint32_t)sh;
                    cur_v = ins->operands[0].u.val;
                }
            }
        }
    }

    for (uint32_t step = 0u; step < 6u; ++step) {
        PirInstId did = fn->values.data[cur_v].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) break;
        const PirInst *ins = &fn->insts.data[did];
        if (ins->op == PIR_OP_COPY && ins->operand_count >= 1u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len) {
            cur_v = ins->operands[0].u.val;
            continue;
        }
        if (ins->op == PIR_OP_AND && ins->operand_count == 2u) {
            uint64_t m = 0u;
            if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len &&
                pir_op_const_int(fn, ins->operands[1], &m) && ((m >> shift) & 0xFFFFu) == 0xFFFFu) {
                cur_v = ins->operands[0].u.val;
                continue;
            }
            if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < fn->values.len &&
                pir_op_const_int(fn, ins->operands[0], &m) && ((m >> shift) & 0xFFFFu) == 0xFFFFu) {
                cur_v = ins->operands[1].u.val;
                continue;
            }
        }
        if ((ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT) && ins->operand_count == 1u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len) {
            uint32_t in_bits = pir_scalar_int_bits(fn->values.data[ins->operands[0].u.val].type);
            if (in_bits >= 32u && shift + 16u <= in_bits) {
                cur_v = ins->operands[0].u.val;
                continue;
            }
        }
        if (ins->op == PIR_OP_TRUNC && ins->operand_count == 1u &&
            ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < fn->values.len) {
            uint32_t out_bits = pir_scalar_int_bits(ins->ty);
            uint32_t in_bits  = pir_scalar_int_bits(fn->values.data[ins->operands[0].u.val].type);
            if (out_bits >= 32u && in_bits <= 64u && shift + 16u <= out_bits) {
                cur_v = ins->operands[0].u.val;
                continue;
            }
        }
        break;
    }

    uint32_t final_bits = pir_scalar_int_bits(fn->values.data[cur_v].type);
    if (final_bits < 32u || final_bits > 64u || shift + 16u > final_bits) return false;
    *root_out  = cur_v;
    *shift_out = shift;
    return true;
}

/* Merge 2 contiguous non-volatile `store.i16` instructions extracting the low and high
 * 16-bit halves of a single i32/i64 value into a single `store.i32` (strict alignment
 * and target-endianness checked). */
static bool dse_merge_adjacent_halfword_stores(PirModule *mod, PirFunction *fn,
                                               const PirTargetSpec *target) {
    if (target->arch == PIR_ARCH_AVR) return false;
    if (target->caps.max_int_bits > 0u && target->caps.max_int_bits < 32u) return false;
    uint8_t ptr_b = target->ptr_bytes;
    bool any_changed = false;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        uint32_t n = fn->blocks.data[b].insts.len;
        if (n < 2u) continue;

        uint32_t n_hstore = 0u;
        for (uint32_t j = 0u; j < n; ++j) {
            const PirInst *ins = &fn->insts.data[fn->blocks.data[b].insts.data[j]];
            if (ins->op == PIR_OP_STORE && ins->operand_count == 2u &&
                ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_I16 &&
                (ins->flags & PIR_FLAG_VOLATILE) == 0u) {
                n_hstore++;
            }
        }
        if (n_hstore < 2u) continue;

        DseByteStore *cands = (DseByteStore *)calloc(n_hstore, sizeof(DseByteStore));
        if (!cands) abort();
        uint32_t ncands = 0u;

        for (uint32_t j = 0u; j < n; ++j) {
            const PirInst *ins = &fn->insts.data[fn->blocks.data[b].insts.data[j]];
            if (ins->op != PIR_OP_STORE || ins->operand_count != 2u ||
                ins->ty.kind != PIR_TYPE_SCALAR || ins->ty.u.scalar != PIR_SCALAR_I16 ||
                (ins->flags & PIR_FLAG_VOLATILE) != 0u) {
                continue;
            }
            if (ins->operands[1].kind != PIR_OPER_VAL && ins->operands[1].kind != PIR_OPER_SYM) {
                continue;
            }
            uint32_t eff = pir_inst_effects(mod, fn, ins);
            if ((eff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP)) != 0u) continue;

            PirType pty = pir_lower_resolve_ptr_type(mod, fn, ins->operands[1]);
            if (pty.kind != PIR_TYPE_SCALAR || pty.u.scalar != PIR_SCALAR_PTR) continue;
            if (target->readonly_addrspace != 0u && pty.addrspace == target->readonly_addrspace) {
                continue;
            }

            PirValueId sroot = PIR_INVALID_ID;
            uint32_t sshift = 0u;
            if (!dse_extract_halfword_slice(fn, ins->operands[0], &sroot, &sshift)) {
                continue;
            }

            DseByteStore *c = &cands[ncands++];
            c->blk_pos      = j;
            c->ptr          = ins->operands[1];
            c->ptr_info     = pir_alias_decompose(fn, ins->operands[1], ptr_b);
            c->has_base_off = dse_strip_const_ptr_offset(fn, ins->operands[1], ptr_b,
                                                         &c->base_op, &c->base_off);
            c->has_dyn_off  = dse_decompose_dyn_ptr_offset(fn, ins->operands[1], ptr_b,
                                                           &c->dyn_base, &c->dyn_idx,
                                                           &c->dyn_ext, &c->dyn_off);
            c->addrspace    = pty.addrspace;
            c->align        = ins->align;
            c->tbaa         = ins->tbaa;
            c->is_slice     = true;
            c->slice_root   = sroot;
            c->slice_shift  = sshift;
            c->src_line     = ins->src_line;
            c->loc_idx      = ins->loc_idx;
        }

        if (ncands < 2u) {
            free(cands);
            continue;
        }

        DseStoreMergePlan *plans = (DseStoreMergePlan *)malloc(ncands * sizeof(DseStoreMergePlan));
        bool *del_pos = (bool *)calloc(n, sizeof(bool));
        uint32_t *plan_at = (uint32_t *)malloc(n * sizeof(uint32_t));
        if (!plans || !del_pos || !plan_at) abort();
        for (uint32_t j = 0u; j < n; ++j) plan_at[j] = UINT32_MAX;
        uint32_t nplans = 0u;

        const PirBlock *blk_ro = &fn->blocks.data[b];
        for (uint32_t i = 0u; i < ncands; ++i) {
            if (cands[i].consumed) continue;
            for (uint32_t m = i + 1u; m < ncands; ++m) {
                if (cands[m].blk_pos - cands[i].blk_pos > 64u) break;
                if (cands[m].consumed) continue;
                if (cands[m].slice_root != cands[i].slice_root) continue;
                int64_t diff = 0;
                if (!dse_cands_rel_offset(mod, ptr_b, &cands[i], &cands[m], &diff)) continue;
                if (diff != 2 && diff != -2) continue;

                const DseByteStore *lo_slot = (diff == 2) ? &cands[i] : &cands[m];
                const DseByteStore *hi_slot = (diff == 2) ? &cands[m] : &cands[i];
                bool is_le = (lo_slot->slice_shift == 0u && hi_slot->slice_shift == 16u);
                bool is_be = (lo_slot->slice_shift == 16u && hi_slot->slice_shift == 0u);
                if (!is_le && !is_be) continue;
                bool need_rot = (is_be != target->is_big_endian);
                if (need_rot && !target->caps.has_hw_rot) continue;

                DseAlignBump align_bump = { PIR_INVALID_ID, PIR_INVALID_ID, 0u };
                uint32_t proven_al = dse_ptr_proven_align_ex(mod, fn, target, lo_slot->ptr,
                                                             &lo_slot->ptr_info, lo_slot->align,
                                                             4u, 0u, &align_bump);
                uint32_t store_al = 1u;
                if (target->caps.has_fast_unaligned) {
                    store_al = (proven_al >= 4u) ? 4u : (proven_al >= 2u) ? 2u : 1u;
                } else {
                    if (proven_al < 4u) continue;
                    store_al = 4u;
                }

                /* Verify no intervening aliasing load/store/call/barrier/trap for 2-byte slots. */
                uint32_t min_pos = (lo_slot->blk_pos < hi_slot->blk_pos)
                                   ? lo_slot->blk_pos : hi_slot->blk_pos;
                uint32_t max_pos = (lo_slot->blk_pos > hi_slot->blk_pos)
                                   ? lo_slot->blk_pos : hi_slot->blk_pos;
                bool win_ok = true;
                for (uint32_t j = min_pos + 1u; j < max_pos; ++j) {
                    const PirInst *mid = &fn->insts.data[blk_ro->insts.data[j]];
                    if (pir_inst_is_dbg(mid)) continue;
                    uint32_t meff = pir_inst_effects(mod, fn, mid);
                    if ((meff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP)) != 0u) {
                        win_ok = false;
                        break;
                    }
                    if (mid->op == PIR_OP_LOAD && mid->operand_count >= 1u) {
                        uint32_t lsz = pir_type_bits(mid->ty, ptr_b) / 8u;
                        if (lsz == 0u) lsz = 1u;
                        uint8_t mtbaa = ((mid->flags & PIR_FLAG_VOLATILE) == 0u) ? mid->tbaa : PIR_TBAA_ANY;
                        PirPtrInfo linfo = pir_alias_decompose(fn, mid->operands[0], ptr_b);
                        if ((!dse_rodata_load_ignores_store(mod, &linfo, &lo_slot->ptr_info) &&
                             dse_alias_query_cached_tbaa(mod, lo_slot->ptr, &lo_slot->ptr_info, 2u, lo_slot->tbaa,
                                                         mid->operands[0], &linfo, lsz, mtbaa, ptr_b) != PIR_ALIAS_NO) ||
                            (!dse_rodata_load_ignores_store(mod, &linfo, &hi_slot->ptr_info) &&
                             dse_alias_query_cached_tbaa(mod, hi_slot->ptr, &hi_slot->ptr_info, 2u, hi_slot->tbaa,
                                                         mid->operands[0], &linfo, lsz, mtbaa, ptr_b) != PIR_ALIAS_NO)) {
                            win_ok = false;
                            break;
                        }
                    } else if (mid->op == PIR_OP_STORE && mid->operand_count >= 2u) {
                        uint32_t ssz = pir_type_bits(mid->ty, ptr_b) / 8u;
                        if (ssz == 0u) ssz = 1u;
                        uint8_t mtbaa = ((mid->flags & PIR_FLAG_VOLATILE) == 0u) ? mid->tbaa : PIR_TBAA_ANY;
                        PirPtrInfo sinfo = pir_alias_decompose(fn, mid->operands[1], ptr_b);
                        if (dse_alias_query_cached_tbaa(mod, lo_slot->ptr, &lo_slot->ptr_info, 2u, lo_slot->tbaa,
                                                        mid->operands[1], &sinfo, ssz, mtbaa, ptr_b) != PIR_ALIAS_NO ||
                            dse_alias_query_cached_tbaa(mod, hi_slot->ptr, &hi_slot->ptr_info, 2u, hi_slot->tbaa,
                                                        mid->operands[1], &sinfo, ssz, mtbaa, ptr_b) != PIR_ALIAS_NO) {
                            win_ok = false;
                            break;
                        }
                    } else if ((meff & (PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM)) != 0u) {
                        win_ok = false;
                        break;
                    }
                }
                if (!win_ok) continue;

                DseStoreMergePlan plan;
                memset(&plan, 0, sizeof(plan));
                plan.max_pos     = max_pos;
                plan.width       = 4u;
                plan.slice_root  = lo_slot->slice_root;
                plan.need_bswap  = need_rot; /* Reuse flag: rotr.i32 by 16 for opposite endian halves. */
                plan.store_align = store_al;
                plan.align_bump  = align_bump;
                plan.dst_ptr     = lo_slot->ptr;
                plan.src_line    = lo_slot->src_line;
                plan.loc_idx     = lo_slot->loc_idx;

                cands[i].consumed         = true;
                cands[m].consumed         = true;
                del_pos[lo_slot->blk_pos] = true;
                del_pos[hi_slot->blk_pos] = true;
                plan_at[max_pos]          = nplans;
                plans[nplans++]           = plan;
                break;
            }
        }

        if (nplans > 0u) {
            PirInstIdVec new_insts = {NULL, 0u, 0u};
            pir_inst_vec_reserve(&new_insts, n + nplans * 2u);
            PirType i32_ty = pir_type_scalar(PIR_SCALAR_I32);
            for (uint32_t j = 0u; j < n; ++j) {
                uint32_t pi = plan_at[j];
                if (pi != UINT32_MAX) {
                    const DseStoreMergePlan *p = &plans[pi];
                    if (p->align_bump.bump_gid != PIR_INVALID_ID &&
                        p->align_bump.bump_gid < mod->globals.len &&
                        mod->globals.data[p->align_bump.bump_gid].align < p->align_bump.bump_align) {
                        mod->globals.data[p->align_bump.bump_gid].align = p->align_bump.bump_align;
                    }
                    if (p->align_bump.bump_alloca != PIR_INVALID_ID &&
                        p->align_bump.bump_alloca < fn->insts.len &&
                        fn->insts.data[p->align_bump.bump_alloca].align < p->align_bump.bump_align) {
                        fn->insts.data[p->align_bump.bump_alloca].align = p->align_bump.bump_align;
                    }
                    PirType rty = fn->values.data[p->slice_root].type;
                    PirOperand val_op = pir_op_val(p->slice_root, rty);
                    if (pir_scalar_int_bits(rty) > 32u) {
                        PirValueId tv = pir_lower_emit_un(mod, fn, (PirBlockId)b, &new_insts,
                                                          PIR_OP_TRUNC, i32_ty, val_op,
                                                          p->src_line, p->loc_idx, PIR_INVALID_ID);
                        val_op = pir_op_val(tv, i32_ty);
                    }
                    if (p->need_bswap) {
                        PirValueId rv = pir_lower_emit_bin(mod, fn, (PirBlockId)b, &new_insts,
                                                           PIR_OP_ROTR, i32_ty, PIR_FLAG_NONE,
                                                           val_op, pir_op_imm_i(16u, false, i32_ty),
                                                           p->src_line, p->loc_idx, PIR_INVALID_ID);
                        val_op = pir_op_val(rv, i32_ty);
                    }
                    PirInst st = pir_make_inst(PIR_OP_STORE, i32_ty, p->src_line, p->loc_idx);
                    st.align         = p->store_align;
                    st.tbaa          = PIR_TBAA_ANY;
                    st.operand_count = 2u;
                    st.operands      = pir_alloc_ops(mod, 2u);
                    st.operands[0]   = val_op;
                    st.operands[1]   = p->dst_ptr;
                    pir_fn_append_inst(fn, &new_insts, st);
                } else if (!del_pos[j]) {
                    PIR_VEC_PUSH(&new_insts, fn->blocks.data[b].insts.data[j]);
                }
            }
            free(fn->blocks.data[b].insts.data);
            fn->blocks.data[b].insts = new_insts;
            any_changed = true;
        }

        free(plan_at);
        free(del_pos);
        free(plans);
        free(cands);
    }

    return any_changed;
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
            else if (op == PIR_OP_ALLOCA_PTR || op == PIR_OP_ALLOCA_DYN) has_alloca = true;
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
    if (has_alloca) {
        ctx.non_cap     = pir_fn_find_nonescaping_allocas(mod, fn, true, dse_nocapture_call_filter,
                                                          NULL, NULL);
        ctx.non_cap_cap = fn->insts.len;
    }
    ctx.bfs_vis           = bfs_vis;
    ctx.bfs_q             = bfs_q;
    ctx.changed           = promoted;

    dse_walk_dom_tree(&ctx, 0u);

    /* Apply forwarded load aliases across all blocks. */
    if (ctx.changed) {
        pir_fn_apply_val_alias(fn, alias, nvals);
    }

    if (dse_eliminate_cross_block_stores(&ctx)) {
        ctx.changed = true;
    }

    if (dse_merge_adjacent_byte_stores(mod, fn, target)) {
        ctx.changed = true;
    }

    if (dse_merge_adjacent_halfword_stores(mod, fn, target)) {
        ctx.changed = true;
    }

    if (dse_merge_adjacent_const_stores(mod, fn, target)) {
        ctx.changed = true;
    }

    bool changed = ctx.changed;
    free(ctx.non_cap);
    free(ctx.dead_buf);
    free(bfs_q);
    free(bfs_vis);
    free(block_is_readonly);
    free(alias);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
    return changed;
}
