/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static void emit_mov_u64(MInstVec *out, MPReg dst, uint64_t val, uint32_t loc) {
    pir_a64_emit_mov_imm(out, mop_preg_def(dst), mop_preg_defuse(dst), val, 8u, loc);
}

/* Compute dst = base + signed_off using at most 1 scratch reg (which may equal dst). */
static void emit_add_signed_off(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                                MPReg scratch, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            if (base == A64_SP) {
                MInst m = minst_make(MI_A64_MOV_SP, 8u, loc);
                m.aux_id = 0u; m.op_count = 1u; m.ops[0] = mop_preg_def(dst);
                PIR_VEC_PUSH(out, m);
            } else {
                PIR_VEC_PUSH(out, minst_make_2(MI_A64_MOV_RR, 8u, loc, mop_preg_def(dst), mop_preg_use(base)));
            }
        }
        return;
    }
    if (off > 0 && off <= 4095) {
        PIR_VEC_PUSH(out, minst_make_3(MI_A64_ADD_RI, 8u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
        return;
    }
    if (off < 0 && -off <= 4095) {
        PIR_VEC_PUSH(out, minst_make_3(MI_A64_SUB_RI, 8u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(-off)));
        return;
    }
    uint64_t mag = (off < 0) ? (uint64_t)(-off) : (uint64_t)off;
    emit_mov_u64(out, scratch, mag, loc);
    PIR_VEC_PUSH(out, minst_make_3(off < 0 ? MI_A64_SUB_RR : MI_A64_ADD_RR, 8u, loc,
        mop_preg_def(dst), mop_preg_use(base), mop_preg_use(scratch)));
}

/* Compute reg = reg + signed_off in-place without clobbering any other register. */
static void emit_add_signed_off_inplace(MInstVec *out, MPReg reg, int64_t off, uint32_t loc) {
    if (off == 0) return;
    MOpcode op = (off < 0) ? MI_A64_SUB_RI : MI_A64_ADD_RI;
    uint64_t mag = (off < 0) ? (0u - (uint64_t)off) : (uint64_t)off;
    while (mag > 0u) {
        uint64_t chunk;
        if (mag >= 4096u) {
            chunk = ((mag >> 12u) > 0xFFFu) ? ((uint64_t)0xFFFu << 12u) : (mag & ~(uint64_t)0xFFFu);
        } else {
            chunk = mag;
        }
        PIR_VEC_PUSH(out, minst_make_3(op, 8u, loc,
            mop_preg_def(reg), mop_preg_use(reg), mop_imm((int64_t)chunk)));
        mag -= chunk;
    }
}

/* Dynamically align SP down to align_req (power of two >= 32), leaving aligned SP in x16. */
static void emit_arm64_align_sp(MInstVec *out, uint64_t align_req, uint32_t loc) {
    MInst gsp = minst_make(MI_A64_MOV_SP, 8u, loc);
    gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_preg_def(A64_SCRATCH_GP1);
    PIR_VEC_PUSH(out, gsp);

    uint64_t mask = ~(align_req - 1u);
    if (align_req >= 2u && (align_req & (align_req - 1u)) == 0u) {
        PIR_VEC_PUSH(out, minst_make_3(MI_A64_AND_RI, 8u, loc,
            mop_preg_def(A64_SCRATCH_GP1), mop_preg_use(A64_SCRATCH_GP1),
            mop_imm((int64_t)mask)));
    } else {
        emit_mov_u64(out, A64_SCRATCH_GP2, mask, loc);
        PIR_VEC_PUSH(out, minst_make_3(MI_A64_AND_RR, 8u, loc,
            mop_preg_def(A64_SCRATCH_GP1), mop_preg_use(A64_SCRATCH_GP1),
            mop_preg_use(A64_SCRATCH_GP2)));
    }

    MInst ssp = minst_make(MI_A64_MOV_SP, 8u, loc);
    ssp.aux_id = 1u; ssp.op_count = 1u; ssp.ops[0] = mop_preg_use(A64_SCRATCH_GP1);
    PIR_VEC_PUSH(out, ssp);
}

static bool fits_ldr_str_imm(int64_t off, uint8_t width) {
    if (off >= -256 && off <= 255) return true; /* ldur/stur */
    if (off >= 0 && width > 0u && (off % width) == 0 && (off / width) <= 4095) return true;
    return false;
}

static void emit_mem_at_base_off(MInstVec *out, bool is_load, MPReg reg,
                                 MPReg base, int64_t off, uint8_t width,
                                 bool is_signed, MPReg addr_scratch, uint32_t loc) {
    if (fits_ldr_str_imm(off, width)) {
        MInst m = minst_make_3(is_load ? MI_A64_LDR : MI_A64_STR, width, loc,
            is_load ? mop_preg_def(reg) : mop_preg_use(reg), mop_preg_use(base), mop_imm(off));
        m.is_signed = is_signed;
        PIR_VEC_PUSH(out, m);
        return;
    }
    emit_add_signed_off(out, addr_scratch, base, off, addr_scratch, loc);
    MInst m = minst_make_3(is_load ? MI_A64_LDR : MI_A64_STR, width, loc,
        is_load ? mop_preg_def(reg) : mop_preg_use(reg), mop_preg_use(addr_scratch), mop_imm(0));
    m.is_signed = is_signed;
    PIR_VEC_PUSH(out, m);
}

static void emit_sp_adjust(MInstVec *out, bool is_sub, uint64_t bytes,
                           int probe_mode, uint32_t loc) {
    if (bytes == 0u) return;
    if (is_sub && probe_mode == 1) {
        /* Darwin ARM64 stack probe: size in x9, call ___chkstk_darwin, then sub sp, sp, x9. */
        emit_mov_u64(out, A64_GP(9u), bytes, loc);
        PIR_VEC_PUSH(out, minst_make_1(MI_A64_BL, 8u, loc, mop_sym("__chkstk_darwin", 0, true, false, false)));
        PIR_VEC_PUSH(out, minst_make_3(MI_A64_SUB_RR, 8u, loc,
            mop_preg_def(A64_SP), mop_preg_use(A64_SP), mop_preg_use(A64_GP(9u))));
        return;
    }
    if (is_sub && probe_mode == 3) {
        /* Windows ARM64 stack probe: x15 = bytes/16, bl __chkstk, then sub sp, sp, bytes. */
        emit_mov_u64(out, A64_GP(15u), bytes / 16u, loc);
        PIR_VEC_PUSH(out, minst_make_1(MI_A64_BL, 8u, loc, mop_sym("__chkstk", 0, true, false, false)));
        emit_mov_u64(out, A64_SCRATCH_GP1, bytes, loc);
        PIR_VEC_PUSH(out, minst_make_3(MI_A64_SUB_RR, 8u, loc,
            mop_preg_def(A64_SP), mop_preg_use(A64_SP), mop_preg_use(A64_SCRATCH_GP1)));
        return;
    }
    if (is_sub && probe_mode == 2) {
        /* Linux/generic static frame inline 4KB stack probe. */
        MInst pr = minst_make_1(MI_A64_MOV_SP, 8u, loc, mop_imm((int64_t)bytes));
        pr.aux_id   = 3u;
        PIR_VEC_PUSH(out, pr);
        return;
    }
    if (bytes <= 4095u) {
        PIR_VEC_PUSH(out, minst_make_3(is_sub ? MI_A64_SUB_RI : MI_A64_ADD_RI, 8u, loc,
            mop_preg_def(A64_SP), mop_preg_use(A64_SP), mop_imm((int64_t)bytes)));
        return;
    }
    /* Materialize > 4095B offset into x16 */
    emit_mov_u64(out, A64_SCRATCH_GP1, bytes, loc);
    PIR_VEC_PUSH(out, minst_make_3(is_sub ? MI_A64_SUB_RR : MI_A64_ADD_RR, 8u, loc,
        mop_preg_def(A64_SP), mop_preg_use(A64_SP), mop_preg_use(A64_SCRATCH_GP1)));
}

static void emit_arm64_prologue(MInstVec *out, const MFunc *mf,
                                const MPReg *cs_gp, uint32_t n_cs_gp,
                                const int64_t *cs_gp_off, uint32_t n_gp_pairs,
                                const MPReg *cs_fp, uint32_t n_cs_fp,
                                const int64_t *cs_fp_off, uint32_t n_fp_pairs,
                                int probe_mode, bool is_linux_va, bool is_win64_va,
                                bool need_stack_realign, uint64_t align_req,
                                uint64_t max_sp_drop, bool save_aligned_base,
                                int64_t aligned_base_off, uint32_t ploc) {
    /* Win64 ARM64 variadic: reserve 64B GP home area directly below caller's stack args
     * so homed x0..x7 at [x29+16..79] are contiguous with caller stack args at [x29+80..]. */
    if (is_win64_va) {
        emit_sp_adjust(out, true, 64u, 0, ploc);
    }

    /* Always maintain Darwin/AAPCS64/Win64 x29/x30 frame pointer chain:
     *   stp x29, x30, [sp, #-16]!
     *   mov x29, sp
     */
    MInst stp_fp = minst_make_4(MI_A64_STP, 8u, ploc,
        mop_preg_use(A64_FP_REG), mop_preg_use(A64_LR_REG), mop_preg_defuse(A64_SP), mop_imm(-16));
    stp_fp.addr_mode = MADDR_PRE_INDEX;
    PIR_VEC_PUSH(out, stp_fp);

    MInst set_fp = minst_make_1(MI_A64_MOV_SP, 8u, ploc, mop_preg_def(A64_FP_REG));
    set_fp.aux_id   = 0u;
    PIR_VEC_PUSH(out, set_fp);

    /* Allocate local frame (with stack probing on macOS/Windows/Linux). */
    if (need_stack_realign) {
        if (probe_mode != 0) {
            emit_sp_adjust(out, true, max_sp_drop, probe_mode, ploc);
            emit_sp_adjust(out, false, align_req - 16u, 0, ploc);
        } else {
            emit_sp_adjust(out, true, mf->local_frame_size, 0, ploc);
        }
        emit_arm64_align_sp(out, align_req, ploc);
        if (save_aligned_base) {
            emit_mem_at_base_off(out, false, A64_SCRATCH_GP1, A64_FP_REG, aligned_base_off,
                                 8u, false, A64_SCRATCH_GP2, ploc);
        }
    } else {
        emit_sp_adjust(out, true, mf->local_frame_size, probe_mode, ploc);
    }

    /* Save callee-saved GP pairs right below x29 (always within stp range!). */
    for (uint32_t i = 0u; i < n_gp_pairs; ++i) {
        MPReg r0 = cs_gp[i * 2u];
        if (i * 2u + 1u < n_cs_gp) {
            MPReg r1 = cs_gp[i * 2u + 1u];
            MInst stp = minst_make_4(MI_A64_STP, 8u, ploc,
                mop_preg_use(r0), mop_preg_use(r1), mop_preg_use(A64_FP_REG), mop_imm(cs_gp_off[i]));
            stp.addr_mode = MADDR_OFFSET;
            PIR_VEC_PUSH(out, stp);
        } else {
            emit_mem_at_base_off(out, false, r0, A64_FP_REG, cs_gp_off[i],
                                 8u, false, A64_SCRATCH_GP1, ploc);
        }
    }

    /* Save callee-saved FP pairs (d8..d15, 8 bytes each). */
    for (uint32_t i = 0u; i < n_fp_pairs; ++i) {
        MPReg r0 = cs_fp[i * 2u];
        if (i * 2u + 1u < n_cs_fp) {
            MPReg r1 = cs_fp[i * 2u + 1u];
            MInst stp = minst_make_4(MI_A64_STP, 8u, ploc,
                mop_preg_use(r0), mop_preg_use(r1), mop_preg_use(A64_FP_REG), mop_imm(cs_fp_off[i]));
            stp.addr_mode = MADDR_OFFSET;
            PIR_VEC_PUSH(out, stp);
        } else {
            emit_mem_at_base_off(out, false, r0, A64_FP_REG, cs_fp_off[i],
                                 8u, false, A64_SCRATCH_GP1, ploc);
        }
    }

    /* Win64 ARM64 variadic prologue: home remaining GP arg regs x[va_fixed_gp..7] into [x29+16..79]. */
    if (is_win64_va) {
        for (uint32_t r = mf->va_fixed_gp; r < 8u; ++r) {
            int64_t off = 16 + (int64_t)(r * 8u);
            emit_mem_at_base_off(out, false, A64_GP(r), A64_FP_REG, off,
                                 8u, false, A64_SCRATCH_GP1, ploc);
        }
    }

    /* Linux AAPCS64 variadic prologue: save x0..x7 and q0..q7 into reg save area. */
    if (is_linux_va) {
        for (uint32_t r = mf->va_fixed_gp; r < 8u; ++r) {
            int64_t off = mf->linux_gr_top_off - (int64_t)((8u - r) * 8u);
            emit_mem_at_base_off(out, false, A64_GP(r), A64_FP_REG, off,
                                 8u, false, A64_SCRATCH_GP1, ploc);
        }
        for (uint32_t r = mf->va_fixed_fp; r < 8u; ++r) {
            int64_t off = mf->linux_vr_top_off - (int64_t)((8u - r) * 16u);
            emit_mem_at_base_off(out, false, A64_FP(r), A64_FP_REG, off,
                                 16u, false, A64_SCRATCH_GP1, ploc);
        }
    }
}

/* =========================================================================
 * Fast-Path Leaf Shrink-Wrapping (ARM64)
 * =========================================================================
 * Detects functions whose entry block (block 0) performs a pure early-exit
 * check (optionally preceded by incoming-arg copies into callee-saved GP
 * registers) and branches to a pure leaf return block on one edge.
 *
 * Transforms the block layout so:
 *   block 0: entry check (using caller-saved arg regs directly) -> b.cond 1 / 2
 *   block 1: cloned early-return block (NO epilogue, pure `ret`)
 *   block 2: prologue + deferred callee-saved arg copies -> b (slow_orig + 2)
 *   blocks 3..N+1: original blocks 1..N-1 (with full epilogues preserved)
 *
 * Placing block 1 before block 2 keeps DWARF CFI exact without needing
 * .cfi_remember_state: CFA stays at entry SP through block 1, then switches
 * to x29+16 inside block 2 for all remaining blocks.
 */
static bool a64_sw_is_cs_gp(MPReg p, const void *ctx) {
    (void)ctx;
    return !a64_is_fp_preg(p) && p >= A64_GP(19u) && p <= A64_GP(28u);
}

static bool a64_sw_is_cs_fp(MPReg p, const void *ctx) {
    (void)ctx;
    return a64_is_fp_preg(p) && a64_reg_num(p) >= 8u && a64_reg_num(p) <= 15u;
}

static bool a64_sw_is_safe_arg_gp(MPReg p, const void *ctx) {
    (void)ctx;
    /* Caller-saved GP x0..x14 (excludes scratches x15..x17, platform reg x18,
     * callee-saved x19..x28, fp x29, lr x30, sp/xzr 31). */
    return !a64_is_fp_preg(p) && p <= A64_GP(14u);
}

static bool a64_sw_op_allows_sp_in_reg31(MOpcode op) {
    switch ((unsigned)op) {
        case MI_A64_ADD_RI:
        case MI_A64_SUB_RI:
        case MI_A64_AND_RI:
        case MI_A64_ORR_RI:
        case MI_A64_EOR_RI:
        case MI_A64_LDR:
        case MI_A64_STR:
        case MI_A64_LDR_REG:
        case MI_A64_STR_REG:
            return true;
        default:
            return false;
    }
}

static bool a64_sw_inst_allowed(const MInst *ins, bool allow_branch) {
    if (ins->is_call || ins->is_volatile) return false;
    switch ((unsigned)ins->op) {
        case MI_NOP:
        case MI_COPY:
        case MI_A64_MOV_RR:
        case MI_A64_MOVZ:
        case MI_A64_MOVN:
        case MI_A64_MOVK:
        case MI_A64_FMOV_RR:
        case MI_A64_FMOV_IMM:
        case MI_A64_ADD_RR:
        case MI_A64_ADD_RI:
        case MI_A64_SUB_RR:
        case MI_A64_SUB_RI:
        case MI_A64_MUL:
        case MI_A64_MADD:
        case MI_A64_MSUB:
        case MI_A64_SMULL:
        case MI_A64_UMULL:
        case MI_A64_AND_RR:
        case MI_A64_AND_RI:
        case MI_A64_ORR_RR:
        case MI_A64_ORR_RI:
        case MI_A64_EOR_RR:
        case MI_A64_EOR_RI:
        case MI_A64_LSL_RR:
        case MI_A64_LSR_RR:
        case MI_A64_ASR_RR:
        case MI_A64_LSL_RI:
        case MI_A64_LSR_RI:
        case MI_A64_ASR_RI:
        case MI_A64_SXTB:
        case MI_A64_SXTH:
        case MI_A64_SXTW:
        case MI_A64_UXTB:
        case MI_A64_UXTH:
        case MI_A64_CMP_RR:
        case MI_A64_CMP_RI:
        case MI_A64_CSET:
        case MI_A64_CSEL:
        case MI_A64_CSINC:
        case MI_A64_CNEG:
        case MI_A64_UBFX:
            return true;
        case MI_A64_SYM_ADDR:
            return ins->op_count >= 2u && ins->ops[1].kind == MOP_SYM &&
                   (!ins->ops[1].u.sym.name ||
                    strncmp(ins->ops[1].u.sym.name, "__pir_lsda_", 11) != 0);
        case MI_A64_LDR:
        case MI_A64_STR:
            return ins->addr_mode == MADDR_OFFSET && ins->aux_id == 0u;
        case MI_A64_LDR_REG:
        case MI_A64_STR_REG:
            return true;
        case MI_A64_BCOND:
        case MI_A64_CBZ:
        case MI_A64_CBNZ:
            return allow_branch;
        default:
            return false;
    }
}

static bool a64_sw_op_needs_64(const MInst *ins, uint32_t k) {
    if (ins->width > 4u) return true;
    if ((ins->op == MI_A64_LDR || ins->op == MI_A64_STR) && k == 1u) return true;
    if ((ins->op == MI_A64_LDR_REG || ins->op == MI_A64_STR_REG) &&
        (k == 1u || (k == 2u && ins->aux_lane2 != 1u))) {
        return true;
    }
    return false;
}

static bool a64_sw_check_gp_reg(MPReg p, bool is_def, MOpcode op, const void *ctx) {
    (void)ctx;
    if (p == A64_FP_REG || p == A64_LR_REG || p == A64_GP(18u) ||
        p == A64_SCRATCH_GP0 || p == A64_SCRATCH_GP1 || p == A64_SCRATCH_GP2) {
        return false;
    }
    if (p == A64_SP) {
        /* Reg 31 is SP in def or SP-capable opcodes, XZR as read-only source elsewhere. */
        if (is_def || a64_sw_op_allows_sp_in_reg31(op)) return false;
    }
    return true;
}

static bool a64_sw_match_cond_br(const MInst *ins, uint32_t *out_tgt_op_idx) {
    if ((ins->op == MI_A64_BCOND || ins->op == MI_A64_CBZ || ins->op == MI_A64_CBNZ) &&
        ins->op_count == 2u && ins->ops[1].kind == MOP_BLOCK) {
        *out_tgt_op_idx = 1u;
        return true;
    }
    return false;
}

static bool a64_sw_is_early_term(const MInst *ins) {
    return (ins->op == MI_A64_RET || ins->op == MI_A64_TAIL_B) && !ins->is_volatile;
}

static bool a64_sw_is_uncond_term(MOpcode lop) {
    return lop == MI_A64_B || lop == MI_A64_RET ||
           lop == MI_A64_TAIL_B || lop == MI_A64_TAIL_BR ||
           lop == MI_A64_SWITCH_TBL || lop == MI_A64_UDF;
}

static bool a64_sw_reject_func_inst(const MInst *ins) {
    return ((ins->op == MI_A64_BL || ins->op == MI_A64_BLR) && ins->aux_id != 0u) ||
           (ins->op == MI_A64_SYM_ADDR && ins->op_count >= 2u &&
            ins->ops[1].kind == MOP_SYM && ins->ops[1].u.sym.name &&
            strncmp(ins->ops[1].u.sym.name, "__pir_lsda_", 11) == 0);
}

static bool a64_try_shrink_wrap(MFunc *mf, bool omit_leaf_fp, bool has_dbg,
                                bool need_stack_realign, int probe_mode,
                                bool is_linux_va, bool is_win64_va,
                                uint32_t *out_prologue_blk, uint32_t *out_first_early_blk) {
    *out_prologue_blk    = 0u;
    *out_first_early_blk = UINT32_MAX;
    if (omit_leaf_fp || has_dbg || mf->dbg_vars.len > 0u || need_stack_realign ||
        probe_mode != 0 || mf->is_variadic || is_linux_va || is_win64_va ||
        mf->has_alloca_dyn || mf->has_returns_twice_call || mf->blocks.len < 2u) {
        return false;
    }
    static const PirShrinkWrapSpec spec = {
        .ctx                 = NULL,
        .max_b0              = 32u,
        .max_early           = 8u,
        .max_copies          = 10u,
        .max_chain           = 12u,
        .max_gp_regs         = 32u,
        .mov_rr_op           = MI_A64_MOV_RR,
        .check_copy_width    = true,
        .uncond_br_op        = MI_A64_B,
        .uncond_br_width     = 0u,
        .li_retarget_op      = MI_NOP,
        .li_retarget_scratch = 0u,
        .is_fp_preg          = a64_is_fp_preg,
        .reg_num             = a64_reg_num,
        .is_cs_gp            = a64_sw_is_cs_gp,
        .is_cs_fp            = a64_sw_is_cs_fp,
        .is_safe_arg_gp      = a64_sw_is_safe_arg_gp,
        .check_gp_reg        = a64_sw_check_gp_reg,
        .op_needs_64         = a64_sw_op_needs_64,
        .inst_allowed        = a64_sw_inst_allowed,
        .match_cond_br       = a64_sw_match_cond_br,
        .is_early_term       = a64_sw_is_early_term,
        .is_uncond_term      = a64_sw_is_uncond_term,
        .reject_func_inst    = a64_sw_reject_func_inst,
        .reg_dead_on_entry   = NULL,
    };
    return pir_frame_try_shrink_wrap(mf, &spec, out_prologue_blk, out_first_early_blk);
}

bool pir_arm64_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    bool is_darwin      = (mf->target->os == PIR_OS_MACOS);
    bool is_win64       = pir_os_is_win_abi(mf->target->os);
    bool use_win_chkstk = (mf->target->os == PIR_OS_WINDOWS);
    bool is_linux_va    = (mf->is_variadic && !is_darwin && !is_win64);
    bool is_win64_va    = (mf->is_variadic && is_win64);

    /* 1. Collect used callee-saved GP (x19..x28) and FP (d8..d15) registers. */
    MPReg cs_gp[16];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = 19u; r <= 28u; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = A64_GP(r);
        }
    }
    MPReg cs_fp[16];
    uint32_t n_cs_fp = 0u;
    for (uint32_t r = 8u; r <= 15u; ++r) {
        if ((mf->used_callee_fp_mask & (1u << r)) != 0u) {
            cs_fp[n_cs_fp++] = A64_FP(r);
        }
    }

    uint64_t max_slot_al = 8u;
    for (uint32_t i = 0u; i < mf->slots.len; ++i) {
        if (mf->slots.data[i].align > max_slot_al) max_slot_al = mf->slots.data[i].align;
    }
    bool need_stack_realign = (max_slot_al > 16u);
    bool slot_base_via_spill = (need_stack_realign && mf->has_alloca_dyn);
    uint64_t align_req = 16u;
    uint64_t max_sp_drop = 0u;
    int64_t aligned_base_off = 0;

    /* 2. Lay out fixed negative offsets below x29 (FP):
     *    - Callee-saved GP pairs (16B per pair, 8B per lone reg rounded to 16B)
     *    - Callee-saved FP pairs (16B per pair, 8B per lone reg rounded to 16B)
     *    - [When max_slot_al > 16 && has_alloca_dyn: saved aligned local base pointer (8B, 16B padded)]
     *    - [Linux variadic only: 64B GR save + 128B VR save = 192B]
     *    - When max_slot_al <= 16: local slots & fixed outgoing args below x29
     *    - When max_slot_al > 16: local slots & fixed outgoing args at positive offsets from aligned SP
     */
    uint64_t cur = 0u;

    int64_t cs_gp_off[8];
    uint32_t n_gp_pairs = (n_cs_gp + 1u) / 2u;
    for (uint32_t i = 0u; i < n_gp_pairs; ++i) {
        cur += 16u;
        cs_gp_off[i] = -(int64_t)cur;
    }

    int64_t cs_fp_off[8];
    uint32_t n_fp_pairs = (n_cs_fp + 1u) / 2u;
    for (uint32_t i = 0u; i < n_fp_pairs; ++i) {
        cur += 16u;
        cs_fp_off[i] = -(int64_t)cur;
    }

    if (slot_base_via_spill) {
        cur = pir_frame_align_up_u64(cur, 8u);
        cur += 8u;
        aligned_base_off = -(int64_t)cur;
    }

    if (is_linux_va) {
        cur = pir_frame_align_up_u64(cur, 16u);
        mf->linux_gr_top_off = -(int64_t)cur;
        cur += 64u; /* x0..x7 save area: [gr_top - 64 .. gr_top) */
        mf->linux_vr_top_off = -(int64_t)cur;
        cur += 128u; /* q0..q7 save area: [vr_top - 128 .. vr_top) */
    }

    int probe_mode = 0;
    if (!need_stack_realign) {
        /* Assign small slots (scalars & spills, <= 64B) closest to x29 first so they stay
         * within 1-instruction ldur/stur [-256, 255] range even alongside large local arrays. */
        pir_frame_layout_slots_neg(mf, &cur, 0, 1u, 0u, 64u);

        /* Reserve fixed outgoing call arg space below locals if no dynamic alloca. */
        if (!mf->has_alloca_dyn && mf->max_out_args_bytes > 0u) {
            cur = pir_frame_align_up_u64(cur, 16u);
            cur += pir_frame_align_up_u64(mf->max_out_args_bytes, 16u);
        }

        mf->local_frame_size = pir_frame_align_up_u64(cur, 16u);
        probe_mode = is_darwin      ? ((mf->local_frame_size >= 16384u) ? 1 : 0)
                   : use_win_chkstk ? ((mf->local_frame_size >= 4096u)  ? 3 : 0)
                                    : ((mf->local_frame_size >= 4096u)  ? 2 : 0);
    } else {
        align_req = max_slot_al;
        if ((align_req & (align_req - 1u)) != 0u) {
            uint64_t p2 = 32u;
            while (p2 < align_req && p2 < (UINT64_C(1) << 62u)) p2 <<= 1u;
            align_req = p2;
        }

        /* Keep all align <= 16 slots (including all GP & NEON spill slots) at fixed
         * negative x29 offsets so regalloc multi-operand spill reloads never need
         * scratch registers or aligned_base_off indirection. */
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t i = 0u; i < mf->slots.len; ++i) {
                MStackSlot *sl = &mf->slots.data[i];
                if (sl->align > 16u) continue;
                uint64_t sz = sl->size > 0u ? sl->size : 1u;
                if ((pass == 0u) != (sz <= 64u)) continue;
                uint64_t al = sl->align > 0u ? (uint64_t)sl->align : 1u;
                cur = pir_frame_align_up_u64(cur + sz, al);
                sl->fp_offset = -(int64_t)cur;
            }
        }

        uint64_t fp_fixed_size = pir_frame_align_up_u64(cur, 16u);
        uint64_t out_area_size = (!mf->has_alloca_dyn && mf->max_out_args_bytes > 0u)
                                 ? pir_frame_align_up_u64(mf->max_out_args_bytes, 16u)
                                 : 0u;

        /* Lay out only align > 16 slots at positive offsets from the aligned base. */
        uint64_t slot_cur = out_area_size;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t i = 0u; i < mf->slots.len; ++i) {
                MStackSlot *sl = &mf->slots.data[i];
                if (sl->align <= 16u) continue;
                uint64_t sz = sl->size > 0u ? sl->size : 1u;
                if ((pass == 0u) != (sz <= 64u)) continue;
                uint64_t al = (uint64_t)sl->align;
                slot_cur = pir_frame_align_up_u64(slot_cur, al);
                sl->fp_offset = (int64_t)slot_cur;
                slot_cur += sz;
            }
        }
        uint64_t aligned_region_size = pir_frame_align_up_u64(slot_cur, 16u);

        mf->local_frame_size = fp_fixed_size + aligned_region_size;
        max_sp_drop = mf->local_frame_size + (align_req - 16u);
        probe_mode = is_darwin      ? ((max_sp_drop >= 16384u) ? 1 : 0)
                   : use_win_chkstk ? ((max_sp_drop >= 4096u)  ? 3 : 0)
                                    : ((max_sp_drop >= 4096u)  ? 2 : 0);
    }

    /* Pure zero-frame leaf omission: when a function has no debug metadata, no calls,
     * no callee-saved regs, no local stack slots, no dynamic alloca, is non-variadic,
     * and never touches x29/stack args, omit the frame pointer push/pop completely. */
    bool has_dbg = (mf->pir_fn && mf->pir_fn->dbg_id != PIR_INVALID_ID);
    bool omit_leaf_fp = (!has_dbg && n_cs_gp == 0u && n_cs_fp == 0u &&
                         mf->local_frame_size == 0u && !mf->has_alloca_dyn &&
                         !mf->is_variadic && !is_linux_va && !is_win64_va &&
                         mf->slots.len == 0u && mf->max_out_args_bytes == 0u);
    if (omit_leaf_fp) {
        for (uint32_t b = 0u; b < mf->blocks.len && omit_leaf_fp; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->is_call || ins->op == MI_A64_BL || ins->op == MI_A64_BLR ||
                    ins->op == MI_A64_TLS_ADDR || ins->op == MI_LOAD_INARG ||
                    ins->op == MI_STORE_OUTARG || ins->op == MI_FRAME_ADDR ||
                    ins->op == MI_LOAD_SLOT || ins->op == MI_STORE_SLOT ||
                    ins->op == MI_VA_START || ins->op == MI_A64_MOV_SP) {
                    omit_leaf_fp = false;
                    break;
                }
            }
        }
    }
    mf->omit_fp = omit_leaf_fp;

    uint32_t prologue_blk = 0u, first_early_blk = UINT32_MAX;
    (void)a64_try_shrink_wrap(mf, omit_leaf_fp, has_dbg,
                              need_stack_realign, probe_mode,
                              is_linux_va, is_win64_va,
                              &prologue_blk, &first_early_blk);

    /* 3. Rewrite every block: prepend prologue in prologue_blk (unless leaf-omitted),
     *    expand pseudo-ops, expand epilogue before RET/TAIL (except in early_ret blocks). */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == prologue_blk && !omit_leaf_fp) {
            uint32_t ploc = 0u;
            emit_arm64_prologue(&out, mf, cs_gp, n_cs_gp, cs_gp_off, n_gp_pairs,
                                cs_fp, n_cs_fp, cs_fp_off, n_fp_pairs,
                                probe_mode, is_linux_va, is_win64_va,
                                need_stack_realign, align_req, max_sp_drop,
                                slot_base_via_spill, aligned_base_off, ploc);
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
                MInst mv = minst_make(a64_is_fp_preg(d) ? MI_A64_FMOV_RR : MI_A64_MOV_RR,
                                      ins.width, loc);
                mv.op_count = 2u; mv.ops[0] = mop_preg_def(d); mv.ops[1] = mop_preg_use(s);
                PIR_VEC_PUSH(&out, mv);
                continue;
            }
            if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[sid].fp_offset + extra;
                bool is_al_slot = (need_stack_realign && mf->slots.data[sid].align > 16u);
                if (is_al_slot && slot_base_via_spill) {
                    /* Load aligned base directly into dst to clobber zero scratch regs. */
                    emit_mem_at_base_off(&out, true, dst, A64_FP_REG, aligned_base_off,
                                         8u, false, dst, loc);
                    emit_add_signed_off_inplace(&out, dst, off, loc);
                } else {
                    MPReg base = is_al_slot ? A64_SP : A64_FP_REG;
                    if (!need_stack_realign && !mf->has_alloca_dyn &&
                        (off < -4095 || off > 4095)) {
                        int64_t sp_off = (int64_t)mf->local_frame_size + off;
                        if (sp_off >= 0 && sp_off <= 4095) {
                            base = A64_SP;
                            off  = sp_off;
                        }
                    }
                    /* Compute into dst directly (scratch = dst is safe when dst != base). */
                    emit_add_signed_off(&out, dst, base, off, dst, loc);
                }
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[sid].fp_offset + extra;
                bool is_al_slot = (need_stack_realign && mf->slots.data[sid].align > 16u);
                if (is_al_slot && slot_base_via_spill) {
                    /* For GP loads, compute address directly in dst (clobbers zero scratch regs).
                     * For FP loads from over-aligned allocas, use x16 only. */
                    MPReg base_r = a64_is_fp_preg(dst) ? A64_SCRATCH_GP1 : dst;
                    emit_mem_at_base_off(&out, true, base_r, A64_FP_REG, aligned_base_off,
                                         8u, false, base_r, loc);
                    if (fits_ldr_str_imm(off, ins.width)) {
                        emit_mem_at_base_off(&out, true, dst, base_r, off, ins.width,
                                             ins.is_signed, base_r, loc);
                    } else {
                        emit_add_signed_off_inplace(&out, base_r, off, loc);
                        emit_mem_at_base_off(&out, true, dst, base_r, 0, ins.width,
                                             ins.is_signed, base_r, loc);
                    }
                } else {
                    MPReg base = is_al_slot ? A64_SP : A64_FP_REG;
                    if (!need_stack_realign && !mf->has_alloca_dyn && !fits_ldr_str_imm(off, ins.width)) {
                        int64_t sp_off = (int64_t)mf->local_frame_size + off;
                        if (sp_off >= 0 && fits_ldr_str_imm(sp_off, ins.width)) {
                            base = A64_SP;
                            off  = sp_off;
                        }
                    }
                    MPReg scratch = a64_is_fp_preg(dst) ? A64_SCRATCH_GP1 : dst;
                    emit_mem_at_base_off(&out, true, dst, base, off, ins.width,
                                         ins.is_signed, scratch, loc);
                }
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[sid].fp_offset + extra;
                bool is_al_slot = (need_stack_realign && mf->slots.data[sid].align > 16u);
                if (is_al_slot && slot_base_via_spill) {
                    MPReg base_r = (src == A64_SCRATCH_GP1) ? A64_SCRATCH_GP2 : A64_SCRATCH_GP1;
                    emit_mem_at_base_off(&out, true, base_r, A64_FP_REG, aligned_base_off,
                                         8u, false, base_r, loc);
                    if (fits_ldr_str_imm(off, ins.width)) {
                        emit_mem_at_base_off(&out, false, src, base_r, off, ins.width,
                                             false, base_r, loc);
                    } else {
                        emit_add_signed_off_inplace(&out, base_r, off, loc);
                        emit_mem_at_base_off(&out, false, src, base_r, 0, ins.width,
                                             false, base_r, loc);
                    }
                } else {
                    MPReg base = is_al_slot ? A64_SP : A64_FP_REG;
                    if (!need_stack_realign && !mf->has_alloca_dyn && !fits_ldr_str_imm(off, ins.width)) {
                        int64_t sp_off = (int64_t)mf->local_frame_size + off;
                        if (sp_off >= 0 && fits_ldr_str_imm(sp_off, ins.width)) {
                            base = A64_SP;
                            off  = sp_off;
                        }
                    }
                    MPReg scratch = (src == A64_SCRATCH_GP1) ? A64_SCRATCH_GP2 : A64_SCRATCH_GP1;
                    emit_mem_at_base_off(&out, false, src, base, off, ins.width,
                                         false, scratch, loc);
                }
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = (is_win64_va ? 80 : 16) + ins.ops[1].u.imm; /* Above saved (x29, x30) [+ 64B Win64 va home] */
                MPReg scratch = a64_is_fp_preg(dst) ? A64_SCRATCH_GP1 : dst;
                emit_mem_at_base_off(&out, true, dst, A64_FP_REG, off, ins.width,
                                     ins.is_signed, scratch, loc);
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                MPReg base = (ins.aux_id == 1u) ? A64_FP_REG : A64_SP;
                int64_t off = (ins.aux_id == 1u)
                              ? ((is_win64_va ? 80 : 16) + ins.ops[1].u.imm)
                              : ins.ops[1].u.imm;
                MPReg scratch = (src == A64_SCRATCH_GP1) ? A64_SCRATCH_GP2 : A64_SCRATCH_GP1;
                emit_mem_at_base_off(&out, false, src, base, off, ins.width,
                                     false, scratch, loc);
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn) {
                    uint64_t bytes = pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, 16u);
                    int call_probe = (bytes >= 4096u) ? 2 : 0;
                    emit_sp_adjust(&out, true, bytes, call_probe, loc);
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) {
                    uint64_t bytes = pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, 16u);
                    emit_sp_adjust(&out, false, bytes, 0, loc);
                }
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap_ptr = ins.ops[0].u.preg;
                MPReg tmp = (ap_ptr == A64_SCRATCH_GP1) ? A64_SCRATCH_GP2 : A64_SCRATCH_GP1;
                uint64_t va_off = pir_frame_align_up_u64(mf->va_fixed_stack_bytes, 8u);
                if (is_darwin) {
                    /* Darwin ARM64 va_list is a flat 8B char* cursor pointing at caller_sp + va_off */
                    emit_add_signed_off(&out, tmp, A64_FP_REG, 16 + (int64_t)va_off, tmp, loc);
                    emit_mem_at_base_off(&out, false, tmp, ap_ptr, 0, 8u, false, tmp, loc);
                } else if (is_win64) {
                    /* Win64 ARM64 va_list is a flat 8B char* cursor: homed x[va_fixed_gp..7] at
                     * [x29+16..79], seamlessly followed by caller stack args at [x29+80..]. */
                    int64_t start_off = (mf->va_fixed_gp < 8u)
                                        ? (16 + (int64_t)(mf->va_fixed_gp * 8u))
                                        : (80 + (int64_t)va_off);
                    emit_add_signed_off(&out, tmp, A64_FP_REG, start_off, tmp, loc);
                    emit_mem_at_base_off(&out, false, tmp, ap_ptr, 0, 8u, false, tmp, loc);
                } else {
                    /* Linux AAPCS64 va_list:
                     *   @0:  __stack  = x29 + 16 + va_off
                     *   @8:  __gr_top = x29 + linux_gr_top_off
                     *   @16: __vr_top = x29 + linux_vr_top_off
                     *   @24: __gr_offs = -(8 - va_fixed_gp) * 8
                     *   @28: __vr_offs = -(8 - va_fixed_fp) * 16
                     */
                    emit_add_signed_off(&out, tmp, A64_FP_REG, 16 + (int64_t)va_off, tmp, loc);
                    emit_mem_at_base_off(&out, false, tmp, ap_ptr, 0, 8u, false, tmp, loc);

                    emit_add_signed_off(&out, tmp, A64_FP_REG, mf->linux_gr_top_off, tmp, loc);
                    emit_mem_at_base_off(&out, false, tmp, ap_ptr, 8, 8u, false, tmp, loc);

                    emit_add_signed_off(&out, tmp, A64_FP_REG, mf->linux_vr_top_off, tmp, loc);
                    emit_mem_at_base_off(&out, false, tmp, ap_ptr, 16, 8u, false, tmp, loc);

                    int32_t gr_offs = -(int32_t)((8u - (mf->va_fixed_gp < 8u ? mf->va_fixed_gp : 8u)) * 8u);
                    emit_mov_u64(&out, tmp, (uint64_t)(uint32_t)gr_offs, loc);
                    emit_mem_at_base_off(&out, false, tmp, ap_ptr, 24, 4u, false, tmp, loc);

                    int32_t vr_offs = -(int32_t)((8u - (mf->va_fixed_fp < 8u ? mf->va_fixed_fp : 8u)) * 16u);
                    emit_mov_u64(&out, tmp, (uint64_t)(uint32_t)vr_offs, loc);
                    emit_mem_at_base_off(&out, false, tmp, ap_ptr, 28, 4u, false, tmp, loc);
                }
                continue;
            }
            if (ins.op == MI_A64_RET || ins.op == MI_A64_TAIL_B || ins.op == MI_A64_TAIL_BR) {
                if (omit_leaf_fp ||
                    (b >= first_early_blk && b < prologue_blk &&
                     (ins.op == MI_A64_RET || ins.op == MI_A64_TAIL_B))) {
                    PIR_VEC_PUSH(&out, ins);
                    continue;
                }
                /* Epilogue: restore callee-saved FP & GP pairs, mov sp, x29, ldp x29, x30, [sp], #16, ret */
                for (uint32_t i = n_fp_pairs; i-- > 0u; ) {
                    MPReg r0 = cs_fp[i * 2u];
                    if (i * 2u + 1u < n_cs_fp) {
                        MPReg r1 = cs_fp[i * 2u + 1u];
                        MInst ldp = minst_make_4(MI_A64_LDP, 8u, loc,
                            mop_preg_def(r0), mop_preg_def(r1), mop_preg_use(A64_FP_REG), mop_imm(cs_fp_off[i]));
                        ldp.addr_mode = MADDR_OFFSET;
                        PIR_VEC_PUSH(&out, ldp);
                    } else {
                        emit_mem_at_base_off(&out, true, r0, A64_FP_REG, cs_fp_off[i],
                                             8u, false, A64_SCRATCH_GP1, loc);
                    }
                }
                for (uint32_t i = n_gp_pairs; i-- > 0u; ) {
                    MPReg r0 = cs_gp[i * 2u];
                    if (i * 2u + 1u < n_cs_gp) {
                        MPReg r1 = cs_gp[i * 2u + 1u];
                        MInst ldp = minst_make_4(MI_A64_LDP, 8u, loc,
                            mop_preg_def(r0), mop_preg_def(r1), mop_preg_use(A64_FP_REG), mop_imm(cs_gp_off[i]));
                        ldp.addr_mode = MADDR_OFFSET;
                        PIR_VEC_PUSH(&out, ldp);
                    } else {
                        emit_mem_at_base_off(&out, true, r0, A64_FP_REG, cs_gp_off[i],
                                             8u, false, A64_SCRATCH_GP1, loc);
                    }
                }
                if (mf->local_frame_size > 0u || mf->has_alloca_dyn || need_stack_realign) {
                    MInst rst_sp = minst_make_1(MI_A64_MOV_SP, 8u, loc, mop_preg_use(A64_FP_REG));
                    rst_sp.aux_id   = 1u;
                    PIR_VEC_PUSH(&out, rst_sp);
                }
                MInst ldp_fp = minst_make_4(MI_A64_LDP, 8u, loc,
                    mop_preg_def(A64_FP_REG), mop_preg_def(A64_LR_REG), mop_preg_defuse(A64_SP), mop_imm(16));
                ldp_fp.addr_mode = MADDR_POST_INDEX;
                PIR_VEC_PUSH(&out, ldp_fp);
                if (is_win64_va) {
                    emit_sp_adjust(&out, false, 64u, 0, loc);
                }

                PIR_VEC_PUSH(&out, ins);
                continue;
            }

            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }

    /* Post-RA intra-block peepholes:
     *   1. Drop redundant 64-bit GP / 128-bit FP self-moves.
     *   2. Forward `add/sub xD, xBase, #k` into following `[xD, #off]` loads/stores
     *      (breaking `add -> ldr` dependency chains without changing register pressure).
     *   3. Windowed `ldp`/`stp` pairing (scan forward up to k <= j + 6 for GP 4/8B
     *      and FP 4/8/16B loads/stores, hoisting loads to j or sinking/hoisting stores). */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInst *insts = blk->insts.data;
        uint32_t len = blk->insts.len;

        /* 1. Drop redundant self-moves. */
        uint32_t w = 0u;
        for (uint32_t j = 0u; j < len; ++j) {
            MInst mi = insts[j];
            if (mi.op == MI_A64_MOV_RR && mi.width == 8u &&
                mi.ops[0].kind == MOP_PREG && mi.ops[1].kind == MOP_PREG &&
                mi.ops[0].u.preg == mi.ops[1].u.preg) {
                continue;
            }
            if (mi.op == MI_A64_FMOV_RR && mi.width == 16u &&
                mi.ops[0].kind == MOP_PREG && mi.ops[1].kind == MOP_PREG &&
                mi.ops[0].u.preg == mi.ops[1].u.preg) {
                continue;
            }
            insts[w++] = mi;
        }
        len = w;
        blk->insts.len = len;

        /* 2. Forward `add/sub xD, xBase, #imm` into subsequent `[xD, #off]` ldr/str. */
        for (uint32_t j = 0u; j + 1u < len; ++j) {
            const MInst *mi = &insts[j];
            if ((mi->op != MI_A64_ADD_RI && mi->op != MI_A64_SUB_RI) ||
                mi->width != 8u || mi->aux_id != 0u || mi->op_count != 3u ||
                mi->ops[0].kind != MOP_PREG || mi->ops[1].kind != MOP_PREG ||
                mi->ops[2].kind != MOP_IMM) {
                continue;
            }
            MPReg dst = mi->ops[0].u.preg;
            MPReg base = mi->ops[1].u.preg;
            if (dst == base || dst == A64_SP) continue;
            int64_t delta = (mi->op == MI_A64_ADD_RI) ? mi->ops[2].u.imm : -mi->ops[2].u.imm;
            uint32_t lim = (j + 7u < len) ? (j + 7u) : len;
            for (uint32_t k = j + 1u; k < lim; ++k) {
                MInst *nx = &insts[k];
                if (nx->op == MI_NOP) continue;
                if (nx->is_call || nx->op == MI_A64_B || nx->op == MI_A64_BCOND ||
                    nx->op == MI_A64_CBZ || nx->op == MI_A64_CBNZ ||
                    nx->op == MI_A64_BL || nx->op == MI_A64_BLR ||
                    nx->op == MI_A64_SWITCH_TBL || nx->op == MI_A64_RET ||
                    nx->op == MI_A64_TAIL_B || nx->op == MI_A64_TAIL_BR ||
                    nx->op == MI_A64_MOV_SP || nx->op == MI_A64_TLS_ADDR) {
                    break;
                }
                if ((nx->op == MI_A64_LDR || nx->op == MI_A64_STR) &&
                    nx->aux_id == 0u && nx->addr_mode == MADDR_OFFSET &&
                    nx->op_count == 3u && nx->ops[1].kind == MOP_PREG &&
                    nx->ops[1].u.preg == dst && nx->ops[2].kind == MOP_IMM) {
                    int64_t comb = delta + nx->ops[2].u.imm;
                    uint8_t lw = nx->width;
                    bool fits = (comb >= -256 && comb <= 255) ||
                                (comb >= 0 && lw > 0u && (comb % (int64_t)lw) == 0 &&
                                 (comb / (int64_t)lw) <= 4095);
                    if (fits) {
                        nx->ops[1] = mop_preg_use(base);
                        nx->ops[2] = mop_imm(comb);
                    }
                }
                bool clob = false;
                for (uint8_t oi = 0u; oi < nx->op_count; ++oi) {
                    if (nx->ops[oi].kind == MOP_PREG && nx->ops[oi].is_def &&
                        (nx->ops[oi].u.preg == dst || nx->ops[oi].u.preg == base)) {
                        clob = true;
                        break;
                    }
                }
                if (clob) break;
            }
        }

        /* 3. Windowed ldp/stp pairing (scan forward up to k <= j + 6u). */
        for (uint32_t j = 0u; j + 1u < len; ++j) {
            MInst mi = insts[j];
            if ((mi.op != MI_A64_LDR && mi.op != MI_A64_STR) ||
                mi.aux_id != 0u || mi.is_signed || mi.is_volatile ||
                mi.addr_mode != MADDR_OFFSET || mi.op_count != 3u ||
                mi.ops[0].kind != MOP_PREG || mi.ops[1].kind != MOP_PREG ||
                mi.ops[2].kind != MOP_IMM) {
                continue;
            }
            bool is_ld = (mi.op == MI_A64_LDR);
            bool is_fp = a64_is_fp_preg(mi.ops[0].u.preg);
            bool width_ok = is_fp ? (mi.width == 4u || mi.width == 8u || mi.width == 16u)
                                  : (mi.width == 4u || mi.width == 8u);
            if (!width_ok) continue;

            MPReg r0 = mi.ops[0].u.preg;
            MPReg base = mi.ops[1].u.preg;
            int64_t o0 = mi.ops[2].u.imm;
            int64_t step = (int64_t)mi.width;
            /* If a load overwrites its own base register, subsequent loads use the new base. */
            if (is_ld && r0 == base) continue;

            uint32_t max_k = (j + 6u < len) ? (j + 6u) : (len - 1u);
            for (uint32_t k = j + 1u; k <= max_k; ++k) {
                const MInst *nx = &insts[k];
                if (nx->op == MI_NOP) continue;

                /* Check if insts[k] is a matching adjacent load/store to pair with insts[j]. */
                if (nx->op == mi.op && nx->aux_id == 0u && !nx->is_signed && !nx->is_volatile &&
                    nx->addr_mode == MADDR_OFFSET && nx->width == mi.width && nx->op_count == 3u &&
                    nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                    nx->ops[2].kind == MOP_IMM &&
                    a64_is_fp_preg(nx->ops[0].u.preg) == is_fp &&
                    nx->ops[1].u.preg == base) {
                    MPReg r1 = nx->ops[0].u.preg;
                    int64_t o1 = nx->ops[2].u.imm;
                    MPReg lo_r = r0, hi_r = r1;
                    int64_t base_off = o0;
                    bool adj = false;
                    if (o1 == o0 + step) {
                        adj = true;
                    } else if (o0 == o1 + step) {
                        lo_r = r1; hi_r = r0; base_off = o1;
                        adj = true;
                    }
                    bool reg_ok = !is_ld || (r0 != r1);
                    if (adj && reg_ok && (base_off % step) == 0 &&
                        (base_off / step) >= -64 && (base_off / step) <= 63) {
                        /* Verify soundness across intervening instructions m in (j, k). */
                        bool can_hoist_k = true;
                        bool can_sink_j  = !is_ld;
                        for (uint32_t m = j + 1u; m < k; ++m) {
                            const MInst *mid = &insts[m];
                            if (mid->op == MI_NOP) continue;
                            bool mid_barrier = mid->is_call || mid->is_volatile;
                            bool mid_mem = false, mid_store = false;
                            MPReg mid_base = MREG_NONE;
                            int64_t mid_off = 0;
                            int64_t mid_w = 0;
                            switch ((unsigned)mid->op) {
                                case MI_A64_LDR: case MI_A64_STR:
                                    if (mid->aux_id == 0u && mid->addr_mode == MADDR_OFFSET &&
                                        mid->op_count >= 3u && mid->ops[1].kind == MOP_PREG &&
                                        mid->ops[2].kind == MOP_IMM) {
                                        mid_mem = true;
                                        mid_store = (mid->op == MI_A64_STR);
                                        mid_base = mid->ops[1].u.preg;
                                        mid_off = mid->ops[2].u.imm;
                                        mid_w = (int64_t)mid->width;
                                    } else {
                                        mid_barrier = true;
                                    }
                                    break;
                                case MI_A64_LDP: case MI_A64_STP:
                                    if (mid->addr_mode == MADDR_OFFSET && mid->op_count >= 4u &&
                                        mid->ops[2].kind == MOP_PREG && mid->ops[3].kind == MOP_IMM) {
                                        mid_mem = true;
                                        mid_store = (mid->op == MI_A64_STP);
                                        mid_base = mid->ops[2].u.preg;
                                        mid_off = mid->ops[3].u.imm;
                                        mid_w = (int64_t)mid->width * 2;
                                    } else {
                                        mid_barrier = true;
                                    }
                                    break;
                                case MI_A64_LDR_REG: case MI_A64_STR_REG:
                                case MI_A64_LDAR: case MI_A64_STLR: case MI_A64_DMB:
                                case MI_A64_ATOMIC_RMW: case MI_A64_ATOMIC_CAS:
                                case MI_A64_MOV_SP: case MI_A64_TLS_ADDR:
                                case MI_A64_B: case MI_A64_BCOND:
                                case MI_A64_CBZ: case MI_A64_CBNZ:
                                case MI_A64_BL: case MI_A64_BLR:
                                case MI_A64_SWITCH_TBL: case MI_A64_RET:
                                case MI_A64_TAIL_B: case MI_A64_TAIL_BR:
                                case MI_A64_UDF:
                                    mid_barrier = true;
                                    break;
                                case MI_A64_SYM_ADDR:
                                    if (mid->op_count >= 2u && mid->ops[1].kind == MOP_SYM &&
                                        mid->ops[1].u.sym.use_got) {
                                        mid_barrier = true;
                                    }
                                    break;
                                default:
                                    break;
                            }
                            if (mid_barrier) {
                                can_hoist_k = false;
                                can_sink_j  = false;
                                break;
                            }
                            bool rd_r0 = false, wr_r0 = false;
                            bool rd_r1 = false, wr_r1 = false;
                            bool wr_base = false;
                            for (uint8_t oi = 0u; oi < mid->op_count; ++oi) {
                                if (mid->ops[oi].kind != MOP_PREG) continue;
                                MPReg p = mid->ops[oi].u.preg;
                                if (p == base && mid->ops[oi].is_def) wr_base = true;
                                if (p == r0) {
                                    if (mid->ops[oi].is_use) rd_r0 = true;
                                    if (mid->ops[oi].is_def) wr_r0 = true;
                                }
                                if (p == r1) {
                                    if (mid->ops[oi].is_use) rd_r1 = true;
                                    if (mid->ops[oi].is_def) wr_r1 = true;
                                }
                            }
                            (void)rd_r0;
                            if (wr_base) {
                                can_hoist_k = false;
                                can_sink_j  = false;
                                break;
                            }
                            if (is_ld) {
                                /* Hoisting load k to j: mid must not read/write r1, nor store to [base, o1]. */
                                if (rd_r1 || wr_r1) can_hoist_k = false;
                                if (mid_mem && mid_store) {
                                    bool disj = (mid_base == base) &&
                                                (mid_off + mid_w <= o1 || o1 + step <= mid_off);
                                    if (!disj) can_hoist_k = false;
                                }
                            } else {
                                /* Sinking store j to k: mid must not overwrite r0, nor touch [base, o0]. */
                                if (wr_r0) can_sink_j = false;
                                if (mid_mem) {
                                    bool disj = (mid_base == base) &&
                                                (mid_off + mid_w <= o0 || o0 + step <= mid_off);
                                    if (!disj) can_sink_j = false;
                                }
                                /* Hoisting store k to j: mid must not overwrite r1, nor touch [base, o1]. */
                                if (wr_r1) can_hoist_k = false;
                                if (mid_mem) {
                                    bool disj = (mid_base == base) &&
                                                (mid_off + mid_w <= o1 || o1 + step <= mid_off);
                                    if (!disj) can_hoist_k = false;
                                }
                            }
                            if (!can_hoist_k && !can_sink_j) break;
                        }
                        if (can_sink_j || can_hoist_k) {
                            MInst pair = minst_make_4(
                                is_ld ? MI_A64_LDP : MI_A64_STP,
                                mi.width, mi.loc_idx,
                                is_ld ? mop_preg_def(lo_r) : mop_preg_use(lo_r),
                                is_ld ? mop_preg_def(hi_r) : mop_preg_use(hi_r),
                                mop_preg_use(base), mop_imm(base_off));
                            pair.addr_mode = MADDR_OFFSET;
                            if (can_sink_j) {
                                insts[j].op = MI_NOP; insts[j].op_count = 0u;
                                insts[k] = pair;
                            } else {
                                insts[j] = pair;
                                insts[k].op = MI_NOP; insts[k].op_count = 0u;
                            }
                            break;
                        }
                    }
                }

                /* Early-stop scan if insts[k] is a hard barrier or modifies `base`. */
                if (nx->is_call || nx->is_volatile ||
                    nx->op == MI_A64_B || nx->op == MI_A64_BCOND ||
                    nx->op == MI_A64_CBZ || nx->op == MI_A64_CBNZ ||
                    nx->op == MI_A64_BL || nx->op == MI_A64_BLR ||
                    nx->op == MI_A64_SWITCH_TBL || nx->op == MI_A64_RET ||
                    nx->op == MI_A64_TAIL_B || nx->op == MI_A64_TAIL_BR ||
                    nx->op == MI_A64_DMB || nx->op == MI_A64_LDAR || nx->op == MI_A64_STLR ||
                    nx->op == MI_A64_ATOMIC_RMW || nx->op == MI_A64_ATOMIC_CAS ||
                    nx->op == MI_A64_MOV_SP || nx->op == MI_A64_TLS_ADDR) {
                    break;
                }
                bool clob_base = false;
                for (uint8_t oi = 0u; oi < nx->op_count; ++oi) {
                    if (nx->ops[oi].kind == MOP_PREG && nx->ops[oi].is_def &&
                        nx->ops[oi].u.preg == base) {
                        clob_base = true;
                        break;
                    }
                }
                if (clob_base) break;
            }
        }

        w = 0u;
        for (uint32_t j = 0u; j < len; ++j) {
            if (insts[j].op != MI_NOP) insts[w++] = insts[j];
        }
        blk->insts.len = w;
    }

    /* Post-RA switch dispatch tail-duplication (threaded indirect-branch BTB specialization):
     * If a small straight-line switch-table dispatch block D (<= 12 insts, ending in
     * MI_A64_SWITCH_TBL) — optionally preceded by a small 1-guard wrapper block G -> D
     * (e.g., Lua VM hook check `cbz wTrap, D`) — is jumped to via `b D`/`b G` by >= 2
     * predecessors, duplicate the dispatch sequence into up to 96 predecessors so each
     * handler gets its own `br x16` BTB entry. */
    if (mf->jtables.len > 0u && mf->blocks.len >= 3u) {
        uint32_t nb = mf->blocks.len;
        bool *is_disp = (bool *)calloc(nb, sizeof(bool));
        uint32_t *redir = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
        if (!is_disp || !redir) abort();

        /* Resolve empty fallthrough & single-jump trampoline blocks (up to 4 hops). */
        for (uint32_t b = 0u; b < nb; ++b) {
            uint32_t rb = b;
            for (uint32_t hop = 0u; hop < 4u && rb < nb; ++hop) {
                const MBlock *mb = &mf->blocks.data[rb];
                uint32_t nn = 0u;
                const MInst *only = NULL;
                for (uint32_t j = 0u; j < mb->insts.len; ++j) {
                    if (mb->insts.data[j].op != MI_NOP) { nn++; only = &mb->insts.data[j]; }
                }
                if (nn == 0u && rb + 1u < nb) { rb = rb + 1u; continue; }
                if (nn == 1u && only->op == MI_A64_B && only->op_count == 1u &&
                    only->ops[0].kind == MOP_BLOCK) {
                    rb = only->ops[0].u.block_id;
                    continue;
                }
                break;
            }
            redir[b] = rb;
        }

        for (uint32_t d = 1u; d < nb; ++d) {
            const MBlock *db = &mf->blocks.data[d];
            uint32_t cnt = 0u;
            bool ok = true;
            MOpcode last_op = MI_NOP;
            for (uint32_t j = 0u; j < db->insts.len; ++j) {
                const MInst *ins = &db->insts.data[j];
                if (ins->op == MI_NOP) continue;
                cnt++;
                last_op = ins->op;
                if (ins->is_call || ins->op == MI_A64_BL || ins->op == MI_A64_BLR ||
                    ins->op == MI_A64_B || ins->op == MI_A64_BCOND ||
                    ins->op == MI_A64_CBZ || ins->op == MI_A64_CBNZ ||
                    ins->op == MI_A64_RET || ins->op == MI_A64_TAIL_B ||
                    ins->op == MI_A64_TAIL_BR || ins->op == MI_A64_UDF ||
                    ins->op == MI_A64_TLS_ADDR) {
                    ok = false;
                    break;
                }
                if (ins->op == MI_A64_SWITCH_TBL && j + 1u < db->insts.len) {
                    for (uint32_t t = j + 1u; t < db->insts.len; ++t) {
                        if (db->insts.data[t].op != MI_NOP) { ok = false; break; }
                    }
                    if (!ok) break;
                }
            }
            if (ok && cnt >= 1u && cnt <= 12u && last_op == MI_A64_SWITCH_TBL) {
                is_disp[d] = true;
            }
        }

        for (uint32_t target_b = 1u; target_b < nb; ++target_b) {
            uint32_t disp_b = UINT32_MAX;
            uint32_t guard_b = UINT32_MAX;
            uint32_t guard_br_idx = 0u;
            uint32_t slow_b = UINT32_MAX;
            bool invert_guard = false;

            if (is_disp[target_b]) {
                disp_b = target_b;
            } else {
                const MBlock *gb = &mf->blocks.data[target_b];
                uint32_t non_nop[6];
                uint32_t nc = 0u;
                bool ok = true;
                for (uint32_t j = 0u; j < gb->insts.len; ++j) {
                    const MInst *ins = &gb->insts.data[j];
                    if (ins->op == MI_NOP) continue;
                    if (nc >= 5u || ins->is_call || ins->op == MI_A64_BL || ins->op == MI_A64_BLR ||
                        ins->op == MI_A64_FCMP || ins->op == MI_A64_RET ||
                        ins->op == MI_A64_TAIL_B || ins->op == MI_A64_TAIL_BR ||
                        ins->op == MI_A64_SWITCH_TBL || ins->op == MI_A64_TLS_ADDR) {
                        ok = false;
                        break;
                    }
                    non_nop[nc++] = j;
                }
                if (ok && nc >= 1u && nc <= 4u) {
                    uint32_t br_pos = nc - 1u;
                    uint32_t fall_b = (target_b + 1u < nb) ? (target_b + 1u) : UINT32_MAX;
                    if (nc >= 2u && gb->insts.data[non_nop[nc - 1u]].op == MI_A64_B &&
                        gb->insts.data[non_nop[nc - 1u]].ops[0].kind == MOP_BLOCK) {
                        fall_b = gb->insts.data[non_nop[nc - 1u]].ops[0].u.block_id;
                        br_pos = nc - 2u;
                    }
                    bool prefix_ok = true;
                    for (uint32_t pi = 0u; pi < br_pos; ++pi) {
                        MOpcode pop = gb->insts.data[non_nop[pi]].op;
                        if (pop == MI_A64_B || pop == MI_A64_BCOND ||
                            pop == MI_A64_CBZ || pop == MI_A64_CBNZ) {
                            prefix_ok = false;
                            break;
                        }
                    }
                    const MInst *br = &gb->insts.data[non_nop[br_pos]];
                    bool is_cb = (br->op == MI_A64_CBZ || br->op == MI_A64_CBNZ ||
                                  br->op == MI_A64_BCOND) &&
                                 br->op_count == 2u && br->ops[1].kind == MOP_BLOCK;
                    if (prefix_ok && is_cb && fall_b < nb) {
                        uint32_t br_tgt = br->ops[1].u.block_id;
                        uint32_t r_br   = (br_tgt < nb) ? redir[br_tgt] : UINT32_MAX;
                        uint32_t r_fall = redir[fall_b];
                        if (r_br < nb && is_disp[r_br] && r_fall != target_b && r_fall != r_br) {
                            disp_b = r_br;
                            guard_b = target_b;
                            guard_br_idx = non_nop[br_pos];
                            slow_b = r_fall;
                            invert_guard = true;
                        } else if (r_fall < nb && is_disp[r_fall] && r_br < nb &&
                                   r_br != target_b && r_br != r_fall) {
                            disp_b = r_fall;
                            guard_b = target_b;
                            guard_br_idx = non_nop[br_pos];
                            slow_b = r_br;
                            invert_guard = false;
                        }
                    }
                }
            }
            if (disp_b == UINT32_MAX) continue;

            uint32_t n_preds = 0u;
            for (uint32_t p = 0u; p < nb; ++p) {
                if (p == target_b || p == disp_b || redir[p] == target_b) continue;
                const MBlock *pb = &mf->blocks.data[p];
                if (pb->insts.len == 0u) continue;
                const MInst *last = &pb->insts.data[pb->insts.len - 1u];
                if (last->op == MI_A64_B && last->op_count == 1u &&
                    last->ops[0].kind == MOP_BLOCK && last->ops[0].u.block_id < nb &&
                    redir[last->ops[0].u.block_id] == target_b) {
                    n_preds++;
                }
            }
            if (n_preds < 2u) continue;

            uint32_t dup_cnt = 0u;
            for (uint32_t p = 0u; p < nb && dup_cnt < 96u; ++p) {
                if (p == target_b || p == disp_b || redir[p] == target_b) continue;
                MBlock *pb = &mf->blocks.data[p];
                if (pb->insts.len == 0u) continue;
                MInst *last = &pb->insts.data[pb->insts.len - 1u];
                if (last->op != MI_A64_B || last->op_count != 1u ||
                    last->ops[0].kind != MOP_BLOCK || last->ops[0].u.block_id >= nb ||
                    redir[last->ops[0].u.block_id] != target_b) {
                    continue;
                }
                pb->insts.len--;
                if (guard_b != UINT32_MAX) {
                    const MBlock *gb = &mf->blocks.data[guard_b];
                    for (uint32_t j = 0u; j < guard_br_idx; ++j) {
                        if (gb->insts.data[j].op != MI_NOP) {
                            PIR_VEC_PUSH(&pb->insts, gb->insts.data[j]);
                        }
                    }
                    MInst br_copy = gb->insts.data[guard_br_idx];
                    if (invert_guard) {
                        if (br_copy.op == MI_A64_CBZ)        br_copy.op = MI_A64_CBNZ;
                        else if (br_copy.op == MI_A64_CBNZ)  br_copy.op = MI_A64_CBZ;
                        else if (br_copy.op == MI_A64_BCOND) br_copy.ops[0] = mop_cond(pir_asm_invert_cond(br_copy.ops[0].u.cond));
                    }
                    br_copy.ops[1] = mop_block(slow_b);
                    PIR_VEC_PUSH(&pb->insts, br_copy);
                }
                const MBlock *db = &mf->blocks.data[disp_b];
                for (uint32_t j = 0u; j < db->insts.len; ++j) {
                    if (db->insts.data[j].op != MI_NOP) {
                        PIR_VEC_PUSH(&pb->insts, db->insts.data[j]);
                    }
                }
                dup_cnt++;
            }
        }
        free(redir);
        free(is_disp);
    }

    return true;
}
