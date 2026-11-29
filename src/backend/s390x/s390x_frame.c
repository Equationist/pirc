/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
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

#include <stdlib.h>
#include <string.h>

static uint64_t align_up_u64(uint64_t v, uint64_t al) {
    if (al <= 1u) return v;
    return (v + al - 1u) & ~(al - 1u);
}

static void emit_slot_load(MInstVec *out, MPReg dst, MPReg base, int64_t off, uint8_t w, uint32_t loc) {
    if (s390_is_fp_preg(dst)) {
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
    if (s390_is_fp_preg(src)) {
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

bool pir_s390x_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;

    /* 1. Scan all instructions for any callee-saved FP register (%f8..%f15) defs. */
    uint32_t fp_mask = mf->used_callee_fp_mask & 0xFF00u; /* bits 8..15 */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && s390_is_fp_preg(ins->ops[k].u.preg)) {
                    uint32_t rn = s390_reg_num(ins->ops[k].u.preg);
                    if (rn >= 8u && rn <= 15u) fp_mask |= (1u << rn);
                }
            }
        }
    }
    mf->used_callee_fp_mask = fp_mask;

    /* 2. Reserve callee-saved FPR save slots directly below %r11. */
    uint64_t cur = 0u;
    int64_t fp_save_off[16];
    memset(fp_save_off, 0, sizeof(fp_save_off));
    for (uint32_t r = 8u; r <= 15u; ++r) {
        if ((fp_mask & (1u << r)) != 0u) {
            cur += 8u;
            fp_save_off[r] = -(int64_t)cur;
        }
    }

    /* 3. Assign local allocas & spill slots below FPR save area. */
    for (uint32_t i = 0u; i < mf->slots.len; ++i) {
        MStackSlot *sl = &mf->slots.data[i];
        uint64_t al = sl->align > 0u ? (uint64_t)sl->align : 8u;
        if (al > 16u) al = 16u; /* >16B over-aligned allocas are dynamically aligned in lower.c */
        uint64_t sz = sl->size > 0u ? sl->size : 1u;
        cur = align_up_u64(cur + sz, al);
        sl->fp_offset = -(int64_t)cur;
    }

    uint64_t local_sz = align_up_u64(cur, 16u);
    uint64_t out_area = align_up_u64(160u + mf->max_out_args_bytes, 16u);
    if (out_area < 160u) out_area = 160u;
    uint64_t frame_sz = align_up_u64(out_area + local_sz, 16u);
    mf->local_frame_size = frame_sz;

    /* 4. Rewrite every block: prologue in block 0, epilogue before every MI_T2_RET. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            /* Prologue pseudo: saves %r6..%r15 (or %r2..%r15 + %f0,%f2,%f4,%f6 if variadic)
             * into caller's 160B save area, sets %r11 = %r15, allocates frame_sz, writes backchain. */
            MInst pro = minst_make(MI_T2_PUSH, 8u, 0u);
            pro.aux_id   = mf->is_variadic ? 1u : 0u;
            pro.op_count = 1u;
            pro.ops[0]   = mop_imm((int64_t)frame_sz);
            PIR_VEC_PUSH(&out, pro);

            for (uint32_t r = 8u; r <= 15u; ++r) {
                if ((fp_mask & (1u << r)) != 0u) {
                    emit_slot_store(&out, S390_FP(r), S390_FP_REG, fp_save_off[r], 8u, 0u);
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
                    MOpcode op = s390_is_fp_preg(d) ? MI_T2_VMOV_F : MI_T2_MOV;
                    MInst mv = minst_make(op, s390_is_fp_preg(d) ? (ins.width == 8u ? 8u : 4u) : 8u, loc);
                    mv.op_count = 2u; mv.ops[0] = mop_preg_def(d); mv.ops[1] = mop_preg_use(s);
                    PIR_VEC_PUSH(&out, mv);
                }
            } else if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                emit_slot_load(&out, dst, S390_FP_REG, off, ins.width, loc);
            } else if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                emit_slot_store(&out, src, S390_FP_REG, off, ins.width, loc);
            } else if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + ins.ops[2].u.imm;
                MInst ad = minst_make(MI_T2_ADDI, 8u, loc);
                ad.op_count = 3u;
                ad.ops[0] = mop_preg_def(dst); ad.ops[1] = mop_preg_use(S390_FP_REG); ad.ops[2] = mop_imm(off);
                PIR_VEC_PUSH(&out, ad);
            } else if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = 160 + ins.ops[1].u.imm;
                emit_slot_load(&out, dst, S390_FP_REG, off, ins.width, loc);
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
                MInst vs = minst_make(MI_VA_START, 8u, loc);
                vs.op_count = 4u;
                vs.ops[0]   = mop_preg_use(ap);
                vs.ops[1]   = mop_imm((int64_t)mf->va_fixed_gp);
                vs.ops[2]   = mop_imm((int64_t)mf->va_fixed_fp);
                vs.ops[3]   = mop_imm(160 + (int64_t)mf->va_fixed_stack_bytes);
                PIR_VEC_PUSH(&out, vs);
            } else if (ins.op == MI_T2_RET) {
                for (uint32_t r = 8u; r <= 15u; ++r) {
                    if ((fp_mask & (1u << r)) != 0u) {
                        emit_slot_load(&out, S390_FP(r), S390_FP_REG, fp_save_off[r], 8u, loc);
                    }
                }
                MInst epi = minst_make(MI_T2_POP, 8u, loc);
                epi.op_count = 0u;
                PIR_VEC_PUSH(&out, epi);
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
