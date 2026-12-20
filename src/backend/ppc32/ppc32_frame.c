/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * PowerPC 32-bit Big-Endian (SysV SVR4) Frame Layout & Prologue/Epilogue Lowering.
 *
 * SysV PPC32 frame layout (fp = r31 = incoming caller sp, sp = r1 always 16B-aligned):
 *   [fp + 8, fp + ...]            : incoming stack arguments
 *   [fp + 4]                      : saved LR (stored in caller's LR save word)
 *   [fp + 0]                      : caller's backchain word
 *   [fp - 96 .. fp - 1]           : vararg reg_save_area (r3..r10 @+0..+28, f1..f8 @+32..+92)
 *   [fp - ...]                    : saved r31 (previous fp)
 *   [fp - ...]                    : saved callee-saved GP (r14..r30) & FP (f14..f31)
 *   [fp - ...]                    : local allocas & spill slots
 *   [sp + 8 .. sp + 7 + out_args] : outgoing stack args (when !has_alloca_dyn)
 *   [sp + 4]                      : callee's LR save word
 *   [sp + 0]                      : backchain pointer (= fp)
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static bool fits_simm16(int64_t v) {
    return v >= -32768 && v <= 32767;
}

static void emit_add_off(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                         MPReg scratch, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            PIR_VEC_PUSH(out, minst_make_2(MI_PPC_MR, 4u, loc, mop_preg_def(dst), mop_preg_use(base)));
        }
        return;
    }
    if (fits_simm16(off)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_PPC_ADDI, 4u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
        return;
    }
    PIR_VEC_PUSH(out, minst_make_2(MI_PPC_LI, 4u, loc, mop_preg_def(scratch), mop_imm(off)));
    PIR_VEC_PUSH(out, minst_make_3(MI_PPC_ADD, 4u, loc,
        mop_preg_def(dst), mop_preg_use(base), mop_preg_use(scratch)));
}

static void emit_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                            MPReg base, int64_t off, uint8_t width, bool is_signed,
                            MPReg addr_scratch, uint32_t loc) {
    bool is_fp = ppc_is_fp_preg(reg);
    MOpcode op = is_load ? (is_fp ? MI_PPC_FLD : MI_PPC_LD)
                         : (is_fp ? MI_PPC_FST : MI_PPC_ST);
    if (fits_simm16(off)) {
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

static bool ppc32_post_ra_is_pure(const MInst *ins) {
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
        case MI_PPC_FMR:
        case MI_PPC_FADD:
        case MI_PPC_FSUB:
        case MI_PPC_FMUL:
        case MI_PPC_FDIV:
        case MI_PPC_FNEG:
        case MI_PPC_FRSP:
        case MI_PPC_FCTIWZ:
        case MI_T2_FMADD:
            return true;
        default:
            return false;
    }
}

bool pir_ppc32_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    /* If a large stack frame (>32 KiB) may require an address scratch during
     * MI_STORE_SLOT / MI_STORE_OUTARG while src == PPC_SCRATCH_GP1 (r12),
     * reserve PPC_SCRATCH_GP2 (r30) so we never clobber PPC_SCRATCH_GP0 (r11,
     * which holds the live cycle-breaker value in parallel-copy cycles). */
    uint64_t est_slots = 512u;
    for (uint32_t s = 0u; s < mf->slots.len; ++s) {
        est_slots += mf->slots.data[s].size + 16u;
    }
    if (est_slots > 32768u || mf->max_out_args_bytes + 16u > 32768u) {
        mf->used_callee_gp_mask |= (1u << 30u);
    }

    /* Collect callee-saved GP (r14..r31 when !use_fp, else r14..r30) and FP (f14..f31) registers used. */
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

    bool need_frame = mf->has_calls || mf->has_alloca_dyn || mf->is_variadic ||
                      mf->slots.len > 0u || n_cs_gp > 0u || n_cs_fp > 0u ||
                      mf->max_out_args_bytes > 0u;
    bool omit_lr = !mf->has_calls;
    bool try_omit_fp = need_frame && !mf->has_alloca_dyn && !mf->is_variadic;

    uint64_t cur_neg = 0u;
    int64_t  fp_save_off = 0;
    int64_t  cs_gp_off[20];
    int64_t  cs_fp_off[20];

    if (need_frame) {
        if (mf->is_variadic) {
            /* 96-byte 8B-aligned reg_save_area: r3..r10 (32B) + f1..f8 (64B). */
            cur_neg = pir_frame_align_up_u64(cur_neg, 8u) + 96u;
            mf->ppc_reg_save_off = -(int64_t)cur_neg;
        }
        if (!try_omit_fp) {
            cur_neg += 4u;
            fp_save_off = -(int64_t)cur_neg;
        }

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
    /* Reserve at least 8 bytes at sp+0 (backchain) and sp+4 (callee LR save). */
    uint64_t total_frame = need_frame ? pir_frame_align_up_u64(cur_neg + 8u + static_out, 16u) : 0u;
    bool r31_used_as_gp = allow_r31_gp && ((mf->used_callee_gp_mask & (1u << 31u)) != 0u);
    bool omit_fp = try_omit_fp && (total_frame <= 32700u || r31_used_as_gp);
    if (try_omit_fp && !omit_fp) {
        /* Fallback to FP frame if total_frame exceeds simm16. */
        cur_neg = 0u;
        cur_neg += 4u;
        fp_save_off = -(int64_t)cur_neg;
        for (uint32_t i = 0u; i < n_cs_gp; ++i) { cur_neg += 4u; cs_gp_off[i] = -(int64_t)cur_neg; }
        if (n_cs_fp > 0u) {
            cur_neg = pir_frame_align_up_u64(cur_neg, 8u);
            for (uint32_t i = 0u; i < n_cs_fp; ++i) { cur_neg += 8u; cs_fp_off[i] = -(int64_t)cur_neg; }
        }
        pir_frame_layout_slots_neg(mf, &cur_neg, 0, 1u, 16u, 64u);
        total_frame = pir_frame_align_up_u64(cur_neg + 8u + static_out, 16u);
    }
    mf->local_frame_size = total_frame;
    MPReg base_reg = omit_fp ? PPC_SP : PPC_FP_REG;
    int64_t sp_bias = omit_fp ? (int64_t)total_frame : 0;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u && need_frame) {
            if (!omit_lr) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_PPC_MFLR, 4u, 0u, mop_preg_def(PPC_R0)));
                PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 4u, 0u,
                    mop_preg_use(PPC_R0), mop_preg_use(PPC_SP), mop_imm(4)));
            }

            if (omit_fp) {
                if (total_frame <= 32768u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_PPC_STWU, 4u, 0u, mop_imm(-(int64_t)total_frame)));
                } else {
                    PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, 4u, 0u,
                        mop_preg_def(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP)));
                    emit_add_off(&out, PPC_SP, PPC_SP, -(int64_t)total_frame, PPC_SCRATCH_GP1, 0u);
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 4u, 0u,
                        mop_preg_use(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP), mop_imm(0)));
                }
            } else {
                PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, 4u, 0u,
                    mop_preg_def(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP)));

                if (total_frame <= 32768u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_PPC_STWU, 4u, 0u, mop_imm(-(int64_t)total_frame)));
                } else {
                    emit_add_off(&out, PPC_SP, PPC_SP, -(int64_t)total_frame, PPC_SCRATCH_GP1, 0u);
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 4u, 0u,
                        mop_preg_use(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP), mop_imm(0)));
                }

                emit_mem_at_off(&out, false, PPC_FP_REG, PPC_SCRATCH_GP0, fp_save_off, 4u, false, PPC_SCRATCH_GP1, 0u);

                PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, 4u, 0u,
                    mop_preg_def(PPC_FP_REG), mop_preg_use(PPC_SCRATCH_GP0)));
            }

            if (mf->is_variadic) {
                for (uint32_t k = 0u; k < 8u; ++k) {
                    emit_mem_at_off(&out, false, PPC_GP(3u + k), PPC_FP_REG,
                                    mf->ppc_reg_save_off + (int64_t)(k * 4u), 4u, false, PPC_SCRATCH_GP1, 0u);
                }
                for (uint32_t k = 0u; k < 8u; ++k) {
                    emit_mem_at_off(&out, false, PPC_FP(1u + k), PPC_FP_REG,
                                    mf->ppc_reg_save_off + 32 + (int64_t)(k * 8u), 8u, false, PPC_SCRATCH_GP1, 0u);
                }
            }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_mem_at_off(&out, false, cs_gp[i], base_reg, cs_gp_off[i] + sp_bias, 4u, false, PPC_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                emit_mem_at_off(&out, false, cs_fp[i], base_reg, cs_fp_off[i] + sp_bias, 8u, false, PPC_SCRATCH_GP1, 0u);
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
                int64_t off = 8 + ins.ops[1].u.imm + sp_bias;
                MPReg base = need_frame ? base_reg : PPC_SP;
                MPReg atmp = ppc_is_fp_preg(dst) ? PPC_SCRATCH_GP1 : dst;
                emit_mem_at_off(&out, true, dst, base, off, ins.width, ins.is_signed, atmp, loc);
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = 8 + ins.ops[1].u.imm;
                MPReg atmp = (src == PPC_SCRATCH_GP1) ? PPC_SCRATCH_GP2 : PPC_SCRATCH_GP1;
                emit_mem_at_off(&out, false, src, PPC_SP, off, ins.width, false, atmp, loc);
                continue;
            }
            if (ins.op == MI_VA_START) {
                /* SysV PPC32 va_list (12B):
                 *   @0: uint8_t gpr  (min(va_fixed_gp, 8))
                 *   @1: uint8_t fpr  (min(va_fixed_fp, 8))
                 *   @2: uint16_t pad (0)
                 *   @4: ptr overflow_arg_area (fp + 8 + va_fixed_stack_bytes)
                 *   @8: ptr reg_save_area     (fp + ppc_reg_save_off) */
                MPReg ap_ptr = ins.ops[0].u.preg;
                MPReg tmp = (ap_ptr == PPC_SCRATCH_GP1) ? PPC_SCRATCH_GP0 : PPC_SCRATCH_GP1;

                uint32_t gpr_n = mf->va_fixed_gp < 8u ? mf->va_fixed_gp : 8u;
                uint32_t fpr_n = mf->va_fixed_fp < 8u ? mf->va_fixed_fp : 8u;
                /* Pack big-endian first word: (gpr << 24) | (fpr << 16) */
                uint32_t hdr_word = (gpr_n << 24u) | (fpr_n << 16u);
                PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_LI, 4u, loc,
                    mop_preg_def(tmp), mop_imm((int64_t)(int32_t)hdr_word)));
                PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 4u, loc,
                    mop_preg_use(tmp), mop_preg_use(ap_ptr), mop_imm(0)));

                int64_t oaa_off = 8 + (int64_t)mf->va_fixed_stack_bytes;
                emit_add_off(&out, tmp, PPC_FP_REG, oaa_off, tmp, loc);
                PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 4u, loc,
                    mop_preg_use(tmp), mop_preg_use(ap_ptr), mop_imm(4)));

                emit_add_off(&out, tmp, PPC_FP_REG, mf->ppc_reg_save_off, tmp, loc);
                PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 4u, loc,
                    mop_preg_use(tmp), mop_preg_use(ap_ptr), mop_imm(8)));
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn) {
                    /* Add 16B header margin so sp+8+out_bytes never touches old 0(sp) backchain. */
                    int64_t adj = ins.ops[0].u.imm + 16;
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_LD, 4u, loc,
                        mop_preg_def(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP), mop_imm(0)));
                    emit_add_off(&out, PPC_SP, PPC_SP, -adj, PPC_SCRATCH_GP1, loc);
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 4u, loc,
                        mop_preg_use(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP), mop_imm(0)));
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) {
                    int64_t adj = ins.ops[0].u.imm + 16;
                    emit_add_off(&out, PPC_SP, PPC_SP, adj, PPC_SCRATCH_GP1, loc);
                }
                continue;
            }
            if (ins.op == MI_PPC_RET) {
                if (need_frame) {
                    for (uint32_t i = n_cs_fp; i > 0u; --i) {
                        emit_mem_at_off(&out, true, cs_fp[i - 1u], base_reg, cs_fp_off[i - 1u] + sp_bias,
                                        8u, false, PPC_SCRATCH_GP1, loc);
                    }
                    for (uint32_t i = n_cs_gp; i > 0u; --i) {
                        emit_mem_at_off(&out, true, cs_gp[i - 1u], base_reg, cs_gp_off[i - 1u] + sp_bias,
                                        4u, false, PPC_SCRATCH_GP1, loc);
                    }
                    if (!omit_lr) {
                        PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_LD, 4u, loc,
                            mop_preg_def(PPC_R0), mop_preg_use(base_reg), mop_imm(4 + sp_bias)));
                        PIR_VEC_PUSH(&out, minst_make_1(MI_PPC_MTLR, 4u, loc, mop_preg_use(PPC_R0)));
                    }
                    if (omit_fp) {
                        emit_add_off(&out, PPC_SP, PPC_SP, (int64_t)total_frame, PPC_SCRATCH_GP1, loc);
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, 4u, loc,
                            mop_preg_def(PPC_SCRATCH_GP0), mop_preg_use(PPC_FP_REG)));
                        emit_mem_at_off(&out, true, PPC_FP_REG, PPC_SCRATCH_GP0, fp_save_off,
                                        4u, false, PPC_SCRATCH_GP1, loc);
                        PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, 4u, loc,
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

    static const PirPostRaOps PPC32_POST_RA_OPS = {
        .op_j        = MI_PPC_B,
        .op_bcc      = MI_NOP, /* ppc32_asm/encode handle bdnz-safe branch inversion */
        .bcc_cond_op = 0u,
        .bcc_tgt_op  = 1u,
        .op_bci      = MI_NOP,
        .bci_cond_op = 0u,
        .bci_tgt_op  = 0u,
        .op_br_z     = MI_NOP,
        .op_br_nz    = MI_NOP,
        .op_mov      = MI_PPC_MR,
        .op_addi     = MI_PPC_ADDI,
        .ptr_width   = 4u,
        .is_pure     = ppc32_post_ra_is_pure
    };
    pir_mir_post_ra_opt(mf, &PPC32_POST_RA_OPS);
    return true;
}
