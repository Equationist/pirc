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
#include "analysis/loops.h"
#include "lower/lower.h"
#include "target/target.h"

typedef struct {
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

#define SROA_MAX_SLICES_O2      16u
#define SROA_MAX_ALLOC_BYTES_O2 256u
#define SROA_MAX_SLICES         64u
#define SROA_MAX_ALLOC_BYTES    512u
#define SROA_BITSET_WORDS       (SROA_MAX_ALLOC_BYTES / 64u)

typedef struct {
    uint64_t w[SROA_BITSET_WORDS];
} SroaBitset;

static void sroa_bs_set_range(SroaBitset *bs, int64_t off, uint64_t len) {
    if (off < 0 || len == 0u || (uint64_t)off >= SROA_MAX_ALLOC_BYTES) return;
    uint64_t end = (uint64_t)off + len;
    if (end > SROA_MAX_ALLOC_BYTES) end = SROA_MAX_ALLOC_BYTES;
    for (uint64_t i = (uint64_t)off; i < end; ++i) {
        bs->w[i >> 6u] |= (UINT64_C(1) << (i & 63u));
    }
}

static void sroa_bs_clear_range(SroaBitset *bs, int64_t off, uint64_t len) {
    if (off < 0 || len == 0u || (uint64_t)off >= SROA_MAX_ALLOC_BYTES) return;
    uint64_t end = (uint64_t)off + len;
    if (end > SROA_MAX_ALLOC_BYTES) end = SROA_MAX_ALLOC_BYTES;
    for (uint64_t i = (uint64_t)off; i < end; ++i) {
        bs->w[i >> 6u] &= ~(UINT64_C(1) << (i & 63u));
    }
}

static bool sroa_bs_all_set(const SroaBitset *bs, int64_t off, uint64_t len) {
    if (off < 0 || len == 0u || (uint64_t)off >= SROA_MAX_ALLOC_BYTES ||
        len > SROA_MAX_ALLOC_BYTES - (uint64_t)off) {
        return false;
    }
    uint64_t end = (uint64_t)off + len;
    for (uint64_t i = (uint64_t)off; i < end; ++i) {
        if ((bs->w[i >> 6u] & (UINT64_C(1) << (i & 63u))) == 0u) return false;
    }
    return true;
}

static bool sroa_bs_any_set(const SroaBitset *bs, int64_t off, uint64_t len) {
    if (len == 0u) return false;
    if (off < 0 || (uint64_t)off >= SROA_MAX_ALLOC_BYTES ||
        len > SROA_MAX_ALLOC_BYTES - (uint64_t)off) {
        return true;
    }
    uint64_t end = (uint64_t)off + len;
    for (uint64_t i = (uint64_t)off; i < end; ++i) {
        if ((bs->w[i >> 6u] & (UINT64_C(1) << (i & 63u))) != 0u) return true;
    }
    return false;
}

static bool sroa_bs_test(const SroaBitset *bs, int64_t off) {
    if (off < 0 || (uint64_t)off >= SROA_MAX_ALLOC_BYTES) return false;
    uint64_t idx = (uint64_t)off;
    return (bs->w[idx >> 6u] & (UINT64_C(1) << (idx & 63u))) != 0u;
}

static uint64_t sroa_bs_slice_mask(const SroaBitset *bs, int64_t off, uint64_t nbytes) {
    uint64_t m = 0u;
    for (uint64_t k = 0u; k < nbytes && k < 64u; ++k) {
        if (sroa_bs_test(bs, off + (int64_t)k)) {
            m |= (UINT64_C(1) << k);
        }
    }
    return m;
}

static void sroa_bs_set_mask(SroaBitset *bs, int64_t off, uint64_t mask, uint64_t nbytes) {
    for (uint64_t k = 0u; k < nbytes && k < 64u; ++k) {
        if ((mask & (UINT64_C(1) << k)) != 0u) {
            sroa_bs_set_range(bs, off + (int64_t)k, 1u);
        }
    }
}

static bool sroa_is_init_global_ptr(const PirModule *mod, const PirFunction *fn,
                                    PirOperand op, uint64_t nbytes, uint8_t ptr_bytes) {
    int64_t off = 0;
    for (int depth = 0; depth < 12; ++depth) {
        if (op.kind == PIR_OPER_SYM && !op.u.sym.is_func) {
            int64_t so = op.u.sym.offset;
            if ((so > 0 && off > INT64_MAX - so) || (so < 0 && off < INT64_MIN - so)) return false;
            int64_t total = off + so;
            if (total < 0) return false;
            uint32_t gid = pir_mod_find_global(mod, &op);
            if (gid == PIR_INVALID_ID || gid >= mod->globals.len) return false;
            const PirGlobal *g = &mod->globals.data[gid];
            if (g->linkage == PIR_LINK_EXTERN || g->linkage == PIR_LINK_WEAK ||
                g->seg == PIR_GSEG_TLS || g->addrspace != 0u) {
                return false;
            }
            uint64_t gsz = pir_global_byte_size(g, ptr_bytes);
            if (gsz == 0u) return false;
            return (uint64_t)total <= gsz && nbytes <= gsz - (uint64_t)total;
        }
        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID) return false;
        const PirInst *d = &fn->insts.data[did];
        if ((d->op == PIR_OP_ADDR || d->op == PIR_OP_COPY) && d->operand_count == 1u) {
            op = d->operands[0];
            continue;
        }
        if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u) {
            int64_t delta = 0;
            if (!pir_op_const_i64(fn, d->operands[1], &delta)) return false;
            if ((delta > 0 && off > INT64_MAX - delta) ||
                (delta < 0 && off < INT64_MIN - delta)) {
                return false;
            }
            off += delta;
            op = d->operands[0];
            continue;
        }
        return false;
    }
    return false;
}

typedef struct {
    PirInstId iid;
    int32_t   dst_ci;
    int64_t   dst_off;
    uint64_t  nbytes;
    bool      is_memset;
} SroaBulkOp;

typedef struct {
    int64_t    offset;
    uint32_t   size;
    uint32_t   max_align;
    PirType    ty;
    PirValueId new_alloca_val;
    bool       promote;
} SroaSlice;

typedef struct {
    PirInstId  alloca_iid;
    PirValueId alloca_val;
    uint64_t   alloc_size;
    uint32_t   src_line;
    bool       ok;
    bool       partial_ok;
    bool       has_dyn_ptr;
    bool       partial_active;
    bool       has_nonzero_off;
    bool       has_bitcast;
    bool       has_bulk_mem;
    bool       mixed_width;
    bool       has_wide_mix;
    bool       all_int_or_fp;
    bool       all_const_stores;
    SroaBitset blocked_bytes;
    uint32_t   nslices;
    SroaSlice  slices[SROA_MAX_SLICES];
} SroaCand;

static bool sroa_op_is_const_scalar(const PirFunction *fn, PirOperand op) {
    if (pir_op_const_int(fn, op, NULL)) return true;
    if (op.kind == PIR_OPER_IMM_FLOAT) return true;
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did != PIR_INVALID_ID && did < fn->insts.len &&
            fn->insts.data[did].op == PIR_OP_CONST) {
            return true;
        }
    }
    return false;
}

static bool sroa_is_bitslice_scalar(PirType ty) {
    if (ty.kind != PIR_TYPE_SCALAR) return false;
    PirScalarType s = ty.u.scalar;
    return s == PIR_SCALAR_I8  || s == PIR_SCALAR_I16 ||
           s == PIR_SCALAR_I32 || s == PIR_SCALAR_I64 ||
           s == PIR_SCALAR_F32 || s == PIR_SCALAR_F64;
}

static PirType sroa_int_type_for_bytes(uint32_t sz) {
    if (sz == 1u) return pir_type_scalar(PIR_SCALAR_I8);
    if (sz == 2u) return pir_type_scalar(PIR_SCALAR_I16);
    if (sz == 4u) return pir_type_scalar(PIR_SCALAR_I32);
    return pir_type_scalar(PIR_SCALAR_I64);
}

static bool sroa_is_as0_ptr(PirType ty) {
    return ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_PTR && ty.addrspace == 0u;
}

static bool sroa_types_bitcastable(PirType a, PirType b, const PirTargetSpec *target,
                                   uint8_t ptr_bytes) {
    if (a.kind == PIR_TYPE_VECTOR && b.kind == PIR_TYPE_VECTOR) {
        if (a.u.vec == PIR_VEC_NONE || b.u.vec == PIR_VEC_NONE || !target) return false;
        uint16_t ab = pir_vec_bits(a.u.vec);
        uint16_t bb = pir_vec_bits(b.u.vec);
        if (ab == 0u || ab != bb || ab > target->caps.max_simd_bits) return false;
        if ((pir_scalar_is_float(pir_vec_elem_scalar(a.u.vec)) ||
             pir_scalar_is_float(pir_vec_elem_scalar(b.u.vec))) &&
            !target->caps.has_hw_fp) {
            return false;
        }
        return true;
    }
    if (a.kind != PIR_TYPE_SCALAR || b.kind != PIR_TYPE_SCALAR) return false;
    uint32_t max_bits = (target && target->caps.max_int_bits > 0u) ? target->caps.max_int_bits : 64u;
    bool hw_fp  = (!target || target->caps.has_hw_fp);
    bool hw_f64 = (!target || (target->caps.has_hw_fp && target->caps.has_hw_f64));
    PirScalarType sa = a.u.scalar, sb = b.u.scalar;
    if (max_bits >= 32u &&
        ((sa == PIR_SCALAR_F32 && sb == PIR_SCALAR_I32) ||
         (sa == PIR_SCALAR_I32 && sb == PIR_SCALAR_F32))) {
        return true;
    }
    if (max_bits >= 64u &&
        ((sa == PIR_SCALAR_F64 && sb == PIR_SCALAR_I64) ||
         (sa == PIR_SCALAR_I64 && sb == PIR_SCALAR_F64))) {
        return true;
    }
    if ((ptr_bytes == 2u || ptr_bytes == 4u || ptr_bytes == 8u) &&
        max_bits >= (uint32_t)ptr_bytes * 8u) {
        PirType pit = sroa_int_type_for_bytes((uint32_t)ptr_bytes);
        if ((sroa_is_as0_ptr(a) && pir_type_eq(b, pit)) ||
            (sroa_is_as0_ptr(b) && pir_type_eq(a, pit))) {
            return true;
        }
        if (hw_f64 && ptr_bytes == 8u &&
            ((sroa_is_as0_ptr(a) && sb == PIR_SCALAR_F64) ||
             (sroa_is_as0_ptr(b) && sa == PIR_SCALAR_F64))) {
            return true;
        }
        if (hw_fp && ptr_bytes == 4u &&
            ((sroa_is_as0_ptr(a) && sb == PIR_SCALAR_F32) ||
             (sroa_is_as0_ptr(b) && sa == PIR_SCALAR_F32))) {
            return true;
        }
    }
    return false;
}

static PirValueId sroa_emit_bitcast_op(PirModule *mod, PirFunction *fn, PirBlockId b,
                                       PirInstIdVec *out, PirType dst_ty, PirOperand src_op,
                                       const char *pfx, uint32_t sline, uint32_t sloc) {
    if (src_op.kind == PIR_OPER_SYM &&
        !(dst_ty.kind == PIR_TYPE_SCALAR && dst_ty.u.scalar == PIR_SCALAR_PTR)) {
        PirType pty = pir_type_scalar(PIR_SCALAR_PTR);
        PirValueId av = pir_fn_new_val(mod, fn, "sroa_a", pty, b, PIR_INVALID_ID, 0u);
        PirInst ad = pir_make_inst(PIR_OP_ADDR, pty, sline, sloc);
        ad.operand_count = 1u;
        ad.operands      = pir_alloc_ops(mod, 1u);
        ad.operands[0]   = src_op;
        ad.results[0]    = av;
        pir_fn_append_inst(fn, out, ad);
        src_op = pir_op_val(av, pty);
    } else if (src_op.kind != PIR_OPER_VAL &&
               (src_op.type.kind == PIR_TYPE_VECTOR || dst_ty.kind == PIR_TYPE_VECTOR)) {
        PirType st = src_op.type;
        PirOperand mop = src_op;
        if (st.kind == PIR_TYPE_VECTOR) {
            mop.type = pir_type_scalar(pir_vec_elem_scalar(st.u.vec));
        }
        PirValueId mv = pir_emit_materialize_op(mod, fn, b, out, PIR_INVALID_ID, "sroa_vm",
                                                st, mop, sline, sloc);
        src_op = pir_op_val(mv, st);
    }
    PirValueId tmp = pir_fn_new_val(mod, fn, pfx, dst_ty, b, PIR_INVALID_ID, 0u);
    PirInst bc = pir_make_inst(PIR_OP_BITCAST, dst_ty, sline, sloc);
    bc.operand_count = 1u;
    bc.operands      = pir_alloc_ops(mod, 1u);
    bc.operands[0]   = src_op;
    bc.results[0]    = tmp;
    pir_fn_append_inst(fn, out, bc);
    return tmp;
}

static uint32_t sroa_type_bytes(PirType ty, uint8_t ptr_bytes) {
    if (!pir_type_is_ssa(ty)) return 0u;
    uint32_t bits = pir_type_bits(ty, ptr_bytes);
    return bits / 8u;
}

static void sroa_disqualify_ops(const PirOperand *ops, uint32_t n,
                                const int32_t *val_base, const int32_t *val_dyn_base,
                                uint32_t nvals, SroaCand *cands) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (ops[i].kind == PIR_OPER_VAL && ops[i].u.val < nvals) {
            int32_t ci = val_base[ops[i].u.val];
            if (ci >= 0) {
                cands[ci].ok         = false;
                cands[ci].partial_ok = false;
            }
            if (val_dyn_base) {
                int32_t di = val_dyn_base[ops[i].u.val];
                if (di >= 0) {
                    cands[di].ok         = false;
                    cands[di].partial_ok = false;
                }
            }
        }
    }
}

/* Record a dynamic-offset load/store on candidate `cand` for partial-struct SROA.
 * Marks the conservatively reachable byte range [lo, hi) in `cand->blocked_bytes`
 * whenever `pir_alias_decompose` proves non-negative offset bounds without pointer
 * wraparound; otherwise disables partial SROA for `cand`. */
static void sroa_record_dyn_access(const PirFunction *fn, SroaCand *cand,
                                   PirOperand ptr_op, PirType ty, uint32_t flags,
                                   uint8_t ptr_bytes) {
    if (!cand->partial_ok) return;
    if ((flags & PIR_FLAG_VOLATILE) != 0u) {
        cand->partial_ok = false;
        return;
    }
    uint32_t acc_sz = sroa_type_bytes(ty, ptr_bytes);
    if (acc_sz == 0u || cand->alloc_size > SROA_MAX_ALLOC_BYTES) {
        cand->partial_ok = false;
        return;
    }
    PirPtrInfo pi = pir_alias_decompose(fn, ptr_op, ptr_bytes);
    if (pi.kind != PIR_PTR_ALLOCA || pi.obj_id != cand->alloca_iid ||
        !pi.has_min_offset || pi.min_offset < 0 ||
        (uint64_t)pi.min_offset >= cand->alloc_size) {
        cand->partial_ok = false;
        return;
    }
    bool no_wrap = pi.all_inbounds;
    if (!no_wrap && pi.has_max_offset && pi.max_offset >= pi.min_offset) {
        if (ptr_bytes >= 8u) {
            no_wrap = ((uint64_t)pi.max_offset <= UINT64_MAX - (uint64_t)acc_sz);
        } else {
            uint64_t mod_sz = UINT64_C(1) << ((uint32_t)ptr_bytes * 8u);
            no_wrap = ((uint64_t)pi.max_offset < mod_sz &&
                       (uint64_t)acc_sz <= mod_sz - (uint64_t)pi.max_offset);
        }
    }
    if (!no_wrap) {
        cand->partial_ok = false;
        return;
    }
    uint64_t lo = (uint64_t)pi.min_offset;
    uint64_t hi = cand->alloc_size;
    if (pi.has_max_offset && pi.max_offset >= pi.min_offset &&
        (uint64_t)pi.max_offset < cand->alloc_size &&
        (uint64_t)acc_sz <= cand->alloc_size - (uint64_t)pi.max_offset) {
        hi = (uint64_t)pi.max_offset + (uint64_t)acc_sz;
    }
    if (hi > lo) {
        sroa_bs_set_range(&cand->blocked_bytes, (int64_t)lo, hi - lo);
    }
}

static bool sroa_scalar_bitslice_ok_for_target(PirType ty, uint32_t sz, uint32_t max_bits) {
    if (!sroa_is_bitslice_scalar(ty)) return false;
    if (sz != 1u && sz != 2u && sz != 4u && sz != 8u) return false;
    if (max_bits < sz * 8u) return false;
    if (ty.u.scalar == PIR_SCALAR_F32 && max_bits < 32u) return false;
    if (ty.u.scalar == PIR_SCALAR_F64 && max_bits < 64u) return false;
    return true;
}

static bool sroa_ptr_bitslice_ok(PirType ty, uint32_t sz, uint32_t max_bits, uint8_t ptr_bytes) {
    return sroa_is_as0_ptr(ty) && (ptr_bytes == 4u || ptr_bytes == 8u) &&
           sz == (uint32_t)ptr_bytes && max_bits >= sz * 8u;
}

static bool sroa_vec_bitslice_ok_for_target(PirType ty, uint32_t sz, uint32_t max_bits,
                                            const PirTargetSpec *target) {
    if (ty.kind != PIR_TYPE_VECTOR || ty.u.vec == PIR_VEC_NONE || !target) return false;
    uint16_t vbits = pir_vec_bits(ty.u.vec);
    if (vbits != sz * 8u || vbits > target->caps.max_simd_bits) return false;
    if (pir_scalar_is_float(pir_vec_elem_scalar(ty.u.vec)) && !target->caps.has_hw_fp) return false;
    if (sz == 16u) return max_bits >= 64u;
    if (sz == 8u)  return max_bits >= 32u;
    return false;
}

static bool sroa_op_is_const_zero_vec(const PirFunction *fn, PirOperand op) {
    if (op.kind == PIR_OPER_IMM_INT) {
        return op.u.imm_int.lo == 0u && op.u.imm_int.hi == 0u;
    }
    if (op.kind == PIR_OPER_IMM_FLOAT) {
        return pir_imm_float_bits(&op) == 0u;
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did != PIR_INVALID_ID && did < fn->insts.len) {
            const PirInst *d = &fn->insts.data[did];
            if ((d->op == PIR_OP_CONST || d->op == PIR_OP_SPLAT) && d->operand_count == 1u) {
                const PirOperand *o0 = &d->operands[0];
                if (o0->kind == PIR_OPER_IMM_INT) {
                    return o0->u.imm_int.lo == 0u && o0->u.imm_int.hi == 0u;
                }
                if (o0->kind == PIR_OPER_IMM_FLOAT) {
                    return pir_imm_float_bits(o0) == 0u;
                }
                uint64_t zv = 1u;
                if (pir_op_const_int(fn, *o0, &zv) && zv == 0u) {
                    return true;
                }
            }
        }
    }
    return false;
}

/* Refine cand->slices when a scalar, pointer, or 8B/16B vector access [off, off+sz)
 * overlaps one or more existing slices on an alloca of size 8..128B (e.g., an i64
 * struct copy touching two f32 slices, or a 16-byte v128 copy overlapping 4B/8B scalar
 * or pointer fields in a tagged-value struct). Splits overlapping slices at all cut
 * points (including vector half-boundaries) into minimal power-of-2 disjoint slices
 * without ever tearing pointer slices, so narrow accesses hit exact slices and wide
 * scalar/vector accesses pack/unpack respecting target endianness and LIR legality. */
static bool sroa_refine_slices_for_overlap(SroaCand *cand, int64_t off, uint32_t sz,
                                           PirType ty, uint32_t eff_al,
                                           uint32_t max_slices, uint32_t max_bits,
                                           uint8_t ptr_bytes, const PirTargetSpec *target) {
    if (cand->alloc_size < 8u || cand->alloc_size > 128u) {
        return false;
    }
    bool in_ok = sroa_scalar_bitslice_ok_for_target(ty, sz, max_bits) ||
                 sroa_ptr_bitslice_ok(ty, sz, max_bits, ptr_bytes) ||
                 sroa_vec_bitslice_ok_for_target(ty, sz, max_bits, target);
    if (!in_ok) {
        return false;
    }

    int64_t cuts[132];
    uint32_t ncuts = 0u;
    cuts[ncuts++] = off;
    cuts[ncuts++] = off + (int64_t)sz;
    if (ty.kind == PIR_TYPE_VECTOR) {
        cuts[ncuts++] = off + (int64_t)(sz / 2u);
    }

    bool ov[SROA_MAX_SLICES];
    memset(ov, 0, sizeof(ov));
    for (uint32_t k = 0u; k < cand->nslices; ++k) {
        const SroaSlice *sl = &cand->slices[k];
        if (!(off + (int64_t)sz <= sl->offset || sl->offset + (int64_t)sl->size <= off)) {
            bool sl_ok = sroa_scalar_bitslice_ok_for_target(sl->ty, sl->size, max_bits) ||
                         sroa_ptr_bitslice_ok(sl->ty, sl->size, max_bits, ptr_bytes) ||
                         sroa_vec_bitslice_ok_for_target(sl->ty, sl->size, max_bits, target);
            if (!sl_ok) {
                return false;
            }
            ov[k] = true;
            if (ncuts + 3u > 132u) return false;
            cuts[ncuts++] = sl->offset;
            cuts[ncuts++] = sl->offset + (int64_t)sl->size;
            if (sl->ty.kind == PIR_TYPE_VECTOR) {
                cuts[ncuts++] = sl->offset + (int64_t)(sl->size / 2u);
            }
        }
    }

    for (uint32_t i = 1u; i < ncuts; ++i) {
        int64_t v = cuts[i];
        uint32_t j = i;
        while (j > 0u && cuts[j - 1u] > v) {
            cuts[j] = cuts[j - 1u];
            j--;
        }
        cuts[j] = v;
    }
    uint32_t ucuts = 0u;
    for (uint32_t i = 0u; i < ncuts; ++i) {
        if (ucuts == 0u || cuts[i] != cuts[ucuts - 1u]) {
            cuts[ucuts++] = cuts[i];
        }
    }

    /* Never tear a pointer slice into sub-pointer integer slices. */
    if (sroa_is_as0_ptr(ty)) {
        if ((off & ((int64_t)ptr_bytes - 1)) != 0) return false;
        for (uint32_t i = 0u; i < ucuts; ++i) {
            if (cuts[i] > off && cuts[i] < off + (int64_t)sz) return false;
        }
    }
    for (uint32_t k = 0u; k < cand->nslices; ++k) {
        if (!ov[k]) continue;
        const SroaSlice *sl = &cand->slices[k];
        if (sroa_is_as0_ptr(sl->ty)) {
            if ((sl->offset & ((int64_t)ptr_bytes - 1)) != 0) return false;
            for (uint32_t i = 0u; i < ucuts; ++i) {
                if (cuts[i] > sl->offset && cuts[i] < sl->offset + (int64_t)sl->size) return false;
            }
        }
    }

    SroaSlice next_sl[SROA_MAX_SLICES];
    uint32_t  next_n = 0u;
    for (uint32_t k = 0u; k < cand->nslices; ++k) {
        if (!ov[k]) {
            if (next_n >= max_slices) return false;
            next_sl[next_n++] = cand->slices[k];
        }
    }

    for (uint32_t i = 0u; i + 1u < ucuts; ++i) {
        int64_t cur = cuts[i];
        int64_t end = cuts[i + 1u];
        while (cur < end) {
            int64_t rem = end - cur;
            uint32_t psz = (rem >= 8 && max_bits >= 64u && (cur & 7) == 0) ? 8u
                         : (rem >= 4 && max_bits >= 32u) ? 4u
                         : (rem >= 2 && max_bits >= 16u) ? 2u : 1u;
            if (next_n >= max_slices) return false;
            PirType pty = sroa_int_type_for_bytes(psz);
            uint32_t pal = psz;
            if (cur == off && psz == sz) {
                if (sroa_is_as0_ptr(ty) || pir_type_is_float(ty)) pty = ty;
                if (eff_al > pal) pal = eff_al;
            }
            for (uint32_t k = 0u; k < cand->nslices; ++k) {
                if (!ov[k]) continue;
                const SroaSlice *sl = &cand->slices[k];
                if (sl->offset == cur && sl->size == psz) {
                    if (sroa_is_as0_ptr(sl->ty)) {
                        pty = sl->ty;
                    } else if (pir_type_is_float(sl->ty) && !pir_type_is_float(pty) &&
                               !sroa_is_as0_ptr(pty)) {
                        pty = sl->ty;
                    }
                    if (sl->max_align > pal) pal = sl->max_align;
                }
            }
            SroaSlice *ns = &next_sl[next_n++];
            ns->offset         = cur;
            ns->size           = psz;
            ns->max_align      = pal;
            ns->ty             = pty;
            ns->new_alloca_val = PIR_INVALID_ID;
            ns->promote        = false;
            cur += (int64_t)psz;
        }
    }

    memcpy(cand->slices, next_sl, (size_t)next_n * sizeof(SroaSlice));
    cand->nslices      = next_n;
    cand->has_wide_mix = true;
    return true;
}

static void sroa_record_access(SroaCand *cand, int64_t off, PirType ty, uint32_t flags,
                               uint32_t align, uint8_t ptr_bytes, uint32_t max_slices,
                               const PirTargetSpec *target) {
    if (!cand->ok && !cand->partial_ok) return;
    uint32_t sz = sroa_type_bytes(ty, ptr_bytes);
    if (sz == 0u || off < 0 || (uint64_t)off + (uint64_t)sz > cand->alloc_size) {
        cand->ok         = false;
        cand->partial_ok = false;
        return;
    }
    if ((flags & PIR_FLAG_VOLATILE) != 0u) {
        cand->ok = false;
        if (cand->partial_ok) {
            sroa_bs_set_range(&cand->blocked_bytes, off, (uint64_t)sz);
        }
        return;
    }
    uint32_t eff_al = (align > sz) ? align : sz;
    if (off != 0) cand->has_nonzero_off = true;

    /* Partial-struct SROA slice recording path (used when dynamic ptr_add disabled full SROA). */
    if (!cand->ok) {
        if (cand->mixed_width || cand->has_wide_mix) {
            cand->partial_ok = false;
            return;
        }
        bool overlapped = false;
        for (uint32_t k = 0u; k < cand->nslices; ++k) {
            SroaSlice *sl = &cand->slices[k];
            if (sl->offset == off && sl->size == sz) {
                if (!pir_type_eq(sl->ty, ty)) {
                    if (sroa_types_bitcastable(sl->ty, ty, target, ptr_bytes)) {
                        cand->has_bitcast = true;
                        if (sroa_is_as0_ptr(ty) ||
                            (pir_type_is_float(ty) && !pir_type_is_float(sl->ty) && !sroa_is_as0_ptr(sl->ty))) {
                            sl->ty = ty;
                        }
                    } else {
                        sroa_bs_set_range(&cand->blocked_bytes, off, (uint64_t)sz);
                        return;
                    }
                }
                if (eff_al > sl->max_align) sl->max_align = eff_al;
                return;
            }
            if (!(off + (int64_t)sz <= sl->offset || sl->offset + (int64_t)sl->size <= off)) {
                sroa_bs_set_range(&cand->blocked_bytes, sl->offset, (uint64_t)sl->size);
                overlapped = true;
            }
        }
        if (overlapped) {
            sroa_bs_set_range(&cand->blocked_bytes, off, (uint64_t)sz);
            return;
        }
        if (cand->nslices >= SROA_MAX_SLICES) {
            sroa_bs_set_range(&cand->blocked_bytes, off, (uint64_t)sz);
            return;
        }
        SroaSlice *ns = &cand->slices[cand->nslices++];
        ns->offset         = off;
        ns->size           = sz;
        ns->max_align      = eff_al;
        ns->ty             = ty;
        ns->new_alloca_val = PIR_INVALID_ID;
        ns->promote        = false;
        return;
    }

    if (!sroa_is_bitslice_scalar(ty)) {
        cand->all_int_or_fp = false;
        if (cand->mixed_width) { cand->ok = false; return; }
    }
    if (cand->mixed_width) return;

    uint32_t max_bits = (target && target->caps.max_int_bits > 0u) ? (uint32_t)target->caps.max_int_bits : 64u;
    uint32_t need_bits = (cand->alloc_size > 4u) ? 64u : 32u;
    bool can_mix = (cand->alloc_size <= 8u && cand->all_int_or_fp && max_bits >= need_bits);

    for (uint32_t k = 0u; k < cand->nslices; ++k) {
        SroaSlice *sl = &cand->slices[k];
        if (sl->offset == off && sl->size == sz) {
            if (!pir_type_eq(sl->ty, ty)) {
                if (sroa_types_bitcastable(sl->ty, ty, target, ptr_bytes)) {
                    cand->has_bitcast = true;
                    if (sroa_is_as0_ptr(ty) ||
                        (pir_type_is_float(ty) && !pir_type_is_float(sl->ty) && !sroa_is_as0_ptr(sl->ty)) ||
                        (ty.kind == PIR_TYPE_VECTOR && sl->ty.kind == PIR_TYPE_VECTOR &&
                         pir_vec_lanes(ty.u.vec) < pir_vec_lanes(sl->ty.u.vec))) {
                        sl->ty = ty;
                    }
                } else if (can_mix) {
                    cand->mixed_width = true;
                    return;
                } else {
                    cand->ok = false;
                }
            }
            if (eff_al > sl->max_align) sl->max_align = eff_al;
            return;
        }
        if (!(off + (int64_t)sz <= sl->offset || sl->offset + (int64_t)sl->size <= off)) {
            if (can_mix) {
                cand->mixed_width = true;
                return;
            }
            if (sroa_refine_slices_for_overlap(cand, off, sz, ty, eff_al, max_slices,
                                               max_bits, ptr_bytes, target)) {
                return;
            }
            cand->ok = false;
            return;
        }
    }
    if (cand->nslices >= max_slices) {
        if (can_mix) {
            cand->mixed_width = true;
            return;
        }
        cand->ok = false;
        return;
    }
    SroaSlice *ns = &cand->slices[cand->nslices++];
    ns->offset         = off;
    ns->size           = sz;
    ns->max_align      = eff_al;
    ns->ty             = ty;
    ns->new_alloca_val = PIR_INVALID_ID;
    ns->promote        = false;
}

/* Derive SROA slice/size caps from the target's allocatable register file size so
 * wide-register targets (ARM64/RV64/PPC64/MIPS64/LA64/Wasm) promote large aggregates
 * at -O2/-O3 while 16-reg (x86_64/Thumb2/s390x) and <=8-reg (i386/m68k/MCUs) avoid spill storms. */
static void sroa_target_limits(const PirTargetSpec *target, bool o3,
                               uint32_t *max_slices_out, uint64_t *max_bytes_out) {
    if (!target || target->caps.alloc_gpr == 0u) {
        *max_slices_out = o3 ? SROA_MAX_SLICES : SROA_MAX_SLICES_O2;
        *max_bytes_out  = o3 ? SROA_MAX_ALLOC_BYTES : SROA_MAX_ALLOC_BYTES_O2;
        return;
    }
    uint8_t gp = target->caps.alloc_gpr;
    uint8_t fp = target->caps.alloc_fpr;
    uint8_t wide = (fp > gp) ? fp : gp;
    if (wide >= 20u) {
        *max_slices_out = SROA_MAX_SLICES;
        *max_bytes_out  = SROA_MAX_ALLOC_BYTES;
    } else if (gp >= 9u || fp >= 12u) {
        *max_slices_out = SROA_MAX_SLICES_O2;
        *max_bytes_out  = SROA_MAX_ALLOC_BYTES_O2;
    } else {
        *max_slices_out = 8u;
        *max_bytes_out  = 128u;
    }
}

static uint32_t sroa_lowbit_align(uint64_t x) {
    if (x == 0u) return 64u;
    uint64_t lb = x & (UINT64_C(0) - x);
    return (lb > 64u) ? 64u : (uint32_t)lb;
}

typedef struct {
    uint32_t off;
    uint32_t sz;
    PirType  ty;
} SroaCopyChunk;

/* Plan variable-width, field-boundary-aligned, provenance-preserving scalar chunks
 * covering `need_mask` (a subset of `[0, nbytes)`, `1 <= nbytes <= 64`) for a
 * `memcpy`/`memmove` involving local allocas `da` and/or `sa`:
 *   - Splits along the union of all observed scalar field boundaries on `da` and `sa`
 *     so e.g. an `i32` field + 4B tail padding never synthesizes an overlapping `i64`.
 *   - Skips bytes with bit clear in `need_mask` (provably dead struct/tail padding).
 *   - Preserves `ptr` chunks (exact `ptr_bytes` width and matching addrspace) so pointer
 *     and stacksave provenance is never stripped.
 *   - Respects `target->caps.max_int_bits` and `target->caps.has_fast_unaligned` across
 *     16/32/64-bit targets. */
static bool sroa_plan_memcpy_chunks(const PirModule *mod,
                                    const PirFunction *fn,
                                    PirInstId cur_iid,
                                    const int32_t *val_alloc,
                                    const int64_t *val_off,
                                    uint32_t nvals,
                                    uint8_t ptr_bytes,
                                    const PirTargetSpec *target,
                                    int32_t da, int64_t dst_off,
                                    int32_t sa, int64_t src_off,
                                    uint64_t nbytes,
                                    uint64_t need_mask,
                                    uint32_t sal, uint32_t dal,
                                    bool sa_proven_no_ptr,
                                    bool da_proven_no_ptr_read,
                                    bool local_nonesc,
                                    SroaCopyChunk out_chunks[16],
                                    uint32_t *out_nchunks) {
    if (nbytes == 0u || nbytes > 64u || need_mask == 0u) return false;
    uint32_t max_int_bits  = (target && target->caps.max_int_bits > 0u)
                             ? (uint32_t)target->caps.max_int_bits : 64u;
    uint32_t max_int_bytes = max_int_bits / 8u;
    uint32_t max_word      = (max_int_bytes < (uint32_t)ptr_bytes)
                             ? max_int_bytes : (uint32_t)ptr_bytes;
    if (max_word > 8u) max_word = 8u;
    if (max_word == 0u) max_word = 1u;

    uint64_t bnd_mask = UINT64_C(1) | ((nbytes < 64u) ? (UINT64_C(1) << nbytes) : 0u);
    bool     byte_is_ptr[64];
    uint8_t  ptr_start_sz[64];
    PirType  ptr_start_ty[64];
    bool     byte_non_ptr[64];
    bool     byte_scalar_non_ptr[64];
    memset(byte_is_ptr, 0, sizeof(byte_is_ptr));
    memset(ptr_start_sz, 0, sizeof(ptr_start_sz));
    memset(ptr_start_ty, 0, sizeof(ptr_start_ty));
    memset(byte_non_ptr, 0, sizeof(byte_non_ptr));
    memset(byte_scalar_non_ptr, 0, sizeof(byte_scalar_non_ptr));

    uint8_t  obs_off[64];
    uint8_t  obs_sz[64];
    PirType  obs_ty[64];
    uint32_t nobs = 0u;

    bool sa_unk_write = false;
    bool da_unk_read  = false;

    int32_t sides_a[2]   = { da, sa };
    int64_t sides_off[2] = { dst_off, src_off };

    for (uint32_t bb = 0u; bb < fn->blocks.len; ++bb) {
        const PirBlock *blk = &fn->blocks.data[bb];
        for (uint32_t k = 0u; k < blk->insts.len; ++k) {
            PirInstId ni_iid = blk->insts.data[k];
            const PirInst *ni = &fn->insts.data[ni_iid];

            uint32_t nt = pir_inst_target_count(ni);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ni, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    if (bt->args[ai].kind == PIR_OPER_VAL && bt->args[ai].u.val < nvals) {
                        int32_t oa = val_alloc[bt->args[ai].u.val];
                        if (oa >= 0) {
                            if (oa == sa) sa_unk_write = true;
                            if (oa == da) da_unk_read  = true;
                        }
                    }
                }
            }

            if (ni_iid == cur_iid) continue;
            if (ni->op == PIR_OP_DBG_DECLARE || ni->op == PIR_OP_DBG_VALUE) continue;

            if (ni->op == PIR_OP_PTR_ADD && ni->operand_count == 2u) {
                if (ni->operands[0].kind == PIR_OPER_VAL && ni->operands[0].u.val < nvals) {
                    int32_t oa = val_alloc[ni->operands[0].u.val];
                    if (oa >= 0 && (ni->results[0] >= nvals || val_alloc[ni->results[0]] != oa)) {
                        if (oa == sa) sa_unk_write = true;
                        if (oa == da) da_unk_read  = true;
                    }
                }
                if (ni->operands[1].kind == PIR_OPER_VAL && ni->operands[1].u.val < nvals) {
                    int32_t oa = val_alloc[ni->operands[1].u.val];
                    if (oa >= 0) {
                        if (oa == sa) sa_unk_write = true;
                        if (oa == da) da_unk_read  = true;
                    }
                }
                continue;
            }
            if (ni->op == PIR_OP_COPY && ni->operand_count == 1u) {
                if (ni->operands[0].kind == PIR_OPER_VAL && ni->operands[0].u.val < nvals) {
                    int32_t oa = val_alloc[ni->operands[0].u.val];
                    if (oa >= 0 && (ni->results[0] >= nvals || val_alloc[ni->results[0]] != oa)) {
                        if (oa == sa) sa_unk_write = true;
                        if (oa == da) da_unk_read  = true;
                    }
                }
                continue;
            }

            PirValueId pv = PIR_INVALID_ID;
            if (ni->op == PIR_OP_LOAD && ni->operand_count >= 1u &&
                ni->operands[0].kind == PIR_OPER_VAL && ni->operands[0].u.val < nvals) {
                pv = ni->operands[0].u.val;
            } else if (ni->op == PIR_OP_STORE && ni->operand_count == 2u) {
                if (ni->operands[0].kind == PIR_OPER_VAL && ni->operands[0].u.val < nvals) {
                    int32_t oa = val_alloc[ni->operands[0].u.val];
                    if (oa >= 0) {
                        if (oa == sa) sa_unk_write = true;
                        if (oa == da) da_unk_read  = true;
                    }
                }
                if (ni->operands[1].kind == PIR_OPER_VAL && ni->operands[1].u.val < nvals) {
                    pv = ni->operands[1].u.val;
                }
            } else {
                PirStdlibMemKind omk = pir_call_stdlib_mem_kind(mod, ni);
                if ((omk == PIR_STDLIB_MEM_MEMCPY || omk == PIR_STDLIB_MEM_MEMMOVE) &&
                    ni->operand_count == 4u &&
                    (ni->result_count == 0u || ni->results[0] == PIR_INVALID_ID)) {
                    if (ni->operands[1].kind == PIR_OPER_VAL && ni->operands[1].u.val < nvals) {
                        int32_t oa = val_alloc[ni->operands[1].u.val];
                        if (oa >= 0 && oa == sa) sa_unk_write = true;
                    }
                    if (ni->operands[2].kind == PIR_OPER_VAL && ni->operands[2].u.val < nvals) {
                        int32_t oa = val_alloc[ni->operands[2].u.val];
                        if (oa >= 0 && oa == da) da_unk_read = true;
                    }
                    for (uint32_t oi = 0u; oi < ni->operand_count; ++oi) {
                        if (oi == 1u || oi == 2u) continue;
                        if (ni->operands[oi].kind == PIR_OPER_VAL && ni->operands[oi].u.val < nvals) {
                            int32_t oa = val_alloc[ni->operands[oi].u.val];
                            if (oa >= 0) {
                                if (oa == sa) sa_unk_write = true;
                                if (oa == da) da_unk_read  = true;
                            }
                        }
                    }
                } else {
                    for (uint32_t oi = 0u; oi < ni->operand_count; ++oi) {
                        if (ni->operands[oi].kind == PIR_OPER_VAL && ni->operands[oi].u.val < nvals) {
                            int32_t oa = val_alloc[ni->operands[oi].u.val];
                            if (oa >= 0) {
                                if (oa == sa) sa_unk_write = true;
                                if (oa == da) da_unk_read  = true;
                            }
                        }
                    }
                }
                continue;
            }

            if (pv == PIR_INVALID_ID) continue;
            int32_t pa = val_alloc[pv];
            if (pa < 0 || (pa != da && pa != sa)) continue;
            uint32_t psz = sroa_type_bytes(ni->ty, ptr_bytes);
            if (psz == 0u) continue;
            int64_t poff = val_off[pv];
            bool is_ptr = (ni->ty.kind == PIR_TYPE_SCALAR && ni->ty.u.scalar == PIR_SCALAR_PTR);

            for (uint32_t side = 0u; side < 2u; ++side) {
                if (sides_a[side] < 0 || pa != sides_a[side]) continue;
                int64_t base_off = sides_off[side];
                if (poff > INT64_MAX - (int64_t)psz ||
                    base_off > INT64_MAX - (int64_t)nbytes) {
                    return false;
                }
                int64_t end_off = base_off + (int64_t)nbytes;
                if (poff + (int64_t)psz <= base_off || poff >= end_off) continue;

                if (poff < base_off || poff + (int64_t)psz > end_off) {
                    if (is_ptr) return false;
                    uint32_t lo = (poff > base_off) ? (uint32_t)(poff - base_off) : 0u;
                    uint32_t hi = (poff + (int64_t)psz < end_off)
                                  ? (uint32_t)(poff + (int64_t)psz - base_off)
                                  : (uint32_t)nbytes;
                    bnd_mask |= (UINT64_C(1) << lo);
                    if (hi < 64u) bnd_mask |= (UINT64_C(1) << hi);
                    bool is_wide_vec = (ni->ty.kind == PIR_TYPE_VECTOR && psz > (uint32_t)ptr_bytes);
                    for (uint32_t bi = lo; bi < hi; ++bi) {
                        byte_non_ptr[bi] = true;
                        if (!is_wide_vec) byte_scalar_non_ptr[bi] = true;
                    }
                    continue;
                }

                uint32_t rel = (uint32_t)(poff - base_off);
                bnd_mask |= (UINT64_C(1) << rel);
                if (rel + psz < 64u) bnd_mask |= (UINT64_C(1) << (rel + psz));

                if (is_ptr) {
                    if (psz != (uint32_t)ptr_bytes) return false;
                    if (ptr_start_sz[rel] != 0u &&
                        (ptr_start_sz[rel] != (uint8_t)psz ||
                         !pir_type_eq(ptr_start_ty[rel], ni->ty))) {
                        return false;
                    }
                    for (uint32_t bi = 0u; bi < psz; ++bi) {
                        if (byte_is_ptr[rel + bi] && ptr_start_sz[rel] == 0u) {
                            return false;
                        }
                        byte_is_ptr[rel + bi] = true;
                    }
                    ptr_start_sz[rel] = (uint8_t)psz;
                    ptr_start_ty[rel] = ni->ty;
                } else {
                    bool is_wide_vec = (ni->ty.kind == PIR_TYPE_VECTOR && psz > (uint32_t)ptr_bytes);
                    for (uint32_t bi = 0u; bi < psz; ++bi) {
                        byte_non_ptr[rel + bi] = true;
                        if (!is_wide_vec) byte_scalar_non_ptr[rel + bi] = true;
                    }
                    if (nobs < 64u) {
                        obs_off[nobs] = (uint8_t)rel;
                        obs_sz[nobs]  = (uint8_t)psz;
                        obs_ty[nobs]  = ni->ty;
                        nobs++;
                    }
                }
            }
        }
    }

    for (uint32_t bi = 0u; bi < (uint32_t)nbytes; ++bi) {
        if (((need_mask >> bi) & UINT64_C(1)) != 0u &&
            byte_is_ptr[bi] && byte_scalar_non_ptr[bi]) {
            return false;
        }
    }

    bool proven_nonptr = (sa >= 0 && !sa_unk_write) ||
                         (da >= 0 && !da_unk_read) ||
                         sa_proven_no_ptr ||
                         da_proven_no_ptr_read;
    bool fast_unaligned = (target && target->caps.has_fast_unaligned);
    uint32_t local_al = 64u;
    if (da >= 0 && dal < local_al) local_al = dal;
    if (sa >= 0 && sal < local_al) local_al = sal;

    uint32_t nchunks = 0u;
    uint32_t pos = 0u;
    while (pos < (uint32_t)nbytes) {
        if (((need_mask >> pos) & UINT64_C(1)) == 0u) {
            pos++;
            continue;
        }
        if (byte_is_ptr[pos]) {
            uint32_t psz = (uint32_t)ptr_bytes;
            if (ptr_start_sz[pos] != (uint8_t)psz || pos + psz > (uint32_t)nbytes) {
                return false;
            }
            for (uint32_t bi = 1u; bi < psz; ++bi) {
                if (((need_mask >> (pos + bi)) & UINT64_C(1)) == 0u ||
                    ((bnd_mask >> (pos + bi)) & UINT64_C(1)) != 0u ||
                    !byte_is_ptr[pos + bi]) {
                    return false;
                }
            }
            uint32_t rel_al = sroa_lowbit_align((uint64_t)pos);
            uint32_t p_sal  = (sal < rel_al) ? sal : rel_al;
            uint32_t p_dal  = (dal < rel_al) ? dal : rel_al;
            uint32_t p_min  = (p_sal < p_dal) ? p_sal : p_dal;
            if (!fast_unaligned && p_min < psz) return false;
            if (nchunks >= 16u) return false;
            out_chunks[nchunks].off = pos;
            out_chunks[nchunks].sz  = psz;
            out_chunks[nchunks].ty  = ptr_start_ty[pos];
            nchunks++;
            pos += psz;
            continue;
        }

        bool seg_obs_nonptr = byte_non_ptr[pos];
        uint32_t seg_end = pos + 1u;
        while (seg_end < (uint32_t)nbytes &&
               ((need_mask >> seg_end) & UINT64_C(1)) != 0u &&
               ((bnd_mask >> seg_end) & UINT64_C(1)) == 0u &&
               !byte_is_ptr[seg_end] &&
               byte_non_ptr[seg_end] == seg_obs_nonptr) {
            seg_end++;
        }
        uint32_t seg_len = seg_end - pos;

        /* Check if observed accesses on [pos, seg_end) are exclusively a single float
         * type (f32 or f64) or an exact-width field. */
        bool    saw_exact_field = false;
        bool    saw_flt = false;
        bool    saw_non_flt = false;
        PirType flt_ty = pir_type_scalar(PIR_SCALAR_F32);
        for (uint32_t oi = 0u; oi < nobs; ++oi) {
            uint32_t o0 = obs_off[oi];
            uint32_t o1 = o0 + obs_sz[oi];
            if (o1 <= pos || o0 >= seg_end) continue;
            if (o0 == pos && o1 == seg_end) {
                saw_exact_field = true;
                if (obs_ty[oi].kind == PIR_TYPE_SCALAR &&
                    ((seg_len == 4u && obs_ty[oi].u.scalar == PIR_SCALAR_F32) ||
                     (seg_len == 8u && obs_ty[oi].u.scalar == PIR_SCALAR_F64))) {
                    saw_flt = true;
                    flt_ty  = obs_ty[oi];
                } else {
                    saw_non_flt = true;
                }
            } else {
                saw_non_flt = true;
            }
        }
        bool use_exact_flt = (saw_flt && !saw_non_flt);

        uint32_t cur = pos;
        while (cur < seg_end) {
            uint32_t rem    = seg_end - cur;
            uint32_t rel_al = sroa_lowbit_align((uint64_t)cur);
            uint32_t p_sal  = (sal < rel_al) ? sal : rel_al;
            uint32_t p_dal  = (dal < rel_al) ? dal : rel_al;
            uint32_t p_min  = (p_sal < p_dal) ? p_sal : p_dal;

            uint32_t csz = 1u;
            PirType  cty = pir_type_scalar(PIR_SCALAR_I8);
            if (cur == pos && rem == 8u && use_exact_flt) {
                if (!fast_unaligned && p_min < 8u) return false;
                if (8u >= (uint32_t)ptr_bytes && !proven_nonptr &&
                    !(local_nonesc && seg_obs_nonptr)) {
                    return false;
                }
                csz = 8u;
                cty = flt_ty;
            } else {
                if (!fast_unaligned && saw_exact_field && cur == pos &&
                    seg_len <= max_word && p_min < seg_len) {
                    return false;
                }
                uint32_t cap = max_word;
                if (!fast_unaligned && p_min < cap) cap = p_min;
                /* For untouched pass-through gaps on a ptr-aligned non-escaping local
                 * alloca, align up to ptr_bytes boundaries so naturally aligned pointer
                 * fields are never torn across sub-word chunks. */
                if (!proven_nonptr && !seg_obs_nonptr && local_nonesc &&
                    local_al >= (uint32_t)ptr_bytes &&
                    (uint32_t)ptr_bytes > 1u &&
                    (cur & ((uint32_t)ptr_bytes - 1u)) != 0u) {
                    uint32_t next_p = (cur + (uint32_t)ptr_bytes - 1u) &
                                      ~((uint32_t)ptr_bytes - 1u);
                    if (cur + rem > next_p && rel_al < cap) {
                        cap = rel_al;
                    }
                }
                if (rem >= 8u && cap >= 8u) csz = 8u;
                else if (rem >= 4u && cap >= 4u) csz = 4u;
                else if (rem >= 2u && cap >= 2u) csz = 2u;
                else csz = 1u;

                if (csz >= (uint32_t)ptr_bytes && !proven_nonptr) {
                    if (local_nonesc && seg_obs_nonptr) {
                        if (cur == pos && csz == seg_len && use_exact_flt) {
                            cty = flt_ty;
                        } else {
                            cty = sroa_int_type_for_bytes(csz);
                        }
                    } else if (local_nonesc && !seg_obs_nonptr &&
                               csz == (uint32_t)ptr_bytes &&
                               (cur & ((uint32_t)ptr_bytes - 1u)) == 0u &&
                               local_al >= (uint32_t)ptr_bytes) {
                        /* Untouched ptr-aligned pass-through field on a non-escaping
                         * alloca: emit PIR_SCALAR_PTR so pointer/stacksave provenance
                         * and raw bytes/init_bits are preserved identically. */
                        cty = pir_type_scalar(PIR_SCALAR_PTR);
                    } else {
                        return false;
                    }
                } else if (cur == pos && csz == seg_len && use_exact_flt) {
                    cty = flt_ty;
                } else {
                    cty = sroa_int_type_for_bytes(csz);
                }
            }

            if (nchunks >= 16u) return false;
            out_chunks[nchunks].off = cur;
            out_chunks[nchunks].sz  = csz;
            out_chunks[nchunks].ty  = cty;
            nchunks++;
            cur += csz;
        }
        pos = seg_end;
    }

    *out_nchunks = nchunks;
    return nchunks > 0u;
}

static uint32_t sroa_off_proven_align(const PirFunction *fn, PirOperand op, int depth) {
    if (depth > 6) return 1u;
    uint64_t c = 0u;
    if (pir_op_const_int(fn, op, &c)) return sroa_lowbit_align(c);
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return 1u;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return 1u;
    const PirInst *d = &fn->insts.data[did];
    if ((d->op == PIR_OP_COPY || d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT) &&
        d->operand_count == 1u) {
        return sroa_off_proven_align(fn, d->operands[0], depth + 1);
    }
    if (d->op == PIR_OP_SHL && d->operand_count == 2u) {
        uint64_t sh = 0u;
        if (pir_op_const_int(fn, d->operands[1], &sh)) {
            if (sh >= 6u) return 64u;
            uint32_t ba = sroa_off_proven_align(fn, d->operands[0], depth + 1);
            uint32_t sa = ba << (uint32_t)sh;
            return (sa > 64u) ? 64u : sa;
        }
        return 1u;
    }
    if (d->op == PIR_OP_MUL && d->operand_count == 2u) {
        uint32_t a0 = sroa_off_proven_align(fn, d->operands[0], depth + 1);
        uint32_t a1 = sroa_off_proven_align(fn, d->operands[1], depth + 1);
        uint32_t p  = a0 * a1;
        return (p > 64u) ? 64u : p;
    }
    if ((d->op == PIR_OP_ADD || d->op == PIR_OP_SUB) && d->operand_count == 2u) {
        uint32_t a0 = sroa_off_proven_align(fn, d->operands[0], depth + 1);
        uint32_t a1 = sroa_off_proven_align(fn, d->operands[1], depth + 1);
        return (a0 < a1) ? a0 : a1;
    }
    return 1u;
}

static uint32_t sroa_ptr_proven_align(const PirModule *mod, const PirFunction *fn,
                                      PirOperand op, int depth) {
    if (depth > 8 || op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return 1u;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return 1u;
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_ALLOCA_PTR) {
        return d->align > 0u ? d->align : 1u;
    }
    if (d->op == PIR_OP_ADDR && d->operand_count >= 1u && d->operands[0].kind == PIR_OPER_SYM) {
        const char *nm = d->operands[0].u.sym.name;
        for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
            const PirGlobal *g = &mod->globals.data[gi];
            if (g->name && nm && strcmp(g->name, nm) == 0) {
                return g->align > 0u ? g->align : 1u;
            }
        }
        return 1u;
    }
    if (d->op == PIR_OP_COPY && d->operand_count == 1u) {
        return sroa_ptr_proven_align(mod, fn, d->operands[0], depth + 1);
    }
    if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u) {
        uint32_t ba = sroa_ptr_proven_align(mod, fn, d->operands[0], depth + 1);
        uint32_t oa = sroa_off_proven_align(fn, d->operands[1], depth + 1);
        return (ba < oa) ? ba : oa;
    }
    return 1u;
}

static PirValueId sroa_resolve_copy_val(const PirFunction *fn, PirValueId v) {
    for (int depth = 0; depth < 8; ++depth) {
        if (v == PIR_INVALID_ID || v >= fn->values.len) break;
        PirInstId did = fn->values.data[v].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) break;
        const PirInst *d = &fn->insts.data[did];
        if (d->op == PIR_OP_COPY && d->operand_count == 1u &&
            d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val < fn->values.len) {
            v = d->operands[0].u.val;
            continue;
        }
        break;
    }
    return v;
}

/* Expand small constant-size memcpy/memmove involving local allocas into scalar
 * load/store sequences (all loads before all stores so memmove overlap is exact).
 *   - For non-escaping destination allocas with no external bulk reads (`!has_ext_read`),
 *     copies ONLY the provably live field bytes (`live_reads`), skipping unread struct
 *     padding (enabling both heap-to-alloca SROA and tail-padding struct-to-struct SROA).
 *   - Splits chunks along the union of known scalar field boundaries on `da` and `sa`,
 *     preserving `ptr`/`f32`/`f64` types and target-width/alignment constraints. */
static bool sroa_expand_small_mem_copies(PirModule *mod, PirFunction *fn,
                                         uint8_t ptr_bytes,
                                         const PirTargetSpec *target,
                                         bool o3) {
    if (!target) {
        return false;
    }
    uint32_t max_int_bits  = (target->caps.max_int_bits > 0u) ? (uint32_t)target->caps.max_int_bits : 64u;
    uint32_t max_int_bytes = max_int_bits / 8u;
    uint32_t max_word      = (max_int_bytes < (uint32_t)ptr_bytes) ? max_int_bytes : (uint32_t)ptr_bytes;
    if (max_word > 8u) max_word = 8u;
    if (max_word == 0u) max_word = 1u;
    uint64_t max_copy_bytes = (max_word >= 4u) ? 64u : 16u;

    uint32_t max_slices_cap  = SROA_MAX_SLICES_O2;
    uint64_t max_alloc_bytes = SROA_MAX_ALLOC_BYTES_O2;
    sroa_target_limits(target, o3, &max_slices_cap, &max_alloc_bytes);
    (void)max_slices_cap;

    uint32_t nvals = fn->values.len;
    if (nvals == 0u || fn->blocks.len == 0u) return false;

    /* Fast pre-scan: require at least one candidate entry alloca AND a stdlib memcpy/memmove. */
    bool has_cand_alloca = false;
    const PirBlock *entry = &fn->blocks.data[0];
    for (uint32_t j = 0u; j < entry->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[entry->insts.data[j]];
        if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] < nvals &&
            ins->imm_u64 > 0u && ins->imm_u64 <= max_alloc_bytes) {
            has_cand_alloca = true;
            break;
        }
    }
    if (!has_cand_alloca) return false;

    bool has_mem_call = false;
    for (uint32_t b = 0u; b < fn->blocks.len && !has_mem_call; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_CALL && ins->results[0] == PIR_INVALID_ID &&
                ins->unwind_lpad_id == 0u && ins->operand_count == 4u) {
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) {
                    has_mem_call = true;
                    break;
                }
            }
        }
    }
    if (!has_mem_call) return false;

    int32_t *val_alloc = (int32_t *)malloc(nvals * sizeof(int32_t));
    int64_t *val_off   = (int64_t *)calloc(nvals, sizeof(int64_t));
    if (!val_alloc || !val_off) abort();
    for (uint32_t v = 0u; v < nvals; ++v) val_alloc[v] = -1;

    uint32_t nallocas = 0u;
    for (uint32_t j = 0u; j < entry->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[entry->insts.data[j]];
        if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] < nvals &&
            ins->imm_u64 > 0u && ins->imm_u64 <= max_alloc_bytes) {
            val_alloc[ins->results[0]] = (int32_t)nallocas++;
            val_off[ins->results[0]]   = 0;
        }
    }

    uint64_t *alloc_size = (uint64_t *)calloc(nallocas, sizeof(uint64_t));
    if (!alloc_size) abort();
    for (uint32_t j = 0u; j < entry->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[entry->insts.data[j]];
        if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] < nvals &&
            val_alloc[ins->results[0]] >= 0) {
            alloc_size[val_alloc[ins->results[0]]] = ins->imm_u64;
        }
    }

    for (uint32_t pass = 0u; pass < 6u; ++pass) {
        bool changed = false;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_COPY && ins->operand_count == 1u &&
                    ins->results[0] < nvals && val_alloc[ins->results[0]] < 0 &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals &&
                    val_alloc[ins->operands[0].u.val] >= 0) {
                    val_alloc[ins->results[0]] = val_alloc[ins->operands[0].u.val];
                    val_off[ins->results[0]]   = val_off[ins->operands[0].u.val];
                    changed = true;
                } else if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
                           ins->results[0] < nvals && val_alloc[ins->results[0]] < 0 &&
                           ins->operands[0].kind == PIR_OPER_VAL &&
                           ins->operands[0].u.val < nvals &&
                           val_alloc[ins->operands[0].u.val] >= 0) {
                    int64_t delta = 0;
                    if (pir_op_const_i64(fn, ins->operands[1], &delta)) {
                        int64_t bo = val_off[ins->operands[0].u.val];
                        if (!((delta > 0 && bo > INT64_MAX - delta) ||
                              (delta < 0 && bo < INT64_MIN - delta))) {
                            val_alloc[ins->results[0]] = val_alloc[ins->operands[0].u.val];
                            val_off[ins->results[0]]   = bo + delta;
                            changed = true;
                        }
                    }
                }
            }
        }
        if (!changed) break;
    }

    /* Compute per-alloca escape, live-read/direct-write bitsets, and pointer provenance summaries. */
    bool       *alloc_escaped        = (bool *)calloc(nallocas, sizeof(bool));
    bool       *has_ext_read         = (bool *)calloc(nallocas, sizeof(bool));
    bool       *has_noncopy_ext_read = (bool *)calloc(nallocas, sizeof(bool));
    bool       *alloc_may_hold_ptr   = (bool *)calloc(nallocas, sizeof(bool));
    bool       *alloc_reads_ptr      = (bool *)calloc(nallocas, sizeof(bool));
    bool       *has_memset_wr        = (bool *)calloc(nallocas, sizeof(bool));
    SroaBitset *live_reads           = (SroaBitset *)calloc(nallocas, sizeof(SroaBitset));
    SroaBitset *direct_writes        = (SroaBitset *)calloc(nallocas, sizeof(SroaBitset));
    uint32_t   *copyin_cnt           = (uint32_t *)calloc(nallocas, sizeof(uint32_t));
    uint32_t   *copyout_cnt          = (uint32_t *)calloc(nallocas, sizeof(uint32_t));
    PirInstId  *copyin_iid           = (PirInstId *)malloc(nallocas * sizeof(PirInstId));
    uint32_t   *copyin_idx           = (uint32_t *)calloc(nallocas, sizeof(uint32_t));
    PirBlockId *copyin_blk           = (PirBlockId *)calloc(nallocas, sizeof(PirBlockId));
    PirValueId *copyin_src           = (PirValueId *)malloc(nallocas * sizeof(PirValueId));
    bool       *passthrough_ok       = (bool *)malloc(nallocas * sizeof(bool));
    if (!alloc_escaped || !has_ext_read || !has_noncopy_ext_read ||
        !alloc_may_hold_ptr || !alloc_reads_ptr || !has_memset_wr ||
        !live_reads || !direct_writes || !copyin_cnt || !copyout_cnt ||
        !copyin_iid || !copyin_idx || !copyin_blk || !copyin_src ||
        !passthrough_ok) {
        abort();
    }
    for (uint32_t ai = 0u; ai < nallocas; ++ai) {
        copyin_iid[ai]     = PIR_INVALID_ID;
        copyin_src[ai]     = PIR_INVALID_ID;
        passthrough_ok[ai] = true;
    }

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    if (bt->args[ai].kind == PIR_OPER_VAL && bt->args[ai].u.val < nvals) {
                        int32_t oa = val_alloc[bt->args[ai].u.val];
                        if (oa >= 0) {
                            alloc_escaped[oa]        = true;
                            has_ext_read[oa]         = true;
                            has_noncopy_ext_read[oa] = true;
                            alloc_may_hold_ptr[oa]   = true;
                            alloc_reads_ptr[oa]      = true;
                        }
                    }
                }
            }
            if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) continue;
            if (ins->op == PIR_OP_COPY && ins->operand_count == 1u) {
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t oa = val_alloc[ins->operands[0].u.val];
                    if (oa >= 0 && (ins->results[0] >= nvals || val_alloc[ins->results[0]] != oa)) {
                        alloc_escaped[oa]        = true;
                        has_ext_read[oa]         = true;
                        has_noncopy_ext_read[oa] = true;
                        alloc_may_hold_ptr[oa]   = true;
                        alloc_reads_ptr[oa]      = true;
                    }
                }
                continue;
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t oa = val_alloc[ins->operands[0].u.val];
                    if (oa >= 0 && (ins->results[0] >= nvals || val_alloc[ins->results[0]] != oa)) {
                        alloc_escaped[oa]        = true;
                        has_ext_read[oa]         = true;
                        has_noncopy_ext_read[oa] = true;
                        alloc_may_hold_ptr[oa]   = true;
                        alloc_reads_ptr[oa]      = true;
                    }
                }
                if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    int32_t oa = val_alloc[ins->operands[1].u.val];
                    if (oa >= 0) {
                        alloc_escaped[oa]        = true;
                        has_ext_read[oa]         = true;
                        has_noncopy_ext_read[oa] = true;
                        alloc_may_hold_ptr[oa]   = true;
                        alloc_reads_ptr[oa]      = true;
                    }
                }
                continue;
            }
            if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u &&
                ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                int32_t oa = val_alloc[ins->operands[0].u.val];
                if (oa >= 0) {
                    uint32_t sz = sroa_type_bytes(ins->ty, ptr_bytes);
                    int64_t  po = val_off[ins->operands[0].u.val];
                    if ((ins->flags & PIR_FLAG_VOLATILE) != 0u || sz == 0u || po < 0 ||
                        (uint64_t)po > alloc_size[oa] || (uint64_t)sz > alloc_size[oa] - (uint64_t)po) {
                        alloc_escaped[oa]        = true;
                        has_ext_read[oa]         = true;
                        has_noncopy_ext_read[oa] = true;
                        alloc_may_hold_ptr[oa]   = true;
                        alloc_reads_ptr[oa]      = true;
                    } else {
                        sroa_bs_set_range(&live_reads[oa], po, (uint64_t)sz);
                        if (ins->ty.kind == PIR_TYPE_SCALAR && ins->ty.u.scalar == PIR_SCALAR_PTR) {
                            alloc_may_hold_ptr[oa] = true;
                            alloc_reads_ptr[oa]    = true;
                        }
                    }
                }
                continue;
            }
            if (ins->op == PIR_OP_STORE && ins->operand_count == 2u) {
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t oa = val_alloc[ins->operands[0].u.val];
                    if (oa >= 0) {
                        alloc_escaped[oa]        = true;
                        has_ext_read[oa]         = true;
                        has_noncopy_ext_read[oa] = true;
                        alloc_may_hold_ptr[oa]   = true;
                        alloc_reads_ptr[oa]      = true;
                    }
                }
                if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    int32_t oa = val_alloc[ins->operands[1].u.val];
                    if (oa >= 0) {
                        uint32_t sz = sroa_type_bytes(ins->ty, ptr_bytes);
                        int64_t  po = val_off[ins->operands[1].u.val];
                        if ((ins->flags & PIR_FLAG_VOLATILE) != 0u || sz == 0u || po < 0 ||
                            (uint64_t)po > alloc_size[oa] || (uint64_t)sz > alloc_size[oa] - (uint64_t)po) {
                            alloc_escaped[oa]        = true;
                            has_ext_read[oa]         = true;
                            has_noncopy_ext_read[oa] = true;
                            alloc_may_hold_ptr[oa]   = true;
                            alloc_reads_ptr[oa]      = true;
                        } else {
                            if (ins->operands[0].kind != PIR_OPER_UNDEF) {
                                sroa_bs_set_range(&direct_writes[oa], po, (uint64_t)sz);
                            }
                            if (ins->ty.kind == PIR_TYPE_SCALAR &&
                                ins->ty.u.scalar == PIR_SCALAR_PTR) {
                                alloc_may_hold_ptr[oa] = true;
                            }
                        }
                    }
                }
                continue;
            }
            if (ins->op == PIR_OP_CALL && ins->results[0] == PIR_INVALID_ID &&
                ins->unwind_lpad_id == 0u && ins->operand_count == 4u) {
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                uint64_t nb = 0u;
                if (mk == PIR_STDLIB_MEM_MEMSET &&
                    ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals &&
                    fn->values.data[ins->operands[1].u.val].type.addrspace == 0u &&
                    pir_op_const_int(fn, ins->operands[3], &nb) && nb > 0u) {
                    int32_t da = val_alloc[ins->operands[1].u.val];
                    if (da >= 0) {
                        int64_t doff = val_off[ins->operands[1].u.val];
                        if (doff < 0 || (uint64_t)doff > alloc_size[da] ||
                            nb > alloc_size[da] - (uint64_t)doff) {
                            alloc_escaped[da]        = true;
                            has_ext_read[da]         = true;
                            has_noncopy_ext_read[da] = true;
                            alloc_may_hold_ptr[da]   = true;
                            alloc_reads_ptr[da]      = true;
                        } else {
                            has_memset_wr[da] = true;
                        }
                    }
                    for (uint32_t oi = 0u; oi < 4u; ++oi) {
                        if (oi == 1u) continue;
                        if (ins->operands[oi].kind == PIR_OPER_VAL && ins->operands[oi].u.val < nvals) {
                            int32_t oa = val_alloc[ins->operands[oi].u.val];
                            if (oa >= 0) {
                                alloc_escaped[oa]        = true;
                                has_ext_read[oa]         = true;
                                has_noncopy_ext_read[oa] = true;
                                alloc_may_hold_ptr[oa]   = true;
                                alloc_reads_ptr[oa]      = true;
                            }
                        }
                    }
                    continue;
                }
                if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) &&
                    ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals &&
                    ins->operands[2].kind == PIR_OPER_VAL && ins->operands[2].u.val < nvals &&
                    fn->values.data[ins->operands[1].u.val].type.addrspace == 0u &&
                    fn->values.data[ins->operands[2].u.val].type.addrspace == 0u &&
                    pir_op_const_int(fn, ins->operands[3], &nb) && nb > 0u) {
                    int32_t da = val_alloc[ins->operands[1].u.val];
                    int32_t sa = val_alloc[ins->operands[2].u.val];
                    bool dst_ok = true, src_ok = true;
                    if (da >= 0) {
                        int64_t doff = val_off[ins->operands[1].u.val];
                        if (doff < 0 || (uint64_t)doff > alloc_size[da] ||
                            nb > alloc_size[da] - (uint64_t)doff) {
                            dst_ok = false;
                            alloc_escaped[da]        = true;
                            has_ext_read[da]         = true;
                            has_noncopy_ext_read[da] = true;
                            alloc_may_hold_ptr[da]   = true;
                            alloc_reads_ptr[da]      = true;
                        } else {
                            copyin_cnt[da]++;
                            if (copyin_cnt[da] == 1u && b == 0u && sa < 0 &&
                                doff == 0 && nb == alloc_size[da] && nb <= max_copy_bytes) {
                                copyin_iid[da] = blk->insts.data[j];
                                copyin_idx[da] = j;
                                copyin_blk[da] = b;
                                copyin_src[da] = sroa_resolve_copy_val(fn, ins->operands[2].u.val);
                            } else {
                                passthrough_ok[da] = false;
                            }
                        }
                    }
                    if (sa >= 0) {
                        int64_t soff = val_off[ins->operands[2].u.val];
                        if (soff < 0 || (uint64_t)soff > alloc_size[sa] ||
                            nb > alloc_size[sa] - (uint64_t)soff) {
                            src_ok = false;
                            alloc_escaped[sa]        = true;
                            has_ext_read[sa]         = true;
                            has_noncopy_ext_read[sa] = true;
                            alloc_may_hold_ptr[sa]   = true;
                            alloc_reads_ptr[sa]      = true;
                        } else {
                            copyout_cnt[sa]++;
                            if (!(da < 0 && soff == 0 && nb == alloc_size[sa] &&
                                  nb <= max_copy_bytes)) {
                                passthrough_ok[sa] = false;
                            }
                            if (da < 0 || !dst_ok) {
                                has_ext_read[sa]    = true;
                                alloc_reads_ptr[sa] = true;
                                if (!dst_ok || nb > max_copy_bytes) {
                                    has_noncopy_ext_read[sa] = true;
                                }
                            }
                        }
                    }
                    if (da >= 0 && dst_ok && (sa < 0 || !src_ok)) {
                        alloc_may_hold_ptr[da] = true;
                    }
                    for (uint32_t oi = 0u; oi < 4u; ++oi) {
                        if (oi == 1u || oi == 2u) continue;
                        if (ins->operands[oi].kind == PIR_OPER_VAL && ins->operands[oi].u.val < nvals) {
                            int32_t oa = val_alloc[ins->operands[oi].u.val];
                            if (oa >= 0) {
                                alloc_escaped[oa]        = true;
                                has_ext_read[oa]         = true;
                                has_noncopy_ext_read[oa] = true;
                                alloc_may_hold_ptr[oa]   = true;
                                alloc_reads_ptr[oa]      = true;
                            }
                        }
                    }
                    continue;
                }
            }
            for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                if (ins->operands[oi].kind == PIR_OPER_VAL && ins->operands[oi].u.val < nvals) {
                    int32_t oa = val_alloc[ins->operands[oi].u.val];
                    if (oa >= 0) {
                        alloc_escaped[oa]        = true;
                        has_ext_read[oa]         = true;
                        has_noncopy_ext_read[oa] = true;
                        alloc_may_hold_ptr[oa]   = true;
                        alloc_reads_ptr[oa]      = true;
                    }
                }
            }
        }
    }

    /* Fixed-point propagation of live_reads, has_ext_read, and pointer-flow across
     * alloca-to-alloca memcpy/memmove chains (e.g. sr2 -> sr -> sr3).
     * Collect edges once and scan in reverse so arbitrary-depth forward chains
     * converge in 1-2 passes without ever truncating before fixpoint. */
    typedef struct {
        int32_t  da;
        int32_t  sa;
        int64_t  doff;
        int64_t  soff;
        uint64_t nb;
    } SroaCopyEdge;
    SroaCopyEdge *copy_edges = NULL;
    uint32_t copy_edge_len = 0u;
    uint32_t copy_edge_cap = 0u;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op != PIR_OP_CALL || ins->results[0] != PIR_INVALID_ID ||
                ins->unwind_lpad_id != 0u || ins->operand_count != 4u) {
                continue;
            }
            PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
            uint64_t nb = 0u;
            if ((mk != PIR_STDLIB_MEM_MEMCPY && mk != PIR_STDLIB_MEM_MEMMOVE) ||
                ins->operands[1].kind != PIR_OPER_VAL || ins->operands[1].u.val >= nvals ||
                ins->operands[2].kind != PIR_OPER_VAL || ins->operands[2].u.val >= nvals ||
                !pir_op_const_int(fn, ins->operands[3], &nb) || nb == 0u) {
                continue;
            }
            int32_t da = val_alloc[ins->operands[1].u.val];
            int32_t sa = val_alloc[ins->operands[2].u.val];
            if (da < 0 || sa < 0) continue;
            int64_t doff = val_off[ins->operands[1].u.val];
            int64_t soff = val_off[ins->operands[2].u.val];
            if (doff < 0 || soff < 0 ||
                (uint64_t)doff > alloc_size[da] || nb > alloc_size[da] - (uint64_t)doff ||
                (uint64_t)soff > alloc_size[sa] || nb > alloc_size[sa] - (uint64_t)soff) {
                continue;
            }
            if (copy_edge_len == copy_edge_cap) {
                uint32_t ncap = copy_edge_cap ? copy_edge_cap * 2u : 16u;
                SroaCopyEdge *ne = (SroaCopyEdge *)realloc(copy_edges, (size_t)ncap * sizeof(SroaCopyEdge));
                if (!ne) abort();
                copy_edges = ne;
                copy_edge_cap = ncap;
            }
            copy_edges[copy_edge_len].da   = da;
            copy_edges[copy_edge_len].sa   = sa;
            copy_edges[copy_edge_len].doff = doff;
            copy_edges[copy_edge_len].soff = soff;
            copy_edges[copy_edge_len].nb   = nb;
            copy_edge_len++;
        }
    }
    if (copy_edge_len > 0u) {
        for (;;) {
            bool prop_chg = false;
            for (uint32_t ei = copy_edge_len; ei-- > 0u; ) {
                int32_t  da   = copy_edges[ei].da;
                int32_t  sa   = copy_edges[ei].sa;
                int64_t  doff = copy_edges[ei].doff;
                int64_t  soff = copy_edges[ei].soff;
                uint64_t nb   = copy_edges[ei].nb;
                if (has_ext_read[da] && !has_ext_read[sa]) {
                    has_ext_read[sa] = true;
                    prop_chg = true;
                }
                if ((has_noncopy_ext_read[da] || alloc_escaped[da] || nb > max_copy_bytes) &&
                    !has_noncopy_ext_read[sa]) {
                    has_noncopy_ext_read[sa] = true;
                    prop_chg = true;
                }
                if (alloc_reads_ptr[da] && !alloc_reads_ptr[sa]) {
                    alloc_reads_ptr[sa] = true;
                    prop_chg = true;
                }
                if (alloc_may_hold_ptr[sa] && !alloc_may_hold_ptr[da]) {
                    alloc_may_hold_ptr[da] = true;
                    prop_chg = true;
                }
                if (!has_ext_read[da]) {
                    for (uint64_t k = 0u; k < nb; ++k) {
                        if (sroa_bs_test(&live_reads[da], doff + (int64_t)k) &&
                            !sroa_bs_test(&live_reads[sa], soff + (int64_t)k)) {
                            sroa_bs_set_range(&live_reads[sa], soff + (int64_t)k, 1u);
                            prop_chg = true;
                        }
                    }
                }
            }
            if (!prop_chg) break;
        }
        free(copy_edges);
    }

    SroaBitset *written       = (SroaBitset *)calloc(nallocas, sizeof(SroaBitset));
    SroaBitset *entry_written = (SroaBitset *)calloc(nallocas, sizeof(SroaBitset));
    bool       *has_undef_st  = (bool *)calloc(nallocas, sizeof(bool));
    if (!written || !entry_written || !has_undef_st) abort();

    PirCfg mcfg;
    PirDom mdom;
    pir_cfg_build(&mcfg, fn);
    pir_dom_build(&mdom, &mcfg);

    for (uint32_t ri = 0u; ri < mcfg.rpo_len; ++ri) {
        const PirBlock *blk = &fn->blocks.data[mcfg.rpo[ri]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_STORE && ins->operand_count == 2u &&
                ins->operands[0].kind == PIR_OPER_UNDEF &&
                ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                int32_t ai = val_alloc[ins->operands[1].u.val];
                if (ai >= 0) has_undef_st[ai] = true;
            }
        }
    }

    /* Validate same-pointer copy-in / modify / copy-out pass-through elision:
     * when a non-escaping local struct is copied in once at entry from *p and only
     * copied back out to the exact same *p with no aliasing writes to *p anywhere
     * in the function, untouched pass-through fields are a pure no-op. */
    for (uint32_t ai = 0u; ai < nallocas; ++ai) {
        if (!passthrough_ok[ai] || alloc_escaped[ai] || has_noncopy_ext_read[ai] ||
            !has_ext_read[ai] || has_undef_st[ai] || has_memset_wr[ai] ||
            mcfg.preds[0].len != 0u ||
            copyin_cnt[ai] != 1u || copyout_cnt[ai] == 0u ||
            copyin_blk[ai] != 0u || copyin_iid[ai] == PIR_INVALID_ID ||
            copyin_src[ai] == PIR_INVALID_ID ||
            alloc_size[ai] == 0u || alloc_size[ai] > max_copy_bytes) {
            passthrough_ok[ai] = false;
            continue;
        }
        uint64_t full_m = (alloc_size[ai] == 64u)
                          ? UINT64_MAX
                          : ((UINT64_C(1) << alloc_size[ai]) - UINT64_C(1));
        uint64_t rd_m   = sroa_bs_slice_mask(&live_reads[ai], 0, alloc_size[ai]);
        uint64_t wr_m   = sroa_bs_slice_mask(&direct_writes[ai], 0, alloc_size[ai]);
        uint64_t cin_m  = rd_m | wr_m;
        if (wr_m == 0u || (wr_m & full_m) == full_m) {
            passthrough_ok[ai] = false;
            continue;
        }
        PirOperand cin_src_op = pir_op_val(copyin_src[ai], pir_type_scalar(PIR_SCALAR_PTR));
        PirPtrInfo cin_info   = pir_alias_decompose(fn, cin_src_op, ptr_bytes);
        bool ok = true;
        PirInstId first_cout_iid = PIR_INVALID_ID;
        for (uint32_t bb = 0u; bb < fn->blocks.len && ok; ++bb) {
            const PirBlock *blk = &fn->blocks.data[bb];
            for (uint32_t jj = 0u; jj < blk->insts.len && ok; ++jj) {
                PirInstId cur_i = blk->insts.data[jj];
                if (cur_i == copyin_iid[ai]) continue;
                const PirInst *ins = &fn->insts.data[cur_i];
                if (ins->op == PIR_OP_STORE && ins->operand_count == 2u) {
                    if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) {
                        ok = false;
                        break;
                    }
                    if (ins->operands[1].kind == PIR_OPER_VAL &&
                        ins->operands[1].u.val < nvals) {
                        int32_t oa = val_alloc[ins->operands[1].u.val];
                        if (oa >= 0 && !alloc_escaped[oa]) continue;
                    }
                    uint32_t ssz = sroa_type_bytes(ins->ty, ptr_bytes);
                    if (ssz == 0u) {
                        ok = false;
                        break;
                    }
                    PirPtrInfo si = pir_alias_decompose(fn, ins->operands[1], ptr_bytes);
                    if (pir_alias_query_info(mod, &si, ssz, &cin_info,
                                             (uint32_t)alloc_size[ai], ptr_bytes) != PIR_ALIAS_NO) {
                        ok = false;
                        break;
                    }
                    continue;
                }
                if (ins->op == PIR_OP_CALL && ins->results[0] == PIR_INVALID_ID &&
                    ins->unwind_lpad_id == 0u && ins->operand_count == 4u) {
                    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                    if (mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) {
                        int32_t c_sa = (ins->operands[2].kind == PIR_OPER_VAL &&
                                        ins->operands[2].u.val < nvals)
                                       ? val_alloc[ins->operands[2].u.val] : -1;
                        int32_t c_da = (ins->operands[1].kind == PIR_OPER_VAL &&
                                        ins->operands[1].u.val < nvals)
                                       ? val_alloc[ins->operands[1].u.val] : -1;
                        if (c_sa == (int32_t)ai) {
                            if (c_da >= 0 ||
                                ins->operands[1].kind != PIR_OPER_VAL ||
                                sroa_resolve_copy_val(fn, ins->operands[1].u.val) != copyin_src[ai] ||
                                (bb == 0u && jj <= copyin_idx[ai])) {
                                ok = false;
                                break;
                            }
                            if (first_cout_iid == PIR_INVALID_ID) first_cout_iid = cur_i;
                            continue;
                        }
                        if (c_da >= 0 && !alloc_escaped[c_da]) continue;
                    } else if (mk == PIR_STDLIB_MEM_MEMSET) {
                        int32_t c_da = (ins->operands[1].kind == PIR_OPER_VAL &&
                                        ins->operands[1].u.val < nvals)
                                       ? val_alloc[ins->operands[1].u.val] : -1;
                        if (c_da >= 0 && !alloc_escaped[c_da]) continue;
                    }
                }
                if ((pir_inst_effects(mod, fn, ins) &
                     (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER)) != 0u) {
                    ok = false;
                    break;
                }
            }
        }
        if (ok && first_cout_iid != PIR_INVALID_ID) {
            const PirInst *cin_ins  = &fn->insts.data[copyin_iid[ai]];
            const PirInst *cout_ins = &fn->insts.data[first_cout_iid];
            uint32_t cin_dal  = sroa_ptr_proven_align(mod, fn, cin_ins->operands[1], 0);
            uint32_t cin_sal  = sroa_ptr_proven_align(mod, fn, cin_ins->operands[2], 0);
            uint32_t cout_dal = sroa_ptr_proven_align(mod, fn, cout_ins->operands[1], 0);
            uint32_t cout_sal = sroa_ptr_proven_align(mod, fn, cout_ins->operands[2], 0);
            SroaCopyChunk tmp_chunks[16];
            uint32_t tmp_n = 0u;
            if (!sroa_plan_memcpy_chunks(mod, fn, copyin_iid[ai], val_alloc, val_off,
                                         nvals, ptr_bytes, target,
                                         (int32_t)ai, 0, -1, 0,
                                         alloc_size[ai], cin_m, cin_sal, cin_dal,
                                         false, false, true,
                                         tmp_chunks, &tmp_n) ||
                !sroa_plan_memcpy_chunks(mod, fn, first_cout_iid, val_alloc, val_off,
                                         nvals, ptr_bytes, target,
                                         -1, 0, (int32_t)ai, 0,
                                         alloc_size[ai], wr_m, cout_sal, cout_dal,
                                         !alloc_may_hold_ptr[ai], false, true,
                                         tmp_chunks, &tmp_n)) {
                ok = false;
            }
        } else {
            ok = false;
        }
        passthrough_ok[ai] = ok;
    }

    uint32_t nblks = fn->blocks.len;
    SroaBitset *dom_written = NULL;
    if ((uint64_t)nblks * (uint64_t)nallocas <= 16384u) {
        dom_written = (SroaBitset *)calloc((size_t)nblks * (size_t)nallocas, sizeof(SroaBitset));
        if (!dom_written) abort();
    }

    for (uint32_t j = 0u; j < entry->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[entry->insts.data[j]];
        if (ins->op == PIR_OP_STORE && ins->operand_count == 2u &&
            ins->operands[0].kind != PIR_OPER_UNDEF &&
            ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
            int32_t ai = val_alloc[ins->operands[1].u.val];
            if (ai >= 0) {
                uint32_t sz = sroa_type_bytes(ins->ty, ptr_bytes);
                sroa_bs_set_range(&entry_written[ai], val_off[ins->operands[1].u.val], (uint64_t)sz);
            }
        }
    }

    PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
    PirType idx_ty = pir_ptr_idx_type(ptr_bytes);
    bool any_expanded = false;

    for (uint32_t ri = 0u; ri < mcfg.rpo_len; ++ri) {
        PirBlockId b = mcfg.rpo[ri];
        if (b == 0u) {
            memset(written, 0, nallocas * sizeof(SroaBitset));
        } else if (dom_written && mdom.idom[b] < nblks) {
            const SroaBitset *pw = &dom_written[(size_t)mdom.idom[b] * (size_t)nallocas];
            for (uint32_t ai = 0u; ai < nallocas; ++ai) {
                written[ai] = has_undef_st[ai] ? entry_written[ai] : pw[ai];
            }
        } else {
            memcpy(written, entry_written, nallocas * sizeof(SroaBitset));
        }

        bool blk_has = false;
        uint32_t ninst = fn->blocks.data[b].insts.len;
        for (uint32_t j = 0u; j < ninst; ++j) {
            const PirInst *ins = &fn->insts.data[fn->blocks.data[b].insts.data[j]];
            PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
            if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) &&
                ins->results[0] == PIR_INVALID_ID && ins->unwind_lpad_id == 0u &&
                ins->operand_count == 4u) {
                blk_has = true;
                break;
            }
        }
        if (!blk_has) {
            if (dom_written) {
                for (uint32_t j = 0u; j < ninst; ++j) {
                    const PirInst *ins = &fn->insts.data[fn->blocks.data[b].insts.data[j]];
                    if (ins->op == PIR_OP_STORE && ins->operand_count == 2u &&
                        ins->operands[0].kind != PIR_OPER_UNDEF &&
                        ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                        int32_t ai = val_alloc[ins->operands[1].u.val];
                        if (ai >= 0) {
                            uint32_t sz = sroa_type_bytes(ins->ty, ptr_bytes);
                            sroa_bs_set_range(&written[ai], val_off[ins->operands[1].u.val], (uint64_t)sz);
                        }
                    }
                }
                memcpy(&dom_written[(size_t)b * (size_t)nallocas], written,
                       nallocas * sizeof(SroaBitset));
            }
            continue;
        }

        for (int rep = 0; rep < 8; ++rep) {
            bool rep_changed = false;
            ninst = fn->blocks.data[b].insts.len;
            if (b == 0u) {
                memset(written, 0, nallocas * sizeof(SroaBitset));
            } else if (dom_written && mdom.idom[b] < nblks) {
                const SroaBitset *pw = &dom_written[(size_t)mdom.idom[b] * (size_t)nallocas];
                for (uint32_t ai = 0u; ai < nallocas; ++ai) {
                    written[ai] = has_undef_st[ai] ? entry_written[ai] : pw[ai];
                }
            } else {
                memcpy(written, entry_written, nallocas * sizeof(SroaBitset));
            }
            PirInstIdVec out = {NULL, 0u, 0u};
            for (uint32_t j = 0u; j < ninst; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst copy = fn->insts.data[iid];

                if (copy.op == PIR_OP_STORE && copy.operand_count == 2u &&
                    copy.operands[1].kind == PIR_OPER_VAL && copy.operands[1].u.val < nvals) {
                    int32_t ai = val_alloc[copy.operands[1].u.val];
                    if (ai >= 0) {
                        uint32_t sz = sroa_type_bytes(copy.ty, ptr_bytes);
                        if (copy.operands[0].kind != PIR_OPER_UNDEF) {
                            sroa_bs_set_range(&written[ai], val_off[copy.operands[1].u.val], (uint64_t)sz);
                        } else {
                            sroa_bs_clear_range(&written[ai], val_off[copy.operands[1].u.val], (uint64_t)sz);
                        }
                    }
                }

                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, &copy);
                uint64_t nbytes = 0u;
                if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) &&
                    copy.results[0] == PIR_INVALID_ID && copy.unwind_lpad_id == 0u &&
                    copy.operand_count == 4u &&
                    copy.operands[1].kind == PIR_OPER_VAL && copy.operands[1].u.val < nvals &&
                    copy.operands[2].kind == PIR_OPER_VAL && copy.operands[2].u.val < nvals &&
                    fn->values.data[copy.operands[1].u.val].type.addrspace == 0u &&
                    fn->values.data[copy.operands[2].u.val].type.addrspace == 0u &&
                    pir_op_const_int(fn, copy.operands[3], &nbytes) &&
                    nbytes >= 1u && nbytes <= max_copy_bytes) {
                    int32_t da = val_alloc[copy.operands[1].u.val];
                    int32_t sa = val_alloc[copy.operands[2].u.val];
                    if (da >= 0 || sa >= 0) {
                        int64_t dst_off = (da >= 0) ? val_off[copy.operands[1].u.val] : 0;
                        int64_t src_off = (sa >= 0) ? val_off[copy.operands[2].u.val] : 0;
                        bool bounds_ok = true;
                        if (da >= 0 && (dst_off < 0 || (uint64_t)dst_off > alloc_size[da] ||
                                        nbytes > alloc_size[da] - (uint64_t)dst_off)) {
                            bounds_ok = false;
                        }
                        if (sa >= 0 && (src_off < 0 || (uint64_t)src_off > alloc_size[sa] ||
                                        nbytes > alloc_size[sa] - (uint64_t)src_off)) {
                            bounds_ok = false;
                        }
                        if (bounds_ok) {
                            uint64_t full_mask = (nbytes == 64u)
                                                 ? UINT64_MAX
                                                 : ((UINT64_C(1) << nbytes) - UINT64_C(1));
                            uint64_t need_mask = full_mask;
                            bool     safe_no_pad = false;
                            bool     drop_dead_copy = false;

                            if (da >= 0 && !alloc_escaped[da] && !has_ext_read[da] && da != sa) {
                                /* Non-escaping destination with no external bulk reads:
                                 * copy ONLY provably live bytes (ignoring unread padding). */
                                need_mask = sroa_bs_slice_mask(&live_reads[da], dst_off, nbytes);
                                if (need_mask == 0u) {
                                    if (sa >= 0) drop_dead_copy = true;
                                } else {
                                    safe_no_pad = true;
                                }
                            } else if (da >= 0 && !alloc_escaped[da] &&
                                       !has_noncopy_ext_read[da] && sa < 0) {
                                /* Non-escaping local struct copied in from external memory
                                 * and only read externally via small constant-size copies. */
                                if (passthrough_ok[da] && dst_off == 0 && nbytes == alloc_size[da]) {
                                    need_mask = sroa_bs_slice_mask(&live_reads[da], 0, nbytes) |
                                                sroa_bs_slice_mask(&direct_writes[da], 0, nbytes);
                                }
                                if (need_mask != 0u) {
                                    safe_no_pad = true;
                                }
                            } else {
                                if (sa >= 0 && da < 0 && passthrough_ok[sa] &&
                                    src_off == 0 && nbytes == alloc_size[sa]) {
                                    need_mask = sroa_bs_slice_mask(&direct_writes[sa], 0, nbytes);
                                    if (need_mask != 0u &&
                                        (sroa_bs_slice_mask(&written[sa], src_off, nbytes) & need_mask) == need_mask) {
                                        safe_no_pad = true;
                                    }
                                } else if (sa >= 0 && sroa_bs_all_set(&written[sa], src_off, nbytes)) {
                                    safe_no_pad = true;
                                }
                                if (!safe_no_pad && da >= 0) {
                                    SroaBitset rbs;
                                    memset(&rbs, 0, sizeof(rbs));
                                    for (uint32_t k = j + 1u;
                                         k < ninst && !sroa_bs_all_set(&rbs, dst_off, nbytes);
                                         ++k) {
                                        const PirInst *ni = &fn->insts.data[fn->blocks.data[b].insts.data[k]];
                                        if (ni->op == PIR_OP_LOAD && (ni->flags & PIR_FLAG_VOLATILE) == 0u &&
                                            ni->operand_count >= 1u &&
                                            ni->operands[0].kind == PIR_OPER_VAL &&
                                            ni->operands[0].u.val < nvals &&
                                            val_alloc[ni->operands[0].u.val] == da) {
                                            uint32_t sz = sroa_type_bytes(ni->ty, ptr_bytes);
                                            sroa_bs_set_range(&rbs, val_off[ni->operands[0].u.val], (uint64_t)sz);
                                        } else if (ni->op == PIR_OP_LOAD &&
                                                   (ni->flags & PIR_FLAG_VOLATILE) == 0u &&
                                                   ni->operand_count >= 1u &&
                                                   ni->operands[0].kind == PIR_OPER_VAL &&
                                                   ni->operands[0].u.val < nvals &&
                                                   val_alloc[ni->operands[0].u.val] >= 0) {
                                            /* Non-volatile load from another local alloca cannot fault or mutate da. */
                                        } else if (ni->op == PIR_OP_STORE &&
                                                   (ni->flags & PIR_FLAG_VOLATILE) == 0u &&
                                                   ni->operand_count == 2u &&
                                                   ni->operands[1].kind == PIR_OPER_VAL &&
                                                   ni->operands[1].u.val < nvals &&
                                                   val_alloc[ni->operands[1].u.val] >= 0 &&
                                                   val_alloc[ni->operands[1].u.val] != da) {
                                            /* Non-volatile store to another local alloca cannot overwrite da or fault. */
                                        } else if ((pir_inst_effects(mod, fn, ni) &
                                                    (PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM)) != 0u) {
                                            break;
                                        }
                                    }
                                    if (sroa_bs_all_set(&rbs, dst_off, nbytes)) {
                                        safe_no_pad = true;
                                    }
                                }
                            }

                            if (drop_dead_copy) {
                                rep_changed  = true;
                                any_expanded = true;
                                continue;
                            }

                            if (safe_no_pad && need_mask != 0u) {
                                uint32_t dal = sroa_ptr_proven_align(mod, fn, copy.operands[1], 0);
                                uint32_t sal = sroa_ptr_proven_align(mod, fn, copy.operands[2], 0);
                                SroaCopyChunk chunks[16];
                                uint32_t nchunks = 0u;
                                bool sa_no_ptr = (sa >= 0 && !alloc_may_hold_ptr[sa]);
                                bool da_no_ptr_rd = (da >= 0 && !has_ext_read[da] && !alloc_reads_ptr[da]);
                                bool local_nonesc = (da < 0 || !alloc_escaped[da]) &&
                                                    (sa < 0 || !alloc_escaped[sa]);
                                if (sroa_plan_memcpy_chunks(mod, fn, iid, val_alloc, val_off,
                                                            nvals, ptr_bytes, target,
                                                            da, dst_off, sa, src_off,
                                                            nbytes, need_mask, sal, dal,
                                                            sa_no_ptr, da_no_ptr_rd, local_nonesc,
                                                            chunks, &nchunks)) {
                                    rep_changed  = true;
                                    any_expanded = true;
                                    PirOperand dst_op = copy.operands[1];
                                    PirOperand src_op = copy.operands[2];
                                    pir_op_strip_call_meta(&dst_op);
                                    pir_op_strip_call_meta(&src_op);
                                    PirValueId vals[16];
                                    uint32_t sline = copy.src_line, sloc = copy.loc_idx;

                                    for (uint32_t k = 0u; k < nchunks; ++k) {
                                        uint32_t coff = chunks[k].off;
                                        uint32_t csz  = chunks[k].sz;
                                        PirType  cty  = chunks[k].ty;
                                        uint32_t ral  = sroa_lowbit_align((uint64_t)coff);
                                        uint32_t l_al = (sal < ral) ? sal : ral;
                                        if (l_al > csz) l_al = csz;
                                        if (l_al == 0u) l_al = 1u;

                                        PirOperand sp = src_op;
                                        if (coff > 0u) {
                                            PirValueId pv = pir_fn_new_val(mod, fn, "mcp_s", ptr_ty, b, PIR_INVALID_ID, 0u);
                                            PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, sline, sloc);
                                            pa.operand_count = 2u;
                                            pa.operands      = pir_alloc_ops(mod, 2u);
                                            pa.operands[0]   = src_op;
                                            pa.operands[1]   = pir_op_imm_i((uint64_t)coff, false, idx_ty);
                                            pa.results[0]    = pv;
                                            pir_fn_append_inst(fn, &out, pa);
                                            sp = pir_op_val(pv, ptr_ty);
                                        }
                                        PirValueId lv = pir_fn_new_val(mod, fn, "mcp_v", cty, b, PIR_INVALID_ID, 0u);
                                        PirInst ld = pir_make_inst(PIR_OP_LOAD, cty, sline, sloc);
                                        ld.align         = l_al;
                                        ld.operand_count = 1u;
                                        ld.operands      = pir_alloc_ops(mod, 1u);
                                        ld.operands[0]   = sp;
                                        ld.results[0]    = lv;
                                        pir_fn_append_inst(fn, &out, ld);
                                        vals[k] = lv;
                                    }
                                    for (uint32_t k = 0u; k < nchunks; ++k) {
                                        uint32_t coff = chunks[k].off;
                                        uint32_t csz  = chunks[k].sz;
                                        PirType  cty  = chunks[k].ty;
                                        uint32_t ral  = sroa_lowbit_align((uint64_t)coff);
                                        uint32_t s_al = (dal < ral) ? dal : ral;
                                        if (s_al > csz) s_al = csz;
                                        if (s_al == 0u) s_al = 1u;

                                        PirOperand dp = dst_op;
                                        if (coff > 0u) {
                                            PirValueId pv = pir_fn_new_val(mod, fn, "mcp_d", ptr_ty, b, PIR_INVALID_ID, 0u);
                                            PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, sline, sloc);
                                            pa.operand_count = 2u;
                                            pa.operands      = pir_alloc_ops(mod, 2u);
                                            pa.operands[0]   = dst_op;
                                            pa.operands[1]   = pir_op_imm_i((uint64_t)coff, false, idx_ty);
                                            pa.results[0]    = pv;
                                            pir_fn_append_inst(fn, &out, pa);
                                            dp = pir_op_val(pv, ptr_ty);
                                        }
                                        PirInst st = pir_make_inst(PIR_OP_STORE, cty, sline, sloc);
                                        st.align         = s_al;
                                        st.operand_count = 2u;
                                        st.operands      = pir_alloc_ops(mod, 2u);
                                        st.operands[0]   = pir_op_val(vals[k], cty);
                                        st.operands[1]   = dp;
                                        pir_fn_append_inst(fn, &out, st);
                                    }
                                    if (da >= 0) {
                                        sroa_bs_set_mask(&written[da], dst_off, need_mask, nbytes);
                                    }
                                    continue;
                                }
                            }
                        }
                    }
                }
                PIR_VEC_PUSH(&out, iid);
            }
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
            fn->blocks.data[b].insts = out;
            if (!rep_changed) break;
            /* Grow val_alloc/val_off for newly created ptr_add values before next pass. */
            if (fn->values.len > nvals) {
                uint32_t new_n = fn->values.len;
                int32_t *na = (int32_t *)realloc(val_alloc, new_n * sizeof(int32_t));
                int64_t *no = (int64_t *)realloc(val_off, new_n * sizeof(int64_t));
                if (!na || !no) abort();
                val_alloc = na;
                val_off   = no;
                for (uint32_t v = nvals; v < new_n; ++v) {
                    val_alloc[v] = -1;
                    val_off[v]   = 0;
                }
                nvals = new_n;
                for (uint32_t j = 0u; j < fn->blocks.data[b].insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[fn->blocks.data[b].insts.data[j]];
                    if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
                        ins->results[0] < nvals && val_alloc[ins->results[0]] < 0 &&
                        ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[0].u.val < nvals &&
                        val_alloc[ins->operands[0].u.val] >= 0) {
                        int64_t delta = 0;
                        if (pir_op_const_i64(fn, ins->operands[1], &delta)) {
                            int64_t bo = val_off[ins->operands[0].u.val];
                            if (!((delta > 0 && bo > INT64_MAX - delta) ||
                                  (delta < 0 && bo < INT64_MIN - delta))) {
                                val_alloc[ins->results[0]] = val_alloc[ins->operands[0].u.val];
                                val_off[ins->results[0]]   = bo + delta;
                            }
                        }
                    }
                }
            }
        }
        if (b == 0u) {
            for (uint32_t ai = 0u; ai < nallocas; ++ai) {
                if (!has_undef_st[ai]) {
                    entry_written[ai] = written[ai];
                }
            }
        }
        if (dom_written) {
            memcpy(&dom_written[(size_t)b * (size_t)nallocas], written,
                   nallocas * sizeof(SroaBitset));
        }
    }
    free(dom_written);
    free(has_undef_st);
    pir_dom_destroy(&mdom);
    pir_cfg_destroy(&mcfg);
    free(entry_written);
    free(written);
    free(passthrough_ok);
    free(copyin_src);
    free(copyin_blk);
    free(copyin_idx);
    free(copyin_iid);
    free(copyout_cnt);
    free(copyin_cnt);
    free(direct_writes);
    free(live_reads);
    free(has_memset_wr);
    free(alloc_reads_ptr);
    free(alloc_may_hold_ptr);
    free(has_noncopy_ext_read);
    free(has_ext_read);
    free(alloc_escaped);
    free(alloc_size);
    free(val_off);
    free(val_alloc);
    return any_expanded;
}

/* Compute blocks reachable from the abnormal (non-zero) return edge of any
 * returns_twice call (setjmp / __pir_setjmp for lowered invoke).
 * Any alloca that is neither loaded nor stored in abn_blk[b] (nor after the first
 * returns_twice call within its own block) cannot be observed after a longjmp/unwind,
 * so it is completely sound to SROA/promote to SSA. */
static void compute_rt_abn_blocks(const PirModule *mod, const PirFunction *fn,
                                  const PirCfg *cfg, bool *abn_blk,
                                  bool *rt_blk, uint32_t *rt_first_inst) {
    uint32_t nb = fn->blocks.len;
    uint32_t nv = fn->values.len;
    memset(abn_blk, 0, nb * sizeof(bool));
    memset(rt_blk,  0, nb * sizeof(bool));
    for (uint32_t b = 0u; b < nb; ++b) rt_first_inst[b] = UINT32_MAX;

    uint32_t *use_cnt = (uint32_t *)calloc(nv > 0u ? nv : 1u, sizeof(uint32_t));
    PirBlockId *wl = (PirBlockId *)malloc((nb > 0u ? nb : 1u) * sizeof(PirBlockId));
    if (!use_cnt || !wl) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        if (!cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < nv) {
                    use_cnt[ins->operands[k].u.val]++;
                }
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val < nv) {
                        use_cnt[bt->args[k].u.val]++;
                    }
                }
            }
        }
    }

    uint32_t wl_head = 0u, wl_tail = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (!cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        uint32_t rt_count = 0u;
        PirValueId rt_rv = PIR_INVALID_ID;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_call_is_returns_twice(mod, ins)) {
                rt_blk[b] = true;
                if (j < rt_first_inst[b]) rt_first_inst[b] = j;
                rt_rv = ins->results[0];
                rt_count++;
            }
        }
        if (!rt_blk[b]) continue;

        /* Narrow the abnormal entry when b has a single returns_twice call whose
         * return value is solely tested by `cmp_ne/eq(rv, 0)` feeding `br`. */
        PirBlockId only_abn = PIR_INVALID_ID;
        if (rt_count == 1u && rt_rv != PIR_INVALID_ID && rt_rv < nv && use_cnt[rt_rv] == 1u &&
            blk->insts.len > 0u) {
            const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            if (term->op == PIR_OP_BR && term->operand_count >= 1u &&
                term->operands[0].kind == PIR_OPER_VAL && term->operands[0].u.val < nv) {
                PirInstId cid = fn->values.data[term->operands[0].u.val].def_inst;
                if (cid != PIR_INVALID_ID && fn->values.data[term->operands[0].u.val].def_block == b) {
                    const PirInst *ci = &fn->insts.data[cid];
                    if ((ci->op == PIR_OP_CMP_NE || ci->op == PIR_OP_CMP_EQ) &&
                        ci->operand_count == 2u) {
                        uint64_t zc = 1u;
                        bool match =
                            (ci->operands[0].kind == PIR_OPER_VAL && ci->operands[0].u.val == rt_rv &&
                             pir_op_const_int(fn, ci->operands[1], &zc) && zc == 0u) ||
                            (ci->operands[1].kind == PIR_OPER_VAL && ci->operands[1].u.val == rt_rv &&
                             pir_op_const_int(fn, ci->operands[0], &zc) && zc == 0u);
                        if (match) {
                            only_abn = (ci->op == PIR_OP_CMP_NE)
                                ? term->targets[0].target
                                : term->targets[1].target;
                        }
                    }
                }
            }
        }

        if (only_abn != PIR_INVALID_ID && only_abn < nb) {
            if (!abn_blk[only_abn]) {
                abn_blk[only_abn] = true;
                wl[wl_tail++] = only_abn;
            }
        } else {
            for (uint32_t si = 0u; si < cfg->succs[b].len; ++si) {
                PirBlockId sb = cfg->succs[b].data[si];
                if (sb < nb && !abn_blk[sb]) {
                    abn_blk[sb] = true;
                    wl[wl_tail++] = sb;
                }
            }
        }
    }

    while (wl_head < wl_tail) {
        PirBlockId cur = wl[wl_head++];
        for (uint32_t si = 0u; si < cfg->succs[cur].len; ++si) {
            PirBlockId sb = cfg->succs[cur].data[si];
            if (sb < nb && !abn_blk[sb]) {
                abn_blk[sb] = true;
                wl[wl_tail++] = sb;
            }
        }
    }

    free(wl);
    free(use_cnt);
}

/* Choose a legal LIR vector packing plan for an 8B or 16B vector access over split
 * scalar/pointer slices. Prefers native FP vector packing when all lane slices match
 * the FP element type on hardware-FP targets, avoiding GP<->FP transfers. */
static void sroa_choose_vec_pack_plan(const SroaCand *sc, int64_t off, uint32_t vsz,
                                      PirType orig_ty, const PirTargetSpec *target,
                                      PirType *pack_vty_out, PirType *lane_ty_out,
                                      uint32_t *nlanes_out, uint32_t *lane_sz_out) {
    bool hw_fp  = (target && target->caps.has_hw_fp);
    bool hw_f64 = (target && target->caps.has_hw_fp && target->caps.has_hw_f64);
    if (vsz == 16u) {
        if (hw_f64) {
            bool all_f64 = true;
            for (uint32_t l = 0u; l < 2u; ++l) {
                int64_t loff = off + (int64_t)(l * 8u);
                bool found = false;
                for (uint32_t k = 0u; k < sc->nslices; ++k) {
                    if (sc->slices[k].offset == loff && sc->slices[k].size == 8u &&
                        sc->slices[k].ty.kind == PIR_TYPE_SCALAR &&
                        sc->slices[k].ty.u.scalar == PIR_SCALAR_F64) {
                        found = true;
                        break;
                    }
                }
                if (!found) { all_f64 = false; break; }
            }
            if (all_f64) {
                *pack_vty_out = pir_type_vec(PIR_VEC_V2F64);
                *lane_ty_out  = pir_type_scalar(PIR_SCALAR_F64);
                *nlanes_out   = 2u;
                *lane_sz_out  = 8u;
                return;
            }
        }
        if (hw_fp && orig_ty.kind == PIR_TYPE_VECTOR && orig_ty.u.vec == PIR_VEC_V4F32) {
            bool all_f32 = true;
            for (uint32_t l = 0u; l < 4u; ++l) {
                int64_t loff = off + (int64_t)(l * 4u);
                bool found = false;
                for (uint32_t k = 0u; k < sc->nslices; ++k) {
                    if (sc->slices[k].offset == loff && sc->slices[k].size == 4u &&
                        sc->slices[k].ty.kind == PIR_TYPE_SCALAR &&
                        sc->slices[k].ty.u.scalar == PIR_SCALAR_F32) {
                        found = true;
                        break;
                    }
                }
                if (!found) { all_f32 = false; break; }
            }
            if (all_f32) {
                *pack_vty_out = pir_type_vec(PIR_VEC_V4F32);
                *lane_ty_out  = pir_type_scalar(PIR_SCALAR_F32);
                *nlanes_out   = 4u;
                *lane_sz_out  = 4u;
                return;
            }
        }
        *pack_vty_out = pir_type_vec(PIR_VEC_V2I64);
        *lane_ty_out  = pir_type_scalar(PIR_SCALAR_I64);
        *nlanes_out   = 2u;
        *lane_sz_out  = 8u;
        return;
    }

    if (hw_fp && orig_ty.kind == PIR_TYPE_VECTOR && orig_ty.u.vec == PIR_VEC_V2F32) {
        bool all_f32 = true;
        for (uint32_t l = 0u; l < 2u; ++l) {
            int64_t loff = off + (int64_t)(l * 4u);
            bool found = false;
            for (uint32_t k = 0u; k < sc->nslices; ++k) {
                if (sc->slices[k].offset == loff && sc->slices[k].size == 4u &&
                    sc->slices[k].ty.kind == PIR_TYPE_SCALAR &&
                    sc->slices[k].ty.u.scalar == PIR_SCALAR_F32) {
                    found = true;
                    break;
                }
            }
            if (!found) { all_f32 = false; break; }
        }
        if (all_f32) {
            *pack_vty_out = pir_type_vec(PIR_VEC_V2F32);
            *lane_ty_out  = pir_type_scalar(PIR_SCALAR_F32);
            *nlanes_out   = 2u;
            *lane_sz_out  = 4u;
            return;
        }
    }
    *pack_vty_out = pir_type_vec(PIR_VEC_V2I32);
    *lane_ty_out  = pir_type_scalar(PIR_SCALAR_I32);
    *nlanes_out   = 2u;
    *lane_sz_out  = 4u;
}

static void sroa_emit_wide_vec_load(PirModule *mod, PirFunction *fn, PirBlockId b,
                                    PirInstIdVec *out, const SroaCand *sc,
                                    int64_t off, uint32_t lsz, PirType orig_ty,
                                    PirInstId iid, uint32_t sline, uint32_t sloc,
                                    const PirTargetSpec *target) {
    PirType  ptr_ty   = pir_type_scalar(PIR_SCALAR_PTR);
    PirType  pack_vty = orig_ty;
    PirType  lane_ty  = pir_type_scalar(PIR_SCALAR_I64);
    uint32_t nlanes   = 2u;
    uint32_t lane_sz  = 8u;
    sroa_choose_vec_pack_plan(sc, off, lsz, orig_ty, target,
                              &pack_vty, &lane_ty, &nlanes, &lane_sz);
    bool is_be = (target && target->is_big_endian);

    PirValueId lane_vals[4] = {
        PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID, PIR_INVALID_ID
    };
    for (uint32_t l = 0u; l < nlanes; ++l) {
        int64_t loff = off + (int64_t)(l * lane_sz);
        uint32_t exact_k = sc->nslices;
        for (uint32_t k = 0u; k < sc->nslices; ++k) {
            if (sc->slices[k].offset == loff && sc->slices[k].size == lane_sz) {
                exact_k = k;
                break;
            }
        }
        if (exact_k < sc->nslices) {
            const SroaSlice *sl = &sc->slices[exact_k];
            PirValueId lv = pir_fn_new_val(mod, fn, "sroa_vl", sl->ty, b, PIR_INVALID_ID, 0u);
            PirInst ld = pir_make_inst(PIR_OP_LOAD, sl->ty, sline, sloc);
            ld.align         = sl->max_align;
            ld.operand_count = 1u;
            ld.operands      = pir_alloc_ops(mod, 1u);
            ld.operands[0]   = pir_op_val(sl->new_alloca_val, ptr_ty);
            ld.results[0]    = lv;
            pir_fn_append_inst(fn, out, ld);

            PirValueId lane_v = lv;
            if (!pir_type_eq(sl->ty, lane_ty)) {
                lane_v = sroa_emit_bitcast_op(mod, fn, b, out, lane_ty,
                                              pir_op_val(lv, sl->ty),
                                              "sroa_vb", sline, sloc);
            }
            lane_vals[l] = lane_v;
        } else {
            PirValueId acc = PIR_INVALID_ID;
            for (uint32_t k = 0u; k < sc->nslices; ++k) {
                const SroaSlice *sl = &sc->slices[k];
                if (sl->offset < loff ||
                    sl->offset + (int64_t)sl->size > loff + (int64_t)lane_sz) {
                    continue;
                }
                uint32_t rel    = (uint32_t)(sl->offset - loff);
                uint32_t bit_sh = is_be ? ((lane_sz - rel - sl->size) * 8u) : (rel * 8u);
                PirValueId lv   = pir_fn_new_val(mod, fn, "sroa_vl", sl->ty, b, PIR_INVALID_ID, 0u);
                PirInst ld      = pir_make_inst(PIR_OP_LOAD, sl->ty, sline, sloc);
                ld.align         = sl->max_align;
                ld.operand_count = 1u;
                ld.operands      = pir_alloc_ops(mod, 1u);
                ld.operands[0]   = pir_op_val(sl->new_alloca_val, ptr_ty);
                ld.results[0]    = lv;
                pir_fn_append_inst(fn, out, ld);

                PirType ity   = sroa_int_type_for_bytes(sl->size);
                PirValueId iv = lv;
                if (!pir_type_eq(sl->ty, ity)) {
                    iv = sroa_emit_bitcast_op(mod, fn, b, out, ity,
                                              pir_op_val(lv, sl->ty),
                                              "sroa_vb", sline, sloc);
                }
                PirValueId zv = pir_fn_new_val(mod, fn, "sroa_vz", lane_ty, b, PIR_INVALID_ID, 0u);
                PirInst ze = pir_make_inst(PIR_OP_ZEXT, lane_ty, sline, sloc);
                ze.operand_count = 1u;
                ze.operands      = pir_alloc_ops(mod, 1u);
                ze.operands[0]   = pir_op_val(iv, ity);
                ze.results[0]    = zv;
                pir_fn_append_inst(fn, out, ze);

                PirValueId part = zv;
                if (bit_sh > 0u) {
                    part = pir_fn_new_val(mod, fn, "sroa_vh", lane_ty, b, PIR_INVALID_ID, 0u);
                    PirInst sh = pir_make_inst(PIR_OP_SHL, lane_ty, sline, sloc);
                    sh.flags         = PIR_FLAG_NONE;
                    sh.operand_count = 2u;
                    sh.operands      = pir_alloc_ops(mod, 2u);
                    sh.operands[0]   = pir_op_val(zv, lane_ty);
                    sh.operands[1]   = pir_op_imm_i((uint64_t)bit_sh, false, lane_ty);
                    sh.results[0]    = part;
                    pir_fn_append_inst(fn, out, sh);
                }
                if (acc == PIR_INVALID_ID) {
                    acc = part;
                } else {
                    PirValueId na = pir_fn_new_val(mod, fn, "sroa_vo", lane_ty, b, PIR_INVALID_ID, 0u);
                    PirInst oi = pir_make_inst(PIR_OP_OR, lane_ty, sline, sloc);
                    oi.operand_count = 2u;
                    oi.operands      = pir_alloc_ops(mod, 2u);
                    oi.operands[0]   = pir_op_val(acc, lane_ty);
                    oi.operands[1]   = pir_op_val(part, lane_ty);
                    oi.results[0]    = na;
                    pir_fn_append_inst(fn, out, oi);
                    acc = na;
                }
            }
            if (acc == PIR_INVALID_ID) {
                PirOperand zop = pir_type_is_float(lane_ty)
                    ? pir_op_imm_f(0u, lane_ty)
                    : pir_op_imm_i(0u, false, lane_ty);
                acc = pir_emit_materialize_op(mod, fn, b, out, PIR_INVALID_ID,
                                              "sroa_vz0", lane_ty, zop, sline, sloc);
            }
            lane_vals[l] = acc;
        }
    }

    PirValueId cur_v = pir_fn_new_val(mod, fn, "sroa_vp", pack_vty, b, PIR_INVALID_ID, 0u);
    PirInst sp = pir_make_inst(PIR_OP_SPLAT, pack_vty, sline, sloc);
    sp.operand_count = 1u;
    sp.operands      = pir_alloc_ops(mod, 1u);
    sp.operands[0]   = pir_op_val(lane_vals[0], lane_ty);
    sp.results[0]    = cur_v;
    pir_fn_append_inst(fn, out, sp);

    for (uint32_t l = 1u; l < nlanes; ++l) {
        PirValueId nv = pir_fn_new_val(mod, fn, "sroa_vi", pack_vty, b, PIR_INVALID_ID, 0u);
        PirInst ins_v = pir_make_inst(PIR_OP_INSERT, pack_vty, sline, sloc);
        ins_v.imm_u64       = (uint64_t)l;
        ins_v.operand_count = 2u;
        ins_v.operands      = pir_alloc_ops(mod, 2u);
        ins_v.operands[0]   = pir_op_val(cur_v, pack_vty);
        ins_v.operands[1]   = pir_op_val(lane_vals[l], lane_ty);
        ins_v.results[0]    = nv;
        pir_fn_append_inst(fn, out, ins_v);
        cur_v = nv;
    }

    PirInst *orig_ins = &fn->insts.data[iid];
    orig_ins->op            = pir_type_eq(orig_ty, pack_vty) ? PIR_OP_COPY : PIR_OP_BITCAST;
    orig_ins->flags         = PIR_FLAG_NONE;
    orig_ins->align         = 0u;
    orig_ins->operands[0]   = pir_op_val(cur_v, pack_vty);
    orig_ins->operand_count = 1u;
}

static void sroa_emit_wide_vec_store(PirModule *mod, PirFunction *fn, PirBlockId b,
                                     PirInstIdVec *out, const SroaCand *sc,
                                     int64_t off, uint32_t ssz, PirType orig_ty,
                                     PirOperand orig_val, uint32_t sline, uint32_t sloc,
                                     const PirTargetSpec *target) {
    PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
    if (orig_val.kind == PIR_OPER_UNDEF) {
        for (uint32_t k = 0u; k < sc->nslices; ++k) {
            const SroaSlice *sl = &sc->slices[k];
            if (sl->offset < off ||
                sl->offset + (int64_t)sl->size > off + (int64_t)ssz) {
                continue;
            }
            PirOperand uo;
            memset(&uo, 0, sizeof(uo));
            uo.kind = PIR_OPER_UNDEF;
            uo.type = sl->ty;
            PirInst st = pir_make_inst(PIR_OP_STORE, sl->ty, sline, sloc);
            st.align         = sl->max_align;
            st.operand_count = 2u;
            st.operands      = pir_alloc_ops(mod, 2u);
            st.operands[0]   = uo;
            st.operands[1]   = pir_op_val(sl->new_alloca_val, ptr_ty);
            pir_fn_append_inst(fn, out, st);
        }
        return;
    }
    if (sroa_op_is_const_zero_vec(fn, orig_val)) {
        for (uint32_t k = 0u; k < sc->nslices; ++k) {
            const SroaSlice *sl = &sc->slices[k];
            if (sl->offset < off ||
                sl->offset + (int64_t)sl->size > off + (int64_t)ssz) {
                continue;
            }
            PirType ety = (sl->ty.kind == PIR_TYPE_VECTOR)
                ? pir_type_scalar(pir_vec_elem_scalar(sl->ty.u.vec)) : sl->ty;
            PirOperand zop = pir_type_is_float(ety)
                ? pir_op_imm_f(0u, ety)
                : pir_op_imm_i(0u, false, ety);
            PirValueId zv = pir_emit_materialize_op(mod, fn, b, out, PIR_INVALID_ID,
                                                    "sroa_vz", sl->ty, zop, sline, sloc);
            PirInst st = pir_make_inst(PIR_OP_STORE, sl->ty, sline, sloc);
            st.align         = sl->max_align;
            st.operand_count = 2u;
            st.operands      = pir_alloc_ops(mod, 2u);
            st.operands[0]   = pir_op_val(zv, sl->ty);
            st.operands[1]   = pir_op_val(sl->new_alloca_val, ptr_ty);
            pir_fn_append_inst(fn, out, st);
        }
        return;
    }

    PirValueId src_v = PIR_INVALID_ID;
    if (orig_val.kind == PIR_OPER_VAL) {
        src_v = orig_val.u.val;
    } else {
        PirOperand mop = orig_val;
        mop.type = pir_type_scalar(pir_vec_elem_scalar(orig_ty.u.vec));
        src_v = pir_emit_materialize_op(mod, fn, b, out, PIR_INVALID_ID,
                                        "sroa_vm", orig_ty, mop, sline, sloc);
    }

    PirType  pack_vty = orig_ty;
    PirType  lane_ty  = pir_type_scalar(PIR_SCALAR_I64);
    uint32_t nlanes   = 2u;
    uint32_t lane_sz  = 8u;
    sroa_choose_vec_pack_plan(sc, off, ssz, orig_ty, target,
                              &pack_vty, &lane_ty, &nlanes, &lane_sz);
    bool is_be = (target && target->is_big_endian);

    PirValueId pv = src_v;
    if (!pir_type_eq(orig_ty, pack_vty)) {
        pv = sroa_emit_bitcast_op(mod, fn, b, out, pack_vty,
                                  pir_op_val(src_v, orig_ty),
                                  "sroa_vbc", sline, sloc);
    }

    for (uint32_t l = 0u; l < nlanes; ++l) {
        int64_t loff = off + (int64_t)(l * lane_sz);
        PirValueId lv = pir_fn_new_val(mod, fn, "sroa_vx", lane_ty, b, PIR_INVALID_ID, 0u);
        PirInst ex = pir_make_inst(PIR_OP_EXTRACT, pack_vty, sline, sloc);
        ex.imm_u64       = (uint64_t)l;
        ex.operand_count = 1u;
        ex.operands      = pir_alloc_ops(mod, 1u);
        ex.operands[0]   = pir_op_val(pv, pack_vty);
        ex.results[0]    = lv;
        pir_fn_append_inst(fn, out, ex);

        uint32_t exact_k = sc->nslices;
        for (uint32_t k = 0u; k < sc->nslices; ++k) {
            if (sc->slices[k].offset == loff && sc->slices[k].size == lane_sz) {
                exact_k = k;
                break;
            }
        }
        if (exact_k < sc->nslices) {
            const SroaSlice *sl = &sc->slices[exact_k];
            PirValueId sv = lv;
            if (!pir_type_eq(sl->ty, lane_ty)) {
                sv = sroa_emit_bitcast_op(mod, fn, b, out, sl->ty,
                                          pir_op_val(lv, lane_ty),
                                          "sroa_vs", sline, sloc);
            }
            PirInst st = pir_make_inst(PIR_OP_STORE, sl->ty, sline, sloc);
            st.align         = sl->max_align;
            st.operand_count = 2u;
            st.operands      = pir_alloc_ops(mod, 2u);
            st.operands[0]   = pir_op_val(sv, sl->ty);
            st.operands[1]   = pir_op_val(sl->new_alloca_val, ptr_ty);
            pir_fn_append_inst(fn, out, st);
        } else {
            for (uint32_t k = 0u; k < sc->nslices; ++k) {
                const SroaSlice *sl = &sc->slices[k];
                if (sl->offset < loff ||
                    sl->offset + (int64_t)sl->size > loff + (int64_t)lane_sz) {
                    continue;
                }
                uint32_t rel    = (uint32_t)(sl->offset - loff);
                uint32_t bit_sh = is_be ? ((lane_sz - rel - sl->size) * 8u) : (rel * 8u);
                PirOperand cur_op = pir_op_val(lv, lane_ty);
                if (bit_sh > 0u) {
                    PirValueId rv = pir_fn_new_val(mod, fn, "sroa_vr", lane_ty, b, PIR_INVALID_ID, 0u);
                    PirInst sh = pir_make_inst(PIR_OP_SHR, lane_ty, sline, sloc);
                    sh.flags         = PIR_FLAG_NONE;
                    sh.operand_count = 2u;
                    sh.operands      = pir_alloc_ops(mod, 2u);
                    sh.operands[0]   = cur_op;
                    sh.operands[1]   = pir_op_imm_i((uint64_t)bit_sh, false, lane_ty);
                    sh.results[0]    = rv;
                    pir_fn_append_inst(fn, out, sh);
                    cur_op = pir_op_val(rv, lane_ty);
                }
                PirType ity = sroa_int_type_for_bytes(sl->size);
                PirValueId tv = pir_fn_new_val(mod, fn, "sroa_vt", ity, b, PIR_INVALID_ID, 0u);
                PirInst tr = pir_make_inst(PIR_OP_TRUNC, ity, sline, sloc);
                tr.operand_count = 1u;
                tr.operands      = pir_alloc_ops(mod, 1u);
                tr.operands[0]   = cur_op;
                tr.results[0]    = tv;
                pir_fn_append_inst(fn, out, tr);

                PirValueId store_v = tv;
                if (!pir_type_eq(sl->ty, ity)) {
                    store_v = sroa_emit_bitcast_op(mod, fn, b, out, sl->ty,
                                                   pir_op_val(tv, ity),
                                                   "sroa_vf", sline, sloc);
                }
                PirInst st = pir_make_inst(PIR_OP_STORE, sl->ty, sline, sloc);
                st.align         = sl->max_align;
                st.operand_count = 2u;
                st.operands      = pir_alloc_ops(mod, 2u);
                st.operands[0]   = pir_op_val(store_v, sl->ty);
                st.operands[1]   = pir_op_val(sl->new_alloca_val, ptr_ty);
                pir_fn_append_inst(fn, out, st);
            }
        }
    }
}

static bool run_sroa_once(PirModule *mod, PirFunction *fn, uint8_t ptr_bytes,
                          const PirTargetSpec *target, bool o3, bool has_rt) {
    uint32_t max_slices = SROA_MAX_SLICES_O2;
    uint64_t max_bytes  = SROA_MAX_ALLOC_BYTES_O2;
    sroa_target_limits(target, o3, &max_slices, &max_bytes);
    uint32_t nvals = fn->values.len;
    if (nvals == 0u || fn->blocks.len == 0u) return false;

    int32_t *val_base     = (int32_t *)malloc(nvals * sizeof(int32_t));
    int32_t *val_dyn_base = (int32_t *)malloc(nvals * sizeof(int32_t));
    int64_t *val_off      = (int64_t *)calloc(nvals, sizeof(int64_t));
    if (!val_base || !val_dyn_base || !val_off) abort();
    for (uint32_t v = 0u; v < nvals; ++v) {
        val_base[v]     = -1;
        val_dyn_base[v] = -1;
    }

    PIR_VEC(SroaCand) cands = {NULL, 0u, 0u};
    const PirBlock *entry = &fn->blocks.data[0];
    for (uint32_t j = 0u; j < entry->insts.len; ++j) {
        PirInstId iid = entry->insts.data[j];
        const PirInst *ins = &fn->insts.data[iid];
        if (ins->op != PIR_OP_ALLOCA_PTR || ins->results[0] == PIR_INVALID_ID ||
            ins->results[0] >= nvals || ins->imm_u64 == 0u ||
            ins->imm_u64 > max_bytes) {
            continue;
        }
        SroaCand sc;
        memset(&sc, 0, sizeof(sc));
        sc.alloca_iid       = iid;
        sc.alloca_val       = ins->results[0];
        sc.alloc_size       = ins->imm_u64;
        sc.src_line         = ins->src_line;
        sc.ok               = true;
        sc.partial_ok       = (sc.alloc_size <= 256u && sc.alloc_size <= SROA_MAX_ALLOC_BYTES);
        sc.all_int_or_fp    = true;
        sc.all_const_stores = true;
        val_base[sc.alloca_val] = (int32_t)cands.len;
        val_off[sc.alloca_val]  = 0;
        PIR_VEC_PUSH(&cands, sc);
    }

    if (cands.len == 0u) {
        free(val_base);
        free(val_dyn_base);
        free(val_off);
        return false;
    }

    uint32_t collect_max_slices = (max_slices < SROA_MAX_SLICES_O2) ? SROA_MAX_SLICES_O2 : max_slices;

    PirCfg scfg;
    pir_cfg_build(&scfg, fn);

    bool     *abn_blk       = NULL;
    bool     *rt_blk        = NULL;
    uint32_t *rt_first_inst = NULL;
    if (has_rt) {
        abn_blk       = (bool *)malloc(fn->blocks.len * sizeof(bool));
        rt_blk        = (bool *)malloc(fn->blocks.len * sizeof(bool));
        rt_first_inst = (uint32_t *)malloc(fn->blocks.len * sizeof(uint32_t));
        if (!abn_blk || !rt_blk || !rt_first_inst) abort();
        compute_rt_abn_blocks(mod, fn, &scfg, abn_blk, rt_blk, rt_first_inst);
    }

    /* Propagate constant-offset ptr_add chains (val_base) and dynamic-offset
     * pointer derivations (val_dyn_base) from candidate allocas in reachable blocks. */
    for (uint32_t pass = 0u; pass < 16u; ++pass) {
        bool changed = false;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            if (!scfg.reachable[b]) continue;
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->results[0] == PIR_INVALID_ID || ins->results[0] >= nvals ||
                    val_base[ins->results[0]] >= 0 || val_dyn_base[ins->results[0]] >= 0) {
                    continue;
                }
                if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                    if (ins->operands[0].kind != PIR_OPER_VAL || ins->operands[0].u.val >= nvals) {
                        continue;
                    }
                    int32_t ci = val_base[ins->operands[0].u.val];
                    if (ci >= 0) {
                        int64_t delta = 0;
                        if (pir_op_const_i64(fn, ins->operands[1], &delta)) {
                            int64_t bo = val_off[ins->operands[0].u.val];
                            if ((delta > 0 && bo > INT64_MAX - delta) ||
                                (delta < 0 && bo < INT64_MIN - delta)) {
                                cands.data[ci].ok         = false;
                                cands.data[ci].partial_ok = false;
                            } else {
                                val_base[ins->results[0]] = ci;
                                val_off[ins->results[0]]  = bo + delta;
                                changed = true;
                            }
                        } else {
                            val_dyn_base[ins->results[0]] = ci;
                            cands.data[ci].has_dyn_ptr    = true;
                            changed = true;
                        }
                    } else {
                        int32_t di = val_dyn_base[ins->operands[0].u.val];
                        if (di >= 0) {
                            val_dyn_base[ins->results[0]] = di;
                            changed = true;
                        }
                    }
                } else if ((ins->op == PIR_OP_COPY && ins->operand_count >= 1u) ||
                           pir_inst_is_ptr_bitcast(ins)) {
                    if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                        int32_t di = val_dyn_base[ins->operands[0].u.val];
                        if (di >= 0) {
                            val_dyn_base[ins->results[0]] = di;
                            changed = true;
                        }
                    }
                }
            }
        }
        if (!changed) break;
    }

    /* Any candidate with dynamic ptr_add uses cannot undergo full SROA; mark ok=false
     * up front so constant-offset accesses take the clean partial-SROA recording path. */
    for (uint32_t ci = 0u; ci < cands.len; ++ci) {
        if (cands.data[ci].has_dyn_ptr) {
            cands.data[ci].ok = false;
        }
    }

    PIR_VEC(SroaBulkOp) bulk_ops = {NULL, 0u, 0u};
    uint32_t nblks_sroa = fn->blocks.len;

    /* Any reference in an unreachable block disqualifies the candidate. */
    for (uint32_t b = 0u; b < nblks_sroa; ++b) {
        if (scfg.reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                sroa_disqualify_ops(bt->args, bt->arg_count, val_base, val_dyn_base, nvals, cands.data);
            }
            sroa_disqualify_ops(ins->operands, ins->operand_count, val_base, val_dyn_base, nvals, cands.data);
        }
    }

    /* Verify all uses of candidate allocas and derived pointers in reachable blocks. */
    for (uint32_t ri = 0u; ri < scfg.rpo_len; ++ri) {
        PirBlockId b = scfg.rpo[ri];
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                sroa_disqualify_ops(bt->args, bt->arg_count, val_base, val_dyn_base, nvals, cands.data);
            }

            if (has_rt && (abn_blk[b] || (rt_blk[b] && j > rt_first_inst[b]))) {
                sroa_disqualify_ops(ins->operands, ins->operand_count,
                                    val_base, val_dyn_base, nvals, cands.data);
                continue;
            }

            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                sroa_disqualify_ops(&ins->operands[1], 1u, val_base, val_dyn_base, nvals, cands.data);
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t ci = val_base[ins->operands[0].u.val];
                    if (ci >= 0) {
                        if (ins->results[0] >= nvals ||
                            (val_base[ins->results[0]] != ci && val_dyn_base[ins->results[0]] != ci)) {
                            cands.data[ci].ok         = false;
                            cands.data[ci].partial_ok = false;
                        } else if (val_base[ins->results[0]] != ci) {
                            cands.data[ci].ok = false;
                        }
                    } else {
                        int32_t di = val_dyn_base[ins->operands[0].u.val];
                        if (di >= 0 && (ins->results[0] >= nvals || val_dyn_base[ins->results[0]] != di)) {
                            cands.data[di].ok         = false;
                            cands.data[di].partial_ok = false;
                        }
                    }
                }
            } else if ((ins->op == PIR_OP_COPY && ins->operand_count >= 1u) ||
                       pir_inst_is_ptr_bitcast(ins)) {
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals &&
                    val_dyn_base[ins->operands[0].u.val] >= 0) {
                    int32_t di = val_dyn_base[ins->operands[0].u.val];
                    if (ins->results[0] >= nvals || val_dyn_base[ins->results[0]] != di) {
                        cands.data[di].ok         = false;
                        cands.data[di].partial_ok = false;
                    }
                } else {
                    sroa_disqualify_ops(ins->operands, ins->operand_count,
                                        val_base, val_dyn_base, nvals, cands.data);
                }
            } else if (ins->op == PIR_OP_LOAD) {
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t ci = val_base[ins->operands[0].u.val];
                    if (ci >= 0) {
                        sroa_record_access(&cands.data[ci], val_off[ins->operands[0].u.val],
                                           ins->ty, ins->flags, ins->align, ptr_bytes,
                                           collect_max_slices, target);
                    } else {
                        int32_t di = val_dyn_base[ins->operands[0].u.val];
                        if (di >= 0) {
                            sroa_record_dyn_access(fn, &cands.data[di], ins->operands[0],
                                                   ins->ty, ins->flags, ptr_bytes);
                        }
                    }
                }
            } else if (ins->op == PIR_OP_STORE) {
                sroa_disqualify_ops(&ins->operands[0], 1u, val_base, val_dyn_base, nvals, cands.data);
                if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    int32_t ci = val_base[ins->operands[1].u.val];
                    if (ci >= 0) {
                        if (!sroa_op_is_const_scalar(fn, ins->operands[0])) {
                            cands.data[ci].all_const_stores = false;
                        }
                        int64_t soff = val_off[ins->operands[1].u.val];
                        uint32_t sz = sroa_type_bytes(ins->ty, ptr_bytes);
                        uint32_t max_bits = (target && target->caps.max_int_bits > 0u)
                            ? (uint32_t)target->caps.max_int_bits : 64u;
                        uint32_t need_bits = (cands.data[ci].alloc_size > 4u) ? 64u : 32u;
                        uint64_t zval = 1u;
                        /* Treat multi-byte constant-zero integer or 8B/16B vector stores (e.g.
                         * lowered small memset zero-initializing a struct with sub-word fields +
                         * padding) as bulk zero-fills so they split cleanly across per-field slices. */
                        bool as_bulk_zero =
                            ((ins->flags & PIR_FLAG_VOLATILE) == 0u &&
                             soff >= 0 && (uint64_t)soff + (uint64_t)sz <= cands.data[ci].alloc_size &&
                             ((ins->ty.kind == PIR_TYPE_SCALAR &&
                               pir_scalar_is_int(ins->ty.u.scalar) &&
                               sz >= 2u && sz <= 8u &&
                               pir_op_const_int(fn, ins->operands[0], &zval) && zval == 0u &&
                               (cands.data[ci].alloc_size > 8u || max_bits < need_bits ||
                                (uint64_t)sz == cands.data[ci].alloc_size)) ||
                              (ins->ty.kind == PIR_TYPE_VECTOR &&
                               (sz == 8u || sz == 16u) &&
                               sroa_op_is_const_zero_vec(fn, ins->operands[0]))));
                        if (as_bulk_zero) {
                            SroaBulkOp bo = { iid, ci, soff, (uint64_t)sz, true };
                            PIR_VEC_PUSH(&bulk_ops, bo);
                            cands.data[ci].has_bulk_mem = true;
                        } else {
                            sroa_record_access(&cands.data[ci], soff,
                                               ins->ty, ins->flags, ins->align, ptr_bytes,
                                               collect_max_slices, target);
                        }
                    } else {
                        int32_t di = val_dyn_base[ins->operands[1].u.val];
                        if (di >= 0) {
                            sroa_record_dyn_access(fn, &cands.data[di], ins->operands[1],
                                                   ins->ty, ins->flags, ptr_bytes);
                        }
                    }
                }
            } else if (ins->op == PIR_OP_DBG_DECLARE || ins->op == PIR_OP_DBG_VALUE) {
                /* Strict non-semantic debug bindings never disqualify SROA. */
            } else if (ins->op == PIR_OP_CALL &&
                       ins->results[0] == PIR_INVALID_ID && ins->unwind_lpad_id == 0u &&
                       ins->operand_count == 4u) {
                PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                bool handled = false;
                uint64_t nbytes = 0u;
                if (mk == PIR_STDLIB_MEM_MEMSET &&
                    ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals &&
                    fn->values.data[ins->operands[1].u.val].type.addrspace == 0u &&
                    pir_op_const_int(fn, ins->operands[3], &nbytes) && nbytes > 0u) {
                    int32_t ci = val_base[ins->operands[1].u.val];
                    uint64_t fill_v = 1u;
                    if (ci >= 0) {
                        int64_t doff = val_off[ins->operands[1].u.val];
                        if (doff >= 0 && nbytes <= cands.data[ci].alloc_size &&
                            (uint64_t)doff <= cands.data[ci].alloc_size - nbytes) {
                            if (pir_op_const_int(fn, ins->operands[2], &fill_v) && (fill_v & 0xffu) == 0u) {
                                SroaBulkOp bo = { iid, ci, doff, nbytes, true };
                                PIR_VEC_PUSH(&bulk_ops, bo);
                                cands.data[ci].has_bulk_mem = true;
                                handled = true;
                            } else {
                                cands.data[ci].ok = false;
                                sroa_bs_set_range(&cands.data[ci].blocked_bytes, doff, nbytes);
                                handled = true;
                            }
                        }
                    }
                } else if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) &&
                           ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals &&
                           ins->operands[2].kind == PIR_OPER_VAL && ins->operands[2].u.val < nvals &&
                           fn->values.data[ins->operands[1].u.val].type.addrspace == 0u &&
                           fn->values.data[ins->operands[2].u.val].type.addrspace == 0u &&
                           pir_op_const_int(fn, ins->operands[3], &nbytes) && nbytes > 0u) {
                    int32_t ci = val_base[ins->operands[1].u.val];
                    int32_t sa = val_base[ins->operands[2].u.val];
                    int32_t di = val_dyn_base[ins->operands[1].u.val];
                    int32_t sd = val_dyn_base[ins->operands[2].u.val];
                    if (di < 0 && sd < 0) {
                        if (ci >= 0 && sa != ci) {
                            int64_t doff = val_off[ins->operands[1].u.val];
                            if (doff >= 0 && nbytes <= cands.data[ci].alloc_size &&
                                (uint64_t)doff <= cands.data[ci].alloc_size - nbytes) {
                                bool src_ok = sroa_is_init_global_ptr(mod, fn, ins->operands[2], nbytes, ptr_bytes);
                                int64_t soff = 0;
                                bool sa_inbounds = false;
                                if (sa >= 0) {
                                    soff = val_off[ins->operands[2].u.val];
                                    if (soff >= 0 && nbytes <= cands.data[sa].alloc_size &&
                                        (uint64_t)soff <= cands.data[sa].alloc_size - nbytes) {
                                        sa_inbounds = true;
                                        if (!src_ok) src_ok = true;
                                    }
                                } else if (!src_ok && nbytes <= 64u) {
                                    /* Heap/param -> non-escaping local alloca copy: safe to expand
                                     * solely for ci's accessed slices (ignoring unread padding)
                                     * because ci's non-escape guarantees no overlap and memcpy
                                     * already reads [0, nbytes) from src at this program point. */
                                    src_ok = true;
                                }
                                if (src_ok) {
                                    SroaBulkOp bo = { iid, ci, doff, nbytes, false };
                                    PIR_VEC_PUSH(&bulk_ops, bo);
                                    cands.data[ci].has_bulk_mem = true;
                                    cands.data[ci].all_const_stores = false;
                                    /* Keep `sa` alive in this pass so loads from `src` remain valid;
                                     * the next SROA pass can then split `sa` cleanly. */
                                    if (sa >= 0) {
                                        cands.data[sa].ok = false;
                                        if (sa_inbounds) {
                                            sroa_bs_set_range(&cands.data[sa].blocked_bytes, soff, nbytes);
                                        } else {
                                            cands.data[sa].partial_ok = false;
                                        }
                                    }
                                    handled = true;
                                } else if (sa < 0) {
                                    /* Non-escaping dst with large src copy: block dst range for partial SROA. */
                                    cands.data[ci].ok = false;
                                    sroa_bs_set_range(&cands.data[ci].blocked_bytes, doff, nbytes);
                                    handled = true;
                                }
                            }
                        } else if (ci < 0 && sa >= 0) {
                            /* Non-escaping local alloca used as memcpy/memmove source: block read bytes. */
                            int64_t soff = val_off[ins->operands[2].u.val];
                            if (soff >= 0 && nbytes <= cands.data[sa].alloc_size &&
                                (uint64_t)soff <= cands.data[sa].alloc_size - nbytes) {
                                cands.data[sa].ok = false;
                                sroa_bs_set_range(&cands.data[sa].blocked_bytes, soff, nbytes);
                                handled = true;
                            }
                        }
                    }
                }
                if (!handled) {
                    sroa_disqualify_ops(ins->operands, ins->operand_count,
                                        val_base, val_dyn_base, nvals, cands.data);
                }
            } else {
                sroa_disqualify_ops(ins->operands, ins->operand_count,
                                    val_base, val_dyn_base, nvals, cands.data);
            }
        }
    }
    free(abn_blk);
    free(rt_blk);
    free(rt_first_inst);
    pir_cfg_destroy(&scfg);

    /* Validate recorded bulk memset/memcpy/memmove ops against finalized slice maps. */
    for (uint32_t bi = 0u; bi < bulk_ops.len; ++bi) {
        const SroaBulkOp *bo = &bulk_ops.data[bi];
        SroaCand *sc = &cands.data[bo->dst_ci];
        if (!sc->ok) continue;
        if (sc->mixed_width) {
            sc->ok = false;
            continue;
        }
        uint32_t sal = 1u;
        if (!bo->is_memset) {
            sal = sroa_ptr_proven_align(mod, fn, fn->insts.data[bo->iid].operands[2], 0);
        }
        int64_t bend = bo->dst_off + (int64_t)bo->nbytes;
        for (uint32_t k = 0u; k < sc->nslices; ++k) {
            const SroaSlice *sl = &sc->slices[k];
            int64_t send = sl->offset + (int64_t)sl->size;
            if (send <= bo->dst_off || bend <= sl->offset) continue;
            if (sl->offset < bo->dst_off || send > bend) {
                sc->ok = false;
                break;
            }
            bool is_ptr_as0 = (sl->ty.kind == PIR_TYPE_SCALAR &&
                               sl->ty.u.scalar == PIR_SCALAR_PTR &&
                               sl->ty.addrspace == 0u);
            if (!bo->is_memset) {
                if (!sroa_is_bitslice_scalar(sl->ty) && !is_ptr_as0) {
                    sc->ok = false;
                    break;
                }
                uint32_t ral     = sroa_lowbit_align((uint64_t)(sl->offset - bo->dst_off));
                uint32_t eff_sal = (sal < ral) ? sal : ral;
                if (target && !target->caps.has_fast_unaligned && eff_sal < sl->size) {
                    sc->ok = false;
                    break;
                }
            }
            if (bo->is_memset && !sroa_is_bitslice_scalar(sl->ty) &&
                sl->ty.kind != PIR_TYPE_VECTOR &&
                !(sl->ty.kind == PIR_TYPE_SCALAR && sl->ty.u.scalar == PIR_SCALAR_PTR)) {
                sc->ok = false;
                break;
            }
        }
    }

    /* Validate bulk ops for partial-struct SROA candidates:
     *   - Keep any memset/memcpy/memmove CALL untouched by marking its byte range blocked.
     *   - Allow disjoint constant-zero stores (as_bulk_zero) to split cleanly across
     *     promoted slices; block any zero store that overlaps blocked bytes or only
     *     partially covers a slice. */
    if (bulk_ops.len > 0u) {
        for (uint32_t bi = 0u; bi < bulk_ops.len; ++bi) {
            const SroaBulkOp *bo = &bulk_ops.data[bi];
            SroaCand *sc = &cands.data[bo->dst_ci];
            if (sc->ok || !sc->partial_ok || !sc->has_dyn_ptr) continue;
            if (fn->insts.data[bo->iid].op == PIR_OP_CALL) {
                sroa_bs_set_range(&sc->blocked_bytes, bo->dst_off, bo->nbytes);
            }
        }
        for (;;) {
            bool bchg = false;
            for (uint32_t bi = 0u; bi < bulk_ops.len; ++bi) {
                const SroaBulkOp *bo = &bulk_ops.data[bi];
                SroaCand *sc = &cands.data[bo->dst_ci];
                if (sc->ok || !sc->partial_ok || !sc->has_dyn_ptr) continue;
                if (fn->insts.data[bo->iid].op != PIR_OP_STORE || !bo->is_memset) continue;
                int64_t bend = bo->dst_off + (int64_t)bo->nbytes;
                bool block_bo = sroa_bs_any_set(&sc->blocked_bytes, bo->dst_off, bo->nbytes);
                for (uint32_t k = 0u; k < sc->nslices && !block_bo; ++k) {
                    const SroaSlice *sl = &sc->slices[k];
                    int64_t send = sl->offset + (int64_t)sl->size;
                    if (send <= bo->dst_off || bend <= sl->offset) continue;
                    bool ty_ok = sroa_is_bitslice_scalar(sl->ty) ||
                                 (sl->ty.kind == PIR_TYPE_SCALAR &&
                                  sl->ty.u.scalar == PIR_SCALAR_PTR);
                    if (sl->offset < bo->dst_off || send > bend || !ty_ok ||
                        sroa_bs_any_set(&sc->blocked_bytes, sl->offset, (uint64_t)sl->size)) {
                        block_bo = true;
                    }
                }
                if (block_bo) {
                    if (!sroa_bs_all_set(&sc->blocked_bytes, bo->dst_off, bo->nbytes)) {
                        sroa_bs_set_range(&sc->blocked_bytes, bo->dst_off, bo->nbytes);
                        bchg = true;
                    }
                    for (uint32_t k = 0u; k < sc->nslices; ++k) {
                        const SroaSlice *sl = &sc->slices[k];
                        int64_t send = sl->offset + (int64_t)sl->size;
                        if (send <= bo->dst_off || bend <= sl->offset) continue;
                        if (!sroa_bs_all_set(&sc->blocked_bytes, sl->offset, (uint64_t)sl->size)) {
                            sroa_bs_set_range(&sc->blocked_bytes, sl->offset, (uint64_t)sl->size);
                            bchg = true;
                        }
                    }
                }
            }
            if (!bchg) break;
        }
    }

    /* Emit replacement scalar allocas for each qualifying aggregate candidate. */
    PirInstIdVec new_allocas = {NULL, 0u, 0u};
    PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
    bool any_split = false;

    for (uint32_t ci = 0u; ci < cands.len; ++ci) {
        SroaCand *sc = &cands.data[ci];
        if (sc->ok &&
            (sc->has_nonzero_off || sc->has_bitcast || sc->mixed_width ||
             sc->has_wide_mix || sc->has_bulk_mem) &&
            (sc->mixed_width || (sc->nslices > 0u && (sc->nslices <= max_slices || sc->all_const_stores)))) {
            any_split = true;
            if (sc->mixed_width) {
                uint32_t cbytes = (sc->alloc_size > 4u) ? 8u : 4u;
                PirType  cty    = sroa_int_type_for_bytes(cbytes);
                PirValueId nv   = pir_fn_new_val(mod, fn, "sroa_m", ptr_ty, 0u, PIR_INVALID_ID, 0u);
                PirInst al      = pir_make_inst(PIR_OP_ALLOCA_PTR, ptr_ty, sc->src_line, 0u);
                al.imm_u64      = (uint64_t)cbytes;
                al.align        = cbytes;
                al.results[0]   = nv;
                PirInstId aid   = pir_fn_append_inst(fn, NULL, al);
                PIR_VEC_PUSH(&new_allocas, aid);
                sc->nslices                  = 1u;
                sc->slices[0].offset         = 0;
                sc->slices[0].size           = cbytes;
                sc->slices[0].max_align      = cbytes;
                sc->slices[0].ty             = cty;
                sc->slices[0].new_alloca_val = nv;
                sc->slices[0].promote        = true;
                continue;
            }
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
                sl->promote        = true;
            }
            continue;
        }
        sc->ok = false;

        /* Partial-struct SROA: promote constant-offset scalar slices provably disjoint
         * from all dynamic-index sub-arrays, leaving the base alloca intact for the rest. */
        if (sc->partial_ok && sc->has_dyn_ptr && !sc->mixed_width && !sc->has_wide_mix &&
            sc->nslices > 0u) {
            uint32_t npromote = 0u;
            for (uint32_t k = 0u; k < sc->nslices; ++k) {
                SroaSlice *sl = &sc->slices[k];
                if (!sroa_bs_any_set(&sc->blocked_bytes, sl->offset, (uint64_t)sl->size)) {
                    sl->promote = true;
                    npromote++;
                }
            }
            if (npromote > 0u && (npromote <= max_slices || sc->all_const_stores)) {
                sc->partial_active = true;
                any_split = true;
                for (uint32_t k = 0u; k < sc->nslices; ++k) {
                    SroaSlice *sl = &sc->slices[k];
                    if (!sl->promote) continue;
                    PirValueId nv = pir_fn_new_val(mod, fn, "sroa_p", ptr_ty, 0u, PIR_INVALID_ID, 0u);
                    PirInst al = pir_make_inst(PIR_OP_ALLOCA_PTR, ptr_ty, sc->src_line, 0u);
                    al.imm_u64    = (uint64_t)sl->size;
                    al.align      = sl->max_align;
                    al.results[0] = nv;
                    PirInstId aid = pir_fn_append_inst(fn, NULL, al);
                    PIR_VEC_PUSH(&new_allocas, aid);
                    sl->new_alloca_val = nv;
                }
            } else {
                for (uint32_t k = 0u; k < sc->nslices; ++k) sc->slices[k].promote = false;
                sc->partial_ok = false;
            }
        }
    }

    if (any_split) {
        /* Rewrite loads/stores/bulk-mem ops to point directly at slice allocas
         * and drop dead base allocas and constant-offset ptr_adds (full SROA only). */
        PirType idx_ty = pir_ptr_idx_type(ptr_bytes);
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            PirInstIdVec out = {NULL, 0u, 0u};
            uint32_t ninst = fn->blocks.data[b].insts.len;
            for (uint32_t j = 0u; j < ninst; ++j) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                PirInst *ins = &fn->insts.data[iid];
                if ((ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_PTR_ADD) &&
                    ins->results[0] < nvals && val_base[ins->results[0]] >= 0 &&
                    cands.data[val_base[ins->results[0]]].ok) {
                    continue;
                }
                if (bulk_ops.len > 0u && (ins->op == PIR_OP_CALL || ins->op == PIR_OP_STORE)) {
                    bool bulk_rewritten = false;
                    for (uint32_t bi = 0u; bi < bulk_ops.len; ++bi) {
                        if (bulk_ops.data[bi].iid != iid) continue;
                        const SroaBulkOp *bo = &bulk_ops.data[bi];
                        const SroaCand *sc = &cands.data[bo->dst_ci];
                        bool do_partial_zero = (sc->partial_active && ins->op == PIR_OP_STORE &&
                                                bo->is_memset &&
                                                !sroa_bs_any_set(&sc->blocked_bytes, bo->dst_off, bo->nbytes));
                        if (!sc->ok && !do_partial_zero) break;
                        uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                        int64_t bend = bo->dst_off + (int64_t)bo->nbytes;
                        if (bo->is_memset) {
                            for (uint32_t k = 0u; k < sc->nslices; ++k) {
                                const SroaSlice *sl = &sc->slices[k];
                                if (!sl->promote || sl->offset < bo->dst_off ||
                                    sl->offset + (int64_t)sl->size > bend) {
                                    continue;
                                }
                                PirType zety = (sl->ty.kind == PIR_TYPE_VECTOR)
                                    ? pir_type_scalar(pir_vec_elem_scalar(sl->ty.u.vec)) : sl->ty;
                                PirOperand zop = pir_type_is_float(zety)
                                    ? pir_op_imm_f(0u, zety)
                                    : pir_op_imm_i(0u, false, zety);
                                PirValueId zv = pir_emit_materialize_op(
                                    mod, fn, b, &out, PIR_INVALID_ID, "sroa_z",
                                    sl->ty, zop, sline, sloc);
                                PirInst st = pir_make_inst(PIR_OP_STORE, sl->ty, sline, sloc);
                                st.align         = sl->max_align;
                                st.operand_count = 2u;
                                st.operands      = pir_alloc_ops(mod, 2u);
                                st.operands[0]   = pir_op_val(zv, sl->ty);
                                st.operands[1]   = pir_op_val(sl->new_alloca_val, ptr_ty);
                                pir_fn_append_inst(fn, &out, st);
                            }
                        } else {
                            PirOperand src_op = ins->operands[2];
                            pir_op_strip_call_meta(&src_op);
                            uint32_t sal = sroa_ptr_proven_align(mod, fn, src_op, 0);
                            PirValueId loaded[SROA_MAX_SLICES];
                            uint32_t   sl_idx[SROA_MAX_SLICES];
                            uint32_t   nload = 0u;
                            for (uint32_t k = 0u; k < sc->nslices; ++k) {
                                const SroaSlice *sl = &sc->slices[k];
                                if (!sl->promote || sl->offset < bo->dst_off ||
                                    sl->offset + (int64_t)sl->size > bend) {
                                    continue;
                                }
                                PirOperand sp = src_op;
                                int64_t rel = sl->offset - bo->dst_off;
                                if (rel != 0) {
                                    PirValueId pv = pir_fn_new_val(mod, fn, "sroa_cs", ptr_ty, b, PIR_INVALID_ID, 0u);
                                    PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, sline, sloc);
                                    pa.operand_count = 2u;
                                    pa.operands      = pir_alloc_ops(mod, 2u);
                                    pa.operands[0]   = src_op;
                                    pa.operands[1]   = pir_op_imm_i((uint64_t)rel, false, idx_ty);
                                    pa.results[0]    = pv;
                                    pir_fn_append_inst(fn, &out, pa);
                                    sp = pir_op_val(pv, ptr_ty);
                                }
                                uint32_t ral   = sroa_lowbit_align((uint64_t)rel);
                                uint32_t ld_al = (sal < ral) ? sal : ral;
                                if (ld_al > sl->size) ld_al = sl->size;
                                if (ld_al == 0u) ld_al = 1u;
                                PirValueId lv = pir_fn_new_val(mod, fn, "sroa_cv", sl->ty, b, PIR_INVALID_ID, 0u);
                                PirInst ld = pir_make_inst(PIR_OP_LOAD, sl->ty, sline, sloc);
                                ld.align         = ld_al;
                                ld.operand_count = 1u;
                                ld.operands      = pir_alloc_ops(mod, 1u);
                                ld.operands[0]   = sp;
                                ld.results[0]    = lv;
                                pir_fn_append_inst(fn, &out, ld);
                                loaded[nload] = lv;
                                sl_idx[nload] = k;
                                nload++;
                            }
                            for (uint32_t li = 0u; li < nload; ++li) {
                                const SroaSlice *sl = &sc->slices[sl_idx[li]];
                                PirInst st = pir_make_inst(PIR_OP_STORE, sl->ty, sline, sloc);
                                st.align         = sl->max_align;
                                st.operand_count = 2u;
                                st.operands      = pir_alloc_ops(mod, 2u);
                                st.operands[0]   = pir_op_val(loaded[li], sl->ty);
                                st.operands[1]   = pir_op_val(sl->new_alloca_val, ptr_ty);
                                pir_fn_append_inst(fn, &out, st);
                            }
                        }
                        bulk_rewritten = true;
                        break;
                    }
                    if (bulk_rewritten) continue;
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
                    if (ci >= 0 && (cands.data[ci].ok || cands.data[ci].partial_active)) {
                        int64_t off = val_off[ins->operands[0].u.val];
                        const SroaCand *sc = &cands.data[ci];
                        if (sc->ok && sc->mixed_width) {
                            uint32_t cbytes = sc->slices[0].size;
                            uint32_t cbits  = cbytes * 8u;
                            PirType  cty    = sc->slices[0].ty;
                            PirValueId sl_alloca = sc->slices[0].new_alloca_val;
                            PirType orig_ty = ins->ty;
                            uint32_t sz     = sroa_type_bytes(orig_ty, ptr_bytes);
                            uint32_t sline  = ins->src_line, sloc = ins->loc_idx;
                            bool is_be      = (target && target->is_big_endian);
                            uint32_t bit_sh = is_be ? ((cbytes - (uint32_t)off - sz) * 8u)
                                                    : ((uint32_t)off * 8u);
                            if (sz == cbytes && pir_type_eq(orig_ty, cty)) {
                                ins->operands[0] = pir_op_val(sl_alloca, ptr_ty);
                                ins->align       = cbytes;
                            } else {
                                PirValueId wv = pir_fn_new_val(mod, fn, "sroa_ml", cty, b, PIR_INVALID_ID, 0u);
                                PirInst ld = pir_make_inst(PIR_OP_LOAD, cty, sline, sloc);
                                ld.align         = cbytes;
                                ld.operand_count = 1u;
                                ld.operands      = pir_alloc_ops(mod, 1u);
                                ld.operands[0]   = pir_op_val(sl_alloca, ptr_ty);
                                ld.results[0]    = wv;
                                pir_fn_append_inst(fn, &out, ld);
                                PirValueId cur_v = wv;
                                if (bit_sh > 0u) {
                                    PirValueId sv = pir_fn_new_val(mod, fn, "sroa_ms", cty, b, PIR_INVALID_ID, 0u);
                                    PirInst sh = pir_make_inst(PIR_OP_SHR, cty, sline, sloc);
                                    sh.flags         = PIR_FLAG_NONE;
                                    sh.operand_count = 2u;
                                    sh.operands      = pir_alloc_ops(mod, 2u);
                                    sh.operands[0]   = pir_op_val(cur_v, cty);
                                    sh.operands[1]   = pir_op_imm_i((uint64_t)bit_sh, false, cty);
                                    sh.results[0]    = sv;
                                    pir_fn_append_inst(fn, &out, sh);
                                    cur_v = sv;
                                }
                                PirType ity = sroa_int_type_for_bytes(sz);
                                if (sz == cbytes) {
                                    ins = &fn->insts.data[iid];
                                    ins->op            = PIR_OP_BITCAST;
                                    ins->flags         = PIR_FLAG_NONE;
                                    ins->align         = 0u;
                                    ins->operands[0]   = pir_op_val(cur_v, cty);
                                    ins->operand_count = 1u;
                                } else if (pir_type_eq(orig_ty, ity)) {
                                    ins = &fn->insts.data[iid];
                                    ins->op            = PIR_OP_TRUNC;
                                    ins->flags         = PIR_FLAG_NONE;
                                    ins->align         = 0u;
                                    ins->operands[0]   = pir_op_val(cur_v, cty);
                                    ins->operand_count = 1u;
                                } else {
                                    PirValueId tv = pir_fn_new_val(mod, fn, "sroa_mt", ity, b, PIR_INVALID_ID, 0u);
                                    PirInst tr = pir_make_inst(PIR_OP_TRUNC, ity, sline, sloc);
                                    tr.operand_count = 1u;
                                    tr.operands      = pir_alloc_ops(mod, 1u);
                                    tr.operands[0]   = pir_op_val(cur_v, cty);
                                    tr.results[0]    = tv;
                                    pir_fn_append_inst(fn, &out, tr);
                                    ins = &fn->insts.data[iid];
                                    ins->op            = PIR_OP_BITCAST;
                                    ins->flags         = PIR_FLAG_NONE;
                                    ins->align         = 0u;
                                    ins->operands[0]   = pir_op_val(tv, ity);
                                    ins->operand_count = 1u;
                                }
                            }
                            (void)cbits;
                        } else {
                            uint32_t lsz = sroa_type_bytes(ins->ty, ptr_bytes);
                            uint32_t matched_k = sc->nslices;
                            for (uint32_t k = 0u; k < sc->nslices; ++k) {
                                if (sc->slices[k].promote &&
                                    sc->slices[k].offset == off && sc->slices[k].size == lsz) {
                                    matched_k = k;
                                    break;
                                }
                            }
                            if (matched_k < sc->nslices) {
                                PirType sl_ty = sc->slices[matched_k].ty;
                                PirValueId sl_alloca = sc->slices[matched_k].new_alloca_val;
                                if (pir_type_eq(ins->ty, sl_ty)) {
                                    ins->operands[0] = pir_op_val(sl_alloca, ptr_ty);
                                } else {
                                    uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                                    uint32_t al = ins->align;
                                    PirValueId tmp = pir_fn_new_val(mod, fn, "sroa_l", sl_ty, b, PIR_INVALID_ID, 0u);
                                    PirInst ld = pir_make_inst(PIR_OP_LOAD, sl_ty, sline, sloc);
                                    ld.align         = al;
                                    ld.operand_count = 1u;
                                    ld.operands      = pir_alloc_ops(mod, 1u);
                                    ld.operands[0]   = pir_op_val(sl_alloca, ptr_ty);
                                    ld.results[0]    = tmp;
                                    pir_fn_append_inst(fn, &out, ld);
                                    ins = &fn->insts.data[iid];
                                    ins->op            = PIR_OP_BITCAST;
                                    ins->flags         = PIR_FLAG_NONE;
                                    ins->align         = 0u;
                                    ins->operands[0]   = pir_op_val(tmp, sl_ty);
                                    ins->operand_count = 1u;
                                }
                            } else if (sc->ok && sc->has_wide_mix && ins->ty.kind == PIR_TYPE_VECTOR) {
                                PirType orig_ty = ins->ty;
                                uint32_t sline  = ins->src_line, sloc = ins->loc_idx;
                                sroa_emit_wide_vec_load(mod, fn, b, &out, sc, off, lsz,
                                                        orig_ty, iid, sline, sloc, target);
                            } else if (sc->ok && sc->has_wide_mix) {
                                PirType orig_ty = ins->ty;
                                PirType wty     = sroa_int_type_for_bytes(lsz);
                                uint32_t sline  = ins->src_line, sloc = ins->loc_idx;
                                bool is_be      = (target && target->is_big_endian);
                                PirValueId acc  = PIR_INVALID_ID;
                                for (uint32_t k = 0u; k < sc->nslices; ++k) {
                                    const SroaSlice *sl = &sc->slices[k];
                                    if (sl->offset < off ||
                                        sl->offset + (int64_t)sl->size > off + (int64_t)lsz) {
                                        continue;
                                    }
                                    uint32_t rel    = (uint32_t)(sl->offset - off);
                                    uint32_t bit_sh = is_be ? ((lsz - rel - sl->size) * 8u) : (rel * 8u);
                                    PirValueId lv   = pir_fn_new_val(mod, fn, "sroa_wl", sl->ty, b, PIR_INVALID_ID, 0u);
                                    PirInst ld      = pir_make_inst(PIR_OP_LOAD, sl->ty, sline, sloc);
                                    ld.align         = sl->max_align;
                                    ld.operand_count = 1u;
                                    ld.operands      = pir_alloc_ops(mod, 1u);
                                    ld.operands[0]   = pir_op_val(sl->new_alloca_val, ptr_ty);
                                    ld.results[0]    = lv;
                                    pir_fn_append_inst(fn, &out, ld);

                                    PirType ity   = sroa_int_type_for_bytes(sl->size);
                                    PirValueId iv = lv;
                                    if (!pir_type_eq(sl->ty, ity)) {
                                        iv = pir_fn_new_val(mod, fn, "sroa_wb", ity, b, PIR_INVALID_ID, 0u);
                                        PirInst bc = pir_make_inst(PIR_OP_BITCAST, ity, sline, sloc);
                                        bc.operand_count = 1u;
                                        bc.operands      = pir_alloc_ops(mod, 1u);
                                        bc.operands[0]   = pir_op_val(lv, sl->ty);
                                        bc.results[0]    = iv;
                                        pir_fn_append_inst(fn, &out, bc);
                                    }
                                    PirValueId zv = pir_fn_new_val(mod, fn, "sroa_wz", wty, b, PIR_INVALID_ID, 0u);
                                    PirInst ze = pir_make_inst(PIR_OP_ZEXT, wty, sline, sloc);
                                    ze.operand_count = 1u;
                                    ze.operands      = pir_alloc_ops(mod, 1u);
                                    ze.operands[0]   = pir_op_val(iv, ity);
                                    ze.results[0]    = zv;
                                    pir_fn_append_inst(fn, &out, ze);

                                    PirValueId part = zv;
                                    if (bit_sh > 0u) {
                                        part = pir_fn_new_val(mod, fn, "sroa_wh", wty, b, PIR_INVALID_ID, 0u);
                                        PirInst sh = pir_make_inst(PIR_OP_SHL, wty, sline, sloc);
                                        sh.flags         = PIR_FLAG_NONE;
                                        sh.operand_count = 2u;
                                        sh.operands      = pir_alloc_ops(mod, 2u);
                                        sh.operands[0]   = pir_op_val(zv, wty);
                                        sh.operands[1]   = pir_op_imm_i((uint64_t)bit_sh, false, wty);
                                        sh.results[0]    = part;
                                        pir_fn_append_inst(fn, &out, sh);
                                    }
                                    if (acc == PIR_INVALID_ID) {
                                        acc = part;
                                    } else {
                                        PirValueId na = pir_fn_new_val(mod, fn, "sroa_wo", wty, b, PIR_INVALID_ID, 0u);
                                        PirInst oi = pir_make_inst(PIR_OP_OR, wty, sline, sloc);
                                        oi.operand_count = 2u;
                                        oi.operands      = pir_alloc_ops(mod, 2u);
                                        oi.operands[0]   = pir_op_val(acc, wty);
                                        oi.operands[1]   = pir_op_val(part, wty);
                                        oi.results[0]    = na;
                                        pir_fn_append_inst(fn, &out, oi);
                                        acc = na;
                                    }
                                }
                                ins = &fn->insts.data[iid];
                                ins->op            = pir_type_eq(orig_ty, wty) ? PIR_OP_COPY : PIR_OP_BITCAST;
                                ins->flags         = PIR_FLAG_NONE;
                                ins->align         = 0u;
                                ins->operands[0]   = pir_op_val(acc, wty);
                                ins->operand_count = 1u;
                            }
                        }
                    }
                } else if (ins->op == PIR_OP_STORE && ins->operands[1].kind == PIR_OPER_VAL &&
                           ins->operands[1].u.val < nvals) {
                    int32_t ci = val_base[ins->operands[1].u.val];
                    if (ci >= 0 && (cands.data[ci].ok || cands.data[ci].partial_active)) {
                        int64_t off = val_off[ins->operands[1].u.val];
                        const SroaCand *sc = &cands.data[ci];
                        if (sc->ok && sc->mixed_width) {
                            uint32_t cbytes = sc->slices[0].size;
                            uint32_t cbits  = cbytes * 8u;
                            PirType  cty    = sc->slices[0].ty;
                            PirValueId sl_alloca = sc->slices[0].new_alloca_val;
                            uint32_t sz     = sroa_type_bytes(ins->ty, ptr_bytes);
                            uint32_t sline  = ins->src_line, sloc = ins->loc_idx;
                            bool is_be      = (target && target->is_big_endian);
                            uint32_t bit_sh = is_be ? ((cbytes - (uint32_t)off - sz) * 8u)
                                                    : ((uint32_t)off * 8u);
                            PirOperand orig_val = ins->operands[0];
                            orig_val.type = ins->ty;
                            if (sz == cbytes && pir_type_eq(ins->ty, cty)) {
                                ins->operands[1] = pir_op_val(sl_alloca, ptr_ty);
                                ins->align       = cbytes;
                            } else if (sz == cbytes) {
                                PirValueId bv = pir_fn_new_val(mod, fn, "sroa_mb", cty, b, PIR_INVALID_ID, 0u);
                                PirInst bc = pir_make_inst(PIR_OP_BITCAST, cty, sline, sloc);
                                bc.operand_count = 1u;
                                bc.operands      = pir_alloc_ops(mod, 1u);
                                bc.operands[0]   = orig_val;
                                bc.results[0]    = bv;
                                pir_fn_append_inst(fn, &out, bc);
                                ins = &fn->insts.data[iid];
                                ins->ty          = cty;
                                ins->align       = cbytes;
                                ins->operands[0] = pir_op_val(bv, cty);
                                ins->operands[1] = pir_op_val(sl_alloca, ptr_ty);
                            } else {
                                PirType ity = sroa_int_type_for_bytes(sz);
                                PirOperand iv_op = orig_val;
                                if (!pir_type_eq(ins->ty, ity)) {
                                    PirValueId bv = pir_fn_new_val(mod, fn, "sroa_mb", ity, b, PIR_INVALID_ID, 0u);
                                    PirInst bc = pir_make_inst(PIR_OP_BITCAST, ity, sline, sloc);
                                    bc.operand_count = 1u;
                                    bc.operands      = pir_alloc_ops(mod, 1u);
                                    bc.operands[0]   = orig_val;
                                    bc.results[0]    = bv;
                                    pir_fn_append_inst(fn, &out, bc);
                                    iv_op = pir_op_val(bv, ity);
                                }
                                PirValueId zv = pir_fn_new_val(mod, fn, "sroa_mz", cty, b, PIR_INVALID_ID, 0u);
                                PirInst ze = pir_make_inst(PIR_OP_ZEXT, cty, sline, sloc);
                                ze.operand_count = 1u;
                                ze.operands      = pir_alloc_ops(mod, 1u);
                                ze.operands[0]   = iv_op;
                                ze.results[0]    = zv;
                                pir_fn_append_inst(fn, &out, ze);
                                PirValueId ins_v = zv;
                                if (bit_sh > 0u) {
                                    PirValueId shv = pir_fn_new_val(mod, fn, "sroa_mh", cty, b, PIR_INVALID_ID, 0u);
                                    PirInst sh = pir_make_inst(PIR_OP_SHL, cty, sline, sloc);
                                    sh.flags         = PIR_FLAG_NONE;
                                    sh.operand_count = 2u;
                                    sh.operands      = pir_alloc_ops(mod, 2u);
                                    sh.operands[0]   = pir_op_val(ins_v, cty);
                                    sh.operands[1]   = pir_op_imm_i((uint64_t)bit_sh, false, cty);
                                    sh.results[0]    = shv;
                                    pir_fn_append_inst(fn, &out, sh);
                                    ins_v = shv;
                                }
                                uint64_t fmask = ((UINT64_C(1) << (sz * 8u)) - UINT64_C(1)) << bit_sh;
                                uint64_t kmask = (~fmask) & pir_mask_bits(cbits);
                                PirValueId oldv = pir_fn_new_val(mod, fn, "sroa_mo", cty, b, PIR_INVALID_ID, 0u);
                                PirInst ld = pir_make_inst(PIR_OP_LOAD, cty, sline, sloc);
                                ld.align         = cbytes;
                                ld.operand_count = 1u;
                                ld.operands      = pir_alloc_ops(mod, 1u);
                                ld.operands[0]   = pir_op_val(sl_alloca, ptr_ty);
                                ld.results[0]    = oldv;
                                pir_fn_append_inst(fn, &out, ld);
                                PirValueId clrv = pir_fn_new_val(mod, fn, "sroa_mc", cty, b, PIR_INVALID_ID, 0u);
                                PirInst an = pir_make_inst(PIR_OP_AND, cty, sline, sloc);
                                an.operand_count = 2u;
                                an.operands      = pir_alloc_ops(mod, 2u);
                                an.operands[0]   = pir_op_val(oldv, cty);
                                an.operands[1]   = pir_op_imm_i(kmask, false, cty);
                                an.results[0]    = clrv;
                                pir_fn_append_inst(fn, &out, an);
                                PirValueId updv = pir_fn_new_val(mod, fn, "sroa_mu", cty, b, PIR_INVALID_ID, 0u);
                                PirInst oi = pir_make_inst(PIR_OP_OR, cty, sline, sloc);
                                oi.operand_count = 2u;
                                oi.operands      = pir_alloc_ops(mod, 2u);
                                oi.operands[0]   = pir_op_val(clrv, cty);
                                oi.operands[1]   = pir_op_val(ins_v, cty);
                                oi.results[0]    = updv;
                                pir_fn_append_inst(fn, &out, oi);
                                ins = &fn->insts.data[iid];
                                ins->ty          = cty;
                                ins->align       = cbytes;
                                ins->operands[0] = pir_op_val(updv, cty);
                                ins->operands[1] = pir_op_val(sl_alloca, ptr_ty);
                            }
                        } else {
                            uint32_t ssz = sroa_type_bytes(ins->ty, ptr_bytes);
                            uint32_t matched_k = sc->nslices;
                            for (uint32_t k = 0u; k < sc->nslices; ++k) {
                                if (sc->slices[k].promote &&
                                    sc->slices[k].offset == off && sc->slices[k].size == ssz) {
                                    matched_k = k;
                                    break;
                                }
                            }
                            if (matched_k < sc->nslices) {
                                PirType sl_ty = sc->slices[matched_k].ty;
                                PirValueId sl_alloca = sc->slices[matched_k].new_alloca_val;
                                if (pir_type_eq(ins->ty, sl_ty)) {
                                    ins->operands[1] = pir_op_val(sl_alloca, ptr_ty);
                                } else {
                                    uint32_t sline = ins->src_line, sloc = ins->loc_idx;
                                    PirOperand orig_val = ins->operands[0];
                                    orig_val.type = ins->ty;
                                    if (orig_val.kind == PIR_OPER_UNDEF) {
                                        ins->ty            = sl_ty;
                                        ins->operands[0].type = sl_ty;
                                        ins->operands[1]   = pir_op_val(sl_alloca, ptr_ty);
                                    } else {
                                        PirValueId tmp = sroa_emit_bitcast_op(
                                            mod, fn, b, &out, sl_ty, orig_val,
                                            "sroa_s", sline, sloc);
                                        ins = &fn->insts.data[iid];
                                        ins->ty          = sl_ty;
                                        ins->operands[0] = pir_op_val(tmp, sl_ty);
                                        ins->operands[1] = pir_op_val(sl_alloca, ptr_ty);
                                    }
                                }
                            } else if (sc->ok && sc->has_wide_mix && ins->ty.kind == PIR_TYPE_VECTOR) {
                                PirType orig_ty     = ins->ty;
                                uint32_t sline      = ins->src_line, sloc = ins->loc_idx;
                                PirOperand orig_val = ins->operands[0];
                                orig_val.type       = orig_ty;
                                sroa_emit_wide_vec_store(mod, fn, b, &out, sc, off, ssz,
                                                         orig_ty, orig_val, sline, sloc, target);
                                continue;
                            } else if (sc->ok && sc->has_wide_mix) {
                                PirType orig_ty     = ins->ty;
                                PirType wty         = sroa_int_type_for_bytes(ssz);
                                uint32_t sline      = ins->src_line, sloc = ins->loc_idx;
                                bool is_be          = (target && target->is_big_endian);
                                PirOperand orig_val = ins->operands[0];
                                orig_val.type       = orig_ty;
                                if (orig_val.kind == PIR_OPER_UNDEF) {
                                    for (uint32_t k = 0u; k < sc->nslices; ++k) {
                                        const SroaSlice *sl = &sc->slices[k];
                                        if (sl->offset < off ||
                                            sl->offset + (int64_t)sl->size > off + (int64_t)ssz) {
                                            continue;
                                        }
                                        PirOperand uo;
                                        memset(&uo, 0, sizeof(uo));
                                        uo.kind = PIR_OPER_UNDEF;
                                        uo.type = sl->ty;
                                        PirInst st = pir_make_inst(PIR_OP_STORE, sl->ty, sline, sloc);
                                        st.align         = sl->max_align;
                                        st.operand_count = 2u;
                                        st.operands      = pir_alloc_ops(mod, 2u);
                                        st.operands[0]   = uo;
                                        st.operands[1]   = pir_op_val(sl->new_alloca_val, ptr_ty);
                                        pir_fn_append_inst(fn, &out, st);
                                    }
                                    continue;
                                }
                                PirOperand w_op = orig_val;
                                if (!pir_type_eq(orig_ty, wty)) {
                                    PirValueId bv = sroa_emit_bitcast_op(
                                        mod, fn, b, &out, wty, orig_val,
                                        "sroa_wb", sline, sloc);
                                    w_op = pir_op_val(bv, wty);
                                }
                                for (uint32_t k = 0u; k < sc->nslices; ++k) {
                                    const SroaSlice *sl = &sc->slices[k];
                                    if (sl->offset < off ||
                                        sl->offset + (int64_t)sl->size > off + (int64_t)ssz) {
                                        continue;
                                    }
                                    uint32_t rel    = (uint32_t)(sl->offset - off);
                                    uint32_t bit_sh = is_be ? ((ssz - rel - sl->size) * 8u) : (rel * 8u);
                                    PirOperand cur_op = w_op;
                                    if (bit_sh > 0u) {
                                        PirValueId sv = pir_fn_new_val(mod, fn, "sroa_wr", wty, b, PIR_INVALID_ID, 0u);
                                        PirInst sh = pir_make_inst(PIR_OP_SHR, wty, sline, sloc);
                                        sh.flags         = PIR_FLAG_NONE;
                                        sh.operand_count = 2u;
                                        sh.operands      = pir_alloc_ops(mod, 2u);
                                        sh.operands[0]   = cur_op;
                                        sh.operands[1]   = pir_op_imm_i((uint64_t)bit_sh, false, wty);
                                        sh.results[0]    = sv;
                                        pir_fn_append_inst(fn, &out, sh);
                                        cur_op = pir_op_val(sv, wty);
                                    }
                                    PirType ity = sroa_int_type_for_bytes(sl->size);
                                    PirValueId tv = pir_fn_new_val(mod, fn, "sroa_wt", ity, b, PIR_INVALID_ID, 0u);
                                    PirInst tr = pir_make_inst(PIR_OP_TRUNC, ity, sline, sloc);
                                    tr.operand_count = 1u;
                                    tr.operands      = pir_alloc_ops(mod, 1u);
                                    tr.operands[0]   = cur_op;
                                    tr.results[0]    = tv;
                                    pir_fn_append_inst(fn, &out, tr);

                                    PirValueId store_v = tv;
                                    if (!pir_type_eq(sl->ty, ity)) {
                                        store_v = pir_fn_new_val(mod, fn, "sroa_wf", sl->ty, b, PIR_INVALID_ID, 0u);
                                        PirInst bc = pir_make_inst(PIR_OP_BITCAST, sl->ty, sline, sloc);
                                        bc.operand_count = 1u;
                                        bc.operands      = pir_alloc_ops(mod, 1u);
                                        bc.operands[0]   = pir_op_val(tv, ity);
                                        bc.results[0]    = store_v;
                                        pir_fn_append_inst(fn, &out, bc);
                                    }
                                    PirInst st = pir_make_inst(PIR_OP_STORE, sl->ty, sline, sloc);
                                    st.align         = sl->max_align;
                                    st.operand_count = 2u;
                                    st.operands      = pir_alloc_ops(mod, 2u);
                                    st.operands[0]   = pir_op_val(store_v, sl->ty);
                                    st.operands[1]   = pir_op_val(sl->new_alloca_val, ptr_ty);
                                    pir_fn_append_inst(fn, &out, st);
                                }
                                continue;
                            }
                        }
                    }
                }
                PIR_VEC_PUSH(&out, iid);
            }
            PIR_VEC_FREE(&fn->blocks.data[b].insts);
            fn->blocks.data[b].insts = out;
        }

        /* Prepend new scalar allocas to entry block. */
        pir_fn_prepend_entry_insts(fn, &new_allocas);
    }

    PIR_VEC_FREE(&bulk_ops);
    PIR_VEC_FREE(&new_allocas);
    PIR_VEC_FREE(&cands);
    free(val_off);
    free(val_dyn_base);
    free(val_base);
    return any_split;
}

static bool run_sroa(PirModule *mod, PirFunction *fn, uint8_t ptr_bytes,
                     const PirTargetSpec *target, bool o3, bool has_rt) {
    bool changed = has_rt ? false : sroa_expand_small_mem_copies(mod, fn, ptr_bytes, target, o3);
    int passes = (o3 || target != NULL) ? 3 : 2;
    for (int p = 0; p < passes; ++p) {
        if (!run_sroa_once(mod, fn, ptr_bytes, target, o3, has_rt)) break;
        changed = true;
    }
    return changed;
}

/* =========================================================================
 * Sound Cold-Escape Scalar Alloca Promotion & Disjoint Alloca Coloring
 * ========================================================================= */

#define COLD_ESC_MAX_CALLS 4u
#define COLOR_MAX_ALLOCAS  256u
#define COLOR_CAND_WORDS   ((COLOR_MAX_ALLOCAS + 63u) / 64u)

static uint32_t m2r_call_attrs(const PirModule *mod, const PirInst *ins,
                               PirCabiRetKind *cret_out) {
    uint32_t cattrs = 0u;
    PirCabiRetKind cret = PIR_CABI_RET_NONE;
    if (ins->sig_id < mod->sigs.len) {
        cattrs = mod->sigs.data[ins->sig_id].attrs;
        cret   = mod->sigs.data[ins->sig_id].cabi_ret.kind;
    } else if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
               ins->operands[0].kind == PIR_OPER_SYM) {
        uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
        if (fi != PIR_INVALID_ID) {
            cattrs = mod->funcs.data[fi].attrs;
            cret   = mod->funcs.data[fi].cabi_ret.kind;
        }
    }
    if (cret_out) *cret_out = cret;
    return cattrs;
}

static bool m2r_call_arg_is_nocapture_ex(const PirModule *mod, const PirFunction *fn,
                                         const PirInst *ins, const uint32_t *use_counts,
                                         uint32_t arg_idx, uint8_t ptr_bytes,
                                         uint32_t depth, uint32_t *ipa_budget,
                                         bool *readonly_arg_out);

/* Bounded (depth <= 2) sound nocapture IPA on a non-interposable defined callee's
 * pointer parameter `param_idx`. Returns true iff no pointer derived from that
 * parameter (across ptr_add, copy, ptr bitcast, select, and block-param phis) can
 * ever be stored to memory, returned, cast to int, or passed to a capturing call.
 * Also sets `*readonly_param_out` when no write occurs through it. */
static bool m2r_defined_callee_param_nocapture(const PirModule *mod,
                                               const PirFunction *callee,
                                               uint32_t param_idx,
                                               uint8_t ptr_bytes,
                                               uint32_t depth,
                                               uint32_t *ipa_budget,
                                               bool *readonly_param_out) {
    if (depth > 2u || !callee || !callee->is_defined || callee->is_weak_extern ||
        (callee->linkage != PIR_LINK_INTERNAL && callee->linkage != PIR_LINK_HIDDEN) ||
        callee->is_variadic || callee->insts.len > 2048u ||
        param_idx >= callee->param_count ||
        callee->params[param_idx].abi_kind != PIR_PARAM_NORMAL ||
        callee->params[param_idx].val_id >= callee->values.len) {
        return false;
    }
    if (ipa_budget) {
        if (*ipa_budget == 0u) return false;
        (*ipa_budget)--;
    }
    uint32_t nv = callee->values.len;
    bool *tracked = (bool *)calloc(nv, sizeof(bool));
    if (!tracked) abort();
    tracked[callee->params[param_idx].val_id] = true;

    for (uint32_t pass = 0u; pass < 16u; ++pass) {
        bool chg = false;
        for (uint32_t b = 0u; b < callee->blocks.len; ++b) {
            const PirBlock *blk = &callee->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
                if ((ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_COPY ||
                     pir_inst_is_ptr_bitcast(ins)) &&
                    ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nv &&
                    tracked[ins->operands[0].u.val] &&
                    ins->results[0] < nv && !tracked[ins->results[0]]) {
                    tracked[ins->results[0]] = true;
                    chg = true;
                } else if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u &&
                           ins->results[0] < nv && !tracked[ins->results[0]] &&
                           ((ins->operands[1].kind == PIR_OPER_VAL &&
                             ins->operands[1].u.val < nv && tracked[ins->operands[1].u.val]) ||
                            (ins->operands[2].kind == PIR_OPER_VAL &&
                             ins->operands[2].u.val < nv && tracked[ins->operands[2].u.val]))) {
                    tracked[ins->results[0]] = true;
                    chg = true;
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    if (bt->target >= callee->blocks.len) continue;
                    const PirBlock *tb = &callee->blocks.data[bt->target];
                    for (uint32_t ai = 0u; ai < bt->arg_count && ai < tb->params.len; ++ai) {
                        if (bt->args[ai].kind == PIR_OPER_VAL && bt->args[ai].u.val < nv &&
                            tracked[bt->args[ai].u.val]) {
                            PirValueId pv = tb->params.data[ai];
                            if (pv < nv && !tracked[pv]) {
                                tracked[pv] = true;
                                chg = true;
                            }
                        }
                    }
                }
            }
        }
        if (!chg) break;
    }

    uint32_t *callee_uc = NULL;
    bool ok    = true;
    bool wrote = false;
    for (uint32_t b = 0u; b < callee->blocks.len && ok; ++b) {
        const PirBlock *blk = &callee->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const PirInst *ins = &callee->insts.data[blk->insts.data[j]];
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt && ok; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                const PirBlock *tb = (bt->target < callee->blocks.len)
                                     ? &callee->blocks.data[bt->target] : NULL;
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    if (bt->args[ai].kind == PIR_OPER_VAL && bt->args[ai].u.val < nv &&
                        tracked[bt->args[ai].u.val]) {
                        if (!tb || ai >= tb->params.len || tb->params.data[ai] >= nv ||
                            !tracked[tb->params.data[ai]]) {
                            ok = false;
                            break;
                        }
                    }
                }
            }
            if (!ok) break;
            if (pir_inst_is_dbg(ins)) continue;

            bool uses_tr = false;
            for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                if (ins->operands[oi].kind == PIR_OPER_VAL &&
                    ins->operands[oi].u.val < nv &&
                    tracked[ins->operands[oi].u.val]) {
                    uses_tr = true;
                    break;
                }
            }
            if (!uses_tr) continue;

            if (ins->op == PIR_OP_LOAD) {
                continue;
            }
            if (ins->op == PIR_OP_STORE && ins->operand_count == 2u) {
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv &&
                    tracked[ins->operands[0].u.val]) {
                    ok = false;
                    break;
                }
                wrote = true;
                continue;
            }
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nv &&
                    tracked[ins->operands[1].u.val]) {
                    ok = false;
                    break;
                }
                if (ins->results[0] >= nv || !tracked[ins->results[0]]) {
                    ok = false;
                    break;
                }
                continue;
            }
            if ((ins->op == PIR_OP_COPY && ins->operand_count == 1u) ||
                pir_inst_is_ptr_bitcast(ins)) {
                if (ins->results[0] >= nv || !tracked[ins->results[0]]) {
                    ok = false;
                    break;
                }
                continue;
            }
            if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u) {
                if ((ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv &&
                     tracked[ins->operands[0].u.val]) ||
                    ins->results[0] >= nv || !tracked[ins->results[0]]) {
                    ok = false;
                    break;
                }
                continue;
            }
            if ((ins->op == PIR_OP_CMP_EQ || ins->op == PIR_OP_CMP_NE ||
                 ins->op == PIR_OP_CMP_LT_U || ins->op == PIR_OP_CMP_LE_U ||
                 ins->op == PIR_OP_CMP_GT_U || ins->op == PIR_OP_CMP_GE_U ||
                 ins->op == PIR_OP_CMP_LT_S || ins->op == PIR_OP_CMP_LE_S ||
                 ins->op == PIR_OP_CMP_GT_S || ins->op == PIR_OP_CMP_GE_S) &&
                ins->operand_count == 2u) {
                bool tr0 = (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nv &&
                            tracked[ins->operands[0].u.val]);
                bool tr1 = (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nv &&
                            tracked[ins->operands[1].u.val]);
                int64_t cv = 0;
                if ((tr0 && tr1) ||
                    (tr0 && pir_op_const_i64(callee, ins->operands[1], &cv) && cv == 0) ||
                    (tr1 && pir_op_const_i64(callee, ins->operands[0], &cv) && cv == 0)) {
                    continue;
                }
                ok = false;
                break;
            }
            if (ins->op == PIR_OP_CALL) {
                if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nv && tracked[ins->operands[0].u.val]) {
                    ok = false;
                    break;
                }
                if (!callee_uc) callee_uc = pir_fn_build_use_counts(callee);
                bool call_ok = true;
                for (uint32_t oi = 1u; oi < ins->operand_count; ++oi) {
                    if (ins->operands[oi].kind == PIR_OPER_VAL &&
                        ins->operands[oi].u.val < nv &&
                        tracked[ins->operands[oi].u.val]) {
                        bool sub_ro = false;
                        if (!m2r_call_arg_is_nocapture_ex(mod, callee, ins, callee_uc,
                                                          oi - 1u, ptr_bytes,
                                                          depth + 1u, ipa_budget, &sub_ro)) {
                            call_ok = false;
                            break;
                        }
                        if (!sub_ro) wrote = true;
                    }
                }
                if (call_ok) continue;
            }
            ok = false;
        }
    }

    free(callee_uc);
    free(tracked);
    if (ok && readonly_param_out) *readonly_param_out = !wrote;
    return ok;
}

/* Sound nocapture check for argument `arg_idx` (0-based) of direct PIR_OP_CALL `ins`.
 * Sets `*readonly_arg_out` true when the callee provably does not write through `arg_idx`. */
static bool m2r_call_arg_is_nocapture_ex(const PirModule *mod, const PirFunction *fn,
                                         const PirInst *ins, const uint32_t *use_counts,
                                         uint32_t arg_idx, uint8_t ptr_bytes,
                                         uint32_t depth, uint32_t *ipa_budget,
                                         bool *readonly_arg_out) {
    if (readonly_arg_out) *readonly_arg_out = false;
    if (!mod || !ins || ins->op != PIR_OP_CALL || ins->unwind_lpad_id != 0u ||
        ins->operand_count < 2u || arg_idx + 1u >= ins->operand_count ||
        ins->operands[arg_idx + 1u].call_abi != PIR_PARAM_NORMAL ||
        ins->operands[arg_idx + 1u].call_byval_size != 0u ||
        ins->operands[0].kind != PIR_OPER_SYM ||
        !ins->operands[0].u.sym.is_func || ins->operands[0].u.sym.offset != 0) {
        return false;
    }
    PirCabiRetKind cret = PIR_CABI_RET_NONE;
    uint32_t cattrs = m2r_call_attrs(mod, ins, &cret);
    if (cret != PIR_CABI_RET_NONE || (cattrs & PIR_FATTR_RETURNS_TWICE) != 0u) {
        return false;
    }

    /* 1. Recognized stdlib memory functions: memcpy/memmove/memset/memcmp. */
    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
    if (mk != PIR_STDLIB_MEM_NONE) {
        if (mk == PIR_STDLIB_MEM_MEMCMP) {
            if (arg_idx == 0u || arg_idx == 1u) {
                if (readonly_arg_out) *readonly_arg_out = true;
                return true;
            }
            return false;
        }
        if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) && arg_idx == 1u) {
            if (readonly_arg_out) *readonly_arg_out = true;
            return true;
        }
        if (arg_idx == 0u) {
            /* memcpy/memmove/memset return dst; only nocapture when result is unused. */
            if (ins->results[0] == PIR_INVALID_ID ||
                (ins->results[0] < fn->values.len && use_counts[ins->results[0]] == 0u)) {
                if (readonly_arg_out) *readonly_arg_out = false;
                return true;
            }
        }
        return false;
    }

    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
    const PirFunction *callee = (fi != PIR_INVALID_ID) ? &mod->funcs.data[fi] : NULL;

    /* 2. Standard C99/POSIX/libm non-capturing libc functions. */
    if (callee && !callee->is_defined && !callee->is_weak_extern &&
        callee->cc == PIR_CC_C &&
        callee->cabi_ret.kind == PIR_CABI_RET_NONE && callee->name &&
        ins->sig_id == PIR_INVALID_ID) {
        const char *cn = callee->name;
        uint32_t rcnt = pir_fn_ret_count(callee);
        bool ret_non_ptr = (rcnt == 0u) ||
                           (rcnt == 1u && callee->ret_type.kind == PIR_TYPE_SCALAR &&
                            callee->ret_type.u.scalar != PIR_SCALAR_PTR);
        bool ret_unused = (ins->results[0] == PIR_INVALID_ID ||
                           (ins->results[0] < fn->values.len && use_counts[ins->results[0]] == 0u));
        if (!callee->is_variadic) {
            if (ret_non_ptr) {
                if (((strcmp(cn, "frexp") == 0 || strcmp(cn, "frexpf") == 0 ||
                      strcmp(cn, "modf") == 0  || strcmp(cn, "modff") == 0  ||
                      strcmp(cn, "lgamma_r") == 0 || strcmp(cn, "lgammaf_r") == 0) &&
                     callee->param_count == 2u && arg_idx == 1u) ||
                    ((strcmp(cn, "remquo") == 0 || strcmp(cn, "remquof") == 0) &&
                     callee->param_count == 3u && arg_idx == 2u) ||
                    ((strcmp(cn, "sincos") == 0 || strcmp(cn, "sincosf") == 0) &&
                     callee->param_count == 3u && (arg_idx == 1u || arg_idx == 2u)) ||
                    (strcmp(cn, "bzero") == 0 && callee->param_count == 2u && arg_idx == 0u)) {
                    if (readonly_arg_out) *readonly_arg_out = false;
                    return true;
                }
                if (((strcmp(cn, "strlen") == 0 || strcmp(cn, "atoi") == 0 ||
                      strcmp(cn, "atol") == 0   || strcmp(cn, "atoll") == 0 ||
                      strcmp(cn, "atof") == 0) &&
                     callee->param_count == 1u && arg_idx == 0u) ||
                    (strcmp(cn, "strnlen") == 0 && callee->param_count == 2u && arg_idx == 0u) ||
                    ((strcmp(cn, "strcmp") == 0 || strcmp(cn, "strcasecmp") == 0 ||
                      strcmp(cn, "strspn") == 0 || strcmp(cn, "strcspn") == 0) &&
                     callee->param_count == 2u && (arg_idx == 0u || arg_idx == 1u)) ||
                    ((strcmp(cn, "strncmp") == 0 || strcmp(cn, "strncasecmp") == 0 ||
                      strcmp(cn, "bcmp") == 0) &&
                     callee->param_count == 3u && (arg_idx == 0u || arg_idx == 1u))) {
                    if (readonly_arg_out) *readonly_arg_out = true;
                    return true;
                }
                if (((strcmp(cn, "strtol") == 0 || strcmp(cn, "strtoul") == 0 ||
                      strcmp(cn, "strtoll") == 0 || strcmp(cn, "strtoull") == 0) &&
                     callee->param_count == 3u) ||
                    ((strcmp(cn, "strtod") == 0 || strcmp(cn, "strtof") == 0) &&
                     callee->param_count == 2u)) {
                    if (arg_idx == 1u) {
                        if (readonly_arg_out) *readonly_arg_out = false;
                        return true;
                    }
                    /* arg 0 (nptr) is only nocapture when endptr (arg 1 / operand 2) is NULL. */
                    int64_t ev = 1;
                    if (arg_idx == 0u && ins->operand_count >= 3u &&
                        pir_op_const_i64(fn, ins->operands[2], &ev) && ev == 0) {
                        if (readonly_arg_out) *readonly_arg_out = true;
                        return true;
                    }
                }
                if (strcmp(cn, "vsnprintf") == 0 && callee->param_count == 4u) {
                    if (arg_idx == 0u) {
                        if (readonly_arg_out) *readonly_arg_out = false;
                        return true;
                    }
                    if (arg_idx == 2u) {
                        if (readonly_arg_out) *readonly_arg_out = true;
                        return true;
                    }
                }
                if (strcmp(cn, "vsprintf") == 0 && callee->param_count == 3u) {
                    if (arg_idx == 0u) {
                        if (readonly_arg_out) *readonly_arg_out = false;
                        return true;
                    }
                    if (arg_idx == 1u) {
                        if (readonly_arg_out) *readonly_arg_out = true;
                        return true;
                    }
                }
            }
            if (((strcmp(cn, "strcpy") == 0 || strcmp(cn, "strcat") == 0) &&
                 callee->param_count == 2u) ||
                ((strcmp(cn, "strncpy") == 0 || strcmp(cn, "strncat") == 0) &&
                 callee->param_count == 3u)) {
                if (arg_idx == 1u) {
                    if (readonly_arg_out) *readonly_arg_out = true;
                    return true;
                }
                if (arg_idx == 0u && ret_unused) {
                    if (readonly_arg_out) *readonly_arg_out = false;
                    return true;
                }
            }
        } else if (ret_non_ptr) {
            if (strcmp(cn, "snprintf") == 0 && callee->param_count == 3u &&
                ins->operand_count >= 4u) {
                if (arg_idx == 0u) {
                    if (readonly_arg_out) *readonly_arg_out = false;
                    return true;
                }
                if (arg_idx == 2u) {
                    if (readonly_arg_out) *readonly_arg_out = true;
                    return true;
                }
            }
            if (strcmp(cn, "sprintf") == 0 && callee->param_count == 2u &&
                ins->operand_count >= 3u) {
                if (arg_idx == 0u) {
                    if (readonly_arg_out) *readonly_arg_out = false;
                    return true;
                }
                if (arg_idx == 1u) {
                    if (readonly_arg_out) *readonly_arg_out = true;
                    return true;
                }
            }
        }
    }

    /* 3. PIR_FATTR_READONLY callees cannot store &A into memory; safe whenever
     * the call cannot return &A back to the caller. */
    if ((cattrs & PIR_FATTR_READONLY) != 0u && (cattrs & PIR_FATTR_NORETURN) == 0u) {
        uint32_t rc = pir_inst_result_count(ins);
        bool ret_cannot_escape_ptr = true;
        for (uint32_t r = 0u; r < rc; ++r) {
            PirValueId rv = pir_inst_result(ins, r);
            if (rv == PIR_INVALID_ID || rv >= fn->values.len || use_counts[rv] == 0u) {
                continue;
            }
            PirType rty = fn->values.data[rv].type;
            if (rty.kind == PIR_TYPE_SCALAR && pir_scalar_is_float(rty.u.scalar)) {
                continue;
            }
            if (rty.kind == PIR_TYPE_SCALAR && pir_scalar_is_int(rty.u.scalar) &&
                pir_scalar_bits(rty.u.scalar, ptr_bytes) < (uint32_t)ptr_bytes * 8u) {
                continue;
            }
            ret_cannot_escape_ptr = false;
            break;
        }
        if (ret_cannot_escape_ptr) {
            if (readonly_arg_out) *readonly_arg_out = true;
            return true;
        }
    }

    /* 4. Bounded depth-2 sound IPA nocapture check on non-interposable defined callees. */
    if (depth <= 2u && callee && callee->is_defined && ins->sig_id == PIR_INVALID_ID) {
        if (m2r_defined_callee_param_nocapture(mod, callee, arg_idx, ptr_bytes,
                                               depth, ipa_budget, readonly_arg_out)) {
            return true;
        }
    }

    return false;
}

static bool m2r_call_arg_is_nocapture(const PirModule *mod, const PirFunction *fn,
                                      const PirInst *ins, const uint32_t *use_counts,
                                      uint32_t arg_idx, uint8_t ptr_bytes,
                                      bool *readonly_arg_out) {
    uint32_t budget = 16u;
    return m2r_call_arg_is_nocapture_ex(mod, fn, ins, use_counts, arg_idx,
                                        ptr_bytes, 0u, &budget, readonly_arg_out);
}

/* Check whether NO path reachable after call `(cb, cj)` can observe an escaped
 * address of alloca `a_iid` (`a_val`), i.e. no subsequent call/barrier/atomic/va
 * and no subsequent load/store through a pointer that may alias `a_iid` (except
 * direct accesses to `a_val` itself). Also rejects calls inside any CFG cycle. */
static bool cold_esc_call_no_later_observer(const PirModule *mod, const PirFunction *fn,
                                            const PirCfg *cfg, PirBlockId cb, uint32_t cj,
                                            PirInstId a_iid, PirValueId a_val,
                                            uint64_t alloc_size, uint8_t ptr_bytes) {
    const PirInst *cins = &fn->insts.data[fn->blocks.data[cb].insts.data[cj]];
    if ((m2r_call_attrs(mod, cins, NULL) & PIR_FATTR_NORETURN) != 0u) {
        return true;
    }

    PirPtrInfo a_info;
    memset(&a_info, 0, sizeof(a_info));
    a_info.kind           = PIR_PTR_ALLOCA;
    a_info.obj_id         = a_iid;
    a_info.offset         = 0;
    a_info.has_offset     = true;
    a_info.min_offset     = 0;
    a_info.has_min_offset = true;
    a_info.max_offset     = 0;
    a_info.has_max_offset = true;
    a_info.all_inbounds   = true;

    uint32_t nb = fn->blocks.len;
    bool       *vis = (bool *)calloc(nb, sizeof(bool));
    PirBlockId *wl  = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    if (!vis || !wl) abort();

    bool ok = true;
    /* Check remaining instructions in `cb` strictly after `cj`. */
    const PirBlock *cblk = &fn->blocks.data[cb];
    for (uint32_t k = cj + 1u; k < cblk->insts.len && ok; ++k) {
        const PirInst *ni = &fn->insts.data[cblk->insts.data[k]];
        if (pir_inst_is_dbg(ni)) continue;
        uint32_t eff = pir_inst_effects(mod, fn, ni);
        if ((eff & (PIR_EFF_REAL_CALL | PIR_EFF_MEM_BARRIER)) != 0u) {
            ok = false;
            break;
        }
        if (ni->op == PIR_OP_LOAD) {
            if ((ni->flags & PIR_FLAG_VOLATILE) != 0u) { ok = false; break; }
            if (ni->operand_count >= 1u && ni->operands[0].kind == PIR_OPER_VAL &&
                ni->operands[0].u.val == a_val) {
                continue;
            }
            uint32_t sz = min_type_bytes(ni->ty, ptr_bytes);
            if (sz == 0u) { ok = false; break; }
            PirPtrInfo pi = pir_alias_decompose(fn, ni->operands[0], ptr_bytes);
            if (pir_alias_query_info(mod, &pi, sz, &a_info, (uint32_t)alloc_size, ptr_bytes) != PIR_ALIAS_NO) {
                ok = false;
                break;
            }
        } else if (ni->op == PIR_OP_STORE) {
            if ((ni->flags & PIR_FLAG_VOLATILE) != 0u) { ok = false; break; }
            if (ni->operand_count >= 2u && ni->operands[1].kind == PIR_OPER_VAL &&
                ni->operands[1].u.val == a_val) {
                continue;
            }
            uint32_t sz = min_type_bytes(ni->ty, ptr_bytes);
            if (sz == 0u) { ok = false; break; }
            PirPtrInfo pi = pir_alias_decompose(fn, ni->operands[1], ptr_bytes);
            if (pir_alias_query_info(mod, &pi, sz, &a_info, (uint32_t)alloc_size, ptr_bytes) != PIR_ALIAS_NO) {
                ok = false;
                break;
            }
        }
    }

    uint32_t hd = 0u, tl = 0u;
    if (ok) {
        for (uint32_t si = 0u; si < cfg->succs[cb].len; ++si) {
            PirBlockId sb = cfg->succs[cb].data[si];
            if (sb < nb && !vis[sb]) {
                vis[sb] = true;
                wl[tl++] = sb;
            }
        }
    }
    while (ok && hd < tl) {
        PirBlockId b = wl[hd++];
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t k = 0u; k < blk->insts.len && ok; ++k) {
            const PirInst *ni = &fn->insts.data[blk->insts.data[k]];
            if (pir_inst_is_dbg(ni)) continue;
            uint32_t eff = pir_inst_effects(mod, fn, ni);
            if ((eff & (PIR_EFF_REAL_CALL | PIR_EFF_MEM_BARRIER)) != 0u) {
                ok = false;
                break;
            }
            if (ni->op == PIR_OP_LOAD) {
                if ((ni->flags & PIR_FLAG_VOLATILE) != 0u) { ok = false; break; }
                if (ni->operand_count >= 1u && ni->operands[0].kind == PIR_OPER_VAL &&
                    ni->operands[0].u.val == a_val) {
                    continue;
                }
                uint32_t sz = min_type_bytes(ni->ty, ptr_bytes);
                if (sz == 0u) { ok = false; break; }
                PirPtrInfo pi = pir_alias_decompose(fn, ni->operands[0], ptr_bytes);
                if (pir_alias_query_info(mod, &pi, sz, &a_info, (uint32_t)alloc_size, ptr_bytes) != PIR_ALIAS_NO) {
                    ok = false;
                    break;
                }
            } else if (ni->op == PIR_OP_STORE) {
                if ((ni->flags & PIR_FLAG_VOLATILE) != 0u) { ok = false; break; }
                if (ni->operand_count >= 2u && ni->operands[1].kind == PIR_OPER_VAL &&
                    ni->operands[1].u.val == a_val) {
                    continue;
                }
                uint32_t sz = min_type_bytes(ni->ty, ptr_bytes);
                if (sz == 0u) { ok = false; break; }
                PirPtrInfo pi = pir_alias_decompose(fn, ni->operands[1], ptr_bytes);
                if (pir_alias_query_info(mod, &pi, sz, &a_info, (uint32_t)alloc_size, ptr_bytes) != PIR_ALIAS_NO) {
                    ok = false;
                    break;
                }
            }
        }
        if (ok) {
            for (uint32_t si = 0u; si < cfg->succs[b].len; ++si) {
                PirBlockId sb = cfg->succs[b].data[si];
                if (sb < nb && !vis[sb]) {
                    vis[sb] = true;
                    wl[tl++] = sb;
                }
            }
        }
    }

    free(wl);
    free(vis);
    return ok;
}

/* Check whether any direct LOAD or escaping CALL reading `a_val` is reachable
 * after `(cb, cj)` without first being killed by a direct STORE to `a_val`. */
static bool cold_esc_needs_reload_after(const PirFunction *fn, const PirCfg *cfg,
                                        PirBlockId cb, uint32_t cj, PirValueId a_val) {
    const PirBlock *cblk = &fn->blocks.data[cb];
    for (uint32_t k = cj + 1u; k < cblk->insts.len; ++k) {
        const PirInst *ni = &fn->insts.data[cblk->insts.data[k]];
        if (pir_inst_is_dbg(ni)) continue;
        if (ni->op == PIR_OP_LOAD && ni->operand_count >= 1u &&
            ni->operands[0].kind == PIR_OPER_VAL && ni->operands[0].u.val == a_val) {
            return true;
        }
        if (ni->op == PIR_OP_STORE && ni->operand_count >= 2u &&
            ni->operands[1].kind == PIR_OPER_VAL && ni->operands[1].u.val == a_val) {
            return false;
        }
        if (ni->op == PIR_OP_CALL && pir_ops_contain_val(ni->operands, ni->operand_count, a_val)) {
            return true;
        }
    }

    uint32_t nb = fn->blocks.len;
    bool       *vis = (bool *)calloc(nb, sizeof(bool));
    PirBlockId *wl  = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    if (!vis || !wl) abort();
    uint32_t hd = 0u, tl = 0u;
    for (uint32_t si = 0u; si < cfg->succs[cb].len; ++si) {
        PirBlockId sb = cfg->succs[cb].data[si];
        if (sb < nb && !vis[sb]) {
            vis[sb] = true;
            wl[tl++] = sb;
        }
    }
    bool needed = false;
    while (hd < tl && !needed) {
        PirBlockId b = wl[hd++];
        const PirBlock *blk = &fn->blocks.data[b];
        bool killed_here = false;
        for (uint32_t k = 0u; k < blk->insts.len; ++k) {
            const PirInst *ni = &fn->insts.data[blk->insts.data[k]];
            if (pir_inst_is_dbg(ni)) continue;
            if (ni->op == PIR_OP_LOAD && ni->operand_count >= 1u &&
                ni->operands[0].kind == PIR_OPER_VAL && ni->operands[0].u.val == a_val) {
                needed = true;
                break;
            }
            if (ni->op == PIR_OP_STORE && ni->operand_count >= 2u &&
                ni->operands[1].kind == PIR_OPER_VAL && ni->operands[1].u.val == a_val) {
                killed_here = true;
                break;
            }
            if (ni->op == PIR_OP_CALL && pir_ops_contain_val(ni->operands, ni->operand_count, a_val)) {
                needed = true;
                break;
            }
        }
        if (!needed && !killed_here) {
            for (uint32_t si = 0u; si < cfg->succs[b].len; ++si) {
                PirBlockId sb = cfg->succs[b].data[si];
                if (sb < nb && !vis[sb]) {
                    vis[sb] = true;
                    wl[tl++] = sb;
                }
            }
        }
    }
    free(wl);
    free(vis);
    return needed;
}

typedef struct {
    PirInstId  alloca_iid;
    PirValueId alloca_val;
    uint64_t   alloc_size;
    uint32_t   orig_align;
    uint32_t   src_line;
    PirType    slot_type;
    bool       has_type;
    bool       ok;
    uint32_t   direct_uses;
    uint32_t   direct_stores;
    uint32_t   non_adj_direct;
    uint32_t   non_adj_loop_direct;
    uint32_t   max_direct_depth;
    uint32_t   max_call_depth;
    uint32_t   ncalls;
    uint32_t   n_reloads;
    PirInstId  call_iids[COLD_ESC_MAX_CALLS];
    PirBlockId call_blks[COLD_ESC_MAX_CALLS];
    uint32_t   call_pos[COLD_ESC_MAX_CALLS];
    bool       call_readonly[COLD_ESC_MAX_CALLS];
    bool       call_reload[COLD_ESC_MAX_CALLS];
    PirValueId shadow_val;
} ColdEscCand;

/* Sound cold-escape scalar alloca promotion:
 * When a scalar entry alloca `A` is accessed directly via scalar loads/stores
 * and also passed directly to 1..4 provably-safe PIR_OP_CALL sites (either
 * nocapture or exit-only with no subsequent observer), create a non-escaping
 * shadow alloca `A_reg` for all direct accesses and materialize `A_reg -> A`
 * before each escaping call (reloading `A -> A_reg` after if live & writable).
 * Standard mem2reg immediately promotes `A_reg` into pure SSA registers. */
static bool promote_cold_escape_scalars(PirModule *mod, PirFunction *fn,
                                        const PirCfg *cfg, uint8_t ptr_bytes) {
    uint32_t nvals = fn->values.len;
    if (nvals == 0u || fn->blocks.len == 0u) return false;

    int32_t *val_to_c = (int32_t *)malloc(nvals * sizeof(int32_t));
    if (!val_to_c) abort();
    for (uint32_t v = 0u; v < nvals; ++v) val_to_c[v] = -1;

    PIR_VEC(ColdEscCand) cands = {NULL, 0u, 0u};
    const PirBlock *entry = &fn->blocks.data[0];
    for (uint32_t j = 0u; j < entry->insts.len; ++j) {
        PirInstId iid = entry->insts.data[j];
        const PirInst *ins = &fn->insts.data[iid];
        if (ins->op != PIR_OP_ALLOCA_PTR || ins->results[0] == PIR_INVALID_ID ||
            ins->results[0] >= nvals || ins->imm_u64 == 0u || ins->imm_u64 > 8u) {
            continue;
        }
        ColdEscCand ce;
        memset(&ce, 0, sizeof(ce));
        ce.alloca_iid = iid;
        ce.alloca_val = ins->results[0];
        ce.alloc_size = ins->imm_u64;
        ce.orig_align = ins->align;
        ce.src_line   = ins->src_line;
        ce.ok         = true;
        ce.shadow_val = PIR_INVALID_ID;
        val_to_c[ce.alloca_val] = (int32_t)cands.len;
        PIR_VEC_PUSH(&cands, ce);
    }
    if (cands.len == 0u) {
        free(val_to_c);
        return false;
    }

    /* Classify every use of candidate allocas across all blocks. */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    if (bt->args[ai].kind == PIR_OPER_VAL && bt->args[ai].u.val < nvals) {
                        int32_t ci = val_to_c[bt->args[ai].u.val];
                        if (ci >= 0) cands.data[ci].ok = false;
                    }
                }
            }
            if (!cfg->reachable[b]) {
                for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                    if (ins->operands[oi].kind == PIR_OPER_VAL && ins->operands[oi].u.val < nvals) {
                        int32_t ci = val_to_c[ins->operands[oi].u.val];
                        if (ci >= 0) cands.data[ci].ok = false;
                    }
                }
                continue;
            }
            if (pir_inst_is_dbg(ins)) continue;

            if (ins->op == PIR_OP_LOAD) {
                if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals) {
                    int32_t ci = val_to_c[ins->operands[0].u.val];
                    if (ci >= 0 && cands.data[ci].ok) {
                        ColdEscCand *ce = &cands.data[ci];
                        uint32_t need = min_type_bytes(ins->ty, ptr_bytes);
                        if ((ins->flags & PIR_FLAG_VOLATILE) != 0u ||
                            ins->ty.kind != PIR_TYPE_SCALAR || !pir_type_is_ssa(ins->ty) ||
                            need == 0u || ce->alloc_size != (uint64_t)need) {
                            ce->ok = false;
                        } else if (!ce->has_type) {
                            ce->slot_type = ins->ty;
                            ce->has_type  = true;
                        } else if (!pir_type_eq(ce->slot_type, ins->ty)) {
                            ce->ok = false;
                        }
                        if (ce->ok) ce->direct_uses++;
                    }
                }
                continue;
            }
            if (ins->op == PIR_OP_STORE && ins->operand_count == 2u) {
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t ci = val_to_c[ins->operands[0].u.val];
                    if (ci >= 0) cands.data[ci].ok = false;
                }
                if (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    int32_t ci = val_to_c[ins->operands[1].u.val];
                    if (ci >= 0 && cands.data[ci].ok) {
                        ColdEscCand *ce = &cands.data[ci];
                        uint32_t need = min_type_bytes(ins->ty, ptr_bytes);
                        if ((ins->flags & PIR_FLAG_VOLATILE) != 0u ||
                            ins->ty.kind != PIR_TYPE_SCALAR || !pir_type_is_ssa(ins->ty) ||
                            need == 0u || ce->alloc_size != (uint64_t)need) {
                            ce->ok = false;
                        } else if (!ce->has_type) {
                            ce->slot_type = ins->ty;
                            ce->has_type  = true;
                        } else if (!pir_type_eq(ce->slot_type, ins->ty)) {
                            ce->ok = false;
                        }
                        if (ce->ok) {
                            ce->direct_uses++;
                            ce->direct_stores++;
                        }
                    }
                }
                continue;
            }
            if (ins->op == PIR_OP_CALL) {
                if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals) {
                    int32_t ci = val_to_c[ins->operands[0].u.val];
                    if (ci >= 0) cands.data[ci].ok = false;
                }
                for (uint32_t oi = 1u; oi < ins->operand_count; ++oi) {
                    if (ins->operands[oi].kind != PIR_OPER_VAL ||
                        ins->operands[oi].u.val >= nvals) {
                        continue;
                    }
                    int32_t ci = val_to_c[ins->operands[oi].u.val];
                    if (ci < 0 || !cands.data[ci].ok) continue;
                    ColdEscCand *ce = &cands.data[ci];
                    if (ins->unwind_lpad_id != 0u ||
                        ins->operands[oi].call_abi != PIR_PARAM_NORMAL ||
                        ins->operands[oi].call_byval_size != 0u) {
                        ce->ok = false;
                        continue;
                    }
                    bool dup = false;
                    for (uint32_t k = 0u; k < ce->ncalls; ++k) {
                        if (ce->call_iids[k] == iid) { dup = true; break; }
                    }
                    if (!dup) {
                        if (ce->ncalls >= COLD_ESC_MAX_CALLS) {
                            ce->ok = false;
                        } else {
                            uint32_t idx = ce->ncalls++;
                            ce->call_iids[idx]     = iid;
                            ce->call_blks[idx]     = b;
                            ce->call_pos[idx]      = j;
                            ce->call_readonly[idx] = false;
                            ce->call_reload[idx]   = true;
                        }
                    }
                }
                continue;
            }

            /* Any other instruction disqualifies candidate allocas. */
            for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                if (ins->operands[oi].kind == PIR_OPER_VAL && ins->operands[oi].u.val < nvals) {
                    int32_t ci = val_to_c[ins->operands[oi].u.val];
                    if (ci >= 0) cands.data[ci].ok = false;
                }
            }
        }
    }

    uint32_t n_maybe = 0u;
    for (uint32_t ci = 0u; ci < cands.len; ++ci) {
        ColdEscCand *ce = &cands.data[ci];
        if (ce->ok && ce->has_type && ce->ncalls >= 1u && ce->direct_uses >= 1u) {
            n_maybe++;
        } else {
            ce->ok = false;
        }
    }
    if (n_maybe == 0u) {
        PIR_VEC_FREE(&cands);
        free(val_to_c);
        return false;
    }

    /* Build loop nesting depths to distinguish hot loop accesses and check idempotency. */
    PirDom ldom;
    PirLoopInfo li;
    pir_dom_build(&ldom, cfg);
    pir_loops_build(&li, cfg, &ldom);
    uint32_t *blk_loop_depth = (uint32_t *)calloc(fn->blocks.len, sizeof(uint32_t));
    if (!blk_loop_depth) abort();
    for (uint32_t l = 0u; l < li.loops.len; ++l) {
        const PirLoop *lp = &li.loops.data[l];
        for (uint32_t k = 0u; k < lp->blocks.len; ++k) {
            PirBlockId lb = lp->blocks.data[k];
            if (lb < fn->blocks.len) blk_loop_depth[lb]++;
        }
    }
    pir_loops_destroy(&li);
    pir_dom_destroy(&ldom);

    /* Count non-call-adjacent direct accesses and track max direct loop depth so repeated
     * mem2reg runs are 100% idempotent and profitability compares direct vs call depth. */
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        uint32_t depth = blk_loop_depth[b];
        bool in_lp = (depth > 0u);
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_STORE && ins->operand_count == 2u &&
                ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                int32_t ci = val_to_c[ins->operands[1].u.val];
                if (ci >= 0 && cands.data[ci].ok) {
                    if (depth > cands.data[ci].max_direct_depth) {
                        cands.data[ci].max_direct_depth = depth;
                    }
                    bool adj = false;
                    for (uint32_t nxt = j + 1u; nxt < blk->insts.len; ++nxt) {
                        const PirInst *ni = &fn->insts.data[blk->insts.data[nxt]];
                        if (pir_inst_is_dbg(ni)) continue;
                        if (ni->op == PIR_OP_CALL &&
                            pir_ops_contain_val(ni->operands, ni->operand_count,
                                                cands.data[ci].alloca_val)) {
                            adj = true;
                        }
                        break;
                    }
                    if (!adj) {
                        cands.data[ci].non_adj_direct++;
                        if (in_lp) cands.data[ci].non_adj_loop_direct++;
                    }
                }
            } else if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u &&
                       ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                int32_t ci = val_to_c[ins->operands[0].u.val];
                if (ci >= 0 && cands.data[ci].ok) {
                    if (depth > cands.data[ci].max_direct_depth) {
                        cands.data[ci].max_direct_depth = depth;
                    }
                    bool adj = false;
                    uint32_t prv = pir_block_prev_non_dbg(fn, blk, j);
                    if (prv != UINT32_MAX) {
                        const PirInst *pi = &fn->insts.data[blk->insts.data[prv]];
                        if (pi->op == PIR_OP_CALL &&
                            pir_ops_contain_val(pi->operands, pi->operand_count,
                                                cands.data[ci].alloca_val)) {
                            adj = true;
                        }
                    }
                    if (!adj) {
                        cands.data[ci].non_adj_direct++;
                        if (in_lp) cands.data[ci].non_adj_loop_direct++;
                    }
                }
            }
        }
    }

    uint32_t *use_counts = pir_fn_build_use_counts(fn);
    uint32_t n_win = 0u;
    for (uint32_t ci = 0u; ci < cands.len; ++ci) {
        ColdEscCand *ce = &cands.data[ci];
        if (!ce->ok) continue;
        if (ce->non_adj_loop_direct == 0u || ce->ncalls > 2u) {
            ce->ok = false;
            continue;
        }
        bool all_calls_safe = true;
        for (uint32_t k = 0u; k < ce->ncalls; ++k) {
            const PirInst *cins = &fn->insts.data[ce->call_iids[k]];
            uint32_t cdepth = blk_loop_depth[ce->call_blks[k]];
            if (cdepth > ce->max_call_depth) ce->max_call_depth = cdepth;
            bool all_args_nc = true;
            bool all_args_ro = true;
            for (uint32_t oi = 1u; oi < cins->operand_count; ++oi) {
                if (cins->operands[oi].kind == PIR_OPER_VAL &&
                    cins->operands[oi].u.val == ce->alloca_val) {
                    bool arg_ro = false;
                    if (!m2r_call_arg_is_nocapture(mod, fn, cins, use_counts,
                                                   oi - 1u, ptr_bytes, &arg_ro)) {
                        all_args_nc = false;
                        all_args_ro = false;
                        break;
                    }
                    if (!arg_ro) all_args_ro = false;
                }
            }
            if (all_args_nc) {
                ce->call_readonly[k] = all_args_ro;
            } else {
                /* Condition (b): exit-only / no subsequent observer after call (and not in a loop). */
                if (cdepth > 0u ||
                    !cold_esc_call_no_later_observer(mod, fn, cfg, ce->call_blks[k], ce->call_pos[k],
                                                     ce->alloca_iid, ce->alloca_val,
                                                     ce->alloc_size, ptr_bytes)) {
                    all_calls_safe = false;
                    break;
                }
                ce->call_readonly[k] = false;
            }
            bool is_noret = ((m2r_call_attrs(mod, cins, NULL) & PIR_FATTR_NORETURN) != 0u);
            ce->call_reload[k] = !is_noret && !ce->call_readonly[k] &&
                                 cold_esc_needs_reload_after(fn, cfg, ce->call_blks[k],
                                                             ce->call_pos[k], ce->alloca_val);
            if (ce->call_reload[k]) ce->n_reloads++;
        }
        if (!all_calls_safe) {
            ce->ok = false;
            continue;
        }
        uint32_t mem_ops_added = (ce->direct_stores > 0u ? ce->ncalls : 0u) + ce->n_reloads;
        bool profitable = (ce->max_direct_depth > ce->max_call_depth) ||
                          (ce->direct_uses > mem_ops_added && ce->non_adj_loop_direct >= 2u);
        if (!profitable) {
            ce->ok = false;
            continue;
        }
        n_win++;
    }

    free(use_counts);
    free(blk_loop_depth);

    if (n_win == 0u) {
        PIR_VEC_FREE(&cands);
        free(val_to_c);
        return false;
    }

    /* Create non-escaping shadow allocas in entry block. */
    PirType ptr_ty = pir_type_scalar(PIR_SCALAR_PTR);
    PirInstIdVec new_allocas = {NULL, 0u, 0u};
    for (uint32_t ci = 0u; ci < cands.len; ++ci) {
        ColdEscCand *ce = &cands.data[ci];
        if (!ce->ok) continue;
        uint32_t need = min_type_bytes(ce->slot_type, ptr_bytes);
        PirValueId sv = pir_fn_new_val(mod, fn, "m2r_ce", ptr_ty, 0u, PIR_INVALID_ID, 0u);
        PirInst al = pir_make_inst(PIR_OP_ALLOCA_PTR, ptr_ty, ce->src_line, 0u);
        al.imm_u64    = (uint64_t)need;
        al.align      = need;
        al.results[0] = sv;
        PirInstId aid = pir_fn_append_inst(fn, NULL, al);
        PIR_VEC_PUSH(&new_allocas, aid);
        ce->shadow_val = sv;
    }

    /* Rewrite direct loads/stores to A_reg and bracket each escaping call with spill/reload. */
    uint32_t *hit_ci = (uint32_t *)malloc(cands.len * sizeof(uint32_t));
    uint32_t *hit_ck = (uint32_t *)malloc(cands.len * sizeof(uint32_t));
    if (!hit_ci || !hit_ck) abort();
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        PirInstIdVec out = {NULL, 0u, 0u};
        uint32_t old_len = fn->blocks.data[b].insts.len;
        for (uint32_t j = 0u; j < old_len; ++j) {
            PirInstId iid = fn->blocks.data[b].insts.data[j];
            PirInst *ins = &fn->insts.data[iid];
            if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u &&
                ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                int32_t ci = val_to_c[ins->operands[0].u.val];
                if (ci >= 0 && cands.data[ci].ok) {
                    ins->operands[0] = pir_op_val(cands.data[ci].shadow_val, ptr_ty);
                    ins->align       = min_type_bytes(cands.data[ci].slot_type, ptr_bytes);
                }
                PIR_VEC_PUSH(&out, iid);
                continue;
            }
            if (ins->op == PIR_OP_STORE && ins->operand_count == 2u &&
                ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                int32_t ci = val_to_c[ins->operands[1].u.val];
                if (ci >= 0 && cands.data[ci].ok) {
                    ins->operands[1] = pir_op_val(cands.data[ci].shadow_val, ptr_ty);
                    ins->align       = min_type_bytes(cands.data[ci].slot_type, ptr_bytes);
                }
                PIR_VEC_PUSH(&out, iid);
                continue;
            }
            if (ins->op == PIR_OP_CALL) {
                uint32_t nhit = 0u;
                for (uint32_t oi = 1u; oi < ins->operand_count; ++oi) {
                    if (ins->operands[oi].kind != PIR_OPER_VAL ||
                        ins->operands[oi].u.val >= nvals) {
                        continue;
                    }
                    int32_t ci = val_to_c[ins->operands[oi].u.val];
                    if (ci < 0 || !cands.data[ci].ok) continue;
                    bool dup = false;
                    for (uint32_t h = 0u; h < nhit; ++h) {
                        if (hit_ci[h] == (uint32_t)ci) { dup = true; break; }
                    }
                    if (!dup) {
                        uint32_t ck = 0u;
                        const ColdEscCand *ce = &cands.data[ci];
                        for (uint32_t k = 0u; k < ce->ncalls; ++k) {
                            if (ce->call_iids[k] == iid) { ck = k; break; }
                        }
                        hit_ci[nhit] = (uint32_t)ci;
                        hit_ck[nhit] = ck;
                        nhit++;
                    }
                }
                if (nhit > 0u) {
                    uint32_t sline = ins->src_line;
                    uint32_t sloc  = ins->loc_idx;
                    for (uint32_t h = 0u; h < nhit; ++h) {
                        const ColdEscCand *ce = &cands.data[hit_ci[h]];
                        if (ce->direct_stores == 0u) continue;
                        PirType sty = ce->slot_type;
                        uint32_t need = min_type_bytes(sty, ptr_bytes);
                        uint32_t mem_al = (ce->orig_align > 0u && ce->orig_align < need)
                                          ? ce->orig_align : need;
                        PirValueId lv = pir_fn_new_val(mod, fn, "ce_sp", sty, b, PIR_INVALID_ID, 0u);
                        PirInst ld = pir_make_inst(PIR_OP_LOAD, sty, sline, sloc);
                        ld.align         = need;
                        ld.operand_count = 1u;
                        ld.operands      = pir_alloc_ops(mod, 1u);
                        ld.operands[0]   = pir_op_val(ce->shadow_val, ptr_ty);
                        ld.results[0]    = lv;
                        pir_fn_append_inst(fn, &out, ld);

                        PirInst st = pir_make_inst(PIR_OP_STORE, sty, sline, sloc);
                        st.align         = mem_al;
                        st.operand_count = 2u;
                        st.operands      = pir_alloc_ops(mod, 2u);
                        st.operands[0]   = pir_op_val(lv, sty);
                        st.operands[1]   = pir_op_val(ce->alloca_val, ptr_ty);
                        pir_fn_append_inst(fn, &out, st);
                    }
                    PIR_VEC_PUSH(&out, iid);
                    for (uint32_t h = 0u; h < nhit; ++h) {
                        const ColdEscCand *ce = &cands.data[hit_ci[h]];
                        if (!ce->call_reload[hit_ck[h]]) continue;
                        PirType sty = ce->slot_type;
                        uint32_t need = min_type_bytes(sty, ptr_bytes);
                        uint32_t mem_al = (ce->orig_align > 0u && ce->orig_align < need)
                                          ? ce->orig_align : need;
                        PirValueId lv = pir_fn_new_val(mod, fn, "ce_rl", sty, b, PIR_INVALID_ID, 0u);
                        PirInst ld = pir_make_inst(PIR_OP_LOAD, sty, sline, sloc);
                        ld.align         = mem_al;
                        ld.operand_count = 1u;
                        ld.operands      = pir_alloc_ops(mod, 1u);
                        ld.operands[0]   = pir_op_val(ce->alloca_val, ptr_ty);
                        ld.results[0]    = lv;
                        pir_fn_append_inst(fn, &out, ld);

                        PirInst st = pir_make_inst(PIR_OP_STORE, sty, sline, sloc);
                        st.align         = need;
                        st.operand_count = 2u;
                        st.operands      = pir_alloc_ops(mod, 2u);
                        st.operands[0]   = pir_op_val(lv, sty);
                        st.operands[1]   = pir_op_val(ce->shadow_val, ptr_ty);
                        pir_fn_append_inst(fn, &out, st);
                    }
                    continue;
                }
            }
            PIR_VEC_PUSH(&out, iid);
        }
        PIR_VEC_FREE(&fn->blocks.data[b].insts);
        fn->blocks.data[b].insts = out;
    }

    free(hit_ck);
    free(hit_ci);
    pir_fn_prepend_entry_insts(fn, &new_allocas);
    PIR_VEC_FREE(&new_allocas);
    PIR_VEC_FREE(&cands);
    free(val_to_c);
    return true;
}

typedef struct {
    PirInstId  iid;
    PirValueId val;
    uint64_t   size;
    uint32_t   align;
    uint32_t   entry_pos;
    bool       escaped;
    bool       disqualified;
    bool       has_use;
} ColorAllocaCand;

static inline void color_bs_set(uint64_t *bs, uint32_t bit) {
    bs[bit >> 6u] |= (UINT64_C(1) << (bit & 63u));
}

static inline bool color_bs_test(const uint64_t *bs, uint32_t bit) {
    return (bs[bit >> 6u] & (UINT64_C(1) << (bit & 63u))) != 0u;
}

static inline bool color_bs_disjoint(const uint64_t *a, const uint64_t *b, uint32_t words) {
    for (uint32_t w = 0u; w < words; ++w) {
        if ((a[w] & b[w]) != 0u) return false;
    }
    return true;
}

static inline uint32_t color_ctz64(uint64_t x) {
    uint32_t n = 0u;
    if ((x & UINT64_C(0xFFFFFFFF)) == 0u) { n += 32u; x >>= 32u; }
    if ((x & UINT64_C(0xFFFF)) == 0u)     { n += 16u; x >>= 16u; }
    if ((x & UINT64_C(0xFF)) == 0u)       { n += 8u;  x >>= 8u;  }
    if ((x & UINT64_C(0xF)) == 0u)        { n += 4u;  x >>= 4u;  }
    if ((x & UINT64_C(0x3)) == 0u)        { n += 2u;  x >>= 2u;  }
    if ((x & UINT64_C(0x1)) == 0u)        { n += 1u; }
    return n;
}

typedef struct {
    bool       use_bs;
    SroaBitset bs;
    uint64_t   size;
    uint64_t   iv_lo;
    uint64_t   iv_hi;
    bool       full;
} ColorByteWriteTrack;

static void color_wt_init(ColorByteWriteTrack *wt, uint64_t size) {
    memset(wt, 0, sizeof(*wt));
    wt->size   = size;
    wt->use_bs = (size <= SROA_MAX_ALLOC_BYTES);
}

static void color_wt_mark_write(ColorByteWriteTrack *wt, int64_t off, uint64_t len) {
    if (wt->full || off < 0 || len == 0u ||
        (uint64_t)off > wt->size || len > wt->size - (uint64_t)off) {
        return;
    }
    uint64_t uoff = (uint64_t)off;
    uint64_t uend = uoff + len;
    if (uoff == 0u && uend == wt->size) {
        wt->full = true;
        if (wt->use_bs) sroa_bs_set_range(&wt->bs, 0, wt->size);
        return;
    }
    if (wt->use_bs) {
        sroa_bs_set_range(&wt->bs, off, len);
        if (sroa_bs_all_set(&wt->bs, 0, wt->size)) {
            wt->full = true;
        }
    } else {
        if (wt->iv_hi == 0u) {
            wt->iv_lo = uoff;
            wt->iv_hi = uend;
        } else if (uoff <= wt->iv_hi && uend >= wt->iv_lo) {
            if (uoff < wt->iv_lo) wt->iv_lo = uoff;
            if (uend > wt->iv_hi) wt->iv_hi = uend;
        } else if (len > wt->iv_hi - wt->iv_lo) {
            wt->iv_lo = uoff;
            wt->iv_hi = uend;
        }
        if (wt->iv_lo == 0u && wt->iv_hi == wt->size) {
            wt->full = true;
        }
    }
}

static bool color_wt_range_written(const ColorByteWriteTrack *wt, int64_t off, uint64_t len) {
    if (wt->full) return true;
    if (off < 0 || len == 0u ||
        (uint64_t)off > wt->size || len > wt->size - (uint64_t)off) {
        return false;
    }
    if (wt->use_bs) {
        return sroa_bs_all_set(&wt->bs, off, len);
    }
    uint64_t uoff = (uint64_t)off;
    return wt->iv_hi > wt->iv_lo && uoff >= wt->iv_lo && uoff + len <= wt->iv_hi;
}

static bool color_call_is_bzero(const PirModule *mod, const PirInst *ins) {
    if (!mod || !ins || ins->op != PIR_OP_CALL || ins->unwind_lpad_id != 0u ||
        ins->operand_count != 3u || ins->sig_id != PIR_INVALID_ID ||
        ins->operands[0].kind != PIR_OPER_SYM || !ins->operands[0].u.sym.is_func ||
        ins->operands[0].u.sym.offset != 0) {
        return false;
    }
    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
    if (fi == PIR_INVALID_ID) return false;
    const PirFunction *callee = &mod->funcs.data[fi];
    return !callee->is_defined && !callee->is_weak_extern &&
           callee->cc == PIR_CC_C && !callee->is_variadic &&
           callee->param_count == 2u && pir_fn_ret_count(callee) == 0u &&
           callee->name && strcmp(callee->name, "bzero") == 0;
}

/* Sound disjoint switch-arm / block-local alloca coloring:
 * Merges static entry-block allocas whose live ranges are provably strictly
 * disjoint (across blocks AND at instruction granularity inside shared blocks):
 *   - For strictly non-escaping allocas (including those passed only to depth-2
 *     IPA-proven or libc nocapture callees): exact per-block byte-interval
 *     write-before-read gen/kill dataflow (`live_in = gen | (live_out & ~kill)`)
 *     intersected with forward reachability from real memory/call touches.
 *   - For escaping allocas: conservative full-block reachability from any touch,
 *     excluding pure no-memory/no-call return epilogue blocks. */
static bool color_disjoint_allocas(const PirModule *mod, PirFunction *fn,
                                   const PirTargetSpec *target, bool has_rt) {
    if (has_rt || fn->blocks.len == 0u || fn->values.len == 0u) return false;

    uint32_t nvals = fn->values.len;
    uint32_t nblks = fn->blocks.len;
    uint8_t  ptr_bytes = target ? target->ptr_bytes : 8u;
    uint32_t max_native_al = target ? pir_target_max_native_alloca_align(target) : 16u;

    ColorAllocaCand cands[COLOR_MAX_ALLOCAS];
    uint32_t ncands = 0u;
    const PirBlock *entry = &fn->blocks.data[0];
    for (uint32_t j = 0u; j < entry->insts.len && ncands < COLOR_MAX_ALLOCAS; ++j) {
        PirInstId iid = entry->insts.data[j];
        const PirInst *ins = &fn->insts.data[iid];
        if (ins->op != PIR_OP_ALLOCA_PTR || ins->results[0] == PIR_INVALID_ID ||
            ins->results[0] >= nvals || ins->imm_u64 == 0u || ins->align > max_native_al ||
            fn->values.data[ins->results[0]].type.addrspace != 0u) {
            continue;
        }
        ColorAllocaCand *ca = &cands[ncands++];
        ca->iid          = iid;
        ca->val          = ins->results[0];
        ca->size         = ins->imm_u64;
        ca->align        = ins->align > 0u ? ins->align : 1u;
        ca->entry_pos    = j;
        ca->escaped      = false;
        ca->disqualified = false;
        ca->has_use      = false;
    }
    if (ncands < 2u) return false;

    int32_t *val_cand   = (int32_t *)malloc(nvals * sizeof(int32_t));
    int64_t *val_off    = (int64_t *)calloc(nvals, sizeof(int64_t));
    bool    *val_off_ok = (bool *)calloc(nvals, sizeof(bool));
    if (!val_cand || !val_off || !val_off_ok) abort();
    for (uint32_t v = 0u; v < nvals; ++v) val_cand[v] = -1;
    for (uint32_t i = 0u; i < ncands; ++i) {
        val_cand[cands[i].val]   = (int32_t)i;
        val_off[cands[i].val]    = 0;
        val_off_ok[cands[i].val] = true;
    }

    /* Propagate single-root pointer derivations and constant byte offsets. */
    for (uint32_t pass = 0u; pass < 16u; ++pass) {
        bool chg = false;
        for (uint32_t b = 0u; b < nblks; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if ((ins->op == PIR_OP_PTR_ADD || ins->op == PIR_OP_COPY ||
                     pir_inst_is_ptr_bitcast(ins)) &&
                    ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals &&
                    ins->results[0] < nvals) {
                    PirValueId bv = ins->operands[0].u.val;
                    PirValueId rv = ins->results[0];
                    int32_t src_c = val_cand[bv];
                    if (src_c >= 0 && val_cand[rv] == -1) {
                        val_cand[rv] = src_c;
                        if (ins->op == PIR_OP_COPY || pir_inst_is_ptr_bitcast(ins)) {
                            val_off[rv]    = val_off[bv];
                            val_off_ok[rv] = val_off_ok[bv];
                        } else if (ins->operand_count == 2u && val_off_ok[bv]) {
                            int64_t delta = 0;
                            int64_t sum   = 0;
                            if (pir_op_const_i64(fn, ins->operands[1], &delta) &&
                                pir_safe_add_i64(val_off[bv], delta, &sum)) {
                                val_off[rv]    = sum;
                                val_off_ok[rv] = true;
                            }
                        }
                        chg = true;
                    }
                }
            }
        }
        if (!chg) break;
    }

    PirCfg cfg;
    pir_cfg_build(&cfg, fn);
    uint32_t *use_counts = pir_fn_build_use_counts(fn);

    uint32_t bwords = (nblks + 63u) / 64u;
    uint64_t *use_bs  = (uint64_t *)calloc((size_t)ncands * (size_t)bwords, sizeof(uint64_t));
    uint64_t *live_bs = (uint64_t *)calloc((size_t)ncands * (size_t)bwords, sizeof(uint64_t));
    if (!use_bs || !live_bs) abort();

    /* Scan all uses across the function to build real-touch block sets U(i) and classify escape. */
    for (uint32_t b = 0u; b < nblks; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    if (bt->args[ai].kind == PIR_OPER_VAL && bt->args[ai].u.val < nvals) {
                        int32_t ci = val_cand[bt->args[ai].u.val];
                        if (ci >= 0) {
                            if (!cfg.reachable[b]) {
                                cands[ci].disqualified = true;
                            } else {
                                cands[ci].has_use = true;
                                cands[ci].escaped = true;
                                color_bs_set(&use_bs[(size_t)ci * bwords], b);
                                if (bt->target < nblks) {
                                    color_bs_set(&use_bs[(size_t)ci * bwords], bt->target);
                                }
                            }
                        }
                    }
                }
            }

            if (!cfg.reachable[b]) {
                for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                    if (ins->operands[oi].kind == PIR_OPER_VAL && ins->operands[oi].u.val < nvals) {
                        int32_t ci = val_cand[ins->operands[oi].u.val];
                        if (ci >= 0) cands[ci].disqualified = true;
                    }
                }
                continue;
            }
            if (pir_inst_is_dbg(ins) || ins->op == PIR_OP_ALLOCA_PTR) continue;

            if (ins->op == PIR_OP_VA_START) {
                for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                    if (ins->operands[oi].kind == PIR_OPER_VAL && ins->operands[oi].u.val < nvals) {
                        int32_t ci = val_cand[ins->operands[oi].u.val];
                        if (ci >= 0) cands[ci].disqualified = true;
                    }
                }
                continue;
            }

            /* Pure pointer derivations (tracked into val_cand) do not read or write memory;
             * skip marking use_bs so hoisted ptr_adds never pollute liveness across blocks. */
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
                bool op1_is_cand = (ins->operands[1].kind == PIR_OPER_VAL &&
                                    ins->operands[1].u.val < nvals &&
                                    val_cand[ins->operands[1].u.val] >= 0);
                if (op1_is_cand) {
                    int32_t c1 = val_cand[ins->operands[1].u.val];
                    cands[c1].has_use = true;
                    cands[c1].escaped = true;
                    color_bs_set(&use_bs[(size_t)c1 * bwords], b);
                }
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t ci = val_cand[ins->operands[0].u.val];
                    if (ci >= 0 && (ins->results[0] >= nvals || val_cand[ins->results[0]] != ci)) {
                        cands[ci].has_use = true;
                        cands[ci].escaped = true;
                        color_bs_set(&use_bs[(size_t)ci * bwords], b);
                    }
                }
                continue;
            }
            if ((ins->op == PIR_OP_COPY && ins->operand_count == 1u) ||
                pir_inst_is_ptr_bitcast(ins)) {
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t ci = val_cand[ins->operands[0].u.val];
                    if (ci >= 0 && (ins->results[0] >= nvals || val_cand[ins->results[0]] != ci)) {
                        cands[ci].has_use = true;
                        cands[ci].escaped = true;
                        color_bs_set(&use_bs[(size_t)ci * bwords], b);
                    }
                }
                continue;
            }

            for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                if (ins->operands[oi].kind == PIR_OPER_VAL && ins->operands[oi].u.val < nvals) {
                    int32_t ci = val_cand[ins->operands[oi].u.val];
                    if (ci >= 0) {
                        cands[ci].has_use = true;
                        color_bs_set(&use_bs[(size_t)ci * bwords], b);
                    }
                }
            }

            if (ins->op == PIR_OP_LOAD) {
                if ((ins->flags & PIR_FLAG_VOLATILE) != 0u && ins->operand_count >= 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t ci = val_cand[ins->operands[0].u.val];
                    if (ci >= 0) cands[ci].disqualified = true;
                }
                continue;
            }
            if (ins->op == PIR_OP_STORE && ins->operand_count == 2u) {
                if ((ins->flags & PIR_FLAG_VOLATILE) != 0u &&
                    ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals) {
                    int32_t ci = val_cand[ins->operands[1].u.val];
                    if (ci >= 0) cands[ci].disqualified = true;
                }
                if (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals) {
                    int32_t ci = val_cand[ins->operands[0].u.val];
                    if (ci >= 0) cands[ci].escaped = true;
                }
                continue;
            }
            if ((ins->op == PIR_OP_CMP_EQ || ins->op == PIR_OP_CMP_NE ||
                 ins->op == PIR_OP_CMP_LT_U || ins->op == PIR_OP_CMP_LE_U ||
                 ins->op == PIR_OP_CMP_GT_U || ins->op == PIR_OP_CMP_GE_U ||
                 ins->op == PIR_OP_CMP_LT_S || ins->op == PIR_OP_CMP_LE_S ||
                 ins->op == PIR_OP_CMP_GT_S || ins->op == PIR_OP_CMP_GE_S) &&
                ins->operand_count == 2u) {
                int32_t c0 = (ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val < nvals)
                             ? val_cand[ins->operands[0].u.val] : -1;
                int32_t c1 = (ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val < nvals)
                             ? val_cand[ins->operands[1].u.val] : -1;
                int64_t cv = 0;
                if ((c0 >= 0 && c0 == c1) ||
                    ((ins->op == PIR_OP_CMP_EQ || ins->op == PIR_OP_CMP_NE) &&
                     ((pir_op_const_i64(fn, ins->operands[0], &cv) && cv == 0) ||
                      (pir_op_const_i64(fn, ins->operands[1], &cv) && cv == 0)))) {
                    continue;
                }
            }
            if (ins->op == PIR_OP_CALL) {
                if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < nvals) {
                    int32_t ci = val_cand[ins->operands[0].u.val];
                    if (ci >= 0) cands[ci].escaped = true;
                }
                for (uint32_t oi = 1u; oi < ins->operand_count; ++oi) {
                    if (ins->operands[oi].kind == PIR_OPER_VAL && ins->operands[oi].u.val < nvals) {
                        int32_t ci = val_cand[ins->operands[oi].u.val];
                        if (ci >= 0 && !cands[ci].escaped) {
                            bool ro_dummy = false;
                            if (!m2r_call_arg_is_nocapture(mod, fn, ins, use_counts,
                                                           oi - 1u, ptr_bytes, &ro_dummy)) {
                                cands[ci].escaped = true;
                            }
                        }
                    }
                }
                continue;
            }

            /* Any other use conservatively marks the alloca as escaping. */
            for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                if (ins->operands[oi].kind == PIR_OPER_VAL && ins->operands[oi].u.val < nvals) {
                    int32_t ci = val_cand[ins->operands[oi].u.val];
                    if (ci >= 0) cands[ci].escaped = true;
                }
            }
        }
    }

    /* Identify pure exit blocks: reachable blocks with zero memory reads/writes,
     * barriers, or calls that strictly terminate (ret/trap/unreachable) or only
     * branch to other pure exit blocks. */
    bool *blk_pure  = (bool *)calloc(nblks, sizeof(bool));
    bool *pure_exit = (bool *)calloc(nblks, sizeof(bool));
    if (!blk_pure || !pure_exit) abort();
    for (uint32_t b = 0u; b < nblks; ++b) {
        if (!cfg.reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        bool p = true;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            uint32_t eff = pir_inst_effects(mod, fn, ins);
            if ((eff & (PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM |
                        PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL)) != 0u) {
                p = false;
                break;
            }
        }
        if (p) {
            const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            if (term->op == PIR_OP_RET || term->op == PIR_OP_TRAP ||
                term->op == PIR_OP_UNREACHABLE) {
                blk_pure[b]  = true;
                pure_exit[b] = true;
            } else if (term->op == PIR_OP_JMP || term->op == PIR_OP_BR ||
                       term->op == PIR_OP_SWITCH) {
                blk_pure[b] = true;
            }
        }
    }
    for (;;) {
        bool chg = false;
        for (uint32_t b = 0u; b < nblks; ++b) {
            if (!blk_pure[b] || pure_exit[b] || cfg.succs[b].len == 0u) continue;
            bool all_pe = true;
            for (uint32_t si = 0u; si < cfg.succs[b].len; ++si) {
                PirBlockId sb = cfg.succs[b].data[si];
                if (sb >= nblks || !pure_exit[sb]) { all_pe = false; break; }
            }
            if (all_pe) {
                pure_exit[b] = true;
                chg = true;
            }
        }
        if (!chg) break;
    }

    /* Compute conservative live-block bitset live_bs[ci] and optional intra-block
     * instruction live spans [blk_lo, blk_hi] for each eligible candidate. */
    bool track_intra = ((uint64_t)ncands * (uint64_t)nblks <= 524288u);
    uint32_t   *blk_lo     = NULL;
    uint32_t   *blk_hi     = NULL;
    uint32_t   *ft_arr     = NULL;
    uint32_t   *lt_arr     = NULL;
    if (track_intra) {
        size_t span_n = (size_t)ncands * (size_t)nblks;
        blk_lo = (uint32_t *)calloc(span_n, sizeof(uint32_t));
        blk_hi = (uint32_t *)calloc(span_n, sizeof(uint32_t));
        ft_arr = (uint32_t *)malloc(nblks * sizeof(uint32_t));
        lt_arr = (uint32_t *)malloc(nblks * sizeof(uint32_t));
        if (!blk_lo || !blk_hi || !ft_arr || !lt_arr) abort();
    }

    bool       *fwd        = (bool *)malloc(nblks * sizeof(bool));
    bool       *upward_use = (bool *)malloc(nblks * sizeof(bool));
    bool       *killed     = (bool *)malloc(nblks * sizeof(bool));
    bool       *live_in    = (bool *)malloc(nblks * sizeof(bool));
    bool       *live_out   = (bool *)malloc(nblks * sizeof(bool));
    PirBlockId *wl         = (PirBlockId *)malloc(nblks * sizeof(PirBlockId));
    if (!fwd || !upward_use || !killed || !live_in || !live_out || !wl) abort();

    uint32_t eligible[COLOR_MAX_ALLOCAS];
    uint32_t nelig = 0u;

    for (uint32_t ci = 0u; ci < ncands; ++ci) {
        if (cands[ci].disqualified || !cands[ci].has_use) continue;
        const uint64_t *ubs = &use_bs[(size_t)ci * bwords];
        uint64_t       *lbs = &live_bs[(size_t)ci * bwords];

        /* Forward reachability from U(ci). */
        memset(fwd, 0, nblks * sizeof(bool));
        uint32_t hd = 0u, tl = 0u;
        for (uint32_t b = 0u; b < nblks; ++b) {
            if (color_bs_test(ubs, b)) {
                fwd[b] = true;
                wl[tl++] = b;
            }
        }
        while (hd < tl) {
            PirBlockId cur = wl[hd++];
            for (uint32_t si = 0u; si < cfg.succs[cur].len; ++si) {
                PirBlockId sb = cfg.succs[cur].data[si];
                if (sb < nblks && !fwd[sb]) {
                    fwd[sb] = true;
                    wl[tl++] = sb;
                }
            }
        }

        if (cands[ci].escaped) {
            for (uint32_t b = 0u; b < nblks; ++b) {
                if (fwd[b] && (!pure_exit[b] || color_bs_test(ubs, b))) {
                    color_bs_set(lbs, b);
                    if (track_intra) {
                        size_t idx = (size_t)ci * (size_t)nblks + (size_t)b;
                        blk_lo[idx] = 0u;
                        blk_hi[idx] = UINT32_MAX;
                    }
                }
            }
        } else {
            memset(upward_use, 0, nblks * sizeof(bool));
            memset(killed,     0, nblks * sizeof(bool));
            uint64_t csz = cands[ci].size;
            for (uint32_t b = 0u; b < nblks; ++b) {
                if (!color_bs_test(ubs, b)) continue;
                const PirBlock *blk = &fn->blocks.data[b];
                ColorByteWriteTrack wt;
                color_wt_init(&wt, csz);
                uint32_t ft = UINT32_MAX;
                uint32_t lt = 0u;
                bool gen_b = false;

                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                    if (pir_inst_is_dbg(ins) || ins->op == PIR_OP_ALLOCA_PTR) continue;
                    if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
                        ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[0].u.val < nvals &&
                        val_cand[ins->operands[0].u.val] == (int32_t)ci &&
                        ins->results[0] < nvals && val_cand[ins->results[0]] == (int32_t)ci &&
                        !(ins->operands[1].kind == PIR_OPER_VAL &&
                          ins->operands[1].u.val < nvals &&
                          val_cand[ins->operands[1].u.val] == (int32_t)ci)) {
                        continue;
                    }
                    if (((ins->op == PIR_OP_COPY && ins->operand_count == 1u) ||
                         pir_inst_is_ptr_bitcast(ins)) &&
                        ins->operands[0].kind == PIR_OPER_VAL &&
                        ins->operands[0].u.val < nvals &&
                        val_cand[ins->operands[0].u.val] == (int32_t)ci &&
                        ins->results[0] < nvals && val_cand[ins->results[0]] == (int32_t)ci) {
                        continue;
                    }

                    bool uses_ci = false;
                    for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                        if (ins->operands[oi].kind == PIR_OPER_VAL &&
                            ins->operands[oi].u.val < nvals &&
                            val_cand[ins->operands[oi].u.val] == (int32_t)ci) {
                            uses_ci = true;
                            break;
                        }
                    }
                    if (!uses_ci) continue;

                    if (j < ft) ft = j;
                    if (j > lt) lt = j;

                    if (ins->op == PIR_OP_STORE && ins->operand_count == 2u &&
                        ins->operands[1].kind == PIR_OPER_VAL &&
                        ins->operands[1].u.val < nvals &&
                        val_cand[ins->operands[1].u.val] == (int32_t)ci) {
                        PirValueId pv = ins->operands[1].u.val;
                        if (ins->operands[0].kind != PIR_OPER_UNDEF && val_off_ok[pv]) {
                            uint32_t ssz = min_type_bytes(ins->ty, ptr_bytes);
                            if (ssz > 0u) {
                                color_wt_mark_write(&wt, val_off[pv], (uint64_t)ssz);
                            }
                        }
                    } else if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u &&
                               ins->operands[0].kind == PIR_OPER_VAL &&
                               ins->operands[0].u.val < nvals &&
                               val_cand[ins->operands[0].u.val] == (int32_t)ci) {
                        PirValueId pv = ins->operands[0].u.val;
                        uint32_t lsz = min_type_bytes(ins->ty, ptr_bytes);
                        if (!val_off_ok[pv] || lsz == 0u ||
                            !color_wt_range_written(&wt, val_off[pv], (uint64_t)lsz)) {
                            gen_b = true;
                        }
                    } else if ((ins->op == PIR_OP_CMP_EQ || ins->op == PIR_OP_CMP_NE ||
                                ins->op == PIR_OP_CMP_LT_U || ins->op == PIR_OP_CMP_LE_U ||
                                ins->op == PIR_OP_CMP_GT_U || ins->op == PIR_OP_CMP_GE_U ||
                                ins->op == PIR_OP_CMP_LT_S || ins->op == PIR_OP_CMP_LE_S ||
                                ins->op == PIR_OP_CMP_GT_S || ins->op == PIR_OP_CMP_GE_S) &&
                               ins->operand_count == 2u) {
                        /* Pointer comparison (against NULL or same alloca) does not read memory bytes. */
                    } else if (ins->op == PIR_OP_CALL && ins->unwind_lpad_id == 0u) {
                        PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
                        uint64_t nb = 0u;
                        if (mk == PIR_STDLIB_MEM_MEMSET && ins->operand_count == 4u &&
                            ins->operands[1].kind == PIR_OPER_VAL &&
                            ins->operands[1].u.val < nvals &&
                            val_cand[ins->operands[1].u.val] == (int32_t)ci &&
                            pir_op_const_int(fn, ins->operands[3], &nb) && nb > 0u) {
                            PirValueId dp = ins->operands[1].u.val;
                            if (val_off_ok[dp]) {
                                color_wt_mark_write(&wt, val_off[dp], nb);
                            }
                        } else if ((mk == PIR_STDLIB_MEM_MEMCPY || mk == PIR_STDLIB_MEM_MEMMOVE) &&
                                   ins->operand_count == 4u &&
                                   pir_op_const_int(fn, ins->operands[3], &nb) && nb > 0u) {
                            /* Check source read before recording destination write. */
                            if (ins->operands[2].kind == PIR_OPER_VAL &&
                                ins->operands[2].u.val < nvals &&
                                val_cand[ins->operands[2].u.val] == (int32_t)ci) {
                                PirValueId sp = ins->operands[2].u.val;
                                if (!val_off_ok[sp] ||
                                    !color_wt_range_written(&wt, val_off[sp], nb)) {
                                    gen_b = true;
                                }
                            }
                            if (ins->operands[1].kind == PIR_OPER_VAL &&
                                ins->operands[1].u.val < nvals &&
                                val_cand[ins->operands[1].u.val] == (int32_t)ci) {
                                PirValueId dp = ins->operands[1].u.val;
                                if (val_off_ok[dp]) {
                                    color_wt_mark_write(&wt, val_off[dp], nb);
                                }
                            }
                        } else if (mk == PIR_STDLIB_MEM_MEMCMP && ins->operand_count == 4u &&
                                   pir_op_const_int(fn, ins->operands[3], &nb) && nb > 0u) {
                            for (uint32_t ai = 1u; ai <= 2u; ++ai) {
                                if (ins->operands[ai].kind == PIR_OPER_VAL &&
                                    ins->operands[ai].u.val < nvals &&
                                    val_cand[ins->operands[ai].u.val] == (int32_t)ci) {
                                    PirValueId ap = ins->operands[ai].u.val;
                                    if (!val_off_ok[ap] ||
                                        !color_wt_range_written(&wt, val_off[ap], nb)) {
                                        gen_b = true;
                                    }
                                }
                            }
                        } else if (color_call_is_bzero(mod, ins) &&
                                   ins->operands[1].kind == PIR_OPER_VAL &&
                                   ins->operands[1].u.val < nvals &&
                                   val_cand[ins->operands[1].u.val] == (int32_t)ci &&
                                   pir_op_const_int(fn, ins->operands[2], &nb) && nb > 0u) {
                            PirValueId dp = ins->operands[1].u.val;
                            if (val_off_ok[dp]) {
                                color_wt_mark_write(&wt, val_off[dp], nb);
                            }
                        } else {
                            if (!wt.full) gen_b = true;
                        }
                    } else {
                        if (!wt.full) gen_b = true;
                    }
                }

                killed[b]     = wt.full;
                upward_use[b] = gen_b;
                if (track_intra) {
                    ft_arr[b] = (ft <= lt) ? ft : 0u;
                    lt_arr[b] = (ft <= lt) ? lt : UINT32_MAX;
                }
            }

            memcpy(live_in, upward_use, nblks * sizeof(bool));
            memset(live_out, 0, nblks * sizeof(bool));
            for (;;) {
                bool chg = false;
                for (uint32_t ri = cfg.rpo_len; ri-- > 0u; ) {
                    PirBlockId b = cfg.rpo[ri];
                    bool lo = false;
                    for (uint32_t si = 0u; si < cfg.succs[b].len; ++si) {
                        PirBlockId sb = cfg.succs[b].data[si];
                        if (sb < nblks && live_in[sb]) { lo = true; break; }
                    }
                    bool lin = upward_use[b] || (lo && !killed[b]);
                    if (lo != live_out[b] || lin != live_in[b]) {
                        live_out[b] = lo;
                        live_in[b]  = lin;
                        chg = true;
                    }
                }
                if (!chg) break;
            }

            for (uint32_t b = 0u; b < nblks; ++b) {
                bool touched = color_bs_test(ubs, b);
                if (touched || (fwd[b] && (live_in[b] || live_out[b]))) {
                    color_bs_set(lbs, b);
                    if (track_intra) {
                        size_t idx = (size_t)ci * (size_t)nblks + (size_t)b;
                        if (touched) {
                            blk_lo[idx] = live_in[b]  ? 0u         : ft_arr[b];
                            blk_hi[idx] = live_out[b] ? UINT32_MAX : lt_arr[b];
                        } else {
                            blk_lo[idx] = 0u;
                            blk_hi[idx] = UINT32_MAX;
                        }
                    }
                }
            }
        }
        eligible[nelig++] = ci;
    }

    free(ft_arr);
    free(lt_arr);
    free(wl);
    free(live_out);
    free(live_in);
    free(killed);
    free(upward_use);
    free(fwd);
    free(pure_exit);
    free(blk_pure);
    free(use_counts);
    pir_cfg_destroy(&cfg);
    free(use_bs);
    free(val_off_ok);
    free(val_off);
    free(val_cand);

    if (nelig < 2u) {
        free(blk_hi);
        free(blk_lo);
        free(live_bs);
        return false;
    }

    /* Build exact symmetric interference graph across eligible candidates. */
    uint64_t interf[COLOR_MAX_ALLOCAS][COLOR_CAND_WORDS];
    memset(interf, 0, sizeof(interf));
    for (uint32_t i = 0u; i < nelig; ++i) {
        uint32_t ca = eligible[i];
        const uint64_t *lbs_a = &live_bs[(size_t)ca * bwords];
        for (uint32_t j = i + 1u; j < nelig; ++j) {
            uint32_t cb = eligible[j];
            const uint64_t *lbs_b = &live_bs[(size_t)cb * bwords];
            bool ov = false;
            for (uint32_t w = 0u; w < bwords && !ov; ++w) {
                uint64_t shared = lbs_a[w] & lbs_b[w];
                if (shared == 0u) continue;
                if (!track_intra) {
                    ov = true;
                    break;
                }
                while (shared != 0u) {
                    uint32_t bit = color_ctz64(shared);
                    shared &= (shared - UINT64_C(1));
                    uint32_t b = (w << 6u) | bit;
                    size_t idx_a = (size_t)ca * (size_t)nblks + (size_t)b;
                    size_t idx_b = (size_t)cb * (size_t)nblks + (size_t)b;
                    if (blk_lo[idx_a] <= blk_hi[idx_b] && blk_lo[idx_b] <= blk_hi[idx_a]) {
                        ov = true;
                        break;
                    }
                }
            }
            if (ov) {
                color_bs_set(interf[ca], cb);
                color_bs_set(interf[cb], ca);
            }
        }
    }

    free(blk_hi);
    free(blk_lo);
    free(live_bs);

    /* Deterministic insertion sort: largest allocas first, tie-break by entry_pos ascending. */
    for (uint32_t i = 1u; i < nelig; ++i) {
        uint32_t key = eligible[i];
        uint32_t j = i;
        while (j > 0u) {
            uint32_t prev = eligible[j - 1u];
            bool swap = (cands[key].size > cands[prev].size) ||
                        (cands[key].size == cands[prev].size &&
                         cands[key].entry_pos < cands[prev].entry_pos);
            if (!swap) break;
            eligible[j] = prev;
            j--;
        }
        eligible[j] = key;
    }

    uint64_t color_members[COLOR_MAX_ALLOCAS][COLOR_CAND_WORDS];
    memset(color_members, 0, sizeof(color_members));
    uint32_t color_rep[COLOR_MAX_ALLOCAS];
    uint64_t color_sz[COLOR_MAX_ALLOCAS];
    uint32_t color_al[COLOR_MAX_ALLOCAS];
    uint32_t color_cnt[COLOR_MAX_ALLOCAS];
    int32_t  cand_color[COLOR_MAX_ALLOCAS];
    for (uint32_t i = 0u; i < ncands; ++i) cand_color[i] = -1;

    uint32_t ncolors = 0u;
    bool any_merged = false;
    for (uint32_t ei = 0u; ei < nelig; ++ei) {
        uint32_t ci = eligible[ei];
        uint32_t chosen = ncolors;
        for (uint32_t c = 0u; c < ncolors; ++c) {
            if (color_bs_disjoint(color_members[c], interf[ci], COLOR_CAND_WORDS)) {
                chosen = c;
                break;
            }
        }
        if (chosen == ncolors) {
            color_rep[ncolors] = ci;
            color_sz[ncolors]  = cands[ci].size;
            color_al[ncolors]  = cands[ci].align;
            color_cnt[ncolors] = 1u;
            color_bs_set(color_members[ncolors], ci);
            cand_color[ci] = (int32_t)ncolors;
            ncolors++;
        } else {
            color_bs_set(color_members[chosen], ci);
            if (cands[ci].size > color_sz[chosen]) color_sz[chosen] = cands[ci].size;
            if (cands[ci].align > color_al[chosen]) color_al[chosen] = cands[ci].align;
            if (cands[ci].entry_pos < cands[color_rep[chosen]].entry_pos) {
                color_rep[chosen] = ci;
            }
            color_cnt[chosen]++;
            cand_color[ci] = (int32_t)chosen;
            any_merged = true;
        }
    }

    if (!any_merged) return false;

    PirValueId *alias = (PirValueId *)malloc(nvals * sizeof(PirValueId));
    bool       *drop  = (bool *)calloc(fn->insts.len, sizeof(bool));
    if (!alias || !drop) abort();
    for (uint32_t v = 0u; v < nvals; ++v) alias[v] = PIR_INVALID_ID;

    for (uint32_t c = 0u; c < ncolors; ++c) {
        if (color_cnt[c] < 2u) continue;
        uint32_t rep = color_rep[c];
        fn->insts.data[cands[rep].iid].imm_u64 = color_sz[c];
        fn->insts.data[cands[rep].iid].align   = color_al[c];
        for (uint32_t i = 0u; i < ncands; ++i) {
            if (cand_color[i] == (int32_t)c && i != rep) {
                alias[cands[i].val] = cands[rep].val;
                drop[cands[i].iid]  = true;
            }
        }
    }

    pir_fn_apply_val_alias(fn, alias, nvals);
    PirBlock *eb = &fn->blocks.data[0];
    uint32_t out_j = 0u;
    for (uint32_t j = 0u; j < eb->insts.len; ++j) {
        PirInstId iid = eb->insts.data[j];
        if (iid < fn->insts.len && drop[iid]) continue;
        eb->insts.data[out_j++] = iid;
    }
    eb->insts.len = out_j;

    free(drop);
    free(alias);
    return true;
}

bool pir_opt_mem2reg_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target, bool o3) {
    if (fn->blocks.len == 0u) return false;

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

    bool has_rt = pir_fn_has_returns_twice(mod, fn);

    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;
    bool changed = run_sroa(mod, fn, ptr_bytes, target, o3, has_rt);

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
        return changed;
    }

    PirCfg cfg;
    pir_cfg_build(&cfg, fn);

    bool     *abn_blk       = NULL;
    bool     *rt_blk        = NULL;
    uint32_t *rt_first_inst = NULL;
    if (has_rt) {
        abn_blk       = (bool *)malloc(fn->blocks.len * sizeof(bool));
        rt_blk        = (bool *)malloc(fn->blocks.len * sizeof(bool));
        rt_first_inst = (uint32_t *)malloc(fn->blocks.len * sizeof(uint32_t));
        if (!abn_blk || !rt_blk || !rt_first_inst) abort();
        compute_rt_abn_blocks(mod, fn, &cfg, abn_blk, rt_blk, rt_first_inst);
    }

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
        changed = true;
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

    /* Promote hot scalar allocas whose address only escapes to 1..4 provably-safe
     * calls by splitting direct accesses onto a non-escaping shadow alloca. */
    if (!has_rt && promote_cold_escape_scalars(mod, fn, &cfg, ptr_bytes)) {
        changed = true;
        nvals = fn->values.len;
        free(val_to_slot);
        val_to_slot = (int32_t *)malloc(nvals * sizeof(int32_t));
        if (!val_to_slot) abort();
        for (uint32_t v = 0u; v < nvals; ++v) val_to_slot[v] = -1;
        cands.len = 0u;
        const PirBlock *entry_ref = &fn->blocks.data[0];
        for (uint32_t j = 0u; j < entry_ref->insts.len; ++j) {
            PirInstId iid = entry_ref->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op != PIR_OP_ALLOCA_PTR || ins->results[0] == PIR_INVALID_ID) continue;
            Mem2RegSlot s;
            memset(&s, 0, sizeof(s));
            s.alloca_val  = ins->results[0];
            s.alloc_size  = ins->imm_u64;
            s.promotable  = true;
            s.zero_val    = PIR_INVALID_ID;
            s.dbg_var     = PIR_INVALID_ID;
            val_to_slot[s.alloca_val] = (int32_t)cands.len;
            PIR_VEC_PUSH(&cands, s);
        }
    }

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

            if (!cfg.reachable[b] ||
                (has_rt && (abn_blk[b] || (rt_blk[b] && j > rt_first_inst[b])))) {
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
        free(abn_blk);
        free(rt_blk);
        free(rt_first_inst);
        pir_cfg_destroy(&cfg);
        PIR_VEC_FREE(&cands);
        free(val_to_slot);
        if (color_disjoint_allocas(mod, fn, target, has_rt)) {
            changed = true;
        }
        return changed;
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
                if (y == 0u || (has_rt && abn_blk[y]) ||
                    phi_param[(size_t)s * nblks + y] != PIR_INVALID_ID) {
                    continue;
                }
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
    free(abn_blk);
    free(rt_blk);
    free(rt_first_inst);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);
    PIR_VEC_FREE(&cands);
    free(val_to_slot);
    (void)color_disjoint_allocas(mod, fn, target, has_rt);
    return true;
}

void pir_opt_mem2reg(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    (void)pir_opt_mem2reg_ex(mod, fn, target, false);
}
