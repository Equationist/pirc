/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * SPARC 32-bit Big-Endian (SPARCv8) Frame Lowering & Post-RA Optimization.
 * Delegates frame layout to the shared SPARCv8/SPARCv9 register-window frame lowerer,
 * then runs local peephole and branch inversion (post-RA DAG scheduling runs in pir_sched_run).
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "backend/sparc32/sparc32_common.h"

#include <stdlib.h>

static void sparc32_post_ra_opt(MFunc *mf) {
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];

        /* 1. Local peephole: ADDI 0, MOV r,r, LI + EXT/ANDI fold. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_T2_ADDI && ins->op_count >= 3u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0) {
                if (ins->ops[0].u.preg == ins->ops[1].u.preg) ins->op = MI_NOP;
                else { ins->op = MI_T2_MOV; ins->op_count = 2u; }
            }
            if (ins->op == MI_T2_MOV && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[0].u.preg == ins->ops[1].u.preg) {
                ins->op = MI_NOP;
            }
            if (ins->op == MI_T2_LI && j + 1u < blk->insts.len &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_IMM) {
                MPReg r = ins->ops[0].u.preg;
                MInst *ni = &blk->insts.data[j + 1u];
                if (ni->op == MI_T2_EXT && ni->op_count >= 2u &&
                    ni->ops[0].kind == MOP_PREG && ni->ops[0].u.preg == r &&
                    ni->ops[1].kind == MOP_PREG && ni->ops[1].u.preg == r) {
                    uint32_t u = (uint32_t)ins->ops[1].u.imm;
                    if (ni->width == 1u) {
                        ins->ops[1].u.imm = ni->is_signed ? (int64_t)(int8_t)u : (int64_t)(uint8_t)u;
                    } else if (ni->width == 2u) {
                        ins->ops[1].u.imm = ni->is_signed ? (int64_t)(int16_t)u : (int64_t)(uint16_t)u;
                    }
                    ni->op = MI_NOP;
                } else if (ni->op == MI_T2_ANDI && ni->op_count >= 3u &&
                           ni->ops[0].kind == MOP_PREG && ni->ops[0].u.preg == r &&
                           ni->ops[1].kind == MOP_PREG && ni->ops[1].u.preg == r &&
                           ni->ops[2].kind == MOP_IMM) {
                    uint32_t u = (uint32_t)ins->ops[1].u.imm & (uint32_t)ni->ops[2].u.imm;
                    ins->ops[1].u.imm = (int64_t)(int32_t)u;
                    ni->op = MI_NOP;
                }
            }
        }

        /* 2. Dead overwritten LI/MOV elimination within same block. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op != MI_T2_LI && ins->op != MI_T2_MOV) continue;
            if (ins->op_count < 2u || ins->ops[0].kind != MOP_PREG) continue;
            MPReg rd = ins->ops[0].u.preg;
            if (rd <= 4u || rd == SPARC_SP || rd == SPARC_I(6u) || rd == SPARC_O7 || rd == SPARC_I7) continue;
            uint64_t rbit = sparc32_preg_bits(rd, 4u);
            bool overwritten = false;
            for (uint32_t k = j + 1u; k < blk->insts.len; ++k) {
                const MInst *ni = &blk->insts.data[k];
                if (ni->op == MI_NOP) continue;
                if (sparc32_is_barrier(ni)) break;
                uint64_t nrd = 0u, nwr = 0u;
                sparc32_inst_rw_masks(ni, &nrd, &nwr);
                if ((nrd & rbit) != 0u) break;
                if ((nwr & rbit) != 0u) { overwritten = true; break; }
            }
            if (overwritten) ins->op = MI_NOP;
        }

        /* Compact MI_NOPs out of block (post-RA DAG scheduling runs in pir_sched_run). */
        uint32_t wpos = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op != MI_NOP) blk->insts.data[wpos++] = blk->insts.data[j];
        }
        blk->insts.len = wpos;
    }

    /* 3. Branch inversion for fallthrough elision and hot loop backedges. */
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
    uint32_t nb = mf->blocks.len;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip[b]) continue;
        MBlock *blk = &mf->blocks.data[b];
        if (blk->insts.len < 2u) continue;
        MInst *br  = &blk->insts.data[blk->insts.len - 2u];
        MInst *jmp = &blk->insts.data[blk->insts.len - 1u];
        if (jmp->op != MI_T2_B || jmp->op_count < 1u) continue;
        uint32_t tgt_op_idx = UINT32_MAX;
        if (br->op == MI_T2_BC || br->op == MI_T2_BCI) tgt_op_idx = 3u;
        else if (br->op == MI_T2_BR_Z || br->op == MI_T2_BR_NZ) tgt_op_idx = 1u;
        else continue;

        uint32_t t_raw = br->ops[tgt_op_idx].u.block_id;
        uint32_t f_raw = jmp->ops[0].u.block_id;
        uint32_t rt = blk_redir[t_raw];
        uint32_t rf = blk_redir[f_raw];
        if (rt == rf) {
            blk->insts.data[blk->insts.len - 2u] = *jmp;
            blk->insts.len--;
            continue;
        }
        uint32_t next_live = b + 1u;
        while (next_live < nb && blk_skip[next_live]) next_live++;
        bool want_invert = false;
        if (rt == next_live && rf != next_live) {
            want_invert = true;
        } else if (rt != next_live && rf != next_live &&
                   ((rf <= b && rt > b) || (rf == b && rt != b))) {
            want_invert = true;
        }
        if (want_invert) {
            if (br->op == MI_T2_BC || br->op == MI_T2_BCI) {
                br->ops[2].u.cond = pir_asm_invert_cond(br->ops[2].u.cond);
            } else {
                br->op = (br->op == MI_T2_BR_Z) ? MI_T2_BR_NZ : MI_T2_BR_Z;
            }
            br->ops[tgt_op_idx].u.block_id = f_raw;
            jmp->ops[0].u.block_id         = t_raw;
        }
    }
    free(blk_redir);
    free(blk_skip);
}

bool pir_sparc32_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (!pir_frame_lower_sparc(mf, false)) return false;
    sparc32_post_ra_opt(mf);
    return true;
}
