/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Xtensa Call0 ABI Frame Layout & Prologue/Epilogue Lowering.
 *
 * All static frame accesses use NON-NEGATIVE offsets from frame_base so Xtensa
 * l8ui/l16ui/l16si/l32i/s8i/s16i/s32i (unsigned aligned immediates) emit single
 * instructions without base-address materialization:
 *   - !has_alloca_dyn: frame_base = a1 (SP), a15 is NOT saved/used.
 *   -  has_alloca_dyn: frame_base = a15 (FP = a1 right after static frame alloc);
 *                      dynamic alloca_dyn grows a1 below a15, while all static
 *                      slots, saves, and incoming args stay at non-negative offsets
 *                      from a15.
 *   - Leaf functions (!has_calls): a0 (RA) is NOT saved; functions needing no
 *     stack space omit prologue/epilogue completely.
 *
 * Frame layout (low addresses -> high addresses, sp 16-byte aligned at calls):
 *   frame_base (a1 or a15) -------------
 *     [outgoing stack args]              <-- sp + 0 .. sp + static_out - 1 (!has_alloca_dyn)
 *     [saved a15 (if has_alloca_dyn)]    <-- base + fp_off (0)
 *     [saved a0 (if has_calls)]          <-- base + ra_off
 *     [saved a12..a14 (used subset)]     <-- base + cs_off[i]
 *     [small allocas & spill slots <=64] <-- base + slot.fp_offset (lowest offsets!)
 *     [large allocas >64]                <-- base + slot.fp_offset
 *     [va_save: a[va_fixed_gp]..a7]      <-- base + total_frame - va_save_bytes .. total_frame - 4
 *   caller_sp (base + total_frame) -----
 *     [caller outgoing stack args]       <-- base + total_frame + inarg_off
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static void emit_add_off(MInstVec *out, MPReg dst, MPReg base, int64_t off, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            PIR_VEC_PUSH(out, minst_make_2(MI_RV32_MV, 4u, loc, mop_preg_def(dst), mop_preg_use(base)));
        }
        return;
    }
    PIR_VEC_PUSH(out, minst_make_3(MI_RV32_ADDI, 4u, loc,
        mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
}

static void emit_slot_mem(MInstVec *out, bool is_load, MPReg reg, MPReg base,
                          int64_t off, uint8_t width, bool is_signed, uint32_t loc) {
    MInst m = minst_make(is_load ? MI_RV32_LD : MI_RV32_ST,
                         (width > 0u && width <= 4u) ? width : 4u, loc);
    m.is_signed = is_load ? is_signed : false;
    m.op_count  = 3u;
    m.ops[0] = is_load ? mop_preg_def(reg) : mop_preg_use(reg);
    m.ops[1] = mop_preg_use(base);
    m.ops[2] = mop_imm(off);
    PIR_VEC_PUSH(out, m);
}

static void xt_layout_slots_pos(MFunc *mf, uint64_t *cur_off,
                                uint32_t min_align, uint32_t max_align,
                                uint64_t small_first_bytes) {
    uint64_t cur = *cur_off;
    uint32_t npass = (small_first_bytes > 0u) ? 2u : 1u;
    for (uint32_t pass = 0u; pass < npass; ++pass) {
        for (uint32_t i = 0u; i < mf->slots.len; ++i) {
            MStackSlot *sl = &mf->slots.data[i];
            uint64_t sz = sl->size > 0u ? sl->size : 1u;
            if (small_first_bytes > 0u && ((pass == 0u) != (sz <= small_first_bytes))) {
                continue;
            }
            uint64_t al = (sl->align > min_align) ? (uint64_t)sl->align : (uint64_t)min_align;
            if (max_align > 0u && al > (uint64_t)max_align) al = (uint64_t)max_align;
            cur = pir_frame_align_up_u64(cur, al);
            sl->fp_offset = (int64_t)cur;
            cur += sz;
        }
    }
    *cur_off = cur;
}

bool pir_xtensa_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    /* 1. Collect used callee-saved GP registers (a12..a14). */
    MPReg cs_gp[4];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = 12u; r <= 14u; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = XT_A(r);
        }
    }

    uint32_t va_nregs = (mf->is_variadic && mf->va_fixed_gp < 6u) ? (6u - mf->va_fixed_gp) : 0u;
    uint64_t va_save_bytes = (uint64_t)va_nregs * 4u;

    bool save_ra    = mf->has_calls;
    bool use_fp     = mf->has_alloca_dyn;
    uint64_t static_out = mf->has_alloca_dyn ? 0u : mf->max_out_args_bytes;
    bool need_frame = save_ra || use_fp || va_save_bytes > 0u ||
                      mf->slots.len > 0u || n_cs_gp > 0u || static_out > 0u;

    int64_t fp_off = 0, ra_off = 0;
    int64_t cs_off[4];
    uint64_t cur = static_out;

    if (need_frame) {
        if (use_fp) {
            fp_off = (int64_t)cur;
            cur += 4u;
        }
        if (save_ra) {
            ra_off = (int64_t)cur;
            cur += 4u;
        }
        for (uint32_t i = 0u; i < n_cs_gp; ++i) {
            cs_off[i] = (int64_t)cur;
            cur += 4u;
        }
        /* 2. Assign small-first non-negative offsets to all local allocas & spill slots. */
        xt_layout_slots_pos(mf, &cur, 4u, 16u, 64u);
        cur = pir_frame_align_up_u64(cur, 4u);
    }

    uint64_t total_frame = need_frame ? pir_frame_align_up_u64(cur + va_save_bytes, 16u) : 0u;
    uint64_t va_save_off = (va_save_bytes > 0u) ? (total_frame - va_save_bytes) : total_frame;
    mf->local_frame_size = total_frame;

    MPReg frame_base = use_fp ? XT_FP : XT_SP;

    /* 3. Rewrite all blocks: prologue, frame pseudos, epilogue. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u && need_frame) {
            emit_add_off(&out, XT_SP, XT_SP, -(int64_t)total_frame, 0u);
            if (use_fp) {
                emit_slot_mem(&out, false, XT_FP, XT_SP, fp_off, 4u, false, 0u);
                PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, 0u,
                    mop_preg_def(XT_FP), mop_preg_use(XT_SP)));
            }
            if (save_ra) {
                emit_slot_mem(&out, false, XT_RA, frame_base, ra_off, 4u, false, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_slot_mem(&out, false, cs_gp[i], frame_base, cs_off[i], 4u, false, 0u);
            }
            if (va_nregs > 0u) {
                for (uint32_t k = 0u; k < va_nregs; ++k) {
                    MPReg reg = XT_A(2u + mf->va_fixed_gp + k);
                    int64_t off = (int64_t)va_save_off + (int64_t)(k * 4u);
                    emit_slot_mem(&out, false, reg, frame_base, off, 4u, false, 0u);
                }
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) {
                continue;
            } else if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg, s = ins.ops[1].u.preg;
                if (d != s) {
                    PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, loc, mop_preg_def(d), mop_preg_use(s)));
                }
            } else if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                emit_slot_mem(&out, true, dst, frame_base, off, ins.width, ins.is_signed, loc);
            } else if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                emit_slot_mem(&out, false, src, frame_base, off, ins.width, false, loc);
            } else if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                emit_add_off(&out, dst, frame_base, off, loc);
            } else if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = (int64_t)total_frame + ins.ops[1].u.imm;
                emit_slot_mem(&out, true, dst, frame_base, off, ins.width, false, loc);
            } else if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm;
                emit_slot_mem(&out, false, src, XT_SP, off, ins.width, false, loc);
            } else if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn) {
                    int64_t n = ins.ops[0].u.imm;
                    if (n > 0) emit_add_off(&out, XT_SP, XT_SP, -n, loc);
                }
            } else if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) {
                    int64_t n = ins.ops[0].u.imm;
                    if (n > 0) emit_add_off(&out, XT_SP, XT_SP, n, loc);
                }
            } else if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                int64_t va_off = (mf->va_fixed_gp < 6u)
                                 ? (int64_t)va_save_off
                                 : ((int64_t)total_frame + (int64_t)mf->va_fixed_stack_bytes);
                MPReg tmp = (ap == XT_SCRATCH_GP0) ? XT_SCRATCH_GP1 : XT_SCRATCH_GP0;
                emit_add_off(&out, tmp, frame_base, va_off, loc);
                emit_slot_mem(&out, false, tmp, ap, 0, 4u, false, loc);
            } else if (ins.op == MI_RV32_RET) {
                if (need_frame) {
                    if (use_fp) {
                        /* Reclaim any dynamic alloca_dyn so a1 points to static frame bottom. */
                        PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, loc,
                            mop_preg_def(XT_SP), mop_preg_use(XT_FP)));
                    }
                    for (uint32_t i = n_cs_gp; i > 0u; --i) {
                        emit_slot_mem(&out, true, cs_gp[i - 1u], XT_SP, cs_off[i - 1u], 4u, false, loc);
                    }
                    if (save_ra) {
                        emit_slot_mem(&out, true, XT_RA, XT_SP, ra_off, 4u, false, loc);
                    }
                    if (use_fp) {
                        emit_slot_mem(&out, true, XT_FP, XT_SP, fp_off, 4u, false, loc);
                    }
                    emit_add_off(&out, XT_SP, XT_SP, (int64_t)total_frame, loc);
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
