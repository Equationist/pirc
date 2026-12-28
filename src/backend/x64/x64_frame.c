/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "backend/x64/x86_common.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

static bool fits_i32(int64_t v) {
    return v >= INT32_MIN && v <= INT32_MAX;
}

/* Compute dst = base + signed_off into dst (may clobber dst). */
static void emit_x64_lea_off(MInstVec *out, MPReg dst, MPReg base, int64_t off, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            PIR_VEC_PUSH(out, minst_make_2(MI_X64_MOV_RR, 8u, loc, mop_preg_def(dst), mop_preg_use(base)));
        }
        return;
    }
    if (fits_i32(off)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_X64_LEA, 8u, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
        return;
    }
    PIR_VEC_PUSH(out, minst_make_2(MI_X64_MOV_RI, 8u, loc, mop_preg_def(dst), mop_imm(off)));
    PIR_VEC_PUSH(out, minst_make_2(MI_X64_ADD_RR, 8u, loc, mop_preg_defuse(dst), mop_preg_use(base)));
}

static void emit_x64_mem_ex(MInstVec *out, bool is_load, MPReg reg, MPReg base, int64_t off,
                            uint8_t width, bool is_signed, uint8_t aux_lane2,
                            MPReg addr_scratch, uint32_t loc) {
    bool is_fp = pir_x86_is_fp_preg(reg);
    MOpcode mop = is_fp ? (is_load ? MI_X64_MOVX_RM : MI_X64_MOVX_MR)
                        : (is_load ? MI_X64_MOV_RM  : MI_X64_MOV_MR);
    if (fits_i32(off)) {
        MInst m = minst_make_3(mop, width, loc,
            is_load ? mop_preg_def(reg) : mop_preg_use(reg), mop_preg_use(base), mop_imm(off));
        m.is_signed = is_signed;
        m.aux_lane2 = aux_lane2;
        PIR_VEC_PUSH(out, m);
        return;
    }
    emit_x64_lea_off(out, addr_scratch, base, off, loc);
    MInst m = minst_make_3(mop, width, loc,
        is_load ? mop_preg_def(reg) : mop_preg_use(reg), mop_preg_use(addr_scratch), mop_imm(0));
    m.is_signed = is_signed;
    m.aux_lane2 = aux_lane2;
    PIR_VEC_PUSH(out, m);
}

static void emit_x64_mem(MInstVec *out, bool is_load, MPReg reg, MPReg base, int64_t off,
                         uint8_t width, bool is_signed, MPReg addr_scratch, uint32_t loc) {
    emit_x64_mem_ex(out, is_load, reg, base, off, width, is_signed, 0u, addr_scratch, loc);
}

static void emit_x64_sp_adjust(MInstVec *out, bool is_sub, uint64_t bytes,
                               int probe_mode, const char *win_chkstk_sym, uint32_t loc) {
    if (bytes == 0u) return;
    if (is_sub && (probe_mode == 1 || probe_mode == 3)) {
        /* Darwin / Win64 x86-64 stack probe: size in rax, call ___chkstk_darwin / __chkstk, then sub rsp, rax.
         * Both helpers preserve rax and all argument registers. */
        PIR_VEC_PUSH(out, minst_make_2(MI_X64_MOV_RI, 8u, loc,
            mop_preg_def(X64_RAX), mop_imm((int64_t)bytes)));
        MInst call = minst_make(MI_X64_CALL, 8u, loc);
        call.op_count = 1u;
        call.ops[0]   = mop_sym(probe_mode == 1 ? "__chkstk_darwin" : win_chkstk_sym,
                                0, true, false, false);
        PIR_VEC_PUSH(out, call);
        PIR_VEC_PUSH(out, minst_make_2(MI_X64_SUB_RR, 8u, loc,
            mop_preg_defuse(X64_RSP), mop_preg_use(X64_RAX)));
        return;
    }
    if (is_sub && probe_mode == 2) {
        /* Linux/generic static frame inline 4KB stack probe. */
        MInst pr = minst_make_1(MI_X64_MOV_RSP, 8u, loc, mop_imm((int64_t)bytes));
        pr.aux_id   = 3u;
        PIR_VEC_PUSH(out, pr);
        return;
    }
    if (bytes <= (uint64_t)INT32_MAX) {
        PIR_VEC_PUSH(out, minst_make_2(is_sub ? MI_X64_SUB_RI : MI_X64_ADD_RI, 8u, loc,
            mop_preg_defuse(X64_RSP), mop_imm((int64_t)bytes)));
        return;
    }
    PIR_VEC_PUSH(out, minst_make_2(MI_X64_MOV_RI, 8u, loc,
        mop_preg_def(X64_SCRATCH_GP0), mop_imm((int64_t)bytes)));
    PIR_VEC_PUSH(out, minst_make_2(is_sub ? MI_X64_SUB_RR : MI_X64_ADD_RR, 8u, loc,
        mop_preg_defuse(X64_RSP), mop_preg_use(X64_SCRATCH_GP0)));
}

/* Compute reg = reg + signed_off in-place without clobbering any other register or flags. */
static void emit_x64_add_off_inplace(MInstVec *out, MPReg reg, int64_t off, uint32_t loc) {
    while (off != 0) {
        int64_t chunk = (off > INT32_MAX) ? INT32_MAX
                      : (off < INT32_MIN) ? INT32_MIN : off;
        PIR_VEC_PUSH(out, minst_make_3(MI_X64_LEA, 8u, loc,
            mop_preg_def(reg), mop_preg_use(reg), mop_imm(chunk)));
        off -= chunk;
    }
}

static void emit_x64_align_rsp(MInstVec *out, uint64_t align_req, uint32_t loc) {
    int64_t mask = -(int64_t)align_req;
    if (fits_i32(mask)) {
        PIR_VEC_PUSH(out, minst_make_2(MI_X64_AND_RI, 8u, loc,
            mop_preg_defuse(X64_RSP), mop_imm(mask)));
    } else {
        PIR_VEC_PUSH(out, minst_make_2(MI_X64_MOV_RI, 8u, loc,
            mop_preg_def(X64_SCRATCH_GP0), mop_imm(mask)));
        PIR_VEC_PUSH(out, minst_make_2(MI_X64_AND_RR, 8u, loc,
            mop_preg_defuse(X64_RSP), mop_preg_use(X64_SCRATCH_GP0)));
    }
}

static void emit_x64_prologue(MInstVec *out, const MFunc *mf,
                              bool omit_fp, bool use_push_pop, bool need_stack_realign,
                              bool slot_base_via_spill, int probe_mode,
                              uint64_t sub_bytes, uint64_t align_req, uint64_t max_sp_drop,
                              int64_t aligned_base_off,
                              const MPReg *cs_gp, uint32_t n_cs_gp, const int64_t *cs_gp_off,
                              const MPReg *cs_fp, uint32_t n_cs_fp, const int64_t *cs_fp_off,
                              bool is_win64_va, bool is_sysv_va,
                              const char *win_chkstk_sym, uint32_t ploc) {
    if (omit_fp) {
        for (uint32_t i = 0u; i < n_cs_gp; ++i) {
            PIR_VEC_PUSH(out, minst_make_1(MI_X64_PUSH, 8u, ploc, mop_preg_use(cs_gp[i])));
        }
        if (sub_bytes > 0u) {
            if (probe_mode != 0 && (n_cs_gp & 1u) == 0u) {
                /* Ensure RSP is 16B-aligned before calling ___chkstk_darwin / __chkstk. */
                emit_x64_sp_adjust(out, true, 8u, 0, win_chkstk_sym, ploc);
                emit_x64_sp_adjust(out, true, sub_bytes - 8u, probe_mode, win_chkstk_sym, ploc);
            } else {
                emit_x64_sp_adjust(out, true, sub_bytes, probe_mode, win_chkstk_sym, ploc);
            }
        }
        for (uint32_t i = 0u; i < n_cs_fp; ++i) {
            emit_x64_mem(out, false, cs_fp[i], X64_RSP, cs_fp_off[i],
                         16u, false, X64_SCRATCH_GP0, ploc);
        }
        return;
    }

    /* push rbp; mov rbp, rsp (establishes 16B-aligned frame pointer chain) */
    PIR_VEC_PUSH(out, minst_make_1(MI_X64_PUSH, 8u, ploc, mop_preg_use(X64_RBP)));

    MInst set_fp = minst_make_1(MI_X64_MOV_RSP, 8u, ploc, mop_preg_def(X64_RBP));
    set_fp.aux_id   = 0u;
    PIR_VEC_PUSH(out, set_fp);

    if (use_push_pop) {
        for (uint32_t i = 0u; i < n_cs_gp; ++i) {
            PIR_VEC_PUSH(out, minst_make_1(MI_X64_PUSH, 8u, ploc, mop_preg_use(cs_gp[i])));
        }
        emit_x64_sp_adjust(out, true, sub_bytes, 0, win_chkstk_sym, ploc);
    } else if (need_stack_realign && probe_mode != 0) {
        /* Probe down to worst-case aligned RSP, then step back before masking down. */
        emit_x64_sp_adjust(out, true, max_sp_drop, probe_mode, win_chkstk_sym, ploc);
        emit_x64_sp_adjust(out, false, align_req - 16u, 0, win_chkstk_sym, ploc);
    } else {
        /* Allocate local frame (with stack probing on macOS/Windows/Linux) */
        emit_x64_sp_adjust(out, true, mf->local_frame_size, probe_mode, win_chkstk_sym, ploc);
    }
    if (need_stack_realign) {
        emit_x64_align_rsp(out, align_req, ploc);
        if (slot_base_via_spill) {
            MInst gsp = minst_make(MI_X64_MOV_RSP, 8u, ploc);
            gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_preg_def(X64_SCRATCH_GP0);
            PIR_VEC_PUSH(out, gsp);
            emit_x64_mem(out, false, X64_SCRATCH_GP0, X64_RBP, aligned_base_off,
                         8u, false, X64_SCRATCH_GP1, ploc);
        }
    } else if (!mf->has_alloca_dyn && mf->max_out_args_align > 16u) {
        /* Realign RSP down for >16B-aligned outgoing SysV stack arguments (e.g. _Alignas(32)). */
        PIR_VEC_PUSH(out, minst_make_2(MI_X64_AND_RI, 8u, ploc,
            mop_preg_defuse(X64_RSP), mop_imm(-(int64_t)mf->max_out_args_align)));
    }

    /* Save callee-saved GP registers at fixed negative rbp offsets (when not pushed) */
    if (!use_push_pop) {
        for (uint32_t i = 0u; i < n_cs_gp; ++i) {
            emit_x64_mem(out, false, cs_gp[i], X64_RBP, cs_gp_off[i],
                         8u, false, X64_SCRATCH_GP0, ploc);
        }
    }

    /* Save Win64 callee-saved 128-bit XMM registers (xmm6..xmm15). */
    for (uint32_t i = 0u; i < n_cs_fp; ++i) {
        emit_x64_mem(out, false, cs_fp[i], X64_RBP, cs_fp_off[i],
                     16u, false, X64_SCRATCH_GP0, ploc);
    }

    /* Win64 variadic prologue: home rcx, rdx, r8, r9 into caller's 32B shadow space [rbp+16..40]. */
    if (is_win64_va) {
        static const MPReg WIN64_GP[4] = { X64_RCX, X64_RDX, X64_R8, X64_R9 };
        for (uint32_t r = mf->va_fixed_gp; r < 4u; ++r) {
            emit_x64_mem(out, false, WIN64_GP[r], X64_RBP, 16 + (int64_t)(r * 8u),
                         8u, false, X64_SCRATCH_GP0, ploc);
        }
    }

    /* SysV AMD64 variadic prologue: save GP arg regs + XMM0..XMM7 into register save area. */
    if (is_sysv_va) {
        static const MPReg SYSV_GP[6] = {
            X64_RDI, X64_RSI, X64_RDX, X64_RCX, X64_R8, X64_R9
        };
        for (uint32_t r = 0u; r < 6u; ++r) {
            emit_x64_mem(out, false, SYSV_GP[r], X64_RBP,
                         mf->x64_reg_save_off + (int64_t)(r * 8u),
                         8u, false, X64_SCRATCH_GP0, ploc);
        }
        for (uint32_t r = 0u; r < 8u; ++r) {
            emit_x64_mem(out, false, X64_XMM(r), X64_RBP,
                         mf->x64_reg_save_off + 48 + (int64_t)(r * 16u),
                         16u, false, X64_SCRATCH_GP0, ploc);
        }
    }
}

static void emit_x64_epilogue(MInstVec *out, const MFunc *mf,
                              bool omit_fp, bool use_push_pop, bool need_stack_realign,
                              uint64_t sub_bytes, uint64_t push_bytes,
                              const MPReg *cs_gp, uint32_t n_cs_gp, const int64_t *cs_gp_off,
                              const MPReg *cs_fp, uint32_t n_cs_fp, const int64_t *cs_fp_off,
                              const char *win_chkstk_sym, bool emit_vzeroupper, uint32_t loc) {
    if (emit_vzeroupper) {
        PIR_VEC_PUSH(out, minst_make(MI_X64_VZEROUPPER, 0u, loc));
    }
    if (omit_fp) {
        for (uint32_t i = n_cs_fp; i-- > 0u; ) {
            emit_x64_mem(out, true, cs_fp[i], X64_RSP, cs_fp_off[i],
                         16u, false, X64_SCRATCH_GP0, loc);
        }
        if (sub_bytes > 0u) {
            emit_x64_sp_adjust(out, false, sub_bytes, 0, win_chkstk_sym, loc);
        }
        for (uint32_t i = n_cs_gp; i-- > 0u; ) {
            PIR_VEC_PUSH(out, minst_make_1(MI_X64_POP, 8u, loc, mop_preg_def(cs_gp[i])));
        }
        return;
    }
    /* Restore Win64 callee-saved XMM registers */
    for (uint32_t i = n_cs_fp; i-- > 0u; ) {
        emit_x64_mem(out, true, cs_fp[i], X64_RBP, cs_fp_off[i],
                     16u, false, X64_SCRATCH_GP0, loc);
    }
    if (use_push_pop) {
        if (mf->max_out_args_align > 16u || need_stack_realign) {
            emit_x64_lea_off(out, X64_RSP, X64_RBP, -(int64_t)push_bytes, loc);
        } else {
            emit_x64_sp_adjust(out, false, sub_bytes, 0, win_chkstk_sym, loc);
        }
        for (uint32_t i = n_cs_gp; i-- > 0u; ) {
            PIR_VEC_PUSH(out, minst_make_1(MI_X64_POP, 8u, loc, mop_preg_def(cs_gp[i])));
        }
    } else {
        /* Restore callee-saved GP registers */
        for (uint32_t i = n_cs_gp; i-- > 0u; ) {
            emit_x64_mem(out, true, cs_gp[i], X64_RBP, cs_gp_off[i],
                         8u, false, X64_SCRATCH_GP0, loc);
        }
        if (mf->local_frame_size > 0u || mf->has_alloca_dyn || need_stack_realign) {
            MInst rst_sp = minst_make_1(MI_X64_MOV_RSP, 8u, loc, mop_preg_use(X64_RBP));
            rst_sp.aux_id   = 1u;
            PIR_VEC_PUSH(out, rst_sp);
        }
    }
    PIR_VEC_PUSH(out, minst_make_1(MI_X64_POP, 8u, loc, mop_preg_def(X64_RBP)));
}

static bool x64_is_reg_cmp(const MInst *ins) {
    if (ins->is_volatile) return false;
    switch ((unsigned)ins->op) {
        case MI_X64_CMP_RR:
        case MI_X64_TEST_RR:
        case MI_X64_UCOMISS:
        case MI_X64_UCOMISD:
            return ins->op_count == 2u &&
                   ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG;
        case MI_X64_CMP_RI:
        case MI_X64_TEST_RI:
            return ins->op_count == 2u &&
                   ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_IMM;
        default:
            return false;
    }
}

static bool x64_same_reg_cmp(const MInst *a, const MInst *b) {
    if (a->op != b->op || a->width != b->width || a->op_count != b->op_count) return false;
    if (a->op == MI_X64_CMP_RI || a->op == MI_X64_TEST_RI) {
        return a->ops[0].u.preg == b->ops[0].u.preg && a->ops[1].u.imm == b->ops[1].u.imm;
    }
    if (a->ops[0].u.preg == b->ops[0].u.preg && a->ops[1].u.preg == b->ops[1].u.preg) {
        return true;
    }
    if (a->op == MI_X64_TEST_RR &&
        a->ops[0].u.preg == b->ops[1].u.preg && a->ops[1].u.preg == b->ops[0].u.preg) {
        return true;
    }
    return false;
}

static bool x64_post_ra_preserves_flags(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
        case MI_X64_MOV_RR: case MI_X64_MOVSX: case MI_X64_MOVZX:
        case MI_X64_MOV_RM: case MI_X64_MOV_RM_IDX:
        case MI_X64_MOV_MR: case MI_X64_MOV_MR_IDX:
        case MI_X64_MOVBE_RM: case MI_X64_MOVBE_RM_IDX:
        case MI_X64_MOVBE_MR: case MI_X64_MOVBE_MR_IDX:
        case MI_X64_MOV_MI: case MI_X64_MOV_MI_IDX:
        case MI_X64_LEA: case MI_X64_LEA_IDX: case MI_X64_SYM_ADDR:
        case MI_X64_JCC: case MI_X64_SETCC: case MI_X64_CMOVCC:
        case MI_X64_BSWAP: case MI_X64_NOT:
        case MI_X64_SHLX: case MI_X64_SHRX: case MI_X64_SARX: case MI_X64_RORX:
        case MI_X64_MOVX_RR: case MI_X64_MOVX_RI:
        case MI_X64_MOVX_RM: case MI_X64_MOVX_RM_IDX:
        case MI_X64_MOVX_MR: case MI_X64_MOVX_MR_IDX:
        case MI_X64_MOV_G2X: case MI_X64_MOV_X2G:
        case MI_X64_ANDPS: case MI_X64_XORPS:
        case MI_X64_ADDSS: case MI_X64_ADDSD: case MI_X64_SUBSS: case MI_X64_SUBSD:
        case MI_X64_MULSS: case MI_X64_MULSD: case MI_X64_DIVSS: case MI_X64_DIVSD:
        case MI_X64_SQRTSS: case MI_X64_SQRTSD:
        case MI_X64_ROUNDSS: case MI_X64_ROUNDSD:
        case MI_X64_CVTSS2SD: case MI_X64_CVTSD2SS:
        case MI_X64_CVTSI2SS: case MI_X64_CVTSI2SD:
        case MI_X64_CVTTSS2SI: case MI_X64_CVTTSD2SI:
        case MI_X64_VFMADD213: case MI_X64_VFMADD213_RM: case MI_X64_VFMADD213_RM_IDX:
        case MI_X64_PBLENDVB:
            return true;
        case MI_X64_MOV_RI:
            return ins->aux_id == 0u;
        case MI_X64_FP_RM: case MI_X64_FP_RM_IDX:
            return ins->aux_id != (uint32_t)MI_X64_UCOMISS &&
                   ins->aux_id != (uint32_t)MI_X64_UCOMISD;
        default:
            return false;
    }
}

static void x64_post_fold_cleanup(MBlock *blk, const X86FoldCfg *cfg) {
    MInst *insts = blk->insts.data;
    uint32_t len = blk->insts.len;
    if (len == 0u) return;

    bool any_del = false;

    /* 1. Intra-block redundant compare/test elimination: drop an identical reg/imm
     *    CMP/TEST/UCOMI while EFLAGS still holds that exact compare on unmodified regs. */
    bool has_cmp = false;
    MInst live_cmp;
    memset(&live_cmp, 0, sizeof(live_cmp));
    for (uint32_t j = 0u; j < len; ++j) {
        MInst *ins = &insts[j];
        if (ins->op == MI_NOP) continue;
        if (ins->is_volatile) {
            has_cmp = false;
            continue;
        }
        if (x64_is_reg_cmp(ins)) {
            if (has_cmp && x64_same_reg_cmp(&live_cmp, ins)) {
                ins->op = MI_NOP;
                ins->op_count = 0u;
                any_del = true;
            } else {
                live_cmp = *ins;
                has_cmp = true;
            }
            continue;
        }
        if (has_cmp) {
            if (!x64_post_ra_preserves_flags(ins)) {
                has_cmp = false;
            } else {
                MPReg r0 = live_cmp.ops[0].u.preg;
                MPReg r1 = (live_cmp.ops[1].kind == MOP_PREG) ? live_cmp.ops[1].u.preg : MREG_NONE;
                for (uint8_t m = 0u; m < ins->op_count; ++m) {
                    if (ins->ops[m].kind == MOP_PREG && ins->ops[m].is_def) {
                        MPReg dp = ins->ops[m].u.preg;
                        if (dp == r0 || (r1 != MREG_NONE && dp == r1)) {
                            has_cmp = false;
                            break;
                        }
                    }
                }
            }
        }
    }

    /* 2. Backward dead-instruction cleanup for pure GP, FP/vector, and reg/imm compare ops. */
    for (uint32_t j = len; j-- > 0u; ) {
        MInst *ins = &insts[j];
        if (ins->op == MI_NOP || ins->is_volatile) continue;

        if (x64_is_reg_cmp(ins)) {
            if (pir_x86_flags_dead_after_in_blk(insts, len, j, true)) {
                ins->op = MI_NOP;
                ins->op_count = 0u;
                any_del = true;
            }
            continue;
        }

        if (ins->op_count == 0u || ins->ops[0].kind != MOP_PREG || !ins->ops[0].is_def) continue;

        MPReg d = ins->ops[0].u.preg;
        bool dead = false;
        if (!pir_x86_is_fp_preg(d)) {
            if (d == X64_RSP) continue;
            switch ((unsigned)ins->op) {
                /* Flag-preserving pure GP ops */
                case MI_X64_MOV_RR:
                case MI_X64_MOVSX:
                case MI_X64_MOVZX:
                case MI_X64_LEA:
                case MI_X64_LEA_IDX:
                case MI_X64_SYM_ADDR:
                case MI_X64_NOT:
                case MI_X64_BSWAP:
                case MI_X64_SETCC:
                case MI_X64_CMOVCC:
                case MI_X64_SHLX:
                case MI_X64_SHRX:
                case MI_X64_SARX:
                case MI_X64_RORX:
                case MI_X64_MOV_X2G:
                    dead = pir_x86_gp_dead_after_in_blk(insts, len, j, d, cfg);
                    break;
                case MI_X64_MOV_RI:
                    if (ins->aux_id == 0u || pir_x86_flags_dead_after_in_blk(insts, len, j, true)) {
                        dead = pir_x86_gp_dead_after_in_blk(insts, len, j, d, cfg);
                    }
                    break;
                /* Flag-modifying pure GP ALU ops: safe to DCE only when EFLAGS is also dead. */
                case MI_X64_ADD_RR: case MI_X64_ADD_RI:
                case MI_X64_SUB_RR: case MI_X64_SUB_RI:
                case MI_X64_ADC_RR: case MI_X64_ADC_RI:
                case MI_X64_SBB_RR: case MI_X64_SBB_RI:
                case MI_X64_AND_RR: case MI_X64_AND_RI:
                case MI_X64_OR_RR:  case MI_X64_OR_RI:
                case MI_X64_XOR_RR: case MI_X64_XOR_RI:
                case MI_X64_IMUL_RR: case MI_X64_IMUL_RRI:
                case MI_X64_NEG:
                case MI_X64_SHL_RI: case MI_X64_SHR_RI: case MI_X64_SAR_RI:
                case MI_X64_ROL_RI: case MI_X64_ROR_RI:
                case MI_X64_SHL_CL: case MI_X64_SHR_CL: case MI_X64_SAR_CL:
                case MI_X64_ROL_CL: case MI_X64_ROR_CL:
                case MI_X64_SHRD_RI: case MI_X64_SHLD_RI:
                case MI_X64_BSR: case MI_X64_BSF:
                case MI_X64_POPCNT: case MI_X64_LZCNT: case MI_X64_TZCNT:
                case MI_X64_ANDN: case MI_X64_BLSR: case MI_X64_BLSI: case MI_X64_BZHI:
                    if (pir_x86_flags_dead_after_in_blk(insts, len, j, true)) {
                        dead = pir_x86_gp_dead_after_in_blk(insts, len, j, d, cfg);
                    }
                    break;
                default:
                    break;
            }
        } else {
            switch ((unsigned)ins->op) {
                /* Pure register-only FP / SIMD ops (never touch EFLAGS, memory, or k1) */
                case MI_X64_MOVX_RR: case MI_X64_MOVX_RI: case MI_X64_MOV_G2X:
                case MI_X64_ANDPS: case MI_X64_XORPS:
                case MI_X64_ADDSS: case MI_X64_ADDSD: case MI_X64_SUBSS: case MI_X64_SUBSD:
                case MI_X64_MULSS: case MI_X64_MULSD: case MI_X64_DIVSS: case MI_X64_DIVSD:
                case MI_X64_SQRTSS: case MI_X64_SQRTSD:
                case MI_X64_ROUNDSS: case MI_X64_ROUNDSD:
                case MI_X64_CVTSS2SD: case MI_X64_CVTSD2SS:
                case MI_X64_CVTSI2SS: case MI_X64_CVTSI2SD:
                case MI_X64_PADDB: case MI_X64_PADDW: case MI_X64_PADDD: case MI_X64_PADDQ:
                case MI_X64_PSUBB: case MI_X64_PSUBW: case MI_X64_PSUBD: case MI_X64_PSUBQ:
                case MI_X64_PSUBUSB: case MI_X64_PSUBUSW:
                case MI_X64_PMULLW: case MI_X64_PMULHW: case MI_X64_PMULHUW: case MI_X64_PMADDWD:
                case MI_X64_VPMULLD: case MI_X64_VPMULLQ:
                case MI_X64_VPBROADCAST: case MI_X64_VPOPCNT: case MI_X64_VFMADD213:
                case MI_X64_VPSLLV: case MI_X64_VPSRLV: case MI_X64_VPSRAV:
                case MI_X64_PAND: case MI_X64_POR: case MI_X64_PXOR: case MI_X64_PANDN:
                case MI_X64_ADDPS: case MI_X64_ADDPD: case MI_X64_SUBPS: case MI_X64_SUBPD:
                case MI_X64_MULPS: case MI_X64_MULPD: case MI_X64_DIVPS: case MI_X64_DIVPD:
                case MI_X64_PCMPEQB: case MI_X64_PCMPEQW: case MI_X64_PCMPEQD: case MI_X64_PCMPEQQ:
                case MI_X64_PCMPGTB: case MI_X64_PCMPGTW: case MI_X64_PCMPGTD: case MI_X64_PCMPGTQ:
                case MI_X64_CMPPS: case MI_X64_CMPPD:
                case MI_X64_PSHUFD: case MI_X64_SHUFPS: case MI_X64_UNPCKLPS: case MI_X64_UNPCKHPS:
                case MI_X64_VPSHUFLW: case MI_X64_VPSHUFHW:
                case MI_X64_VPMOVX: case MI_X64_VPMOV_TRUNC:
                case MI_X64_PACKSSWB: case MI_X64_PACKSSDW:
                case MI_X64_VPERM2I128: case MI_X64_VPERMQ: case MI_X64_VSHUFI64X2:
                case MI_X64_PUNPCKLBW: case MI_X64_PUNPCKLWD: case MI_X64_PUNPCKHWD:
                case MI_X64_PUNPCKLDQ: case MI_X64_PUNPCKLQDQ: case MI_X64_PUNPCKHQDQ:
                case MI_X64_CVTDQ2PS: case MI_X64_CVTTPS2DQ:
                case MI_X64_PMAXUB: case MI_X64_PMINUB:
                case MI_X64_PMAXUW: case MI_X64_PMINUW:
                case MI_X64_PMAXUD: case MI_X64_PMINUD:
                case MI_X64_PMINSB: case MI_X64_PMAXSB:
                case MI_X64_PMINSW: case MI_X64_PMAXSW:
                case MI_X64_PMINSD: case MI_X64_PMAXSD:
                case MI_X64_MINPS:  case MI_X64_MAXPS:
                case MI_X64_MINPD:  case MI_X64_MAXPD:
                case MI_X64_PBLENDVB:
                case MI_X64_VEXTRACTI128: case MI_X64_VINSERTI128: case MI_X64_VPINSR:
                case MI_X64_PSLLW_I: case MI_X64_PSLLD_I: case MI_X64_PSLLQ_I:
                case MI_X64_PSRLW_I: case MI_X64_PSRLD_I: case MI_X64_PSRLQ_I:
                case MI_X64_PSRAW_I: case MI_X64_PSRAD_I:
                    dead = pir_x86_xmm_dead_after_in_blk(insts, len, j, d, cfg);
                    break;
                default:
                    break;
            }
        }
        if (dead) {
            ins->op = MI_NOP;
            ins->op_count = 0u;
            any_del = true;
        }
    }

    if (any_del) {
        uint32_t w = 0u;
        for (uint32_t j = 0u; j < len; ++j) {
            if (insts[j].op != MI_NOP) insts[w++] = insts[j];
        }
        blk->insts.len = w;
    }
}

static void x64_cisc_fold_block(MBlock *blk, bool use_vex, bool use_avx512, bool is_win64) {
    const uint32_t clob_gp = is_win64
        ? ((1u << 0u) | (1u << 1u) | (1u << 2u) | (1u << 8u) | (1u << 9u) | (1u << 10u) | (1u << 11u))
        : ((1u << 0u) | (1u << 1u) | (1u << 2u) | (1u << 6u) | (1u << 7u) | (1u << 8u) | (1u << 9u) |
           (1u << 10u) | (1u << 11u));
    const uint32_t clob_fp = is_win64 ? 0xFFFF003Fu : 0xFFFFFFFFu;
    const X86FoldCfg cfg = {
        .is_64               = true,
        .allow_rip_sym       = true,
        .use_vex             = use_vex,
        .allow_test_mi       = true,
        .scr_gp_mask         = (1u << 10u) | (1u << 11u), /* X64_SCRATCH_GP0 (r10) | X64_SCRATCH_GP1 (r11) */
        .scr_fp_mask         = (1u << 14u) | (1u << 15u), /* X64_SCRATCH_FP1 (xmm14) | X64_SCRATCH_FP2 (xmm15) */
        .caller_clob_gp_mask = clob_gp,
        .caller_clob_fp_mask = clob_fp,
        .use_avx512          = use_avx512,
    };
    x86_cisc_fold_block(blk, &cfg);
    x64_post_fold_cleanup(blk, &cfg);
}

/* =========================================================================
 * Fast-Path Leaf Shrink-Wrapping (x86_64)
 * =========================================================================
 * Same block-layout transformation as ARM64:
 *   block 0: entry check (using caller-saved arg regs directly) -> jcc 1 / 2
 *   block 1: cloned early-return block (NO epilogue, pure `ret`)
 *   block 2: prologue + deferred callee-saved arg copies -> jmp (slow_orig + 2)
 *   blocks 3..N+1: original blocks 1..N-1 (with full epilogues preserved)
 *
 * Placing block 1 before block 2 keeps DWARF CFI exact without needing
 * .cfi_remember_state: CFA stays at rsp+8 through block 1, then switches
 * to rbp+16 inside block 2 for all remaining blocks.
 */
static bool x64_sw_is_fp_preg(MPReg p) {
    return pir_x86_is_fp_preg(p);
}

static bool x64_sw_is_cs_gp(MPReg p, const void *ctx) {
    bool is_win64 = *(const bool *)ctx;
    if (pir_x86_is_fp_preg(p)) return false;
    if (p == X64_RBX || p == X64_RBP || p == X64_R12 || p == X64_R13 || p == X64_R14 || p == X64_R15) {
        return true;
    }
    if (is_win64 && (p == X64_RSI || p == X64_RDI)) return true;
    return false;
}

static bool x64_sw_is_cs_fp(MPReg p, const void *ctx) {
    bool is_win64 = *(const bool *)ctx;
    return is_win64 && pir_x86_is_fp_preg(p) && x64_reg_num(p) >= 6u && x64_reg_num(p) <= 15u;
}

static bool x64_sw_is_safe_arg_gp(MPReg p, const void *ctx) {
    bool is_win64 = *(const bool *)ctx;
    if (pir_x86_is_fp_preg(p)) return false;
    if (p == X64_RAX || p == X64_RCX || p == X64_RDX || p == X64_R8 || p == X64_R9) return true;
    if (!is_win64 && (p == X64_RSI || p == X64_RDI)) return true;
    return false;
}

static bool x64_sw_check_gp_reg(MPReg p, bool is_def, MOpcode op, const void *ctx) {
    (void)is_def; (void)op; (void)ctx;
    return p != X64_RSP && p != X64_RBP && p != X64_SCRATCH_GP0 && p != X64_SCRATCH_GP1;
}

static bool x64_sw_op_needs_64(const MInst *ins, uint32_t k) {
    (void)k;
    return ins->width > 4u || ins->op == MI_X64_MOV_RM || ins->op == MI_X64_LEA;
}

static bool x64_sw_inst_allowed(const MInst *ins, bool allow_branch) {
    if (ins->is_call || ins->is_volatile) return false;
    switch ((unsigned)ins->op) {
        case MI_NOP:
        case MI_COPY:
        case MI_X64_MOV_RR:
        case MI_X64_MOV_RI:
        case MI_X64_MOVSX:
        case MI_X64_MOVZX:
        case MI_X64_MOV_RM:
        case MI_X64_LEA:
        case MI_X64_ADD_RR:
        case MI_X64_ADD_RI:
        case MI_X64_SUB_RR:
        case MI_X64_SUB_RI:
        case MI_X64_AND_RR:
        case MI_X64_AND_RI:
        case MI_X64_OR_RR:
        case MI_X64_OR_RI:
        case MI_X64_XOR_RR:
        case MI_X64_XOR_RI:
        case MI_X64_NEG:
        case MI_X64_NOT:
        case MI_X64_SHL_RI:
        case MI_X64_SHR_RI:
        case MI_X64_SAR_RI:
        case MI_X64_CMP_RR:
        case MI_X64_CMP_RI:
        case MI_X64_TEST_RR:
        case MI_X64_TEST_RI:
        case MI_X64_BT_RR:
        case MI_X64_SETCC:
        case MI_X64_CMOVCC:
        case MI_X64_MOVX_RR:
        case MI_X64_XORPS:
            return true;
        case MI_X64_JCC:
            return allow_branch;
        default:
            return false;
    }
}

static bool x64_sw_match_cond_br(const MInst *ins, uint32_t *out_tgt_op_idx) {
    if (ins->op == MI_X64_JCC && ins->op_count == 2u && ins->ops[1].kind == MOP_BLOCK) {
        *out_tgt_op_idx = 1u;
        return true;
    }
    return false;
}

static bool x64_sw_is_early_term(const MInst *ins) {
    return ins->op == MI_X64_RET && !ins->is_volatile;
}

static bool x64_sw_is_uncond_term(MOpcode lop) {
    return lop == MI_X64_JMP || lop == MI_X64_RET ||
           lop == MI_X64_TAIL_JMP || lop == MI_X64_TAIL_JMP_IND ||
           lop == MI_X64_SWITCH_TBL || lop == MI_X64_UD2;
}

static bool x64_sw_reject_func_inst(const MInst *ins) {
    return ((ins->op == MI_X64_CALL || ins->op == MI_X64_CALL_IND) && ins->aux_id != 0u) ||
           (ins->op == MI_X64_SYM_ADDR && ins->op_count >= 2u &&
            ins->ops[1].kind == MOP_SYM && ins->ops[1].u.sym.name &&
            strncmp(ins->ops[1].u.sym.name, "__pir_lsda_", 11) == 0);
}

/* Cold-sink full-frame shrink-wrapping (x86-64):
 * When all calls, stack-slot/inarg/outarg accesses, and callee-saved register uses
 * reside inside a forward-closed cold region R that never returns to hot CFG F = V \ R:
 *   - Keep every hot path in F completely frameless (no prologue, no epilogue on RET/TAIL).
 *   - Emit full prologue at the 1..3 F -> R entry sites (prepended when pred_r[v] == 0,
 *     or in a small trampoline block when pred_r[v] > 0).
 *   - Emit matching epilogue before any RET/TAIL inside R. */
typedef struct {
    bool      active;
    uint32_t  orig_nblks;
    uint8_t  *blk_in_r;
    uint8_t  *blk_prepend;
    uint32_t *tramp_for_r;
} X64ColdSinkPlan;

static void x64_cold_sink_free(X64ColdSinkPlan *p) {
    free(p->blk_in_r);
    free(p->blk_prepend);
    free(p->tramp_for_r);
    memset(p, 0, sizeof(*p));
}

static bool x64_plan_cold_sink_sw(const MFunc *mf, bool is_win64,
                                  uint32_t n_cs_gp, uint32_t n_cs_fp,
                                  X64ColdSinkPlan *out) {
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
                !x64_sw_is_uncond_term(blk->insts.data[blk->insts.len - 1u].op)) {
                ok = false;
                break;
            }
        }
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (x64_sw_reject_func_inst(ins)) {
                ok = false;
                break;
            }
            if (ins->is_call || ins->op == MI_X64_CALL || ins->op == MI_X64_CALL_IND ||
                ins->op == MI_X64_TLS_ADDR || ins->op == MI_LOAD_INARG ||
                ins->op == MI_INARG_ADDR || ins->op == MI_STORE_OUTARG ||
                ins->op == MI_COPY_OUTARG_MEM || ins->op == MI_FRAME_ADDR ||
                ins->op == MI_LOAD_SLOT || ins->op == MI_STORE_SLOT ||
                ins->op == MI_VA_START || ins->op == MI_X64_MOV_RSP ||
                ins->op == MI_CALL_ADJ_DOWN || ins->op == MI_CALL_ADJ_UP ||
                ins->op == MI_X64_PUSH || ins->op == MI_X64_POP) {
                blk_need[b] = 1u;
            }
            if (ins->op == MI_X64_RET || ins->op == MI_X64_TAIL_JMP ||
                ins->op == MI_X64_TAIL_JMP_IND) {
                blk_hot_ret[b] = 1u;
            }
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                const MOperand *op = &ins->ops[k];
                if (op->kind == MOP_SLOT) {
                    blk_need[b] = 1u;
                } else if (op->kind == MOP_PREG) {
                    MPReg p = op->u.preg;
                    if (x64_sw_is_cs_gp(p, &is_win64) || x64_sw_is_cs_fp(p, &is_win64) ||
                        p == X64_RSP) {
                        blk_need[b] = 1u;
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
        (save_sites > 1u && (n_cs_gp + n_cs_fp) > 4u)) {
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

static bool x64_try_shrink_wrap(MFunc *mf, bool use_red_zone, bool has_prologue, bool has_dbg,
                                bool is_win64, bool need_stack_realign, int probe_mode,
                                uint32_t *out_prologue_blk, uint32_t *out_first_early_blk) {
    *out_prologue_blk    = 0u;
    *out_first_early_blk = UINT32_MAX;
    if (use_red_zone || !has_prologue || has_dbg || mf->dbg_vars.len > 0u || need_stack_realign ||
        probe_mode != 0 || mf->is_variadic || mf->has_alloca_dyn ||
        mf->has_returns_twice_call || mf->x64_uses_wide_vec || mf->x64_ret_wide_vec ||
        mf->max_out_args_align > 16u || mf->blocks.len < 2u) {
        return false;
    }
    PirShrinkWrapSpec spec = {
        .ctx                 = &is_win64,
        .max_b0              = 24u,
        .max_early           = 8u,
        .max_copies          = 8u,
        .max_chain           = 12u,
        .max_gp_regs         = 16u,
        .mov_rr_op           = MI_X64_MOV_RR,
        .check_copy_width    = true,
        .uncond_br_op        = MI_X64_JMP,
        .uncond_br_width     = 0u,
        .li_retarget_op      = MI_NOP,
        .li_retarget_scratch = 0u,
        .is_fp_preg          = x64_sw_is_fp_preg,
        .reg_num             = x64_reg_num,
        .is_cs_gp            = x64_sw_is_cs_gp,
        .is_cs_fp            = x64_sw_is_cs_fp,
        .is_safe_arg_gp      = x64_sw_is_safe_arg_gp,
        .check_gp_reg        = x64_sw_check_gp_reg,
        .op_needs_64         = x64_sw_op_needs_64,
        .inst_allowed        = x64_sw_inst_allowed,
        .match_cond_br       = x64_sw_match_cond_br,
        .is_early_term       = x64_sw_is_early_term,
        .is_uncond_term      = x64_sw_is_uncond_term,
        .reject_func_inst    = x64_sw_reject_func_inst,
        .reg_dead_on_entry   = NULL,
    };
    return pir_frame_try_shrink_wrap(mf, &spec, out_prologue_blk, out_first_early_blk);
}

bool pir_x64_can_omit_fp(const MFunc *mf) {
    if (!mf || !mf->target || mf->target->arch != PIR_ARCH_X86_64) return false;
    if (mf->target->caps.unwind_model == PIR_UNWIND_TABLE) return false;
    if (mf->has_alloca_dyn || mf->is_variadic || mf->has_returns_twice_call) return false;
    if (mf->pir_fn && (mf->pir_fn->attrs & PIR_FATTR_RETURNS_TWICE) != 0u) return false;
    if (mf->pir_fn && mf->pir_fn->dbg_id != PIR_INVALID_ID) return false;
    if (mf->dbg_vars.len > 0u) return false;
    if (mf->max_out_args_align > 16u) return false;
    for (uint32_t i = 0u; i < mf->slots.len; ++i) {
        if (!mf->slots.data[i].is_spill && mf->slots.data[i].align > 16u) return false;
    }
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_X64_MOV_RSP || ins->op == MI_VA_START) return false;
            if ((ins->op == MI_X64_CALL || ins->op == MI_X64_CALL_IND) && ins->aux_id != 0u) {
                return false;
            }
            if (ins->op == MI_X64_SYM_ADDR && ins->op_count >= 2u &&
                ins->ops[1].kind == MOP_SYM && ins->ops[1].u.sym.name &&
                strncmp(ins->ops[1].u.sym.name, "__pir_lsda_", 11) == 0) {
                return false;
            }
        }
    }
    return true;
}

bool pir_x64_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    bool is_darwin      = (mf->target->os == PIR_OS_MACOS);
    bool is_win64       = pir_os_is_win_abi(mf->target->os);
    bool use_win_chkstk = (mf->target->os == PIR_OS_WINDOWS);
    bool is_sysv_va     = (mf->is_variadic && !is_win64);
    bool is_win64_va    = (mf->is_variadic && is_win64);
    bool is_mingw       = (use_win_chkstk && mf->target->triple &&
                           (strstr(mf->target->triple, "mingw") != NULL ||
                            strstr(mf->target->triple, "gnu") != NULL));
    const char *win_chkstk_sym = is_mingw ? "___chkstk_ms" : "__chkstk";

    /* 1. Collect used callee-saved GP registers (SysV: rbx,rbp,r12..r15; Win64: +rsi,rdi)
     *    and Win64 callee-saved 128-bit XMM registers (xmm6..xmm15). */
    static const MPReg CS_SYSV[6]  = { X64_RBX, X64_RBP, X64_R12, X64_R13, X64_R14, X64_R15 };
    static const MPReg CS_WIN64[8] = {
        X64_RBX, X64_RBP, X64_RSI, X64_RDI, X64_R12, X64_R13, X64_R14, X64_R15
    };
    const MPReg *cs_cand = is_win64 ? CS_WIN64 : CS_SYSV;
    uint32_t     n_cand  = is_win64 ? 8u : 6u;
    MPReg cs_gp[8];
    uint32_t n_cs_gp = 0u;
    for (uint32_t i = 0u; i < n_cand; ++i) {
        if ((mf->used_callee_gp_mask & (1u << x64_reg_num(cs_cand[i]))) != 0u) {
            cs_gp[n_cs_gp++] = cs_cand[i];
        }
    }
    MPReg cs_fp[16];
    uint32_t n_cs_fp = 0u;
    if (is_win64) {
        for (uint32_t r = 6u; r <= 15u; ++r) {
            if ((mf->used_callee_fp_mask & (1u << r)) != 0u) {
                cs_fp[n_cs_fp++] = X64_XMM(r);
            }
        }
    }

    /* 2. Check if this is a clean leaf function eligible for zero-frame / Red Zone omission,
     *    or a fixed-frame function eligible for general frameless mode (rbp reclaimed). */
    bool is_leaf = (!mf->has_calls && !mf->has_alloca_dyn && !mf->is_variadic &&
                    n_cs_fp == 0u && mf->max_out_args_bytes == 0u &&
                    mf->max_out_args_align <= 16u);
    if (is_leaf) {
        for (uint32_t b = 0u; b < mf->blocks.len && is_leaf; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->is_call || ins->op == MI_X64_CALL || ins->op == MI_X64_CALL_IND ||
                    ins->op == MI_X64_TLS_ADDR || ins->op == MI_X64_MOV_RSP ||
                    ins->op == MI_VA_START || ins->op == MI_STORE_OUTARG ||
                    ins->op == MI_COPY_OUTARG_MEM) {
                    is_leaf = false;
                    break;
                }
            }
        }
    }

    uint64_t max_slot_al = 8u;
    for (uint32_t i = 0u; i < mf->slots.len; ++i) {
        if (mf->slots.data[i].align > max_slot_al) max_slot_al = mf->slots.data[i].align;
    }

    bool has_dbg = (mf->pir_fn && mf->pir_fn->dbg_id != PIR_INVALID_ID);
    bool can_omit_fp = pir_x64_can_omit_fp(mf);
    bool use_red_zone = false;
    if (!has_dbg && is_leaf && max_slot_al <= 16u) {
        if (mf->slots.len == 0u) {
            use_red_zone = true;
            mf->local_frame_size = 0u;
        } else if (!is_win64) {
            /* Try SysV AMD64 128-byte Red Zone below RSP (after pushing n_cs_gp regs).
             * On entry RSP == 16k+8; after n_cs_gp pushes RSP%16 == 8 iff n_cs_gp is even. */
            int64_t rz_bias = ((n_cs_gp & 1u) == 0u && max_slot_al == 16u) ? 8 : 0;
            uint64_t rz_cur = (uint64_t)rz_bias;
            pir_frame_layout_slots_neg(mf, &rz_cur, rz_bias, 1u, 0u, 64u);
            if ((rz_cur - (uint64_t)rz_bias) <= 128u) {
                use_red_zone = true;
                mf->local_frame_size = 0u;
            }
        }
    }
    bool omit_fp = use_red_zone || can_omit_fp;
    mf->omit_fp = omit_fp;

    int64_t cs_gp_off[8];
    int64_t cs_fp_off[16];
    int64_t vla_out_sp_off = 0;
    int64_t aligned_base_off = 0;
    bool need_vla_out_realign = false;
    bool need_stack_realign = (!omit_fp && max_slot_al > 16u);
    uint64_t align_req = 16u;
    uint64_t max_sp_drop = 0u;
    uint32_t out_al = (mf->max_out_args_align > 16u) ? mf->max_out_args_align : 16u;
    int probe_mode = 0;
    bool use_push_pop = false;
    uint64_t push_bytes = (uint64_t)n_cs_gp * 8u;
    uint64_t sub_bytes = 0u;

    if (omit_fp && !use_red_zone) {
        /* General frameless RSP-relative layout (rbp reclaimed as callee-saved GPR):
         *   [rsp + 0 .. out_area)             : fixed outgoing stack args (Win64 >= 32B)
         *   [rsp + out_area .. )              : small slots (<= 64B) for disp8, then large slots
         *   [rsp + cs_fp_off[i]]              : Win64 callee-saved 128-bit XMM6..XMM15
         *   [rsp + sub_bytes .. +push_bytes)  : pushed callee-saved GP regs (cs_gp[])
         *   [rsp + sub_bytes + push_bytes]    : return address (8B)
         *   [rsp + 8 + push_bytes + sub_bytes]: incoming stack args
         * Alignment: (8 + push_bytes + sub_bytes) % 16 == 0 so RSP is 16B-aligned in body. */
        if (is_win64 && mf->has_calls && mf->max_out_args_bytes < 32u) {
            mf->max_out_args_bytes = 32u;
        }
        uint64_t cur = 0u;
        if (mf->max_out_args_bytes > 0u) {
            cur = pir_frame_align_up_u64(mf->max_out_args_bytes, 16u);
        }
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t i = 0u; i < mf->slots.len; ++i) {
                MStackSlot *sl = &mf->slots.data[i];
                uint64_t sz = sl->size > 0u ? sl->size : 1u;
                if ((pass == 0u) != (sz <= 64u)) continue;
                uint64_t al = sl->align > 0u ? (uint64_t)sl->align : 1u;
                if (sl->is_spill && al > 16u) al = 16u;
                cur = pir_frame_align_up_u64(cur, al);
                sl->fp_offset = (int64_t)cur;
                cur += sz;
            }
        }
        if (n_cs_fp > 0u) {
            cur = pir_frame_align_up_u64(cur, 16u);
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                cs_fp_off[i] = (int64_t)cur;
                cur += 16u;
            }
        }
        uint64_t total_drop = pir_frame_align_up_u64(8u + push_bytes + cur, 16u);
        sub_bytes = total_drop - (8u + push_bytes);
        mf->local_frame_size = sub_bytes;
        probe_mode = is_darwin      ? ((sub_bytes >= 4096u) ? 1 : 0)
                   : use_win_chkstk ? ((sub_bytes >= 4096u) ? 3 : 0)
                                    : ((sub_bytes >= 4096u) ? 2 : 0);
    } else if (!omit_fp) {
        /* Lay out fixed negative offsets below rbp (rbp is 16-byte aligned after `push rbp; mov rbp, rsp`):
         *    - Callee-saved GP regs (8B each)
         *    - [Win64 only: callee-saved 128-bit XMM6..XMM15 (16B each, 16B aligned)]
         *    - [When max_slot_al > 16 && has_alloca_dyn: saved aligned local base pointer (8B)]
         *    - [SysV variadic only: 176B register save area (6*8B GP + 8*16B XMM), 16B aligned]
         *    - When max_slot_al <= 16: local stack slots & fixed outgoing args below rbp
         *    - When max_slot_al > 16: local stack slots & fixed outgoing args at positive offsets from aligned RSP
         */
        uint64_t cur = 0u;
        for (uint32_t i = 0u; i < n_cs_gp; ++i) {
            cur += 8u;
            cs_gp_off[i] = -(int64_t)cur;
        }

        if (n_cs_fp > 0u) {
            cur = pir_frame_align_up_u64(cur, 16u);
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                cur += 16u;
                cs_fp_off[i] = -(int64_t)cur;
            }
        }

        if (need_stack_realign && mf->has_alloca_dyn) {
            cur = pir_frame_align_up_u64(cur, 8u);
            cur += 8u;
            aligned_base_off = -(int64_t)cur;
        }

        if (is_sysv_va) {
            cur = pir_frame_align_up_u64(cur, 16u);
            cur += 176u; /* 48B GP (rdi,rsi,rdx,rcx,r8,r9) + 128B XMM (xmm0..xmm7) */
            mf->x64_reg_save_off = -(int64_t)cur;
        }

        if (!need_stack_realign) {
            /* Assign small slots (scalars & spills, <= 64B) closest to rbp first for compact disp8 encoding. */
            pir_frame_layout_slots_neg(mf, &cur, 0, 1u, 0u, 64u);

            need_vla_out_realign = (mf->has_alloca_dyn && mf->max_out_args_align > 16u);
            if (need_vla_out_realign) {
                cur += 8u;
                cur = pir_frame_align_up_u64(cur, 8u);
                vla_out_sp_off = -(int64_t)cur;
            }

            if (is_win64 && mf->has_calls && mf->max_out_args_bytes < 32u) {
                mf->max_out_args_bytes = 32u;
            }

            if (!mf->has_alloca_dyn && mf->max_out_args_bytes > 0u) {
                cur = pir_frame_align_up_u64(cur, 16u);
                cur += pir_frame_align_up_u64(mf->max_out_args_bytes, (uint64_t)out_al);
            }

            mf->local_frame_size = pir_frame_align_up_u64(cur, 16u);
            probe_mode = is_darwin      ? ((mf->local_frame_size >= 4096u) ? 1 : 0)
                       : use_win_chkstk ? ((mf->local_frame_size >= 4096u) ? 3 : 0)
                                        : ((mf->local_frame_size >= 4096u) ? 2 : 0);
            use_push_pop = (probe_mode == 0 && !mf->has_alloca_dyn && n_cs_gp > 0u);
            sub_bytes = use_push_pop ? (mf->local_frame_size - push_bytes) : mf->local_frame_size;
        } else {
            align_req = max_slot_al;
            if (!mf->has_alloca_dyn && (uint64_t)out_al > align_req) {
                align_req = (uint64_t)out_al;
            }
            if ((align_req & (align_req - 1u)) != 0u) {
                uint64_t p2 = 32u;
                while (p2 < align_req && p2 < (UINT64_C(1) << 62u)) p2 <<= 1u;
                align_req = p2;
            }

            /* Keep all align <= 16 slots (including all GP & XMM spill slots) at fixed
             * negative rbp offsets so regalloc multi-operand spill reloads never need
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

            need_vla_out_realign = (mf->has_alloca_dyn && mf->max_out_args_align > 16u);
            if (need_vla_out_realign) {
                cur = pir_frame_align_up_u64(cur, 8u);
                cur += 8u;
                vla_out_sp_off = -(int64_t)cur;
            }

            uint64_t rbp_fixed_size = pir_frame_align_up_u64(cur, 16u);

            if (is_win64 && mf->has_calls && mf->max_out_args_bytes < 32u) {
                mf->max_out_args_bytes = 32u;
            }

            uint64_t out_area_size = 0u;
            if (!mf->has_alloca_dyn && mf->max_out_args_bytes > 0u) {
                out_area_size = pir_frame_align_up_u64(mf->max_out_args_bytes, 16u);
            }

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

            mf->local_frame_size = rbp_fixed_size + aligned_region_size;
            max_sp_drop = mf->local_frame_size + (align_req - 16u);
            probe_mode = is_darwin      ? ((max_sp_drop >= 4096u) ? 1 : 0)
                       : use_win_chkstk ? ((max_sp_drop >= 4096u) ? 3 : 0)
                                        : ((max_sp_drop >= 4096u) ? 2 : 0);
            use_push_pop = (probe_mode == 0 && !mf->has_alloca_dyn && n_cs_gp > 0u);
            sub_bytes = use_push_pop ? (mf->local_frame_size - push_bytes) : mf->local_frame_size;
        }
    }

    MPReg frame_base = omit_fp ? X64_RSP : X64_RBP;
    bool slot_base_via_spill = (need_stack_realign && mf->has_alloca_dyn);
    int64_t inarg_base_off = omit_fp ? (8 + (int64_t)push_bytes + (int64_t)sub_bytes) : 16;

    bool has_prologue = (!omit_fp) || (n_cs_gp > 0u) || (sub_bytes > 0u);
    X64ColdSinkPlan cold_plan;
    memset(&cold_plan, 0, sizeof(cold_plan));
    if (!use_red_zone && has_prologue && !has_dbg && mf->dbg_vars.len == 0u &&
        mf->target->caps.unwind_model != PIR_UNWIND_TABLE &&
        !need_stack_realign && probe_mode == 0 && !mf->is_variadic &&
        !mf->has_alloca_dyn && !mf->has_returns_twice_call &&
        !mf->x64_uses_wide_vec && !mf->x64_ret_wide_vec &&
        mf->max_out_args_align <= 16u && mf->blocks.len >= 2u &&
        x64_plan_cold_sink_sw(mf, is_win64, n_cs_gp, n_cs_fp, &cold_plan)) {
        /* Suppress monolithic mid-function CFI across hot/cold blocks. */
        mf->omit_fp = true;
        mf->x64_prologue_blk = UINT32_MAX;
        uint32_t orig_nb = cold_plan.orig_nblks;
        for (uint32_t v = 0u; v < orig_nb; ++v) {
            uint32_t tbid = cold_plan.tramp_for_r[v];
            if (tbid == UINT32_MAX) continue;
            MBlock tb;
            memset(&tb, 0, sizeof(tb));
            tb.id    = tbid;
            tb.label = "sw_cold_prol";
            emit_x64_prologue(&tb.insts, mf, omit_fp, use_push_pop, need_stack_realign,
                              slot_base_via_spill, probe_mode, sub_bytes, align_req, max_sp_drop,
                              aligned_base_off, cs_gp, n_cs_gp, cs_gp_off,
                              cs_fp, n_cs_fp, cs_fp_off, is_win64_va, is_sysv_va,
                              win_chkstk_sym, 0u);
            PIR_VEC_PUSH(&tb.insts, minst_make_1(MI_X64_JMP, 0u, 0u, mop_block(v)));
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
        (void)x64_try_shrink_wrap(mf, use_red_zone, has_prologue, has_dbg, is_win64,
                                  need_stack_realign, probe_mode,
                                  &prologue_blk, &first_early_blk);
        mf->x64_prologue_blk = prologue_blk;
    }

    /* Compute exact forward dataflow of upper-YMM/ZMM dirtiness so `vzeroupper` is ONLY
     * emitted before calls/exits reachable from a wide (>16B) vector instruction, and never
     * redundantly emitted after a call that already cleared upper YMM bits. */
    bool *ymm_dirty_in = NULL;
    if (mf->x64_uses_wide_vec && mf->blocks.len > 0u) {
        uint32_t nb = mf->blocks.len;
        ymm_dirty_in = (bool *)calloc(nb, sizeof(bool));
        if (!ymm_dirty_in) abort();
        if (mf->pir_fn) {
            for (uint32_t pi = 0u; pi < mf->pir_fn->param_count; ++pi) {
                PirType pty = mf->pir_fn->params[pi].type;
                if (pty.kind == PIR_TYPE_VECTOR && pir_vec_bits(pty.u.vec) > 128u) {
                    ymm_dirty_in[0] = true;
                    break;
                }
            }
        }
        bool changed = true;
        while (changed) {
            changed = false;
            for (uint32_t bi = 0u; bi < nb; ++bi) {
                bool dirty = ymm_dirty_in[bi];
                const MBlock *mb = &mf->blocks.data[bi];
                bool ended_uncond = false;
                for (uint32_t ji = 0u; ji < mb->insts.len; ++ji) {
                    const MInst *mi = &mb->insts.data[ji];
                    if (mi->op == MI_NOP) continue;
                    if (mi->op == MI_X64_VZEROUPPER) {
                        dirty = false;
                        continue;
                    }
                    if (mi->op == MI_X64_CALL || mi->op == MI_X64_CALL_IND ||
                        (is_darwin && mi->op == MI_X64_TLS_ADDR)) {
                        dirty = (mi->aux_width != 0u);
                        continue;
                    }
                    if (mi->width >= 32u) {
                        dirty = true;
                    }
                    if (mi->op == MI_X64_JMP && mi->op_count >= 1u && mi->ops[0].kind == MOP_BLOCK) {
                        uint32_t tb = mi->ops[0].u.block_id;
                        if (dirty && tb < nb && !ymm_dirty_in[tb]) {
                            ymm_dirty_in[tb] = true;
                            changed = true;
                        }
                        ended_uncond = true;
                    } else if (mi->op == MI_X64_JCC && mi->op_count >= 2u && mi->ops[1].kind == MOP_BLOCK) {
                        uint32_t tb = mi->ops[1].u.block_id;
                        if (dirty && tb < nb && !ymm_dirty_in[tb]) {
                            ymm_dirty_in[tb] = true;
                            changed = true;
                        }
                    } else if (mi->op == MI_X64_SWITCH_TBL && mi->op_count >= 2u &&
                               mi->ops[1].kind == MOP_JTABLE) {
                        const MJTable *jt = &mf->jtables.data[mi->ops[1].u.jtable_id];
                        if (dirty) {
                            if (jt->default_blk < nb && !ymm_dirty_in[jt->default_blk]) {
                                ymm_dirty_in[jt->default_blk] = true;
                                changed = true;
                            }
                            for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                                uint32_t tb = jt->targets[e];
                                if (tb < nb && !ymm_dirty_in[tb]) {
                                    ymm_dirty_in[tb] = true;
                                    changed = true;
                                }
                            }
                        }
                        ended_uncond = true;
                    } else if (mi->op == MI_X64_RET || mi->op == MI_X64_TAIL_JMP ||
                               mi->op == MI_X64_TAIL_JMP_IND || mi->op == MI_X64_UD2) {
                        ended_uncond = true;
                    }
                }
                if (dirty && !ended_uncond && bi + 1u < nb && !ymm_dirty_in[bi + 1u]) {
                    ymm_dirty_in[bi + 1u] = true;
                    changed = true;
                }
            }
        }
    }

    /* Plan multi-return epilogue tail-merging: when a full epilogue (excluding `ret`) has >= 3
     * instructions and >= 2 non-early-return MI_X64_RET sites require that exact epilogue, emit
     * ONE shared epilogue block at the end of the function and branch to it with `jmp`.
     * Never merges shrink-wrapped early-return blocks or tail-call sites. */
    uint32_t orig_nblks = mf->blocks.len;
    uint32_t shared_epi_blk     = UINT32_MAX;
    uint32_t shared_epi_vzu_blk = UINT32_MAX;
    if (orig_nblks > 0u) {
        MInstVec tmp_epi = {0};
        emit_x64_epilogue(&tmp_epi, mf, omit_fp, use_push_pop, need_stack_realign,
                          sub_bytes, push_bytes, cs_gp, n_cs_gp, cs_gp_off,
                          cs_fp, n_cs_fp, cs_fp_off, win_chkstk_sym, false, 0u);
        uint32_t epi_len_clean = tmp_epi.len;
        PIR_VEC_FREE(&tmp_epi);
        uint32_t epi_len_vzu = epi_len_clean + 1u;

        uint32_t n_ret_clean = 0u, n_ret_vzu = 0u;
        for (uint32_t b = 0u; b < orig_nblks; ++b) {
            if (b >= first_early_blk && b < prologue_blk) continue;
            if (cold_plan.active && b < cold_plan.orig_nblks && !cold_plan.blk_in_r[b]) continue;
            const MBlock *blk = &mf->blocks.data[b];
            bool dirty = ymm_dirty_in ? ymm_dirty_in[b] : false;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *mi = &blk->insts.data[j];
                if (mi->op == MI_NOP) continue;
                if (mi->op == MI_X64_VZEROUPPER) {
                    dirty = false;
                } else if (mi->width >= 32u) {
                    dirty = true;
                }
                if ((mi->op == MI_X64_CALL || mi->op == MI_X64_CALL_IND ||
                     (is_darwin && mi->op == MI_X64_TLS_ADDR)) &&
                    mf->x64_uses_wide_vec) {
                    dirty = (mi->aux_width != 0u);
                    continue;
                }
                if (mi->op == MI_X64_RET) {
                    bool need_vzu = (mf->x64_uses_wide_vec && dirty && !mf->x64_ret_wide_vec);
                    if (need_vzu) n_ret_vzu++;
                    else          n_ret_clean++;
                }
            }
        }

        uint32_t next_new_blk = orig_nblks;
        if (epi_len_clean >= 3u && (n_ret_clean + n_ret_vzu) >= 2u) {
            if (n_ret_clean == 0u) {
                shared_epi_vzu_blk = next_new_blk++;
            } else if (n_ret_vzu >= 2u) {
                shared_epi_vzu_blk = next_new_blk++;
                shared_epi_blk     = next_new_blk++;
            } else {
                shared_epi_blk = next_new_blk++;
            }
        } else if (epi_len_vzu >= 3u && n_ret_vzu >= 2u) {
            shared_epi_vzu_blk = next_new_blk++;
        }
    }

    /* 3. Rewrite every block: prepend prologue in prologue_blk, expand pseudo-ops,
     *    expand epilogue before RET (except in early_ret blocks). */
    for (uint32_t b = 0u; b < orig_nblks; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};
        bool blk_ymm_dirty = ymm_dirty_in ? ymm_dirty_in[b] : false;

        if ((b == prologue_blk && !cold_plan.active) ||
            (cold_plan.active && b < cold_plan.orig_nblks && cold_plan.blk_prepend[b])) {
            emit_x64_prologue(&out, mf, omit_fp, use_push_pop, need_stack_realign,
                              slot_base_via_spill, probe_mode, sub_bytes, align_req, max_sp_drop,
                              aligned_base_off, cs_gp, n_cs_gp, cs_gp_off,
                              cs_fp, n_cs_fp, cs_fp_off, is_win64_va, is_sysv_va,
                              win_chkstk_sym, 0u);
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) {
                continue;
            }
            if (ins.op == MI_X64_VZEROUPPER) {
                blk_ymm_dirty = false;
            } else if (ins.width >= 32u) {
                blk_ymm_dirty = true;
            }
            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg;
                MPReg s = ins.ops[1].u.preg;
                if (d == s) continue;
                MInst mv = minst_make(pir_x86_is_fp_preg(d) ? MI_X64_MOVX_RR : MI_X64_MOV_RR,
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
                    emit_x64_mem(&out, true, dst, X64_RBP, aligned_base_off, 8u, false, dst, loc);
                    emit_x64_add_off_inplace(&out, dst, off, loc);
                } else {
                    MPReg base = is_al_slot ? X64_RSP : frame_base;
                    emit_x64_lea_off(&out, dst, base, off, loc);
                }
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[sid].fp_offset + extra;
                bool is_al_slot = (need_stack_realign && mf->slots.data[sid].align > 16u);
                uint32_t o0 = out.len;
                if (is_al_slot && slot_base_via_spill) {
                    /* For GP loads, compute address directly in dst (clobbers zero scratch regs).
                     * For FP/SIMD loads (e.g. 32B/64B vector spills), use r11 only (never r10). */
                    MPReg base = pir_x86_is_fp_preg(dst) ? X64_SCRATCH_GP1 : dst;
                    emit_x64_mem(&out, true, base, X64_RBP, aligned_base_off, 8u, false, base, loc);
                    if (!fits_i32(off)) {
                        emit_x64_add_off_inplace(&out, base, off, loc);
                        off = 0;
                    }
                    o0 = out.len;
                    emit_x64_mem_ex(&out, true, dst, base, off, ins.width, ins.is_signed,
                                    ins.aux_lane2, base, loc);
                } else {
                    MPReg base = is_al_slot ? X64_RSP : frame_base;
                    MPReg scratch = pir_x86_is_fp_preg(dst) ? X64_SCRATCH_GP1 : dst;
                    emit_x64_mem_ex(&out, true, dst, base, off, ins.width, ins.is_signed,
                                    ins.aux_lane2, scratch, loc);
                }
                if (ins.is_volatile) {
                    for (uint32_t k = o0; k < out.len; ++k) out.data[k].is_volatile = true;
                }
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[sid].fp_offset + extra;
                bool is_al_slot = (need_stack_realign && mf->slots.data[sid].align > 16u);
                uint32_t o0 = out.len;
                if (ins.ops[0].kind == MOP_IMM) {
                    if (is_al_slot && slot_base_via_spill) {
                        MPReg base = X64_SCRATCH_GP1;
                        emit_x64_mem(&out, true, base, X64_RBP, aligned_base_off, 8u, false, base, loc);
                        if (!fits_i32(off)) {
                            emit_x64_add_off_inplace(&out, base, off, loc);
                            off = 0;
                        }
                        o0 = out.len;
                        PIR_VEC_PUSH(&out, minst_make_3(MI_X64_MOV_MI, ins.width, loc,
                            mop_imm(ins.ops[0].u.imm), mop_preg_use(base), mop_imm(off)));
                    } else {
                        MPReg base = is_al_slot ? X64_RSP : frame_base;
                        if (fits_i32(off)) {
                            PIR_VEC_PUSH(&out, minst_make_3(MI_X64_MOV_MI, ins.width, loc,
                                mop_imm(ins.ops[0].u.imm), mop_preg_use(base), mop_imm(off)));
                        } else {
                            emit_x64_lea_off(&out, X64_SCRATCH_GP0, base, off, loc);
                            PIR_VEC_PUSH(&out, minst_make_3(MI_X64_MOV_MI, ins.width, loc,
                                mop_imm(ins.ops[0].u.imm), mop_preg_use(X64_SCRATCH_GP0), mop_imm(0)));
                        }
                    }
                } else {
                    MPReg src = ins.ops[0].u.preg;
                    if (is_al_slot && slot_base_via_spill) {
                        MPReg base = (src == X64_SCRATCH_GP1) ? X64_SCRATCH_GP0 : X64_SCRATCH_GP1;
                        emit_x64_mem(&out, true, base, X64_RBP, aligned_base_off, 8u, false, base, loc);
                        if (!fits_i32(off)) {
                            emit_x64_add_off_inplace(&out, base, off, loc);
                            off = 0;
                        }
                        o0 = out.len;
                        emit_x64_mem(&out, false, src, base, off, ins.width, false, base, loc);
                    } else {
                        MPReg base = is_al_slot ? X64_RSP : frame_base;
                        MPReg scratch = (src == X64_SCRATCH_GP0) ? X64_SCRATCH_GP1 : X64_SCRATCH_GP0;
                        emit_x64_mem(&out, false, src, base, off, ins.width, false, scratch, loc);
                    }
                }
                if (ins.is_volatile) {
                    for (uint32_t k = o0; k < out.len; ++k) out.data[k].is_volatile = true;
                }
                continue;
            }
            if ((ins.op == MI_X64_VFMADD213_RM || ins.op == MI_X64_FP_RM) &&
                ins.op_count >= 4u && ins.ops[2].kind == MOP_SLOT) {
                uint32_t sid = ins.ops[2].u.slot_id;
                int64_t off = mf->slots.data[sid].fp_offset + ins.ops[3].u.imm;
                bool is_al_slot = (need_stack_realign && mf->slots.data[sid].align > 16u);
                if (is_al_slot && slot_base_via_spill) {
                    MPReg base = X64_SCRATCH_GP1;
                    emit_x64_mem(&out, true, base, X64_RBP, aligned_base_off, 8u, false, base, loc);
                    if (!fits_i32(off)) {
                        emit_x64_add_off_inplace(&out, base, off, loc);
                        off = 0;
                    }
                    ins.ops[2] = mop_preg_use(base);
                    ins.ops[3] = mop_imm(off);
                    PIR_VEC_PUSH(&out, ins);
                } else {
                    MPReg base = is_al_slot ? X64_RSP : frame_base;
                    if (fits_i32(off)) {
                        ins.ops[2] = mop_preg_use(base);
                        ins.ops[3] = mop_imm(off);
                        PIR_VEC_PUSH(&out, ins);
                    } else {
                        emit_x64_lea_off(&out, X64_SCRATCH_GP0, base, off, loc);
                        ins.ops[2] = mop_preg_use(X64_SCRATCH_GP0);
                        ins.ops[3] = mop_imm(0);
                        PIR_VEC_PUSH(&out, ins);
                    }
                }
                if (ins.width >= 32u) blk_ymm_dirty = true;
                continue;
            }
            if ((ins.op == MI_X64_ALU_RM || ins.op == MI_X64_CMP_RM ||
                 ins.op == MI_X64_CMP_MI || ins.op == MI_X64_FP_RM) &&
                ins.op_count >= 3u && ins.ops[1].kind == MOP_SLOT) {
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t off = mf->slots.data[sid].fp_offset + ins.ops[2].u.imm;
                bool is_al_slot = (need_stack_realign && mf->slots.data[sid].align > 16u);
                if (is_al_slot && slot_base_via_spill) {
                    MPReg base = (ins.ops[0].kind == MOP_PREG &&
                                  ins.ops[0].u.preg == X64_SCRATCH_GP1)
                                 ? X64_SCRATCH_GP0 : X64_SCRATCH_GP1;
                    emit_x64_mem(&out, true, base, X64_RBP, aligned_base_off, 8u, false, base, loc);
                    if (!fits_i32(off)) {
                        emit_x64_add_off_inplace(&out, base, off, loc);
                        off = 0;
                    }
                    ins.ops[1] = mop_preg_use(base);
                    ins.ops[2] = mop_imm(off);
                } else {
                    MPReg base = is_al_slot ? X64_RSP : frame_base;
                    if (fits_i32(off)) {
                        ins.ops[1] = mop_preg_use(base);
                        ins.ops[2] = mop_imm(off);
                    } else {
                        MPReg addr_scr = (ins.ops[0].kind == MOP_PREG &&
                                          ins.ops[0].u.preg == X64_SCRATCH_GP0)
                                         ? X64_SCRATCH_GP1 : X64_SCRATCH_GP0;
                        emit_x64_lea_off(&out, addr_scr, base, off, loc);
                        ins.ops[1] = mop_preg_use(addr_scr);
                        ins.ops[2] = mop_imm(0);
                    }
                }
                PIR_VEC_PUSH(&out, ins);
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = inarg_base_off + ins.ops[1].u.imm;
                MPReg scratch = pir_x86_is_fp_preg(dst) ? X64_SCRATCH_GP1 : dst;
                emit_x64_mem(&out, true, dst, frame_base, off, ins.width, ins.is_signed, scratch, loc);
                continue;
            }
            if (ins.op == MI_INARG_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = inarg_base_off + ins.ops[1].u.imm;
                emit_x64_lea_off(&out, dst, frame_base, off, loc);
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                MPReg base = (ins.aux_id == 1u) ? frame_base : X64_RSP;
                int64_t off = (ins.aux_id == 1u) ? (inarg_base_off + ins.ops[1].u.imm) : ins.ops[1].u.imm;
                MPReg scratch = (src == X64_SCRATCH_GP0) ? X64_SCRATCH_GP1 : X64_SCRATCH_GP0;
                emit_x64_mem(&out, false, src, base, off, ins.width, false, scratch, loc);
                continue;
            }
            if (ins.op == MI_COPY_OUTARG_MEM) {
                MPReg src_ptr = ins.ops[0].u.preg;
                int64_t dst_off = ins.ops[1].u.imm;
                uint64_t rem = (uint64_t)ins.aux_id;
                MPReg tmp = (src_ptr == X64_SCRATCH_GP0) ? X64_SCRATCH_GP1 : X64_SCRATCH_GP0;
                MPReg addr_scr = (tmp == X64_SCRATCH_GP0) ? X64_SCRATCH_GP1 : X64_SCRATCH_GP0;
                int64_t cur_off = 0;
                static const uint8_t CHUNKS[4] = { 8u, 4u, 2u, 1u };
                for (uint32_t ci = 0u; ci < 4u && rem > 0u; ++ci) {
                    uint8_t cw = CHUNKS[ci];
                    while (rem >= cw) {
                        emit_x64_mem(&out, true, tmp, src_ptr, cur_off, cw, false, tmp, loc);
                        emit_x64_mem(&out, false, tmp, X64_RSP, dst_off + cur_off, cw, false,
                                     (addr_scr == src_ptr) ? tmp : addr_scr, loc);
                        cur_off += cw;
                        rem     -= cw;
                    }
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn) {
                    if (need_vla_out_realign) {
                        uint64_t bytes = pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, (uint64_t)out_al);
                        int call_probe = (bytes >= 4096u) ? 2 : 0;
                        MInst gsp = minst_make(MI_X64_MOV_RSP, 8u, loc);
                        gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_preg_def(X64_SCRATCH_GP0);
                        PIR_VEC_PUSH(&out, gsp);
                        emit_x64_mem(&out, false, X64_SCRATCH_GP0, X64_RBP, vla_out_sp_off,
                                     8u, false, X64_SCRATCH_GP1, loc);
                        emit_x64_sp_adjust(&out, true, bytes, call_probe, win_chkstk_sym, loc);
                        PIR_VEC_PUSH(&out, minst_make_2(MI_X64_AND_RI, 8u, loc,
                            mop_preg_defuse(X64_RSP), mop_imm(-(int64_t)out_al)));
                    } else {
                        uint64_t bytes = pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, 16u);
                        int call_probe = (bytes >= 4096u) ? 2 : 0;
                        emit_x64_sp_adjust(&out, true, bytes, call_probe, win_chkstk_sym, loc);
                    }
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) {
                    if (need_vla_out_realign) {
                        emit_x64_mem(&out, true, X64_SCRATCH_GP0, X64_RBP, vla_out_sp_off,
                                     8u, false, X64_SCRATCH_GP1, loc);
                        MInst ssp = minst_make(MI_X64_MOV_RSP, 8u, loc);
                        ssp.aux_id = 1u; ssp.op_count = 1u; ssp.ops[0] = mop_preg_use(X64_SCRATCH_GP0);
                        PIR_VEC_PUSH(&out, ssp);
                    } else {
                        uint64_t bytes = pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, 16u);
                        emit_x64_sp_adjust(&out, false, bytes, 0, win_chkstk_sym, loc);
                    }
                }
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap_ptr = ins.ops[0].u.preg;
                MPReg tmp = (ap_ptr == X64_SCRATCH_GP0) ? X64_SCRATCH_GP1 : X64_SCRATCH_GP0;
                if (is_win64) {
                    /* Win64 va_list is a flat 8B char* cursor pointing into [rbp + 16 + va_off]:
                     * slots 0..3 are homed at [rbp+16..40], overflow stack args follow at [rbp+48..]. */
                    uint64_t va_off = (mf->va_fixed_gp < 4u)
                                      ? ((uint64_t)mf->va_fixed_gp * 8u)
                                      : pir_frame_align_up_u64(mf->va_fixed_stack_bytes, 8u);
                    emit_x64_lea_off(&out, tmp, X64_RBP, 16 + (int64_t)va_off, loc);
                    emit_x64_mem(&out, false, tmp, ap_ptr, 0, 8u, false, tmp, loc);
                    continue;
                }
                /* SysV AMD64 va_list:
                 *   @0:  gp_offset (i32) = min(va_fixed_gp, 6) * 8
                 *   @4:  fp_offset (i32) = 48 + min(va_fixed_fp, 8) * 16
                 *   @8:  overflow_arg_area (ptr) = rbp + 16 + align_up(va_fixed_stack_bytes, 8)
                 *   @16: reg_save_area (ptr) = rbp + x64_reg_save_off
                 */
                uint32_t gp_off = (mf->va_fixed_gp < 6u ? mf->va_fixed_gp : 6u) * 8u;
                uint32_t fp_off = 48u + (mf->va_fixed_fp < 8u ? mf->va_fixed_fp : 8u) * 16u;
                uint64_t va_stk = pir_frame_align_up_u64(mf->va_fixed_stack_bytes, 8u);

                PIR_VEC_PUSH(&out, minst_make_2(MI_X64_MOV_RI, 4u, loc,
                    mop_preg_def(tmp), mop_imm((int64_t)gp_off)));
                emit_x64_mem(&out, false, tmp, ap_ptr, 0, 4u, false, tmp, loc);

                PIR_VEC_PUSH(&out, minst_make_2(MI_X64_MOV_RI, 4u, loc,
                    mop_preg_def(tmp), mop_imm((int64_t)fp_off)));
                emit_x64_mem(&out, false, tmp, ap_ptr, 4, 4u, false, tmp, loc);

                emit_x64_lea_off(&out, tmp, X64_RBP, 16 + (int64_t)va_stk, loc);
                emit_x64_mem(&out, false, tmp, ap_ptr, 8, 8u, false, tmp, loc);

                emit_x64_lea_off(&out, tmp, X64_RBP, mf->x64_reg_save_off, loc);
                emit_x64_mem(&out, false, tmp, ap_ptr, 16, 8u, false, tmp, loc);
                continue;
            }
            if ((ins.op == MI_X64_CALL || ins.op == MI_X64_CALL_IND ||
                 (is_darwin && ins.op == MI_X64_TLS_ADDR)) &&
                mf->x64_uses_wide_vec) {
                if (blk_ymm_dirty && ins.aux_width == 0u) {
                    PIR_VEC_PUSH(&out, minst_make(MI_X64_VZEROUPPER, 0u, loc));
                }
                blk_ymm_dirty = (ins.aux_width != 0u);
            }
            if (ins.op == MI_X64_RET || ins.op == MI_X64_TAIL_JMP || ins.op == MI_X64_TAIL_JMP_IND) {
                if ((b >= first_early_blk && b < prologue_blk && ins.op == MI_X64_RET) ||
                    (cold_plan.active && b < cold_plan.orig_nblks && !cold_plan.blk_in_r[b])) {
                    PIR_VEC_PUSH(&out, ins);
                    continue;
                }
                bool keep_wide = (ins.op == MI_X64_RET) ? mf->x64_ret_wide_vec : (ins.aux_width != 0u);
                bool need_vzu  = (mf->x64_uses_wide_vec && blk_ymm_dirty && !keep_wide);
                if (ins.op == MI_X64_RET) {
                    if (need_vzu && shared_epi_vzu_blk != UINT32_MAX) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_X64_JMP, 0u, loc, mop_block(shared_epi_vzu_blk)));
                        continue;
                    }
                    if (!need_vzu && shared_epi_blk != UINT32_MAX) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_X64_JMP, 0u, loc, mop_block(shared_epi_blk)));
                        continue;
                    }
                    if (need_vzu && shared_epi_blk != UINT32_MAX) {
                        PIR_VEC_PUSH(&out, minst_make(MI_X64_VZEROUPPER, 0u, loc));
                        PIR_VEC_PUSH(&out, minst_make_1(MI_X64_JMP, 0u, loc, mop_block(shared_epi_blk)));
                        continue;
                    }
                }
                emit_x64_epilogue(&out, mf, omit_fp, use_push_pop, need_stack_realign,
                                  sub_bytes, push_bytes, cs_gp, n_cs_gp, cs_gp_off,
                                  cs_fp, n_cs_fp, cs_fp_off, win_chkstk_sym, need_vzu, loc);
                PIR_VEC_PUSH(&out, ins);
                continue;
            }

            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
        bool use_avx512 = (mf->target->caps.max_simd_bits >= 512u && mf->target->caps.has_avx512_vl);
        x64_cisc_fold_block(blk, pir_x64_use_vex(mf->target), use_avx512, is_win64);
    }
    free(ymm_dirty_in);
    x64_cold_sink_free(&cold_plan);

    /* Materialize shared epilogue block(s) in exact reserved ID order. */
    if (shared_epi_vzu_blk != UINT32_MAX && shared_epi_blk != UINT32_MAX) {
        MBlock vb;
        memset(&vb, 0, sizeof(vb));
        vb.id    = shared_epi_vzu_blk;
        vb.label = "epilogue_vzu";
        PIR_VEC_PUSH(&vb.insts, minst_make(MI_X64_VZEROUPPER, 0u, 0u));
        PIR_VEC_PUSH(&vb.insts, minst_make_1(MI_X64_JMP, 0u, 0u, mop_block(shared_epi_blk)));
        PIR_VEC_PUSH(&mf->blocks, vb);

        MBlock eb;
        memset(&eb, 0, sizeof(eb));
        eb.id    = shared_epi_blk;
        eb.label = "epilogue";
        emit_x64_epilogue(&eb.insts, mf, omit_fp, use_push_pop, need_stack_realign,
                          sub_bytes, push_bytes, cs_gp, n_cs_gp, cs_gp_off,
                          cs_fp, n_cs_fp, cs_fp_off, win_chkstk_sym, false, 0u);
        PIR_VEC_PUSH(&eb.insts, minst_make(MI_X64_RET, 0u, 0u));
        PIR_VEC_PUSH(&mf->blocks, eb);
    } else if (shared_epi_vzu_blk != UINT32_MAX) {
        MBlock eb;
        memset(&eb, 0, sizeof(eb));
        eb.id    = shared_epi_vzu_blk;
        eb.label = "epilogue";
        emit_x64_epilogue(&eb.insts, mf, omit_fp, use_push_pop, need_stack_realign,
                          sub_bytes, push_bytes, cs_gp, n_cs_gp, cs_gp_off,
                          cs_fp, n_cs_fp, cs_fp_off, win_chkstk_sym, true, 0u);
        PIR_VEC_PUSH(&eb.insts, minst_make(MI_X64_RET, 0u, 0u));
        PIR_VEC_PUSH(&mf->blocks, eb);
    } else if (shared_epi_blk != UINT32_MAX) {
        MBlock eb;
        memset(&eb, 0, sizeof(eb));
        eb.id    = shared_epi_blk;
        eb.label = "epilogue";
        emit_x64_epilogue(&eb.insts, mf, omit_fp, use_push_pop, need_stack_realign,
                          sub_bytes, push_bytes, cs_gp, n_cs_gp, cs_gp_off,
                          cs_fp, n_cs_fp, cs_fp_off, win_chkstk_sym, false, 0u);
        PIR_VEC_PUSH(&eb.insts, minst_make(MI_X64_RET, 0u, 0u));
        PIR_VEC_PUSH(&mf->blocks, eb);
    }

    /* Post-RA intra-block bidirectional redundant-move elimination. */
    pir_mir_elim_redundant_moves(mf, PIR_ARCH_X86_64);

    /* Generalized post-RA switch dispatch tail-duplication (BTB specialization). */
    static const PirMirTailDupOps X64_TAIL_DUP_OPS = {
        .op_jmp                = MI_X64_JMP,
        .op_switch_tbl         = MI_X64_SWITCH_TBL,
        .is_forbidden_disp     = pir_x86_td_forbid_disp,
        .is_forbidden_guard    = pir_x86_td_forbid_guard,
        .is_cond_br            = pir_x86_td_is_cond_br,
        .invert_cond_br        = pir_x86_td_invert_cond_br,
        .max_disp_insts        = 16u,
        .max_guard_insts       = 6u,
        .max_func_cloned_insts = 2400u,
        .allow_cond_br_dup     = true,
        .allow_two_guards      = false,
    };
    pir_mir_tail_dup_switches(mf, &X64_TAIL_DUP_OPS);

    return true;
}
