/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * ARM Thumb-2 (ARMv7E-M, Cortex-M7 FPv5-D16 / Cortex-M3/M4) Frame Lowering.
 *
 * Stack Frame Layout (8-byte SP alignment maintained at every call site):
 *
 *   High addresses:
 *     [caller outgoing stack args]       <-- r7 + gp_saved_sz + fp_saved_sz + va_save_sz
 *     [va_save: r0..r3 (16B if variadic)]
 *     [saved VFP d8..d15 (8*n_fp bytes)]
 *     [saved GP r4..r11, r7, lr (8B-aligned via pad reg if odd count)]
 *   r7 (FP) ---------------------------- <-- sp right after prologue pushes
 *     [local allocas & spill slots]      <-- negative offsets from r7 (r7 - off)
 *     [dynamic alloca_dyn region]
 *     [outgoing stack args at sp + off]
 *   Low addresses (sp)
 */

#include "backend/backend.h"
#include "backend/isel_common.h"
#include "target/target.h"

#include <stdlib.h>
#include <string.h>

static void emit_add_fp_off(MInstVec *out, MPReg dst, MPReg base, int64_t off, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            PIR_VEC_PUSH(out, minst_make_2(MI_T2_MOV, 4u, loc, mop_preg_def(dst), mop_preg_use(base)));
        }
        return;
    }
    PIR_VEC_PUSH(out, minst_make_3(MI_T2_ADDI, 4u, loc, mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
}

static inline bool t2_preg_is_fp(MPReg r) {
    return r >= 32u && r < 64u;
}

static void emit_slot_load(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                           uint8_t w, bool is_signed, uint32_t loc) {
    if (t2_preg_is_fp(dst)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_T2_VLD, (w == 8u) ? 8u : 4u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
    } else {
        MInst ld = minst_make_3(MI_T2_LD, (w <= 4u && w > 0u) ? w : 4u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(off));
        ld.is_signed = is_signed;
        if (ld.width == 4u && (base == T2_SP || base == T2_FP_REG)) {
            ld.aux_width = ((off & 7) == 0) ? 8u : ((off & 3) == 0) ? 4u : 1u;
        }
        PIR_VEC_PUSH(out, ld);
    }
}

static void emit_slot_store(MInstVec *out, MPReg src, MPReg base, int64_t off, uint8_t w, uint32_t loc) {
    if (t2_preg_is_fp(src)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_T2_VST, (w == 8u) ? 8u : 4u, loc,
            mop_preg_use(src), mop_preg_use(base), mop_imm(off)));
    } else {
        MInst st = minst_make_3(MI_T2_ST, (w <= 4u && w > 0u) ? w : 4u, loc,
            mop_preg_use(src), mop_preg_use(base), mop_imm(off));
        if (st.width == 4u && (base == T2_SP || base == T2_FP_REG)) {
            st.aux_width = ((off & 7) == 0) ? 8u : ((off & 3) == 0) ? 4u : 1u;
        }
        PIR_VEC_PUSH(out, st);
    }
}

bool pir_thumb2_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;

    /* 1. Scan instructions to record any implicit assembler scratch usage (r11, r10, d15).
     *    pick_tmp prefers caller-saved r12 first, so r11 is ONLY clobbered by ops that
     *    unconditionally need 2 temps (ATOMIC_RMW, popcnt, f64 imm) or ops whose operands
     *    already occupy r12 (and r10 only if both r11 and r12 are operands).
     *    Note: Thumb-1 (ARMv6-M) marshals temps via pushed low regs and does not clobber r11. */
    if (mf->target->arch != PIR_ARCH_THUMB1) {
        for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_T2_FCVT_I2F || ins->op == MI_T2_FCVT_F2I ||
                    ins->op == MI_T2_PACK_S2) {
                    if (mf->target->caps.has_hw_fp) {
                        mf->used_callee_fp_mask |= (1u << 15u); /* s30/d15 asm scratch */
                    }
                }
                if (ins->op == MI_T2_ATOMIC_RMW ||
                    (ins->op == MI_T2_BITOP && ins->aux_id == 4u) ||
                    (ins->op == MI_T2_LOAD_IMM_FP && ins->width == 8u)) {
                    mf->used_callee_gp_mask |= (1u << 11u);
                }
                if (mf->target->arch == PIR_ARCH_ARM32 && !pir_arm_has_ldrex_subword(mf->target) &&
                    (ins->op == MI_T2_ATOMIC_RMW || ins->op == MI_T2_ATOMIC_CAS)) {
                    mf->used_callee_gp_mask |= (1u << 10u) | (1u << 11u);
                }
                if (ins->op == MI_T2_ATOMIC_RMW || ins->op == MI_T2_ATOMIC_CAS ||
                    ins->op == MI_T2_BITOP ||
                    ins->op == MI_T2_SWITCH_TBL || ins->op == MI_T2_MUL_WIDE ||
                    (mf->target->arch == PIR_ARCH_ARM32 && !pir_arm_has_sxt_uxt(mf->target) &&
                     (ins->op == MI_T2_MUL || ins->op == MI_T2_MLA)) ||
                    ins->op == MI_VA_START ||
                    (ins->op == MI_T2_SYM_ADDR && ins->op_count >= 2u &&
                     ins->ops[1].kind == MOP_SYM &&
                     ((ins->ops[1].u.sym.is_tls && pir_target_has_native_tls(mf->target)) ||
                      ins->ops[1].u.sym.offset < -32768 || ins->ops[1].u.sym.offset > 32767)) ||
                    ins->op == MI_T2_LD || ins->op == MI_T2_ST ||
                    (mf->target->arch == PIR_ARCH_ARM32 &&
                     (ins->op == MI_T2_LD_IDX || ins->op == MI_T2_ST_IDX)) ||
                    ins->op == MI_T2_VLD || ins->op == MI_T2_VST ||
                    ins->op == MI_LOAD_SLOT || ins->op == MI_STORE_SLOT ||
                    ins->op == MI_LOAD_INARG || ins->op == MI_STORE_OUTARG ||
                    ins->op == MI_FRAME_ADDR ||
                    ins->op == MI_T2_ADDI || ins->op == MI_T2_ANDI ||
                    ins->op == MI_T2_ORI || ins->op == MI_T2_XORI ||
                    ins->op == MI_T2_CMPI_SET || ins->op == MI_T2_BC || ins->op == MI_T2_BCI ||
                    ins->op == MI_T2_TST_BR || ins->op == MI_T2_CMP_SELECT) {
                    bool has_r11 = false, has_r12 = false;
                    for (uint8_t k = 0u; k < ins->op_count; ++k) {
                        if (ins->ops[k].kind == MOP_PREG) {
                            if (ins->ops[k].u.preg == T2_R11) has_r11 = true;
                            if (ins->ops[k].u.preg == T2_R12) has_r12 = true;
                        }
                    }
                    if (has_r12) {
                        mf->used_callee_gp_mask |= (1u << 11u); /* pick_tmp fallback from r12 */
                        if (has_r11 && mf->target->arch != PIR_ARCH_THUMB2) {
                            mf->used_callee_gp_mask |= (1u << 10u); /* pick_tmp 3rd-reg fallback (ARM32) */
                        }
                    }
                }
            }
        }
    } else {
        /* Thumb-1 MI_VA_START lowering uses T2_SCRATCH_GP1 (r11) when ap == T2_SCRATCH_GP0 (r12). */
        for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_VA_START && ins->op_count >= 1u &&
                    ins->ops[0].kind == MOP_PREG && ins->ops[0].u.preg == T2_SCRATCH_GP0) {
                    mf->used_callee_gp_mask |= (1u << 11u);
                }
            }
        }
    }

    /* 2. Decide whether we need frame pointer r7 (FP) or can address locals directly via SP.
     *    When !use_fp, locals sit at positive [sp + static_out .. sp + total_local), unlocking
     *    16-bit Thumb ldr/str [sp, #0..1020] and leaf functions with zero prologue/epilogue! */
    bool use_fp = mf->has_alloca_dyn || mf->is_variadic;
    if (mf->target->arch == PIR_ARCH_THUMB1 && (mf->used_callee_gp_mask & 0x0F00u) != 0u) {
        /* Thumb-1 MI_T2_PUSH/POP uses r7 to stage high regs r8..r11; ensure r7 is pushed/popped
         * without forcing a frame pointer (r7 stays allocatable when !use_fp). */
        mf->used_callee_gp_mask |= (1u << 7u);
    }

    /* 3. Assign offsets to all referenced local allocas & spill slots (small slots first!). */
    uint8_t *slot_used = mf->slots.len ? (uint8_t *)calloc(mf->slots.len, sizeof(uint8_t)) : NULL;
    if (mf->slots.len && !slot_used) abort();
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_SLOT && ins->ops[k].u.slot_id < mf->slots.len) {
                    slot_used[ins->ops[k].u.slot_id] = 1u;
                }
            }
        }
    }

    uint64_t static_out = use_fp ? 0u : pir_frame_align_up_u64(mf->max_out_args_bytes, 8u);
    uint64_t total_local = 0u;
    if (use_fp) {
        uint64_t cur = 0u;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t i = 0u; i < mf->slots.len; ++i) {
                if (slot_used && !slot_used[i]) continue;
                MStackSlot *sl = &mf->slots.data[i];
                uint64_t sz = sl->size > 0u ? sl->size : 1u;
                if ((pass == 0u) != (sz <= 64u)) continue;
                uint64_t al = sl->align > 0u ? (uint64_t)sl->align : 4u;
                if (al > 8u) al = 8u;
                cur = pir_frame_align_up_u64(cur + sz, al);
                sl->fp_offset = -(int64_t)cur;
            }
        }
        total_local = pir_frame_align_up_u64(cur, 8u);
    } else {
        /* Layout ascending from static_out with small slots closest to sp for 16-bit ldr/str! */
        uint64_t pos = static_out;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t i = 0u; i < mf->slots.len; ++i) {
                if (slot_used && !slot_used[i]) continue;
                MStackSlot *sl = &mf->slots.data[i];
                uint64_t sz = sl->size > 0u ? sl->size : 1u;
                if ((pass == 0u) != (sz <= 64u)) continue;
                uint64_t al = sl->align > 0u ? (uint64_t)sl->align : 4u;
                if (al > 8u) al = 8u;
                pos = pir_frame_align_up_u64(pos, al);
                sl->fp_offset = (int64_t)pos;
                pos += sz;
            }
        }
        total_local = pir_frame_align_up_u64(pos, 8u);
    }
    free(slot_used);
    mf->local_frame_size = total_local;

    /* 4. Compute saved VFP range (d8..d15) and saved GP mask. */
    uint32_t fp_mask = mf->target->caps.has_hw_fp ? (mf->used_callee_fp_mask & 0xFF00u) : 0u;
    uint32_t fp_first = 0u, fp_cnt = 0u;
    if (fp_mask != 0u) {
        uint32_t lo = 8u, hi = 15u;
        while (lo <= 15u && ((fp_mask & (1u << lo)) == 0u)) lo++;
        while (hi >= lo  && ((fp_mask & (1u << hi)) == 0u)) hi--;
        fp_first = lo;
        fp_cnt   = (hi - lo) + 1u;
    }
    uint64_t fp_saved_bytes = (uint64_t)fp_cnt * 8u;

    bool is_t2 = (mf->target->arch == PIR_ARCH_THUMB2);
    bool is_t1 = (mf->target->arch == PIR_ARCH_THUMB1);
    bool can_reclaim_r7_lr = is_t2 || (mf->target->arch == PIR_ARCH_ARM32);
    bool can_reclaim_r7    = can_reclaim_r7_lr || is_t1;
    bool need_lr = mf->has_calls || use_fp ||
                   (can_reclaim_r7_lr && (mf->used_callee_gp_mask & (1u << 14u)) != 0u);
    uint32_t gp_mask = (mf->used_callee_gp_mask & (can_reclaim_r7 ? 0x0FF0u : 0x0F70u)) |
                       (use_fp ? (1u << 7u) : 0u) |
                       (need_lr ? (1u << 14u) : 0u);
    uint64_t gp_pad_bytes = 0u;
    if (gp_mask != 0u && (pir_frame_popcount_u32(gp_mask) & 1u) != 0u) {
        /* Keep stack 8-byte aligned by including one extra non-return reg (r4..r7 preferred
         * so push/pop stays 16-bit!). On ARM32/Thumb-2, r12 is always a safe caller-saved pad
         * reg so r3 is never clobbered. On Thumb-1, never pick r3 if it may hold a return value
         * (e.g. i128 / multi-ret); fall back to an explicit 4-byte SP pad instead. */
        static const uint32_t PAD_CANDS_ARM_T2[] = { 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u, 12u };
        static const uint32_t PAD_CANDS_T1[]     = { 4u, 5u, 6u, 7u, 8u, 9u, 10u, 11u };
        const uint32_t *cands = is_t1 ? PAD_CANDS_T1 : PAD_CANDS_ARM_T2;
        size_t ncands = is_t1 ? (sizeof(PAD_CANDS_T1) / sizeof(PAD_CANDS_T1[0]))
                              : (sizeof(PAD_CANDS_ARM_T2) / sizeof(PAD_CANDS_ARM_T2[0]));
        bool padded = false;
        for (size_t k = 0u; k < ncands; ++k) {
            if ((gp_mask & (1u << cands[k])) == 0u) {
                gp_mask |= (1u << cands[k]);
                padded = true;
                break;
            }
        }
        if (!padded) {
            bool r3_may_be_ret = (!mf->pir_fn || mf->pir_fn->ret_count >= 2u ||
                                  mf->pir_fn->cabi_ret.kind != PIR_CABI_RET_NONE ||
                                  mf->pir_fn->ret_type.kind != PIR_TYPE_SCALAR ||
                                  mf->pir_fn->ret_type.u.scalar == PIR_SCALAR_I128);
            if (!r3_may_be_ret) {
                gp_mask |= (1u << 3u);
            } else {
                gp_pad_bytes = 4u;
            }
        }
    }
    uint64_t gp_saved_bytes = (uint64_t)pir_frame_popcount_u32(gp_mask) * 4u + gp_pad_bytes;
    uint64_t va_save_bytes  = mf->is_variadic ? 16u : 0u;

    /* Offset from frame_base (r7 if use_fp, else sp) to caller's first outgoing stack argument. */
    MPReg   frame_base = use_fp ? T2_FP_REG : T2_SP;
    int64_t inarg_base = (int64_t)((use_fp ? 0u : total_local) + gp_saved_bytes + fp_saved_bytes + va_save_bytes);

    /* 5. Rewrite every block: emit prologue in block 0, lower pseudos & epilogues. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            if (mf->is_variadic) {
                /* Save r0..r3 right below caller stack args for contiguous va_list. */
                MInst pva = minst_make(MI_T2_PUSH, 4u, 0u);
                pva.op_count = 1u; pva.ops[0] = mop_imm(0x000Fu); /* {r0, r1, r2, r3} */
                PIR_VEC_PUSH(&out, pva);
                if (fp_cnt > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_2(MI_T2_VPUSH, 8u, 0u,
                        mop_imm((int64_t)fp_first), mop_imm((int64_t)fp_cnt)));
                }
                if (gp_mask != 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_PUSH, 4u, 0u, mop_imm((int64_t)gp_mask)));
                }
            } else {
                /* Push GP before VFP so epilogue can vpop then single-inst pop {..., pc}! */
                if (gp_mask != 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_PUSH, 4u, 0u, mop_imm((int64_t)gp_mask)));
                }
                if (fp_cnt > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_2(MI_T2_VPUSH, 8u, 0u,
                        mop_imm((int64_t)fp_first), mop_imm((int64_t)fp_cnt)));
                }
            }
            if (gp_pad_bytes > 0u) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, 0u, mop_imm(-(int64_t)gp_pad_bytes)));
            }
            if (use_fp) {
                PIR_VEC_PUSH(&out, minst_make_2(MI_T2_MOV, 4u, 0u,
                    mop_preg_def(T2_FP_REG), mop_preg_use(T2_SP)));
            }
            if (total_local > 0u) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, 0u, mop_imm(-(int64_t)total_local)));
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
                    if (t2_preg_is_fp(d)) {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_T2_VMOV_F, ins.width == 8u ? 8u : 4u, loc,
                            mop_preg_def(d), mop_preg_use(s)));
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_T2_MOV, 4u, loc, mop_preg_def(d), mop_preg_use(s)));
                    }
                }
            } else if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                uint32_t o0 = out.len;
                emit_slot_load(&out, dst, frame_base, off, ins.width, ins.is_signed, loc);
                if (ins.is_volatile) {
                    for (uint32_t k = o0; k < out.len; ++k) out.data[k].is_volatile = true;
                }
            } else if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                uint32_t o0 = out.len;
                emit_slot_store(&out, src, frame_base, off, ins.width, loc);
                if (ins.is_volatile) {
                    for (uint32_t k = o0; k < out.len; ++k) out.data[k].is_volatile = true;
                }
            } else if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                emit_add_fp_off(&out, dst, frame_base, off, loc);
            } else if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = inarg_base + ins.ops[1].u.imm;
                emit_slot_load(&out, dst, frame_base, off, ins.width, false, loc);
            } else if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm;
                emit_slot_store(&out, src, T2_SP, off, ins.width, loc);
            } else if (ins.op == MI_CALL_ADJ_DOWN) {
                if (use_fp) {
                    int64_t n = ins.ops[0].u.imm;
                    if (n > 0) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, loc, mop_imm(-n)));
                    }
                }
            } else if (ins.op == MI_CALL_ADJ_UP) {
                if (use_fp) {
                    int64_t n = ins.ops[0].u.imm;
                    if (n > 0) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, loc, mop_imm(n)));
                    }
                }
            } else if (ins.op == MI_VA_START) {
                /* Store pointer to first variadic arg into *ap_ptr. */
                MPReg ap = ins.ops[0].u.preg;
                int64_t va_off = (int64_t)(gp_saved_bytes + fp_saved_bytes) +
                                 ((mf->va_fixed_gp < 4u)
                                  ? (int64_t)(mf->va_fixed_gp * 4u)
                                  : (int64_t)(16u + mf->va_fixed_stack_bytes));
                MPReg tmp = (ap == T2_SCRATCH_GP0) ? T2_SCRATCH_GP1 : T2_SCRATCH_GP0;
                emit_add_fp_off(&out, tmp, T2_FP_REG, va_off, loc);
                emit_slot_store(&out, tmp, ap, 0, 4u, loc);
            } else if (ins.op == MI_T2_RET) {
                if (use_fp) {
                    if (total_local > 0u || mf->has_alloca_dyn) {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_T2_MOV, 4u, loc,
                            mop_preg_def(T2_SP), mop_preg_use(T2_FP_REG)));
                    }
                } else if (total_local > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, loc, mop_imm((int64_t)total_local)));
                }
                if (gp_pad_bytes > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, loc, mop_imm((int64_t)gp_pad_bytes)));
                }
                if (mf->is_variadic) {
                    if (gp_mask != 0u) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_T2_POP, 4u, loc, mop_imm((int64_t)gp_mask)));
                    }
                    if (fp_cnt > 0u) {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_T2_VPOP, 8u, loc,
                            mop_imm((int64_t)fp_first), mop_imm((int64_t)fp_cnt)));
                    }
                    PIR_VEC_PUSH(&out, minst_make_1(MI_T2_ADJ_SP, 4u, loc, mop_imm(16)));
                    PIR_VEC_PUSH(&out, ins); /* emits bx lr */
                } else {
                    if (fp_cnt > 0u) {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_T2_VPOP, 8u, loc,
                            mop_imm((int64_t)fp_first), mop_imm((int64_t)fp_cnt)));
                    }
                    if (need_lr) {
                        if (mf->target->arm_isa == PIR_ARM_ISA_V4T) {
                            /* ARMv4T pop {..., pc} does not interwork; use pop {..., lr}; bx lr. */
                            PIR_VEC_PUSH(&out, minst_make_1(MI_T2_POP, 4u, loc, mop_imm((int64_t)gp_mask)));
                            PIR_VEC_PUSH(&out, ins); /* emits bx lr */
                        } else {
                            /* Fast single-instruction return: pop {..., pc}! */
                            uint32_t ret_mask = (gp_mask & ~(1u << 14u)) | (1u << 15u);
                            PIR_VEC_PUSH(&out, minst_make_1(MI_T2_POP, 4u, loc, mop_imm((int64_t)ret_mask)));
                        }
                    } else {
                        if (gp_mask != 0u) {
                            PIR_VEC_PUSH(&out, minst_make_1(MI_T2_POP, 4u, loc, mop_imm((int64_t)gp_mask)));
                        }
                        PIR_VEC_PUSH(&out, ins); /* emits bx lr */
                    }
                }
            } else {
                PIR_VEC_PUSH(&out, ins);
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }

    return true;
}
