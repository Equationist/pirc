/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * SPARC 32-bit Big-Endian (SPARCv8) Frame Lowering & Post-RA Optimization.
 * Delegates frame layout to the shared SPARCv8/SPARCv9 register-window frame lowerer,
 * then runs local peephole, LEON3 load-use scheduling, and branch inversion.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>

static uint64_t sparc32_preg_bits(MPReg p, uint8_t width) {
    if (p == SPARC_G0 || p >= 64u) return 0u;
    uint64_t m = UINT64_C(1) << p;
    if (p >= 32u && width == 8u && p + 1u < 64u) {
        m |= UINT64_C(1) << (p + 1u);
    }
    return m;
}

static void sparc32_inst_rw_masks(const MInst *ins, uint64_t *out_rd, uint64_t *out_wr) {
    uint64_t rd = 0u, wr = 0u;
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG) {
            uint8_t w = ins->width;
            if (ins->op == MI_T2_FCVT_F2F && k == 1u && ins->width == 4u) w = 8u;
            if ((ins->op == MI_T2_VMOV_G2D || ins->op == MI_T2_VMOV_D2G) && ins->ops[k].u.preg >= 32u) {
                w = 8u;
            }
            uint64_t bits = sparc32_preg_bits(ins->ops[k].u.preg, w);
            if (ins->ops[k].is_use) rd |= bits;
            if (ins->ops[k].is_def) wr |= bits;
        }
    }
    /* %g1..%g4 (and %f26..%f31 for FCVT) may be clobbered by macro expansions. */
    switch ((unsigned)ins->op) {
        case MI_T2_DIV: case MI_T2_MUL_WIDE: case MI_T2_ADJ_SP:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS: case MI_T2_SWITCH_TBL:
        case MI_T2_LOAD_IMM_FP:
            wr |= (UINT64_C(0xF) << 1u);
            break;
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
            wr |= (UINT64_C(0xF) << 1u) | (UINT64_C(0x3F) << 58u);
            break;
        default:
            break;
    }
    *out_rd = rd;
    *out_wr = wr;
}

static bool sparc32_is_movable_alu(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_T2_ADD:   case MI_T2_ADDI:  case MI_T2_SUB:  case MI_T2_NEG:
        case MI_T2_AND:   case MI_T2_ANDI:  case MI_T2_OR:   case MI_T2_ORI:
        case MI_T2_XOR:   case MI_T2_XORI:
        case MI_T2_SHL:   case MI_T2_LSR:   case MI_T2_ASR:
        case MI_T2_SHLI:  case MI_T2_LSRI:  case MI_T2_ASRI:
        case MI_T2_MOV:   case MI_T2_LI:    case MI_T2_EXT:
            break;
        default:
            return false;
    }
    uint64_t rd = 0u, wr = 0u;
    sparc32_inst_rw_masks(ins, &rd, &wr);
    if ((wr & (UINT64_C(1) << SPARC_SP)) != 0u) return false;
    if ((wr & (UINT64_C(1) << SPARC_I(6u))) != 0u) return false;
    if ((wr & (UINT64_C(0xF) << 1u)) != 0u) return false; /* %g1..%g4 */
    return true;
}

static bool sparc32_is_sched_barrier(const MInst *ins) {
    if (ins->is_call) return true;
    switch ((unsigned)ins->op) {
        case MI_T2_B:       case MI_T2_BC:       case MI_T2_BCI:
        case MI_T2_FBC:     case MI_T2_BR_Z:     case MI_T2_BR_NZ:
        case MI_T2_CALL:    case MI_T2_CALL_IND: case MI_T2_RET:
        case MI_T2_TRAP:    case MI_T2_PUSH:     case MI_T2_ADJ_SP:
        case MI_T2_SWITCH_TBL: case MI_T2_DMB:
        case MI_T2_ATOMIC_LD: case MI_T2_ATOMIC_ST:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
        case MI_T2_CMP_SET: case MI_T2_CMPI_SET: case MI_T2_FCMP_SET:
        case MI_T2_SELECT:  case MI_T2_CMP_SELECT: case MI_T2_FSELECT:
        case MI_T2_DIV:     case MI_T2_MUL_WIDE:
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
            return true;
        default:
            return false;
    }
}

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
                if (sparc32_is_sched_barrier(ni)) break;
                uint64_t nrd = 0u, nwr = 0u;
                sparc32_inst_rw_masks(ni, &nrd, &nwr);
                if ((nrd & rbit) != 0u) break;
                if ((nwr & rbit) != 0u) { overwritten = true; break; }
            }
            if (overwritten) ins->op = MI_NOP;
        }

        /* Compact MI_NOPs out of block. */
        uint32_t wpos = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op != MI_NOP) blk->insts.data[wpos++] = blk->insts.data[j];
        }
        blk->insts.len = wpos;

        /* 3. LEON3 load-use pipeline scheduler (1-cycle ld interlock). */
        for (uint32_t i = 0u; i + 1u < blk->insts.len; ++i) {
            const MInst *ld = &blk->insts.data[i];
            if (ld->op != MI_T2_LD && ld->op != MI_T2_VLD) continue;
            if (ld->op_count < 2u || ld->ops[0].kind != MOP_PREG) continue;
            uint64_t ld_dst = sparc32_preg_bits(ld->ops[0].u.preg, ld->width);
            if (ld_dst == 0u) continue;
            uint64_t next_rd = 0u, next_wr = 0u;
            sparc32_inst_rw_masks(&blk->insts.data[i + 1u], &next_rd, &next_wr);
            if ((next_rd & ld_dst) == 0u) continue;

            bool fixed = false;
            uint32_t limit = (i + 7u < blk->insts.len) ? (i + 7u) : blk->insts.len;
            for (uint32_t k = i + 2u; k < limit; ++k) {
                if (sparc32_is_sched_barrier(&blk->insts.data[k - 1u])) break;
                const MInst *cand = &blk->insts.data[k];
                if (!sparc32_is_movable_alu(cand)) continue;
                uint64_t crd = 0u, cwr = 0u;
                sparc32_inst_rw_masks(cand, &crd, &cwr);
                if ((crd & ld_dst) != 0u || (cwr & ld_dst) != 0u) continue;
                bool indep = true;
                for (uint32_t m = i + 1u; m < k; ++m) {
                    if (sparc32_is_sched_barrier(&blk->insts.data[m])) { indep = false; break; }
                    uint64_t mrd = 0u, mwr = 0u;
                    sparc32_inst_rw_masks(&blk->insts.data[m], &mrd, &mwr);
                    if ((cwr & mrd) != 0u || (crd & mwr) != 0u || (cwr & mwr) != 0u) {
                        indep = false; break;
                    }
                }
                if (indep) {
                    MInst saved = blk->insts.data[k];
                    for (uint32_t m = k; m > i + 1u; --m) blk->insts.data[m] = blk->insts.data[m - 1u];
                    blk->insts.data[i + 1u] = saved;
                    fixed = true;
                    break;
                }
            }
            if (!fixed && i > 0u && sparc32_is_movable_alu(&blk->insts.data[i - 1u])) {
                bool prev_protects_load = (i >= 2u && (blk->insts.data[i - 2u].op == MI_T2_LD ||
                                                       blk->insts.data[i - 2u].op == MI_T2_VLD));
                if (!prev_protects_load) {
                    uint64_t prd = 0u, pwr = 0u, lrd = 0u, lwr = 0u;
                    sparc32_inst_rw_masks(&blk->insts.data[i - 1u], &prd, &pwr);
                    sparc32_inst_rw_masks(ld, &lrd, &lwr);
                    if ((pwr & lrd) == 0u && (prd & lwr) == 0u && (pwr & lwr) == 0u) {
                        MInst tmp = blk->insts.data[i - 1u];
                        blk->insts.data[i - 1u] = blk->insts.data[i];
                        blk->insts.data[i] = tmp;
                    }
                }
            }
        }
    }

    /* 4. Branch inversion for fallthrough elision and hot loop backedges. */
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
