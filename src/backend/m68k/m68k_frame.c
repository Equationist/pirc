/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Motorola 68000 / 68040 Frame Lowering & Post-Regalloc Peepholes.
 *
 * Stack Frame Layout (4-byte SP alignment maintained at every call site):
 *
 *   With FP (%a6):
 *     High addresses:
 *       [caller outgoing stack args]       <-- 8(%a6) + arg_off
 *       [return address (4B)]              <-- 4(%a6)
 *       [saved caller %a6 (4B)]            <-- 0(%a6) (from link.w %a6, #-local_sz)
 *     %a6 (FP) ---------------------------
 *       [local allocas & spill slots]      <-- negative offsets from %a6 (small slots first)
 *       [saved callee GP %d2..%d7/%a2..%a5]<-- 4 bytes each (below locals)
 *       [saved callee FP %fp2..%fp7]       <-- 12 bytes each (fmovem.x)
 *       [dynamic alloca_dyn region]
 *       [outgoing stack args at (%sp)]
 *     Low addresses (%sp / %a7)
 *
 *   Without FP (pure leaf with no live local slots, calls, alloca_dyn, or varargs):
 *     High addresses:
 *       [caller outgoing stack args]       <-- (4 + saved_bytes)(%sp) + arg_off
 *       [return address (4B)]              <-- saved_bytes(%sp)
 *       [saved callee GP %d2..%d7/%a2..%a5]<-- 4 bytes each
 *       [saved callee FP %fp2..%fp7]       <-- 12 bytes each
 *     Low addresses (%sp / %a7)
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static bool m68k_is_fp_preg(MPReg p) {
    return p >= 32u && p < 40u;
}

static bool m68k_is_a_preg(MPReg p) {
    return p >= 8u && p < 16u;
}

static void emit_slot_load(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                           uint8_t w, bool is_signed, uint32_t aux_id, uint32_t loc) {
    if (m68k_is_fp_preg(dst)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_T2_VLD, (w == 8u) ? 8u : 4u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
    } else {
        MInst ld = minst_make_3(MI_T2_LD, (w <= 4u && w > 0u) ? w : 4u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(off));
        ld.is_signed = is_signed;
        ld.aux_id    = aux_id;
        PIR_VEC_PUSH(out, ld);
    }
}

static void emit_slot_store(MInstVec *out, MPReg src, MPReg base, int64_t off, uint8_t w, uint32_t loc) {
    if (m68k_is_fp_preg(src)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_T2_VST, (w == 8u) ? 8u : 4u, loc,
            mop_preg_use(src), mop_preg_use(base), mop_imm(off)));
    } else {
        PIR_VEC_PUSH(out, minst_make_3(MI_T2_ST, (w <= 4u && w > 0u) ? w : 4u, loc,
            mop_preg_use(src), mop_preg_use(base), mop_imm(off)));
    }
}

static bool m68k_inst_reads_reg(const MInst *ins, MPReg r) {
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use && ins->ops[k].u.preg == r) {
            return true;
        }
    }
    return false;
}

static bool m68k_inst_writes_reg(const MInst *ins, MPReg r) {
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def && ins->ops[k].u.preg == r) {
            return true;
        }
    }
    if (ins->is_call && (r == M68K_D0 || r == M68K_D1 || r == M68K_A0 || r == M68K_A1)) {
        return true;
    }
    return false;
}

static bool m68k_is_barrier(const MInst *ins) {
    switch ((int)ins->op) {
        case MI_T2_B: case MI_T2_BC: case MI_T2_BCI: case MI_T2_FBC:
        case MI_T2_BR_Z: case MI_T2_BR_NZ: case MI_T2_SWITCH_TBL:
        case MI_T2_CALL: case MI_T2_CALL_IND: case MI_T2_RET: case MI_T2_TRAP:
        case MI_T2_DMB: case MI_T2_ATOMIC_LD: case MI_T2_ATOMIC_ST:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS: case MI_VA_START:
            return true;
        default:
            return ins->is_call;
    }
}

/* Check if register `r` is dead after instruction index `pos` in block (redefined before read). */
static bool m68k_reg_dead_after(const MInst *insts, uint32_t len, uint32_t pos, MPReg r) {
    for (uint32_t k = pos + 1u; k < len; ++k) {
        const MInst *ins = &insts[k];
        if (ins->op == MI_NOP) continue;
        if (m68k_inst_reads_reg(ins, r)) return false;
        if (m68k_inst_writes_reg(ins, r)) return true;
        if (m68k_is_barrier(ins)) return false;
    }
    return false;
}

/* Check if scratch register `r` is a pure temporary (d5/d6/d7, excluding promoted d5) never live across blocks. */
static bool m68k_is_scratch_d(MPReg r, bool d5_promoted) {
    return (!d5_promoted && r == M68K_D5) || r == M68K_D6 || r == M68K_D7;
}

static bool m68k_reg_dead_after_or_scratch_end(const MInst *insts, uint32_t len, uint32_t pos,
                                               MPReg r, bool d5_promoted) {
    for (uint32_t k = pos + 1u; k < len; ++k) {
        const MInst *ins = &insts[k];
        if (ins->op == MI_NOP) continue;
        if (m68k_inst_reads_reg(ins, r)) return false;
        if (m68k_inst_writes_reg(ins, r)) return true;
        if (m68k_is_barrier(ins)) return m68k_is_scratch_d(r, d5_promoted);
    }
    return m68k_is_scratch_d(r, d5_promoted);
}

/* Resolve 1-instruction unconditional jump trampolines to get true CFG targets. */
static uint32_t m68k_resolve_tramp(const MFunc *mf, uint32_t bid) {
    uint32_t nb = mf->blocks.len;
    for (uint32_t step = 0u; step < 8u && bid < nb; ++step) {
        const MBlock *blk = &mf->blocks.data[bid];
        uint32_t live = 0u;
        uint32_t tgt  = UINT32_MAX;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_COPY && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
            live++;
            if (ins->op == MI_T2_B && ins->ops[0].kind == MOP_BLOCK) tgt = ins->ops[0].u.block_id;
        }
        if (live == 1u && tgt != UINT32_MAX && tgt != bid) bid = tgt;
        else break;
    }
    return bid;
}

/* Return true iff `r` is definitely NOT live-in at block `start_b` (no reachable path reads r before def). */
static bool m68k_reg_dead_at_block(const MFunc *mf, uint32_t start_b, MPReg r) {
    uint32_t nb = mf->blocks.len;
    if (start_b >= nb) return true;
    uint8_t  *vis = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint32_t *stk = (uint32_t *)malloc(nb * sizeof(uint32_t));
    if (!vis || !stk) abort();
    uint32_t sp = 0u;
    vis[start_b] = 1u;
    stk[sp++] = start_b;
    bool dead = true;

    while (sp > 0u && dead) {
        uint32_t b = stk[--sp];
        const MBlock *blk = &mf->blocks.data[b];
        bool defined = false;
        bool has_term = false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_T2_RET) {
                bool ret_void = (mf->pir_fn->ret_type.kind == PIR_TYPE_SCALAR &&
                                 mf->pir_fn->ret_type.u.scalar == PIR_SCALAR_VOID);
                bool ret_fp   = (mf->pir_fn->ret_type.kind == PIR_TYPE_SCALAR &&
                                 (mf->pir_fn->ret_type.u.scalar == PIR_SCALAR_F32 ||
                                  mf->pir_fn->ret_type.u.scalar == PIR_SCALAR_F64));
                bool multi    = (pir_fn_ret_count(mf->pir_fn) >= 2u);
                if (r == M68K_D0 && (multi || (!ret_void && !ret_fp))) dead = false;
                if (r == M68K_D1 && multi) dead = false;
                has_term = true;
                break;
            }
            if (m68k_inst_reads_reg(ins, r)) { dead = false; break; }
            if (m68k_inst_writes_reg(ins, r)) { defined = true; break; }
            if (ins->op == MI_T2_SWITCH_TBL) { dead = false; break; }
            if (ins->op == MI_T2_B || ins->op == MI_T2_BC || ins->op == MI_T2_BCI ||
                ins->op == MI_T2_FBC || ins->op == MI_T2_BR_Z || ins->op == MI_T2_BR_NZ) {
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_BLOCK) {
                        uint32_t tgt = ins->ops[k].u.block_id;
                        if (tgt < nb && !vis[tgt]) { vis[tgt] = 1u; stk[sp++] = tgt; }
                    }
                }
                if (ins->op == MI_T2_B) has_term = true;
            }
        }
        if (dead && !defined && !has_term && b + 1u < nb && !vis[b + 1u]) {
            vis[b + 1u] = 1u;
            stk[sp++] = b + 1u;
        }
    }
    free(vis);
    free(stk);
    return dead;
}

/* Hoist single-block loop pointer D-regs (%d0..%d4) into free callee-saved %a2..%a5 for (%aK)+! */
static void m68k_hoist_loop_ptrs_to_aregs(MFunc *mf, const uint32_t *blk_w,
                                          bool a_used[4], uint32_t *promo_gp_mask) {
    uint32_t nb = mf->blocks.len;
    if (nb < 2u) return;

    /* Count non-self predecessors (resolving pure-jmp trampolines) for each block. */
    uint32_t *ext_preds = (uint32_t *)calloc(nb, sizeof(uint32_t));
    uint32_t *u_pred    = (uint32_t *)malloc(nb * sizeof(uint32_t));
    if (!ext_preds || !u_pred) abort();
    for (uint32_t b = 0u; b < nb; ++b) u_pred[b] = UINT32_MAX;

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t live = 0u;
        bool only_b = true;
        bool ends_uncond = false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_COPY && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
            live++;
            if (ins->op != MI_T2_B) only_b = false;
            if (ins->op == MI_T2_B || ins->op == MI_T2_RET || ins->op == MI_T2_TRAP ||
                ins->op == MI_T2_SWITCH_TBL) ends_uncond = true;
        }
        if (live == 1u && only_b) continue;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK) {
                    uint32_t tgt = m68k_resolve_tramp(mf, ins->ops[k].u.block_id);
                    if (tgt < nb && tgt != b) {
                        ext_preds[tgt]++;
                        u_pred[tgt] = b;
                    }
                } else if (ins->ops[k].kind == MOP_JTABLE &&
                           ins->ops[k].u.jtable_id < mf->jtables.len) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                    uint32_t dtgt = m68k_resolve_tramp(mf, jt->default_blk);
                    if (dtgt < nb && dtgt != b) {
                        ext_preds[dtgt]++;
                        u_pred[dtgt] = b;
                    }
                    for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                        uint32_t tgt = m68k_resolve_tramp(mf, jt->targets[s]);
                        if (tgt < nb && tgt != b) {
                            ext_preds[tgt]++;
                            u_pred[tgt] = b;
                        }
                    }
                }
            }
        }
        if (!ends_uncond && b + 1u < nb) {
            uint32_t tgt = m68k_resolve_tramp(mf, b + 1u);
            if (tgt < nb && tgt != b) {
                ext_preds[tgt]++;
                u_pred[tgt] = b;
            }
        }
    }

    /* Process hottest blocks first! */
    for (uint32_t round = 0u; round < 4u; ++round) {
        /* Find a free %a2..%a5. */
        int free_ai = -1;
        for (int ai = 0; ai < 4; ++ai) {
            if (!a_used[ai]) { free_ai = ai; break; }
        }
        if (free_ai < 0) break;

        uint32_t best_h = UINT32_MAX;
        MPReg    best_r = MREG_NONE;
        uint32_t best_sc = 0u;
        uint32_t best_p = UINT32_MAX;

        for (uint32_t h = 1u; h < nb; ++h) {
            if (blk_w[h] < 16u || ext_preds[h] != 1u) continue;
            uint32_t p = u_pred[h];
            if (p == UINT32_MAX || p >= nb) continue;
            const MBlock *pblk = &mf->blocks.data[p];
            /* Predecessor P must unconditionally enter H (fallthrough or trailing MI_T2_B H). */
            bool p_only_h = false;
            uint32_t p_last = UINT32_MAX;
            bool p_has_cbr = false;
            for (uint32_t j = 0u; j < pblk->insts.len; ++j) {
                const MInst *ins = &pblk->insts.data[j];
                if (ins->op == MI_NOP) continue;
                p_last = j;
                if (ins->op == MI_T2_BC || ins->op == MI_T2_BCI || ins->op == MI_T2_FBC ||
                    ins->op == MI_T2_BR_Z || ins->op == MI_T2_BR_NZ || ins->op == MI_T2_SWITCH_TBL) {
                    p_has_cbr = true;
                }
            }
            if (!p_has_cbr) {
                if (p_last != UINT32_MAX && pblk->insts.data[p_last].op == MI_T2_B) {
                    p_only_h = (m68k_resolve_tramp(mf, pblk->insts.data[p_last].ops[0].u.block_id) == h);
                } else if (p + 1u == h) {
                    p_only_h = true;
                }
            }
            if (!p_only_h) continue;

            /* H must be a single-block self-loop ending in CBR back_to_h; B exit_b (no calls). */
            const MBlock *hblk = &mf->blocks.data[h];
            bool has_call = false;
            uint32_t h_prev = UINT32_MAX, h_last = UINT32_MAX;
            for (uint32_t j = 0u; j < hblk->insts.len; ++j) {
                const MInst *ins = &hblk->insts.data[j];
                if (ins->op == MI_NOP) continue;
                if (ins->is_call || ins->op == MI_T2_CALL || ins->op == MI_T2_CALL_IND ||
                    ins->op == MI_T2_ATOMIC_RMW || ins->op == MI_T2_ATOMIC_CAS) {
                    has_call = true; break;
                }
                h_prev = h_last;
                h_last = j;
            }
            if (has_call || h_prev == UINT32_MAX || h_last == UINT32_MAX) continue;
            const MInst *cbr = &hblk->insts.data[h_prev];
            const MInst *ubr = &hblk->insts.data[h_last];
            if (ubr->op != MI_T2_B) continue;
            uint32_t c_tgt = UINT32_MAX;
            if (cbr->op == MI_T2_BC || cbr->op == MI_T2_BCI) c_tgt = m68k_resolve_tramp(mf, cbr->ops[3].u.block_id);
            else if (cbr->op == MI_T2_BR_Z || cbr->op == MI_T2_BR_NZ) c_tgt = m68k_resolve_tramp(mf, cbr->ops[1].u.block_id);
            else continue;
            uint32_t u_tgt = m68k_resolve_tramp(mf, ubr->ops[0].u.block_id);
            uint32_t exit_b = UINT32_MAX;
            if (c_tgt == h && u_tgt != h) exit_b = u_tgt;
            else if (u_tgt == h && c_tgt != h) exit_b = c_tgt;
            else continue;

            /* Check every D-reg d0..d4 as a pointer-IV candidate in H. */
            for (uint32_t rn = 0u; rn < 5u; ++rn) {
                MPReg r = M68K_D(rn);
                uint32_t n_mem = 0u, n_step = 0u;
                bool ok = true;
                for (uint32_t j = 0u; j < hblk->insts.len && ok; ++j) {
                    const MInst *ins = &hblk->insts.data[j];
                    if (ins->op == MI_NOP) continue;
                    bool touches = m68k_inst_reads_reg(ins, r) || m68k_inst_writes_reg(ins, r);
                    if (!touches) continue;
                    if ((ins->op == MI_T2_LD || ins->op == MI_T2_ST) &&
                        ins->ops[1].kind == MOP_PREG && ins->ops[1].u.preg == r &&
                        ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0 &&
                        !(ins->ops[0].kind == MOP_PREG && ins->ops[0].u.preg == r)) {
                        n_mem++;
                    } else if (ins->op == MI_T2_ADDI &&
                               ins->ops[0].kind == MOP_PREG && ins->ops[0].u.preg == r &&
                               ins->ops[1].kind == MOP_PREG && ins->ops[1].u.preg == r) {
                        n_step++;
                    } else if (ins->op == MI_T2_ADD &&
                               ins->ops[0].kind == MOP_PREG && ins->ops[0].u.preg == r &&
                               ((ins->ops[1].u.preg == r && ins->ops[2].u.preg != r) ||
                                (ins->ops[2].u.preg == r && ins->ops[1].u.preg != r))) {
                        n_step++;
                    } else {
                        ok = false;
                    }
                }
                if (ok && n_mem >= 1u && n_step >= 1u && m68k_reg_dead_at_block(mf, exit_b, r)) {
                    uint32_t sc = blk_w[h] * (n_mem + n_step);
                    if (sc > best_sc) {
                        best_sc = sc; best_h = h; best_r = r; best_p = p;
                    }
                }
            }
        }

        if (best_h == UINT32_MAX) break;
        MPReg ar = M68K_A((uint32_t)(2 + free_ai));
        a_used[free_ai] = true;
        *promo_gp_mask |= (1u << (10u + (uint32_t)free_ai));

        /* Insert `MI_T2_MOV ar, best_r` at end of preheader P (before trailing MI_T2_B if any). */
        MBlock *pblk = &mf->blocks.data[best_p];
        MInst init_mv = minst_make_2(MI_T2_MOV, 4u, 0u, mop_preg_def(ar), mop_preg_use(best_r));
        uint32_t ins_pos = pblk->insts.len;
        for (uint32_t j = pblk->insts.len; j-- > 0u; ) {
            if (pblk->insts.data[j].op == MI_NOP) continue;
            if (pblk->insts.data[j].op == MI_T2_B) ins_pos = j;
            break;
        }
        PIR_VEC_PUSH(&pblk->insts, init_mv);
        for (uint32_t j = pblk->insts.len - 1u; j > ins_pos; --j) {
            pblk->insts.data[j] = pblk->insts.data[j - 1u];
        }
        pblk->insts.data[ins_pos] = init_mv;

        /* Rewrite all occurrences of best_r inside H to ar. */
        MBlock *hblk = &mf->blocks.data[best_h];
        for (uint32_t j = 0u; j < hblk->insts.len; ++j) {
            MInst *ins = &hblk->insts.data[j];
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].u.preg == best_r) {
                    ins->ops[k].u.preg = ar;
                }
            }
        }
    }

    free(ext_preds);
    free(u_pred);
}
/* Return true iff block `dom_b` dominates `target_b` (no path from entry 0 to target_b avoids dom_b). */
static bool m68k_blk_dominates(const MFunc *mf, uint32_t dom_b, uint32_t target_b) {
    uint32_t nb = mf->blocks.len;
    if (dom_b == target_b || dom_b == 0u) return true;
    if (target_b == 0u) return false;
    uint8_t  *vis = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint32_t *stk = (uint32_t *)malloc(nb * sizeof(uint32_t));
    if (!vis || !stk) abort();
    uint32_t sp = 0u;
    vis[0] = 1u;
    vis[dom_b] = 1u; /* Block traversal through dom_b. */
    stk[sp++] = 0u;
    bool avoids = false;
    while (sp > 0u && !avoids) {
        uint32_t b = stk[--sp];
        const MBlock *blk = &mf->blocks.data[b];
        bool ends_uncond = false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_T2_B || ins->op == MI_T2_RET || ins->op == MI_T2_TRAP ||
                ins->op == MI_T2_SWITCH_TBL) ends_uncond = true;
            for (uint8_t k = 0u; k < ins->op_count && !avoids; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK) {
                    uint32_t t = m68k_resolve_tramp(mf, ins->ops[k].u.block_id);
                    if (t == target_b) { avoids = true; break; }
                    if (t < nb && !vis[t]) { vis[t] = 1u; stk[sp++] = t; }
                } else if (ins->ops[k].kind == MOP_JTABLE &&
                           ins->ops[k].u.jtable_id < mf->jtables.len) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                    uint32_t dt = m68k_resolve_tramp(mf, jt->default_blk);
                    if (dt == target_b) { avoids = true; break; }
                    if (dt < nb && !vis[dt]) { vis[dt] = 1u; stk[sp++] = dt; }
                    for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                        uint32_t t = m68k_resolve_tramp(mf, jt->targets[s]);
                        if (t == target_b) { avoids = true; break; }
                        if (t < nb && !vis[t]) { vis[t] = 1u; stk[sp++] = t; }
                    }
                }
            }
            if (avoids) break;
        }
        if (!avoids && !ends_uncond && b + 1u < nb) {
            uint32_t t = m68k_resolve_tramp(mf, b + 1u);
            if (t == target_b) avoids = true;
            else if (t < nb && !vis[t]) { vis[t] = 1u; stk[sp++] = t; }
        }
    }
    free(vis);
    free(stk);
    return !avoids;
}

static void m68k_compute_blk_weights(const MFunc *mf, uint32_t *weights) {
    uint32_t nb = mf->blocks.len;
    for (uint32_t b = 0u; b < nb; ++b) weights[b] = 1u;
    if (nb == 0u) return;

    /* Build resolved predecessor lists for exact natural-loop body discovery. */
    uint32_t *pred_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    if (!pred_off) abort();
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        bool ends_uncond = false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_T2_B || ins->op == MI_T2_RET || ins->op == MI_T2_TRAP ||
                ins->op == MI_T2_SWITCH_TBL) ends_uncond = true;
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK) {
                    uint32_t t = m68k_resolve_tramp(mf, ins->ops[k].u.block_id);
                    if (t < nb) pred_off[t + 1u]++;
                } else if (ins->ops[k].kind == MOP_JTABLE &&
                           ins->ops[k].u.jtable_id < mf->jtables.len) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                    uint32_t dt = m68k_resolve_tramp(mf, jt->default_blk);
                    if (dt < nb) pred_off[dt + 1u]++;
                    for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                        uint32_t t = m68k_resolve_tramp(mf, jt->targets[s]);
                        if (t < nb) pred_off[t + 1u]++;
                    }
                }
            }
        }
        if (!ends_uncond && b + 1u < nb) {
            uint32_t t = m68k_resolve_tramp(mf, b + 1u);
            if (t < nb) pred_off[t + 1u]++;
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) pred_off[b + 1u] += pred_off[b];
    uint32_t total_edges = pred_off[nb];
    uint32_t *preds = total_edges ? (uint32_t *)malloc(total_edges * sizeof(uint32_t)) : NULL;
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
            if (ins->op == MI_T2_B || ins->op == MI_T2_RET || ins->op == MI_T2_TRAP ||
                ins->op == MI_T2_SWITCH_TBL) ends_uncond = true;
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK) {
                    uint32_t t = m68k_resolve_tramp(mf, ins->ops[k].u.block_id);
                    if (t < nb) preds[cur[t]++] = b;
                } else if (ins->ops[k].kind == MOP_JTABLE &&
                           ins->ops[k].u.jtable_id < mf->jtables.len) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                    uint32_t dt = m68k_resolve_tramp(mf, jt->default_blk);
                    if (dt < nb) preds[cur[dt]++] = b;
                    for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                        uint32_t t = m68k_resolve_tramp(mf, jt->targets[s]);
                        if (t < nb) preds[cur[t]++] = b;
                    }
                }
            }
        }
        if (!ends_uncond && b + 1u < nb) {
            uint32_t t = m68k_resolve_tramp(mf, b + 1u);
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
            if (ins->op == MI_COPY && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
            live++;
            if (ins->op != MI_T2_B) only_b = false;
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
                    uint32_t hdr = m68k_resolve_tramp(mf, raw_t);
                    if (hdr < nb && seen_stamp[hdr] != stamp && m68k_blk_dominates(mf, hdr, b)) {
                        seen_stamp[hdr] = stamp;
                        /* Natural loop for backedge b -> hdr: backward DFS from b stopping at hdr. */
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

bool pir_m68k_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    uint32_t ns = mf->slots.len;
    uint32_t nb = mf->blocks.len;

    /* 0. Spill-slot analysis:
     *    (a) Remap read-only incoming-arg spill slots directly to caller stack args.
     *    (b) Promote hottest 4B GP spill slots into unused callee-saved %a2..%a5 and %d5! */
    uint8_t  *slot_elig       = ns ? (uint8_t *)calloc(ns, sizeof(uint8_t)) : NULL;
    uint32_t *slot_writes     = ns ? (uint32_t *)calloc(ns, sizeof(uint32_t)) : NULL;
    uint32_t *slot_reads      = ns ? (uint32_t *)calloc(ns, sizeof(uint32_t)) : NULL;
    uint32_t *slot_weight     = ns ? (uint32_t *)calloc(ns, sizeof(uint32_t)) : NULL;
    uint32_t *slot_ptr_weight = ns ? (uint32_t *)calloc(ns, sizeof(uint32_t)) : NULL;
    int64_t  *slot_inarg_off  = ns ? (int64_t *)malloc(ns * sizeof(int64_t)) : NULL;
    uint8_t  *slot_is_inarg   = ns ? (uint8_t *)calloc(ns, sizeof(uint8_t)) : NULL;
    MPReg    *slot_promo_reg  = ns ? (MPReg *)malloc(ns * sizeof(MPReg)) : NULL;
    uint32_t *blk_w           = nb ? (uint32_t *)calloc(nb, sizeof(uint32_t)) : NULL;
    if (ns && (!slot_elig || !slot_writes || !slot_reads || !slot_weight ||
               !slot_ptr_weight || !slot_inarg_off || !slot_is_inarg || !slot_promo_reg)) abort();
    if (nb && !blk_w) abort();

    if (nb > 0u) m68k_compute_blk_weights(mf, blk_w);

    for (uint32_t s = 0u; s < ns; ++s) {
        slot_elig[s]      = (mf->slots.data[s].is_spill && mf->slots.data[s].size == 4u) ? 1u : 0u;
        slot_inarg_off[s] = -1;
        slot_promo_reg[s] = MREG_NONE;
    }

    uint32_t used_d_mask = mf->used_callee_gp_mask;
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t bw = blk_w[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].u.preg < 8u) {
                    used_d_mask |= (1u << ins->ops[k].u.preg);
                }
            }
            if (ins->op == MI_FRAME_ADDR && ins->op_count >= 2u && ins->ops[1].kind == MOP_SLOT) {
                uint32_t sid = ins->ops[1].u.slot_id;
                if (sid < ns) slot_elig[sid] = 0u;
            } else if (ins->op == MI_LOAD_SLOT && ins->op_count >= 2u && ins->ops[1].kind == MOP_SLOT) {
                uint32_t sid = ins->ops[1].u.slot_id;
                if (sid < ns) {
                    int64_t extra = (ins->op_count >= 3u) ? ins->ops[2].u.imm : 0;
                    if (ins->width != 4u || extra != 0 || m68k_is_fp_preg(ins->ops[0].u.preg)) {
                        slot_elig[sid] = 0u;
                    } else {
                        slot_reads[sid]++;
                        slot_weight[sid] += bw;
                        /* Check if the loaded value is immediately used as a pointer base! */
                        if (j + 1u < blk->insts.len) {
                            const MInst *nx = &blk->insts.data[j + 1u];
                            MPReg dr = ins->ops[0].u.preg;
                            if ((nx->op == MI_T2_LD || nx->op == MI_T2_ST ||
                                 nx->op == MI_T2_LD_IDX || nx->op == MI_T2_ST_IDX) &&
                                nx->op_count >= 2u && nx->ops[1].kind == MOP_PREG &&
                                nx->ops[1].u.preg == dr) {
                                slot_ptr_weight[sid] += bw;
                            }
                        }
                    }
                }
            } else if (ins->op == MI_STORE_SLOT && ins->op_count >= 2u && ins->ops[1].kind == MOP_SLOT) {
                uint32_t sid = ins->ops[1].u.slot_id;
                if (sid < ns) {
                    int64_t extra = (ins->op_count >= 3u) ? ins->ops[2].u.imm : 0;
                    bool is_fp = (ins->ops[0].kind == MOP_PREG && m68k_is_fp_preg(ins->ops[0].u.preg));
                    if (ins->width != 4u || extra != 0 || is_fp) {
                        slot_elig[sid] = 0u;
                    } else {
                        slot_writes[sid]++;
                        slot_weight[sid] += bw;
                        if (b == 0u && slot_writes[sid] == 1u && j > 0u &&
                            ins->ops[0].kind == MOP_PREG) {
                            const MInst *pr = &blk->insts.data[j - 1u];
                            if (pr->op == MI_LOAD_INARG && pr->width == 4u &&
                                pr->ops[0].kind == MOP_PREG &&
                                pr->ops[0].u.preg == ins->ops[0].u.preg) {
                                slot_inarg_off[sid] = pr->ops[1].u.imm;
                                slot_is_inarg[sid]  = 1u;
                            }
                        } else {
                            slot_is_inarg[sid] = 0u;
                        }
                    }
                }
            }
        }
    }

    /* (a) Remap single-write block-0 inarg spill slots directly to MI_LOAD_INARG (unless very hot
     *     in loops where promoting to %a2..%a5 is even better — so promote hot ones first!). */
    uint32_t promo_gp_mask = 0u;
    /* Candidate callee-saved registers for promotion: %a2..%a5 (always unused by regalloc) + %d5 if unused! */
    MPReg a_cands[4] = { M68K_A(2u), M68K_A(3u), M68K_A(4u), M68K_A(5u) };
    bool  a_used[4]  = { false, false, false, false };
    bool  d5_avail    = ((used_d_mask & (1u << 5u)) == 0u);
    bool  d5_promoted = false;

    /* 1. Promote hottest remaining ALU spill slot into %d5 if unused (threshold weight >= 8). */
    if (d5_avail) {
        uint32_t best_s = UINT32_MAX;
        uint32_t best_score = 7u;
        for (uint32_t s = 0u; s < ns; ++s) {
            if (!slot_elig[s] || slot_promo_reg[s] != MREG_NONE) continue;
            if (slot_weight[s] > best_score) { best_score = slot_weight[s]; best_s = s; }
        }
        if (best_s != UINT32_MAX) {
            slot_promo_reg[best_s] = M68K_D5;
            promo_gp_mask |= (1u << 5u);
            slot_is_inarg[best_s] = 0u;
            d5_promoted = true;
        }
    }

    /* 2. Hoist single-block loop pointer D-regs into %a2..%a5 FIRST (enables 8-cyc (%aK)+!). */
    m68k_hoist_loop_ptrs_to_aregs(mf, blk_w, a_used, &promo_gp_mask);

    /* 3. Promote hottest spill slots (with 2x bonus for pointer-base use) into remaining %a2..%a5. */
    for (uint32_t pass = 0u; pass < 4u; ++pass) {
        if (a_used[pass]) continue;
        uint32_t best_s = UINT32_MAX;
        uint32_t best_score = 7u;
        for (uint32_t s = 0u; s < ns; ++s) {
            if (!slot_elig[s] || slot_promo_reg[s] != MREG_NONE) continue;
            uint32_t sc = slot_weight[s] + slot_ptr_weight[s] * 2u;
            if (sc > best_score) { best_score = sc; best_s = s; }
        }
        if (best_s == UINT32_MAX) break;
        slot_promo_reg[best_s] = a_cands[pass];
        a_used[pass] = true;
        promo_gp_mask |= (1u << (10u + pass));
        slot_is_inarg[best_s] = 0u;
    }

    /* Mark non-promoted read-only inarg spill slots (writes == 1 && reads > 0) for direct inarg forwarding. */
    for (uint32_t s = 0u; s < ns; ++s) {
        if (!slot_elig[s] || slot_promo_reg[s] != MREG_NONE || slot_writes[s] != 1u) {
            slot_is_inarg[s] = 0u;
        }
    }

    /* Apply inarg forwarding & register promotion rewrites directly on MIR blocks! */
    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_STORE_SLOT && ins->op_count >= 2u && ins->ops[1].kind == MOP_SLOT) {
                uint32_t sid = ins->ops[1].u.slot_id;
                if (sid < ns && slot_is_inarg[sid]) {
                    /* Delete prologue copy into read-only inarg spill slot. */
                    MPReg sr = (ins->ops[0].kind == MOP_PREG) ? ins->ops[0].u.preg : MREG_NONE;
                    ins->op = MI_NOP;
                    ins->op_count = 0u;
                    if (sr != MREG_NONE && j > 0u && blk->insts.data[j - 1u].op == MI_LOAD_INARG &&
                        blk->insts.data[j - 1u].ops[0].u.preg == sr &&
                        m68k_reg_dead_after_or_scratch_end(blk->insts.data, blk->insts.len, j, sr, d5_promoted)) {
                        blk->insts.data[j - 1u].op = MI_NOP;
                        blk->insts.data[j - 1u].op_count = 0u;
                    }
                } else if (sid < ns && slot_promo_reg[sid] != MREG_NONE) {
                    MPReg pr = slot_promo_reg[sid];
                    if (ins->ops[0].kind == MOP_IMM) {
                        *ins = minst_make_2(MI_T2_LI, 4u, ins->loc_idx,
                            mop_preg_def(pr), mop_imm(ins->ops[0].u.imm));
                    } else {
                        MPReg sr = ins->ops[0].u.preg;
                        /* If previous inst was MI_LOAD_INARG into scratch sr and sr is dead, load directly into pr! */
                        if (j > 0u && blk->insts.data[j - 1u].op == MI_LOAD_INARG &&
                            blk->insts.data[j - 1u].width == 4u &&
                            blk->insts.data[j - 1u].ops[0].u.preg == sr &&
                            m68k_reg_dead_after_or_scratch_end(blk->insts.data, blk->insts.len, j, sr, d5_promoted)) {
                            blk->insts.data[j - 1u].ops[0] = mop_preg_def(pr);
                            ins->op = MI_NOP;
                            ins->op_count = 0u;
                        } else {
                            *ins = minst_make_2(MI_T2_MOV, 4u, ins->loc_idx,
                                mop_preg_def(pr), mop_preg_use(sr));
                        }
                    }
                }
            } else if (ins->op == MI_LOAD_SLOT && ins->op_count >= 2u && ins->ops[1].kind == MOP_SLOT) {
                uint32_t sid = ins->ops[1].u.slot_id;
                if (sid < ns && slot_is_inarg[sid]) {
                    *ins = minst_make_2(MI_LOAD_INARG, 4u, ins->loc_idx,
                        ins->ops[0], mop_imm(slot_inarg_off[sid]));
                } else if (sid < ns && slot_promo_reg[sid] != MREG_NONE) {
                    *ins = minst_make_2(MI_T2_MOV, 4u, ins->loc_idx,
                        ins->ops[0], mop_preg_use(slot_promo_reg[sid]));
                }
            }
        }
    }

    /* 1. Scan instructions for FP scratch usage, remaining stack-slot accesses, and live slots. */
    bool has_fp_use = false;
    uint8_t *slot_alive = ns ? (uint8_t *)calloc(ns, sizeof(uint8_t)) : NULL;
    if (ns && !slot_alive) abort();
    for (uint32_t s = 0u; s < ns; ++s) {
        if (!mf->slots.data[s].is_spill) slot_alive[s] = 1u;
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_T2_FCVT_F2I) {
                MPReg s = ins->ops[1].u.preg;
                uint32_t tmp_idx = (s == M68K_FP(7u)) ? 6u : 7u;
                mf->used_callee_fp_mask |= (1u << tmp_idx);
            }
            if (ins->op == MI_VA_START || ins->op == MI_LOAD_SLOT ||
                ins->op == MI_STORE_SLOT || ins->op == MI_FRAME_ADDR) {
                has_fp_use = true;
                if (ins->op != MI_VA_START && ins->op_count >= 2u && ins->ops[1].kind == MOP_SLOT &&
                    ins->ops[1].u.slot_id < ns) {
                    slot_alive[ins->ops[1].u.slot_id] = 1u;
                }
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].u.preg == M68K_FP_REG) {
                    has_fp_use = true;
                }
            }
        }
    }

    /* 2. Compute saved callee-saved GP (%d2..%d7, %a2..%a5) and FP (%fp2..%fp7) masks. */
    uint32_t gp_mask = (mf->used_callee_gp_mask & 0x00FCu) | (promo_gp_mask & 0x3CFCu);
    mf->used_callee_gp_mask = gp_mask;
    uint32_t fp_mask = mf->used_callee_fp_mask & 0x00FCu; /* bits 2..7 => fp2..fp7 */
    uint64_t gp_saved_bytes = (uint64_t)pir_frame_popcount_u32(gp_mask) * 4u;
    uint64_t fp_saved_bytes = (uint64_t)pir_frame_popcount_u32(fp_mask) * 12u; /* 68040 extended = 12B */
    uint64_t saved_bytes    = gp_saved_bytes + fp_saved_bytes;

    /* 3. Assign negative %a6 offsets ONLY to live local allocas & unpromoted spill slots. */
    uint64_t cur = 0u;
    for (uint32_t pass = 0u; pass < 2u; ++pass) {
        for (uint32_t s = 0u; s < ns; ++s) {
            if (!slot_alive[s]) continue;
            MStackSlot *sl = &mf->slots.data[s];
            uint64_t sz = sl->size > 0u ? sl->size : 1u;
            if ((pass == 0u) != (sz <= 64u)) continue;
            uint64_t al = sl->align > 4u ? (uint64_t)sl->align : 4u;
            cur += sz;
            cur = pir_frame_align_up_u64(cur, al);
            sl->fp_offset = -(int64_t)cur;
        }
    }
    uint64_t local_sz = pir_frame_align_up_u64(cur, 4u);
    mf->local_frame_size = local_sz;

    /* 4. Omit FP (%a6) for pure leaves with no live local slots, calls, dynamic allocas, or varargs. */
    bool use_fp = (local_sz > 0u || mf->has_calls || mf->has_alloca_dyn || mf->is_variadic || has_fp_use);
    MPReg frame_base = use_fp ? M68K_FP_REG : M68K_SP;

    const int64_t inarg_base = use_fp ? 8 : (4 + (int64_t)saved_bytes);

    /* 5. Rewrite every block: emit prologue in block 0, lower pseudos & epilogues. */
    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            if (use_fp) {
                int64_t link_disp = (local_sz <= 32768u) ? -(int64_t)local_sz : 0;
                MInst lk = minst_make_1(MI_T2_PUSH, 4u, 0u, mop_imm(link_disp));
                lk.aux_id = 1u;
                PIR_VEC_PUSH(&out, lk);

                if (local_sz > 32768u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, 0u, mop_imm(-(int64_t)local_sz)));
                }
            }
            if (gp_mask != 0u) {
                MInst pg = minst_make_1(MI_T2_PUSH, 4u, 0u, mop_imm((int64_t)gp_mask));
                pg.aux_id = 0u;
                PIR_VEC_PUSH(&out, pg);
            }
            if (fp_mask != 0u) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_T2_VPUSH, 8u, 0u, mop_imm((int64_t)fp_mask)));
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) {
                continue;
            } else if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg;
                MPReg s = ins.ops[1].u.preg;
                if (d != s) {
                    MOpcode op = m68k_is_fp_preg(d) ? MI_T2_VMOV_F : MI_T2_MOV;
                    PIR_VEC_PUSH(&out, minst_make_2(op, m68k_is_fp_preg(d) ? (ins.width == 8u ? 8u : 4u) : 4u, loc,
                        mop_preg_def(d), mop_preg_use(s)));
                }
            } else if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                emit_slot_load(&out, dst, frame_base, off, ins.width, ins.is_signed, ins.aux_id, loc);
            } else if (ins.op == MI_STORE_SLOT) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                if (ins.ops[0].kind == MOP_IMM) {
                    PIR_VEC_PUSH(&out, minst_make_3(MI_T2_ST, (ins.width <= 4u && ins.width > 0u) ? ins.width : 4u, loc,
                        mop_imm(ins.ops[0].u.imm), mop_preg_use(frame_base), mop_imm(off)));
                } else {
                    emit_slot_store(&out, ins.ops[0].u.preg, frame_base, off, ins.width, loc);
                }
            } else if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                PIR_VEC_PUSH(&out, minst_make_3(MI_T2_ADDI, 4u, loc,
                    mop_preg_def(dst), mop_preg_use(frame_base), mop_imm(off)));
            } else if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = inarg_base + ins.ops[1].u.imm;
                emit_slot_load(&out, dst, frame_base, off, ins.width, ins.is_signed, 0u, loc);
            } else if (ins.op == MI_INARG_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = inarg_base + ins.ops[1].u.imm;
                PIR_VEC_PUSH(&out, minst_make_3(MI_T2_ADDI, 4u, loc,
                    mop_preg_def(dst), mop_preg_use(frame_base), mop_imm(off)));
            } else if (ins.op == MI_STORE_OUTARG) {
                int64_t off = ins.ops[1].u.imm;
                if (ins.ops[0].kind == MOP_IMM) {
                    PIR_VEC_PUSH(&out, minst_make_3(MI_T2_ST, (ins.width <= 4u && ins.width > 0u) ? ins.width : 4u, loc,
                        mop_imm(ins.ops[0].u.imm), mop_preg_use(M68K_SP), mop_imm(off)));
                } else {
                    emit_slot_store(&out, ins.ops[0].u.preg, M68K_SP, off, ins.width, loc);
                }
            } else if (ins.op == MI_CALL_ADJ_DOWN) {
                int64_t n = ins.ops[0].u.imm;
                if (n > 0) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, loc, mop_imm(-n)));
                }
            } else if (ins.op == MI_CALL_ADJ_UP) {
                int64_t n = ins.ops[0].u.imm;
                if (n > 0) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, loc, mop_imm(n)));
                }
            } else if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                int64_t va_off = inarg_base + (int64_t)mf->va_fixed_stack_bytes;
                PIR_VEC_PUSH(&out, minst_make_2(MI_VA_START, 4u, loc, mop_preg_use(ap), mop_imm(va_off)));
            } else if (ins.op == MI_T2_RET) {
                if (use_fp && mf->has_alloca_dyn && (gp_mask != 0u || fp_mask != 0u)) {
                    PIR_VEC_PUSH(&out, minst_make_3(MI_T2_ADDI, 4u, loc,
                        mop_preg_def(M68K_SP), mop_preg_use(M68K_FP_REG),
                        mop_imm(-(int64_t)(local_sz + saved_bytes))));
                }
                if (fp_mask != 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_VPOP, 8u, loc, mop_imm((int64_t)fp_mask)));
                }
                if (gp_mask != 0u) {
                    MInst pg = minst_make_1(MI_T2_POP, 4u, loc, mop_imm((int64_t)gp_mask));
                    pg.aux_id = 0u;
                    PIR_VEC_PUSH(&out, pg);
                }
                if (use_fp) {
                    MInst ulk = minst_make_1(MI_T2_POP, 4u, loc, mop_imm(0));
                    ulk.aux_id = 1u;
                    PIR_VEC_PUSH(&out, ulk);
                }
                PIR_VEC_PUSH(&out, minst_make(MI_T2_RET, 4u, loc));
            } else {
                PIR_VEC_PUSH(&out, ins);
            }
        }

        /* 6. Post-lowering intra-block peepholes (A-reg forwarding, post-inc, dead LI/MOV, STLF). */
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t i = 0u; i < out.len; ++i) {
                MInst *mi = &out.data[i];
                if (mi->op == MI_NOP) continue;

                /* (a) Dead immediate/move write before overwrite in same block. */
                if ((mi->op == MI_T2_LI || mi->op == MI_T2_MOV) &&
                    mi->ops[0].kind == MOP_PREG && !m68k_is_fp_preg(mi->ops[0].u.preg)) {
                    MPReg d = mi->ops[0].u.preg;
                    if (mi->op == MI_T2_MOV && mi->ops[1].kind == MOP_PREG && mi->ops[1].u.preg == d) {
                        mi->op = MI_NOP; mi->op_count = 0u; continue;
                    }
                    if (m68k_reg_dead_after(out.data, out.len, i, d)) {
                        mi->op = MI_NOP; mi->op_count = 0u; continue;
                    }
                }

                /* (a2) Fold copy-chain `move.l src, tmp; move dst, tmp` (when tmp dead) -> `move dst, src`! */
                if (mi->op == MI_T2_MOV && mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_PREG &&
                    !m68k_is_fp_preg(mi->ops[0].u.preg)) {
                    MPReg tmp = mi->ops[0].u.preg;
                    MPReg src = mi->ops[1].u.preg;
                    uint32_t j = i + 1u;
                    while (j < out.len && out.data[j].op == MI_NOP) j++;
                    if (j < out.len && out.data[j].op == MI_T2_MOV &&
                        out.data[j].ops[0].kind == MOP_PREG && out.data[j].ops[1].kind == MOP_PREG &&
                        out.data[j].ops[1].u.preg == tmp &&
                        (out.data[j].ops[0].u.preg == tmp ||
                         m68k_reg_dead_after_or_scratch_end(out.data, out.len, j, tmp, d5_promoted))) {
                        out.data[j].ops[1] = mop_preg_use(src);
                        mi->op = MI_NOP; mi->op_count = 0u;
                        continue;
                    }
                }

                /* (b) Forward `move.l %aK, %dTmp` into immediately following load/store base,
                 *     `add/sub dst, dst, %dTmp` -> `add/sub %aK, dst`,
                 *     `%dTmp += imm; movea.l %dTmp, %aK` -> `lea imm(%aK), %aK`,
                 *     or `%dTmp += %dR; movea.l %dTmp, %aK` -> `adda.l %dR, %aK`! */
                if (mi->op == MI_T2_MOV && mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_PREG &&
                    !m68k_is_a_preg(mi->ops[0].u.preg) && m68k_is_a_preg(mi->ops[1].u.preg) &&
                    mi->ops[1].u.preg != M68K_SP && mi->ops[1].u.preg != M68K_FP_REG) {
                    MPReg tmp = mi->ops[0].u.preg;
                    MPReg ar  = mi->ops[1].u.preg;
                    uint32_t j = i + 1u;
                    while (j < out.len && out.data[j].op == MI_NOP) j++;
                    if (j < out.len) {
                        MInst *nx = &out.data[j];
                        if ((nx->op == MI_T2_ADD || nx->op == MI_T2_SUB) &&
                            nx->ops[0].kind == MOP_PREG && !m68k_is_a_preg(nx->ops[0].u.preg) &&
                            nx->ops[0].u.preg != tmp &&
                            ((nx->ops[0].u.preg == nx->ops[1].u.preg && nx->ops[2].u.preg == tmp) ||
                             (nx->op == MI_T2_ADD && nx->ops[0].u.preg == nx->ops[2].u.preg && nx->ops[1].u.preg == tmp)) &&
                            m68k_reg_dead_after_or_scratch_end(out.data, out.len, j, tmp, d5_promoted)) {
                            if (nx->ops[2].u.preg == tmp) nx->ops[2] = mop_preg_use(ar);
                            else                          nx->ops[1] = mop_preg_use(ar);
                            mi->op = MI_NOP; mi->op_count = 0u;
                            continue;
                        }
                        if ((nx->op == MI_T2_LD || nx->op == MI_T2_ST ||
                             nx->op == MI_T2_LD_IDX || nx->op == MI_T2_ST_IDX) &&
                            nx->ops[1].kind == MOP_PREG && nx->ops[1].u.preg == tmp &&
                            !(nx->op == MI_T2_ST && nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == tmp) &&
                            !(nx->op == MI_T2_ST_IDX && nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == tmp) &&
                            !((nx->op == MI_T2_LD_IDX || nx->op == MI_T2_ST_IDX) &&
                              nx->ops[2].kind == MOP_PREG && nx->ops[2].u.preg == tmp)) {
                            bool tmp_dead = ((nx->op == MI_T2_LD || nx->op == MI_T2_LD_IDX) &&
                                             nx->ops[0].u.preg == tmp) ||
                                            m68k_reg_dead_after_or_scratch_end(out.data, out.len, j, tmp, d5_promoted);
                            if (tmp_dead) {
                                nx->ops[1] = mop_preg_use(ar);
                                mi->op = MI_NOP; mi->op_count = 0u;
                                continue;
                            }
                        }
                        if ((nx->op == MI_T2_ADDI || nx->op == MI_T2_ADD) &&
                            nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == tmp &&
                            nx->ops[1].kind == MOP_PREG && nx->ops[1].u.preg == tmp &&
                            !(nx->op == MI_T2_ADD && nx->ops[2].kind == MOP_PREG && nx->ops[2].u.preg == tmp)) {
                            uint32_t k = j + 1u;
                            while (k < out.len && out.data[k].op == MI_NOP) k++;
                            if (k < out.len && out.data[k].op == MI_T2_MOV &&
                                out.data[k].ops[0].kind == MOP_PREG && out.data[k].ops[0].u.preg == ar &&
                                out.data[k].ops[1].kind == MOP_PREG && out.data[k].ops[1].u.preg == tmp &&
                                m68k_reg_dead_after_or_scratch_end(out.data, out.len, k, tmp, d5_promoted)) {
                                nx->ops[0] = mop_preg_def(ar);
                                nx->ops[1] = mop_preg_use(ar);
                                mi->op = MI_NOP; mi->op_count = 0u;
                                out.data[k].op = MI_NOP; out.data[k].op_count = 0u;
                                continue;
                            }
                        }
                    }
                }

                /* (c) Fold `MI_T2_LD/ST (w, reg, %aK, 0)` + later `MI_T2_ADDI %aK, %aK, w` into (%aK)+! */
                if ((mi->op == MI_T2_LD || mi->op == MI_T2_ST) && (mi->aux_id & 1u) == 0u &&
                    (mi->width == 1u || mi->width == 2u || mi->width == 4u) &&
                    mi->ops[1].kind == MOP_PREG && m68k_is_a_preg(mi->ops[1].u.preg) &&
                    mi->ops[1].u.preg != M68K_SP && mi->ops[1].u.preg != M68K_FP_REG &&
                    mi->ops[2].kind == MOP_IMM && mi->ops[2].u.imm == 0) {
                    MPReg ar = mi->ops[1].u.preg;
                    if (mi->ops[0].kind == MOP_PREG && mi->ops[0].u.preg == ar) continue;
                    for (uint32_t k = i + 1u; k < out.len; ++k) {
                        MInst *nk = &out.data[k];
                        if (nk->op == MI_NOP) continue;
                        if (nk->op == MI_T2_ADDI && nk->ops[0].kind == MOP_PREG && nk->ops[0].u.preg == ar &&
                            nk->ops[1].kind == MOP_PREG && nk->ops[1].u.preg == ar &&
                            nk->ops[2].kind == MOP_IMM && nk->ops[2].u.imm == (int64_t)mi->width) {
                            mi->aux_id |= 1u; /* post-increment (%aK)+ */
                            nk->op = MI_NOP; nk->op_count = 0u;
                            break;
                        }
                        if (m68k_inst_reads_reg(nk, ar) || m68k_inst_writes_reg(nk, ar) || m68k_is_barrier(nk)) {
                            break;
                        }
                    }
                }
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }

    free(slot_elig);
    free(slot_writes);
    free(slot_reads);
    free(slot_weight);
    free(slot_ptr_weight);
    free(slot_inarg_off);
    free(slot_is_inarg);
    free(slot_promo_reg);
    free(slot_alive);
    free(blk_w);
    return true;
}
