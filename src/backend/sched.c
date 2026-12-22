/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Descriptor-Driven Post-RA Intra-Block Latency List Scheduler for In-Order
 * and Multi-Issue RISC/Mainframe Cores.
 *
 * Targets: Thumb-2, ARM32, RV32, RV32EC, RV64, LoongArch64, MIPS32, MIPS64,
 *          PPC32, PPC64, SPARC32, SPARC64, s390x, Xtensa.
 * Runs right after frame lowering (identically for ASM and direct-obj emission),
 * reordering maximal barrier-free regions to hide load-use, multiply, and
 * floating-point pipeline latencies, with optional caller/window-saved scratch
 * anti-dependency (WAR/WAW) renaming.
 */

#include "backend/backend.h"
#include "target/target.h"

#include <stdlib.h>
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
} SchedArchDesc;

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
        case MI_T2_FMADD:
            nd->lat = (arch == PIR_ARCH_THUMB2) ? 3u : 6u;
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

/* =========================================================================
 * 2. RISC-V (RV32 / RV32EC / RV64) & LoongArch64 Analyzer
 * ========================================================================= */

static bool sched_analyze_rv(const MInst *ins, const PirTargetSpec *target, SchedNode *nd) {
    PirArch arch = target->arch;
    bool is_la64 = (arch == PIR_ARCH_LOONGARCH64);
    bool is_64   = (arch == PIR_ARCH_RV64 || is_la64);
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
            nd->lat = (ins->op == MI_RV32_FLD || is_64) ? 3u : 2u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = ins->width ? ins->width : (is_64 ? 8u : 4u);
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
            nd->mem_w    = ins->width ? ins->width : (is_64 ? 8u : 4u);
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
        case MI_RV32_FEQ: case MI_RV32_FLT: case MI_RV32_FLE:
            nd->lat = 4u;
            if (is_la64) {
                nd->reads_flags  = true;
                nd->writes_flags = true;
            }
            break;
        case MI_RV32_FCVT_WU_F:
            if (is_la64) return false; /* emits internal branch sequence */
            nd->lat = 4u;
            break;
        case MI_RV32_FADD: case MI_RV32_FSUB: case MI_RV32_FMUL:
        case MI_RV32_FCVT_S_D: case MI_RV32_FCVT_D_S:
        case MI_RV32_FCVT_F_W: case MI_RV32_FCVT_F_WU:
        case MI_RV32_FCVT_W_F:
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

/* =========================================================================
 * 3. MIPS32 (O32) & MIPS64 (N64) Analyzer
 * ========================================================================= */

static uint64_t sched_mips_reg_bits(MPReg r, uint8_t width, bool is_64) {
    if (mips_is_fp_preg(r)) {
        uint32_t f = mips_reg_num(r) & 31u;
        uint64_t m = UINT64_C(1) << (32u + f);
        if (!is_64 && width == 8u && f + 1u < 32u) {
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
        case MI_RV32_LD: case MI_RV32_FLD:
            if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            if (ins->aux_width > 0u && ins->aux_width < ins->width) return false; /* unaligned */
            nd->is_load = true;
            nd->lat = (ins->op == MI_RV32_FLD || is_64) ? 3u : 2u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = ins->width ? ins->width : (is_64 ? 8u : 4u);
            if (nd->mem_off < -32768 || nd->mem_off > 32767 ||
                (!is_64 && ins->op == MI_RV32_FLD && nd->mem_w == 8u && nd->mem_off > 32763)) {
                nd->def_mask |= at_mask;
            }
            break;
        case MI_RV32_ST: case MI_RV32_FST:
            if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            if (ins->aux_width > 0u && ins->aux_width < ins->width) return false; /* unaligned */
            nd->is_store = true;
            nd->lat = 1u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = ins->width ? ins->width : (is_64 ? 8u : 4u);
            if (nd->mem_off < -32768 || nd->mem_off > 32767 ||
                (!is_64 && ins->op == MI_RV32_FST && nd->mem_w == 8u && nd->mem_off > 32763)) {
                nd->def_mask |= at_mask;
            }
            break;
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

    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind != MOP_PREG) continue;
        MPReg r = ins->ops[k].u.preg;
        if (r == MIPS_ZERO) continue;
        if ((r == MIPS_SP || r == MIPS_AT) && ins->ops[k].is_def) return false;
        if (r >= 64u) return false;
        uint8_t w = ins->width;
        if (ins->op == MI_RV32_FCVT_S_D) {
            w = (k == 0u) ? 4u : 8u;
        } else if (ins->op == MI_RV32_FCVT_D_S) {
            w = (k == 0u) ? 8u : 4u;
        } else if ((ins->op == MI_RV32_FMV_W_X || ins->op == MI_RV32_FMV_X_W) && !is_64) {
            w = 4u;
        }
        uint64_t b = sched_mips_reg_bits(r, w, is_64);
        if (ins->ops[k].is_def) nd->def_mask |= b;
        if (ins->ops[k].is_use) nd->use_mask |= b;
    }
    return true;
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
        case MI_PPC_LD: case MI_PPC_FLD:
            if (ins->aux_id != 0u || ins->op_count < 3u || ins->ops[1].kind != MOP_PREG) {
                return false; /* aux_id==2 is update-form lwzu */
            }
            nd->is_load = true;
            nd->lat = (ins->op == MI_PPC_FLD) ? 4u : 3u;
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t disp = ins->ops[2].u.imm;
                if (disp < -32768 || disp > 32767) return false;
                nd->has_mem_addr = true;
                nd->mem_base = ins->ops[1].u.preg;
                nd->mem_off  = disp;
                nd->mem_w    = ins->width ? ins->width : (is_64 ? 8u : 4u);
            } else if (ins->ops[2].kind != MOP_PREG) {
                return false;
            }
            break;
        case MI_PPC_ST: case MI_PPC_FST:
            if (ins->aux_id != 0u || ins->op_count < 3u || ins->ops[1].kind != MOP_PREG) {
                return false; /* aux_id==2 is update-form stwu */
            }
            nd->is_store = true;
            nd->lat = 1u;
            if (ins->ops[2].kind == MOP_IMM) {
                int64_t disp = ins->ops[2].u.imm;
                if (disp < -32768 || disp > 32767) return false;
                nd->has_mem_addr = true;
                nd->mem_base = ins->ops[1].u.preg;
                nd->mem_off  = disp;
                nd->mem_w    = ins->width ? ins->width : (is_64 ? 8u : 4u);
            } else if (ins->ops[2].kind != MOP_PREG) {
                return false;
            }
            break;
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

    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind != MOP_PREG) continue;
        MPReg r = ins->ops[k].u.preg;
        if ((r == PPC_SP || r == PPC_R0 || r == PPC_R2) && ins->ops[k].is_def) return false;
        if (r >= 64u) return false;
        uint64_t b = UINT64_C(1) << r;
        if (ins->ops[k].is_def) nd->def_mask |= b;
        if (ins->ops[k].is_use) nd->use_mask |= b;
    }
    return true;
}

/* =========================================================================
 * 5. SPARCv8 (32-bit) & SPARCv9 (64-bit) Analyzer
 * ========================================================================= */

static uint64_t sched_sparc_reg_bits(MPReg r, uint8_t width) {
    if (r == SPARC_G0 || r >= 64u) return 0u;
    uint64_t m = UINT64_C(1) << r;
    if (r >= 32u && width == 8u && r + 1u < 64u) {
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
        case MI_T2_LD: case MI_T2_VLD:
            if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            if (ins->aux_width > 0u && ins->aux_width < ins->width) return false; /* unaligned */
            nd->is_load = true;
            nd->lat = (ins->op == MI_T2_VLD || is_64) ? 3u : 2u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = ins->width ? ins->width : (is_64 ? 8u : 4u);
            if (nd->mem_off < -4096 || nd->mem_off > 4095 ||
                (!is_64 && ins->op == MI_T2_VLD && nd->mem_w == 8u && nd->mem_off > 4091)) {
                nd->def_mask |= gtmp;
            }
            break;
        case MI_T2_ST: case MI_T2_VST:
            if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            if (ins->aux_width > 0u && ins->aux_width < ins->width) return false; /* unaligned */
            nd->is_store = true;
            nd->lat = 1u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = ins->width ? ins->width : (is_64 ? 8u : 4u);
            if (nd->mem_off < -4096 || nd->mem_off > 4095 ||
                (!is_64 && ins->op == MI_T2_VST && nd->mem_w == 8u && nd->mem_off > 4091)) {
                nd->def_mask |= gtmp;
            }
            break;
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

    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind != MOP_PREG) continue;
        MPReg r = ins->ops[k].u.preg;
        if (r == SPARC_G0) continue;
        if ((r == SPARC_SP || r == SPARC_FP_REG || r == SPARC_O7 || r == SPARC_I7) &&
            ins->ops[k].is_def) {
            return false;
        }
        if (r >= 64u) return false;
        uint8_t w = ins->width;
        if (ins->op == MI_T2_FCVT_F2F && k == 1u) {
            w = (ins->width == 8u) ? 4u : 8u;
        }
        uint64_t b = sched_sparc_reg_bits(r, w);
        if (ins->ops[k].is_def) nd->def_mask |= b;
        if (ins->ops[k].is_use) nd->use_mask |= b;
    }
    return true;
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
        case MI_T2_LD: case MI_T2_VLD:
            if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            nd->is_load = true;
            nd->lat = 3u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = ins->width ? ins->width : 8u;
            if (nd->mem_off < -524288 || nd->mem_off > 524287) nd->def_mask |= r1_mask;
            break;
        case MI_T2_LD_IDX:
            if (ins->op_count < 4u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_PREG) {
                return false;
            }
            nd->is_load = true;
            nd->lat = 3u;
            break;
        case MI_T2_ST: case MI_T2_VST:
            if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            nd->is_store = true;
            nd->lat = 1u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = ins->width ? ins->width : 8u;
            if (nd->mem_off < -524288 || nd->mem_off > 524287) nd->def_mask |= r1_mask;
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

    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind != MOP_PREG) continue;
        MPReg r = ins->ops[k].u.preg;
        if ((r == S390_SP || r == S390_R0 || r == S390_R1) && ins->ops[k].is_def) return false;
        if (r >= 64u) return false;
        uint64_t b = UINT64_C(1) << r;
        if (ins->ops[k].is_def) nd->def_mask |= b;
        if (ins->ops[k].is_use) nd->use_mask |= b;
    }
    return true;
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
        case MI_RV32_LD: {
            if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            nd->is_load = true;
            nd->lat = 2u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = ins->width ? ins->width : 4u;
            bool fits = (nd->mem_off >= 0) &&
                        ((nd->mem_w == 4u && nd->mem_off <= 1020 && (nd->mem_off & 3) == 0) ||
                         (nd->mem_w == 2u && nd->mem_off <= 510  && (nd->mem_off & 1) == 0) ||
                         (nd->mem_w == 1u && nd->mem_off <= 255));
            if (!fits) nd->def_mask |= a8_mask;
            break;
        }
        case MI_RV32_ST: {
            if (ins->op_count < 3u || ins->ops[1].kind != MOP_PREG || ins->ops[2].kind != MOP_IMM) {
                return false;
            }
            nd->is_store = true;
            nd->lat = 1u;
            nd->has_mem_addr = true;
            nd->mem_base = ins->ops[1].u.preg;
            nd->mem_off  = ins->ops[2].u.imm;
            nd->mem_w    = ins->width ? ins->width : 4u;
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

    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind != MOP_PREG) continue;
        MPReg r = ins->ops[k].u.preg;
        /* NOTE: a0 is XT_RA (return address), NOT a zero register! */
        if ((r == XT_SP || r == XT_ASM_TMP) && ins->ops[k].is_def) return false;
        if (r >= 16u) return false;
        uint64_t b = UINT64_C(1) << r;
        if (ins->ops[k].is_def) nd->def_mask |= b;
        if (ins->ops[k].is_use) nd->use_mask |= b;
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
    { PIR_ARCH_THUMB2,      sched_analyze_t2,     true,
      T2_RENAME_CAND_MASK, T2_RENAME_CAND_MASK, T2_CALL_ARG_MASK, T2_RET_MASK, T2_CALL_CLOB_MASK,
      UINT64_C(0xFFFF), T2_NO_RENAME_MASK },
    { PIR_ARCH_ARM32,       sched_analyze_t2,     false,
      T2_RENAME_CAND_MASK, 0u, T2_CALL_ARG_MASK, T2_RET_MASK, T2_CALL_CLOB_MASK,
      UINT64_C(0xFFFF), T2_NO_RENAME_MASK },
    { PIR_ARCH_RV32,        sched_analyze_rv,     false,
      RV_RENAME_CAND_MASK, RV_PRIME_RENAME_MASK, RV_CALL_ARG_MASK, RV_RET_MASK, RV_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), RV_NO_RENAME_MASK },
    { PIR_ARCH_RV32EC,      sched_analyze_rv,     false,
      RV32EC_RENAME_CAND_MASK, RV_PRIME_RENAME_MASK, RV32EC_CALL_ARG_MASK, RV_RET_MASK, RV32EC_CALL_CLOB_MASK,
      UINT64_C(0xFFFF), RV_NO_RENAME_MASK },
    { PIR_ARCH_RV64,        sched_analyze_rv,     false,
      RV_RENAME_CAND_MASK, RV_PRIME_RENAME_MASK, RV_CALL_ARG_MASK, RV_RET_MASK, RV_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), RV_NO_RENAME_MASK },
    { PIR_ARCH_LOONGARCH64, sched_analyze_rv,     false,
      RV_RENAME_CAND_MASK, 0u, RV_CALL_ARG_MASK, RV_RET_MASK, RV_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), RV_NO_RENAME_MASK },
    { PIR_ARCH_MIPS32,      sched_analyze_mips,   false,
      MIPS_RENAME_CAND_MASK, 0u, MIPS32_CALL_ARG_MASK, MIPS_RET_MASK, MIPS_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), MIPS_NO_RENAME_MASK },
    { PIR_ARCH_MIPS64,      sched_analyze_mips,   false,
      MIPS_RENAME_CAND_MASK, 0u, MIPS64_CALL_ARG_MASK, MIPS_RET_MASK, MIPS_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), MIPS_NO_RENAME_MASK },
    { PIR_ARCH_PPC32,       sched_analyze_ppc,    false,
      PPC_RENAME_CAND_MASK, 0u, PPC_CALL_ARG_MASK, PPC_RET_MASK, PPC_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), PPC_NO_RENAME_MASK },
    { PIR_ARCH_PPC64,       sched_analyze_ppc,    false,
      PPC_RENAME_CAND_MASK, 0u, PPC_CALL_ARG_MASK, PPC_RET_MASK, PPC_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), PPC_NO_RENAME_MASK },
    { PIR_ARCH_SPARC32,     sched_analyze_sparc,  false,
      SPARC_RENAME_CAND_MASK, 0u, SPARC_CALL_ARG_MASK, SPARC_RET_MASK, SPARC_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), SPARC_NO_RENAME_MASK },
    { PIR_ARCH_SPARC64,     sched_analyze_sparc,  false,
      SPARC_RENAME_CAND_MASK, 0u, SPARC_CALL_ARG_MASK, SPARC_RET_MASK, SPARC_CALL_CLOB_MASK,
      UINT64_C(0xFFFFFFFF), SPARC_NO_RENAME_MASK },
    { PIR_ARCH_S390X,       sched_analyze_s390x,  false,
      S390_RENAME_CAND_MASK, 0u, S390_CALL_ARG_MASK, S390_RET_MASK, S390_CALL_CLOB_MASK,
      UINT64_C(0xFFFF), S390_NO_RENAME_MASK },
    { PIR_ARCH_XTENSA,      sched_analyze_xtensa, false,
      XT_RENAME_CAND_MASK, 0u, XT_CALL_ARG_MASK, XT_RET_MASK, XT_CALL_CLOB_MASK,
      UINT64_C(0xFFFF), XT_NO_RENAME_MASK },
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

/* Conservative single-instruction backward GP liveness step over rename_gp_mask. */
static uint64_t sched_step_gp_live_back(const MInst *ins, const PirTargetSpec *target,
                                        const SchedArchDesc *desc, uint64_t live) {
    uint64_t use = 0u, def = 0u;
    SchedNode nd;
    if (desc->analyze(ins, target, &nd)) {
        use = nd.use_mask & desc->rename_gp_mask;
        def = nd.def_mask & desc->rename_gp_mask;
    } else {
        for (uint8_t m = 0u; m < ins->op_count; ++m) {
            if (ins->ops[m].kind != MOP_PREG) continue;
            MPReg r = ins->ops[m].u.preg;
            if (r >= 64u) continue;
            uint64_t bbit = UINT64_C(1) << r;
            if ((bbit & desc->rename_gp_mask) == 0u) continue;
            if (ins->ops[m].is_use) use |= bbit;
        }
        if (ins->is_call) {
            def |= desc->call_clobber_gp_mask & desc->rename_gp_mask;
            use |= desc->call_arg_gp_mask & desc->rename_gp_mask;
        }
    }
    return (live & ~def) | use;
}

/* Compute conservative live-out GP mask for block b directly from its post-frame
 * instructions (MOP_BLOCK / MOP_JTABLE targets, RET exits, and fallthrough) so
 * liveness remains 100% exact even after shrink-wrapping shifts block indices
 * without rewriting MBlock::succs. */
static uint64_t sched_block_live_out(const MFunc *mf, const SchedArchDesc *desc,
                                     uint32_t b, const uint64_t *live_in) {
    uint32_t nb = mf->blocks.len;
    const MBlock *blk = &mf->blocks.data[b];
    uint64_t lo = 0u;
    MOpcode last_op = MI_NOP;
    bool has_ret = false;

    for (uint32_t k = 0u; k < blk->insts.len; ++k) {
        const MInst *ins = &blk->insts.data[k];
        if (ins->op == MI_NOP) continue;
        last_op = ins->op;
        if (ins->op == MI_RV32_RET || ins->op == MI_PPC_RET || ins->op == MI_T2_RET) {
            has_ret = true;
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
    }

    if (has_ret) {
        lo |= (desc->ret_gp_mask & desc->rename_gp_mask);
    }

    bool no_fallthrough = (last_op == MI_RV32_J || last_op == MI_RV32_RET ||
                           last_op == MI_RV32_UNIMP || last_op == MI_RV32_SWITCH_TBL ||
                           last_op == MI_PPC_B || last_op == MI_PPC_RET ||
                           last_op == MI_PPC_TRAP || last_op == MI_PPC_SWITCH_TBL ||
                           last_op == MI_T2_B || last_op == MI_T2_RET ||
                           last_op == MI_T2_TRAP || last_op == MI_T2_SWITCH_TBL);
    if (!no_fallthrough && b + 1u < nb) {
        lo |= live_in[b + 1u];
    }
    return lo;
}

/* Exact conservative backward dataflow for GP liveness across MFunc blocks.
 * Fills out_live_out[b] for every block b in [0, mf->blocks.len). */
static void sched_compute_gp_liveness(const MFunc *mf, const SchedArchDesc *desc,
                                      uint64_t *out_live_out) {
    uint32_t nb = mf->blocks.len;
    if (nb == 0u) return;

    uint64_t *blk_use = (uint64_t *)calloc(nb, sizeof(uint64_t));
    uint64_t *blk_def = (uint64_t *)calloc(nb, sizeof(uint64_t));
    uint64_t *live_in = (uint64_t *)calloc(nb, sizeof(uint64_t));
    if (!blk_use || !blk_def || !live_in) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint64_t gen = 0u, kill = 0u;
        for (uint32_t k = blk->insts.len; k-- > 0u; ) {
            const MInst *ins = &blk->insts.data[k];
            uint64_t u = 0u, d = 0u;
            SchedNode nd;
            if (desc->analyze(ins, mf->target, &nd)) {
                u = nd.use_mask & desc->rename_gp_mask;
                d = nd.def_mask & desc->rename_gp_mask;
            } else {
                for (uint8_t m = 0u; m < ins->op_count; ++m) {
                    if (ins->ops[m].kind != MOP_PREG) continue;
                    MPReg r = ins->ops[m].u.preg;
                    if (r >= 64u) continue;
                    uint64_t bbit = UINT64_C(1) << r;
                    if ((bbit & desc->rename_gp_mask) == 0u) continue;
                    if (ins->ops[m].is_use) u |= bbit;
                }
                if (ins->is_call) {
                    d |= desc->call_clobber_gp_mask & desc->rename_gp_mask;
                    u |= desc->call_arg_gp_mask & desc->rename_gp_mask;
                }
            }
            gen  = (gen & ~d) | u;
            kill = (kill | d) & ~u;
        }
        blk_use[b] = gen;
        blk_def[b] = kill;
        out_live_out[b] = 0u;
        live_in[b]      = blk_use[b];
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t b = nb; b-- > 0u; ) {
            uint64_t lo = sched_block_live_out(mf, desc, b, live_in);
            uint64_t li = blk_use[b] | (lo & ~blk_def[b]);
            if (lo != out_live_out[b] || li != live_in[b]) {
                out_live_out[b] = lo;
                live_in[b]      = li;
                changed = true;
            }
        }
    }

    free(blk_use);
    free(blk_def);
    free(live_in);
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

void pir_sched_run(MFunc *mf) {
    if (!mf || !mf->target) return;
    const SchedArchDesc *desc = sched_find_desc(mf->target->arch);
    if (!desc) return;

    uint32_t nb = mf->blocks.len;
    if (nb == 0u) return;

    uint64_t *live_out = NULL;
    if (desc->rename_cand_mask != 0u) {
        live_out = (uint64_t *)calloc(nb, sizeof(uint64_t));
        if (!live_out) abort();
        sched_compute_gp_liveness(mf, desc, live_out);
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        uint32_t ninst = blk->insts.len;
        if (ninst < 3u) continue;

        uint32_t i = 0u;
        while (i < ninst) {
            SchedNode nodes[SCHED_MAX_REGION];
            uint32_t rlen = 0u;
            while (i + rlen < ninst && rlen < SCHED_MAX_REGION) {
                const MInst *ins = &blk->insts.data[i + rlen];
                if (!desc->analyze(ins, mf->target, &nodes[rlen])) break;
                rlen++;
            }
            if (rlen >= 3u) {
                if (live_out) {
                    uint64_t live_after = live_out[b];
                    for (uint32_t k = ninst; k-- > i + rlen; ) {
                        live_after = sched_step_gp_live_back(&blk->insts.data[k],
                                                             mf->target, desc, live_after);
                    }
                    sched_rename_anti_deps(&blk->insts.data[i], nodes, rlen,
                                           desc, mf->target, live_after);
                }
                sched_region(&blk->insts.data[i], nodes, rlen, desc->cluster_mem);
            }
            i += (rlen > 0u) ? rlen : 1u;
        }
    }

    free(live_out);
}
