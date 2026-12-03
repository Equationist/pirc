/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

#include "opt/opt.h"

#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "lower/lower.h"

typedef struct {
    PirInstId   alloca_inst;
    PirValueId  alloca_val;
    uint64_t    alloc_size;
    PirType     slot_type;
    bool        has_type;
    bool        promotable;
    PirValueId  zero_val;
    PirDbgId    dbg_var;
} Mem2RegSlot;

static uint32_t min_type_bytes(PirType ty, uint8_t ptr_bytes) {
    uint32_t bits = pir_type_bits(ty, ptr_bytes);
    return bits / 8u;
}

static void disqualify_in_ops(const PirOperand *ops, uint32_t n,
                              const int32_t *val_to_slot, uint32_t nvals,
                              Mem2RegSlot *slots) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL && ops[i].u.val < nvals) {
            int32_t si = val_to_slot[ops[i].u.val];
            if (si >= 0) slots[si].promotable = false;
        }
    }
}

typedef struct {
    PirModule     *mod;
    PirFunction   *fn;
    const PirDom  *dom;
    Mem2RegSlot   *slots;
    uint32_t       nslots;
    uint32_t       nblks;
    uint32_t       orig_nvals;
    int32_t       *val_to_slot;
    PirValueId    *phi_param;   /* [nslots * nblks] */
    PirValueId    *val_remap;   /* [orig_nvals] */
    PirValueIdVec *stacks;      /* [nslots] */
    PirInstIdVec   entry_zeros; /* Deferred zero consts to prepend to entry block */
} RenameCtx;

static void remap_ops(RenameCtx *ctx, PirOperand *ops, uint32_t n) {
    pir_ops_resolve_alias(ctx->val_remap, ctx->orig_nvals, ops, n);
}

static PirValueId get_or_make_zero(RenameCtx *ctx, uint32_t s) {
    if (ctx->slots[s].zero_val != PIR_INVALID_ID) {
        return ctx->slots[s].zero_val;
    }
    PirType ty = ctx->slots[s].slot_type;
    uint32_t ln = ctx->fn->blocks.data[0].src_line;
    PirType ety = (ty.kind == PIR_TYPE_VECTOR) ? pir_type_scalar(pir_vec_elem_scalar(ty.u.vec)) : ty;
    PirOperand zop = pir_type_is_float(ety) ? pir_op_imm_f(0u, ety) : pir_op_imm_i(0u, false, ety);
    /* Record to prepend to blocks[0].insts after rename_block finishes so we never
     * mutate blocks[0].insts while rename_block(ctx, 0) is iterating over it. */
    PirValueId zv = pir_emit_materialize_op(ctx->mod, ctx->fn, 0u, &ctx->entry_zeros,
                                            PIR_INVALID_ID, "m2r_z", ty, zop, ln, 0u);
    ctx->slots[s].zero_val = zv;
    return zv;
}

static PirValueId stack_top_or_zero(RenameCtx *ctx, uint32_t s) {
    if (ctx->stacks[s].len > 0u) {
        return ctx->stacks[s].data[ctx->stacks[s].len - 1u];
    }
    return get_or_make_zero(ctx, s);
}

static void append_phi_args_to_target(RenameCtx *ctx, PirInstId tid, uint32_t target_idx) {
    PirBranchTarget *bt_init = pir_inst_target(&ctx->fn->insts.data[tid], target_idx);
    PirBlockId succ = bt_init->target;
    if (succ >= ctx->nblks) return;
    uint32_t extra = 0u;
    for (uint32_t s = 0u; s < ctx->nslots; ++s) {
        if (ctx->phi_param[(size_t)s * ctx->nblks + succ] != PIR_INVALID_ID) extra++;
    }
    if (extra == 0u) return;

    uint32_t orig_cnt = bt_init->arg_count;
    PirOperand *orig_args = bt_init->args;
    PirOperand *nargs = pir_alloc_ops(ctx->mod, orig_cnt + extra);
    for (uint32_t i = 0u; i < orig_cnt; ++i) {
        nargs[i] = orig_args[i];
    }
    uint32_t pos = orig_cnt;
    for (uint32_t s = 0u; s < ctx->nslots; ++s) {
        if (ctx->phi_param[(size_t)s * ctx->nblks + succ] != PIR_INVALID_ID) {
            PirValueId v = stack_top_or_zero(ctx, s);
            nargs[pos++] = pir_op_val(v, ctx->slots[s].slot_type);
        }
    }
    /* Re-index fn->insts.data in case stack_top_or_zero grew fn->insts. */
    PirBranchTarget *bt = pir_inst_target(&ctx->fn->insts.data[tid], target_idx);
    bt->args = nargs;
    bt->arg_count = pos;
}

static void rename_block(RenameCtx *ctx, PirBlockId root_b) {
    typedef struct {
        PirBlockId b;
        uint32_t   next_child;
        bool       entered;
        uint32_t  *saved;
    } RenameFrame;
    PIR_VEC(RenameFrame) stk = {0};
    RenameFrame init = { root_b, 0u, false, NULL };
    PIR_VEC_PUSH(&stk, init);

    while (stk.len > 0u) {
        RenameFrame *fr = &stk.data[stk.len - 1u];
        PirBlockId b = fr->b;
        if (!fr->entered) {
            fr->entered = true;
            fr->saved = (uint32_t *)malloc(ctx->nslots * sizeof(uint32_t));
            if (!fr->saved) abort();
            for (uint32_t s = 0u; s < ctx->nslots; ++s) {
                fr->saved[s] = ctx->stacks[s].len;
                PirValueId pv = ctx->phi_param[(size_t)s * ctx->nblks + b];
                if (pv != PIR_INVALID_ID) {
                    PIR_VEC_PUSH(&ctx->stacks[s], pv);
                }
            }

            PirInstIdVec new_insts = {NULL, 0u, 0u};
            /* Emit dbg_value bindings for any promoted block parameters at block entry. */
            for (uint32_t s = 0u; s < ctx->nslots; ++s) {
                PirValueId pv = ctx->phi_param[(size_t)s * ctx->fn->blocks.len + b];
                if (pv != PIR_INVALID_ID && ctx->slots[s].dbg_var != PIR_INVALID_ID) {
                    PirInst dv = pir_make_inst(PIR_OP_DBG_VALUE, pir_type_scalar(PIR_SCALAR_VOID),
                                               ctx->fn->blocks.data[b].src_line, 0u);
                    dv.dbg_var = ctx->slots[s].dbg_var;
                    dv.operand_count = 1u;
                    dv.operands = pir_alloc_ops(ctx->mod, 1u);
                    dv.operands[0] = pir_op_val(pv, ctx->slots[s].slot_type);
                    pir_fn_append_inst(ctx->fn, &new_insts, dv);
                }
            }
            uint32_t old_len = ctx->fn->blocks.data[b].insts.len;
            for (uint32_t j = 0u; j < old_len; ++j) {
                PirInstId iid = ctx->fn->blocks.data[b].insts.data[j];
                PirInst *ins = &ctx->fn->insts.data[iid];
                remap_ops(ctx, ins->operands, ins->operand_count);

                /* Drop promoted allocas and their dbg_declare bindings */
                if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] < ctx->orig_nvals) {
                    int32_t si = ctx->val_to_slot[ins->results[0]];
                    if (si >= 0) continue;
                }
                if (ins->op == PIR_OP_DBG_DECLARE && ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < ctx->orig_nvals) {
                    int32_t si = ctx->val_to_slot[ins->operands[0].u.val];
                    if (si >= 0) continue;
                }
                if (ins->op == PIR_OP_DBG_VALUE && ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < ctx->orig_nvals) {
                    int32_t si = ctx->val_to_slot[ins->operands[0].u.val];
                    if (si >= 0) {
                        pir_dbg_value_set_undef(ins, ins->operands[0].type);
                    }
                }

                /* Promote load from slot */
                if (ins->op == PIR_OP_LOAD && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < ctx->orig_nvals) {
                    int32_t si = ctx->val_to_slot[ins->operands[0].u.val];
                    if (si >= 0) {
                        PirValueId dst_res = ins->results[0];
                        PirValueId cur = stack_top_or_zero(ctx, (uint32_t)si);
                        ctx->val_remap[dst_res] = cur;
                        continue;
                    }
                }

                /* Promote store to slot */
                if (ins->op == PIR_OP_STORE && ins->operands[1].kind == PIR_OPER_VAL &&
                    ins->operands[1].u.val < ctx->orig_nvals) {
                    int32_t si = ctx->val_to_slot[ins->operands[1].u.val];
                    if (si >= 0) {
                        PirOperand val_op = ins->operands[0];
                        PirType sty = ctx->slots[si].slot_type;
                        uint32_t sline = ins->src_line;
                        uint32_t loc = ins->loc_idx;
                        PirValueId sv = (val_op.kind == PIR_OPER_VAL)
                            ? val_op.u.val
                            : pir_emit_materialize_op(ctx->mod, ctx->fn, b, &new_insts,
                                                      PIR_INVALID_ID, "m2r_c", sty, val_op,
                                                      sline, loc);
                        PIR_VEC_PUSH(&ctx->stacks[si], sv);
                        if (ctx->slots[si].dbg_var != PIR_INVALID_ID) {
                            PirInst dv = pir_make_inst(PIR_OP_DBG_VALUE, pir_type_scalar(PIR_SCALAR_VOID), sline, loc);
                            dv.dbg_var = ctx->slots[si].dbg_var;
                            dv.operand_count = 1u;
                            dv.operands = pir_alloc_ops(ctx->mod, 1u);
                            dv.operands[0] = pir_op_val(sv, sty);
                            pir_fn_append_inst(ctx->fn, &new_insts, dv);
                        }
                        continue;
                    }
                }

                PIR_VEC_PUSH(&new_insts, iid);
            }

            PIR_VEC_FREE(&ctx->fn->blocks.data[b].insts);
            ctx->fn->blocks.data[b].insts = new_insts;

            /* Update terminator args & append phi arguments for outgoing edges. */
            if (ctx->fn->blocks.data[b].insts.len > 0u) {
                PirInstId tid = ctx->fn->blocks.data[b].insts.data[ctx->fn->blocks.data[b].insts.len - 1u];
                uint32_t nt = pir_inst_target_count(&ctx->fn->insts.data[tid]);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBranchTarget *bt = pir_inst_target(&ctx->fn->insts.data[tid], ti);
                    remap_ops(ctx, bt->args, bt->arg_count);
                    append_phi_args_to_target(ctx, tid, ti);
                }
            }
        }
        if (fr->next_child < ctx->dom->children[b].len) {
            PirBlockId child = ctx->dom->children[b].data[fr->next_child++];
            RenameFrame cf = { child, 0u, false, NULL };
            PIR_VEC_PUSH(&stk, cf);
        } else {
            for (uint32_t s = 0u; s < ctx->nslots; ++s) {
                ctx->stacks[s].len = fr->saved[s];
            }
            free(fr->saved);
            stk.len--;
        }
    }
    PIR_VEC_FREE(&stk);
}

/* =========================================================================
 * Constant-Offset SROA (Scalar Replacement of Aggregates)
 * =========================================================================
 * Splits non-escaping fixed-size alloca.ptr objects accessed exclusively at
 * non-overlapping constant byte offsets (e.g., local structs, tuples, and
 * inlined static-link capture frames) into independent scalar allocas so
 * mem2reg immediately promotes every field into pure SSA registers.
 */

#define SROA_MAX_SLICES 16u
#define SROA_MAX_ALLOC_BYTES 256u

typedef struct {
    int64_t    offset;
    uint32_t   size;
    uint32_t   max_align;
    PirType    ty;
    PirValueId new_alloca_val;
} SroaSlice;

typedef struct {
    PirInstId  alloca_inst;
    PirValueId alloca_val;
    uint64_t   alloc_size;
    uint32_t   src_line;
    bool       ok;
    bool       has_nonzero_off;
    uint32_t   nslices;
    SroaSlice  slices[SROA_MAX_SLICES];
} SroaCand;

static uint32_t sroa_type_bytes(PirType ty, uint8_t ptr_bytes) {
    if (!pir_type_is_ssa(ty)) return 0u;
    uint32_t bits = pir_type_bits(ty, ptr_bytes);
    return bits / 8u;
}

static void sroa_disqualify_ops(const PirOperand *ops, uint32_t n,
                                const int32_t *val_base, uint32_t nvals,
                                SroaCand *cands) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL && ops[i].u.val < nvals) {
            int32_t ci = val_base[ops[i].u.val];
            if (ci >= 0) cands[ci].ok = false;
        }
    }
}

static void sroa_record_access(SroaCand *cand, int64_t off, PirType ty, uint32_t flags,
                               uint32_t align, uint8_t ptr_bytes) {
    if (!cand->ok) return;
    if ((flags & PIR_FLAG_VOLATILE) != 0u) { cand->ok = false; return; }
    uint32_t sz = sroa_type_bytes(ty, ptr_bytes);
    if (sz == 0u || off < 0 || (uint64_t)off + (uint64_t)sz > cand->alloc_size) {
        cand->ok = false;
        return;
    }
    uint32_t eff_al = (align > sz) ? align : sz;
    if (off != 0) cand->has_nonzero_off = true;
    for (uint32_t k = 0u; k < cand->nslices; ++k) {
        SroaSlice *sl = &cand->slices[k];
        if (sl->offset == off && sl->size == sz) {
            if (!pir_type_eq(sl->ty, ty)) cand->ok = false;
            if (eff_al > sl->max_align) sl->max_align = eff_al;
            return;
        }
        if (!(off + (int64_t)sz <= sl->offset || sl->offset + (int64_t)sl->size <= off)) {
            cand->ok = false;
            return;
        }
    }
    if (cand->nslices >= SROA_MAX_SLICES) {
        cand->ok = false;
        return;
    }
    SroaSlice *ns = &cand->slices[cand->nslices++];
    ns->offset         = off;
    ns->size           = sz;
    ns->max_align      = eff_al;
    ns->ty             = ty;
    ns->new_alloca_val = PIR_INVALID_ID;
}

static void run_sroa(PirModule *mod, PirFunction *fn, uint8_t ptr_bytes) {
    uint32_t nvals = fn->values.len;
    if (nvals == 0u || fn->blocks.len == 0u) return;

    int32_t *val_base = (int32_t *)malloc(nvals * sizeof(int32_t));
    int64_t *val_off  = (int64_t *)calloc(nvals, sizeof(int64_t));
    if (!val_base || !val_off) abort();
    for (uint32_t v = 0u; v < nvals; ++v) val_base[v] = -1;

    PIR_VEC(SroaCand) cands = {NULL, 0u, 0u};
    const PirBlock *entry = &fn->blocks.data[0];
    for (uint32_t j = 0u; j < entry->insts.len; ++j) {
        PirInstId iid = entry->insts.data[j];
        const PirInst *ins = &fn->insts.data[iid];
        if (ins->op != PIR_OP_ALLOCA_PTR || ins->results[0] == PIR_INVALID_ID ||
            ins->results[0] >= nvals || ins->imm_u64 == 0u ||
            ins->imm_u64 > SROA_MAX_ALLOC_BYTES) {
            continue;
        }
        SroaCand sc;
        memset(&sc, 0, sizeof(sc));
        sc.alloca_inst = iid;
        sc.alloca_val  = ins->results[0];
        sc.alloc_size  = ins->imm_u64;
        sc.src_line    = ins->src_line;
        sc.ok          = true;
        val_base[sc.alloca_val] = (int32_t)cands.len;
        val_off[sc.alloca_val]  = 0;
        PIR_VEC_PUSH(&cands, sc);
    }

    if (cands.len == 0u) {
        free(val_base);
        free(val_off);
        return;
    }

    PirCfg scfg;
    pir_cfg_build(&scfg, fn);

    /* Propagate constant-offset ptr_add chains from candidate allocas in reachable blocks. */
    for (uint32_t pass = 0u; pass < 8u; ++pass) {
        bool changed = false;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            if (!scfg.reachable[b]) continue;
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op != PIR_OP_PTR_ADD || ins->operand_count != 2u ||
                    ins->results[0] == PIR_INVALID_ID || ins->results[0] >= nvals ||
                    val_base[ins->results[0]] >= 0) {
                    continue;
                }
                if (ins->operands[0].kind != PIR_OPER_VAL || ins->operands[0].u.val >= nvals) {
                    continue;
                }
                int32_t ci = val_base[ins->operands[0].u.val];
                if (ci < 0) continue;
                int64_t delta = 0;
                if (pir_op_const_i64(fn, ins->operands[1], &delta)) {
                    int64_t bo = val_off[ins->operands[0].u.val];
                    if ((delta > 0 && bo > INT64_MAX - delta) ||
                        (delta < 0 && bo < INT64_MIN - delta)) {
                        cands.data[ci].ok = false;
                    } else {
                        val_base[ins->results[0]] = ci;
                        val_off[ins->results[0]]  = bo + delta;
                        changed = true;
                    }
                }
            }
        }
        if (!changed) break;
    }

    /* Verify all uses of candidate allocas and derived pointers.
     * Any reference in an unreachable block disqualifies the candidate. */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                sroa_disqualify_ops(bt->args, bt->arg_count, val_base, nvals, cands.data);
            }

            if (!scfg.reachable[b]) {
                sroa_disqualify_ops(ins->operands, ins->operand_count,
                                    val_base, nvals, cands.data);
                continue;
            }

            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                sroa_disqualify_ops(&ins->operands[1], 1u, val_base, nvals, cands.data);
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t ci = val_base[ins->operands[0].u.val];
                    if (ci >= 0 && (ins->results[0] >= nvals || val_base[ins->results[0]] != ci)) {
                        cands.data[ci].ok = false;
                    }
                }
            } else if (ins->op == PIR_OP_LOAD) {
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t ci = val_base[ins->operands[0].u.val];
                    if (ci >= 0) {
                        sroa_record_access(&cands.data[ci], val_off[ins->operands[0].u.val],
                                           ins->ty, ins->flags, ins->align, ptr_bytes);
                    }
                }
            } else if (ins->op == PIR_OP_STORE) {
                sroa_disqualify_ops(&ins->operands[0], 1u, val_base, nvals, cands.data);
                if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    int32_t ci = val_base[ins->operands[1].u.val];
                    if (ci >= 0) {
                        sroa_record_access(&cands.data[ci], val_off[ins->operands[1].u.val],
                                           ins->ty, ins->flags, ins->align, ptr_bytes);
                    }
                }
            } else if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) {
                /* Strict non-semantic debug bindings never disqualify SROA. */
            } else {
                sroa_disqualify_ops(ins->operands, ins->operand_count,
                                    val_base, nvals, cands.data);
            }
        }
    }
    pir_cfg_destroy(&scfg);

    /* Emit replacement scalar allocas for each qualifying aggregate candidate. */
    PirInstIdVec new_allocas = {NULL, 0u, 0u};
    PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
    bool any_split = false;

    for (uint32_t ci = 0u; ci < cands.len; ++ci) {
        SroaCand *sc = &cands.data[ci];
        if (!sc->ok || !sc->has_nonzero_off || sc->nslices == 0u) {
            sc->ok = false;
            continue;
        }
        any_split = true;
        for (uint32_t k = 0u; k < sc->nslices; ++k) {
            SroaSlice *sl = &sc->slices[k];
            PirValueId nv = pir_fn_new_val(mod, fn, "sroa", ptr_ty, 0u, PIR_INVALID_ID, 0u);
            PirInst al = pir_make_inst(PIR_OP_ALLOCA_PTR, ptr_ty, sc->src_line, 0u);
            al.imm_u64    = (uint64_t)sl->size;
            al.align      = sl->max_align;
            al.results[0] = nv;
            PirInstId aid = pir_fn_append_inst(fn, NULL, al);
            PIR_VEC_PUSH(&new_allocas, aid);
            sl->new_alloca_val = nv;
        }
    }

    if (any_split) {
        /* Rewrite loads/stores to point directly at slice allocas and drop dead base/ptr_adds. */
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PirBlock *blk = &fn->blocks.data[b];
            uint32_t out_j = 0u;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                PirInst *ins = &fn->insts.data[iid];
                if ((ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_PTR_ADD) &&
                    ins->results[0] < nvals && val_base[ins->results[0]] >= 0 &&
                    cands.data[val_base[ins->results[0]]].ok) {
                    continue;
                }
                if (ins->op == PIR_OP_DBG_DECLARE && ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t ci = val_base[ins->operands[0].u.val];
                    if (ci >= 0 && cands.data[ci].ok) continue;
                }
                if (ins->op == PIR_OP_DBG_VALUE && ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t ci = val_base[ins->operands[0].u.val];
                    if (ci >= 0 && cands.data[ci].ok) {
                        pir_dbg_value_set_undef(ins, ins->operands[0].type);
                    }
                }
                if (ins->op == PIR_OP_LOAD && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals) {
                    int32_t ci = val_base[ins->operands[0].u.val];
                    if (ci >= 0 && cands.data[ci].ok) {
                        int64_t off = val_off[ins->operands[0].u.val];
                        const SroaCand *sc = &cands.data[ci];
                        for (uint32_t k = 0u; k < sc->nslices; ++k) {
                            if (sc->slices[k].offset == off) {
                                ins->operands[0] = pir_op_val(sc->slices[k].new_alloca_val, ptr_ty);
                                break;
                            }
                        }
                    }
                } else if (ins->op == PIR_OP_STORE && ins->operands[1].kind == PIR_OPER_VAL &&
                           ins->operands[1].u.val < nvals) {
                    int32_t ci = val_base[ins->operands[1].u.val];
                    if (ci >= 0 && cands.data[ci].ok) {
                        int64_t off = val_off[ins->operands[1].u.val];
                        const SroaCand *sc = &cands.data[ci];
                        for (uint32_t k = 0u; k < sc->nslices; ++k) {
                            if (sc->slices[k].offset == off) {
                                ins->operands[1] = pir_op_val(sc->slices[k].new_alloca_val, ptr_ty);
                                break;
                            }
                        }
                    }
                }
                blk->insts.data[out_j++] = iid;
            }
            blk->insts.len = out_j;
        }

        /* Prepend new scalar allocas to entry block. */
        pir_fn_prepend_entry_insts(fn, &new_allocas);
    }

    PIR_VEC_FREE(&new_allocas);
    PIR_VEC_FREE(&cands);
    free(val_off);
    free(val_base);
}

static bool mem2reg_fn_has_returns_twice(const PirModule *mod, const PirFunction *fn) {
    if (pir_fn_has_returns_twice(mod, fn)) return true;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT) &&
                ins->sig_id < mod->sigs.len &&
                (mod->sigs.data[ins->sig_id].attrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
                return true;
            }
        }
    }
    return false;
}

void pir_opt_mem2reg(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (fn->blocks.len == 0u) return;

    /* Functions calling setjmp / __pir_setjmp (lowered PIR invoke) have implicit
     * abnormal CFG edges from unwinding calls/resume back to the setjmp landing pad.
     * Promoting stack slots to SSA across those invisible edges would drop stores
     * executed before an exception unwinds (or clobber callee-saved regs on longjmp). */
    if (mem2reg_fn_has_returns_twice(mod, fn)) return;

    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;
    run_sroa(mod, fn, ptr_bytes);

    uint32_t nvals = fn->values.len;
    int32_t *val_to_slot = (int32_t *)malloc(nvals * sizeof(int32_t));
    if (!val_to_slot) abort();
    for (uint32_t v = 0u; v < nvals; ++v) val_to_slot[v] = -1;

    PIR_VEC(Mem2RegSlot) cands = {NULL, 0u, 0u};
    const PirBlock *entry = &fn->blocks.data[0];
    for (uint32_t j = 0u; j < entry->insts.len; ++j) {
        PirInstId iid = entry->insts.data[j];
        const PirInst *ins = &fn->insts.data[iid];
        if (ins->op != PIR_OP_ALLOCA_PTR || ins->results[0] == PIR_INVALID_ID) continue;
        Mem2RegSlot s;
        memset(&s, 0, sizeof(s));
        s.alloca_inst = iid;
        s.alloca_val  = ins->results[0];
        s.alloc_size  = ins->imm_u64;
        s.promotable  = true;
        s.zero_val    = PIR_INVALID_ID;
        s.dbg_var     = PIR_INVALID_ID;
        val_to_slot[s.alloca_val] = (int32_t)cands.len;
        PIR_VEC_PUSH(&cands, s);
    }

    if (cands.len == 0u) {
        free(val_to_slot);
        return;
    }

    PirCfg cfg;
    pir_cfg_build(&cfg, fn);

    /* Pre-canonicalize zero-offset ptr_add (%p = ptr_add %base, 0) in reachable blocks
     * so frontends emitting ptr_add %alloca, 0 do not falsely mark allocas as escaped. */
    PirValueId *zero_alias = (PirValueId *)malloc(nvals * sizeof(PirValueId));
    if (!zero_alias) abort();
    for (uint32_t v = 0u; v < nvals; ++v) zero_alias[v] = PIR_INVALID_ID;
    bool has_zero_pa = false;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!cfg.reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
                (ins->flags & PIR_FLAG_INBOUNDS) == 0u &&
                ins->results[0] < nvals && ins->operands[0].kind == PIR_OPER_VAL &&
                ins->operands[1].kind == PIR_OPER_IMM_INT &&
                ins->operands[1].u.imm_int.lo == 0u && ins->operands[1].u.imm_int.hi == 0u) {
                PirValueId base = ins->operands[0].u.val;
                bool base_ok = (ptr_bytes == 8u) ||
                               (base < nvals && val_to_slot[base] >= 0);
                if (base_ok && base != ins->results[0]) {
                    zero_alias[ins->results[0]] = base;
                    has_zero_pa = true;
                }
            }
        }
    }
    if (has_zero_pa) {
        pir_fn_apply_val_alias(fn, zero_alias, nvals);
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            if (!cfg.reachable[b]) continue;
            PirBlock *blk = &fn->blocks.data[b];
            uint32_t out_j = 0u;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->results[0] < nvals && zero_alias[ins->results[0]] != PIR_INVALID_ID) {
                    continue;
                }
                blk->insts.data[out_j++] = iid;
            }
            blk->insts.len = out_j;
        }
    }
    free(zero_alias);

    /* Scan all uses across the function to check escape / volatile / type uniformity.
     * Any reference inside an unreachable block disqualifies the alloca so rename_block
     * (which only walks the reachable dom tree) never leaves a dangling use behind. */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                disqualify_in_ops(bt->args, bt->arg_count, val_to_slot, nvals, cands.data);
            }

            if (!cfg.reachable[b]) {
                disqualify_in_ops(ins->operands, ins->operand_count,
                                  val_to_slot, nvals, cands.data);
                continue;
            }

            if (ins->op == PIR_OP_LOAD) {
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t si = val_to_slot[ins->operands[0].u.val];
                    if (si >= 0) {
                        Mem2RegSlot *s = &cands.data[si];
                        uint32_t need = min_type_bytes(ins->ty, ptr_bytes);
                        if ((ins->flags & PIR_FLAG_VOLATILE) || !pir_type_is_ssa(ins->ty) ||
                            need == 0u || s->alloc_size < (uint64_t)need) {
                            s->promotable = false;
                        } else if (!s->has_type) {
                            s->slot_type = ins->ty;
                            s->has_type = true;
                        } else if (!pir_type_eq(s->slot_type, ins->ty)) {
                            s->promotable = false;
                        }
                    }
                }
            } else if (ins->op == PIR_OP_STORE) {
                /* Stored value operand: if it is a candidate alloca, the address escaped! */
                disqualify_in_ops(&ins->operands[0], 1u, val_to_slot, nvals, cands.data);
                if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    int32_t si = val_to_slot[ins->operands[1].u.val];
                    if (si >= 0) {
                        Mem2RegSlot *s = &cands.data[si];
                        uint32_t need = min_type_bytes(ins->ty, ptr_bytes);
                        if ((ins->flags & PIR_FLAG_VOLATILE) || !pir_type_is_ssa(ins->ty) ||
                            need == 0u || s->alloc_size < (uint64_t)need) {
                            s->promotable = false;
                        } else if (!s->has_type) {
                            s->slot_type = ins->ty;
                            s->has_type = true;
                        } else if (!pir_type_eq(s->slot_type, ins->ty)) {
                            s->promotable = false;
                        }
                    }
                }
            } else if (ins->op == PIR_OP_DBG_DECLARE) {
                if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals) {
                    int32_t si = val_to_slot[ins->operands[0].u.val];
                    if (si >= 0 && cands.data[si].dbg_var == PIR_INVALID_ID &&
                        ins->dbg_expr_count == 0u) {
                        cands.data[si].dbg_var = ins->dbg_var;
                    }
                }
            } else if (ins->op == PIR_OP_DBG_VALUE) {
                /* Non-semantic debug binding never disqualifies mem2reg. */
            } else {
                disqualify_in_ops(ins->operands, ins->operand_count,
                                  val_to_slot, nvals, cands.data);
            }
        }
    }

    /* Compact promotable slots. */
    uint32_t nslots = 0u;
    for (uint32_t v = 0u; v < nvals; ++v) val_to_slot[v] = -1;
    for (uint32_t i = 0u; i < cands.len; ++i) {
        if (cands.data[i].promotable && cands.data[i].has_type) {
            cands.data[nslots] = cands.data[i];
            val_to_slot[cands.data[nslots].alloca_val] = (int32_t)nslots;
            nslots++;
        }
    }
    if (nslots == 0u) {
        pir_cfg_destroy(&cfg);
        PIR_VEC_FREE(&cands);
        free(val_to_slot);
        return;
    }

    PirDom dom;
    pir_dom_build(&dom, &cfg);
    uint32_t nblks = fn->blocks.len;
    PirBlockIdVec *df = (PirBlockIdVec *)calloc(nblks, sizeof(PirBlockIdVec));
    if (!df) abort();
    pir_dom_compute_frontiers(&cfg, &dom, df);

    PirValueId *phi_param = (PirValueId *)malloc((size_t)nslots * nblks * sizeof(PirValueId));
    bool *is_def  = (bool *)malloc(nblks * sizeof(bool));
    bool *in_wl   = (bool *)malloc(nblks * sizeof(bool));
    PirBlockId *wl = (PirBlockId *)malloc(nblks * sizeof(PirBlockId));
    if (!phi_param || !is_def || !in_wl || !wl) abort();
    for (size_t i = 0u; i < (size_t)nslots * nblks; ++i) phi_param[i] = PIR_INVALID_ID;

    /* Insert block parameters along the iterated dominance frontier for each slot. */
    for (uint32_t s = 0u; s < nslots; ++s) {
        memset(is_def, 0, nblks * sizeof(bool));
        memset(in_wl, 0, nblks * sizeof(bool));
        uint32_t wl_len = 0u;

        for (uint32_t b = 0u; b < nblks; ++b) {
            if (!cfg.reachable[b]) continue;
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_STORE && ins->operands[1].kind == PIR_OPER_VAL &&
                    ins->operands[1].u.val == cands.data[s].alloca_val) {
                    if (!is_def[b]) {
                        is_def[b] = true;
                        in_wl[b] = true;
                        wl[wl_len++] = b;
                    }
                    break;
                }
            }
        }

        while (wl_len > 0u) {
            PirBlockId x = wl[--wl_len];
            for (uint32_t i = 0u; i < df[x].len; ++i) {
                PirBlockId y = df[x].data[i];
                if (y == 0u || phi_param[(size_t)s * nblks + y] != PIR_INVALID_ID) continue;
                uint32_t pidx = fn->blocks.data[y].params.len;
                PirValueId pv = pir_fn_new_val(mod, fn, "m2r", cands.data[s].slot_type,
                                               y, PIR_INVALID_ID, pidx);
                PIR_VEC_PUSH(&fn->blocks.data[y].params, pv);
                phi_param[(size_t)s * nblks + y] = pv;
                if (!in_wl[y]) {
                    in_wl[y] = true;
                    wl[wl_len++] = y;
                }
            }
        }
    }

    PirValueId *val_remap = (PirValueId *)malloc(nvals * sizeof(PirValueId));
    PirValueIdVec *stacks = (PirValueIdVec *)calloc(nslots, sizeof(PirValueIdVec));
    if (!val_remap || !stacks) abort();
    for (uint32_t v = 0u; v < nvals; ++v) val_remap[v] = PIR_INVALID_ID;

    RenameCtx rctx;
    rctx.mod         = mod;
    rctx.fn          = fn;
    rctx.dom         = &dom;
    rctx.slots       = cands.data;
    rctx.nslots      = nslots;
    rctx.nblks       = nblks;
    rctx.orig_nvals  = nvals;
    rctx.val_to_slot = val_to_slot;
    rctx.phi_param   = phi_param;
    rctx.val_remap   = val_remap;
    rctx.stacks      = stacks;
    rctx.entry_zeros.data = NULL;
    rctx.entry_zeros.len  = 0u;
    rctx.entry_zeros.cap  = 0u;

    rename_block(&rctx, 0u);

    /* Any unreachable block branching to a reachable merge block with newly inserted
     * phi parameters must also receive matching zero arguments so IR stays valid. */
    for (uint32_t b = 0u; b < nblks; ++b) {
        if (cfg.reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        PirInstId tid = blk->insts.data[blk->insts.len - 1u];
        uint32_t nt = pir_inst_target_count(&fn->insts.data[tid]);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            append_phi_args_to_target(&rctx, tid, ti);
        }
    }

    /* Prepend any synthesized zero constants to the entry block now that renaming is done. */
    pir_fn_prepend_entry_insts(fn, &rctx.entry_zeros);

    /* Final sweep to ensure all backedge / cross-block references resolve through val_remap. */
    pir_fn_apply_val_alias(fn, rctx.val_remap, rctx.orig_nvals);

    for (uint32_t s = 0u; s < nslots; ++s) PIR_VEC_FREE(&stacks[s]);
    free(stacks);
    free(val_remap);
    free(wl);
    free(in_wl);
    free(is_def);
    free(phi_param);
    for (uint32_t b = 0u; b < nblks; ++b) PIR_VEC_FREE(&df[b]);
    free(df);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
    PIR_VEC_FREE(&cands);
    free(val_to_slot);
}
