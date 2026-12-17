/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * MOS 6502 / WDC 65C02 / WDC 65816 Shared Frame Lowering & Post-RA Peepholes.
 *
 * JSR/RTS uses the hardware stack ($0100-$01FF on 6502/65C02, 16-bit S on 65816),
 * completely separate from the 16-bit software data stack SP (ZP $1E:$1F)!
 *
 * Frame layout without FP (!use_fp — common fast path, single ADJ_SP in prolog/epilog!):
 *   [SP + sub_sp_sz + saved_cs_sz ..]      : incoming stack arguments
 *   [SP + sub_sp_sz .. + saved_cs_sz - 2]  : saved callee-saved regs (r4..r9)
 *   [SP + static_out .. SP + sub_sp_sz - 2]: local allocas & spill slots
 *       (small slots <= 64B placed closest to SP for direct (SP),Y indexed access!)
 *   [SP + 0 .. SP + static_out - 2]        : outgoing stack arguments
 *
 * Frame layout with FP (use_fp: has_alloca_dyn || is_variadic || has_va):
 *   [FP + 2 ..]                            : incoming stack arguments
 *   [FP + 0]                               : saved FP (2 bytes)
 *   [FP - 2 .. FP - saved_cs_sz]           : saved callee-saved regs (r4..r9)
 *   [FP - saved_cs_sz - local_sz .. -2]    : local allocas & spill slots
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

static uint16_t mos65_inst_reads(const MInst *ins) {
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
            mask |= (uint16_t)((1u << MOS65_R0) | (1u << MOS65_R1) | (1u << MOS65_R2) |
                               (1u << MOS65_R3) | (1u << MOS65_SP));
            break;
        case MI_AVR_RET:
            mask |= (uint16_t)((1u << MOS65_R0) | (1u << MOS65_R1) | (1u << MOS65_R2) |
                               (1u << MOS65_R3) | (1u << MOS65_R4) | (1u << MOS65_R5) |
                               (1u << MOS65_R6) | (1u << MOS65_R7) | (1u << MOS65_R8) |
                               (1u << MOS65_R9) | (1u << MOS65_FP) | (1u << MOS65_SP));
            break;
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_ADJ_SP:
        case MI_AVR_IN_SP:
            mask |= (uint16_t)(1u << MOS65_SP);
            break;
        case MI_AVR_TRAP:
            mask = 0xFFFFu;
            break;
        default:
            break;
    }
    return mask;
}

static uint16_t mos65_inst_writes(const MInst *ins) {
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
            mask |= (uint16_t)((1u << MOS65_R0) | (1u << MOS65_R1) | (1u << MOS65_R2) |
                               (1u << MOS65_R3) | (1u << MOS65_R10) |
                               (1u << MOS65_T0) | (1u << MOS65_T1) | (1u << MOS65_T2));
            break;
        case MI_AVR_OUT_SP:
        case MI_AVR_ADJ_SP:
            mask |= (uint16_t)(1u << MOS65_SP);
            break;
        default:
            break;
    }
    return mask;
}

static bool mos65_is_pure_reg_def(MOpcode op) {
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

static void mos65_peephole_block(MBlock *blk) {
    uint32_t n = blk->insts.len;
    if (n == 0u) return;
    uint16_t *live_after = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
    if (!live_after) abort();

    for (uint32_t iter = 0u; iter < 3u; ++iter) {
        bool changed = false;
        uint16_t live = (uint16_t)(0xFFFFu & ~((1u << MOS65_T0) | (1u << MOS65_T1) | (1u << MOS65_T2)));
        for (uint32_t j = n; j-- > 0u; ) {
            const MInst *ins = &blk->insts.data[j];
            live_after[j] = live;
            if (ins->op == MI_NOP) continue;
            uint16_t w = mos65_inst_writes(ins);
            uint16_t r = mos65_inst_reads(ins);
            live = (uint16_t)((live & (uint16_t)~w) | r);
        }

        for (uint32_t j = 0u; j < n; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;

            if (mos65_is_pure_reg_def(ins->op) && ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def) {
                MPReg d = ins->ops[0].u.preg;
                if (d != MOS65_SP && d != MOS65_FP &&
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
                if (mv_s == rT && rD != MOS65_SP && rD != MOS65_FP &&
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

            /* Pattern 5: Redundant ZEXT8 after op already producing 0..255. */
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
                if (ins->op == MI_AVR_ADDI && ins->width == 2u) {
                    ins->width = 1u;
                    changed = true;
                    continue;
                }
            }

            /* Pattern 6: ADDI(w=2) rT, rB, k (or MOV rT, rB); LD/ST ..., rT, disp with rT dead
             * -> direct LD/ST ..., rB, k+disp (hits (rB),Y directly on 6502/65C02/65816!). */
            if (((ins->op == MI_AVR_ADDI && ins->width == 2u) || ins->op == MI_AVR_MOV) &&
                (nxt->op == MI_AVR_LD || nxt->op == MI_AVR_ST)) {
                MPReg rT    = ins->ops[0].u.preg;
                MPReg base  = ins->ops[1].u.preg;
                int64_t k0  = (ins->op == MI_AVR_ADDI) ? ins->ops[2].u.imm : 0;
                MPReg mem_b = nxt->ops[1].u.preg;
                bool rT_dead = (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u;
                bool st_uses_rT_val = (nxt->op == MI_AVR_ST && nxt->ops[0].u.preg == rT);
                int64_t ndisp = k0 + nxt->ops[2].u.imm;
                if (mem_b == rT && rT_dead && !st_uses_rT_val && ndisp >= 0 && ndisp <= 254) {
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

bool pir_mos65_frame_lower(MFunc *mf, PirDiag *diag) {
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
                    if (r >= MOS65_R4 && r <= MOS65_R9) {
                        mf->used_callee_gp_mask |= (1u << r);
                    }
                }
            }
        }
    }

    MPReg cs_gp[6];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = MOS65_R4; r <= MOS65_R9; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = MOS65_GP(r);
        }
    }

    bool use_fp = mf->has_alloca_dyn || mf->is_variadic || has_va;
    MPReg frame_base = use_fp ? MOS65_FP : MOS65_SP;

    uint64_t saved_cs_sz = (uint64_t)n_cs_gp * 2u;
    uint64_t static_out  = mf->has_alloca_dyn ? 0u : pir_frame_align_up_u64(mf->max_out_args_bytes, 2u);
    uint64_t local_sz    = 0u;
    uint64_t sub_sp_sz   = 0u;
    int64_t  inarg_base  = 0;

    if (use_fp) {
        uint64_t cur = saved_cs_sz;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                MStackSlot *sl = &mf->slots.data[s];
                uint64_t sz = pir_frame_align_up_u64(sl->size > 0u ? sl->size : 2u, 2u);
                if ((pass == 0u) != (sz <= 64u)) continue;
                cur += sz;
                sl->fp_offset = -(int64_t)cur;
            }
        }
        local_sz   = pir_frame_align_up_u64(cur - saved_cs_sz, 2u);
        sub_sp_sz  = local_sz + static_out;
        inarg_base = 2; /* [FP + 0] = saved FP, [FP + 2] = inarg 0 (retaddr is on HW stack) */
    } else {
        uint64_t pos = static_out;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                MStackSlot *sl = &mf->slots.data[s];
                uint64_t sz = pir_frame_align_up_u64(sl->size > 0u ? sl->size : 2u, 2u);
                if ((pass == 0u) != (sz <= 64u)) continue;
                sl->fp_offset = (int64_t)pos;
                pos += sz;
            }
        }
        sub_sp_sz  = pir_frame_align_up_u64(pos, 2u);
        local_sz   = sub_sp_sz - static_out;
        inarg_base = (int64_t)(sub_sp_sz + saved_cs_sz);
    }
    mf->local_frame_size = local_sz;

    uint64_t total_nofp_sp = sub_sp_sz + saved_cs_sz;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            if (use_fp) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(MOS65_FP)));
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_IN_SP, 2u, 0u, mop_preg_def(MOS65_FP)));
                for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cs_gp[i])));
                }
                if (sub_sp_sz > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-(int64_t)sub_sp_sz)));
                }
            } else {
                if (total_nofp_sp > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-(int64_t)total_nofp_sp)));
                }
                for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                    MInst st = minst_make_3(MI_AVR_ST, 2u, 0u,
                        mop_preg_use(cs_gp[i]), mop_preg_use(MOS65_SP),
                        mop_imm((int64_t)(sub_sp_sz + (uint64_t)i * 2u)));
                    st.aux_width = 2u;
                    PIR_VEC_PUSH(&out, st);
                }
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
                    mop_preg_use(ins.ops[0].u.preg), mop_preg_use(MOS65_SP), mop_imm(ins.ops[1].u.imm));
                st.aux_width = 2u;
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_COPY_OUTARG_MEM) {
                MPReg src_p = ins.ops[0].u.preg;
                int64_t out_off = ins.ops[1].u.imm;
                uint32_t sz = ins.aux_id;
                MPReg tmp = (src_p == MOS65_T0) ? MOS65_T1 : MOS65_T0;
                uint32_t k = 0u;
                while (k + 2u <= sz) {
                    MInst ld = minst_make_3(MI_AVR_LD, 2u, loc,
                        mop_preg_def(tmp), mop_preg_use(src_p), mop_imm((int64_t)k));
                    ld.aux_width = 2u;
                    PIR_VEC_PUSH(&out, ld);
                    MInst st = minst_make_3(MI_AVR_ST, 2u, loc,
                        mop_preg_use(tmp), mop_preg_use(MOS65_SP), mop_imm(out_off + (int64_t)k));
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
                        mop_preg_use(tmp), mop_preg_use(MOS65_SP), mop_imm(out_off + (int64_t)k));
                    st.aux_width = 1u;
                    PIR_VEC_PUSH(&out, st);
                }
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap  = ins.ops[0].u.preg;
                MPReg tmp = (ap == MOS65_T0) ? MOS65_T1 : MOS65_T0;
                emit_add_imm(&out, tmp, frame_base, inarg_base + (int64_t)mf->va_fixed_stack_bytes, loc);
                MInst st = minst_make_3(MI_AVR_ST, 2u, loc, mop_preg_use(tmp), mop_preg_use(ap), mop_imm(0));
                st.aux_width = 2u;
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn && ins.ops[0].u.imm > 0) {
                    int64_t adj = (int64_t)pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, 2u);
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm(-adj)));
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn && ins.ops[0].u.imm > 0) {
                    int64_t adj = (int64_t)pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, 2u);
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm(adj)));
                }
                continue;
            }
            if (ins.op == MI_AVR_RET) {
                if (use_fp) {
                    if (mf->has_alloca_dyn) {
                        if (saved_cs_sz > 0u) {
                            emit_add_imm(&out, MOS65_SP, MOS65_FP, -(int64_t)saved_cs_sz, loc);
                        } else {
                            PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_preg_use(MOS65_FP)));
                        }
                    } else if (sub_sp_sz > 0u) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm((int64_t)sub_sp_sz)));
                    }
                    for (uint32_t i = n_cs_gp; i > 0u; --i) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cs_gp[i - 1u])));
                    }
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(MOS65_FP)));
                } else {
                    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                        MInst ld = minst_make_3(MI_AVR_LD, 2u, loc,
                            mop_preg_def(cs_gp[i]), mop_preg_use(MOS65_SP),
                            mop_imm((int64_t)(sub_sp_sz + (uint64_t)i * 2u)));
                        ld.aux_width = 2u;
                        PIR_VEC_PUSH(&out, ld);
                    }
                    if (total_nofp_sp > 0u) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm((int64_t)total_nofp_sp)));
                    }
                }
                PIR_VEC_PUSH(&out, ins);
                continue;
            }
            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
        mos65_peephole_block(blk);
    }

    return true;
}
