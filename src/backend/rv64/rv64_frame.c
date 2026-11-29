/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * RISC-V 64-bit (RV64IMAFD / LP64D) Frame Layout & Prologue/Epilogue Lowering.
 *
 * Frame layout (fp = s0 = incoming caller sp, sp always 16-byte aligned):
 *   [fp + 0, fp + ...]            : incoming stack arguments
 *   [fp - va_save_bytes .. fp - 8]: vararg GP save area (a[va_fixed_gp]..a7, 8B each)
 *   [fp - va_save - 8]            : saved ra (8B)
 *   [fp - va_save - 16]           : saved s0 / fp (8B)
 *   [fp - ...]                    : saved callee-saved GP (s1..s11, 8B) & FP (fs0..fs11, 8B)
 *   [fp - ...]                    : local allocas & spill slots
 *   [sp + 0 .. sp + out_args - 1] : outgoing stack args (when !has_alloca_dyn)
 */

#include "backend/backend.h"

#include <stdlib.h>
#include <string.h>

#define RV32_FP_REG RV32_GP(8u)

static uint64_t align_up_u64(uint64_t v, uint64_t al) {
    return (v + al - 1u) & ~(al - 1u);
}

static bool fits_simm12(int64_t v) {
    return v >= -2048 && v <= 2047;
}

static void emit_add_off(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                         MPReg scratch, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            MInst mv = minst_make(MI_RV32_MV, 8u, loc);
            mv.op_count = 2u; mv.ops[0] = mop_preg_def(dst); mv.ops[1] = mop_preg_use(base);
            PIR_VEC_PUSH(out, mv);
        }
        return;
    }
    if (fits_simm12(off)) {
        MInst ai = minst_make(MI_RV32_ADDI, 8u, loc);
        ai.op_count = 3u; ai.ops[0] = mop_preg_def(dst); ai.ops[1] = mop_preg_use(base);
        ai.ops[2] = mop_imm(off);
        PIR_VEC_PUSH(out, ai);
        return;
    }
    MInst li = minst_make(MI_RV32_LI, 8u, loc);
    li.op_count = 2u; li.ops[0] = mop_preg_def(scratch); li.ops[1] = mop_imm(off);
    PIR_VEC_PUSH(out, li);
    MInst ad = minst_make(MI_RV32_ADD, 8u, loc);
    ad.op_count = 3u; ad.ops[0] = mop_preg_def(dst); ad.ops[1] = mop_preg_use(base);
    ad.ops[2] = mop_preg_use(scratch);
    PIR_VEC_PUSH(out, ad);
}

static void emit_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                            MPReg base, int64_t off, uint8_t width,
                            MPReg addr_scratch, uint32_t loc) {
    bool is_fp = rv32_is_fp_preg(reg);
    MOpcode op = is_load ? (is_fp ? MI_RV32_FLD : MI_RV32_LD)
                         : (is_fp ? MI_RV32_FST : MI_RV32_ST);
    uint8_t mw = is_fp ? ((width == 4u) ? 4u : 8u) : 8u;
    if (fits_simm12(off)) {
        MInst m = minst_make(op, mw, loc);
        m.is_signed = true;
        m.op_count  = 3u;
        m.ops[0] = is_load ? mop_preg_def(reg) : mop_preg_use(reg);
        m.ops[1] = mop_preg_use(base);
        m.ops[2] = mop_imm(off);
        PIR_VEC_PUSH(out, m);
        return;
    }
    MPReg addr = (is_load && !is_fp && reg != base) ? reg : addr_scratch;
    emit_add_off(out, addr, base, off, addr, loc);
    MInst m = minst_make(op, mw, loc);
    m.is_signed = true;
    m.op_count  = 3u;
    m.ops[0] = is_load ? mop_preg_def(reg) : mop_preg_use(reg);
    m.ops[1] = mop_preg_use(addr);
    m.ops[2] = mop_imm(0);
    PIR_VEC_PUSH(out, m);
}

static void emit_sp_adj(MInstVec *out, int64_t delta, uint32_t loc) {
    if (delta == 0) return;
    emit_add_off(out, RV32_SP, RV32_SP, delta, RV32_SCRATCH_GP1, loc);
}

bool pir_rv64_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    MPReg cs_gp[16];
    uint32_t n_cs_gp = 0u;
    if ((mf->used_callee_gp_mask & (1u << 9u)) != 0u) cs_gp[n_cs_gp++] = RV32_S1;
    for (uint32_t r = 18u; r <= 27u; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) cs_gp[n_cs_gp++] = RV32_GP(r);
    }

    MPReg cs_fp[16];
    uint32_t n_cs_fp = 0u;
    for (uint32_t r = 8u; r <= 9u; ++r) {
        if ((mf->used_callee_fp_mask & (1u << r)) != 0u) cs_fp[n_cs_fp++] = RV32_FP(r);
    }
    for (uint32_t r = 18u; r <= 27u; ++r) {
        if ((mf->used_callee_fp_mask & (1u << r)) != 0u) cs_fp[n_cs_fp++] = RV32_FP(r);
    }

    uint64_t va_save_bytes = 0u;
    if (mf->is_variadic && mf->va_fixed_gp < 8u) {
        va_save_bytes = (uint64_t)(8u - mf->va_fixed_gp) * 8u;
    }

    bool need_frame = mf->has_calls || mf->has_alloca_dyn || mf->is_variadic ||
                      mf->slots.len > 0u || n_cs_gp > 0u || n_cs_fp > 0u ||
                      mf->max_out_args_bytes > 0u;

    uint64_t cur_neg = va_save_bytes;
    int64_t ra_off = 0, s0_off = 0;
    int64_t cs_gp_off[16];
    int64_t cs_fp_off[16];

    if (need_frame) {
        cur_neg += 8u; ra_off = -(int64_t)cur_neg;
        cur_neg += 8u; s0_off = -(int64_t)cur_neg;
        for (uint32_t i = 0u; i < n_cs_gp; ++i) {
            cur_neg += 8u;
            cs_gp_off[i] = -(int64_t)cur_neg;
        }
        for (uint32_t i = 0u; i < n_cs_fp; ++i) {
            cur_neg += 8u;
            cs_fp_off[i] = -(int64_t)cur_neg;
        }
        for (uint32_t s = 0u; s < mf->slots.len; ++s) {
            uint64_t al = mf->slots.data[s].align > 0u ? mf->slots.data[s].align : 1u;
            if (al > 16u) al = 16u;
            cur_neg = align_up_u64(cur_neg + mf->slots.data[s].size, al);
            mf->slots.data[s].fp_offset = -(int64_t)cur_neg;
        }
    }

    uint64_t static_out = mf->has_alloca_dyn ? 0u : mf->max_out_args_bytes;
    uint64_t total_frame = need_frame ? align_up_u64(cur_neg + static_out, 16u) : 0u;
    mf->local_frame_size = total_frame;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u && need_frame) {
            emit_sp_adj(&out, -(int64_t)total_frame, 0u);
            emit_mem_at_off(&out, false, RV32_RA, RV32_SP, (int64_t)total_frame + ra_off, 8u, RV32_SCRATCH_GP1, 0u);
            emit_mem_at_off(&out, false, RV32_FP_REG, RV32_SP, (int64_t)total_frame + s0_off, 8u, RV32_SCRATCH_GP1, 0u);
            emit_add_off(&out, RV32_FP_REG, RV32_SP, (int64_t)total_frame, RV32_SCRATCH_GP1, 0u);
            if (mf->is_variadic && mf->va_fixed_gp < 8u) {
                for (uint32_t r = mf->va_fixed_gp; r < 8u; ++r) {
                    int64_t off = -(int64_t)((8u - r) * 8u);
                    emit_mem_at_off(&out, false, RV32_GP(10u + r), RV32_FP_REG, off, 8u, RV32_SCRATCH_GP1, 0u);
                }
            }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_mem_at_off(&out, false, cs_gp[i], RV32_FP_REG, cs_gp_off[i], 8u, RV32_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                emit_mem_at_off(&out, false, cs_fp[i], RV32_FP_REG, cs_fp_off[i], 8u, RV32_SCRATCH_GP1, 0u);
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg, s = ins.ops[1].u.preg;
                if (d != s) {
                    if (rv32_is_fp_preg(d)) {
                        MInst mv = minst_make(MI_RV32_FMV_RR, ins.width == 4u ? 4u : 8u, loc);
                        mv.op_count = 2u; mv.ops[0] = mop_preg_def(d); mv.ops[1] = mop_preg_use(s);
                        PIR_VEC_PUSH(&out, mv);
                    } else {
                        MInst mv = minst_make(MI_RV32_MV, 8u, loc);
                        mv.op_count = 2u; mv.ops[0] = mop_preg_def(d); mv.ops[1] = mop_preg_use(s);
                        PIR_VEC_PUSH(&out, mv);
                    }
                }
            } else if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                emit_mem_at_off(&out, true, dst, RV32_FP_REG, off, ins.width, RV32_SCRATCH_GP1, loc);
            } else if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                MPReg sc = (src == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP2 : RV32_SCRATCH_GP1;
                emit_mem_at_off(&out, false, src, RV32_FP_REG, off, ins.width, sc, loc);
            } else if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + ins.ops[2].u.imm;
                emit_add_off(&out, dst, RV32_FP_REG, off, RV32_SCRATCH_GP1, loc);
            } else if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                MPReg base = need_frame ? RV32_FP_REG : RV32_SP;
                emit_mem_at_off(&out, true, dst, base, ins.ops[1].u.imm, ins.width, RV32_SCRATCH_GP1, loc);
            } else if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                MPReg sc = (src == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP2 : RV32_SCRATCH_GP1;
                emit_mem_at_off(&out, false, src, RV32_SP, ins.ops[1].u.imm, ins.width, sc, loc);
            } else if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn) emit_sp_adj(&out, -ins.ops[0].u.imm, loc);
            } else if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) emit_sp_adj(&out, ins.ops[0].u.imm, loc);
            } else if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                int64_t va_off = (mf->va_fixed_gp < 8u)
                                 ? -(int64_t)((8u - mf->va_fixed_gp) * 8u)
                                 : (int64_t)mf->va_fixed_stack_bytes;
                MPReg tmp = (ap == RV32_SCRATCH_GP0) ? RV32_SCRATCH_GP1 : RV32_SCRATCH_GP0;
                emit_add_off(&out, tmp, RV32_FP_REG, va_off, tmp, loc);
                emit_mem_at_off(&out, false, tmp, ap, 0, 8u, RV32_SCRATCH_GP2, loc);
            } else if (ins.op == MI_RV32_RET) {
                if (need_frame) {
                    for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                        emit_mem_at_off(&out, true, cs_fp[i], RV32_FP_REG, cs_fp_off[i], 8u, RV32_SCRATCH_GP1, loc);
                    }
                    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                        emit_mem_at_off(&out, true, cs_gp[i], RV32_FP_REG, cs_gp_off[i], 8u, RV32_SCRATCH_GP1, loc);
                    }
                    emit_mem_at_off(&out, true, RV32_RA, RV32_FP_REG, ra_off, 8u, RV32_SCRATCH_GP1, loc);
                    /* Load saved s0 BEFORE raising sp (RISC-V psABI forbids reading below sp). */
                    MInst mv_t = minst_make(MI_RV32_MV, 8u, loc);
                    mv_t.op_count = 2u; mv_t.ops[0] = mop_preg_def(RV32_SCRATCH_GP0); mv_t.ops[1] = mop_preg_use(RV32_FP_REG);
                    PIR_VEC_PUSH(&out, mv_t);
                    emit_mem_at_off(&out, true, RV32_FP_REG, RV32_SCRATCH_GP0, s0_off, 8u, RV32_SCRATCH_GP1, loc);
                    MInst sp_r = minst_make(MI_RV32_MV, 8u, loc);
                    sp_r.op_count = 2u; sp_r.ops[0] = mop_preg_def(RV32_SP); sp_r.ops[1] = mop_preg_use(RV32_SCRATCH_GP0);
                    PIR_VEC_PUSH(&out, sp_r);
                }
                PIR_VEC_PUSH(&out, ins);
            } else {
                PIR_VEC_PUSH(&out, ins);
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }

    return true;
}
