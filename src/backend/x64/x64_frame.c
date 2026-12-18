/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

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
    bool is_fp = x64_is_fp_preg(reg);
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

static bool x64_kills_scratch(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_X64_JMP: case MI_X64_RET: case MI_X64_TAIL_JMP: case MI_X64_TAIL_JMP_IND:
        case MI_X64_SWITCH_TBL: case MI_X64_UD2:
        case MI_X64_CALL: case MI_X64_CALL_IND:
            return true;
        default:
            return ins->is_call;
    }
}

static bool x64_is_barrier(const MInst *ins) {
    if (x64_kills_scratch(ins)) return true;
    switch ((unsigned)ins->op) {
        case MI_X64_JCC:
        case MI_X64_MFENCE: case MI_X64_ATOMIC_RMW: case MI_X64_ATOMIC_CAS:
        case MI_X64_MOV_RSP: case MI_X64_PUSH: case MI_X64_POP:
        case MI_X64_IDIV: case MI_X64_DIV: case MI_X64_MUL_1: case MI_X64_IMUL_1:
        case MI_X64_MULX: case MI_X64_VZEROUPPER:
        case MI_X64_CQO:
            return true;
        default:
            return false;
    }
}

static bool x64_inst_reads_flags(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_X64_JCC: case MI_X64_SETCC: case MI_X64_CMOVCC:
        case MI_X64_ADC_RR: case MI_X64_ADC_RI: case MI_X64_SBB_RR:
            return true;
        default:
            return false;
    }
}

static bool x64_gp_dead_after_in_blk(const MInst *insts, uint32_t len, uint32_t pos, MPReg r) {
    if (x64_is_fp_preg(r)) return false;
    bool is_scr = (r == X64_SCRATCH_GP0 || r == X64_SCRATCH_GP1);
    for (uint32_t k = pos + 1u; k < len; ++k) {
        const MInst *nx = &insts[k];
        if (nx->op == MI_NOP) continue;
        bool reads = false, writes_full = false;
        for (uint8_t m = 0u; m < nx->op_count; ++m) {
            if (nx->ops[m].kind == MOP_PREG && nx->ops[m].u.preg == r) {
                if (nx->ops[m].is_use) reads = true;
                else if (nx->ops[m].is_def && nx->width >= 4u && nx->op != MI_X64_SETCC) {
                    writes_full = true;
                }
            }
        }
        if (reads) return false;
        if (x64_kills_scratch(nx)) return is_scr;
        if (x64_is_barrier(nx)) return false;
        if (writes_full) return true;
    }
    return is_scr;
}

static bool x64_xmm_dead_after_in_blk(const MInst *insts, uint32_t len, uint32_t pos, MPReg r) {
    if (!x64_is_fp_preg(r)) return false;
    bool is_scr = (r == X64_SCRATCH_FP1 || r == X64_SCRATCH_FP2);
    for (uint32_t k = pos + 1u; k < len; ++k) {
        const MInst *nx = &insts[k];
        if (nx->op == MI_NOP) continue;
        bool reads = false, writes_pure = false;
        for (uint8_t m = 0u; m < nx->op_count; ++m) {
            if (nx->ops[m].kind == MOP_PREG && nx->ops[m].u.preg == r) {
                if (nx->ops[m].is_use) reads = true;
                else if (nx->ops[m].is_def) writes_pure = true;
            }
        }
        if (reads) return false;
        if (x64_kills_scratch(nx)) return is_scr;
        if (x64_is_barrier(nx)) return false;
        if (writes_pure) return true;
    }
    return is_scr;
}

static bool x64_flags_dead_after_in_blk(const MInst *insts, uint32_t len, uint32_t pos) {
    for (uint32_t k = pos + 1u; k < len; ++k) {
        const MInst *nx = &insts[k];
        if (nx->op == MI_NOP) continue;
        if (x64_inst_reads_flags(nx)) return false;
        switch ((unsigned)nx->op) {
            case MI_X64_JMP: case MI_X64_RET:
            case MI_X64_TAIL_JMP: case MI_X64_TAIL_JMP_IND:
            case MI_X64_CMP_RR: case MI_X64_CMP_RI:
            case MI_X64_CMP_RM: case MI_X64_CMP_RM_IDX:
            case MI_X64_CMP_MI: case MI_X64_CMP_MI_IDX:
            case MI_X64_TEST_RR: case MI_X64_TEST_RI:
            case MI_X64_ADD_RR: case MI_X64_ADD_RI: case MI_X64_SUB_RR: case MI_X64_SUB_RI:
            case MI_X64_AND_RR: case MI_X64_AND_RI: case MI_X64_OR_RR:  case MI_X64_OR_RI:
            case MI_X64_XOR_RR: case MI_X64_XOR_RI:
            case MI_X64_ALU_RM: case MI_X64_ALU_RM_IDX: case MI_X64_ALU_MI:
            case MI_X64_UCOMISS: case MI_X64_UCOMISD:
            case MI_X64_CALL: case MI_X64_CALL_IND:
                return true;
            default:
                if (x64_is_barrier(nx)) return false;
                break;
        }
    }
    return true;
}

static bool x64_is_foldable_alu_rr(MOpcode op) {
    return op == MI_X64_ADD_RR || op == MI_X64_SUB_RR || op == MI_X64_AND_RR ||
           op == MI_X64_OR_RR  || op == MI_X64_XOR_RR || op == MI_X64_IMUL_RR;
}

static bool x64_is_foldable_alu_ri(MOpcode op) {
    return op == MI_X64_ADD_RI || op == MI_X64_SUB_RI || op == MI_X64_AND_RI ||
           op == MI_X64_OR_RI  || op == MI_X64_XOR_RI;
}

static bool x64_is_foldable_fp_rr(MOpcode op, uint8_t w) {
    if (w == 4u) {
        return op == MI_X64_ADDSS || op == MI_X64_SUBSS || op == MI_X64_MULSS ||
               op == MI_X64_DIVSS || op == MI_X64_UCOMISS;
    }
    if (w == 8u) {
        return op == MI_X64_ADDSD || op == MI_X64_SUBSD || op == MI_X64_MULSD ||
               op == MI_X64_DIVSD || op == MI_X64_UCOMISD;
    }
    return false;
}

/* Post-RA CISC folding for spill reloads and read-modify-write spill updates. */
static void x64_cisc_fold_block(MBlock *blk) {
    MInst *insts = blk->insts.data;
    uint32_t len = blk->insts.len;
    if (len < 2u) return;

    /* A. Spilled-counter / global RMW folding -> MI_X64_ALU_MI. */
    for (uint32_t j = 0u; j + 2u < len; ++j) {
        MInst *m0 = &insts[j], *m1 = &insts[j + 1u], *m2 = &insts[j + 2u];
        if (m0->is_volatile || m2->is_volatile) continue;
        if (m0->op != MI_X64_MOV_RM || (m0->width != 4u && m0->width != 8u) || m0->is_signed) continue;
        if (m2->op != MI_X64_MOV_MR || m2->width != m0->width) continue;
        if (m0->ops[0].kind != MOP_PREG || m0->ops[2].kind != MOP_IMM) continue;
        if (m2->ops[0].kind != MOP_PREG || m2->ops[2].kind != MOP_IMM) continue;
        MPReg r      = m0->ops[0].u.preg;
        int64_t disp = m0->ops[2].u.imm;
        if (m2->ops[0].u.preg != r || m2->ops[2].u.imm != disp) continue;
        bool same_base = false;
        if (m0->ops[1].kind == MOP_PREG && m2->ops[1].kind == MOP_PREG) {
            same_base = (m0->ops[1].u.preg != r && m0->ops[1].u.preg == m2->ops[1].u.preg);
        } else if (m0->ops[1].kind == MOP_SYM && m2->ops[1].kind == MOP_SYM &&
                   m0->ops[1].u.sym.name && m2->ops[1].u.sym.name) {
            same_base = (m0->ops[1].u.sym.offset == m2->ops[1].u.sym.offset &&
                         strcmp(m0->ops[1].u.sym.name, m2->ops[1].u.sym.name) == 0);
        }
        if (!same_base) continue;

        MOpcode alu_ri = MI_NOP;
        int64_t imm = 0;
        if (x64_is_foldable_alu_ri(m1->op) && m1->width == m0->width &&
            m1->ops[0].kind == MOP_PREG && m1->ops[0].u.preg == r &&
            m1->ops[1].kind == MOP_IMM && fits_i32(m1->ops[1].u.imm)) {
            alu_ri = m1->op;
            imm    = m1->ops[1].u.imm;
        } else if (m1->op == MI_X64_LEA && m1->aux_id == 0u &&
                   (m1->width == m0->width || (m0->width == 4u && m1->width == 8u)) &&
                   m1->ops[0].kind == MOP_PREG && m1->ops[0].u.preg == r &&
                   m1->ops[1].kind == MOP_PREG && m1->ops[1].u.preg == r &&
                   m1->ops[2].kind == MOP_IMM && fits_i32(m1->ops[2].u.imm) &&
                   x64_flags_dead_after_in_blk(insts, len, j + 2u)) {
            alu_ri = MI_X64_ADD_RI;
            imm    = m1->ops[2].u.imm;
        }
        if (alu_ri == MI_NOP) continue;
        if (!x64_gp_dead_after_in_blk(insts, len, j + 2u, r)) continue;

        MInst rmw = minst_make_3(MI_X64_ALU_MI, m0->width, m1->loc_idx,
            mop_imm(imm), m0->ops[1], mop_imm(disp));
        rmw.aux_id = (uint32_t)alu_ri;
        *m0 = rmw;
        m1->op = MI_NOP; m1->op_count = 0u;
        m2->op = MI_NOP; m2->op_count = 0u;
        j += 2u;
    }

    uint32_t w = 0u;
    for (uint32_t j = 0u; j < len; ++j) {
        if (insts[j].op != MI_NOP) insts[w++] = insts[j];
    }
    len = w;
    blk->insts.len = len;
    if (len < 2u) return;

    /* B. Spill-reload + ALU / CMP / FP folding. */
    for (uint32_t j = 0u; j < len; ++j) {
        MInst *cur = &insts[j];
        if (cur->op == MI_X64_MOV_RR && cur->width == 8u &&
            cur->ops[0].kind == MOP_PREG && cur->ops[1].kind == MOP_PREG &&
            cur->ops[0].u.preg == cur->ops[1].u.preg) {
            cur->op = MI_NOP; cur->op_count = 0u;
            continue;
        }
        if (j + 1u >= len) continue;
        MInst *ld = cur;
        MInst *nx = &insts[j + 1u];
        if (ld->op == MI_NOP || nx->op == MI_NOP || ld->is_volatile || nx->is_volatile) continue;

        if ((ld->op == MI_X64_MOV_RM || ld->op == MI_X64_MOV_RM_IDX) &&
            (ld->width == 4u || ld->width == 8u) && !ld->is_signed &&
            ld->ops[0].kind == MOP_PREG &&
            ((ld->op == MI_X64_MOV_RM &&
              (ld->ops[1].kind == MOP_PREG || ld->ops[1].kind == MOP_SYM) &&
              ld->ops[2].kind == MOP_IMM) ||
             (ld->op == MI_X64_MOV_RM_IDX && ld->ops[1].kind == MOP_PREG &&
              ld->ops[2].kind == MOP_PREG && ld->ops[3].kind == MOP_IMM))) {
            MPReg r_s = ld->ops[0].u.preg;
            bool is_idx = (ld->op == MI_X64_MOV_RM_IDX);
            uint8_t lw = ld->width;

            if (x64_is_foldable_alu_rr(nx->op) && nx->width == lw &&
                nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                nx->ops[1].u.preg == r_s && nx->ops[0].u.preg != r_s &&
                x64_gp_dead_after_in_blk(insts, len, j + 1u, r_s)) {
                MInst fm = is_idx
                    ? minst_make_4(MI_X64_ALU_RM_IDX, lw, nx->loc_idx,
                        nx->ops[0], ld->ops[1], ld->ops[2], ld->ops[3])
                    : minst_make_3(MI_X64_ALU_RM, lw, nx->loc_idx,
                        nx->ops[0], ld->ops[1], ld->ops[2]);
                fm.aux_id    = (uint32_t)nx->op;
                fm.aux_width = ld->aux_width;
                *ld = fm;
                nx->op = MI_NOP; nx->op_count = 0u;
                j++;
                continue;
            }
            if (nx->op == MI_X64_CMP_RR && nx->width == lw &&
                nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                ((nx->ops[1].u.preg == r_s && nx->ops[0].u.preg != r_s) ||
                 (nx->ops[0].u.preg == r_s && nx->ops[1].u.preg != r_s)) &&
                x64_gp_dead_after_in_blk(insts, len, j + 1u, r_s)) {
                bool mem_lhs = (nx->ops[0].u.preg == r_s);
                MOperand reg_op = mem_lhs ? nx->ops[1] : nx->ops[0];
                MInst fm = is_idx
                    ? minst_make_4(MI_X64_CMP_RM_IDX, lw, nx->loc_idx,
                        reg_op, ld->ops[1], ld->ops[2], ld->ops[3])
                    : minst_make_3(MI_X64_CMP_RM, lw, nx->loc_idx,
                        reg_op, ld->ops[1], ld->ops[2]);
                fm.aux_id    = mem_lhs ? 1u : 0u;
                fm.aux_width = ld->aux_width;
                *ld = fm;
                nx->op = MI_NOP; nx->op_count = 0u;
                j++;
                continue;
            }
            if (!is_idx && nx->op == MI_X64_CMP_RI && nx->width == lw &&
                nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == r_s &&
                nx->ops[1].kind == MOP_IMM && fits_i32(nx->ops[1].u.imm) &&
                x64_gp_dead_after_in_blk(insts, len, j + 1u, r_s)) {
                *ld = minst_make_3(MI_X64_CMP_MI, lw, nx->loc_idx,
                    nx->ops[1], ld->ops[1], ld->ops[2]);
                nx->op = MI_NOP; nx->op_count = 0u;
                j++;
                continue;
            }
        }

        if ((ld->op == MI_X64_MOVX_RM || ld->op == MI_X64_MOVX_RM_IDX) &&
            (ld->width == 4u || ld->width == 8u) && ld->aux_lane2 == 0u &&
            ld->ops[0].kind == MOP_PREG &&
            ((ld->op == MI_X64_MOVX_RM &&
              (ld->ops[1].kind == MOP_PREG || ld->ops[1].kind == MOP_SYM) &&
              ld->ops[2].kind == MOP_IMM) ||
             (ld->op == MI_X64_MOVX_RM_IDX && ld->ops[1].kind == MOP_PREG &&
              ld->ops[2].kind == MOP_PREG && ld->ops[3].kind == MOP_IMM))) {
            MPReg x_s = ld->ops[0].u.preg;
            bool is_idx = (ld->op == MI_X64_MOVX_RM_IDX);
            if (x64_is_foldable_fp_rr(nx->op, ld->width) &&
                nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                nx->ops[1].u.preg == x_s && nx->ops[0].u.preg != x_s &&
                x64_xmm_dead_after_in_blk(insts, len, j + 1u, x_s)) {
                MInst fm = is_idx
                    ? minst_make_4(MI_X64_FP_RM_IDX, ld->width, nx->loc_idx,
                        nx->ops[0], ld->ops[1], ld->ops[2], ld->ops[3])
                    : minst_make_3(MI_X64_FP_RM, ld->width, nx->loc_idx,
                        nx->ops[0], ld->ops[1], ld->ops[2]);
                fm.aux_id    = (uint32_t)nx->op;
                fm.aux_width = ld->aux_width;
                *ld = fm;
                nx->op = MI_NOP; nx->op_count = 0u;
                j++;
                continue;
            }
        }
    }

    w = 0u;
    for (uint32_t j = 0u; j < len; ++j) {
        if (insts[j].op != MI_NOP) insts[w++] = insts[j];
    }
    blk->insts.len = w;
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
#define X64_SW_MPREG_NONE ((MPReg)0xFFu)
#define X64_SW_MAX_B0     24u
#define X64_SW_MAX_EARLY  8u
#define X64_SW_MAX_COPIES 8u

static bool x64_sw_is_cs_gp(MPReg p, bool is_win64) {
    if (x64_is_fp_preg(p)) return false;
    if (p == X64_RBX || p == X64_R12 || p == X64_R13 || p == X64_R14 || p == X64_R15) return true;
    if (is_win64 && (p == X64_RSI || p == X64_RDI)) return true;
    return false;
}

static bool x64_sw_is_cs_fp(MPReg p, bool is_win64) {
    return is_win64 && x64_is_fp_preg(p) && x64_reg_num(p) >= 6u && x64_reg_num(p) <= 15u;
}

static bool x64_sw_is_safe_arg_gp(MPReg p, bool is_win64) {
    if (x64_is_fp_preg(p)) return false;
    if (p == X64_RAX || p == X64_RCX || p == X64_RDX || p == X64_R8 || p == X64_R9) return true;
    if (!is_win64 && (p == X64_RSI || p == X64_RDI)) return true;
    return false;
}

static bool x64_sw_check_gp_reg(MPReg p) {
    return p != X64_RSP && p != X64_RBP && p != X64_SCRATCH_GP0 && p != X64_SCRATCH_GP1;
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

static bool x64_sw_check_early_insts(const MBlock *blk, uint32_t count, bool is_win64,
                                     const MPReg cs_map[16], const uint8_t cs_map_w[16],
                                     uint32_t *clobbered_gp) {
    for (uint32_t j = 0u; j < count; ++j) {
        const MInst *ins = &blk->insts.data[j];
        if (!x64_sw_inst_allowed(ins, false)) return false;

        /* Pass 1: validate all register uses before recording defs of this inst. */
        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            const MOperand *op = &ins->ops[k];
            if (op->kind != MOP_PREG || !op->is_use) continue;
            MPReg p = op->u.preg;
            if (x64_is_fp_preg(p)) {
                if (x64_sw_is_cs_fp(p, is_win64)) return false;
                continue;
            }
            if (!x64_sw_check_gp_reg(p)) return false;
            if (x64_sw_is_cs_gp(p, is_win64)) {
                uint32_t r = x64_reg_num(p);
                if (r >= 16u || cs_map[r] == X64_SW_MPREG_NONE) return false;
                uint32_t sr = x64_reg_num(cs_map[r]);
                if ((*clobbered_gp & (1u << sr)) != 0u) return false;
                if (cs_map_w[r] == 4u &&
                    (ins->width > 4u || ins->op == MI_X64_MOV_RM || ins->op == MI_X64_LEA)) {
                    return false;
                }
            }
        }
        /* Pass 2: validate all register defs and track clobbered caller-saved GP regs. */
        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            const MOperand *op = &ins->ops[k];
            if (op->kind != MOP_PREG || !op->is_def) continue;
            MPReg p = op->u.preg;
            if (x64_is_fp_preg(p)) {
                if (x64_sw_is_cs_fp(p, is_win64)) return false;
                continue;
            }
            if (x64_sw_is_cs_gp(p, is_win64) || !x64_sw_check_gp_reg(p)) return false;
            uint32_t r = x64_reg_num(p);
            if (r < 16u) *clobbered_gp |= (1u << r);
        }
    }
    return true;
}

static bool x64_sw_check_early_blk(const MFunc *mf, uint32_t cand_id, bool is_win64,
                                   const MPReg cs_map[16], const uint8_t cs_map_w[16],
                                   uint32_t *out_hop2) {
    *out_hop2 = UINT32_MAX;
    const MBlock *eb = &mf->blocks.data[cand_id];
    uint32_t elen = eb->insts.len;
    if (elen == 0u || elen > X64_SW_MAX_EARLY) return false;

    uint32_t clobbered_gp = 0u;
    const MInst *last = &eb->insts.data[elen - 1u];
    if (last->op == MI_X64_RET) {
        return x64_sw_check_early_insts(eb, elen - 1u, is_win64, cs_map, cs_map_w, &clobbered_gp);
    }
    /* Allow a 1-hop edge-split block (`MI_COPY...; jmp ret_blk`) jumping to a leaf RET block. */
    if (last->op == MI_X64_JMP && last->op_count == 1u && last->ops[0].kind == MOP_BLOCK) {
        uint32_t nxt = last->ops[0].u.block_id;
        if (nxt == 0u || nxt == cand_id || nxt >= mf->blocks.len) return false;
        const MBlock *eb2 = &mf->blocks.data[nxt];
        uint32_t elen2 = eb2->insts.len;
        if (elen2 == 0u || (elen - 1u) + elen2 > X64_SW_MAX_EARLY) return false;
        if (eb2->insts.data[elen2 - 1u].op != MI_X64_RET) return false;
        if (!x64_sw_check_early_insts(eb, elen - 1u, is_win64, cs_map, cs_map_w, &clobbered_gp)) return false;
        if (!x64_sw_check_early_insts(eb2, elen2 - 1u, is_win64, cs_map, cs_map_w, &clobbered_gp)) return false;
        *out_hop2 = nxt;
        return true;
    }
    return false;
}

static void x64_sw_rewrite_inst(MInst *ins, bool is_win64, const MPReg cs_map[16]) {
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use &&
            x64_sw_is_cs_gp(ins->ops[k].u.preg, is_win64)) {
            uint32_t r = x64_reg_num(ins->ops[k].u.preg);
            if (r < 16u && cs_map[r] != X64_SW_MPREG_NONE) {
                ins->ops[k].u.preg = cs_map[r];
            }
        }
    }
}

static bool x64_try_shrink_wrap(MFunc *mf, bool omit_fp, bool has_dbg, bool is_win64,
                                bool need_stack_realign, int probe_mode) {
    if (omit_fp || has_dbg || mf->dbg_vars.len > 0u || need_stack_realign ||
        probe_mode != 0 || mf->is_variadic || mf->has_alloca_dyn ||
        mf->has_returns_twice_call || mf->x64_uses_wide_vec || mf->x64_ret_wide_vec ||
        mf->max_out_args_align > 16u || mf->blocks.len < 2u) {
        return false;
    }

    /* Block 0 must have no incoming edges from any block or jump table. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id == 0u) {
                    return false;
                }
            }
        }
    }
    for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
        const MJTable *tbl = &mf->jtables.data[jt];
        for (uint32_t k = 0u; k < tbl->num_entries; ++k) {
            if (tbl->targets[k] == 0u) return false;
        }
    }

    const MBlock *b0 = &mf->blocks.data[0];
    uint32_t len0 = b0->insts.len;
    if (len0 < 2u || len0 > X64_SW_MAX_B0) return false;

    const MInst *br_c = &b0->insts.data[len0 - 2u];
    const MInst *br_u = &b0->insts.data[len0 - 1u];
    if (br_c->op != MI_X64_JCC || br_c->op_count != 2u || br_c->ops[1].kind != MOP_BLOCK ||
        br_u->op != MI_X64_JMP || br_u->op_count != 1u || br_u->ops[0].kind != MOP_BLOCK) {
        return false;
    }
    uint32_t t_blk = br_c->ops[1].u.block_id;
    uint32_t f_blk = br_u->ops[0].u.block_id;
    if (t_blk == 0u || f_blk == 0u || t_blk == f_blk ||
        t_blk >= mf->blocks.len || f_blk >= mf->blocks.len) {
        return false;
    }

    MPReg   cs_map[16];
    uint8_t cs_map_w[16];
    for (uint32_t r = 0u; r < 16u; ++r) {
        cs_map[r]   = X64_SW_MPREG_NONE;
        cs_map_w[r] = 0u;
    }
    bool     is_def_copy[X64_SW_MAX_B0];
    memset(is_def_copy, 0, sizeof(is_def_copy));
    MInst    def_copies[X64_SW_MAX_COPIES];
    uint32_t n_def_copies = 0u;
    uint32_t written_gp = 0u;
    uint32_t src_gp     = 0u;

    for (uint32_t j = 0u; j + 1u < len0; ++j) {
        const MInst *ins = &b0->insts.data[j];
        bool is_last_br = (j + 2u == len0);
        if (!x64_sw_inst_allowed(ins, is_last_br)) return false;

        if (!is_last_br && (ins->op == MI_COPY || ins->op == MI_X64_MOV_RR) &&
            (ins->width == 4u || ins->width == 8u) && ins->op_count == 2u &&
            ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
            x64_sw_is_cs_gp(ins->ops[0].u.preg, is_win64)) {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            uint32_t dn = x64_reg_num(d);
            uint32_t sn = x64_reg_num(s);
            if (!x64_sw_is_safe_arg_gp(s, is_win64) || dn >= 16u || sn >= 16u ||
                cs_map[dn] != X64_SW_MPREG_NONE || (written_gp & (1u << sn)) != 0u ||
                n_def_copies >= X64_SW_MAX_COPIES) {
                return false;
            }
            cs_map[dn]     = s;
            cs_map_w[dn]   = ins->width;
            is_def_copy[j] = true;
            src_gp        |= (1u << sn);
            def_copies[n_def_copies++] = *ins;
            continue;
        }

        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            const MOperand *op = &ins->ops[k];
            if (op->kind != MOP_PREG) continue;
            MPReg p = op->u.preg;
            if (x64_is_fp_preg(p)) {
                if (x64_sw_is_cs_fp(p, is_win64)) return false;
                continue;
            }
            if (!x64_sw_check_gp_reg(p)) return false;
            uint32_t r = x64_reg_num(p);
            if (op->is_def) {
                if (x64_sw_is_cs_gp(p, is_win64)) return false;
                if (r < 16u && (src_gp & (1u << r)) != 0u) return false;
                if (r < 16u) written_gp |= (1u << r);
            }
            if (op->is_use && x64_sw_is_cs_gp(p, is_win64)) {
                if (r >= 16u || cs_map[r] == X64_SW_MPREG_NONE) return false;
                if (cs_map_w[r] == 4u &&
                    (ins->width > 4u || ins->op == MI_X64_MOV_RM || ins->op == MI_X64_LEA)) {
                    return false;
                }
            }
        }
    }
    if ((written_gp & src_gp) != 0u) return false;

    uint32_t early_orig = 0u, slow_orig = 0u, early_hop2 = UINT32_MAX;
    bool early_is_true = false;
    if (x64_sw_check_early_blk(mf, t_blk, is_win64, cs_map, cs_map_w, &early_hop2)) {
        early_orig    = t_blk;
        slow_orig     = f_blk;
        early_is_true = true;
    } else if (x64_sw_check_early_blk(mf, f_blk, is_win64, cs_map, cs_map_w, &early_hop2)) {
        early_orig    = f_blk;
        slow_orig     = t_blk;
        early_is_true = false;
    } else {
        return false;
    }

    MInstVec b0_new = {0};
    for (uint32_t j = 0u; j + 2u < len0; ++j) {
        if (is_def_copy[j]) continue;
        MInst mi = b0->insts.data[j];
        x64_sw_rewrite_inst(&mi, is_win64, cs_map);
        PIR_VEC_PUSH(&b0_new, mi);
    }
    MInst new_brc = *br_c;
    new_brc.ops[1].u.block_id = early_is_true ? 1u : 2u;
    PIR_VEC_PUSH(&b0_new, new_brc);
    MInst new_bru = *br_u;
    new_bru.ops[0].u.block_id = early_is_true ? 2u : 1u;
    PIR_VEC_PUSH(&b0_new, new_bru);

    MInstVec early_insts = {0};
    const MBlock *eb = &mf->blocks.data[early_orig];
    if (early_hop2 == UINT32_MAX) {
        for (uint32_t j = 0u; j < eb->insts.len; ++j) {
            MInst mi = eb->insts.data[j];
            x64_sw_rewrite_inst(&mi, is_win64, cs_map);
            PIR_VEC_PUSH(&early_insts, mi);
        }
    } else {
        for (uint32_t j = 0u; j + 1u < eb->insts.len; ++j) {
            MInst mi = eb->insts.data[j];
            x64_sw_rewrite_inst(&mi, is_win64, cs_map);
            PIR_VEC_PUSH(&early_insts, mi);
        }
        const MBlock *eb2 = &mf->blocks.data[early_hop2];
        for (uint32_t j = 0u; j < eb2->insts.len; ++j) {
            MInst mi = eb2->insts.data[j];
            x64_sw_rewrite_inst(&mi, is_win64, cs_map);
            PIR_VEC_PUSH(&early_insts, mi);
        }
    }

    MInstVec prol_insts = {0};
    for (uint32_t c = 0u; c < n_def_copies; ++c) {
        PIR_VEC_PUSH(&prol_insts, def_copies[c]);
    }
    PIR_VEC_PUSH(&prol_insts, minst_make_1(MI_X64_JMP, 0u, 0u, mop_block(slow_orig + 2u)));

    uint32_t old_n = mf->blocks.len;
    MBlock zblk;
    memset(&zblk, 0, sizeof(zblk));
    PIR_VEC_PUSH(&mf->blocks, zblk);
    PIR_VEC_PUSH(&mf->blocks, zblk);
    memmove(&mf->blocks.data[3], &mf->blocks.data[1], (size_t)(old_n - 1u) * sizeof(MBlock));

    PIR_VEC_FREE(&mf->blocks.data[0].insts);
    mf->blocks.data[0].insts = b0_new;

    memset(&mf->blocks.data[1], 0, sizeof(MBlock));
    mf->blocks.data[1].id    = 1u;
    mf->blocks.data[1].label = "sw_early_ret";
    mf->blocks.data[1].insts = early_insts;

    memset(&mf->blocks.data[2], 0, sizeof(MBlock));
    mf->blocks.data[2].id    = 2u;
    mf->blocks.data[2].label = "sw_prologue";
    mf->blocks.data[2].insts = prol_insts;

    for (uint32_t b = 3u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        blk->id = b;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id >= 1u) {
                    ins->ops[k].u.block_id += 2u;
                }
            }
        }
    }
    for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
        MJTable *tbl = &mf->jtables.data[jt];
        for (uint32_t k = 0u; k < tbl->num_entries; ++k) {
            if (tbl->targets[k] >= 1u) tbl->targets[k] += 2u;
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

    /* 1. Collect used callee-saved GP registers (SysV: rbx,r12..r15; Win64: +rsi,rdi)
     *    and Win64 callee-saved 128-bit XMM registers (xmm6..xmm15). */
    static const MPReg CS_SYSV[5]  = { X64_RBX, X64_R12, X64_R13, X64_R14, X64_R15 };
    static const MPReg CS_WIN64[7] = { X64_RBX, X64_RSI, X64_RDI, X64_R12, X64_R13, X64_R14, X64_R15 };
    const MPReg *cs_cand = is_win64 ? CS_WIN64 : CS_SYSV;
    uint32_t     n_cand  = is_win64 ? 7u : 5u;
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

    /* 2. Check if this is a clean leaf function eligible for frame-pointer omission
     *    (zero-frame leaf, or SysV AMD64 128-byte Red Zone leaf). */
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
    bool omit_fp = false;
    if (!has_dbg && is_leaf && max_slot_al <= 16u) {
        if (mf->slots.len == 0u) {
            omit_fp = true;
            mf->local_frame_size = 0u;
        } else if (!is_win64) {
            /* Try SysV AMD64 128-byte Red Zone below RSP (after pushing n_cs_gp regs).
             * On entry RSP == 16k+8; after n_cs_gp pushes RSP%16 == 8 iff n_cs_gp is even. */
            int64_t rz_bias = ((n_cs_gp & 1u) == 0u && max_slot_al == 16u) ? 8 : 0;
            uint64_t rz_cur = (uint64_t)rz_bias;
            pir_frame_layout_slots_neg(mf, &rz_cur, rz_bias, 1u, 0u, 64u);
            if ((rz_cur - (uint64_t)rz_bias) <= 128u) {
                omit_fp = true;
                mf->local_frame_size = 0u;
            }
        }
    }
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

    if (!omit_fp) {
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
    int64_t inarg_base_off = omit_fp ? (8 + (int64_t)push_bytes) : 16;

    bool shrink_wrapped = x64_try_shrink_wrap(mf, omit_fp, has_dbg, is_win64,
                                              need_stack_realign, probe_mode);
    uint32_t prologue_blk  = shrink_wrapped ? 2u : 0u;
    uint32_t early_ret_blk = shrink_wrapped ? 1u : UINT32_MAX;

    /* 3. Rewrite every block: prepend prologue in prologue_blk, expand pseudo-ops,
     *    expand epilogue before RET (except in early_ret_blk). */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == prologue_blk) {
            uint32_t ploc = 0u;

            if (omit_fp) {
                for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_X64_PUSH, 8u, ploc, mop_preg_use(cs_gp[i])));
                }
            } else {
                /* push rbp; mov rbp, rsp (establishes 16B-aligned frame pointer chain) */
                PIR_VEC_PUSH(&out, minst_make_1(MI_X64_PUSH, 8u, ploc, mop_preg_use(X64_RBP)));

                MInst set_fp = minst_make_1(MI_X64_MOV_RSP, 8u, ploc, mop_preg_def(X64_RBP));
                set_fp.aux_id   = 0u;
                PIR_VEC_PUSH(&out, set_fp);

                if (use_push_pop) {
                    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_X64_PUSH, 8u, ploc, mop_preg_use(cs_gp[i])));
                    }
                    emit_x64_sp_adjust(&out, true, sub_bytes, 0, win_chkstk_sym, ploc);
                } else if (need_stack_realign && probe_mode != 0) {
                    /* Probe down to worst-case aligned RSP, then step back before masking down. */
                    emit_x64_sp_adjust(&out, true, max_sp_drop, probe_mode, win_chkstk_sym, ploc);
                    emit_x64_sp_adjust(&out, false, align_req - 16u, 0, win_chkstk_sym, ploc);
                } else {
                    /* Allocate local frame (with stack probing on macOS/Windows/Linux) */
                    emit_x64_sp_adjust(&out, true, mf->local_frame_size, probe_mode, win_chkstk_sym, ploc);
                }
                if (need_stack_realign) {
                    emit_x64_align_rsp(&out, align_req, ploc);
                    if (slot_base_via_spill) {
                        MInst gsp = minst_make(MI_X64_MOV_RSP, 8u, ploc);
                        gsp.aux_id = 0u; gsp.op_count = 1u; gsp.ops[0] = mop_preg_def(X64_SCRATCH_GP0);
                        PIR_VEC_PUSH(&out, gsp);
                        emit_x64_mem(&out, false, X64_SCRATCH_GP0, X64_RBP, aligned_base_off,
                                     8u, false, X64_SCRATCH_GP1, ploc);
                    }
                } else if (!mf->has_alloca_dyn && mf->max_out_args_align > 16u) {
                    /* Realign RSP down for >16B-aligned outgoing SysV stack arguments (e.g. _Alignas(32)). */
                    PIR_VEC_PUSH(&out, minst_make_2(MI_X64_AND_RI, 8u, ploc,
                        mop_preg_defuse(X64_RSP), mop_imm(-(int64_t)mf->max_out_args_align)));
                }

                /* Save callee-saved GP registers at fixed negative rbp offsets (when not pushed) */
                if (!use_push_pop) {
                    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                        emit_x64_mem(&out, false, cs_gp[i], X64_RBP, cs_gp_off[i],
                                     8u, false, X64_SCRATCH_GP0, ploc);
                    }
                }

                /* Save Win64 callee-saved 128-bit XMM registers (xmm6..xmm15). */
                for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                    emit_x64_mem(&out, false, cs_fp[i], X64_RBP, cs_fp_off[i],
                                 16u, false, X64_SCRATCH_GP0, ploc);
                }

                /* Win64 variadic prologue: home rcx, rdx, r8, r9 into caller's 32B shadow space [rbp+16..40]. */
                if (is_win64_va) {
                    static const MPReg WIN64_GP[4] = { X64_RCX, X64_RDX, X64_R8, X64_R9 };
                    for (uint32_t r = mf->va_fixed_gp; r < 4u; ++r) {
                        emit_x64_mem(&out, false, WIN64_GP[r], X64_RBP, 16 + (int64_t)(r * 8u),
                                     8u, false, X64_SCRATCH_GP0, ploc);
                    }
                }

                /* SysV AMD64 variadic prologue: save GP arg regs + XMM0..XMM7 into register save area. */
                if (is_sysv_va) {
                    static const MPReg SYSV_GP[6] = {
                        X64_RDI, X64_RSI, X64_RDX, X64_RCX, X64_R8, X64_R9
                    };
                    for (uint32_t r = 0u; r < 6u; ++r) {
                        emit_x64_mem(&out, false, SYSV_GP[r], X64_RBP,
                                     mf->x64_reg_save_off + (int64_t)(r * 8u),
                                     8u, false, X64_SCRATCH_GP0, ploc);
                    }
                    for (uint32_t r = 0u; r < 8u; ++r) {
                        emit_x64_mem(&out, false, X64_XMM(r), X64_RBP,
                                     mf->x64_reg_save_off + 48 + (int64_t)(r * 16u),
                                     16u, false, X64_SCRATCH_GP0, ploc);
                    }
                }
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
                MInst mv = minst_make(x64_is_fp_preg(d) ? MI_X64_MOVX_RR : MI_X64_MOV_RR,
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
                    MPReg base = x64_is_fp_preg(dst) ? X64_SCRATCH_GP1 : dst;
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
                    MPReg scratch = x64_is_fp_preg(dst) ? X64_SCRATCH_GP1 : dst;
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
            if (ins.op == MI_X64_VFMADD213_RM && ins.op_count >= 4u && ins.ops[2].kind == MOP_SLOT) {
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
                MPReg scratch = x64_is_fp_preg(dst) ? X64_SCRATCH_GP1 : dst;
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
                mf->x64_uses_wide_vec && ins.aux_width == 0u) {
                PIR_VEC_PUSH(&out, minst_make(MI_X64_VZEROUPPER, 0u, loc));
            }
            if (ins.op == MI_X64_RET || ins.op == MI_X64_TAIL_JMP || ins.op == MI_X64_TAIL_JMP_IND) {
                if (b == early_ret_blk && ins.op == MI_X64_RET) {
                    PIR_VEC_PUSH(&out, ins);
                    continue;
                }
                bool keep_wide = (ins.op == MI_X64_RET) ? mf->x64_ret_wide_vec : (ins.aux_width != 0u);
                if (mf->x64_uses_wide_vec && !keep_wide) {
                    PIR_VEC_PUSH(&out, minst_make(MI_X64_VZEROUPPER, 0u, loc));
                }
                if (omit_fp) {
                    for (uint32_t i = n_cs_gp; i-- > 0u; ) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_X64_POP, 8u, loc, mop_preg_def(cs_gp[i])));
                    }
                    PIR_VEC_PUSH(&out, ins);
                    continue;
                }
                /* Restore Win64 callee-saved XMM registers */
                for (uint32_t i = n_cs_fp; i-- > 0u; ) {
                    emit_x64_mem(&out, true, cs_fp[i], X64_RBP, cs_fp_off[i],
                                 16u, false, X64_SCRATCH_GP0, loc);
                }
                if (use_push_pop) {
                    if (mf->max_out_args_align > 16u || need_stack_realign) {
                        emit_x64_lea_off(&out, X64_RSP, X64_RBP, -(int64_t)push_bytes, loc);
                    } else {
                        emit_x64_sp_adjust(&out, false, sub_bytes, 0, win_chkstk_sym, loc);
                    }
                    for (uint32_t i = n_cs_gp; i-- > 0u; ) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_X64_POP, 8u, loc, mop_preg_def(cs_gp[i])));
                    }
                } else {
                    /* Restore callee-saved GP registers */
                    for (uint32_t i = n_cs_gp; i-- > 0u; ) {
                        emit_x64_mem(&out, true, cs_gp[i], X64_RBP, cs_gp_off[i],
                                     8u, false, X64_SCRATCH_GP0, loc);
                    }
                    if (mf->local_frame_size > 0u || mf->has_alloca_dyn || need_stack_realign) {
                        MInst rst_sp = minst_make_1(MI_X64_MOV_RSP, 8u, loc, mop_preg_use(X64_RBP));
                        rst_sp.aux_id   = 1u;
                        PIR_VEC_PUSH(&out, rst_sp);
                    }
                }
                PIR_VEC_PUSH(&out, minst_make_1(MI_X64_POP, 8u, loc, mop_preg_def(X64_RBP)));

                PIR_VEC_PUSH(&out, ins);
                continue;
            }

            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
        x64_cisc_fold_block(blk);
    }

    return true;
}
