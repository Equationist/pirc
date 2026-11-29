/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Xtensa Call0 ABI Frame Layout & Prologue/Epilogue Lowering.
 *
 * Frame layout (a15 = fp = incoming caller sp, sp 16-byte aligned at every call site):
 *   High addresses:
 *     [caller outgoing stack args]       <-- fp + off
 *   fp (a15) --------------------------- <-- incoming sp
 *     [va_save: a[va_fixed_gp]..a7]      <-- fp - va_save_bytes .. fp - 4 (up to 24B if variadic)
 *     [saved a0 (RA)]                    <-- fp - va_save_bytes - 4
 *     [saved a15 (previous FP)]          <-- fp - va_save_bytes - 8
 *     [saved a12..a14 (used subset)]     <-- fp - va_save_bytes - 12 ..
 *     [local allocas & spill slots]      <-- fp - off
 *     [dynamic alloca_dyn region]
 *     [outgoing stack args at sp + off]
 *   Low addresses (sp = a1)
 */

#include "backend/backend.h"

#include <stdlib.h>
#include <string.h>

static uint64_t align_up_u64(uint64_t v, uint64_t al) {
    if (al <= 1u) return v;
    return (v + al - 1u) & ~(al - 1u);
}

static void emit_add_off(MInstVec *out, MPReg dst, MPReg base, int64_t off, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            MInst mv = minst_make(MI_RV32_MV, 4u, loc);
            mv.op_count = 2u; mv.ops[0] = mop_preg_def(dst); mv.ops[1] = mop_preg_use(base);
            PIR_VEC_PUSH(out, mv);
        }
        return;
    }
    MInst ai = minst_make(MI_RV32_ADDI, 4u, loc);
    ai.op_count = 3u;
    ai.ops[0] = mop_preg_def(dst);
    ai.ops[1] = mop_preg_use(base);
    ai.ops[2] = mop_imm(off);
    PIR_VEC_PUSH(out, ai);
}

static void emit_slot_mem(MInstVec *out, bool is_load, MPReg reg, MPReg base,
                          int64_t off, uint8_t width, uint32_t loc) {
    MInst m = minst_make(is_load ? MI_RV32_LD : MI_RV32_ST,
                         (width > 0u && width <= 4u) ? width : 4u, loc);
    m.is_signed = false;
    m.op_count  = 3u;
    m.ops[0] = is_load ? mop_preg_def(reg) : mop_preg_use(reg);
    m.ops[1] = mop_preg_use(base);
    m.ops[2] = mop_imm(off);
    PIR_VEC_PUSH(out, m);
}

bool pir_xtensa_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    /* 1. Collect used callee-saved GP registers (a12..a14). a0 and a15 are always saved. */
    MPReg cs_gp[4];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = 12u; r <= 14u; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = XT_A(r);
        }
    }

    uint32_t va_nregs = (mf->is_variadic && mf->va_fixed_gp < 6u) ? (6u - mf->va_fixed_gp) : 0u;
    uint64_t va_save_bytes = (uint64_t)va_nregs * 4u;

    int64_t ra_off = -(int64_t)(va_save_bytes + 4u);
    int64_t fp_off = -(int64_t)(va_save_bytes + 8u);
    uint64_t cur = va_save_bytes + 8u;
    int64_t cs_off[4];
    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
        cur += 4u;
        cs_off[i] = -(int64_t)cur;
    }

    /* 2. Assign negative FP offsets to all local allocas & spill slots. */
    for (uint32_t i = 0u; i < mf->slots.len; ++i) {
        MStackSlot *sl = &mf->slots.data[i];
        uint64_t al = sl->align > 0u ? (uint64_t)sl->align : 4u;
        if (al > 16u) al = 16u;
        uint64_t sz = sl->size > 0u ? sl->size : 1u;
        cur = align_up_u64(cur + sz, al);
        sl->fp_offset = -(int64_t)cur;
    }

    uint64_t outarg_sz  = mf->has_alloca_dyn ? 0u : mf->max_out_args_bytes;
    uint64_t frame_size = align_up_u64(cur + outarg_sz, 16u);
    mf->local_frame_size = frame_size;

    /* 3. Rewrite all blocks: prologue, frame pseudos, epilogue. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            /* sp -= frame_size; save caller fp at sp + (frame_size + fp_off); fp = sp + frame_size */
            emit_add_off(&out, XT_SP, XT_SP, -(int64_t)frame_size, 0u);
            emit_slot_mem(&out, false, XT_FP, XT_SP, (int64_t)frame_size + fp_off, 4u, 0u);
            emit_add_off(&out, XT_FP, XT_SP, (int64_t)frame_size, 0u);
            emit_slot_mem(&out, false, XT_RA, XT_FP, ra_off, 4u, 0u);
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_slot_mem(&out, false, cs_gp[i], XT_FP, cs_off[i], 4u, 0u);
            }
            if (va_nregs > 0u) {
                for (uint32_t k = 0u; k < va_nregs; ++k) {
                    MPReg reg = XT_A(2u + mf->va_fixed_gp + k);
                    int64_t off = -(int64_t)va_save_bytes + (int64_t)(k * 4u);
                    emit_slot_mem(&out, false, reg, XT_FP, off, 4u, 0u);
                }
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg, s = ins.ops[1].u.preg;
                if (d != s) {
                    MInst mv = minst_make(MI_RV32_MV, 4u, loc);
                    mv.op_count = 2u; mv.ops[0] = mop_preg_def(d); mv.ops[1] = mop_preg_use(s);
                    PIR_VEC_PUSH(&out, mv);
                }
            } else if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                emit_slot_mem(&out, true, dst, XT_FP, off, ins.width, loc);
            } else if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                emit_slot_mem(&out, false, src, XT_FP, off, ins.width, loc);
            } else if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + ins.ops[2].u.imm;
                emit_add_off(&out, dst, XT_FP, off, loc);
            } else if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm;
                emit_slot_mem(&out, true, dst, XT_FP, off, ins.width, loc);
            } else if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm;
                emit_slot_mem(&out, false, src, XT_SP, off, ins.width, loc);
            } else if (ins.op == MI_CALL_ADJ_DOWN) {
                int64_t n = ins.ops[0].u.imm;
                if (n > 0) emit_add_off(&out, XT_SP, XT_SP, -n, loc);
            } else if (ins.op == MI_CALL_ADJ_UP) {
                int64_t n = ins.ops[0].u.imm;
                if (n > 0) emit_add_off(&out, XT_SP, XT_SP, n, loc);
            } else if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                int64_t va_off = (mf->va_fixed_gp < 6u)
                                 ? -(int64_t)va_save_bytes
                                 : (int64_t)mf->va_fixed_stack_bytes;
                MPReg tmp = (ap == XT_SCRATCH_GP0) ? XT_SCRATCH_GP1 : XT_SCRATCH_GP0;
                emit_add_off(&out, tmp, XT_FP, va_off, loc);
                emit_slot_mem(&out, false, tmp, ap, 0, 4u, loc);
            } else if (ins.op == MI_RV32_RET) {
                for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                    emit_slot_mem(&out, true, cs_gp[i], XT_FP, cs_off[i], 4u, loc);
                }
                emit_slot_mem(&out, true, XT_RA, XT_FP, ra_off, 4u, loc);
                emit_slot_mem(&out, true, XT_SCRATCH_GP0, XT_FP, fp_off, 4u, loc);
                /* Restore sp = fp (also reclaims any dynamic alloca_dyn) and restore caller fp. */
                MInst rsp = minst_make(MI_RV32_MV, 4u, loc);
                rsp.op_count = 2u; rsp.ops[0] = mop_preg_def(XT_SP); rsp.ops[1] = mop_preg_use(XT_FP);
                PIR_VEC_PUSH(&out, rsp);
                MInst rfp = minst_make(MI_RV32_MV, 4u, loc);
                rfp.op_count = 2u; rfp.ops[0] = mop_preg_def(XT_FP); rfp.ops[1] = mop_preg_use(XT_SCRATCH_GP0);
                PIR_VEC_PUSH(&out, rfp);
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
