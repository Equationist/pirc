/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Post-RA Intra-Block Latency List Scheduler for In-Order RISC Cores.
 *
 * Targets: ARM Thumb-2 (Cortex-M4/M7), ARM32 (Cortex-A7/A53/A5), RV32, RV64.
 * Runs right after frame lowering (and identically for ASM and direct-obj
 * emission), reordering maximal barrier-free regions to hide load-use,
 * multiply, and floating-point pipeline latencies without altering register
 * allocation or live-range pressure.
 */

#include "backend/backend.h"
#include "target/target.h"

#include <string.h>

#define SCHED_MAX_REGION 96u

typedef struct {
    uint64_t def_mask;
    uint64_t use_mask;
    uint64_t addr_use_mask;
    int64_t  mem_off;
    MPReg    mem_base;
    uint8_t  mem_w;
    uint8_t  lat;
    bool     is_load;
    bool     is_store;
    bool     has_mem_addr;
} SchedNode;

static uint64_t sched_t2_reg_bit(MPReg r, bool wide_fp) {
    if (r < 16u) return UINT64_C(1) << r;
    if (r >= 48u && r < 64u) {
        return UINT64_C(1) << (32u + (uint32_t)(r - 48u) * 2u + 1u);
    }
    if (r >= 32u && r < 48u) {
        uint32_t s = (uint32_t)(r - 32u) * 2u;
        return (wide_fp ? UINT64_C(3) : UINT64_C(1)) << (32u + s);
    }
    return 0u;
}

static bool sched_analyze_t2(const MInst *ins, const PirTargetSpec *target, SchedNode *nd) {
    PirArch arch = target->arch;
    memset(nd, 0, sizeof(*nd));
    if (ins->is_call || ins->is_volatile) return false;

    uint64_t scratch = (UINT64_C(1) << 12u) | (UINT64_C(1) << 11u) |
                       ((arch == PIR_ARCH_ARM32) ? (UINT64_C(1) << 10u) : 0u);
    uint64_t d15_mask = UINT64_C(3) << (32u + 30u);
    bool wide_fp = (ins->width == 8u);

    switch ((unsigned)ins->op) {
        case MI_T2_LD:
            if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            nd->is_load = true;
            nd->lat = (arch == PIR_ARCH_THUMB2) ? 1u : 3u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = ins->width ? ins->width : 4u;
            nd->addr_use_mask = sched_t2_reg_bit(ins->ops[1].u.preg, false);
            if (arch == PIR_ARCH_THUMB2) {
                if (nd->mem_off < -255 || nd->mem_off > 4095) nd->def_mask |= scratch;
            } else {
                if (nd->mem_off < -255 || nd->mem_off > 255) nd->def_mask |= scratch;
            }
            break;
        case MI_T2_LD_IDX:
            nd->is_load = true;
            nd->lat = (arch == PIR_ARCH_THUMB2) ? 1u : 3u;
            if (ins->op_count >= 2u && ins->ops[1].kind == MOP_PREG) {
                nd->addr_use_mask |= sched_t2_reg_bit(ins->ops[1].u.preg, false);
            }
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_PREG) {
                nd->addr_use_mask |= sched_t2_reg_bit(ins->ops[2].u.preg, false);
            }
            if (arch == PIR_ARCH_ARM32 && ins->op_count >= 4u && ins->ops[3].kind == MOP_IMM &&
                ins->ops[3].u.imm != 0 && (ins->width == 2u || (ins->width == 1u && ins->is_signed))) {
                nd->def_mask |= scratch;
            }
            break;
        case MI_T2_VLD:
            if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            if (ins->ops[2].u.imm < -1020 || ins->ops[2].u.imm > 1020 ||
                ((uint64_t)ins->ops[2].u.imm & 3u) != 0u) return false;
            nd->is_load = true;
            nd->lat = (arch == PIR_ARCH_THUMB2) ? 2u : 3u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = (ins->width == 8u) ? 8u : 4u;
            nd->addr_use_mask = sched_t2_reg_bit(ins->ops[1].u.preg, false);
            break;
        case MI_T2_ST:
            if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            nd->is_store = true;
            nd->lat = 1u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = ins->width ? ins->width : 4u;
            nd->addr_use_mask = sched_t2_reg_bit(ins->ops[1].u.preg, false);
            if (arch == PIR_ARCH_THUMB2) {
                if (nd->mem_off < -255 || nd->mem_off > 4095) nd->def_mask |= scratch;
            } else {
                if (nd->mem_off < -255 || nd->mem_off > 255) nd->def_mask |= scratch;
            }
            break;
        case MI_T2_ST_IDX:
            nd->is_store = true;
            nd->lat = 1u;
            if (ins->op_count >= 2u && ins->ops[1].kind == MOP_PREG) {
                nd->addr_use_mask |= sched_t2_reg_bit(ins->ops[1].u.preg, false);
            }
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_PREG) {
                nd->addr_use_mask |= sched_t2_reg_bit(ins->ops[2].u.preg, false);
            }
            if (arch == PIR_ARCH_ARM32 && ins->op_count >= 4u && ins->ops[3].kind == MOP_IMM &&
                ins->ops[3].u.imm != 0 && ins->width == 2u) {
                nd->def_mask |= scratch;
            }
            break;
        case MI_T2_VST:
            if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            if (ins->ops[2].u.imm < -1020 || ins->ops[2].u.imm > 1020 ||
                ((uint64_t)ins->ops[2].u.imm & 3u) != 0u) return false;
            nd->is_store = true;
            nd->lat = 1u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = (ins->width == 8u) ? 8u : 4u;
            nd->addr_use_mask = sched_t2_reg_bit(ins->ops[1].u.preg, false);
            break;
        case MI_T2_MUL:
            nd->lat = (arch == PIR_ARCH_THUMB2) ? 1u : 3u;
            if (arch == PIR_ARCH_ARM32 && ins->aux_id != 1u && !pir_arm_has_sxt_uxt(target) &&
                ins->op_count >= 3u && ins->ops[0].kind == MOP_PREG &&
                ins->ops[1].kind == MOP_PREG && ins->ops[2].kind == MOP_PREG &&
                ins->ops[0].u.preg == ins->ops[1].u.preg &&
                ins->ops[0].u.preg == ins->ops[2].u.preg) {
                nd->def_mask |= scratch;
            }
            break;
        case MI_T2_MLA:
            nd->lat = (arch == PIR_ARCH_THUMB2) ? 2u : 3u;
            if (arch == PIR_ARCH_ARM32 && ins->aux_id != 1u && !pir_arm_has_sxt_uxt(target) &&
                ins->op_count >= 3u && ins->ops[0].kind == MOP_PREG &&
                ins->ops[1].kind == MOP_PREG && ins->ops[2].kind == MOP_PREG &&
                ins->ops[0].u.preg == ins->ops[1].u.preg &&
                ins->ops[0].u.preg == ins->ops[2].u.preg) {
                nd->def_mask |= scratch;
            }
            break;
        case MI_T2_MLS:
            nd->lat = (arch == PIR_ARCH_THUMB2) ? 2u : 3u;
            break;
        case MI_T2_MUL_WIDE:
            nd->lat = (arch == PIR_ARCH_THUMB2) ? 1u : 3u;
            if (ins->op_count >= 2u && ins->ops[0].u.preg == ins->ops[1].u.preg) {
                nd->def_mask |= scratch;
            } else if (arch == PIR_ARCH_ARM32 && !pir_arm_has_sxt_uxt(target) &&
                       ins->op_count >= 4u && ins->ops[0].kind == MOP_PREG &&
                       ins->ops[1].kind == MOP_PREG && ins->ops[2].kind == MOP_PREG &&
                       ins->ops[3].kind == MOP_PREG) {
                MPReg dlo = ins->ops[0].u.preg, dhi = ins->ops[1].u.preg;
                MPReg lhs = ins->ops[2].u.preg, rhs = ins->ops[3].u.preg;
                if ((lhs == dlo || lhs == dhi) && (rhs == dlo || rhs == dhi)) {
                    nd->def_mask |= scratch;
                }
            }
            break;
        case MI_T2_DIV:
            nd->lat = (arch == PIR_ARCH_THUMB2) ? 7u : 12u;
            break;
        case MI_T2_FDIV: case MI_T2_FSQRT:
            nd->lat = 14u;
            break;
        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL:
        case MI_T2_FNEG: case MI_T2_FABS: case MI_T2_VMOV_F:
        case MI_T2_VMOV_G2S: case MI_T2_VMOV_S2G:
            nd->lat = (arch == PIR_ARCH_THUMB2) ? 1u : 4u;
            break;
        case MI_T2_FCVT_F2F: case MI_T2_VMOV_G2D: case MI_T2_VMOV_D2G:
            nd->lat = (arch == PIR_ARCH_THUMB2) ? 1u : 4u;
            wide_fp = true;
            break;
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
            nd->lat = (arch == PIR_ARCH_THUMB2) ? 1u : 4u;
            nd->def_mask |= d15_mask;
            break;
        case MI_T2_LOAD_IMM_FP:
            nd->lat = (arch == PIR_ARCH_THUMB2) ? 2u : 4u;
            nd->def_mask |= scratch;
            break;
        case MI_T2_SYM_ADDR:
            if (arch != PIR_ARCH_THUMB2 || ins->op_count < 2u ||
                ins->ops[1].kind != MOP_SYM ||
                ins->ops[1].u.sym.is_tls || ins->ops[1].u.sym.use_got) {
                return false;
            }
            nd->lat = 1u;
            if (ins->ops[1].u.sym.offset != 0) nd->def_mask |= scratch;
            break;
        case MI_T2_LI: case MI_T2_MOV:
        case MI_T2_NEG:
        case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
        case MI_T2_EXT:
        case MI_T2_CMP_SET: case MI_T2_SELECT: case MI_T2_FCMP_SET: case MI_T2_FSELECT:
            nd->lat = 1u;
            break;
        case MI_T2_ADD: case MI_T2_SUB:
            nd->lat = 1u;
            if (ins->aux_id != 0u) nd->def_mask |= scratch;
            break;
        case MI_T2_ADDI:
            nd->lat = 1u;
            if (arch != PIR_ARCH_THUMB2 || ins->op_count < 3u || ins->ops[2].kind != MOP_IMM ||
                ins->ops[2].u.imm < -4095 || ins->ops[2].u.imm > 4095) {
                nd->def_mask |= scratch;
            }
            break;
        case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI:
        case MI_T2_CMPI_SET: case MI_T2_CMP_SELECT:
            nd->lat = 1u;
            nd->def_mask |= scratch;
            break;
        case MI_T2_BITOP:
            if (ins->aux_id == 4u) return false; /* popcnt clobbers multiple scratches */
            nd->lat = 1u;
            if (arch == PIR_ARCH_ARM32 && ins->aux_id == 1u && !pir_arm_has_rbit(target)) {
                nd->def_mask |= scratch;
            }
            break;
        default:
            return false;
    }

    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind != MOP_PREG) continue;
        MPReg r = ins->ops[k].u.preg;
        if ((r == T2_SP || r == T2_PC) && ins->ops[k].is_def) return false;
        uint64_t b = sched_t2_reg_bit(r, wide_fp);
        if (ins->ops[k].is_def) nd->def_mask |= b;
        if (ins->ops[k].is_use) nd->use_mask |= b;
    }
    return true;
}

static bool sched_analyze_rv(const MInst *ins, PirArch arch, SchedNode *nd) {
    memset(nd, 0, sizeof(*nd));
    if (ins->is_call || ins->is_volatile) return false;

    uint64_t scratch = (arch == PIR_ARCH_RV32EC)
                       ? ((UINT64_C(1) << 5u) | (UINT64_C(1) << 6u) | (UINT64_C(1) << 7u))
                       : ((UINT64_C(1) << 29u) | (UINT64_C(1) << 30u) | (UINT64_C(1) << 31u));

    switch ((unsigned)ins->op) {
        case MI_RV32_LD: case MI_RV32_FLD:
            if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            nd->is_load = true;
            nd->lat = (ins->op == MI_RV32_FLD || arch == PIR_ARCH_RV64) ? 3u : 2u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = ins->width ? ins->width : 4u;
            if (nd->mem_off < -2048 || nd->mem_off > 2047) nd->def_mask |= scratch;
            break;
        case MI_RV32_ST: case MI_RV32_FST:
            if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            nd->is_store = true;
            nd->lat = 1u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = ins->width ? ins->width : 4u;
            if (nd->mem_off < -2048 || nd->mem_off > 2047) nd->def_mask |= scratch;
            break;
        case MI_RV32_MUL: case MI_RV32_MULH: case MI_RV32_MULHU:
            nd->lat = 3u;
            break;
        case MI_RV32_DIV: case MI_RV32_DIVU: case MI_RV32_REM: case MI_RV32_REMU:
        case MI_RV32_FDIV: case MI_RV32_FSQRT:
            nd->lat = 12u;
            break;
        case MI_RV32_LOAD_IMM_F64:
            nd->lat = 4u;
            nd->def_mask |= scratch;
            break;
        case MI_RV32_FMV_RR: case MI_RV32_FMV_W_X: case MI_RV32_FMV_X_W:
        case MI_RV32_FNEG: case MI_RV32_FABS:
            nd->lat = 1u;
            break;
        case MI_RV32_FADD: case MI_RV32_FSUB: case MI_RV32_FMUL:
        case MI_RV32_FEQ: case MI_RV32_FLT: case MI_RV32_FLE:
        case MI_RV32_FCVT_S_D: case MI_RV32_FCVT_D_S:
        case MI_RV32_FCVT_F_W: case MI_RV32_FCVT_F_WU:
        case MI_RV32_FCVT_W_F: case MI_RV32_FCVT_WU_F:
            nd->lat = 4u;
            break;
        case MI_RV32_SYM_ADDR:
            if (ins->op_count < 2u || ins->ops[1].kind != MOP_SYM ||
                ins->ops[1].u.sym.is_tls || ins->ops[1].u.sym.use_got) {
                return false;
            }
            nd->lat = 1u;
            if (ins->ops[1].u.sym.offset != 0) nd->def_mask |= scratch;
            break;
        case MI_RV32_LI: case MI_RV32_MV:
        case MI_RV32_ADD: case MI_RV32_SUB:
        case MI_RV32_AND: case MI_RV32_ANDI:
        case MI_RV32_OR: case MI_RV32_ORI:
        case MI_RV32_XOR: case MI_RV32_XORI:
        case MI_RV32_SLL: case MI_RV32_SLLI:
        case MI_RV32_SRL: case MI_RV32_SRLI:
        case MI_RV32_SRA: case MI_RV32_SRAI:
        case MI_RV32_SLT: case MI_RV32_SLTI:
        case MI_RV32_SLTU: case MI_RV32_SLTIU:
        case MI_RV32_SEQZ: case MI_RV32_SNEZ:
            nd->lat = 1u;
            break;
        case MI_RV32_ADDI:
            nd->lat = 1u;
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                (ins->ops[2].u.imm < -2048 || ins->ops[2].u.imm > 2047)) {
                nd->def_mask |= scratch;
            }
            break;
        default:
            return false;
    }

    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind != MOP_PREG) continue;
        MPReg r = ins->ops[k].u.preg;
        if (r == RV32_ZERO) continue;
        if (r == RV32_SP && ins->ops[k].is_def) return false;
        if (r >= 64u) return false;
        uint64_t b = UINT64_C(1) << r;
        if (ins->ops[k].is_def) nd->def_mask |= b;
        if (ins->ops[k].is_use) nd->use_mask |= b;
    }
    return true;
}

static bool sched_mem_disjoint(const SchedNode *nodes, uint32_t i, uint32_t j) {
    if (!nodes[i].has_mem_addr || !nodes[j].has_mem_addr) return false;
    if (nodes[i].mem_base != nodes[j].mem_base) return false;
    MPReg base = nodes[i].mem_base;
    if (base >= 64u) return false;
    uint64_t base_bit = UINT64_C(1) << base;
    for (uint32_t k = i; k < j; ++k) {
        if ((nodes[k].def_mask & base_bit) != 0u) return false;
    }
    int64_t a0 = nodes[i].mem_off;
    int64_t b0 = nodes[j].mem_off;
    int64_t aw = (int64_t)nodes[i].mem_w;
    int64_t bw = (int64_t)nodes[j].mem_w;
    if (a0 > INT64_MAX - 16 || a0 < INT64_MIN + 16 ||
        b0 > INT64_MAX - 16 || b0 < INT64_MIN + 16 ||
        a0 > INT64_MAX - aw || b0 > INT64_MAX - bw) {
        return false;
    }
    int64_t a1 = a0 + aw;
    int64_t b1 = b0 + bw;
    return (a1 <= b0) || (b1 <= a0);
}

static void sched_region(MInst *insts, const SchedNode *nodes, uint32_t n, bool cluster_mem) {
    if (n < 3u) return;

    uint8_t  dep[SCHED_MAX_REGION][SCHED_MAX_REGION];
    uint16_t prio[SCHED_MAX_REGION];
    uint16_t rem_preds[SCHED_MAX_REGION];
    uint32_t ready_cycle[SCHED_MAX_REGION];
    uint8_t  scheduled[SCHED_MAX_REGION];
    uint32_t order[SCHED_MAX_REGION];

    for (uint32_t i = 0u; i < n; ++i) {
        memset(dep[i], 0, n);
        rem_preds[i]   = 0u;
        ready_cycle[i] = 0u;
        scheduled[i]   = 0u;
    }

    for (uint32_t i = 0u; i < n; ++i) {
        for (uint32_t j = i + 1u; j < n; ++j) {
            uint8_t edge = 0u; /* stored as latency + 1 */
            if ((nodes[i].def_mask & nodes[j].use_mask) != 0u) {
                uint8_t e = (uint8_t)(nodes[i].lat + 1u);
                if (cluster_mem && nodes[i].is_load &&
                    (nodes[i].def_mask & nodes[j].addr_use_mask) != 0u && e < 3u) {
                    e = 3u; /* Cortex-M4 AGU load-use hazard: separate by >=1 op */
                }
                if (e > edge) edge = e;
            }
            if ((nodes[i].def_mask & nodes[j].def_mask) != 0u) {
                if (2u > edge) edge = 2u; /* WAW: lat 1 */
            }
            if ((nodes[i].use_mask & nodes[j].def_mask) != 0u) {
                if (1u > edge) edge = 1u; /* WAR: lat 0 */
            }
            if ((nodes[i].is_store && (nodes[j].is_load || nodes[j].is_store)) ||
                (nodes[i].is_load && nodes[j].is_store)) {
                if (!sched_mem_disjoint(nodes, i, j)) {
                    if (2u > edge) edge = 2u; /* mem ordering: lat 1 */
                }
            }
            if (edge != 0u) {
                dep[i][j] = edge;
                rem_preds[j]++;
            }
        }
    }

    /* Bottom-up critical-path latency priority. */
    for (uint32_t i = n; i-- > 0u; ) {
        uint16_t p = nodes[i].lat;
        for (uint32_t j = i + 1u; j < n; ++j) {
            if (dep[i][j] != 0u) {
                uint16_t cand = (uint16_t)((uint16_t)(dep[i][j] - 1u) + prio[j]);
                if (cand > p) p = cand;
            }
        }
        prio[i] = p;
    }

    uint32_t cur_cycle = 0u;
    bool prev_was_mem = false;
    bool changed = false;
    for (uint32_t step = 0u; step < n; ++step) {
        uint32_t best = UINT32_MAX;
        bool     best_stall_free = false;
        bool     best_mem_pair = false;
        for (uint32_t i = 0u; i < n; ++i) {
            if (scheduled[i] || rem_preds[i] != 0u) continue;
            bool sf = (ready_cycle[i] <= cur_cycle);
            bool mp = (cluster_mem && prev_was_mem && sf &&
                       (nodes[i].is_load || nodes[i].is_store));
            if (best == UINT32_MAX) {
                best = i;
                best_stall_free = sf;
                best_mem_pair = mp;
                continue;
            }
            if (sf != best_stall_free) {
                if (sf) { best = i; best_stall_free = true; best_mem_pair = mp; }
                continue;
            }
            if (mp != best_mem_pair) {
                if (mp) { best = i; best_mem_pair = true; }
                continue;
            }
            if (!sf && ready_cycle[i] != ready_cycle[best]) {
                if (ready_cycle[i] < ready_cycle[best]) best = i;
                continue;
            }
            if (prio[i] > prio[best]) {
                best = i;
            }
        }
        if (ready_cycle[best] > cur_cycle) cur_cycle = ready_cycle[best];
        order[step] = best;
        if (best != step) changed = true;
        scheduled[best] = 1u;
        prev_was_mem = (nodes[best].is_load || nodes[best].is_store);
        for (uint32_t j = best + 1u; j < n; ++j) {
            if (dep[best][j] != 0u) {
                uint32_t avail = cur_cycle + (uint32_t)(dep[best][j] - 1u);
                if (avail > ready_cycle[j]) ready_cycle[j] = avail;
                rem_preds[j]--;
            }
        }
        cur_cycle++;
    }

    if (!changed) return;
    MInst tmp[SCHED_MAX_REGION];
    for (uint32_t i = 0u; i < n; ++i) tmp[i] = insts[order[i]];
    memcpy(insts, tmp, (size_t)n * sizeof(MInst));
}

/* Post-RA intra-region anti-dependency (WAR/WAW) renaming for RISC-V using
 * untouched reserved scratch registers. Breaks single-register serialization
 * in unrolled MAC/load-use loops when RA had <= 1 free allocatable register. */
static void sched_rename_rv_anti_deps(MInst *insts, SchedNode *nodes, uint32_t n, PirArch arch) {
    if (n < 4u) return;
    MPReg scratch[3];
    if (arch == PIR_ARCH_RV32EC) {
        scratch[0] = RV32_GP(5);  /* t0 */
        scratch[1] = RV32_GP(6);  /* t1 */
        scratch[2] = RV32_GP(7);  /* t2 */
    } else {
        scratch[0] = RV32_GP(29); /* t4 */
        scratch[1] = RV32_GP(30); /* t5 */
        scratch[2] = RV32_GP(31); /* t6 */
    }
    uint64_t smask = (UINT64_C(1) << scratch[0]) |
                     (UINT64_C(1) << scratch[1]) |
                     (UINT64_C(1) << scratch[2]);
    for (uint32_t k = 0u; k < n; ++k) {
        if (((nodes[k].def_mask | nodes[k].use_mask) & smask) != 0u) return;
    }

    uint32_t busy_until[3] = { 0u, 0u, 0u };
    uint32_t rr = 0u;
    for (uint32_t i = 0u; i + 2u < n; ++i) {
        uint64_t dm = nodes[i].def_mask;
        if (dm == 0u || (dm & (dm - 1u)) != 0u) continue;
        if ((nodes[i].use_mask & dm) != 0u) continue;
        /* Only rename integer GP registers (bits 1..31), never x0/sp/fp. */
        if ((dm & UINT64_C(0xFFFFFFFF)) == 0u) continue;
        MPReg r = 0u;
        uint64_t tmp = dm;
        while ((tmp & 1u) == 0u) { tmp >>= 1u; r++; }
        if (r == RV32_ZERO || r == RV32_SP || r == RV32_GP(8)) continue;

        /* Find a later pure redefinition j of r so web [i, j) is provably dead at j. */
        uint32_t j = UINT32_MAX;
        bool has_use = false;
        for (uint32_t k = i + 1u; k < n; ++k) {
            bool u = (nodes[k].use_mask & dm) != 0u;
            bool d = (nodes[k].def_mask & dm) != 0u;
            if (d && !u) {
                j = k;
                break;
            }
            if (u) has_use = true;
        }
        if (j == UINT32_MAX || !has_use) continue;

        uint32_t pick = 3u;
        for (uint32_t t = 0u; t < 3u; ++t) {
            uint32_t idx = (rr + t) % 3u;
            if (busy_until[idx] <= i) {
                pick = idx;
                rr = (idx + 1u) % 3u;
                break;
            }
        }
        if (pick >= 3u) continue;

        MPReg nr = scratch[pick];
        uint64_t nbit = UINT64_C(1) << nr;
        for (uint32_t k = i; k < j; ++k) {
            if (((nodes[k].def_mask | nodes[k].use_mask) & dm) == 0u) continue;
            for (uint8_t m = 0u; m < insts[k].op_count; ++m) {
                if (insts[k].ops[m].kind == MOP_PREG && insts[k].ops[m].u.preg == r) {
                    insts[k].ops[m].u.preg = nr;
                }
            }
            if (nodes[k].def_mask & dm)      nodes[k].def_mask      = (nodes[k].def_mask & ~dm) | nbit;
            if (nodes[k].use_mask & dm)      nodes[k].use_mask      = (nodes[k].use_mask & ~dm) | nbit;
            if (nodes[k].addr_use_mask & dm) nodes[k].addr_use_mask = (nodes[k].addr_use_mask & ~dm) | nbit;
            if (nodes[k].has_mem_addr && nodes[k].mem_base == r) nodes[k].mem_base = nr;
        }
        busy_until[pick] = j;
    }
}

void pir_sched_run(MFunc *mf) {
    if (!mf || !mf->target) return;
    PirArch arch = mf->target->arch;
    bool is_t2 = (arch == PIR_ARCH_THUMB2 || arch == PIR_ARCH_ARM32);
    bool is_rv = (arch == PIR_ARCH_RV32 || arch == PIR_ARCH_RV32EC || arch == PIR_ARCH_RV64);
    if (!is_t2 && !is_rv) return;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        uint32_t ninst = blk->insts.len;
        if (ninst < 3u) continue;

        uint32_t i = 0u;
        while (i < ninst) {
            SchedNode nodes[SCHED_MAX_REGION];
            uint32_t rlen = 0u;
            while (i + rlen < ninst && rlen < SCHED_MAX_REGION) {
                const MInst *ins = &blk->insts.data[i + rlen];
                bool ok = is_t2 ? sched_analyze_t2(ins, mf->target, &nodes[rlen])
                                : sched_analyze_rv(ins, arch, &nodes[rlen]);
                if (!ok) break;
                rlen++;
            }
            if (rlen >= 3u) {
                if (is_rv) {
                    sched_rename_rv_anti_deps(&blk->insts.data[i], nodes, rlen, arch);
                }
                sched_region(&blk->insts.data[i], nodes, rlen, arch == PIR_ARCH_THUMB2);
            }
            i += (rlen > 0u) ? rlen : 1u;
        }
    }
}
