/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Descriptor-Driven Post-RA Intra-Block Latency List Scheduler for In-Order
 * and Multi-Issue RISC/Mainframe Cores.
 *
 * Targets: ARM64, Thumb-1, Thumb-2, ARM32, RV32, RV32EC, RV64, LoongArch64,
 *          MIPS32, MIPS64, PPC32, PPC64, SPARC32, SPARC64, s390x, Xtensa.
 * Runs right after frame lowering (identically for ASM and direct-obj emission),
 * reordering maximal barrier-free regions to hide load-use, multiply, and
 * floating-point pipeline latencies, with optional caller/window-saved GP and
 * scalar FP scratch anti-dependency (WAR/WAW) renaming.
 */

#include "backend/backend.h"
#include "target/target.h"

#include <stdlib.h>
#include <string.h>

#define SCHED_MAX_REGION 128u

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
    bool     reads_flags;
    bool     writes_flags;
} SchedNode;

typedef bool (*SchedAnalyzeFn)(const MInst *ins, const PirTargetSpec *target, SchedNode *nd);

typedef struct {
    PirArch        arch;
    SchedAnalyzeFn analyze;
    bool           cluster_mem;
    uint64_t       rename_cand_mask;      /* Caller/window-saved GP regs safe for WAR/WAW renaming */
    uint64_t       prime_rename_mask;     /* Compact/compressed GP subset preferred on tie-breaks */
    uint64_t       call_arg_gp_mask;      /* GP regs conservatively used by calls */
    uint64_t       ret_gp_mask;           /* GP regs conservatively live-out at exit blocks */
    uint64_t       call_clobber_gp_mask;  /* GP regs clobbered by calls */
    uint64_t       rename_gp_mask;        /* All valid GP register bits for this arch */
    uint64_t       no_rename_mask;        /* Special/reserved GP regs never renamed away */
    uint64_t       rename_fp_cand_mask;   /* Caller-saved FP regs safe for WAR/WAW renaming (bits 32..63) */
    uint64_t       prime_rename_fp_mask;  /* Compact/compressed FP subset preferred on tie-breaks */
    uint64_t       call_arg_fp_mask;      /* FP regs conservatively used by calls (bits 32..63) */
    uint64_t       ret_fp_mask;           /* FP regs conservatively live-out at exit blocks (bits 32..63) */
    uint64_t       call_clobber_fp_mask;  /* FP regs clobbered by calls (bits 32..63) */
    uint64_t       rename_fp_mask;        /* All valid FP register bits for this arch (bits 32..63) */
} SchedArchDesc;

/* =========================================================================
 * 0. Shared Analyzer Helpers
 * ========================================================================= */

typedef uint64_t (*SchedRegBitFn)(MPReg r, uint8_t op_idx, const MInst *ins, uint32_t flags);

static bool sched_analyze_mem_imm(const MInst *ins, SchedNode *nd,
                                  bool is_store, uint8_t lat, uint8_t default_w,
                                  int64_t min_off, int64_t max_off,
                                  uint64_t out_of_range_clobber) {
    if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
        return false;
    }
    if (is_store) nd->is_store = true;
    else          nd->is_load  = true;
    nd->lat          = lat;
    nd->has_mem_addr = true;
    nd->mem_base     = ins->ops[1].u.preg;
    nd->mem_off      = ins->ops[2].u.imm;
    nd->mem_w        = ins->width ? ins->width : default_w;
    if (out_of_range_clobber != 0u && (nd->mem_off < min_off || nd->mem_off > max_off)) {
        nd->def_mask |= out_of_range_clobber;
    }
    return true;
}

static bool sched_collect_preg_masks(const MInst *ins, SchedNode *nd,
                                     uint32_t max_reg, MPReg zero_reg,
                                     uint64_t forbid_def_mask,
                                     SchedRegBitFn reg_bit_fn, uint32_t fn_flags) {
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind != MOP_PREG) continue;
        MPReg r = ins->ops[k].u.preg;
        if (r == zero_reg) continue;
        if (ins->ops[k].is_def && r < 64u && (forbid_def_mask & (UINT64_C(1) << r)) != 0u) {
            return false;
        }
        if (r >= max_reg) return false;
        uint64_t b = reg_bit_fn ? reg_bit_fn(r, k, ins, fn_flags) : (UINT64_C(1) << r);
        if (ins->ops[k].is_def) nd->def_mask |= b;
        if (ins->ops[k].is_use) nd->use_mask |= b;
    }
    return true;
}

/* =========================================================================
 * 1. ARM Thumb-2 / ARM32 Analyzer
 * ========================================================================= */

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

static uint64_t sched_t2_reg_bit_cb(MPReg r, uint8_t op_idx, const MInst *ins, uint32_t flags) {
    (void)op_idx;
    (void)ins;
    return sched_t2_reg_bit(r, flags != 0u);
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
        case MI_T2_LD: case MI_T2_ST: {
            bool is_st = (ins->op == MI_T2_ST);
            uint8_t lat = is_st ? 1u : ((arch == PIR_ARCH_THUMB2) ? 2u : 3u);
            int64_t max_off = (arch == PIR_ARCH_THUMB2) ? 4095 : 255;
            if (!sched_analyze_mem_imm(ins, nd, is_st, lat, 4u, -255, max_off, scratch)) {
                return false;
            }
            nd->addr_use_mask = sched_t2_reg_bit(nd->mem_base, false);
            break;
        }
        case MI_T2_LD_IDX: case MI_T2_ST_IDX: {
            bool is_st = (ins->op == MI_T2_ST_IDX);
            if (is_st) nd->is_store = true;
            else       nd->is_load  = true;
            nd->lat = is_st ? 1u : ((arch == PIR_ARCH_THUMB2) ? 2u : 3u);
            if (ins->op_count >= 2u && ins->ops[1].kind == MOP_PREG) {
                nd->addr_use_mask |= sched_t2_reg_bit(ins->ops[1].u.preg, false);
            }
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_PREG) {
                nd->addr_use_mask |= sched_t2_reg_bit(ins->ops[2].u.preg, false);
            }
            if (arch == PIR_ARCH_ARM32 && ins->op_count >= 4u && ins->ops[3].kind == MOP_IMM &&
                ins->ops[3].u.imm != 0 &&
                (ins->width == 2u || (!is_st && ins->width == 1u && ins->is_signed))) {
                nd->def_mask |= scratch;
            }
            break;
        }
        case MI_T2_VLD: case MI_T2_VST: {
            bool is_st = (ins->op == MI_T2_VST);
            uint8_t lat = is_st ? 1u : ((arch == PIR_ARCH_THUMB2) ? ((ins->width == 8u) ? 3u : 2u) : 3u);
            if (!sched_analyze_mem_imm(ins, nd, is_st, lat, 4u, -1020, 1020, 0u)) {
                return false;
            }
            if (nd->mem_off < -1020 || nd->mem_off > 1020 ||
                ((uint64_t)nd->mem_off & 3u) != 0u) return false;
            nd->mem_w = (ins->width == 8u) ? 8u : 4u;
            nd->addr_use_mask = sched_t2_reg_bit(nd->mem_base, false);
            break;
        }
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
            nd->lat = (ins->width == 8u) ? 28u : 14u;
            break;
        case MI_T2_FMADD:
            nd->lat = (arch == PIR_ARCH_THUMB2) ? 3u : 6u;
            break;
        case MI_T2_FADD: case MI_T2_FSUB:
            nd->lat = (arch == PIR_ARCH_THUMB2) ? ((ins->width == 8u) ? 2u : 1u) : 4u;
            break;
        case MI_T2_FMUL:
            nd->lat = (arch == PIR_ARCH_THUMB2) ? ((ins->width == 8u) ? 3u : 1u) : 4u;
            break;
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
            nd->lat = 1u;
            break;
        case MI_T2_CMP_SET: case MI_T2_SELECT: case MI_T2_FCMP_SET: case MI_T2_FSELECT:
            nd->lat = 1u;
            nd->reads_flags  = true;
            nd->writes_flags = true;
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
            nd->lat = 1u;
            nd->def_mask |= scratch;
            break;
        case MI_T2_CMPI_SET: case MI_T2_CMP_SELECT:
            nd->lat = 1u;
            nd->def_mask |= scratch;
            nd->reads_flags  = true;
            nd->writes_flags = true;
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

    return sched_collect_preg_masks(ins, nd, UINT32_MAX, MREG_NONE,
                                    (UINT64_C(1) << T2_SP) | (UINT64_C(1) << T2_PC),
                                    sched_t2_reg_bit_cb, wide_fp ? 1u : 0u);
}

/* =========================================================================
 * 2. RISC-V (RV32 / RV32EC / RV64 + RVV) & LoongArch64 Analyzer
 * ========================================================================= */

static uint32_t sched_vec_arr_lanes(MVecArr a) {
    switch (a) {
        case MARR_NONE: return 0u;
        case MARR_8B:   return 8u;
        case MARR_4H:   return 4u;
        case MARR_2S:   return 2u;
        case MARR_16B:  return 16u;
        case MARR_8H:   return 8u;
        case MARR_4S:   return 4u;
        case MARR_2D:   return 2u;
        case MARR_32B:  return 32u;
        case MARR_16H:  return 16u;
        case MARR_8S:   return 8u;
        case MARR_4D:   return 4u;
        case MARR_64B:  return 64u;
        case MARR_32H:  return 32u;
        case MARR_16S:  return 16u;
        case MARR_8D:   return 8u;
    }
    return 0u;
}

static uint8_t sched_vec_arr_bytes(MVecArr a) {
    switch (a) {
        case MARR_NONE:
            return 0u;
        case MARR_8B:  case MARR_4H:  case MARR_2S:
            return 8u;
        case MARR_16B: case MARR_8H:  case MARR_4S:  case MARR_2D:
            return 16u;
        case MARR_32B: case MARR_16H: case MARR_8S:  case MARR_4D:
            return 32u;
        case MARR_64B: case MARR_32H: case MARR_16S: case MARR_8D:
            return 64u;
    }
    return 0u;
}

static bool sched_rv64_is_lmul2(const PirTargetSpec *target, MVecArr arr, uint8_t width) {
    if (!target || target->arch != PIR_ARCH_RV64 || target->caps.max_simd_bits != 128u) {
        return false;
    }
    if (width == 32u) return true;
    return arr != MARR_NONE && sched_vec_arr_bytes(arr) == 32u;
}

/* Map RV64 GP/FP/RVV physical register to SchedNode bitmask.
 * For RVV regs (r >= 32), RV32_FP(k) maps to hardware v((k + 1) & 31).
 * When lmul2 is true, an LMUL=m2 pair (v_even, v_even + 1) occupies BOTH
 * RV32_FP((v_even + 31) & 31) and RV32_FP(v_even), preventing any LMUL=m1
 * op touching either register from reordering across the LMUL=m2 op. */
static uint64_t sched_rv64_vreg_bit(MPReg r, bool lmul2) {
    if (r < 32u) return (r == RV32_ZERO) ? 0u : (UINT64_C(1) << r);
    if (r >= 64u) return 0u;
    if (!lmul2) return UINT64_C(1) << r;
    uint32_t v      = (rv32_reg_num(r) + 1u) & 31u;
    uint32_t v_even = v & ~1u;
    uint32_t p0     = (v_even + 31u) & 31u;
    uint32_t p1     = v_even;
    return (UINT64_C(1) << (32u + p0)) | (UINT64_C(1) << (32u + p1));
}

static uint64_t sched_rv64_reg_bit_cb(MPReg r, uint8_t op_idx, const MInst *ins, uint32_t flags) {
    (void)ins;
    bool lmul2 = (op_idx < 32u) && ((flags & (1u << op_idx)) != 0u);
    return sched_rv64_vreg_bit(r, lmul2);
}

static bool sched_analyze_rv(const MInst *ins, const PirTargetSpec *target, SchedNode *nd) {
    PirArch arch = target->arch;
    bool is_la64 = (arch == PIR_ARCH_LOONGARCH64);
    bool is_64   = (arch == PIR_ARCH_RV64 || is_la64);
    memset(nd, 0, sizeof(*nd));
    if (ins->is_call || ins->is_volatile) return false;

    uint64_t scratch = (arch == PIR_ARCH_RV32EC)
                       ? ((UINT64_C(1) << 5u) | (UINT64_C(1) << 6u) | (UINT64_C(1) << 7u))
                       : ((UINT64_C(1) << 29u) | (UINT64_C(1) << 30u) | (UINT64_C(1) << 31u));
    /* RVV hardware scratches: v30 = RV32_FP(29) [bit 61], v31 = RV32_FP(30) [bit 62],
     * v0 = RV32_FP(31) [bit 63]. */
    uint64_t v30_bit  = UINT64_C(1) << 61u;
    uint64_t v31_bit  = UINT64_C(1) << 62u;
    uint64_t v0_bit   = UINT64_C(1) << 63u;
    uint64_t vscratch = v30_bit | v31_bit | v0_bit;

    uint32_t m2_op_mask = 0u;
    uint32_t force_use_op0 = 0u;

    switch ((unsigned)ins->op) {
        case MI_COPY:
            if (arch != PIR_ARCH_RV64 || ins->op_count != 2u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG) {
                return false;
            }
            nd->lat = 1u;
            if (ins->width >= 16u && sched_rv64_is_lmul2(target, ins->arr, ins->width)) {
                m2_op_mask = 0x3u;
            }
            break;
        case MI_RV32_LD: case MI_RV32_FLD: case MI_RV32_ST: case MI_RV32_FST: {
            bool is_st = (ins->op == MI_RV32_ST || ins->op == MI_RV32_FST);
            uint8_t lat = is_st ? 1u : ((ins->op == MI_RV32_FLD || is_64) ? 3u : 2u);
            if (!sched_analyze_mem_imm(ins, nd, is_st, lat, is_64 ? 8u : 4u,
                                       -2048, 2047, scratch)) {
                return false;
            }
            break;
        }
        case MI_RV32_MUL: case MI_RV32_MULH: case MI_RV32_MULHU:
            nd->lat = 3u;
            break;
        case MI_RV32_DIV: case MI_RV32_DIVU: case MI_RV32_REM: case MI_RV32_REMU:
            nd->lat = (is_64 && ins->width != 4u) ? 66u : 34u;
            break;
        case MI_RV32_FDIV: case MI_RV32_FSQRT:
            nd->lat = (ins->width == 8u) ? 24u : 14u;
            break;
        case MI_RV32_LOAD_IMM_F64:
            nd->lat = 4u;
            nd->def_mask |= scratch;
            break;
        case MI_RV32_FMV_RR:
            nd->lat = 1u;
            if (arch == PIR_ARCH_RV64 && ins->width >= 16u &&
                sched_rv64_is_lmul2(target, ins->arr, ins->width)) {
                m2_op_mask = 0x3u;
            }
            break;
        case MI_RV32_FMV_W_X: case MI_RV32_FMV_X_W:
        case MI_RV32_FNEG: case MI_RV32_FABS:
            nd->lat = 1u;
            break;
        case MI_RV32_FEQ: case MI_RV32_FLT: case MI_RV32_FLE:
            nd->lat = is_la64 ? 4u : 2u;
            if (is_la64) {
                nd->reads_flags  = true;
                nd->writes_flags = true;
            }
            break;
        case MI_RV32_FCVT_WU_F:
            if (is_la64) return false; /* emits internal branch sequence */
            nd->lat = 2u;
            break;
        case MI_RV32_FADD:
            nd->lat = (ins->op_count == 4u || ins->aux_id != 0u) ? 5u : 4u; /* FMA = 5 cyc, FADD = 4 cyc */
            break;
        case MI_RV32_FSUB: case MI_RV32_FMUL:
            nd->lat = 4u;
            break;
        case MI_RV32_FCVT_S_D: case MI_RV32_FCVT_D_S:
        case MI_RV32_FCVT_F_W: case MI_RV32_FCVT_F_WU:
        case MI_RV32_FCVT_W_F:
            nd->lat = is_la64 ? 4u : 2u;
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
        case MI_RV32_AND: case MI_RV32_OR: case MI_RV32_XOR:
        case MI_RV32_SLL: case MI_RV32_SLLI:
        case MI_RV32_SRL: case MI_RV32_SRLI:
        case MI_RV32_SRA: case MI_RV32_SRAI:
        case MI_RV32_SLT: case MI_RV32_SLTI:
        case MI_RV32_SLTU: case MI_RV32_SLTIU:
        case MI_RV32_SEQZ: case MI_RV32_SNEZ:
            nd->lat = 1u;
            break;
        case MI_RV32_ANDI: case MI_RV32_ORI: case MI_RV32_XORI:
            nd->lat = 1u;
            if (!is_la64 && ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                (ins->ops[2].u.imm < -2048 || ins->ops[2].u.imm > 2047)) {
                nd->def_mask |= scratch;
            }
            break;
        case MI_RV32_ADDI:
            nd->lat = 1u;
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                (ins->ops[2].u.imm < -2048 || ins->ops[2].u.imm > 2047)) {
                nd->def_mask |= scratch;
            }
            break;

        /* ---- RV64 RVV 1.0 Vector Instructions ---- */
        case MI_VEC_LD: case MI_VEC_ST: {
            if (arch != PIR_ARCH_RV64) return false;
            if (ins->op_count < 3u || ins->ops[0].kind != MOP_PREG ||
                !rv32_is_fp_preg(ins->ops[0].u.preg) ||
                ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            bool is_st   = (ins->op == MI_VEC_ST);
            bool is_m2   = sched_rv64_is_lmul2(target, ins->arr, ins->width);
            int64_t disp = ins->ops[2].u.imm;
            if (ins->op_count >= 4u) {
                if (is_m2) return false;
                if (ins->ops[3].kind != MOP_PREG && ins->ops[3].kind != MOP_IMM) return false;
                if (is_st) nd->is_store = true;
                else       nd->is_load  = true;
                nd->lat = is_st ? 1u : 4u;
                if (disp != 0 || ins->ops[3].kind == MOP_IMM) nd->def_mask |= scratch;
                if (sched_vec_arr_lanes(ins->arr) > 31u)      nd->def_mask |= scratch;
            } else {
                uint8_t def_w = sched_vec_arr_bytes(ins->arr);
                uint8_t mw    = ins->width ? ins->width : def_w;
                if (is_st) nd->is_store = true;
                else       nd->is_load  = true;
                nd->lat = is_st ? 1u : 4u;
                if (mw != 0u) {
                    nd->has_mem_addr = true;
                    nd->mem_base     = ins->ops[1].u.preg;
                    nd->mem_off      = disp;
                    nd->mem_w        = mw;
                }
                if (disp != 0) nd->def_mask |= scratch;
                if (!is_m2 && (mw == 0u || mw > 31u || sched_vec_arr_lanes(ins->arr) > 31u)) {
                    nd->def_mask |= scratch;
                }
                if (is_m2) m2_op_mask = 0x1u;
            }
            break;
        }
        case MI_VEC_ZERO: {
            if (arch != PIR_ARCH_RV64 || ins->op_count < 1u || ins->ops[0].kind != MOP_PREG) {
                return false;
            }
            bool is_m2 = sched_rv64_is_lmul2(target, ins->arr, ins->width);
            nd->lat = 1u;
            if (is_m2) m2_op_mask = 0x1u;
            else if (ins->width > 31u) nd->def_mask |= scratch;
            break;
        }
        case MI_VEC_SPLAT: {
            if (arch != PIR_ARCH_RV64 || ins->op_count < 2u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG) {
                return false;
            }
            bool is_m2 = sched_rv64_is_lmul2(target, ins->arr, ins->width);
            nd->lat = 2u;
            if (is_m2) m2_op_mask = 0x1u;
            if (sched_vec_arr_lanes(ins->arr) > 31u) nd->def_mask |= scratch;
            break;
        }
        case MI_VEC_ADD:  case MI_VEC_SUB:  case MI_VEC_MUL:
        case MI_VEC_SHL:  case MI_VEC_SHR:  case MI_VEC_SAR:
        case MI_VEC_AND:  case MI_VEC_OR:   case MI_VEC_XOR:
        case MI_VEC_NEG:
        case MI_VEC_FADD: case MI_VEC_FSUB: case MI_VEC_FMUL: case MI_VEC_FDIV:
        case MI_VEC_FNEG: case MI_VEC_FABS: case MI_VEC_FSQRT: {
            if (arch != PIR_ARCH_RV64 || ins->op_count < 2u || ins->ops[0].kind != MOP_PREG) {
                return false;
            }
            bool is_m2 = sched_rv64_is_lmul2(target, ins->arr, ins->width);
            if (ins->op == MI_VEC_FDIV || ins->op == MI_VEC_FSQRT)      nd->lat = 16u;
            else if (ins->op == MI_VEC_FADD || ins->op == MI_VEC_FSUB ||
                     ins->op == MI_VEC_FMUL || ins->op == MI_VEC_MUL)   nd->lat = 4u;
            else                                                         nd->lat = 2u;
            if (is_m2) {
                m2_op_mask = 0x3u;
                if (ins->op_count >= 3u && ins->ops[2].kind == MOP_PREG &&
                    rv32_is_fp_preg(ins->ops[2].u.preg)) {
                    m2_op_mask |= 0x4u;
                }
            }
            if (sched_vec_arr_lanes(ins->arr) > 31u ||
                (!is_m2 && (ins->op == MI_VEC_AND || ins->op == MI_VEC_OR || ins->op == MI_VEC_XOR) &&
                 ins->width > 31u)) {
                nd->def_mask |= scratch;
            }
            break;
        }
        case MI_VEC_FMA: {
            if (arch != PIR_ARCH_RV64 || ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_PREG) {
                return false;
            }
            bool is_m2 = sched_rv64_is_lmul2(target, ins->arr, ins->width);
            nd->lat = 4u;
            force_use_op0 = 1u; /* vmacc/vfmacc always reads accumulator vd */
            if (is_m2) {
                m2_op_mask = 0x5u; /* ops[0], ops[2] */
                if (ins->aux_id != 2u && rv32_is_fp_preg(ins->ops[1].u.preg)) {
                    m2_op_mask |= 0x2u;
                }
            }
            if (sched_vec_arr_lanes(ins->arr) > 31u) nd->def_mask |= scratch;
            break;
        }
        case MI_VEC_WMACC: {
            if (arch != PIR_ARCH_RV64 || ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_PREG ||
                !rv32_is_fp_preg(ins->ops[0].u.preg) ||
                !rv32_is_fp_preg(ins->ops[2].u.preg)) {
                return false;
            }
            bool is_m2  = sched_rv64_is_lmul2(target, ins->arr, ins->width);
            bool is_wv  = (ins->aux_id == 3u);
            bool is_vx  = (ins->aux_id == 4u || ins->aux_id == 5u);
            nd->lat = (ins->aux_id == 2u || ins->aux_id == 3u) ? 3u : 4u;
            if (ins->aux_id == 0u || ins->aux_id == 4u) {
                force_use_op0 = 1u; /* vwmacc.{vv,vx} reads wide accumulator vd */
            }
            if (is_m2) {
                m2_op_mask = 0x1u; /* ops[0] is wide LMUL=m2 */
                if (is_wv) m2_op_mask |= 0x4u; /* vwadd.wv ops[2] is wide LMUL=m2 */
            }
            /* Account for overlap staging copies into v0/v30/v31 in rv64_asm/encode. */
            uint32_t vd  = (rv32_reg_num(ins->ops[0].u.preg) + 1u) & 31u;
            uint32_t vs2 = (rv32_reg_num(ins->ops[2].u.preg) + 1u) & 31u;
            bool ov2 = !is_wv && (vd == vs2 || (is_m2 && ((vd + 1u) & 31u) == vs2));
            bool ov1 = false;
            if (!is_vx && rv32_is_fp_preg(ins->ops[1].u.preg)) {
                uint32_t vs1 = (rv32_reg_num(ins->ops[1].u.preg) + 1u) & 31u;
                ov1 = (vd == vs1 || (is_m2 && ((vd + 1u) & 31u) == vs1));
            }
            if (ov1 || ov2) nd->def_mask |= vscratch;
            if (sched_vec_arr_lanes(ins->arr) > 31u) nd->def_mask |= scratch;
            break;
        }
        case MI_VEC_CVT: {
            if (arch != PIR_ARCH_RV64 || ins->op_count < 2u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                !rv32_is_fp_preg(ins->ops[0].u.preg) ||
                !rv32_is_fp_preg(ins->ops[1].u.preg)) {
                return false;
            }
            uint32_t vl = sched_vec_arr_lanes(ins->arr);
            uint32_t vd = (rv32_reg_num(ins->ops[0].u.preg) + 1u) & 31u;
            uint32_t vs = (rv32_reg_num(ins->ops[1].u.preg) + 1u) & 31u;
            PirVecCvtKind ck = (PirVecCvtKind)ins->aux_id;
            nd->lat = 3u;
            switch (ck) {
                case PIR_VCVT_NONE:
                    return false;
                case PIR_VCVT_SEXT_B2H: case PIR_VCVT_SEXT_H2W: case PIR_VCVT_SEXT_W2D:
                case PIR_VCVT_ZEXT_B2H: case PIR_VCVT_ZEXT_H2W: case PIR_VCVT_ZEXT_W2D: {
                    bool is_m2 = sched_rv64_is_lmul2(target, ins->arr, ins->width);
                    if (is_m2) m2_op_mask = 0x1u;
                    if (vd == vs || (is_m2 && ((vd + 1u) & 31u) == vs)) {
                        nd->def_mask |= v0_bit | v30_bit;
                    }
                    break;
                }
                case PIR_VCVT_TRUNC_H2B: case PIR_VCVT_TRUNC_W2H: case PIR_VCVT_TRUNC_D2W: {
                    uint32_t eb = (ck == PIR_VCVT_TRUNC_H2B) ? 1u
                                : (ck == PIR_VCVT_TRUNC_W2H) ? 2u : 4u;
                    bool is_m2_src = (target->caps.max_simd_bits == 128u && vl * eb == 16u);
                    if (is_m2_src) {
                        m2_op_mask = 0x2u; /* ops[1] is wide LMUL=m2 source */
                        if (vd == ((vs + 1u) & 31u)) nd->def_mask |= v0_bit | v30_bit;
                    }
                    break;
                }
                case PIR_VCVT_SITOFP_W2S: case PIR_VCVT_UITOFP_W2S:
                case PIR_VCVT_SITOFP_D2D: case PIR_VCVT_UITOFP_D2D:
                case PIR_VCVT_FPTOSI_S2W: case PIR_VCVT_FPTOUI_S2W:
                case PIR_VCVT_FPTOSI_D2D: case PIR_VCVT_FPTOUI_D2D:
                case PIR_VCVT_FPTRUNC_D2S:
                    break;
                case PIR_VCVT_FPEXT_S2D:
                    if (vd == vs) nd->def_mask |= v0_bit | v30_bit;
                    break;
            }
            if (vl > 31u) nd->def_mask |= scratch;
            break;
        }
        case MI_VEC_SELECT: {
            if (arch != PIR_ARCH_RV64 || ins->op_count < 3u || ins->ops[0].kind != MOP_PREG) {
                return false;
            }
            bool is_m2 = sched_rv64_is_lmul2(target, ins->arr, ins->width);
            if (ins->aux_id >= 1u && ins->aux_id <= 4u) {
                nd->lat = 2u;
                if (is_m2) {
                    m2_op_mask = 0x3u;
                    if (ins->ops[2].kind == MOP_PREG && rv32_is_fp_preg(ins->ops[2].u.preg)) {
                        m2_op_mask |= 0x4u;
                    }
                }
            } else if (ins->aux_id == 5u) {
                if (ins->op_count < 6u) return false;
                nd->lat = 3u;
                nd->def_mask |= v0_bit;
                nd->use_mask |= v0_bit;
                if (is_m2) m2_op_mask = 0x37u; /* ops[0,1,2,4,5] */
            } else {
                if (ins->op_count < 4u) return false;
                nd->lat = 3u;
                nd->def_mask |= vscratch;
                if (is_m2) m2_op_mask = 0xFu;
                if (!is_m2 && ins->width > 31u) nd->def_mask |= scratch;
            }
            if (sched_vec_arr_lanes(ins->arr) > 31u) nd->def_mask |= scratch;
            break;
        }
        case MI_VEC_CMP:
            if (arch != PIR_ARCH_RV64 || ins->op_count < 4u) return false;
            nd->lat = 3u;
            nd->def_mask |= v0_bit;
            nd->use_mask |= v0_bit;
            if (sched_vec_arr_lanes(ins->arr) > 31u) nd->def_mask |= scratch;
            break;
        case MI_VEC_EXTRACT: {
            if (arch != PIR_ARCH_RV64 || ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            if (sched_rv64_is_lmul2(target, ins->arr, ins->width)) return false;
            uint32_t lane = (uint32_t)ins->ops[2].u.imm;
            if (ins->aux_id >= 2u && ins->aux_id <= 5u) {
                nd->lat = 6u;
                nd->def_mask |= v0_bit | v30_bit;
            } else if (lane > 0u) {
                nd->lat = 4u;
                nd->def_mask |= v0_bit;
                if (lane > 31u) nd->def_mask |= scratch;
            } else {
                nd->lat = 3u;
            }
            if (sched_vec_arr_lanes(ins->arr) > 31u) nd->def_mask |= scratch;
            break;
        }
        case MI_VEC_INSERT:
            if (arch != PIR_ARCH_RV64 || ins->op_count < 4u) return false;
            nd->lat = 3u;
            nd->def_mask |= v0_bit | scratch;
            nd->use_mask |= v0_bit;
            break;
        case MI_VEC_SHUFFLE: {
            if (arch != PIR_ARCH_RV64 || ins->aux_width == 0u ||
                ins->op_count < 3u || ins->ops[0].kind != MOP_PREG ||
                ins->ops[1].kind != MOP_PREG) {
                return false;
            }
            if (ins->aux_id == 2u) {
                nd->lat = 3u;
                m2_op_mask = 0x1u; /* LMUL=m2 pair merge dst */
                nd->def_mask |= v0_bit | v30_bit;
            } else if (ins->aux_id == 3u) {
                nd->lat = 2u;
                m2_op_mask = 0x2u; /* LMUL=m2 pair src */
                if (ins->aux_width != 1u) nd->def_mask |= v30_bit;
            } else if (ins->aux_id == 1u) {
                if (sched_rv64_is_lmul2(target, ins->arr, ins->width)) return false;
                nd->lat = 2u;
                force_use_op0 = 1u; /* vslideup preserves lower lanes of vd */
                nd->def_mask |= v0_bit | v30_bit;
                if (ins->aux_width > 31u || sched_vec_arr_lanes(ins->arr) > 31u) {
                    nd->def_mask |= scratch;
                }
            } else if (ins->aux_id == 0u) {
                if (sched_rv64_is_lmul2(target, ins->arr, ins->width)) return false;
                nd->lat = 2u;
                if (ins->aux_width > 31u || sched_vec_arr_lanes(ins->arr) > 31u) {
                    nd->def_mask |= scratch;
                }
            } else {
                return false;
            }
            break;
        }
        case MI_VEC_FROM_GP:
            if (arch != PIR_ARCH_RV64 || ins->op_count < 2u) return false;
            nd->lat = 2u;
            break;
        case MI_VEC_TO_GP:
            if (arch != PIR_ARCH_RV64 || ins->op_count < 2u) return false;
            nd->lat = 3u;
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm != 0) {
                nd->def_mask |= v0_bit;
            }
            break;

        default:
            return false;
    }

    if (!sched_collect_preg_masks(ins, nd, 64u, RV32_ZERO,
                                  UINT64_C(1) << RV32_SP,
                                  (m2_op_mask != 0u) ? sched_rv64_reg_bit_cb : NULL,
                                  m2_op_mask)) {
        return false;
    }
    if (force_use_op0 != 0u && ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG) {
        nd->use_mask |= sched_rv64_vreg_bit(ins->ops[0].u.preg, (m2_op_mask & 1u) != 0u);
    }
    return true;
}

/* =========================================================================
 * 3. MIPS32 (O32) & MIPS64 (N64) Analyzer
 * ========================================================================= */

static uint64_t sched_mips_reg_bit_cb(MPReg r, uint8_t k, const MInst *ins, uint32_t flags) {
    bool is_64 = (flags != 0u);
    uint8_t w = ins->width;
    if (ins->op == MI_RV32_FCVT_S_D) {
        w = (k == 0u) ? 4u : 8u;
    } else if (ins->op == MI_RV32_FCVT_D_S) {
        w = (k == 0u) ? 8u : 4u;
    } else if ((ins->op == MI_RV32_FMV_W_X || ins->op == MI_RV32_FMV_X_W) && !is_64) {
        w = 4u;
    }
    if (mips_is_fp_preg(r)) {
        uint32_t f = mips_reg_num(r) & 31u;
        uint64_t m = UINT64_C(1) << (32u + f);
        if (!is_64 && w == 8u && f + 1u < 32u) {
            m |= UINT64_C(1) << (32u + f + 1u);
        }
        return m;
    }
    uint32_t g = mips_reg_num(r) & 31u;
    return (g == 0u) ? 0u : (UINT64_C(1) << g);
}

static bool sched_analyze_mips(const MInst *ins, const PirTargetSpec *target, SchedNode *nd) {
    bool is_64 = (target->arch == PIR_ARCH_MIPS64);
    uint64_t at_mask = UINT64_C(1) << 1u; /* $1 ($at) */
    memset(nd, 0, sizeof(*nd));
    if (ins->is_call || ins->is_volatile) return false;

    switch ((unsigned)ins->op) {
        case MI_RV32_LD: case MI_RV32_FLD: case MI_RV32_ST: case MI_RV32_FST: {
            if (ins->aux_width > 0u && ins->aux_width < ins->width) return false; /* unaligned */
            bool is_st = (ins->op == MI_RV32_ST || ins->op == MI_RV32_FST);
            bool is_fp = (ins->op == MI_RV32_FLD || ins->op == MI_RV32_FST);
            uint8_t lat = is_st ? 1u : ((is_fp || is_64) ? 3u : 2u);
            uint8_t def_w = is_64 ? 8u : 4u;
            uint8_t mem_w = ins->width ? ins->width : def_w;
            int64_t max_off = (!is_64 && is_fp && mem_w == 8u) ? 32763 : 32767;
            if (!sched_analyze_mem_imm(ins, nd, is_st, lat, def_w, -32768, max_off, at_mask)) {
                return false;
            }
            break;
        }
        case MI_RV32_MUL:
            if (is_64 && ins->width == 8u) return false; /* dmult+mflo touches HI/LO */
            nd->lat = 3u;
            break;
        case MI_RV32_FDIV: case MI_RV32_FSQRT:
            nd->lat = 12u;
            break;
        case MI_RV32_FADD: case MI_RV32_FSUB: case MI_RV32_FMUL:
        case MI_RV32_FCVT_S_D: case MI_RV32_FCVT_D_S:
            nd->lat = 4u;
            break;
        case MI_RV32_FEQ: case MI_RV32_FLT: case MI_RV32_FLE:
            nd->lat = 4u;
            nd->def_mask |= at_mask;
            nd->reads_flags  = true;
            nd->writes_flags = true;
            break;
        case MI_RV32_FMV_RR: case MI_RV32_FMV_W_X: case MI_RV32_FMV_X_W:
        case MI_RV32_FNEG: case MI_RV32_FABS:
            nd->lat = 1u;
            break;
        case MI_RV32_LI: case MI_RV32_MV: case MI_T2_EXT:
        case MI_RV32_ADD: case MI_RV32_SUB:
        case MI_RV32_AND: case MI_RV32_OR: case MI_RV32_XOR:
        case MI_RV32_SLL: case MI_RV32_SLLI:
        case MI_RV32_SRL: case MI_RV32_SRLI:
        case MI_RV32_SRA: case MI_RV32_SRAI:
        case MI_RV32_SLT: case MI_RV32_SLTU:
        case MI_RV32_SEQZ: case MI_RV32_SNEZ:
            nd->lat = 1u;
            break;
        case MI_RV32_ADDI: case MI_RV32_SLTI: case MI_RV32_SLTIU:
            nd->lat = 1u;
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                (ins->ops[2].u.imm < -32768 || ins->ops[2].u.imm > 32767)) {
                nd->def_mask |= at_mask;
            }
            break;
        case MI_RV32_ANDI: case MI_RV32_ORI: case MI_RV32_XORI:
            nd->lat = 1u;
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                (ins->ops[2].u.imm < 0 || ins->ops[2].u.imm > 65535)) {
                nd->def_mask |= at_mask;
            }
            break;
        default:
            /* DIV/REM/MULH/MUL_WIDE (HI/LO), FCVT_* (FP scratch), branches, calls, atomics */
            return false;
    }

    return sched_collect_preg_masks(ins, nd, 64u, MIPS_ZERO,
                                    (UINT64_C(1) << MIPS_SP) | (UINT64_C(1) << MIPS_AT),
                                    sched_mips_reg_bit_cb, is_64 ? 1u : 0u);
}

/* =========================================================================
 * 4. PowerPC 32-bit & 64-bit ELFv2 Analyzer
 * ========================================================================= */

static bool sched_analyze_ppc(const MInst *ins, const PirTargetSpec *target, SchedNode *nd) {
    bool is_64 = (target->arch == PIR_ARCH_PPC64);
    uint64_t r12_mask = UINT64_C(1) << 12u;
    memset(nd, 0, sizeof(*nd));
    if (ins->is_call || ins->is_volatile) return false;

    switch ((unsigned)ins->op) {
        case MI_PPC_LD: case MI_PPC_FLD: case MI_PPC_ST: case MI_PPC_FST: {
            if (ins->aux_id != 0u || ins->op_count < 3u || ins->ops[1].kind != MOP_PREG) {
                return false; /* aux_id==2 is update-form lwzu/stwu */
            }
            bool is_st = (ins->op == MI_PPC_ST || ins->op == MI_PPC_FST);
            uint8_t lat = is_st ? 1u : ((ins->op == MI_PPC_FLD) ? 4u : 3u);
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t disp = ins->ops[2].u.imm;
                if (disp < -32768 || disp > 32767) return false;
                if (!sched_analyze_mem_imm(ins, nd, is_st, lat, is_64 ? 8u : 4u,
                                           -32768, 32767, 0u)) {
                    return false;
                }
            } else if (ins->ops[2].kind == MOP_PREG) {
                if (is_st) nd->is_store = true;
                else       nd->is_load  = true;
                nd->lat = lat;
            } else {
                return false;
            }
            break;
        }
        case MI_PPC_MULLW: case MI_PPC_MULLI: case MI_PPC_MULHW: case MI_PPC_MULHWU:
            nd->lat = 4u;
            break;
        case MI_PPC_DIVW: case MI_PPC_DIVWU:
        case MI_PPC_FDIV: case MI_PPC_FSQRT:
            nd->lat = 14u;
            break;
        case MI_PPC_FADD: case MI_PPC_FSUB: case MI_PPC_FMUL: case MI_PPC_FRSP:
            nd->lat = 4u;
            break;
        case MI_PPC_FMR: case MI_PPC_FNEG: case MI_PPC_FABS:
            nd->lat = 1u;
            break;
        case MI_PPC_LOAD_IMM_FP:
            nd->lat = 4u;
            nd->def_mask |= r12_mask;
            break;
        case MI_PPC_ANDI:
            /* PowerPC `andi.` ALWAYS updates CR0! */
            nd->lat = 1u;
            nd->writes_flags = true;
            break;
        case MI_PPC_CMPW: case MI_PPC_CMPWI: case MI_PPC_CMPLW: case MI_PPC_CMPLWI:
            nd->lat = 1u;
            nd->writes_flags = true;
            break;
        case MI_PPC_FCMPU:
            nd->lat = 4u;
            nd->writes_flags = true;
            break;
        case MI_PPC_CROR:
            nd->lat = 1u;
            nd->reads_flags  = true;
            nd->writes_flags = true;
            break;
        case MI_PPC_SETCC: case MI_PPC_ISEL:
            nd->lat = 1u;
            nd->reads_flags = true;
            break;
        case MI_PPC_SYM_ADDR:
            if (ins->op_count < 2u || ins->ops[1].kind != MOP_SYM ||
                ins->ops[1].u.sym.is_tls || ins->ops[1].u.sym.use_got) {
                return false;
            }
            nd->lat = 1u;
            break;
        case MI_PPC_LI: case MI_PPC_MR:
        case MI_PPC_ADD: case MI_PPC_ADDI: case MI_PPC_SUB: case MI_PPC_NEG:
        case MI_PPC_AND: case MI_PPC_OR: case MI_PPC_ORI:
        case MI_PPC_XOR: case MI_PPC_XORI: case MI_PPC_NOR:
        case MI_PPC_SLW: case MI_PPC_SLWI:
        case MI_PPC_SRW: case MI_PPC_SRWI:
        case MI_PPC_SRAW: case MI_PPC_SRAWI:
        case MI_PPC_EXTSB: case MI_PPC_EXTSH:
            nd->lat = 1u;
            break;
        default:
            /* STWU, MOV_SP, MFLR, MTLR, TLS_ADDR, FCTIWZ, SYNC, ATOMIC_*, branches, calls, VEC_* */
            return false;
    }

    return sched_collect_preg_masks(ins, nd, 64u, MREG_NONE,
                                    (UINT64_C(1) << PPC_SP) | (UINT64_C(1) << PPC_R0) |
                                    (UINT64_C(1) << PPC_R2),
                                    NULL, 0u);
}

/* =========================================================================
 * 5. SPARCv8 (32-bit) & SPARCv9 (64-bit) Analyzer
 * ========================================================================= */

static uint64_t sched_sparc_reg_bit_cb(MPReg r, uint8_t k, const MInst *ins, uint32_t flags) {
    (void)flags;
    if (r == SPARC_G0 || r >= 64u) return 0u;
    uint8_t w = ins->width;
    if (ins->op == MI_T2_FCVT_F2F && k == 1u) {
        w = (ins->width == 8u) ? 4u : 8u;
    }
    uint64_t m = UINT64_C(1) << r;
    if (r >= 32u && w == 8u && r + 1u < 64u) {
        m |= UINT64_C(1) << (r + 1u);
    }
    return m;
}

static bool sched_analyze_sparc(const MInst *ins, const PirTargetSpec *target, SchedNode *nd) {
    bool is_64 = (target->arch == PIR_ARCH_SPARC64);
    uint64_t gtmp = UINT64_C(0xF) << 1u; /* %g1..%g4 asm temps */
    memset(nd, 0, sizeof(*nd));
    if (ins->is_call || ins->is_volatile) return false;

    switch ((unsigned)ins->op) {
        case MI_T2_LD: case MI_T2_VLD: case MI_T2_ST: case MI_T2_VST: {
            if (ins->aux_width > 0u && ins->aux_width < ins->width) return false; /* unaligned */
            bool is_st = (ins->op == MI_T2_ST || ins->op == MI_T2_VST);
            bool is_fp = (ins->op == MI_T2_VLD || ins->op == MI_T2_VST);
            uint8_t lat = is_st ? 1u : ((is_fp || is_64) ? 3u : 2u);
            uint8_t def_w = is_64 ? 8u : 4u;
            uint8_t mem_w = ins->width ? ins->width : def_w;
            int64_t max_off = (!is_64 && is_fp && mem_w == 8u) ? 4091 : 4095;
            if (!sched_analyze_mem_imm(ins, nd, is_st, lat, def_w, -4096, max_off, gtmp)) {
                return false;
            }
            break;
        }
        case MI_T2_MUL:
            nd->lat = 3u;
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                (ins->ops[2].u.imm < -4096 || ins->ops[2].u.imm > 4095)) {
                nd->def_mask |= gtmp;
            }
            break;
        case MI_T2_DIV:
            if (!is_64) return false; /* SPARCv8 sdiv/udiv writes %y */
            nd->lat = 12u;
            break;
        case MI_T2_FDIV: case MI_T2_FSQRT:
            nd->lat = 12u;
            break;
        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FCVT_F2F:
            nd->lat = 4u;
            break;
        case MI_T2_VMOV_F: case MI_T2_FNEG: case MI_T2_FABS:
            nd->lat = 1u;
            break;
        case MI_T2_LI:
            nd->lat = 1u;
            if (is_64 && ins->op_count >= 2u && ins->ops[1].kind == MOP_IMM &&
                (ins->ops[1].u.imm < -4096 || ins->ops[1].u.imm > 4095)) {
                nd->def_mask |= gtmp;
            }
            break;
        case MI_T2_MOV: case MI_T2_ADD: case MI_T2_NEG:
        case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
        case MI_T2_EXT:
            nd->lat = 1u;
            break;
        case MI_T2_SUB: case MI_T2_ADDI: case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI:
            nd->lat = 1u;
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                (ins->ops[2].u.imm < -4096 || ins->ops[2].u.imm > 4095)) {
                nd->def_mask |= gtmp;
            }
            break;
        default:
            /* CMP/SELECT (icc/xcc/fcc), MUL_WIDE (%y), VMOV_G2S/FCVT_I2F (stack tmp), branches, calls */
            return false;
    }

    return sched_collect_preg_masks(ins, nd, 64u, SPARC_G0,
                                    (UINT64_C(1) << SPARC_SP) | (UINT64_C(1) << SPARC_FP_REG) |
                                    (UINT64_C(1) << SPARC_O7) | (UINT64_C(1) << SPARC_I7),
                                    sched_sparc_reg_bit_cb, 0u);
}

/* =========================================================================
 * 6. IBM s390x (SystemZ z13) Analyzer
 * ========================================================================= */

static bool sched_analyze_s390x(const MInst *ins, const PirTargetSpec *target, SchedNode *nd) {
    (void)target;
    uint64_t r0_mask = UINT64_C(1) << 0u;
    uint64_t r1_mask = UINT64_C(1) << 1u;
    memset(nd, 0, sizeof(*nd));
    if (ins->is_call || ins->is_volatile) return false;

    switch ((unsigned)ins->op) {
        case MI_T2_LD: case MI_T2_VLD: case MI_T2_ST: case MI_T2_VST: {
            bool is_st = (ins->op == MI_T2_ST || ins->op == MI_T2_VST);
            if (!sched_analyze_mem_imm(ins, nd, is_st, is_st ? 1u : 3u, 8u,
                                       -524288, 524287, r1_mask)) {
                return false;
            }
            break;
        }
        case MI_T2_LD_IDX:
            if (ins->op_count < 4u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_PREG) {
                return false;
            }
            nd->is_load = true;
            nd->lat = 3u;
            break;
        case MI_T2_MUL:
            if (ins->aux_id != 0u) return false; /* wide mlgr clobbers %r0:%r1 */
            nd->lat = 4u;
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                (ins->ops[2].u.imm < -2147483648LL || ins->ops[2].u.imm > 2147483647LL)) {
                nd->def_mask |= r0_mask;
            }
            break;
        case MI_T2_FDIV: case MI_T2_FSQRT:
            nd->lat = 14u;
            break;
        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL:
        case MI_T2_FCVT_F2F: case MI_T2_FCVT_I2F:
            nd->lat = 4u;
            nd->writes_flags = true;
            break;
        case MI_T2_VMOV_F: case MI_T2_VMOV_S2G:
            nd->lat = 1u;
            break;
        case MI_T2_FNEG: case MI_T2_FABS:
            nd->lat = 1u;
            nd->writes_flags = true;
            break;
        case MI_T2_VMOV_G2S:
            nd->lat = 1u;
            if (ins->width == 4u) nd->def_mask |= r0_mask;
            break;
        case MI_T2_LOAD_IMM_FP:
            nd->lat = 3u;
            nd->def_mask |= r0_mask;
            break;
        case MI_T2_SYM_ADDR:
            if (ins->op_count < 2u || ins->ops[1].kind != MOP_SYM || ins->ops[1].u.sym.is_tls) {
                return false;
            }
            nd->lat = 3u;
            break;
        case MI_T2_LI: case MI_T2_MOV: case MI_T2_EXT:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_SHLI: case MI_T2_LSRI:
            nd->lat = 1u;
            break;
        case MI_T2_ADD: case MI_T2_SUB:
        case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR: case MI_T2_NEG:
        case MI_T2_ASR: case MI_T2_ASRI:
            nd->lat = 1u;
            nd->writes_flags = true;
            break;
        case MI_T2_ADDI: case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI:
            nd->lat = 1u;
            nd->writes_flags = true;
            nd->def_mask |= r0_mask;
            break;
        case MI_T2_CMP_SET: case MI_T2_FCMP_SET:
            nd->lat = 2u;
            nd->reads_flags  = true;
            nd->writes_flags = true;
            break;
        default:
            /* DIV (%r0:%r1), CMPI_SET/SELECT, FCVT_F2I, PUSH/POP/ADJ_SP, branches, calls, VEC_* */
            return false;
    }

    return sched_collect_preg_masks(ins, nd, 64u, MREG_NONE,
                                    (UINT64_C(1) << S390_SP) | (UINT64_C(1) << S390_R0) |
                                    (UINT64_C(1) << S390_R1),
                                    NULL, 0u);
}

/* =========================================================================
 * 7. Xtensa (32-bit LE, Call0 ABI) Analyzer
 * ========================================================================= */

static bool sched_analyze_xtensa(const MInst *ins, const PirTargetSpec *target, SchedNode *nd) {
    (void)target;
    uint64_t a8_mask = UINT64_C(1) << XT_ASM_TMP; /* a8 asm tmp */
    memset(nd, 0, sizeof(*nd));
    if (ins->is_call || ins->is_volatile) return false;

    switch ((unsigned)ins->op) {
        case MI_RV32_LD: case MI_RV32_ST: {
            bool is_st = (ins->op == MI_RV32_ST);
            if (!sched_analyze_mem_imm(ins, nd, is_st, is_st ? 1u : 2u, 4u, 0, 0, 0u)) {
                return false;
            }
            bool fits = (nd->mem_off >= 0) &&
                        ((nd->mem_w == 4u && nd->mem_off <= 1020 && (nd->mem_off & 3) == 0) ||
                         (nd->mem_w == 2u && nd->mem_off <= 510  && (nd->mem_off & 1) == 0) ||
                         (nd->mem_w == 1u && nd->mem_off <= 255));
            if (!fits) nd->def_mask |= a8_mask;
            break;
        }
        case MI_RV32_MUL:
            nd->lat = 2u;
            break;
        case MI_RV32_DIV: case MI_RV32_DIVU: case MI_RV32_REM: case MI_RV32_REMU:
            nd->lat = 12u;
            break;
        case MI_RV32_LI:
            nd->lat = (ins->op_count >= 2u && ins->ops[1].kind == MOP_IMM &&
                       ins->ops[1].u.imm >= -2048 && ins->ops[1].u.imm <= 2047) ? 1u : 2u;
            break;
        case MI_RV32_SYM_ADDR:
            if (ins->op_count < 2u || ins->ops[1].kind != MOP_SYM || ins->ops[1].u.sym.is_tls) {
                return false;
            }
            nd->lat = 2u;
            break;
        case MI_RV32_MV: case MI_RV32_ADD: case MI_RV32_SUB:
        case MI_RV32_AND: case MI_RV32_OR: case MI_RV32_XOR:
        case MI_RV32_SLLI: case MI_RV32_SRAI:
            nd->lat = 1u;
            break;
        case MI_RV32_SLL: case MI_RV32_SRL: case MI_RV32_SRA:
            nd->lat = 1u;
            nd->reads_flags  = true;
            nd->writes_flags = true; /* SAR shift-amount register */
            break;
        case MI_RV32_SRLI:
            nd->lat = 1u;
            if (ins->aux_id == 1u) nd->def_mask |= a8_mask;
            break;
        case MI_RV32_ADDI:
            nd->lat = 1u;
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                (ins->ops[2].u.imm < -128 || ins->ops[2].u.imm > 127)) {
                nd->def_mask |= a8_mask;
            }
            break;
        case MI_RV32_ANDI: case MI_RV32_ORI: case MI_RV32_XORI:
            nd->lat = 1u;
            nd->def_mask |= a8_mask;
            break;
        case MI_RV32_SLT: case MI_RV32_SLTU: case MI_RV32_SEQZ: case MI_RV32_SNEZ:
            nd->lat = 2u;
            nd->def_mask |= a8_mask;
            break;
        default:
            return false;
    }

    /* NOTE: a0 is XT_RA (return address), NOT a zero register! */
    return sched_collect_preg_masks(ins, nd, 16u, MREG_NONE,
                                    (UINT64_C(1) << XT_SP) | (UINT64_C(1) << XT_ASM_TMP),
                                    NULL, 0u);
}

/* =========================================================================
 * 7b. AArch64 (ARM64) Analyzer
 * ========================================================================= */

static bool sched_a64_op_is_xzr(const MInst *ins, uint8_t k) {
    switch ((unsigned)ins->op) {
        case MI_A64_LDR: case MI_A64_STR:
        case MI_A64_LDR_REG: case MI_A64_STR_REG:
            return k == 0u;
        case MI_A64_LDP: case MI_A64_STP:
            return k == 0u || k == 1u;
        case MI_A64_ADCS: case MI_A64_SBCS:
        case MI_A64_ADC:  case MI_A64_SBC:
        case MI_A64_EXTR:
        case MI_A64_CSEL: case MI_A64_CSINC:
            return k <= 2u;
        case MI_A64_CCMP:
            return k <= 1u;
        case MI_A64_MADD: case MI_A64_MSUB:
            return k == 3u;
        case MI_A64_AND_RI: case MI_A64_ORR_RI: case MI_A64_EOR_RI:
            return k == 1u;
        case MI_A64_SUB_RR: case MI_A64_SUBS_RR:
            return ins->aux_id == 1u && k == 1u; /* neg/negs pseudo */
        case MI_A64_ORR_RR:
            return ins->aux_id == 2u && k == 1u; /* mvn pseudo */
        default:
            return false;
    }
}

static bool sched_a64_op_is_sp(const MInst *ins, uint8_t k) {
    switch ((unsigned)ins->op) {
        case MI_A64_LDR: case MI_A64_STR:
        case MI_A64_LDR_REG: case MI_A64_STR_REG:
            return k == 1u;
        case MI_A64_LDP: case MI_A64_STP:
            return k == 2u;
        case MI_A64_ADD_RI: case MI_A64_SUB_RI:
            return k == 0u || k == 1u;
        case MI_A64_ADDS_RI: case MI_A64_SUBS_RI:
            return k == 0u || k == 1u;
        case MI_A64_ADD_RR: case MI_A64_SUB_RR:
            return k == 0u || k == 1u;
        case MI_A64_AND_RI: case MI_A64_ORR_RI: case MI_A64_EOR_RI:
            return k == 0u;
        case MI_A64_CMP_RI:
            return ins->aux_id == 0u && k == 0u;
        default:
            return false;
    }
}

static bool sched_analyze_a64(const MInst *ins, const PirTargetSpec *target, SchedNode *nd) {
    (void)target;
    memset(nd, 0, sizeof(*nd));
    if (ins->is_call || ins->is_volatile) return false;

    bool force_use_op0 = false;
    MPReg wb_base = MREG_NONE;

    switch ((unsigned)ins->op) {
        case MI_A64_LDR: case MI_A64_STR: {
            if (ins->op_count < 3u || ins->ops[0].kind != MOP_PREG ||
                ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            bool is_st = (ins->op == MI_A64_STR);
            MPReg base = ins->ops[1].u.preg;
            if (is_st) nd->is_store = true;
            else       nd->is_load  = true;
            nd->lat = is_st ? 1u : 4u;
            if (ins->addr_mode != MADDR_OFFSET) {
                if (base == A64_SP) return false; /* SP writeback = barrier */
                wb_base = base;
            } else {
                nd->has_mem_addr = true;
                nd->mem_base     = base;
                nd->mem_off      = ins->ops[2].u.imm;
                nd->mem_w        = ins->width ? ins->width : 8u;
            }
            break;
        }
        case MI_A64_LDR_REG: case MI_A64_STR_REG: {
            if (ins->op_count < 3u || ins->ops[0].kind != MOP_PREG ||
                ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_PREG) {
                return false;
            }
            bool is_st = (ins->op == MI_A64_STR_REG);
            if (is_st) nd->is_store = true;
            else       nd->is_load  = true;
            nd->lat = is_st ? 1u : 4u;
            break;
        }
        case MI_A64_LDP: case MI_A64_STP: {
            if (ins->op_count < 4u || ins->ops[0].kind != MOP_PREG ||
                ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_PREG ||
                ins->ops[3].kind != MOP_IMM) {
                return false;
            }
            bool is_st = (ins->op == MI_A64_STP);
            MPReg base = ins->ops[2].u.preg;
            if (is_st) nd->is_store = true;
            else       nd->is_load  = true;
            nd->lat = is_st ? 1u : 4u;
            if (ins->addr_mode != MADDR_OFFSET) {
                if (base == A64_SP) return false; /* SP writeback = barrier */
                wb_base = base;
            } else {
                uint8_t ew = ins->width ? ins->width : 8u;
                nd->has_mem_addr = true;
                nd->mem_base     = base;
                nd->mem_off      = ins->ops[3].u.imm;
                nd->mem_w        = (uint8_t)(ew * 2u);
            }
            break;
        }
        case MI_A64_SYM_ADDR: {
            if (ins->op_count < 2u || ins->ops[0].kind != MOP_PREG ||
                ins->ops[1].kind != MOP_SYM || ins->ops[1].u.sym.is_tls) {
                return false;
            }
            if (ins->ops[1].u.sym.name &&
                strncmp(ins->ops[1].u.sym.name, "__pir_lsda_", 11) == 0) {
                return false;
            }
            if (ins->ops[1].u.sym.use_got) {
                nd->is_load = true;
                nd->lat     = 4u;
            } else {
                nd->lat     = 2u;
            }
            break;
        }
        case MI_A64_MOVK:
            nd->lat = 1u;
            force_use_op0 = true;
            break;
        case MI_A64_MOVZ: case MI_A64_MOVN: case MI_A64_MOV_RR:
        case MI_A64_ADD_RR: case MI_A64_ADD_RI:
        case MI_A64_SUB_RR: case MI_A64_SUB_RI:
        case MI_A64_AND_RR: case MI_A64_ORR_RR: case MI_A64_EOR_RR:
        case MI_A64_AND_RI: case MI_A64_ORR_RI: case MI_A64_EOR_RI:
        case MI_A64_LSL_RR: case MI_A64_LSR_RR: case MI_A64_ASR_RR: case MI_A64_ROR_RR:
        case MI_A64_LSL_RI: case MI_A64_LSR_RI: case MI_A64_ASR_RI: case MI_A64_ROR_RI:
        case MI_A64_EXTR:
        case MI_A64_CLZ: case MI_A64_RBIT: case MI_A64_REV: case MI_A64_REV16:
        case MI_A64_SXTB: case MI_A64_SXTH: case MI_A64_SXTW:
        case MI_A64_UXTB: case MI_A64_UXTH: case MI_A64_UBFX:
            nd->lat = 1u;
            break;
        case MI_A64_ADDS_RR: case MI_A64_ADDS_RI:
        case MI_A64_SUBS_RR: case MI_A64_SUBS_RI:
        case MI_A64_CMP_RR:  case MI_A64_CMP_RI:
        case MI_A64_CMP_SXTW: case MI_A64_CMP_ASR63:
            nd->lat = 1u;
            nd->writes_flags = true;
            break;
        case MI_A64_ADCS: case MI_A64_SBCS: case MI_A64_CCMP:
            nd->lat = 1u;
            nd->reads_flags  = true;
            nd->writes_flags = true;
            break;
        case MI_A64_ADC: case MI_A64_SBC:
        case MI_A64_CSET: case MI_A64_CSEL: case MI_A64_CSINC: case MI_A64_CNEG:
            nd->lat = 1u;
            nd->reads_flags = true;
            break;
        case MI_A64_MUL: case MI_A64_MADD: case MI_A64_MSUB:
        case MI_A64_SMULL: case MI_A64_UMULL: case MI_A64_SMULH: case MI_A64_UMULH:
            nd->lat = 3u;
            break;
        case MI_A64_SDIV: case MI_A64_UDIV:
            nd->lat = 10u;
            break;
        case MI_A64_FMOV_RR: case MI_A64_FMOV_IMM:
        case MI_A64_FNEG: case MI_A64_FABS:
            nd->lat = 2u;
            break;
        case MI_A64_FMOV_G2F: case MI_A64_FMOV_F2G:
            nd->lat = 3u;
            break;
        case MI_A64_FADD: case MI_A64_FSUB: case MI_A64_FMUL:
        case MI_A64_FMINNM: case MI_A64_FMAXNM:
        case MI_A64_FRINTM: case MI_A64_FRINTP: case MI_A64_FRINTZ: case MI_A64_FRINTA:
        case MI_A64_FCVT: case MI_A64_SCVTF: case MI_A64_UCVTF:
        case MI_A64_FCVTZS: case MI_A64_FCVTZU:
            nd->lat = 3u;
            break;
        case MI_A64_FMADD:
            nd->lat = 4u;
            break;
        case MI_A64_FDIV: case MI_A64_FSQRT:
            nd->lat = 10u;
            break;
        case MI_A64_FCMP:
            nd->lat = 3u;
            nd->writes_flags = true;
            break;
        case MI_A64_FCSEL:
            nd->lat = 2u;
            nd->reads_flags = true;
            break;
        case MI_A64_VADD: case MI_A64_VSUB:
        case MI_A64_VAND: case MI_A64_VORR: case MI_A64_VEOR: case MI_A64_VMVN:
        case MI_A64_VCMEQ: case MI_A64_VCMGT: case MI_A64_VCMGE:
        case MI_A64_VCMHI: case MI_A64_VCMHS:
        case MI_A64_VDUP_GP: case MI_A64_VDUP_LANE: case MI_A64_VFMOV_LANE:
        case MI_A64_VSHL_S: case MI_A64_VSHL_U:
        case MI_A64_VSHL_IMM: case MI_A64_VSHR_U_IMM: case MI_A64_VSHR_S_IMM:
        case MI_A64_VNEG: case MI_A64_VABS: case MI_A64_VUQSUB:
        case MI_A64_VSMIN: case MI_A64_VSMAX: case MI_A64_VUMIN: case MI_A64_VUMAX:
        case MI_A64_VREV64: case MI_A64_VEXT: case MI_A64_VCNT:
        case MI_VEC_SHUFFLE:
            nd->lat = 2u;
            break;
        case MI_A64_VBIT: case MI_A64_VINS_GP: case MI_A64_VINS_LANE:
            nd->lat = 2u;
            force_use_op0 = true;
            break;
        case MI_A64_VMUL:
        case MI_A64_VFADD: case MI_A64_VFSUB: case MI_A64_VFMUL:
        case MI_A64_VFNEG: case MI_A64_VFABS:
        case MI_A64_VFCMEQ: case MI_A64_VFCMGT: case MI_A64_VFCMGE:
        case MI_A64_VUMOV: case MI_A64_VUABDL: case MI_A64_VADDV:
        case MI_A64_VSCVTF: case MI_A64_VUCVTF: case MI_A64_VFCVTZS: case MI_A64_VFCVTZU:
        case MI_A64_VSMULL: case MI_A64_VUMULL:
        case MI_VEC_CVT:
            nd->lat = 3u;
            break;
        case MI_A64_VFMLA: case MI_A64_VMLA: case MI_A64_VUABAL:
        case MI_A64_VSMLAL: case MI_A64_VUMLAL:
            nd->lat = 4u;
            force_use_op0 = true;
            break;
        case MI_A64_VFDIV:
            nd->lat = 10u;
            break;
        default:
            /* MOV_SP, TLS_ADDR, LDAR/STLR/DMB/ATOMIC_*, branches, calls, SWITCH_TBL, RET, UDF */
            return false;
    }

    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind != MOP_PREG) continue;
        MPReg r = ins->ops[k].u.preg;
        if (r >= 64u) return false;
        if (r == A64_SP) {
            if (sched_a64_op_is_xzr(ins, k)) continue;
            if (sched_a64_op_is_sp(ins, k)) {
                if (ins->ops[k].is_def) return false;
                if (ins->ops[k].is_use) nd->use_mask |= (UINT64_C(1) << A64_SP);
                continue;
            }
            return false;
        }
        uint64_t b = UINT64_C(1) << r;
        if (ins->ops[k].is_def) nd->def_mask |= b;
        if (ins->ops[k].is_use) nd->use_mask |= b;
    }

    if (wb_base != MREG_NONE) {
        if (wb_base >= 31u) return false;
        uint64_t wb_bit = UINT64_C(1) << wb_base;
        nd->def_mask |= wb_bit;
        nd->use_mask |= wb_bit;
    }
    if (force_use_op0) {
        if (ins->op_count < 1u || ins->ops[0].kind != MOP_PREG ||
            ins->ops[0].u.preg >= 64u || ins->ops[0].u.preg == A64_SP) {
            return false;
        }
        uint64_t b0 = UINT64_C(1) << ins->ops[0].u.preg;
        nd->def_mask |= b0;
        nd->use_mask |= b0;
    }
    return true;
}

/* =========================================================================
 * 8. Declarative Target Scheduler Descriptor Table
 * ========================================================================= */

#define SCHED_BIT(r)       (UINT64_C(1) << (uint32_t)(r))
#define SCHED_RANGE(a, b)  (((UINT64_C(1) << ((uint32_t)(b) - (uint32_t)(a) + 1u)) - 1u) << (uint32_t)(a))

#define T2_RENAME_CAND_MASK    SCHED_RANGE(T2_R0, T2_R3)
#define T2_CALL_ARG_MASK       SCHED_RANGE(T2_R0, T2_R3)
#define T2_RET_MASK            SCHED_RANGE(T2_R0, T2_R3)
#define T2_CALL_CLOB_MASK      (SCHED_RANGE(T2_R0, T2_R3) | SCHED_BIT(12u) | SCHED_BIT(T2_LR))
#define T2_NO_RENAME_MASK      (SCHED_BIT(10u) | SCHED_BIT(11u) | SCHED_BIT(12u) | \
                                SCHED_BIT(T2_SP) | SCHED_BIT(T2_LR) | SCHED_BIT(T2_PC))
#define T2_FP_RENAME_CAND_MASK SCHED_RANGE(32u, 47u) /* s0..s15 caller-saved */
#define T2_FP_CALL_ARG_MASK    SCHED_RANGE(32u, 47u) /* s0..s15 */
#define T2_FP_RET_MASK         SCHED_RANGE(32u, 39u) /* s0..s7 (d0..d3, incl. HFA) */
#define T2_FP_CALL_CLOB_MASK   SCHED_RANGE(32u, 47u) /* s0..s15 */
#define SCHED_FP_ALL_MASK      (UINT64_C(0xFFFFFFFF) << 32u)

#define RV_RENAME_CAND_MASK \
    (SCHED_RANGE(RV32_A0, RV32_A7) | SCHED_RANGE(RV32_T0, RV32_T2) | SCHED_RANGE(RV32_T3, RV32_T6))
#define RV_PRIME_RENAME_MASK   SCHED_RANGE(RV32_A0, RV32_A5)
#define RV_CALL_ARG_MASK       SCHED_RANGE(RV32_A0, RV32_A7)
#define RV_RET_MASK            SCHED_RANGE(RV32_A0, RV32_A3)
#define RV_CALL_CLOB_MASK \
    (SCHED_BIT(RV32_RA) | SCHED_RANGE(RV32_T0, RV32_T2) | \
     SCHED_RANGE(RV32_A0, RV32_A7) | SCHED_RANGE(RV32_T3, RV32_T6))
#define RV_NO_RENAME_MASK \
    (SCHED_BIT(RV32_ZERO) | SCHED_BIT(RV32_RA) | SCHED_BIT(RV32_SP) | \
     SCHED_BIT(RV32_GP_REG) | SCHED_BIT(RV32_TP) | SCHED_BIT(RV32_S0))
#define RV_FP_RENAME_CAND_MASK \
    (SCHED_RANGE(RV32_FP(0u), RV32_FP(7u)) | SCHED_RANGE(RV32_FP(10u), RV32_FP(17u)) | \
     SCHED_RANGE(RV32_FP(28u), RV32_FP(31u)))
#define RV_FP_PRIME_RENAME_MASK SCHED_RANGE(RV32_FP(10u), RV32_FP(15u))
#define RV_FP_CALL_ARG_MASK     SCHED_RANGE(RV32_FP(10u), RV32_FP(17u))
#define RV_FP_RET_MASK          SCHED_RANGE(RV32_FP(10u), RV32_FP(11u))
#define RV_FP_CALL_CLOB_MASK    RV_FP_RENAME_CAND_MASK

#define RV32EC_RENAME_CAND_MASK (SCHED_RANGE(RV32_A0, RV32_A5) | SCHED_RANGE(RV32_T0, RV32_T2))
#define RV32EC_CALL_ARG_MASK    SCHED_RANGE(RV32_A0, RV32_A5)
#define RV32EC_CALL_CLOB_MASK   (SCHED_BIT(RV32_RA) | SCHED_RANGE(RV32_T0, RV32_T2) | SCHED_RANGE(RV32_A0, RV32_A5))

#define MIPS_RENAME_CAND_MASK  SCHED_RANGE(MIPS_V0, MIPS_SCRATCH_GP1)
#define MIPS32_CALL_ARG_MASK   SCHED_RANGE(MIPS_A0, MIPS_A3)
#define MIPS64_CALL_ARG_MASK   SCHED_RANGE(MIPS_A0, MIPS_T3)
#define MIPS_RET_MASK          SCHED_RANGE(MIPS_V0, MIPS_A3)
#define MIPS_CALL_CLOB_MASK \
    (SCHED_BIT(MIPS_AT) | SCHED_RANGE(MIPS_V0, MIPS_SCRATCH_GP1) | \
     SCHED_BIT(MIPS_T8) | SCHED_BIT(MIPS_T9) | SCHED_BIT(MIPS_RA))
#define MIPS_NO_RENAME_MASK \
    (SCHED_BIT(MIPS_ZERO) | SCHED_BIT(MIPS_AT) | \
     SCHED_BIT(MIPS_S7) | SCHED_BIT(MIPS_T8) | SCHED_BIT(MIPS_T9) | \
     SCHED_BIT(26u) | SCHED_BIT(27u) | SCHED_BIT(MIPS_GP_REG) | \
     SCHED_BIT(MIPS_SP) | SCHED_BIT(MIPS_FP_REG) | SCHED_BIT(MIPS_RA))

#define PPC_RENAME_CAND_MASK   SCHED_RANGE(PPC_R3, PPC_R12)
#define PPC_CALL_ARG_MASK      SCHED_RANGE(PPC_R3, PPC_R10)
#define PPC_RET_MASK           SCHED_RANGE(PPC_R3, PPC_R6)
#define PPC_CALL_CLOB_MASK     (SCHED_BIT(PPC_R0) | SCHED_RANGE(PPC_R3, PPC_R12))
#define PPC_NO_RENAME_MASK \
    (SCHED_BIT(PPC_R0) | SCHED_BIT(PPC_SP) | SCHED_BIT(PPC_R2) | \
     SCHED_BIT(PPC_R13) | SCHED_BIT(PPC_R30) | SCHED_BIT(PPC_FP_REG))

#define SPARC_RENAME_CAND_MASK \
    (SCHED_RANGE(SPARC_O(0), SPARC_O(5)) | SCHED_BIT(SPARC_SCRATCH_GP0) | \
     SCHED_BIT(SPARC_SCRATCH_GP1) | SCHED_BIT(SPARC_SCRATCH_GP2))
#define SPARC_CALL_ARG_MASK    SCHED_RANGE(SPARC_O(0), SPARC_O(5))
#define SPARC_RET_MASK         (SCHED_RANGE(SPARC_I(0), SPARC_I(5)) | SCHED_RANGE(SPARC_O(0), SPARC_O(5)))
#define SPARC_CALL_CLOB_MASK   (SCHED_RANGE(SPARC_G1, SPARC_G4) | SCHED_RANGE(SPARC_O(0), SPARC_O(5)) | SCHED_BIT(SPARC_O7))
#define SPARC_NO_RENAME_MASK \
    (UINT64_C(0xFF) | SCHED_BIT(SPARC_SP) | SCHED_BIT(SPARC_O7) | \
     SCHED_BIT(SPARC_FP_REG) | SCHED_BIT(SPARC_I7))

#define S390_RENAME_CAND_MASK  SCHED_RANGE(S390_R2, S390_R5)
#define S390_CALL_ARG_MASK     SCHED_RANGE(S390_R2, S390_GP(6))
#define S390_RET_MASK          SCHED_RANGE(S390_R2, S390_R5)
#define S390_CALL_CLOB_MASK    (SCHED_RANGE(S390_R0, S390_R5) | SCHED_BIT(S390_LR))
#define S390_NO_RENAME_MASK    (SCHED_BIT(S390_R0) | SCHED_BIT(S390_R1) | SCHED_BIT(S390_LR) | SCHED_BIT(S390_SP))

#define XT_RENAME_CAND_MASK    (SCHED_RANGE(XT_A2, XT_A7) | SCHED_BIT(XT_SCRATCH_GP0) | SCHED_BIT(XT_SCRATCH_GP1))
#define XT_CALL_ARG_MASK       SCHED_RANGE(XT_A2, XT_A7)
#define XT_RET_MASK            SCHED_RANGE(XT_A2, XT_A5)
#define XT_CALL_CLOB_MASK      (SCHED_BIT(XT_RA) | SCHED_RANGE(XT_A2, XT_A7) | SCHED_RANGE(8u, 11u))
#define XT_NO_RENAME_MASK \
    (SCHED_BIT(XT_RA) | SCHED_BIT(XT_SP) | \
     SCHED_BIT(XT_ASM_TMP) | SCHED_BIT(XT_FP))

static const SchedArchDesc SCHED_ARCH_TABLE[] = {
    { PIR_ARCH_ARM64,       sched_analyze_a64,    false,
      0u, 0u, 0u, 0u, 0u, 0u, 0u,
      0u, 0u, 0u, 0u, 0u, 0u },
    { PIR_ARCH_THUMB2,      sched_analyze_t2,     true,
      T2_RENAME_CAND_MASK, T2_RENAME_CAND_MASK, T2_CALL_ARG_MASK, T2_RET_MASK, T2_CALL_CLOB_MASK,
      UINT64_C(0xFFFF), T2_NO_RENAME_MASK,
      T2_FP_RENAME_CAND_MASK, 0u, T2_FP_CALL_ARG_MASK, T2_FP_RET_MASK, T2_FP_CALL_CLOB_MASK,
      SCHED_FP_ALL_MASK },
    { PIR_ARCH_ARM32,       sched_analyze_t2,     false,
      T2_RENAME_CAND_MASK, 0u, T2_CALL_ARG_MASK, T2_RET_MASK, T2_CALL_CLOB_MASK,
      UINT64_C(0xFFFF), T2_NO_RENAME_MASK,
      0u, 0u, 0u, 0u, 0u, 0u },
    { PIR_ARCH_RV32,        sched_analyze_rv,     false,
      RV_RENAME_CAND_MASK, RV_PRIME_RENAME_MASK, RV_CALL_ARG_MASK, RV_RET_MASK, RV_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), RV_NO_RENAME_MASK,
      RV_FP_RENAME_CAND_MASK, RV_FP_PRIME_RENAME_MASK, RV_FP_CALL_ARG_MASK, RV_FP_RET_MASK,
      RV_FP_CALL_CLOB_MASK, SCHED_FP_ALL_MASK },
    { PIR_ARCH_RV32EC,      sched_analyze_rv,     false,
      RV32EC_RENAME_CAND_MASK, RV_PRIME_RENAME_MASK, RV32EC_CALL_ARG_MASK, RV_RET_MASK, RV32EC_CALL_CLOB_MASK,
      UINT64_C(0xFFFF), RV_NO_RENAME_MASK,
      0u, 0u, 0u, 0u, 0u, 0u },
    { PIR_ARCH_RV64,        sched_analyze_rv,     false,
      RV_RENAME_CAND_MASK, RV_PRIME_RENAME_MASK, RV_CALL_ARG_MASK, RV_RET_MASK, RV_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), RV_NO_RENAME_MASK,
      RV_FP_RENAME_CAND_MASK, RV_FP_PRIME_RENAME_MASK, RV_FP_CALL_ARG_MASK, RV_FP_RET_MASK,
      RV_FP_CALL_CLOB_MASK, SCHED_FP_ALL_MASK },
    { PIR_ARCH_LOONGARCH64, sched_analyze_rv,     false,
      RV_RENAME_CAND_MASK, 0u, RV_CALL_ARG_MASK, RV_RET_MASK, RV_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), RV_NO_RENAME_MASK,
      0u, 0u, 0u, 0u, 0u, 0u },
    { PIR_ARCH_MIPS32,      sched_analyze_mips,   false,
      MIPS_RENAME_CAND_MASK, 0u, MIPS32_CALL_ARG_MASK, MIPS_RET_MASK, MIPS_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), MIPS_NO_RENAME_MASK,
      0u, 0u, 0u, 0u, 0u, 0u },
    { PIR_ARCH_MIPS64,      sched_analyze_mips,   false,
      MIPS_RENAME_CAND_MASK, 0u, MIPS64_CALL_ARG_MASK, MIPS_RET_MASK, MIPS_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), MIPS_NO_RENAME_MASK,
      0u, 0u, 0u, 0u, 0u, 0u },
    { PIR_ARCH_PPC32,       sched_analyze_ppc,    false,
      PPC_RENAME_CAND_MASK, 0u, PPC_CALL_ARG_MASK, PPC_RET_MASK, PPC_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), PPC_NO_RENAME_MASK,
      0u, 0u, 0u, 0u, 0u, 0u },
    { PIR_ARCH_PPC64,       sched_analyze_ppc,    false,
      PPC_RENAME_CAND_MASK, 0u, PPC_CALL_ARG_MASK, PPC_RET_MASK, PPC_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), PPC_NO_RENAME_MASK,
      0u, 0u, 0u, 0u, 0u, 0u },
    { PIR_ARCH_SPARC32,     sched_analyze_sparc,  false,
      SPARC_RENAME_CAND_MASK, 0u, SPARC_CALL_ARG_MASK, SPARC_RET_MASK, SPARC_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), SPARC_NO_RENAME_MASK,
      0u, 0u, 0u, 0u, 0u, 0u },
    { PIR_ARCH_SPARC64,     sched_analyze_sparc,  false,
      SPARC_RENAME_CAND_MASK, 0u, SPARC_CALL_ARG_MASK, SPARC_RET_MASK, SPARC_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), SPARC_NO_RENAME_MASK,
      0u, 0u, 0u, 0u, 0u, 0u },
    { PIR_ARCH_S390X,       sched_analyze_s390x,  false,
      S390_RENAME_CAND_MASK, 0u, S390_CALL_ARG_MASK, S390_RET_MASK, S390_CALL_CLOB_MASK,
      UINT64_C(0xFFFF), S390_NO_RENAME_MASK,
      0u, 0u, 0u, 0u, 0u, 0u },
    { PIR_ARCH_XTENSA,      sched_analyze_xtensa, false,
      XT_RENAME_CAND_MASK, 0u, XT_CALL_ARG_MASK, XT_RET_MASK, XT_CALL_CLOB_MASK,
      UINT64_C(0xFFFF), XT_NO_RENAME_MASK,
      0u, 0u, 0u, 0u, 0u, 0u },
};

static const SchedArchDesc *sched_find_desc(PirArch arch) {
    for (size_t i = 0u; i < sizeof(SCHED_ARCH_TABLE) / sizeof(SCHED_ARCH_TABLE[0]); ++i) {
        if (SCHED_ARCH_TABLE[i].arch == arch) return &SCHED_ARCH_TABLE[i];
    }
    return NULL;
}

/* =========================================================================
 * 9. Generic DAG List Scheduler & Anti-Dependency Renaming
 * ========================================================================= */

static bool sched_mem_disjoint(const SchedNode *ni, const SchedNode *nj,
                               uint64_t def_between) {
    if (!ni->has_mem_addr || !nj->has_mem_addr) return false;
    if (ni->mem_base != nj->mem_base) return false;
    MPReg base = ni->mem_base;
    if (base >= 64u) return false;
    uint64_t base_bit = UINT64_C(1) << base;
    if ((def_between & base_bit) != 0u) return false;
    int64_t a0 = ni->mem_off;
    int64_t b0 = nj->mem_off;
    int64_t aw = (int64_t)ni->mem_w;
    int64_t bw = (int64_t)nj->mem_w;
    if (a0 > INT64_MAX - 16 || a0 < INT64_MIN + 16 ||
        b0 > INT64_MAX - 16 || b0 < INT64_MIN + 16 ||
        a0 > INT64_MAX - aw || b0 > INT64_MAX - bw) {
        return false;
    }
    int64_t a1 = a0 + aw;
    int64_t b1 = b0 + bw;
    return (a1 <= b0) || (b1 <= a0);
}

/* Memory-clustering affinity score when cluster_mem is enabled (Cortex-M4F):
 *   3 = adjacent 32-bit same-base, same-kind [base, #off +/- 4] pair (feeds Thumb-2
 *       LDRD/STRD fusion and 1-cycle pipelined Cortex-M4 LSU bursts)
 *   2 = any back-to-back same-kind load-after-load or store-after-store (even with
 *       different base regs: ldr/ldrb/ldrh/vldr -> ldr/ldrb/ldrh/vldr pipelines at
 *       1 cycle on Cortex-M4F and launches independent load chains early)
 *   1 = mixed back-to-back load/store (still pipelines at 1 cycle on Cortex-M4F LSU)
 *   0 = non-memory or unrelated */
static uint8_t sched_mem_cluster_score(const MInst *insts, const SchedNode *nodes,
                                       uint32_t prev_idx, uint32_t cur_idx) {
    const SchedNode *pn = &nodes[prev_idx];
    const SchedNode *cn = &nodes[cur_idx];
    if (!((pn->is_load || pn->is_store) && (cn->is_load || cn->is_store))) {
        return 0u;
    }
    if (pn->has_mem_addr && cn->has_mem_addr &&
        pn->is_load == cn->is_load && pn->is_store == cn->is_store &&
        pn->mem_w == 4u && cn->mem_w == 4u &&
        pn->mem_base == cn->mem_base &&
        insts[prev_idx].op == insts[cur_idx].op) {
        int64_t o1 = pn->mem_off;
        int64_t o2 = cn->mem_off;
        if (o1 >= -1020 && o1 <= 1024 && o2 >= -1020 && o2 <= 1024) {
            int64_t diff = o2 - o1;
            if (diff == 4 || diff == -4) {
                int64_t lo_off = (o1 < o2) ? o1 : o2;
                bool pair_ok = (lo_off >= -1020 && lo_off <= 1020 && (lo_off & 3) == 0);
                if (pair_ok && pn->is_load) {
                    if (insts[prev_idx].op_count < 1u || insts[cur_idx].op_count < 1u ||
                        insts[prev_idx].ops[0].kind != MOP_PREG ||
                        insts[cur_idx].ops[0].kind != MOP_PREG) {
                        pair_ok = false;
                    } else {
                        MPReg rt1 = insts[prev_idx].ops[0].u.preg;
                        MPReg rt2 = insts[cur_idx].ops[0].u.preg;
                        if (rt1 == rt2 || rt1 == pn->mem_base ||
                            (diff == -4 && rt2 == pn->mem_base)) {
                            pair_ok = false;
                        }
                    }
                }
                if (pair_ok) return 3u;
            }
        }
    }
    if (pn->is_load == cn->is_load && pn->is_store == cn->is_store) {
        return 2u;
    }
    return 1u;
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
        uint64_t def_between = nodes[i].def_mask;
        for (uint32_t j = i + 1u; j < n; ++j) {
            uint8_t edge = 0u; /* stored as latency + 1 */
            if ((nodes[i].def_mask & nodes[j].use_mask) != 0u) {
                uint8_t e = (uint8_t)(nodes[i].lat + 1u);
                if (cluster_mem && nodes[i].is_load) {
                    if ((nodes[i].def_mask & nodes[j].addr_use_mask) != 0u) {
                        if (e < 3u) e = 3u; /* Cortex-M4 AGU load-use hazard: separate by >=1 op */
                    } else if (nodes[j].is_store) {
                        e = 2u; /* Cortex-M4 LSU forwards load data to back-to-back STR (1 cyc) */
                    }
                }
                if (e > edge) edge = e;
            }
            if ((nodes[i].def_mask & nodes[j].def_mask) != 0u) {
                if (2u > edge) edge = 2u; /* WAW: lat 1 */
            }
            if ((nodes[i].use_mask & nodes[j].def_mask) != 0u) {
                if (1u > edge) edge = 1u; /* WAR: lat 0 */
            }
            /* Condition-code / special-flag dependencies (RAW / WAW / WAR). */
            if (nodes[i].writes_flags && nodes[j].reads_flags) {
                uint8_t e = (uint8_t)(nodes[i].lat + 1u);
                if (e > edge) edge = e;
            }
            if (nodes[i].writes_flags && nodes[j].writes_flags) {
                if (2u > edge) edge = 2u;
            }
            if (nodes[i].reads_flags && nodes[j].writes_flags) {
                if (1u > edge) edge = 1u;
            }
            if ((nodes[i].is_store && (nodes[j].is_load || nodes[j].is_store)) ||
                (nodes[i].is_load && nodes[j].is_store)) {
                if (!sched_mem_disjoint(&nodes[i], &nodes[j], def_between)) {
                    if (2u > edge) edge = 2u; /* mem ordering: lat 1 */
                }
            }
            if (edge != 0u) {
                dep[i][j] = edge;
                rem_preds[j]++;
            }
            def_between |= nodes[j].def_mask;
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
    uint32_t prev_idx  = UINT32_MAX;
    bool changed = false;
    for (uint32_t step = 0u; step < n; ++step) {
        uint32_t best = UINT32_MAX;
        bool     best_stall_free = false;
        uint8_t  best_mem_pair = 0u;
        for (uint32_t i = 0u; i < n; ++i) {
            if (scheduled[i] || rem_preds[i] != 0u) continue;
            bool sf = (ready_cycle[i] <= cur_cycle);
            uint8_t mp = (cluster_mem && prev_idx != UINT32_MAX && sf)
                         ? sched_mem_cluster_score(insts, nodes, prev_idx, i) : 0u;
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
                if (mp > best_mem_pair) { best = i; best_mem_pair = mp; }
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
        prev_idx = best;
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

static bool sched_mfunc_uses_rvv(const MFunc *mf) {
    if (!mf || !mf->target || mf->target->arch != PIR_ARCH_RV64) return false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t k = 0u; k < blk->insts.len; ++k) {
            MOpcode op = blk->insts.data[k].op;
            if (op >= MI_VEC_LD && op <= MI_VEC_ABI_COPY) return true;
        }
    }
    return false;
}

static uint64_t sched_active_fp_mask(const MFunc *mf, const SchedArchDesc *desc) {
    if (desc->rename_fp_cand_mask == 0u || !mf || !mf->target || !mf->target->caps.has_hw_fp) {
        return 0u;
    }
    /* On RV64 with RVV, v0..v31 share MREG_CLASS_FP physical numbers with f0..f31;
     * restrict scalar FP renaming to functions without RVV vector instructions. */
    if (desc->arch == PIR_ARCH_RV64 && sched_mfunc_uses_rvv(mf)) {
        return 0u;
    }
    return desc->rename_fp_mask;
}

static bool sched_inst_is_any_call(const MInst *ins) {
    return ins->is_call ||
           ins->op == MI_A64_BL || ins->op == MI_A64_BLR ||
           ins->op == MI_T2_CALL || ins->op == MI_T2_CALL_IND ||
           ins->op == MI_RV32_CALL || ins->op == MI_RV32_CALL_IND;
}

/* Conservative single-instruction GP (bits 0..31) + FP (bits 32..63) use/def masks. */
static void sched_inst_use_def(const MInst *ins, const PirTargetSpec *target,
                               const SchedArchDesc *desc, uint64_t fp_mask,
                               uint64_t *out_use, uint64_t *out_def) {
    uint64_t track_mask = desc->rename_gp_mask | fp_mask;
    uint64_t use = 0u, def = 0u;
    SchedNode nd;
    if (desc->analyze(ins, target, &nd)) {
        use = nd.use_mask & track_mask;
        def = nd.def_mask & track_mask;
    } else {
        if (desc->arch == PIR_ARCH_THUMB2 || desc->arch == PIR_ARCH_ARM32) {
            if (ins->op == MI_T2_PUSH && ins->op_count >= 1u && ins->ops[0].kind == MOP_IMM) {
                use |= ((uint64_t)(uint32_t)ins->ops[0].u.imm) & desc->rename_gp_mask;
            } else if (ins->op == MI_T2_POP && ins->op_count >= 1u && ins->ops[0].kind == MOP_IMM) {
                def |= ((uint64_t)(uint32_t)ins->ops[0].u.imm) & desc->rename_gp_mask;
            }
        }
        if (fp_mask != 0u && desc->arch == PIR_ARCH_THUMB2) {
            if (ins->op == MI_T2_VPUSH && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_IMM && ins->ops[1].kind == MOP_IMM) {
                uint32_t first = (uint32_t)ins->ops[0].u.imm;
                uint32_t cnt   = (uint32_t)ins->ops[1].u.imm;
                for (uint32_t q = 0u; q < cnt && first + q < 16u; ++q) {
                    use |= (UINT64_C(3) << (32u + 2u * (first + q))) & fp_mask;
                }
            } else if (ins->op == MI_T2_VPOP && ins->op_count >= 2u &&
                       ins->ops[0].kind == MOP_IMM && ins->ops[1].kind == MOP_IMM) {
                uint32_t first = (uint32_t)ins->ops[0].u.imm;
                uint32_t cnt   = (uint32_t)ins->ops[1].u.imm;
                for (uint32_t q = 0u; q < cnt && first + q < 16u; ++q) {
                    def |= (UINT64_C(3) << (32u + 2u * (first + q))) & fp_mask;
                }
            }
        }
        if (mopcode_is_trap(ins->op)) {
            use |= track_mask;
        }
        for (uint8_t m = 0u; m < ins->op_count; ++m) {
            if (ins->ops[m].kind != MOP_PREG || !ins->ops[m].is_use) continue;
            MPReg r = ins->ops[m].u.preg;
            if (r >= 64u) continue;
            if (desc->arch == PIR_ARCH_THUMB2 && r >= 32u) {
                if (fp_mask != 0u) {
                    use |= sched_t2_reg_bit(r, true) & fp_mask;
                }
            } else {
                uint64_t bbit = UINT64_C(1) << r;
                if ((bbit & track_mask) != 0u) use |= bbit;
            }
        }
        if (sched_inst_is_any_call(ins)) {
            def |= (desc->call_clobber_gp_mask & desc->rename_gp_mask) |
                   (desc->call_clobber_fp_mask & fp_mask);
            use |= (desc->call_arg_gp_mask & desc->rename_gp_mask) |
                   (desc->call_arg_fp_mask & fp_mask);
        }
    }
    *out_use = use;
    *out_def = def;
}

/* Conservative single-instruction backward GP + FP liveness step. */
static uint64_t sched_step_live_back(const MInst *ins, const PirTargetSpec *target,
                                     const SchedArchDesc *desc, uint64_t fp_mask, uint64_t live) {
    uint64_t use = 0u, def = 0u;
    sched_inst_use_def(ins, target, desc, fp_mask, &use, &def);
    return (live & ~def) | use;
}

static bool sched_inst_is_ret(const MInst *ins) {
    if (mopcode_is_ret(ins->op)) return true;
    return ins->op == MI_T2_POP && ins->op_count >= 1u &&
           ins->ops[0].kind == MOP_IMM &&
           (((uint32_t)ins->ops[0].u.imm) & (1u << 15u)) != 0u;
}

static bool sched_inst_has_cf(const MInst *ins) {
    if (sched_inst_is_ret(ins)) return true;
    for (uint8_t m = 0u; m < ins->op_count; ++m) {
        if (ins->ops[m].kind == MOP_BLOCK || ins->ops[m].kind == MOP_JTABLE) return true;
    }
    return false;
}

/* Live GP + FP registers required by control-flow targets of instruction `ins`
 * (branch target blocks, jump-table targets, or function return values). */
static uint64_t sched_inst_branch_live_out(const MFunc *mf, const SchedArchDesc *desc,
                                           uint64_t fp_mask, const MInst *ins,
                                           const uint64_t *live_in) {
    uint32_t nb = mf->blocks.len;
    uint64_t lo = 0u;
    if (sched_inst_is_ret(ins)) {
        lo |= (desc->ret_gp_mask & desc->rename_gp_mask) |
              (desc->ret_fp_mask & fp_mask);
    }
    for (uint8_t m = 0u; m < ins->op_count; ++m) {
        if (ins->ops[m].kind == MOP_BLOCK) {
            uint32_t s = ins->ops[m].u.block_id;
            if (s < nb) lo |= live_in[s];
        } else if (ins->ops[m].kind == MOP_JTABLE) {
            uint32_t jid = ins->ops[m].u.jtable_id;
            if (jid < mf->jtables.len) {
                const MJTable *jt = &mf->jtables.data[jid];
                if (jt->default_blk < nb) lo |= live_in[jt->default_blk];
                for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                    if (jt->targets[e] < nb) lo |= live_in[jt->targets[e]];
                }
            }
        }
    }
    return lo;
}

/* Fallthrough GP + FP liveness at the end of block b (0 if block ends in an unconditional
 * terminator; otherwise live_in[b + 1]). */
static uint64_t sched_block_fallthrough_live_out(const MFunc *mf, uint32_t b,
                                                 const uint64_t *live_in) {
    uint32_t nb = mf->blocks.len;
    if (b + 1u >= nb) return 0u;
    const MBlock *blk = &mf->blocks.data[b];
    const MInst *last_ins = NULL;
    for (uint32_t k = blk->insts.len; k-- > 0u; ) {
        if (blk->insts.data[k].op != MI_NOP) {
            last_ins = &blk->insts.data[k];
            break;
        }
    }
    if (!last_ins) return live_in[b + 1u];
    return (mopcode_is_uncond_term(last_ins->op) || sched_inst_is_ret(last_ins))
           ? 0u : live_in[b + 1u];
}

/* Exact conservative backward dataflow for GP + FP liveness across MFunc blocks,
 * honoring mid-block conditional branches (e.g. post-RA switch tail-duplication)
 * directly at their instruction position so subsequent defs cannot kill live branch-out regs. */
static void sched_compute_liveness(const MFunc *mf, const SchedArchDesc *desc,
                                   uint64_t fp_mask, uint64_t *out_live_in) {
    uint32_t nb = mf->blocks.len;
    if (nb == 0u) return;

    uint64_t *blk_use        = (uint64_t *)malloc((size_t)nb * sizeof(uint64_t));
    uint64_t *blk_def        = (uint64_t *)malloc((size_t)nb * sizeof(uint64_t));
    uint32_t *blk_cf_start   = (uint32_t *)malloc((size_t)nb * sizeof(uint32_t));
    uint8_t  *blk_has_mid_br = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    uint8_t  *blk_no_ft      = (uint8_t *)malloc((size_t)nb * sizeof(uint8_t));
    if (!blk_use || !blk_def || !blk_cf_start || !blk_has_mid_br || !blk_no_ft) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint64_t use = 0u, def = 0u;
        uint32_t first_cf = blk->insts.len;
        bool has_mid_br = false;
        const MInst *last_ins = NULL;
        for (uint32_t k = blk->insts.len; k-- > 0u; ) {
            const MInst *ins = &blk->insts.data[k];
            if (ins->op == MI_NOP) continue;
            if (!last_ins) last_ins = ins;
            if (sched_inst_has_cf(ins)) {
                if (def != 0u) has_mid_br = true;
                first_cf = k;
            }
            uint64_t iu = 0u, id = 0u;
            sched_inst_use_def(ins, mf->target, desc, fp_mask, &iu, &id);
            use  = (use & ~id) | iu;
            def |= id;
        }
        blk_use[b]        = use;
        blk_def[b]        = def;
        blk_cf_start[b]   = first_cf;
        blk_has_mid_br[b] = has_mid_br ? 1u : 0u;
        blk_no_ft[b]      = (last_ins && (mopcode_is_uncond_term(last_ins->op) ||
                                          sched_inst_is_ret(last_ins))) ? 1u : 0u;
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t b = nb; b-- > 0u; ) {
            const MBlock *blk = &mf->blocks.data[b];
            uint64_t ft = (!blk_no_ft[b] && b + 1u < nb) ? out_live_in[b + 1u] : 0u;
            uint64_t live;
            if (!blk_has_mid_br[b]) {
                uint64_t lo = ft;
                for (uint32_t k = blk_cf_start[b]; k < blk->insts.len; ++k) {
                    const MInst *ins = &blk->insts.data[k];
                    if (ins->op != MI_NOP) {
                        lo |= sched_inst_branch_live_out(mf, desc, fp_mask, ins, out_live_in);
                    }
                }
                live = (lo & ~blk_def[b]) | blk_use[b];
            } else {
                live = ft;
                for (uint32_t k = blk->insts.len; k-- > 0u; ) {
                    const MInst *ins = &blk->insts.data[k];
                    if (ins->op == MI_NOP) continue;
                    live |= sched_inst_branch_live_out(mf, desc, fp_mask, ins, out_live_in);
                    live  = sched_step_live_back(ins, mf->target, desc, fp_mask, live);
                }
            }
            if (live != out_live_in[b]) {
                out_live_in[b] = live;
                changed = true;
            }
        }
    }

    free(blk_use);
    free(blk_def);
    free(blk_cf_start);
    free(blk_has_mid_br);
    free(blk_no_ft);
}

/* Post-RA intra-region anti-dependency (WAR/WAW) renaming using any caller/window-saved
 * GP registers provably untouched in the region and dead after the region, rotating via
 * LRU across {original reg} U {dead caller-saved regs} so loads and multiplies pipeline
 * without touching callee-saved registers. */
static void sched_rename_anti_deps(MInst *insts, SchedNode *nodes, uint32_t n,
                                   const SchedArchDesc *desc, const PirTargetSpec *target,
                                   uint64_t live_after_region) {
    if (desc->rename_cand_mask == 0u || n < 4u) return;

    uint64_t region_touched = 0u;
    for (uint32_t k = 0u; k < n; ++k) {
        region_touched |= (nodes[k].def_mask | nodes[k].use_mask);
    }

    uint64_t avail_mask = desc->rename_cand_mask & ~region_touched & ~live_after_region;
    if (avail_mask == 0u) return;

    /* Order candidate regs deterministically: compact/RVC prime regs first (when beneficial),
     * then remaining dead caller-saved regs in ascending register number. */
    MPReg cands[32];
    uint32_t ncands = 0u;
    uint64_t prime_mask = desc->prime_rename_mask;
    if ((desc->arch == PIR_ARCH_RV32 || desc->arch == PIR_ARCH_RV64) &&
        target && !target->caps.has_rvc) {
        prime_mask = 0u;
    }
    uint64_t prime_avail = avail_mask & prime_mask;
    for (uint32_t r = 0u; r < 32u; ++r) {
        if ((prime_avail & (UINT64_C(1) << r)) != 0u) cands[ncands++] = (MPReg)r;
    }
    uint64_t rest_avail = avail_mask & ~prime_avail;
    for (uint32_t r = 0u; r < 32u; ++r) {
        if ((rest_avail & (UINT64_C(1) << r)) != 0u) cands[ncands++] = (MPReg)r;
    }
    if (ncands == 0u) return;

    uint32_t busy_until[32];
    uint32_t last_touch[32];
    memset(busy_until, 0, sizeof(busy_until));
    memset(last_touch, 0, sizeof(last_touch));

    for (uint32_t i = 0u; i < n; ++i) {
        uint64_t dm = nodes[i].def_mask;
        bool try_rename = (dm != 0u && (dm & (dm - 1u)) == 0u &&
                           (nodes[i].use_mask & dm) == 0u &&
                           (dm & desc->rename_gp_mask) != 0u &&
                           (dm & desc->no_rename_mask) == 0u &&
                           (dm & avail_mask) == 0u);
        if (try_rename) {
            MPReg r = 0u;
            uint64_t tmp = dm;
            while ((tmp & 1u) == 0u) { tmp >>= 1u; r++; }

            /* Find end j and last_use of this web of r: either a later pure redefinition
             * j < n, or j == n when r is provably dead after the region. */
            uint32_t j = UINT32_MAX;
            uint32_t last_use = 0u;
            bool has_use = false;
            for (uint32_t k = i + 1u; k < n; ++k) {
                bool u = (nodes[k].use_mask & dm) != 0u;
                bool d = (nodes[k].def_mask & dm) != 0u;
                if (d && !u) {
                    j = k;
                    break;
                }
                if (u) {
                    has_use = true;
                    last_use = k;
                }
            }
            if (j == UINT32_MAX && (live_after_region & dm) == 0u) {
                j = n;
            }

            /* Only rename short-lived region-internal temporaries (span <= 12) so a long-lived
             * base pointer or accumulator web never hogs a rename reg across an entire loop
             * and starves dozens of short load->mul->add webs inside its span. */
            if (j != UINT32_MAX && has_use && (last_use - i) <= 12u) {
                /* Verify every touching instruction in [i, j) references r explicitly
                 * with matching def/use direction and no implicit extra def of r. */
                bool all_explicit = true;
                for (uint32_t k = i; k <= last_use; ++k) {
                    bool need_def = (nodes[k].def_mask & dm) != 0u;
                    bool need_use = (nodes[k].use_mask & dm) != 0u;
                    if (!need_def && !need_use) continue;
                    bool got_def = false, got_use = false;
                    uint64_t expl_def_mask = 0u;
                    for (uint8_t m = 0u; m < insts[k].op_count; ++m) {
                        if (insts[k].ops[m].kind != MOP_PREG) continue;
                        MPReg op_r = insts[k].ops[m].u.preg;
                        if (insts[k].ops[m].is_def && op_r < 64u) {
                            expl_def_mask |= (UINT64_C(1) << op_r);
                        }
                        if (op_r == r) {
                            if (insts[k].ops[m].is_def) got_def = true;
                            if (insts[k].ops[m].is_use) got_use = true;
                        }
                    }
                    if ((need_def && !got_def) || (need_use && !got_use)) {
                        all_explicit = false;
                        break;
                    }
                    /* Guard against instructions that implicitly clobber scratch regs
                     * in addition to an explicit def (e.g. large-offset loads). */
                    if ((nodes[k].def_mask & ~expl_def_mask) != 0u &&
                        (nodes[k].def_mask & dm) != 0u &&
                        (nodes[k].def_mask & (nodes[k].def_mask - 1u)) != 0u) {
                        all_explicit = false;
                        break;
                    }
                }

                if (all_explicit) {
                    /* LRU selection over {cands[]} U {original r}:
                     * - Only consider cands[c] that are free (busy_until <= i).
                     * - Break ties in favor of cands[] over r so earlier webs vacate r
                     *   for a final live-out web of r, while still rotating cleanly
                     *   through r once all cands have been touched more recently.
                     * - If r was never touched before i and j == n (no subsequent web),
                     *   skip unnecessary rename. */
                    MPReg best_r = r;
                    uint32_t best_touch = (r < 32u) ? last_touch[r] : UINT32_MAX;
                    bool want_cand_on_tie = (j < n);
                    if (want_cand_on_tie || best_touch > 0u) {
                        for (uint32_t c = 0u; c < ncands; ++c) {
                            MPReg cr = cands[c];
                            if (busy_until[cr] > i) continue;
                            uint32_t ct = last_touch[cr];
                            if (ct < best_touch ||
                                (ct == best_touch && best_r == r && want_cand_on_tie)) {
                                best_touch = ct;
                                best_r = cr;
                            }
                        }
                    }

                    if (best_r != r) {
                        uint64_t nbit = UINT64_C(1) << best_r;
                        for (uint32_t k = i; k <= last_use; ++k) {
                            if (((nodes[k].def_mask | nodes[k].use_mask) & dm) == 0u) continue;
                            for (uint8_t m = 0u; m < insts[k].op_count; ++m) {
                                if (insts[k].ops[m].kind == MOP_PREG &&
                                    insts[k].ops[m].u.preg == r) {
                                    insts[k].ops[m].u.preg = best_r;
                                }
                            }
                            if (nodes[k].def_mask & dm) {
                                nodes[k].def_mask = (nodes[k].def_mask & ~dm) | nbit;
                            }
                            if (nodes[k].use_mask & dm) {
                                nodes[k].use_mask = (nodes[k].use_mask & ~dm) | nbit;
                            }
                            if (nodes[k].addr_use_mask & dm) {
                                nodes[k].addr_use_mask = (nodes[k].addr_use_mask & ~dm) | nbit;
                            }
                            if (nodes[k].has_mem_addr && nodes[k].mem_base == r) {
                                nodes[k].mem_base = best_r;
                            }
                        }
                        busy_until[best_r] = last_use + 1u;
                    }
                }
            }
        }

        /* Update last_touch for all GP regs touched by (possibly renamed) instruction i. */
        uint64_t touched = (nodes[i].def_mask | nodes[i].use_mask) & desc->rename_gp_mask;
        for (uint32_t r = 0u; r < 32u && touched != 0u; ++r) {
            if ((touched & (UINT64_C(1) << r)) != 0u) {
                last_touch[r] = i + 1u;
                touched &= ~(UINT64_C(1) << r);
            }
        }
    }
}

static MPReg sched_fp_bit_to_preg(PirArch arch, uint32_t idx) {
    if (arch == PIR_ARCH_THUMB2) {
        return (MPReg)(((idx & 1u) != 0u) ? (48u + (idx >> 1u)) : (32u + (idx >> 1u)));
    }
    return (MPReg)(32u + idx);
}

static bool sched_t2_fp_inst_forbids_rename(const MInst *ins) {
    if (ins->width == 8u) return true;
    switch ((unsigned)ins->op) {
        case MI_T2_FCVT_F2F:
        case MI_T2_VMOV_G2D:
        case MI_T2_VMOV_D2G:
        case MI_T2_PACK_S2:
        case MI_T2_UNPACK_S:
        case MI_T2_VPUSH:
        case MI_T2_VPOP:
            return true;
        default:
            return false;
    }
}

/* Post-RA intra-region scalar FP anti-dependency (WAR/WAW) renaming using caller-saved
 * FP registers provably untouched in the region and dead after the region:
 *   - RV32F / RV64D (non-RVV): f0..f7, f10..f17, f28..f31
 *   - Thumb-2 (Cortex-M4F): single-precision s0..s15 only (never d* pairs) */
static void sched_rename_fp_anti_deps(MInst *insts, SchedNode *nodes, uint32_t n,
                                      const SchedArchDesc *desc, const PirTargetSpec *target,
                                      uint64_t fp_mask, uint64_t live_after_region) {
    if (fp_mask == 0u || desc->rename_fp_cand_mask == 0u || n < 4u) return;

    uint64_t region_touched = 0u;
    for (uint32_t k = 0u; k < n; ++k) {
        region_touched |= (nodes[k].def_mask | nodes[k].use_mask);
    }

    uint64_t avail_mask = (desc->rename_fp_cand_mask & fp_mask) &
                          ~region_touched & ~live_after_region;
    if (avail_mask == 0u) return;

    /* Order candidate FP indices (0..31 -> bits 32..63) deterministically. */
    uint8_t  cands[32];
    uint32_t ncands = 0u;
    uint64_t prime_mask = desc->prime_rename_fp_mask;
    if ((desc->arch == PIR_ARCH_RV32 || desc->arch == PIR_ARCH_RV64) &&
        target && !target->caps.has_rvc) {
        prime_mask = 0u;
    }
    uint64_t prime_avail = avail_mask & prime_mask;
    for (uint32_t idx = 0u; idx < 32u; ++idx) {
        if ((prime_avail & (UINT64_C(1) << (32u + idx))) != 0u) cands[ncands++] = (uint8_t)idx;
    }
    uint64_t rest_avail = avail_mask & ~prime_avail;
    for (uint32_t idx = 0u; idx < 32u; ++idx) {
        if ((rest_avail & (UINT64_C(1) << (32u + idx))) != 0u) cands[ncands++] = (uint8_t)idx;
    }
    if (ncands == 0u) return;

    uint32_t busy_until[32];
    uint32_t last_touch[32];
    memset(busy_until, 0, sizeof(busy_until));
    memset(last_touch, 0, sizeof(last_touch));

    bool is_t2 = (desc->arch == PIR_ARCH_THUMB2);

    for (uint32_t i = 0u; i < n; ++i) {
        uint64_t dm = nodes[i].def_mask & fp_mask;
        bool try_rename = (dm != 0u && (dm & (dm - 1u)) == 0u &&
                           (nodes[i].use_mask & dm) == 0u &&
                           (dm & avail_mask) == 0u &&
                           (!is_t2 || !sched_t2_fp_inst_forbids_rename(&insts[i])));
        if (try_rename) {
            uint32_t orig_idx = 0u;
            uint64_t tmp = dm >> 32u;
            while ((tmp & 1u) == 0u) { tmp >>= 1u; orig_idx++; }
            MPReg r = sched_fp_bit_to_preg(desc->arch, orig_idx);

            uint32_t j = UINT32_MAX;
            uint32_t last_use = 0u;
            bool has_use = false;
            for (uint32_t k = i + 1u; k < n; ++k) {
                bool u = (nodes[k].use_mask & dm) != 0u;
                bool d = (nodes[k].def_mask & dm) != 0u;
                if (d && !u) {
                    j = k;
                    break;
                }
                if (u) {
                    has_use = true;
                    last_use = k;
                }
            }
            if (j == UINT32_MAX && (live_after_region & dm) == 0u) {
                j = n;
            }

            if (j != UINT32_MAX && has_use && (last_use - i) <= 12u) {
                bool all_explicit = true;
                for (uint32_t k = i; k <= last_use; ++k) {
                    bool need_def = (nodes[k].def_mask & dm) != 0u;
                    bool need_use = (nodes[k].use_mask & dm) != 0u;
                    if (!need_def && !need_use) continue;
                    if (is_t2 && sched_t2_fp_inst_forbids_rename(&insts[k])) {
                        all_explicit = false;
                        break;
                    }
                    bool got_def = false, got_use = false;
                    uint64_t expl_fp_def_mask = 0u;
                    for (uint8_t m = 0u; m < insts[k].op_count; ++m) {
                        if (insts[k].ops[m].kind != MOP_PREG) continue;
                        MPReg op_r = insts[k].ops[m].u.preg;
                        if (insts[k].ops[m].is_def && op_r >= 32u && op_r < 64u) {
                            expl_fp_def_mask |= is_t2 ? sched_t2_reg_bit(op_r, false)
                                                      : (UINT64_C(1) << op_r);
                        }
                        if (op_r == r) {
                            if (insts[k].ops[m].is_def) got_def = true;
                            if (insts[k].ops[m].is_use) got_use = true;
                        }
                    }
                    if ((need_def && !got_def) || (need_use && !got_use)) {
                        all_explicit = false;
                        break;
                    }
                    uint64_t k_fp_def = nodes[k].def_mask & fp_mask;
                    if ((k_fp_def & ~expl_fp_def_mask) != 0u &&
                        (k_fp_def & dm) != 0u &&
                        (k_fp_def & (k_fp_def - 1u)) != 0u) {
                        all_explicit = false;
                        break;
                    }
                }

                if (all_explicit) {
                    uint32_t best_idx = orig_idx;
                    uint32_t best_touch = last_touch[orig_idx];
                    bool want_cand_on_tie = (j < n);
                    if (want_cand_on_tie || best_touch > 0u) {
                        for (uint32_t c = 0u; c < ncands; ++c) {
                            uint32_t cidx = cands[c];
                            if (busy_until[cidx] > i) continue;
                            uint32_t ct = last_touch[cidx];
                            if (ct < best_touch ||
                                (ct == best_touch && best_idx == orig_idx && want_cand_on_tie)) {
                                best_touch = ct;
                                best_idx = cidx;
                            }
                        }
                    }

                    if (best_idx != orig_idx) {
                        MPReg best_r = sched_fp_bit_to_preg(desc->arch, best_idx);
                        uint64_t nbit = UINT64_C(1) << (32u + best_idx);
                        for (uint32_t k = i; k <= last_use; ++k) {
                            if (((nodes[k].def_mask | nodes[k].use_mask) & dm) == 0u) continue;
                            for (uint8_t m = 0u; m < insts[k].op_count; ++m) {
                                if (insts[k].ops[m].kind == MOP_PREG &&
                                    insts[k].ops[m].u.preg == r) {
                                    insts[k].ops[m].u.preg = best_r;
                                }
                            }
                            if (nodes[k].def_mask & dm) {
                                nodes[k].def_mask = (nodes[k].def_mask & ~dm) | nbit;
                            }
                            if (nodes[k].use_mask & dm) {
                                nodes[k].use_mask = (nodes[k].use_mask & ~dm) | nbit;
                            }
                        }
                        busy_until[best_idx] = last_use + 1u;
                    }
                }
            }
        }

        uint64_t touched = ((nodes[i].def_mask | nodes[i].use_mask) & fp_mask) >> 32u;
        for (uint32_t idx = 0u; idx < 32u && touched != 0u; ++idx) {
            if ((touched & (UINT64_C(1) << idx)) != 0u) {
                last_touch[idx] = i + 1u;
                touched &= ~(UINT64_C(1) << idx);
            }
        }
    }
}

/* Return bitmask of Thumb-2 callee-saved low registers (r4..r6, plus r7 when not FP)
 * provably saved by block 0's prologue MI_T2_PUSH before any control flow.
 * Shrink-wrapped functions place MI_T2_PUSH in a later block, yielding 0 here (sound). */
static uint64_t sched_t2_prologue_saved_low_mask(const MFunc *mf) {
    if (!mf || mf->blocks.len == 0u) return 0u;
    const MBlock *b0 = &mf->blocks.data[0];
    uint64_t saved = 0u;
    for (uint32_t k = 0u; k < b0->insts.len; ++k) {
        const MInst *ins = &b0->insts.data[k];
        if (ins->op == MI_NOP) continue;
        if (ins->op == MI_T2_PUSH && ins->op_count >= 1u && ins->ops[0].kind == MOP_IMM) {
            uint32_t m = (uint32_t)ins->ops[0].u.imm;
            saved |= (uint64_t)(m & 0x00F0u); /* r4..r7 */
            continue;
        }
        if (ins->op == MI_T2_VPUSH || ins->op == MI_T2_ADJ_SP) continue;
        break;
    }
    if (mf->has_alloca_dyn || mf->is_variadic) {
        saved &= ~(UINT64_C(1) << T2_FP_REG);
    }
    return saved;
}

/* Cortex-M4 (Thumb-2) LSU Anti-Dep Dead-Load-Register Renaming.
 *
 * When a simple GP load (MI_T2_LD in-range or MI_T2_LD_IDX) redefines a GP register rX
 * that was already touched earlier in the same scheduling region, the WAR/WAW anti-dep
 * on rX prevents Cortex-M4 back-to-back 1-cycle pipelined LDR pairing.
 * Using exact intra-region backward liveness seeded by CFG-wide live_after_region,
 * rename rX -> rFree over [def2 .. last_use2] whenever:
 *   - rX's new web dies strictly inside the region (redefined before region end or dead after),
 *   - every instruction in [def2 .. last_use2] references rX explicitly with no implicit conflict,
 *   - rFree is a low register (r0..r7: caller-saved r0..r3 or prologue-saved r4..r7, guaranteeing
 *     16-bit Thumb encoding compatibility / zero code-size growth),
 *   - rFree is dead at entry to def2, dead after last_use2, and untouched throughout [def2..last_use2],
 *   - rFree's previous touch before def2 is strictly older than rX's previous touch before def2. */
static void sched_rename_t2_dead_loads(MInst *insts, SchedNode *nodes, uint32_t n,
                                       uint64_t cand_low_mask, uint64_t live_after_region) {
    if (n < 3u || cand_low_mask == 0u) return;

    uint64_t live_before[SCHED_MAX_REGION + 1u];
    live_before[n] = live_after_region & UINT64_C(0xFFFF);
    for (uint32_t k = n; k-- > 0u; ) {
        uint64_t d = nodes[k].def_mask & UINT64_C(0xFFFF);
        uint64_t u = nodes[k].use_mask & UINT64_C(0xFFFF);
        live_before[k] = (live_before[k + 1u] & ~d) | u;
    }

    for (uint32_t i = 1u; i < n; ++i) {
        const MInst *ld = &insts[i];
        bool is_simple_ld = false;
        if (ld->op == MI_T2_LD && ld->op_count >= 3u &&
            ld->ops[2].kind == MOP_IMM &&
            ld->ops[2].u.imm >= -255 && ld->ops[2].u.imm <= 4095) {
            is_simple_ld = true;
        } else if (ld->op == MI_T2_LD_IDX && ld->op_count >= 3u) {
            is_simple_ld = true;
        }
        if (!is_simple_ld || ld->ops[0].kind != MOP_PREG ||
            !ld->ops[0].is_def || ld->ops[0].is_use) {
            continue;
        }

        MPReg rx = ld->ops[0].u.preg;
        if (rx >= 16u) continue;
        uint64_t dm = UINT64_C(1) << rx;
        if ((dm & T2_NO_RENAME_MASK) != 0u) continue;
        if (nodes[i].def_mask != dm || (nodes[i].use_mask & dm) != 0u) continue;

        /* Find the latest prior touch of rX in [0 .. i - 1]. If untouched, no anti-dep. */
        int32_t prev_r_touch = -1;
        for (uint32_t k = i; k-- > 0u; ) {
            if (((nodes[k].def_mask | nodes[k].use_mask) & dm) != 0u) {
                prev_r_touch = (int32_t)k;
                break;
            }
        }
        if (prev_r_touch < 0) continue;

        /* Trace rX's live web starting at i; it must die strictly inside the region. */
        bool     web_dies = false;
        bool     has_use  = false;
        uint32_t last_use = i;
        for (uint32_t k = i + 1u; k < n; ++k) {
            bool u = (nodes[k].use_mask & dm) != 0u;
            bool d = (nodes[k].def_mask & dm) != 0u;
            if (d && !u) {
                web_dies = true;
                break;
            }
            if (u) {
                has_use  = true;
                last_use = k;
            } else if (d) {
                last_use = k;
            }
        }
        if (!web_dies && (live_after_region & dm) == 0u) {
            web_dies = true;
        }
        if (!web_dies || !has_use) continue;

        /* Verify every touching inst in [i .. last_use] references rX explicitly and safely. */
        bool all_explicit = true;
        uint64_t interval_touched = 0u;
        for (uint32_t k = i; k <= last_use; ++k) {
            interval_touched |= (nodes[k].def_mask | nodes[k].use_mask) & UINT64_C(0xFFFF);
            bool need_def = (nodes[k].def_mask & dm) != 0u;
            bool need_use = (nodes[k].use_mask & dm) != 0u;
            if (!need_def && !need_use) continue;
            bool got_def = false, got_use = false;
            uint64_t expl_def_mask = 0u;
            for (uint8_t m = 0u; m < insts[k].op_count; ++m) {
                if (insts[k].ops[m].kind != MOP_PREG) continue;
                MPReg op_r = insts[k].ops[m].u.preg;
                if (insts[k].ops[m].is_def && op_r < 16u) {
                    expl_def_mask |= (UINT64_C(1) << op_r);
                }
                if (op_r == rx) {
                    if (insts[k].ops[m].is_def) got_def = true;
                    if (insts[k].ops[m].is_use) got_use = true;
                }
            }
            if ((need_def && !got_def) || (need_use && !got_use)) {
                all_explicit = false;
                break;
            }
            uint64_t k_gp_def = nodes[k].def_mask & UINT64_C(0xFFFF);
            if ((k_gp_def & ~expl_def_mask) != 0u &&
                (k_gp_def & dm) != 0u &&
                (k_gp_def & (k_gp_def - 1u)) != 0u) {
                all_explicit = false;
                break;
            }
        }
        if (!all_explicit) continue;

        /* Pick a sound low candidate rFree in r0..r7 dead across [i .. last_use]
         * with strictly older prior touch than rX (breaking the anti-dep blocking pairing). */
        uint64_t free_mask = cand_low_mask & ~dm &
                             ~live_before[i] & ~live_before[last_use + 1u] &
                             ~interval_touched;
        if (free_mask == 0u) continue;

        MPReg   best_c     = MREG_NONE;
        int32_t best_touch = prev_r_touch;
        for (uint32_t r = 0u; r < 8u; ++r) {
            uint64_t cbit = UINT64_C(1) << r;
            if ((free_mask & cbit) == 0u) continue;
            int32_t c_touch = -1;
            for (uint32_t k = i; k-- > 0u; ) {
                if (((nodes[k].def_mask | nodes[k].use_mask) & cbit) != 0u) {
                    c_touch = (int32_t)k;
                    break;
                }
            }
            if (c_touch < best_touch) {
                best_touch = c_touch;
                best_c     = (MPReg)r;
                if (best_touch < 0) break; /* untouched before i: optimal (r0..r3 preferred first) */
            }
        }
        if (best_c == MREG_NONE) continue;

        uint64_t nbit = UINT64_C(1) << best_c;
        for (uint32_t k = i; k <= last_use; ++k) {
            if (((nodes[k].def_mask | nodes[k].use_mask) & dm) == 0u) continue;
            for (uint8_t m = 0u; m < insts[k].op_count; ++m) {
                if (insts[k].ops[m].kind == MOP_PREG && insts[k].ops[m].u.preg == rx) {
                    insts[k].ops[m].u.preg = best_c;
                }
            }
            if ((nodes[k].def_mask & dm) != 0u) {
                nodes[k].def_mask = (nodes[k].def_mask & ~dm) | nbit;
            }
            if ((nodes[k].use_mask & dm) != 0u) {
                nodes[k].use_mask = (nodes[k].use_mask & ~dm) | nbit;
            }
            if ((nodes[k].addr_use_mask & dm) != 0u) {
                nodes[k].addr_use_mask = (nodes[k].addr_use_mask & ~dm) | nbit;
            }
            if (nodes[k].has_mem_addr && nodes[k].mem_base == rx) {
                nodes[k].mem_base = best_c;
            }
        }

        /* Recompute exact intra-region backward liveness after rename. */
        live_before[n] = live_after_region & UINT64_C(0xFFFF);
        for (uint32_t k = n; k-- > 0u; ) {
            uint64_t d = nodes[k].def_mask & UINT64_C(0xFFFF);
            uint64_t u = nodes[k].use_mask & UINT64_C(0xFFFF);
            live_before[k] = (live_before[k + 1u] & ~d) | u;
        }
    }
}

void pir_sched_run(MFunc *mf) {
    if (!mf || !mf->target) return;
    const SchedArchDesc *desc = sched_find_desc(mf->target->arch);
    if (!desc) return;

    uint32_t nb = mf->blocks.len;
    if (nb == 0u) return;

    uint32_t min_rlen = (desc->arch == PIR_ARCH_ARM64) ? 4u : 3u;
    uint64_t t2_cand_low_mask = 0u;
    if (desc->arch == PIR_ARCH_THUMB2) {
        t2_cand_low_mask = T2_RENAME_CAND_MASK | sched_t2_prologue_saved_low_mask(mf);
    }

    uint64_t fp_mask = sched_active_fp_mask(mf, desc);
    bool do_rename = (desc->rename_cand_mask != 0u || fp_mask != 0u);

    uint64_t *live_in = NULL;
    if (do_rename) {
        live_in = (uint64_t *)calloc(nb, sizeof(uint64_t));
        if (!live_in) abort();
        sched_compute_liveness(mf, desc, fp_mask, live_in);
    }

    uint64_t *live_after_inst = NULL;
    uint32_t  live_after_cap  = 0u;

    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        uint32_t ninst = blk->insts.len;
        if (ninst < min_rlen) continue;

        if (live_in) {
            if (ninst + 1u > live_after_cap) {
                uint32_t ncap = ninst + 1u;
                uint64_t *nbuf = (uint64_t *)realloc(live_after_inst, (size_t)ncap * sizeof(uint64_t));
                if (!nbuf) abort();
                live_after_inst = nbuf;
                live_after_cap  = ncap;
            }
            uint64_t lv = sched_block_fallthrough_live_out(mf, b, live_in);
            live_after_inst[ninst] = lv;
            for (uint32_t k = ninst; k-- > 0u; ) {
                const MInst *ins = &blk->insts.data[k];
                if (ins->op != MI_NOP) {
                    lv |= sched_inst_branch_live_out(mf, desc, fp_mask, ins, live_in);
                    lv  = sched_step_live_back(ins, mf->target, desc, fp_mask, lv);
                }
                live_after_inst[k] = lv;
            }
        }

        bool seen_t2_pop = false;
        uint32_t i = 0u;
        while (i < ninst) {
            SchedNode nodes[SCHED_MAX_REGION];
            uint32_t rlen = 0u;
            while (i + rlen < ninst && rlen < SCHED_MAX_REGION) {
                const MInst *ins = &blk->insts.data[i + rlen];
                if (!desc->analyze(ins, mf->target, &nodes[rlen])) break;
                rlen++;
            }
            if (rlen >= min_rlen) {
                if (live_in) {
                    if (desc->rename_cand_mask != 0u) {
                        sched_rename_anti_deps(&blk->insts.data[i], nodes, rlen,
                                               desc, mf->target, live_after_inst[i + rlen]);
                    }
                    if (desc->arch == PIR_ARCH_THUMB2) {
                        uint64_t cmask = seen_t2_pop ? T2_RENAME_CAND_MASK : t2_cand_low_mask;
                        sched_rename_t2_dead_loads(&blk->insts.data[i], nodes, rlen,
                                                   cmask, live_after_inst[i + rlen]);
                    }
                    if (fp_mask != 0u) {
                        sched_rename_fp_anti_deps(&blk->insts.data[i], nodes, rlen,
                                                  desc, mf->target, fp_mask,
                                                  live_after_inst[i + rlen]);
                    }
                }
                sched_region(&blk->insts.data[i], nodes, rlen, desc->cluster_mem);
            }
            if (rlen == 0u) {
                if (desc->arch == PIR_ARCH_THUMB2 && blk->insts.data[i].op == MI_T2_POP) {
                    seen_t2_pop = true;
                }
                i++;
            } else {
                i += rlen;
            }
        }
    }

    free(live_after_inst);
    free(live_in);
}
