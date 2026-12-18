/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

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
#define A64_SW_MPREG_NONE ((MPReg)0xFFu)
#define A64_SW_MAX_B0     32u
#define A64_SW_MAX_EARLY  8u
#define A64_SW_MAX_COPIES 10u
#define A64_SW_MAX_CHAIN  4u

static bool a64_sw_is_cs_gp(MPReg p) {
    return !a64_is_fp_preg(p) && p >= A64_GP(19u) && p <= A64_GP(28u);
}

static bool a64_sw_is_cs_fp(MPReg p) {
    return a64_is_fp_preg(p) && a64_reg_num(p) >= 8u && a64_reg_num(p) <= 15u;
}

static bool a64_sw_is_safe_arg_gp(MPReg p) {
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
        case MI_A64_MVN:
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
        case MI_A64_TST_RR:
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

static bool a64_sw_check_gp_reg(MPReg p, bool is_def, MOpcode op) {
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

static bool a64_sw_check_early_insts(const MBlock *blk, uint32_t count,
                                     const MPReg cs_map[32], const uint8_t cs_map_w[32],
                                     uint32_t *clobbered_gp) {
    for (uint32_t j = 0u; j < count; ++j) {
        const MInst *ins = &blk->insts.data[j];
        if (!a64_sw_inst_allowed(ins, false)) return false;

        /* Pass 1: validate all register uses before recording defs of this inst. */
        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            const MOperand *op = &ins->ops[k];
            if (op->kind != MOP_PREG || !op->is_use) continue;
            MPReg p = op->u.preg;
            if (a64_is_fp_preg(p)) {
                if (a64_sw_is_cs_fp(p)) return false;
                continue;
            }
            if (!a64_sw_check_gp_reg(p, false, ins->op)) return false;
            if (a64_sw_is_cs_gp(p)) {
                uint32_t r = a64_reg_num(p);
                if (cs_map[r] == A64_SW_MPREG_NONE) return false;
                uint32_t sr = a64_reg_num(cs_map[r]);
                if ((*clobbered_gp & (1u << sr)) != 0u) return false;
                if (cs_map_w[r] == 4u && a64_sw_op_needs_64(ins, k)) return false;
            }
        }
        /* Pass 2: validate all register defs and track clobbered caller-saved GP regs. */
        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            const MOperand *op = &ins->ops[k];
            if (op->kind != MOP_PREG || !op->is_def) continue;
            MPReg p = op->u.preg;
            if (a64_is_fp_preg(p)) {
                if (a64_sw_is_cs_fp(p)) return false;
                continue;
            }
            if (a64_sw_is_cs_gp(p) || !a64_sw_check_gp_reg(p, true, ins->op)) return false;
            uint32_t r = a64_reg_num(p);
            if (r < 32u) *clobbered_gp |= (1u << r);
        }
    }
    return true;
}

static bool a64_sw_is_early_term(const MInst *ins) {
    return (ins->op == MI_A64_RET || ins->op == MI_A64_TAIL_B) && !ins->is_volatile;
}

static bool a64_sw_check_early_blk(const MFunc *mf, uint32_t cand_id,
                                   const MPReg cs_map[32], const uint8_t cs_map_w[32],
                                   uint32_t *out_hop2) {
    *out_hop2 = UINT32_MAX;
    const MBlock *eb = &mf->blocks.data[cand_id];
    uint32_t elen = eb->insts.len;
    if (elen == 0u || elen > A64_SW_MAX_EARLY) return false;

    uint32_t clobbered_gp = 0u;
    const MInst *last = &eb->insts.data[elen - 1u];
    if (a64_sw_is_early_term(last)) {
        return a64_sw_check_early_insts(eb, elen - 1u, cs_map, cs_map_w, &clobbered_gp);
    }
    /* Allow a 1-hop edge-split block (`MI_COPY...; b ret_blk`) jumping to a leaf RET/TAIL_B block. */
    if (last->op == MI_A64_B && last->op_count == 1u && last->ops[0].kind == MOP_BLOCK) {
        uint32_t nxt = last->ops[0].u.block_id;
        if (nxt == 0u || nxt == cand_id || nxt >= mf->blocks.len) return false;
        const MBlock *eb2 = &mf->blocks.data[nxt];
        uint32_t elen2 = eb2->insts.len;
        if (elen2 == 0u || (elen - 1u) + elen2 > A64_SW_MAX_EARLY) return false;
        if (!a64_sw_is_early_term(&eb2->insts.data[elen2 - 1u])) return false;
        if (!a64_sw_check_early_insts(eb, elen - 1u, cs_map, cs_map_w, &clobbered_gp)) return false;
        if (!a64_sw_check_early_insts(eb2, elen2 - 1u, cs_map, cs_map_w, &clobbered_gp)) return false;
        *out_hop2 = nxt;
        return true;
    }
    return false;
}

static void a64_sw_rewrite_inst(MInst *ins, const MPReg cs_map[32]) {
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use &&
            a64_sw_is_cs_gp(ins->ops[k].u.preg)) {
            MPReg mapped = cs_map[a64_reg_num(ins->ops[k].u.preg)];
            if (mapped != A64_SW_MPREG_NONE) {
                ins->ops[k].u.preg = mapped;
            }
        }
    }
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

    uint32_t old_n = mf->blocks.len;
    uint32_t *pred_cnt = (uint32_t *)calloc((size_t)old_n, sizeof(uint32_t));
    if (!pred_cnt) return false;

    /* Count incoming edges per block and reject functions with table-unwind / EH metadata. */
    for (uint32_t b = 0u; b < old_n; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (((ins->op == MI_A64_BL || ins->op == MI_A64_BLR) && ins->aux_id != 0u) ||
                (ins->op == MI_A64_SYM_ADDR && ins->op_count >= 2u &&
                 ins->ops[1].kind == MOP_SYM && ins->ops[1].u.sym.name &&
                 strncmp(ins->ops[1].u.sym.name, "__pir_lsda_", 11) == 0)) {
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
            bool has_uncond_term = false;
            if (blk->insts.len > 0u) {
                MOpcode lop = blk->insts.data[blk->insts.len - 1u].op;
                has_uncond_term = (lop == MI_A64_B || lop == MI_A64_RET ||
                                   lop == MI_A64_TAIL_B || lop == MI_A64_TAIL_BR ||
                                   lop == MI_A64_SWITCH_TBL || lop == MI_A64_UDF);
            }
            if (!has_uncond_term) pred_cnt[b + 1u]++;
        }
    }
    for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
        const MJTable *tbl = &mf->jtables.data[jt];
        for (uint32_t k = 0u; k < tbl->num_entries; ++k) {
            if (tbl->targets[k] < old_n) pred_cnt[tbl->targets[k]]++;
        }
    }
    if (pred_cnt[0] != 0u) {
        free(pred_cnt);
        return false;
    }

    MPReg   cs_map[32];
    uint8_t cs_map_w[32];
    for (uint32_t r = 0u; r < 32u; ++r) {
        cs_map[r] = A64_SW_MPREG_NONE;
        cs_map_w[r] = 0u;
    }
    MInst    def_copies[A64_SW_MAX_COPIES];
    uint32_t n_def_copies = 0u;
    uint32_t written_gp = 0u;
    uint32_t src_gp     = 0u;

    uint32_t g_orig[A64_SW_MAX_CHAIN];
    uint32_t e_orig[A64_SW_MAX_CHAIN];
    uint32_t e_hop2[A64_SW_MAX_CHAIN];
    bool     e_is_true[A64_SW_MAX_CHAIN];
    bool     g_is_def_copy[A64_SW_MAX_CHAIN][A64_SW_MAX_B0];
    uint32_t n_chain = 0u;
    uint32_t slow_orig = 0u;
    uint32_t cur_blk = 0u;

    while (n_chain < A64_SW_MAX_CHAIN) {
        const MBlock *gb = &mf->blocks.data[cur_blk];
        uint32_t len = gb->insts.len;
        if (len < 2u || len > A64_SW_MAX_B0) break;

        const MInst *br_c = &gb->insts.data[len - 2u];
        const MInst *br_u = &gb->insts.data[len - 1u];
        if ((br_c->op != MI_A64_BCOND && br_c->op != MI_A64_CBZ && br_c->op != MI_A64_CBNZ) ||
            br_c->op_count != 2u || br_c->ops[1].kind != MOP_BLOCK ||
            br_u->op != MI_A64_B || br_u->op_count != 1u || br_u->ops[0].kind != MOP_BLOCK) {
            break;
        }
        uint32_t t_blk = br_c->ops[1].u.block_id;
        uint32_t f_blk = br_u->ops[0].u.block_id;
        if (t_blk == 0u || f_blk == 0u || t_blk == f_blk ||
            t_blk == cur_blk || f_blk == cur_blk ||
            t_blk >= old_n || f_blk >= old_n) {
            break;
        }
        bool clash = false;
        for (uint32_t p = 0u; p < n_chain; ++p) {
            if (t_blk == g_orig[p] || f_blk == g_orig[p]) { clash = true; break; }
        }
        if (clash) break;

        /* Speculatively validate this guard block so we can stop cleanly if step >= 1 fails. */
        MPReg    t_cs_map[32];
        uint8_t  t_cs_map_w[32];
        MInst    t_def_copies[A64_SW_MAX_COPIES];
        bool     t_is_def_copy[A64_SW_MAX_B0];
        memcpy(t_cs_map, cs_map, sizeof(t_cs_map));
        memcpy(t_cs_map_w, cs_map_w, sizeof(t_cs_map_w));
        memcpy(t_def_copies, def_copies, sizeof(t_def_copies));
        memset(t_is_def_copy, 0, sizeof(t_is_def_copy));
        uint32_t t_n_def_copies = n_def_copies;
        uint32_t t_written_gp   = written_gp;
        uint32_t t_src_gp       = src_gp;

        bool blk_ok = true;
        for (uint32_t j = 0u; j + 1u < len && blk_ok; ++j) {
            const MInst *ins = &gb->insts.data[j];
            bool is_last_br = (j + 2u == len);
            if (!a64_sw_inst_allowed(ins, is_last_br)) { blk_ok = false; break; }

            if (!is_last_br && (ins->op == MI_COPY || ins->op == MI_A64_MOV_RR) &&
                (ins->width == 4u || ins->width == 8u) && ins->op_count == 2u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                a64_sw_is_cs_gp(ins->ops[0].u.preg)) {
                MPReg d = ins->ops[0].u.preg;
                MPReg s = ins->ops[1].u.preg;
                uint32_t dn = a64_reg_num(d);
                uint32_t sn = a64_reg_num(s);
                if (!a64_sw_is_safe_arg_gp(s) || t_cs_map[dn] != A64_SW_MPREG_NONE ||
                    (t_written_gp & (1u << sn)) != 0u || t_n_def_copies >= A64_SW_MAX_COPIES) {
                    blk_ok = false;
                    break;
                }
                t_cs_map[dn]      = s;
                t_cs_map_w[dn]    = ins->width;
                t_is_def_copy[j]  = true;
                t_src_gp         |= (1u << sn);
                t_def_copies[t_n_def_copies++] = *ins;
                continue;
            }

            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                const MOperand *op = &ins->ops[k];
                if (op->kind != MOP_PREG) continue;
                MPReg p = op->u.preg;
                if (a64_is_fp_preg(p)) {
                    if (a64_sw_is_cs_fp(p)) { blk_ok = false; break; }
                    continue;
                }
                if (!a64_sw_check_gp_reg(p, op->is_def, ins->op)) { blk_ok = false; break; }
                uint32_t r = a64_reg_num(p);
                if (op->is_def) {
                    if (a64_sw_is_cs_gp(p)) { blk_ok = false; break; }
                    if (r < 32u && (t_src_gp & (1u << r)) != 0u) { blk_ok = false; break; }
                    if (r < 32u) t_written_gp |= (1u << r);
                }
                if (op->is_use && a64_sw_is_cs_gp(p)) {
                    if (t_cs_map[r] == A64_SW_MPREG_NONE) { blk_ok = false; break; }
                    if (t_cs_map_w[r] == 4u && a64_sw_op_needs_64(ins, k)) { blk_ok = false; break; }
                }
            }
        }
        if (!blk_ok || (t_written_gp & t_src_gp) != 0u) break;

        uint32_t step_early = 0u, step_next = 0u, step_hop2 = UINT32_MAX;
        bool step_early_true = false;
        if (a64_sw_check_early_blk(mf, t_blk, t_cs_map, t_cs_map_w, &step_hop2)) {
            step_early      = t_blk;
            step_next       = f_blk;
            step_early_true = true;
        } else if (a64_sw_check_early_blk(mf, f_blk, t_cs_map, t_cs_map_w, &step_hop2)) {
            step_early      = f_blk;
            step_next       = t_blk;
            step_early_true = false;
        } else {
            break;
        }

        /* Commit this guard block into the shrink-wrap chain. */
        memcpy(cs_map, t_cs_map, sizeof(cs_map));
        memcpy(cs_map_w, t_cs_map_w, sizeof(cs_map_w));
        memcpy(def_copies, t_def_copies, sizeof(def_copies));
        n_def_copies = t_n_def_copies;
        written_gp   = t_written_gp;
        src_gp       = t_src_gp;

        g_orig[n_chain]    = cur_blk;
        e_orig[n_chain]    = step_early;
        e_hop2[n_chain]    = step_hop2;
        e_is_true[n_chain] = step_early_true;
        memcpy(g_is_def_copy[n_chain], t_is_def_copy, sizeof(t_is_def_copy));
        n_chain++;
        slow_orig = step_next;

        /* Only continue chaining if step_next has a single predecessor (cur_blk). */
        if (pred_cnt[step_next] != 1u) break;
        bool seen = false;
        for (uint32_t p = 0u; p < n_chain; ++p) {
            if (step_next == g_orig[p] || step_next == e_orig[p] || step_next == e_hop2[p]) {
                seen = true;
                break;
            }
        }
        if (seen) break;
        cur_blk = step_next;
    }

    free(pred_cnt);
    if (n_chain == 0u) return false;

    /* Layout after transformation (shift = 2 * n_chain):
     *   blocks 0 .. n_chain-1:           rewritten guard chain G[0..n_chain-1]
     *   blocks n_chain .. 2*n_chain-1:   cloned early-return blocks (NO epilogue)
     *   block  2*n_chain:                sw_prologue (prologue + def_copies + b slow_orig)
     *   blocks 2*n_chain+1 .. old_n+2*n_chain-1: original blocks 1..old_n-1
     */
    uint32_t shift          = 2u * n_chain;
    uint32_t first_early    = n_chain;
    uint32_t prologue_blk   = 2u * n_chain;

    MInstVec g_new[A64_SW_MAX_CHAIN];
    MInstVec e_new[A64_SW_MAX_CHAIN];
    memset(g_new, 0, sizeof(g_new));
    memset(e_new, 0, sizeof(e_new));

    for (uint32_t i = 0u; i < n_chain; ++i) {
        const MBlock *gb = &mf->blocks.data[g_orig[i]];
        uint32_t len = gb->insts.len;
        for (uint32_t j = 0u; j + 2u < len; ++j) {
            if (g_is_def_copy[i][j]) continue;
            MInst mi = gb->insts.data[j];
            a64_sw_rewrite_inst(&mi, cs_map);
            PIR_VEC_PUSH(&g_new[i], mi);
        }
        uint32_t early_id = first_early + i;
        uint32_t cont_id  = (i + 1u < n_chain) ? (i + 1u) : prologue_blk;
        MInst new_brc = gb->insts.data[len - 2u];
        a64_sw_rewrite_inst(&new_brc, cs_map);
        new_brc.ops[1].u.block_id = e_is_true[i] ? early_id : cont_id;
        PIR_VEC_PUSH(&g_new[i], new_brc);
        MInst new_bru = gb->insts.data[len - 1u];
        new_bru.ops[0].u.block_id = e_is_true[i] ? cont_id : early_id;
        PIR_VEC_PUSH(&g_new[i], new_bru);

        const MBlock *eb = &mf->blocks.data[e_orig[i]];
        if (e_hop2[i] == UINT32_MAX) {
            for (uint32_t j = 0u; j < eb->insts.len; ++j) {
                MInst mi = eb->insts.data[j];
                a64_sw_rewrite_inst(&mi, cs_map);
                PIR_VEC_PUSH(&e_new[i], mi);
            }
        } else {
            for (uint32_t j = 0u; j + 1u < eb->insts.len; ++j) {
                MInst mi = eb->insts.data[j];
                a64_sw_rewrite_inst(&mi, cs_map);
                PIR_VEC_PUSH(&e_new[i], mi);
            }
            const MBlock *eb2 = &mf->blocks.data[e_hop2[i]];
            for (uint32_t j = 0u; j < eb2->insts.len; ++j) {
                MInst mi = eb2->insts.data[j];
                a64_sw_rewrite_inst(&mi, cs_map);
                PIR_VEC_PUSH(&e_new[i], mi);
            }
        }
    }

    MInstVec prol_insts = {0};
    for (uint32_t c = 0u; c < n_def_copies; ++c) {
        PIR_VEC_PUSH(&prol_insts, def_copies[c]);
    }
    PIR_VEC_PUSH(&prol_insts, minst_make_1(MI_A64_B, 0u, 0u, mop_block(slow_orig + shift)));

    MBlock zblk;
    memset(&zblk, 0, sizeof(zblk));
    for (uint32_t s = 0u; s < shift; ++s) {
        PIR_VEC_PUSH(&mf->blocks, zblk);
    }
    memmove(&mf->blocks.data[shift + 1u], &mf->blocks.data[1], (size_t)(old_n - 1u) * sizeof(MBlock));

    PIR_VEC_FREE(&mf->blocks.data[0].insts);
    mf->blocks.data[0].insts = g_new[0];

    for (uint32_t i = 1u; i < n_chain; ++i) {
        memset(&mf->blocks.data[i], 0, sizeof(MBlock));
        mf->blocks.data[i].id    = i;
        mf->blocks.data[i].label = "sw_guard";
        mf->blocks.data[i].insts = g_new[i];
    }
    for (uint32_t i = 0u; i < n_chain; ++i) {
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

    /* Clear dead moved guard blocks (g_orig[1..n_chain-1] had pred_cnt == 1). */
    for (uint32_t i = 1u; i < n_chain; ++i) {
        mf->blocks.data[g_orig[i] + shift].insts.len = 0u;
    }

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
    }
    *out_prologue_blk    = prologue_blk;
    *out_first_early_blk = first_early;
    return true;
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

        /* Post-RA intra-block peephole: drop redundant self-moves & pair adjacent ldr/str -> ldp/stp. */
        {
            MInst *insts = blk->insts.data;
            uint32_t len = blk->insts.len;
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
                if (j + 1u < len && mi.aux_id == 0u &&
                    (mi.op == MI_A64_LDR || mi.op == MI_A64_STR) &&
                    !mi.is_signed && mi.op_count == 3u &&
                    mi.ops[0].kind == MOP_PREG && mi.ops[1].kind == MOP_PREG &&
                    mi.ops[2].kind == MOP_IMM) {
                    MInst nx = insts[j + 1u];
                    bool is_fp = a64_is_fp_preg(mi.ops[0].u.preg);
                    bool width_ok = is_fp ? (mi.width == 4u || mi.width == 8u || mi.width == 16u)
                                          : (mi.width == 4u || mi.width == 8u);
                    if (width_ok && nx.op == mi.op && nx.aux_id == 0u &&
                        !nx.is_signed && nx.width == mi.width && nx.op_count == 3u &&
                        nx.ops[0].kind == MOP_PREG && nx.ops[1].kind == MOP_PREG &&
                        nx.ops[2].kind == MOP_IMM &&
                        a64_is_fp_preg(nx.ops[0].u.preg) == is_fp &&
                        nx.ops[1].u.preg == mi.ops[1].u.preg) {
                        MPReg r0 = mi.ops[0].u.preg;
                        MPReg r1 = nx.ops[0].u.preg;
                        MPReg base = mi.ops[1].u.preg;
                        int64_t o0 = mi.ops[2].u.imm;
                        int64_t o1 = nx.ops[2].u.imm;
                        int64_t step = (int64_t)mi.width;
                        MPReg lo_r = r0, hi_r = r1;
                        int64_t base_off = o0;
                        bool adj = false;
                        if (o1 == o0 + step) {
                            adj = true;
                        } else if (o0 == o1 + step) {
                            lo_r = r1; hi_r = r0; base_off = o1;
                            adj = true;
                        }
                        bool reg_ok = (mi.op == MI_A64_STR) || (r0 != r1 && r0 != base);
                        if (adj && reg_ok && (base_off % step) == 0 &&
                            (base_off / step) >= -64 && (base_off / step) <= 63) {
                            MInst pair = minst_make_4(
                                mi.op == MI_A64_LDR ? MI_A64_LDP : MI_A64_STP,
                                mi.width, mi.loc_idx,
                                mi.op == MI_A64_LDR ? mop_preg_def(lo_r) : mop_preg_use(lo_r),
                                mi.op == MI_A64_LDR ? mop_preg_def(hi_r) : mop_preg_use(hi_r),
                                mop_preg_use(base), mop_imm(base_off));
                            pair.addr_mode = MADDR_OFFSET;
                            insts[w++] = pair;
                            j++;
                            continue;
                        }
                    }
                }
                insts[w++] = mi;
            }
            blk->insts.len = w;
        }
    }

    return true;
}
