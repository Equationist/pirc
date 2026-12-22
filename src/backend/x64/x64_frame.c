/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/asm_common.h"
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
        case MI_X64_ADC_RR: case MI_X64_ADC_RI:
        case MI_X64_SBB_RR: case MI_X64_SBB_RI:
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
        if (nx->op == MI_X64_JCC && is_scr) continue;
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
        if (nx->op == MI_X64_JCC && is_scr) continue;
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
            case MI_X64_TEST_RR: case MI_X64_TEST_RI: case MI_X64_BT_RR:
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

    /* B. Spill-reload + LEA + copy + ALU / CMP / TEST / FP folding (2 passes to cascade). */
    for (uint32_t pass = 0u; pass < 2u; ++pass) {
        bool changed = false;
        for (uint32_t j = 0u; j < len; ++j) {
            MInst *cur = &insts[j];
            if (cur->op == MI_NOP) continue;
            if (cur->op == MI_X64_MOV_RR && cur->width == 8u &&
                cur->ops[0].kind == MOP_PREG && cur->ops[1].kind == MOP_PREG &&
                cur->ops[0].u.preg == cur->ops[1].u.preg) {
                cur->op = MI_NOP; cur->op_count = 0u;
                changed = true;
                continue;
            }
            if (j + 1u >= len) continue;
            MInst *ld = cur;
            MInst *nx = &insts[j + 1u];
            if (nx->op == MI_NOP || ld->is_volatile || nx->is_volatile) continue;

            /* B1. Fold `lea rD, [lbase + ldisp]` into following `[rD + ...]` memory op. */
            if (ld->op == MI_X64_LEA && ld->width == 8u && ld->op_count == 3u &&
                ld->ops[0].kind == MOP_PREG && ld->ops[1].kind == MOP_PREG &&
                ld->ops[2].kind == MOP_IMM) {
                MPReg rD = ld->ops[0].u.preg;
                MPReg lbase = ld->ops[1].u.preg;
                int64_t ldisp = ld->ops[2].u.imm;
                if (rD != lbase) {
                    bool is_idx_mem = (nx->op == MI_X64_MOV_RM_IDX || nx->op == MI_X64_MOV_MR_IDX ||
                                       nx->op == MI_X64_MOV_MI_IDX || nx->op == MI_X64_MOVX_RM_IDX ||
                                       nx->op == MI_X64_MOVX_MR_IDX || nx->op == MI_X64_ALU_RM_IDX ||
                                       nx->op == MI_X64_CMP_RM_IDX || nx->op == MI_X64_CMP_MI_IDX ||
                                       nx->op == MI_X64_FP_RM_IDX);
                    bool is_bd_mem  = (nx->op == MI_X64_MOV_RM || nx->op == MI_X64_MOV_MR ||
                                       nx->op == MI_X64_MOV_MI || nx->op == MI_X64_MOVX_RM ||
                                       nx->op == MI_X64_MOVX_MR || nx->op == MI_X64_ALU_RM ||
                                       nx->op == MI_X64_ALU_MI || nx->op == MI_X64_CMP_RM ||
                                       nx->op == MI_X64_CMP_MI || nx->op == MI_X64_FP_RM ||
                                       nx->op == MI_X64_LEA);
                    if (is_idx_mem && nx->op_count == 4u &&
                        nx->ops[1].kind == MOP_PREG && nx->ops[1].u.preg == rD &&
                        nx->ops[2].kind == MOP_PREG && nx->ops[2].u.preg != rD &&
                        nx->ops[3].kind == MOP_IMM && fits_i32(ldisp + nx->ops[3].u.imm)) {
                        bool op0_uses_rD = (nx->op == MI_X64_MOV_MR_IDX || nx->op == MI_X64_ALU_RM_IDX ||
                                            nx->op == MI_X64_CMP_RM_IDX) &&
                                           nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == rD;
                        nx->ops[1] = mop_preg_use(lbase);
                        nx->ops[3] = mop_imm(ldisp + nx->ops[3].u.imm);
                        if (!op0_uses_rD &&
                            ((nx->op == MI_X64_MOV_RM_IDX && nx->ops[0].kind == MOP_PREG &&
                              nx->ops[0].u.preg == rD && nx->width >= 4u) ||
                             x64_gp_dead_after_in_blk(insts, len, j + 1u, rD))) {
                            ld->op = MI_NOP; ld->op_count = 0u;
                        }
                        changed = true;
                        j++;
                        continue;
                    }
                    if (is_bd_mem && nx->op_count == 3u &&
                        nx->ops[1].kind == MOP_PREG && nx->ops[1].u.preg == rD &&
                        nx->ops[2].kind == MOP_IMM && fits_i32(ldisp + nx->ops[2].u.imm)) {
                        bool op0_uses_rD = (nx->op == MI_X64_MOV_MR || nx->op == MI_X64_ALU_RM ||
                                            nx->op == MI_X64_CMP_RM) &&
                                           nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == rD;
                        nx->ops[1] = mop_preg_use(lbase);
                        nx->ops[2] = mop_imm(ldisp + nx->ops[2].u.imm);
                        if (!op0_uses_rD &&
                            (((nx->op == MI_X64_MOV_RM || nx->op == MI_X64_LEA) &&
                              nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == rD &&
                              nx->width >= 4u) ||
                             x64_gp_dead_after_in_blk(insts, len, j + 1u, rD))) {
                            ld->op = MI_NOP; ld->op_count = 0u;
                        }
                        changed = true;
                        j++;
                        continue;
                    }
                }
            }

            /* B2. GP load folding: ALU / LEA_IDX(add) / CMP / TEST / MOV_RR. */
            if ((ld->op == MI_X64_MOV_RM || ld->op == MI_X64_MOV_RM_IDX) &&
                ld->ops[0].kind == MOP_PREG &&
                ((ld->op == MI_X64_MOV_RM &&
                  (ld->ops[1].kind == MOP_PREG || ld->ops[1].kind == MOP_SYM) &&
                  ld->ops[2].kind == MOP_IMM) ||
                 (ld->op == MI_X64_MOV_RM_IDX && ld->ops[1].kind == MOP_PREG &&
                  ld->ops[2].kind == MOP_PREG && ld->ops[3].kind == MOP_IMM))) {
                MPReg r_s = ld->ops[0].u.preg;
                bool is_idx = (ld->op == MI_X64_MOV_RM_IDX);
                uint8_t lw = ld->width;

                /* MOV_RM + TEST_RR(r_s, r_s) (width <= lw) -> CMP_MI(width, 0, mem). */
                if (nx->op == MI_X64_TEST_RR && nx->width <= lw &&
                    (nx->width == 1u || nx->width == 2u || nx->width == 4u || nx->width == 8u) &&
                    nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                    nx->ops[0].u.preg == r_s && nx->ops[1].u.preg == r_s &&
                    x64_gp_dead_after_in_blk(insts, len, j + 1u, r_s)) {
                    MInst fm = is_idx
                        ? minst_make_4(MI_X64_CMP_MI_IDX, nx->width, nx->loc_idx,
                            mop_imm(0), ld->ops[1], ld->ops[2], ld->ops[3])
                        : minst_make_3(MI_X64_CMP_MI, nx->width, nx->loc_idx,
                            mop_imm(0), ld->ops[1], ld->ops[2]);
                    fm.aux_width = ld->aux_width;
                    *ld = fm;
                    nx->op = MI_NOP; nx->op_count = 0u;
                    changed = true;
                    j++;
                    continue;
                }

                /* MOV_RM(r_s, mem) + MOV_RR(dst, r_s) -> MOV_RM(dst, mem). */
                if (nx->op == MI_X64_MOV_RR &&
                    nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                    nx->ops[1].u.preg == r_s && nx->ops[0].u.preg != r_s &&
                    ((lw == 8u && nx->width == 8u) ||
                     (lw <= 4u && ld->aux_lane2 != 8u && nx->width == 4u) ||
                     (lw <= 4u && ld->aux_lane2 == 8u && nx->width == 8u)) &&
                    x64_gp_dead_after_in_blk(insts, len, j + 1u, r_s)) {
                    ld->ops[0] = mop_preg_def(nx->ops[0].u.preg);
                    nx->op = MI_NOP; nx->op_count = 0u;
                    changed = true;
                    j++;
                    continue;
                }

                if ((lw == 4u || lw == 8u) && !ld->is_signed) {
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
                        changed = true;
                        j++;
                        continue;
                    }
                    /* MOV_RM + LEA_IDX(dst, dst, r_s, scale=1, disp=0) -> ADD dst, [mem]. */
                    if (nx->op == MI_X64_LEA_IDX && nx->op_count == 4u &&
                        nx->width == lw && nx->aux_width == 0u &&
                        nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                        nx->ops[2].kind == MOP_PREG && nx->ops[3].kind == MOP_IMM &&
                        nx->ops[3].u.imm == 0 && nx->ops[0].u.preg != r_s &&
                        ((nx->ops[0].u.preg == nx->ops[1].u.preg && nx->ops[2].u.preg == r_s) ||
                         (nx->ops[0].u.preg == nx->ops[2].u.preg && nx->ops[1].u.preg == r_s)) &&
                        x64_gp_dead_after_in_blk(insts, len, j + 1u, r_s) &&
                        x64_flags_dead_after_in_blk(insts, len, j + 1u)) {
                        MInst fm = is_idx
                            ? minst_make_4(MI_X64_ALU_RM_IDX, lw, nx->loc_idx,
                                mop_preg_defuse(nx->ops[0].u.preg), ld->ops[1], ld->ops[2], ld->ops[3])
                            : minst_make_3(MI_X64_ALU_RM, lw, nx->loc_idx,
                                mop_preg_defuse(nx->ops[0].u.preg), ld->ops[1], ld->ops[2]);
                        fm.aux_id    = (uint32_t)MI_X64_ADD_RR;
                        fm.aux_width = ld->aux_width;
                        *ld = fm;
                        nx->op = MI_NOP; nx->op_count = 0u;
                        changed = true;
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
                        changed = true;
                        j++;
                        continue;
                    }
                    if (nx->op == MI_X64_CMP_RI && nx->width == lw &&
                        nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == r_s &&
                        nx->ops[1].kind == MOP_IMM && fits_i32(nx->ops[1].u.imm) &&
                        x64_gp_dead_after_in_blk(insts, len, j + 1u, r_s)) {
                        MInst fm = is_idx
                            ? minst_make_4(MI_X64_CMP_MI_IDX, lw, nx->loc_idx,
                                nx->ops[1], ld->ops[1], ld->ops[2], ld->ops[3])
                            : minst_make_3(MI_X64_CMP_MI, lw, nx->loc_idx,
                                nx->ops[1], ld->ops[1], ld->ops[2]);
                        fm.aux_width = ld->aux_width;
                        *ld = fm;
                        nx->op = MI_NOP; nx->op_count = 0u;
                        changed = true;
                        j++;
                        continue;
                    }
                }
            }

            /* B3. Scratch copy / immediate-store folding. */
            if (ld->op == MI_X64_MOV_RI && (ld->width == 4u || ld->width == 8u) &&
                ld->ops[0].kind == MOP_PREG && ld->ops[1].kind == MOP_IMM) {
                MPReg r_s = ld->ops[0].u.preg;
                int64_t imm = ld->ops[1].u.imm;
                if (nx->op == MI_X64_MOV_RR && nx->width == ld->width &&
                    nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                    nx->ops[1].u.preg == r_s && nx->ops[0].u.preg != r_s &&
                    x64_gp_dead_after_in_blk(insts, len, j + 1u, r_s)) {
                    ld->ops[0] = mop_preg_def(nx->ops[0].u.preg);
                    nx->op = MI_NOP; nx->op_count = 0u;
                    changed = true;
                    j++;
                    continue;
                }
                if ((nx->op == MI_X64_MOV_MR || nx->op == MI_X64_MOV_MR_IDX) &&
                    nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == r_s &&
                    !(nx->ops[1].kind == MOP_PREG && nx->ops[1].u.preg == r_s) &&
                    !(nx->op == MI_X64_MOV_MR_IDX && nx->ops[2].kind == MOP_PREG &&
                      nx->ops[2].u.preg == r_s) &&
                    x64_gp_dead_after_in_blk(insts, len, j + 1u, r_s)) {
                    bool imm_ok = false;
                    int64_t simm = imm;
                    if (nx->width == 8u) {
                        imm_ok = (ld->width == 8u) ? fits_i32(imm)
                                                   : (imm >= 0 && imm <= INT32_MAX);
                    } else if (nx->width == 4u) {
                        imm_ok = true; simm = (int64_t)(int32_t)imm;
                    } else if (nx->width == 2u) {
                        imm_ok = true; simm = (int64_t)(int16_t)imm;
                    } else if (nx->width == 1u) {
                        imm_ok = true; simm = (int64_t)(int8_t)imm;
                    }
                    if (imm_ok) {
                        MInst fm = (nx->op == MI_X64_MOV_MR_IDX)
                            ? minst_make_4(MI_X64_MOV_MI_IDX, nx->width, nx->loc_idx,
                                mop_imm(simm), nx->ops[1], nx->ops[2], nx->ops[3])
                            : minst_make_3(MI_X64_MOV_MI, nx->width, nx->loc_idx,
                                mop_imm(simm), nx->ops[1], nx->ops[2]);
                        fm.aux_width = nx->aux_width;
                        *ld = fm;
                        nx->op = MI_NOP; nx->op_count = 0u;
                        changed = true;
                        j++;
                        continue;
                    }
                }
            }
            if (ld->op == MI_X64_MOV_RR &&
                ld->ops[0].kind == MOP_PREG && ld->ops[1].kind == MOP_PREG) {
                MPReg r_s = ld->ops[0].u.preg;
                MPReg src = ld->ops[1].u.preg;
                if ((nx->op == MI_X64_MOV_MR || nx->op == MI_X64_MOV_MR_IDX) &&
                    (ld->width == 8u || nx->width <= 4u) &&
                    nx->ops[0].kind == MOP_PREG && nx->ops[0].u.preg == r_s &&
                    !(nx->ops[1].kind == MOP_PREG && nx->ops[1].u.preg == r_s) &&
                    !(nx->op == MI_X64_MOV_MR_IDX && nx->ops[2].kind == MOP_PREG &&
                      nx->ops[2].u.preg == r_s) &&
                    x64_gp_dead_after_in_blk(insts, len, j + 1u, r_s)) {
                    nx->ops[0] = mop_preg_use(src);
                    ld->op = MI_NOP; ld->op_count = 0u;
                    changed = true;
                    j++;
                    continue;
                }
            }

            /* B4. FP load + arithmetic/compare folding (2-op SSE2 and 3-op VEX/FMA3). */
            if ((ld->op == MI_X64_MOVX_RM || ld->op == MI_X64_MOVX_RM_IDX) &&
                ld->aux_lane2 == 0u && ld->ops[0].kind == MOP_PREG &&
                ((ld->op == MI_X64_MOVX_RM &&
                  (ld->ops[1].kind == MOP_PREG || ld->ops[1].kind == MOP_SYM) &&
                  ld->ops[2].kind == MOP_IMM) ||
                 (ld->op == MI_X64_MOVX_RM_IDX && ld->ops[1].kind == MOP_PREG &&
                  ld->ops[2].kind == MOP_PREG && ld->ops[3].kind == MOP_IMM))) {
                MPReg x_s = ld->ops[0].u.preg;
                bool is_idx = (ld->op == MI_X64_MOVX_RM_IDX);
                if ((ld->width == 4u || ld->width == 8u) &&
                    x64_is_foldable_fp_rr(nx->op, ld->width) &&
                    nx->op_count == 2u &&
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
                    changed = true;
                    j++;
                    continue;
                }
                if ((ld->width == 4u || ld->width == 8u) &&
                    x64_is_foldable_fp_rr(nx->op, ld->width) &&
                    nx->op_count == 3u &&
                    nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                    nx->ops[2].kind == MOP_PREG &&
                    nx->ops[2].u.preg == x_s && nx->ops[1].u.preg != x_s &&
                    (nx->ops[0].u.preg == x_s ||
                     x64_xmm_dead_after_in_blk(insts, len, j + 1u, x_s))) {
                    MInst fm = is_idx
                        ? minst_make_5(MI_X64_FP_RM_IDX, ld->width, nx->loc_idx,
                            nx->ops[0], nx->ops[1], ld->ops[1], ld->ops[2], ld->ops[3])
                        : minst_make_4(MI_X64_FP_RM, ld->width, nx->loc_idx,
                            nx->ops[0], nx->ops[1], ld->ops[1], ld->ops[2]);
                    fm.aux_id    = (uint32_t)nx->op;
                    fm.aux_width = ld->aux_width;
                    *ld = fm;
                    nx->op = MI_NOP; nx->op_count = 0u;
                    changed = true;
                    j++;
                    continue;
                }
                if (nx->op == MI_X64_VFMADD213 && nx->op_count == 3u &&
                    nx->width == ld->width &&
                    nx->ops[0].kind == MOP_PREG && nx->ops[1].kind == MOP_PREG &&
                    nx->ops[2].kind == MOP_PREG &&
                    nx->ops[2].u.preg == x_s && nx->ops[0].u.preg != x_s &&
                    nx->ops[1].u.preg != x_s &&
                    x64_xmm_dead_after_in_blk(insts, len, j + 1u, x_s)) {
                    MInst fm = is_idx
                        ? minst_make_5(MI_X64_VFMADD213_RM_IDX, nx->width, nx->loc_idx,
                            nx->ops[0], nx->ops[1], ld->ops[1], ld->ops[2], ld->ops[3])
                        : minst_make_4(MI_X64_VFMADD213_RM, nx->width, nx->loc_idx,
                            nx->ops[0], nx->ops[1], ld->ops[1], ld->ops[2]);
                    fm.aux_id    = nx->aux_id;
                    fm.aux_width = nx->aux_width;
                    fm.aux_lane2 = is_idx ? ld->aux_width : 0u;
                    *ld = fm;
                    nx->op = MI_NOP; nx->op_count = 0u;
                    changed = true;
                    j++;
                    continue;
                }
            }
        }

        w = 0u;
        for (uint32_t j = 0u; j < len; ++j) {
            if (insts[j].op != MI_NOP) insts[w++] = insts[j];
        }
        len = w;
        blk->insts.len = len;
        if (!changed) break;
    }

    /* C. Zero-idiom: replace `mov reg, 0` with `xor reg32, reg32` when flags are dead. */
    for (uint32_t j = 0u; j < len; ++j) {
        MInst *mi = &insts[j];
        if (mi->op == MI_X64_MOV_RI && (mi->width == 4u || mi->width == 8u) &&
            mi->ops[0].kind == MOP_PREG && mi->ops[1].kind == MOP_IMM &&
            mi->ops[1].u.imm == 0 && x64_flags_dead_after_in_blk(insts, len, j)) {
            MPReg d = mi->ops[0].u.preg;
            *mi = minst_make_2(MI_X64_XOR_RR, 4u, mi->loc_idx,
                               mop_preg_defuse(d), mop_preg_use(d));
        }
    }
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
static bool x64_sw_is_cs_gp(MPReg p, const void *ctx) {
    bool is_win64 = *(const bool *)ctx;
    if (x64_is_fp_preg(p)) return false;
    if (p == X64_RBX || p == X64_RBP || p == X64_R12 || p == X64_R13 || p == X64_R14 || p == X64_R15) {
        return true;
    }
    if (is_win64 && (p == X64_RSI || p == X64_RDI)) return true;
    return false;
}

static bool x64_sw_is_cs_fp(MPReg p, const void *ctx) {
    bool is_win64 = *(const bool *)ctx;
    return is_win64 && x64_is_fp_preg(p) && x64_reg_num(p) >= 6u && x64_reg_num(p) <= 15u;
}

static bool x64_sw_is_safe_arg_gp(MPReg p, const void *ctx) {
    bool is_win64 = *(const bool *)ctx;
    if (x64_is_fp_preg(p)) return false;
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
        .is_fp_preg          = x64_is_fp_preg,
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
    if (mf->max_out_args_align > 16u || mf->x64_uses_wide_vec || mf->x64_ret_wide_vec) return false;
    for (uint32_t i = 0u; i < mf->slots.len; ++i) {
        if (mf->slots.data[i].align > 16u) return false;
    }
    for (uint32_t v = 0u; v < mf->vregs.len; ++v) {
        if (mf->vregs.data[v].byte_size > 16u) return false;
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

static bool x64_td_forbid_disp(const MInst *ins) {
    return ins->op == MI_X64_CALL || ins->op == MI_X64_CALL_IND ||
           ins->op == MI_X64_RET || ins->op == MI_X64_TAIL_JMP ||
           ins->op == MI_X64_TAIL_JMP_IND || ins->op == MI_X64_UD2 ||
           ins->op == MI_X64_TLS_ADDR;
}

static bool x64_td_forbid_guard(const MInst *ins) {
    return x64_td_forbid_disp(ins) ||
           ins->op == MI_X64_UCOMISS || ins->op == MI_X64_UCOMISD ||
           ins->op == MI_X64_FP_RM || ins->op == MI_X64_FP_RM_IDX;
}

static bool x64_td_is_cond_br(const MInst *ins, uint32_t *tgt_op_idx) {
    if (ins->op == MI_X64_JCC && ins->op_count == 2u && ins->ops[1].kind == MOP_BLOCK) {
        if (tgt_op_idx) *tgt_op_idx = 1u;
        return true;
    }
    return false;
}

static void x64_td_invert_cond_br(MInst *ins) {
    ins->ops[0] = mop_cond(pir_asm_invert_cond(ins->ops[0].u.cond));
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
    uint32_t prologue_blk = 0u, first_early_blk = UINT32_MAX;
    (void)x64_try_shrink_wrap(mf, use_red_zone, has_prologue, has_dbg, is_win64,
                              need_stack_realign, probe_mode,
                              &prologue_blk, &first_early_blk);
    mf->x64_prologue_blk = prologue_blk;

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

    /* 3. Rewrite every block: prepend prologue in prologue_blk, expand pseudo-ops,
     *    expand epilogue before RET (except in early_ret blocks). */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};
        bool blk_ymm_dirty = ymm_dirty_in ? ymm_dirty_in[b] : false;

        if (b == prologue_blk) {
            uint32_t ploc = 0u;

            if (omit_fp) {
                for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_X64_PUSH, 8u, ploc, mop_preg_use(cs_gp[i])));
                }
                if (sub_bytes > 0u) {
                    if (probe_mode != 0 && (n_cs_gp & 1u) == 0u) {
                        /* Ensure RSP is 16B-aligned before calling ___chkstk_darwin / __chkstk. */
                        emit_x64_sp_adjust(&out, true, 8u, 0, win_chkstk_sym, ploc);
                        emit_x64_sp_adjust(&out, true, sub_bytes - 8u, probe_mode, win_chkstk_sym, ploc);
                    } else {
                        emit_x64_sp_adjust(&out, true, sub_bytes, probe_mode, win_chkstk_sym, ploc);
                    }
                }
                for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                    emit_x64_mem(&out, false, cs_fp[i], X64_RSP, cs_fp_off[i],
                                 16u, false, X64_SCRATCH_GP0, ploc);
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
            if (ins.op == MI_X64_VZEROUPPER) {
                blk_ymm_dirty = false;
            } else if (ins.width >= 32u) {
                blk_ymm_dirty = true;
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
                mf->x64_uses_wide_vec) {
                if (blk_ymm_dirty && ins.aux_width == 0u) {
                    PIR_VEC_PUSH(&out, minst_make(MI_X64_VZEROUPPER, 0u, loc));
                }
                blk_ymm_dirty = (ins.aux_width != 0u);
            }
            if (ins.op == MI_X64_RET || ins.op == MI_X64_TAIL_JMP || ins.op == MI_X64_TAIL_JMP_IND) {
                if (b >= first_early_blk && b < prologue_blk && ins.op == MI_X64_RET) {
                    PIR_VEC_PUSH(&out, ins);
                    continue;
                }
                bool keep_wide = (ins.op == MI_X64_RET) ? mf->x64_ret_wide_vec : (ins.aux_width != 0u);
                if (mf->x64_uses_wide_vec && blk_ymm_dirty && !keep_wide) {
                    PIR_VEC_PUSH(&out, minst_make(MI_X64_VZEROUPPER, 0u, loc));
                }
                if (omit_fp) {
                    for (uint32_t i = n_cs_fp; i-- > 0u; ) {
                        emit_x64_mem(&out, true, cs_fp[i], X64_RSP, cs_fp_off[i],
                                     16u, false, X64_SCRATCH_GP0, loc);
                    }
                    if (sub_bytes > 0u) {
                        emit_x64_sp_adjust(&out, false, sub_bytes, 0, win_chkstk_sym, loc);
                    }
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
    free(ymm_dirty_in);

    /* Generalized post-RA switch dispatch tail-duplication (BTB specialization). */
    static const PirMirTailDupOps X64_TAIL_DUP_OPS = {
        .op_jmp                = MI_X64_JMP,
        .op_switch_tbl         = MI_X64_SWITCH_TBL,
        .is_forbidden_disp     = x64_td_forbid_disp,
        .is_forbidden_guard    = x64_td_forbid_guard,
        .is_cond_br            = x64_td_is_cond_br,
        .invert_cond_br        = x64_td_invert_cond_br,
        .max_disp_insts        = 16u,
        .max_guard_insts       = 6u,
        .max_func_cloned_insts = 2400u,
        .allow_cond_br_dup     = true,
        .allow_two_guards      = false,
    };
    pir_mir_tail_dup_switches(mf, &X64_TAIL_DUP_OPS);

    return true;
}
