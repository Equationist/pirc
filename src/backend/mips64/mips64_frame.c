/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * MIPS 64-bit (MIPS64r2 N64) Frame Layout & Prologue/Epilogue Lowering.
 *
 * Frame layout ($fp = $30 = incoming caller $sp, $sp always 16-byte aligned):
 *   [$fp + 0, $fp + ...]            : incoming overflow stack arguments
 *   [$fp - va_save_bytes .. $fp - 8]: vararg / inline-byval GP save area
 *                                     ($a[va_fixed_gp]..$a7, 8B each, contiguous with [$fp+0]!)
 *   [$fp - va_save - 8]             : saved $ra (8B)
 *   [$fp - va_save - 16]            : saved $fp (8B)
 *   [$fp - ...]                     : saved callee-saved GP ($s0..$s7, 8B) & FP ($f24..$f31, 8B)
 *   [$fp - ...]                     : local allocas & spill slots
 *   [$sp + 0 .. $sp + out_args - 1] : outgoing stack args (when !has_alloca_dyn)
 */

#include "backend/backend.h"

#include <stdlib.h>
#include <string.h>

static uint64_t align_up_u64(uint64_t v, uint64_t al) {
    return (v + al - 1u) & ~(al - 1u);
}

static bool fits_simm16(int64_t v) {
    return v >= -32768 && v <= 32767;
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
    if (fits_simm16(off)) {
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
    bool is_fp = mips_is_fp_preg(reg);
    MOpcode op = is_load ? (is_fp ? MI_RV32_FLD : MI_RV32_LD)
                         : (is_fp ? MI_RV32_FST : MI_RV32_ST);
    uint8_t mw = is_fp ? ((width == 4u) ? 4u : 8u) : 8u;
    if (fits_simm16(off)) {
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
    emit_add_off(out, MIPS_SP, MIPS_SP, delta, MIPS_SCRATCH_GP1, loc);
}

bool pir_mips64_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    MPReg cs_gp[8];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = 16u; r <= 23u; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = MIPS_GP(r);
        }
    }

    MPReg cs_fp[8];
    uint32_t n_cs_fp = 0u;
    for (uint32_t r = 24u; r <= 31u; ++r) {
        if ((mf->used_callee_fp_mask & (1u << r)) != 0u) {
            cs_fp[n_cs_fp++] = MIPS_FP(r);
        }
    }

    /* Detect if any block uses MI_INARG_ADDR with negative offset (inline byval split across $aK..$a7 + stack). */
    bool has_reg_byval_home = false;
    uint32_t min_home_reg = 8u;
    if (mf->is_variadic && mf->va_fixed_gp < 8u) {
        min_home_reg = mf->va_fixed_gp;
    }
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_INARG_ADDR && ins->ops[1].u.imm < 0) {
                has_reg_byval_home = true;
                uint32_t k = (uint32_t)(8 + (ins->ops[1].u.imm / 8));
                if (k < min_home_reg) min_home_reg = k;
            }
        }
    }

    uint64_t va_save_bytes = (min_home_reg < 8u) ? (uint64_t)(8u - min_home_reg) * 8u : 0u;

    bool need_frame = mf->has_calls || mf->has_alloca_dyn || mf->is_variadic ||
                      has_reg_byval_home || mf->slots.len > 0u ||
                      n_cs_gp > 0u || n_cs_fp > 0u || mf->max_out_args_bytes > 0u;

    uint64_t cur_neg = va_save_bytes;
    int64_t ra_off = 0, fp_off = 0;
    int64_t cs_gp_off[8];
    int64_t cs_fp_off[8];

    if (need_frame) {
        cur_neg += 8u; ra_off = -(int64_t)cur_neg;
        cur_neg += 8u; fp_off = -(int64_t)cur_neg;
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
            emit_add_off(&out, MIPS_SCRATCH_GP1, MIPS_SP, (int64_t)total_frame, MIPS_SCRATCH_GP0, 0u);
            emit_mem_at_off(&out, false, MIPS_RA, MIPS_SCRATCH_GP1, ra_off, 8u, MIPS_SCRATCH_GP0, 0u);
            emit_mem_at_off(&out, false, MIPS_FP_REG, MIPS_SCRATCH_GP1, fp_off, 8u, MIPS_SCRATCH_GP0, 0u);
            MInst mfp = minst_make(MI_RV32_MV, 8u, 0u);
            mfp.op_count = 2u; mfp.ops[0] = mop_preg_def(MIPS_FP_REG); mfp.ops[1] = mop_preg_use(MIPS_SCRATCH_GP1);
            PIR_VEC_PUSH(&out, mfp);

            if (min_home_reg < 8u) {
                for (uint32_t k = min_home_reg; k < 8u; ++k) {
                    int64_t hoff = -(int64_t)((8u - k) * 8u);
                    emit_mem_at_off(&out, false, MIPS_GP(4u + k),
                                    MIPS_FP_REG, hoff, 8u, MIPS_SCRATCH_GP1, 0u);
                }
            }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_mem_at_off(&out, false, cs_gp[i], MIPS_FP_REG, cs_gp_off[i], 8u, MIPS_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                emit_mem_at_off(&out, false, cs_fp[i], MIPS_FP_REG, cs_fp_off[i], 8u, MIPS_SCRATCH_GP1, 0u);
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg;
                MPReg s = ins.ops[1].u.preg;
                if (d == s) continue;
                MInst mv = minst_make(mips_is_fp_preg(d) ? MI_RV32_FMV_RR : MI_RV32_MV, ins.width, loc);
                mv.op_count = 2u; mv.ops[0] = mop_preg_def(d); mv.ops[1] = mop_preg_use(s);
                PIR_VEC_PUSH(&out, mv);
                continue;
            }
            if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + ins.ops[2].u.imm;
                emit_add_off(&out, dst, MIPS_FP_REG, off, MIPS_SCRATCH_GP1, loc);
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                emit_mem_at_off(&out, true, dst, MIPS_FP_REG, off, ins.width, MIPS_SCRATCH_GP1, loc);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                MPReg atmp = (src == MIPS_SCRATCH_GP1) ? MIPS_SCRATCH_GP2 : MIPS_SCRATCH_GP1;
                emit_mem_at_off(&out, false, src, MIPS_FP_REG, off, ins.width, atmp, loc);
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm;
                MPReg base = need_frame ? MIPS_FP_REG : MIPS_SP;
                emit_mem_at_off(&out, true, dst, base, off, ins.width, MIPS_SCRATCH_GP1, loc);
                continue;
            }
            if (ins.op == MI_INARG_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm;
                MPReg base = need_frame ? MIPS_FP_REG : MIPS_SP;
                emit_add_off(&out, dst, base, off, MIPS_SCRATCH_GP1, loc);
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm;
                MPReg atmp = (src == MIPS_SCRATCH_GP1) ? MIPS_SCRATCH_GP2 : MIPS_SCRATCH_GP1;
                emit_mem_at_off(&out, false, src, MIPS_SP, off, ins.width, atmp, loc);
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap_ptr = ins.ops[0].u.preg;
                MPReg atmp = (ap_ptr == MIPS_SCRATCH_GP1) ? MIPS_SCRATCH_GP2 : MIPS_SCRATCH_GP1;
                int64_t va_off = (mf->va_fixed_gp < 8u)
                                 ? -(int64_t)((8u - mf->va_fixed_gp) * 8u)
                                 : (int64_t)mf->va_fixed_stack_bytes;
                emit_add_off(&out, atmp, MIPS_FP_REG, va_off, atmp, loc);
                MInst st = minst_make(MI_RV32_ST, 8u, loc);
                st.op_count = 3u;
                st.ops[0] = mop_preg_use(atmp);
                st.ops[1] = mop_preg_use(ap_ptr);
                st.ops[2] = mop_imm(0);
                PIR_VEC_PUSH(&out, st);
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
                        emit_mem_at_off(&out, true, cs_fp[i - 1u], MIPS_FP_REG, cs_fp_off[i - 1u],
                                        8u, MIPS_SCRATCH_GP1, loc);
                    }
                    for (uint32_t i = n_cs_gp; i > 0u; --i) {
                        emit_mem_at_off(&out, true, cs_gp[i - 1u], MIPS_FP_REG, cs_gp_off[i - 1u],
                                        8u, MIPS_SCRATCH_GP1, loc);
                    }
                    emit_mem_at_off(&out, true, MIPS_RA, MIPS_FP_REG, ra_off, 8u, MIPS_SCRATCH_GP1, loc);
                    MInst sv = minst_make(MI_RV32_MV, 8u, loc);
                    sv.op_count = 2u; sv.ops[0] = mop_preg_def(MIPS_SCRATCH_GP1); sv.ops[1] = mop_preg_use(MIPS_FP_REG);
                    PIR_VEC_PUSH(&out, sv);
                    emit_mem_at_off(&out, true, MIPS_FP_REG, MIPS_SCRATCH_GP1, fp_off, 8u, MIPS_SCRATCH_GP0, loc);
                    MInst rsp = minst_make(MI_RV32_MV, 8u, loc);
                    rsp.op_count = 2u; rsp.ops[0] = mop_preg_def(MIPS_SP); rsp.ops[1] = mop_preg_use(MIPS_SCRATCH_GP1);
                    PIR_VEC_PUSH(&out, rsp);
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
