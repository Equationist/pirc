/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * SPARC 64-bit Big-Endian (SPARCv9) Frame Lowering & Post-RA Optimization.
 * Delegates frame layout to the shared SPARCv8/SPARCv9 register-window frame lowerer,
 * resolves empty jump trampolines, and runs the shared post-RA peephole & branch-inversion pass.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>

static bool sparc64_post_ra_is_pure(const MInst *ins) {
    if (ins->op_count == 0u || ins->ops[0].kind != MOP_PREG) return false;
    MPReg rd = ins->ops[0].u.preg;
    if (rd >= 32u || rd <= 4u || rd == SPARC_SP || rd == SPARC_FP_REG ||
        rd == SPARC_O7 || rd == SPARC_I7) {
        return false;
    }
    switch ((unsigned)ins->op) {
        case MI_T2_LI:         case MI_T2_MOV:       case MI_T2_SYM_ADDR:
        case MI_T2_ADD:        case MI_T2_ADDI:      case MI_T2_SUB:
        case MI_T2_NEG:        case MI_T2_MUL:
        case MI_T2_AND:        case MI_T2_ANDI:      case MI_T2_OR:
        case MI_T2_ORI:        case MI_T2_XOR:       case MI_T2_XORI:
        case MI_T2_SHL:        case MI_T2_LSR:       case MI_T2_ASR:
        case MI_T2_SHLI:       case MI_T2_LSRI:      case MI_T2_ASRI:
        case MI_T2_EXT:        case MI_T2_CMP_SET:   case MI_T2_CMPI_SET:
        case MI_T2_SELECT:     case MI_T2_CMP_SELECT:
            return true;
        default:
            return false;
    }
}

static const PirPostRaOps SPARC64_POST_RA_OPS = {
    .op_j        = MI_T2_B,
    .op_bcc      = MI_T2_BC,
    .bcc_cond_op = 2u,
    .bcc_tgt_op  = 3u,
    .op_bci      = MI_T2_BCI,
    .bci_cond_op = 2u,
    .bci_tgt_op  = 3u,
    .op_br_z     = MI_T2_BR_Z,
    .op_br_nz    = MI_T2_BR_NZ,
    .op_mov      = MI_T2_MOV,
    .op_addi     = MI_T2_ADDI,
    .ptr_width   = 8u,
    .is_pure     = sparc64_post_ra_is_pure
};

static bool sparc64_block_falls_through(const MBlock *blk) {
    if (blk->insts.len == 0u) return true;
    MOpcode op = blk->insts.data[blk->insts.len - 1u].op;
    return op != MI_T2_B && op != MI_T2_RET && op != MI_T2_TRAP && op != MI_T2_SWITCH_TBL;
}

bool pir_sparc64_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (!pir_frame_lower_sparc(mf, true)) return false;

    uint32_t nb = mf->blocks.len;
    if (nb > 0u) {
        /* Redirect jump/branch/jtable targets past single-jump trampolines so post-RA
         * branch inversion sees true loop backedges and never falls into a skipped block. */
        uint32_t *blk_redir = NULL;
        bool     *blk_skip  = NULL;
        pir_asm_build_blk_redir(mf, MI_T2_B, &blk_redir, &blk_skip);
        for (uint32_t b = 0u; b < nb; ++b) {
            MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                MInst *ins = &blk->insts.data[j];
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id < nb) {
                        ins->ops[k].u.block_id = blk_redir[ins->ops[k].u.block_id];
                    }
                }
            }
        }
        for (uint32_t jt_i = 0u; jt_i < mf->jtables.len; ++jt_i) {
            MJTable *jt = &mf->jtables.data[jt_i];
            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                if (jt->targets[e] < nb) jt->targets[e] = blk_redir[jt->targets[e]];
            }
        }
        free(blk_redir);
        free(blk_skip);
    }

    pir_mir_post_ra_opt(mf, &SPARC64_POST_RA_OPS);

    /* Compact MI_NOPs out of all blocks. */
    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        uint32_t wpos = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op != MI_NOP) {
                blk->insts.data[wpos++] = blk->insts.data[j];
            }
        }
        blk->insts.len = wpos;
    }

    /* If post-RA DCE reduced block b into a single-jump trampoline [MI_T2_B dst] that
     * asm/encode will skip, restore an explicit jump on a falling-through predecessor b-1. */
    for (uint32_t b = nb; b > 1u; --b) {
        uint32_t bi = b - 1u;
        const MBlock *cur = &mf->blocks.data[bi];
        if (cur->insts.len == 1u && cur->insts.data[0].op == MI_T2_B &&
            cur->insts.data[0].op_count >= 1u &&
            cur->insts.data[0].ops[0].kind == MOP_BLOCK &&
            cur->insts.data[0].ops[0].u.block_id != bi) {
            MBlock *prev = &mf->blocks.data[bi - 1u];
            if (sparc64_block_falls_through(prev)) {
                mblock_push(prev, cur->insts.data[0]);
            }
        }
    }

    return true;
}
