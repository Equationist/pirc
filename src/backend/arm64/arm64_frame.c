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
                                uint32_t ploc) {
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
    emit_sp_adjust(out, true, mf->local_frame_size, probe_mode, ploc);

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

bool pir_arm64_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    bool is_darwin   = (mf->target->os == PIR_OS_MACOS);
    bool is_win64    = (mf->target->os == PIR_OS_WINDOWS);
    bool is_linux_va = (mf->is_variadic && !is_darwin && !is_win64);
    bool is_win64_va = (mf->is_variadic && is_win64);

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

    /* 2. Lay out fixed negative offsets below x29 (FP):
     *    - Callee-saved GP pairs (16B per pair, 8B per lone reg rounded to 16B)
     *    - Callee-saved FP pairs (16B per pair, 8B per lone reg rounded to 16B)
     *    - [Linux variadic only: 64B GR save + 128B VR save = 192B]
     *    - Local slots (alloca.ptr and spill slots), each aligned cleanly!
     *    - Fixed outgoing stack argument area (only when !has_alloca_dyn)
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

    if (is_linux_va) {
        cur = pir_frame_align_up_u64(cur, 16u);
        mf->linux_gr_top_off = -(int64_t)cur;
        cur += 64u; /* x0..x7 save area: [gr_top - 64 .. gr_top) */
        mf->linux_vr_top_off = -(int64_t)cur;
        cur += 128u; /* q0..q7 save area: [vr_top - 128 .. vr_top) */
    }

    /* Assign small slots (scalars & spills, <= 64B) closest to x29 first so they stay
     * within 1-instruction ldur/stur [-256, 255] range even alongside large local arrays. */
    pir_frame_layout_slots_neg(mf, &cur, 0, 1u, 0u, 64u);

    /* Reserve fixed outgoing call arg space below locals if no dynamic alloca. */
    if (!mf->has_alloca_dyn && mf->max_out_args_bytes > 0u) {
        cur = pir_frame_align_up_u64(cur, 16u);
        cur += pir_frame_align_up_u64(mf->max_out_args_bytes, 16u);
    }

    mf->local_frame_size = pir_frame_align_up_u64(cur, 16u);
    int probe_mode = is_darwin ? ((mf->local_frame_size >= 16384u) ? 1 : 0)
                   : is_win64  ? ((mf->local_frame_size >= 4096u)  ? 3 : 0)
                               : ((mf->local_frame_size >= 4096u)  ? 2 : 0);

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

    /* 3. Rewrite every block: prepend prologue in block 0 (unless leaf-omitted),
     *    expand pseudo-ops, expand epilogue before RET. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u && !omit_leaf_fp) {
            uint32_t ploc = 0u;
            emit_arm64_prologue(&out, mf, cs_gp, n_cs_gp, cs_gp_off, n_gp_pairs,
                                cs_fp, n_cs_fp, cs_fp_off, n_fp_pairs,
                                probe_mode, is_linux_va, is_win64_va, ploc);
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
                /* Compute into dst directly (scratch = dst is safe when dst != x29). */
                emit_add_signed_off(&out, dst, A64_FP_REG, off, dst, loc);
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[sid].fp_offset + extra;
                MPReg base = A64_FP_REG;
                if (!mf->has_alloca_dyn && !fits_ldr_str_imm(off, ins.width)) {
                    int64_t sp_off = (int64_t)mf->local_frame_size + off;
                    if (sp_off >= 0 && fits_ldr_str_imm(sp_off, ins.width)) {
                        base = A64_SP;
                        off  = sp_off;
                    }
                }
                MPReg scratch = a64_is_fp_preg(dst) ? A64_SCRATCH_GP1 : dst;
                emit_mem_at_base_off(&out, true, dst, base, off, ins.width,
                                     ins.is_signed, scratch, loc);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[sid].fp_offset + extra;
                MPReg base = A64_FP_REG;
                if (!mf->has_alloca_dyn && !fits_ldr_str_imm(off, ins.width)) {
                    int64_t sp_off = (int64_t)mf->local_frame_size + off;
                    if (sp_off >= 0 && fits_ldr_str_imm(sp_off, ins.width)) {
                        base = A64_SP;
                        off  = sp_off;
                    }
                }
                MPReg scratch = (src == A64_SCRATCH_GP1) ? A64_SCRATCH_GP2 : A64_SCRATCH_GP1;
                emit_mem_at_base_off(&out, false, src, base, off, ins.width,
                                     false, scratch, loc);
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
                if (omit_leaf_fp) {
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
                if (mf->local_frame_size > 0u || mf->has_alloca_dyn) {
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
