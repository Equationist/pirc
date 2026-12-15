/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Microchip PIC18 & PIC16 Enhanced Mid-Range Shared Frame Lowering & Post-RA Peepholes.
 *
 * Harvard architecture note: CALL pushes the return address onto the separate hardware
 * return stack, NOT onto the FSR1 software data stack!
 *
 * Frame layout with FP (use_fp: has_alloca_dyn || is_variadic || has_va; SP=FSR1, FP=FSR2/0x30):
 *   [FP + 2 ..]                            : incoming stack arguments
 *   [FP + 0]                               : saved FP (2 bytes)
 *   [FP - 2 .. FP - saved_cs_sz]           : saved callee-saved regs (r4..r7)
 *   [FP - saved_cs_sz - local_sz .. -2]    : local allocas & spill slots
 *   [SP + 0 .. SP + static_out - 2]        : outgoing stack arguments
 *
 * Frame layout without FP (!use_fp; SP=FSR1 directly — zero FP save/restore!):
 *   [SP + sub_sp_sz + saved_cs_sz ..]      : incoming stack arguments
 *   [SP + sub_sp_sz .. + saved_cs_sz - 2]  : saved callee-saved regs (r4..r7)
 *   [SP + static_out .. SP + sub_sp_sz - 2]: local allocas & spill slots
 *       (small slots <= 32B placed closest to SP so PIC16 hits 1-TCY MOVIW/MOVWI k[FSR1]!)
 *   [SP + 0 .. SP + static_out - 2]        : outgoing stack arguments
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

static uint16_t pic_inst_reads(const MInst *ins) {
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
            mask |= (uint16_t)((1u << PIC_R0) | (1u << PIC_R1) | (1u << PIC_R2) |
                               (1u << PIC_R3) | (1u << PIC_SP));
            break;
        case MI_AVR_RET:
            mask |= (uint16_t)((1u << PIC_R0) | (1u << PIC_R1) | (1u << PIC_R2) | (1u << PIC_R3) |
                               (1u << PIC_R4) | (1u << PIC_R5) | (1u << PIC_R6) | (1u << PIC_R7) |
                               (1u << PIC_FP) | (1u << PIC_SP));
            break;
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_ADJ_SP:
        case MI_AVR_IN_SP:
            mask |= (uint16_t)(1u << PIC_SP);
            break;
        case MI_AVR_TRAP:
            mask = 0xFFFFu;
            break;
        default:
            break;
    }
    return mask;
}

static uint16_t pic_inst_writes(const MInst *ins) {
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
            mask |= (uint16_t)((1u << PIC_R0) | (1u << PIC_R1) | (1u << PIC_R2) | (1u << PIC_R3) |
                               (1u << PIC_T0) | (1u << PIC_T1) | (1u << PIC_T2));
            break;
        case MI_AVR_OUT_SP:
        case MI_AVR_ADJ_SP:
            mask |= (uint16_t)(1u << PIC_SP);
            break;
        default:
            break;
    }
    return mask;
}

static bool pic_is_pure_reg_def(MOpcode op) {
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

static void pic_peephole_block(MBlock *blk) {
    uint32_t n = blk->insts.len;
    if (n == 0u) return;
    uint16_t *live_after = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
    if (!live_after) abort();

    for (uint32_t iter = 0u; iter < 3u; ++iter) {
        bool changed = false;
        /* Scratches T0, T1, T2 are never live across block boundaries. */
        uint16_t live = (uint16_t)(0xFFFFu & ~((1u << PIC_T0) | (1u << PIC_T1) | (1u << PIC_T2)));
        for (uint32_t j = n; j-- > 0u; ) {
            const MInst *ins = &blk->insts.data[j];
            live_after[j] = live;
            if (ins->op == MI_NOP) continue;
            uint16_t w = pic_inst_writes(ins);
            uint16_t r = pic_inst_reads(ins);
            live = (uint16_t)((live & (uint16_t)~w) | r);
        }

        for (uint32_t j = 0u; j < n; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;

            if (pic_is_pure_reg_def(ins->op) && ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def) {
                MPReg d = ins->ops[0].u.preg;
                if (d != PIC_SP && d != PIC_FP &&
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
                if (mv_s == rT && rD != PIC_SP && rD != PIC_FP &&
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

            /* Pattern 5: Redundant ZEXT8 rD, rD after an op that already produces a 0..255 value in rD! */
            if (nxt->op == MI_AVR_ZEXT8 &&
                ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def &&
                ins->ops[0].u.preg == nxt->ops[0].u.preg &&
                ins->ops[0].u.preg == nxt->ops[1].u.preg) {
                bool already_z8 = false;
                if (ins->op == MI_AVR_ZEXT8 || ins->op == MI_AVR_CMP_SET) already_z8 = true;
                else if (ins->op == MI_AVR_ANDI && ins->width == 2u && ((uint16_t)ins->ops[2].u.imm & 0xFF00u) == 0u) already_z8 = true;
                else if (ins->op == MI_AVR_LI && ins->width == 2u && ((uint16_t)ins->ops[1].u.imm & 0xFF00u) == 0u) already_z8 = true;
                else if (ins->op == MI_AVR_SHRI && ins->width == 2u && ins->ops[2].u.imm >= 8) already_z8 = true;
                if (already_z8) {
                    nxt->op = MI_NOP;
                    changed = true;
                    continue;
                }
                /* Narrow ADDI rD, rD, imm (w=2) followed by ZEXT8 rD, rD -> ADDI (w=1) + ZEXT8! */
                if (ins->op == MI_AVR_ADDI && ins->width == 2u) {
                    ins->width = 1u;
                    changed = true;
                    continue;
                }
            }

            /* Pattern 6: ADDI(w=2) rT, SP/FP, k (or MOV rT, SP/FP); LD/ST ..., rT, disp with rT dead
             * -> direct LD/ST ..., SP/FP, k+disp (uses PLUSW1 / MOVIW k[FSR1]!). */
            if (((ins->op == MI_AVR_ADDI && ins->width == 2u) || ins->op == MI_AVR_MOV) &&
                (ins->ops[1].u.preg == PIC_SP || ins->ops[1].u.preg == PIC_FP) &&
                (nxt->op == MI_AVR_LD || nxt->op == MI_AVR_ST)) {
                MPReg rT   = ins->ops[0].u.preg;
                MPReg base = ins->ops[1].u.preg;
                int64_t k0 = (ins->op == MI_AVR_ADDI) ? ins->ops[2].u.imm : 0;
                MPReg mem_b = nxt->ops[1].u.preg;
                bool rT_dead = (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u;
                bool st_uses_rT_val = (nxt->op == MI_AVR_ST && nxt->ops[0].u.preg == rT);
                int64_t ndisp = k0 + nxt->ops[2].u.imm;
                if (mem_b == rT && rT_dead && !st_uses_rT_val && ndisp >= -128 && ndisp <= 126) {
                    nxt->ops[1].u.preg = base;
                    nxt->ops[2].u.imm  = ndisp;
                    ins->op = MI_NOP;
                    changed = true;
                    continue;
                }
            }
        }
        if (!changed) break;
    }

    free(live_after);
}

bool pir_pic_frame_lower(MFunc *mf, PirDiag *diag) {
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
                    MPReg r = ins->ops[k].u.preg;
                    if (r >= PIC_R4 && r <= PIC_R7) {
                        mf->used_callee_gp_mask |= (1u << r);
                    }
                }
            }
        }
    }

    MPReg cs_gp[4];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = PIC_R4; r <= PIC_R7; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = PIC_GP(r);
        }
    }

    bool use_fp = mf->has_alloca_dyn || mf->is_variadic || has_va;
    MPReg frame_base = use_fp ? PIC_FP : PIC_SP;

    uint64_t saved_cs_sz = (uint64_t)n_cs_gp * 2u;
    uint64_t static_out  = mf->has_alloca_dyn ? 0u : pir_frame_align_up_u64(mf->max_out_args_bytes, 2u);
    uint64_t local_sz    = 0u;
    uint64_t sub_sp_sz   = 0u;
    int64_t  inarg_base  = 0;

    uint32_t max_slot_al = 2u;
    for (uint32_t s = 0u; s < mf->slots.len; ++s) {
        uint32_t al = mf->slots.data[s].align;
        if (al > 8u) al = 8u;
        if (al > max_slot_al) max_slot_al = al;
    }
    bool need_align8 = mf->has_calls || (max_slot_al > 2u);

    if (use_fp) {
        /* Entry SP is 8B-aligned; FP = entry_SP - 2, so address (FP - off) = entry_SP - (off + 2). */
        uint64_t cur = saved_cs_sz;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                MStackSlot *sl = &mf->slots.data[s];
                uint64_t sz = pir_frame_align_up_u64(sl->size > 0u ? sl->size : 2u, 2u);
                if ((pass == 0u) != (sz <= 32u)) continue;
                uint64_t al = (sl->align > 2u) ? (sl->align > 8u ? 8u : sl->align) : 2u;
                uint64_t off = pir_frame_align_up_u64(cur + sz + 2u, al) - 2u;
                sl->fp_offset = -(int64_t)off;
                cur = off;
            }
        }
        local_sz   = pir_frame_align_up_u64(cur - saved_cs_sz, 2u);
        sub_sp_sz  = local_sz + static_out;
        if (need_align8) {
            uint64_t tot = pir_frame_align_up_u64(2u + saved_cs_sz + sub_sp_sz, 8u);
            sub_sp_sz = tot - (2u + saved_cs_sz);
            local_sz  = sub_sp_sz - static_out;
        }
        inarg_base = 2; /* [FP + 0] = saved FP, [FP + 2] = inarg 0 (retaddr is on HW stack!) */
    } else {
        /* Place small slots (<= 32B) closest to SP (FSR1) so PIC16 uses 1-TCY MOVIW/MOVWI k[FSR1]
         * and PIC18 uses 2-TCY PLUSW1! Keep SP 8B-aligned when frame is non-empty. */
        uint64_t pos = static_out;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                MStackSlot *sl = &mf->slots.data[s];
                uint64_t sz = pir_frame_align_up_u64(sl->size > 0u ? sl->size : 2u, 2u);
                if ((pass == 0u) != (sz <= 32u)) continue;
                uint64_t al = (sl->align > 2u) ? (sl->align > 8u ? 8u : sl->align) : 2u;
                pos = pir_frame_align_up_u64(pos, al);
                sl->fp_offset = (int64_t)pos;
                pos += sz;
            }
        }
        sub_sp_sz = pir_frame_align_up_u64(pos, 2u);
        if (need_align8 && (sub_sp_sz + saved_cs_sz) > 0u) {
            uint64_t tot = pir_frame_align_up_u64(sub_sp_sz + saved_cs_sz, 8u);
            sub_sp_sz = tot - saved_cs_sz;
        }
        local_sz   = sub_sp_sz - static_out;
        inarg_base = (int64_t)(sub_sp_sz + saved_cs_sz); /* retaddr is on HW stack! */
    }
    mf->local_frame_size = local_sz;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            if (use_fp) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(PIC_FP)));
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_IN_SP, 2u, 0u, mop_preg_def(PIC_FP)));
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

            if (ins.op == MI_NOP) continue;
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
                ld.aux_width   = w;
                ld.is_volatile = ins.is_volatile;
                PIR_VEC_PUSH(&out, ld);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                uint8_t w = (ins.width == 1u) ? 1u : 2u;
                MInst st = minst_make_3(MI_AVR_ST, w, loc,
                    mop_preg_use(ins.ops[0].u.preg), mop_preg_use(frame_base), mop_imm(off));
                st.aux_width   = w;
                st.is_volatile = ins.is_volatile;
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
                    mop_preg_use(ins.ops[0].u.preg), mop_preg_use(PIC_SP), mop_imm(ins.ops[1].u.imm));
                st.aux_width = 2u;
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_COPY_OUTARG_MEM) {
                MPReg src_p = ins.ops[0].u.preg;
                int64_t out_off = ins.ops[1].u.imm;
                uint32_t sz = ins.aux_id;
                MPReg tmp = (src_p == PIC_T0) ? PIC_T1 : PIC_T0;
                uint32_t k = 0u;
                while (k + 2u <= sz) {
                    MInst ld = minst_make_3(MI_AVR_LD, 2u, loc,
                        mop_preg_def(tmp), mop_preg_use(src_p), mop_imm((int64_t)k));
                    ld.aux_width = 2u;
                    PIR_VEC_PUSH(&out, ld);
                    MInst st = minst_make_3(MI_AVR_ST, 2u, loc,
                        mop_preg_use(tmp), mop_preg_use(PIC_SP), mop_imm(out_off + (int64_t)k));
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
                        mop_preg_use(tmp), mop_preg_use(PIC_SP), mop_imm(out_off + (int64_t)k));
                    st.aux_width = 1u;
                    PIR_VEC_PUSH(&out, st);
                }
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                MPReg tmp = (ap == PIC_T0) ? PIC_T1 : PIC_T0;
                emit_add_imm(&out, tmp, frame_base, inarg_base + (int64_t)mf->va_fixed_stack_bytes, loc);
                MInst st = minst_make_3(MI_AVR_ST, 2u, loc, mop_preg_use(tmp), mop_preg_use(ap), mop_imm(0));
                st.aux_width = 2u;
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn && ins.ops[0].u.imm > 0) {
                    int64_t adj = (int64_t)pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, 8u);
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm(-adj)));
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn && ins.ops[0].u.imm > 0) {
                    int64_t adj = (int64_t)pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, 8u);
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm(adj)));
                }
                continue;
            }
            if (ins.op == MI_AVR_RET) {
                if (use_fp && mf->has_alloca_dyn) {
                    if (saved_cs_sz > 0u) {
                        emit_add_imm(&out, PIC_SP, PIC_FP, -(int64_t)saved_cs_sz, loc);
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_preg_use(PIC_FP)));
                    }
                } else if (sub_sp_sz > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm((int64_t)sub_sp_sz)));
                }
                for (uint32_t i = n_cs_gp; i > 0u; --i) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cs_gp[i - 1u])));
                }
                if (use_fp) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(PIC_FP)));
                }
                PIR_VEC_PUSH(&out, ins);
                continue;
            }
            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
        pic_peephole_block(blk);
    }

    return true;
}
