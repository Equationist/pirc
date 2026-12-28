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

static bool a64_is_addsub_uimm(uint64_t u) {
    return u <= 4095u || (u <= (UINT64_C(4095) << 12u) && (u & 0xFFFu) == 0u);
}

static bool a64_is_addsub_signed_imm(int64_t off) {
    uint64_t mag = (off < 0) ? (0u - (uint64_t)off) : (uint64_t)off;
    return a64_is_addsub_uimm(mag);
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
    if (off > 0 && a64_is_addsub_uimm((uint64_t)off)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_A64_ADD_RI, 8u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
        return;
    }
    if (off < 0 && a64_is_addsub_uimm(0u - (uint64_t)off)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_A64_SUB_RI, 8u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(-off)));
        return;
    }
    uint64_t mag = (off < 0) ? (0u - (uint64_t)off) : (uint64_t)off;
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

static void emit_mem_at_base_off_ex(MInstVec *out, bool is_load, MPReg reg,
                                    MPReg base, int64_t off, uint8_t width,
                                    bool is_signed, uint32_t aux_id2,
                                    MPReg addr_scratch, uint32_t loc) {
    if (fits_ldr_str_imm(off, width)) {
        MInst m = minst_make_3(is_load ? MI_A64_LDR : MI_A64_STR, width, loc,
            is_load ? mop_preg_def(reg) : mop_preg_use(reg), mop_preg_use(base), mop_imm(off));
        m.is_signed = is_signed;
        m.aux_id2   = aux_id2;
        PIR_VEC_PUSH(out, m);
        return;
    }
    emit_add_signed_off(out, addr_scratch, base, off, addr_scratch, loc);
    MInst m = minst_make_3(is_load ? MI_A64_LDR : MI_A64_STR, width, loc,
        is_load ? mop_preg_def(reg) : mop_preg_use(reg), mop_preg_use(addr_scratch), mop_imm(0));
    m.is_signed = is_signed;
    m.aux_id2   = aux_id2;
    PIR_VEC_PUSH(out, m);
}

static void emit_mem_at_base_off(MInstVec *out, bool is_load, MPReg reg,
                                 MPReg base, int64_t off, uint8_t width,
                                 bool is_signed, MPReg addr_scratch, uint32_t loc) {
    emit_mem_at_base_off_ex(out, is_load, reg, base, off, width, is_signed, 0u, addr_scratch, loc);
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
    if (a64_is_addsub_uimm(bytes)) {
        PIR_VEC_PUSH(out, minst_make_3(is_sub ? MI_A64_SUB_RI : MI_A64_ADD_RI, 8u, loc,
            mop_preg_def(A64_SP), mop_preg_use(A64_SP), mop_imm((int64_t)bytes)));
        return;
    }
    /* Materialize > 4095B offset into x16 */
    emit_mov_u64(out, A64_SCRATCH_GP1, bytes, loc);
    PIR_VEC_PUSH(out, minst_make_3(is_sub ? MI_A64_SUB_RR : MI_A64_ADD_RR, 8u, loc,
        mop_preg_def(A64_SP), mop_preg_use(A64_SP), mop_preg_use(A64_SCRATCH_GP1)));
}

static void emit_arm64_cs_saves(MInstVec *out, MPReg base_reg,
                                const MPReg *regs, uint32_t n_regs,
                                const int64_t *pair_off, uint32_t n_pairs,
                                uint32_t loc) {
    for (uint32_t i = 0u; i < n_pairs; ++i) {
        MPReg r0 = regs[i * 2u];
        if (i * 2u + 1u < n_regs) {
            MPReg r1 = regs[i * 2u + 1u];
            MInst stp = minst_make_4(MI_A64_STP, 8u, loc,
                mop_preg_use(r0), mop_preg_use(r1), mop_preg_use(base_reg), mop_imm(pair_off[i]));
            stp.addr_mode = MADDR_OFFSET;
            PIR_VEC_PUSH(out, stp);
        } else {
            emit_mem_at_base_off(out, false, r0, base_reg, pair_off[i],
                                 8u, false, A64_SCRATCH_GP1, loc);
        }
    }
}

static void emit_arm64_cs_restores(MInstVec *out, MPReg base_reg,
                                   const MPReg *regs, uint32_t n_regs,
                                   const int64_t *pair_off, uint32_t n_pairs,
                                   uint32_t loc) {
    for (uint32_t i = n_pairs; i-- > 0u; ) {
        MPReg r0 = regs[i * 2u];
        if (i * 2u + 1u < n_regs) {
            MPReg r1 = regs[i * 2u + 1u];
            MInst ldp = minst_make_4(MI_A64_LDP, 8u, loc,
                mop_preg_def(r0), mop_preg_def(r1), mop_preg_use(base_reg), mop_imm(pair_off[i]));
            ldp.addr_mode = MADDR_OFFSET;
            PIR_VEC_PUSH(out, ldp);
        } else {
            emit_mem_at_base_off(out, true, r0, base_reg, pair_off[i],
                                 8u, false, A64_SCRATCH_GP1, loc);
        }
    }
}

static void emit_arm64_prologue(MInstVec *out, const MFunc *mf, bool leaf_no_fp,
                                const MPReg *cs_gp, uint32_t n_cs_gp,
                                const int64_t *cs_gp_off, uint32_t n_gp_pairs,
                                const MPReg *cs_fp, uint32_t n_cs_fp,
                                const int64_t *cs_fp_off, uint32_t n_fp_pairs,
                                int probe_mode, bool is_linux_va, bool is_win64_va,
                                bool need_stack_realign, uint64_t align_req,
                                uint64_t max_sp_drop, bool save_aligned_base,
                                int64_t aligned_base_off, uint32_t ploc) {
    if (leaf_no_fp) {
        uint64_t fsz = mf->local_frame_size;
        if (fsz == 0u) return;
        bool fold_gp_pair = (n_cs_gp >= 2u && fsz <= 496u);
        bool fold_gp_one  = (n_cs_gp == 1u && fsz <= 240u);
        bool fold_fp_pair = (n_cs_gp == 0u && n_cs_fp >= 2u && fsz <= 496u);
        bool fold_fp_one  = (n_cs_gp == 0u && n_cs_fp == 1u && fsz <= 240u);
        uint32_t gp_start = 0u, fp_start = 0u;
        if (fold_gp_pair) {
            MInst stp = minst_make_4(MI_A64_STP, 8u, ploc,
                mop_preg_use(cs_gp[0]), mop_preg_use(cs_gp[1]),
                mop_preg_defuse(A64_SP), mop_imm(-(int64_t)fsz));
            stp.addr_mode = MADDR_PRE_INDEX;
            PIR_VEC_PUSH(out, stp);
            gp_start = 1u;
        } else if (fold_gp_one) {
            MInst st = minst_make_3(MI_A64_STR, 8u, ploc,
                mop_preg_use(cs_gp[0]), mop_preg_defuse(A64_SP), mop_imm(-(int64_t)fsz));
            st.addr_mode = MADDR_PRE_INDEX;
            PIR_VEC_PUSH(out, st);
            gp_start = 1u;
        } else if (fold_fp_pair) {
            MInst stp = minst_make_4(MI_A64_STP, 8u, ploc,
                mop_preg_use(cs_fp[0]), mop_preg_use(cs_fp[1]),
                mop_preg_defuse(A64_SP), mop_imm(-(int64_t)fsz));
            stp.addr_mode = MADDR_PRE_INDEX;
            PIR_VEC_PUSH(out, stp);
            fp_start = 1u;
        } else if (fold_fp_one) {
            MInst st = minst_make_3(MI_A64_STR, 8u, ploc,
                mop_preg_use(cs_fp[0]), mop_preg_defuse(A64_SP), mop_imm(-(int64_t)fsz));
            st.addr_mode = MADDR_PRE_INDEX;
            PIR_VEC_PUSH(out, st);
            fp_start = 1u;
        } else {
            emit_sp_adjust(out, true, fsz, 0, ploc);
        }
        if (gp_start < n_gp_pairs) {
            emit_arm64_cs_saves(out, A64_SP, cs_gp + gp_start * 2u, n_cs_gp - gp_start * 2u,
                                cs_gp_off + gp_start, n_gp_pairs - gp_start, ploc);
        }
        if (fp_start < n_fp_pairs) {
            emit_arm64_cs_saves(out, A64_SP, cs_fp + fp_start * 2u, n_cs_fp - fp_start * 2u,
                                cs_fp_off + fp_start, n_fp_pairs - fp_start, ploc);
        }
        return;
    }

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
    emit_arm64_cs_saves(out, A64_FP_REG, cs_gp, n_cs_gp, cs_gp_off, n_gp_pairs, ploc);

    /* Save callee-saved FP pairs (d8..d15, 8 bytes each). */
    emit_arm64_cs_saves(out, A64_FP_REG, cs_fp, n_cs_fp, cs_fp_off, n_fp_pairs, ploc);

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
        case MI_A64_FMOV_G2F:
        case MI_A64_FMOV_F2G:
        case MI_A64_ADD_RR:
        case MI_A64_ADD_RI:
        case MI_A64_ADDS_RR:
        case MI_A64_ADDS_RI:
        case MI_A64_SUB_RR:
        case MI_A64_SUB_RI:
        case MI_A64_SUBS_RR:
        case MI_A64_SUBS_RI:
        case MI_A64_ADC:
        case MI_A64_SBC:
        case MI_A64_EXTR:
        case MI_A64_MUL:
        case MI_A64_MADD:
        case MI_A64_MSUB:
        case MI_A64_SMULL:
        case MI_A64_UMULL:
        case MI_A64_SMULH:
        case MI_A64_UMULH:
        case MI_A64_SDIV:
        case MI_A64_UDIV:
        case MI_A64_AND_RR:
        case MI_A64_AND_RI:
        case MI_A64_ORR_RR:
        case MI_A64_ORR_RI:
        case MI_A64_EOR_RR:
        case MI_A64_EOR_RI:
        case MI_A64_LSL_RR:
        case MI_A64_LSR_RR:
        case MI_A64_ASR_RR:
        case MI_A64_ROR_RR:
        case MI_A64_LSL_RI:
        case MI_A64_LSR_RI:
        case MI_A64_ASR_RI:
        case MI_A64_ROR_RI:
        case MI_A64_CLZ:
        case MI_A64_RBIT:
        case MI_A64_REV:
        case MI_A64_REV16:
        case MI_A64_SXTB:
        case MI_A64_SXTH:
        case MI_A64_SXTW:
        case MI_A64_UXTB:
        case MI_A64_UXTH:
        case MI_A64_CMP_RR:
        case MI_A64_CMP_RI:
        case MI_A64_CCMP:
        case MI_A64_CMP_SXTW:
        case MI_A64_CMP_ASR63:
        case MI_A64_CSET:
        case MI_A64_CSEL:
        case MI_A64_CSINC:
        case MI_A64_CNEG:
        case MI_A64_UBFX:
        case MI_A64_FADD:
        case MI_A64_FSUB:
        case MI_A64_FMUL:
        case MI_A64_FDIV:
        case MI_A64_FNEG:
        case MI_A64_FABS:
        case MI_A64_FSQRT:
        case MI_A64_FMADD:
        case MI_A64_FMINNM:
        case MI_A64_FMAXNM:
        case MI_A64_FRINTM:
        case MI_A64_FRINTP:
        case MI_A64_FRINTZ:
        case MI_A64_FRINTA:
        case MI_A64_FCMP:
        case MI_A64_FCSEL:
        case MI_A64_FCVT:
        case MI_A64_SCVTF:
        case MI_A64_UCVTF:
        case MI_A64_FCVTZS:
        case MI_A64_FCVTZU:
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
        case MI_A64_TBZ:
        case MI_A64_TBNZ:
            return allow_branch;
        default:
            return false;
    }
}

static bool a64_sw_op_needs_64(const MInst *ins, uint32_t k) {
    if (ins->width > 4u) return true;
    if ((ins->op == MI_A64_LDR || ins->op == MI_A64_LDR_REG) && k == 0u &&
        ins->is_signed && (ins->width == 4u || ins->aux_id2 == 8u)) {
        return true;
    }
    if ((ins->op == MI_A64_LDR || ins->op == MI_A64_STR) && k == 1u) return true;
    if ((ins->op == MI_A64_LDR_REG || ins->op == MI_A64_STR_REG) &&
        (k == 1u || (k == 2u && ins->aux_lane2 != 1u))) {
        return true;
    }
    return false;
}

static bool a64_sw_op_uses_sp_at(const MInst *ins, uint32_t op_idx) {
    switch ((unsigned)ins->op) {
        case MI_COPY:
        case MI_A64_MOV_RR:
        case MI_A64_ADD_RI:
        case MI_A64_ADDS_RI:
        case MI_A64_SUB_RI:
        case MI_A64_SUBS_RI:
        case MI_A64_ADD_RR:
        case MI_A64_ADDS_RR:
        case MI_A64_LDR:
        case MI_A64_STR:
        case MI_A64_LDR_REG:
        case MI_A64_STR_REG:
            return op_idx == 1u;
        case MI_A64_SUB_RR:
        case MI_A64_SUBS_RR:
            return op_idx == 1u && ins->aux_id != 1u; /* aux_id==1 is neg (sub dst, xzr, src) */
        case MI_A64_CMP_RI:
        case MI_A64_CMP_SXTW:
        case MI_A64_CMP_ASR63:
            return op_idx == 0u;
        default:
            return false;
    }
}

static bool a64_sw_check_gp_op(const MInst *ins, uint32_t op_idx, MPReg p, bool is_def) {
    if (p == A64_FP_REG || p == A64_LR_REG || p == A64_GP(18u) ||
        p == A64_SCRATCH_GP0 || p == A64_SCRATCH_GP1 || p == A64_SCRATCH_GP2) {
        return false;
    }
    if (p == A64_SP) {
        /* Reg 31 is SP in def or SP-encoding operand slots, XZR as read-only source elsewhere. */
        if (is_def || a64_sw_op_uses_sp_at(ins, op_idx)) return false;
    }
    return true;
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
    if ((ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ) &&
        ins->op_count == 3u && ins->ops[2].kind == MOP_BLOCK) {
        *out_tgt_op_idx = 2u;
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

/* =========================================================================
 * Extended ARM64 Full-Frame Fast-Path Shrink-Wrapping
 * =========================================================================
 * Extends the generic Tier-1 shrink-wrapper with four ARM64-specific wins:
 *   1. Guard block CLONING when pred_cnt > 1 (e.g., cold error call block
 *      falling through to fast body in duk_push_tval).
 *   2. Deferred FP callee-saved arg copies (`fmov d8..d15, d0..d7`).
 *   3. Deferred pure `MI_FRAME_ADDR` definitions of callee-saved GP regs
 *      that are never read on the fast path (e.g., duk_set_top_unsafe).
 *   4. Remapped entry-block callee-saved GP definitions using dead-on-entry
 *      caller-saved temporaries x9..x14 (e.g., `ldr x22, [x19, #112]` ->
 *      `ldr x10, [x0, #112]` + deferred `mov x22, x10` in sw_prologue).
 */
#define A64_SW_MAX_B0       40u
#define A64_SW_MAX_EARLY    16u
#define A64_SW_MAX_GUARDS   12u
#define A64_SW_MAX_EARLIES  16u
#define A64_SW_MAX_DEF_INS  16u
#define A64_SW_DEFERRED_ONLY ((MPReg)0xFEu)

enum {
    A64_SW_EDGE_FRONTIER = 0u,
    A64_SW_EDGE_GUARD    = 1u,
    A64_SW_EDGE_EARLY    = 2u
};

enum {
    A64_SW_ACT_KEEP   = 0u,
    A64_SW_ACT_DELETE = 1u,
    A64_SW_ACT_REMAP  = 2u
};

typedef struct {
    uint32_t orig_blk;
    uint32_t brc_tgt_idx;
    uint32_t t_orig;
    uint32_t f_orig;
    uint8_t  t_kind;
    uint8_t  f_kind;
    uint32_t t_idx;
    uint32_t f_idx;
    uint8_t  inst_act[A64_SW_MAX_B0];
    MPReg    remap_dst[A64_SW_MAX_B0];
} A64SwGuard;

typedef struct {
    uint32_t orig_blk;
    uint32_t hop2_blk;
} A64SwEarly;

typedef struct {
    A64SwGuard guards[A64_SW_MAX_GUARDS];
    A64SwEarly earlies[A64_SW_MAX_EARLIES];
    MInst      def_insts[A64_SW_MAX_DEF_INS];
    MPReg      cs_gp_map[32];
    uint8_t    cs_gp_w[32];
    MPReg      cs_fp_map[32];
    uint32_t   n_guards;
    uint32_t   n_early;
    uint32_t   n_def_insts;
    uint32_t   written_gp;
    uint32_t   src_gp;
    uint32_t   temp_gp;
    uint32_t   written_fp;
    uint32_t   src_fp;
    uint32_t   slow_orig;
} A64SwState;

static bool a64_ext_in_guards(const A64SwState *st, uint32_t blk_id) {
    for (uint32_t i = 0u; i < st->n_guards; ++i) {
        if (st->guards[i].orig_blk == blk_id) return true;
    }
    return false;
}

static bool a64_ext_u32_in(const uint32_t *arr, uint32_t n, uint32_t v) {
    for (uint32_t i = 0u; i < n; ++i) {
        if (arr[i] == v) return true;
    }
    return false;
}

static bool a64_ext_check_early_insts(const MBlock *eb, uint32_t limit,
                                      const A64SwState *st,
                                      uint32_t *clobbered_gp, uint32_t *clobbered_fp) {
    for (uint32_t j = 0u; j < limit; ++j) {
        const MInst *ins = &eb->insts.data[j];
        if (!a64_sw_inst_allowed(ins, false)) return false;

        /* Pass 1: validate all register uses. */
        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            const MOperand *op = &ins->ops[k];
            if (op->kind != MOP_PREG || !op->is_use) continue;
            MPReg p = op->u.preg;
            if (a64_is_fp_preg(p)) {
                uint32_t fr = a64_reg_num(p);
                if (a64_sw_is_cs_fp(p, NULL)) {
                    if (ins->width > 8u || fr >= 32u || st->cs_fp_map[fr] == PIR_SW_MPREG_NONE) {
                        return false;
                    }
                    uint32_t sr = a64_reg_num(st->cs_fp_map[fr]);
                    if (sr >= 32u || (*clobbered_fp & (1u << sr)) != 0u) return false;
                }
                continue;
            }
            if (!a64_sw_check_gp_op(ins, k, p, false)) return false;
            if (a64_sw_is_cs_gp(p, NULL)) {
                uint32_t r = a64_reg_num(p);
                if (r >= 32u || st->cs_gp_map[r] == PIR_SW_MPREG_NONE ||
                    st->cs_gp_map[r] == A64_SW_DEFERRED_ONLY) {
                    return false;
                }
                uint32_t sr = a64_reg_num(st->cs_gp_map[r]);
                if (sr >= 32u || (*clobbered_gp & (1u << sr)) != 0u) return false;
                if (st->cs_gp_w[r] == 4u && a64_sw_op_needs_64(ins, k)) return false;
            } else {
                uint32_t r = a64_reg_num(p);
                if (r < 32u && (st->temp_gp & (1u << r)) != 0u &&
                    (*clobbered_gp & (1u << r)) == 0u) {
                    return false;
                }
            }
        }
        /* Pass 2: validate all register defs and track clobbers. */
        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            const MOperand *op = &ins->ops[k];
            if (op->kind != MOP_PREG || !op->is_def) continue;
            MPReg p = op->u.preg;
            if (a64_is_fp_preg(p)) {
                if (a64_sw_is_cs_fp(p, NULL)) return false;
                uint32_t fr = a64_reg_num(p);
                if (fr < 32u) *clobbered_fp |= (1u << fr);
                continue;
            }
            if (a64_sw_is_cs_gp(p, NULL) || !a64_sw_check_gp_op(ins, k, p, true)) {
                return false;
            }
            uint32_t r = a64_reg_num(p);
            if (r < 32u) *clobbered_gp |= (1u << r);
        }
    }
    return true;
}

static bool a64_ext_check_early_blk(const MFunc *mf, uint32_t cand_id,
                                    const A64SwState *st, uint32_t *out_hop2) {
    *out_hop2 = UINT32_MAX;
    const MBlock *eb = &mf->blocks.data[cand_id];
    uint32_t elen = eb->insts.len;
    if (elen == 0u || elen > A64_SW_MAX_EARLY) return false;

    uint32_t clob_gp = 0u, clob_fp = 0u;
    const MInst *last = &eb->insts.data[elen - 1u];
    if (a64_sw_is_early_term(last)) {
        return a64_ext_check_early_insts(eb, elen - 1u, st, &clob_gp, &clob_fp);
    }
    if (last->op == MI_A64_B && last->op_count == 1u && last->ops[0].kind == MOP_BLOCK) {
        uint32_t nxt = last->ops[0].u.block_id;
        if (nxt == 0u || nxt == cand_id || nxt >= mf->blocks.len) return false;
        const MBlock *eb2 = &mf->blocks.data[nxt];
        uint32_t elen2 = eb2->insts.len;
        if (elen2 == 0u || (elen - 1u) + elen2 > A64_SW_MAX_EARLY) return false;
        if (!a64_sw_is_early_term(&eb2->insts.data[elen2 - 1u])) return false;
        if (!a64_ext_check_early_insts(eb, elen - 1u, st, &clob_gp, &clob_fp)) return false;
        if (!a64_ext_check_early_insts(eb2, elen2 - 1u, st, &clob_gp, &clob_fp)) return false;
        *out_hop2 = nxt;
        return true;
    }
    return false;
}

static void a64_ext_rewrite_uses(MInst *ins, const A64SwState *st) {
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind != MOP_PREG || !ins->ops[k].is_use) continue;
        MPReg p = ins->ops[k].u.preg;
        if (a64_is_fp_preg(p)) {
            if (a64_sw_is_cs_fp(p, NULL)) {
                uint32_t r = a64_reg_num(p);
                if (r < 32u && st->cs_fp_map[r] != PIR_SW_MPREG_NONE) {
                    ins->ops[k].u.preg = st->cs_fp_map[r];
                }
            }
        } else if (a64_sw_is_cs_gp(p, NULL)) {
            uint32_t r = a64_reg_num(p);
            if (r < 32u && st->cs_gp_map[r] != PIR_SW_MPREG_NONE &&
                st->cs_gp_map[r] != A64_SW_DEFERRED_ONLY) {
                ins->ops[k].u.preg = st->cs_gp_map[r];
            }
        }
    }
}

static bool a64_ext_validate_guard(const MFunc *mf, uint32_t old_n, uint32_t cur_blk,
                                   bool is_root, bool allow_spine_copies, const A64SwState *st,
                                   A64SwGuard *out_node, A64SwState *out_next) {
    if (cur_blk >= old_n) return false;
    const MBlock *gb = &mf->blocks.data[cur_blk];
    uint32_t len = gb->insts.len;
    if (len < 2u || len > A64_SW_MAX_B0) return false;

    const MInst *br_c = &gb->insts.data[len - 2u];
    const MInst *br_u = &gb->insts.data[len - 1u];
    uint32_t brc_tgt_idx = 0u;
    if (!a64_sw_match_cond_br(br_c, &brc_tgt_idx) ||
        br_u->op != MI_A64_B || br_u->op_count != 1u || br_u->ops[0].kind != MOP_BLOCK) {
        return false;
    }
    uint32_t t_blk = br_c->ops[brc_tgt_idx].u.block_id;
    uint32_t f_blk = br_u->ops[0].u.block_id;
    if (t_blk == 0u || f_blk == 0u || t_blk == f_blk ||
        t_blk == cur_blk || f_blk == cur_blk ||
        t_blk >= old_n || f_blk >= old_n) {
        return false;
    }
    if (a64_ext_in_guards(st, t_blk) || a64_ext_in_guards(st, f_blk)) {
        return false;
    }

    /* Pre-scan block register usage so temp allocation & arg-copy clobber checks are exact. */
    uint32_t b0_mentioned_gp = 0u, b0_written_gp = 0u, b0_written_fp = 0u;
    if (is_root || allow_spine_copies) {
        for (uint32_t j = 0u; j + 1u < len; ++j) {
            const MInst *ins = &gb->insts.data[j];
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind != MOP_PREG) continue;
                MPReg p = ins->ops[k].u.preg;
                uint32_t r = a64_reg_num(p);
                if (r >= 32u) continue;
                if (a64_is_fp_preg(p)) {
                    if (ins->ops[k].is_def) b0_written_fp |= (1u << r);
                } else {
                    b0_mentioned_gp |= (1u << r);
                    if (ins->ops[k].is_def) b0_written_gp |= (1u << r);
                }
            }
        }
    }

    A64SwState next = *st;
    uint8_t inst_act[A64_SW_MAX_B0];
    MPReg   remap_dst[A64_SW_MAX_B0];
    memset(inst_act, 0, sizeof(inst_act));
    memset(remap_dst, 0, sizeof(remap_dst));

    for (uint32_t j = 0u; j + 1u < len; ++j) {
        const MInst *ins = &gb->insts.data[j];
        bool is_last_br = (j + 2u == len);

        /* Case A (entry only): pure MI_FRAME_ADDR into a callee-saved GP reg -> defer to sw_prologue. */
        if (is_root && !is_last_br && ins->op == MI_FRAME_ADDR &&
            ins->op_count >= 2u && ins->ops[0].kind == MOP_PREG &&
            ins->ops[0].is_def && !ins->ops[0].is_use &&
            a64_sw_is_cs_gp(ins->ops[0].u.preg, NULL)) {
            uint32_t dn = a64_reg_num(ins->ops[0].u.preg);
            if (dn >= 32u || next.cs_gp_map[dn] != PIR_SW_MPREG_NONE ||
                next.n_def_insts >= A64_SW_MAX_DEF_INS) {
                return false;
            }
            next.cs_gp_map[dn] = A64_SW_DEFERRED_ONLY;
            inst_act[j] = A64_SW_ACT_DELETE;
            next.def_insts[next.n_def_insts++] = *ins;
            continue;
        }

        if (!a64_sw_inst_allowed(ins, is_last_br)) return false;

        /* Case B (entry or intact spine): incoming GP arg copy `mov xCS, xArg` when xArg is never written. */
        if ((is_root || allow_spine_copies) && !is_last_br &&
            (ins->op == MI_COPY || ins->op == MI_A64_MOV_RR) &&
            (ins->width == 4u || ins->width == 8u) &&
            ins->op_count == 2u &&
            ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
            a64_sw_is_cs_gp(ins->ops[0].u.preg, NULL) &&
            a64_sw_is_safe_arg_gp(ins->ops[1].u.preg, NULL)) {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            uint32_t dn = a64_reg_num(d);
            uint32_t sn = a64_reg_num(s);
            if (dn >= 32u || sn >= 32u || next.cs_gp_map[dn] != PIR_SW_MPREG_NONE ||
                next.n_def_insts >= A64_SW_MAX_DEF_INS) {
                return false;
            }
            if ((next.written_gp & (1u << sn)) == 0u && (b0_written_gp & (1u << sn)) == 0u) {
                next.cs_gp_map[dn] = s;
                next.cs_gp_w[dn]   = ins->width;
                next.src_gp       |= (1u << sn);
                inst_act[j]        = A64_SW_ACT_DELETE;
                next.def_insts[next.n_def_insts++] = *ins;
                continue;
            }
            /* Otherwise fall through to Case D (if is_root) to remap into a free temp x9..x14. */
        }

        /* Case C (entry only): incoming FP arg copy `fmov dCS, dArg` (d8..d15 <- d0..d7). */
        if (is_root && !is_last_br &&
            (ins->op == MI_COPY || ins->op == MI_A64_FMOV_RR) &&
            (ins->width == 4u || ins->width == 8u) &&
            ins->op_count == 2u &&
            ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
            a64_sw_is_cs_fp(ins->ops[0].u.preg, NULL) &&
            a64_is_fp_preg(ins->ops[1].u.preg) && a64_reg_num(ins->ops[1].u.preg) <= 7u) {
            MPReg s = ins->ops[1].u.preg;
            uint32_t dn = a64_reg_num(ins->ops[0].u.preg);
            uint32_t sn = a64_reg_num(s);
            if (dn >= 32u || sn >= 32u || next.cs_fp_map[dn] != PIR_SW_MPREG_NONE ||
                (next.written_fp & (1u << sn)) != 0u || (b0_written_fp & (1u << sn)) != 0u ||
                next.n_def_insts >= A64_SW_MAX_DEF_INS) {
                return false;
            }
            next.cs_fp_map[dn] = s;
            next.src_fp       |= (1u << sn);
            inst_act[j]        = A64_SW_ACT_DELETE;
            next.def_insts[next.n_def_insts++] = *ins;
            continue;
        }

        /* Case D (entry only): single-def instruction writing a callee-saved GP reg ->
         * redirect def into a dead-on-entry free temp x9..x14 and defer `mov xCS, xTmp`. */
        if (is_root && !is_last_br && ins->op_count >= 1u &&
            ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def && !ins->ops[0].is_use &&
            a64_sw_is_cs_gp(ins->ops[0].u.preg, NULL)) {
            MPReg d = ins->ops[0].u.preg;
            uint32_t dn = a64_reg_num(d);
            if (dn >= 32u || next.cs_gp_map[dn] != PIR_SW_MPREG_NONE ||
                next.n_def_insts >= A64_SW_MAX_DEF_INS) {
                return false;
            }
            /* Validate all remaining operands (must be uses only). */
            for (uint32_t k = 1u; k < ins->op_count; ++k) {
                const MOperand *op = &ins->ops[k];
                if (op->kind != MOP_PREG) continue;
                if (op->is_def) return false;
                MPReg p = op->u.preg;
                if (a64_is_fp_preg(p)) {
                    if (a64_sw_is_cs_fp(p, NULL)) {
                        uint32_t fr = a64_reg_num(p);
                        if (ins->width > 8u || fr >= 32u ||
                            next.cs_fp_map[fr] == PIR_SW_MPREG_NONE) {
                            return false;
                        }
                    }
                    continue;
                }
                if (!a64_sw_check_gp_op(ins, k, p, false)) return false;
                uint32_t r = a64_reg_num(p);
                if (a64_sw_is_cs_gp(p, NULL)) {
                    if (r >= 32u || next.cs_gp_map[r] == PIR_SW_MPREG_NONE ||
                        next.cs_gp_map[r] == A64_SW_DEFERRED_ONLY) {
                        return false;
                    }
                    if (next.cs_gp_w[r] == 4u && a64_sw_op_needs_64(ins, k)) return false;
                } else if (r < 32u && (next.temp_gp & (1u << r)) != 0u) {
                    return false;
                }
            }
            uint32_t busy = b0_mentioned_gp | next.src_gp | next.written_gp | next.temp_gp;
            MPReg tmp = PIR_SW_MPREG_NONE;
            for (uint32_t tr = 9u; tr <= 14u; ++tr) {
                if ((busy & (1u << tr)) == 0u) {
                    tmp = A64_GP(tr);
                    break;
                }
            }
            if (tmp == PIR_SW_MPREG_NONE) return false;
            uint32_t tn = a64_reg_num(tmp);
            inst_act[j]        = A64_SW_ACT_REMAP;
            remap_dst[j]       = tmp;
            next.cs_gp_map[dn] = tmp;
            next.cs_gp_w[dn]   = 8u;
            next.src_gp       |= (1u << tn);
            next.temp_gp      |= (1u << tn);
            next.def_insts[next.n_def_insts++] = minst_make_2(
                MI_A64_MOV_RR, 8u, ins->loc_idx, mop_preg_def(d), mop_preg_use(tmp));
            continue;
        }

        /* Case E: normal pure/load/branch instruction in guard block. */
        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            const MOperand *op = &ins->ops[k];
            if (op->kind != MOP_PREG) continue;
            MPReg p = op->u.preg;
            uint32_t r = a64_reg_num(p);
            if (a64_is_fp_preg(p)) {
                if (op->is_def) {
                    if (a64_sw_is_cs_fp(p, NULL)) return false;
                    if (r < 32u && (next.src_fp & (1u << r)) != 0u) return false;
                    if (r < 32u) next.written_fp |= (1u << r);
                }
                if (op->is_use && a64_sw_is_cs_fp(p, NULL)) {
                    if (ins->width > 8u || r >= 32u ||
                        next.cs_fp_map[r] == PIR_SW_MPREG_NONE) {
                        return false;
                    }
                }
                continue;
            }
            if (!a64_sw_check_gp_op(ins, k, p, op->is_def)) return false;
            if (!a64_sw_is_cs_gp(p, NULL) && r < 32u && (next.temp_gp & (1u << r)) != 0u) {
                return false;
            }
            if (op->is_def) {
                if (a64_sw_is_cs_gp(p, NULL)) return false;
                if (r < 32u && (next.src_gp & (1u << r)) != 0u) return false;
                if (r < 32u) next.written_gp |= (1u << r);
            }
            if (op->is_use && a64_sw_is_cs_gp(p, NULL)) {
                if (r >= 32u || next.cs_gp_map[r] == PIR_SW_MPREG_NONE ||
                    next.cs_gp_map[r] == A64_SW_DEFERRED_ONLY) {
                    return false;
                }
                if (next.cs_gp_w[r] == 4u && a64_sw_op_needs_64(ins, k)) return false;
            }
        }
    }
    if ((next.written_gp & next.src_gp) != 0u || (next.written_fp & next.src_fp) != 0u) {
        return false;
    }

    memset(out_node, 0, sizeof(*out_node));
    out_node->orig_blk    = cur_blk;
    out_node->brc_tgt_idx = brc_tgt_idx;
    out_node->t_orig      = t_blk;
    out_node->f_orig      = f_blk;
    out_node->t_kind      = A64_SW_EDGE_FRONTIER;
    out_node->f_kind      = A64_SW_EDGE_FRONTIER;
    memcpy(out_node->inst_act, inst_act, sizeof(inst_act));
    memcpy(out_node->remap_dst, remap_dst, sizeof(remap_dst));
    if (out_next) *out_next = next;
    return true;
}

static void a64_ext_classify_edges(const MFunc *mf, A64SwState *st) {
    for (uint32_t g = 0u; g < st->n_guards; ++g) {
        A64SwGuard *gn = &st->guards[g];
        for (int side = 0; side < 2; ++side) {
            uint8_t  *ek = (side == 0) ? &gn->t_kind : &gn->f_kind;
            uint32_t *ei = (side == 0) ? &gn->t_idx  : &gn->f_idx;
            uint32_t  ob = (side == 0) ? gn->t_orig  : gn->f_orig;
            if (*ek != A64_SW_EDGE_FRONTIER || a64_ext_in_guards(st, ob)) continue;
            uint32_t hop2 = UINT32_MAX;
            if (a64_ext_check_early_blk(mf, ob, st, &hop2) &&
                (hop2 == UINT32_MAX || !a64_ext_in_guards(st, hop2))) {
                uint32_t idx = UINT32_MAX;
                for (uint32_t e = 0u; e < st->n_early; ++e) {
                    if (st->earlies[e].orig_blk == ob && st->earlies[e].hop2_blk == hop2) {
                        idx = e;
                        break;
                    }
                }
                if (idx == UINT32_MAX) {
                    if (st->n_early >= A64_SW_MAX_EARLIES) continue;
                    idx = st->n_early++;
                    st->earlies[idx].orig_blk = ob;
                    st->earlies[idx].hop2_blk = hop2;
                }
                *ek = A64_SW_EDGE_EARLY;
                *ei = idx;
            }
        }
    }
}

static void a64_ext_rewire_frontier(A64SwState *st, uint32_t orig_blk, uint32_t new_gidx) {
    for (uint32_t g = 0u; g < st->n_guards; ++g) {
        A64SwGuard *gn = &st->guards[g];
        if (gn->t_kind == A64_SW_EDGE_FRONTIER && gn->t_orig == orig_blk) {
            gn->t_kind = A64_SW_EDGE_GUARD;
            gn->t_idx  = new_gidx;
        }
        if (gn->f_kind == A64_SW_EDGE_FRONTIER && gn->f_orig == orig_blk) {
            gn->f_kind = A64_SW_EDGE_GUARD;
            gn->f_idx  = new_gidx;
        }
    }
}

static bool a64_try_ext_shrink_wrap(MFunc *mf,
                                    uint32_t *out_prologue_blk, uint32_t *out_first_early_blk) {
    uint32_t old_n = mf->blocks.len;
    if (old_n < 2u) return false;
    uint32_t *pred_cnt = (uint32_t *)calloc((size_t)old_n, sizeof(uint32_t));
    if (!pred_cnt) return false;

    for (uint32_t b = 0u; b < old_n; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (a64_sw_reject_func_inst(ins)) {
                free(pred_cnt);
                return false;
            }
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id < old_n) {
                    pred_cnt[ins->ops[k].u.block_id]++;
                }
            }
        }
        if (b + 1u < old_n) {
            bool has_uncond = (blk->insts.len > 0u &&
                               a64_sw_is_uncond_term(blk->insts.data[blk->insts.len - 1u].op));
            if (!has_uncond) pred_cnt[b + 1u]++;
        }
    }
    for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
        const MJTable *tbl = &mf->jtables.data[jt];
        for (uint32_t k = 0u; k < tbl->num_entries; ++k) {
            if (tbl->targets[k] < old_n) pred_cnt[tbl->targets[k]]++;
        }
        if (tbl->default_blk < old_n) pred_cnt[tbl->default_blk]++;
    }
    if (pred_cnt[0] != 0u) {
        free(pred_cnt);
        return false;
    }

    A64SwState *cur  = (A64SwState *)calloc(1u, sizeof(A64SwState));
    A64SwState *best = (A64SwState *)calloc(1u, sizeof(A64SwState));
    if (!cur || !best) {
        free(cur); free(best); free(pred_cnt);
        return false;
    }
    for (uint32_t r = 0u; r < 32u; ++r) {
        cur->cs_gp_map[r] = PIR_SW_MPREG_NONE;
        cur->cs_fp_map[r] = PIR_SW_MPREG_NONE;
    }

    A64SwGuard root_node;
    if (!a64_ext_validate_guard(mf, old_n, 0u, true, true, cur, &root_node, cur)) {
        free(cur); free(best); free(pred_cnt);
        return false;
    }
    cur->guards[cur->n_guards++] = root_node;

    bool has_best     = false;
    bool spine_intact = true;
    for (;;) {
        a64_ext_classify_edges(mf, cur);

        uint32_t front[2u * A64_SW_MAX_GUARDS];
        uint32_t n_front = 0u;
        bool cycle_hit = false;
        for (uint32_t g = 0u; g < cur->n_guards; ++g) {
            const A64SwGuard *gn = &cur->guards[g];
            if (gn->t_kind == A64_SW_EDGE_FRONTIER) {
                if (a64_ext_in_guards(cur, gn->t_orig)) { cycle_hit = true; break; }
                if (!a64_ext_u32_in(front, n_front, gn->t_orig)) front[n_front++] = gn->t_orig;
            }
            if (gn->f_kind == A64_SW_EDGE_FRONTIER) {
                if (a64_ext_in_guards(cur, gn->f_orig)) { cycle_hit = true; break; }
                if (!a64_ext_u32_in(front, n_front, gn->f_orig)) front[n_front++] = gn->f_orig;
            }
        }
        if (cycle_hit || n_front == 0u) break;

        if (n_front == 1u && cur->n_early >= 1u) {
            cur->slow_orig = front[0];
            *best = *cur;
            has_best = true;
        }
        if (cur->n_guards >= A64_SW_MAX_GUARDS) break;

        if (n_front > 1u) spine_intact = false;

        /* Pick best expandable frontier block (allowing pred_cnt > 1 via cloning!). */
        uint32_t best_cand = UINT32_MAX;
        int      best_score = -1;
        bool     best_spine = false;
        A64SwGuard best_node;
        memset(&best_node, 0, sizeof(best_node));

        for (uint32_t fi = 0u; fi < n_front; ++fi) {
            uint32_t cand = front[fi];
            bool cand_spine = spine_intact && n_front == 1u && pred_cnt[cand] == 1u;
            A64SwGuard gnode;
            if (!a64_ext_validate_guard(mf, old_n, cand, false, cand_spine, cur, &gnode, NULL)) {
                continue;
            }
            uint32_t h1 = UINT32_MAX, h2 = UINT32_MAX;
            bool t_early = a64_ext_check_early_blk(mf, gnode.t_orig, cur, &h1) &&
                           (h1 == UINT32_MAX || !a64_ext_in_guards(cur, h1));
            bool f_early = a64_ext_check_early_blk(mf, gnode.f_orig, cur, &h2) &&
                           (h2 == UINT32_MAX || !a64_ext_in_guards(cur, h2));
            bool t_known = t_early || a64_ext_u32_in(front, n_front, gnode.t_orig);
            bool f_known = f_early || a64_ext_u32_in(front, n_front, gnode.f_orig);
            int score = (t_known && f_known) ? 3 : ((t_early || f_early) ? 2 : (pred_cnt[cand] == 1u ? 1 : 0));
            if (score > best_score) {
                best_score = score;
                best_cand  = cand;
                best_spine = cand_spine;
                best_node  = gnode;
                if (score == 3) break;
            }
        }
        if (best_cand == UINT32_MAX) break;
        if (!best_spine) spine_intact = false;
        if (!a64_ext_validate_guard(mf, old_n, best_cand, false, best_spine, cur, &best_node, cur)) {
            break;
        }
        uint32_t gidx = cur->n_guards;
        a64_ext_rewire_frontier(cur, best_cand, gidx);
        cur->guards[cur->n_guards++] = best_node;
    }

    free(cur);
    if (!has_best) {
        free(best);
        free(pred_cnt);
        return false;
    }

    uint32_t n_guards     = best->n_guards;
    uint32_t n_early      = best->n_early;
    uint32_t first_early  = n_guards;
    uint32_t prologue_blk = n_guards + n_early;
    uint32_t shift        = n_guards + n_early;

    MInstVec g_new[A64_SW_MAX_GUARDS];
    MInstVec e_new[A64_SW_MAX_EARLIES];
    memset(g_new, 0, sizeof(g_new));
    memset(e_new, 0, sizeof(e_new));

    for (uint32_t i = 0u; i < n_guards; ++i) {
        const A64SwGuard *gn = &best->guards[i];
        const MBlock *gb = &mf->blocks.data[gn->orig_blk];
        uint32_t len = gb->insts.len;
        for (uint32_t j = 0u; j + 2u < len; ++j) {
            if (gn->inst_act[j] == A64_SW_ACT_DELETE) continue;
            MInst mi = gb->insts.data[j];
            a64_ext_rewrite_uses(&mi, best);
            if (gn->inst_act[j] == A64_SW_ACT_REMAP) {
                mi.ops[0].u.preg = gn->remap_dst[j];
            }
            PIR_VEC_PUSH(&g_new[i], mi);
        }
        uint32_t t_new = (gn->t_kind == A64_SW_EDGE_GUARD) ? gn->t_idx
                       : (gn->t_kind == A64_SW_EDGE_EARLY) ? (first_early + gn->t_idx)
                                                           : prologue_blk;
        uint32_t f_new = (gn->f_kind == A64_SW_EDGE_GUARD) ? gn->f_idx
                       : (gn->f_kind == A64_SW_EDGE_EARLY) ? (first_early + gn->f_idx)
                                                           : prologue_blk;
        MInst new_brc = gb->insts.data[len - 2u];
        a64_ext_rewrite_uses(&new_brc, best);
        new_brc.ops[gn->brc_tgt_idx].u.block_id = t_new;
        PIR_VEC_PUSH(&g_new[i], new_brc);
        MInst new_bru = gb->insts.data[len - 1u];
        new_bru.ops[0].u.block_id = f_new;
        PIR_VEC_PUSH(&g_new[i], new_bru);
    }

    for (uint32_t i = 0u; i < n_early; ++i) {
        const MBlock *eb = &mf->blocks.data[best->earlies[i].orig_blk];
        if (best->earlies[i].hop2_blk == UINT32_MAX) {
            for (uint32_t j = 0u; j < eb->insts.len; ++j) {
                MInst mi = eb->insts.data[j];
                a64_ext_rewrite_uses(&mi, best);
                PIR_VEC_PUSH(&e_new[i], mi);
            }
        } else {
            for (uint32_t j = 0u; j + 1u < eb->insts.len; ++j) {
                MInst mi = eb->insts.data[j];
                a64_ext_rewrite_uses(&mi, best);
                PIR_VEC_PUSH(&e_new[i], mi);
            }
            const MBlock *eb2 = &mf->blocks.data[best->earlies[i].hop2_blk];
            for (uint32_t j = 0u; j < eb2->insts.len; ++j) {
                MInst mi = eb2->insts.data[j];
                a64_ext_rewrite_uses(&mi, best);
                PIR_VEC_PUSH(&e_new[i], mi);
            }
        }
    }

    MInstVec prol_insts = {0};
    for (uint32_t c = 0u; c < best->n_def_insts; ++c) {
        PIR_VEC_PUSH(&prol_insts, best->def_insts[c]);
    }
    PIR_VEC_PUSH(&prol_insts, minst_make_1(MI_A64_B, 0u, 0u,
                                           mop_block(best->slow_orig + shift)));

    MBlock zblk;
    memset(&zblk, 0, sizeof(zblk));
    for (uint32_t s = 0u; s < shift; ++s) {
        PIR_VEC_PUSH(&mf->blocks, zblk);
    }
    memmove(&mf->blocks.data[shift + 1u], &mf->blocks.data[1],
            (size_t)(old_n - 1u) * sizeof(MBlock));

    PIR_VEC_FREE(&mf->blocks.data[0].insts);
    mf->blocks.data[0].insts = g_new[0];

    for (uint32_t i = 1u; i < n_guards; ++i) {
        memset(&mf->blocks.data[i], 0, sizeof(MBlock));
        mf->blocks.data[i].id    = i;
        mf->blocks.data[i].label = "sw_guard";
        mf->blocks.data[i].insts = g_new[i];
    }
    for (uint32_t i = 0u; i < n_early; ++i) {
        uint32_t bid = first_early + i;
        memset(&mf->blocks.data[bid], 0, sizeof(MBlock));
        mf->blocks.data[bid].id    = bid;
        mf->blocks.data[bid].label = "sw_early_ret";
        mf->blocks.data[bid].insts = e_new[i];
    }
    memset(&mf->blocks.data[prologue_blk], 0, sizeof(MBlock));
    mf->blocks.data[prologue_blk].id    = prologue_blk;
    mf->blocks.data[prologue_blk].label = "sw_prologue";
    mf->blocks.data[prologue_blk].insts = prol_insts;

    /* Compute original blocks reachable from best->slow_orig (before shifting) so we only
     * clear moved guards that are genuinely dead in the slow-path CFG. */
    uint8_t  *slow_reach = (uint8_t *)calloc((size_t)old_n, sizeof(uint8_t));
    uint32_t *bfs_q      = (uint32_t *)malloc((size_t)old_n * sizeof(uint32_t));
    if (slow_reach && bfs_q) {
        uint32_t qh = 0u, qt = 0u;
        if (best->slow_orig < old_n) {
            slow_reach[best->slow_orig] = 1u;
            bfs_q[qt++] = best->slow_orig;
        }
        while (qh < qt) {
            uint32_t u = bfs_q[qh++];
            const MBlock *ub = &mf->blocks.data[u + shift];
            for (uint32_t j = 0u; j < ub->insts.len; ++j) {
                const MInst *ins = &ub->insts.data[j];
                for (uint32_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_BLOCK) {
                        uint32_t v = ins->ops[k].u.block_id;
                        if (v >= 1u && v < old_n && !slow_reach[v]) {
                            slow_reach[v] = 1u;
                            bfs_q[qt++] = v;
                        }
                    } else if (ins->ops[k].kind == MOP_JTABLE &&
                               ins->ops[k].u.jtable_id < mf->jtables.len) {
                        const MJTable *tbl = &mf->jtables.data[ins->ops[k].u.jtable_id];
                        for (uint32_t ti = 0u; ti < tbl->num_entries; ++ti) {
                            uint32_t v = tbl->targets[ti];
                            if (v >= 1u && v < old_n && !slow_reach[v]) {
                                slow_reach[v] = 1u;
                                bfs_q[qt++] = v;
                            }
                        }
                        if (tbl->default_blk >= 1u && tbl->default_blk < old_n &&
                            !slow_reach[tbl->default_blk]) {
                            slow_reach[tbl->default_blk] = 1u;
                            bfs_q[qt++] = tbl->default_blk;
                        }
                    }
                }
            }
            if (u + 1u < old_n) {
                bool has_uncond = (ub->insts.len > 0u &&
                                   a64_sw_is_uncond_term(ub->insts.data[ub->insts.len - 1u].op));
                if (!has_uncond && !slow_reach[u + 1u]) {
                    slow_reach[u + 1u] = 1u;
                    bfs_q[qt++] = u + 1u;
                }
            }
        }
        for (uint32_t i = 1u; i < n_guards; ++i) {
            uint32_t ob = best->guards[i].orig_blk;
            if (ob < old_n && !slow_reach[ob]) {
                mf->blocks.data[ob + shift].insts.len = 0u;
            }
        }
        for (uint32_t i = 0u; i < n_early; ++i) {
            uint32_t ob = best->earlies[i].orig_blk;
            if (ob >= 1u && ob < old_n && !slow_reach[ob]) {
                mf->blocks.data[ob + shift].insts.len = 0u;
            }
            uint32_t hb = best->earlies[i].hop2_blk;
            if (hb >= 1u && hb < old_n && !slow_reach[hb]) {
                mf->blocks.data[hb + shift].insts.len = 0u;
            }
        }
    }
    free(slow_reach);
    free(bfs_q);

    for (uint32_t b = shift + 1u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        blk->id = b;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id >= 1u) {
                    ins->ops[k].u.block_id += shift;
                }
            }
        }
    }
    for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
        MJTable *tbl = &mf->jtables.data[jt];
        for (uint32_t k = 0u; k < tbl->num_entries; ++k) {
            if (tbl->targets[k] >= 1u) tbl->targets[k] += shift;
        }
        if (tbl->default_blk >= 1u) tbl->default_blk += shift;
    }

    free(pred_cnt);
    free(best);
    *out_prologue_blk    = prologue_blk;
    *out_first_early_blk = first_early;
    return true;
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
        .max_early           = 16u,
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
    if (a64_try_ext_shrink_wrap(mf, out_prologue_blk, out_first_early_blk)) {
        return true;
    }
    return pir_frame_try_shrink_wrap(mf, &spec, out_prologue_blk, out_first_early_blk);
}

/* =========================================================================
 * Partial / Lazy Callee-Saved Register Shrink-Wrapping (ARM64)
 * =========================================================================
 * For functions whose entry block already requires a stack frame (e.g.
 * yyjson `read_number` with address-taken locals), splits callee-saved
 * registers into an eager set (saved in entry prologue) and a lazy set C
 * used only in cold regions R = Reachable(Uses(C)).
 *
 * Because R is forward-closed under all CFG edges:
 *   - No edge ever goes from R back to F = V \ R.
 *   - Every path from entry (0 in F) to a return in F NEVER touches C
 *     (saves C 0 times, restores C 0 times).
 *   - Every path from entry to a return in R crosses the F -> R boundary
 *     EXACTLY ONCE (saves C once on entry to R, restores C once on exit).
 *   - Frame pointer x29, sp, and DWARF .cfi_def_cfa x29, 16 stay unchanged.
 */
typedef struct {
    bool      active;
    uint32_t  orig_nblks;
    MPReg     lazy_gp[16];
    uint32_t  n_lazy_gp;
    int64_t   lazy_gp_off[8];
    uint32_t  n_lazy_gp_pairs;
    MPReg     lazy_fp[16];
    uint32_t  n_lazy_fp;
    int64_t   lazy_fp_off[8];
    uint32_t  n_lazy_fp_pairs;
    uint8_t  *blk_in_r;
    uint8_t  *blk_prepend;
    uint32_t *tramp_for_r;
} A64LazyCsrPlan;

static void a64_lazy_csr_free(A64LazyCsrPlan *p) {
    free(p->blk_in_r);
    free(p->blk_prepend);
    free(p->tramp_for_r);
    memset(p, 0, sizeof(*p));
}

static bool a64_plan_lazy_csr(const MFunc *mf,
                              MPReg *cs_gp, uint32_t *io_n_cs_gp,
                              MPReg *cs_fp, uint32_t *io_n_cs_fp,
                              A64LazyCsrPlan *out) {
    memset(out, 0, sizeof(*out));
    uint32_t nb = mf->blocks.len;
    if (nb < 3u || (*io_n_cs_gp + *io_n_cs_fp) < 2u) return false;

    uint32_t *blk_gp   = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *blk_fp   = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint8_t  *blk_ret  = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *out_deg  = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *pred_in0 = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    if (!blk_gp || !blk_fp || !blk_ret || !out_deg || !pred_in0) {
        free(blk_gp); free(blk_fp); free(blk_ret); free(out_deg); free(pred_in0);
        return false;
    }

    bool ok = true;
    uint32_t total_edges = 0u;
    for (uint32_t b = 0u; b < nb && ok; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        if (b + 1u < nb) {
            if (blk->insts.len == 0u ||
                !a64_sw_is_uncond_term(blk->insts.data[blk->insts.len - 1u].op)) {
                ok = false;
                break;
            }
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (a64_sw_reject_func_inst(ins)) {
                ok = false;
                break;
            }
            if (ins->op == MI_A64_RET || ins->op == MI_A64_TAIL_B || ins->op == MI_A64_TAIL_BR) {
                blk_ret[b] = 1u;
            }
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                const MOperand *op = &ins->ops[k];
                if (op->kind == MOP_PREG) {
                    MPReg p = op->u.preg;
                    if (a64_sw_is_cs_gp(p, NULL)) blk_gp[b] |= (1u << a64_reg_num(p));
                    else if (a64_sw_is_cs_fp(p, NULL)) blk_fp[b] |= (1u << a64_reg_num(p));
                } else if (op->kind == MOP_BLOCK && op->u.block_id < nb) {
                    out_deg[b]++;
                    pred_in0[op->u.block_id]++;
                } else if (op->kind == MOP_JTABLE && op->u.jtable_id < mf->jtables.len) {
                    const MJTable *tbl = &mf->jtables.data[op->u.jtable_id];
                    out_deg[b] += tbl->num_entries + 1u;
                    for (uint32_t ti = 0u; ti < tbl->num_entries; ++ti) {
                        if (tbl->targets[ti] < nb) pred_in0[tbl->targets[ti]]++;
                    }
                    if (tbl->default_blk < nb) pred_in0[tbl->default_blk]++;
                }
            }
        }
        total_edges += out_deg[b];
    }
    if (!ok || pred_in0[0] != 0u) {
        free(blk_gp); free(blk_fp); free(blk_ret); free(out_deg); free(pred_in0);
        return false;
    }
    free(pred_in0);

    uint32_t *e_off = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *e_cur = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *e_dst = total_edges ? (uint32_t *)malloc((size_t)total_edges * sizeof(uint32_t)) : NULL;
    uint32_t *queue = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint8_t  *reach0 = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    if (!e_off || !e_cur || (total_edges && !e_dst) || !queue || !reach0) {
        free(blk_gp); free(blk_fp); free(blk_ret); free(out_deg);
        free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0);
        return false;
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        e_off[b + 1u] = e_off[b] + out_deg[b];
        e_cur[b] = e_off[b];
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                const MOperand *op = &ins->ops[k];
                if (op->kind == MOP_BLOCK && op->u.block_id < nb) {
                    e_dst[e_cur[b]++] = op->u.block_id;
                } else if (op->kind == MOP_JTABLE && op->u.jtable_id < mf->jtables.len) {
                    const MJTable *tbl = &mf->jtables.data[op->u.jtable_id];
                    for (uint32_t ti = 0u; ti < tbl->num_entries; ++ti) {
                        if (tbl->targets[ti] < nb) e_dst[e_cur[b]++] = tbl->targets[ti];
                    }
                    if (tbl->default_blk < nb) e_dst[e_cur[b]++] = tbl->default_blk;
                }
            }
        }
    }
    free(out_deg);

    /* Forward BFS from block 0 to restrict analysis to reachable CFG. */
    uint32_t qh = 0u, qt = 0u;
    reach0[0] = 1u;
    queue[qt++] = 0u;
    while (qh < qt) {
        uint32_t u = queue[qh++];
        for (uint32_t ei = e_off[u]; ei < e_cur[u]; ++ei) {
            uint32_t v = e_dst[ei];
            if (!reach0[v]) {
                reach0[v] = 1u;
                queue[qt++] = v;
            }
        }
    }

    /* Candidate CSRs not touched in block 0 (at most 18 regs: x19..x28, d8..d15). */
    MPReg cand_regs[18];
    uint8_t cand_is_fp[18];
    uint32_t cand_reach_cnt[18];
    uint32_t n_cand = 0u;
    for (uint32_t i = 0u; i < *io_n_cs_gp; ++i) {
        uint32_t r = a64_reg_num(cs_gp[i]);
        if ((blk_gp[0] & (1u << r)) == 0u && n_cand < 18u) {
            cand_regs[n_cand]      = cs_gp[i];
            cand_is_fp[n_cand]     = 0u;
            cand_reach_cnt[n_cand] = 0u;
            n_cand++;
        }
    }
    for (uint32_t i = 0u; i < *io_n_cs_fp; ++i) {
        uint32_t r = a64_reg_num(cs_fp[i]);
        if ((blk_fp[0] & (1u << r)) == 0u && n_cand < 18u) {
            cand_regs[n_cand]      = cs_fp[i];
            cand_is_fp[n_cand]     = 1u;
            cand_reach_cnt[n_cand] = 0u;
            n_cand++;
        }
    }
    if (n_cand < 2u) {
        free(blk_gp); free(blk_fp); free(blk_ret);
        free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0);
        return false;
    }

    /* For each candidate CSR c, compute Reachable(S_use(c)) and record which returns avoid c. */
    uint32_t *ret_avoid_mask = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint8_t  *vis = (uint8_t *)malloc((size_t)nb);
    if (!ret_avoid_mask || !vis) {
        free(ret_avoid_mask); free(vis);
        free(blk_gp); free(blk_fp); free(blk_ret);
        free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0);
        return false;
    }

    for (uint32_t ci = 0u; ci < n_cand; ++ci) {
        uint32_t bit = 1u << a64_reg_num(cand_regs[ci]);
        memset(vis, 0, (size_t)nb);
        qh = 0u; qt = 0u;
        for (uint32_t b = 0u; b < nb; ++b) {
            if (!reach0[b]) continue;
            uint32_t u = cand_is_fp[ci] ? blk_fp[b] : blk_gp[b];
            if ((u & bit) != 0u) {
                vis[b] = 1u;
                queue[qt++] = b;
            }
        }
        while (qh < qt) {
            uint32_t u = queue[qh++];
            for (uint32_t ei = e_off[u]; ei < e_cur[u]; ++ei) {
                uint32_t v = e_dst[ei];
                if (reach0[v] && !vis[v]) {
                    vis[v] = 1u;
                    queue[qt++] = v;
                }
            }
        }
        cand_reach_cnt[ci] = qt;
        if (vis[0]) continue;
        for (uint32_t b = 0u; b < nb; ++b) {
            if (reach0[b] && blk_ret[b] && !vis[b]) {
                ret_avoid_mask[b] |= (1u << ci);
            }
        }
    }

    /* Choose the lazy CSR subset avoided by the best fast-path return block. */
    uint32_t best_mask = 0u;
    uint32_t best_cnt  = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        uint32_t m = ret_avoid_mask[b];
        if (m == 0u) continue;
        uint32_t cnt = 0u;
        for (uint32_t ci = 0u; ci < n_cand; ++ci) {
            if ((m & (1u << ci)) != 0u) cnt++;
        }
        if (cnt > best_cnt) {
            best_cnt  = cnt;
            best_mask = m;
        }
    }
    free(ret_avoid_mask);

    if (best_cnt < 2u) {
        free(vis); free(blk_gp); free(blk_fp); free(blk_ret);
        free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0);
        return false;
    }

    uint32_t lazy_gp_mask = 0u, lazy_fp_mask = 0u;
    uint32_t n_lg = 0u, n_lf = 0u;
    for (uint32_t ci = 0u; ci < n_cand; ++ci) {
        if ((best_mask & (1u << ci)) == 0u) continue;
        if (cand_is_fp[ci]) {
            lazy_fp_mask |= (1u << a64_reg_num(cand_regs[ci]));
            n_lf++;
        } else {
            lazy_gp_mask |= (1u << a64_reg_num(cand_regs[ci]));
            n_lg++;
        }
    }

    /* Avoid odd+odd CSR splits (e.g. 10 -> 7+3): an odd eager set and odd lazy set
     * each emit a single-register stur/ldur, causing the lazy path to pay MORE
     * save/restore instructions (+16B stack) than saving all CSRs eagerly. Promote
     * the widest-reach lazy CSR into the eager set so both halves become even
     * (e.g. 10 -> 8+2), giving zero penalty on the lazy path while keeping fast-path
     * savings. */
    uint32_t n_eg = *io_n_cs_gp - n_lg;
    uint32_t n_ef = *io_n_cs_fp - n_lf;
    if ((n_eg & 1u) != 0u && (n_lg & 1u) != 0u) {
        uint32_t prom_ci = UINT32_MAX;
        uint32_t prom_reach = 0u;
        for (uint32_t ci = 0u; ci < n_cand; ++ci) {
            if ((best_mask & (1u << ci)) == 0u || cand_is_fp[ci]) continue;
            if (prom_ci == UINT32_MAX || cand_reach_cnt[ci] > prom_reach) {
                prom_ci = ci;
                prom_reach = cand_reach_cnt[ci];
            }
        }
        if (prom_ci != UINT32_MAX) {
            lazy_gp_mask &= ~(1u << a64_reg_num(cand_regs[prom_ci]));
            n_lg--;
            n_eg++;
        }
    }
    if ((n_ef & 1u) != 0u && (n_lf & 1u) != 0u) {
        uint32_t prom_ci = UINT32_MAX;
        uint32_t prom_reach = 0u;
        for (uint32_t ci = 0u; ci < n_cand; ++ci) {
            if ((best_mask & (1u << ci)) == 0u || !cand_is_fp[ci]) continue;
            if (prom_ci == UINT32_MAX || cand_reach_cnt[ci] > prom_reach) {
                prom_ci = ci;
                prom_reach = cand_reach_cnt[ci];
            }
        }
        if (prom_ci != UINT32_MAX) {
            lazy_fp_mask &= ~(1u << a64_reg_num(cand_regs[prom_ci]));
            n_lf--;
            n_ef++;
        }
    }

    uint32_t old_gp_pairs    = (*io_n_cs_gp + 1u) / 2u;
    uint32_t old_fp_pairs    = (*io_n_cs_fp + 1u) / 2u;
    uint32_t old_pairs       = old_gp_pairs + old_fp_pairs;
    uint32_t new_eg_pairs    = (n_eg + 1u) / 2u;
    uint32_t new_lg_pairs    = (n_lg + 1u) / 2u;
    uint32_t new_ef_pairs    = (n_ef + 1u) / 2u;
    uint32_t new_lf_pairs    = (n_lf + 1u) / 2u;
    uint32_t new_eager_pairs = new_eg_pairs + new_ef_pairs;
    uint32_t new_lazy_pairs  = new_lg_pairs + new_lf_pairs;
    if (new_lazy_pairs == 0u ||
        new_eager_pairs >= old_pairs ||
        new_eg_pairs + new_lg_pairs > old_gp_pairs ||
        new_ef_pairs + new_lf_pairs > old_fp_pairs ||
        new_eager_pairs + new_lazy_pairs > old_pairs) {
        free(vis); free(blk_gp); free(blk_fp); free(blk_ret);
        free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0);
        return false;
    }

    /* Compute combined R = Reachable(S_use(lazy_gp_mask | lazy_fp_mask)). */
    memset(vis, 0, (size_t)nb);
    qh = 0u; qt = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (!reach0[b]) continue;
        if ((blk_gp[b] & lazy_gp_mask) != 0u || (blk_fp[b] & lazy_fp_mask) != 0u) {
            vis[b] = 1u;
            queue[qt++] = b;
        }
    }
    while (qh < qt) {
        uint32_t u = queue[qh++];
        for (uint32_t ei = e_off[u]; ei < e_cur[u]; ++ei) {
            uint32_t v = e_dst[ei];
            if (reach0[v] && !vis[v]) {
                vis[v] = 1u;
                queue[qt++] = v;
            }
        }
    }

    bool has_fast_ret = false;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (reach0[b] && blk_ret[b] && !vis[b]) { has_fast_ret = true; break; }
    }
    if (vis[0] || !has_fast_ret) {
        free(vis); free(blk_gp); free(blk_fp); free(blk_ret);
        free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0);
        return false;
    }

    /* Count F->R and R->R predecessors for every v in R, and verify no jtable is shared F/R. */
    uint32_t *pred_f = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *pred_r = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint8_t  *jt_side = mf->jtables.len ? (uint8_t *)calloc(mf->jtables.len, sizeof(uint8_t)) : NULL;
    if (!pred_f || !pred_r || (mf->jtables.len && !jt_side)) {
        free(pred_f); free(pred_r); free(jt_side);
        free(vis); free(blk_gp); free(blk_fp); free(blk_ret);
        free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0);
        return false;
    }
    bool jt_conflict = false;
    for (uint32_t u = 0u; u < nb; ++u) {
        if (!reach0[u]) continue;
        for (uint32_t ei = e_off[u]; ei < e_cur[u]; ++ei) {
            uint32_t v = e_dst[ei];
            if (vis[v]) {
                if (vis[u]) pred_r[v]++;
                else        pred_f[v]++;
            }
        }
        if (jt_side) {
            const MBlock *blk = &mf->blocks.data[u];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                for (uint32_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_JTABLE && ins->ops[k].u.jtable_id < mf->jtables.len) {
                        jt_side[ins->ops[k].u.jtable_id] |= vis[u] ? 2u : 1u;
                        if (jt_side[ins->ops[k].u.jtable_id] == 3u) jt_conflict = true;
                    }
                }
            }
        }
    }
    free(jt_side);

    uint32_t save_sites = 0u;
    for (uint32_t v = 0u; v < nb; ++v) {
        if (vis[v] && pred_f[v] > 0u) save_sites++;
    }

    /* Cap lazy save insertion sites (prepends + trampolines) at 2 so multi-way
     * switch dispatches do not duplicate CSR saves across many arms. */
    if (jt_conflict || save_sites == 0u || save_sites > 2u) {
        free(pred_f); free(pred_r);
        free(vis); free(blk_gp); free(blk_fp); free(blk_ret);
        free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0);
        return false;
    }

    MPReg eg[16], lg[16], ef[16], lf[16];
    uint32_t k_eg = 0u, k_lg = 0u, k_ef = 0u, k_lf = 0u;
    for (uint32_t i = 0u; i < *io_n_cs_gp; ++i) {
        if ((lazy_gp_mask & (1u << a64_reg_num(cs_gp[i]))) != 0u) lg[k_lg++] = cs_gp[i];
        else                                                      eg[k_eg++] = cs_gp[i];
    }
    for (uint32_t i = 0u; i < *io_n_cs_fp; ++i) {
        if ((lazy_fp_mask & (1u << a64_reg_num(cs_fp[i]))) != 0u) lf[k_lf++] = cs_fp[i];
        else                                                      ef[k_ef++] = cs_fp[i];
    }

    uint8_t  *blk_prepend = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *tramp_for_r = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!blk_prepend || !tramp_for_r) {
        free(blk_prepend); free(tramp_for_r);
        free(pred_f); free(pred_r);
        free(vis); free(blk_gp); free(blk_fp); free(blk_ret);
        free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0);
        return false;
    }
    uint32_t next_tramp = nb;
    for (uint32_t v = 0u; v < nb; ++v) {
        tramp_for_r[v] = UINT32_MAX;
        if (vis[v] && pred_f[v] > 0u) {
            if (pred_r[v] == 0u) {
                blk_prepend[v] = 1u;
            } else {
                tramp_for_r[v] = next_tramp++;
            }
        }
    }

    /* Commit partition into eager (cs_gp/cs_fp) + lazy (out->lazy_gp/lazy_fp). */
    memcpy(cs_gp, eg, (size_t)k_eg * sizeof(MPReg));
    *io_n_cs_gp = k_eg;
    memcpy(cs_fp, ef, (size_t)k_ef * sizeof(MPReg));
    *io_n_cs_fp = k_ef;

    out->active      = true;
    out->orig_nblks  = nb;
    memcpy(out->lazy_gp, lg, (size_t)k_lg * sizeof(MPReg));
    out->n_lazy_gp   = k_lg;
    memcpy(out->lazy_fp, lf, (size_t)k_lf * sizeof(MPReg));
    out->n_lazy_fp   = k_lf;
    out->blk_in_r    = vis;
    out->blk_prepend = blk_prepend;
    out->tramp_for_r = tramp_for_r;

    free(pred_f); free(pred_r);
    free(blk_gp); free(blk_fp); free(blk_ret);
    free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0);
    return true;
}

/* =========================================================================
 * Cold-Block Full-Frame Shrink-Wrapping (ARM64)
 * =========================================================================
 * For functions whose hot CFG requires no frame, no stack slots, no calls,
 * and no callee-saved registers, while all calls / frame accesses / CSR uses
 * live inside isolated cold sink regions R = Reachable(S_frame_users) that
 * never return to the hot CFG F = V \ R:
 *   - Omit prologue & epilogue completely on all hot paths in F.
 *   - Emit full prologue at the 1..3 F -> R entry sites (prepended to v in R
 *     when pred_r[v] == 0, or in a small trampoline when pred_r[v] > 0).
 *   - Emit matching epilogue before any RET/TAIL inside R.
 */
typedef struct {
    bool      active;
    uint32_t  orig_nblks;
    uint8_t  *blk_in_r;
    uint8_t  *blk_prepend;
    uint32_t *tramp_for_r;
} A64ColdSinkPlan;

static void a64_cold_sink_free(A64ColdSinkPlan *p) {
    free(p->blk_in_r);
    free(p->blk_prepend);
    free(p->tramp_for_r);
    memset(p, 0, sizeof(*p));
}

static bool a64_plan_cold_sink_sw(const MFunc *mf,
                                  uint32_t n_gp_pairs, uint32_t n_fp_pairs,
                                  A64ColdSinkPlan *out) {
    memset(out, 0, sizeof(*out));
    uint32_t nb = mf->blocks.len;
    if (nb < 2u) return false;

    uint8_t  *blk_need    = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint8_t  *blk_hot_ret = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *out_deg     = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *pred_in0    = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    if (!blk_need || !blk_hot_ret || !out_deg || !pred_in0) {
        free(blk_need); free(blk_hot_ret); free(out_deg); free(pred_in0);
        return false;
    }

    bool ok = true;
    uint32_t total_edges = 0u;
    for (uint32_t b = 0u; b < nb && ok; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        if (b + 1u < nb) {
            if (blk->insts.len == 0u ||
                !a64_sw_is_uncond_term(blk->insts.data[blk->insts.len - 1u].op)) {
                ok = false;
                break;
            }
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (a64_sw_reject_func_inst(ins)) {
                ok = false;
                break;
            }
            if ((ins->is_call && ins->op != MI_A64_TAIL_B) ||
                ins->op == MI_A64_BL || ins->op == MI_A64_BLR ||
                ins->op == MI_A64_TLS_ADDR || ins->op == MI_LOAD_INARG ||
                ins->op == MI_STORE_OUTARG || ins->op == MI_FRAME_ADDR ||
                ins->op == MI_LOAD_SLOT || ins->op == MI_STORE_SLOT ||
                ins->op == MI_VA_START || ins->op == MI_A64_MOV_SP ||
                ins->op == MI_CALL_ADJ_DOWN || ins->op == MI_CALL_ADJ_UP ||
                ins->op == MI_A64_TAIL_BR) {
                blk_need[b] = 1u;
            }
            if (ins->op == MI_A64_RET || ins->op == MI_A64_TAIL_B) {
                blk_hot_ret[b] = 1u;
            }
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                const MOperand *op = &ins->ops[k];
                if (op->kind == MOP_PREG) {
                    MPReg p = op->u.preg;
                    if (a64_sw_is_cs_gp(p, NULL) || a64_sw_is_cs_fp(p, NULL) ||
                        p == A64_FP_REG || p == A64_LR_REG) {
                        blk_need[b] = 1u;
                    } else if (p == A64_SP) {
                        if (op->is_def || a64_sw_op_uses_sp_at(ins, k) ||
                            ((ins->op == MI_A64_LDP || ins->op == MI_A64_STP) && k == 2u)) {
                            blk_need[b] = 1u;
                        }
                    }
                } else if (op->kind == MOP_BLOCK && op->u.block_id < nb) {
                    out_deg[b]++;
                    pred_in0[op->u.block_id]++;
                } else if (op->kind == MOP_JTABLE && op->u.jtable_id < mf->jtables.len) {
                    const MJTable *tbl = &mf->jtables.data[op->u.jtable_id];
                    out_deg[b] += tbl->num_entries + 1u;
                    for (uint32_t ti = 0u; ti < tbl->num_entries; ++ti) {
                        if (tbl->targets[ti] < nb) pred_in0[tbl->targets[ti]]++;
                    }
                    if (tbl->default_blk < nb) pred_in0[tbl->default_blk]++;
                }
            }
        }
        total_edges += out_deg[b];
    }
    if (!ok || pred_in0[0] != 0u || blk_need[0] != 0u) {
        free(blk_need); free(blk_hot_ret); free(out_deg); free(pred_in0);
        return false;
    }
    free(pred_in0);

    uint32_t *e_off  = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    uint32_t *e_cur  = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *e_dst  = total_edges ? (uint32_t *)malloc((size_t)total_edges * sizeof(uint32_t)) : NULL;
    uint32_t *queue  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint8_t  *reach0 = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint8_t  *vis    = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    if (!e_off || !e_cur || (total_edges && !e_dst) || !queue || !reach0 || !vis) {
        free(blk_need); free(blk_hot_ret); free(out_deg);
        free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0); free(vis);
        return false;
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        e_off[b + 1u] = e_off[b] + out_deg[b];
        e_cur[b] = e_off[b];
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                const MOperand *op = &ins->ops[k];
                if (op->kind == MOP_BLOCK && op->u.block_id < nb) {
                    e_dst[e_cur[b]++] = op->u.block_id;
                } else if (op->kind == MOP_JTABLE && op->u.jtable_id < mf->jtables.len) {
                    const MJTable *tbl = &mf->jtables.data[op->u.jtable_id];
                    for (uint32_t ti = 0u; ti < tbl->num_entries; ++ti) {
                        if (tbl->targets[ti] < nb) e_dst[e_cur[b]++] = tbl->targets[ti];
                    }
                    if (tbl->default_blk < nb) e_dst[e_cur[b]++] = tbl->default_blk;
                }
            }
        }
    }
    free(out_deg);

    /* Forward BFS from block 0 to restrict to reachable blocks. */
    uint32_t qh = 0u, qt = 0u;
    reach0[0] = 1u;
    queue[qt++] = 0u;
    while (qh < qt) {
        uint32_t u = queue[qh++];
        for (uint32_t ei = e_off[u]; ei < e_cur[u]; ++ei) {
            uint32_t v = e_dst[ei];
            if (!reach0[v]) {
                reach0[v] = 1u;
                queue[qt++] = v;
            }
        }
    }

    /* Forward-closed cold region R = Reachable(S_frame_users). */
    qh = 0u; qt = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (reach0[b] && blk_need[b]) {
            vis[b] = 1u;
            queue[qt++] = b;
        }
    }
    bool has_cold = (qt > 0u);
    while (qh < qt) {
        uint32_t u = queue[qh++];
        for (uint32_t ei = e_off[u]; ei < e_cur[u]; ++ei) {
            uint32_t v = e_dst[ei];
            if (reach0[v] && !vis[v]) {
                vis[v] = 1u;
                queue[qt++] = v;
            }
        }
    }

    bool has_hot_ret = false;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (reach0[b] && blk_hot_ret[b] && !vis[b]) {
            has_hot_ret = true;
            break;
        }
    }
    if (!has_cold || vis[0] || !has_hot_ret) {
        free(blk_need); free(blk_hot_ret);
        free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0); free(vis);
        return false;
    }

    uint32_t *pred_f  = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint32_t *pred_r  = (uint32_t *)calloc((size_t)nb, sizeof(uint32_t));
    uint8_t  *jt_side = mf->jtables.len ? (uint8_t *)calloc(mf->jtables.len, sizeof(uint8_t)) : NULL;
    if (!pred_f || !pred_r || (mf->jtables.len && !jt_side)) {
        free(pred_f); free(pred_r); free(jt_side);
        free(blk_need); free(blk_hot_ret);
        free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0); free(vis);
        return false;
    }
    bool jt_conflict = false;
    for (uint32_t u = 0u; u < nb; ++u) {
        if (!reach0[u]) continue;
        for (uint32_t ei = e_off[u]; ei < e_cur[u]; ++ei) {
            uint32_t v = e_dst[ei];
            if (vis[v]) {
                if (vis[u]) pred_r[v]++;
                else        pred_f[v]++;
            }
        }
        if (jt_side) {
            const MBlock *blk = &mf->blocks.data[u];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                for (uint32_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_JTABLE && ins->ops[k].u.jtable_id < mf->jtables.len) {
                        jt_side[ins->ops[k].u.jtable_id] |= vis[u] ? 2u : 1u;
                        if (jt_side[ins->ops[k].u.jtable_id] == 3u) jt_conflict = true;
                    }
                }
            }
        }
    }
    free(jt_side);

    uint32_t save_sites = 0u;
    for (uint32_t v = 0u; v < nb; ++v) {
        if (vis[v] && pred_f[v] > 0u) save_sites++;
    }
    if (jt_conflict || save_sites == 0u || save_sites > 3u ||
        (save_sites > 1u && (n_gp_pairs + n_fp_pairs) > 2u)) {
        free(pred_f); free(pred_r);
        free(blk_need); free(blk_hot_ret);
        free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0); free(vis);
        return false;
    }

    uint8_t  *blk_prepend = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *tramp_for_r = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!blk_prepend || !tramp_for_r) {
        free(blk_prepend); free(tramp_for_r);
        free(pred_f); free(pred_r);
        free(blk_need); free(blk_hot_ret);
        free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0); free(vis);
        return false;
    }
    uint32_t next_tramp = nb;
    for (uint32_t v = 0u; v < nb; ++v) {
        tramp_for_r[v] = UINT32_MAX;
        if (vis[v] && pred_f[v] > 0u) {
            if (pred_r[v] == 0u) {
                blk_prepend[v] = 1u;
            } else {
                tramp_for_r[v] = next_tramp++;
            }
        }
    }

    out->active      = true;
    out->orig_nblks  = nb;
    out->blk_in_r    = vis;
    out->blk_prepend = blk_prepend;
    out->tramp_for_r = tramp_for_r;

    free(pred_f); free(pred_r);
    free(blk_need); free(blk_hot_ret);
    free(e_off); free(e_cur); free(e_dst); free(queue); free(reach0);
    return true;
}

static bool a64_td_forbid_disp(const MInst *ins) {
    return ins->op == MI_A64_BL || ins->op == MI_A64_BLR ||
           ins->op == MI_A64_RET || ins->op == MI_A64_TAIL_B ||
           ins->op == MI_A64_TAIL_BR || ins->op == MI_A64_UDF ||
           ins->op == MI_A64_TLS_ADDR;
}

static bool a64_td_forbid_guard(const MInst *ins) {
    return a64_td_forbid_disp(ins) || ins->op == MI_A64_FCMP;
}

static bool a64_td_is_cond_br(const MInst *ins, uint32_t *tgt_op_idx) {
    if ((ins->op == MI_A64_CBZ || ins->op == MI_A64_CBNZ || ins->op == MI_A64_BCOND) &&
        ins->op_count == 2u && ins->ops[1].kind == MOP_BLOCK) {
        if (tgt_op_idx) *tgt_op_idx = 1u;
        return true;
    }
    if ((ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ) &&
        ins->op_count == 3u && ins->ops[2].kind == MOP_BLOCK) {
        if (tgt_op_idx) *tgt_op_idx = 2u;
        return true;
    }
    return false;
}

static void a64_td_invert_cond_br(MInst *ins) {
    if (ins->op == MI_A64_CBZ)        ins->op = MI_A64_CBNZ;
    else if (ins->op == MI_A64_CBNZ)  ins->op = MI_A64_CBZ;
    else if (ins->op == MI_A64_TBZ)   ins->op = MI_A64_TBNZ;
    else if (ins->op == MI_A64_TBNZ)  ins->op = MI_A64_TBZ;
    else if (ins->op == MI_A64_BCOND) ins->ops[0] = mop_cond(pir_asm_invert_cond(ins->ops[0].u.cond));
}

typedef struct {
    int64_t lo;
    int64_t hi;
} A64PrivRange;

typedef struct {
    A64PrivRange *ranges;
    uint32_t      len;
    bool          sp_based;     /* true: ranges are SP-relative; false: FP-relative */
    bool          has_fp_frame; /* true: x29 == SP + frame_size when sp_based */
    int64_t       frame_size;
} A64PrivSlots;

static int a64_priv_range_cmp(const void *a, const void *b) {
    const A64PrivRange *ra = (const A64PrivRange *)a;
    const A64PrivRange *rb = (const A64PrivRange *)b;
    if (ra->lo < rb->lo) return -1;
    if (ra->lo > rb->lo) return 1;
    if (ra->hi < rb->hi) return -1;
    if (ra->hi > rb->hi) return 1;
    return 0;
}

/* True if [off, off + w) off SP/x29 lies strictly within non-escaped, direct-slot-only
 * local/spill stack slots (never touched by MI_FRAME_ADDR). Such slots cannot be aliased
 * by arbitrary non-FP/SP pointer registers. */
static bool a64_is_private_slot(const A64PrivSlots *priv,
                                MPReg base, int64_t off, int64_t w) {
    if (!priv || priv->len == 0u || w <= 0) return false;
    int64_t qlo = 0;
    if (priv->sp_based) {
        if (base == A64_SP) {
            qlo = off;
        } else if (priv->has_fp_frame && base == A64_FP_REG) {
            qlo = off + priv->frame_size;
        } else {
            return false;
        }
    } else {
        if (priv->has_fp_frame && base == A64_FP_REG) {
            qlo = off;
        } else {
            return false;
        }
    }
    int64_t qhi = qlo + w;
    uint32_t lo = 0u, hi = priv->len;
    while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1u);
        if (priv->ranges[mid].hi <= qlo) {
            lo = mid + 1u;
        } else {
            hi = mid;
        }
    }
    return lo < priv->len && priv->ranges[lo].lo <= qlo && qhi <= priv->ranges[lo].hi;
}

static bool a64_mem_disjoint(const A64PrivSlots *priv,
                             bool fixed_sp_frame,
                             MPReg b1, int64_t o1, int64_t w1,
                             MPReg b2, int64_t o2, int64_t w2) {
    if (b1 == b2) {
        return (o1 + w1 <= o2 || o2 + w2 <= o1);
    }
    if (fixed_sp_frame && priv && priv->has_fp_frame &&
        ((b1 == A64_FP_REG && b2 == A64_SP) || (b1 == A64_SP && b2 == A64_FP_REG))) {
        int64_t fo1 = (b1 == A64_SP) ? (o1 - priv->frame_size) : o1;
        int64_t fo2 = (b2 == A64_SP) ? (o2 - priv->frame_size) : o2;
        return (fo1 + w1 <= fo2 || fo2 + w2 <= fo1);
    }
    if (a64_is_private_slot(priv, b1, o1, w1) &&
        b2 != A64_FP_REG && b2 != A64_SP) {
        return true;
    }
    if (a64_is_private_slot(priv, b2, o2, w2) &&
        b1 != A64_FP_REG && b1 != A64_SP) {
        return true;
    }
    return false;
}

static bool a64_post_ra_is_pure(const MInst *ins) {
    if (ins->is_call || ins->is_volatile) return false;
    if (ins->op_count == 0u || ins->ops[0].kind != MOP_PREG || !ins->ops[0].is_def) {
        return false;
    }
    MPReg d = ins->ops[0].u.preg;
    if (d == A64_FP_REG || d == A64_LR_REG || d == A64_SP || d == A64_GP(18u)) {
        return false;
    }
    for (uint8_t oi = 1u; oi < ins->op_count; ++oi) {
        if (ins->ops[oi].is_def) return false;
    }
    switch ((unsigned)ins->op) {
        case MI_A64_MOVZ:
        case MI_A64_MOVN:
        case MI_A64_MOVK:
        case MI_A64_MOV_RR:
        case MI_A64_ADD_RR:
        case MI_A64_SUB_RR:
        case MI_A64_ADC:
        case MI_A64_SBC:
        case MI_A64_EXTR:
        case MI_A64_MUL:
        case MI_A64_SDIV:
        case MI_A64_UDIV:
        case MI_A64_AND_RR:
        case MI_A64_ORR_RR:
        case MI_A64_EOR_RR:
        case MI_A64_LSL_RR:
        case MI_A64_LSR_RR:
        case MI_A64_ASR_RR:
        case MI_A64_ROR_RR:
        case MI_A64_ADD_RI:
        case MI_A64_SUB_RI:
        case MI_A64_LSL_RI:
        case MI_A64_LSR_RI:
        case MI_A64_ASR_RI:
        case MI_A64_ROR_RI:
        case MI_A64_AND_RI:
        case MI_A64_ORR_RI:
        case MI_A64_EOR_RI:
        case MI_A64_MADD:
        case MI_A64_MSUB:
        case MI_A64_SMULL:
        case MI_A64_UMULL:
        case MI_A64_SMULH:
        case MI_A64_UMULH:
        case MI_A64_CLZ:
        case MI_A64_RBIT:
        case MI_A64_REV:
        case MI_A64_REV16:
        case MI_A64_SXTB:
        case MI_A64_SXTH:
        case MI_A64_SXTW:
        case MI_A64_UXTB:
        case MI_A64_UXTH:
        case MI_A64_CSET:
        case MI_A64_CSEL:
        case MI_A64_CSINC:
        case MI_A64_CNEG:
        case MI_A64_UBFX:
        case MI_A64_FMOV_RR:
        case MI_A64_FMOV_IMM:
        case MI_A64_FMOV_G2F:
        case MI_A64_FMOV_F2G:
        case MI_A64_FADD:
        case MI_A64_FSUB:
        case MI_A64_FMUL:
        case MI_A64_FDIV:
        case MI_A64_FMADD:
        case MI_A64_FMINNM:
        case MI_A64_FMAXNM:
        case MI_A64_FNEG:
        case MI_A64_FABS:
        case MI_A64_FSQRT:
        case MI_A64_FRINTM:
        case MI_A64_FRINTP:
        case MI_A64_FRINTZ:
        case MI_A64_FRINTA:
        case MI_A64_FCSEL:
        case MI_A64_FCVT:
        case MI_A64_SCVTF:
        case MI_A64_UCVTF:
        case MI_A64_FCVTZS:
        case MI_A64_FCVTZU:
        case MI_A64_VADD:
        case MI_A64_VSUB:
        case MI_A64_VMUL:
        case MI_A64_VAND:
        case MI_A64_VORR:
        case MI_A64_VEOR:
        case MI_A64_VBIT:
        case MI_A64_VFADD:
        case MI_A64_VFSUB:
        case MI_A64_VFMUL:
        case MI_A64_VFMLA:
        case MI_A64_VFDIV:
        case MI_A64_VCMEQ:
        case MI_A64_VCMGT:
        case MI_A64_VCMGE:
        case MI_A64_VCMHI:
        case MI_A64_VCMHS:
        case MI_A64_VFCMEQ:
        case MI_A64_VFCMGT:
        case MI_A64_VFCMGE:
        case MI_A64_VSHL_S:
        case MI_A64_VSHL_U:
        case MI_A64_VSHL_IMM:
        case MI_A64_VSHR_U_IMM:
        case MI_A64_VSHR_S_IMM:
        case MI_A64_VMVN:
        case MI_A64_VFNEG:
        case MI_A64_VFABS:
        case MI_A64_VNEG:
        case MI_A64_VABS:
        case MI_A64_VUABDL:
        case MI_A64_VUABAL:
        case MI_A64_VSCVTF:
        case MI_A64_VUCVTF:
        case MI_A64_VFCVTZS:
        case MI_A64_VFCVTZU:
        case MI_A64_VDUP_GP:
        case MI_A64_VDUP_LANE:
        case MI_A64_VUMOV:
        case MI_A64_VFMOV_LANE:
        case MI_A64_VINS_GP:
        case MI_A64_VINS_LANE:
        case MI_A64_VCNT:
        case MI_A64_VADDV:
        case MI_VEC_CVT:
        case MI_VEC_SHUFFLE:
            return true;
        case MI_A64_SYM_ADDR:
            return ins->op_count >= 2u && ins->ops[1].kind == MOP_SYM &&
                   !ins->ops[1].u.sym.use_got &&
                   (!ins->ops[1].u.sym.name ||
                    strncmp(ins->ops[1].u.sym.name, "__pir_lsda_", 11) != 0);
        default:
            return false;
    }
}

/* Note: MI_A64_CCMP both reads AND writes NZCV flags, so it MUST NOT appear here. */
static bool a64_post_ra_preserves_flags(const MInst *ins) {
    if (ins->is_call || ins->is_volatile) return false;
    switch ((unsigned)ins->op) {
        case MI_A64_MOVZ: case MI_A64_MOVN: case MI_A64_MOVK: case MI_A64_MOV_RR:
        case MI_A64_ADD_RR: case MI_A64_ADD_RI: case MI_A64_SUB_RR: case MI_A64_SUB_RI:
        case MI_A64_ADC: case MI_A64_SBC: case MI_A64_EXTR: case MI_A64_UBFX:
        case MI_A64_MUL: case MI_A64_MADD: case MI_A64_MSUB:
        case MI_A64_SMULL: case MI_A64_UMULL: case MI_A64_SMULH: case MI_A64_UMULH:
        case MI_A64_AND_RR: case MI_A64_ORR_RR: case MI_A64_EOR_RR:
        case MI_A64_AND_RI: case MI_A64_ORR_RI: case MI_A64_EOR_RI:
        case MI_A64_LSL_RR: case MI_A64_LSR_RR: case MI_A64_ASR_RR: case MI_A64_ROR_RR:
        case MI_A64_LSL_RI: case MI_A64_LSR_RI: case MI_A64_ASR_RI: case MI_A64_ROR_RI:
        case MI_A64_CLZ: case MI_A64_RBIT: case MI_A64_REV: case MI_A64_REV16:
        case MI_A64_SXTB: case MI_A64_SXTH: case MI_A64_SXTW:
        case MI_A64_UXTB: case MI_A64_UXTH:
        case MI_A64_CSET: case MI_A64_CSEL: case MI_A64_CSINC: case MI_A64_CNEG:
        case MI_A64_LDR: case MI_A64_STR: case MI_A64_LDR_REG: case MI_A64_STR_REG:
        case MI_A64_LDP: case MI_A64_STP:
        case MI_A64_SYM_ADDR:
        case MI_A64_FMOV_RR: case MI_A64_FMOV_IMM: case MI_A64_FMOV_G2F: case MI_A64_FMOV_F2G:
        case MI_A64_FADD: case MI_A64_FSUB: case MI_A64_FMUL: case MI_A64_FDIV:
        case MI_A64_FMADD: case MI_A64_FMINNM: case MI_A64_FMAXNM:
        case MI_A64_FNEG: case MI_A64_FABS: case MI_A64_FSQRT:
        case MI_A64_FRINTM: case MI_A64_FRINTP: case MI_A64_FRINTZ: case MI_A64_FRINTA:
        case MI_A64_FCSEL: case MI_A64_FCVT:
        case MI_A64_SCVTF: case MI_A64_UCVTF: case MI_A64_FCVTZS: case MI_A64_FCVTZU:
            return true;
        default:
            return false;
    }
}

/* True iff operand `oi` of `ins` only inspects the low <= 32 bits of its GP register,
 * making it 100% sound to forward a 32-bit `mov wD, wS` (which zero-extends xD) into it. */
static bool a64_op_reads_only_low32(const MInst *ins, uint8_t oi) {
    switch ((unsigned)ins->op) {
        case MI_A64_MOV_RR:
        case MI_A64_ADD_RI: case MI_A64_ADDS_RI:
        case MI_A64_SUB_RI: case MI_A64_SUBS_RI:
        case MI_A64_ADDS_RR: case MI_A64_SUBS_RR:
        case MI_A64_ADCS: case MI_A64_SBCS:
        case MI_A64_ADC: case MI_A64_SBC:
        case MI_A64_EXTR: case MI_A64_UBFX:
        case MI_A64_MUL: case MI_A64_MADD: case MI_A64_MSUB:
        case MI_A64_SDIV: case MI_A64_UDIV:
        case MI_A64_AND_RR: case MI_A64_ORR_RR: case MI_A64_EOR_RR:
        case MI_A64_AND_RI: case MI_A64_ORR_RI: case MI_A64_EOR_RI:
        case MI_A64_LSL_RR: case MI_A64_LSR_RR: case MI_A64_ASR_RR: case MI_A64_ROR_RR:
        case MI_A64_LSL_RI: case MI_A64_LSR_RI: case MI_A64_ASR_RI: case MI_A64_ROR_RI:
        case MI_A64_CLZ: case MI_A64_RBIT: case MI_A64_REV: case MI_A64_REV16:
        case MI_A64_CMP_RR: case MI_A64_CMP_RI: case MI_A64_CCMP:
        case MI_A64_CSEL: case MI_A64_CSINC: case MI_A64_CNEG:
        case MI_A64_CBZ: case MI_A64_CBNZ:
        case MI_A64_FMOV_G2F:
            return ins->width <= 4u;
        case MI_A64_ADD_RR: case MI_A64_SUB_RR:
            if (ins->width <= 4u) return true;
            return oi == 2u && ((ins->aux_lane2 >= 1u && ins->aux_lane2 <= 3u) || ins->aux_lane2 == 7u);
        case MI_A64_SXTB: case MI_A64_SXTH: case MI_A64_SXTW:
        case MI_A64_UXTB: case MI_A64_UXTH:
            return oi == 1u;
        case MI_A64_SMULL: case MI_A64_UMULL:
            return oi == 1u || oi == 2u;
        case MI_A64_CMP_SXTW:
            return oi == 1u;
        case MI_A64_SCVTF: case MI_A64_UCVTF:
            return oi == 1u && ins->aux_width <= 4u;
        case MI_A64_STR:
            return oi == 0u && ins->width <= 4u;
        case MI_A64_STR_REG:
            if (oi == 0u) return ins->width <= 4u;
            return oi == 2u && (ins->aux_lane2 == 1u || ins->aux_lane2 == 2u);
        case MI_A64_LDR_REG:
            return oi == 2u && (ins->aux_lane2 == 1u || ins->aux_lane2 == 2u);
        case MI_A64_STP:
            return (oi == 0u || oi == 1u) && ins->width <= 4u;
        case MI_A64_TBZ: case MI_A64_TBNZ:
            return oi == 0u && ins->op_count >= 2u &&
                   ins->ops[1].kind == MOP_IMM &&
                   ins->ops[1].u.imm >= 0 && ins->ops[1].u.imm < 32;
        default:
            return false;
    }
}

static bool a64_bl_is_chkstk(const MInst *ins) {
    if (ins->op != MI_A64_BL || ins->op_count < 1u || ins->ops[0].kind != MOP_SYM ||
        !ins->ops[0].u.sym.name) {
        return false;
    }
    const char *nm = ins->ops[0].u.sym.name;
    return strcmp(nm, "__chkstk") == 0 || strcmp(nm, "__chkstk_darwin") == 0;
}

static bool a64_reg_dead_after(const MInst *insts, uint32_t len, uint32_t after_idx,
                               MPReg reg, uint64_t ret_dead_mask, uint64_t call_dead_mask,
                               uint64_t scratch_mask,
                               uint32_t shared_epi_eager_blk, uint32_t shared_epi_lazy_blk) {
    if (reg >= 64u) return false;
    uint64_t rbit = UINT64_C(1) << reg;
    for (uint32_t k = after_idx + 1u; k < len; ++k) {
        const MInst *nk = &insts[k];
        if (nk->op == MI_NOP) continue;
        if (nk->op == MI_A64_MOV_SP && nk->aux_id == 1u) {
            if (nk->op_count >= 1u && nk->ops[0].kind == MOP_PREG &&
                nk->ops[0].is_use && nk->ops[0].u.preg == reg) {
                return false;
            }
            continue;
        }
        if (nk->op == MI_A64_RET) {
            for (uint8_t oi = 0u; oi < nk->op_count; ++oi) {
                if (nk->ops[oi].kind == MOP_PREG && nk->ops[oi].is_use &&
                    nk->ops[oi].u.preg == reg) {
                    return false;
                }
            }
            return (ret_dead_mask & rbit) != 0u;
        }
        if (nk->op == MI_A64_B && nk->op_count == 1u && nk->ops[0].kind == MOP_BLOCK) {
            uint32_t tgt = nk->ops[0].u.block_id;
            if (tgt == shared_epi_eager_blk || tgt == shared_epi_lazy_blk) {
                return (ret_dead_mask & rbit) != 0u;
            }
            return (scratch_mask & rbit) != 0u;
        }
        if (nk->is_call || nk->is_volatile ||
            nk->op == MI_A64_B || nk->op == MI_A64_BCOND ||
            nk->op == MI_A64_CBZ || nk->op == MI_A64_CBNZ ||
            nk->op == MI_A64_TBZ || nk->op == MI_A64_TBNZ ||
            nk->op == MI_A64_BL || nk->op == MI_A64_BLR ||
            nk->op == MI_A64_TAIL_B || nk->op == MI_A64_TAIL_BR ||
            nk->op == MI_A64_SWITCH_TBL || nk->op == MI_A64_ATOMIC_RMW ||
            nk->op == MI_A64_ATOMIC_CAS || nk->op == MI_A64_MOV_SP ||
            nk->op == MI_A64_TLS_ADDR || nk->op == MI_A64_UDF) {
            for (uint8_t oi = 0u; oi < nk->op_count; ++oi) {
                if (nk->ops[oi].kind == MOP_PREG && nk->ops[oi].is_use &&
                    nk->ops[oi].u.preg == reg) {
                    return false;
                }
            }
            if (nk->is_volatile) return false;
            if ((nk->op == MI_A64_BL && !a64_bl_is_chkstk(nk)) ||
                nk->op == MI_A64_BLR || nk->op == MI_A64_TAIL_B || nk->op == MI_A64_TAIL_BR) {
                return (call_dead_mask & rbit) != 0u;
            }
            if (nk->op == MI_A64_BCOND || nk->op == MI_A64_CBZ || nk->op == MI_A64_CBNZ ||
                nk->op == MI_A64_TBZ || nk->op == MI_A64_TBNZ || nk->op == MI_A64_SWITCH_TBL) {
                return (scratch_mask & rbit) != 0u;
            }
            return false;
        }
        bool reads = false, writes = false;
        for (uint8_t oi = 0u; oi < nk->op_count; ++oi) {
            if (nk->ops[oi].kind == MOP_PREG && nk->ops[oi].u.preg == reg) {
                if (nk->ops[oi].is_use) reads = true;
                if (nk->ops[oi].is_def) writes = true;
            }
        }
        if (reads) return false;
        if (writes) return true;
    }
    return (scratch_mask & rbit) != 0u;
}

static bool a64_inst_exact_eq(const MInst *a, const MInst *b, bool check_loc) {
    if (a->op != b->op || a->width != b->width || a->aux_width != b->aux_width ||
        a->aux_lane2 != b->aux_lane2 || a->arr != b->arr || a->addr_mode != b->addr_mode ||
        a->is_signed != b->is_signed || a->is_call != b->is_call ||
        a->is_volatile != b->is_volatile || a->aux_id != b->aux_id ||
        a->aux_id2 != b->aux_id2 || a->op_count != b->op_count) {
        return false;
    }
    if (check_loc && a->loc_idx != b->loc_idx) return false;
    for (uint8_t i = 0u; i < a->op_count; ++i) {
        const MOperand *oa = &a->ops[i];
        const MOperand *ob = &b->ops[i];
        if (oa->kind != ob->kind || oa->is_def != ob->is_def ||
            oa->is_use != ob->is_use || oa->is_early_clobber != ob->is_early_clobber) {
            return false;
        }
        switch (oa->kind) {
            case MOP_NONE:
                break;
            case MOP_VREG:
                if (oa->u.vreg != ob->u.vreg) return false;
                break;
            case MOP_PREG:
                if (oa->u.preg != ob->u.preg) return false;
                break;
            case MOP_IMM:
                if (oa->u.imm != ob->u.imm) return false;
                break;
            case MOP_BLOCK:
                if (oa->u.block_id != ob->u.block_id) return false;
                break;
            case MOP_SLOT:
                if (oa->u.slot_id != ob->u.slot_id) return false;
                break;
            case MOP_JTABLE:
                if (oa->u.jtable_id != ob->u.jtable_id) return false;
                break;
            case MOP_COND:
                if (oa->u.cond != ob->u.cond) return false;
                break;
            case MOP_SYM:
                if (oa->u.sym.offset != ob->u.sym.offset ||
                    oa->u.sym.is_func != ob->u.sym.is_func ||
                    oa->u.sym.is_tls != ob->u.sym.is_tls ||
                    oa->u.sym.use_got != ob->u.sym.use_got) {
                    return false;
                }
                if (oa->u.sym.name != ob->u.sym.name) {
                    if (!oa->u.sym.name || !ob->u.sym.name ||
                        strcmp(oa->u.sym.name, ob->u.sym.name) != 0) {
                        return false;
                    }
                }
                break;
        }
    }
    return true;
}

static uint32_t a64_tramp_hash_block(const MBlock *blk, uint32_t region, bool check_loc) {
    uint32_t h = 2166136261u ^ region;
    h = (h ^ blk->insts.len) * 16777619u;
    for (uint32_t j = 0u; j < blk->insts.len; ++j) {
        const MInst *ins = &blk->insts.data[j];
        h = (h ^ (uint32_t)ins->op) * 16777619u;
        h = (h ^ ((uint32_t)ins->width | ((uint32_t)ins->aux_width << 8u) |
                  ((uint32_t)ins->op_count << 16u))) * 16777619u;
        h = (h ^ ins->aux_id) * 16777619u;
        if (check_loc) h = (h ^ ins->loc_idx) * 16777619u;
        for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
            const MOperand *op = &ins->ops[oi];
            h = (h ^ (uint32_t)op->kind) * 16777619u;
            switch (op->kind) {
                case MOP_NONE:   break;
                case MOP_VREG:   h = (h ^ op->u.vreg) * 16777619u; break;
                case MOP_PREG:   h = (h ^ (uint32_t)op->u.preg) * 16777619u; break;
                case MOP_IMM:    h = (h ^ (uint32_t)op->u.imm ^ (uint32_t)((uint64_t)op->u.imm >> 32u)) * 16777619u; break;
                case MOP_BLOCK:  h = (h ^ op->u.block_id) * 16777619u; break;
                case MOP_SLOT:   h = (h ^ op->u.slot_id) * 16777619u; break;
                case MOP_JTABLE: h = (h ^ op->u.jtable_id) * 16777619u; break;
                case MOP_COND:   h = (h ^ (uint32_t)op->u.cond) * 16777619u; break;
                case MOP_SYM:
                    h = (h ^ (uint32_t)op->u.sym.offset) * 16777619u;
                    if (op->u.sym.name) {
                        for (const char *s = op->u.sym.name; *s; ++s) {
                            h = (h ^ (uint8_t)*s) * 16777619u;
                        }
                    }
                    break;
            }
        }
    }
    return h;
}

static bool a64_tramp_blk_eligible(const MBlock *blk, uint32_t bid) {
    uint32_t n = blk->insts.len;
    if (n == 0u || n > 3u) return false;
    const MInst *last = &blk->insts.data[n - 1u];
    if (last->is_volatile) return false;
    if (last->op == MI_A64_B) {
        if (n == 1u) return false; /* 1-insn `b target` is already folded by blk_redir */
        if (last->op_count != 1u || last->ops[0].kind != MOP_BLOCK ||
            last->ops[0].u.block_id == bid) {
            return false;
        }
    } else if (last->op != MI_A64_RET && last->op != MI_A64_TAIL_B) {
        return false;
    }
    for (uint32_t j = 0u; j + 1u < n; ++j) {
        const MInst *ins = &blk->insts.data[j];
        if (ins->is_call || ins->is_volatile ||
            ins->op == MI_A64_B || ins->op == MI_A64_BCOND ||
            ins->op == MI_A64_CBZ || ins->op == MI_A64_CBNZ ||
            ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ ||
            ins->op == MI_A64_BL || ins->op == MI_A64_BLR ||
            ins->op == MI_A64_SWITCH_TBL || ins->op == MI_A64_RET ||
            ins->op == MI_A64_TAIL_B || ins->op == MI_A64_TAIL_BR ||
            ins->op == MI_A64_MOV_SP || ins->op == MI_A64_UDF) {
            return false;
        }
    }
    return true;
}

/* Tail-merge duplicate small trampoline/return blocks (<= 3 insts ending in B/RET/TAIL_B). */
static void a64_tail_merge_trampolines(MFunc *mf, uint32_t prologue_blk, bool has_dbg) {
    uint32_t nb = mf->blocks.len;
    if (nb < 3u) return;

    uint8_t  *can_ft = (uint8_t *)calloc((size_t)nb, sizeof(uint8_t));
    uint32_t *remap  = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    if (!can_ft || !remap) {
        free(can_ft); free(remap);
        return;
    }
    for (uint32_t b = 0u; b < nb; ++b) remap[b] = b;
    can_ft[0] = 1u;
    for (uint32_t b = 1u; b < nb; ++b) {
        int64_t pb = (int64_t)b - 1;
        while (pb >= 0 && mf->blocks.data[pb].insts.len == 0u) pb--;
        if (pb >= 0) {
            const MBlock *prev = &mf->blocks.data[pb];
            MOpcode lop = prev->insts.data[prev->insts.len - 1u].op;
            if (!a64_sw_is_uncond_term(lop)) can_ft[b] = 1u;
        }
    }

    uint32_t cap = 16u;
    while (cap < nb * 2u) cap <<= 1u;
    uint32_t *ht = (uint32_t *)malloc((size_t)cap * sizeof(uint32_t));
    if (!ht) {
        free(can_ft); free(remap);
        return;
    }
    for (uint32_t i = 0u; i < cap; ++i) ht[i] = UINT32_MAX;

    uint32_t mask = cap - 1u;
    uint32_t merged = 0u;
    for (uint32_t b = 1u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        if (!a64_tramp_blk_eligible(blk, b)) continue;
        uint32_t region = (b < prologue_blk) ? 0u : 1u;
        uint32_t slot = a64_tramp_hash_block(blk, region, has_dbg) & mask;
        uint32_t canon = UINT32_MAX;
        for (;;) {
            uint32_t cur = ht[slot];
            if (cur == UINT32_MAX) {
                ht[slot] = b;
                break;
            }
            uint32_t creg = (cur < prologue_blk) ? 0u : 1u;
            const MBlock *cblk = &mf->blocks.data[cur];
            if (creg == region && cblk->insts.len == blk->insts.len) {
                bool eq = true;
                for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                    if (!a64_inst_exact_eq(&cblk->insts.data[j], &blk->insts.data[j], has_dbg)) {
                        eq = false;
                        break;
                    }
                }
                if (eq) {
                    canon = cur;
                    break;
                }
            }
            slot = (slot + 1u) & mask;
        }
        if (canon != UINT32_MAX && !can_ft[b]) {
            remap[b] = canon;
            merged++;
        }
    }
    free(ht);
    free(can_ft);

    if (merged == 0u) {
        free(remap);
        return;
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        if (remap[b] != b) {
            /* Replace duplicate block with a single jump to canonical block;
             * pir_asm_build_blk_redir elides it completely when unreachable by fallthrough. */
            blk->insts.len = 0u;
            PIR_VEC_PUSH(&blk->insts, minst_make_1(MI_A64_B, 4u, 0u, mop_block(remap[b])));
            continue;
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
                if (ins->ops[oi].kind == MOP_BLOCK && ins->ops[oi].u.block_id < nb) {
                    ins->ops[oi].u.block_id = remap[ins->ops[oi].u.block_id];
                }
            }
        }
    }
    for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
        MJTable *tbl = &mf->jtables.data[jt];
        for (uint32_t k = 0u; k < tbl->num_entries; ++k) {
            if (tbl->targets[k] < nb) tbl->targets[k] = remap[tbl->targets[k]];
        }
        if (tbl->default_blk < nb) tbl->default_blk = remap[tbl->default_blk];
    }
    free(remap);
}

/* Tail-duplicate trivial leaf/frame-free epilogue blocks (<= 2 insts, no CSR/SP restores,
 * ending in MI_A64_RET) into <= 6 unconditional non-fallthrough `b epilogue` predecessors. */
static void a64_tail_dup_trivial_leaf_ret(MFunc *mf, uint32_t prologue_blk,
                                          uint64_t ret_dead_mask) {
    uint32_t nblks = mf->blocks.len;
    if (nblks < 2u) return;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    uint32_t *next_live = NULL;
    pir_asm_build_blk_redir(mf, MI_A64_B, &blk_redir, &blk_skip);
    pir_asm_build_next_live(mf, blk_redir, &next_live);

    bool     *is_triv_ret  = (bool *)calloc((size_t)nblks, sizeof(bool));
    uint32_t *uncond_preds = (uint32_t *)calloc((size_t)nblks, sizeof(uint32_t));
    if (!is_triv_ret || !uncond_preds) abort();

    for (uint32_t e = 1u; e < nblks; ++e) {
        if (blk_skip && blk_skip[e]) continue;
        const MBlock *eb = &mf->blocks.data[e];
        uint32_t elen = eb->insts.len;
        if (elen == 0u || elen > 2u) continue;
        const MInst *rlast = &eb->insts.data[elen - 1u];
        if (rlast->op != MI_A64_RET || rlast->is_volatile) continue;
        if (elen == 2u) {
            const MInst *i0 = &eb->insts.data[0];
            if (!a64_post_ra_is_pure(i0) || i0->op == MI_A64_SYM_ADDR) continue;
            MPReg d = i0->ops[0].u.preg;
            if (a64_sw_is_cs_gp(d, NULL) || a64_sw_is_cs_fp(d, NULL)) continue;
        }
        is_triv_ret[e] = true;
    }

    for (uint32_t b = 0u; b < nblks; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const MInst *last = &blk->insts.data[blk->insts.len - 1u];
        if (last->op != MI_A64_B || last->op_count != 1u || last->ops[0].kind != MOP_BLOCK) {
            continue;
        }
        uint32_t raw_dst = last->ops[0].u.block_id;
        uint32_t e = (blk_redir && raw_dst < nblks) ? blk_redir[raw_dst] : raw_dst;
        uint32_t nl = next_live ? next_live[b] : nblks;
        if (e < nblks && is_triv_ret[e] && e != b && e != nl &&
            ((b < prologue_blk) == (e < prologue_blk))) {
            uncond_preds[e]++;
        }
    }

    for (uint32_t b = 0u; b < nblks; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        MBlock *blk = &mf->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const MInst *last = &blk->insts.data[blk->insts.len - 1u];
        if (last->op != MI_A64_B || last->op_count != 1u || last->ops[0].kind != MOP_BLOCK) {
            continue;
        }
        uint32_t raw_dst = last->ops[0].u.block_id;
        uint32_t e = (blk_redir && raw_dst < nblks) ? blk_redir[raw_dst] : raw_dst;
        uint32_t nl = next_live ? next_live[b] : nblks;
        if (e >= nblks || !is_triv_ret[e] || e == b || e == nl ||
            ((b < prologue_blk) != (e < prologue_blk)) ||
            uncond_preds[e] == 0u || uncond_preds[e] > 6u) {
            continue;
        }
        const MBlock *eb = &mf->blocks.data[e];
        uint32_t elen = eb->insts.len;
        MInst copy[2];
        for (uint32_t k = 0u; k < elen; ++k) copy[k] = eb->insts.data[k];
        blk->insts.len--;

        /* If inlining `mov rdst, rsrc; ret` and the immediately preceding pure op defines
         * dead-at-ret `rsrc`, retarget it directly into `rdst` and emit only `ret`. */
        if (elen == 2u && blk->insts.len > 0u &&
            copy[0].op == MI_A64_MOV_RR && (copy[0].width == 4u || copy[0].width == 8u) &&
            copy[0].op_count == 2u &&
            copy[0].ops[0].kind == MOP_PREG && copy[0].ops[1].kind == MOP_PREG) {
            MPReg rdst = copy[0].ops[0].u.preg;
            MPReg rsrc = copy[0].ops[1].u.preg;
            if (rdst != rsrc && rdst < 29u && rsrc < 29u && rdst != 18u && rsrc != 18u &&
                (ret_dead_mask & (UINT64_C(1) << rsrc)) != 0u) {
                MInst *prev = &blk->insts.data[blk->insts.len - 1u];
                if (a64_post_ra_is_pure(prev) && prev->op != MI_A64_SYM_ADDR &&
                    prev->width == copy[0].width &&
                    prev->ops[0].kind == MOP_PREG && prev->ops[0].is_def && !prev->ops[0].is_use &&
                    prev->ops[0].u.preg == rsrc) {
                    prev->ops[0].u.preg = rdst;
                    if (prev->op == MI_A64_MOV_RR && prev->width == 8u &&
                        prev->ops[1].kind == MOP_PREG && prev->ops[1].u.preg == rdst) {
                        blk->insts.len--;
                    }
                    PIR_VEC_PUSH(&blk->insts, copy[1]);
                    continue;
                }
            }
        }
        for (uint32_t k = 0u; k < elen; ++k) {
            PIR_VEC_PUSH(&blk->insts, copy[k]);
        }
    }

    free(uncond_preds);
    free(is_triv_ret);
    free(next_live);
    free(blk_skip);
    free(blk_redir);
}

static void emit_arm64_epilogue(MInstVec *out, const MFunc *mf, bool leaf_no_fp,
                                const MPReg *cs_gp, uint32_t n_cs_gp,
                                const int64_t *cs_gp_off, uint32_t n_gp_pairs,
                                const MPReg *cs_fp, uint32_t n_cs_fp,
                                const int64_t *cs_fp_off, uint32_t n_fp_pairs,
                                const A64LazyCsrPlan *lazy_plan, bool with_lazy,
                                bool need_stack_realign, bool is_win64_va,
                                uint32_t loc) {
    if (leaf_no_fp) {
        uint64_t fsz = mf->local_frame_size;
        if (fsz == 0u) return;
        bool fold_gp_pair = (n_cs_gp >= 2u && fsz <= 496u);
        bool fold_gp_one  = (n_cs_gp == 1u && fsz <= 240u);
        bool fold_fp_pair = (n_cs_gp == 0u && n_cs_fp >= 2u && fsz <= 496u);
        bool fold_fp_one  = (n_cs_gp == 0u && n_cs_fp == 1u && fsz <= 240u);
        uint32_t gp_start = (fold_gp_pair || fold_gp_one) ? 1u : 0u;
        uint32_t fp_start = (fold_fp_pair || fold_fp_one) ? 1u : 0u;
        if (fp_start < n_fp_pairs) {
            emit_arm64_cs_restores(out, A64_SP, cs_fp + fp_start * 2u, n_cs_fp - fp_start * 2u,
                                   cs_fp_off + fp_start, n_fp_pairs - fp_start, loc);
        }
        if (gp_start < n_gp_pairs) {
            emit_arm64_cs_restores(out, A64_SP, cs_gp + gp_start * 2u, n_cs_gp - gp_start * 2u,
                                   cs_gp_off + gp_start, n_gp_pairs - gp_start, loc);
        }
        if (fold_gp_pair) {
            MInst ldp = minst_make_4(MI_A64_LDP, 8u, loc,
                mop_preg_def(cs_gp[0]), mop_preg_def(cs_gp[1]),
                mop_preg_defuse(A64_SP), mop_imm((int64_t)fsz));
            ldp.addr_mode = MADDR_POST_INDEX;
            PIR_VEC_PUSH(out, ldp);
        } else if (fold_gp_one) {
            MInst ld = minst_make_3(MI_A64_LDR, 8u, loc,
                mop_preg_def(cs_gp[0]), mop_preg_defuse(A64_SP), mop_imm((int64_t)fsz));
            ld.addr_mode = MADDR_POST_INDEX;
            PIR_VEC_PUSH(out, ld);
        } else if (fold_fp_pair) {
            MInst ldp = minst_make_4(MI_A64_LDP, 8u, loc,
                mop_preg_def(cs_fp[0]), mop_preg_def(cs_fp[1]),
                mop_preg_defuse(A64_SP), mop_imm((int64_t)fsz));
            ldp.addr_mode = MADDR_POST_INDEX;
            PIR_VEC_PUSH(out, ldp);
        } else if (fold_fp_one) {
            MInst ld = minst_make_3(MI_A64_LDR, 8u, loc,
                mop_preg_def(cs_fp[0]), mop_preg_defuse(A64_SP), mop_imm((int64_t)fsz));
            ld.addr_mode = MADDR_POST_INDEX;
            PIR_VEC_PUSH(out, ld);
        } else {
            emit_sp_adjust(out, false, fsz, 0, loc);
        }
        return;
    }

    if (with_lazy && lazy_plan && lazy_plan->active) {
        emit_arm64_cs_restores(out, A64_FP_REG, lazy_plan->lazy_fp, lazy_plan->n_lazy_fp,
                               lazy_plan->lazy_fp_off, lazy_plan->n_lazy_fp_pairs, loc);
        emit_arm64_cs_restores(out, A64_FP_REG, lazy_plan->lazy_gp, lazy_plan->n_lazy_gp,
                               lazy_plan->lazy_gp_off, lazy_plan->n_lazy_gp_pairs, loc);
    }
    emit_arm64_cs_restores(out, A64_FP_REG, cs_fp, n_cs_fp, cs_fp_off, n_fp_pairs, loc);
    emit_arm64_cs_restores(out, A64_FP_REG, cs_gp, n_cs_gp, cs_gp_off, n_gp_pairs, loc);
    if (mf->local_frame_size > 0u || mf->has_alloca_dyn || need_stack_realign) {
        MInst rst_sp = minst_make_1(MI_A64_MOV_SP, 8u, loc, mop_preg_use(A64_FP_REG));
        rst_sp.aux_id   = 1u;
        PIR_VEC_PUSH(out, rst_sp);
    }
    MInst ldp_fp = minst_make_4(MI_A64_LDP, 8u, loc,
        mop_preg_def(A64_FP_REG), mop_preg_def(A64_LR_REG), mop_preg_defuse(A64_SP), mop_imm(16));
    ldp_fp.addr_mode = MADDR_POST_INDEX;
    PIR_VEC_PUSH(out, ldp_fp);
    if (is_win64_va) {
        emit_sp_adjust(out, false, 64u, 0, loc);
    }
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

    /* Leaf frame-pointer omission:
     *   - zero_frame_leaf: pure leaf with no CSRs, no stack slots, no inargs -> zero prologue/epilogue.
     *   - leaf_no_fp: leaf function (no calls, no stack probes, no dynamic alloca/realign,
     *     non-variadic, no debug/unwind table) that omits x29/x30 and addresses CSRs, local
     *     slots, and incoming stack args directly off SP. */
    bool has_dbg = (mf->pir_fn && mf->pir_fn->dbg_id != PIR_INVALID_ID);
    bool is_pure_leaf = (!has_dbg && !need_stack_realign && probe_mode == 0 &&
                         !mf->has_alloca_dyn && !mf->is_variadic && !is_linux_va && !is_win64_va &&
                         !mf->has_returns_twice_call && mf->max_out_args_bytes == 0u);
    bool has_inarg   = false;
    bool has_tail_br = false;
    if (is_pure_leaf) {
        for (uint32_t b = 0u; b < mf->blocks.len && is_pure_leaf; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len && is_pure_leaf; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if ((ins->is_call && ins->op != MI_A64_TAIL_B && ins->op != MI_A64_TAIL_BR) ||
                    ins->op == MI_A64_BL || ins->op == MI_A64_BLR ||
                    ins->op == MI_A64_TLS_ADDR || ins->op == MI_STORE_OUTARG ||
                    ins->op == MI_VA_START || ins->op == MI_A64_MOV_SP ||
                    ins->op == MI_CALL_ADJ_DOWN || ins->op == MI_CALL_ADJ_UP) {
                    is_pure_leaf = false;
                    break;
                }
                if (ins->op == MI_LOAD_INARG) has_inarg = true;
                if (ins->op == MI_A64_TAIL_BR) has_tail_br = true;
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    const MOperand *op = &ins->ops[k];
                    if (op->kind != MOP_PREG) continue;
                    MPReg p = op->u.preg;
                    if (p == A64_FP_REG || p == A64_LR_REG) {
                        is_pure_leaf = false;
                        break;
                    }
                    if (p == A64_SP &&
                        (op->is_def || a64_sw_op_uses_sp_at(ins, k) ||
                         ((ins->op == MI_A64_LDP || ins->op == MI_A64_STP) && k == 2u))) {
                        is_pure_leaf = false;
                        break;
                    }
                }
            }
        }
    }
    bool zero_frame_leaf = (is_pure_leaf && n_cs_gp == 0u && n_cs_fp == 0u &&
                            mf->local_frame_size == 0u && mf->slots.len == 0u && !has_inarg);
    bool leaf_no_fp = zero_frame_leaf;
    if (!zero_frame_leaf && is_pure_leaf && mf->dbg_vars.len == 0u &&
        mf->target->caps.unwind_model != PIR_UNWIND_TABLE) {
        /* Test positive SP-relative layout: CSRs at [sp, #0..], then small slots, then large slots. */
        uint64_t sp_cur = ((uint64_t)n_gp_pairs + (uint64_t)n_fp_pairs) * 16u;
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t i = 0u; i < mf->slots.len; ++i) {
                const MStackSlot *sl = &mf->slots.data[i];
                uint64_t sz = sl->size > 0u ? sl->size : 1u;
                if ((pass == 0u) != (sz <= 64u)) continue;
                uint64_t al = sl->align > 0u ? (uint64_t)sl->align : 1u;
                sp_cur = pir_frame_align_up_u64(sp_cur, al) + sz;
            }
        }
        uint64_t new_fsz = pir_frame_align_up_u64(sp_cur, 16u);
        uint64_t probe_thresh = is_darwin ? 16384u : 4096u;
        if (new_fsz < probe_thresh && (!has_tail_br || a64_is_addsub_uimm(new_fsz))) {
            leaf_no_fp = true;
            uint64_t cpos = 0u;
            for (uint32_t i = 0u; i < n_gp_pairs; ++i) {
                cs_gp_off[i] = (int64_t)cpos;
                cpos += 16u;
            }
            for (uint32_t i = 0u; i < n_fp_pairs; ++i) {
                cs_fp_off[i] = (int64_t)cpos;
                cpos += 16u;
            }
            for (uint32_t pass = 0u; pass < 2u; ++pass) {
                for (uint32_t i = 0u; i < mf->slots.len; ++i) {
                    MStackSlot *sl = &mf->slots.data[i];
                    uint64_t sz = sl->size > 0u ? sl->size : 1u;
                    if ((pass == 0u) != (sz <= 64u)) continue;
                    uint64_t al = sl->align > 0u ? (uint64_t)sl->align : 1u;
                    cpos = pir_frame_align_up_u64(cpos, al);
                    sl->fp_offset = (int64_t)cpos;
                    cpos += sz;
                }
            }
            mf->local_frame_size = new_fsz;
            if (new_fsz == 0u) zero_frame_leaf = true;
        }
    }
    mf->omit_fp = leaf_no_fp;

    /* Try cold-block full-frame shrink-wrapping BEFORE entry-guard shrink-wrapping:
     * when the entire hot CFG is frame-free and all calls/frame accesses/CSRs live inside
     * isolated cold sink blocks, cold-sink SW eliminates the prologue on EVERY hot path
     * (instead of entry-guard SW grabbing a single early return and forcing a frame on
     * the main hot path). */
    A64ColdSinkPlan cold_plan;
    memset(&cold_plan, 0, sizeof(cold_plan));
    if (!zero_frame_leaf && !has_dbg && mf->dbg_vars.len == 0u &&
        mf->target->caps.unwind_model != PIR_UNWIND_TABLE &&
        !need_stack_realign && probe_mode == 0 &&
        !mf->is_variadic && !is_linux_va && !is_win64_va &&
        !mf->has_alloca_dyn && !mf->has_returns_twice_call &&
        a64_plan_cold_sink_sw(mf, n_gp_pairs, n_fp_pairs, &cold_plan)) {
        /* Suppress monolithic mid-function .cfi_def_cfa x29, 16 on hot blocks. */
        mf->omit_fp = true;
        uint32_t orig_nb = cold_plan.orig_nblks;
        for (uint32_t v = 0u; v < orig_nb; ++v) {
            uint32_t tbid = cold_plan.tramp_for_r[v];
            if (tbid == UINT32_MAX) continue;
            MBlock tb;
            memset(&tb, 0, sizeof(tb));
            tb.id    = tbid;
            tb.label = "sw_cold_prol";
            emit_arm64_prologue(&tb.insts, mf, leaf_no_fp,
                                cs_gp, n_cs_gp, cs_gp_off, n_gp_pairs,
                                cs_fp, n_cs_fp, cs_fp_off, n_fp_pairs,
                                probe_mode, is_linux_va, is_win64_va,
                                need_stack_realign, align_req, max_sp_drop,
                                slot_base_via_spill, aligned_base_off, 0u);
            PIR_VEC_PUSH(&tb.insts, minst_make_1(MI_A64_B, 0u, 0u, mop_block(v)));
            PIR_VEC_PUSH(&mf->blocks, tb);
        }
        for (uint32_t u = 0u; u < orig_nb; ++u) {
            if (cold_plan.blk_in_r[u]) continue;
            MBlock *ub = &mf->blocks.data[u];
            for (uint32_t j = 0u; j < ub->insts.len; ++j) {
                MInst *ins = &ub->insts.data[j];
                for (uint32_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_BLOCK) {
                        uint32_t tgt = ins->ops[k].u.block_id;
                        if (tgt < orig_nb && cold_plan.tramp_for_r[tgt] != UINT32_MAX) {
                            ins->ops[k].u.block_id = cold_plan.tramp_for_r[tgt];
                        }
                    } else if (ins->ops[k].kind == MOP_JTABLE &&
                               ins->ops[k].u.jtable_id < mf->jtables.len) {
                        MJTable *tbl = &mf->jtables.data[ins->ops[k].u.jtable_id];
                        for (uint32_t ti = 0u; ti < tbl->num_entries; ++ti) {
                            uint32_t tgt = tbl->targets[ti];
                            if (tgt < orig_nb && cold_plan.tramp_for_r[tgt] != UINT32_MAX) {
                                tbl->targets[ti] = cold_plan.tramp_for_r[tgt];
                            }
                        }
                        if (tbl->default_blk < orig_nb &&
                            cold_plan.tramp_for_r[tbl->default_blk] != UINT32_MAX) {
                            tbl->default_blk = cold_plan.tramp_for_r[tbl->default_blk];
                        }
                    }
                }
            }
        }
    }

    uint32_t prologue_blk = 0u, first_early_blk = UINT32_MAX;
    if (!cold_plan.active) {
        (void)a64_try_shrink_wrap(mf, zero_frame_leaf, has_dbg,
                                  need_stack_realign, probe_mode,
                                  is_linux_va, is_win64_va,
                                  &prologue_blk, &first_early_blk);
    }

    /* Partial / lazy CSR shrink-wrapping when full-frame shrink-wrap did not apply. */
    A64LazyCsrPlan lazy_plan;
    memset(&lazy_plan, 0, sizeof(lazy_plan));
    if (!zero_frame_leaf && !leaf_no_fp && !cold_plan.active && prologue_blk == 0u &&
        !has_dbg && mf->dbg_vars.len == 0u &&
        !need_stack_realign && !mf->is_variadic && !is_linux_va && !is_win64_va &&
        !mf->has_alloca_dyn && !mf->has_returns_twice_call &&
        (n_cs_gp + n_cs_fp) >= 2u &&
        a64_plan_lazy_csr(mf, cs_gp, &n_cs_gp, cs_fp, &n_cs_fp, &lazy_plan)) {
        /* Re-lay out eager CSRs, lazy CSRs, local slots, and outgoing arg space. */
        cur = 0u;
        n_gp_pairs = (n_cs_gp + 1u) / 2u;
        for (uint32_t i = 0u; i < n_gp_pairs; ++i) {
            cur += 16u;
            cs_gp_off[i] = -(int64_t)cur;
        }
        lazy_plan.n_lazy_gp_pairs = (lazy_plan.n_lazy_gp + 1u) / 2u;
        for (uint32_t i = 0u; i < lazy_plan.n_lazy_gp_pairs; ++i) {
            cur += 16u;
            lazy_plan.lazy_gp_off[i] = -(int64_t)cur;
        }
        n_fp_pairs = (n_cs_fp + 1u) / 2u;
        for (uint32_t i = 0u; i < n_fp_pairs; ++i) {
            cur += 16u;
            cs_fp_off[i] = -(int64_t)cur;
        }
        lazy_plan.n_lazy_fp_pairs = (lazy_plan.n_lazy_fp + 1u) / 2u;
        for (uint32_t i = 0u; i < lazy_plan.n_lazy_fp_pairs; ++i) {
            cur += 16u;
            lazy_plan.lazy_fp_off[i] = -(int64_t)cur;
        }
        pir_frame_layout_slots_neg(mf, &cur, 0, 1u, 0u, 64u);
        if (mf->max_out_args_bytes > 0u) {
            cur = pir_frame_align_up_u64(cur, 16u);
            cur += pir_frame_align_up_u64(mf->max_out_args_bytes, 16u);
        }
        mf->local_frame_size = pir_frame_align_up_u64(cur, 16u);
        probe_mode = is_darwin      ? ((mf->local_frame_size >= 16384u) ? 1 : 0)
                   : use_win_chkstk ? ((mf->local_frame_size >= 4096u)  ? 3 : 0)
                                    : ((mf->local_frame_size >= 4096u)  ? 2 : 0);

        /* Materialize trampoline save blocks for F->R edges whose target also has R->R preds. */
        uint32_t orig_nb = lazy_plan.orig_nblks;
        for (uint32_t v = 0u; v < orig_nb; ++v) {
            uint32_t tbid = lazy_plan.tramp_for_r[v];
            if (tbid == UINT32_MAX) continue;
            MBlock tb;
            memset(&tb, 0, sizeof(tb));
            tb.id    = tbid;
            tb.label = "sw_lazy_save";
            emit_arm64_cs_saves(&tb.insts, A64_FP_REG, lazy_plan.lazy_gp, lazy_plan.n_lazy_gp,
                                lazy_plan.lazy_gp_off, lazy_plan.n_lazy_gp_pairs, 0u);
            emit_arm64_cs_saves(&tb.insts, A64_FP_REG, lazy_plan.lazy_fp, lazy_plan.n_lazy_fp,
                                lazy_plan.lazy_fp_off, lazy_plan.n_lazy_fp_pairs, 0u);
            PIR_VEC_PUSH(&tb.insts, minst_make_1(MI_A64_B, 0u, 0u, mop_block(v)));
            PIR_VEC_PUSH(&mf->blocks, tb);
        }
        /* Redirect F -> R edges (and jtables in F) to their save trampolines. */
        for (uint32_t u = 0u; u < orig_nb; ++u) {
            if (lazy_plan.blk_in_r[u]) continue;
            MBlock *ub = &mf->blocks.data[u];
            for (uint32_t j = 0u; j < ub->insts.len; ++j) {
                MInst *ins = &ub->insts.data[j];
                for (uint32_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_BLOCK) {
                        uint32_t tgt = ins->ops[k].u.block_id;
                        if (tgt < orig_nb && lazy_plan.tramp_for_r[tgt] != UINT32_MAX) {
                            ins->ops[k].u.block_id = lazy_plan.tramp_for_r[tgt];
                        }
                    } else if (ins->ops[k].kind == MOP_JTABLE &&
                               ins->ops[k].u.jtable_id < mf->jtables.len) {
                        MJTable *tbl = &mf->jtables.data[ins->ops[k].u.jtable_id];
                        for (uint32_t ti = 0u; ti < tbl->num_entries; ++ti) {
                            uint32_t tgt = tbl->targets[ti];
                            if (tgt < orig_nb && lazy_plan.tramp_for_r[tgt] != UINT32_MAX) {
                                tbl->targets[ti] = lazy_plan.tramp_for_r[tgt];
                            }
                        }
                        if (tbl->default_blk < orig_nb &&
                            lazy_plan.tramp_for_r[tbl->default_blk] != UINT32_MAX) {
                            tbl->default_blk = lazy_plan.tramp_for_r[tbl->default_blk];
                        }
                    }
                }
            }
        }
    }

    /* Track non-escaped, direct-slot-only stack slots (spill slots & non-addr-taken locals)
     * so post-RA ldp/stp pairing can safely reorder them across unrelated heap/pointer ops
     * for both x29-relative and sp-relative addressing. */
    uint8_t *slot_priv = NULL;
    if (!zero_frame_leaf && mf->slots.len > 0u) {
        slot_priv = (uint8_t *)calloc(mf->slots.len, sizeof(uint8_t));
        if (!slot_priv) abort();
        for (uint32_t i = 0u; i < mf->slots.len; ++i) {
            const MStackSlot *sl = &mf->slots.data[i];
            if (!need_stack_realign || sl->align <= 16u) {
                slot_priv[i] = 1u;
            }
        }
    }

    /* Plan multi-return epilogue tail-merging: when a full epilogue (excluding `ret`) has >= 3
     * instructions and >= 2 non-early-return MI_A64_RET sites require that exact epilogue, emit
     * ONE shared epilogue block at the end of the function and branch to it with a single `b`.
     * Never merges shrink-wrapped early-return blocks, lazy vs eager epilogues, or tail calls. */
    uint32_t orig_nblks = mf->blocks.len;
    uint32_t shared_epi_eager_blk = UINT32_MAX;
    uint32_t shared_epi_lazy_blk  = UINT32_MAX;
    if (!zero_frame_leaf) {
        MInstVec tmp_epi = {0};
        emit_arm64_epilogue(&tmp_epi, mf, leaf_no_fp, cs_gp, n_cs_gp, cs_gp_off, n_gp_pairs,
                            cs_fp, n_cs_fp, cs_fp_off, n_fp_pairs,
                            &lazy_plan, false, need_stack_realign, is_win64_va, 0u);
        uint32_t epi_len_eager = tmp_epi.len;
        PIR_VEC_FREE(&tmp_epi);

        uint32_t epi_len_lazy = 0u;
        if (lazy_plan.active) {
            MInstVec tmp_lepi = {0};
            emit_arm64_epilogue(&tmp_lepi, mf, leaf_no_fp, cs_gp, n_cs_gp, cs_gp_off, n_gp_pairs,
                                cs_fp, n_cs_fp, cs_fp_off, n_fp_pairs,
                                &lazy_plan, true, need_stack_realign, is_win64_va, 0u);
            epi_len_lazy = tmp_lepi.len;
            PIR_VEC_FREE(&tmp_lepi);
        }

        uint32_t n_ret_eager = 0u, n_ret_lazy = 0u;
        for (uint32_t b = 0u; b < orig_nblks; ++b) {
            if (b >= first_early_blk && b < prologue_blk) continue;
            if (cold_plan.active && b < cold_plan.orig_nblks && !cold_plan.blk_in_r[b]) continue;
            const MBlock *blk = &mf->blocks.data[b];
            bool need_lazy = (lazy_plan.active && b < lazy_plan.orig_nblks && lazy_plan.blk_in_r[b]);
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                if (blk->insts.data[j].op == MI_A64_RET) {
                    if (need_lazy) n_ret_lazy++;
                    else           n_ret_eager++;
                }
            }
        }
        uint32_t next_new_blk = orig_nblks;
        if (epi_len_eager >= 3u && n_ret_eager >= 2u) {
            shared_epi_eager_blk = next_new_blk++;
        }
        if (lazy_plan.active && epi_len_lazy >= 3u && n_ret_lazy >= 2u) {
            shared_epi_lazy_blk = next_new_blk++;
        }
    }

    /* 3. Rewrite every block: prepend prologue in prologue_blk (unless zero-frame leaf),
     *    expand pseudo-ops, expand epilogue before RET/TAIL (except in early_ret blocks). */
    for (uint32_t b = 0u; b < orig_nblks; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if ((b == prologue_blk && !zero_frame_leaf && !cold_plan.active) ||
            (cold_plan.active && b < cold_plan.orig_nblks && cold_plan.blk_prepend[b])) {
            uint32_t ploc = 0u;
            emit_arm64_prologue(&out, mf, leaf_no_fp, cs_gp, n_cs_gp, cs_gp_off, n_gp_pairs,
                                cs_fp, n_cs_fp, cs_fp_off, n_fp_pairs,
                                probe_mode, is_linux_va, is_win64_va,
                                need_stack_realign, align_req, max_sp_drop,
                                slot_base_via_spill, aligned_base_off, ploc);
        }
        if (lazy_plan.active && b < lazy_plan.orig_nblks && lazy_plan.blk_prepend[b]) {
            emit_arm64_cs_saves(&out, A64_FP_REG, lazy_plan.lazy_gp, lazy_plan.n_lazy_gp,
                                lazy_plan.lazy_gp_off, lazy_plan.n_lazy_gp_pairs, 0u);
            emit_arm64_cs_saves(&out, A64_FP_REG, lazy_plan.lazy_fp, lazy_plan.n_lazy_fp,
                                lazy_plan.lazy_fp_off, lazy_plan.n_lazy_fp_pairs, 0u);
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
                if (slot_priv && sid < mf->slots.len) slot_priv[sid] = 0u;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[sid].fp_offset + extra;
                bool is_al_slot = (need_stack_realign && mf->slots.data[sid].align > 16u);
                if (is_al_slot && slot_base_via_spill) {
                    /* Load aligned base directly into dst to clobber zero scratch regs. */
                    emit_mem_at_base_off(&out, true, dst, A64_FP_REG, aligned_base_off,
                                         8u, false, dst, loc);
                    emit_add_signed_off_inplace(&out, dst, off, loc);
                } else {
                    MPReg base = (leaf_no_fp || is_al_slot) ? A64_SP : A64_FP_REG;
                    if (!leaf_no_fp && !need_stack_realign && !mf->has_alloca_dyn &&
                        !a64_is_addsub_signed_imm(off)) {
                        int64_t sp_off = (int64_t)mf->local_frame_size + off;
                        if (sp_off >= 0 && a64_is_addsub_uimm((uint64_t)sp_off)) {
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
                int64_t raw_off = mf->slots.data[sid].fp_offset + extra;
                int64_t off = raw_off;
                bool is_al_slot = (need_stack_realign && mf->slots.data[sid].align > 16u);
                if (is_al_slot && slot_base_via_spill) {
                    if (slot_priv && sid < mf->slots.len) slot_priv[sid] = 0u;
                    /* For GP loads, compute address directly in dst (clobbers zero scratch regs).
                     * For FP loads from over-aligned allocas, use x16 only. */
                    MPReg base_r = a64_is_fp_preg(dst) ? A64_SCRATCH_GP1 : dst;
                    emit_mem_at_base_off(&out, true, base_r, A64_FP_REG, aligned_base_off,
                                         8u, false, base_r, loc);
                    if (fits_ldr_str_imm(off, ins.width)) {
                        emit_mem_at_base_off_ex(&out, true, dst, base_r, off, ins.width,
                                                ins.is_signed, ins.aux_id2, base_r, loc);
                    } else {
                        emit_add_signed_off_inplace(&out, base_r, off, loc);
                        emit_mem_at_base_off_ex(&out, true, dst, base_r, 0, ins.width,
                                                ins.is_signed, ins.aux_id2, base_r, loc);
                    }
                } else {
                    MPReg base = (leaf_no_fp || is_al_slot) ? A64_SP : A64_FP_REG;
                    if (!leaf_no_fp && !need_stack_realign && !mf->has_alloca_dyn &&
                        !fits_ldr_str_imm(off, ins.width)) {
                        int64_t sp_off = (int64_t)mf->local_frame_size + off;
                        if (sp_off >= 0 && fits_ldr_str_imm(sp_off, ins.width)) {
                            base = A64_SP;
                            off  = sp_off;
                        }
                    }
                    if (slot_priv && sid < mf->slots.len) {
                        const MStackSlot *sl = &mf->slots.data[sid];
                        int64_t sz = (int64_t)(sl->size > 0u ? sl->size : 1u);
                        if (!fits_ldr_str_imm(off, ins.width) ||
                            raw_off < sl->fp_offset ||
                            raw_off + (int64_t)ins.width > sl->fp_offset + sz) {
                            slot_priv[sid] = 0u;
                        }
                    }
                    MPReg scratch = a64_is_fp_preg(dst) ? A64_SCRATCH_GP1 : dst;
                    emit_mem_at_base_off_ex(&out, true, dst, base, off, ins.width,
                                            ins.is_signed, ins.aux_id2, scratch, loc);
                }
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t raw_off = mf->slots.data[sid].fp_offset + extra;
                int64_t off = raw_off;
                bool is_al_slot = (need_stack_realign && mf->slots.data[sid].align > 16u);
                if (is_al_slot && slot_base_via_spill) {
                    if (slot_priv && sid < mf->slots.len) slot_priv[sid] = 0u;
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
                    MPReg base = (leaf_no_fp || is_al_slot) ? A64_SP : A64_FP_REG;
                    if (!leaf_no_fp && !need_stack_realign && !mf->has_alloca_dyn &&
                        !fits_ldr_str_imm(off, ins.width)) {
                        int64_t sp_off = (int64_t)mf->local_frame_size + off;
                        if (sp_off >= 0 && fits_ldr_str_imm(sp_off, ins.width)) {
                            base = A64_SP;
                            off  = sp_off;
                        }
                    }
                    if (slot_priv && sid < mf->slots.len) {
                        const MStackSlot *sl = &mf->slots.data[sid];
                        int64_t sz = (int64_t)(sl->size > 0u ? sl->size : 1u);
                        if (!fits_ldr_str_imm(off, ins.width) ||
                            raw_off < sl->fp_offset ||
                            raw_off + (int64_t)ins.width > sl->fp_offset + sz) {
                            slot_priv[sid] = 0u;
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
                MPReg base = leaf_no_fp ? A64_SP : A64_FP_REG;
                int64_t off = leaf_no_fp
                              ? ((int64_t)mf->local_frame_size + ins.ops[1].u.imm)
                              : ((is_win64_va ? 80 : 16) + ins.ops[1].u.imm);
                MPReg scratch = a64_is_fp_preg(dst) ? A64_SCRATCH_GP1 : dst;
                emit_mem_at_base_off(&out, true, dst, base, off, ins.width,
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
                if (zero_frame_leaf ||
                    (b >= first_early_blk && b < prologue_blk &&
                     (ins.op == MI_A64_RET || ins.op == MI_A64_TAIL_B)) ||
                    (cold_plan.active && b < cold_plan.orig_nblks && !cold_plan.blk_in_r[b])) {
                    PIR_VEC_PUSH(&out, ins);
                    continue;
                }
                bool need_lazy = (lazy_plan.active && b < lazy_plan.orig_nblks && lazy_plan.blk_in_r[b]);
                if (ins.op == MI_A64_RET) {
                    uint32_t shared_blk = need_lazy ? shared_epi_lazy_blk : shared_epi_eager_blk;
                    if (shared_blk != UINT32_MAX) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_A64_B, 4u, loc, mop_block(shared_blk)));
                        continue;
                    }
                }
                emit_arm64_epilogue(&out, mf, leaf_no_fp, cs_gp, n_cs_gp, cs_gp_off, n_gp_pairs,
                                    cs_fp, n_cs_fp, cs_fp_off, n_fp_pairs,
                                    &lazy_plan, need_lazy, need_stack_realign, is_win64_va, loc);
                PIR_VEC_PUSH(&out, ins);
                continue;
            }

            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }

    /* Materialize shared epilogue block(s) in exact reserved ID order. */
    if (shared_epi_eager_blk != UINT32_MAX) {
        MBlock eb;
        memset(&eb, 0, sizeof(eb));
        eb.id    = shared_epi_eager_blk;
        eb.label = "epilogue";
        emit_arm64_epilogue(&eb.insts, mf, leaf_no_fp, cs_gp, n_cs_gp, cs_gp_off, n_gp_pairs,
                            cs_fp, n_cs_fp, cs_fp_off, n_fp_pairs,
                            &lazy_plan, false, need_stack_realign, is_win64_va, 0u);
        PIR_VEC_PUSH(&eb.insts, minst_make(MI_A64_RET, 4u, 0u));
        PIR_VEC_PUSH(&mf->blocks, eb);
    }
    if (shared_epi_lazy_blk != UINT32_MAX) {
        MBlock eb;
        memset(&eb, 0, sizeof(eb));
        eb.id    = shared_epi_lazy_blk;
        eb.label = "epilogue_lazy";
        emit_arm64_epilogue(&eb.insts, mf, leaf_no_fp, cs_gp, n_cs_gp, cs_gp_off, n_gp_pairs,
                            cs_fp, n_cs_fp, cs_fp_off, n_fp_pairs,
                            &lazy_plan, true, need_stack_realign, is_win64_va, 0u);
        PIR_VEC_PUSH(&eb.insts, minst_make(MI_A64_RET, 4u, 0u));
        PIR_VEC_PUSH(&mf->blocks, eb);
    }
    a64_lazy_csr_free(&lazy_plan);
    a64_cold_sink_free(&cold_plan);

    /* Exact live-out return register mask & caller-saved dead masks for post-RA peepholes. */
    uint64_t a64_ret_live_mask = 0u;
    if (mf->pir_fn) {
        uint32_t nret = pir_fn_ret_count(mf->pir_fn);
        uint32_t gp_i = 0u, fp_i = 0u;
        for (uint32_t k = 0u; k < nret && k < 8u; ++k) {
            PirType rty = pir_fn_ret_type(mf->pir_fn, k);
            bool is_fp_ret = (rty.kind == PIR_TYPE_VECTOR) ||
                             (rty.kind == PIR_TYPE_SCALAR && pir_scalar_is_float(rty.u.scalar));
            if (is_fp_ret) {
                if (fp_i < 8u) a64_ret_live_mask |= (UINT64_C(1) << A64_FP(fp_i++));
            } else {
                if (gp_i < 8u) a64_ret_live_mask |= (UINT64_C(1) << A64_GP(gp_i++));
            }
        }
    } else {
        a64_ret_live_mask = 0xFFULL | (0xFFULL << 32u);
    }
    const uint64_t a64_caller_saved_gp_mask = 0x3FFFFULL; /* x0..x17 (excludes x18..x31) */
    const uint64_t a64_caller_saved_fp_mask = (0xFFULL << 32u) | (0xFFFFULL << 48u); /* v0..v7, v16..v31 */
    const uint64_t a64_ret_dead_mask  = (a64_caller_saved_gp_mask | a64_caller_saved_fp_mask) &
                                        ~a64_ret_live_mask;
    const uint64_t a64_call_dead_mask = 0x3FE00ULL | (0xFFFFULL << 48u); /* x9..x17, v16..v31 */
    const uint64_t a64_scratch_mask   = (UINT64_C(1) << A64_SCRATCH_GP0) |
                                        (UINT64_C(1) << A64_SCRATCH_GP1) |
                                        (UINT64_C(1) << A64_SCRATCH_GP2) |
                                        (UINT64_C(1) << A64_SCRATCH_FP0) |
                                        (UINT64_C(1) << A64_SCRATCH_FP1) |
                                        (UINT64_C(1) << A64_SCRATCH_FP2);

    bool fixed_sp_frame = (!zero_frame_leaf && !need_stack_realign && !mf->has_alloca_dyn);
    A64PrivSlots priv_slots;
    memset(&priv_slots, 0, sizeof(priv_slots));
    priv_slots.sp_based     = fixed_sp_frame;
    priv_slots.has_fp_frame = (!zero_frame_leaf && !leaf_no_fp);
    priv_slots.frame_size   = (int64_t)mf->local_frame_size;
    if (slot_priv) {
        uint32_t n_priv = 0u;
        for (uint32_t i = 0u; i < mf->slots.len; ++i) {
            if (slot_priv[i]) n_priv++;
        }
        if (n_priv > 0u && (fixed_sp_frame || priv_slots.has_fp_frame)) {
            A64PrivRange *rr = (A64PrivRange *)malloc((size_t)n_priv * sizeof(A64PrivRange));
            if (!rr) abort();
            uint32_t rc = 0u;
            for (uint32_t i = 0u; i < mf->slots.len; ++i) {
                if (!slot_priv[i]) continue;
                const MStackSlot *sl = &mf->slots.data[i];
                int64_t sz = (int64_t)(sl->size > 0u ? sl->size : 1u);
                int64_t lo = fixed_sp_frame
                             ? (leaf_no_fp ? sl->fp_offset
                                           : ((int64_t)mf->local_frame_size + sl->fp_offset))
                             : sl->fp_offset;
                rr[rc].lo = lo;
                rr[rc].hi = lo + sz;
                rc++;
            }
            if (rc > 1u) {
                qsort(rr, (size_t)rc, sizeof(A64PrivRange), a64_priv_range_cmp);
            }
            uint32_t merged_n = 0u;
            for (uint32_t i = 0u; i < rc; ++i) {
                if (merged_n > 0u && rr[merged_n - 1u].hi >= rr[i].lo) {
                    if (rr[i].hi > rr[merged_n - 1u].hi) {
                        rr[merged_n - 1u].hi = rr[i].hi;
                    }
                } else {
                    rr[merged_n++] = rr[i];
                }
            }
            priv_slots.ranges = rr;
            priv_slots.len    = merged_n;
        }
        free(slot_priv);
        slot_priv = NULL;
    }

    /* Post-RA intra-block bidirectional redundant-move elimination (feeds ldp/stp & DCE). */
    pir_mir_elim_redundant_moves(mf, PIR_ARCH_ARM64);

    /* Post-RA intra-block peepholes:
     *   1. Drop redundant 64-bit GP / 128-bit FP self-moves & fold zero-imm add/sub.
     *   2. Forward `add/sub xD, xBase, #k` into following `[xD, #off]` loads/stores
     *      (breaking `add -> ldr` dependency chains without changing register pressure).
     *   3. Forward known-zero GP registers into `str`/`str_reg` as `xzr`/`wzr`.
     *   4. Windowed `ldp`/`stp` pairing (scan forward up to k <= j + 10 for GP 4/8B
     *      including `xzr`/`wzr` zero-pair stores, and FP 4/8/16B loads/stores, with
     *      private-FP-slot non-aliasing and hoisting/sinking for both loads & stores).
     *   5. Next-instruction 64-bit copy forwarding + same-block dead pure-def DCE. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInst *insts = blk->insts.data;
        uint32_t len = blk->insts.len;

        /* 1. Drop redundant self-moves & fold zero-immediate 64-bit add/sub. */
        uint32_t w = 0u;
        for (uint32_t j = 0u; j < len; ++j) {
            MInst mi = insts[j];
            if (mi.op == MI_A64_MOV_RR && mi.width == 8u &&
                mi.ops[0].kind == MOP_PREG && mi.ops[1].kind == MOP_PREG &&
                mi.ops[0].u.preg == mi.ops[1].u.preg) {
                continue;
            }
            if (mi.op == MI_A64_FMOV_RR &&
                mi.ops[0].kind == MOP_PREG && mi.ops[1].kind == MOP_PREG &&
                mi.ops[0].u.preg == mi.ops[1].u.preg) {
                continue;
            }
            if ((mi.op == MI_A64_ADD_RI || mi.op == MI_A64_SUB_RI) &&
                mi.width == 8u && mi.aux_id == 0u && mi.op_count == 3u &&
                mi.ops[0].kind == MOP_PREG && mi.ops[1].kind == MOP_PREG &&
                mi.ops[2].kind == MOP_IMM && mi.ops[2].u.imm == 0 &&
                mi.ops[0].u.preg != A64_SP && mi.ops[1].u.preg != A64_SP &&
                mi.ops[0].u.preg != A64_FP_REG) {
                if (mi.ops[0].u.preg == mi.ops[1].u.preg) {
                    continue;
                }
                mi.op = MI_A64_MOV_RR;
                mi.op_count = 2u;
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
            uint32_t lim = (j + 11u < len) ? (j + 11u) : len;
            for (uint32_t k = j + 1u; k < lim; ++k) {
                MInst *nx = &insts[k];
                if (nx->op == MI_NOP) continue;
                if (nx->is_call || nx->op == MI_A64_B || nx->op == MI_A64_BCOND ||
                    nx->op == MI_A64_CBZ || nx->op == MI_A64_CBNZ ||
                    nx->op == MI_A64_TBZ || nx->op == MI_A64_TBNZ ||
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

        /* 3. Forward known-zero GP registers into stores as xzr/wzr (enables stp xzr, xzr
         *    and exposes dead movz #0 definitions for Step 5). */
        uint32_t zero_gp_mask = 0u;
        for (uint32_t j = 0u; j < len; ++j) {
            MInst *mi = &insts[j];
            if (mi->op == MI_NOP) continue;

            if ((mi->op == MI_A64_STR || mi->op == MI_A64_STR_REG) &&
                mi->aux_id == 0u && !mi->is_volatile && mi->op_count == 3u &&
                mi->ops[0].kind == MOP_PREG && !a64_is_fp_preg(mi->ops[0].u.preg) &&
                (mi->width == 1u || mi->width == 2u || mi->width == 4u || mi->width == 8u)) {
                MPReg sr = mi->ops[0].u.preg;
                if (sr < 29u && sr != 18u && (zero_gp_mask & (1u << sr)) != 0u) {
                    mi->ops[0] = mop_preg_use(A64_XZR);
                }
            }

            bool mov_src_zero = (mi->op == MI_A64_MOV_RR &&
                                 (mi->width == 4u || mi->width == 8u) &&
                                 mi->op_count >= 2u && mi->ops[1].kind == MOP_PREG &&
                                 !a64_is_fp_preg(mi->ops[1].u.preg) &&
                                 mi->ops[1].u.preg < 29u &&
                                 (zero_gp_mask & (1u << mi->ops[1].u.preg)) != 0u);
            if (mi->is_call || mi->op == MI_A64_BL || mi->op == MI_A64_BLR ||
                mi->op == MI_A64_TLS_ADDR) {
                zero_gp_mask = 0u;
                continue;
            }
            if (mi->op == MI_A64_ATOMIC_RMW || mi->op == MI_A64_ATOMIC_CAS ||
                mi->op == MI_A64_SWITCH_TBL ||
                (mi->op == MI_A64_MOV_SP && (mi->aux_id == 2u || mi->aux_id == 3u))) {
                zero_gp_mask &= ~((1u << 16u) | (1u << 17u));
            }
            for (uint8_t oi = 0u; oi < mi->op_count; ++oi) {
                if (mi->ops[oi].kind == MOP_PREG && mi->ops[oi].is_def &&
                    !a64_is_fp_preg(mi->ops[oi].u.preg) && mi->ops[oi].u.preg < 29u) {
                    zero_gp_mask &= ~(1u << mi->ops[oi].u.preg);
                }
            }
            if (mi->op == MI_A64_MOVZ && mi->op_count >= 2u &&
                mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_IMM &&
                mi->ops[1].u.imm == 0 && mi->ops[0].u.preg < 29u &&
                mi->ops[0].u.preg != 18u) {
                zero_gp_mask |= (1u << mi->ops[0].u.preg);
            } else if (mov_src_zero && mi->ops[0].kind == MOP_PREG &&
                       !a64_is_fp_preg(mi->ops[0].u.preg) &&
                       mi->ops[0].u.preg < 29u && mi->ops[0].u.preg != 18u) {
                zero_gp_mask |= (1u << mi->ops[0].u.preg);
            } else if (mi->op == MI_A64_EOR_RR && mi->aux_id == 0u && mi->aux_width == 0u &&
                       (mi->width == 4u || mi->width == 8u) && mi->op_count >= 3u &&
                       mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_PREG &&
                       mi->ops[2].kind == MOP_PREG &&
                       mi->ops[1].u.preg == mi->ops[2].u.preg &&
                       mi->ops[0].u.preg < 29u && mi->ops[0].u.preg != 18u) {
                zero_gp_mask |= (1u << mi->ops[0].u.preg);
            }
        }

        /* 4. Windowed ldp/stp pairing (scan forward up to k <= j + 10u),
         *    plus FP ldp register-rename pairing via untouched RA FP scratches d29..d31. */
        uint32_t orig_used_fp = 0u;
        for (uint32_t j = 0u; j < len; ++j) {
            const MInst *mi_fp = &insts[j];
            for (uint8_t oi = 0u; oi < mi_fp->op_count; ++oi) {
                if (mi_fp->ops[oi].kind == MOP_PREG && a64_is_fp_preg(mi_fp->ops[oi].u.preg)) {
                    orig_used_fp |= (1u << a64_reg_num(mi_fp->ops[oi].u.preg));
                }
            }
        }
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
            /* Never pair loads into XZR/SP or loads that overwrite their own base register. */
            if (is_ld && (r0 == base || r0 == A64_XZR)) continue;

            uint32_t max_k = (j + 10u < len) ? (j + 10u) : (len - 1u);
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
                    bool off_ok = adj && (base_off % step) == 0 &&
                                  (base_off / step) >= -64 && (base_off / step) <= 63;

                    /* FP ldp register-rename pairing:
                     * `ldr dA, [base, #o0]; <uses dA>; ldr dA, [base, #o0+8]` ->
                     * `ldp dA, dT, [base, #o0]; <uses dA>; <renamed uses of dT>`
                     * using an untouched RA FP scratch dT in {d29, d30, d31} when dA is
                     * definitively redefined or dead before block exit. */
                    if (off_ok && is_ld && is_fp && r0 == r1 && k <= j + 5u) {
                        bool span_ok = true;
                        bool span_rd_r0 = false;
                        for (uint32_t m = j + 1u; m < k; ++m) {
                            const MInst *mid = &insts[m];
                            if (mid->op == MI_NOP) continue;
                            bool mid_bar = mid->is_call || mid->is_volatile;
                            bool mid_store = false;
                            MPReg mid_base = MREG_NONE;
                            int64_t mid_off = 0, mid_w = 0;
                            switch ((unsigned)mid->op) {
                                case MI_A64_LDR: case MI_A64_STR:
                                    if (mid->aux_id == 0u && mid->addr_mode == MADDR_OFFSET &&
                                        mid->op_count >= 3u && mid->ops[1].kind == MOP_PREG &&
                                        mid->ops[2].kind == MOP_IMM) {
                                        mid_store = (mid->op == MI_A64_STR);
                                        mid_base = mid->ops[1].u.preg;
                                        mid_off = mid->ops[2].u.imm;
                                        mid_w = (int64_t)mid->width;
                                    } else {
                                        mid_bar = true;
                                    }
                                    break;
                                case MI_A64_LDP: case MI_A64_STP:
                                    if (mid->addr_mode == MADDR_OFFSET && mid->op_count >= 4u &&
                                        mid->ops[2].kind == MOP_PREG && mid->ops[3].kind == MOP_IMM) {
                                        mid_store = (mid->op == MI_A64_STP);
                                        mid_base = mid->ops[2].u.preg;
                                        mid_off = mid->ops[3].u.imm;
                                        mid_w = (int64_t)mid->width * 2;
                                    } else {
                                        mid_bar = true;
                                    }
                                    break;
                                case MI_A64_LDR_REG: case MI_A64_STR_REG:
                                case MI_A64_LDAR: case MI_A64_STLR: case MI_A64_DMB:
                                case MI_A64_ATOMIC_RMW: case MI_A64_ATOMIC_CAS:
                                case MI_A64_MOV_SP: case MI_A64_TLS_ADDR:
                                case MI_A64_B: case MI_A64_BCOND:
                                case MI_A64_CBZ: case MI_A64_CBNZ:
                                case MI_A64_TBZ: case MI_A64_TBNZ:
                                case MI_A64_BL: case MI_A64_BLR:
                                case MI_A64_SWITCH_TBL: case MI_A64_RET:
                                case MI_A64_TAIL_B: case MI_A64_TAIL_BR:
                                case MI_A64_UDF:
                                    mid_bar = true;
                                    break;
                                case MI_A64_SYM_ADDR:
                                    if (mid->op_count >= 2u && mid->ops[1].kind == MOP_SYM &&
                                        mid->ops[1].u.sym.use_got) {
                                        mid_bar = true;
                                    }
                                    break;
                                default:
                                    break;
                            }
                            if (mid_bar) { span_ok = false; break; }
                            if (mid_store && !a64_mem_disjoint(&priv_slots, fixed_sp_frame,
                                                               mid_base, mid_off, mid_w,
                                                               base, o1, step)) {
                                span_ok = false;
                                break;
                            }
                            for (uint8_t oi = 0u; oi < mid->op_count; ++oi) {
                                if (mid->ops[oi].kind != MOP_PREG) continue;
                                MPReg p = mid->ops[oi].u.preg;
                                if ((p == base || p == A64_SP) && mid->ops[oi].is_def) {
                                    span_ok = false;
                                    break;
                                }
                                if (p == r0) {
                                    if (mid->ops[oi].is_def) { span_ok = false; break; }
                                    if (mid->ops[oi].is_use) span_rd_r0 = true;
                                }
                            }
                            if (!span_ok) break;
                        }
                        if (span_ok && span_rd_r0) {
                            /* Find definitive death/redefinition of r0 after k in this block. */
                            bool rename_ok = false;
                            uint32_t end_idx = k;
                            bool end_inclusive = false;
                            for (uint32_t p = k + 1u; p < len; ++p) {
                                const MInst *np = &insts[p];
                                if (np->op == MI_NOP) continue;
                                if (np->op == MI_A64_MOV_SP && np->aux_id == 1u) continue;
                                if (np->op == MI_A64_RET) {
                                    bool used_ret = false;
                                    for (uint8_t oi = 0u; oi < np->op_count; ++oi) {
                                        if (np->ops[oi].kind == MOP_PREG && np->ops[oi].is_use &&
                                            np->ops[oi].u.preg == r0) {
                                            used_ret = true;
                                            break;
                                        }
                                    }
                                    if (!used_ret && (a64_ret_dead_mask & (UINT64_C(1) << r0)) != 0u) {
                                        rename_ok = true;
                                        end_idx = p;
                                        end_inclusive = false;
                                    }
                                    break;
                                }
                                if (np->op == MI_A64_B && np->op_count == 1u &&
                                    np->ops[0].kind == MOP_BLOCK &&
                                    (np->ops[0].u.block_id == shared_epi_eager_blk ||
                                     np->ops[0].u.block_id == shared_epi_lazy_blk)) {
                                    if ((a64_ret_dead_mask & (UINT64_C(1) << r0)) != 0u) {
                                        rename_ok = true;
                                        end_idx = p;
                                        end_inclusive = false;
                                    }
                                    break;
                                }
                                if (np->is_call || np->is_volatile ||
                                    np->op == MI_A64_B || np->op == MI_A64_BCOND ||
                                    np->op == MI_A64_CBZ || np->op == MI_A64_CBNZ ||
                                    np->op == MI_A64_TBZ || np->op == MI_A64_TBNZ ||
                                    np->op == MI_A64_BL || np->op == MI_A64_BLR ||
                                    np->op == MI_A64_TAIL_B || np->op == MI_A64_TAIL_BR ||
                                    np->op == MI_A64_SWITCH_TBL || np->op == MI_A64_ATOMIC_RMW ||
                                    np->op == MI_A64_ATOMIC_CAS || np->op == MI_A64_MOV_SP ||
                                    np->op == MI_A64_TLS_ADDR || np->op == MI_A64_UDF) {
                                    if (!np->is_volatile &&
                                        ((np->op == MI_A64_BL && !a64_bl_is_chkstk(np)) ||
                                         np->op == MI_A64_BLR) &&
                                        (a64_call_dead_mask & (UINT64_C(1) << r0)) != 0u) {
                                        rename_ok = true;
                                        end_idx = p;
                                        end_inclusive = false;
                                    }
                                    break;
                                }
                                bool defs_r0 = false, defuse_r0 = false;
                                for (uint8_t oi = 0u; oi < np->op_count; ++oi) {
                                    if (np->ops[oi].kind == MOP_PREG && np->ops[oi].u.preg == r0) {
                                        if (np->ops[oi].is_def) {
                                            defs_r0 = true;
                                            if (np->ops[oi].is_use) defuse_r0 = true;
                                        }
                                    }
                                }
                                if (defuse_r0) break;
                                if (defs_r0) {
                                    rename_ok = true;
                                    end_idx = p;
                                    end_inclusive = true;
                                    break;
                                }
                            }
                            if (rename_ok) {
                                /* Pick an RA FP scratch d29..d31 untouched originally in block
                                 * and unused across [j, end_idx]. */
                                MPReg free_t = MREG_NONE;
                                for (uint32_t tn = 29u; tn <= 31u; ++tn) {
                                    if ((orig_used_fp & (1u << tn)) != 0u) continue;
                                    MPReg cand = A64_FP(tn);
                                    bool busy_span = false;
                                    uint32_t span_lim = end_inclusive ? end_idx : (end_idx - 1u);
                                    for (uint32_t p = j; p <= span_lim && !busy_span; ++p) {
                                        for (uint8_t oi = 0u; oi < insts[p].op_count; ++oi) {
                                            if (insts[p].ops[oi].kind == MOP_PREG &&
                                                insts[p].ops[oi].u.preg == cand) {
                                                busy_span = true;
                                                break;
                                            }
                                        }
                                    }
                                    if (!busy_span) {
                                        free_t = cand;
                                        break;
                                    }
                                }
                                if (free_t != MREG_NONE) {
                                    MPReg p_lo = (o1 == o0 + step) ? r0 : free_t;
                                    MPReg p_hi = (o1 == o0 + step) ? free_t : r0;
                                    MInst pair = minst_make_4(
                                        MI_A64_LDP, mi.width, mi.loc_idx,
                                        mop_preg_def(p_lo), mop_preg_def(p_hi),
                                        mop_preg_use(base), mop_imm(base_off));
                                    pair.addr_mode = MADDR_OFFSET;
                                    insts[j] = pair;
                                    insts[k].op = MI_NOP;
                                    insts[k].op_count = 0u;
                                    uint32_t ren_lim = end_inclusive ? end_idx : (end_idx - 1u);
                                    for (uint32_t p = k + 1u; p <= ren_lim; ++p) {
                                        MInst *np = &insts[p];
                                        for (uint8_t oi = 0u; oi < np->op_count; ++oi) {
                                            if (np->ops[oi].kind == MOP_PREG &&
                                                np->ops[oi].is_use && !np->ops[oi].is_def &&
                                                np->ops[oi].u.preg == r0) {
                                                np->ops[oi].u.preg = free_t;
                                            }
                                        }
                                    }
                                    break;
                                }
                            }
                        }
                    }

                    bool reg_ok = !is_ld || (r0 != r1 && r1 != A64_XZR);
                    if (off_ok && reg_ok) {
                        /* Verify soundness across intervening instructions m in (j, k). */
                        bool can_hoist_k = true;
                        bool can_sink_j  = true;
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
                                case MI_A64_TBZ: case MI_A64_TBNZ:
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
                            bool rd_r0 = false, wr_r0 = false;
                            bool rd_r1 = false, wr_r1 = false;
                            bool wr_base = false;
                            for (uint8_t oi = 0u; oi < mid->op_count; ++oi) {
                                if (mid->ops[oi].kind != MOP_PREG) continue;
                                MPReg p = mid->ops[oi].u.preg;
                                if (p == A64_SP && mid->ops[oi].is_def) mid_barrier = true;
                                if (p == base && mid->ops[oi].is_def) wr_base = true;
                                if (p == r0 && !(!is_ld && r0 == A64_XZR)) {
                                    if (mid->ops[oi].is_use) rd_r0 = true;
                                    if (mid->ops[oi].is_def) wr_r0 = true;
                                }
                                if (p == r1 && !(!is_ld && r1 == A64_XZR)) {
                                    if (mid->ops[oi].is_use) rd_r1 = true;
                                    if (mid->ops[oi].is_def) wr_r1 = true;
                                }
                            }
                            if (mid_barrier || wr_base) {
                                can_hoist_k = false;
                                can_sink_j  = false;
                                break;
                            }
                            if (is_ld) {
                                /* Hoisting load k to j: mid must not read/write r1, nor store to [base, o1]. */
                                if (rd_r1 || wr_r1) can_hoist_k = false;
                                if (mid_mem && mid_store) {
                                    if (!a64_mem_disjoint(&priv_slots, fixed_sp_frame,
                                                          mid_base, mid_off, mid_w,
                                                          base, o1, step)) {
                                        can_hoist_k = false;
                                    }
                                }
                                /* Sinking load j to k: mid must not read/write r0, nor store to [base, o0]. */
                                if (rd_r0 || wr_r0) can_sink_j = false;
                                if (mid_mem && mid_store) {
                                    if (!a64_mem_disjoint(&priv_slots, fixed_sp_frame,
                                                          mid_base, mid_off, mid_w,
                                                          base, o0, step)) {
                                        can_sink_j = false;
                                    }
                                }
                            } else {
                                /* Sinking store j to k: mid must not overwrite r0, nor touch [base, o0]. */
                                if (wr_r0) can_sink_j = false;
                                if (mid_mem) {
                                    if (!a64_mem_disjoint(&priv_slots, fixed_sp_frame,
                                                          mid_base, mid_off, mid_w,
                                                          base, o0, step)) {
                                        can_sink_j = false;
                                    }
                                }
                                /* Hoisting store k to j: mid must not overwrite r1, nor touch [base, o1]. */
                                if (wr_r1) can_hoist_k = false;
                                if (mid_mem) {
                                    if (!a64_mem_disjoint(&priv_slots, fixed_sp_frame,
                                                          mid_base, mid_off, mid_w,
                                                          base, o1, step)) {
                                        can_hoist_k = false;
                                    }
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
                            bool place_at_k = is_ld ? !can_hoist_k : can_sink_j;
                            if (place_at_k) {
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

                /* Early-stop scan if insts[k] is a hard barrier or modifies `base` / `sp`. */
                if (nx->is_call || nx->is_volatile ||
                    nx->op == MI_A64_B || nx->op == MI_A64_BCOND ||
                    nx->op == MI_A64_CBZ || nx->op == MI_A64_CBNZ ||
                    nx->op == MI_A64_TBZ || nx->op == MI_A64_TBNZ ||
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
                        (nx->ops[oi].u.preg == base || nx->ops[oi].u.preg == A64_SP)) {
                        clob_base = true;
                        break;
                    }
                }
                if (clob_base) break;
            }
        }

        /* 5a-1. Producer-to-copy retargeting (32-bit & 64-bit GP):
         *   `op rd, ...; mov rdst, rd` -> `op rdst, ...` when rd is dead after the mov
         *   (e.g. `mov w1, #1; mov w0, w1; ret` -> `mov w0, #1; ret`). */
        for (uint32_t j = 0u; j + 1u < len; ++j) {
            MInst *m0 = &insts[j];
            if (m0->op == MI_NOP) continue;
            uint32_t nj = j + 1u;
            while (nj < len && insts[nj].op == MI_NOP) nj++;
            if (nj >= len) continue;
            MInst *m1 = &insts[nj];
            if (m1->op != MI_A64_MOV_RR || (m1->width != 4u && m1->width != 8u) ||
                m1->op_count != 2u || m1->ops[0].kind != MOP_PREG || m1->ops[1].kind != MOP_PREG) {
                continue;
            }
            MPReg rdst = m1->ops[0].u.preg;
            MPReg rd   = m1->ops[1].u.preg;
            if (rdst == rd || rdst >= 29u || rd >= 29u || rdst == 18u || rd == 18u) continue;
            if (m0->op_count == 0u || m0->ops[0].kind != MOP_PREG ||
                !m0->ops[0].is_def || m0->ops[0].is_use || m0->ops[0].u.preg != rd) {
                continue;
            }
            bool m0_ok = false;
            if (a64_post_ra_is_pure(m0)) {
                m0_ok = (m0->width == m1->width);
            } else if (m0->op == MI_A64_LDR && !m0->is_signed && !m0->is_volatile &&
                       m0->aux_id == 0u && m0->addr_mode == MADDR_OFFSET &&
                       m0->op_count == 3u &&
                       ((m1->width == 4u && (m0->width == 1u || m0->width == 2u || m0->width == 4u)) ||
                        (m1->width == 8u && m0->width == 8u))) {
                m0_ok = true;
            }
            if (!m0_ok) continue;
            if (!a64_reg_dead_after(insts, len, nj, rd, a64_ret_dead_mask, a64_call_dead_mask,
                                    a64_scratch_mask, shared_epi_eager_blk, shared_epi_lazy_blk)) {
                continue;
            }
            m0->ops[0].u.preg = rdst;
            m1->op = MI_NOP;
            m1->op_count = 0u;
        }

        /* 5a-2. Next-instruction 32-bit & 64-bit GP copy forwarding when dst is dead after consumer
         *   (e.g. `mov w4, w3; cmp w2, w4` -> `cmp w2, w3`, preserving 32-bit zero-ext soundness). */
        for (uint32_t j = 0u; j + 1u < len; ++j) {
            MInst *m0 = &insts[j];
            if (m0->op != MI_A64_MOV_RR || (m0->width != 4u && m0->width != 8u) ||
                m0->op_count != 2u || m0->ops[0].kind != MOP_PREG || m0->ops[1].kind != MOP_PREG) {
                continue;
            }
            MPReg rd = m0->ops[0].u.preg;
            MPReg rs = m0->ops[1].u.preg;
            if (rd == rs || rd >= 29u || rs >= 29u || rd == 18u || rs == 18u) continue;
            uint32_t nj = j + 1u;
            while (nj < len && insts[nj].op == MI_NOP) nj++;
            if (nj >= len) continue;
            MInst *m1 = &insts[nj];
            if (m1->is_call || m1->is_volatile ||
                m1->op == MI_A64_BL || m1->op == MI_A64_BLR ||
                m1->op == MI_A64_RET || m1->op == MI_A64_TAIL_B || m1->op == MI_A64_TAIL_BR ||
                m1->op == MI_A64_SWITCH_TBL || m1->op == MI_A64_ATOMIC_RMW ||
                m1->op == MI_A64_ATOMIC_CAS || m1->op == MI_A64_MOV_SP ||
                m1->op == MI_A64_TLS_ADDR || m1->op == MI_A64_UDF) {
                continue;
            }
            bool m1_uses_rd = false, m1_defs_rd = false, m1_defuse_rd = false;
            bool m1_width_ok = true;
            for (uint8_t oi = 0u; oi < m1->op_count; ++oi) {
                if (m1->ops[oi].kind == MOP_PREG && m1->ops[oi].u.preg == rd) {
                    if (m1->ops[oi].is_use) {
                        m1_uses_rd = true;
                        if (m0->width == 4u && !a64_op_reads_only_low32(m1, oi)) {
                            m1_width_ok = false;
                        }
                    }
                    if (m1->ops[oi].is_def) m1_defs_rd = true;
                    if (m1->ops[oi].is_use && m1->ops[oi].is_def) m1_defuse_rd = true;
                }
            }
            if (!m1_uses_rd || m1_defuse_rd || !m1_width_ok) continue;
            bool m1_is_branch = (m1->op == MI_A64_B || m1->op == MI_A64_BCOND ||
                                 m1->op == MI_A64_CBZ || m1->op == MI_A64_CBNZ ||
                                 m1->op == MI_A64_TBZ || m1->op == MI_A64_TBNZ);
            bool rd_dead_after = m1_defs_rd ||
                (m1_is_branch
                 ? ((a64_scratch_mask & (UINT64_C(1) << rd)) != 0u)
                 : a64_reg_dead_after(insts, len, nj, rd, a64_ret_dead_mask, a64_call_dead_mask,
                                      a64_scratch_mask, shared_epi_eager_blk, shared_epi_lazy_blk));
            if (!rd_dead_after) continue;
            for (uint8_t oi = 0u; oi < m1->op_count; ++oi) {
                if (m1->ops[oi].kind == MOP_PREG && m1->ops[oi].is_use &&
                    !m1->ops[oi].is_def && m1->ops[oi].u.preg == rd) {
                    m1->ops[oi].u.preg = rs;
                }
            }
            m0->op = MI_NOP;
            m0->op_count = 0u;
        }

        /* 5b. Redundant identical compare elimination within a basic block. */
        {
            bool have_cmp = false;
            MInst last_cmp;
            memset(&last_cmp, 0, sizeof(last_cmp));
            for (uint32_t j = 0u; j < len; ++j) {
                MInst *mi = &insts[j];
                if (mi->op == MI_NOP) continue;
                if (mi->op == MI_A64_CMP_RR || mi->op == MI_A64_CMP_RI ||
                    mi->op == MI_A64_CMP_SXTW || mi->op == MI_A64_CMP_ASR63 ||
                    mi->op == MI_A64_FCMP) {
                    bool same = false;
                    if (have_cmp && mi->op == last_cmp.op && mi->width == last_cmp.width &&
                        mi->op_count == last_cmp.op_count && mi->op_count == 2u &&
                        mi->ops[0].kind == MOP_PREG && last_cmp.ops[0].kind == MOP_PREG &&
                        mi->ops[0].u.preg == last_cmp.ops[0].u.preg) {
                        if (mi->op == MI_A64_CMP_RI) {
                            same = (mi->ops[1].kind == MOP_IMM && last_cmp.ops[1].kind == MOP_IMM &&
                                    mi->ops[1].u.imm == last_cmp.ops[1].u.imm);
                        } else {
                            same = (mi->ops[1].kind == MOP_PREG && last_cmp.ops[1].kind == MOP_PREG &&
                                    mi->ops[1].u.preg == last_cmp.ops[1].u.preg);
                        }
                    }
                    if (same) {
                        mi->op = MI_NOP;
                        mi->op_count = 0u;
                    } else {
                        have_cmp = true;
                        last_cmp = *mi;
                    }
                    continue;
                }
                if (!have_cmp) continue;
                if (!a64_post_ra_preserves_flags(mi)) {
                    have_cmp = false;
                    continue;
                }
                for (uint8_t oi = 0u; oi < mi->op_count; ++oi) {
                    if (mi->ops[oi].kind != MOP_PREG || !mi->ops[oi].is_def) continue;
                    MPReg d = mi->ops[oi].u.preg;
                    if ((last_cmp.ops[0].kind == MOP_PREG && last_cmp.ops[0].u.preg == d) ||
                        (last_cmp.op_count >= 2u && last_cmp.ops[1].kind == MOP_PREG &&
                         last_cmp.ops[1].u.preg == d)) {
                        have_cmp = false;
                        break;
                    }
                }
            }
        }

        /* 5c. Same-block dead pure-def elimination (O(M) backward pass).
         *     Marks non-return caller-saved GP/FP regs dead at RET & shared-epilogue branches,
         *     non-arg caller-saved regs (x9..x17, v16..v31) dead before normal calls, and
         *     RA scratches (x15..x17, v29..v31) dead at other exits/branches.
         *     Never touches x18 (Darwin reserved), x29 (FP), x30 (LR), sp, or flag-setters. */
        uint64_t dead_mask = a64_scratch_mask;
        for (uint32_t j = len; j-- > 0u; ) {
            MInst *ins = &insts[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_A64_MOV_SP && ins->aux_id == 1u) {
                /* Epilogue `mov sp, x29` only reads x29; preserve dead caller-saved mask across it. */
                if (ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG &&
                    ins->ops[0].is_use && ins->ops[0].u.preg < 64u) {
                    dead_mask &= ~(UINT64_C(1) << ins->ops[0].u.preg);
                }
                continue;
            }
            if (ins->is_call || ins->is_volatile ||
                ins->op == MI_A64_B || ins->op == MI_A64_BCOND ||
                ins->op == MI_A64_CBZ || ins->op == MI_A64_CBNZ ||
                ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ ||
                ins->op == MI_A64_BL || ins->op == MI_A64_BLR ||
                ins->op == MI_A64_RET || ins->op == MI_A64_TAIL_B ||
                ins->op == MI_A64_TAIL_BR || ins->op == MI_A64_SWITCH_TBL ||
                ins->op == MI_A64_ATOMIC_RMW || ins->op == MI_A64_ATOMIC_CAS ||
                ins->op == MI_A64_MOV_SP || ins->op == MI_A64_TLS_ADDR ||
                ins->op == MI_A64_UDF) {
                if (ins->is_volatile) {
                    dead_mask = 0u;
                } else if (ins->op == MI_A64_RET) {
                    dead_mask = a64_ret_dead_mask;
                } else if (ins->op == MI_A64_B && ins->op_count == 1u &&
                           ins->ops[0].kind == MOP_BLOCK &&
                           (ins->ops[0].u.block_id == shared_epi_eager_blk ||
                            ins->ops[0].u.block_id == shared_epi_lazy_blk)) {
                    dead_mask = a64_ret_dead_mask;
                } else if ((ins->op == MI_A64_BL && !a64_bl_is_chkstk(ins)) ||
                           ins->op == MI_A64_BLR ||
                           ins->op == MI_A64_TAIL_B || ins->op == MI_A64_TAIL_BR) {
                    dead_mask = a64_call_dead_mask;
                } else if (ins->op == MI_A64_B || ins->op == MI_A64_BCOND ||
                           ins->op == MI_A64_CBZ || ins->op == MI_A64_CBNZ ||
                           ins->op == MI_A64_TBZ || ins->op == MI_A64_TBNZ ||
                           ins->op == MI_A64_SWITCH_TBL) {
                    dead_mask = a64_scratch_mask;
                } else {
                    dead_mask = 0u;
                }
                if (dead_mask != 0u) {
                    for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
                        if (ins->ops[oi].kind == MOP_PREG && ins->ops[oi].is_use &&
                            ins->ops[oi].u.preg < 64u) {
                            dead_mask &= ~(UINT64_C(1) << ins->ops[oi].u.preg);
                        }
                    }
                }
                continue;
            }
            if (a64_post_ra_is_pure(ins)) {
                MPReg dreg = ins->ops[0].u.preg;
                if (dreg < 64u && (dead_mask & (UINT64_C(1) << dreg)) != 0u) {
                    ins->op = MI_NOP;
                    ins->op_count = 0u;
                    continue;
                }
            }
            for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
                if (ins->ops[oi].kind != MOP_PREG || !ins->ops[oi].is_def) continue;
                MPReg r = ins->ops[oi].u.preg;
                if (r < 64u && r != 18u && r != 29u && r != 30u && r != 31u) {
                    dead_mask |= (UINT64_C(1) << r);
                }
            }
            for (uint8_t oi = 0u; oi < ins->op_count; ++oi) {
                if (ins->ops[oi].kind != MOP_PREG || !ins->ops[oi].is_use) continue;
                MPReg r = ins->ops[oi].u.preg;
                if (r < 64u) {
                    dead_mask &= ~(UINT64_C(1) << r);
                }
            }
        }

        w = 0u;
        for (uint32_t j = 0u; j < len; ++j) {
            if (insts[j].op != MI_NOP) insts[w++] = insts[j];
        }
        blk->insts.len = w;
    }
    free(priv_slots.ranges);

    /* Generalized post-RA switch dispatch tail-duplication (BTB specialization). */
    static const PirMirTailDupOps A64_TAIL_DUP_OPS = {
        .op_jmp                = MI_A64_B,
        .op_switch_tbl         = MI_A64_SWITCH_TBL,
        .is_forbidden_disp     = a64_td_forbid_disp,
        .is_forbidden_guard    = a64_td_forbid_guard,
        .is_cond_br            = a64_td_is_cond_br,
        .invert_cond_br        = a64_td_invert_cond_br,
        .max_disp_insts        = 16u,
        .max_guard_insts       = 6u,
        .max_func_cloned_insts = 2400u,
        .allow_cond_br_dup     = true,
        .allow_two_guards      = false,
    };
    pir_mir_tail_dup_switches(mf, &A64_TAIL_DUP_OPS);

    /* Deduplicate identical small trampoline/return blocks (<= 3 insts). */
    a64_tail_merge_trampolines(mf, prologue_blk, has_dbg);

    /* Invert fallthrough & loop-latch double branches (`b.cond L_next; b L_other` ->
     * `b.!cond L_other; b L_next`, and `b.cond L_fwd; b L_back` -> `b.!cond L_back; b L_fwd`)
     * so fallthrough eliminates `b` and hot multi-block loop latches execute 1 branch per iter. */
    {
        uint32_t *blk_redir = NULL;
        bool     *blk_skip  = NULL;
        uint32_t *next_live = NULL;
        pir_asm_build_blk_redir(mf, MI_A64_B, &blk_redir, &blk_skip);
        pir_asm_build_next_live(mf, blk_redir, &next_live);
        uint32_t nblks = mf->blocks.len;
        for (uint32_t b = 0u; b < nblks; ++b) {
            if (blk_skip && blk_skip[b]) continue;
            MBlock *blk = &mf->blocks.data[b];
            uint32_t blen = blk->insts.len;
            if (blen < 2u) continue;
            MInst *br_c = &blk->insts.data[blen - 2u];
            MInst *br_u = &blk->insts.data[blen - 1u];
            uint32_t tgt_idx = 0u;
            if (!a64_td_is_cond_br(br_c, &tgt_idx) ||
                br_u->op != MI_A64_B || br_u->op_count != 1u ||
                br_u->ops[0].kind != MOP_BLOCK) {
                continue;
            }
            uint32_t raw_t = br_c->ops[tgt_idx].u.block_id;
            uint32_t raw_f = br_u->ops[0].u.block_id;
            uint32_t tdst  = (blk_redir && raw_t < nblks) ? blk_redir[raw_t] : raw_t;
            uint32_t fdst  = (blk_redir && raw_f < nblks) ? blk_redir[raw_f] : raw_f;
            if (tdst == fdst) continue;
            uint32_t nl = next_live ? next_live[b] : nblks;
            if (tdst == nl || (fdst != nl && fdst <= b && tdst > b)) {
                a64_td_invert_cond_br(br_c);
                br_c->ops[tgt_idx].u.block_id = raw_f;
                br_u->ops[0].u.block_id       = raw_t;
            }
        }
        free(next_live);
        free(blk_skip);
        free(blk_redir);
    }

    /* Inline trivial <= 2-insn leaf/frame-free `ret` epilogues into <= 6 `b epilogue` sites. */
    a64_tail_dup_trivial_leaf_ret(mf, prologue_blk, a64_ret_dead_mask);

    return true;
}
