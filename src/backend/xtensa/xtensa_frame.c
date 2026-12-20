/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Xtensa Call0 ABI Frame Layout & Prologue/Epilogue Lowering.
 *
 * All static frame accesses use NON-NEGATIVE offsets from frame_base so Xtensa
 * l8ui/l16ui/l16si/l32i/s8i/s16i/s32i (unsigned aligned immediates) emit single
 * instructions without base-address materialization:
 *   - !has_alloca_dyn: frame_base = a1 (SP), a15 is NOT saved/used.
 *   -  has_alloca_dyn: frame_base = a15 (FP = a1 right after static frame alloc);
 *                      dynamic alloca_dyn grows a1 below a15, while all static
 *                      slots, saves, and incoming args stay at non-negative offsets
 *                      from a15.
 *   - Leaf functions (!has_calls): a0 (RA) is NOT saved; functions needing no
 *     stack space omit prologue/epilogue completely.
 *
 * Frame layout (low addresses -> high addresses, sp 16-byte aligned at calls):
 *   frame_base (a1 or a15) -------------
 *     [outgoing stack args]              <-- sp + 0 .. sp + static_out - 1 (!has_alloca_dyn)
 *     [saved a15 (if has_alloca_dyn)]    <-- base + fp_off (0)
 *     [saved a0 (if has_calls)]          <-- base + ra_off
 *     [saved a12..a14 (used subset)]     <-- base + cs_off[i]
 *     [small allocas & spill slots <=64] <-- base + slot.fp_offset (lowest offsets!)
 *     [large allocas >64]                <-- base + slot.fp_offset
 *     [va_save: a[va_fixed_gp]..a7]      <-- base + total_frame - va_save_bytes .. total_frame - 4
 *   caller_sp (base + total_frame) -----
 *     [caller outgoing stack args]       <-- base + total_frame + inarg_off
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static void emit_add_off(MInstVec *out, MPReg dst, MPReg base, int64_t off, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            PIR_VEC_PUSH(out, minst_make_2(MI_RV32_MV, 4u, loc, mop_preg_def(dst), mop_preg_use(base)));
        }
        return;
    }
    PIR_VEC_PUSH(out, minst_make_3(MI_RV32_ADDI, 4u, loc,
        mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
}

static void emit_slot_mem(MInstVec *out, bool is_load, MPReg reg, MPReg base,
                          int64_t off, uint8_t width, bool is_signed, bool is_volatile, uint32_t loc) {
    MInst m = minst_make(is_load ? MI_RV32_LD : MI_RV32_ST,
                         (width > 0u && width <= 4u) ? width : 4u, loc);
    m.is_signed   = is_load ? is_signed : false;
    m.is_volatile = is_volatile;
    m.op_count  = 3u;
    m.ops[0] = is_load ? mop_preg_def(reg) : mop_preg_use(reg);
    m.ops[1] = mop_preg_use(base);
    m.ops[2] = mop_imm(off);
    PIR_VEC_PUSH(out, m);
}

static void xt_layout_slots_pos(MFunc *mf, uint64_t *cur_off,
                                uint32_t min_align, uint32_t max_align,
                                uint64_t small_first_bytes) {
    uint64_t cur = *cur_off;
    uint32_t npass = (small_first_bytes > 0u) ? 2u : 1u;
    for (uint32_t pass = 0u; pass < npass; ++pass) {
        for (uint32_t i = 0u; i < mf->slots.len; ++i) {
            MStackSlot *sl = &mf->slots.data[i];
            uint64_t sz = sl->size > 0u ? sl->size : 1u;
            if (small_first_bytes > 0u && ((pass == 0u) != (sz <= small_first_bytes))) {
                continue;
            }
            uint64_t al = (sl->align > min_align) ? (uint64_t)sl->align : (uint64_t)min_align;
            if (max_align > 0u && al > (uint64_t)max_align) al = (uint64_t)max_align;
            cur = pir_frame_align_up_u64(cur, al);
            sl->fp_offset = (int64_t)cur;
            cur += sz;
        }
    }
    *cur_off = cur;
}

static bool xt_is_barrier(const MInst *ins) {
    if (ins->is_volatile) return true;
    switch ((unsigned)ins->op) {
        case MI_RV32_J: case MI_RV32_BCC: case MI_RV32_CALL: case MI_RV32_CALL_IND:
        case MI_RV32_SWITCH_TBL: case MI_RV32_RET: case MI_RV32_UNIMP:
        case MI_RV32_FENCE: case MI_RV32_ATOMIC_RMW: case MI_RV32_ATOMIC_CAS:
        case MI_RV32_MOV_SP: case MI_VA_START: case MI_CALL_ADJ_DOWN: case MI_CALL_ADJ_UP:
            return true;
        default:
            return ins->is_call;
    }
}

static uint32_t xt_inst_read_mask(const MInst *ins) {
    uint32_t m = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use) {
            m |= (1u << ((uint32_t)ins->ops[k].u.preg & 15u));
        }
    }
    if (ins->is_call) {
        m |= (1u << 1u) | (1u << 2u) | (1u << 3u) | (1u << 4u) | (1u << 5u) | (1u << 6u) | (1u << 7u);
    }
    if (ins->op == MI_RV32_RET) m |= (1u << 0u) | (1u << 1u) | (1u << 2u);
    return m;
}

static uint32_t xt_inst_write_mask(const MInst *ins) {
    uint32_t m = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
            m |= (1u << ((uint32_t)ins->ops[k].u.preg & 15u));
        }
    }
    if (ins->is_call) {
        /* Call0 ABI caller-saved: a0, a2..a11. */
        m |= (1u << 0u) | 0x0FFCu;
    }
    /* Instructions that internally clobber XT_ASM_TMP (a8) — only when actually needed! */
    switch ((unsigned)ins->op) {
        case MI_RV32_ADDI: {
            int32_t s32 = (int32_t)ins->ops[2].u.imm;
            if (!((s32 >= -128 && s32 <= 127) ||
                  (s32 >= -32768 && s32 <= 32512 && (s32 & 255) == 0))) {
                m |= (1u << 8u);
            }
            break;
        }
        case MI_RV32_ANDI: {
            uint32_t mask = (uint32_t)ins->ops[2].u.imm;
            if (!(mask == 0u || mask == 0xFFFFFFFFu ||
                  (mask <= 0xFFFFu && (mask & (mask + 1u)) == 0u))) {
                m |= (1u << 8u);
            }
            break;
        }
        case MI_RV32_LD:
        case MI_RV32_ST: {
            int64_t disp = ins->ops[2].u.imm;
            bool fits = (disp >= 0) &&
                        ((ins->width == 4u && disp <= 1020 && (disp & 3) == 0) ||
                         (ins->width == 2u && disp <= 510  && (disp & 1) == 0) ||
                         (ins->width == 1u && disp <= 255));
            if (!fits) m |= (1u << 8u);
            break;
        }
        case MI_RV32_ORI: case MI_RV32_XORI:
        case MI_RV32_SLT: case MI_RV32_SLTU:
        case MI_RV32_SEQZ: case MI_RV32_SNEZ: case MI_RV32_BCC:
        case MI_RV32_ATOMIC_RMW: case MI_RV32_SWITCH_TBL:
            m |= (1u << 8u);
            break;
        case MI_RV32_SRLI:
            if (ins->aux_id == 1u) m |= (1u << 8u);
            break;
        case MI_T2_SELECT:
            if (ins->op_count >= 2u && ins->ops[0].kind == MOP_PREG &&
                ins->ops[1].kind == MOP_PREG && ins->ops[0].u.preg == ins->ops[1].u.preg) {
                m |= (1u << 8u);
            }
            break;
        default:
            break;
    }
    return m;
}

static bool xt_is_load_latency(const MInst *ins, MPReg *out_dst) {
    if (ins->op == MI_RV32_LD || ins->op == MI_RV32_SYM_ADDR || ins->op == MI_RV32_TLS_ADDR) {
        if (ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def) {
            *out_dst = ins->ops[0].u.preg;
            return true;
        }
    } else if (ins->op == MI_RV32_LI && ins->op_count >= 2u && ins->ops[0].kind == MOP_PREG) {
        int32_t s32 = (int32_t)(uint32_t)ins->ops[1].u.imm;
        if (s32 < -2048 || s32 > 2047) {
            *out_dst = ins->ops[0].u.preg;
            return true;
        }
    }
    return false;
}

static bool xt_is_pure_def(const MInst *ins, MPReg *out_dst) {
    switch ((unsigned)ins->op) {
        case MI_RV32_LI: case MI_RV32_MV: case MI_RV32_SYM_ADDR:
        case MI_RV32_ADD: case MI_RV32_ADDI: case MI_RV32_SUB: case MI_RV32_MUL:
        case MI_RV32_AND: case MI_RV32_ANDI: case MI_RV32_OR: case MI_RV32_ORI:
        case MI_RV32_XOR: case MI_RV32_XORI:
        case MI_RV32_SLL: case MI_RV32_SRL: case MI_RV32_SRA:
        case MI_RV32_SLLI: case MI_RV32_SRLI: case MI_RV32_SRAI:
        case MI_RV32_SLT: case MI_RV32_SLTU: case MI_RV32_SEQZ: case MI_RV32_SNEZ:
        case MI_T2_SELECT:
            if (ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def) {
                *out_dst = ins->ops[0].u.preg;
                return true;
            }
            return false;
        default:
            return false;
    }
}

static uint32_t xt_resolve_tramp(const MFunc *mf, uint32_t bid) {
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
            if (ins->op == MI_RV32_J && ins->ops[0].kind == MOP_BLOCK) tgt = ins->ops[0].u.block_id;
        }
        if (live == 1u && tgt != UINT32_MAX && tgt != bid) bid = tgt;
        else break;
    }
    return bid;
}

static bool xt_blk_dominates(const MFunc *mf, uint32_t dom_b, uint32_t target_b) {
    uint32_t nb = mf->blocks.len;
    if (dom_b == target_b || dom_b == 0u) return true;
    if (target_b == 0u) return false;
    uint8_t  *vis = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint32_t *stk = (uint32_t *)malloc(nb * sizeof(uint32_t));
    if (!vis || !stk) abort();
    uint32_t sp = 0u;
    vis[0] = 1u;
    vis[dom_b] = 1u;
    stk[sp++] = 0u;
    bool avoids = false;
    while (sp > 0u && !avoids) {
        uint32_t b = stk[--sp];
        const MBlock *blk = &mf->blocks.data[b];
        bool ends_uncond = false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_RV32_J || ins->op == MI_RV32_RET || ins->op == MI_RV32_UNIMP ||
                ins->op == MI_RV32_SWITCH_TBL) ends_uncond = true;
            for (uint8_t k = 0u; k < ins->op_count && !avoids; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK) {
                    uint32_t t = xt_resolve_tramp(mf, ins->ops[k].u.block_id);
                    if (t == target_b) { avoids = true; break; }
                    if (t < nb && !vis[t]) { vis[t] = 1u; stk[sp++] = t; }
                } else if (ins->ops[k].kind == MOP_JTABLE &&
                           ins->ops[k].u.jtable_id < mf->jtables.len) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                    uint32_t dt = xt_resolve_tramp(mf, jt->default_blk);
                    if (dt == target_b) { avoids = true; break; }
                    if (dt < nb && !vis[dt]) { vis[dt] = 1u; stk[sp++] = dt; }
                    for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                        uint32_t t = xt_resolve_tramp(mf, jt->targets[s]);
                        if (t == target_b) { avoids = true; break; }
                        if (t < nb && !vis[t]) { vis[t] = 1u; stk[sp++] = t; }
                    }
                }
            }
            if (avoids) break;
        }
        if (!avoids && !ends_uncond && b + 1u < nb) {
            uint32_t t = xt_resolve_tramp(mf, b + 1u);
            if (t == target_b) avoids = true;
            else if (t < nb && !vis[t]) { vis[t] = 1u; stk[sp++] = t; }
        }
    }
    free(vis);
    free(stk);
    return !avoids;
}

static void xt_compute_blk_weights(const MFunc *mf, uint32_t *weights) {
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
            if (ins->op == MI_RV32_J || ins->op == MI_RV32_RET || ins->op == MI_RV32_UNIMP ||
                ins->op == MI_RV32_SWITCH_TBL) ends_uncond = true;
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK) {
                    uint32_t t = xt_resolve_tramp(mf, ins->ops[k].u.block_id);
                    if (t < nb) pred_off[t + 1u]++;
                } else if (ins->ops[k].kind == MOP_JTABLE &&
                           ins->ops[k].u.jtable_id < mf->jtables.len) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                    uint32_t dt = xt_resolve_tramp(mf, jt->default_blk);
                    if (dt < nb) pred_off[dt + 1u]++;
                    for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                        uint32_t t = xt_resolve_tramp(mf, jt->targets[s]);
                        if (t < nb) pred_off[t + 1u]++;
                    }
                }
            }
        }
        if (!ends_uncond && b + 1u < nb) {
            uint32_t t = xt_resolve_tramp(mf, b + 1u);
            if (t < nb) pred_off[t + 1u]++;
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) pred_off[b + 1u] += pred_off[b];
    uint32_t te = pred_off[nb];
    uint32_t *preds = te ? (uint32_t *)malloc(te * sizeof(uint32_t)) : NULL;
    uint32_t *cur        = (uint32_t *)calloc(nb, sizeof(uint32_t));
    uint8_t  *in_lp      = (uint8_t *)malloc(nb);
    uint32_t *stk        = (uint32_t *)malloc(nb * sizeof(uint32_t));
    uint32_t *seen_stamp = (uint32_t *)calloc(nb, sizeof(uint32_t));
    if ((te && !preds) || !cur || !in_lp || !stk || !seen_stamp) abort();
    memcpy(cur, pred_off, nb * sizeof(uint32_t));
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        bool ends_uncond = false;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_RV32_J || ins->op == MI_RV32_RET || ins->op == MI_RV32_UNIMP ||
                ins->op == MI_RV32_SWITCH_TBL) ends_uncond = true;
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK) {
                    uint32_t t = xt_resolve_tramp(mf, ins->ops[k].u.block_id);
                    if (t < nb) preds[cur[t]++] = b;
                } else if (ins->ops[k].kind == MOP_JTABLE &&
                           ins->ops[k].u.jtable_id < mf->jtables.len) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                    uint32_t dt = xt_resolve_tramp(mf, jt->default_blk);
                    if (dt < nb) preds[cur[dt]++] = b;
                    for (uint32_t s = 0u; s < jt->num_entries; ++s) {
                        uint32_t t = xt_resolve_tramp(mf, jt->targets[s]);
                        if (t < nb) preds[cur[t]++] = b;
                    }
                }
            }
        }
        if (!ends_uncond && b + 1u < nb) {
            uint32_t t = xt_resolve_tramp(mf, b + 1u);
            if (t < nb) preds[cur[t]++] = b;
        }
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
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
                    uint32_t hdr = xt_resolve_tramp(mf, raw_t);
                    if (hdr < nb && seen_stamp[hdr] != stamp && xt_blk_dominates(mf, hdr, b)) {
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

    free(pred_off); free(preds); free(cur); free(in_lp); free(stk); free(seen_stamp);
}

static void xt_peephole_and_schedule_block(MBlock *blk, MPReg frame_base) {
    MInst *insts = blk->insts.data;
    uint32_t len = blk->insts.len;
    if (len == 0u) return;

    /* 1. Copy-chain folding for scratch moves (a9/a10) and STLF spill forwarding. */
    for (uint32_t j = 0u; j < len; ++j) {
        MInst *ins = &insts[j];
        if (ins->op == MI_NOP) continue;

        /* Fold `mov r, s` into immediately following single-use instruction when r is scratch (a9/a10)
         * or r is dead immediately after ins[j+1]. */
        if (ins->op == MI_RV32_MV && j + 1u < len) {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            if (d == s) { ins->op = MI_NOP; ins->op_count = 0u; continue; }
            MInst *nx = &insts[j + 1u];
            if (nx->op != MI_NOP && !xt_is_barrier(nx)) {
                bool nx_reads_d = (xt_inst_read_mask(nx) & (1u << ((uint32_t)d & 15u))) != 0u;
                bool nx_writes_d = (xt_inst_write_mask(nx) & (1u << ((uint32_t)d & 15u))) != 0u;
                bool d_dead_after = nx_writes_d;
                if (!d_dead_after) {
                    /* Check if d is overwritten before read later in block, or scratch at block end. */
                    bool is_scr = (d == XT_SCRATCH_GP0 || d == XT_SCRATCH_GP1);
                    for (uint32_t k = j + 2u; k < len; ++k) {
                        if (insts[k].op == MI_NOP) continue;
                        if (xt_inst_read_mask(&insts[k]) & (1u << ((uint32_t)d & 15u))) {
                            d_dead_after = false; break;
                        }
                        if (xt_inst_write_mask(&insts[k]) & (1u << ((uint32_t)d & 15u))) {
                            d_dead_after = true; break;
                        }
                        if (xt_is_barrier(&insts[k])) { d_dead_after = is_scr; break; }
                        if (k + 1u == len) d_dead_after = is_scr;
                    }
                    if (j + 2u == len) d_dead_after = is_scr;
                }
                if (nx_reads_d && d_dead_after) {
                    for (uint8_t k = 0u; k < nx->op_count; ++k) {
                        if (nx->ops[k].kind == MOP_PREG && nx->ops[k].is_use &&
                            !nx->ops[k].is_def && nx->ops[k].u.preg == d) {
                            nx->ops[k].u.preg = s;
                        }
                    }
                    ins->op = MI_NOP;
                    ins->op_count = 0u;
                    continue;
                }
            }
        }
    }

    /* 2. Intra-block STLF spill forwarding: s32i src, frame_base, off -> l32i dst, frame_base, off. */
    typedef struct { int64_t off; MPReg reg; } XtStlf;
    XtStlf stlf[16];
    uint32_t nstlf = 0u;
    for (uint32_t j = 0u; j < len; ++j) {
        MInst *ins = &insts[j];
        if (ins->op == MI_NOP) continue;
        if (xt_is_barrier(ins)) { nstlf = 0u; continue; }
        if (ins->op == MI_RV32_ST && !ins->is_volatile && ins->width == 4u &&
            ins->ops[1].kind == MOP_PREG && ins->ops[1].u.preg == frame_base &&
            ins->ops[2].kind == MOP_IMM) {
            int64_t off = ins->ops[2].u.imm;
            MPReg   src = ins->ops[0].u.preg;
            /* Purge any tracked 4-byte entry whose range overlaps [off, off + 4). */
            uint32_t out_n = 0u;
            for (uint32_t k = 0u; k < nstlf; ++k) {
                if (!(stlf[k].off + 4 > off && off + 4 > stlf[k].off)) {
                    stlf[out_n++] = stlf[k];
                }
            }
            nstlf = out_n;
            if (nstlf < 16u) { stlf[nstlf].off = off; stlf[nstlf].reg = src; nstlf++; }
            else { memmove(&stlf[0], &stlf[1], 15u * sizeof(XtStlf)); stlf[15].off = off; stlf[15].reg = src; }
            continue;
        }
        if (ins->op == MI_RV32_ST) {
            /* Non-frame store could alias an alloca slot on frame_base; conservatively clear. */
            nstlf = 0u;
            continue;
        }
        if (ins->op == MI_RV32_LD && !ins->is_volatile && ins->width == 4u &&
            ins->ops[1].kind == MOP_PREG && ins->ops[1].u.preg == frame_base &&
            ins->ops[2].kind == MOP_IMM) {
            int64_t off = ins->ops[2].u.imm;
            MPReg   dst = ins->ops[0].u.preg;
            MPReg   hit = MREG_NONE;
            for (uint32_t k = 0u; k < nstlf; ++k) {
                if (stlf[k].off == off) { hit = stlf[k].reg; break; }
            }
            if (hit != MREG_NONE) {
                if (hit == dst) {
                    ins->op = MI_NOP;
                    ins->op_count = 0u;
                } else {
                    *ins = minst_make_2(MI_RV32_MV, 4u, ins->loc_idx,
                        mop_preg_def(dst), mop_preg_use(hit));
                }
            }
        }
        uint32_t wm = xt_inst_write_mask(ins);
        if (wm & (1u << ((uint32_t)frame_base & 15u))) {
            nstlf = 0u;
        } else if (wm != 0u) {
            uint32_t out_n = 0u;
            for (uint32_t k = 0u; k < nstlf; ++k) {
                if ((wm & (1u << ((uint32_t)stlf[k].reg & 15u))) == 0u) {
                    stlf[out_n++] = stlf[k];
                }
            }
            nstlf = out_n;
        }
    }

    /* 3. Intra-block dead pure-def elimination (e.g. redundant movi a4, 0 before movi a4, 0). */
    for (uint32_t j = 0u; j < len; ++j) {
        if (insts[j].op == MI_NOP) continue;
        MPReg d = MREG_NONE;
        if (!xt_is_pure_def(&insts[j], &d)) continue;
        uint32_t dbit = (1u << ((uint32_t)d & 15u));
        bool dead = false;
        for (uint32_t k = j + 1u; k < len; ++k) {
            if (insts[k].op == MI_NOP) continue;
            if (xt_inst_read_mask(&insts[k]) & dbit) break;
            if (xt_inst_write_mask(&insts[k]) & dbit) { dead = true; break; }
            if (xt_is_barrier(&insts[k])) break;
        }
        if (dead) {
            insts[j].op = MI_NOP;
            insts[j].op_count = 0u;
        }
    }

    /* Compact MI_NOPs before scheduling. */
    uint32_t w = 0u;
    for (uint32_t j = 0u; j < len; ++j) {
        if (insts[j].op != MI_NOP) insts[w++] = insts[j];
    }
    blk->insts.len = w;
    len = w;

    /* 4. Intra-block load-use hazard scheduler (eliminates 1-cycle load-use interlocks!). */
    for (uint32_t i = 0u; i + 1u < len; ++i) {
        if (xt_is_barrier(&insts[i])) continue;
        MPReg ld_dst = MREG_NONE;
        if (!xt_is_load_latency(&insts[i], &ld_dst)) continue;
        uint32_t ld_bit = (1u << ((uint32_t)ld_dst & 15u));
        if ((xt_inst_read_mask(&insts[i + 1u]) & ld_bit) == 0u) continue;

        /* (a) Try pulling an independent instruction k >= i+2 forward into slot i+1. */
        bool fixed = false;
        uint32_t bw_r = 0u, bw_w = 0u;
        bool bw_has_store = false;
        for (uint32_t k = i + 1u; k < len && k <= i + 8u; ++k) {
            if (xt_is_barrier(&insts[k])) break;
            if (k >= i + 2u) {
                bool k_is_st = (insts[k].op == MI_RV32_ST);
                bool k_is_ld = (insts[k].op == MI_RV32_LD);
                uint32_t kr = xt_inst_read_mask(&insts[k]);
                uint32_t kw = xt_inst_write_mask(&insts[k]);
                if (!k_is_st && !(k_is_ld && bw_has_store) &&
                    (kr & ld_bit) == 0u &&
                    (kr & bw_w) == 0u &&
                    (kw & (bw_r | bw_w)) == 0u) {
                    MInst mv = insts[k];
                    memmove(&insts[i + 2u], &insts[i + 1u], (size_t)(k - (i + 1u)) * sizeof(MInst));
                    insts[i + 1u] = mv;
                    fixed = true;
                    break;
                }
            }
            bw_r |= xt_inst_read_mask(&insts[k]);
            bw_w |= xt_inst_write_mask(&insts[k]);
            if (insts[k].op == MI_RV32_ST) bw_has_store = true;
        }
        if (fixed) continue;

        /* (b) Try hoisting the load i backward past an independent instruction i-1. */
        if (i > 0u && !xt_is_barrier(&insts[i - 1u])) {
            bool prev_is_st = (insts[i - 1u].op == MI_RV32_ST);
            bool ld_is_mem  = (insts[i].op == MI_RV32_LD);
            if (!(ld_is_mem && prev_is_st)) {
                uint32_t pr = xt_inst_read_mask(&insts[i - 1u]);
                uint32_t pw = xt_inst_write_mask(&insts[i - 1u]);
                uint32_t lr = xt_inst_read_mask(&insts[i]);
                uint32_t lw = xt_inst_write_mask(&insts[i]);
                if ((lr & pw) == 0u && (lw & (pr | pw)) == 0u) {
                    MInst tmp = insts[i];
                    insts[i] = insts[i - 1u];
                    insts[i - 1u] = tmp;
                }
            }
        }
    }
}

bool pir_xtensa_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    bool use_fp = mf->has_alloca_dyn;
    uint32_t ns = mf->slots.len;
    uint32_t nb = mf->blocks.len;

    /* 0. Promote hottest 4B GP spill slots into unused a11 (leaf) and/or a15 (!use_fp)! */
    bool promoted_a15 = false;
    if (ns > 0u) {
        uint32_t *blk_w = (uint32_t *)calloc(nb, sizeof(uint32_t));
        uint8_t  *elig  = (uint8_t *)calloc(ns, sizeof(uint8_t));
        uint32_t *s_w   = (uint32_t *)calloc(ns, sizeof(uint32_t));
        MPReg    *promo = (MPReg *)malloc(ns * sizeof(MPReg));
        if (!blk_w || !elig || !s_w || !promo) abort();

        xt_compute_blk_weights(mf, blk_w);
        for (uint32_t s = 0u; s < ns; ++s) {
            elig[s]  = (mf->slots.data[s].is_spill && mf->slots.data[s].size == 4u) ? 1u : 0u;
            promo[s] = MREG_NONE;
        }

        uint32_t used_regs = mf->used_callee_gp_mask;
        for (uint32_t b = 0u; b < nb; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            uint32_t bw = blk_w[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_PREG) {
                        used_regs |= (1u << ((uint32_t)ins->ops[k].u.preg & 15u));
                    }
                }
                if (ins->op == MI_FRAME_ADDR && ins->op_count >= 2u && ins->ops[1].kind == MOP_SLOT) {
                    uint32_t sid = ins->ops[1].u.slot_id;
                    if (sid < ns) elig[sid] = 0u;
                } else if ((ins->op == MI_LOAD_SLOT || ins->op == MI_STORE_SLOT) &&
                           ins->op_count >= 2u && ins->ops[1].kind == MOP_SLOT) {
                    uint32_t sid = ins->ops[1].u.slot_id;
                    int64_t extra = (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM) ? ins->ops[2].u.imm : 0;
                    if (sid < ns) {
                        if (ins->width != 4u || extra != 0 || ins->is_volatile) elig[sid] = 0u;
                        else s_w[sid] += bw;
                    }
                }
            }
        }

        /* Candidate 1: a11 (free caller-saved scratch in leaf functions — zero save/restore!). */
        if (!mf->has_calls && (used_regs & (1u << 11u)) == 0u) {
            uint32_t best = UINT32_MAX, best_sc = 1u;
            for (uint32_t s = 0u; s < ns; ++s) {
                if (elig[s] && promo[s] == MREG_NONE && s_w[s] > best_sc) {
                    best_sc = s_w[s]; best = s;
                }
            }
            if (best != UINT32_MAX) promo[best] = XT_A(11u);
        }

        /* Candidate 2: a15 (callee-saved FP, completely free when !use_fp!). */
        if (!use_fp && (used_regs & (1u << 15u)) == 0u) {
            uint32_t best = UINT32_MAX, best_sc = 3u;
            for (uint32_t s = 0u; s < ns; ++s) {
                if (elig[s] && promo[s] == MREG_NONE && s_w[s] > best_sc) {
                    best_sc = s_w[s]; best = s;
                }
            }
            if (best != UINT32_MAX) {
                promo[best] = XT_FP;
                promoted_a15 = true;
            }
        }

        /* Rewrite promoted slots to register moves. */
        for (uint32_t b = 0u; b < nb; ++b) {
            MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                MInst *ins = &blk->insts.data[j];
                if ((ins->op == MI_LOAD_SLOT || ins->op == MI_STORE_SLOT) &&
                    ins->op_count >= 2u && ins->ops[1].kind == MOP_SLOT) {
                    uint32_t sid = ins->ops[1].u.slot_id;
                    if (sid < ns && promo[sid] != MREG_NONE) {
                        MPReg pr = promo[sid];
                        MPReg r  = ins->ops[0].u.preg;
                        if (ins->op == MI_LOAD_SLOT) {
                            *ins = minst_make_2(MI_COPY, 4u, ins->loc_idx, mop_preg_def(r), mop_preg_use(pr));
                        } else {
                            *ins = minst_make_2(MI_COPY, 4u, ins->loc_idx, mop_preg_def(pr), mop_preg_use(r));
                        }
                    }
                }
            }
        }

        free(blk_w); free(elig); free(s_w); free(promo);
    }

    /* 1. Collect used callee-saved GP registers (a12..a14, plus a15 when !use_fp). */
    MPReg cs_gp[5];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = 12u; r <= 14u; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = XT_A(r);
        }
    }
    if (promoted_a15 || (!use_fp && (mf->used_callee_gp_mask & (1u << 15u)) != 0u)) {
        cs_gp[n_cs_gp++] = XT_FP;
    }

    uint32_t va_nregs = (mf->is_variadic && mf->va_fixed_gp < 6u) ? (6u - mf->va_fixed_gp) : 0u;
    uint64_t va_save_bytes = (uint64_t)va_nregs * 4u;

    bool save_ra    = mf->has_calls;
    uint64_t static_out = mf->has_alloca_dyn ? 0u : mf->max_out_args_bytes;
    bool need_frame = save_ra || use_fp || va_save_bytes > 0u ||
                      mf->slots.len > 0u || n_cs_gp > 0u || static_out > 0u;

    int64_t fp_off = 0, ra_off = 0;
    int64_t cs_off[5];
    uint64_t cur = static_out;

    if (need_frame) {
        if (use_fp) {
            fp_off = (int64_t)cur;
            cur += 4u;
        }
        if (save_ra) {
            ra_off = (int64_t)cur;
            cur += 4u;
        }
        for (uint32_t i = 0u; i < n_cs_gp; ++i) {
            cs_off[i] = (int64_t)cur;
            cur += 4u;
        }
        /* 2. Assign small-first non-negative offsets to all local allocas & spill slots. */
        xt_layout_slots_pos(mf, &cur, 4u, 16u, 64u);
        cur = pir_frame_align_up_u64(cur, 4u);
    }

    uint64_t total_frame = need_frame ? pir_frame_align_up_u64(cur + va_save_bytes, 16u) : 0u;
    uint64_t va_save_off = (va_save_bytes > 0u) ? (total_frame - va_save_bytes) : total_frame;
    mf->local_frame_size = total_frame;

    MPReg frame_base = use_fp ? XT_FP : XT_SP;

    /* 3. Rewrite all blocks: prologue, frame pseudos, epilogue. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u && need_frame) {
            emit_add_off(&out, XT_SP, XT_SP, -(int64_t)total_frame, 0u);
            if (use_fp) {
                emit_slot_mem(&out, false, XT_FP, XT_SP, fp_off, 4u, false, false, 0u);
                PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, 0u,
                    mop_preg_def(XT_FP), mop_preg_use(XT_SP)));
            }
            if (save_ra) {
                emit_slot_mem(&out, false, XT_RA, frame_base, ra_off, 4u, false, false, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_slot_mem(&out, false, cs_gp[i], frame_base, cs_off[i], 4u, false, false, 0u);
            }
            if (va_nregs > 0u) {
                for (uint32_t k = 0u; k < va_nregs; ++k) {
                    MPReg reg = XT_A(2u + mf->va_fixed_gp + k);
                    int64_t off = (int64_t)va_save_off + (int64_t)(k * 4u);
                    emit_slot_mem(&out, false, reg, frame_base, off, 4u, false, false, 0u);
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
                    PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, loc, mop_preg_def(d), mop_preg_use(s)));
                }
            } else if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                emit_slot_mem(&out, true, dst, frame_base, off, ins.width, ins.is_signed, ins.is_volatile, loc);
            } else if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                emit_slot_mem(&out, false, src, frame_base, off, ins.width, false, ins.is_volatile, loc);
            } else if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                emit_add_off(&out, dst, frame_base, off, loc);
            } else if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = (int64_t)total_frame + ins.ops[1].u.imm;
                emit_slot_mem(&out, true, dst, frame_base, off, ins.width, false, false, loc);
            } else if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm;
                emit_slot_mem(&out, false, src, XT_SP, off, ins.width, false, false, loc);
            } else if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn) {
                    int64_t n = ins.ops[0].u.imm;
                    if (n > 0) emit_add_off(&out, XT_SP, XT_SP, -n, loc);
                }
            } else if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) {
                    int64_t n = ins.ops[0].u.imm;
                    if (n > 0) emit_add_off(&out, XT_SP, XT_SP, n, loc);
                }
            } else if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                int64_t va_off = (mf->va_fixed_gp < 6u)
                                 ? (int64_t)va_save_off
                                 : ((int64_t)total_frame + (int64_t)mf->va_fixed_stack_bytes);
                MPReg tmp = (ap == XT_SCRATCH_GP0) ? XT_SCRATCH_GP1 : XT_SCRATCH_GP0;
                emit_add_off(&out, tmp, frame_base, va_off, loc);
                emit_slot_mem(&out, false, tmp, ap, 0, 4u, false, false, loc);
            } else if (ins.op == MI_RV32_RET) {
                if (need_frame) {
                    if (use_fp) {
                        /* Reclaim any dynamic alloca_dyn so a1 points to static frame bottom. */
                        PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, loc,
                            mop_preg_def(XT_SP), mop_preg_use(XT_FP)));
                    }
                    for (uint32_t i = n_cs_gp; i > 0u; --i) {
                        emit_slot_mem(&out, true, cs_gp[i - 1u], XT_SP, cs_off[i - 1u], 4u, false, false, loc);
                    }
                    if (save_ra) {
                        emit_slot_mem(&out, true, XT_RA, XT_SP, ra_off, 4u, false, false, loc);
                    }
                    if (use_fp) {
                        emit_slot_mem(&out, true, XT_FP, XT_SP, fp_off, 4u, false, false, loc);
                    }
                    emit_add_off(&out, XT_SP, XT_SP, (int64_t)total_frame, loc);
                }
                PIR_VEC_PUSH(&out, ins);
            } else {
                PIR_VEC_PUSH(&out, ins);
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
        xt_peephole_and_schedule_block(blk, frame_base);
    }

    return true;
}
