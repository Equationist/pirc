/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

#include "analysis/cfg.h"
#include "analysis/dom.h"
#include "analysis/loops.h"

/* =========================================================================
 * Immediate Evaluation
 * ========================================================================= */

uint64_t pir_isel_eval_imm_u64(const PirOperand *op) {
    if (op->kind == PIR_OPER_IMM_INT) {
        return op->u.imm_int.is_negative ? (UINT64_C(0) - op->u.imm_int.lo) : op->u.imm_int.lo;
    }
    if (op->kind == PIR_OPER_IMM_FLOAT) {
        return op->u.imm_float.bits;
    }
    return 0u;
}

/* =========================================================================
 * Float-to-Integer Mode & Exact IEEE-754 f64 Bounds
 * ========================================================================= */

PirFptoiMode pir_isel_fptoi_mode(uint32_t inst_flags) {
    if ((inst_flags & PIR_FLAG_TRAP) != 0u)   return PIR_FPTOI_TRAP;
    if ((inst_flags & PIR_FLAG_UNSAFE) != 0u) return PIR_FPTOI_UNSAFE;
    return PIR_FPTOI_SAT;
}

PirFptoiBounds pir_isel_fptoi_bounds(bool is_signed, uint8_t dst_width) {
    PirFptoiBounds b;
    memset(&b, 0, sizeof(b));
    if (is_signed) {
        if (dst_width == 1u) {
            b.lo_f64_bits = UINT64_C(0xC060200000000000); /* -129.0 (excl) */
            b.hi_f64_bits = UINT64_C(0x4060000000000000); /*  128.0 (excl) */
            b.lo_use_lt   = false;
            b.sat_min     = UINT64_C(0xFFFFFFFFFFFFFF80);
            b.sat_max     = UINT64_C(127);
        } else if (dst_width == 2u) {
            b.lo_f64_bits = UINT64_C(0xC0E0002000000000); /* -32769.0 (excl) */
            b.hi_f64_bits = UINT64_C(0x40E0000000000000); /*  32768.0 (excl) */
            b.lo_use_lt   = false;
            b.sat_min     = UINT64_C(0xFFFFFFFFFFFF8000);
            b.sat_max     = UINT64_C(32767);
        } else if (dst_width == 4u) {
            b.lo_f64_bits = UINT64_C(0xC1E0000000200000); /* -2147483649.0 (excl) */
            b.hi_f64_bits = UINT64_C(0x41E0000000000000); /*  2147483648.0 (excl) */
            b.lo_use_lt   = false;
            b.sat_min     = UINT64_C(0xFFFFFFFF80000000);
            b.sat_max     = UINT64_C(0x7FFFFFFF);
        } else {
            b.lo_f64_bits = UINT64_C(0xC3E0000000000000); /* -2^63 (incl; ULP=2048) */
            b.hi_f64_bits = UINT64_C(0x43E0000000000000); /*  2^63 (excl) */
            b.lo_use_lt   = true;
            b.sat_min     = UINT64_C(0x8000000000000000);
            b.sat_max     = UINT64_C(0x7FFFFFFFFFFFFFFF);
        }
    } else {
        b.lo_f64_bits = UINT64_C(0xBFF0000000000000); /* -1.0 (excl: -0.999 -> 0 is valid!) */
        b.lo_use_lt   = false;
        b.sat_min     = 0u;
        if (dst_width == 1u) {
            b.hi_f64_bits = UINT64_C(0x4070000000000000); /* 256.0 */
            b.sat_max     = UINT64_C(255);
        } else if (dst_width == 2u) {
            b.hi_f64_bits = UINT64_C(0x40F0000000000000); /* 65536.0 */
            b.sat_max     = UINT64_C(65535);
        } else if (dst_width == 4u) {
            b.hi_f64_bits = UINT64_C(0x41F0000000000000); /* 2^32 */
            b.sat_max     = UINT64_C(0xFFFFFFFF);
        } else {
            b.hi_f64_bits = UINT64_C(0x43F0000000000000); /* 2^64 */
            b.sat_max     = UINT64_MAX;
        }
    }
    return b;
}

static uint64_t f64_bits_to_f32_bits(uint64_t f64_bits) {
    double d = 0.0;
    memcpy(&d, &f64_bits, sizeof(d));
    float f = (float)d;
    uint32_t fb = 0u;
    memcpy(&fb, &f, sizeof(fb));
    return (uint64_t)fb;
}

PirFptoiBounds pir_isel_fptoi_bounds_for_src(bool is_signed, uint8_t dst_w, bool src_is_f64) {
    PirFptoiBounds b = pir_isel_fptoi_bounds(is_signed, dst_w);
    if (!src_is_f64) {
        b.lo_f64_bits = f64_bits_to_f32_bits(b.lo_f64_bits);
        b.hi_f64_bits = f64_bits_to_f32_bits(b.hi_f64_bits);
        if (is_signed && dst_w == 4u) b.lo_use_lt = true;
    }
    return b;
}

/* =========================================================================
 * Comparison Opcode -> MCond Tables
 * ========================================================================= */

MCond pir_isel_icmp_to_mcond(PirOpcode op) {
    switch ((unsigned)op) {
        case PIR_OP_CMP_EQ:   return MCOND_EQ;
        case PIR_OP_CMP_NE:   return MCOND_NE;
        case PIR_OP_CMP_LT_S: return MCOND_LT;
        case PIR_OP_CMP_LE_S: return MCOND_LE;
        case PIR_OP_CMP_GT_S: return MCOND_GT;
        case PIR_OP_CMP_GE_S: return MCOND_GE;
        case PIR_OP_CMP_LT_U: return MCOND_CC;
        case PIR_OP_CMP_LE_U: return MCOND_LS;
        case PIR_OP_CMP_GT_U: return MCOND_HI;
        case PIR_OP_CMP_GE_U: return MCOND_CS;
        default:              return MCOND_EQ;
    }
}

MCond pir_isel_fcmp_to_mcond(PirOpcode op, uint32_t *out_unord) {
    uint32_t unord = 0u;
    MCond cc = MCOND_EQ;
    switch ((unsigned)op) {
        case PIR_OP_FCMP_OEQ: cc = MCOND_EQ; unord = 0u; break;
        case PIR_OP_FCMP_ONE: cc = MCOND_NE; unord = 0u; break;
        case PIR_OP_FCMP_OLT: cc = MCOND_LT; unord = 0u; break;
        case PIR_OP_FCMP_OLE: cc = MCOND_LE; unord = 0u; break;
        case PIR_OP_FCMP_OGT: cc = MCOND_GT; unord = 0u; break;
        case PIR_OP_FCMP_OGE: cc = MCOND_GE; unord = 0u; break;
        case PIR_OP_FCMP_UEQ: cc = MCOND_EQ; unord = 1u; break;
        case PIR_OP_FCMP_UNE: cc = MCOND_NE; unord = 1u; break;
        case PIR_OP_FCMP_ULT: cc = MCOND_LT; unord = 1u; break;
        case PIR_OP_FCMP_ULE: cc = MCOND_LE; unord = 1u; break;
        case PIR_OP_FCMP_UGT: cc = MCOND_GT; unord = 1u; break;
        case PIR_OP_FCMP_UGE: cc = MCOND_GE; unord = 1u; break;
        default: break;
    }
    if (out_unord) *out_unord = unord;
    return cc;
}

/* =========================================================================
 * Call Signature & Multi-Return Helpers
 * ========================================================================= */

static const PirFunction *sym_cache_find_func(const PirModule *mod, const char *cname);

void pir_isel_collect_call_sig(const PirModule *mod, const PirInst *inst,
                               PirCallSigInfo *out) {
    memset(out, 0, sizeof(*out));
    out->is_ind      = (inst->op == PIR_OP_CALL_INDIRECT);
    out->nargs       = (inst->operand_count > 1u) ? (inst->operand_count - 1u) : 0u;
    out->fixed_count = out->nargs;
    out->ret_type    = inst->ty;

    if (!out->is_ind && inst->operand_count >= 1u &&
        inst->operands[0].kind == PIR_OPER_SYM) {
        const PirFunction *cf = NULL;
        if (inst->operands[0].u.sym.is_func &&
            inst->operands[0].u.sym.id < mod->funcs.len) {
            cf = &mod->funcs.data[inst->operands[0].u.sym.id];
        } else if (inst->operands[0].u.sym.name) {
            cf = sym_cache_find_func(mod, inst->operands[0].u.sym.name);
        }
        if (cf) {
            out->callee_fn   = cf;
            out->is_variadic = cf->is_variadic;
            out->fixed_count = cf->param_count;
            out->ret_type    = cf->ret_type;
            out->params      = cf->params;
            out->param_count = cf->param_count;
            out->cabi_ret    = cf->cabi_ret;
        }
        if (inst->sig_id < mod->sigs.len) {
            const PirSigDef *sig = &mod->sigs.data[inst->sig_id];
            out->callee_sig  = sig;
            out->is_variadic = sig->is_variadic;
            out->fixed_count = sig->param_count;
            out->ret_type    = sig->ret_type;
            out->params      = sig->params;
            out->param_count = sig->param_count;
            out->cabi_ret    = sig->cabi_ret;
        }
    } else if (out->is_ind && inst->sig_id < mod->sigs.len) {
        const PirSigDef *sig = &mod->sigs.data[inst->sig_id];
        out->callee_sig  = sig;
        out->is_variadic = sig->is_variadic;
        out->fixed_count = sig->param_count;
        out->ret_type    = sig->ret_type;
        out->params      = sig->params;
        out->param_count = sig->param_count;
        out->cabi_ret    = sig->cabi_ret;
    }
}

static bool isel_sym_is_cold_trap(const char *name) {
    if (!name) return false;
    if (pir_sym_is_raw(name)) name++;
    if (strncmp(name, "__a68_trap_", 11u) == 0 ||
        strncmp(name, "__pir_trap_", 11u) == 0 ||
        strncmp(name, "__gnat_rcheck_", 14u) == 0 ||
        strncmp(name, "__ada_raise", 11u) == 0) {
        return true;
    }
    return strcmp(name, "abort") == 0 ||
           strcmp(name, "exit") == 0 ||
           strcmp(name, "_exit") == 0 ||
           strcmp(name, "_Exit") == 0 ||
           strcmp(name, "__assert_fail") == 0 ||
           strcmp(name, "__assert_rtn") == 0 ||
           strcmp(name, "__stack_chk_fail") == 0 ||
           strcmp(name, "__pir_unwind_resume") == 0 ||
           strcmp(name, "longjmp") == 0 ||
           strcmp(name, "_longjmp") == 0 ||
           strcmp(name, "siglongjmp") == 0;
}

static bool isel_sym_is_soft_cold(const char *name) {
    if (!name) return false;
    if (pir_sym_is_raw(name)) name++;
    return strcmp(name, "fprintf") == 0 ||
           strcmp(name, "vfprintf") == 0 ||
           strcmp(name, "perror") == 0;
}

static bool isel_blk_has_call(const PirFunction *fn, PirBlockId b) {
    const PirBlock *blk = &fn->blocks.data[b];
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        PirOpcode op = fn->insts.data[blk->insts.data[j]].op;
        if (op == PIR_OP_CALL || op == PIR_OP_CALL_INDIRECT) return true;
    }
    return false;
}

static const PirModule   *g_isel_cur_mod = NULL;
static const PirFunction *g_isel_cur_fn  = NULL;

void pir_isel_reorder_cfg_hot_cold(const PirModule *mod, const PirFunction *fn, PirCfg *cfg) {
    g_isel_cur_mod = mod;
    g_isel_cur_fn  = mod ? fn : NULL;
    if (!fn || !cfg || cfg->rpo_len <= 2u || fn->blocks.len <= 2u) return;
    uint32_t nb = fn->blocks.len;
    uint32_t rlen = cfg->rpo_len;

    uint8_t *must_cold = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint8_t *is_cold   = (uint8_t *)calloc(nb, sizeof(uint8_t));
    if (!must_cold || !is_cold) abort();

    bool any_cold = false;
    for (uint32_t ri = 0u; ri < rlen; ++ri) {
        PirBlockId b = cfg->rpo[ri];
        if (b == 0u || b >= nb) continue;
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
            if (ins->op == PIR_OP_TRAP || ins->op == PIR_OP_UNREACHABLE) {
                must_cold[b] = 1u;
                is_cold[b]   = 1u;
                any_cold     = true;
                break;
            }
            if ((ins->op == PIR_OP_CALL || ins->op == PIR_OP_TAILCALL) &&
                ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_SYM) {
                const char *cname = ins->operands[0].u.sym.name;
                bool is_nr = isel_sym_is_cold_trap(cname);
                if (!is_nr && mod != NULL) {
                    uint32_t fid = ins->operands[0].u.sym.is_func
                                   ? ins->operands[0].u.sym.id : PIR_INVALID_ID;
                    if (fid < mod->funcs.len &&
                        (mod->funcs.data[fid].attrs & PIR_FATTR_NORETURN) != 0u) {
                        is_nr = true;
                    }
                }
                if (is_nr) {
                    must_cold[b] = 1u;
                    is_cold[b]   = 1u;
                    any_cold     = true;
                    break;
                }
                if (isel_sym_is_soft_cold(cname)) {
                    is_cold[b] = 1u;
                    any_cold   = true;
                }
            }
        }
    }

    if (any_cold) {
        for (uint32_t it = 0u; it < 32u; ++it) {
            bool prop = false;
            for (uint32_t ri = rlen; ri > 0u; --ri) {
                PirBlockId b = cfg->rpo[ri - 1u];
                if (b == 0u || b >= nb || must_cold[b]) continue;
                uint32_t ns = cfg->succs[b].len;
                if (ns == 0u) continue;
                bool all_mc = true;
                for (uint32_t s = 0u; s < ns; ++s) {
                    PirBlockId sb = cfg->succs[b].data[s];
                    if (sb >= nb || !must_cold[sb]) {
                        all_mc = false;
                        break;
                    }
                }
                if (all_mc) {
                    must_cold[b] = 1u;
                    is_cold[b]   = 1u;
                    prop         = true;
                }
            }
            if (!prop) break;
        }
    }

    /* Compute natural-loop nesting depth to keep loop bodies contiguous and sink exits/cold blocks. */
    PirDom dom;
    pir_dom_build(&dom, cfg);
    PirLoopInfo loops;
    pir_loops_build(&loops, cfg, &dom);

    bool has_loops = (loops.loops.len > 0u);
    uint16_t *ldepth        = (uint16_t *)calloc(nb, sizeof(uint16_t));
    uint8_t  *is_loop_hdr   = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint8_t  *is_pure_latch = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint8_t  *outline_cold  = (uint8_t *)calloc(nb, sizeof(uint8_t));
    if (!ldepth || !is_loop_hdr || !is_pure_latch || !outline_cold) abort();
    for (uint32_t li = 0u; li < loops.loops.len; ++li) {
        const PirLoop *lp = &loops.loops.data[li];
        if (lp->header < nb) is_loop_hdr[lp->header] = 1u;
        for (uint32_t k = 0u; k < lp->blocks.len; ++k) {
            PirBlockId lb = lp->blocks.data[k];
            if (lb < nb && ldepth[lb] < 65535u) ldepth[lb]++;
        }
    }
    for (uint32_t li = 0u; li < loops.loops.len; ++li) {
        const PirLoop *lp = &loops.loops.data[li];
        PirBlockId lh = lp->header;
        if (lh >= nb) continue;
        uint16_t hd = ldepth[lh];
        for (uint32_t k = 0u; k < lp->blocks.len; ++k) {
            PirBlockId lb = lp->blocks.data[k];
            if (lb == lh || lb >= nb || ldepth[lb] != hd || is_cold[lb]) continue;
            uint32_t lns = cfg->succs[lb].len;
            for (uint32_t s = 0u; s < lns; ++s) {
                if (cfg->succs[lb].data[s] == lh) {
                    is_pure_latch[lb] = 1u;
                    break;
                }
            }
        }
    }

    /* Detect asymmetric cold call-diamond arms (1-block `H -> C1 -> M` or 2-block chain
     * `H -> C1 -> C2 -> M` alongside direct edge `H -> M`, including short-circuit OR
     * guards `if (a || b) call();`). Because `H -> M` bypasses `{C1[, C2]}` directly,
     * `!pir_dom_dominates(&dom, C1, M)` proves `{C1[, C2]}` dominate nothing outside
     * themselves, so sinking them to the end of RPO preserves all dominance relations
     * while making the call-free fast path fall straight through with zero taken branches. */
    for (uint32_t ri = 0u; ri < rlen; ++ri) {
        PirBlockId h = cfg->rpo[ri];
        if (h >= nb || is_cold[h] || must_cold[h] || outline_cold[h]) continue;
        if (cfg->succs[h].len != 2u) continue;
        PirBlockId s0 = cfg->succs[h].data[0];
        PirBlockId s1 = cfg->succs[h].data[1];
        if (s0 >= nb || s1 >= nb || s0 == s1 || s0 == h || s1 == h) continue;

        for (uint32_t arm = 0u; arm < 2u; ++arm) {
            PirBlockId c1 = (arm == 0u) ? s0 : s1;
            PirBlockId m  = (arm == 0u) ? s1 : s0;
            if (c1 == 0u || m == 0u) continue;
            if (must_cold[c1] || outline_cold[c1] ||
                is_cold[m] || must_cold[m] || outline_cold[m]) {
                continue;
            }
            if (is_loop_hdr[c1] || is_loop_hdr[m] || is_pure_latch[c1]) continue;
            if (cfg->succs[m].len == 0u) continue; /* never sink call-arm past return/exit block */
            if (ldepth[c1] != ldepth[h] || ldepth[m] != ldepth[h]) continue;
            if (cfg->succs[c1].len != 1u) continue;
            if (pir_dom_dominates(&dom, c1, m)) continue;

            PirBlockId c2 = PIR_INVALID_ID;
            uint32_t arm_insts = fn->blocks.data[c1].insts.len;
            bool has_call = false;
            if (cfg->succs[c1].data[0] == m) {
                if (arm_insts > 48u) continue;
                has_call = isel_blk_has_call(fn, c1);
            } else {
                PirBlockId cand_c2 = cfg->succs[c1].data[0];
                if (cand_c2 >= nb || cand_c2 == 0u || cand_c2 == h ||
                    cand_c2 == c1 || cand_c2 == m) {
                    continue;
                }
                if (must_cold[cand_c2] || outline_cold[cand_c2] ||
                    is_loop_hdr[cand_c2] || is_pure_latch[cand_c2] ||
                    ldepth[cand_c2] != ldepth[h]) {
                    continue;
                }
                if (cfg->preds[cand_c2].len != 1u || cfg->preds[cand_c2].data[0] != c1) continue;
                if (cfg->succs[cand_c2].len != 1u || cfg->succs[cand_c2].data[0] != m) continue;
                arm_insts += fn->blocks.data[cand_c2].insts.len;
                if (arm_insts > 48u) continue;
                has_call = isel_blk_has_call(fn, c1) || isel_blk_has_call(fn, cand_c2);
                c2 = cand_c2;
            }
            if (!has_call) continue;

            /* All predecessors of c1 must be hot 2-succ guard blocks at the same loop depth
             * (1 pred for `if (cond) call()`, up to 4 preds for short-circuit `if (a || b) call()`). */
            uint32_t np = cfg->preds[c1].len;
            if (np == 0u || np > 4u) continue;
            bool preds_ok = true;
            for (uint32_t pi = 0u; pi < np; ++pi) {
                PirBlockId pr = cfg->preds[c1].data[pi];
                if (pr >= nb || pr == c1 || pr == c2 || pr == m ||
                    must_cold[pr] || outline_cold[pr] ||
                    ldepth[pr] != ldepth[h] || cfg->succs[pr].len != 2u ||
                    pir_dom_dominates(&dom, c1, pr)) {
                    preds_ok = false;
                    break;
                }
            }
            if (!preds_ok) continue;

            outline_cold[c1] = 1u;
            is_cold[c1]      = 1u;
            if (c2 != PIR_INVALID_ID) {
                outline_cold[c2] = 1u;
                is_cold[c2]      = 1u;
            }
            any_cold = true;
            break;
        }
    }

    if (!any_cold && !has_loops) {
        free(outline_cold);
        free(is_pure_latch);
        free(is_loop_hdr);
        free(ldepth);
        pir_loops_destroy(&loops);
        pir_dom_destroy(&dom);
        free(must_cold);
        free(is_cold);
        return;
    }

    /* Build flat bucketed successor table (O(V+E)):
     *   bucket 0 (visited FIRST -> sunk to END of RPO): cold blocks
     *   bucket 1 (visited SECOND -> placed after loop): hot loop-exit blocks
     *   bucket 2 (visited THIRD -> placed at end of loop, after internal body): backedge latch
     *   bucket 3 (visited LAST -> placed immediately after pred in RPO): hot body / deeper loop */
    uint32_t total_edges = 0u;
    for (uint32_t ri = 0u; ri < rlen; ++ri) {
        PirBlockId b = cfg->rpo[ri];
        if (b < nb) total_edges += cfg->succs[b].len;
    }
    uint32_t   *succ_off  = (uint32_t *)calloc(nb, sizeof(uint32_t));
    PirBlockId *ord_succs = total_edges ? (PirBlockId *)malloc(total_edges * sizeof(PirBlockId)) : NULL;
    if (!succ_off || (total_edges && !ord_succs)) abort();

    uint32_t cursor = 0u;
    for (uint32_t ri = 0u; ri < rlen; ++ri) {
        PirBlockId b = cfg->rpo[ri];
        if (b >= nb) continue;
        succ_off[b] = cursor;
        uint32_t ns = cfg->succs[b].len;
        uint16_t bd = ldepth[b];
        for (uint32_t bucket = 0u; bucket < 4u; ++bucket) {
            for (uint32_t s = 0u; s < ns; ++s) {
                PirBlockId sb = cfg->succs[b].data[s];
                uint32_t sb_bkt;
                if (sb < nb && is_cold[sb]) {
                    sb_bkt = 0u;
                } else if (sb < nb && ldepth[sb] < bd) {
                    sb_bkt = 1u;
                } else if (sb < nb && bd > 0u && ldepth[sb] == bd && is_pure_latch[sb]) {
                    sb_bkt = 2u;
                } else {
                    sb_bkt = 3u;
                }
                if (sb_bkt == bucket) {
                    ord_succs[cursor++] = sb;
                }
            }
        }
    }

    /* Iterative post-order DFS from entry block 0 using hot-cold successor order. */
    uint8_t    *vis       = (uint8_t *)calloc(nb, sizeof(uint8_t));
    PirBlockId *stack_blk = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    uint32_t   *stack_idx = (uint32_t *)malloc(nb * sizeof(uint32_t));
    PirBlockId *postorder = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    PirBlockId *new_rpo   = (PirBlockId *)malloc(nb * sizeof(PirBlockId));
    if (!vis || !stack_blk || !stack_idx || !postorder || !new_rpo) abort();

    uint32_t sp = 0u, po_len = 0u;
    vis[0]        = 1u;
    stack_blk[sp] = 0u;
    stack_idx[sp] = 0u;
    sp++;

    while (sp > 0u) {
        PirBlockId cur = stack_blk[sp - 1u];
        uint32_t   si  = stack_idx[sp - 1u];
        uint32_t   ns  = cfg->succs[cur].len;
        if (si < ns) {
            stack_idx[sp - 1u] = si + 1u;
            PirBlockId nxt = ord_succs[succ_off[cur] + si];
            if (nxt < nb && !vis[nxt]) {
                vis[nxt]      = 1u;
                stack_blk[sp] = nxt;
                stack_idx[sp] = 0u;
                sp++;
            }
        } else {
            sp--;
            postorder[po_len++] = cur;
        }
    }

    if (po_len == rlen) {
        for (uint32_t i = 0u; i < po_len; ++i) {
            new_rpo[i] = postorder[po_len - 1u - i];
        }

        /* Dominance-safe natural-loop contiguity & backedge latch placement (innermost first):
         * Keep each loop's header first, all non-must_cold loop blocks contiguous after the
         * header (pushing any interleaved loop exits out), and pin non-dominating backedge
         * latch blocks to the end of the loop's hot body so hot internal blocks fall through. */
        if (has_loops) {
            uint32_t nl = loops.loops.len;
            uint32_t *l_order = (uint32_t *)malloc(nl * sizeof(uint32_t));
            PirBlockId *tmp_rpo = (PirBlockId *)malloc(po_len * sizeof(PirBlockId));
            if (!l_order || !tmp_rpo) abort();
            for (uint32_t li = 0u; li < nl; ++li) l_order[li] = li;
            for (uint32_t li = 1u; li < nl; ++li) {
                uint32_t key = l_order[li];
                uint32_t klen = loops.loops.data[key].blocks.len;
                uint32_t k = li;
                while (k > 0u && loops.loops.data[l_order[k - 1u]].blocks.len > klen) {
                    l_order[k] = l_order[k - 1u];
                    k--;
                }
                l_order[k] = key;
            }

            for (uint32_t oi = 0u; oi < nl; ++oi) {
                const PirLoop *lp = &loops.loops.data[l_order[oi]];
                PirBlockId lh = lp->header;
                if (lh >= nb || must_cold[lh] || lp->blocks.len <= 1u) continue;

                uint32_t h_pos = po_len;
                for (uint32_t i = 0u; i < po_len; ++i) {
                    if (new_rpo[i] == lh) {
                        h_pos = i;
                        break;
                    }
                }
                if (h_pos >= po_len) continue;

                uint32_t last_pos = h_pos;
                for (uint32_t i = h_pos + 1u; i < po_len; ++i) {
                    PirBlockId b = new_rpo[i];
                    if (b < lp->num_blocks && lp->in_loop[b] &&
                        !must_cold[b] && !outline_cold[b]) {
                        last_pos = i;
                    }
                }
                if (last_pos <= h_pos) continue;

                /* Step A: pull all hot/non-outlined blocks of lp contiguous right after lh. */
                uint32_t t_in = 0u;
                for (uint32_t i = h_pos + 1u; i <= last_pos; ++i) {
                    PirBlockId b = new_rpo[i];
                    if (b < lp->num_blocks && lp->in_loop[b] &&
                        !must_cold[b] && !outline_cold[b]) {
                        tmp_rpo[t_in++] = b;
                    }
                }
                uint32_t end_lp = h_pos + t_in;
                uint32_t t_tot = t_in;
                for (uint32_t i = h_pos + 1u; i <= last_pos; ++i) {
                    PirBlockId b = new_rpo[i];
                    if (!(b < lp->num_blocks && lp->in_loop[b] &&
                          !must_cold[b] && !outline_cold[b])) {
                        tmp_rpo[t_tot++] = b;
                    }
                }
                memcpy(&new_rpo[h_pos + 1u], tmp_rpo, (size_t)t_tot * sizeof(PirBlockId));

                /* Step B: pin own-depth backedge latches to the end of lp's hot body
                 * whenever doing so preserves all dominance relations. */
                uint32_t hot_end = end_lp;
                while (hot_end > h_pos && is_cold[new_rpo[hot_end]]) {
                    hot_end--;
                }
                uint16_t hd = ldepth[lh];
                for (uint32_t p = hot_end; p > h_pos; --p) {
                    PirBlockId b = new_rpo[p];
                    if (b >= nb || is_cold[b] || ldepth[b] != hd) continue;
                    bool is_back = false;
                    uint32_t bns = cfg->succs[b].len;
                    for (uint32_t s = 0u; s < bns; ++s) {
                        if (cfg->succs[b].data[s] == lh) {
                            is_back = true;
                            break;
                        }
                    }
                    if (!is_back) continue;
                    if (p == hot_end) {
                        hot_end--;
                        continue;
                    }
                    bool dom_after = false;
                    for (uint32_t k = p + 1u; k <= hot_end; ++k) {
                        if (pir_dom_dominates(&dom, b, new_rpo[k])) {
                            dom_after = true;
                            break;
                        }
                    }
                    if (!dom_after) {
                        memmove(&new_rpo[p], &new_rpo[p + 1u],
                                (size_t)(hot_end - p) * sizeof(PirBlockId));
                        new_rpo[hot_end] = b;
                        hot_end--;
                    }
                }
            }
            free(tmp_rpo);
            free(l_order);
        }

        /* Stable-partition hot blocks first, then outlined cold-diamond call blocks,
         * then must_cold trap/noreturn blocks at the very end: all dominance invariants hold. */
        uint32_t out_i = 0u;
        for (uint32_t i = 0u; i < po_len; ++i) {
            if (!must_cold[new_rpo[i]] && !outline_cold[new_rpo[i]]) {
                cfg->rpo[out_i++] = new_rpo[i];
            }
        }
        for (uint32_t i = 0u; i < po_len; ++i) {
            if (!must_cold[new_rpo[i]] && outline_cold[new_rpo[i]]) {
                cfg->rpo[out_i++] = new_rpo[i];
            }
        }
        for (uint32_t i = 0u; i < po_len; ++i) {
            if (must_cold[new_rpo[i]]) {
                cfg->rpo[out_i++] = new_rpo[i];
            }
        }
        for (uint32_t i = 0u; i < po_len; ++i) {
            cfg->rpo_num[cfg->rpo[i]] = i;
        }
    }

    pir_loops_destroy(&loops);
    pir_dom_destroy(&dom);
    free(new_rpo);
    free(postorder);
    free(stack_idx);
    free(stack_blk);
    free(vis);
    free(ord_succs);
    free(succ_off);
    free(outline_cold);
    free(is_pure_latch);
    free(is_loop_hdr);
    free(ldepth);
    free(is_cold);
    free(must_cold);
}

void pir_isel_init_func_maps(MFunc *mf, const PirFunction *fn,
                             PirIselVregSpecFn vreg_spec, bool use_rpo,
                             PirIselAllocaMode alloca_mode, uint32_t default_alloca_align,
                             PirIselFuncMaps *out) {
    memset(out, 0, sizeof(*out));
    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;
    uint32_t ni = fn->insts.len;

    out->val_vreg  = (MVReg *)malloc(((size_t)nv + 1u) * sizeof(MVReg));
    out->blk_map   = (uint32_t *)malloc(((size_t)nb + 1u) * sizeof(uint32_t));
    out->blk_order = nb ? (uint32_t *)malloc((size_t)nb * sizeof(uint32_t)) : NULL;
    if (!out->val_vreg || !out->blk_map || (nb && !out->blk_order)) abort();

    for (uint32_t v = 0u; v < nv; ++v) {
        MRegClass rc = MREG_CLASS_GP;
        uint8_t bytes = 0u;
        vreg_spec(fn->values.data[v].type, &rc, &bytes);
        out->val_vreg[v] = (bytes > 0u) ? mfunc_new_vreg(mf, rc, bytes) : MVREG_NONE;
    }

    if (use_rpo && nb > 0u) {
        PirCfg cfg;
        pir_cfg_build(&cfg, fn);
        pir_isel_reorder_cfg_hot_cold(NULL, fn, &cfg);
        bool *seen = (bool *)calloc(nb, sizeof(bool));
        if (!seen) abort();
        uint32_t ord = 0u;
        for (uint32_t r = 0u; r < cfg.rpo_len; ++r) {
            uint32_t pb = cfg.rpo[r];
            if (pb < nb && !seen[pb]) {
                seen[pb] = true;
                out->blk_order[ord++] = pb;
            }
        }
        out->rpo_len = ord;
        for (uint32_t b = 0u; b < nb; ++b) {
            if (!seen[b]) out->blk_order[ord++] = b;
        }
        free(seen);
        pir_cfg_destroy(&cfg);
        out->blk_order_len = ord;
    } else {
        for (uint32_t b = 0u; b < nb; ++b) out->blk_order[b] = b;
        out->blk_order_len = nb;
        out->rpo_len       = nb;
    }

    for (uint32_t i = 0u; i < out->blk_order_len; ++i) {
        uint32_t pb = out->blk_order[i];
        out->blk_map[pb] = mfunc_new_block(mf, fn->blocks.data[pb].label);
    }

    if (alloca_mode == PIR_ISEL_ALLOCA_BY_VAL) {
        out->alloca_slot = (uint32_t *)malloc(((size_t)nv + 1u) * sizeof(uint32_t));
        if (!out->alloca_slot) abort();
        for (uint32_t v = 0u; v < nv; ++v) out->alloca_slot[v] = UINT32_MAX;
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                if (ins->op == PIR_OP_ALLOCA_PTR && ins->results[0] != PIR_INVALID_ID) {
                    uint64_t sz = ins->imm_u64 > 0u ? ins->imm_u64 : 1u;
                    uint32_t al = ins->align > 0u ? ins->align : default_alloca_align;
                    out->alloca_slot[ins->results[0]] = mfunc_add_slot(mf, sz, al, false);
                }
            }
        }
    } else if (alloca_mode == PIR_ISEL_ALLOCA_BY_INST) {
        out->alloca_slot = (uint32_t *)malloc(((size_t)ni + 1u) * sizeof(uint32_t));
        if (!out->alloca_slot) abort();
        for (uint32_t i = 0u; i < ni; ++i) out->alloca_slot[i] = UINT32_MAX;
        for (uint32_t b = 0u; b < nb; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->op == PIR_OP_ALLOCA_PTR) {
                    uint64_t sz = ins->imm_u64 > 0u ? ins->imm_u64 : 1u;
                    uint32_t al = ins->align > 0u ? ins->align : default_alloca_align;
                    out->alloca_slot[iid] = mfunc_add_slot(mf, sz, al, false);
                } else if (ins->op == PIR_OP_ALLOCA_DYN) {
                    mf->has_alloca_dyn = true;
                }
            }
        }
    }
}

void pir_isel_free_func_maps(PirIselFuncMaps *maps) {
    free(maps->val_vreg);
    free(maps->alloca_slot);
    free(maps->blk_map);
    free(maps->blk_order);
    memset(maps, 0, sizeof(*maps));
}

static uint8_t isel_scalar_bytes(PirType ty, uint8_t ptr_bytes) {
    if (ty.kind == PIR_TYPE_VECTOR) return (uint8_t)(pir_vec_bits(ty.u.vec) / 8u);
    if (ty.kind != PIR_TYPE_SCALAR) return ptr_bytes;
    switch (ty.u.scalar) {
        case PIR_SCALAR_I8:   return 1u;
        case PIR_SCALAR_I16:  return 2u;
        case PIR_SCALAR_I32:
        case PIR_SCALAR_F32:  return 4u;
        case PIR_SCALAR_I64:
        case PIR_SCALAR_F64:  return 8u;
        case PIR_SCALAR_I128: return 16u;
        case PIR_SCALAR_PTR:
        case PIR_SCALAR_IPTR: case PIR_SCALAR_F16: case PIR_SCALAR_VALIST:
        case PIR_SCALAR_VOID: return ptr_bytes;
    }
    return ptr_bytes;
}

/* =========================================================================
 * Pre-Pass Analysis: Pure-DCE, Demanded-Bits (32-bit), & DIV/REM Pairing
 * ========================================================================= */

bool pir_isel_is_pure_dce_op(const PirInst *inst) {
    if (pir_isel_inst_can_trap(inst)) return false;
    switch ((unsigned)inst->op) {
        case PIR_OP_COPY:
        case PIR_OP_TRUNC:
        case PIR_OP_ZEXT:
        case PIR_OP_SEXT:
        case PIR_OP_PTR_ADD:
        case PIR_OP_SHL:
        case PIR_OP_ADD:
        case PIR_OP_SUB:
        case PIR_OP_MUL:
            return true;
        default:
            return false;
    }
}

bool pir_isel_div_rem_flags_compat(bool is_signed, uint32_t div_flags, uint32_t rem_flags) {
    bool div_div0_trap = (div_flags & PIR_FLAG_UNSAFE) == 0u;
    bool rem_div0_trap = (rem_flags & PIR_FLAG_UNSAFE) == 0u;
    if (rem_div0_trap && !div_div0_trap) return false;
    if (is_signed) {
        bool div_ovf_trap = (div_flags & (PIR_FLAG_WRAP | PIR_FLAG_UNSAFE)) == 0u;
        bool rem_ovf_trap = (rem_flags & (PIR_FLAG_WRAP | PIR_FLAG_UNSAFE)) == 0u;
        if (rem_ovf_trap && !div_ovf_trap) return false;
    }
    return true;
}

static PirValueId isel_canon_val(const PirValueId *alias, uint32_t nv, PirValueId v) {
    if (!alias || v >= nv) return v;
    while (alias[v] != v && alias[v] < nv) v = alias[v];
    return v;
}

static bool isel_eval_const_u64_fn(const PirFunction *fn, const PirValueId *alias,
                                   const PirOperand *op, uint64_t *out) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out = pir_isel_eval_imm_u64(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && op->u.val < fn->values.len) {
        PirValueId v = isel_canon_val(alias, fn->values.len, op->u.val);
        PirInstId did = fn->values.data[v].def_inst;
        if (did != PIR_INVALID_ID && did < fn->insts.len) {
            const PirInst *d = &fn->insts.data[did];
            if (d->op == PIR_OP_CONST && d->operand_count >= 1u &&
                d->operands[0].kind == PIR_OPER_IMM_INT) {
                *out = pir_isel_eval_imm_u64(&d->operands[0]);
                return true;
            }
        }
    }
    return false;
}

static uint64_t isel_demanded_carry_mask64(uint64_t m) {
    if (m == 0u) return 0u;
    m |= m >> 1u;
    m |= m >> 2u;
    m |= m >> 4u;
    m |= m >> 8u;
    m |= m >> 16u;
    m |= m >> 32u;
    return m;
}

static uint64_t isel_width_mask64(PirType ty) {
    if (ty.kind != PIR_TYPE_SCALAR || pir_isel_is_fp_type(ty)) return UINT64_MAX;
    uint8_t w = isel_scalar_bytes(ty, 8u);
    if (w == 1u) return UINT64_C(0xFF);
    if (w == 2u) return UINT64_C(0xFFFF);
    if (w == 4u) return UINT64_C(0xFFFFFFFF);
    return UINT64_MAX;
}

static void isel_propagate_bt_demand64(const PirFunction *fn, const PirValueId *alias,
                                       const PirBranchTarget *bt, uint64_t *dem, bool *changed) {
    if (bt->target >= fn->blocks.len) return;
    const PirBlock *tb = &fn->blocks.data[bt->target];
    uint32_t nv = fn->values.len;
    for (uint32_t a = 0u; a < bt->arg_count && a < tb->params.len; ++a) {
        if (bt->args[a].kind == PIR_OPER_VAL && bt->args[a].u.val < nv) {
            PirValueId pv = isel_canon_val(alias, nv, tb->params.data[a]);
            PirValueId av = isel_canon_val(alias, nv, bt->args[a].u.val);
            uint64_t pd = (pv < nv) ? dem[pv] : UINT64_MAX;
            if ((dem[av] | pd) != dem[av]) {
                dem[av] |= pd;
                *changed = true;
            }
        }
    }
}

void pir_isel_compute_demanded_bits32(const PirFunction *fn,
                                      const PirValueId *val_alias,
                                      const uint8_t *inst_skip,
                                      uint32_t *out_demanded) {
    uint32_t nv = fn->values.len;
    uint32_t nb = fn->blocks.len;
    if (nv == 0u) return;
    memset(out_demanded, 0, (size_t)nv * sizeof(uint32_t));
    if (nb == 0u) return;

    uint64_t *dem = (uint64_t *)calloc((size_t)nv, sizeof(uint64_t));
    if (!dem) abort();

    uint32_t max_iters = (nb < 64u) ? 256u : (nb * 4u + 64u);
    if (max_iters > 4096u) max_iters = 4096u;
    bool converged = false;

    for (uint32_t iter = 0u; iter < max_iters; ++iter) {
        bool changed = false;
        bool rev = ((iter & 1u) == 0u);
        for (uint32_t bi = 0u; bi < nb; ++bi) {
            uint32_t b = rev ? (nb - 1u - bi) : bi;
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = blk->insts.len; j > 0u; --j) {
                PirInstId iid = blk->insts.data[j - 1u];
                if (inst_skip && inst_skip[iid]) continue;
                const PirInst *inst = &fn->insts.data[iid];

                uint64_t dm = UINT64_MAX;
                if (inst->results[0] != PIR_INVALID_ID && inst->results[0] < nv) {
                    PirValueId rv0 = isel_canon_val(val_alias, nv, inst->results[0]);
                    dm = dem[rv0];
                    if (inst->results[1] != PIR_INVALID_ID && inst->results[1] < nv) {
                        PirValueId rv1 = isel_canon_val(val_alias, nv, inst->results[1]);
                        dm |= dem[rv1];
                    }
                }

                uint32_t nt = (inst->op == PIR_OP_BR) ? 2u
                            : (inst->op == PIR_OP_JMP || inst->op == PIR_OP_SWITCH) ? 1u : 0u;
                for (uint32_t t = 0u; t < nt; ++t) {
                    isel_propagate_bt_demand64(fn, val_alias, &inst->targets[t], dem, &changed);
                }
                for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
                    isel_propagate_bt_demand64(fn, val_alias, &inst->switch_cases[k].target, dem, &changed);
                }

                uint64_t op_dm[4] = { UINT64_MAX, UINT64_MAX, UINT64_MAX, UINT64_MAX };
                bool is_scalar_int = (inst->ty.kind == PIR_TYPE_SCALAR && !pir_isel_is_fp_type(inst->ty));
                switch ((unsigned)inst->op) {
                    case PIR_OP_COPY:
                        if (is_scalar_int) {
                            op_dm[0] = dm;
                        }
                        break;
                    case PIR_OP_TRUNC:
                        if (is_scalar_int && inst->operand_count >= 1u &&
                            inst->operands[0].type.kind == PIR_TYPE_SCALAR) {
                            op_dm[0] = dm & isel_width_mask64(inst->ty);
                        }
                        break;
                    case PIR_OP_ZEXT:
                        if (is_scalar_int && inst->operand_count >= 1u &&
                            inst->operands[0].type.kind == PIR_TYPE_SCALAR) {
                            op_dm[0] = dm & isel_width_mask64(inst->operands[0].type);
                        }
                        break;
                    case PIR_OP_SEXT:
                        if (is_scalar_int && inst->operand_count >= 1u &&
                            inst->operands[0].type.kind == PIR_TYPE_SCALAR) {
                            uint64_t wm = isel_width_mask64(inst->operands[0].type);
                            op_dm[0] = ((dm & ~wm) == 0u) ? (dm & wm) : wm;
                        }
                        break;
                    case PIR_OP_ADD:
                    case PIR_OP_SUB:
                    case PIR_OP_MUL:
                        if (is_scalar_int &&
                            (inst->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                            uint64_t cm = isel_demanded_carry_mask64(dm);
                            op_dm[0] = cm;
                            op_dm[1] = cm;
                        }
                        break;
                    case PIR_OP_AND:
                        if (is_scalar_int) {
                            uint64_t k0 = 0u, k1 = 0u;
                            bool h0 = isel_eval_const_u64_fn(fn, val_alias, &inst->operands[0], &k0);
                            bool h1 = isel_eval_const_u64_fn(fn, val_alias, &inst->operands[1], &k1);
                            op_dm[0] = h1 ? (dm & k1) : dm;
                            op_dm[1] = h0 ? (dm & k0) : dm;
                        }
                        break;
                    case PIR_OP_OR:
                    case PIR_OP_XOR:
                        if (is_scalar_int) {
                            op_dm[0] = dm;
                            op_dm[1] = dm;
                        }
                        break;
                    case PIR_OP_SHL:
                        if (is_scalar_int &&
                            (inst->flags & (PIR_FLAG_TRAP | PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) == 0u) {
                            uint32_t bits = (uint32_t)isel_scalar_bytes(inst->ty, 8u) * 8u;
                            uint64_t sh = 0u;
                            if (isel_eval_const_u64_fn(fn, val_alias, &inst->operands[1], &sh) &&
                                sh < (uint64_t)bits && sh < 64u) {
                                op_dm[0] = dm >> (unsigned)sh;
                            } else {
                                op_dm[0] = isel_demanded_carry_mask64(dm);
                            }
                        }
                        break;
                    case PIR_OP_SELECT:
                        op_dm[0] = UINT64_MAX;
                        if (is_scalar_int) {
                            op_dm[1] = dm;
                            op_dm[2] = dm;
                        }
                        break;
                    case PIR_OP_STORE:
                    case PIR_OP_ATOMIC_STORE:
                        if (is_scalar_int) {
                            op_dm[0] = isel_width_mask64(inst->ty);
                        }
                        op_dm[1] = UINT64_MAX;
                        break;
                    case PIR_OP_RET:
                        if (inst->operand_count == 1u &&
                            (fn->attrs & (PIR_FATTR_RET_SIGNEXT | PIR_FATTR_RET_ZEROEXT)) != 0u) {
                            PirType rty = pir_fn_ret_type(fn, 0u);
                            if (rty.kind == PIR_TYPE_SCALAR &&
                                (rty.u.scalar == PIR_SCALAR_I8 || rty.u.scalar == PIR_SCALAR_I16)) {
                                op_dm[0] = (rty.u.scalar == PIR_SCALAR_I8) ? UINT64_C(0xFF) : UINT64_C(0xFFFF);
                            }
                        }
                        break;
                    default:
                        break;
                }

                for (uint32_t k = 0u; k < inst->operand_count; ++k) {
                    if (inst->operands[k].kind == PIR_OPER_VAL && inst->operands[k].u.val < nv) {
                        PirValueId ov = isel_canon_val(val_alias, nv, inst->operands[k].u.val);
                        uint64_t d = (k < 4u) ? op_dm[k] : UINT64_MAX;
                        if ((dem[ov] | d) != dem[ov]) {
                            dem[ov] |= d;
                            changed = true;
                        }
                    }
                }
            }
        }
        if (!changed) {
            converged = true;
            break;
        }
    }

    if (!converged) {
        for (uint32_t v = 0u; v < nv; ++v) out_demanded[v] = 0xFFFFFFFFu;
    } else {
        for (uint32_t v = 0u; v < nv; ++v) {
            PirValueId cv = val_alias ? isel_canon_val(val_alias, nv, v) : v;
            uint64_t dm = dem[cv];
            out_demanded[v] = ((dm >> 32u) != 0u) ? 0xFFFFFFFFu : (uint32_t)dm;
        }
    }
    free(dem);
}

/* =========================================================================
 * Symbol Metadata Lookup (cached hash table for modules with >16 symbols)
 * ========================================================================= */

typedef struct {
    uint32_t hash;
    uint32_t tagged; /* 0 = empty; (kind << 30) | (idx + 1) */
} PirSymCacheSlot;

typedef struct {
    const PirModule     *mod;
    const void          *arena_head;
    const void          *gdata;
    const void          *fdata;
    const void          *adata;
    uint32_t             glen;
    uint32_t             flen;
    uint32_t             alen;
    const char          *first_g;
    const char          *last_g;
    const char          *first_f;
    const char          *last_f;
    PirSymCacheSlot     *slots;
    uint32_t             mask;
    uint32_t             cap;
} PirSymCache;

static PirSymCache g_sym_cache;

static uint32_t sym_fnv1a(const char *s) {
    uint32_t h = 2166136261u;
    for (const unsigned char *p = (const unsigned char *)s; *p; ++p) {
        h ^= (uint32_t)*p;
        h *= 16777619u;
    }
    return h;
}

static const char *sym_cache_entry_name(const PirModule *mod, uint32_t tagged) {
    uint32_t kind = tagged >> 30u;
    uint32_t idx  = (tagged & 0x3FFFFFFFu) - 1u;
    if (kind == 0u) return mod->globals.data[idx].name;
    if (kind == 1u) return mod->funcs.data[idx].name;
    return mod->aliases.data[idx].name;
}

static void sym_cache_insert(const PirModule *mod, const char *name, uint32_t kind, uint32_t idx) {
    if (!name) return;
    uint32_t h = sym_fnv1a(name);
    uint32_t pos = h & g_sym_cache.mask;
    for (;;) {
        PirSymCacheSlot *sl = &g_sym_cache.slots[pos];
        if (sl->tagged == 0u) {
            sl->hash   = h;
            sl->tagged = (kind << 30u) | (idx + 1u);
            return;
        }
        if (sl->hash == h && strcmp(sym_cache_entry_name(mod, sl->tagged), name) == 0) {
            return; /* keep earlier precedence: globals > funcs > aliases */
        }
        pos = (pos + 1u) & g_sym_cache.mask;
    }
}

static void sym_cache_ensure(const PirModule *mod, uint32_t total) {
    const char *fg = (mod->globals.len > 0u) ? mod->globals.data[0].name : NULL;
    const char *lg = (mod->globals.len > 0u) ? mod->globals.data[mod->globals.len - 1u].name : NULL;
    const char *ff = (mod->funcs.len > 0u)   ? mod->funcs.data[0].name   : NULL;
    const char *lf = (mod->funcs.len > 0u)   ? mod->funcs.data[mod->funcs.len - 1u].name : NULL;
    if (g_sym_cache.mod == mod &&
        g_sym_cache.arena_head == (const void *)mod->arena.head &&
        g_sym_cache.gdata == (const void *)mod->globals.data &&
        g_sym_cache.fdata == (const void *)mod->funcs.data &&
        g_sym_cache.adata == (const void *)mod->aliases.data &&
        g_sym_cache.glen == mod->globals.len &&
        g_sym_cache.flen == mod->funcs.len &&
        g_sym_cache.alen == mod->aliases.len &&
        g_sym_cache.first_g == fg && g_sym_cache.last_g == lg &&
        g_sym_cache.first_f == ff && g_sym_cache.last_f == lf) {
        return;
    }
    uint32_t need = 64u;
    while (need < total * 2u + 8u) need <<= 1u;
    if (need > g_sym_cache.cap) {
        PirSymCacheSlot *ns = (PirSymCacheSlot *)realloc(g_sym_cache.slots,
                                                         (size_t)need * sizeof(PirSymCacheSlot));
        if (!ns) abort();
        g_sym_cache.slots = ns;
        g_sym_cache.cap   = need;
    }
    memset(g_sym_cache.slots, 0, (size_t)need * sizeof(PirSymCacheSlot));
    g_sym_cache.mask       = need - 1u;
    g_sym_cache.mod        = mod;
    g_sym_cache.arena_head = (const void *)mod->arena.head;
    g_sym_cache.gdata      = (const void *)mod->globals.data;
    g_sym_cache.fdata      = (const void *)mod->funcs.data;
    g_sym_cache.adata      = (const void *)mod->aliases.data;
    g_sym_cache.glen       = mod->globals.len;
    g_sym_cache.flen       = mod->funcs.len;
    g_sym_cache.alen       = mod->aliases.len;
    g_sym_cache.first_g    = fg;
    g_sym_cache.last_g     = lg;
    g_sym_cache.first_f    = ff;
    g_sym_cache.last_f     = lf;

    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        sym_cache_insert(mod, mod->globals.data[i].name, 0u, i);
    }
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        sym_cache_insert(mod, mod->funcs.data[i].name, 1u, i);
    }
    for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
        sym_cache_insert(mod, mod->aliases.data[i].name, 2u, i);
    }
}

static const PirFunction *sym_cache_find_func(const PirModule *mod, const char *cname) {
    if (!mod || !cname) return NULL;
    uint32_t total = mod->globals.len + mod->funcs.len + mod->aliases.len;
    if (total > 16u) {
        sym_cache_ensure(mod, total);
        uint32_t h = sym_fnv1a(cname);
        uint32_t pos = h & g_sym_cache.mask;
        for (;;) {
            const PirSymCacheSlot *sl = &g_sym_cache.slots[pos];
            if (sl->tagged == 0u) return NULL;
            if (sl->hash == h && strcmp(sym_cache_entry_name(mod, sl->tagged), cname) == 0) {
                uint32_t kind = sl->tagged >> 30u;
                uint32_t idx  = (sl->tagged & 0x3FFFFFFFu) - 1u;
                if (kind == 1u) return &mod->funcs.data[idx];
                break; /* fall through to linear func scan if shadowed by global/alias */
            }
            pos = (pos + 1u) & g_sym_cache.mask;
        }
    }
    for (uint32_t fi = 0u; fi < mod->funcs.len; ++fi) {
        const PirFunction *cand = &mod->funcs.data[fi];
        if (cand->name && strcmp(cand->name, cname) == 0) return cand;
    }
    return NULL;
}

PirSymMeta pir_isel_lookup_sym(const PirModule *mod, const char *name) {
    PirSymMeta sm;
    memset(&sm, 0, sizeof(sm));
    if (!mod || !name) {
        sm.use_got = true;
        return sm;
    }
    uint32_t total = mod->globals.len + mod->funcs.len + mod->aliases.len;
    if (total > 16u) {
        sym_cache_ensure(mod, total);
        uint32_t h = sym_fnv1a(name);
        uint32_t pos = h & g_sym_cache.mask;
        for (;;) {
            const PirSymCacheSlot *sl = &g_sym_cache.slots[pos];
            if (sl->tagged == 0u) break;
            if (sl->hash == h && strcmp(sym_cache_entry_name(mod, sl->tagged), name) == 0) {
                uint32_t kind = sl->tagged >> 30u;
                uint32_t idx  = (sl->tagged & 0x3FFFFFFFu) - 1u;
                if (kind == 0u) {
                    const PirGlobal *g = &mod->globals.data[idx];
                    sm.is_tls   = (g->seg == PIR_GSEG_TLS);
                    sm.use_got  = (g->linkage == PIR_LINK_EXTERN || g->linkage == PIR_LINK_WEAK);
                    sm.is_local = (g->linkage == PIR_LINK_INTERNAL);
                    return sm;
                }
                if (kind == 1u) {
                    const PirFunction *f = &mod->funcs.data[idx];
                    sm.is_func  = true;
                    sm.use_got  = (f->linkage == PIR_LINK_EXTERN || f->linkage == PIR_LINK_WEAK);
                    sm.is_local = (f->linkage == PIR_LINK_INTERNAL);
                    return sm;
                }
                const PirAlias *al = &mod->aliases.data[idx];
                sm = pir_isel_lookup_sym(mod, al->target);
                sm.use_got  = (al->linkage == PIR_LINK_WEAK);
                sm.is_local = (al->linkage == PIR_LINK_INTERNAL);
                return sm;
            }
            pos = (pos + 1u) & g_sym_cache.mask;
        }
        sm.use_got = true;
        return sm;
    }
    for (uint32_t i = 0u; i < mod->globals.len; ++i) {
        const PirGlobal *g = &mod->globals.data[i];
        if (strcmp(g->name, name) == 0) {
            sm.is_tls   = (g->seg == PIR_GSEG_TLS);
            sm.use_got  = (g->linkage == PIR_LINK_EXTERN || g->linkage == PIR_LINK_WEAK);
            sm.is_local = (g->linkage == PIR_LINK_INTERNAL);
            return sm;
        }
    }
    for (uint32_t i = 0u; i < mod->funcs.len; ++i) {
        const PirFunction *f = &mod->funcs.data[i];
        if (strcmp(f->name, name) == 0) {
            sm.is_func  = true;
            sm.use_got  = (f->linkage == PIR_LINK_EXTERN || f->linkage == PIR_LINK_WEAK);
            sm.is_local = (f->linkage == PIR_LINK_INTERNAL);
            return sm;
        }
    }
    for (uint32_t i = 0u; i < mod->aliases.len; ++i) {
        const PirAlias *al = &mod->aliases.data[i];
        if (strcmp(al->name, name) == 0) {
            sm = pir_isel_lookup_sym(mod, al->target);
            sm.use_got  = (al->linkage == PIR_LINK_WEAK);
            sm.is_local = (al->linkage == PIR_LINK_INTERNAL);
            return sm;
        }
    }
    /* Unknown symbol (e.g. runtime helper libcall): assume extern GOT. */
    sm.use_got = true;
    return sm;
}

/* =========================================================================
 * Switch Case Decoding & Overflow-Safe Jump-Table Planning
 * ========================================================================= */

uint64_t pir_isel_switch_case_u64(const PirSwitchCase *sc, PirType ty) {
    return pir_switch_case_u64(sc, ty);
}

int64_t pir_isel_switch_case_s64(const PirSwitchCase *sc, PirType ty) {
    return pir_switch_case_s64(sc, ty);
}

static uint64_t isel_scalar_int_mask(PirType ty, uint32_t *bits_out) {
    uint32_t bits = 0u;
    if (ty.kind == PIR_TYPE_SCALAR) {
        switch (ty.u.scalar) {
            case PIR_SCALAR_I8:  bits = 8u;  break;
            case PIR_SCALAR_I16: bits = 16u; break;
            case PIR_SCALAR_I32: bits = 32u; break;
            case PIR_SCALAR_I64: bits = 64u; break;
            case PIR_SCALAR_VOID:
            case PIR_SCALAR_I128:
            case PIR_SCALAR_F16:
            case PIR_SCALAR_F32:
            case PIR_SCALAR_F64:
            case PIR_SCALAR_PTR:
            case PIR_SCALAR_IPTR:
            case PIR_SCALAR_VALIST:
                bits = 0u;
                break;
        }
    }
    if (bits_out) *bits_out = bits;
    if (bits == 0u) return UINT64_MAX;
    if (bits >= 64u) return UINT64_MAX;
    return (UINT64_C(1) << bits) - 1u;
}

static bool isel_op_imm_u64(const PirFunction *fn, PirOperand op, uint64_t mask, uint64_t *out) {
    if (op.kind == PIR_OPER_IMM_INT) {
        uint64_t v = op.u.imm_int.is_negative ? (UINT64_C(0) - op.u.imm_int.lo) : op.u.imm_int.lo;
        *out = v & mask;
        return true;
    }
    if (fn && op.kind == PIR_OPER_VAL && op.u.val < fn->values.len) {
        PirInstId did = fn->values.data[op.u.val].def_inst;
        if (did != PIR_INVALID_ID && did < fn->insts.len) {
            const PirInst *d = &fn->insts.data[did];
            if (d->op == PIR_OP_CONST && d->operand_count >= 1u &&
                d->operands[0].kind == PIR_OPER_IMM_INT) {
                uint64_t v = d->operands[0].u.imm_int.is_negative
                           ? (UINT64_C(0) - d->operands[0].u.imm_int.lo)
                           : d->operands[0].u.imm_int.lo;
                *out = v & mask;
                return true;
            }
        }
    }
    return false;
}

static bool isel_switch_can_skip_bounds_check(const PirFunction *fn, const PirInst *inst,
                                              const PirSwitchPlan *plan) {
    if (!inst || !plan || plan->min_val != 0 || plan->span == 0u || inst->operand_count < 1u) {
        return false;
    }
    uint32_t bits = 0u;
    uint64_t mask = isel_scalar_int_mask(inst->ty, &bits);
    if (bits == 0u) return false;

    uint64_t max_u      = mask;
    uint64_t trunc_mask = mask;
    uint64_t sext_limit = UINT64_MAX;
    PirOperand cur      = inst->operands[0];
    uint32_t cur_bits   = bits;
    uint64_t cur_mask   = mask;

    for (uint32_t depth = 0u; depth < 8u; ++depth) {
        uint64_t cv = 0u;
        if (isel_op_imm_u64(fn, cur, cur_mask, &cv)) {
            cv &= trunc_mask;
            if (cv < max_u) max_u = cv;
            break;
        }
        if (!fn || cur.kind != PIR_OPER_VAL || cur.u.val >= fn->values.len) break;
        PirInstId did = fn->values.data[cur.u.val].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) break;
        const PirInst *d = &fn->insts.data[did];
        if (d->op == PIR_OP_COPY && d->operand_count >= 1u) {
            cur = d->operands[0];
            continue;
        }
        if (d->op == PIR_OP_ZEXT && d->operand_count >= 1u) {
            PirType sty = (d->operands[0].kind == PIR_OPER_VAL &&
                           d->operands[0].u.val < fn->values.len)
                          ? fn->values.data[d->operands[0].u.val].type
                          : d->operands[0].type;
            uint32_t sbits = 0u;
            uint64_t smask = isel_scalar_int_mask(sty, &sbits);
            if (sbits == 0u || sbits >= cur_bits) break;
            trunc_mask &= smask;
            if (trunc_mask < max_u) max_u = trunc_mask;
            cur = d->operands[0];
            cur_bits = sbits;
            cur_mask = smask;
            continue;
        }
        if (d->op == PIR_OP_TRUNC && d->operand_count >= 1u) {
            PirType sty = (d->operands[0].kind == PIR_OPER_VAL &&
                           d->operands[0].u.val < fn->values.len)
                          ? fn->values.data[d->operands[0].u.val].type
                          : d->operands[0].type;
            uint32_t sbits = 0u;
            uint64_t smask = isel_scalar_int_mask(sty, &sbits);
            if (sbits == 0u || sbits <= cur_bits) break;
            cur = d->operands[0];
            cur_bits = sbits;
            cur_mask = smask;
            continue;
        }
        if (d->op == PIR_OP_SEXT && d->operand_count >= 1u) {
            PirType sty = (d->operands[0].kind == PIR_OPER_VAL &&
                           d->operands[0].u.val < fn->values.len)
                          ? fn->values.data[d->operands[0].u.val].type
                          : d->operands[0].type;
            uint32_t sbits = 0u;
            uint64_t smask = isel_scalar_int_mask(sty, &sbits);
            if (sbits <= 1u || sbits >= cur_bits) break;
            uint64_t slim = (UINT64_C(1) << (sbits - 1u)) - 1u;
            if (slim < sext_limit) sext_limit = slim;
            trunc_mask &= smask;
            cur = d->operands[0];
            cur_bits = sbits;
            cur_mask = smask;
            continue;
        }
        if (d->op == PIR_OP_AND && d->operand_count == 2u) {
            uint64_t m0 = 0u, m1 = 0u;
            bool c0 = isel_op_imm_u64(fn, d->operands[0], cur_mask, &m0);
            bool c1 = isel_op_imm_u64(fn, d->operands[1], cur_mask, &m1);
            if (c0) {
                uint64_t b0 = m0 & trunc_mask;
                if (b0 < max_u) max_u = b0;
            }
            if (c1) {
                uint64_t b1 = m1 & trunc_mask;
                if (b1 < max_u) max_u = b1;
            }
            if (c1 && !c0) { cur = d->operands[0]; continue; }
            if (c0 && !c1) { cur = d->operands[1]; continue; }
            break;
        }
        if (d->op == PIR_OP_SHR && d->operand_count == 2u) {
            uint64_t sh = 0u;
            if (isel_op_imm_u64(fn, d->operands[1], cur_mask, &sh) && sh > 0u && sh < cur_bits) {
                uint64_t sm = cur_mask >> (uint32_t)sh;
                if (sm < max_u) max_u = sm;
            }
            break;
        }
        if (d->op == PIR_OP_REM_U && d->operand_count == 2u) {
            uint64_t dv = 0u;
            if (isel_op_imm_u64(fn, d->operands[1], cur_mask, &dv) && dv > 0u) {
                if (dv - 1u < max_u) max_u = dv - 1u;
            }
            break;
        }
        break;
    }

    if (max_u > sext_limit || max_u >= (uint64_t)plan->span) return false;
    /* When plan->use_signed is true, ISel sign-extends the switch value from `bits`
     * to register width; require the sign bit of `bits` to be provably 0 so sign-
     * extension and zero-extension produce the identical value in [0, max_u]. */
    if (plan->use_signed && (bits <= 1u || max_u >= (UINT64_C(1) << (bits - 1u)))) {
        return false;
    }
    return true;
}

uint32_t pir_isel_build_jtable(MFunc *mf, const PirInst *inst, const PirSwitchPlan *plan,
                               uint32_t def_mblk, const uint32_t *case_mblks) {
    uint32_t *targs = (uint32_t *)malloc((size_t)plan->span * sizeof(uint32_t));
    if (!targs) abort();
    for (uint32_t i = 0u; i < plan->span; ++i) targs[i] = def_mblk;
    for (uint32_t k = 0u; k < inst->switch_case_count; ++k) {
        if (case_mblks[k] == def_mblk) continue;
        uint64_t idx;
        if (plan->use_signed) {
            int64_t sv = pir_switch_case_s64(&inst->switch_cases[k], inst->ty);
            idx = (uint64_t)sv - (uint64_t)plan->min_val;
        } else {
            uint64_t uv = pir_switch_case_u64(&inst->switch_cases[k], inst->ty);
            idx = uv - (uint64_t)plan->min_val;
        }
        if (idx < (uint64_t)plan->span) {
            targs[idx] = case_mblks[k];
        }
    }
    bool skip_bc = isel_switch_can_skip_bounds_check(mf->pir_fn, inst, plan);
    if (mf->target && pir_target_has_shared_jtable(mf->target)) {
        for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
            const MJTable *ex = &mf->jtables.data[j];
            if (ex->min_val == plan->min_val &&
                ex->num_entries == plan->span &&
                ex->default_blk == def_mblk &&
                ex->skip_bounds_check == skip_bc &&
                (plan->span == 0u ||
                 memcmp(ex->targets, targs, (size_t)plan->span * sizeof(uint32_t)) == 0)) {
                free(targs);
                return j;
            }
        }
    }
    uint32_t jtid = mfunc_add_jtable(mf, plan->min_val, plan->span, targs, def_mblk);
    mf->jtables.data[jtid].skip_bounds_check = skip_bc;
    free(targs);
    return jtid;
}

/* =========================================================================
 * Parallel-Copy Branch Argument Lowering
 * ========================================================================= */

void pir_isel_emit_branch_pcopy(MFunc *mf, const PirFunction *fn, uint32_t cur_mblk,
                                const MVReg *val_vreg, const PirBranchTarget *bt,
                                uint32_t loc, PirIselMatOpFn mat_op, void *mat_ctx) {
    if (bt->arg_count == 0u) return;
    const PirBlock *dst_blk = &fn->blocks.data[bt->target];
    MPCopyEntry *ents = (MPCopyEntry *)calloc(bt->arg_count, sizeof(MPCopyEntry));
    if (!ents) abort();
    uint32_t cnt = 0u;

    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
        PirValueId dv = dst_blk->params.data[k];
        const PirOperand *aop = &bt->args[k];
        MVReg dvreg = val_vreg[dv];
        bool dup_dst = false;
        for (uint32_t p = 0u; p < cnt; ++p) {
            if (ents[p].dst == dvreg) { dup_dst = true; break; }
        }
        if (dup_dst) continue;
        const MVRegInfo *dvi = &mf->vregs.data[dvreg];
        ents[cnt].dst       = dvreg;
        ents[cnt].rclass    = dvi->rclass;
        ents[cnt].byte_size = dvi->byte_size;

        if (aop->kind == PIR_OPER_VAL) {
            PirValueId sv_id = aop->u.val;
            MVReg sv = val_vreg[sv_id];
            if (sv == dvreg) continue;
            bool folded_imm = false;
            if (dvi->rclass == MREG_CLASS_GP && sv_id < fn->values.len) {
                PirInstId cdid = fn->values.data[sv_id].def_inst;
                if (cdid != PIR_INVALID_ID) {
                    const PirInst *cins = &fn->insts.data[cdid];
                    if (cins->op == PIR_OP_CONST && cins->operand_count == 1u &&
                        cins->operands[0].kind == PIR_OPER_IMM_INT) {
                        uint64_t bits = pir_isel_eval_imm_u64(&cins->operands[0]);
                        uint64_t m = (dvi->byte_size <= 4u) ? (bits & 0xFFFFFFFFu) : bits;
                        bool one_insn = ((m & ~UINT64_C(0xFFFF)) == 0u) ||
                                        (dvi->byte_size <= 4u && (m >> 16u) == 0xFFFFu) ||
                                        (dvi->byte_size == 8u && (~m & ~UINT64_C(0xFFFF)) == 0u);
                        if (one_insn) {
                            ents[cnt].src_is_imm = true;
                            ents[cnt].imm_bits   = bits;
                            folded_imm = true;
                        }
                    }
                }
            }
            if (!folded_imm) {
                ents[cnt].src = sv;
            }
        } else if (aop->kind == PIR_OPER_IMM_INT && dvi->rclass == MREG_CLASS_GP) {
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = pir_isel_eval_imm_u64(aop);
        } else if (aop->kind == PIR_OPER_IMM_FLOAT && dvi->rclass == MREG_CLASS_FP) {
            ents[cnt].src_is_imm = true;
            ents[cnt].imm_bits   = aop->u.imm_float.bits;
        } else {
            ents[cnt].src = mat_op(mat_ctx, aop, loc);
        }
        cnt++;
    }

    if (cnt > 0u) {
        uint32_t pcid = mfunc_add_pcopy(mf, ents, cnt);
        MInst pc = minst_make(MI_PCOPY, 4u, loc);
        pc.aux_id = pcid;
        PIR_VEC_PUSH(&mf->blocks.data[cur_mblk].insts, pc);
    }
    free(ents);
}

uint32_t pir_isel_resolve_edge_target(MFunc *mf, const PirFunction *fn,
                                      const uint32_t *blk_map, uint32_t *cur_mblk,
                                      const MVReg *val_vreg, const PirBranchTarget *bt,
                                      MOpcode jmp_op, uint32_t loc,
                                      PirIselMatOpFn mat_op, void *mat_ctx) {
    uint32_t dst_mb = blk_map[bt->target];
    if (bt->arg_count == 0u) return dst_mb;
    uint32_t tramp = mfunc_new_block(mf, NULL);
    uint32_t saved = *cur_mblk;
    *cur_mblk = tramp;
    pir_isel_emit_branch_pcopy(mf, fn, tramp, val_vreg, bt, loc, mat_op, mat_ctx);
    PIR_VEC_PUSH(&mf->blocks.data[tramp].insts, minst_make_1(jmp_op, 0u, loc, mop_block(dst_mb)));
    mfunc_add_edge(mf, tramp, dst_mb);
    *cur_mblk = saved;
    return tramp;
}

/* =========================================================================
 * Shared Frame Lowering Utilities
 * ========================================================================= */

uint32_t pir_frame_resolve_tramp(const MFunc *mf, MOpcode op_jmp, uint32_t bid) {
    uint32_t nb = mf->blocks.len;
    for (uint32_t step = 0u; step < 8u && bid < nb; ++step) {
        const MBlock *blk = &mf->blocks.data[bid];
        uint32_t live = 0u;
        uint32_t tgt  = UINT32_MAX;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_COPY && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[0].u.preg == ins->ops[1].u.preg) {
                continue;
            }
            live++;
            if (ins->op == op_jmp && ins->op_count >= 1u && ins->ops[0].kind == MOP_BLOCK) {
                tgt = ins->ops[0].u.block_id;
            }
        }
        if (live == 1u && tgt != UINT32_MAX && tgt != bid) bid = tgt;
        else break;
    }
    return bid;
}

static bool frame_op_ends_uncond(MOpcode op, MOpcode op_jmp, MOpcode op_ret,
                                 MOpcode op_trap, MOpcode op_switch) {
    return op == op_jmp || op == op_ret || op == op_trap || op == op_switch;
}

bool pir_frame_blk_dominates(const MFunc *mf, MOpcode op_jmp, MOpcode op_ret,
                             MOpcode op_trap, MOpcode op_switch,
                             uint32_t dom_b, uint32_t target_b) {
    uint32_t nb = mf->blocks.len;
    if (dom_b == target_b || dom_b == 0u) return true;
    if (target_b == 0u || dom_b >= nb || target_b >= nb) return false;
    uint8_t  *vis = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint32_t *stk = (uint32_t *)malloc(nb * sizeof(uint32_t));
    if (!vis || !stk) abort();
    uint32_t sp = 0u;
    vis[0]     = 1u;
    vis[dom_b] = 1u;
    stk[sp++]  = 0u;
    bool avoids = false;
    while (sp > 0u && !avoids) {
        uint32_t b = stk[--sp];
        const MBlock *blk = &mf->blocks.data[b];
        bool ends_uncond = false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (frame_op_ends_uncond(ins->op, op_jmp, op_ret, op_trap, op_switch)) {
                ends_uncond = true;
            }
            for (uint8_t k = 0u; k < ins->op_count && !avoids; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK) {
                    uint32_t t = pir_frame_resolve_tramp(mf, op_jmp, ins->ops[k].u.block_id);
                    if (t == target_b) { avoids = true; break; }
                    if (t < nb && !vis[t]) { vis[t] = 1u; stk[sp++] = t; }
                } else if (ins->ops[k].kind == MOP_JTABLE &&
                           ins->ops[k].u.jtable_id < mf->jtables.len) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                    uint32_t dt = pir_frame_resolve_tramp(mf, op_jmp, jt->default_blk);
                    if (dt == target_b) { avoids = true; break; }
                    if (dt < nb && !vis[dt]) { vis[dt] = 1u; stk[sp++] = dt; }
                    for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                        uint32_t t = pir_frame_resolve_tramp(mf, op_jmp, jt->targets[s]);
                        if (t == target_b) { avoids = true; break; }
                        if (t < nb && !vis[t]) { vis[t] = 1u; stk[sp++] = t; }
                    }
                }
            }
            if (avoids) break;
        }
        if (!avoids && !ends_uncond && b + 1u < nb) {
            uint32_t t = pir_frame_resolve_tramp(mf, op_jmp, b + 1u);
            if (t == target_b) avoids = true;
            else if (t < nb && !vis[t]) { vis[t] = 1u; stk[sp++] = t; }
        }
    }
    free(vis);
    free(stk);
    return !avoids;
}

void pir_frame_compute_blk_weights(const MFunc *mf, MOpcode op_jmp, MOpcode op_ret,
                                   MOpcode op_trap, MOpcode op_switch, uint32_t *weights) {
    uint32_t nb = mf->blocks.len;
    for (uint32_t b = 0u; b < nb; ++b) weights[b] = 1u;
    if (nb == 0u) return;

    uint32_t *pred_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    if (!pred_off) abort();
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        bool ends_uncond = false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (frame_op_ends_uncond(ins->op, op_jmp, op_ret, op_trap, op_switch)) {
                ends_uncond = true;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK) {
                    uint32_t t = pir_frame_resolve_tramp(mf, op_jmp, ins->ops[k].u.block_id);
                    if (t < nb) pred_off[t + 1u]++;
                } else if (ins->ops[k].kind == MOP_JTABLE &&
                           ins->ops[k].u.jtable_id < mf->jtables.len) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                    uint32_t dt = pir_frame_resolve_tramp(mf, op_jmp, jt->default_blk);
                    if (dt < nb) pred_off[dt + 1u]++;
                    for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                        uint32_t t = pir_frame_resolve_tramp(mf, op_jmp, jt->targets[s]);
                        if (t < nb) pred_off[t + 1u]++;
                    }
                }
            }
        }
        if (!ends_uncond && b + 1u < nb) {
            uint32_t t = pir_frame_resolve_tramp(mf, op_jmp, b + 1u);
            if (t < nb) pred_off[t + 1u]++;
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) pred_off[b + 1u] += pred_off[b];
    uint32_t total_edges = pred_off[nb];
    uint32_t *preds      = total_edges ? (uint32_t *)malloc(total_edges * sizeof(uint32_t)) : NULL;
    uint32_t *cur        = (uint32_t *)calloc(nb, sizeof(uint32_t));
    uint8_t  *in_lp      = (uint8_t *)malloc(nb);
    uint32_t *stk        = (uint32_t *)malloc(nb * sizeof(uint32_t));
    uint32_t *seen_stamp = (uint32_t *)calloc(nb, sizeof(uint32_t));
    if ((total_edges && !preds) || !cur || !in_lp || !stk || !seen_stamp) abort();
    memcpy(cur, pred_off, nb * sizeof(uint32_t));
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        bool ends_uncond = false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (frame_op_ends_uncond(ins->op, op_jmp, op_ret, op_trap, op_switch)) {
                ends_uncond = true;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK) {
                    uint32_t t = pir_frame_resolve_tramp(mf, op_jmp, ins->ops[k].u.block_id);
                    if (t < nb) preds[cur[t]++] = b;
                } else if (ins->ops[k].kind == MOP_JTABLE &&
                           ins->ops[k].u.jtable_id < mf->jtables.len) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                    uint32_t dt = pir_frame_resolve_tramp(mf, op_jmp, jt->default_blk);
                    if (dt < nb) preds[cur[dt]++] = b;
                    for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                        uint32_t t = pir_frame_resolve_tramp(mf, op_jmp, jt->targets[s]);
                        if (t < nb) preds[cur[t]++] = b;
                    }
                }
            }
        }
        if (!ends_uncond && b + 1u < nb) {
            uint32_t t = pir_frame_resolve_tramp(mf, op_jmp, b + 1u);
            if (t < nb) preds[cur[t]++] = b;
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t live = 0u;
        bool only_b = true;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_COPY && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[0].u.preg == ins->ops[1].u.preg) {
                continue;
            }
            live++;
            if (ins->op != op_jmp) only_b = false;
        }
        if (live == 1u && only_b) continue;

        uint32_t stamp = b + 1u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                uint32_t ncand = 0u;
                const MJTable *jt = NULL;
                if (ins->ops[k].kind == MOP_BLOCK) {
                    ncand = 1u;
                } else if (ins->ops[k].kind == MOP_JTABLE &&
                           ins->ops[k].u.jtable_id < mf->jtables.len) {
                    jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                    ncand = 1u + jt->num_entries;
                }
                for (uint32_t ci = 0u; ci < ncand; ++ci) {
                    uint32_t raw_t = jt ? ((ci == 0u) ? jt->default_blk : jt->targets[ci - 1u])
                                        : ins->ops[k].u.block_id;
                    uint32_t hdr = pir_frame_resolve_tramp(mf, op_jmp, raw_t);
                    if (hdr < nb && seen_stamp[hdr] != stamp &&
                        pir_frame_blk_dominates(mf, op_jmp, op_ret, op_trap, op_switch, hdr, b)) {
                        seen_stamp[hdr] = stamp;
                        memset(in_lp, 0, nb);
                        in_lp[hdr] = 1u;
                        uint32_t sp = 0u;
                        if (!in_lp[b]) { in_lp[b] = 1u; stk[sp++] = b; }
                        while (sp > 0u) {
                            uint32_t x = stk[--sp];
                            for (uint32_t e = pred_off[x]; e < pred_off[x + 1u]; ++e) {
                                uint32_t p = preds[e];
                                if (!in_lp[p]) { in_lp[p] = 1u; stk[sp++] = p; }
                            }
                        }
                        for (uint32_t x = 0u; x < nb; ++x) {
                            if (in_lp[x] && weights[x] < (1u << 20)) weights[x] *= 16u;
                        }
                    }
                }
            }
        }
    }

    free(pred_off);
    free(preds);
    free(cur);
    free(in_lp);
    free(stk);
    free(seen_stamp);
}

void pir_frame_layout_slots_neg(MFunc *mf, uint64_t *cur_depth, int64_t fp_bias,
                                uint32_t default_align, uint32_t max_align,
                                uint64_t small_first_bytes) {
    uint64_t cur = *cur_depth;
    uint32_t npass = (small_first_bytes > 0u) ? 2u : 1u;
    for (uint32_t pass = 0u; pass < npass; ++pass) {
        for (uint32_t i = 0u; i < mf->slots.len; ++i) {
            MStackSlot *sl = &mf->slots.data[i];
            uint64_t sz = sl->size > 0u ? sl->size : 1u;
            if (small_first_bytes > 0u && ((pass == 0u) != (sz <= small_first_bytes))) {
                continue;
            }
            uint64_t al = sl->align > 0u ? (uint64_t)sl->align : (uint64_t)default_align;
            if (al < 1u) al = 1u;
            if (max_align > 0u && al > (uint64_t)max_align) al = (uint64_t)max_align;
            cur = pir_frame_align_up_u64(cur + sz, al);
            sl->fp_offset = fp_bias - (int64_t)cur;
        }
    }
    *cur_depth = cur;
}

void pir_frame_emit_rv_add_off(MInstVec *out, uint8_t ptr_w, int64_t simm_min, int64_t simm_max,
                               MPReg dst, MPReg base, int64_t off, MPReg scratch, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            PIR_VEC_PUSH(out, minst_make_2(MI_RV32_MV, ptr_w, loc,
                                           mop_preg_def(dst), mop_preg_use(base)));
        }
        return;
    }
    if (off >= simm_min && off <= simm_max) {
        PIR_VEC_PUSH(out, minst_make_3(MI_RV32_ADDI, ptr_w, loc,
                                       mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
        return;
    }
    PIR_VEC_PUSH(out, minst_make_2(MI_RV32_LI, ptr_w, loc, mop_preg_def(scratch), mop_imm(off)));
    PIR_VEC_PUSH(out, minst_make_3(MI_RV32_ADD, ptr_w, loc,
                                   mop_preg_def(dst), mop_preg_use(base), mop_preg_use(scratch)));
}

void pir_frame_emit_rv_mem_off(MInstVec *out, uint8_t ptr_w, int64_t simm_min, int64_t simm_max,
                               bool is_load, bool is_fp, MPReg reg, MPReg base, int64_t off,
                               uint8_t width, bool is_signed, MPReg addr_scratch, uint32_t loc) {
    MOpcode op = is_load ? (is_fp ? MI_RV32_FLD : MI_RV32_LD)
                         : (is_fp ? MI_RV32_FST : MI_RV32_ST);
    uint8_t mw;
    if (ptr_w == 8u) {
        mw = is_fp ? ((width == 4u) ? 4u : 8u)
                   : ((width == 1u || width == 2u || width == 4u) ? width : 8u);
    } else {
        mw = is_fp ? ((width == 8u) ? 8u : 4u)
                   : ((width == 1u || width == 2u) ? width : 4u);
    }
    if (off >= simm_min && off <= simm_max) {
        MInst m = minst_make_3(op, mw, loc,
                               is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                               mop_preg_use(base), mop_imm(off));
        m.is_signed = is_signed;
        PIR_VEC_PUSH(out, m);
        return;
    }
    MPReg addr = (is_load && !is_fp && reg != base) ? reg : addr_scratch;
    pir_frame_emit_rv_add_off(out, ptr_w, simm_min, simm_max, addr, base, off, addr, loc);
    MInst m = minst_make_3(op, mw, loc,
                           is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                           mop_preg_use(addr), mop_imm(0));
    m.is_signed = is_signed;
    PIR_VEC_PUSH(out, m);
}

static void sparc_emit_slot_mem(MInstVec *out, bool is_load, uint8_t ptr_w,
                                MPReg reg, MPReg base, int64_t off, uint8_t w,
                                bool is_signed, uint8_t align_w, uint32_t loc) {
    bool is_fp = (reg >= 32u && reg < 64u);
    if (is_fp) {
        MInst m = minst_make_3(is_load ? MI_T2_VLD : MI_T2_VST, (w == 8u) ? 8u : 4u, loc,
                               is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                               mop_preg_use(base), mop_imm(off));
        m.aux_width = align_w;
        PIR_VEC_PUSH(out, m);
        return;
    }
    uint8_t mw = (w == 1u || w == 2u || w == 4u || (ptr_w == 8u && w == 8u)) ? w : ptr_w;
    MInst m = minst_make_3(is_load ? MI_T2_LD : MI_T2_ST, mw, loc,
                           is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                           mop_preg_use(base), mop_imm(off));
    if (is_load) m.is_signed = is_signed;
    m.aux_width = align_w;
    PIR_VEC_PUSH(out, m);
}

bool pir_frame_lower_sparc(MFunc *mf, bool is_64) {
    const uint8_t  ptr_w        = is_64 ? 8u : 4u;
    const int64_t  stack_bias   = is_64 ? 2047 : 0;
    const uint32_t max_align    = is_64 ? 16u : 8u;
    const uint64_t out_hdr      = is_64 ? 176u : 92u;
    const uint64_t min_out_area = is_64 ? 176u : 96u;
    const int64_t  inarg_base   = stack_bias + (is_64 ? 128 : 68);
    const int64_t  outarg_base  = stack_bias + (int64_t)out_hdr;

    uint64_t cur = 8u;
    pir_frame_layout_slots_neg(mf, &cur, stack_bias, ptr_w, max_align, 64u);
    uint64_t local_sz = pir_frame_align_up_u64(cur, 16u);
    uint64_t out_area = pir_frame_align_up_u64(out_hdr + mf->max_out_args_bytes, 16u);
    if (out_area < min_out_area) out_area = min_out_area;
    uint64_t frame_sz = pir_frame_align_up_u64(out_area + local_sz, 16u);
    mf->local_frame_size = frame_sz;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            MInst sv = minst_make_1(MI_T2_PUSH, ptr_w, 0u, mop_imm(-(int64_t)frame_sz));
            sv.aux_id = 1u;
            PIR_VEC_PUSH(&out, sv);
            if (mf->is_variadic) {
                for (uint32_t r = 0u; r < 6u; ++r) {
                    sparc_emit_slot_mem(&out, false, ptr_w, SPARC_I(r), SPARC_FP_REG,
                                        inarg_base + (int64_t)(r * (uint32_t)ptr_w),
                                        ptr_w, false, 0u, 0u);
                }
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) {
                continue;
            } else if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg, s = ins.ops[1].u.preg;
                if (d != s) {
                    bool is_fp = (d >= 32u && d < 64u);
                    PIR_VEC_PUSH(&out, minst_make_2(is_fp ? MI_T2_VMOV_F : MI_T2_MOV,
                                                    is_fp ? ((ins.width == 8u) ? 8u : 4u) : ptr_w,
                                                    loc, mop_preg_def(d), mop_preg_use(s)));
                }
            } else if (ins.op == MI_LOAD_SLOT || ins.op == MI_STORE_SLOT) {
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM)
                                ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                sparc_emit_slot_mem(&out, ins.op == MI_LOAD_SLOT, ptr_w,
                                    ins.ops[0].u.preg, SPARC_FP_REG, off, ins.width,
                                    ins.is_signed, ins.aux_width, loc);
            } else if (ins.op == MI_FRAME_ADDR) {
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM)
                                ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                PIR_VEC_PUSH(&out, minst_make_3(MI_T2_ADDI, ptr_w, loc,
                                                mop_preg_def(ins.ops[0].u.preg),
                                                mop_preg_use(SPARC_FP_REG), mop_imm(off)));
            } else if (ins.op == MI_LOAD_INARG) {
                sparc_emit_slot_mem(&out, true, ptr_w, ins.ops[0].u.preg, SPARC_FP_REG,
                                    inarg_base + ins.ops[1].u.imm, ins.width, ins.is_signed, 0u, loc);
            } else if (ins.op == MI_STORE_OUTARG) {
                sparc_emit_slot_mem(&out, false, ptr_w, ins.ops[0].u.preg, SPARC_SP,
                                    outarg_base + ins.ops[1].u.imm, ins.width, false, 0u, loc);
            } else if (ins.op == MI_T2_ADJ_SP && ins.op_count == 3u) {
                ins.aux_id = (uint32_t)(stack_bias + (int64_t)out_area);
                PIR_VEC_PUSH(&out, ins);
            } else if (ins.op == MI_VA_START) {
                int64_t va_off = inarg_base + (int64_t)mf->va_fixed_stack_bytes;
                PIR_VEC_PUSH(&out, minst_make_2(MI_VA_START, ptr_w, loc,
                                                mop_preg_use(ins.ops[0].u.preg), mop_imm(va_off)));
            } else if (ins.op == MI_T2_RET) {
                /* Fold preceding GP return-reg mov/li/add/addi into `ret; restore` delay slot. */
                if (out.len > 0u) {
                    MInst prev = out.data[out.len - 1u];
                    if (prev.op_count >= 2u && prev.ops[0].kind == MOP_PREG &&
                        prev.ops[0].u.preg >= SPARC_I(0u) && prev.ops[0].u.preg <= SPARC_I(5u)) {
                        MPReg ret_dst = SPARC_O((uint32_t)(prev.ops[0].u.preg - SPARC_I(0u)));
                        if (prev.op == MI_T2_MOV && prev.op_count == 2u &&
                            prev.ops[1].kind == MOP_PREG) {
                            out.len--;
                            if (prev.ops[1].u.preg != prev.ops[0].u.preg) {
                                ins.op_count = 3u;
                                ins.ops[0] = mop_preg_def(ret_dst);
                                ins.ops[1] = mop_preg_use(SPARC_G0);
                                ins.ops[2] = mop_preg_use(prev.ops[1].u.preg);
                            }
                        } else if (prev.op == MI_T2_LI && prev.op_count == 2u &&
                                   prev.ops[1].kind == MOP_IMM) {
                            int64_t imm = is_64 ? prev.ops[1].u.imm
                                                : (int64_t)(int32_t)(uint32_t)prev.ops[1].u.imm;
                            if (imm >= -4096 && imm <= 4095) {
                                out.len--;
                                ins.op_count = 3u;
                                ins.ops[0] = mop_preg_def(ret_dst);
                                ins.ops[1] = mop_preg_use(SPARC_G0);
                                ins.ops[2] = mop_imm(imm);
                            }
                        } else if (prev.op == MI_T2_ADD && prev.op_count == 3u &&
                                   prev.ops[1].kind == MOP_PREG && prev.ops[2].kind == MOP_PREG) {
                            out.len--;
                            ins.op_count = 3u;
                            ins.ops[0] = mop_preg_def(ret_dst);
                            ins.ops[1] = mop_preg_use(prev.ops[1].u.preg);
                            ins.ops[2] = mop_preg_use(prev.ops[2].u.preg);
                        } else if (prev.op == MI_T2_ADDI && prev.op_count == 3u &&
                                   prev.ops[1].kind == MOP_PREG && prev.ops[2].kind == MOP_IMM) {
                            int64_t imm = is_64 ? prev.ops[2].u.imm
                                                : (int64_t)(int32_t)(uint32_t)prev.ops[2].u.imm;
                            if (imm >= -4096 && imm <= 4095) {
                                out.len--;
                                ins.op_count = 3u;
                                ins.ops[0] = mop_preg_def(ret_dst);
                                ins.ops[1] = mop_preg_use(prev.ops[1].u.preg);
                                ins.ops[2] = mop_imm(imm);
                            }
                        }
                    }
                }
                PIR_VEC_PUSH(&out, ins);
            } else {
                PIR_VEC_PUSH(&out, ins);
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }
    return true;
}

static bool a64_is_bitmask_imm(uint64_t val, uint8_t width) {
    uint32_t bits = (width <= 4u) ? 32u : 64u;
    uint64_t full = (bits == 64u) ? UINT64_MAX : ((UINT64_C(1) << bits) - 1u);
    uint64_t v = val & full;
    if (v == 0u || v == full) return false;
    if (bits == 32u) v |= (v << 32u);
    for (uint32_t sz = 2u; sz <= bits; sz <<= 1u) {
        uint64_t emask = (sz == 64u) ? UINT64_MAX : ((UINT64_C(1) << sz) - 1u);
        uint64_t elem  = v & emask;
        uint64_t rep   = elem;
        for (uint32_t s = sz; s < 64u; s += sz) rep |= (elem << s);
        if (rep != v) continue;
        if (elem == 0u || elem == emask) return false;
        uint64_t lowest = elem & (0u - elem);
        uint64_t sum = elem + lowest;
        if ((sum & (sum - 1u)) == 0u) return true;
        uint64_t inv  = (~elem) & emask;
        uint64_t il   = inv & (0u - inv);
        uint64_t isum = inv + il;
        return (isum & (isum - 1u)) == 0u;
    }
    return false;
}

void pir_a64_emit_mov_imm(MInstVec *out, MOperand dst_def, MOperand dst_defuse,
                          uint64_t val, uint8_t width, uint32_t loc) {
    bool dst_is_sp = (dst_def.kind == MOP_PREG && dst_def.u.preg == A64_SP);
    if (width <= 4u) {
        val &= 0xFFFFFFFFu;
        uint16_t lo = (uint16_t)(val & 0xFFFFu);
        uint16_t hi = (uint16_t)((val >> 16u) & 0xFFFFu);
        if (hi == 0u) {
            MInst m = minst_make_2(MI_A64_MOVZ, 4u, loc, dst_def, mop_imm(lo));
            m.aux_width = 0u;
            PIR_VEC_PUSH(out, m);
            return;
        }
        if (lo == 0u) {
            MInst m = minst_make_2(MI_A64_MOVZ, 4u, loc, dst_def, mop_imm(hi));
            m.aux_width = 16u;
            PIR_VEC_PUSH(out, m);
            return;
        }
        if (hi == 0xFFFFu) {
            MInst m = minst_make_2(MI_A64_MOVN, 4u, loc, dst_def, mop_imm((uint16_t)(~lo)));
            m.aux_width = 0u;
            PIR_VEC_PUSH(out, m);
            return;
        }
        if (lo == 0xFFFFu) {
            MInst m = minst_make_2(MI_A64_MOVN, 4u, loc, dst_def, mop_imm((uint16_t)(~hi)));
            m.aux_width = 16u;
            PIR_VEC_PUSH(out, m);
            return;
        }
        if (!dst_is_sp && a64_is_bitmask_imm(val, 4u)) {
            PIR_VEC_PUSH(out, minst_make_3(MI_A64_ORR_RI, 4u, loc,
                dst_def, mop_preg_use(A64_XZR), mop_imm((int64_t)val)));
            return;
        }
        MInst m = minst_make_2(MI_A64_MOVZ, 4u, loc, dst_def, mop_imm(lo));
        m.aux_width = 0u;
        PIR_VEC_PUSH(out, m);
        MInst k = minst_make_2(MI_A64_MOVK, 4u, loc, dst_defuse, mop_imm(hi));
        k.aux_width = 16u;
        PIR_VEC_PUSH(out, k);
        return;
    }
    if (val == 0u) {
        MInst m = minst_make_2(MI_A64_MOVZ, 8u, loc, dst_def, mop_imm(0));
        m.aux_width = 0u;
        PIR_VEC_PUSH(out, m);
        return;
    }
    if (val == UINT64_MAX) {
        MInst m = minst_make_2(MI_A64_MOVN, 8u, loc, dst_def, mop_imm(0));
        m.aux_width = 0u;
        PIR_VEC_PUSH(out, m);
        return;
    }
    uint16_t chunks[4] = {
        (uint16_t)(val & 0xFFFFu),
        (uint16_t)((val >> 16u) & 0xFFFFu),
        (uint16_t)((val >> 32u) & 0xFFFFu),
        (uint16_t)((val >> 48u) & 0xFFFFu)
    };
    uint32_t zcnt = 0u, fcnt = 0u;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (chunks[i] == 0u) zcnt++;
        if (chunks[i] == 0xFFFFu) fcnt++;
    }
    if (zcnt < 3u && fcnt < 3u && !dst_is_sp && a64_is_bitmask_imm(val, 8u)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_A64_ORR_RI, 8u, loc,
            dst_def, mop_preg_use(A64_XZR), mop_imm((int64_t)val)));
        return;
    }
    bool use_movn = (fcnt > zcnt);
    uint16_t skip = use_movn ? 0xFFFFu : 0u;
    bool first = true;
    for (uint32_t i = 0u; i < 4u; ++i) {
        if (chunks[i] == skip) continue;
        if (first) {
            MInst m = minst_make_2(use_movn ? MI_A64_MOVN : MI_A64_MOVZ, 8u, loc,
                                   dst_def, mop_imm(use_movn ? (uint16_t)(~chunks[i]) : chunks[i]));
            m.aux_width = (uint8_t)(i * 16u);
            PIR_VEC_PUSH(out, m);
            first = false;
        } else {
            MInst k = minst_make_2(MI_A64_MOVK, 8u, loc, dst_defuse, mop_imm(chunks[i]));
            k.aux_width = (uint8_t)(i * 16u);
            PIR_VEC_PUSH(out, k);
        }
    }
}

/* =========================================================================
 * Shared Tier-1 Fast-Path Leaf Shrink-Wrapping (ARM64, x86-64, RV64)
 * ========================================================================= */

static bool sw_check_early_insts(const PirShrinkWrapSpec *spec, const MBlock *blk, uint32_t count,
                                 const MPReg cs_map[32], const uint8_t cs_map_w[32],
                                 uint32_t *clobbered_gp) {
    uint32_t max_gp = (spec->max_gp_regs <= 32u) ? spec->max_gp_regs : 32u;
    for (uint32_t j = 0u; j < count; ++j) {
        const MInst *ins = &blk->insts.data[j];
        if (!spec->inst_allowed(ins, false)) return false;

        /* Pass 1: validate all register uses before recording defs of this inst. */
        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            const MOperand *op = &ins->ops[k];
            if (op->kind != MOP_PREG || !op->is_use) continue;
            MPReg p = op->u.preg;
            if (spec->is_fp_preg(p)) {
                if (spec->is_cs_fp(p, spec->ctx)) return false;
                continue;
            }
            if (!spec->check_gp_reg(p, false, ins->op, spec->ctx)) return false;
            if (spec->is_cs_gp(p, spec->ctx)) {
                uint32_t r = spec->reg_num(p);
                if (r >= max_gp || cs_map[r] == PIR_SW_MPREG_NONE) return false;
                uint32_t sr = spec->reg_num(cs_map[r]);
                if (sr >= max_gp || (*clobbered_gp & (1u << sr)) != 0u) return false;
                if (spec->op_needs_64 && cs_map_w[r] == 4u && spec->op_needs_64(ins, k)) {
                    return false;
                }
            }
        }
        /* Pass 2: validate all register defs and track clobbered caller-saved GP regs. */
        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            const MOperand *op = &ins->ops[k];
            if (op->kind != MOP_PREG || !op->is_def) continue;
            MPReg p = op->u.preg;
            if (spec->is_fp_preg(p)) {
                if (spec->is_cs_fp(p, spec->ctx)) return false;
                continue;
            }
            if (spec->is_cs_gp(p, spec->ctx) || !spec->check_gp_reg(p, true, ins->op, spec->ctx)) {
                return false;
            }
            uint32_t r = spec->reg_num(p);
            if (r < max_gp) *clobbered_gp |= (1u << r);
        }
    }
    return true;
}

static bool sw_check_early_blk(const PirShrinkWrapSpec *spec, const MFunc *mf, uint32_t cand_id,
                               const MPReg cs_map[32], const uint8_t cs_map_w[32],
                               uint32_t *out_hop2) {
    *out_hop2 = UINT32_MAX;
    const MBlock *eb = &mf->blocks.data[cand_id];
    uint32_t elen = eb->insts.len;
    if (elen == 0u || elen > spec->max_early) return false;

    uint32_t clobbered_gp = 0u;
    const MInst *last = &eb->insts.data[elen - 1u];
    if (spec->is_early_term(last)) {
        return sw_check_early_insts(spec, eb, elen - 1u, cs_map, cs_map_w, &clobbered_gp);
    }
    /* Allow a 1-hop edge-split block (`MI_COPY...; b/jmp/j ret_blk`) jumping to a leaf RET block. */
    if (last->op == spec->uncond_br_op && last->op_count == 1u && last->ops[0].kind == MOP_BLOCK) {
        uint32_t nxt = last->ops[0].u.block_id;
        if (nxt == 0u || nxt == cand_id || nxt >= mf->blocks.len) return false;
        const MBlock *eb2 = &mf->blocks.data[nxt];
        uint32_t elen2 = eb2->insts.len;
        if (elen2 == 0u || (elen - 1u) + elen2 > spec->max_early) return false;
        if (!spec->is_early_term(&eb2->insts.data[elen2 - 1u])) return false;
        if (!sw_check_early_insts(spec, eb, elen - 1u, cs_map, cs_map_w, &clobbered_gp)) {
            return false;
        }
        if (!sw_check_early_insts(spec, eb2, elen2 - 1u, cs_map, cs_map_w, &clobbered_gp)) {
            return false;
        }
        *out_hop2 = nxt;
        return true;
    }
    return false;
}

static void sw_rewrite_inst(const PirShrinkWrapSpec *spec, MInst *ins,
                            const MPReg cs_map[32], MPReg li_retarget) {
    uint32_t max_gp = (spec->max_gp_regs <= 32u) ? spec->max_gp_regs : 32u;
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use) {
            MPReg p = ins->ops[k].u.preg;
            if (li_retarget != PIR_SW_MPREG_NONE && p == li_retarget) {
                ins->ops[k].u.preg = spec->li_retarget_scratch;
            } else if (spec->is_cs_gp(p, spec->ctx)) {
                uint32_t r = spec->reg_num(p);
                if (r < max_gp && cs_map[r] != PIR_SW_MPREG_NONE) {
                    ins->ops[k].u.preg = cs_map[r];
                }
            }
        }
    }
}

#define PIR_SW_MAX_REGION     12u
#define PIR_SW_MAX_EARLY_BLKS 16u

enum {
    SW_EDGE_FRONTIER = 0u,
    SW_EDGE_GUARD    = 1u,
    SW_EDGE_EARLY    = 2u
};

typedef struct {
    uint32_t orig_blk;
    uint32_t brc_tgt_idx;
    MPReg    li_retarget;
    uint32_t t_orig;
    uint32_t f_orig;
    uint8_t  t_kind;
    uint8_t  f_kind;
    uint32_t t_idx;
    uint32_t f_idx;
    bool     is_def_copy[PIR_SW_MAX_B0];
} SwGuardNode;

typedef struct {
    uint32_t orig_blk;
    uint32_t hop2_blk;
} SwEarlyNode;

typedef struct {
    SwGuardNode guards[PIR_SW_MAX_REGION];
    SwEarlyNode earlies[PIR_SW_MAX_EARLY_BLKS];
    MInst       def_copies[PIR_SW_MAX_COPIES];
    MPReg       cs_map[32];
    uint8_t     cs_map_w[32];
    uint32_t    n_guards;
    uint32_t    n_early;
    uint32_t    n_def_copies;
    uint32_t    written_gp;
    uint32_t    src_gp;
    uint32_t    slow_orig;
} SwState;

static bool sw_is_in_guards(const SwState *st, uint32_t blk_id) {
    for (uint32_t p = 0u; p < st->n_guards; ++p) {
        if (st->guards[p].orig_blk == blk_id) return true;
    }
    return false;
}

static bool sw_add_or_find_early(SwState *st, uint32_t orig_blk, uint32_t hop2_blk,
                                 uint32_t *out_idx) {
    for (uint32_t e = 0u; e < st->n_early; ++e) {
        if (st->earlies[e].orig_blk == orig_blk && st->earlies[e].hop2_blk == hop2_blk) {
            *out_idx = e;
            return true;
        }
    }
    if (st->n_early >= PIR_SW_MAX_EARLY_BLKS) return false;
    uint32_t idx = st->n_early++;
    st->earlies[idx].orig_blk = orig_blk;
    st->earlies[idx].hop2_blk = hop2_blk;
    *out_idx = idx;
    return true;
}

static void sw_try_classify_edge(const PirShrinkWrapSpec *spec, const MFunc *mf, SwState *st,
                                 uint32_t orig_blk, uint8_t *edge_kind, uint32_t *edge_idx) {
    if (*edge_kind != SW_EDGE_FRONTIER || sw_is_in_guards(st, orig_blk)) return;
    uint32_t hop2 = UINT32_MAX;
    if (sw_check_early_blk(spec, mf, orig_blk, st->cs_map, st->cs_map_w, &hop2) &&
        (hop2 == UINT32_MAX || !sw_is_in_guards(st, hop2))) {
        uint32_t eidx = 0u;
        if (sw_add_or_find_early(st, orig_blk, hop2, &eidx)) {
            *edge_kind = SW_EDGE_EARLY;
            *edge_idx  = eidx;
        }
    }
}

static void sw_classify_edges(const PirShrinkWrapSpec *spec, const MFunc *mf, SwState *st) {
    for (uint32_t g = 0u; g < st->n_guards; ++g) {
        SwGuardNode *gn = &st->guards[g];
        sw_try_classify_edge(spec, mf, st, gn->t_orig, &gn->t_kind, &gn->t_idx);
        sw_try_classify_edge(spec, mf, st, gn->f_orig, &gn->f_kind, &gn->f_idx);
    }
}

static bool sw_validate_guard_blk(const PirShrinkWrapSpec *spec, const MFunc *mf, uint32_t old_n,
                                  uint32_t cur_blk, uint32_t max_b0, uint32_t max_copies,
                                  uint32_t max_gp, bool allow_new_def_copies,
                                  bool allow_li_retarget, const SwState *st,
                                  SwGuardNode *out_node, SwState *out_next_st) {
    if (cur_blk >= old_n) return false;
    const MBlock *gb = &mf->blocks.data[cur_blk];
    uint32_t len = gb->insts.len;
    if (len < 2u || len > max_b0) return false;

    const MInst *br_c = &gb->insts.data[len - 2u];
    const MInst *br_u = &gb->insts.data[len - 1u];
    uint32_t brc_tgt_idx = 0u;
    if (!spec->match_cond_br(br_c, &brc_tgt_idx) ||
        br_u->op != spec->uncond_br_op || br_u->op_count != 1u ||
        br_u->ops[0].kind != MOP_BLOCK) {
        return false;
    }
    uint32_t t_blk = br_c->ops[brc_tgt_idx].u.block_id;
    uint32_t f_blk = br_u->ops[0].u.block_id;
    if (t_blk == 0u || f_blk == 0u || t_blk == f_blk ||
        t_blk == cur_blk || f_blk == cur_blk ||
        t_blk >= old_n || f_blk >= old_n) {
        return false;
    }
    if (sw_is_in_guards(st, t_blk) || sw_is_in_guards(st, f_blk)) {
        return false;
    }

    MPReg    t_cs_map[32];
    uint8_t  t_cs_map_w[32];
    MInst    t_def_copies[PIR_SW_MAX_COPIES];
    bool     t_is_def_copy[PIR_SW_MAX_B0];
    memcpy(t_cs_map, st->cs_map, sizeof(t_cs_map));
    memcpy(t_cs_map_w, st->cs_map_w, sizeof(t_cs_map_w));
    memcpy(t_def_copies, st->def_copies, sizeof(t_def_copies));
    memset(t_is_def_copy, 0, sizeof(t_is_def_copy));
    uint32_t t_n_def_copies = st->n_def_copies;
    uint32_t t_written_gp   = st->written_gp;
    uint32_t t_src_gp       = st->src_gp;
    MPReg    t_li_retarget  = PIR_SW_MPREG_NONE;

    for (uint32_t j = 0u; j + 1u < len; ++j) {
        const MInst *ins = &gb->insts.data[j];
        bool is_last_br = (j + 2u == len);
        if (!spec->inst_allowed(ins, is_last_br)) return false;

        if (allow_new_def_copies && !is_last_br &&
            (ins->op == MI_COPY || ins->op == spec->mov_rr_op) &&
            (!spec->check_copy_width || ins->width == 4u || ins->width == 8u) &&
            ins->op_count == 2u &&
            ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
            spec->is_cs_gp(ins->ops[0].u.preg, spec->ctx)) {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            uint32_t dn = spec->reg_num(d);
            uint32_t sn = spec->reg_num(s);
            if (!spec->is_safe_arg_gp(s, spec->ctx) || dn >= max_gp || sn >= max_gp ||
                t_cs_map[dn] != PIR_SW_MPREG_NONE ||
                (t_written_gp & (1u << sn)) != 0u || t_n_def_copies >= max_copies) {
                return false;
            }
            t_cs_map[dn]     = s;
            t_cs_map_w[dn]   = ins->width;
            t_is_def_copy[j] = true;
            t_src_gp        |= (1u << sn);
            t_def_copies[t_n_def_copies++] = *ins;
            continue;
        }

        if (allow_li_retarget && spec->li_retarget_op != MI_NOP && len >= 3u && j + 3u == len &&
            ins->op == spec->li_retarget_op && ins->op_count == 2u &&
            ins->ops[0].kind == MOP_PREG &&
            spec->is_safe_arg_gp(ins->ops[0].u.preg, spec->ctx)) {
            MPReg lr = ins->ops[0].u.preg;
            uint32_t rn = spec->reg_num(lr);
            if (rn < max_gp && (t_src_gp & (1u << rn)) != 0u &&
                (t_written_gp & (1u << rn)) == 0u &&
                t_li_retarget == PIR_SW_MPREG_NONE && spec->reg_dead_on_entry &&
                spec->reg_dead_on_entry(mf, t_blk, lr) &&
                spec->reg_dead_on_entry(mf, f_blk, lr)) {
                t_li_retarget = lr;
                continue;
            }
        }

        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            const MOperand *op = &ins->ops[k];
            if (op->kind != MOP_PREG) continue;
            MPReg p = op->u.preg;
            if (spec->is_fp_preg(p)) {
                if (spec->is_cs_fp(p, spec->ctx)) return false;
                continue;
            }
            if (!spec->check_gp_reg(p, op->is_def, ins->op, spec->ctx)) {
                return false;
            }
            uint32_t r = spec->reg_num(p);
            if (op->is_def) {
                if (spec->is_cs_gp(p, spec->ctx)) return false;
                if (r < max_gp && (t_src_gp & (1u << r)) != 0u) return false;
                if (r < max_gp) t_written_gp |= (1u << r);
            }
            if (op->is_use && spec->is_cs_gp(p, spec->ctx)) {
                if (r >= max_gp || t_cs_map[r] == PIR_SW_MPREG_NONE) return false;
                if (spec->op_needs_64 && t_cs_map_w[r] == 4u && spec->op_needs_64(ins, k)) {
                    return false;
                }
            }
        }
    }
    if ((t_written_gp & t_src_gp) != 0u) return false;

    memset(out_node, 0, sizeof(*out_node));
    out_node->orig_blk    = cur_blk;
    out_node->brc_tgt_idx = brc_tgt_idx;
    out_node->li_retarget = t_li_retarget;
    out_node->t_orig      = t_blk;
    out_node->f_orig      = f_blk;
    out_node->t_kind      = SW_EDGE_FRONTIER;
    out_node->f_kind      = SW_EDGE_FRONTIER;
    memcpy(out_node->is_def_copy, t_is_def_copy, sizeof(t_is_def_copy));

    if (out_next_st) {
        memcpy(out_next_st->cs_map, t_cs_map, sizeof(t_cs_map));
        memcpy(out_next_st->cs_map_w, t_cs_map_w, sizeof(t_cs_map_w));
        memcpy(out_next_st->def_copies, t_def_copies, sizeof(t_def_copies));
        out_next_st->n_def_copies = t_n_def_copies;
        out_next_st->written_gp   = t_written_gp;
        out_next_st->src_gp       = t_src_gp;
    }
    return true;
}

static void sw_rewire_frontier_to_guard(SwState *st, uint32_t orig_blk, uint32_t new_gidx) {
    for (uint32_t g = 0u; g < st->n_guards; ++g) {
        SwGuardNode *gn = &st->guards[g];
        if (gn->t_kind == SW_EDGE_FRONTIER && gn->t_orig == orig_blk) {
            gn->t_kind = SW_EDGE_GUARD;
            gn->t_idx  = new_gidx;
        }
        if (gn->f_kind == SW_EDGE_FRONTIER && gn->f_orig == orig_blk) {
            gn->f_kind = SW_EDGE_GUARD;
            gn->f_idx  = new_gidx;
        }
    }
}

static bool sw_u32_in_list(const uint32_t *arr, uint32_t n, uint32_t v) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (arr[i] == v) return true;
    }
    return false;
}

bool pir_frame_try_shrink_wrap(MFunc *mf, const PirShrinkWrapSpec *spec,
                               uint32_t *out_prologue_blk, uint32_t *out_first_early_blk) {
    if (out_prologue_blk)    *out_prologue_blk    = 0u;
    if (out_first_early_blk) *out_first_early_blk = UINT32_MAX;
    if (mf->blocks.len < 2u) return false;

    uint32_t max_b0     = (spec->max_b0 <= PIR_SW_MAX_B0) ? spec->max_b0 : PIR_SW_MAX_B0;
    uint32_t max_copies = (spec->max_copies <= PIR_SW_MAX_COPIES) ? spec->max_copies : PIR_SW_MAX_COPIES;
    uint32_t max_nodes  = (spec->max_chain <= PIR_SW_MAX_REGION) ? spec->max_chain : PIR_SW_MAX_REGION;
    if (!out_prologue_blk || !out_first_early_blk) max_nodes = 1u;
    if (max_nodes == 0u) return false;
    uint32_t max_gp     = (spec->max_gp_regs <= 32u) ? spec->max_gp_regs : 32u;

    uint32_t old_n = mf->blocks.len;
    uint32_t *pred_cnt = (uint32_t *)calloc((size_t)old_n, sizeof(uint32_t));
    if (!pred_cnt) return false;

    /* Count incoming edges per block (including MJTable targets AND default_blk) and
     * reject functions containing disallowed metadata instructions (e.g. EH/LSDA). */
    for (uint32_t b = 0u; b < old_n; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (spec->reject_func_inst && spec->reject_func_inst(ins)) {
                free(pred_cnt);
                return false;
            }
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id < old_n) {
                    pred_cnt[ins->ops[k].u.block_id]++;
                }
            }
        }
        if (max_nodes > 1u && b + 1u < old_n) {
            bool has_uncond_term = false;
            if (blk->insts.len > 0u && spec->is_uncond_term) {
                has_uncond_term = spec->is_uncond_term(blk->insts.data[blk->insts.len - 1u].op);
            }
            if (!has_uncond_term) pred_cnt[b + 1u]++;
        }
    }
    for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
        const MJTable *tbl = &mf->jtables.data[jt];
        for (uint32_t k = 0u; k < tbl->num_entries; ++k) {
            if (tbl->targets[k] < old_n) pred_cnt[tbl->targets[k]]++;
        }
        if (tbl->default_blk < old_n) pred_cnt[tbl->default_blk]++;
    }
    if (pred_cnt[0] != 0u) {
        free(pred_cnt);
        return false;
    }

    SwState *cur  = (SwState *)calloc(1u, sizeof(SwState));
    SwState *best = (SwState *)calloc(1u, sizeof(SwState));
    if (!cur || !best) {
        free(cur);
        free(best);
        free(pred_cnt);
        return false;
    }
    for (uint32_t r = 0u; r < 32u; ++r) {
        cur->cs_map[r] = PIR_SW_MPREG_NONE;
    }

    SwGuardNode root_node;
    if (!sw_validate_guard_blk(spec, mf, old_n, 0u, max_b0, max_copies, max_gp,
                               true, max_nodes == 1u, cur, &root_node, cur)) {
        free(cur);
        free(best);
        free(pred_cnt);
        return false;
    }
    cur->guards[cur->n_guards++] = root_node;

    bool has_best     = false;
    bool spine_intact = true;

    for (;;) {
        sw_classify_edges(spec, mf, cur);

        uint32_t front[2u * PIR_SW_MAX_REGION];
        uint32_t n_front = 0u;
        bool cycle_hit = false;
        for (uint32_t g = 0u; g < cur->n_guards; ++g) {
            const SwGuardNode *gn = &cur->guards[g];
            if (gn->t_kind == SW_EDGE_FRONTIER) {
                if (sw_is_in_guards(cur, gn->t_orig)) { cycle_hit = true; break; }
                if (!sw_u32_in_list(front, n_front, gn->t_orig)) front[n_front++] = gn->t_orig;
            }
            if (gn->f_kind == SW_EDGE_FRONTIER) {
                if (sw_is_in_guards(cur, gn->f_orig)) { cycle_hit = true; break; }
                if (!sw_u32_in_list(front, n_front, gn->f_orig)) front[n_front++] = gn->f_orig;
            }
        }
        if (cycle_hit || n_front == 0u) break;

        if (n_front == 1u && cur->n_early >= 1u) {
            cur->slow_orig = front[0];
            *best = *cur;
            has_best = true;
        }

        if (cur->n_guards >= max_nodes) break;

        if (n_front == 1u) {
            uint32_t cand = front[0];
            if (pred_cnt[cand] != 1u) break;
            SwGuardNode gnode;
            if (!sw_validate_guard_blk(spec, mf, old_n, cand, max_b0, max_copies, max_gp,
                                       spine_intact, false, cur, &gnode, cur)) {
                break;
            }
            uint32_t gidx = cur->n_guards;
            sw_rewire_frontier_to_guard(cur, cand, gidx);
            cur->guards[cur->n_guards++] = gnode;
        } else {
            /* Multi-way decision tree / switch branch: freeze deferred copies so
             * sw_prologue only emits copies unconditionally executed on entry. */
            spine_intact = false;
            uint32_t best_cand = UINT32_MAX;
            int      best_score = -1;
            SwGuardNode best_node;
            memset(&best_node, 0, sizeof(best_node));

            for (uint32_t fi = 0u; fi < n_front; ++fi) {
                uint32_t cand = front[fi];
                if (pred_cnt[cand] != 1u) continue;
                SwGuardNode gnode;
                if (!sw_validate_guard_blk(spec, mf, old_n, cand, max_b0, max_copies, max_gp,
                                           false, false, cur, &gnode, NULL)) {
                    continue;
                }
                uint32_t h1 = UINT32_MAX, h2 = UINT32_MAX;
                bool t_early = sw_check_early_blk(spec, mf, gnode.t_orig, cur->cs_map, cur->cs_map_w, &h1) &&
                               (h1 == UINT32_MAX || !sw_is_in_guards(cur, h1));
                bool f_early = sw_check_early_blk(spec, mf, gnode.f_orig, cur->cs_map, cur->cs_map_w, &h2) &&
                               (h2 == UINT32_MAX || !sw_is_in_guards(cur, h2));
                bool t_known = t_early || sw_u32_in_list(front, n_front, gnode.t_orig);
                bool f_known = f_early || sw_u32_in_list(front, n_front, gnode.f_orig);
                int score = (t_known && f_known) ? 2 : ((t_early || f_early) ? 1 : 0);
                if (score > best_score) {
                    best_score = score;
                    best_cand  = cand;
                    best_node  = gnode;
                    if (score == 2) break;
                }
            }
            if (best_cand == UINT32_MAX) break;
            if (!sw_validate_guard_blk(spec, mf, old_n, best_cand, max_b0, max_copies, max_gp,
                                       false, false, cur, &best_node, cur)) {
                break;
            }
            uint32_t gidx = cur->n_guards;
            sw_rewire_frontier_to_guard(cur, best_cand, gidx);
            cur->guards[cur->n_guards++] = best_node;
        }
    }

    free(pred_cnt);
    free(cur);
    if (!has_best) {
        free(best);
        return false;
    }

    /* Layout after transformation (shift = n_guards + n_early):
     *   blocks 0 .. n_guards-1:                     rewritten lightweight guard tree
     *   blocks n_guards .. n_guards+n_early-1:      cloned early-return leaf blocks (NO epilogue)
     *   block  n_guards+n_early:                    sw_prologue (prologue + def_copies + br slow_orig)
     *   blocks shift+1 .. old_n+shift-1:            original blocks 1..old_n-1 (full epilogues)
     */
    uint32_t n_guards     = best->n_guards;
    uint32_t n_early      = best->n_early;
    uint32_t first_early  = n_guards;
    uint32_t prologue_blk = n_guards + n_early;
    uint32_t shift        = n_guards + n_early;

    MInstVec g_new[PIR_SW_MAX_REGION];
    MInstVec e_new[PIR_SW_MAX_EARLY_BLKS];
    memset(g_new, 0, sizeof(g_new));
    memset(e_new, 0, sizeof(e_new));

    for (uint32_t i = 0u; i < n_guards; ++i) {
        const SwGuardNode *gn = &best->guards[i];
        const MBlock *gb = &mf->blocks.data[gn->orig_blk];
        uint32_t len = gb->insts.len;
        for (uint32_t j = 0u; j + 2u < len; ++j) {
            if (gn->is_def_copy[j]) continue;
            MInst mi = gb->insts.data[j];
            if (gn->li_retarget != PIR_SW_MPREG_NONE && j + 3u == len &&
                mi.op == spec->li_retarget_op) {
                mi.ops[0].u.preg = spec->li_retarget_scratch;
            } else {
                sw_rewrite_inst(spec, &mi, best->cs_map, PIR_SW_MPREG_NONE);
            }
            PIR_VEC_PUSH(&g_new[i], mi);
        }
        uint32_t t_new = (gn->t_kind == SW_EDGE_GUARD) ? gn->t_idx
                       : (gn->t_kind == SW_EDGE_EARLY) ? (first_early + gn->t_idx)
                                                       : prologue_blk;
        uint32_t f_new = (gn->f_kind == SW_EDGE_GUARD) ? gn->f_idx
                       : (gn->f_kind == SW_EDGE_EARLY) ? (first_early + gn->f_idx)
                                                       : prologue_blk;
        MInst new_brc = gb->insts.data[len - 2u];
        sw_rewrite_inst(spec, &new_brc, best->cs_map, gn->li_retarget);
        new_brc.ops[gn->brc_tgt_idx].u.block_id = t_new;
        PIR_VEC_PUSH(&g_new[i], new_brc);
        MInst new_bru = gb->insts.data[len - 1u];
        new_bru.ops[0].u.block_id = f_new;
        PIR_VEC_PUSH(&g_new[i], new_bru);
    }

    for (uint32_t i = 0u; i < n_early; ++i) {
        const MBlock *eb = &mf->blocks.data[best->earlies[i].orig_blk];
        if (best->earlies[i].hop2_blk == UINT32_MAX) {
            for (uint32_t j = 0u; j < eb->insts.len; ++j) {
                MInst mi = eb->insts.data[j];
                sw_rewrite_inst(spec, &mi, best->cs_map, PIR_SW_MPREG_NONE);
                PIR_VEC_PUSH(&e_new[i], mi);
            }
        } else {
            for (uint32_t j = 0u; j + 1u < eb->insts.len; ++j) {
                MInst mi = eb->insts.data[j];
                sw_rewrite_inst(spec, &mi, best->cs_map, PIR_SW_MPREG_NONE);
                PIR_VEC_PUSH(&e_new[i], mi);
            }
            const MBlock *eb2 = &mf->blocks.data[best->earlies[i].hop2_blk];
            for (uint32_t j = 0u; j < eb2->insts.len; ++j) {
                MInst mi = eb2->insts.data[j];
                sw_rewrite_inst(spec, &mi, best->cs_map, PIR_SW_MPREG_NONE);
                PIR_VEC_PUSH(&e_new[i], mi);
            }
        }
    }

    MInstVec prol_insts = {0};
    for (uint32_t c = 0u; c < best->n_def_copies; ++c) {
        PIR_VEC_PUSH(&prol_insts, best->def_copies[c]);
    }
    PIR_VEC_PUSH(&prol_insts, minst_make_1(spec->uncond_br_op, spec->uncond_br_width, 0u,
                                           mop_block(best->slow_orig + shift)));

    MBlock zblk;
    memset(&zblk, 0, sizeof(zblk));
    for (uint32_t s = 0u; s < shift; ++s) {
        PIR_VEC_PUSH(&mf->blocks, zblk);
    }
    memmove(&mf->blocks.data[shift + 1u], &mf->blocks.data[1],
            (size_t)(old_n - 1u) * sizeof(MBlock));

    PIR_VEC_FREE(&mf->blocks.data[0].insts);
    mf->blocks.data[0].insts = g_new[0];

    for (uint32_t i = 1u; i < n_guards; ++i) {
        memset(&mf->blocks.data[i], 0, sizeof(MBlock));
        mf->blocks.data[i].id    = i;
        mf->blocks.data[i].label = "sw_guard";
        mf->blocks.data[i].insts = g_new[i];
    }
    for (uint32_t i = 0u; i < n_early; ++i) {
        uint32_t bid = first_early + i;
        memset(&mf->blocks.data[bid], 0, sizeof(MBlock));
        mf->blocks.data[bid].id    = bid;
        mf->blocks.data[bid].label = "sw_early_ret";
        mf->blocks.data[bid].insts = e_new[i];
    }
    memset(&mf->blocks.data[prologue_blk], 0, sizeof(MBlock));
    mf->blocks.data[prologue_blk].id    = prologue_blk;
    mf->blocks.data[prologue_blk].label = "sw_prologue";
    mf->blocks.data[prologue_blk].insts = prol_insts;

    /* Clear dead moved guard blocks (best->guards[1..n_guards-1] had pred_cnt == 1). */
    for (uint32_t i = 1u; i < n_guards; ++i) {
        mf->blocks.data[best->guards[i].orig_blk + shift].insts.len = 0u;
    }

    for (uint32_t b = shift + 1u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        blk->id = b;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id >= 1u) {
                    ins->ops[k].u.block_id += shift;
                }
            }
        }
    }
    for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
        MJTable *tbl = &mf->jtables.data[jt];
        for (uint32_t k = 0u; k < tbl->num_entries; ++k) {
            if (tbl->targets[k] >= 1u) tbl->targets[k] += shift;
        }
        if (tbl->default_blk >= 1u) tbl->default_blk += shift;
    }

    free(best);
    if (out_prologue_blk)    *out_prologue_blk    = prologue_blk;
    if (out_first_early_blk) *out_first_early_blk = first_early;
    return true;
}

/* =========================================================================
 * Shared 32-bit Pre-RA MIR Counted-Loop Strength Reduction (RV32/MIPS32/SPARC32)
 * ========================================================================= */

static bool lsr32_is_branch_op(const PirMirLsr32Ops *ops, MOpcode op) {
    if (op == ops->op_j || op == ops->op_bcc) return true;
    if (ops->op_cmp   != MI_NOP && op == ops->op_cmp)   return true;
    if (ops->op_cmpi  != MI_NOP && op == ops->op_cmpi)  return true;
    if (ops->op_cmpl  != MI_NOP && op == ops->op_cmpl)  return true;
    if (ops->op_cmpli != MI_NOP && op == ops->op_cmpli) return true;
    if (ops->op_bci   != MI_NOP && op == ops->op_bci)   return true;
    if (ops->op_br_z  != MI_NOP && op == ops->op_br_z)  return true;
    if (ops->op_br_nz != MI_NOP && op == ops->op_br_nz) return true;
    return false;
}

static bool lsr32_mblk_is_copy_tramp(const MBlock *blk, MOpcode op_j, uint32_t target_blk) {
    if (blk->insts.len == 0u) return false;
    const MInst *last = &blk->insts.data[blk->insts.len - 1u];
    if (last->op != op_j || last->op_count < 1u ||
        last->ops[0].kind != MOP_BLOCK || last->ops[0].u.block_id != target_blk) {
        return false;
    }
    for (uint32_t i = 0u; i + 1u < blk->insts.len; ++i) {
        MOpcode op = blk->insts.data[i].op;
        if (op != MI_PCOPY && op != MI_COPY && op != MI_NOP) return false;
    }
    return true;
}

static bool lsr32_vreg_in_block_uses(const MFunc *mf, uint32_t bid, MVReg v, uint32_t skip_idx,
                                     MVReg excl_pcopy_dst) {
    const MBlock *blk = &mf->blocks.data[bid];
    for (uint32_t i = 0u; i < blk->insts.len; ++i) {
        if (i == skip_idx) continue;
        const MInst *ins = &blk->insts.data[i];
        if (ins->op == MI_NOP) continue;
        if (ins->op == MI_PCOPY) {
            const MPCopyBundle *pb = &mf->pcopies.data[ins->aux_id];
            for (uint32_t e = 0u; e < pb->count; ++e) {
                if (excl_pcopy_dst != MVREG_NONE && pb->entries[e].dst == excl_pcopy_dst) continue;
                if (!pb->entries[e].src_is_imm && pb->entries[e].src == v) return true;
            }
            continue;
        }
        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use && ins->ops[k].u.vreg == v) {
                return true;
            }
        }
    }
    return false;
}

static uint32_t lsr32_count_block_uses(const MFunc *mf, uint32_t bid, MVReg v) {
    const MBlock *blk = &mf->blocks.data[bid];
    uint32_t cnt = 0u;
    for (uint32_t i = 0u; i < blk->insts.len; ++i) {
        const MInst *ins = &blk->insts.data[i];
        if (ins->op == MI_NOP) continue;
        if (ins->op == MI_PCOPY) {
            const MPCopyBundle *pb = &mf->pcopies.data[ins->aux_id];
            for (uint32_t e = 0u; e < pb->count; ++e) {
                if (!pb->entries[e].src_is_imm && pb->entries[e].src == v) cnt++;
            }
            continue;
        }
        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use && ins->ops[k].u.vreg == v) {
                cnt++;
            }
        }
    }
    return cnt;
}

static void lsr32_inst_adjust_uses(const MFunc *mf, const MInst *ins,
                                   uint32_t *use_cnt, uint32_t nv, int32_t delta) {
    if (ins->op == MI_NOP) return;
    if (ins->op == MI_PCOPY) {
        const MPCopyBundle *pb = &mf->pcopies.data[ins->aux_id];
        for (uint32_t e = 0u; e < pb->count; ++e) {
            if (!pb->entries[e].src_is_imm && pb->entries[e].src < nv) {
                use_cnt[pb->entries[e].src] = (uint32_t)((int32_t)use_cnt[pb->entries[e].src] + delta);
            }
        }
        return;
    }
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_use && ins->ops[k].u.vreg < nv) {
            use_cnt[ins->ops[k].u.vreg] = (uint32_t)((int32_t)use_cnt[ins->ops[k].u.vreg] + delta);
        }
    }
}

static bool lsr32_vreg_used_outside(const MFunc *mf, MVReg v, uint32_t b1, uint32_t b2,
                                    const uint32_t *use_cnt, uint32_t nv) {
    if (v >= nv) return false;
    uint32_t in_blks = lsr32_count_block_uses(mf, b1, v);
    if (b2 != UINT32_MAX && b2 != b1) in_blks += lsr32_count_block_uses(mf, b2, v);
    return use_cnt[v] > in_blks;
}

static MVReg lsr32_unwrap_copy_in_blk(const MBlock *hb, uint32_t h, const uint32_t *def_cnt,
                                      const uint32_t *def_blk, const uint32_t *def_idx,
                                      uint32_t nv, MVReg v, uint32_t lim) {
    for (uint32_t step = 0u; step < 4u; ++step) {
        if (v >= nv || def_cnt[v] != 1u || def_blk[v] != h) break;
        uint32_t di = def_idx[v];
        if (di >= lim || di >= hb->insts.len) break;
        const MInst *d = &hb->insts.data[di];
        if (d->op == MI_COPY && d->op_count >= 2u &&
            d->ops[0].kind == MOP_VREG && d->ops[0].u.vreg == v &&
            d->ops[1].kind == MOP_VREG) {
            v   = d->ops[1].u.vreg;
            lim = di;
        } else {
            break;
        }
    }
    return v;
}

static bool lsr32_is_zero_vreg(const MFunc *mf, MOpcode op_li, MVReg v,
                               const uint32_t *def_cnt, const uint32_t *def_blk,
                               const uint32_t *def_idx) {
    if (v >= mf->vregs.len || def_cnt[v] != 1u) return false;
    uint32_t b = def_blk[v], i = def_idx[v];
    if (b >= mf->blocks.len || i >= mf->blocks.data[b].insts.len) return false;
    const MInst *ins = &mf->blocks.data[b].insts.data[i];
    return ins->op == op_li && ins->op_count >= 2u &&
           ins->ops[0].kind == MOP_VREG && ins->ops[0].u.vreg == v &&
           ins->ops[1].kind == MOP_IMM && ins->ops[1].u.imm == 0;
}

static bool lsr32_is_eq_zero_flag(const MFunc *mf, const PirMirLsr32Ops *ops,
                                  MVReg flag, MVReg target, const uint32_t *def_cnt,
                                  const uint32_t *def_blk, const uint32_t *def_idx) {
    if (flag >= mf->vregs.len || def_cnt[flag] != 1u) return false;
    uint32_t b = def_blk[flag], i = def_idx[flag];
    if (b >= mf->blocks.len || i >= mf->blocks.data[b].insts.len) return false;
    const MInst *ins = &mf->blocks.data[b].insts.data[i];
    if (ops->op_seqz != MI_NOP && ins->op == ops->op_seqz && ins->op_count >= 2u &&
        ins->ops[0].kind == MOP_VREG && ins->ops[0].u.vreg == flag &&
        ins->ops[1].kind == MOP_VREG && ins->ops[1].u.vreg == target) {
        return true;
    }
    if (ops->op_cmpi_set != MI_NOP && ins->op == ops->op_cmpi_set && ins->op_count >= 4u &&
        ins->ops[0].kind == MOP_VREG && ins->ops[0].u.vreg == flag &&
        ins->ops[1].kind == MOP_VREG && ins->ops[1].u.vreg == target &&
        ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0 &&
        ins->ops[3].kind == MOP_COND && ins->ops[3].u.cond == MCOND_EQ) {
        return true;
    }
    return false;
}

static bool lsr32_guard_proves_nonzero(const MFunc *mf, const PirMirLsr32Ops *ops,
                                       uint32_t pre_blk, MVReg limit, const uint32_t *def_cnt,
                                       const uint32_t *def_blk, const uint32_t *def_idx) {
    if (limit >= mf->vregs.len || def_cnt[limit] != 1u) return false;
    uint32_t cur = pre_blk;
    for (uint32_t step = 0u; step < 3u; ++step) {
        const MBlock *cb = &mf->blocks.data[cur];
        if (cb->preds.len != 1u) return false;
        uint32_t g = cb->preds.data[0];
        if (g >= mf->blocks.len || g == cur) return false;
        const MBlock *gb = &mf->blocks.data[g];
        if (gb->insts.len >= 2u) {
            const MInst *br  = &gb->insts.data[gb->insts.len - 2u];
            const MInst *jmp = &gb->insts.data[gb->insts.len - 1u];
            if (jmp->op == ops->op_j && jmp->op_count >= 1u) {
                uint32_t fb = jmp->ops[0].u.block_id;
                if (ops->zero_preg != MREG_NONE && br->op == ops->op_bcc && br->op_count >= 4u) {
                    MCond cc = br->ops[ops->bcc_cond_op].u.cond;
                    uint32_t tb = br->ops[3].u.block_id;
                    bool rhs_zero = (br->ops[ops->bcc_rhs_op].kind == MOP_PREG &&
                                     br->ops[ops->bcc_rhs_op].u.preg == ops->zero_preg);
                    if (rhs_zero && br->ops[ops->bcc_lhs_op].kind == MOP_VREG) {
                        MVReg lhs = br->ops[ops->bcc_lhs_op].u.vreg;
                        if (lhs == limit) {
                            if (cc == MCOND_EQ && fb == cur && tb != cur) return true;
                            if (cc == MCOND_NE && tb == cur && fb != cur) return true;
                        }
                        if (lsr32_is_eq_zero_flag(mf, ops, lhs, limit, def_cnt, def_blk, def_idx)) {
                            if (cc == MCOND_NE && fb == cur && tb != cur) return true;
                            if (cc == MCOND_EQ && tb == cur && fb != cur) return true;
                        }
                    }
                } else if (ops->op_br_z != MI_NOP &&
                           (br->op == ops->op_br_z || br->op == ops->op_br_nz) &&
                           br->op_count >= 2u && br->ops[0].kind == MOP_VREG) {
                    MVReg lhs = br->ops[0].u.vreg;
                    uint32_t tb = br->ops[1].u.block_id;
                    if (lhs == limit) {
                        if (br->op == ops->op_br_z  && fb == cur && tb != cur) return true;
                        if (br->op == ops->op_br_nz && tb == cur && fb != cur) return true;
                    }
                    if (lsr32_is_eq_zero_flag(mf, ops, lhs, limit, def_cnt, def_blk, def_idx)) {
                        if (br->op == ops->op_br_nz && fb == cur && tb != cur) return true;
                        if (br->op == ops->op_br_z  && tb == cur && fb != cur) return true;
                    }
                } else if (ops->op_bci != MI_NOP && br->op == ops->op_bci && br->op_count >= 4u &&
                           br->ops[0].kind == MOP_VREG && br->ops[0].u.vreg == limit &&
                           br->ops[1].kind == MOP_IMM && br->ops[1].u.imm == 0) {
                    MCond cc = br->ops[2].u.cond;
                    uint32_t tb = br->ops[3].u.block_id;
                    if ((cc == MCOND_EQ || cc == MCOND_LE) && fb == cur && tb != cur) return true;
                    if ((cc == MCOND_NE || cc == MCOND_GT || cc == MCOND_HI) &&
                        tb == cur && fb != cur) return true;
                } else if ((ops->op_cmpi != MI_NOP || ops->op_cmpli != MI_NOP) && gb->insts.len >= 3u) {
                    const MInst *ci = &gb->insts.data[gb->insts.len - 3u];
                    bool is_signed_cmp = (ops->op_cmpi != MI_NOP && ci->op == ops->op_cmpi);
                    bool is_unsign_cmp = (ops->op_cmpli != MI_NOP && ci->op == ops->op_cmpli);
                    if ((is_signed_cmp || is_unsign_cmp) && br->op == ops->op_bcc &&
                        ci->op_count >= 2u && br->op_count >= 2u &&
                        ci->ops[0].kind == MOP_VREG && ci->ops[0].u.vreg == limit &&
                        ci->ops[1].kind == MOP_IMM && ci->ops[1].u.imm == 0) {
                        MCond cc = br->ops[ops->bcc_cond_op].u.cond;
                        uint32_t tb = br->ops[1].u.block_id;
                        if ((cc == MCOND_EQ || (is_signed_cmp && cc == MCOND_LE) ||
                             (is_unsign_cmp && cc == MCOND_LS)) &&
                            fb == cur && tb != cur) {
                            return true;
                        }
                        if ((cc == MCOND_NE || (is_signed_cmp && cc == MCOND_GT) ||
                             (is_unsign_cmp && cc == MCOND_HI)) &&
                            tb == cur && fb != cur) {
                            return true;
                        }
                    }
                }
            }
        }
        cur = g;
    }
    return false;
}

static void lsr32_insert_before_tail(const PirMirLsr32Ops *ops, MBlock *blk, MInst ins,
                                     bool skip_pcopy) {
    uint32_t pos = blk->insts.len;
    while (pos > 0u) {
        MOpcode op = blk->insts.data[pos - 1u].op;
        if (lsr32_is_branch_op(ops, op) || (skip_pcopy && op == MI_PCOPY)) pos--;
        else break;
    }
    PIR_VEC_PUSH(&blk->insts, ins);
    for (uint32_t k = blk->insts.len - 1u; k > pos; --k) {
        blk->insts.data[k] = blk->insts.data[k - 1u];
    }
    blk->insts.data[pos] = ins;
}

static void lsr32_append_pcopy(MFunc *mf, const PirMirLsr32Ops *ops, MBlock *blk,
                               const MPCopyEntry *extra, uint32_t n_extra, MVReg remove_dst) {
    uint32_t pc_idx = UINT32_MAX;
    uint32_t scan = blk->insts.len;
    while (scan > 0u) {
        scan--;
        MOpcode op = blk->insts.data[scan].op;
        if (op == MI_NOP || op == ops->op_j) continue;
        if (op == MI_PCOPY) pc_idx = scan;
        break;
    }
    if (pc_idx != UINT32_MAX) {
        const MPCopyBundle *old_pb = &mf->pcopies.data[blk->insts.data[pc_idx].aux_id];
        uint32_t cap = old_pb->count + n_extra;
        MPCopyEntry *ents = (MPCopyEntry *)calloc(cap ? cap : 1u, sizeof(MPCopyEntry));
        if (!ents) abort();
        uint32_t cnt = 0u;
        for (uint32_t e = 0u; e < old_pb->count; ++e) {
            if (remove_dst != MVREG_NONE && old_pb->entries[e].dst == remove_dst) continue;
            ents[cnt++] = old_pb->entries[e];
        }
        for (uint32_t e = 0u; e < n_extra; ++e) ents[cnt++] = extra[e];
        if (cnt == 0u) blk->insts.data[pc_idx].op = MI_NOP;
        else blk->insts.data[pc_idx].aux_id = mfunc_add_pcopy(mf, ents, cnt);
        free(ents);
        return;
    }
    if (n_extra > 0u) {
        uint32_t pid = mfunc_add_pcopy(mf, extra, n_extra);
        MInst pc = minst_make(MI_PCOPY, 0u, 0u);
        pc.aux_id = pid;
        lsr32_insert_before_tail(ops, blk, pc, false);
    }
}

void pir_mir_opt_lsr32(MFunc *mf, const PirMirLsr32Ops *ops,
                       const uint8_t *vreg_u16_bounded, uint32_t init_vregs) {
    uint32_t nb = mf->blocks.len;
    if (nb < 2u || !ops) return;
    uint8_t ptr_w = (ops->ptr_width == 8u) ? 8u : 4u;

    uint32_t *def_cnt         = NULL;
    uint32_t *use_cnt         = NULL;
    uint32_t *def_blk         = NULL;
    uint32_t *def_idx         = NULL;
    uint32_t *def_in_loop_gen = NULL;
    uint32_t  def_cap         = 0u;
    uint32_t  cur_gen         = 0u;
    bool      def_cnt_dirty   = true;

    for (uint32_t h = 1u; h < nb; ++h) {
        MBlock *hb = &mf->blocks.data[h];
        if (hb->preds.len != 2u || hb->insts.len < 4u) continue;

        /* Identify Pre and Latch (single-pred copy trampoline back to h). */
        uint32_t pre = UINT32_MAX, latch = UINT32_MAX;
        for (uint32_t p = 0u; p < 2u; ++p) {
            uint32_t pid = hb->preds.data[p];
            if (pid >= nb) continue;
            const MBlock *pb = &mf->blocks.data[pid];
            if (pid != h && pb->preds.len == 1u && pb->preds.data[0] == h &&
                pb->succs.len == 1u && pb->succs.data[0] == h &&
                lsr32_mblk_is_copy_tramp(pb, ops->op_j, h)) {
                latch = pid;
            } else if (pid != h && pb->succs.len == 1u && pb->succs.data[0] == h) {
                const MInst *last = pb->insts.len > 0u ? &pb->insts.data[pb->insts.len - 1u] : NULL;
                if (last && last->op == ops->op_j && last->op_count >= 1u &&
                    last->ops[0].kind == MOP_BLOCK && last->ops[0].u.block_id == h) {
                    pre = pid;
                }
            }
        }
        if (pre == UINT32_MAX || latch == UINT32_MAX) continue;

        /* Reject loops containing calls or switch tables. */
        bool ok_body = true;
        for (uint32_t i = 0u; i < hb->insts.len; ++i) {
            if (hb->insts.data[i].is_call || hb->insts.data[i].op == ops->op_switch_tbl) {
                ok_body = false;
                break;
            }
        }
        if (!ok_body) continue;

        uint32_t nv = mf->vregs.len;
        if (nv + 1u > def_cap) {
            uint32_t ncap = nv + 1u + 32u;
            def_cnt         = (uint32_t *)realloc(def_cnt, (size_t)ncap * sizeof(uint32_t));
            use_cnt         = (uint32_t *)realloc(use_cnt, (size_t)ncap * sizeof(uint32_t));
            def_blk         = (uint32_t *)realloc(def_blk, (size_t)ncap * sizeof(uint32_t));
            def_idx         = (uint32_t *)realloc(def_idx, (size_t)ncap * sizeof(uint32_t));
            def_in_loop_gen = (uint32_t *)realloc(def_in_loop_gen, (size_t)ncap * sizeof(uint32_t));
            if (!def_cnt || !use_cnt || !def_blk || !def_idx || !def_in_loop_gen) abort();
            memset(def_in_loop_gen, 0, (size_t)ncap * sizeof(uint32_t));
            def_cap       = ncap;
            cur_gen       = 0u;
            def_cnt_dirty = true;
        }
        if (def_cnt_dirty) {
            memset(def_cnt, 0, ((size_t)nv + 1u) * sizeof(uint32_t));
            memset(use_cnt, 0, ((size_t)nv + 1u) * sizeof(uint32_t));
            for (uint32_t v = 0u; v < nv; ++v) {
                def_blk[v] = UINT32_MAX;
                def_idx[v] = UINT32_MAX;
            }
            for (uint32_t b = 0u; b < nb; ++b) {
                const MBlock *blk = &mf->blocks.data[b];
                for (uint32_t i = 0u; i < blk->insts.len; ++i) {
                    const MInst *ins = &blk->insts.data[i];
                    if (ins->op == MI_NOP) continue;
                    if (ins->op == MI_PCOPY) {
                        const MPCopyBundle *pb = &mf->pcopies.data[ins->aux_id];
                        for (uint32_t e = 0u; e < pb->count; ++e) {
                            if (pb->entries[e].dst < nv) {
                                def_cnt[pb->entries[e].dst]++;
                                def_blk[pb->entries[e].dst] = b;
                                def_idx[pb->entries[e].dst] = UINT32_MAX;
                            }
                            if (!pb->entries[e].src_is_imm && pb->entries[e].src < nv) {
                                use_cnt[pb->entries[e].src]++;
                            }
                        }
                        continue;
                    }
                    for (uint32_t k = 0u; k < ins->op_count; ++k) {
                        if (ins->ops[k].kind != MOP_VREG || ins->ops[k].u.vreg >= nv) continue;
                        MVReg vr = ins->ops[k].u.vreg;
                        if (ins->ops[k].is_def) {
                            def_cnt[vr]++;
                            def_blk[vr] = b;
                            def_idx[vr] = i;
                        }
                        if (ins->ops[k].is_use) {
                            use_cnt[vr]++;
                        }
                    }
                }
            }
            def_cnt_dirty = false;
        }
        cur_gen++;
        if (cur_gen == 0u) {
            memset(def_in_loop_gen, 0, (size_t)def_cap * sizeof(uint32_t));
            cur_gen = 1u;
        }
        const uint32_t lp_blks[2] = { h, latch };
        for (uint32_t bi = 0u; bi < 2u; ++bi) {
            const MBlock *blk = &mf->blocks.data[lp_blks[bi]];
            for (uint32_t i = 0u; i < blk->insts.len; ++i) {
                const MInst *ins = &blk->insts.data[i];
                if (ins->op == MI_NOP) continue;
                if (ins->op == MI_PCOPY) {
                    const MPCopyBundle *pb = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t e = 0u; e < pb->count; ++e) {
                        if (pb->entries[e].dst < nv) def_in_loop_gen[pb->entries[e].dst] = cur_gen;
                    }
                    continue;
                }
                for (uint32_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_VREG && ins->ops[k].is_def &&
                        ins->ops[k].u.vreg < nv) {
                        def_in_loop_gen[ins->ops[k].u.vreg] = cur_gen;
                    }
                }
            }
        }
        /* Also mark preheader MI_PCOPY dsts: header block params that pass themselves
         * unchanged on the backedge are only written by pre's terminal MI_PCOPY. */
        {
            const MBlock *pblk = &mf->blocks.data[pre];
            for (uint32_t i = 0u; i < pblk->insts.len; ++i) {
                const MInst *ins = &pblk->insts.data[i];
                if (ins->op == MI_PCOPY) {
                    const MPCopyBundle *pb = &mf->pcopies.data[ins->aux_id];
                    for (uint32_t e = 0u; e < pb->count; ++e) {
                        if (pb->entries[e].dst < nv) def_in_loop_gen[pb->entries[e].dst] = cur_gen;
                    }
                }
            }
        }

        /* Find IV: initialized to 0 in Pre, updated by iv_next = ADDI iv, 1 in H, copied in Latch. */
        MVReg iv = MVREG_NONE, iv_next = MVREG_NONE;
        uint32_t iv_add_idx = UINT32_MAX;
        const MBlock *lb     = &mf->blocks.data[latch];
        const MBlock *pb_blk = &mf->blocks.data[pre];
        for (uint32_t i = 0u; i < hb->insts.len && iv == MVREG_NONE; ++i) {
            const MInst *ins = &hb->insts.data[i];
            if (ins->op != ops->op_addi || ins->op_count < 3u ||
                (ptr_w == 8u && ins->width != 8u)) continue;
            if (ins->ops[0].kind != MOP_VREG || ins->ops[1].kind != MOP_VREG ||
                ins->ops[2].kind != MOP_IMM || ins->ops[2].u.imm != 1) continue;
            MVReg cand_next = ins->ops[0].u.vreg;
            MVReg cand_iv   = ins->ops[1].u.vreg;
            if (cand_iv >= nv || cand_next >= nv ||
                def_cnt[cand_iv] != 2u || def_cnt[cand_next] != 1u) continue;

            bool latch_ok = false;
            for (uint32_t li = 0u; li < lb->insts.len; ++li) {
                const MInst *lins = &lb->insts.data[li];
                if (lins->op == MI_PCOPY) {
                    const MPCopyBundle *pc = &mf->pcopies.data[lins->aux_id];
                    for (uint32_t e = 0u; e < pc->count; ++e) {
                        if (pc->entries[e].dst == cand_iv && !pc->entries[e].src_is_imm &&
                            pc->entries[e].src == cand_next) {
                            latch_ok = true;
                        }
                    }
                }
            }
            if (!latch_ok) continue;

            bool pre_ok = false;
            for (uint32_t pi = 0u; pi < pb_blk->insts.len; ++pi) {
                const MInst *pins = &pb_blk->insts.data[pi];
                if (pins->op == MI_PCOPY) {
                    const MPCopyBundle *pc = &mf->pcopies.data[pins->aux_id];
                    for (uint32_t e = 0u; e < pc->count; ++e) {
                        if (pc->entries[e].dst == cand_iv) {
                            if ((pc->entries[e].src_is_imm && pc->entries[e].imm_bits == 0u) ||
                                (!pc->entries[e].src_is_imm &&
                                 lsr32_is_zero_vreg(mf, ops->op_li, pc->entries[e].src,
                                                    def_cnt, def_blk, def_idx))) {
                                pre_ok = true;
                            }
                        }
                    }
                }
            }
            if (!pre_ok) continue;
            iv = cand_iv;
            iv_next = cand_next;
            iv_add_idx = i;
        }

        if (iv == MVREG_NONE) continue;

        /* Collect derived address expressions in H to strength-reduce. */
        typedef struct {
            MVReg    base;
            MVReg    stride;      /* MVREG_NONE if constant step (1 << sh) */
            uint32_t sh;
            uint32_t add_idx;
            uint32_t shl_idx;     /* UINT32_MAX if none */
            uint32_t mul_idx;     /* UINT32_MAX if none */
            MVReg    addr_vreg;
            MVReg    p_vreg;
            MVReg    p_next_vreg;
            MVReg    stride_bytes_vreg;
        } LsrCand32;

        LsrCand32 cands[8];
        uint32_t ncands = 0u;

        for (uint32_t i = 0u; i < hb->insts.len && ncands < 8u; ++i) {
            const MInst *add = &hb->insts.data[i];
            if (add->op != ops->op_add || add->op_count < 3u ||
                (ptr_w == 8u && add->width != 8u)) continue;
            if (add->ops[0].kind != MOP_VREG || add->ops[1].kind != MOP_VREG ||
                add->ops[2].kind != MOP_VREG) continue;
            MVReg addr = add->ops[0].u.vreg;
            MVReg op1  = add->ops[1].u.vreg;
            MVReg op2  = add->ops[2].u.vreg;
            if (addr >= nv || def_cnt[addr] != 1u) continue;

            for (uint32_t side = 0u; side < 2u; ++side) {
                MVReg base = (side == 0u) ? op1 : op2;
                MVReg off  = lsr32_unwrap_copy_in_blk(hb, h, def_cnt, def_blk, def_idx,
                                                      nv, (side == 0u) ? op2 : op1, i);
                if (base >= nv || def_in_loop_gen[base] == cur_gen) continue;

                /* Direct ADD base, iv (sh = 0). */
                if (off == iv) {
                    cands[ncands++] = (LsrCand32){ base, MVREG_NONE, 0u, i, UINT32_MAX, UINT32_MAX,
                                                   addr, MVREG_NONE, MVREG_NONE, MVREG_NONE };
                    break;
                }
                if (off >= nv || def_cnt[off] != 1u || def_blk[off] != h || def_idx[off] >= i) continue;

                uint32_t off_idx = def_idx[off];
                const MInst *oi = &hb->insts.data[off_idx];
                if (oi->op == MI_NOP || oi->op_count == 0u ||
                    oi->ops[0].kind != MOP_VREG || !oi->ops[0].is_def || oi->ops[0].u.vreg != off) {
                    continue;
                }

                /* Pattern A: off = SLLI iv, sh (1..3). */
                if (oi->op == ops->op_slli && (ptr_w != 8u || oi->width == 8u) &&
                    oi->ops[1].kind == MOP_VREG &&
                    lsr32_unwrap_copy_in_blk(hb, h, def_cnt, def_blk, def_idx, nv,
                                             oi->ops[1].u.vreg, off_idx) == iv &&
                    oi->ops[2].kind == MOP_IMM && oi->ops[2].u.imm >= 1 && oi->ops[2].u.imm <= 3) {
                    cands[ncands++] = (LsrCand32){ base, MVREG_NONE, (uint32_t)oi->ops[2].u.imm,
                                                   i, off_idx, UINT32_MAX,
                                                   addr, MVREG_NONE, MVREG_NONE, MVREG_NONE };
                    break;
                }

                /* Pattern B: off = SLLI (MUL iv, stride), sh OR off = MUL iv, stride. */
                uint32_t sh = 0u, shl_idx = UINT32_MAX, mul_idx = UINT32_MAX;
                MVReg mul_v = off;
                if (oi->op == ops->op_slli && (ptr_w != 8u || oi->width == 8u) &&
                    oi->ops[1].kind == MOP_VREG &&
                    oi->ops[2].kind == MOP_IMM && oi->ops[2].u.imm >= 1 && oi->ops[2].u.imm <= 3) {
                    sh = (uint32_t)oi->ops[2].u.imm;
                    shl_idx = off_idx;
                    mul_v = lsr32_unwrap_copy_in_blk(hb, h, def_cnt, def_blk, def_idx, nv,
                                                     oi->ops[1].u.vreg, off_idx);
                }
                if (mul_v < nv && def_cnt[mul_v] == 1u && def_blk[mul_v] == h) {
                    uint32_t mul_lim = (shl_idx != UINT32_MAX) ? shl_idx : i;
                    uint32_t k = def_idx[mul_v];
                    if (k < mul_lim) {
                        const MInst *mi = &hb->insts.data[k];
                        if (mi->op == ops->op_mul && (ptr_w != 8u || mi->width == 8u) &&
                            mi->op_count >= 3u &&
                            mi->ops[0].kind == MOP_VREG && mi->ops[0].u.vreg == mul_v &&
                            mi->ops[1].kind == MOP_VREG && mi->ops[2].kind == MOP_VREG) {
                            MVReg m1 = lsr32_unwrap_copy_in_blk(hb, h, def_cnt, def_blk, def_idx,
                                                                nv, mi->ops[1].u.vreg, k);
                            MVReg m2 = lsr32_unwrap_copy_in_blk(hb, h, def_cnt, def_blk, def_idx,
                                                                nv, mi->ops[2].u.vreg, k);
                            if (m1 == iv && m2 < nv && def_in_loop_gen[m2] != cur_gen) {
                                mul_idx = k;
                                cands[ncands++] = (LsrCand32){ base, m2, sh, i, shl_idx, mul_idx,
                                                               addr, MVREG_NONE, MVREG_NONE, MVREG_NONE };
                            } else if (m2 == iv && m1 < nv && def_in_loop_gen[m1] != cur_gen) {
                                mul_idx = k;
                                cands[ncands++] = (LsrCand32){ base, m1, sh, i, shl_idx, mul_idx,
                                                               addr, MVREG_NONE, MVREG_NONE, MVREG_NONE };
                            }
                        }
                    }
                    if (mul_idx != UINT32_MAX) break;
                }
            }
        }

        if (ncands == 0u) continue;

        /* Apply pointer IV promotion for every candidate. */
        MPCopyEntry pre_extras[8];
        MPCopyEntry latch_extras[8];
        for (uint32_t ci = 0u; ci < ncands; ++ci) {
            LsrCand32 *lc = &cands[ci];
            lc->p_vreg      = mfunc_new_vreg(mf, MREG_CLASS_GP, ptr_w);
            lc->p_next_vreg = mfunc_new_vreg(mf, MREG_CLASS_GP, ptr_w);
            uint32_t loc = hb->insts.data[lc->add_idx].loc_idx;

            if (lc->stride != MVREG_NONE) {
                if (lc->sh > 0u) {
                    lc->stride_bytes_vreg = mfunc_new_vreg(mf, MREG_CLASS_GP, ptr_w);
                    if (lc->stride < nv) use_cnt[lc->stride]++;
                    lsr32_insert_before_tail(ops, &mf->blocks.data[pre],
                        minst_make_3(ops->op_slli, ptr_w, loc,
                            mop_vreg_def(lc->stride_bytes_vreg),
                            mop_vreg_use(lc->stride), mop_imm((int64_t)lc->sh)), true);
                } else {
                    lc->stride_bytes_vreg = lc->stride;
                }
            }

            /* Replace uses of addr_vreg directly in H only if NOT used outside H (including Latch!)
             * and not read by any MI_PCOPY, defuse operand, or instruction before add_idx. */
            bool can_rewrite_direct = !lsr32_vreg_used_outside(mf, lc->addr_vreg, h, UINT32_MAX,
                                                               use_cnt, nv);
            for (uint32_t k = 0u; k < hb->insts.len && can_rewrite_direct; ++k) {
                if (k == lc->add_idx) continue;
                const MInst *ui = &hb->insts.data[k];
                if (ui->op == MI_NOP) continue;
                if (ui->op == MI_PCOPY) {
                    const MPCopyBundle *pb = &mf->pcopies.data[ui->aux_id];
                    for (uint32_t e = 0u; e < pb->count; ++e) {
                        if (!pb->entries[e].src_is_imm && pb->entries[e].src == lc->addr_vreg) {
                            can_rewrite_direct = false;
                            break;
                        }
                    }
                    continue;
                }
                for (uint32_t opi = 0u; opi < ui->op_count; ++opi) {
                    if (ui->ops[opi].kind == MOP_VREG && ui->ops[opi].u.vreg == lc->addr_vreg &&
                        (k < lc->add_idx || ui->ops[opi].is_def)) {
                        can_rewrite_direct = false;
                        break;
                    }
                }
            }
            lsr32_inst_adjust_uses(mf, &hb->insts.data[lc->add_idx], use_cnt, nv, -1);
            if (can_rewrite_direct) {
                for (uint32_t k = lc->add_idx + 1u; k < hb->insts.len; ++k) {
                    MInst *ui = &hb->insts.data[k];
                    if (ui->op == MI_NOP) continue;
                    for (uint32_t opi = 0u; opi < ui->op_count; ++opi) {
                        if (ui->ops[opi].kind == MOP_VREG && ui->ops[opi].is_use &&
                            !ui->ops[opi].is_def && ui->ops[opi].u.vreg == lc->addr_vreg) {
                            ui->ops[opi].u.vreg = lc->p_vreg;
                            if (lc->addr_vreg < nv) use_cnt[lc->addr_vreg]--;
                        }
                    }
                }
                hb->insts.data[lc->add_idx].op = MI_NOP;
            } else {
                hb->insts.data[lc->add_idx] = minst_make_2(MI_COPY, ptr_w, loc,
                    mop_vreg_def(lc->addr_vreg), mop_vreg_use(lc->p_vreg));
            }

            /* Emit pointer step before loop branch in H. */
            if (lc->stride != MVREG_NONE) {
                if (lc->stride_bytes_vreg < nv) use_cnt[lc->stride_bytes_vreg]++;
                lsr32_insert_before_tail(ops, hb, minst_make_3(ops->op_add, ptr_w, loc,
                    mop_vreg_def(lc->p_next_vreg), mop_vreg_use(lc->p_vreg),
                    mop_vreg_use(lc->stride_bytes_vreg)), false);
            } else {
                lsr32_insert_before_tail(ops, hb, minst_make_3(ops->op_addi, ptr_w, loc,
                    mop_vreg_def(lc->p_next_vreg), mop_vreg_use(lc->p_vreg),
                    mop_imm((int64_t)(1u << lc->sh))), false);
            }

            pre_extras[ci] = (MPCopyEntry){
                .dst = lc->p_vreg, .src_is_imm = false, .src = lc->base,
                .imm_bits = 0u, .rclass = MREG_CLASS_GP, .byte_size = ptr_w
            };
            latch_extras[ci] = (MPCopyEntry){
                .dst = lc->p_vreg, .src_is_imm = false, .src = lc->p_next_vreg,
                .imm_bits = 0u, .rclass = MREG_CLASS_GP, .byte_size = ptr_w
            };
        }

        /* Clean up now-dead SLLI / MUL instructions in H (must not be read by Latch!). */
        for (uint32_t ci = 0u; ci < ncands; ++ci) {
            if (cands[ci].shl_idx != UINT32_MAX && hb->insts.data[cands[ci].shl_idx].op != MI_NOP) {
                MVReg sv = hb->insts.data[cands[ci].shl_idx].ops[0].u.vreg;
                if (sv < nv && use_cnt[sv] == 0u) {
                    lsr32_inst_adjust_uses(mf, &hb->insts.data[cands[ci].shl_idx], use_cnt, nv, -1);
                    hb->insts.data[cands[ci].shl_idx].op = MI_NOP;
                }
            }
            if (cands[ci].mul_idx != UINT32_MAX && hb->insts.data[cands[ci].mul_idx].op != MI_NOP) {
                MVReg mv = hb->insts.data[cands[ci].mul_idx].ops[0].u.vreg;
                if (mv < nv && use_cnt[mv] == 0u) {
                    lsr32_inst_adjust_uses(mf, &hb->insts.data[cands[ci].mul_idx], use_cnt, nv, -1);
                    hb->insts.data[cands[ci].mul_idx].op = MI_NOP;
                }
            }
        }

        /* Case 3: End-pointer IV elimination if iv/iv_next are only used for loop termination! */
        MVReg elim_iv = MVREG_NONE;
        if (hb->insts.len >= 2u) {
            MInst *bcc = &hb->insts.data[hb->insts.len - 2u];
            MInst *jmp = &hb->insts.data[hb->insts.len - 1u];
            uint8_t lhs_op  = ops->bcc_lhs_op;
            uint8_t rhs_op  = ops->bcc_rhs_op;
            uint8_t cond_op = ops->bcc_cond_op;
            bool sep_cmp = (hb->insts.len >= 3u &&
                            ((ops->op_cmp  != MI_NOP && hb->insts.data[hb->insts.len - 3u].op == ops->op_cmp) ||
                             (ops->op_cmpl != MI_NOP && hb->insts.data[hb->insts.len - 3u].op == ops->op_cmpl)));
            MInst *cmp_ins = sep_cmp ? &hb->insts.data[hb->insts.len - 3u] : bcc;
            uint32_t cmp_idx = sep_cmp ? (hb->insts.len - 3u) : (hb->insts.len - 2u);
            uint8_t cmp_lhs = sep_cmp ? 0u : lhs_op;
            uint8_t cmp_rhs = sep_cmp ? 1u : rhs_op;
            uint8_t bcc_tgt_op = sep_cmp ? 1u : 3u;
            uint8_t min_bcc_ops = sep_cmp ? 2u : 4u;
            if (bcc->op == ops->op_bcc && jmp->op == ops->op_j &&
                bcc->op_count >= min_bcc_ops && cmp_ins->op_count > cmp_rhs &&
                cmp_ins->ops[cmp_lhs].kind == MOP_VREG &&
                cmp_ins->ops[cmp_rhs].kind == MOP_VREG && cmp_ins->ops[cmp_lhs].u.vreg == iv_next) {
                MCond cc    = bcc->ops[cond_op].u.cond;
                MVReg limit = cmp_ins->ops[cmp_rhs].u.vreg;
                bool ge_exit = ((cc == MCOND_GE || cc == MCOND_CS) && jmp->ops[0].u.block_id == latch);
                bool lt_cont = ((cc == MCOND_LT || cc == MCOND_CC) && bcc->ops[bcc_tgt_op].u.block_id == latch);
                if ((ge_exit || lt_cont) && limit < init_vregs && limit < nv &&
                    def_in_loop_gen[limit] != cur_gen && vreg_u16_bounded && vreg_u16_bounded[limit] &&
                    !lsr32_vreg_in_block_uses(mf, h, iv, iv_add_idx, MVREG_NONE) &&
                    !lsr32_vreg_used_outside(mf, iv, h, UINT32_MAX, use_cnt, nv) &&
                    !lsr32_vreg_in_block_uses(mf, h, iv_next, cmp_idx, MVREG_NONE) &&
                    !lsr32_vreg_used_outside(mf, iv_next, h, latch, use_cnt, nv) &&
                    !lsr32_vreg_in_block_uses(mf, latch, iv_next, UINT32_MAX, iv) &&
                    lsr32_guard_proves_nonzero(mf, ops, pre, limit, def_cnt, def_blk, def_idx)) {
                    for (uint32_t ci = 0u; ci < ncands; ++ci) {
                        if (cands[ci].stride == MVREG_NONE) {
                            MVReg lim_bytes = limit;
                            if (cands[ci].sh > 0u) {
                                MVReg reused = MVREG_NONE;
                                for (uint32_t cj = 0u; cj < ncands; ++cj) {
                                    if (cands[cj].stride == limit && cands[cj].sh == cands[ci].sh &&
                                        cands[cj].stride_bytes_vreg != MVREG_NONE) {
                                        reused = cands[cj].stride_bytes_vreg;
                                        break;
                                    }
                                }
                                if (reused != MVREG_NONE) {
                                    lim_bytes = reused;
                                } else {
                                    lim_bytes = mfunc_new_vreg(mf, MREG_CLASS_GP, ptr_w);
                                    lsr32_insert_before_tail(ops, &mf->blocks.data[pre],
                                        minst_make_3(ops->op_slli, ptr_w, bcc->loc_idx,
                                            mop_vreg_def(lim_bytes), mop_vreg_use(limit),
                                            mop_imm((int64_t)cands[ci].sh)), true);
                                }
                            }
                            MVReg end_p = mfunc_new_vreg(mf, MREG_CLASS_GP, ptr_w);
                            lsr32_insert_before_tail(ops, &mf->blocks.data[pre],
                                minst_make_3(ops->op_add, ptr_w, bcc->loc_idx,
                                    mop_vreg_def(end_p), mop_vreg_use(cands[ci].base),
                                    mop_vreg_use(lim_bytes)), true);
                            bcc->ops[cond_op].u.cond = ge_exit ? MCOND_EQ : MCOND_NE;
                            cmp_ins->width = ptr_w;
                            cmp_ins->ops[cmp_lhs] = mop_vreg_use(cands[ci].p_next_vreg);
                            cmp_ins->ops[cmp_rhs] = mop_vreg_use(end_p);
                            hb->insts.data[iv_add_idx].op = MI_NOP;
                            elim_iv = iv;
                            break;
                        }
                    }
                }
            }
        }

        lsr32_append_pcopy(mf, ops, &mf->blocks.data[pre], pre_extras, ncands, elim_iv);
        lsr32_append_pcopy(mf, ops, &mf->blocks.data[latch], latch_extras, ncands, elim_iv);
        def_cnt_dirty = true;
    }
    free(def_cnt);
    free(use_cnt);
    free(def_blk);
    free(def_idx);
    free(def_in_loop_gen);
}

/* =========================================================================
 * Shared Integer Value-Extension & Signed-Load Analysis
 * ========================================================================= */

static uint8_t vprop_close(uint8_t p) {
    if ((p & PIR_VPROP_ZEXT8) != 0u) {
        p |= (uint8_t)(PIR_VPROP_ZEXT16 | PIR_VPROP_ZEXT32 | PIR_VPROP_SEXT16 |
                       PIR_VPROP_SEXT32 | PIR_VPROP_U16_BOUNDED);
    }
    if ((p & PIR_VPROP_ZEXT16) != 0u) {
        p |= (uint8_t)(PIR_VPROP_ZEXT32 | PIR_VPROP_SEXT32 | PIR_VPROP_U16_BOUNDED);
    }
    if ((p & PIR_VPROP_SEXT8) != 0u) {
        p |= (uint8_t)(PIR_VPROP_SEXT16 | PIR_VPROP_SEXT32);
    }
    if ((p & PIR_VPROP_SEXT16) != 0u) {
        p |= (uint8_t)PIR_VPROP_SEXT32;
    }
    return p;
}

static uint8_t vprop_from_imm(uint64_t u) {
    uint8_t p = 0u;
    int64_t s = (int64_t)u;
    if (u <= 0xFFu)        p |= (uint8_t)PIR_VPROP_ZEXT8;
    if (u <= 0xFFFFu)      p |= (uint8_t)PIR_VPROP_ZEXT16;
    if (u <= 0xFFFFFFFFu)  p |= (uint8_t)PIR_VPROP_ZEXT32;
    if (s >= -128 && s <= 127)              p |= (uint8_t)PIR_VPROP_SEXT8;
    if (s >= -32768 && s <= 32767)          p |= (uint8_t)PIR_VPROP_SEXT16;
    if (s >= -2147483648LL && s <= 2147483647LL) p |= (uint8_t)PIR_VPROP_SEXT32;
    return vprop_close(p);
}

static uint8_t vprop_for_width(uint8_t w, bool is_signed) {
    if (w == 1u) return vprop_close((uint8_t)(is_signed ? PIR_VPROP_SEXT8  : PIR_VPROP_ZEXT8));
    if (w == 2u) return vprop_close((uint8_t)(is_signed ? PIR_VPROP_SEXT16 : PIR_VPROP_ZEXT16));
    if (w == 4u) return vprop_close((uint8_t)(is_signed ? PIR_VPROP_SEXT32 : PIR_VPROP_ZEXT32));
    return 0u;
}

static uint8_t vprop_of_operand(const PirOperand *op, const uint8_t *props, uint32_t nv) {
    if (op->kind == PIR_OPER_IMM_INT) {
        uint64_t u = pir_isel_eval_imm_u64(op);
        return vprop_from_imm(u);
    }
    if (op->kind == PIR_OPER_VAL && op->u.val < nv) {
        return props[op->u.val];
    }
    return 0u;
}

static void vprop_merge_bt(const PirFunction *fn, const PirBranchTarget *bt,
                           const uint8_t *props, uint32_t nv,
                           uint8_t *bp_acc, uint8_t *bp_seen) {
    if (bt->target >= fn->blocks.len) return;
    const PirBlock *tb = &fn->blocks.data[bt->target];
    uint32_t n = (bt->arg_count < tb->params.len) ? bt->arg_count : tb->params.len;
    for (uint32_t k = 0u; k < n; ++k) {
        PirValueId pv = tb->params.data[k];
        if (pv >= nv) continue;
        uint8_t ap = vprop_of_operand(&bt->args[k], props, nv);
        if (!bp_seen[pv]) {
            bp_acc[pv] = ap;
            bp_seen[pv] = 1u;
        } else {
            bp_acc[pv] &= ap;
        }
    }
}

static uint8_t vprop_of_bitwise_op(const PirOperand *op, uint8_t w,
                                   const uint8_t *props, uint32_t nv) {
    if (op->kind == PIR_OPER_IMM_INT) {
        uint64_t u = pir_isel_eval_imm_u64(op);
        if (w < 8u) {
            uint64_t wmask = (w == 1u) ? UINT64_C(0xFF)
                           : (w == 2u) ? UINT64_C(0xFFFF)
                                       : UINT64_C(0xFFFFFFFF);
            /* Backends may zero-extend (s390x) or sign-extend subword bitwise
             * immediates; refuse to claim extension properties when bits above
             * the subword width are set (e.g. negative imms like -2 on i8). */
            if ((u & ~wmask) != 0u) return 0u;
        }
        return vprop_from_imm(u);
    }
    return vprop_of_operand(op, props, nv);
}

static uint8_t vprop_eval_inst(const PirInst *ins, PirInstId iid,
                               const uint8_t *props, uint32_t nv,
                               const uint8_t *load_signed_ext, uint32_t insts_len,
                               bool native_32bit_sext) {
    if (ins->ty.kind != PIR_TYPE_SCALAR || pir_isel_is_fp_type(ins->ty)) return 0u;
    uint8_t w = isel_scalar_bytes(ins->ty, 8u);
    uint8_t p = 0u;
    switch ((unsigned)ins->op) {
        case PIR_OP_CONST:
            if (ins->operand_count >= 1u && ins->operands[0].kind == PIR_OPER_IMM_INT) {
                p = vprop_from_imm(pir_isel_eval_imm_u64(&ins->operands[0]));
            }
            break;
        case PIR_OP_COPY:
            if (ins->operand_count >= 1u) {
                p = vprop_of_operand(&ins->operands[0], props, nv);
            }
            break;
        case PIR_OP_LOAD:
            if (w == 1u || w == 2u || w == 4u) {
                bool sgn = (load_signed_ext && iid < insts_len && load_signed_ext[iid] != 0u);
                p = vprop_for_width(w, sgn);
            }
            break;
        case PIR_OP_ZEXT:
            if (ins->operand_count >= 1u && ins->operands[0].type.kind == PIR_TYPE_SCALAR) {
                uint8_t sw = isel_scalar_bytes(ins->operands[0].type, 8u);
                p = vprop_for_width(sw, false);
                uint8_t op0 = vprop_of_operand(&ins->operands[0], props, nv);
                if (sw >= 2u && (op0 & PIR_VPROP_ZEXT8) != 0u) p |= vprop_for_width(1u, false);
                if (sw >= 4u && (op0 & PIR_VPROP_ZEXT16) != 0u) p |= vprop_for_width(2u, false);
            }
            break;
        case PIR_OP_SEXT:
            if (ins->operand_count >= 1u && ins->operands[0].type.kind == PIR_TYPE_SCALAR) {
                uint8_t sw = isel_scalar_bytes(ins->operands[0].type, 8u);
                p = vprop_for_width(sw, true);
                uint8_t op0 = vprop_of_operand(&ins->operands[0], props, nv);
                if (sw >= 2u && (op0 & PIR_VPROP_ZEXT8) != 0u)  p |= vprop_for_width(1u, false);
                if (sw >= 2u && (op0 & PIR_VPROP_SEXT8) != 0u)  p |= vprop_for_width(1u, true);
                if (sw >= 4u && (op0 & PIR_VPROP_ZEXT16) != 0u) p |= vprop_for_width(2u, false);
                if (sw >= 4u && (op0 & PIR_VPROP_SEXT16) != 0u) p |= vprop_for_width(2u, true);
            }
            break;
        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U:
        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE:
        case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE:
            p = vprop_for_width(1u, false);
            break;
        case PIR_OP_AND:
            if (ins->operand_count >= 2u) {
                uint8_t p0 = vprop_of_bitwise_op(&ins->operands[0], w, props, nv);
                uint8_t p1 = vprop_of_bitwise_op(&ins->operands[1], w, props, nv);
                uint8_t zbits = (uint8_t)((p0 | p1) & (PIR_VPROP_ZEXT8 | PIR_VPROP_ZEXT16 | PIR_VPROP_ZEXT32));
                uint8_t sbits = (uint8_t)((p0 & p1) & (PIR_VPROP_SEXT8 | PIR_VPROP_SEXT16 | PIR_VPROP_SEXT32));
                p = vprop_close((uint8_t)(zbits | sbits));
            }
            break;
        case PIR_OP_OR:
        case PIR_OP_XOR:
            if (ins->operand_count >= 2u) {
                uint8_t p0 = vprop_of_bitwise_op(&ins->operands[0], w, props, nv);
                uint8_t p1 = vprop_of_bitwise_op(&ins->operands[1], w, props, nv);
                p = vprop_close((uint8_t)(p0 & p1));
            }
            break;
        case PIR_OP_SHR:
            if (ins->operand_count >= 2u) {
                uint8_t p0 = vprop_of_operand(&ins->operands[0], props, nv);
                if (native_32bit_sext && w == 4u) {
                    p = (uint8_t)PIR_VPROP_SEXT32;
                    if (ins->operands[1].kind == PIR_OPER_IMM_INT) {
                        uint32_t sh = (uint32_t)(pir_isel_eval_imm_u64(&ins->operands[1]) & 31u);
                        if (sh > 0u) {
                            uint32_t rem = 32u - sh;
                            p |= (uint8_t)PIR_VPROP_ZEXT32;
                            if (rem <= 8u)       p |= (uint8_t)PIR_VPROP_ZEXT8;
                            else if (rem <= 16u) p |= (uint8_t)PIR_VPROP_ZEXT16;
                        }
                    }
                    p |= (uint8_t)(p0 & (PIR_VPROP_ZEXT8 | PIR_VPROP_ZEXT16));
                } else {
                    if (ins->operands[1].kind == PIR_OPER_IMM_INT) {
                        uint64_t sh = pir_isel_eval_imm_u64(&ins->operands[1]);
                        uint32_t bits = (uint32_t)w * 8u;
                        if (sh < bits) {
                            uint32_t rem = bits - (uint32_t)sh;
                            if (rem <= 8u)       p |= (uint8_t)PIR_VPROP_ZEXT8;
                            else if (rem <= 16u) p |= (uint8_t)PIR_VPROP_ZEXT16;
                            else if (rem <= 32u) p |= (uint8_t)PIR_VPROP_ZEXT32;
                        }
                    }
                    p |= (uint8_t)(p0 & (PIR_VPROP_ZEXT8 | PIR_VPROP_ZEXT16 | PIR_VPROP_ZEXT32));
                }
                p = vprop_close(p);
            }
            break;
        case PIR_OP_SAR:
            if (ins->operand_count >= 1u) {
                uint8_t p0 = vprop_of_operand(&ins->operands[0], props, nv);
                p = (uint8_t)(p0 & (PIR_VPROP_SEXT8 | PIR_VPROP_SEXT16 | PIR_VPROP_SEXT32));
                if (w <= 4u) p |= vprop_for_width(w, true);
                p = vprop_close(p);
            }
            break;
        case PIR_OP_SELECT:
            if (ins->operand_count >= 3u) {
                uint8_t p1 = vprop_of_operand(&ins->operands[1], props, nv);
                uint8_t p2 = vprop_of_operand(&ins->operands[2], props, nv);
                p = vprop_close((uint8_t)(p1 & p2));
            }
            break;
        case PIR_OP_ADD:
        case PIR_OP_SUB:
        case PIR_OP_MUL:
        case PIR_OP_SHL:
        case PIR_OP_NEG:
            if (native_32bit_sext && w == 4u) {
                p = (uint8_t)PIR_VPROP_SEXT32;
            }
            break;
        default:
            break;
    }
    return p;
}

static void pir_isel_analyze_int_props(const PirFunction *fn,
                                uint8_t *props, uint32_t props_len,
                                uint8_t *load_signed_ext, uint32_t insts_len,
                                bool native_32bit_sext) {
    if (!fn || !props || props_len == 0u) return;
    uint32_t nv = (fn->values.len < props_len) ? fn->values.len : props_len;
    uint32_t ni = fn->insts.len;
    memset(props, 0, props_len);

    /* 1. Optional signed-load analysis: mark subword loads whose only uses are PIR_OP_SEXT. */
    if (load_signed_ext && insts_len >= ni) {
        memset(load_signed_ext, 0, insts_len);
        uint8_t *only_sext = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        uint8_t *has_sext  = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
        if (!only_sext || !has_sext) abort();
        for (uint32_t v = 0u; v < nv; ++v) only_sext[v] = 1u;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const PirInst *ins = &fn->insts.data[blk->insts.data[j]];
                for (uint32_t k = 0u; k < ins->operand_count; ++k) {
                    if (ins->operands[k].kind != PIR_OPER_VAL) continue;
                    PirValueId ov = ins->operands[k].u.val;
                    if (ov >= nv) continue;
                    if (ins->op == PIR_OP_SEXT && k == 0u && ins->ty.kind == PIR_TYPE_SCALAR) {
                        has_sext[ov] = 1u;
                    } else {
                        only_sext[ov] = 0u;
                    }
                }
                uint32_t nt = (ins->op == PIR_OP_BR) ? 2u
                            : (ins->op == PIR_OP_JMP || ins->op == PIR_OP_SWITCH) ? 1u : 0u;
                for (uint32_t t = 0u; t < nt; ++t) {
                    for (uint32_t k = 0u; k < ins->targets[t].arg_count; ++k) {
                        if (ins->targets[t].args[k].kind == PIR_OPER_VAL &&
                            ins->targets[t].args[k].u.val < nv) {
                            only_sext[ins->targets[t].args[k].u.val] = 0u;
                        }
                    }
                }
                for (uint32_t c = 0u; c < ins->switch_case_count; ++c) {
                    const PirBranchTarget *bt = &ins->switch_cases[c].target;
                    for (uint32_t k = 0u; k < bt->arg_count; ++k) {
                        if (bt->args[k].kind == PIR_OPER_VAL && bt->args[k].u.val < nv) {
                            only_sext[bt->args[k].u.val] = 0u;
                        }
                    }
                }
            }
        }
        for (uint32_t i = 0u; i < ni; ++i) {
            const PirInst *ins = &fn->insts.data[i];
            if (ins->op == PIR_OP_LOAD && ins->results[0] != PIR_INVALID_ID &&
                ins->results[0] < nv && ins->ty.kind == PIR_TYPE_SCALAR &&
                !pir_isel_is_fp_type(ins->ty)) {
                uint8_t w = isel_scalar_bytes(ins->ty, 8u);
                if ((w == 1u || w == 2u || w == 4u) &&
                    has_sext[ins->results[0]] && only_sext[ins->results[0]]) {
                    load_signed_ext[i] = 1u;
                }
            }
        }
        free(only_sext);
        free(has_sext);
    }

    /* 2. Seed function parameters (entry block params with SIGNEXT / ZEROEXT ABI attrs). */
    uint8_t *is_block_param = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t *bp_acc         = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    uint8_t *bp_seen        = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    if (!is_block_param || !bp_acc || !bp_seen) abort();

    if (fn->blocks.len > 0u) {
        for (uint32_t k = 0u; k < fn->param_count; ++k) {
            PirValueId pv = fn->params[k].val_id;
            if (pv >= nv) continue;
            PirType pty = fn->params[k].type;
            if (pty.kind == PIR_TYPE_SCALAR && !pir_isel_is_fp_type(pty)) {
                uint8_t w = isel_scalar_bytes(pty, 8u);
                if ((fn->params[k].attrs & PIR_PATTR_ZEROEXT) != 0u) {
                    props[pv] = vprop_for_width(w, false);
                } else if ((fn->params[k].attrs & PIR_PATTR_SIGNEXT) != 0u) {
                    props[pv] = vprop_for_width(w, true);
                }
            }
        }
        for (uint32_t b = 1u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t k = 0u; k < blk->params.len; ++k) {
                PirValueId pv = blk->params.data[k];
                if (pv < nv && fn->values.data[pv].type.kind == PIR_TYPE_SCALAR &&
                    !pir_isel_is_fp_type(fn->values.data[pv].type)) {
                    is_block_param[pv] = 1u;
                    /* Optimistic seed (top of lattice) refined monotonically by edge intersection. */
                    props[pv] = 0x7Fu;
                }
            }
        }
    }

    /* 3. Fixed-point forward propagation with scaled iteration cap & conservative fallback. */
    uint32_t max_iters = fn->blocks.len + 16u;
    if (max_iters < 32u)  max_iters = 32u;
    if (max_iters > 512u) max_iters = 512u;
    bool converged = false;

    for (uint32_t iter = 0u; iter < max_iters; ++iter) {
        bool changed = false;
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->results[0] == PIR_INVALID_ID || ins->results[0] >= nv) continue;
                PirValueId rv = ins->results[0];
                uint8_t p = vprop_eval_inst(ins, iid, props, nv,
                                            load_signed_ext, insts_len, native_32bit_sext);
                if (props[rv] != p) {
                    props[rv] = p;
                    changed = true;
                }
            }
        }
        memset(bp_acc, 0, nv);
        memset(bp_seen, 0, nv);
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            if (blk->insts.len == 0u) continue;
            const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
            uint32_t nt = (term->op == PIR_OP_BR) ? 2u
                        : (term->op == PIR_OP_JMP || term->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                vprop_merge_bt(fn, &term->targets[t], props, nv, bp_acc, bp_seen);
            }
            for (uint32_t c = 0u; c < term->switch_case_count; ++c) {
                vprop_merge_bt(fn, &term->switch_cases[c].target, props, nv, bp_acc, bp_seen);
            }
        }
        for (uint32_t v = 0u; v < nv; ++v) {
            if (!is_block_param[v]) continue;
            uint8_t np = bp_seen[v] ? vprop_close(bp_acc[v]) : 0u;
            if (props[v] != np) {
                props[v] = np;
                changed = true;
            }
        }
        if (!changed) {
            converged = true;
            break;
        }
    }

    if (!converged) {
        /* Optimistic fixed point did not converge: fall back soundly from bottom (0u)
         * on all non-entry-parameter values and re-propagate instructions once. */
        memset(props, 0, nv);
        if (fn->blocks.len > 0u) {
            for (uint32_t k = 0u; k < fn->param_count; ++k) {
                PirValueId pv = fn->params[k].val_id;
                if (pv >= nv) continue;
                PirType pty = fn->params[k].type;
                if (pty.kind == PIR_TYPE_SCALAR && !pir_isel_is_fp_type(pty)) {
                    uint8_t w = isel_scalar_bytes(pty, 8u);
                    if ((fn->params[k].attrs & PIR_PATTR_ZEROEXT) != 0u) {
                        props[pv] = vprop_for_width(w, false);
                    } else if ((fn->params[k].attrs & PIR_PATTR_SIGNEXT) != 0u) {
                        props[pv] = vprop_for_width(w, true);
                    }
                }
            }
        }
        for (uint32_t b = 0u; b < fn->blocks.len; ++b) {
            const PirBlock *blk = &fn->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                PirInstId iid = blk->insts.data[j];
                const PirInst *ins = &fn->insts.data[iid];
                if (ins->results[0] == PIR_INVALID_ID || ins->results[0] >= nv) continue;
                props[ins->results[0]] = vprop_eval_inst(ins, iid, props, nv,
                                                         load_signed_ext, insts_len, native_32bit_sext);
            }
        }
    }

    free(is_block_param);
    free(bp_acc);
    free(bp_seen);
}

static bool ia_eval_const_u64(const PirFunction *fn, const PirValueId *alias, uint32_t nv,
                              const PirOperand *op, uint64_t *out) {
    if (op->kind == PIR_OPER_IMM_INT) {
        *out = pir_isel_eval_imm_u64(op);
        return true;
    }
    if (op->kind == PIR_OPER_VAL && op->u.val < nv) {
        PirValueId v = isel_canon_val(alias, nv, op->u.val);
        PirInstId di = fn->values.data[v].def_inst;
        if (di != PIR_INVALID_ID && fn->insts.data[di].op == PIR_OP_CONST &&
            fn->insts.data[di].operand_count >= 1u &&
            fn->insts.data[di].operands[0].kind == PIR_OPER_IMM_INT) {
            *out = pir_isel_eval_imm_u64(&fn->insts.data[di].operands[0]);
            return true;
        }
    }
    return false;
}

void pir_isel_int_analysis_run(const PirFunction *fn, bool native_32bit_sext,
                               PirIselIntAnalysis *out) {
    memset(out, 0, sizeof(*out));
    if (!fn) return;
    uint32_t nv = fn->values.len;
    uint32_t ni = fn->insts.len;
    uint32_t nb = fn->blocks.len;
    out->nv = nv;
    out->ni = ni;
    out->val_alias       = (PirValueId *)malloc(((size_t)nv + 1u) * sizeof(PirValueId));
    out->inst_fused      = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    out->load_signed_ext = (uint8_t *)calloc((size_t)ni + 1u, sizeof(uint8_t));
    out->props           = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    out->demanded        = (uint32_t *)calloc((size_t)nv + 1u, sizeof(uint32_t));
    if (!out->val_alias || !out->inst_fused || !out->load_signed_ext ||
        !out->props || !out->demanded) {
        abort();
    }
    for (uint32_t v = 0u; v < nv; ++v) out->val_alias[v] = v;

    /* Step 1: Initial signed-load + integer extension property analysis. */
    pir_isel_analyze_int_props(fn, out->props, nv, out->load_signed_ext, ni, native_32bit_sext);

    uint32_t *pred_cnt  = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *sole_pred = (uint32_t *)malloc(((size_t)nb + 1u) * sizeof(uint32_t));
    uint32_t *pred_off  = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *pred_end  = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint8_t  *iv_proved = (uint8_t *)calloc((size_t)nv + 1u, sizeof(uint8_t));
    if (!pred_cnt || !sole_pred || !pred_off || !pred_end || !iv_proved) abort();

    for (uint32_t b = 0u; b < nb; ++b) sole_pred[b] = UINT32_MAX;
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        uint32_t nt = (term->op == PIR_OP_BR) ? 2u
                    : (term->op == PIR_OP_JMP || term->op == PIR_OP_SWITCH) ? 1u : 0u;
        for (uint32_t t = 0u; t < nt; ++t) {
            uint32_t tb = term->targets[t].target;
            if (tb < nb) { pred_cnt[tb]++; sole_pred[tb] = b; }
        }
        for (uint32_t k = 0u; k < term->switch_case_count; ++k) {
            uint32_t tb = term->switch_cases[k].target.target;
            if (tb < nb) { pred_cnt[tb]++; sole_pred[tb] = b; }
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        pred_off[b + 1u] = pred_off[b] + pred_cnt[b];
        pred_end[b]      = pred_off[b];
    }
    uint32_t total_edges = pred_off[nb];
    uint32_t *pred_blks  = total_edges ? (uint32_t *)malloc((size_t)total_edges * sizeof(uint32_t)) : NULL;
    if (total_edges && !pred_blks) abort();
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        uint32_t nt = (term->op == PIR_OP_BR) ? 2u
                    : (term->op == PIR_OP_JMP || term->op == PIR_OP_SWITCH) ? 1u : 0u;
        for (uint32_t t = 0u; t < nt; ++t) {
            uint32_t tb = term->targets[t].target;
            if (tb < nb && (pred_end[tb] == pred_off[tb] || pred_blks[pred_end[tb] - 1u] != b)) {
                pred_blks[pred_end[tb]++] = b;
            }
        }
        for (uint32_t k = 0u; k < term->switch_case_count; ++k) {
            uint32_t tb = term->switch_cases[k].target.target;
            if (tb < nb && (pred_end[tb] == pred_off[tb] || pred_blks[pred_end[tb] - 1u] != b)) {
                pred_blks[pred_end[tb]++] = b;
            }
        }
    }

    /* Step 2: Counted-IV non-wrapping zext/sext(trunc_W(iv + 1)) elimination & parallel IV dedup. */
    PirValueId *alias = out->val_alias;
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        if (blk->params.len == 0u || blk->insts.len == 0u) continue;
        const PirInst *term = &fn->insts.data[blk->insts.data[blk->insts.len - 1u]];
        if (term->op != PIR_OP_BR || term->operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId cond_v = term->operands[0].u.val;
        PirInstId ciid = fn->values.data[cond_v].def_inst;
        if (ciid == PIR_INVALID_ID || fn->values.data[cond_v].def_block != b) continue;
        const PirInst *cmp = &fn->insts.data[ciid];
        if (cmp->op != PIR_OP_CMP_GE_S && cmp->op != PIR_OP_CMP_GE_U &&
            cmp->op != PIR_OP_CMP_LT_S && cmp->op != PIR_OP_CMP_LT_U) continue;
        if (cmp->operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId v_next = isel_canon_val(alias, nv, cmp->operands[0].u.val);
        PirInstId niid = fn->values.data[v_next].def_inst;
        if (niid == PIR_INVALID_ID || fn->values.data[v_next].def_block != b) continue;
        const PirInst *ext_i = &fn->insts.data[niid];
        if (ext_i->op != PIR_OP_ZEXT && ext_i->op != PIR_OP_SEXT) continue;
        bool is_sext = (ext_i->op == PIR_OP_SEXT);
        if (is_sext && cmp->op != PIR_OP_CMP_GE_S && cmp->op != PIR_OP_CMP_LT_S) continue;
        uint8_t w = isel_scalar_bytes(ext_i->operands[0].type, 8u);
        if ((w != 1u && w != 2u) || ext_i->operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId v_trunc = isel_canon_val(alias, nv, ext_i->operands[0].u.val);
        PirInstId tiid = fn->values.data[v_trunc].def_inst;
        if (tiid == PIR_INVALID_ID || fn->insts.data[tiid].op != PIR_OP_TRUNC) continue;
        if (fn->insts.data[tiid].operands[0].kind != PIR_OPER_VAL) continue;
        PirValueId v_add = isel_canon_val(alias, nv, fn->insts.data[tiid].operands[0].u.val);
        PirInstId aiid = fn->values.data[v_add].def_inst;
        if (aiid == PIR_INVALID_ID || fn->values.data[v_add].def_block != b) continue;
        const PirInst *add_i = &fn->insts.data[aiid];
        uint8_t add_w = isel_scalar_bytes(add_i->ty, 8u);
        if ((add_w != 4u && add_w != 8u) || isel_scalar_bytes(ext_i->ty, 8u) != add_w) continue;
        uint64_t step = 0u;
        if (add_i->op != PIR_OP_ADD || (add_i->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) ||
            add_i->operands[0].kind != PIR_OPER_VAL ||
            !ia_eval_const_u64(fn, alias, nv, &add_i->operands[1], &step) || step != 1u) {
            continue;
        }
        PirValueId iv = add_i->operands[0].u.val;
        uint32_t param_idx = UINT32_MAX;
        for (uint32_t pi = 0u; pi < blk->params.len; ++pi) {
            if (blk->params.data[pi] == iv) { param_idx = pi; break; }
        }
        if (param_idx == UINT32_MAX) continue;

        uint8_t lim_p = vprop_of_operand(&cmp->operands[1], out->props, nv);
        bool lim_ok = is_sext ? pir_vprop_has_sext(lim_p, w) : pir_vprop_has_zext(lim_p, w);
        if (!lim_ok) continue;

        uint32_t cont_blk = (cmp->op == PIR_OP_CMP_GE_S || cmp->op == PIR_OP_CMP_GE_U)
                            ? term->targets[1].target : term->targets[0].target;
        const PirBranchTarget *back_bt = NULL;
        if (cont_blk == b) {
            const PirBranchTarget *bt = (cmp->op == PIR_OP_CMP_GE_S || cmp->op == PIR_OP_CMP_GE_U)
                                        ? &term->targets[1] : &term->targets[0];
            if (param_idx < bt->arg_count && bt->args[param_idx].kind == PIR_OPER_VAL &&
                isel_canon_val(alias, nv, bt->args[param_idx].u.val) == v_next) {
                back_bt = bt;
            }
        } else if (cont_blk < nb && pred_cnt[cont_blk] == 1u &&
                   fn->blocks.data[cont_blk].insts.len == 1u) {
            const PirInst *ej = &fn->insts.data[fn->blocks.data[cont_blk].insts.data[0]];
            if (ej->op == PIR_OP_JMP && ej->targets[0].target == b &&
                param_idx < ej->targets[0].arg_count &&
                ej->targets[0].args[param_idx].kind == PIR_OPER_VAL &&
                isel_canon_val(alias, nv, ej->targets[0].args[param_idx].u.val) == v_next) {
                back_bt = &ej->targets[0];
            }
        }
        if (!back_bt) continue;

        int64_t min_c0 = is_sext ? ((w == 1u) ? INT8_MIN : INT16_MIN) : 0;
        int64_t max_c0 = is_sext ? ((w == 1u) ? (INT8_MAX - 1) : (INT16_MAX - 1))
                                 : ((w == 1u) ? 254 : 65534);
        bool all_entries_ok = true;
        uint32_t n_entries = 0u;
        for (uint32_t pe = pred_off[b]; pe < pred_end[b] && all_entries_ok; ++pe) {
            uint32_t pb = pred_blks[pe];
            const PirBlock *pblk = &fn->blocks.data[pb];
            if (pblk->insts.len == 0u) continue;
            const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
            uint32_t nt = (pt->op == PIR_OP_BR) ? 2u
                        : (pt->op == PIR_OP_JMP || pt->op == PIR_OP_SWITCH) ? 1u : 0u;
            for (uint32_t t = 0u; t < nt; ++t) {
                if (pt->targets[t].target != b || &pt->targets[t] == back_bt) continue;
                if (param_idx >= pt->targets[t].arg_count) { all_entries_ok = false; break; }
                const PirOperand *aop = &pt->targets[t].args[param_idx];
                uint64_t c0_u = 0u;
                bool got_c0 = ia_eval_const_u64(fn, alias, nv, aop, &c0_u);
                if (!got_c0 && aop->kind == PIR_OPER_VAL && pred_cnt[pb] == 1u &&
                    sole_pred[pb] < nb && sole_pred[pb] != pb) {
                    uint32_t ppidx = UINT32_MAX;
                    for (uint32_t k = 0u; k < pblk->params.len; ++k) {
                        if (pblk->params.data[k] == aop->u.val) { ppidx = k; break; }
                    }
                    if (ppidx != UINT32_MAX) {
                        const PirBlock *gp = &fn->blocks.data[sole_pred[pb]];
                        if (gp->insts.len > 0u) {
                            const PirInst *gpt = &fn->insts.data[gp->insts.data[gp->insts.len - 1u]];
                            uint32_t gnt = (gpt->op == PIR_OP_BR) ? 2u : (gpt->op == PIR_OP_JMP) ? 1u : 0u;
                            for (uint32_t gt = 0u; gt < gnt; ++gt) {
                                if (gpt->targets[gt].target == pb && ppidx < gpt->targets[gt].arg_count) {
                                    got_c0 = ia_eval_const_u64(fn, alias, nv,
                                                               &gpt->targets[gt].args[ppidx], &c0_u);
                                }
                            }
                        }
                    }
                }
                bool c0_ok = false;
                if (got_c0) {
                    if (is_sext) {
                        int64_t c0_s = (int64_t)c0_u;
                        c0_ok = (c0_s >= min_c0 && c0_s <= max_c0);
                    } else {
                        c0_ok = (c0_u <= (uint64_t)max_c0);
                    }
                }
                if (!c0_ok) { all_entries_ok = false; break; }
                n_entries++;
            }
            for (uint32_t k = 0u; k < pt->switch_case_count; ++k) {
                if (pt->switch_cases[k].target.target == b) all_entries_ok = false;
            }
        }
        if (all_entries_ok && n_entries > 0u) {
            uint8_t eb = vprop_for_width(w, is_sext);
            alias[v_next]  = v_add;
            alias[v_trunc] = v_add;
            out->inst_fused[niid] = 1u;
            out->inst_fused[tiid] = 1u;
            iv_proved[iv]      |= eb;
            iv_proved[v_add]   |= eb;
            iv_proved[v_next]  |= eb;
            iv_proved[v_trunc] |= eb;

            /* Deduplicate parallel narrow block param (e.g. %i16 alongside %i32 on same header). */
            for (uint32_t pi2 = 0u; pi2 < blk->params.len; ++pi2) {
                if (pi2 == param_idx || pi2 >= back_bt->arg_count) continue;
                PirValueId p2 = blk->params.data[pi2];
                if (p2 >= nv || alias[p2] != p2) continue;
                if (back_bt->args[pi2].kind != PIR_OPER_VAL ||
                    isel_canon_val(alias, nv, back_bt->args[pi2].u.val) != v_add) continue;
                uint8_t p2w = isel_scalar_bytes(fn->values.data[p2].type, 8u);
                uint64_t p2mask = (p2w == 1u) ? 0xFFu : (p2w == 2u) ? 0xFFFFu
                                : (p2w == 4u) ? UINT64_C(0xFFFFFFFF) : UINT64_MAX;
                bool dup_ok = true;
                for (uint32_t pe = pred_off[b]; pe < pred_end[b] && dup_ok; ++pe) {
                    uint32_t pb = pred_blks[pe];
                    const PirBlock *pblk = &fn->blocks.data[pb];
                    if (pblk->insts.len == 0u) continue;
                    const PirInst *pt = &fn->insts.data[pblk->insts.data[pblk->insts.len - 1u]];
                    uint32_t nt = (pt->op == PIR_OP_BR) ? 2u
                                : (pt->op == PIR_OP_JMP || pt->op == PIR_OP_SWITCH) ? 1u : 0u;
                    for (uint32_t t = 0u; t < nt; ++t) {
                        if (pt->targets[t].target != b || &pt->targets[t] == back_bt) continue;
                        if (pi2 >= pt->targets[t].arg_count || param_idx >= pt->targets[t].arg_count) {
                            dup_ok = false; break;
                        }
                        uint64_t c1 = 0u, c2 = 0u;
                        if (!ia_eval_const_u64(fn, alias, nv, &pt->targets[t].args[param_idx], &c1) ||
                            !ia_eval_const_u64(fn, alias, nv, &pt->targets[t].args[pi2], &c2) ||
                            (c1 & p2mask) != (c2 & p2mask)) {
                            dup_ok = false; break;
                        }
                    }
                }
                if (dup_ok) {
                    alias[p2] = iv;
                    iv_proved[p2] |= eb;
                }
            }
        }
    }

    for (uint32_t v = 0u; v < nv; ++v) {
        out->props[v] = vprop_close((uint8_t)(out->props[v] | iv_proved[v]));
    }

    /* Step 3: Elide redundant ZEXT/SEXT whose operand ALREADY satisfies the target extension. */
    for (uint32_t b = 0u; b < nb; ++b) {
        const PirBlock *blk = &fn->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PirInstId iid = blk->insts.data[j];
            if (out->inst_fused[iid]) continue;
            const PirInst *ins = &fn->insts.data[iid];
            if ((ins->op == PIR_OP_ZEXT || ins->op == PIR_OP_SEXT) &&
                ins->ty.kind == PIR_TYPE_SCALAR &&
                ins->operand_count == 1u && ins->operands[0].kind == PIR_OPER_VAL &&
                ins->operands[0].type.kind == PIR_TYPE_SCALAR &&
                ins->results[0] != PIR_INVALID_ID && ins->results[0] < nv) {
                PirValueId sv = isel_canon_val(alias, nv, ins->operands[0].u.val);
                uint8_t sw = isel_scalar_bytes(ins->operands[0].type, 8u);
                bool ok = (ins->op == PIR_OP_ZEXT)
                          ? pir_vprop_has_zext(out->props[sv], sw)
                          : pir_vprop_has_sext(out->props[sv], sw);
                if (ok) {
                    alias[ins->results[0]] = sv;
                    out->inst_fused[iid] = 1u;
                    out->props[ins->results[0]] |= out->props[sv];
                }
            }
        }
    }

    /* Step 4: Demanded-bits dead subword ZEXT/SEXT elision (e.g. sext.i32 %acc -> add -> trunc.i16). */
    pir_isel_compute_demanded_bits32(fn, alias, out->inst_fused, out->demanded);
    for (uint32_t iid = 0u; iid < ni; ++iid) {
        if (out->inst_fused[iid]) continue;
        const PirInst *ins = &fn->insts.data[iid];
        if ((ins->op == PIR_OP_SEXT || ins->op == PIR_OP_ZEXT) &&
            ins->ty.kind == PIR_TYPE_SCALAR &&
            ins->operand_count == 1u && ins->operands[0].kind == PIR_OPER_VAL &&
            ins->operands[0].type.kind == PIR_TYPE_SCALAR &&
            ins->results[0] != PIR_INVALID_ID && ins->results[0] < nv) {
            uint8_t sw = isel_scalar_bytes(ins->operands[0].type, 8u);
            if (sw == 1u || sw == 2u) {
                uint32_t wmask = (sw == 1u) ? 0xFFu : 0xFFFFu;
                PirValueId rv = isel_canon_val(alias, nv, ins->results[0]);
                if ((out->demanded[rv] & ~wmask) == 0u) {
                    PirValueId sv = isel_canon_val(alias, nv, ins->operands[0].u.val);
                    alias[ins->results[0]] = sv;
                    out->inst_fused[iid] = 1u;
                }
            }
        }
    }

    /* Flatten alias chains and sync props onto canonical IDs. */
    for (uint32_t v = 0u; v < nv; ++v) {
        PirValueId cv = isel_canon_val(alias, nv, v);
        alias[v] = cv;
        out->props[v] = vprop_close((uint8_t)(out->props[v] | out->props[cv]));
    }

    free(pred_blks);
    free(pred_end);
    free(pred_off);
    free(pred_cnt);
    free(sole_pred);
    free(iv_proved);
}

void pir_isel_int_analysis_free(PirIselIntAnalysis *a) {
    if (!a) return;
    free(a->val_alias);
    free(a->inst_fused);
    free(a->load_signed_ext);
    free(a->props);
    free(a->demanded);
    memset(a, 0, sizeof(*a));
}

/* =========================================================================
 * Shared Post-RA Local Peephole & Branch-Inversion Pass
 * ========================================================================= */

static bool post_ra_op_is_vec_reg(const MInst *mi, uint8_t oi) {
    if (mi->ops[oi].kind != MOP_PREG || mi->ops[oi].u.preg < 32u) return false;
    if (mi->op >= MI_VEC_LD && mi->op <= MI_VEC_ABI_COPY) {
        if (mi->op == MI_VEC_SPLAT   && mi->aux_id == 1u && oi == 1u) return false;
        if (mi->op == MI_VEC_EXTRACT && mi->aux_id == 1u && oi == 0u) return false;
        if (mi->op == MI_VEC_INSERT  && mi->aux_id == 1u && oi == 2u) return false;
        return true;
    }
    return (mi->width == 16u);
}

/* =========================================================================
 * Post-RA Intra-Block Bidirectional Redundant-Move Elimination
 * ========================================================================= */

enum {
    RME_NONE     = 0xFFu,
    RME_MAX_REGS = 64u
};

typedef struct {
    uint8_t eq_src[RME_MAX_REGS];   /* Canonical source preg (RME_NONE if none) */
    uint8_t eq_w[RME_MAX_REGS];     /* Exact move width in bytes */
    uint8_t eq_bank[RME_MAX_REGS];  /* Register bank: 0 = GP, 1 = FP/SIMD */
    uint8_t eq_bidir[RME_MAX_REGS]; /* 1 = full-value bidir eq, 0 = one-way zext/narrow */
} RmeTable;

typedef struct {
    uint8_t dst;
    uint8_t src;
    uint8_t width;
    uint8_t bank;
    bool    bidir;
} RmeMoveInfo;

static bool rme_arch_supported(PirArch arch) {
    return arch == PIR_ARCH_ARM64  || arch == PIR_ARCH_X86_64 ||
           arch == PIR_ARCH_RV64   || arch == PIR_ARCH_RV32   ||
           arch == PIR_ARCH_RV32EC || arch == PIR_ARCH_THUMB2;
}

static void rme_clear(RmeTable *t) {
    memset(t->eq_src, RME_NONE, sizeof(t->eq_src));
    memset(t->eq_w, 0, sizeof(t->eq_w));
    memset(t->eq_bank, 0, sizeof(t->eq_bank));
    memset(t->eq_bidir, 0, sizeof(t->eq_bidir));
}

static void rme_clear_slot(RmeTable *t, uint8_t r) {
    t->eq_src[r]   = RME_NONE;
    t->eq_w[r]     = 0u;
    t->eq_bank[r]  = 0u;
    t->eq_bidir[r] = 0u;
}

static void rme_invalidate_one(RmeTable *t, uint8_t reg) {
    if (reg >= RME_MAX_REGS) return;
    rme_clear_slot(t, reg);
    uint8_t new_root = RME_NONE;
    uint8_t nr_bank  = 0u;
    uint8_t nr_w     = 0u;
    for (uint8_t r = 0u; r < RME_MAX_REGS; ++r) {
        if (t->eq_src[r] == reg && t->eq_bidir[r] != 0u) {
            new_root = r;
            nr_bank  = t->eq_bank[r];
            nr_w     = t->eq_w[r];
            rme_clear_slot(t, r);
            break;
        }
    }
    for (uint8_t r = 0u; r < RME_MAX_REGS; ++r) {
        if (t->eq_src[r] != reg) continue;
        if (new_root != RME_NONE && t->eq_bidir[r] != 0u &&
            t->eq_bank[r] == nr_bank && t->eq_w[r] == nr_w) {
            t->eq_src[r] = new_root;
        } else {
            rme_clear_slot(t, r);
        }
    }
}

static void rme_invalidate_reg(RmeTable *t, MPReg preg, const MInst *ins, PirArch arch) {
    if (preg >= RME_MAX_REGS) return;
    uint8_t r = (uint8_t)preg;
    rme_invalidate_one(t, r);
    if (arch == PIR_ARCH_THUMB2 && r >= 32u) {
        if (r < 48u) {
            /* d(k) [32+k] overlaps s(2k+1) [48+k] on 64-bit VFP writes. */
            if (ins->width != 4u || ins->op == MI_T2_PACK_S2 || ins->op == MI_T2_VMOV_G2D) {
                rme_invalidate_one(t, (uint8_t)(r + 16u));
            }
        } else {
            /* s(2k+1) [48+k] modifies the upper 32 bits of d(k) [32+k]. */
            rme_invalidate_one(t, (uint8_t)(r - 16u));
        }
    } else if (arch == PIR_ARCH_RV64 && r >= 32u) {
        /* RVV LMUL=2 pairs occupy adjacent even/odd v-regs (v2k, v2k+1). */
        if ((ins->op >= MI_VEC_LD && ins->op <= MI_VEC_ABI_COPY) ||
            ((ins->op == MI_COPY || ins->op == MI_RV32_FMV_RR) && ins->width >= 16u)) {
            uint8_t vnum    = (uint8_t)(((r - 32u) + 1u) & 31u);
            uint8_t pvnum   = (uint8_t)(vnum ^ 1u);
            uint8_t partner = (uint8_t)(32u + ((pvnum + 31u) & 31u));
            rme_invalidate_one(t, partner);
        }
    }
}

static bool rme_clobbers_all(const MInst *ins, PirArch arch) {
    if (ins->is_call || ins->is_volatile ||
        ins->op == MI_VA_START || ins->op == MI_PCOPY ||
        ins->op == MI_CALL_ADJ_DOWN || ins->op == MI_CALL_ADJ_UP ||
        mopcode_is_uncond_term(ins->op)) {
        return true;
    }
    if (arch == PIR_ARCH_ARM64) {
        switch ((unsigned)ins->op) {
            case MI_A64_BL: case MI_A64_BLR: case MI_A64_TLS_ADDR:
            case MI_A64_DMB: case MI_A64_LDAR: case MI_A64_STLR:
            case MI_A64_ATOMIC_RMW: case MI_A64_ATOMIC_CAS: case MI_A64_MOV_SP:
                return true;
            default:
                return false;
        }
    }
    if (arch == PIR_ARCH_X86_64) {
        switch ((unsigned)ins->op) {
            case MI_X64_CALL: case MI_X64_CALL_IND: case MI_X64_TLS_ADDR:
            case MI_X64_MFENCE: case MI_X64_ATOMIC_RMW: case MI_X64_ATOMIC_CAS:
            case MI_X64_VZEROUPPER: case MI_X64_MOV_RSP:
            case MI_X64_MUL_1: case MI_X64_IMUL_1: case MI_X64_CQO:
            case MI_X64_IDIV: case MI_X64_DIV:
            case MI_X64_SHL_CL: case MI_X64_SHR_CL: case MI_X64_SAR_CL:
            case MI_X64_ROL_CL: case MI_X64_ROR_CL:
            case MI_X64_VPBLENDD: case MI_X64_VPCMP_MASK:
                return true;
            default:
                return false;
        }
    }
    if (arch == PIR_ARCH_RV64 || arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV32EC) {
        switch ((unsigned)ins->op) {
            case MI_RV32_CALL: case MI_RV32_CALL_IND: case MI_RV32_TLS_ADDR:
            case MI_RV32_FENCE: case MI_RV32_ATOMIC_RMW: case MI_RV32_ATOMIC_CAS:
            case MI_RV32_MOV_SP: case MI_VEC_ABI_COPY:
                return true;
            default:
                return false;
        }
    }
    if (arch == PIR_ARCH_THUMB2) {
        switch ((unsigned)ins->op) {
            case MI_T2_CALL: case MI_T2_CALL_IND: case MI_T2_DMB:
            case MI_T2_ATOMIC_LD: case MI_T2_ATOMIC_ST:
            case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
            case MI_T2_PUSH: case MI_T2_POP: case MI_T2_VPUSH: case MI_T2_VPOP:
            case MI_T2_ADJ_SP:
                return true;
            default:
                return false;
        }
    }
    return true;
}

static void rme_invalidate_implicit(RmeTable *t, const MInst *ins, PirArch arch) {
    if (arch == PIR_ARCH_THUMB2) {
        /* Thumb-2 asm/encode uses r12 (and pick_tmp fallback r11/r10) as implicit temp. */
        rme_invalidate_one(t, (uint8_t)T2_R12);
        rme_invalidate_one(t, (uint8_t)T2_R11);
        rme_invalidate_one(t, (uint8_t)T2_R10);
        if (ins->op == MI_T2_FCVT_I2F || ins->op == MI_T2_FCVT_F2I ||
            ins->op == MI_T2_PACK_S2) {
            rme_invalidate_one(t, (uint8_t)T2_SCRATCH_FP2);
            rme_invalidate_one(t, (uint8_t)(T2_SCRATCH_FP2 + 16u));
        }
    } else if (arch == PIR_ARCH_RV64 || arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV32EC) {
        if (ins->op == MI_RV32_SYM_ADDR || ins->op == MI_RV32_LOAD_IMM_F64 ||
            (ins->op >= MI_VEC_LD && ins->op <= MI_VEC_ABI_COPY)) {
            rme_invalidate_one(t, (uint8_t)RV32_SCRATCH_GP0);
            rme_invalidate_one(t, (uint8_t)RV32_SCRATCH_GP1);
            rme_invalidate_one(t, (uint8_t)RV32_SCRATCH_GP2);
        }
        if (ins->op >= MI_VEC_LD && ins->op <= MI_VEC_ABI_COPY) {
            rme_invalidate_one(t, (uint8_t)RV32_SCRATCH_FP0);
            rme_invalidate_one(t, (uint8_t)RV32_SCRATCH_FP1);
            rme_invalidate_one(t, (uint8_t)RV32_SCRATCH_FP2);
        }
    }
}

static bool rme_match_move(const MInst *ins, PirArch arch, RmeMoveInfo *out) {
    if (ins->aux_id != 0u || ins->op_count != 2u || ins->is_call || ins->is_volatile) {
        return false;
    }
    if (ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
        !ins->ops[0].is_def || ins->ops[0].is_use ||
        ins->ops[1].is_def || !ins->ops[1].is_use) {
        return false;
    }
    MPReg d = ins->ops[0].u.preg;
    MPReg s = ins->ops[1].u.preg;
    if (d >= RME_MAX_REGS || s >= RME_MAX_REGS) return false;

    if (arch == PIR_ARCH_ARM64) {
        if (ins->op == MI_A64_MOV_RR) {
            if (d >= 31u || s >= 31u || d == A64_FP_REG || s == A64_FP_REG) return false;
            if (ins->width != 4u && ins->width != 8u) return false;
            out->dst = (uint8_t)d; out->src = (uint8_t)s;
            out->width = ins->width; out->bank = 0u;
            out->bidir = (ins->width == 8u);
            return true;
        }
        if (ins->op == MI_A64_FMOV_RR) {
            if (d < 32u || s < 32u) return false;
            if (ins->width != 4u && ins->width != 8u && ins->width != 16u) return false;
            out->dst = (uint8_t)d; out->src = (uint8_t)s;
            out->width = ins->width; out->bank = 1u;
            out->bidir = true; /* arm64 always emits full 128-bit mov vD.16b, vS.16b */
            return true;
        }
        return false;
    }
    if (arch == PIR_ARCH_X86_64) {
        if (ins->op == MI_X64_MOV_RR) {
            if (d >= 16u || s >= 16u || d == X64_RSP || s == X64_RSP ||
                d == X64_RBP || s == X64_RBP) {
                return false;
            }
            if (ins->width != 4u && ins->width != 8u) return false;
            out->dst = (uint8_t)d; out->src = (uint8_t)s;
            out->width = ins->width; out->bank = 0u;
            out->bidir = (ins->width == 8u);
            return true;
        }
        if (ins->op == MI_X64_MOVX_RR) {
            if (d < 32u || s < 32u) return false;
            if (ins->width != 4u && ins->width != 8u && ins->width != 16u &&
                ins->width != 32u && ins->width != 64u) {
                return false;
            }
            out->dst = (uint8_t)d; out->src = (uint8_t)s;
            out->width = ins->width; out->bank = 1u;
            out->bidir = true;
            return true;
        }
        return false;
    }
    if (arch == PIR_ARCH_RV64 || arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV32EC) {
        uint8_t ptr_w = (arch == PIR_ARCH_RV64) ? 8u : 4u;
        if (ins->op == MI_RV32_MV) {
            if (d == RV32_ZERO || s == RV32_ZERO || d >= 32u || s >= 32u ||
                d == RV32_SP || s == RV32_SP || d == RV32_S0 || s == RV32_S0) {
                return false;
            }
            if (ptr_w == 8u && ins->width != 8u) return false;
            if (ptr_w == 4u && ins->width > 4u)  return false;
            out->dst = (uint8_t)d; out->src = (uint8_t)s;
            out->width = ptr_w; out->bank = 0u;
            out->bidir = true;
            return true;
        }
        if (ins->op == MI_RV32_FMV_RR) {
            if (d < 32u || s < 32u) return false;
            if (ins->width != 4u && ins->width != 8u) return false;
            out->dst = (uint8_t)d; out->src = (uint8_t)s;
            out->width = ins->width; out->bank = 1u;
            out->bidir = (ins->width == 8u); /* fmv.s NaN-boxes upper 32 bits on D ext */
            return true;
        }
        return false;
    }
    if (arch == PIR_ARCH_THUMB2) {
        if (ins->op == MI_T2_MOV) {
            if (d >= 16u || s >= 16u || d == T2_SP || s == T2_SP ||
                d == T2_PC || s == T2_PC || d == T2_FP_REG || s == T2_FP_REG) {
                return false;
            }
            out->dst = (uint8_t)d; out->src = (uint8_t)s;
            out->width = 4u; out->bank = 0u;
            out->bidir = true;
            return true;
        }
        if (ins->op == MI_T2_VMOV_F) {
            if (d < 32u || s < 32u) return false;
            if (ins->width != 4u && ins->width != 8u) return false;
            if (ins->width == 8u && (d >= 48u || s >= 48u)) return false;
            out->dst = (uint8_t)d; out->src = (uint8_t)s;
            out->width = ins->width; out->bank = 1u;
            out->bidir = true;
            return true;
        }
    }
    return false;
}

static void rme_elim_block(MBlock *blk, PirArch arch, bool compact) {
    if (!blk || blk->insts.len == 0u || !rme_arch_supported(arch)) return;
    RmeTable tab;
    rme_clear(&tab);
    bool any_del = false;

    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        MInst *ins = &blk->insts.data[j];
        if (ins->op == MI_NOP) continue;

        RmeMoveInfo mv;
        if (rme_match_move(ins, arch, &mv)) {
            if (mv.dst == mv.src) {
                if (mv.bidir) {
                    ins->op       = MI_NOP;
                    ins->op_count = 0u;
                    any_del       = true;
                } else {
                    /* Narrowing self-move (e.g. mov w0, w0) modifies upper bits. */
                    rme_invalidate_reg(&tab, mv.dst, ins, arch);
                }
                continue;
            }
            if (mv.bidir) {
                uint8_t cd = (tab.eq_src[mv.dst] != RME_NONE && tab.eq_bidir[mv.dst] != 0u &&
                              tab.eq_bank[mv.dst] == mv.bank && tab.eq_w[mv.dst] == mv.width)
                             ? tab.eq_src[mv.dst] : mv.dst;
                uint8_t cs = (tab.eq_src[mv.src] != RME_NONE && tab.eq_bidir[mv.src] != 0u &&
                              tab.eq_bank[mv.src] == mv.bank && tab.eq_w[mv.src] == mv.width)
                             ? tab.eq_src[mv.src] : mv.src;
                if (cd == cs) {
                    ins->op       = MI_NOP;
                    ins->op_count = 0u;
                    any_del       = true;
                    continue;
                }
                rme_invalidate_reg(&tab, mv.dst, ins, arch);
                uint8_t root = (tab.eq_src[mv.src] != RME_NONE && tab.eq_bidir[mv.src] != 0u &&
                                tab.eq_bank[mv.src] == mv.bank && tab.eq_w[mv.src] == mv.width)
                               ? tab.eq_src[mv.src] : mv.src;
                if (root != mv.dst) {
                    tab.eq_src[mv.dst]   = root;
                    tab.eq_w[mv.dst]     = mv.width;
                    tab.eq_bank[mv.dst]  = mv.bank;
                    tab.eq_bidir[mv.dst] = 1u;
                }
            } else {
                /* One-way narrowing/zero-extending move (dst = zext/nanbox(src)):
                 * elide ONLY when dst already holds zext/nanbox of the exact same source. */
                uint8_t cs = (tab.eq_src[mv.src] != RME_NONE && tab.eq_bank[mv.src] == mv.bank &&
                              ((tab.eq_bidir[mv.src] != 0u && tab.eq_w[mv.src] == 8u) ||
                               (tab.eq_bidir[mv.src] == 0u && tab.eq_w[mv.src] == mv.width)))
                             ? tab.eq_src[mv.src] : mv.src;
                if (tab.eq_src[mv.dst] != RME_NONE && tab.eq_bidir[mv.dst] == 0u &&
                    tab.eq_bank[mv.dst] == mv.bank && tab.eq_w[mv.dst] == mv.width &&
                    tab.eq_src[mv.dst] == cs) {
                    ins->op       = MI_NOP;
                    ins->op_count = 0u;
                    any_del       = true;
                    continue;
                }
                rme_invalidate_reg(&tab, mv.dst, ins, arch);
                uint8_t root = (tab.eq_src[mv.src] != RME_NONE && tab.eq_bank[mv.src] == mv.bank &&
                                ((tab.eq_bidir[mv.src] != 0u && tab.eq_w[mv.src] == 8u) ||
                                 (tab.eq_bidir[mv.src] == 0u && tab.eq_w[mv.src] == mv.width)))
                               ? tab.eq_src[mv.src] : mv.src;
                if (root != mv.dst) {
                    tab.eq_src[mv.dst]   = root;
                    tab.eq_w[mv.dst]     = mv.width;
                    tab.eq_bank[mv.dst]  = mv.bank;
                    tab.eq_bidir[mv.dst] = 0u;
                }
            }
            continue;
        }

        if (rme_clobbers_all(ins, arch)) {
            rme_clear(&tab);
            continue;
        }
        rme_invalidate_implicit(&tab, ins, arch);
        for (uint8_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_PREG &&
                (ins->ops[k].is_def || ins->addr_mode != MADDR_OFFSET)) {
                rme_invalidate_reg(&tab, ins->ops[k].u.preg, ins, arch);
            }
        }
    }

    if (compact && any_del) {
        uint32_t wpos = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op != MI_NOP) {
                blk->insts.data[wpos++] = blk->insts.data[j];
            }
        }
        blk->insts.len = wpos;
    }
}

void pir_mir_elim_redundant_moves(MFunc *mf, PirArch arch) {
    if (!mf || !rme_arch_supported(arch)) return;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        rme_elim_block(&mf->blocks.data[b], arch, true);
    }
}

void pir_mir_post_ra_opt(MFunc *mf, const PirPostRaOps *ops) {
    if (!mf || !ops) return;
    uint32_t nb = mf->blocks.len;
    uint8_t ptr_w = (ops->ptr_width == 8u) ? 8u : 4u;

    /* Pass 0: Redirect single-jump trampoline targets so branch inversion sees true
     * loop headers (e.g. coalesced empty latch trampolines) and fallthrough targets. */
    uint32_t *redir = NULL;
    bool     *skip  = NULL;
    if (nb > 1u && ops->op_j != MI_NOP) {
        pir_asm_build_blk_redir(mf, ops->op_j, &redir, &skip);
        if (redir) {
            for (uint32_t b = 0u; b < nb; ++b) {
                MBlock *blk = &mf->blocks.data[b];
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    MInst *ins = &blk->insts.data[j];
                    for (uint8_t k = 0u; k < ins->op_count; ++k) {
                        if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id < nb) {
                            ins->ops[k].u.block_id = redir[ins->ops[k].u.block_id];
                        }
                    }
                }
            }
            for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
                MJTable *tab = &mf->jtables.data[jt];
                if (tab->default_blk < nb) tab->default_blk = redir[tab->default_blk];
                for (uint32_t e = 0u; e < tab->num_entries; ++e) {
                    if (tab->targets[e] < nb) tab->targets[e] = redir[tab->targets[e]];
                }
            }
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];

        /* Pass 1: Self-move and zero-immediate ADDI folding. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ops->op_mov != MI_NOP && ins->op == ops->op_mov && ins->op_count >= 2u &&
                ins->aux_id == 0u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[0].u.preg == ins->ops[1].u.preg) {
                ins->op = MI_NOP;
                continue;
            }
            if (ops->op_addi != MI_NOP && ins->op == ops->op_addi &&
                (ins->width == ptr_w || (ptr_w == 4u && ins->width <= 4u)) &&
                ins->op_count >= 3u && ins->ops[0].kind == MOP_PREG &&
                ins->ops[1].kind == MOP_PREG && ins->ops[2].kind == MOP_IMM &&
                ins->ops[2].u.imm == 0) {
                if (ins->ops[0].u.preg == ins->ops[1].u.preg) {
                    ins->op = MI_NOP;
                } else if (ops->op_mov != MI_NOP) {
                    ins->op = ops->op_mov;
                    ins->op_count = 2u;
                    ins->aux_id = 0u;
                }
            }
        }

        /* Pass 1b: Intra-block bidirectional redundant-move elimination. */
        if (mf->target) {
            rme_elim_block(blk, mf->target->arch, false);
        }

        /* Pass 2: Same-block dead pure-def elimination (O(M) single backward pass). */
        if (ops->is_pure) {
            uint64_t dead_nonvec = 0u;
            uint64_t dead_vec    = 0u;
            for (uint32_t j = blk->insts.len; j-- > 0u; ) {
                MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_NOP) continue;
                if (ins->is_call || ins->op == MI_VA_START ||
                    mopcode_is_ret(ins->op) || mopcode_is_trap(ins->op) ||
                    mopcode_is_switch_tbl(ins->op) ||
                    ins->op == MI_RV32_ATOMIC_RMW || ins->op == MI_RV32_ATOMIC_CAS ||
                    ins->op == MI_T2_FBC || ins->op == MI_T2_TST_BR ||
                    ins->op == MI_T2_ADJ_SP || ins->op == MI_T2_PUSH || ins->op == MI_T2_POP ||
                    ins->op == MI_T2_VPUSH || ins->op == MI_T2_VPOP ||
                    ins->op == ops->op_j ||
                    (ops->op_bcc != MI_NOP && ins->op == ops->op_bcc) ||
                    (ops->op_bci != MI_NOP && ins->op == ops->op_bci) ||
                    (ops->op_br_z != MI_NOP && ins->op == ops->op_br_z) ||
                    (ops->op_br_nz != MI_NOP && ins->op == ops->op_br_nz)) {
                    dead_nonvec = 0u;
                    dead_vec    = 0u;
                    continue;
                }
                if (ops->is_pure(ins) && ins->op_count > 0u &&
                    ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def) {
                    bool has_extra_def = false;
                    for (uint8_t oi = 1u; oi < ins->op_count; ++oi) {
                        if (ins->ops[oi].is_def) { has_extra_def = true; break; }
                    }
                    MPReg dreg = ins->ops[0].u.preg;
                    if (!has_extra_def && dreg < 64u) {
                        uint64_t bit = UINT64_C(1) << dreg;
                        bool is_vec = (dreg >= 32u) && post_ra_op_is_vec_reg(ins, 0u);
                        if (is_vec ? ((dead_vec & bit) != 0u) : ((dead_nonvec & bit) != 0u)) {
                            ins->op = MI_NOP;
                            continue;
                        }
                    }
                }
                /* Defs happen after uses in execution order -> apply defs first walking backward. */
                for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
                    if (ins->ops[oi].kind != MOP_PREG || !ins->ops[oi].is_def) continue;
                    MPReg r = ins->ops[oi].u.preg;
                    if (r >= 64u) continue;
                    uint64_t bit = UINT64_C(1) << r;
                    if (r >= 32u && post_ra_op_is_vec_reg(ins, oi)) dead_vec |= bit;
                    else                                            dead_nonvec |= bit;
                }
                for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
                    if (ins->ops[oi].kind != MOP_PREG || !ins->ops[oi].is_use) continue;
                    MPReg r = ins->ops[oi].u.preg;
                    if (r >= 64u) continue;
                    uint64_t bit = UINT64_C(1) << r;
                    /* Cross-bank use conservatively marks both FPR and VR banks live. */
                    dead_nonvec &= ~bit;
                    dead_vec    &= ~bit;
                }
            }
        }

        /* Compact MI_NOPs out of block so branch-inversion and downstream tail-dup/sched see tight blocks. */
        uint32_t wpos = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op != MI_NOP) {
                blk->insts.data[wpos++] = blk->insts.data[j];
            }
        }
        blk->insts.len = wpos;

        /* Pass 3: Branch inversion for fallthrough to next_live & hot backward loop edges.
         * Note: keep trailing J to next_live intact here so downstream tail-duplication
         * sees explicit jump terminators; emitters elide J next_live during emission. */
        if (b > 0u && skip && skip[b]) continue;
        if (blk->insts.len >= 2u) {
            MInst *br  = &blk->insts.data[blk->insts.len - 2u];
            MInst *jmp = &blk->insts.data[blk->insts.len - 1u];
            if (jmp->op == ops->op_j && jmp->op_count >= 1u && jmp->ops[0].kind == MOP_BLOCK) {
                uint32_t f_blk = jmp->ops[0].u.block_id;
                uint32_t next_live = b + 1u;
                while (next_live < nb && skip && skip[next_live]) next_live++;
                uint8_t tgt_op = UINT8_MAX, cond_op = UINT8_MAX;
                bool is_znz = false;
                if (ops->op_bcc != MI_NOP && br->op == ops->op_bcc &&
                    br->op_count > ops->bcc_tgt_op &&
                    br->ops[ops->bcc_cond_op].kind == MOP_COND &&
                    br->ops[ops->bcc_tgt_op].kind == MOP_BLOCK) {
                    cond_op = ops->bcc_cond_op;
                    tgt_op  = ops->bcc_tgt_op;
                } else if (ops->op_bci != MI_NOP && br->op == ops->op_bci &&
                           br->op_count > ops->bci_tgt_op &&
                           br->ops[ops->bci_cond_op].kind == MOP_COND &&
                           br->ops[ops->bci_tgt_op].kind == MOP_BLOCK) {
                    cond_op = ops->bci_cond_op;
                    tgt_op  = ops->bci_tgt_op;
                } else if (ops->op_br_z != MI_NOP && ops->op_br_nz != MI_NOP &&
                           (br->op == ops->op_br_z || br->op == ops->op_br_nz) &&
                           br->op_count >= 2u && br->ops[1].kind == MOP_BLOCK) {
                    tgt_op = 1u;
                    is_znz = true;
                }
                if (tgt_op != UINT8_MAX) {
                    uint32_t t_blk = br->ops[tgt_op].u.block_id;
                    if (t_blk == f_blk) {
                        blk->insts.data[blk->insts.len - 2u] = *jmp;
                        blk->insts.len--;
                    } else if ((t_blk == next_live && f_blk != next_live) ||
                               (t_blk != next_live && f_blk != next_live &&
                                ((f_blk <= b && t_blk > b) || (f_blk == b && t_blk != b)))) {
                        if (is_znz) {
                            br->op = (br->op == ops->op_br_z) ? ops->op_br_nz : ops->op_br_z;
                        } else {
                            br->ops[cond_op].u.cond = pir_asm_invert_cond(br->ops[cond_op].u.cond);
                        }
                        br->ops[tgt_op].u.block_id = f_blk;
                        jmp->ops[0].u.block_id     = t_blk;
                    }
                }
            }
        }
    }

    free(redir);
    free(skip);
}

/* =========================================================================
 * Shared Target-Independent 128-bit Vector SIMD ISel Helpers (MI_VEC_*)
 * ========================================================================= */

static void pir_isel_shuffle_mask_u64(PirVecType vt, const uint8_t *lane_mask,
                               int64_t *out_lo, int64_t *out_hi) {
    uint8_t lanes = (uint8_t)pir_vec_lanes(vt);
    uint8_t eb    = (uint8_t)(pir_vec_bits(vt) / (8u * lanes));
    uint8_t bytes[16];
    memset(bytes, 0, sizeof(bytes));
    for (uint32_t l = 0u; l < (uint32_t)lanes && l * (uint32_t)eb < 16u; ++l) {
        uint32_t m = lane_mask[l];
        uint32_t base_byte = (m < (uint32_t)lanes)
                             ? (m * (uint32_t)eb)
                             : (16u + (m - (uint32_t)lanes) * (uint32_t)eb);
        for (uint32_t b = 0u; b < (uint32_t)eb; ++b) {
            uint32_t idx = l * (uint32_t)eb + b;
            if (idx < 16u) bytes[idx] = (uint8_t)(base_byte + b);
        }
    }
    uint64_t lo = 0u, hi = 0u;
    for (uint32_t i = 0u; i < 8u; ++i) {
        lo |= ((uint64_t)bytes[i]) << (i * 8u);
        hi |= ((uint64_t)bytes[i + 8u]) << (i * 8u);
    }
    *out_lo = (int64_t)lo;
    *out_hi = (int64_t)hi;
}

static void vec_emit(const PirVecIselHooks *h, MInst mi) {
    mblock_push(&h->mf->blocks.data[*h->cur_mblk], mi);
}

static MVReg vec_emit_lane_accum(const PirVecIselHooks *h, MVReg acc, MVReg elem,
                                 uint32_t lane, uint32_t lanes, MVReg dst0,
                                 uint8_t vreg_w, MVecArr arr, bool is_fp_elem, uint32_t loc) {
    MVReg nxt = (lane + 1u == lanes) ? dst0 : mfunc_new_vreg(h->mf, MREG_CLASS_FP, vreg_w);
    if (lane == 0u) {
        MInst sp = minst_make_2(MI_VEC_SPLAT, vreg_w, loc, mop_vreg_def(nxt), mop_vreg_use(elem));
        sp.arr = arr;
        if (is_fp_elem) sp.aux_id = 1u;
        vec_emit(h, sp);
    } else {
        MInst ii = minst_make_4(MI_VEC_INSERT, vreg_w, loc, mop_vreg_def(nxt), mop_vreg_use(acc),
                                mop_vreg_use(elem), mop_imm((int64_t)lane));
        ii.arr = arr;
        if (is_fp_elem) ii.aux_id = 1u;
        vec_emit(h, ii);
    }
    return nxt;
}

static bool vec_op_is_cmp_mask(const PirFunction *fn, const PirOperand *op) {
    if (!fn || !op || op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return false;
    if (op->type.kind != PIR_TYPE_VECTOR) return false;
    PirInstId did = fn->values.data[op->u.val].def_inst;
    if (did == PIR_INVALID_ID || did >= fn->insts.len) return false;
    PirOpcode cop = fn->insts.data[did].op;
    return (cop >= PIR_OP_CMP_EQ && cop <= PIR_OP_CMP_GE_U) ||
           (cop >= PIR_OP_FCMP_OEQ && cop <= PIR_OP_FCMP_UGE);
}

static uint8_t vec_scalar_vreg_bytes(const PirVecIselHooks *h, PirScalarType sc) {
    if (pir_scalar_is_float(sc)) {
        return (sc == PIR_SCALAR_F64) ? 8u : 4u;
    }
    return (h && h->mf && h->mf->target && h->mf->target->ptr_bytes >= 8u) ? 8u : 4u;
}

bool pir_isel_emit_vec_inst(const PirVecIselHooks *h, const PirInst *inst,
                            MVReg dst0, uint32_t loc) {
    if (!h || !inst) return false;
    bool dst_is_vec = (inst->ty.kind == PIR_TYPE_VECTOR);
    bool op0_is_vec = (inst->operand_count >= 1u && inst->operands[0].type.kind == PIR_TYPE_VECTOR);
    if (!dst_is_vec && !op0_is_vec &&
        inst->op != PIR_OP_SPLAT && inst->op != PIR_OP_EXTRACT &&
        inst->op != PIR_OP_INSERT && inst->op != PIR_OP_SHUFFLE) {
        return false;
    }

    h->mf->has_vec = true;
    uint8_t vbytes = dst_is_vec
                     ? pir_isel_vec_arr_mem_bytes(pir_isel_vec_to_arr(inst->ty.u.vec))
                     : (op0_is_vec ? pir_isel_vec_arr_mem_bytes(pir_isel_vec_to_arr(inst->operands[0].type.u.vec)) : 16u);
    uint8_t vreg_w = (vbytes <= 16u) ? 16u : vbytes;
    MVecArr byte_arr = (vreg_w == 64u) ? MARR_64B : (vreg_w == 32u) ? MARR_32B : MARR_16B;

    switch ((unsigned)inst->op) {
        case PIR_OP_CONST: {
            if (!dst_is_vec) return false;
            PirVecType vt = inst->ty.u.vec;
            MVecArr arr = pir_isel_vec_to_arr(vt);
            if (inst->operand_count >= 1u) {
                const PirOperand *op = &inst->operands[0];
                PirScalarType el = pir_vec_elem_scalar(vt);
                if (op->kind == PIR_OPER_IMM_INT && pir_isel_eval_imm_u64(op) != 0u) {
                    PirOperand sop = *op;
                    sop.type = pir_type_scalar(el);
                    MVReg s = h->mat_op(h->ctx, &sop, loc);
                    MInst sp = minst_make_2(MI_VEC_SPLAT, vreg_w, loc, mop_vreg_def(dst0), mop_vreg_use(s));
                    sp.arr = arr;
                    sp.aux_id = 0u;
                    vec_emit(h, sp);
                    return true;
                }
                if (op->kind == PIR_OPER_IMM_FLOAT && op->u.imm_float.bits != 0u) {
                    PirOperand sop = *op;
                    sop.type = pir_type_scalar(el);
                    MVReg s = h->mat_op(h->ctx, &sop, loc);
                    MInst sp = minst_make_2(MI_VEC_SPLAT, vreg_w, loc, mop_vreg_def(dst0), mop_vreg_use(s));
                    sp.arr = arr;
                    sp.aux_id = 1u;
                    vec_emit(h, sp);
                    return true;
                }
            }
            /* Vector undef / all-zero const (+0.0 / 0) */
            MInst z = minst_make_1(MI_VEC_ZERO, vreg_w, loc, mop_vreg_def(dst0));
            z.arr = arr;
            vec_emit(h, z);
            return true;
        }

        case PIR_OP_COPY: {
            if (!dst_is_vec || inst->operand_count < 1u) return false;
            MVReg src = h->mat_op(h->ctx, &inst->operands[0], loc);
            vec_emit(h, minst_make_2(MI_COPY, vreg_w, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
            return true;
        }

        case PIR_OP_FMA: {
            if (!dst_is_vec) return false;
            MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
            MVReg a  = h->mat_op(h->ctx, &inst->operands[0], loc);
            MVReg b  = h->mat_op(h->ctx, &inst->operands[1], loc);
            MVReg cv = h->mat_op(h->ctx, &inst->operands[2], loc);
            vec_emit(h, minst_make_2(MI_COPY, vreg_w, loc, mop_vreg_def(dst0), mop_vreg_use(cv)));
            MInst mi = minst_make_3(MI_VEC_FMA, vreg_w, loc,
                                    mop_vreg_defuse(dst0), mop_vreg_use(a), mop_vreg_use(b));
            mi.arr = arr;
            vec_emit(h, mi);
            return true;
        }

        case PIR_OP_ADD:
        case PIR_OP_SUB:
        case PIR_OP_MUL:
        case PIR_OP_AND:
        case PIR_OP_OR:
        case PIR_OP_XOR:
        case PIR_OP_SHL:
        case PIR_OP_SHR:
        case PIR_OP_SAR:
        case PIR_OP_FADD:
        case PIR_OP_FSUB:
        case PIR_OP_FMUL:
        case PIR_OP_FDIV: {
            if (!dst_is_vec) return false;
            MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
            MVReg a = h->mat_op(h->ctx, &inst->operands[0], loc);
            MVReg b = h->mat_op(h->ctx, &inst->operands[1], loc);
            MOpcode mop = MI_VEC_ADD;
            switch ((unsigned)inst->op) {
                case PIR_OP_ADD:  mop = MI_VEC_ADD;  break;
                case PIR_OP_SUB:  mop = MI_VEC_SUB;  break;
                case PIR_OP_MUL:  mop = MI_VEC_MUL;  break;
                case PIR_OP_AND:  mop = MI_VEC_AND;  break;
                case PIR_OP_OR:   mop = MI_VEC_OR;   break;
                case PIR_OP_XOR:  mop = MI_VEC_XOR;  break;
                case PIR_OP_SHL:  mop = MI_VEC_SHL;  break;
                case PIR_OP_SHR:  mop = MI_VEC_SHR;  break;
                case PIR_OP_SAR:  mop = MI_VEC_SAR;  break;
                case PIR_OP_FADD: mop = MI_VEC_FADD; break;
                case PIR_OP_FSUB: mop = MI_VEC_FSUB; break;
                case PIR_OP_FMUL: mop = MI_VEC_FMUL; break;
                case PIR_OP_FDIV: mop = MI_VEC_FDIV; break;
                default: break;
            }
            MInst mi = minst_make_3(mop, vreg_w, loc, mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b));
            mi.arr = arr;
            vec_emit(h, mi);
            return true;
        }

        case PIR_OP_NEG:
        case PIR_OP_FNEG:
        case PIR_OP_FABS:
        case PIR_OP_FSQRT: {
            if (!dst_is_vec) return false;
            MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
            MVReg s = h->mat_op(h->ctx, &inst->operands[0], loc);
            MOpcode mop = (inst->op == PIR_OP_NEG)   ? MI_VEC_NEG
                        : (inst->op == PIR_OP_FNEG)  ? MI_VEC_FNEG
                        : (inst->op == PIR_OP_FABS)  ? MI_VEC_FABS
                        :                              MI_VEC_FSQRT;
            MInst mi = minst_make_2(mop, vreg_w, loc, mop_vreg_def(dst0), mop_vreg_use(s));
            mi.arr = arr;
            vec_emit(h, mi);
            return true;
        }

        case PIR_OP_DIV_S: case PIR_OP_DIV_U:
        case PIR_OP_REM_S: case PIR_OP_REM_U: {
            if (!dst_is_vec || !h->emit_scalar_div_rem) return false;
            PirVecType vt = inst->ty.u.vec;
            MVecArr arr = pir_isel_vec_to_arr(vt);
            PirScalarType el = pir_vec_elem_scalar(vt);
            PirType el_ty = pir_type_scalar(el);
            uint32_t lanes = pir_vec_lanes(vt);
            uint8_t ew = vec_scalar_vreg_bytes(h, el);
            bool is_s = (inst->op == PIR_OP_DIV_S || inst->op == PIR_OP_REM_S);
            MVReg va = h->mat_op(h->ctx, &inst->operands[0], loc);
            MVReg vb = h->mat_op(h->ctx, &inst->operands[1], loc);
            MVReg acc = MVREG_NONE;
            for (uint32_t l = 0u; l < lanes; ++l) {
                MVReg la = mfunc_new_vreg(h->mf, MREG_CLASS_GP, ew);
                MVReg lb = mfunc_new_vreg(h->mf, MREG_CLASS_GP, ew);
                MVReg lr = mfunc_new_vreg(h->mf, MREG_CLASS_GP, ew);
                MInst ea = minst_make_3(MI_VEC_EXTRACT, vreg_w, loc, mop_vreg_def(la), mop_vreg_use(va), mop_imm((int64_t)l));
                ea.arr = arr; ea.is_signed = is_s; vec_emit(h, ea);
                MInst eb = minst_make_3(MI_VEC_EXTRACT, vreg_w, loc, mop_vreg_def(lb), mop_vreg_use(vb), mop_imm((int64_t)l));
                eb.arr = arr; eb.is_signed = is_s; vec_emit(h, eb);
                h->emit_scalar_div_rem(h->ctx, inst->op, el_ty, inst->flags, la, lb, lr, loc);
                acc = vec_emit_lane_accum(h, acc, lr, l, lanes, dst0, vreg_w, arr, false, loc);
            }
            return true;
        }

        case PIR_OP_CMP_EQ:   case PIR_OP_CMP_NE:
        case PIR_OP_CMP_LT_S: case PIR_OP_CMP_LE_S:
        case PIR_OP_CMP_GT_S: case PIR_OP_CMP_GE_S:
        case PIR_OP_CMP_LT_U: case PIR_OP_CMP_LE_U:
        case PIR_OP_CMP_GT_U: case PIR_OP_CMP_GE_U: {
            if (!dst_is_vec) return false;
            MVecArr arr = pir_isel_vec_to_arr(inst->operands[0].type.u.vec);
            MVReg a = h->mat_op(h->ctx, &inst->operands[0], loc);
            MVReg b = h->mat_op(h->ctx, &inst->operands[1], loc);
            MCond cc = pir_isel_icmp_to_mcond(inst->op);
            MInst mi = minst_make_4(MI_VEC_CMP, vreg_w, loc, mop_vreg_def(dst0),
                                    mop_vreg_use(a), mop_vreg_use(b), mop_cond(cc));
            mi.arr = arr;
            vec_emit(h, mi);
            return true;
        }

        case PIR_OP_FCMP_OEQ: case PIR_OP_FCMP_ONE:
        case PIR_OP_FCMP_OLT: case PIR_OP_FCMP_OLE:
        case PIR_OP_FCMP_OGT: case PIR_OP_FCMP_OGE:
        case PIR_OP_FCMP_UEQ: case PIR_OP_FCMP_UNE:
        case PIR_OP_FCMP_ULT: case PIR_OP_FCMP_ULE:
        case PIR_OP_FCMP_UGT: case PIR_OP_FCMP_UGE: {
            if (!dst_is_vec) return false;
            MVecArr arr = pir_isel_vec_to_arr(inst->operands[0].type.u.vec);
            MVReg a = h->mat_op(h->ctx, &inst->operands[0], loc);
            MVReg b = h->mat_op(h->ctx, &inst->operands[1], loc);
            uint32_t unord = 0u;
            MCond cc = pir_isel_fcmp_to_mcond(inst->op, &unord);
            MInst mi = minst_make_4(MI_VEC_FCMP, vreg_w, loc, mop_vreg_def(dst0),
                                    mop_vreg_use(a), mop_vreg_use(b), mop_cond(cc));
            mi.arr = arr;
            mi.aux_id = unord;
            vec_emit(h, mi);
            return true;
        }

        case PIR_OP_SELECT: {
            if (!dst_is_vec) return false;
            MVecArr arr = pir_isel_vec_to_arr(inst->ty.u.vec);
            MVReg cond = h->mat_op(h->ctx, &inst->operands[0], loc);
            MVReg tv   = h->mat_op(h->ctx, &inst->operands[1], loc);
            MVReg fv   = h->mat_op(h->ctx, &inst->operands[2], loc);
            MVReg mask = cond;
            if (inst->operands[0].type.kind != PIR_TYPE_VECTOR) {
                /* Scalar i8 condition selecting between two vectors: splat low byte
                 * across all byte lanes and compare NE 0 to form an all-1s/0s mask. */
                MVReg sv = mfunc_new_vreg(h->mf, MREG_CLASS_FP, vreg_w);
                MInst sp = minst_make_2(MI_VEC_SPLAT, vreg_w, loc, mop_vreg_def(sv), mop_vreg_use(cond));
                sp.arr = byte_arr;
                vec_emit(h, sp);
                MVReg zv = mfunc_new_vreg(h->mf, MREG_CLASS_FP, vreg_w);
                MInst zi = minst_make_1(MI_VEC_ZERO, vreg_w, loc, mop_vreg_def(zv));
                zi.arr = byte_arr;
                vec_emit(h, zi);
                mask = mfunc_new_vreg(h->mf, MREG_CLASS_FP, vreg_w);
                MInst cm = minst_make_4(MI_VEC_CMP, vreg_w, loc, mop_vreg_def(mask),
                                        mop_vreg_use(sv), mop_vreg_use(zv), mop_cond(MCOND_NE));
                cm.arr = byte_arr;
                vec_emit(h, cm);
            } else if (!vec_op_is_cmp_mask(h->fn, &inst->operands[0])) {
                MVecArr carr = pir_isel_vec_to_arr(inst->operands[0].type.u.vec);
                MVReg zv = mfunc_new_vreg(h->mf, MREG_CLASS_FP, vreg_w);
                MInst zi = minst_make_1(MI_VEC_ZERO, vreg_w, loc, mop_vreg_def(zv));
                zi.arr = carr;
                vec_emit(h, zi);
                mask = mfunc_new_vreg(h->mf, MREG_CLASS_FP, vreg_w);
                MInst cm = minst_make_4(MI_VEC_CMP, vreg_w, loc, mop_vreg_def(mask),
                                        mop_vreg_use(cond), mop_vreg_use(zv), mop_cond(MCOND_NE));
                cm.arr = carr;
                vec_emit(h, cm);
            }
            MInst sel = minst_make_4(MI_VEC_SELECT, vreg_w, loc, mop_vreg_def(dst0),
                                     mop_vreg_use(mask), mop_vreg_use(tv), mop_vreg_use(fv));
            sel.arr = arr;
            vec_emit(h, sel);
            return true;
        }

        case PIR_OP_SEXT:
        case PIR_OP_ZEXT:
        case PIR_OP_TRUNC: {
            if (!dst_is_vec) return false;
            PirVecType svt = inst->operands[0].type.u.vec;
            PirVecType dvt = inst->ty.u.vec;
            uint32_t sb = pir_scalar_bits(pir_vec_elem_scalar(svt), 8u);
            uint32_t db = pir_scalar_bits(pir_vec_elem_scalar(dvt), 8u);
            MVReg src = h->mat_op(h->ctx, &inst->operands[0], loc);
            PirVecCvtKind ck = PIR_VCVT_NONE;
            if (inst->op == PIR_OP_SEXT) {
                ck = (sb == 8u && db == 16u) ? PIR_VCVT_SEXT_B2H
                   : (sb == 16u && db == 32u) ? PIR_VCVT_SEXT_H2W
                   : (sb == 32u && db == 64u) ? PIR_VCVT_SEXT_W2D : PIR_VCVT_NONE;
            } else if (inst->op == PIR_OP_ZEXT) {
                ck = (sb == 8u && db == 16u) ? PIR_VCVT_ZEXT_B2H
                   : (sb == 16u && db == 32u) ? PIR_VCVT_ZEXT_H2W
                   : (sb == 32u && db == 64u) ? PIR_VCVT_ZEXT_W2D : PIR_VCVT_NONE;
            } else {
                ck = (sb == 16u && db == 8u) ? PIR_VCVT_TRUNC_H2B
                   : (sb == 32u && db == 16u) ? PIR_VCVT_TRUNC_W2H
                   : (sb == 64u && db == 32u) ? PIR_VCVT_TRUNC_D2W : PIR_VCVT_NONE;
            }
            if (ck != PIR_VCVT_NONE) {
                MInst cv = minst_make_2(MI_VEC_CVT, vreg_w, loc, mop_vreg_def(dst0), mop_vreg_use(src));
                cv.arr = pir_isel_vec_to_arr(dvt);
                cv.aux_id = (uint32_t)ck;
                vec_emit(h, cv);
                return true;
            }
            /* Two-step chain (e.g., i8 -> i32 or i64 -> i16 if ever encountered) via extract/insert */
            MVecArr sarr = pir_isel_vec_to_arr(svt);
            MVecArr darr = pir_isel_vec_to_arr(dvt);
            uint32_t lanes = pir_vec_lanes(dvt);
            MVReg acc = MVREG_NONE;
            for (uint32_t l = 0u; l < lanes; ++l) {
                MVReg g = mfunc_new_vreg(h->mf, MREG_CLASS_GP, 8u);
                MInst ex = minst_make_3(MI_VEC_EXTRACT, vreg_w, loc, mop_vreg_def(g), mop_vreg_use(src), mop_imm((int64_t)l));
                ex.arr = sarr; ex.is_signed = (inst->op == PIR_OP_SEXT); vec_emit(h, ex);
                acc = vec_emit_lane_accum(h, acc, g, l, lanes, dst0, vreg_w, darr, false, loc);
            }
            return true;
        }

        case PIR_OP_FPEXT:
        case PIR_OP_FPTRUNC: {
            if (!dst_is_vec) return false;
            MVReg src = h->mat_op(h->ctx, &inst->operands[0], loc);
            MInst cv = minst_make_2(MI_VEC_CVT, vreg_w, loc, mop_vreg_def(dst0), mop_vreg_use(src));
            cv.arr = pir_isel_vec_to_arr(inst->ty.u.vec);
            cv.aux_id = (uint32_t)((inst->op == PIR_OP_FPEXT) ? PIR_VCVT_FPEXT_S2D : PIR_VCVT_FPTRUNC_D2S);
            vec_emit(h, cv);
            return true;
        }

        case PIR_OP_SITOFP:
        case PIR_OP_UITOFP: {
            if (!dst_is_vec) return false;
            bool is_s = (inst->op == PIR_OP_SITOFP);
            PirVecType svt = inst->operands[0].type.u.vec;
            PirVecType dvt = inst->ty.u.vec;
            uint32_t sb = pir_scalar_bits(pir_vec_elem_scalar(svt), 8u);
            uint32_t db = pir_scalar_bits(pir_vec_elem_scalar(dvt), 8u);
            MVReg src = h->mat_op(h->ctx, &inst->operands[0], loc);
            if (sb == db && (sb == 32u || sb == 64u)) {
                MInst cv = minst_make_2(MI_VEC_CVT, vreg_w, loc, mop_vreg_def(dst0), mop_vreg_use(src));
                cv.arr = pir_isel_vec_to_arr(dvt);
                cv.aux_id = (uint32_t)(sb == 32u ? (is_s ? PIR_VCVT_SITOFP_W2S : PIR_VCVT_UITOFP_W2S)
                                                 : (is_s ? PIR_VCVT_SITOFP_D2D : PIR_VCVT_UITOFP_D2D));
                vec_emit(h, cv);
                return true;
            }
            if (h->emit_scalar_itofp) {
                PirType sel_ty = pir_type_scalar(pir_vec_elem_scalar(svt));
                PirType del_ty = pir_type_scalar(pir_vec_elem_scalar(dvt));
                MVecArr sarr = pir_isel_vec_to_arr(svt);
                MVecArr darr = pir_isel_vec_to_arr(dvt);
                uint32_t lanes = pir_vec_lanes(dvt);
                uint8_t sw = vec_scalar_vreg_bytes(h, sel_ty.u.scalar);
                uint8_t dw = (uint8_t)(db / 8u);
                MVReg acc = MVREG_NONE;
                for (uint32_t l = 0u; l < lanes; ++l) {
                    MVReg ls = mfunc_new_vreg(h->mf, MREG_CLASS_GP, sw);
                    MVReg ld = mfunc_new_vreg(h->mf, MREG_CLASS_FP, dw);
                    MInst ex = minst_make_3(MI_VEC_EXTRACT, vreg_w, loc, mop_vreg_def(ls), mop_vreg_use(src), mop_imm((int64_t)l));
                    ex.arr = sarr; ex.is_signed = is_s; vec_emit(h, ex);
                    h->emit_scalar_itofp(h->ctx, is_s, sel_ty, del_ty, ls, ld, loc);
                    acc = vec_emit_lane_accum(h, acc, ld, l, lanes, dst0, vreg_w, darr, true, loc);
                }
                return true;
            }
            return false;
        }

        case PIR_OP_FPTOSI:
        case PIR_OP_FPTOUI: {
            if (!dst_is_vec) return false;
            bool is_s = (inst->op == PIR_OP_FPTOSI);
            PirVecType svt = inst->operands[0].type.u.vec;
            PirVecType dvt = inst->ty.u.vec;
            uint32_t sb = pir_scalar_bits(pir_vec_elem_scalar(svt), 8u);
            uint32_t db = pir_scalar_bits(pir_vec_elem_scalar(dvt), 8u);
            MVReg src = h->mat_op(h->ctx, &inst->operands[0], loc);
            if (sb == db && (sb == 32u || sb == 64u) && (inst->flags & PIR_FLAG_UNSAFE) != 0u) {
                MInst cv = minst_make_2(MI_VEC_CVT, vreg_w, loc, mop_vreg_def(dst0), mop_vreg_use(src));
                cv.arr = pir_isel_vec_to_arr(dvt);
                cv.aux_id = (uint32_t)(sb == 32u ? (is_s ? PIR_VCVT_FPTOSI_S2W : PIR_VCVT_FPTOUI_S2W)
                                                 : (is_s ? PIR_VCVT_FPTOSI_D2D : PIR_VCVT_FPTOUI_D2D));
                vec_emit(h, cv);
                return true;
            }
            if (h->emit_scalar_fptoi) {
                PirType sel_ty = pir_type_scalar(pir_vec_elem_scalar(svt));
                PirType del_ty = pir_type_scalar(pir_vec_elem_scalar(dvt));
                MVecArr sarr = pir_isel_vec_to_arr(svt);
                MVecArr darr = pir_isel_vec_to_arr(dvt);
                uint32_t lanes = pir_vec_lanes(dvt);
                uint8_t sw = (uint8_t)(sb / 8u);
                uint8_t dw = vec_scalar_vreg_bytes(h, del_ty.u.scalar);
                MVReg acc = MVREG_NONE;
                for (uint32_t l = 0u; l < lanes; ++l) {
                    MVReg ls = mfunc_new_vreg(h->mf, MREG_CLASS_FP, sw);
                    MVReg ld = mfunc_new_vreg(h->mf, MREG_CLASS_GP, dw);
                    MInst ex = minst_make_3(MI_VEC_EXTRACT, vreg_w, loc, mop_vreg_def(ls), mop_vreg_use(src), mop_imm((int64_t)l));
                    ex.arr = sarr; ex.aux_id = 1u; vec_emit(h, ex);
                    h->emit_scalar_fptoi(h->ctx, is_s, sel_ty, del_ty, inst->flags, ls, ld, loc);
                    acc = vec_emit_lane_accum(h, acc, ld, l, lanes, dst0, vreg_w, darr, false, loc);
                }
                return true;
            }
            return false;
        }

        case PIR_OP_BITCAST: {
            PirType sty = inst->operands[0].type;
            MVReg src = h->mat_op(h->ctx, &inst->operands[0], loc);
            if (dst_is_vec && op0_is_vec) {
                vec_emit(h, minst_make_2(MI_COPY, vreg_w, loc, mop_vreg_def(dst0), mop_vreg_use(src)));
                return true;
            }
            if (dst_is_vec && sty.kind == PIR_TYPE_SCALAR) {
                if (pir_scalar_is_float(sty.u.scalar)) {
                    MInst sp = minst_make_2(MI_VEC_SPLAT, 16u, loc, mop_vreg_def(dst0), mop_vreg_use(src));
                    sp.arr = MARR_2D;
                    sp.aux_id = 1u;
                    vec_emit(h, sp);
                } else {
                    MInst fg = minst_make_2(MI_VEC_FROM_GP, 8u, loc, mop_vreg_def(dst0), mop_vreg_use(src));
                    fg.arr = pir_isel_vec_to_arr(inst->ty.u.vec);
                    vec_emit(h, fg);
                }
                return true;
            }
            if (op0_is_vec && inst->ty.kind == PIR_TYPE_SCALAR) {
                if (pir_scalar_is_float(inst->ty.u.scalar)) {
                    MInst ex = minst_make_3(MI_VEC_EXTRACT, 16u, loc, mop_vreg_def(dst0),
                                            mop_vreg_use(src), mop_imm(0));
                    ex.arr = MARR_2D;
                    ex.aux_id = 1u;
                    vec_emit(h, ex);
                } else {
                    MInst tg = minst_make_3(MI_VEC_TO_GP, 8u, loc, mop_vreg_def(dst0),
                                            mop_vreg_use(src), mop_imm(0));
                    tg.arr = pir_isel_vec_to_arr(sty.u.vec);
                    vec_emit(h, tg);
                }
                return true;
            }
            return false;
        }

        case PIR_OP_SPLAT: {
            PirVecType vt = inst->ty.u.vec;
            MVecArr arr = pir_isel_vec_to_arr(vt);
            bool is_fp = pir_scalar_is_float(pir_vec_elem_scalar(vt));
            MVReg s = h->mat_op(h->ctx, &inst->operands[0], loc);
            MInst sp = minst_make_2(MI_VEC_SPLAT, vreg_w, loc, mop_vreg_def(dst0), mop_vreg_use(s));
            sp.arr = arr;
            sp.aux_id = is_fp ? 1u : 0u;
            vec_emit(h, sp);
            return true;
        }

        case PIR_OP_EXTRACT: {
            PirVecType vt = inst->ty.u.vec;
            MVecArr arr = pir_isel_vec_to_arr(vt);
            bool is_fp = pir_scalar_is_float(pir_vec_elem_scalar(vt));
            MVReg v = h->mat_op(h->ctx, &inst->operands[0], loc);
            MInst ex = minst_make_3(MI_VEC_EXTRACT, vreg_w, loc, mop_vreg_def(dst0),
                                    mop_vreg_use(v), mop_imm((int64_t)inst->imm_u64));
            ex.arr = arr;
            ex.aux_id = is_fp ? 1u : 0u;
            ex.is_signed = false;
            vec_emit(h, ex);
            return true;
        }

        case PIR_OP_INSERT: {
            PirVecType vt = inst->ty.u.vec;
            MVecArr arr = pir_isel_vec_to_arr(vt);
            bool is_fp = pir_scalar_is_float(pir_vec_elem_scalar(vt));
            MVReg v = h->mat_op(h->ctx, &inst->operands[0], loc);
            MVReg s = h->mat_op(h->ctx, &inst->operands[1], loc);
            MInst ins = minst_make_4(MI_VEC_INSERT, vreg_w, loc, mop_vreg_def(dst0),
                                     mop_vreg_use(v), mop_vreg_use(s), mop_imm((int64_t)inst->imm_u64));
            ins.arr = arr;
            ins.aux_id = is_fp ? 1u : 0u;
            vec_emit(h, ins);
            return true;
        }

        case PIR_OP_SHUFFLE: {
            PirVecType vt = inst->ty.u.vec;
            MVecArr arr = pir_isel_vec_to_arr(vt);
            MVReg a = h->mat_op(h->ctx, &inst->operands[0], loc);
            MVReg b = h->mat_op(h->ctx, &inst->operands[1], loc);
            if (vbytes > 16u) {
                uint8_t bmask[64];
                memset(bmask, 0, sizeof(bmask));
                uint32_t lanes = pir_vec_lanes(vt);
                uint32_t eb = pir_isel_vec_arr_elem_bytes(arr);
                for (uint32_t l = 0u; l < lanes; ++l) {
                    uint32_t src_l = inst->shuffle_mask[l];
                    uint32_t src_off = (src_l < lanes)
                                       ? (src_l * eb)
                                       : (vbytes + (src_l - lanes) * eb);
                    for (uint32_t k = 0u; k < eb; ++k) {
                        bmask[l * eb + k] = (uint8_t)(src_off + k);
                    }
                }
                uint32_t mid = mfunc_add_vec_shuf_mask(h->mf, bmask, vbytes);
                MInst sh = minst_make_3(MI_VEC_SHUFFLE, vbytes, loc,
                                        mop_vreg_def(dst0), mop_vreg_use(a), mop_vreg_use(b));
                sh.arr = arr;
                sh.aux_id = mid;
                vec_emit(h, sh);
                return true;
            }
            int64_t lo = 0, hi = 0;
            pir_isel_shuffle_mask_u64(vt, inst->shuffle_mask, &lo, &hi);
            MInst sh = minst_make(MI_VEC_SHUFFLE, 16u, loc);
            sh.arr = arr;
            sh.op_count = 5u;
            sh.ops[0] = mop_vreg_def(dst0);
            sh.ops[1] = mop_vreg_use(a);
            sh.ops[2] = mop_vreg_use(b);
            sh.ops[3] = mop_imm(lo);
            sh.ops[4] = mop_imm(hi);
            vec_emit(h, sh);
            return true;
        }

        default:
            return false;
    }
}

/* =========================================================================
 * Shared PIR Pattern Matchers (ARM64 & x86-64 ISel)
 * ========================================================================= */

static bool is_already_zext_subword_d(const PirFunction *fn, const PirModule *mod,
                                      const uint8_t *load_sign_ext,
                                      const PirOperand *op, PirType ty, int depth,
                                      PirValueId *vis, uint32_t nvis) {
    if (ty.kind != PIR_TYPE_SCALAR) return false;
    PirScalarType sc = ty.u.scalar;
    if (sc != PIR_SCALAR_I8 && sc != PIR_SCALAR_I16) return false;
    uint64_t lim = (sc == PIR_SCALAR_I8) ? 0xFFu : 0xFFFFu;
    if (op->kind == PIR_OPER_IMM_INT) {
        return !op->u.imm_int.is_negative && op->u.imm_int.hi == 0u && op->u.imm_int.lo <= lim;
    }
    if (op->kind != PIR_OPER_VAL) return false;
    PirValueId v = op->u.val;
    if (v >= fn->values.len) return false;
    const PirValueDef *vd = &fn->values.data[v];
    PirInstId did = vd->def_inst;
    if (did == PIR_INVALID_ID) {
        PirBlockId def_blk = vd->def_block;
        if (def_blk == 0u) {
            for (uint32_t pi = 0u; pi < fn->param_count; ++pi) {
                if (fn->params[pi].val_id == v) {
                    if ((fn->params[pi].attrs & PIR_PATTR_ZEROEXT) != 0u &&
                        fn->params[pi].type.kind == PIR_TYPE_SCALAR) {
                        PirScalarType psc = fn->params[pi].type.u.scalar;
                        if (psc == PIR_SCALAR_I8 ||
                            (sc == PIR_SCALAR_I16 && psc == PIR_SCALAR_I16)) {
                            return true;
                        }
                    }
                    break;
                }
            }
            return false;
        }
        if (depth <= 0 || def_blk >= fn->blocks.len) return false;
        for (uint32_t vi = 0u; vi < nvis; ++vi) {
            if (vis[vi] == v) return true;
        }
        if (nvis >= 8u) return false;
        vis[nvis] = v;
        uint32_t p_idx = vd->param_index;
        bool saw_pred = false;
        bool saw_non_cycle = false;
        for (uint32_t bi = 0u; bi < fn->blocks.len; ++bi) {
            const PirBlock *pb = &fn->blocks.data[bi];
            if (pb->insts.len == 0u) continue;
            const PirInst *term = &fn->insts.data[pb->insts.data[pb->insts.len - 1u]];
            uint32_t tc = pir_inst_target_count(term);
            for (uint32_t ti = 0u; ti < tc; ++ti) {
                const PirBranchTarget *bt = pir_inst_target_const(term, ti);
                if (bt->target != def_blk) continue;
                saw_pred = true;
                if (p_idx >= bt->arg_count) return false;
                const PirOperand *arg = &bt->args[p_idx];
                if (arg->kind == PIR_OPER_VAL && arg->u.val == v) continue;
                if (arg->kind == PIR_OPER_VAL) {
                    bool in_vis = false;
                    for (uint32_t vi = 0u; vi < nvis; ++vi) {
                        if (vis[vi] == arg->u.val) { in_vis = true; break; }
                    }
                    if (in_vis) continue;
                }
                saw_non_cycle = true;
                if (!is_already_zext_subword_d(fn, mod, load_sign_ext, arg, ty,
                                               depth - 1, vis, nvis + 1u)) {
                    return false;
                }
            }
        }
        return saw_pred && saw_non_cycle;
    }
    const PirInst *d = &fn->insts.data[did];
    if (depth > 0 && d->op == PIR_OP_COPY && d->operand_count == 1u) {
        return is_already_zext_subword_d(fn, mod, load_sign_ext, &d->operands[0], ty,
                                         depth - 1, vis, nvis);
    }
    if ((d->op == PIR_OP_LOAD || d->op == PIR_OP_ATOMIC_LOAD) && pir_type_eq(d->ty, ty) &&
        (!load_sign_ext || load_sign_ext[did] == 0u)) {
        return true;
    }
    if (d->op == PIR_OP_CONST && d->operand_count == 1u && d->operands[0].kind == PIR_OPER_IMM_INT &&
        !d->operands[0].u.imm_int.is_negative && d->operands[0].u.imm_int.hi == 0u &&
        d->operands[0].u.imm_int.lo <= lim) {
        return true;
    }
    if (sc == PIR_SCALAR_I8 && d->ty.kind == PIR_TYPE_SCALAR &&
        ((d->op >= PIR_OP_CMP_EQ && d->op <= PIR_OP_CMP_GE_U) ||
         (d->op >= PIR_OP_FCMP_OEQ && d->op <= PIR_OP_FCMP_UGE))) {
        return true;
    }
    if (sc == PIR_SCALAR_I16 && d->op == PIR_OP_ZEXT && d->operand_count == 1u &&
        d->operands[0].type.kind == PIR_TYPE_SCALAR &&
        d->operands[0].type.u.scalar == PIR_SCALAR_I8) {
        return true;
    }
    if (sc == PIR_SCALAR_I16 && d->op == PIR_OP_BSWAP && pir_type_eq(d->ty, ty)) {
        return true;
    }
    if (depth > 0 && d->op == PIR_OP_SELECT && d->operand_count == 3u && pir_type_eq(d->ty, ty)) {
        return is_already_zext_subword_d(fn, mod, load_sign_ext, &d->operands[1], ty,
                                         depth - 1, vis, nvis) &&
               is_already_zext_subword_d(fn, mod, load_sign_ext, &d->operands[2], ty,
                                         depth - 1, vis, nvis);
    }
    if ((d->op == PIR_OP_CALL || d->op == PIR_OP_CALL_INDIRECT) && mod != NULL &&
        pir_type_eq(d->ty, ty) && pir_inst_result_count(d) == 1u && d->results[0] == v) {
        PirCallSigInfo csig;
        pir_isel_collect_call_sig(mod, d, &csig);
        if ((csig.callee_fn && (csig.callee_fn->attrs & PIR_FATTR_RET_ZEROEXT) != 0u) ||
            (csig.callee_sig && (csig.callee_sig->attrs & PIR_FATTR_RET_ZEROEXT) != 0u)) {
            return true;
        }
        if (d->op == PIR_OP_CALL && csig.callee_fn && csig.callee_fn->is_defined &&
            csig.callee_fn->linkage == PIR_LINK_INTERNAL && !csig.callee_fn->naked_asm &&
            (csig.callee_fn->attrs & PIR_FATTR_RET_SIGNEXT) == 0u &&
            pir_fn_ret_count(csig.callee_fn) == 1u &&
            pir_type_eq(csig.callee_fn->ret_type, ty) &&
            csig.callee_fn->blocks.len <= 64u) {
            const PirFunction *cf = csig.callee_fn;
            bool saw_ret = false;
            bool all_zext = true;
            for (uint32_t cb = 0u; cb < cf->blocks.len && all_zext; ++cb) {
                const PirBlock *cblk = &cf->blocks.data[cb];
                if (cblk->insts.len == 0u) continue;
                const PirInst *cterm = &cf->insts.data[cblk->insts.data[cblk->insts.len - 1u]];
                if (cterm->op == PIR_OP_TAILCALL || cterm->op == PIR_OP_TAILCALL_INDIRECT) {
                    all_zext = false;
                    break;
                }
                if (cterm->op == PIR_OP_RET) {
                    saw_ret = true;
                    PirValueId cvis[8];
                    if (cterm->operand_count != 1u ||
                        !is_already_zext_subword_d(cf, NULL, NULL, &cterm->operands[0], ty,
                                                   2, cvis, 0u)) {
                        all_zext = false;
                        break;
                    }
                }
            }
            if (saw_ret && all_zext) return true;
        }
    }
    if (d->op == PIR_OP_TRUNC && d->operand_count == 1u &&
        d->operands[0].kind == PIR_OPER_VAL &&
        d->operands[0].type.kind == PIR_TYPE_SCALAR &&
        d->operands[0].type.u.scalar == PIR_SCALAR_I32) {
        PirValueId xv = d->operands[0].u.val;
        if (xv < fn->values.len && fn->values.data[xv].def_inst != PIR_INVALID_ID) {
            const PirInst *x = &fn->insts.data[fn->values.data[xv].def_inst];
            uint64_t sh_min = (sc == PIR_SCALAR_I8) ? 24u : 16u;
            if (x->op == PIR_OP_AND && x->operand_count == 2u) {
                for (uint32_t k = 0u; k < 2u; ++k) {
                    if (x->operands[k].kind == PIR_OPER_IMM_INT &&
                        !x->operands[k].u.imm_int.is_negative &&
                        x->operands[k].u.imm_int.hi == 0u &&
                        x->operands[k].u.imm_int.lo <= lim) {
                        return true;
                    }
                }
            }
            if (x->op == PIR_OP_SHR && x->operand_count == 2u &&
                x->operands[1].kind == PIR_OPER_IMM_INT &&
                !x->operands[1].u.imm_int.is_negative &&
                x->operands[1].u.imm_int.hi == 0u &&
                x->operands[1].u.imm_int.lo >= sh_min &&
                x->operands[1].u.imm_int.lo < 32u) {
                return true;
            }
            if ((x->op == PIR_OP_OR || x->op == PIR_OP_XOR) && x->operand_count == 2u) {
                bool both_ok = true;
                for (uint32_t k = 0u; k < 2u && both_ok; ++k) {
                    const PirOperand *xo = &x->operands[k];
                    if (xo->kind == PIR_OPER_IMM_INT) {
                        if (xo->u.imm_int.is_negative || xo->u.imm_int.hi != 0u ||
                            xo->u.imm_int.lo > lim) {
                            both_ok = false;
                        }
                    } else if (xo->kind == PIR_OPER_VAL && xo->u.val < fn->values.len &&
                               fn->values.data[xo->u.val].def_inst != PIR_INVALID_ID) {
                        const PirInst *xd = &fn->insts.data[fn->values.data[xo->u.val].def_inst];
                        if (xd->op == PIR_OP_ZEXT && xd->operand_count == 1u &&
                            xd->operands[0].type.kind == PIR_TYPE_SCALAR &&
                            (xd->operands[0].type.u.scalar == PIR_SCALAR_I8 ||
                             (sc == PIR_SCALAR_I16 &&
                              xd->operands[0].type.u.scalar == PIR_SCALAR_I16))) {
                            /* zext from i8/i16 into i32 stays within [0, lim] */
                        } else {
                            both_ok = false;
                        }
                    } else {
                        both_ok = false;
                    }
                }
                if (both_ok) return true;
            }
        }
    }
    return false;
}

bool pir_isel_is_already_zext_subword(const PirFunction *fn, const uint8_t *load_sign_ext,
                                      const PirOperand *op, PirType ty) {
    const PirModule *mod = (g_isel_cur_fn == fn) ? g_isel_cur_mod : NULL;
    PirValueId vis[8];
    return is_already_zext_subword_d(fn, mod, load_sign_ext, op, ty, 4, vis, 0u);
}

static bool isel_is_const_int_zero(const PirFunction *fn, const PirOperand *op) {
    uint64_t val = 0u;
    PirType ty = op->type;
    if (op->kind == PIR_OPER_IMM_INT) {
        val = pir_isel_eval_imm_u64(op);
    } else if (op->kind == PIR_OPER_VAL && op->u.val < fn->values.len) {
        PirInstId did = fn->values.data[op->u.val].def_inst;
        if (did == PIR_INVALID_ID) return false;
        const PirInst *d = &fn->insts.data[did];
        if (d->op == PIR_OP_CONST && d->operand_count == 1u &&
            d->operands[0].kind == PIR_OPER_IMM_INT) {
            val = pir_isel_eval_imm_u64(&d->operands[0]);
            ty  = d->ty;
        } else {
            return false;
        }
    } else {
        return false;
    }
    if (ty.kind == PIR_TYPE_SCALAR) {
        if (ty.u.scalar == PIR_SCALAR_I8)  val &= 0xFFu;
        else if (ty.u.scalar == PIR_SCALAR_I16) val &= 0xFFFFu;
        else if (ty.u.scalar == PIR_SCALAR_I32) val &= 0xFFFFFFFFu;
    }
    return val == 0u;
}

static bool isel_is_vec_zero_op(const PirFunction *fn, const PirOperand *op) {
    if (op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return false;
    PirValueId cur = op->u.val;
    for (int depth = 0; depth < 4; ++depth) {
        const PirValueDef *vd = &fn->values.data[cur];
        if (vd->def_inst == PIR_INVALID_ID) return false;
        const PirInst *d = &fn->insts.data[vd->def_inst];
        if (d->op == PIR_OP_COPY && d->operand_count == 1u &&
            d->operands[0].kind == PIR_OPER_VAL && d->operands[0].u.val < fn->values.len) {
            cur = d->operands[0].u.val;
            continue;
        }
        if (d->op == PIR_OP_SPLAT && d->operand_count == 1u) {
            return isel_is_const_int_zero(fn, &d->operands[0]);
        }
        return false;
    }
    return false;
}

bool pir_isel_try_match_vec_abs(const PirFunction *fn, const uint32_t *val_uses,
                                PirBlockId bid, const PirInst *sel, uint32_t allowed_vt_mask,
                                PirInstId *out_cmp_id, PirInstId *out_neg_id,
                                PirOperand *out_d) {
    if (sel->op != PIR_OP_SELECT || sel->ty.kind != PIR_TYPE_VECTOR ||
        sel->operand_count != 3u || sel->operands[0].kind != PIR_OPER_VAL) {
        return false;
    }
    PirVecType vt = sel->ty.u.vec;
    if ((unsigned)vt >= 32u || ((allowed_vt_mask >> (unsigned)vt) & 1u) == 0u) {
        return false;
    }
    PirValueId cv = sel->operands[0].u.val;
    if (cv >= fn->values.len || val_uses[cv] != 1u) return false;
    const PirValueDef *cvd = &fn->values.data[cv];
    if (cvd->def_inst == PIR_INVALID_ID || cvd->def_block != bid) return false;
    const PirInst *cmp = &fn->insts.data[cvd->def_inst];
    if (cmp->ty.kind != PIR_TYPE_VECTOR || cmp->ty.u.vec != vt || cmp->operand_count != 2u) {
        return false;
    }
    PirOperand d_op;
    bool neg_when_true = false;
    if (cmp->op == PIR_OP_CMP_LT_S || cmp->op == PIR_OP_CMP_LE_S) {
        if (isel_is_vec_zero_op(fn, &cmp->operands[1])) {
            d_op = cmp->operands[0]; neg_when_true = true;
        } else if (isel_is_vec_zero_op(fn, &cmp->operands[0])) {
            d_op = cmp->operands[1]; neg_when_true = false;
        } else {
            return false;
        }
    } else if (cmp->op == PIR_OP_CMP_GT_S || cmp->op == PIR_OP_CMP_GE_S) {
        if (isel_is_vec_zero_op(fn, &cmp->operands[1])) {
            d_op = cmp->operands[0]; neg_when_true = false;
        } else if (isel_is_vec_zero_op(fn, &cmp->operands[0])) {
            d_op = cmp->operands[1]; neg_when_true = true;
        } else {
            return false;
        }
    } else {
        return false;
    }
    if (d_op.kind != PIR_OPER_VAL || d_op.u.val >= fn->values.len) return false;
    const PirOperand *neg_op = neg_when_true ? &sel->operands[1] : &sel->operands[2];
    const PirOperand *pos_op = neg_when_true ? &sel->operands[2] : &sel->operands[1];
    if (pos_op->kind != PIR_OPER_VAL || pos_op->u.val != d_op.u.val) return false;
    if (neg_op->kind != PIR_OPER_VAL || neg_op->u.val >= fn->values.len) return false;
    if (val_uses[neg_op->u.val] != 1u) return false;
    const PirValueDef *nvd = &fn->values.data[neg_op->u.val];
    if (nvd->def_inst == PIR_INVALID_ID || nvd->def_block != bid) return false;
    const PirInst *neg = &fn->insts.data[nvd->def_inst];
    if (neg->op != PIR_OP_SUB || neg->operand_count != 2u ||
        !pir_type_eq(neg->ty, sel->ty) ||
        (neg->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        !isel_is_vec_zero_op(fn, &neg->operands[0]) ||
        neg->operands[1].kind != PIR_OPER_VAL ||
        neg->operands[1].u.val != d_op.u.val) {
        return false;
    }
    *out_cmp_id = cvd->def_inst;
    *out_neg_id = nvd->def_inst;
    *out_d      = d_op;
    return true;
}

bool pir_isel_try_match_vec_u8_sad(const PirFunction *fn, const uint32_t *val_uses,
                                   PirBlockId bid, const PirOperand *d_op,
                                   PirInstId *out_sub_id, PirInstId *out_za_id,
                                   PirInstId *out_zb_id, PirOperand *out_a8,
                                   PirOperand *out_b8) {
    if (d_op->kind != PIR_OPER_VAL || d_op->u.val >= fn->values.len) return false;
    if (val_uses[d_op->u.val] != 3u) return false; /* cmp + neg + sel */
    const PirValueDef *dvd = &fn->values.data[d_op->u.val];
    if (dvd->def_inst == PIR_INVALID_ID || dvd->def_block != bid) return false;
    const PirInst *sub = &fn->insts.data[dvd->def_inst];
    if (sub->op != PIR_OP_SUB || sub->operand_count != 2u ||
        sub->ty.kind != PIR_TYPE_VECTOR || sub->ty.u.vec != PIR_VEC_V8I16 ||
        (sub->flags & (PIR_FLAG_TRAP_S | PIR_FLAG_TRAP_U)) != 0u ||
        sub->operands[0].kind != PIR_OPER_VAL || sub->operands[1].kind != PIR_OPER_VAL) {
        return false;
    }
    PirValueId za_v = sub->operands[0].u.val;
    PirValueId zb_v = sub->operands[1].u.val;
    if (za_v == zb_v || za_v >= fn->values.len || zb_v >= fn->values.len) return false;
    if (val_uses[za_v] != 1u || val_uses[zb_v] != 1u) return false;
    const PirValueDef *zavd = &fn->values.data[za_v];
    const PirValueDef *zbvd = &fn->values.data[zb_v];
    if (zavd->def_inst == PIR_INVALID_ID || zavd->def_block != bid ||
        zbvd->def_inst == PIR_INVALID_ID || zbvd->def_block != bid) {
        return false;
    }
    const PirInst *za = &fn->insts.data[zavd->def_inst];
    const PirInst *zb = &fn->insts.data[zbvd->def_inst];
    if (za->op != PIR_OP_ZEXT || za->operand_count != 1u ||
        za->operands[0].type.kind != PIR_TYPE_VECTOR || za->operands[0].type.u.vec != PIR_VEC_V8I8 ||
        zb->op != PIR_OP_ZEXT || zb->operand_count != 1u ||
        zb->operands[0].type.kind != PIR_TYPE_VECTOR || zb->operands[0].type.u.vec != PIR_VEC_V8I8) {
        return false;
    }
    *out_sub_id = dvd->def_inst;
    *out_za_id  = zavd->def_inst;
    *out_zb_id  = zbvd->def_inst;
    *out_a8     = za->operands[0];
    *out_b8     = zb->operands[0];
    return true;
}

/* =========================================================================
 * Shared Cross-Block Constant ptr_add Chain Decomposition
 * ========================================================================= */

int64_t pir_isel_eval_ptr_add_imm(const PirInst *pa) {
    uint64_t raw = pir_isel_eval_imm_u64(&pa->operands[1]);
    if (pa->ty.kind == PIR_TYPE_SCALAR) {
        if (pa->ty.u.scalar == PIR_SCALAR_I16) {
            return (int64_t)(int16_t)(uint16_t)raw;
        }
        if (pa->ty.u.scalar == PIR_SCALAR_I32) {
            return (int64_t)(int32_t)(uint32_t)raw;
        }
    }
    return (int64_t)raw;
}

void pir_isel_trace_const_ptr_chain(const PirFunction *fn,
                                    const PirValueId *val_alias,
                                    const PirInstId *val_def_inst,
                                    PirValueId ptr_val,
                                    int64_t min_disp, int64_t max_disp,
                                    PirIselPtrStopFn stop_at,
                                    PirIselDispFitsFn fits_fn,
                                    void *user,
                                    PirIselConstPtrChain *out) {
    memset(out, 0, sizeof(*out));
    uint32_t nv = fn->values.len;
    PirValueId cur = isel_canon_val(val_alias, nv, ptr_val);
    out->base_val = cur;
    out->disp     = 0;
    out->steps    = 0u;

    PirInstId raw_iids[PIR_ISEL_PTR_CHAIN_MAX];
    int64_t   acc = 0;
    uint32_t  n   = 0u;

    while (n < PIR_ISEL_PTR_CHAIN_MAX && cur < nv) {
        if (stop_at && stop_at(cur, user)) break;
        PirInstId did = val_def_inst ? val_def_inst[cur] : fn->values.data[cur].def_inst;
        if (did == PIR_INVALID_ID || did >= fn->insts.len) break;
        const PirInst *pa = &fn->insts.data[did];
        if (pa->op != PIR_OP_PTR_ADD || pa->operand_count != 2u ||
            pa->operands[0].kind != PIR_OPER_VAL ||
            pa->operands[1].kind != PIR_OPER_IMM_INT) {
            break;
        }
        int64_t off = pir_isel_eval_ptr_add_imm(pa);
        if ((off > 0 && acc > INT64_MAX - off) || (off < 0 && acc < INT64_MIN - off)) {
            break;
        }
        int64_t next_disp = acc + off;
        PirValueId next_base = isel_canon_val(val_alias, nv, pa->operands[0].u.val);
        if (next_base >= nv || next_base == cur) break;

        raw_iids[n++] = did;
        acc = next_disp;
        cur = next_base;

        if (acc >= min_disp && acc <= max_disp && (!fits_fn || fits_fn(acc, user))) {
            out->base_val = cur;
            out->disp     = acc;
            out->steps    = n;
            for (uint32_t k = 0u; k < n; ++k) {
                out->chain_iids[k] = raw_iids[k];
            }
        }
    }
}

/* =========================================================================
 * Shared Shifted-Operand & Bitwise-Complement ALU Fusion Matchers
 * ========================================================================= */

static bool isel_fusion_state_ok(PirInstId iid, const uint8_t *inst_fused,
                                 const uint8_t *is_fusion_root, bool check_fused) {
    if (check_fused) {
        return !inst_fused || inst_fused[iid] != 0u;
    }
    if (inst_fused && inst_fused[iid] != 0u) return false;
    if (is_fusion_root && is_fusion_root[iid] != 0u) return false;
    return true;
}

bool pir_isel_match_bitnot_operand(const PirFunction *fn,
                                   const uint32_t *val_uses,
                                   const uint8_t *inst_fused,
                                   const uint8_t *is_fusion_root,
                                   bool check_fused,
                                   PirBlockId bid,
                                   const PirOperand *op,
                                   PirType expected_ty,
                                   PirInstId *out_not_iid,
                                   PirOperand *out_src) {
    if (!fn || !op || op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return false;
    PirValueId v = op->u.val;
    if (val_uses && val_uses[v] != 1u) return false;
    const PirValueDef *vd = &fn->values.data[v];
    if (vd->def_inst == PIR_INVALID_ID || vd->def_block != bid) return false;
    PirInstId nid = vd->def_inst;
    if (!isel_fusion_state_ok(nid, inst_fused, is_fusion_root, check_fused)) return false;

    const PirInst *ins = &fn->insts.data[nid];
    if (!pir_type_eq(ins->ty, expected_ty) || ins->ty.kind != PIR_TYPE_SCALAR) return false;
    uint8_t wb = isel_scalar_bytes(ins->ty, 0u);
    if (wb != 1u && wb != 2u && wb != 4u && wb != 8u) return false;
    uint64_t mask = (wb == 8u) ? UINT64_MAX : ((UINT64_C(1) << (wb * 8u)) - 1u);

    if (ins->op == PIR_OP_NOT && ins->operand_count == 1u &&
        ins->operands[0].kind == PIR_OPER_VAL) {
        if (out_not_iid) *out_not_iid = nid;
        if (out_src)     *out_src     = ins->operands[0];
        return true;
    }
    if (ins->op == PIR_OP_XOR && ins->operand_count == 2u) {
        uint64_t kv = 0u;
        if (ins->operands[0].kind == PIR_OPER_VAL &&
            isel_eval_const_u64_fn(fn, NULL, &ins->operands[1], &kv) &&
            (kv & mask) == mask) {
            if (out_not_iid) *out_not_iid = nid;
            if (out_src)     *out_src     = ins->operands[0];
            return true;
        }
        if (ins->operands[1].kind == PIR_OPER_VAL &&
            isel_eval_const_u64_fn(fn, NULL, &ins->operands[0], &kv) &&
            (kv & mask) == mask) {
            if (out_not_iid) *out_not_iid = nid;
            if (out_src)     *out_src     = ins->operands[1];
            return true;
        }
    }
    return false;
}

bool pir_isel_match_const_shift_operand(const PirFunction *fn,
                                        const uint32_t *val_uses,
                                        const uint8_t *inst_fused,
                                        const uint8_t *is_fusion_root,
                                        bool check_fused,
                                        PirBlockId bid,
                                        const PirOperand *op,
                                        PirType expected_ty,
                                        uint32_t max_uses,
                                        uint32_t allowed_mask,
                                        PirIselShiftMatch *out) {
    if (!fn || !op || op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return false;
    PirValueId v = op->u.val;
    if (val_uses && (val_uses[v] == 0u || val_uses[v] > max_uses)) return false;
    const PirValueDef *vd = &fn->values.data[v];
    if (vd->def_inst == PIR_INVALID_ID || vd->def_block != bid) return false;
    PirInstId sid = vd->def_inst;
    if (!isel_fusion_state_ok(sid, inst_fused, is_fusion_root, check_fused)) return false;

    const PirInst *sh = &fn->insts.data[sid];
    if (!pir_type_eq(sh->ty, expected_ty) || sh->ty.kind != PIR_TYPE_SCALAR) return false;
    if ((sh->flags & PIR_FLAG_TRAP) != 0u || sh->operand_count != 2u) return false;
    if (sh->operands[0].kind != PIR_OPER_VAL) return false;

    uint8_t wb = isel_scalar_bytes(sh->ty, 0u);
    if (wb != 1u && wb != 2u && wb != 4u && wb != 8u) return false;
    uint32_t bits = (uint32_t)wb * 8u;

    uint64_t raw_amt = 0u;
    if (!isel_eval_const_u64_fn(fn, NULL, &sh->operands[1], &raw_amt)) return false;
    uint32_t amt = (uint32_t)(raw_amt & (uint64_t)(bits - 1u));

    PirIselShiftKind kind = PIR_ISEL_SHIFT_NONE;
    switch ((unsigned)sh->op) {
        case PIR_OP_SHL:
            if ((allowed_mask & PIR_ISEL_SH_LSL) != 0u) kind = PIR_ISEL_SHIFT_LSL;
            break;
        case PIR_OP_SHR:
            if ((allowed_mask & PIR_ISEL_SH_LSR) != 0u) kind = PIR_ISEL_SHIFT_LSR;
            break;
        case PIR_OP_SAR:
            if ((allowed_mask & PIR_ISEL_SH_ASR) != 0u) kind = PIR_ISEL_SHIFT_ASR;
            break;
        case PIR_OP_ROTR:
            if ((allowed_mask & PIR_ISEL_SH_ROR) != 0u) kind = PIR_ISEL_SHIFT_ROR;
            break;
        case PIR_OP_ROTL:
            if ((allowed_mask & PIR_ISEL_SH_ROR) != 0u) {
                kind = PIR_ISEL_SHIFT_ROR;
                amt = (bits - amt) & (bits - 1u);
            }
            break;
        default:
            return false;
    }
    if (kind == PIR_ISEL_SHIFT_NONE || amt < 1u || amt >= bits) return false;

    if (out) {
        out->kind      = kind;
        out->amount    = (uint8_t)amt;
        out->shift_iid = sid;
        out->src_op    = sh->operands[0];
    }
    return true;
}

bool pir_isel_match_disjoint_shift_or(const PirFunction *fn,
                                      const uint32_t *val_uses,
                                      const uint8_t *inst_fused,
                                      const uint8_t *is_fusion_root,
                                      bool check_fused,
                                      PirBlockId bid,
                                      const PirOperand *op,
                                      PirType expected_ty,
                                      PirIselDisjointOrMatch *out) {
    if (!fn || !op || op->kind != PIR_OPER_VAL || op->u.val >= fn->values.len) return false;
    PirValueId ov = op->u.val;
    if (val_uses && val_uses[ov] != 1u) return false;
    const PirValueDef *ovd = &fn->values.data[ov];
    if (ovd->def_inst == PIR_INVALID_ID || ovd->def_block != bid) return false;
    PirInstId oid = ovd->def_inst;
    if (!isel_fusion_state_ok(oid, inst_fused, is_fusion_root, check_fused)) return false;

    const PirInst *oi = &fn->insts.data[oid];
    if (oi->op != PIR_OP_OR || oi->operand_count != 2u || !pir_type_eq(oi->ty, expected_ty) ||
        oi->ty.kind != PIR_TYPE_SCALAR) {
        return false;
    }
    uint8_t wb = isel_scalar_bytes(oi->ty, 0u);
    if (wb != 4u && wb != 8u) return false;
    uint32_t bits = (uint32_t)wb * 8u;

    PirIselShiftMatch m0, m1;
    bool ok_rl = pir_isel_match_const_shift_operand(fn, val_uses, inst_fused, is_fusion_root,
                                                    check_fused, bid, &oi->operands[0], expected_ty,
                                                    1u, PIR_ISEL_SH_LSR, &m0) &&
                 pir_isel_match_const_shift_operand(fn, val_uses, inst_fused, is_fusion_root,
                                                    check_fused, bid, &oi->operands[1], expected_ty,
                                                    1u, PIR_ISEL_SH_LSL, &m1);
    if (!ok_rl) {
        bool ok_lr = pir_isel_match_const_shift_operand(fn, val_uses, inst_fused, is_fusion_root,
                                                        check_fused, bid, &oi->operands[0], expected_ty,
                                                        1u, PIR_ISEL_SH_LSL, &m1) &&
                     pir_isel_match_const_shift_operand(fn, val_uses, inst_fused, is_fusion_root,
                                                        check_fused, bid, &oi->operands[1], expected_ty,
                                                        1u, PIR_ISEL_SH_LSR, &m0);
        if (!ok_lr) return false;
    }
    if (m0.shift_iid == m1.shift_iid) return false;
    /* Disjoint bit ranges: shr(u, k) occupies [0, bits-1-k] and shl(v, m) occupies [m, bits-1],
     * disjoint iff m > bits-1-k <=> k + m >= bits. */
    if ((uint32_t)m0.amount + (uint32_t)m1.amount < bits) return false;

    if (out) {
        out->or_iid  = oid;
        out->shr_iid = m0.shift_iid;
        out->shl_iid = m1.shift_iid;
        out->shr_src = m0.src_op;
        out->shl_src = m1.src_op;
        out->shr_amt = m0.amount;
        out->shl_amt = m1.amount;
    }
    return true;
}

/* =========================================================================
 * Generalized Post-RA Machine Switch Dispatch Tail-Duplication
 * ========================================================================= */

typedef struct {
    uint32_t bid;
    uint32_t br_idx;
    uint32_t br_tgt_op;
    uint32_t slow_b;
    uint32_t n_insts;
    bool     invert;
} MirGuardStep;

static bool mir_parse_guard_block(const MFunc *mf, const PirMirTailDupOps *ops,
                                  const uint32_t *redir, uint32_t gb_id,
                                  uint32_t max_guard_insts,
                                  uint32_t *out_br_idx, uint32_t *out_tgt_op,
                                  uint32_t *out_r_br, uint32_t *out_r_fall,
                                  uint32_t *out_n_insts) {
    uint32_t nb = mf->blocks.len;
    if (gb_id == 0u || gb_id >= nb) return false;
    const MBlock *gb = &mf->blocks.data[gb_id];
    uint32_t non_nop[8];
    uint32_t nc = 0u;
    uint32_t lim = (max_guard_insts > 0u && max_guard_insts <= 6u) ? max_guard_insts : 6u;

    for (uint32_t j = 0u; j < gb->insts.len; ++j) {
        const MInst *ins = &gb->insts.data[j];
        if (ins->op == MI_NOP) continue;
        if (nc >= lim + 1u) return false;
        if (ins->is_call || ins->op == ops->op_switch_tbl) return false;
        if (ops->is_forbidden_guard && ops->is_forbidden_guard(ins)) return false;
        non_nop[nc++] = j;
    }
    if (nc == 0u || nc > lim + 1u) return false;

    uint32_t br_pos = nc - 1u;
    uint32_t fall_b = (gb_id + 1u < nb) ? (gb_id + 1u) : UINT32_MAX;
    if (nc >= 2u && gb->insts.data[non_nop[nc - 1u]].op == ops->op_jmp &&
        gb->insts.data[non_nop[nc - 1u]].op_count >= 1u &&
        gb->insts.data[non_nop[nc - 1u]].ops[0].kind == MOP_BLOCK) {
        fall_b = gb->insts.data[non_nop[nc - 1u]].ops[0].u.block_id;
        br_pos = nc - 2u;
    }
    if (br_pos + 1u > lim || fall_b >= nb) return false;

    for (uint32_t pi = 0u; pi < br_pos; ++pi) {
        const MInst *pins = &gb->insts.data[non_nop[pi]];
        uint32_t dummy = 0u;
        if (pins->op == ops->op_jmp) return false;
        if (ops->is_cond_br && ops->is_cond_br(pins, &dummy)) return false;
        if (ops->is_forbidden_disp && ops->is_forbidden_disp(pins)) return false;
    }

    const MInst *br = &gb->insts.data[non_nop[br_pos]];
    uint32_t tgt_op = 0u;
    if (!ops->is_cond_br || !ops->is_cond_br(br, &tgt_op)) return false;
    if (tgt_op >= br->op_count || br->ops[tgt_op].kind != MOP_BLOCK) return false;
    uint32_t br_tgt = br->ops[tgt_op].u.block_id;
    if (br_tgt >= nb) return false;

    *out_br_idx  = non_nop[br_pos];
    *out_tgt_op  = tgt_op;
    *out_r_br    = redir[br_tgt];
    *out_r_fall  = redir[fall_b];
    *out_n_insts = br_pos + 1u;
    return true;
}

static void mir_append_disp_chain(MFunc *mf, const PirMirTailDupOps *ops,
                                  uint32_t p, const MirGuardStep *guards,
                                  uint32_t n_guards, uint32_t disp_b) {
    MBlock *pb = &mf->blocks.data[p];
    for (uint32_t gi = 0u; gi < n_guards; ++gi) {
        const MBlock *gb = &mf->blocks.data[guards[gi].bid];
        for (uint32_t j = 0u; j < guards[gi].br_idx; ++j) {
            if (gb->insts.data[j].op != MI_NOP) {
                PIR_VEC_PUSH(&pb->insts, gb->insts.data[j]);
            }
        }
        MInst br_copy = gb->insts.data[guards[gi].br_idx];
        if (guards[gi].invert && ops->invert_cond_br) {
            ops->invert_cond_br(&br_copy);
        }
        br_copy.ops[guards[gi].br_tgt_op] = mop_block(guards[gi].slow_b);
        PIR_VEC_PUSH(&pb->insts, br_copy);
    }
    const MBlock *db = &mf->blocks.data[disp_b];
    for (uint32_t j = 0u; j < db->insts.len; ++j) {
        if (db->insts.data[j].op != MI_NOP) {
            PIR_VEC_PUSH(&pb->insts, db->insts.data[j]);
        }
    }
}

static void mir_classify_disp_inst(const MFunc *mf, const MInst *ins,
                                   bool *is_slot, bool *is_store, bool *is_load) {
    *is_slot  = false;
    *is_store = false;
    *is_load  = false;
    if (!mf || !mf->target || !ins || ins->op == MI_NOP) return;

    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_SLOT) {
            *is_slot = true;
            break;
        }
    }

    PirArch arch = mf->target->arch;
    if (arch == PIR_ARCH_ARM64) {
        uint8_t base_idx = 255u;
        if (ins->op == MI_A64_LDR || ins->op == MI_A64_LDR_REG) {
            *is_load = true;
            base_idx = 1u;
        } else if (ins->op == MI_A64_LDP) {
            *is_load = true;
            base_idx = 2u;
        } else if (ins->op == MI_A64_STR || ins->op == MI_A64_STR_REG) {
            *is_store = true;
            base_idx = 1u;
        } else if (ins->op == MI_A64_STP) {
            *is_store = true;
            base_idx = 2u;
        }
        if (base_idx < ins->op_count && ins->ops[base_idx].kind == MOP_PREG) {
            MPReg r = ins->ops[base_idx].u.preg;
            if (r == A64_SP || r == A64_FP_REG) *is_slot = true;
        }
    } else if (arch == PIR_ARCH_X86_64 || arch == PIR_ARCH_I386) {
        uint8_t base_idx = 255u;
        if (ins->op == MI_X64_MOV_RM || ins->op == MI_X64_MOV_RM_IDX ||
            ins->op == MI_X64_MOVX_RM || ins->op == MI_X64_MOVX_RM_IDX) {
            *is_load = true;
            base_idx = 1u;
        } else if (ins->op == MI_X64_MOV_MR || ins->op == MI_X64_MOV_MR_IDX ||
                   ins->op == MI_X64_MOV_MI || ins->op == MI_X64_MOV_MI_IDX ||
                   ins->op == MI_X64_MOVX_MR || ins->op == MI_X64_MOVX_MR_IDX) {
            *is_store = true;
            base_idx = 1u;
        }
        if (base_idx < ins->op_count && ins->ops[base_idx].kind == MOP_PREG) {
            MPReg r = ins->ops[base_idx].u.preg;
            if (r == X64_RSP || r == X64_RBP) *is_slot = true;
        }
    } else if (arch == PIR_ARCH_RV64 || arch == PIR_ARCH_RV32 || arch == PIR_ARCH_MIPS64) {
        if (ins->op == MI_RV32_LD || ins->op == MI_RV32_FLD) {
            *is_load = true;
        } else if (ins->op == MI_RV32_ST || ins->op == MI_RV32_FST) {
            *is_store = true;
        }
        if ((*is_load || *is_store) && ins->op_count >= 2u && ins->ops[1].kind == MOP_PREG) {
            MPReg r = ins->ops[1].u.preg;
            if (arch == PIR_ARCH_MIPS64) {
                if (r == MIPS_SP || r == MIPS_FP_REG) *is_slot = true;
            } else {
                if (r == RV32_SP || (!mf->omit_fp && r == RV32_S0)) *is_slot = true;
            }
        }
    } else if (arch == PIR_ARCH_PPC64) {
        if (ins->op == MI_PPC_LD || ins->op == MI_PPC_FLD) {
            *is_load = true;
        } else if (ins->op == MI_PPC_ST || ins->op == MI_PPC_FST) {
            *is_store = true;
        }
        if ((*is_load || *is_store) && ins->op_count >= 2u && ins->ops[1].kind == MOP_PREG) {
            MPReg r = ins->ops[1].u.preg;
            if (r == PPC_SP || r == PPC_FP_REG) *is_slot = true;
        }
    }
}

typedef struct {
    MPReg   base;
    int64_t disp;
    uint8_t width;
    bool    is_fp;
    bool    src_is_imm;
    MPReg   src_preg;
    int64_t src_imm;
} MirStlfEntry;

static bool mir_stlf_match_store(PirArch arch, uint8_t ptr_bytes, const MInst *ins,
                                 MirStlfEntry *out) {
    if (!ins || ins->is_volatile || ins->is_call || ins->addr_mode != MADDR_OFFSET ||
        ins->op_count != 3u) {
        return false;
    }
    if (ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) return false;

    memset(out, 0, sizeof(*out));
    out->base  = ins->ops[1].u.preg;
    out->disp  = ins->ops[2].u.imm;
    out->width = ins->width;

    if (arch == PIR_ARCH_ARM64) {
        if (ins->op != MI_A64_STR || ins->ops[0].kind != MOP_PREG) return false;
        MPReg src = ins->ops[0].u.preg;
        bool is_fp = a64_is_fp_preg(src);
        if (!is_fp && src >= 31u) return false; /* Never track XZR/SP as a GPR value */
        if (is_fp && !(ins->width == 4u || ins->width == 8u || ins->width == 16u)) return false;
        if (!is_fp && !(ins->width == 1u || ins->width == 2u ||
                        ins->width == 4u || ins->width == 8u)) {
            return false;
        }
        out->is_fp    = is_fp;
        out->src_preg = src;
        return true;
    }
    if (arch == PIR_ARCH_X86_64 || arch == PIR_ARCH_I386) {
        if (ins->op == MI_X64_MOV_MR && ins->ops[0].kind == MOP_PREG) {
            if (arch == PIR_ARCH_I386 && ins->width != 4u) return false;
            if (!(ins->width == 1u || ins->width == 2u ||
                  ins->width == 4u || ins->width == 8u)) {
                return false;
            }
            out->is_fp    = false;
            out->src_preg = ins->ops[0].u.preg;
            return true;
        }
        if (ins->op == MI_X64_MOV_MI && ins->ops[0].kind == MOP_IMM) {
            if (arch == PIR_ARCH_I386 && ins->width != 4u) return false;
            if (!(ins->width == 1u || ins->width == 2u ||
                  ins->width == 4u || ins->width == 8u)) {
                return false;
            }
            out->is_fp      = false;
            out->src_is_imm = true;
            out->src_imm    = ins->ops[0].u.imm;
            return true;
        }
        if (ins->op == MI_X64_MOVX_MR && ins->ops[0].kind == MOP_PREG && ins->width == 16u) {
            out->is_fp    = true;
            out->src_preg = ins->ops[0].u.preg;
            return true;
        }
        return false;
    }
    if (arch == PIR_ARCH_RV64 || arch == PIR_ARCH_RV32 || arch == PIR_ARCH_MIPS64) {
        if (ins->op == MI_RV32_ST && ins->ops[0].kind == MOP_PREG && ins->width == ptr_bytes) {
            out->is_fp    = false;
            out->src_preg = ins->ops[0].u.preg;
            return true;
        }
        if (ins->op == MI_RV32_FST && ins->ops[0].kind == MOP_PREG &&
            (ins->width == 4u || ins->width == 8u)) {
            out->is_fp    = true;
            out->src_preg = ins->ops[0].u.preg;
            return true;
        }
        return false;
    }
    if (arch == PIR_ARCH_PPC64) {
        if (out->base == PPC_R0) return false;
        if (ins->op == MI_PPC_ST && ins->ops[0].kind == MOP_PREG && ins->width == 8u) {
            out->is_fp    = false;
            out->src_preg = ins->ops[0].u.preg;
            return true;
        }
        if (ins->op == MI_PPC_FST && ins->ops[0].kind == MOP_PREG && ins->width == 8u) {
            out->is_fp    = true;
            out->src_preg = ins->ops[0].u.preg;
            return true;
        }
        return false;
    }
    return false;
}

static bool mir_stlf_is_mem_write_or_barrier(const MInst *ins) {
    if (!ins || ins->op == MI_NOP) return false;
    if (ins->is_call || ins->is_volatile || ins->addr_mode != MADDR_OFFSET) return true;
    MOpcode op = ins->op;
    return op == MI_PCOPY || op == MI_STORE_SLOT || op == MI_STORE_OUTARG ||
           op == MI_COPY_OUTARG_MEM || op == MI_VA_START ||
           op == MI_CALL_ADJ_DOWN || op == MI_CALL_ADJ_UP ||
           op == MI_VEC_ST || op == MI_VEC_ABI_COPY ||
           op == MI_A64_STR || op == MI_A64_STR_REG || op == MI_A64_STP ||
           op == MI_A64_STLR || op == MI_A64_DMB ||
           op == MI_A64_ATOMIC_RMW || op == MI_A64_ATOMIC_CAS ||
           op == MI_A64_BL || op == MI_A64_BLR ||
           op == MI_A64_TLS_ADDR || op == MI_A64_MOV_SP ||
           op == MI_X64_MOV_MR || op == MI_X64_MOV_MR_IDX ||
           op == MI_X64_MOVBE_MR || op == MI_X64_MOVBE_MR_IDX ||
           op == MI_X64_MOV_MI || op == MI_X64_MOV_MI_IDX ||
           op == MI_X64_PUSH || op == MI_X64_POP || op == MI_X64_MOV_RSP ||
           op == MI_X64_ALU_MI || op == MI_X64_MFENCE ||
           op == MI_X64_ATOMIC_RMW || op == MI_X64_ATOMIC_CAS ||
           op == MI_X64_MOVX_MR || op == MI_X64_MOVX_MR_IDX ||
           op == MI_X64_CALL || op == MI_X64_CALL_IND || op == MI_X64_TLS_ADDR ||
           op == MI_RV32_ST || op == MI_RV32_FST || op == MI_RV32_FENCE ||
           op == MI_RV32_ATOMIC_RMW || op == MI_RV32_ATOMIC_CAS ||
           op == MI_RV32_CALL || op == MI_RV32_CALL_IND ||
           op == MI_RV32_TLS_ADDR || op == MI_RV32_MOV_SP ||
           op == MI_PPC_ST || op == MI_PPC_STWU || op == MI_PPC_FST ||
           op == MI_PPC_SYNC || op == MI_PPC_ATOMIC_RMW || op == MI_PPC_ATOMIC_CAS ||
           op == MI_PPC_CALL || op == MI_PPC_CALL_IND ||
           op == MI_PPC_TLS_ADDR || op == MI_PPC_MOV_SP;
}

static void mir_stlf_evict_reg(MirStlfEntry *entries, uint32_t *n_ent, MPReg reg) {
    uint32_t w = 0u;
    for (uint32_t i = 0u; i < *n_ent; ++i) {
        if (entries[i].base == reg || (!entries[i].src_is_imm && entries[i].src_preg == reg)) {
            continue;
        }
        if (w != i) entries[w] = entries[i];
        w++;
    }
    *n_ent = w;
}

static bool mir_stlf_ranges_overlap(int64_t a_disp, uint8_t a_w, int64_t b_disp, uint8_t b_w) {
    int64_t a_end = a_disp + (int64_t)a_w;
    int64_t b_end = b_disp + (int64_t)b_w;
    return a_disp < b_end && b_disp < a_end;
}

static bool mir_stlf_try_forward_load(PirArch arch, uint8_t ptr_bytes, MInst *ins,
                                      const MirStlfEntry *entries, uint32_t n_ent,
                                      bool *out_became_nop) {
    *out_became_nop = false;
    if (n_ent == 0u || !ins || ins->is_volatile || ins->is_call ||
        ins->addr_mode != MADDR_OFFSET || ins->op_count != 3u) {
        return false;
    }
    if (ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
        ins->ops[2].kind != MOP_IMM) {
        return false;
    }

    bool is_load = false;
    bool is_fp   = false;
    MPReg dst    = ins->ops[0].u.preg;
    MPReg base   = ins->ops[1].u.preg;
    int64_t disp = ins->ops[2].u.imm;
    uint8_t w    = ins->width;

    if (arch == PIR_ARCH_ARM64) {
        if (ins->op == MI_A64_LDR) {
            is_load = true;
            is_fp   = a64_is_fp_preg(dst);
            if (!is_fp && dst >= 31u) return false;
        }
    } else if (arch == PIR_ARCH_X86_64 || arch == PIR_ARCH_I386) {
        if (ins->op == MI_X64_MOV_RM) {
            is_load = true;
            is_fp   = false;
        } else if (ins->op == MI_X64_MOVX_RM && w == 16u) {
            is_load = true;
            is_fp   = true;
        }
    } else if (arch == PIR_ARCH_RV64 || arch == PIR_ARCH_RV32 || arch == PIR_ARCH_MIPS64) {
        if (ins->op == MI_RV32_LD && w == ptr_bytes) {
            is_load = true;
            is_fp   = false;
        } else if (ins->op == MI_RV32_FLD && (w == 4u || w == 8u)) {
            is_load = true;
            is_fp   = true;
        }
    } else if (arch == PIR_ARCH_PPC64) {
        if (base == PPC_R0) return false;
        if (ins->op == MI_PPC_LD && w == 8u) {
            is_load = true;
            is_fp   = false;
        } else if (ins->op == MI_PPC_FLD && w == 8u) {
            is_load = true;
            is_fp   = true;
        }
    }
    if (!is_load) return false;

    const MirStlfEntry *hit = NULL;
    for (uint32_t i = n_ent; i-- > 0u; ) {
        if (entries[i].base == base && entries[i].disp == disp &&
            entries[i].width == w && entries[i].is_fp == is_fp) {
            hit = &entries[i];
            break;
        }
    }
    if (!hit) return false;

    uint32_t loc = ins->loc_idx;
    if (arch == PIR_ARCH_ARM64) {
        MPReg src = hit->src_preg;
        if (is_fp) {
            if (dst == src) {
                *ins = minst_make(MI_NOP, 0u, loc);
                *out_became_nop = true;
                return true;
            }
            *ins = minst_make_2(MI_A64_FMOV_RR, w, loc, mop_preg_def(dst), mop_preg_use(src));
            return true;
        }
        if (w == 8u) {
            if (dst == src) {
                *ins = minst_make(MI_NOP, 0u, loc);
                *out_became_nop = true;
                return true;
            }
            *ins = minst_make_2(MI_A64_MOV_RR, 8u, loc, mop_preg_def(dst), mop_preg_use(src));
            return true;
        }
        if (w == 4u) {
            if (ins->is_signed) {
                *ins = minst_make_2(MI_A64_SXTW, 8u, loc, mop_preg_def(dst), mop_preg_use(src));
            } else {
                *ins = minst_make_2(MI_A64_MOV_RR, 4u, loc, mop_preg_def(dst), mop_preg_use(src));
            }
            return true;
        }
        if (!ins->is_signed && (w == 1u || w == 2u)) {
            *ins = minst_make_2((w == 1u) ? MI_A64_UXTB : MI_A64_UXTH, 4u, loc,
                                mop_preg_def(dst), mop_preg_use(src));
            return true;
        }
        return false;
    }

    if (arch == PIR_ARCH_X86_64) {
        if (is_fp) {
            MPReg src = hit->src_preg;
            if (dst == src) {
                *ins = minst_make(MI_NOP, 0u, loc);
                *out_became_nop = true;
                return true;
            }
            *ins = minst_make_2(MI_X64_MOVX_RR, 16u, loc, mop_preg_def(dst), mop_preg_use(src));
            return true;
        }
        if (!hit->src_is_imm) {
            MPReg src = hit->src_preg;
            if (w == 8u) {
                if (dst == src) {
                    *ins = minst_make(MI_NOP, 0u, loc);
                    *out_became_nop = true;
                    return true;
                }
                *ins = minst_make_2(MI_X64_MOV_RR, 8u, loc, mop_preg_def(dst), mop_preg_use(src));
                return true;
            }
            if (w == 4u) {
                if (ins->is_signed && ins->aux_lane2 == 8u) {
                    MInst rep = minst_make_2(MI_X64_MOVSX, 8u, loc,
                                             mop_preg_def(dst), mop_preg_use(src));
                    rep.aux_width = 4u;
                    *ins = rep;
                } else {
                    *ins = minst_make_2(MI_X64_MOV_RR, 4u, loc,
                                        mop_preg_def(dst), mop_preg_use(src));
                }
                return true;
            }
            if (w == 1u || w == 2u) {
                if (!ins->is_signed) {
                    MInst rep = minst_make_2(MI_X64_MOVZX, 4u, loc,
                                             mop_preg_def(dst), mop_preg_use(src));
                    rep.aux_width = w;
                    *ins = rep;
                } else {
                    uint8_t dw = (ins->aux_lane2 == 8u) ? 8u : 4u;
                    MInst rep = minst_make_2(MI_X64_MOVSX, dw, loc,
                                             mop_preg_def(dst), mop_preg_use(src));
                    rep.aux_width = w;
                    *ins = rep;
                }
                return true;
            }
            return false;
        }
        /* Immediate store -> register load: use aux_id=0 so EFLAGS is never clobbered. */
        int64_t val = 0;
        uint8_t rw = 4u;
        if (w == 8u) {
            val = (int64_t)(int32_t)hit->src_imm;
            rw  = 8u;
        } else if (w == 4u) {
            if (ins->is_signed && ins->aux_lane2 == 8u) {
                val = (int64_t)(int32_t)hit->src_imm;
                rw  = 8u;
            } else {
                val = (int64_t)(uint32_t)hit->src_imm;
                rw  = 4u;
            }
        } else if (w == 2u) {
            if (ins->is_signed) {
                val = (int64_t)(int16_t)hit->src_imm;
                rw  = (ins->aux_lane2 == 8u) ? 8u : 4u;
            } else {
                val = (int64_t)(uint16_t)hit->src_imm;
                rw  = 4u;
            }
        } else if (w == 1u) {
            if (ins->is_signed) {
                val = (int64_t)(int8_t)hit->src_imm;
                rw  = (ins->aux_lane2 == 8u) ? 8u : 4u;
            } else {
                val = (int64_t)(uint8_t)hit->src_imm;
                rw  = 4u;
            }
        } else {
            return false;
        }
        *ins = minst_make_2(MI_X64_MOV_RI, rw, loc, mop_preg_def(dst), mop_imm(val));
        return true;
    }

    if (arch == PIR_ARCH_I386) {
        if (is_fp) {
            MPReg src = hit->src_preg;
            if (dst == src) {
                *ins = minst_make(MI_NOP, 0u, loc);
                *out_became_nop = true;
                return true;
            }
            *ins = minst_make_2(MI_X64_MOVX_RR, 16u, loc, mop_preg_def(dst), mop_preg_use(src));
            return true;
        }
        if (w != 4u) return false;
        if (!hit->src_is_imm) {
            MPReg src = hit->src_preg;
            if (dst == src) {
                *ins = minst_make(MI_NOP, 0u, loc);
                *out_became_nop = true;
                return true;
            }
            *ins = minst_make_2(MI_X64_MOV_RR, 4u, loc, mop_preg_def(dst), mop_preg_use(src));
            return true;
        }
        *ins = minst_make_2(MI_X64_MOV_RI, 4u, loc, mop_preg_def(dst),
                            mop_imm((int64_t)(uint32_t)hit->src_imm));
        return true;
    }

    if (arch == PIR_ARCH_RV64 || arch == PIR_ARCH_RV32 || arch == PIR_ARCH_MIPS64) {
        MPReg src = hit->src_preg;
        if (dst == src) {
            *ins = minst_make(MI_NOP, 0u, loc);
            *out_became_nop = true;
            return true;
        }
        *ins = minst_make_2(is_fp ? MI_RV32_FMV_RR : MI_RV32_MV, w, loc,
                            mop_preg_def(dst), mop_preg_use(src));
        return true;
    }

    if (arch == PIR_ARCH_PPC64) {
        MPReg src = hit->src_preg;
        if (dst == src) {
            *ins = minst_make(MI_NOP, 0u, loc);
            *out_became_nop = true;
            return true;
        }
        *ins = minst_make_2(is_fp ? MI_PPC_FMR : MI_PPC_MR, 8u, loc,
                            mop_preg_def(dst), mop_preg_use(src));
        return true;
    }

    return false;
}

/* Lean O(block_len) post-taildup same-block store-to-load forwarding peephole.
 * Runs only on a newly merged tail-duplicated block to eliminate STLF stalls exposed
 * across the old predecessor -> duplicated dispatch boundary. */
static void mir_post_taildup_stlf_block(MFunc *mf, uint32_t blk_id, uint32_t tail_start) {
    if (!mf || !mf->target || blk_id >= mf->blocks.len) return;
    PirArch arch = mf->target->arch;
    uint8_t ptr_bytes = mf->target->ptr_bytes;
    MBlock *blk = &mf->blocks.data[blk_id];
    if (tail_start >= blk->insts.len) return;

    MirStlfEntry entries[8];
    uint32_t n_ent = 0u;
    bool any_nop = false;

    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        MInst *ins = &blk->insts.data[j];
        if (ins->op == MI_NOP) continue;

        MirStlfEntry st;
        if (mir_stlf_match_store(arch, ptr_bytes, ins, &st)) {
            /* Keep non-overlapping stores with the same base; conservatively evict any
             * different-base store (may alias) or overlapping same-base store. */
            uint32_t w = 0u;
            for (uint32_t i = 0u; i < n_ent; ++i) {
                if (entries[i].base == st.base &&
                    !mir_stlf_ranges_overlap(entries[i].disp, entries[i].width,
                                             st.disp, st.width)) {
                    if (w != i) entries[w] = entries[i];
                    w++;
                }
            }
            n_ent = w;
            if (n_ent == 8u) {
                memmove(&entries[0], &entries[1], 7u * sizeof(MirStlfEntry));
                n_ent = 7u;
            }
            entries[n_ent++] = st;
            continue;
        }

        if (mir_stlf_is_mem_write_or_barrier(ins)) {
            n_ent = 0u;
            continue;
        }

        if (j >= tail_start && n_ent > 0u) {
            bool became_nop = false;
            if (mir_stlf_try_forward_load(arch, ptr_bytes, ins, entries, n_ent, &became_nop)) {
                if (became_nop) {
                    any_nop = true;
                    continue;
                }
            }
        }

        /* Evict tracked stores whose base or value register is overwritten. */
        if (n_ent > 0u) {
            for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
                if (ins->ops[oi].kind == MOP_PREG && ins->ops[oi].is_def) {
                    mir_stlf_evict_reg(entries, &n_ent, ins->ops[oi].u.preg);
                    if (n_ent == 0u) break;
                }
            }
            if (n_ent > 0u &&
                (ins->op == MI_X64_MUL_1 || ins->op == MI_X64_IMUL_1 ||
                 ins->op == MI_X64_CQO || ins->op == MI_X64_IDIV || ins->op == MI_X64_DIV)) {
                mir_stlf_evict_reg(entries, &n_ent, X64_RAX);
                mir_stlf_evict_reg(entries, &n_ent, X64_RDX);
            }
        }
    }

    if (any_nop) {
        uint32_t w = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op != MI_NOP) {
                if (w != j) blk->insts.data[w] = blk->insts.data[j];
                w++;
            }
        }
        blk->insts.len = w;
    }
}

static uint32_t mir_est_inst_weight(PirArch arch, const PirMirTailDupOps *ops, const MInst *ins) {
    if (!ins || ins->op == MI_NOP) return 0u;
    if (ins->op == ops->op_switch_tbl) return (arch == PIR_ARCH_ARM64) ? 10u : 6u;
    if (arch == PIR_ARCH_ARM64) {
        if (ins->op == MI_A64_ATOMIC_CAS) return 10u;
        if (ins->op == MI_A64_ATOMIC_RMW || ins->op == MI_A64_TLS_ADDR) return 6u;
        if (ins->op == MI_A64_SYM_ADDR || ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ) {
            return 2u;
        }
        if (ins->op == MI_A64_MOV_SP && (ins->aux_id == 2u || ins->aux_id == 3u)) return 14u;
    }
    return 1u;
}

void pir_mir_tail_dup_switches(MFunc *mf, const PirMirTailDupOps *ops) {
    if (!mf || !ops || mf->jtables.len == 0u || mf->blocks.len < 3u) return;
    if (!mf->target || !pir_target_has_shared_jtable(mf->target)) return;

    const uint32_t MIN_UNIQ_CASE_TGTS   = 12u;
    const uint32_t LARGE_VM_UNIQ_TGTS   = 16u;
    const uint32_t MAX_JT_ENTRIES       = 256u;
    const uint32_t MAX_FUNC_MED_CAP     = 640u;
    const uint32_t MAX_SITES_MED_SWITCH = 64u;
    const uint32_t MAX_SITES_LARGE_VM   = 256u;

    uint32_t nb = mf->blocks.len;
    uint32_t max_disp  = ops->max_disp_insts  ? ops->max_disp_insts  : 16u;
    uint32_t max_guard = ops->max_guard_insts ? ops->max_guard_insts : 6u;
    uint32_t max_func  = ops->max_func_cloned_insts
                       ? ops->max_func_cloned_insts
                       : ((mf->target->ptr_bytes >= 8u) ? 2400u : 1024u);

    bool     *is_disp      = (bool *)calloc(nb, sizeof(bool));
    uint32_t *disp_cnt     = (uint32_t *)calloc(nb, sizeof(uint32_t));
    uint32_t *disp_slots   = (uint32_t *)calloc(nb, sizeof(uint32_t));
    uint32_t *disp_stores  = (uint32_t *)calloc(nb, sizeof(uint32_t));
    uint32_t *disp_loads   = (uint32_t *)calloc(nb, sizeof(uint32_t));
    uint32_t *disp_jt      = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *redir        = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint32_t *jt_refs      = (uint32_t *)calloc(mf->jtables.len, sizeof(uint32_t));
    uint32_t *jt_uniq      = (uint32_t *)calloc(mf->jtables.len, sizeof(uint32_t));
    uint32_t *seen_stamp   = (uint32_t *)calloc(nb, sizeof(uint32_t));
    /* blk_jt_owner[b]: UINT32_MAX if not a direct jump-table target, jid if targeted
     * only by jtable jid, or UINT32_MAX-1 if targeted by multiple distinct jtables. */
    uint32_t *blk_jt_owner = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!is_disp || !disp_cnt || !disp_slots || !disp_stores || !disp_loads ||
        !disp_jt || !redir || !jt_refs || !jt_uniq || !seen_stamp || !blk_jt_owner) {
        abort();
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        disp_jt[b]      = UINT32_MAX;
        blk_jt_owner[b] = UINT32_MAX;
    }

    /* Resolve empty fallthrough & single-jump trampoline blocks (up to 4 hops). */
    for (uint32_t b = 0u; b < nb; ++b) {
        uint32_t rb = b;
        for (uint32_t hop = 0u; hop < 4u && rb < nb; ++hop) {
            const MBlock *mb = &mf->blocks.data[rb];
            uint32_t nn = 0u;
            const MInst *only = NULL;
            for (uint32_t j = 0u; j < mb->insts.len; ++j) {
                if (mb->insts.data[j].op != MI_NOP) { nn++; only = &mb->insts.data[j]; }
            }
            if (nn == 0u && rb + 1u < nb) { rb = rb + 1u; continue; }
            if (nn == 1u && only->op == ops->op_jmp && only->op_count >= 1u &&
                only->ops[0].kind == MOP_BLOCK) {
                rb = only->ops[0].u.block_id;
                continue;
            }
            break;
        }
        redir[b] = rb;
    }

    uint32_t stamp = 0u;
    uint32_t num_disp_jts = 0u;
    for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
        const MJTable *jt = &mf->jtables.data[j];
        uint32_t def_r = (jt->default_blk < nb) ? redir[jt->default_blk] : UINT32_MAX;
        uint32_t uniq = 0u;
        stamp++;
        for (uint32_t e = 0u; e < jt->num_entries; ++e) {
            uint32_t tb = jt->targets[e];
            if (tb < nb) {
                if (blk_jt_owner[tb] == UINT32_MAX) blk_jt_owner[tb] = j;
                else if (blk_jt_owner[tb] != j)     blk_jt_owner[tb] = UINT32_MAX - 1u;
                uint32_t rb = redir[tb];
                if (rb < nb && rb != def_r && seen_stamp[rb] != stamp) {
                    seen_stamp[rb] = stamp;
                    uniq++;
                }
            }
        }
        jt_uniq[j] = uniq;
        if (uniq >= MIN_UNIQ_CASE_TGTS) num_disp_jts++;
    }

    uint32_t base_func_insts = 0u;
    uint32_t est_base_insts  = 0u;
    for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
        est_base_insts += mf->jtables.data[j].num_entries + 1u;
    }
    for (uint32_t d = 0u; d < nb; ++d) {
        const MBlock *db = &mf->blocks.data[d];
        uint32_t cnt = 0u;
        uint32_t n_slot = 0u, n_store = 0u, n_load = 0u;
        bool ok = (d > 0u);
        MOpcode last_op = MI_NOP;
        uint32_t sw_jtid = UINT32_MAX;
        for (uint32_t j = 0u; j < db->insts.len; ++j) {
            const MInst *ins = &db->insts.data[j];
            if (ins->op == MI_NOP) continue;
            base_func_insts++;
            est_base_insts += mir_est_inst_weight(mf->target->arch, ops, ins);
            if (ins->op == ops->op_switch_tbl) {
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_JTABLE && ins->ops[k].u.jtable_id < mf->jtables.len) {
                        sw_jtid = ins->ops[k].u.jtable_id;
                        jt_refs[sw_jtid]++;
                        break;
                    }
                }
            }
            if (!ok) continue;
            cnt++;
            last_op = ins->op;
            bool is_slot = false, is_store = false, is_load = false;
            mir_classify_disp_inst(mf, ins, &is_slot, &is_store, &is_load);
            if (is_slot)  n_slot++;
            if (is_store) n_store++;
            if (is_load)  n_load++;
            uint32_t dummy = 0u;
            if (ins->is_call || ins->op == ops->op_jmp ||
                (ops->is_cond_br && ops->is_cond_br(ins, &dummy)) ||
                (ops->is_forbidden_disp && ops->is_forbidden_disp(ins))) {
                ok = false;
                continue;
            }
            if (ins->op == ops->op_switch_tbl) {
                for (uint32_t t = j + 1u; t < db->insts.len; ++t) {
                    if (db->insts.data[t].op != MI_NOP) { ok = false; break; }
                }
            }
        }
        if (ok && cnt >= 1u && cnt <= max_disp && last_op == ops->op_switch_tbl &&
            sw_jtid < mf->jtables.len && jt_uniq[sw_jtid] >= MIN_UNIQ_CASE_TGTS) {
            is_disp[d]     = true;
            disp_cnt[d]    = cnt;
            disp_slots[d]  = n_slot;
            disp_stores[d] = n_store;
            disp_loads[d]  = n_load;
            disp_jt[d]     = sw_jtid;
        }
    }

    /* Pre-scan all blocks p = 0..nb-1 ONCE into CSR buckets indexed by resolved target_b.
     * Strictly restrict to unconditional `jmp` backedges (no conditional-branch inversion). */
    typedef struct {
        uint32_t pred_blk;
        uint32_t cut_idx; /* index of trailing unconditional jmp */
    } TailDupCand;

    uint32_t *cand_off  = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint8_t  *blk_duped = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint8_t  *in_cycle  = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint32_t *bfs_q     = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!cand_off || !blk_duped || !in_cycle || !bfs_q) abort();

    TailDupCand *raw_cands = (TailDupCand *)malloc((size_t)nb * sizeof(TailDupCand));
    uint32_t    *raw_tgts  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!raw_cands || !raw_tgts) abort();
    uint32_t n_raw = 0u;

    for (uint32_t p = 0u; p < nb; ++p) {
        if (is_disp[p]) continue;
        const MBlock *pb = &mf->blocks.data[p];
        uint32_t last_idx = pb->insts.len;
        while (last_idx > 0u && pb->insts.data[last_idx - 1u].op == MI_NOP) last_idx--;
        if (last_idx == 0u) continue;
        const MInst *last = &pb->insts.data[last_idx - 1u];

        if (last->op == ops->op_jmp && last->op_count >= 1u &&
            last->ops[0].kind == MOP_BLOCK && last->ops[0].u.block_id < nb) {
            uint32_t utgt = redir[last->ops[0].u.block_id];
            if (utgt < nb) {
                raw_tgts[n_raw]  = utgt;
                raw_cands[n_raw] = (TailDupCand){ p, last_idx - 1u };
                cand_off[utgt + 1u]++;
                n_raw++;
            }
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) cand_off[b + 1u] += cand_off[b];
    TailDupCand *cands = n_raw ? (TailDupCand *)malloc((size_t)n_raw * sizeof(TailDupCand)) : NULL;
    uint32_t    *cand_cur = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if ((n_raw && !cands) || !cand_cur) abort();
    memcpy(cand_cur, cand_off, (size_t)nb * sizeof(uint32_t));
    for (uint32_t i = 0u; i < n_raw; ++i) {
        cands[cand_cur[raw_tgts[i]]++] = raw_cands[i];
    }
    free(cand_cur);
    free(raw_tgts);
    free(raw_cands);

    uint32_t func_cloned    = 0u;
    uint32_t func_added_est = 0u;
    /* Cap total estimated machine-instruction growth on large functions to protect L1 I-cache
     * and short-branch ranges (e.g. ARM64 14-bit TBZ relaxation triggers at 28 KiB = 7168 insts). */
    uint32_t max_added_est = (mf->target->ptr_bytes >= 8u) ? 3200u : 1400u;
    if (base_func_insts >= 5000u) {
        max_added_est = (mf->target->ptr_bytes >= 8u) ? 768u : 384u;
    } else if (base_func_insts >= 3500u) {
        max_added_est = (mf->target->ptr_bytes >= 8u) ? 1280u : 640u;
    }
    if (mf->target->arch == PIR_ARCH_ARM64 && est_base_insts < 6800u) {
        uint32_t tbz_headroom = 6800u - est_base_insts;
        if (max_added_est > tbz_headroom) max_added_est = tbz_headroom;
    }

    for (uint32_t target_b = 1u;
         target_b < nb && func_cloned < max_func && func_added_est < max_added_est;
         ++target_b) {
        if (cand_off[target_b] == cand_off[target_b + 1u]) continue;
        uint32_t disp_b = UINT32_MAX;
        MirGuardStep guards[2];
        uint32_t n_guards = 0u;

        if (is_disp[target_b]) {
            disp_b = target_b;
        } else {
            uint32_t br1 = 0u, op1 = 0u, rb1 = 0u, rf1 = 0u, ni1 = 0u;
            if (mir_parse_guard_block(mf, ops, redir, target_b, max_guard,
                                      &br1, &op1, &rb1, &rf1, &ni1)) {
                if (rb1 < nb && is_disp[rb1] && rf1 != target_b && rf1 != rb1) {
                    disp_b = rb1;
                    guards[0].bid       = target_b;
                    guards[0].br_idx    = br1;
                    guards[0].br_tgt_op = op1;
                    guards[0].slow_b    = rf1;
                    guards[0].n_insts   = ni1;
                    guards[0].invert    = true;
                    n_guards            = 1u;
                } else if (rf1 < nb && is_disp[rf1] && rb1 < nb &&
                           rb1 != target_b && rb1 != rf1) {
                    disp_b = rf1;
                    guards[0].bid       = target_b;
                    guards[0].br_idx    = br1;
                    guards[0].br_tgt_op = op1;
                    guards[0].slow_b    = rb1;
                    guards[0].n_insts   = ni1;
                    guards[0].invert    = false;
                    n_guards            = 1u;
                } else if (ops->allow_two_guards) {
                    for (int arm = 0; arm < 2 && disp_b == UINT32_MAX; ++arm) {
                        uint32_t g2    = (arm == 0) ? rf1 : rb1;
                        uint32_t slow1 = (arm == 0) ? rb1 : rf1;
                        if (g2 >= nb || g2 == target_b || slow1 >= nb ||
                            slow1 == target_b || slow1 == g2) {
                            continue;
                        }
                        uint32_t br2 = 0u, op2 = 0u, rb2 = 0u, rf2 = 0u, ni2 = 0u;
                        if (!mir_parse_guard_block(mf, ops, redir, g2, max_guard,
                                                   &br2, &op2, &rb2, &rf2, &ni2)) {
                            continue;
                        }
                        uint32_t cand_d = UINT32_MAX, slow2 = UINT32_MAX;
                        bool inv2 = false;
                        if (rb2 < nb && is_disp[rb2] && rf2 != g2 && rf2 != target_b && rf2 != rb2) {
                            cand_d = rb2; slow2 = rf2; inv2 = true;
                        } else if (rf2 < nb && is_disp[rf2] && rb2 < nb &&
                                   rb2 != g2 && rb2 != target_b && rb2 != rf2) {
                            cand_d = rf2; slow2 = rb2; inv2 = false;
                        }
                        if (cand_d != UINT32_MAX && ni1 + ni2 + disp_cnt[cand_d] <= max_disp + 4u) {
                            disp_b = cand_d;
                            guards[0].bid       = target_b;
                            guards[0].br_idx    = br1;
                            guards[0].br_tgt_op = op1;
                            guards[0].slow_b    = slow1;
                            guards[0].n_insts   = ni1;
                            guards[0].invert    = (arm == 1);
                            guards[1].bid       = g2;
                            guards[1].br_idx    = br2;
                            guards[1].br_tgt_op = op2;
                            guards[1].slow_b    = slow2;
                            guards[1].n_insts   = ni2;
                            guards[1].invert    = inv2;
                            n_guards            = 2u;
                        }
                    }
                }
            }
        }
        if (disp_b == UINT32_MAX) continue;
        uint32_t sw_jt = disp_jt[disp_b];
        if (sw_jt >= mf->jtables.len || jt_refs[sw_jt] >= 2u ||
            jt_uniq[sw_jt] < MIN_UNIQ_CASE_TGTS ||
            mf->jtables.data[sw_jt].num_entries > MAX_JT_ENTRIES) {
            continue;
        }
        /* Multi-switch giant functions (e.g. regex/parser backtracking engines with >= 3
         * large switches) suffer severe L1 I-cache/BTB bloat from duplicating switch sites,
         * unlike single-dispatch bytecode VM loops (Lua, Duktape, SQLite3). */
        if (num_disp_jts >= 3u && base_func_insts >= 3000u) {
            continue;
        }

        uint32_t chain_cost = disp_cnt[disp_b];
        for (uint32_t gi = 0u; gi < n_guards; ++gi) chain_cost += guards[gi].n_insts;
        if (chain_cost == 0u) chain_cost = 1u;

        /* Compute blocks reachable from disp_b's switch targets (without passing through
         * target_b / disp_b / guard blocks) so only genuine in-cycle backedges are cloned. */
        memset(in_cycle, 0, nb);
        uint32_t qh = 0u, qt = 0u;
        const MJTable *jt = &mf->jtables.data[sw_jt];
        for (uint32_t e = 0u; e < jt->num_entries; ++e) {
            uint32_t tb = jt->targets[e];
            if (tb < nb && tb != target_b && tb != disp_b &&
                !(n_guards >= 2u && tb == guards[1].bid) && !in_cycle[tb]) {
                in_cycle[tb] = 1u;
                bfs_q[qt++]  = tb;
            }
        }
        if (jt->default_blk < nb && jt->default_blk != target_b && jt->default_blk != disp_b &&
            !(n_guards >= 2u && jt->default_blk == guards[1].bid) && !in_cycle[jt->default_blk]) {
            in_cycle[jt->default_blk] = 1u;
            bfs_q[qt++]               = jt->default_blk;
        }
        while (qh < qt) {
            uint32_t cur = bfs_q[qh++];
            const MBlock *cb = &mf->blocks.data[cur];
            MOpcode cur_last_op = MI_NOP;
            for (uint32_t j = 0u; j < cb->insts.len; ++j) {
                const MInst *ins = &cb->insts.data[j];
                if (ins->op == MI_NOP) continue;
                cur_last_op = ins->op;
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_BLOCK) {
                        uint32_t s = ins->ops[k].u.block_id;
                        if (s < nb && s != target_b && s != disp_b &&
                            !(n_guards >= 2u && s == guards[1].bid) && !in_cycle[s]) {
                            in_cycle[s] = 1u;
                            bfs_q[qt++] = s;
                        }
                    } else if (ins->ops[k].kind == MOP_JTABLE &&
                               ins->ops[k].u.jtable_id < mf->jtables.len) {
                        const MJTable *sjt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                        for (uint32_t e = 0u; e < sjt->num_entries; ++e) {
                            uint32_t s = sjt->targets[e];
                            if (s < nb && s != target_b && s != disp_b &&
                                !(n_guards >= 2u && s == guards[1].bid) && !in_cycle[s]) {
                                in_cycle[s] = 1u;
                                bfs_q[qt++] = s;
                            }
                        }
                        if (sjt->default_blk < nb && sjt->default_blk != target_b &&
                            sjt->default_blk != disp_b &&
                            !(n_guards >= 2u && sjt->default_blk == guards[1].bid) &&
                            !in_cycle[sjt->default_blk]) {
                            in_cycle[sjt->default_blk] = 1u;
                            bfs_q[qt++]                = sjt->default_blk;
                        }
                    }
                }
            }
            if (cur + 1u < nb && !mopcode_is_uncond_term(cur_last_op) &&
                cur_last_op != ops->op_jmp && cur_last_op != ops->op_switch_tbl) {
                uint32_t s = cur + 1u;
                if (s != target_b && s != disp_b &&
                    !(n_guards >= 2u && s == guards[1].bid) && !in_cycle[s]) {
                    in_cycle[s] = 1u;
                    bfs_q[qt++] = s;
                }
            }
        }

        uint32_t c_lo = cand_off[target_b];
        uint32_t c_hi = cand_off[target_b + 1u];

        /* Count eligible in-cycle unconditional `jmp` predecessors targeting target_b. */
        uint32_t n_preds = 0u;
        for (uint32_t ci = c_lo; ci < c_hi; ++ci) {
            uint32_t p = cands[ci].pred_blk;
            if (!in_cycle[p] || blk_duped[p] || p == target_b || p == disp_b ||
                redir[p] == target_b) {
                continue;
            }
            if (n_guards >= 2u && p == guards[1].bid) continue;
            if (blk_jt_owner[p] != UINT32_MAX && blk_jt_owner[p] != sw_jt) continue;
            n_preds++;
        }
        if (n_preds < 2u) continue;

        /* Dispatch-header quality & I-cache budget control:
         *  - Clean register-fetch VM dispatch (0 stack spills, 0 stores, <= 1 load,
         *    <= 6 MIR insts like Lua luaV_execute) gets full threaded-dispatch budget.
         *  - Spilled dispatch headers (reloading/storing VM PC from stack slots like
         *    Duktape) are serial-latency bound: avoid 100x-260x I-cache/BTB bloat.
         *  - Memory-heavy / store-writing dispatch headers (e.g. PCRE2 chained loads
         *    + store) and larger clean headers scale caps down smoothly to protect L1I. */
        uint32_t chain_slots  = disp_slots[disp_b];
        uint32_t chain_stores = disp_stores[disp_b];
        uint32_t chain_loads  = disp_loads[disp_b];
        for (uint32_t gi = 0u; gi < n_guards; ++gi) {
            const MBlock *gb = &mf->blocks.data[guards[gi].bid];
            for (uint32_t gj = 0u; gj <= guards[gi].br_idx && gj < gb->insts.len; ++gj) {
                bool is_slot = false, is_store = false, is_load = false;
                mir_classify_disp_inst(mf, &gb->insts.data[gj], &is_slot, &is_store, &is_load);
                if (is_slot)  chain_slots++;
                if (is_store) chain_stores++;
                if (is_load)  chain_loads++;
            }
        }

        bool is_large_vm      = (jt_uniq[sw_jt] >= LARGE_VM_UNIQ_TGTS);
        uint32_t sw_max_sites = is_large_vm ? MAX_SITES_LARGE_VM : MAX_SITES_MED_SWITCH;
        uint32_t sw_max_func  = is_large_vm
                              ? max_func
                              : ((max_func < MAX_FUNC_MED_CAP) ? max_func : MAX_FUNC_MED_CAP);

        if (chain_slots > 0u) {
            if (chain_slots >= 2u || chain_cost > 8u) {
                continue;
            }
            if (sw_max_sites > 8u)   sw_max_sites = 8u;
            if (sw_max_func  > 128u) sw_max_func  = 128u;
        } else if (chain_stores > 0u || chain_loads >= 2u) {
            uint32_t mem_cap = (chain_stores > 0u && chain_loads >= 2u) ? 8u : 12u;
            if (base_func_insts >= 3500u && mem_cap > 8u) mem_cap = 8u;
            if (sw_max_sites > mem_cap) sw_max_sites = mem_cap;
            if (sw_max_func  > 256u)    sw_max_func  = 256u;
        } else if (chain_cost > 10u) {
            if (sw_max_sites > 24u)  sw_max_sites = 24u;
            if (sw_max_func  > 384u) sw_max_func  = 384u;
        } else if (chain_cost > 8u) {
            if (sw_max_sites > 48u)  sw_max_sites = 48u;
            if (sw_max_func  > 640u) sw_max_func  = 640u;
        }

        if (num_disp_jts >= 2u && base_func_insts >= 4500u && sw_max_sites > 8u) {
            sw_max_sites = 8u;
        }
        if (n_guards > 0u && jt->num_entries > 128u && base_func_insts >= 3500u &&
            sw_max_sites > 8u) {
            sw_max_sites = 8u;
        }

        uint32_t site_est_cost = 0u;
        for (uint32_t gi = 0u; gi < n_guards; ++gi) {
            const MBlock *gb = &mf->blocks.data[guards[gi].bid];
            for (uint32_t gj = 0u; gj <= guards[gi].br_idx && gj < gb->insts.len; ++gj) {
                site_est_cost += mir_est_inst_weight(mf->target->arch, ops, &gb->insts.data[gj]);
            }
        }
        {
            const MBlock *db = &mf->blocks.data[disp_b];
            for (uint32_t dj = 0u; dj < db->insts.len; ++dj) {
                site_est_cost += mir_est_inst_weight(mf->target->arch, ops, &db->insts.data[dj]);
            }
        }
        if (site_est_cost > 1u) site_est_cost -= 1u; /* Replaces the trailing unconditional jmp */

        bool is_clean_vm_disp = (num_disp_jts == 1u && is_large_vm &&
                                 chain_slots == 0u && chain_stores == 0u &&
                                 chain_loads <= 1u && chain_cost <= 8u);
        uint32_t sw_max_added_est = max_added_est;
        if (is_clean_vm_disp &&
            !(mf->target->arch == PIR_ARCH_ARM64 && est_base_insts >= 6800u)) {
            uint32_t clean_cap = (mf->target->ptr_bytes >= 8u) ? 3200u : 1400u;
            if (mf->target->arch == PIR_ARCH_ARM64 && est_base_insts < 6800u) {
                uint32_t tbz_headroom = 6800u - est_base_insts;
                if (clean_cap > tbz_headroom) clean_cap = tbz_headroom;
            }
            if (sw_max_added_est < clean_cap) sw_max_added_est = clean_cap;
        }

        uint32_t dup_cnt = 0u;
        for (uint32_t ci = c_lo; ci < c_hi && dup_cnt < sw_max_sites &&
                                 func_cloned + chain_cost <= sw_max_func &&
                                 func_added_est + site_est_cost <= sw_max_added_est; ++ci) {
            const TailDupCand *cd = &cands[ci];
            uint32_t p = cd->pred_blk;
            if (!in_cycle[p] || blk_duped[p] || p == target_b || p == disp_b ||
                redir[p] == target_b) {
                continue;
            }
            if (n_guards >= 2u && p == guards[1].bid) continue;
            if (blk_jt_owner[p] != UINT32_MAX && blk_jt_owner[p] != sw_jt) continue;

            MBlock *pb = &mf->blocks.data[p];
            pb->insts.len = cd->cut_idx;
            mir_append_disp_chain(mf, ops, p, guards, n_guards, disp_b);
            mir_post_taildup_stlf_block(mf, p, cd->cut_idx);
            blk_duped[p] = 1u;
            dup_cnt++;
            func_cloned    += chain_cost;
            func_added_est += site_est_cost;
        }
    }

    free(cands);
    free(bfs_q);
    free(in_cycle);
    free(blk_duped);
    free(cand_off);
    free(blk_jt_owner);
    free(seen_stamp);
    free(jt_uniq);
    free(jt_refs);
    free(redir);
    free(disp_jt);
    free(disp_loads);
    free(disp_stores);
    free(disp_slots);
    free(disp_cnt);
    free(is_disp);
}
