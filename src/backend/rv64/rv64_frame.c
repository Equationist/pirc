/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * RISC-V 64-bit (RV64IMAFD / LP64D) Frame Layout & Prologue/Epilogue Lowering.
 *
 * Frame layout (fp = s0 = incoming caller sp, sp always 16-byte aligned):
 *   [fp + 0, fp + ...]            : incoming stack arguments
 *   [fp - va_save_bytes .. fp - 8]: vararg GP save area (a[va_fixed_gp]..a7, 8B each)
 *   [fp - va_save - 8]            : saved ra (8B)
 *   [fp - va_save - 16]           : saved s0 / fp (8B)
 *   [fp - ...]                    : saved callee-saved GP (s1..s11, 8B) & FP (fs0..fs11, 8B)
 *   [fp - ...]                    : local allocas & spill slots
 *   [sp + 0 .. sp + out_args - 1] : outgoing stack args (when !has_alloca_dyn)
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define RV32_FP_REG RV32_GP(8u)

static void emit_add_off(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                         MPReg scratch, uint32_t loc) {
    pir_frame_emit_rv_add_off(out, 8u, -2048, 2047, dst, base, off, scratch, loc);
}

static void emit_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                            MPReg base, int64_t off, uint8_t width, bool is_signed,
                            MPReg addr_scratch, uint32_t loc) {
    pir_frame_emit_rv_mem_off(out, 8u, -2048, 2047, is_load, rv32_is_fp_preg(reg),
                              reg, base, off, width, is_signed, addr_scratch, loc);
}

static MVecArr rv64_find_nearby_vec_arr(const MBlock *blk, uint32_t idx, uint8_t width,
                                        bool forward) {
    uint32_t lim = 8u;
    if (forward) {
        for (uint32_t step = 1u; step <= lim && idx + step < blk->insts.len; ++step) {
            const MInst *ni = &blk->insts.data[idx + step];
            if (ni->is_call || ni->op == MI_RV32_BCC || ni->op == MI_RV32_J ||
                ni->op == MI_RV32_RET || ni->op == MI_RV32_SWITCH_TBL) {
                break;
            }
            if (ni->arr != MARR_NONE && pir_isel_vec_arr_mem_bytes(ni->arr) == width &&
                ni->op != MI_VEC_ZERO && ni->op != MI_VEC_WMACC) {
                return ni->arr;
            }
        }
    } else {
        for (uint32_t step = 1u; step <= lim && idx >= step; ++step) {
            const MInst *pi = &blk->insts.data[idx - step];
            if (pi->is_call || pi->op == MI_RV32_BCC || pi->op == MI_RV32_J ||
                pi->op == MI_RV32_RET || pi->op == MI_RV32_SWITCH_TBL) {
                break;
            }
            if (pi->arr != MARR_NONE && pir_isel_vec_arr_mem_bytes(pi->arr) == width &&
                pi->op != MI_VEC_ZERO && pi->op != MI_VEC_WMACC) {
                return pi->arr;
            }
        }
    }
    return MARR_NONE;
}

static void emit_vec_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                                MPReg base, int64_t off, uint8_t width, MVecArr arr,
                                uint8_t aux_width, MPReg addr_scratch, uint32_t loc) {
    MOpcode op = is_load ? MI_VEC_LD : MI_VEC_ST;
    MVecArr use_arr = (arr != MARR_NONE) ? arr
                    : (width == 8u) ? MARR_8B
                    : (width == 32u) ? MARR_32B
                    : (width == 64u) ? MARR_64B : MARR_16B;
    if (off >= -2048 && off <= 2047) {
        MInst m = minst_make_3(op, width, loc,
                               is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                               mop_preg_use(base), mop_imm(off));
        m.arr       = use_arr;
        m.aux_width = aux_width;
        PIR_VEC_PUSH(out, m);
        return;
    }
    emit_add_off(out, addr_scratch, base, off, addr_scratch, loc);
    MInst m = minst_make_3(op, width, loc,
                           is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                           mop_preg_use(addr_scratch), mop_imm(0));
    m.arr       = use_arr;
    m.aux_width = aux_width;
    PIR_VEC_PUSH(out, m);
}

static void emit_sp_adj(MInstVec *out, int64_t delta, uint32_t loc) {
    if (delta == 0) return;
    emit_add_off(out, RV32_SP, RV32_SP, delta, RV32_SCRATCH_GP1, loc);
}

static void emit_rv64_epilogue(MInstVec *out, const MFunc *mf,
                               const MPReg *cs_fp, uint32_t n_cs_fp, const int64_t *cs_fp_off,
                               const MPReg *cs_gp, uint32_t n_cs_gp, const int64_t *cs_gp_off,
                               bool need_ra, int64_t ra_off, bool use_fp, int64_t s0_off,
                               MPReg frame_base, int64_t frame_bias, uint64_t total_frame,
                               uint32_t loc) {
    for (uint32_t i = 0u; i < n_cs_fp; ++i) {
        emit_mem_at_off(out, true, cs_fp[i], frame_base, frame_bias + cs_fp_off[i],
                        8u, true, RV32_SCRATCH_GP1, loc);
    }
    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
        emit_mem_at_off(out, true, cs_gp[i], frame_base, frame_bias + cs_gp_off[i],
                        8u, true, RV32_SCRATCH_GP1, loc);
    }
    if (need_ra) {
        emit_mem_at_off(out, true, RV32_RA, frame_base, frame_bias + ra_off,
                        8u, true, RV32_SCRATCH_GP1, loc);
    }
    if (use_fp) {
        if (!mf->has_alloca_dyn) {
            emit_mem_at_off(out, true, RV32_FP_REG, RV32_FP_REG, s0_off,
                            8u, true, RV32_SCRATCH_GP1, loc);
            emit_sp_adj(out, (int64_t)total_frame, loc);
        } else {
            /* Load saved s0 BEFORE raising sp (RISC-V psABI forbids reading below sp). */
            PIR_VEC_PUSH(out, minst_make_2(MI_RV32_MV, 8u, loc,
                mop_preg_def(RV32_SCRATCH_GP0), mop_preg_use(RV32_FP_REG)));
            emit_mem_at_off(out, true, RV32_FP_REG, RV32_SCRATCH_GP0, s0_off,
                            8u, true, RV32_SCRATCH_GP1, loc);
            PIR_VEC_PUSH(out, minst_make_2(MI_RV32_MV, 8u, loc,
                mop_preg_def(RV32_SP), mop_preg_use(RV32_SCRATCH_GP0)));
        }
    } else {
        emit_sp_adj(out, (int64_t)total_frame, loc);
    }
}

/* =========================================================================
 * Fast-Path Leaf Shrink-Wrapping (RV64 & LoongArch64)
 * =========================================================================
 * Same block-layout transformation as ARM64/x86_64 for SP-based frames:
 *   block 0: entry check (using caller-saved arg regs directly) -> bcc 1 / 2
 *   block 1: cloned early-return block (NO epilogue, pure `ret`)
 *   block 2: prologue + deferred callee-saved arg copies -> j (slow_orig + 2)
 *   blocks 3..N+1: original blocks 1..N-1 (with full epilogues preserved)
 */
static bool rv64_sw_is_cs_gp(MPReg p, const void *ctx) {
    (void)ctx;
    if (rv32_is_fp_preg(p)) return false;
    return p == RV32_S1 || (p >= RV32_GP(18u) && p <= RV32_GP(27u));
}

static bool rv64_sw_is_cs_fp(MPReg p, const void *ctx) {
    (void)ctx;
    if (!rv32_is_fp_preg(p)) return false;
    uint32_t r = rv32_reg_num(p);
    return (r >= 8u && r <= 9u) || (r >= 18u && r <= 27u);
}

static bool rv64_sw_is_safe_arg_gp(MPReg p, const void *ctx) {
    (void)ctx;
    if (rv32_is_fp_preg(p)) return false;
    return (p >= RV32_T0 && p <= RV32_T2) || (p >= RV32_A0 && p <= RV32_A7) || p == RV32_T3;
}

static bool rv64_sw_check_gp_reg(MPReg p, bool is_def, MOpcode op, const void *ctx) {
    (void)op; (void)ctx;
    if (p == RV32_ZERO) return !is_def;
    if (p == RV32_RA || p == RV32_SP || p == RV32_GP_REG || p == RV32_TP || p == RV32_S0 ||
        p == RV32_SCRATCH_GP0 || p == RV32_SCRATCH_GP1 || p == RV32_SCRATCH_GP2) {
        return false;
    }
    return true;
}

static bool rv64_sw_inst_allowed(const MInst *ins, bool allow_branch) {
    if (ins->is_call || ins->is_volatile) return false;
    if (ins->width >= 16u || ins->arr != MARR_NONE) return false;
    switch ((unsigned)ins->op) {
        case MI_NOP:
        case MI_COPY:
        case MI_RV32_LI:
        case MI_RV32_MV:
        case MI_RV32_LD:
        case MI_RV32_FLD:
        case MI_RV32_ADD:
        case MI_RV32_ADDI:
        case MI_RV32_SUB:
        case MI_RV32_AND:
        case MI_RV32_ANDI:
        case MI_RV32_OR:
        case MI_RV32_ORI:
        case MI_RV32_XOR:
        case MI_RV32_XORI:
        case MI_RV32_SLL:
        case MI_RV32_SLLI:
        case MI_RV32_SRL:
        case MI_RV32_SRLI:
        case MI_RV32_SRA:
        case MI_RV32_SRAI:
        case MI_RV32_SLT:
        case MI_RV32_SLTI:
        case MI_RV32_SLTU:
        case MI_RV32_SLTIU:
        case MI_RV32_SEQZ:
        case MI_RV32_SNEZ:
        case MI_RV32_FMV_RR:
            return true;
        case MI_RV32_BCC:
            return allow_branch;
        default:
            return false;
    }
}

/* Prove that `reg` is unconditionally overwritten before any read on entry to `blk_id`. */
static bool rv64_sw_reg_dead_on_entry(const MFunc *mf, uint32_t blk_id, MPReg reg) {
    for (uint32_t hop = 0u; hop < 2u; ++hop) {
        if (blk_id >= mf->blocks.len) return false;
        const MBlock *blk = &mf->blocks.data[blk_id];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_RV32_J && ins->op_count == 1u && ins->ops[0].kind == MOP_BLOCK) {
                blk_id = ins->ops[0].u.block_id;
                goto next_hop;
            }
            if (ins->is_call || ins->op == MI_RV32_CALL || ins->op == MI_RV32_CALL_IND ||
                ins->op == MI_RV32_TLS_ADDR || ins->op == MI_RV32_RET ||
                ins->op == MI_RV32_BCC || ins->op == MI_RV32_SWITCH_TBL) {
                return false;
            }
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use &&
                    ins->ops[k].u.preg == reg) {
                    return false;
                }
            }
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def &&
                    ins->ops[k].u.preg == reg) {
                    return true;
                }
            }
        }
        return false;
    next_hop:;
    }
    return false;
}

static bool rv64_sw_match_cond_br(const MInst *ins, uint32_t *out_tgt_op_idx) {
    if (ins->op == MI_RV32_BCC && ins->op_count == 4u && ins->ops[3].kind == MOP_BLOCK) {
        *out_tgt_op_idx = 3u;
        return true;
    }
    return false;
}

static bool rv64_sw_is_early_term(const MInst *ins) {
    return ins->op == MI_RV32_RET;
}

static bool rv64_try_shrink_wrap(MFunc *mf, bool need_frame, bool use_fp, bool has_dbg,
                                 uint64_t total_frame) {
    if (!need_frame || use_fp || has_dbg || mf->dbg_vars.len > 0u ||
        mf->is_variadic || mf->has_alloca_dyn || mf->has_returns_twice_call ||
        total_frame == 0u || total_frame > 2047u || mf->blocks.len < 2u) {
        return false;
    }
    static const PirShrinkWrapSpec spec = {
        .ctx                 = NULL,
        .max_b0              = 24u,
        .max_early           = 8u,
        .max_copies          = 10u,
        .max_chain           = 1u,
        .max_gp_regs         = 32u,
        .mov_rr_op           = MI_RV32_MV,
        .check_copy_width    = false,
        .uncond_br_op        = MI_RV32_J,
        .uncond_br_width     = 8u,
        .li_retarget_op      = MI_RV32_LI,
        .li_retarget_scratch = RV32_SCRATCH_GP0,
        .is_fp_preg          = rv32_is_fp_preg,
        .reg_num             = rv32_reg_num,
        .is_cs_gp            = rv64_sw_is_cs_gp,
        .is_cs_fp            = rv64_sw_is_cs_fp,
        .is_safe_arg_gp      = rv64_sw_is_safe_arg_gp,
        .check_gp_reg        = rv64_sw_check_gp_reg,
        .op_needs_64         = NULL,
        .inst_allowed        = rv64_sw_inst_allowed,
        .match_cond_br       = rv64_sw_match_cond_br,
        .is_early_term       = rv64_sw_is_early_term,
        .is_uncond_term      = NULL,
        .reject_func_inst    = NULL,
        .reg_dead_on_entry   = rv64_sw_reg_dead_on_entry,
    };
    return pir_frame_try_shrink_wrap(mf, &spec, NULL, NULL);
}

static bool rv64_td_forbid_disp(const MInst *ins) {
    return ins->op == MI_RV32_CALL || ins->op == MI_RV32_CALL_IND ||
           ins->op == MI_RV32_RET || ins->op == MI_RV32_UNIMP ||
           ins->op == MI_RV32_TLS_ADDR;
}

static bool rv64_td_is_cond_br(const MInst *ins, uint32_t *tgt_op_idx) {
    if (ins->op == MI_RV32_BCC && ins->op_count >= 4u && ins->ops[3].kind == MOP_BLOCK) {
        if (tgt_op_idx) *tgt_op_idx = 3u;
        return true;
    }
    return false;
}

static void rv64_td_invert_cond_br(MInst *ins) {
    ins->ops[2].u.cond = pir_asm_invert_cond(ins->ops[2].u.cond);
}

static bool rv64_post_ra_is_pure(const MInst *ins) {
    if (ins->op_count < 2u || ins->ops[0].kind != MOP_PREG || !ins->ops[0].is_def) return false;
    MPReg rd = ins->ops[0].u.preg;
    if (rd == RV32_SP || rd == RV32_ZERO) return false;
    if (ins->op == MI_RV32_MV) return ins->op_count == 2u; /* Exclude 5-op Zicond conditional MV */
    return ins->op == MI_RV32_LI   || ins->op == MI_RV32_FMV_RR ||
           ins->op == MI_RV32_ADDI || ins->op == MI_RV32_ADD    || ins->op == MI_RV32_SUB  ||
           ins->op == MI_RV32_SLLI || ins->op == MI_RV32_SRLI   || ins->op == MI_RV32_SRAI ||
           ins->op == MI_RV32_ANDI || ins->op == MI_RV32_ORI    || ins->op == MI_RV32_XORI ||
           ins->op == MI_RV32_AND  || ins->op == MI_RV32_OR     || ins->op == MI_RV32_XOR  ||
           ins->op == MI_RV32_SLT  || ins->op == MI_RV32_SLTI   ||
           ins->op == MI_RV32_SLTU || ins->op == MI_RV32_SLTIU  ||
           ins->op == MI_RV32_SEQZ || ins->op == MI_RV32_SNEZ;
}

bool pir_rv64_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    MPReg cs_gp[16];
    uint32_t n_cs_gp = 0u;
    if ((mf->used_callee_gp_mask & (1u << 9u)) != 0u) cs_gp[n_cs_gp++] = RV32_S1;
    for (uint32_t r = 18u; r <= 27u; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) cs_gp[n_cs_gp++] = RV32_GP(r);
    }

    MPReg cs_fp[16];
    uint32_t n_cs_fp = 0u;
    for (uint32_t r = 8u; r <= 9u; ++r) {
        if ((mf->used_callee_fp_mask & (1u << r)) != 0u) cs_fp[n_cs_fp++] = RV32_FP(r);
    }
    for (uint32_t r = 18u; r <= 27u; ++r) {
        if ((mf->used_callee_fp_mask & (1u << r)) != 0u) cs_fp[n_cs_fp++] = RV32_FP(r);
    }

    uint64_t va_save_bytes = 0u;
    if (mf->is_variadic && mf->va_fixed_gp < 8u) {
        va_save_bytes = (uint64_t)(8u - mf->va_fixed_gp) * 8u;
    }

    bool has_dbg    = (mf->pir_fn && mf->pir_fn->dbg_id != PIR_INVALID_ID);
    bool need_frame = has_dbg || mf->has_calls || mf->has_alloca_dyn || mf->is_variadic ||
                      mf->slots.len > 0u || n_cs_gp > 0u || n_cs_fp > 0u ||
                      mf->max_out_args_bytes > 0u;
    bool need_ra    = mf->has_calls;
    bool use_fp     = has_dbg || mf->has_alloca_dyn || mf->is_variadic;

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
            if (need_ra) { cur_neg += 8u; ra_off = -(int64_t)cur_neg; }
            if (use_fp)  { cur_neg += 8u; s0_off = -(int64_t)cur_neg; }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                cur_neg += 8u;
                cs_gp_off[i] = -(int64_t)cur_neg;
            }
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                cur_neg += 8u;
                cs_fp_off[i] = -(int64_t)cur_neg;
            }
            pir_frame_layout_slots_neg(mf, &cur_neg, 0, 1u, 16u, 64u);
        }
        total_frame = need_frame ? pir_frame_align_up_u64(cur_neg + static_out, 16u) : 0u;
        if (!need_frame || use_fp || total_frame <= 2047u) break;
        use_fp = true;
    }
    mf->local_frame_size = total_frame;
    mf->omit_fp = !(need_frame && use_fp);

    MPReg   frame_base = (need_frame && use_fp) ? RV32_FP_REG : RV32_SP;
    int64_t frame_bias = (need_frame && !use_fp) ? (int64_t)total_frame : 0;

    bool shrink_wrapped = rv64_try_shrink_wrap(mf, need_frame, use_fp, has_dbg, total_frame);
    uint32_t prologue_blk  = shrink_wrapped ? 2u : 0u;
    uint32_t early_ret_blk = shrink_wrapped ? 1u : UINT32_MAX;

    /* Plan multi-return epilogue tail-merging: when a full epilogue (excluding `ret`) has >= 3
     * instructions and >= 2 non-early-return MI_RV32_RET sites require it, emit ONE shared
     * epilogue block at the end of the function and branch to it with a single `j`.
     * Never merges shrink-wrapped early-return blocks. */
    uint32_t orig_nblks     = mf->blocks.len;
    uint32_t shared_epi_blk = UINT32_MAX;
    if (need_frame) {
        MInstVec tmp_epi = {0};
        emit_rv64_epilogue(&tmp_epi, mf, cs_fp, n_cs_fp, cs_fp_off,
                           cs_gp, n_cs_gp, cs_gp_off,
                           need_ra, ra_off, use_fp, s0_off,
                           frame_base, frame_bias, total_frame, 0u);
        uint32_t epi_len = tmp_epi.len;
        PIR_VEC_FREE(&tmp_epi);

        uint32_t n_ret = 0u;
        for (uint32_t b = 0u; b < orig_nblks; ++b) {
            if (b == early_ret_blk) continue;
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (blk->insts.data[j].op == MI_RV32_RET) n_ret++;
            }
        }
        if (epi_len >= 3u && n_ret >= 2u) {
            shared_epi_blk = orig_nblks;
        }
    }

    for (uint32_t b = 0u; b < orig_nblks; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == prologue_blk && need_frame) {
            emit_sp_adj(&out, -(int64_t)total_frame, 0u);
            if (use_fp) {
                if (need_ra) {
                    emit_mem_at_off(&out, false, RV32_RA, RV32_SP, (int64_t)total_frame + ra_off,
                                    8u, true, RV32_SCRATCH_GP1, 0u);
                }
                emit_mem_at_off(&out, false, RV32_FP_REG, RV32_SP, (int64_t)total_frame + s0_off,
                                8u, true, RV32_SCRATCH_GP1, 0u);
                emit_add_off(&out, RV32_FP_REG, RV32_SP, (int64_t)total_frame, RV32_SCRATCH_GP1, 0u);
            } else if (need_ra) {
                emit_mem_at_off(&out, false, RV32_RA, RV32_SP, frame_bias + ra_off,
                                8u, true, RV32_SCRATCH_GP1, 0u);
            }
            if (mf->is_variadic && mf->va_fixed_gp < 8u) {
                for (uint32_t r = mf->va_fixed_gp; r < 8u; ++r) {
                    int64_t off = -(int64_t)((8u - r) * 8u);
                    emit_mem_at_off(&out, false, RV32_GP(10u + r), RV32_FP_REG, off,
                                    8u, true, RV32_SCRATCH_GP1, 0u);
                }
            }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_mem_at_off(&out, false, cs_gp[i], frame_base, frame_bias + cs_gp_off[i],
                                8u, true, RV32_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                emit_mem_at_off(&out, false, cs_fp[i], frame_base, frame_bias + cs_fp_off[i],
                                8u, true, RV32_SCRATCH_GP1, 0u);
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
                    if (ins.width >= 16u) {
                        /* Keep as MI_COPY width >= 16u for vector register copy
                         * (vori.b on LoongArch64 LSX, vmv1r.v on RV64 RVV). */
                        PIR_VEC_PUSH(&out, ins);
                    } else if (rv32_is_fp_preg(d)) {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_FMV_RR, ins.width == 4u ? 4u : 8u, loc,
                            mop_preg_def(d), mop_preg_use(s)));
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 8u, loc,
                            mop_preg_def(d), mop_preg_use(s)));
                    }
                }
            } else if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = frame_bias + mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                /* Spill loads (op_count==2) are 8B GP or 4B/8B/16B/32B/64B FP/vec; direct alloca loads carry width/is_signed/arr. */
                bool is_s = (ins.op_count >= 3u) ? ins.is_signed : true;
                uint8_t w = (ins.op_count >= 3u || rv32_is_fp_preg(dst)) ? ins.width : 8u;
                uint32_t o0 = out.len;
                if (w >= 16u || ins.arr != MARR_NONE) {
                    bool is_rv64 = (mf->target && mf->target->arch == PIR_ARCH_RV64);
                    bool is_spill = (is_rv64 && ins.op_count == 2u && ins.arr == MARR_NONE && w >= 16u);
                    MVecArr use_arr = is_spill ? rv64_find_nearby_vec_arr(blk, j, w, true) : ins.arr;
                    uint8_t aw = is_spill ? 0xFFu : (is_rv64 ? ins.aux_width : 0u);
                    emit_vec_mem_at_off(&out, true, dst, frame_base, off, w, use_arr, aw, RV32_SCRATCH_GP1, loc);
                } else {
                    emit_mem_at_off(&out, true, dst, frame_base, off, w, is_s, RV32_SCRATCH_GP1, loc);
                }
                if (ins.is_volatile) {
                    for (uint32_t k = o0; k < out.len; ++k) out.data[k].is_volatile = true;
                }
            } else if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = frame_bias + mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                uint8_t w = (ins.op_count >= 3u || rv32_is_fp_preg(src)) ? ins.width : 8u;
                MPReg sc = (src == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP2 : RV32_SCRATCH_GP1;
                uint32_t o0 = out.len;
                if (w >= 16u || ins.arr != MARR_NONE) {
                    bool is_rv64 = (mf->target && mf->target->arch == PIR_ARCH_RV64);
                    bool is_spill = (is_rv64 && ins.op_count == 2u && ins.arr == MARR_NONE && w >= 16u);
                    MVecArr use_arr = is_spill ? rv64_find_nearby_vec_arr(blk, j, w, false) : ins.arr;
                    uint8_t aw = is_spill ? 0xFFu : (is_rv64 ? ins.aux_width : 0u);
                    emit_vec_mem_at_off(&out, false, src, frame_base, off, w, use_arr, aw, sc, loc);
                } else {
                    emit_mem_at_off(&out, false, src, frame_base, off, w, false, sc, loc);
                }
                if (ins.is_volatile) {
                    for (uint32_t k = o0; k < out.len; ++k) out.data[k].is_volatile = true;
                }
            } else if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = frame_bias + mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                emit_add_off(&out, dst, frame_base, off, RV32_SCRATCH_GP1, loc);
            } else if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = frame_bias + ins.ops[1].u.imm;
                if (ins.width >= 16u || ins.arr != MARR_NONE) {
                    emit_vec_mem_at_off(&out, true, dst, frame_base, off, ins.width, ins.arr, 0u, RV32_SCRATCH_GP1, loc);
                } else {
                    emit_mem_at_off(&out, true, dst, frame_base, off, ins.width, true, RV32_SCRATCH_GP1, loc);
                }
            } else if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                MPReg sc = (src == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP2 : RV32_SCRATCH_GP1;
                if (ins.width >= 16u || ins.arr != MARR_NONE) {
                    emit_vec_mem_at_off(&out, false, src, RV32_SP, ins.ops[1].u.imm, ins.width, ins.arr, 0u, sc, loc);
                } else {
                    emit_mem_at_off(&out, false, src, RV32_SP, ins.ops[1].u.imm, ins.width, false, sc, loc);
                }
            } else if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn) emit_sp_adj(&out, -ins.ops[0].u.imm, loc);
            } else if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) emit_sp_adj(&out, ins.ops[0].u.imm, loc);
            } else if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                int64_t va_off = (mf->va_fixed_gp < 8u)
                                 ? -(int64_t)((8u - mf->va_fixed_gp) * 8u)
                                 : (int64_t)mf->va_fixed_stack_bytes;
                MPReg tmp = (ap == RV32_SCRATCH_GP0) ? RV32_SCRATCH_GP1 : RV32_SCRATCH_GP0;
                emit_add_off(&out, tmp, RV32_FP_REG, va_off, tmp, loc);
                emit_mem_at_off(&out, false, tmp, ap, 0, 8u, false, RV32_SCRATCH_GP2, loc);
            } else if (ins.op == MI_RV32_RET) {
                if (need_frame && b != early_ret_blk) {
                    if (shared_epi_blk != UINT32_MAX) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_RV32_J, 8u, loc, mop_block(shared_epi_blk)));
                        continue;
                    }
                    emit_rv64_epilogue(&out, mf, cs_fp, n_cs_fp, cs_fp_off,
                                       cs_gp, n_cs_gp, cs_gp_off,
                                       need_ra, ra_off, use_fp, s0_off,
                                       frame_base, frame_bias, total_frame, loc);
                }
                PIR_VEC_PUSH(&out, ins);
            } else {
                PIR_VEC_PUSH(&out, ins);
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }

    if (shared_epi_blk != UINT32_MAX) {
        MBlock eb;
        memset(&eb, 0, sizeof(eb));
        eb.id    = shared_epi_blk;
        eb.label = "epilogue";
        emit_rv64_epilogue(&eb.insts, mf, cs_fp, n_cs_fp, cs_fp_off,
                           cs_gp, n_cs_gp, cs_gp_off,
                           need_ra, ra_off, use_fp, s0_off,
                           frame_base, frame_bias, total_frame, 0u);
        PIR_VEC_PUSH(&eb.insts, minst_make(MI_RV32_RET, 8u, 0u));
        PIR_VEC_PUSH(&mf->blocks, eb);
    }

    /* Post-RA local peephole:
     *   1. Redundant 64-bit ADDI 0, self-MV/FMV, constant subword ext fold.
     *   2. Redundant addiw rd, rs, 0 (sext.w) when rs is already known sign-extended i32 in block.
     *   3. Copy propagation of single-use immediate MV tmp, src -> op(..., src) (e.g. mv t4, sp; add).
     *   4. Redundant LI with identical known constant in block.
     *   5. Dead pure defs overwritten before any read in the same block.
     *   6. Branch inversion for fallthrough & hot loop back-edges.
     */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];

        /* Pass A: Forward tracking of known-sext32, subword ext, and known-const GP pregs within block. */
        enum {
            RV64_PA_ZEXT8  = 1u << 0,
            RV64_PA_ZEXT16 = 1u << 1,
            RV64_PA_SEXT8  = 1u << 2,
            RV64_PA_SEXT16 = 1u << 3
        };
        bool     sext32_known[32];
        uint8_t  sub_ext[32];
        uint32_t last_uld_idx[32];
        bool     const_known[32];
        int64_t  const_val[32];
        memset(sext32_known, 0, sizeof(sext32_known));
        memset(sub_ext, 0, sizeof(sub_ext));
        memset(const_known, 0, sizeof(const_known));
        memset(const_val, 0, sizeof(const_val));
        for (uint32_t r = 0u; r < 32u; ++r) last_uld_idx[r] = UINT32_MAX;
        sext32_known[0] = true;
        sub_ext[0]      = (uint8_t)(RV64_PA_ZEXT8 | RV64_PA_ZEXT16 | RV64_PA_SEXT8 | RV64_PA_SEXT16);
        const_known[0]  = true;
        const_val[0]    = 0;

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;

            /* Eliminate self-MV / self-FMV / self-COPY. */
            if (((ins->op == MI_RV32_MV && ins->op_count == 2u) ||
                 ins->op == MI_RV32_FMV_RR || ins->op == MI_COPY) && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[0].u.preg == ins->ops[1].u.preg) {
                ins->op = MI_NOP;
                continue;
            }

            /* 64-bit ADDI rd, rs, 0 -> NOP or MV. */
            if (ins->op == MI_RV32_ADDI && ins->width == 8u && ins->op_count >= 3u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0) {
                if (ins->ops[0].u.preg == ins->ops[1].u.preg) {
                    ins->op = MI_NOP;
                    continue;
                }
                ins->op = MI_RV32_MV;
                ins->op_count = 2u;
            }

            /* Redundant 32-bit ADDIW rd, rs, 0 (sext.w) when rs is already known sext32. */
            if (ins->op == MI_RV32_ADDI && ins->width == 4u && ins->op_count >= 3u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0 &&
                !rv32_is_fp_preg(ins->ops[1].u.preg)) {
                uint32_t snum = rv32_reg_num(ins->ops[1].u.preg) & 31u;
                if (sext32_known[snum]) {
                    if (ins->ops[0].u.preg == ins->ops[1].u.preg) {
                        ins->op = MI_NOP;
                        continue;
                    }
                    ins->op = MI_RV32_MV;
                    ins->width = 8u;
                    ins->op_count = 2u;
                }
            }

            /* Subword extension elision & lhu/lbu + sext -> lh/lb fusion:
             *   slli tmp, rs, 48/56; ...; srli/srai rd, tmp, 48/56 */
            if (ins->op == MI_RV32_SLLI && ins->width == 8u && ins->op_count >= 3u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[2].kind == MOP_IMM &&
                (ins->ops[2].u.imm == 48 || ins->ops[2].u.imm == 56) &&
                !rv32_is_fp_preg(ins->ops[0].u.preg) && !rv32_is_fp_preg(ins->ops[1].u.preg)) {
                MPReg tmp_r = ins->ops[0].u.preg;
                MPReg rs_r  = ins->ops[1].u.preg;
                int64_t sh  = ins->ops[2].u.imm;
                uint32_t snum = rv32_reg_num(rs_r) & 31u;
                uint32_t wlim = (j + 6u < blk->insts.len) ? (j + 6u) : blk->insts.len;
                bool rs_read_mid = false;
                for (uint32_t j2 = j + 1u; j2 < wlim; ++j2) {
                    MInst *i2 = &blk->insts.data[j2];
                    if (i2->op == MI_NOP) continue;
                    if (i2->is_call || i2->op == MI_RV32_BCC || i2->op == MI_RV32_J ||
                        i2->op == MI_RV32_RET || i2->op == MI_RV32_SWITCH_TBL ||
                        i2->op == MI_RV32_ATOMIC_RMW || i2->op == MI_RV32_ATOMIC_CAS) {
                        break;
                    }
                    if ((i2->op == MI_RV32_SRLI || i2->op == MI_RV32_SRAI) && i2->width == 8u &&
                        i2->op_count >= 3u &&
                        i2->ops[0].kind == MOP_PREG && !rv32_is_fp_preg(i2->ops[0].u.preg) &&
                        i2->ops[1].kind == MOP_PREG && i2->ops[1].u.preg == tmp_r &&
                        i2->ops[2].kind == MOP_IMM && i2->ops[2].u.imm == sh) {
                        MPReg rd_r = i2->ops[0].u.preg;
                        /* Verify tmp_r is dead after i2 (either rd_r == tmp_r or overwritten before read). */
                        bool tmp_dead = (rd_r == tmp_r);
                        if (!tmp_dead) {
                            for (uint32_t k = j2 + 1u; k < blk->insts.len; ++k) {
                                const MInst *nk = &blk->insts.data[k];
                                if (nk->op == MI_NOP) continue;
                                if (nk->is_call || nk->op == MI_RV32_BCC || nk->op == MI_RV32_J ||
                                    nk->op == MI_RV32_RET || nk->op == MI_RV32_SWITCH_TBL ||
                                    nk->op == MI_RV32_ATOMIC_RMW || nk->op == MI_RV32_ATOMIC_CAS) break;
                                bool r_tmp = false, w_tmp = false;
                                for (uint32_t oi = 0u; oi < nk->op_count; ++oi) {
                                    if (nk->ops[oi].kind == MOP_PREG && nk->ops[oi].u.preg == tmp_r) {
                                        if (nk->ops[oi].is_use) r_tmp = true;
                                        if (nk->ops[oi].is_def) w_tmp = true;
                                    }
                                }
                                if (r_tmp) break;
                                if (w_tmp) { tmp_dead = true; break; }
                            }
                        }
                        if (tmp_dead) {
                            uint8_t need_ext = (i2->op == MI_RV32_SRLI)
                                ? (uint8_t)((sh == 48) ? RV64_PA_ZEXT16 : RV64_PA_ZEXT8)
                                : (uint8_t)((sh == 48) ? RV64_PA_SEXT16 : RV64_PA_SEXT8);
                            bool elide = ((sub_ext[snum] & need_ext) != 0u);
                            if (!elide && i2->op == MI_RV32_SRAI && !rs_read_mid &&
                                last_uld_idx[snum] != UINT32_MAX) {
                                MInst *ld = &blk->insts.data[last_uld_idx[snum]];
                                if (ld->op == MI_RV32_LD && !ld->is_signed &&
                                    ((sh == 48 && ld->width == 2u) || (sh == 56 && ld->width == 1u))) {
                                    /* Verify rs_r is dead after i2 so changing lhu->lh cannot affect later uses. */
                                    bool rs_dead = (rd_r == rs_r) || (tmp_r == rs_r);
                                    if (!rs_dead) {
                                        for (uint32_t k = j2 + 1u; k < blk->insts.len; ++k) {
                                            const MInst *nk = &blk->insts.data[k];
                                            if (nk->op == MI_NOP) continue;
                                            if (nk->is_call || nk->op == MI_RV32_BCC || nk->op == MI_RV32_J ||
                                                nk->op == MI_RV32_RET || nk->op == MI_RV32_SWITCH_TBL ||
                                                nk->op == MI_RV32_ATOMIC_RMW || nk->op == MI_RV32_ATOMIC_CAS) break;
                                            bool r_rs = false, w_rs = false;
                                            for (uint32_t oi = 0u; oi < nk->op_count; ++oi) {
                                                if (nk->ops[oi].kind == MOP_PREG && nk->ops[oi].u.preg == rs_r) {
                                                    if (nk->ops[oi].is_use) r_rs = true;
                                                    if (nk->ops[oi].is_def) w_rs = true;
                                                }
                                            }
                                            if (r_rs) break;
                                            if (w_rs) { rs_dead = true; break; }
                                        }
                                    }
                                    if (rs_dead) {
                                        ld->is_signed = true;
                                        sub_ext[snum] = (ld->width == 1u)
                                            ? (uint8_t)(RV64_PA_SEXT8 | RV64_PA_SEXT16)
                                            : (uint8_t)RV64_PA_SEXT16;
                                        last_uld_idx[snum] = UINT32_MAX;
                                        elide = true;
                                    }
                                }
                            }
                            if (elide) {
                                ins->op = MI_NOP;
                                if (rd_r == rs_r) {
                                    i2->op = MI_NOP;
                                } else {
                                    i2->op = MI_RV32_MV;
                                    i2->width = 8u;
                                    i2->op_count = 2u;
                                    i2->ops[1] = mop_preg_use(rs_r);
                                }
                                break;
                            }
                        }
                        break;
                    }
                    bool stop_scan = false;
                    for (uint32_t oi = 0u; oi < i2->op_count; ++oi) {
                        if (i2->ops[oi].kind != MOP_PREG) continue;
                        if (i2->ops[oi].u.preg == tmp_r) { stop_scan = true; break; }
                        if (i2->ops[oi].u.preg == rs_r) {
                            if (i2->ops[oi].is_def) { stop_scan = true; break; }
                            if (i2->ops[oi].is_use) rs_read_mid = true;
                        }
                    }
                    if (stop_scan) break;
                }
                if (ins->op == MI_NOP) continue;
            }

            /* Fold LI r, imm; SLLI r, r, sh; SRAI/SRLI r, r, sh (sh=32,48,56) -> LI r, ext(imm). */
            if (ins->op == MI_RV32_LI && j + 2u < blk->insts.len &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_IMM) {
                MPReg r = ins->ops[0].u.preg;
                MInst *i1 = &blk->insts.data[j + 1u];
                MInst *i2 = &blk->insts.data[j + 2u];
                if (i1->op == MI_RV32_SLLI && i1->width == 8u &&
                    (i2->op == MI_RV32_SRAI || i2->op == MI_RV32_SRLI) && i2->width == 8u &&
                    i1->ops[0].kind == MOP_PREG && i1->ops[0].u.preg == r &&
                    i1->ops[1].kind == MOP_PREG && i1->ops[1].u.preg == r &&
                    i2->ops[0].kind == MOP_PREG && i2->ops[0].u.preg == r &&
                    i2->ops[1].kind == MOP_PREG && i2->ops[1].u.preg == r &&
                    i1->ops[2].kind == MOP_IMM && i2->ops[2].kind == MOP_IMM &&
                    i1->ops[2].u.imm == i2->ops[2].u.imm &&
                    (i1->ops[2].u.imm == 32 || i1->ops[2].u.imm == 48 || i1->ops[2].u.imm == 56)) {
                    uint64_t u = (uint64_t)ins->ops[1].u.imm;
                    int64_t nv;
                    if (i1->ops[2].u.imm == 32) {
                        nv = (i2->op == MI_RV32_SRAI) ? (int64_t)(int32_t)u : (int64_t)(uint32_t)u;
                    } else if (i1->ops[2].u.imm == 48) {
                        nv = (i2->op == MI_RV32_SRAI) ? (int64_t)(int16_t)u : (int64_t)(uint16_t)u;
                    } else {
                        nv = (i2->op == MI_RV32_SRAI) ? (int64_t)(int8_t)u : (int64_t)(uint8_t)u;
                    }
                    ins->ops[1].u.imm = nv;
                    i1->op = MI_NOP;
                    i2->op = MI_NOP;
                }
            }

            /* Redundant identical LI rd, imm when rd already holds imm. */
            if (ins->op == MI_RV32_LI && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_IMM &&
                !rv32_is_fp_preg(ins->ops[0].u.preg)) {
                uint32_t dnum = rv32_reg_num(ins->ops[0].u.preg) & 31u;
                if (const_known[dnum] && const_val[dnum] == ins->ops[1].u.imm) {
                    ins->op = MI_NOP;
                    continue;
                }
            }

            /* Any read of a GP reg invalidates its pending unsigned-load fusion candidate. */
            for (uint32_t oi = 0u; oi < ins->op_count; ++oi) {
                if (ins->ops[oi].kind == MOP_PREG && ins->ops[oi].is_use &&
                    !rv32_is_fp_preg(ins->ops[oi].u.preg)) {
                    last_uld_idx[rv32_reg_num(ins->ops[oi].u.preg) & 31u] = UINT32_MAX;
                }
            }

            /* Update known state for defined registers. */
            if (ins->is_call) {
                /* Caller-saved regs clobbered (ra, t0..t6, a0..a7). */
                for (uint32_t r = 1u; r < 32u; ++r) {
                    if (r == 2u || r == 3u || r == 4u || r == 8u || r == 9u || (r >= 18u && r <= 27u)) {
                        continue;
                    }
                    sext32_known[r] = false;
                    sub_ext[r]      = 0u;
                    last_uld_idx[r] = UINT32_MAX;
                    const_known[r]  = false;
                }
                continue;
            }
            if (ins->op == MI_RV32_ATOMIC_RMW || ins->op == MI_RV32_ATOMIC_CAS ||
                ins->op == MI_RV32_SWITCH_TBL) {
                memset(sext32_known, 0, sizeof(sext32_known));
                memset(sub_ext, 0, sizeof(sub_ext));
                memset(const_known, 0, sizeof(const_known));
                for (uint32_t r = 0u; r < 32u; ++r) last_uld_idx[r] = UINT32_MAX;
                sext32_known[0] = true;
                sub_ext[0]      = (uint8_t)(RV64_PA_ZEXT8 | RV64_PA_ZEXT16 | RV64_PA_SEXT8 | RV64_PA_SEXT16);
                const_known[0]  = true;
                continue;
            }

            if (ins->op >= MI_VEC_LD && ins->op <= MI_VEC_ABI_COPY) {
                for (uint32_t sr = 29u; sr <= 31u; ++sr) {
                    sext32_known[sr] = false;
                    sub_ext[sr]      = 0u;
                    last_uld_idx[sr] = UINT32_MAX;
                    const_known[sr]  = false;
                }
            }
            if ((ins->op == MI_RV32_SYM_ADDR && ins->op_count >= 2u &&
                 ins->ops[1].kind == MOP_SYM &&
                 (ins->ops[1].u.sym.offset < -2048 || ins->ops[1].u.sym.offset > 2047)) ||
                (ins->op == MI_RV32_FCVT_WU_F && mf->target &&
                 mf->target->arch == PIR_ARCH_LOONGARCH64)) {
                for (uint32_t sr = 30u; sr <= 31u; ++sr) {
                    sext32_known[sr] = false;
                    sub_ext[sr]      = 0u;
                    last_uld_idx[sr] = UINT32_MAX;
                    const_known[sr]  = false;
                }
            }

            if (ins->op_count > 0u && ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def &&
                !rv32_is_fp_preg(ins->ops[0].u.preg)) {
                uint32_t dnum = rv32_reg_num(ins->ops[0].u.preg) & 31u;
                if (dnum != 0u) {
                    bool new_sext = false;
                    uint8_t new_sub = 0u;
                    uint32_t new_uld = UINT32_MAX;
                    bool new_c = false;
                    int64_t new_v = 0;
                    switch ((unsigned)ins->op) {
                        case MI_RV32_LI:
                            if (ins->ops[1].kind == MOP_IMM) {
                                new_c = true;
                                new_v = ins->ops[1].u.imm;
                                new_sext = (new_v >= INT32_MIN && new_v <= INT32_MAX);
                                if (new_v >= 0 && new_v <= 255)   new_sub |= RV64_PA_ZEXT8;
                                if (new_v >= 0 && new_v <= 65535) new_sub |= RV64_PA_ZEXT16;
                                if (new_v >= INT8_MIN && new_v <= INT8_MAX)   new_sub |= RV64_PA_SEXT8;
                                if (new_v >= INT16_MIN && new_v <= INT16_MAX) new_sub |= RV64_PA_SEXT16;
                            }
                            break;
                        case MI_RV32_MV:
                            if (ins->op_count == 2u && ins->ops[1].kind == MOP_PREG &&
                                !rv32_is_fp_preg(ins->ops[1].u.preg)) {
                                uint32_t snum = rv32_reg_num(ins->ops[1].u.preg) & 31u;
                                new_sext = sext32_known[snum];
                                new_sub  = sub_ext[snum];
                                new_c    = const_known[snum];
                                new_v    = const_val[snum];
                            } else if (ins->op_count == 5u && sext32_known[dnum]) {
                                if (ins->aux_id == 1u) {
                                    new_sext = (ins->width == 4u); /* subw always sext32; 64-bit sub(-INT32_MIN) does not */
                                } else if (ins->ops[1].kind == MOP_IMM) {
                                    int64_t iv = ins->ops[1].u.imm;
                                    new_sext = (iv >= INT32_MIN && iv <= INT32_MAX);
                                    uint8_t isub = 0u;
                                    if (iv >= 0 && iv <= 255)   isub |= RV64_PA_ZEXT8;
                                    if (iv >= 0 && iv <= 65535) isub |= RV64_PA_ZEXT16;
                                    if (iv >= INT8_MIN && iv <= INT8_MAX)   isub |= RV64_PA_SEXT8;
                                    if (iv >= INT16_MIN && iv <= INT16_MAX) isub |= RV64_PA_SEXT16;
                                    new_sub = (uint8_t)(sub_ext[dnum] & isub);
                                } else if (ins->ops[1].kind == MOP_PREG &&
                                           !rv32_is_fp_preg(ins->ops[1].u.preg)) {
                                    uint32_t snum = rv32_reg_num(ins->ops[1].u.preg) & 31u;
                                    new_sext = sext32_known[snum];
                                    new_sub  = (uint8_t)(sub_ext[dnum] & sub_ext[snum]);
                                }
                            }
                            break;
                        case MI_RV32_ADD: case MI_RV32_ADDI: case MI_RV32_SUB:
                        case MI_RV32_MUL: case MI_RV32_DIV:  case MI_RV32_DIVU:
                        case MI_RV32_REM: case MI_RV32_REMU:
                        case MI_RV32_SLL: case MI_RV32_SLLI:
                        case MI_RV32_SRL:
                        case MI_RV32_SRA:
                            new_sext = (ins->width == 4u);
                            break;
                        case MI_RV32_SRLI:
                            new_sext = (ins->width == 4u);
                            if (ins->ops[2].kind == MOP_IMM) {
                                int64_t sh = ins->ops[2].u.imm;
                                if (ins->width == 8u) {
                                    if (sh >= 48) new_sub |= RV64_PA_ZEXT16;
                                    if (sh >= 49) new_sub |= RV64_PA_SEXT16;
                                    if (sh >= 56) new_sub |= RV64_PA_ZEXT8;
                                    if (sh >= 57) new_sub |= RV64_PA_SEXT8;
                                    if (sh >= 33) new_sext = true;
                                } else if (ins->width == 4u) {
                                    if (sh >= 16) new_sub |= RV64_PA_ZEXT16;
                                    if (sh >= 17) new_sub |= RV64_PA_SEXT16;
                                    if (sh >= 24) new_sub |= RV64_PA_ZEXT8;
                                    if (sh >= 25) new_sub |= RV64_PA_SEXT8;
                                }
                            }
                            break;
                        case MI_RV32_SRAI:
                            new_sext = (ins->width == 4u);
                            if (ins->ops[2].kind == MOP_IMM) {
                                int64_t sh = ins->ops[2].u.imm;
                                if (ins->width == 8u) {
                                    if (sh >= 32) new_sext = true;
                                    if (sh >= 48) new_sub |= RV64_PA_SEXT16;
                                    if (sh >= 56) new_sub |= RV64_PA_SEXT8;
                                } else if (ins->width == 4u) {
                                    if (sh >= 16) new_sub |= RV64_PA_SEXT16;
                                    if (sh >= 24) new_sub |= RV64_PA_SEXT8;
                                }
                            }
                            break;
                        case MI_RV32_LD:
                            new_sext = (ins->width < 4u) || (ins->width == 4u && ins->is_signed);
                            if (ins->width == 1u) {
                                if (ins->is_signed) {
                                    new_sub = (uint8_t)(RV64_PA_SEXT8 | RV64_PA_SEXT16);
                                } else {
                                    new_sub = (uint8_t)(RV64_PA_ZEXT8 | RV64_PA_ZEXT16 | RV64_PA_SEXT16);
                                    new_uld = j;
                                }
                            } else if (ins->width == 2u) {
                                if (ins->is_signed) {
                                    new_sub = (uint8_t)RV64_PA_SEXT16;
                                } else {
                                    new_sub = (uint8_t)RV64_PA_ZEXT16;
                                    new_uld = j;
                                }
                            }
                            break;
                        case MI_RV32_ANDI:
                            if (ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm >= 0) {
                                int64_t mask = ins->ops[2].u.imm;
                                new_sext = true;
                                if (mask <= 0xFFFF) new_sub |= RV64_PA_ZEXT16;
                                if (mask <= 0x7FFF) new_sub |= RV64_PA_SEXT16;
                                if (mask <= 0xFF)   new_sub |= RV64_PA_ZEXT8;
                                if (mask <= 0x7F)   new_sub |= RV64_PA_SEXT8;
                            } else if (ins->ops[1].kind == MOP_PREG && !rv32_is_fp_preg(ins->ops[1].u.preg)) {
                                uint32_t snum = rv32_reg_num(ins->ops[1].u.preg) & 31u;
                                new_sext = sext32_known[snum];
                                new_sub  = sub_ext[snum];
                            }
                            break;
                        case MI_RV32_ORI: case MI_RV32_XORI:
                            if (ins->ops[1].kind == MOP_PREG && !rv32_is_fp_preg(ins->ops[1].u.preg)) {
                                new_sext = sext32_known[rv32_reg_num(ins->ops[1].u.preg) & 31u];
                            }
                            break;
                        case MI_RV32_AND: case MI_RV32_OR: case MI_RV32_XOR:
                            if (ins->ops[1].kind == MOP_PREG && ins->ops[2].kind == MOP_PREG &&
                                !rv32_is_fp_preg(ins->ops[1].u.preg) && !rv32_is_fp_preg(ins->ops[2].u.preg)) {
                                uint32_t s1 = rv32_reg_num(ins->ops[1].u.preg) & 31u;
                                uint32_t s2 = rv32_reg_num(ins->ops[2].u.preg) & 31u;
                                new_sext = sext32_known[s1] && sext32_known[s2];
                                new_sub  = (uint8_t)(sub_ext[s1] & sub_ext[s2]);
                            }
                            break;
                        case MI_RV32_SLT: case MI_RV32_SLTI: case MI_RV32_SLTU: case MI_RV32_SLTIU:
                        case MI_RV32_SEQZ: case MI_RV32_SNEZ:
                        case MI_RV32_FEQ: case MI_RV32_FLT: case MI_RV32_FLE:
                            new_sext = true;
                            new_sub  = (uint8_t)(RV64_PA_ZEXT8 | RV64_PA_ZEXT16 | RV64_PA_SEXT8 | RV64_PA_SEXT16);
                            break;
                        case MI_RV32_FCVT_W_F: case MI_RV32_FCVT_WU_F:
                            new_sext = (ins->aux_width == 4u);
                            break;
                        case MI_VEC_EXTRACT:
                            new_sext = (ins->aux_id != 1u && ins->is_signed &&
                                        pir_isel_vec_arr_elem_bytes(ins->arr) <= 4u);
                            break;
                        default:
                            break;
                    }
                    sext32_known[dnum] = new_sext;
                    sub_ext[dnum]      = new_sub;
                    last_uld_idx[dnum] = new_uld;
                    const_known[dnum]  = new_c;
                    const_val[dnum]    = new_v;
                }
            }
        }

        /* Pass B: Immediate single-use MV forwarding (e.g. mv t4, sp; add a5, t4, a5 -> add a5, sp, a5). */
        for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
            MInst *m0 = &blk->insts.data[j];
            if (m0->op != MI_RV32_MV || m0->op_count != 2u ||
                m0->ops[0].kind != MOP_PREG || m0->ops[1].kind != MOP_PREG) continue;
            MPReg rd = m0->ops[0].u.preg;
            MPReg rs = m0->ops[1].u.preg;
            if (rd == RV32_SP || rd == RV32_ZERO || rd == rs || rv32_is_fp_preg(rd)) continue;
            /* Find next non-NOP instruction. */
            uint32_t nj = j + 1u;
            while (nj < blk->insts.len && blk->insts.data[nj].op == MI_NOP) nj++;
            if (nj >= blk->insts.len) continue;
            MInst *m1 = &blk->insts.data[nj];
            if (m1->is_call || m1->op == MI_RV32_RET || m1->op == MI_RV32_SWITCH_TBL ||
                m1->op == MI_RV32_ATOMIC_RMW || m1->op == MI_RV32_ATOMIC_CAS) continue;
            bool m1_uses_rd   = false;
            bool m1_defs_rd   = false;
            bool m1_defuse_rd = false;
            for (uint32_t k = 0u; k < m1->op_count; ++k) {
                if (m1->ops[k].kind == MOP_PREG && m1->ops[k].u.preg == rd) {
                    if (m1->ops[k].is_use) m1_uses_rd = true;
                    if (m1->ops[k].is_def) m1_defs_rd = true;
                    if (m1->ops[k].is_use && m1->ops[k].is_def) m1_defuse_rd = true;
                }
            }
            if (!m1_uses_rd || m1_defuse_rd) continue;
            /* Only forward if rd is dead after m1 (either redefined by m1, or overwritten before read in blk,
             * OR rd is a reserved scratch reg t4/t5/t6 which is never live across blocks). */
            bool rd_dead_after = m1_defs_rd ||
                (rd == RV32_SCRATCH_GP0 || rd == RV32_SCRATCH_GP1 || rd == RV32_SCRATCH_GP2);
            if (!rd_dead_after) {
                for (uint32_t k = nj + 1u; k < blk->insts.len; ++k) {
                    const MInst *nk = &blk->insts.data[k];
                    if (nk->op == MI_NOP) continue;
                    if (nk->is_call || nk->op == MI_RV32_BCC || nk->op == MI_RV32_J ||
                        nk->op == MI_RV32_RET || nk->op == MI_RV32_SWITCH_TBL ||
                        nk->op == MI_RV32_ATOMIC_RMW || nk->op == MI_RV32_ATOMIC_CAS) break;
                    bool reads = false, writes = false;
                    for (uint32_t opi = 0u; opi < nk->op_count; ++opi) {
                        if (nk->ops[opi].kind == MOP_PREG && nk->ops[opi].u.preg == rd) {
                            if (nk->ops[opi].is_use) reads = true;
                            if (nk->ops[opi].is_def) writes = true;
                        }
                    }
                    if (reads) break;
                    if (writes) { rd_dead_after = true; break; }
                }
            }
            if (!rd_dead_after) continue;
            /* If rd is scratch and not redefined by m1, verify no later inst in blk reads rd before write. */
            if (!m1_defs_rd && (rd == RV32_SCRATCH_GP0 || rd == RV32_SCRATCH_GP1 || rd == RV32_SCRATCH_GP2)) {
                bool later_read = false;
                for (uint32_t k = nj + 1u; k < blk->insts.len; ++k) {
                    const MInst *nk = &blk->insts.data[k];
                    if (nk->op == MI_NOP) continue;
                    bool reads = false, writes = false;
                    for (uint32_t opi = 0u; opi < nk->op_count; ++opi) {
                        if (nk->ops[opi].kind == MOP_PREG && nk->ops[opi].u.preg == rd) {
                            if (nk->ops[opi].is_use) reads = true;
                            if (nk->ops[opi].is_def) writes = true;
                        }
                    }
                    if (reads) { later_read = true; break; }
                    if (writes) break;
                }
                if (later_read) continue;
            }
            for (uint32_t k = 0u; k < m1->op_count; ++k) {
                if (m1->ops[k].kind == MOP_PREG && m1->ops[k].is_use && !m1->ops[k].is_def &&
                    m1->ops[k].u.preg == rd) {
                    m1->ops[k].u.preg = rs;
                }
            }
            m0->op = MI_NOP;
        }
    }

    static const PirPostRaOps RV64_POST_RA_OPS = {
        .op_j        = MI_RV32_J,
        .op_bcc      = MI_RV32_BCC,
        .bcc_cond_op = 2u,
        .bcc_tgt_op  = 3u,
        .op_bci      = MI_NOP,
        .op_br_z     = MI_NOP,
        .op_br_nz    = MI_NOP,
        .op_mov      = MI_RV32_MV,
        .op_addi     = MI_RV32_ADDI,
        .ptr_width   = 8u,
        .is_pure     = rv64_post_ra_is_pure,
    };
    pir_mir_post_ra_opt(mf, &RV64_POST_RA_OPS);

    static const PirMirTailDupOps RV64_TAIL_DUP_OPS = {
        .op_jmp                = MI_RV32_J,
        .op_switch_tbl         = MI_RV32_SWITCH_TBL,
        .is_forbidden_disp     = rv64_td_forbid_disp,
        .is_forbidden_guard    = rv64_td_forbid_disp,
        .is_cond_br            = rv64_td_is_cond_br,
        .invert_cond_br        = rv64_td_invert_cond_br,
        .max_disp_insts        = 16u,
        .max_guard_insts       = 6u,
        .max_func_cloned_insts = 2400u,
        .allow_cond_br_dup     = true,
        .allow_two_guards      = false,
    };
    pir_mir_tail_dup_switches(mf, &RV64_TAIL_DUP_OPS);

    return true;
}
