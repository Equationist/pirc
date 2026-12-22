/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * PowerPC 64-bit Little-Endian (ELFv2 / POWER8) Frame Layout & Prologue/Epilogue Lowering.
 *
 * ELFv2 64-bit stack frame layout (fp = r31 = incoming caller sp, sp = r1 always 16B-aligned):
 *   [fp + 32 + off]               : incoming parameter save area (r3..r10 home + overflow stack args)
 *   [fp + 24]                     : caller's TOC save word
 *   [fp + 16]                     : saved LR (stored in caller's LR save doubleword!)
 *   [fp + 8]                      : caller's CR save word
 *   [fp + 0]                      : caller's backchain pointer
 *   [fp - 8]                      : saved r31 (previous fp)
 *   [fp - ...]                    : saved callee-saved GP (r14..r30, 8B) & FP (f14..f31, 8B)
 *   [fp - ...]                    : local allocas & spill slots
 *   [sp + 32 .. sp + 31 + out_sz] : outgoing parameter save area (>=64B if any calls)
 *   [sp + 24]                     : our TOC save slot (for indirect calls)
 *   [sp + 16]                     : callee's LR save slot
 *   [sp + 8]                      : callee's CR save slot
 *   [sp + 0]                      : backchain pointer (= fp)
 *
 * Variadic functions (is_variadic):
 *   Prologue stores incoming r3..r10 into caller's parameter save area [fp+32 .. fp+88]
 *   (and MI_VA_START initializes *ap = fp + 32 + va_fixed_stack_bytes, where va_fixed_stack_bytes
 *   is 8 * fixed_slots). Caller always reserves at least 64B parameter save area when calling!
 */

#include "backend/backend.h"
#include "backend/asm_common.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static bool fits_simm16(int64_t v) {
    return v >= -32768 && v <= 32767;
}

static bool fits_ds_imm(int64_t v, uint8_t width, bool is_signed) {
    if (!fits_simm16(v)) return false;
    /* ld, std, lwa are DS-form instructions requiring 4-byte aligned displacement! */
    if (width == 8u || (width == 4u && is_signed)) {
        return (v & 3) == 0;
    }
    return true;
}

static void emit_add_off(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                         MPReg scratch, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            PIR_VEC_PUSH(out, minst_make_2(MI_PPC_MR, 8u, loc, mop_preg_def(dst), mop_preg_use(base)));
        }
        return;
    }
    if (fits_simm16(off)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_PPC_ADDI, 8u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
        return;
    }
    PIR_VEC_PUSH(out, minst_make_2(MI_PPC_LI, 8u, loc, mop_preg_def(scratch), mop_imm(off)));
    PIR_VEC_PUSH(out, minst_make_3(MI_PPC_ADD, 8u, loc,
        mop_preg_def(dst), mop_preg_use(base), mop_preg_use(scratch)));
}

static void emit_vec_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                                MPReg base, int64_t off, MPReg addr_scratch, uint32_t loc) {
    MPReg breg = base;
    if (off != 0) {
        emit_add_off(out, addr_scratch, base, off, addr_scratch, loc);
        breg = addr_scratch;
    }
    MInst m = minst_make_3(is_load ? MI_VEC_LD : MI_VEC_ST, 16u, loc,
        is_load ? mop_preg_def(reg) : mop_preg_use(reg), mop_preg_use(breg), mop_imm(0));
    m.arr = MARR_16B;
    PIR_VEC_PUSH(out, m);
}

static void emit_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                            MPReg base, int64_t off, uint8_t width, bool is_signed,
                            MPReg addr_scratch, uint32_t loc) {
    bool is_fp = ppc_is_fp_preg(reg);
    if (is_fp && width == 16u) {
        emit_vec_mem_at_off(out, is_load, reg, base, off, addr_scratch, loc);
        return;
    }
    MOpcode op = is_load ? (is_fp ? MI_PPC_FLD : MI_PPC_LD)
                         : (is_fp ? MI_PPC_FST : MI_PPC_ST);
    bool imm_ok = is_fp ? fits_simm16(off) : fits_ds_imm(off, width, is_signed);
    if (imm_ok) {
        MInst m = minst_make_3(op, width, loc,
            is_load ? mop_preg_def(reg) : mop_preg_use(reg), mop_preg_use(base), mop_imm(off));
        m.is_signed = is_signed;
        PIR_VEC_PUSH(out, m);
        return;
    }
    emit_add_off(out, addr_scratch, base, off, addr_scratch, loc);
    MInst m = minst_make_3(op, width, loc,
        is_load ? mop_preg_def(reg) : mop_preg_use(reg), mop_preg_use(addr_scratch), mop_imm(0));
    m.is_signed = is_signed;
    PIR_VEC_PUSH(out, m);
}

static bool ppc64_post_ra_is_pure(const MInst *ins) {
    /* Exclude MI_PPC_ANDI (andi. sets CR0), loads/stores, branches, calls, and SP/LR/CR ops. */
    switch ((unsigned)ins->op) {
        case MI_PPC_LI:
        case MI_PPC_MR:
        case MI_PPC_SYM_ADDR:
        case MI_PPC_TLS_ADDR:
        case MI_PPC_ADD:
        case MI_PPC_ADDI:
        case MI_PPC_SUB:
        case MI_PPC_NEG:
        case MI_PPC_MULLW:
        case MI_PPC_MULLI:
        case MI_PPC_MULHW:
        case MI_PPC_MULHWU:
        case MI_PPC_DIVW:
        case MI_PPC_DIVWU:
        case MI_PPC_AND:
        case MI_PPC_OR:
        case MI_PPC_ORI:
        case MI_PPC_XOR:
        case MI_PPC_XORI:
        case MI_PPC_NOR:
        case MI_PPC_SLW:
        case MI_PPC_SLWI:
        case MI_PPC_SRW:
        case MI_PPC_SRWI:
        case MI_PPC_SRAW:
        case MI_PPC_SRAWI:
        case MI_PPC_EXTSB:
        case MI_PPC_EXTSH:
        case MI_T2_BITOP:
        case MI_PPC_ISEL:
        case MI_PPC_SETCC:
        case MI_PPC_LOAD_IMM_FP:
        case MI_PPC_FADD:
        case MI_PPC_FSUB:
        case MI_PPC_FMUL:
        case MI_PPC_FDIV:
        case MI_T2_FMADD:
        case MI_PPC_FNEG:
        case MI_PPC_FABS:
        case MI_PPC_FSQRT:
        case MI_PPC_FRSP:
        case MI_PPC_FCTIWZ:
            return true;
        default:
            return false;
    }
}

static const PirPostRaOps PPC64_POST_RA_OPS = {
    .op_j        = MI_PPC_B,
    .op_bcc      = MI_PPC_BC,
    .bcc_cond_op = 0u,
    .bcc_tgt_op  = 1u,
    .op_bci      = MI_NOP,
    .bci_cond_op = 0u,
    .bci_tgt_op  = 0u,
    .op_br_z     = MI_NOP,
    .op_br_nz    = MI_NOP,
    .op_mov      = MI_PPC_MR,
    .op_addi     = MI_PPC_ADDI,
    .ptr_width   = 8u,
    .is_pure     = ppc64_post_ra_is_pure
};

static uint64_t ppc64_layout_frame_slots(MFunc *mf, bool save_fp,
                                         uint32_t n_cs_gp, int64_t *cs_gp_off,
                                         uint32_t n_cs_fp, int64_t *cs_fp_off,
                                         uint32_t n_cs_vr, int64_t *cs_vr_off,
                                         int64_t *out_fp_save_off) {
    uint64_t cur_neg = 0u;
    *out_fp_save_off = 0;
    if (save_fp) {
        cur_neg += 8u;
        *out_fp_save_off = -(int64_t)cur_neg;
    }
    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
        cur_neg += 8u;
        cs_gp_off[i] = -(int64_t)cur_neg;
    }
    for (uint32_t i = 0u; i < n_cs_fp; ++i) {
        cur_neg += 8u;
        cs_fp_off[i] = -(int64_t)cur_neg;
    }
    if (n_cs_vr > 0u) {
        cur_neg = pir_frame_align_up_u64(cur_neg, 16u);
        for (uint32_t i = 0u; i < n_cs_vr; ++i) {
            cur_neg += 16u;
            cs_vr_off[i] = -(int64_t)cur_neg;
        }
    }
    /* Small slots (<= 64B) first for simm16 reachability, 4B min align for DS-form ld/std. */
    for (uint32_t pass = 0u; pass < 2u; ++pass) {
        for (uint32_t s = 0u; s < mf->slots.len; ++s) {
            uint64_t sz = mf->slots.data[s].size;
            if ((pass == 0u) != (sz <= 64u)) continue;
            uint64_t al = mf->slots.data[s].align > 0u ? mf->slots.data[s].align : 1u;
            if (al > 16u) al = 16u;
            if (al < 4u && sz >= 4u) al = 4u;
            cur_neg = pir_frame_align_up_u64(cur_neg + sz, al);
            mf->slots.data[s].fp_offset = -(int64_t)cur_neg;
        }
    }
    return cur_neg;
}

static bool ppc64_td_forbid_disp(const MInst *ins) {
    return ins->op == MI_PPC_CALL || ins->op == MI_PPC_CALL_IND ||
           ins->op == MI_PPC_RET || ins->op == MI_PPC_TRAP;
}

static bool ppc64_td_is_cond_br(const MInst *ins, uint32_t *tgt_op_idx) {
    if (ins->op == MI_PPC_BC && ins->op_count == 2u && ins->ops[1].kind == MOP_BLOCK) {
        if (tgt_op_idx) *tgt_op_idx = 1u;
        return true;
    }
    return false;
}

static void ppc64_td_invert_cond_br(MInst *ins) {
    ins->ops[0].u.cond = pir_asm_invert_cond(ins->ops[0].u.cond);
}

bool pir_ppc64_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    /* Reset scalar FP callee-saved mask before scanning so vector-only functions
     * do not inherit VR allocations from regalloc and emit spurious stfd/lfd saves. */
    mf->used_callee_fp_mask = 0u;
    uint32_t used_callee_vr_mask = 0u;
    bool     r12_store_slot_seen = false;
    uint64_t max_r12_extra       = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            bool is_vec_op = (ins->op >= MI_VEC_LD && ins->op <= MI_VEC_TO_GP) ||
                             (ins->width == 16u);
            if (is_vec_op) mf->has_vec = true;
            /* Detect any frame-lowering site that may materialize an address in PPC_SCRATCH_GP2 (r30)
             * (unaligned DS-form 8B disp, small <4B slot with 8B store, or large offset) so r30 is saved. */
            if (ins->op == MI_STORE_SLOT && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[0].u.preg == PPC_SCRATCH_GP1) {
                r12_store_slot_seen = true;
                uint32_t sid = ins->ops[1].u.slot_id;
                int64_t extra = (ins->op_count >= 3u) ? ins->ops[2].u.imm : 0;
                uint64_t abs_extra = (extra < 0) ? ((uint64_t)(-(extra + 1)) + 1u) : (uint64_t)extra;
                if (abs_extra > max_r12_extra) max_r12_extra = abs_extra;
                if (!fits_ds_imm(extra, ins->width, false) ||
                    (ins->width == 8u && sid < mf->slots.len && mf->slots.data[sid].size < 4u)) {
                    mf->used_callee_gp_mask |= (1u << 30u);
                }
            } else if (ins->op == MI_STORE_OUTARG && ins->op_count >= 2u &&
                       ins->ops[0].kind == MOP_PREG && ins->ops[0].u.preg == PPC_SCRATCH_GP1) {
                if (!fits_ds_imm(32 + ins->ops[1].u.imm, ins->width, false)) {
                    mf->used_callee_gp_mask |= (1u << 30u);
                }
            } else if (ins->op == MI_COPY_OUTARG_MEM && ins->op_count >= 3u &&
                       ins->ops[0].kind == MOP_PREG &&
                       (ins->ops[0].u.preg == PPC_SCRATCH_GP0 || ins->ops[0].u.preg == PPC_SCRATCH_GP1)) {
                int64_t dst_off = 32 + ins->ops[1].u.imm;
                uint64_t sz = (uint64_t)ins->ops[2].u.imm;
                if ((dst_off & 3) != 0 || sz > 32767u || !fits_simm16(dst_off + (int64_t)sz)) {
                    mf->used_callee_gp_mask |= (1u << 30u);
                }
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind != MOP_PREG) continue;
                MPReg p = ins->ops[k].u.preg;
                if (ppc_is_fp_preg(p)) {
                    uint32_t n = ppc_reg_num(p);
                    bool scalar_in_vec = is_vec_op && (
                        (ins->op == MI_VEC_SPLAT   && ins->aux_id == 1u && k == 1u) ||
                        (ins->op == MI_VEC_EXTRACT && ins->aux_id == 1u && k == 0u) ||
                        (ins->op == MI_VEC_INSERT  && ins->aux_id == 1u && k == 2u));
                    if (is_vec_op && !scalar_in_vec) {
                        if (n >= 20u && n <= 31u) used_callee_vr_mask |= (1u << n);
                    } else {
                        if (n >= 14u && n <= 31u) mf->used_callee_fp_mask |= (1u << n);
                    }
                } else {
                    uint32_t n = ppc_reg_num(p);
                    if (n >= 14u && n <= 31u) mf->used_callee_gp_mask |= (1u << n);
                }
            }
        }
    }

    uint64_t est_slots = 640u + mf->max_out_args_bytes;
    for (uint32_t s = 0u; s < mf->slots.len; ++s) {
        est_slots += mf->slots.data[s].size + 16u;
    }
    if (est_slots > 32700u || (r12_store_slot_seen && est_slots + max_r12_extra > 32700u)) {
        mf->used_callee_gp_mask |= (1u << 30u);
    }

    bool allow_r31_gp = !mf->has_alloca_dyn && !mf->is_variadic;
    uint32_t max_cs_gp = allow_r31_gp ? 31u : 30u;
    MPReg cs_gp[20];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = 14u; r <= max_cs_gp; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = PPC_GP(r);
        }
    }

    MPReg cs_fp[20];
    uint32_t n_cs_fp = 0u;
    for (uint32_t r = 14u; r <= 31u; ++r) {
        if ((mf->used_callee_fp_mask & (1u << r)) != 0u) {
            cs_fp[n_cs_fp++] = PPC_FP(r);
        }
    }

    MPReg cs_vr[16];
    uint32_t n_cs_vr = 0u;
    if (mf->has_vec) {
        for (uint32_t r = 20u; r <= 31u; ++r) {
            if ((used_callee_vr_mask & (1u << r)) != 0u) {
                cs_vr[n_cs_vr++] = PPC_FP(r);
            }
        }
    }

    bool need_frame = mf->has_calls || mf->has_alloca_dyn || mf->is_variadic ||
                      mf->slots.len > 0u || n_cs_gp > 0u || n_cs_fp > 0u || n_cs_vr > 0u ||
                      mf->max_out_args_bytes > 0u;
    bool omit_lr = !mf->has_calls;
    bool try_omit_fp = need_frame && !mf->has_alloca_dyn && !mf->is_variadic;

    uint64_t cur_neg = 0u;
    int64_t  fp_save_off = 0;
    int64_t  cs_gp_off[20];
    int64_t  cs_fp_off[20];
    int64_t  cs_vr_off[16];

    if (need_frame) {
        cur_neg = ppc64_layout_frame_slots(mf, !try_omit_fp,
                                           n_cs_gp, cs_gp_off,
                                           n_cs_fp, cs_fp_off,
                                           n_cs_vr, cs_vr_off,
                                           &fp_save_off);
    }

    /* ELFv2 288-byte red zone for pure leaf functions with no callee-saved regs:
     * omit stdu/addi completely and address local slots directly at negative offsets from r1. */
    bool use_red_zone = need_frame && !mf->has_calls && !mf->has_alloca_dyn && !mf->is_variadic &&
                        n_cs_gp == 0u && n_cs_fp == 0u && n_cs_vr == 0u &&
                        mf->max_out_args_bytes == 0u && cur_neg <= 288u;

    uint64_t out_area = 0u;
    if (mf->has_calls && !mf->has_alloca_dyn) {
        out_area = mf->max_out_args_bytes < 64u ? 64u : mf->max_out_args_bytes;
    }
    /* ELFv2 minimum frame header is 32 bytes (0:backchain, 8:CR, 16:LR, 24:TOC). */
    uint64_t total_frame = (need_frame && !use_red_zone)
                         ? pir_frame_align_up_u64(cur_neg + 32u + out_area, 16u) : 0u;
    bool r31_used_as_gp = allow_r31_gp && ((mf->used_callee_gp_mask & (1u << 31u)) != 0u);
    bool omit_fp = use_red_zone || (try_omit_fp && (total_frame <= 32700u || r31_used_as_gp));
    if (try_omit_fp && !omit_fp) {
        cur_neg = ppc64_layout_frame_slots(mf, true,
                                           n_cs_gp, cs_gp_off,
                                           n_cs_fp, cs_fp_off,
                                           n_cs_vr, cs_vr_off,
                                           &fp_save_off);
        total_frame = pir_frame_align_up_u64(cur_neg + 32u + out_area, 16u);
    }
    mf->local_frame_size = total_frame;
    MPReg base_reg = omit_fp ? PPC_SP : PPC_FP_REG;
    int64_t sp_bias = (omit_fp && !use_red_zone) ? (int64_t)total_frame : 0;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u && need_frame && !use_red_zone) {
            if (!omit_lr) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_PPC_MFLR, 8u, 0u, mop_preg_def(PPC_R0)));
                PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 8u, 0u,
                    mop_preg_use(PPC_R0), mop_preg_use(PPC_SP), mop_imm(16)));
            }

            if (omit_fp) {
                if (total_frame <= 32768u && (total_frame & 3u) == 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_PPC_STWU, 8u, 0u, mop_imm(-(int64_t)total_frame)));
                } else {
                    PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, 8u, 0u,
                        mop_preg_def(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP)));
                    emit_add_off(&out, PPC_SP, PPC_SP, -(int64_t)total_frame, PPC_SCRATCH_GP1, 0u);
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 8u, 0u,
                        mop_preg_use(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP), mop_imm(0)));
                }
            } else {
                PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, 8u, 0u,
                    mop_preg_def(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP)));

                if (total_frame <= 32768u && (total_frame & 3u) == 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_PPC_STWU, 8u, 0u, mop_imm(-(int64_t)total_frame)));
                } else {
                    emit_add_off(&out, PPC_SP, PPC_SP, -(int64_t)total_frame, PPC_SCRATCH_GP1, 0u);
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 8u, 0u,
                        mop_preg_use(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP), mop_imm(0)));
                }

                emit_mem_at_off(&out, false, PPC_FP_REG, PPC_SCRATCH_GP0, fp_save_off, 8u, false, PPC_SCRATCH_GP1, 0u);

                PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, 8u, 0u,
                    mop_preg_def(PPC_FP_REG), mop_preg_use(PPC_SCRATCH_GP0)));
            }

            if (mf->is_variadic) {
                uint32_t start_k = mf->va_fixed_gp < 8u ? mf->va_fixed_gp : 8u;
                for (uint32_t k = start_k; k < 8u; ++k) {
                    emit_mem_at_off(&out, false, PPC_GP(3u + k), PPC_FP_REG,
                                    32 + (int64_t)(k * 8u), 8u, false, PPC_SCRATCH_GP1, 0u);
                }
            }

            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_mem_at_off(&out, false, cs_gp[i], base_reg, cs_gp_off[i] + sp_bias, 8u, false, PPC_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                emit_mem_at_off(&out, false, cs_fp[i], base_reg, cs_fp_off[i] + sp_bias, 8u, false, PPC_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_vr; ++i) {
                emit_vec_mem_at_off(&out, false, cs_vr[i], base_reg, cs_vr_off[i] + sp_bias, PPC_SCRATCH_GP1, 0u);
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) continue;

            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg;
                MPReg s = ins.ops[1].u.preg;
                if (d == s) continue;
                PIR_VEC_PUSH(&out, minst_make_2(ppc_is_fp_preg(d) ? MI_PPC_FMR : MI_PPC_MR, ins.width, loc,
                    mop_preg_def(d), mop_preg_use(s)));
                continue;
            }
            if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra + sp_bias;
                emit_add_off(&out, dst, base_reg, off, dst, loc);
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra + sp_bias;
                MPReg atmp = ppc_is_fp_preg(dst) ? PPC_SCRATCH_GP1 : dst;
                emit_mem_at_off(&out, true, dst, base_reg, off, ins.width, ins.is_signed, atmp, loc);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra + sp_bias;
                MPReg atmp = (src == PPC_SCRATCH_GP1) ? PPC_SCRATCH_GP2 : PPC_SCRATCH_GP1;
                emit_mem_at_off(&out, false, src, base_reg, off, ins.width, false, atmp, loc);
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = 32 + ins.ops[1].u.imm + sp_bias;
                MPReg base = need_frame ? base_reg : PPC_SP;
                MPReg atmp = ppc_is_fp_preg(dst) ? PPC_SCRATCH_GP1 : dst;
                emit_mem_at_off(&out, true, dst, base, off, ins.width, ins.is_signed, atmp, loc);
                continue;
            }
            if (ins.op == MI_INARG_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = 32 + ins.ops[1].u.imm + sp_bias;
                MPReg base = need_frame ? base_reg : PPC_SP;
                emit_add_off(&out, dst, base, off, dst, loc);
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = 32 + ins.ops[1].u.imm;
                MPReg atmp = (src == PPC_SCRATCH_GP1) ? PPC_SCRATCH_GP2 : PPC_SCRATCH_GP1;
                emit_mem_at_off(&out, false, src, PPC_SP, off, ins.width, false, atmp, loc);
                continue;
            }
            if (ins.op == MI_COPY_OUTARG_MEM) {
                /* Copy ins.ops[2].u.imm bytes from src_ptr (ops[0]) to sp + 32 + ops[1].u.imm */
                MPReg src_ptr = ins.ops[0].u.preg;
                int64_t dst_off = 32 + ins.ops[1].u.imm;
                uint64_t sz = (uint64_t)ins.ops[2].u.imm;
                MPReg tmp = (src_ptr == PPC_SCRATCH_GP0) ? PPC_SCRATCH_GP1 : PPC_SCRATCH_GP0;
                MPReg atmp = (src_ptr == PPC_SCRATCH_GP1 || tmp == PPC_SCRATCH_GP1)
                             ? PPC_SCRATCH_GP2 : PPC_SCRATCH_GP1;
                uint64_t copied = 0u;
                while (copied < sz) {
                    uint8_t step = 1u;
                    if (sz - copied >= 8u && ((dst_off + (int64_t)copied) & 3) == 0) step = 8u;
                    else if (sz - copied >= 4u) step = 4u;
                    else if (sz - copied >= 2u) step = 2u;
                    emit_mem_at_off(&out, true, tmp, src_ptr, (int64_t)copied, step, false, atmp, loc);
                    emit_mem_at_off(&out, false, tmp, PPC_SP, dst_off + (int64_t)copied, step, false, atmp, loc);
                    copied += step;
                }
                continue;
            }
            if (ins.op == MI_VA_START) {
                /* ELFv2 va_list is a flat 8-byte pointer into caller's parameter save area:
                 * *ap = fp + 32 + va_fixed_stack_bytes */
                MPReg ap_ptr = ins.ops[0].u.preg;
                MPReg tmp = (ap_ptr == PPC_SCRATCH_GP1) ? PPC_SCRATCH_GP0 : PPC_SCRATCH_GP1;
                int64_t va_off = 32 + (int64_t)mf->va_fixed_stack_bytes;
                emit_add_off(&out, tmp, PPC_FP_REG, va_off, tmp, loc);
                PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 8u, loc,
                    mop_preg_use(tmp), mop_preg_use(ap_ptr), mop_imm(0)));
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn) {
                    /* Reserve 32B ELFv2 header + max(64B, out_bytes), 16B-aligned, preserving backchain. */
                    uint64_t req = (uint64_t)ins.ops[0].u.imm;
                    if (req < 64u) req = 64u;
                    int64_t adj = (int64_t)pir_frame_align_up_u64(32u + req, 16u);
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_LD, 8u, loc,
                        mop_preg_def(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP), mop_imm(0)));
                    emit_add_off(&out, PPC_SP, PPC_SP, -adj, PPC_SCRATCH_GP1, loc);
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 8u, loc,
                        mop_preg_use(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP), mop_imm(0)));
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) {
                    uint64_t req = (uint64_t)ins.ops[0].u.imm;
                    if (req < 64u) req = 64u;
                    int64_t adj = (int64_t)pir_frame_align_up_u64(32u + req, 16u);
                    emit_add_off(&out, PPC_SP, PPC_SP, adj, PPC_SCRATCH_GP1, loc);
                }
                continue;
            }
            if (ins.op == MI_PPC_RET) {
                if (need_frame && !use_red_zone) {
                    for (uint32_t i = n_cs_vr; i > 0u; --i) {
                        emit_vec_mem_at_off(&out, true, cs_vr[i - 1u], base_reg, cs_vr_off[i - 1u] + sp_bias,
                                            PPC_SCRATCH_GP1, loc);
                    }
                    for (uint32_t i = n_cs_fp; i > 0u; --i) {
                        emit_mem_at_off(&out, true, cs_fp[i - 1u], base_reg, cs_fp_off[i - 1u] + sp_bias,
                                        8u, false, PPC_SCRATCH_GP1, loc);
                    }
                    for (uint32_t i = n_cs_gp; i > 0u; --i) {
                        emit_mem_at_off(&out, true, cs_gp[i - 1u], base_reg, cs_gp_off[i - 1u] + sp_bias,
                                        8u, false, PPC_SCRATCH_GP1, loc);
                    }
                    if (!omit_lr) {
                        PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_LD, 8u, loc,
                            mop_preg_def(PPC_R0), mop_preg_use(base_reg), mop_imm(16 + sp_bias)));
                        PIR_VEC_PUSH(&out, minst_make_1(MI_PPC_MTLR, 8u, loc, mop_preg_use(PPC_R0)));
                    }
                    if (omit_fp) {
                        emit_add_off(&out, PPC_SP, PPC_SP, (int64_t)total_frame, PPC_SCRATCH_GP1, loc);
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, 8u, loc,
                            mop_preg_def(PPC_SCRATCH_GP0), mop_preg_use(PPC_FP_REG)));
                        emit_mem_at_off(&out, true, PPC_FP_REG, PPC_SCRATCH_GP0, fp_save_off,
                                        8u, false, PPC_SCRATCH_GP1, loc);
                        PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, 8u, loc,
                            mop_preg_def(PPC_SP), mop_preg_use(PPC_SCRATCH_GP0)));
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

    pir_mir_post_ra_opt(mf, &PPC64_POST_RA_OPS);

    /* Post-RA local indexed load/store fusion: `add t, a, b; ld/st/fld/fst r, 0(t)`
     * -> indexed X-form (`ops[2]` becomes `MOP_PREG`) when `t` is overwritten or locally dead. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_PPC_FMR && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[0].u.preg == ins->ops[1].u.preg) {
                ins->op = MI_NOP;
                continue;
            }
            if (ins->op == MI_PPC_ADDI && ins->op_count >= 3u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0 &&
                ins->ops[1].u.preg != PPC_R0) {
                if (ins->ops[0].u.preg == ins->ops[1].u.preg) {
                    ins->op = MI_NOP;
                } else {
                    ins->op = MI_PPC_MR;
                    ins->op_count = 2u;
                }
                continue;
            }
            if (ins->op != MI_PPC_ADD || ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_PREG) {
                continue;
            }
            uint32_t nj = j + 1u;
            while (nj < blk->insts.len && blk->insts.data[nj].op == MI_NOP) nj++;
            if (nj >= blk->insts.len) continue;
            MInst *mem = &blk->insts.data[nj];
            if ((mem->op != MI_PPC_LD && mem->op != MI_PPC_ST &&
                 mem->op != MI_PPC_FLD && mem->op != MI_PPC_FST) ||
                mem->op_count < 3u || mem->ops[1].kind != MOP_PREG ||
                mem->ops[2].kind != MOP_IMM || mem->ops[2].u.imm != 0) {
                continue;
            }
            MPReg t = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            MPReg rb = ins->ops[2].u.preg;
            if (t == PPC_SP || (a == PPC_R0 && rb == PPC_R0) || mem->ops[1].u.preg != t) {
                continue;
            }
            if (mem->op == MI_PPC_ST && mem->ops[0].kind == MOP_PREG && mem->ops[0].u.preg == t) {
                continue;
            }
            bool ok_fuse = (mem->op == MI_PPC_LD && mem->ops[0].kind == MOP_PREG &&
                            mem->ops[0].u.preg == t);
            if (!ok_fuse) {
                for (uint32_t k = nj + 1u; k < blk->insts.len; ++k) {
                    const MInst *nx = &blk->insts.data[k];
                    if (nx->op == MI_NOP) continue;
                    if (nx->is_call || nx->op == MI_VA_START ||
                        nx->op == MI_PPC_B || nx->op == MI_PPC_BC ||
                        nx->op == MI_PPC_RET || nx->op == MI_PPC_TRAP ||
                        nx->op == MI_PPC_SWITCH_TBL || nx->op == MI_PPC_MOV_SP ||
                        nx->op == MI_PPC_STWU || nx->op == MI_PPC_ATOMIC_RMW ||
                        nx->op == MI_PPC_ATOMIC_CAS) {
                        break;
                    }
                    bool reads = false, defs = false;
                    for (uint8_t oi = 0u; oi < nx->op_count; ++oi) {
                        if (nx->ops[oi].kind != MOP_PREG || nx->ops[oi].u.preg != t) continue;
                        if (nx->ops[oi].is_use) reads = true;
                        if (nx->ops[oi].is_def) defs = true;
                    }
                    if (reads) break;
                    if (defs) { ok_fuse = true; break; }
                }
            }
            if (!ok_fuse) continue;
            MPReg ra = a;
            if (ra == PPC_R0) { ra = rb; rb = a; }
            mem->ops[1] = mop_preg_use(ra);
            mem->ops[2] = mop_preg_use(rb);
            ins->op = MI_NOP;
            j = nj;
        }
    }

    static const PirMirTailDupOps PPC64_TAIL_DUP_OPS = {
        .op_jmp                = MI_PPC_B,
        .op_switch_tbl         = MI_PPC_SWITCH_TBL,
        .is_forbidden_disp     = ppc64_td_forbid_disp,
        .is_forbidden_guard    = ppc64_td_forbid_disp,
        .is_cond_br            = ppc64_td_is_cond_br,
        .invert_cond_br        = ppc64_td_invert_cond_br,
        .max_disp_insts        = 16u,
        .max_guard_insts       = 6u,
        .max_func_cloned_insts = 2400u,
        .allow_cond_br_dup     = true,
        .allow_two_guards      = false,
    };
    pir_mir_tail_dup_switches(mf, &PPC64_TAIL_DUP_OPS);

    return true;
}
