/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_SPARC_COMMON_H
#define PIR_SPARC_COMMON_H

/*
 * Shared intra-backend SPARC32 (SPARCv8) + SPARC64 (SPARCv9) helpers
 * (SSOT across frame, asm, and encode):
 * register read/write bitmasks, memory-op and barrier predicates,
 * single-instruction delay-slot eligibility, indexed-memory pair matching,
 * delay-slot / indexed-mem block pre-scanner, and branch-relax word estimator.
 */

#include "backend/mir.h"

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#define SPARC32_CONV_OFF (-8)
#define SPARC64_CONV_OFF 2039 /* %fp + 2047 - 8 */

static inline bool sparc_fits_simm11(int64_t v) {
    return v >= -1024 && v <= 1023;
}

static inline bool sparc_fits_simm13(int64_t v) {
    return v >= -4096 && v <= 4095;
}

static inline int64_t sparc_imm_for_mode(int64_t v, bool is_64) {
    return is_64 ? v : (int64_t)(int32_t)(uint32_t)v;
}

static inline uint64_t sparc_preg_bits(MPReg p, uint8_t width) {
    if (p == SPARC_G0 || p >= 64u) return 0u;
    uint64_t m = UINT64_C(1) << p;
    if (p >= 32u && width == 8u && p + 1u < 64u) {
        m |= UINT64_C(1) << (p + 1u);
    }
    return m;
}

static inline void sparc_inst_rw_masks(const MInst *ins, bool is_64,
                                       uint64_t *out_rd, uint64_t *out_wr) {
    uint64_t rd = 0u, wr = 0u;
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG) {
            uint8_t w = ins->width;
            if (ins->op == MI_T2_FCVT_F2F && k == 1u) {
                w = (ins->width == 8u) ? 4u : 8u;
            } else if (ins->op == MI_T2_FCVT_F2I && k == 1u) {
                w = ins->aux_width ? ins->aux_width : 8u;
            } else if ((ins->op == MI_T2_VMOV_G2D || ins->op == MI_T2_VMOV_D2G) &&
                       ins->ops[k].u.preg >= 32u) {
                w = 8u;
            }
            uint64_t bits = sparc_preg_bits(ins->ops[k].u.preg, w);
            if (ins->ops[k].is_use) rd |= bits;
            if (ins->ops[k].is_def) wr |= bits;
        }
    }
    /* Track implicit %g1..%g4 / %f26..%f31 / %sp / %fp / %o7 / %i7 usage across macros. */
    switch ((unsigned)ins->op) {
        case MI_T2_DIV:        case MI_T2_MUL_WIDE:   case MI_T2_ATOMIC_RMW:
        case MI_T2_ATOMIC_CAS: case MI_T2_SWITCH_TBL: case MI_T2_LOAD_IMM_FP:
        case MI_T2_PUSH:       case MI_T2_SYM_ADDR:   case MI_T2_CMP_SELECT:
        case MI_T2_CMPI_SET:   case MI_T2_BCI:
            wr |= (UINT64_C(0xF) << 1u);
            break;
        case MI_T2_LI:
            if (is_64) {
                uint64_t val = (uint64_t)ins->ops[1].u.imm;
                int64_t  sv  = (int64_t)val;
                if (!(sparc_fits_simm13(sv) || val <= 0xFFFFFFFFu ||
                      (sv >= -0x80000000LL && sv < 0))) {
                    wr |= (UINT64_C(0xF) << 1u);
                }
            }
            break;
        case MI_T2_ADJ_SP:
            rd |= (UINT64_C(1) << SPARC_SP);
            wr |= (UINT64_C(1) << SPARC_SP) | (UINT64_C(0xF) << 1u);
            break;
        case MI_VA_START:
            rd |= (UINT64_C(1) << SPARC_FP_REG);
            wr |= (UINT64_C(0xF) << 1u);
            break;
        case MI_T2_VMOV_G2S: case MI_T2_VMOV_S2G:
        case MI_T2_VMOV_G2D: case MI_T2_VMOV_D2G:
            rd |= (UINT64_C(1) << SPARC_FP_REG);
            break;
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
            rd |= (UINT64_C(1) << SPARC_FP_REG);
            wr |= (UINT64_C(0xF) << 1u) | (is_64 ? (UINT64_C(0xF) << 60u) : (UINT64_C(0x3F) << 58u));
            break;
        case MI_T2_ADDI: case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI:
        case MI_T2_SUB:  case MI_T2_MUL:
            if (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                !sparc_fits_simm13(sparc_imm_for_mode(ins->ops[2].u.imm, is_64))) {
                wr |= (UINT64_C(0xF) << 1u);
            }
            break;
        case MI_T2_LD: case MI_T2_ST: case MI_T2_VLD: case MI_T2_VST: {
            bool is_fp     = (ins->op == MI_T2_VLD || ins->op == MI_T2_VST);
            bool unaligned = (!is_64 && is_fp)
                           ? (ins->aux_width > 0u && ins->aux_width < 4u)
                           : (ins->aux_width > 0u && ins->aux_width < ins->width);
            bool bad_disp  = (ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM &&
                              (!sparc_fits_simm13(ins->ops[2].u.imm) ||
                               (!is_64 && is_fp && ins->width == 8u &&
                                !sparc_fits_simm13(ins->ops[2].u.imm + 4))));
            if (unaligned || bad_disp) {
                wr |= (UINT64_C(0xF) << 1u);
            }
            break;
        }
        case MI_T2_LD_IDX: case MI_T2_ST_IDX:
            if (!is_64 && ins->width == 8u &&
                (ins->aux_id == 1u || ins->ops[0].u.preg >= 32u)) {
                wr |= (UINT64_C(0xF) << 1u);
            }
            break;
        case MI_T2_CALL: case MI_T2_CALL_IND:
            wr |= (UINT64_C(0xF) << 1u) | (UINT64_C(1) << SPARC_O7);
            break;
        case MI_T2_RET:
            rd |= (UINT64_C(1) << SPARC_I7) | (UINT64_C(1) << SPARC_FP_REG);
            break;
        default:
            break;
    }
    *out_rd = rd;
    *out_wr = wr;
}

static inline bool sparc_is_mem_op(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_T2_LD:       case MI_T2_ST:       case MI_T2_VLD:      case MI_T2_VST:
        case MI_T2_LD_IDX:   case MI_T2_ST_IDX:
        case MI_T2_ATOMIC_LD:  case MI_T2_ATOMIC_ST:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
        case MI_T2_VMOV_G2S: case MI_T2_VMOV_S2G:
        case MI_T2_VMOV_G2D: case MI_T2_VMOV_D2G:
        case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
        case MI_T2_LOAD_IMM_FP:
        case MI_T2_DMB:      case MI_VA_START:
            return true;
        default:
            return false;
    }
}

static inline bool sparc_is_barrier(const MInst *ins) {
    if (ins->is_call) return true;
    switch ((unsigned)ins->op) {
        case MI_T2_B:          case MI_T2_BC:         case MI_T2_BCI:
        case MI_T2_FBC:        case MI_T2_BR_Z:       case MI_T2_BR_NZ:
        case MI_T2_CALL:       case MI_T2_CALL_IND:   case MI_T2_RET:
        case MI_T2_TRAP:       case MI_T2_PUSH:       case MI_T2_ADJ_SP:
        case MI_T2_SWITCH_TBL: case MI_T2_DMB:        case MI_VA_START:
        case MI_T2_ATOMIC_LD:  case MI_T2_ATOMIC_ST:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
        case MI_T2_CMP_SET:    case MI_T2_CMPI_SET:   case MI_T2_FCMP_SET:
        case MI_T2_SELECT:     case MI_T2_CMP_SELECT: case MI_T2_FSELECT:
        case MI_T2_DIV:        case MI_T2_MUL_WIDE:
        case MI_T2_FCVT_I2F:   case MI_T2_FCVT_F2I:
            return true;
        default:
            return false;
    }
}

/* Returns true iff `ins` emits EXACTLY 1 SPARC instruction and does NOT modify CC or %g1..%g4. */
static inline bool sparc_is_single_ds_insn(const MInst *ins, bool is_64) {
    switch ((unsigned)ins->op) {
        case MI_T2_MOV:
            return ins->op_count >= 2u && ins->ops[0].kind == MOP_PREG &&
                   ins->ops[1].kind == MOP_PREG && ins->ops[0].u.preg != ins->ops[1].u.preg;
        case MI_T2_LI: {
            if (ins->op_count < 2u || ins->ops[0].kind != MOP_PREG) return false;
            if (is_64) {
                uint64_t val = (uint64_t)ins->ops[1].u.imm;
                return sparc_fits_simm13((int64_t)val) ||
                       (val <= 0xFFFFFFFFu && (val & 0x3FFu) == 0u);
            }
            uint32_t u = (uint32_t)ins->ops[1].u.imm;
            int32_t sv = (int32_t)u;
            return (sv >= -4096 && sv <= 4095) || ((u & 0x3FFu) == 0u);
        }
        case MI_T2_ADD:  case MI_T2_AND:  case MI_T2_OR:   case MI_T2_XOR:  case MI_T2_NEG:
        case MI_T2_SHL:  case MI_T2_LSR:  case MI_T2_ASR:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
            return true;
        case MI_T2_ADDI: {
            int64_t imm = sparc_imm_for_mode(ins->ops[2].u.imm, is_64);
            if (imm == 0) {
                return ins->ops[0].u.preg != ins->ops[1].u.preg;
            }
            return sparc_fits_simm13(imm);
        }
        case MI_T2_SUB:
        case MI_T2_MUL:
            return (ins->ops[2].kind == MOP_IMM)
                 ? sparc_fits_simm13(sparc_imm_for_mode(ins->ops[2].u.imm, is_64))
                 : true;
        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI:
            return sparc_fits_simm13(sparc_imm_for_mode(ins->ops[2].u.imm, is_64));
        case MI_T2_EXT:
            if (is_64) {
                if (ins->width == 4u) return true;
                if (!ins->is_signed && ins->width == 1u) return true;
                if (ins->width == 8u) return ins->ops[0].u.preg != ins->ops[1].u.preg;
                return false;
            }
            return (ins->width == 1u && !ins->is_signed);
        case MI_T2_LD:
        case MI_T2_ST: {
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            return !unaligned && sparc_fits_simm13(ins->ops[2].u.imm);
        }
        case MI_T2_VLD:
        case MI_T2_VST: {
            if (!is_64) return false;
            bool unaligned = (ins->aux_width > 0u && ins->aux_width < ins->width);
            return !unaligned && sparc_fits_simm13(ins->ops[2].u.imm);
        }
        case MI_T2_LD_IDX:
        case MI_T2_ST_IDX:
            return is_64 || !(ins->width == 8u && (ins->aux_id == 1u || ins->ops[0].u.preg >= 32u));
        case MI_T2_VMOV_F:
            if (!is_64) return false;
            return ins->op_count >= 2u && ins->ops[0].kind == MOP_PREG &&
                   ins->ops[1].kind == MOP_PREG && ins->ops[0].u.preg != ins->ops[1].u.preg;
        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FDIV:
        case MI_T2_FSQRT: case MI_T2_FCVT_F2F:
            return true;
        case MI_T2_FNEG:
            return is_64;
        case MI_T2_FABS:
            return is_64 || ins->width == 4u || ins->ops[0].u.preg == ins->ops[1].u.preg;
        default:
            return false;
    }
}

static inline bool sparc_reg_dead_after(const MBlock *mb, uint32_t start_idx,
                                        MPReg reg, bool is_64) {
    if (reg >= 32u || reg <= 4u || reg == SPARC_SP || reg == SPARC_FP_REG ||
        reg == SPARC_O7 || reg == SPARC_I7) {
        return false;
    }
    uint64_t rbit = sparc_preg_bits(reg, is_64 ? 8u : 4u);
    for (uint32_t k = start_idx; k < mb->insts.len; ++k) {
        const MInst *ins = &mb->insts.data[k];
        if (ins->op == MI_NOP) continue;
        uint64_t rd = 0u, wr = 0u;
        sparc_inst_rw_masks(ins, is_64, &rd, &wr);
        if ((rd & rbit) != 0u) return false;
        if (ins->is_call || ins->op == MI_T2_RET || ins->op == MI_T2_TRAP ||
            ins->op == MI_T2_B || ins->op == MI_T2_BC || ins->op == MI_T2_BCI ||
            ins->op == MI_T2_FBC || ins->op == MI_T2_BR_Z || ins->op == MI_T2_BR_NZ ||
            ins->op == MI_T2_SWITCH_TBL || ins->op == MI_VA_START ||
            ins->op == MI_T2_PUSH || ins->op == MI_T2_ADJ_SP) {
            return false;
        }
        if ((wr & rbit) != 0u) return true;
    }
    return false;
}

static inline bool sparc_is_idx_mem_pair(const MBlock *mb, uint32_t add_idx, bool is_64) {
    const MInst *a   = &mb->insts.data[add_idx];
    const MInst *mem = &mb->insts.data[add_idx + 1u];
    if (a->op != MI_T2_ADD || a->op_count < 3u) return false;
    if (is_64) {
        if (mem->op != MI_T2_LD && mem->op != MI_T2_ST &&
            mem->op != MI_T2_VLD && mem->op != MI_T2_VST) {
            return false;
        }
    } else if (mem->op != MI_T2_LD) {
        return false;
    }
    if (mem->op_count < 3u) return false;
    if (a->ops[0].kind != MOP_PREG || a->ops[1].kind != MOP_PREG || a->ops[2].kind != MOP_PREG) {
        return false;
    }
    if (mem->ops[0].kind != MOP_PREG || mem->ops[1].kind != MOP_PREG || mem->ops[2].kind != MOP_IMM) {
        return false;
    }
    bool unaligned = (mem->aux_width > 0u && mem->aux_width < mem->width);
    if (unaligned || mem->ops[2].u.imm != 0) return false;
    MPReg tmp = a->ops[0].u.preg;
    if (tmp == SPARC_G0 || tmp >= 32u || a->ops[1].u.preg >= 32u || a->ops[2].u.preg >= 32u) {
        return false;
    }
    if (mem->ops[1].u.preg != tmp) return false;
    if (mem->op == MI_T2_ST && mem->ops[0].u.preg == tmp) return false;
    if (mem->op == MI_T2_LD && mem->ops[0].u.preg == tmp) return true;
    return is_64 && sparc_reg_dead_after(mb, add_idx + 2u, tmp, true);
}

/* Pre-scan a block into caller-provided function-scoped scratch arrays for indexed
 * memory pair fusion and up-to-3-slot backward branch/call delay-slot filling. */
static inline void sparc_plan_block_opt(const MBlock *mb, bool is_64, bool need_branch_relax,
                                        const uint32_t *blk_redir, uint32_t next_live,
                                        int32_t *ds_idx, uint8_t *ds_consumed,
                                        uint8_t *idx_mem_src, uint8_t *idx_mem_dst) {
    uint32_t n = mb->insts.len;
    for (uint32_t j = 0u; j < n; ++j) ds_idx[j] = -1;
    memset(ds_consumed, 0, (size_t)n * sizeof(uint8_t));
    memset(idx_mem_src, 0, (size_t)n * sizeof(uint8_t));
    memset(idx_mem_dst, 0, (size_t)n * sizeof(uint8_t));

    for (uint32_t j = 0u; j + 1u < n; ++j) {
        if (sparc_is_idx_mem_pair(mb, j, is_64)) {
            idx_mem_src[j]      = 1u;
            idx_mem_dst[j + 1u] = 1u;
            j++;
        }
    }

    for (uint32_t j = 0u; j < n; ++j) {
        const MInst *ins = &mb->insts.data[j];
        if (j == n - 1u && ins->op == MI_T2_B &&
            (blk_redir ? blk_redir[ins->ops[0].u.block_id] : ins->ops[0].u.block_id) == next_live) {
            continue; /* Fallthrough elided */
        }
        bool is_br = (ins->op == MI_T2_B) ||
                     (!need_branch_relax &&
                      (ins->op == MI_T2_BC || (is_64 && ins->op == MI_T2_FBC) ||
                       ins->op == MI_T2_BR_Z || ins->op == MI_T2_BR_NZ ||
                       (ins->op == MI_T2_BCI &&
                        sparc_fits_simm13(sparc_imm_for_mode(ins->ops[1].u.imm, is_64)))));
        bool is_cl = ((ins->op == MI_T2_CALL || ins->op == MI_T2_CALL_IND) && ins->aux_id == 0u);
        if (!is_br && !is_cl) continue;

        uint64_t br_rd = 0u, br_wr = 0u;
        sparc_inst_rw_masks(ins, is_64, &br_rd, &br_wr);
        if (is_cl) {
            br_rd |= (UINT64_C(1) << SPARC_O7);
            br_wr |= (UINT64_C(1) << SPARC_O7);
        }

        for (uint32_t dist = 1u; dist <= 3u && j >= dist; ++dist) {
            uint32_t ci = j - dist;
            if (ds_consumed[ci] || idx_mem_src[ci] || idx_mem_dst[ci]) continue;
            const MInst *cand = &mb->insts.data[ci];
            if (cand->op == MI_NOP) continue;
            if (sparc_is_barrier(cand)) break;
            if (!sparc_is_single_ds_insn(cand, is_64)) continue;
            uint64_t crd = 0u, cwr = 0u;
            sparc_inst_rw_masks(cand, is_64, &crd, &cwr);
            if ((cwr & (UINT64_C(1) << SPARC_SP)) != 0u) continue;
            if ((cwr & (UINT64_C(1) << SPARC_FP_REG)) != 0u) continue;
            if ((cwr & (UINT64_C(0xF) << 1u)) != 0u) continue;
            if ((crd & (UINT64_C(0xF) << 1u)) != 0u) continue;
            if ((cwr & br_rd) != 0u) continue;
            if (is_cl && ((crd & (UINT64_C(1) << SPARC_O7)) != 0u ||
                          (cwr & (UINT64_C(1) << SPARC_O7)) != 0u)) continue;

            bool dep_ok = true;
            bool cand_mem = sparc_is_mem_op(cand);
            for (uint32_t m = ci + 1u; m < j; ++m) {
                if (ds_consumed[m]) continue;
                const MInst *mid = &mb->insts.data[m];
                if (mid->op == MI_NOP) continue;
                if (sparc_is_barrier(mid)) { dep_ok = false; break; }
                if (cand_mem && sparc_is_mem_op(mid)) { dep_ok = false; break; }
                uint64_t mrd = 0u, mwr = 0u;
                sparc_inst_rw_masks(mid, is_64, &mrd, &mwr);
                if ((cwr & mrd) != 0u || (crd & mwr) != 0u || (cwr & mwr) != 0u) {
                    dep_ok = false;
                    break;
                }
            }
            if (dep_ok) {
                ds_idx[j] = (int32_t)ci;
                ds_consumed[ci] = 1u;
                break;
            }
        }
    }
}

/* Conservative word count estimate to decide whether SPARCv9 BPcc/FBPfcc (±1 MiB) need relaxation. */
static inline uint32_t sparc64_estimate_words(const MFunc *mf) {
    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            switch ((unsigned)blk->insts.data[j].op) {
                case MI_T2_ATOMIC_RMW: total_words += 44u; break;
                case MI_T2_ATOMIC_CAS: total_words += 48u; break;
                case MI_T2_FCVT_F2I:   total_words += 64u; break;
                case MI_T2_FCVT_I2F:   total_words += 20u; break;
                case MI_T2_LD:
                case MI_T2_ST:
                case MI_T2_VLD:
                case MI_T2_VST:        total_words += 32u; break;
                case MI_T2_ADJ_SP:     total_words += 24u; break;
                case MI_T2_LI:
                case MI_T2_CMP_SELECT: total_words += 16u; break;
                default:               total_words += 8u;  break;
            }
        }
    }
    return total_words;
}

#endif /* PIR_SPARC_COMMON_H */
