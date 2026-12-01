/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * RISC-V 32-bit (RV32IMAFD / ILP32D) Frame Layout & Prologue/Epilogue Lowering.
 *
 * Frame layout (fp = s0 = incoming caller sp, sp always 16-byte aligned):
 *   [fp + 0, fp + ...]            : incoming stack arguments
 *   [fp - va_save_bytes .. fp - 4]: vararg GP save area (a[va_fixed_gp]..a7)
 *   [fp - va_save - 4]            : saved ra
 *   [fp - va_save - 8]            : saved s0 (previous fp)
 *   [fp - ...]                    : saved callee-saved GP (s1..s11) & FP (fs0..fs11)
 *   [fp - ...]                    : local allocas & spill slots
 *   [sp + 0 .. sp + out_args - 1] : outgoing stack args (when !has_alloca_dyn)
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static void emit_add_off(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                         MPReg scratch, uint32_t loc) {
    pir_frame_emit_rv_add_off(out, 4u, -2048, 2047, dst, base, off, scratch, loc);
}

static void emit_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                            MPReg base, int64_t off, uint8_t width, bool is_signed,
                            MPReg addr_scratch, uint32_t loc) {
    bool is_fp = rv32_is_fp_preg(reg);
    MOpcode op = is_load ? (is_fp ? MI_RV32_FLD : MI_RV32_LD)
                         : (is_fp ? MI_RV32_FST : MI_RV32_ST);
    uint8_t mw = is_fp ? ((width == 8u) ? 8u : 4u)
                       : ((width == 1u || width == 2u) ? width : 4u);
    if (off >= -2048 && off <= 2047) {
        MInst m = minst_make_3(op, mw, loc,
                               is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                               mop_preg_use(base), mop_imm(off));
        m.is_signed = is_signed;
        PIR_VEC_PUSH(out, m);
        return;
    }
    MPReg addr = (is_load && !is_fp && reg != base) ? reg : addr_scratch;
    emit_add_off(out, addr, base, off, addr, loc);
    MInst m = minst_make_3(op, mw, loc,
                           is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                           mop_preg_use(addr), mop_imm(0));
    m.is_signed = is_signed;
    PIR_VEC_PUSH(out, m);
}

static void emit_sp_adj(MInstVec *out, int64_t delta, uint32_t loc) {
    if (delta == 0) return;
    emit_add_off(out, RV32_SP, RV32_SP, delta, RV32_SCRATCH_GP1, loc);
}

bool pir_rv32_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    /* Collect callee-saved GP (s1, s2..s11) and FP (fs0..fs11) registers used. */
    MPReg cs_gp[16];
    uint32_t n_cs_gp = 0u;
    if ((mf->used_callee_gp_mask & (1u << 9u)) != 0u) {
        cs_gp[n_cs_gp++] = RV32_S1;
    }
    for (uint32_t r = 18u; r <= 27u; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = RV32_GP(r);
        }
    }

    MPReg cs_fp[16];
    uint32_t n_cs_fp = 0u;
    for (uint32_t r = 8u; r <= 9u; ++r) {
        if ((mf->used_callee_fp_mask & (1u << r)) != 0u) {
            cs_fp[n_cs_fp++] = RV32_FP(r);
        }
    }
    for (uint32_t r = 18u; r <= 27u; ++r) {
        if ((mf->used_callee_fp_mask & (1u << r)) != 0u) {
            cs_fp[n_cs_fp++] = RV32_FP(r);
        }
    }

    uint64_t va_save_bytes = 0u;
    if (mf->is_variadic && mf->va_fixed_gp < 8u) {
        va_save_bytes = (uint64_t)(8u - mf->va_fixed_gp) * 4u;
    }

    /* Check if leaf function can skip frame setup entirely. */
    bool need_frame = mf->has_calls || mf->has_alloca_dyn || mf->is_variadic ||
                      mf->slots.len > 0u || n_cs_gp > 0u || n_cs_fp > 0u ||
                      mf->max_out_args_bytes > 0u;
    bool need_ra    = mf->has_calls;
    bool use_fp     = mf->has_alloca_dyn || mf->is_variadic;

    /* Assign negative offsets below caller sp; if !use_fp and total_frame > 2047, fall back to FP. */
    uint64_t cur_neg = 0u;
    uint64_t total_frame = 0u;
    int64_t ra_off = 0, s0_off = 0;
    int64_t cs_gp_off[16];
    int64_t cs_fp_off[16];
    uint64_t static_out = mf->has_alloca_dyn ? 0u : mf->max_out_args_bytes;

    for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
        cur_neg = va_save_bytes;
        ra_off = 0;
        s0_off = 0;
        if (need_frame) {
            if (need_ra) { cur_neg += 4u; ra_off = -(int64_t)cur_neg; }
            if (use_fp)  { cur_neg += 4u; s0_off = -(int64_t)cur_neg; }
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
        total_frame = need_frame ? pir_frame_align_up_u64(cur_neg + static_out, 16u) : 0u;
        if (!need_frame || use_fp || total_frame <= 2047u) break;
        use_fp = true;
    }
    mf->local_frame_size = total_frame;

    MPReg   frame_base = (need_frame && use_fp) ? RV32_S0 : RV32_SP;
    int64_t frame_bias = (need_frame && !use_fp) ? (int64_t)total_frame : 0;

    /* Rewrite every block: expand pseudo-ops, insert prologue in blk 0, epilogue before MI_RV32_RET. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u && need_frame) {
            emit_sp_adj(&out, -(int64_t)total_frame, 0u);
            if (use_fp) {
                if (total_frame <= 2047u) {
                    if (need_ra) {
                        emit_mem_at_off(&out, false, RV32_RA, RV32_SP, (int64_t)total_frame + ra_off,
                                        4u, false, RV32_SCRATCH_GP1, 0u);
                    }
                    emit_mem_at_off(&out, false, RV32_S0, RV32_SP, (int64_t)total_frame + s0_off,
                                    4u, false, RV32_SCRATCH_GP1, 0u);
                    emit_add_off(&out, RV32_S0, RV32_SP, (int64_t)total_frame, RV32_SCRATCH_GP1, 0u);
                } else {
                    emit_add_off(&out, RV32_SCRATCH_GP1, RV32_SP, (int64_t)total_frame, RV32_SCRATCH_GP0, 0u);
                    if (need_ra) {
                        emit_mem_at_off(&out, false, RV32_RA, RV32_SCRATCH_GP1, ra_off,
                                        4u, false, RV32_SCRATCH_GP0, 0u);
                    }
                    emit_mem_at_off(&out, false, RV32_S0, RV32_SCRATCH_GP1, s0_off,
                                    4u, false, RV32_SCRATCH_GP0, 0u);
                    PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, 0u,
                        mop_preg_def(RV32_S0), mop_preg_use(RV32_SCRATCH_GP1)));
                }
            } else if (need_ra) {
                emit_mem_at_off(&out, false, RV32_RA, RV32_SP, frame_bias + ra_off,
                                4u, false, RV32_SCRATCH_GP1, 0u);
            }

            if (mf->is_variadic && mf->va_fixed_gp < 8u) {
                uint32_t nva = 8u - mf->va_fixed_gp;
                for (uint32_t k = 0u; k < nva; ++k) {
                    int64_t voff = -(int64_t)((nva - k) * 4u);
                    emit_mem_at_off(&out, false, RV32_GP(10u + mf->va_fixed_gp + k),
                                    RV32_S0, voff, 4u, false, RV32_SCRATCH_GP1, 0u);
                }
            }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_mem_at_off(&out, false, cs_gp[i], frame_base, frame_bias + cs_gp_off[i],
                                4u, false, RV32_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                emit_mem_at_off(&out, false, cs_fp[i], frame_base, frame_bias + cs_fp_off[i],
                                8u, false, RV32_SCRATCH_GP1, 0u);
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
                PIR_VEC_PUSH(&out, minst_make_2(rv32_is_fp_preg(d) ? MI_RV32_FMV_RR : MI_RV32_MV, ins.width, loc,
                    mop_preg_def(d), mop_preg_use(s)));
                continue;
            }
            if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = frame_bias + mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                emit_add_off(&out, dst, frame_base, off, RV32_SCRATCH_GP1, loc);
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = frame_bias + mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                emit_mem_at_off(&out, true, dst, frame_base, off, ins.width, ins.is_signed,
                                RV32_SCRATCH_GP1, loc);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = frame_bias + mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                MPReg atmp = (src == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP2 : RV32_SCRATCH_GP1;
                emit_mem_at_off(&out, false, src, frame_base, off, ins.width, false, atmp, loc);
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = frame_bias + ins.ops[1].u.imm;
                emit_mem_at_off(&out, true, dst, frame_base, off, ins.width, false, RV32_SCRATCH_GP1, loc);
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm;
                MPReg atmp = (src == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP2 : RV32_SCRATCH_GP1;
                emit_mem_at_off(&out, false, src, RV32_SP, off, ins.width, false, atmp, loc);
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap_ptr = ins.ops[0].u.preg;
                MPReg atmp = (ap_ptr == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP2 : RV32_SCRATCH_GP1;
                int64_t va_off = (mf->va_fixed_gp < 8u)
                                 ? -(int64_t)((8u - mf->va_fixed_gp) * 4u)
                                 : (int64_t)mf->va_fixed_stack_bytes;
                emit_add_off(&out, atmp, RV32_S0, va_off, atmp, loc);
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
                        emit_mem_at_off(&out, true, cs_fp[i - 1u], frame_base, frame_bias + cs_fp_off[i - 1u],
                                        8u, false, RV32_SCRATCH_GP1, loc);
                    }
                    for (uint32_t i = n_cs_gp; i > 0u; --i) {
                        emit_mem_at_off(&out, true, cs_gp[i - 1u], frame_base, frame_bias + cs_gp_off[i - 1u],
                                        4u, false, RV32_SCRATCH_GP1, loc);
                    }
                    if (need_ra) {
                        emit_mem_at_off(&out, true, RV32_RA, frame_base, frame_bias + ra_off,
                                        4u, false, RV32_SCRATCH_GP1, loc);
                    }
                    if (use_fp) {
                        if (!mf->has_alloca_dyn) {
                            emit_mem_at_off(&out, true, RV32_S0, RV32_S0, s0_off,
                                            4u, false, RV32_SCRATCH_GP1, loc);
                            emit_sp_adj(&out, (int64_t)total_frame, loc);
                        } else {
                            /* Save caller_sp (fp) in t5, restore previous s0, then sp = t5. */
                            PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, loc,
                                mop_preg_def(RV32_SCRATCH_GP1), mop_preg_use(RV32_S0)));
                            emit_mem_at_off(&out, true, RV32_S0, RV32_SCRATCH_GP1, s0_off,
                                            4u, false, RV32_SCRATCH_GP0, loc);
                            PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, loc,
                                mop_preg_def(RV32_SP), mop_preg_use(RV32_SCRATCH_GP1)));
                        }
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
    return true;
}
