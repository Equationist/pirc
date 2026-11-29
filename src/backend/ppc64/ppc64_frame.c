/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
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

#include <stdlib.h>
#include <string.h>

static uint64_t align_up_u64(uint64_t v, uint64_t al) {
    return (v + al - 1u) & ~(al - 1u);
}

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
            MInst mr = minst_make(MI_PPC_MR, 8u, loc);
            mr.op_count = 2u; mr.ops[0] = mop_preg_def(dst); mr.ops[1] = mop_preg_use(base);
            PIR_VEC_PUSH(out, mr);
        }
        return;
    }
    if (fits_simm16(off)) {
        MInst ai = minst_make(MI_PPC_ADDI, 8u, loc);
        ai.op_count = 3u; ai.ops[0] = mop_preg_def(dst); ai.ops[1] = mop_preg_use(base);
        ai.ops[2] = mop_imm(off);
        PIR_VEC_PUSH(out, ai);
        return;
    }
    MInst li = minst_make(MI_PPC_LI, 8u, loc);
    li.op_count = 2u; li.ops[0] = mop_preg_def(scratch); li.ops[1] = mop_imm(off);
    PIR_VEC_PUSH(out, li);
    MInst ad = minst_make(MI_PPC_ADD, 8u, loc);
    ad.op_count = 3u; ad.ops[0] = mop_preg_def(dst); ad.ops[1] = mop_preg_use(base);
    ad.ops[2] = mop_preg_use(scratch);
    PIR_VEC_PUSH(out, ad);
}

static void emit_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                            MPReg base, int64_t off, uint8_t width, bool is_signed,
                            MPReg addr_scratch, uint32_t loc) {
    bool is_fp = ppc_is_fp_preg(reg);
    MOpcode op = is_load ? (is_fp ? MI_PPC_FLD : MI_PPC_LD)
                         : (is_fp ? MI_PPC_FST : MI_PPC_ST);
    bool imm_ok = is_fp ? fits_simm16(off) : fits_ds_imm(off, width, is_signed);
    if (imm_ok) {
        MInst m = minst_make(op, width, loc);
        m.is_signed = is_signed;
        m.op_count = 3u;
        m.ops[0] = is_load ? mop_preg_def(reg) : mop_preg_use(reg);
        m.ops[1] = mop_preg_use(base);
        m.ops[2] = mop_imm(off);
        PIR_VEC_PUSH(out, m);
        return;
    }
    emit_add_off(out, addr_scratch, base, off, addr_scratch, loc);
    MInst m = minst_make(op, width, loc);
    m.is_signed = is_signed;
    m.op_count = 3u;
    m.ops[0] = is_load ? mop_preg_def(reg) : mop_preg_use(reg);
    m.ops[1] = mop_preg_use(addr_scratch);
    m.ops[2] = mop_imm(0);
    PIR_VEC_PUSH(out, m);
}

bool pir_ppc64_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    /* Scan all instructions so any callee-saved GP (r14..r30) or FP (f14..f31, incl.
     * PPC64_SCRATCH_FP0..2 = f29..f31 from pcopy/spills) touched is guaranteed saved/restored. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind != MOP_PREG) continue;
                MPReg p = ins->ops[k].u.preg;
                if (ppc_is_fp_preg(p)) {
                    uint32_t n = ppc_reg_num(p);
                    if (n >= 14u && n <= 31u) mf->used_callee_fp_mask |= (1u << n);
                } else {
                    uint32_t n = ppc_reg_num(p);
                    if (n >= 14u && n <= 30u) mf->used_callee_gp_mask |= (1u << n);
                }
            }
        }
    }

    uint64_t est_slots = 512u;
    for (uint32_t s = 0u; s < mf->slots.len; ++s) {
        est_slots += mf->slots.data[s].size + 16u;
    }
    if (est_slots > 32768u || mf->max_out_args_bytes + 96u > 32768u) {
        mf->used_callee_gp_mask |= (1u << 30u);
    }

    MPReg cs_gp[20];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = 14u; r <= 30u; ++r) {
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

    uint64_t cur_neg = 0u;
    int64_t  fp_save_off = 0;
    int64_t  cs_gp_off[20];
    int64_t  cs_fp_off[20];

    if (need_frame) {
        cur_neg += 8u;
        fp_save_off = -(int64_t)cur_neg;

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
            /* Ensure 4-byte alignment minimum so DS-form ld/std never misaligns when possible */
            if (al < 4u && mf->slots.data[s].size >= 4u) al = 4u;
            cur_neg = align_up_u64(cur_neg + mf->slots.data[s].size, al);
            mf->slots.data[s].fp_offset = -(int64_t)cur_neg;
        }
    }

    uint64_t out_area = 0u;
    if (mf->has_calls && !mf->has_alloca_dyn) {
        out_area = mf->max_out_args_bytes < 64u ? 64u : mf->max_out_args_bytes;
    }
    /* ELFv2 minimum frame header is 32 bytes (0:backchain, 8:CR, 16:LR, 24:TOC). */
    uint64_t total_frame = need_frame ? align_up_u64(cur_neg + 32u + out_area, 16u) : 0u;
    mf->local_frame_size = total_frame;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u && need_frame) {
            /* Prologue:
             *   mflr 0; std 0, 16(1)          (save LR in caller's LR slot)
             *   mr 11, 1                      (r11 = caller_sp)
             *   stdu 1, -total_frame(1)       (or large frame sub + std 11, 0(1))
             *   std 31, fp_save_off(11)       (save old fp)
             *   mr 31, 11                     (fp = caller_sp)
             *   [if variadic: store r3..r10 into caller's parameter save area 32(fp)..88(fp)]
             *   [save callee-saved GP & FP] */
            MInst mflr = minst_make(MI_PPC_MFLR, 8u, 0u);
            mflr.op_count = 1u; mflr.ops[0] = mop_preg_def(PPC_R0);
            PIR_VEC_PUSH(&out, mflr);

            MInst stlr = minst_make(MI_PPC_ST, 8u, 0u);
            stlr.op_count = 3u; stlr.ops[0] = mop_preg_use(PPC_R0);
            stlr.ops[1] = mop_preg_use(PPC_SP); stlr.ops[2] = mop_imm(16);
            PIR_VEC_PUSH(&out, stlr);

            MInst svsp = minst_make(MI_PPC_MR, 8u, 0u);
            svsp.op_count = 2u; svsp.ops[0] = mop_preg_def(PPC_SCRATCH_GP0);
            svsp.ops[1] = mop_preg_use(PPC_SP);
            PIR_VEC_PUSH(&out, svsp);

            if (total_frame <= 32768u && (total_frame & 3u) == 0u) {
                MInst stdu = minst_make(MI_PPC_STWU, 8u, 0u);
                stdu.op_count = 1u; stdu.ops[0] = mop_imm(-(int64_t)total_frame);
                PIR_VEC_PUSH(&out, stdu);
            } else {
                emit_add_off(&out, PPC_SP, PPC_SP, -(int64_t)total_frame, PPC_SCRATCH_GP1, 0u);
                MInst sbc = minst_make(MI_PPC_ST, 8u, 0u);
                sbc.op_count = 3u; sbc.ops[0] = mop_preg_use(PPC_SCRATCH_GP0);
                sbc.ops[1] = mop_preg_use(PPC_SP); sbc.ops[2] = mop_imm(0);
                PIR_VEC_PUSH(&out, sbc);
            }

            emit_mem_at_off(&out, false, PPC_FP_REG, PPC_SCRATCH_GP0, fp_save_off, 8u, false, PPC_SCRATCH_GP1, 0u);

            MInst mfp = minst_make(MI_PPC_MR, 8u, 0u);
            mfp.op_count = 2u; mfp.ops[0] = mop_preg_def(PPC_FP_REG);
            mfp.ops[1] = mop_preg_use(PPC_SCRATCH_GP0);
            PIR_VEC_PUSH(&out, mfp);

            if (mf->is_variadic) {
                /* Home incoming GP argument registers r3..r10 into caller's parameter save area
                 * [fp+32 .. fp+88] starting from va_fixed_gp (or all 8 for simplicity/safety). */
                uint32_t start_k = mf->va_fixed_gp < 8u ? mf->va_fixed_gp : 8u;
                for (uint32_t k = start_k; k < 8u; ++k) {
                    emit_mem_at_off(&out, false, PPC_GP(3u + k), PPC_FP_REG,
                                    32 + (int64_t)(k * 8u), 8u, false, PPC_SCRATCH_GP1, 0u);
                }
            }

            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_mem_at_off(&out, false, cs_gp[i], PPC_FP_REG, cs_gp_off[i], 8u, false, PPC_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                emit_mem_at_off(&out, false, cs_fp[i], PPC_FP_REG, cs_fp_off[i], 8u, false, PPC_SCRATCH_GP1, 0u);
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg;
                MPReg s = ins.ops[1].u.preg;
                if (d == s) continue;
                MInst mv = minst_make(ppc_is_fp_preg(d) ? MI_PPC_FMR : MI_PPC_MR, ins.width, loc);
                mv.op_count = 2u; mv.ops[0] = mop_preg_def(d); mv.ops[1] = mop_preg_use(s);
                PIR_VEC_PUSH(&out, mv);
                continue;
            }
            if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + ins.ops[2].u.imm;
                emit_add_off(&out, dst, PPC_FP_REG, off, dst, loc);
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                MPReg atmp = ppc_is_fp_preg(dst) ? PPC_SCRATCH_GP1 : dst;
                emit_mem_at_off(&out, true, dst, PPC_FP_REG, off, ins.width, ins.is_signed, atmp, loc);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                MPReg atmp = (src == PPC_SCRATCH_GP1) ? PPC_SCRATCH_GP2 : PPC_SCRATCH_GP1;
                emit_mem_at_off(&out, false, src, PPC_FP_REG, off, ins.width, false, atmp, loc);
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = 32 + ins.ops[1].u.imm;
                MPReg base = need_frame ? PPC_FP_REG : PPC_SP;
                MPReg atmp = ppc_is_fp_preg(dst) ? PPC_SCRATCH_GP1 : dst;
                emit_mem_at_off(&out, true, dst, base, off, ins.width, ins.is_signed, atmp, loc);
                continue;
            }
            if (ins.op == MI_INARG_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = 32 + ins.ops[1].u.imm;
                MPReg base = need_frame ? PPC_FP_REG : PPC_SP;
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
                MInst st = minst_make(MI_PPC_ST, 8u, loc);
                st.op_count = 3u;
                st.ops[0] = mop_preg_use(tmp);
                st.ops[1] = mop_preg_use(ap_ptr);
                st.ops[2] = mop_imm(0);
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn) {
                    /* Reserve 32B ELFv2 header + max(64B, out_bytes), 16B-aligned, preserving backchain. */
                    uint64_t req = (uint64_t)ins.ops[0].u.imm;
                    if (req < 64u) req = 64u;
                    int64_t adj = (int64_t)align_up_u64(32u + req, 16u);
                    MInst lbc = minst_make(MI_PPC_LD, 8u, loc);
                    lbc.op_count = 3u; lbc.ops[0] = mop_preg_def(PPC_SCRATCH_GP0);
                    lbc.ops[1] = mop_preg_use(PPC_SP); lbc.ops[2] = mop_imm(0);
                    PIR_VEC_PUSH(&out, lbc);
                    emit_add_off(&out, PPC_SP, PPC_SP, -adj, PPC_SCRATCH_GP1, loc);
                    MInst sbc = minst_make(MI_PPC_ST, 8u, loc);
                    sbc.op_count = 3u; sbc.ops[0] = mop_preg_use(PPC_SCRATCH_GP0);
                    sbc.ops[1] = mop_preg_use(PPC_SP); sbc.ops[2] = mop_imm(0);
                    PIR_VEC_PUSH(&out, sbc);
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) {
                    uint64_t req = (uint64_t)ins.ops[0].u.imm;
                    if (req < 64u) req = 64u;
                    int64_t adj = (int64_t)align_up_u64(32u + req, 16u);
                    emit_add_off(&out, PPC_SP, PPC_SP, adj, PPC_SCRATCH_GP1, loc);
                }
                continue;
            }
            if (ins.op == MI_PPC_RET) {
                if (need_frame) {
                    for (uint32_t i = n_cs_fp; i > 0u; --i) {
                        emit_mem_at_off(&out, true, cs_fp[i - 1u], PPC_FP_REG, cs_fp_off[i - 1u],
                                        8u, false, PPC_SCRATCH_GP1, loc);
                    }
                    for (uint32_t i = n_cs_gp; i > 0u; --i) {
                        emit_mem_at_off(&out, true, cs_gp[i - 1u], PPC_FP_REG, cs_gp_off[i - 1u],
                                        8u, false, PPC_SCRATCH_GP1, loc);
                    }
                    MInst ldlr = minst_make(MI_PPC_LD, 8u, loc);
                    ldlr.op_count = 3u; ldlr.ops[0] = mop_preg_def(PPC_R0);
                    ldlr.ops[1] = mop_preg_use(PPC_FP_REG); ldlr.ops[2] = mop_imm(16);
                    PIR_VEC_PUSH(&out, ldlr);

                    MInst mtlr = minst_make(MI_PPC_MTLR, 8u, loc);
                    mtlr.op_count = 1u; mtlr.ops[0] = mop_preg_use(PPC_R0);
                    PIR_VEC_PUSH(&out, mtlr);

                    MInst sv = minst_make(MI_PPC_MR, 8u, loc);
                    sv.op_count = 2u; sv.ops[0] = mop_preg_def(PPC_SCRATCH_GP0);
                    sv.ops[1] = mop_preg_use(PPC_FP_REG);
                    PIR_VEC_PUSH(&out, sv);

                    emit_mem_at_off(&out, true, PPC_FP_REG, PPC_SCRATCH_GP0, fp_save_off,
                                    8u, false, PPC_SCRATCH_GP1, loc);

                    MInst rsp = minst_make(MI_PPC_MR, 8u, loc);
                    rsp.op_count = 2u; rsp.ops[0] = mop_preg_def(PPC_SP);
                    rsp.ops[1] = mop_preg_use(PPC_SCRATCH_GP0);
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
