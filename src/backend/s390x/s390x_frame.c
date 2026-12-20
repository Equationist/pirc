/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * IBM s390x (SystemZ z13, 64-bit Big-Endian) Frame Lowering.
 *
 * Standard z/Architecture ELF ABI Stack Frame Layout (16-byte aligned %r15):
 *
 *   High addresses (caller's frame, addressed via %r11 = caller_sp):
 *     [caller overflow args]           <-- 160(%r11) + off
 *     [caller RSA %f0,%f2,%f4,%f6]     <-- 128(%r11) .. 159(%r11) (variadic FP save)
 *     [caller RSA %r6..%r15]           <-- 48(%r11)  .. 127(%r11) (saved by stmg)
 *     [caller RSA %r2..%r5]            <-- 16(%r11)  .. 47(%r11)  (variadic GP save)
 *     [caller backchain]               <-- 0(%r11)
 *   %r11 ------------------------------ <-- old %r15 at function entry
 *     [callee-saved FPRs %f8..%f15]    <-- -8(%r11), -16(%r11), ...
 *     [local allocas & spill slots]    <-- -cur(%r11)
 *     [dynamic alloca_dyn region]
 *     [outgoing overflow args]         <-- 160(%r15) + off
 *     [callee 160B reg save area]      <-- 0(%r15) .. 159(%r15) (0(%r15) = %r11 backchain)
 *   Low addresses (%r15)
 */

#include "backend/backend.h"
#include "backend/isel_common.h"
#include "backend/s390x/s390x_common.h"

#include <stdlib.h>
#include <string.h>

static void emit_slot_load(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                           uint8_t w, bool is_signed, uint32_t loc) {
    if (s390_is_fp_preg(dst)) {
        if (w == 16u) {
            MInst ld = minst_make_3(MI_VEC_LD, 16u, loc,
                mop_preg_def(dst), mop_preg_use(base), mop_imm(off));
            ld.arr = MARR_16B;
            PIR_VEC_PUSH(out, ld);
        } else {
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_VLD, (w == 8u) ? 8u : 4u, loc,
                mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
        }
    } else {
        uint8_t lw = (w == 1u || w == 2u || w == 4u || w == 8u) ? w : 8u;
        MInst ld = minst_make_3(MI_T2_LD, lw, loc, mop_preg_def(dst), mop_preg_use(base), mop_imm(off));
        ld.is_signed = is_signed;
        PIR_VEC_PUSH(out, ld);
    }
}

static void emit_slot_store(MInstVec *out, MPReg src, MPReg base, int64_t off, uint8_t w, uint32_t loc) {
    if (s390_is_fp_preg(src)) {
        if (w == 16u) {
            MInst st = minst_make_3(MI_VEC_ST, 16u, loc,
                mop_preg_use(src), mop_preg_use(base), mop_imm(off));
            st.arr = MARR_16B;
            PIR_VEC_PUSH(out, st);
        } else {
            PIR_VEC_PUSH(out, minst_make_3(MI_T2_VST, (w == 8u) ? 8u : 4u, loc,
                mop_preg_use(src), mop_preg_use(base), mop_imm(off)));
        }
    } else {
        uint8_t sw = (w == 1u || w == 2u || w == 4u || w == 8u) ? w : 8u;
        PIR_VEC_PUSH(out, minst_make_3(MI_T2_ST, sw, loc,
            mop_preg_use(src), mop_preg_use(base), mop_imm(off)));
    }
}

static bool s390x_is_pure_def(const MInst *ins) {
    if (ins->op_count > 0u && ins->ops[0].kind == MOP_PREG && ins->ops[0].u.preg == S390_SP) {
        return false;
    }
    switch ((int)ins->op) {
        case MI_T2_LI:
        case MI_T2_MOV:
        case MI_T2_EXT:
        case MI_T2_ADD:
        case MI_T2_ADDI:
        case MI_T2_SUB:
        case MI_T2_AND:
        case MI_T2_ANDI:
        case MI_T2_OR:
        case MI_T2_ORI:
        case MI_T2_XOR:
        case MI_T2_XORI:
        case MI_T2_SHL:
        case MI_T2_SHLI:
        case MI_T2_LSR:
        case MI_T2_LSRI:
        case MI_T2_ASR:
        case MI_T2_ASRI:
        case MI_T2_NEG:
        case MI_T2_BITOP:
            return true;
        default:
            return false;
    }
}

bool pir_s390x_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;

    /* 1. Scan all instructions for used callee-saved GP (%r6..%r13) and FP (%f8..%f15) regs. */
    uint32_t gp_mask = mf->used_callee_gp_mask & 0x3FC0u; /* bits 6..13 */
    uint32_t fp_mask = mf->used_callee_fp_mask & 0xFF00u; /* bits 8..15 */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind != MOP_PREG) continue;
                MPReg pr = ins->ops[k].u.preg;
                if (s390_is_fp_preg(pr)) {
                    uint32_t rn = s390_reg_num(pr);
                    if (rn >= 8u && rn <= 15u) fp_mask |= (1u << rn);
                } else {
                    uint32_t rn = s390_reg_num(pr);
                    if (rn >= 6u && rn <= 13u) gp_mask |= (1u << rn);
                }
            }
        }
    }
    mf->used_callee_gp_mask = gp_mask;
    mf->used_callee_fp_mask = fp_mask;

    /* Frame pointer (%r11) is only needed for dynamic allocas or variadic functions. */
    bool use_fp = mf->has_alloca_dyn || mf->is_variadic;
    if (use_fp) gp_mask |= (1u << 11u);

    /* 2. Compute callee-saved FPR count and local slot layout. */
    uint64_t cur = 0u;
    int64_t fp_save_off[16];
    memset(fp_save_off, 0, sizeof(fp_save_off));
    for (uint32_t r = 8u; r <= 15u; ++r) {
        if ((fp_mask & (1u << r)) != 0u) {
            cur += 8u;
            fp_save_off[r] = -(int64_t)cur;
        }
    }

    /* Layout small/spill slots closest to base register first (small_first_bytes = 64). */
    pir_frame_layout_slots_neg(mf, &cur, 0, 8u, 16u, 64u);

    uint64_t local_sz = pir_frame_align_up_u64(cur, 16u);
    uint64_t out_area = 0u;
    if (mf->has_calls || mf->has_alloca_dyn || mf->is_variadic) {
        out_area = pir_frame_align_up_u64(160u + mf->max_out_args_bytes, 16u);
        if (out_area < 160u) out_area = 160u;
    }
    uint64_t frame_sz = pir_frame_align_up_u64(out_area + local_sz, 16u);
    mf->local_frame_size = frame_sz;

    /* If !use_fp, convert negative FP-relative offsets to positive SP-relative offsets:
     *   sp_off = frame_sz + fp_off  (lies in [out_area .. frame_sz), positive for 4B RX ops!). */
    MPReg base_reg = use_fp ? S390_FP_REG : S390_SP;
    if (!use_fp && frame_sz > 0u) {
        for (uint32_t r = 8u; r <= 15u; ++r) {
            if ((fp_mask & (1u << r)) != 0u) {
                fp_save_off[r] += (int64_t)frame_sz;
            }
        }
        for (uint32_t i = 0u; i < mf->slots.len; ++i) {
            mf->slots.data[i].fp_offset += (int64_t)frame_sz;
        }
    }

    /* Determine minimal contiguous GP save range [first_gp..last_gp] in caller's RSA. */
    uint32_t first_gp = 16u, last_gp = 0u;
    if (mf->is_variadic) {
        first_gp = 2u;
        last_gp  = 15u;
    } else {
        uint32_t save_mask = gp_mask;
        if (mf->has_calls || use_fp) {
            save_mask |= (1u << 14u) | (1u << 15u);
        }
        for (uint32_t r = 6u; r <= 15u; ++r) {
            if ((save_mask & (1u << r)) != 0u) {
                if (first_gp == 16u) first_gp = r;
                last_gp = r;
            }
        }
    }
    bool need_pro_epi = (frame_sz > 0u) || (first_gp <= last_gp) || mf->is_variadic;
    uint32_t pro_flags = (mf->is_variadic ? 1u : 0u)
                       | (use_fp          ? 2u : 0u)
                       | (mf->has_calls   ? 4u : 0u);

    /* 4. Rewrite every block: prologue in block 0, epilogue before every MI_T2_RET. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u && need_pro_epi) {
            MInst pro = minst_make_3(MI_T2_PUSH, 8u, 0u,
                mop_imm((int64_t)frame_sz), mop_imm((int64_t)first_gp), mop_imm((int64_t)last_gp));
            pro.aux_id = pro_flags;
            PIR_VEC_PUSH(&out, pro);

            for (uint32_t r = 8u; r <= 15u; ++r) {
                if ((fp_mask & (1u << r)) != 0u) {
                    emit_slot_store(&out, S390_FP(r), base_reg, fp_save_off[r], 8u, 0u);
                }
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
                    if (s390_is_fp_preg(d)) {
                        uint8_t fw = (ins.width == 16u) ? 16u : (ins.width == 8u ? 8u : 4u);
                        PIR_VEC_PUSH(&out, minst_make_2(MI_T2_VMOV_F, fw, loc,
                            mop_preg_def(d), mop_preg_use(s)));
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_T2_MOV, 8u, loc,
                            mop_preg_def(d), mop_preg_use(s)));
                    }
                }
            } else if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                emit_slot_load(&out, dst, base_reg, off, ins.width, ins.is_signed, loc);
            } else if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra;
                emit_slot_store(&out, src, base_reg, off, ins.width, loc);
            } else if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + ins.ops[2].u.imm;
                PIR_VEC_PUSH(&out, minst_make_3(MI_T2_ADDI, 8u, loc,
                    mop_preg_def(dst), mop_preg_use(base_reg), mop_imm(off)));
            } else if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = (use_fp ? 160 : (int64_t)frame_sz + 160) + ins.ops[1].u.imm;
                emit_slot_load(&out, dst, base_reg, off, ins.width, ins.is_signed, loc);
            } else if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = 160 + ins.ops[1].u.imm;
                emit_slot_store(&out, src, S390_SP, off, ins.width, loc);
            } else if (ins.op == MI_T2_ADJ_SP && ins.op_count == 3u) {
                /* Dynamic alloca: keep 160B save area + out args below returned pointer, update backchain. */
                ins.aux_id = (uint32_t)out_area;
                PIR_VEC_PUSH(&out, ins);
            } else if (ins.op == MI_VA_START) {
                /* Fill 32-byte s390x va_list:
                 *   @0  long __gpr = va_fixed_gp
                 *   @8  long __fpr = va_fixed_fp
                 *   @16 void *__overflow_arg_area = %r11 + 160 + va_fixed_stack_bytes
                 *   @24 void *__reg_save_area = %r11
                 */
                MPReg ap = ins.ops[0].u.preg;
                PIR_VEC_PUSH(&out, minst_make_4(MI_VA_START, 8u, loc,
                    mop_preg_use(ap), mop_imm((int64_t)mf->va_fixed_gp), mop_imm((int64_t)mf->va_fixed_fp), mop_imm(160 + (int64_t)mf->va_fixed_stack_bytes)));
            } else if (ins.op == MI_T2_RET) {
                if (need_pro_epi) {
                    for (uint32_t r = 8u; r <= 15u; ++r) {
                        if ((fp_mask & (1u << r)) != 0u) {
                            emit_slot_load(&out, S390_FP(r), base_reg, fp_save_off[r], 8u, false, loc);
                        }
                    }
                    MInst epi = minst_make_3(MI_T2_POP, 8u, loc,
                        mop_imm((int64_t)frame_sz), mop_imm((int64_t)first_gp), mop_imm((int64_t)last_gp));
                    epi.aux_id = pro_flags;
                    PIR_VEC_PUSH(&out, epi);
                }
                PIR_VEC_PUSH(&out, ins);
            } else {
                PIR_VEC_PUSH(&out, ins);
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }

    /* Post-RA local peephole: dead pure-def elimination, self-mov/addi-0, branch inversion,
     * and indexed-load fusion (ADD d, base, idx; LD d, d, disp -> LD_IDX d, base, idx, disp). */
    static const PirPostRaOps S390X_POST_RA_OPS = {
        .op_j        = MI_T2_B,
        .op_bcc      = MI_T2_BC,
        .bcc_cond_op = 2u,
        .bcc_tgt_op  = 3u,
        .op_bci      = MI_T2_BCI,
        .bci_cond_op = 2u,
        .bci_tgt_op  = 3u,
        .op_br_z     = MI_T2_BR_Z,
        .op_br_nz    = MI_T2_BR_NZ,
        .op_mov      = MI_T2_MOV,
        .op_addi     = MI_T2_ADDI,
        .ptr_width   = 8u,
        .is_pure     = s390x_is_pure_def
    };

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
            MInst *a = &blk->insts.data[j];
            MInst *l = &blk->insts.data[j + 1u];
            if (a->op == MI_T2_ADD && a->op_count == 3u &&
                l->op == MI_T2_LD && l->op_count == 3u &&
                a->ops[0].kind == MOP_PREG && a->ops[1].kind == MOP_PREG && a->ops[2].kind == MOP_PREG &&
                l->ops[0].kind == MOP_PREG && l->ops[1].kind == MOP_PREG && l->ops[2].kind == MOP_IMM &&
                a->ops[0].u.preg == l->ops[0].u.preg && a->ops[0].u.preg == l->ops[1].u.preg &&
                a->ops[1].u.preg != S390_R0 && a->ops[2].u.preg != S390_R0 &&
                s390_fits_s20(l->ops[2].u.imm)) {
                MInst idx_ld = minst_make_4(MI_T2_LD_IDX, l->width, l->loc_idx,
                    l->ops[0], a->ops[1], a->ops[2], l->ops[2]);
                idx_ld.is_signed = l->is_signed;
                a->op = MI_NOP;
                *l = idx_ld;
            }
        }
    }

    pir_mir_post_ra_opt(mf, &S390X_POST_RA_OPS);

    return true;
}
