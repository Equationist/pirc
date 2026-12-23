/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_ARM32_COMMON_H
#define PIR_BACKEND_ARM32_COMMON_H

/*
 * Shared ARM 32-bit (ARMv7-A A32) analysis & scheduling helpers used by both
 * arm32_asm.c and arm32_encode.c:
 *   - Modified immediate (imm12) encoding & scratch-register selection
 *   - Post-RA GP + VFP liveness analysis
 *   - Local load-use hazard scheduling
 *   - Post-increment / conditional-select / branch clobber helpers
 */

#include "backend/mir.h"
#include "backend/thumb2/arm_common.h"
#include "target/target.h"

#include <stdlib.h>

static inline bool arm32_split_imm12_pair(uint32_t v, uint32_t *out_a, uint32_t *out_b) {
    for (uint32_t sh = 0u; sh < 32u; sh += 2u) {
        uint32_t mask = (sh <= 24u) ? (0xFFu << sh) : ((0xFFu << sh) | (0xFFu >> (32u - sh)));
        uint32_t a = v & mask;
        if (a == 0u || a == v) continue;
        uint32_t b = v & ~a;
        if (arm32_is_imm12(a) && arm32_is_imm12(b)) {
            if (out_a) *out_a = a;
            if (out_b) *out_b = b;
            return true;
        }
    }
    return false;
}

static inline bool arm32_inst_clobbers_flags(const MInst *ins) {
    if ((ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) && ins->aux_id == 6u) {
        return true; /* 64-bit ADDS+ADC / SUBS+SBC modifies APSR NZCV */
    }
    return false;
}

/* Compute exact GP/FP def and use bitmasks (plus implicit scratch r12/r11/r10) for scheduling safety. */
static inline bool arm32_sched_inst_masks(const MInst *ins, uint64_t *out_def, uint64_t *out_use,
                                          bool *is_load, bool *is_store, bool *is_barrier) {
    static const uint64_t SCRATCH_MASK =
        (UINT64_C(1) << 12u) | (UINT64_C(1) << 11u) | (UINT64_C(1) << 10u);
    *out_def = 0u;
    *out_use = 0u;
    *is_load = false;
    *is_store = false;
    *is_barrier = false;

    if (ins->is_call || ins->is_volatile) { *is_barrier = true; return false; }
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;
        case MI_T2_LD: case MI_T2_LD_IDX:
            *is_load = true;
            if (ins->op == MI_T2_LD && (ins->ops[2].u.imm < -255 || ins->ops[2].u.imm > 255)) {
                *out_def |= SCRATCH_MASK;
            }
            break;
        case MI_T2_ST: case MI_T2_ST_IDX:
            *is_store = true;
            if (ins->op == MI_T2_ST && (ins->ops[2].u.imm < -255 || ins->ops[2].u.imm > 255)) {
                *out_def |= SCRATCH_MASK;
            }
            break;
        case MI_T2_VLD:
            *is_load = true;
            if (ins->ops[2].u.imm < -1020 || ins->ops[2].u.imm > 1020) { *is_barrier = true; return false; }
            break;
        case MI_T2_VST:
            *is_store = true;
            if (ins->ops[2].u.imm < -1020 || ins->ops[2].u.imm > 1020) { *is_barrier = true; return false; }
            break;
        case MI_T2_LI: case MI_T2_MOV:
        case MI_T2_ADD: case MI_T2_SUB: case MI_T2_NEG:
        case MI_T2_MUL: case MI_T2_MLA: case MI_T2_MLS: case MI_T2_MUL_WIDE:
        case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
        case MI_T2_EXT:
        case MI_T2_CMP_SET: case MI_T2_SELECT: case MI_T2_CMP_SELECT:
            if (ins->op == MI_T2_MUL_WIDE && ins->op_count >= 2u &&
                ins->ops[0].u.preg == ins->ops[1].u.preg) {
                *out_def |= SCRATCH_MASK;
            }
            if (ins->op == MI_T2_CMP_SELECT && ins->ops[2].kind == MOP_IMM &&
                !arm32_is_imm12((uint32_t)ins->ops[2].u.imm)) {
                *out_def |= SCRATCH_MASK;
            }
            break;
        case MI_T2_ADDI: case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI: case MI_T2_CMPI_SET:
            *out_def |= SCRATCH_MASK; /* conservative for non-imm12 */
            break;
        case MI_T2_BITOP:
            if (ins->aux_id == 4u) { *is_barrier = true; return false; }
            break;
        default:
            *is_barrier = true;
            return false;
    }

    bool fp_w = (ins->width == 8u);
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG) {
            MPReg r = ins->ops[k].u.preg;
            if (r == T2_SP || r == T2_PC) {
                if (ins->ops[k].is_def) { *is_barrier = true; return false; }
            }
            uint64_t b = arm_preg_bit(r, fp_w);
            if (ins->ops[k].is_def) *out_def |= b;
            if (ins->ops[k].is_use) *out_use |= b;
        }
    }
    return true;
}

/* Local Load-Use Pipeline Hazard Scheduler (Cortex-A5 / ARM926EJ-S 1-cycle load-use penalty). */
static inline void arm32_schedule_load_use(MInst *insts, uint32_t ninst) {
    if (ninst < 3u) return;
    for (uint32_t j = 0u; j + 2u < ninst; ++j) {
        const MInst *ld = &insts[j];
        if (ld->op != MI_T2_LD && ld->op != MI_T2_LD_IDX) continue;
        if (ld->op_count < 1u || ld->ops[0].kind != MOP_PREG || ld->ops[0].u.preg >= 16u) continue;
        MPReg ld_dst = ld->ops[0].u.preg;
        uint64_t ld_bit = UINT64_C(1) << ld_dst;

        uint64_t d1 = 0u, u1 = 0u;
        bool l1 = false, s1 = false, b1 = false;
        arm32_sched_inst_masks(&insts[j + 1u], &d1, &u1, &l1, &s1, &b1);
        if ((u1 & ld_bit) == 0u || b1) continue;

        uint64_t passed_def = d1, passed_use = u1;
        bool passed_store = s1;
        uint32_t lim = (j + 6u < ninst) ? (j + 6u) : ninst;
        for (uint32_t k = j + 2u; k < lim; ++k) {
            uint64_t dk = 0u, uk = 0u;
            bool lk = false, sk = false, bk = false;
            if (!arm32_sched_inst_masks(&insts[k], &dk, &uk, &lk, &sk, &bk) || bk) break;

            bool ok = true;
            if ((uk & ld_bit) != 0u || (dk & ld_bit) != 0u) ok = false;
            if ((uk & passed_def) != 0u) ok = false;
            if ((dk & passed_use) != 0u) ok = false;
            if ((dk & passed_def) != 0u) ok = false;
            if (sk) ok = false;
            if (lk && passed_store) ok = false;
            if (insts[k].op == MI_T2_SELECT || insts[k].op == MI_T2_CMP_SELECT) ok = false;

            if (ok) {
                MInst hoisted = insts[k];
                for (uint32_t m = k; m > j + 1u; --m) {
                    insts[m] = insts[m - 1u];
                }
                insts[j + 1u] = hoisted;
                break;
            }
            passed_def   |= dk;
            passed_use   |= uk;
            passed_store |= sk;
        }
    }
}

static inline bool arm32_cmp_select_same_cmp(const MInst *a, const MInst *b) {
    if (a->op != MI_T2_CMP_SELECT || b->op != MI_T2_CMP_SELECT) return false;
    if (a->op_count < 5u || b->op_count < 5u) return false;
    if (a->ops[3].u.preg == a->ops[4].u.preg || b->ops[3].u.preg == b->ops[4].u.preg) return false;
    MPReg lhs = a->ops[1].u.preg;
    if (lhs != b->ops[1].u.preg || a->ops[2].kind != b->ops[2].kind) return false;
    if (a->ops[0].u.preg == lhs) return false;
    if (a->ops[2].kind == MOP_IMM) {
        if (a->ops[2].u.imm != b->ops[2].u.imm) return false;
        uint32_t imm = (uint32_t)a->ops[2].u.imm;
        if (!arm32_is_imm12(imm) && !(imm != 0u && arm32_is_imm12(0u - imm))) {
            if (a->ops[3].u.preg >= T2_R11 || a->ops[4].u.preg >= T2_R11 ||
                b->ops[3].u.preg >= T2_R11 || b->ops[4].u.preg >= T2_R11) return false;
        }
    } else if (a->ops[2].kind == MOP_PREG) {
        if (a->ops[2].u.preg != b->ops[2].u.preg || a->ops[0].u.preg == a->ops[2].u.preg) return false;
    } else {
        return false;
    }
    return true;
}

static inline uint64_t arm32_cond_cmp_clobber_mask(const MInst *ins) {
    if (ins->op == MI_T2_BC && ins->op_count == 6u) {
        uint64_t mask = 0u;
        if (ins->aux_id == 1u) {
            if (ins->ops[5].kind == MOP_IMM) {
                uint32_t imm = (uint32_t)ins->ops[5].u.imm;
                if (!arm32_is_imm12(imm) && !(imm != 0u && arm32_is_imm12(0u - imm))) {
                    MPReg tmp = arm_pick_tmp(ins->ops[4].u.preg, ins->ops[0].u.preg);
                    mask |= UINT64_C(1) << (t2_reg_num(tmp) & 15u);
                }
            }
            if (ins->ops[1].kind == MOP_IMM) {
                uint32_t imm = (uint32_t)ins->ops[1].u.imm;
                if (!arm32_is_imm12(imm) && !(imm != 0u && arm32_is_imm12(0u - imm))) {
                    MPReg tmp = arm_pick_tmp(ins->ops[0].u.preg, ins->ops[4].u.preg);
                    mask |= UINT64_C(1) << (t2_reg_num(tmp) & 15u);
                }
            }
            return mask;
        }
        if (ins->aux_id == 2u) {
            mask |= UINT64_C(1) << 12u; /* sbcs r12, ... */
            if (ins->ops[1].kind == MOP_IMM) {
                uint32_t imm = (uint32_t)ins->ops[1].u.imm;
                if (!arm32_is_imm12(imm) && !(imm != 0u && arm32_is_imm12(0u - imm))) {
                    MPReg tmp = arm_pick_tmp(ins->ops[0].u.preg, ins->ops[4].u.preg);
                    mask |= UINT64_C(1) << (t2_reg_num(tmp) & 15u);
                }
            }
            if (ins->ops[5].kind == MOP_IMM) {
                uint32_t imm = (uint32_t)ins->ops[5].u.imm;
                if (!arm32_is_imm12(imm)) {
                    MPReg tmp = arm_pick_tmp(ins->ops[4].u.preg, ins->ops[4].u.preg);
                    mask |= UINT64_C(1) << (t2_reg_num(tmp) & 15u);
                }
            }
            return mask;
        }
    }
    if (ins->op == MI_T2_BCI) {
        uint32_t imm = (uint32_t)ins->ops[1].u.imm;
        if (!arm32_is_imm12(imm) && !(imm != 0u && arm32_is_imm12(0u - imm))) {
            MPReg tmp = arm_pick_tmp(ins->ops[0].u.preg, ins->ops[0].u.preg);
            return UINT64_C(1) << (t2_reg_num(tmp) & 15u);
        }
    }
    if (ins->op == MI_T2_TST_BR && ins->ops[1].kind == MOP_IMM) {
        uint32_t imm = (uint32_t)ins->ops[1].u.imm;
        if (!arm32_is_imm12(imm)) {
            MPReg tmp = arm_pick_tmp(ins->ops[0].u.preg, ins->ops[0].u.preg);
            return UINT64_C(1) << (t2_reg_num(tmp) & 15u);
        }
    }
    return 0u;
}

/* Match adjacent 32-bit 8-byte-aligned even-register pair for ARM32 LDRD / STRD (ARMv5TE+):
 *   - Rt must be even (r0, r2, r4, r6, r8, r10), Rt2 == Rt + 1 (ARMv5TE/v6/v7 A32 requirement)
 *   - offset in [-255, +255]
 *   - proven 8-byte alignment (SP-relative with off % 8 == 0, or aux_width >= 8 && off % 8 == 0)
 *   - for LDRD: Rn != Rt && Rn != Rt2 (safe across ARMv5TE, ARMv6, and ARMv7-A) */
static inline bool arm32_match_ldrd_strd(const PirTargetSpec *target,
                                         const MInst *a, const MInst *b,
                                         bool *out_is_ld, MPReg *out_rt,
                                         MPReg *out_rn, int64_t *out_off) {
    if (!pir_arm_has_ldrd(target)) return false;
    if ((a->op != MI_T2_LD && a->op != MI_T2_ST) || a->op != b->op) return false;
    if (a->width != 4u || b->width != 4u || a->is_volatile || b->is_volatile) return false;
    if (a->op_count < 3u || b->op_count < 3u) return false;
    if (a->ops[0].kind != MOP_PREG || a->ops[1].kind != MOP_PREG || a->ops[2].kind != MOP_IMM ||
        b->ops[0].kind != MOP_PREG || b->ops[1].kind != MOP_PREG || b->ops[2].kind != MOP_IMM) {
        return false;
    }
    MPReg rn = a->ops[1].u.preg;
    if (rn != b->ops[1].u.preg || rn == T2_PC) return false;

    int64_t o1 = a->ops[2].u.imm;
    int64_t o2 = b->ops[2].u.imm;
    const MInst *lo_i = NULL, *hi_i = NULL;
    if (o2 == o1 + 4) {
        lo_i = a; hi_i = b;
    } else if (o1 == o2 + 4) {
        lo_i = b; hi_i = a;
    } else {
        return false;
    }

    int64_t off = lo_i->ops[2].u.imm;
    if (off < -255 || off > 255 || (off & 7) != 0) return false;
    if (rn != T2_SP && lo_i->aux_width < 8u) return false;

    MPReg rt  = lo_i->ops[0].u.preg;
    MPReg rt2 = hi_i->ops[0].u.preg;
    uint32_t rtn = t2_reg_num(rt), rt2n = t2_reg_num(rt2);
    if ((rtn & 1u) != 0u || rtn > 10u || rt2n != rtn + 1u) return false;

    bool is_ld = (a->op == MI_T2_LD);
    if (is_ld && (rn == rt || rn == rt2)) return false;

    *out_is_ld = is_ld;
    *out_rt    = rt;
    *out_rn    = rn;
    *out_off   = off;
    return true;
}

#endif /* PIR_BACKEND_ARM32_COMMON_H */
