/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * ARM Thumb-2 (ARMv7E-M, Cortex-M7 FPv5-D16 / Cortex-M3/M4) Frame Lowering.
 *
 * Stack Frame Layout (8-byte SP alignment maintained at every call site):
 *
 *   High addresses:
 *     [caller outgoing stack args]       <-- r7 + gp_saved_sz + fp_saved_sz + va_save_sz
 *     [va_save: r0..r3 (16B if variadic)]
 *     [saved VFP d8..d15 (8*n_fp bytes)]
 *     [saved GP r4..r11, r7, lr (8B-aligned via pad reg if odd count)]
 *   r7 (FP) ---------------------------- <-- sp right after prologue pushes
 *     [local allocas & spill slots]      <-- negative offsets from r7 (r7 - off)
 *     [dynamic alloca_dyn region]
 *     [outgoing stack args at sp + off]
 *   Low addresses (sp)
 */

#include "backend/backend.h"
#include "backend/isel_common.h"
#include "target/target.h"

#include <stdlib.h>
#include <string.h>

static void emit_add_fp_off(MInstVec *out, MPReg dst, MPReg base, int64_t off, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            PIR_VEC_PUSH(out, minst_make_2(MI_T2_MOV, 4u, loc, mop_preg_def(dst), mop_preg_use(base)));
        }
        return;
    }
    PIR_VEC_PUSH(out, minst_make_3(MI_T2_ADDI, 4u, loc, mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
}

static inline bool t2_preg_is_fp(MPReg r) {
    return r >= 32u && r < 64u;
}

/* =========================================================================
 * Fast-Path Leaf Shrink-Wrapping (Thumb-2)
 * =========================================================================
 * Moves callee-saved register pushes / SP frame setup out of entry guard
 * blocks that take an early leaf return (using only r0..r3 and caller-saved
 * r12/s0..s15), emitting bare `bx lr` in cloned early-return leaf blocks.
 */

static bool t2_sw_is_fp_preg(MPReg p) {
    return t2_preg_is_fp(p);
}

static uint32_t t2_sw_reg_num(MPReg p) {
    return (p < 16u) ? (uint32_t)p : (uint32_t)(p & 15u);
}

static bool t2_sw_is_cs_gp(MPReg p, const void *ctx) {
    (void)ctx;
    return !t2_preg_is_fp(p) && p >= T2_R4 && p <= T2_R11;
}

static bool t2_sw_is_cs_fp(MPReg p, const void *ctx) {
    (void)ctx;
    /* AAPCS callee-saved VFP regs: d8..d15 (even s16..s30: 40..47, odd s17..s31: 56..63). */
    return (p >= 40u && p < 48u) || (p >= 56u && p < 64u);
}

static bool t2_sw_is_safe_arg_gp(MPReg p, const void *ctx) {
    (void)ctx;
    /* Only AAPCS argument regs r0..r3 are safe deferred-copy sources (r12 may be
     * clobbered implicitly by pick_tmp in guard instructions). */
    return !t2_preg_is_fp(p) && p <= T2_R3;
}

static bool t2_sw_check_gp_reg(MPReg p, bool is_def, MOpcode op, const void *ctx) {
    (void)is_def; (void)op; (void)ctx;
    /* Forbid r12 (so pick_tmp always selects caller-saved r12 and never falls back to
     * callee-saved r11 before the prologue), plus SP, LR, and PC. */
    return p < T2_R12;
}

static bool t2_sw_inst_allowed(const MInst *ins, bool allow_branch) {
    if (ins->is_call || ins->is_volatile) return false;
    switch ((unsigned)ins->op) {
        case MI_NOP:
        case MI_COPY:
        case MI_T2_LI:
        case MI_T2_MOV:
        case MI_T2_ADD:
        case MI_T2_ADDI:
        case MI_T2_SUB:
        case MI_T2_NEG:
        case MI_T2_MUL:
        case MI_T2_MLA:
        case MI_T2_MLS:
        case MI_T2_DIV:
        case MI_T2_AND:
        case MI_T2_ANDI:
        case MI_T2_OR:
        case MI_T2_ORI:
        case MI_T2_XOR:
        case MI_T2_XORI:
        case MI_T2_SHL:
        case MI_T2_SHLI:
        case MI_T2_LSR:
        case MI_T2_LSRI:
        case MI_T2_ASR:
        case MI_T2_ASRI:
        case MI_T2_EXT:
        case MI_T2_CMP_SET:
        case MI_T2_CMPI_SET:
        case MI_T2_SELECT:
        case MI_T2_CMP_SELECT:
        case MI_T2_LD_IDX:
        case MI_T2_ST_IDX:
        case MI_T2_VMOV_F:
        case MI_T2_VMOV_G2S:
        case MI_T2_VMOV_S2G:
        case MI_T2_VMOV_G2D:
        case MI_T2_VMOV_D2G:
        case MI_T2_FADD:
        case MI_T2_FSUB:
        case MI_T2_FMUL:
        case MI_T2_FMADD:
        case MI_T2_FDIV:
        case MI_T2_FNEG:
        case MI_T2_FABS:
        case MI_T2_FSQRT:
        case MI_T2_FCVT_F2F:
        case MI_T2_FCMP_SET:
        case MI_T2_FSELECT:
            return true;
        case MI_T2_BITOP:
            return ins->aux_id != 4u; /* ctpop clobbers callee-saved r11/r10 */
        case MI_T2_SYM_ADDR:
            return ins->op_count >= 2u && ins->ops[1].kind == MOP_SYM &&
                   !ins->ops[1].u.sym.is_tls && !ins->ops[1].u.sym.use_got &&
                   (!ins->ops[1].u.sym.name ||
                    strncmp(ins->ops[1].u.sym.name, "__pir_lsda_", 11) != 0);
        case MI_T2_LD:
        case MI_T2_ST:
            return ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                   ins->ops[2].u.imm >= -255 && ins->ops[2].u.imm <= 4095;
        case MI_T2_VLD:
        case MI_T2_VST:
            return ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                   ins->ops[2].u.imm >= -1020 && ins->ops[2].u.imm <= 1020 &&
                   (ins->ops[2].u.imm & 3) == 0;
        case MI_T2_BC:
        case MI_T2_BCI:
        case MI_T2_FBC:
        case MI_T2_TST_BR:
        case MI_T2_BR_Z:
        case MI_T2_BR_NZ:
            return allow_branch;
        default:
            return false;
    }
}

static bool t2_sw_match_cond_br(const MInst *ins, uint32_t *out_tgt_op_idx) {
    switch ((unsigned)ins->op) {
        case MI_T2_BC:
            if ((ins->op_count == 4u || ins->op_count == 6u) &&
                ins->ops[3].kind == MOP_BLOCK) {
                *out_tgt_op_idx = 3u;
                return true;
            }
            return false;
        case MI_T2_BCI:
        case MI_T2_FBC:
        case MI_T2_TST_BR:
            if (ins->op_count == 4u && ins->ops[3].kind == MOP_BLOCK) {
                *out_tgt_op_idx = 3u;
                return true;
            }
            return false;
        case MI_T2_BR_Z:
        case MI_T2_BR_NZ:
            if (ins->op_count == 2u && ins->ops[1].kind == MOP_BLOCK) {
                *out_tgt_op_idx = 1u;
                return true;
            }
            return false;
        default:
            return false;
    }
}

static bool t2_sw_is_early_term(const MInst *ins) {
    return ins->op == MI_T2_RET && !ins->is_volatile;
}

static bool t2_sw_is_uncond_term(MOpcode lop) {
    return lop == MI_T2_B || lop == MI_T2_RET ||
           lop == MI_T2_TRAP || lop == MI_T2_SWITCH_TBL;
}

static bool t2_sw_reject_func_inst(const MInst *ins) {
    return ((ins->op == MI_T2_CALL || ins->op == MI_T2_CALL_IND) && ins->aux_id != 0u) ||
           (ins->op == MI_T2_SYM_ADDR && ins->op_count >= 2u &&
            ins->ops[1].kind == MOP_SYM && ins->ops[1].u.sym.name &&
            strncmp(ins->ops[1].u.sym.name, "__pir_lsda_", 11) == 0);
}

static void t2_add_succ_unique(MBlock *blk, uint32_t tgt) {
    for (uint32_t i = 0u; i < blk->succs.len; ++i) {
        if (blk->succs.data[i] == tgt) return;
    }
    PIR_VEC_PUSH(&blk->succs, tgt);
}

static void t2_add_pred_unique(MBlock *blk, uint32_t src) {
    for (uint32_t i = 0u; i < blk->preds.len; ++i) {
        if (blk->preds.data[i] == src) return;
    }
    PIR_VEC_PUSH(&blk->preds, src);
}

/* Rebuild MBlock::succs and MBlock::preds after CFG-mutating post-RA transforms
 * (shrink-wrapping, redundant zero-move diamond cleanup) so post-frame liveness
 * and emission stay exact. */
static void t2_rebuild_cfg(MFunc *mf) {
    uint32_t nb = mf->blocks.len;
    for (uint32_t b = 0u; b < nb; ++b) {
        mf->blocks.data[b].succs.len = 0u;
        mf->blocks.data[b].preds.len = 0u;
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        if (blk->insts.len == 0u) {
            if (b + 1u < nb) t2_add_succ_unique(blk, b + 1u);
            continue;
        }
        MOpcode last_op = MI_NOP;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op != MI_NOP) last_op = ins->op;
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id < nb) {
                    t2_add_succ_unique(blk, ins->ops[k].u.block_id);
                } else if (ins->ops[k].kind == MOP_JTABLE &&
                           ins->ops[k].u.jtable_id < mf->jtables.len) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                    if (jt->default_blk < nb) t2_add_succ_unique(blk, jt->default_blk);
                    for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                        if (jt->targets[e] < nb) t2_add_succ_unique(blk, jt->targets[e]);
                    }
                }
            }
        }
        if (!t2_sw_is_uncond_term(last_op) && b + 1u < nb) {
            t2_add_succ_unique(blk, b + 1u);
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t s = 0u; s < blk->succs.len; ++s) {
            uint32_t sb = blk->succs.data[s];
            if (sb < nb) t2_add_pred_unique(&mf->blocks.data[sb], b);
        }
    }
}

/* Post-RA Redundant Constant/Copy Diamond Elimination (Thumb-2 only).
 *
 * When block B branches on `rX == imm` (MI_T2_BR_Z / MI_T2_BR_NZ / MI_T2_BCI EQ/NE)
 * or `rX == rY` (MI_T2_BC EQ/NE) to block `eq_blk` which contains ONLY a single
 * redundant move setting `rX = imm` (or `rX = rY` / `rY = rX`) followed by a jump
 * or fallthrough to `merge_blk`, redirect B's equal-edge directly to `merge_blk`
 * and (when `eq_blk` has no other predecessors) turn `eq_blk` into a bare
 * `MI_T2_B merge_blk` trampoline so emission skips it and turns the diamond into
 * a clean triangle eligible for Thumb-2 IT-block if-conversion. */
static void t2_elim_redundant_zero_diamonds(MFunc *mf) {
    uint32_t nb = mf->blocks.len;
    if (nb < 3u) return;

    uint32_t *pred_cnt = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint8_t  *in_jtbl  = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    if (!pred_cnt || !in_jtbl) abort();

    bool any_changed = false;
    uint32_t max_iters = nb + 16u;

    for (uint32_t iter = 0u; iter < max_iters; ++iter) {
        memset(pred_cnt, 0, (size_t)nb * sizeof(uint32_t));
        memset(in_jtbl, 0, (size_t)nb * sizeof(uint8_t));
        pred_cnt[0] = 1u;

        for (uint32_t p = 0u; p < nb; ++p) {
            const MBlock *pb = &mf->blocks.data[p];
            MOpcode last_op = MI_NOP;
            for (uint32_t j = 0u; j < pb->insts.len; ++j) {
                const MInst *ins = &pb->insts.data[j];
                if (ins->op != MI_NOP) last_op = ins->op;
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id < nb) {
                        pred_cnt[ins->ops[k].u.block_id]++;
                    } else if (ins->ops[k].kind == MOP_JTABLE &&
                               ins->ops[k].u.jtable_id < mf->jtables.len) {
                        const MJTable *jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                        if (jt->default_blk < nb) {
                            pred_cnt[jt->default_blk]++;
                            in_jtbl[jt->default_blk] = 1u;
                        }
                        for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                            if (jt->targets[e] < nb) {
                                pred_cnt[jt->targets[e]]++;
                                in_jtbl[jt->targets[e]] = 1u;
                            }
                        }
                    }
                }
            }
            if (!t2_sw_is_uncond_term(last_op) && p + 1u < nb) {
                pred_cnt[p + 1u]++;
            }
        }

        bool changed = false;
        for (uint32_t b = 0u; b < nb && !changed; ++b) {
            MBlock *blk = &mf->blocks.data[b];
            uint32_t last_idx = UINT32_MAX, prev_idx = UINT32_MAX;
            for (uint32_t j = blk->insts.len; j-- > 0u; ) {
                if (blk->insts.data[j].op == MI_NOP) continue;
                if (last_idx == UINT32_MAX) last_idx = j;
                else { prev_idx = j; break; }
            }
            if (last_idx == UINT32_MAX) continue;

            uint32_t cbr_idx = last_idx;
            bool has_explicit_b = false;
            uint32_t fall_blk = b + 1u;
            if (blk->insts.data[last_idx].op == MI_T2_B &&
                blk->insts.data[last_idx].op_count >= 1u &&
                blk->insts.data[last_idx].ops[0].kind == MOP_BLOCK) {
                if (prev_idx == UINT32_MAX) continue;
                cbr_idx        = prev_idx;
                has_explicit_b = true;
                fall_blk       = blk->insts.data[last_idx].ops[0].u.block_id;
            }
            if (fall_blk >= nb) continue;

            const MInst *cbr = &blk->insts.data[cbr_idx];
            bool     cmp_is_imm     = false;
            bool     is_br_taken_eq = false;
            uint8_t  br_tgt_op_idx  = 0u;
            MPReg    rx             = MREG_NONE;
            MPReg    ry             = MREG_NONE;
            uint32_t cmp_imm        = 0u;
            uint32_t taken_blk      = UINT32_MAX;

            if ((cbr->op == MI_T2_BR_Z || cbr->op == MI_T2_BR_NZ) &&
                cbr->op_count == 2u &&
                cbr->ops[0].kind == MOP_PREG && cbr->ops[1].kind == MOP_BLOCK) {
                rx             = cbr->ops[0].u.preg;
                cmp_is_imm     = true;
                cmp_imm        = 0u;
                taken_blk      = cbr->ops[1].u.block_id;
                br_tgt_op_idx  = 1u;
                is_br_taken_eq = (cbr->op == MI_T2_BR_Z);
            } else if (cbr->op == MI_T2_BCI && cbr->op_count == 4u &&
                       cbr->ops[0].kind == MOP_PREG && cbr->ops[1].kind == MOP_IMM &&
                       cbr->ops[2].kind == MOP_COND && cbr->ops[3].kind == MOP_BLOCK &&
                       (cbr->ops[2].u.cond == MCOND_EQ || cbr->ops[2].u.cond == MCOND_NE)) {
                rx             = cbr->ops[0].u.preg;
                cmp_is_imm     = true;
                cmp_imm        = (uint32_t)cbr->ops[1].u.imm;
                taken_blk      = cbr->ops[3].u.block_id;
                br_tgt_op_idx  = 3u;
                is_br_taken_eq = (cbr->ops[2].u.cond == MCOND_EQ);
            } else if (cbr->op == MI_T2_BC && cbr->aux_id == 0u && cbr->op_count == 4u &&
                       cbr->ops[0].kind == MOP_PREG && cbr->ops[1].kind == MOP_PREG &&
                       cbr->ops[2].kind == MOP_COND && cbr->ops[3].kind == MOP_BLOCK &&
                       (cbr->ops[2].u.cond == MCOND_EQ || cbr->ops[2].u.cond == MCOND_NE)) {
                rx             = cbr->ops[0].u.preg;
                ry             = cbr->ops[1].u.preg;
                cmp_is_imm     = false;
                taken_blk      = cbr->ops[3].u.block_id;
                br_tgt_op_idx  = 3u;
                is_br_taken_eq = (cbr->ops[2].u.cond == MCOND_EQ);
            } else {
                continue;
            }

            if (rx >= 16u || rx == T2_SP || rx == T2_PC) continue;
            if (!cmp_is_imm && (ry >= 16u || ry == T2_SP || ry == T2_PC)) continue;
            if (taken_blk >= nb) continue;

            uint32_t eq_blk = is_br_taken_eq ? taken_blk : fall_blk;
            uint32_t ne_blk = is_br_taken_eq ? fall_blk  : taken_blk;
            if (eq_blk == 0u || eq_blk == b || eq_blk == ne_blk) continue;

            /* Inspect eq_blk: must contain ONLY the single redundant move + optional MI_T2_B. */
            MBlock *eb = &mf->blocks.data[eq_blk];
            const MInst *mov_ins = NULL;
            uint32_t merge_blk = UINT32_MAX;
            bool eb_ok = true;
            for (uint32_t j = 0u; j < eb->insts.len; ++j) {
                const MInst *ins = &eb->insts.data[j];
                if (ins->op == MI_NOP) continue;
                if (merge_blk != UINT32_MAX) { eb_ok = false; break; }
                if (ins->op == MI_T2_B && ins->op_count >= 1u && ins->ops[0].kind == MOP_BLOCK) {
                    merge_blk = ins->ops[0].u.block_id;
                    continue;
                }
                if (mov_ins != NULL) { eb_ok = false; break; }
                mov_ins = ins;
            }
            if (!eb_ok || mov_ins == NULL) continue;
            if (merge_blk == UINT32_MAX) {
                if (eq_blk + 1u >= nb) continue;
                merge_blk = eq_blk + 1u;
            }
            if (merge_blk >= nb || merge_blk == eq_blk) continue;

            bool is_redundant = false;
            if (cmp_is_imm) {
                is_redundant = (mov_ins->op == MI_T2_LI && mov_ins->op_count >= 2u &&
                                mov_ins->ops[0].kind == MOP_PREG &&
                                mov_ins->ops[0].u.preg == rx &&
                                mov_ins->ops[1].kind == MOP_IMM &&
                                (uint32_t)mov_ins->ops[1].u.imm == cmp_imm);
            } else {
                is_redundant = (mov_ins->op == MI_T2_MOV && mov_ins->op_count >= 2u &&
                                mov_ins->ops[0].kind == MOP_PREG &&
                                mov_ins->ops[1].kind == MOP_PREG &&
                                ((mov_ins->ops[0].u.preg == rx && mov_ins->ops[1].u.preg == ry) ||
                                 (mov_ins->ops[0].u.preg == ry && mov_ins->ops[1].u.preg == rx)));
            }
            if (!is_redundant) continue;

            bool single_pred = (pred_cnt[eq_blk] == 1u && !in_jtbl[eq_blk]);
            if (is_br_taken_eq) {
                blk->insts.data[cbr_idx].ops[br_tgt_op_idx].u.block_id = merge_blk;
                if (single_pred) {
                    eb->insts.len = 0u;
                    PIR_VEC_PUSH(&eb->insts, minst_make_1(MI_T2_B, 4u, 0u, mop_block(merge_blk)));
                }
                changed     = true;
                any_changed = true;
            } else if (has_explicit_b) {
                blk->insts.data[last_idx].ops[0].u.block_id = merge_blk;
                if (single_pred) {
                    eb->insts.len = 0u;
                    PIR_VEC_PUSH(&eb->insts, minst_make_1(MI_T2_B, 4u, 0u, mop_block(merge_blk)));
                }
                changed     = true;
                any_changed = true;
            } else if (single_pred) {
                PIR_VEC_PUSH(&blk->insts, minst_make_1(MI_T2_B, 4u, 0u, mop_block(merge_blk)));
                eb->insts.len = 0u;
                PIR_VEC_PUSH(&eb->insts, minst_make_1(MI_T2_B, 4u, 0u, mop_block(merge_blk)));
                changed     = true;
                any_changed = true;
            }
        }
        if (!changed) break;
    }

    free(pred_cnt);
    free(in_jtbl);
    if (any_changed) {
        t2_rebuild_cfg(mf);
    }
}

static bool t2_try_shrink_wrap(MFunc *mf, bool is_t2, bool has_prologue, bool use_fp,
                               uint32_t *out_prologue_blk, uint32_t *out_first_early_blk) {
    *out_prologue_blk    = 0u;
    *out_first_early_blk = UINT32_MAX;
    bool has_dbg = (mf->pir_fn && mf->pir_fn->dbg_id != PIR_INVALID_ID);
    if (!is_t2 || !has_prologue || use_fp || has_dbg || mf->dbg_vars.len > 0u ||
        mf->is_variadic || mf->has_alloca_dyn || mf->has_returns_twice_call ||
        mf->blocks.len < 2u) {
        return false;
    }
    static const PirShrinkWrapSpec spec = {
        .ctx                 = NULL,
        .max_b0              = 32u,
        .max_early           = 8u,
        .max_copies          = 8u,
        .max_chain           = 12u,
        .max_gp_regs         = 16u,
        .mov_rr_op           = MI_T2_MOV,
        .check_copy_width    = false,
        .uncond_br_op        = MI_T2_B,
        .uncond_br_width     = 4u,
        .li_retarget_op      = MI_NOP,
        .li_retarget_scratch = 0u,
        .is_fp_preg          = t2_sw_is_fp_preg,
        .reg_num             = t2_sw_reg_num,
        .is_cs_gp            = t2_sw_is_cs_gp,
        .is_cs_fp            = t2_sw_is_cs_fp,
        .is_safe_arg_gp      = t2_sw_is_safe_arg_gp,
        .check_gp_reg        = t2_sw_check_gp_reg,
        .op_needs_64         = NULL,
        .inst_allowed        = t2_sw_inst_allowed,
        .match_cond_br       = t2_sw_match_cond_br,
        .is_early_term       = t2_sw_is_early_term,
        .is_uncond_term      = t2_sw_is_uncond_term,
        .reject_func_inst    = t2_sw_reject_func_inst,
        .reg_dead_on_entry   = NULL,
    };
    if (!pir_frame_try_shrink_wrap(mf, &spec, out_prologue_blk, out_first_early_blk)) {
        return false;
    }
    t2_rebuild_cfg(mf);
    return true;
}

static void emit_slot_load(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                           uint8_t w, bool is_signed, uint32_t loc) {
    if (t2_preg_is_fp(dst)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_T2_VLD, (w == 8u) ? 8u : 4u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
    } else {
        MInst ld = minst_make_3(MI_T2_LD, (w <= 4u && w > 0u) ? w : 4u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(off));
        ld.is_signed = is_signed;
        if (ld.width == 4u && (base == T2_SP || base == T2_FP_REG)) {
            ld.aux_width = ((off & 7) == 0) ? 8u : ((off & 3) == 0) ? 4u : 1u;
        }
        PIR_VEC_PUSH(out, ld);
    }
}

static void emit_slot_store(MInstVec *out, MPReg src, MPReg base, int64_t off, uint8_t w, uint32_t loc) {
    if (t2_preg_is_fp(src)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_T2_VST, (w == 8u) ? 8u : 4u, loc,
            mop_preg_use(src), mop_preg_use(base), mop_imm(off)));
    } else {
        MInst st = minst_make_3(MI_T2_ST, (w <= 4u && w > 0u) ? w : 4u, loc,
            mop_preg_use(src), mop_preg_use(base), mop_imm(off));
        if (st.width == 4u && (base == T2_SP || base == T2_FP_REG)) {
            st.aux_width = ((off & 7) == 0) ? 8u : ((off & 3) == 0) ? 4u : 1u;
        }
        PIR_VEC_PUSH(out, st);
    }
}

static void emit_t2_epilogue(MInstVec *out, const MFunc *mf, bool use_fp,
                             uint64_t total_local, uint64_t gp_pad_bytes,
                             uint32_t gp_mask, uint32_t fp_first, uint32_t fp_cnt,
                             bool need_lr, MInst ret_ins, uint32_t loc) {
    if (use_fp) {
        if (total_local > 0u || mf->has_alloca_dyn) {
            PIR_VEC_PUSH(out, minst_make_2(MI_T2_MOV, 4u, loc,
                mop_preg_def(T2_SP), mop_preg_use(T2_FP_REG)));
        }
    } else if (total_local > 0u) {
        PIR_VEC_PUSH(out, minst_make_1(MI_T2_ADJ_SP, 4u, loc, mop_imm((int64_t)total_local)));
    }
    if (gp_pad_bytes > 0u) {
        PIR_VEC_PUSH(out, minst_make_1(MI_T2_ADJ_SP, 4u, loc, mop_imm((int64_t)gp_pad_bytes)));
    }
    if (mf->is_variadic) {
        if (gp_mask != 0u) {
            PIR_VEC_PUSH(out, minst_make_1(MI_T2_POP, 4u, loc, mop_imm((int64_t)gp_mask)));
        }
        if (fp_cnt > 0u) {
            PIR_VEC_PUSH(out, minst_make_2(MI_T2_VPOP, 8u, loc,
                mop_imm((int64_t)fp_first), mop_imm((int64_t)fp_cnt)));
        }
        PIR_VEC_PUSH(out, minst_make_1(MI_T2_ADJ_SP, 4u, loc, mop_imm(16)));
        PIR_VEC_PUSH(out, ret_ins); /* emits bx lr */
    } else {
        if (fp_cnt > 0u) {
            PIR_VEC_PUSH(out, minst_make_2(MI_T2_VPOP, 8u, loc,
                mop_imm((int64_t)fp_first), mop_imm((int64_t)fp_cnt)));
        }
        if (need_lr) {
            if (mf->target->arm_isa == PIR_ARM_ISA_V4T) {
                /* ARMv4T pop {..., pc} does not interwork; use pop {..., lr}; bx lr. */
                PIR_VEC_PUSH(out, minst_make_1(MI_T2_POP, 4u, loc, mop_imm((int64_t)gp_mask)));
                PIR_VEC_PUSH(out, ret_ins); /* emits bx lr */
            } else {
                /* Fast single-instruction return: pop {..., pc}! */
                uint32_t ret_mask = (gp_mask & ~(1u << 14u)) | (1u << 15u);
                PIR_VEC_PUSH(out, minst_make_1(MI_T2_POP, 4u, loc, mop_imm((int64_t)ret_mask)));
            }
        } else {
            if (gp_mask != 0u) {
                PIR_VEC_PUSH(out, minst_make_1(MI_T2_POP, 4u, loc, mop_imm((int64_t)gp_mask)));
            }
            PIR_VEC_PUSH(out, ret_ins); /* emits bx lr */
        }
    }
}

bool pir_thumb2_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;

    /* 1. Scan instructions to record any implicit assembler scratch usage (r11, r10, d15).
     *    pick_tmp prefers caller-saved r12 first, so r11 is ONLY clobbered by ops that
     *    unconditionally need 2 temps (ATOMIC_RMW, popcnt, f64 imm) or ops whose operands
     *    already occupy r12 (and r10 only if both r11 and r12 are operands).
     *    Note: Thumb-1 (ARMv6-M) marshals temps via pushed low regs and does not clobber r11. */
    if (mf->target->arch != PIR_ARCH_THUMB1) {
        for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_T2_FCVT_I2F || ins->op == MI_T2_FCVT_F2I ||
                    ins->op == MI_T2_PACK_S2) {
                    if (mf->target->caps.has_hw_fp) {
                        mf->used_callee_fp_mask |= (1u << 15u); /* s30/d15 asm scratch */
                    }
                }
                if (ins->op == MI_T2_ATOMIC_RMW ||
                    (ins->op == MI_T2_BITOP && ins->aux_id == 4u) ||
                    (ins->op == MI_T2_LOAD_IMM_FP && ins->width == 8u)) {
                    mf->used_callee_gp_mask |= (1u << 11u);
                }
                if (mf->target->arch == PIR_ARCH_ARM32 && !pir_arm_has_ldrex_subword(mf->target) &&
                    (ins->op == MI_T2_ATOMIC_RMW || ins->op == MI_T2_ATOMIC_CAS)) {
                    mf->used_callee_gp_mask |= (1u << 10u) | (1u << 11u);
                }
                if (ins->op == MI_T2_ATOMIC_RMW || ins->op == MI_T2_ATOMIC_CAS ||
                    ins->op == MI_T2_BITOP ||
                    ins->op == MI_T2_SWITCH_TBL || ins->op == MI_T2_MUL_WIDE ||
                    (mf->target->arch == PIR_ARCH_ARM32 && !pir_arm_has_sxt_uxt(mf->target) &&
                     (ins->op == MI_T2_MUL || ins->op == MI_T2_MLA)) ||
                    ins->op == MI_VA_START ||
                    (ins->op == MI_T2_SYM_ADDR && ins->op_count >= 2u &&
                     ins->ops[1].kind == MOP_SYM &&
                     ((ins->ops[1].u.sym.is_tls && pir_target_has_native_tls(mf->target)) ||
                      ins->ops[1].u.sym.offset < -32768 || ins->ops[1].u.sym.offset > 32767)) ||
                    ins->op == MI_T2_LD || ins->op == MI_T2_ST ||
                    (mf->target->arch == PIR_ARCH_ARM32 &&
                     (ins->op == MI_T2_LD_IDX || ins->op == MI_T2_ST_IDX)) ||
                    ins->op == MI_T2_VLD || ins->op == MI_T2_VST ||
                    ins->op == MI_LOAD_SLOT || ins->op == MI_STORE_SLOT ||
                    ins->op == MI_LOAD_INARG || ins->op == MI_STORE_OUTARG ||
                    ins->op == MI_FRAME_ADDR ||
                    ins->op == MI_T2_ADDI || ins->op == MI_T2_ANDI ||
                    ins->op == MI_T2_ORI || ins->op == MI_T2_XORI ||
                    ins->op == MI_T2_CMPI_SET || ins->op == MI_T2_BC || ins->op == MI_T2_BCI ||
                    ins->op == MI_T2_TST_BR || ins->op == MI_T2_CMP_SELECT) {
                    bool has_r11 = false, has_r12 = false;
                    for (uint8_t k = 0u; k < ins->op_count; ++k) {
                        if (ins->ops[k].kind == MOP_PREG) {
                            if (ins->ops[k].u.preg == T2_R11) has_r11 = true;
                            if (ins->ops[k].u.preg == T2_R12) has_r12 = true;
                        }
                    }
                    if (has_r12) {
                        mf->used_callee_gp_mask |= (1u << 11u); /* pick_tmp fallback from r12 */
                        if (has_r11 && mf->target->arch != PIR_ARCH_THUMB2) {
                            mf->used_callee_gp_mask |= (1u << 10u); /* pick_tmp 3rd-reg fallback (ARM32) */
                        }
                    }
                }
            }
        }
    } else {
        /* Thumb-1 MI_VA_START lowering uses T2_SCRATCH_GP1 (r11) when ap == T2_SCRATCH_GP0 (r12). */
        for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_VA_START && ins->op_count >= 1u &&
                    ins->ops[0].kind == MOP_PREG && ins->ops[0].u.preg == T2_SCRATCH_GP0) {
                    mf->used_callee_gp_mask |= (1u << 11u);
                }
            }
        }
    }

    /* 2. Decide whether we need frame pointer r7 (FP) or can address locals directly via SP.
     *    When !use_fp, locals sit at positive [sp + static_out .. sp + total_local), unlocking
     *    16-bit Thumb ldr/str [sp, #0..1020] and leaf functions with zero prologue/epilogue! */
    bool use_fp = mf->has_alloca_dyn || mf->is_variadic;
    if (mf->target->arch == PIR_ARCH_THUMB1 && (mf->used_callee_gp_mask & 0x0F00u) != 0u) {
        /* Thumb-1 MI_T2_PUSH/POP uses r7 to stage high regs r8..r11; ensure r7 is pushed/popped
         * without forcing a frame pointer (r7 stays allocatable when !use_fp). */
        mf->used_callee_gp_mask |= (1u << 7u);
    }

    /* 3. Assign offsets to all referenced local allocas & spill slots (small slots first!). */
    uint8_t *slot_used = mf->slots.len ? (uint8_t *)calloc(mf->slots.len, sizeof(uint8_t)) : NULL;
    if (mf->slots.len && !slot_used) abort();
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_SLOT && ins->ops[k].u.slot_id < mf->slots.len) {
                    slot_used[ins->ops[k].u.slot_id] = 1u;
                }
            }
        }
    }

    uint64_t static_out = use_fp ? 0u : pir_frame_align_up_u64(mf->max_out_args_bytes, 8u);
    uint64_t total_local = 0u;
    if (use_fp) {
        uint64_t cur = 0u;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t i = 0u; i < mf->slots.len; ++i) {
                if (slot_used && !slot_used[i]) continue;
                MStackSlot *sl = &mf->slots.data[i];
                uint64_t sz = sl->size > 0u ? sl->size : 1u;
                if ((pass == 0u) != (sz <= 64u)) continue;
                uint64_t al = sl->align > 0u ? (uint64_t)sl->align : 4u;
                if (al > 8u) al = 8u;
                cur = pir_frame_align_up_u64(cur + sz, al);
                sl->fp_offset = -(int64_t)cur;
            }
        }
        total_local = pir_frame_align_up_u64(cur, 8u);
    } else {
        /* Layout ascending from static_out with small slots closest to sp for 16-bit ldr/str! */
        uint64_t pos = static_out;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t i = 0u; i < mf->slots.len; ++i) {
                if (slot_used && !slot_used[i]) continue;
                MStackSlot *sl = &mf->slots.data[i];
                uint64_t sz = sl->size > 0u ? sl->size : 1u;
                if ((pass == 0u) != (sz <= 64u)) continue;
                uint64_t al = sl->align > 0u ? (uint64_t)sl->align : 4u;
                if (al > 8u) al = 8u;
                pos = pir_frame_align_up_u64(pos, al);
                sl->fp_offset = (int64_t)pos;
                pos += sz;
            }
        }
        total_local = pir_frame_align_up_u64(pos, 8u);
    }
    free(slot_used);
    mf->local_frame_size = total_local;

    /* 4. Compute saved VFP range (d8..d15) and saved GP mask. */
    uint32_t fp_mask = mf->target->caps.has_hw_fp ? (mf->used_callee_fp_mask & 0xFF00u) : 0u;
    uint32_t fp_first = 0u, fp_cnt = 0u;
    if (fp_mask != 0u) {
        uint32_t lo = 8u, hi = 15u;
        while (lo <= 15u && ((fp_mask & (1u << lo)) == 0u)) lo++;
        while (hi >= lo  && ((fp_mask & (1u << hi)) == 0u)) hi--;
        fp_first = lo;
        fp_cnt   = (hi - lo) + 1u;
    }
    uint64_t fp_saved_bytes = (uint64_t)fp_cnt * 8u;

    bool is_t2 = (mf->target->arch == PIR_ARCH_THUMB2);
    bool is_t1 = (mf->target->arch == PIR_ARCH_THUMB1);
    bool can_reclaim_r7_lr = is_t2 || (mf->target->arch == PIR_ARCH_ARM32);
    bool can_reclaim_r7    = can_reclaim_r7_lr || is_t1;
    bool need_lr = mf->has_calls || use_fp ||
                   (can_reclaim_r7_lr && (mf->used_callee_gp_mask & (1u << 14u)) != 0u);
    uint32_t gp_mask = (mf->used_callee_gp_mask & (can_reclaim_r7 ? 0x0FF0u : 0x0F70u)) |
                       (use_fp ? (1u << 7u) : 0u) |
                       (need_lr ? (1u << 14u) : 0u);
    uint64_t gp_pad_bytes = 0u;
    if (gp_mask != 0u && (pir_frame_popcount_u32(gp_mask) & 1u) != 0u) {
        /* Keep stack 8-byte aligned by including one extra non-return reg (r4..r7 preferred
         * so push/pop stays 16-bit!). On ARM32/Thumb-2, r12 is always a safe caller-saved pad
         * reg so r3 is never clobbered. On Thumb-1, never pick r3 if it may hold a return value
         * (e.g. i128 / multi-ret); fall back to an explicit 4-byte SP pad instead. */
        static const uint32_t PAD_CANDS_ARM_T2[] = { 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u };
        static const uint32_t PAD_CANDS_T1[]     = { 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u };
        const uint32_t *cands = is_t1 ? PAD_CANDS_T1 : PAD_CANDS_ARM_T2;
        size_t ncands = is_t1 ? (sizeof(PAD_CANDS_T1) / sizeof(PAD_CANDS_T1[0]))
                              : (sizeof(PAD_CANDS_ARM_T2) / sizeof(PAD_CANDS_ARM_T2[0]));
        bool padded = false;
        for (size_t k = 0u; k < ncands; ++k) {
            if ((gp_mask & (1u << cands[k])) == 0u) {
                gp_mask |= (1u << cands[k]);
                padded = true;
                break;
            }
        }
        if (!padded) {
            bool r3_may_be_ret = (!mf->pir_fn || mf->pir_fn->ret_count >= 2u ||
                                  mf->pir_fn->cabi_ret.kind != PIR_CABI_RET_NONE ||
                                  mf->pir_fn->ret_type.kind != PIR_TYPE_SCALAR ||
                                  mf->pir_fn->ret_type.u.scalar == PIR_SCALAR_I128);
            if (!r3_may_be_ret) {
                gp_mask |= (1u << 3u);
            } else {
                gp_pad_bytes = 4u;
            }
        }
    }
    uint64_t gp_saved_bytes = (uint64_t)pir_frame_popcount_u32(gp_mask) * 4u + gp_pad_bytes;
    uint64_t va_save_bytes  = mf->is_variadic ? 16u : 0u;

    /* Offset from frame_base (r7 if use_fp, else sp) to caller's first outgoing stack argument. */
    MPReg   frame_base = use_fp ? T2_FP_REG : T2_SP;
    int64_t inarg_base = (int64_t)((use_fp ? 0u : total_local) + gp_saved_bytes + fp_saved_bytes + va_save_bytes);

    bool has_prologue = (gp_mask != 0u || fp_cnt > 0u || gp_pad_bytes > 0u ||
                         use_fp || total_local > 0u);
    uint32_t prologue_blk = 0u, first_early_blk = UINT32_MAX;
    (void)t2_try_shrink_wrap(mf, is_t2, has_prologue, use_fp, &prologue_blk, &first_early_blk);

    /* Plan multi-return epilogue tail-merging (Thumb-2 only, where b.w reaches +-16MB):
     * when a full epilogue (including fused `pop {..., pc}` or `bx lr`, plus extra insts for
     * large SP adjustments) has >= 3 instructions and >= 2 non-early-return MI_T2_RET sites
     * require it, emit ONE shared epilogue block at the end of the function and branch to it
     * with `b`. Never merges shrink-wrapped early-return blocks; never interferes with
     * zero-frame tail-call sequences (`epi_len <= 2` whenever `can_tail_call` holds). */
    uint32_t orig_nblks     = mf->blocks.len;
    uint32_t shared_epi_blk = UINT32_MAX;
    if (is_t2 && has_prologue) {
        MInstVec tmp_epi = {0};
        emit_t2_epilogue(&tmp_epi, mf, use_fp, total_local, gp_pad_bytes,
                         gp_mask, fp_first, fp_cnt, need_lr,
                         minst_make(MI_T2_RET, 4u, 0u), 0u);
        uint32_t epi_len = tmp_epi.len;
        if (!use_fp && total_local > 4095u && (total_local & (total_local - 1u)) != 0u) {
            epi_len += 1u; /* non-mod-imm SP adjust expands to movw [+ movt] + add sp */
        }
        PIR_VEC_FREE(&tmp_epi);

        uint32_t n_ret = 0u;
        for (uint32_t b = 0u; b < orig_nblks; ++b) {
            if (b >= first_early_blk && b < prologue_blk) continue;
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (blk->insts.data[j].op == MI_T2_RET) n_ret++;
            }
        }
        if (epi_len >= 3u && n_ret >= 2u) {
            shared_epi_blk = orig_nblks;
        }
    }

    /* 5. Rewrite every block: emit prologue in prologue_blk, lower pseudos & epilogues
     *    (emitting bare `bx lr` in shrink-wrapped early-return blocks). */
    for (uint32_t b = 0u; b < orig_nblks; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == prologue_blk) {
            if (mf->is_variadic) {
                /* Save r0..r3 right below caller stack args for contiguous va_list. */
                MInst pva = minst_make(MI_T2_PUSH, 4u, 0u);
                pva.op_count = 1u; pva.ops[0] = mop_imm(0x000Fu); /* {r0, r1, r2, r3} */
                PIR_VEC_PUSH(&out, pva);
                if (fp_cnt > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_2(MI_T2_VPUSH, 8u, 0u,
                        mop_imm((int64_t)fp_first), mop_imm((int64_t)fp_cnt)));
                }
                if (gp_mask != 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_PUSH, 4u, 0u, mop_imm((int64_t)gp_mask)));
                }
            } else {
                /* Push GP before VFP so epilogue can vpop then single-inst pop {..., pc}! */
                if (gp_mask != 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_PUSH, 4u, 0u, mop_imm((int64_t)gp_mask)));
                }
                if (fp_cnt > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_2(MI_T2_VPUSH, 8u, 0u,
                        mop_imm((int64_t)fp_first), mop_imm((int64_t)fp_cnt)));
                }
            }
            if (gp_pad_bytes > 0u) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, 0u, mop_imm(-(int64_t)gp_pad_bytes)));
            }
            if (use_fp) {
                PIR_VEC_PUSH(&out, minst_make_2(MI_T2_MOV, 4u, 0u,
                    mop_preg_def(T2_FP_REG), mop_preg_use(T2_SP)));
            }
            if (total_local > 0u) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, 0u, mop_imm(-(int64_t)total_local)));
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
                    if (t2_preg_is_fp(d)) {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_T2_VMOV_F, ins.width == 8u ? 8u : 4u, loc,
                            mop_preg_def(d), mop_preg_use(s)));
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_T2_MOV, 4u, loc, mop_preg_def(d), mop_preg_use(s)));
                    }
                }
            } else if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                uint32_t o0 = out.len;
                emit_slot_load(&out, dst, frame_base, off, ins.width, ins.is_signed, loc);
                if (ins.is_volatile) {
                    for (uint32_t k = o0; k < out.len; ++k) out.data[k].is_volatile = true;
                }
            } else if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                uint32_t o0 = out.len;
                emit_slot_store(&out, src, frame_base, off, ins.width, loc);
                if (ins.is_volatile) {
                    for (uint32_t k = o0; k < out.len; ++k) out.data[k].is_volatile = true;
                }
            } else if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                emit_add_fp_off(&out, dst, frame_base, off, loc);
            } else if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = inarg_base + ins.ops[1].u.imm;
                emit_slot_load(&out, dst, frame_base, off, ins.width, false, loc);
            } else if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm;
                emit_slot_store(&out, src, T2_SP, off, ins.width, loc);
            } else if (ins.op == MI_CALL_ADJ_DOWN) {
                if (use_fp) {
                    int64_t n = ins.ops[0].u.imm;
                    if (n > 0) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, loc, mop_imm(-n)));
                    }
                }
            } else if (ins.op == MI_CALL_ADJ_UP) {
                if (use_fp) {
                    int64_t n = ins.ops[0].u.imm;
                    if (n > 0) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, loc, mop_imm(n)));
                    }
                }
            } else if (ins.op == MI_VA_START) {
                /* Store pointer to first variadic arg into *ap_ptr. */
                MPReg ap = ins.ops[0].u.preg;
                int64_t va_off = (int64_t)(gp_saved_bytes + fp_saved_bytes) +
                                 ((mf->va_fixed_gp < 4u)
                                  ? (int64_t)(mf->va_fixed_gp * 4u)
                                  : (int64_t)(16u + mf->va_fixed_stack_bytes));
                MPReg tmp = (ap == T2_SCRATCH_GP0) ? T2_SCRATCH_GP1 : T2_SCRATCH_GP0;
                emit_add_fp_off(&out, tmp, T2_FP_REG, va_off, loc);
                emit_slot_store(&out, tmp, ap, 0, 4u, loc);
            } else if (ins.op == MI_T2_RET) {
                if (b >= first_early_blk && b < prologue_blk) {
                    PIR_VEC_PUSH(&out, ins); /* shrink-wrapped early return: bare bx lr */
                    continue;
                }
                if (shared_epi_blk != UINT32_MAX) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_B, 4u, loc, mop_block(shared_epi_blk)));
                    continue;
                }
                emit_t2_epilogue(&out, mf, use_fp, total_local, gp_pad_bytes,
                                 gp_mask, fp_first, fp_cnt, need_lr, ins, loc);
            } else {
                PIR_VEC_PUSH(&out, ins);
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }

    if (shared_epi_blk != UINT32_MAX) {
        MBlock eb;
        memset(&eb, 0, sizeof(eb));
        eb.id    = shared_epi_blk;
        eb.label = "epilogue";
        emit_t2_epilogue(&eb.insts, mf, use_fp, total_local, gp_pad_bytes,
                         gp_mask, fp_first, fp_cnt, need_lr,
                         minst_make(MI_T2_RET, 4u, 0u), 0u);
        PIR_VEC_PUSH(&mf->blocks, eb);
        t2_rebuild_cfg(mf);
    }

    if (is_t2) {
        pir_mir_elim_redundant_moves(mf, PIR_ARCH_THUMB2);
        t2_elim_redundant_zero_diamonds(mf);
    }

    return true;
}
