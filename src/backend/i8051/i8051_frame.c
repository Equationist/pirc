/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Intel 8051 / MCS-51 Frame Layout & Prologue/Epilogue Lowering.
 *
 * Dual-stack architecture:
 *   - Hardware IRAM SP (0x81, growing upward in 0x30..0xFF) holds LCALL/RET return addresses
 *     and (for leaf functions) fast 4-MC PUSH/POP saves of callee-saved IRAM pairs.
 *   - Software XDATA SP (SPX = I8051_SP at IRAM 0x0C:0x0D, growing downward from 0xFC00)
 *     holds local allocas, spills, dynamic allocas, outgoing/incoming stack arguments,
 *     and (for non-leaf functions) callee-saved register pairs so deep recursion never
 *     overflows the 208-byte IRAM stack.
 *
 * Frame layout WITHOUT FP (!use_fp; base = SPX):
 *   [SPX + total_frame ..]                                 : incoming stack arguments
 *   [SPX + static_out + local_sz .. + saved_cs_xdata - 2]  : saved callee-saved regs (if has_calls)
 *   [SPX + static_out .. SPX + static_out + local_sz - 2]  : local allocas & spill slots
 *   [SPX + 0 .. SPX + static_out - 2]                      : outgoing stack arguments
 *
 * Frame layout WITH FP (use_fp: has_alloca_dyn || is_variadic || has_va; base = FPX):
 *   [FPX + 2 ..]                                           : incoming stack arguments
 *   [FPX + 0]                                              : saved FPX
 *   [FPX - 2 .. FPX - saved_cs_xdata]                      : saved callee-saved regs (if has_calls)
 *   [FPX - saved_cs_xdata - local_sz .. -2]                : local allocas & spill slots
 *   [SPX + 0 .. SPX + static_out - 2]                      : outgoing stack arguments
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static void emit_add_imm(MInstVec *out, MPReg dst, MPReg base, int64_t off, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            PIR_VEC_PUSH(out, minst_make_2(MI_AVR_MOV, 2u, loc, mop_preg_def(dst), mop_preg_use(base)));
        }
        return;
    }
    PIR_VEC_PUSH(out, minst_make_3(MI_AVR_ADDI, 2u, loc,
        mop_preg_def(dst), mop_preg_use(base), mop_imm((int64_t)(int16_t)off)));
}

static void i8051_mark_if_cs(MFunc *mf, MPReg r) {
    if ((r >= I8051_R4 && r <= I8051_R9) || r == I8051_R13) {
        mf->used_callee_gp_mask |= (1u << r);
    }
}

static uint16_t i8051_inst_reads(const MFunc *mf, const MInst *ins) {
    if (ins->op == MI_NOP) return 0u;
    uint16_t mask = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use) {
            mask |= (uint16_t)(1u << ((uint32_t)ins->ops[k].u.preg & 15u));
        }
    }
    switch ((unsigned)ins->op) {
        case MI_AVR_CALL:
        case MI_AVR_ICALL:
            mask |= (uint16_t)((1u << I8051_R0) | (1u << I8051_R1) | (1u << I8051_R2) |
                               (1u << I8051_R3) | (1u << I8051_SP));
            break;
        case MI_AVR_RET: {
            /* Preserve SP, FP, callee-saved r4..r9, r13, and ONLY the active return regs! */
            uint32_t nret = 0u;
            if (mf && mf->pir_fn) {
                if (mf->pir_fn->cabi_ret.kind != PIR_CABI_RET_NONE) {
                    nret = 1u;
                } else {
                    nret = pir_fn_ret_count(mf->pir_fn);
                }
            } else {
                nret = 4u;
            }
            if (nret > 4u) nret = 4u;
            for (uint32_t r = 0u; r < nret; ++r) mask |= (uint16_t)(1u << r);
            mask |= (uint16_t)((1u << I8051_R4) | (1u << I8051_R5) | (1u << I8051_R6) | (1u << I8051_R7) |
                               (1u << I8051_R8) | (1u << I8051_R9) | (1u << I8051_R13) |
                               (1u << I8051_SP) | (1u << I8051_FP));
            break;
        }
        case MI_AVR_ADJ_SP:
        case MI_AVR_IN_SP:
            mask |= (uint16_t)(1u << I8051_SP);
            break;
        case MI_AVR_TRAP:
            mask = 0xFFFFu;
            break;
        default:
            break;
    }
    return mask;
}

static uint16_t i8051_inst_writes(const MInst *ins) {
    if (ins->op == MI_NOP) return 0u;
    uint16_t mask = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
            mask |= (uint16_t)(1u << ((uint32_t)ins->ops[k].u.preg & 15u));
        }
    }
    switch ((unsigned)ins->op) {
        case MI_AVR_CALL:
        case MI_AVR_ICALL:
            mask |= (uint16_t)((1u << I8051_R0) | (1u << I8051_R1) | (1u << I8051_R2) |
                               (1u << I8051_R3) | (1u << I8051_R10) | (1u << I8051_R11) |
                               (1u << I8051_R12));
            break;
        case MI_AVR_OUT_SP:
        case MI_AVR_ADJ_SP:
            mask |= (uint16_t)(1u << I8051_SP);
            break;
        default:
            break;
    }
    return mask;
}

static bool i8051_is_pure_reg_def(MOpcode op) {
    switch ((unsigned)op) {
        case MI_AVR_LI: case MI_AVR_MOV: case MI_AVR_SYM_ADDR:
        case MI_AVR_ADD: case MI_AVR_SUB: case MI_AVR_ADDI:
        case MI_AVR_AND: case MI_AVR_ANDI: case MI_AVR_OR: case MI_AVR_ORI:
        case MI_AVR_XOR: case MI_AVR_XORI:
        case MI_AVR_SHLI: case MI_AVR_SHRI: case MI_AVR_SARI:
        case MI_AVR_ZEXT8: case MI_AVR_SEXT8:
            return true;
        default:
            return false;
    }
}

static void i8051_peephole_block(const MFunc *mf, MBlock *blk, uint16_t live_out_mask) {
    uint32_t n = blk->insts.len;
    if (n == 0u) return;
    uint16_t *live_after = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
    if (!live_after) abort();

    for (uint32_t iter = 0u; iter < 3u; ++iter) {
        bool changed = false;
        /* Exact physical-register live-out mask (regalloc scratches r11..r13 never live out). */
        uint16_t live = (uint16_t)(live_out_mask &
            (uint16_t)~((1u << I8051_R11) | (1u << I8051_R12) | (1u << I8051_R13)));
        for (uint32_t j = n; j-- > 0u; ) {
            const MInst *ins = &blk->insts.data[j];
            live_after[j] = live;
            if (ins->op == MI_NOP) continue;
            uint16_t w = i8051_inst_writes(ins);
            uint16_t r = i8051_inst_reads(mf, ins);
            live = (uint16_t)((live & (uint16_t)~w) | r);
        }

        for (uint32_t j = 0u; j < n; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;

            if (i8051_is_pure_reg_def(ins->op) && ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def) {
                MPReg d = ins->ops[0].u.preg;
                if (d != I8051_SP && d != I8051_FP &&
                    (live_after[j] & (uint16_t)(1u << ((uint32_t)d & 15u))) == 0u) {
                    ins->op = MI_NOP;
                    changed = true;
                    continue;
                }
            }

            uint32_t k = j + 1u;
            while (k < n && blk->insts.data[k].op == MI_NOP) k++;
            if (k >= n) continue;
            MInst *nxt = &blk->insts.data[k];

            /* Pattern 1: MOV rT, rS; ST rT, disp(rB) with rT dead -> ST rS, disp(rB). */
            if (ins->op == MI_AVR_MOV && nxt->op == MI_AVR_ST) {
                MPReg rT = ins->ops[0].u.preg, rS = ins->ops[1].u.preg;
                MPReg st_s = nxt->ops[0].u.preg, st_b = nxt->ops[1].u.preg;
                if (st_s == rT && st_b != rT &&
                    (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u) {
                    nxt->ops[0].u.preg = rS;
                    ins->op = MI_NOP;
                    changed = true;
                    continue;
                }
            }

            /* Pattern 2: LD rT, disp(rB); MOV rD, rT with rT dead -> LD rD, disp(rB). */
            if (ins->op == MI_AVR_LD && nxt->op == MI_AVR_MOV) {
                MPReg rT = ins->ops[0].u.preg;
                MPReg rD = nxt->ops[0].u.preg, mv_s = nxt->ops[1].u.preg;
                if (mv_s == rT &&
                    (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u) {
                    ins->ops[0].u.preg = rD;
                    nxt->op = MI_NOP;
                    changed = true;
                    continue;
                }
            }

            /* Pattern 3: ADDI rD, rA, imm1; ADDI rD, rD, imm2 -> ADDI rD, rA, imm1+imm2. */
            if (ins->op == MI_AVR_ADDI && nxt->op == MI_AVR_ADDI &&
                ins->width == nxt->width &&
                ins->ops[0].u.preg == nxt->ops[0].u.preg &&
                ins->ops[0].u.preg == nxt->ops[1].u.preg) {
                int16_t sum = (int16_t)((uint16_t)ins->ops[2].u.imm + (uint16_t)nxt->ops[2].u.imm);
                if (ins->width == 1u) sum = (int16_t)(uint8_t)sum;
                if (sum == 0) {
                    if (ins->ops[0].u.preg == ins->ops[1].u.preg) {
                        ins->op = MI_NOP;
                    } else {
                        ins->op = MI_AVR_MOV;
                        ins->op_count = 2u;
                    }
                } else {
                    ins->ops[2].u.imm = (int64_t)sum;
                }
                nxt->op = MI_NOP;
                changed = true;
                continue;
            }

            /* Pattern 4: MOV rD, rA; ZEXT8 rD, rD -> ZEXT8 rD, rA. */
            if (ins->op == MI_AVR_MOV && nxt->op == MI_AVR_ZEXT8 &&
                ins->ops[0].u.preg == nxt->ops[0].u.preg &&
                ins->ops[0].u.preg == nxt->ops[1].u.preg) {
                nxt->ops[1].u.preg = ins->ops[1].u.preg;
                ins->op = MI_NOP;
                changed = true;
                continue;
            }

            /* Pattern 5: ADDI(w=2) rD, rA, imm; ZEXT8 rD, rD -> ADDI(w=1) rD, rA, imm; ZEXT8 rD, rD. */
            if (ins->op == MI_AVR_ADDI && ins->width == 2u && nxt->op == MI_AVR_ZEXT8 &&
                ins->ops[0].u.preg == nxt->ops[0].u.preg &&
                ins->ops[0].u.preg == nxt->ops[1].u.preg) {
                ins->width = 1u;
                changed = true;
                continue;
            }

            /* Pattern 6: ZEXT8 rD, rA; BR_CMP(w=2) rD, #imm8, cc, tgt -> BR_CMP(w=1) unsigned cc! */
            if (ins->op == MI_AVR_ZEXT8 && nxt->op == MI_AVR_BR_CMP && nxt->width == 2u &&
                nxt->ops[0].kind == MOP_PREG && nxt->ops[0].u.preg == ins->ops[0].u.preg &&
                nxt->ops[1].kind == MOP_IMM) {
                uint16_t uimm = (uint16_t)(nxt->ops[1].u.imm & 0xFFFF);
                if (uimm <= 255u) {
                    MCond cc = nxt->ops[2].u.cond;
                    MCond ucc = cc;
                    bool ok = true;
                    if (cc == MCOND_LT)      ucc = MCOND_CC;
                    else if (cc == MCOND_GE) ucc = MCOND_CS;
                    else if (cc == MCOND_LE) ucc = MCOND_LS;
                    else if (cc == MCOND_GT) ucc = MCOND_HI;
                    else if (cc != MCOND_EQ && cc != MCOND_NE && cc != MCOND_CC &&
                             cc != MCOND_CS && cc != MCOND_HI && cc != MCOND_LS) ok = false;
                    if (ok) {
                        nxt->width = 1u;
                        nxt->ops[2].u.cond = ucc;
                        changed = true;
                        continue;
                    }
                }
            }

            /* Pattern 7: ADDI(w=2) rT, rB, d1; LD/ST [rT + d2] with rT dead -> LD/ST [rB + d1+d2]. */
            if (ins->op == MI_AVR_ADDI && ins->width == 2u &&
                (nxt->op == MI_AVR_LD || nxt->op == MI_AVR_ST)) {
                MPReg rT = ins->ops[0].u.preg, rB = ins->ops[1].u.preg;
                MPReg mem_b = nxt->ops[1].u.preg;
                bool rT_dead = ((live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u);
                if (nxt->op == MI_AVR_LD && mem_b == rT &&
                    (rT_dead || nxt->ops[0].u.preg == rT)) {
                    int16_t dsum = (int16_t)((uint16_t)ins->ops[2].u.imm + (uint16_t)nxt->ops[2].u.imm);
                    nxt->ops[1].u.preg = rB;
                    nxt->ops[2].u.imm  = (int64_t)dsum;
                    ins->op = MI_NOP;
                    changed = true;
                    continue;
                }
                if (nxt->op == MI_AVR_ST && mem_b == rT && nxt->ops[0].u.preg != rT && rT_dead) {
                    int16_t dsum = (int16_t)((uint16_t)ins->ops[2].u.imm + (uint16_t)nxt->ops[2].u.imm);
                    nxt->ops[1].u.preg = rB;
                    nxt->ops[2].u.imm  = (int64_t)dsum;
                    ins->op = MI_NOP;
                    changed = true;
                    continue;
                }
            }

            /* Pattern 8: 32-bit chained ADD fusion (27 MC -> 12 MC!):
             *   i0: ADD/ADDI(w=2) dlo, alo, blo_or_imm
             *   i1: CMP_SET(w=2)  cy, dlo, cmp_rhs, CC
             *   i2: ADD/ADDI(w=2) thi, ahi, bhi_or_imm
             *   i3: ADD(w=2)      dhi, thi, cy  (or cy, thi)
             * -> single MI_AVR_ADD32(dlo, dhi, alo, ahi, blo_or_imm, bhi_or_imm)! */
            if ((ins->op == MI_AVR_ADD || ins->op == MI_AVR_ADDI) && ins->width == 2u &&
                nxt->op == MI_AVR_CMP_SET && nxt->width == 2u &&
                nxt->ops[3].u.cond == MCOND_CC) {
                uint32_t k2 = k + 1u;
                while (k2 < n && blk->insts.data[k2].op == MI_NOP) k2++;
                uint32_t k3 = (k2 < n) ? (k2 + 1u) : n;
                while (k3 < n && blk->insts.data[k3].op == MI_NOP) k3++;
                if (k3 < n) {
                    MInst *i2 = &blk->insts.data[k2];
                    MInst *i3 = &blk->insts.data[k3];
                    MPReg dlo = ins->ops[0].u.preg;
                    MPReg alo = ins->ops[1].u.preg;
                    MPReg cy  = nxt->ops[0].u.preg;
                    bool cmp_ok = (nxt->ops[1].u.preg == dlo && cy != dlo);
                    if (cmp_ok) {
                        if (ins->op == MI_AVR_ADD) {
                            MPReg blo = ins->ops[2].u.preg;
                            cmp_ok = (nxt->ops[2].kind == MOP_PREG &&
                                      nxt->ops[2].u.preg != dlo &&
                                      (nxt->ops[2].u.preg == alo || nxt->ops[2].u.preg == blo));
                        } else {
                            cmp_ok = (nxt->ops[2].kind == MOP_IMM &&
                                      ((uint16_t)nxt->ops[2].u.imm == (uint16_t)ins->ops[2].u.imm));
                        }
                    }
                    if (cmp_ok &&
                        (i2->op == MI_AVR_ADD || i2->op == MI_AVR_ADDI) && i2->width == 2u &&
                        i3->op == MI_AVR_ADD && i3->width == 2u) {
                        MPReg thi = i2->ops[0].u.preg;
                        MPReg ahi = i2->ops[1].u.preg;
                        MPReg dhi = i3->ops[0].u.preg;
                        bool i2_ok = (thi != dlo && thi != cy && ahi != dlo && ahi != cy);
                        if (i2_ok && i2->op == MI_AVR_ADD) {
                            MPReg bhi = i2->ops[2].u.preg;
                            if (bhi == dlo || bhi == cy) i2_ok = false;
                        }
                        bool i3_ok = ((i3->ops[1].u.preg == thi && i3->ops[2].u.preg == cy) ||
                                      (i3->ops[1].u.preg == cy  && i3->ops[2].u.preg == thi));
                        bool cy_dead  = (cy == dhi) ||
                                        ((live_after[k3] & (uint16_t)(1u << ((uint32_t)cy & 15u))) == 0u);
                        bool thi_dead = (thi == dhi) ||
                                        ((live_after[k3] & (uint16_t)(1u << ((uint32_t)thi & 15u))) == 0u);
                        if (i2_ok && i3_ok && dhi != dlo && cy_dead && thi_dead) {
                            MOperand op_blo = ins->ops[2];
                            MOperand op_bhi = i2->ops[2];
                            ins->op       = MI_AVR_ADD32;
                            ins->width    = 2u;
                            ins->op_count = 6u;
                            ins->ops[0]   = mop_preg_def(dlo);
                            ins->ops[1]   = mop_preg_def(dhi);
                            ins->ops[2]   = mop_preg_use(alo);
                            ins->ops[3]   = mop_preg_use(ahi);
                            ins->ops[4]   = op_blo;
                            ins->ops[5]   = op_bhi;
                            nxt->op = MI_NOP;
                            i2->op  = MI_NOP;
                            i3->op  = MI_NOP;
                            changed = true;
                            continue;
                        }
                    }
                }
            }
        }
        if (!changed) break;
    }

    free(live_after);
}

bool pir_i8051_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    bool has_va = false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_VA_START) has_va = true;

            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG) {
                    i8051_mark_if_cs(mf, ins->ops[k].u.preg);
                }
            }
        }
    }

    MPReg cs_gp[7];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = 4u; r <= 9u; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = I8051_GP(r);
        }
    }
    if ((mf->used_callee_gp_mask & (1u << I8051_R13)) != 0u) {
        cs_gp[n_cs_gp++] = I8051_R13;
    }

    bool use_fp = mf->has_alloca_dyn || mf->is_variadic || has_va;
    /* Leaf functions without FP save callee-saved pairs on fast IRAM hardware stack (4 MC/pair).
     * Non-leaf functions save callee-saved pairs on XDATA SPX stack so deep recursion never
     * overflows the 208-byte IRAM hardware stack. */
    bool cs_on_xdata = mf->has_calls || use_fp;
    MPReg frame_base = use_fp ? I8051_FP : I8051_SP;

    uint64_t saved_cs_xdata = cs_on_xdata ? ((uint64_t)n_cs_gp * 2u) : 0u;
    uint64_t static_out     = mf->has_alloca_dyn ? 0u : pir_frame_align_up_u64(mf->max_out_args_bytes, 2u);
    uint64_t local_sz       = 0u;
    uint64_t total_sub_sp   = 0u;
    int64_t  inarg_base     = 0;

    if (use_fp) {
        uint64_t cur = 0u;
        pir_frame_layout_slots_neg(mf, &cur, -(int64_t)saved_cs_xdata, 2u, 2u, 64u);
        local_sz     = pir_frame_align_up_u64(cur, 2u);
        total_sub_sp = saved_cs_xdata + local_sz + static_out;
        /* [FPX + 0] = saved FPX; [FPX + 2 ..] = incoming stack args (return PC is on IRAM SP!) */
        inarg_base   = 2;
    } else {
        uint64_t pos = static_out;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                MStackSlot *sl = &mf->slots.data[s];
                uint64_t sz = pir_frame_align_up_u64(sl->size > 0u ? sl->size : 2u, 2u);
                if ((pass == 0u) != (sz <= 64u)) continue;
                pos = pir_frame_align_up_u64(pos, 2u);
                sl->fp_offset = (int64_t)pos;
                pos += sz;
            }
        }
        uint64_t sub_local_out = pir_frame_align_up_u64(pos, 2u);
        local_sz     = sub_local_out - static_out;
        total_sub_sp = sub_local_out + saved_cs_xdata;
        /* Incoming stack args sit right above our XDATA frame! */
        inarg_base   = (int64_t)total_sub_sp;
    }
    mf->local_frame_size = local_sz;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            if (use_fp) {
                /* Save old FPX at [SPX - 2], set FPX = SPX - 2, then allocate rest of frame. */
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-2)));
                PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, 2u, 0u,
                    mop_preg_use(I8051_FP), mop_preg_use(I8051_SP), mop_imm(0)));
                PIR_VEC_PUSH(&out, minst_make_2(MI_AVR_MOV, 2u, 0u,
                    mop_preg_def(I8051_FP), mop_preg_use(I8051_SP)));
                if (total_sub_sp > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-(int64_t)total_sub_sp)));
                }
                for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                    int64_t off = -(int64_t)((i + 1u) * 2u);
                    PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, 2u, 0u,
                        mop_preg_use(cs_gp[i]), mop_preg_use(I8051_FP), mop_imm(off)));
                }
            } else {
                if (total_sub_sp > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-(int64_t)total_sub_sp)));
                }
                if (cs_on_xdata) {
                    int64_t cs_base = (int64_t)(static_out + local_sz);
                    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                        PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, 2u, 0u,
                            mop_preg_use(cs_gp[i]), mop_preg_use(I8051_SP),
                            mop_imm(cs_base + (int64_t)(i * 2u))));
                    }
                } else {
                    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cs_gp[i])));
                    }
                }
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) {
                continue;
            }
            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg, s = ins.ops[1].u.preg;
                if (d == s) continue;
                PIR_VEC_PUSH(&out, minst_make_2(MI_AVR_MOV, 2u, loc, mop_preg_def(d), mop_preg_use(s)));
                continue;
            }
            if (ins.op == MI_FRAME_ADDR) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                emit_add_imm(&out, ins.ops[0].u.preg, frame_base, off, loc);
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                uint8_t w = (ins.width == 1u) ? 1u : 2u;
                MInst ld = minst_make_3(MI_AVR_LD, w, loc,
                    mop_preg_def(ins.ops[0].u.preg), mop_preg_use(frame_base), mop_imm(off));
                ld.aux_width = w;
                PIR_VEC_PUSH(&out, ld);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                uint8_t w = (ins.width == 1u) ? 1u : 2u;
                MInst st = minst_make_3(MI_AVR_ST, w, loc,
                    mop_preg_use(ins.ops[0].u.preg), mop_preg_use(frame_base), mop_imm(off));
                st.aux_width = w;
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                int64_t off = inarg_base + ins.ops[1].u.imm;
                MInst ld = minst_make_3(MI_AVR_LD, 2u, loc,
                    mop_preg_def(ins.ops[0].u.preg), mop_preg_use(frame_base), mop_imm(off));
                ld.aux_width = 2u;
                PIR_VEC_PUSH(&out, ld);
                continue;
            }
            if (ins.op == MI_INARG_ADDR) {
                int64_t off = inarg_base + ins.ops[1].u.imm;
                emit_add_imm(&out, ins.ops[0].u.preg, frame_base, off, loc);
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                MInst st = minst_make_3(MI_AVR_ST, 2u, loc,
                    mop_preg_use(ins.ops[0].u.preg), mop_preg_use(I8051_SP), mop_imm(ins.ops[1].u.imm));
                st.aux_width = 2u;
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_COPY_OUTARG_MEM) {
                MPReg src_p = ins.ops[0].u.preg;
                int64_t out_off = ins.ops[1].u.imm;
                uint32_t sz = ins.aux_id;
                MPReg tmp = (src_p == I8051_R11) ? I8051_R12 : I8051_R11;
                uint32_t k = 0u;
                while (k + 2u <= sz) {
                    MInst ld = minst_make_3(MI_AVR_LD, 2u, loc,
                        mop_preg_def(tmp), mop_preg_use(src_p), mop_imm((int64_t)k));
                    ld.aux_width = 2u;
                    PIR_VEC_PUSH(&out, ld);
                    MInst st = minst_make_3(MI_AVR_ST, 2u, loc,
                        mop_preg_use(tmp), mop_preg_use(I8051_SP), mop_imm(out_off + (int64_t)k));
                    st.aux_width = 2u;
                    PIR_VEC_PUSH(&out, st);
                    k += 2u;
                }
                if (k < sz) {
                    MInst ld = minst_make_3(MI_AVR_LD, 1u, loc,
                        mop_preg_def(tmp), mop_preg_use(src_p), mop_imm((int64_t)k));
                    ld.aux_width = 1u;
                    PIR_VEC_PUSH(&out, ld);
                    MInst st = minst_make_3(MI_AVR_ST, 1u, loc,
                        mop_preg_use(tmp), mop_preg_use(I8051_SP), mop_imm(out_off + (int64_t)k));
                    st.aux_width = 1u;
                    PIR_VEC_PUSH(&out, st);
                }
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                MPReg tmp = (ap == I8051_R11) ? I8051_R12 : I8051_R11;
                emit_add_imm(&out, tmp, frame_base, inarg_base + (int64_t)mf->va_fixed_stack_bytes, loc);
                MInst st = minst_make_3(MI_AVR_ST, 2u, loc, mop_preg_use(tmp), mop_preg_use(ap), mop_imm(0));
                st.aux_width = 2u;
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn && ins.ops[0].u.imm > 0) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm(-ins.ops[0].u.imm)));
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn && ins.ops[0].u.imm > 0) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm(ins.ops[0].u.imm)));
                }
                continue;
            }
            if (ins.op == MI_AVR_RET) {
                if (use_fp) {
                    for (uint32_t i = n_cs_gp; i > 0u; --i) {
                        int64_t off = -(int64_t)(i * 2u);
                        PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_LD, 2u, loc,
                            mop_preg_def(cs_gp[i - 1u]), mop_preg_use(I8051_FP), mop_imm(off)));
                    }
                    PIR_VEC_PUSH(&out, minst_make_2(MI_AVR_MOV, 2u, loc,
                        mop_preg_def(I8051_SP), mop_preg_use(I8051_FP)));
                    PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_LD, 2u, loc,
                        mop_preg_def(I8051_FP), mop_preg_use(I8051_SP), mop_imm(0)));
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm(2)));
                } else {
                    if (cs_on_xdata) {
                        int64_t cs_base = (int64_t)(static_out + local_sz);
                        for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                            PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_LD, 2u, loc,
                                mop_preg_def(cs_gp[i]), mop_preg_use(I8051_SP),
                                mop_imm(cs_base + (int64_t)(i * 2u))));
                        }
                    } else {
                        for (uint32_t i = n_cs_gp; i > 0u; --i) {
                            PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cs_gp[i - 1u])));
                        }
                    }
                    if (total_sub_sp > 0u) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm((int64_t)total_sub_sp)));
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

    /* Compute exact physical-register live-out bitmasks across all blocks, then run peepholes! */
    uint32_t nb = mf->blocks.len;
    uint16_t *live_in  = (uint16_t *)calloc(nb, sizeof(uint16_t));
    uint16_t *live_out = (uint16_t *)calloc(nb, sizeof(uint16_t));
    uint16_t *blk_use  = (uint16_t *)calloc(nb, sizeof(uint16_t));
    uint16_t *blk_def  = (uint16_t *)calloc(nb, sizeof(uint16_t));
    if (!live_in || !live_out || !blk_use || !blk_def) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint16_t u = 0u, d = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            uint16_t r = i8051_inst_reads(mf, ins);
            uint16_t w = i8051_inst_writes(ins);
            u |= (uint16_t)(r & (uint16_t)~d);
            d |= w;
        }
        blk_use[b] = u;
        blk_def[b] = d;
        live_in[b] = u;
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t b = nb; b-- > 0u; ) {
            const MBlock *blk = &mf->blocks.data[b];
            uint16_t lo = 0u;
            for (uint32_t si = 0u; si < blk->succs.len; ++si) {
                uint32_t sb = blk->succs.data[si];
                if (sb < nb) lo |= live_in[sb];
            }
            uint16_t li = (uint16_t)(blk_use[b] | (lo & (uint16_t)~blk_def[b]));
            if (lo != live_out[b] || li != live_in[b]) {
                live_out[b] = lo;
                live_in[b]  = li;
                changed = true;
            }
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        i8051_peephole_block(mf, &mf->blocks.data[b], live_out[b]);
    }
    free(live_in);
    free(live_out);
    free(blk_use);
    free(blk_def);

    return true;
}
