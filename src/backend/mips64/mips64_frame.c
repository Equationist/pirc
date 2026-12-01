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
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static void emit_add_off(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                         MPReg scratch, uint32_t loc) {
    pir_frame_emit_rv_add_off(out, 8u, -32768, 32767, dst, base, off, scratch, loc);
}

static void emit_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                            MPReg base, int64_t off, uint8_t width, bool is_signed,
                            MPReg addr_scratch, uint32_t loc) {
    bool is_fp = mips_is_fp_preg(reg);
    MOpcode op = is_fp ? (is_load ? MI_RV32_FLD : MI_RV32_FST)
                       : (is_load ? MI_RV32_LD  : MI_RV32_ST);
    uint8_t mw = is_fp ? ((width == 4u) ? 4u : 8u)
                       : ((width == 1u || width == 2u || width == 4u || width == 8u) ? width : 8u);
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

    bool use_fp  = mf->has_alloca_dyn || mf->is_variadic || has_reg_byval_home;
    bool save_ra = mf->has_calls;
    bool need_frame = mf->has_calls || use_fp || mf->slots.len > 0u ||
                      n_cs_gp > 0u || n_cs_fp > 0u || mf->max_out_args_bytes > 0u;

    uint64_t cur_neg = va_save_bytes;
    int64_t ra_off = 0, fp_off = 0;
    int64_t cs_gp_off[8];
    int64_t cs_fp_off[8];

    if (need_frame) {
        if (save_ra) { cur_neg += 8u; ra_off = -(int64_t)cur_neg; }
        if (use_fp)  { cur_neg += 8u; fp_off = -(int64_t)cur_neg; }
        for (uint32_t i = 0u; i < n_cs_gp; ++i) {
            cur_neg += 8u;
            cs_gp_off[i] = -(int64_t)cur_neg;
        }
        for (uint32_t i = 0u; i < n_cs_fp; ++i) {
            cur_neg += 8u;
            cs_fp_off[i] = -(int64_t)cur_neg;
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
                    emit_mem_at_off(&out, false, MIPS_RA, MIPS_SCRATCH_GP1, ra_off, 8u, false, MIPS_SCRATCH_GP0, 0u);
                }
                emit_mem_at_off(&out, false, MIPS_FP_REG, MIPS_SCRATCH_GP1, fp_off, 8u, false, MIPS_SCRATCH_GP0, 0u);
                PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 8u, 0u,
                    mop_preg_def(MIPS_FP_REG), mop_preg_use(MIPS_SCRATCH_GP1)));

                if (min_home_reg < 8u) {
                    for (uint32_t k = min_home_reg; k < 8u; ++k) {
                        int64_t hoff = -(int64_t)((8u - k) * 8u);
                        emit_mem_at_off(&out, false, MIPS_GP(4u + k),
                                        MIPS_FP_REG, hoff, 8u, false, MIPS_SCRATCH_GP1, 0u);
                    }
                }
            } else if (save_ra) {
                emit_mem_at_off(&out, false, MIPS_RA, MIPS_SP, ra_off, 8u, false, MIPS_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_mem_at_off(&out, false, cs_gp[i], base_reg, cs_gp_off[i], 8u, false, MIPS_SCRATCH_GP1, 0u);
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
                /* Note: regalloc spills use width=8 (ld); direct alloca i32 loads carry ins.is_signed! */
                emit_mem_at_off(&out, true, dst, base_reg, off, ins.width, ins.is_signed, MIPS_SCRATCH_GP1, loc);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                MPReg atmp = (src == MIPS_SCRATCH_GP1) ? MIPS_SCRATCH_GP2 : MIPS_SCRATCH_GP1;
                emit_mem_at_off(&out, false, src, base_reg, off, ins.width, false, atmp, loc);
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm + (use_fp ? 0 : (int64_t)total_frame);
                emit_mem_at_off(&out, true, dst, base_reg, off, ins.width, (ins.width == 4u), MIPS_SCRATCH_GP1, loc);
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
                MPReg atmp = (src == MIPS_SCRATCH_GP1) ? MIPS_SCRATCH_GP2 : MIPS_SCRATCH_GP1;
                emit_mem_at_off(&out, false, src, MIPS_SP, off, ins.width, false, atmp, loc);
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap_ptr = ins.ops[0].u.preg;
                MPReg atmp = (ap_ptr == MIPS_SCRATCH_GP1) ? MIPS_SCRATCH_GP2 : MIPS_SCRATCH_GP1;
                int64_t va_off = (mf->va_fixed_gp < 8u)
                                 ? -(int64_t)((8u - mf->va_fixed_gp) * 8u)
                                 : (int64_t)mf->va_fixed_stack_bytes;
                emit_add_off(&out, atmp, MIPS_FP_REG, va_off, atmp, loc);
                PIR_VEC_PUSH(&out, minst_make_3(MI_RV32_ST, 8u, loc,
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
                                        8u, false, MIPS_SCRATCH_GP1, loc);
                    }
                    if (save_ra) {
                        emit_mem_at_off(&out, true, MIPS_RA, base_reg, ra_off, 8u, false, MIPS_SCRATCH_GP1, loc);
                    }
                    if (use_fp) {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 8u, loc,
                            mop_preg_def(MIPS_SCRATCH_GP1), mop_preg_use(MIPS_FP_REG)));
                        emit_mem_at_off(&out, true, MIPS_FP_REG, MIPS_SCRATCH_GP1, fp_off, 8u, false, MIPS_SCRATCH_GP0, loc);
                        PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 8u, loc,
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
    return true;
}
