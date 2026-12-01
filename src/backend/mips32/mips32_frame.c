/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * MIPS 32-bit (MIPS32r2 O32) Frame Layout & Prologue/Epilogue Lowering.
 *
 * Frame layout ($fp = $30 = incoming caller $sp, $sp always 16-byte aligned):
 *   [$fp + 16, $fp + ...]         : incoming overflow stack arguments
 *   [$fp + 0 .. $fp + 12]         : caller's mandatory 16-byte $a0..$a3 home area
 *                                   (used directly by variadic & inline-byval callees!)
 *   [$fp - 4]                     : saved $ra
 *   [$fp - 8]                     : saved $fp (previous frame pointer)
 *   [$fp - ...]                   : saved callee-saved GP ($s0..$s7) & FP ($f20..$f30 even)
 *   [$fp - ...]                   : local allocas & spill slots
 *   [$sp + 0 .. $sp + out_args-1] : outgoing arg home (16B) + overflow args (when !has_alloca_dyn)
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static void emit_add_off(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                         MPReg scratch, uint32_t loc) {
    pir_frame_emit_rv_add_off(out, 4u, -32768, 32767, dst, base, off, scratch, loc);
}

static void emit_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                            MPReg base, int64_t off, uint8_t width, bool is_signed,
                            MPReg addr_scratch, uint32_t loc) {
    bool is_fp = mips_is_fp_preg(reg);
    MOpcode op = is_fp ? (is_load ? MI_RV32_FLD : MI_RV32_FST)
                       : (is_load ? MI_RV32_LD  : MI_RV32_ST);
    uint8_t mw = is_fp ? ((width == 4u) ? 4u : 8u)
                       : ((width == 1u || width == 2u || width == 4u) ? width : 4u);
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

bool pir_mips32_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    /* Collect callee-saved GP ($s0..$s7 = $16..$23) and FP ($f20..$f30 even) used. */
    MPReg cs_gp[8];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = 16u; r <= 23u; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = MIPS_GP(r);
        }
    }

    MPReg cs_fp[8];
    uint32_t n_cs_fp = 0u;
    for (uint32_t r = 20u; r <= 30u; r += 2u) {
        if ((mf->used_callee_fp_mask & (1u << r)) != 0u) {
            cs_fp[n_cs_fp++] = MIPS_FP(r);
        }
    }

    bool use_fp  = mf->has_alloca_dyn || mf->is_variadic;
    bool save_ra = mf->has_calls;
    bool need_frame = mf->has_calls || use_fp || mf->slots.len > 0u ||
                      n_cs_gp > 0u || n_cs_fp > 0u || mf->max_out_args_bytes > 0u;

    uint64_t cur_neg = 0u;
    int64_t ra_off = 0, fp_off = 0;
    int64_t cs_gp_off[8];
    int64_t cs_fp_off[8];

    if (need_frame) {
        if (save_ra) { cur_neg += 4u; ra_off = -(int64_t)cur_neg; }
        if (use_fp)  { cur_neg += 4u; fp_off = -(int64_t)cur_neg; }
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
                    emit_mem_at_off(&out, false, MIPS_RA, MIPS_SCRATCH_GP1, ra_off, 4u, false, MIPS_SCRATCH_GP0, 0u);
                }
                emit_mem_at_off(&out, false, MIPS_FP_REG, MIPS_SCRATCH_GP1, fp_off, 4u, false, MIPS_SCRATCH_GP0, 0u);
                PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, 0u,
                    mop_preg_def(MIPS_FP_REG), mop_preg_use(MIPS_SCRATCH_GP1)));

                if (mf->is_variadic && mf->va_fixed_gp < 4u) {
                    for (uint32_t k = mf->va_fixed_gp; k < 4u; ++k) {
                        emit_mem_at_off(&out, false, MIPS_GP(4u + k),
                                        MIPS_FP_REG, (int64_t)(k * 4u), 4u, false, MIPS_SCRATCH_GP1, 0u);
                    }
                }
            } else if (save_ra) {
                emit_mem_at_off(&out, false, MIPS_RA, MIPS_SP, ra_off, 4u, false, MIPS_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_mem_at_off(&out, false, cs_gp[i], base_reg, cs_gp_off[i], 4u, false, MIPS_SCRATCH_GP1, 0u);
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
                emit_mem_at_off(&out, true, dst, base_reg, off, ins.width, false, MIPS_SCRATCH_GP1, loc);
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
                int64_t va_off = (mf->va_fixed_gp < 4u)
                                 ? (int64_t)(mf->va_fixed_gp * 4u)
                                 : (int64_t)mf->va_fixed_stack_bytes;
                emit_add_off(&out, atmp, MIPS_FP_REG, va_off, atmp, loc);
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
                        emit_mem_at_off(&out, true, cs_fp[i - 1u], base_reg, cs_fp_off[i - 1u],
                                        8u, false, MIPS_SCRATCH_GP1, loc);
                    }
                    for (uint32_t i = n_cs_gp; i > 0u; --i) {
                        emit_mem_at_off(&out, true, cs_gp[i - 1u], base_reg, cs_gp_off[i - 1u],
                                        4u, false, MIPS_SCRATCH_GP1, loc);
                    }
                    if (save_ra) {
                        emit_mem_at_off(&out, true, MIPS_RA, base_reg, ra_off, 4u, false, MIPS_SCRATCH_GP1, loc);
                    }
                    if (use_fp) {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, loc,
                            mop_preg_def(MIPS_SCRATCH_GP1), mop_preg_use(MIPS_FP_REG)));
                        emit_mem_at_off(&out, true, MIPS_FP_REG, MIPS_SCRATCH_GP1, fp_off, 4u, false, MIPS_SCRATCH_GP0, loc);
                        PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, loc,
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
