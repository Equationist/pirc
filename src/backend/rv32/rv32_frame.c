/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * RISC-V 32-bit (RV32IMAFD / ILP32D) Frame Layout & Prologue/Epilogue Lowering.
 *
 * Frame layout (fp = s0 = incoming caller sp, sp always 16-byte aligned):
 *   [fp + 0, fp + ...]            : incoming stack arguments
 *   [fp - va_save_bytes .. fp - 4]: vararg GP save area (a[va_fixed_gp]..a7)
 *   [fp - va_save - 4]            : saved ra
 *   [fp - va_save - 8]            : saved s0 (previous fp)
 *   [fp - ...]                    : saved callee-saved GP (s1..s11) & FP (fs0..fs11)
 *   [fp - ...]                    : local allocas & spill slots
 *   [sp + 0 .. sp + out_args - 1] : outgoing stack args (when !has_alloca_dyn)
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static void emit_add_off(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                         MPReg scratch, uint32_t loc) {
    pir_frame_emit_rv_add_off(out, 4u, -2048, 2047, dst, base, off, scratch, loc);
}

static void emit_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                            MPReg base, int64_t off, uint8_t width, bool is_signed,
                            MPReg addr_scratch, uint32_t loc) {
    pir_frame_emit_rv_mem_off(out, 4u, -2048, 2047, is_load, rv32_is_fp_preg(reg),
                              reg, base, off, width, is_signed, addr_scratch, loc);
}

static void emit_sp_adj(MInstVec *out, int64_t delta, MPReg scratch, uint32_t loc) {
    if (delta == 0) return;
    emit_add_off(out, RV32_SP, RV32_SP, delta, scratch, loc);
}

static void emit_rv32_epilogue(MInstVec *out, const MFunc *mf,
                               const MPReg *cs_fp, uint32_t n_cs_fp, const int64_t *cs_fp_off,
                               const MPReg *cs_gp, uint32_t n_cs_gp, const int64_t *cs_gp_off,
                               bool need_ra, int64_t ra_off, bool use_fp, int64_t s0_off,
                               MPReg frame_base, int64_t frame_bias, uint64_t total_frame,
                               MPReg sc0, MPReg sc1, uint32_t loc) {
    for (uint32_t i = n_cs_fp; i > 0u; --i) {
        uint8_t fp_w = (mf->target && !mf->target->caps.has_hw_f64) ? 4u : 8u;
        emit_mem_at_off(out, true, cs_fp[i - 1u], frame_base, frame_bias + cs_fp_off[i - 1u],
                        fp_w, false, sc1, loc);
    }
    for (uint32_t i = n_cs_gp; i > 0u; --i) {
        emit_mem_at_off(out, true, cs_gp[i - 1u], frame_base, frame_bias + cs_gp_off[i - 1u],
                        4u, false, sc1, loc);
    }
    if (need_ra) {
        emit_mem_at_off(out, true, RV32_RA, frame_base, frame_bias + ra_off,
                        4u, false, sc1, loc);
    }
    if (use_fp) {
        if (!mf->has_alloca_dyn) {
            emit_mem_at_off(out, true, RV32_S0, RV32_S0, s0_off,
                            4u, false, sc1, loc);
            emit_sp_adj(out, (int64_t)total_frame, sc1, loc);
        } else {
            /* Save caller_sp (fp) in sc1, restore previous s0, then sp = sc1. */
            PIR_VEC_PUSH(out, minst_make_2(MI_RV32_MV, 4u, loc,
                mop_preg_def(sc1), mop_preg_use(RV32_S0)));
            emit_mem_at_off(out, true, RV32_S0, sc1, s0_off,
                            4u, false, sc0, loc);
            PIR_VEC_PUSH(out, minst_make_2(MI_RV32_MV, 4u, loc,
                mop_preg_def(RV32_SP), mop_preg_use(sc1)));
        }
    } else {
        emit_sp_adj(out, (int64_t)total_frame, sc1, loc);
    }
}

static bool rv32_td_forbid_disp(const MInst *ins) {
    return ins->op == MI_RV32_CALL || ins->op == MI_RV32_CALL_IND ||
           ins->op == MI_RV32_RET || ins->op == MI_RV32_UNIMP ||
           ins->op == MI_RV32_TLS_ADDR;
}

static bool rv32_td_is_cond_br(const MInst *ins, uint32_t *tgt_op_idx) {
    if (ins->op == MI_RV32_BCC && ins->op_count >= 4u && ins->ops[3].kind == MOP_BLOCK) {
        if (tgt_op_idx) *tgt_op_idx = 3u;
        return true;
    }
    return false;
}

static void rv32_td_invert_cond_br(MInst *ins) {
    ins->ops[0].u.cond = pir_asm_invert_cond(ins->ops[0].u.cond);
}

static bool rv32_post_ra_is_pure(const MInst *ins) {
    if (ins->op_count < 2u || ins->ops[0].kind != MOP_PREG || !ins->ops[0].is_def) return false;
    MPReg rd = ins->ops[0].u.preg;
    if (rd == RV32_SP || rd == RV32_ZERO) return false;
    return ins->op == MI_RV32_LI || (ins->op == MI_RV32_MV && ins->op_count == 2u);
}

bool pir_rv32_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    bool is_rv32e      = (mf->target && mf->target->arch == PIR_ARCH_RV32EC);
    MPReg sc0          = is_rv32e ? RV32_T0 : RV32_SCRATCH_GP0;
    MPReg sc1          = is_rv32e ? RV32_T1 : RV32_SCRATCH_GP1;
    MPReg sc2          = is_rv32e ? RV32_T2 : RV32_SCRATCH_GP2;
    uint32_t max_gp    = is_rv32e ? 6u : 8u;
    uint64_t stk_align = is_rv32e ? 4u : 16u;

    /* Collect callee-saved GP (s0 if frameless, s1; plus s2..s11 on RV32) and FP (fs0..fs11 on RV32) registers used. */
    bool use_fp        = mf->has_alloca_dyn || mf->is_variadic;
    bool s0_is_gp      = !use_fp && ((mf->used_callee_gp_mask & (1u << 8u)) != 0u);
    MPReg cs_gp[16];
    uint32_t n_cs_gp = 0u;
    if (s0_is_gp) {
        cs_gp[n_cs_gp++] = RV32_S0;
    }
    if ((mf->used_callee_gp_mask & (1u << 9u)) != 0u) {
        cs_gp[n_cs_gp++] = RV32_S1;
    }
    if (!is_rv32e) {
        for (uint32_t r = 18u; r <= 27u; ++r) {
            if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
                cs_gp[n_cs_gp++] = RV32_GP(r);
            }
        }
    }

    MPReg cs_fp[16];
    uint32_t n_cs_fp = 0u;
    if (!is_rv32e) {
        for (uint32_t r = 8u; r <= 9u; ++r) {
            if ((mf->used_callee_fp_mask & (1u << r)) != 0u) {
                cs_fp[n_cs_fp++] = RV32_FP(r);
            }
        }
        for (uint32_t r = 18u; r <= 27u; ++r) {
            if ((mf->used_callee_fp_mask & (1u << r)) != 0u) {
                cs_fp[n_cs_fp++] = RV32_FP(r);
            }
        }
    }

    uint64_t va_save_bytes = 0u;
    if (mf->is_variadic && mf->va_fixed_gp < max_gp) {
        va_save_bytes = (uint64_t)(max_gp - mf->va_fixed_gp) * 4u;
    }

    /* Check if leaf function can skip frame setup entirely. */
    bool need_frame = mf->has_calls || mf->has_alloca_dyn || mf->is_variadic ||
                      mf->slots.len > 0u || n_cs_gp > 0u || n_cs_fp > 0u ||
                      mf->max_out_args_bytes > 0u;
    bool need_ra    = mf->has_calls;

    /* Assign negative offsets below caller sp; if !use_fp && !s0_is_gp && total_frame > 2047, fall back to FP. */
    uint64_t cur_neg = 0u;
    uint64_t total_frame = 0u;
    int64_t ra_off = 0, s0_off = 0;
    int64_t cs_gp_off[16];
    int64_t cs_fp_off[16];
    uint64_t static_out = mf->has_alloca_dyn ? 0u : mf->max_out_args_bytes;

    for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
        cur_neg = va_save_bytes;
        ra_off = 0;
        s0_off = 0;
        if (need_frame) {
            if (need_ra) { cur_neg += 4u; ra_off = -(int64_t)cur_neg; }
            if (use_fp)  { cur_neg += 4u; s0_off = -(int64_t)cur_neg; }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                cur_neg += 4u;
                cs_gp_off[i] = -(int64_t)cur_neg;
            }
            if (n_cs_fp > 0u) {
                uint32_t fp_w = (mf->target && !mf->target->caps.has_hw_f64) ? 4u : 8u;
                cur_neg = pir_frame_align_up_u64(cur_neg, fp_w);
                for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                    cur_neg += fp_w;
                    cs_fp_off[i] = -(int64_t)cur_neg;
                }
            }
            pir_frame_layout_slots_neg(mf, &cur_neg, 0, 1u, (uint32_t)stk_align, 64u);
        }
        total_frame = need_frame ? pir_frame_align_up_u64(cur_neg + static_out, stk_align) : 0u;
        if (!need_frame || use_fp || s0_is_gp || total_frame <= 2047u) break;
        use_fp = true;
    }
    mf->local_frame_size = total_frame;

    MPReg   frame_base = (need_frame && use_fp) ? RV32_S0 : RV32_SP;
    int64_t frame_bias = (need_frame && !use_fp) ? (int64_t)total_frame : 0;

    /* Plan multi-return epilogue tail-merging: when a full epilogue (excluding `ret`) has >= 3
     * instructions and >= 2 MI_RV32_RET sites require it, emit ONE shared epilogue block at the
     * end of the function and branch to it with a single `j`. */
    uint32_t orig_nblks     = mf->blocks.len;
    uint32_t shared_epi_blk = UINT32_MAX;
    if (need_frame) {
        MInstVec tmp_epi = {0};
        emit_rv32_epilogue(&tmp_epi, mf, cs_fp, n_cs_fp, cs_fp_off,
                           cs_gp, n_cs_gp, cs_gp_off,
                           need_ra, ra_off, use_fp, s0_off,
                           frame_base, frame_bias, total_frame, sc0, sc1, 0u);
        uint32_t epi_len = tmp_epi.len;
        PIR_VEC_FREE(&tmp_epi);

        uint32_t n_ret = 0u;
        for (uint32_t b = 0u; b < orig_nblks; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (blk->insts.data[j].op == MI_RV32_RET) n_ret++;
            }
        }
        if (epi_len >= 3u && n_ret >= 2u) {
            shared_epi_blk = orig_nblks;
        }
    }

    /* Rewrite every block: expand pseudo-ops, insert prologue in blk 0, epilogue before MI_RV32_RET. */
    for (uint32_t b = 0u; b < orig_nblks; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u && need_frame) {
            emit_sp_adj(&out, -(int64_t)total_frame, sc1, 0u);
            if (use_fp) {
                if (total_frame <= 2047u) {
                    if (need_ra) {
                        emit_mem_at_off(&out, false, RV32_RA, RV32_SP, (int64_t)total_frame + ra_off,
                                        4u, false, sc1, 0u);
                    }
                    emit_mem_at_off(&out, false, RV32_S0, RV32_SP, (int64_t)total_frame + s0_off,
                                    4u, false, sc1, 0u);
                    emit_add_off(&out, RV32_S0, RV32_SP, (int64_t)total_frame, sc1, 0u);
                } else {
                    emit_add_off(&out, sc1, RV32_SP, (int64_t)total_frame, sc0, 0u);
                    if (need_ra) {
                        emit_mem_at_off(&out, false, RV32_RA, sc1, ra_off,
                                        4u, false, sc0, 0u);
                    }
                    emit_mem_at_off(&out, false, RV32_S0, sc1, s0_off,
                                    4u, false, sc0, 0u);
                    PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 4u, 0u,
                        mop_preg_def(RV32_S0), mop_preg_use(sc1)));
                }
            } else if (need_ra) {
                emit_mem_at_off(&out, false, RV32_RA, RV32_SP, frame_bias + ra_off,
                                4u, false, sc1, 0u);
            }

            if (mf->is_variadic && mf->va_fixed_gp < max_gp) {
                uint32_t nva = max_gp - mf->va_fixed_gp;
                for (uint32_t k = 0u; k < nva; ++k) {
                    int64_t voff = -(int64_t)((nva - k) * 4u);
                    emit_mem_at_off(&out, false, RV32_GP(10u + mf->va_fixed_gp + k),
                                    RV32_S0, voff, 4u, false, sc1, 0u);
                }
            }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_mem_at_off(&out, false, cs_gp[i], frame_base, frame_bias + cs_gp_off[i],
                                4u, false, sc1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                uint8_t fp_w = (mf->target && !mf->target->caps.has_hw_f64) ? 4u : 8u;
                emit_mem_at_off(&out, false, cs_fp[i], frame_base, frame_bias + cs_fp_off[i],
                                fp_w, false, sc1, 0u);
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) {
                continue;
            }
            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg;
                MPReg s = ins.ops[1].u.preg;
                if (d == s) continue;
                PIR_VEC_PUSH(&out, minst_make_2(rv32_is_fp_preg(d) ? MI_RV32_FMV_RR : MI_RV32_MV, ins.width, loc,
                    mop_preg_def(d), mop_preg_use(s)));
                continue;
            }
            if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = frame_bias + mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                emit_add_off(&out, dst, frame_base, off,
                             (dst != frame_base) ? dst : sc1, loc);
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = frame_bias + mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                uint32_t o0 = out.len;
                emit_mem_at_off(&out, true, dst, frame_base, off, ins.width, ins.is_signed,
                                sc1, loc);
                if (ins.is_volatile) {
                    for (uint32_t k = o0; k < out.len; ++k) out.data[k].is_volatile = true;
                }
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = frame_bias + mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                MPReg atmp = (src == sc1) ? sc2 : sc1;
                uint32_t o0 = out.len;
                emit_mem_at_off(&out, false, src, frame_base, off, ins.width, false, atmp, loc);
                if (ins.is_volatile) {
                    for (uint32_t k = o0; k < out.len; ++k) out.data[k].is_volatile = true;
                }
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = frame_bias + ins.ops[1].u.imm;
                emit_mem_at_off(&out, true, dst, frame_base, off, ins.width, false, sc1, loc);
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = ins.ops[1].u.imm;
                MPReg atmp = (src == sc1) ? sc2 : sc1;
                emit_mem_at_off(&out, false, src, RV32_SP, off, ins.width, false, atmp, loc);
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap_ptr = ins.ops[0].u.preg;
                MPReg atmp = (ap_ptr == sc1) ? sc2 : sc1;
                int64_t va_off = (mf->va_fixed_gp < max_gp)
                                 ? -(int64_t)((max_gp - mf->va_fixed_gp) * 4u)
                                 : (int64_t)mf->va_fixed_stack_bytes;
                emit_add_off(&out, atmp, RV32_S0, va_off, atmp, loc);
                PIR_VEC_PUSH(&out, minst_make_3(MI_RV32_ST, 4u, loc,
                    mop_preg_use(atmp), mop_preg_use(ap_ptr), mop_imm(0)));
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn) {
                    emit_sp_adj(&out, -ins.ops[0].u.imm, sc1, loc);
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) {
                    emit_sp_adj(&out, ins.ops[0].u.imm, sc1, loc);
                }
                continue;
            }
            if (ins.op == MI_RV32_RET) {
                if (need_frame) {
                    if (shared_epi_blk != UINT32_MAX) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_RV32_J, 4u, loc, mop_block(shared_epi_blk)));
                        continue;
                    }
                    emit_rv32_epilogue(&out, mf, cs_fp, n_cs_fp, cs_fp_off,
                                       cs_gp, n_cs_gp, cs_gp_off,
                                       need_ra, ra_off, use_fp, s0_off,
                                       frame_base, frame_bias, total_frame, sc0, sc1, loc);
                }
                PIR_VEC_PUSH(&out, ins);
                continue;
            }

            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }

    if (shared_epi_blk != UINT32_MAX) {
        MBlock eb;
        memset(&eb, 0, sizeof(eb));
        eb.id    = shared_epi_blk;
        eb.label = "epilogue";
        emit_rv32_epilogue(&eb.insts, mf, cs_fp, n_cs_fp, cs_fp_off,
                           cs_gp, n_cs_gp, cs_gp_off,
                           need_ra, ra_off, use_fp, s0_off,
                           frame_base, frame_bias, total_frame, sc0, sc1, 0u);
        PIR_VEC_PUSH(&eb.insts, minst_make(MI_RV32_RET, 4u, 0u));
        PIR_VEC_PUSH(&mf->blocks, eb);
    }

    /* Fold LI r, imm; SLLI r, r, 16/24; SRAI/SRLI r, r, 16/24 -> LI r, ext(imm). */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j + 2u < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_RV32_LI &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_IMM) {
                MPReg r = ins->ops[0].u.preg;
                MInst *i1 = &blk->insts.data[j + 1u];
                MInst *i2 = &blk->insts.data[j + 2u];
                if (i1->op == MI_RV32_SLLI &&
                    (i2->op == MI_RV32_SRAI || i2->op == MI_RV32_SRLI) &&
                    i1->ops[0].kind == MOP_PREG && i1->ops[0].u.preg == r &&
                    i1->ops[1].kind == MOP_PREG && i1->ops[1].u.preg == r &&
                    i2->ops[0].kind == MOP_PREG && i2->ops[0].u.preg == r &&
                    i2->ops[1].kind == MOP_PREG && i2->ops[1].u.preg == r &&
                    i1->ops[2].kind == MOP_IMM && i2->ops[2].kind == MOP_IMM &&
                    i1->ops[2].u.imm == i2->ops[2].u.imm &&
                    (i1->ops[2].u.imm == 16 || i1->ops[2].u.imm == 24)) {
                    uint32_t u = (uint32_t)ins->ops[1].u.imm;
                    int64_t nv;
                    if (i1->ops[2].u.imm == 16) {
                        nv = (i2->op == MI_RV32_SRAI) ? (int64_t)(int16_t)u : (int64_t)(uint16_t)u;
                    } else {
                        nv = (i2->op == MI_RV32_SRAI) ? (int64_t)(int8_t)u : (int64_t)(uint8_t)u;
                    }
                    ins->ops[1].u.imm = nv;
                    i1->op = MI_NOP;
                    i2->op = MI_NOP;
                }
            }
        }
    }

    static const PirPostRaOps RV32_POST_RA_OPS = {
        .op_j        = MI_RV32_J,
        .op_bcc      = MI_RV32_BCC,
        .bcc_cond_op = 0u,
        .bcc_tgt_op  = 3u,
        .op_bci      = MI_NOP,
        .op_br_z     = MI_NOP,
        .op_br_nz    = MI_NOP,
        .op_mov      = MI_RV32_MV,
        .op_addi     = MI_RV32_ADDI,
        .ptr_width   = 4u,
        .is_pure     = rv32_post_ra_is_pure,
    };
    pir_mir_post_ra_opt(mf, &RV32_POST_RA_OPS);

    static const PirMirTailDupOps RV32_TAIL_DUP_OPS = {
        .op_jmp                = MI_RV32_J,
        .op_switch_tbl         = MI_RV32_SWITCH_TBL,
        .is_forbidden_disp     = rv32_td_forbid_disp,
        .is_forbidden_guard    = rv32_td_forbid_disp,
        .is_cond_br            = rv32_td_is_cond_br,
        .invert_cond_br        = rv32_td_invert_cond_br,
        .max_disp_insts        = 14u,
        .max_guard_insts       = 5u,
        .max_func_cloned_insts = 1024u,
        .allow_cond_br_dup     = true,
        .allow_two_guards      = false,
    };
    pir_mir_tail_dup_switches(mf, &RV32_TAIL_DUP_OPS);

    return true;
}
