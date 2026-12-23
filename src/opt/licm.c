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

static bool licm_call_is_inline_memop(const PirModule *mod, const PirFunction *fn,
                                      const PirTargetSpec *target, const PirInst *ins) {
    if (!target || !target->caps.has_fast_unaligned) {
        return false;
    }
    PirStdlibMemKind mk = pir_call_stdlib_mem_kind(mod, ins);
    if (mk != PIR_STDLIB_MEM_MEMCPY && mk != PIR_STDLIB_MEM_MEMMOVE && mk != PIR_STDLIB_MEM_MEMSET) {
        return false;
    }
    uint64_t nbytes = 0u;
    uint64_t max_b = (mk == PIR_STDLIB_MEM_MEMMOVE) ? 64u : 256u;
    if (!pir_op_const_int(fn, ins->operands[3], &nbytes) || nbytes > max_b) {
        return false;
    }
    if (mk == PIR_STDLIB_MEM_MEMSET && !pir_op_const_int(fn, ins->operands[2], NULL)) {
        return false;
    }
    return true;
}

static uint32_t loop_scan_effects(const PirModule *mod, const PirFunction *fn,
                                  const PirTargetSpec *target, const PirLoop *lp) {
    uint32_t eff = PIR_EFF_NONE;
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t ie = pir_inst_effects(mod, fn, ins);
            if ((ie & PIR_EFF_REAL_CALL) != 0u && licm_call_is_inline_memop(mod, fn, target, ins)) {
                ie &= ~(uint32_t)PIR_EFF_REAL_CALL;
            }
            eff |= ie;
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

typedef struct {
    bool    *non_esc;
    uint32_t cap;
} LicmNonEsc;

static PirAliasResult licm_alias_query_info(const PirModule *mod,
                                            const LicmNonEsc *non_esc,
                                            PirOperand p1, const PirPtrInfo *a, uint32_t sz1,
                                            PirOperand p2, const PirPtrInfo *b, uint32_t sz2,
                                            uint8_t ptr_bytes) {
    PirAliasResult ar = pir_alias_query_cached(mod, p1, a, sz1, p2, b, sz2, ptr_bytes);
    if (ar != PIR_ALIAS_MAY || !non_esc || !non_esc->non_esc) return ar;
    if (a->kind == PIR_PTR_ALLOCA && a->obj_id < non_esc->cap && non_esc->non_esc[a->obj_id] &&
        !(b->kind == PIR_PTR_ALLOCA && b->obj_id == a->obj_id)) {
        return PIR_ALIAS_NO;
    }
    if (b->kind == PIR_PTR_ALLOCA && b->obj_id < non_esc->cap && non_esc->non_esc[b->obj_id] &&
        !(a->kind == PIR_PTR_ALLOCA && a->obj_id == b->obj_id)) {
        return PIR_ALIAS_NO;
    }
    return ar;
}

static PirAliasResult licm_alias_query(const PirModule *mod, const PirFunction *fn,
                                       const LicmNonEsc *non_esc,
                                       PirOperand p1, uint32_t sz1,
                                       PirOperand p2, uint32_t sz2, uint8_t ptr_bytes) {
    if (p1.kind == PIR_OPER_VAL && p2.kind == PIR_OPER_VAL && p1.u.val == p2.u.val) {
        return (sz1 == sz2) ? PIR_ALIAS_MUST : PIR_ALIAS_MAY;
    }
    PirPtrInfo a = pir_alias_decompose(fn, p1, ptr_bytes);
    PirPtrInfo b = pir_alias_decompose(fn, p2, ptr_bytes);
    return licm_alias_query_info(mod, non_esc, p1, &a, sz1, p2, &b, sz2, ptr_bytes);
}

static bool licm_blk_has_call_barrier_or_stackrestore(const PirModule *mod, const PirFunction *fn,
                                                      PirBlockId b, uint32_t start_j) {
    const PirBlock *blk = &fn->blocks.data[b];
    for (uint32_t j = start_j; j < blk->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (ins->op == PIR_OP_STACKRESTORE ||
            (pir_inst_effects(mod, fn, ins) & (PIR_EFF_REAL_CALL | PIR_EFF_MEM_BARRIER)) != 0u) {
            return true;
        }
    }
    return false;
}

static bool licm_no_call_between_dom_and_loop(const PirModule *mod, const PirFunction *fn,
                                              const PirCfg *cfg, const PirLoop *lp,
                                              PirBlockId dom_blk, uint32_t dom_inst_idx) {
    if (licm_blk_has_call_barrier_or_stackrestore(mod, fn, dom_blk, dom_inst_idx + 1u)) {
        return false;
    }
    uint32_t nb = fn->blocks.len;
    bool *vis = (bool *)calloc(nb, sizeof(bool));
    PirBlockId *stk = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    if (!vis || !stk) abort();
    uint32_t top = 0u;
    vis[dom_blk] = true;

    /* Reverse-DFS from outside-loop reachable predecessors of lp->header, stopping at dom_blk. */
    PirBlockId h = lp->header;
    for (uint32_t pi = 0u; pi < cfg->preds[h].len; ++pi) {
        PirBlockId p = cfg->preds[h].data[pi];
        if (p >= nb || !cfg->reachable[p]) continue;
        if (p < lp->num_blocks && lp->in_loop[p]) continue;
        if (!vis[p]) {
            vis[p] = true;
            stk[top++] = p;
        }
    }

    bool safe = true;
    while (top > 0u && safe) {
        PirBlockId cur = stk[--top];
        if (licm_blk_has_call_barrier_or_stackrestore(mod, fn, cur, 0u)) {
            safe = false;
            break;
        }
        for (uint32_t pi = 0u; pi < cfg->preds[cur].len; ++pi) {
            PirBlockId p = cfg->preds[cur].data[pi];
            if (p >= nb || !cfg->reachable[p]) continue;
            if (!vis[p]) {
                vis[p] = true;
                stk[top++] = p;
            }
        }
    }
    free(stk);
    free(vis);
    return safe;
}

static bool licm_bounded_u64_max(const PirFunction *fn, PirOperand op,
                                 uint32_t depth, uint64_t *out_max) {
    if (depth > 8u) return false;
    PirType op_ty = (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len)
                    ? fn->values.data[op.u.val].type
                    : op.type;
    uint32_t bits = pir_scalar_int_bits(op_ty);
    if (bits == 0u || bits > 64u) return false;
    uint64_t mask = pir_mask_bits(bits);

    uint64_t cval = 0u;
    if (pir_op_const_int(fn, op, &cval)) {
        *out_max = cval & mask;
        return true;
    }
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) {
        if (bits == 8u) {
            *out_max = mask;
            return true;
        }
        return false;
    }
    const PirInst *ins = &fn->insts.data[did];
    if (ins->op == PIR_OP_COPY && ins->operand_count >= 1u) {
        return licm_bounded_u64_max(fn, ins->operands[0], depth + 1u, out_max);
    }
    if (ins->op == PIR_OP_ZEXT && ins->operand_count == 1u) {
        PirType sty = (ins->operands[0].kind == PIR_OPER_VAL &&
                       ins->operands[0].u.val < fn->values.len)
                      ? fn->values.data[ins->operands[0].u.val].type
                      : ins->operands[0].type;
        uint32_t sbits = pir_scalar_int_bits(sty);
        if (sbits == 0u || sbits >= bits) return false;
        uint64_t smax = pir_mask_bits(sbits);
        uint64_t inner = 0u;
        if (licm_bounded_u64_max(fn, ins->operands[0], depth + 1u, &inner) && inner < smax) {
            smax = inner;
        }
        *out_max = smax;
        return true;
    }
    if (ins->op == PIR_OP_SEXT && ins->operand_count == 1u) {
        PirType sty = (ins->operands[0].kind == PIR_OPER_VAL &&
                       ins->operands[0].u.val < fn->values.len)
                      ? fn->values.data[ins->operands[0].u.val].type
                      : ins->operands[0].type;
        uint32_t sbits = pir_scalar_int_bits(sty);
        if (sbits == 0u || sbits >= bits) return false;
        uint64_t inner = 0u;
        /* Sign extension is non-negative and value-preserving iff sign bit of source is 0. */
        if (licm_bounded_u64_max(fn, ins->operands[0], depth + 1u, &inner) &&
            inner < (UINT64_C(1) << (sbits - 1u))) {
            *out_max = inner;
            return true;
        }
        return false;
    }
    if (ins->op == PIR_OP_AND && ins->operand_count == 2u) {
        uint64_t a_max = 0u, b_max = 0u;
        bool a_ok = licm_bounded_u64_max(fn, ins->operands[0], depth + 1u, &a_max);
        bool b_ok = licm_bounded_u64_max(fn, ins->operands[1], depth + 1u, &b_max);
        if (a_ok && b_ok) {
            *out_max = (a_max < b_max) ? a_max : b_max;
            return true;
        }
        if (a_ok) { *out_max = a_max; return true; }
        if (b_ok) { *out_max = b_max; return true; }
        return false;
    }
    if (ins->op == PIR_OP_SHR && ins->operand_count == 2u) {
        uint64_t sh = 0u;
        if (!pir_op_const_int(fn, ins->operands[1], &sh)) return false;
        if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) == 0u) {
            sh &= (uint64_t)(bits - 1u);
        }
        if (sh == 0u || sh >= bits) return false;
        uint64_t inner = mask;
        if (!licm_bounded_u64_max(fn, ins->operands[0], depth + 1u, &inner)) {
            inner = mask;
        }
        *out_max = (inner & mask) >> sh;
        return true;
    }
    if (ins->op == PIR_OP_REM_U && ins->operand_count == 2u) {
        uint64_t d = 0u;
        if (pir_op_const_int(fn, ins->operands[1], &d)) {
            d &= mask;
            if (d > 0u) {
                *out_max = d - 1u;
                return true;
            }
        }
        return false;
    }
    if ((ins->op == PIR_OP_ADD || ins->op == PIR_OP_OR) && ins->operand_count == 2u) {
        uint64_t a_max = 0u, b_max = 0u;
        if (licm_bounded_u64_max(fn, ins->operands[0], depth + 1u, &a_max) &&
            licm_bounded_u64_max(fn, ins->operands[1], depth + 1u, &b_max) &&
            a_max <= mask - b_max) {
            *out_max = a_max + b_max;
            return true;
        }
        return false;
    }
    if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u) {
        uint64_t t_max = 0u, f_max = 0u;
        if (licm_bounded_u64_max(fn, ins->operands[1], depth + 1u, &t_max) &&
            licm_bounded_u64_max(fn, ins->operands[2], depth + 1u, &f_max)) {
            *out_max = (t_max > f_max) ? t_max : f_max;
            return true;
        }
        return false;
    }
    if (bits == 8u) {
        *out_max = mask;
        return true;
    }
    return false;
}

static bool licm_bounded_global_ptr_in_bounds(const PirFunction *fn, const PirTargetSpec *target,
                                              PirOperand ptr, const char *expected_global,
                                              uint64_t gsz, uint32_t ga,
                                              uint32_t sz, uint32_t req_align) {
    if (req_align > 1u && ga < req_align) return false;

    uint32_t ptr_bits = (uint32_t)target->ptr_bytes * 8u;
    if (ptr_bits == 0u || ptr_bits > 64u) return false;
    uint64_t ptr_mask = pir_mask_bits(ptr_bits);

    /* Peel copies/bitcasts and any outer non-negative constant ptr_add (e.g. struct field). */
    uint64_t extra_off = 0u;
    PirOperand cur = ptr;
    const PirInst *pa = NULL;
    for (uint32_t depth = 0u; depth < 8u; ++depth) {
        if (cur.kind != PIR_OPER_VAL || cur.u.val >= fn->values.len) return false;
        PirInstId did = fn->values.data[cur.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
        const PirInst *ins = &fn->insts.data[did];
        if ((ins->op == PIR_OP_COPY || ins->op == PIR_OP_BITCAST) && ins->operand_count >= 1u) {
            cur = ins->operands[0];
            continue;
        }
        if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
            uint32_t obits = pir_scalar_int_bits(ins->ty);
            if (obits != ptr_bits) return false;
            uint64_t c_u64 = 0u;
            if (pir_op_const_int(fn, ins->operands[1], &c_u64)) {
                int64_t c_s64 = pir_sext_bits(c_u64, obits);
                if (c_s64 < 0 || (uint64_t)c_s64 > gsz - extra_off) return false;
                extra_off += (uint64_t)c_s64;
                cur = ins->operands[0];
                continue;
            }
            pa = ins;
            break;
        }
        return false;
    }
    if (!pa) return false;

    PirPtrInfo bpi = pir_alias_decompose(fn, pa->operands[0], target->ptr_bytes);
    if (bpi.kind != PIR_PTR_GLOBAL || !bpi.has_offset || bpi.offset < 0 || !bpi.global_name) {
        return false;
    }
    if (expected_global && strcmp(bpi.global_name, expected_global) != 0) {
        return false;
    }
    uint64_t base_off = (uint64_t)bpi.offset;
    if (base_off > gsz || extra_off > gsz - base_off) return false;
    uint64_t const_off = base_off + extra_off;
    if (req_align > 1u && (const_off % req_align) != 0u) return false;

    /* Analyze variable byte offset: idx, shl(idx, k), or mul(idx, const_stride). */
    PirOperand off_op = pa->operands[1];
    uint64_t max_byte_off = 0u;
    uint64_t stride_align = 1u;
    bool matched_scaled = false;

    if (off_op.kind == PIR_OPER_VAL && off_op.u.val < fn->values.len) {
        PirInstId oid = fn->values.data[off_op.u.val].def_inst;
        if (oid != PIR_INVALID_ID && oid < fn->insts.len) {
            const PirInst *oins = &fn->insts.data[oid];
            if (oins->op == PIR_OP_SHL && oins->operand_count == 2u &&
                pir_type_eq(oins->ty, pa->ty)) {
                uint64_t sh = 0u;
                if (pir_op_const_int(fn, oins->operands[1], &sh)) {
                    if ((oins->flags & (PIR_FLAG_TRAP | PIR_FLAG_UNSAFE)) == 0u) {
                        sh &= (uint64_t)(ptr_bits - 1u);
                    }
                    if (sh >= 1u && sh <= 4u && sh < ptr_bits) {
                        uint64_t max_idx = 0u;
                        if (!licm_bounded_u64_max(fn, oins->operands[0], 0u, &max_idx)) {
                            return false;
                        }
                        if (max_idx > (ptr_mask >> sh)) return false;
                        max_byte_off   = max_idx << sh;
                        stride_align   = UINT64_C(1) << sh;
                        matched_scaled = true;
                    }
                }
            } else if (oins->op == PIR_OP_MUL && oins->operand_count == 2u &&
                       pir_type_eq(oins->ty, pa->ty)) {
                uint64_t sc = 0u;
                PirOperand idx_op;
                bool has_sc = false;
                if (pir_op_const_int(fn, oins->operands[1], &sc)) {
                    sc &= ptr_mask;
                    idx_op = oins->operands[0];
                    has_sc = true;
                } else if (pir_op_const_int(fn, oins->operands[0], &sc)) {
                    sc &= ptr_mask;
                    idx_op = oins->operands[1];
                    has_sc = true;
                }
                if (has_sc && sc > 1u && sc <= 65536u) {
                    uint64_t max_idx = 0u;
                    if (!licm_bounded_u64_max(fn, idx_op, 0u, &max_idx)) {
                        return false;
                    }
                    if (max_idx > ptr_mask / sc) return false;
                    max_byte_off   = max_idx * sc;
                    stride_align   = sc;
                    matched_scaled = true;
                }
            }
        }
    }

    if (!matched_scaled) {
        if (!licm_bounded_u64_max(fn, off_op, 0u, &max_byte_off)) {
            return false;
        }
        stride_align = 1u;
    }

    if (req_align > 1u && (stride_align % req_align) != 0u) return false;
    return max_byte_off <= gsz - const_off &&
           (uint64_t)sz <= gsz - const_off - max_byte_off;
}

static bool licm_ptr_is_deref_safe(const PirModule *mod, const PirFunction *fn,
                                   const PirTargetSpec *target, const PirCfg *cfg,
                                   const PirDom *dom, const PirLoop *lp,
                                   PirBlockId at_blk, PirOperand ptr,
                                   uint32_t sz, uint32_t align) {
    uint32_t req_align = (align > 0u) ? align : sz;
    PirPtrInfo pi = pir_alias_decompose(fn, ptr, target->ptr_bytes);
    if (pi.kind == PIR_PTR_GLOBAL && pi.global_name) {
        uint32_t gi = pir_mod_find_global_by_name(mod, pi.global_name, pi.obj_id, NULL);
        if (gi < mod->globals.len) {
            const PirGlobal *g = &mod->globals.data[gi];
            if (g->linkage != PIR_LINK_EXTERN && !g->is_weak_extern &&
                g->seg != PIR_GSEG_TLS) {
                PirTypeLayout gly;
                memset(&gly, 0, sizeof(gly));
                gly.align = 1u;
                if (g->has_type) gly = pir_type_layout(mod, target, g->type);
                uint64_t gsz = g->flat_size > 0u ? g->flat_size : gly.size;
                uint32_t ga  = g->align ? g->align : gly.align;
                if (gsz > 0u) {
                    if (pi.has_offset && pi.offset >= 0 &&
                        (uint64_t)pi.offset <= gsz &&
                        (uint64_t)sz <= gsz - (uint64_t)pi.offset &&
                        (req_align <= 1u ||
                         (ga >= req_align && ((uint64_t)pi.offset % req_align) == 0u))) {
                        return true;
                    }
                    if (!pi.has_offset &&
                        licm_bounded_global_ptr_in_bounds(fn, target, ptr, pi.global_name,
                                                          gsz, ga, sz, req_align)) {
                        return true;
                    }
                }
            }
        }
    }
    if (pi.kind == PIR_PTR_ALLOCA && pi.has_offset && pi.offset >= 0 &&
        pi.obj_id < fn->insts.len && fn->insts.data[pi.obj_id].op == PIR_OP_ALLOCA_PTR) {
        const PirInst *al = &fn->insts.data[pi.obj_id];
        uint32_t al_align = al->align ? al->align : 1u;
        if ((uint64_t)pi.offset <= al->imm_u64 &&
            (uint64_t)sz <= al->imm_u64 - (uint64_t)pi.offset &&
            (req_align <= 1u ||
             (al_align >= req_align && ((uint64_t)pi.offset % req_align) == 0u)) &&
            alloca_init_dominates(fn, dom, at_blk, pi.obj_id,
                                  (uint64_t)pi.offset, sz, target->ptr_bytes)) {
            return true;
        }
    }
    /* A pointer already non-volatile loaded or stored in a strictly dominating block with
     * >= size and compatible alignment is proven dereferenceable and initialized if no call
     * or stackrestore can occur between that access and the loop entry. */
    if (cfg && lp && at_blk > 0u && at_blk < dom->num_blocks) {
        PirBlockId d = dom->idom[at_blk];
        for (uint32_t steps = 0u; d != PIR_INVALID_ID && d < fn->blocks.len && d != at_blk &&
             steps < fn->blocks.len; ++steps) {
            const PirBlock *dblk = &fn->blocks.data[d];
            for (uint32_t j = 0u; j < dblk->insts.len; ++j) {
                const PirInst *q = &fn->insts.data[dblk->insts.data[j]];
                if ((q->op != PIR_OP_LOAD && q->op != PIR_OP_STORE) ||
                    (q->flags & PIR_FLAG_VOLATILE) != 0u) {
                    continue;
                }
                uint32_t qsz = pir_type_bits(q->ty, target->ptr_bytes) / 8u;
                if (qsz < sz) continue;
                if (align > 1u && (q->align < align || (q->align % align) != 0u)) continue;
                PirOperand qptr = (q->op == PIR_OP_LOAD) ? q->operands[0] : q->operands[1];
                bool same_ptr = pir_operand_eq_exact(ptr, qptr);
                if (!same_ptr && pi.kind != PIR_PTR_UNKNOWN && pi.has_offset) {
                    PirPtrInfo qi = pir_alias_decompose(fn, qptr, target->ptr_bytes);
                    if (qi.has_offset && pi.offset == qi.offset &&
                        pir_alias_compare_bases(mod, &pi, &qi) == PIR_BASE_SAME) {
                        same_ptr = true;
                    }
                }
                if (same_ptr && licm_no_call_between_dom_and_loop(mod, fn, cfg, lp, d, j)) {
                    return true;
                }
            }
            if (d == 0u || dom->idom[d] == d) break;
            d = dom->idom[d];
        }
    }
    return false;
}

static bool licm_mem_inst_folds_disp(const PirTargetSpec *target, const PirInst *u, int64_t off) {
    uint8_t ptr_b = target ? target->ptr_bytes : 8u;
    uint32_t mem_bytes = pir_type_bits(u->ty, ptr_b) / 8u;
    bool is_fp = pir_type_is_float(u->ty) || u->ty.kind == PIR_TYPE_VECTOR;
    uint16_t as = (u->op == PIR_OP_STORE && u->operand_count >= 2u)
                  ? u->operands[1].type.addrspace
                  : (u->operand_count >= 1u ? u->operands[0].type.addrspace : 0u);
    return pir_target_mem_disp_fits(target, off, mem_bytes, is_fp, u->align, as);
}

/* True if `rv` (result of `ptr_add(base, off)`) is only consumed by memory accesses
 * (or foldable ptr_add chains) where `off` folds into the target addressing mode for free. */
static bool licm_val_uses_fold_disp(const PirFunction *fn, const PirTargetSpec *target,
                                    PirValueId rv, int64_t off, bool allow_var_ptr_add) {
    if (rv == PIR_INVALID_ID || rv >= fn->values.len) return false;
    if (off < -(INT64_C(1) << 28) || off > (INT64_C(1) << 28)) return false;
    bool has_bid = pir_target_has_base_index_disp_mem(target);
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *u = &fn->insts.data[blk->insts.data[j]];
            if (u->op == PIR_OP_DBG_DECLARE || u->op == PIR_OP_DBG_VALUE) continue;
            uint32_t nt = pir_inst_target_count(u);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(u, ti);
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val == rv) {
                        return false;
                    }
                }
            }
            for (uint32_t k = 0u; k < u->operand_count; ++k) {
                if (u->operands[k].kind != PIR_OPER_VAL || u->operands[k].u.val != rv) continue;
                if (u->op == PIR_OP_LOAD && k == 0u) {
                    if (!licm_mem_inst_folds_disp(target, u, off)) return false;
                } else if (u->op == PIR_OP_STORE && k == 1u) {
                    if (!licm_mem_inst_folds_disp(target, u, off)) return false;
                } else if (u->op == PIR_OP_PTR_ADD && k == 0u && u->operand_count == 2u) {
                    int64_t off2 = 0;
                    if (pir_ptr_add_const_offset(u, &off2)) {
                        if ((off2 > 0 && off > INT64_MAX - off2) ||
                            (off2 < 0 && off < INT64_MIN - off2)) {
                            return false;
                        }
                        int64_t sum = off + off2;
                        if (sum < -2048 || sum > 2047) {
                            if (!has_bid || sum < -(INT64_C(1) << 28) || sum > (INT64_C(1) << 28)) {
                                return false;
                            }
                        }
                    } else if (!allow_var_ptr_add || !has_bid) {
                        return false;
                    }
                } else {
                    return false;
                }
            }
        }
    }
    return true;
}

static bool licm_is_free_disp_ptr_add(const PirFunction *fn, const PirTargetSpec *target,
                                      const PirInst *ins) {
    int64_t off = 0;
    if (!pir_ptr_add_const_offset(ins, &off)) return false;
    return licm_val_uses_fold_disp(fn, target, ins->results[0], off, true);
}

/* Precompute for every ValueId defined by a constant-offset ptr_add whether all uses
 * fold its displacement for free (matching licm_val_uses_fold_disp(..., true)).
 * Values: 0 = no, 1 = yes, 2 = mutated/unknown (fall back to licm_is_free_disp_ptr_add). */
static uint8_t *licm_build_pa_all_fold(const PirFunction *fn, const PirTargetSpec *target,
                                       uint32_t *cap_out) {
    uint32_t nv = fn->values.len;
    *cap_out = nv;
    if (nv == 0u) return NULL;
    uint8_t *fold = (uint8_t *)calloc(nv, sizeof(uint8_t));
    int64_t *offs = (int64_t *)malloc(nv * sizeof(int64_t));
    if (!fold || !offs) abort();

    bool any_pa = false;
    for (uint32_t v = 0u; v < nv; ++v) {
        PirInstId did = fn->values.data[v].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) continue;
        int64_t off = 0;
        if (pir_ptr_add_const_offset(&fn->insts.data[did], &off) &&
            off >= -(INT64_C(1) << 28) && off <= (INT64_C(1) << 28)) {
            fold[v] = 1u;
            offs[v] = off;
            any_pa  = true;
        }
    }
    if (!any_pa) {
        free(offs);
        return fold;
    }

    bool has_bid = pir_target_has_base_index_disp_mem(target);
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *u = &fn->insts.data[blk->insts.data[j]];
            if (pir_inst_is_dbg(u)) continue;
            uint32_t nt = pir_inst_target_count(u);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(u, ti);
                for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                    if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
                        fold[bt->args[a].u.val] = 0u;
                    }
                }
            }
            for (uint32_t k = 0u; k < u->operand_count; ++k) {
                if (u->operands[k].kind != PIR_OPER_VAL) continue;
                PirValueId rv = u->operands[k].u.val;
                if (rv >= nv || fold[rv] == 0u) continue;
                int64_t off = offs[rv];
                if (u->op == PIR_OP_LOAD && k == 0u) {
                    if (!licm_mem_inst_folds_disp(target, u, off)) fold[rv] = 0u;
                } else if (u->op == PIR_OP_STORE && k == 1u) {
                    if (!licm_mem_inst_folds_disp(target, u, off)) fold[rv] = 0u;
                } else if (u->op == PIR_OP_PTR_ADD && k == 0u && u->operand_count == 2u) {
                    int64_t off2 = 0;
                    if (pir_ptr_add_const_offset(u, &off2)) {
                        int64_t sum = 0;
                        if (!pir_safe_add_i64(off, off2, &sum)) {
                            fold[rv] = 0u;
                        } else if (sum < -2048 || sum > 2047) {
                            if (!has_bid || sum < -(INT64_C(1) << 28) || sum > (INT64_C(1) << 28)) {
                                fold[rv] = 0u;
                            }
                        }
                    } else if (!has_bid) {
                        fold[rv] = 0u;
                    }
                } else {
                    fold[rv] = 0u;
                }
            }
        }
    }
    free(offs);
    return fold;
}

typedef struct {
    PirOperand ptr;
    PirPtrInfo info;
    uint32_t   size;
} LicmLoopStore;

typedef struct {
    LicmLoopStore *data;
    uint32_t       len;
    uint32_t       cap;
    bool           built;
} LicmLoopStoreList;

static void licm_collect_loop_stores(const PirFunction *fn, const PirTargetSpec *target,
                                     const PirLoop *lp, LicmLoopStoreList *stores) {
    stores->len = 0u;
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *st = &fn->insts.data[blk->insts.data[j]];
            if (st->op == PIR_OP_STORE) {
                LicmLoopStore ls;
                ls.ptr  = st->operands[1];
                ls.info = pir_alias_decompose(fn, st->operands[1], target->ptr_bytes);
                ls.size = pir_type_bits(st->ty, target->ptr_bytes) / 8u;
                PIR_VEC_PUSH(stores, ls);
            }
        }
    }
    stores->built = true;
}

/* True if `op` is loop-invariant or a loop-internal `ptr_add(inv_base, const_imm)`. */
static bool licm_op_is_inv_or_inv_const_pa(const PirFunction *fn, const PirLoop *lp,
                                           PirOperand op, const PirInst **out_pa) {
    if (out_pa) *out_pa = NULL;
    if (op_is_invariant(fn, lp, op)) return true;
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *pa = &fn->insts.data[did];
    int64_t off = 0;
    if (pir_ptr_add_const_offset(pa, &off) && op_is_invariant(fn, lp, pa->operands[0])) {
        if (out_pa) *out_pa = pa;
        return true;
    }
    return false;
}

static bool load_is_safe_to_hoist(const PirModule *mod, const PirFunction *fn,
                                  const PirTargetSpec *target, const PirCfg *cfg,
                                  const PirDom *dom, const PirLoop *lp,
                                  PirBlockId b, uint32_t inst_idx,
                                  const PirInst *ins, bool has_barrier,
                                  const LicmNonEsc *non_esc, LicmLoopStoreList *stores) {
    if (ins->op != PIR_OP_LOAD || (ins->flags & PIR_FLAG_VOLATILE) || has_barrier) return false;
    if (!licm_op_is_inv_or_inv_const_pa(fn, lp, ins->operands[0], NULL)) return false;

    uint32_t lsz = pir_type_bits(ins->ty, target->ptr_bytes) / 8u;
    if (lsz == 0u) return false;

    if (!stores->built) {
        licm_collect_loop_stores(fn, target, lp, stores);
    }

    /* Verify no store inside the loop may alias this load. */
    if (stores->len > 0u) {
        PirPtrInfo linfo = pir_alias_decompose(fn, ins->operands[0], target->ptr_bytes);
        for (uint32_t si = 0u; si < stores->len; ++si) {
            const LicmLoopStore *ls = &stores->data[si];
            if (licm_alias_query_info(mod, non_esc, ins->operands[0], &linfo, lsz,
                                      ls->ptr, &ls->info, ls->size,
                                      target->ptr_bytes) != PIR_ALIAS_NO) {
                return false;
            }
        }
    }

    /* Dereference safety: a header load is guaranteed to execute on loop entry only if
     * no preceding instruction in the header can trap, diverge, or exit. Otherwise, only
     * provably dereferenceable loads (known stack allocas, defined globals, or already
     * accessed along every dominating path without intervening calls) are safe to speculate. */
    if (b == lp->header) {
        const PirBlock *hblk = &fn->blocks.data[b];
        bool preceded_by_hazard = false;
        for (uint32_t k = 0u; k < inst_idx; ++k) {
            if ((pir_inst_effects(mod, fn, &fn->insts.data[hblk->insts.data[k]]) &
                 (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL)) != 0u) {
                preceded_by_hazard = true;
                break;
            }
        }
        if (!preceded_by_hazard) return true;
    }
    return licm_ptr_is_deref_safe(mod, fn, target, cfg, dom, lp, lp->header,
                                  ins->operands[0], lsz, ins->align);
}

static bool licm_has_trap_flag(uint32_t flags) {
    return (flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u;
}

static PirInstId licm_insert_before_term(PirFunction *fn, PirBlockId blk_id, PirInst new_ins) {
    uint32_t len = fn->blocks.data[blk_id].insts.len;
    uint32_t pos = (len > 0u) ? (len - 1u) : 0u;
    return pir_block_insert_inst_at(fn, blk_id, pos, new_ins);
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

static void licm_append_all_edge_args(PirModule *mod, PirInst *term, PirBlockId hdr, PirOperand arg) {
    uint32_t nt = pir_inst_target_count(term);
    for (uint32_t ti = 0u; ti < nt; ++ti) {
        PirBranchTarget *bt = pir_inst_target(term, ti);
        if (bt->target == hdr) {
            licm_append_edge_arg(mod, bt, arg);
        }
    }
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

/* Count distinct GP/pointer or FP/vector values live into lp (defined outside lp and
 * used inside lp) plus matching header block parameters, to cap hoisting pressure. */
static uint32_t licm_count_loop_pressure(const PirFunction *fn, const PirLoop *lp, bool count_fp) {
    uint32_t nv = fn->values.len;
    bool *seen = (bool *)calloc(nv > 0u ? nv : 1u, sizeof(bool));
    if (!seen) abort();
    uint32_t cnt = 0u;
    const PirBlock *hblk = &fn->blocks.data[lp->header];
    for (uint32_t p = 0u; p < hblk->params.len; ++p) {
        PirValueId pv = hblk->params.data[p];
        if (pv >= nv || seen[pv]) continue;
        bool is_fp = pir_type_is_float(fn->values.data[pv].type) ||
                     fn->values.data[pv].type.kind == PIR_TYPE_VECTOR;
        if (is_fp == count_fp) {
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
                bool is_fp = pir_type_is_float(fn->values.data[v].type) ||
                             fn->values.data[v].type.kind == PIR_TYPE_VECTOR;
                if (is_fp != count_fp) continue;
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

static uint32_t licm_count_loop_gp_pressure(const PirFunction *fn, const PirLoop *lp) {
    return licm_count_loop_pressure(fn, lp, false);
}

/* True if `lp` contains another ptr_add with the same invariant `base_op` (e.g. unrolled
 * accesses a[v+1], a[v+2], a[v+3], a[v+4]), so sharing an in-loop base+var*scale saves N-1 regs. */
static bool licm_loop_has_sibling_base_ptr_add(const PirFunction *fn, const PirLoop *lp,
                                               PirInstId self_iid, PirOperand base_op) {
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId oiid = blk->insts.data[j];
            if (oiid == self_iid) continue;
            const PirInst *o = &fn->insts.data[oiid];
            if (o->op == PIR_OP_PTR_ADD && o->operand_count == 2u &&
                pir_operand_eq_exact(o->operands[0], base_op)) {
                return true;
            }
        }
    }
    return false;
}

/* Loop-Invariant Base Splitting:
 * Split ptr_add(base, (inv + var) [<< k | * inv_S]) into:
 *   - When `inv` is a constant whose scaled byte displacement folds for free into target
 *     load/store addressing modes (always on x86/non-scaled-index RISC, or when multiple
 *     offsets share `base` / GP pressure is high on scaled-index RISC like ARM64/Thumb-2):
 *       in-loop: base_var = ptr_add(base, var [<< k | * S])
 *       in-loop: res      = ptr_add(base_var, const_disp)
 *     so GVN CSEs `base_var` across unrolled accesses and ZERO extra base pointers stay
 *     live across the loop!
 *   - Otherwise:
 *       preheader: inv_base = ptr_add(base, inv [<< k | * inv_S])
 *       in-loop:   res      = ptr_add(inv_base, var [<< k | * inv_S]) */
static bool licm_try_split_inv_base(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                                    const PirCfg *cfg, PirLoop *lp, PirBlockId b,
                                    uint32_t *j_io, uint32_t *split_count_io,
                                    LicmNonEsc *non_esc, bool *rebuilt_needed) {
    bool tight_gp = (target && target->caps.alloc_gpr > 0u && target->caps.alloc_gpr <= 10u);
    PirInstId iid = fn->blocks.data[b].insts.data[*j_io];
    const PirInst *ins = &fn->insts.data[iid];
    if (ins->op != PIR_OP_PTR_ADD || ins->operand_count != 2u) return false;
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return false;

    uint32_t pbits = pir_scalar_int_bits(ins->ty);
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

    PirType  idx_ty   = ins->ty;
    PirType  ptr_ty   = fn->values.data[ins->results[0]].type;
    uint32_t src_line = ins->src_line;
    uint32_t loc_idx  = ins->loc_idx;

    /* Check if the invariant part is a small constant displacement that folds for free. */
    uint64_t inv_u = 0u;
    bool has_const_disp = false;
    int64_t const_disp = 0;
    if (pir_op_const_int(fn, inv_op, &inv_u)) {
        int64_t inv_s = pir_sext_bits(inv_u, pbits);
        if (skind == SPLIT_NONE) {
            const_disp = inv_s;
            has_const_disp = true;
        } else if (skind == SPLIT_SHL) {
            if (inv_s >= -(INT64_C(1) << 24) && inv_s <= (INT64_C(1) << 24)) {
                const_disp = inv_s * (INT64_C(1) << shift_k);
                has_const_disp = true;
            }
        } else if (skind == SPLIT_MUL) {
            uint64_t sc_u = 0u;
            if (pir_op_const_int(fn, scale_op, &sc_u)) {
                int64_t sc_s = pir_sext_bits(sc_u, pbits);
                if (inv_s >= -32768 && inv_s <= 32767 && sc_s >= -32768 && sc_s <= 32767) {
                    const_disp = inv_s * sc_s;
                    has_const_disp = true;
                }
            }
        }
    }

    bool keep_disp_in_loop = false;
    if (has_const_disp && const_disp != 0 &&
        licm_val_uses_fold_disp(fn, target, ins->results[0], const_disp, false)) {
        bool has_bid = pir_target_has_base_index_disp_mem(target);
        if (has_bid || !pir_target_has_scaled_indexed_mem(target)) {
            keep_disp_in_loop = true;
        } else if (licm_loop_has_sibling_base_ptr_add(fn, lp, iid, base_op)) {
            keep_disp_in_loop = true;
        } else {
            uint32_t gpr_lim = (target->caps.alloc_gpr > 4u)
                               ? (uint32_t)(target->caps.alloc_gpr - 4u) : 2u;
            if (licm_count_loop_gp_pressure(fn, lp) >= gpr_lim) {
                keep_disp_in_loop = true;
            }
        }
    }

    if (keep_disp_in_loop) {
        /* Emit in-loop: base_var = ptr_add(base, var [<< k | * S]); res = ptr_add(base_var, const_disp). */
        PirOperand var_off_op = var_op;
        if (skind == SPLIT_SHL) {
            PirValueId vsh_v = pir_fn_new_val(mod, fn, "var_sh", idx_ty, b, PIR_INVALID_ID, 0u);
            PirInst vsh = pir_make_inst(PIR_OP_SHL, idx_ty, src_line, loc_idx);
            vsh.operand_count = 2u;
            vsh.operands      = pir_alloc_ops(mod, 2u);
            vsh.operands[0]   = var_op;
            vsh.operands[1]   = pir_op_imm_i(shift_k, false, idx_ty);
            vsh.results[0]    = vsh_v;
            pir_block_insert_inst_at(fn, b, *j_io, vsh);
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
            pir_block_insert_inst_at(fn, b, *j_io, vml);
            (*j_io)++;
            var_off_op = pir_op_val(vml_v, idx_ty);
        }

        PirValueId bv_v = pir_fn_new_val(mod, fn, "var_bp", ptr_ty, b, PIR_INVALID_ID, 0u);
        PirInst bv_pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, src_line, loc_idx);
        bv_pa.flags         = PIR_FLAG_NONE;
        bv_pa.operand_count = 2u;
        bv_pa.operands      = pir_alloc_ops(mod, 2u);
        bv_pa.operands[0]   = base_op;
        bv_pa.operands[1]   = var_off_op;
        bv_pa.results[0]    = bv_v;
        pir_block_insert_inst_at(fn, b, *j_io, bv_pa);
        (*j_io)++;

        uint64_t disp_mag = (const_disp < 0)
                            ? (UINT64_C(0) - (uint64_t)const_disp)
                            : (uint64_t)const_disp;
        PirInst *mut_ins = &fn->insts.data[iid];
        mut_ins->operands[0] = pir_op_val(bv_v, ptr_ty);
        mut_ins->operands[1] = pir_op_imm_i(disp_mag, const_disp < 0, idx_ty);
        mut_ins->flags &= ~(uint32_t)PIR_FLAG_INBOUNDS;

        if (non_esc && non_esc->non_esc) {
            PirPtrInfo bpi = pir_alias_decompose(fn, base_op, target->ptr_bytes);
            if (bpi.kind == PIR_PTR_ALLOCA && bpi.obj_id < non_esc->cap &&
                non_esc->non_esc[bpi.obj_id]) {
                PirPtrInfo npi = pir_alias_decompose(fn, pir_op_val(mut_ins->results[0], ptr_ty),
                                                     target->ptr_bytes);
                if (npi.kind != PIR_PTR_ALLOCA || npi.obj_id != bpi.obj_id) {
                    non_esc->non_esc[bpi.obj_id] = false;
                }
            }
        }
        return true;
    }

    if (tight_gp && *split_count_io >= 2u) return false;
    if (tight_gp &&
        licm_count_loop_gp_pressure(fn, lp) >=
            (uint32_t)(target->caps.alloc_gpr > 2u ? target->caps.alloc_gpr - 2u : 1u)) {
        return false;
    }

    uint32_t prev_nblks = fn->blocks.len;
    PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
    if (pre == PIR_INVALID_ID) return false;
    (*split_count_io)++;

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
        pir_block_insert_inst_at(fn, b, *j_io, vsh);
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
        pir_block_insert_inst_at(fn, b, *j_io, vml);
        (*j_io)++;
        var_off_op = pir_op_val(vml_v, idx_ty);
    }

    PirInst *mut_ins = &fn->insts.data[iid];
    mut_ins->operands[0] = pir_op_val(inv_base_v, ptr_ty);
    mut_ins->operands[1] = var_off_op;
    mut_ins->flags &= ~(uint32_t)PIR_FLAG_INBOUNDS;

    if (non_esc && non_esc->non_esc) {
        PirPtrInfo bpi = pir_alias_decompose(fn, base_op, target->ptr_bytes);
        if (bpi.kind == PIR_PTR_ALLOCA && bpi.obj_id < non_esc->cap &&
            non_esc->non_esc[bpi.obj_id]) {
            PirPtrInfo npi = pir_alias_decompose(fn, pir_op_val(mut_ins->results[0], ptr_ty),
                                                 target->ptr_bytes);
            if (npi.kind != PIR_PTR_ALLOCA || npi.obj_id != bpi.obj_id) {
                non_esc->non_esc[bpi.obj_id] = false;
            }
        }
    }

    if (fn->blocks.len != prev_nblks) {
        *rebuilt_needed = true;
    }
    return true;
}

/* Clean up dead pure non-trapping instructions inside lp after pointer strength reduction
 * so Rule 4c immediately observes exact remaining uses of the integer IV. */
static void licm_cleanup_dead_loop_insts(const PirModule *mod, PirFunction *fn, const PirLoop *lp) {
    uint32_t nvals = fn->values.len;
    uint32_t *uses = pir_fn_build_use_counts(fn);
    bool any_removed = false;
    bool progress = true;
    while (progress) {
        progress = false;
        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            uint32_t j = 0u;
            while (j + 1u < fn->blocks.data[b].insts.len) {
                PirInstId iid = fn->blocks.data[b].insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                uint32_t eff = pir_inst_effects(mod, fn, ins);
                if ((eff & (PIR_EFF_MAY_TRAP | PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER |
                            PIR_EFF_REAL_CALL | PIR_EFF_CONTROL_FLOW)) == 0u &&
                    !pir_inst_is_dbg(ins)) {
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
                        for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                            if (ins->operands[k].kind == PIR_OPER_VAL &&
                                ins->operands[k].u.val < nvals &&
                                uses[ins->operands[k].u.val] > 0u) {
                                uses[ins->operands[k].u.val]--;
                            }
                        }
                        licm_remove_inst_at(fn, b, j);
                        any_removed = true;
                        progress = true;
                        continue;
                    }
                }
                j++;
            }
        }
    }
    free(uses);
    if (any_removed) {
        pir_fn_sanitize_dbg_refs(fn);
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

static bool licm_limit_proven_positive(const PirFunction *fn, const PirCfg *cfg,
                                       PirBlockId out_blk, uint32_t out_side, bool out_is_br,
                                       PirOperand inv_limit, PirType iv_ty, uint32_t iv_bits,
                                       bool need_signed_pos) {
    uint64_t mask = pir_mask_bits(iv_bits);
    uint64_t lc = 0u;
    if (pir_op_const_int(fn, inv_limit, &lc)) {
        if (need_signed_pos) return pir_sext_bits(lc, iv_bits) >= 1;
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
                    if (taken_side == 1u) ok_cmp = pir_cmp_invert(gop, &gop);
                    if (ok_cmp) {
                        uint64_t kv = 0u;
                        bool matched = false;
                        if (pir_operand_eq_exact(gc->operands[0], inv_limit) &&
                            pir_op_const_int(fn, gc->operands[1], &kv)) {
                            matched = true;
                        } else if (pir_operand_eq_exact(gc->operands[1], inv_limit) &&
                                   pir_op_const_int(fn, gc->operands[0], &kv) &&
                                   pir_cmp_swap(gop, &gop)) {
                            matched = true;
                        }
                        if (matched) {
                            int64_t sK  = pir_sext_bits(kv, iv_bits);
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

static bool licm_op_is_iv_or_sext(const PirFunction *fn, PirOperand a,
                                  PirValueId iv, bool is_narrow_i32) {
    if (a.kind != PIR_OPER_VAL || a.u.val >= fn->values.len) return false;
    if (!is_narrow_i32) return a.u.val == iv;
    PirInstId did = fn->values.data[a.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *d = &fn->insts.data[did];
    return d->op == PIR_OP_SEXT && d->operand_count == 1u &&
           d->ty.kind == PIR_TYPE_SCALAR && d->ty.u.scalar == PIR_SCALAR_I64 &&
           d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val == iv;
}

static bool licm_match_mul_iv(const PirModule *mod, const PirFunction *fn, const PirLoop *lp,
                              const PirInst *mul_ins, PirValueId iv, PirType idx_ty,
                              bool is_narrow_i32, PirOperand *stride_out) {
    if (mul_ins->op != PIR_OP_MUL || mul_ins->operand_count != 2u) return false;
    if (!pir_type_eq(mul_ins->ty, idx_ty) || licm_has_trap_flag(mul_ins->flags)) return false;
    for (int side = 0; side < 2; ++side) {
        PirOperand a = mul_ins->operands[side];
        PirOperand s = mul_ins->operands[1 - side];
        if (licm_op_is_iv_or_sext(fn, a, iv, is_narrow_i32) &&
            op_is_invariant(fn, lp, s) && s.kind != PIR_OPER_UNDEF &&
            !pir_op_is_tls_sym(mod, &s) &&
            (s.kind == PIR_OPER_IMM_INT || pir_type_eq(s.type, idx_ty))) {
            uint64_t sc = 0u;
            if (pir_op_const_int(fn, s, &sc) && sc == 0u) return false;
            *stride_out = s;
            return true;
        }
    }
    return false;
}

static bool licm_check_rule_4b_mem_use(const PirFunction *fn, const PirLoop *lp,
                                       PirBlockId latch_blk, PirValueId v,
                                       bool no_scaled_idx, bool allow_hdr_byte) {
    uint32_t total_uses = 0u;
    bool has_fp_mem = false;
    bool has_any_mem = false;
    bool single_latch_int_mem = false;
    bool all_hdr_mem_or_cpa = true;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind != PIR_OPER_VAL || ins->operands[k].u.val != v) continue;
                total_uses++;
                bool is_mem = (ins->op == PIR_OP_LOAD && k == 0u) ||
                              (ins->op == PIR_OP_STORE && k == 1u);
                bool is_cpa = (ins->op == PIR_OP_PTR_ADD && k == 0u &&
                               ins->operand_count == 2u &&
                               pir_op_const_int(fn, ins->operands[1], NULL));
                if (!is_mem && !is_cpa) all_hdr_mem_or_cpa = false;
                if (b < lp->num_blocks && lp->in_loop[b]) {
                    if (is_mem) {
                        if (pir_type_is_float(ins->ty)) {
                            has_fp_mem = true;
                        } else if (b == latch_blk) {
                            single_latch_int_mem = true;
                        }
                        if (no_scaled_idx) has_any_mem = true;
                    } else if (no_scaled_idx && is_cpa) {
                        has_any_mem = true;
                    }
                }
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                    if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val == v) {
                        total_uses++;
                        all_hdr_mem_or_cpa = false;
                    }
                }
            }
        }
    }
    if (has_fp_mem || has_any_mem) return true;
    if (allow_hdr_byte && total_uses >= 1u && total_uses <= 3u && all_hdr_mem_or_cpa) return true;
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
    PirOperand base_off;
    bool       has_base_off;
    bool       has_inv_off;
    PirType    ptr_ty;
    uint32_t   src_line;
    uint32_t   loc_idx;
    uint32_t   group_id;
} IvPtrCand;

typedef struct {
    PirOperand inv_base;
    PirOperand base_off;
    PirOperand inv_stride;
    PirOperand inv_off;
    uint32_t   shift_k;
    bool       is_rule_4a;
    bool       has_base_off;
    bool       has_inv_off;
    PirType    ptr_ty;
    uint32_t   src_line;
    uint32_t   loc_idx;
    bool       enabled;
} IvPtrGroup;

static bool licm_sole_use_is_inv_ptr_add(const PirModule *mod, const PirFunction *fn,
                                         const PirLoop *lp, PirValueId v, PirType idx_ty,
                                         const uint32_t *use_counts) {
    if (v >= fn->values.len || use_counts[v] != 1u) return false;
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[bi]];
        for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
            const PirInst *u = &fn->insts.data[blk->insts.data[j]];
            if (u->op == PIR_OP_PTR_ADD && u->operand_count == 2u &&
                u->results[0] != PIR_INVALID_ID && u->results[1] == PIR_INVALID_ID &&
                pir_type_eq(u->ty, idx_ty) &&
                u->operands[0].kind == PIR_OPER_VAL && u->operands[0].u.val == v &&
                u->operands[1].kind == PIR_OPER_VAL &&
                !pir_op_const_int(fn, u->operands[1], NULL) &&
                op_is_invariant(fn, lp, u->operands[1]) &&
                !pir_op_is_tls_sym(mod, &u->operands[1]) &&
                pir_type_eq(u->operands[1].type, idx_ty)) {
                return true;
            }
        }
    }
    return false;
}

/* Affine Loop-Pointer IV Strength Reduction (Rules 4a, 4b, 4c). */
static bool licm_try_iv_sr(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                           const PirCfg *cfg, PirLoopInfo *li, uint32_t loop_idx,
                           bool has_call, bool allow_narrow_i32, bool *rebuilt_needed) {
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

        uint32_t nt = pir_inst_target_count(term);
        if (term->op == PIR_OP_JMP || term->op == PIR_OP_BR) {
            uint32_t matches = 0u;
            uint32_t mside   = 0u;
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                if (pir_inst_target_const(term, ti)->target == h) {
                    matches++;
                    mside = ti;
                }
            }
            if (matches > 1u) return false;
            if (matches == 1u) {
                if (!cfg->reachable[b]) return false;
                if (in_lp) {
                    back_edges++;
                    latch_blk  = b;
                    latch_side = mside;
                    latch_op   = term->op;
                } else {
                    out_edges++;
                    out_blk  = b;
                    out_side = mside;
                    out_op   = term->op;
                }
            }
        } else {
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                if (pir_inst_target_const(term, ti)->target == h) return false;
            }
        }
    }

    if (back_edges != 1u || out_edges == 0u) return false;

    bool is_innermost = pir_loop_is_innermost(li, loop_idx);

    bool prefer_byte_sr = pir_target_prefer_byte_ptr_iv_sr(target);
    /* Defer pointer-IV strength reduction (Rule 4b) on SIMD-capable 64-bit targets
     * until pir_opt_iv_sr_late (allow_narrow_i32 == true), so loop_vec/slp_vec still
     * see canonical ptr_add(base, shl(iv, k)) indexed addresses first. */
    bool defer_for_vec = (!allow_narrow_i32 && target->ptr_bytes == 8u &&
                          target->caps.max_simd_bits >= 128u);
    bool prefer_ptr_sr = (!defer_for_vec && pir_target_prefer_ptr_iv_sr(target));
    bool no_scaled_idx = (prefer_ptr_sr && !pir_target_has_scaled_indexed_mem(target));
    bool is_top_tested = (h != latch_blk &&
                          fn->blocks.data[h].insts.len > 0u &&
                          fn->insts.data[fn->blocks.data[h].insts.data[fn->blocks.data[h].insts.len - 1u]].op == PIR_OP_BR &&
                          latch_op == PIR_OP_JMP);

    bool any_changed = false;
    uint32_t orig_nparams = fn->blocks.data[h].params.len;
    uint32_t ptr_bits = (uint32_t)target->ptr_bytes * 8u;
    uint32_t *val_uses = NULL;
    uint32_t  val_uses_len = 0u;

    for (uint32_t pidx = 0u; pidx < orig_nparams; ++pidx) {
        PirValueId iv = fn->blocks.data[h].params.data[pidx];
        PirType iv_ty = fn->values.data[iv].type;
        uint32_t iv_bits = pir_scalar_int_bits(iv_ty);
        bool is_narrow_i32 = (allow_narrow_i32 && ptr_bits == 64u && iv_bits == 32u);
        if (iv_bits == 0u || (iv_bits != ptr_bits && !is_narrow_i32)) continue;
        PirType idx_ty = is_narrow_i32 ? pir_type_scalar(PIR_SCALAR_I64) : iv_ty;
        uint32_t idx_bits = is_narrow_i32 ? 64u : iv_bits;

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
        /* For i32 IV extended via sext.i64 on 64-bit targets, require [unsafe_s] so
         * sext.i64(iv + step) == sext.i64(iv) + step holds without signed wraparound. */
        if (is_narrow_i32 && (iv_next_ins->flags & PIR_FLAG_UNSAFE_S) == 0u) continue;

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
        uint64_t iv_mask = pir_mask_bits(iv_bits);
        step_const &= iv_mask;
        if (!step_ok || step_const < 1u || step_const > 16u) continue;

        /* Collect Rule 4a and Rule 4b pointer candidates driven by iv. */
        if (!val_uses) {
            val_uses     = pir_fn_build_use_counts(fn);
            val_uses_len = fn->values.len;
        }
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
                if (!pir_type_eq(pa->ty, idx_ty)) continue;

                PirOperand eff_base;
                PirOperand base_off;
                bool has_base_off = false;
                PirValueId off_v = PIR_INVALID_ID;
                memset(&base_off, 0, sizeof(base_off));

                if (pa->operands[0].kind == PIR_OPER_VAL &&
                    op_is_invariant(fn, lp, pa->operands[0]) &&
                    !pir_op_is_tls_sym(mod, &pa->operands[0]) &&
                    pa->operands[1].kind == PIR_OPER_VAL &&
                    pa->operands[1].u.val < fn->values.len) {
                    /* If sole user is ptr_add(pa, inv_col), fold into the outer ptr_add instead. */
                    if (licm_sole_use_is_inv_ptr_add(mod, fn, lp, pa->results[0], idx_ty, val_uses)) {
                        continue;
                    }
                    eff_base = pa->operands[0];
                    off_v    = pa->operands[1].u.val;
                } else if (pa->operands[0].kind == PIR_OPER_VAL &&
                           pa->operands[0].u.val < fn->values.len &&
                           val_uses[pa->operands[0].u.val] == 1u &&
                           pa->operands[1].kind == PIR_OPER_VAL &&
                           !pir_op_const_int(fn, pa->operands[1], NULL) &&
                           op_is_invariant(fn, lp, pa->operands[1]) &&
                           !pir_op_is_tls_sym(mod, &pa->operands[1]) &&
                           pir_type_eq(pa->operands[1].type, idx_ty)) {
                    /* Match ptr_add(ptr_add(inv_base, mul_iv), inv_col) where inv_col is a
                     * non-constant loop-invariant offset and the inner ptr_add has a single use. */
                    PirInstId inner_id = fn->values.data[pa->operands[0].u.val].def_inst;
                    if (inner_id == PIR_INVALID_ID || inner_id >= fn->insts.len) continue;
                    const PirInst *ipa = &fn->insts.data[inner_id];
                    if (ipa->op != PIR_OP_PTR_ADD || ipa->operand_count != 2u ||
                        !pir_type_eq(ipa->ty, idx_ty) ||
                        ipa->operands[0].kind != PIR_OPER_VAL ||
                        !op_is_invariant(fn, lp, ipa->operands[0]) ||
                        pir_op_is_tls_sym(mod, &ipa->operands[0]) ||
                        ipa->operands[1].kind != PIR_OPER_VAL ||
                        ipa->operands[1].u.val >= fn->values.len) {
                        continue;
                    }
                    eff_base     = ipa->operands[0];
                    base_off     = pa->operands[1];
                    has_base_off = true;
                    off_v        = ipa->operands[1].u.val;
                } else {
                    continue;
                }

                IvPtrCand cand;
                memset(&cand, 0, sizeof(cand));
                cand.pa_iid       = pa_iid;
                cand.pa_blk       = b;
                cand.inv_base     = eff_base;
                cand.base_off     = base_off;
                cand.has_base_off = has_base_off;
                cand.ptr_ty       = fn->values.data[pa->results[0]].type;
                cand.src_line     = pa->src_line;
                cand.loc_idx      = pa->loc_idx;

                bool matched = false;

                /* Rule 4a: mul(iv_or_sext, inv_stride) [+ inv_off] [<< k] */
                PirInstId def_id = fn->values.data[off_v].def_inst;
                if (def_id != PIR_INVALID_ID && def_id < fn->insts.len) {
                    const PirInst *def = &fn->insts.data[def_id];
                    if (pir_type_eq(def->ty, idx_ty) && !licm_has_trap_flag(def->flags)) {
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

                        if (sh_ok && pir_type_eq(core->ty, idx_ty) && !licm_has_trap_flag(core->flags)) {
                            PirOperand stride_op;
                            if (licm_match_mul_iv(mod, fn, lp, core, iv, idx_ty, is_narrow_i32, &stride_op)) {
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
                                        pir_op_is_tls_sym(mod, &iop) ||
                                        !(iop.kind == PIR_OPER_IMM_INT || pir_type_eq(iop.type, idx_ty))) {
                                        continue;
                                    }
                                    if (mop.kind != PIR_OPER_VAL || mop.u.val >= fn->values.len) continue;
                                    PirInstId mid = fn->values.data[mop.u.val].def_inst;
                                    if (mid != PIR_INVALID_ID && mid < fn->insts.len &&
                                        licm_match_mul_iv(mod, fn, lp, &fn->insts.data[mid],
                                                          iv, idx_ty, is_narrow_i32, &stride_op)) {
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

                /* Rule 4b (targets preferring pointer IV SR: Thumb-2 & arches without
                 * native scaled-indexed loads/stores, call-free loop):
                 * ptr_add(inv_base, shl(iv, 1..3)) or ptr_add(inv_base, iv) used by load/store,
                 * plus header byte-stride ptr_add(inv_base, iv) in outer loops on Thumb-2
                 * (and any duplicate ptr_add(inv_base, iv) in the same loop reusing that IV). */
                bool matches_existing_4b = false;
                if (!matched && !is_narrow_i32 && !has_base_off && off_v == iv) {
                    for (uint32_t gi = 0u; gi < groups.len; ++gi) {
                        const IvPtrGroup *gr = &groups.data[gi];
                        if (!gr->is_rule_4a && gr->shift_k == 0u &&
                            !gr->has_base_off && !gr->has_inv_off &&
                            pir_type_eq(gr->ptr_ty, cand.ptr_ty) &&
                            pir_operand_eq_exact(gr->inv_base, cand.inv_base)) {
                            matches_existing_4b = true;
                            break;
                        }
                    }
                }
                bool allow_hdr_byte = (prefer_byte_sr && !has_call && b == h && off_v == iv);
                if (!matched && !is_narrow_i32 && !has_base_off && prefer_ptr_sr &&
                    (is_innermost || allow_hdr_byte || matches_existing_4b) && !has_call &&
                    (matches_existing_4b ||
                     licm_check_rule_4b_mem_use(fn, lp, latch_blk, pa->results[0],
                                                no_scaled_idx, allow_hdr_byte))) {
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

                /* Deduplicate into groups by (base, base_off, kind, stride, off, shift_k, ptr_ty). */
                uint32_t gid = PIR_INVALID_ID;
                for (uint32_t gi = 0u; gi < groups.len; ++gi) {
                    const IvPtrGroup *gr = &groups.data[gi];
                    if (gr->is_rule_4a == cand.is_rule_4a &&
                        gr->shift_k == cand.shift_k &&
                        gr->has_base_off == cand.has_base_off &&
                        gr->has_inv_off == cand.has_inv_off &&
                        pir_type_eq(gr->ptr_ty, cand.ptr_ty) &&
                        pir_operand_eq_exact(gr->inv_base, cand.inv_base) &&
                        (!gr->has_base_off || pir_operand_eq_exact(gr->base_off, cand.base_off)) &&
                        (!gr->is_rule_4a || pir_operand_eq_exact(gr->inv_stride, cand.inv_stride)) &&
                        (!gr->has_inv_off || pir_operand_eq_exact(gr->inv_off, cand.inv_off))) {
                        gid = gi;
                        break;
                    }
                }
                if (gid == PIR_INVALID_ID) {
                    IvPtrGroup gr;
                    memset(&gr, 0, sizeof(gr));
                    gr.inv_base     = cand.inv_base;
                    gr.base_off     = cand.base_off;
                    gr.inv_stride   = cand.inv_stride;
                    gr.inv_off      = cand.inv_off;
                    gr.shift_k      = cand.shift_k;
                    gr.is_rule_4a   = cand.is_rule_4a;
                    gr.has_base_off = cand.has_base_off;
                    gr.has_inv_off  = cand.has_inv_off;
                    gr.ptr_ty       = cand.ptr_ty;
                    gr.src_line     = cand.src_line;
                    gr.loc_idx      = cand.loc_idx;
                    gr.enabled      = true;
                    gid = groups.len;
                    PIR_VEC_PUSH(&groups, gr);
                    if (gr.is_rule_4a) n_4a_groups++;
                    else               n_4b_groups++;
                }
                cand.group_id = gid;
                PIR_VEC_PUSH(&cands, cand);
            }
        }

        /* Enforce Rule 4a/4b group caps (4 supports 4-array FFT butterflies) and loop_rotate 8-param budget. */
        bool allow_4b = (n_4b_groups > 0u && n_4a_groups + n_4b_groups <= 4u);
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
                free(val_uses);
                if (pre != PIR_INVALID_ID && fn->blocks.len != prev_nblks) {
                    *rebuilt_needed = true;
                    return true;
                }
                return any_changed;
            }

            PirBlockId pre = out_blk;
            PirInstId pre_term_id = fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u];
            PirOperand orig_init_op = fn->insts.data[pre_term_id].targets[0].args[pidx];
            if (orig_init_op.kind == PIR_OPER_UNDEF) {
                PIR_VEC_FREE(&groups);
                PIR_VEC_FREE(&cands);
                continue;
            }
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
                if (gr.has_base_off) {
                    PirValueId pb_v = pir_fn_new_val(mod, fn, "ivpb", gr.ptr_ty, pre, PIR_INVALID_ID, 0u);
                    PirInst pb = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, gr.src_line, gr.loc_idx);
                    pb.operand_count = 2u;
                    pb.operands      = pir_alloc_ops(mod, 2u);
                    pb.operands[0]   = p_init_op;
                    pb.operands[1]   = gr.base_off;
                    pb.results[0]    = pb_v;
                    licm_insert_before_term(fn, pre, pb);
                    p_init_op = pir_op_val(pb_v, gr.ptr_ty);
                }
                if (gr.is_rule_4a) {
                    if (!init_is_zero || gr.has_inv_off) {
                        PirOperand elem_op;
                        if (init_is_zero) {
                            elem_op = gr.inv_off;
                        } else {
                            PirOperand init_idx_op = orig_init_op;
                            if (is_narrow_i32) {
                                if (init_is_const) {
                                    uint64_t sx_imm = (uint64_t)pir_sext_bits(init_const, 32u);
                                    init_idx_op = pir_op_imm_i(sx_imm, false, idx_ty);
                                } else {
                                    PirValueId sx_v = pir_fn_new_val(mod, fn, "ivx", idx_ty, pre, PIR_INVALID_ID, 0u);
                                    PirInst sx = pir_make_inst(PIR_OP_SEXT, idx_ty, gr.src_line, gr.loc_idx);
                                    sx.operand_count = 1u;
                                    sx.operands      = pir_alloc_ops(mod, 1u);
                                    sx.operands[0]   = orig_init_op;
                                    sx.results[0]    = sx_v;
                                    licm_insert_before_term(fn, pre, sx);
                                    init_idx_op = pir_op_val(sx_v, idx_ty);
                                }
                            }
                            PirValueId m_v = pir_fn_new_val(mod, fn, "ivm", idx_ty, pre, PIR_INVALID_ID, 0u);
                            PirInst ml = pir_make_inst(PIR_OP_MUL, idx_ty, gr.src_line, gr.loc_idx);
                            ml.operand_count = 2u;
                            ml.operands      = pir_alloc_ops(mod, 2u);
                            ml.operands[0]   = init_idx_op;
                            ml.operands[1]   = gr.inv_stride;
                            ml.results[0]    = m_v;
                            licm_insert_before_term(fn, pre, ml);
                            elem_op = pir_op_val(m_v, idx_ty);
                            if (gr.has_inv_off) {
                                PirValueId a_v = pir_fn_new_val(mod, fn, "iva", idx_ty, pre, PIR_INVALID_ID, 0u);
                                PirInst ad = pir_make_inst(PIR_OP_ADD, idx_ty, gr.src_line, gr.loc_idx);
                                ad.operand_count = 2u;
                                ad.operands      = pir_alloc_ops(mod, 2u);
                                ad.operands[0]   = elem_op;
                                ad.operands[1]   = gr.inv_off;
                                ad.results[0]    = a_v;
                                licm_insert_before_term(fn, pre, ad);
                                elem_op = pir_op_val(a_v, idx_ty);
                            }
                        }
                        PirOperand byte_op = elem_op;
                        if (gr.shift_k > 0u) {
                            PirValueId s_v = pir_fn_new_val(mod, fn, "ivs", idx_ty, pre, PIR_INVALID_ID, 0u);
                            PirInst sh = pir_make_inst(PIR_OP_SHL, idx_ty, gr.src_line, gr.loc_idx);
                            sh.operand_count = 2u;
                            sh.operands      = pir_alloc_ops(mod, 2u);
                            sh.operands[0]   = elem_op;
                            sh.operands[1]   = pir_op_imm_i(gr.shift_k, false, idx_ty);
                            sh.results[0]    = s_v;
                            licm_insert_before_term(fn, pre, sh);
                            byte_op = pir_op_val(s_v, idx_ty);
                        }
                        PirValueId pi_v = pir_fn_new_val(mod, fn, "ivp0", gr.ptr_ty, pre, PIR_INVALID_ID, 0u);
                        PirInst pi = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, gr.src_line, gr.loc_idx);
                        pi.operand_count = 2u;
                        pi.operands      = pir_alloc_ops(mod, 2u);
                        pi.operands[0]   = p_init_op;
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
                        pi.operands[0]   = p_init_op;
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
                            PirValueId sm_v = pir_fn_new_val(mod, fn, "ivsm", idx_ty, pre, PIR_INVALID_ID, 0u);
                            PirInst sm = pir_make_inst(PIR_OP_MUL, idx_ty, gr.src_line, gr.loc_idx);
                            sm.operand_count = 2u;
                            sm.operands      = pir_alloc_ops(mod, 2u);
                            sm.operands[0]   = cur_s;
                            sm.operands[1]   = pir_op_imm_i(step_const, false, idx_ty);
                            sm.results[0]    = sm_v;
                            licm_insert_before_term(fn, pre, sm);
                            cur_s = pir_op_val(sm_v, idx_ty);
                        }
                    }
                    if (total_sh > 0u && total_sh < idx_bits) {
                        PirValueId ss_v = pir_fn_new_val(mod, fn, "ivst", idx_ty, pre, PIR_INVALID_ID, 0u);
                        PirInst ss = pir_make_inst(PIR_OP_SHL, idx_ty, gr.src_line, gr.loc_idx);
                        ss.operand_count = 2u;
                        ss.operands      = pir_alloc_ops(mod, 2u);
                        ss.operands[0]   = cur_s;
                        ss.operands[1]   = pir_op_imm_i(total_sh, false, idx_ty);
                        ss.results[0]    = ss_v;
                        licm_insert_before_term(fn, pre, ss);
                        cur_s = pir_op_val(ss_v, idx_ty);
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
                PirInst pn = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, gr.src_line, gr.loc_idx);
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
            free(val_uses);
            val_uses     = NULL;
            val_uses_len = 0u;
        }

        PIR_VEC_FREE(&groups);
        PIR_VEC_FREE(&cands);

        /* Rule 4c (Thumb-2 only): Countdown IV when iv is solely used for rotated latch loop control. */
        if (prefer_byte_sr && out_edges == 1u && latch_op == PIR_OP_BR && step_const == 1u) {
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
                if (!pir_cmp_invert(norm_op, &norm_op)) continue;
            }
            PirOperand inv_limit;
            bool cmp_ok = false;
            if (cmp->operands[0].kind == PIR_OPER_VAL && cmp->operands[0].u.val == iv_next_val) {
                inv_limit = cmp->operands[1];
                cmp_ok = true;
            } else if (cmp->operands[1].kind == PIR_OPER_VAL && cmp->operands[1].u.val == iv_next_val &&
                       pir_cmp_swap(norm_op, &norm_op)) {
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
            if (!val_uses) {
                val_uses     = pir_fn_build_use_counts(fn);
                val_uses_len = fn->values.len;
            }
            bool exact_uses = (iv < val_uses_len && val_uses[iv] == 1u) &&
                              (iv_next_val < val_uses_len && val_uses[iv_next_val] == 2u) &&
                              (cond_val < val_uses_len && val_uses[cond_val] == 1u);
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
            mut_step->flags       = PIR_FLAG_NONE;
            mut_step->operands[0] = pir_op_val(iv, iv_ty);
            mut_step->operands[1] = pir_op_imm_i(1u, false, iv_ty);

            PirInst *mut_cmp = &fn->insts.data[cmp_id];
            mut_cmp->op          = (latch_side == 0u) ? PIR_OP_CMP_NE : PIR_OP_CMP_EQ;
            mut_cmp->flags       = PIR_FLAG_NONE;
            mut_cmp->operands[0] = pir_op_val(iv_next_val, iv_ty);
            mut_cmp->operands[1] = pir_op_imm_i(0u, false, iv_ty);

            free(val_uses);
            val_uses     = NULL;
            val_uses_len = 0u;
            any_changed = true;
        }
    }

    free(val_uses);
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
    bool found = false;
    PirOperand val;
    memset(&val, 0, sizeof(val));

    if (term->op != PIR_OP_JMP && term->op != PIR_OP_BR && term->op != PIR_OP_SWITCH) {
        return false;
    }
    uint32_t nt = pir_inst_target_count(term);
    for (uint32_t ti = 0u; ti < nt; ++ti) {
        const PirBranchTarget *bt = pir_inst_target_const(term, ti);
        if (bt->target != hdr) continue;
        if (pidx >= bt->arg_count) return false;
        if (!found) {
            val = bt->args[pidx];
            found = true;
        } else if (!pir_operand_eq_exact(val, bt->args[pidx])) {
            return false;
        }
    }

    if (!found) return false;
    *out = val;
    return true;
}

static bool licm_block_prefix_trap_free(const PirModule *mod, const PirFunction *fn,
                                        PirBlockId b, uint32_t limit) {
    const PirBlock *blk = &fn->blocks.data[b];
    if (limit > blk->insts.len) limit = blk->insts.len;
    for (uint32_t k = 0u; k < limit; ++k) {
        if ((pir_inst_effects(mod, fn, &fn->insts.data[blk->insts.data[k]]) &
             (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL)) != 0u) {
            return false;
        }
    }
    return true;
}

/* Determine which in-loop successor(s) of lp->header can execute on iteration 0 when entering
 * from pre. Returns true iff iteration 0 is guaranteed to stay inside lp (never exiting at header),
 * setting *t0_out (always valid) and optionally *t1_out (PIR_INVALID_ID if single target). */
static bool licm_header_entry_targets_iter0(const PirFunction *fn, const PirLoop *lp,
                                            PirBlockId pre,
                                            PirBlockId *t0_out, PirBlockId *t1_out) {
    *t0_out = PIR_INVALID_ID;
    *t1_out = PIR_INVALID_ID;
    const PirBlock *hblk = &fn->blocks.data[lp->header];
    if (hblk->insts.len == 0u) return false;
    const PirInst *term = &fn->insts.data[hblk->insts.data[hblk->insts.len - 1u]];
    if (term->op == PIR_OP_JMP) {
        PirBlockId dst = term->targets[0].target;
        if (dst < lp->num_blocks && lp->in_loop[dst]) {
            *t0_out = dst;
            return true;
        }
        return false;
    }
    if (term->op != PIR_OP_BR || term->operand_count < 1u) return false;
    PirBlockId bt0 = term->targets[0].target;
    PirBlockId bt1 = term->targets[1].target;
    bool t_in = bt0 < lp->num_blocks && lp->in_loop[bt0];
    bool f_in = bt1 < lp->num_blocks && lp->in_loop[bt1];
    if (t_in && f_in) {
        *t0_out = bt0;
        *t1_out = (bt1 != bt0) ? bt1 : PIR_INVALID_ID;
        return true;
    }
    if (!t_in && !f_in) return false;
    if (term->operands[0].kind != PIR_OPER_VAL || term->operands[0].u.val >= fn->values.len) return false;
    PirInstId cid = fn->values.data[term->operands[0].u.val].def_inst;
    if (cid == PIR_INVALID_ID || fn->values.data[term->operands[0].u.val].def_block != lp->header) return false;
    const PirInst *cmp = &fn->insts.data[cid];
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U || cmp->operand_count != 2u) return false;
    uint32_t bits = pir_scalar_int_bits(cmp->ty);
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
        if (!pir_op_const_int(fn, op, &cv)) return false;
        vals[side] = cv & pir_mask_bits(bits);
    }
    uint64_t cond_true = 0u;
    if (!pir_eval_int_cmp_u64(cmp->op, vals[0], vals[1], bits, &cond_true)) return false;
    if (cond_true ? t_in : f_in) {
        *t0_out = cond_true ? bt0 : bt1;
        return true;
    }
    return false;
}

static bool licm_path_reaches_store_dfs(const PirModule *mod, const PirFunction *fn,
                                        const PirCfg *cfg, const PirLoop *lp,
                                        PirBlockId cur, PirBlockId sb, uint32_t sj,
                                        const bool *in_child, uint8_t *color) {
    if (cur == sb) {
        if (color[cur] == 2u) return true;
        if (!licm_block_prefix_trap_free(mod, fn, sb, sj)) return false;
        color[cur] = 2u;
        return true;
    }
    if (cur >= lp->num_blocks || !lp->in_loop[cur] || cur == lp->header || in_child[cur]) {
        return false;
    }
    if (color[cur] == 1u) return false; /* Cycle avoiding sb */
    if (color[cur] == 2u) return true;
    color[cur] = 1u;

    const PirBlock *blk = &fn->blocks.data[cur];
    if (!licm_block_prefix_trap_free(mod, fn, cur, blk->insts.len)) return false;
    if (cfg->succs[cur].len == 0u) return false;

    for (uint32_t si = 0u; si < cfg->succs[cur].len; ++si) {
        PirBlockId dst = cfg->succs[cur].data[si];
        if (!licm_path_reaches_store_dfs(mod, fn, cfg, lp, dst, sb, sj, in_child, color)) {
            return false;
        }
    }
    color[cur] = 2u;
    return true;
}

/* Return true iff instruction sj in block sb is guaranteed to execute on iteration 0 when
 * entering lp->header from pre, with no intervening loop exits, traps, or inner loops. */
static bool licm_store_guaranteed_on_entry(const PirModule *mod, const PirFunction *fn,
                                           const PirCfg *cfg, const PirLoop *lp,
                                           PirBlockId pre, PirBlockId sb, uint32_t sj,
                                           const bool *in_child) {
    if (sb == lp->header) {
        return licm_block_prefix_trap_free(mod, fn, lp->header, sj);
    }
    if (lp->blocks.len > 512u) return false;
    if (!licm_block_prefix_trap_free(mod, fn, lp->header, fn->blocks.data[lp->header].insts.len)) {
        return false;
    }
    PirBlockId t0 = PIR_INVALID_ID, t1 = PIR_INVALID_ID;
    if (!licm_header_entry_targets_iter0(fn, lp, pre, &t0, &t1)) return false;

    uint8_t *color = (uint8_t *)calloc(fn->blocks.len > 0u ? fn->blocks.len : 1u, sizeof(uint8_t));
    if (!color) abort();
    bool ok = licm_path_reaches_store_dfs(mod, fn, cfg, lp, t0, sb, sj, in_child, color);
    if (ok && t1 != PIR_INVALID_ID) {
        ok = licm_path_reaches_store_dfs(mod, fn, cfg, lp, t1, sb, sj, in_child, color);
    }
    free(color);
    return ok;
}

/* Loop-carried store-to-load forwarding (Case A: alias-free, keeps store in loop, e.g. matmult-int)
 * and full invariant memory scalar promotion (Case B: sinks store to unique exit, e.g. xgboost). */
static bool licm_try_promote_inv_mem(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                                     const PirCfg *cfg, const PirDom *dom, PirLoopInfo *li,
                                     uint32_t lidx, bool has_barrier, bool has_call,
                                     const LicmNonEsc *non_esc, bool *rebuilt_needed) {
    PirLoop *lp = &li->loops.data[lidx];
    if (has_barrier || has_call) return false;
    PirBlockId latch = PIR_INVALID_ID;
    if (!licm_find_single_latch(cfg, lp, &latch)) return false;
    /* Refuse to add a header block parameter if lp->header has any unreachable predecessor,
     * since pir_loop_ensure_preheader skips unreachable preds and we only update pre + latch. */
    for (uint32_t pi = 0u; pi < cfg->preds[lp->header].len; ++pi) {
        if (!cfg->reachable[cfg->preds[lp->header].data[pi]]) return false;
    }
    {
        const PirBlock *lblk_chk = &fn->blocks.data[latch];
        if (lblk_chk->insts.len == 0u) return false;
        PirOpcode lop = fn->insts.data[lblk_chk->insts.data[lblk_chk->insts.len - 1u]].op;
        if (lop != PIR_OP_JMP && lop != PIR_OP_BR && lop != PIR_OP_SWITCH) return false;
    }

    /* Check if header has a unique exit block (for Case B store sinking).
     * When unique_exit also has outside predecessors (e.g. a zero-trip bypass edge),
     * we can still sink if lp exits exclusively from lp->header via a single edge by
     * splitting a dedicated exit block between lp->header and unique_exit. */
    PirBlockId unique_exit = PIR_INVALID_ID;
    bool can_sink_exit = true;
    bool needs_exit_split = false;
    for (uint32_t bi = 0u; bi < lp->blocks.len && can_sink_exit; ++bi) {
        PirBlockId b = lp->blocks.data[bi];
        for (uint32_t si = 0u; si < cfg->succs[b].len; ++si) {
            PirBlockId dst = cfg->succs[b].data[si];
            if (dst < lp->num_blocks && lp->in_loop[dst]) continue;
            if (b != lp->header) {
                can_sink_exit = false;
                break;
            }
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
        for (uint32_t pi = 0u; pi < cfg->preds[unique_exit].len; ++pi) {
            PirBlockId p = cfg->preds[unique_exit].data[pi];
            if (p >= lp->num_blocks || !lp->in_loop[p]) {
                needs_exit_split = true;
                break;
            }
        }
        if (needs_exit_split) {
            const PirBlock *hblk_ex = &fn->blocks.data[lp->header];
            if (hblk_ex->insts.len == 0u) {
                can_sink_exit = false;
            } else {
                const PirInst *ht = &fn->insts.data[hblk_ex->insts.data[hblk_ex->insts.len - 1u]];
                uint32_t nt = pir_inst_target_count(ht);
                uint32_t hits = 0u;
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    if (pir_inst_target_const(ht, ti)->target == unique_exit) hits++;
                }
                if (hits != 1u) can_sink_exit = false;
            }
        }
    }

    /* Mark blocks inside any inner cycle (natural or irreducible): a block b inside lp
     * that can reach itself inside lp without passing through lp->header may execute
     * multiple times per outer iteration, so invariant-memory promotion must skip it. */
    bool *in_child = (bool *)calloc(fn->blocks.len, sizeof(bool));
    bool *vis_cyc  = (bool *)malloc(fn->blocks.len * sizeof(bool));
    PirBlockId *stk_cyc = (PirBlockId *)malloc(fn->blocks.len * sizeof(PirBlockId));
    if (!in_child || !vis_cyc || !stk_cyc) abort();
    for (uint32_t ci = 0u; ci < li->loops.len; ++ci) {
        if (ci == lidx) continue;
        const PirLoop *cl = &li->loops.data[ci];
        if (cl->header < lp->num_blocks && lp->in_loop[cl->header] && cl->blocks.len < lp->blocks.len) {
            for (uint32_t bi = 0u; bi < cl->blocks.len; ++bi) {
                in_child[cl->blocks.data[bi]] = true;
            }
        }
    }
    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
        PirBlockId start = lp->blocks.data[bi];
        if (start == lp->header || in_child[start]) continue;
        memset(vis_cyc, 0, fn->blocks.len * sizeof(bool));
        uint32_t top = 0u;
        for (uint32_t si = 0u; si < cfg->succs[start].len; ++si) {
            PirBlockId nxt = cfg->succs[start].data[si];
            if (nxt == start) { in_child[start] = true; break; }
            if (nxt != lp->header && nxt < lp->num_blocks && lp->in_loop[nxt] && !vis_cyc[nxt]) {
                vis_cyc[nxt] = true;
                stk_cyc[top++] = nxt;
            }
        }
        while (top > 0u && !in_child[start]) {
            PirBlockId cur = stk_cyc[--top];
            for (uint32_t si = 0u; si < cfg->succs[cur].len; ++si) {
                PirBlockId nxt = cfg->succs[cur].data[si];
                if (nxt == start) { in_child[start] = true; break; }
                if (nxt != lp->header && nxt < lp->num_blocks && lp->in_loop[nxt] && !vis_cyc[nxt]) {
                    vis_cyc[nxt] = true;
                    stk_cyc[top++] = nxt;
                }
            }
        }
    }
    free(vis_cyc);
    free(stk_cyc);

    /* Cap loop-carried memory promotions to the target's allocatable register budget
     * per register class so small-register targets (x86_64/i386/MCUs) avoid spill storms. */
    uint32_t gp_budget = (target->caps.alloc_gpr == 0u) ? 16u
                       : (target->caps.alloc_gpr > 4u)  ? (uint32_t)(target->caps.alloc_gpr - 4u)
                                                        : 1u;
    uint32_t fp_budget = (target->caps.alloc_fpr == 0u) ? gp_budget
                       : (target->caps.alloc_fpr > 4u)  ? (uint32_t)(target->caps.alloc_fpr - 4u)
                                                        : 1u;
    uint32_t hdr_gp_params = 0u, hdr_fp_params = 0u;
    {
        const PirBlock *hblk_cnt = &fn->blocks.data[lp->header];
        for (uint32_t pk = 0u; pk < hblk_cnt->params.len; ++pk) {
            PirValueId pv = hblk_cnt->params.data[pk];
            if (pv < fn->values.len && pir_type_is_float(fn->values.data[pv].type) &&
                target->caps.alloc_fpr > 0u) {
                hdr_fp_params++;
            } else {
                hdr_gp_params++;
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
            bool uses_fp = pir_type_is_float(st->ty) && target->caps.alloc_fpr > 0u;
            if (uses_fp ? (hdr_fp_params >= fp_budget) : (hdr_gp_params >= gp_budget)) continue;
            PirOperand ptr = st->operands[1];
            const PirInst *ptr_pa_def = NULL;
            if (!licm_op_is_inv_or_inv_const_pa(fn, lp, ptr, &ptr_pa_def)) continue;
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
                        if (licm_alias_query(mod, fn, non_esc, ptr, ssz, i2->operands[1], s2,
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
                    PirAliasResult ar = licm_alias_query(mod, fn, non_esc, ptr, ssz,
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
            {
                bool all_preds_accounted = true;
                for (uint32_t pi = 0u; pi < cfg->preds[lp->header].len; ++pi) {
                    PirBlockId p = cfg->preds[lp->header].data[pi];
                    if (!cfg->reachable[p] || (p != pre && p != latch)) {
                        all_preds_accounted = false;
                        break;
                    }
                }
                if (!all_preds_accounted) continue;
            }

            /* If ptr was an un-hoisted loop-internal const ptr_add(inv_base, imm), materialize
             * a preheader copy so preheader load & sunk exit store have SSA-valid dominance. */
            PirOperand pre_ptr = ptr;
            if (ptr_pa_def != NULL) {
                PirInst pa_copy = *ptr_pa_def;
                pa_copy.operands = pir_alloc_ops(mod, pa_copy.operand_count);
                memcpy(pa_copy.operands, ptr_pa_def->operands,
                       pa_copy.operand_count * sizeof(PirOperand));
                PirType pty = fn->values.data[ptr.u.val].type;
                PirValueId pv = pir_fn_new_val(mod, fn, "lprom_pa", pty, pre, PIR_INVALID_ID, 0u);
                pa_copy.results[0] = pv;
                licm_insert_before_term(fn, pre, pa_copy);
                pre_ptr = pir_op_val(pv, pty);
                st = &fn->insts.data[st_id];
            }

            /* Try to forward an existing store in preheader to ptr (zero speculation & saves a load!). */
            PirOperand init_op;
            memset(&init_op, 0, sizeof(init_op));
            bool has_init = false;
            uint32_t pre_st_align = 0u;
            {
                const PirBlock *pblk = &fn->blocks.data[pre];
                for (uint32_t pj = pblk->insts.len; pj > 0u; --pj) {
                    const PirInst *pi = &fn->insts.data[pblk->insts.data[pj - 1u]];
                    if (pi->op == PIR_OP_STORE) {
                        if ((pi->flags & PIR_FLAG_VOLATILE) != 0u) break;
                        uint32_t psz = pir_type_bits(pi->ty, target->ptr_bytes) / 8u;
                        if (psz == 0u) break;
                        PirAliasResult ar = licm_alias_query(mod, fn, non_esc, ptr, ssz,
                                                             pi->operands[1], psz, target->ptr_bytes);
                        if (ar == PIR_ALIAS_MUST && pir_type_eq(pi->ty, st->ty)) {
                            init_op = pi->operands[0];
                            pre_st_align = pi->align ? pi->align : 1u;
                            has_init = true;
                            break;
                        }
                        if (ar != PIR_ALIAS_NO) break;
                    } else if ((pir_inst_effects(mod, fn, pi) &
                                (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_WRITE_MEM)) != 0u) {
                        break;
                    }
                }
            }
            bool st_guaranteed = licm_store_guaranteed_on_entry(mod, fn, cfg, lp, pre, sb, sj, in_child);

            /* Otherwise emit a preheader load if proven safe to dereference. */
            if (!has_init) {
                bool deref_safe = st_guaranteed ||
                                  licm_ptr_is_deref_safe(mod, fn, target, cfg, dom, lp, lp->header,
                                                         ptr, ssz, st->align);
                if (!deref_safe) continue;
                /* If st is not guaranteed to execute on entry and ptr was not written in preheader,
                 * do not speculatively sink the store to unique_exit (could write on 0 trips / rodata). */
                if (!st_guaranteed) can_sink_this = false;

                PirType load_ty = st->ty;
                PirValueId lv = pir_fn_new_val(mod, fn, "lprom_init", load_ty, pre, PIR_INVALID_ID, 0u);
                PirInst lins = pir_make_inst(PIR_OP_LOAD, load_ty, st->src_line, st->loc_idx);
                lins.align         = st->align;
                lins.operand_count = 1u;
                lins.operands      = pir_alloc_ops(mod, 1u);
                lins.operands[0]   = pre_ptr;
                lins.results[0]    = lv;
                licm_insert_before_term(fn, pre, lins);
                init_op = pir_op_val(lv, load_ty);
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
            licm_append_all_edge_args(mod, pterm, lp->header, init_op);
            PirBlock *lblk = &fn->blocks.data[latch];
            PirInst *lterm = &fn->insts.data[lblk->insts.data[lblk->insts.len - 1u]];
            licm_append_all_edge_args(mod, lterm, lp->header, stored_val);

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
                            licm_alias_query(mod, fn, non_esc, ptr, ssz, i2->operands[0], lsz,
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
             * happen from header (where acc_v holds the pre-store value if sb != header, or
             * the post-store operand holds the latest value if sb == header), sink store! */
            if (can_sink_this) {
                bool exit_val_known = true;
                for (uint32_t pi = 0u; pi < cfg->preds[unique_exit].len; ++pi) {
                    PirBlockId ep = cfg->preds[unique_exit].data[pi];
                    if (ep < lp->num_blocks && lp->in_loop[ep] && ep != lp->header) {
                        exit_val_known = false;
                        break;
                    }
                }
                /* Unless ptr is a provably non-escaping local alloca, do not sink the store
                 * past any trapping/call instruction in lp (store must be visible on trap). */
                if (exit_val_known) {
                    PirPtrInfo pinfo = pir_alias_decompose(fn, ptr, target->ptr_bytes);
                    bool ptr_non_esc = (pinfo.kind == PIR_PTR_ALLOCA && non_esc && non_esc->non_esc &&
                                        pinfo.obj_id < non_esc->cap && non_esc->non_esc[pinfo.obj_id]);
                    if (!ptr_non_esc) {
                        for (uint32_t bi2 = 0u; bi2 < lp->blocks.len && exit_val_known; ++bi2) {
                            PirBlockId b2id = lp->blocks.data[bi2];
                            const PirBlock *b2 = &fn->blocks.data[b2id];
                            for (uint32_t k = 0u; k < b2->insts.len; ++k) {
                                PirInstId ki = b2->insts.data[k];
                                if (ki == st_id) continue;
                                if ((pir_inst_effects(mod, fn, &fn->insts.data[ki]) &
                                     (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL)) != 0u) {
                                    exit_val_known = false;
                                    break;
                                }
                            }
                        }
                    }
                }
                if (exit_val_known) {
                    /* Re-read stored operand after pir_fn_apply_val_alias in case it referenced
                     * a replaced load. If the store lives in lp->header, it executes BEFORE
                     * the header's exit branch, so unique_exit must receive the stored value
                     * rather than the pre-store header parameter acc_v. */
                    PirOperand exit_val = (sb == lp->header)
                                        ? fn->insts.data[st_id].operands[0]
                                        : pir_op_val(acc_v, sty);
                    /* Remove st_id from sb and insert store(exit_val, ptr) at start of sink block. */
                    PirBlock *sblk_mut = &fn->blocks.data[sb];
                    for (uint32_t k = 0u; k < sblk_mut->insts.len; ++k) {
                        if (sblk_mut->insts.data[k] == st_id) {
                            licm_remove_inst_at(fn, sb, k);
                            break;
                        }
                    }
                    uint32_t exit_align = salign;
                    if (!st_guaranteed && pre_st_align > 0u) {
                        uint32_t eff_salign = salign ? salign : 1u;
                        if (pre_st_align < eff_salign) exit_align = pre_st_align;
                    }
                    PirInst exit_st = pir_make_inst(PIR_OP_STORE, sty, sline, sloc);
                    exit_st.align         = exit_align;
                    exit_st.operand_count = 2u;
                    exit_st.operands      = pir_alloc_ops(mod, 2u);
                    exit_st.operands[0]   = exit_val;
                    exit_st.operands[1]   = pre_ptr;
                    if (!needs_exit_split) {
                        pir_block_insert_inst_at(fn, unique_exit, 0u, exit_st);
                    } else {
                        PirBlockId sink_blk = pir_fn_new_block(mod, fn, "licm_exit",
                                                               fn->blocks.data[unique_exit].src_line);
                        PirBlock *hblk_mut = &fn->blocks.data[lp->header];
                        PirInst *hterm = &fn->insts.data[hblk_mut->insts.data[hblk_mut->insts.len - 1u]];
                        uint32_t nt = pir_inst_target_count(hterm);
                        PirInst sjmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID),
                                                     hterm->src_line, hterm->loc_idx);
                        sjmp.targets[0].target = unique_exit;
                        for (uint32_t ti = 0u; ti < nt; ++ti) {
                            PirBranchTarget *bt = pir_inst_target(hterm, ti);
                            if (bt->target == unique_exit) {
                                sjmp.targets[0].arg_count = bt->arg_count;
                                sjmp.targets[0].args      = bt->args;
                                bt->target    = sink_blk;
                                bt->arg_count = 0u;
                                bt->args      = NULL;
                                break;
                            }
                        }
                        pir_fn_append_inst(fn, &fn->blocks.data[sink_blk].insts, exit_st);
                        pir_fn_append_inst(fn, &fn->blocks.data[sink_blk].insts, sjmp);
                        *rebuilt_needed = true;
                    }
                }
            }

            promoted = true;
        }
    }

    free(in_child);
    return promoted;
}

/* Sink pure preheader computations (and readonly loads when lp has no writes)
 * whose uses are all dominated by lp's unique exit to reduce live-range pressure
 * across the inner loop. */
static bool licm_try_sink_past_inner_loop(const PirModule *mod, PirFunction *fn,
                                          const PirTargetSpec *target,
                                          const PirCfg *cfg, const PirDom *dom,
                                          const PirLoop *lp, const LicmNonEsc *non_esc) {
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
    uint32_t leff = loop_scan_effects(mod, fn, target, lp);
    bool lp_readonly = ((leff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL)) == 0u);

    /* Walk preheader backwards so sinking a load allows sinking its address calculation too. */
    bool sank_any = false;
    PirBlock *pblk = &fn->blocks.data[pre];
    for (uint32_t k = pblk->insts.len; k > 1u; --k) {
        uint32_t idx = k - 2u;
        PirInstId iid = pblk->insts.data[idx];
        const PirInst *ins = &fn->insts.data[iid];
        if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) continue;
        uint32_t ieff = pir_inst_effects(mod, fn, ins);
        bool ok_op = false;
        if ((ieff & PIR_EFF_PURE_HOISTABLE) != 0u &&
            ins->op != PIR_OP_CONST && ins->op != PIR_OP_ADDR) {
            ok_op = true;
        } else if (lp_readonly && ins->op == PIR_OP_LOAD &&
                   (ins->flags & PIR_FLAG_VOLATILE) == 0u &&
                   (ieff & (PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL)) == 0u) {
            uint32_t lsz = pir_type_bits(ins->ty, target->ptr_bytes) / 8u;
            bool clobbered_in_pre = (lsz == 0u);
            /* Must not sink a load past any aliasing store, memory write, call, or barrier
             * occurring later in the preheader block itself. */
            for (uint32_t m = idx + 1u; m < pblk->insts.len && !clobbered_in_pre; ++m) {
                const PirInst *mi = &fn->insts.data[pblk->insts.data[m]];
                if (mi->op == PIR_OP_STORE && (mi->flags & PIR_FLAG_VOLATILE) == 0u) {
                    uint32_t msz = pir_type_bits(mi->ty, target->ptr_bytes) / 8u;
                    if (msz == 0u ||
                        licm_alias_query(mod, fn, non_esc, ins->operands[0], lsz,
                                         mi->operands[1], msz, target->ptr_bytes) != PIR_ALIAS_NO) {
                        clobbered_in_pre = true;
                    }
                } else if ((pir_inst_effects(mod, fn, mi) &
                            (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL)) != 0u) {
                    clobbered_in_pre = true;
                }
            }
            if (!clobbered_in_pre) ok_op = true;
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
                if (ui->op == PIR_OP_DBG_DECLARE || ui->op == PIR_OP_DBG_VALUE) continue;
                if (pir_inst_uses_val(ui, rv)) {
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
    if (sank_any) {
        pir_fn_sanitize_dbg_refs(fn);
    }
    return sank_any;
}

/* Move an instruction out of a loop block into the preheader just before its terminator. */
static PirOperand licm_make_float_one(PirType ty) {
    PirOperand op;
    memset(&op, 0, sizeof(op));
    op.kind = PIR_OPER_IMM_FLOAT;
    op.type = ty;
    op.u.imm_float.raw_val = 1.0;
    if (ty.kind == PIR_TYPE_SCALAR && ty.u.scalar == PIR_SCALAR_F32) {
        op.u.imm_float.bits         = UINT64_C(0x3F800000);
        op.u.imm_float.f32_bits     = 0x3F800000u;
        op.u.imm_float.has_f32_bits = true;
    } else {
        op.u.imm_float.bits = UINT64_C(0x3FF0000000000000);
    }
    return op;
}

static bool licm_is_float_pm_one(const PirFunction *fn, PirOperand op, PirScalarType sk) {
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did != PIR_INVALID_ID && fn->insts.data[did].op == PIR_OP_CONST &&
            fn->insts.data[did].operand_count == 1u) {
            op = fn->insts.data[did].operands[0];
        }
    }
    if (op.kind != PIR_OPER_IMM_FLOAT) return false;
    op.type = pir_type_scalar(sk);
    uint64_t b = pir_imm_float_bits(&op);
    if (sk == PIR_SCALAR_F32) {
        return (b & 0x7FFFFFFFu) == 0x3F800000u;
    }
    return (b & UINT64_C(0x7FFFFFFFFFFFFFFF)) == UINT64_C(0x3FF0000000000000);
}

/* Under [fast], convert loop-body `fdiv [fast] %x, %d` with loop-invariant `%d`
 * into `%inv = fdiv [fast] 1.0, %d` hoisted to the loop preheader plus `fmul [fast] %x, %inv`. */
static bool licm_try_hoist_fast_fdiv_recip(PirModule *mod, PirFunction *fn,
                                           const PirTargetSpec *target, const PirCfg *cfg,
                                           PirLoop *lp, PirBlockId b, uint32_t j,
                                           bool b_dom_latches, bool *rebuilt_needed) {
    if (!b_dom_latches) return false;
    PirInstId iid = fn->blocks.data[b].insts.data[j];
    const PirInst *ins = &fn->insts.data[iid];
    if (ins->op != PIR_OP_FDIV || ins->operand_count != 2u ||
        (ins->flags & PIR_FLAG_FAST) == 0u) {
        return false;
    }
    bool is_scalar_fp = (ins->ty.kind == PIR_TYPE_SCALAR &&
                         (ins->ty.u.scalar == PIR_SCALAR_F32 ||
                          ins->ty.u.scalar == PIR_SCALAR_F64));
    bool is_vec_fp = (ins->ty.kind == PIR_TYPE_VECTOR && pir_type_is_float(ins->ty) &&
                      (!target || pir_vec_bits(ins->ty.u.vec) <= target->caps.max_simd_bits));
    if (!is_scalar_fp && !is_vec_fp) return false;

    PirOperand num = ins->operands[0];
    PirOperand den = ins->operands[1];
    if (den.kind != PIR_OPER_VAL || !op_is_invariant(fn, lp, den)) return false;
    if (op_is_invariant(fn, lp, num)) return false;
    if (is_scalar_fp) {
        if (licm_is_float_pm_one(fn, num, ins->ty.u.scalar)) return false;
        /* Skip constant divisors (handled directly by GVN reciprocal folding). */
        PirInstId ddid = (den.u.val < fn->values.len) ? fn->values.data[den.u.val].def_inst : PIR_INVALID_ID;
        if (ddid != PIR_INVALID_ID && fn->insts.data[ddid].op == PIR_OP_CONST) return false;
    }

    PirType  fty = ins->ty;
    uint32_t flg = ins->flags;
    uint32_t ln  = ins->src_line;
    uint32_t lc  = ins->loc_idx;

    uint32_t prev_nblks = fn->blocks.len;
    PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
    if (pre == PIR_INVALID_ID) return false;

    /* Reuse an already-hoisted reciprocal in `pre` for the same `(fty, den)`. */
    PirValueId inv_v = PIR_INVALID_ID;
    const PirBlock *pblk = &fn->blocks.data[pre];
    for (uint32_t pi = 0u; pi + 1u < pblk->insts.len; ++pi) {
        const PirInst *pins = &fn->insts.data[pblk->insts.data[pi]];
        if (pins->op == PIR_OP_FDIV && (pins->flags & PIR_FLAG_FAST) != 0u &&
            pir_type_eq(pins->ty, fty) && pins->operand_count == 2u &&
            pins->results[0] != PIR_INVALID_ID &&
            pir_operand_eq_exact(pins->operands[1], den)) {
            if (is_scalar_fp) {
                PirOperand one_op = licm_make_float_one(fty);
                if (pir_operand_eq_exact(pins->operands[0], one_op)) {
                    inv_v = pins->results[0];
                    break;
                }
            } else if (pins->operands[0].kind == PIR_OPER_VAL &&
                       pins->operands[0].u.val < fn->values.len) {
                PirInstId sid = fn->values.data[pins->operands[0].u.val].def_inst;
                if (sid != PIR_INVALID_ID && fn->insts.data[sid].op == PIR_OP_SPLAT &&
                    fn->insts.data[sid].operand_count == 1u) {
                    PirType st = pir_type_scalar(pir_vec_elem_scalar(fty.u.vec));
                    PirOperand one_s = licm_make_float_one(st);
                    if (pir_operand_eq_exact(fn->insts.data[sid].operands[0], one_s)) {
                        inv_v = pins->results[0];
                        break;
                    }
                }
            }
        }
    }

    if (inv_v == PIR_INVALID_ID) {
        PirOperand one_op;
        if (is_scalar_fp) {
            one_op = licm_make_float_one(fty);
        } else {
            PirType st = pir_type_scalar(pir_vec_elem_scalar(fty.u.vec));
            PirValueId sv = pir_fn_new_val(mod, fn, "lrcp_one", fty, pre, PIR_INVALID_ID, 0u);
            PirInst sp = pir_make_inst(PIR_OP_SPLAT, fty, ln, lc);
            sp.operand_count = 1u;
            sp.operands      = pir_alloc_ops(mod, 1u);
            sp.operands[0]   = licm_make_float_one(st);
            sp.results[0]    = sv;
            licm_insert_before_term(fn, pre, sp);
            one_op = pir_op_val(sv, fty);
        }
        inv_v = pir_fn_new_val(mod, fn, "lrcp", fty, pre, PIR_INVALID_ID, 0u);
        PirInst ri = pir_make_inst(PIR_OP_FDIV, fty, ln, lc);
        ri.flags         = flg;
        ri.operand_count = 2u;
        ri.operands      = pir_alloc_ops(mod, 2u);
        ri.operands[0]   = one_op;
        ri.operands[1]   = den;
        ri.results[0]    = inv_v;
        licm_insert_before_term(fn, pre, ri);
    }

    PirInst *cur = &fn->insts.data[iid];
    cur->op          = PIR_OP_FMUL;
    cur->operands[1] = pir_op_val(inv_v, fty);
    if (fn->blocks.len != prev_nblks) {
        *rebuilt_needed = true;
    }
    return true;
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

/* Return true iff block b dominates every reachable in-loop latch of lp. */
static bool licm_block_dominates_latches(const PirCfg *cfg, const PirDom *dom,
                                         const PirLoop *lp, PirBlockId b) {
    bool has_latch = false;
    for (uint32_t pi = 0u; pi < cfg->preds[lp->header].len; ++pi) {
        PirBlockId p = cfg->preds[lp->header].data[pi];
        if (p < lp->num_blocks && lp->in_loop[p] && cfg->reachable[p]) {
            has_latch = true;
            if (!pir_dom_dominates(dom, b, p)) return false;
        }
    }
    return has_latch;
}

/* Sort loop indices innermost-first (smallest block count first, stable). */
static uint32_t *licm_sort_loops_innermost(const PirLoopInfo *li) {
    uint32_t nl = li->loops.len;
    if (nl == 0u) return NULL;
    uint32_t *order = (uint32_t *)malloc(nl * sizeof(uint32_t));
    if (!order) abort();
    for (uint32_t i = 0u; i < nl; ++i) order[i] = i;
    for (uint32_t i = 1u; i < nl; ++i) {
        uint32_t key = order[i];
        uint32_t ksz = li->loops.data[key].blocks.len;
        uint32_t k = i;
        while (k > 0u && li->loops.data[order[k - 1u]].blocks.len > ksz) {
            order[k] = order[k - 1u];
            k--;
        }
        order[k] = key;
    }
    return order;
}

bool pir_opt_licm(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (fn->blocks.len == 0u) return false;
    bool overall_changed = false;

    for (uint32_t round = 0u; round < 64u; ++round) {
        PirCfg cfg;
        pir_cfg_build(&cfg, fn);
        if (!pir_cfg_has_backedge(&cfg)) {
            pir_cfg_destroy(&cfg);
            break;
        }

        PirDom dom;
        PirLoopInfo li;
        pir_dom_build(&dom, &cfg);
        pir_loops_build(&li, &cfg, &dom);

        uint32_t nl = li.loops.len;
        if (nl == 0u) {
            pir_loops_destroy(&li);
            pir_dom_destroy(&dom);
            pir_cfg_destroy(&cfg);
            break;
        }

        bool rebuilt_needed = false;
        bool hoisted_any    = false;

        uint32_t *order = licm_sort_loops_innermost(&li);

        LicmNonEsc non_esc;
        non_esc.non_esc = pir_fn_find_nonescaping_allocas(mod, fn, true, NULL, NULL, NULL);
        non_esc.cap     = fn->insts.len;

        uint32_t pa_fold_cap = 0u;
        uint8_t *pa_all_fold = licm_build_pa_all_fold(fn, target, &pa_fold_cap);
        LicmLoopStoreList loop_stores;
        memset(&loop_stores, 0, sizeof(loop_stores));

        for (uint32_t oi = 0u; oi < nl && !rebuilt_needed; ++oi) {
            PirLoop *lp = &li.loops.data[order[oi]];
            /* Sort loop blocks in RPO order once instead of scanning 0..cfg.rpo_len each iter. */
            for (uint32_t bi = 1u; bi < lp->blocks.len; ++bi) {
                PirBlockId key = lp->blocks.data[bi];
                uint32_t kr = cfg.rpo_num[key];
                uint32_t k = bi;
                while (k > 0u && cfg.rpo_num[lp->blocks.data[k - 1u]] > kr) {
                    lp->blocks.data[k] = lp->blocks.data[k - 1u];
                    k--;
                }
                lp->blocks.data[k] = key;
            }

            uint32_t leff    = loop_scan_effects(mod, fn, target, lp);
            bool has_barrier = (leff & PIR_EFF_MEM_BARRIER) != 0u;
            bool has_call    = (leff & PIR_EFF_REAL_CALL) != 0u;
            uint32_t addr_hoist_lim = target->caps.addr_hoist_limit;
            uint32_t gp_pres = (has_call && addr_hoist_lim > 0u)
                               ? licm_count_loop_gp_pressure(fn, lp) : 99u;
            uint32_t fp_load_cap = (target->caps.alloc_fpr > 0u)
                                   ? (uint32_t)(target->caps.alloc_fpr / 2u) : 0u;
            uint32_t fp_pres = (fp_load_cap > 0u)
                               ? licm_count_loop_pressure(fn, lp, true) : 0u;
            loop_stores.len   = 0u;
            loop_stores.built = false;

            bool loop_changed = true;
            uint32_t split_count = 0u;
            while (loop_changed) {
                loop_changed = false;
                for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
                    PirBlockId b = lp->blocks.data[bi];
                    bool b_dom_latches = licm_block_dominates_latches(&cfg, &dom, lp, b);

                    uint32_t j = 0u;
                    while (j + 1u < fn->blocks.data[b].insts.len) {
                        PirInstId iid = fn->blocks.data[b].insts.data[j];
                        const PirInst *ins = &fn->insts.data[iid];
                        bool can_hoist = false;
                        bool hoisted_fp_load = false;

                        if ((pir_inst_effects(mod, fn, ins) & PIR_EFF_PURE_HOISTABLE) != 0u &&
                            all_ops_invariant(fn, lp, ins)) {
                            /* 128-bit vector regs are caller-saved on AAPCS64 and SysV x64, and
                             * trivial constants / symbol addresses / constant-offset ptr_add are
                             * cheaper to fold or rematerialize than to hold in callee-saved regs
                             * or spill slots across a call. On Thumb-2, hoisting PIR_OP_ADDR into
                             * a free callee-saved reg saves movw+movt every iter (e.g. crc32).
                             * Also avoid hoisting PIR_OP_CONST from cold/conditional loop blocks
                             * that do not dominate the loop latches, which pins registers across
                             * the hot loop path. */
                            bool is_const_ptr_add = (ins->op == PIR_OP_PTR_ADD &&
                                                     ins->operand_count == 2u &&
                                                     ins->operands[1].kind == PIR_OPER_IMM_INT);
                            bool skip_addr = (ins->op == PIR_OP_ADDR &&
                                              !(addr_hoist_lim > 0u && gp_pres < addr_hoist_lim));
                            bool skip_cold_const = (ins->op == PIR_OP_CONST && !b_dom_latches);
                            if (!skip_cold_const &&
                                !(has_call && (ins->ty.kind == PIR_TYPE_VECTOR ||
                                               ins->op == PIR_OP_CONST ||
                                               skip_addr ||
                                               is_const_ptr_add))) {
                                bool skip_free_disp_pa = false;
                                if (is_const_ptr_add) {
                                    PirValueId rv = ins->results[0];
                                    if (pa_all_fold && rv < pa_fold_cap && pa_all_fold[rv] != 2u) {
                                        skip_free_disp_pa = (pa_all_fold[rv] != 0u);
                                    } else {
                                        skip_free_disp_pa = licm_is_free_disp_ptr_add(fn, target, ins);
                                    }
                                }
                                if (!skip_free_disp_pa) {
                                    can_hoist = true;
                                }
                            }
                        } else if (load_is_safe_to_hoist(mod, fn, target, &cfg, &dom, lp, b, j, ins,
                                                          has_barrier, &non_esc, &loop_stores)) {
                            bool is_fp_load = pir_type_is_float(ins->ty) ||
                                              ins->ty.kind == PIR_TYPE_VECTOR;
                            if (!is_fp_load || fp_load_cap == 0u || fp_pres < fp_load_cap) {
                                can_hoist = true;
                                hoisted_fp_load = is_fp_load;
                            }
                        }

                        if (can_hoist) {
                            uint32_t prev_nblks = fn->blocks.len;
                            PirBlockId pre = pir_loop_ensure_preheader(mod, fn, &cfg, lp);
                            if (pre == PIR_INVALID_ID) {
                                j++;
                                continue;
                            }
                            /* If hoisting a load whose pointer is an un-hoisted loop-internal
                             * const ptr_add(inv_base, imm), materialize a preheader ptr_add for it. */
                            const PirInst *cur_ins = &fn->insts.data[iid];
                            const PirInst *pa_def = NULL;
                            if (cur_ins->op == PIR_OP_LOAD &&
                                licm_op_is_inv_or_inv_const_pa(fn, lp, cur_ins->operands[0], &pa_def) &&
                                pa_def != NULL) {
                                PirInst pa_copy = *pa_def;
                                pa_copy.operands = pir_alloc_ops(mod, pa_copy.operand_count);
                                memcpy(pa_copy.operands, pa_def->operands,
                                       pa_copy.operand_count * sizeof(PirOperand));
                                PirType pty = fn->values.data[cur_ins->operands[0].u.val].type;
                                PirValueId pv = pir_fn_new_val(mod, fn, "lhoist_pa", pty, pre, PIR_INVALID_ID, 0u);
                                pa_copy.results[0] = pv;
                                licm_insert_before_term(fn, pre, pa_copy);
                                fn->insts.data[iid].operands[0] = pir_op_val(pv, pty);
                            }
                            hoist_inst(fn, b, j, pre);
                            if (hoisted_fp_load) fp_pres++;
                            hoisted_any  = true;
                            loop_changed = true;
                            if (fn->blocks.len != prev_nblks) {
                                /* A new preheader block was inserted; rebuild CFG/dom/loops. */
                                rebuilt_needed = true;
                                break;
                            }
                            continue;
                        }

                        if (licm_try_split_inv_base(mod, fn, target, &cfg, lp, b, &j, &split_count,
                                                    &non_esc, &rebuilt_needed)) {
                            PirValueId mut_rv = fn->insts.data[iid].results[0];
                            if (pa_all_fold && mut_rv < pa_fold_cap) {
                                pa_all_fold[mut_rv] = 2u;
                            }
                            loop_stores.len   = 0u;
                            loop_stores.built = false;
                            hoisted_any  = true;
                            loop_changed = true;
                            if (rebuilt_needed) break;
                            j++;
                            continue;
                        }
                        if (licm_try_hoist_fast_fdiv_recip(mod, fn, target, &cfg, lp, b, j,
                                                           b_dom_latches, &rebuilt_needed)) {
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
                uint32_t leff = loop_scan_effects(mod, fn, target, &li.loops.data[lidx]);
                bool has_barrier = (leff & PIR_EFF_MEM_BARRIER) != 0u;
                bool has_call    = (leff & PIR_EFF_REAL_CALL) != 0u;
                if (licm_try_promote_inv_mem(mod, fn, target, &cfg, &dom, &li, lidx,
                                             has_barrier, has_call, &non_esc, &rebuilt_needed)) {
                    hoisted_any = true;
                    break;
                }
                if (licm_try_iv_sr(mod, fn, target, &cfg, &li, lidx, has_call, false, &rebuilt_needed)) {
                    hoisted_any = true;
                    break;
                }
                if (!rebuilt_needed &&
                    licm_try_sink_past_inner_loop(mod, fn, target, &cfg, &dom,
                                                  &li.loops.data[lidx], &non_esc)) {
                    hoisted_any = true;
                }
            }
        }

        PIR_VEC_FREE(&loop_stores);
        free(pa_all_fold);
        free(non_esc.non_esc);
        free(order);
        pir_loops_destroy(&li);
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);

        if (rebuilt_needed || hoisted_any) overall_changed = true;
        if (!rebuilt_needed && !hoisted_any) break;
    }
    return overall_changed;
}

/* Localize entry/outer-block PIR_OP_ADDR definitions into call-free innermost loop preheaders
 * when the function contains calls elsewhere. This shrinks symbol-address live ranges so they
 * no longer cross unrelated calls and can occupy free caller-saved GPRs instead of spilling or
 * rematerializing inside hot inner loops (e.g. BiCGSTAB AXPY in bwaves, stencils in imagick). */
static bool licm_localize_loop_addrs(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                                     const PirCfg *cfg, const PirLoopInfo *li) {
    if (!target || target->caps.alloc_gpr < 10u || fn->blocks.len < 2u || li->loops.len == 0u) {
        return false;
    }

    bool fn_has_call = false;
    for (uint32_t b = 0u; b < fn->blocks.len && !fn_has_call; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if ((pir_inst_effects(mod, fn, ins) & PIR_EFF_REAL_CALL) != 0u) {
                fn_has_call = true;
                break;
            }
        }
    }
    if (!fn_has_call) return false;
    bool any_localized = false;

    uint32_t nl = li->loops.len;
    uint32_t max_loc = (uint32_t)(target->caps.alloc_gpr - 6u);
    if (max_loc > 16u) max_loc = 16u;

    for (uint32_t lidx = 0u; lidx < nl; ++lidx) {
        const PirLoop *lp = &li->loops.data[lidx];
        /* Innermost loops only (no nested loop header strictly inside lp). */
        if (!pir_loop_is_innermost(li, lidx)) continue;

        uint32_t leff = loop_scan_effects(mod, fn, target, lp);
        if ((leff & PIR_EFF_REAL_CALL) != 0u) continue;

        /* Require an existing unique non-loop preheader jumping unconditionally to header
         * (never perturb CFG structure late in the pipeline). */
        PirBlockId pre = PIR_INVALID_ID;
        uint32_t n_ext_preds = 0u;
        PirBlockId hdr = lp->header;
        for (uint32_t p = 0u; p < cfg->preds[hdr].len; ++p) {
            PirBlockId pb = cfg->preds[hdr].data[p];
            if (pb < lp->num_blocks && lp->in_loop[pb]) continue;
            pre = pb;
            n_ext_preds++;
        }
        if (n_ext_preds != 1u || pre == PIR_INVALID_ID || fn->blocks.data[pre].insts.len == 0u) continue;
        const PirInst *pterm = &fn->insts.data[fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u]];
        if (pterm->op != PIR_OP_JMP || pterm->targets[0].target != hdr) continue;

        /* Collect unique external non-TLS PIR_OP_ADDR values used inside lp. */
        PirValueId ext_addrs[16];
        uint32_t n_ext = 0u;
        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_DBG_VALUE || ins->op == PIR_OP_DBG_DECLARE) continue;
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind != PIR_OPER_VAL) continue;
                    PirValueId v = ins->operands[k].u.val;
                    if (v >= fn->values.len) continue;
                    PirBlockId db = fn->values.data[v].def_block;
                    if (db == pre || (db < lp->num_blocks && lp->in_loop[db])) continue;
                    PirInstId did = fn->values.data[v].def_inst;
                    if (did == PIR_INVALID_ID || did >= fn->insts.len) continue;
                    const PirInst *dins = &fn->insts.data[did];
                    if (dins->op != PIR_OP_ADDR || dins->operand_count != 1u ||
                        pir_op_is_tls_sym(mod, &dins->operands[0])) {
                        continue;
                    }
                    bool dup = false;
                    for (uint32_t e = 0u; e < n_ext; ++e) {
                        if (ext_addrs[e] == v) { dup = true; break; }
                    }
                    if (!dup && n_ext < max_loc) {
                        ext_addrs[n_ext++] = v;
                    }
                }
            }
        }
        if (n_ext == 0u) continue;

        PirValueId new_addrs[16];
        for (uint32_t e = 0u; e < n_ext; ++e) {
            PirValueId old_v = ext_addrs[e];
            PirInst orig = fn->insts.data[fn->values.data[old_v].def_inst];
            PirType vty  = fn->values.data[old_v].type;
            PirValueId nv = pir_fn_new_val(mod, fn, "laddr", vty, pre, PIR_INVALID_ID, 0u);
            PirInst ci = pir_make_inst(PIR_OP_ADDR, orig.ty, orig.src_line, orig.loc_idx);
            ci.operand_count = 1u;
            ci.operands = pir_alloc_ops(mod, 1u);
            ci.operands[0] = orig.operands[0];
            ci.results[0] = nv;
            pir_block_insert_inst_at(fn, pre, fn->blocks.data[pre].insts.len - 1u, ci);
            new_addrs[e] = nv;
            any_localized = true;
        }

        /* Rewrite uses of ext_addrs[e] -> new_addrs[e] inside lp and pre's jmp args. */
        {
            PirInst *pj = &fn->insts.data[fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u]];
            for (uint32_t a = 0u; a < pj->targets[0].arg_count; ++a) {
                if (pj->targets[0].args[a].kind != PIR_OPER_VAL) continue;
                for (uint32_t e = 0u; e < n_ext; ++e) {
                    if (pj->targets[0].args[a].u.val == ext_addrs[e]) {
                        pj->targets[0].args[a].u.val = new_addrs[e];
                        break;
                    }
                }
            }
        }
        for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
            PirBlockId b = lp->blocks.data[bi];
            PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind != PIR_OPER_VAL) continue;
                    for (uint32_t e = 0u; e < n_ext; ++e) {
                        if (ins->operands[k].u.val == ext_addrs[e]) {
                            ins->operands[k].u.val = new_addrs[e];
                            break;
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBranchTarget *bt = pir_inst_target(ins, ti);
                    for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                        if (bt->args[a].kind != PIR_OPER_VAL) continue;
                        for (uint32_t e = 0u; e < n_ext; ++e) {
                            if (bt->args[a].u.val == ext_addrs[e]) {
                                bt->args[a].u.val = new_addrs[e];
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    return any_localized;
}

/* Late affine pointer IV strength reduction for i32 [unsafe_s] loop IVs on 64-bit targets,
 * plus preheader symbol-address localization for call-free inner loops.
 * Runs after DSE, loop_vec, loop_unroll, and slp_vec so alias/stride disambiguation on
 * `ptr_add(base, mul(sext(iv), stride))` remains fully visible to all earlier passes. */
bool pir_opt_iv_sr_late(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (!target || fn->blocks.len == 0u) return false;
    bool overall_changed = false;
    bool localized = false;

    if (target->ptr_bytes == 8u) {
        for (uint32_t iter = 0u; iter < 16u; ++iter) {
            PirCfg cfg;
            pir_cfg_build(&cfg, fn);
            if (!pir_cfg_has_backedge(&cfg)) {
                pir_cfg_destroy(&cfg);
                return overall_changed;
            }
            PirDom dom;
            PirLoopInfo li;
            pir_dom_build(&dom, &cfg);
            pir_loops_build(&li, &cfg, &dom);

            uint32_t nl = li.loops.len;
            if (nl == 0u) {
                pir_loops_destroy(&li);
                pir_dom_destroy(&dom);
                pir_cfg_destroy(&cfg);
                return overall_changed;
            }

            uint32_t *order = licm_sort_loops_innermost(&li);

            bool changed = false;
            bool rebuilt_needed = false;
            for (uint32_t oi = 0u; oi < nl && !rebuilt_needed; ++oi) {
                uint32_t lidx = order[oi];
                uint32_t leff = loop_scan_effects(mod, fn, target, &li.loops.data[lidx]);
                bool has_call = (leff & PIR_EFF_REAL_CALL) != 0u;
                if (licm_try_iv_sr(mod, fn, target, &cfg, &li, lidx, has_call, true, &rebuilt_needed)) {
                    changed = true;
                    break;
                }
            }

            free(order);
            if (!changed && !rebuilt_needed) {
                if (licm_localize_loop_addrs(mod, fn, target, &cfg, &li)) {
                    overall_changed = true;
                }
                localized = true;
            }
            pir_loops_destroy(&li);
            pir_dom_destroy(&dom);
            pir_cfg_destroy(&cfg);

            if (changed || rebuilt_needed) overall_changed = true;
            if (!changed && !rebuilt_needed) break;
        }
    }

    if (!localized && target->caps.alloc_gpr >= 10u && fn->blocks.len >= 2u) {
        PirCfg cfg;
        pir_cfg_build(&cfg, fn);
        if (pir_cfg_has_backedge(&cfg)) {
            PirDom dom;
            PirLoopInfo li;
            pir_dom_build(&dom, &cfg);
            pir_loops_build(&li, &cfg, &dom);
            if (li.loops.len > 0u && licm_localize_loop_addrs(mod, fn, target, &cfg, &li)) {
                overall_changed = true;
            }
            pir_loops_destroy(&li);
            pir_dom_destroy(&dom);
        }
        pir_cfg_destroy(&cfg);
    }
    return overall_changed;
}

/* =========================================================================
 * Bounded Loop Unswitching (BR & small SWITCH)
 *
 * Hoists a loop-invariant branch or small switch out of an innermost loop
 * into its preheader, cloning only the blocks reachable under each outcome
 * and specializing the unswitched terminator to an unconditional JMP in
 * every clone. Preserves strict SSA dominance via LCSSA exit params when
 * needed and sanitizes debug value bindings.
 * ========================================================================= */

static bool unsw_inst_forbidden(const PirModule *mod, const PirInst *ins) {
    if (ins->unwind_lpad_id != 0u) return true;
    if (pir_call_is_returns_twice(mod, ins)) return true;
    if (ins->op == PIR_OP_ALLOCA || ins->op == PIR_OP_ALLOCA_PTR ||
        ins->op == PIR_OP_ALLOCA_DYN ||
        ins->op == PIR_OP_STACKSAVE || ins->op == PIR_OP_STACKRESTORE ||
        ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT ||
        ins->op == PIR_OP_RESUME ||
        ins->op == PIR_OP_VA_START || ins->op == PIR_OP_VA_ARG ||
        ins->op == PIR_OP_VA_ARG_BUF || ins->op == PIR_OP_VA_COPY ||
        ins->op == PIR_OP_VA_END ||
        ins->op == PIR_OP_DBG_DECLARE) {
        return true;
    }
    return false;
}

static bool unsw_val_outside_dom(const PirFunction *fn, const PirDom *dom,
                                 const PirLoop *lp, PirValueId v) {
    if (v >= fn->values.len) return false;
    PirBlockId db = fn->values.data[v].def_block;
    if (db == PIR_INVALID_ID) return true; /* Function parameter */
    if (db < lp->num_blocks && lp->in_loop[db]) return false;
    return db < dom->num_blocks && pir_dom_dominates(dom, db, lp->header);
}

static bool unsw_cond_is_invariant(const PirModule *mod, const PirFunction *fn,
                                   const PirDom *dom, const PirLoop *lp,
                                   PirOperand cop, bool *needs_hoist_out,
                                   PirBlockId *def_blk_out, PirInstId *def_iid_out) {
    *needs_hoist_out = false;
    *def_blk_out     = PIR_INVALID_ID;
    *def_iid_out     = PIR_INVALID_ID;
    if (cop.kind != PIR_OPER_VAL || cop.u.val >= fn->values.len) return false;
    PirValueId cv = cop.u.val;
    if (unsw_val_outside_dom(fn, dom, lp, cv)) {
        return true;
    }
    /* Allow a single pure hoistable instruction inside the loop whose operands are all
     * defined outside the loop and dominate the header (e.g. cmp_* skipped by LICM). */
    PirBlockId db = fn->values.data[cv].def_block;
    PirInstId did = fn->values.data[cv].def_inst;
    if (db == PIR_INVALID_ID || db >= lp->num_blocks || !lp->in_loop[db] ||
        did == PIR_INVALID_ID || did >= fn->insts.len) {
        return false;
    }
    const PirInst *dins = &fn->insts.data[did];
    if (pir_inst_result_count(dins) != 1u || dins->results[0] != cv) return false;
    if ((pir_inst_effects(mod, fn, dins) & PIR_EFF_PURE_HOISTABLE) == 0u) return false;
    for (uint32_t k = 0u; k < dins->operand_count; ++k) {
        PirOperand op = dins->operands[k];
        if (op.kind == PIR_OPER_UNDEF || pir_op_is_tls_sym(mod, &op)) return false;
        if (op.kind == PIR_OPER_VAL && !unsw_val_outside_dom(fn, dom, lp, op.u.val)) {
            return false;
        }
    }
    *needs_hoist_out = true;
    *def_blk_out     = db;
    *def_iid_out     = did;
    return true;
}

static uint32_t unsw_collect_arm_blocks(const PirFunction *fn, const PirLoop *lp,
                                        PirBlockId cond_blk, PirBlockId chosen_target,
                                        PirBlockId *out_blks, uint32_t max_blks,
                                        uint32_t *out_insts) {
    bool in_set[16];
    memset(in_set, 0, sizeof(in_set));
    uint32_t nlb = lp->blocks.len;
    if (nlb == 0u || nlb > 16u || nlb > max_blks) return 0u;

    PirBlockId hdr = lp->header;
    uint32_t hdr_idx = UINT32_MAX;
    for (uint32_t i = 0u; i < nlb; ++i) {
        if (lp->blocks.data[i] == hdr) { hdr_idx = i; break; }
    }
    if (hdr_idx == UINT32_MAX) return 0u;

    uint32_t qh = 0u, qt = 0u;
    in_set[hdr_idx] = true;
    out_blks[qt++]  = hdr;
    uint32_t inst_cnt = 0u;

    while (qh < qt) {
        PirBlockId u = out_blks[qh++];
        const PirBlock *ublk = &fn->blocks.data[u];
        inst_cnt += pir_block_non_dbg_count(fn, ublk);
        if (ublk->insts.len == 0u) continue;
        if (u == cond_blk) {
            if (chosen_target < lp->num_blocks && lp->in_loop[chosen_target]) {
                for (uint32_t i = 0u; i < nlb; ++i) {
                    if (lp->blocks.data[i] == chosen_target && !in_set[i]) {
                        in_set[i] = true;
                        out_blks[qt++] = chosen_target;
                        break;
                    }
                }
            }
        } else {
            const PirInst *ut = &fn->insts.data[ublk->insts.data[ublk->insts.len - 1u]];
            uint32_t nt = pir_inst_target_count(ut);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBlockId s = pir_inst_target_const(ut, ti)->target;
                if (s < lp->num_blocks && lp->in_loop[s]) {
                    for (uint32_t i = 0u; i < nlb; ++i) {
                        if (lp->blocks.data[i] == s && !in_set[i]) {
                            in_set[i] = true;
                            out_blks[qt++] = s;
                            break;
                        }
                    }
                }
            }
        }
    }
    if (out_insts) *out_insts = inst_cnt;
    return qt;
}

static PirBranchTarget unsw_copy_init_target(PirModule *mod, PirBlockId dst_hdr,
                                             const PirOperand *init_args, uint32_t init_argc) {
    PirBranchTarget bt;
    bt.target    = dst_hdr;
    bt.arg_count = init_argc;
    if (init_argc > 0u && init_args) {
        bt.args = pir_alloc_ops(mod, init_argc);
        memcpy(bt.args, init_args, (size_t)init_argc * sizeof(PirOperand));
    } else {
        bt.args = NULL;
    }
    return bt;
}

static bool unsw_try_one_loop(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                              const PirCfg *cfg, const PirDom *dom, PirLoopInfo *li,
                              uint32_t lidx) {
    enum {
        UNSW_MAX_BR_BLOCKS = 12u,
        UNSW_MAX_SW_BLOCKS = 12u,
        UNSW_MAX_SW_CASES  = 6u,
        UNSW_MAX_ARMS      = 7u,
        UNSW_MAX_LIVE_OUTS = 16u,
        UNSW_MAX_SW_TOTAL  = 260u,
        UNSW_MAX_FN_INSTS  = 8192u
    };

    PirLoop *lp = &li->loops.data[lidx];
    uint32_t orig_nblks = fn->blocks.len;
    PirBlockId hdr = lp->header;
    if (hdr == 0u || hdr >= orig_nblks || !cfg->reachable[hdr]) return false;
    if (lp->blocks.len == 0u || lp->blocks.len > UNSW_MAX_BR_BLOCKS) return false;

    /* Innermost loops only (no nested loop header strictly inside lp). */
    if (!pir_loop_is_innermost(li, lidx)) return false;

    /* Require single-entry natural loop and at least one reachable outside predecessor. */
    bool has_out_pred = false;
    for (uint32_t pi = 0u; pi < cfg->preds[hdr].len; ++pi) {
        PirBlockId pb = cfg->preds[hdr].data[pi];
        if (pb < orig_nblks && cfg->reachable[pb] && !lp->in_loop[pb]) {
            has_out_pred = true;
            break;
        }
    }
    if (!has_out_pred) return false;

    for (uint32_t m = 0u; m < lp->blocks.len; ++m) {
        PirBlockId b = lp->blocks.data[m];
        if (b == hdr) continue;
        for (uint32_t pi = 0u; pi < cfg->preds[b].len; ++pi) {
            PirBlockId pb = cfg->preds[b].data[pi];
            if (pb < orig_nblks && cfg->reachable[pb] && !lp->in_loop[pb]) {
                return false;
            }
        }
    }

    bool tight_gpr = (target != NULL && target->caps.alloc_gpr > 0u &&
                      target->caps.alloc_gpr <= 8u);
    bool has_simd  = (target != NULL && target->caps.max_simd_bits >= 128u);
    uint32_t max_br_insts = tight_gpr ? 45u : (has_simd ? 180u : 80u);
    uint32_t max_sw_insts = tight_gpr ? 45u : 80u;
    bool allow_switch = (target != NULL && target->ptr_bytes >= 4u && target->caps.has_switch);

    /* Validate instructions inside lp and count non-dbg instructions. */
    uint32_t loop_insts = 0u;
    for (uint32_t m = 0u; m < lp->blocks.len; ++m) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[m]];
        if (blk->insts.len == 0u) return false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (unsw_inst_forbidden(mod, ins)) return false;
            if (!pir_inst_is_dbg(ins)) loop_insts++;
        }
    }
    if (loop_insts == 0u || loop_insts > max_br_insts) return false;

    /* Find the best loop-invariant BR or small SWITCH candidate in RPO order. */
    PirBlockId best_cblk      = PIR_INVALID_ID;
    int        best_score     = -1;
    bool       best_hoist     = false;
    PirBlockId best_hblk      = PIR_INVALID_ID;
    PirInstId  best_hiid      = PIR_INVALID_ID;
    uint32_t   best_n_arms    = 0u;
    uint32_t   best_nt        = 0u;
    uint32_t   best_uniq_ti[UNSW_MAX_ARMS];
    uint32_t   best_arm_of_ti[UNSW_MAX_ARMS];
    uint32_t   best_arm_insts[UNSW_MAX_ARMS];

    for (uint32_t ri = 0u; ri < cfg->rpo_len; ++ri) {
        PirBlockId b = cfg->rpo[ri];
        if (b >= lp->num_blocks || !lp->in_loop[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];

        bool is_sw = false;
        if (term->op == PIR_OP_BR && term->operand_count == 1u) {
            if (tight_gpr && lp->blocks.len > 10u) continue;
        } else if (term->op == PIR_OP_SWITCH && term->operand_count == 1u) {
            if (!allow_switch || loop_insts > max_sw_insts ||
                lp->blocks.len > UNSW_MAX_SW_BLOCKS ||
                term->switch_case_count < 2u ||
                term->switch_case_count > UNSW_MAX_SW_CASES) {
                continue;
            }
            bool has_range = false;
            for (uint32_t c = 0u; c < term->switch_case_count; ++c) {
                if (term->switch_cases[c].is_range) { has_range = true; break; }
            }
            if (has_range) continue;
            is_sw = true;
        } else {
            continue;
        }

        bool needs_hoist = false;
        PirBlockId hblk = PIR_INVALID_ID;
        PirInstId  hiid = PIR_INVALID_ID;
        if (!unsw_cond_is_invariant(mod, fn, dom, lp, term->operands[0],
                                    &needs_hoist, &hblk, &hiid)) {
            continue;
        }

        uint32_t nt = pir_inst_target_count(term);
        if (nt < 2u || nt > UNSW_MAX_ARMS) continue;

        uint32_t uniq_ti[UNSW_MAX_ARMS];
        uint32_t arm_of_ti[UNSW_MAX_ARMS];
        uint32_t n_arms = 0u;
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            const PirBranchTarget *bt = pir_inst_target_const(term, ti);
            uint32_t found = UINT32_MAX;
            for (uint32_t a = 0u; a < n_arms; ++a) {
                if (pir_branch_target_equal(bt, pir_inst_target_const(term, uniq_ti[a]))) {
                    found = a;
                    break;
                }
            }
            if (found != UINT32_MAX) {
                arm_of_ti[ti] = found;
            } else {
                arm_of_ti[ti] = n_arms;
                uniq_ti[n_arms++] = ti;
            }
        }
        if (n_arms < 2u) continue;

        uint32_t arm_insts[UNSW_MAX_ARMS];
        uint32_t total_all_arms = 0u;
        uint32_t max_arm_insts  = 0u;
        bool arms_ok = true;
        for (uint32_t a = 0u; a < n_arms; ++a) {
            PirBlockId tmp_blks[16];
            PirBlockId chosen = pir_inst_target_const(term, uniq_ti[a])->target;
            uint32_t a_insts = 0u;
            uint32_t k = unsw_collect_arm_blocks(fn, lp, b, chosen, tmp_blks, 16u, &a_insts);
            if (k == 0u) { arms_ok = false; break; }
            arm_insts[a] = a_insts;
            total_all_arms += a_insts;
            if (a_insts > max_arm_insts) max_arm_insts = a_insts;
        }
        if (!arms_ok) continue;

        uint32_t new_cloned = total_all_arms - max_arm_insts;
        if (is_sw && total_all_arms > UNSW_MAX_SW_TOTAL) continue;
        if (fn->insts.len + new_cloned > UNSW_MAX_FN_INSTS) continue;

        bool dom_latches = licm_block_dominates_latches(cfg, dom, lp, b);
        int score = (dom_latches ? 2 : 0) + (is_sw ? 1 : 0);
        if (score > best_score) {
            best_score  = score;
            best_cblk   = b;
            best_hoist  = needs_hoist;
            best_hblk   = hblk;
            best_hiid   = hiid;
            best_n_arms = n_arms;
            best_nt     = nt;
            memcpy(best_uniq_ti,   uniq_ti,   (size_t)n_arms * sizeof(uint32_t));
            memcpy(best_arm_of_ti, arm_of_ti, (size_t)nt     * sizeof(uint32_t));
            memcpy(best_arm_insts, arm_insts, (size_t)n_arms * sizeof(uint32_t));
        }
    }
    if (best_cblk == PIR_INVALID_ID) return false;

    /* Check bare live-out values defined inside lp and used outside lp. */
    uint32_t orig_nvals = fn->values.len;
    bool *in_lp_val = (bool *)calloc(orig_nvals > 0u ? orig_nvals : 1u, sizeof(bool));
    bool *lo_use_blk = (bool *)calloc(orig_nblks > 0u ? orig_nblks : 1u, sizeof(bool));
    if (!in_lp_val || !lo_use_blk) abort();

    for (uint32_t m = 0u; m < lp->blocks.len; ++m) {
        const PirBlock *blk = &fn->blocks.data[lp->blocks.data[m]];
        for (uint32_t p = 0u; p < blk->params.len; ++p) {
            if (blk->params.data[p] < orig_nvals) in_lp_val[blk->params.data[p]] = true;
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t rc = pir_inst_result_count(ins);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId rv = pir_inst_result(ins, r);
                if (rv < orig_nvals) in_lp_val[rv] = true;
            }
        }
    }
    if (best_hoist && best_hiid < fn->insts.len) {
        PirValueId hv = fn->insts.data[best_hiid].results[0];
        if (hv < orig_nvals) in_lp_val[hv] = false;
    }

    PirValueId live_outs[UNSW_MAX_LIVE_OUTS];
    uint32_t n_lo = 0u;
    bool too_many_lo = false;
    for (uint32_t ob = 0u; ob < orig_nblks && !too_many_lo; ++ob) {
        if (lp->in_loop[ob]) continue;
        const PirBlock *oblk = &fn->blocks.data[ob];
        for (uint32_t j = 0u; j < oblk->insts.len && !too_many_lo; ++j) {
            const PirInst *ins = &fn->insts.data[oblk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL &&
                    ins->operands[k].u.val < orig_nvals &&
                    in_lp_val[ins->operands[k].u.val]) {
                    PirValueId lv = ins->operands[k].u.val;
                    lo_use_blk[ob] = true;
                    bool dup = false;
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        if (live_outs[q] == lv) { dup = true; break; }
                    }
                    if (!dup) {
                        if (n_lo >= UNSW_MAX_LIVE_OUTS) { too_many_lo = true; break; }
                        live_outs[n_lo++] = lv;
                    }
                }
            }
            if (too_many_lo) break;
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt && !too_many_lo; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    if (bt->args[ai].kind == PIR_OPER_VAL &&
                        bt->args[ai].u.val < orig_nvals &&
                        in_lp_val[bt->args[ai].u.val]) {
                        PirValueId lv = bt->args[ai].u.val;
                        lo_use_blk[ob] = true;
                        bool dup = false;
                        for (uint32_t q = 0u; q < n_lo; ++q) {
                            if (live_outs[q] == lv) { dup = true; break; }
                        }
                        if (!dup) {
                            if (n_lo >= UNSW_MAX_LIVE_OUTS) { too_many_lo = true; break; }
                            live_outs[n_lo++] = lv;
                        }
                    }
                }
            }
        }
    }

    PirBlockId lcssa_exit = PIR_INVALID_ID;
    if (too_many_lo) {
        free(lo_use_blk);
        free(in_lp_val);
        return false;
    }
    if (n_lo > 0u) {
        /* Find a dedicated exit block whose predecessors are ALL inside lp (even unreachable
         * ones) and that dominates every reachable outside use block, with every live-out
         * def dominating all predecessors of that exit block. */
        for (uint32_t m = 0u; m < lp->blocks.len && lcssa_exit == PIR_INVALID_ID; ++m) {
            PirBlockId b = lp->blocks.data[m];
            const PirBlock *blk = &fn->blocks.data[b];
            const PirInst *bt_ins = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            uint32_t nt = pir_inst_target_count(bt_ins);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBlockId eb = pir_inst_target_const(bt_ins, ti)->target;
                if (eb == 0u || eb >= orig_nblks || lp->in_loop[eb] || !cfg->reachable[eb]) {
                    continue;
                }
                bool eb_ok = true;
                for (uint32_t ob = 0u; ob < orig_nblks && eb_ok; ++ob) {
                    if (lo_use_blk[ob] && cfg->reachable[ob] && !pir_dom_dominates(dom, eb, ob)) {
                        eb_ok = false;
                    }
                }
                if (!eb_ok) continue;
                /* Check ALL blocks in fn that target eb (reachable or unreachable). */
                for (uint32_t pb = 0u; pb < orig_nblks && eb_ok; ++pb) {
                    const PirBlock *pblk = &fn->blocks.data[pb];
                    if (pblk->insts.len == 0u) continue;
                    const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                    uint32_t pnt = pir_inst_target_count(pt);
                    bool targets_eb = false;
                    for (uint32_t pti = 0u; pti < pnt; ++pti) {
                        if (pir_inst_target_const(pt, pti)->target == eb) {
                            targets_eb = true;
                            break;
                        }
                    }
                    if (!targets_eb) continue;
                    if (!lp->in_loop[pb]) {
                        eb_ok = false;
                        break;
                    }
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        PirBlockId db = fn->values.data[live_outs[q]].def_block;
                        if (db == PIR_INVALID_ID || db >= dom->num_blocks ||
                            !pir_dom_dominates(dom, db, pb)) {
                            eb_ok = false;
                            break;
                        }
                    }
                }
                if (eb_ok) {
                    lcssa_exit = eb;
                    break;
                }
            }
        }
        if (lcssa_exit == PIR_INVALID_ID) {
            free(lo_use_blk);
            free(in_lp_val);
            return false;
        }
    }
    free(lo_use_blk);
    free(in_lp_val);

    /* Validate hoist instruction index before mutating any IR. */
    uint32_t hoist_idx = UINT32_MAX;
    if (best_hoist) {
        const PirBlock *hblk = &fn->blocks.data[best_hblk];
        for (uint32_t j = 0u; j + 1u < hblk->insts.len; ++j) {
            if (hblk->insts.data[j] == best_hiid) { hoist_idx = j; break; }
        }
        if (hoist_idx == UINT32_MAX) return false;
    }

    /* === Commit Unswitching === */

    /* 1. Materialize LCSSA block params on lcssa_exit for any bare live-out values. */
    if (n_lo > 0u) {
        PirValueId lcssa_params[UNSW_MAX_LIVE_OUTS];
        for (uint32_t q = 0u; q < n_lo; ++q) {
            PirValueId lv = live_outs[q];
            PirType vty   = fn->values.data[lv].type;
            uint32_t pidx = fn->blocks.data[lcssa_exit].params.len;
            PirValueId pv = pir_fn_new_val(mod, fn, "lcssa", vty, lcssa_exit, PIR_INVALID_ID, pidx);
            PIR_VEC_PUSH(&fn->blocks.data[lcssa_exit].params, pv);
            lcssa_params[q] = pv;
        }
        for (uint32_t m = 0u; m < lp->blocks.len; ++m) {
            PirBlockId b = lp->blocks.data[m];
            PirInstId tid = fn->blocks.data[b].insts.data[fn->blocks.data[b].insts.len - 1u];
            PirInst *t = &fn->insts.data[tid];
            uint32_t nt = pir_inst_target_count(t);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBranchTarget *bt = pir_inst_target(t, ti);
                if (bt->target == lcssa_exit) {
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        PirValueId lv = live_outs[q];
                        licm_append_edge_arg(mod, bt, pir_op_val(lv, fn->values.data[lv].type));
                    }
                }
            }
        }
        for (uint32_t ob = 0u; ob < orig_nblks; ++ob) {
            if (lp->in_loop[ob]) continue;
            const PirBlock *oblk = &fn->blocks.data[ob];
            for (uint32_t j = 0u; j < oblk->insts.len; ++j) {
                PirInst *ins = &fn->insts.data[oblk->insts.data[j]];
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind != PIR_OPER_VAL) continue;
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        if (ins->operands[k].u.val == live_outs[q]) {
                            ins->operands[k].u.val = lcssa_params[q];
                            break;
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBranchTarget *bt = pir_inst_target(ins, ti);
                    for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                        if (bt->args[ai].kind != PIR_OPER_VAL) continue;
                        for (uint32_t q = 0u; q < n_lo; ++q) {
                            if (bt->args[ai].u.val == live_outs[q]) {
                                bt->args[ai].u.val = lcssa_params[q];
                                break;
                            }
                        }
                    }
                }
            }
        }
    }

    /* 2. Ensure dedicated preheader ending in JMP hdr(init_args). */
    PirBlockId pre = pir_loop_ensure_preheader(mod, fn, cfg, lp);
    if (pre == PIR_INVALID_ID) return false;

    /* 3. Hoist pure invariant condition instruction into preheader if needed. */
    if (best_hoist) {
        hoist_inst(fn, best_hblk, hoist_idx, pre);
    }

    /* 4. Put the largest arm in slot 0 (kept in-place in original loop) so clones are minimal. */
    uint32_t largest_a = 0u;
    for (uint32_t a = 1u; a < best_n_arms; ++a) {
        if (best_arm_insts[a] > best_arm_insts[largest_a]) {
            largest_a = a;
        }
    }
    if (largest_a != 0u) {
        uint32_t tmp_ti = best_uniq_ti[0];
        best_uniq_ti[0] = best_uniq_ti[largest_a];
        best_uniq_ti[largest_a] = tmp_ti;
        for (uint32_t ti = 0u; ti < best_nt; ++ti) {
            if (best_arm_of_ti[ti] == 0u) best_arm_of_ti[ti] = largest_a;
            else if (best_arm_of_ti[ti] == largest_a) best_arm_of_ti[ti] = 0u;
        }
    }

    /* Snapshot preheader JMP init_args and cond_blk's terminator before cloning. */
    PirInstId pre_tid = fn->blocks.data[pre].insts.data[fn->blocks.data[pre].insts.len - 1u];
    const PirInst *pre_term_ro = &fn->insts.data[pre_tid];
    if (pre_term_ro->op != PIR_OP_JMP || pre_term_ro->targets[0].target != hdr) return false;
    uint32_t init_argc = pre_term_ro->targets[0].arg_count;
    PirOperand init_args_stack[32];
    PirOperand *init_args = (init_argc <= 32u)
        ? init_args_stack
        : (PirOperand *)malloc((size_t)init_argc * sizeof(PirOperand));
    if (init_argc > 32u && !init_args) abort();
    if (init_argc > 0u && pre_term_ro->targets[0].args) {
        memcpy(init_args, pre_term_ro->targets[0].args, (size_t)init_argc * sizeof(PirOperand));
    }

    PirInstId cond_tid = fn->blocks.data[best_cblk].insts.data[fn->blocks.data[best_cblk].insts.len - 1u];
    PirInst cond_term_snap = fn->insts.data[cond_tid];

    uint32_t cur_nblks = fn->blocks.len;
    uint32_t cur_nvals = fn->values.len;
    PirBlockId *blk_map = (PirBlockId *)malloc((cur_nblks > 0u ? cur_nblks : 1u) * sizeof(PirBlockId));
    PirValueId *val_map = (PirValueId *)malloc((cur_nvals > 0u ? cur_nvals : 1u) * sizeof(PirValueId));
    if (!blk_map || !val_map) abort();

    /* 5. Clone reachable-in-arm loop bodies for arms 1 .. best_n_arms - 1. */
    PirBlockId arm_hdr[UNSW_MAX_ARMS];
    arm_hdr[0] = hdr;

    for (uint32_t a = 1u; a < best_n_arms; ++a) {
        PirBranchTarget orig_bt = *pir_inst_target_const(&cond_term_snap, best_uniq_ti[a]);
        PirBlockId arm_blks[16];
        uint32_t k = unsw_collect_arm_blocks(fn, lp, best_cblk, orig_bt.target,
                                             arm_blks, 16u, NULL);
        if (k == 0u) {
            /* Should never happen since pre-check succeeded. */
            arm_hdr[a] = hdr;
            continue;
        }

        PirBlockId clone_bids[16];
        uint32_t   orig_lens[16];
        for (uint32_t m = 0u; m < k; ++m) {
            PirBlockId ob = arm_blks[m];
            orig_lens[m]  = fn->blocks.data[ob].insts.len;
            clone_bids[m] = pir_fn_new_block(mod, fn, "unsw", fn->blocks.data[ob].src_line);
        }
        arm_hdr[a] = clone_bids[0];

        for (uint32_t bi = 0u; bi < cur_nblks; ++bi) blk_map[bi] = PIR_INVALID_ID;
        for (uint32_t m = 0u; m < k; ++m) blk_map[arm_blks[m]] = clone_bids[m];
        for (uint32_t vi = 0u; vi < cur_nvals; ++vi) val_map[vi] = PIR_INVALID_ID;

        /* Clone block parameters for all cloned blocks (including header). */
        for (uint32_t m = 0u; m < k; ++m) {
            PirBlockId ob = arm_blks[m];
            PirBlockId db = clone_bids[m];
            uint32_t np = fn->blocks.data[ob].params.len;
            for (uint32_t p = 0u; p < np; ++p) {
                PirValueId old_p = fn->blocks.data[ob].params.data[p];
                PirType pty = fn->values.data[old_p].type;
                PirValueId new_p = pir_fn_new_val(mod, fn, "unsw_p", pty, db, PIR_INVALID_ID, p);
                PIR_VEC_PUSH(&fn->blocks.data[db].params, new_p);
                if (old_p < cur_nvals) val_map[old_p] = new_p;
            }
        }

        /* Pass 1: pre-allocate all instruction result ValueIds across the cloned blocks. */
        for (uint32_t m = 0u; m < k; ++m) {
            PirBlockId ob = arm_blks[m];
            PirBlockId db = clone_bids[m];
            uint32_t limit = (ob == best_cblk) ? (orig_lens[m] - 1u) : orig_lens[m];
            for (uint32_t j = 0u; j < limit; ++j) {
                PirInstId oiid = fn->blocks.data[ob].insts.data[j];
                const PirInst *orig = &fn->insts.data[oiid];
                uint32_t rc = pir_inst_result_count(orig);
                for (uint32_t r = 0u; r < rc; ++r) {
                    PirValueId old_rv = pir_inst_result(orig, r);
                    if (old_rv != PIR_INVALID_ID && old_rv < cur_nvals) {
                        PirType rty = fn->values.data[old_rv].type;
                        PirValueId nrv = pir_fn_new_val(mod, fn, "unsw", rty, db, PIR_INVALID_ID, r);
                        val_map[old_rv] = nrv;
                    }
                }
            }
        }

        /* Pass 2: clone instructions with remapped operands, results, and branch targets. */
        for (uint32_t m = 0u; m < k; ++m) {
            PirBlockId ob = arm_blks[m];
            PirBlockId db = clone_bids[m];
            uint32_t limit = (ob == best_cblk) ? (orig_lens[m] - 1u) : orig_lens[m];
            for (uint32_t j = 0u; j < limit; ++j) {
                PirInstId oiid = fn->blocks.data[ob].insts.data[j];
                PirInst orig = fn->insts.data[oiid];
                PirInst ni = pir_clone_inst_remapped(mod, fn, db, &orig,
                                                     val_map, cur_nvals,
                                                     blk_map, cur_nblks, NULL);
                pir_fn_append_inst(fn, &fn->blocks.data[db].insts, ni);
            }
            if (ob == best_cblk) {
                PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID),
                                            cond_term_snap.src_line, cond_term_snap.loc_idx);
                jmp.targets[0].target = (orig_bt.target < cur_nblks &&
                                         blk_map[orig_bt.target] != PIR_INVALID_ID)
                                        ? blk_map[orig_bt.target] : orig_bt.target;
                jmp.targets[0].arg_count = orig_bt.arg_count;
                if (orig_bt.arg_count > 0u && orig_bt.args) {
                    jmp.targets[0].args = pir_alloc_ops(mod, orig_bt.arg_count);
                    for (uint32_t ai = 0u; ai < orig_bt.arg_count; ++ai) {
                        PirOperand op = orig_bt.args[ai];
                        if (op.kind == PIR_OPER_VAL && op.u.val < cur_nvals &&
                            val_map[op.u.val] != PIR_INVALID_ID) {
                            op.u.val = val_map[op.u.val];
                        }
                        jmp.targets[0].args[ai] = op;
                    }
                }
                pir_fn_append_inst(fn, &fn->blocks.data[db].insts, jmp);
            }
        }
    }

    /* 6. Specialize arm 0 (original loop) in place: replace cond_blk terminator with JMP. */
    {
        PirBranchTarget orig_bt0 = *pir_inst_target_const(&cond_term_snap, best_uniq_ti[0]);
        PirInst *cterm = &fn->insts.data[cond_tid];
        cterm->op                 = PIR_OP_JMP;
        cterm->ty                 = pir_type_scalar(PIR_SCALAR_VOID);
        cterm->flags              = PIR_FLAG_NONE;
        cterm->operands           = NULL;
        cterm->operand_count      = 0u;
        cterm->targets[0]         = orig_bt0;
        cterm->targets[1].target    = PIR_INVALID_ID;
        cterm->targets[1].args      = NULL;
        cterm->targets[1].arg_count = 0u;
        cterm->switch_cases       = NULL;
        cterm->switch_case_count  = 0u;
    }

    /* 7. Rewrite preheader terminator from JMP to BR / SWITCH dispatching to arm headers. */
    {
        PirInst *pterm = &fn->insts.data[pre_tid];
        pterm->flags         = PIR_FLAG_NONE;
        pterm->operand_count = 1u;
        pterm->operands      = pir_alloc_ops(mod, 1u);
        pterm->operands[0]   = cond_term_snap.operands[0];
        if (cond_term_snap.op == PIR_OP_BR) {
            pterm->op                = PIR_OP_BR;
            pterm->ty                = cond_term_snap.ty;
            pterm->targets[0]        = unsw_copy_init_target(mod, arm_hdr[best_arm_of_ti[0]],
                                                             init_args, init_argc);
            pterm->targets[1]        = unsw_copy_init_target(mod, arm_hdr[best_arm_of_ti[1]],
                                                             init_args, init_argc);
            pterm->switch_cases      = NULL;
            pterm->switch_case_count = 0u;
        } else {
            uint32_t nc = cond_term_snap.switch_case_count;
            pterm->op                   = PIR_OP_SWITCH;
            pterm->ty                   = cond_term_snap.ty;
            pterm->targets[0]           = unsw_copy_init_target(mod, arm_hdr[best_arm_of_ti[0]],
                                                                init_args, init_argc);
            pterm->targets[1].target    = PIR_INVALID_ID;
            pterm->targets[1].args      = NULL;
            pterm->targets[1].arg_count = 0u;
            pterm->switch_case_count    = nc;
            pterm->switch_cases         = (PirSwitchCase *)pir_arena_alloc(
                &mod->arena, (size_t)nc * sizeof(PirSwitchCase));
            for (uint32_t c = 0u; c < nc; ++c) {
                pterm->switch_cases[c] = cond_term_snap.switch_cases[c];
                pterm->switch_cases[c].target = unsw_copy_init_target(
                    mod, arm_hdr[best_arm_of_ti[c + 1u]], init_args, init_argc);
            }
        }
    }

    free(val_map);
    free(blk_map);
    if (init_args != init_args_stack) free(init_args);

    pir_fn_sanitize_dbg_refs(fn);
    return true;
}

bool pir_opt_loop_unswitch(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (!fn || fn->blocks.len < 2u || fn->insts.len > 4096u) return false;
    bool overall_changed = false;

    for (uint32_t unsw_cnt = 0u; unsw_cnt < 8u && fn->insts.len <= 8192u; ++unsw_cnt) {
        PirCfg cfg;
        pir_cfg_build(&cfg, fn);
        if (!pir_cfg_has_backedge(&cfg)) {
            pir_cfg_destroy(&cfg);
            break;
        }
        PirDom dom;
        PirLoopInfo li;
        pir_dom_build(&dom, &cfg);
        pir_loops_build(&li, &cfg, &dom);

        bool changed = false;
        uint32_t nl = li.loops.len;
        if (nl > 0u) {
            uint32_t *order = licm_sort_loops_innermost(&li);
            for (uint32_t oi = 0u; oi < nl; ++oi) {
                if (unsw_try_one_loop(mod, fn, target, &cfg, &dom, &li, order[oi])) {
                    changed = true;
                    break;
                }
            }
            free(order);
        }

        pir_loops_destroy(&li);
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);

        if (!changed) break;
        overall_changed = true;
    }

    return overall_changed;
}
