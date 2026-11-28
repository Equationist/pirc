/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * TI MSP430 (16-bit Von Neumann) Frame Layout & Prologue/Epilogue Lowering.
 *
 * Frame layout (SP = r1, FP = r4):
 *   [r4 + 4 ..]                             : incoming stack arguments
 *   [r4 + 2]                                : 2-byte return address
 *   [r4 + 0]                                : saved r4 (FP)
 *   [r4 - 2 .. r4 - saved_cs_sz]            : saved callee-saved regs (r5..r10)
 *   [r4 - saved_cs_sz - local_sz .. -2]     : local allocas & spill slots
 *   [r1 + 0 .. r1 + static_out - 2]         : outgoing stack arguments
 */

#include "backend/backend.h"

#include <stdlib.h>
#include <string.h>

static void emit_add_imm(MInstVec *out, MPReg dst, MPReg base, int64_t off, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            MInst mv = minst_make(MI_AVR_MOV, 2u, loc);
            mv.op_count = 2u; mv.ops[0] = mop_preg_def(dst); mv.ops[1] = mop_preg_use(base);
            PIR_VEC_PUSH(out, mv);
        }
        return;
    }
    MInst ai = minst_make(MI_AVR_ADDI, 2u, loc);
    ai.op_count = 3u;
    ai.ops[0] = mop_preg_def(dst);
    ai.ops[1] = mop_preg_use(base);
    ai.ops[2] = mop_imm((int64_t)(int16_t)off);
    PIR_VEC_PUSH(out, ai);
}

bool pir_msp430_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    /* Scan post-RA MIR for any hidden or explicit uses/defs of callee-saved r5..r10. */
    bool has_inarg = false;
    bool has_va    = false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_LOAD_INARG || ins->op == MI_INARG_ADDR) has_inarg = true;
            if (ins->op == MI_VA_START) has_va = true;
            if (ins->op == MI_AVR_MUL || ins->op == MI_AVR_MUL_WIDE ||
                ins->op == MI_AVR_SHL || ins->op == MI_AVR_SHR || ins->op == MI_AVR_SAR ||
                ins->op == MI_AVR_ATOMIC_RMW || ins->op == MI_AVR_ATOMIC_CAS ||
                ins->op == MI_COPY_OUTARG_MEM) {
                /* Emitter uses r10 (and r9 for mul_wide/copy) as scratch. */
                mf->used_callee_gp_mask |= (1u << 10u) | (1u << 9u);
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG) {
                    MPReg p = ins->ops[k].u.preg;
                    if (p >= MSP_R5 && p <= MSP_R10) {
                        mf->used_callee_gp_mask |= (1u << p);
                    }
                }
            }
        }
    }

    MPReg cs_gp[6];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = 5u; r <= 10u; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = MSP_GP(r);
        }
    }

    bool need_frame = mf->has_alloca_dyn || mf->is_variadic || has_inarg || has_va ||
                      mf->slots.len > 0u || n_cs_gp > 0u || mf->max_out_args_bytes > 0u;

    uint64_t saved_cs_sz = (uint64_t)n_cs_gp * 2u;
    uint64_t cur_off = 0u;
    for (uint32_t s = 0u; s < mf->slots.len; ++s) {
        uint64_t sz = (mf->slots.data[s].size + 1u) & ~(uint64_t)1u;
        if (sz == 0u) sz = 2u;
        cur_off += sz;
        mf->slots.data[s].fp_offset = -(int64_t)(saved_cs_sz + cur_off);
    }

    uint64_t local_sz   = need_frame ? cur_off : 0u;
    uint64_t static_out = mf->has_alloca_dyn ? 0u : ((mf->max_out_args_bytes + 1u) & ~(uint64_t)1u);
    uint64_t sub_sp_sz  = local_sz + static_out;
    int64_t  inarg_base = 4; /* [r4 + 0] = saved r4, [r4 + 2] = retaddr, [r4 + 4] = inarg 0 */
    mf->local_frame_size = local_sz;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u && need_frame) {
            MInst pr4 = minst_make(MI_AVR_PUSH, 2u, 0u);
            pr4.op_count = 1u; pr4.ops[0] = mop_preg_use(MSP_FP);
            PIR_VEC_PUSH(&out, pr4);

            MInst mfp = minst_make(MI_AVR_IN_SP, 2u, 0u);
            mfp.op_count = 1u; mfp.ops[0] = mop_preg_def(MSP_FP);
            PIR_VEC_PUSH(&out, mfp);

            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                MInst pc = minst_make(MI_AVR_PUSH, 2u, 0u);
                pc.op_count = 1u; pc.ops[0] = mop_preg_use(cs_gp[i]);
                PIR_VEC_PUSH(&out, pc);
            }

            if (sub_sp_sz > 0u) {
                MInst adj = minst_make(MI_AVR_ADJ_SP, 2u, 0u);
                adj.op_count = 1u; adj.ops[0] = mop_imm(-(int64_t)sub_sp_sz);
                PIR_VEC_PUSH(&out, adj);
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg, s = ins.ops[1].u.preg;
                if (d == s) continue;
                MInst mv = minst_make(MI_AVR_MOV, 2u, loc);
                mv.op_count = 2u; mv.ops[0] = mop_preg_def(d); mv.ops[1] = mop_preg_use(s);
                PIR_VEC_PUSH(&out, mv);
                continue;
            }
            if (ins.op == MI_FRAME_ADDR) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                emit_add_imm(&out, ins.ops[0].u.preg, MSP_FP, off, loc);
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                MInst ld = minst_make(MI_AVR_LD, 2u, loc);
                ld.aux_width = 2u;
                ld.op_count  = 3u;
                ld.ops[0] = mop_preg_def(ins.ops[0].u.preg);
                ld.ops[1] = mop_preg_use(MSP_FP);
                ld.ops[2] = mop_imm(off);
                PIR_VEC_PUSH(&out, ld);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                MInst st = minst_make(MI_AVR_ST, 2u, loc);
                st.aux_width = 2u;
                st.op_count  = 3u;
                st.ops[0] = mop_preg_use(ins.ops[0].u.preg);
                st.ops[1] = mop_preg_use(MSP_FP);
                st.ops[2] = mop_imm(off);
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                int64_t off = inarg_base + ins.ops[1].u.imm;
                MInst ld = minst_make(MI_AVR_LD, 2u, loc);
                ld.aux_width = 2u;
                ld.op_count  = 3u;
                ld.ops[0] = mop_preg_def(ins.ops[0].u.preg);
                ld.ops[1] = mop_preg_use(MSP_FP);
                ld.ops[2] = mop_imm(off);
                PIR_VEC_PUSH(&out, ld);
                continue;
            }
            if (ins.op == MI_INARG_ADDR) {
                int64_t off = inarg_base + ins.ops[1].u.imm;
                emit_add_imm(&out, ins.ops[0].u.preg, MSP_FP, off, loc);
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                MInst st = minst_make(MI_AVR_ST, 2u, loc);
                st.aux_width = 2u;
                st.op_count  = 3u;
                st.ops[0] = mop_preg_use(ins.ops[0].u.preg);
                st.ops[1] = mop_preg_use(MSP_SP);
                st.ops[2] = mop_imm(ins.ops[1].u.imm);
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_COPY_OUTARG_MEM) {
                /* Copy ins.aux_id bytes from [src + k] to [sp + out_off + k]. */
                MPReg src_p = ins.ops[0].u.preg;
                int64_t out_off = ins.ops[1].u.imm;
                uint32_t sz = ins.aux_id;
                MPReg tmp = (src_p == MSP_R11) ? MSP_R10 : MSP_R11;
                uint32_t k = 0u;
                while (k + 2u <= sz) {
                    MInst ld = minst_make(MI_AVR_LD, 2u, loc);
                    ld.aux_width = 1u; /* source struct may be align-1 */
                    ld.op_count  = 3u;
                    ld.ops[0] = mop_preg_def(tmp);
                    ld.ops[1] = mop_preg_use(src_p);
                    ld.ops[2] = mop_imm((int64_t)k);
                    PIR_VEC_PUSH(&out, ld);
                    MInst st = minst_make(MI_AVR_ST, 2u, loc);
                    st.aux_width = 2u;
                    st.op_count  = 3u;
                    st.ops[0] = mop_preg_use(tmp);
                    st.ops[1] = mop_preg_use(MSP_SP);
                    st.ops[2] = mop_imm(out_off + (int64_t)k);
                    PIR_VEC_PUSH(&out, st);
                    k += 2u;
                }
                if (k < sz) {
                    MInst ld = minst_make(MI_AVR_LD, 1u, loc);
                    ld.aux_width = 1u;
                    ld.op_count  = 3u;
                    ld.ops[0] = mop_preg_def(tmp);
                    ld.ops[1] = mop_preg_use(src_p);
                    ld.ops[2] = mop_imm((int64_t)k);
                    PIR_VEC_PUSH(&out, ld);
                    MInst st = minst_make(MI_AVR_ST, 1u, loc);
                    st.aux_width = 1u;
                    st.op_count  = 3u;
                    st.ops[0] = mop_preg_use(tmp);
                    st.ops[1] = mop_preg_use(MSP_SP);
                    st.ops[2] = mop_imm(out_off + (int64_t)k);
                    PIR_VEC_PUSH(&out, st);
                }
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                MPReg tmp = (ap == MSP_R11) ? MSP_R10 : MSP_R11;
                emit_add_imm(&out, tmp, MSP_FP, inarg_base + (int64_t)mf->va_fixed_stack_bytes, loc);
                MInst st = minst_make(MI_AVR_ST, 2u, loc);
                st.aux_width = 2u;
                st.op_count  = 3u;
                st.ops[0] = mop_preg_use(tmp);
                st.ops[1] = mop_preg_use(ap);
                st.ops[2] = mop_imm(0);
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn && ins.ops[0].u.imm > 0) {
                    MInst adj = minst_make(MI_AVR_ADJ_SP, 2u, loc);
                    adj.op_count = 1u; adj.ops[0] = mop_imm(-ins.ops[0].u.imm);
                    PIR_VEC_PUSH(&out, adj);
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn && ins.ops[0].u.imm > 0) {
                    MInst adj = minst_make(MI_AVR_ADJ_SP, 2u, loc);
                    adj.op_count = 1u; adj.ops[0] = mop_imm(ins.ops[0].u.imm);
                    PIR_VEC_PUSH(&out, adj);
                }
                continue;
            }
            if (ins.op == MI_AVR_RET && need_frame) {
                if (mf->has_alloca_dyn || sub_sp_sz > 0u) {
                    if (saved_cs_sz > 0u) {
                        emit_add_imm(&out, MSP_SP, MSP_FP, -(int64_t)saved_cs_sz, loc);
                    } else {
                        MInst osp = minst_make(MI_AVR_OUT_SP, 2u, loc);
                        osp.op_count = 1u; osp.ops[0] = mop_preg_use(MSP_FP);
                        PIR_VEC_PUSH(&out, osp);
                    }
                }
                for (uint32_t i = n_cs_gp; i > 0u; --i) {
                    MInst pp = minst_make(MI_AVR_POP, 2u, loc);
                    pp.op_count = 1u; pp.ops[0] = mop_preg_def(cs_gp[i - 1u]);
                    PIR_VEC_PUSH(&out, pp);
                }
                MInst pr4 = minst_make(MI_AVR_POP, 2u, loc);
                pr4.op_count = 1u; pr4.ops[0] = mop_preg_def(MSP_FP);
                PIR_VEC_PUSH(&out, pr4);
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
