/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Motorola 68000 / 68040 Frame Lowering.
 *
 * Stack Frame Layout (4-byte SP alignment maintained at every call site):
 *
 *   High addresses:
 *     [caller outgoing stack args]       <-- 8(%a6) + arg_off
 *     [return address (4B)]              <-- 4(%a6)
 *     [saved caller %a6 (4B)]            <-- 0(%a6) (from link.w %a6, #0)
 *   %a6 (FP) ---------------------------
 *     [saved callee GP %d2..%d7]         <-- 4 bytes each
 *     [saved callee FP %fp2..%fp7]       <-- 12 bytes each (fmovem.x)
 *     [local allocas & spill slots]      <-- negative offsets from %a6
 *     [dynamic alloca_dyn region]
 *     [outgoing stack args at (%sp)]
 *   Low addresses (%sp / %a7)
 */

#include "backend/backend.h"

#include <stdlib.h>
#include <string.h>

static uint64_t align_up_u64(uint64_t v, uint64_t al) {
    if (al <= 1u) return v;
    return (v + al - 1u) & ~(al - 1u);
}

static uint32_t popcount_u32(uint32_t x) {
    uint32_t c = 0u;
    while (x != 0u) {
        c += (x & 1u);
        x >>= 1u;
    }
    return c;
}

static bool m68k_is_fp_preg(MPReg p) {
    return p >= 32u && p < 40u;
}

static void emit_slot_load(MInstVec *out, MPReg dst, MPReg base, int64_t off, uint8_t w, uint32_t loc) {
    if (m68k_is_fp_preg(dst)) {
        MInst ld = minst_make(MI_T2_VLD, (w == 8u) ? 8u : 4u, loc);
        ld.op_count = 3u;
        ld.ops[0] = mop_preg_def(dst); ld.ops[1] = mop_preg_use(base); ld.ops[2] = mop_imm(off);
        PIR_VEC_PUSH(out, ld);
    } else {
        MInst ld = minst_make(MI_T2_LD, (w <= 4u && w > 0u) ? w : 4u, loc);
        ld.is_signed = false;
        ld.op_count  = 3u;
        ld.ops[0] = mop_preg_def(dst); ld.ops[1] = mop_preg_use(base); ld.ops[2] = mop_imm(off);
        PIR_VEC_PUSH(out, ld);
    }
}

static void emit_slot_store(MInstVec *out, MPReg src, MPReg base, int64_t off, uint8_t w, uint32_t loc) {
    if (m68k_is_fp_preg(src)) {
        MInst st = minst_make(MI_T2_VST, (w == 8u) ? 8u : 4u, loc);
        st.op_count = 3u;
        st.ops[0] = mop_preg_use(src); st.ops[1] = mop_preg_use(base); st.ops[2] = mop_imm(off);
        PIR_VEC_PUSH(out, st);
    } else {
        MInst st = minst_make(MI_T2_ST, (w <= 4u && w > 0u) ? w : 4u, loc);
        st.op_count = 3u;
        st.ops[0] = mop_preg_use(src); st.ops[1] = mop_preg_use(base); st.ops[2] = mop_imm(off);
        PIR_VEC_PUSH(out, st);
    }
}

bool pir_m68k_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;

    /* 1. Scan instructions to record any implicit FP scratch usage (fp6/fp7 for fcvt). */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_T2_FCVT_F2I || ins->op == MI_T2_FCVT_I2F) {
                mf->used_callee_fp_mask |= (1u << 6u) | (1u << 7u);
            }
        }
    }

    /* 2. Compute saved callee-saved GP (%d2..%d7) and FP (%fp2..%fp7) masks. */
    uint32_t gp_mask = mf->used_callee_gp_mask & 0x00FCu; /* bits 2..7 => d2..d7 */
    uint32_t fp_mask = mf->used_callee_fp_mask & 0x00FCu; /* bits 2..7 => fp2..fp7 */
    uint64_t gp_saved_bytes = (uint64_t)popcount_u32(gp_mask) * 4u;
    uint64_t fp_saved_bytes = (uint64_t)popcount_u32(fp_mask) * 12u; /* 68040 extended = 12B */
    uint64_t saved_bytes    = gp_saved_bytes + fp_saved_bytes;

    /* 3. Assign negative %a6 offsets to all local allocas & spill slots below saved regs. */
    uint64_t cur = 0u;
    for (uint32_t i = 0u; i < mf->slots.len; ++i) {
        MStackSlot *sl = &mf->slots.data[i];
        uint64_t al = sl->align > 0u ? (uint64_t)sl->align : 4u;
        if (al > 4u) al = 4u; /* Over-aligned (>4B) allocas are dynamically aligned in lower.c */
        uint64_t sz = sl->size > 0u ? sl->size : 1u;
        cur = align_up_u64(cur + sz, al);
        sl->fp_offset = -(int64_t)(saved_bytes + cur);
    }
    uint64_t local_sz = align_up_u64(cur, 4u);
    mf->local_frame_size = local_sz;

    /* Offset from %a6 (FP) to caller's first outgoing stack argument:
     * 0(%a6) = old %a6, 4(%a6) = return PC, 8(%a6) = arg 0. */
    const int64_t inarg_base = 8;

    /* 4. Rewrite every block: emit prologue in block 0, lower pseudos & epilogues. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            /* link.w %a6, #0 (represented as MI_T2_PUSH with aux_id=1) */
            MInst lk = minst_make(MI_T2_PUSH, 4u, 0u);
            lk.aux_id   = 1u;
            lk.op_count = 1u; lk.ops[0] = mop_imm(0);
            PIR_VEC_PUSH(&out, lk);

            if (gp_mask != 0u) {
                MInst pg = minst_make(MI_T2_PUSH, 4u, 0u);
                pg.aux_id   = 0u;
                pg.op_count = 1u; pg.ops[0] = mop_imm((int64_t)gp_mask);
                PIR_VEC_PUSH(&out, pg);
            }
            if (fp_mask != 0u) {
                MInst vp = minst_make(MI_T2_VPUSH, 8u, 0u);
                vp.op_count = 1u; vp.ops[0] = mop_imm((int64_t)fp_mask);
                PIR_VEC_PUSH(&out, vp);
            }
            if (local_sz > 0u) {
                MInst sp = minst_make(MI_T2_ADJ_SP, 4u, 0u);
                sp.op_count = 1u; sp.ops[0] = mop_imm(-(int64_t)local_sz);
                PIR_VEC_PUSH(&out, sp);
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg;
                MPReg s = ins.ops[1].u.preg;
                if (d != s) {
                    MOpcode op = m68k_is_fp_preg(d) ? MI_T2_VMOV_F : MI_T2_MOV;
                    MInst mv = minst_make(op, m68k_is_fp_preg(d) ? (ins.width == 8u ? 8u : 4u) : 4u, loc);
                    mv.op_count = 2u; mv.ops[0] = mop_preg_def(d); mv.ops[1] = mop_preg_use(s);
                    PIR_VEC_PUSH(&out, mv);
                }
            } else if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                emit_slot_load(&out, dst, M68K_FP_REG, off, ins.width, loc);
            } else if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                emit_slot_store(&out, src, M68K_FP_REG, off, ins.width, loc);
            } else if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + ins.ops[2].u.imm;
                MInst ad = minst_make(MI_T2_ADDI, 4u, loc);
                ad.op_count = 3u;
                ad.ops[0] = mop_preg_def(dst); ad.ops[1] = mop_preg_use(M68K_FP_REG); ad.ops[2] = mop_imm(off);
                PIR_VEC_PUSH(&out, ad);
            } else if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = inarg_base + ins.ops[1].u.imm;
                emit_slot_load(&out, dst, M68K_FP_REG, off, ins.width, loc);
            } else if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm;
                emit_slot_store(&out, src, M68K_SP, off, ins.width, loc);
            } else if (ins.op == MI_CALL_ADJ_DOWN) {
                int64_t n = ins.ops[0].u.imm;
                if (n > 0) {
                    MInst sp = minst_make(MI_T2_ADJ_SP, 4u, loc);
                    sp.op_count = 1u; sp.ops[0] = mop_imm(-n);
                    PIR_VEC_PUSH(&out, sp);
                }
            } else if (ins.op == MI_CALL_ADJ_UP) {
                int64_t n = ins.ops[0].u.imm;
                if (n > 0) {
                    MInst sp = minst_make(MI_T2_ADJ_SP, 4u, loc);
                    sp.op_count = 1u; sp.ops[0] = mop_imm(n);
                    PIR_VEC_PUSH(&out, sp);
                }
            } else if (ins.op == MI_VA_START) {
                /* Store pointer to first variadic arg (&inarg[va_fixed_stack_bytes]) into *ap_ptr. */
                MPReg ap = ins.ops[0].u.preg;
                int64_t va_off = inarg_base + (int64_t)mf->va_fixed_stack_bytes;
                /* Use MI_VA_START directly in asm emitter with ap and va_off (avoids clobbering any D reg!). */
                MInst vs = minst_make(MI_VA_START, 4u, loc);
                vs.op_count = 2u; vs.ops[0] = mop_preg_use(ap); vs.ops[1] = mop_imm(va_off);
                PIR_VEC_PUSH(&out, vs);
            } else if (ins.op == MI_T2_RET) {
                if (local_sz > 0u || mf->has_alloca_dyn) {
                    /* lea -saved_bytes(%a6), %sp */
                    MInst rst = minst_make(MI_T2_ADDI, 4u, loc);
                    rst.op_count = 3u;
                    rst.ops[0] = mop_preg_def(M68K_SP);
                    rst.ops[1] = mop_preg_use(M68K_FP_REG);
                    rst.ops[2] = mop_imm(-(int64_t)saved_bytes);
                    PIR_VEC_PUSH(&out, rst);
                }
                if (fp_mask != 0u) {
                    MInst vp = minst_make(MI_T2_VPOP, 8u, loc);
                    vp.op_count = 1u; vp.ops[0] = mop_imm((int64_t)fp_mask);
                    PIR_VEC_PUSH(&out, vp);
                }
                if (gp_mask != 0u) {
                    MInst pg = minst_make(MI_T2_POP, 4u, loc);
                    pg.aux_id   = 0u;
                    pg.op_count = 1u; pg.ops[0] = mop_imm((int64_t)gp_mask);
                    PIR_VEC_PUSH(&out, pg);
                }
                /* unlk %a6 + rts */
                MInst ulk = minst_make(MI_T2_POP, 4u, loc);
                ulk.aux_id   = 1u;
                ulk.op_count = 1u; ulk.ops[0] = mop_imm(0);
                PIR_VEC_PUSH(&out, ulk);
                PIR_VEC_PUSH(&out, minst_make(MI_T2_RET, 4u, loc));
            } else {
                PIR_VEC_PUSH(&out, ins);
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }

    return true;
}
