/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Intel 8086 Real Mode Frame Layout, Prologue/Epilogue Lowering,
 * Spill-Slot Promotion to DI, & Post-RA CISC Memory-Operand Folding.
 *
 * Frame layout (when use_fp):
 *   [bp + 4 + off]         : incoming stack arguments & byval structs
 *   [bp + 2]               : near 16-bit return address
 *   [bp + 0]               : saved BP
 *   [bp - 2 .. -saved_cs]  : saved callee-saved regs (BX, SI, DI)
 *   [bp - saved_cs - loc]  : local alloca & spill slots
 *   [bp - total .. sp]     : static outgoing stack arg area (accessed via [bp+disp]!)
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static bool is_foldable_alu_rr(MOpcode op) {
    return op == MI_X64_ADD_RR || op == MI_X64_SUB_RR ||
           op == MI_X64_AND_RR || op == MI_X64_OR_RR  || op == MI_X64_XOR_RR;
}

static bool is_foldable_alu_ri(MOpcode op) {
    return op == MI_X64_ADD_RI || op == MI_X64_SUB_RI ||
           op == MI_X64_AND_RI || op == MI_X64_OR_RI  || op == MI_X64_XOR_RI;
}

static bool inst_clobbers_flags(MOpcode op) {
    switch ((unsigned)op) {
        case MI_NOP:
        case MI_X64_MOV_RR:
        case MI_X64_MOV_RM:
        case MI_X64_MOV_MR:
        case MI_X64_MOV_MI:
        case MI_X64_LEA:
        case MI_X64_SYM_ADDR:
        case MI_X64_PUSH:
        case MI_X64_POP:
        case MI_X64_CQO:
            return false;
        default:
            return true;
    }
}

static bool inst_reads_flags(MOpcode op) {
    return op == MI_X64_JCC || op == MI_X64_SETCC ||
           op == MI_X64_ADC_RR || op == MI_X64_ADC_RI || op == MI_X64_SBB_RR;
}

/* Conservative intra-block check: is preg `r` dead immediately after index `after_idx`? */
static bool reg_dead_after(const MInst *insts, uint32_t len, uint32_t after_idx,
                           MPReg r, bool di_promoted) {
    if (r == I8086_SP || r == I8086_BP) return false;
    bool is_scr = (r == I8086_SI) || (!di_promoted && r == I8086_DI);
    for (uint32_t i = after_idx + 1u; i < len; ++i) {
        const MInst *ins = &insts[i];
        if (ins->op == MI_NOP) continue;
        if (ins->op == MI_X64_CALL || ins->op == MI_X64_CALL_IND) {
            if (r == I8086_AX || r == I8086_DX || r == I8086_CX) return false;
            if (is_scr) return true;
            return false;
        }
        if (ins->op == MI_X64_RET || ins->op == MI_X64_UD2) return false;
        for (uint8_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use && ins->ops[k].u.preg == r) {
                return false;
            }
        }
        for (uint8_t k = 0u; k < ins->op_count; ++k) {
            if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def &&
                !ins->ops[k].is_use && ins->ops[k].u.preg == r) {
                return true;
            }
        }
    }
    return is_scr;
}

static bool flags_dead_after(const MInst *insts, uint32_t len, uint32_t after_idx) {
    for (uint32_t i = after_idx + 1u; i < len; ++i) {
        MOpcode op = insts[i].op;
        if (op == MI_NOP) continue;
        if (inst_reads_flags(op)) return false;
        if (inst_clobbers_flags(op)) return true;
        if (op == MI_X64_JMP || op == MI_X64_RET || op == MI_X64_SWITCH_TBL || op == MI_X64_UD2) {
            return true;
        }
    }
    return true;
}

static void compact_block(MBlock *blk) {
    uint32_t w = 0u;
    for (uint32_t i = 0u; i < blk->insts.len; ++i) {
        if (blk->insts.data[i].op != MI_NOP) {
            if (w != i) blk->insts.data[w] = blk->insts.data[i];
            w++;
        }
    }
    blk->insts.len = w;
}

static void i8086_cisc_fold_block(MBlock *blk, bool di_promoted) {
    MInst *insts = blk->insts.data;
    uint32_t len = blk->insts.len;

    /* 1. RMW folding: MOV r, [b+d]; ALU_RI r, imm; MOV [b+d], r (r dead, non-volatile)
     *    -> ALU_MI [b+d], imm (emits `add/sub/and/or/xor word ptr [b+d], imm` or `inc/dec`). */
    for (uint32_t j = 0u; j + 2u < len; ++j) {
        MInst *m0 = &insts[j];
        MInst *m1 = &insts[j + 1u];
        MInst *m2 = &insts[j + 2u];
        if (m0->op == MI_X64_MOV_RM && m0->width == 2u && !m0->is_volatile &&
            is_foldable_alu_ri(m1->op) && m1->width == 2u &&
            m2->op == MI_X64_MOV_MR && m2->width == 2u && !m2->is_volatile &&
            m0->ops[0].kind == MOP_PREG && m0->ops[1].kind == MOP_PREG && m0->ops[2].kind == MOP_IMM &&
            m1->ops[0].kind == MOP_PREG && m1->ops[1].kind == MOP_IMM &&
            m2->ops[0].kind == MOP_PREG && m2->ops[1].kind == MOP_PREG && m2->ops[2].kind == MOP_IMM) {
            MPReg r = m0->ops[0].u.preg;
            MPReg b = m0->ops[1].u.preg;
            if (r == m1->ops[0].u.preg && r == m2->ops[0].u.preg &&
                b == m2->ops[1].u.preg && m0->ops[2].u.imm == m2->ops[2].u.imm &&
                r != b && reg_dead_after(insts, len, j + 2u, r, di_promoted)) {
                MInst rmw = minst_make_3(MI_X64_ALU_MI, 2u, m1->loc_idx,
                                         mop_preg_use(b), m0->ops[2], m1->ops[1]);
                rmw.aux_id = (uint32_t)m1->op;
                *m0 = rmw;
                m1->op = MI_NOP;
                m2->op = MI_NOP;
                j += 2u;
            }
        }
    }
    compact_block(blk);
    insts = blk->insts.data;
    len   = blk->insts.len;

    /* 2. Pairwise folding:
     *    a) MOV_RI r, imm; MOV_MR [b+d], r (r dead, r != b) -> MOV_MI [b+d], imm
     *    b) MOV_RM r, [b+d]; ALU_RR dst, r (r dead, dst != r) -> ALU_RM dst, [b+d]
     *    c) MOV_RM r, [b+d]; CMP_RR lhs, r (r dead, lhs != r) -> CMP_RM lhs, [b+d] (aux_id=0)
     *    d) MOV_RM r, [b+d]; CMP_RR r, rhs (r dead, rhs != r) -> CMP_RM rhs, [b+d] (aux_id=1)
     *    e) MOV_RM r, [b+d]; MOV_RR dst, r (r dead) -> MOV_RM dst, [b+d]
     *    f) MOV_RR r, src;   MOV_MR [b+d], r (r dead, r != b) -> MOV_MR [b+d], src
     */
    for (uint32_t j = 0u; j + 1u < len; ++j) {
        MInst *a = &insts[j];
        MInst *nx = &insts[j + 1u];
        if (a->op == MI_NOP || nx->op == MI_NOP) continue;

        /* 2a. Imm store -> MOV_MI */
        if (a->op == MI_X64_MOV_RI && nx->op == MI_X64_MOV_MR &&
            a->ops[0].kind == MOP_PREG && a->ops[1].kind == MOP_IMM &&
            nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
            a->ops[0].u.preg == nx->ops[0].u.preg &&
            a->ops[0].u.preg != nx->ops[1].u.preg &&
            reg_dead_after(insts, len, j + 1u, a->ops[0].u.preg, di_promoted)) {
            MInst mi = minst_make_3(MI_X64_MOV_MI, nx->width, nx->loc_idx,
                                    nx->ops[1], nx->ops[2], a->ops[1]);
            mi.is_volatile = nx->is_volatile;
            *a = mi;
            nx->op = MI_NOP;
            j++;
            continue;
        }

        /* 2b. Load + ALU_RR -> ALU_RM */
        if (a->op == MI_X64_MOV_RM && a->width == 2u && !a->is_volatile &&
            is_foldable_alu_rr(nx->op) && nx->width == 2u &&
            a->ops[0].kind == MOP_PREG && a->ops[1].kind == MOP_PREG &&
            nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
            a->ops[0].u.preg == nx->ops[1].u.preg &&
            a->ops[0].u.preg != nx->ops[0].u.preg &&
            reg_dead_after(insts, len, j + 1u, a->ops[0].u.preg, di_promoted)) {
            MInst fm = minst_make_3(MI_X64_ALU_RM, 2u, nx->loc_idx,
                                    nx->ops[0], a->ops[1], a->ops[2]);
            fm.aux_id = (uint32_t)nx->op;
            *a = fm;
            nx->op = MI_NOP;
            j++;
            continue;
        }

        /* 2c/2d. Load + CMP_RR -> CMP_RM */
        if (a->op == MI_X64_MOV_RM && a->width == 2u && !a->is_volatile &&
            nx->op == MI_X64_CMP_RR && nx->width == 2u &&
            a->ops[0].kind == MOP_PREG && a->ops[1].kind == MOP_PREG &&
            nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
            reg_dead_after(insts, len, j + 1u, a->ops[0].u.preg, di_promoted)) {
            MPReg r = a->ops[0].u.preg;
            if (nx->ops[1].u.preg == r && nx->ops[0].u.preg != r) {
                MInst cm = minst_make_3(MI_X64_CMP_RM, 2u, nx->loc_idx,
                                        nx->ops[0], a->ops[1], a->ops[2]);
                cm.aux_id = 0u; /* cmp reg, [base+disp] */
                *a = cm;
                nx->op = MI_NOP;
                j++;
                continue;
            }
            if (nx->ops[0].u.preg == r && nx->ops[1].u.preg != r) {
                MInst cm = minst_make_3(MI_X64_CMP_RM, 2u, nx->loc_idx,
                                        nx->ops[1], a->ops[1], a->ops[2]);
                cm.aux_id = 1u; /* cmp [base+disp], reg */
                *a = cm;
                nx->op = MI_NOP;
                j++;
                continue;
            }
        }

        /* 2e. Load + Copy -> Direct Load into dst */
        if (a->op == MI_X64_MOV_RM && nx->op == MI_X64_MOV_RR &&
            a->ops[0].kind == MOP_PREG && nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
            a->ops[0].u.preg == nx->ops[1].u.preg &&
            nx->ops[0].u.preg != I8086_SP && nx->ops[0].u.preg != I8086_BP &&
            reg_dead_after(insts, len, j + 1u, a->ops[0].u.preg, di_promoted)) {
            a->ops[0].u.preg = nx->ops[0].u.preg;
            nx->op = MI_NOP;
            j++;
            continue;
        }

        /* 2f. Copy + Store -> Direct Store from src */
        if (a->op == MI_X64_MOV_RR && nx->op == MI_X64_MOV_MR &&
            a->ops[0].kind == MOP_PREG && a->ops[1].kind == MOP_PREG &&
            nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
            a->ops[0].u.preg == nx->ops[0].u.preg &&
            a->ops[0].u.preg != nx->ops[1].u.preg &&
            reg_dead_after(insts, len, j + 1u, a->ops[0].u.preg, di_promoted)) {
            nx->ops[0].u.preg = a->ops[1].u.preg;
            a->op = MI_NOP;
            j++;
            continue;
        }

        /* 2g. MOV_RI with 0 -> clear aux_id if flags are live after! */
        if (a->op == MI_X64_MOV_RI && a->ops[1].kind == MOP_IMM && a->ops[1].u.imm == 0) {
            a->aux_id = flags_dead_after(insts, len, j) ? 1u : 0u;
        }
    }
    compact_block(blk);
}

bool pir_i8086_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    /* Pass 1: detect DI usage, BP requirements, and spill-slot promotion candidates. */
    bool di_used_ra = false;
    bool has_inarg  = false;
    bool has_va     = false;
    bool has_faddr  = false;
    uint32_t ns     = mf->slots.len;
    uint8_t *slot_addr_taken = ns ? (uint8_t *)calloc(ns, sizeof(uint8_t)) : NULL;
    uint32_t *slot_weight    = ns ? (uint32_t *)calloc(ns, sizeof(uint32_t)) : NULL;
    if (ns && (!slot_addr_taken || !slot_weight)) abort();

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_LOAD_INARG || ins->op == MI_INARG_ADDR) has_inarg = true;
            if (ins->op == MI_VA_START) has_va = true;
            if (ins->op == MI_FRAME_ADDR) {
                has_faddr = true;
                uint32_t sid = ins->ops[1].u.slot_id;
                if (sid < ns) slot_addr_taken[sid] = 1u;
            }
            if ((ins->op == MI_LOAD_SLOT || ins->op == MI_STORE_SLOT) && ins->op_count >= 2u &&
                ins->ops[1].kind == MOP_SLOT) {
                uint32_t sid = ins->ops[1].u.slot_id;
                if (sid < ns) {
                    if (ins->is_volatile || ins->width != 2u ||
                        (ins->op_count >= 3u && ins->ops[2].u.imm != 0)) {
                        slot_addr_taken[sid] = 1u;
                    } else {
                        slot_weight[sid]++;
                    }
                }
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].u.preg == I8086_DI) {
                    di_used_ra = true;
                }
            }
        }
    }

    /* Promote the hottest non-address-taken 2-byte spill slot into DI if DI is unused by RA! */
    uint32_t di_slot = UINT32_MAX;
    if (!di_used_ra && ns > 0u) {
        uint32_t best_w = 1u;
        for (uint32_t s = 0u; s < ns; ++s) {
            if (!slot_addr_taken[s] && mf->slots.data[s].size <= 2u && slot_weight[s] > best_w) {
                best_w  = slot_weight[s];
                di_slot = s;
            }
        }
    }
    bool di_promoted = (di_slot != UINT32_MAX);
    if (di_promoted) {
        for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
            MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_LOAD_SLOT && ins->ops[1].u.slot_id == di_slot) {
                    *ins = minst_make_2(MI_X64_MOV_RR, 2u, ins->loc_idx,
                                        mop_preg_def(ins->ops[0].u.preg), mop_preg_use(I8086_DI));
                } else if (ins->op == MI_STORE_SLOT && ins->ops[1].u.slot_id == di_slot) {
                    *ins = minst_make_2(MI_X64_MOV_RR, 2u, ins->loc_idx,
                                        mop_preg_def(I8086_DI), mop_preg_use(ins->ops[0].u.preg));
                }
            }
        }
    }
    free(slot_addr_taken);
    free(slot_weight);

    /* Scan final callee-saved registers used (BX, SI, DI). */
    bool need_slots = false;
    for (uint32_t s = 0u; s < ns; ++s) {
        if (s != di_slot) { need_slots = true; break; }
    }
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG) {
                    MPReg r = ins->ops[k].u.preg;
                    if (r == I8086_BX || r == I8086_SI || r == I8086_DI) {
                        mf->used_callee_gp_mask |= (1u << r);
                    }
                }
            }
        }
    }

    MPReg cs_gp[3];
    uint32_t n_cs_gp = 0u;
    if ((mf->used_callee_gp_mask & (1u << I8086_BX)) != 0u) cs_gp[n_cs_gp++] = I8086_BX;
    if ((mf->used_callee_gp_mask & (1u << I8086_SI)) != 0u) cs_gp[n_cs_gp++] = I8086_SI;
    if ((mf->used_callee_gp_mask & (1u << I8086_DI)) != 0u) cs_gp[n_cs_gp++] = I8086_DI;

    uint64_t saved_cs_sz = (uint64_t)n_cs_gp * 2u;
    uint64_t static_out  = mf->has_alloca_dyn ? 0u : pir_frame_align_up_u64(mf->max_out_args_bytes, 2u);
    bool use_fp = need_slots || has_inarg || has_va || has_faddr ||
                  mf->has_alloca_dyn || mf->is_variadic || static_out > 0u;

    /* Assign BP-relative offsets for all active slots (small slots closest to BP for disp8!). */
    uint64_t cur = saved_cs_sz;
    for (uint32_t pass = 0u; pass < 2u; ++pass) {
        for (uint32_t s = 0u; s < ns; ++s) {
            if (s == di_slot) continue;
            MStackSlot *sl = &mf->slots.data[s];
            uint64_t sz = pir_frame_align_up_u64(sl->size > 0u ? sl->size : 2u, 2u);
            if ((pass == 0u) != (sz <= 32u)) continue;
            cur += sz;
            sl->fp_offset = -(int64_t)cur;
        }
    }
    uint64_t local_sz  = pir_frame_align_up_u64(cur - saved_cs_sz, 2u);
    uint64_t sub_sp_sz = local_sz + static_out;
    uint64_t total_bp  = saved_cs_sz + sub_sp_sz;
    mf->local_frame_size = local_sz;
    const int64_t inarg_base = 4; /* [bp+0]=saved bp, [bp+2]=retaddr, [bp+4]=inarg 0 */

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            if (use_fp) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_X64_PUSH, 2u, 0u, mop_preg_use(I8086_BP)));
                PIR_VEC_PUSH(&out, minst_make_2(MI_X64_MOV_RR, 2u, 0u,
                                                mop_preg_def(I8086_BP), mop_preg_use(I8086_SP)));
            }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_X64_PUSH, 2u, 0u, mop_preg_use(cs_gp[i])));
            }
            if (sub_sp_sz > 0u) {
                PIR_VEC_PUSH(&out, minst_make_2(MI_X64_SUB_RI, 2u, 0u,
                                                mop_preg_defuse(I8086_SP), mop_imm((int64_t)sub_sp_sz)));
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;
            if (ins.op == MI_NOP) continue;

            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg, s = ins.ops[1].u.preg;
                if (d == s) continue;
                PIR_VEC_PUSH(&out, minst_make_2(MI_X64_MOV_RR, 2u, loc, mop_preg_def(d), mop_preg_use(s)));
                continue;
            }
            if (ins.op == MI_FRAME_ADDR) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                PIR_VEC_PUSH(&out, minst_make_3(MI_X64_LEA, 2u, loc,
                    mop_preg_def(ins.ops[0].u.preg), mop_preg_use(I8086_BP), mop_imm(off)));
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                MInst ld = minst_make_3(MI_X64_MOV_RM, (ins.width == 1u) ? 1u : 2u, loc,
                    mop_preg_def(ins.ops[0].u.preg), mop_preg_use(I8086_BP), mop_imm(off));
                ld.is_volatile = ins.is_volatile;
                PIR_VEC_PUSH(&out, ld);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                MInst st = minst_make_3(MI_X64_MOV_MR, (ins.width == 1u) ? 1u : 2u, loc,
                    mop_preg_use(ins.ops[0].u.preg), mop_preg_use(I8086_BP), mop_imm(off));
                st.is_volatile = ins.is_volatile;
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                int64_t off = inarg_base + ins.ops[1].u.imm;
                PIR_VEC_PUSH(&out, minst_make_3(MI_X64_MOV_RM, 2u, loc,
                    mop_preg_def(ins.ops[0].u.preg), mop_preg_use(I8086_BP), mop_imm(off)));
                continue;
            }
            if (ins.op == MI_INARG_ADDR) {
                int64_t off = inarg_base + ins.ops[1].u.imm;
                PIR_VEC_PUSH(&out, minst_make_3(MI_X64_LEA, 2u, loc,
                    mop_preg_def(ins.ops[0].u.preg), mop_preg_use(I8086_BP), mop_imm(off)));
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                if (!mf->has_alloca_dyn) {
                    /* Direct [bp - total_bp + off]: zero SP-to-reg move on 8086! */
                    int64_t bp_off = -(int64_t)total_bp + ins.ops[1].u.imm;
                    PIR_VEC_PUSH(&out, minst_make_3(MI_X64_MOV_MR, 2u, loc,
                        mop_preg_use(ins.ops[0].u.preg), mop_preg_use(I8086_BP), mop_imm(bp_off)));
                } else {
                    PIR_VEC_PUSH(&out, minst_make_3(MI_X64_MOV_MR, 2u, loc,
                        mop_preg_use(ins.ops[0].u.preg), mop_preg_use(I8086_SP), mop_imm(ins.ops[1].u.imm)));
                }
                continue;
            }
            if (ins.op == MI_COPY_OUTARG_MEM) {
                MPReg src_p = ins.ops[0].u.preg;
                int64_t out_off = ins.ops[1].u.imm;
                uint32_t sz = ins.aux_id;
                MPReg dst_base = mf->has_alloca_dyn ? I8086_SP : I8086_BP;
                int64_t dst_disp_base = mf->has_alloca_dyn ? out_off : (-(int64_t)total_bp + out_off);
                /* Use SI (or AX via push/pop if src_p == SI) to copy words from [src_p+k] -> [dst_base+k]. */
                MPReg tmp = (src_p == I8086_SI) ? I8086_AX : I8086_SI;
                bool save_tmp = (tmp == I8086_AX) ||
                                (tmp == I8086_SI && (mf->used_callee_gp_mask & (1u << I8086_SI)) == 0u);
                if (save_tmp) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_X64_PUSH, 2u, loc, mop_preg_use(tmp)));
                    if (dst_base == I8086_SP) dst_disp_base += 2;
                }
                uint32_t k = 0u;
                while (k + 2u <= sz) {
                    PIR_VEC_PUSH(&out, minst_make_3(MI_X64_MOV_RM, 2u, loc,
                        mop_preg_def(tmp), mop_preg_use(src_p), mop_imm((int64_t)k)));
                    PIR_VEC_PUSH(&out, minst_make_3(MI_X64_MOV_MR, 2u, loc,
                        mop_preg_use(tmp), mop_preg_use(dst_base), mop_imm(dst_disp_base + (int64_t)k)));
                    k += 2u;
                }
                if (k < sz) {
                    PIR_VEC_PUSH(&out, minst_make_3(MI_X64_MOV_RM, 1u, loc,
                        mop_preg_def(tmp), mop_preg_use(src_p), mop_imm((int64_t)k)));
                    PIR_VEC_PUSH(&out, minst_make_3(MI_X64_MOV_MR, 1u, loc,
                        mop_preg_use(tmp), mop_preg_use(dst_base), mop_imm(dst_disp_base + (int64_t)k)));
                }
                if (save_tmp) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_X64_POP, 2u, loc, mop_preg_def(tmp)));
                }
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                MPReg tmp = (ap == I8086_SI) ? I8086_AX : I8086_SI;
                bool save_tmp = (tmp == I8086_AX) ||
                                (tmp == I8086_SI && (mf->used_callee_gp_mask & (1u << I8086_SI)) == 0u);
                if (save_tmp) PIR_VEC_PUSH(&out, minst_make_1(MI_X64_PUSH, 2u, loc, mop_preg_use(tmp)));
                PIR_VEC_PUSH(&out, minst_make_3(MI_X64_LEA, 2u, loc,
                    mop_preg_def(tmp), mop_preg_use(I8086_BP),
                    mop_imm(inarg_base + (int64_t)mf->va_fixed_stack_bytes)));
                PIR_VEC_PUSH(&out, minst_make_3(MI_X64_MOV_MR, 2u, loc,
                    mop_preg_use(tmp), mop_preg_use(ap), mop_imm(0)));
                if (save_tmp) PIR_VEC_PUSH(&out, minst_make_1(MI_X64_POP, 2u, loc, mop_preg_def(tmp)));
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn && ins.ops[0].u.imm > 0) {
                    int64_t adj = (int64_t)pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, 2u);
                    PIR_VEC_PUSH(&out, minst_make_2(MI_X64_SUB_RI, 2u, loc,
                        mop_preg_defuse(I8086_SP), mop_imm(adj)));
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn && ins.ops[0].u.imm > 0) {
                    int64_t adj = (int64_t)pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, 2u);
                    PIR_VEC_PUSH(&out, minst_make_2(MI_X64_ADD_RI, 2u, loc,
                        mop_preg_defuse(I8086_SP), mop_imm(adj)));
                }
                continue;
            }
            if (ins.op == MI_X64_RET) {
                if (use_fp && mf->has_alloca_dyn) {
                    if (saved_cs_sz > 0u) {
                        PIR_VEC_PUSH(&out, minst_make_3(MI_X64_LEA, 2u, loc,
                            mop_preg_def(I8086_SP), mop_preg_use(I8086_BP),
                            mop_imm(-(int64_t)saved_cs_sz)));
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_X64_MOV_RR, 2u, loc,
                            mop_preg_def(I8086_SP), mop_preg_use(I8086_BP)));
                    }
                } else if (sub_sp_sz > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_2(MI_X64_ADD_RI, 2u, loc,
                        mop_preg_defuse(I8086_SP), mop_imm((int64_t)sub_sp_sz)));
                }
                for (uint32_t i = n_cs_gp; i > 0u; --i) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_X64_POP, 2u, loc, mop_preg_def(cs_gp[i - 1u])));
                }
                if (use_fp) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_X64_POP, 2u, loc, mop_preg_def(I8086_BP)));
                }
                PIR_VEC_PUSH(&out, ins);
                continue;
            }

            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
        i8086_cisc_fold_block(blk, di_promoted);
    }

    return true;
}
