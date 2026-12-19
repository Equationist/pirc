/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared 16-bit Frame Layout, Prologue/Epilogue Lowering, & Post-RA Peepholes for
 * Microchip PIC18/PIC16, Zilog Z80, and MOS 6502/65C02/65816.
 *
 * All three targets share the MI_AVR_* 16-bit/8-bit MIR representation and 6-pattern
 * post-RA local peephole optimizer, parameterized by Emb16FrameCfg for:
 *   - Physical register IDs (R0..R3, callee-saved range, T0..T2, FP, SP, extra caller-saved)
 *   - Stack return-address placement (unified HW stack on Z80 vs separate return stack on PIC/65xx)
 *   - Slot alignment / 8-byte SP alignment (PIC) vs 2-byte alignment (Z80/65xx)
 *   - Combined single ADJ_SP + ST/LD callee-saved sequence when !use_fp (MOS 65xx)
 *   - Target-specific peephole displacement bounds and base/operand constraints
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    MPReg    r_fp;
    MPReg    r_sp;
    MPReg    r_t0;
    MPReg    r_t1;
    MPReg    r_t2;
    MPReg    cs_first;
    MPReg    cs_last;
    uint16_t call_read_mask;
    uint16_t call_write_mask;
    uint16_t ret_read_mask;
    uint16_t scratch_mask;
    uint64_t retaddr_on_data_stack;
    uint64_t small_slot_thresh;
    int64_t  pat6_disp_min;
    int64_t  pat6_disp_max;
    bool     push_pop_write_sp;
    bool     pat1_forbid_sp_fp;
    bool     pat6_only_sp_fp;
    bool     align8_slots_and_frame;
    bool     nofp_combined_sp_adj;
    bool     cs_on_hw_stack;
} Emb16FrameCfg;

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

static uint16_t emb16_inst_reads(const Emb16FrameCfg *cfg, const MInst *ins) {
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
            mask |= cfg->call_read_mask;
            break;
        case MI_AVR_RET:
            mask |= cfg->ret_read_mask;
            break;
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_ADJ_SP:
        case MI_AVR_IN_SP:
            mask |= (uint16_t)(1u << cfg->r_sp);
            break;
        case MI_AVR_TRAP:
            mask = 0xFFFFu;
            break;
        default:
            break;
    }
    return mask;
}

static uint16_t emb16_inst_writes(const Emb16FrameCfg *cfg, const MInst *ins) {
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
            mask |= cfg->call_write_mask;
            break;
        case MI_AVR_PUSH:
        case MI_AVR_POP:
            if (cfg->push_pop_write_sp) {
                mask |= (uint16_t)(1u << cfg->r_sp);
            }
            break;
        case MI_AVR_OUT_SP:
        case MI_AVR_ADJ_SP:
            mask |= (uint16_t)(1u << cfg->r_sp);
            break;
        default:
            break;
    }
    return mask;
}

static bool emb16_is_pure_reg_def(MOpcode op) {
    switch ((unsigned)op) {
        case MI_AVR_LI: case MI_AVR_MOV: case MI_AVR_SYM_ADDR:
        case MI_AVR_ADD: case MI_AVR_SUB: case MI_AVR_ADDI:
        case MI_AVR_AND: case MI_AVR_ANDI: case MI_AVR_OR: case MI_AVR_ORI:
        case MI_AVR_XOR: case MI_AVR_XORI:
        case MI_AVR_SHLI: case MI_AVR_SHRI: case MI_AVR_SARI:
        case MI_AVR_ZEXT8: case MI_AVR_SEXT8: case MI_AVR_BITOP:
            return true;
        default:
            return false;
    }
}

static void emb16_peephole_block(const Emb16FrameCfg *cfg, MBlock *blk) {
    uint32_t n = blk->insts.len;
    if (n == 0u) return;
    uint16_t *live_after = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
    if (!live_after) abort();

    for (uint32_t iter = 0u; iter < 3u; ++iter) {
        bool changed = false;
        /* Scratches T0, T1, T2 are never live across block boundaries. */
        uint16_t live = (uint16_t)(0xFFFFu & ~(unsigned)cfg->scratch_mask);
        for (uint32_t j = n; j-- > 0u; ) {
            const MInst *ins = &blk->insts.data[j];
            live_after[j] = live;
            if (ins->op == MI_NOP) continue;
            uint16_t w = emb16_inst_writes(cfg, ins);
            uint16_t r = emb16_inst_reads(cfg, ins);
            live = (uint16_t)((live & (uint16_t)~w) | r);
        }

        for (uint32_t j = 0u; j < n; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;

            if (emb16_is_pure_reg_def(ins->op) && ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def) {
                MPReg d = ins->ops[0].u.preg;
                if (d != cfg->r_sp && d != cfg->r_fp &&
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
                bool ok_rs = !cfg->pat1_forbid_sp_fp || (rS != cfg->r_sp && rS != cfg->r_fp);
                if (st_s == rT && st_b != rT && ok_rs &&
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
                if (mv_s == rT && rD != cfg->r_sp && rD != cfg->r_fp &&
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

            /* Pattern 5: Redundant ZEXT8 rD, rD after an op already producing 0..255. */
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

            /* Pattern 6: ADDI(w=2) rT, base, k (or MOV rT, base); LD/ST ..., rT, disp with rT dead
             * -> direct LD/ST ..., base, k+disp. */
            if (((ins->op == MI_AVR_ADDI && ins->width == 2u) || ins->op == MI_AVR_MOV) &&
                (!cfg->pat6_only_sp_fp ||
                 ins->ops[1].u.preg == cfg->r_sp || ins->ops[1].u.preg == cfg->r_fp) &&
                (nxt->op == MI_AVR_LD || nxt->op == MI_AVR_ST)) {
                MPReg rT   = ins->ops[0].u.preg;
                MPReg base = ins->ops[1].u.preg;
                int64_t k0 = (ins->op == MI_AVR_ADDI) ? ins->ops[2].u.imm : 0;
                MPReg mem_b = nxt->ops[1].u.preg;
                bool rT_dead = (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u;
                bool st_uses_rT_val = (nxt->op == MI_AVR_ST && nxt->ops[0].u.preg == rT);
                int64_t ndisp = k0 + nxt->ops[2].u.imm;
                if (mem_b == rT && rT_dead && !st_uses_rT_val &&
                    ndisp >= cfg->pat6_disp_min && ndisp <= cfg->pat6_disp_max) {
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

static bool emb16_frame_lower(const Emb16FrameCfg *cfg, MFunc *mf, PirDiag *diag) {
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
                    if (r >= cfg->cs_first && r <= cfg->cs_last) {
                        mf->used_callee_gp_mask |= (1u << r);
                    }
                }
            }
        }
    }

    MPReg cs_gp[8];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = (uint32_t)cfg->cs_first; r <= (uint32_t)cfg->cs_last; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = (MPReg)r;
        }
    }

    bool use_fp = mf->has_alloca_dyn || mf->is_variadic || has_va;
    MPReg frame_base = use_fp ? cfg->r_fp : cfg->r_sp;

    uint64_t saved_cs_sz = cfg->cs_on_hw_stack ? 0u : ((uint64_t)n_cs_gp * 2u);
    uint64_t static_out  = mf->has_alloca_dyn ? 0u : pir_frame_align_up_u64(mf->max_out_args_bytes, 2u);
    uint64_t local_sz    = 0u;
    uint64_t sub_sp_sz   = 0u;
    int64_t  inarg_base  = 0;

    bool need_align8 = false;
    if (cfg->align8_slots_and_frame) {
        uint32_t max_slot_al = 2u;
        for (uint32_t s = 0u; s < mf->slots.len; ++s) {
            uint32_t al = mf->slots.data[s].align;
            if (al > 8u) al = 8u;
            if (al > max_slot_al) max_slot_al = al;
        }
        need_align8 = mf->has_calls || (max_slot_al > 2u);
    }

    if (use_fp) {
        uint64_t cur = saved_cs_sz;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                MStackSlot *sl = &mf->slots.data[s];
                uint64_t sz = pir_frame_align_up_u64(sl->size > 0u ? sl->size : 2u, 2u);
                if ((pass == 0u) != (sz <= cfg->small_slot_thresh)) continue;
                if (cfg->align8_slots_and_frame) {
                    /* Entry SP is 8B-aligned; FP = entry_SP - 2, so (FP - off) = entry_SP - (off + 2). */
                    uint64_t al = (sl->align > 2u) ? (sl->align > 8u ? 8u : sl->align) : 2u;
                    uint64_t off = pir_frame_align_up_u64(cur + sz + 2u, al) - 2u;
                    sl->fp_offset = -(int64_t)off;
                    cur = off;
                } else {
                    cur += sz;
                    sl->fp_offset = -(int64_t)cur;
                }
            }
        }
        local_sz  = pir_frame_align_up_u64(cur - saved_cs_sz, 2u);
        sub_sp_sz = local_sz + static_out;
        if (need_align8) {
            uint64_t tot = pir_frame_align_up_u64(2u + saved_cs_sz + sub_sp_sz, 8u);
            sub_sp_sz = tot - (2u + saved_cs_sz);
            local_sz  = sub_sp_sz - static_out;
        }
        inarg_base = cfg->cs_on_hw_stack ? 0 : (int64_t)(2u + cfg->retaddr_on_data_stack);
    } else {
        uint64_t pos = static_out;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                MStackSlot *sl = &mf->slots.data[s];
                uint64_t sz = pir_frame_align_up_u64(sl->size > 0u ? sl->size : 2u, 2u);
                if ((pass == 0u) != (sz <= cfg->small_slot_thresh)) continue;
                if (cfg->align8_slots_and_frame) {
                    uint64_t al = (sl->align > 2u) ? (sl->align > 8u ? 8u : sl->align) : 2u;
                    pos = pir_frame_align_up_u64(pos, al);
                }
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
        inarg_base = (int64_t)(sub_sp_sz + saved_cs_sz + cfg->retaddr_on_data_stack);
    }
    mf->local_frame_size = local_sz;

    uint64_t total_nofp_sp = sub_sp_sz + saved_cs_sz;
    uint64_t call_adj_align = cfg->align8_slots_and_frame ? 8u : 2u;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            if (!use_fp && cfg->nofp_combined_sp_adj) {
                if (total_nofp_sp > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u,
                                                    mop_imm(-(int64_t)total_nofp_sp)));
                }
                for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                    MInst st = minst_make_3(MI_AVR_ST, 2u, 0u,
                        mop_preg_use(cs_gp[i]), mop_preg_use(cfg->r_sp),
                        mop_imm((int64_t)(sub_sp_sz + (uint64_t)i * 2u)));
                    st.aux_width = 2u;
                    PIR_VEC_PUSH(&out, st);
                }
            } else {
                if (use_fp) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cfg->r_fp)));
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_IN_SP, 2u, 0u, mop_preg_def(cfg->r_fp)));
                }
                for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cs_gp[i])));
                }
                if (sub_sp_sz > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-(int64_t)sub_sp_sz)));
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
                    mop_preg_use(ins.ops[0].u.preg), mop_preg_use(cfg->r_sp), mop_imm(ins.ops[1].u.imm));
                st.aux_width = 2u;
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_COPY_OUTARG_MEM) {
                MPReg src_p = ins.ops[0].u.preg;
                int64_t out_off = ins.ops[1].u.imm;
                uint32_t sz = ins.aux_id;
                MPReg tmp = (src_p == cfg->r_t0) ? cfg->r_t1 : cfg->r_t0;
                uint32_t k = 0u;
                while (k + 2u <= sz) {
                    MInst ld = minst_make_3(MI_AVR_LD, 2u, loc,
                        mop_preg_def(tmp), mop_preg_use(src_p), mop_imm((int64_t)k));
                    ld.aux_width = 2u;
                    PIR_VEC_PUSH(&out, ld);
                    MInst st = minst_make_3(MI_AVR_ST, 2u, loc,
                        mop_preg_use(tmp), mop_preg_use(cfg->r_sp), mop_imm(out_off + (int64_t)k));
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
                        mop_preg_use(tmp), mop_preg_use(cfg->r_sp), mop_imm(out_off + (int64_t)k));
                    st.aux_width = 1u;
                    PIR_VEC_PUSH(&out, st);
                }
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                MPReg tmp = (ap == cfg->r_t0) ? cfg->r_t1 : cfg->r_t0;
                emit_add_imm(&out, tmp, frame_base, inarg_base + (int64_t)mf->va_fixed_stack_bytes, loc);
                MInst st = minst_make_3(MI_AVR_ST, 2u, loc, mop_preg_use(tmp), mop_preg_use(ap), mop_imm(0));
                st.aux_width = 2u;
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn && ins.ops[0].u.imm > 0) {
                    int64_t adj = (int64_t)pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, call_adj_align);
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm(-adj)));
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn && ins.ops[0].u.imm > 0) {
                    int64_t adj = (int64_t)pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, call_adj_align);
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm(adj)));
                }
                continue;
            }
            if (ins.op == MI_AVR_RET) {
                if (!use_fp && cfg->nofp_combined_sp_adj) {
                    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                        MInst ld = minst_make_3(MI_AVR_LD, 2u, loc,
                            mop_preg_def(cs_gp[i]), mop_preg_use(cfg->r_sp),
                            mop_imm((int64_t)(sub_sp_sz + (uint64_t)i * 2u)));
                        ld.aux_width = 2u;
                        PIR_VEC_PUSH(&out, ld);
                    }
                    if (total_nofp_sp > 0u) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc,
                                                        mop_imm((int64_t)total_nofp_sp)));
                    }
                } else {
                    if (use_fp && mf->has_alloca_dyn) {
                        if (saved_cs_sz > 0u) {
                            emit_add_imm(&out, cfg->r_sp, cfg->r_fp, -(int64_t)saved_cs_sz, loc);
                        } else {
                            PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_preg_use(cfg->r_fp)));
                        }
                    } else if (sub_sp_sz > 0u) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm((int64_t)sub_sp_sz)));
                    }
                    for (uint32_t i = n_cs_gp; i > 0u; --i) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cs_gp[i - 1u])));
                    }
                    if (use_fp) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cfg->r_fp)));
                    }
                }
                PIR_VEC_PUSH(&out, ins);
                continue;
            }
            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
        emb16_peephole_block(cfg, blk);
    }

    return true;
}

/* =========================================================================
 * Target-Specific Entry Points
 * ========================================================================= */

bool pir_pic_frame_lower(MFunc *mf, PirDiag *diag) {
    static const Emb16FrameCfg pic_cfg = {
        .r_fp                   = PIC_FP,
        .r_sp                   = PIC_SP,
        .r_t0                   = PIC_T0,
        .r_t1                   = PIC_T1,
        .r_t2                   = PIC_T2,
        .cs_first               = PIC_R4,
        .cs_last                = PIC_R7,
        .call_read_mask         = (uint16_t)((1u << PIC_R0) | (1u << PIC_R1) | (1u << PIC_R2) |
                                             (1u << PIC_R3) | (1u << PIC_SP)),
        .call_write_mask        = (uint16_t)((1u << PIC_R0) | (1u << PIC_R1) | (1u << PIC_R2) |
                                             (1u << PIC_R3) | (1u << PIC_T0) | (1u << PIC_T1) |
                                             (1u << PIC_T2)),
        .ret_read_mask          = (uint16_t)((1u << PIC_R0) | (1u << PIC_R1) | (1u << PIC_R2) |
                                             (1u << PIC_R3) | (1u << PIC_R4) | (1u << PIC_R5) |
                                             (1u << PIC_R6) | (1u << PIC_R7) | (1u << PIC_FP) |
                                             (1u << PIC_SP)),
        .scratch_mask           = (uint16_t)((1u << PIC_T0) | (1u << PIC_T1) | (1u << PIC_T2)),
        .retaddr_on_data_stack  = 0u,
        .small_slot_thresh      = 32u,
        .pat6_disp_min          = -128,
        .pat6_disp_max          = 126,
        .push_pop_write_sp      = false,
        .pat1_forbid_sp_fp      = false,
        .pat6_only_sp_fp        = true,
        .align8_slots_and_frame = true,
        .nofp_combined_sp_adj   = false,
    };
    return emb16_frame_lower(&pic_cfg, mf, diag);
}

bool pir_z80_frame_lower(MFunc *mf, PirDiag *diag) {
    static const Emb16FrameCfg z80_cfg = {
        .r_fp                   = Z80_FP,
        .r_sp                   = Z80_SP,
        .r_t0                   = Z80_T0,
        .r_t1                   = Z80_T1,
        .r_t2                   = Z80_T2,
        .cs_first               = Z80_R4,
        .cs_last                = Z80_R9,
        .call_read_mask         = (uint16_t)((1u << Z80_R0) | (1u << Z80_R1) | (1u << Z80_R2) |
                                             (1u << Z80_R3) | (1u << Z80_SP)),
        .call_write_mask        = (uint16_t)((1u << Z80_R0) | (1u << Z80_R1) | (1u << Z80_R2) |
                                             (1u << Z80_R3) | (1u << Z80_T0) | (1u << Z80_T1) |
                                             (1u << Z80_T2)),
        .ret_read_mask          = (uint16_t)((1u << Z80_R0) | (1u << Z80_R1) | (1u << Z80_R2) |
                                             (1u << Z80_R3) | (1u << Z80_R4) | (1u << Z80_R5) |
                                             (1u << Z80_R6) | (1u << Z80_R7) | (1u << Z80_R8) |
                                             (1u << Z80_R9) | (1u << Z80_FP) | (1u << Z80_SP)),
        .scratch_mask           = (uint16_t)((1u << Z80_T0) | (1u << Z80_T1) | (1u << Z80_T2)),
        .retaddr_on_data_stack  = 2u,
        .small_slot_thresh      = 32u,
        .pat6_disp_min          = -32768,
        .pat6_disp_max          = 32767,
        .push_pop_write_sp      = true,
        .pat1_forbid_sp_fp      = true,
        .pat6_only_sp_fp        = false,
        .align8_slots_and_frame = false,
        .nofp_combined_sp_adj   = false,
    };
    return emb16_frame_lower(&z80_cfg, mf, diag);
}

bool pir_mos65_frame_lower(MFunc *mf, PirDiag *diag) {
    static const Emb16FrameCfg mos65_cfg = {
        .r_fp                   = MOS65_FP,
        .r_sp                   = MOS65_SP,
        .r_t0                   = MOS65_T0,
        .r_t1                   = MOS65_T1,
        .r_t2                   = MOS65_T2,
        .cs_first               = MOS65_R4,
        .cs_last                = MOS65_R9,
        .call_read_mask         = (uint16_t)((1u << MOS65_R0) | (1u << MOS65_R1) | (1u << MOS65_R2) |
                                             (1u << MOS65_R3) | (1u << MOS65_SP)),
        .call_write_mask        = (uint16_t)((1u << MOS65_R0) | (1u << MOS65_R1) | (1u << MOS65_R2) |
                                             (1u << MOS65_R3) | (1u << MOS65_R10) | (1u << MOS65_T0) |
                                             (1u << MOS65_T1) | (1u << MOS65_T2)),
        .ret_read_mask          = (uint16_t)((1u << MOS65_R0) | (1u << MOS65_R1) | (1u << MOS65_R2) |
                                             (1u << MOS65_R3) | (1u << MOS65_R4) | (1u << MOS65_R5) |
                                             (1u << MOS65_R6) | (1u << MOS65_R7) | (1u << MOS65_R8) |
                                             (1u << MOS65_R9) | (1u << MOS65_FP) | (1u << MOS65_SP)),
        .scratch_mask           = (uint16_t)((1u << MOS65_T0) | (1u << MOS65_T1) | (1u << MOS65_T2)),
        .retaddr_on_data_stack  = 0u,
        .small_slot_thresh      = 64u,
        .pat6_disp_min          = 0,
        .pat6_disp_max          = 254,
        .push_pop_write_sp      = false,
        .pat1_forbid_sp_fp      = false,
        .pat6_only_sp_fp        = false,
        .align8_slots_and_frame = false,
        .nofp_combined_sp_adj   = true,
    };
    return emb16_frame_lower(&mos65_cfg, mf, diag);
}

bool pir_pic24_frame_lower(MFunc *mf, PirDiag *diag) {
    static const Emb16FrameCfg pic24_cfg = {
        .r_fp                   = PIC24_FP,
        .r_sp                   = PIC24_SP,
        .r_t0                   = PIC24_SCRATCH_GP0,
        .r_t1                   = PIC24_SCRATCH_GP1,
        .r_t2                   = PIC24_SCRATCH_GP2,
        .cs_first               = PIC24_W8,
        .cs_last                = PIC24_W12,
        .call_read_mask         = (uint16_t)((1u << PIC24_W0) | (1u << PIC24_W1) |
                                             (1u << PIC24_W2) | (1u << PIC24_W3) |
                                             (1u << PIC24_SP)),
        .call_write_mask        = (uint16_t)((1u << PIC24_W0) | (1u << PIC24_W1) |
                                             (1u << PIC24_W2) | (1u << PIC24_W3) |
                                             (1u << PIC24_W4) | (1u << PIC24_W5) |
                                             (1u << PIC24_W6) | (1u << PIC24_W7)),
        .ret_read_mask          = (uint16_t)((1u << PIC24_W0) | (1u << PIC24_W1) |
                                             (1u << PIC24_W2) | (1u << PIC24_W3) |
                                             (1u << PIC24_W8) | (1u << PIC24_W9) |
                                             (1u << PIC24_W10) | (1u << PIC24_W11) |
                                             (1u << PIC24_W12) | (1u << PIC24_FP) |
                                             (1u << PIC24_SP)),
        .scratch_mask           = (uint16_t)((1u << PIC24_W6) | (1u << PIC24_W7) |
                                             (1u << PIC24_W12)),
        .retaddr_on_data_stack  = 0u,
        .small_slot_thresh      = 64u,
        .pat6_disp_min          = -512,
        .pat6_disp_max          = 511,
        .push_pop_write_sp      = false,
        .pat1_forbid_sp_fp      = false,
        .pat6_only_sp_fp        = false,
        .align8_slots_and_frame = false,
        .nofp_combined_sp_adj   = false,
        .cs_on_hw_stack         = true,
    };
    return emb16_frame_lower(&pic24_cfg, mf, diag);
}
