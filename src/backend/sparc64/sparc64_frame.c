/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * SPARC 64-bit Big-Endian (SPARCv9) Frame Lowering.
 *
 * Stack Frame Layout (SPARCv9 STACK_BIAS = +2047; `%sp + 2047` is 16-byte aligned):
 *
 *   High addresses (caller frame, addressed via %fp / %i6):
 *     [caller overflow args (slot 6+)]   <-- [%fp + 2047 + 176 + (s-6)*8] = [%fp + 2223 + ...]
 *     [callee arg home area (%i0..%i5)]  <-- [%fp + 2047 + 128 .. 175]    = [%fp + 2175 .. 2215]
 *     [caller window save area (128B)]   <-- [%fp + 2047 + 0   .. 127]    = [%fp + 2047 .. 2167]
 *   %fp + 2047 ------------------------- <-- old (%sp + 2047) before `save`
 *     [dedicated 8B GP<->FP conv slot]   <-- [%fp + 2039]  (%fp + 2047 - 8)
 *     [local allocas & spill slots]      <-- [%fp + 2047 - cur]
 *     [dynamic alloca_dyn region]
 *     [outgoing overflow args (slot 6+)] <-- [%sp + 2223 + (s-6)*8]
 *     [callee arg home area (48B)]       <-- [%sp + 2175 .. 2215]
 *     [register window save area (128B)] <-- [%sp + 2047 .. 2167]
 *   Low addresses (%sp + 2047)
 */

#include "backend/backend.h"

#include <stdlib.h>
#include <string.h>

#define SPARC64_STACK_BIAS 2047

static uint64_t align_up_u64(uint64_t v, uint64_t al) {
    if (al <= 1u) return v;
    return (v + al - 1u) & ~(al - 1u);
}

static bool sparc64_is_fp_preg(MPReg p) {
    return p >= 32u && p < 64u;
}

static void emit_slot_load(MInstVec *out, MPReg dst, MPReg base, int64_t off, uint8_t w, uint32_t loc) {
    if (sparc64_is_fp_preg(dst)) {
        MInst ld = minst_make(MI_T2_VLD, (w == 8u) ? 8u : 4u, loc);
        ld.op_count = 3u;
        ld.ops[0] = mop_preg_def(dst); ld.ops[1] = mop_preg_use(base); ld.ops[2] = mop_imm(off);
        PIR_VEC_PUSH(out, ld);
    } else {
        uint8_t lw = (w == 1u || w == 2u || w == 4u || w == 8u) ? w : 8u;
        MInst ld = minst_make(MI_T2_LD, lw, loc);
        ld.is_signed = false;
        ld.op_count  = 3u;
        ld.ops[0] = mop_preg_def(dst); ld.ops[1] = mop_preg_use(base); ld.ops[2] = mop_imm(off);
        PIR_VEC_PUSH(out, ld);
    }
}

static void emit_slot_store(MInstVec *out, MPReg src, MPReg base, int64_t off, uint8_t w, uint32_t loc) {
    if (sparc64_is_fp_preg(src)) {
        MInst st = minst_make(MI_T2_VST, (w == 8u) ? 8u : 4u, loc);
        st.op_count = 3u;
        st.ops[0] = mop_preg_use(src); st.ops[1] = mop_preg_use(base); st.ops[2] = mop_imm(off);
        PIR_VEC_PUSH(out, st);
    } else {
        uint8_t sw = (w == 1u || w == 2u || w == 4u || w == 8u) ? w : 8u;
        MInst st = minst_make(MI_T2_ST, sw, loc);
        st.op_count = 3u;
        st.ops[0] = mop_preg_use(src); st.ops[1] = mop_preg_use(base); st.ops[2] = mop_imm(off);
        PIR_VEC_PUSH(out, st);
    }
}

bool pir_sparc64_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;

    /* 1. Reserve [%fp + 2039] (%fp + 2047 - 8) for 8-byte GP<->FP conversion scratch slot;
     *    assign local allocas & spill slots below it (maintaining up to 16B alignment). */
    uint64_t cur = 8u;
    for (uint32_t i = 0u; i < mf->slots.len; ++i) {
        MStackSlot *sl = &mf->slots.data[i];
        uint64_t al = sl->align > 0u ? (uint64_t)sl->align : 8u;
        if (al > 16u) al = 16u; /* >16B over-aligned allocas are dynamically aligned in lower.c */
        uint64_t sz = sl->size > 0u ? sl->size : 1u;
        cur = align_up_u64(cur + sz, al);
        sl->fp_offset = (int64_t)SPARC64_STACK_BIAS - (int64_t)cur;
    }
    uint64_t local_sz = align_up_u64(cur, 16u);
    uint64_t out_area = align_up_u64(176u + mf->max_out_args_bytes, 16u);
    if (out_area < 176u) out_area = 176u;
    uint64_t frame_sz = align_up_u64(out_area + local_sz, 16u);
    mf->local_frame_size = frame_sz;

    /* Incoming args base: [%fp + 2047 + 128] = [%fp + 2175] = slot 0 (%i0 home),
     * [%fp + 2223] = slot 6 (first stack overflow arg). */
    const int64_t inarg_base  = (int64_t)SPARC64_STACK_BIAS + 128;
    const int64_t outarg_base = (int64_t)SPARC64_STACK_BIAS + 176;

    /* 2. Rewrite every block: emit `save` prologue (+ variadic %i0..%i5 homing) in block 0. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            MInst sv = minst_make(MI_T2_PUSH, 8u, 0u);
            sv.aux_id   = 1u;
            sv.op_count = 1u; sv.ops[0] = mop_imm(-(int64_t)frame_sz);
            PIR_VEC_PUSH(&out, sv);

            if (mf->is_variadic) {
                /* Home %i0..%i5 into caller-reserved [%fp+2175 .. %fp+2215] for flat va_list. */
                for (uint32_t r = 0u; r < 6u; ++r) {
                    emit_slot_store(&out, SPARC_I(r), SPARC_FP_REG, inarg_base + (int64_t)(r * 8u), 8u, 0u);
                }
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg;
                MPReg s = ins.ops[1].u.preg;
                if (d != s) {
                    MOpcode op = sparc64_is_fp_preg(d) ? MI_T2_VMOV_F : MI_T2_MOV;
                    MInst mv = minst_make(op, sparc64_is_fp_preg(d) ? (ins.width == 8u ? 8u : 4u) : 8u, loc);
                    mv.op_count = 2u; mv.ops[0] = mop_preg_def(d); mv.ops[1] = mop_preg_use(s);
                    PIR_VEC_PUSH(&out, mv);
                }
            } else if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                emit_slot_load(&out, dst, SPARC_FP_REG, off, ins.width, loc);
            } else if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                emit_slot_store(&out, src, SPARC_FP_REG, off, ins.width, loc);
            } else if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + ins.ops[2].u.imm;
                MInst ad = minst_make(MI_T2_ADDI, 8u, loc);
                ad.op_count = 3u;
                ad.ops[0] = mop_preg_def(dst); ad.ops[1] = mop_preg_use(SPARC_FP_REG); ad.ops[2] = mop_imm(off);
                PIR_VEC_PUSH(&out, ad);
            } else if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = inarg_base + ins.ops[1].u.imm;
                emit_slot_load(&out, dst, SPARC_FP_REG, off, ins.width, loc);
            } else if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = outarg_base + ins.ops[1].u.imm;
                emit_slot_store(&out, src, SPARC_SP, off, ins.width, loc);
            } else if (ins.op == MI_T2_ADJ_SP && ins.op_count == 3u) {
                /* Dynamic alloca: return true un-biased ptr = %sp + 2047 + out_area. */
                ins.aux_id = (uint32_t)(SPARC64_STACK_BIAS + out_area);
                PIR_VEC_PUSH(&out, ins);
            } else if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                int64_t va_off = inarg_base + (int64_t)mf->va_fixed_stack_bytes;
                MInst vs = minst_make(MI_VA_START, 8u, loc);
                vs.op_count = 2u; vs.ops[0] = mop_preg_use(ap); vs.ops[1] = mop_imm(va_off);
                PIR_VEC_PUSH(&out, vs);
            } else {
                PIR_VEC_PUSH(&out, ins);
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }

    return true;
}
