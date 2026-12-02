/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * MIPS 32-bit (MIPS32r2 O32) Frame Layout & Prologue/Epilogue Lowering.
 *
 * Frame layout ($fp = $30 = incoming caller $sp, $sp always 16-byte aligned):
 *   [$fp + 16, $fp + ...]         : incoming overflow stack arguments
 *   [$fp + 0 .. $fp + 12]         : caller's mandatory 16-byte $a0..$a3 home area
 *                                   (used directly by variadic & inline-byval callees!)
 *   [$fp - 4]                     : saved $ra
 *   [$fp - 8]                     : saved $fp (previous frame pointer)
 *   [$fp - ...]                   : saved callee-saved GP ($s0..$s7) & FP ($f20..$f30 even)
 *   [$fp - ...]                   : local allocas & spill slots
 *   [$sp + 0 .. $sp + out_args-1] : outgoing arg home (16B) + overflow args (when !has_alloca_dyn)
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static void emit_add_off(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                         MPReg scratch, uint32_t loc) {
    pir_frame_emit_rv_add_off(out, 4u, -32768, 32767, dst, base, off, scratch, loc);
}

static void emit_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                            MPReg base, int64_t off, uint8_t width, bool is_signed,
                            MPReg addr_scratch, uint32_t loc) {
    bool is_fp = mips_is_fp_preg(reg);
    MOpcode op = is_fp ? (is_load ? MI_RV32_FLD : MI_RV32_FST)
                       : (is_load ? MI_RV32_LD  : MI_RV32_ST);
    uint8_t mw = is_fp ? ((width == 4u) ? 4u : 8u)
                       : ((width == 1u || width == 2u || width == 4u) ? width : 4u);
    MPReg breg = base;
    int64_t disp = off;
    if (disp < -32768 || disp > 32767) {
        emit_add_off(out, addr_scratch, base, disp, addr_scratch, loc);
        breg = addr_scratch;
        disp = 0;
    }
    MInst mi = minst_make_3(op, mw, loc,
        is_load ? mop_preg_def(reg) : mop_preg_use(reg),
        mop_preg_use(breg), mop_imm(disp));
    if (is_load && !is_fp) mi.is_signed = is_signed;
    PIR_VEC_PUSH(out, mi);
}

static void emit_sp_adj(MInstVec *out, int64_t delta, uint32_t loc) {
    if (delta == 0) return;
    emit_add_off(out, MIPS_SP, MIPS_SP, delta, MIPS_SCRATCH_GP1, loc);
}

static uint64_t mips32_preg_bit(MPReg p) {
    if (mips_is_fp_preg(p)) {
        return UINT64_C(1) << (32u + (mips_reg_num(p) & 31u));
    }
    uint32_t r = mips_reg_num(p) & 31u;
    if (r == 0u) return 0u; /* $0 is hardwired zero */
    return UINT64_C(1) << r;
}

static void mips32_inst_rw_masks(const MInst *ins, uint64_t *out_rd, uint64_t *out_wr) {
    uint64_t rd = 0u, wr = 0u;
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG) {
            uint64_t bit = mips32_preg_bit(ins->ops[k].u.preg);
            if (ins->ops[k].is_use) rd |= bit;
            if (ins->ops[k].is_def) wr |= bit;
        }
    }
    if (ins->op == MI_T2_SELECT || ins->op == MI_RV32_BCC || ins->op == MI_T2_BCI ||
        ins->op == MI_RV32_FEQ || ins->op == MI_RV32_FLT || ins->op == MI_RV32_FLE) {
        wr |= (UINT64_C(1) << 1u); /* $1 ($at) clobbered by macro expansions */
    }
    *out_rd = rd;
    *out_wr = wr;
}

static bool mips32_is_movable_alu(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_RV32_ADD:   case MI_RV32_SUB:   case MI_RV32_ADDI:
        case MI_RV32_AND:   case MI_RV32_OR:    case MI_RV32_XOR:
        case MI_RV32_ANDI:  case MI_RV32_ORI:   case MI_RV32_XORI:
        case MI_RV32_SLL:   case MI_RV32_SRL:   case MI_RV32_SRA:
        case MI_RV32_SLLI:  case MI_RV32_SRLI:  case MI_RV32_SRAI:
        case MI_RV32_SLT:   case MI_RV32_SLTU:
        case MI_RV32_SLTI:  case MI_RV32_SLTIU:
        case MI_RV32_SEQZ:  case MI_RV32_SNEZ:
        case MI_RV32_MV:    case MI_RV32_LI:    case MI_T2_EXT:
            break;
        default:
            return false;
    }
    uint64_t rd = 0u, wr = 0u;
    mips32_inst_rw_masks(ins, &rd, &wr);
    if ((wr & (UINT64_C(1) << 29u)) != 0u) return false; /* Never reorder $sp adjustments */
    if ((wr & (UINT64_C(1) << 1u)) != 0u)  return false; /* Never reorder $1 */
    return true;
}

static bool mips32_is_sched_barrier(const MInst *ins) {
    if (ins->is_call) return true;
    switch ((unsigned)ins->op) {
        case MI_RV32_BCC: case MI_T2_BCI: case MI_T2_FBC:
        case MI_RV32_J:   case MI_RV32_RET: case MI_RV32_UNIMP:
        case MI_RV32_CALL: case MI_RV32_CALL_IND:
        case MI_RV32_SWITCH_TBL: case MI_RV32_FENCE:
        case MI_RV32_ATOMIC_RMW: case MI_RV32_ATOMIC_CAS:
        case MI_RV32_MOV_SP:
            return true;
        default:
            return false;
    }
}

static void mips32_post_ra_opt(MFunc *mf) {
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];

        /* 1. Local peephole: ADDI 0, MV r,r, LI + SEH/SEB/ANDI fold, DIV+REM HI/LO reuse. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_RV32_ADDI && ins->op_count >= 3u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0) {
                if (ins->ops[0].u.preg == ins->ops[1].u.preg) ins->op = MI_NOP;
                else { ins->op = MI_RV32_MV; ins->op_count = 2u; }
            }
            if (ins->op == MI_RV32_MV && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[0].u.preg == ins->ops[1].u.preg) {
                ins->op = MI_NOP;
            }
            /* Fold LI r, imm followed by SEH/SEB r, r or ANDI r, r, mask. */
            if (ins->op == MI_RV32_LI && j + 1u < blk->insts.len &&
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
                } else if (ni->op == MI_RV32_ANDI && ni->op_count >= 3u &&
                           ni->ops[0].kind == MOP_PREG && ni->ops[0].u.preg == r &&
                           ni->ops[1].kind == MOP_PREG && ni->ops[1].u.preg == r &&
                           ni->ops[2].kind == MOP_IMM) {
                    uint32_t u = (uint32_t)ins->ops[1].u.imm & (uint32_t)ni->ops[2].u.imm;
                    ins->ops[1].u.imm = (int64_t)(int32_t)u;
                    ni->op = MI_NOP;
                }
            }
            /* DIV/DIVU + REM/REMU HI/LO reuse (saves 34 cycles per paired div/rem!). */
            if ((ins->op == MI_RV32_DIV || ins->op == MI_RV32_DIVU ||
                 ins->op == MI_RV32_REM || ins->op == MI_RV32_REMU) &&
                ins->aux_id == 0u && ins->op_count >= 3u &&
                ins->ops[1].kind == MOP_PREG && ins->ops[2].kind == MOP_PREG) {
                MPReg s1 = ins->ops[1].u.preg;
                MPReg s2 = ins->ops[2].u.preg;
                MPReg d0 = ins->ops[0].u.preg;
                bool is_s = (ins->op == MI_RV32_DIV || ins->op == MI_RV32_REM);
                MOpcode pair_op = (ins->op == MI_RV32_DIV)  ? MI_RV32_REM
                                : (ins->op == MI_RV32_DIVU) ? MI_RV32_REMU
                                : (ins->op == MI_RV32_REM)  ? MI_RV32_DIV : MI_RV32_DIVU;
                uint64_t src_mask = mips32_preg_bit(s1) | mips32_preg_bit(s2);
                if ((mips32_preg_bit(d0) & src_mask) == 0u) {
                    for (uint32_t k = j + 1u; k < blk->insts.len; ++k) {
                        MInst *ni = &blk->insts.data[k];
                        if (ni->op == MI_NOP) continue;
                        if (ni->op == pair_op && ni->aux_id == 0u && ni->op_count >= 3u &&
                            ni->ops[1].kind == MOP_PREG && ni->ops[1].u.preg == s1 &&
                            ni->ops[2].kind == MOP_PREG && ni->ops[2].u.preg == s2) {
                            ni->aux_id = 1u; /* Reuse HI/LO already computed! */
                            break;
                        }
                        if (ni->is_call || ni->op == MI_RV32_MUL || ni->op == MI_RV32_MULH ||
                            ni->op == MI_RV32_MULHU || ni->op == MI_T2_MUL_WIDE ||
                            ni->op == MI_RV32_DIV || ni->op == MI_RV32_DIVU ||
                            ni->op == MI_RV32_REM || ni->op == MI_RV32_REMU ||
                            mips32_is_sched_barrier(ni)) {
                            break;
                        }
                        uint64_t nrd = 0u, nwr = 0u;
                        mips32_inst_rw_masks(ni, &nrd, &nwr);
                        if ((nwr & src_mask) != 0u) break;
                        (void)is_s;
                    }
                }
            }
        }

        /* 2. Eliminate dead LI/MV overwritten in same block before any read. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op != MI_RV32_LI && ins->op != MI_RV32_MV) continue;
            if (ins->op_count < 2u || ins->ops[0].kind != MOP_PREG) continue;
            MPReg rd = ins->ops[0].u.preg;
            if (rd == MIPS_SP || rd == MIPS_ZERO) continue;
            uint64_t rbit = mips32_preg_bit(rd);
            bool overwritten = false;
            for (uint32_t k = j + 1u; k < blk->insts.len; ++k) {
                const MInst *ni = &blk->insts.data[k];
                if (ni->op == MI_NOP) continue;
                if (mips32_is_sched_barrier(ni)) break;
                uint64_t nrd = 0u, nwr = 0u;
                mips32_inst_rw_masks(ni, &nrd, &nwr);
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

        /* 3. Load-use pipeline scheduler: avoid 1-cycle MIPS32 M4K load-use interlock! */
        for (uint32_t i = 0u; i + 1u < blk->insts.len; ++i) {
            const MInst *ld = &blk->insts.data[i];
            if (ld->op != MI_RV32_LD && ld->op != MI_RV32_FLD) continue;
            if (ld->op_count < 2u || ld->ops[0].kind != MOP_PREG) continue;
            uint64_t ld_dst = mips32_preg_bit(ld->ops[0].u.preg);
            if (ld_dst == 0u) continue;
            uint64_t next_rd = 0u, next_wr = 0u;
            mips32_inst_rw_masks(&blk->insts.data[i + 1u], &next_rd, &next_wr);
            if ((next_rd & ld_dst) == 0u) continue; /* Already no load-use stall! */

            /* Try bubbling an independent movable ALU instruction from i+2..i+6 up to i+1. */
            bool fixed = false;
            uint32_t limit = (i + 7u < blk->insts.len) ? (i + 7u) : blk->insts.len;
            for (uint32_t k = i + 2u; k < limit; ++k) {
                if (mips32_is_sched_barrier(&blk->insts.data[k - 1u])) break;
                const MInst *cand = &blk->insts.data[k];
                if (!mips32_is_movable_alu(cand)) continue;
                uint64_t crd = 0u, cwr = 0u;
                mips32_inst_rw_masks(cand, &crd, &cwr);
                if ((crd & ld_dst) != 0u || (cwr & ld_dst) != 0u) continue;
                bool indep = true;
                for (uint32_t m = i + 1u; m < k; ++m) {
                    if (mips32_is_sched_barrier(&blk->insts.data[m])) { indep = false; break; }
                    uint64_t mrd = 0u, mwr = 0u;
                    mips32_inst_rw_masks(&blk->insts.data[m], &mrd, &mwr);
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
            /* Fallback: hoist load earlier by 1 slot past an independent movable ALU op at i-1. */
            if (!fixed && i > 0u && mips32_is_movable_alu(&blk->insts.data[i - 1u])) {
                bool prev_protects_load = (i >= 2u && (blk->insts.data[i - 2u].op == MI_RV32_LD ||
                                                       blk->insts.data[i - 2u].op == MI_RV32_FLD));
                if (!prev_protects_load) {
                    uint64_t prd = 0u, pwr = 0u, lrd = 0u, lwr = 0u;
                    mips32_inst_rw_masks(&blk->insts.data[i - 1u], &prd, &pwr);
                    mips32_inst_rw_masks(ld, &lrd, &lwr);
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
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    uint32_t nb = mf->blocks.len;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip[b]) continue;
        MBlock *blk = &mf->blocks.data[b];
        if (blk->insts.len < 2u) continue;
        MInst *br  = &blk->insts.data[blk->insts.len - 2u];
        MInst *jmp = &blk->insts.data[blk->insts.len - 1u];
        if (jmp->op != MI_RV32_J || jmp->op_count < 1u) continue;
        if (br->op != MI_RV32_BCC && br->op != MI_T2_BCI) continue;
        uint32_t t_raw = br->ops[3].u.block_id;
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
            if (br->op == MI_RV32_BCC) {
                br->ops[0].u.cond = pir_asm_invert_cond(br->ops[0].u.cond);
            } else {
                br->ops[2].u.cond = pir_asm_invert_cond(br->ops[2].u.cond);
            }
            br->ops[3].u.block_id  = f_raw;
            jmp->ops[0].u.block_id = t_raw;
        }
    }
    free(blk_redir);
    free(blk_skip);
}

bool pir_mips32_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    /* Collect callee-saved GP ($s0..$s7 = $16..$23) and FP ($f20..$f30 even) used. */
    MPReg cs_gp[8];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = 16u; r <= 23u; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = MIPS_GP(r);
        }
    }

    MPReg cs_fp[8];
    uint32_t n_cs_fp = 0u;
    for (uint32_t r = 20u; r <= 30u; r += 2u) {
        if ((mf->used_callee_fp_mask & (1u << r)) != 0u) {
            cs_fp[n_cs_fp++] = MIPS_FP(r);
        }
    }

    bool use_fp  = mf->has_alloca_dyn || mf->is_variadic;
    bool save_ra = mf->has_calls;
    bool need_frame = mf->has_calls || use_fp || mf->slots.len > 0u ||
                      n_cs_gp > 0u || n_cs_fp > 0u || mf->max_out_args_bytes > 0u;

    uint64_t cur_neg = 0u;
    int64_t ra_off = 0, fp_off = 0;
    int64_t cs_gp_off[8];
    int64_t cs_fp_off[8];

    if (need_frame) {
        if (save_ra) { cur_neg += 4u; ra_off = -(int64_t)cur_neg; }
        if (use_fp)  { cur_neg += 4u; fp_off = -(int64_t)cur_neg; }
        for (uint32_t i = 0u; i < n_cs_gp; ++i) {
            cur_neg += 4u;
            cs_gp_off[i] = -(int64_t)cur_neg;
        }
        if (n_cs_fp > 0u) {
            cur_neg = pir_frame_align_up_u64(cur_neg, 8u);
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                cur_neg += 8u;
                cs_fp_off[i] = -(int64_t)cur_neg;
            }
        }
        pir_frame_layout_slots_neg(mf, &cur_neg, 0, 1u, 16u, 64u);
    }

    uint64_t static_out = mf->has_alloca_dyn ? 0u : mf->max_out_args_bytes;
    uint64_t total_frame = need_frame ? pir_frame_align_up_u64(cur_neg + static_out, 16u) : 0u;
    mf->local_frame_size = total_frame;

    MPReg base_reg = use_fp ? MIPS_FP_REG : MIPS_SP;
    if (need_frame && !use_fp) {
        ra_off += (int64_t)total_frame;
        for (uint32_t i = 0u; i < n_cs_gp; ++i) cs_gp_off[i] += (int64_t)total_frame;
        for (uint32_t i = 0u; i < n_cs_fp; ++i) cs_fp_off[i] += (int64_t)total_frame;
        for (uint32_t i = 0u; i < mf->slots.len; ++i) mf->slots.data[i].fp_offset += (int64_t)total_frame;
    }

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u && need_frame) {
            emit_sp_adj(&out, -(int64_t)total_frame, 0u);
            if (use_fp) {
                emit_add_off(&out, MIPS_SCRATCH_GP1, MIPS_SP, (int64_t)total_frame, MIPS_SCRATCH_GP0, 0u);
                if (save_ra) {
                    emit_mem_at_off(&out, false, MIPS_RA, MIPS_SCRATCH_GP1, ra_off, 4u, false, MIPS_SCRATCH_GP0, 0u);
                }
                emit_mem_at_off(&out, false, MIPS_FP_REG, MIPS_SCRATCH_GP1, fp_off, 4u, false, MIPS_SCRATCH_GP0, 0u);
                PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, 0u,
                    mop_preg_def(MIPS_FP_REG), mop_preg_use(MIPS_SCRATCH_GP1)));

                if (mf->is_variadic && mf->va_fixed_gp < 4u) {
                    for (uint32_t k = mf->va_fixed_gp; k < 4u; ++k) {
                        emit_mem_at_off(&out, false, MIPS_GP(4u + k),
                                        MIPS_FP_REG, (int64_t)(k * 4u), 4u, false, MIPS_SCRATCH_GP1, 0u);
                    }
                }
            } else if (save_ra) {
                emit_mem_at_off(&out, false, MIPS_RA, MIPS_SP, ra_off, 4u, false, MIPS_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_mem_at_off(&out, false, cs_gp[i], base_reg, cs_gp_off[i], 4u, false, MIPS_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                emit_mem_at_off(&out, false, cs_fp[i], base_reg, cs_fp_off[i], 8u, false, MIPS_SCRATCH_GP1, 0u);
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) {
                continue;
            }
            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg;
                MPReg s = ins.ops[1].u.preg;
                if (d == s) continue;
                PIR_VEC_PUSH(&out, minst_make_2(mips_is_fp_preg(d) ? MI_RV32_FMV_RR : MI_RV32_MV, ins.width, loc,
                    mop_preg_def(d), mop_preg_use(s)));
                continue;
            }
            if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + ins.ops[2].u.imm;
                emit_add_off(&out, dst, base_reg, off, MIPS_SCRATCH_GP1, loc);
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                emit_mem_at_off(&out, true, dst, base_reg, off, ins.width, ins.is_signed, MIPS_SCRATCH_GP1, loc);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                MPReg atmp = (src == MIPS_SCRATCH_GP1) ? MIPS_T8 : MIPS_SCRATCH_GP1;
                emit_mem_at_off(&out, false, src, base_reg, off, ins.width, false, atmp, loc);
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm + (use_fp ? 0 : (int64_t)total_frame);
                emit_mem_at_off(&out, true, dst, base_reg, off, ins.width, false, MIPS_SCRATCH_GP1, loc);
                continue;
            }
            if (ins.op == MI_INARG_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm + (use_fp ? 0 : (int64_t)total_frame);
                emit_add_off(&out, dst, base_reg, off, MIPS_SCRATCH_GP1, loc);
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm;
                MPReg atmp = (src == MIPS_SCRATCH_GP1) ? MIPS_T8 : MIPS_SCRATCH_GP1;
                emit_mem_at_off(&out, false, src, MIPS_SP, off, ins.width, false, atmp, loc);
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap_ptr = ins.ops[0].u.preg;
                MPReg atmp = (ap_ptr == MIPS_SCRATCH_GP1) ? MIPS_T8 : MIPS_SCRATCH_GP1;
                int64_t va_off = (mf->va_fixed_gp < 4u)
                                 ? (int64_t)(mf->va_fixed_gp * 4u)
                                 : (int64_t)mf->va_fixed_stack_bytes;
                emit_add_off(&out, atmp, MIPS_FP_REG, va_off, atmp, loc);
                PIR_VEC_PUSH(&out, minst_make_3(MI_RV32_ST, 4u, loc,
                    mop_preg_use(atmp), mop_preg_use(ap_ptr), mop_imm(0)));
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn) {
                    emit_sp_adj(&out, -ins.ops[0].u.imm, loc);
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) {
                    emit_sp_adj(&out, ins.ops[0].u.imm, loc);
                }
                continue;
            }
            if (ins.op == MI_RV32_RET) {
                if (need_frame) {
                    for (uint32_t i = n_cs_fp; i > 0u; --i) {
                        emit_mem_at_off(&out, true, cs_fp[i - 1u], base_reg, cs_fp_off[i - 1u],
                                        8u, false, MIPS_SCRATCH_GP1, loc);
                    }
                    for (uint32_t i = n_cs_gp; i > 0u; --i) {
                        emit_mem_at_off(&out, true, cs_gp[i - 1u], base_reg, cs_gp_off[i - 1u],
                                        4u, false, MIPS_SCRATCH_GP1, loc);
                    }
                    if (save_ra) {
                        emit_mem_at_off(&out, true, MIPS_RA, base_reg, ra_off, 4u, false, MIPS_SCRATCH_GP1, loc);
                    }
                    if (use_fp) {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, loc,
                            mop_preg_def(MIPS_SCRATCH_GP1), mop_preg_use(MIPS_FP_REG)));
                        emit_mem_at_off(&out, true, MIPS_FP_REG, MIPS_SCRATCH_GP1, fp_off, 4u, false, MIPS_SCRATCH_GP0, loc);
                        PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, loc,
                            mop_preg_def(MIPS_SP), mop_preg_use(MIPS_SCRATCH_GP1)));
                    } else {
                        emit_sp_adj(&out, (int64_t)total_frame, loc);
                    }
                }
                PIR_VEC_PUSH(&out, ins);
                continue;
            }

            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }
    mips32_post_ra_opt(mf);
    return true;
}
