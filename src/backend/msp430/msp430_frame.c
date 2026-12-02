/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * TI MSP430 (16-bit Von Neumann) Frame Layout & Prologue/Epilogue Lowering.
 *
 * Frame layout with FP (use_fp: has_alloca_dyn || is_variadic || has_va; SP = r1, FP = r4):
 *   [r4 + 4 ..]                             : incoming stack arguments
 *   [r4 + 2]                                : 2-byte return address
 *   [r4 + 0]                                : saved r4 (FP)
 *   [r4 - 2 .. r4 - saved_cs_sz]            : saved callee-saved regs (r5..r10)
 *   [r4 - saved_cs_sz - local_sz .. -2]     : local allocas & spill slots
 *   [r1 + 0 .. r1 + static_out - 2]         : outgoing stack arguments
 *
 * Frame layout without FP (!use_fp; SP = r1 directly, no push/pop r4):
 *   [r1 + sub_sp_sz + saved_cs_sz + 2 ..]   : incoming stack arguments
 *   [r1 + sub_sp_sz + saved_cs_sz + 0]      : 2-byte return address
 *   [r1 + sub_sp_sz .. + saved_cs_sz - 2]   : saved callee-saved regs (r5..r10)
 *   [r1 + static_out .. r1 + sub_sp_sz - 2] : local allocas & spill slots (small slots closest to r1)
 *   [r1 + 0 .. r1 + static_out - 2]         : outgoing stack arguments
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

static MPReg msp_frame_pick_tmp(MPReg a, MPReg b, MPReg c) {
    static const MPReg CANDS[3] = { MSP_R11, MSP_R10, MSP_R9 };
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (CANDS[i] != a && CANDS[i] != b && CANDS[i] != c) return CANDS[i];
    }
    return MREG_NONE;
}

static void msp_mark_if_cs(MFunc *mf, MPReg r) {
    if (r >= MSP_R5 && r <= MSP_R10) {
        mf->used_callee_gp_mask |= (1u << r);
    }
}

static uint16_t msp_inst_reads(const MInst *ins) {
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
            mask |= (uint16_t)((1u << MSP_R12) | (1u << MSP_R13) | (1u << MSP_R14) |
                               (1u << MSP_R15) | (1u << MSP_SP));
            break;
        case MI_AVR_RET:
            mask |= 0xF7F2u; /* SP, FP, r5..r10, r12..r15 */
            break;
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_ADJ_SP:
        case MI_AVR_IN_SP:
            mask |= (uint16_t)(1u << MSP_SP);
            break;
        case MI_AVR_TRAP:
            mask = 0xFFFFu;
            break;
        default:
            break;
    }
    return mask;
}

static uint16_t msp_inst_writes(const MInst *ins) {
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
            mask |= (uint16_t)((1u << MSP_R11) | (1u << MSP_R12) | (1u << MSP_R13) |
                               (1u << MSP_R14) | (1u << MSP_R15));
            break;
        case MI_AVR_OUT_SP:
        case MI_AVR_ADJ_SP:
            mask |= (uint16_t)(1u << MSP_SP);
            break;
        default:
            break;
    }
    return mask;
}

static bool msp_is_pure_reg_def(MOpcode op) {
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

static void msp_peephole_block(MBlock *blk) {
    uint32_t n = blk->insts.len;
    if (n == 0u) return;
    uint16_t *live_after = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
    if (!live_after) abort();

    for (uint32_t iter = 0u; iter < 3u; ++iter) {
        bool changed = false;
        /* Regalloc scratches r9, r10, r11 are never live across block boundaries. */
        uint16_t live = (uint16_t)(0xFFFFu & ~((1u << MSP_R9) | (1u << MSP_R10) | (1u << MSP_R11)));
        for (uint32_t j = n; j-- > 0u; ) {
            const MInst *ins = &blk->insts.data[j];
            live_after[j] = live;
            if (ins->op == MI_NOP) continue;
            uint16_t w = msp_inst_writes(ins);
            uint16_t r = msp_inst_reads(ins);
            live = (uint16_t)((live & (uint16_t)~w) | r);
        }

        for (uint32_t j = 0u; j < n; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;

            /* Eliminate pure register writes whose destination is dead before next read. */
            if (msp_is_pure_reg_def(ins->op) && ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def) {
                MPReg d = ins->ops[0].u.preg;
                if (d != MSP_SP && (live_after[j] & (uint16_t)(1u << ((uint32_t)d & 15u))) == 0u) {
                    ins->op = MI_NOP;
                    changed = true;
                    continue;
                }
            }

            /* Find next non-NOP instruction. */
            uint32_t k = j + 1u;
            while (k < n && blk->insts.data[k].op == MI_NOP) k++;
            if (k >= n) continue;
            MInst *nxt = &blk->insts.data[k];

            /* Pattern 1: MOV rT, rS; ST rT, disp(rB) with rT dead -> ST rS, disp(rB). */
            if (ins->op == MI_AVR_MOV && nxt->op == MI_AVR_ST) {
                MPReg rT = ins->ops[0].u.preg, rS = ins->ops[1].u.preg;
                MPReg st_s = nxt->ops[0].u.preg, st_b = nxt->ops[1].u.preg;
                if (st_s == rT && st_b != rT &&
                    (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u &&
                    (nxt->width == 1u || nxt->aux_width != 1u)) {
                    nxt->ops[0].u.preg = rS;
                    ins->op = MI_NOP;
                    changed = true;
                    continue;
                }
            }

            /* Pattern 2: LD rT, disp(rB); MOV rD, rT with rT dead -> LD rD, disp(rB). */
            if (ins->op == MI_AVR_LD && nxt->op == MI_AVR_MOV &&
                (ins->width == 1u || ins->aux_width != 1u)) {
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
                ins->ops[0].u.preg == nxt->ops[0].u.preg &&
                ins->ops[0].u.preg == nxt->ops[1].u.preg) {
                int16_t sum = (int16_t)((uint16_t)ins->ops[2].u.imm + (uint16_t)nxt->ops[2].u.imm);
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

            /* Pattern 4: MOV rD, rA; ZEXT8 rD, rD -> ZEXT8 rD, rA (single mov.b rA, rD). */
            if (ins->op == MI_AVR_MOV && nxt->op == MI_AVR_ZEXT8 &&
                ins->ops[0].u.preg == nxt->ops[0].u.preg &&
                ins->ops[0].u.preg == nxt->ops[1].u.preg) {
                nxt->ops[1].u.preg = ins->ops[1].u.preg;
                ins->op = MI_NOP;
                changed = true;
                continue;
            }
        }
        if (!changed) break;
    }

    free(live_after);
}

bool pir_msp430_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    /* Scan post-RA MIR for actual explicit and implicit uses/defs of callee-saved r5..r10.
     * Emitter prefers caller-saved r11 first via pick_tmp, so r10/r9 are only marked when
     * genuinely clobbered by an emitted sequence (not unconditionally!). */
    bool has_va = false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_VA_START) has_va = true;

            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG) {
                    msp_mark_if_cs(mf, ins->ops[k].u.preg);
                }
            }

            switch ((unsigned)ins->op) {
                case MI_AVR_LD:
                case MI_AVR_ST:
                    if (ins->width == 2u && ins->aux_width == 1u) {
                        msp_mark_if_cs(mf, msp_frame_pick_tmp(ins->ops[0].u.preg, ins->ops[1].u.preg, MREG_NONE));
                    }
                    break;
                case MI_LOAD_SLOT:
                case MI_STORE_SLOT: {
                    uint8_t w = (ins->width == 1u) ? 1u : 2u;
                    bool odd = (ins->op_count >= 3u && (ins->ops[2].u.imm & 1) != 0);
                    if (w == 2u && (ins->aux_width == 1u || odd)) {
                        msp_mark_if_cs(mf, msp_frame_pick_tmp(ins->ops[0].u.preg, MSP_SP, MREG_NONE));
                    }
                    break;
                }
                case MI_AVR_SUB:
                    if (ins->ops[0].u.preg == ins->ops[2].u.preg &&
                        ins->ops[0].u.preg != ins->ops[1].u.preg) {
                        msp_mark_if_cs(mf, msp_frame_pick_tmp(ins->ops[0].u.preg, ins->ops[1].u.preg, MREG_NONE));
                    }
                    break;
                case MI_AVR_MUL: {
                    MPReg d = ins->ops[0].u.preg, b_reg = ins->ops[2].u.preg;
                    MPReg ta = msp_frame_pick_tmp(d, b_reg, MREG_NONE);
                    MPReg tb = msp_frame_pick_tmp(d, ta, MREG_NONE);
                    msp_mark_if_cs(mf, ta);
                    msp_mark_if_cs(mf, tb);
                    break;
                }
                case MI_AVR_SHL:
                case MI_AVR_SHR:
                case MI_AVR_SAR:
                    msp_mark_if_cs(mf, msp_frame_pick_tmp(ins->ops[0].u.preg, ins->ops[1].u.preg, MREG_NONE));
                    break;
                case MI_AVR_ATOMIC_RMW:
                    if ((PirRmwOp)ins->aux_id != PIR_RMW_XCHG) {
                        msp_mark_if_cs(mf, msp_frame_pick_tmp(ins->ops[0].u.preg,
                                                              ins->ops[1].u.preg,
                                                              ins->ops[2].u.preg));
                    }
                    break;
                case MI_AVR_SWITCH_TBL:
                    msp_mark_if_cs(mf, msp_frame_pick_tmp(ins->ops[0].u.preg, MREG_NONE, MREG_NONE));
                    break;
                case MI_COPY_OUTARG_MEM: {
                    MPReg src_p = ins->ops[0].u.preg;
                    MPReg tmp = (src_p == MSP_R11) ? MSP_R10 : MSP_R11;
                    msp_mark_if_cs(mf, tmp);
                    if (ins->aux_id >= 2u) {
                        /* Unaligned 16-bit MI_AVR_LD(tmp, src_p, k) needs a second scratch temp. */
                        msp_mark_if_cs(mf, msp_frame_pick_tmp(tmp, src_p, MREG_NONE));
                    }
                    break;
                }
                case MI_VA_START: {
                    MPReg ap = ins->ops[0].u.preg;
                    MPReg tmp = (ap == MSP_R11) ? MSP_R10 : MSP_R11;
                    msp_mark_if_cs(mf, tmp);
                    break;
                }
                default:
                    break;
            }
        }
    }

    MPReg cs_gp[6];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = 5u; r <= 10u; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = MSP_GP(r);
        }
    }

    bool use_fp = mf->has_alloca_dyn || mf->is_variadic || has_va;
    MPReg frame_base = use_fp ? MSP_FP : MSP_SP;

    uint64_t saved_cs_sz = (uint64_t)n_cs_gp * 2u;
    uint64_t static_out  = mf->has_alloca_dyn ? 0u : pir_frame_align_up_u64(mf->max_out_args_bytes, 2u);
    uint64_t local_sz    = 0u;
    uint64_t sub_sp_sz   = 0u;
    int64_t  inarg_base  = 0;

    if (use_fp) {
        uint64_t cur = 0u;
        pir_frame_layout_slots_neg(mf, &cur, -(int64_t)saved_cs_sz, 2u, 2u, 64u);
        local_sz   = pir_frame_align_up_u64(cur, 2u);
        sub_sp_sz  = local_sz + static_out;
        inarg_base = 4; /* [r4 + 0] = saved r4, [r4 + 2] = retaddr, [r4 + 4] = inarg 0 */
    } else {
        /* Lay out small slots (<= 64B) closest to SP so the first local sits at [r1 + 0]
         * (unlocking 2-byte `mov @r1, dst` when static_out == 0). */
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
        sub_sp_sz  = pir_frame_align_up_u64(pos, 2u);
        local_sz   = sub_sp_sz - static_out;
        inarg_base = (int64_t)(sub_sp_sz + saved_cs_sz + 2u);
    }
    mf->local_frame_size = local_sz;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            if (use_fp) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(MSP_FP)));
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_IN_SP, 2u, 0u, mop_preg_def(MSP_FP)));
            }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cs_gp[i])));
            }
            if (sub_sp_sz > 0u) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-(int64_t)sub_sp_sz)));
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
                ld.aux_width = (w == 2u && (ins.aux_width == 1u || (off & 1) != 0)) ? 1u : w;
                PIR_VEC_PUSH(&out, ld);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                uint8_t w = (ins.width == 1u) ? 1u : 2u;
                MInst st = minst_make_3(MI_AVR_ST, w, loc,
                    mop_preg_use(ins.ops[0].u.preg), mop_preg_use(frame_base), mop_imm(off));
                st.aux_width = (w == 2u && (ins.aux_width == 1u || (off & 1) != 0)) ? 1u : w;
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
                    mop_preg_use(ins.ops[0].u.preg), mop_preg_use(MSP_SP), mop_imm(ins.ops[1].u.imm));
                st.aux_width = 2u;
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_COPY_OUTARG_MEM) {
                /* Copy ins.aux_id bytes from [src + k] to [sp + out_off + k]. */
                MPReg src_p = ins.ops[0].u.preg;
                int64_t out_off = ins.ops[1].u.imm;
                uint32_t sz = ins.aux_id;
                MPReg tmp = (src_p == MSP_R11) ? MSP_R10 : MSP_R11;
                uint32_t k = 0u;
                while (k + 2u <= sz) {
                    MInst ld = minst_make(MI_AVR_LD, 2u, loc);
                    ld.aux_width = 1u; /* source struct may be align-1 */
                    ld.op_count  = 3u;
                    ld.ops[0] = mop_preg_def(tmp);
                    ld.ops[1] = mop_preg_use(src_p);
                    ld.ops[2] = mop_imm((int64_t)k);
                    PIR_VEC_PUSH(&out, ld);
                    MInst st = minst_make_3(MI_AVR_ST, 2u, loc,
                        mop_preg_use(tmp), mop_preg_use(MSP_SP), mop_imm(out_off + (int64_t)k));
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
                        mop_preg_use(tmp), mop_preg_use(MSP_SP), mop_imm(out_off + (int64_t)k));
                    st.aux_width = 1u;
                    PIR_VEC_PUSH(&out, st);
                }
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                MPReg tmp = (ap == MSP_R11) ? MSP_R10 : MSP_R11;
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
                if (use_fp && mf->has_alloca_dyn) {
                    if (saved_cs_sz > 0u) {
                        emit_add_imm(&out, MSP_SP, MSP_FP, -(int64_t)saved_cs_sz, loc);
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_preg_use(MSP_FP)));
                    }
                } else if (sub_sp_sz > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm((int64_t)sub_sp_sz)));
                }
                for (uint32_t i = n_cs_gp; i > 0u; --i) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cs_gp[i - 1u])));
                }
                if (use_fp) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(MSP_FP)));
                }
                PIR_VEC_PUSH(&out, ins);
                continue;
            }
            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
        msp_peephole_block(blk);
    }

    return true;
}
