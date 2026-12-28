/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "opt/opt.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "analysis/alias.h"
#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "analysis/loops.h"
#include "lower/lower.h"
#include "target/target.h"

static bool target_eq(const PirBranchTarget *a, const PirBranchTarget *b) {
    if (a->target != b->target || a->arg_count != b->arg_count) return false;
    for (uint32_t i = 0u; i < a->arg_count; ++i) {
        if (!pir_operand_eq_exact(a->args[i], b->args[i])) return false;
    }
    return true;
}

static void switch_norm_u128(uint64_t lo, uint64_t hi, bool is_neg, uint32_t bits,
                             uint64_t *out_lo, uint64_t *out_hi) {
    if (is_neg) {
        uint64_t nlo = ~lo + 1u;
        uint64_t cy  = (nlo == 0u) ? 1u : 0u;
        lo = nlo;
        hi = ~hi + cy;
    }
    if (bits < 64u) {
        lo &= pir_mask_bits(bits);
        hi = 0u;
    } else if (bits == 64u) {
        hi = 0u;
    }
    *out_lo = lo;
    *out_hi = hi;
}

static void switch_signed_key(uint64_t *lo, uint64_t *hi, uint32_t bits) {
    if (bits == 128u) {
        *hi ^= UINT64_C(1) << 63u;
    } else if (bits > 0u && bits <= 64u) {
        *lo ^= UINT64_C(1) << (bits - 1u);
    }
}

static bool switch_u128_le(uint64_t a_lo, uint64_t a_hi, uint64_t b_lo, uint64_t b_hi) {
    return (a_hi < b_hi) || (a_hi == b_hi && a_lo <= b_lo);
}

static bool switch_case_matches(const PirSwitchCase *sc, uint64_t mv_lo, uint64_t mv_hi,
                                uint32_t bits) {
    uint64_t ulo_lo = 0u, ulo_hi = 0u;
    switch_norm_u128(sc->lo_lo, sc->lo_hi, sc->lo_neg, bits, &ulo_lo, &ulo_hi);
    if (!sc->is_range) {
        return mv_lo == ulo_lo && mv_hi == ulo_hi;
    }
    uint64_t uhi_lo = 0u, uhi_hi = 0u;
    switch_norm_u128(sc->hi_lo, sc->hi_hi, sc->hi_neg, bits, &uhi_lo, &uhi_hi);
    if (sc->is_signed_range) {
        uint64_t k_mv_lo = mv_lo, k_mv_hi = mv_hi;
        switch_signed_key(&k_mv_lo, &k_mv_hi, bits);
        switch_signed_key(&ulo_lo, &ulo_hi, bits);
        switch_signed_key(&uhi_lo, &uhi_hi, bits);
        return switch_u128_le(ulo_lo, ulo_hi, k_mv_lo, k_mv_hi) &&
               switch_u128_le(k_mv_lo, k_mv_hi, uhi_lo, uhi_hi);
    }
    return switch_u128_le(ulo_lo, ulo_hi, mv_lo, mv_hi) &&
           switch_u128_le(mv_lo, mv_hi, uhi_lo, uhi_hi);
}

static bool is_bare_unreachable_block(const PirFunction *fn, PirBlockId tid) {
    if (tid == 0u || tid >= fn->blocks.len) return false;
    const PirBlock *tb = &fn->blocks.data[tid];
    if (tb->insts.len == 0u) return false;
    const PirInst *tt = &fn->insts.data[tb->insts.data[tb->insts.len - 1u]];
    if (tt->op != PIR_OP_UNREACHABLE) return false;
    return pir_block_non_dbg_count(fn, tb) == 1u;
}

static bool fold_const_terminators(PirFunction *fn, uint8_t ptr_bytes) {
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
            } else {
                bool u0 = is_bare_unreachable_block(fn, term->targets[0].target);
                bool u1 = is_bare_unreachable_block(fn, term->targets[1].target);
                if (u0 != u1) {
                    PirBranchTarget chosen = u0 ? term->targets[1] : term->targets[0];
                    term->op = PIR_OP_JMP;
                    term->operand_count = 0u;
                    term->operands = NULL;
                    term->targets[0] = chosen;
                    memset(&term->targets[1], 0, sizeof(term->targets[1]));
                    term->targets[1].target = PIR_INVALID_ID;
                    changed = true;
                }
            }
        } else if (term->op == PIR_OP_SWITCH) {
            PirOperand imm;
            if (pir_op_const_int_op(fn, term->operands[0], &imm)) {
                uint32_t bits = pir_type_bits(term->ty, ptr_bytes);
                if (bits == 0u) bits = 64u;
                uint64_t mv_lo = 0u, mv_hi = 0u;
                switch_norm_u128(imm.u.imm_int.lo, imm.u.imm_int.hi, imm.u.imm_int.is_negative,
                                 bits, &mv_lo, &mv_hi);
                PirBranchTarget chosen = term->targets[0];
                for (uint32_t c = 0u; c < term->switch_case_count; ++c) {
                    const PirSwitchCase *sc = &term->switch_cases[c];
                    if (switch_case_matches(sc, mv_lo, mv_hi, bits)) {
                        chosen = sc->target;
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
        uint32_t nt = pir_inst_target_count(term);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBranchTarget *bt = pir_inst_target(term, ti);
            if (bt->target < n) bt->target = remap[bt->target];
        }
    }
    free(remap);
    return true;
}

static bool merge_single_pred(PirModule *mod, PirFunction *fn, const PirCfg *cfg) {
    uint32_t nblks = fn->blocks.len;
    uint32_t nvals = fn->values.len;
    bool *merged = (bool *)calloc(nblks + 1u, sizeof(bool));
    PirValueId *remap = (PirValueId *)malloc((nvals + 1u) * sizeof(PirValueId));
    if (!merged || !remap) abort();
    for (uint32_t v = 0u; v < nvals; ++v) remap[v] = PIR_INVALID_ID;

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
                    PirValueId rv = pir_val_alias_resolve(remap, nvals, arg.u.val);
                    if (pv < nvals && pv != rv) {
                        remap[pv] = rv;
                        any_remap = true;
                    }
                } else {
                    PirType pty = fn->values.data[pv].type;
                    (void)pir_emit_materialize_op(mod, fn, a, &fn->blocks.data[a].insts,
                                                  pv, "mp", pty, arg, src_line, 0u);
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
        pir_fn_apply_val_alias(fn, remap, nvals);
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
    uint32_t *use_counts = NULL;
    uint32_t uc_nvals = fn->values.len;
    for (uint32_t b = 1u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        PirBlock *bb = &fn->blocks.data[b];
        if (bb->params.len > 16u || bb->insts.len == 0u || pir_block_non_dbg_count(fn, bb) != 1u) continue;
        PirInst *jmp = &fn->insts.data[bb->insts.data[bb->insts.len - 1u]];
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
            if (ok) {
                if (!use_counts) {
                    use_counts = pir_fn_build_use_counts(fn);
                }
                for (uint32_t k = 0u; k < nparams; ++k) {
                    PirValueId pv = bb->params.data[k];
                    uint32_t in_b_uses = 0u;
                    for (uint32_t a = 0u; a < jmp->targets[0].arg_count; ++a) {
                        if (jmp->targets[0].args[a].kind == PIR_OPER_VAL &&
                            jmp->targets[0].args[a].u.val == pv) {
                            in_b_uses++;
                        }
                    }
                    if (pv >= uc_nvals || use_counts[pv] != in_b_uses) {
                        ok = false;
                        break;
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
            if (pt->op == PIR_OP_JMP || pt->op == PIR_OP_BR || pt->op == PIR_OP_SWITCH) {
                uint32_t nt = pir_inst_target_count(pt);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBranchTarget *bt = pir_inst_target(pt, ti);
                    if (bt->target == b && bt->arg_count == nparams) {
                        *bt = (nparams == 0u)
                            ? clone_branch_target(mod, jmp->targets[0])
                            : subst_branch_target_params(mod, &jmp->targets[0], bb->params.data,
                                                         nparams, bt->args);
                        changed = true;
                    }
                }
            }
        }
    }
    free(use_counts);
    return changed;
}

static bool ifc_op_upper_bound_u64(const PirFunction *fn, PirOperand op, uint32_t depth,
                                   uint64_t *max_out) {
    if (depth > 4u) return false;
    uint64_t cv = 0u;
    if (pir_op_const_int(fn, op, &cv)) {
        if (op.kind == PIR_OPER_IMM_INT && op.u.imm_int.is_negative) return false;
        if (cv > UINT64_C(0x100000)) return false;
        *max_out = cv;
        return true;
    }
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirType vty = fn->values.data[op.u.val].type;
    uint32_t vbits = pir_scalar_int_bits(vty);
    if (vbits == 8u) {
        *max_out = 255u;
        return true;
    }
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_ZEXT && d->operand_count == 1u) {
        uint32_t sb = pir_scalar_int_bits(d->operands[0].type);
        if (sb == 8u) { *max_out = 255u; return true; }
        if (sb == 16u) { *max_out = 65535u; return true; }
    }
    if (d->op == PIR_OP_AND && d->operand_count == 2u) {
        uint64_t m = 0u;
        if ((pir_op_const_int(fn, d->operands[1], &m) && m <= UINT64_C(0x10000)) ||
            (pir_op_const_int(fn, d->operands[0], &m) && m <= UINT64_C(0x10000))) {
            *max_out = m;
            return true;
        }
    }
    if (d->op == PIR_OP_SHL && d->operand_count == 2u &&
        (d->flags & PIR_FLAG_TRAP) == 0u) {
        uint64_t sh = 0u, inner = 0u;
        if (pir_op_const_int(fn, d->operands[1], &sh) && sh <= 3u &&
            ifc_op_upper_bound_u64(fn, d->operands[0], depth + 1u, &inner)) {
            *max_out = inner << sh;
            return true;
        }
    }
    if (d->op == PIR_OP_ADD && d->operand_count == 2u &&
        (d->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
        uint64_t m0 = 0u, m1 = 0u;
        if (ifc_op_upper_bound_u64(fn, d->operands[0], depth + 1u, &m0) &&
            ifc_op_upper_bound_u64(fn, d->operands[1], depth + 1u, &m1) &&
            m0 + m1 <= UINT64_C(0x100000)) {
            *max_out = m0 + m1;
            return true;
        }
    }
    return false;
}

/* True iff `ins` is a provably in-bounds, properly aligned, non-volatile load from an
 * immutable defined `.rodata` global in address space 0 (100% trap-free and race-free). */
static bool is_safe_rodata_table_load(const PirModule *mod, const PirFunction *fn,
                                      const PirTargetSpec *target, const PirInst *ins) {
    if (!mod || !fn || !ins || ins->op != PIR_OP_LOAD) return false;
    if ((ins->flags & PIR_FLAG_VOLATILE) != 0u || ins->operand_count != 1u) return false;
    if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return false;
    if (ins->ty.kind != PIR_TYPE_SCALAR) return false;
    uint8_t ptr_b = target ? target->ptr_bytes : 8u;
    uint32_t lbits = pir_type_bits(ins->ty, ptr_b);
    if (lbits == 0u || (lbits & 7u) != 0u) return false;
    uint64_t lbytes = (uint64_t)(lbits / 8u);
    uint32_t lalign = ins->align ? ins->align : 1u;

    PirOperand cur = ins->operands[0];
    uint64_t max_off = 0u;
    for (uint32_t step = 0u; step < 3u; ++step) {
        if (cur.kind == PIR_OPER_SYM) {
            if (cur.u.sym.is_func || cur.u.sym.offset < 0) return false;
            uint32_t gid = pir_mod_find_global(mod, &cur);
            if (gid == PIR_INVALID_ID) return false;
            const PirGlobal *g = &mod->globals.data[gid];
            if (g->seg != PIR_GSEG_RODATA || g->addrspace != 0u ||
                g->linkage == PIR_LINK_EXTERN || g->linkage == PIR_LINK_WEAK) {
                return false;
            }
            uint32_t galign = g->align ? g->align : 1u;
            if (lalign > 1u && galign < lalign) return false;
            uint64_t gsz = pir_global_byte_size(g, ptr_b);
            uint64_t total_end = (uint64_t)cur.u.sym.offset + max_off + lbytes;
            return total_end <= gsz;
        }
        if (cur.kind != PIR_OPER_VAL || cur.u.val >= fn->values.len) return false;
        PirInstId did = fn->values.data[cur.u.val].def_inst;
        if (did == PIR_INVALID_ID) return false;
        const PirInst *d = &fn->insts.data[did];
        if (d->op == PIR_OP_ADDR && d->operand_count == 1u) {
            cur = d->operands[0];
            continue;
        }
        if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u) {
            uint64_t ob = 0u;
            if (!ifc_op_upper_bound_u64(fn, d->operands[1], 0u, &ob)) return false;
            if (lalign > 1u) {
                /* Only permit multi-byte aligned speculative loads when offset is known aligned. */
                uint64_t cv = 0u;
                bool off_aligned = false;
                if (pir_op_const_int(fn, d->operands[1], &cv)) {
                    off_aligned = ((cv & (uint64_t)(lalign - 1u)) == 0u);
                } else if (d->operands[1].kind == PIR_OPER_VAL &&
                           d->operands[1].u.val < fn->values.len) {
                    PirInstId oid = fn->values.data[d->operands[1].u.val].def_inst;
                    if (oid != PIR_INVALID_ID && fn->insts.data[oid].op == PIR_OP_SHL &&
                        fn->insts.data[oid].operand_count == 2u) {
                        uint64_t sh = 0u;
                        if (pir_op_const_int(fn, fn->insts.data[oid].operands[1], &sh) &&
                            sh < 8u && ((UINT64_C(1) << sh) >= (uint64_t)lalign)) {
                            off_aligned = true;
                        }
                    }
                }
                if (!off_aligned) return false;
            }
            max_off += ob;
            cur = d->operands[0];
            continue;
        }
        return false;
    }
    return false;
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
    if (op == PIR_OP_CONST || op == PIR_OP_COPY || op == PIR_OP_SELECT ||
        op == PIR_OP_ADD || op == PIR_OP_SUB || op == PIR_OP_MUL ||
        op == PIR_OP_NEG || op == PIR_OP_NOT || op == PIR_OP_ABS ||
        op == PIR_OP_MIN_S || op == PIR_OP_MIN_U ||
        op == PIR_OP_MAX_S || op == PIR_OP_MAX_U ||
        op == PIR_OP_AND || op == PIR_OP_OR || op == PIR_OP_XOR ||
        op == PIR_OP_SHL || op == PIR_OP_SHR || op == PIR_OP_SAR ||
        op == PIR_OP_ZEXT || op == PIR_OP_SEXT || op == PIR_OP_TRUNC ||
        op == PIR_OP_FADD || op == PIR_OP_FSUB ||
        op == PIR_OP_FMUL || op == PIR_OP_FNEG || op == PIR_OP_FABS ||
        op == PIR_OP_SITOFP ||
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
static void hoist_spec_range_ex(PirFunction *fn, PirBlockId dst, PirBlockId src,
                                uint32_t begin, uint32_t end,
                                uint32_t skip0, uint32_t skip1,
                                uint32_t skip2, uint32_t skip3) {
    for (uint32_t j = begin; j < end; ++j) {
        if (j == skip0 || j == skip1 || j == skip2 || j == skip3) continue;
        PirInstId siid = fn->blocks.data[src].insts.data[j];
        PirInst *sins = &fn->insts.data[siid];
        if (pir_inst_is_dbg(sins)) continue;
        pir_inst_clear_spec_flags(sins);
        PIR_VEC_PUSH(&fn->blocks.data[dst].insts, siid);
        if (sins->results[0] != PIR_INVALID_ID) {
            fn->values.data[sins->results[0]].def_block = dst;
        }
    }
}

static void hoist_spec_range(PirFunction *fn, PirBlockId dst, PirBlockId src,
                             uint32_t begin, uint32_t end, uint32_t skip_idx) {
    hoist_spec_range_ex(fn, dst, src, begin, end, skip_idx, UINT32_MAX, UINT32_MAX, UINT32_MAX);
}

static PirOperand remap_small_op(PirOperand op, const PirValueId *from, const PirValueId *to,
                                 uint32_t count);

static void clone_spec_range(PirModule *mod, PirFunction *fn, PirBlockId dst, PirBlockId src,
                             uint32_t begin, uint32_t end,
                             PirValueId *orig_res, PirValueId *clone_res, uint32_t *n_cloned,
                             uint32_t max_cloned) {
    uint32_t nc = 0u;
    for (uint32_t j = begin; j < end; ++j) {
        PirInstId siid = fn->blocks.data[src].insts.data[j];
        PirInst orig = fn->insts.data[siid];
        if (pir_inst_is_dbg(&orig)) continue;
        PirInst ci = orig;
        pir_inst_clear_spec_flags(&ci);
        if (orig.operand_count > 0u) {
            ci.operands = pir_alloc_ops(mod, orig.operand_count);
            for (uint32_t k = 0u; k < orig.operand_count; ++k) {
                ci.operands[k] = remap_small_op(orig.operands[k], orig_res, clone_res, nc);
            }
        } else {
            ci.operands = NULL;
        }
        if (orig.results[0] != PIR_INVALID_ID) {
            PirType rty = fn->values.data[orig.results[0]].type;
            PirValueId nv = pir_fn_new_val(mod, fn, "ifcc", rty, dst, PIR_INVALID_ID, 0u);
            if (nc < max_cloned) {
                orig_res[nc]  = orig.results[0];
                clone_res[nc] = nv;
                nc++;
            }
            ci.results[0] = nv;
        }
        ci.results[1] = PIR_INVALID_ID;
        pir_fn_append_inst(fn, &fn->blocks.data[dst].insts, ci);
    }
    *n_cloned = nc;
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

static bool scan_diamond_load_arm(const PirModule *mod, const PirFunction *fn,
                                  const PirBlock *blk, uint32_t *load_idx_out,
                                  uint32_t *ext_idx_out) {
    uint32_t n = blk->insts.len - 1u;
    uint32_t lidx = UINT32_MAX;
    uint32_t eidx = UINT32_MAX;
    PirValueId lres = PIR_INVALID_ID;
    PirValueId eres = PIR_INVALID_ID;
    uint32_t pure_cost = 0u;
    for (uint32_t j = 0u; j < n; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (pir_inst_is_dbg(ins)) continue;
        if (ins->op == PIR_OP_LOAD) {
            if (lidx != UINT32_MAX || (ins->flags & PIR_FLAG_VOLATILE) != 0u ||
                ins->operand_count != 1u ||
                ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) {
                return false;
            }
            lidx = j;
            lres = ins->results[0];
        } else {
            uint32_t eff = pir_inst_effects(mod, fn, ins);
            if ((eff & PIR_EFF_PURE_HOISTABLE) == 0u ||
                (eff & PIR_EFF_REAL_CALL) != 0u ||
                ins->results[1] != PIR_INVALID_ID) {
                return false;
            }
            if (eres != PIR_INVALID_ID && pir_inst_uses_val(ins, eres)) {
                return false;
            }
            if (lres != PIR_INVALID_ID && pir_inst_uses_val(ins, lres)) {
                /* Allow a single matching post-load widening cast (e.g. C integer promotion
                 * `zext.i32(load.i8(_dist_code[idx]))` in `d_code(dist)`). */
                if (eidx == UINT32_MAX &&
                    (ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT) &&
                    ins->operand_count == 1u &&
                    ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val == lres &&
                    ins->results[0] != PIR_INVALID_ID &&
                    ins->ty.kind == PIR_TYPE_SCALAR && pir_type_is_int(ins->ty)) {
                    eidx = j;
                    eres = ins->results[0];
                    continue;
                }
                return false;
            }
            if (ins->op != PIR_OP_TRUNC && ins->op != PIR_OP_ZEXT && ins->op != PIR_OP_SEXT &&
                ins->op != PIR_OP_CONST && ins->op != PIR_OP_COPY &&
                ins->op != PIR_OP_ADDR && ins->op != PIR_OP_PTR_ADD) {
                pure_cost++;
                if (pure_cost > 4u) return false;
            }
        }
    }
    if (lidx == UINT32_MAX) return false;
    *load_idx_out = lidx;
    *ext_idx_out  = eidx;
    return true;
}

static bool scfg_op_sym_target(const PirFunction *fn, PirOperand op, PirOperand *sym_out) {
    if (op.kind == PIR_OPER_SYM) {
        *sym_out = op;
        return true;
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did != PIR_INVALID_ID && did < fn->insts.len) {
            const PirInst *d = &fn->insts.data[did];
            if (d->op == PIR_OP_ADDR && d->operand_count == 1u &&
                d->operands[0].kind == PIR_OPER_SYM) {
                *sym_out = d->operands[0];
                return true;
            }
        }
    }
    return false;
}

static bool scfg_val_used_only_at_idx(const PirFunction *fn, const PirBlock *blk,
                                      uint32_t end_excl, uint32_t allowed_idx,
                                      PirValueId v, const PirBranchTarget *bt,
                                      const PirOperand *ret_op) {
    for (uint32_t j = 0u; j < end_excl; ++j) {
        if (j == allowed_idx) continue;
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (!pir_inst_is_dbg(ins) && pir_inst_uses_val(ins, v)) return false;
    }
    if (bt) {
        for (uint32_t k = 0u; k < bt->arg_count; ++k) {
            if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val == v) return false;
        }
    }
    if (ret_op && ret_op->kind == PIR_OPER_VAL && ret_op->u.val == v) return false;
    return true;
}

static bool try_sink_diamond_load(PirModule *mod, PirFunction *fn, const PirCfg *cfg,
                                  PirBlockId b, PirBlockId t0, PirBlockId t1) {
    const PirBlock *tb = &fn->blocks.data[t0];
    const PirBlock *fb = &fn->blocks.data[t1];
    if (tb->params.len != 0u || fb->params.len != 0u) return false;
    uint32_t nt_real = pir_block_non_dbg_count(fn, tb);
    uint32_t nf_real = pir_block_non_dbg_count(fn, fb);
    if (tb->insts.len < 2u || fb->insts.len < 2u ||
        nt_real < 2u || nt_real > 8u || nf_real < 2u || nf_real > 8u) {
        return false;
    }
    uint32_t nt = tb->insts.len - 1u;
    uint32_t nf = fb->insts.len - 1u;
    const PirInst *tjmp = &fn->insts.data[tb->insts.data[nt]];
    const PirInst *fjmp = &fn->insts.data[fb->insts.data[nf]];
    bool is_twin_ret = (tjmp->op == PIR_OP_RET && fjmp->op == PIR_OP_RET &&
                        tjmp->operand_count == 1u && fjmp->operand_count == 1u &&
                        fn->ret_type.kind == PIR_TYPE_SCALAR &&
                        pir_fn_ret_count(fn) == 1u);
    PirBlockId mblk = PIR_INVALID_ID;
    uint32_t nparams = 0u;
    if (!is_twin_ret) {
        if (tjmp->op != PIR_OP_JMP || fjmp->op != PIR_OP_JMP) return false;
        mblk = tjmp->targets[0].target;
        if (mblk != fjmp->targets[0].target || mblk == b || mblk == 0u ||
            mblk == t0 || mblk == t1 || mblk >= cfg->num_blocks) {
            return false;
        }
        nparams = fn->blocks.data[mblk].params.len;
        if (nparams == 0u || nparams > 4u ||
            tjmp->targets[0].arg_count != nparams || fjmp->targets[0].arg_count != nparams) {
            return false;
        }
    }

    uint32_t lt_idx = UINT32_MAX, lf_idx = UINT32_MAX;
    uint32_t et_idx = UINT32_MAX, ef_idx = UINT32_MAX;
    if (!scan_diamond_load_arm(mod, fn, tb, &lt_idx, &et_idx) ||
        !scan_diamond_load_arm(mod, fn, fb, &lf_idx, &ef_idx)) {
        return false;
    }
    const PirInst *ld_t = &fn->insts.data[tb->insts.data[lt_idx]];
    const PirInst *ld_f = &fn->insts.data[fb->insts.data[lf_idx]];
    if (!pir_type_eq(ld_t->ty, ld_f->ty) || ld_t->align != ld_f->align ||
        ld_t->flags != ld_f->flags) {
        return false;
    }
    if ((et_idx == UINT32_MAX) != (ef_idx == UINT32_MAX)) return false;
    bool has_post_ext = (et_idx != UINT32_MAX);
    PirOpcode post_ext_op = PIR_OP_UNREACHABLE;
    PirType post_ext_ty = ld_t->ty;
    if (has_post_ext) {
        const PirInst *et_ins = &fn->insts.data[tb->insts.data[et_idx]];
        const PirInst *ef_ins = &fn->insts.data[fb->insts.data[ef_idx]];
        if (et_ins->op != ef_ins->op || !pir_type_eq(et_ins->ty, ef_ins->ty)) {
            return false;
        }
        post_ext_op = et_ins->op;
        post_ext_ty = et_ins->ty;
    }

    PirOperand ptr_t = ld_t->operands[0];
    PirOperand ptr_f = ld_f->operands[0];
    if (pir_op_is_tls_sym(mod, &ptr_t) || pir_op_is_tls_sym(mod, &ptr_f)) return false;
    /* Do not sink loads from direct alloca.ptr slots into `load (select cond, &a, &b)`:
     * that marks both allocas as escaped and blocks mem2reg from promoting `cond ? a : b`
     * into pure SSA registers. */
    if (ptr_t.kind == PIR_OPER_VAL && ptr_t.u.val < fn->values.len) {
        PirInstId dt = fn->values.data[ptr_t.u.val].def_inst;
        if (dt != PIR_INVALID_ID && fn->insts.data[dt].op == PIR_OP_ALLOCA_PTR) return false;
    }
    if (ptr_f.kind == PIR_OPER_VAL && ptr_f.u.val < fn->values.len) {
        PirInstId df = fn->values.data[ptr_f.u.val].def_inst;
        if (df != PIR_INVALID_ID && fn->insts.data[df].op == PIR_OP_ALLOCA_PTR) return false;
    }
    PirType pt_t = (ptr_t.kind == PIR_OPER_VAL && ptr_t.u.val < fn->values.len)
                   ? fn->values.data[ptr_t.u.val].type
                   : (ptr_t.kind == PIR_OPER_SYM ? pir_type_ptr_as(pir_mod_global_addrspace(mod, &ptr_t))
                                                 : ptr_t.type);
    PirType pt_f = (ptr_f.kind == PIR_OPER_VAL && ptr_f.u.val < fn->values.len)
                   ? fn->values.data[ptr_f.u.val].type
                   : (ptr_f.kind == PIR_OPER_SYM ? pir_type_ptr_as(pir_mod_global_addrspace(mod, &ptr_f))
                                                 : ptr_f.type);
    if (pt_t.kind != PIR_TYPE_SCALAR || pt_t.u.scalar != PIR_SCALAR_PTR || !pir_type_eq(pt_t, pt_f)) {
        return false;
    }

    PirValueId ld_t_res  = ld_t->results[0];
    PirValueId ld_f_res  = ld_f->results[0];
    PirValueId arm_t_res = has_post_ext ? fn->insts.data[tb->insts.data[et_idx]].results[0] : ld_t_res;
    PirValueId arm_f_res = has_post_ext ? fn->insts.data[fb->insts.data[ef_idx]].results[0] : ld_f_res;
    if (is_twin_ret) {
        if (tjmp->operands[0].kind != PIR_OPER_VAL || tjmp->operands[0].u.val != arm_t_res ||
            fjmp->operands[0].kind != PIR_OPER_VAL || fjmp->operands[0].u.val != arm_f_res) {
            return false;
        }
    } else {
        bool has_load_pair = false;
        for (uint32_t k = 0u; k < nparams; ++k) {
            PirOperand ta = tjmp->targets[0].args[k];
            PirOperand fa = fjmp->targets[0].args[k];
            if (has_post_ext &&
                ((ta.kind == PIR_OPER_VAL && ta.u.val == ld_t_res) ||
                 (fa.kind == PIR_OPER_VAL && fa.u.val == ld_f_res))) {
                return false;
            }
            bool is_t_ld = (ta.kind == PIR_OPER_VAL && ta.u.val == arm_t_res);
            bool is_f_ld = (fa.kind == PIR_OPER_VAL && fa.u.val == arm_f_res);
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
    }

    PirType load_ty     = ld_t->ty;
    uint32_t load_align = ld_t->align;
    uint32_t load_flags = ld_t->flags;
    PirBranchTarget t_bt;
    PirBranchTarget f_bt;
    memset(&t_bt, 0, sizeof(t_bt));
    memset(&f_bt, 0, sizeof(f_bt));
    if (!is_twin_ret) {
        t_bt = clone_branch_target(mod, tjmp->targets[0]);
        f_bt = clone_branch_target(mod, fjmp->targets[0]);
    }
    const PirInst *bterm = &fn->insts.data[fn->blocks.data[b].insts.data[fn->blocks.data[b].insts.len - 1u]];
    PirOperand cond_op = bterm->operands[0];
    uint32_t sline = bterm->src_line;
    uint32_t sloc  = bterm->loc_idx;

    /* Factor either:
     * (1) Same-base lookup `ptr_add(base, off_t)` / `ptr_add(base, off_f)` (e.g. zlib `d_code(dist)`)
     *     into `ptr_add(base, select(cond, off_t, off_f))` — eliminates duplicated adrp+add!
     * (2) Same-offset `ptr_add(base_t, off)` / `ptr_add(base_f, off)` into
     *     `ptr_add(select(cond, base_t, base_f), off)`. */
    bool factored_same_base = false;
    bool factored_ptr_add   = false;
    uint32_t skip_pt_idx = UINT32_MAX, skip_pf_idx = UINT32_MAX;
    uint32_t skip_addr_f_idx = UINT32_MAX;
    PirOperand sb_base, sb_off_t, sb_off_f;
    PirOperand pa_bt, pa_bf, pa_off;
    PirType pa_idx_ty;
    memset(&sb_base,  0, sizeof(sb_base));
    memset(&sb_off_t, 0, sizeof(sb_off_t));
    memset(&sb_off_f, 0, sizeof(sb_off_f));
    memset(&pa_bt,    0, sizeof(pa_bt));
    memset(&pa_bf,    0, sizeof(pa_bf));
    memset(&pa_off,   0, sizeof(pa_off));
    memset(&pa_idx_ty, 0, sizeof(pa_idx_ty));

    if (ptr_t.kind == PIR_OPER_VAL && ptr_f.kind == PIR_OPER_VAL) {
        uint32_t pt_idx = UINT32_MAX, pf_idx = UINT32_MAX;
        for (uint32_t j = 0u; j < lt_idx; ++j) {
            const PirInst *ins = &fn->insts.data[tb->insts.data[j]];
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
                ins->results[0] == ptr_t.u.val) {
                pt_idx = j;
                break;
            }
        }
        for (uint32_t j = 0u; j < lf_idx; ++j) {
            const PirInst *ins = &fn->insts.data[fb->insts.data[j]];
            if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u &&
                ins->results[0] == ptr_f.u.val) {
                pf_idx = j;
                break;
            }
        }
        if (pt_idx != UINT32_MAX && pf_idx != UINT32_MAX) {
            const PirInst *pt_ins = &fn->insts.data[tb->insts.data[pt_idx]];
            const PirInst *pf_ins = &fn->insts.data[fb->insts.data[pf_idx]];
            const PirBranchTarget *t_bt_p = is_twin_ret ? NULL : &t_bt;
            const PirBranchTarget *f_bt_p = is_twin_ret ? NULL : &f_bt;
            const PirOperand *t_ret_p = is_twin_ret ? &tjmp->operands[0] : NULL;
            const PirOperand *f_ret_p = is_twin_ret ? &fjmp->operands[0] : NULL;
            if (pir_type_eq(pt_ins->ty, pf_ins->ty) &&
                !pir_op_is_tls_sym(mod, &pt_ins->operands[0]) &&
                !pir_op_is_tls_sym(mod, &pf_ins->operands[0]) &&
                scfg_val_used_only_at_idx(fn, tb, nt, lt_idx, ptr_t.u.val, t_bt_p, t_ret_p) &&
                scfg_val_used_only_at_idx(fn, fb, nf, lf_idx, ptr_f.u.val, f_bt_p, f_ret_p)) {
                PirOperand bt = pt_ins->operands[0];
                PirOperand bf = pf_ins->operands[0];
                PirType bpt_t = (bt.kind == PIR_OPER_VAL && bt.u.val < fn->values.len)
                                ? fn->values.data[bt.u.val].type
                                : (bt.kind == PIR_OPER_SYM ? pir_type_ptr_as(pir_mod_global_addrspace(mod, &bt))
                                                           : bt.type);
                PirType bpt_f = (bf.kind == PIR_OPER_VAL && bf.u.val < fn->values.len)
                                ? fn->values.data[bf.u.val].type
                                : (bf.kind == PIR_OPER_SYM ? pir_type_ptr_as(pir_mod_global_addrspace(mod, &bf))
                                                           : bf.type);
                if (pir_type_eq(bpt_t, pt_t) && pir_type_eq(bpt_f, pt_f)) {
                    PirOperand sym_t, sym_f;
                    bool exact_base = pir_operand_eq_exact(bt, bf);
                    bool sym_base = !exact_base &&
                                    scfg_op_sym_target(fn, bt, &sym_t) &&
                                    scfg_op_sym_target(fn, bf, &sym_f) &&
                                    pir_operand_eq_exact(sym_t, sym_f);
                    if ((exact_base || sym_base) &&
                        pt_ins->operands[1].kind != PIR_OPER_SYM &&
                        pf_ins->operands[1].kind != PIR_OPER_SYM) {
                        sb_base   = bt;
                        sb_off_t  = pt_ins->operands[1];
                        sb_off_f  = pf_ins->operands[1];
                        pa_idx_ty = pt_ins->ty;
                        skip_pt_idx = pt_idx;
                        skip_pf_idx = pf_idx;
                        if (sym_base && bf.kind == PIR_OPER_VAL && bf.u.val < fn->values.len &&
                            fn->values.data[bf.u.val].def_block == t1) {
                            for (uint32_t j = 0u; j < pf_idx; ++j) {
                                if (fn->insts.data[fb->insts.data[j]].results[0] == bf.u.val &&
                                    scfg_val_used_only_at_idx(fn, fb, nf, pf_idx, bf.u.val, f_bt_p, f_ret_p)) {
                                    skip_addr_f_idx = j;
                                    break;
                                }
                            }
                        }
                        factored_same_base = true;
                    } else if (nt_real == 3u && nf_real == 3u && !has_post_ext &&
                               pir_block_prev_non_dbg(fn, tb, nt) == lt_idx &&
                               pir_block_prev_non_dbg(fn, fb, nf) == lf_idx &&
                               pir_block_prev_non_dbg(fn, tb, lt_idx) == pt_idx &&
                               pir_block_prev_non_dbg(fn, fb, lf_idx) == pf_idx &&
                               pir_operand_eq_exact(pt_ins->operands[1], pf_ins->operands[1])) {
                        pa_bt     = bt;
                        pa_bf     = bf;
                        pa_off    = pt_ins->operands[1];
                        pa_idx_ty = pt_ins->ty;
                        factored_ptr_add = true;
                    }
                }
            }
        }
    }

    fn->blocks.data[b].insts.len--;
    if (factored_same_base) {
        hoist_spec_range_ex(fn, b, t0, 0u, nt, lt_idx, et_idx, skip_pt_idx, UINT32_MAX);
        hoist_spec_range_ex(fn, b, t1, 0u, nf, lf_idx, ef_idx, skip_pf_idx, skip_addr_f_idx);
    } else if (!factored_ptr_add) {
        hoist_spec_range_ex(fn, b, t0, 0u, nt, lt_idx, et_idx, UINT32_MAX, UINT32_MAX);
        hoist_spec_range_ex(fn, b, t1, 0u, nf, lf_idx, ef_idx, UINT32_MAX, UINT32_MAX);
    } else {
        ptr_t = pa_bt;
        ptr_f = pa_bf;
    }

    PirOperand load_ptr;
    if (factored_same_base) {
        PirOperand sel_off = sb_off_t;
        if (!pir_operand_eq_exact(sb_off_t, sb_off_f)) {
            PirValueId so = pir_emit_select(mod, fn, b, pa_idx_ty, cond_op, sb_off_t, sb_off_f,
                                            "dli", sline, sloc);
            sel_off = pir_op_val(so, pa_idx_ty);
        }
        PirValueId pav = pir_emit_bin(mod, fn, b, PIR_OP_PTR_ADD, pa_idx_ty, pt_t, PIR_FLAG_NONE,
                                      sb_base, sel_off, "dpa", sline, sloc);
        load_ptr = pir_op_val(pav, pt_t);
    } else {
        if (ptr_t.kind == PIR_OPER_SYM) {
            PirValueId av = pir_emit_un(mod, fn, b, PIR_OP_ADDR, pt_t, pt_t, ptr_t, "dla", sline, sloc);
            ptr_t = pir_op_val(av, pt_t);
        }
        if (ptr_f.kind == PIR_OPER_SYM) {
            PirValueId av = pir_emit_un(mod, fn, b, PIR_OP_ADDR, pt_f, pt_f, ptr_f, "dla", sline, sloc);
            ptr_f = pir_op_val(av, pt_f);
        }
        load_ptr = ptr_t;
        if (!pir_operand_eq_exact(ptr_t, ptr_f)) {
            PirValueId sp = pir_emit_select(mod, fn, b, pt_t, cond_op, ptr_t, ptr_f, "dlp", sline, sloc);
            load_ptr = pir_op_val(sp, pt_t);
        }
        if (factored_ptr_add) {
            PirValueId pav = pir_emit_bin(mod, fn, b, PIR_OP_PTR_ADD, pa_idx_ty, pt_t, PIR_FLAG_NONE,
                                          load_ptr, pa_off, "dpa", sline, sloc);
            load_ptr = pir_op_val(pav, pt_t);
        }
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

    PirValueId final_res = lv;
    PirType final_ty = load_ty;
    if (has_post_ext) {
        final_res = pir_emit_un(mod, fn, b, post_ext_op, post_ext_ty, post_ext_ty,
                                pir_op_val(lv, load_ty), "dle", sline, sloc);
        final_ty = post_ext_ty;
    }

    fn->blocks.data[t0].insts.len = 0u;
    fn->blocks.data[t1].insts.len = 0u;
    if (is_twin_ret) {
        PirInst nret = pir_make_inst(PIR_OP_RET, fn->ret_type, sline, sloc);
        nret.operand_count = 1u;
        nret.operands = pir_alloc_ops(mod, 1u);
        nret.operands[0] = pir_op_val(final_res, final_ty);
        pir_fn_append_inst(fn, &fn->blocks.data[b].insts, nret);
        return true;
    }

    for (uint32_t k = 0u; k < nparams; ++k) {
        if (t_bt.args[k].kind == PIR_OPER_VAL && t_bt.args[k].u.val == arm_t_res) {
            t_bt.args[k] = pir_op_val(final_res, final_ty);
        }
        if (f_bt.args[k].kind == PIR_OPER_VAL && f_bt.args[k].u.val == arm_f_res) {
            f_bt.args[k] = pir_op_val(final_res, final_ty);
        }
    }
    emit_ifc_merge_jmp(mod, fn, b, mblk, cond_op, t_bt, f_bt, sline, sloc);
    return true;
}

static PirOperand remap_small_op(PirOperand op, const PirValueId *from, const PirValueId *to,
                                 uint32_t count) {
    if (op.kind != PIR_OPER_VAL) return op;
    for (uint32_t i = 0u; i < count; ++i) {
        if (op.u.val == from[i]) {
            op.u.val = to[i];
            break;
        }
    }
    return op;
}

/* Collapse 2-arm diamonds that execute an identical prefix (pure ops + optional
 * identical non-volatile loads), diverge in <=4 pure ALU ops, and end with an
 * identical non-volatile scalar store to the same address (e.g. conditional RMW:
 * `if (c) p[i] |= m; else p[i] &= ~m;`). */
static bool try_if_convert_diamond_store(PirModule *mod, PirFunction *fn,
                                         PirBlockId b, PirBlockId t0, PirBlockId t1,
                                         bool no_cmov) {
    const PirBlock *tb = &fn->blocks.data[t0];
    const PirBlock *fb = &fn->blocks.data[t1];
    if (tb->params.len != 0u || fb->params.len != 0u) return false;
    if (tb->insts.len < 2u || fb->insts.len < 2u) return false;

    uint32_t nt = tb->insts.len - 1u;
    uint32_t nf = fb->insts.len - 1u;
    const PirInst *tjmp = &fn->insts.data[tb->insts.data[nt]];
    const PirInst *fjmp = &fn->insts.data[fb->insts.data[nf]];
    if (tjmp->op != PIR_OP_JMP || fjmp->op != PIR_OP_JMP) return false;
    PirBlockId mblk = tjmp->targets[0].target;
    if (mblk != fjmp->targets[0].target || mblk == b || mblk == 0u) return false;
    uint32_t nparams = fn->blocks.data[mblk].params.len;
    if (tjmp->targets[0].arg_count != nparams || fjmp->targets[0].arg_count != nparams ||
        nparams > 4u) {
        return false;
    }

    /* Collect non-debug instruction indices in each arm (excluding terminator). */
    uint32_t t_idx[12], f_idx[12];
    uint32_t t_cnt = 0u, f_cnt = 0u;
    for (uint32_t j = 0u; j < nt; ++j) {
        if (pir_inst_is_dbg(&fn->insts.data[tb->insts.data[j]])) continue;
        if (t_cnt >= 12u) return false;
        t_idx[t_cnt++] = j;
    }
    for (uint32_t j = 0u; j < nf; ++j) {
        if (pir_inst_is_dbg(&fn->insts.data[fb->insts.data[j]])) continue;
        if (f_cnt >= 12u) return false;
        f_idx[f_cnt++] = j;
    }
    if (t_cnt == 0u || f_cnt == 0u) return false;

    /* Both arms must end with a non-volatile scalar store of identical type & align. */
    const PirInst *st_t = &fn->insts.data[tb->insts.data[t_idx[t_cnt - 1u]]];
    const PirInst *st_f = &fn->insts.data[fb->insts.data[f_idx[f_cnt - 1u]]];
    if (st_t->op != PIR_OP_STORE || st_f->op != PIR_OP_STORE) return false;
    if ((st_t->flags & PIR_FLAG_VOLATILE) != 0u || (st_f->flags & PIR_FLAG_VOLATILE) != 0u) return false;
    if (st_t->operand_count != 2u || st_f->operand_count != 2u) return false;
    if (st_t->ty.kind != PIR_TYPE_SCALAR || !pir_type_eq(st_t->ty, st_f->ty) ||
        st_t->align != st_f->align || st_t->flags != st_f->flags) {
        return false;
    }
    if (st_t->operands[0].kind == PIR_OPER_SYM || st_f->operands[0].kind == PIR_OPER_SYM) {
        return false;
    }

    /* Match maximal common prefix (pure ops and non-volatile loads before any store). */
    PirValueId map_from[12], map_to[12];
    uint32_t map_cnt = 0u;
    uint32_t pfx = 0u;
    uint32_t max_pfx = (t_cnt - 1u < f_cnt - 1u) ? (t_cnt - 1u) : (f_cnt - 1u);
    while (pfx < max_pfx) {
        const PirInst *it = &fn->insts.data[tb->insts.data[t_idx[pfx]]];
        const PirInst *if_ = &fn->insts.data[fb->insts.data[f_idx[pfx]]];
        if (it->op != if_->op || !pir_type_eq(it->ty, if_->ty) ||
            it->flags != if_->flags || it->align != if_->align ||
            it->imm_u64 != if_->imm_u64 || it->operand_count != if_->operand_count ||
            it->results[1] != PIR_INVALID_ID || if_->results[1] != PIR_INVALID_ID) {
            break;
        }
        bool pfx_ok = false;
        if (it->op == PIR_OP_LOAD && (it->flags & PIR_FLAG_VOLATILE) == 0u) {
            pfx_ok = true;
        } else {
            uint32_t eff = pir_inst_effects(mod, fn, it);
            if ((eff & PIR_EFF_PURE_HOISTABLE) != 0u && (eff & PIR_EFF_REAL_CALL) == 0u) {
                pfx_ok = true;
            }
        }
        if (!pfx_ok) break;
        bool ops_eq = true;
        for (uint32_t k = 0u; k < it->operand_count; ++k) {
            PirOperand mf = remap_small_op(if_->operands[k], map_from, map_to, map_cnt);
            if (!pir_operand_eq_exact(it->operands[k], mf)) { ops_eq = false; break; }
        }
        if (!ops_eq) break;
        if (it->results[0] != PIR_INVALID_ID && if_->results[0] != PIR_INVALID_ID) {
            map_from[map_cnt] = if_->results[0];
            map_to[map_cnt]   = it->results[0];
            map_cnt++;
        }
        pfx++;
    }

    /* Require identical store destination under prefix value mapping. */
    PirOperand st_f_ptr = remap_small_op(st_f->operands[1], map_from, map_to, map_cnt);
    if (!pir_operand_eq_exact(st_t->operands[1], st_f_ptr)) return false;

    /* Remaining pre-store instructions in each arm must be <=4 pure speculatable ALU ops. */
    uint32_t rem_t = (t_cnt - 1u) - pfx;
    uint32_t rem_f = (f_cnt - 1u) - pfx;
    if (rem_t > 4u || rem_f > 4u) return false;
    for (uint32_t i = pfx; i < t_cnt - 1u; ++i) {
        const PirInst *it = &fn->insts.data[tb->insts.data[t_idx[i]]];
        if (!is_pure_speculatable_alu(mod, fn, it, false) ||
            (no_cmov && it->op == PIR_OP_MUL)) {
            return false;
        }
    }
    for (uint32_t i = pfx; i < f_cnt - 1u; ++i) {
        const PirInst *if_ = &fn->insts.data[fb->insts.data[f_idx[i]]];
        if (!is_pure_speculatable_alu(mod, fn, if_, false) ||
            (no_cmov && if_->op == PIR_OP_MUL)) {
            return false;
        }
    }

    /* Validate merge block parameters. */
    uint32_t n_diff = 0u;
    for (uint32_t k = 0u; k < nparams; ++k) {
        PirOperand fa = remap_small_op(fjmp->targets[0].args[k], map_from, map_to, map_cnt);
        if (fn->values.data[fn->blocks.data[mblk].params.data[k]].type.kind != PIR_TYPE_SCALAR ||
            tjmp->targets[0].args[k].kind == PIR_OPER_SYM || fa.kind == PIR_OPER_SYM) {
            return false;
        }
        if (!pir_operand_eq_exact(tjmp->targets[0].args[k], fa)) n_diff++;
    }
    if (no_cmov && n_diff > 0u) return false;

    /* Snapshot before mutating. */
    const PirInst *br = &fn->insts.data[fn->blocks.data[b].insts.data[fn->blocks.data[b].insts.len - 1u]];
    PirOperand cond_op  = br->operands[0];
    uint32_t   sline    = br->src_line;
    uint32_t   sloc     = br->loc_idx;
    PirType    store_ty = st_t->ty;
    uint32_t   st_align = st_t->align;
    PirOperand st_ptr   = st_t->operands[1];
    PirOperand val_t    = st_t->operands[0];
    PirOperand val_f    = remap_small_op(st_f->operands[0], map_from, map_to, map_cnt);
    PirBranchTarget t_bt = tjmp->targets[0];
    PirBranchTarget f_bt = fjmp->targets[0];
    if (nparams > 0u && map_cnt > 0u) {
        PirOperand *fargs = pir_alloc_ops(mod, nparams);
        for (uint32_t k = 0u; k < nparams; ++k) {
            fargs[k] = remap_small_op(f_bt.args[k], map_from, map_to, map_cnt);
        }
        f_bt.args = fargs;
    }

    /* Pop br from b; hoist unconditional common prefix without stripping flags. */
    fn->blocks.data[b].insts.len--;
    for (uint32_t i = 0u; i < pfx; ++i) {
        PirInstId piid = fn->blocks.data[t0].insts.data[t_idx[i]];
        PirInst *pins = &fn->insts.data[piid];
        PIR_VEC_PUSH(&fn->blocks.data[b].insts, piid);
        if (pins->results[0] != PIR_INVALID_ID) {
            fn->values.data[pins->results[0]].def_block = b;
        }
    }
    /* Hoist speculative ALU from t0 and remapped t1. */
    for (uint32_t i = pfx; i < t_cnt - 1u; ++i) {
        PirInstId tiid = fn->blocks.data[t0].insts.data[t_idx[i]];
        PirInst *tins = &fn->insts.data[tiid];
        pir_inst_clear_spec_flags(tins);
        PIR_VEC_PUSH(&fn->blocks.data[b].insts, tiid);
        if (tins->results[0] != PIR_INVALID_ID) {
            fn->values.data[tins->results[0]].def_block = b;
        }
    }
    for (uint32_t i = pfx; i < f_cnt - 1u; ++i) {
        PirInstId fiid = fn->blocks.data[t1].insts.data[f_idx[i]];
        PirInst *fins = &fn->insts.data[fiid];
        for (uint32_t k = 0u; k < fins->operand_count; ++k) {
            fins->operands[k] = remap_small_op(fins->operands[k], map_from, map_to, map_cnt);
        }
        pir_inst_clear_spec_flags(fins);
        PIR_VEC_PUSH(&fn->blocks.data[b].insts, fiid);
        if (fins->results[0] != PIR_INVALID_ID) {
            fn->values.data[fins->results[0]].def_block = b;
        }
    }

    /* Emit select + single shared store. */
    PirOperand st_val = val_t;
    if (!pir_operand_eq_exact(val_t, val_f)) {
        PirValueId sv = pir_fn_new_val(mod, fn, "ifcs", store_ty, b, PIR_INVALID_ID, 0u);
        PirInst sel = pir_make_inst(PIR_OP_SELECT, store_ty, sline, sloc);
        sel.operand_count = 3u;
        sel.operands      = pir_alloc_ops(mod, 3u);
        sel.operands[0]   = cond_op;
        sel.operands[1]   = val_t;
        sel.operands[2]   = val_f;
        sel.results[0]    = sv;
        pir_fn_append_inst(fn, &fn->blocks.data[b].insts, sel);
        st_val = pir_op_val(sv, store_ty);
    }
    PirInst st = pir_make_inst(PIR_OP_STORE, store_ty, sline, sloc);
    st.align         = st_align;
    st.operand_count = 2u;
    st.operands      = pir_alloc_ops(mod, 2u);
    st.operands[0]   = st_val;
    st.operands[1]   = st_ptr;
    pir_fn_append_inst(fn, &fn->blocks.data[b].insts, st);

    fn->blocks.data[t0].insts.len = 0u;
    fn->blocks.data[t1].insts.len = 0u;
    emit_ifc_merge_jmp(mod, fn, b, mblk, cond_op, t_bt, f_bt, sline, sloc);
    return true;
}

static bool cfg_block_is_loop_header(const PirCfg *cfg, PirBlockId blk) {
    if (blk >= cfg->num_blocks || cfg->rpo_num[blk] == PIR_INVALID_ID) return false;
    uint32_t h_rpo = cfg->rpo_num[blk];
    for (uint32_t i = 0u; i < cfg->preds[blk].len; ++i) {
        PirBlockId p = cfg->preds[blk].data[i];
        if (p < cfg->num_blocks && cfg->rpo_num[p] != PIR_INVALID_ID &&
            cfg->rpo_num[p] >= h_rpo) {
            return true;
        }
    }
    return false;
}

static bool cfg_mblk_in_loop(const PirCfg *cfg, PirBlockId b, PirBlockId mblk) {
    if (cfg_block_is_loop_header(cfg, mblk)) return true;
    if (mblk >= cfg->num_blocks || cfg->rpo_num[mblk] == PIR_INVALID_ID) return false;
    uint32_t b_rpo = (b < cfg->num_blocks) ? cfg->rpo_num[b] : PIR_INVALID_ID;
    for (uint32_t s = 0u; s < cfg->succs[mblk].len; ++s) {
        PirBlockId dst = cfg->succs[mblk].data[s];
        if (dst >= cfg->num_blocks || cfg->rpo_num[dst] == PIR_INVALID_ID) continue;
        if (cfg->rpo_num[dst] <= cfg->rpo_num[mblk] && cfg_block_is_loop_header(cfg, dst)) {
            return true;
        }
        /* Handle 1-hop latch: mblk -> latch -> enclosing loop header. */
        if (b_rpo != PIR_INVALID_ID) {
            for (uint32_t s2 = 0u; s2 < cfg->succs[dst].len; ++s2) {
                PirBlockId dst2 = cfg->succs[dst].data[s2];
                if (dst2 < cfg->num_blocks && cfg->rpo_num[dst2] != PIR_INVALID_ID &&
                    cfg->rpo_num[dst2] <= b_rpo && cfg_block_is_loop_header(cfg, dst2)) {
                    return true;
                }
            }
        }
    }
    return false;
}

static bool op_depends_on_load_in_loop(const PirFunction *fn, const PirCfg *cfg,
                                       PirBlockId cur_blk, PirOperand op, uint32_t depth) {
    if (depth == 0u || op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    PirBlockId db = fn->values.data[op.u.val].def_block;
    if (db >= cfg->num_blocks || cfg->rpo_num[db] == PIR_INVALID_ID) return false;
    if (db == 0u && cur_blk != 0u) return false;
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_LOAD) return true;
    if ((d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U) ||
        (d->op >= PIR_OP_FCMP_OEQ && d->op <= PIR_OP_FCMP_UGE) ||
        d->op == PIR_OP_AND || d->op == PIR_OP_OR || d->op == PIR_OP_XOR ||
        d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT || d->op == PIR_OP_TRUNC ||
        d->op == PIR_OP_COPY || d->op == PIR_OP_SELECT ||
        d->op == PIR_OP_ADD || d->op == PIR_OP_SUB) {
        for (uint32_t k = 0u; k < d->operand_count; ++k) {
            if (op_depends_on_load_in_loop(fn, cfg, cur_blk, d->operands[k], depth - 1u)) {
                return true;
            }
        }
    }
    return false;
}

static PirOperand strip_ptr_add_base(const PirFunction *fn, PirOperand op, bool *had_add) {
    for (uint32_t d = 0u; d < 3u; ++d) {
        if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) break;
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) break;
        const PirInst *ins = &fn->insts.data[did];
        if (ins->op == PIR_OP_PTR_ADD && ins->operand_count == 2u) {
            *had_add = true;
            op = ins->operands[0];
            continue;
        }
        break;
    }
    return op;
}

static bool op_is_ptr_advance_from(const PirFunction *fn, PirOperand cand,
                                   PirOperand base, uint32_t depth) {
    if (depth == 0u || cand.kind != PIR_OPER_VAL || cand.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[cand.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_PTR_ADD && d->operand_count == 2u) {
        if (pir_operand_eq_exact(d->operands[0], base)) return true;
        if (op_is_ptr_advance_from(fn, d->operands[0], base, depth - 1u)) return true;
        /* Handle GVN-folded sibling advances: ptr_add(root, 2) vs ptr_add(root, 1). */
        bool ca = false, ba = false;
        PirOperand cr = strip_ptr_add_base(fn, cand, &ca);
        PirOperand br = strip_ptr_add_base(fn, base, &ba);
        if (ca && ba && pir_operand_eq_exact(cr, br)) return true;
        return false;
    }
    if (d->op == PIR_OP_SELECT && d->operand_count == 3u) {
        bool a1 = op_is_ptr_advance_from(fn, d->operands[1], base, depth - 1u);
        bool a2 = op_is_ptr_advance_from(fn, d->operands[2], base, depth - 1u);
        if ((a1 && pir_operand_eq_exact(d->operands[2], base)) ||
            (a2 && pir_operand_eq_exact(d->operands[1], base)) ||
            (a1 && a2)) {
            return true;
        }
    }
    return false;
}

/* Refuse to if-convert load-dependent conditional pointer advances inside loops
 * (e.g. `if (sc == '\\' && p < end) p++` in a scanner loop): turning a predictable
 * branch into a select puts the load->cmp->select on the loop-carried pointer critical path. */
static bool ifc_is_load_dep_loop_ptr_advance(const PirFunction *fn, const PirCfg *cfg,
                                             PirBlockId b, PirBlockId mblk,
                                             PirOperand cond_op,
                                             PirBranchTarget t_bt, PirBranchTarget f_bt) {
    uint32_t nparams = fn->blocks.data[mblk].params.len;
    bool has_ptr_adv = false;
    for (uint32_t k = 0u; k < nparams; ++k) {
        if (pir_operand_eq_exact(t_bt.args[k], f_bt.args[k])) continue;
        PirType pty = fn->values.data[fn->blocks.data[mblk].params.data[k]].type;
        if (pty.kind != PIR_TYPE_SCALAR || pty.u.scalar != PIR_SCALAR_PTR) continue;
        if (op_is_ptr_advance_from(fn, t_bt.args[k], f_bt.args[k], 3u) ||
            op_is_ptr_advance_from(fn, f_bt.args[k], t_bt.args[k], 3u)) {
            has_ptr_adv = true;
            break;
        }
    }
    if (!has_ptr_adv) return false;
    if (!cfg_mblk_in_loop(cfg, b, mblk)) return false;
    return op_depends_on_load_in_loop(fn, cfg, b, cond_op, 6u);
}

static bool ifc_op_depends_on_load_ge_rpo(const PirFunction *fn, const PirCfg *cfg,
                                          uint32_t min_rpo, PirOperand op, uint32_t depth) {
    if (depth == 0u || op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    PirBlockId db = fn->values.data[op.u.val].def_block;
    if (db == 0u || db >= cfg->num_blocks || cfg->rpo_num[db] == PIR_INVALID_ID ||
        cfg->rpo_num[db] < min_rpo) {
        return false;
    }
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_LOAD) return true;
    if ((d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U) ||
        (d->op >= PIR_OP_FCMP_OEQ && d->op <= PIR_OP_FCMP_UGE) ||
        d->op == PIR_OP_FABS || d->op == PIR_OP_FNEG ||
        d->op == PIR_OP_FADD || d->op == PIR_OP_FSUB || d->op == PIR_OP_FMUL ||
        d->op == PIR_OP_FMA  || d->op == PIR_OP_FPEXT || d->op == PIR_OP_FPTRUNC ||
        d->op == PIR_OP_SITOFP || d->op == PIR_OP_UITOFP ||
        d->op == PIR_OP_FPTOSI || d->op == PIR_OP_FPTOUI ||
        d->op == PIR_OP_ABS || d->op == PIR_OP_NEG ||
        d->op == PIR_OP_ADD || d->op == PIR_OP_SUB || d->op == PIR_OP_MUL ||
        d->op == PIR_OP_AND || d->op == PIR_OP_OR  || d->op == PIR_OP_XOR ||
        d->op == PIR_OP_SHL || d->op == PIR_OP_SHR || d->op == PIR_OP_SAR ||
        d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT || d->op == PIR_OP_TRUNC ||
        d->op == PIR_OP_BITCAST || d->op == PIR_OP_COPY || d->op == PIR_OP_SELECT) {
        for (uint32_t k = 0u; k < d->operand_count; ++k) {
            if (ifc_op_depends_on_load_ge_rpo(fn, cfg, min_rpo, d->operands[k], depth - 1u)) {
                return true;
            }
        }
    }
    return false;
}

static bool ifc_op_uses_fabs(const PirFunction *fn, PirOperand op, uint32_t depth) {
    if (depth == 0u || op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_FABS) return true;
    if (d->operand_count >= 1u &&
        (d->op == PIR_OP_COPY || d->op == PIR_OP_FNEG ||
         d->op == PIR_OP_FPEXT || d->op == PIR_OP_FPTRUNC)) {
        return ifc_op_uses_fabs(fn, d->operands[0], depth - 1u);
    }
    return false;
}

static PirValueId ifc_trace_loop_hdr_param(const PirFunction *fn, const PirCfg *cfg,
                                           uint32_t b_rpo, PirOperand op, uint32_t depth) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return PIR_INVALID_ID;
    PirValueId v = op.u.val;
    PirBlockId db = fn->values.data[v].def_block;
    PirInstId  di = fn->values.data[v].def_inst;
    if (db >= cfg->num_blocks || cfg->rpo_num[db] == PIR_INVALID_ID || cfg->rpo_num[db] > b_rpo) {
        return PIR_INVALID_ID;
    }
    if (di == PIR_INVALID_ID) {
        if (db != 0u && cfg_block_is_loop_header(cfg, db)) {
            return v;
        }
        if (depth == 0u || db == 0u || cfg->preds[db].len == 0u || cfg->preds[db].len > 2u) {
            return PIR_INVALID_ID;
        }
        uint32_t pidx = fn->values.data[v].param_index;
        for (uint32_t pi = 0u; pi < cfg->preds[db].len; ++pi) {
            PirBlockId p = cfg->preds[db].data[pi];
            if (p >= cfg->num_blocks || cfg->rpo_num[p] == PIR_INVALID_ID ||
                cfg->rpo_num[p] >= cfg->rpo_num[db]) {
                continue;
            }
            const PirBlock *pb = &fn->blocks.data[p];
            if (pb->insts.len == 0u) continue;
            const PirInst *pt = &fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
            uint32_t nt = pir_inst_target_count(pt);
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(pt, ti);
                if (bt->target == db && pidx < bt->arg_count) {
                    PirValueId hp = ifc_trace_loop_hdr_param(fn, cfg, b_rpo,
                                                             bt->args[pidx], depth - 1u);
                    if (hp != PIR_INVALID_ID) return hp;
                }
            }
        }
        return PIR_INVALID_ID;
    }
    if (depth == 0u || di >= fn->insts.len) return PIR_INVALID_ID;
    const PirInst *d = &fn->insts.data[di];
    if (d->operand_count >= 1u &&
        (d->op == PIR_OP_COPY || d->op == PIR_OP_FABS || d->op == PIR_OP_FNEG ||
         d->op == PIR_OP_FPEXT || d->op == PIR_OP_FPTRUNC ||
         d->op == PIR_OP_ABS || d->op == PIR_OP_NEG ||
         d->op == PIR_OP_ZEXT || d->op == PIR_OP_SEXT || d->op == PIR_OP_TRUNC)) {
        return ifc_trace_loop_hdr_param(fn, cfg, b_rpo, d->operands[0], depth - 1u);
    }
    if (d->op == PIR_OP_SELECT && d->operand_count == 3u) {
        PirValueId h1 = ifc_trace_loop_hdr_param(fn, cfg, b_rpo, d->operands[1], depth - 1u);
        if (h1 != PIR_INVALID_ID) return h1;
        return ifc_trace_loop_hdr_param(fn, cfg, b_rpo, d->operands[2], depth - 1u);
    }
    return PIR_INVALID_ID;
}

static bool ifc_val_feeds_hdr_param(const PirFunction *fn, const PirCfg *cfg,
                                    PirBlockId start_blk, PirValueId start_val,
                                    PirValueId target_hp) {
    if (target_hp == PIR_INVALID_ID || target_hp >= fn->values.len) return false;
    PirBlockId target_hdr  = fn->values.data[target_hp].def_block;
    uint32_t   target_pidx = fn->values.data[target_hp].param_index;
    if (start_blk == target_hdr && start_val == target_hp) return true;

    enum { IFC_QCAP = 16u };
    PirBlockId qblk[IFC_QCAP];
    PirValueId qval[IFC_QCAP];
    uint32_t qh = 0u, qt = 0u;
    qblk[qt] = start_blk;
    qval[qt] = start_val;
    qt++;

    while (qh < qt) {
        PirBlockId cb = qblk[qh];
        PirValueId cv = qval[qh];
        qh++;
        if (cb >= fn->blocks.len) continue;
        const PirBlock *cblk = &fn->blocks.data[cb];
        if (cblk->insts.len == 0u) continue;

        uint32_t nbody = cblk->insts.len - 1u;
        for (uint32_t j = 0u; j < nbody && qt < IFC_QCAP; ++j) {
            const PirInst *ins = &fn->insts.data[cblk->insts.data[j]];
            bool match = false;
            if (ins->op == PIR_OP_COPY && ins->operand_count >= 1u &&
                ins->operands[0].kind == PIR_OPER_VAL && ins->operands[0].u.val == cv) {
                match = true;
            } else if (ins->op == PIR_OP_SELECT && ins->operand_count == 3u &&
                       ((ins->operands[1].kind == PIR_OPER_VAL && ins->operands[1].u.val == cv) ||
                        (ins->operands[2].kind == PIR_OPER_VAL && ins->operands[2].u.val == cv))) {
                match = true;
            }
            if (match && ins->results[0] != PIR_INVALID_ID) {
                PirValueId rv = ins->results[0];
                bool seen = false;
                for (uint32_t q = 0u; q < qt; ++q) {
                    if (qblk[q] == cb && qval[q] == rv) { seen = true; break; }
                }
                if (!seen) {
                    qblk[qt] = cb;
                    qval[qt] = rv;
                    qt++;
                }
            }
        }

        const PirInst *term = &fn->insts.data[cblk->insts.data[nbody]];
        uint32_t nt = pir_inst_target_count(term);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            const PirBranchTarget *bt = pir_inst_target_const(term, ti);
            PirBlockId nb = bt->target;
            if (nb >= fn->blocks.len) continue;
            for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                if (bt->args[ai].kind == PIR_OPER_VAL && bt->args[ai].u.val == cv) {
                    if (nb == target_hdr && ai == target_pidx) return true;
                    if (nb != target_hdr && ai < fn->blocks.data[nb].params.len &&
                        nb < cfg->num_blocks && cfg->rpo_num[nb] != PIR_INVALID_ID &&
                        qt < IFC_QCAP) {
                        PirValueId nv = fn->blocks.data[nb].params.data[ai];
                        bool seen = false;
                        for (uint32_t q = 0u; q < qt; ++q) {
                            if (qblk[q] == nb && qval[q] == nv) { seen = true; break; }
                        }
                        if (!seen) {
                            qblk[qt] = nb;
                            qval[qt] = nv;
                            qt++;
                        }
                    }
                }
            }
        }
    }
    return false;
}

static bool ifc_check_cmp_loop_argmax_or_fp(const PirFunction *fn, const PirCfg *cfg,
                                            PirBlockId b, PirBlockId mblk,
                                            const PirInst *cmp_ins,
                                            PirBranchTarget t_bt, PirBranchTarget f_bt) {
    bool is_fcmp = (cmp_ins->op >= PIR_OP_FCMP_OEQ && cmp_ins->op <= PIR_OP_FCMP_UGE);
    bool is_icmp = (cmp_ins->op >= PIR_OP_CMP_EQ && cmp_ins->op <= PIR_OP_CMP_GE_U);
    if ((!is_fcmp && !is_icmp) || cmp_ins->operand_count != 2u) return false;
    uint32_t b_rpo   = cfg->rpo_num[b];
    uint32_t nparams = fn->blocks.data[mblk].params.len;

    for (uint32_t orient = 0u; orient < 2u; ++orient) {
        PirOperand side_a = cmp_ins->operands[orient];
        PirOperand side_b = cmp_ins->operands[1u - orient];
        PirValueId hp = ifc_trace_loop_hdr_param(fn, cfg, b_rpo, side_a, 4u);
        if (hp == PIR_INVALID_ID) continue;
        PirBlockId hdr_bid = fn->values.data[hp].def_block;
        uint32_t   hdr_rpo = cfg->rpo_num[hdr_bid];

        bool side_b_load = ifc_op_depends_on_load_ge_rpo(fn, cfg, hdr_rpo, side_b, 6u);
        bool has_fabs = is_fcmp &&
                        (ifc_op_uses_fabs(fn, side_a, 3u) || ifc_op_uses_fabs(fn, side_b, 3u));
        bool side_b_loop_var = false;
        if (side_b.kind == PIR_OPER_VAL && side_b.u.val < fn->values.len) {
            PirBlockId sb_db = fn->values.data[side_b.u.val].def_block;
            if (sb_db < cfg->num_blocks && cfg->rpo_num[sb_db] != PIR_INVALID_ID &&
                cfg->rpo_num[sb_db] >= hdr_rpo) {
                side_b_loop_var = true;
            }
        }
        if (!side_b_load && !(is_fcmp && side_b_loop_var)) continue;

        bool     updates_cmp_hp = false;
        uint32_t n_lc_diff      = 0u;
        for (uint32_t k = 0u; k < nparams; ++k) {
            if (pir_operand_eq_exact(t_bt.args[k], f_bt.args[k])) continue;
            PirValueId mp   = fn->blocks.data[mblk].params.data[k];
            PirValueId hp_t = ifc_trace_loop_hdr_param(fn, cfg, b_rpo, t_bt.args[k], 3u);
            PirValueId hp_f = ifc_trace_loop_hdr_param(fn, cfg, b_rpo, f_bt.args[k], 3u);
            if ((hp_t == hp || hp_f == hp) &&
                ifc_val_feeds_hdr_param(fn, cfg, mblk, mp, hp)) {
                updates_cmp_hp = true;
                n_lc_diff++;
                continue;
            }
            if ((hp_t != PIR_INVALID_ID && ifc_val_feeds_hdr_param(fn, cfg, mblk, mp, hp_t)) ||
                (hp_f != PIR_INVALID_ID && ifc_val_feeds_hdr_param(fn, cfg, mblk, mp, hp_f))) {
                n_lc_diff++;
            }
        }
        /* (a) Multi-select argmax/argmin/pivot search updating >=2 loop-carried values
         *     (e.g. best value + best index/indices) on a load-vs-carried comparison. */
        if (updates_cmp_hp && n_lc_diff >= 2u &&
            (side_b_load || (is_fcmp && side_b_loop_var))) {
            return true;
        }
        /* (b) FP running-max/min/pivot chain (`hp -> [fabs] -> fcmp -> fcsel -> hp`):
         *     5-7 cycle FP compare+select loop-carried latency loses to 1-cycle branch
         *     prediction on a rarely-taken running-extremum update. */
        if (is_fcmp && updates_cmp_hp && pir_type_is_float(fn->values.data[hp].type) &&
            (side_b_load || (has_fabs && side_b_loop_var))) {
            return true;
        }
    }
    return false;
}

static bool ifc_cond_is_loop_argmax_or_fp(const PirFunction *fn, const PirCfg *cfg,
                                          PirBlockId b, PirBlockId mblk,
                                          PirOperand cond_op,
                                          PirBranchTarget t_bt, PirBranchTarget f_bt,
                                          uint32_t depth) {
    if (depth == 0u || cond_op.kind != PIR_OPER_VAL || cond_op.u.val >= fn->values.len) {
        return false;
    }
    PirInstId did = fn->values.data[cond_op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *d = &fn->insts.data[did];
    if ((d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U) ||
        (d->op >= PIR_OP_FCMP_OEQ && d->op <= PIR_OP_FCMP_UGE)) {
        return ifc_check_cmp_loop_argmax_or_fp(fn, cfg, b, mblk, d, t_bt, f_bt);
    }
    if (d->op == PIR_OP_AND || d->op == PIR_OP_OR || d->op == PIR_OP_XOR ||
        d->op == PIR_OP_COPY || d->op == PIR_OP_ZEXT || d->op == PIR_OP_TRUNC) {
        for (uint32_t k = 0u; k < d->operand_count; ++k) {
            if (ifc_cond_is_loop_argmax_or_fp(fn, cfg, b, mblk, d->operands[k],
                                              t_bt, f_bt, depth - 1u)) {
                return true;
            }
        }
    }
    return false;
}

/* Refuse to if-convert loop-carried argmax/argmin/pivot-search branches or FP running-max
 * chains inside loops while keeping integer single-accumulator max (e.g. Nussinov) and
 * non-loop-carried clamps branchless. */
static bool ifc_is_loop_carried_argmax_or_fp_chain(const PirFunction *fn, const PirCfg *cfg,
                                                   PirBlockId b, PirBlockId mblk,
                                                   PirOperand cond_op,
                                                   PirBranchTarget t_bt, PirBranchTarget f_bt) {
    if (b >= cfg->num_blocks || cfg->rpo_num[b] == PIR_INVALID_ID) return false;
    uint32_t nparams = fn->blocks.data[mblk].params.len;
    bool any_diff = false;
    for (uint32_t k = 0u; k < nparams; ++k) {
        if (!pir_operand_eq_exact(t_bt.args[k], f_bt.args[k])) {
            any_diff = true;
            break;
        }
    }
    if (!any_diff) return false;
    return ifc_cond_is_loop_argmax_or_fp(fn, cfg, b, mblk, cond_op, t_bt, f_bt, 4u);
}

/* Do not if-convert short-circuit `&&` / `||` merge blocks that only exist to
 * immediately branch on a boolean block param (e.g. `br %c1, S, M(0)` -> `M(%p): br %p, T, F`):
 * leaving them as CFG edges lets `thread_const_param_branches` emit zero-materialization
 * short-circuit branches instead of `cset + select + cmp + br`. */
static bool ifc_merge_is_bool_branch(const PirFunction *fn, PirBlockId mblk,
                                     PirBranchTarget t_bt, PirBranchTarget f_bt) {
    const PirBlock *mb = &fn->blocks.data[mblk];
    if (mb->params.len == 0u || mb->params.len > 2u || mb->insts.len == 0u) return false;
    uint32_t m_real = pir_block_non_dbg_count(fn, mb);
    if (m_real == 0u || m_real > 2u) return false;
    const PirInst *mterm = &fn->insts.data[mb->insts.data[mb->insts.len - 1u]];
    if (mterm->op != PIR_OP_BR || mterm->operands[0].kind != PIR_OPER_VAL) return false;
    PirValueId cond_v = mterm->operands[0].u.val;
    if (m_real == 2u) {
        uint32_t prev_idx = pir_block_prev_non_dbg(fn, mb, mb->insts.len - 1u);
        if (prev_idx == UINT32_MAX) return false;
        const PirInst *pi = &fn->insts.data[mb->insts.data[prev_idx]];
        if ((pi->op != PIR_OP_CMP_EQ && pi->op != PIR_OP_CMP_NE) ||
            pi->results[0] != cond_v || pi->operand_count != 2u) {
            return false;
        }
        uint64_t cv = 0u;
        if (pi->operands[0].kind == PIR_OPER_VAL && pir_op_const_int(fn, pi->operands[1], &cv) && cv == 0u) {
            cond_v = pi->operands[0].u.val;
        } else if (pi->operands[1].kind == PIR_OPER_VAL && pir_op_const_int(fn, pi->operands[0], &cv) && cv == 0u) {
            cond_v = pi->operands[1].u.val;
        } else {
            return false;
        }
    }
    for (uint32_t pk = 0u; pk < mb->params.len; ++pk) {
        if (mb->params.data[pk] != cond_v) continue;
        if (pk >= t_bt.arg_count || pk >= f_bt.arg_count) return false;
        uint64_t tv = 0u, fv = 0u;
        bool t_const = pir_op_const_int(fn, t_bt.args[pk], &tv) && (tv == 0u || tv == 1u);
        bool f_const = pir_op_const_int(fn, f_bt.args[pk], &fv) && (fv == 0u || fv == 1u);
        if (t_const != f_const) return true;
    }
    return false;
}

static bool scfg_inst_is_commutative(const PirInst *ins) {
    PirOpcode op = ins->op;
    if (op == PIR_OP_FADD || op == PIR_OP_FMUL) {
        return (ins->flags & PIR_FLAG_FAST) != 0u;
    }
    return op == PIR_OP_ADD || op == PIR_OP_MUL || op == PIR_OP_AND || op == PIR_OP_OR ||
           op == PIR_OP_XOR || op == PIR_OP_CMP_EQ || op == PIR_OP_CMP_NE ||
           op == PIR_OP_MIN_S || op == PIR_OP_MIN_U ||
           op == PIR_OP_MAX_S || op == PIR_OP_MAX_U ||
           op == PIR_OP_FCMP_OEQ || op == PIR_OP_FCMP_ONE ||
           op == PIR_OP_FCMP_UEQ || op == PIR_OP_FCMP_UNE;
}

static uint32_t scfg_intersect_load_align(uint32_t a0, uint32_t a1, PirType ty, uint8_t ptr_bytes) {
    if (a0 == a1) return a0;
    if (a0 > 0u && a1 > 0u) return (a0 < a1) ? a0 : a1;
    uint32_t nz = (a0 > 0u) ? a0 : a1;
    uint32_t tb = pir_type_bits(ty, ptr_bytes) / 8u;
    if (tb > 0u && (tb & (tb - 1u)) == 0u) {
        return (nz < tb) ? nz : tb;
    }
    return 1u;
}

static bool scfg_diamond_insts_match(const PirFunction *fn, const PirInst *a, const PirInst *b) {
    if (a->op != b->op || !pir_type_eq(a->ty, b->ty) ||
        a->operand_count != b->operand_count || a->imm_u64 != b->imm_u64) {
        return false;
    }
    if (a->results[0] == PIR_INVALID_ID || b->results[0] == PIR_INVALID_ID ||
        a->results[1] != PIR_INVALID_ID || b->results[1] != PIR_INVALID_ID) {
        return false;
    }
    if (a->results[0] >= fn->values.len || b->results[0] >= fn->values.len ||
        !pir_type_eq(fn->values.data[a->results[0]].type, fn->values.data[b->results[0]].type)) {
        return false;
    }
    if (a->op == PIR_OP_SHUFFLE) {
        if (a->shuffle_len != b->shuffle_len) return false;
        for (uint32_t k = 0u; k < a->shuffle_len; ++k) {
            if (a->shuffle_mask[k] != b->shuffle_mask[k]) return false;
        }
    }
    bool exact = true;
    for (uint32_t k = 0u; k < a->operand_count; ++k) {
        if (!pir_operand_eq_exact(a->operands[k], b->operands[k])) {
            exact = false;
            break;
        }
    }
    if (exact) return true;
    if (a->operand_count == 2u && scfg_inst_is_commutative(a) && scfg_inst_is_commutative(b) &&
        pir_operand_eq_exact(a->operands[0], b->operands[1]) &&
        pir_operand_eq_exact(a->operands[1], b->operands[0])) {
        return true;
    }
    return false;
}

/* Diamond GVN-Hoist: when block P ends in `br cond, T, E` where T and E are distinct
 * single-predecessor children of P, hoist identical pure non-trapping expressions and
 * identical non-volatile loads (occurring before any aliasing write/call/trap/earlier-load
 * in both T and E) into the end of P right before `br`. Non-speculative: every path through
 * P executes either T or E, so hoisted loads execute unconditionally. */
static bool hoist_diamond_common(const PirModule *mod, PirFunction *fn,
                                 const PirTargetSpec *target, const PirCfg *cfg) {
    enum { MAX_SCAN_PER_ARM = 20u, MAX_HOIST_PER_DIA = 8u };
    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;
    bool any_hoisted = false;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        PirBlock *bb = &fn->blocks.data[b];
        if (bb->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[bb->insts.data[bb->insts.len - 1u]];
        if (term->op != PIR_OP_BR) continue;

        PirBlockId t0 = term->targets[0].target;
        PirBlockId t1 = term->targets[1].target;
        if (t0 == t1 || t0 == 0u || t1 == 0u || t0 == b || t1 == b ||
            t0 >= fn->blocks.len || t1 >= fn->blocks.len) {
            continue;
        }
        if (cfg->preds[t0].len != 1u || cfg->preds[t0].data[0] != b ||
            cfg->preds[t1].len != 1u || cfg->preds[t1].data[0] != b) {
            continue;
        }
        if (fn->blocks.data[t0].params.len != 0u || fn->blocks.data[t1].params.len != 0u) {
            continue;
        }

        /* Only hoist loads across short converging diamonds (both arms jump to the same merge
         * block with <= 12 insts each), avoiding speculative/duplicate load hoisting in large
         * VM dispatchers (e.g. luaV_execute). */
        bool dia_short_merge = false;
        {
            const PirBlock *tb0 = &fn->blocks.data[t0];
            const PirBlock *fb0 = &fn->blocks.data[t1];
            if (tb0->insts.len >= 1u && tb0->insts.len <= 12u &&
                fb0->insts.len >= 1u && fb0->insts.len <= 12u) {
                const PirInst *tt0 = &fn->insts.data[tb0->insts.data[tb0->insts.len - 1u]];
                const PirInst *ft0 = &fn->insts.data[fb0->insts.data[fb0->insts.len - 1u]];
                if (tt0->op == PIR_OP_JMP && ft0->op == PIR_OP_JMP &&
                    tt0->targets[0].target == ft0->targets[0].target) {
                    dia_short_merge = true;
                }
            }
        }

        for (uint32_t hcount = 0u; hcount < MAX_HOIST_PER_DIA; ++hcount) {
            PirBlock *tb = &fn->blocks.data[t0];
            PirBlock *fb = &fn->blocks.data[t1];
            if (tb->insts.len < 2u || fb->insts.len < 2u) break;

            uint32_t nt = tb->insts.len - 1u;
            uint32_t nf = fb->insts.len - 1u;
            bool t0_seen_trap  = false;
            bool t0_seen_write = false;
            bool t0_seen_load  = false;
            uint32_t t0_scanned = 0u;
            bool hoisted_one = false;

            for (uint32_t j0 = 0u; j0 < nt && t0_scanned < MAX_SCAN_PER_ARM && !hoisted_one; ++j0) {
                PirInstId iid0 = tb->insts.data[j0];
                const PirInst *ins0 = &fn->insts.data[iid0];
                if (pir_inst_is_dbg(ins0)) continue;
                t0_scanned++;

                uint32_t eff0 = pir_inst_effects(mod, fn, ins0);
                bool t0_mem_clean = (!t0_seen_trap && !t0_seen_write && !t0_seen_load);

                bool is_cand_load = (dia_short_merge && ins0->op == PIR_OP_LOAD && t0_mem_clean &&
                                     (ins0->flags & (PIR_FLAG_VOLATILE | PIR_FLAG_TRAP |
                                                     PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
                                     ins0->operand_count == 1u &&
                                     !pir_op_is_tls_sym(mod, &ins0->operands[0]));
                bool is_cand_pure = (!is_cand_load &&
                                     (eff0 & PIR_EFF_PURE_HOISTABLE) != 0u &&
                                     (eff0 & (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL |
                                              PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_READ_MEM |
                                              PIR_EFF_MAY_WRITE_MEM)) == 0u);

                if ((is_cand_load || is_cand_pure) &&
                    ins0->results[0] != PIR_INVALID_ID && ins0->results[1] == PIR_INVALID_ID) {
                    bool ops_dom = true;
                    for (uint32_t k = 0u; k < ins0->operand_count; ++k) {
                        if (ins0->operands[k].kind == PIR_OPER_VAL) {
                            PirValueId ov = ins0->operands[k].u.val;
                            if (ov >= fn->values.len || fn->values.data[ov].def_block == t0) {
                                ops_dom = false;
                                break;
                            }
                        }
                    }
                    if (ops_dom) {
                        bool t1_seen_trap  = false;
                        bool t1_seen_write = false;
                        bool t1_seen_load  = false;
                        uint32_t t1_scanned = 0u;

                        for (uint32_t j1 = 0u; j1 < nf && t1_scanned < MAX_SCAN_PER_ARM; ++j1) {
                            PirInstId iid1 = fb->insts.data[j1];
                            const PirInst *ins1 = &fn->insts.data[iid1];
                            if (pir_inst_is_dbg(ins1)) continue;
                            t1_scanned++;

                            uint32_t eff1 = pir_inst_effects(mod, fn, ins1);
                            bool t1_mem_clean = (!t1_seen_trap && !t1_seen_write && !t1_seen_load);

                            if (is_cand_load && !t1_mem_clean) break;

                            if (scfg_diamond_insts_match(fn, ins0, ins1)) {
                                bool match_ok = true;
                                if (is_cand_load) {
                                    if ((ins1->flags & (PIR_FLAG_VOLATILE | PIR_FLAG_TRAP |
                                                        PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
                                        match_ok = false;
                                    }
                                } else {
                                    if ((eff1 & PIR_EFF_PURE_HOISTABLE) == 0u ||
                                        (eff1 & (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL |
                                                 PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_READ_MEM |
                                                 PIR_EFF_MAY_WRITE_MEM)) != 0u) {
                                        match_ok = false;
                                    }
                                }
                                if (match_ok) {
                                    PirInst *hins = &fn->insts.data[iid0];
                                    PirValueId v0 = hins->results[0];
                                    PirValueId v1 = ins1->results[0];
                                    if (is_cand_load) {
                                        hins->align = scfg_intersect_load_align(
                                            hins->align, ins1->align, hins->ty, ptr_bytes);
                                        hins->tbaa  = (hins->tbaa == ins1->tbaa) ? hins->tbaa : 0u;
                                        hins->flags &= ins1->flags;
                                    } else {
                                        hins->flags &= ins1->flags;
                                        if (!t0_mem_clean || !t1_mem_clean) {
                                            pir_inst_clear_spec_flags(hins);
                                        }
                                    }

                                    /* Remove iid0 from t0 and iid1 from t1. */
                                    for (uint32_t q = j0; q + 1u < tb->insts.len; ++q) {
                                        tb->insts.data[q] = tb->insts.data[q + 1u];
                                    }
                                    tb->insts.len--;
                                    for (uint32_t q = j1; q + 1u < fb->insts.len; ++q) {
                                        fb->insts.data[q] = fb->insts.data[q + 1u];
                                    }
                                    fb->insts.len--;

                                    /* Insert iid0 into b before its terminator, and BEFORE the
                                     * immediately preceding br-condition cmp/fcmp if iid0 does
                                     * not depend on it (preserving cmp+br flag fusion!). */
                                    PirBlock *bmut = &fn->blocks.data[b];
                                    uint32_t ins_pos = bmut->insts.len - 1u;
                                    if (ins_pos > 0u) {
                                        const PirInst *bt_ins = &fn->insts.data[bmut->insts.data[ins_pos]];
                                        PirInstId prev_iid = bmut->insts.data[ins_pos - 1u];
                                        const PirInst *prev_ins = &fn->insts.data[prev_iid];
                                        if (bt_ins->op == PIR_OP_BR && bt_ins->operand_count >= 1u &&
                                            bt_ins->operands[0].kind == PIR_OPER_VAL &&
                                            prev_ins->results[0] == bt_ins->operands[0].u.val) {
                                            bool dep_on_cond = false;
                                            for (uint32_t k = 0u; k < hins->operand_count; ++k) {
                                                if (hins->operands[k].kind == PIR_OPER_VAL &&
                                                    hins->operands[k].u.val == prev_ins->results[0]) {
                                                    dep_on_cond = true;
                                                    break;
                                                }
                                            }
                                            if (!dep_on_cond) ins_pos--;
                                        }
                                    }
                                    PirInstId bterm_iid = bmut->insts.data[bmut->insts.len - 1u];
                                    PIR_VEC_PUSH(&bmut->insts, bterm_iid);
                                    for (uint32_t q = bmut->insts.len - 2u; q > ins_pos; --q) {
                                        bmut->insts.data[q] = bmut->insts.data[q - 1u];
                                    }
                                    bmut->insts.data[ins_pos] = iid0;
                                    fn->values.data[v0].def_block = b;

                                    /* Replace all uses of v1 with v0 (v0 in b strictly dominates t1). */
                                    for (uint32_t ob = 0u; ob < fn->blocks.len; ++ob) {
                                        pir_block_replace_val(fn, ob, v1, v0);
                                    }

                                    hoisted_one = true;
                                    any_hoisted = true;
                                    break;
                                }
                            }

                            if ((eff1 & (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL |
                                         PIR_EFF_MEM_BARRIER)) != 0u ||
                                ins1->op == PIR_OP_TRAP || ins1->op == PIR_OP_TRAP_IF ||
                                ins1->op == PIR_OP_UNREACHABLE) {
                                t1_seen_trap = true;
                            }
                            if ((eff1 & PIR_EFF_MAY_WRITE_MEM) != 0u) t1_seen_write = true;
                            if (ins1->op == PIR_OP_LOAD)              t1_seen_load  = true;
                        }
                    }
                }

                if (hoisted_one) break;

                if ((eff0 & (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL |
                             PIR_EFF_MEM_BARRIER)) != 0u ||
                    ins0->op == PIR_OP_TRAP || ins0->op == PIR_OP_TRAP_IF ||
                    ins0->op == PIR_OP_UNREACHABLE) {
                    t0_seen_trap = true;
                }
                if ((eff0 & PIR_EFF_MAY_WRITE_MEM) != 0u) t0_seen_write = true;
                if (ins0->op == PIR_OP_LOAD)              t0_seen_load  = true;
            }
            if (!hoisted_one) break;
        }
    }
    return any_hoisted;
}

static bool ifc_inst_is_expensive_for_unswitch(const PirInst *ins) {
    if (ins->op == PIR_OP_LOAD || ins->op == PIR_OP_STORE ||
        ins->op == PIR_OP_MUL ||
        ins->op == PIR_OP_DIV_S || ins->op == PIR_OP_DIV_U ||
        ins->op == PIR_OP_REM_S || ins->op == PIR_OP_REM_U ||
        ins->op == PIR_OP_SELECT) {
        return true;
    }
    if (ins->ty.kind == PIR_TYPE_SCALAR && pir_scalar_is_float(ins->ty.u.scalar)) {
        return true;
    }
    return false;
}

static bool ifc_unsw_inst_forbidden(const PirModule *mod, const PirInst *ins) {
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

static bool ifc_op_is_loop_inv_dag(const PirModule *mod, const PirFunction *fn,
                                   const PirDom *dom, const PirLoop *lp,
                                   PirOperand op, uint32_t depth) {
    if (op.kind == PIR_OPER_UNDEF || pir_op_is_tls_sym(mod, &op)) return false;
    if (op.kind != PIR_OPER_VAL) return true;
    if (op.u.val >= fn->values.len) return false;
    PirValueId v = op.u.val;
    PirBlockId db = fn->values.data[v].def_block;
    if (db == PIR_INVALID_ID) return true;
    if (db >= lp->num_blocks || !lp->in_loop[db]) {
        return db < dom->num_blocks && pir_dom_dominates(dom, db, lp->header);
    }
    if (depth >= 4u) return false;
    PirInstId did = fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *dins = &fn->insts.data[did];
    if (pir_inst_result_count(dins) != 1u || dins->results[0] != v) return false;
    uint32_t eff = pir_inst_effects(mod, fn, dins);
    if ((eff & PIR_EFF_PURE_HOISTABLE) == 0u || (eff & PIR_EFF_REAL_CALL) != 0u) {
        return false;
    }
    for (uint32_t k = 0u; k < dins->operand_count; ++k) {
        if (!ifc_op_is_loop_inv_dag(mod, fn, dom, lp, dins->operands[k], depth + 1u)) {
            return false;
        }
    }
    return true;
}

/* Preserve non-trivial loop-invariant diamonds inside compact innermost loops so
 * pir_opt_loop_unswitch_ex can hoist the invariant condition out of the loop instead
 * of flattening both arms into unconditional per-iteration selects. */
static bool ifc_diamond_is_unswitchable_in_loop(const PirModule *mod, const PirFunction *fn,
                                                const PirTargetSpec *target, const PirCfg *cfg,
                                                PirDom *dom_io, PirLoopInfo *li_io,
                                                bool *loops_built_io,
                                                PirBlockId b, PirBlockId mblk,
                                                PirOperand cond_op) {
    if (cond_op.kind != PIR_OPER_VAL || cond_op.u.val >= fn->values.len) return false;
    if (!*loops_built_io) {
        pir_dom_build(dom_io, cfg);
        pir_loops_build(li_io, cfg, dom_io);
        *loops_built_io = true;
    }
    if (li_io->loops.len == 0u) return false;

    uint32_t best_lx = UINT32_MAX;
    uint32_t best_sz = UINT32_MAX;
    for (uint32_t lx = 0u; lx < li_io->loops.len; ++lx) {
        const PirLoop *lp = &li_io->loops.data[lx];
        if (b < lp->num_blocks && lp->in_loop[b] && lp->blocks.len < best_sz) {
            best_lx = lx;
            best_sz = lp->blocks.len;
        }
    }
    if (best_lx == UINT32_MAX || !pir_loop_is_innermost(li_io, best_lx)) return false;

    const PirLoop *lp = &li_io->loops.data[best_lx];
    if (mblk >= lp->num_blocks || !lp->in_loop[mblk]) return false;

    bool tight_gpr = (target != NULL && target->caps.alloc_gpr > 0u &&
                      target->caps.alloc_gpr <= 8u);
    uint32_t max_lp_blks  = tight_gpr ? 10u : 24u;
    uint32_t max_lp_insts = tight_gpr ? 45u : 180u;
    if (lp->blocks.len == 0u || lp->blocks.len > max_lp_blks) return false;

    PirBlockId hdr = lp->header;
    if (hdr == 0u || hdr >= cfg->num_blocks || !cfg->reachable[hdr]) return false;

    bool has_out_pred = false;
    for (uint32_t pi = 0u; pi < cfg->preds[hdr].len; ++pi) {
        PirBlockId pb = cfg->preds[hdr].data[pi];
        if (pb < lp->num_blocks && cfg->reachable[pb] && !lp->in_loop[pb]) {
            has_out_pred = true;
            break;
        }
    }
    if (!has_out_pred) return false;

    uint32_t lp_insts = 0u;
    for (uint32_t m = 0u; m < lp->blocks.len; ++m) {
        PirBlockId lb = lp->blocks.data[m];
        if (lb != hdr) {
            for (uint32_t pi = 0u; pi < cfg->preds[lb].len; ++pi) {
                PirBlockId pb = cfg->preds[lb].data[pi];
                if (pb < lp->num_blocks && cfg->reachable[pb] && !lp->in_loop[pb]) {
                    return false;
                }
            }
        }
        const PirBlock *lblk = &fn->blocks.data[lb];
        if (lblk->insts.len == 0u) return false;
        for (uint32_t j = 0u; j < lblk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[lblk->insts.data[j]];
            if (ifc_unsw_inst_forbidden(mod, ins)) return false;
            if (!pir_inst_is_dbg(ins)) lp_insts++;
        }
        if (lp_insts > max_lp_insts) return false;
    }

    return ifc_op_is_loop_inv_dag(mod, fn, dom_io, lp, cond_op, 0u);
}

static bool if_convert_diamonds(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                                const PirCfg *cfg) {
    bool no_cmov = !pir_target_has_hw_cmov(target) ||
                   (target != NULL && (target->ptr_bytes < 4u ||
                                       (target->caps.max_int_bits > 0u &&
                                        target->caps.max_int_bits <= 16u)));
    uint32_t max_diff_phis = no_cmov ? 1u : (pir_target_is_tight_regs(target) ? 2u : 4u);
    uint32_t max_nparams   = no_cmov ? 4u : 16u;
    bool has_backedge = pir_cfg_has_backedge(cfg);
    PirDom ifc_dom;
    PirLoopInfo ifc_li;
    bool ifc_loops_built = false;
    bool ret = false;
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
            if (nparams == 0u || nparams > 16u ||
                term->targets[0].arg_count != nparams ||
                term->targets[1].arg_count != nparams) {
                continue;
            }
            bool ok = true;
            uint32_t n_diff = 0u;
            for (uint32_t k = 0u; k < nparams; ++k) {
                if (pir_operand_eq_exact(term->targets[0].args[k], term->targets[1].args[k])) continue;
                n_diff++;
                PirType pty = fn->values.data[fn->blocks.data[t0].params.data[k]].type;
                if (pty.kind != PIR_TYPE_SCALAR ||
                    term->targets[0].args[k].kind == PIR_OPER_SYM ||
                    term->targets[1].args[k].kind == PIR_OPER_SYM) {
                    ok = false;
                    break;
                }
            }
            if (n_diff > 4u) ok = false;
            if (ok && ifc_is_load_dep_loop_ptr_advance(fn, cfg, b, t0, term->operands[0],
                                                       term->targets[0], term->targets[1])) {
                ok = false;
            }
            if (ok && ifc_is_loop_carried_argmax_or_fp_chain(fn, cfg, b, t0, term->operands[0],
                                                             term->targets[0], term->targets[1])) {
                ok = false;
            }
            if (ok) {
                PirOperand cond_op = term->operands[0];
                PirBranchTarget t_bt = term->targets[0];
                PirBranchTarget f_bt = term->targets[1];
                uint32_t sline = term->src_line;
                uint32_t sloc  = term->loc_idx;
                fn->blocks.data[b].insts.len--;
                emit_ifc_merge_jmp(mod, fn, b, t0, cond_op, t_bt, f_bt, sline, sloc);
                ret = true;
                goto cleanup_ifc;
            }
            continue;
        }

        for (int side_idx = 0; side_idx < 2; ++side_idx) {
            PirBlockId sblk = (side_idx == 0) ? t0 : t1;
            PirBlockId mblk = (side_idx == 0) ? t1 : t0;
            if (sblk == 0u || sblk == b || mblk == 0u || mblk == b) continue;
            bool sblk_sole = (cfg->preds[sblk].len == 1u && cfg->preds[sblk].data[0] == b);
            if (!sblk_sole && (no_cmov || cfg->preds[sblk].len == 0u || cfg->preds[sblk].len > 4u)) {
                continue;
            }

            const PirBlock *sb = &fn->blocks.data[sblk];
            uint32_t sb_real = pir_block_non_dbg_count(fn, sb);
            uint32_t max_tri_real = (!no_cmov && sblk_sole) ? 11u : 6u;
            if (sb->params.len != 0u || sb->insts.len == 0u || sb_real == 0u || sb_real > max_tri_real) continue;
            uint32_t n_alu = sb->insts.len - 1u;
            uint32_t n_alu_real = sb_real - 1u;
            const PirInst *sjmp = &fn->insts.data[sb->insts.data[n_alu]];
            if (sjmp->op != PIR_OP_JMP || sjmp->targets[0].target != mblk) continue;

            PirBranchTarget t_bt = (side_idx == 0) ? sjmp->targets[0] : term->targets[0];
            PirBranchTarget f_bt = (side_idx == 0) ? term->targets[1] : sjmp->targets[0];
            uint32_t nparams = fn->blocks.data[mblk].params.len;
            if (t_bt.arg_count != nparams || f_bt.arg_count != nparams) continue;
            if (nparams > max_nparams) continue;

            bool ok = true;
            uint32_t n_diff = 0u;
            for (uint32_t k = 0u; k < nparams; ++k) {
                if (pir_operand_eq_exact(t_bt.args[k], f_bt.args[k])) continue;
                PirType pty = fn->values.data[fn->blocks.data[mblk].params.data[k]].type;
                if (pty.kind != PIR_TYPE_SCALAR ||
                    t_bt.args[k].kind == PIR_OPER_SYM || f_bt.args[k].kind == PIR_OPER_SYM) {
                    ok = false;
                    break;
                }
                n_diff++;
            }
            if (!ok || n_diff > max_diff_phis) continue;

            bool has_select = false;
            for (uint32_t j = 0u; j < n_alu; ++j) {
                if (fn->insts.data[sb->insts.data[j]].op == PIR_OP_SELECT) {
                    has_select = true;
                    break;
                }
            }
            if (n_diff >= 2u && !has_select && n_alu_real > (n_diff >= 3u ? 6u : 8u)) continue;
            uint32_t max_tri_cmp_alu = (!no_cmov && sblk_sole) ? 10u : 5u;
            bool allow_tri_cmp = (has_select && n_alu_real <= max_tri_cmp_alu &&
                                  n_diff <= max_diff_phis) ||
                                 (!no_cmov && sblk_sole && n_alu_real <= 6u && n_diff <= 1u);
            bool alu_ok = true;
            uint32_t ro_loads = 0u;
            for (uint32_t j = 0u; j < n_alu; ++j) {
                const PirInst *sins = &fn->insts.data[sb->insts.data[j]];
                if (pir_inst_is_dbg(sins)) continue;
                if (sblk_sole && !no_cmov && ro_loads == 0u && sb_real <= 6u &&
                    is_safe_rodata_table_load(mod, fn, target, sins)) {
                    ro_loads++;
                    continue;
                }
                if (!is_pure_speculatable_alu(mod, fn, sins, allow_tri_cmp) ||
                    ((no_cmov || !sblk_sole) && sins->op == PIR_OP_MUL)) {
                    alu_ok = false;
                    break;
                }
            }
            if (!alu_ok) continue;

            if (ok && ifc_merge_is_bool_branch(fn, mblk, t_bt, f_bt)) {
                ok = false;
            }
            if (ok && ifc_is_load_dep_loop_ptr_advance(fn, cfg, b, mblk,
                                                       term->operands[0], t_bt, f_bt)) {
                ok = false;
            }
            if (ok && ifc_is_loop_carried_argmax_or_fp_chain(fn, cfg, b, mblk,
                                                             term->operands[0], t_bt, f_bt)) {
                ok = false;
            }
            if (ok && has_backedge) {
                uint32_t s_nontriv = 0u;
                bool s_exp = false;
                for (uint32_t j = 0u; j < n_alu; ++j) {
                    const PirInst *sins = &fn->insts.data[sb->insts.data[j]];
                    if (pir_inst_is_dbg(sins)) continue;
                    if (ifc_inst_is_expensive_for_unswitch(sins)) s_exp = true;
                    if (sins->op != PIR_OP_TRUNC && sins->op != PIR_OP_ZEXT &&
                        sins->op != PIR_OP_SEXT && sins->op != PIR_OP_CONST &&
                        sins->op != PIR_OP_COPY) {
                        s_nontriv++;
                    }
                }
                if ((s_nontriv >= 2u || s_exp) &&
                    ifc_diamond_is_unswitchable_in_loop(mod, fn, target, cfg,
                                                        &ifc_dom, &ifc_li, &ifc_loops_built,
                                                        b, mblk, term->operands[0])) {
                    ok = false;
                }
            }
            if (!ok) continue;

            /* Pop br from B, hoist (or clone if shared) S's pure ALU insts into B,
             * emit param selects, then jmp .M. */
            PirOperand cond_op = term->operands[0];
            uint32_t sline = term->src_line;
            uint32_t sloc  = term->loc_idx;
            if (!sblk_sole) {
                if (side_idx == 0) t_bt = clone_branch_target(mod, t_bt);
                else               f_bt = clone_branch_target(mod, f_bt);
            }
            fn->blocks.data[b].insts.len--;
            if (sblk_sole) {
                hoist_spec_range(fn, b, sblk, 0u, n_alu, UINT32_MAX);
                fn->blocks.data[sblk].insts.len = 0u;
            } else {
                PirValueId orig_r[6], clone_r[6];
                uint32_t nc = 0u;
                clone_spec_range(mod, fn, b, sblk, 0u, n_alu, orig_r, clone_r, &nc, 6u);
                PirBranchTarget *s_bt = (side_idx == 0) ? &t_bt : &f_bt;
                for (uint32_t k = 0u; k < s_bt->arg_count; ++k) {
                    s_bt->args[k] = remap_small_op(s_bt->args[k], orig_r, clone_r, nc);
                }
            }

            emit_ifc_merge_jmp(mod, fn, b, mblk, cond_op, t_bt, f_bt, sline, sloc);
            ret = true;
            goto cleanup_ifc;
        }

        /* Also handle symmetric 2-sided diamonds (including nested select diamonds
         * and shared pure arms from short-circuit && / || like PNG Paeth predictors):
         *   B: br %cond, .T, .F  where .T and .F have small pure ALU/select/cmp insts
         *      and both jump to the same merge block .M (or both return)! */
        if (t0 != 0u && t0 != b && t1 != 0u && t1 != b) {
            bool t0_sole = (cfg->preds[t0].len == 1u && cfg->preds[t0].data[0] == b);
            bool t1_sole = (cfg->preds[t1].len == 1u && cfg->preds[t1].data[0] == b);
            bool arms_pred_ok = (t0_sole && t1_sole) ||
                                (!no_cmov && (t0_sole || t1_sole) &&
                                 cfg->preds[t0].len > 0u && cfg->preds[t0].len <= 4u &&
                                 cfg->preds[t1].len > 0u && cfg->preds[t1].len <= 4u);
            if (!arms_pred_ok) continue;

            const PirBlock *tb = &fn->blocks.data[t0];
            const PirBlock *fb = &fn->blocks.data[t1];
            uint32_t tb_real = pir_block_non_dbg_count(fn, tb);
            uint32_t fb_real = pir_block_non_dbg_count(fn, fb);
            bool dia_has_select = false;
            if (tb->insts.len >= 1u && fb->insts.len >= 1u) {
                for (uint32_t j = 0u; j + 1u < tb->insts.len && !dia_has_select; ++j) {
                    if (fn->insts.data[tb->insts.data[j]].op == PIR_OP_SELECT) dia_has_select = true;
                }
                for (uint32_t j = 0u; j + 1u < fb->insts.len && !dia_has_select; ++j) {
                    if (fn->insts.data[fb->insts.data[j]].op == PIR_OP_SELECT) dia_has_select = true;
                }
            }
            uint32_t max_dia_real = (!no_cmov && t0_sole && t1_sole)
                                  ? (dia_has_select ? 11u : 10u) : 6u;
            uint32_t max_arm_cost = (!no_cmov && t0_sole && t1_sole)
                                  ? (dia_has_select ? 7u : 6u) : 3u;
            uint32_t max_cmp_cost = (!no_cmov && dia_has_select)
                                  ? ((t0_sole && t1_sole) ? 10u : 4u)
                                  : ((!no_cmov && t0_sole && t1_sole) ? 8u : 3u);

            if (tb->params.len == 0u && fb->params.len == 0u &&
                tb->insts.len >= 1u && tb_real >= 1u && tb_real <= max_dia_real &&
                fb->insts.len >= 1u && fb_real >= 1u && fb_real <= max_dia_real) {
                uint32_t nt = tb->insts.len - 1u;
                uint32_t nf = fb->insts.len - 1u;
                uint32_t nt_cost = 0u, nf_cost = 0u;
                for (uint32_t j = 0u; j < nt; ++j) {
                    const PirInst *ti = &fn->insts.data[tb->insts.data[j]];
                    if (pir_inst_is_dbg(ti)) continue;
                    if (ti->op != PIR_OP_TRUNC && ti->op != PIR_OP_ZEXT && ti->op != PIR_OP_SEXT &&
                        ti->op != PIR_OP_CONST && ti->op != PIR_OP_COPY) nt_cost++;
                }
                for (uint32_t j = 0u; j < nf; ++j) {
                    const PirInst *fi = &fn->insts.data[fb->insts.data[j]];
                    if (pir_inst_is_dbg(fi)) continue;
                    if (fi->op != PIR_OP_TRUNC && fi->op != PIR_OP_ZEXT && fi->op != PIR_OP_SEXT &&
                        fi->op != PIR_OP_CONST && fi->op != PIR_OP_COPY) nf_cost++;
                }
                if (nt_cost > max_arm_cost || nf_cost > max_arm_cost) continue;
                const PirInst *tjmp = &fn->insts.data[tb->insts.data[nt]];
                const PirInst *fjmp = &fn->insts.data[fb->insts.data[nf]];
                if (tjmp->op == PIR_OP_JMP && fjmp->op == PIR_OP_JMP &&
                    tjmp->targets[0].target == fjmp->targets[0].target &&
                    tjmp->targets[0].target != b && tjmp->targets[0].target != 0u) {
                    PirBlockId mblk = tjmp->targets[0].target;
                    uint32_t nparams = fn->blocks.data[mblk].params.len;
                    bool ok = (tjmp->targets[0].arg_count == nparams &&
                               fjmp->targets[0].arg_count == nparams &&
                               nparams <= max_nparams);
                    uint32_t n_diff = 0u;
                    for (uint32_t k = 0u; k < nparams && ok; ++k) {
                        if (pir_operand_eq_exact(tjmp->targets[0].args[k], fjmp->targets[0].args[k])) {
                            continue;
                        }
                        if (fn->values.data[fn->blocks.data[mblk].params.data[k]].type.kind != PIR_TYPE_SCALAR ||
                            tjmp->targets[0].args[k].kind == PIR_OPER_SYM ||
                            fjmp->targets[0].args[k].kind == PIR_OPER_SYM) {
                            ok = false;
                        } else {
                            n_diff++;
                        }
                    }
                    if (n_diff > max_diff_phis) ok = false;
                    if (n_diff >= 2u && !dia_has_select && (nt_cost + nf_cost) > 8u) ok = false;
                    if (n_diff <= 1u && !dia_has_select && (nt_cost > 5u || nf_cost > 5u)) ok = false;
                    bool allow_dia_cmp = (nt_cost + nf_cost <= max_cmp_cost && n_diff <= max_diff_phis);
                    uint32_t ro_loads = 0u;
                    for (uint32_t j = 0u; j < nt && ok; ++j) {
                        const PirInst *ti = &fn->insts.data[tb->insts.data[j]];
                        if (pir_inst_is_dbg(ti)) continue;
                        if (t0_sole && !no_cmov && ro_loads == 0u &&
                            tb_real <= 6u && fb_real <= 6u &&
                            is_safe_rodata_table_load(mod, fn, target, ti)) {
                            ro_loads++;
                            continue;
                        }
                        if (!is_pure_speculatable_alu(mod, fn, ti, allow_dia_cmp) ||
                            ((no_cmov || !t0_sole) && ti->op == PIR_OP_MUL)) ok = false;
                    }
                    for (uint32_t j = 0u; j < nf && ok; ++j) {
                        const PirInst *fi = &fn->insts.data[fb->insts.data[j]];
                        if (pir_inst_is_dbg(fi)) continue;
                        if (t1_sole && !no_cmov && ro_loads == 0u &&
                            tb_real <= 6u && fb_real <= 6u &&
                            is_safe_rodata_table_load(mod, fn, target, fi)) {
                            ro_loads++;
                            continue;
                        }
                        if (!is_pure_speculatable_alu(mod, fn, fi, allow_dia_cmp) ||
                            ((no_cmov || !t1_sole) && fi->op == PIR_OP_MUL)) ok = false;
                    }
                    if (ok && ifc_merge_is_bool_branch(fn, mblk,
                                                       tjmp->targets[0],
                                                       fjmp->targets[0])) {
                        ok = false;
                    }
                    if (ok && ifc_is_load_dep_loop_ptr_advance(fn, cfg, b, mblk,
                                                               term->operands[0],
                                                               tjmp->targets[0],
                                                               fjmp->targets[0])) {
                        ok = false;
                    }
                    if (ok && ifc_is_loop_carried_argmax_or_fp_chain(fn, cfg, b, mblk,
                                                                     term->operands[0],
                                                                     tjmp->targets[0],
                                                                     fjmp->targets[0])) {
                        ok = false;
                    }
                    if (ok && has_backedge) {
                        bool dia_exp = false;
                        for (uint32_t j = 0u; j < nt && !dia_exp; ++j) {
                            const PirInst *ti = &fn->insts.data[tb->insts.data[j]];
                            if (!pir_inst_is_dbg(ti) && ifc_inst_is_expensive_for_unswitch(ti)) {
                                dia_exp = true;
                            }
                        }
                        for (uint32_t j = 0u; j < nf && !dia_exp; ++j) {
                            const PirInst *fi = &fn->insts.data[fb->insts.data[j]];
                            if (!pir_inst_is_dbg(fi) && ifc_inst_is_expensive_for_unswitch(fi)) {
                                dia_exp = true;
                            }
                        }
                        if ((nt_cost + nf_cost >= 2u || dia_exp) &&
                            ifc_diamond_is_unswitchable_in_loop(mod, fn, target, cfg,
                                                                &ifc_dom, &ifc_li, &ifc_loops_built,
                                                                b, mblk, term->operands[0])) {
                            ok = false;
                        }
                    }
                    if (ok) {
                        PirBranchTarget t_bt = t0_sole ? tjmp->targets[0] : clone_branch_target(mod, tjmp->targets[0]);
                        PirBranchTarget f_bt = t1_sole ? fjmp->targets[0] : clone_branch_target(mod, fjmp->targets[0]);
                        PirOperand cond_op   = term->operands[0];
                        uint32_t sline       = term->src_line;
                        uint32_t sloc        = term->loc_idx;
                        fn->blocks.data[b].insts.len--;
                        if (t0_sole) {
                            hoist_spec_range(fn, b, t0, 0u, nt, UINT32_MAX);
                            fn->blocks.data[t0].insts.len = 0u;
                        } else {
                            PirValueId orig_r[6], clone_r[6];
                            uint32_t nc = 0u;
                            clone_spec_range(mod, fn, b, t0, 0u, nt, orig_r, clone_r, &nc, 6u);
                            for (uint32_t k = 0u; k < t_bt.arg_count; ++k) {
                                t_bt.args[k] = remap_small_op(t_bt.args[k], orig_r, clone_r, nc);
                            }
                        }
                        if (t1_sole) {
                            hoist_spec_range(fn, b, t1, 0u, nf, UINT32_MAX);
                            fn->blocks.data[t1].insts.len = 0u;
                        } else {
                            PirValueId orig_r[6], clone_r[6];
                            uint32_t nc = 0u;
                            clone_spec_range(mod, fn, b, t1, 0u, nf, orig_r, clone_r, &nc, 6u);
                            for (uint32_t k = 0u; k < f_bt.arg_count; ++k) {
                                f_bt.args[k] = remap_small_op(f_bt.args[k], orig_r, clone_r, nc);
                            }
                        }
                        emit_ifc_merge_jmp(mod, fn, b, mblk, cond_op, t_bt, f_bt, sline, sloc);
                        ret = true;
                        goto cleanup_ifc;
                    }
                } else if (tjmp->op == PIR_OP_RET && fjmp->op == PIR_OP_RET &&
                           tjmp->operand_count == 1u && fjmp->operand_count == 1u &&
                           fn->ret_type.kind == PIR_TYPE_SCALAR &&
                           pir_fn_ret_count(fn) == 1u &&
                           tjmp->operands[0].kind != PIR_OPER_SYM &&
                           fjmp->operands[0].kind != PIR_OPER_SYM) {
                    /* Twin-ret diamond: `if (cond) return t_val; else return f_val;` ->
                     * hoist pure ops + single select + ret (eliminates branch & duplicate epilogue). */
                    bool ok = true;
                    bool allow_dia_cmp = (nt_cost + nf_cost <= max_cmp_cost);
                    uint32_t ro_loads = 0u;
                    for (uint32_t j = 0u; j < nt && ok; ++j) {
                        const PirInst *ti = &fn->insts.data[tb->insts.data[j]];
                        if (pir_inst_is_dbg(ti)) continue;
                        if (t0_sole && !no_cmov && ro_loads == 0u &&
                            tb_real <= 6u && fb_real <= 6u &&
                            is_safe_rodata_table_load(mod, fn, target, ti)) {
                            ro_loads++;
                            continue;
                        }
                        if (!is_pure_speculatable_alu(mod, fn, ti, allow_dia_cmp) ||
                            ((no_cmov || !t0_sole) && ti->op == PIR_OP_MUL)) ok = false;
                    }
                    for (uint32_t j = 0u; j < nf && ok; ++j) {
                        const PirInst *fi = &fn->insts.data[fb->insts.data[j]];
                        if (pir_inst_is_dbg(fi)) continue;
                        if (t1_sole && !no_cmov && ro_loads == 0u &&
                            tb_real <= 6u && fb_real <= 6u &&
                            is_safe_rodata_table_load(mod, fn, target, fi)) {
                            ro_loads++;
                            continue;
                        }
                        if (!is_pure_speculatable_alu(mod, fn, fi, allow_dia_cmp) ||
                            ((no_cmov || !t1_sole) && fi->op == PIR_OP_MUL)) ok = false;
                    }
                    if (ok) {
                        PirOperand rv_t    = tjmp->operands[0];
                        PirOperand rv_f    = fjmp->operands[0];
                        PirOperand cond_op = term->operands[0];
                        uint32_t sline     = term->src_line;
                        uint32_t sloc      = term->loc_idx;
                        PirType rty        = fn->ret_type;
                        fn->blocks.data[b].insts.len--;
                        if (t0_sole) {
                            hoist_spec_range(fn, b, t0, 0u, nt, UINT32_MAX);
                            fn->blocks.data[t0].insts.len = 0u;
                        } else {
                            PirValueId orig_r[6], clone_r[6];
                            uint32_t nc = 0u;
                            clone_spec_range(mod, fn, b, t0, 0u, nt, orig_r, clone_r, &nc, 6u);
                            rv_t = remap_small_op(rv_t, orig_r, clone_r, nc);
                        }
                        if (t1_sole) {
                            hoist_spec_range(fn, b, t1, 0u, nf, UINT32_MAX);
                            fn->blocks.data[t1].insts.len = 0u;
                        } else {
                            PirValueId orig_r[6], clone_r[6];
                            uint32_t nc = 0u;
                            clone_spec_range(mod, fn, b, t1, 0u, nf, orig_r, clone_r, &nc, 6u);
                            rv_f = remap_small_op(rv_f, orig_r, clone_r, nc);
                        }
                        PirOperand rval = rv_t;
                        if (!pir_operand_eq_exact(rv_t, rv_f)) {
                            PirValueId sv = pir_emit_select(mod, fn, b, rty, cond_op, rv_t, rv_f,
                                                            "ifcr", sline, sloc);
                            rval = pir_op_val(sv, rty);
                        }
                        PirInst nret = pir_make_inst(PIR_OP_RET, rty, sline, sloc);
                        nret.operand_count = 1u;
                        nret.operands = pir_alloc_ops(mod, 1u);
                        nret.operands[0] = rval;
                        pir_fn_append_inst(fn, &fn->blocks.data[b].insts, nret);
                        ret = true;
                        goto cleanup_ifc;
                    }
                }
            }
            if (t0_sole && t1_sole) {
                bool defer_mem_dia = false;
                if (has_backedge && tb->insts.len >= 2u && fb->insts.len >= 2u) {
                    const PirInst *tj_m = &fn->insts.data[tb->insts.data[tb->insts.len - 1u]];
                    const PirInst *fj_m = &fn->insts.data[fb->insts.data[fb->insts.len - 1u]];
                    if (tj_m->op == PIR_OP_JMP && fj_m->op == PIR_OP_JMP &&
                        tj_m->targets[0].target == fj_m->targets[0].target &&
                        tj_m->targets[0].target != b && tj_m->targets[0].target != 0u) {
                        defer_mem_dia = ifc_diamond_is_unswitchable_in_loop(
                            mod, fn, target, cfg, &ifc_dom, &ifc_li, &ifc_loops_built,
                            b, tj_m->targets[0].target, term->operands[0]);
                    }
                }
                if (!defer_mem_dia) {
                    if (try_sink_diamond_load(mod, fn, cfg, b, t0, t1)) {
                        ret = true;
                        goto cleanup_ifc;
                    }
                    if (try_if_convert_diamond_store(mod, fn, b, t0, t1, no_cmov)) {
                        ret = true;
                        goto cleanup_ifc;
                    }
                }
            }
        }
    }
cleanup_ifc:
    if (ifc_loops_built) {
        pir_loops_destroy(&ifc_li);
        pir_dom_destroy(&ifc_dom);
    }
    return ret;
}

static bool match_self_call_inst(const PirFunction *fn, const PirInst *ins) {
    return ins->op == PIR_OP_CALL &&
           ins->sig_id == PIR_INVALID_ID &&
           ins->unwind_lpad_id == 0u &&
           ins->operand_count == 1u + fn->param_count &&
           ins->operands[0].kind == PIR_OPER_SYM &&
           ins->operands[0].u.sym.name != NULL &&
           strcmp(ins->operands[0].u.sym.name, fn->name) == 0 &&
           ins->results[1] == PIR_INVALID_ID;
}

static bool match_acc_tail_block(const PirFunction *fn, const PirBlock *blk,
                                 const uint32_t *use_counts, uint32_t uc_nvals,
                                 PirOpcode *out_op, PirOperand *out_other,
                                 uint32_t *out_call_pos) {
    if (blk->insts.len < 3u) return false;
    if (fn->ret_type.kind != PIR_TYPE_SCALAR || !pir_scalar_is_int(fn->ret_type.u.scalar) ||
        fn->ret_type.u.scalar == PIR_SCALAR_I128) {
        return false;
    }
    uint32_t term_pos = blk->insts.len - 1u;
    uint32_t comb_pos = pir_block_prev_non_dbg(fn, blk, term_pos);
    if (comb_pos == UINT32_MAX) return false;
    uint32_t call_pos = pir_block_prev_non_dbg(fn, blk, comb_pos);
    if (call_pos == UINT32_MAX) return false;
    const PirInst *term = &fn->insts.data[blk->insts.data[term_pos]];
    const PirInst *comb = &fn->insts.data[blk->insts.data[comb_pos]];
    const PirInst *call = &fn->insts.data[blk->insts.data[call_pos]];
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
    if (cr >= uc_nvals || use_counts[cr] != 1u) return false;
    if (comb->results[0] >= uc_nvals || use_counts[comb->results[0]] != 1u) return false;
    if (out_op)       *out_op       = comb->op;
    if (out_other)    *out_other    = op0_is_c ? comb->operands[1] : comb->operands[0];
    if (out_call_pos) *out_call_pos = call_pos;
    return true;
}

static bool match_direct_tail_block(const PirFunction *fn, const PirBlock *blk,
                                    const uint32_t *use_counts, uint32_t uc_nvals,
                                    uint32_t *out_call_pos) {
    if (blk->insts.len < 2u) return false;
    uint32_t term_pos = blk->insts.len - 1u;
    uint32_t call_pos = pir_block_prev_non_dbg(fn, blk, term_pos);
    if (call_pos == UINT32_MAX) return false;
    const PirInst *term = &fn->insts.data[blk->insts.data[term_pos]];
    const PirInst *call = &fn->insts.data[blk->insts.data[call_pos]];
    if (!match_self_call_inst(fn, call)) return false;

    if (term->op == PIR_OP_RET) {
        bool void_ret = (term->operand_count == 0u && call->results[0] == PIR_INVALID_ID);
        bool val_ret  = (term->operand_count == 1u &&
                         term->operands[0].kind == PIR_OPER_VAL &&
                         term->operands[0].u.val == call->results[0]);
        if (void_ret || val_ret) {
            if (out_call_pos) *out_call_pos = call_pos;
            return true;
        }
        return false;
    }
    if (term->op == PIR_OP_JMP) {
        PirBlockId dst = term->targets[0].target;
        if (dst >= fn->blocks.len) return false;
        const PirBlock *rblk = &fn->blocks.data[dst];
        if (rblk->insts.len == 0u || pir_block_non_dbg_count(fn, rblk) != 1u) return false;
        const PirInst *rterm = &fn->insts.data[rblk->insts.data[rblk->insts.len - 1u]];
        if (rterm->op != PIR_OP_RET) return false;
        bool ok = false;
        if (call->results[0] == PIR_INVALID_ID) {
            ok = (rblk->params.len == 0u && term->targets[0].arg_count == 0u &&
                  rterm->operand_count == 0u);
        } else {
            ok = (rblk->params.len == 1u && term->targets[0].arg_count == 1u &&
                  term->targets[0].args[0].kind == PIR_OPER_VAL &&
                  term->targets[0].args[0].u.val == call->results[0] &&
                  rterm->operand_count == 1u &&
                  rterm->operands[0].kind == PIR_OPER_VAL &&
                  rterm->operands[0].u.val == rblk->params.data[0] &&
                  call->results[0] < uc_nvals && use_counts[call->results[0]] == 1u);
        }
        if (ok && out_call_pos) *out_call_pos = call_pos;
        return ok;
    }
    return false;
}

static bool eliminate_self_tail_calls(PirModule *mod, PirFunction *fn) {
    if (!fn->is_defined || fn->blocks.len == 0u || fn->is_variadic ||
        fn->linkage == PIR_LINK_WEAK ||
        fn->cabi_ret.kind != PIR_CABI_RET_NONE || pir_fn_ret_count(fn) > 1u ||
        !fn->name || fn->param_count > 6u) {
        return false;
    }
    for (uint32_t k = 0u; k < fn->param_count; ++k) {
        if (fn->params[k].abi_byval_size > 0u) return false;
    }
    bool has_self_call = false;
    for (uint32_t b = 0u; b < fn->blocks.len && !has_self_call; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (match_self_call_inst(fn, &fn->insts.data[blk->insts.data[j]])) {
                has_self_call = true;
                break;
            }
        }
    }
    if (!has_self_call) return false;
    /* Only safe when the function has no stack allocas / setjmp that could alias across iterations. */
    uint32_t uc_nvals = fn->values.len;
    uint32_t *use_counts = pir_fn_build_use_counts(fn);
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
                free(use_counts);
                return false;
            }
            if (pir_call_is_returns_twice(mod, ins)) {
                free(use_counts);
                return false;
            }
            if (ins->op == PIR_OP_TAILCALL || ins->op == PIR_OP_TAILCALL_INDIRECT) {
                acc_conflict = true;
            }
        }
        if (match_direct_tail_block(fn, blk, use_counts, uc_nvals, NULL)) {
            has_direct_tail = true;
        }
        PirOpcode bop = PIR_OP_ADD;
        if (match_acc_tail_block(fn, blk, use_counts, uc_nvals, &bop, NULL, NULL)) {
            if (!acc_op_set) { acc_op = bop; acc_op_set = true; }
            else if (acc_op != bop) { acc_conflict = true; }
            has_acc_tail = true;
        }
    }
    if (acc_conflict) has_acc_tail = false;
    if (!has_direct_tail && !has_acc_tail) {
        free(use_counts);
        return false;
    }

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
    uint8_t    *bkind     = (uint8_t *)calloc(nblks, sizeof(uint8_t));
    uint32_t   *bcall_pos = (uint32_t *)calloc(nblks, sizeof(uint32_t));
    PirOperand *acc_other = (PirOperand *)calloc(nblks, sizeof(PirOperand));
    if (!bkind || !bcall_pos || !acc_other) abort();

    for (uint32_t b = 1u; b < nblks; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        PirOpcode bop = PIR_OP_ADD;
        PirOperand oop;
        memset(&oop, 0, sizeof(oop));
        uint32_t cpos = 0u;
        if (use_acc && match_acc_tail_block(fn, blk, use_counts, uc_nvals, &bop, &oop, &cpos) && bop == acc_op) {
            bkind[b]     = 1u;
            bcall_pos[b] = cpos;
            acc_other[b] = oop;
        } else if (match_direct_tail_block(fn, blk, use_counts, uc_nvals, &cpos)) {
            bkind[b]     = 2u;
            bcall_pos[b] = cpos;
        } else if (use_acc) {
            const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            if (term->op == PIR_OP_RET && term->operand_count == 1u) {
                bkind[b] = 3u;
            }
        }
    }
    free(use_counts);

    /* Rewrite direct self-tail calls, accumulator self-tail calls, and base-case returns. */
    for (uint32_t b = 1u; b < nblks; ++b) {
        PirBlock *blk = &fn->blocks.data[b];
        if (bkind[b] == 1u) {
            /* Case 1: Accumulator self-tail call (`call; add/mul; ret`) */
            PirInstId cid = blk->insts.data[bcall_pos[b]];
            PirInst call_copy = fn->insts.data[cid];

            PirValueId nacc = pir_fn_new_val(mod, fn, "tco_a", fn->ret_type, b, PIR_INVALID_ID, 0u);
            PirInst ains = pir_make_inst(acc_op, fn->ret_type, call_copy.src_line, call_copy.loc_idx);
            ains.flags         = PIR_FLAG_NONE;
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

            blk->insts.len = bcall_pos[b];
            pir_fn_append_inst(fn, &fn->blocks.data[b].insts, ains);
            pir_fn_append_inst(fn, &fn->blocks.data[b].insts, jmp);
        } else if (bkind[b] == 2u) {
            /* Case 2: Direct self-tail call (`call; ret` or `call; jmp .ret_blk`) */
            PirInstId cid = blk->insts.data[bcall_pos[b]];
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
            blk->insts.len = bcall_pos[b];
            pir_fn_append_inst(fn, &fn->blocks.data[b].insts, jmp);
        } else if (bkind[b] == 3u) {
            /* Case 3: Base-case `ret %v` when using accumulator -> combine `%v` with `%tco_acc`! */
            PirInstId tid = blk->insts.data[blk->insts.len - 1u];
            PirInst term_copy = fn->insts.data[tid];
            PirValueId fin = pir_fn_new_val(mod, fn, "tco_r", fn->ret_type, b, PIR_INVALID_ID, 0u);
            PirInst comb = pir_make_inst(acc_op, fn->ret_type, term_copy.src_line, term_copy.loc_idx);
            comb.flags         = PIR_FLAG_NONE;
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
    free(bcall_pos);
    free(bkind);
    free(new_params);
    pir_fn_sanitize_dbg_refs(fn);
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
            if (ins->op == PIR_OP_TRAP_IF && ins->operand_count == 1u) {
                uint64_t cv = 0u;
                if (pir_op_const_int(fn, ins->operands[0], &cv)) {
                    cv &= 0xFFu;
                    if (cv == 0u) {
                        changed = true;
                        continue; /* trap_if 0 -> no-op */
                    }
                    uint32_t ln = ins->src_line, lc = ins->loc_idx;
                    blk->insts.len = out_n;
                    PirInst tr = pir_make_inst(PIR_OP_TRAP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
                    pir_fn_append_inst(fn, &blk->insts, tr);
                    changed = true;
                    goto next_blk;
                }
            }
            blk->insts.data[out_n++] = iid;
            if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT) &&
                j + 1u < blk->insts.len) {
                uint32_t cattrs = 0u;
                if (ins->sig_id < mod->sigs.len) {
                    cattrs = mod->sigs.data[ins->sig_id].attrs;
                } else if (ins->op == PIR_OP_CALL && ins->operand_count >= 1u &&
                           ins->operands[0].kind == PIR_OPER_SYM) {
                    uint32_t fi = pir_mod_find_func(mod, &ins->operands[0]);
                    if (fi != PIR_INVALID_ID) {
                        cattrs = mod->funcs.data[fi].attrs;
                    }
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

static bool scfg_lookup_const_kval(const PirFunction *fn, PirOperand op,
                                   const PirValueId *kvals, const uint64_t *kval_u,
                                   const uint32_t *kval_bits, uint32_t nk,
                                   uint64_t *out_val, uint32_t *out_bits) {
    if (op.kind == PIR_OPER_VAL) {
        for (uint32_t i = 0u; i < nk; ++i) {
            if (kvals[i] == op.u.val) {
                *out_val  = kval_u[i];
                *out_bits = kval_bits[i];
                return true;
            }
        }
    }
    uint64_t c = 0u;
    if (pir_op_const_int(fn, op, &c)) {
        uint32_t b = pir_scalar_int_bits(op.type);
        if (b == 0u && op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
            b = pir_scalar_int_bits(fn->values.data[op.u.val].type);
        }
        *out_val  = c;
        *out_bits = b;
        return true;
    }
    return false;
}

/* Evaluate a small merge block (<= 12 non-terminator insts) ending in BR or SWITCH when
 * block parameter `param_idx` is known to be constant `pval`. Outputs the resolved target
 * index `out_ti` for `pir_inst_target(mterm, out_ti)`. */
static bool eval_const_term_target(const PirFunction *fn, PirBlockId m, uint32_t param_idx,
                                   uint64_t pval, uint8_t ptr_bytes, uint32_t *out_ti) {
    const PirBlock *mb = &fn->blocks.data[m];
    uint32_t mb_real = pir_block_non_dbg_count(fn, mb);
    if (param_idx >= mb->params.len || mb->insts.len == 0u || mb_real == 0u || mb_real > 13u) {
        return false;
    }
    const PirInst *mterm = &fn->insts.data[mb->insts.data[mb->insts.len - 1u]];
    if (mterm->op != PIR_OP_BR && mterm->op != PIR_OP_SWITCH) return false;
    if (mterm->operand_count < 1u || mterm->operands[0].kind != PIR_OPER_VAL) return false;

    PirValueId p_v  = mb->params.data[param_idx];
    PirType    p_ty = fn->values.data[p_v].type;
    if (p_ty.kind != PIR_TYPE_SCALAR || !pir_scalar_is_int(p_ty.u.scalar)) return false;
    uint32_t p_bits = pir_scalar_bits(p_ty.u.scalar, ptr_bytes);
    if (p_bits == 0u || p_bits > 64u) return false;

    PirValueId kvals[16];
    uint64_t   kval_u[16];
    uint32_t   kval_bits[16];
    uint32_t   nk = 0u;
    kvals[nk]     = p_v;
    kval_u[nk]    = pval & pir_mask_bits(p_bits);
    kval_bits[nk] = p_bits;
    nk++;

    const uint32_t trap_mask = PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U;
    for (uint32_t j = 0u; j + 1u < mb->insts.len && nk < 16u; ++j) {
        const PirInst *ins = &fn->insts.data[mb->insts.data[j]];
        if (pir_inst_is_dbg(ins)) continue;
        if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) continue;
        if ((ins->flags & trap_mask) != 0u) continue;
        if (ins->ty.kind != PIR_TYPE_SCALAR || !pir_scalar_is_int(ins->ty.u.scalar)) continue;
        uint32_t ibits = pir_scalar_bits(ins->ty.u.scalar, ptr_bytes);
        if (ibits == 0u || ibits > 64u) continue;
        uint64_t imask = pir_mask_bits(ibits);

        if (ins->op == PIR_OP_CONST && ins->operand_count == 1u) {
            uint64_t cv = 0u;
            if (pir_op_const_int(fn, ins->operands[0], &cv)) {
                kvals[nk]     = ins->results[0];
                kval_u[nk]    = cv & imask;
                kval_bits[nk] = ibits;
                nk++;
            }
        } else if (ins->op == PIR_OP_COPY && ins->operand_count == 1u) {
            uint64_t sv = 0u;
            uint32_t sb = 0u;
            if (scfg_lookup_const_kval(fn, ins->operands[0], kvals, kval_u, kval_bits, nk, &sv, &sb)) {
                kvals[nk]     = ins->results[0];
                kval_u[nk]    = sv & imask;
                kval_bits[nk] = ibits;
                nk++;
            }
        } else if ((ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT || ins->op == PIR_OP_TRUNC) &&
                   ins->operand_count == 1u) {
            uint64_t sv = 0u;
            uint32_t sb = 0u;
            if (scfg_lookup_const_kval(fn, ins->operands[0], kvals, kval_u, kval_bits, nk, &sv, &sb) &&
                sb > 0u && sb <= 64u) {
                uint64_t rv;
                if (ins->op == PIR_OP_SEXT) {
                    rv = (uint64_t)pir_sext_bits(sv, sb) & imask;
                } else {
                    rv = sv & pir_mask_bits(sb) & imask;
                }
                kvals[nk]     = ins->results[0];
                kval_u[nk]    = rv;
                kval_bits[nk] = ibits;
                nk++;
            }
        } else if (ins->op >= PIR_OP_CMP_EQ && ins->op <= PIR_OP_CMP_GE_U &&
                   ins->operand_count == 2u) {
            uint64_t av = 0u, bv = 0u;
            uint32_t ab = 0u, bb = 0u;
            if (scfg_lookup_const_kval(fn, ins->operands[0], kvals, kval_u, kval_bits, nk, &av, &ab) &&
                scfg_lookup_const_kval(fn, ins->operands[1], kvals, kval_u, kval_bits, nk, &bv, &bb)) {
                uint64_t ua = av & imask;
                uint64_t ub = bv & imask;
                int64_t  sa = pir_sext_bits(ua, ibits);
                int64_t  sb = pir_sext_bits(ub, ibits);
                bool res = false;
                if      (ins->op == PIR_OP_CMP_EQ)   res = (ua == ub);
                else if (ins->op == PIR_OP_CMP_NE)   res = (ua != ub);
                else if (ins->op == PIR_OP_CMP_LT_S) res = (sa <  sb);
                else if (ins->op == PIR_OP_CMP_LE_S) res = (sa <= sb);
                else if (ins->op == PIR_OP_CMP_GT_S) res = (sa >  sb);
                else if (ins->op == PIR_OP_CMP_GE_S) res = (sa >= sb);
                else if (ins->op == PIR_OP_CMP_LT_U) res = (ua <  ub);
                else if (ins->op == PIR_OP_CMP_LE_U) res = (ua <= ub);
                else if (ins->op == PIR_OP_CMP_GT_U) res = (ua >  ub);
                else if (ins->op == PIR_OP_CMP_GE_U) res = (ua >= ub);
                kvals[nk]     = ins->results[0];
                kval_u[nk]    = res ? 1u : 0u;
                kval_bits[nk] = 8u;
                nk++;
            }
        } else if ((ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB ||
                    ins->op == PIR_OP_AND || ins->op == PIR_OP_OR  || ins->op == PIR_OP_XOR) &&
                   ins->operand_count == 2u) {
            uint64_t av = 0u, bv = 0u;
            uint32_t ab = 0u, bb = 0u;
            if (scfg_lookup_const_kval(fn, ins->operands[0], kvals, kval_u, kval_bits, nk, &av, &ab) &&
                scfg_lookup_const_kval(fn, ins->operands[1], kvals, kval_u, kval_bits, nk, &bv, &bb)) {
                uint64_t ua = av & imask;
                uint64_t ub = bv & imask;
                uint64_t rv = 0u;
                if      (ins->op == PIR_OP_ADD) rv = (ua + ub) & imask;
                else if (ins->op == PIR_OP_SUB) rv = (ua - ub) & imask;
                else if (ins->op == PIR_OP_AND) rv = (ua & ub) & imask;
                else if (ins->op == PIR_OP_OR)  rv = (ua | ub) & imask;
                else if (ins->op == PIR_OP_XOR) rv = (ua ^ ub) & imask;
                kvals[nk]     = ins->results[0];
                kval_u[nk]    = rv;
                kval_bits[nk] = ibits;
                nk++;
            }
        }
    }

    PirValueId cond_v = mterm->operands[0].u.val;
    for (uint32_t i = 0u; i < nk; ++i) {
        if (kvals[i] != cond_v) continue;
        if (mterm->op == PIR_OP_BR) {
            *out_ti = ((kval_u[i] & 0xFFu) != 0u) ? 0u : 1u;
            return true;
        }
        uint32_t sbits = pir_type_bits(mterm->ty, ptr_bytes);
        if (sbits == 0u || sbits > 64u) return false;
        uint64_t mv_lo = 0u, mv_hi = 0u;
        switch_norm_u128(kval_u[i] & pir_mask_bits(sbits), 0u, false, sbits, &mv_lo, &mv_hi);
        for (uint32_t c = 0u; c < mterm->switch_case_count; ++c) {
            if (switch_case_matches(&mterm->switch_cases[c], mv_lo, mv_hi, sbits)) {
                *out_ti = c + 1u;
                return true;
            }
        }
        *out_ti = 0u; /* default target */
        return true;
    }
    return false;
}

static uint32_t scfg_count_uses_in_block(const PirFunction *fn, const PirBlock *blk, PirValueId v) {
    uint32_t cnt = 0u;
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (pir_inst_is_dbg(ins)) continue;
        for (uint32_t k = 0u; k < ins->operand_count; ++k) {
            if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val == v) cnt++;
        }
        uint32_t nt = pir_inst_target_count(ins);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
            for (uint32_t a = 0u; a < bt->arg_count; ++a) {
                if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val == v) cnt++;
            }
        }
    }
    return cnt;
}

static void replace_val_in_block(PirFunction *fn, PirBlockId bid, PirValueId old_v, PirValueId new_v);

static bool scfg_inst_safe_to_clone_for_thread(const PirInst *ins) {
    if (pir_inst_is_dbg(ins)) return true;
    if (ins->results[1] != PIR_INVALID_ID) return false;
    if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) return false;
    if (ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_ALLOCA_DYN ||
        ins->op == PIR_OP_STACKSAVE || ins->op == PIR_OP_STACKRESTORE ||
        ins->op == PIR_OP_VA_START || ins->op == PIR_OP_DBG_DECLARE ||
        ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT ||
        ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT ||
        ins->op == PIR_OP_TAILCALL || ins->op == PIR_OP_TAILCALL_INDIRECT ||
        ins->op == PIR_OP_FENCE ||
        (ins->op >= PIR_OP_ATOMIC_LOAD && ins->op <= PIR_OP_ATOMIC_CMPXCHG)) {
        return false;
    }
    return true;
}

/* Jump-thread constant arguments into 1..8-param merge blocks (both BR on cmp(param, const)
 * and SWITCH on param, up to <= 12 non-terminator insts). Handles direct bypass for pure
 * comparison/switch blocks (e.g. &&/|| merges, luaV_fastget, libyaml width==1 switch) as
 * well as bounded block cloning when a small merge block has live body insts before the
 * constant-resolved branch/switch. */
static bool thread_const_param_branches(PirModule *mod, PirFunction *fn,
                                        const PirTargetSpec *target, const PirCfg *cfg) {
    enum { MAX_TCPB_PARAMS = 12u };
    bool changed = false;
    PirDom dom;
    bool dom_built = false;
    uint32_t *use_counts = NULL;
    uint32_t uc_nvals = fn->values.len;
    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;

    for (uint32_t m = 1u; m < fn->blocks.len; ++m) {
        if (!cfg->reachable[m]) continue;
        const PirBlock *mb = &fn->blocks.data[m];
        uint32_t nparams = mb->params.len;
        uint32_t mb_real = pir_block_non_dbg_count(fn, mb);
        if (nparams == 0u || nparams > MAX_TCPB_PARAMS || mb->insts.len == 0u ||
            mb_real == 0u || mb_real > 13u) {
            continue;
        }
        PirInstId mterm_id = mb->insts.data[mb->insts.len - 1u];
        const PirInst *mterm = &fn->insts.data[mterm_id];
        if (mterm->op != PIR_OP_BR && mterm->op != PIR_OP_SWITCH) continue;
        uint32_t m_nt = pir_inst_target_count(mterm);
        if (m_nt < 2u || m_nt > 32u) continue;
        if (mterm->op == PIR_OP_BR &&
            (mterm->targets[0].target == m || mterm->targets[1].target == m ||
             mterm->targets[0].target == mterm->targets[1].target)) {
            continue;
        }

        uint32_t k_cond = UINT32_MAX;
        for (uint32_t pk = 0u; pk < nparams; ++pk) {
            uint32_t dummy_ti = 0u;
            if (eval_const_term_target(fn, m, pk, 0u, ptr_bytes, &dummy_ti)) {
                k_cond = pk;
                break;
            }
        }
        if (k_cond == UINT32_MAX) continue;

        /* Quick check: ensure at least one predecessor edge passes a constant k_cond
         * resolving to a non-self target. */
        bool want_ti[32];
        memset(want_ti, 0, sizeof(want_ti));
        bool any_want = false;
        for (uint32_t pi = 0u; pi < cfg->preds[m].len; ++pi) {
            PirBlockId pb = cfg->preds[m].data[pi];
            if (pb == m || !cfg->reachable[pb]) continue;
            const PirBlock *pblk = &fn->blocks.data[pb];
            if (pblk->insts.len == 0u) continue;
            const PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
            if (pterm->op != PIR_OP_JMP && pterm->op != PIR_OP_BR && pterm->op != PIR_OP_SWITCH) {
                continue;
            }
            uint32_t ntg = pir_inst_target_count(pterm);
            for (uint32_t t = 0u; t < ntg; ++t) {
                const PirBranchTarget *bt = pir_inst_target_const(pterm, t);
                if (bt->target != m || bt->arg_count != nparams) continue;
                uint64_t cv = 0u;
                uint32_t rti = 0u;
                if (pir_op_const_int(fn, bt->args[k_cond], &cv) &&
                    eval_const_term_target(fn, m, k_cond, cv, ptr_bytes, &rti) &&
                    rti < m_nt) {
                    PirBlockId dt = pir_inst_target_const(mterm, rti)->target;
                    if (dt != m && dt != 0u) {
                        want_ti[rti] = true;
                        any_want = true;
                    }
                }
            }
        }
        if (!any_want) continue;

        /* Never thread past a loop header into the loop body (that would create a
         * multi-entry irreducible loop). However, threading a constant edge directly
         * to a loop EXIT (a target outside m's natural loop) cannot create any cycle
         * or secondary loop entry, cleanly folding `jmp hdr(done_flag)` -> exit. */
        if (!dom_built) {
            pir_dom_build(&dom, cfg);
            dom_built = true;
        }
        bool m_is_loop_hdr = false;
        for (uint32_t pi = 0u; pi < cfg->preds[m].len; ++pi) {
            PirBlockId pb = cfg->preds[m].data[pi];
            if (cfg->reachable[pb] && pir_dom_dominates(&dom, m, pb)) {
                m_is_loop_hdr = true;
                break;
            }
        }
        if (m_is_loop_hdr) {
            uint32_t nblks = fn->blocks.len;
            uint8_t *in_m_loop = (uint8_t *)calloc(nblks, sizeof(uint8_t));
            PirBlockId *lstack = (PirBlockId *)malloc(nblks * sizeof(PirBlockId));
            if (!in_m_loop || !lstack) abort();
            in_m_loop[m] = 1u;
            uint32_t sp = 0u;
            for (uint32_t pi = 0u; pi < cfg->preds[m].len; ++pi) {
                PirBlockId pb = cfg->preds[m].data[pi];
                if (pb < nblks && cfg->reachable[pb] && pir_dom_dominates(&dom, m, pb) &&
                    !in_m_loop[pb]) {
                    in_m_loop[pb] = 1u;
                    lstack[sp++] = pb;
                }
            }
            while (sp > 0u) {
                PirBlockId cur = lstack[--sp];
                for (uint32_t pi = 0u; pi < cfg->preds[cur].len; ++pi) {
                    PirBlockId pp = cfg->preds[cur].data[pi];
                    if (pp < nblks && cfg->reachable[pp] && !in_m_loop[pp]) {
                        in_m_loop[pp] = 1u;
                        lstack[sp++] = pp;
                    }
                }
            }
            bool any_exit_want = false;
            for (uint32_t ti = 0u; ti < m_nt; ++ti) {
                if (!want_ti[ti]) continue;
                PirBlockId dt = pir_inst_target_const(mterm, ti)->target;
                if (dt < nblks && in_m_loop[dt]) {
                    want_ti[ti] = false;
                } else {
                    any_exit_want = true;
                }
            }
            free(lstack);
            free(in_m_loop);
            if (!any_exit_want) continue;
        }

        /* Collect non-terminator instruction results in m and determine whether m can be
         * bypassed directly (all_pure_bypass) or cloned into a threaded stub (cloneable). */
        PirValueId mres[16];
        uint32_t nres = 0u;
        bool all_pure_insts = true;
        bool cloneable      = (cfg->preds[m].len >= 2u && mb_real - 1u <= 12u);
        for (uint32_t j = 0u; j + 1u < mb->insts.len; ++j) {
            const PirInst *mi = &fn->insts.data[mb->insts.data[j]];
            if (pir_inst_is_dbg(mi)) continue;
            if (!scfg_inst_safe_to_clone_for_thread(mi)) cloneable = false;
            uint32_t eff = pir_inst_effects(mod, fn, mi);
            if ((eff & PIR_EFF_PURE_HOISTABLE) == 0u ||
                (eff & (PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM |
                        PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER |
                        PIR_EFF_REAL_CALL)) != 0u ||
                mi->results[1] != PIR_INVALID_ID) {
                all_pure_insts = false;
            }
            if (mi->results[0] != PIR_INVALID_ID && nres < 16u) {
                mres[nres++] = mi->results[0];
            }
        }

        if (!use_counts) {
            use_counts = pir_fn_build_use_counts(fn);
        }

        bool res_in_wanted_args = false;
        bool res_ext[16];
        memset(res_ext, 0, sizeof(res_ext));
        bool any_res_ext = false;
        for (uint32_t k = 0u; k < nres; ++k) {
            PirValueId rv = mres[k];
            for (uint32_t ti = 0u; ti < m_nt; ++ti) {
                if (!want_ti[ti]) continue;
                const PirBranchTarget *dt = pir_inst_target_const(mterm, ti);
                if (pir_ops_contain_val(dt->args, dt->arg_count, rv)) {
                    res_in_wanted_args = true;
                }
            }
            if (rv >= uc_nvals || use_counts[rv] != scfg_count_uses_in_block(fn, mb, rv)) {
                res_ext[k] = true;
                any_res_ext = true;
            }
        }

        bool can_bypass = (all_pure_insts && !res_in_wanted_args && !any_res_ext);
        if (!can_bypass && !cloneable) continue;

        /* Collect unique wanted target blocks (for SWITCH, multiple cases can share a target). */
        PirBlockId uniq_dst[32];
        uint32_t   n_uniq = 0u;
        uint32_t   ti_to_uniq[32];
        for (uint32_t ti = 0u; ti < m_nt; ++ti) {
            ti_to_uniq[ti] = UINT32_MAX;
            if (!want_ti[ti]) continue;
            PirBlockId dt = pir_inst_target_const(mterm, ti)->target;
            uint32_t ui = UINT32_MAX;
            for (uint32_t q = 0u; q < n_uniq; ++q) {
                if (uniq_dst[q] == dt) { ui = q; break; }
            }
            if (ui == UINT32_MAX) {
                ui = n_uniq;
                uniq_dst[n_uniq++] = dt;
            }
            ti_to_uniq[ti] = ui;
        }

        bool param_ext[MAX_TCPB_PARAMS];
        memset(param_ext, 0, sizeof(param_ext));
        bool any_param_ext = false;
        for (uint32_t pk = 0u; pk < nparams; ++pk) {
            PirValueId pv = mb->params.data[pk];
            if (pv >= uc_nvals || use_counts[pv] != scfg_count_uses_in_block(fn, mb, pv)) {
                param_ext[pk] = true;
                any_param_ext = true;
            }
        }

        /* Also collect any non-wanted sole-pred target blocks of m so external uses strictly
         * inside an unthreaded branch of m don't block threading a constant branch. */
        PirBlockId all_succ[32];
        bool       all_succ_sole[32];
        uint32_t   n_all_succ = 0u;
        for (uint32_t ti = 0u; ti < m_nt; ++ti) {
            PirBlockId dt = pir_inst_target_const(mterm, ti)->target;
            bool dup = false;
            for (uint32_t q = 0u; q < n_all_succ; ++q) {
                if (all_succ[q] == dt) { dup = true; break; }
            }
            if (!dup && n_all_succ < 32u) {
                all_succ[n_all_succ] = dt;
                all_succ_sole[n_all_succ] = (dt != 0u && dt < cfg->num_blocks &&
                                             cfg->preds[dt].len == 1u &&
                                             cfg->preds[dt].data[0] == m);
                n_all_succ++;
            }
        }

        bool used_param_in_u[32][MAX_TCPB_PARAMS];
        bool used_res_in_u[32][16];
        memset(used_param_in_u, 0, sizeof(used_param_in_u));
        memset(used_res_in_u,   0, sizeof(used_res_in_u));
        bool escaped = false;

        if (any_param_ext || any_res_ext) {
            if (!dom_built) {
                pir_dom_build(&dom, cfg);
                dom_built = true;
            }
            for (uint32_t ob = 0u; ob < fn->blocks.len && !escaped; ++ob) {
                if (!cfg->reachable[ob] || ob == m) continue;
                const PirBlock *oblk = &fn->blocks.data[ob];
                for (uint32_t j = 0u; j < oblk->insts.len && !escaped; ++j) {
                    const PirInst *oins = &fn->insts.data[oblk->insts.data[j]];
                    if (pir_inst_is_dbg(oins)) continue;
                    for (uint32_t pk = 0u; pk < nparams && !escaped; ++pk) {
                        if (!param_ext[pk]) continue;
                        if (pir_inst_uses_val(oins, mb->params.data[pk])) {
                            bool placed = false;
                            for (uint32_t q = 0u; q < n_all_succ; ++q) {
                                if (all_succ_sole[q] && pir_dom_dominates(&dom, all_succ[q], ob)) {
                                    for (uint32_t u = 0u; u < n_uniq; ++u) {
                                        if (uniq_dst[u] == all_succ[q]) {
                                            used_param_in_u[u][pk] = true;
                                        }
                                    }
                                    placed = true;
                                    break;
                                }
                            }
                            if (!placed) escaped = true;
                        }
                    }
                    for (uint32_t rk = 0u; rk < nres && !escaped; ++rk) {
                        if (!res_ext[rk]) continue;
                        if (pir_inst_uses_val(oins, mres[rk])) {
                            bool placed = false;
                            for (uint32_t q = 0u; q < n_all_succ; ++q) {
                                if (all_succ_sole[q] && pir_dom_dominates(&dom, all_succ[q], ob)) {
                                    for (uint32_t u = 0u; u < n_uniq; ++u) {
                                        if (uniq_dst[u] == all_succ[q]) {
                                            used_res_in_u[u][rk] = true;
                                        }
                                    }
                                    placed = true;
                                    break;
                                }
                            }
                            if (!placed) escaped = true;
                        }
                    }
                }
            }
        }
        if (escaped) continue;

        /* Verify promotion budgets for each wanted unique destination block. */
        bool uniq_ok[32];
        uint32_t promo_cnt[32];
        memset(uniq_ok, 0, sizeof(uniq_ok));
        memset(promo_cnt, 0, sizeof(promo_cnt));
        bool any_uniq_ok = false;
        for (uint32_t u = 0u; u < n_uniq; ++u) {
            PirBlockId dst_b = uniq_dst[u];
            uint32_t pc = 0u;
            for (uint32_t pk = 0u; pk < nparams; ++pk) {
                if (used_param_in_u[u][pk]) pc++;
            }
            for (uint32_t rk = 0u; rk < nres; ++rk) {
                if (used_res_in_u[u][rk]) pc++;
            }
            promo_cnt[u] = pc;
            bool dst_sole = (dst_b != 0u && dst_b < cfg->num_blocks &&
                             cfg->preds[dst_b].len == 1u && cfg->preds[dst_b].data[0] == m);
            if (pc == 0u || (dst_sole && fn->blocks.data[dst_b].params.len + pc <= 16u)) {
                uniq_ok[u] = true;
                any_uniq_ok = true;
            }
        }
        if (!any_uniq_ok) continue;

        /* Promote externally-used params and inst results onto sole-pred targets being threaded to. */
        for (uint32_t u = 0u; u < n_uniq; ++u) {
            if (!uniq_ok[u] || promo_cnt[u] == 0u) continue;
            PirBlockId dst_b = uniq_dst[u];
            PirOperand promo_ops[MAX_TCPB_PARAMS + 16u];
            uint32_t np_added = 0u;
            for (uint32_t pk = 0u; pk < nparams; ++pk) {
                if (!used_param_in_u[u][pk]) continue;
                PirValueId pv = fn->blocks.data[m].params.data[pk];
                PirType pty   = fn->values.data[pv].type;
                PirValueId np = pir_fn_new_val(mod, fn, "thp", pty, dst_b, PIR_INVALID_ID,
                                               fn->blocks.data[dst_b].params.len);
                PIR_VEC_PUSH(&fn->blocks.data[dst_b].params, np);
                promo_ops[np_added++] = pir_op_val(pv, pty);
                for (uint32_t ob = 0u; ob < fn->blocks.len; ++ob) {
                    if (cfg->reachable[ob] && pir_dom_dominates(&dom, dst_b, ob)) {
                        replace_val_in_block(fn, ob, pv, np);
                    }
                }
            }
            for (uint32_t rk = 0u; rk < nres; ++rk) {
                if (!used_res_in_u[u][rk]) continue;
                PirValueId rv = mres[rk];
                PirType rty   = fn->values.data[rv].type;
                PirValueId np = pir_fn_new_val(mod, fn, "thr", rty, dst_b, PIR_INVALID_ID,
                                               fn->blocks.data[dst_b].params.len);
                PIR_VEC_PUSH(&fn->blocks.data[dst_b].params, np);
                promo_ops[np_added++] = pir_op_val(rv, rty);
                for (uint32_t ob = 0u; ob < fn->blocks.len; ++ob) {
                    if (cfg->reachable[ob] && pir_dom_dominates(&dom, dst_b, ob)) {
                        replace_val_in_block(fn, ob, rv, np);
                    }
                }
            }
            /* Append promoted args to EVERY edge from mterm targeting dst_b. */
            PirInst *mt_mut = &fn->insts.data[mterm_id];
            for (uint32_t ti = 0u; ti < m_nt; ++ti) {
                PirBranchTarget *dt = pir_inst_target(mt_mut, ti);
                if (dt->target != dst_b) continue;
                uint32_t old_ac = dt->arg_count;
                PirOperand *na = pir_alloc_ops(mod, old_ac + np_added);
                if (old_ac > 0u && dt->args) {
                    memcpy(na, dt->args, (size_t)old_ac * sizeof(PirOperand));
                }
                for (uint32_t k = 0u; k < np_added; ++k) {
                    na[old_ac + k] = promo_ops[k];
                }
                dt->args      = na;
                dt->arg_count = old_ac + np_added;
            }
            if (np_added > 0u) {
                for (uint32_t rk = 0u; rk < nres; ++rk) {
                    if (used_res_in_u[u][rk]) can_bypass = false;
                }
            }
        }
        if (!can_bypass && !cloneable) continue;

        bool m_changed = false;
        uint32_t clones_made = 0u;
        uint32_t orig_nvals = fn->values.len;
        for (uint32_t pi = 0u; pi < cfg->preds[m].len; ++pi) {
            PirBlockId pb = cfg->preds[m].data[pi];
            if (pb == m || !cfg->reachable[pb]) continue;
            const PirBlock *pblk = &fn->blocks.data[pb];
            if (pblk->insts.len == 0u) continue;
            PirInstId pterm_id = pblk->insts.data[pblk->insts.len - 1u];
            PirOpcode pop = fn->insts.data[pterm_id].op;
            if (pop != PIR_OP_JMP && pop != PIR_OP_BR && pop != PIR_OP_SWITCH) continue;
            uint32_t ntg = pir_inst_target_count(&fn->insts.data[pterm_id]);
            for (uint32_t t = 0u; t < ntg; ++t) {
                PirBranchTarget *bt = pir_inst_target(&fn->insts.data[pterm_id], t);
                if (bt->target != m || bt->arg_count != nparams) continue;
                uint64_t cv = 0u;
                uint32_t rti = 0u;
                if (!pir_op_const_int(fn, bt->args[k_cond], &cv)) continue;
                if (!eval_const_term_target(fn, m, k_cond, cv, ptr_bytes, &rti)) continue;
                if (rti >= m_nt || ti_to_uniq[rti] == UINT32_MAX || !uniq_ok[ti_to_uniq[rti]]) {
                    continue;
                }
                if (can_bypass) {
                    const PirBranchTarget *dst = pir_inst_target_const(&fn->insts.data[mterm_id], rti);
                    *bt = subst_branch_target_params(mod, dst, fn->blocks.data[m].params.data,
                                                     nparams, bt->args);
                    m_changed = true;
                    changed = true;
                } else if (clones_made < ((mb_real <= 6u) ? 4u : 2u)) {
                    /* Clone m's small body into a dedicated threaded stub block ending in jmp dst. */
                    PirOperand edge_args[MAX_TCPB_PARAMS];
                    PirValueId m_params[MAX_TCPB_PARAMS];
                    PirType    m_ptypes[MAX_TCPB_PARAMS];
                    for (uint32_t pk = 0u; pk < nparams; ++pk) {
                        edge_args[pk] = bt->args[pk];
                        m_params[pk]  = fn->blocks.data[m].params.data[pk];
                        m_ptypes[pk]  = fn->values.data[m_params[pk]].type;
                    }
                    uint32_t m_body_len = fn->blocks.data[m].insts.len - 1u;
                    PirInstId m_iids[32];
                    if (m_body_len > 32u) continue;
                    for (uint32_t j = 0u; j < m_body_len; ++j) {
                        m_iids[j] = fn->blocks.data[m].insts.data[j];
                    }
                    PirBranchTarget dst_snap = clone_branch_target(
                        mod, *pir_inst_target_const(&fn->insts.data[mterm_id], rti));
                    uint32_t m_line = fn->insts.data[mterm_id].src_line;
                    uint32_t m_loc  = fn->insts.data[mterm_id].loc_idx;

                    PirBlockId th_blk = pir_fn_new_block(mod, fn, "th_c", m_line);
                    PirValueId *vmap = (PirValueId *)malloc(
                        (orig_nvals > 0u ? orig_nvals : 1u) * sizeof(PirValueId));
                    if (!vmap) abort();
                    for (uint32_t v = 0u; v < orig_nvals; ++v) vmap[v] = PIR_INVALID_ID;
                    for (uint32_t pk = 0u; pk < nparams; ++pk) {
                        if (edge_args[pk].kind == PIR_OPER_VAL) {
                            vmap[m_params[pk]] = edge_args[pk].u.val;
                        } else {
                            vmap[m_params[pk]] = pir_emit_materialize_op(
                                mod, fn, th_blk, &fn->blocks.data[th_blk].insts,
                                PIR_INVALID_ID, "th_a", m_ptypes[pk], edge_args[pk],
                                m_line, m_loc);
                        }
                    }
                    for (uint32_t j = 0u; j < m_body_len; ++j) {
                        PirInst orig = fn->insts.data[m_iids[j]];
                        if (pir_inst_is_dbg(&orig)) continue;
                        PirInst ci = pir_clone_inst_remapped(mod, fn, th_blk, &orig,
                                                             vmap, orig_nvals, NULL, 0u, "th");
                        pir_fn_append_inst(fn, &fn->blocks.data[th_blk].insts, ci);
                    }
                    for (uint32_t ai = 0u; ai < dst_snap.arg_count; ++ai) {
                        if (dst_snap.args[ai].kind == PIR_OPER_VAL &&
                            dst_snap.args[ai].u.val < orig_nvals &&
                            vmap[dst_snap.args[ai].u.val] != PIR_INVALID_ID) {
                            dst_snap.args[ai].u.val = vmap[dst_snap.args[ai].u.val];
                        }
                    }
                    free(vmap);

                    PirInst tj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID),
                                               m_line, m_loc);
                    tj.targets[0] = dst_snap;
                    pir_fn_append_inst(fn, &fn->blocks.data[th_blk].insts, tj);

                    PirBranchTarget *bt_mut = pir_inst_target(&fn->insts.data[pterm_id], t);
                    bt_mut->target    = th_blk;
                    bt_mut->args      = NULL;
                    bt_mut->arg_count = 0u;

                    clones_made++;
                    m_changed = true;
                    changed = true;
                }
            }
        }
        if (m_changed) break; /* Rebuild CFG/dom cleanly before threading further blocks. */
    }

    free(use_counts);
    if (dom_built) pir_dom_destroy(&dom);
    return changed;
}

static bool scfg_extract_range_cmp(const PirFunction *fn, const PirInst *cmp, bool invert,
                                   PirValueId *x_out, PirType *ty_out, uint32_t *bits_out,
                                   uint64_t *bound_out, bool *is_lo_out, bool *is_signed_out) {
    if (!cmp || cmp->operand_count != 2u) return false;
    uint32_t bits = pir_scalar_int_bits(cmp->ty);
    if (bits == 0u || bits > 64u) return false;
    PirOpcode op = cmp->op;
    if (op < PIR_OP_CMP_LT_S || op > PIR_OP_CMP_GE_U) return false;

    PirValueId xv = PIR_INVALID_ID;
    uint64_t cv = 0u;
    if (cmp->operands[0].kind == PIR_OPER_VAL && pir_op_const_int(fn, cmp->operands[1], &cv)) {
        xv = cmp->operands[0].u.val;
    } else if (cmp->operands[1].kind == PIR_OPER_VAL && pir_op_const_int(fn, cmp->operands[0], &cv)) {
        xv = cmp->operands[1].u.val;
        if (!pir_cmp_swap(op, &op)) return false;
    } else {
        return false;
    }
    if (invert && !pir_cmp_invert(op, &op)) return false;

    if (!pir_cmp_const_range_bound(op, cv, bits, bound_out, is_lo_out, is_signed_out)) {
        return false;
    }
    *x_out    = xv;
    *ty_out   = cmp->ty;
    *bits_out = bits;
    return true;
}

static bool scfg_op_non_nan_float(const PirFunction *fn, PirOperand op, PirType fty,
                                  PirOperand *out_imm) {
    if (fty.kind != PIR_TYPE_SCALAR ||
        (fty.u.scalar != PIR_SCALAR_F32 && fty.u.scalar != PIR_SCALAR_F64)) {
        return false;
    }
    PirOperand fop = op;
    if (fop.kind == PIR_OPER_VAL) {
        if (fop.u.val >= fn->values.len) return false;
        PirInstId did = fn->values.data[fop.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
        const PirInst *d = &fn->insts.data[did];
        if (d->op != PIR_OP_CONST || d->operand_count != 1u) return false;
        fop = d->operands[0];
    }
    if (fop.kind != PIR_OPER_IMM_FLOAT) return false;
    fop.type = fty;
    if (fty.u.scalar == PIR_SCALAR_F32) {
        uint32_t b32 = (uint32_t)pir_imm_float_bits(&fop);
        if ((b32 & 0x7F800000u) == 0x7F800000u && (b32 & 0x007FFFFFu) != 0u) return false;
    } else {
        uint64_t b64 = pir_imm_float_bits(&fop);
        if ((b64 & UINT64_C(0x7FF0000000000000)) == UINT64_C(0x7FF0000000000000) &&
            (b64 & UINT64_C(0x000FFFFFFFFFFFFF)) != 0u) {
            return false;
        }
    }
    *out_imm = fop;
    return true;
}

static bool scfg_fcmp_is_nan_guard(const PirInst *c1, bool inv1,
                                   PirValueId *x_out, PirType *ty_out) {
    if (!c1 || c1->operand_count != 2u) return false;
    if (c1->ty.kind != PIR_TYPE_SCALAR ||
        (c1->ty.u.scalar != PIR_SCALAR_F32 && c1->ty.u.scalar != PIR_SCALAR_F64)) {
        return false;
    }
    if (c1->operands[0].kind != PIR_OPER_VAL || c1->operands[1].kind != PIR_OPER_VAL ||
        c1->operands[0].u.val != c1->operands[1].u.val) {
        return false;
    }
    bool ok = inv1
        ? (c1->op == PIR_OP_FCMP_UNE || c1->op == PIR_OP_FCMP_ULT || c1->op == PIR_OP_FCMP_UGT)
        : (c1->op == PIR_OP_FCMP_OEQ || c1->op == PIR_OP_FCMP_OLE || c1->op == PIR_OP_FCMP_OGE);
    if (!ok) return false;
    *x_out  = c1->operands[0].u.val;
    *ty_out = c1->ty;
    return true;
}

static bool scfg_fcmp_to_unordered_hit(const PirFunction *fn, const PirInst *c2,
                                       bool to_hit_inv, PirValueId x, PirType fty,
                                       PirOpcode *uop_out, PirOperand *c_out) {
    if (!c2 || c2->operand_count != 2u || !pir_type_eq(c2->ty, fty)) return false;
    if (c2->op != PIR_OP_FCMP_OGT && c2->op != PIR_OP_FCMP_OGE &&
        c2->op != PIR_OP_FCMP_OLT && c2->op != PIR_OP_FCMP_OLE) {
        return false;
    }
    PirOpcode op = c2->op;
    PirOperand fimm;
    if (c2->operands[0].kind == PIR_OPER_VAL && c2->operands[0].u.val == x &&
        scfg_op_non_nan_float(fn, c2->operands[1], fty, &fimm)) {
        /* x op C */
    } else if (c2->operands[1].kind == PIR_OPER_VAL && c2->operands[1].u.val == x &&
               scfg_op_non_nan_float(fn, c2->operands[0], fty, &fimm)) {
        /* C op x -> x swap(op) C */
        if (op == PIR_OP_FCMP_OLT)      op = PIR_OP_FCMP_OGT;
        else if (op == PIR_OP_FCMP_OLE) op = PIR_OP_FCMP_OGE;
        else if (op == PIR_OP_FCMP_OGT) op = PIR_OP_FCMP_OLT;
        else                            op = PIR_OP_FCMP_OLE;
    } else {
        return false;
    }
    if (to_hit_inv) {
        if (op == PIR_OP_FCMP_OLT)      op = PIR_OP_FCMP_UGE;
        else if (op == PIR_OP_FCMP_OLE) op = PIR_OP_FCMP_UGT;
        else if (op == PIR_OP_FCMP_OGT) op = PIR_OP_FCMP_ULE;
        else                            op = PIR_OP_FCMP_ULT;
    } else {
        if (op == PIR_OP_FCMP_OLT)      op = PIR_OP_FCMP_ULT;
        else if (op == PIR_OP_FCMP_OLE) op = PIR_OP_FCMP_ULE;
        else if (op == PIR_OP_FCMP_OGT) op = PIR_OP_FCMP_UGT;
        else                            op = PIR_OP_FCMP_UGE;
    }
    *uop_out = op;
    *c_out   = fimm;
    return true;
}

/* Fold chained two-branch range checks:
 *   B: br c1(x >= lo), M, OTHER
 *   M: %c2 = cmp(x <= hi); br %c2, DEST, OTHER
 * into a single unsigned range check: sub(x, lo) <=_u (hi - lo) in B.
 * Also fuses FP NaN-guard + ordered compare:
 *   B: br (fcmp_une x, x), HIT, M; M: br (fcmp_ogt/oge/olt/ole x, C), HIT, MISS
 *   (and symmetric negated-AND dual) into single fcmp_ugt/uge/ult/ule(x, C). */
static bool fold_range_branch_chains(PirModule *mod, PirFunction *fn, const PirCfg *cfg) {
    bool changed = false;
    uint32_t *use_counts = NULL;
    uint32_t uc_nvals = fn->values.len;
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        PirInstId term_id = blk->insts.data[blk->insts.len - 1u];
        const PirInst *term = &fn->insts.data[term_id];
        if (term->op != PIR_OP_BR || term->operands[0].kind != PIR_OPER_VAL) continue;

        PirValueId c1v = term->operands[0].u.val;
        if (c1v >= fn->values.len) continue;
        PirInstId c1_id = fn->values.data[c1v].def_inst;
        if (c1_id == PIR_INVALID_ID) continue;

        for (uint32_t mid_side = 0u; mid_side < 2u; ++mid_side) {
            PirBlockId m = term->targets[mid_side].target;
            if (m == b || m >= fn->blocks.len || !cfg->reachable[m]) continue;
            if (cfg->preds[m].len != 1u || fn->blocks.data[m].params.len != 0u ||
                term->targets[mid_side].arg_count != 0u) {
                continue;
            }
            const PirBlock *mb = &fn->blocks.data[m];
            uint32_t mb_real = pir_block_non_dbg_count(fn, mb);
            if (mb->insts.len < 2u || mb_real < 2u || mb_real > 6u) continue;
            PirInstId mterm_id = mb->insts.data[mb->insts.len - 1u];
            const PirInst *mterm = &fn->insts.data[mterm_id];
            if (mterm->op != PIR_OP_BR || mterm->operands[0].kind != PIR_OPER_VAL) continue;
            PirValueId c2v = mterm->operands[0].u.val;
            if (c2v >= fn->values.len || fn->values.data[c2v].def_block != m) continue;
            PirInstId c2_id = fn->values.data[c2v].def_inst;
            if (c2_id == PIR_INVALID_ID) continue;
            const PirInst *c2 = &fn->insts.data[c2_id];

            /* Every other non-terminator instruction in m must be pure and unused outside m. */
            if (!use_counts) {
                use_counts = pir_fn_build_use_counts(fn);
                uc_nvals   = fn->values.len;
            }
            bool m_clean = true;
            for (uint32_t j = 0u; j + 1u < mb->insts.len; ++j) {
                PirInstId mid = mb->insts.data[j];
                if (mid == c2_id) continue;
                const PirInst *mi = &fn->insts.data[mid];
                if (pir_inst_is_dbg(mi)) continue;
                uint32_t eff = pir_inst_effects(mod, fn, mi);
                if ((eff & PIR_EFF_PURE_HOISTABLE) == 0u ||
                    (eff & (PIR_EFF_MAY_TRAP | PIR_EFF_MAY_WRITE_MEM |
                            PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL)) != 0u) {
                    m_clean = false;
                    break;
                }
                if (mi->results[0] != PIR_INVALID_ID) {
                    uint32_t u = (mi->results[0] < uc_nvals) ? use_counts[mi->results[0]] : 0u;
                    if (u > 1u || (u == 1u && !pir_inst_uses_val(c2, mi->results[0]))) {
                        m_clean = false;
                        break;
                    }
                }
                if (mi->results[1] != PIR_INVALID_ID &&
                    mi->results[1] < uc_nvals && use_counts[mi->results[1]] != 0u) {
                    m_clean = false;
                    break;
                }
            }
            if (!m_clean) continue;

            const PirBranchTarget *other = &term->targets[1u - mid_side];
            uint32_t same_side = UINT32_MAX;
            if (target_eq(&mterm->targets[0], other))      same_side = 0u;
            else if (target_eq(&mterm->targets[1], other)) same_side = 1u;
            else continue;

            if (c2->results[0] >= uc_nvals || use_counts[c2->results[0]] != 1u) continue;

            PirValueId x0 = PIR_INVALID_ID, x1 = PIR_INVALID_ID;
            PirType t0, t1;
            uint32_t bits0 = 0u, bits1 = 0u;
            uint64_t b0 = 0u, b1 = 0u;
            bool lo0 = false, lo1 = false, s0 = false, s1 = false;
            bool inv1 = (mid_side == 1u);
            bool inv2 = (same_side == 0u);
            if (!scfg_extract_range_cmp(fn, &fn->insts.data[c1_id], inv1,
                                        &x0, &t0, &bits0, &b0, &lo0, &s0) ||
                !scfg_extract_range_cmp(fn, c2, inv2,
                                        &x1, &t1, &bits1, &b1, &lo1, &s1) ||
                x0 != x1 || !pir_type_eq(t0, t1) || s0 != s1 || lo0 == lo1) {
                /* Try FP NaN-guard + ordered-compare fusion into single unordered fcmp. */
                PirValueId fx = PIR_INVALID_ID;
                PirType fty;
                PirOpcode fuop = PIR_OP_UNREACHABLE;
                PirOperand fc_imm;
                if (scfg_fcmp_is_nan_guard(&fn->insts.data[c1_id], inv1, &fx, &fty) &&
                    scfg_fcmp_to_unordered_hit(fn, c2, same_side == 1u, fx, fty, &fuop, &fc_imm)) {
                    uint32_t sline_f = term->src_line, sloc_f = term->loc_idx;
                    uint32_t fflags = fn->insts.data[c1_id].flags & c2->flags;
                    PirBranchTarget dest_f  = clone_branch_target(mod, mterm->targets[1u - same_side]);
                    PirBranchTarget other_f = clone_branch_target(mod, *other);
                    uint32_t ins_f = fn->blocks.data[b].insts.len - 1u;
                    PirType i8_f = pir_type_scalar(PIR_SCALAR_I8);
                    PirValueId fcv = pir_fn_new_val(mod, fn, "fnan", i8_f, b, PIR_INVALID_ID, 0u);
                    PirInst fci = pir_make_inst(fuop, fty, sline_f, sloc_f);
                    fci.flags         = fflags;
                    fci.operand_count = 2u;
                    fci.operands      = pir_alloc_ops(mod, 2u);
                    fci.operands[0]   = pir_op_val(fx, fty);
                    fci.operands[1]   = fc_imm;
                    fci.results[0]    = fcv;
                    pir_block_insert_inst_at(fn, b, ins_f, fci);

                    PirInst *mut_f = &fn->insts.data[term_id];
                    mut_f->operands[0] = pir_op_val(fcv, i8_f);
                    mut_f->targets[0]  = other_f;
                    mut_f->targets[1]  = dest_f;
                    changed = true;
                    break;
                }
                continue;
            }

            uint64_t lo_u = lo0 ? b0 : b1;
            uint64_t hi_u = lo0 ? b1 : b0;
            uint64_t mask = pir_mask_bits(bits0);
            bool ordered = s0 ? (pir_sext_bits(lo_u, bits0) <= pir_sext_bits(hi_u, bits0))
                              : (lo_u <= hi_u);
            uint64_t span = (hi_u - lo_u) & mask;
            if (!ordered || span >= mask) continue;

            uint32_t sline = term->src_line, sloc = term->loc_idx;
            PirBranchTarget dest_copy  = clone_branch_target(mod, mterm->targets[1u - same_side]);
            PirBranchTarget other_copy = clone_branch_target(mod, *other);

            uint32_t insert_pos = fn->blocks.data[b].insts.len - 1u;
            PirOperand cmp_lhs = pir_op_val(x0, t0);
            PirOpcode  cmp_op  = PIR_OP_CMP_LE_U;
            uint64_t   cmp_rhs = span;
            if (span == 0u) {
                cmp_op  = PIR_OP_CMP_EQ;
                cmp_rhs = lo_u;
            } else if (lo_u != 0u) {
                uint64_t neg_lo = (UINT64_C(0) - lo_u) & mask;
                bool use_add = (lo_u > 4095u && neg_lo >= 1u && neg_lo <= 4095u);
                PirValueId dv = pir_fn_new_val(mod, fn, "brng", t0, b, PIR_INVALID_ID, 0u);
                PirInst di = pir_make_inst(use_add ? PIR_OP_ADD : PIR_OP_SUB, t0, sline, sloc);
                di.flags         = PIR_FLAG_NONE;
                di.operand_count = 2u;
                di.operands      = pir_alloc_ops(mod, 2u);
                di.operands[0]   = cmp_lhs;
                di.operands[1]   = pir_op_imm_i(use_add ? neg_lo : lo_u, false, t0);
                di.results[0]    = dv;
                pir_block_insert_inst_at(fn, b, insert_pos++, di);
                cmp_lhs = pir_op_val(dv, t0);
            }
            PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
            PirValueId cv = pir_fn_new_val(mod, fn, "brngc", i8_ty, b, PIR_INVALID_ID, 0u);
            PirInst ci = pir_make_inst(cmp_op, t0, sline, sloc);
            ci.flags         = PIR_FLAG_NONE;
            ci.operand_count = 2u;
            ci.operands      = pir_alloc_ops(mod, 2u);
            ci.operands[0]   = cmp_lhs;
            ci.operands[1]   = pir_op_imm_i(cmp_rhs, false, t0);
            ci.results[0]    = cv;
            pir_block_insert_inst_at(fn, b, insert_pos++, ci);

            PirInst *mut_term = &fn->insts.data[term_id];
            mut_term->operands[0] = pir_op_val(cv, i8_ty);
            mut_term->targets[0]  = dest_copy;
            mut_term->targets[1]  = other_copy;
            changed = true;
            break;
        }
        if (changed) break; /* Rebuild CFG cleanly before further folding. */
    }
    free(use_counts);
    return changed;
}

static bool scfg_extract_eq_cmp(const PirFunction *fn, const PirInst *cmp,
                                PirValueId *x_out, PirType *ty_out, uint32_t *bits_out,
                                uint64_t *val_out, bool *is_ne_out) {
    if (!cmp || cmp->operand_count != 2u) return false;
    if (cmp->op != PIR_OP_CMP_EQ && cmp->op != PIR_OP_CMP_NE) return false;
    uint32_t bits = pir_scalar_int_bits(cmp->ty);
    if (bits != 8u && bits != 16u && bits != 32u && bits != 64u) return false;
    PirValueId xv = PIR_INVALID_ID;
    uint64_t cv = 0u;
    if (cmp->operands[0].kind == PIR_OPER_VAL && pir_op_const_int(fn, cmp->operands[1], &cv)) {
        xv = cmp->operands[0].u.val;
    } else if (cmp->operands[1].kind == PIR_OPER_VAL && pir_op_const_int(fn, cmp->operands[0], &cv)) {
        xv = cmp->operands[1].u.val;
    } else {
        return false;
    }
    *x_out    = xv;
    *ty_out   = cmp->ty;
    *bits_out = bits;
    *val_out  = cv & pir_mask_bits(bits);
    *is_ne_out = (cmp->op == PIR_OP_CMP_NE);
    return true;
}

static bool scfg_bt_uses_any_block(const PirFunction *fn, const PirBranchTarget *bt,
                                   const PirBlockId *blks, uint32_t nblks) {
    for (uint32_t a = 0u; a < bt->arg_count; ++a) {
        if (bt->args[a].kind != PIR_OPER_VAL || bt->args[a].u.val >= fn->values.len) continue;
        PirBlockId db = fn->values.data[bt->args[a].u.val].def_block;
        for (uint32_t i = 0u; i < nblks; ++i) {
            if (db == blks[i]) return true;
        }
    }
    return false;
}

/* Fold chains of >= 3 equality checks on the same integer value targeting the same block
 * (e.g. `x == ' ' || x == '\t' || x == '\r' || x == '\n'` in parsers/lexers) into a single
 * range check + bitmask test (`(uint)(x - base) <= span && ((MASK >> (x - base)) & 1) != 0`).
 * Mask width is parameterized by target pointer width (64b / 32b / 16b). */
static bool fold_eq_chains_to_bitmask(PirModule *mod, PirFunction *fn,
                                      const PirTargetSpec *target, const PirCfg *cfg) {
    uint32_t max_mask_bits = (!target || target->ptr_bytes >= 8u) ? 64u
                           : (target->ptr_bytes >= 4u) ? 32u
                           : (target->ptr_bytes >= 2u) ? 16u : 0u;
    if (max_mask_bits == 0u) return false;

    bool changed = false;
    uint32_t *use_counts = NULL;
    uint32_t uc_nvals = fn->values.len;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        PirInstId term_id = blk->insts.data[blk->insts.len - 1u];
        const PirInst *term = &fn->insts.data[term_id];
        if (term->op != PIR_OP_BR || term->operands[0].kind != PIR_OPER_VAL) continue;

        PirValueId c0v = term->operands[0].u.val;
        if (c0v >= fn->values.len) continue;
        PirInstId c0_id = fn->values.data[c0v].def_inst;
        if (c0_id == PIR_INVALID_ID) continue;

        PirValueId x = PIR_INVALID_ID;
        PirType x_ty;
        uint32_t bits = 0u;
        uint64_t v0 = 0u;
        bool is_ne0 = false;
        if (!scfg_extract_eq_cmp(fn, &fn->insts.data[c0_id], &x, &x_ty, &bits, &v0, &is_ne0)) {
            continue;
        }
        uint32_t hit_side0  = is_ne0 ? 1u : 0u;
        uint32_t miss_side0 = 1u - hit_side0;
        if (term->targets[miss_side0].arg_count != 0u) continue;
        PirBlockId next_b = term->targets[miss_side0].target;
        if (next_b == b || next_b >= fn->blocks.len || !cfg->reachable[next_b]) continue;
        if (cfg->preds[next_b].len != 1u || fn->blocks.data[next_b].params.len != 0u) continue;

        const PirBranchTarget hit_tgt = term->targets[hit_side0];
        uint64_t vals[16];
        uint32_t nvals = 1u;
        vals[0] = v0;
        PirBlockId mid_blks[16];
        uint32_t nmid = 0u;
        PirBranchTarget miss_tgt = term->targets[miss_side0];
        uint64_t mask = pir_mask_bits(bits);

        uint64_t u_min = v0, u_max = v0;
        int64_t  s_min = pir_sext_bits(v0, bits), s_max = s_min;

        if (!use_counts) {
            use_counts = pir_fn_build_use_counts(fn);
            uc_nvals   = fn->values.len;
        }

        PirBlockId cur = next_b;
        while (nvals < 16u && nmid < 15u) {
            if (cur == b || cur >= fn->blocks.len || !cfg->reachable[cur]) break;
            if (cfg->preds[cur].len != 1u || fn->blocks.data[cur].params.len != 0u) break;
            bool dup_blk = false;
            for (uint32_t mi = 0u; mi < nmid; ++mi) {
                if (mid_blks[mi] == cur) { dup_blk = true; break; }
            }
            if (dup_blk) break;

            const PirBlock *cb = &fn->blocks.data[cur];
            uint32_t cb_real = pir_block_non_dbg_count(fn, cb);
            if (cb->insts.len < 2u || cb_real < 2u || cb_real > 6u) break;
            PirInstId cterm_id = cb->insts.data[cb->insts.len - 1u];
            const PirInst *cterm = &fn->insts.data[cterm_id];
            if (cterm->op != PIR_OP_BR || cterm->operands[0].kind != PIR_OPER_VAL) break;
            PirValueId ckv = cterm->operands[0].u.val;
            if (ckv >= fn->values.len || fn->values.data[ckv].def_block != cur) break;
            PirInstId ck_id = fn->values.data[ckv].def_inst;
            if (ck_id == PIR_INVALID_ID) break;
            if (ckv >= uc_nvals || use_counts[ckv] != 1u) break;
            const PirInst *ck = &fn->insts.data[ck_id];

            /* Every other non-terminator inst in cur must be pure and used only by ck. */
            bool clean = true;
            for (uint32_t j = 0u; j + 1u < cb->insts.len; ++j) {
                PirInstId iid = cb->insts.data[j];
                if (iid == ck_id) continue;
                const PirInst *ci = &fn->insts.data[iid];
                if (pir_inst_is_dbg(ci)) continue;
                uint32_t eff = pir_inst_effects(mod, fn, ci);
                if ((eff & PIR_EFF_PURE_HOISTABLE) == 0u ||
                    (eff & (PIR_EFF_MAY_TRAP | PIR_EFF_MAY_WRITE_MEM |
                            PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL)) != 0u) {
                    clean = false; break;
                }
                if (ci->results[0] != PIR_INVALID_ID) {
                    uint32_t u = (ci->results[0] < uc_nvals) ? use_counts[ci->results[0]] : 0u;
                    if (u > 1u || (u == 1u && !pir_inst_uses_val(ck, ci->results[0]))) {
                        clean = false; break;
                    }
                }
                if (ci->results[1] != PIR_INVALID_ID &&
                    ci->results[1] < uc_nvals && use_counts[ci->results[1]] != 0u) {
                    clean = false; break;
                }
            }
            if (!clean) break;

            PirValueId xk = PIR_INVALID_ID;
            PirType tyk;
            uint32_t bitsk = 0u;
            uint64_t vk = 0u;
            bool is_nek = false;
            if (!scfg_extract_eq_cmp(fn, ck, &xk, &tyk, &bitsk, &vk, &is_nek) ||
                xk != x || !pir_type_eq(tyk, x_ty)) {
                break;
            }
            uint32_t cur_hit  = is_nek ? 1u : 0u;
            uint32_t cur_miss = 1u - cur_hit;
            if (!target_eq(&cterm->targets[cur_hit], &hit_tgt)) break;

            /* Check whether adding vk keeps the value set within max_mask_bits. */
            uint64_t nu_min = (vk < u_min) ? vk : u_min;
            uint64_t nu_max = (vk > u_max) ? vk : u_max;
            int64_t  svk    = pir_sext_bits(vk, bits);
            int64_t  ns_min = (svk < s_min) ? svk : s_min;
            int64_t  ns_max = (svk > s_max) ? svk : s_max;
            uint64_t u_span = nu_max - nu_min;
            uint64_t s_span = (uint64_t)ns_max - (uint64_t)ns_min;
            if (u_span >= (uint64_t)max_mask_bits && s_span >= (uint64_t)max_mask_bits) {
                break;
            }

            u_min = nu_min; u_max = nu_max;
            s_min = ns_min; s_max = ns_max;
            vals[nvals++]    = vk;
            mid_blks[nmid++] = cur;
            miss_tgt         = cterm->targets[cur_miss];

            if (miss_tgt.arg_count != 0u) break;
            cur = miss_tgt.target;
        }

        /* Count distinct values in the matched set; require >= 3 distinct values. */
        uint32_t distinct = 0u;
        for (uint32_t i = 0u; i < nvals; ++i) {
            bool seen = false;
            for (uint32_t j = 0u; j < i; ++j) {
                if (vals[j] == vals[i]) { seen = true; break; }
            }
            if (!seen) distinct++;
        }
        if (distinct < 3u || nmid < 2u) continue;
        if (scfg_bt_uses_any_block(fn, &hit_tgt, mid_blks, nmid) ||
            scfg_bt_uses_any_block(fn, &miss_tgt, mid_blks, nmid)) {
            continue;
        }

        /* Choose base and mask width: prefer base = 0 when max_u < mask_bits to elide `sub`. */
        uint64_t u_span = u_max - u_min;
        bool use_signed = (u_span >= (uint64_t)max_mask_bits);
        uint64_t base_u = 0u;
        uint64_t span_u = 0u;
        uint32_t mask_bits = 32u;
        if (!use_signed && u_max < 32u && max_mask_bits >= 32u) {
            base_u    = 0u;
            span_u    = u_max;
            mask_bits = 32u;
        } else if (!use_signed && u_max < 64u && max_mask_bits >= 64u) {
            base_u    = 0u;
            span_u    = u_max;
            mask_bits = 64u;
        } else if (!use_signed && u_max < 16u && max_mask_bits == 16u) {
            base_u    = 0u;
            span_u    = u_max;
            mask_bits = 16u;
        } else if (!use_signed) {
            base_u    = u_min;
            span_u    = u_span;
            mask_bits = (span_u < 16u && max_mask_bits == 16u) ? 16u
                      : (span_u < 32u && max_mask_bits >= 32u) ? 32u : 64u;
        } else {
            base_u    = ((uint64_t)s_min) & mask;
            span_u    = (uint64_t)s_max - (uint64_t)s_min;
            mask_bits = (span_u < 16u && max_mask_bits == 16u) ? 16u
                      : (span_u < 32u && max_mask_bits >= 32u) ? 32u : 64u;
        }
        if (span_u >= (uint64_t)mask_bits || span_u >= mask) continue;

        uint64_t bitmask = 0u;
        for (uint32_t i = 0u; i < nvals; ++i) {
            uint64_t off = (vals[i] - base_u) & mask;
            if (off >= (uint64_t)mask_bits) { bitmask = 0u; break; }
            bitmask |= (UINT64_C(1) << off);
        }
        if (bitmask == 0u) continue;

        uint32_t sline = term->src_line, sloc = term->loc_idx;
        PirBranchTarget hit_copy   = clone_branch_target(mod, hit_tgt);
        PirBranchTarget miss_copy1 = clone_branch_target(mod, miss_tgt);
        PirBranchTarget miss_copy2 = clone_branch_target(mod, miss_tgt);
        PirBlockId mask_bid = pir_fn_new_block(mod, fn, "bmask", sline);

        uint32_t insert_pos = fn->blocks.data[b].insts.len - 1u;
        PirOperand idx_op = pir_op_val(x, x_ty);
        if (base_u != 0u) {
            uint64_t neg_b = (UINT64_C(0) - base_u) & mask;
            bool use_add = (base_u > 4095u && neg_b >= 1u && neg_b <= 4095u);
            PirValueId dv = pir_fn_new_val(mod, fn, "bmidx", x_ty, b, PIR_INVALID_ID, 0u);
            PirInst di = pir_make_inst(use_add ? PIR_OP_ADD : PIR_OP_SUB, x_ty, sline, sloc);
            di.flags         = PIR_FLAG_NONE;
            di.operand_count = 2u;
            di.operands      = pir_alloc_ops(mod, 2u);
            di.operands[0]   = idx_op;
            di.operands[1]   = pir_op_imm_i(use_add ? neg_b : base_u, false, x_ty);
            di.results[0]    = dv;
            pir_block_insert_inst_at(fn, b, insert_pos++, di);
            idx_op = pir_op_val(dv, x_ty);
        }
        PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
        PirValueId rng_c = pir_fn_new_val(mod, fn, "bmrng", i8_ty, b, PIR_INVALID_ID, 0u);
        PirInst ri = pir_make_inst(PIR_OP_CMP_LE_U, x_ty, sline, sloc);
        ri.flags         = PIR_FLAG_NONE;
        ri.operand_count = 2u;
        ri.operands      = pir_alloc_ops(mod, 2u);
        ri.operands[0]   = idx_op;
        ri.operands[1]   = pir_op_imm_i(span_u, false, x_ty);
        ri.results[0]    = rng_c;
        pir_block_insert_inst_at(fn, b, insert_pos++, ri);

        PirInst *mut_term = &fn->insts.data[term_id];
        mut_term->operands[0] = pir_op_val(rng_c, i8_ty);
        mut_term->targets[0].target    = mask_bid;
        mut_term->targets[0].args      = NULL;
        mut_term->targets[0].arg_count = 0u;
        mut_term->targets[1]           = miss_copy1;

        /* Emit bitmask test in mask_bid: ((bitmask >> sh_idx) & 1) != 0. */
        PirType mty = pir_type_scalar((mask_bits == 16u) ? PIR_SCALAR_I16
                                    : (mask_bits == 32u) ? PIR_SCALAR_I32 : PIR_SCALAR_I64);
        PirOperand sh_idx = idx_op;
        if (bits < mask_bits) {
            PirValueId zv = pir_fn_new_val(mod, fn, "bmz", mty, mask_bid, PIR_INVALID_ID, 0u);
            PirInst zi = pir_make_inst(PIR_OP_ZEXT, mty, sline, sloc);
            zi.operand_count = 1u;
            zi.operands      = pir_alloc_ops(mod, 1u);
            zi.operands[0]   = idx_op;
            zi.results[0]    = zv;
            pir_fn_append_inst(fn, &fn->blocks.data[mask_bid].insts, zi);
            sh_idx = pir_op_val(zv, mty);
        } else if (bits > mask_bits) {
            PirValueId tv = pir_fn_new_val(mod, fn, "bmt", mty, mask_bid, PIR_INVALID_ID, 0u);
            PirInst ti = pir_make_inst(PIR_OP_TRUNC, mty, sline, sloc);
            ti.operand_count = 1u;
            ti.operands      = pir_alloc_ops(mod, 1u);
            ti.operands[0]   = idx_op;
            ti.results[0]    = tv;
            pir_fn_append_inst(fn, &fn->blocks.data[mask_bid].insts, ti);
            sh_idx = pir_op_val(tv, mty);
        }

        PirValueId shv = pir_fn_new_val(mod, fn, "bmsh", mty, mask_bid, PIR_INVALID_ID, 0u);
        PirInst shi = pir_make_inst(PIR_OP_SHR, mty, sline, sloc);
        shi.operand_count = 2u;
        shi.operands      = pir_alloc_ops(mod, 2u);
        shi.operands[0]   = pir_op_imm_i(bitmask, false, mty);
        shi.operands[1]   = sh_idx;
        shi.results[0]    = shv;
        pir_fn_append_inst(fn, &fn->blocks.data[mask_bid].insts, shi);

        PirValueId bitv = pir_fn_new_val(mod, fn, "bmb", mty, mask_bid, PIR_INVALID_ID, 0u);
        PirInst andi = pir_make_inst(PIR_OP_AND, mty, sline, sloc);
        andi.operand_count = 2u;
        andi.operands      = pir_alloc_ops(mod, 2u);
        andi.operands[0]   = pir_op_val(shv, mty);
        andi.operands[1]   = pir_op_imm_i(1u, false, mty);
        andi.results[0]    = bitv;
        pir_fn_append_inst(fn, &fn->blocks.data[mask_bid].insts, andi);

        PirValueId hitc = pir_fn_new_val(mod, fn, "bmhit", i8_ty, mask_bid, PIR_INVALID_ID, 0u);
        PirInst hc = pir_make_inst(PIR_OP_CMP_NE, mty, sline, sloc);
        hc.operand_count = 2u;
        hc.operands      = pir_alloc_ops(mod, 2u);
        hc.operands[0]   = pir_op_val(bitv, mty);
        hc.operands[1]   = pir_op_imm_i(0u, false, mty);
        hc.results[0]    = hitc;
        pir_fn_append_inst(fn, &fn->blocks.data[mask_bid].insts, hc);

        PirInst mbr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), sline, sloc);
        mbr.operand_count = 1u;
        mbr.operands      = pir_alloc_ops(mod, 1u);
        mbr.operands[0]   = pir_op_val(hitc, i8_ty);
        mbr.targets[0]    = hit_copy;
        mbr.targets[1]    = miss_copy2;
        pir_fn_append_inst(fn, &fn->blocks.data[mask_bid].insts, mbr);

        changed = true;
        break; /* Rebuild CFG cleanly before further folding. */
    }
    free(use_counts);
    return changed;
}

/* Fold 2-case equality/inequality chains whose constants differ by a single bit:
 *   p: br (x == c1), HIT, b; b: br (x == c2), HIT, MISS
 *   (and `!=` conjunction dual) where popcount(c1 ^ c2) == 1
 * into a single masked compare: (x & ~(c1 ^ c2)) == (c1 & ~(c1 ^ c2)). */
static bool fold_single_bit_diff_eq(PirModule *mod, PirFunction *fn, const PirCfg *cfg) {
    bool changed = false;
    uint32_t *use_counts = NULL;
    uint32_t uc_nvals = fn->values.len;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        PirInstId term_id = blk->insts.data[blk->insts.len - 1u];
        const PirInst *term = &fn->insts.data[term_id];
        if (term->op != PIR_OP_BR || term->operands[0].kind != PIR_OPER_VAL) continue;

        PirValueId c0v = term->operands[0].u.val;
        if (c0v >= fn->values.len) continue;
        PirInstId c0_id = fn->values.data[c0v].def_inst;
        if (c0_id == PIR_INVALID_ID) continue;

        PirValueId x = PIR_INVALID_ID;
        PirType x_ty;
        uint32_t bits = 0u;
        uint64_t v0 = 0u;
        bool is_ne0 = false;
        if (!scfg_extract_eq_cmp(fn, &fn->insts.data[c0_id], &x, &x_ty, &bits, &v0, &is_ne0)) {
            continue;
        }
        uint32_t hit_side0  = is_ne0 ? 1u : 0u;
        uint32_t miss_side0 = 1u - hit_side0;
        if (term->targets[miss_side0].arg_count != 0u) continue;
        PirBlockId mid = term->targets[miss_side0].target;
        if (mid == b || mid >= fn->blocks.len || !cfg->reachable[mid]) continue;
        if (cfg->preds[mid].len != 1u || fn->blocks.data[mid].params.len != 0u) continue;

        const PirBlock *mb = &fn->blocks.data[mid];
        uint32_t mb_real = pir_block_non_dbg_count(fn, mb);
        if (mb->insts.len < 2u || mb_real < 2u || mb_real > 6u) continue;
        PirInstId mterm_id = mb->insts.data[mb->insts.len - 1u];
        const PirInst *mterm = &fn->insts.data[mterm_id];
        if (mterm->op != PIR_OP_BR || mterm->operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId c1v = mterm->operands[0].u.val;
        if (c1v >= fn->values.len || fn->values.data[c1v].def_block != mid) continue;
        PirInstId c1_id = fn->values.data[c1v].def_inst;
        if (c1_id == PIR_INVALID_ID) continue;

        if (!use_counts) {
            use_counts = pir_fn_build_use_counts(fn);
            uc_nvals   = fn->values.len;
        }
        if (c1v >= uc_nvals || use_counts[c1v] != 1u) continue;
        const PirInst *c1 = &fn->insts.data[c1_id];

        bool clean = true;
        for (uint32_t j = 0u; j + 1u < mb->insts.len; ++j) {
            PirInstId iid = mb->insts.data[j];
            if (iid == c1_id) continue;
            const PirInst *ci = &fn->insts.data[iid];
            if (pir_inst_is_dbg(ci)) continue;
            uint32_t eff = pir_inst_effects(mod, fn, ci);
            if ((eff & PIR_EFF_PURE_HOISTABLE) == 0u ||
                (eff & (PIR_EFF_MAY_TRAP | PIR_EFF_MAY_WRITE_MEM |
                        PIR_EFF_MEM_BARRIER | PIR_EFF_REAL_CALL)) != 0u) {
                clean = false;
                break;
            }
            if (ci->results[0] != PIR_INVALID_ID) {
                uint32_t u = (ci->results[0] < uc_nvals) ? use_counts[ci->results[0]] : 0u;
                if (u > 1u || (u == 1u && !pir_inst_uses_val(c1, ci->results[0]))) {
                    clean = false;
                    break;
                }
            }
            if (ci->results[1] != PIR_INVALID_ID &&
                ci->results[1] < uc_nvals && use_counts[ci->results[1]] != 0u) {
                clean = false;
                break;
            }
        }
        if (!clean) continue;

        PirValueId x1 = PIR_INVALID_ID;
        PirType ty1;
        uint32_t bits1 = 0u;
        uint64_t v1 = 0u;
        bool is_ne1 = false;
        if (!scfg_extract_eq_cmp(fn, c1, &x1, &ty1, &bits1, &v1, &is_ne1) ||
            x1 != x || !pir_type_eq(ty1, x_ty)) {
            continue;
        }
        uint32_t cur_hit  = is_ne1 ? 1u : 0u;
        uint32_t cur_miss = 1u - cur_hit;
        const PirBranchTarget hit_tgt  = term->targets[hit_side0];
        const PirBranchTarget miss_tgt = mterm->targets[cur_miss];
        if (!target_eq(&mterm->targets[cur_hit], &hit_tgt)) continue;
        if (scfg_bt_uses_any_block(fn, &hit_tgt, &mid, 1u) ||
            scfg_bt_uses_any_block(fn, &miss_tgt, &mid, 1u)) {
            continue;
        }

        uint64_t mask = pir_mask_bits(bits);
        uint64_t diff = (v0 ^ v1) & mask;
        if (diff == 0u || (diff & (diff - 1u)) != 0u) continue;

        uint64_t keep_mask = (~diff) & mask;
        uint64_t want_val  = v0 & keep_mask;
        uint32_t sline = term->src_line, sloc = term->loc_idx;
        PirBranchTarget hit_copy  = clone_branch_target(mod, hit_tgt);
        PirBranchTarget miss_copy = clone_branch_target(mod, miss_tgt);
        uint32_t ins_pos = fn->blocks.data[b].insts.len - 1u;

        PirValueId mv = pir_fn_new_val(mod, fn, "sbdm", x_ty, b, PIR_INVALID_ID, 0u);
        PirInst ai = pir_make_inst(PIR_OP_AND, x_ty, sline, sloc);
        ai.operand_count = 2u;
        ai.operands      = pir_alloc_ops(mod, 2u);
        ai.operands[0]   = pir_op_val(x, x_ty);
        ai.operands[1]   = pir_op_imm_i(keep_mask, false, x_ty);
        ai.results[0]    = mv;
        pir_block_insert_inst_at(fn, b, ins_pos++, ai);

        PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
        PirValueId cv = pir_fn_new_val(mod, fn, "sbdc", i8_ty, b, PIR_INVALID_ID, 0u);
        PirInst ci_eq = pir_make_inst(PIR_OP_CMP_EQ, x_ty, sline, sloc);
        ci_eq.operand_count = 2u;
        ci_eq.operands      = pir_alloc_ops(mod, 2u);
        ci_eq.operands[0]   = pir_op_val(mv, x_ty);
        ci_eq.operands[1]   = pir_op_imm_i(want_val, false, x_ty);
        ci_eq.results[0]    = cv;
        pir_block_insert_inst_at(fn, b, ins_pos++, ci_eq);

        PirInst *mut_term = &fn->insts.data[term_id];
        mut_term->operands[0] = pir_op_val(cv, i8_ty);
        mut_term->targets[0]  = hit_copy;
        mut_term->targets[1]  = miss_copy;
        changed = true;
        break;
    }
    free(use_counts);
    return changed;
}

typedef struct {
    PirValueId x;
    PirType    ty;
    uint32_t   bits;
    bool       mask_is_const;
    uint64_t   mask_u;
    uint64_t   val_u;     /* Normalized: to-exit condition is (x & mask) != val_u */
    PirOperand mask_op;   /* Used when !mask_is_const (val_u == 0) */
} ScfgBitTest;

/* Extract a bit-mask test whose TRUE polarity means "jump to exit_bb":
 * Normalized form: (x & mask) != val_u (when mask_is_const) or (x & mask_op) != 0. */
static bool scfg_extract_bit_test(const PirFunction *fn, PirOperand cond_op,
                                  bool invert_to_exit, ScfgBitTest *out) {
    if (cond_op.kind != PIR_OPER_VAL || cond_op.u.val >= fn->values.len) return false;
    PirInstId cid = fn->values.data[cond_op.u.val].def_inst;
    if (cid == PIR_INVALID_ID || cid >= fn->insts.len) return false;
    const PirInst *ci = &fn->insts.data[cid];

    PirOperand tested_op;
    bool is_ne = false;
    uint64_t cmp_c = 0u;
    PirType ty;
    uint32_t bits = 0u;

    if ((ci->op == PIR_OP_CMP_EQ || ci->op == PIR_OP_CMP_NE) && ci->operand_count == 2u) {
        bits = pir_scalar_int_bits(ci->ty);
        if (bits != 8u && bits != 16u && bits != 32u && bits != 64u) return false;
        ty = ci->ty;
        if (ci->operands[0].kind == PIR_OPER_VAL && pir_op_const_int(fn, ci->operands[1], &cmp_c)) {
            tested_op = ci->operands[0];
        } else if (ci->operands[1].kind == PIR_OPER_VAL && pir_op_const_int(fn, ci->operands[0], &cmp_c)) {
            tested_op = ci->operands[1];
        } else {
            return false;
        }
        is_ne = (ci->op == PIR_OP_CMP_NE);
    } else if (ci->op == PIR_OP_AND && ci->operand_count == 2u &&
               ci->ty.kind == PIR_TYPE_SCALAR && ci->ty.u.scalar == PIR_SCALAR_I8) {
        bits = 8u;
        ty = ci->ty;
        tested_op = cond_op;
        cmp_c = 0u;
        is_ne = true;
    } else {
        return false;
    }

    if (invert_to_exit) is_ne = !is_ne;
    uint64_t tmask = pir_mask_bits(bits);
    cmp_c &= tmask;

    if (tested_op.kind != PIR_OPER_VAL || tested_op.u.val >= fn->values.len) return false;
    PirInstId aid = fn->values.data[tested_op.u.val].def_inst;
    if (aid == PIR_INVALID_ID || aid >= fn->insts.len) return false;
    const PirInst *ai = &fn->insts.data[aid];
    if (ai->op != PIR_OP_AND || ai->operand_count != 2u || !pir_type_eq(ai->ty, ty)) {
        return false;
    }

    uint64_t cm = 0u;
    PirOperand lhs = ai->operands[0];
    PirOperand rhs = ai->operands[1];
    bool has_const_mask = false;
    PirOperand xop;
    PirOperand mop;
    if (pir_op_const_int(fn, rhs, &cm)) {
        has_const_mask = true;
        xop = lhs;
        mop = rhs;
    } else if (pir_op_const_int(fn, lhs, &cm)) {
        has_const_mask = true;
        xop = rhs;
        mop = lhs;
    } else {
        /* Variable mask: only valid for (x & m) != 0 (to-exit polarity). */
        if (!is_ne || cmp_c != 0u) return false;
        if (lhs.kind != PIR_OPER_VAL || rhs.kind != PIR_OPER_VAL) return false;
        out->x             = lhs.u.val;
        out->ty            = ty;
        out->bits          = bits;
        out->mask_is_const = false;
        out->mask_u        = 0u;
        out->val_u         = 0u;
        out->mask_op       = rhs;
        return true;
    }

    if (xop.kind != PIR_OPER_VAL || xop.u.val >= fn->values.len) return false;
    cm &= tmask;
    if (cm == 0u) return false;

    /* Recognize ((x >> b) & 1) with constant b < bits -> (x & (1 << b)). */
    PirValueId xv = xop.u.val;
    if (cm == 1u && (cmp_c == 0u || cmp_c == 1u)) {
        PirInstId shid = fn->values.data[xv].def_inst;
        if (shid != PIR_INVALID_ID && shid < fn->insts.len) {
            const PirInst *shi = &fn->insts.data[shid];
            if ((shi->op == PIR_OP_SHR || shi->op == PIR_OP_SAR) &&
                shi->operand_count == 2u && pir_type_eq(shi->ty, ty) &&
                shi->operands[0].kind == PIR_OPER_VAL) {
                uint64_t sh = 0u;
                if (pir_op_const_int(fn, shi->operands[1], &sh) && sh < (uint64_t)bits) {
                    xv = shi->operands[0].u.val;
                    cm = UINT64_C(1) << sh;
                    if (cmp_c == 1u) cmp_c = cm;
                }
            }
        }
    }

    /* Normalize to (x & cm) != want_val for "jump to exit":
     *  - If is_ne: already (x & cm) != cmp_c (require (cmp_c & ~cm) == 0).
     *  - If !is_ne (i.e. (x & cm) == cmp_c): convertible when cm is single-bit!
     *    (x & bit) == 0 <=> (x & bit) != bit; (x & bit) == bit <=> (x & bit) != 0. */
    if ((cmp_c & ~cm) != 0u) return false;
    uint64_t val_u = cmp_c;
    if (!is_ne) {
        if ((cm & (cm - 1u)) != 0u) return false;
        val_u = (cmp_c == 0u) ? cm : 0u;
    }

    out->x             = xv;
    out->ty            = ty;
    out->bits          = bits;
    out->mask_is_const = has_const_mask;
    out->mask_u        = cm;
    out->val_u         = val_u;
    out->mask_op       = mop;
    return true;
}

static bool scfg_blk_is_pure_ifcombine(const PirModule *mod, const PirFunction *fn,
                                       PirBlockId bid) {
    const PirBlock *blk = &fn->blocks.data[bid];
    if (blk->params.len != 0u || blk->insts.len == 0u) return false;
    for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (pir_inst_is_dbg(ins)) continue;
        uint32_t eff = pir_inst_effects(mod, fn, ins);
        if ((eff & PIR_EFF_PURE_HOISTABLE) == 0u ||
            (eff & (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL | PIR_EFF_MEM_BARRIER |
                    PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM)) != 0u) {
            return false;
        }
    }
    return true;
}

static bool scfg_collect_chain_hoist_deps(const PirModule *mod, const PirFunction *fn,
                                          PirOperand root, const PirBlockId *chain_blks,
                                          uint32_t nchain, PirInstId *out_iids,
                                          uint32_t *out_cnt, uint32_t max_deps) {
    if (root.kind != PIR_OPER_VAL || root.u.val >= fn->values.len) return true;
    PirBlockId db = fn->values.data[root.u.val].def_block;
    bool in_chain = false;
    for (uint32_t i = 0u; i < nchain; ++i) {
        if (chain_blks[i] == db) { in_chain = true; break; }
    }
    if (!in_chain) return true;

    PirInstId did = fn->values.data[root.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    for (uint32_t i = 0u; i < *out_cnt; ++i) {
        if (out_iids[i] == did) return true;
    }
    if (*out_cnt >= max_deps) return false;
    const PirInst *ins = &fn->insts.data[did];
    uint32_t eff = pir_inst_effects(mod, fn, ins);
    if ((eff & PIR_EFF_PURE_HOISTABLE) == 0u ||
        (eff & (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL | PIR_EFF_MEM_BARRIER |
                PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM)) != 0u ||
        ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) {
        return false;
    }
    for (uint32_t k = 0u; k < ins->operand_count; ++k) {
        if (ins->operands[k].kind == PIR_OPER_SYM) return false;
        if (!scfg_collect_chain_hoist_deps(mod, fn, ins->operands[k], chain_blks, nchain,
                                           out_iids, out_cnt, max_deps)) {
            return false;
        }
    }
    out_iids[(*out_cnt)++] = did;
    return true;
}

/* General If-Combine (GCC tree-ssa-ifcombine):
 * Walks blocks in RPO; for inner_bb ending in `br c_in, T, F`, walks backward along a
 * single-pred chain of pure 0-param blocks sharing the exact same exit_bb + target_eq args:
 *   - Bit-mask test merge (OR / negated-AND):
 *       (x & m1) != 0 || (x & m2) != 0  ->  (x & (m1 | m2)) != 0 (const or var masks)
 *   - Single-bit / constant-mask test merge (AND / negated-OR):
 *       (x & (1<<b1)) != 0 && (x & (1<<b2)) != 0 -> (x & M) == M (incl. ((x>>b)&1) != 0)
 * Never combines loop-header or loop-exit branches. */
static bool ifcombine_bit_tests(PirModule *mod, PirFunction *fn, const PirCfg *cfg) {
    enum { MAX_IFC_CHAIN = 8u, MAX_IFC_HOIST = 6u };
    uint32_t nblks = fn->blocks.len;
    bool *skip_loop_blk = (bool *)calloc(nblks > 0u ? nblks : 1u, sizeof(bool));
    if (!skip_loop_blk) abort();

    if (pir_cfg_has_backedge(cfg)) {
        PirDom dom;
        PirLoopInfo li;
        pir_dom_build(&dom, cfg);
        pir_loops_build(&li, cfg, &dom);
        for (uint32_t lx = 0u; lx < li.loops.len; ++lx) {
            const PirLoop *lp = &li.loops.data[lx];
            if (lp->header < nblks) skip_loop_blk[lp->header] = true;
            for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
                PirBlockId lb = lp->blocks.data[bi];
                if (lb >= nblks) continue;
                for (uint32_t si = 0u; si < cfg->succs[lb].len; ++si) {
                    PirBlockId sc = cfg->succs[lb].data[si];
                    if (sc >= lp->num_blocks || !lp->in_loop[sc]) {
                        skip_loop_blk[lb] = true;
                        break;
                    }
                }
            }
        }
        pir_loops_destroy(&li);
        pir_dom_destroy(&dom);
    }

    bool changed = false;
    for (uint32_t ri = 0u; ri < cfg->rpo_len && !changed; ++ri) {
        PirBlockId inner_bb = cfg->rpo[ri];
        if (inner_bb == 0u || inner_bb >= nblks || skip_loop_blk[inner_bb]) continue;
        if (cfg->preds[inner_bb].len != 1u) continue;
        if (!scfg_blk_is_pure_ifcombine(mod, fn, inner_bb)) continue;

        const PirBlock *iblk = &fn->blocks.data[inner_bb];
        PirInstId in_term_id = iblk->insts.data[iblk->insts.len - 1u];
        const PirInst *in_term = &fn->insts.data[in_term_id];
        if (in_term->op != PIR_OP_BR || in_term->operands[0].kind != PIR_OPER_VAL) continue;
        if (in_term->targets[0].target == in_term->targets[1].target) continue;

        PirBlockId pred = cfg->preds[inner_bb].data[0];
        if (pred == inner_bb || pred >= nblks || !cfg->reachable[pred] || skip_loop_blk[pred]) {
            continue;
        }
        const PirBlock *pblk = &fn->blocks.data[pred];
        if (pblk->insts.len == 0u) continue;
        const PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
        if (pterm->op != PIR_OP_BR) continue;

        uint32_t p_cont = UINT32_MAX;
        if (pterm->targets[0].target == inner_bb && pterm->targets[1].target != inner_bb) {
            p_cont = 0u;
        } else if (pterm->targets[1].target == inner_bb && pterm->targets[0].target != inner_bb) {
            p_cont = 1u;
        } else {
            continue;
        }
        if (pterm->targets[p_cont].arg_count != 0u) continue;
        const PirBranchTarget exit_tgt = pterm->targets[1u - p_cont];

        uint32_t in_exit_side = UINT32_MAX;
        if (target_eq(&in_term->targets[0], &exit_tgt))      in_exit_side = 0u;
        else if (target_eq(&in_term->targets[1], &exit_tgt)) in_exit_side = 1u;
        else continue;

        ScfgBitTest in_bt;
        if (!scfg_extract_bit_test(fn, in_term->operands[0], in_exit_side == 1u, &in_bt)) {
            continue;
        }

        /* Walk backward through single-pred pure 0-param blocks sharing exact exit_tgt. */
        PirBlockId chain[MAX_IFC_CHAIN]; /* chain[0] = inner_bb, chain[1..] = intervening mids */
        uint32_t nchain = 0u;
        chain[nchain++] = inner_bb;

        PirBlockId cand = pred;
        uint32_t cand_cont = p_cont;
        for (uint32_t step = 0u; step < MAX_IFC_CHAIN; ++step) {
            const PirBlock *cblk = &fn->blocks.data[cand];
            PirInstId out_term_id = cblk->insts.data[cblk->insts.len - 1u];
            const PirInst *out_term = &fn->insts.data[out_term_id];
            uint32_t out_exit_side = 1u - cand_cont;

            ScfgBitTest cur_in = in_bt;
            ScfgBitTest out_bt;
            bool out_ok = scfg_extract_bit_test(fn, out_term->operands[0],
                                                out_exit_side == 1u, &out_bt);
            /* For variable masks, (x & m) is commutative: try matching swapped operands. */
            if (out_ok && !out_bt.mask_is_const && out_bt.x != cur_in.x &&
                out_bt.mask_op.kind == PIR_OPER_VAL && out_bt.mask_op.u.val == cur_in.x) {
                PirValueId tmp_v = out_bt.x;
                out_bt.x       = out_bt.mask_op.u.val;
                out_bt.mask_op = pir_op_val(tmp_v, out_bt.ty);
            }
            if (out_ok && !cur_in.mask_is_const && out_bt.x != cur_in.x &&
                cur_in.mask_op.kind == PIR_OPER_VAL && cur_in.mask_op.u.val == out_bt.x) {
                PirValueId tmp_v = cur_in.x;
                cur_in.x       = cur_in.mask_op.u.val;
                cur_in.mask_op = pir_op_val(tmp_v, cur_in.ty);
            }

            bool match = false;
            bool use_const_merge = false;
            uint64_t comb_mask = 0u;
            uint64_t comb_val  = 0u;
            if (out_ok && out_bt.x == cur_in.x && pir_type_eq(out_bt.ty, cur_in.ty)) {
                if (out_bt.mask_is_const && cur_in.mask_is_const) {
                    if ((out_bt.val_u & cur_in.mask_u) == (cur_in.val_u & out_bt.mask_u)) {
                        uint64_t tmask = pir_mask_bits(out_bt.bits);
                        comb_mask = (out_bt.mask_u | cur_in.mask_u) & tmask;
                        comb_val  = (out_bt.val_u  | cur_in.val_u)  & tmask;
                        use_const_merge = true;
                        match = true;
                    }
                } else if (out_bt.val_u == 0u && cur_in.val_u == 0u) {
                    use_const_merge = false;
                    match = true;
                }
            }

            if (match) {
                PirInstId hoist_iids[MAX_IFC_HOIST];
                uint32_t n_hoist = 0u;
                bool hoist_ok = true;
                if (!use_const_merge) {
                    hoist_ok = scfg_collect_chain_hoist_deps(mod, fn, cur_in.mask_op,
                                                             chain, nchain,
                                                             hoist_iids, &n_hoist,
                                                             MAX_IFC_HOIST);
                }
                if (hoist_ok) {
                    /* Hoist pure dependency insts into cand (outer_bb) before its br. */
                    uint32_t ins_pos = fn->blocks.data[cand].insts.len - 1u;
                    for (uint32_t hi = 0u; hi < n_hoist; ++hi) {
                        PirInstId hiid = hoist_iids[hi];
                        PirBlockId hsrc = fn->values.data[fn->insts.data[hiid].results[0]].def_block;
                        PirBlock *hsb = &fn->blocks.data[hsrc];
                        for (uint32_t q = 0u; q + 1u < hsb->insts.len; ++q) {
                            if (hsb->insts.data[q] == hiid) {
                                for (uint32_t r = q; r + 1u < hsb->insts.len; ++r) {
                                    hsb->insts.data[r] = hsb->insts.data[r + 1u];
                                }
                                hsb->insts.len--;
                                break;
                            }
                        }
                        pir_inst_clear_spec_flags(&fn->insts.data[hiid]);
                        PirBlock *cbm = &fn->blocks.data[cand];
                        PirInstId last_iid = cbm->insts.data[cbm->insts.len - 1u];
                        PIR_VEC_PUSH(&cbm->insts, last_iid);
                        for (uint32_t r = cbm->insts.len - 2u; r > ins_pos; --r) {
                            cbm->insts.data[r] = cbm->insts.data[r - 1u];
                        }
                        cbm->insts.data[ins_pos++] = hiid;
                        fn->values.data[fn->insts.data[hiid].results[0]].def_block = cand;
                    }

                    uint32_t sline = fn->insts.data[out_term_id].src_line;
                    uint32_t sloc  = fn->insts.data[out_term_id].loc_idx;
                    PirOperand final_mask;
                    if (use_const_merge) {
                        final_mask = pir_op_imm_i(comb_mask, false, out_bt.ty);
                    } else {
                        PirValueId omv = pir_fn_new_val(mod, fn, "ifcm", out_bt.ty, cand,
                                                        PIR_INVALID_ID, 0u);
                        PirInst oi = pir_make_inst(PIR_OP_OR, out_bt.ty, sline, sloc);
                        oi.operand_count = 2u;
                        oi.operands      = pir_alloc_ops(mod, 2u);
                        oi.operands[0]   = out_bt.mask_is_const
                                         ? pir_op_imm_i(out_bt.mask_u, false, out_bt.ty)
                                         : out_bt.mask_op;
                        oi.operands[1]   = cur_in.mask_is_const
                                         ? pir_op_imm_i(cur_in.mask_u, false, out_bt.ty)
                                         : cur_in.mask_op;
                        oi.results[0]    = omv;
                        pir_block_insert_inst_at(fn, cand, ins_pos++, oi);
                        final_mask = pir_op_val(omv, out_bt.ty);
                    }

                    PirValueId av = pir_fn_new_val(mod, fn, "ifca", out_bt.ty, cand,
                                                   PIR_INVALID_ID, 0u);
                    PirInst andi = pir_make_inst(PIR_OP_AND, out_bt.ty, sline, sloc);
                    andi.operand_count = 2u;
                    andi.operands      = pir_alloc_ops(mod, 2u);
                    andi.operands[0]   = pir_op_val(out_bt.x, out_bt.ty);
                    andi.operands[1]   = final_mask;
                    andi.results[0]    = av;
                    pir_block_insert_inst_at(fn, cand, ins_pos++, andi);

                    /* Emit == when outer_exit_side == 1 (so targets stay in place), != when 0. */
                    PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
                    PirOpcode cmp_op = (out_exit_side == 1u) ? PIR_OP_CMP_EQ : PIR_OP_CMP_NE;
                    PirValueId cv = pir_fn_new_val(mod, fn, "ifcc", i8_ty, cand,
                                                   PIR_INVALID_ID, 0u);
                    PirInst cmpi = pir_make_inst(cmp_op, out_bt.ty, sline, sloc);
                    cmpi.operand_count = 2u;
                    cmpi.operands      = pir_alloc_ops(mod, 2u);
                    cmpi.operands[0]   = pir_op_val(av, out_bt.ty);
                    cmpi.operands[1]   = pir_op_imm_i(use_const_merge ? comb_val : 0u, false,
                                                      out_bt.ty);
                    cmpi.results[0]    = cv;
                    pir_block_insert_inst_at(fn, cand, ins_pos++, cmpi);

                    fn->insts.data[out_term_id].operands[0] = pir_op_val(cv, i8_ty);

                    /* Fold inner_bb's branch into unconditional jmp to its remaining successor. */
                    PirInst *in_mut = &fn->insts.data[in_term_id];
                    PirBranchTarget fall_tgt = in_mut->targets[1u - in_exit_side];
                    in_mut->op            = PIR_OP_JMP;
                    in_mut->operand_count = 0u;
                    in_mut->operands      = NULL;
                    in_mut->targets[0]    = fall_tgt;
                    memset(&in_mut->targets[1], 0, sizeof(in_mut->targets[1]));
                    in_mut->targets[1].target = PIR_INVALID_ID;

                    changed = true;
                    break;
                }
            }

            /* Advance backward along single-pred pure 0-param chain with matching exit_tgt. */
            if (nchain >= MAX_IFC_CHAIN) break;
            if (cfg->preds[cand].len != 1u || !scfg_blk_is_pure_ifcombine(mod, fn, cand)) break;
            PirBlockId prev_b = cfg->preds[cand].data[0];
            if (prev_b >= nblks || !cfg->reachable[prev_b] || skip_loop_blk[prev_b]) break;
            bool seen_blk = (prev_b == cand);
            for (uint32_t ci_k = 0u; ci_k < nchain && !seen_blk; ++ci_k) {
                if (chain[ci_k] == prev_b) seen_blk = true;
            }
            if (seen_blk) break;
            const PirBlock *prev_blk = &fn->blocks.data[prev_b];
            if (prev_blk->insts.len == 0u) break;
            const PirInst *prev_term = &fn->insts.data[prev_blk->insts.data[prev_blk->insts.len - 1u]];
            if (prev_term->op != PIR_OP_BR) break;
            uint32_t prev_cont = UINT32_MAX;
            if (prev_term->targets[0].target == cand && prev_term->targets[1].target != cand) {
                prev_cont = 0u;
            } else if (prev_term->targets[1].target == cand && prev_term->targets[0].target != cand) {
                prev_cont = 1u;
            } else {
                break;
            }
            if (prev_term->targets[prev_cont].arg_count != 0u) break;
            if (!target_eq(&prev_term->targets[1u - prev_cont], &exit_tgt)) break;

            chain[nchain++] = cand;
            cand      = prev_b;
            cand_cont = prev_cont;
        }
    }

    free(skip_loop_blk);
    return changed;
}

typedef struct {
    bool     valid;
    bool     is_contig;
    bool     out_fused;
    bool     can_elide_sub;
    bool     needs_64_mask;
    uint32_t lo;
    uint32_t cluster_size;
    uint32_t n_out;
    uint32_t eff_span;
    uint32_t score;
    uint64_t tight_base_u;
    uint64_t out_keys[2];
} SwitchBitmaskPlan;

static bool scfg_plan_switch_bitmask(const uint64_t *keys, uint32_t n,
                                     uint32_t max_mask_bits, uint64_t sw_mask,
                                     SwitchBitmaskPlan *out_plan) {
    SwitchBitmaskPlan best;
    memset(&best, 0, sizeof(best));

    /* First try 0-outlier dense bitmask / contiguous range across all circular windows. */
    if (n <= max_mask_bits) {
        for (uint32_t lo = 0u; lo < n; ++lo) {
            uint32_t hi = (lo == 0u) ? (n - 1u) : (lo - 1u);
            uint64_t span = (keys[hi] - keys[lo]) & sw_mask;
            if (span >= (uint64_t)max_mask_bits || span >= sw_mask) continue;

            uint32_t eff_span = (uint32_t)span;
            bool is_contig = (n == eff_span + 1u);
            bool can_elide_sub = is_contig
                ? (keys[lo] == 0u)
                : (keys[lo] < (uint64_t)max_mask_bits &&
                   span < (uint64_t)max_mask_bits - keys[lo] &&
                   keys[lo] + span < sw_mask);
            bool needs_64_mask = false;
            if (!is_contig) {
                uint64_t eff_hi = can_elide_sub ? (keys[lo] + span) : span;
                needs_64_mask = (eff_hi >= 32u);
            }
            uint32_t score = (is_contig ? 100u : 220u)
                           + (can_elide_sub ? 0u : 10u)
                           + (needs_64_mask ? 8u : 0u);
            if (!best.valid || score < best.score ||
                (score == best.score && eff_span < best.eff_span)) {
                best.valid         = true;
                best.is_contig     = is_contig;
                best.out_fused     = false;
                best.can_elide_sub = can_elide_sub;
                best.needs_64_mask = needs_64_mask;
                best.lo            = lo;
                best.cluster_size  = n;
                best.n_out         = 0u;
                best.eff_span      = eff_span;
                best.score         = score;
                best.tight_base_u  = keys[lo];
                best.out_keys[0]   = 0u;
                best.out_keys[1]   = 0u;
            }
        }
        if (best.valid) {
            *out_plan = best;
            return true;
        }
    }

    /* Sparse-switch outlier peeling: peel 1..2 outlier keys when the remaining >= 3 keys
     * fit in a single target-width bitmask (or contiguous range). */
    if (n < 4u) return false;
    for (uint32_t n_out = 1u; n_out <= 2u; ++n_out) {
        uint32_t cluster_size = n - n_out;
        if (cluster_size < 3u || cluster_size > max_mask_bits) continue;

        for (uint32_t lo = 0u; lo < n; ++lo) {
            uint32_t hi = (lo + cluster_size - 1u) % n;
            uint64_t span = (keys[hi] - keys[lo]) & sw_mask;
            if (span >= (uint64_t)max_mask_bits || span >= sw_mask) continue;

            uint64_t okeys[2] = { 0u, 0u };
            bool disjoint = true;
            for (uint32_t oi = 0u; oi < n_out; ++oi) {
                uint64_t okv = keys[(lo + cluster_size + oi) % n];
                okeys[oi] = okv;
                if (((okv - keys[lo]) & sw_mask) <= span) {
                    disjoint = false;
                    break;
                }
            }
            if (!disjoint) continue;

            uint32_t eff_span = (uint32_t)span;
            bool is_contig = (cluster_size == eff_span + 1u);
            bool out_fused = false;
            if (n_out == 2u) {
                uint64_t diff = (okeys[0] ^ okeys[1]) & sw_mask;
                out_fused = (diff != 0u && (diff & (diff - 1u)) == 0u);
            }

            bool can_elide_sub = false;
            if (is_contig) {
                can_elide_sub = (keys[lo] == 0u);
            } else if (keys[lo] < (uint64_t)max_mask_bits &&
                       span < (uint64_t)max_mask_bits - keys[lo] &&
                       keys[lo] + span < sw_mask) {
                uint64_t cand_span = keys[lo] + span;
                can_elide_sub = true;
                for (uint32_t oi = 0u; oi < n_out; ++oi) {
                    if (okeys[oi] <= cand_span) {
                        can_elide_sub = false;
                        break;
                    }
                }
            }

            bool needs_64_mask = false;
            if (!is_contig) {
                uint64_t eff_hi = can_elide_sub ? (keys[lo] + span) : span;
                needs_64_mask = (eff_hi >= 32u);
            }

            uint32_t branches = (is_contig ? 1u : 2u)
                              + ((n_out == 1u || out_fused) ? 1u : 2u);
            uint32_t score = branches * 100u
                           + (is_contig ? 0u : 20u)
                           + (out_fused ? 5u : 0u)
                           + (can_elide_sub ? 0u : 10u)
                           + (needs_64_mask ? 8u : 0u);
            if (!best.valid || score < best.score ||
                (score == best.score && eff_span < best.eff_span)) {
                best.valid         = true;
                best.is_contig     = is_contig;
                best.out_fused     = out_fused;
                best.can_elide_sub = can_elide_sub;
                best.needs_64_mask = needs_64_mask;
                best.lo            = lo;
                best.cluster_size  = cluster_size;
                best.n_out         = n_out;
                best.eff_span      = eff_span;
                best.score         = score;
                best.tight_base_u  = keys[lo];
                best.out_keys[0]   = okeys[0];
                best.out_keys[1]   = okeys[1];
            }
        }
    }

    if (!best.valid) return false;
    *out_plan = best;
    return true;
}

/* Lower 2-target `PIR_OP_SWITCH` terminators (all non-default cases jumping to the same
 * target block with identical block args) into a direct range check + bitmask test (or a
 * single range check when contiguous), including sparse-switch outlier peeling when 1..2
 * outlier keys push the span past a target-width bitmask, eliminating jump tables and
 * indirect branches. */
static bool fold_switch_to_bitmask(PirModule *mod, PirFunction *fn,
                                   const PirTargetSpec *target, const PirCfg *cfg) {
    uint32_t max_mask_bits = (!target || target->ptr_bytes >= 8u) ? 64u
                           : (target->ptr_bytes >= 4u) ? 32u
                           : (target->ptr_bytes >= 2u) ? 16u : 0u;
    if (target && target->caps.max_int_bits > 0u &&
        target->caps.max_int_bits < max_mask_bits) {
        max_mask_bits = target->caps.max_int_bits;
    }
    if (max_mask_bits < 16u) return false;

    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        PirInstId term_id = blk->insts.data[blk->insts.len - 1u];
        const PirInst *term = &fn->insts.data[term_id];
        if (term->op != PIR_OP_SWITCH || term->operand_count != 1u ||
            term->operands[0].kind != PIR_OPER_VAL ||
            term->operands[0].u.val >= fn->values.len ||
            term->switch_case_count == 0u) {
            continue;
        }

        PirType sw_ty = term->ty;
        uint32_t sw_bits = pir_scalar_int_bits(sw_ty);
        if (sw_bits != 8u && sw_bits != 16u && sw_bits != 32u && sw_bits != 64u) continue;
        if (sw_bits == 64u && target && target->caps.max_int_bits > 0u &&
            target->caps.max_int_bits < 64u) {
            continue;
        }
        uint64_t sw_mask = pir_mask_bits(sw_bits);

        const PirBranchTarget def_tgt = term->targets[0];
        if (def_tgt.target >= fn->blocks.len) continue;
        bool has_hit = false;
        PirBranchTarget hit_tgt;
        memset(&hit_tgt, 0, sizeof(hit_tgt));

        /* Collect exact distinct effective hit keys (first matching case wins). */
        uint64_t keys[68];
        uint32_t n_keys = 0u;
        uint32_t max_keys = max_mask_bits + 2u;
        bool seen_def_case = false;
        bool ok = true;

        for (uint32_t c = 0u; c < term->switch_case_count; ++c) {
            const PirSwitchCase *sc = &term->switch_cases[c];
            if (target_eq(&sc->target, &def_tgt)) {
                seen_def_case = true;
                continue;
            }
            if (!has_hit) {
                hit_tgt = sc->target;
                has_hit = true;
            } else if (!target_eq(&sc->target, &hit_tgt)) {
                ok = false;
                break;
            }

            uint64_t lo_u = pir_switch_case_u64(sc, sw_ty);
            uint32_t rlen = 1u;
            if (sc->is_range) {
                uint64_t hi_u = (sc->hi_neg ? (UINT64_C(0) - sc->hi_lo) : sc->hi_lo) & sw_mask;
                uint64_t rdiff = 0u;
                if (sc->is_signed_range) {
                    int64_t lo_s = pir_sext_bits(lo_u, sw_bits);
                    int64_t hi_s = pir_sext_bits(hi_u, sw_bits);
                    if (hi_s < lo_s) { ok = false; break; }
                    rdiff = (uint64_t)hi_s - (uint64_t)lo_s;
                } else {
                    if (hi_u < lo_u) { ok = false; break; }
                    rdiff = hi_u - lo_u;
                }
                if (rdiff >= (uint64_t)max_mask_bits) { ok = false; break; }
                rlen = (uint32_t)(rdiff + 1u);
            }
            for (uint32_t rk = 0u; rk < rlen; ++rk) {
                uint64_t ku = (lo_u + (uint64_t)rk) & sw_mask;
                bool dup = false;
                for (uint32_t ki = 0u; ki < n_keys; ++ki) {
                    if (keys[ki] == ku) { dup = true; break; }
                }
                if (dup) continue;
                if (seen_def_case) {
                    bool masked_by_def = false;
                    for (uint32_t e = 0u; e < c; ++e) {
                        const PirSwitchCase *esc = &term->switch_cases[e];
                        if (target_eq(&esc->target, &def_tgt) &&
                            switch_case_matches(esc, ku, 0u, sw_bits)) {
                            masked_by_def = true;
                            break;
                        }
                    }
                    if (masked_by_def) continue;
                }
                if (n_keys >= max_keys) { ok = false; break; }
                keys[n_keys++] = ku;
            }
            if (!ok) break;
        }
        if (!ok || !has_hit || hit_tgt.target >= fn->blocks.len || n_keys < 3u) continue;

        /* Insertion-sort distinct unsigned keys ascending (n_keys <= 66). */
        for (uint32_t si = 1u; si < n_keys; ++si) {
            uint64_t kv = keys[si];
            uint32_t sj = si;
            while (sj > 0u && keys[sj - 1u] > kv) {
                keys[sj] = keys[sj - 1u];
                sj--;
            }
            keys[sj] = kv;
        }

        SwitchBitmaskPlan plan;
        if (!scfg_plan_switch_bitmask(keys, n_keys, max_mask_bits, sw_mask, &plan)) continue;

        /* Build exact cluster bitmask when non-contiguous and select final base/span/width. */
        uint64_t base_u = plan.tight_base_u;
        uint64_t span_u = (uint64_t)plan.eff_span;
        uint32_t mask_bits = 32u;
        uint64_t bitmask = 0u;

        if (!plan.is_contig) {
            uint64_t tight_mask = 0u;
            for (uint32_t ci = 0u; ci < plan.cluster_size; ++ci) {
                uint64_t ku  = keys[(plan.lo + ci) % n_keys];
                uint64_t off = (ku - plan.tight_base_u) & sw_mask;
                if (off >= (uint64_t)max_mask_bits) { tight_mask = 0u; break; }
                tight_mask |= (UINT64_C(1) << (uint32_t)off);
            }
            if (tight_mask == 0u) continue;

            if (plan.can_elide_sub) {
                uint64_t cand_span = plan.tight_base_u + (uint64_t)plan.eff_span;
                if (max_mask_bits >= 32u && cand_span < 32u) {
                    base_u    = 0u;
                    span_u    = cand_span;
                    mask_bits = 32u;
                    bitmask   = tight_mask << (uint32_t)plan.tight_base_u;
                } else if (max_mask_bits >= 64u && cand_span < 64u) {
                    base_u    = 0u;
                    span_u    = cand_span;
                    mask_bits = 64u;
                    bitmask   = tight_mask << (uint32_t)plan.tight_base_u;
                } else if (max_mask_bits == 16u && cand_span < 16u) {
                    base_u    = 0u;
                    span_u    = cand_span;
                    mask_bits = 16u;
                    bitmask   = tight_mask << (uint32_t)plan.tight_base_u;
                } else {
                    base_u    = plan.tight_base_u;
                    span_u    = (uint64_t)plan.eff_span;
                    mask_bits = (span_u < 16u && max_mask_bits == 16u) ? 16u
                              : (span_u < 32u && max_mask_bits >= 32u) ? 32u : 64u;
                    bitmask   = tight_mask;
                }
            } else {
                base_u    = plan.tight_base_u;
                span_u    = (uint64_t)plan.eff_span;
                mask_bits = (span_u < 16u && max_mask_bits == 16u) ? 16u
                          : (span_u < 32u && max_mask_bits >= 32u) ? 32u : 64u;
                bitmask   = tight_mask;
            }
            if (span_u >= (uint64_t)mask_bits || span_u >= sw_mask || bitmask == 0u) continue;
        } else if (span_u >= sw_mask) {
            continue;
        }

        PirOperand sw_val = term->operands[0];
        sw_val.type = sw_ty;
        uint32_t sline = term->src_line, sloc = term->loc_idx;
        PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);

        PirBlockId mask_bid = PIR_INVALID_ID;
        PirBlockId out_bid  = PIR_INVALID_ID;
        PirBlockId out_bid2 = PIR_INVALID_ID;
        if (!plan.is_contig) {
            mask_bid = pir_fn_new_block(mod, fn, "swbm", sline);
        }
        if (plan.n_out > 0u) {
            out_bid = pir_fn_new_block(mod, fn, "swout", sline);
            if (plan.n_out == 2u && !plan.out_fused) {
                out_bid2 = pir_fn_new_block(mod, fn, "swout2", sline);
            }
        }

        /* Replace switch terminator in b with range check `(uint)(x - base_u) <= span_u`. */
        fn->blocks.data[b].insts.len--;
        PirOperand idx_op = sw_val;
        if (base_u != 0u) {
            uint64_t neg_b = (UINT64_C(0) - base_u) & sw_mask;
            bool use_add = (base_u > 4095u && neg_b >= 1u && neg_b <= 4095u);
            PirValueId dv = pir_emit_bin(mod, fn, (PirBlockId)b,
                                         use_add ? PIR_OP_ADD : PIR_OP_SUB,
                                         sw_ty, sw_ty, PIR_FLAG_NONE, idx_op,
                                         pir_op_imm_i(use_add ? neg_b : base_u, false, sw_ty),
                                         plan.is_contig ? "swidx" : "swmidx", sline, sloc);
            idx_op = pir_op_val(dv, sw_ty);
        }
        PirValueId rng_c = pir_emit_bin(mod, fn, (PirBlockId)b, PIR_OP_CMP_LE_U,
                                        sw_ty, i8_ty, PIR_FLAG_NONE, idx_op,
                                        pir_op_imm_i(span_u, false, sw_ty),
                                        plan.is_contig ? "swrng" : "swmrng", sline, sloc);
        PirInst br = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), sline, sloc);
        br.operand_count = 1u;
        br.operands      = pir_alloc_ops(mod, 1u);
        br.operands[0]   = pir_op_val(rng_c, i8_ty);
        if (plan.is_contig) {
            br.targets[0] = clone_branch_target(mod, hit_tgt);
        } else {
            br.targets[0].target    = mask_bid;
            br.targets[0].args      = NULL;
            br.targets[0].arg_count = 0u;
        }
        if (plan.n_out == 0u) {
            br.targets[1] = clone_branch_target(mod, def_tgt);
        } else {
            br.targets[1].target    = out_bid;
            br.targets[1].args      = NULL;
            br.targets[1].arg_count = 0u;
        }
        pir_fn_append_inst(fn, &fn->blocks.data[b].insts, br);

        /* Emit bitmask test in mask_bid: ((bitmask >> sh_idx) & 1) != 0.
         * Because outliers are disjoint from [base_u .. base_u + span_u], a miss here
         * goes directly to def_tgt without testing any outliers. */
        if (!plan.is_contig) {
            PirType mty = pir_type_scalar((mask_bits == 16u) ? PIR_SCALAR_I16
                                        : (mask_bits == 32u) ? PIR_SCALAR_I32 : PIR_SCALAR_I64);
            PirOperand sh_idx = idx_op;
            if (sw_bits < mask_bits) {
                PirValueId zv = pir_emit_un(mod, fn, mask_bid, PIR_OP_ZEXT, mty, mty,
                                            idx_op, "swmz", sline, sloc);
                sh_idx = pir_op_val(zv, mty);
            } else if (sw_bits > mask_bits) {
                PirValueId tv = pir_emit_un(mod, fn, mask_bid, PIR_OP_TRUNC, mty, mty,
                                            idx_op, "swmt", sline, sloc);
                sh_idx = pir_op_val(tv, mty);
            }

            PirValueId shv = pir_emit_bin(mod, fn, mask_bid, PIR_OP_SHR, mty, mty, PIR_FLAG_NONE,
                                          pir_op_imm_i(bitmask, false, mty), sh_idx,
                                          "swmsh", sline, sloc);
            PirValueId bitv = pir_emit_bin(mod, fn, mask_bid, PIR_OP_AND, mty, mty, PIR_FLAG_NONE,
                                           pir_op_val(shv, mty), pir_op_imm_i(1u, false, mty),
                                           "swmb", sline, sloc);
            PirValueId hitc = pir_emit_bin(mod, fn, mask_bid, PIR_OP_CMP_NE, mty, i8_ty,
                                           PIR_FLAG_NONE, pir_op_val(bitv, mty),
                                           pir_op_imm_i(0u, false, mty), "swmhit", sline, sloc);

            PirInst mbr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), sline, sloc);
            mbr.operand_count = 1u;
            mbr.operands      = pir_alloc_ops(mod, 1u);
            mbr.operands[0]   = pir_op_val(hitc, i8_ty);
            mbr.targets[0]    = clone_branch_target(mod, hit_tgt);
            mbr.targets[1]    = clone_branch_target(mod, def_tgt);
            pir_fn_append_inst(fn, &fn->blocks.data[mask_bid].insts, mbr);
        }

        /* Emit peeled outlier check(s) on the out-of-range path. */
        if (plan.n_out > 0u) {
            if (plan.n_out == 1u) {
                PirValueId eqc = pir_emit_bin(mod, fn, out_bid, PIR_OP_CMP_EQ,
                                              sw_ty, i8_ty, PIR_FLAG_NONE, sw_val,
                                              pir_op_imm_i(plan.out_keys[0], false, sw_ty),
                                              "swout", sline, sloc);
                PirInst obr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID),
                                            sline, sloc);
                obr.operand_count = 1u;
                obr.operands      = pir_alloc_ops(mod, 1u);
                obr.operands[0]   = pir_op_val(eqc, i8_ty);
                obr.targets[0]    = clone_branch_target(mod, hit_tgt);
                obr.targets[1]    = clone_branch_target(mod, def_tgt);
                pir_fn_append_inst(fn, &fn->blocks.data[out_bid].insts, obr);
            } else if (plan.out_fused) {
                /* When popcount(a ^ b) == 1, (x & ~(a ^ b)) == (a & ~(a ^ b)) iff x == a || x == b. */
                uint64_t diff      = (plan.out_keys[0] ^ plan.out_keys[1]) & sw_mask;
                uint64_t keep_mask = (~diff) & sw_mask;
                uint64_t expect    = plan.out_keys[0] & keep_mask;
                PirValueId masked  = pir_emit_bin(mod, fn, out_bid, PIR_OP_AND,
                                                  sw_ty, sw_ty, PIR_FLAG_NONE, sw_val,
                                                  pir_op_imm_i(keep_mask, false, sw_ty),
                                                  "swom", sline, sloc);
                PirValueId eqc     = pir_emit_bin(mod, fn, out_bid, PIR_OP_CMP_EQ,
                                                  sw_ty, i8_ty, PIR_FLAG_NONE,
                                                  pir_op_val(masked, sw_ty),
                                                  pir_op_imm_i(expect, false, sw_ty),
                                                  "swout", sline, sloc);
                PirInst obr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID),
                                            sline, sloc);
                obr.operand_count = 1u;
                obr.operands      = pir_alloc_ops(mod, 1u);
                obr.operands[0]   = pir_op_val(eqc, i8_ty);
                obr.targets[0]    = clone_branch_target(mod, hit_tgt);
                obr.targets[1]    = clone_branch_target(mod, def_tgt);
                pir_fn_append_inst(fn, &fn->blocks.data[out_bid].insts, obr);
            } else {
                PirValueId eq0 = pir_emit_bin(mod, fn, out_bid, PIR_OP_CMP_EQ,
                                              sw_ty, i8_ty, PIR_FLAG_NONE, sw_val,
                                              pir_op_imm_i(plan.out_keys[0], false, sw_ty),
                                              "swout0", sline, sloc);
                PirInst obr0 = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID),
                                             sline, sloc);
                obr0.operand_count        = 1u;
                obr0.operands             = pir_alloc_ops(mod, 1u);
                obr0.operands[0]          = pir_op_val(eq0, i8_ty);
                obr0.targets[0]           = clone_branch_target(mod, hit_tgt);
                obr0.targets[1].target    = out_bid2;
                obr0.targets[1].args      = NULL;
                obr0.targets[1].arg_count = 0u;
                pir_fn_append_inst(fn, &fn->blocks.data[out_bid].insts, obr0);

                PirValueId eq1 = pir_emit_bin(mod, fn, out_bid2, PIR_OP_CMP_EQ,
                                              sw_ty, i8_ty, PIR_FLAG_NONE, sw_val,
                                              pir_op_imm_i(plan.out_keys[1], false, sw_ty),
                                              "swout1", sline, sloc);
                PirInst obr1 = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID),
                                             sline, sloc);
                obr1.operand_count = 1u;
                obr1.operands      = pir_alloc_ops(mod, 1u);
                obr1.operands[0]   = pir_op_val(eq1, i8_ty);
                obr1.targets[0]    = clone_branch_target(mod, hit_tgt);
                obr1.targets[1]    = clone_branch_target(mod, def_tgt);
                pir_fn_append_inst(fn, &fn->blocks.data[out_bid2].insts, obr1);
            }
        }
        return true;
    }
    return false;
}

static int scfg_known_cond_on_edge(const PirFunction *fn, const PirCfg *cfg, const PirDom *dom,
                                   PirBlockId p, uint32_t ti, PirValueId cond_v) {
    const PirBlock *pb = &fn->blocks.data[p];
    if (pb->insts.len == 0u) return -1;
    const PirInst *pterm = &fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
    if (pterm->op == PIR_OP_BR && pterm->operands[0].kind == PIR_OPER_VAL &&
        pterm->operands[0].u.val == cond_v &&
        pterm->targets[0].target != pterm->targets[1].target) {
        return (ti == 0u) ? 1 : 0;
    }
    PirBlockId cur = p;
    for (uint32_t steps = 0u; steps < 6u && cur != PIR_INVALID_ID && cur != 0u; ++steps) {
        PirBlockId idom = dom->idom[cur];
        if (idom == PIR_INVALID_ID || idom == cur) break;
        const PirBlock *db = &fn->blocks.data[idom];
        if (db->insts.len > 0u) {
            const PirInst *dt = &fn->insts.data[db->insts.data[db->insts.len - 1u]];
            if (dt->op == PIR_OP_BR && dt->operands[0].kind == PIR_OPER_VAL &&
                dt->operands[0].u.val == cond_v &&
                dt->targets[0].target != dt->targets[1].target) {
                if (dt->targets[0].target == cur && cfg->preds[cur].len == 1u) return 1;
                if (dt->targets[1].target == cur && cfg->preds[cur].len == 1u) return 0;
            }
        }
        cur = idom;
    }
    return -1;
}

/* Jump-thread pure `br %cond, T, F` blocks when a predecessor's path is dominated by an
 * earlier `br %cond, ...` edge that fixes %cond to 0 or 1 (e.g. libyaml UTF-8 lead byte
 * re-tests across consecutive `||` clauses or across a tiny pure bounds check, eliminating
 * redundant branches and multi-use cmp materialization). */
static bool thread_known_cond_branches(PirModule *mod, PirFunction *fn,
                                       const PirTargetSpec *target, const PirCfg *cfg) {
    bool changed = false;
    PirDom dom;
    bool dom_built = false;

    for (uint32_t m = 1u; m < fn->blocks.len; ++m) {
        if (!cfg->reachable[m]) continue;
        const PirBlock *mb = &fn->blocks.data[m];
        if (mb->params.len != 0u || pir_block_non_dbg_count(fn, mb) != 1u) continue;
        PirInstId mterm_id = mb->insts.data[mb->insts.len - 1u];
        const PirInst *mterm = &fn->insts.data[mterm_id];
        if (mterm->op != PIR_OP_BR || mterm->operands[0].kind != PIR_OPER_VAL) continue;
        if (mterm->targets[0].target == m || mterm->targets[1].target == m) continue;
        PirValueId cond_v = mterm->operands[0].u.val;

        if (!dom_built) {
            pir_dom_build(&dom, cfg);
            dom_built = true;
        }

        bool m_changed = false;
        for (uint32_t pi = 0u; pi < cfg->preds[m].len; ++pi) {
            PirBlockId p = cfg->preds[m].data[pi];
            if (p == m || !cfg->reachable[p]) continue;
            PirBlock *pb = &fn->blocks.data[p];
            if (pb->insts.len == 0u) continue;
            PirInstId pterm_id = pb->insts.data[pb->insts.len - 1u];
            PirInst *pterm = &fn->insts.data[pterm_id];
            uint32_t nt = pir_inst_target_count(pterm);

            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBranchTarget *bt = pir_inst_target(pterm, ti);
                if (bt->target != m || bt->arg_count != 0u) continue;

                int known = scfg_known_cond_on_edge(fn, cfg, &dom, p, ti, cond_v);
                if (known >= 0) {
                    uint32_t side = (known == 1) ? 0u : 1u;
                    *bt = clone_branch_target(mod, fn->insts.data[mterm_id].targets[side]);
                    m_changed = true;
                    changed   = true;
                }
            }
        }
        if (m_changed) break; /* Rebuild CFG/dom cleanly before further threading. */
    }

    /* 1-hop pure-intermediary split: when a 0-param `m: br %cond_v, mt0, mt1` has a sole
     * predecessor `p` (<= 4 pure insts, 2..8 preds) and EVERY incoming edge to `p` has a
     * known 0/1 value for `%cond_v` (with both 0 and 1 present), clone `p` into `p_true`
     * (targeting `mt0`) and redirect `p` to `mt1` so `m` is completely eliminated and
     * `%cond_v` loses its redundant use (e.g. libyaml UTF-8 ASCII check `cset + cbnz`). */
    if (!changed) {
        uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;
        uint32_t nb = fn->blocks.len;
        for (uint32_t m = 1u; m < nb; ++m) {
            if (!cfg->reachable[m]) continue;
            const PirBlock *mb = &fn->blocks.data[m];
            if (mb->params.len != 0u || pir_block_non_dbg_count(fn, mb) != 1u) continue;
            PirInstId mterm_id = mb->insts.data[mb->insts.len - 1u];
            const PirInst *mterm = &fn->insts.data[mterm_id];
            if (mterm->op != PIR_OP_BR || mterm->operands[0].kind != PIR_OPER_VAL) continue;
            PirBlockId mt0 = mterm->targets[0].target;
            PirBlockId mt1 = mterm->targets[1].target;
            if (mt0 == m || mt1 == m || mt0 == mt1) continue;
            if (cfg->preds[m].len != 1u) continue;

            PirBlockId p = cfg->preds[m].data[0];
            if (p == 0u || p == m || p >= nb || !cfg->reachable[p]) continue;
            const PirBlock *pb = &fn->blocks.data[p];
            uint32_t p_real = pir_block_non_dbg_count(fn, pb);
            if (p_real == 0u || p_real > 4u || pb->params.len > 4u || pb->insts.len == 0u) continue;
            if (cfg->preds[p].len < 2u || cfg->preds[p].len > 8u) continue;

            PirInstId pterm_id = pb->insts.data[pb->insts.len - 1u];
            const PirInst *pterm = &fn->insts.data[pterm_id];
            if (pterm->op != PIR_OP_BR) continue;
            uint32_t m_ti = UINT32_MAX;
            if (pterm->targets[0].target == m && pterm->targets[1].target != m &&
                pterm->targets[0].arg_count == 0u) {
                m_ti = 0u;
            } else if (pterm->targets[1].target == m && pterm->targets[0].target != m &&
                       pterm->targets[1].arg_count == 0u) {
                m_ti = 1u;
            } else {
                continue;
            }

            /* All non-terminator insts in p must be pure and side-effect/memory-free. */
            bool p_pure = true;
            for (uint32_t j = 0u; j + 1u < pb->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[pb->insts.data[j]];
                if (pir_inst_is_dbg(ins)) continue;
                uint32_t eff = pir_inst_effects(mod, fn, ins);
                if ((eff & PIR_EFF_PURE_HOISTABLE) == 0u ||
                    (eff & (PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM |
                            PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER |
                            PIR_EFF_REAL_CALL)) != 0u ||
                    ins->results[1] != PIR_INVALID_ID) {
                    p_pure = false;
                    break;
                }
            }
            if (!p_pure) continue;

            if (!dom_built) {
                pir_dom_build(&dom, cfg);
                dom_built = true;
            }

            PirValueId cond_v = mterm->operands[0].u.val;
            bool all_known = true;
            bool has_true = false, has_false = false;
            for (uint32_t pi = 0u; pi < cfg->preds[p].len && all_known; ++pi) {
                PirBlockId pp = cfg->preds[p].data[pi];
                if (pp == p || pp == m || pp >= nb || !cfg->reachable[pp]) {
                    all_known = false;
                    break;
                }
                const PirBlock *ppb = &fn->blocks.data[pp];
                if (ppb->insts.len == 0u) { all_known = false; break; }
                const PirInst *ppterm = &fn->insts.data[ppb->insts.data[ppb->insts.len - 1u]];
                uint32_t pp_nt = pir_inst_target_count(ppterm);
                for (uint32_t ti = 0u; ti < pp_nt; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ppterm, ti);
                    if (bt->target != p) continue;
                    if (bt->arg_count != pb->params.len) { all_known = false; break; }
                    int k = scfg_known_cond_on_edge(fn, cfg, &dom, pp, ti, cond_v);
                    if (k == 1)      has_true  = true;
                    else if (k == 0) has_false = true;
                    else             { all_known = false; break; }
                }
            }
            if (!all_known || !has_true || !has_false) continue;

            /* Collect live-out values defined in p (block params + non-terminator results). */
            PirValueId p_defs[8];
            uint32_t   n_p_defs = 0u;
            for (uint32_t pk = 0u; pk < pb->params.len; ++pk) p_defs[n_p_defs++] = pb->params.data[pk];
            for (uint32_t j = 0u; j + 1u < pb->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[pb->insts.data[j]];
                if (!pir_inst_is_dbg(ins) && ins->results[0] != PIR_INVALID_ID && n_p_defs < 8u) {
                    p_defs[n_p_defs++] = ins->results[0];
                }
            }
            PirValueId live_out[4];
            uint32_t   n_live_out = 0u;
            bool       lo_ok = true;
            for (uint32_t di = 0u; di < n_p_defs && lo_ok; ++di) {
                PirValueId dv = p_defs[di];
                bool used_out = false;
                for (uint32_t ob = 0u; ob < nb; ++ob) {
                    if (ob == p) continue;
                    if (pir_block_uses_val(fn, &fn->blocks.data[ob], dv)) {
                        if (ob == m || !cfg->reachable[ob]) { lo_ok = false; break; }
                        used_out = true;
                    }
                }
                if (!lo_ok) break;
                if (used_out) {
                    if (!pir_type_is_ssa(fn->values.data[dv].type) || n_live_out >= 4u) {
                        lo_ok = false;
                        break;
                    }
                    live_out[n_live_out++] = dv;
                }
            }
            if (!lo_ok) continue;
            if (n_live_out > 0u && pir_fn_has_returns_twice(mod, fn)) continue;

            /* Spill any live-out values of p to temp entry allocas before cloning p. */
            if (n_live_out > 0u) {
                PirType tptr = pir_type_scalar(PIR_SCALAR_PTR);
                uint32_t p_ln = fn->blocks.data[p].src_line;
                PirValueId slots[4];
                uint32_t   slot_aligns[4];
                PirType    slot_types[4];
                for (uint32_t li = 0u; li < n_live_out; ++li) {
                    PirValueId dv = live_out[li];
                    PirType dty = fn->values.data[dv].type;
                    uint32_t dbytes = pir_type_bits(dty, ptr_bytes) / 8u;
                    if (dbytes == 0u) dbytes = 1u;
                    uint32_t dalign = dbytes;
                    if (dalign > 16u) dalign = 16u;
                    if (target && dalign > pir_target_max_native_alloca_align(target)) {
                        dalign = pir_target_max_native_alloca_align(target);
                    }
                    if (dalign == 0u) dalign = 1u;

                    PirValueId av = pir_fn_new_val(mod, fn, "tkc_s", tptr, 0u, PIR_INVALID_ID, 0u);
                    PirInst al = pir_make_inst(PIR_OP_ALLOCA_PTR, tptr, fn->blocks.data[0].src_line, 0u);
                    al.imm_u64    = (uint64_t)dbytes;
                    al.align      = dalign;
                    al.results[0] = av;
                    PirInstId aiid = pir_block_insert_inst_at(fn, 0u, 0u, al);
                    fn->values.data[av].def_inst = aiid;

                    slots[li]       = av;
                    slot_aligns[li] = dalign;
                    slot_types[li]  = dty;

                    uint32_t ins_pos = 0u;
                    if (fn->values.data[dv].def_inst != PIR_INVALID_ID) {
                        const PirBlock *pb_s = &fn->blocks.data[p];
                        for (uint32_t j = 0u; j < pb_s->insts.len; ++j) {
                            if (pb_s->insts.data[j] == fn->values.data[dv].def_inst) {
                                ins_pos = j + 1u;
                                break;
                            }
                        }
                    }
                    PirInst st = pir_make_inst(PIR_OP_STORE, dty, p_ln, 0u);
                    st.align         = dalign;
                    st.operand_count = 2u;
                    st.operands      = pir_alloc_ops(mod, 2u);
                    st.operands[0]   = pir_op_val(dv, dty);
                    st.operands[1]   = pir_op_val(av, tptr);
                    pir_block_insert_inst_at(fn, p, ins_pos, st);
                }
                for (uint32_t ob = 0u; ob < nb; ++ob) {
                    if (ob == p || !cfg->reachable[ob]) continue;
                    for (uint32_t li = 0u; li < n_live_out; ++li) {
                        PirValueId dv = live_out[li];
                        if (!pir_block_uses_val(fn, &fn->blocks.data[ob], dv)) continue;
                        PirValueId lv = pir_fn_new_val(mod, fn, "tkc_l", slot_types[li],
                                                       ob, PIR_INVALID_ID, 0u);
                        PirInst ld = pir_make_inst(PIR_OP_LOAD, slot_types[li],
                                                   fn->blocks.data[ob].src_line, 0u);
                        ld.align         = slot_aligns[li];
                        ld.operand_count = 1u;
                        ld.operands      = pir_alloc_ops(mod, 1u);
                        ld.operands[0]   = pir_op_val(slots[li], tptr);
                        ld.results[0]    = lv;
                        PirInstId liid = pir_block_insert_inst_at(fn, ob, 0u, ld);
                        fn->values.data[lv].def_inst = liid;

                        PirBlock *bm = &fn->blocks.data[ob];
                        for (uint32_t j = 1u; j < bm->insts.len; ++j) {
                            PirInst *ins = &fn->insts.data[bm->insts.data[j]];
                            if (pir_inst_is_dbg(ins)) continue;
                            pir_ops_replace_val(ins->operands, ins->operand_count, dv, lv);
                            uint32_t nt2 = pir_inst_target_count(ins);
                            for (uint32_t ti = 0u; ti < nt2; ++ti) {
                                PirBranchTarget *bt2 = pir_inst_target(ins, ti);
                                pir_ops_replace_val(bt2->args, bt2->arg_count, dv, lv);
                            }
                        }
                    }
                }
            }

            /* Clone p -> p_true (with m_ti -> mt0) and point p's m_ti -> mt1. */
            PirBranchTarget mt0_copy = clone_branch_target(mod, fn->insts.data[mterm_id].targets[0]);
            PirBranchTarget mt1_copy = clone_branch_target(mod, fn->insts.data[mterm_id].targets[1]);
            PirBlockId p_true = pir_fn_new_block(mod, fn, "tkc_t", fn->blocks.data[p].src_line);

            uint32_t orig_nvals = fn->values.len;
            PirValueId *val_map = (PirValueId *)malloc((orig_nvals > 0u ? orig_nvals : 1u) * sizeof(PirValueId));
            if (!val_map) abort();
            for (uint32_t v = 0u; v < orig_nvals; ++v) val_map[v] = PIR_INVALID_ID;

            uint32_t p_np = fn->blocks.data[p].params.len;
            for (uint32_t pk = 0u; pk < p_np; ++pk) {
                PirValueId opv = fn->blocks.data[p].params.data[pk];
                PirType pty = fn->values.data[opv].type;
                PirValueId npv = pir_fn_new_val(mod, fn, "tkc_p", pty, p_true, PIR_INVALID_ID, pk);
                PIR_VEC_PUSH(&fn->blocks.data[p_true].params, npv);
                val_map[opv] = npv;
            }

            uint32_t p_len = fn->blocks.data[p].insts.len;
            for (uint32_t j = 0u; j < p_len; ++j) {
                PirInstId siid = fn->blocks.data[p].insts.data[j];
                PirInst orig = fn->insts.data[siid];
                if (pir_inst_is_dbg(&orig)) continue;
                PirInst ci = pir_clone_inst_remapped(mod, fn, p_true, &orig,
                                                     val_map, orig_nvals, NULL, 0u, "tkc");
                if (j + 1u == p_len) {
                    ci.targets[m_ti] = mt0_copy;
                }
                pir_fn_append_inst(fn, &fn->blocks.data[p_true].insts, ci);
            }
            free(val_map);

            PirInstId p_cur_tid = fn->blocks.data[p].insts.data[fn->blocks.data[p].insts.len - 1u];
            fn->insts.data[p_cur_tid].targets[m_ti] = mt1_copy;

            for (uint32_t pi = 0u; pi < cfg->preds[p].len; ++pi) {
                PirBlockId pp = cfg->preds[p].data[pi];
                PirBlock *ppb = &fn->blocks.data[pp];
                PirInstId ppt_id = ppb->insts.data[ppb->insts.len - 1u];
                PirInst *ppterm = &fn->insts.data[ppt_id];
                uint32_t pp_nt = pir_inst_target_count(ppterm);
                for (uint32_t ti = 0u; ti < pp_nt; ++ti) {
                    PirBranchTarget *bt = pir_inst_target(ppterm, ti);
                    if (bt->target == p &&
                        scfg_known_cond_on_edge(fn, cfg, &dom, pp, ti, cond_v) == 1) {
                        bt->target = p_true;
                    }
                }
            }

            if (n_live_out > 0u) {
                pir_opt_mem2reg_ex(mod, fn, target, true);
            }
            changed = true;
            break;
        }
    }

    if (dom_built) pir_dom_destroy(&dom);
    return changed;
}

typedef struct {
    PirValueId x;
    PirOpcode  op;
    uint64_t   k;
    uint32_t   bits;
} ScfgRangeCmp;

/* Extract a normalized integer constant comparison `op(x, k)` from a branch condition value. */
static bool scfg_extract_thread_cmp(const PirFunction *fn, PirValueId cond_v,
                                    bool invert, ScfgRangeCmp *out) {
    if (cond_v >= fn->values.len) return false;
    PirInstId cid = fn->values.data[cond_v].def_inst;
    if (cid == PIR_INVALID_ID || cid >= fn->insts.len) return false;
    const PirInst *c = &fn->insts.data[cid];
    if (c->op < PIR_OP_CMP_EQ || c->op > PIR_OP_CMP_GE_U || c->operand_count != 2u) return false;
    uint32_t bits = pir_scalar_int_bits(c->ty);
    if (bits != 8u && bits != 16u && bits != 32u && bits != 64u) return false;

    PirOpcode op = c->op;
    PirValueId x = PIR_INVALID_ID;
    uint64_t k = 0u;
    if (c->operands[0].kind == PIR_OPER_VAL && pir_op_const_int(fn, c->operands[1], &k)) {
        x = c->operands[0].u.val;
    } else if (c->operands[1].kind == PIR_OPER_VAL && pir_op_const_int(fn, c->operands[0], &k)) {
        if (!pir_cmp_swap(op, &op)) return false;
        x = c->operands[1].u.val;
    } else {
        return false;
    }
    if (invert && !pir_cmp_invert(op, &op)) return false;
    out->x    = x;
    out->op   = op;
    out->k    = k & pir_mask_bits(bits);
    out->bits = bits;
    return true;
}

/* Return 1 if integer predicate `op1(x, k1)` mathematically implies `op2(x, k2)` is true,
 * 0 if it implies `op2(x, k2)` is false, or -1 if indeterminate. */
static int scfg_range_implies(PirOpcode op1, uint64_t k1, PirOpcode op2, uint64_t k2,
                              uint32_t bits) {
    uint64_t umax = pir_mask_bits(bits);
    int64_t smin = (bits == 64u) ? INT64_MIN : -(int64_t)(UINT64_C(1) << (bits - 1u));
    int64_t smax = (bits == 64u) ? INT64_MAX :  (int64_t)((UINT64_C(1) << (bits - 1u)) - 1u);
    uint64_t u1 = k1 & umax;
    uint64_t u2 = k2 & umax;
    int64_t  s1 = pir_sext_bits(u1, bits);
    int64_t  s2 = pir_sext_bits(u2, bits);

    /* Direct NE/EQ identity first. */
    if (op1 == PIR_OP_CMP_NE) {
        if (op2 == PIR_OP_CMP_EQ && u1 == u2) return 0;
        if (op2 == PIR_OP_CMP_NE && u1 == u2) return 1;
    }

    bool has_u = false;
    uint64_t ulo = 0u, uhi = umax;
    bool has_s = false;
    int64_t slo = smin, shi = smax;

    if (op1 == PIR_OP_CMP_EQ) {
        has_u = true; ulo = u1; uhi = u1;
        has_s = true; slo = s1; shi = s1;
    } else if (op1 == PIR_OP_CMP_NE) {
        if (u1 == 0u)        { has_u = true; ulo = 1u; uhi = umax; }
        else if (u1 == umax) { has_u = true; ulo = 0u; uhi = umax - 1u; }
        if (s1 == smin)      { has_s = true; slo = smin + 1; shi = smax; }
        else if (s1 == smax) { has_s = true; slo = smin; shi = smax - 1; }
    } else if (op1 == PIR_OP_CMP_LT_U) {
        if (u1 == 0u) return -1;
        has_u = true; ulo = 0u; uhi = u1 - 1u;
    } else if (op1 == PIR_OP_CMP_LE_U) {
        has_u = true; ulo = 0u; uhi = u1;
    } else if (op1 == PIR_OP_CMP_GT_U) {
        if (u1 == umax) return -1;
        has_u = true; ulo = u1 + 1u; uhi = umax;
    } else if (op1 == PIR_OP_CMP_GE_U) {
        has_u = true; ulo = u1; uhi = umax;
    } else if (op1 == PIR_OP_CMP_LT_S) {
        if (s1 == smin) return -1;
        has_s = true; slo = smin; shi = s1 - 1;
    } else if (op1 == PIR_OP_CMP_LE_S) {
        has_s = true; slo = smin; shi = s1;
    } else if (op1 == PIR_OP_CMP_GT_S) {
        if (s1 == smax) return -1;
        has_s = true; slo = s1 + 1; shi = smax;
    } else if (op1 == PIR_OP_CMP_GE_S) {
        has_s = true; slo = s1; shi = smax;
    } else {
        return -1;
    }

    /* Sound cross-domain bridge when non-negative in both interpretations. */
    if (!has_u && has_s && slo >= 0) {
        has_u = true;
        ulo = (uint64_t)slo;
        uhi = (uint64_t)shi;
    }
    if (!has_s && has_u && uhi <= (uint64_t)smax) {
        has_s = true;
        slo = (int64_t)ulo;
        shi = (int64_t)uhi;
    }

    if (has_u) {
        if (op2 == PIR_OP_CMP_EQ) {
            if (ulo == uhi && ulo == u2) return 1;
            if (u2 < ulo || u2 > uhi)    return 0;
        } else if (op2 == PIR_OP_CMP_NE) {
            if (u2 < ulo || u2 > uhi)    return 1;
            if (ulo == uhi && ulo == u2) return 0;
        } else if (op2 == PIR_OP_CMP_LT_U) {
            if (uhi < u2)  return 1;
            if (ulo >= u2) return 0;
        } else if (op2 == PIR_OP_CMP_LE_U) {
            if (uhi <= u2) return 1;
            if (ulo > u2)  return 0;
        } else if (op2 == PIR_OP_CMP_GT_U) {
            if (ulo > u2)  return 1;
            if (uhi <= u2) return 0;
        } else if (op2 == PIR_OP_CMP_GE_U) {
            if (ulo >= u2) return 1;
            if (uhi < u2)  return 0;
        }
    }
    if (has_s) {
        if (op2 == PIR_OP_CMP_EQ) {
            if (slo == shi && slo == s2) return 1;
            if (s2 < slo || s2 > shi)    return 0;
        } else if (op2 == PIR_OP_CMP_NE) {
            if (s2 < slo || s2 > shi)    return 1;
            if (slo == shi && slo == s2) return 0;
        } else if (op2 == PIR_OP_CMP_LT_S) {
            if (shi < s2)  return 1;
            if (slo >= s2) return 0;
        } else if (op2 == PIR_OP_CMP_LE_S) {
            if (shi <= s2) return 1;
            if (slo > s2)  return 0;
        } else if (op2 == PIR_OP_CMP_GT_S) {
            if (slo > s2)  return 1;
            if (shi <= s2) return 0;
        } else if (op2 == PIR_OP_CMP_GE_S) {
            if (slo >= s2) return 1;
            if (shi < s2)  return 0;
        }
    }
    return -1;
}

/* Check whether the CFG edge (p, ti) is dominated by an earlier integer range branch on `x`
 * that mathematically determines `q_op(x, q_k)` (returning 1=true, 0=false, -1=unknown). */
static int scfg_implied_range_on_edge(const PirFunction *fn, const PirCfg *cfg,
                                      const PirDom *dom, PirBlockId p, uint32_t ti,
                                      PirValueId x, PirOpcode q_op, uint64_t q_k,
                                      uint32_t q_bits) {
    const PirBlock *pb = &fn->blocks.data[p];
    if (pb->insts.len == 0u) return -1;
    const PirInst *pterm = &fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
    if (pterm->op == PIR_OP_BR && pterm->operands[0].kind == PIR_OPER_VAL &&
        pterm->targets[0].target != pterm->targets[1].target) {
        ScfgRangeCmp fact;
        if (scfg_extract_thread_cmp(fn, pterm->operands[0].u.val, ti == 1u, &fact) &&
            fact.x == x && fact.bits == q_bits) {
            int res = scfg_range_implies(fact.op, fact.k, q_op, q_k, q_bits);
            if (res >= 0) return res;
        }
    }
    PirBlockId cur = p;
    for (uint32_t steps = 0u; steps < 6u && cur != PIR_INVALID_ID && cur != 0u; ++steps) {
        PirBlockId idom = dom->idom[cur];
        if (idom == PIR_INVALID_ID || idom == cur) break;
        const PirBlock *db = &fn->blocks.data[idom];
        if (db->insts.len > 0u) {
            const PirInst *dt = &fn->insts.data[db->insts.data[db->insts.len - 1u]];
            if (dt->op == PIR_OP_BR && dt->operands[0].kind == PIR_OPER_VAL &&
                dt->targets[0].target != dt->targets[1].target &&
                cfg->preds[cur].len == 1u) {
                bool matched_t = (dt->targets[0].target == cur);
                bool matched_f = (dt->targets[1].target == cur);
                if (matched_t != matched_f) {
                    ScfgRangeCmp fact;
                    if (scfg_extract_thread_cmp(fn, dt->operands[0].u.val, matched_f, &fact) &&
                        fact.x == x && fact.bits == q_bits) {
                        int res = scfg_range_implies(fact.op, fact.k, q_op, q_k, q_bits);
                        if (res >= 0) return res;
                    }
                }
            }
        }
        cur = idom;
    }
    return -1;
}

/* Jump-thread implied integer range checks across pure merge/test blocks (e.g. zlib
 * `deflate_slow`: `lookahead >= 262` on edge A->M implies `lookahead >= 3` in M, and
 * general C/Ada/F77 range checks). Handles both 0-param and <=8-param merge blocks
 * with <=6 pure non-terminator instructions while preserving strict SSA dominance. */
static bool thread_implied_range_branches(PirModule *mod, PirFunction *fn, const PirCfg *cfg) {
    bool changed = false;
    PirDom dom;
    bool dom_built = false;
    uint32_t *use_counts = NULL;
    uint32_t uc_nvals = fn->values.len;

    for (uint32_t m = 1u; m < fn->blocks.len; ++m) {
        if (!cfg->reachable[m]) continue;
        if (cfg_block_is_loop_header(cfg, m)) continue;
        const PirBlock *mb = &fn->blocks.data[m];
        uint32_t nparams = mb->params.len;
        uint32_t mb_real = pir_block_non_dbg_count(fn, mb);
        if (nparams > 8u || mb->insts.len == 0u || mb_real == 0u || mb_real > 7u) continue;
        PirInstId mterm_id = mb->insts.data[mb->insts.len - 1u];
        const PirInst *mterm = &fn->insts.data[mterm_id];
        if (mterm->op != PIR_OP_BR || mterm->operands[0].kind != PIR_OPER_VAL) continue;
        PirBlockId t0 = mterm->targets[0].target;
        PirBlockId t1 = mterm->targets[1].target;
        if (t0 == m || t1 == m || t0 == t1 || t0 == 0u || t1 == 0u) continue;

        ScfgRangeCmp q;
        if (!scfg_extract_thread_cmp(fn, mterm->operands[0].u.val, false, &q)) continue;

        /* Unwrap optional COPY of a block param inside m. */
        PirValueId qx = q.x;
        if (qx < fn->values.len && fn->values.data[qx].def_block == m &&
            fn->values.data[qx].def_inst != PIR_INVALID_ID) {
            const PirInst *qx_ins = &fn->insts.data[fn->values.data[qx].def_inst];
            if (qx_ins->op == PIR_OP_COPY && qx_ins->operand_count == 1u &&
                qx_ins->operands[0].kind == PIR_OPER_VAL) {
                qx = qx_ins->operands[0].u.val;
            }
        }
        uint32_t qx_pidx = UINT32_MAX;
        for (uint32_t pk = 0u; pk < nparams; ++pk) {
            if (mb->params.data[pk] == qx) {
                qx_pidx = pk;
                break;
            }
        }
        if (qx_pidx == UINT32_MAX && qx < fn->values.len && fn->values.data[qx].def_block == m) {
            continue; /* Computed from non-param inst in m; cannot resolve from incoming edge. */
        }

        /* All non-terminator instructions in m must be pure and side-effect-free. */
        PirValueId mres[6];
        uint32_t nres = 0u;
        bool m_pure = true;
        for (uint32_t j = 0u; j + 1u < mb->insts.len; ++j) {
            const PirInst *mi = &fn->insts.data[mb->insts.data[j]];
            if (pir_inst_is_dbg(mi)) continue;
            uint32_t eff = pir_inst_effects(mod, fn, mi);
            if ((eff & PIR_EFF_PURE_HOISTABLE) == 0u ||
                (eff & (PIR_EFF_MAY_TRAP | PIR_EFF_MAY_READ_MEM |
                        PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER |
                        PIR_EFF_REAL_CALL)) != 0u ||
                mi->results[1] != PIR_INVALID_ID) {
                m_pure = false;
                break;
            }
            if (mi->results[0] != PIR_INVALID_ID) {
                if (nres >= 6u) { m_pure = false; break; }
                mres[nres++] = mi->results[0];
            }
        }
        if (!m_pure) continue;

        if (!dom_built) {
            pir_dom_build(&dom, cfg);
            dom_built = true;
        }

        /* Probe incoming edges to see which successor sides (0 / 1) are implied. */
        bool want_side[2] = { false, false };
        for (uint32_t pi = 0u; pi < cfg->preds[m].len; ++pi) {
            PirBlockId pb = cfg->preds[m].data[pi];
            if (pb == m || !cfg->reachable[pb]) continue;
            const PirBlock *pblk = &fn->blocks.data[pb];
            if (pblk->insts.len == 0u) continue;
            const PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
            uint32_t ntg = (pterm->op == PIR_OP_JMP) ? 1u : (pterm->op == PIR_OP_BR) ? 2u : 0u;
            for (uint32_t ti = 0u; ti < ntg; ++ti) {
                const PirBranchTarget *bt = &pterm->targets[ti];
                if (bt->target != m || bt->arg_count != nparams) continue;
                int known = -1;
                if (qx_pidx != UINT32_MAX) {
                    PirOperand in_op = bt->args[qx_pidx];
                    uint64_t cv = 0u;
                    if (pir_op_const_int(fn, in_op, &cv)) {
                        uint64_t cres = 0u;
                        if (pir_eval_int_cmp_u64(q.op, cv & pir_mask_bits(q.bits), q.k, q.bits, &cres)) {
                            known = (cres != 0u) ? 1 : 0;
                        }
                    } else if (in_op.kind == PIR_OPER_VAL) {
                        known = scfg_implied_range_on_edge(fn, cfg, &dom, pb, ti,
                                                           in_op.u.val, q.op, q.k, q.bits);
                    }
                } else {
                    known = scfg_implied_range_on_edge(fn, cfg, &dom, pb, ti,
                                                       qx, q.op, q.k, q.bits);
                }
                if (known >= 0) {
                    want_side[(known == 1) ? 0 : 1] = true;
                }
            }
        }
        if (!want_side[0] && !want_side[1]) continue;

        /* Verify non-terminator inst results in m never escape outside m. */
        if (!use_counts) {
            use_counts = pir_fn_build_use_counts(fn);
        }
        bool res_escaped = false;
        for (uint32_t k = 0u; k < nres; ++k) {
            PirValueId rv = mres[k];
            if (rv >= uc_nvals || use_counts[rv] != scfg_count_uses_in_block(fn, mb, rv)) {
                res_escaped = true;
                break;
            }
        }
        if (res_escaped) continue;

        /* Check whether each wanted side's target args reference any inst result of m
         * (if so, we'll clone m's pure insts onto the threaded edge). */
        bool side_needs_clone[2] = { false, false };
        for (int s = 0; s < 2; ++s) {
            if (!want_side[s]) continue;
            for (uint32_t k = 0u; k < nres; ++k) {
                if (pir_ops_contain_val(mterm->targets[s].args, mterm->targets[s].arg_count, mres[k])) {
                    side_needs_clone[s] = true;
                    break;
                }
            }
        }

        /* Check external uses of m's block parameters and promote onto sole-pred targets. */
        bool param_ext[8] = { false, false, false, false, false, false, false, false };
        bool used_in_t[2][8];
        memset(used_in_t, 0, sizeof(used_in_t));
        bool any_param_ext = false;
        for (uint32_t pk = 0u; pk < nparams; ++pk) {
            PirValueId pv = mb->params.data[pk];
            if (pv >= uc_nvals || use_counts[pv] != scfg_count_uses_in_block(fn, mb, pv)) {
                param_ext[pk] = true;
                any_param_ext = true;
            }
        }
        bool sole_t[2];
        sole_t[0] = (t0 < cfg->num_blocks && cfg->preds[t0].len == 1u && cfg->preds[t0].data[0] == m);
        sole_t[1] = (t1 < cfg->num_blocks && cfg->preds[t1].len == 1u && cfg->preds[t1].data[0] == m);

        bool p_escaped = false;
        if (any_param_ext) {
            if (!sole_t[0] && !sole_t[1]) {
                p_escaped = true;
            } else {
                for (uint32_t ob = 0u; ob < fn->blocks.len && !p_escaped; ++ob) {
                    if (!cfg->reachable[ob] || ob == m) continue;
                    const PirBlock *oblk = &fn->blocks.data[ob];
                    for (uint32_t j = 0u; j < oblk->insts.len && !p_escaped; ++j) {
                        const PirInst *oins = &fn->insts.data[oblk->insts.data[j]];
                        if (pir_inst_is_dbg(oins)) continue;
                        for (uint32_t pk = 0u; pk < nparams; ++pk) {
                            if (!param_ext[pk]) continue;
                            if (pir_inst_uses_val(oins, mb->params.data[pk])) {
                                bool in0 = sole_t[0] && pir_dom_dominates(&dom, t0, ob);
                                bool in1 = sole_t[1] && pir_dom_dominates(&dom, t1, ob);
                                if (in0)      used_in_t[0][pk] = true;
                                else if (in1) used_in_t[1][pk] = true;
                                else {
                                    p_escaped = true;
                                    break;
                                }
                            }
                        }
                    }
                }
            }
        }
        if (p_escaped) continue;

        PirBlockId tsides[2] = { t0, t1 };
        uint32_t promo_cnt[2] = { 0u, 0u };
        for (int s = 0; s < 2; ++s) {
            if (!want_side[s]) continue;
            for (uint32_t pk = 0u; pk < nparams; ++pk) {
                if (used_in_t[s][pk]) promo_cnt[s]++;
            }
            if (promo_cnt[s] > 0u) {
                if (!sole_t[s] || fn->blocks.data[tsides[s]].params.len + promo_cnt[s] > 16u) {
                    want_side[s] = false;
                }
            }
        }
        if (!want_side[0] && !want_side[1]) continue;

        /* Promote externally-used params onto sole-pred targets being threaded to. */
        for (int s = 0; s < 2; ++s) {
            if (!want_side[s] || promo_cnt[s] == 0u) continue;
            PirBlockId dst_b = tsides[s];
            uint32_t old_ac = fn->insts.data[mterm_id].targets[s].arg_count;
            PirOperand *na = pir_alloc_ops(mod, old_ac + promo_cnt[s]);
            if (old_ac > 0u && fn->insts.data[mterm_id].targets[s].args) {
                memcpy(na, fn->insts.data[mterm_id].targets[s].args, (size_t)old_ac * sizeof(PirOperand));
            }
            uint32_t slot = old_ac;
            for (uint32_t pk = 0u; pk < nparams; ++pk) {
                if (!used_in_t[s][pk]) continue;
                PirValueId pv = fn->blocks.data[m].params.data[pk];
                PirType pty   = fn->values.data[pv].type;
                PirValueId np = pir_fn_new_val(mod, fn, "thrp", pty, dst_b, PIR_INVALID_ID,
                                               fn->blocks.data[dst_b].params.len);
                PIR_VEC_PUSH(&fn->blocks.data[dst_b].params, np);
                na[slot++] = pir_op_val(pv, pty);
                for (uint32_t ob = 0u; ob < fn->blocks.len; ++ob) {
                    if (cfg->reachable[ob] && pir_dom_dominates(&dom, dst_b, ob)) {
                        replace_val_in_block(fn, ob, pv, np);
                    }
                }
            }
            fn->insts.data[mterm_id].targets[s].args      = na;
            fn->insts.data[mterm_id].targets[s].arg_count = old_ac + promo_cnt[s];
        }

        /* Thread qualifying incoming edges of m. */
        PirValueId m_params_snap[8];
        for (uint32_t pk = 0u; pk < nparams; ++pk) {
            m_params_snap[pk] = fn->blocks.data[m].params.data[pk];
        }
        uint32_t m_non_term = fn->blocks.data[m].insts.len - 1u;
        PirInstId m_insts_snap[16];
        bool can_snap = (m_non_term <= 16u);
        if (can_snap) {
            for (uint32_t j = 0u; j < m_non_term; ++j) {
                m_insts_snap[j] = fn->blocks.data[m].insts.data[j];
            }
        }
        uint32_t m_line = fn->blocks.data[m].src_line;

        bool m_changed = false;
        for (uint32_t pi = 0u; pi < cfg->preds[m].len; ++pi) {
            PirBlockId pb = cfg->preds[m].data[pi];
            if (pb == m || !cfg->reachable[pb]) continue;
            if (fn->blocks.data[pb].insts.len == 0u) continue;
            PirInstId pt_id = fn->blocks.data[pb].insts.data[fn->blocks.data[pb].insts.len - 1u];
            PirOpcode pop = fn->insts.data[pt_id].op;
            uint32_t ntg = (pop == PIR_OP_JMP) ? 1u : (pop == PIR_OP_BR) ? 2u : 0u;
            for (uint32_t ti = 0u; ti < ntg; ++ti) {
                PirBranchTarget bt_snap = fn->insts.data[pt_id].targets[ti];
                if (bt_snap.target != m || bt_snap.arg_count != nparams) continue;
                int known = -1;
                if (qx_pidx != UINT32_MAX) {
                    PirOperand in_op = bt_snap.args[qx_pidx];
                    uint64_t cv = 0u;
                    if (pir_op_const_int(fn, in_op, &cv)) {
                        uint64_t cres = 0u;
                        if (pir_eval_int_cmp_u64(q.op, cv & pir_mask_bits(q.bits), q.k, q.bits, &cres)) {
                            known = (cres != 0u) ? 1 : 0;
                        }
                    } else if (in_op.kind == PIR_OPER_VAL) {
                        known = scfg_implied_range_on_edge(fn, cfg, &dom, pb, ti,
                                                           in_op.u.val, q.op, q.k, q.bits);
                    }
                } else {
                    known = scfg_implied_range_on_edge(fn, cfg, &dom, pb, ti,
                                                       qx, q.op, q.k, q.bits);
                }
                if (known < 0) continue;
                int side = (known == 1) ? 0 : 1;
                if (!want_side[side]) continue;

                if (!side_needs_clone[side]) {
                    const PirBranchTarget *dst = &fn->insts.data[mterm_id].targets[side];
                    PirBranchTarget rep = subst_branch_target_params(
                        mod, dst, m_params_snap, nparams, bt_snap.args);
                    fn->insts.data[pt_id].targets[ti] = rep;
                    m_changed = true;
                    changed   = true;
                } else if (can_snap) {
                    /* Clone m's <=6 pure instructions onto a dedicated trampoline block (for BR)
                     * or directly before pb's JMP terminator, then jump to remapped dst. */
                    PirBlockId clone_dst = pb;
                    if (pop == PIR_OP_BR) {
                        clone_dst = pir_fn_new_block(mod, fn, "thrr", m_line);
                        fn->insts.data[pt_id].targets[ti].target    = clone_dst;
                        fn->insts.data[pt_id].targets[ti].args      = NULL;
                        fn->insts.data[pt_id].targets[ti].arg_count = 0u;
                    } else {
                        fn->blocks.data[pb].insts.len--;
                    }
                    PirValueId orig_v[6], new_v[6];
                    uint32_t nv_map = 0u;
                    for (uint32_t j = 0u; j < m_non_term; ++j) {
                        PirInst orig = fn->insts.data[m_insts_snap[j]];
                        if (pir_inst_is_dbg(&orig)) continue;
                        PirInst ci = orig;
                        pir_inst_clear_spec_flags(&ci);
                        if (orig.operand_count > 0u) {
                            ci.operands = pir_alloc_ops(mod, orig.operand_count);
                            for (uint32_t ok = 0u; ok < orig.operand_count; ++ok) {
                                PirOperand op = orig.operands[ok];
                                if (op.kind == PIR_OPER_VAL) {
                                    bool mapped = false;
                                    for (uint32_t pk = 0u; pk < nparams; ++pk) {
                                        if (op.u.val == m_params_snap[pk]) {
                                            op = bt_snap.args[pk];
                                            mapped = true;
                                            break;
                                        }
                                    }
                                    if (!mapped) {
                                        op = remap_small_op(op, orig_v, new_v, nv_map);
                                    }
                                }
                                ci.operands[ok] = op;
                            }
                        } else {
                            ci.operands = NULL;
                        }
                        if (orig.results[0] != PIR_INVALID_ID) {
                            PirType rty = fn->values.data[orig.results[0]].type;
                            PirValueId rv = pir_fn_new_val(mod, fn, "thrc", rty, clone_dst, PIR_INVALID_ID, 0u);
                            if (nv_map < 6u) {
                                orig_v[nv_map] = orig.results[0];
                                new_v[nv_map]  = rv;
                                nv_map++;
                            }
                            ci.results[0] = rv;
                        }
                        ci.results[1] = PIR_INVALID_ID;
                        pir_fn_append_inst(fn, &fn->blocks.data[clone_dst].insts, ci);
                    }
                    const PirBranchTarget *dst = &fn->insts.data[mterm_id].targets[side];
                    PirBranchTarget rep = clone_branch_target(mod, *dst);
                    for (uint32_t ak = 0u; ak < rep.arg_count; ++ak) {
                        PirOperand a = rep.args[ak];
                        if (a.kind == PIR_OPER_VAL) {
                            bool mapped = false;
                            for (uint32_t pk = 0u; pk < nparams; ++pk) {
                                if (a.u.val == m_params_snap[pk]) {
                                    a = bt_snap.args[pk];
                                    mapped = true;
                                    break;
                                }
                            }
                            if (!mapped) {
                                a = remap_small_op(a, orig_v, new_v, nv_map);
                            }
                        }
                        rep.args[ak] = a;
                    }
                    PirInst nj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), m_line, 0u);
                    nj.targets[0] = rep;
                    pir_fn_append_inst(fn, &fn->blocks.data[clone_dst].insts, nj);
                    m_changed = true;
                    changed   = true;
                    if (pop == PIR_OP_JMP) break;
                }
            }
            if (m_changed && fn->blocks.len != cfg->num_blocks) break;
        }
        if (m_changed) break; /* Rebuild CFG/dom cleanly before threading further blocks. */
    }

    free(use_counts);
    if (dom_built) pir_dom_destroy(&dom);
    return changed;
}

/* Lower external C abs/labs/llabs calls into canonical LIR
 *   %neg = sub.<ty> 0, %x
 *   %lt  = cmp.lt.s.<ty> %x, 0
 *   %res = select.<ty> %lt, %neg, %x
 * (valid LIR across all targets + --interp; matches arm64/x64 scalar cneg/cmov AND
 *  loop_vec/slp_vec + isel VABS/VPABSD vectorization, e.g. PNG Paeth filter). */
static bool lower_stdlib_abs_calls(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    uint32_t max_bits = (target && target->caps.max_int_bits > 0u) ? target->caps.max_int_bits : 64u;
    bool changed = false;
    PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        for (uint32_t j = 0u; j < fn->blocks.data[b].insts.len; ++j) {
            PirInstId iid = fn->blocks.data[b].insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if (ins->op != PIR_OP_CALL || ins->operand_count != 2u ||
                ins->sig_id != PIR_INVALID_ID || ins->unwind_lpad_id != 0u ||
                ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID ||
                ins->operands[0].kind != PIR_OPER_SYM || !ins->operands[0].u.sym.is_func ||
                ins->operands[0].u.sym.offset != 0 ||
                ins->operands[0].u.sym.id >= mod->funcs.len) {
                continue;
            }
            const PirFunction *callee = &mod->funcs.data[ins->operands[0].u.sym.id];
            if (callee->is_defined || callee->is_weak_extern ||
                callee->cc != PIR_CC_C || callee->is_variadic ||
                callee->cabi_ret.kind != PIR_CABI_RET_NONE ||
                callee->param_count != 1u ||
                callee->params[0].abi_kind != PIR_PARAM_NORMAL ||
                pir_fn_ret_count(callee) != 1u || !callee->name) {
                continue;
            }
            PirType rty = callee->ret_type;
            PirValueId res_v = ins->results[0];
            if (!pir_type_eq(rty, callee->params[0].type) ||
                !pir_type_eq(ins->ty, rty) ||
                res_v >= fn->values.len ||
                !pir_type_eq(fn->values.data[res_v].type, rty)) {
                continue;
            }
            uint32_t rbits = pir_scalar_int_bits(rty);
            if (rbits == 0u || rbits > max_bits) continue;
            bool is_abs = (strcmp(callee->name, "abs") == 0 && rbits == 32u) ||
                          (strcmp(callee->name, "labs") == 0 && (rbits == 32u || rbits == 64u)) ||
                          (strcmp(callee->name, "llabs") == 0 && rbits == 64u);
            if (!is_abs) continue;

            PirOperand arg = ins->operands[1];
            pir_op_strip_call_meta(&arg);
            arg.has_explicit_type = false;
            if (arg.kind == PIR_OPER_VAL) {
                if (arg.u.val >= fn->values.len ||
                    !pir_type_eq(fn->values.data[arg.u.val].type, rty)) {
                    continue;
                }
                arg.type = rty;
            } else if (arg.kind == PIR_OPER_IMM_INT || arg.kind == PIR_OPER_UNDEF) {
                arg.type = rty;
            } else {
                continue;
            }

            uint32_t ln = ins->src_line;
            uint32_t lc = ins->loc_idx;

            PirValueId neg_v = pir_fn_new_val(mod, fn, "absn", rty, b, PIR_INVALID_ID, 0u);
            PirInst neg_i = pir_make_inst(PIR_OP_SUB, rty, ln, lc);
            neg_i.operand_count = 2u;
            neg_i.operands      = pir_alloc_ops(mod, 2u);
            neg_i.operands[0]   = pir_op_imm_i(0u, false, rty);
            neg_i.operands[1]   = arg;
            neg_i.results[0]    = neg_v;

            PirValueId lt_v = pir_fn_new_val(mod, fn, "absc", i8_ty, b, PIR_INVALID_ID, 0u);
            PirInst lt_i = pir_make_inst(PIR_OP_CMP_LT_S, rty, ln, lc);
            lt_i.operand_count = 2u;
            lt_i.operands      = pir_alloc_ops(mod, 2u);
            lt_i.operands[0]   = arg;
            lt_i.operands[1]   = pir_op_imm_i(0u, false, rty);
            lt_i.results[0]    = lt_v;

            PirInst sel_i = pir_make_inst(PIR_OP_SELECT, rty, ln, lc);
            sel_i.operand_count = 3u;
            sel_i.operands      = pir_alloc_ops(mod, 3u);
            sel_i.operands[0]   = pir_op_val(lt_v, i8_ty);
            sel_i.operands[1]   = pir_op_val(neg_v, rty);
            sel_i.operands[2]   = arg;
            sel_i.results[0]    = res_v;
            fn->insts.data[iid] = sel_i;

            pir_block_insert_inst_at(fn, b, j, neg_i);
            pir_block_insert_inst_at(fn, b, j + 1u, lt_i);
            j += 2u;
            changed = true;
        }
    }
    return changed;
}

/* Sink pure exit-only ptr_add/add/sub instructions (and clone const-offset ptr_adds whose
 * only other uses in B are load/store addresses, unlocking free [base, #imm] folding) off a
 * hot loop-fallthrough block B onto a tiny stub on the cold loop-exit edge B -> exit_blk.
 * Eliminates speculative `add ptr, #k` per byte in unrolled scanners (yyjson, zlib). */
static bool sink_loop_exit_edge_insts(PirModule *mod, PirFunction *fn, const PirCfg *cfg,
                                      uint32_t *stubs_created) {
    if (*stubs_created >= 32u || !pir_cfg_has_backedge(cfg)) return false;

    /* Fast pre-filter: require at least one reachable BR with non-empty exit args. */
    bool has_cand_br = false;
    for (uint32_t b = 1u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len < 2u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        if (term->op == PIR_OP_BR &&
            (term->targets[0].arg_count > 0u || term->targets[1].arg_count > 0u)) {
            has_cand_br = true;
            break;
        }
    }
    if (!has_cand_br) return false;

    PirDom dom;
    PirLoopInfo li;
    pir_dom_build(&dom, cfg);
    pir_loops_build(&li, cfg, &dom);
    if (li.loops.len == 0u) {
        pir_loops_destroy(&li);
        pir_dom_destroy(&dom);
        return false;
    }

    uint32_t *use_counts = pir_fn_build_use_counts(fn);
    uint32_t uc_nvals = fn->values.len;
    const uint32_t trap_mask = PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U;
    bool changed = false;

    for (uint32_t b = 1u; b < fn->blocks.len && !changed; ++b) {
        if (!cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len < 2u) continue;
        PirInstId term_id = blk->insts.data[blk->insts.len - 1u];
        const PirInst *term = &fn->insts.data[term_id];
        if (term->op != PIR_OP_BR) continue;

        PirBlockId t0 = term->targets[0].target;
        PirBlockId t1 = term->targets[1].target;
        if (t0 == t1 || t0 >= fn->blocks.len || t1 >= fn->blocks.len) continue;

        /* Determine if one edge exits a loop L while the other stays inside L. */
        uint32_t exit_ti = UINT32_MAX;
        for (uint32_t lidx = 0u; lidx < li.loops.len; ++lidx) {
            const PirLoop *lp = &li.loops.data[lidx];
            if (b >= lp->num_blocks || !lp->in_loop[b]) continue;
            bool t0_in = (t0 < lp->num_blocks && lp->in_loop[t0]);
            bool t1_in = (t1 < lp->num_blocks && lp->in_loop[t1]);
            if (t0_in != t1_in) {
                exit_ti = t0_in ? 1u : 0u;
                break;
            }
        }
        if (exit_ti == UINT32_MAX) continue;

        uint32_t fall_ti = 1u - exit_ti;
        const PirBranchTarget *exit_bt = &term->targets[exit_ti];
        const PirBranchTarget *fall_bt = &term->targets[fall_ti];
        if (exit_bt->arg_count == 0u || exit_bt->target == b || exit_bt->target == 0u) continue;

        typedef struct {
            uint32_t  pos;
            PirInstId iid;
            PirValueId val;
            bool      clone_pa;
        } ExitSinkCand;
        ExitSinkCand cands[4];
        uint32_t ncands = 0u;

        for (uint32_t j = 0u; j + 1u < blk->insts.len && ncands < 4u; ++j) {
            PirInstId iid = blk->insts.data[j];
            const PirInst *ins = &fn->insts.data[iid];
            if ((ins->op != PIR_OP_PTR_ADD && ins->op != PIR_OP_ADD && ins->op != PIR_OP_SUB) ||
                ins->operand_count != 2u ||
                (ins->flags & trap_mask) != 0u ||
                ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) {
                continue;
            }
            PirValueId v = ins->results[0];
            if (v >= uc_nvals || use_counts[v] == 0u) continue;

            uint32_t exit_uses = 0u;
            for (uint32_t a = 0u; a < exit_bt->arg_count; ++a) {
                if (exit_bt->args[a].kind == PIR_OPER_VAL && exit_bt->args[a].u.val == v) {
                    exit_uses++;
                }
            }
            if (exit_uses == 0u) continue;
            if (term->operands[0].kind == PIR_OPER_VAL && term->operands[0].u.val == v) continue;
            if (pir_ops_contain_val(fall_bt->args, fall_bt->arg_count, v)) continue;

            if (use_counts[v] == exit_uses) {
                /* Mode 1: solely used as exit edge argument -> move to exit stub. */
                cands[ncands].pos      = j;
                cands[ncands].iid      = iid;
                cands[ncands].val      = v;
                cands[ncands].clone_pa = false;
                ncands++;
            } else if (ins->op == PIR_OP_PTR_ADD && ins->operands[1].kind == PIR_OPER_IMM_INT) {
                /* Mode 2: const-offset ptr_add used ONLY by load/store addr in B + exit edge ->
                 * clone into stub so B's ptr_add folds into [base, #imm] addressing mode. */
                uint32_t ibits = pir_scalar_int_bits(ins->ty);
                if (ibits == 0u) continue;
                uint64_t imm_u = 0u;
                if (!pir_op_const_int(fn, ins->operands[1], &imm_u)) continue;
                int64_t off_s = pir_sext_bits(imm_u & pir_mask_bits(ibits), ibits);
                if (off_s < -256 || off_s > 4095) continue;

                uint32_t mem_uses = 0u;
                bool other_use = false;
                for (uint32_t u = j + 1u; u + 1u < blk->insts.len && !other_use; ++u) {
                    const PirInst *ui = &fn->insts.data[blk->insts.data[u]];
                    if (pir_inst_is_dbg(ui)) continue;
                    for (uint32_t oi = 0u; oi < ui->operand_count; ++oi) {
                        if (ui->operands[oi].kind == PIR_OPER_VAL && ui->operands[oi].u.val == v) {
                            bool is_mem_addr = (ui->op == PIR_OP_LOAD && oi == 0u) ||
                                               (ui->op == PIR_OP_STORE && oi == 1u);
                            if (is_mem_addr) mem_uses++;
                            else             other_use = true;
                        }
                    }
                }
                if (!other_use && mem_uses >= 1u && use_counts[v] == exit_uses + mem_uses) {
                    cands[ncands].pos      = j;
                    cands[ncands].iid      = iid;
                    cands[ncands].val      = v;
                    cands[ncands].clone_pa = true;
                    ncands++;
                }
            }
        }
        if (ncands == 0u) continue;

        /* Create tiny cold exit stub block and move/clone candidates into it. */
        uint32_t sline = term->src_line;
        uint32_t sloc  = term->loc_idx;
        PirBranchTarget exit_copy = clone_branch_target(mod, *exit_bt);
        PirBlockId stub = pir_fn_new_block(mod, fn, "exsink", sline);

        for (uint32_t c = 0u; c < ncands; ++c) {
            if (!cands[c].clone_pa) {
                PirInstId iid = cands[c].iid;
                PirValueId v  = cands[c].val;
                PIR_VEC_PUSH(&fn->blocks.data[stub].insts, iid);
                fn->values.data[v].def_block = stub;
            } else {
                PirInst orig = fn->insts.data[cands[c].iid];
                PirType pty  = fn->values.data[cands[c].val].type;
                PirValueId nv = pir_fn_new_val(mod, fn, "ex_pa", pty, stub, PIR_INVALID_ID, 0u);
                PirInst ni = pir_make_inst(PIR_OP_PTR_ADD, orig.ty, orig.src_line, orig.loc_idx);
                ni.operand_count = 2u;
                ni.operands      = pir_alloc_ops(mod, 2u);
                ni.operands[0]   = orig.operands[0];
                ni.operands[1]   = orig.operands[1];
                ni.results[0]    = nv;
                pir_fn_append_inst(fn, &fn->blocks.data[stub].insts, ni);
                for (uint32_t a = 0u; a < exit_copy.arg_count; ++a) {
                    if (exit_copy.args[a].kind == PIR_OPER_VAL &&
                        exit_copy.args[a].u.val == cands[c].val) {
                        exit_copy.args[a].u.val = nv;
                    }
                }
            }
        }

        /* Compact moved instructions out of block b. */
        PirInstIdVec *blist = &fn->blocks.data[b].insts;
        uint32_t dst_j = 0u;
        for (uint32_t j = 0u; j < blist->len; ++j) {
            bool moved = false;
            for (uint32_t c = 0u; c < ncands; ++c) {
                if (!cands[c].clone_pa && blist->data[j] == cands[c].iid) {
                    moved = true;
                    break;
                }
            }
            if (!moved) blist->data[dst_j++] = blist->data[j];
        }
        blist->len = dst_j;

        PirInst sj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), sline, sloc);
        sj.targets[0] = exit_copy;
        pir_fn_append_inst(fn, &fn->blocks.data[stub].insts, sj);

        PirInst *t_mut = &fn->insts.data[term_id];
        t_mut->targets[exit_ti].target    = stub;
        t_mut->targets[exit_ti].args      = NULL;
        t_mut->targets[exit_ti].arg_count = 0u;

        (*stubs_created)++;
        changed = true;
    }

    free(use_counts);
    pir_loops_destroy(&li);
    pir_dom_destroy(&dom);
    return changed;
}

typedef enum {
    SWLUT_PAT_NONE = 0,
    SWLUT_PAT_RET,
    SWLUT_PAT_MERGE
} SwLutPatKind;

/* Evaluate whether a switch branch target produces a pure compile-time scalar integer
 * constant via either:
 *   - Pattern A (SWLUT_PAT_RET):   trivial constant-return block (`[const/copy;] ret imm`)
 *   - Pattern B (SWLUT_PAT_MERGE): direct edge `merge(imm)` OR trivial block `[const/copy;] jmp merge(imm)`
 * passing a single constant integer argument of width 8/16/32/64. */
static bool swlut_eval_branch_target(const PirFunction *fn, PirBlockId sw_bid,
                                     const PirBranchTarget *bt,
                                     SwLutPatKind *pat_out, PirBlockId *merge_out,
                                     PirType *res_ty_out, uint64_t *val_out) {
    if (!bt || bt->target >= fn->blocks.len || bt->target == sw_bid || bt->target == 0u) {
        return false;
    }
    const PirBlock *tb = &fn->blocks.data[bt->target];

    /* Pattern B (direct): switch edge directly targets `merge(const_int)`. */
    if (bt->arg_count == 1u) {
        if (tb->params.len != 1u) return false;
        PirValueId pv = tb->params.data[0];
        if (pv >= fn->values.len) return false;
        PirType pty = fn->values.data[pv].type;
        uint32_t bits = pir_scalar_int_bits(pty);
        if (bits != 8u && bits != 16u && bits != 32u && bits != 64u) return false;
        uint64_t cv = 0u;
        if (!pir_op_const_int(fn, bt->args[0], &cv)) return false;
        *pat_out    = SWLUT_PAT_MERGE;
        *merge_out  = bt->target;
        *res_ty_out = pty;
        *val_out    = cv & pir_mask_bits(bits);
        return true;
    }
    if (bt->arg_count != 0u || tb->params.len != 0u || tb->insts.len == 0u) {
        return false;
    }

    uint32_t non_term_non_dbg = 0u;
    PirValueId def_v = PIR_INVALID_ID;
    for (uint32_t j = 0u; j + 1u < tb->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[tb->insts.data[j]];
        if (pir_inst_is_dbg(ins)) continue;
        if (ins->op != PIR_OP_CONST && ins->op != PIR_OP_COPY) return false;
        if (ins->results[0] == PIR_INVALID_ID || ins->results[1] != PIR_INVALID_ID) return false;
        non_term_non_dbg++;
        if (non_term_non_dbg > 1u) return false;
        def_v = ins->results[0];
    }

    const PirInst *tterm = &fn->insts.data[tb->insts.data[tb->insts.len - 1u]];
    if (tterm->op == PIR_OP_RET) {
        if (tterm->operand_count != 1u || pir_fn_ret_count(fn) != 1u) return false;
        PirType rty = fn->ret_type;
        uint32_t bits = pir_scalar_int_bits(rty);
        if (bits != 8u && bits != 16u && bits != 32u && bits != 64u) return false;
        uint64_t cv = 0u;
        if (!pir_op_const_int(fn, tterm->operands[0], &cv)) return false;
        *pat_out    = SWLUT_PAT_RET;
        *merge_out  = PIR_INVALID_ID;
        *res_ty_out = rty;
        *val_out    = cv & pir_mask_bits(bits);
        return true;
    }
    if (tterm->op == PIR_OP_JMP) {
        PirBlockId mb = tterm->targets[0].target;
        if (tterm->targets[0].arg_count != 1u || mb == 0u || mb >= fn->blocks.len ||
            mb == bt->target) {
            return false;
        }
        const PirBlock *mblk = &fn->blocks.data[mb];
        if (mblk->params.len != 1u) return false;
        PirValueId mp = mblk->params.data[0];
        if (mp >= fn->values.len) return false;
        PirType pty = fn->values.data[mp].type;
        uint32_t bits = pir_scalar_int_bits(pty);
        if (bits != 8u && bits != 16u && bits != 32u && bits != 64u) return false;
        uint64_t cv = 0u;
        if (!pir_op_const_int(fn, tterm->targets[0].args[0], &cv)) return false;
        /* If tb materialized a const/copy, ensure no outside block references it directly. */
        if (def_v != PIR_INVALID_ID) {
            for (uint32_t ob = 0u; ob < fn->blocks.len; ++ob) {
                if (ob == bt->target) continue;
                if (pir_block_uses_val(fn, &fn->blocks.data[ob], def_v)) return false;
            }
        }
        *pat_out    = SWLUT_PAT_MERGE;
        *merge_out  = mb;
        *res_ty_out = pty;
        *val_out    = cv & pir_mask_bits(bits);
        return true;
    }
    return false;
}

static const char *swlut_create_rodata_global(PirModule *mod, const PirFunction *fn,
                                              const PirTargetSpec *target,
                                              const uint64_t *tbl, uint32_t span,
                                              uint32_t elem_bytes) {
    uint32_t fn_idx = 0u;
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        if (&mod->funcs.data[fi] == fn) {
            fn_idx = fi;
            break;
        }
    }
    char name_buf[64];
    uint32_t seq = mod->globals.len;
    for (;;) {
        snprintf(name_buf, sizeof(name_buf), "__pir_swlut_%u_%u",
                 (unsigned)fn_idx, (unsigned)seq);
        bool exists = false;
        for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
            if (mod->globals.data[gi].name &&
                strcmp(mod->globals.data[gi].name, name_buf) == 0) {
                exists = true;
                break;
            }
        }
        if (!exists) break;
        seq++;
    }

    uint64_t total_bytes = (uint64_t)span * (uint64_t)elem_bytes;
    uint8_t *raw = PIR_ARENA_NEW_ARRAY(&mod->arena, uint8_t, (size_t)total_bytes);
    bool is_be = (target != NULL && target->is_big_endian);
    for (uint32_t i = 0u; i < span; ++i) {
        uint64_t v = tbl[i];
        uint8_t *dst = raw + (size_t)i * (size_t)elem_bytes;
        for (uint32_t bi = 0u; bi < elem_bytes; ++bi) {
            uint32_t sh = is_be ? ((elem_bytes - 1u - bi) * 8u) : (bi * 8u);
            dst[bi] = (uint8_t)((v >> sh) & 0xFFu);
        }
    }

    PirGlobal g;
    memset(&g, 0, sizeof(g));
    g.name       = pir_arena_strdup(&mod->arena, name_buf);
    g.linkage    = PIR_LINK_INTERNAL;
    g.seg        = PIR_GSEG_RODATA;
    g.align      = elem_bytes;
    g.has_type   = false;
    g.flat_size  = total_bytes;
    g.item_count = 1u;
    g.items      = PIR_ARENA_NEW_ARRAY(&mod->arena, PirGlobalItem, 1u);
    g.items[0].kind  = PIR_GITEM_BYTES;
    g.items[0].bytes = raw;
    g.items[0].len   = total_bytes;
    g.dbg_id     = PIR_INVALID_ID;
    PIR_VEC_PUSH(&mod->globals, g);
    return g.name;
}

/* Convert dense constant-returning / constant-PHI switches (4..64 entries, >=50% density)
 * into a single bounds-checked .rodata lookup table before inlining. Eliminates indirect
 * jump-table branches and shrinks lookup helpers so the inliner can inline them. */
static bool switch_to_lookup_table(PirModule *mod, PirFunction *fn,
                                   const PirTargetSpec *target, const PirCfg *cfg) {
    enum { SWLUT_MIN_SPAN = 4u, SWLUT_MAX_SPAN = 64u };
    if (!mod || !fn || !target) return false;
    if (target->ptr_bytes < 4u || target->arch == PIR_ARCH_AVR ||
        pir_arch_is_mcu16(target->arch)) {
        return false;
    }

    uint32_t nblks = fn->blocks.len;
    for (uint32_t b = 0u; b < nblks; ++b) {
        if (!cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        PirInstId term_id = blk->insts.data[blk->insts.len - 1u];
        const PirInst *term = &fn->insts.data[term_id];
        if (term->op != PIR_OP_SWITCH || term->operand_count != 1u ||
            term->operands[0].kind != PIR_OPER_VAL || term->switch_case_count < 4u) {
            continue;
        }

        PirType sw_ty = term->ty;
        uint32_t sw_bits = pir_scalar_int_bits(sw_ty);
        if (sw_bits != 8u && sw_bits != 16u && sw_bits != 32u && sw_bits != 64u) continue;
        if (sw_bits == 64u && target->caps.max_int_bits > 0u &&
            target->caps.max_int_bits < 64u) {
            continue;
        }
        uint64_t sw_mask = pir_mask_bits(sw_bits);

        SwLutPatKind pat = SWLUT_PAT_NONE;
        PirBlockId merge_bid = PIR_INVALID_ID;
        PirType res_ty = pir_type_scalar(PIR_SCALAR_VOID);

        uint64_t u_min = UINT64_MAX, u_max = 0u;
        int64_t  s_min = INT64_MAX,  s_max = INT64_MIN;
        uint32_t n_nondef_keys = 0u;
        bool ok = true;

        for (uint32_t c = 0u; c < term->switch_case_count; ++c) {
            const PirSwitchCase *sc = &term->switch_cases[c];
            if (pir_branch_target_equal(&sc->target, &term->targets[0])) continue;

            SwLutPatKind cpat = SWLUT_PAT_NONE;
            PirBlockId cmrg = PIR_INVALID_ID;
            PirType cty = pir_type_scalar(PIR_SCALAR_VOID);
            uint64_t cval = 0u;
            if (!swlut_eval_branch_target(fn, (PirBlockId)b, &sc->target,
                                          &cpat, &cmrg, &cty, &cval)) {
                ok = false;
                break;
            }
            if (pat == SWLUT_PAT_NONE) {
                pat       = cpat;
                merge_bid = cmrg;
                res_ty    = cty;
            } else if (cpat != pat || !pir_type_eq(cty, res_ty) ||
                       (pat == SWLUT_PAT_MERGE && cmrg != merge_bid)) {
                ok = false;
                break;
            }

            uint64_t lo_u = pir_switch_case_u64(sc, sw_ty);
            uint32_t rlen = 1u;
            if (sc->is_range) {
                uint64_t hi_u = (sc->hi_neg ? (UINT64_C(0) - sc->hi_lo) : sc->hi_lo) & sw_mask;
                uint64_t rdiff = 0u;
                if (sc->is_signed_range) {
                    int64_t lo_s = pir_sext_bits(lo_u, sw_bits);
                    int64_t hi_s = pir_sext_bits(hi_u, sw_bits);
                    if (hi_s < lo_s) { ok = false; break; }
                    rdiff = (uint64_t)hi_s - (uint64_t)lo_s;
                } else {
                    if (hi_u < lo_u) { ok = false; break; }
                    rdiff = hi_u - lo_u;
                }
                if (rdiff >= SWLUT_MAX_SPAN) { ok = false; break; }
                rlen = (uint32_t)(rdiff + 1u);
            }
            for (uint32_t rk = 0u; rk < rlen; ++rk) {
                uint64_t ku = (lo_u + (uint64_t)rk) & sw_mask;
                int64_t  ks = pir_sext_bits(ku, sw_bits);
                if (n_nondef_keys == 0u || ku < u_min) u_min = ku;
                if (n_nondef_keys == 0u || ku > u_max) u_max = ku;
                if (n_nondef_keys == 0u || ks < s_min) s_min = ks;
                if (n_nondef_keys == 0u || ks > s_max) s_max = ks;
                n_nondef_keys++;
            }
        }
        if (!ok || pat == SWLUT_PAT_NONE || n_nondef_keys < SWLUT_MIN_SPAN) continue;

        uint32_t res_bits = pir_scalar_int_bits(res_ty);
        if (res_bits == 64u && target->caps.max_int_bits > 0u &&
            target->caps.max_int_bits < 64u) {
            continue;
        }
        uint32_t elem_bytes = res_bits / 8u;

        uint64_t u_diff = u_max - u_min;
        uint64_t s_diff = (uint64_t)s_max - (uint64_t)s_min;
        bool use_signed = (s_diff < u_diff);
        uint64_t diff   = use_signed ? s_diff : u_diff;
        if (diff + 1u < SWLUT_MIN_SPAN || diff >= SWLUT_MAX_SPAN) continue;

        uint32_t span = (uint32_t)(diff + 1u);
        uint64_t min_key_u = (use_signed ? (uint64_t)s_min : u_min) & sw_mask;

        /* Check whether default also produces a matching constant integer. */
        SwLutPatKind dpat = SWLUT_PAT_NONE;
        PirBlockId dmrg = PIR_INVALID_ID;
        PirType dty = pir_type_scalar(PIR_SCALAR_VOID);
        uint64_t def_val = 0u;
        bool def_is_const = swlut_eval_branch_target(fn, (PirBlockId)b, &term->targets[0],
                                                     &dpat, &dmrg, &dty, &def_val) &&
                            dpat == pat && pir_type_eq(dty, res_ty) &&
                            (pat != SWLUT_PAT_MERGE || dmrg == merge_bid);

        uint64_t tbl[SWLUT_MAX_SPAN];
        bool     filled[SWLUT_MAX_SPAN];
        for (uint32_t i = 0u; i < span; ++i) {
            tbl[i]    = def_is_const ? def_val : 0u;
            filled[i] = false;
        }

        uint32_t filled_cnt = 0u;
        for (uint32_t c = 0u; c < term->switch_case_count; ++c) {
            const PirSwitchCase *sc = &term->switch_cases[c];
            if (pir_branch_target_equal(&sc->target, &term->targets[0])) continue;
            SwLutPatKind cpat = SWLUT_PAT_NONE;
            PirBlockId cmrg = PIR_INVALID_ID;
            PirType cty = pir_type_scalar(PIR_SCALAR_VOID);
            uint64_t cval = 0u;
            (void)swlut_eval_branch_target(fn, (PirBlockId)b, &sc->target,
                                           &cpat, &cmrg, &cty, &cval);
            uint64_t lo_u = pir_switch_case_u64(sc, sw_ty);
            uint32_t rlen = 1u;
            if (sc->is_range) {
                uint64_t hi_u = (sc->hi_neg ? (UINT64_C(0) - sc->hi_lo) : sc->hi_lo) & sw_mask;
                if (sc->is_signed_range) {
                    rlen = (uint32_t)((uint64_t)pir_sext_bits(hi_u, sw_bits) -
                                      (uint64_t)pir_sext_bits(lo_u, sw_bits) + 1u);
                } else {
                    rlen = (uint32_t)(hi_u - lo_u + 1u);
                }
            }
            for (uint32_t rk = 0u; rk < rlen; ++rk) {
                uint64_t ku  = (lo_u + (uint64_t)rk) & sw_mask;
                uint64_t off = (ku - min_key_u) & sw_mask;
                if (off >= (uint64_t)span) { ok = false; break; }
                if (!filled[off]) {
                    filled[off] = true;
                    tbl[off]    = cval;
                    filled_cnt++;
                }
            }
            if (!ok) break;
        }
        if (!ok) continue;
        /* Holes can only be filled with def_val when default is a matching constant. */
        if (!def_is_const && filled_cnt != span) continue;
        if (filled_cnt * 2u < span) continue;

        bool all_same = true;
        for (uint32_t i = 1u; i < span; ++i) {
            if (tbl[i] != tbl[0]) { all_same = false; break; }
        }

        /* Snapshot switch metadata before mutating fn->blocks / fn->insts / fn->values. */
        PirOperand sw_val = term->operands[0];
        sw_val.type = sw_ty;
        PirBranchTarget def_bt = clone_branch_target(mod, term->targets[0]);
        uint32_t ln = term->src_line;
        uint32_t lc = term->loc_idx;

        /* Remove switch terminator from block b. */
        fn->blocks.data[b].insts.len--;

        PirOperand idx_op = sw_val;
        if (min_key_u != 0u) {
            PirValueId idx_v = pir_emit_bin(mod, fn, (PirBlockId)b, PIR_OP_SUB, sw_ty, sw_ty,
                                            PIR_FLAG_NONE, sw_val,
                                            pir_op_imm_i(min_key_u, false, sw_ty),
                                            "sw_idx", ln, lc);
            idx_op = pir_op_val(idx_v, sw_ty);
        }

        PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
        PirValueId in_rng = pir_emit_bin(mod, fn, (PirBlockId)b, PIR_OP_CMP_LT_U, sw_ty, i8_ty,
                                         PIR_FLAG_NONE, idx_op,
                                         pir_op_imm_i((uint64_t)span, false, sw_ty),
                                         "sw_rng", ln, lc);

        PirBlockId lut_blk = pir_fn_new_block(mod, fn, "sw_lut", ln);

        PirInst br = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
        br.operand_count        = 1u;
        br.operands             = pir_alloc_ops(mod, 1u);
        br.operands[0]          = pir_op_val(in_rng, i8_ty);
        br.targets[0].target    = lut_blk;
        br.targets[0].arg_count = 0u;
        br.targets[0].args      = NULL;
        br.targets[1]           = def_bt;
        pir_fn_append_inst(fn, &fn->blocks.data[b].insts, br);

        PirOperand res_op;
        if (all_same) {
            res_op = pir_op_imm_i(tbl[0], false, res_ty);
        } else {
            const char *tbl_sym = swlut_create_rodata_global(mod, fn, target, tbl, span, elem_bytes);
            PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
            PirType idx_ty = pir_ptr_idx_type(target->ptr_bytes);
            uint32_t idx_bits = (uint32_t)target->ptr_bytes * 8u;
            uint32_t elem_sh = (elem_bytes == 1u) ? 0u
                             : (elem_bytes == 2u) ? 1u
                             : (elem_bytes == 4u) ? 2u : 3u;

            PirOperand idx_ptr = idx_op;
            if (idx_bits > sw_bits) {
                PirValueId zv = pir_emit_un(mod, fn, lut_blk, PIR_OP_ZEXT, idx_ty, idx_ty,
                                            idx_op, "sw_z", ln, lc);
                idx_ptr = pir_op_val(zv, idx_ty);
            } else if (idx_bits < sw_bits) {
                PirValueId tv = pir_emit_un(mod, fn, lut_blk, PIR_OP_TRUNC, idx_ty, idx_ty,
                                            idx_op, "sw_t", ln, lc);
                idx_ptr = pir_op_val(tv, idx_ty);
            }

            PirOperand off_op = idx_ptr;
            if (elem_sh > 0u) {
                PirValueId ov = pir_emit_bin(mod, fn, lut_blk, PIR_OP_SHL, idx_ty, idx_ty,
                                             PIR_FLAG_NONE, idx_ptr,
                                             pir_op_imm_i((uint64_t)elem_sh, false, idx_ty),
                                             "sw_off", ln, lc);
                off_op = pir_op_val(ov, idx_ty);
            }

            PirOperand sym_op;
            memset(&sym_op, 0, sizeof(sym_op));
            sym_op.kind       = PIR_OPER_SYM;
            sym_op.type       = tptr;
            sym_op.u.sym.name = tbl_sym;
            sym_op.u.sym.id   = PIR_INVALID_ID;
            PirValueId base_v = pir_emit_un(mod, fn, lut_blk, PIR_OP_ADDR, tptr, tptr,
                                            sym_op, "sw_tbl", ln, lc);

            PirValueId ep = pir_fn_new_val(mod, fn, "sw_ep", tptr, lut_blk, PIR_INVALID_ID, 0u);
            PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ln, lc);
            pa.flags         = PIR_FLAG_INBOUNDS;
            pa.operand_count = 2u;
            pa.operands      = pir_alloc_ops(mod, 2u);
            pa.operands[0]   = pir_op_val(base_v, tptr);
            pa.operands[1]   = off_op;
            pa.results[0]    = ep;
            pir_fn_append_inst(fn, &fn->blocks.data[lut_blk].insts, pa);

            PirValueId lv = pir_fn_new_val(mod, fn, "sw_lv", res_ty, lut_blk, PIR_INVALID_ID, 0u);
            PirInst ld = pir_make_inst(PIR_OP_LOAD, res_ty, ln, lc);
            ld.align         = elem_bytes;
            ld.operand_count = 1u;
            ld.operands      = pir_alloc_ops(mod, 1u);
            ld.operands[0]   = pir_op_val(ep, tptr);
            ld.results[0]    = lv;
            pir_fn_append_inst(fn, &fn->blocks.data[lut_blk].insts, ld);
            res_op = pir_op_val(lv, res_ty);
        }

        if (pat == SWLUT_PAT_RET) {
            PirInst ret_ins = pir_make_inst(PIR_OP_RET, res_ty, ln, lc);
            ret_ins.operand_count = 1u;
            ret_ins.operands      = pir_alloc_ops(mod, 1u);
            ret_ins.operands[0]   = res_op;
            pir_fn_append_inst(fn, &fn->blocks.data[lut_blk].insts, ret_ins);
        } else {
            PirInst jmp_ins = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
            jmp_ins.targets[0].target    = merge_bid;
            jmp_ins.targets[0].arg_count = 1u;
            jmp_ins.targets[0].args      = pir_alloc_ops(mod, 1u);
            jmp_ins.targets[0].args[0]   = res_op;
            pir_fn_append_inst(fn, &fn->blocks.data[lut_blk].insts, jmp_ins);
        }
        return true;
    }
    return false;
}

static PirBlockId scfg_dom_lca(const PirDom *dom, PirBlockId a, PirBlockId b) {
    while (a != PIR_INVALID_ID && !pir_dom_dominates(dom, a, b)) {
        a = dom->idom[a];
    }
    return a;
}

static bool scfg_op_dominates_block(const PirFunction *fn, const PirDom *dom,
                                    PirOperand op, PirBlockId target_blk) {
    if (op.kind != PIR_OPER_VAL) return true;
    if (op.u.val >= fn->values.len) return false;
    PirBlockId db = fn->values.data[op.u.val].def_block;
    if (db == PIR_INVALID_ID) return true;
    return db < dom->num_blocks && pir_dom_dominates(dom, db, target_blk);
}

static void scfg_remove_inst_at(PirBlock *blk, uint32_t idx) {
    for (uint32_t q = idx; q + 1u < blk->insts.len; ++q) {
        blk->insts.data[q] = blk->insts.data[q + 1u];
    }
    blk->insts.len--;
}

static void scfg_bt_append_arg(PirModule *mod, PirBranchTarget *bt, PirOperand arg) {
    uint32_t old_n = bt->arg_count;
    PirOperand *na = pir_alloc_ops(mod, old_n + 1u);
    if (old_n > 0u && bt->args) {
        memcpy(na, bt->args, (size_t)old_n * sizeof(PirOperand));
    }
    na[old_n]     = arg;
    bt->args      = na;
    bt->arg_count = old_n + 1u;
}

static void scfg_bt_remove_arg(PirModule *mod, PirBranchTarget *bt, uint32_t idx) {
    if (idx >= bt->arg_count) return;
    uint32_t new_n = bt->arg_count - 1u;
    if (new_n == 0u) {
        bt->args      = NULL;
        bt->arg_count = 0u;
        return;
    }
    PirOperand *na = pir_alloc_ops(mod, new_n);
    if (idx > 0u) {
        memcpy(na, bt->args, (size_t)idx * sizeof(PirOperand));
    }
    if (idx < new_n) {
        memcpy(na + idx, bt->args + idx + 1u, (size_t)(new_n - idx) * sizeof(PirOperand));
    }
    bt->args      = na;
    bt->arg_count = new_n;
}

static void scfg_remove_block_param(PirModule *mod, PirFunction *fn,
                                    const PirCfg *cfg, PirBlockId mblk, uint32_t k) {
    PirBlock *mb = &fn->blocks.data[mblk];
    if (k >= mb->params.len) return;
    for (uint32_t j = k; j + 1u < mb->params.len; ++j) {
        mb->params.data[j] = mb->params.data[j + 1u];
        fn->values.data[mb->params.data[j]].param_index = j;
    }
    mb->params.len--;
    for (uint32_t pi = 0u; pi < cfg->preds[mblk].len; ++pi) {
        PirBlockId pb = cfg->preds[mblk].data[pi];
        PirBlock *pblk = &fn->blocks.data[pb];
        if (pblk->insts.len == 0u) continue;
        PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
        uint32_t nt = pir_inst_target_count(pt);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBranchTarget *bt = pir_inst_target(pt, ti);
            if (bt->target == mblk) {
                scfg_bt_remove_arg(mod, bt, k);
            }
        }
    }
}

static PirOperand scfg_norm_arg_ty(PirOperand op, PirType ty) {
    if ((op.kind == PIR_OPER_IMM_INT || op.kind == PIR_OPER_IMM_FLOAT ||
         op.kind == PIR_OPER_UNDEF) && pir_type_is_void(op.type)) {
        op.type = ty;
    }
    return op;
}

static PirType scfg_resolve_ptr_op_ty(const PirModule *mod, const PirFunction *fn, PirOperand op) {
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        return fn->values.data[op.u.val].type;
    }
    if (op.kind == PIR_OPER_SYM) {
        return op.has_explicit_type ? op.type : pir_type_ptr_as(pir_mod_global_addrspace(mod, &op));
    }
    return op.type;
}

static bool scfg_is_direct_alloca_ptr(const PirFunction *fn, PirOperand op) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    return did != PIR_INVALID_ID && did < fn->insts.len &&
           fn->insts.data[did].op == PIR_OP_ALLOCA_PTR;
}

static bool scfg_op_is_proven_01_int(const PirFunction *fn, PirOperand op, uint32_t bits) {
    uint64_t cv = 0u;
    if (pir_op_const_int(fn, op, &cv)) {
        return (cv & pir_mask_bits(bits)) <= 1u;
    }
    if (bits == 8u) return pir_operand_is_proven_bool_i8(fn, op);
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_ZEXT && d->operand_count == 1u) {
        PirType sty = (d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val < fn->values.len)
                    ? fn->values.data[d->operands[0].u.val].type : d->operands[0].type;
        if (pir_scalar_int_bits(sty) == 8u && pir_operand_is_proven_bool_i8(fn, d->operands[0])) {
            return true;
        }
    }
    if (d->op == PIR_OP_AND && d->operand_count == 2u) {
        uint64_t m = 0u;
        if ((pir_op_const_int(fn, d->operands[1], &m) && (m & pir_mask_bits(bits)) == 1u) ||
            (pir_op_const_int(fn, d->operands[0], &m) && (m & pir_mask_bits(bits)) == 1u)) {
            return true;
        }
    }
    return false;
}

/* Dominator-Tree Boolean/0-1 Phi Elimination (Go phiopt.go):
 * For each reachable 2-pred non-loop-header block M with preds {pb0, pb1},
 * finds b0 = LCA(pb0, pb1) ending in `br %c, sb0, sb1` with proven bool %c,
 * `(sb0 == M || preds[sb0] == 1) && (sb1 == M || preds[sb1] == 1)`, and
 * `dom(sb0, pb0) && dom(sb1, pb1)` (or swapped). Eliminates {0,1}/{1,0} and
 * {0/1, y} (dominating 0/1 y) block params even across calls/stores/loops! */
static bool elim_dom_bool_params(PirModule *mod, PirFunction *fn, const PirCfg *cfg) {
    uint32_t nblks = fn->blocks.len;
    if (nblks < 2u) return false;
    PirDom dom;
    pir_dom_build(&dom, cfg);
    uint32_t *use_counts = pir_fn_build_use_counts(fn);
    uint32_t uc_len = fn->values.len;
    bool changed = false;

    for (uint32_t m = 1u; m < nblks; ++m) {
        if (!cfg->reachable[m] || cfg->preds[m].len != 2u) continue;
        if (cfg_block_is_loop_header(cfg, (PirBlockId)m)) continue;
        const PirBlock *mb = &fn->blocks.data[m];
        if (mb->params.len == 0u || mb->insts.len == 0u) continue;

        PirBlockId pb0 = cfg->preds[m].data[0];
        PirBlockId pb1 = cfg->preds[m].data[1];
        if (pb0 == pb1 || pb0 >= nblks || pb1 >= nblks) continue;
        if (!pir_edge_get_unique_target(fn, pb0, (PirBlockId)m) ||
            !pir_edge_get_unique_target(fn, pb1, (PirBlockId)m)) {
            continue;
        }

        PirBlockId b0 = scfg_dom_lca(&dom, pb0, pb1);
        if (b0 == PIR_INVALID_ID || b0 == (PirBlockId)m || b0 >= nblks) continue;
        const PirBlock *b0_blk = &fn->blocks.data[b0];
        if (b0_blk->insts.len == 0u) continue;
        const PirInst *b0_term = &fn->insts.data[b0_blk->insts.data[b0_blk->insts.len - 1u]];
        if (b0_term->op != PIR_OP_BR || b0_term->operands[0].kind != PIR_OPER_VAL) continue;
        PirOperand cond_op = b0_term->operands[0];
        if (cond_op.u.val >= fn->values.len || !pir_operand_is_proven_bool_i8(fn, cond_op)) {
            continue;
        }

        PirBlockId sb0 = b0_term->targets[0].target;
        PirBlockId sb1 = b0_term->targets[1].target;
        if (sb0 == sb1 || sb0 >= nblks || sb1 >= nblks) continue;
        if ((sb0 != (PirBlockId)m && cfg->preds[sb0].len != 1u) ||
            (sb1 != (PirBlockId)m && cfg->preds[sb1].len != 1u)) {
            continue;
        }

        bool match01 = (sb0 == (PirBlockId)m ? (b0 == pb0) : pir_dom_dominates(&dom, sb0, pb0)) &&
                       (sb1 == (PirBlockId)m ? (b0 == pb1) : pir_dom_dominates(&dom, sb1, pb1));
        bool match10 = (sb0 == (PirBlockId)m ? (b0 == pb1) : pir_dom_dominates(&dom, sb0, pb1)) &&
                       (sb1 == (PirBlockId)m ? (b0 == pb0) : pir_dom_dominates(&dom, sb1, pb0));
        if (!match01 && !match10) continue;
        uint32_t true_pred = match01 ? 0u : 1u;

        /* Do not materialize a single-use CMP/FCMP condition into a live register
         * across multi-block arms, calls, or large arms (cheaper to remat 0/1 in arms). */
        PirValueId cv_id = cond_op.u.val;
        bool single_use_cmp = false;
        if (cv_id < uc_len && use_counts[cv_id] == 1u) {
            PirInstId cdid = fn->values.data[cv_id].def_inst;
            if (cdid != PIR_INVALID_ID && cdid < fn->insts.len) {
                PirOpcode cop = fn->insts.data[cdid].op;
                if ((cop >= PIR_OP_CMP_EQ && cop <= PIR_OP_CMP_GE_U) ||
                    (cop >= PIR_OP_FCMP_OEQ && cop <= PIR_OP_FCMP_UGE)) {
                    single_use_cmp = true;
                }
            }
        }
        if (single_use_cmp) {
            bool arms_simple = (sb0 == (PirBlockId)m || sb0 == pb0 || sb0 == pb1) &&
                               (sb1 == (PirBlockId)m || sb1 == pb0 || sb1 == pb1);
            uint32_t arm_insts = 0u;
            bool arm_has_call = false;
            PirBlockId arms[2] = { sb0, sb1 };
            for (uint32_t ai = 0u; ai < 2u && arms_simple; ++ai) {
                if (arms[ai] == (PirBlockId)m) continue;
                const PirBlock *ab = &fn->blocks.data[arms[ai]];
                for (uint32_t j = 0u; j + 1u < ab->insts.len; ++j) {
                    const PirInst *ains = &fn->insts.data[ab->insts.data[j]];
                    if (pir_inst_is_dbg(ains)) continue;
                    arm_insts++;
                    if ((pir_inst_effects(mod, fn, ains) & PIR_EFF_REAL_CALL) != 0u) {
                        arm_has_call = true;
                        break;
                    }
                }
            }
            if (!arms_simple || arm_has_call || arm_insts > 10u) continue;
        }

        /* Leave bare `M(%p): br %p, T, F` with {0,1} constants to thread_const_param_branches
         * so `%c` is not kept live across calls/loops in the arms. */
        PirValueId bare_br_val = PIR_INVALID_ID;
        if (pir_block_non_dbg_count(fn, mb) == 1u) {
            const PirInst *mt = &fn->insts.data[mb->insts.data[mb->insts.len - 1u]];
            if (mt->op == PIR_OP_BR && mt->operands[0].kind == PIR_OPER_VAL) {
                bare_br_val = mt->operands[0].u.val;
            }
        }

        uint32_t sline = mb->src_line;
        PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
        cond_op.type = i8_ty;

        for (uint32_t k = fn->blocks.data[m].params.len; k-- > 0u; ) {
            const PirBranchTarget *bt0 = pir_edge_get_unique_target(fn, pb0, (PirBlockId)m);
            const PirBranchTarget *bt1 = pir_edge_get_unique_target(fn, pb1, (PirBlockId)m);
            if (!bt0 || !bt1 || k >= bt0->arg_count || k >= bt1->arg_count) break;

            PirValueId pv = fn->blocks.data[m].params.data[k];
            PirType pty = fn->values.data[pv].type;
            uint32_t pbits = pir_scalar_int_bits(pty);
            if (pbits != 8u && pbits != 16u && pbits != 32u && pbits != 64u) continue;

            PirOperand arg_t = (true_pred == 0u) ? bt0->args[k] : bt1->args[k];
            PirOperand arg_f = (true_pred == 0u) ? bt1->args[k] : bt0->args[k];
            uint64_t tc = 0u, fc = 0u;
            uint64_t pmask = pir_mask_bits(pbits);
            bool t_is_c = pir_op_const_int(fn, arg_t, &tc);
            bool f_is_c = pir_op_const_int(fn, arg_f, &fc);
            tc &= pmask;
            fc &= pmask;

            if (t_is_c && f_is_c && ((tc == 1u && fc == 0u) || (tc == 0u && fc == 1u))) {
                if (pv == bare_br_val) continue;
                bool neg = (tc == 0u);
                scfg_remove_block_param(mod, fn, cfg, (PirBlockId)m, k);
                if (pbits == 8u && !neg) {
                    pir_fn_replace_val_uses(fn, pv, cond_op.u.val);
                } else {
                    uint32_t ins_pos = 0u;
                    PirOperand cur = cond_op;
                    if (neg) {
                        PirValueId nv = (pbits == 8u) ? pv
                                      : pir_fn_new_val(mod, fn, "bnot", i8_ty, (PirBlockId)m,
                                                       PIR_INVALID_ID, 0u);
                        PirInst xi = pir_make_inst(PIR_OP_XOR, i8_ty, sline, 0u);
                        xi.operand_count = 2u;
                        xi.operands      = pir_alloc_ops(mod, 2u);
                        xi.operands[0]   = cond_op;
                        xi.operands[1]   = pir_op_imm_i(1u, false, i8_ty);
                        xi.results[0]    = nv;
                        pir_block_insert_inst_at(fn, (PirBlockId)m, ins_pos++, xi);
                        cur = pir_op_val(nv, i8_ty);
                    }
                    if (pbits > 8u) {
                        PirInst zi = pir_make_inst(PIR_OP_ZEXT, pty, sline, 0u);
                        zi.operand_count = 1u;
                        zi.operands      = pir_alloc_ops(mod, 1u);
                        zi.operands[0]   = cur;
                        zi.results[0]    = pv;
                        pir_block_insert_inst_at(fn, (PirBlockId)m, ins_pos++, zi);
                    }
                }
                changed = true;
                continue;
            }

            /* {0/1, y} or {y, 0/1} where y is proven 0/1 of same type and dominates M. */
            if (t_is_c != f_is_c) {
                uint64_t cv = t_is_c ? tc : fc;
                PirOperand yop = t_is_c ? arg_f : arg_t;
                if (cv > 1u || yop.kind != PIR_OPER_VAL || yop.u.val >= fn->values.len) continue;
                if (!pir_type_eq(fn->values.data[yop.u.val].type, pty)) continue;
                if (!scfg_op_dominates_block(fn, &dom, yop, (PirBlockId)m)) continue;
                if (!scfg_op_is_proven_01_int(fn, yop, pbits)) continue;

                /* c ? 1 : y -> c | y;    c ? y : 0 -> c & y;
                 * c ? 0 : y -> (!c) & y; c ? y : 1 -> (!c) | y. */
                bool use_or  = (cv == 1u);
                bool neg_c   = (t_is_c && cv == 0u) || (f_is_c && cv == 1u);
                scfg_remove_block_param(mod, fn, cfg, (PirBlockId)m, k);

                uint32_t ins_pos = 0u;
                PirOperand cur = cond_op;
                if (neg_c) {
                    PirValueId nv = pir_fn_new_val(mod, fn, "bnot", i8_ty, (PirBlockId)m,
                                                   PIR_INVALID_ID, 0u);
                    PirInst xi = pir_make_inst(PIR_OP_XOR, i8_ty, sline, 0u);
                    xi.operand_count = 2u;
                    xi.operands      = pir_alloc_ops(mod, 2u);
                    xi.operands[0]   = cond_op;
                    xi.operands[1]   = pir_op_imm_i(1u, false, i8_ty);
                    xi.results[0]    = nv;
                    pir_block_insert_inst_at(fn, (PirBlockId)m, ins_pos++, xi);
                    cur = pir_op_val(nv, i8_ty);
                }
                if (pbits > 8u) {
                    PirValueId zv = pir_fn_new_val(mod, fn, "bzx", pty, (PirBlockId)m,
                                                   PIR_INVALID_ID, 0u);
                    PirInst zi = pir_make_inst(PIR_OP_ZEXT, pty, sline, 0u);
                    zi.operand_count = 1u;
                    zi.operands      = pir_alloc_ops(mod, 1u);
                    zi.operands[0]   = cur;
                    zi.results[0]    = zv;
                    pir_block_insert_inst_at(fn, (PirBlockId)m, ins_pos++, zi);
                    cur = pir_op_val(zv, pty);
                }
                PirInst bi = pir_make_inst(use_or ? PIR_OP_OR : PIR_OP_AND, pty, sline, 0u);
                bi.operand_count = 2u;
                bi.operands      = pir_alloc_ops(mod, 2u);
                bi.operands[0]   = cur;
                bi.operands[1]   = yop;
                bi.results[0]    = pv;
                pir_block_insert_inst_at(fn, (PirBlockId)m, ins_pos++, bi);
                changed = true;
            }
        }
    }

    free(use_counts);
    pir_dom_destroy(&dom);
    return changed;
}

static bool scfg_mem_insts_alias(const PirModule *mod, const PirFunction *fn,
                                 const PirInst *a, const PirInst *b, uint8_t ptr_bytes) {
    if (pir_tbaa_noalias(a->tbaa, b->tbaa)) return false;
    PirOperand pa = (a->op == PIR_OP_STORE) ? a->operands[1] : a->operands[0];
    PirOperand pb = (b->op == PIR_OP_STORE) ? b->operands[1] : b->operands[0];
    uint32_t sza = pir_type_bits(a->ty, ptr_bytes) / 8u;
    uint32_t szb = pir_type_bits(b->ty, ptr_bytes) / 8u;
    if (sza == 0u || szb == 0u) return true;
    return pir_alias_query_mod(mod, fn, pa, sza, pb, szb, ptr_bytes) != PIR_ALIAS_NO;
}

/* Scan backward from before terminator of `blk` collecting sinkable non-volatile scalar stores
 * (stopping at any call/barrier/trap/non-load-store mem op, skipping stores that alias a later
 * load or store in `blk`). */
static uint32_t scfg_collect_tail_stores(const PirModule *mod, const PirFunction *fn,
                                         const PirBlock *blk, uint8_t ptr_bytes,
                                         uint32_t *out_idx, uint32_t max_out) {
    enum { MAX_SCAN = 16u };
    if (blk->insts.len < 2u) return 0u;
    uint32_t mem_seen[MAX_SCAN];
    uint32_t n_mem = 0u;
    uint32_t n_out = 0u;
    uint32_t scanned = 0u;
    for (uint32_t j = blk->insts.len - 1u; j-- > 0u && scanned < MAX_SCAN; ) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (pir_inst_is_dbg(ins)) continue;
        scanned++;
        uint32_t eff = pir_inst_effects(mod, fn, ins);
        if ((eff & (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL | PIR_EFF_MEM_BARRIER)) != 0u ||
            ins->op == PIR_OP_TRAP || ins->op == PIR_OP_TRAP_IF || ins->op == PIR_OP_UNREACHABLE) {
            break;
        }
        if ((eff & (PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM)) != 0u) {
            if (ins->op != PIR_OP_LOAD && ins->op != PIR_OP_STORE) break;
            if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) break;
            if (ins->op == PIR_OP_STORE && ins->ty.kind == PIR_TYPE_SCALAR &&
                ins->operand_count == 2u) {
                bool aliases_later = false;
                for (uint32_t mi = 0u; mi < n_mem; ++mi) {
                    const PirInst *later = &fn->insts.data[blk->insts.data[mem_seen[mi]]];
                    if (scfg_mem_insts_alias(mod, fn, ins, later, ptr_bytes)) {
                        aliases_later = true;
                        break;
                    }
                }
                if (!aliases_later && n_out < max_out) {
                    out_idx[n_out++] = j;
                }
            }
            if (n_mem < MAX_SCAN) mem_seen[n_mem++] = j;
        }
    }
    return n_out;
}

/* General Conditional Store Sinking & C11-Sound Triangle Store Elimination (GCC cselim):
 *  1. Diamond tail-store sink: 2-pred non-loop-header M (preds {T,F} both ending in jmp M)
 *     with trailing non-volatile scalar stores to the same dominating ptr -> sink to M.
 *  2. C11-sound Triangle cselim: cond_bb -> {mid, join}, mid -> join with single trailing store:
 *     - Case A: preceding unconditional store to same ptr in cond_bb (zero new writes).
 *     - Case B: in-bounds offset into non-escaping local alloca + <= 4 pure ALU in mid. */
static bool cselim_sink_stores(PirModule *mod, PirFunction *fn,
                               const PirTargetSpec *target, const PirCfg *cfg) {
    uint32_t nblks = fn->blocks.len;
    if (nblks < 2u) return false;
    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;
    bool allow_cmov_b = pir_target_has_hw_cmov(target) && ptr_bytes >= 4u &&
                        !(target && target->caps.max_int_bits > 0u &&
                          target->caps.max_int_bits <= 16u);
    PirDom dom;
    pir_dom_build(&dom, cfg);

    bool *non_esc = NULL;
    uint32_t orig_ninsts = fn->insts.len;
    bool changed = false;

    /* Part 1: Diamond tail-store sinking across any 2-pred JMP-JMP merge M. */
    for (uint32_t m = 1u; m < nblks; ++m) {
        if (!cfg->reachable[m] || cfg->preds[m].len != 2u) continue;
        if (cfg_block_is_loop_header(cfg, (PirBlockId)m)) continue;
        PirBlockId t0 = cfg->preds[m].data[0];
        PirBlockId t1 = cfg->preds[m].data[1];
        if (t0 == t1 || t0 == (PirBlockId)m || t1 == (PirBlockId)m ||
            t0 >= nblks || t1 >= nblks) {
            continue;
        }
        if (fn->blocks.data[m].params.len >= 16u) continue;
        const PirBlock *tb = &fn->blocks.data[t0];
        const PirBlock *fb = &fn->blocks.data[t1];
        if (tb->insts.len < 2u || fb->insts.len < 2u) continue;
        PirInstId tj_id = tb->insts.data[tb->insts.len - 1u];
        PirInstId fj_id = fb->insts.data[fb->insts.len - 1u];
        if (fn->insts.data[tj_id].op != PIR_OP_JMP || fn->insts.data[fj_id].op != PIR_OP_JMP) {
            continue;
        }
        if (fn->insts.data[tj_id].targets[0].target != (PirBlockId)m ||
            fn->insts.data[fj_id].targets[0].target != (PirBlockId)m ||
            fn->insts.data[tj_id].targets[0].arg_count != fn->blocks.data[m].params.len ||
            fn->insts.data[fj_id].targets[0].arg_count != fn->blocks.data[m].params.len) {
            continue;
        }

        uint32_t ts_idx[4], fs_idx[4];
        uint32_t nt_st = scfg_collect_tail_stores(mod, fn, tb, ptr_bytes, ts_idx, 4u);
        if (nt_st == 0u) continue;
        uint32_t nf_st = scfg_collect_tail_stores(mod, fn, fb, ptr_bytes, fs_idx, 4u);
        if (nf_st == 0u) continue;

        bool sunk = false;
        for (uint32_t ti = 0u; ti < nt_st && !sunk; ++ti) {
            const PirInst *st_t = &fn->insts.data[tb->insts.data[ts_idx[ti]]];
            PirOperand ptr = st_t->operands[1];
            if (pir_op_is_tls_sym(mod, &ptr) || !scfg_op_dominates_block(fn, &dom, ptr, (PirBlockId)m)) {
                continue;
            }
            PirType pt_t = scfg_resolve_ptr_op_ty(mod, fn, ptr);
            if (pt_t.kind != PIR_TYPE_SCALAR || pt_t.u.scalar != PIR_SCALAR_PTR) continue;

            for (uint32_t fi = 0u; fi < nf_st; ++fi) {
                const PirInst *st_f = &fn->insts.data[fb->insts.data[fs_idx[fi]]];
                if (!pir_operand_eq_exact(ptr, st_f->operands[1])) continue;
                if (!pir_type_eq(st_t->ty, st_f->ty) || st_t->flags != st_f->flags) continue;
                PirType pt_f = scfg_resolve_ptr_op_ty(mod, fn, st_f->operands[1]);
                if (!pir_type_eq(pt_t, pt_f)) continue;
                if (pir_op_is_tls_sym(mod, &st_t->operands[0]) ||
                    pir_op_is_tls_sym(mod, &st_f->operands[0])) {
                    continue;
                }

                PirType st_ty    = st_t->ty;
                uint32_t st_fl   = st_t->flags;
                uint32_t st_al   = scfg_intersect_load_align(st_t->align, st_f->align, st_ty, ptr_bytes);
                uint8_t st_tbaa  = (st_t->tbaa == st_f->tbaa) ? st_t->tbaa : 0u;
                uint32_t sline   = fn->blocks.data[m].src_line;
                uint32_t sloc    = st_t->loc_idx;
                PirOperand val_t = scfg_norm_arg_ty(st_t->operands[0], st_ty);
                PirOperand val_f = scfg_norm_arg_ty(st_f->operands[0], st_ty);

                scfg_remove_inst_at(&fn->blocks.data[t0], ts_idx[ti]);
                scfg_remove_inst_at(&fn->blocks.data[t1], fs_idx[fi]);

                PirOperand sink_val;
                if (pir_operand_eq_exact(val_t, val_f) &&
                    scfg_op_dominates_block(fn, &dom, val_t, (PirBlockId)m)) {
                    sink_val = val_t;
                } else {
                    uint32_t pidx = fn->blocks.data[m].params.len;
                    PirValueId pv = pir_fn_new_val(mod, fn, "csel", st_ty, (PirBlockId)m,
                                                   PIR_INVALID_ID, pidx);
                    PIR_VEC_PUSH(&fn->blocks.data[m].params, pv);
                    scfg_bt_append_arg(mod, &fn->insts.data[tj_id].targets[0], val_t);
                    scfg_bt_append_arg(mod, &fn->insts.data[fj_id].targets[0], val_f);
                    sink_val = pir_op_val(pv, st_ty);
                }

                PirInst nst = pir_make_inst(PIR_OP_STORE, st_ty, sline, sloc);
                nst.flags         = st_fl;
                nst.align         = st_al;
                nst.tbaa          = st_tbaa;
                nst.operand_count = 2u;
                nst.operands      = pir_alloc_ops(mod, 2u);
                nst.operands[0]   = sink_val;
                nst.operands[1]   = ptr;
                pir_block_insert_inst_at(fn, (PirBlockId)m, 0u, nst);

                sunk = true;
                changed = true;
                break;
            }
        }
    }

    /* Part 2: C11-sound Triangle cselim (Case A: prior store in cond_bb; Case B: local alloca). */
    for (uint32_t cb = 0u; cb < nblks; ++cb) {
        if (!cfg->reachable[cb]) continue;
        const PirBlock *cblk = &fn->blocks.data[cb];
        if (cblk->insts.len == 0u) continue;
        PirInstId cterm_id = cblk->insts.data[cblk->insts.len - 1u];
        if (fn->insts.data[cterm_id].op != PIR_OP_BR) continue;
        if (fn->insts.data[cterm_id].targets[0].target ==
            fn->insts.data[cterm_id].targets[1].target) {
            continue;
        }

        for (uint32_t mid_side = 0u; mid_side < 2u; ++mid_side) {
            uint32_t join_side = 1u - mid_side;
            PirBlockId mid  = fn->insts.data[cterm_id].targets[mid_side].target;
            PirBlockId join = fn->insts.data[cterm_id].targets[join_side].target;
            if (mid == 0u || join == 0u || mid == (PirBlockId)cb || join == (PirBlockId)cb ||
                mid == join || mid >= nblks || join >= nblks) {
                continue;
            }
            if (!cfg->reachable[mid] || !cfg->reachable[join]) continue;
            if (cfg_block_is_loop_header(cfg, join)) continue;
            if (cfg->preds[mid].len != 1u || cfg->preds[mid].data[0] != (PirBlockId)cb) continue;
            if (fn->blocks.data[mid].params.len != 0u ||
                fn->insts.data[cterm_id].targets[mid_side].arg_count != 0u) {
                continue;
            }
            if (cfg->preds[join].len != 2u || fn->blocks.data[join].params.len >= 16u) continue;
            if (!((cfg->preds[join].data[0] == (PirBlockId)cb && cfg->preds[join].data[1] == mid) ||
                  (cfg->preds[join].data[0] == mid && cfg->preds[join].data[1] == (PirBlockId)cb))) {
                continue;
            }

            const PirBlock *mblk = &fn->blocks.data[mid];
            if (mblk->insts.len < 2u) continue;
            PirInstId mj_id = mblk->insts.data[mblk->insts.len - 1u];
            if (fn->insts.data[mj_id].op != PIR_OP_JMP ||
                fn->insts.data[mj_id].targets[0].target != join ||
                fn->insts.data[mj_id].targets[0].arg_count != fn->blocks.data[join].params.len ||
                fn->insts.data[cterm_id].targets[join_side].arg_count != fn->blocks.data[join].params.len) {
                continue;
            }

            /* Mid must have a single trailing non-volatile scalar store, zero other writes/calls/barriers/traps. */
            uint32_t st1_idx = pir_block_prev_non_dbg(fn, mblk, mblk->insts.len - 1u);
            if (st1_idx == UINT32_MAX) continue;
            const PirInst *st1 = &fn->insts.data[mblk->insts.data[st1_idx]];
            if (st1->op != PIR_OP_STORE || (st1->flags & PIR_FLAG_VOLATILE) != 0u ||
                st1->ty.kind != PIR_TYPE_SCALAR || st1->operand_count != 2u) {
                continue;
            }
            PirOperand ptr = st1->operands[1];
            if (pir_op_is_tls_sym(mod, &ptr) || pir_op_is_tls_sym(mod, &st1->operands[0])) continue;
            if (!scfg_op_dominates_block(fn, &dom, ptr, (PirBlockId)cb)) continue;
            PirType pt = scfg_resolve_ptr_op_ty(mod, fn, ptr);
            if (pt.kind != PIR_TYPE_SCALAR || pt.u.scalar != PIR_SCALAR_PTR) continue;

            bool mid_ok = true;
            bool mid_pure_alu = true;
            bool mid_load_aliases = false;
            uint32_t mid_alu_cnt = 0u;
            for (uint32_t j = 0u; j < st1_idx; ++j) {
                const PirInst *mi = &fn->insts.data[mblk->insts.data[j]];
                if (pir_inst_is_dbg(mi)) continue;
                uint32_t eff = pir_inst_effects(mod, fn, mi);
                if ((eff & (PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL |
                            PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_WRITE_MEM)) != 0u ||
                    mi->op == PIR_OP_TRAP || mi->op == PIR_OP_TRAP_IF ||
                    mi->op == PIR_OP_UNREACHABLE) {
                    mid_ok = false;
                    break;
                }
                if ((eff & PIR_EFF_MAY_READ_MEM) != 0u) {
                    mid_pure_alu = false;
                    if (mi->op != PIR_OP_LOAD || (mi->flags & PIR_FLAG_VOLATILE) != 0u ||
                        scfg_mem_insts_alias(mod, fn, st1, mi, ptr_bytes)) {
                        mid_load_aliases = true;
                    }
                } else {
                    mid_alu_cnt++;
                    if (!is_pure_speculatable_alu(mod, fn, mi, true)) {
                        mid_pure_alu = false;
                    }
                }
            }
            if (!mid_ok) continue;

            /* Case A: preceding unconditional store to exact same ptr in cond_bb. */
            if (!mid_load_aliases) {
                uint32_t c_st_idx[4];
                uint32_t nc_st = scfg_collect_tail_stores(mod, fn, &fn->blocks.data[cb],
                                                          ptr_bytes, c_st_idx, 4u);
                uint32_t hit_cidx = UINT32_MAX;
                for (uint32_t ci = 0u; ci < nc_st; ++ci) {
                    const PirInst *st0 = &fn->insts.data[fn->blocks.data[cb].insts.data[c_st_idx[ci]]];
                    if (pir_operand_eq_exact(ptr, st0->operands[1]) &&
                        pir_type_eq(st1->ty, st0->ty) && st1->flags == st0->flags &&
                        !pir_op_is_tls_sym(mod, &st0->operands[0])) {
                        PirType pt0 = scfg_resolve_ptr_op_ty(mod, fn, st0->operands[1]);
                        if (pir_type_eq(pt, pt0)) {
                            hit_cidx = c_st_idx[ci];
                            break;
                        }
                    }
                }
                if (hit_cidx != UINT32_MAX) {
                    const PirInst *st0 = &fn->insts.data[fn->blocks.data[cb].insts.data[hit_cidx]];
                    PirType st_ty    = st1->ty;
                    uint32_t st_fl   = st1->flags;
                    uint32_t st_al   = scfg_intersect_load_align(st0->align, st1->align, st_ty, ptr_bytes);
                    uint8_t st_tbaa  = (st0->tbaa == st1->tbaa) ? st0->tbaa : 0u;
                    uint32_t sline   = fn->blocks.data[join].src_line;
                    uint32_t sloc    = st1->loc_idx;
                    PirOperand v0    = scfg_norm_arg_ty(st0->operands[0], st_ty);
                    PirOperand v1    = scfg_norm_arg_ty(st1->operands[0], st_ty);

                    scfg_remove_inst_at(&fn->blocks.data[cb], hit_cidx);
                    scfg_remove_inst_at(&fn->blocks.data[mid], st1_idx);

                    PirOperand sink_val;
                    if (pir_operand_eq_exact(v0, v1) &&
                        scfg_op_dominates_block(fn, &dom, v0, join)) {
                        sink_val = v0;
                    } else {
                        uint32_t pidx = fn->blocks.data[join].params.len;
                        PirValueId pv = pir_fn_new_val(mod, fn, "csela", st_ty, join,
                                                       PIR_INVALID_ID, pidx);
                        PIR_VEC_PUSH(&fn->blocks.data[join].params, pv);
                        scfg_bt_append_arg(mod, &fn->insts.data[mj_id].targets[0], v1);
                        scfg_bt_append_arg(mod, &fn->insts.data[cterm_id].targets[join_side], v0);
                        sink_val = pir_op_val(pv, st_ty);
                    }

                    PirInst nst = pir_make_inst(PIR_OP_STORE, st_ty, sline, sloc);
                    nst.flags         = st_fl;
                    nst.align         = st_al;
                    nst.tbaa          = st_tbaa;
                    nst.operand_count = 2u;
                    nst.operands      = pir_alloc_ops(mod, 2u);
                    nst.operands[0]   = sink_val;
                    nst.operands[1]   = ptr;
                    pir_block_insert_inst_at(fn, join, 0u, nst);

                    changed = true;
                    break;
                }
            }

            /* Case B: non-escaping local alloca with in-bounds const offset + <= 4 pure ALU in mid. */
            if (allow_cmov_b && mid_pure_alu && mid_alu_cnt <= 4u &&
                fn->blocks.data[join].params.len < 4u &&
                pt.addrspace == 0u && st1->operands[0].kind != PIR_OPER_SYM) {
                PirPtrInfo pinfo = pir_alias_decompose(fn, ptr, ptr_bytes);
                if (pinfo.kind == PIR_PTR_ALLOCA && pinfo.obj_id < orig_ninsts &&
                    fn->insts.data[pinfo.obj_id].op == PIR_OP_ALLOCA_PTR &&
                    pinfo.has_offset && pinfo.offset >= 0) {
                    if (!non_esc) {
                        non_esc = pir_fn_find_nonescaping_allocas(mod, fn, true, NULL, NULL, NULL);
                    }
                    uint64_t alloca_sz = fn->insts.data[pinfo.obj_id].imm_u64;
                    uint32_t st_bytes  = pir_type_bits(st1->ty, ptr_bytes) / 8u;
                    uint32_t a_align   = fn->insts.data[pinfo.obj_id].align
                                       ? fn->insts.data[pinfo.obj_id].align : 1u;
                    uint32_t st_align  = st1->align ? st1->align : 1u;
                    if (non_esc[pinfo.obj_id] && st_bytes > 0u &&
                        (uint64_t)pinfo.offset <= alloca_sz &&
                        (uint64_t)st_bytes <= alloca_sz - (uint64_t)pinfo.offset &&
                        a_align >= st_align &&
                        (((uint64_t)pinfo.offset) % (uint64_t)st_align) == 0u) {
                        PirType st_ty   = st1->ty;
                        uint32_t st_fl  = st1->flags;
                        uint8_t st_tbaa = st1->tbaa;
                        uint32_t sline  = fn->blocks.data[join].src_line;
                        uint32_t sloc   = st1->loc_idx;
                        PirOperand v1   = scfg_norm_arg_ty(st1->operands[0], st_ty);

                        /* Insert `old = load p` in cond_bb before br (and before cmp/fcmp if safe). */
                        PirBlock *cbm = &fn->blocks.data[cb];
                        uint32_t ins_pos = cbm->insts.len - 1u;
                        if (ins_pos > 0u) {
                            const PirInst *btr = &fn->insts.data[cterm_id];
                            PirInstId prev_id = cbm->insts.data[ins_pos - 1u];
                            const PirInst *prev_i = &fn->insts.data[prev_id];
                            bool prev_is_cmp = (prev_i->op >= PIR_OP_CMP_EQ &&
                                                prev_i->op <= PIR_OP_CMP_GE_U) ||
                                               (prev_i->op >= PIR_OP_FCMP_OEQ &&
                                                prev_i->op <= PIR_OP_FCMP_UGE);
                            if (prev_is_cmp && btr->operands[0].kind == PIR_OPER_VAL &&
                                prev_i->results[0] == btr->operands[0].u.val) {
                                ins_pos--;
                            }
                        }
                        PirValueId old_v = pir_fn_new_val(mod, fn, "cselo", st_ty, (PirBlockId)cb,
                                                          PIR_INVALID_ID, 0u);
                        PirInst ldi = pir_make_inst(PIR_OP_LOAD, st_ty,
                                                    fn->insts.data[cterm_id].src_line, sloc);
                        ldi.align         = st_align;
                        ldi.tbaa          = st_tbaa;
                        ldi.operand_count = 1u;
                        ldi.operands      = pir_alloc_ops(mod, 1u);
                        ldi.operands[0]   = ptr;
                        ldi.results[0]    = old_v;
                        pir_block_insert_inst_at(fn, (PirBlockId)cb, ins_pos, ldi);

                        scfg_remove_inst_at(&fn->blocks.data[mid], st1_idx);

                        uint32_t pidx = fn->blocks.data[join].params.len;
                        PirValueId pv = pir_fn_new_val(mod, fn, "cselb", st_ty, join,
                                                       PIR_INVALID_ID, pidx);
                        PIR_VEC_PUSH(&fn->blocks.data[join].params, pv);
                        scfg_bt_append_arg(mod, &fn->insts.data[mj_id].targets[0], v1);
                        scfg_bt_append_arg(mod, &fn->insts.data[cterm_id].targets[join_side],
                                           pir_op_val(old_v, st_ty));

                        PirInst nst = pir_make_inst(PIR_OP_STORE, st_ty, sline, sloc);
                        nst.flags         = st_fl;
                        nst.align         = st_align;
                        nst.tbaa          = st_tbaa;
                        nst.operand_count = 2u;
                        nst.operands      = pir_alloc_ops(mod, 2u);
                        nst.operands[0]   = pir_op_val(pv, st_ty);
                        nst.operands[1]   = ptr;
                        pir_block_insert_inst_at(fn, join, 0u, nst);

                        changed = true;
                        break;
                    }
                }
            }
        }
    }

    free(non_esc);
    pir_dom_destroy(&dom);
    return changed;
}

static PirType scfg_inst_operand_type(const PirModule *mod, const PirFunction *fn,
                                      const PirInst *ins, uint32_t op_idx) {
    PirOperand op = ins->operands[op_idx];
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        return fn->values.data[op.u.val].type;
    }
    if (op.kind == PIR_OPER_SYM) {
        return op.has_explicit_type ? op.type : pir_type_ptr_as(pir_mod_global_addrspace(mod, &op));
    }
    if (!pir_type_is_void(op.type)) return op.type;
    if (ins->op == PIR_OP_PTR_ADD) {
        return (op_idx == 1u) ? ins->ty : pir_type_scalar(PIR_SCALAR_PTR);
    }
    if (pir_op_is_cast(ins->op) || ins->op == PIR_OP_EXTRACT || ins->op == PIR_OP_INSERT ||
        ins->op == PIR_OP_SPLAT || ins->op == PIR_OP_SHUFFLE) {
        return pir_type_scalar(PIR_SCALAR_VOID);
    }
    return ins->ty;
}

/* Locate instruction `target_iid` within the last `max_tail` non-dbg instructions of `blk`
 * (excluding terminator). Checks there is no call after it (and if `check_mem_after`, no
 * memory write, barrier, or trap after it). Returns index in `blk->insts` or UINT32_MAX. */
static uint32_t scfg_find_tail_inst(const PirModule *mod, const PirFunction *fn,
                                    const PirBlock *blk, PirInstId target_iid,
                                    uint32_t max_tail, bool check_mem_after) {
    if (blk->insts.len < 2u) return UINT32_MAX;
    uint32_t dist = 0u;
    for (uint32_t j = blk->insts.len - 1u; j-- > 0u; ) {
        PirInstId iid = blk->insts.data[j];
        const PirInst *ins = &fn->insts.data[iid];
        if (pir_inst_is_dbg(ins)) continue;
        dist++;
        if (dist > max_tail) return UINT32_MAX;
        if (iid == target_iid) return j;
        uint32_t eff = pir_inst_effects(mod, fn, ins);
        if ((eff & PIR_EFF_REAL_CALL) != 0u) return UINT32_MAX;
        if (check_mem_after) {
            if ((eff & (PIR_EFF_MAY_WRITE_MEM | PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_TRAP)) != 0u ||
                ins->op == PIR_OP_TRAP || ins->op == PIR_OP_TRAP_IF ||
                ins->op == PIR_OP_UNREACHABLE) {
                return UINT32_MAX;
            }
        }
    }
    return UINT32_MAX;
}

/* PHI Operation & Trailing-Load Factoring (GCC tree-ssa-phiopt):
 * For each reachable non-loop-header 2-pred block M (preds {B0,B1} both ending in jmp M):
 *  1. Two-arm pure op factoring (same op/ty/arity, <= 1 differing operand, commutative swap)
 *  2. Const-arm zext/sext/trunc factoring (when constant round-trips identically)
 *  3. Trailing non-volatile scalar load factoring (outside loops, non-raw-alloca ptrs) */
static bool factor_out_conditional_op_or_load(PirModule *mod, PirFunction *fn,
                                              const PirTargetSpec *target, const PirCfg *cfg) {
    uint32_t nblks = fn->blocks.len;
    if (nblks < 2u) return false;
    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;
    bool tight_regs = (target != NULL && target->caps.alloc_gpr > 0u &&
                       target->caps.alloc_gpr < 12u);
    uint32_t max_op_tail = tight_regs ? 2u : 4u;
    uint32_t max_trunc_bits = (uint32_t)ptr_bytes * 8u;
    if (target && target->caps.max_int_bits > 0u && target->caps.max_int_bits < max_trunc_bits) {
        max_trunc_bits = target->caps.max_int_bits;
    }

    PirDom dom;
    pir_dom_build(&dom, cfg);
    uint32_t *use_counts = NULL;
    uint32_t uc_nvals = 0u;
    bool *in_loop_blk = NULL;
    bool loops_checked = false;
    bool changed = false;

    for (uint32_t m = 1u; m < nblks; ++m) {
        if (!cfg->reachable[m] || cfg->preds[m].len != 2u) continue;
        if (cfg_block_is_loop_header(cfg, (PirBlockId)m)) continue;
        if (fn->blocks.data[m].params.len == 0u) continue;

        PirBlockId b0 = cfg->preds[m].data[0];
        PirBlockId b1 = cfg->preds[m].data[1];
        if (b0 == b1 || b0 == (PirBlockId)m || b1 == (PirBlockId)m ||
            b0 >= nblks || b1 >= nblks) {
            continue;
        }
        if (pir_dom_dominates(&dom, (PirBlockId)m, b0) ||
            pir_dom_dominates(&dom, (PirBlockId)m, b1)) {
            continue;
        }
        if (fn->blocks.data[b0].insts.len < 2u || fn->blocks.data[b1].insts.len < 2u) continue;
        PirInstId j0_id = fn->blocks.data[b0].insts.data[fn->blocks.data[b0].insts.len - 1u];
        PirInstId j1_id = fn->blocks.data[b1].insts.data[fn->blocks.data[b1].insts.len - 1u];
        if (fn->insts.data[j0_id].op != PIR_OP_JMP || fn->insts.data[j1_id].op != PIR_OP_JMP) {
            continue;
        }
        if (fn->insts.data[j0_id].targets[0].target != (PirBlockId)m ||
            fn->insts.data[j1_id].targets[0].target != (PirBlockId)m ||
            fn->insts.data[j0_id].targets[0].arg_count != fn->blocks.data[m].params.len ||
            fn->insts.data[j1_id].targets[0].arg_count != fn->blocks.data[m].params.len) {
            continue;
        }

        if (!use_counts) {
            use_counts = pir_fn_build_use_counts(fn);
            uc_nvals   = fn->values.len;
        }
        if (!loops_checked) {
            loops_checked = true;
            if (pir_cfg_has_backedge(cfg)) {
                in_loop_blk = (bool *)calloc(nblks, sizeof(bool));
                if (!in_loop_blk) abort();
                PirLoopInfo li;
                pir_loops_build(&li, cfg, &dom);
                for (uint32_t lx = 0u; lx < li.loops.len; ++lx) {
                    const PirLoop *lp = &li.loops.data[lx];
                    for (uint32_t bi = 0u; bi < lp->blocks.len; ++bi) {
                        if (lp->blocks.data[bi] < nblks) in_loop_blk[lp->blocks.data[bi]] = true;
                    }
                }
                pir_loops_destroy(&li);
            }
        }

        for (uint32_t k = fn->blocks.data[m].params.len; k-- > 0u; ) {
            PirOperand a0 = fn->insts.data[j0_id].targets[0].args[k];
            PirOperand a1 = fn->insts.data[j1_id].targets[0].args[k];
            if (pir_operand_eq_exact(a0, a1)) continue;
            PirValueId old_pk = fn->blocks.data[m].params.data[k];
            uint32_t sline = fn->blocks.data[m].src_line;

            /* Sub-case 1 & 3: Both args are single-use VALs defined in B0 and B1. */
            if (a0.kind == PIR_OPER_VAL && a1.kind == PIR_OPER_VAL &&
                a0.u.val < uc_nvals && a1.u.val < uc_nvals &&
                use_counts[a0.u.val] == 1u && use_counts[a1.u.val] == 1u) {
                PirValueId v0 = a0.u.val, v1 = a1.u.val;
                PirInstId id0 = fn->values.data[v0].def_inst;
                PirInstId id1 = fn->values.data[v1].def_inst;
                if (fn->values.data[v0].def_block == b0 && fn->values.data[v1].def_block == b1 &&
                    id0 != PIR_INVALID_ID && id1 != PIR_INVALID_ID &&
                    id0 < fn->insts.len && id1 < fn->insts.len) {
                    const PirInst *ins0 = &fn->insts.data[id0];
                    const PirInst *ins1 = &fn->insts.data[id1];

                    /* Sub-case 3: Trailing non-volatile scalar load factoring (outside loops). */
                    if ((!in_loop_blk || !in_loop_blk[m]) &&
                        ins0->op == PIR_OP_LOAD && ins1->op == PIR_OP_LOAD &&
                        ins0->ty.kind == PIR_TYPE_SCALAR && pir_type_eq(ins0->ty, ins1->ty) &&
                        ins0->operand_count == 1u && ins1->operand_count == 1u &&
                        ins0->results[0] == v0 && ins0->results[1] == PIR_INVALID_ID &&
                        ins1->results[0] == v1 && ins1->results[1] == PIR_INVALID_ID &&
                        (ins0->flags & (PIR_FLAG_VOLATILE | PIR_FLAG_TRAP |
                                        PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u &&
                        (ins1->flags & (PIR_FLAG_VOLATILE | PIR_FLAG_TRAP |
                                        PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                        PirOperand p0 = ins0->operands[0];
                        PirOperand p1 = ins1->operands[0];
                        PirType pt0 = scfg_resolve_ptr_op_ty(mod, fn, p0);
                        PirType pt1 = scfg_resolve_ptr_op_ty(mod, fn, p1);
                        if (p0.kind != PIR_OPER_SYM && p1.kind != PIR_OPER_SYM &&
                            !scfg_is_direct_alloca_ptr(fn, p0) &&
                            !scfg_is_direct_alloca_ptr(fn, p1) &&
                            pt0.kind == PIR_TYPE_SCALAR && pt0.u.scalar == PIR_SCALAR_PTR &&
                            pir_type_eq(pt0, pt1)) {
                            uint32_t pos0 = scfg_find_tail_inst(mod, fn, &fn->blocks.data[b0],
                                                                id0, 4u, true);
                            uint32_t pos1 = scfg_find_tail_inst(mod, fn, &fn->blocks.data[b1],
                                                                id1, 4u, true);
                            if (pos0 != UINT32_MAX && pos1 != UINT32_MAX) {
                                PirType ld_ty   = ins0->ty;
                                uint32_t ld_fl  = ins0->flags & ins1->flags;
                                uint32_t ld_al  = scfg_intersect_load_align(ins0->align, ins1->align,
                                                                            ld_ty, ptr_bytes);
                                uint8_t ld_tbaa = (ins0->tbaa == ins1->tbaa) ? ins0->tbaa : 0u;
                                uint32_t sloc   = ins0->loc_idx;

                                scfg_remove_inst_at(&fn->blocks.data[b0], pos0);
                                scfg_remove_inst_at(&fn->blocks.data[b1], pos1);
                                use_counts[v0] = 0u;
                                use_counts[v1] = 0u;

                                PirOperand lptr;
                                if (pir_operand_eq_exact(p0, p1) &&
                                    scfg_op_dominates_block(fn, &dom, p0, (PirBlockId)m)) {
                                    scfg_remove_block_param(mod, fn, cfg, (PirBlockId)m, k);
                                    lptr = p0;
                                } else {
                                    PirValueId np = pir_fn_new_val(mod, fn, "fldp", pt0,
                                                                   (PirBlockId)m, PIR_INVALID_ID, k);
                                    fn->blocks.data[m].params.data[k] = np;
                                    fn->insts.data[j0_id].targets[0].args[k] = scfg_norm_arg_ty(p0, pt0);
                                    fn->insts.data[j1_id].targets[0].args[k] = scfg_norm_arg_ty(p1, pt0);
                                    lptr = pir_op_val(np, pt0);
                                }

                                PirInst nld = pir_make_inst(PIR_OP_LOAD, ld_ty, sline, sloc);
                                nld.flags         = ld_fl;
                                nld.align         = ld_al;
                                nld.tbaa          = ld_tbaa;
                                nld.operand_count = 1u;
                                nld.operands      = pir_alloc_ops(mod, 1u);
                                nld.operands[0]   = lptr;
                                nld.results[0]    = old_pk;
                                pir_block_insert_inst_at(fn, (PirBlockId)m, 0u, nld);
                                changed = true;
                                continue;
                            }
                        }
                    }

                    /* Sub-case 1: Two-arm pure hoistable op factoring. */
                    if (ins0->op == ins1->op &&
                        ins0->op != PIR_OP_CONST && ins0->op != PIR_OP_COPY &&
                        ins0->op != PIR_OP_ADDR && ins0->op != PIR_OP_SELECT &&
                        pir_type_eq(ins0->ty, ins1->ty) &&
                        ins0->operand_count == ins1->operand_count &&
                        ins0->operand_count >= 1u && ins0->operand_count <= 3u &&
                        ins0->imm_u64 == ins1->imm_u64 &&
                        ins0->results[0] == v0 && ins0->results[1] == PIR_INVALID_ID &&
                        ins1->results[0] == v1 && ins1->results[1] == PIR_INVALID_ID) {
                        uint32_t eff0 = pir_inst_effects(mod, fn, ins0);
                        uint32_t eff1 = pir_inst_effects(mod, fn, ins1);
                        uint32_t bad_eff = PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL |
                                           PIR_EFF_MEM_BARRIER | PIR_EFF_MAY_READ_MEM |
                                           PIR_EFF_MAY_WRITE_MEM;
                        bool shuf_ok = true;
                        if (ins0->op == PIR_OP_SHUFFLE) {
                            if (ins0->shuffle_len != ins1->shuffle_len) {
                                shuf_ok = false;
                            } else {
                                for (uint32_t si = 0u; si < ins0->shuffle_len; ++si) {
                                    if (ins0->shuffle_mask[si] != ins1->shuffle_mask[si]) {
                                        shuf_ok = false;
                                        break;
                                    }
                                }
                            }
                        }
                        if (shuf_ok &&
                            (eff0 & PIR_EFF_PURE_HOISTABLE) != 0u && (eff0 & bad_eff) == 0u &&
                            (eff1 & PIR_EFF_PURE_HOISTABLE) != 0u && (eff1 & bad_eff) == 0u) {
                            uint32_t pos0 = scfg_find_tail_inst(mod, fn, &fn->blocks.data[b0],
                                                                id0, max_op_tail, false);
                            uint32_t pos1 = scfg_find_tail_inst(mod, fn, &fn->blocks.data[b1],
                                                                id1, max_op_tail, false);
                            if (pos0 != UINT32_MAX && pos1 != UINT32_MAX) {
                                /* Match operands (trying direct order, then swapped for commutative). */
                                uint32_t diff_cnt = 0u;
                                uint32_t diff_idx = UINT32_MAX;
                                bool swapped = false;
                                for (uint32_t oi = 0u; oi < ins0->operand_count; ++oi) {
                                    if (!pir_operand_eq_exact(ins0->operands[oi], ins1->operands[oi])) {
                                        diff_cnt++;
                                        diff_idx = oi;
                                    }
                                }
                                if (diff_cnt > 1u && ins0->operand_count == 2u &&
                                    scfg_inst_is_commutative(ins0) && scfg_inst_is_commutative(ins1)) {
                                    uint32_t sdiff = 0u;
                                    uint32_t sidx  = UINT32_MAX;
                                    if (!pir_operand_eq_exact(ins0->operands[0], ins1->operands[1])) {
                                        sdiff++; sidx = 0u;
                                    }
                                    if (!pir_operand_eq_exact(ins0->operands[1], ins1->operands[0])) {
                                        sdiff++; sidx = 1u;
                                    }
                                    if (sdiff <= 1u) {
                                        diff_cnt = sdiff;
                                        diff_idx = sidx;
                                        swapped  = true;
                                    }
                                }
                                if (diff_cnt <= 1u) {
                                    bool ops_ok = true;
                                    for (uint32_t oi = 0u; oi < ins0->operand_count; ++oi) {
                                        if (oi == diff_idx) continue;
                                        if (pir_op_is_tls_sym(mod, &ins0->operands[oi]) ||
                                            !scfg_op_dominates_block(fn, &dom, ins0->operands[oi],
                                                                     (PirBlockId)m)) {
                                            ops_ok = false;
                                            break;
                                        }
                                    }
                                    PirOperand xop, yop;
                                    PirType op_ty = pir_type_scalar(PIR_SCALAR_VOID);
                                    memset(&xop, 0, sizeof(xop));
                                    memset(&yop, 0, sizeof(yop));
                                    if (ops_ok && diff_cnt == 1u) {
                                        uint32_t idx1 = swapped ? (1u - diff_idx) : diff_idx;
                                        xop = ins0->operands[diff_idx];
                                        yop = ins1->operands[idx1];
                                        PirType tx = scfg_inst_operand_type(mod, fn, ins0, diff_idx);
                                        PirType ty = scfg_inst_operand_type(mod, fn, ins1, idx1);
                                        if (!pir_type_is_ssa(tx) || !pir_type_eq(tx, ty) ||
                                            xop.kind == PIR_OPER_SYM || yop.kind == PIR_OPER_SYM ||
                                            pir_op_is_tls_sym(mod, &xop) ||
                                            pir_op_is_tls_sym(mod, &yop)) {
                                            ops_ok = false;
                                        }
                                        if (ops_ok && ins0->op == PIR_OP_PTR_ADD && diff_idx == 0u &&
                                            (scfg_is_direct_alloca_ptr(fn, xop) ||
                                             scfg_is_direct_alloca_ptr(fn, yop))) {
                                            ops_ok = false;
                                        }
                                        op_ty = tx;
                                    }
                                    if (ops_ok) {
                                        PirInst ni = *ins0;
                                        ni.flags = ins0->flags & ins1->flags;
                                        pir_inst_clear_spec_flags(&ni);
                                        ni.src_line = sline;
                                        ni.operands = pir_alloc_ops(mod, ins0->operand_count);
                                        memcpy(ni.operands, ins0->operands,
                                               (size_t)ins0->operand_count * sizeof(PirOperand));
                                        ni.results[0] = old_pk;
                                        ni.results[1] = PIR_INVALID_ID;

                                        scfg_remove_inst_at(&fn->blocks.data[b0], pos0);
                                        scfg_remove_inst_at(&fn->blocks.data[b1], pos1);
                                        use_counts[v0] = 0u;
                                        use_counts[v1] = 0u;

                                        if (diff_cnt == 0u) {
                                            scfg_remove_block_param(mod, fn, cfg, (PirBlockId)m, k);
                                        } else {
                                            PirValueId np = pir_fn_new_val(mod, fn, "fopp", op_ty,
                                                                           (PirBlockId)m,
                                                                           PIR_INVALID_ID, k);
                                            fn->blocks.data[m].params.data[k] = np;
                                            fn->insts.data[j0_id].targets[0].args[k] =
                                                scfg_norm_arg_ty(xop, op_ty);
                                            fn->insts.data[j1_id].targets[0].args[k] =
                                                scfg_norm_arg_ty(yop, op_ty);
                                            ni.operands[diff_idx] = pir_op_val(np, op_ty);
                                        }
                                        pir_block_insert_inst_at(fn, (PirBlockId)m, 0u, ni);
                                        changed = true;
                                        continue;
                                    }
                                }
                            }
                        }
                    }
                }
            }

            /* Sub-case 2: Const-arm zext/sext/trunc factoring. */
            for (int var_side = 0; var_side < 2; ++var_side) {
                PirOperand a_var = (var_side == 0) ? a0 : a1;
                PirOperand a_cst = (var_side == 0) ? a1 : a0;
                PirBlockId b_var = (var_side == 0) ? b0 : b1;
                PirInstId  j_var = (var_side == 0) ? j0_id : j1_id;
                PirInstId  j_cst = (var_side == 0) ? j1_id : j0_id;

                if (a_var.kind != PIR_OPER_VAL || a_var.u.val >= uc_nvals ||
                    use_counts[a_var.u.val] != 1u) {
                    continue;
                }
                uint64_t c_val = 0u;
                if (!pir_op_const_int(fn, a_cst, &c_val)) continue;
                PirValueId vv = a_var.u.val;
                PirInstId cid = fn->values.data[vv].def_inst;
                if (fn->values.data[vv].def_block != b_var ||
                    cid == PIR_INVALID_ID || cid >= fn->insts.len) {
                    continue;
                }
                const PirBlock *vb = &fn->blocks.data[b_var];
                uint32_t last_idx = pir_block_prev_non_dbg(fn, vb, vb->insts.len - 1u);
                if (last_idx == UINT32_MAX || vb->insts.data[last_idx] != cid) continue;

                const PirInst *cins = &fn->insts.data[cid];
                if ((cins->op != PIR_OP_ZEXT && cins->op != PIR_OP_SEXT &&
                     cins->op != PIR_OP_TRUNC) ||
                    cins->operand_count != 1u ||
                    cins->results[0] != vv || cins->results[1] != PIR_INVALID_ID) {
                    continue;
                }
                PirOperand xop = cins->operands[0];
                if (xop.kind != PIR_OPER_VAL || xop.u.val >= fn->values.len) continue;
                PirType src_ty = fn->values.data[xop.u.val].type;
                PirType dst_ty = cins->ty;
                uint32_t src_bits = pir_scalar_int_bits(src_ty);
                uint32_t dst_bits = pir_scalar_int_bits(dst_ty);
                if ((src_bits != 8u && src_bits != 16u && src_bits != 32u && src_bits != 64u) ||
                    (dst_bits != 8u && dst_bits != 16u && dst_bits != 32u && dst_bits != 64u)) {
                    continue;
                }
                if (cins->op == PIR_OP_TRUNC && src_bits > max_trunc_bits) continue;

                uint64_t c_dst = c_val & pir_mask_bits(dst_bits);
                uint64_t c_src = 0u;
                bool rt_ok = false;
                if (cins->op == PIR_OP_ZEXT && src_bits < dst_bits) {
                    c_src = c_dst & pir_mask_bits(src_bits);
                    rt_ok = (c_src == c_dst);
                } else if (cins->op == PIR_OP_SEXT && src_bits < dst_bits) {
                    c_src = c_dst & pir_mask_bits(src_bits);
                    uint64_t c_rt = ((uint64_t)pir_sext_bits(c_src, src_bits)) & pir_mask_bits(dst_bits);
                    rt_ok = (c_rt == c_dst);
                } else if (cins->op == PIR_OP_TRUNC && src_bits > dst_bits) {
                    c_src = c_dst;
                    rt_ok = true;
                }
                if (!rt_ok) continue;

                PirOpcode cop = cins->op;
                uint32_t sloc = cins->loc_idx;
                scfg_remove_inst_at(&fn->blocks.data[b_var], last_idx);
                use_counts[vv] = 0u;

                PirValueId np = pir_fn_new_val(mod, fn, "fcstp", src_ty, (PirBlockId)m,
                                               PIR_INVALID_ID, k);
                fn->blocks.data[m].params.data[k] = np;
                fn->insts.data[j_var].targets[0].args[k] = xop;
                fn->insts.data[j_cst].targets[0].args[k] = pir_op_imm_i(c_src, false, src_ty);

                PirInst nci = pir_make_inst(cop, dst_ty, sline, sloc);
                nci.operand_count = 1u;
                nci.operands      = pir_alloc_ops(mod, 1u);
                nci.operands[0]   = pir_op_val(np, src_ty);
                nci.results[0]    = old_pk;
                pir_block_insert_inst_at(fn, (PirBlockId)m, 0u, nci);
                changed = true;
                break;
            }
        }
    }

    free(in_loop_blk);
    free(use_counts);
    pir_dom_destroy(&dom);
    return changed;
}

bool pir_opt_simplify_cfg_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target, bool aggressive) {
    if (fn->blocks.len == 0u) return false;
    bool any_changed = simplify_hints_and_noreturn(mod, fn);
    if (aggressive && lower_stdlib_abs_calls(mod, fn, target)) {
        any_changed = true;
    }
    PirCfg init_cfg;
    pir_cfg_build(&init_cfg, fn);
    bool have_init_cfg = true;
    if (prune_unreachable_blocks(fn, &init_cfg)) {
        any_changed = true;
        pir_cfg_destroy(&init_cfg);
        have_init_cfg = false;
    }
    if (aggressive && eliminate_self_tail_calls(mod, fn)) {
        any_changed = true;
        if (have_init_cfg) {
            pir_cfg_destroy(&init_cfg);
            have_init_cfg = false;
        }
    }
    uint32_t exit_sink_stubs = 0u;
    for (uint32_t iter = 0u; iter < 1024u; ++iter) {
        bool changed = false;
        if (fold_const_terminators(fn, target ? target->ptr_bytes : 8u)) {
            changed = true;
            any_changed = true;
            if (have_init_cfg) {
                pir_cfg_destroy(&init_cfg);
                have_init_cfg = false;
            }
        }

        PirCfg cfg;
        if (have_init_cfg) {
            cfg = init_cfg;
            have_init_cfg = false;
        } else {
            pir_cfg_build(&cfg, fn);
        }
        if (prune_unreachable_blocks(fn, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && fold_range_branch_chains(mod, fn, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && fold_eq_chains_to_bitmask(mod, fn, target, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && fold_single_bit_diff_eq(mod, fn, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && ifcombine_bit_tests(mod, fn, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && fold_switch_to_bitmask(mod, fn, target, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && switch_to_lookup_table(mod, fn, target, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && hoist_diamond_common(mod, fn, target, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && elim_dom_bool_params(mod, fn, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && cselim_sink_stores(mod, fn, target, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && factor_out_conditional_op_or_load(mod, fn, target, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && if_convert_diamonds(mod, fn, target, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (merge_single_pred(mod, fn, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && thread_const_param_branches(mod, fn, target, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && thread_known_cond_branches(mod, fn, target, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && thread_implied_range_branches(mod, fn, &cfg)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (aggressive && sink_loop_exit_edge_insts(mod, fn, &cfg, &exit_sink_stubs)) {
            any_changed = true;
            pir_cfg_destroy(&cfg);
            continue;
        }
        if (thread_empty_jumps(mod, fn, &cfg)) {
            changed = true;
            any_changed = true;
        }
        pir_cfg_destroy(&cfg);
        if (!changed) break;
    }
    /* Always prune any blocks emptied on the final iteration (e.g., if the cap was hit). */
    if (any_changed) {
        PirCfg final_cfg;
        pir_cfg_build(&final_cfg, fn);
        (void)prune_unreachable_blocks(fn, &final_cfg);
        pir_cfg_destroy(&final_cfg);
        pir_fn_sanitize_dbg_refs(fn);
    }
    return any_changed;
}

void pir_opt_simplify_cfg(PirModule *mod, PirFunction *fn, const PirTargetSpec *target, bool aggressive) {
    (void)pir_opt_simplify_cfg_ex(mod, fn, target, aggressive);
}

static void split_one_edge(PirModule *mod, PirFunction *fn, PirInstId term_id,
                           uint32_t target_idx, PirBlockId dest) {
    PirBlockId e = pir_fn_new_block(mod, fn, "edge", fn->insts.data[term_id].src_line);
    PirBranchTarget *bt = pir_inst_target(&fn->insts.data[term_id], target_idx);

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

bool pir_opt_edge_split_ex(PirModule *mod, PirFunction *fn) {
    if (fn->blocks.len == 0u) return false;
    PirCfg cfg;
    pir_cfg_build(&cfg, fn);

    uint32_t orig_n = fn->blocks.len;
    /* Tally true incoming edge multiplicity across every target slot of every reachable
     * terminator (without deduplicating parallel edges from the same predecessor block). */
    uint32_t *in_edges = (uint32_t *)calloc(orig_n, sizeof(uint32_t));
    if (!in_edges) abort();
    for (uint32_t a = 0u; a < orig_n; ++a) {
        if (!cfg.reachable[a]) continue;
        const PirBlock *ba = &fn->blocks.data[a];
        if (ba->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[ba->insts.data[ba->insts.len - 1u]];
        uint32_t nt = pir_inst_target_count(term);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBlockId dst = pir_inst_target_const(term, ti)->target;
            if (dst < orig_n) in_edges[dst]++;
        }
    }

    bool changed = false;
    for (uint32_t a = 0u; a < orig_n; ++a) {
        if (!cfg.reachable[a]) continue;
        PirBlock *ba = &fn->blocks.data[a];
        if (ba->insts.len == 0u) continue;
        PirInstId term_id = ba->insts.data[ba->insts.len - 1u];
        uint32_t nt = pir_inst_target_count(&fn->insts.data[term_id]);
        if (nt > 1u) {
            for (uint32_t ti = 0u; ti < nt; ++ti) {
                PirBlockId dst = pir_inst_target(&fn->insts.data[term_id], ti)->target;
                if (dst < orig_n && in_edges[dst] > 1u &&
                    fn->blocks.data[dst].params.len > 0u) {
                    split_one_edge(mod, fn, term_id, ti, dst);
                    changed = true;
                }
            }
        }
    }

    free(in_edges);
    pir_cfg_destroy(&cfg);
    return changed;
}

void pir_opt_edge_split(PirModule *mod, PirFunction *fn) {
    (void)pir_opt_edge_split_ex(mod, fn);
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
        uint32_t nt = pir_inst_target_count(ins);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBranchTarget *bt = pir_inst_target(ins, ti);
            replace_val_in_ops(bt->args, bt->arg_count, old_v, new_v);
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

static bool scfg_seme_op_is_loop_inv(const PirModule *mod, const PirFunction *fn,
                                     const PirDom *dom, const PirLoop *lp,
                                     PirOperand op, uint32_t depth) {
    if (op.kind == PIR_OPER_UNDEF || pir_op_is_tls_sym(mod, &op)) return false;
    if (op.kind != PIR_OPER_VAL) return true;
    if (op.u.val >= fn->values.len) return false;
    PirValueId v = op.u.val;
    PirBlockId db = fn->values.data[v].def_block;
    if (db == PIR_INVALID_ID) return true;
    if (db >= lp->num_blocks || !lp->in_loop[db]) {
        return db < dom->num_blocks && pir_dom_dominates(dom, db, lp->header);
    }
    if (depth >= 6u) return false;
    PirInstId did = fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    const PirInst *dins = &fn->insts.data[did];
    if (pir_inst_result_count(dins) != 1u || dins->results[0] != v) return false;
    uint32_t eff = pir_inst_effects(mod, fn, dins);
    if ((eff & PIR_EFF_PURE_HOISTABLE) == 0u ||
        (eff & (PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM |
                PIR_EFF_MAY_TRAP | PIR_EFF_REAL_CALL | PIR_EFF_MEM_BARRIER)) != 0u) {
        return false;
    }
    for (uint32_t oi = 0u; oi < dins->operand_count; ++oi) {
        if (!scfg_seme_op_is_loop_inv(mod, fn, dom, lp, dins->operands[oi], depth + 1u)) {
            return false;
        }
    }
    return true;
}

/* Multi-Block SEME Loop Header Copying (GCC tree-ssa-loop-ch):
 * Copies a single-entry multi-exit header chain H_0..H_{k-1} (k <= 3, <= 16 non-dbg insts,
 * <= 2 non-volatile scalar loads, zero calls/stores/barriers/allocas, <= 6 live-out params)
 * into preheader copies H'_0..H'_{k-1} so H_0..H_{k-1} become bottom tests and new_hdr
 * becomes the loop header. Any strictly loop-invariant H_i exit branch is folded to jmp
 * inside the loop body. */
static bool try_copy_seme_loop_header(PirModule *mod, PirFunction *fn, const PirCfg *cfg,
                                      const PirDom *dom, uint32_t orig_nblks,
                                      bool allow_multi_exit_rot, bool *seme_copied) {
    enum {
        MAX_SEME_CHAIN    = 3u,
        MAX_SEME_INSTS    = 16u,
        MAX_SEME_LOADS    = 2u,
        MAX_SEME_LIVEOUT  = 6u,
        MAX_SEME_H0_PARAM = 16u,
        MAX_SEME_CDEFS    = 32u
    };
    PirLoopInfo li;
    pir_loops_build(&li, cfg, dom);
    bool changed = false;

    for (uint32_t lx = 0u; lx < li.loops.len && !changed; ++lx) {
        const PirLoop *lp = &li.loops.data[lx];
        PirBlockId h0 = lp->header;
        if (h0 == 0u || h0 >= orig_nblks || seme_copied[h0] || !cfg->reachable[h0]) continue;
        if (fn->blocks.data[h0].params.len > MAX_SEME_H0_PARAM) continue;

        uint32_t n_out_preds = 0u;
        uint32_t n_in_preds  = 0u;
        bool has_br_exit_latch = false;
        bool self_backedge     = false;
        for (uint32_t pi = 0u; pi < cfg->preds[h0].len; ++pi) {
            PirBlockId pb = cfg->preds[h0].data[pi];
            if (!cfg->reachable[pb]) continue;
            if (pb < lp->num_blocks && lp->in_loop[pb]) {
                if (pb == h0) { self_backedge = true; break; }
                n_in_preds++;
                const PirBlock *pblk = &fn->blocks.data[pb];
                if (pblk->insts.len > 0u) {
                    const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                    if (pt->op == PIR_OP_BR) {
                        PirBlockId ot = (pt->targets[0].target == h0) ? pt->targets[1].target
                                      : (pt->targets[1].target == h0) ? pt->targets[0].target
                                      : PIR_INVALID_ID;
                        if (ot != PIR_INVALID_ID && (ot >= lp->num_blocks || !lp->in_loop[ot])) {
                            has_br_exit_latch = true;
                        }
                    }
                }
            } else {
                n_out_preds++;
            }
        }
        if (self_backedge || n_out_preds == 0u || n_in_preds == 0u) continue;

        /* Greedily build single-entry multi-exit chain H_0..H_{k-1} -> new_hdr. */
        PirBlockId chain[MAX_SEME_CHAIN];
        uint32_t   body_side[MAX_SEME_CHAIN];
        PirBlockId exit_blk[MAX_SEME_CHAIN];
        uint32_t   k = 0u;
        uint32_t   total_insts = 0u;
        uint32_t   total_loads = 0u;
        PirBlockId new_hdr = PIR_INVALID_ID;

        PirBlockId cur = h0;
        while (k < MAX_SEME_CHAIN) {
            if (cur == 0u || cur >= orig_nblks || seme_copied[cur] || !cfg->reachable[cur] ||
                cur >= lp->num_blocks || !lp->in_loop[cur]) {
                break;
            }
            const PirBlock *cblk = &fn->blocks.data[cur];
            if (k > 0u) {
                if (cfg->preds[cur].len != 1u || cfg->preds[cur].data[0] != chain[k - 1u] ||
                    cblk->params.len != 0u) {
                    break;
                }
            }
            uint32_t cur_real = pir_block_non_dbg_count(fn, cblk);
            if (cblk->insts.len == 0u || cur_real == 0u || total_insts + cur_real > MAX_SEME_INSTS) {
                break;
            }
            const PirInst *cterm = &fn->insts.data[cblk->insts.data[cblk->insts.len - 1u]];
            if (cterm->op != PIR_OP_BR ||
                cterm->targets[0].target == cterm->targets[1].target) {
                break;
            }

            bool blk_ok = true;
            uint32_t cur_loads = 0u;
            for (uint32_t j = 0u; j + 1u < cblk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[cblk->insts.data[j]];
                if (pir_inst_is_dbg(ins)) continue;
                if (is_pure_speculatable_alu(mod, fn, ins, true)) continue;
                if (ins->op == PIR_OP_LOAD && (ins->flags & PIR_FLAG_VOLATILE) == 0u &&
                    ins->ty.kind == PIR_TYPE_SCALAR && ins->operand_count == 1u &&
                    ins->results[0] != PIR_INVALID_ID && ins->results[1] == PIR_INVALID_ID &&
                    !pir_op_is_tls_sym(mod, &ins->operands[0]) &&
                    total_loads + cur_loads < MAX_SEME_LOADS) {
                    cur_loads++;
                    continue;
                }
                blk_ok = false;
                break;
            }
            if (!blk_ok) break;

            PirBlockId t0 = cterm->targets[0].target;
            PirBlockId t1 = cterm->targets[1].target;
            bool in0 = (t0 < lp->num_blocks && lp->in_loop[t0]);
            bool in1 = (t1 < lp->num_blocks && lp->in_loop[t1]);
            if (in0 == in1) break;
            uint32_t bside = in0 ? 0u : 1u;
            uint32_t eside = 1u - bside;
            PirBlockId nxt = cterm->targets[bside].target;
            PirBlockId ex  = cterm->targets[eside].target;
            if (ex == 0u || ex >= fn->blocks.len || nxt == 0u || nxt >= orig_nblks ||
                !cfg->reachable[nxt] || cterm->targets[bside].arg_count != 0u ||
                fn->blocks.data[nxt].params.len != 0u) {
                break;
            }
            if (cfg->preds[nxt].len != 1u || cfg->preds[nxt].data[0] != cur) break;
            bool dup_nxt = (nxt == cur);
            for (uint32_t ci = 0u; ci < k && !dup_nxt; ++ci) {
                if (chain[ci] == nxt) dup_nxt = true;
            }
            if (dup_nxt) break;

            bool dom_all_latches = true;
            for (uint32_t pi = 0u; pi < cfg->preds[h0].len; ++pi) {
                PirBlockId pb = cfg->preds[h0].data[pi];
                if (cfg->reachable[pb] && pb < lp->num_blocks && lp->in_loop[pb]) {
                    if (!pir_dom_dominates(dom, nxt, pb)) {
                        dom_all_latches = false;
                        break;
                    }
                }
            }
            if (!dom_all_latches) break;

            chain[k]     = cur;
            body_side[k] = bside;
            exit_blk[k]  = ex;
            total_insts += cur_real;
            total_loads += cur_loads;
            k++;
            new_hdr = nxt;
            cur     = nxt;
        }
        if (k == 0u || new_hdr == PIR_INVALID_ID) continue;

        bool inv_cond[MAX_SEME_CHAIN];
        bool any_inv = false;
        for (uint32_t ci = 0u; ci < k; ++ci) {
            const PirBlock *cblk = &fn->blocks.data[chain[ci]];
            const PirInst *cterm = &fn->insts.data[cblk->insts.data[cblk->insts.len - 1u]];
            inv_cond[ci] = scfg_seme_op_is_loop_inv(mod, fn, dom, lp, cterm->operands[0], 0u);
            if (inv_cond[ci]) any_inv = true;
        }

        /* Only perform multi-block SEME header copying (k >= 2) when it strictly eliminates a
         * loop-invariant exit branch inside the loop body (k == 1 is handled by unswitch/k=1 rotate). */
        (void)has_br_exit_latch;
        if (k < 2u || !any_inv) continue;

        /* Collect all values defined in chain[0..k-1]. */
        PirValueId cdefs[MAX_SEME_CDEFS];
        uint32_t   cdef_ci[MAX_SEME_CDEFS];
        uint32_t   n_cdefs = 0u;
        bool       defs_ok = true;
        for (uint32_t pk = 0u; pk < fn->blocks.data[h0].params.len; ++pk) {
            if (n_cdefs >= MAX_SEME_CDEFS) { defs_ok = false; break; }
            cdefs[n_cdefs]   = fn->blocks.data[h0].params.data[pk];
            cdef_ci[n_cdefs] = 0u;
            n_cdefs++;
        }
        for (uint32_t ci = 0u; ci < k && defs_ok; ++ci) {
            const PirBlock *cblk = &fn->blocks.data[chain[ci]];
            for (uint32_t j = 0u; j + 1u < cblk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[cblk->insts.data[j]];
                if (pir_inst_is_dbg(ins)) continue;
                if (ins->results[0] != PIR_INVALID_ID) {
                    if (n_cdefs >= MAX_SEME_CDEFS) { defs_ok = false; break; }
                    cdefs[n_cdefs]   = ins->results[0];
                    cdef_ci[n_cdefs] = ci;
                    n_cdefs++;
                }
            }
        }
        if (!defs_ok) continue;

        bool used_in_nhdr[MAX_SEME_CDEFS];
        PirBlockId exit_target_blk[MAX_SEME_CDEFS];
        memset(used_in_nhdr, 0, sizeof(used_in_nhdr));
        for (uint32_t di = 0u; di < n_cdefs; ++di) exit_target_blk[di] = PIR_INVALID_ID;

        bool escaped = false;
        uint32_t orig_nblks_cur = fn->blocks.len;
        for (uint32_t ob = 0u; ob < orig_nblks_cur && !escaped; ++ob) {
            if (!cfg->reachable[ob]) continue;
            bool ob_in_chain = false;
            for (uint32_t ci = 0u; ci < k; ++ci) {
                if (chain[ci] == (PirBlockId)ob) { ob_in_chain = true; break; }
            }
            if (ob_in_chain) continue;

            bool ob_in_nhdr = pir_dom_dominates(dom, new_hdr, (PirBlockId)ob);
            const PirBlock *oblk = &fn->blocks.data[ob];
            for (uint32_t di = 0u; di < n_cdefs && !escaped; ++di) {
                if (!pir_block_uses_val(fn, oblk, cdefs[di])) continue;
                if (ob_in_nhdr) {
                    used_in_nhdr[di] = true;
                } else {
                    PirBlockId dom_ex = PIR_INVALID_ID;
                    for (uint32_t ci = 0u; ci < k; ++ci) {
                        if (pir_dom_dominates(dom, exit_blk[ci], (PirBlockId)ob)) {
                            dom_ex = exit_blk[ci];
                            break;
                        }
                    }
                    if (dom_ex == PIR_INVALID_ID ||
                        (exit_target_blk[di] != PIR_INVALID_ID && exit_target_blk[di] != dom_ex)) {
                        escaped = true;
                        break;
                    }
                    exit_target_blk[di] = dom_ex;
                }
            }
        }

        /* Verify every exit block receiving threaded params has only valid predecessors. */
        for (uint32_t di = 0u; di < n_cdefs && !escaped; ++di) {
            PirBlockId ex = exit_target_blk[di];
            if (ex == PIR_INVALID_ID) continue;
            for (uint32_t pb = 0u; pb < orig_nblks_cur && !escaped; ++pb) {
                const PirBlock *pblk = &fn->blocks.data[pb];
                if (pblk->insts.len == 0u) continue;
                const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                uint32_t pnt = pir_inst_target_count(pt);
                for (uint32_t ti = 0u; ti < pnt; ++ti) {
                    if (pir_inst_target_const(pt, ti)->target != ex) continue;
                    if (!cfg->reachable[pb]) { escaped = true; break; }
                    uint32_t pb_ci = UINT32_MAX;
                    for (uint32_t ci = 0u; ci < k; ++ci) {
                        if (chain[ci] == (PirBlockId)pb) { pb_ci = ci; break; }
                    }
                    if (pb_ci != UINT32_MAX) {
                        if (pb_ci < cdef_ci[di]) { escaped = true; break; }
                    } else if (pir_dom_dominates(dom, new_hdr, (PirBlockId)pb)) {
                        used_in_nhdr[di] = true;
                    } else {
                        escaped = true;
                        break;
                    }
                }
            }
        }

        uint32_t n_nhdr_params = 0u;
        uint32_t n_exit_params = 0u;
        for (uint32_t di = 0u; di < n_cdefs && !escaped; ++di) {
            if (used_in_nhdr[di]) {
                if (!pir_type_is_ssa(fn->values.data[cdefs[di]].type)) { escaped = true; break; }
                n_nhdr_params++;
            }
            if (exit_target_blk[di] != PIR_INVALID_ID) {
                if (!pir_type_is_ssa(fn->values.data[cdefs[di]].type)) { escaped = true; break; }
                n_exit_params++;
            }
        }
        if (escaped || n_nhdr_params + n_exit_params > MAX_SEME_LIVEOUT) continue;
        if (!allow_multi_exit_rot && n_exit_params > 2u) continue;

        /* Execute SEME header copy: H'_0..H'_{k-1} preheader copies, H_0..H_{k-1} bottom tests. */
        uint32_t orig_nvals = fn->values.len;
        PirBlockId copy_blk[MAX_SEME_CHAIN];
        for (uint32_t ci = 0u; ci < k; ++ci) {
            copy_blk[ci] = pir_fn_new_block(mod, fn, "lch", fn->blocks.data[chain[ci]].src_line);
        }

        PirValueId *val_map = (PirValueId *)malloc((orig_nvals > 0u ? orig_nvals : 1u) * sizeof(PirValueId));
        PirBlockId *blk_map = (PirBlockId *)malloc((orig_nblks_cur > 0u ? orig_nblks_cur : 1u) * sizeof(PirBlockId));
        if (!val_map || !blk_map) abort();
        for (uint32_t v = 0u; v < orig_nvals; ++v)     val_map[v] = PIR_INVALID_ID;
        for (uint32_t b = 0u; b < orig_nblks_cur; ++b) blk_map[b] = PIR_INVALID_ID;
        for (uint32_t ci = 0u; ci < k; ++ci)           blk_map[chain[ci]] = copy_blk[ci];

        /* Create H'_0 params mirroring H_0 params. */
        uint32_t h0_nparams = fn->blocks.data[h0].params.len;
        for (uint32_t pk = 0u; pk < h0_nparams; ++pk) {
            PirValueId opv = fn->blocks.data[h0].params.data[pk];
            PirType pty    = fn->values.data[opv].type;
            PirValueId npv = pir_fn_new_val(mod, fn, "lchp", pty, copy_blk[0], PIR_INVALID_ID, pk);
            PIR_VEC_PUSH(&fn->blocks.data[copy_blk[0]].params, npv);
            val_map[opv] = npv;
        }

        /* Redirect all reachable outside-loop edges targeting H_0 to H'_0. */
        for (uint32_t pb = 0u; pb < orig_nblks_cur; ++pb) {
            if (!cfg->reachable[pb] || (pb < lp->num_blocks && lp->in_loop[pb])) continue;
            PirBlock *pblk = &fn->blocks.data[pb];
            if (pblk->insts.len == 0u) continue;
            PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
            uint32_t pnt = pir_inst_target_count(pt);
            for (uint32_t ti = 0u; ti < pnt; ++ti) {
                PirBranchTarget *bt = pir_inst_target(pt, ti);
                if (bt->target == h0) bt->target = copy_blk[0];
            }
        }

        /* Step A: Thread exit-used values through their exit blocks before Step B/C. */
        for (uint32_t di = 0u; di < n_cdefs; ++di) {
            PirBlockId ex = exit_target_blk[di];
            if (ex == PIR_INVALID_ID) continue;
            PirValueId dv = cdefs[di];
            PirType dty   = fn->values.data[dv].type;
            PirValueId ep = pir_fn_new_val(mod, fn, "lche", dty, ex, PIR_INVALID_ID,
                                           fn->blocks.data[ex].params.len);
            PIR_VEC_PUSH(&fn->blocks.data[ex].params, ep);
            for (uint32_t ob = 0u; ob < orig_nblks_cur; ++ob) {
                if (cfg->reachable[ob] && pir_dom_dominates(dom, ex, (PirBlockId)ob)) {
                    replace_val_in_block(fn, (PirBlockId)ob, dv, ep);
                }
            }
            for (uint32_t pb = 0u; pb < orig_nblks_cur; ++pb) {
                if (!cfg->reachable[pb]) continue;
                PirBlock *pblk = &fn->blocks.data[pb];
                if (pblk->insts.len == 0u) continue;
                PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                uint32_t pnt = pir_inst_target_count(pt);
                for (uint32_t ti = 0u; ti < pnt; ++ti) {
                    PirBranchTarget *bt = pir_inst_target(pt, ti);
                    if (bt->target == ex) {
                        scfg_bt_append_arg(mod, bt, pir_op_val(dv, dty));
                    }
                }
            }
        }

        /* Step B: Thread live-into-body values as block params on new_hdr. */
        PirInstId last_c_term_id = fn->blocks.data[chain[k - 1u]].insts.data[
            fn->blocks.data[chain[k - 1u]].insts.len - 1u];
        for (uint32_t di = 0u; di < n_cdefs; ++di) {
            if (!used_in_nhdr[di]) continue;
            PirValueId dv = cdefs[di];
            PirType dty   = fn->values.data[dv].type;
            PirValueId bp = pir_fn_new_val(mod, fn, "lchb", dty, new_hdr, PIR_INVALID_ID,
                                           fn->blocks.data[new_hdr].params.len);
            PIR_VEC_PUSH(&fn->blocks.data[new_hdr].params, bp);
            for (uint32_t ob = 0u; ob < orig_nblks_cur; ++ob) {
                if (cfg->reachable[ob] && pir_dom_dominates(dom, new_hdr, (PirBlockId)ob)) {
                    replace_val_in_block(fn, (PirBlockId)ob, dv, bp);
                }
            }
            scfg_bt_append_arg(mod, &fn->insts.data[last_c_term_id].targets[body_side[k - 1u]],
                               pir_op_val(dv, dty));
        }

        /* Step C: Clone H_0..H_{k-1} into H'_0..H'_{k-1} in forward order. */
        for (uint32_t ci = 0u; ci < k; ++ci) {
            uint32_t raw_len = fn->blocks.data[chain[ci]].insts.len;
            for (uint32_t j = 0u; j < raw_len; ++j) {
                PirInstId iid = fn->blocks.data[chain[ci]].insts.data[j];
                PirInst orig  = fn->insts.data[iid];
                if (pir_inst_is_dbg(&orig)) continue;
                PirInst ni = pir_clone_inst_remapped(mod, fn, copy_blk[ci], &orig,
                                                     val_map, orig_nvals,
                                                     blk_map, orig_nblks_cur, "lch");
                pir_fn_append_inst(fn, &fn->blocks.data[copy_blk[ci]].insts, ni);
            }
        }

        /* Step D: Fold any strictly loop-invariant exit branch inside the in-loop H_0..H_{k-1}. */
        for (uint32_t ci = 0u; ci < k; ++ci) {
            if (!inv_cond[ci]) continue;
            PirBlock *cblk = &fn->blocks.data[chain[ci]];
            PirInst *tmut  = &fn->insts.data[cblk->insts.data[cblk->insts.len - 1u]];
            PirBranchTarget b_tgt = tmut->targets[body_side[ci]];
            tmut->op            = PIR_OP_JMP;
            tmut->operand_count = 0u;
            tmut->operands      = NULL;
            tmut->targets[0]    = b_tgt;
            memset(&tmut->targets[1], 0, sizeof(tmut->targets[1]));
            tmut->targets[1].target = PIR_INVALID_ID;
        }

        for (uint32_t ci = 0u; ci < k; ++ci) seme_copied[chain[ci]] = true;
        free(val_map);
        free(blk_map);
        changed = true;
    }

    pir_loops_destroy(&li);
    return changed;
}

static bool try_rotate_one_loop(PirModule *mod, PirFunction *fn, const PirCfg *cfg,
                                const PirDom *dom, uint32_t orig_nblks,
                                bool allow_multi_exit_rot, bool *seme_copied) {
    enum { MAX_ROT_PARAMS = 16u, MAX_ROT_ALU = 12u };
    for (uint32_t h = 1u; h < fn->blocks.len; ++h) {
        if (!cfg->reachable[h] || cfg->preds[h].len < 2u) continue;
        const PirBlock *hb = &fn->blocks.data[h];
        uint32_t hb_real = pir_block_non_dbg_count(fn, hb);
        if (hb->insts.len == 0u || hb_real == 0u || hb_real > MAX_ROT_ALU ||
            hb->params.len > MAX_ROT_PARAMS) {
            continue;
        }

        uint32_t term_pos = hb->insts.len - 1u;
        const PirInst *hterm = &fn->insts.data[hb->insts.data[term_pos]];
        if (hterm->op != PIR_OP_BR) continue;

        PirInstId h_alu_iids[MAX_ROT_ALU];
        uint32_t n_alu = 0u;
        bool alu_ok = true;
        uint32_t n_loads = 0u;
        for (uint32_t j = 0u; j < term_pos; ++j) {
            PirInstId hiid = hb->insts.data[j];
            const PirInst *hi = &fn->insts.data[hiid];
            if (pir_inst_is_dbg(hi)) continue;
            if (n_alu >= MAX_ROT_ALU) { alu_ok = false; break; }
            if (is_pure_speculatable_alu(mod, fn, hi, true)) {
                h_alu_iids[n_alu++] = hiid;
                continue;
            }
            if (hi->op == PIR_OP_LOAD && (hi->flags & PIR_FLAG_VOLATILE) == 0u &&
                hi->ty.kind == PIR_TYPE_SCALAR &&
                hi->results[0] != PIR_INVALID_ID && hi->results[1] == PIR_INVALID_ID &&
                n_loads < 2u) {
                n_loads++;
                h_alu_iids[n_alu++] = hiid;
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
        uint32_t lback_ti = UINT32_MAX;
        bool latch_is_br = false;
        if (lterm->op == PIR_OP_JMP && lterm->targets[0].target == h) {
            lback_ti = 0u;
        } else if (lterm->op == PIR_OP_BR) {
            if (lterm->targets[0].target == h && lterm->targets[1].target != h) {
                lback_ti = 0u;
                latch_is_br = true;
            } else if (lterm->targets[1].target == h && lterm->targets[0].target != h) {
                lback_ti = 1u;
                latch_is_br = true;
            }
        }
        if (lback_ti == UINT32_MAX) continue;
        /* For conditional BR latches, only rotate tiny pure header checks from the original
         * CFG (creating a single latch-test block >= orig_nblks so rotation always terminates). */
        if (latch_is_br && (h >= orig_nblks || latch >= orig_nblks || n_loads > 0u || hb_real > 4u)) {
            continue;
        }
        uint32_t nparams = hb->params.len;
        if (lterm->targets[lback_ti].arg_count != nparams) continue;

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
             *          threaded through new params on E whenever EVERY block in the function
             *          targeting E is reachable and lies in {H} U dom(B) (handles both 1-exit
             *          loops and 2-exit scan/search loops where body also breaks to E!).
             *          Results used inside dom(B) are threaded as params on B. */
            bool escaped = false;
            bool param_ext_used[MAX_ROT_PARAMS];
            memset(param_ext_used, 0, sizeof(param_ext_used));
            bool alu_ext_used[MAX_ROT_ALU];
            bool alu_in_b[MAX_ROT_ALU];
            memset(alu_ext_used, 0, sizeof(alu_ext_used));
            memset(alu_in_b, 0, sizeof(alu_in_b));
            uint32_t n_ext_params  = 0u;
            uint32_t n_ext_alu     = 0u;
            uint32_t n_alu_in_b    = 0u;
            bool e_single_pred = (cfg->preds[e].len == 1u && cfg->preds[e].data[0] == h);
            bool compact_single_exit_ok = false;
            if (!e_single_pred && !allow_multi_exit_rot &&
                hb_real <= 10u && nparams <= 4u && n_loads <= 1u) {
                uint32_t nblks = fn->blocks.len;
                uint8_t *in_nat = (uint8_t *)calloc(nblks, sizeof(uint8_t));
                PirBlockId *lstack = (PirBlockId *)malloc(nblks * sizeof(PirBlockId));
                if (!in_nat || !lstack) abort();
                in_nat[h] = 1u;
                uint32_t sp = 0u;
                uint32_t body_blocks = 0u;
                if (latch < nblks && !in_nat[latch]) {
                    in_nat[latch] = 1u;
                    lstack[sp++] = latch;
                    body_blocks++;
                }
                while (sp > 0u && body_blocks <= 4u) {
                    PirBlockId cur = lstack[--sp];
                    for (uint32_t pi = 0u; pi < cfg->preds[cur].len; ++pi) {
                        PirBlockId pp = cfg->preds[cur].data[pi];
                        if (pp < nblks && cfg->reachable[pp] && !in_nat[pp]) {
                            in_nat[pp] = 1u;
                            lstack[sp++] = pp;
                            body_blocks++;
                            if (body_blocks > 4u) break;
                        }
                    }
                }
                if (body_blocks >= 1u && body_blocks <= 4u) {
                    uint32_t total_insts = hb_real;
                    uint32_t loop_loads = n_loads;
                    bool single_exit_blk = true;
                    for (uint32_t nb_i = 0u; nb_i < nblks && single_exit_blk; ++nb_i) {
                        if (!in_nat[nb_i]) continue;
                        const PirBlock *nblk = &fn->blocks.data[nb_i];
                        if (nb_i != h) {
                            total_insts += pir_block_non_dbg_count(fn, nblk);
                            for (uint32_t j = 0u; j < nblk->insts.len; ++j) {
                                if (fn->insts.data[nblk->insts.data[j]].op == PIR_OP_LOAD) {
                                    loop_loads++;
                                }
                            }
                        }
                        if (nblk->insts.len == 0u) { single_exit_blk = false; break; }
                        const PirInst *nt_ins = &fn->insts.data[nblk->insts.data[nblk->insts.len - 1u]];
                        uint32_t ntc = pir_inst_target_count(nt_ins);
                        for (uint32_t ti = 0u; ti < ntc; ++ti) {
                            PirBlockId tg = pir_inst_target_const(nt_ins, ti)->target;
                            if (tg >= nblks || (!in_nat[tg] && tg != e)) {
                                single_exit_blk = false;
                                break;
                            }
                        }
                    }
                    if (single_exit_blk && total_insts <= 36u && loop_loads <= 1u) {
                        compact_single_exit_ok = true;
                    }
                }
                free(lstack);
                free(in_nat);
            }
            bool e_can_add_params = e_single_pred || allow_multi_exit_rot || compact_single_exit_ok;
            for (uint32_t pb = 0u; pb < fn->blocks.len && e_can_add_params; ++pb) {
                const PirBlock *pblk = &fn->blocks.data[pb];
                if (pblk->insts.len == 0u) continue;
                const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                uint32_t pnt = pir_inst_target_count(pt);
                for (uint32_t ti = 0u; ti < pnt; ++ti) {
                    if (pir_inst_target_const(pt, ti)->target == e) {
                        if (!cfg->reachable[pb] || (pb != h && !pir_dom_dominates(dom, b, pb))) {
                            e_can_add_params = false;
                            break;
                        }
                    }
                }
            }
            PirValueId h_res[MAX_ROT_ALU];
            for (uint32_t j = 0u; j < n_alu; ++j) {
                h_res[j] = fn->insts.data[h_alu_iids[j]].results[0];
                if (pir_ops_contain_val(hterm->targets[exit_side].args,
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
                    if (pir_inst_is_dbg(oins)) continue;
                    for (uint32_t m = 0u; m < n_alu; ++m) {
                        if (pir_inst_uses_val(oins, h_res[m])) {
                            if (in_body) {
                                if (!alu_in_b[m]) {
                                    alu_in_b[m] = true;
                                    n_alu_in_b++;
                                }
                            } else {
                                if (!e_can_add_params || !pir_dom_dominates(dom, e, ob)) {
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
                            if (pir_inst_uses_val(oins, hb->params.data[pk])) {
                                if (!e_can_add_params || !pir_dom_dominates(dom, e, ob)) {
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
            /* If E also has in-body predecessors, any H ALU result threaded through E must
             * also be carried as a param on B so in-body exits pass the current iteration's
             * value rather than the stale preheader-entry value from H. */
            if (!escaped && !e_single_pred && n_ext_alu > 0u) {
                for (uint32_t m = 0u; m < n_alu; ++m) {
                    if (alu_ext_used[m] && !alu_in_b[m]) {
                        alu_in_b[m] = true;
                        n_alu_in_b++;
                    }
                }
            }
            if (escaped || nparams + n_alu_in_b > MAX_ROT_PARAMS) continue;
            if (compact_single_exit_ok &&
                (n_ext_params + n_ext_alu > 2u || nparams + n_alu_in_b > 6u)) {
                continue;
            }

            /* Snapshot H metadata before mutating fn vectors. */
            PirValueId h_params[MAX_ROT_PARAMS];
            PirType    h_ptys[MAX_ROT_PARAMS];
            for (uint32_t k = 0u; k < nparams; ++k) {
                h_params[k] = hb->params.data[k];
                h_ptys[k]   = fn->values.data[h_params[k]].type;
            }
            PirInst h_alu_snap[MAX_ROT_ALU];
            for (uint32_t j = 0u; j < n_alu; ++j) {
                h_alu_snap[j] = fn->insts.data[h_alu_iids[j]];
            }
            PirInst hterm_snap = *hterm;
            PirInstId hterm_id = hb->insts.data[term_pos];

            /* 0. If any H params or H ALU results are used outside {H} U dom(B), thread through E
             *    (updating H -> E and every in-body edge pb -> E before Step 1 rewrites dom(B)). */
            if (n_ext_params + n_ext_alu > 0u) {
                uint32_t add_cnt = n_ext_params + n_ext_alu;
                PirOperand ext_ops[MAX_ROT_PARAMS + MAX_ROT_ALU];
                uint32_t cur_slot = 0u;
                for (uint32_t pk = 0u; pk < nparams; ++pk) {
                    if (!param_ext_used[pk]) continue;
                    PirValueId ep = pir_fn_new_val(mod, fn, "lre", h_ptys[pk], e, PIR_INVALID_ID,
                                                   fn->blocks.data[e].params.len);
                    PIR_VEC_PUSH(&fn->blocks.data[e].params, ep);
                    ext_ops[cur_slot++] = pir_op_val(h_params[pk], h_ptys[pk]);
                    for (uint32_t ob = 0u; ob < fn->blocks.len; ++ob) {
                        if (cfg->reachable[ob] && pir_dom_dominates(dom, e, ob)) {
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
                    ext_ops[cur_slot++] = pir_op_val(h_res[m], rty);
                    for (uint32_t ob = 0u; ob < fn->blocks.len; ++ob) {
                        if (cfg->reachable[ob] && pir_dom_dominates(dom, e, ob)) {
                            replace_val_in_block(fn, ob, h_res[m], ep);
                        }
                    }
                }
                for (uint32_t pb = 0u; pb < fn->blocks.len; ++pb) {
                    PirBlock *pblk = &fn->blocks.data[pb];
                    if (pblk->insts.len == 0u) continue;
                    PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                    uint32_t pnt = pir_inst_target_count(pt);
                    for (uint32_t ti = 0u; ti < pnt; ++ti) {
                        PirBranchTarget *bt = pir_inst_target(pt, ti);
                        if (bt->target != e) continue;
                        uint32_t old_ac = bt->arg_count;
                        PirOperand *na = pir_alloc_ops(mod, old_ac + add_cnt);
                        if (old_ac > 0u && bt->args) {
                            memcpy(na, bt->args, (size_t)old_ac * sizeof(PirOperand));
                        }
                        for (uint32_t k = 0u; k < add_cnt; ++k) {
                            na[old_ac + k] = ext_ops[k];
                        }
                        bt->args      = na;
                        bt->arg_count = old_ac + add_cnt;
                    }
                }
                hterm_snap.targets[exit_side] = fn->insts.data[hterm_id].targets[exit_side];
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

            /* 3. Snapshot L's next_args and prepare dst_latch (pop jmp H in-place for JMP latch,
             *    or split a 0-param latch-test block on the backedge for conditional BR latch). */
            PirInstId lterm_id = fn->blocks.data[latch].insts.data[fn->blocks.data[latch].insts.len - 1u];
            PirOperand next_ops[MAX_ROT_PARAMS];
            for (uint32_t k = 0u; k < nparams; ++k) {
                next_ops[k] = fn->insts.data[lterm_id].targets[lback_ti].args[k];
            }
            PirBlockId dst_latch = latch;
            if (latch_is_br) {
                dst_latch = pir_fn_new_block(mod, fn, "lrot_lt", hterm_snap.src_line);
                fn->insts.data[lterm_id].targets[lback_ti].target    = dst_latch;
                fn->insts.data[lterm_id].targets[lback_ti].args      = NULL;
                fn->insts.data[lterm_id].targets[lback_ti].arg_count = 0u;
            } else {
                fn->blocks.data[latch].insts.len--;
            }

            /* Materialize any non-VAL next_ops so cloned H insts always have VALs. */
            PirValueId next_vals[MAX_ROT_PARAMS];
            for (uint32_t k = 0u; k < nparams; ++k) {
                if (next_ops[k].kind == PIR_OPER_VAL) {
                    next_vals[k] = next_ops[k].u.val;
                } else {
                    next_vals[k] = pir_emit_materialize_op(mod, fn, dst_latch,
                                                           &fn->blocks.data[dst_latch].insts,
                                                           PIR_INVALID_ID, "lrc", h_ptys[k],
                                                           next_ops[k], hterm_snap.src_line,
                                                           hterm_snap.loc_idx);
                }
            }

            /* 4. Clone H's condition instructions into dst_latch with h_params -> next_vals. */
            PirValueId c_res[MAX_ROT_ALU];
            for (uint32_t j = 0u; j < n_alu; ++j) {
                PirInst ci = h_alu_snap[j];
                PirType rty = fn->values.data[h_res[j]].type;
                PirValueId rv = pir_fn_new_val(mod, fn, "lri", rty, dst_latch, PIR_INVALID_ID, 0u);
                c_res[j] = rv;
                ci.operands = ci.operand_count ? pir_alloc_ops(mod, ci.operand_count) : NULL;
                for (uint32_t opi = 0u; opi < ci.operand_count; ++opi) {
                    ci.operands[opi] = map_rot_op(h_alu_snap[j].operands[opi],
                                                  h_params, next_vals, nparams,
                                                  h_res, c_res, j);
                }
                ci.results[0] = rv;
                ci.results[1] = PIR_INVALID_ID;
                pir_fn_append_inst(fn, &fn->blocks.data[dst_latch].insts, ci);
            }

            /* 5. Emit rotated bottom-tested BR at end of dst_latch: back to B or exit E. */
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
                    nbr.targets[body_side].args[bi++] = pir_op_val(next_vals[k], h_ptys[k]);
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
            pir_fn_append_inst(fn, &fn->blocks.data[dst_latch].insts, nbr);
            return true;
        }
    }
    if (seme_copied && try_copy_seme_loop_header(mod, fn, cfg, dom, orig_nblks,
                                                 allow_multi_exit_rot, seme_copied)) {
        return true;
    }
    return false;
}

bool pir_opt_loop_rotate(PirModule *mod, PirFunction *fn) {
    if (fn->blocks.len < 2u) return false;
    /* Gate 2-exit loop rotation (which adds live-out exit params and exposes inner
     * scan loops to multi-IV pointer SR) to targets with >= 12 allocatable GPRs so
     * 10-GPR MCUs (e.g. Cortex-M4F LZSS match loops) do not spill outer-loop values. */
    bool allow_multi_exit_rot = true;
    if (mod && mod->target_triple) {
        PirTargetSpec tspec;
        if (pir_target_from_triple(mod->target_triple, &tspec) &&
            tspec.caps.alloc_gpr > 0u && tspec.caps.alloc_gpr < 12u) {
            allow_multi_exit_rot = false;
        }
    }
    uint32_t orig_nblks = fn->blocks.len;
    bool *seme_copied = (bool *)calloc(orig_nblks > 0u ? orig_nblks : 1u, sizeof(bool));
    if (!seme_copied) abort();
    bool any = false;
    for (uint32_t iter = 0u; iter < 64u; ++iter) {
        PirCfg cfg;
        pir_cfg_build(&cfg, fn);
        if (!pir_cfg_has_backedge(&cfg)) {
            pir_cfg_destroy(&cfg);
            break;
        }
        PirDom dom;
        pir_dom_build(&dom, &cfg);
        bool changed = try_rotate_one_loop(mod, fn, &cfg, &dom, orig_nblks,
                                           allow_multi_exit_rot, seme_copied);
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);
        if (!changed) break;
        any = true;
    }
    free(seme_copied);
    if (any) {
        pir_fn_sanitize_dbg_refs(fn);
    }
    return any;
}

/* =========================================================================
 * Small Constant-Trip Full Loop Unrolling (-O3)
 * =========================================================================
 * Unrolls single-block self-loops with compile-time-constant trip counts
 * (1 <= N <= 16, N * body_insts <= 260) straight into their unique preheader.
 * Exposes constant array indices to SROA/mem2reg (e.g., 4x4 DCT/SATD buffers
 * and 5-body N-body arrays) and eliminates inner-loop branch overhead.
 */

static bool loop_vals_used_outside(const PirFunction *fn, const bool *in_loop) {
    uint32_t nvals = fn->values.len;
    bool *in_l = (bool *)calloc(nvals > 0u ? nvals : 1u, sizeof(bool));
    if (!in_l) abort();
    for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
        if (!in_loop[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t k = 0u; k < blk->params.len; ++k) {
            if (blk->params.data[k] < nvals) in_l[blk->params.data[k]] = true;
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            uint32_t rc = pir_inst_result_count(ins);
            for (uint32_t r = 0u; r < rc; ++r) {
                PirValueId rv = pir_inst_result(ins, r);
                if (rv < nvals) in_l[rv] = true;
            }
        }
    }
    bool escaped = false;
    for (uint32_t ob = 0u; ob < fn->blocks.len && !escaped; ++ob) {
        if (in_loop[ob]) continue;
        const PirBlock *oblk = &fn->blocks.data[ob];
        for (uint32_t j = 0u; j < oblk->insts.len && !escaped; ++j) {
            const PirInst *ins = &fn->insts.data[oblk->insts.data[j]];
            if (pir_inst_is_dbg(ins)) continue;
            for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                if (ins->operands[k].kind == PIR_OPER_VAL &&
                    ins->operands[k].u.val < nvals && in_l[ins->operands[k].u.val]) {
                    escaped = true;
                    break;
                }
            }
            uint32_t nt = pir_inst_target_count(ins);
            for (uint32_t ti = 0u; ti < nt && !escaped; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                    if (bt->args[ai].kind == PIR_OPER_VAL &&
                        bt->args[ai].u.val < nvals && in_l[bt->args[ai].u.val]) {
                        escaped = true;
                        break;
                    }
                }
            }
        }
    }
    free(in_l);
    return escaped;
}

static bool block_vals_used_outside(const PirFunction *fn, PirBlockId b) {
    bool *in_loop = (bool *)calloc(fn->blocks.len > 0u ? fn->blocks.len : 1u, sizeof(bool));
    if (!in_loop) abort();
    in_loop[b] = true;
    bool res = loop_vals_used_outside(fn, in_loop);
    free(in_loop);
    return res;
}

/* Compute exact compile-time trip count for a counted loop header `hdr` whose
 * preheader passes `init_args` and whose latch `latch` ends in `lterm`
 * (`br cond, back_ti, exit_ti`). Both the comparison and IV step must be defined
 * in `hdr` or `latch` so each executes exactly once per iteration. */
static uint32_t unroll_compute_const_trips(const PirFunction *fn, PirBlockId hdr,
                                           PirBlockId latch, const PirOperand *init_args,
                                           const PirInst *lterm, uint32_t back_ti,
                                           uint32_t max_trips) {
    const PirBlock *hblk = &fn->blocks.data[hdr];
    if (lterm->op != PIR_OP_BR || lterm->operands[0].kind != PIR_OPER_VAL) return 0u;
    PirValueId cond_v = lterm->operands[0].u.val;
    if (cond_v >= fn->values.len) return 0u;
    PirBlockId cblk = fn->values.data[cond_v].def_block;
    if (cblk != hdr && cblk != latch) return 0u;
    PirInstId cmp_id = fn->values.data[cond_v].def_inst;
    if (cmp_id == PIR_INVALID_ID) return 0u;
    const PirInst *cmp = &fn->insts.data[cmp_id];
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U ||
        cmp->operand_count != 2u) {
        return 0u;
    }
    uint32_t cbits = pir_scalar_int_bits(cmp->ty);
    if (cbits == 0u) return 0u;

    PirValueId cmp_val = PIR_INVALID_ID;
    uint64_t lim_u64 = 0u;
    bool cmp_val_is_lhs = true;
    if (cmp->operands[0].kind == PIR_OPER_VAL &&
        pir_op_const_int(fn, cmp->operands[1], &lim_u64)) {
        cmp_val = cmp->operands[0].u.val;
        cmp_val_is_lhs = true;
    } else if (cmp->operands[1].kind == PIR_OPER_VAL &&
               pir_op_const_int(fn, cmp->operands[0], &lim_u64)) {
        cmp_val = cmp->operands[1].u.val;
        cmp_val_is_lhs = false;
    } else {
        return 0u;
    }

    /* Optional single-step sext/zext wrapper around the compared IV value. */
    PirValueId cmp_inner = PIR_INVALID_ID;
    bool cmp_inner_sext = false;
    if (cmp_val < fn->values.len) {
        PirBlockId cvblk = fn->values.data[cmp_val].def_block;
        PirInstId cvid = fn->values.data[cmp_val].def_inst;
        if ((cvblk == hdr || cvblk == latch) && cvid != PIR_INVALID_ID) {
            const PirInst *cvi = &fn->insts.data[cvid];
            if ((cvi->op == PIR_OP_SEXT || cvi->op == PIR_OP_ZEXT) &&
                cvi->operand_count == 1u && cvi->operands[0].kind == PIR_OPER_VAL &&
                pir_type_eq(cvi->ty, cmp->ty)) {
                cmp_inner = cvi->operands[0].u.val;
                cmp_inner_sext = (cvi->op == PIR_OP_SEXT);
            }
        }
    }

    for (uint32_t pk = 0u; pk < hblk->params.len; ++pk) {
        PirValueId iv = hblk->params.data[pk];
        uint32_t iv_bits = pir_scalar_int_bits(fn->values.data[iv].type);
        if (iv_bits == 0u || iv_bits > cbits) continue;
        uint64_t init_u64 = 0u;
        if (!pir_op_const_int(fn, init_args[pk], &init_u64)) continue;
        PirOperand back_op = lterm->targets[back_ti].args[pk];
        if (back_op.kind != PIR_OPER_VAL || back_op.u.val >= fn->values.len) continue;
        PirValueId back_v = back_op.u.val;
        PirBlockId sblk = fn->values.data[back_v].def_block;
        if (sblk != hdr && sblk != latch) continue;
        PirInstId back_id = fn->values.data[back_v].def_inst;
        if (back_id == PIR_INVALID_ID) continue;
        const PirInst *st = &fn->insts.data[back_id];

        bool narrow_wrap = false;
        bool ext_sext = false;
        uint32_t step_bits = iv_bits;
        PirValueId wide_next_v = PIR_INVALID_ID;
        PirValueId step_src_v = iv;

        if (st->op == PIR_OP_TRUNC && st->operand_count == 1u &&
            st->operands[0].kind == PIR_OPER_VAL && st->operands[0].u.val < fn->values.len &&
            pir_type_eq(st->ty, fn->values.data[iv].type)) {
            wide_next_v = st->operands[0].u.val;
            PirBlockId wblk = fn->values.data[wide_next_v].def_block;
            PirInstId wid = fn->values.data[wide_next_v].def_inst;
            if ((wblk != hdr && wblk != latch) || wid == PIR_INVALID_ID) continue;
            st = &fn->insts.data[wid];
            step_bits = pir_scalar_int_bits(st->ty);
            if (step_bits <= iv_bits || step_bits > 64u) continue;
            narrow_wrap = true;
        }

        if ((st->op != PIR_OP_ADD && st->op != PIR_OP_SUB) || st->operand_count != 2u ||
            (st->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
            continue;
        }

        uint64_t step_u64 = 0u;
        bool is_sub = (st->op == PIR_OP_SUB);
        PirValueId cand_src = PIR_INVALID_ID;
        if (st->operands[0].kind == PIR_OPER_VAL &&
            pir_op_const_int(fn, st->operands[1], &step_u64)) {
            cand_src = st->operands[0].u.val;
        } else if (!is_sub && st->operands[1].kind == PIR_OPER_VAL &&
                   pir_op_const_int(fn, st->operands[0], &step_u64)) {
            cand_src = st->operands[1].u.val;
        }
        if (cand_src == PIR_INVALID_ID || cand_src >= fn->values.len || step_u64 == 0u) continue;

        if (narrow_wrap) {
            PirBlockId eblk = fn->values.data[cand_src].def_block;
            PirInstId eid = fn->values.data[cand_src].def_inst;
            if ((eblk != hdr && eblk != latch) || eid == PIR_INVALID_ID) continue;
            const PirInst *eins = &fn->insts.data[eid];
            if ((eins->op != PIR_OP_SEXT && eins->op != PIR_OP_ZEXT) ||
                eins->operand_count != 1u ||
                eins->operands[0].kind != PIR_OPER_VAL ||
                eins->operands[0].u.val != iv) {
                continue;
            }
            ext_sext = (eins->op == PIR_OP_SEXT);
            step_src_v = cand_src;
        } else {
            if (cand_src != iv) continue;
        }

        enum {
            CMP_CUR_NARROW = 0,
            CMP_NXT_NARROW,
            CMP_CUR_EXT,
            CMP_NXT_EXT,
            CMP_NXT_WIDE
        } cmp_kind;
        bool cmp_sext = false;
        if (cbits == iv_bits && cmp_val == back_v) {
            cmp_kind = CMP_NXT_NARROW;
        } else if (cbits == iv_bits && cmp_val == iv) {
            cmp_kind = CMP_CUR_NARROW;
        } else if (narrow_wrap && cbits == step_bits && cmp_val == wide_next_v) {
            cmp_kind = CMP_NXT_WIDE;
        } else if (narrow_wrap && cbits == step_bits && cmp_val == step_src_v) {
            cmp_kind = CMP_CUR_EXT;
            cmp_sext = ext_sext;
        } else if (cbits > iv_bits && cmp_inner == back_v) {
            cmp_kind = CMP_NXT_EXT;
            cmp_sext = cmp_inner_sext;
        } else if (cbits > iv_bits && cmp_inner == iv) {
            cmp_kind = CMP_CUR_EXT;
            cmp_sext = cmp_inner_sext;
        } else {
            continue;
        }

        uint64_t iv_mask = pir_mask_bits(iv_bits);
        uint64_t step_mask = pir_mask_bits(step_bits);
        uint64_t cmp_mask = pir_mask_bits(cbits);
        uint64_t cur = init_u64 & iv_mask;
        for (uint32_t iter = 1u; iter <= max_trips; ++iter) {
            uint64_t nxt = 0u;
            uint64_t wide_nxt = 0u;
            if (narrow_wrap) {
                uint64_t ext_cur = ext_sext
                    ? ((uint64_t)pir_sext_bits(cur, iv_bits) & step_mask)
                    : (cur & step_mask);
                wide_nxt = is_sub ? ((ext_cur - step_u64) & step_mask)
                                  : ((ext_cur + step_u64) & step_mask);
                nxt = wide_nxt & iv_mask;
                uint64_t roundtrip = ext_sext
                    ? ((uint64_t)pir_sext_bits(nxt, iv_bits) & step_mask)
                    : (nxt & step_mask);
                if (roundtrip != wide_nxt) {
                    /* Narrow IV wrapped around; bail out conservatively. */
                    break;
                }
            } else {
                nxt = is_sub ? ((cur - step_u64) & iv_mask) : ((cur + step_u64) & iv_mask);
            }

            uint64_t tested = 0u;
            switch (cmp_kind) {
                case CMP_CUR_NARROW: tested = cur; break;
                case CMP_NXT_NARROW: tested = nxt; break;
                case CMP_CUR_EXT:
                    tested = cmp_sext ? ((uint64_t)pir_sext_bits(cur, iv_bits) & cmp_mask)
                                      : (cur & cmp_mask);
                    break;
                case CMP_NXT_EXT:
                    tested = cmp_sext ? ((uint64_t)pir_sext_bits(nxt, iv_bits) & cmp_mask)
                                      : (nxt & cmp_mask);
                    break;
                case CMP_NXT_WIDE:
                    tested = wide_nxt;
                    break;
            }
            uint64_t lhs_v = cmp_val_is_lhs ? tested : lim_u64;
            uint64_t rhs_v = cmp_val_is_lhs ? lim_u64 : tested;
            uint64_t cres = 0u;
            if (!pir_eval_int_cmp_u64(cmp->op, lhs_v, rhs_v, cbits, &cres)) {
                break;
            }
            bool take_true = (cres != 0u);
            bool exits = (back_ti == 1u) ? take_true : !take_true;
            if (exits) return iter;
            cur = nxt;
        }
    }
    return 0u;
}

static PirOperand unroll_remap_op(PirOperand op, const PirValueId *vmap, uint32_t orig_nvals) {
    if (op.kind == PIR_OPER_VAL && op.u.val < orig_nvals && vmap[op.u.val] != PIR_INVALID_ID) {
        op.u.val = vmap[op.u.val];
    }
    return op;
}

static bool unroll_inst_is_vec(const PirFunction *fn, const PirInst *ins) {
    if (ins->ty.kind == PIR_TYPE_VECTOR) return true;
    uint32_t rc = pir_inst_result_count(ins);
    for (uint32_t r = 0u; r < rc; ++r) {
        PirValueId rv = pir_inst_result(ins, r);
        if (rv < fn->values.len && fn->values.data[rv].type.kind == PIR_TYPE_VECTOR) {
            return true;
        }
    }
    return false;
}

/* Return true if a loop block loads or stores a register-promotable local
 * PIR_OP_ALLOCA_PTR array (full unrolling turns IV-indexed stack arrays into constant
 * offsets for SROA). Guard against oversized allocas (e.g. 64-element 3D transform
 * blocks) whose full SROA promotion would overflow the target register file and spill. */
static bool unroll_block_accesses_alloca(const PirFunction *fn, const PirBlock *blk,
                                         uint8_t ptr_bytes, uint32_t max_alloca_elems) {
    bool has_small = false;
    bool has_oversize_iv = false;
    uint32_t n = (blk->insts.len > 0u) ? (blk->insts.len - 1u) : 0u;
    for (uint32_t j = 0u; j < n; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        PirOperand ptr_op;
        if (ins->op == PIR_OP_LOAD && ins->operand_count >= 1u) {
            ptr_op = ins->operands[0];
        } else if (ins->op == PIR_OP_STORE && ins->operand_count >= 2u) {
            ptr_op = ins->operands[1];
        } else {
            continue;
        }
        PirPtrInfo pi = pir_alias_decompose(fn, ptr_op, ptr_bytes);
        if (pi.kind != PIR_PTR_ALLOCA || pi.obj_id >= fn->insts.len) continue;
        const PirInst *al = &fn->insts.data[pi.obj_id];
        if (al->op != PIR_OP_ALLOCA_PTR || al->imm_u64 == 0u) continue;
        uint32_t abits = pir_type_bits(ins->ty, ptr_bytes);
        uint64_t elem_bytes = (abits >= 8u) ? ((uint64_t)abits / 8u) : 1u;
        uint64_t elems = (al->imm_u64 + elem_bytes - 1u) / elem_bytes;
        if (elems <= (uint64_t)max_alloca_elems) {
            has_small = true;
        } else if (!pi.has_offset) {
            has_oversize_iv = true;
        }
    }
    return has_small && !has_oversize_iv;
}

static bool unroll_load_is_rodata(const PirModule *mod, const PirFunction *fn,
                                  const PirInst *ins, uint8_t ptr_bytes) {
    if (!mod || !ins || ins->op != PIR_OP_LOAD || ins->operand_count < 1u) return false;
    if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) return false;
    PirPtrInfo pi = pir_alias_decompose(fn, ins->operands[0], ptr_bytes);
    if (pi.kind != PIR_PTR_GLOBAL || !pi.global_name) return false;
    uint32_t gid = pir_mod_find_global_by_name(mod, pi.global_name, pi.obj_id, NULL);
    if (gid == PIR_INVALID_ID || gid >= mod->globals.len) return false;
    const PirGlobal *g = &mod->globals.data[gid];
    return g->seg == PIR_GSEG_RODATA &&
           g->linkage != PIR_LINK_EXTERN &&
           g->linkage != PIR_LINK_WEAK;
}

static bool unroll_op_depends_on_outer(const PirFunction *fn, PirBlockId b,
                                       const PirOperand *init_args, uint32_t nparams,
                                       const PirLoop *olp, PirOperand op, uint32_t depth) {
    if (depth > 12u || op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    const PirValueDef *vd = &fn->values.data[op.u.val];
    if (vd->def_block == PIR_INVALID_ID) return false;
    if (vd->def_block == b) {
        if (vd->def_inst == PIR_INVALID_ID) {
            if (vd->param_index < nparams) {
                return unroll_op_depends_on_outer(fn, b, init_args, nparams, olp,
                                                  init_args[vd->param_index], depth + 1u);
            }
            return false;
        }
        if (vd->def_inst >= fn->insts.len) return false;
        const PirInst *ins = &fn->insts.data[vd->def_inst];
        for (uint32_t k = 0u; k < ins->operand_count; ++k) {
            if (unroll_op_depends_on_outer(fn, b, init_args, nparams, olp,
                                           ins->operands[k], depth + 1u)) {
                return true;
            }
        }
        return false;
    }
    if (vd->def_block >= olp->num_blocks || !olp->in_loop[vd->def_block]) {
        return false;
    }
    /* Defined inside enclosing loop olp (outside inner loop b): block params genuinely
     * vary across olp iterations; pure address/integer ops recurse so un-hoisted
     * outer-invariant address math (e.g. A[Outer] in matmult-int) is not misclassified. */
    if (vd->def_inst == PIR_INVALID_ID) return true;
    if (vd->def_inst >= fn->insts.len) return false;
    const PirInst *ins = &fn->insts.data[vd->def_inst];
    if (ins->op == PIR_OP_ADD || ins->op == PIR_OP_SUB || ins->op == PIR_OP_MUL ||
        ins->op == PIR_OP_SHL || ins->op == PIR_OP_SHR || ins->op == PIR_OP_SAR ||
        ins->op == PIR_OP_AND || ins->op == PIR_OP_OR  || ins->op == PIR_OP_XOR ||
        ins->op == PIR_OP_SEXT || ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_TRUNC ||
        ins->op == PIR_OP_COPY || ins->op == PIR_OP_ADDR || ins->op == PIR_OP_PTR_ADD ||
        ins->op == PIR_OP_CONST || ins->op == PIR_OP_BITCAST || ins->op == PIR_OP_SELECT ||
        ins->op == PIR_OP_LOAD) {
        for (uint32_t k = 0u; k < ins->operand_count; ++k) {
            if (unroll_op_depends_on_outer(fn, b, init_args, nparams, olp,
                                           ins->operands[k], depth + 1u)) {
                return true;
            }
        }
        return false;
    }
    return true;
}

static bool try_unroll_one_loop(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                                const PirCfg *cfg, uint32_t max_trips, uint32_t max_insts,
                                bool allow_multiblock) {
    enum { MAX_UNROLL_PARAMS = 24u };
    bool narrow_16  = (target && target->caps.max_int_bits > 0u && target->caps.max_int_bits <= 16u);
    bool wide_regs  = pir_target_is_wide_regs(target) ||
                      (target != NULL && target->caps.alloc_fpr >= 20u);
    bool tight_regs = pir_target_is_tight_regs(target);
    uint32_t body_lim = pir_target_unroll_body_limit(target);
    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;
    uint32_t probe_max_trips = max_trips;
    if (!narrow_16 && !tight_regs && probe_max_trips < 18u) {
        probe_max_trips = 18u;
    }

    for (uint32_t b = 1u; b < fn->blocks.len; ++b) {
        if (!cfg->reachable[b]) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len < 2u || blk->insts.len > 160u) continue;
        if (blk->params.len == 0u || blk->params.len > MAX_UNROLL_PARAMS) continue;
        if (cfg->preds[b].len != 2u) continue;

        PirInstId term_id = blk->insts.data[blk->insts.len - 1u];
        const PirInst *term = &fn->insts.data[term_id];
        if (term->op != PIR_OP_BR || term->operands[0].kind != PIR_OPER_VAL) continue;

        uint32_t back_ti = UINT32_MAX;
        if (term->targets[0].target == b && term->targets[1].target != b) back_ti = 0u;
        else if (term->targets[1].target == b && term->targets[0].target != b) back_ti = 1u;
        else continue;

        uint32_t exit_ti = 1u - back_ti;
        PirBlockId exit_bid = term->targets[exit_ti].target;
        if (exit_bid >= fn->blocks.len) continue;
        if (term->targets[back_ti].arg_count != blk->params.len) continue;

        /* Identify unique preheader jumping or branching on one edge to b. */
        PirBlockId pre_bid = (cfg->preds[b].data[0] == b)
                             ? cfg->preds[b].data[1]
                             : cfg->preds[b].data[0];
        if (pre_bid == b || pre_bid >= fn->blocks.len || !cfg->reachable[pre_bid]) continue;
        const PirBlock *pblk = &fn->blocks.data[pre_bid];
        if (pblk->insts.len == 0u) continue;
        const PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
        uint32_t pre_ti = UINT32_MAX;
        if (pterm->op == PIR_OP_JMP && pterm->targets[0].target == b) {
            pre_ti = 0u;
        } else if (pterm->op == PIR_OP_BR) {
            if (pterm->targets[0].target == b && pterm->targets[1].target != b) pre_ti = 0u;
            else if (pterm->targets[1].target == b && pterm->targets[0].target != b) pre_ti = 1u;
        }
        if (pre_ti == UINT32_MAX || pterm->targets[pre_ti].arg_count != blk->params.len) {
            continue;
        }

        uint32_t trips = unroll_compute_const_trips(fn, b, b, pterm->targets[pre_ti].args,
                                                    term, back_ti, probe_max_trips);

        uint32_t body_len = blk->insts.len - 1u;
        uint32_t body_non_dbg = pir_block_non_dbg_count(fn, blk);
        if (body_non_dbg > 0u) body_non_dbg--;
        if (trips == 0u) continue;

        uint32_t eff_max_trips = max_trips;
        uint32_t eff_max_insts = max_insts;
        uint32_t max_alloca_elems = wide_regs ? 32u : 24u;
        if (target && target->caps.alloc_gpr > 0u && target->caps.alloc_gpr < 12u) {
            max_alloca_elems = 16u;
        }
        bool has_alloca = unroll_block_accesses_alloca(fn, blk, ptr_bytes, max_alloca_elems);
        if (!narrow_16 && trips <= 18u) {
            if (allow_multiblock) {
                if (has_alloca && !tight_regs) {
                    uint32_t ab = wide_regs ? (24u * body_lim) : (20u * body_lim);
                    if (ab > eff_max_insts) eff_max_insts = ab;
                } else if (!tight_regs && body_non_dbg <= body_lim) {
                    uint32_t sb = 18u * body_lim;
                    if (sb > eff_max_insts) eff_max_insts = sb;
                }
            } else if (!tight_regs && body_non_dbg <= body_lim) {
                eff_max_trips = 18u;
                if (has_alloca) {
                    uint32_t ab = 12u * body_lim;
                    if (ab > eff_max_insts) eff_max_insts = ab;
                }
            }
        }
        if (trips > eff_max_trips || trips * body_non_dbg > eff_max_insts) continue;

        /* Register-pressure cap: full-unrolling a >=12-trip non-alloca inner loop inside
         * an enclosing outer loop that loads from an IV-indexed memory array creates `trips`
         * distinct loop-invariant loads hoisted across the enclosing loop (e.g. 20 loads of
         * A[Outer][0..19] in matmult-int), overflowing GPR/FPR files and thrashing the stack.
         * Exclude immutable PIR_GSEG_RODATA constant-table loads (which constant-fold to
         * immediates on unroll) and loads whose address depends on the enclosing loop's IV
         * (which cannot be hoisted across the outer loop, e.g. in[i+t] in fir_q15). */
        if (!has_alloca && trips >= 12u) {
            bool has_gpr_iv_load = false;
            bool has_fpr_iv_load = false;
            for (uint32_t j = 0u; j < body_len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op != PIR_OP_LOAD || ins->operand_count < 1u) continue;
                if (ins->operands[0].kind == PIR_OPER_VAL &&
                    ins->operands[0].u.val < fn->values.len &&
                    fn->values.data[ins->operands[0].u.val].def_block == b) {
                    if (unroll_load_is_rodata(mod, fn, ins, ptr_bytes)) continue;
                    if (ins->ty.kind == PIR_TYPE_SCALAR) {
                        if (ins->ty.u.scalar == PIR_SCALAR_F32 ||
                            ins->ty.u.scalar == PIR_SCALAR_F64 ||
                            ins->ty.u.scalar == PIR_SCALAR_F16) {
                            has_fpr_iv_load = true;
                        } else {
                            has_gpr_iv_load = true;
                        }
                    }
                }
            }
            if (has_gpr_iv_load || has_fpr_iv_load) {
                uint32_t gpr_cap = 12u;
                uint32_t fpr_cap = 12u;
                if (target) {
                    if (target->caps.alloc_gpr > 16u) gpr_cap = 20u;
                    else if (target->caps.alloc_gpr > 0u && target->caps.alloc_gpr < 12u) {
                        gpr_cap = target->caps.alloc_gpr;
                    }
                    if (target->caps.alloc_fpr > 16u) fpr_cap = 20u;
                    else if (target->caps.alloc_fpr > 0u && target->caps.alloc_fpr < 12u) {
                        fpr_cap = target->caps.alloc_fpr;
                    }
                }
                bool over_gpr = has_gpr_iv_load && (trips > gpr_cap);
                bool over_fpr = has_fpr_iv_load && (trips > fpr_cap);
                if (over_gpr || over_fpr) {
                    PirDom udom;
                    PirLoopInfo uli;
                    pir_dom_build(&udom, cfg);
                    pir_loops_build(&uli, cfg, &udom);
                    bool hoist_overflow = false;
                    for (uint32_t oi = 0u; oi < uli.loops.len && !hoist_overflow; ++oi) {
                        const PirLoop *olp = &uli.loops.data[oi];
                        if (olp->header == b || b >= olp->num_blocks || !olp->in_loop[b]) {
                            continue;
                        }
                        for (uint32_t j = 0u; j < body_len; ++j) {
                            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                            if (ins->op != PIR_OP_LOAD || ins->operand_count < 1u) continue;
                            if (ins->operands[0].kind != PIR_OPER_VAL ||
                                ins->operands[0].u.val >= fn->values.len ||
                                fn->values.data[ins->operands[0].u.val].def_block != b) {
                                continue;
                            }
                            if (ins->ty.kind != PIR_TYPE_SCALAR) continue;
                            bool is_fp = (ins->ty.u.scalar == PIR_SCALAR_F32 ||
                                          ins->ty.u.scalar == PIR_SCALAR_F64 ||
                                          ins->ty.u.scalar == PIR_SCALAR_F16);
                            if ((is_fp && !over_fpr) || (!is_fp && !over_gpr)) continue;
                            if (unroll_load_is_rodata(mod, fn, ins, ptr_bytes)) continue;
                            if (!unroll_op_depends_on_outer(fn, b, pterm->targets[pre_ti].args,
                                                            blk->params.len, olp,
                                                            ins->operands[0], 0u)) {
                                hoist_overflow = true;
                                break;
                            }
                        }
                    }
                    pir_loops_destroy(&uli);
                    pir_dom_destroy(&udom);
                    if (hoist_overflow) continue;
                }
            }
        }

        /* Reject loops with stack-frame mutators or returns_twice calls.
         * Also cap call-containing loops to <= 4 trips so unrolling around out-of-line
         * calls does not bloat code size or increase cross-call spill pressure, and cap
         * vector loops to <= 4 trips and <= 48 unrolled instructions so vectorized loops
         * (which already amortize loop overhead by VF) do not overflow DSB / L1I.
         * Live-out values defined in single-block loop b are cleanly rewritten from the
         * final unrolled iteration's vmap (dst_bid dominates every block b dominated). */
        bool safe = true;
        bool has_call = false;
        bool has_vec  = false;
        for (uint32_t j = 0u; j < body_len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_ALLOCA_DYN ||
                ins->op == PIR_OP_STACKSAVE || ins->op == PIR_OP_STACKRESTORE ||
                ins->op == PIR_OP_VA_START || ins->op == PIR_OP_DBG_DECLARE ||
                pir_call_is_returns_twice(mod, ins)) {
                safe = false;
                break;
            }
            if (ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT) {
                has_call = true;
            }
            if (unroll_inst_is_vec(fn, ins)) {
                has_vec = true;
            }
        }
        if (!safe || (has_call && trips > 4u) ||
            (has_vec && (trips > 4u || trips * body_non_dbg > 48u))) {
            continue;
        }

        /* Snapshot loop metadata before mutating fn->insts / fn->values. */
        uint32_t orig_nblks = fn->blocks.len;
        uint32_t nparams = blk->params.len;
        uint32_t orig_nvals = fn->values.len;
        PirValueId b_params[MAX_UNROLL_PARAMS];
        PirType    b_ptypes[MAX_UNROLL_PARAMS];
        PirOperand cur_args[MAX_UNROLL_PARAMS];
        PirOperand back_args[MAX_UNROLL_PARAMS];
        for (uint32_t k = 0u; k < nparams; ++k) {
            b_params[k]  = blk->params.data[k];
            b_ptypes[k]  = fn->values.data[b_params[k]].type;
            cur_args[k]  = pterm->targets[pre_ti].args[k];
            back_args[k] = term->targets[back_ti].args[k];
        }
        bool pre_is_br = (pterm->op == PIR_OP_BR);
        uint32_t exit_argc = term->targets[exit_ti].arg_count;
        PirOperand *exit_args_snap = exit_argc > 0u
            ? (PirOperand *)malloc(exit_argc * sizeof(PirOperand)) : NULL;
        if (exit_argc > 0u && !exit_args_snap) abort();
        for (uint32_t k = 0u; k < exit_argc; ++k) {
            exit_args_snap[k] = term->targets[exit_ti].args[k];
        }
        PirInstId body_iids[160];
        for (uint32_t j = 0u; j < body_len; ++j) body_iids[j] = blk->insts.data[j];
        uint32_t term_line = term->src_line;
        uint32_t term_loc  = term->loc_idx;

        PirValueId *vmap = (PirValueId *)malloc((orig_nvals > 0u ? orig_nvals : 1u) * sizeof(PirValueId));
        if (!vmap) abort();

        /* For JMP preheader, inline directly into pre_bid; for BR preheader, split into a
         * dedicated 0-param block and retarget only the edge entering b. */
        PirBlockId dst_bid = pre_bid;
        if (pre_is_br) {
            char uname[48];
            snprintf(uname, sizeof(uname), "unr_b%u", (unsigned)b);
            dst_bid = pir_fn_new_block(mod, fn, uname, term_line);
            PirInstId pt_iid = fn->blocks.data[pre_bid].insts.data[fn->blocks.data[pre_bid].insts.len - 1u];
            fn->insts.data[pt_iid].targets[pre_ti].target    = dst_bid;
            fn->insts.data[pt_iid].targets[pre_ti].args      = NULL;
            fn->insts.data[pt_iid].targets[pre_ti].arg_count = 0u;
        } else {
            fn->blocks.data[pre_bid].insts.len--;
        }

        for (uint32_t t = 0u; t < trips; ++t) {
            for (uint32_t v = 0u; v < orig_nvals; ++v) vmap[v] = PIR_INVALID_ID;
            for (uint32_t k = 0u; k < nparams; ++k) {
                if (cur_args[k].kind == PIR_OPER_VAL) {
                    vmap[b_params[k]] = cur_args[k].u.val;
                } else {
                    vmap[b_params[k]] = pir_emit_materialize_op(
                        mod, fn, dst_bid, &fn->blocks.data[dst_bid].insts,
                        PIR_INVALID_ID, "unr_p", b_ptypes[k], cur_args[k],
                        term_line, term_loc);
                }
            }
            for (uint32_t j = 0u; j < body_len; ++j) {
                PirInst orig = fn->insts.data[body_iids[j]];
                PirInst ni = pir_clone_inst_remapped(mod, fn, dst_bid, &orig,
                                                     vmap, orig_nvals, NULL, 0u, "unr");
                pir_fn_append_inst(fn, &fn->blocks.data[dst_bid].insts, ni);
            }
            if (t + 1u < trips) {
                for (uint32_t k = 0u; k < nparams; ++k) {
                    cur_args[k] = unroll_remap_op(back_args[k], vmap, orig_nvals);
                }
            }
        }

        /* Emit final jmp exit_bid(remapped exit_args) using the last iteration's vmap. */
        PirInst ejmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), term_line, term_loc);
        ejmp.targets[0].target    = exit_bid;
        ejmp.targets[0].arg_count = exit_argc;
        if (exit_argc > 0u) {
            ejmp.targets[0].args = pir_alloc_ops(mod, exit_argc);
            for (uint32_t k = 0u; k < exit_argc; ++k) {
                ejmp.targets[0].args[k] = unroll_remap_op(exit_args_snap[k], vmap, orig_nvals);
            }
        }
        pir_fn_append_inst(fn, &fn->blocks.data[dst_bid].insts, ejmp);

        /* Rewrite any live-out uses in reachable blocks outside b using final-iter vmap. */
        for (uint32_t ob = 0u; ob < orig_nblks; ++ob) {
            if (ob == b || ob == dst_bid || !cfg->reachable[ob]) continue;
            const PirBlock *oblk = &fn->blocks.data[ob];
            for (uint32_t j = 0u; j < oblk->insts.len; ++j) {
                PirInst *ins = &fn->insts.data[oblk->insts.data[j]];
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind == PIR_OPER_VAL &&
                        ins->operands[k].u.val < orig_nvals) {
                        PirValueId ov = ins->operands[k].u.val;
                        if (fn->values.data[ov].def_block == b && vmap[ov] != PIR_INVALID_ID) {
                            ins->operands[k].u.val = vmap[ov];
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBranchTarget *bt = pir_inst_target(ins, ti);
                    for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                        if (bt->args[ai].kind == PIR_OPER_VAL &&
                            bt->args[ai].u.val < orig_nvals) {
                            PirValueId ov = bt->args[ai].u.val;
                            if (fn->values.data[ov].def_block == b && vmap[ov] != PIR_INVALID_ID) {
                                bt->args[ai].u.val = vmap[ov];
                            }
                        }
                    }
                }
            }
        }

        free(vmap);
        free(exit_args_snap);
        return true;
    }
    return false;
}

static bool unroll_is_cold_trap_exit(const PirFunction *fn, PirBlockId bid) {
    for (uint32_t hop = 0u; hop < 3u; ++hop) {
        if (bid >= fn->blocks.len) return false;
        const PirBlock *blk = &fn->blocks.data[bid];
        if (blk->insts.len == 0u) return false;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        if (term->op == PIR_OP_TRAP || term->op == PIR_OP_UNREACHABLE || term->op == PIR_OP_RESUME) {
            return true;
        }
        if (term->op == PIR_OP_JMP) {
            bid = term->targets[0].target;
            continue;
        }
        return false;
    }
    return false;
}

/* Unroll a small single-exit multi-block natural loop (e.g. a 5-trip outer loop
 * containing a triangular inner loop `j = i+1..4`) at -O3 so inner trip counts
 * become compile-time constants and subsequent SROA/mem2reg can promote stack arrays. */
static bool try_unroll_one_multiblock_loop(PirModule *mod, PirFunction *fn,
                                           const PirCfg *cfg, const PirDom *dom,
                                           const PirLoopInfo *li,
                                           uint32_t max_mb_trips,
                                           uint32_t max_mb_insts,
                                           uint32_t max_small_mb_blocks,
                                           uint32_t max_small_mb_insts) {
    enum {
        MAX_MB_BLOCKS = 14u,
        MAX_MB_PARAMS = 24u
    };
    if (fn->blocks.len < 3u) return false;
    if (max_small_mb_blocks > MAX_MB_BLOCKS) max_small_mb_blocks = MAX_MB_BLOCKS;
    if (max_small_mb_blocks < 8u) max_small_mb_blocks = 8u;

    bool unrolled = false;
    uint32_t orig_nblks = fn->blocks.len;

    for (uint32_t lx = 0u; lx < li->loops.len; ++lx) {
        const PirLoop *lp = &li->loops.data[lx];
        PirBlockId hdr = lp->header;
        uint32_t kblks = lp->blocks.len;
        if (hdr == 0u || hdr >= orig_nblks || !cfg->reachable[hdr]) continue;
        if (kblks < 2u || kblks > max_small_mb_blocks) continue;

        const PirBlock *hblk = &fn->blocks.data[hdr];
        if (hblk->params.len == 0u || hblk->params.len > MAX_MB_PARAMS) continue;
        if (cfg->preds[hdr].len != 2u) continue;

        PirBlockId p0 = cfg->preds[hdr].data[0];
        PirBlockId p1 = cfg->preds[hdr].data[1];
        PirBlockId pre_bid = PIR_INVALID_ID;
        PirBlockId latch_bid = PIR_INVALID_ID;
        if (p0 < orig_nblks && p1 < orig_nblks) {
            if (!lp->in_loop[p0] && lp->in_loop[p1]) {
                pre_bid = p0; latch_bid = p1;
            } else if (!lp->in_loop[p1] && lp->in_loop[p0]) {
                pre_bid = p1; latch_bid = p0;
            }
        }
        if (pre_bid == PIR_INVALID_ID || !cfg->reachable[pre_bid] ||
            !pir_dom_dominates(dom, hdr, latch_bid)) {
            continue;
        }
        /* Reject if latch is itself the header of an inner loop (could execute >1x). */
        bool latch_is_hdr = false;
        for (uint32_t oy = 0u; oy < li->loops.len; ++oy) {
            if (oy != lx && li->loops.data[oy].header == latch_bid) {
                latch_is_hdr = true;
                break;
            }
        }
        if (latch_is_hdr) continue;

        const PirBlock *pblk = &fn->blocks.data[pre_bid];
        if (pblk->insts.len == 0u) continue;
        const PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
        uint32_t pre_ti = UINT32_MAX;
        if (pterm->op == PIR_OP_JMP && pterm->targets[0].target == hdr) {
            pre_ti = 0u;
        } else if (pterm->op == PIR_OP_BR) {
            if (pterm->targets[0].target == hdr && pterm->targets[1].target != hdr) pre_ti = 0u;
            else if (pterm->targets[1].target == hdr && pterm->targets[0].target != hdr) pre_ti = 1u;
        }
        if (pre_ti == UINT32_MAX || pterm->targets[pre_ti].arg_count != hblk->params.len) {
            continue;
        }

        const PirBlock *lblk = &fn->blocks.data[latch_bid];
        if (lblk->insts.len == 0u) continue;
        const PirInst *lterm = &fn->insts.data[lblk->insts.data[lblk->insts.len - 1u]];
        if (lterm->op != PIR_OP_BR || lterm->operands[0].kind != PIR_OPER_VAL) continue;

        uint32_t back_ti = UINT32_MAX;
        if (lterm->targets[0].target == hdr && lterm->targets[1].target < orig_nblks &&
            !lp->in_loop[lterm->targets[1].target]) {
            back_ti = 0u;
        } else if (lterm->targets[1].target == hdr && lterm->targets[0].target < orig_nblks &&
                   !lp->in_loop[lterm->targets[0].target]) {
            back_ti = 1u;
        } else {
            continue;
        }
        uint32_t exit_ti = 1u - back_ti;
        PirBlockId exit_bid = lterm->targets[exit_ti].target;
        if (lterm->targets[back_ti].arg_count != hblk->params.len) continue;

        uint32_t trips = unroll_compute_const_trips(fn, hdr, latch_bid,
                                                    pterm->targets[pre_ti].args,
                                                    lterm, back_ti, max_mb_trips);
        if (trips == 0u) continue;
        if (kblks > 8u && trips > 4u) continue;
        uint32_t eff_max_insts = (trips <= 4u) ? max_small_mb_insts : max_mb_insts;

        /* Verify single-entry, single-exit, single-backedge, no unsafe ops. */
        bool ok = true;
        bool has_call = false;
        bool has_vec  = false;
        uint32_t total_insts = 0u;
        for (uint32_t m = 0u; m < kblks && ok; ++m) {
            PirBlockId b = lp->blocks.data[m];
            const PirBlock *blk = &fn->blocks.data[b];
            if (blk->insts.len == 0u) { ok = false; break; }
            if (b != hdr) {
                for (uint32_t pi = 0u; pi < cfg->preds[b].len; ++pi) {
                    PirBlockId pb = cfg->preds[b].data[pi];
                    if (pb < orig_nblks && cfg->reachable[pb] && !lp->in_loop[pb]) {
                        ok = false;
                        break;
                    }
                }
                if (!ok) break;
            }
            const PirInst *bt = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            if (b != latch_bid) {
                if (bt->op != PIR_OP_JMP && bt->op != PIR_OP_BR) { ok = false; break; }
                uint32_t nt = pir_inst_target_count(bt);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    const PirBranchTarget *obt = pir_inst_target_const(bt, ti);
                    PirBlockId tg = obt->target;
                    if (tg >= orig_nblks || tg == hdr) {
                        ok = false;
                        break;
                    }
                    if (!lp->in_loop[tg]) {
                        /* Allow cold 0-arg trap/exception side-exits (bounds/overflow checks). */
                        if (tg == exit_bid || obt->arg_count != 0u ||
                            fn->blocks.data[tg].params.len != 0u ||
                            !unroll_is_cold_trap_exit(fn, tg)) {
                            ok = false;
                            break;
                        }
                    }
                }
                if (!ok) break;
            }
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (!pir_inst_is_dbg(ins)) total_insts++;
                if (ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_ALLOCA_DYN ||
                    ins->op == PIR_OP_STACKSAVE || ins->op == PIR_OP_STACKRESTORE ||
                    ins->op == PIR_OP_VA_START || ins->op == PIR_OP_DBG_DECLARE ||
                    ins->op == PIR_OP_CALL_INDIRECT ||
                    ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT ||
                    ins->op == PIR_OP_RESUME ||
                    pir_call_is_returns_twice(mod, ins)) {
                    ok = false;
                    break;
                }
                if (ins->op == PIR_OP_CALL) {
                    has_call = true;
                }
                if (unroll_inst_is_vec(fn, ins)) {
                    has_vec = true;
                }
            }
        }
        if (!ok || (has_call && trips > 4u) ||
            (has_vec && (trips > 4u || trips * total_insts > 48u)) ||
            trips * total_insts > eff_max_insts ||
            loop_vals_used_outside(fn, lp->in_loop)) {
            continue;
        }

        /* Build ordered block list with hdr at index 0. */
        PirBlockId orig_bids[MAX_MB_BLOCKS];
        uint32_t   orig_lens[MAX_MB_BLOCKS];
        uint32_t   latch_idx = 0u;
        orig_bids[0] = hdr;
        uint32_t fill = 1u;
        for (uint32_t m = 0u; m < kblks; ++m) {
            if (lp->blocks.data[m] != hdr) orig_bids[fill++] = lp->blocks.data[m];
        }
        uint32_t *bid_to_idx = (uint32_t *)malloc(orig_nblks * sizeof(uint32_t));
        if (!bid_to_idx) abort();
        for (uint32_t b = 0u; b < orig_nblks; ++b) bid_to_idx[b] = UINT32_MAX;
        for (uint32_t m = 0u; m < kblks; ++m) {
            bid_to_idx[orig_bids[m]] = m;
            orig_lens[m] = fn->blocks.data[orig_bids[m]].insts.len;
            if (orig_bids[m] == latch_bid) latch_idx = m;
        }

        /* Snapshot header params, init/back/exit args, and original instruction IDs. */
        uint32_t nparams    = hblk->params.len;
        uint32_t orig_nvals = fn->values.len;
        PirValueId h_params[MAX_MB_PARAMS];
        PirType    h_ptypes[MAX_MB_PARAMS];
        PirOperand cur_args[MAX_MB_PARAMS];
        PirOperand back_args[MAX_MB_PARAMS];
        for (uint32_t k = 0u; k < nparams; ++k) {
            h_params[k]  = hblk->params.data[k];
            h_ptypes[k]  = fn->values.data[h_params[k]].type;
            cur_args[k]  = pterm->targets[pre_ti].args[k];
            back_args[k] = lterm->targets[back_ti].args[k];
        }
        uint32_t exit_argc = lterm->targets[exit_ti].arg_count;
        PirOperand *exit_args_snap = exit_argc > 0u
            ? (PirOperand *)malloc(exit_argc * sizeof(PirOperand)) : NULL;
        if (exit_argc > 0u && !exit_args_snap) abort();
        for (uint32_t k = 0u; k < exit_argc; ++k) {
            exit_args_snap[k] = lterm->targets[exit_ti].args[k];
        }
        uint32_t term_line = lterm->src_line;
        uint32_t term_loc  = lterm->loc_idx;

        PirBlockId *clone_bids = (PirBlockId *)malloc((size_t)trips * kblks * sizeof(PirBlockId));
        PirValueId *vmap       = (PirValueId *)malloc((orig_nvals > 0u ? orig_nvals : 1u) * sizeof(PirValueId));
        if (!clone_bids || !vmap) abort();

        for (uint32_t t = 0u; t < trips; ++t) {
            for (uint32_t m = 0u; m < kblks; ++m) {
                uint32_t bline = fn->blocks.data[orig_bids[m]].src_line;
                clone_bids[t * kblks + m] = pir_fn_new_block(mod, fn, "unr_m", bline);
            }
        }

        /* Redirect preheader jump/branch edge to first cloned header (0 args). */
        PirInstId pterm_id = fn->blocks.data[pre_bid].insts.data[fn->blocks.data[pre_bid].insts.len - 1u];
        fn->insts.data[pterm_id].targets[pre_ti].target    = clone_bids[0];
        fn->insts.data[pterm_id].targets[pre_ti].arg_count = 0u;
        fn->insts.data[pterm_id].targets[pre_ti].args      = NULL;

        for (uint32_t t = 0u; t < trips; ++t) {
            for (uint32_t v = 0u; v < orig_nvals; ++v) vmap[v] = PIR_INVALID_ID;

            /* Bind header parameters for iteration t. */
            PirBlockId dst_hdr = clone_bids[t * kblks + 0u];
            for (uint32_t k = 0u; k < nparams; ++k) {
                if (cur_args[k].kind == PIR_OPER_VAL) {
                    vmap[h_params[k]] = cur_args[k].u.val;
                } else {
                    vmap[h_params[k]] = pir_emit_materialize_op(
                        mod, fn, dst_hdr, &fn->blocks.data[dst_hdr].insts,
                        PIR_INVALID_ID, "unr_p", h_ptypes[k], cur_args[k],
                        term_line, term_loc);
                }
            }

            /* Clone block parameters for all non-header loop blocks. */
            for (uint32_t m = 1u; m < kblks; ++m) {
                PirBlockId ob = orig_bids[m];
                PirBlockId db = clone_bids[t * kblks + m];
                uint32_t np = fn->blocks.data[ob].params.len;
                for (uint32_t k = 0u; k < np; ++k) {
                    PirValueId old_p = fn->blocks.data[ob].params.data[k];
                    PirType pty = fn->values.data[old_p].type;
                    PirValueId new_p = pir_fn_new_val(mod, fn, "unr_bp", pty, db, PIR_INVALID_ID, k);
                    PIR_VEC_PUSH(&fn->blocks.data[db].params, new_p);
                    if (old_p < orig_nvals) vmap[old_p] = new_p;
                }
            }

            /* Pass 1: pre-allocate all instruction result ValueIds across the loop body
             * so cross-block defs in arbitrary block order resolve cleanly. */
            for (uint32_t m = 0u; m < kblks; ++m) {
                PirBlockId ob = orig_bids[m];
                PirBlockId db = clone_bids[t * kblks + m];
                uint32_t limit = (m == latch_idx) ? (orig_lens[m] - 1u) : orig_lens[m];
                for (uint32_t j = 0u; j < limit; ++j) {
                    PirInstId oiid = fn->blocks.data[ob].insts.data[j];
                    const PirInst *orig = &fn->insts.data[oiid];
                    uint32_t rc = pir_inst_result_count(orig);
                    for (uint32_t r = 0u; r < rc; ++r) {
                        PirValueId old_rv = pir_inst_result(orig, r);
                        if (old_rv != PIR_INVALID_ID && old_rv < orig_nvals) {
                            PirType rty = fn->values.data[old_rv].type;
                            PirValueId nrv = pir_fn_new_val(mod, fn, "unr", rty, db, PIR_INVALID_ID, r);
                            vmap[old_rv] = nrv;
                        }
                    }
                }
            }

            /* Pass 2: clone instructions with remapped operands, results, and branch targets. */
            PirBlockId *iter_bmap = (PirBlockId *)malloc(orig_nblks * sizeof(PirBlockId));
            if (!iter_bmap) abort();
            for (uint32_t ob_i = 0u; ob_i < orig_nblks; ++ob_i) iter_bmap[ob_i] = PIR_INVALID_ID;
            for (uint32_t m = 0u; m < kblks; ++m) {
                iter_bmap[orig_bids[m]] = clone_bids[t * kblks + m];
            }
            for (uint32_t m = 0u; m < kblks; ++m) {
                PirBlockId ob = orig_bids[m];
                PirBlockId db = clone_bids[t * kblks + m];
                uint32_t limit = (m == latch_idx) ? (orig_lens[m] - 1u) : orig_lens[m];
                for (uint32_t j = 0u; j < limit; ++j) {
                    PirInstId oiid = fn->blocks.data[ob].insts.data[j];
                    PirInst orig = fn->insts.data[oiid];
                    PirInst ni = pir_clone_inst_remapped(mod, fn, db, &orig,
                                                         vmap, orig_nvals,
                                                         iter_bmap, orig_nblks, NULL);
                    pir_fn_append_inst(fn, &fn->blocks.data[db].insts, ni);
                }

                if (m == latch_idx) {
                    PirInst ejmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID),
                                                 term_line, term_loc);
                    if (t + 1u < trips) {
                        ejmp.targets[0].target    = clone_bids[(t + 1u) * kblks + 0u];
                        ejmp.targets[0].arg_count = 0u;
                        ejmp.targets[0].args      = NULL;
                    } else {
                        ejmp.targets[0].target    = exit_bid;
                        ejmp.targets[0].arg_count = exit_argc;
                        if (exit_argc > 0u) {
                            ejmp.targets[0].args = pir_alloc_ops(mod, exit_argc);
                            for (uint32_t k = 0u; k < exit_argc; ++k) {
                                ejmp.targets[0].args[k] = unroll_remap_op(exit_args_snap[k], vmap, orig_nvals);
                            }
                        }
                    }
                    pir_fn_append_inst(fn, &fn->blocks.data[db].insts, ejmp);
                }
            }
            free(iter_bmap);

            if (t + 1u < trips) {
                for (uint32_t k = 0u; k < nparams; ++k) {
                    cur_args[k] = unroll_remap_op(back_args[k], vmap, orig_nvals);
                }
            }
        }

        free(vmap);
        free(clone_bids);
        free(exit_args_snap);
        free(bid_to_idx);
        unrolled = true;
        break;
    }

    return unrolled;
}

/* Check whether every early exit from `lp` (exits other than the normal counter exit
 * `norm_exit_src -> norm_exit_blk`) targets a single cold return block. */
static bool ee_loop_is_single_ret_early_exit(const PirFunction *fn, const PirLoop *lp,
                                             PirBlockId norm_exit_src, PirBlockId norm_exit_blk) {
    PirBlockId ee_tgt = PIR_INVALID_ID;
    uint32_t nblks = fn->blocks.len;
    for (uint32_t m = 0u; m < lp->blocks.len; ++m) {
        PirBlockId b = lp->blocks.data[m];
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) return false;
        const PirInst *bt = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        uint32_t nt = pir_inst_target_count(bt);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBlockId tg = pir_inst_target_const(bt, ti)->target;
            if (tg < lp->num_blocks && lp->in_loop[tg]) continue;
            if (b == norm_exit_src && tg == norm_exit_blk) continue;
            if (tg >= nblks) return false;
            if (ee_tgt == PIR_INVALID_ID) ee_tgt = tg;
            else if (ee_tgt != tg) return false;
        }
    }
    if (ee_tgt == PIR_INVALID_ID) return false;
    const PirBlock *eb = &fn->blocks.data[ee_tgt];
    if (eb->insts.len == 0u) return false;
    const PirInst *et = &fn->insts.data[eb->insts.data[eb->insts.len - 1u]];
    if (et->op == PIR_OP_RET) return true;
    if (et->op == PIR_OP_JMP && pir_block_non_dbg_count(fn, eb) <= 2u) {
        PirBlockId dst = et->targets[0].target;
        if (dst < nblks && fn->blocks.data[dst].insts.len > 0u) {
            const PirBlock *db = &fn->blocks.data[dst];
            if (fn->insts.data[db->insts.data[db->insts.len - 1u]].op == PIR_OP_RET) {
                return true;
            }
        }
    }
    return false;
}

/* Unroll a tiny top-tested counted loop with early exits (e.g. insertion sort inner
 * `while (j >= 0 && a[j] > v) { a[j+1] = a[j]; j--; }` after unrolling outer `i = 1..4`).
 * Eliminates dynamic loop overhead & exposes constant array indices for SROA/mem2reg. */
static bool try_unroll_bounded_early_exit_loop(PirModule *mod, PirFunction *fn,
                                               const PirCfg *cfg, const PirDom *dom,
                                               const PirLoopInfo *li,
                                               uint32_t max_ee_trips,
                                               uint32_t max_ee_insts,
                                               uint32_t compact_ee_trips) {
    enum {
        MAX_EE_BLOCKS = 6u,
        MAX_EE_PARAMS = 16u
    };
    uint32_t sim_max_trips = (compact_ee_trips > max_ee_trips) ? compact_ee_trips : max_ee_trips;
    if (fn->blocks.len < 3u || sim_max_trips == 0u) return false;

    bool unrolled = false;
    uint32_t orig_nblks = fn->blocks.len;

    for (uint32_t lx = 0u; lx < li->loops.len; ++lx) {
        const PirLoop *lp = &li->loops.data[lx];
        PirBlockId hdr = lp->header;
        uint32_t kblks = lp->blocks.len;
        if (hdr == 0u || hdr >= orig_nblks || !cfg->reachable[hdr]) continue;
        if (kblks < 2u || kblks > MAX_EE_BLOCKS) continue;

        /* Innermost loops only. */
        if (!pir_loop_is_innermost(li, lx)) continue;

        const PirBlock *hblk = &fn->blocks.data[hdr];
        if (hblk->params.len == 0u || hblk->params.len > MAX_EE_PARAMS) continue;
        if (cfg->preds[hdr].len != 2u || hblk->insts.len < 2u) continue;

        PirBlockId p0 = cfg->preds[hdr].data[0];
        PirBlockId p1 = cfg->preds[hdr].data[1];
        PirBlockId pre_bid = PIR_INVALID_ID, latch_bid = PIR_INVALID_ID;
        if (p0 < orig_nblks && p1 < orig_nblks) {
            if (!lp->in_loop[p0] && lp->in_loop[p1]) { pre_bid = p0; latch_bid = p1; }
            else if (!lp->in_loop[p1] && lp->in_loop[p0]) { pre_bid = p1; latch_bid = p0; }
        }
        if (pre_bid == PIR_INVALID_ID || !cfg->reachable[pre_bid] || latch_bid == hdr) continue;

        const PirBlock *pblk = &fn->blocks.data[pre_bid];
        if (pblk->insts.len == 0u) continue;
        const PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
        if (pterm->op != PIR_OP_JMP || pterm->targets[0].target != hdr ||
            pterm->targets[0].arg_count != hblk->params.len) {
            continue;
        }

        const PirBlock *lblk = &fn->blocks.data[latch_bid];
        if (lblk->insts.len == 0u) continue;
        const PirInst *lterm = &fn->insts.data[lblk->insts.data[lblk->insts.len - 1u]];
        if (lterm->op != PIR_OP_JMP || lterm->targets[0].target != hdr ||
            lterm->targets[0].arg_count != hblk->params.len) {
            continue;
        }

        /* Header must end with BR on a pure compare of a header param vs constant limit. */
        const PirInst *hterm = &fn->insts.data[hblk->insts.data[hblk->insts.len - 1u]];
        if (hterm->op != PIR_OP_BR || hterm->operands[0].kind != PIR_OPER_VAL) continue;
        uint32_t body_ti = UINT32_MAX;
        if (hterm->targets[0].target < orig_nblks && lp->in_loop[hterm->targets[0].target] &&
            hterm->targets[1].target < orig_nblks && !lp->in_loop[hterm->targets[1].target]) {
            body_ti = 0u;
        } else if (hterm->targets[1].target < orig_nblks && lp->in_loop[hterm->targets[1].target] &&
                   hterm->targets[0].target < orig_nblks && !lp->in_loop[hterm->targets[0].target]) {
            body_ti = 1u;
        } else {
            continue;
        }
        uint32_t exit_ti = 1u - body_ti;
        PirBlockId body_entry = hterm->targets[body_ti].target;
        PirBlockId hdr_exit   = hterm->targets[exit_ti].target;
        if (body_entry == hdr || hterm->targets[body_ti].arg_count != 0u) continue;

        /* Header must contain only the compare (plus debug/const/copy) so the latch can
         * skip the final header test safely on the last unrolled iteration. */
        PirValueId cval = hterm->operands[0].u.val;
        if (cval >= fn->values.len || fn->values.data[cval].def_block != hdr) continue;
        PirInstId cmp_iid = fn->values.data[cval].def_inst;
        if (cmp_iid == PIR_INVALID_ID) continue;
        bool hdr_clean = true;
        for (uint32_t j = 0u; j + 1u < hblk->insts.len; ++j) {
            PirInstId hi = hblk->insts.data[j];
            const PirInst *ins = &fn->insts.data[hi];
            if (hi == cmp_iid || pir_inst_is_dbg(ins) || ins->op == PIR_OP_CONST) continue;
            hdr_clean = false;
            break;
        }
        if (!hdr_clean) continue;

        const PirInst *cmp = &fn->insts.data[cmp_iid];
        if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U || cmp->operand_count != 2u ||
            cmp->ty.kind != PIR_TYPE_SCALAR) {
            continue;
        }
        uint32_t bits = pir_scalar_int_bits(cmp->ty);
        if (bits != 32u && bits != 64u) continue;

        /* Identify IV header param & constant limit (canonicalizing operand order). */
        PirOpcode cop = cmp->op;
        PirValueId iv_val = PIR_INVALID_ID;
        int64_t lim_s = 0;
        uint64_t lim_u = 0u;
        bool is_signed = (cop == PIR_OP_CMP_LT_S || cop == PIR_OP_CMP_LE_S ||
                          cop == PIR_OP_CMP_GT_S || cop == PIR_OP_CMP_GE_S);
        if (cmp->operands[0].kind == PIR_OPER_VAL &&
            pir_op_const_int(fn, cmp->operands[1], &lim_u)) {
            iv_val = cmp->operands[0].u.val;
        } else if (cmp->operands[1].kind == PIR_OPER_VAL &&
                   pir_op_const_int(fn, cmp->operands[0], &lim_u)) {
            iv_val = cmp->operands[1].u.val;
            if      (cop == PIR_OP_CMP_LT_S) cop = PIR_OP_CMP_GT_S;
            else if (cop == PIR_OP_CMP_LE_S) cop = PIR_OP_CMP_GE_S;
            else if (cop == PIR_OP_CMP_GT_S) cop = PIR_OP_CMP_LT_S;
            else if (cop == PIR_OP_CMP_GE_S) cop = PIR_OP_CMP_LE_S;
            else if (cop == PIR_OP_CMP_LT_U) cop = PIR_OP_CMP_GT_U;
            else if (cop == PIR_OP_CMP_LE_U) cop = PIR_OP_CMP_GE_U;
            else if (cop == PIR_OP_CMP_GT_U) cop = PIR_OP_CMP_LT_U;
            else if (cop == PIR_OP_CMP_GE_U) cop = PIR_OP_CMP_LE_U;
        } else {
            continue;
        }

        uint32_t iv_idx = UINT32_MAX;
        for (uint32_t k = 0u; k < hblk->params.len; ++k) {
            if (hblk->params.data[k] == iv_val) { iv_idx = k; break; }
        }
        if (iv_idx == UINT32_MAX) continue;

        uint64_t init_u = 0u;
        if (!pir_op_const_int(fn, pterm->targets[0].args[iv_idx], &init_u)) continue;

        /* Backedge IV update must be add/sub(iv, +-1) defined in loop. */
        PirOperand b_iv = lterm->targets[0].args[iv_idx];
        int64_t step = 0;
        if (b_iv.kind == PIR_OPER_VAL && b_iv.u.val < fn->values.len) {
            PirInstId sid = fn->values.data[b_iv.u.val].def_inst;
            if (sid != PIR_INVALID_ID) {
                const PirInst *si = &fn->insts.data[sid];
                if ((si->op == PIR_OP_ADD || si->op == PIR_OP_SUB) && si->operand_count == 2u &&
                    (si->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                    int64_t sc = 0;
                    if (si->operands[0].kind == PIR_OPER_VAL && si->operands[0].u.val == iv_val &&
                        pir_op_const_i64(fn, si->operands[1], &sc)) {
                        step = (si->op == PIR_OP_SUB) ? -sc : sc;
                    } else if (si->op == PIR_OP_ADD && si->operands[1].kind == PIR_OPER_VAL &&
                               si->operands[1].u.val == iv_val &&
                               pir_op_const_i64(fn, si->operands[0], &sc)) {
                        step = sc;
                    }
                }
            }
        } else if (pir_op_const_i64(fn, b_iv, &step)) {
            /* Constant backedge (e.g. i=1 insertion step: j=0 -> j=-1): simulate directly! */
            int64_t init_s = pir_sext_bits(init_u, bits);
            step = step - init_s;
        }
        if (step != 1 && step != -1) continue;

        /* Simulate exact max trip count <= sim_max_trips directly on bit-exact integer values! */
        uint64_t mask = pir_mask_bits(bits);
        uint64_t cur_u = init_u & mask;
        lim_u &= mask;
        lim_s = pir_sext_bits(lim_u, bits);
        uint32_t max_trips = 0u;
        bool bounded = false;
        for (uint32_t t = 0u; t <= sim_max_trips; ++t) {
            int64_t cur_s = pir_sext_bits(cur_u, bits);
            bool cmp_true = false;
            if      (cop == PIR_OP_CMP_EQ)   cmp_true = (cur_u == lim_u);
            else if (cop == PIR_OP_CMP_NE)   cmp_true = (cur_u != lim_u);
            else if (cop == PIR_OP_CMP_LT_S) cmp_true = (cur_s <  lim_s);
            else if (cop == PIR_OP_CMP_LE_S) cmp_true = (cur_s <= lim_s);
            else if (cop == PIR_OP_CMP_GT_S) cmp_true = (cur_s >  lim_s);
            else if (cop == PIR_OP_CMP_GE_S) cmp_true = (cur_s >= lim_s);
            else if (cop == PIR_OP_CMP_LT_U) cmp_true = (cur_u <  lim_u);
            else if (cop == PIR_OP_CMP_LE_U) cmp_true = (cur_u <= lim_u);
            else if (cop == PIR_OP_CMP_GT_U) cmp_true = (cur_u >  lim_u);
            else if (cop == PIR_OP_CMP_GE_U) cmp_true = (cur_u >= lim_u);
            bool enter_body = (body_ti == 0u) ? cmp_true : !cmp_true;
            if (!enter_body) {
                max_trips = t;
                bounded = true;
                break;
            }
            if (t == sim_max_trips) break;
            /* Check signed overflow when stepping signed IV. */
            if (is_signed) {
                int64_t smin = (bits == 64u) ? INT64_MIN : -(int64_t)(UINT64_C(1) << (bits - 1u));
                int64_t smax = (bits == 64u) ? INT64_MAX :  (int64_t)((UINT64_C(1) << (bits - 1u)) - 1u);
                if ((step > 0 && cur_s == smax) || (step < 0 && cur_s == smin)) break;
            }
            cur_u = (cur_u + (uint64_t)step) & mask;
        }
        if (!bounded || max_trips == 0u || max_trips > sim_max_trips) continue;

        /* Validate loop body: single-entry, single-backedge (only latch jumps to hdr),
         * no unsafe ops, no bare live-out values used outside lp. */
        bool ok = true;
        bool has_vec = false;
        uint32_t total_insts = 0u;
        for (uint32_t m = 0u; m < kblks && ok; ++m) {
            PirBlockId b = lp->blocks.data[m];
            const PirBlock *blk = &fn->blocks.data[b];
            if (blk->insts.len == 0u) { ok = false; break; }
            if (b != hdr) {
                for (uint32_t pi = 0u; pi < cfg->preds[b].len; ++pi) {
                    PirBlockId pb = cfg->preds[b].data[pi];
                    if (pb < orig_nblks && cfg->reachable[pb] && !lp->in_loop[pb]) {
                        ok = false; break;
                    }
                }
                if (!ok) break;
            }
            const PirInst *bt = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            if (bt->op != PIR_OP_JMP && bt->op != PIR_OP_BR) { ok = false; break; }
            if (b != latch_bid) {
                uint32_t nt = pir_inst_target_count(bt);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBlockId tg = pir_inst_target_const(bt, ti)->target;
                    if (tg >= orig_nblks || tg == hdr) { ok = false; break; }
                }
                if (!ok) break;
            }
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (!pir_inst_is_dbg(ins)) total_insts++;
                if (ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_ALLOCA_DYN ||
                    ins->op == PIR_OP_STACKSAVE || ins->op == PIR_OP_STACKRESTORE ||
                    ins->op == PIR_OP_VA_START || ins->op == PIR_OP_DBG_DECLARE ||
                    ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT ||
                    ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT ||
                    ins->op == PIR_OP_RESUME ||
                    pir_call_is_returns_twice(mod, ins)) {
                    ok = false; break;
                }
                if (unroll_inst_is_vec(fn, ins)) {
                    has_vec = true;
                }
            }
        }
        if (!ok || (has_vec && (max_trips > 4u || max_trips * total_insts > 48u))) {
            continue;
        }
        if (max_trips > max_ee_trips) {
            uint32_t hdr_real = pir_block_non_dbg_count(fn, hblk);
            uint32_t body_insts = (total_insts > hdr_real) ? (total_insts - hdr_real) : 0u;
            if (body_insts > 14u || max_trips * total_insts > 128u ||
                !ee_loop_is_single_ret_early_exit(fn, lp, hdr, hdr_exit)) {
                continue;
            }
        } else if (max_trips * total_insts > max_ee_insts) {
            continue;
        }

        /* Collect any bare live-out values used outside lp. If all live-outs are header params
         * and all exits from lp go exclusively to hdr_exit (whose preds are all in lp), we can
         * materialize LCSSA params on hdr_exit before unrolling (e.g. insertion-sort `j`). */
        uint32_t orig_nvals_pre = fn->values.len;
        PirValueId ee_lo[MAX_EE_PARAMS];
        uint32_t   n_ee_lo = 0u;
        bool       lo_ok = true;
        for (uint32_t ob = 0u; ob < orig_nblks && lo_ok; ++ob) {
            if (lp->in_loop[ob]) continue;
            const PirBlock *oblk = &fn->blocks.data[ob];
            for (uint32_t j = 0u; j < oblk->insts.len && lo_ok; ++j) {
                const PirInst *ins = &fn->insts.data[oblk->insts.data[j]];
                if (pir_inst_is_dbg(ins)) continue;
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind == PIR_OPER_VAL && ins->operands[k].u.val < orig_nvals_pre) {
                        PirValueId v = ins->operands[k].u.val;
                        PirBlockId db = fn->values.data[v].def_block;
                        if (db != PIR_INVALID_ID && db < lp->num_blocks && lp->in_loop[db]) {
                            bool is_hp = false;
                            for (uint32_t p = 0u; p < hblk->params.len; ++p) {
                                if (hblk->params.data[p] == v) { is_hp = true; break; }
                            }
                            if (!is_hp) { lo_ok = false; break; }
                            bool dup = false;
                            for (uint32_t q = 0u; q < n_ee_lo; ++q) {
                                if (ee_lo[q] == v) { dup = true; break; }
                            }
                            if (!dup) {
                                if (n_ee_lo >= MAX_EE_PARAMS) { lo_ok = false; break; }
                                ee_lo[n_ee_lo++] = v;
                            }
                        }
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt && lo_ok; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                        if (bt->args[ai].kind == PIR_OPER_VAL && bt->args[ai].u.val < orig_nvals_pre) {
                            PirValueId v = bt->args[ai].u.val;
                            PirBlockId db = fn->values.data[v].def_block;
                            if (db != PIR_INVALID_ID && db < lp->num_blocks && lp->in_loop[db]) {
                                bool is_hp = false;
                                for (uint32_t p = 0u; p < hblk->params.len; ++p) {
                                    if (hblk->params.data[p] == v) { is_hp = true; break; }
                                }
                                if (!is_hp) { lo_ok = false; break; }
                                bool dup = false;
                                for (uint32_t q = 0u; q < n_ee_lo; ++q) {
                                    if (ee_lo[q] == v) { dup = true; break; }
                                }
                                if (!dup) {
                                    if (n_ee_lo >= MAX_EE_PARAMS) { lo_ok = false; break; }
                                    ee_lo[n_ee_lo++] = v;
                                }
                            }
                        }
                    }
                }
            }
        }
        if (!lo_ok) continue;
        if (n_ee_lo > 0u) {
            /* Verify hdr_exit dominates all external uses and ALL preds of hdr_exit are in lp. */
            if (hdr_exit == 0u || hdr_exit >= orig_nblks || !cfg->reachable[hdr_exit]) continue;
            bool exit_ok = true;
            for (uint32_t pb = 0u; pb < orig_nblks && exit_ok; ++pb) {
                const PirBlock *pblk_ck = &fn->blocks.data[pb];
                if (pblk_ck->insts.len == 0u) continue;
                const PirInst *pt = &fn->insts.data[pblk_ck->insts.data[pblk_ck->insts.len - 1u]];
                uint32_t pnt = pir_inst_target_count(pt);
                for (uint32_t pti = 0u; pti < pnt; ++pti) {
                    PirBlockId tg = pir_inst_target_const(pt, pti)->target;
                    if (tg == hdr_exit && !lp->in_loop[pb]) { exit_ok = false; break; }
                    if (lp->in_loop[pb] && tg < orig_nblks && !lp->in_loop[tg] && tg != hdr_exit) {
                        exit_ok = false; break;
                    }
                }
            }
            for (uint32_t ob = 0u; ob < orig_nblks && exit_ok; ++ob) {
                if (lp->in_loop[ob] || !cfg->reachable[ob]) continue;
                const PirBlock *oblk = &fn->blocks.data[ob];
                bool uses_lo = false;
                for (uint32_t j = 0u; j < oblk->insts.len && !uses_lo; ++j) {
                    const PirInst *ins = &fn->insts.data[oblk->insts.data[j]];
                    if (pir_inst_is_dbg(ins)) continue;
                    for (uint32_t k = 0u; k < ins->operand_count && !uses_lo; ++k) {
                        if (ins->operands[k].kind == PIR_OPER_VAL) {
                            for (uint32_t q = 0u; q < n_ee_lo; ++q) {
                                if (ins->operands[k].u.val == ee_lo[q]) { uses_lo = true; break; }
                            }
                        }
                    }
                    uint32_t nt = pir_inst_target_count(ins);
                    for (uint32_t ti = 0u; ti < nt && !uses_lo; ++ti) {
                        const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                        for (uint32_t ai = 0u; ai < bt->arg_count && !uses_lo; ++ai) {
                            if (bt->args[ai].kind == PIR_OPER_VAL) {
                                for (uint32_t q = 0u; q < n_ee_lo; ++q) {
                                    if (bt->args[ai].u.val == ee_lo[q]) { uses_lo = true; break; }
                                }
                            }
                        }
                    }
                }
                if (uses_lo && !pir_dom_dominates(dom, hdr_exit, ob)) exit_ok = false;
            }
            if (!exit_ok) continue;

            /* Materialize LCSSA block params on hdr_exit now. */
            PirValueId lcssa_p[MAX_EE_PARAMS];
            for (uint32_t q = 0u; q < n_ee_lo; ++q) {
                PirType vty = fn->values.data[ee_lo[q]].type;
                uint32_t pidx = fn->blocks.data[hdr_exit].params.len;
                lcssa_p[q] = pir_fn_new_val(mod, fn, "ee_lo", vty, hdr_exit, PIR_INVALID_ID, pidx);
                PIR_VEC_PUSH(&fn->blocks.data[hdr_exit].params, lcssa_p[q]);
            }
            for (uint32_t m = 0u; m < kblks; ++m) {
                PirBlockId b = lp->blocks.data[m];
                PirInstId tid = fn->blocks.data[b].insts.data[fn->blocks.data[b].insts.len - 1u];
                PirInst *tins = &fn->insts.data[tid];
                uint32_t nt = pir_inst_target_count(tins);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBranchTarget *bt = pir_inst_target(tins, ti);
                    if (bt->target == hdr_exit) {
                        uint32_t old_ac = bt->arg_count;
                        PirOperand *na = pir_alloc_ops(mod, old_ac + n_ee_lo);
                        if (old_ac > 0u && bt->args) {
                            memcpy(na, bt->args, (size_t)old_ac * sizeof(PirOperand));
                        }
                        for (uint32_t q = 0u; q < n_ee_lo; ++q) {
                            na[old_ac + q] = pir_op_val(ee_lo[q], fn->values.data[ee_lo[q]].type);
                        }
                        bt->args      = na;
                        bt->arg_count = old_ac + n_ee_lo;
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
                        for (uint32_t q = 0u; q < n_ee_lo; ++q) {
                            if (ins->operands[k].u.val == ee_lo[q]) {
                                ins->operands[k].u.val = lcssa_p[q];
                                break;
                            }
                        }
                    }
                    uint32_t nt = pir_inst_target_count(ins);
                    for (uint32_t ti = 0u; ti < nt; ++ti) {
                        PirBranchTarget *bt = pir_inst_target(ins, ti);
                        for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                            if (bt->args[ai].kind != PIR_OPER_VAL) continue;
                            for (uint32_t q = 0u; q < n_ee_lo; ++q) {
                                if (bt->args[ai].u.val == ee_lo[q]) {
                                    bt->args[ai].u.val = lcssa_p[q];
                                    break;
                                }
                            }
                        }
                    }
                }
            }
            /* Re-fetch hterm/pterm/lterm pointers cleanly (no reallocation occurred on insts/blocks,
             * only hdr_exit.params and target args). */
            hterm = &fn->insts.data[hblk->insts.data[hblk->insts.len - 1u]];
        }

        /* Snapshot header/latch/exit metadata before mutating fn->blocks / fn->insts. */
        PirBlockId orig_bids[MAX_EE_BLOCKS];
        uint32_t   orig_lens[MAX_EE_BLOCKS];
        uint32_t   latch_idx = 0u, body_entry_idx = 0u;
        orig_bids[0] = hdr;
        uint32_t fill = 1u;
        for (uint32_t m = 0u; m < kblks; ++m) {
            if (lp->blocks.data[m] != hdr) orig_bids[fill++] = lp->blocks.data[m];
        }
        for (uint32_t m = 0u; m < kblks; ++m) {
            orig_lens[m] = fn->blocks.data[orig_bids[m]].insts.len;
            if (orig_bids[m] == latch_bid)  latch_idx      = m;
            if (orig_bids[m] == body_entry) body_entry_idx = m;
        }

        uint32_t nparams    = hblk->params.len;
        uint32_t orig_nvals = fn->values.len;
        PirValueId h_params[MAX_EE_PARAMS];
        PirType    h_ptypes[MAX_EE_PARAMS];
        PirOperand cur_args[MAX_EE_PARAMS];
        PirOperand back_args[MAX_EE_PARAMS];
        for (uint32_t k = 0u; k < nparams; ++k) {
            h_params[k]  = hblk->params.data[k];
            h_ptypes[k]  = fn->values.data[h_params[k]].type;
            cur_args[k]  = pterm->targets[0].args[k];
            back_args[k] = lterm->targets[0].args[k];
        }
        uint32_t hexit_argc = hterm->targets[exit_ti].arg_count;
        PirOperand *hexit_args = hexit_argc > 0u
            ? (PirOperand *)malloc(hexit_argc * sizeof(PirOperand)) : NULL;
        if (hexit_argc > 0u && !hexit_args) abort();
        for (uint32_t k = 0u; k < hexit_argc; ++k) {
            hexit_args[k] = hterm->targets[exit_ti].args[k];
        }
        uint32_t hline = hterm->src_line;
        uint32_t hloc  = hterm->loc_idx;

        PirBlockId *clone_bids = (PirBlockId *)malloc((size_t)max_trips * kblks * sizeof(PirBlockId));
        PirValueId *vmap       = (PirValueId *)malloc((orig_nvals > 0u ? orig_nvals : 1u) * sizeof(PirValueId));
        if (!clone_bids || !vmap) abort();
        for (uint32_t t = 0u; t < max_trips; ++t) {
            for (uint32_t m = 0u; m < kblks; ++m) {
                clone_bids[t * kblks + m] = pir_fn_new_block(mod, fn, "unr_e",
                                                             fn->blocks.data[orig_bids[m]].src_line);
            }
        }

        PirInstId pterm_id = fn->blocks.data[pre_bid].insts.data[fn->blocks.data[pre_bid].insts.len - 1u];
        fn->insts.data[pterm_id].targets[0].target    = clone_bids[0];
        fn->insts.data[pterm_id].targets[0].arg_count = 0u;
        fn->insts.data[pterm_id].targets[0].args      = NULL;

        for (uint32_t t = 0u; t < max_trips; ++t) {
            for (uint32_t v = 0u; v < orig_nvals; ++v) vmap[v] = PIR_INVALID_ID;

            PirBlockId dst_hdr = clone_bids[t * kblks + 0u];
            for (uint32_t k = 0u; k < nparams; ++k) {
                if (cur_args[k].kind == PIR_OPER_VAL) {
                    vmap[h_params[k]] = cur_args[k].u.val;
                } else {
                    vmap[h_params[k]] = pir_emit_materialize_op(
                        mod, fn, dst_hdr, &fn->blocks.data[dst_hdr].insts,
                        PIR_INVALID_ID, "unr_ep", h_ptypes[k], cur_args[k], hline, hloc);
                }
            }
            /* Header jumps unconditionally to body_entry clone for this iteration. */
            {
                PirInst hj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), hline, hloc);
                hj.targets[0].target    = clone_bids[t * kblks + body_entry_idx];
                hj.targets[0].arg_count = 0u;
                hj.targets[0].args      = NULL;
                pir_fn_append_inst(fn, &fn->blocks.data[dst_hdr].insts, hj);
            }

            /* Clone non-header block params. */
            for (uint32_t m = 1u; m < kblks; ++m) {
                PirBlockId ob = orig_bids[m];
                PirBlockId db = clone_bids[t * kblks + m];
                uint32_t np = fn->blocks.data[ob].params.len;
                for (uint32_t k = 0u; k < np; ++k) {
                    PirValueId old_p = fn->blocks.data[ob].params.data[k];
                    PirType pty = fn->values.data[old_p].type;
                    PirValueId new_p = pir_fn_new_val(mod, fn, "unr_eb", pty, db, PIR_INVALID_ID, k);
                    PIR_VEC_PUSH(&fn->blocks.data[db].params, new_p);
                    if (old_p < orig_nvals) vmap[old_p] = new_p;
                }
            }

            /* Pass 1: pre-allocate result values for all non-header loop blocks. */
            for (uint32_t m = 1u; m < kblks; ++m) {
                PirBlockId ob = orig_bids[m];
                PirBlockId db = clone_bids[t * kblks + m];
                uint32_t limit = (m == latch_idx) ? (orig_lens[m] - 1u) : orig_lens[m];
                for (uint32_t j = 0u; j < limit; ++j) {
                    const PirInst *orig = &fn->insts.data[fn->blocks.data[ob].insts.data[j]];
                    uint32_t rc = pir_inst_result_count(orig);
                    for (uint32_t r = 0u; r < rc; ++r) {
                        PirValueId old_rv = pir_inst_result(orig, r);
                        if (old_rv != PIR_INVALID_ID && old_rv < orig_nvals) {
                            vmap[old_rv] = pir_fn_new_val(mod, fn, "unr_e",
                                                          fn->values.data[old_rv].type,
                                                          db, PIR_INVALID_ID, r);
                        }
                    }
                }
            }

            /* Pass 2: clone instructions & terminators (early exits keep outside targets). */
            PirBlockId *iter_bmap = (PirBlockId *)malloc(orig_nblks * sizeof(PirBlockId));
            if (!iter_bmap) abort();
            for (uint32_t bi = 0u; bi < orig_nblks; ++bi) iter_bmap[bi] = PIR_INVALID_ID;
            for (uint32_t m = 0u; m < kblks; ++m) iter_bmap[orig_bids[m]] = clone_bids[t * kblks + m];

            for (uint32_t m = 1u; m < kblks; ++m) {
                PirBlockId ob = orig_bids[m];
                PirBlockId db = clone_bids[t * kblks + m];
                uint32_t limit = (m == latch_idx) ? (orig_lens[m] - 1u) : orig_lens[m];
                for (uint32_t j = 0u; j < limit; ++j) {
                    PirInst orig = fn->insts.data[fn->blocks.data[ob].insts.data[j]];
                    PirInst ni = pir_clone_inst_remapped(mod, fn, db, &orig,
                                                         vmap, orig_nvals,
                                                         iter_bmap, orig_nblks, NULL);
                    pir_fn_append_inst(fn, &fn->blocks.data[db].insts, ni);
                }
                if (m == latch_idx) {
                    PirInst lj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), hline, hloc);
                    if (t + 1u < max_trips) {
                        lj.targets[0].target    = clone_bids[(t + 1u) * kblks + 0u];
                        lj.targets[0].arg_count = 0u;
                        lj.targets[0].args      = NULL;
                    } else {
                        /* On the final latch backedge, the counted header exit is guaranteed taken:
                         * bind final header params to next_args and jump directly to hdr_exit! */
                        PirOperand next_args[MAX_EE_PARAMS];
                        for (uint32_t k = 0u; k < nparams; ++k) {
                            next_args[k] = unroll_remap_op(back_args[k], vmap, orig_nvals);
                        }
                        lj.targets[0].target    = hdr_exit;
                        lj.targets[0].arg_count = hexit_argc;
                        if (hexit_argc > 0u) {
                            lj.targets[0].args = pir_alloc_ops(mod, hexit_argc);
                            for (uint32_t k = 0u; k < hexit_argc; ++k) {
                                PirOperand ea = hexit_args[k];
                                if (ea.kind == PIR_OPER_VAL) {
                                    bool matched_hp = false;
                                    for (uint32_t p = 0u; p < nparams; ++p) {
                                        if (h_params[p] == ea.u.val) {
                                            ea = next_args[p];
                                            matched_hp = true;
                                            break;
                                        }
                                    }
                                    if (!matched_hp) {
                                        ea = unroll_remap_op(ea, vmap, orig_nvals);
                                    }
                                }
                                lj.targets[0].args[k] = ea;
                            }
                        }
                    }
                    pir_fn_append_inst(fn, &fn->blocks.data[db].insts, lj);
                }
            }
            free(iter_bmap);

            if (t + 1u < max_trips) {
                for (uint32_t k = 0u; k < nparams; ++k) {
                    cur_args[k] = unroll_remap_op(back_args[k], vmap, orig_nvals);
                }
            }
        }

        free(vmap);
        free(clone_bids);
        free(hexit_args);
        unrolled = true;
        break;
    }

    return unrolled;
}

/* Unroll bottom-tested (rotated) bounded early-exit loops (e.g. rotated insertion-sort
 * `while (j >= 0 && a[j] > v)` after 2-exit loop rotation):
 *   hdr(iv...): <early-exit check>; br ..., exit, body
 *   latch:      ...; next_iv = iv +/- 1; c = cmp(next_iv, lim); br c, hdr(next_iv...), exit
 * Unrolling exposes constant array indices for SROA/mem2reg (e.g. median5 on RV64/ARM64/M4F). */
static bool try_unroll_rotated_early_exit_loop(PirModule *mod, PirFunction *fn,
                                               const PirCfg *cfg,
                                               const PirLoopInfo *li,
                                               uint32_t max_ee_trips,
                                               uint32_t max_ee_insts,
                                               uint32_t compact_ee_trips) {
    enum {
        MAX_EE_BLOCKS = 6u,
        MAX_EE_PARAMS = 16u
    };
    uint32_t sim_max_trips = (compact_ee_trips > max_ee_trips) ? compact_ee_trips : max_ee_trips;
    if (fn->blocks.len < 3u || sim_max_trips == 0u) return false;

    bool unrolled = false;
    uint32_t orig_nblks = fn->blocks.len;

    for (uint32_t lx = 0u; lx < li->loops.len; ++lx) {
        const PirLoop *lp = &li->loops.data[lx];
        PirBlockId hdr = lp->header;
        uint32_t kblks = lp->blocks.len;
        if (hdr == 0u || hdr >= orig_nblks || !cfg->reachable[hdr]) continue;
        if (kblks < 2u || kblks > MAX_EE_BLOCKS) continue;
        if (!pir_loop_is_innermost(li, lx)) continue;

        const PirBlock *hblk = &fn->blocks.data[hdr];
        if (hblk->params.len == 0u || hblk->params.len > MAX_EE_PARAMS) continue;
        if (cfg->preds[hdr].len != 2u || hblk->insts.len == 0u) continue;

        PirBlockId p0 = cfg->preds[hdr].data[0];
        PirBlockId p1 = cfg->preds[hdr].data[1];
        PirBlockId pre_bid = PIR_INVALID_ID, latch_bid = PIR_INVALID_ID;
        if (p0 < orig_nblks && p1 < orig_nblks) {
            if (!lp->in_loop[p0] && lp->in_loop[p1]) { pre_bid = p0; latch_bid = p1; }
            else if (!lp->in_loop[p1] && lp->in_loop[p0]) { pre_bid = p1; latch_bid = p0; }
        }
        if (pre_bid == PIR_INVALID_ID || !cfg->reachable[pre_bid] || latch_bid == hdr) continue;

        const PirBlock *pblk = &fn->blocks.data[pre_bid];
        if (pblk->insts.len == 0u) continue;
        const PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
        uint32_t pre_ti = UINT32_MAX;
        if (pterm->op == PIR_OP_JMP && pterm->targets[0].target == hdr) {
            pre_ti = 0u;
        } else if (pterm->op == PIR_OP_BR) {
            if (pterm->targets[0].target == hdr && pterm->targets[1].target != hdr) pre_ti = 0u;
            else if (pterm->targets[1].target == hdr && pterm->targets[0].target != hdr) pre_ti = 1u;
        }
        if (pre_ti == UINT32_MAX || pterm->targets[pre_ti].arg_count != hblk->params.len) {
            continue;
        }

        const PirBlock *lblk = &fn->blocks.data[latch_bid];
        if (lblk->insts.len < 2u) continue;
        const PirInst *lterm = &fn->insts.data[lblk->insts.data[lblk->insts.len - 1u]];
        if (lterm->op != PIR_OP_BR || lterm->operands[0].kind != PIR_OPER_VAL) continue;
        uint32_t back_ti = UINT32_MAX;
        if (lterm->targets[0].target == hdr && lterm->targets[1].target < orig_nblks &&
            !lp->in_loop[lterm->targets[1].target]) {
            back_ti = 0u;
        } else if (lterm->targets[1].target == hdr && lterm->targets[0].target < orig_nblks &&
                   !lp->in_loop[lterm->targets[0].target]) {
            back_ti = 1u;
        } else {
            continue;
        }
        uint32_t exit_ti = 1u - back_ti;
        if (lterm->targets[back_ti].arg_count != hblk->params.len) continue;
        PirBlockId latch_exit = lterm->targets[exit_ti].target;

        PirValueId cval = lterm->operands[0].u.val;
        if (cval >= fn->values.len || fn->values.data[cval].def_block != latch_bid) continue;
        PirInstId cmp_iid = fn->values.data[cval].def_inst;
        if (cmp_iid == PIR_INVALID_ID) continue;
        const PirInst *cmp = &fn->insts.data[cmp_iid];
        if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U || cmp->operand_count != 2u ||
            cmp->ty.kind != PIR_TYPE_SCALAR) {
            continue;
        }
        uint32_t bits = pir_scalar_int_bits(cmp->ty);
        if (bits != 32u && bits != 64u) continue;

        PirOpcode cop = cmp->op;
        PirValueId next_iv = PIR_INVALID_ID;
        uint64_t lim_u = 0u;
        bool is_signed = (cop == PIR_OP_CMP_LT_S || cop == PIR_OP_CMP_LE_S ||
                          cop == PIR_OP_CMP_GT_S || cop == PIR_OP_CMP_GE_S);
        if (cmp->operands[0].kind == PIR_OPER_VAL &&
            pir_op_const_int(fn, cmp->operands[1], &lim_u)) {
            next_iv = cmp->operands[0].u.val;
        } else if (cmp->operands[1].kind == PIR_OPER_VAL &&
                   pir_op_const_int(fn, cmp->operands[0], &lim_u)) {
            next_iv = cmp->operands[1].u.val;
            if      (cop == PIR_OP_CMP_LT_S) cop = PIR_OP_CMP_GT_S;
            else if (cop == PIR_OP_CMP_LE_S) cop = PIR_OP_CMP_GE_S;
            else if (cop == PIR_OP_CMP_GT_S) cop = PIR_OP_CMP_LT_S;
            else if (cop == PIR_OP_CMP_GE_S) cop = PIR_OP_CMP_LE_S;
            else if (cop == PIR_OP_CMP_LT_U) cop = PIR_OP_CMP_GT_U;
            else if (cop == PIR_OP_CMP_LE_U) cop = PIR_OP_CMP_GE_U;
            else if (cop == PIR_OP_CMP_GT_U) cop = PIR_OP_CMP_LT_U;
            else if (cop == PIR_OP_CMP_GE_U) cop = PIR_OP_CMP_LE_U;
        } else {
            continue;
        }

        uint32_t iv_idx = UINT32_MAX;
        for (uint32_t k = 0u; k < hblk->params.len; ++k) {
            PirOperand ba = lterm->targets[back_ti].args[k];
            if (ba.kind == PIR_OPER_VAL && ba.u.val == next_iv) {
                iv_idx = k;
                break;
            }
        }
        if (iv_idx == UINT32_MAX) continue;
        PirValueId iv_val = hblk->params.data[iv_idx];

        uint64_t init_u = 0u;
        if (!pir_op_const_int(fn, pterm->targets[pre_ti].args[iv_idx], &init_u)) continue;

        /* Verify next_iv = add/sub(iv_val, +/-1). */
        int64_t step = 0;
        PirInstId sid = (next_iv < fn->values.len) ? fn->values.data[next_iv].def_inst : PIR_INVALID_ID;
        if (sid != PIR_INVALID_ID) {
            const PirInst *si = &fn->insts.data[sid];
            if ((si->op == PIR_OP_ADD || si->op == PIR_OP_SUB) && si->operand_count == 2u &&
                (si->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                int64_t sc = 0;
                if (si->operands[0].kind == PIR_OPER_VAL && si->operands[0].u.val == iv_val &&
                    pir_op_const_i64(fn, si->operands[1], &sc)) {
                    step = (si->op == PIR_OP_SUB) ? -sc : sc;
                } else if (si->op == PIR_OP_ADD && si->operands[1].kind == PIR_OPER_VAL &&
                           si->operands[1].u.val == iv_val &&
                           pir_op_const_i64(fn, si->operands[0], &sc)) {
                    step = sc;
                }
            }
        }
        if (step != 1 && step != -1) continue;

        /* Simulate exact max trip count (1..sim_max_trips) for bottom-tested loop. */
        uint64_t mask = pir_mask_bits(bits);
        uint64_t cur_u = init_u & mask;
        lim_u &= mask;
        int64_t lim_s = pir_sext_bits(lim_u, bits);
        uint32_t max_trips = 0u;
        bool bounded = false;
        for (uint32_t t = 0u; t < sim_max_trips; ++t) {
            if (is_signed) {
                int64_t cur_s = pir_sext_bits(cur_u, bits);
                int64_t smin = (bits == 64u) ? INT64_MIN : -(int64_t)(UINT64_C(1) << (bits - 1u));
                int64_t smax = (bits == 64u) ? INT64_MAX :  (int64_t)((UINT64_C(1) << (bits - 1u)) - 1u);
                if ((step > 0 && cur_s == smax) || (step < 0 && cur_s == smin)) break;
            }
            cur_u = (cur_u + (uint64_t)step) & mask;
            int64_t next_s = pir_sext_bits(cur_u, bits);
            bool cmp_true = false;
            if      (cop == PIR_OP_CMP_EQ)   cmp_true = (cur_u == lim_u);
            else if (cop == PIR_OP_CMP_NE)   cmp_true = (cur_u != lim_u);
            else if (cop == PIR_OP_CMP_LT_S) cmp_true = (next_s <  lim_s);
            else if (cop == PIR_OP_CMP_LE_S) cmp_true = (next_s <= lim_s);
            else if (cop == PIR_OP_CMP_GT_S) cmp_true = (next_s >  lim_s);
            else if (cop == PIR_OP_CMP_GE_S) cmp_true = (next_s >= lim_s);
            else if (cop == PIR_OP_CMP_LT_U) cmp_true = (cur_u <  lim_u);
            else if (cop == PIR_OP_CMP_LE_U) cmp_true = (cur_u <= lim_u);
            else if (cop == PIR_OP_CMP_GT_U) cmp_true = (cur_u >  lim_u);
            else if (cop == PIR_OP_CMP_GE_U) cmp_true = (cur_u >= lim_u);
            bool take_back = (back_ti == 0u) ? cmp_true : !cmp_true;
            if (!take_back) {
                max_trips = t + 1u;
                bounded = true;
                break;
            }
        }
        if (!bounded || max_trips == 0u || max_trips > sim_max_trips) continue;

        /* Validate loop body: single-entry, single-backedge, no unsafe ops, no bare live-outs. */
        bool ok = true;
        bool has_vec = false;
        uint32_t total_insts = 0u;
        for (uint32_t m = 0u; m < kblks && ok; ++m) {
            PirBlockId b = lp->blocks.data[m];
            const PirBlock *blk = &fn->blocks.data[b];
            if (blk->insts.len == 0u) { ok = false; break; }
            if (b != hdr) {
                for (uint32_t pi = 0u; pi < cfg->preds[b].len; ++pi) {
                    PirBlockId pb = cfg->preds[b].data[pi];
                    if (pb < orig_nblks && cfg->reachable[pb] && !lp->in_loop[pb]) {
                        ok = false; break;
                    }
                }
                if (!ok) break;
            }
            const PirInst *bt = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            if (bt->op != PIR_OP_JMP && bt->op != PIR_OP_BR) { ok = false; break; }
            if (b != latch_bid) {
                uint32_t nt = pir_inst_target_count(bt);
                for (uint32_t ti = 0u; ti < nt; ++ti) {
                    PirBlockId tg = pir_inst_target_const(bt, ti)->target;
                    if (tg >= orig_nblks || tg == hdr) { ok = false; break; }
                }
                if (!ok) break;
            }
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (!pir_inst_is_dbg(ins)) total_insts++;
                if (ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_ALLOCA_DYN ||
                    ins->op == PIR_OP_STACKSAVE || ins->op == PIR_OP_STACKRESTORE ||
                    ins->op == PIR_OP_VA_START || ins->op == PIR_OP_DBG_DECLARE ||
                    ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT ||
                    ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT ||
                    ins->op == PIR_OP_RESUME ||
                    pir_call_is_returns_twice(mod, ins)) {
                    ok = false; break;
                }
                if (unroll_inst_is_vec(fn, ins)) {
                    has_vec = true;
                }
            }
        }
        if (!ok || (has_vec && (max_trips > 4u || max_trips * total_insts > 48u)) ||
            loop_vals_used_outside(fn, lp->in_loop)) {
            continue;
        }
        if (max_trips > max_ee_trips) {
            uint32_t body_insts = (total_insts > 2u) ? (total_insts - 2u) : 0u;
            if (body_insts > 14u || max_trips * total_insts > 128u ||
                !ee_loop_is_single_ret_early_exit(fn, lp, latch_bid, latch_exit)) {
                continue;
            }
        } else if (max_trips * total_insts > max_ee_insts) {
            continue;
        }

        /* Snapshot loop metadata before mutating fn->blocks / fn->insts. */
        PirBlockId orig_bids[MAX_EE_BLOCKS];
        uint32_t   orig_lens[MAX_EE_BLOCKS];
        uint32_t   latch_idx = 0u;
        orig_bids[0] = hdr;
        uint32_t fill = 1u;
        for (uint32_t m = 0u; m < kblks; ++m) {
            if (lp->blocks.data[m] != hdr) orig_bids[fill++] = lp->blocks.data[m];
        }
        for (uint32_t m = 0u; m < kblks; ++m) {
            orig_lens[m] = fn->blocks.data[orig_bids[m]].insts.len;
            if (orig_bids[m] == latch_bid) latch_idx = m;
        }

        uint32_t nparams    = hblk->params.len;
        uint32_t orig_nvals = fn->values.len;
        PirValueId h_params[MAX_EE_PARAMS];
        PirType    h_ptypes[MAX_EE_PARAMS];
        PirOperand cur_args[MAX_EE_PARAMS];
        PirOperand back_args[MAX_EE_PARAMS];
        for (uint32_t k = 0u; k < nparams; ++k) {
            h_params[k]  = hblk->params.data[k];
            h_ptypes[k]  = fn->values.data[h_params[k]].type;
            cur_args[k]  = pterm->targets[pre_ti].args[k];
            back_args[k] = lterm->targets[back_ti].args[k];
        }
        uint32_t lexit_argc = lterm->targets[exit_ti].arg_count;
        PirOperand *lexit_args = lexit_argc > 0u
            ? (PirOperand *)malloc(lexit_argc * sizeof(PirOperand)) : NULL;
        if (lexit_argc > 0u && !lexit_args) abort();
        for (uint32_t k = 0u; k < lexit_argc; ++k) {
            lexit_args[k] = lterm->targets[exit_ti].args[k];
        }
        uint32_t lline = lterm->src_line;
        uint32_t lloc  = lterm->loc_idx;

        PirBlockId *clone_bids = (PirBlockId *)malloc((size_t)max_trips * kblks * sizeof(PirBlockId));
        PirValueId *vmap       = (PirValueId *)malloc((orig_nvals > 0u ? orig_nvals : 1u) * sizeof(PirValueId));
        if (!clone_bids || !vmap) abort();
        for (uint32_t t = 0u; t < max_trips; ++t) {
            for (uint32_t m = 0u; m < kblks; ++m) {
                clone_bids[t * kblks + m] = pir_fn_new_block(mod, fn, "unr_r",
                                                             fn->blocks.data[orig_bids[m]].src_line);
            }
        }

        PirInstId pterm_id = fn->blocks.data[pre_bid].insts.data[fn->blocks.data[pre_bid].insts.len - 1u];
        fn->insts.data[pterm_id].targets[pre_ti].target    = clone_bids[0];
        fn->insts.data[pterm_id].targets[pre_ti].arg_count = 0u;
        fn->insts.data[pterm_id].targets[pre_ti].args      = NULL;

        for (uint32_t t = 0u; t < max_trips; ++t) {
            for (uint32_t v = 0u; v < orig_nvals; ++v) vmap[v] = PIR_INVALID_ID;

            PirBlockId dst_hdr = clone_bids[t * kblks + 0u];
            for (uint32_t k = 0u; k < nparams; ++k) {
                if (cur_args[k].kind == PIR_OPER_VAL) {
                    vmap[h_params[k]] = cur_args[k].u.val;
                } else {
                    vmap[h_params[k]] = pir_emit_materialize_op(
                        mod, fn, dst_hdr, &fn->blocks.data[dst_hdr].insts,
                        PIR_INVALID_ID, "unr_rp", h_ptypes[k], cur_args[k], lline, lloc);
                }
            }

            /* Clone non-header block params. */
            for (uint32_t m = 1u; m < kblks; ++m) {
                PirBlockId ob = orig_bids[m];
                PirBlockId db = clone_bids[t * kblks + m];
                uint32_t np = fn->blocks.data[ob].params.len;
                for (uint32_t k = 0u; k < np; ++k) {
                    PirValueId old_p = fn->blocks.data[ob].params.data[k];
                    PirType pty = fn->values.data[old_p].type;
                    PirValueId new_p = pir_fn_new_val(mod, fn, "unr_rb", pty, db, PIR_INVALID_ID, k);
                    PIR_VEC_PUSH(&fn->blocks.data[db].params, new_p);
                    if (old_p < orig_nvals) vmap[old_p] = new_p;
                }
            }

            /* Pass 1: pre-allocate result values for all loop blocks. */
            for (uint32_t m = 0u; m < kblks; ++m) {
                PirBlockId ob = orig_bids[m];
                PirBlockId db = clone_bids[t * kblks + m];
                uint32_t limit = (m == latch_idx) ? (orig_lens[m] - 1u) : orig_lens[m];
                for (uint32_t j = 0u; j < limit; ++j) {
                    const PirInst *orig = &fn->insts.data[fn->blocks.data[ob].insts.data[j]];
                    uint32_t rc = pir_inst_result_count(orig);
                    for (uint32_t r = 0u; r < rc; ++r) {
                        PirValueId old_rv = pir_inst_result(orig, r);
                        if (old_rv != PIR_INVALID_ID && old_rv < orig_nvals) {
                            vmap[old_rv] = pir_fn_new_val(mod, fn, "unr_r",
                                                          fn->values.data[old_rv].type,
                                                          db, PIR_INVALID_ID, r);
                        }
                    }
                }
            }

            /* Pass 2: clone instructions & terminators (early exits keep outside targets). */
            PirBlockId *iter_bmap = (PirBlockId *)malloc(orig_nblks * sizeof(PirBlockId));
            if (!iter_bmap) abort();
            for (uint32_t bi = 0u; bi < orig_nblks; ++bi) iter_bmap[bi] = PIR_INVALID_ID;
            for (uint32_t m = 0u; m < kblks; ++m) iter_bmap[orig_bids[m]] = clone_bids[t * kblks + m];

            for (uint32_t m = 0u; m < kblks; ++m) {
                PirBlockId ob = orig_bids[m];
                PirBlockId db = clone_bids[t * kblks + m];
                uint32_t limit = (m == latch_idx) ? (orig_lens[m] - 1u) : orig_lens[m];
                for (uint32_t j = 0u; j < limit; ++j) {
                    PirInst orig = fn->insts.data[fn->blocks.data[ob].insts.data[j]];
                    PirInst ni = pir_clone_inst_remapped(mod, fn, db, &orig,
                                                         vmap, orig_nvals,
                                                         iter_bmap, orig_nblks, NULL);
                    pir_fn_append_inst(fn, &fn->blocks.data[db].insts, ni);
                }
                if (m == latch_idx) {
                    PirInst lj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), lline, lloc);
                    if (t + 1u < max_trips) {
                        lj.targets[0].target    = clone_bids[(t + 1u) * kblks + 0u];
                        lj.targets[0].arg_count = 0u;
                        lj.targets[0].args      = NULL;
                    } else {
                        lj.targets[0].target    = latch_exit;
                        lj.targets[0].arg_count = lexit_argc;
                        if (lexit_argc > 0u) {
                            lj.targets[0].args = pir_alloc_ops(mod, lexit_argc);
                            for (uint32_t k = 0u; k < lexit_argc; ++k) {
                                lj.targets[0].args[k] = unroll_remap_op(lexit_args[k], vmap, orig_nvals);
                            }
                        }
                    }
                    pir_fn_append_inst(fn, &fn->blocks.data[db].insts, lj);
                }
            }
            free(iter_bmap);

            if (t + 1u < max_trips) {
                for (uint32_t k = 0u; k < nparams; ++k) {
                    cur_args[k] = unroll_remap_op(back_args[k], vmap, orig_nvals);
                }
            }
        }

        free(vmap);
        free(clone_bids);
        free(lexit_args);
        unrolled = true;
        break;
    }

    return unrolled;
}

bool pir_opt_loop_unroll_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target,
                            uint32_t max_trips, uint32_t max_insts, bool allow_multiblock) {
    if (fn->blocks.len < 2u) return false;
    bool narrow_16 = (target && target->caps.max_int_bits > 0u && target->caps.max_int_bits <= 16u);
    if (narrow_16) {
        if (!allow_multiblock) return false;
        if (max_trips > 4u) max_trips = 4u;
        if (max_insts > 128u) max_insts = 128u;
    }
    /* Tiered multi-block unroll budget by register-file capacity (alloc_gpr & ptr_bytes):
     *   - wide-register targets: <=12 trips, <=640 insts
     *   - 32-bit mid-register targets (>=8 alloc GPRs: Thumb-2, ARM32, Thumb-1, Xtensa):
     *     <=8 trips, <=360 insts (unrolls 4-byte AES / 7-8 trip GF(2^8) RS loops cleanly)
     *   - 16-bit / tiny-register targets (<8 alloc GPRs: AVR, MSP430, i386, m68k, 8086):
     *     <=4 trips, <=192 insts (prevents code bloat and spill thrashing) */
    bool wide_regs = pir_target_is_wide_regs(target) ||
                     (target != NULL && target->caps.alloc_fpr >= 20u);
    bool mid_regs  = (!narrow_16 && (!target || target->caps.alloc_gpr >= 8u));
    uint32_t max_mb_trips = wide_regs ? 18u : (mid_regs ? 12u : 4u);
    uint32_t max_mb_insts = wide_regs ? 640u : (mid_regs ? 360u : 192u);
    uint32_t max_small_mb_blocks = (!narrow_16 &&
                                    (!target || target->caps.alloc_gpr == 0u ||
                                     target->caps.alloc_gpr >= 10u))
                                 ? 14u : 8u;
    uint32_t max_small_mb_insts  = wide_regs ? 768u : max_mb_insts;
    uint32_t max_ee_trips = wide_regs ? 6u : (mid_regs ? 5u : 4u);
    uint32_t max_ee_insts = wide_regs ? 180u : (mid_regs ? 140u : 96u);
    /* At -O3 (allow_multiblock && max_trips >= 16), permit 8-trip unrolling of compact
     * cold-single-return early-exit loops (e.g. 8-bit bit-reader/writer loops). */
    uint32_t compact_ee_trips = (allow_multiblock && !narrow_16 && max_trips >= 16u)
                                ? 8u : max_ee_trips;
    bool any = false;
    for (uint32_t iter = 0u; iter < 32u; ++iter) {
        PirCfg cfg;
        pir_cfg_build(&cfg, fn);
        if (!pir_cfg_has_backedge(&cfg)) {
            pir_cfg_destroy(&cfg);
            break;
        }
        bool changed = try_unroll_one_loop(mod, fn, target, &cfg, max_trips, max_insts,
                                           allow_multiblock);
        if (!changed && allow_multiblock && fn->blocks.len >= 3u) {
            PirDom dom;
            PirLoopInfo li;
            pir_dom_build(&dom, &cfg);
            pir_loops_build(&li, &cfg, &dom);
            if (li.loops.len > 0u) {
                changed = try_unroll_one_multiblock_loop(mod, fn, &cfg, &dom, &li,
                                                         max_mb_trips, max_mb_insts,
                                                         max_small_mb_blocks,
                                                         max_small_mb_insts);
                if (!changed) {
                    changed = try_unroll_bounded_early_exit_loop(mod, fn, &cfg, &dom, &li,
                                                                 max_ee_trips, max_ee_insts,
                                                                 compact_ee_trips);
                }
                if (!changed) {
                    changed = try_unroll_rotated_early_exit_loop(mod, fn, &cfg, &li,
                                                                 max_ee_trips, max_ee_insts,
                                                                 compact_ee_trips);
                }
            }
            pir_loops_destroy(&li);
            pir_dom_destroy(&dom);
        }
        pir_cfg_destroy(&cfg);
        if (!changed) break;
        any = true;
    }
    if (any) {
        pir_fn_sanitize_dbg_refs(fn);
    }
    return any;
}

/* =========================================================================
 * Partial Loop Unrolling (-O3)
 * =========================================================================
 * Unrolls rotated innermost single-block counted self-loops by 4x (or 2x)
 * with a preheader overflow-free distance guard and a scalar epilogue using
 * the original loop block. Keeps -O2 code size unchanged and exposes ILP,
 * immediate-offset folding, and SLP opportunities across all targets.
 */

static bool unroll_op_is_loop_inv(const PirFunction *fn, PirBlockId b, PirOperand op) {
    if (op.kind == PIR_OPER_IMM_INT || op.kind == PIR_OPER_IMM_FLOAT ||
        op.kind == PIR_OPER_SYM) {
        return true;
    }
    if (op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        return fn->values.data[op.u.val].def_block != b;
    }
    return false;
}

static bool pu_op_depends_on_loop_hdr_param(const PirFunction *fn, const PirLoop *olp,
                                            PirOperand op, uint32_t depth) {
    if (depth > 4u || op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    PirValueId v = op.u.val;
    PirBlockId db = fn->values.data[v].def_block;
    if (db >= olp->num_blocks || !olp->in_loop[db]) return false;
    PirInstId did = fn->values.data[v].def_inst;
    if (did == PIR_INVALID_ID) {
        return db == olp->header;
    }
    const PirInst *ins = &fn->insts.data[did];
    /* Only treat pure arithmetic/casts on an outer header param as triangular bounds;
     * memory loads (e.g. record lengths `rlen = p[4]`) are independent of the outer IV. */
    bool arith_ok = (ins->op == PIR_OP_COPY   || ins->op == PIR_OP_ADD   ||
                     ins->op == PIR_OP_SUB    || ins->op == PIR_OP_MUL   ||
                     ins->op == PIR_OP_NEG    || ins->op == PIR_OP_SHL   ||
                     ins->op == PIR_OP_SHR    || ins->op == PIR_OP_SAR   ||
                     ins->op == PIR_OP_AND    || ins->op == PIR_OP_OR    ||
                     ins->op == PIR_OP_XOR    || ins->op == PIR_OP_TRUNC ||
                     ins->op == PIR_OP_ZEXT   || ins->op == PIR_OP_SEXT  ||
                     ins->op == PIR_OP_SELECT);
    if (!arith_ok) return false;
    for (uint32_t k = 0u; k < ins->operand_count; ++k) {
        if (pu_op_depends_on_loop_hdr_param(fn, olp, ins->operands[k], depth + 1u)) {
            return true;
        }
    }
    return false;
}

static bool scfg_label_starts_with(const char *lbl, const char *pfx) {
    if (!lbl) return false;
    size_t n = strlen(pfx);
    return strncmp(lbl, pfx, n) == 0;
}

static bool scfg_block_has_ptrtoint(const PirFunction *fn, PirBlockId bid) {
    if (bid >= fn->blocks.len) return false;
    const PirBlock *blk = &fn->blocks.data[bid];
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        if (fn->insts.data[blk->insts.data[j]].op == PIR_OP_PTRTOINT) return true;
    }
    return false;
}

static bool scfg_edge_is_vec_tail(const PirFunction *fn, PirBlockId src, PirBlockId dst) {
    if (src >= fn->blocks.len) return false;
    const PirBlock *sblk = &fn->blocks.data[src];
    const char *lbl = sblk->label;
    if (!lbl || sblk->insts.len == 0u) return false;
    const PirInst *sterm = &fn->insts.data[sblk->insts.data[sblk->insts.len - 1u]];
    if (scfg_label_starts_with(lbl, "vtail_") ||
        scfg_label_starts_with(lbl, "rv_exit_") ||
        scfg_label_starts_with(lbl, "sad_exit_") ||
        scfg_label_starts_with(lbl, "on_tail_")) {
        /* Vectorizer tail-check true-edge (or unconditional jmp) enters the scalar epilogue;
         * the false-edge is the no-tail exit to post-loop code. */
        if (sterm->op == PIR_OP_JMP) return sterm->targets[0].target == dst;
        if (sterm->op == PIR_OP_BR)  return sterm->targets[0].target == dst;
        return false;
    }
    if (scfg_label_starts_with(lbl, "vhdr_")) {
        /* Direct vector-header exit into a non-rotated scalar epilogue passes loop params;
         * elided-tail exits to post-loop code pass 0 args. */
        return sterm->op == PIR_OP_BR &&
               sterm->targets[0].target == dst &&
               sterm->targets[0].arg_count > 0u;
    }
    return false;
}

static bool scfg_edge_is_valias_fallback(const PirFunction *fn, PirBlockId src, PirBlockId dst) {
    if (src >= fn->blocks.len) return false;
    const PirBlock *sblk = &fn->blocks.data[src];
    const char *lbl = sblk->label;
    if (!lbl || sblk->insts.len == 0u) return false;
    const PirInst *sterm = &fn->insts.data[sblk->insts.data[sblk->insts.len - 1u]];
    if (sterm->op != PIR_OP_BR || sterm->targets[1].target != dst) return false;
    if (scfg_label_starts_with(lbl, "valias_")) return true;
    /* SimplifyCFG can merge a folded-true vguard_ with its valias_ successor, preserving
     * the vguard_ label while keeping the runtime ptrtoint overlap check. */
    if ((scfg_label_starts_with(lbl, "vguard_") || scfg_label_starts_with(lbl, "rv_guard_")) &&
        scfg_block_has_ptrtoint(fn, src)) {
        return true;
    }
    return false;
}

static bool scfg_edge_is_vec_guard_only(const PirFunction *fn, PirBlockId src, PirBlockId dst) {
    if (src >= fn->blocks.len) return false;
    const PirBlock *sblk = &fn->blocks.data[src];
    const char *lbl = sblk->label;
    if (!lbl || sblk->insts.len == 0u) return false;
    const PirInst *sterm = &fn->insts.data[sblk->insts.data[sblk->insts.len - 1u]];
    if (sterm->op != PIR_OP_BR || sterm->targets[1].target != dst) return false;
    if (scfg_label_starts_with(lbl, "vguard_") ||
        scfg_label_starts_with(lbl, "rv_guard_") ||
        scfg_label_starts_with(lbl, "on_guard_")) {
        return !scfg_edge_is_valias_fallback(fn, src, dst);
    }
    return false;
}

static bool scfg_is_vec_tail_loop(const PirFunction *fn, const PirCfg *cfg,
                                  PirBlockId b, PirBlockId pre_bid) {
    const char *blbl = fn->blocks.data[b].label;
    if (scfg_label_starts_with(blbl, "vtail_") ||
        scfg_label_starts_with(blbl, "rv_exit_") ||
        scfg_label_starts_with(blbl, "sad_exit_") ||
        scfg_label_starts_with(blbl, "on_tail_") ||
        scfg_label_starts_with(blbl, "vec_ep")) {
        return true;
    }
    if (scfg_edge_is_vec_tail(fn, pre_bid, b)) return true;
    for (uint32_t i = 0u; i < cfg->preds[pre_bid].len; ++i) {
        PirBlockId p = cfg->preds[pre_bid].data[i];
        if (p == b) continue;
        if (scfg_edge_is_vec_tail(fn, p, pre_bid)) return true;
        if (p < cfg->num_blocks && cfg->preds[p].len == 1u) {
            PirBlockId gp = cfg->preds[p].data[0];
            if (gp != b && scfg_edge_is_vec_tail(fn, gp, p)) return true;
        }
    }
    return false;
}

static bool scfg_is_valias_fallback_loop(const PirFunction *fn, const PirCfg *cfg,
                                         PirBlockId b, PirBlockId pre_bid) {
    if (scfg_edge_is_valias_fallback(fn, pre_bid, b)) return true;
    for (uint32_t i = 0u; i < cfg->preds[pre_bid].len; ++i) {
        PirBlockId p = cfg->preds[pre_bid].data[i];
        if (p == b) continue;
        if (scfg_edge_is_valias_fallback(fn, p, pre_bid)) return true;
        if (p < cfg->num_blocks && cfg->preds[p].len == 1u) {
            PirBlockId gp = cfg->preds[p].data[0];
            if (gp != b && scfg_edge_is_valias_fallback(fn, gp, p)) return true;
        }
    }
    return false;
}

static bool scfg_is_vec_guard_fallback_loop(const PirFunction *fn, const PirCfg *cfg,
                                            PirBlockId b, PirBlockId pre_bid) {
    if (scfg_edge_is_vec_guard_only(fn, pre_bid, b)) return true;
    for (uint32_t i = 0u; i < cfg->preds[pre_bid].len; ++i) {
        PirBlockId p = cfg->preds[pre_bid].data[i];
        if (p == b) continue;
        if (scfg_edge_is_vec_guard_only(fn, p, pre_bid)) return true;
        if (p < cfg->num_blocks && cfg->preds[p].len == 1u) {
            PirBlockId gp = cfg->preds[p].data[0];
            if (gp != b && scfg_edge_is_vec_guard_only(fn, gp, p)) return true;
        }
    }
    return false;
}

static bool pu_val_has_serial_mul_dep(const PirFunction *fn, PirBlockId b,
                                      PirValueId cur, PirValueId target_acc,
                                      bool seen_mul, uint32_t depth) {
    if (depth > 8u || cur == PIR_INVALID_ID || cur >= fn->values.len) return false;
    if (cur == target_acc) return seen_mul;
    if (fn->values.data[cur].def_block != b) return false;
    PirInstId did = fn->values.data[cur].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &fn->insts.data[did];
    bool next_mul = seen_mul ||
                    d->op == PIR_OP_MUL ||
                    d->op == PIR_OP_DIV_S || d->op == PIR_OP_DIV_U ||
                    d->op == PIR_OP_REM_S || d->op == PIR_OP_REM_U;
    for (uint32_t k = 0u; k < d->operand_count; ++k) {
        if (d->operands[k].kind == PIR_OPER_VAL) {
            if (pu_val_has_serial_mul_dep(fn, b, d->operands[k].u.val, target_acc,
                                          next_mul, depth + 1u)) {
                return true;
            }
        }
    }
    return false;
}

static bool try_partial_unroll_block(PirModule *mod, PirFunction *fn, const PirCfg *cfg,
                                     const PirDom *dom, const PirLoopInfo *li,
                                     const PirTargetSpec *target, PirBlockId b) {
    enum { MAX_PU_PARAMS = 16u, MAX_PU_BODY = 96u };
    if (b == 0u || b >= fn->blocks.len || !cfg->reachable[b]) return false;
    const PirBlock *blk = &fn->blocks.data[b];
    if (blk->insts.len < 2u || blk->insts.len > MAX_PU_BODY) return false;
    if (blk->params.len == 0u || blk->params.len > MAX_PU_PARAMS) return false;
    if (cfg->preds[b].len != 2u) return false;

    PirInstId term_id = blk->insts.data[blk->insts.len - 1u];
    const PirInst *term = &fn->insts.data[term_id];
    if (term->op != PIR_OP_BR || term->operands[0].kind != PIR_OPER_VAL) return false;

    uint32_t back_ti = UINT32_MAX;
    if (term->targets[0].target == b && term->targets[1].target != b) back_ti = 0u;
    else if (term->targets[1].target == b && term->targets[0].target != b) back_ti = 1u;
    else return false;

    uint32_t exit_ti = 1u - back_ti;
    PirBlockId exit_bid = term->targets[exit_ti].target;
    if (exit_bid >= fn->blocks.len || exit_bid == b) return false;
    if (term->targets[back_ti].arg_count != blk->params.len) return false;

    PirBlockId pre_bid = (cfg->preds[b].data[0] == b)
                         ? cfg->preds[b].data[1]
                         : cfg->preds[b].data[0];
    if (pre_bid == b || pre_bid >= fn->blocks.len || !cfg->reachable[pre_bid]) return false;
    const PirBlock *pblk = &fn->blocks.data[pre_bid];
    if (pblk->insts.len == 0u) return false;
    const PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
    uint32_t pre_ti = UINT32_MAX;
    if (pterm->op == PIR_OP_JMP && pterm->targets[0].target == b) {
        pre_ti = 0u;
    } else if (pterm->op == PIR_OP_BR) {
        if (pterm->targets[0].target == b && pterm->targets[1].target != b) pre_ti = 0u;
        else if (pterm->targets[1].target == b && pterm->targets[0].target != b) pre_ti = 1u;
    }
    if (pre_ti == UINT32_MAX || pterm->targets[pre_ti].arg_count != blk->params.len) {
        return false;
    }
    /* Skip short post-vector remainder tails (< VF iters), while still allowing 2x
     * partial unrolling on full-trip `valias` alias-check fallbacks (e.g. floyd-warshall). */
    bool is_valias_fb    = scfg_is_valias_fallback_loop(fn, cfg, b, pre_bid);
    bool is_vec_tail     = scfg_is_vec_tail_loop(fn, cfg, b, pre_bid);
    bool is_vec_guard_fb = scfg_is_vec_guard_fallback_loop(fn, cfg, b, pre_bid);
    if (is_vec_tail && !is_valias_fb) {
        return false;
    }

    uint32_t body_len = blk->insts.len - 1u;
    uint32_t body_non_dbg = pir_block_non_dbg_count(fn, blk);
    if (body_non_dbg > 0u) body_non_dbg--;
    if (body_non_dbg == 0u || body_non_dbg > 64u) return false;

    /* Reject loops with calls, vectors, volatiles, atomics, or stack mutators,
     * and count memory operations to gate 4x unrolling on tight-register targets. */
    uint32_t pu_memops = 0u;
    for (uint32_t j = 0u; j < body_len; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (ins->ty.kind == PIR_TYPE_VECTOR) return false;
        if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) return false;
        if (ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_ALLOCA_DYN ||
            ins->op == PIR_OP_STACKSAVE || ins->op == PIR_OP_STACKRESTORE ||
            ins->op == PIR_OP_VA_START || ins->op == PIR_OP_DBG_DECLARE ||
            ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT ||
            ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT ||
            ins->op == PIR_OP_TAILCALL || ins->op == PIR_OP_TAILCALL_INDIRECT ||
            ins->op == PIR_OP_FENCE ||
            (ins->op >= PIR_OP_ATOMIC_LOAD && ins->op <= PIR_OP_ATOMIC_CMPXCHG)) {
            return false;
        }
        uint32_t rc = pir_inst_result_count(ins);
        for (uint32_t r = 0u; r < rc; ++r) {
            PirValueId rv = pir_inst_result(ins, r);
            if (rv < fn->values.len && fn->values.data[rv].type.kind == PIR_TYPE_VECTOR) {
                return false;
            }
        }
        if ((pir_inst_effects(mod, fn, ins) & (PIR_EFF_MAY_READ_MEM | PIR_EFF_MAY_WRITE_MEM)) != 0u) {
            pu_memops++;
        }
    }

    bool tight_regs = pir_target_is_tight_regs(target);
    bool tiny_tight_ok = (tight_regs &&
                          body_non_dbg <= 10u &&
                          blk->params.len <= 3u &&
                          pu_memops <= 2u &&
                          (!target || target->ptr_bytes >= 4u));
    uint32_t ufactor = ((!tight_regs && body_non_dbg <= 28u && blk->params.len <= 6u) ||
                        tiny_tight_ok) ? 4u : 2u;
    if (is_valias_fb && ufactor > 2u) ufactor = 2u;

    /* Allow live-out loop-carried back-edge values (e.g. scalar FP accumulators in atax)
     * by routing them through LCSSA block parameters on `exit_bid` (or a dedicated exit
     * merge block when `exit_bid` has multiple predecessors). Reject any other live-out def. */
    PirValueId lo_vals[MAX_PU_PARAMS];
    uint32_t   lo_pk[MAX_PU_PARAMS];
    uint32_t   n_lo = 0u;
    {
        uint32_t scan_nvals = fn->values.len;
        bool lo_ok = true;
        for (uint32_t ob = 0u; ob < fn->blocks.len && lo_ok; ++ob) {
            if (ob == b) continue;
            const PirBlock *oblk = &fn->blocks.data[ob];
            for (uint32_t j = 0u; j < oblk->insts.len && lo_ok; ++j) {
                const PirInst *ins = &fn->insts.data[oblk->insts.data[j]];
                if (pir_inst_is_dbg(ins)) continue;
                for (uint32_t k = 0u; k < ins->operand_count && lo_ok; ++k) {
                    if (ins->operands[k].kind != PIR_OPER_VAL) continue;
                    PirValueId uv = ins->operands[k].u.val;
                    if (uv >= scan_nvals || fn->values.data[uv].def_block != b) continue;
                    if (!cfg->reachable[ob] || !dom ||
                        !pir_dom_dominates(dom, b, exit_bid) ||
                        !pir_dom_dominates(dom, exit_bid, ob)) {
                        lo_ok = false;
                        break;
                    }
                    bool seen = false;
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        if (lo_vals[q] == uv) { seen = true; break; }
                    }
                    if (!seen) {
                        uint32_t match_pk = UINT32_MAX;
                        for (uint32_t pk = 0u; pk < blk->params.len; ++pk) {
                            PirOperand bop = term->targets[back_ti].args[pk];
                            if (bop.kind == PIR_OPER_VAL && bop.u.val == uv) {
                                match_pk = pk;
                                break;
                            }
                        }
                        if (match_pk == UINT32_MAX || n_lo >= MAX_PU_PARAMS) {
                            lo_ok = false;
                            break;
                        }
                        lo_vals[n_lo] = uv;
                        lo_pk[n_lo]   = match_pk;
                        n_lo++;
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt && lo_ok; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    for (uint32_t ai = 0u; ai < bt->arg_count && lo_ok; ++ai) {
                        if (bt->args[ai].kind != PIR_OPER_VAL) continue;
                        PirValueId uv = bt->args[ai].u.val;
                        if (uv >= scan_nvals || fn->values.data[uv].def_block != b) continue;
                        if (!cfg->reachable[ob] || !dom ||
                            !pir_dom_dominates(dom, b, exit_bid) ||
                            !pir_dom_dominates(dom, exit_bid, ob)) {
                            lo_ok = false;
                            break;
                        }
                        bool seen = false;
                        for (uint32_t q = 0u; q < n_lo; ++q) {
                            if (lo_vals[q] == uv) { seen = true; break; }
                        }
                        if (!seen) {
                            uint32_t match_pk = UINT32_MAX;
                            for (uint32_t pk = 0u; pk < blk->params.len; ++pk) {
                                PirOperand bop = term->targets[back_ti].args[pk];
                                if (bop.kind == PIR_OPER_VAL && bop.u.val == uv) {
                                    match_pk = pk;
                                    break;
                                }
                            }
                            if (match_pk == UINT32_MAX || n_lo >= MAX_PU_PARAMS) {
                                lo_ok = false;
                                break;
                            }
                            lo_vals[n_lo] = uv;
                            lo_pk[n_lo]   = match_pk;
                            n_lo++;
                        }
                    }
                }
            }
        }
        if (!lo_ok) return false;
    }

    /* Match ordered integer loop-exit comparison on a canonical IV update `iv_next`. */
    PirValueId cond_v = term->operands[0].u.val;
    if (cond_v >= fn->values.len || fn->values.data[cond_v].def_block != b) return false;
    PirInstId cmp_id = fn->values.data[cond_v].def_inst;
    if (cmp_id == PIR_INVALID_ID) return false;
    const PirInst *cmp = &fn->insts.data[cmp_id];
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U || cmp->operand_count != 2u) {
        return false;
    }
    PirType cmp_ty = cmp->ty;
    uint32_t cbits = pir_scalar_int_bits(cmp_ty);
    if (cbits != 32u && cbits != 64u) return false;

    uint32_t iv_pk = UINT32_MAX;
    PirInstId iv_step_id = PIR_INVALID_ID;
    PirOpcode cont_op = PIR_OP_UNREACHABLE;
    PirOperand limit_op;
    PirOperand step_op;
    uint64_t step_const = 0u;
    bool step_is_const = false;
    bool is_down = false;
    bool is_signed = false;
    memset(&limit_op, 0, sizeof(limit_op));
    memset(&step_op, 0, sizeof(step_op));

    for (uint32_t pk = 0u; pk < blk->params.len; ++pk) {
        PirValueId iv = blk->params.data[pk];
        if (!pir_type_eq(fn->values.data[iv].type, cmp_ty)) continue;
        PirOperand back_op = term->targets[back_ti].args[pk];
        if (back_op.kind != PIR_OPER_VAL || back_op.u.val >= fn->values.len ||
            fn->values.data[back_op.u.val].def_block != b) {
            continue;
        }
        PirValueId iv_next = back_op.u.val;

        /* Orientation: place iv_next on LHS of loop-continue predicate. */
        PirOpcode cop = cmp->op;
        PirOperand lop;
        if (cmp->operands[0].kind == PIR_OPER_VAL && cmp->operands[0].u.val == iv_next &&
            unroll_op_is_loop_inv(fn, b, cmp->operands[1])) {
            lop = cmp->operands[1];
        } else if (cmp->operands[1].kind == PIR_OPER_VAL && cmp->operands[1].u.val == iv_next &&
                   unroll_op_is_loop_inv(fn, b, cmp->operands[0])) {
            if (!pir_cmp_swap(cop, &cop)) continue;
            lop = cmp->operands[0];
        } else {
            continue;
        }
        if (back_ti == 1u && !pir_cmp_invert(cop, &cop)) continue;

        bool cand_down = false;
        bool cand_signed = false;
        bool require_unit_step = false;
        if (cop == PIR_OP_CMP_LT_S || cop == PIR_OP_CMP_LE_S) {
            cand_down = false; cand_signed = true;
        } else if (cop == PIR_OP_CMP_LT_U || cop == PIR_OP_CMP_LE_U) {
            cand_down = false; cand_signed = false;
        } else if (cop == PIR_OP_CMP_GT_S || cop == PIR_OP_CMP_GE_S) {
            cand_down = true; cand_signed = true;
        } else if (cop == PIR_OP_CMP_GT_U || cop == PIR_OP_CMP_GE_U) {
            cand_down = true; cand_signed = false;
        } else if (cop == PIR_OP_CMP_NE) {
            uint64_t lim_z = 1u;
            if (pir_op_const_int(fn, lop, &lim_z) && (lim_z & pir_mask_bits(cbits)) == 0u) {
                /* Countdown `while (--iv != 0)` is identical to `while (--iv >u 0)` for step 1. */
                cop = PIR_OP_CMP_GT_U;
                cand_down = true;
                cand_signed = false;
                require_unit_step = true;
            } else {
                continue;
            }
        } else {
            continue;
        }

        PirInstId st_id = fn->values.data[iv_next].def_inst;
        if (st_id == PIR_INVALID_ID) continue;
        const PirInst *st = &fn->insts.data[st_id];
        if ((st->op != PIR_OP_ADD && st->op != PIR_OP_SUB) || st->operand_count != 2u ||
            !pir_type_eq(st->ty, cmp_ty) ||
            (st->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
            continue;
        }

        PirOperand sop;
        memset(&sop, 0, sizeof(sop));
        bool matched_step = false;
        bool neg_const = false;
        if (st->op == PIR_OP_ADD) {
            if (st->operands[0].kind == PIR_OPER_VAL && st->operands[0].u.val == iv &&
                unroll_op_is_loop_inv(fn, b, st->operands[1])) {
                sop = st->operands[1];
                matched_step = true;
            } else if (st->operands[1].kind == PIR_OPER_VAL && st->operands[1].u.val == iv &&
                       unroll_op_is_loop_inv(fn, b, st->operands[0])) {
                sop = st->operands[0];
                matched_step = true;
            }
            if (matched_step && cand_down) neg_const = true;
        } else if (st->op == PIR_OP_SUB && cand_down) {
            if (st->operands[0].kind == PIR_OPER_VAL && st->operands[0].u.val == iv &&
                unroll_op_is_loop_inv(fn, b, st->operands[1])) {
                sop = st->operands[1];
                matched_step = true;
            }
        }
        if (!matched_step) continue;

        uint64_t mask = pir_mask_bits(cbits);
        uint64_t sc = 0u;
        if (pir_op_const_int(fn, sop, &sc)) {
            sc &= mask;
            if (neg_const) sc = ((uint64_t)0u - sc) & mask;
            if (sc < 1u || sc > 16u) continue;
            if (require_unit_step && sc != 1u) continue;
            step_const = sc;
            step_is_const = true;
            step_op = pir_op_imm_i(sc, false, cmp_ty);
        } else {
            if (neg_const || require_unit_step) continue;
            if (sop.kind != PIR_OPER_VAL || sop.u.val >= fn->values.len ||
                !pir_type_eq(fn->values.data[sop.u.val].type, cmp_ty)) {
                continue;
            }
            step_is_const = false;
            step_op = sop;
        }

        if (lop.kind == PIR_OPER_IMM_INT) lop.type = cmp_ty;
        iv_pk      = pk;
        iv_step_id = st_id;
        cont_op    = cop;
        limit_op   = lop;
        is_down    = cand_down;
        is_signed  = cand_signed;
        break;
    }
    if (iv_pk == UINT32_MAX) return false;
    {
        PirOperand iv0_chk0 = pterm->targets[pre_ti].args[iv_pk];
        if ((iv0_chk0.kind != PIR_OPER_VAL && iv0_chk0.kind != PIR_OPER_IMM_INT) ||
            (limit_op.kind != PIR_OPER_VAL && limit_op.kind != PIR_OPER_IMM_INT)) {
            return false;
        }
    }

    /* Detect triangular nested loops whose bound or start varies with an enclosing loop's
     * induction variable (e.g. LU/Cholesky/Nussinov k < i / j = i+1..n). Instead of hard-
     * skipping them, allow conservative 2x partial unrolling when the body is clean & small. */
    bool is_triangular = false;
    if (li) {
        uint64_t lim_chk = 0u;
        bool large_const_lim = (pir_op_const_int(fn, limit_op, &lim_chk) &&
                                lim_chk >= 1024u && lim_chk <= UINT64_C(0x7FFFFFFF));
        if (!large_const_lim) {
            PirOperand iv0_chk = pterm->targets[pre_ti].args[iv_pk];
            for (uint32_t oi = 0u; oi < li->loops.len; ++oi) {
                const PirLoop *olp = &li->loops.data[oi];
                if (olp->header == b) continue;
                if (b >= olp->num_blocks || !olp->in_loop[b]) continue;
                if (pu_op_depends_on_loop_hdr_param(fn, olp, limit_op, 0u) ||
                    pu_op_depends_on_loop_hdr_param(fn, olp, iv0_chk, 0u)) {
                    is_triangular = true;
                    break;
                }
            }
        }
    }

    /* Avoid unrolling tiny unknown-trip loops dominated by a strict serial mul/div/rem
     * loop-carried chain (e.g. FNV-1a / DJB2 string hashes at short-string callsites):
     * serial mul latency already hides the loop branch, so 4x unroll only bloats code & guards. */
    bool has_serial_mul_rec = false;
    for (uint32_t pk = 0u; pk < blk->params.len; ++pk) {
        if (pk == iv_pk) continue;
        PirOperand b_arg = term->targets[back_ti].args[pk];
        if (b_arg.kind == PIR_OPER_VAL &&
            pu_val_has_serial_mul_dep(fn, b, b_arg.u.val, blk->params.data[pk], false, 0u)) {
            has_serial_mul_rec = true;
            break;
        }
    }

    if (is_triangular) {
        if (body_non_dbg > 24u || has_serial_mul_rec ||
            (target != NULL && target->ptr_bytes < 4u)) {
            return false;
        }
        ufactor = 2u;
    }

    /* Skip constant-trip loops whose trip count is too small to benefit from unrolling.
     * Also detect constant trip counts that are an exact multiple of `ufactor` so we can
     * omit the unreachable guard and scalar remainder loop. */
    bool exact_mult = false;
    uint64_t exact_ulim_c = 0u;
    uint64_t init_c = 0u, lim_c = 0u;
    bool has_const_trips = (step_is_const &&
                            pir_op_const_int(fn, pterm->targets[pre_ti].args[iv_pk], &init_c) &&
                            pir_op_const_int(fn, limit_op, &lim_c));
    /* If reached only from a vguard_ false-edge (without explicit valias_/ptrtoint):
     *   - runtime trip count: vguard_ false means trips < VF -> skip;
     *   - constant trip count >= 16: vguard_ could only survive if valias_ merged into it
     *     and GVN folded away ptrtoint (e.g. floyd-warshall) -> allow 2x unroll! */
    if (is_vec_guard_fb && !is_valias_fb) {
        if (!has_const_trips) return false;
        is_valias_fb = true;
        if (ufactor > 2u) ufactor = 2u;
    }
    if (has_serial_mul_rec) {
        if (!has_const_trips && body_non_dbg <= 16u) return false;
        if (ufactor > 2u) ufactor = 2u;
    }
    if (has_const_trips) {
        uint64_t mask = pir_mask_bits(cbits);
        init_c &= mask;
        lim_c  &= mask;
        bool ok_ord = false;
        if (is_signed) {
            int64_t si = pir_sext_bits(init_c, cbits);
            int64_t sl = pir_sext_bits(lim_c, cbits);
            ok_ord = is_down ? (si > sl) : (si < sl);
        } else {
            ok_ord = is_down ? (init_c > lim_c) : (init_c < lim_c);
        }
        if (!ok_ord) return false;
        uint64_t dist = is_down ? ((init_c - lim_c) & mask) : ((lim_c - init_c) & mask);
        bool is_incl = (cont_op == PIR_OP_CMP_LE_S || cont_op == PIR_OP_CMP_LE_U ||
                        cont_op == PIR_OP_CMP_GE_S || cont_op == PIR_OP_CMP_GE_U);
        uint64_t trips_est = (dist / step_const) + (is_incl ? 1u : 0u);
        if (trips_est < 16u || dist < step_const * (uint64_t)(ufactor * 2u)) return false;

        if ((dist % step_const) == 0u) {
            bool no_ovf = true;
            uint64_t eff_lim_c = lim_c;
            uint64_t trips_n = dist / step_const;
            if (is_incl) {
                if (is_signed) {
                    int64_t sl = pir_sext_bits(lim_c, cbits);
                    int64_t smax = (cbits == 64u) ? INT64_MAX : (int64_t)INT32_MAX;
                    int64_t smin = (cbits == 64u) ? INT64_MIN : (int64_t)INT32_MIN;
                    if (is_down) no_ovf = (sl >= smin + (int64_t)step_const);
                    else         no_ovf = (sl <= smax - (int64_t)step_const);
                } else {
                    if (is_down) no_ovf = (lim_c >= step_const);
                    else         no_ovf = (lim_c <= mask - step_const);
                }
                if (no_ovf) {
                    eff_lim_c = is_down ? ((lim_c - step_const) & mask)
                                        : ((lim_c + step_const) & mask);
                    trips_n += 1u;
                }
            }
            if (no_ovf && trips_n > 0u && (trips_n % (uint64_t)ufactor) == 0u) {
                exact_ulim_c = eff_lim_c;
                exact_mult = true;
            }
        }
    }

    /* Verify every exit argument is either loop-invariant or matches a back-edge arg. */
    uint32_t exit_argc = term->targets[exit_ti].arg_count;
    uint32_t exit_cap = exit_argc + n_lo + MAX_PU_PARAMS;
    uint32_t *exit_src = exit_cap > 0u ? (uint32_t *)malloc(exit_cap * sizeof(uint32_t)) : NULL;
    PirOperand *exit_args_snap = exit_cap > 0u
        ? (PirOperand *)malloc(exit_cap * sizeof(PirOperand)) : NULL;
    if (exit_cap > 0u && (!exit_src || !exit_args_snap)) abort();
    for (uint32_t ei = 0u; ei < exit_argc; ++ei) {
        PirOperand ea = term->targets[exit_ti].args[ei];
        exit_args_snap[ei] = ea;
        if (unroll_op_is_loop_inv(fn, b, ea)) {
            exit_src[ei] = UINT32_MAX;
        } else {
            uint32_t found = UINT32_MAX;
            for (uint32_t pk = 0u; pk < blk->params.len; ++pk) {
                if (pir_operand_eq_exact(ea, term->targets[back_ti].args[pk])) {
                    found = pk;
                    break;
                }
            }
            if (found == UINT32_MAX) {
                free(exit_src);
                free(exit_args_snap);
                return false;
            }
            exit_src[ei] = found;
        }
    }

    /* Materialize LCSSA block params for any live-out back-edge values used outside b. */
    if (n_lo > 0u) {
        uint32_t orig_nblks_lo = fn->blocks.len;
        if (cfg->preds[exit_bid].len == 1u && cfg->preds[exit_bid].data[0] == b) {
            PirValueId lcssa_p[MAX_PU_PARAMS];
            for (uint32_t q = 0u; q < n_lo; ++q) {
                PirType vty = fn->values.data[lo_vals[q]].type;
                uint32_t pidx = fn->blocks.data[exit_bid].params.len;
                lcssa_p[q] = pir_fn_new_val(mod, fn, "pu_lo", vty, exit_bid, PIR_INVALID_ID, pidx);
                PIR_VEC_PUSH(&fn->blocks.data[exit_bid].params, lcssa_p[q]);
                exit_src[exit_argc + q]       = lo_pk[q];
                exit_args_snap[exit_argc + q] = pir_op_val(lo_vals[q], vty);
            }
            PirInst *tmut = &fn->insts.data[term_id];
            PirOperand *na = pir_alloc_ops(mod, exit_argc + n_lo);
            if (exit_argc > 0u && tmut->targets[exit_ti].args) {
                memcpy(na, tmut->targets[exit_ti].args, (size_t)exit_argc * sizeof(PirOperand));
            }
            for (uint32_t q = 0u; q < n_lo; ++q) {
                na[exit_argc + q] = exit_args_snap[exit_argc + q];
            }
            tmut->targets[exit_ti].args      = na;
            tmut->targets[exit_ti].arg_count = exit_argc + n_lo;
            exit_argc += n_lo;
            for (uint32_t ob = 0u; ob < orig_nblks_lo; ++ob) {
                if (ob == b) continue;
                for (uint32_t q = 0u; q < n_lo; ++q) {
                    pir_block_replace_val(fn, ob, lo_vals[q], lcssa_p[q]);
                }
            }
        } else {
            /* exit_bid has other preds (e.g. post-loop header): split b -> pu_lcssa -> exit_bid. */
            uint32_t   lp_pk[MAX_PU_PARAMS];
            PirOperand lp_in[MAX_PU_PARAMS];
            uint32_t   n_lp = 0u;
            for (uint32_t q = 0u; q < n_lo; ++q) {
                PirType vty = fn->values.data[lo_vals[q]].type;
                lp_pk[n_lp] = lo_pk[q];
                lp_in[n_lp] = pir_op_val(lo_vals[q], vty);
                n_lp++;
            }
            for (uint32_t ei = 0u; ei < exit_argc; ++ei) {
                if (exit_src[ei] == UINT32_MAX) continue;
                bool dup_pk = false;
                for (uint32_t q = 0u; q < n_lp; ++q) {
                    if (lp_pk[q] == exit_src[ei]) { dup_pk = true; break; }
                }
                if (!dup_pk) {
                    lp_pk[n_lp] = exit_src[ei];
                    lp_in[n_lp] = exit_args_snap[ei];
                    n_lp++;
                }
            }
            uint32_t tline = fn->insts.data[term_id].src_line;
            uint32_t tloc  = fn->insts.data[term_id].loc_idx;
            PirBlockId lcssa_bid = pir_fn_new_block(mod, fn, "pu_lcssa", tline);
            PirValueId lcssa_p[MAX_PU_PARAMS];
            for (uint32_t q = 0u; q < n_lp; ++q) {
                PirType vty = fn->values.data[fn->blocks.data[b].params.data[lp_pk[q]]].type;
                lcssa_p[q] = pir_fn_new_val(mod, fn, "pu_lo", vty, lcssa_bid, PIR_INVALID_ID, q);
                PIR_VEC_PUSH(&fn->blocks.data[lcssa_bid].params, lcssa_p[q]);
            }
            PirInst lj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), tline, tloc);
            lj.targets[0].target    = exit_bid;
            lj.targets[0].arg_count = exit_argc;
            if (exit_argc > 0u) {
                lj.targets[0].args = pir_alloc_ops(mod, exit_argc);
                for (uint32_t ei = 0u; ei < exit_argc; ++ei) {
                    if (exit_src[ei] == UINT32_MAX) {
                        lj.targets[0].args[ei] = exit_args_snap[ei];
                    } else {
                        for (uint32_t q = 0u; q < n_lp; ++q) {
                            if (lp_pk[q] == exit_src[ei]) {
                                lj.targets[0].args[ei] =
                                    pir_op_val(lcssa_p[q], fn->values.data[lcssa_p[q]].type);
                                break;
                            }
                        }
                    }
                }
            }
            pir_fn_append_inst(fn, &fn->blocks.data[lcssa_bid].insts, lj);

            for (uint32_t ob = 0u; ob < orig_nblks_lo; ++ob) {
                if (ob == b) continue;
                for (uint32_t q = 0u; q < n_lo; ++q) {
                    pir_block_replace_val(fn, ob, lo_vals[q], lcssa_p[q]);
                }
            }
            PirInst *tmut = &fn->insts.data[term_id];
            tmut->targets[exit_ti].target    = lcssa_bid;
            tmut->targets[exit_ti].arg_count = n_lp;
            tmut->targets[exit_ti].args      = pir_alloc_ops(mod, n_lp);
            for (uint32_t q = 0u; q < n_lp; ++q) {
                tmut->targets[exit_ti].args[q] = lp_in[q];
                exit_src[q]       = lp_pk[q];
                exit_args_snap[q] = lp_in[q];
            }
            exit_bid  = lcssa_bid;
            exit_argc = n_lp;
        }
        /* Re-fetch pointers after potential block/inst/value reallocations. */
        blk   = &fn->blocks.data[b];
        term  = &fn->insts.data[term_id];
        pblk  = &fn->blocks.data[pre_bid];
        pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
    }

    /* Snapshot loop metadata before mutating fn->blocks / fn->insts / fn->values. */
    uint32_t nparams = blk->params.len;
    uint32_t orig_nvals = fn->values.len;
    PirValueId b_params[MAX_PU_PARAMS];
    PirType    b_ptypes[MAX_PU_PARAMS];
    PirOperand init_args[MAX_PU_PARAMS];
    PirOperand back_args[MAX_PU_PARAMS];
    for (uint32_t k = 0u; k < nparams; ++k) {
        b_params[k]  = blk->params.data[k];
        b_ptypes[k]  = fn->values.data[b_params[k]].type;
        init_args[k] = pterm->targets[pre_ti].args[k];
        if (init_args[k].kind == PIR_OPER_IMM_INT) init_args[k].type = b_ptypes[k];
        back_args[k] = term->targets[back_ti].args[k];
    }
    bool pre_is_br = (pterm->op == PIR_OP_BR);
    PirInstId body_iids[MAX_PU_BODY];
    for (uint32_t j = 0u; j < body_len; ++j) body_iids[j] = blk->insts.data[j];
    uint32_t term_line = term->src_line;
    uint32_t term_loc  = term->loc_idx;

    /* Detect splittable loop-carried scalar integer accumulators:
     *   acc_next = add(acc, term)  OR  acc_next = select(cond, add(acc, term), acc)
     * (no trap flags, and acc/add_v/acc_next have no other uses inside b).
     * Splitting breaks the serial loop-carried dependency chain across unrolled lanes
     * (gated on alloc_gpr >= 12 so tight-register MCUs don't spill). */
    typedef struct {
        bool       split;
        bool       is_select;
        bool       acc_in_true;
        PirInstId  upd_id;
        PirInstId  add_id;
        PirOperand term_op;
        PirOperand cond_op;
    } PuAccSplit;
    PuAccSplit acc_split[MAX_PU_PARAMS];
    memset(acc_split, 0, sizeof(acc_split));
    for (uint32_t k = 0u; k < MAX_PU_PARAMS; ++k) {
        acc_split[k].upd_id = PIR_INVALID_ID;
        acc_split[k].add_id = PIR_INVALID_ID;
    }
    if (target && target->caps.alloc_gpr >= 12u) {
        uint32_t trap_mask = PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U;
        uint32_t split_cnt = 0u;
        for (uint32_t k = 0u; k < nparams && split_cnt < 2u; ++k) {
            if (k == iv_pk) continue;
            if (pir_scalar_int_bits(b_ptypes[k]) == 0u) continue;
            PirValueId acc = b_params[k];
            if (back_args[k].kind != PIR_OPER_VAL || back_args[k].u.val >= orig_nvals ||
                fn->values.data[back_args[k].u.val].def_block != b) {
                continue;
            }
            PirValueId acc_next = back_args[k].u.val;
            PirInstId upd_id = fn->values.data[acc_next].def_inst;
            if (upd_id == PIR_INVALID_ID) continue;
            const PirInst *upd = &fn->insts.data[upd_id];
            if (!pir_type_eq(upd->ty, b_ptypes[k]) ||
                upd->results[0] != acc_next || upd->results[1] != PIR_INVALID_ID) {
                continue;
            }

            bool matched = false;
            bool is_sel = false;
            bool acc_in_true = false;
            PirInstId add_id = PIR_INVALID_ID;
            PirValueId add_v = PIR_INVALID_ID;
            PirOperand term_op;
            PirOperand cond_op;
            memset(&term_op, 0, sizeof(term_op));
            memset(&cond_op, 0, sizeof(cond_op));

            if (upd->op == PIR_OP_ADD && upd->operand_count == 2u &&
                (upd->flags & trap_mask) == 0u) {
                bool o0 = (upd->operands[0].kind == PIR_OPER_VAL && upd->operands[0].u.val == acc);
                bool o1 = (upd->operands[1].kind == PIR_OPER_VAL && upd->operands[1].u.val == acc);
                if (o0 != o1) {
                    term_op = o0 ? upd->operands[1] : upd->operands[0];
                    matched = true;
                }
            } else if (upd->op == PIR_OP_SELECT && upd->operand_count == 3u) {
                bool t_acc = (upd->operands[1].kind == PIR_OPER_VAL && upd->operands[1].u.val == acc);
                bool f_acc = (upd->operands[2].kind == PIR_OPER_VAL && upd->operands[2].u.val == acc);
                if (t_acc != f_acc) {
                    PirOperand cand_add = t_acc ? upd->operands[2] : upd->operands[1];
                    if (cand_add.kind == PIR_OPER_VAL && cand_add.u.val < orig_nvals &&
                        fn->values.data[cand_add.u.val].def_block == b) {
                        PirValueId av = cand_add.u.val;
                        PirInstId aid = fn->values.data[av].def_inst;
                        if (aid != PIR_INVALID_ID) {
                            const PirInst *ains = &fn->insts.data[aid];
                            if (ains->op == PIR_OP_ADD && ains->operand_count == 2u &&
                                pir_type_eq(ains->ty, b_ptypes[k]) &&
                                (ains->flags & trap_mask) == 0u &&
                                ains->results[0] == av && ains->results[1] == PIR_INVALID_ID) {
                                bool ao0 = (ains->operands[0].kind == PIR_OPER_VAL &&
                                            ains->operands[0].u.val == acc);
                                bool ao1 = (ains->operands[1].kind == PIR_OPER_VAL &&
                                            ains->operands[1].u.val == acc);
                                bool c_bad = (upd->operands[0].kind == PIR_OPER_VAL &&
                                              (upd->operands[0].u.val == acc ||
                                               upd->operands[0].u.val == av));
                                if (ao0 != ao1 && !c_bad) {
                                    term_op = ao0 ? ains->operands[1] : ains->operands[0];
                                    cond_op = upd->operands[0];
                                    add_id  = aid;
                                    add_v   = av;
                                    is_sel  = true;
                                    acc_in_true = t_acc;
                                    matched = true;
                                }
                            }
                        }
                    }
                }
            }
            if (!matched) continue;

            /* Verify acc, add_v (if select), and acc_next have no extraneous uses in b. */
            bool uses_ok = true;
            for (uint32_t j = 0u; j < body_len && uses_ok; ++j) {
                PirInstId jiid = body_iids[j];
                const PirInst *jins = &fn->insts.data[jiid];
                if (pir_inst_is_dbg(jins)) continue;
                if (pir_inst_uses_val(jins, acc_next)) {
                    uses_ok = false;
                    break;
                }
                if (jiid != upd_id && jiid != add_id && pir_inst_uses_val(jins, acc)) {
                    uses_ok = false;
                    break;
                }
                if (add_v != PIR_INVALID_ID && jiid != upd_id &&
                    pir_inst_uses_val(jins, add_v)) {
                    uses_ok = false;
                    break;
                }
            }
            if (uses_ok && term->operands[0].kind == PIR_OPER_VAL) {
                PirValueId cv = term->operands[0].u.val;
                if (cv == acc || cv == acc_next || cv == add_v) uses_ok = false;
            }
            for (uint32_t pk = 0u; pk < nparams && uses_ok; ++pk) {
                if (pk == k) continue;
                if (back_args[pk].kind == PIR_OPER_VAL) {
                    PirValueId bv = back_args[pk].u.val;
                    if (bv == acc || bv == acc_next || bv == add_v) uses_ok = false;
                }
            }
            if (!uses_ok) continue;

            if (term_op.kind == PIR_OPER_IMM_INT) term_op.type = b_ptypes[k];
            acc_split[k].split       = true;
            acc_split[k].is_select   = is_sel;
            acc_split[k].acc_in_true = acc_in_true;
            acc_split[k].upd_id      = upd_id;
            acc_split[k].add_id      = add_id;
            acc_split[k].term_op     = term_op;
            acc_split[k].cond_op     = cond_op;
            split_cnt++;
        }
    }

    PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);

    char uname[48];
    snprintf(uname, sizeof(uname), "unr%ux_b%u", ufactor, (unsigned)b);
    PirBlockId u_hdr = pir_fn_new_block(mod, fn, uname, term_line);
    PirBlockId epi_guard = PIR_INVALID_ID;

    PirValueId u_params[MAX_PU_PARAMS];
    PirValueId e_params[MAX_PU_PARAMS];
    for (uint32_t k = 0u; k < nparams; ++k) {
        u_params[k] = pir_fn_new_val(mod, fn, "up", b_ptypes[k], u_hdr, PIR_INVALID_ID, k);
        PIR_VEC_PUSH(&fn->blocks.data[u_hdr].params, u_params[k]);
        e_params[k] = PIR_INVALID_ID;
    }

    /* 1. Wire preheader -> u_hdr (or guard_bid -> u_hdr / b) and set ulim_op + iv_strides. */
    PirOperand ulim_op;
    PirOperand iv_strides[4];
    memset(iv_strides, 0, sizeof(iv_strides));
    if (exact_mult) {
        /* Exact multiple of ufactor: redirect preheader straight to u_hdr with no guard
         * and no unreachable scalar remainder loop. */
        PirInstId pt_iid = fn->blocks.data[pre_bid].insts.data[fn->blocks.data[pre_bid].insts.len - 1u];
        fn->insts.data[pt_iid].targets[pre_ti].target = u_hdr;
        for (uint32_t t = 0u; t < ufactor; ++t) {
            iv_strides[t] = pir_op_imm_i(step_const * (uint64_t)(t + 1u), false, cmp_ty);
        }
        ulim_op = pir_op_imm_i(exact_ulim_c, false, cmp_ty);
    } else {
        PirBlockId guard_bid = pre_bid;
        if (pre_is_br) {
            char gname[48];
            snprintf(gname, sizeof(gname), "unr_pre_b%u", (unsigned)b);
            guard_bid = pir_fn_new_block(mod, fn, gname, term_line);
            PirInstId pt_iid = fn->blocks.data[pre_bid].insts.data[fn->blocks.data[pre_bid].insts.len - 1u];
            fn->insts.data[pt_iid].targets[pre_ti].target    = guard_bid;
            fn->insts.data[pt_iid].targets[pre_ti].args      = NULL;
            fn->insts.data[pt_iid].targets[pre_ti].arg_count = 0u;
        } else {
            fn->blocks.data[pre_bid].insts.len--;
        }

        char ename[48];
        snprintf(ename, sizeof(ename), "unr_epi_b%u", (unsigned)b);
        epi_guard = pir_fn_new_block(mod, fn, ename, term_line);
        for (uint32_t k = 0u; k < nparams; ++k) {
            e_params[k] = pir_fn_new_val(mod, fn, "ep", b_ptypes[k], epi_guard, PIR_INVALID_ID, k);
            PIR_VEC_PUSH(&fn->blocks.data[epi_guard].params, e_params[k]);
        }

        PirOperand iv0_op = init_args[iv_pk];
        uint64_t iv0_imm = 0u, lim_imm = 0u;
        uint64_t mask = pir_mask_bits(cbits);
        bool iv0_is_zero = (!is_down && pir_op_const_int(fn, iv0_op, &iv0_imm) &&
                            (iv0_imm & mask) == 0u);
        bool lim_is_zero = (is_down && pir_op_const_int(fn, limit_op, &lim_imm) &&
                            (lim_imm & mask) == 0u);
        bool zero_based  = (iv0_is_zero || lim_is_zero);

        PirOperand ustep_op;
        PirValueId all_ok = PIR_INVALID_ID;
        if (step_is_const) {
            ustep_op = pir_op_imm_i(step_const * (uint64_t)ufactor, false, cmp_ty);
            for (uint32_t t = 0u; t < ufactor; ++t) {
                iv_strides[t] = pir_op_imm_i(step_const * (uint64_t)(t + 1u), false, cmp_ty);
            }
            if (zero_based) {
                /* For 0..limit or iv0..0 with positive constant ustep <= 64,
                 * (n > 0 && n >=u ustep) simplifies identically to a single `n >=_{s/u} ustep`! */
                PirOperand cnt_op = is_down ? iv0_op : limit_op;
                PirOpcode ge_op = is_signed ? PIR_OP_CMP_GE_S : PIR_OP_CMP_GE_U;
                all_ok = pir_emit_bin(mod, fn, guard_bid, ge_op, cmp_ty, i8_ty, PIR_FLAG_NONE,
                                      cnt_op, ustep_op, "pu_go", term_line, term_loc);
            } else {
                PirOpcode iv_ok_op = is_down
                    ? (is_signed ? PIR_OP_CMP_GT_S : PIR_OP_CMP_GT_U)
                    : (is_signed ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U);
                PirValueId iv_ok_v = pir_emit_bin(mod, fn, guard_bid, iv_ok_op, cmp_ty, i8_ty,
                                                  PIR_FLAG_NONE, iv0_op, limit_op,
                                                  "pu_ok", term_line, term_loc);
                PirValueId dist0_v = pir_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, cmp_ty, cmp_ty,
                                                  PIR_FLAG_NONE,
                                                  is_down ? iv0_op : limit_op,
                                                  is_down ? limit_op : iv0_op,
                                                  "pu_d0", term_line, term_loc);
                PirValueId dok_v = pir_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_U, cmp_ty, i8_ty,
                                                PIR_FLAG_NONE, pir_op_val(dist0_v, cmp_ty),
                                                ustep_op, "pu_dok", term_line, term_loc);
                all_ok = pir_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                      pir_op_val(iv_ok_v, i8_ty), pir_op_val(dok_v, i8_ty),
                                      "pu_go", term_line, term_loc);
            }
        } else {
            uint32_t sh = (ufactor == 4u) ? 2u : 1u;
            uint64_t max_s = (cbits == 32u) ? (UINT64_C(0x7FFFFFFF) / ufactor)
                                            : (UINT64_C(0x7FFFFFFFFFFFFFFF) / ufactor);
            PirValueId sp_v = pir_emit_bin(mod, fn, guard_bid,
                                           is_signed ? PIR_OP_CMP_GT_S : PIR_OP_CMP_GT_U,
                                           cmp_ty, i8_ty, PIR_FLAG_NONE,
                                           step_op, pir_op_imm_i(0u, false, cmp_ty),
                                           "pu_sp", term_line, term_loc);
            PirValueId sb_v = pir_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_LE_U,
                                           cmp_ty, i8_ty, PIR_FLAG_NONE,
                                           step_op, pir_op_imm_i(max_s, false, cmp_ty),
                                           "pu_sb", term_line, term_loc);
            PirValueId go_val = pir_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty,
                                             PIR_FLAG_NONE, pir_op_val(sp_v, i8_ty),
                                             pir_op_val(sb_v, i8_ty), "pu_s1", term_line, term_loc);
            PirOperand dist0_op;
            if (zero_based) {
                dist0_op = is_down ? iv0_op : limit_op;
                if (is_signed) {
                    PirValueId iv_ok_v = pir_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GT_S, cmp_ty,
                                                      i8_ty, PIR_FLAG_NONE, dist0_op,
                                                      pir_op_imm_i(0u, false, cmp_ty),
                                                      "pu_ok", term_line, term_loc);
                    go_val = pir_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty,
                                          PIR_FLAG_NONE, pir_op_val(iv_ok_v, i8_ty),
                                          pir_op_val(go_val, i8_ty), "pu_s2", term_line, term_loc);
                }
            } else {
                PirOpcode iv_ok_op = is_down
                    ? (is_signed ? PIR_OP_CMP_GT_S : PIR_OP_CMP_GT_U)
                    : (is_signed ? PIR_OP_CMP_LT_S : PIR_OP_CMP_LT_U);
                PirValueId iv_ok_v = pir_emit_bin(mod, fn, guard_bid, iv_ok_op, cmp_ty, i8_ty,
                                                  PIR_FLAG_NONE, iv0_op, limit_op,
                                                  "pu_ok", term_line, term_loc);
                PirValueId dist0_v = pir_emit_bin(mod, fn, guard_bid, PIR_OP_SUB, cmp_ty, cmp_ty,
                                                  PIR_FLAG_NONE,
                                                  is_down ? iv0_op : limit_op,
                                                  is_down ? limit_op : iv0_op,
                                                  "pu_d0", term_line, term_loc);
                dist0_op = pir_op_val(dist0_v, cmp_ty);
                go_val = pir_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                      pir_op_val(iv_ok_v, i8_ty), pir_op_val(go_val, i8_ty),
                                      "pu_s2", term_line, term_loc);
            }

            PirValueId us_v = pir_emit_bin(mod, fn, guard_bid, PIR_OP_SHL, cmp_ty, cmp_ty, PIR_FLAG_NONE,
                                           step_op, pir_op_imm_i(sh, false, cmp_ty),
                                           "pu_us", term_line, term_loc);
            ustep_op = pir_op_val(us_v, cmp_ty);

            iv_strides[0] = step_op;
            if (ufactor == 2u) {
                iv_strides[1] = ustep_op;
            } else {
                PirValueId st2_v = pir_emit_bin(mod, fn, guard_bid, PIR_OP_SHL, cmp_ty, cmp_ty, PIR_FLAG_NONE,
                                                step_op, pir_op_imm_i(1u, false, cmp_ty),
                                                "pu_st2", term_line, term_loc);
                PirValueId st3_v = pir_emit_bin(mod, fn, guard_bid, PIR_OP_ADD, cmp_ty, cmp_ty, PIR_FLAG_NONE,
                                                pir_op_val(st2_v, cmp_ty), step_op,
                                                "pu_st3", term_line, term_loc);
                iv_strides[1] = pir_op_val(st2_v, cmp_ty);
                iv_strides[2] = pir_op_val(st3_v, cmp_ty);
                iv_strides[3] = ustep_op;
            }
            PirValueId dok_v = pir_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_U, cmp_ty, i8_ty,
                                            PIR_FLAG_NONE, dist0_op, ustep_op,
                                            "pu_dok", term_line, term_loc);
            all_ok = pir_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                  pir_op_val(go_val, i8_ty), pir_op_val(dok_v, i8_ty),
                                  "pu_go", term_line, term_loc);
        }

        /* Precompute u_lim = limit -/+ ustep (overflow-free whenever all_ok is true). */
        if (lim_is_zero && step_is_const) {
            ulim_op = ustep_op;
        } else {
            PirValueId ulim_v = pir_emit_bin(mod, fn, guard_bid, is_down ? PIR_OP_ADD : PIR_OP_SUB,
                                             cmp_ty, cmp_ty, PIR_FLAG_NONE,
                                             limit_op, ustep_op, "pu_lim", term_line, term_loc);
            ulim_op = pir_op_val(ulim_v, cmp_ty);
        }

        PirInst pbr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), term_line, term_loc);
        pbr.operand_count        = 1u;
        pbr.operands             = pir_alloc_ops(mod, 1u);
        pbr.operands[0]          = pir_op_val(all_ok, i8_ty);
        pbr.targets[0].target    = u_hdr;
        pbr.targets[0].arg_count = nparams;
        pbr.targets[0].args      = pir_alloc_ops(mod, nparams);
        pbr.targets[1].target    = b;
        pbr.targets[1].arg_count = nparams;
        pbr.targets[1].args      = pir_alloc_ops(mod, nparams);
        for (uint32_t k = 0u; k < nparams; ++k) {
            pbr.targets[0].args[k] = init_args[k];
            pbr.targets[1].args[k] = init_args[k];
        }
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, pbr);
    }

    /* 2. Populate u_hdr with `ufactor` copies of b's body using parallel IV offsets
     *    (`iv_0 +/- k*stride`) and split reduction accumulators reduced once at the latch. */
    PirValueId *vmap = (PirValueId *)malloc((orig_nvals > 0u ? orig_nvals : 1u) * sizeof(PirValueId));
    if (!vmap) abort();

    PirOperand cur_args[MAX_PU_PARAMS];
    PirOperand acc_lanes[MAX_PU_PARAMS][4];
    memset(acc_lanes, 0, sizeof(acc_lanes));
    for (uint32_t k = 0u; k < nparams; ++k) {
        cur_args[k] = pir_op_val(u_params[k], b_ptypes[k]);
    }

    for (uint32_t t = 0u; t < ufactor; ++t) {
        for (uint32_t v = 0u; v < orig_nvals; ++v) vmap[v] = PIR_INVALID_ID;
        for (uint32_t k = 0u; k < nparams; ++k) {
            if (cur_args[k].kind == PIR_OPER_VAL) {
                vmap[b_params[k]] = cur_args[k].u.val;
            } else {
                vmap[b_params[k]] = pir_emit_materialize_op(
                    mod, fn, u_hdr, &fn->blocks.data[u_hdr].insts,
                    PIR_INVALID_ID, "pu_p", b_ptypes[k], cur_args[k],
                    term_line, term_loc);
            }
        }
        for (uint32_t j = 0u; j < body_len; ++j) {
            PirInstId orig_iid = body_iids[j];
            PirInst orig = fn->insts.data[orig_iid];

            /* Compute iv_{t+1} = iv_0 +/- (t+1)*stride directly from u_params[iv_pk]
             * to avoid a serial ufactor-deep add chain across unrolled stores/loads. */
            if (orig_iid == iv_step_id && orig.results[0] != PIR_INVALID_ID &&
                orig.results[0] < orig_nvals) {
                /* Ascending unrolled loop guard proves u_iv + (t+1)*step <= limit without wrap. */
                uint32_t pu_iv_flags = !is_down
                    ? (is_signed ? PIR_FLAG_UNSAFE_S : PIR_FLAG_UNSAFE_U)
                    : PIR_FLAG_NONE;
                PirValueId nrv = pir_emit_bin(mod, fn, u_hdr, is_down ? PIR_OP_SUB : PIR_OP_ADD,
                                              cmp_ty, cmp_ty, pu_iv_flags,
                                              pir_op_val(u_params[iv_pk], cmp_ty), iv_strides[t],
                                              "pu_iv", orig.src_line, orig.loc_idx);
                vmap[orig.results[0]] = nrv;
                continue;
            }

            /* Handle split scalar integer accumulators (independent per-lane deltas). */
            bool handled_acc = false;
            for (uint32_t sk = 0u; sk < nparams; ++sk) {
                if (!acc_split[sk].split) continue;
                if (orig_iid == acc_split[sk].add_id) {
                    handled_acc = true;
                    break;
                }
                if (orig_iid == acc_split[sk].upd_id) {
                    PirOperand rterm = unroll_remap_op(acc_split[sk].term_op, vmap, orig_nvals);
                    if (!acc_split[sk].is_select) {
                        acc_lanes[sk][t] = rterm;
                    } else {
                        PirOperand rcond = unroll_remap_op(acc_split[sk].cond_op, vmap, orig_nvals);
                        PirOperand zop   = pir_op_imm_i(0u, false, b_ptypes[sk]);
                        PirValueId dv = pir_emit_select(mod, fn, u_hdr, b_ptypes[sk], rcond,
                                                        acc_split[sk].acc_in_true ? zop : rterm,
                                                        acc_split[sk].acc_in_true ? rterm : zop,
                                                        "pu_dl", orig.src_line, orig.loc_idx);
                        acc_lanes[sk][t] = pir_op_val(dv, b_ptypes[sk]);
                    }
                    handled_acc = true;
                    break;
                }
            }
            if (handled_acc) continue;

            if (pir_inst_is_dbg(&orig) && orig.operand_count >= 1u &&
                orig.operands[0].kind == PIR_OPER_VAL &&
                orig.operands[0].u.val < orig_nvals &&
                fn->values.data[orig.operands[0].u.val].def_block == b &&
                vmap[orig.operands[0].u.val] == PIR_INVALID_ID) {
                continue;
            }

            PirInst ni = pir_clone_inst_remapped(mod, fn, u_hdr, &orig,
                                                 vmap, orig_nvals, NULL, 0u, "pu");
            pir_fn_append_inst(fn, &fn->blocks.data[u_hdr].insts, ni);
        }
        for (uint32_t k = 0u; k < nparams; ++k) {
            if (acc_split[k].split) continue;
            cur_args[k] = unroll_remap_op(back_args[k], vmap, orig_nvals);
        }
    }
    free(vmap);

    /* Combine split accumulator lanes in a balanced tree and add once onto u_params[k]. */
    for (uint32_t k = 0u; k < nparams; ++k) {
        if (!acc_split[k].split) continue;
        PirType aty = b_ptypes[k];

        PirValueId s01_v = pir_emit_bin(mod, fn, u_hdr, PIR_OP_ADD, aty, aty, PIR_FLAG_NONE,
                                        acc_lanes[k][0], acc_lanes[k][1],
                                        "pu_a01", term_line, term_loc);
        PirValueId tot_v = s01_v;
        if (ufactor == 4u) {
            PirValueId s23_v = pir_emit_bin(mod, fn, u_hdr, PIR_OP_ADD, aty, aty, PIR_FLAG_NONE,
                                            acc_lanes[k][2], acc_lanes[k][3],
                                            "pu_a23", term_line, term_loc);
            tot_v = pir_emit_bin(mod, fn, u_hdr, PIR_OP_ADD, aty, aty, PIR_FLAG_NONE,
                                 pir_op_val(s01_v, aty), pir_op_val(s23_v, aty),
                                 "pu_at", term_line, term_loc);
        }
        PirValueId fin_v = pir_emit_bin(mod, fn, u_hdr, PIR_OP_ADD, aty, aty, PIR_FLAG_NONE,
                                        pir_op_val(u_params[k], aty), pir_op_val(tot_v, aty),
                                        "pu_af", term_line, term_loc);
        cur_args[k] = pir_op_val(fin_v, aty);
    }

    /* Unrolled loop back-edge check: exact-multiple constant-trip loops test
     * `iv_next != eff_lim` (fusing `subs + bne` on zero countdowns and preserving
     * exact power-of-two bounds); general loops compare against precomputed u_lim. */
    {
        PirOpcode ucont_op = exact_mult ? PIR_OP_CMP_NE
            : (is_down
               ? (is_signed ? PIR_OP_CMP_GE_S : PIR_OP_CMP_GE_U)
               : (is_signed ? PIR_OP_CMP_LE_S : PIR_OP_CMP_LE_U));
        PirValueId cu_v = pir_emit_bin(mod, fn, u_hdr, ucont_op, cmp_ty, i8_ty, PIR_FLAG_NONE,
                                       cur_args[iv_pk], ulim_op, "pu_cu", term_line, term_loc);

        PirInst ubr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), term_line, term_loc);
        ubr.operand_count        = 1u;
        ubr.operands             = pir_alloc_ops(mod, 1u);
        ubr.operands[0]          = pir_op_val(cu_v, i8_ty);
        ubr.targets[0].target    = u_hdr;
        ubr.targets[0].arg_count = nparams;
        ubr.targets[0].args      = pir_alloc_ops(mod, nparams);
        for (uint32_t k = 0u; k < nparams; ++k) {
            ubr.targets[0].args[k] = cur_args[k];
        }
        if (exact_mult) {
            ubr.targets[1].target    = exit_bid;
            ubr.targets[1].arg_count = exit_argc;
            if (exit_argc > 0u) {
                ubr.targets[1].args = pir_alloc_ops(mod, exit_argc);
                for (uint32_t ei = 0u; ei < exit_argc; ++ei) {
                    if (exit_src[ei] != UINT32_MAX) {
                        ubr.targets[1].args[ei] = cur_args[exit_src[ei]];
                    } else {
                        ubr.targets[1].args[ei] = exit_args_snap[ei];
                    }
                }
            }
        } else {
            ubr.targets[1].target    = epi_guard;
            ubr.targets[1].arg_count = nparams;
            ubr.targets[1].args      = pir_alloc_ops(mod, nparams);
            for (uint32_t k = 0u; k < nparams; ++k) {
                ubr.targets[1].args[k] = cur_args[k];
            }
        }
        pir_fn_append_inst(fn, &fn->blocks.data[u_hdr].insts, ubr);
    }

    /* 3. Populate epi_guard: if cont_op(e_iv, limit) enter scalar epilogue b, else exit_bid. */
    if (!exact_mult) {
        PirValueId ec_v = pir_emit_bin(mod, fn, epi_guard, cont_op, cmp_ty, i8_ty, PIR_FLAG_NONE,
                                       pir_op_val(e_params[iv_pk], cmp_ty), limit_op,
                                       "pu_ec", term_line, term_loc);

        PirInst ebr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), term_line, term_loc);
        ebr.operand_count        = 1u;
        ebr.operands             = pir_alloc_ops(mod, 1u);
        ebr.operands[0]          = pir_op_val(ec_v, i8_ty);
        ebr.targets[0].target    = b;
        ebr.targets[0].arg_count = nparams;
        ebr.targets[0].args      = pir_alloc_ops(mod, nparams);
        for (uint32_t k = 0u; k < nparams; ++k) {
            ebr.targets[0].args[k] = pir_op_val(e_params[k], b_ptypes[k]);
        }
        ebr.targets[1].target    = exit_bid;
        ebr.targets[1].arg_count = exit_argc;
        if (exit_argc > 0u) {
            ebr.targets[1].args = pir_alloc_ops(mod, exit_argc);
            for (uint32_t ei = 0u; ei < exit_argc; ++ei) {
                if (exit_src[ei] != UINT32_MAX) {
                    uint32_t pk = exit_src[ei];
                    ebr.targets[1].args[ei] = pir_op_val(e_params[pk], b_ptypes[pk]);
                } else {
                    ebr.targets[1].args[ei] = exit_args_snap[ei];
                }
            }
        }
        pir_fn_append_inst(fn, &fn->blocks.data[epi_guard].insts, ebr);
    }

    free(exit_src);
    free(exit_args_snap);
    return true;
}

/* 4x partial unrolling of small rotated shift-until-zero loops:
 *   .L(x, ...): ...; x_next = shr(x, 1); br cmp_ne(x_next, 0), .L(x_next, ...), .exit(...)
 * Guards a 4x fast loop on `cmp_ge_u(x, 8)` (which guarantees x, x>>1, x>>2, x>>3 are
 * all non-zero so all 4 iterations execute non-speculatively with zero intermediate checks),
 * falling through to the original 1x loop `b` for the remaining 1..3 bits or straight to
 * `exit_bid` when `x4 == 0`. */
static bool try_partial_unroll_shift_zero_block(PirModule *mod, PirFunction *fn,
                                                const PirCfg *cfg, const PirDom *dom,
                                                const PirTargetSpec *target, PirBlockId b) {
    enum { MAX_SZ_PARAMS = 8u, MAX_SZ_BODY = 48u };
    if (target && (target->ptr_bytes < 4u || pir_target_is_tight_regs(target))) return false;
    if (b == 0u || b >= fn->blocks.len || !cfg->reachable[b]) return false;

    const PirBlock *blk = &fn->blocks.data[b];
    if (blk->insts.len < 2u || blk->insts.len > MAX_SZ_BODY) return false;
    if (blk->params.len == 0u || blk->params.len > MAX_SZ_PARAMS) return false;
    if (cfg->preds[b].len < 2u) return false;

    uint32_t body_len = blk->insts.len - 1u;
    uint32_t body_non_dbg = pir_block_non_dbg_count(fn, blk);
    if (body_non_dbg > 0u) body_non_dbg--;
    if (body_non_dbg == 0u || body_non_dbg > 20u) return false;

    PirInstId term_id = blk->insts.data[body_len];
    const PirInst *term = &fn->insts.data[term_id];
    if (term->op != PIR_OP_BR || term->operands[0].kind != PIR_OPER_VAL) return false;

    uint32_t back_ti = UINT32_MAX;
    if (term->targets[0].target == b && term->targets[1].target != b) back_ti = 0u;
    else if (term->targets[1].target == b && term->targets[0].target != b) back_ti = 1u;
    else return false;

    uint32_t exit_ti = 1u - back_ti;
    PirBlockId exit_bid = term->targets[exit_ti].target;
    if (exit_bid >= fn->blocks.len || exit_bid == b) return false;
    if (term->targets[back_ti].arg_count != blk->params.len) return false;

    /* Match latch condition: continue iff `x_next != 0` (or `x_next >u 0`) where
     * `x_next = PIR_OP_SHR(x, 1)` on an i32/i64 scalar loop param `x`. */
    PirValueId cond_v = term->operands[0].u.val;
    if (cond_v >= fn->values.len || fn->values.data[cond_v].def_block != b) return false;
    PirInstId cmp_id = fn->values.data[cond_v].def_inst;
    if (cmp_id == PIR_INVALID_ID) return false;
    const PirInst *cmp = &fn->insts.data[cmp_id];
    if (cmp->op < PIR_OP_CMP_EQ || cmp->op > PIR_OP_CMP_GE_U || cmp->operand_count != 2u) {
        return false;
    }
    PirType cmp_ty = cmp->ty;
    uint32_t cbits = pir_scalar_int_bits(cmp_ty);
    if (cbits != 32u && cbits != 64u) return false;
    uint64_t cmask = pir_mask_bits(cbits);

    uint32_t  x_pk      = UINT32_MAX;
    PirInstId x_step_id = PIR_INVALID_ID;
    for (uint32_t pk = 0u; pk < blk->params.len; ++pk) {
        PirValueId xv = blk->params.data[pk];
        if (!pir_type_eq(fn->values.data[xv].type, cmp_ty)) continue;
        PirOperand back_op = term->targets[back_ti].args[pk];
        if (back_op.kind != PIR_OPER_VAL || back_op.u.val >= fn->values.len ||
            fn->values.data[back_op.u.val].def_block != b) {
            continue;
        }
        PirValueId x_next = back_op.u.val;

        PirOpcode cop = cmp->op;
        PirOperand zop;
        if (cmp->operands[0].kind == PIR_OPER_VAL && cmp->operands[0].u.val == x_next) {
            zop = cmp->operands[1];
        } else if (cmp->operands[1].kind == PIR_OPER_VAL && cmp->operands[1].u.val == x_next) {
            if (!pir_cmp_swap(cop, &cop)) continue;
            zop = cmp->operands[0];
        } else {
            continue;
        }
        if (back_ti == 1u && !pir_cmp_invert(cop, &cop)) continue;
        if (cop != PIR_OP_CMP_NE && cop != PIR_OP_CMP_GT_U) continue;
        uint64_t zv = 1u;
        if (!pir_op_const_int(fn, zop, &zv) || (zv & cmask) != 0u) continue;

        PirInstId st_id = fn->values.data[x_next].def_inst;
        if (st_id == PIR_INVALID_ID) continue;
        const PirInst *st = &fn->insts.data[st_id];
        if (st->op != PIR_OP_SHR || st->operand_count != 2u ||
            !pir_type_eq(st->ty, cmp_ty) || st->results[0] != x_next ||
            (st->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) {
            continue;
        }
        if (st->operands[0].kind != PIR_OPER_VAL || st->operands[0].u.val != xv) continue;
        uint64_t sh_amt = 0u;
        if (!pir_op_const_int(fn, st->operands[1], &sh_amt) || (sh_amt & cmask) != 1u) {
            continue;
        }
        x_pk      = pk;
        x_step_id = st_id;
        break;
    }
    if (x_pk == UINT32_MAX) return false;

    /* Validate all loop params: scalar types only, and no load-chasing back-edge updates. */
    for (uint32_t pk = 0u; pk < blk->params.len; ++pk) {
        PirType pty = fn->values.data[blk->params.data[pk]].type;
        if (pty.kind != PIR_TYPE_SCALAR || !pir_type_is_ssa(pty)) return false;
        if (pk == x_pk) continue;
        PirOperand ba = term->targets[back_ti].args[pk];
        if (ba.kind == PIR_OPER_INVOKE_RET || ba.kind == PIR_OPER_INVOKE_EXN) return false;
        if (ba.kind == PIR_OPER_VAL && ba.u.val < fn->values.len &&
            fn->values.data[ba.u.val].def_block == b) {
            PirInstId did = fn->values.data[ba.u.val].def_inst;
            if (did != PIR_INVALID_ID && fn->insts.data[did].op == PIR_OP_LOAD) {
                return false;
            }
        }
    }

    /* Validate every reachable external predecessor edge into b. */
    uint32_t pred_scan_nblks = cfg->num_blocks;
    uint32_t n_ext_preds = 0u;
    bool     single_init_const = false;
    uint64_t single_init_val   = 0u;
    for (uint32_t pi = 0u; pi < cfg->preds[b].len; ++pi) {
        PirBlockId p = cfg->preds[b].data[pi];
        if (p == b) continue;
        if (p >= fn->blocks.len || !cfg->reachable[p]) return false;
        const PirBlock *pblk = &fn->blocks.data[p];
        if (pblk->insts.len == 0u) return false;
        const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
        if (pt->op != PIR_OP_JMP && pt->op != PIR_OP_BR && pt->op != PIR_OP_SWITCH) {
            return false;
        }
        uint32_t nt = pir_inst_target_count(pt);
        uint32_t matched_edges = 0u;
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            const PirBranchTarget *bt = pir_inst_target_const(pt, ti);
            if (bt->target != b) continue;
            if (bt->arg_count != blk->params.len) return false;
            for (uint32_t ai = 0u; ai < bt->arg_count; ++ai) {
                if (bt->args[ai].kind == PIR_OPER_INVOKE_RET ||
                    bt->args[ai].kind == PIR_OPER_INVOKE_EXN) {
                    return false;
                }
            }
            if (n_ext_preds == 0u && matched_edges == 0u) {
                single_init_const = pir_op_const_int(fn, bt->args[x_pk], &single_init_val);
            } else {
                single_init_const = false;
            }
            matched_edges++;
        }
        if (matched_edges == 0u) return false;
        n_ext_preds++;
    }
    if (n_ext_preds == 0u) return false;
    if (n_ext_preds == 1u && single_init_const && (single_init_val & cmask) < 8u) {
        return false;
    }

    /* Reject loops with calls, barriers, traps, div/rem, vectors, volatiles, atomics,
     * or stack mutators. */
    uint32_t bad_flags = PIR_FLAG_VOLATILE | PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U;
    for (uint32_t j = 0u; j < body_len; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (ins->ty.kind == PIR_TYPE_VECTOR) return false;
        if ((ins->flags & bad_flags) != 0u) return false;
        if (ins->op == PIR_OP_ALLOCA_PTR || ins->op == PIR_OP_ALLOCA_DYN ||
            ins->op == PIR_OP_STACKSAVE || ins->op == PIR_OP_STACKRESTORE ||
            ins->op == PIR_OP_VA_START || ins->op == PIR_OP_DBG_DECLARE ||
            ins->op == PIR_OP_CALL || ins->op == PIR_OP_CALL_INDIRECT ||
            ins->op == PIR_OP_INVOKE || ins->op == PIR_OP_INVOKE_INDIRECT ||
            ins->op == PIR_OP_TAILCALL || ins->op == PIR_OP_TAILCALL_INDIRECT ||
            ins->op == PIR_OP_FENCE || ins->op == PIR_OP_TRAP ||
            ins->op == PIR_OP_TRAP_IF || ins->op == PIR_OP_UNREACHABLE ||
            ins->op == PIR_OP_DIV_S || ins->op == PIR_OP_DIV_U ||
            ins->op == PIR_OP_REM_S || ins->op == PIR_OP_REM_U ||
            ins->op == PIR_OP_FDIV || ins->op == PIR_OP_FSQRT ||
            (ins->op >= PIR_OP_ATOMIC_LOAD && ins->op <= PIR_OP_ATOMIC_CMPXCHG)) {
            return false;
        }
        uint32_t rc = pir_inst_result_count(ins);
        for (uint32_t r = 0u; r < rc; ++r) {
            PirValueId rv = pir_inst_result(ins, r);
            if (rv < fn->values.len && fn->values.data[rv].type.kind == PIR_TYPE_VECTOR) {
                return false;
            }
        }
    }

    /* Check external uses of values defined in b (allow only LCSSA-routable back-edge args). */
    PirValueId lo_vals[MAX_SZ_PARAMS];
    uint32_t   lo_pk[MAX_SZ_PARAMS];
    uint32_t   n_lo = 0u;
    {
        uint32_t scan_nvals = fn->values.len;
        bool lo_ok = true;
        for (uint32_t ob = 0u; ob < fn->blocks.len && lo_ok; ++ob) {
            if (ob == b) continue;
            const PirBlock *oblk = &fn->blocks.data[ob];
            for (uint32_t j = 0u; j < oblk->insts.len && lo_ok; ++j) {
                const PirInst *ins = &fn->insts.data[oblk->insts.data[j]];
                if (pir_inst_is_dbg(ins)) continue;
                for (uint32_t k = 0u; k < ins->operand_count && lo_ok; ++k) {
                    if (ins->operands[k].kind != PIR_OPER_VAL) continue;
                    PirValueId uv = ins->operands[k].u.val;
                    if (uv >= scan_nvals || fn->values.data[uv].def_block != b) continue;
                    if (!cfg->reachable[ob] || !dom ||
                        !pir_dom_dominates(dom, b, exit_bid) ||
                        !pir_dom_dominates(dom, exit_bid, ob)) {
                        lo_ok = false;
                        break;
                    }
                    bool seen = false;
                    for (uint32_t q = 0u; q < n_lo; ++q) {
                        if (lo_vals[q] == uv) { seen = true; break; }
                    }
                    if (!seen) {
                        uint32_t match_pk = UINT32_MAX;
                        for (uint32_t pk = 0u; pk < blk->params.len; ++pk) {
                            PirOperand bop = term->targets[back_ti].args[pk];
                            if (bop.kind == PIR_OPER_VAL && bop.u.val == uv) {
                                match_pk = pk;
                                break;
                            }
                        }
                        if (match_pk == UINT32_MAX || n_lo >= MAX_SZ_PARAMS) {
                            lo_ok = false;
                            break;
                        }
                        lo_vals[n_lo] = uv;
                        lo_pk[n_lo]   = match_pk;
                        n_lo++;
                    }
                }
                uint32_t nt = pir_inst_target_count(ins);
                for (uint32_t ti = 0u; ti < nt && lo_ok; ++ti) {
                    const PirBranchTarget *bt = pir_inst_target_const(ins, ti);
                    for (uint32_t ai = 0u; ai < bt->arg_count && lo_ok; ++ai) {
                        if (bt->args[ai].kind != PIR_OPER_VAL) continue;
                        PirValueId uv = bt->args[ai].u.val;
                        if (uv >= scan_nvals || fn->values.data[uv].def_block != b) continue;
                        if (!cfg->reachable[ob] || !dom ||
                            !pir_dom_dominates(dom, b, exit_bid) ||
                            !pir_dom_dominates(dom, exit_bid, ob)) {
                            lo_ok = false;
                            break;
                        }
                        bool seen = false;
                        for (uint32_t q = 0u; q < n_lo; ++q) {
                            if (lo_vals[q] == uv) { seen = true; break; }
                        }
                        if (!seen) {
                            uint32_t match_pk = UINT32_MAX;
                            for (uint32_t pk = 0u; pk < blk->params.len; ++pk) {
                                PirOperand bop = term->targets[back_ti].args[pk];
                                if (bop.kind == PIR_OPER_VAL && bop.u.val == uv) {
                                    match_pk = pk;
                                    break;
                                }
                            }
                            if (match_pk == UINT32_MAX || n_lo >= MAX_SZ_PARAMS) {
                                lo_ok = false;
                                break;
                            }
                            lo_vals[n_lo] = uv;
                            lo_pk[n_lo]   = match_pk;
                            n_lo++;
                        }
                    }
                }
            }
        }
        if (!lo_ok) return false;
    }

    /* Verify every exit argument is either loop-invariant or matches a back-edge arg. */
    uint32_t exit_argc = term->targets[exit_ti].arg_count;
    uint32_t exit_cap  = exit_argc + n_lo + MAX_SZ_PARAMS;
    uint32_t *exit_src = exit_cap > 0u ? (uint32_t *)malloc(exit_cap * sizeof(uint32_t)) : NULL;
    PirOperand *exit_args_snap = exit_cap > 0u
        ? (PirOperand *)malloc(exit_cap * sizeof(PirOperand)) : NULL;
    if (exit_cap > 0u && (!exit_src || !exit_args_snap)) abort();
    for (uint32_t ei = 0u; ei < exit_argc; ++ei) {
        PirOperand ea = term->targets[exit_ti].args[ei];
        exit_args_snap[ei] = ea;
        if (unroll_op_is_loop_inv(fn, b, ea)) {
            exit_src[ei] = UINT32_MAX;
        } else {
            uint32_t found = UINT32_MAX;
            for (uint32_t pk = 0u; pk < blk->params.len; ++pk) {
                if (pir_operand_eq_exact(ea, term->targets[back_ti].args[pk])) {
                    found = pk;
                    break;
                }
            }
            if (found == UINT32_MAX) {
                free(exit_src);
                free(exit_args_snap);
                return false;
            }
            exit_src[ei] = found;
        }
    }

    /* Materialize LCSSA block params for any live-out back-edge values used outside b. */
    if (n_lo > 0u) {
        uint32_t orig_nblks_lo = fn->blocks.len;
        if (cfg->preds[exit_bid].len == 1u && cfg->preds[exit_bid].data[0] == b) {
            PirValueId lcssa_p[MAX_SZ_PARAMS];
            for (uint32_t q = 0u; q < n_lo; ++q) {
                PirType vty = fn->values.data[lo_vals[q]].type;
                uint32_t pidx = fn->blocks.data[exit_bid].params.len;
                lcssa_p[q] = pir_fn_new_val(mod, fn, "sz_lo", vty, exit_bid, PIR_INVALID_ID, pidx);
                PIR_VEC_PUSH(&fn->blocks.data[exit_bid].params, lcssa_p[q]);
                exit_src[exit_argc + q]       = lo_pk[q];
                exit_args_snap[exit_argc + q] = pir_op_val(lo_vals[q], vty);
            }
            PirInst *tmut = &fn->insts.data[term_id];
            PirOperand *na = pir_alloc_ops(mod, exit_argc + n_lo);
            if (exit_argc > 0u && tmut->targets[exit_ti].args) {
                memcpy(na, tmut->targets[exit_ti].args, (size_t)exit_argc * sizeof(PirOperand));
            }
            for (uint32_t q = 0u; q < n_lo; ++q) {
                na[exit_argc + q] = exit_args_snap[exit_argc + q];
            }
            tmut->targets[exit_ti].args      = na;
            tmut->targets[exit_ti].arg_count = exit_argc + n_lo;
            exit_argc += n_lo;
            for (uint32_t ob = 0u; ob < orig_nblks_lo; ++ob) {
                if (ob == b) continue;
                for (uint32_t q = 0u; q < n_lo; ++q) {
                    pir_block_replace_val(fn, ob, lo_vals[q], lcssa_p[q]);
                }
            }
        } else {
            uint32_t   lp_pk[MAX_SZ_PARAMS];
            PirOperand lp_in[MAX_SZ_PARAMS];
            uint32_t   n_lp = 0u;
            for (uint32_t q = 0u; q < n_lo; ++q) {
                PirType vty = fn->values.data[lo_vals[q]].type;
                lp_pk[n_lp] = lo_pk[q];
                lp_in[n_lp] = pir_op_val(lo_vals[q], vty);
                n_lp++;
            }
            for (uint32_t ei = 0u; ei < exit_argc; ++ei) {
                if (exit_src[ei] == UINT32_MAX) continue;
                bool dup_pk = false;
                for (uint32_t q = 0u; q < n_lp; ++q) {
                    if (lp_pk[q] == exit_src[ei]) { dup_pk = true; break; }
                }
                if (!dup_pk) {
                    lp_pk[n_lp] = exit_src[ei];
                    lp_in[n_lp] = exit_args_snap[ei];
                    n_lp++;
                }
            }
            uint32_t tline = fn->insts.data[term_id].src_line;
            uint32_t tloc  = fn->insts.data[term_id].loc_idx;
            PirBlockId lcssa_bid = pir_fn_new_block(mod, fn, "sz_lcssa", tline);
            PirValueId lcssa_p[MAX_SZ_PARAMS];
            for (uint32_t q = 0u; q < n_lp; ++q) {
                PirType vty = fn->values.data[fn->blocks.data[b].params.data[lp_pk[q]]].type;
                lcssa_p[q] = pir_fn_new_val(mod, fn, "sz_lo", vty, lcssa_bid, PIR_INVALID_ID, q);
                PIR_VEC_PUSH(&fn->blocks.data[lcssa_bid].params, lcssa_p[q]);
            }
            PirInst lj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), tline, tloc);
            lj.targets[0].target    = exit_bid;
            lj.targets[0].arg_count = exit_argc;
            if (exit_argc > 0u) {
                lj.targets[0].args = pir_alloc_ops(mod, exit_argc);
                for (uint32_t ei = 0u; ei < exit_argc; ++ei) {
                    if (exit_src[ei] == UINT32_MAX) {
                        lj.targets[0].args[ei] = exit_args_snap[ei];
                    } else {
                        for (uint32_t q = 0u; q < n_lp; ++q) {
                            if (lp_pk[q] == exit_src[ei]) {
                                lj.targets[0].args[ei] =
                                    pir_op_val(lcssa_p[q], fn->values.data[lcssa_p[q]].type);
                                break;
                            }
                        }
                    }
                }
            }
            pir_fn_append_inst(fn, &fn->blocks.data[lcssa_bid].insts, lj);

            for (uint32_t ob = 0u; ob < orig_nblks_lo; ++ob) {
                if (ob == b) continue;
                for (uint32_t q = 0u; q < n_lo; ++q) {
                    pir_block_replace_val(fn, ob, lo_vals[q], lcssa_p[q]);
                }
            }
            PirInst *tmut = &fn->insts.data[term_id];
            tmut->targets[exit_ti].target    = lcssa_bid;
            tmut->targets[exit_ti].arg_count = n_lp;
            tmut->targets[exit_ti].args      = pir_alloc_ops(mod, n_lp);
            for (uint32_t q = 0u; q < n_lp; ++q) {
                tmut->targets[exit_ti].args[q] = lp_in[q];
                exit_src[q]       = lp_pk[q];
                exit_args_snap[q] = lp_in[q];
            }
            exit_bid  = lcssa_bid;
            exit_argc = n_lp;
        }
        blk  = &fn->blocks.data[b];
        term = &fn->insts.data[term_id];
    }

    /* Snapshot loop metadata before adding blocks/values/instructions. */
    uint32_t nparams    = blk->params.len;
    uint32_t orig_nvals = fn->values.len;
    PirValueId b_params[MAX_SZ_PARAMS];
    PirType    b_ptypes[MAX_SZ_PARAMS];
    PirOperand back_args[MAX_SZ_PARAMS];
    for (uint32_t k = 0u; k < nparams; ++k) {
        b_params[k]  = blk->params.data[k];
        b_ptypes[k]  = fn->values.data[b_params[k]].type;
        back_args[k] = term->targets[back_ti].args[k];
        if (back_args[k].kind == PIR_OPER_IMM_INT) back_args[k].type = b_ptypes[k];
    }
    PirInstId body_iids[MAX_SZ_BODY];
    for (uint32_t j = 0u; j < body_len; ++j) body_iids[j] = blk->insts.data[j];
    uint32_t term_line = term->src_line;
    uint32_t term_loc  = term->loc_idx;

    /* Omit cloning the dead latch compare in the 4x body when cond_v is only used by term. */
    bool skip_cmp = true;
    for (uint32_t j = 0u; j < body_len && skip_cmp; ++j) {
        const PirInst *jins = &fn->insts.data[body_iids[j]];
        if (!pir_inst_is_dbg(jins) && pir_inst_uses_val(jins, cond_v)) {
            skip_cmp = false;
        }
    }
    for (uint32_t k = 0u; k < nparams && skip_cmp; ++k) {
        if (back_args[k].kind == PIR_OPER_VAL && back_args[k].u.val == cond_v) {
            skip_cmp = false;
        }
    }
    for (uint32_t ei = 0u; ei < exit_argc && skip_cmp; ++ei) {
        if (exit_args_snap[ei].kind == PIR_OPER_VAL && exit_args_snap[ei].u.val == cond_v) {
            skip_cmp = false;
        }
    }

    PirType i8_ty  = pir_type_scalar(PIR_SCALAR_I8);
    PirType i32_ty = pir_type_scalar(PIR_SCALAR_I32);
    PirType i64_ty = pir_type_scalar(PIR_SCALAR_I64);

    /* Detect i32/u32 index IVs used exclusively for 64-bit pointer indexing (zext.i64 /
     * sext.i64 / ptr_add.i32) and pointer IVs stepped by constant ptr_add, so shzu4x_b
     * widens non-wrapping i32 indices to i64 (guarded in shzu_grd_b when init is runtime)
     * and computes parallel offsets without per-step uxtw/sxtw or serial chains. */
    bool can_widen_i32 = (target == NULL ||
                          (target->ptr_bytes == 8u && target->caps.max_int_bits >= 64u));
    bool       widen_pk[MAX_SZ_PARAMS];
    bool       widen_is_zext[MAX_SZ_PARAMS];
    bool       widen_need_guard[MAX_SZ_PARAMS];
    int64_t    widen_step[MAX_SZ_PARAMS];
    PirInstId  widen_step_id[MAX_SZ_PARAMS];
    PirValueId widen_next_v[MAX_SZ_PARAMS];
    PirInstId  ptr_iv_step_id[MAX_SZ_PARAMS];
    int64_t    ptr_iv_stride[MAX_SZ_PARAMS];
    PirType    ptr_iv_idx_ty[MAX_SZ_PARAMS];
    PirType    u_ptypes[MAX_SZ_PARAMS];
    for (uint32_t k = 0u; k < nparams; ++k) {
        widen_pk[k]         = false;
        widen_is_zext[k]    = false;
        widen_need_guard[k] = false;
        widen_step[k]       = 0;
        widen_step_id[k]    = PIR_INVALID_ID;
        widen_next_v[k]     = PIR_INVALID_ID;
        ptr_iv_step_id[k]   = PIR_INVALID_ID;
        ptr_iv_stride[k]    = 0;
        ptr_iv_idx_ty[k]    = i64_ty;
        u_ptypes[k]         = b_ptypes[k];
    }

    for (uint32_t pk = 0u; pk < nparams; ++pk) {
        if (pk == x_pk) continue;
        if (back_args[pk].kind != PIR_OPER_VAL || back_args[pk].u.val >= orig_nvals) continue;
        PirValueId iv_v = b_params[pk];
        PirValueId nv   = back_args[pk].u.val;
        if (nv == iv_v || fn->values.data[nv].def_block != b) continue;
        PirInstId sid = fn->values.data[nv].def_inst;
        if (sid == PIR_INVALID_ID) continue;
        const PirInst *st = &fn->insts.data[sid];
        if ((st->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u) continue;
        if (st->results[0] != nv || st->results[1] != PIR_INVALID_ID) continue;

        /* Pointer IV stepped by constant ptr_add(p, stride). */
        if (b_ptypes[pk].kind == PIR_TYPE_SCALAR && b_ptypes[pk].u.scalar == PIR_SCALAR_PTR &&
            st->op == PIR_OP_PTR_ADD && st->operand_count == 2u &&
            st->operands[0].kind == PIR_OPER_VAL && st->operands[0].u.val == iv_v) {
            uint32_t pbits = pir_scalar_int_bits(st->ty);
            uint64_t raw_s = 0u;
            if ((pbits == 32u || pbits == 64u) && pir_op_const_int(fn, st->operands[1], &raw_s)) {
                int64_t ps = pir_sext_bits(raw_s, pbits);
                if (ps != 0 && ps >= -4096 && ps <= 4096) {
                    ptr_iv_step_id[pk] = sid;
                    ptr_iv_stride[pk]  = ps;
                    ptr_iv_idx_ty[pk]  = st->ty;
                }
            }
            continue;
        }

        if (!can_widen_i32 || pir_scalar_int_bits(b_ptypes[pk]) != 32u) continue;
        if ((st->op != PIR_OP_ADD && st->op != PIR_OP_SUB) ||
            st->operand_count != 2u || !pir_type_eq(st->ty, i32_ty)) {
            continue;
        }
        int64_t step = 0;
        bool step_ok = false;
        if (st->op == PIR_OP_ADD) {
            uint64_t su = 0u;
            if (st->operands[0].kind == PIR_OPER_VAL && st->operands[0].u.val == iv_v &&
                pir_op_const_int(fn, st->operands[1], &su)) {
                step = pir_sext_bits(su & UINT64_C(0xFFFFFFFF), 32u);
                step_ok = true;
            } else if (st->operands[1].kind == PIR_OPER_VAL && st->operands[1].u.val == iv_v &&
                       pir_op_const_int(fn, st->operands[0], &su)) {
                step = pir_sext_bits(su & UINT64_C(0xFFFFFFFF), 32u);
                step_ok = true;
            }
        } else {
            uint64_t su = 0u;
            if (st->operands[0].kind == PIR_OPER_VAL && st->operands[0].u.val == iv_v &&
                pir_op_const_int(fn, st->operands[1], &su)) {
                int64_t ss = pir_sext_bits(su & UINT64_C(0xFFFFFFFF), 32u);
                if (ss != INT64_MIN) {
                    step = -ss;
                    step_ok = true;
                }
            }
        }
        if (!step_ok || step == 0 || step < -16 || step > 16) continue;
        if (cond_v == iv_v || cond_v == nv) continue;

        bool uses_zext  = false;
        bool uses_sext  = false;
        bool uses_other = false;
        for (uint32_t ok = 0u; ok < nparams && !uses_other; ++ok) {
            if (ok == pk) continue;
            if (back_args[ok].kind == PIR_OPER_VAL &&
                (back_args[ok].u.val == iv_v || back_args[ok].u.val == nv)) {
                uses_other = true;
            }
        }
        for (uint32_t j = 0u; j < body_len && !uses_other; ++j) {
            PirInstId jiid = body_iids[j];
            if (jiid == sid) continue;
            const PirInst *jins = &fn->insts.data[jiid];
            if (pir_inst_is_dbg(jins)) continue;
            if (!pir_inst_uses_val(jins, iv_v) && !pir_inst_uses_val(jins, nv)) continue;
            if (jins->op == PIR_OP_ZEXT && jins->operand_count == 1u &&
                pir_type_eq(jins->ty, i64_ty) &&
                jins->results[0] != PIR_INVALID_ID && jins->results[1] == PIR_INVALID_ID &&
                jins->operands[0].kind == PIR_OPER_VAL &&
                (jins->operands[0].u.val == iv_v || jins->operands[0].u.val == nv)) {
                uses_zext = true;
            } else if (jins->op == PIR_OP_SEXT && jins->operand_count == 1u &&
                       pir_type_eq(jins->ty, i64_ty) &&
                       jins->results[0] != PIR_INVALID_ID && jins->results[1] == PIR_INVALID_ID &&
                       jins->operands[0].kind == PIR_OPER_VAL &&
                       (jins->operands[0].u.val == iv_v || jins->operands[0].u.val == nv)) {
                uses_sext = true;
            } else if (jins->op == PIR_OP_PTR_ADD && jins->operand_count == 2u &&
                       pir_type_eq(jins->ty, i32_ty) &&
                       jins->results[0] != PIR_INVALID_ID && jins->results[1] == PIR_INVALID_ID &&
                       jins->operands[1].kind == PIR_OPER_VAL &&
                       (jins->operands[1].u.val == iv_v || jins->operands[1].u.val == nv) &&
                       !(jins->operands[0].kind == PIR_OPER_VAL &&
                         (jins->operands[0].u.val == iv_v || jins->operands[0].u.val == nv))) {
                uses_sext = true;
            } else {
                uses_other = true;
            }
        }
        if (uses_other || uses_zext == uses_sext) continue;

        /* Check whether all external entries statically guarantee no 32-bit wrap over <= cbits
         * shift-until-zero iterations; if not, guard the bound in shzu_grd_b. */
        uint64_t step_abs = (step > 0) ? (uint64_t)step : (uint64_t)(-step);
        uint64_t max_mag  = (uint64_t)cbits * step_abs;
        bool all_ext_safe = true;
        for (uint32_t pi = 0u; pi < cfg->preds[b].len && all_ext_safe; ++pi) {
            PirBlockId p = cfg->preds[b].data[pi];
            if (p == b) continue;
            const PirBlock *pblk = &fn->blocks.data[p];
            const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
            uint32_t nt = pir_inst_target_count(pt);
            for (uint32_t ti = 0u; ti < nt && all_ext_safe; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(pt, ti);
                if (bt->target != b) continue;
                uint64_t ic = 0u;
                if (!pir_op_const_int(fn, bt->args[pk], &ic)) {
                    all_ext_safe = false;
                    break;
                }
                uint32_t iu = (uint32_t)(ic & UINT64_C(0xFFFFFFFF));
                if (uses_zext) {
                    if (step > 0) {
                        if ((uint64_t)iu > (uint64_t)UINT32_MAX - max_mag) all_ext_safe = false;
                    } else {
                        if ((uint64_t)iu < max_mag) all_ext_safe = false;
                    }
                } else {
                    int64_t is = pir_sext_bits((uint64_t)iu, 32u);
                    if (step > 0) {
                        if (is > (int64_t)INT32_MAX - (int64_t)max_mag) all_ext_safe = false;
                    } else {
                        if (is < (int64_t)INT32_MIN + (int64_t)max_mag) all_ext_safe = false;
                    }
                }
            }
        }

        widen_pk[pk]         = true;
        widen_is_zext[pk]    = uses_zext;
        widen_need_guard[pk] = !all_ext_safe;
        widen_step[pk]       = step;
        widen_step_id[pk]    = sid;
        widen_next_v[pk]     = nv;
        u_ptypes[pk]         = i64_ty;
    }

    char gname[48], uname[48], ename[48];
    snprintf(gname, sizeof(gname), "shzu_grd_b%u", (unsigned)b);
    snprintf(uname, sizeof(uname), "shzu4x_b%u",   (unsigned)b);
    snprintf(ename, sizeof(ename), "shzu_epi_b%u", (unsigned)b);
    PirBlockId guard_bid = pir_fn_new_block(mod, fn, gname, term_line);
    PirBlockId u_hdr     = pir_fn_new_block(mod, fn, uname, term_line);
    PirBlockId epi_guard = pir_fn_new_block(mod, fn, ename, term_line);

    PirValueId g_params[MAX_SZ_PARAMS];
    PirValueId u_params[MAX_SZ_PARAMS];
    PirValueId e_params[MAX_SZ_PARAMS];
    for (uint32_t k = 0u; k < nparams; ++k) {
        g_params[k] = pir_fn_new_val(mod, fn, "szg", b_ptypes[k], guard_bid, PIR_INVALID_ID, k);
        PIR_VEC_PUSH(&fn->blocks.data[guard_bid].params, g_params[k]);
        u_params[k] = pir_fn_new_val(mod, fn, "szu", u_ptypes[k], u_hdr, PIR_INVALID_ID, k);
        PIR_VEC_PUSH(&fn->blocks.data[u_hdr].params, u_params[k]);
        e_params[k] = pir_fn_new_val(mod, fn, "sze", u_ptypes[k], epi_guard, PIR_INVALID_ID, k);
        PIR_VEC_PUSH(&fn->blocks.data[epi_guard].params, e_params[k]);
    }

    /* 1. Redirect all external incoming edges into b to guard_bid (preserving edge args). */
    for (uint32_t p = 0u; p < pred_scan_nblks; ++p) {
        if (p == b || !cfg->reachable[p]) continue;
        PirBlock *pblk = &fn->blocks.data[p];
        if (pblk->insts.len == 0u) continue;
        PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
        uint32_t nt = pir_inst_target_count(pt);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBranchTarget *bt = pir_inst_target(pt, ti);
            if (bt->target == b) {
                bt->target = guard_bid;
            }
        }
    }

    /* 2. Populate guard_bid: if x >=u 8 (and any runtime widened IV no-wrap guard holds)
     *    enter 4x fast loop u_hdr, else original 1x loop b. */
    {
        PirValueId go_v = pir_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_GE_U, cmp_ty, i8_ty,
                                       PIR_FLAG_NONE, pir_op_val(g_params[x_pk], cmp_ty),
                                       pir_op_imm_i(8u, false, cmp_ty),
                                       "sz_go", term_line, term_loc);
        PirOperand g_to_u[MAX_SZ_PARAMS];
        for (uint32_t k = 0u; k < nparams; ++k) {
            g_to_u[k] = pir_op_val(g_params[k], b_ptypes[k]);
            if (!widen_pk[k]) continue;
            if (widen_need_guard[k]) {
                uint64_t step_abs = (widen_step[k] > 0)
                    ? (uint64_t)widen_step[k] : (uint64_t)(-widen_step[k]);
                uint64_t max_mag  = (uint64_t)cbits * step_abs;
                PirOpcode gop;
                uint64_t  glim;
                if (widen_is_zext[k]) {
                    gop  = (widen_step[k] > 0) ? PIR_OP_CMP_LE_U : PIR_OP_CMP_GE_U;
                    glim = (widen_step[k] > 0) ? ((uint64_t)UINT32_MAX - max_mag) : max_mag;
                } else {
                    gop  = (widen_step[k] > 0) ? PIR_OP_CMP_LE_S : PIR_OP_CMP_GE_S;
                    int32_t slim = (widen_step[k] > 0)
                        ? (int32_t)((int64_t)INT32_MAX - (int64_t)max_mag)
                        : (int32_t)((int64_t)INT32_MIN + (int64_t)max_mag);
                    glim = (uint64_t)(uint32_t)slim;
                }
                PirValueId wk_v = pir_emit_bin(mod, fn, guard_bid, gop, i32_ty, i8_ty,
                                               PIR_FLAG_NONE, pir_op_val(g_params[k], i32_ty),
                                               pir_op_imm_i(glim, false, i32_ty),
                                               "sz_wg", term_line, term_loc);
                go_v = pir_emit_bin(mod, fn, guard_bid, PIR_OP_AND, i8_ty, i8_ty, PIR_FLAG_NONE,
                                    pir_op_val(go_v, i8_ty), pir_op_val(wk_v, i8_ty),
                                    "sz_ga", term_line, term_loc);
            }
            PirValueId wv = pir_emit_un(mod, fn, guard_bid,
                                        widen_is_zext[k] ? PIR_OP_ZEXT : PIR_OP_SEXT,
                                        i64_ty, i64_ty, pir_op_val(g_params[k], i32_ty),
                                        "sz_wi", term_line, term_loc);
            g_to_u[k] = pir_op_val(wv, i64_ty);
        }
        PirInst gbr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID),
                                    term_line, term_loc);
        gbr.operand_count        = 1u;
        gbr.operands             = pir_alloc_ops(mod, 1u);
        gbr.operands[0]          = pir_op_val(go_v, i8_ty);
        gbr.targets[0].target    = u_hdr;
        gbr.targets[0].arg_count = nparams;
        gbr.targets[0].args      = pir_alloc_ops(mod, nparams);
        gbr.targets[1].target    = b;
        gbr.targets[1].arg_count = nparams;
        gbr.targets[1].args      = pir_alloc_ops(mod, nparams);
        for (uint32_t k = 0u; k < nparams; ++k) {
            gbr.targets[0].args[k] = g_to_u[k];
            gbr.targets[1].args[k] = pir_op_val(g_params[k], b_ptypes[k]);
        }
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, gbr);
    }

    /* 3. Populate u_hdr with 4 chained copies of b's body, using direct parallel shifts
     *    x_{t+1} = shr(x0, t+1) and widened 64-bit / pointer IV offsets so GVN/LICM/isel
     *    eliminate per-iteration uxtw/sxtw and fold indexed addresses into base+disp. */
    PirValueId *vmap = (PirValueId *)malloc((orig_nvals > 0u ? orig_nvals : 1u) *
                                            sizeof(PirValueId));
    if (!vmap) abort();
    PirOperand cur_args[MAX_SZ_PARAMS];
    for (uint32_t k = 0u; k < nparams; ++k) {
        cur_args[k] = pir_op_val(u_params[k], u_ptypes[k]);
    }

    for (uint32_t t = 0u; t < 4u; ++t) {
        for (uint32_t v = 0u; v < orig_nvals; ++v) vmap[v] = PIR_INVALID_ID;
        for (uint32_t k = 0u; k < nparams; ++k) {
            if (cur_args[k].kind == PIR_OPER_VAL) {
                vmap[b_params[k]] = cur_args[k].u.val;
            } else {
                vmap[b_params[k]] = pir_emit_materialize_op(
                    mod, fn, u_hdr, &fn->blocks.data[u_hdr].insts,
                    PIR_INVALID_ID, "sz_p", u_ptypes[k], cur_args[k],
                    term_line, term_loc);
            }
        }
        for (uint32_t j = 0u; j < body_len; ++j) {
            PirInstId orig_iid = body_iids[j];
            if (skip_cmp && orig_iid == cmp_id) continue;
            PirInst orig = fn->insts.data[orig_iid];

            if (orig_iid == x_step_id && orig.results[0] != PIR_INVALID_ID &&
                orig.results[0] < orig_nvals) {
                PirValueId nrv = pir_emit_bin(mod, fn, u_hdr, PIR_OP_SHR, cmp_ty, cmp_ty,
                                              PIR_FLAG_NONE,
                                              pir_op_val(u_params[x_pk], cmp_ty),
                                              pir_op_imm_i((uint64_t)(t + 1u), false, cmp_ty),
                                              "sz_x", orig.src_line, orig.loc_idx);
                vmap[orig.results[0]] = nrv;
                continue;
            }

            /* Parallel widened 64-bit IV step or parallel pointer IV step. */
            bool handled_iv = false;
            for (uint32_t pk = 0u; pk < nparams; ++pk) {
                if (widen_pk[pk] && orig_iid == widen_step_id[pk] &&
                    orig.results[0] != PIR_INVALID_ID && orig.results[0] < orig_nvals) {
                    int64_t delta = widen_step[pk] * (int64_t)(t + 1u);
                    PirOpcode aop = (delta >= 0) ? PIR_OP_ADD : PIR_OP_SUB;
                    uint64_t  mag = (delta >= 0) ? (uint64_t)delta : (uint64_t)(-delta);
                    uint32_t  wfl = widen_is_zext[pk]
                        ? (PIR_FLAG_UNSAFE_S | PIR_FLAG_UNSAFE_U) : PIR_FLAG_UNSAFE_S;
                    PirValueId nrv = pir_emit_bin(mod, fn, u_hdr, aop, i64_ty, i64_ty, wfl,
                                                  pir_op_val(u_params[pk], i64_ty),
                                                  pir_op_imm_i(mag, false, i64_ty),
                                                  "sz_wiv", orig.src_line, orig.loc_idx);
                    vmap[orig.results[0]] = nrv;
                    handled_iv = true;
                    break;
                }
                if (ptr_iv_step_id[pk] != PIR_INVALID_ID && orig_iid == ptr_iv_step_id[pk] &&
                    orig.results[0] != PIR_INVALID_ID && orig.results[0] < orig_nvals) {
                    int64_t pdelta = ptr_iv_stride[pk] * (int64_t)(t + 1u);
                    PirOperand poff = (pdelta < 0)
                        ? pir_op_imm_i((uint64_t)(-pdelta), true, ptr_iv_idx_ty[pk])
                        : pir_op_imm_i((uint64_t)pdelta, false, ptr_iv_idx_ty[pk]);
                    PirValueId nrv = pir_emit_bin(mod, fn, u_hdr, PIR_OP_PTR_ADD,
                                                  ptr_iv_idx_ty[pk], b_ptypes[pk], PIR_FLAG_NONE,
                                                  pir_op_val(u_params[pk], b_ptypes[pk]), poff,
                                                  "sz_piv", orig.src_line, orig.loc_idx);
                    vmap[orig.results[0]] = nrv;
                    handled_iv = true;
                    break;
                }
            }
            if (handled_iv) continue;

            /* Elide zext.i64 / sext.i64 and upgrade ptr_add.i32 for widened i32 IVs. */
            if ((orig.op == PIR_OP_ZEXT || orig.op == PIR_OP_SEXT) &&
                orig.operand_count == 1u && orig.operands[0].kind == PIR_OPER_VAL &&
                orig.results[0] != PIR_INVALID_ID && orig.results[0] < orig_nvals) {
                PirValueId sv = orig.operands[0].u.val;
                bool elided = false;
                for (uint32_t pk = 0u; pk < nparams; ++pk) {
                    if (widen_pk[pk] && (sv == b_params[pk] || sv == widen_next_v[pk]) &&
                        vmap[sv] != PIR_INVALID_ID) {
                        vmap[orig.results[0]] = vmap[sv];
                        elided = true;
                        break;
                    }
                }
                if (elided) continue;
            }
            if (orig.op == PIR_OP_PTR_ADD && orig.operand_count == 2u &&
                pir_type_eq(orig.ty, i32_ty) && orig.operands[1].kind == PIR_OPER_VAL &&
                orig.results[0] != PIR_INVALID_ID && orig.results[0] < orig_nvals) {
                PirValueId iv_op = orig.operands[1].u.val;
                bool upgraded = false;
                for (uint32_t pk = 0u; pk < nparams; ++pk) {
                    if (widen_pk[pk] && (iv_op == b_params[pk] || iv_op == widen_next_v[pk]) &&
                        vmap[iv_op] != PIR_INVALID_ID) {
                        PirOperand base_op = unroll_remap_op(orig.operands[0], vmap, orig_nvals);
                        PirType res_pty = fn->values.data[orig.results[0]].type;
                        PirValueId nrv = pir_emit_bin(mod, fn, u_hdr, PIR_OP_PTR_ADD,
                                                      i64_ty, res_pty, orig.flags,
                                                      base_op, pir_op_val(vmap[iv_op], i64_ty),
                                                      "sz_pa", orig.src_line, orig.loc_idx);
                        vmap[orig.results[0]] = nrv;
                        upgraded = true;
                        break;
                    }
                }
                if (upgraded) continue;
            }

            if (pir_inst_is_dbg(&orig) && orig.operand_count >= 1u &&
                orig.operands[0].kind == PIR_OPER_VAL &&
                orig.operands[0].u.val < orig_nvals) {
                PirValueId dv = orig.operands[0].u.val;
                if (fn->values.data[dv].def_block == b && vmap[dv] == PIR_INVALID_ID) {
                    continue;
                }
                bool dbg_widened = false;
                for (uint32_t pk = 0u; pk < nparams; ++pk) {
                    if (widen_pk[pk] && (dv == b_params[pk] || dv == widen_next_v[pk])) {
                        dbg_widened = true;
                        break;
                    }
                }
                if (dbg_widened) continue;
            }

            PirInst ni = pir_clone_inst_remapped(mod, fn, u_hdr, &orig,
                                                 vmap, orig_nvals, NULL, 0u, "sz");
            pir_fn_append_inst(fn, &fn->blocks.data[u_hdr].insts, ni);
        }
        for (uint32_t k = 0u; k < nparams; ++k) {
            if (widen_pk[k]) {
                cur_args[k] = pir_op_val(vmap[widen_next_v[k]], i64_ty);
            } else {
                cur_args[k] = unroll_remap_op(back_args[k], vmap, orig_nvals);
            }
        }
    }
    free(vmap);

    /* Latch of u_hdr: loop back while x4 >=u 8, else branch to epi_guard. */
    {
        PirValueId cu_v = pir_emit_bin(mod, fn, u_hdr, PIR_OP_CMP_GE_U, cmp_ty, i8_ty,
                                       PIR_FLAG_NONE, cur_args[x_pk],
                                       pir_op_imm_i(8u, false, cmp_ty),
                                       "sz_cu", term_line, term_loc);
        PirInst ubr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID),
                                    term_line, term_loc);
        ubr.operand_count        = 1u;
        ubr.operands             = pir_alloc_ops(mod, 1u);
        ubr.operands[0]          = pir_op_val(cu_v, i8_ty);
        ubr.targets[0].target    = u_hdr;
        ubr.targets[0].arg_count = nparams;
        ubr.targets[0].args      = pir_alloc_ops(mod, nparams);
        ubr.targets[1].target    = epi_guard;
        ubr.targets[1].arg_count = nparams;
        ubr.targets[1].args      = pir_alloc_ops(mod, nparams);
        for (uint32_t k = 0u; k < nparams; ++k) {
            ubr.targets[0].args[k] = cur_args[k];
            ubr.targets[1].args[k] = cur_args[k];
        }
        pir_fn_append_inst(fn, &fn->blocks.data[u_hdr].insts, ubr);
    }

    /* 4. Populate epi_guard: if x4 != 0 enter 1x tail loop b, else exit straight to exit_bid. */
    {
        PirOperand e_out[MAX_SZ_PARAMS];
        for (uint32_t k = 0u; k < nparams; ++k) {
            if (widen_pk[k]) {
                PirValueId tr_v = pir_emit_un(mod, fn, epi_guard, PIR_OP_TRUNC, i32_ty, i32_ty,
                                              pir_op_val(e_params[k], i64_ty),
                                              "sz_tr", term_line, term_loc);
                e_out[k] = pir_op_val(tr_v, i32_ty);
            } else {
                e_out[k] = pir_op_val(e_params[k], b_ptypes[k]);
            }
        }
        PirValueId ec_v = pir_emit_bin(mod, fn, epi_guard, PIR_OP_CMP_NE, cmp_ty, i8_ty,
                                       PIR_FLAG_NONE, pir_op_val(e_params[x_pk], cmp_ty),
                                       pir_op_imm_i(0u, false, cmp_ty),
                                       "sz_ec", term_line, term_loc);
        PirInst ebr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID),
                                    term_line, term_loc);
        ebr.operand_count        = 1u;
        ebr.operands             = pir_alloc_ops(mod, 1u);
        ebr.operands[0]          = pir_op_val(ec_v, i8_ty);
        ebr.targets[0].target    = b;
        ebr.targets[0].arg_count = nparams;
        ebr.targets[0].args      = pir_alloc_ops(mod, nparams);
        for (uint32_t k = 0u; k < nparams; ++k) {
            ebr.targets[0].args[k] = e_out[k];
        }
        ebr.targets[1].target    = exit_bid;
        ebr.targets[1].arg_count = exit_argc;
        if (exit_argc > 0u) {
            ebr.targets[1].args = pir_alloc_ops(mod, exit_argc);
            for (uint32_t ei = 0u; ei < exit_argc; ++ei) {
                if (exit_src[ei] != UINT32_MAX) {
                    uint32_t pk = exit_src[ei];
                    ebr.targets[1].args[ei] = e_out[pk];
                } else {
                    ebr.targets[1].args[ei] = exit_args_snap[ei];
                }
            }
        }
        pir_fn_append_inst(fn, &fn->blocks.data[epi_guard].insts, ebr);
    }

    free(exit_src);
    free(exit_args_snap);
    return true;
}

static bool scfg_has_self_loop_br(const PirFunction *fn) {
    for (uint32_t b = 1u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->params.len == 0u || blk->insts.len < 2u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        if (term->op == PIR_OP_BR &&
            ((term->targets[0].target == b) != (term->targets[1].target == b))) {
            return true;
        }
    }
    return false;
}

bool pir_opt_loop_unroll_partial(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (fn->blocks.len < 2u) return false;
    if (target && target->caps.max_int_bits > 0u && target->caps.max_int_bits <= 16u) {
        return false;
    }
    if (!scfg_has_self_loop_br(fn)) return false;
    uint32_t orig_nblks = fn->blocks.len;
    bool *done = (bool *)calloc(orig_nblks, sizeof(bool));
    if (!done) abort();

    bool any = false;
    for (uint32_t iter = 0u; iter < 32u; ++iter) {
        PirCfg cfg;
        PirDom dom;
        PirLoopInfo li;
        pir_cfg_build(&cfg, fn);
        pir_dom_build(&dom, &cfg);
        pir_loops_build(&li, &cfg, &dom);
        bool changed = false;
        for (uint32_t b = 1u; b < orig_nblks; ++b) {
            if (done[b]) continue;
            if (try_partial_unroll_block(mod, fn, &cfg, &dom, &li, target, b) ||
                try_partial_unroll_shift_zero_block(mod, fn, &cfg, &dom, target, b)) {
                done[b] = true;
                changed = true;
                any = true;
                break;
            }
        }
        pir_loops_destroy(&li);
        pir_dom_destroy(&dom);
        pir_cfg_destroy(&cfg);
        if (!changed) break;
    }
    free(done);
    if (any) {
        pir_fn_sanitize_dbg_refs(fn);
    }
    return any;
}

/* =========================================================================
 * Compact CRC-8/16/32 Bitwise Loop Idiom Optimizer
 * =========================================================================
 * Recognizes rotated 8-trip single-block bitwise CRC loops:
 *   MSB-first: crc = (crc & MSB) ? ((crc << 1) ^ P) : (crc << 1)
 *   LSB-first: crc = (crc & 1)   ? ((crc >> 1) ^ P) : (crc >> 1)
 * for widths W in {8, 16, 32} and lowers them without 256-entry lookup tables:
 *   1. Zero-table algebraic GF(2) shift-XOR reduction whenever exact in <= 4 taps:
 *        - MSB-first: deg(P) <= W - 4 && popcount(P) <= 4 (e.g., CRC-8 0x07, CRC-16 0x1021)
 *        - LSB-first: ctz(P) >= 3     && popcount(P) <= 4 (e.g., X.25/HDLC 0x8408)
 *   2. Deduplicated 16-entry nibble table (16/32/64 bytes .rodata) for all other
 *      polynomials (e.g., Modbus 0xA001, CRC-32 IEEE 0xEDB88320).
 */

static bool crc_unwrap_crc_src(const PirFunction *fn, PirValueId v, PirValueId crc_param,
                               uint32_t *out_mask_w) {
    *out_mask_w = 0u;
    for (int depth = 0; depth < 3; ++depth) {
        if (v == crc_param) {
            if (*out_mask_w == 0u) {
                *out_mask_w = pir_scalar_int_bits(fn->values.data[crc_param].type);
            }
            return true;
        }
        PirInstId did = fn->values.data[v].def_inst;
        if (did == PIR_INVALID_ID) return false;
        const PirInst *d = &fn->insts.data[did];
        if (d->op == PIR_OP_ZEXT && d->operand_count == 1u && d->operands[0].kind == PIR_OPER_VAL) {
            uint32_t sb = pir_scalar_int_bits(fn->values.data[d->operands[0].u.val].type);
            if (*out_mask_w == 0u || sb < *out_mask_w) *out_mask_w = sb;
            v = d->operands[0].u.val;
            continue;
        }
        if (d->op == PIR_OP_AND && d->operand_count == 2u) {
            uint64_t m = 0u;
            PirValueId inner = PIR_INVALID_ID;
            if (d->operands[0].kind == PIR_OPER_VAL && pir_op_const_int(fn, d->operands[1], &m)) {
                inner = d->operands[0].u.val;
            } else if (d->operands[1].kind == PIR_OPER_VAL && pir_op_const_int(fn, d->operands[0], &m)) {
                inner = d->operands[1].u.val;
            }
            uint32_t mw = (m == 0xFFu) ? 8u : (m == 0xFFFFu) ? 16u : (m == 0xFFFFFFFFu) ? 32u : 0u;
            if (mw != 0u && inner != PIR_INVALID_ID) {
                if (*out_mask_w == 0u || mw < *out_mask_w) *out_mask_w = mw;
                v = inner;
                continue;
            }
        }
        return false;
    }
    return false;
}

static const PirInst *crc_unwrap_mask_inst(const PirFunction *fn, PirValueId v,
                                           uint32_t *out_min_mask_w) {
    uint32_t min_mw = 0u;
    for (int depth = 0; depth < 3; ++depth) {
        PirInstId did = fn->values.data[v].def_inst;
        if (did == PIR_INVALID_ID) return NULL;
        const PirInst *d = &fn->insts.data[did];
        if (d->op == PIR_OP_TRUNC &&
            d->operand_count == 1u && d->operands[0].kind == PIR_OPER_VAL) {
            uint32_t mw = pir_scalar_int_bits(d->ty);
            if (mw != 0u && (min_mw == 0u || mw < min_mw)) min_mw = mw;
            v = d->operands[0].u.val;
            continue;
        }
        if (d->op == PIR_OP_ZEXT &&
            d->operand_count == 1u && d->operands[0].kind == PIR_OPER_VAL) {
            uint32_t mw = pir_scalar_int_bits(fn->values.data[d->operands[0].u.val].type);
            if (mw != 0u && (min_mw == 0u || mw < min_mw)) min_mw = mw;
            v = d->operands[0].u.val;
            continue;
        }
        if (d->op == PIR_OP_AND && d->operand_count == 2u) {
            uint64_t m = 0u;
            PirValueId inner = PIR_INVALID_ID;
            if (d->operands[0].kind == PIR_OPER_VAL && pir_op_const_int(fn, d->operands[1], &m)) {
                inner = d->operands[0].u.val;
            } else if (d->operands[1].kind == PIR_OPER_VAL && pir_op_const_int(fn, d->operands[0], &m)) {
                inner = d->operands[1].u.val;
            }
            uint32_t mw = (m == 0xFFu) ? 8u : (m == 0xFFFFu) ? 16u : (m == 0xFFFFFFFFu) ? 32u : 0u;
            if (mw != 0u && inner != PIR_INVALID_ID) {
                if (min_mw == 0u || mw < min_mw) min_mw = mw;
                v = inner;
                continue;
            }
        }
        if (out_min_mask_w) *out_min_mask_w = min_mw;
        return d;
    }
    return NULL;
}

static bool crc_op_bounded_u(const PirFunction *fn, PirOperand op, uint32_t w, int depth) {
    if (depth > 4 || w == 0u || w > 32u) return false;
    uint64_t lim = (w == 32u) ? UINT64_C(0xFFFFFFFF) : ((UINT64_C(1) << w) - 1u);
    uint64_t cv = 0u;
    if (pir_op_const_int(fn, op, &cv)) {
        return cv <= lim;
    }
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    uint32_t vbits = pir_scalar_int_bits(fn->values.data[op.u.val].type);
    if (vbits > 0u && vbits <= w) return true;
    PirInstId did = fn->values.data[op.u.val].def_inst;
    if (did == PIR_INVALID_ID) return false;
    const PirInst *d = &fn->insts.data[did];
    if (d->op == PIR_OP_ZEXT && d->operand_count == 1u) {
        uint32_t sb = pir_scalar_int_bits(d->operands[0].type);
        return sb > 0u && sb <= w;
    }
    if (d->op == PIR_OP_AND && d->operand_count == 2u) {
        uint64_t m = 0u;
        if ((pir_op_const_int(fn, d->operands[1], &m) && m <= lim) ||
            (pir_op_const_int(fn, d->operands[0], &m) && m <= lim)) {
            return true;
        }
    }
    if ((d->op == PIR_OP_XOR || d->op == PIR_OP_OR) && d->operand_count == 2u) {
        return crc_op_bounded_u(fn, d->operands[0], w, depth + 1) &&
               crc_op_bounded_u(fn, d->operands[1], w, depth + 1);
    }
    return false;
}

static bool crc_match_shift1(const PirFunction *fn, PirOperand op, PirValueId crc_param,
                             bool *out_refl, PirValueId *out_src_v, uint32_t *out_src_w,
                             uint32_t *out_mask_w) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    uint32_t mw = 0u;
    const PirInst *d = crc_unwrap_mask_inst(fn, op.u.val, &mw);
    if (!d) return false;
    /* Also accept Modula-2's (crc << 1) - (1 << W) form when matched with bounded crc >= 1<<(W-1). */
    if (d->op == PIR_OP_SUB && d->operand_count == 2u && d->operands[0].kind == PIR_OPER_VAL) {
        uint64_t subc = 0u;
        if (pir_op_const_int(fn, d->operands[1], &subc) &&
            (subc == 0x100u || subc == 0x10000u)) {
            uint32_t sw_sub = (subc == 0x100u) ? 8u : 16u;
            uint32_t inner_mw = 0u;
            const PirInst *sh = crc_unwrap_mask_inst(fn, d->operands[0].u.val, &inner_mw);
            uint64_t shc = 0u;
            uint32_t sw = 0u;
            if (sh && sh->op == PIR_OP_SHL && sh->operand_count == 2u &&
                sh->operands[0].kind == PIR_OPER_VAL &&
                pir_op_const_int(fn, sh->operands[1], &shc) && shc == 1u &&
                crc_unwrap_crc_src(fn, sh->operands[0].u.val, crc_param, &sw)) {
                *out_refl  = false;
                *out_src_v = sh->operands[0].u.val;
                *out_src_w = sw;
                if (out_mask_w) *out_mask_w = (mw != 0u && mw < sw_sub) ? mw : sw_sub;
                return true;
            }
        }
    }
    if ((d->op != PIR_OP_SHL && d->op != PIR_OP_SHR) || d->operand_count != 2u) return false;
    uint64_t sh = 0u;
    if (!pir_op_const_int(fn, d->operands[1], &sh) || sh != 1u) return false;
    if (d->operands[0].kind != PIR_OPER_VAL) return false;
    uint32_t sw = 0u;
    if (crc_unwrap_crc_src(fn, d->operands[0].u.val, crc_param, &sw)) {
        *out_refl  = (d->op == PIR_OP_SHR);
        *out_src_v = d->operands[0].u.val;
        *out_src_w = sw;
        if (out_mask_w) *out_mask_w = mw;
        return true;
    }
    /* Also accept (crc - (1 << (W-1))) << 1 for bounded MSB-first CRC step. */
    if (d->op == PIR_OP_SHL) {
        PirInstId sid = fn->values.data[d->operands[0].u.val].def_inst;
        if (sid != PIR_INVALID_ID) {
            const PirInst *si = &fn->insts.data[sid];
            uint64_t subc = 0u;
            if (si->op == PIR_OP_SUB && si->operand_count == 2u &&
                si->operands[0].kind == PIR_OPER_VAL &&
                pir_op_const_int(fn, si->operands[1], &subc) &&
                (subc == 0x80u || subc == 0x8000u) &&
                crc_unwrap_crc_src(fn, si->operands[0].u.val, crc_param, &sw)) {
                uint32_t sw_sub = (subc == 0x80u) ? 8u : 16u;
                *out_refl  = false;
                *out_src_v = si->operands[0].u.val;
                *out_src_w = sw;
                if (out_mask_w) *out_mask_w = (mw != 0u && mw < sw_sub) ? mw : sw_sub;
                return true;
            }
        }
    }
    return false;
}

static bool crc_match_xor_shift1(const PirFunction *fn, PirOperand op, PirValueId crc_param,
                                 bool want_refl, uint64_t *out_poly, PirValueId *out_sh_v,
                                 uint32_t *out_src_w, uint32_t *out_arm_mask_w,
                                 uint32_t *out_sh_mask_w) {
    if (op.kind != PIR_OPER_VAL || op.u.val >= fn->values.len) return false;
    uint32_t arm_mw = 0u;
    const PirInst *d = crc_unwrap_mask_inst(fn, op.u.val, &arm_mw);
    if (!d) return false;
    if (d->op != PIR_OP_XOR || d->operand_count != 2u) return false;
    for (int side = 0; side < 2; ++side) {
        uint64_t poly = 0u;
        if (!pir_op_const_int(fn, d->operands[1 - side], &poly)) continue;
        bool r = false;
        PirValueId sv = PIR_INVALID_ID;
        uint32_t sw = 0u, sh_mw = 0u;
        if (crc_match_shift1(fn, d->operands[side], crc_param, &r, &sv, &sw, &sh_mw) &&
            r == want_refl) {
            *out_poly       = poly;
            *out_sh_v       = (d->operands[side].kind == PIR_OPER_VAL) ? d->operands[side].u.val : PIR_INVALID_ID;
            *out_src_w      = sw;
            *out_arm_mask_w = arm_mw;
            *out_sh_mask_w  = sh_mw;
            return true;
        }
    }
    return false;
}

static bool crc_match_branchless_step(const PirFunction *fn, PirValueId crc_param,
                                      uint32_t cbits, uint32_t trunc_w, const PirInst *ci,
                                      uint32_t *out_w, uint32_t *out_poly, bool *out_refl) {
    if (ci->op != PIR_OP_XOR || ci->operand_count != 2u) return false;
    for (int side = 0; side < 2; ++side) {
        bool refl = false;
        PirValueId src_v = PIR_INVALID_ID;
        uint32_t src_w = 0u, sh_mw = 0u;
        if (!crc_match_shift1(fn, ci->operands[side], crc_param, &refl, &src_v, &src_w, &sh_mw)) {
            continue;
        }
        PirOperand rhs = ci->operands[1 - side];
        if (rhs.kind != PIR_OPER_VAL || rhs.u.val >= fn->values.len) continue;
        uint32_t and_mw = 0u;
        const PirInst *and_ins = crc_unwrap_mask_inst(fn, rhs.u.val, &and_mw);
        if (!and_ins || and_ins->op != PIR_OP_AND || and_ins->operand_count != 2u) continue;

        for (int aside = 0; aside < 2; ++aside) {
            uint64_t poly64 = 0u;
            if (!pir_op_const_int(fn, and_ins->operands[1 - aside], &poly64)) continue;
            PirOperand mask_op = and_ins->operands[aside];
            if (mask_op.kind != PIR_OPER_VAL || mask_op.u.val >= fn->values.len) continue;

            /* Unwrap optional SEXT/TRUNC/COPY (never ZEXT) to find sub(0, bit) or neg(bit). */
            PirValueId mv = mask_op.u.val;
            const PirInst *neg_ins = NULL;
            for (int d = 0; d < 3; ++d) {
                PirInstId nid = fn->values.data[mv].def_inst;
                if (nid == PIR_INVALID_ID) break;
                const PirInst *ni = &fn->insts.data[nid];
                if ((ni->op == PIR_OP_SEXT || ni->op == PIR_OP_TRUNC || ni->op == PIR_OP_COPY) &&
                    ni->operand_count == 1u && ni->operands[0].kind == PIR_OPER_VAL) {
                    mv = ni->operands[0].u.val;
                    continue;
                }
                neg_ins = ni;
                break;
            }
            if (!neg_ins) continue;

            PirValueId bit_v = PIR_INVALID_ID;
            uint64_t zc = 1u;
            if (neg_ins->op == PIR_OP_SUB && neg_ins->operand_count == 2u &&
                pir_op_const_int(fn, neg_ins->operands[0], &zc) && zc == 0u &&
                neg_ins->operands[1].kind == PIR_OPER_VAL) {
                bit_v = neg_ins->operands[1].u.val;
            } else if (neg_ins->op == PIR_OP_NEG && neg_ins->operand_count == 1u &&
                       neg_ins->operands[0].kind == PIR_OPER_VAL) {
                bit_v = neg_ins->operands[0].u.val;
            } else {
                continue;
            }

            /* Unwrap optional ZEXT/COPY on the 0/1 bit value. */
            const PirInst *bit_ins = NULL;
            for (int d = 0; d < 3; ++d) {
                if (bit_v >= fn->values.len) break;
                PirInstId bid = fn->values.data[bit_v].def_inst;
                if (bid == PIR_INVALID_ID) break;
                const PirInst *bi = &fn->insts.data[bid];
                if ((bi->op == PIR_OP_ZEXT || bi->op == PIR_OP_COPY) &&
                    bi->operand_count == 1u && bi->operands[0].kind == PIR_OPER_VAL) {
                    bit_v = bi->operands[0].u.val;
                    continue;
                }
                bit_ins = bi;
                break;
            }
            if (!bit_ins) continue;

            uint32_t w = 0u;
            if (refl) {
                /* bit = and(s, 1) */
                if (bit_ins->op != PIR_OP_AND || bit_ins->operand_count != 2u) continue;
                uint64_t bm = 0u;
                PirValueId bv = PIR_INVALID_ID;
                if (bit_ins->operands[0].kind == PIR_OPER_VAL && pir_op_const_int(fn, bit_ins->operands[1], &bm)) {
                    bv = bit_ins->operands[0].u.val;
                } else if (bit_ins->operands[1].kind == PIR_OPER_VAL && pir_op_const_int(fn, bit_ins->operands[0], &bm)) {
                    bv = bit_ins->operands[1].u.val;
                }
                uint32_t bw = 0u;
                if (bm != 1u || bv == PIR_INVALID_ID || !crc_unwrap_crc_src(fn, bv, crc_param, &bw)) {
                    continue;
                }
                w = (trunc_w != 0u) ? trunc_w : src_w;
                if (src_w != w) continue;
            } else {
                /* bit = and(shr(s, W-1), 1) or shr(s, W-1) when s is exactly W bits wide */
                const PirInst *shr_ins = NULL;
                bool has_and1 = false;
                if (bit_ins->op == PIR_OP_AND && bit_ins->operand_count == 2u) {
                    uint64_t bm = 0u;
                    PirValueId bv = PIR_INVALID_ID;
                    if (bit_ins->operands[0].kind == PIR_OPER_VAL && pir_op_const_int(fn, bit_ins->operands[1], &bm)) {
                        bv = bit_ins->operands[0].u.val;
                    } else if (bit_ins->operands[1].kind == PIR_OPER_VAL && pir_op_const_int(fn, bit_ins->operands[0], &bm)) {
                        bv = bit_ins->operands[1].u.val;
                    }
                    if (bm == 1u && bv != PIR_INVALID_ID) {
                        uint32_t bsh_mw = 0u;
                        shr_ins = crc_unwrap_mask_inst(fn, bv, &bsh_mw);
                        has_and1 = true;
                    }
                } else if (bit_ins->op == PIR_OP_SHR) {
                    shr_ins = bit_ins;
                }
                if (!shr_ins || shr_ins->op != PIR_OP_SHR || shr_ins->operand_count != 2u ||
                    shr_ins->operands[0].kind != PIR_OPER_VAL) {
                    continue;
                }
                uint64_t sh_amt = 0u;
                if (!pir_op_const_int(fn, shr_ins->operands[1], &sh_amt)) continue;
                if (sh_amt == 7u) w = 8u;
                else if (sh_amt == 15u) w = 16u;
                else if (sh_amt == 31u) w = 32u;
                else continue;

                uint32_t bw = 0u;
                if (!crc_unwrap_crc_src(fn, shr_ins->operands[0].u.val, crc_param, &bw)) continue;
                if (has_and1 ? (bw < w) : (bw != w)) continue;
            }

            if (w != 8u && w != 16u && w != 32u) continue;
            if (cbits < w) continue;
            if (pir_scalar_int_bits(ci->ty) < w || pir_scalar_int_bits(and_ins->ty) < w) continue;
            if (!refl && src_w < w) continue;
            if (refl && src_w != w) continue;
            if (sh_mw != 0u && sh_mw < w) continue;
            if (and_mw != 0u && and_mw < w) continue;
            if (cbits > w && trunc_w != w && !(sh_mw == w && and_mw == w)) continue;

            uint64_t mask = (w == 32u) ? UINT64_C(0xFFFFFFFF) : ((UINT64_C(1) << w) - 1u);
            uint32_t poly = (uint32_t)(poly64 & mask);
            if (poly == 0u) continue;
            if (refl && (poly64 & ~mask) != 0u) continue;

            *out_w    = w;
            *out_poly = poly;
            *out_refl = refl;
            return true;
        }
    }
    return false;
}

static bool crc_match_step(const PirFunction *fn, PirValueId crc_param, PirValueId next_v,
                           PirOperand pre_init,
                           uint32_t *out_w, uint32_t *out_poly, bool *out_refl,
                           bool *out_need_guard) {
    if (out_need_guard) *out_need_guard = false;
    uint32_t cbits = pir_scalar_int_bits(fn->values.data[crc_param].type);
    if (cbits != 8u && cbits != 16u && cbits != 32u) return false;

    uint32_t trunc_w = 0u;
    PirValueId core_v = next_v;
    PirInstId cid = fn->values.data[core_v].def_inst;
    if (cid == PIR_INVALID_ID) return false;
    const PirInst *ci = &fn->insts.data[cid];
    if (ci->op == PIR_OP_TRUNC && ci->operand_count == 1u && ci->operands[0].kind == PIR_OPER_VAL) {
        trunc_w = pir_scalar_int_bits(ci->ty);
        core_v = ci->operands[0].u.val;
        cid = fn->values.data[core_v].def_inst;
        if (cid == PIR_INVALID_ID) return false;
        ci = &fn->insts.data[cid];
    } else if (ci->op == PIR_OP_AND && ci->operand_count == 2u) {
        uint64_t m = 0u;
        PirValueId inner = PIR_INVALID_ID;
        if (ci->operands[0].kind == PIR_OPER_VAL && pir_op_const_int(fn, ci->operands[1], &m)) {
            inner = ci->operands[0].u.val;
        } else if (ci->operands[1].kind == PIR_OPER_VAL && pir_op_const_int(fn, ci->operands[0], &m)) {
            inner = ci->operands[1].u.val;
        }
        trunc_w = (m == 0xFFu) ? 8u : (m == 0xFFFFu) ? 16u : (m == 0xFFFFFFFFu) ? 32u : 0u;
        if (trunc_w != 0u && inner != PIR_INVALID_ID) {
            core_v = inner;
            cid = fn->values.data[core_v].def_inst;
            if (cid == PIR_INVALID_ID) return false;
            ci = &fn->insts.data[cid];
        } else {
            trunc_w = 0u;
        }
    }

    if (ci->op == PIR_OP_XOR) {
        return crc_match_branchless_step(fn, crc_param, cbits, trunc_w, ci, out_w, out_poly, out_refl);
    }

    if (ci->op != PIR_OP_SELECT || ci->operand_count != 3u) return false;
    if (ci->operands[0].kind != PIR_OPER_VAL) return false;

    /* Identify which select arm is plain shift-by-1 and which is shift-by-1 XOR poly. */
    bool refl = false;
    bool xor_on_true = false;
    uint64_t poly64 = 0u;
    PirValueId sh_v = PIR_INVALID_ID;
    PirValueId src_v = PIR_INVALID_ID;
    uint32_t src_w = 0u, xor_src_w = 0u;
    uint32_t sh_arm_mask_w = 0u, xor_arm_mask_w = 0u, xor_sh_mask_w = 0u;

    if (crc_match_shift1(fn, ci->operands[2], crc_param, &refl, &src_v, &src_w, &sh_arm_mask_w) &&
        crc_match_xor_shift1(fn, ci->operands[1], crc_param, refl, &poly64, &sh_v,
                             &xor_src_w, &xor_arm_mask_w, &xor_sh_mask_w)) {
        xor_on_true = true;
    } else if (crc_match_shift1(fn, ci->operands[1], crc_param, &refl, &src_v, &src_w, &sh_arm_mask_w) &&
               crc_match_xor_shift1(fn, ci->operands[2], crc_param, refl, &poly64, &sh_v,
                                    &xor_src_w, &xor_arm_mask_w, &xor_sh_mask_w)) {
        xor_on_true = false;
    } else {
        return false;
    }

    /* Match condition testing MSB (for !refl) or LSB (for refl). */
    PirInstId cmp_id = fn->values.data[ci->operands[0].u.val].def_inst;
    if (cmp_id == PIR_INVALID_ID) return false;
    const PirInst *cmp = &fn->insts.data[cmp_id];
    if (cmp->operand_count != 2u) return false;

    uint32_t w = 0u;
    uint64_t zc = 1u;
    bool bounded_range_cmp = false;
    bool need_guard = false;
    if ((cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_GE_S) && !refl &&
        pir_op_const_int(fn, cmp->operands[1], &zc) && zc == 0u) {
        bool want_true = (cmp->op == PIR_OP_CMP_LT_S);
        if (want_true != xor_on_true) return false;
        if (cmp->operands[0].kind != PIR_OPER_VAL) return false;
        uint32_t cw = pir_scalar_int_bits(cmp->ty);
        if (cmp->operands[0].u.val != crc_param && cmp->operands[0].u.val != src_v) return false;
        w = cw;
    } else if ((cmp->op == PIR_OP_CMP_GE_S || cmp->op == PIR_OP_CMP_GE_U ||
                cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LT_U ||
                cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GT_U ||
                cmp->op == PIR_OP_CMP_LE_S || cmp->op == PIR_OP_CMP_LE_U) && !refl) {
        /* Bounded range MSB test: crc >= 1<<(W-1) (e.g. Modula-2 `IF crc >= 128`). */
        PirOpcode cop = cmp->op;
        PirValueId cv = PIR_INVALID_ID;
        uint64_t lim = 0u;
        if (cmp->operands[0].kind == PIR_OPER_VAL && pir_op_const_int(fn, cmp->operands[1], &lim)) {
            cv = cmp->operands[0].u.val;
        } else if (cmp->operands[1].kind == PIR_OPER_VAL && pir_op_const_int(fn, cmp->operands[0], &lim)) {
            if (!pir_cmp_swap(cop, &cop)) return false;
            cv = cmp->operands[1].u.val;
        } else {
            return false;
        }
        bool is_signed_cmp = (cop == PIR_OP_CMP_GE_S || cop == PIR_OP_CMP_LT_S ||
                              cop == PIR_OP_CMP_GT_S || cop == PIR_OP_CMP_LE_S);
        bool want_true = false;
        if (cop == PIR_OP_CMP_GE_S || cop == PIR_OP_CMP_GE_U ||
            cop == PIR_OP_CMP_LT_S || cop == PIR_OP_CMP_LT_U) {
            want_true = (cop == PIR_OP_CMP_GE_S || cop == PIR_OP_CMP_GE_U);
            if (lim == 0x80u) w = 8u;
            else if (lim == 0x8000u) w = 16u;
            else return false;
        } else {
            want_true = (cop == PIR_OP_CMP_GT_S || cop == PIR_OP_CMP_GT_U);
            if (lim == 0x7Fu) w = 8u;
            else if (lim == 0x7FFFu) w = 16u;
            else return false;
        }
        if (want_true != xor_on_true) return false;
        uint32_t cmp_bits = pir_scalar_int_bits(cmp->ty);
        if (is_signed_cmp ? (cmp_bits <= w) : (cmp_bits < w)) return false;
        uint32_t cw = 0u;
        if (!crc_unwrap_crc_src(fn, cv, crc_param, &cw)) return false;
        if (cw < w) return false;
        if (!crc_op_bounded_u(fn, pre_init, w, 0)) {
            if (cbits <= w || !out_need_guard) return false;
            need_guard = true;
        }
        bounded_range_cmp = true;
        /* When crc < 1<<(W-1), plain (crc << 1) stays in [0, (1<<W)-1] without explicit mask. */
        if (sh_arm_mask_w == 0u) sh_arm_mask_w = w;
    } else if (cmp->op == PIR_OP_CMP_NE || cmp->op == PIR_OP_CMP_EQ) {
        bool want_true = (cmp->op == PIR_OP_CMP_NE);
        if (want_true != xor_on_true) return false;
        PirValueId tv = PIR_INVALID_ID;
        if (cmp->operands[0].kind == PIR_OPER_VAL && pir_op_const_int(fn, cmp->operands[1], &zc) && zc == 0u) {
            tv = cmp->operands[0].u.val;
        } else if (cmp->operands[1].kind == PIR_OPER_VAL && pir_op_const_int(fn, cmp->operands[0], &zc) && zc == 0u) {
            tv = cmp->operands[1].u.val;
        } else {
            return false;
        }
        PirInstId tid = fn->values.data[tv].def_inst;
        if (tid == PIR_INVALID_ID) return false;
        const PirInst *ti = &fn->insts.data[tid];
        if (ti->op != PIR_OP_AND || ti->operand_count != 2u) return false;
        uint64_t bitmask = 0u;
        PirValueId bv = PIR_INVALID_ID;
        if (ti->operands[0].kind == PIR_OPER_VAL && pir_op_const_int(fn, ti->operands[1], &bitmask)) {
            bv = ti->operands[0].u.val;
        } else if (ti->operands[1].kind == PIR_OPER_VAL && pir_op_const_int(fn, ti->operands[0], &bitmask)) {
            bv = ti->operands[1].u.val;
        } else {
            return false;
        }
        if (refl) {
            if (bitmask != 1u) return false;
            uint32_t bw = 0u;
            if (!crc_unwrap_crc_src(fn, bv, crc_param, &bw)) return false;
            w = (trunc_w != 0u) ? trunc_w : src_w;
        } else {
            /* Pre-shift MSB test: (src & (1 << (W-1))) != 0 */
            uint32_t bw = 0u;
            if (crc_unwrap_crc_src(fn, bv, crc_param, &bw)) {
                if (bitmask == 0x80u) w = 8u;
                else if (bitmask == 0x8000u) w = 16u;
                else if (bitmask == UINT64_C(0x80000000)) w = 32u;
                else return false;
                if (bw < w) return false;
            } else {
                /* Post-shift MSB test: ((src << 1) & (1 << W)) != 0 */
                if (bitmask == 0x100u) w = 8u;
                else if (bitmask == 0x10000u) w = 16u;
                else return false;

                if (bv == sh_v) {
                    if (xor_sh_mask_w != 0u && xor_sh_mask_w <= w) return false;
                } else {
                    bool r2 = false;
                    PirValueId sv2 = PIR_INVALID_ID;
                    uint32_t sw2 = 0u, mw2 = 0u;
                    if (sh_v == PIR_INVALID_ID ||
                        fn->values.data[bv].def_inst == PIR_INVALID_ID ||
                        !crc_match_shift1(fn, pir_op_val(bv, fn->values.data[bv].type), crc_param,
                                          &r2, &sv2, &sw2, &mw2) ||
                        r2 || sw2 < w || (mw2 != 0u && mw2 <= w)) {
                        return false;
                    }
                }
            }
        }
    } else {
        return false;
    }

    if (w != 8u && w != 16u && w != 32u) return false;
    if (cbits < w) return false;
    if (!refl) {
        if (src_w < w || xor_src_w < w) return false;
    } else {
        if (src_w != w || xor_src_w != w) return false;
    }
    if (sh_arm_mask_w != 0u && sh_arm_mask_w < w) return false;
    if (xor_arm_mask_w != 0u && xor_arm_mask_w < w) return false;
    if (xor_sh_mask_w != 0u && xor_sh_mask_w < w) return false;

    uint64_t mask = (w == 32u) ? UINT64_C(0xFFFFFFFF) : ((UINT64_C(1) << w) - 1u);
    bool xor_arm_masked = (xor_arm_mask_w == w) ||
                          ((bounded_range_cmp || crc_op_bounded_u(fn, pre_init, w, 0)) &&
                           xor_sh_mask_w == w && (poly64 & ~mask) == 0u) ||
                          (bounded_range_cmp && xor_sh_mask_w == 0u && (poly64 >> w) == 1u);
    if (cbits > w && trunc_w != w && !(sh_arm_mask_w == w && xor_arm_masked)) return false;

    uint32_t poly = (uint32_t)(poly64 & mask);
    if (poly == 0u) return false;
    if (refl && (poly64 & ~mask) != 0u) return false;

    *out_w    = w;
    *out_poly = poly;
    *out_refl = refl;
    if (out_need_guard) *out_need_guard = need_guard;
    return true;
}

static const char *crc_ensure_table(PirModule *mod, uint32_t w, uint32_t poly,
                                    bool refl, bool byte_tbl) {
    char name_buf[48];
    uint32_t nent  = byte_tbl ? 256u : 16u;
    uint32_t nbits = byte_tbl ? 8u : 4u;
    snprintf(name_buf, sizeof(name_buf), "__pir_crc%s%u_%c_%x",
             byte_tbl ? "256_" : "", (unsigned)w, refl ? 'r' : 'n', (unsigned)poly);
    for (uint32_t gi = 0u; gi < mod->globals.len; ++gi) {
        if (mod->globals.data[gi].name && strcmp(mod->globals.data[gi].name, name_buf) == 0) {
            return mod->globals.data[gi].name;
        }
    }
    PirScalarType sc = (w == 8u) ? PIR_SCALAR_I8 : (w == 16u) ? PIR_SCALAR_I16 : PIR_SCALAR_I32;
    uint32_t mask = (w == 32u) ? 0xFFFFFFFFu : ((1u << w) - 1u);
    uint32_t msb  = 1u << (w - 1u);

    PirGlobal g;
    memset(&g, 0, sizeof(g));
    g.name       = pir_arena_strdup(&mod->arena, name_buf);
    g.linkage    = PIR_LINK_INTERNAL;
    g.seg        = PIR_GSEG_RODATA;
    g.align      = w / 8u;
    g.has_type   = false;
    g.item_count = nent;
    g.items      = PIR_ARENA_NEW_ARRAY(&mod->arena, PirGlobalItem, nent);
    g.dbg_id     = PIR_INVALID_ID;
    for (uint32_t i = 0u; i < nent; ++i) {
        uint32_t v = refl ? i : (i << (w - nbits));
        for (uint32_t bit = 0u; bit < nbits; ++bit) {
            if (refl) v = (v & 1u) ? ((v >> 1u) ^ poly) : (v >> 1u);
            else      v = ((v & msb) ? ((v << 1u) ^ poly) : (v << 1u)) & mask;
        }
        g.items[i].kind        = PIR_GITEM_INT;
        g.items[i].item_scalar = sc;
        g.items[i].int_lo      = (uint64_t)(v & mask);
    }
    PIR_VEC_PUSH(&mod->globals, g);
    return g.name;
}

static bool crc_edge_already_guards_range(const PirFunction *fn, const PirInst *pterm,
                                          uint32_t pre_ti, PirOperand pre_crc_arg,
                                          uint32_t crc_w) {
    if (pterm->op != PIR_OP_BR || pterm->operands[0].kind != PIR_OPER_VAL ||
        pterm->operands[0].u.val >= fn->values.len) {
        return false;
    }
    PirInstId gcid = fn->values.data[pterm->operands[0].u.val].def_inst;
    if (gcid == PIR_INVALID_ID) return false;
    const PirInst *gc = &fn->insts.data[gcid];
    if (gc->operand_count != 2u) return false;

    PirOpcode op = gc->op;
    uint64_t glim = 0u;
    if (pir_operand_eq_exact(gc->operands[0], pre_crc_arg) &&
        pir_op_const_int(fn, gc->operands[1], &glim)) {
        /* pre_crc_arg <op> glim */
    } else if (pir_operand_eq_exact(gc->operands[1], pre_crc_arg) &&
               pir_op_const_int(fn, gc->operands[0], &glim)) {
        if (!pir_cmp_swap(op, &op)) return false;
    } else {
        return false;
    }
    if (pre_ti == 1u && !pir_cmp_invert(op, &op)) return false;
    uint64_t want_lim = (UINT64_C(1) << crc_w) - 1u;
    return (op == PIR_OP_CMP_GT_U && glim == want_lim) ||
           (op == PIR_OP_CMP_GE_U && glim == want_lim + 1u);
}

static bool try_opt_crc_block(PirModule *mod, PirFunction *fn, const PirCfg *cfg,
                              const PirTargetSpec *target, PirBlockId b, bool o3) {
    if (b == 0u || b >= fn->blocks.len || !cfg->reachable[b]) return false;
    const PirBlock *blk = &fn->blocks.data[b];
    if (blk->params.len != 2u || blk->insts.len < 5u || blk->insts.len > 24u) return false;
    if (cfg->preds[b].len != 2u) return false;

    PirInstId term_id = blk->insts.data[blk->insts.len - 1u];
    const PirInst *term = &fn->insts.data[term_id];
    if (term->op != PIR_OP_BR || term->operands[0].kind != PIR_OPER_VAL) return false;

    uint32_t back_ti = UINT32_MAX;
    if (term->targets[0].target == b && term->targets[1].target != b) back_ti = 0u;
    else if (term->targets[1].target == b && term->targets[0].target != b) back_ti = 1u;
    else return false;
    uint32_t exit_ti = 1u - back_ti;
    PirBlockId exit_bid = term->targets[exit_ti].target;
    if (exit_bid >= fn->blocks.len || exit_bid == b) return false;
    if (term->targets[back_ti].arg_count != 2u) return false;

    PirBlockId pre_bid = (cfg->preds[b].data[0] == b) ? cfg->preds[b].data[1] : cfg->preds[b].data[0];
    if (pre_bid >= fn->blocks.len || pre_bid == b || !cfg->reachable[pre_bid]) return false;
    const PirBlock *pblk = &fn->blocks.data[pre_bid];
    if (pblk->insts.len == 0u) return false;
    const PirInst *pterm = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
    uint32_t pre_ti = UINT32_MAX;
    uint32_t pnt = pir_inst_target_count(pterm);
    for (uint32_t ti = 0u; ti < pnt; ++ti) {
        if (pir_inst_target_const(pterm, ti)->target == b) {
            if (pre_ti != UINT32_MAX) return false;
            pre_ti = ti;
        }
    }
    if (pre_ti == UINT32_MAX || pir_inst_target_const(pterm, pre_ti)->arg_count != 2u) return false;

    /* Must execute exactly 8 bit-iterations and have no side effects or non-arg live-outs. */
    if (unroll_compute_const_trips(fn, b, b, pir_inst_target_const(pterm, pre_ti)->args,
                                   term, back_ti, 8u) != 8u) {
        return false;
    }
    for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
        if (pir_inst_is_dbg(ins)) continue;
        if ((ins->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U | PIR_FLAG_VOLATILE)) != 0u) {
            return false;
        }
        bool pure_ok = (ins->op == PIR_OP_CONST || ins->op == PIR_OP_COPY ||
                        ins->op == PIR_OP_ADD   || ins->op == PIR_OP_SUB  || ins->op == PIR_OP_NEG ||
                        ins->op == PIR_OP_AND   || ins->op == PIR_OP_OR   || ins->op == PIR_OP_XOR ||
                        ins->op == PIR_OP_SHL   || ins->op == PIR_OP_SHR  || ins->op == PIR_OP_SAR ||
                        ins->op == PIR_OP_TRUNC || ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT ||
                        ins->op == PIR_OP_SELECT ||
                        (ins->op >= PIR_OP_CMP_EQ && ins->op <= PIR_OP_CMP_GE_U));
        if (!pure_ok) return false;
    }
    if (block_vals_used_outside(fn, b)) return false;

    /* Identify which of the 2 block params is the CRC state vs the trip counter. */
    uint32_t crc_pk = UINT32_MAX;
    uint32_t crc_w = 0u, crc_poly = 0u;
    bool crc_refl = false;
    bool need_guard = false;
    for (uint32_t pk = 0u; pk < 2u; ++pk) {
        PirOperand bop = term->targets[back_ti].args[pk];
        if (bop.kind != PIR_OPER_VAL || bop.u.val >= fn->values.len ||
            fn->values.data[bop.u.val].def_block != b) {
            continue;
        }
        PirOperand pre_arg = pir_inst_target_const(pterm, pre_ti)->args[pk];
        if (crc_match_step(fn, blk->params.data[pk], bop.u.val, pre_arg,
                           &crc_w, &crc_poly, &crc_refl, &need_guard)) {
            crc_pk = pk;
            break;
        }
    }
    if (crc_pk == UINT32_MAX) return false;

    PirOperand pre_crc_arg = pir_inst_target_const(pterm, pre_ti)->args[crc_pk];
    if (need_guard) {
        if (pre_crc_arg.kind != PIR_OPER_VAL) return false;
        if (crc_edge_already_guards_range(fn, pterm, pre_ti, pre_crc_arg, crc_w)) {
            return false;
        }
    }

    PirValueId crc_param  = blk->params.data[crc_pk];
    PirValueId crc_next_v = term->targets[back_ti].args[crc_pk].u.val;
    PirType    crc_ty     = fn->values.data[crc_param].type;
    uint32_t   cbits      = pir_scalar_int_bits(crc_ty);
    PirType    b_ptypes[2];
    b_ptypes[0] = fn->values.data[blk->params.data[0]].type;
    b_ptypes[1] = fn->values.data[blk->params.data[1]].type;

    /* Ensure every exit argument referencing a value defined in b is crc_next_v. */
    uint32_t exit_argc = term->targets[exit_ti].arg_count;
    PirOperand *exit_args_snap = exit_argc > 0u
        ? (PirOperand *)malloc(exit_argc * sizeof(PirOperand)) : NULL;
    if (exit_argc > 0u && !exit_args_snap) abort();
    for (uint32_t ei = 0u; ei < exit_argc; ++ei) {
        PirOperand eo = term->targets[exit_ti].args[ei];
        if (eo.kind == PIR_OPER_VAL && eo.u.val < fn->values.len &&
            fn->values.data[eo.u.val].def_block == b && eo.u.val != crc_next_v) {
            free(exit_args_snap);
            return false;
        }
        exit_args_snap[ei] = eo;
    }

    uint32_t ln = term->src_line;
    uint32_t lc = term->loc_idx;

    PirBlockId emit_bid = b;
    PirValueId crc_in_val = crc_param;
    if (need_guard) {
        /* Speculatively guard pre_init <=u (1<<W)-1: true branch runs fast CRC reduction
         * and jumps directly to exit_bid; false branch falls back to untouched loop b. */
        char gname[48], fname[48];
        snprintf(gname, sizeof(gname), "crc_grd_b%u", (unsigned)b);
        snprintf(fname, sizeof(fname), "crc_fast_b%u", (unsigned)b);
        PirBlockId guard_bid = pir_fn_new_block(mod, fn, gname, ln);
        PirBlockId fast_bid  = pir_fn_new_block(mod, fn, fname, ln);

        PirValueId gp[2];
        for (uint32_t k = 0u; k < 2u; ++k) {
            gp[k] = pir_fn_new_val(mod, fn, "cgp", b_ptypes[k], guard_bid, PIR_INVALID_ID, k);
            PIR_VEC_PUSH(&fn->blocks.data[guard_bid].params, gp[k]);
        }

        PirInstId pt_iid = fn->blocks.data[pre_bid].insts.data[fn->blocks.data[pre_bid].insts.len - 1u];
        pir_inst_target(&fn->insts.data[pt_iid], pre_ti)->target = guard_bid;

        PirType i8_ty = pir_type_scalar(PIR_SCALAR_I8);
        uint64_t range_lim = (UINT64_C(1) << crc_w) - 1u;
        PirValueId ok_v = pir_emit_bin(mod, fn, guard_bid, PIR_OP_CMP_LE_U, crc_ty, i8_ty,
                                       PIR_FLAG_NONE, pir_op_val(gp[crc_pk], crc_ty),
                                       pir_op_imm_i(range_lim, false, crc_ty),
                                       "crc_ok", ln, lc);
        PirInst gbr = pir_make_inst(PIR_OP_BR, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
        gbr.operand_count        = 1u;
        gbr.operands             = pir_alloc_ops(mod, 1u);
        gbr.operands[0]          = pir_op_val(ok_v, i8_ty);
        gbr.targets[0].target    = fast_bid;
        gbr.targets[0].arg_count = 0u;
        gbr.targets[0].args      = NULL;
        gbr.targets[1].target    = b;
        gbr.targets[1].arg_count = 2u;
        gbr.targets[1].args      = pir_alloc_ops(mod, 2u);
        gbr.targets[1].args[0]   = pir_op_val(gp[0], b_ptypes[0]);
        gbr.targets[1].args[1]   = pir_op_val(gp[1], b_ptypes[1]);
        pir_fn_append_inst(fn, &fn->blocks.data[guard_bid].insts, gbr);

        emit_bid   = fast_bid;
        crc_in_val = gp[crc_pk];
    } else {
        /* Replace block b's body with straight-line 8-bit CRC reduction + jmp exit_bid. */
        fn->blocks.data[b].insts.len = 0u;
    }

    PirType wty = pir_type_scalar((crc_w == 8u) ? PIR_SCALAR_I8
                                : (crc_w == 16u) ? PIR_SCALAR_I16 : PIR_SCALAR_I32);
    PirValueId c_in = crc_in_val;
    if (cbits > crc_w) {
        c_in = pir_emit_un(mod, fn, emit_bid, PIR_OP_TRUNC, wty, wty, pir_op_val(crc_in_val, crc_ty), "crc", ln, lc);
    }

    /* Check if zero-table GF(2) algebraic reduction applies (0 bytes .rodata). */
    uint32_t pop = 0u, deg = 0u, ctz = 32u;
    for (uint32_t bit = 0u; bit < crc_w; ++bit) {
        if ((crc_poly >> bit) & 1u) {
            pop++;
            deg = bit;
            if (ctz == 32u) ctz = bit;
        }
    }
    /* At -O3 on 32/64-bit targets (and for compact 256-byte CRC-8 tables on 8/16-bit MCUs
     * without barrel shifters), use a deduplicated 256-entry byte table (1 load/byte);
     * for wider CRCs on 8/16-bit MCUs, prefer the compact 16-entry nibble table over
     * multi-bit GF(2) shift-XOR expansions; at -O2 on 32/64-bit targets, prefer GF(2). */
    bool is_small_mcu = (target != NULL && target->caps.max_int_bits > 0u &&
                         target->caps.max_int_bits <= 16u);
    bool use_byte_tbl = o3 && target &&
                        ((target->ptr_bytes >= 4u &&
                          (target->caps.max_int_bits == 0u || target->caps.max_int_bits >= 32u)) ||
                         (is_small_mcu && crc_w == 8u));
    bool use_alg = !use_byte_tbl && !is_small_mcu &&
                   ((!crc_refl && deg + 4u <= crc_w && pop <= 4u) ||
                    (crc_refl  && ctz >= 3u         && pop <= 4u));

    PirValueId res_w = PIR_INVALID_ID;
    if (use_alg && !crc_refl) {
        /* MSB-first zero-table GF(2) reduction:
         *   x = (W > 8) ? (c >> (W - 8)) : c
         *   y = x ^ XOR_{b in P, b > W-8} (x >> (W - b))
         *   res = ((W > 8) ? (c << 8) : 0) ^ XOR_{b in P} (y << b) */
        PirValueId x = (crc_w > 8u)
            ? pir_emit_bin(mod, fn, emit_bid, PIR_OP_SHR, wty, wty, PIR_FLAG_NONE, pir_op_val(c_in, wty),
                           pir_op_imm_i((uint64_t)(crc_w - 8u), false, wty), "crc", ln, lc)
            : c_in;
        PirValueId y = x;
        for (uint32_t bit = crc_w - 7u; bit < crc_w; ++bit) {
            if ((crc_poly >> bit) & 1u) {
                PirValueId s = pir_emit_bin(mod, fn, emit_bid, PIR_OP_SHR, wty, wty, PIR_FLAG_NONE, pir_op_val(x, wty),
                                            pir_op_imm_i((uint64_t)(crc_w - bit), false, wty), "crc", ln, lc);
                y = pir_emit_bin(mod, fn, emit_bid, PIR_OP_XOR, wty, wty, PIR_FLAG_NONE, pir_op_val(y, wty), pir_op_val(s, wty), "crc", ln, lc);
            }
        }
        PirValueId acc = PIR_INVALID_ID;
        if (crc_w > 8u) {
            acc = pir_emit_bin(mod, fn, emit_bid, PIR_OP_SHL, wty, wty, PIR_FLAG_NONE, pir_op_val(c_in, wty),
                               pir_op_imm_i(8u, false, wty), "crc", ln, lc);
        }
        for (uint32_t bit = 0u; bit < crc_w; ++bit) {
            if ((crc_poly >> bit) & 1u) {
                PirValueId term_v = (bit == 0u) ? y
                    : pir_emit_bin(mod, fn, emit_bid, PIR_OP_SHL, wty, wty, PIR_FLAG_NONE, pir_op_val(y, wty),
                                   pir_op_imm_i((uint64_t)bit, false, wty), "crc", ln, lc);
                acc = (acc == PIR_INVALID_ID) ? term_v
                    : pir_emit_bin(mod, fn, emit_bid, PIR_OP_XOR, wty, wty, PIR_FLAG_NONE, pir_op_val(acc, wty),
                                   pir_op_val(term_v, wty), "crc", ln, lc);
            }
        }
        res_w = acc;
    } else if (use_alg && crc_refl) {
        /* Reflected LSB-first zero-table GF(2) reduction (ctz(P) >= 3):
         *   x = (W > 8) ? (c & 0xFF) : c
         *   y = x ^ XOR_{b in P, b < 7} ((x << (b + 1)) & 0xFF)
         *   res = ((W > 8) ? (c >> 8) : 0) ^ XOR_{b in P} (b < 7 ? y >> (7-b) : y << (b-7)) */
        PirValueId x = (crc_w > 8u)
            ? pir_emit_bin(mod, fn, emit_bid, PIR_OP_AND, wty, wty, PIR_FLAG_NONE, pir_op_val(c_in, wty),
                           pir_op_imm_i(0xFFu, false, wty), "crc", ln, lc)
            : c_in;
        PirValueId y = x;
        bool y_dirty = false;
        for (uint32_t bit = 0u; bit < 7u; ++bit) {
            if ((crc_poly >> bit) & 1u) {
                PirValueId s = pir_emit_bin(mod, fn, emit_bid, PIR_OP_SHL, wty, wty, PIR_FLAG_NONE, pir_op_val(x, wty),
                                            pir_op_imm_i((uint64_t)(bit + 1u), false, wty), "crc", ln, lc);
                y = pir_emit_bin(mod, fn, emit_bid, PIR_OP_XOR, wty, wty, PIR_FLAG_NONE, pir_op_val(y, wty), pir_op_val(s, wty), "crc", ln, lc);
                y_dirty = true;
            }
        }
        if (y_dirty && crc_w > 8u) {
            y = pir_emit_bin(mod, fn, emit_bid, PIR_OP_AND, wty, wty, PIR_FLAG_NONE, pir_op_val(y, wty),
                             pir_op_imm_i(0xFFu, false, wty), "crc", ln, lc);
        }
        PirValueId acc = PIR_INVALID_ID;
        if (crc_w > 8u) {
            acc = pir_emit_bin(mod, fn, emit_bid, PIR_OP_SHR, wty, wty, PIR_FLAG_NONE, pir_op_val(c_in, wty),
                               pir_op_imm_i(8u, false, wty), "crc", ln, lc);
        }
        for (uint32_t bit = 0u; bit < crc_w; ++bit) {
            if ((crc_poly >> bit) & 1u) {
                PirValueId term_v;
                if (bit < 7u) {
                    term_v = pir_emit_bin(mod, fn, emit_bid, PIR_OP_SHR, wty, wty, PIR_FLAG_NONE, pir_op_val(y, wty),
                                          pir_op_imm_i((uint64_t)(7u - bit), false, wty), "crc", ln, lc);
                } else if (bit == 7u) {
                    term_v = y;
                } else {
                    term_v = pir_emit_bin(mod, fn, emit_bid, PIR_OP_SHL, wty, wty, PIR_FLAG_NONE, pir_op_val(y, wty),
                                          pir_op_imm_i((uint64_t)(bit - 7u), false, wty), "crc", ln, lc);
                }
                acc = (acc == PIR_INVALID_ID) ? term_v
                    : pir_emit_bin(mod, fn, emit_bid, PIR_OP_XOR, wty, wty, PIR_FLAG_NONE, pir_op_val(acc, wty),
                                   pir_op_val(term_v, wty), "crc", ln, lc);
            }
        }
        res_w = acc;
    } else {
        /* Deduplicated 256-entry byte table (-O3 on 32/64-bit) or 16-entry nibble table. */
        const char *tbl_sym = crc_ensure_table(mod, crc_w, crc_poly, crc_refl, use_byte_tbl);
        uint32_t pb = target ? target->ptr_bytes : 8u;
        PirType tptr   = pir_type_scalar(PIR_SCALAR_PTR);
        PirType idx_ty = pir_type_scalar(pir_ptr_int_scalar((uint8_t)pb));
        uint32_t idx_bits = pb * 8u;
        uint32_t elem_sh  = (crc_w == 8u) ? 0u : (crc_w == 16u) ? 1u : 2u;
        uint32_t elem_al  = crc_w / 8u;

        PirOperand sym_op;
        memset(&sym_op, 0, sizeof(sym_op));
        sym_op.kind       = PIR_OPER_SYM;
        sym_op.type       = tptr;
        sym_op.u.sym.name = tbl_sym;
        sym_op.u.sym.id   = PIR_INVALID_ID;
        /* Hoist the constant CRC table address into entry block[0] (just before its
         * terminator) so GVN CSE never pins it inside an outer loop and blocks unrolling. */
        PirValueId tbl_addr = PIR_INVALID_ID;
        if (emit_bid != 0u && fn->blocks.data[0].insts.len > 0u) {
            PirBlock *eb = &fn->blocks.data[0];
            PirInstId eterm = eb->insts.data[eb->insts.len - 1u];
            eb->insts.len--;
            tbl_addr = pir_emit_un(mod, fn, 0u, PIR_OP_ADDR, tptr, tptr, sym_op, "crc", ln, lc);
            PIR_VEC_PUSH(&fn->blocks.data[0].insts, eterm);
        } else {
            tbl_addr = pir_emit_un(mod, fn, emit_bid, PIR_OP_ADDR, tptr, tptr, sym_op, "crc", ln, lc);
        }

        PirValueId cur = c_in;
        int nsteps = use_byte_tbl ? 1 : 2;
        uint32_t sbits = use_byte_tbl ? 8u : 4u;
        uint64_t smask = use_byte_tbl ? 255u : 15u;
        for (int step = 0; step < nsteps; ++step) {
            PirValueId idx_w = (crc_w == sbits) ? cur
                : crc_refl
                ? pir_emit_bin(mod, fn, emit_bid, PIR_OP_AND, wty, wty, PIR_FLAG_NONE, pir_op_val(cur, wty),
                               pir_op_imm_i(smask, false, wty), "crc", ln, lc)
                : pir_emit_bin(mod, fn, emit_bid, PIR_OP_SHR, wty, wty, PIR_FLAG_NONE, pir_op_val(cur, wty),
                               pir_op_imm_i((uint64_t)(crc_w - sbits), false, wty), "crc", ln, lc);
            PirValueId idx_i = idx_w;
            if (idx_bits > crc_w) {
                idx_i = pir_emit_un(mod, fn, emit_bid, PIR_OP_ZEXT, idx_ty, idx_ty, pir_op_val(idx_w, wty), "crc", ln, lc);
            } else if (idx_bits < crc_w) {
                idx_i = pir_emit_un(mod, fn, emit_bid, PIR_OP_TRUNC, idx_ty, idx_ty, pir_op_val(idx_w, wty), "crc", ln, lc);
            }
            PirValueId off = (elem_sh == 0u) ? idx_i
                : pir_emit_bin(mod, fn, emit_bid, PIR_OP_SHL, idx_ty, idx_ty, PIR_FLAG_NONE, pir_op_val(idx_i, idx_ty),
                               pir_op_imm_i((uint64_t)elem_sh, false, idx_ty), "crc", ln, lc);
            PirValueId ep = pir_fn_new_val(mod, fn, "crcp", tptr, emit_bid, PIR_INVALID_ID, 0u);
            PirInst pa = pir_make_inst(PIR_OP_PTR_ADD, idx_ty, ln, lc);
            pa.flags         = PIR_FLAG_INBOUNDS;
            pa.operand_count = 2u;
            pa.operands      = pir_alloc_ops(mod, 2u);
            pa.operands[0]   = pir_op_val(tbl_addr, tptr);
            pa.operands[1]   = pir_op_val(off, idx_ty);
            pa.results[0]    = ep;
            pir_fn_append_inst(fn, &fn->blocks.data[emit_bid].insts, pa);

            PirValueId tv = pir_fn_new_val(mod, fn, "crct", wty, emit_bid, PIR_INVALID_ID, 0u);
            PirInst ld = pir_make_inst(PIR_OP_LOAD, wty, ln, lc);
            ld.align         = elem_al;
            ld.operand_count = 1u;
            ld.operands      = pir_alloc_ops(mod, 1u);
            ld.operands[0]   = pir_op_val(ep, tptr);
            ld.results[0]    = tv;
            pir_fn_append_inst(fn, &fn->blocks.data[emit_bid].insts, ld);

            if (crc_w == sbits) {
                cur = tv;
            } else {
                PirValueId sh = pir_emit_bin(mod, fn, emit_bid, crc_refl ? PIR_OP_SHR : PIR_OP_SHL,
                                             wty, wty, PIR_FLAG_NONE, pir_op_val(cur, wty),
                                             pir_op_imm_i((uint64_t)sbits, false, wty), "crc", ln, lc);
                cur = pir_emit_bin(mod, fn, emit_bid, PIR_OP_XOR, wty, wty, PIR_FLAG_NONE, pir_op_val(sh, wty),
                                   pir_op_val(tv, wty), "crc", ln, lc);
            }
        }
        res_w = cur;
    }

    PirValueId res_out = res_w;
    if (cbits > crc_w) {
        res_out = pir_emit_un(mod, fn, emit_bid, PIR_OP_ZEXT, crc_ty, crc_ty, pir_op_val(res_w, wty), "crc", ln, lc);
    }

    PirInst jmp = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID), ln, lc);
    jmp.targets[0].target    = exit_bid;
    jmp.targets[0].arg_count = exit_argc;
    if (exit_argc > 0u) {
        jmp.targets[0].args = pir_alloc_ops(mod, exit_argc);
        for (uint32_t ei = 0u; ei < exit_argc; ++ei) {
            if (exit_args_snap[ei].kind == PIR_OPER_VAL && exit_args_snap[ei].u.val == crc_next_v) {
                jmp.targets[0].args[ei] = pir_op_val(res_out, crc_ty);
            } else {
                jmp.targets[0].args[ei] = exit_args_snap[ei];
            }
        }
    }
    pir_fn_append_inst(fn, &fn->blocks.data[emit_bid].insts, jmp);
    free(exit_args_snap);
    return true;
}

bool pir_opt_crc_loops_ex(PirModule *mod, PirFunction *fn, const PirTargetSpec *target, bool o3) {
    if (fn->blocks.len < 2u || !scfg_has_self_loop_br(fn)) return false;
    bool any = false;
    PirCfg cfg;
    pir_cfg_build(&cfg, fn);
    uint32_t nb = fn->blocks.len;
    for (uint32_t b = 1u; b < nb; ++b) {
        if (try_opt_crc_block(mod, fn, &cfg, target, b, o3)) {
            any = true;
            if (fn->blocks.len != cfg.num_blocks) {
                pir_cfg_destroy(&cfg);
                pir_cfg_build(&cfg, fn);
            }
        }
    }
    pir_cfg_destroy(&cfg);
    if (any) {
        pir_fn_sanitize_dbg_refs(fn);
    }
    return any;
}

bool pir_opt_crc_loops(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    return pir_opt_crc_loops_ex(mod, fn, target, false);
}

/* =========================================================================
 * Generalized Interpreter / State-Machine Switch Tail-Duplication (-O3)
 * =========================================================================
 * Duplicates small jump-table-eligible PIR_OP_SWITCH dispatch loop headers H
 * into in-cycle unconditional `jmp H` backedge predecessors so each handler
 * gets its own indirect branch site (BTB specialization) and exposes per-
 * predecessor constant/guard/load folding to GVN + SimplifyCFG.
 *
 * SSA soundness:
 *   - Pure loop-invariant instructions in H are hoisted to idom[H].
 *   - Any remaining live-out values defined in H (params or inst results)
 *     are spilled to fresh entry allocas + stored in H + loaded at top of
 *     every outside-H block using them, BEFORE cloning H into predecessors;
 *     then targeted pir_opt_mem2reg_ex promotes every temp alloca back to
 *     minimal IDF block parameters (100% dominance-clean under PIR_VERIFY_ALL).
 *   - To prevent critical-edge parallel-copy explosion and preserve shared
 *     jump tables on large interpreter switches (>16 targets) with live-out
 *     values, IR-level duplication caps live-out cloning to compact switches
 *     while post-RA pir_mir_tail_dup_switches handles large switches with
 *     zero edge-copy blocks and 100% shared MJTables.
 */

static bool swtd_switch_is_jtable_eligible(const PirTargetSpec *target, const PirInst *term,
                                           uint32_t *span_out) {
    if (!term || term->op != PIR_OP_SWITCH || term->switch_case_count < 9u) return false;
    if (target) {
        PirSwitchPlan plan = pir_target_plan_switch(target, term);
        if (!plan.use_jtable) return false;
        if (span_out) *span_out = plan.span;
        return true;
    }
    /* Target-less fallback (e.g. --interp / opt-only tests): dense single-key switch. */
    uint64_t umin = UINT64_MAX, umax = 0u;
    uint32_t non_def = 0u;
    for (uint32_t i = 0u; i < term->switch_case_count; ++i) {
        if (term->switch_cases[i].is_range) return false;
        if (pir_branch_target_equal(&term->switch_cases[i].target, &term->targets[0])) continue;
        uint64_t k = pir_switch_case_u64(&term->switch_cases[i], term->ty);
        if (k < umin) umin = k;
        if (k > umax) umax = k;
        non_def++;
    }
    if (non_def < 9u || umax < umin) return false;
    uint64_t diff = umax - umin;
    if (diff >= 256u || diff + 1u > (uint64_t)non_def * 4u + 8u) return false;
    if (span_out) *span_out = (uint32_t)(diff + 1u);
    return true;
}

static bool swtd_header_cloneable(const PirModule *mod, const PirFunction *fn,
                                  const PirBlock *hblk, uint32_t *non_dbg_out,
                                  uint32_t *stores_out, uint32_t *loads_out) {
    uint32_t cnt = 0u, n_stores = 0u, n_loads = 0u;
    for (uint32_t j = 0u; j < hblk->insts.len; ++j) {
        const PirInst *ins = &fn->insts.data[hblk->insts.data[j]];
        if (pir_inst_is_dbg(ins)) continue;
        cnt++;
        if (cnt > 24u) return false;
        if (ins->op == PIR_OP_STORE) n_stores++;
        if (ins->op == PIR_OP_LOAD)  n_loads++;
        if (ins->op == PIR_OP_ALLOCA || ins->op == PIR_OP_ALLOCA_PTR ||
            ins->op == PIR_OP_ALLOCA_DYN || ins->op == PIR_OP_STACKSAVE ||
            ins->op == PIR_OP_STACKRESTORE || ins->op == PIR_OP_INVOKE ||
            ins->op == PIR_OP_RESUME ||
            ins->op == PIR_OP_VA_START || ins->op == PIR_OP_VA_COPY ||
            ins->op == PIR_OP_VA_ARG || ins->op == PIR_OP_VA_END) {
            return false;
        }
        uint32_t eff = pir_inst_effects(mod, fn, ins);
        if ((eff & (PIR_EFF_REAL_CALL | PIR_EFF_MEM_BARRIER)) != 0u) {
            return false;
        }
        if ((ins->flags & PIR_FLAG_VOLATILE) != 0u) {
            return false;
        }
    }
    if (non_dbg_out) *non_dbg_out = cnt;
    if (stores_out)  *stores_out  = n_stores;
    if (loads_out)   *loads_out   = n_loads;
    return cnt >= 1u;
}

static uint32_t swtd_count_distinct_targets(const PirInst *sw) {
    uint32_t nt = pir_inst_target_count(sw);
    uint32_t uniq = 0u;
    for (uint32_t i = 0u; i < nt; ++i) {
        PirBlockId t = pir_inst_target_const(sw, i)->target;
        bool seen = false;
        for (uint32_t j = 0u; j < i; ++j) {
            if (pir_inst_target_const(sw, j)->target == t) {
                seen = true;
                break;
            }
        }
        if (!seen) uniq++;
    }
    return uniq;
}

bool pir_opt_switch_tail_dup(PirModule *mod, PirFunction *fn, const PirTargetSpec *target) {
    if (!mod || !fn || fn->blocks.len < 3u) return false;

    /* Target generalization: skip small flash-constrained 8/16-bit MCUs without
     * indirect branch predictors or with tight register files. */
    if (target != NULL) {
        if (target->ptr_bytes < 4u || !target->caps.has_switch) return false;
        if (target->caps.alloc_gpr > 0u && target->caps.alloc_gpr < 8u) return false;
    }

    bool shared_jt = (target == NULL || pir_target_has_shared_jtable(target));
    uint8_t ptr_bytes = target ? target->ptr_bytes : 8u;

    /* Quick scan: skip functions with no jump-table-eligible or FSM-candidate switch
     * in a non-entry block. */
    bool has_cand_sw = false;
    for (uint32_t b = 1u; b < fn->blocks.len; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        if (swtd_switch_is_jtable_eligible(target, term, NULL) ||
            (term->op == PIR_OP_SWITCH && term->switch_case_count >= 3u && blk->params.len > 0u)) {
            has_cand_sw = true;
            break;
        }
    }
    if (!has_cand_sw) return false;

    bool has_rt = pir_fn_has_returns_twice(mod, fn);

    PirCfg cfg;
    PirDom dom;
    pir_cfg_build(&cfg, fn);
    pir_dom_build(&dom, &cfg);

    typedef struct {
        PirBlockId pred;
        uint32_t   pred_ti;
        bool       is_br;
        uint32_t   const_ti;
    } SwtdEdge;

    uint32_t orig_nb = fn->blocks.len;
    uint32_t arr_cap = orig_nb;
    bool any_changed  = false;
    bool need_mem2reg = false;
    uint32_t func_cloned_insts   = 0u;
    uint32_t func_inline_entries = 0u;
    const uint32_t LARGE_VM_UNIQ_TGTS    = 16u;
    const uint32_t MAX_FUNC_CLONED_INSTS = shared_jt ? 1024u : 256u;
    const uint32_t MAX_FUNC_MED_INSTS    = shared_jt ? 640u : 256u;
    const uint32_t MAX_INLINE_ENTRIES    = 128u;

    uint8_t    *in_cycle   = (uint8_t *)calloc(arr_cap, sizeof(uint8_t));
    PirBlockId *origin_tgt = (PirBlockId *)malloc(arr_cap * sizeof(PirBlockId));
    PirBlockId *bfs_q      = (PirBlockId *)malloc(arr_cap * sizeof(PirBlockId));
    SwtdEdge   *jmp_edges  = (SwtdEdge *)malloc(arr_cap * sizeof(SwtdEdge));
    SwtdEdge   *fsm_edges  = (SwtdEdge *)malloc((size_t)arr_cap * 2u * sizeof(SwtdEdge));
    if (!in_cycle || !origin_tgt || !bfs_q || !jmp_edges || !fsm_edges) abort();

    for (uint32_t h = 1u; h < orig_nb; ++h) {
        uint32_t nb = fn->blocks.len;
        if (nb > arr_cap) {
            arr_cap = nb;
            in_cycle   = (uint8_t *)realloc(in_cycle, arr_cap * sizeof(uint8_t));
            origin_tgt = (PirBlockId *)realloc(origin_tgt, arr_cap * sizeof(PirBlockId));
            bfs_q      = (PirBlockId *)realloc(bfs_q, arr_cap * sizeof(PirBlockId));
            jmp_edges  = (SwtdEdge *)realloc(jmp_edges, arr_cap * sizeof(SwtdEdge));
            fsm_edges  = (SwtdEdge *)realloc(fsm_edges, (size_t)arr_cap * 2u * sizeof(SwtdEdge));
            if (!in_cycle || !origin_tgt || !bfs_q || !jmp_edges || !fsm_edges) abort();
        }
        if (!cfg.reachable[h]) continue;
        if (func_cloned_insts >= MAX_FUNC_CLONED_INSTS) break;
        const PirBlock *hblk = &fn->blocks.data[h];
        if (hblk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[hblk->insts.data[hblk->insts.len - 1u]];
        if (term->op != PIR_OP_SWITCH) continue;

        uint32_t sw_span = 0u;
        bool is_jtable_cand = swtd_switch_is_jtable_eligible(target, term, &sw_span);
        if (is_jtable_cand && !shared_jt && sw_span > 32u) is_jtable_cand = false;

        /* Gate to genuine VM/interpreter dispatch loops (>= 10 distinct targets with jtable),
         * OR 4+ state constant-transition FSM loops (>= 50% backedges pass a constant state
         * discriminant for a header PHI, turning switch dispatch into direct `jmp T`). */
        uint32_t uniq_t = swtd_count_distinct_targets(term);
        if (uniq_t < 4u) continue;
        if ((!is_jtable_cand || uniq_t < 10u) && hblk->params.len == 0u) continue;

        uint32_t h_insts = 0u, h_stores = 0u, h_loads = 0u;
        if (!swtd_header_cloneable(mod, fn, hblk, &h_insts, &h_stores, &h_loads)) continue;

        /* Identify blocks reachable from H's switch targets (blocks inside the dispatch
         * cycle/loop, excluding loop preheaders). */
        memset(in_cycle, 0, nb);
        uint32_t qh = 0u, qt = 0u;
        uint32_t nt = pir_inst_target_count(term);
        for (uint32_t ti = 0u; ti < nt; ++ti) {
            PirBlockId succ = pir_inst_target_const(term, ti)->target;
            if (succ < nb && succ != h && !in_cycle[succ]) {
                in_cycle[succ]   = 1u;
                origin_tgt[succ] = succ;
                bfs_q[qt++]      = succ;
            }
        }
        while (qh < qt) {
            PirBlockId cur = bfs_q[qh++];
            const PirBlock *cb = &fn->blocks.data[cur];
            if (cb->insts.len == 0u) continue;
            const PirInst *ct = &fn->insts.data[cb->insts.data[cb->insts.len - 1u]];
            uint32_t cnt = pir_inst_target_count(ct);
            for (uint32_t ti = 0u; ti < cnt; ++ti) {
                PirBlockId s = pir_inst_target_const(ct, ti)->target;
                if (s < nb && s != h && !in_cycle[s]) {
                    in_cycle[s]   = 1u;
                    origin_tgt[s] = origin_tgt[cur];
                    bfs_q[qt++]   = s;
                }
            }
        }

        /* Check if a header block param directly drives the switch discriminant. */
        uint32_t k_disc = UINT32_MAX;
        if (hblk->params.len > 0u) {
            for (uint32_t pk = 0u; pk < hblk->params.len; ++pk) {
                uint32_t dummy_ti = 0u;
                if (eval_const_term_target(fn, h, pk, 0u, ptr_bytes, &dummy_ti)) {
                    k_disc = pk;
                    break;
                }
            }
        }

        /* Collect in-cycle JMP predecessors and constant-state FSM backedges targeting H. */
        uint32_t n_dup = 0u;
        uint32_t n_fsm_const = 0u;
        uint32_t n_in_cycle_edges = 0u;
        uint32_t total_in_edges = 0u;
        uint32_t total_preds = cfg.preds[h].len;
        for (uint32_t pi = 0u; pi < total_preds; ++pi) {
            PirBlockId p = cfg.preds[h].data[pi];
            if (p >= nb || !cfg.reachable[p]) continue;
            bool seen_p = false;
            for (uint32_t prev = 0u; prev < pi; ++prev) {
                if (cfg.preds[h].data[prev] == p) { seen_p = true; break; }
            }
            if (seen_p) continue;
            const PirBlock *pb = &fn->blocks.data[p];
            if (pb->insts.len == 0u) continue;
            const PirInst *pt = &fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
            uint32_t pnt = pir_inst_target_count(pt);
            for (uint32_t pti = 0u; pti < pnt; ++pti) {
                if (pir_inst_target_const(pt, pti)->target == h) total_in_edges++;
            }
            if (p == h || !in_cycle[p]) continue;

            if (pt->op == PIR_OP_JMP && pt->targets[0].target == h) {
                bool dup = false;
                for (uint32_t k = 0u; k < n_dup; ++k) {
                    if (jmp_edges[k].pred == p) { dup = true; break; }
                }
                if (!dup) {
                    uint32_t c_ti = UINT32_MAX;
                    if (k_disc != UINT32_MAX && pt->targets[0].arg_count == hblk->params.len) {
                        uint64_t cv = 0u;
                        uint32_t rti = 0u;
                        if (pir_op_const_int(fn, pt->targets[0].args[k_disc], &cv) &&
                            eval_const_term_target(fn, h, k_disc, cv, ptr_bytes, &rti) &&
                            rti < nt && pir_inst_target_const(term, rti)->target != h) {
                            c_ti = rti;
                        }
                    }
                    SwtdEdge e;
                    e.pred     = p;
                    e.pred_ti  = 0u;
                    e.is_br    = false;
                    e.const_ti = c_ti;
                    jmp_edges[n_dup++] = e;
                    n_in_cycle_edges++;
                    if (c_ti != UINT32_MAX && n_fsm_const < arr_cap * 2u) {
                        fsm_edges[n_fsm_const++] = e;
                    }
                }
            } else if (pt->op == PIR_OP_BR && k_disc != UINT32_MAX) {
                for (uint32_t pti = 0u; pti < 2u; ++pti) {
                    if (pt->targets[pti].target != h) continue;
                    bool dup = false;
                    for (uint32_t k = 0u; k < n_fsm_const; ++k) {
                        if (fsm_edges[k].pred == p && fsm_edges[k].is_br &&
                            fsm_edges[k].pred_ti == pti) {
                            dup = true;
                            break;
                        }
                    }
                    if (dup) continue;
                    n_in_cycle_edges++;
                    if (pt->targets[pti].arg_count == hblk->params.len) {
                        uint64_t cv = 0u;
                        uint32_t rti = 0u;
                        if (pir_op_const_int(fn, pt->targets[pti].args[k_disc], &cv) &&
                            eval_const_term_target(fn, h, k_disc, cv, ptr_bytes, &rti) &&
                            rti < nt && pir_inst_target_const(term, rti)->target != h &&
                            n_fsm_const < arr_cap * 2u) {
                            SwtdEdge e;
                            e.pred     = p;
                            e.pred_ti  = pti;
                            e.is_br    = true;
                            e.const_ti = rti;
                            fsm_edges[n_fsm_const++] = e;
                        }
                    }
                }
            }
        }

        /* Determine whether H qualifies as a dynamic VM jtable loop or a constant-state FSM. */
        bool is_vm_jtable = (is_jtable_cand && uniq_t >= 10u && n_dup >= 2u);
        if (is_vm_jtable && n_dup == total_in_edges) {
            if (n_dup < 3u) is_vm_jtable = false;
        }
        if (is_vm_jtable && uniq_t < 12u) {
            uint32_t chk_n = (n_dup == total_in_edges) ? (n_dup - 1u) : n_dup;
            uint32_t distinct_srcs = 0u;
            for (uint32_t k = 0u; k < chk_n; ++k) {
                PirBlockId orig = origin_tgt[jmp_edges[k].pred];
                bool seen_src = false;
                for (uint32_t m = 0u; m < k; ++m) {
                    if (origin_tgt[jmp_edges[m].pred] == orig) { seen_src = true; break; }
                }
                if (!seen_src) distinct_srcs++;
            }
            if (distinct_srcs < 4u) is_vm_jtable = false;
        }

        bool is_fsm_const = (k_disc != UINT32_MAX &&
                             uniq_t >= 4u &&
                             h_insts <= 12u &&
                             n_fsm_const >= 2u &&
                             n_in_cycle_edges > 0u &&
                             n_fsm_const * 2u >= n_in_cycle_edges);
        if (is_fsm_const && n_fsm_const == total_in_edges && n_fsm_const < 3u) {
            is_fsm_const = false;
        }

        if (!is_vm_jtable && !is_fsm_const) continue;

        SwtdEdge *work = is_vm_jtable ? jmp_edges : fsm_edges;
        uint32_t n_work = is_vm_jtable ? n_dup : n_fsm_const;
        /* Keep at least 1 other incoming edge (e.g. loop preheader) so H stays reachable. */
        if (n_work >= total_in_edges) {
            if (total_in_edges <= 2u) continue;
            n_work = total_in_edges - 1u;
        }
        if (n_work < 2u) continue;

        /* Hoist pure loop-invariant instructions from H into idom[h] so they do not
         * unnecessarily become live-out values requiring SSA repair. */
        PirBlockId idom_h = (h < dom.num_blocks) ? dom.idom[h] : PIR_INVALID_ID;
        if (idom_h != PIR_INVALID_ID && idom_h < nb && idom_h != h &&
            fn->blocks.data[idom_h].insts.len > 0u) {
            uint32_t keep = 0u;
            PirBlock *hb_mut = &fn->blocks.data[h];
            for (uint32_t j = 0u; j < hb_mut->insts.len; ++j) {
                PirInstId iid = hb_mut->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                bool can_hoist = false;
                if (j + 1u < hb_mut->insts.len && !pir_inst_is_dbg(ins) &&
                    ins->results[0] != PIR_INVALID_ID && ins->results[1] == PIR_INVALID_ID &&
                    (pir_inst_effects(mod, fn, ins) & PIR_EFF_PURE_HOISTABLE) != 0u) {
                    can_hoist = true;
                    for (uint32_t oi = 0u; oi < ins->operand_count; ++oi) {
                        if (ins->operands[oi].kind == PIR_OPER_VAL) {
                            PirValueId ov = ins->operands[oi].u.val;
                            if (ov >= fn->values.len || fn->values.data[ov].def_block == h) {
                                can_hoist = false;
                                break;
                            }
                        }
                    }
                }
                if (can_hoist) {
                    PirInst *hins = &fn->insts.data[iid];
                    pir_inst_clear_spec_flags(hins);
                    fn->values.data[hins->results[0]].def_block = idom_h;
                    PirBlock *ib = &fn->blocks.data[idom_h];
                    uint32_t pos = ib->insts.len - 1u;
                    PIR_VEC_PUSH(&ib->insts, ib->insts.data[pos]);
                    ib->insts.data[pos] = iid;
                } else {
                    hb_mut->insts.data[keep++] = iid;
                }
            }
            hb_mut->insts.len = keep;
            h_insts = pir_block_non_dbg_count(fn, &fn->blocks.data[h]);
        }

        /* Collect all values defined in H (params + inst results) that are used outside H. */
        PirValueId live_out[32];
        uint32_t   n_live_out = 0u;
        bool       live_out_ok = true;
        {
            const PirBlock *hb_cur = &fn->blocks.data[h];
            /* Candidate defs from H's block params and instructions. */
            PirValueId h_defs[64];
            uint32_t   n_h_defs = 0u;
            for (uint32_t pk = 0u; pk < hb_cur->params.len; ++pk) {
                if (n_h_defs >= 64u) { live_out_ok = false; break; }
                h_defs[n_h_defs++] = hb_cur->params.data[pk];
            }
            for (uint32_t j = 0u; j < hb_cur->insts.len && live_out_ok; ++j) {
                const PirInst *ins = &fn->insts.data[hb_cur->insts.data[j]];
                uint32_t rc = pir_inst_result_count(ins);
                for (uint32_t r = 0u; r < rc; ++r) {
                    PirValueId rv = pir_inst_result(ins, r);
                    if (rv != PIR_INVALID_ID) {
                        if (n_h_defs >= 64u) { live_out_ok = false; break; }
                        h_defs[n_h_defs++] = rv;
                    }
                }
            }
            for (uint32_t di = 0u; di < n_h_defs && live_out_ok; ++di) {
                PirValueId dv = h_defs[di];
                bool used_out = false;
                bool used_unreach = false;
                for (uint32_t b = 0u; b < nb; ++b) {
                    if (b == h) continue;
                    if (pir_block_uses_val(fn, &fn->blocks.data[b], dv)) {
                        if (!cfg.reachable[b]) { used_unreach = true; break; }
                        used_out = true;
                    }
                }
                if (used_unreach) { live_out_ok = false; break; }
                if (used_out) {
                    PirType dty = fn->values.data[dv].type;
                    if (!pir_type_is_ssa(dty) || n_live_out >= 32u) {
                        live_out_ok = false;
                        break;
                    }
                    live_out[n_live_out++] = dv;
                }
            }
        }
        if (!live_out_ok) continue;

        /* If H has live-out values, SSA repair uses temp entry allocas + mem2reg, which
         * cannot promote across returns_twice (setjmp) and inserts block params on switch
         * cases (creating per-site edge-copy blocks that break jump-table sharing on huge
         * switches). Gate live-out IR cloning to compact switches (<= 16 targets for dynamic
         * VM cloning; FSM direct-jmp threading adds only 1 edge per site so <= 32 targets). */
        if (n_live_out > 0u) {
            if (has_rt) continue;
            if (is_vm_jtable) {
                if (uniq_t > 16u) continue;
                uint32_t max_lo_clones = 64u / (uniq_t > 0u ? uniq_t : 1u);
                if (max_lo_clones < 2u) continue;
                if (n_work > max_lo_clones) n_work = max_lo_clones;
            } else {
                if (uniq_t > 32u) continue;
                if (n_work > 24u) n_work = 24u;
            }
        }

        /* Enforce per-switch and per-function code-size budgets consistent with
         * pir_mir_tail_dup_switches: clean register-fetch dispatch headers get full
         * IR capacity; memory-heavy / store-writing / large headers and FSM loops cap tightly. */
        uint32_t max_per_sw;
        uint32_t sw_max_func;
        if (is_vm_jtable) {
            bool is_large_vm = (shared_jt && uniq_t >= LARGE_VM_UNIQ_TGTS);
            max_per_sw       = shared_jt ? (is_large_vm ? 64u : 48u) : 4u;
            sw_max_func      = is_large_vm ? MAX_FUNC_CLONED_INSTS : MAX_FUNC_MED_INSTS;
            if (h_stores > 0u || h_loads >= 2u || h_insts > 10u) {
                if (max_per_sw  > 12u)  max_per_sw  = 12u;
                if (sw_max_func > 256u) sw_max_func = 256u;
            } else if (h_insts > 8u) {
                if (max_per_sw  > 32u)  max_per_sw  = 32u;
                if (sw_max_func > 512u) sw_max_func = 512u;
            }
        } else {
            max_per_sw  = 24u;
            sw_max_func = 256u;
            if (h_stores > 0u || h_loads >= 2u || h_insts > 6u) {
                max_per_sw  = 12u;
                sw_max_func = 192u;
            }
        }
        if (func_cloned_insts >= sw_max_func) continue;
        if (n_work > max_per_sw) n_work = max_per_sw;
        uint32_t per_clone_cost = h_insts + n_live_out;
        if (per_clone_cost == 0u) per_clone_cost = 1u;
        uint32_t rem_insts = sw_max_func - func_cloned_insts;
        if (n_work * per_clone_cost > rem_insts) {
            n_work = rem_insts / per_clone_cost;
        }
        if (is_vm_jtable && !shared_jt) {
            uint32_t rem_ent = (func_inline_entries < MAX_INLINE_ENTRIES)
                               ? (MAX_INLINE_ENTRIES - func_inline_entries) : 0u;
            if (sw_span > 0u && n_work * sw_span > rem_ent) {
                n_work = rem_ent / sw_span;
            }
        }
        if (n_work < 2u) continue;

        /* Step A: Spill live-out values of H to fresh entry allocas so every outside-H use
         * loads from the alloca BEFORE we clone H into predecessors. */
        if (n_live_out > 0u) {
            PirType tptr = pir_type_scalar(PIR_SCALAR_PTR);
            uint32_t h_ln = fn->blocks.data[h].src_line;
            PirValueId slots[32];
            uint32_t   slot_aligns[32];
            PirType    slot_types[32];

            for (uint32_t li = 0u; li < n_live_out; ++li) {
                PirValueId dv = live_out[li];
                PirType dty = fn->values.data[dv].type;
                uint32_t dbytes = pir_type_bits(dty, ptr_bytes) / 8u;
                if (dbytes == 0u) dbytes = 1u;
                uint32_t dalign = dbytes;
                if (dalign > 16u) dalign = 16u;
                if (target && dalign > pir_target_max_native_alloca_align(target)) {
                    dalign = pir_target_max_native_alloca_align(target);
                }
                if (dalign == 0u) dalign = 1u;

                PirValueId av = pir_fn_new_val(mod, fn, "swtd_s", tptr, 0u, PIR_INVALID_ID, 0u);
                PirInst al = pir_make_inst(PIR_OP_ALLOCA_PTR, tptr, fn->blocks.data[0].src_line, 0u);
                al.imm_u64    = (uint64_t)dbytes;
                al.align      = dalign;
                al.results[0] = av;
                PirInstId aiid = pir_block_insert_inst_at(fn, 0u, 0u, al);
                fn->values.data[av].def_inst = aiid;

                slots[li]       = av;
                slot_aligns[li] = dalign;
                slot_types[li]  = dty;

                /* Insert `store %dv, %av` inside H right after dv is defined
                 * (or at position 0 of H if dv is a block param of H). */
                uint32_t ins_pos = 0u;
                if (fn->values.data[dv].def_inst != PIR_INVALID_ID) {
                    const PirBlock *hb_s = &fn->blocks.data[h];
                    for (uint32_t j = 0u; j < hb_s->insts.len; ++j) {
                        if (hb_s->insts.data[j] == fn->values.data[dv].def_inst) {
                            ins_pos = j + 1u;
                            break;
                        }
                    }
                }
                PirInst st = pir_make_inst(PIR_OP_STORE, dty, h_ln, 0u);
                st.align         = dalign;
                st.operand_count = 2u;
                st.operands      = pir_alloc_ops(mod, 2u);
                st.operands[0]   = pir_op_val(dv, dty);
                st.operands[1]   = pir_op_val(av, tptr);
                pir_block_insert_inst_at(fn, h, ins_pos, st);
            }

            /* Rewrite all non-debug uses of live_out[0..n_live_out-1] in every reachable
             * block B != H to load from slots[li] at the top of B. */
            for (uint32_t b = 0u; b < nb; ++b) {
                if (b == h || !cfg.reachable[b]) continue;
                for (uint32_t li = 0u; li < n_live_out; ++li) {
                    PirValueId dv = live_out[li];
                    if (!pir_block_uses_val(fn, &fn->blocks.data[b], dv)) continue;

                    PirValueId lv = pir_fn_new_val(mod, fn, "swtd_l", slot_types[li],
                                                   b, PIR_INVALID_ID, 0u);
                    PirInst ld = pir_make_inst(PIR_OP_LOAD, slot_types[li],
                                               fn->blocks.data[b].src_line, 0u);
                    ld.align         = slot_aligns[li];
                    ld.operand_count = 1u;
                    ld.operands      = pir_alloc_ops(mod, 1u);
                    ld.operands[0]   = pir_op_val(slots[li], tptr);
                    ld.results[0]    = lv;
                    PirInstId liid = pir_block_insert_inst_at(fn, b, 0u, ld);
                    fn->values.data[lv].def_inst = liid;

                    PirBlock *bm = &fn->blocks.data[b];
                    for (uint32_t j = 1u; j < bm->insts.len; ++j) {
                        PirInst *ins = &fn->insts.data[bm->insts.data[j]];
                        if (pir_inst_is_dbg(ins)) continue;
                        pir_ops_replace_val(ins->operands, ins->operand_count, dv, lv);
                        uint32_t nt2 = pir_inst_target_count(ins);
                        for (uint32_t ti = 0u; ti < nt2; ++ti) {
                            PirBranchTarget *bt = pir_inst_target(ins, ti);
                            pir_ops_replace_val(bt->args, bt->arg_count, dv, lv);
                        }
                    }
                }
            }
            need_mem2reg = true;
        }

        /* Step B: Snapshot H's non-debug instructions and block params before cloning. */
        uint32_t orig_nvals = fn->values.len;
        uint32_t h_nparams  = fn->blocks.data[h].params.len;
        PirValueId *h_params = h_nparams > 0u
            ? (PirValueId *)malloc(h_nparams * sizeof(PirValueId)) : NULL;
        PirType *h_ptypes = h_nparams > 0u
            ? (PirType *)malloc(h_nparams * sizeof(PirType)) : NULL;
        if (h_nparams > 0u && (!h_params || !h_ptypes)) abort();
        for (uint32_t pk = 0u; pk < h_nparams; ++pk) {
            h_params[pk] = fn->blocks.data[h].params.data[pk];
            h_ptypes[pk] = fn->values.data[h_params[pk]].type;
        }

        uint32_t h_raw_len = fn->blocks.data[h].insts.len;
        PirInstId *h_iids = (PirInstId *)malloc(h_raw_len * sizeof(PirInstId));
        if (!h_iids) abort();
        uint32_t h_ninsts = 0u;
        for (uint32_t j = 0u; j < h_raw_len; ++j) {
            PirInstId iid = fn->blocks.data[h].insts.data[j];
            if (!pir_inst_is_dbg(&fn->insts.data[iid])) {
                h_iids[h_ninsts++] = iid;
            }
        }
        PirInst orig_term_snap = fn->insts.data[h_iids[h_ninsts - 1u]];

        PirValueId *val_map = (PirValueId *)malloc((orig_nvals > 0u ? orig_nvals : 1u) * sizeof(PirValueId));
        if (!val_map) abort();

        bool h_changed = false;
        for (uint32_t di = 0u; di < n_work; ++di) {
            SwtdEdge we = work[di];
            PirBlockId p = we.pred;
            PirBlock *pb = &fn->blocks.data[p];
            PirInstId pj_iid = pb->insts.data[pb->insts.len - 1u];
            PirInst pj_snap  = fn->insts.data[pj_iid];
            uint32_t edge_ti = we.is_br ? we.pred_ti : 0u;
            if (we.is_br) {
                if (pj_snap.op != PIR_OP_BR || edge_ti >= 2u ||
                    pj_snap.targets[edge_ti].target != h) {
                    continue;
                }
            } else {
                if (pj_snap.op != PIR_OP_JMP || pj_snap.targets[0].target != h) continue;
            }

            uint32_t argc = pj_snap.targets[edge_ti].arg_count;
            PirOperand *jargs = (argc > 0u) ? (PirOperand *)malloc(argc * sizeof(PirOperand)) : NULL;
            if (argc > 0u && !jargs) abort();
            for (uint32_t k = 0u; k < argc; ++k) jargs[k] = pj_snap.targets[edge_ti].args[k];

            /* Choose target block: inline directly into P for JMP, or split a dedicated
             * 0-param stub for BR edges so P's branch loses its block-param edge args. */
            PirBlockId dst_b = p;
            if (we.is_br) {
                dst_b = pir_fn_new_block(mod, fn, "swtd_f", pj_snap.src_line);
                fn->insts.data[pj_iid].targets[edge_ti].target    = dst_b;
                fn->insts.data[pj_iid].targets[edge_ti].args      = NULL;
                fn->insts.data[pj_iid].targets[edge_ti].arg_count = 0u;
            } else {
                fn->blocks.data[p].insts.len--;
            }

            for (uint32_t v = 0u; v < orig_nvals; ++v) val_map[v] = PIR_INVALID_ID;
            for (uint32_t k = 0u; k < h_nparams && k < argc; ++k) {
                if (jargs[k].kind == PIR_OPER_VAL) {
                    val_map[h_params[k]] = jargs[k].u.val;
                } else {
                    val_map[h_params[k]] = pir_emit_materialize_op(
                        mod, fn, dst_b, &fn->blocks.data[dst_b].insts,
                        PIR_INVALID_ID, "swtd_p", h_ptypes[k], jargs[k],
                        pj_snap.src_line, pj_snap.loc_idx);
                }
            }
            free(jargs);

            if (we.const_ti != UINT32_MAX) {
                for (uint32_t j = 0u; j + 1u < h_ninsts; ++j) {
                    PirInst orig = fn->insts.data[h_iids[j]];
                    PirInst ni = pir_clone_inst_remapped(mod, fn, dst_b, &orig,
                                                         val_map, orig_nvals,
                                                         NULL, 0u, "swtd");
                    pir_fn_append_inst(fn, &fn->blocks.data[dst_b].insts, ni);
                }
                PirBranchTarget dst_bt = clone_branch_target(
                    mod, *pir_inst_target_const(&orig_term_snap, we.const_ti));
                for (uint32_t ai = 0u; ai < dst_bt.arg_count; ++ai) {
                    if (dst_bt.args[ai].kind == PIR_OPER_VAL &&
                        dst_bt.args[ai].u.val < orig_nvals &&
                        val_map[dst_bt.args[ai].u.val] != PIR_INVALID_ID) {
                        dst_bt.args[ai].u.val = val_map[dst_bt.args[ai].u.val];
                    }
                }
                PirInst tj = pir_make_inst(PIR_OP_JMP, pir_type_scalar(PIR_SCALAR_VOID),
                                           orig_term_snap.src_line, orig_term_snap.loc_idx);
                tj.targets[0] = dst_bt;
                pir_fn_append_inst(fn, &fn->blocks.data[dst_b].insts, tj);
                func_cloned_insts += h_ninsts;
            } else {
                for (uint32_t j = 0u; j < h_ninsts; ++j) {
                    PirInst orig = fn->insts.data[h_iids[j]];
                    PirInst ni = pir_clone_inst_remapped(mod, fn, dst_b, &orig,
                                                         val_map, orig_nvals,
                                                         NULL, 0u, "swtd");
                    pir_fn_append_inst(fn, &fn->blocks.data[dst_b].insts, ni);
                }
                func_cloned_insts += h_ninsts;
                if (!shared_jt) func_inline_entries += sw_span;
            }
            any_changed = true;
            h_changed   = true;
        }

        free(val_map);
        free(h_iids);
        free(h_params);
        free(h_ptypes);

        if (h_changed) {
            pir_dom_destroy(&dom);
            pir_cfg_destroy(&cfg);
            pir_cfg_build(&cfg, fn);
            pir_dom_build(&dom, &cfg);
        }
    }

    free(fsm_edges);
    free(jmp_edges);
    free(bfs_q);
    free(origin_tgt);
    free(in_cycle);
    pir_dom_destroy(&dom);
    pir_cfg_destroy(&cfg);

    if (any_changed) {
        if (need_mem2reg) {
            pir_opt_mem2reg_ex(mod, fn, target, true);
        }
        pir_fn_sanitize_dbg_refs(fn);
    }
    return any_changed;
}
