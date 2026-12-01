/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * Motorola 68000 / 68040 Frame Lowering.
 *
 * Stack Frame Layout (4-byte SP alignment maintained at every call site):
 *
 *   With FP (%a6):
 *     High addresses:
 *       [caller outgoing stack args]       <-- 8(%a6) + arg_off
 *       [return address (4B)]              <-- 4(%a6)
 *       [saved caller %a6 (4B)]            <-- 0(%a6) (from link.w %a6, #-local_sz)
 *     %a6 (FP) ---------------------------
 *       [local allocas & spill slots]      <-- negative offsets from %a6 (small slots first)
 *       [saved callee GP %d2..%d7]         <-- 4 bytes each (below locals)
 *       [saved callee FP %fp2..%fp7]       <-- 12 bytes each (fmovem.x)
 *       [dynamic alloca_dyn region]
 *       [outgoing stack args at (%sp)]
 *     Low addresses (%sp / %a7)
 *
 *   Without FP (pure leaf with no local slots, calls, alloca_dyn, or varargs):
 *     High addresses:
 *       [caller outgoing stack args]       <-- (4 + saved_bytes)(%sp) + arg_off
 *       [return address (4B)]              <-- saved_bytes(%sp)
 *       [saved callee GP %d2..%d7]         <-- 4 bytes each
 *       [saved callee FP %fp2..%fp7]       <-- 12 bytes each
 *     Low addresses (%sp / %a7)
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static bool m68k_is_fp_preg(MPReg p) {
    return p >= 32u && p < 40u;
}

static void emit_slot_load(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                           uint8_t w, bool is_signed, uint32_t loc) {
    if (m68k_is_fp_preg(dst)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_T2_VLD, (w == 8u) ? 8u : 4u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
    } else {
        MInst ld = minst_make_3(MI_T2_LD, (w <= 4u && w > 0u) ? w : 4u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(off));
        ld.is_signed = is_signed;
        PIR_VEC_PUSH(out, ld);
    }
}

static void emit_slot_store(MInstVec *out, MPReg src, MPReg base, int64_t off, uint8_t w, uint32_t loc) {
    if (m68k_is_fp_preg(src)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_T2_VST, (w == 8u) ? 8u : 4u, loc,
            mop_preg_use(src), mop_preg_use(base), mop_imm(off)));
    } else {
        PIR_VEC_PUSH(out, minst_make_3(MI_T2_ST, (w <= 4u && w > 0u) ? w : 4u, loc,
            mop_preg_use(src), mop_preg_use(base), mop_imm(off)));
    }
}

bool pir_m68k_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;

    /* 1. Scan instructions to record implicit FP scratch usage (MI_T2_FCVT_F2I only;
     *    MI_T2_FCVT_I2F writes directly to dst without any FP scratch) and explicit FP uses. */
    bool has_fp_use = false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_T2_FCVT_F2I) {
                MPReg s = ins->ops[1].u.preg;
                uint32_t tmp_idx = (s == M68K_FP(7u)) ? 6u : 7u;
                mf->used_callee_fp_mask |= (1u << tmp_idx);
            }
            if (ins->op == MI_VA_START || ins->op == MI_LOAD_SLOT ||
                ins->op == MI_STORE_SLOT || ins->op == MI_FRAME_ADDR) {
                has_fp_use = true;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].u.preg == M68K_FP_REG) {
                    has_fp_use = true;
                }
            }
        }
    }

    /* 2. Compute saved callee-saved GP (%d2..%d7) and FP (%fp2..%fp7) masks. */
    uint32_t gp_mask = mf->used_callee_gp_mask & 0x00FCu; /* bits 2..7 => d2..d7 */
    uint32_t fp_mask = mf->used_callee_fp_mask & 0x00FCu; /* bits 2..7 => fp2..fp7 */
    uint64_t gp_saved_bytes = (uint64_t)pir_frame_popcount_u32(gp_mask) * 4u;
    uint64_t fp_saved_bytes = (uint64_t)pir_frame_popcount_u32(fp_mask) * 12u; /* 68040 extended = 12B */
    uint64_t saved_bytes    = gp_saved_bytes + fp_saved_bytes;

    /* 3. Assign negative %a6 offsets to all local allocas & spill slots (small slots first,
     *    directly below 0(%a6) so link.w %a6, #-local_sz allocates them in one instruction). */
    uint64_t cur = 0u;
    pir_frame_layout_slots_neg(mf, &cur, 0, 4u, 4u, 64u);
    uint64_t local_sz = pir_frame_align_up_u64(cur, 4u);
    mf->local_frame_size = local_sz;

    /* 4. Omit FP (%a6) for pure leaves with no local slots, calls, dynamic allocas, or varargs. */
    bool use_fp = (local_sz > 0u || mf->slots.len > 0u || mf->has_calls ||
                   mf->has_alloca_dyn || mf->is_variadic || has_fp_use);
    MPReg frame_base = use_fp ? M68K_FP_REG : M68K_SP;

    /* Offset from frame_base to caller's first outgoing stack argument:
     *   with FP:    0(%a6) = old %a6, 4(%a6) = return PC, 8(%a6) = arg 0.
     *   without FP: saved_bytes(%sp) = return PC, (4 + saved_bytes)(%sp) = arg 0. */
    const int64_t inarg_base = use_fp ? 8 : (4 + (int64_t)saved_bytes);

    /* 5. Rewrite every block: emit prologue in block 0, lower pseudos & epilogues. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            if (use_fp) {
                /* link.w %a6, #-local_sz when local_sz <= 32768 (else link.w #0 + adda.l). */
                int64_t link_disp = (local_sz <= 32768u) ? -(int64_t)local_sz : 0;
                MInst lk = minst_make_1(MI_T2_PUSH, 4u, 0u, mop_imm(link_disp));
                lk.aux_id = 1u;
                PIR_VEC_PUSH(&out, lk);

                if (local_sz > 32768u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, 0u, mop_imm(-(int64_t)local_sz)));
                }
            }
            if (gp_mask != 0u) {
                MInst pg = minst_make_1(MI_T2_PUSH, 4u, 0u, mop_imm((int64_t)gp_mask));
                pg.aux_id = 0u;
                PIR_VEC_PUSH(&out, pg);
            }
            if (fp_mask != 0u) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_T2_VPUSH, 8u, 0u, mop_imm((int64_t)fp_mask)));
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) {
                continue;
            } else if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg;
                MPReg s = ins.ops[1].u.preg;
                if (d != s) {
                    MOpcode op = m68k_is_fp_preg(d) ? MI_T2_VMOV_F : MI_T2_MOV;
                    PIR_VEC_PUSH(&out, minst_make_2(op, m68k_is_fp_preg(d) ? (ins.width == 8u ? 8u : 4u) : 4u, loc,
                        mop_preg_def(d), mop_preg_use(s)));
                }
            } else if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                emit_slot_load(&out, dst, frame_base, off, ins.width, ins.is_signed, loc);
            } else if (ins.op == MI_STORE_SLOT) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                if (ins.ops[0].kind == MOP_IMM) {
                    PIR_VEC_PUSH(&out, minst_make_3(MI_T2_ST, (ins.width <= 4u && ins.width > 0u) ? ins.width : 4u, loc,
                        mop_imm(ins.ops[0].u.imm), mop_preg_use(frame_base), mop_imm(off)));
                } else {
                    emit_slot_store(&out, ins.ops[0].u.preg, frame_base, off, ins.width, loc);
                }
            } else if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                PIR_VEC_PUSH(&out, minst_make_3(MI_T2_ADDI, 4u, loc,
                    mop_preg_def(dst), mop_preg_use(frame_base), mop_imm(off)));
            } else if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = inarg_base + ins.ops[1].u.imm;
                emit_slot_load(&out, dst, frame_base, off, ins.width, ins.is_signed, loc);
            } else if (ins.op == MI_INARG_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = inarg_base + ins.ops[1].u.imm;
                PIR_VEC_PUSH(&out, minst_make_3(MI_T2_ADDI, 4u, loc,
                    mop_preg_def(dst), mop_preg_use(frame_base), mop_imm(off)));
            } else if (ins.op == MI_STORE_OUTARG) {
                int64_t off = ins.ops[1].u.imm;
                if (ins.ops[0].kind == MOP_IMM) {
                    PIR_VEC_PUSH(&out, minst_make_3(MI_T2_ST, (ins.width <= 4u && ins.width > 0u) ? ins.width : 4u, loc,
                        mop_imm(ins.ops[0].u.imm), mop_preg_use(M68K_SP), mop_imm(off)));
                } else {
                    emit_slot_store(&out, ins.ops[0].u.preg, M68K_SP, off, ins.width, loc);
                }
            } else if (ins.op == MI_CALL_ADJ_DOWN) {
                int64_t n = ins.ops[0].u.imm;
                if (n > 0) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, loc, mop_imm(-n)));
                }
            } else if (ins.op == MI_CALL_ADJ_UP) {
                int64_t n = ins.ops[0].u.imm;
                if (n > 0) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, loc, mop_imm(n)));
                }
            } else if (ins.op == MI_VA_START) {
                /* Store pointer to first variadic arg (&inarg[va_fixed_stack_bytes]) into *ap_ptr. */
                MPReg ap = ins.ops[0].u.preg;
                int64_t va_off = inarg_base + (int64_t)mf->va_fixed_stack_bytes;
                /* Use MI_VA_START directly in asm emitter with ap and va_off (avoids clobbering any D reg!). */
                PIR_VEC_PUSH(&out, minst_make_2(MI_VA_START, 4u, loc, mop_preg_use(ap), mop_imm(va_off)));
            } else if (ins.op == MI_T2_RET) {
                if (use_fp && mf->has_alloca_dyn && (gp_mask != 0u || fp_mask != 0u)) {
                    /* Re-anchor %sp right below saved GP/FP regs after dynamic alloca. */
                    PIR_VEC_PUSH(&out, minst_make_3(MI_T2_ADDI, 4u, loc,
                        mop_preg_def(M68K_SP), mop_preg_use(M68K_FP_REG),
                        mop_imm(-(int64_t)(local_sz + saved_bytes))));
                }
                if (fp_mask != 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_VPOP, 8u, loc, mop_imm((int64_t)fp_mask)));
                }
                if (gp_mask != 0u) {
                    MInst pg = minst_make_1(MI_T2_POP, 4u, loc, mop_imm((int64_t)gp_mask));
                    pg.aux_id = 0u;
                    PIR_VEC_PUSH(&out, pg);
                }
                if (use_fp) {
                    /* unlk %a6 restores %sp = %a6 and pops old %a6. */
                    MInst ulk = minst_make_1(MI_T2_POP, 4u, loc, mop_imm(0));
                    ulk.aux_id = 1u;
                    PIR_VEC_PUSH(&out, ulk);
                }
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
