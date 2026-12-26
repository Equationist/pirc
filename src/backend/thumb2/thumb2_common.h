/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_THUMB2_COMMON_H
#define PIR_BACKEND_THUMB2_COMMON_H

/*
 * Shared ARM Thumb-2 (ARMv7-M / ARMv7E-M / ARMv8-M Main) post-RA analysis
 * helpers used identically by both thumb2_asm.c and thumb2_encode.c:
 *   - Modified immediate predicate
 *   - Post-RA GP + VFP liveness analysis
 *   - Post-increment, flag-preservation, CMP_SELECT, and tail-frame predicates
 */

#include "backend/asm_common.h"
#include "backend/mir.h"
#include "backend/thumb2/arm_common.h"

#include <limits.h>
#include <stdlib.h>

static inline bool t2_common_is_lo(MPReg r) {
    return t2_reg_num(r) < 8u;
}

static inline bool t2_common_can_emit_adds_subs_imm32(MPReg dst, MPReg src, int32_t s32) {
    if (dst == T2_SP || src == T2_SP || dst == T2_PC || src == T2_PC) return false;
    if (s32 == 0 || s32 == INT32_MIN) return false;
    if (t2_common_is_lo(dst) && t2_common_is_lo(src) && s32 >= -7 && s32 <= 7) return true;
    if (dst == src && t2_common_is_lo(dst) && s32 >= -255 && s32 <= 255) return true;
    uint32_t mag = (s32 < 0) ? (uint32_t)(-(int64_t)s32) : (uint32_t)s32;
    return t2_is_mod_imm(mag);
}

static inline bool t2_common_op_same(const MOperand *x, const MOperand *y) {
    if (x->kind != y->kind) return false;
    if (x->kind == MOP_PREG) return x->u.preg == y->u.preg;
    if (x->kind == MOP_IMM)  return x->u.imm == y->u.imm;
    return false;
}

static inline bool t2_common_op_is_r11_or_r12(const MOperand *op) {
    return op->kind == MOP_PREG && (op->u.preg == T2_R12 || op->u.preg == T2_R11);
}

static inline bool t2_common_cmp_select_same_cmp(const MInst *a, const MInst *b) {
    if (a->op != MI_T2_CMP_SELECT || b->op != MI_T2_CMP_SELECT) return false;
    if (a->op_count < 5u || b->op_count < 5u) return false;
    if (a->aux_id2 != b->aux_id2) return false;
    if (t2_common_op_same(&a->ops[3], &a->ops[4])) return false;
    if (t2_common_op_same(&b->ops[3], &b->ops[4])) return false;
    MPReg lhs = a->ops[1].u.preg;
    if (lhs != b->ops[1].u.preg) return false;
    if (a->ops[2].kind != b->ops[2].kind) return false;
    if (a->ops[2].kind == MOP_IMM) {
        if (a->ops[2].u.imm != b->ops[2].u.imm) return false;
        uint32_t imm = (uint32_t)a->ops[2].u.imm;
        bool direct = (a->aux_id2 == 1u)
                      ? t2_is_mod_imm(imm)
                      : (t2_is_mod_imm(imm) || (imm != 0u && t2_is_mod_imm(0u - imm)));
        if (!direct) {
            /* Materializing non-mod-imm uses r12/r11 as temp; ensure neither select reads r11/r12. */
            if (t2_common_op_is_r11_or_r12(&a->ops[3]) || t2_common_op_is_r11_or_r12(&a->ops[4]) ||
                t2_common_op_is_r11_or_r12(&b->ops[3]) || t2_common_op_is_r11_or_r12(&b->ops[4])) {
                return false;
            }
        }
    } else if (a->ops[2].kind == MOP_PREG) {
        if (a->ops[2].u.preg != b->ops[2].u.preg) return false;
        if (a->ops[0].u.preg == a->ops[2].u.preg) return false;
    } else {
        return false;
    }
    if (a->ops[0].u.preg == lhs) return false;
    return true;
}

static inline bool t2_common_inst_preserves_flags_and_reg(const MInst *mid, MPReg dst) {
    for (uint8_t k = 0u; k < mid->op_count; ++k) {
        if (mid->ops[k].kind == MOP_PREG && mid->ops[k].is_def && mid->ops[k].u.preg == dst) {
            return false;
        }
    }
    switch ((unsigned)mid->op) {
        case MI_NOP:
        case MI_T2_LD_IDX:
        case MI_T2_ST_IDX:
        case MI_T2_MOV:
        case MI_T2_EXT:
        case MI_T2_MLA:
        case MI_T2_MLS:
        case MI_T2_VMOV_F:
        case MI_T2_VMOV_G2S:
        case MI_T2_VMOV_S2G:
        case MI_T2_VMOV_G2D:
        case MI_T2_VMOV_D2G:
        case MI_T2_FADD:
        case MI_T2_FSUB:
        case MI_T2_FMUL:
        case MI_T2_FDIV:
        case MI_T2_FNEG:
        case MI_T2_FABS:
        case MI_T2_FSQRT:
        case MI_T2_FCVT_F2F:
        case MI_T2_FCVT_I2F:
        case MI_T2_FCVT_F2I:
            return true;
        case MI_T2_BITOP:
            return mid->aux_id == 5u || mid->aux_id == 6u || mid->aux_id == 7u;
        case MI_T2_ADDI: {
            if (mid->aux_id != 0u || mid->op_count < 3u ||
                mid->ops[0].kind != MOP_PREG || mid->ops[1].kind != MOP_PREG ||
                mid->ops[2].kind != MOP_IMM) {
                return false;
            }
            MPReg d = mid->ops[0].u.preg, s = mid->ops[1].u.preg;
            int32_t s32 = (int32_t)mid->ops[2].u.imm;
            if (s32 == 0) return true;
            if (s32 < -4095 || s32 > 4095) return false;
            if (t2_common_is_lo(d) && t2_common_is_lo(s)) {
                if (s32 >= -7 && s32 <= 7) return false;
                if (d == s && s32 >= -255 && s32 <= 255) return false;
            }
            return true;
        }
        case MI_T2_LD:
        case MI_T2_ST:
            return mid->ops[2].kind == MOP_IMM &&
                   mid->ops[2].u.imm >= -255 && mid->ops[2].u.imm <= 4095;
        case MI_T2_VLD:
        case MI_T2_VST:
            return mid->ops[2].kind == MOP_IMM &&
                   mid->ops[2].u.imm >= -1020 && mid->ops[2].u.imm <= 1020 &&
                   (mid->ops[2].u.imm & 3) == 0;
        case MI_T2_MUL: {
            if (mid->aux_id == 1u) return true; /* smmul never sets flags */
            MPReg d = mid->ops[0].u.preg, a = mid->ops[1].u.preg, b = mid->ops[2].u.preg;
            return !(t2_common_is_lo(d) && t2_common_is_lo(a) && t2_common_is_lo(b) && (d == a || d == b));
        }
        case MI_T2_MUL_WIDE:
        case MI_T2_DIV:
            return true;
        case MI_T2_AND:
        case MI_T2_OR:
        case MI_T2_XOR: {
            if (mid->aux_id != 0u && mid->aux_width > 0u) return true; /* 32-bit shifted op */
            MPReg d = mid->ops[0].u.preg, a = mid->ops[1].u.preg, b = mid->ops[2].u.preg;
            return !(t2_common_is_lo(d) && t2_common_is_lo(a) && t2_common_is_lo(b) && (d == a || d == b));
        }
        case MI_T2_ADD:
        case MI_T2_SUB: {
            if (mid->aux_id == 6u || mid->aux_id == 8u) return false; /* ADDC64/SUBC64/OVF sets flags */
            if ((mid->aux_id >= 1u && mid->aux_id <= 4u && mid->aux_width > 0u) ||
                (mid->op == MI_T2_SUB && mid->aux_id == 7u && mid->aux_width > 0u)) {
                return true; /* 32-bit shifted add.w/sub.w/rsb.w */
            }
            MPReg d = mid->ops[0].u.preg, a = mid->ops[1].u.preg, b = mid->ops[2].u.preg;
            return !(t2_common_is_lo(d) && t2_common_is_lo(a) && t2_common_is_lo(b));
        }
        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            uint32_t imm = (uint32_t)mid->ops[2].u.imm;
            if (t2_is_mod_imm(imm)) return true;
            if (mid->op == MI_T2_ANDI && (imm == 0xFFu || imm == 0xFFFFu)) return true;
            return false;
        }
        default:
            return false;
    }
}

/* True iff `mid` does not overwrite `dst` and can be safely re-encoded using a
 * 32-bit Thumb-2 non-flag-setting (`S=0`) instruction so preceding `subs`/`adds`
 * flags survive across `mid` into a zero-branch (Peephole C). */
static inline bool t2_common_can_force_nosetflags_alu(const MInst *mid, MPReg dst) {
    if (mid->is_call || mid->is_volatile) return false;
    for (uint8_t k = 0u; k < mid->op_count; ++k) {
        if (mid->ops[k].kind == MOP_PREG && mid->ops[k].is_def && mid->ops[k].u.preg == dst) {
            return false;
        }
    }
    switch ((unsigned)mid->op) {
        case MI_T2_ADD:
        case MI_T2_SUB:
            if (mid->aux_id != 0u || mid->op_count < 3u) return false;
            return mid->ops[0].kind == MOP_PREG && mid->ops[1].kind == MOP_PREG &&
                   mid->ops[2].kind == MOP_PREG &&
                   mid->ops[0].u.preg < 16u && mid->ops[0].u.preg != T2_SP && mid->ops[0].u.preg != T2_PC &&
                   mid->ops[1].u.preg < 16u && mid->ops[1].u.preg != T2_SP && mid->ops[1].u.preg != T2_PC &&
                   mid->ops[2].u.preg < 16u && mid->ops[2].u.preg != T2_SP && mid->ops[2].u.preg != T2_PC;
        case MI_T2_AND:
        case MI_T2_OR:
        case MI_T2_XOR:
            if (mid->aux_id != 0u || mid->op_count < 3u) return false;
            return mid->ops[0].kind == MOP_PREG && mid->ops[1].kind == MOP_PREG &&
                   mid->ops[2].kind == MOP_PREG &&
                   mid->ops[0].u.preg < 16u && mid->ops[0].u.preg != T2_SP && mid->ops[0].u.preg != T2_PC &&
                   mid->ops[1].u.preg < 16u && mid->ops[1].u.preg != T2_SP && mid->ops[1].u.preg != T2_PC &&
                   mid->ops[2].u.preg < 16u && mid->ops[2].u.preg != T2_SP && mid->ops[2].u.preg != T2_PC;
        case MI_T2_ADDI: {
            if (mid->aux_id != 0u || mid->op_count < 3u ||
                mid->ops[0].kind != MOP_PREG || mid->ops[1].kind != MOP_PREG ||
                mid->ops[2].kind != MOP_IMM) {
                return false;
            }
            MPReg d = mid->ops[0].u.preg, s = mid->ops[1].u.preg;
            if (d >= 16u || d == T2_SP || d == T2_PC || s >= 16u || s == T2_SP || s == T2_PC) {
                return false;
            }
            int32_t s32 = (int32_t)mid->ops[2].u.imm;
            if (s32 >= -4095 && s32 <= 4095) return true;
            if (s32 == INT32_MIN) return false;
            uint32_t mag = (s32 < 0) ? (uint32_t)(-(int64_t)s32) : (uint32_t)s32;
            return t2_is_mod_imm(mag);
        }
        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            if (mid->op_count < 3u ||
                mid->ops[0].kind != MOP_PREG || mid->ops[1].kind != MOP_PREG ||
                mid->ops[2].kind != MOP_IMM) {
                return false;
            }
            MPReg d = mid->ops[0].u.preg, s = mid->ops[1].u.preg;
            if (d >= 16u || d == T2_SP || d == T2_PC || s >= 16u || s == T2_SP || s == T2_PC) {
                return false;
            }
            uint32_t imm = (uint32_t)mid->ops[2].u.imm;
            if (t2_is_mod_imm(imm)) return true;
            if (mid->op == MI_T2_ANDI) {
                return imm == 0xFFu || imm == 0xFFFFu || t2_is_mod_imm(~imm) ||
                       (imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u);
            }
            if (mid->op == MI_T2_ORI) return t2_is_mod_imm(~imm);
            return imm == 0xFFFFFFFFu;
        }
        case MI_T2_SHLI:
        case MI_T2_LSRI:
        case MI_T2_ASRI: {
            if (mid->op_count < 3u ||
                mid->ops[0].kind != MOP_PREG || mid->ops[1].kind != MOP_PREG ||
                mid->ops[2].kind != MOP_IMM) {
                return false;
            }
            MPReg d = mid->ops[0].u.preg, s = mid->ops[1].u.preg;
            return d < 16u && d != T2_SP && d != T2_PC &&
                   s < 16u && s != T2_SP && s != T2_PC;
        }
        default:
            return false;
    }
}

static inline bool t2_common_inst_touches_reg(const MInst *ins, MPReg r) {
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].u.preg == r) return true;
    }
    return false;
}

static inline uint64_t t2_common_live_step_inst(const MInst *ins, uint64_t live) {
    return arm_live_step_inst(ins, live, ARM_RET_LIVE_ALL);
}

static inline uint64_t *t2_common_compute_live_in(const MFunc *mf) {
    return arm_compute_live_in(mf, ARM_RET_LIVE_ALL);
}

static inline uint64_t t2_common_cond_cmp_clobber_mask(const MInst *ins) {
    if (ins->op == MI_T2_BC) {
        return (ins->aux_id == 2u) ? (UINT64_C(1) << 12u) : 0u;
    }
    if (ins->op == MI_T2_BCI) {
        uint32_t imm = (uint32_t)ins->ops[1].u.imm;
        if (t2_is_mod_imm(imm) || (imm != 0u && t2_is_mod_imm(0u - imm))) return 0u;
        return UINT64_C(1) << t2_reg_num(arm_pick_tmp(ins->ops[0].u.preg, ins->ops[0].u.preg));
    }
    if (ins->op == MI_T2_TST_BR && ins->ops[1].kind == MOP_IMM) {
        if (t2_is_mod_imm((uint32_t)ins->ops[1].u.imm)) return 0u;
        return UINT64_C(1) << t2_reg_num(arm_pick_tmp(ins->ops[0].u.preg, ins->ops[0].u.preg));
    }
    return 0u;
}

/* Check if a zero-frame function pushes {pad, lr} solely for direct tail calls
 * so push/pop can be completely elided in favor of b.w sym. */
static inline bool t2_common_can_elide_tail_frame(const MFunc *mf, uint32_t *out_ret_mask) {
    if (mf->local_frame_size != 0u || mf->max_out_args_bytes != 0u ||
        mf->is_variadic || mf->has_alloca_dyn ||
        mf->used_callee_gp_mask != 0u || mf->used_callee_fp_mask != 0u ||
        mf->blocks.len == 0u) {
        return false;
    }
    const MBlock *b0 = &mf->blocks.data[0];
    if (b0->insts.len == 0u || b0->insts.data[0].op != MI_T2_PUSH) return false;
    uint32_t push_mask = (uint32_t)b0->insts.data[0].ops[0].u.imm;
    if ((push_mask & (1u << 14u)) == 0u) return false;
    uint32_t ret_mask = (push_mask & ~(1u << 14u)) | (1u << 15u);
    uint32_t forbid = push_mask | (1u << 13u) | (1u << 14u);
    uint32_t call_cnt = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (b == 0u && j == 0u) continue;
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_T2_POP) {
                if (j + 1u != blk->insts.len || (uint32_t)ins->ops[0].u.imm != ret_mask) return false;
                continue;
            }
            if (ins->op == MI_T2_CALL) {
                if (ins->op_count < 1u || ins->ops[0].kind != MOP_SYM || ins->ops[0].u.sym.is_tls) {
                    return false;
                }
                if (j + 2u != blk->insts.len || blk->insts.data[j + 1u].op != MI_T2_POP ||
                    (uint32_t)blk->insts.data[j + 1u].ops[0].u.imm != ret_mask) {
                    return false;
                }
                call_cnt++;
                continue;
            }
            if (ins->op == MI_T2_CALL_IND || ins->op == MI_T2_TRAP ||
                ins->op == MI_T2_PUSH || ins->op == MI_T2_VPUSH ||
                ins->op == MI_T2_VPOP || ins->op == MI_T2_ADJ_SP) {
                return false;
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].u.preg < 16u &&
                    (forbid & (1u << ins->ops[k].u.preg)) != 0u) {
                    return false;
                }
            }
        }
    }
    if (call_cnt == 0u) return false;
    *out_ret_mask = ret_mask;
    return true;
}

/* Conservative predicate: true iff `ins` is guaranteed NOT to modify or clobber r12. */
static inline bool t2_common_preserves_r12(const MInst *ins) {
    if (ins->is_call) return false;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def &&
            ins->ops[k].u.preg == T2_R12) {
            return false;
        }
    }
    switch ((unsigned)ins->op) {
        case MI_NOP:
        case MI_T2_MOV:
        case MI_T2_LI:
        case MI_T2_ADD:
        case MI_T2_SUB:
        case MI_T2_NEG:
        case MI_T2_MUL:
        case MI_T2_MLA:
        case MI_T2_MLS:
        case MI_T2_DIV:
        case MI_T2_AND:
        case MI_T2_OR:
        case MI_T2_XOR:
        case MI_T2_SHL:
        case MI_T2_LSR:
        case MI_T2_ASR:
        case MI_T2_SHLI:
        case MI_T2_LSRI:
        case MI_T2_ASRI:
        case MI_T2_EXT:
        case MI_T2_LD_IDX:
        case MI_T2_ST_IDX:
        case MI_T2_VMOV_F:
        case MI_T2_VMOV_G2S:
        case MI_T2_VMOV_S2G:
        case MI_T2_VMOV_G2D:
        case MI_T2_VMOV_D2G:
        case MI_T2_PACK_S2:
        case MI_T2_UNPACK_S:
        case MI_T2_FADD:
        case MI_T2_FSUB:
        case MI_T2_FMUL:
        case MI_T2_FDIV:
        case MI_T2_FNEG:
        case MI_T2_FABS:
        case MI_T2_FSQRT:
        case MI_T2_FCVT_F2F:
        case MI_T2_FCVT_I2F:
        case MI_T2_FCVT_F2I:
        case MI_T2_CMP_SET:
        case MI_T2_SELECT:
        case MI_T2_FSELECT:
        case MI_T2_FCMP_SET:
        case MI_T2_DMB:
            return true;
        case MI_T2_MUL_WIDE:
            return ins->ops[0].u.preg != ins->ops[1].u.preg;
        case MI_T2_BITOP:
            return ins->aux_id != 4u;
        case MI_T2_LD:
        case MI_T2_ST:
            return ins->ops[2].kind == MOP_IMM &&
                   ins->ops[2].u.imm >= -255 && ins->ops[2].u.imm <= 4095;
        case MI_T2_VLD:
        case MI_T2_VST:
            return ins->ops[2].kind == MOP_IMM &&
                   ins->ops[2].u.imm >= -1020 && ins->ops[2].u.imm <= 1020 &&
                   (ins->ops[2].u.imm & 3) == 0;
        case MI_T2_ADDI: {
            if (ins->aux_id != 0u || ins->ops[2].kind != MOP_IMM) return false;
            int32_t s32 = (int32_t)ins->ops[2].u.imm;
            if (s32 >= -4095 && s32 <= 4095) return true;
            if (s32 > 0 && t2_is_mod_imm((uint32_t)s32)) return true;
            if (s32 < 0 && s32 > INT32_MIN && t2_is_mod_imm((uint32_t)(-(int64_t)s32))) return true;
            return ins->ops[0].u.preg != ins->ops[1].u.preg && ins->ops[0].u.preg != T2_SP;
        }
        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (t2_is_mod_imm(imm)) return true;
            if (ins->op != MI_T2_XORI && t2_is_mod_imm(~imm)) return true;
            if (ins->op == MI_T2_XORI && imm == 0xFFFFFFFFu) return true;
            if (ins->op == MI_T2_ANDI && (imm == 0xFFu || imm == 0xFFFFu ||
                (imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u))) return true;
            return ins->ops[0].u.preg != ins->ops[1].u.preg;
        }
        case MI_T2_CMPI_SET: {
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            return t2_is_mod_imm(imm) || (imm != 0u && t2_is_mod_imm(0u - imm));
        }
        case MI_T2_CMP_SELECT: {
            if (ins->ops[2].kind != MOP_IMM) return true;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (ins->aux_id2 == 1u) return t2_is_mod_imm(imm);
            return t2_is_mod_imm(imm) || (imm != 0u && t2_is_mod_imm(0u - imm));
        }
        default:
            return false;
    }
}

/* Match adjacent 32-bit aligned load/store pair for Thumb-2 LDRD / STRD (Encoding T1):
 *   - offset multiple of 4 in [-1020, +1020]
 *   - proven 4-byte alignment (SP-relative or aux_width >= 4) so unaligned pointers never fault
 *   - Thumb-2 allows any distinct Rt, Rt2 not in {SP, PC} (no even-register restriction) */
static inline bool t2_common_match_ldrd_strd(const MInst *a, const MInst *b,
                                             bool *out_is_ld, MPReg *out_rt, MPReg *out_rt2,
                                             MPReg *out_rn, int64_t *out_off) {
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
    bool swapped = false;
    if (o2 == o1 + 4) {
        lo_i = a; hi_i = b;
    } else if (o1 == o2 + 4) {
        lo_i = b; hi_i = a;
        swapped = true;
    } else {
        return false;
    }

    int64_t off = lo_i->ops[2].u.imm;
    if ((off & 3) != 0 || off < -1020 || off > 1020) return false;
    if (rn != T2_SP && lo_i->aux_width < 4u) return false;

    MPReg rt  = lo_i->ops[0].u.preg;
    MPReg rt2 = hi_i->ops[0].u.preg;
    if (rt == T2_SP || rt == T2_PC || rt2 == T2_SP || rt2 == T2_PC) return false;

    bool is_ld = (a->op == MI_T2_LD);
    if (is_ld) {
        if (rt == rt2) return false;
        /* First load must not overwrite rn (else second load read the new rn).
         * Also reject rt == rn on swapped pairs so neither word depends on clobbered rn. */
        if (a->ops[0].u.preg == rn) return false;
        if (swapped && (rt == rn || rt2 == rn)) return false;
    }

    *out_is_ld = is_ld;
    *out_rt    = rt;
    *out_rt2   = rt2;
    *out_rn    = rn;
    *out_off   = off;
    return true;
}

/* =========================================================================
 * Thumb-2 Post-RA CFG IT-Block If-Conversion Shared Analyzer
 * =========================================================================
 * Used identically by both thumb2_asm.c (-S) and thumb2_encode.c (-c) at
 * emission time (after sched.c) so assembly and ELF machine code stay 100%
 * bit-for-bit aligned and instruction scheduling never reorders across IT.
 */

static inline bool t2_common_is_gp_non_sp_pc(MPReg r) {
    return r < 16u && r != T2_SP && r != T2_PC;
}

static inline bool t2_common_is_fp_reg(MPReg r) {
    return r >= 32u && r < 64u;
}

/* Encode 16-bit Thumb-2 IT instruction (A7.7.38):
 *   firstcond in 0..13 (ARM 4-bit condition), len in 1..4, is_then[0] == true. */
static inline uint16_t t2_common_encode_it_hw(uint32_t firstcond, uint32_t len,
                                              const bool is_then[4]) {
    uint32_t fc0  = firstcond & 1u;
    uint32_t mask = 1u << (4u - len);
    for (uint32_t k = 1u; k < len; ++k) {
        uint32_t bit = is_then[k] ? fc0 : (fc0 ^ 1u);
        mask |= (bit << (4u - k));
    }
    return (uint16_t)(0xBF00u | ((firstcond & 0xFu) << 4u) | (mask & 0xFu));
}

static inline void t2_common_it_mnemonic(uint32_t len, const bool is_then[4], char out_mn[6]) {
    out_mn[0] = 'i';
    out_mn[1] = 't';
    for (uint32_t k = 1u; k < len; ++k) {
        out_mn[1u + k] = is_then[k] ? 't' : 'e';
    }
    out_mn[1u + len] = '\0';
}

static inline bool t2_common_is_uncond_term_op(MOpcode op) {
    return op == MI_T2_B || op == MI_T2_RET || op == MI_T2_TRAP || op == MI_T2_SWITCH_TBL;
}

static inline uint32_t t2_common_redir(const uint32_t *blk_redir, uint32_t b) {
    return blk_redir ? blk_redir[b] : b;
}

static inline uint32_t t2_common_next_live_skip2(uint32_t nb, const bool *blk_skip,
                                                 uint32_t after_b,
                                                 uint32_t extra_skip1,
                                                 uint32_t extra_skip2) {
    for (uint32_t k = after_b + 1u; k < nb; ++k) {
        if ((blk_skip && blk_skip[k]) || k == extra_skip1 || k == extra_skip2) continue;
        return k;
    }
    return nb;
}

/* Exact incoming edge count per block after blk_redir/blk_skip (jump-table
 * targets get +2 so they are never folded into IT blocks). */
static inline uint32_t *t2_common_compute_pred_counts(const MFunc *mf,
                                                      const uint32_t *blk_redir,
                                                      const bool *blk_skip) {
    uint32_t nb = mf->blocks.len;
    uint32_t *cnt = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    if (!cnt) abort();
    if (nb == 0u) return cnt;
    cnt[0] = 1u;
    for (uint32_t p = 0u; p < nb; ++p) {
        if (p > 0u && blk_skip && blk_skip[p]) continue;
        const MBlock *pb = &mf->blocks.data[p];
        MOpcode last_op = MI_NOP;
        for (uint32_t j = 0u; j < pb->insts.len; ++j) {
            const MInst *ins = &pb->insts.data[j];
            if (ins->op != MI_NOP) last_op = ins->op;
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id < nb) {
                    uint32_t t = t2_common_redir(blk_redir, ins->ops[k].u.block_id);
                    if (t < nb) cnt[t]++;
                } else if (ins->ops[k].kind == MOP_JTABLE &&
                           ins->ops[k].u.jtable_id < mf->jtables.len) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[k].u.jtable_id];
                    if (jt->default_blk < nb) {
                        uint32_t dt = t2_common_redir(blk_redir, jt->default_blk);
                        if (dt < nb) cnt[dt] += 2u;
                    }
                    for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                        if (jt->targets[e] < nb) {
                            uint32_t et = t2_common_redir(blk_redir, jt->targets[e]);
                            if (et < nb) cnt[et] += 2u;
                        }
                    }
                }
            }
        }
        if (!t2_common_is_uncond_term_op(last_op)) {
            uint32_t nl = t2_common_next_live_skip2(nb, blk_skip, p, UINT32_MAX, UINT32_MAX);
            if (nl < nb) cnt[nl]++;
        }
    }
    return cnt;
}

/* Classify a single MIR instruction for legality inside a Thumb-2 IT block:
 *   0  -> no-op (emits 0 instructions)
 *   1  -> strictly single 16-bit or 32-bit non-flag-setting, non-branching insn
 *  -1  -> forbidden (flag-setting, multi-insn, branch, call, volatile, etc.) */
static inline int t2_common_it_inst_slots(const MInst *ins) {
    if (ins->is_call || ins->is_volatile) return -1;
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return 0;

        case MI_T2_MOV: {
            if (ins->op_count < 2u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG) {
                return -1;
            }
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (!t2_common_is_gp_non_sp_pc(d) || s >= 16u || s == T2_PC) return -1;
            return (d == s) ? 0 : 1;
        }

        case MI_T2_LI: {
            if (ins->op_count < 2u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_IMM) {
                return -1;
            }
            MPReg d = ins->ops[0].u.preg;
            if (!t2_common_is_gp_non_sp_pc(d)) return -1;
            uint32_t val = (uint32_t)ins->ops[1].u.imm;
            if ((val <= 255u && t2_common_is_lo(d)) ||
                t2_is_mod_imm(val) || t2_is_mod_imm(~val) || val <= 0xFFFFu) {
                return 1;
            }
            return -1;
        }

        case MI_T2_LD:
        case MI_T2_ST: {
            if (ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_IMM) {
                return -1;
            }
            MPReg r = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            if (!t2_common_is_gp_non_sp_pc(r) || base >= 16u || base == T2_PC) return -1;
            return (disp >= -255 && disp <= 4095) ? 1 : -1;
        }

        case MI_T2_LD_IDX:
        case MI_T2_ST_IDX: {
            if (ins->op_count < 4u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_PREG || ins->ops[3].kind != MOP_IMM) {
                return -1;
            }
            MPReg r = ins->ops[0].u.preg, base = ins->ops[1].u.preg, idx = ins->ops[2].u.preg;
            int64_t sh = ins->ops[3].u.imm;
            if (!t2_common_is_gp_non_sp_pc(r) || base >= 16u || base == T2_PC ||
                !t2_common_is_gp_non_sp_pc(idx) || sh < 0 || sh > 3) {
                return -1;
            }
            return 1;
        }

        case MI_T2_ADD: {
            if (ins->aux_id == 6u || ins->aux_id == 8u || ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_PREG) {
                return -1;
            }
            if (ins->aux_id != 0u && !(ins->aux_id <= 4u && ins->aux_width > 0u)) return -1;
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (!t2_common_is_gp_non_sp_pc(d) || !t2_common_is_gp_non_sp_pc(a) ||
                !t2_common_is_gp_non_sp_pc(b)) {
                return -1;
            }
            return 1;
        }

        case MI_T2_SUB: {
            if (ins->aux_id == 6u || ins->aux_id == 8u || ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_PREG) {
                return -1;
            }
            bool sh_ok = (ins->aux_id == 0u) ||
                         (ins->aux_id <= 4u && ins->aux_width > 0u) ||
                         (ins->aux_id == 7u && ins->aux_width > 0u);
            if (!sh_ok) return -1;
            MPReg d = ins->ops[0].u.preg, a = ins->ops[1].u.preg, b = ins->ops[2].u.preg;
            if (!t2_common_is_gp_non_sp_pc(d) || !t2_common_is_gp_non_sp_pc(a) ||
                !t2_common_is_gp_non_sp_pc(b)) {
                return -1;
            }
            return 1;
        }

        case MI_T2_ADDI: {
            if (ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_IMM) {
                return -1;
            }
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (!t2_common_is_gp_non_sp_pc(d) || !t2_common_is_gp_non_sp_pc(s)) return -1;
            if (ins->aux_id == 1u) {
                return t2_is_mod_imm((uint32_t)ins->ops[2].u.imm) ? 1 : -1;
            }
            if (ins->aux_id != 0u) return -1;
            int32_t s32 = (int32_t)ins->ops[2].u.imm;
            if (s32 == 0) return (d == s) ? 0 : 1;
            if (s32 == INT32_MIN) return -1;
            if (s32 >= -4095 && s32 <= 4095) return 1;
            uint32_t mag = (s32 < 0) ? (uint32_t)(-(int64_t)s32) : (uint32_t)s32;
            return t2_is_mod_imm(mag) ? 1 : -1;
        }

        case MI_T2_NEG: {
            if (ins->op_count < 2u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG) {
                return -1;
            }
            if (!t2_common_is_gp_non_sp_pc(ins->ops[0].u.preg) ||
                !t2_common_is_gp_non_sp_pc(ins->ops[1].u.preg)) {
                return -1;
            }
            return 1;
        }

        case MI_T2_AND:
        case MI_T2_OR:
        case MI_T2_XOR: {
            if (ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_PREG) {
                return -1;
            }
            if (ins->aux_id != 0u && !(ins->aux_id <= 4u && ins->aux_width > 0u)) return -1;
            if (!t2_common_is_gp_non_sp_pc(ins->ops[0].u.preg) ||
                !t2_common_is_gp_non_sp_pc(ins->ops[1].u.preg) ||
                !t2_common_is_gp_non_sp_pc(ins->ops[2].u.preg)) {
                return -1;
            }
            return 1;
        }

        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            if (ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_IMM) {
                return -1;
            }
            if (!t2_common_is_gp_non_sp_pc(ins->ops[0].u.preg) ||
                !t2_common_is_gp_non_sp_pc(ins->ops[1].u.preg)) {
                return -1;
            }
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (ins->op == MI_T2_ANDI) {
                if (imm == 0xFFu || imm == 0xFFFFu ||
                    t2_is_mod_imm(imm) || t2_is_mod_imm(~imm) ||
                    (imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u)) {
                    return 1;
                }
            } else if (ins->op == MI_T2_ORI) {
                if (t2_is_mod_imm(imm) || t2_is_mod_imm(~imm)) return 1;
            } else {
                if (imm == 0xFFFFFFFFu || t2_is_mod_imm(imm)) return 1;
            }
            return -1;
        }

        case MI_T2_SHL:
        case MI_T2_LSR:
        case MI_T2_ASR: {
            if (ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_PREG) {
                return -1;
            }
            if (!t2_common_is_gp_non_sp_pc(ins->ops[0].u.preg) ||
                !t2_common_is_gp_non_sp_pc(ins->ops[1].u.preg) ||
                !t2_common_is_gp_non_sp_pc(ins->ops[2].u.preg)) {
                return -1;
            }
            return 1;
        }

        case MI_T2_SHLI:
        case MI_T2_LSRI:
        case MI_T2_ASRI: {
            if (ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_IMM) {
                return -1;
            }
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (!t2_common_is_gp_non_sp_pc(d) || !t2_common_is_gp_non_sp_pc(s)) return -1;
            uint32_t sh = (uint32_t)ins->ops[2].u.imm & 31u;
            if (sh == 0u) return (d == s) ? 0 : 1;
            return 1;
        }

        case MI_T2_EXT: {
            if (ins->op_count < 2u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG) {
                return -1;
            }
            if (!t2_common_is_gp_non_sp_pc(ins->ops[0].u.preg) ||
                !t2_common_is_gp_non_sp_pc(ins->ops[1].u.preg)) {
                return -1;
            }
            return 1;
        }

        case MI_T2_MUL: {
            if (ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_PREG) {
                return -1;
            }
            if (!t2_common_is_gp_non_sp_pc(ins->ops[0].u.preg) ||
                !t2_common_is_gp_non_sp_pc(ins->ops[1].u.preg) ||
                !t2_common_is_gp_non_sp_pc(ins->ops[2].u.preg)) {
                return -1;
            }
            return 1;
        }

        case MI_T2_MLA:
        case MI_T2_MLS: {
            if (ins->op_count < 4u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_PREG || ins->ops[3].kind != MOP_PREG) {
                return -1;
            }
            if (!t2_common_is_gp_non_sp_pc(ins->ops[0].u.preg) ||
                !t2_common_is_gp_non_sp_pc(ins->ops[1].u.preg) ||
                !t2_common_is_gp_non_sp_pc(ins->ops[2].u.preg) ||
                !t2_common_is_gp_non_sp_pc(ins->ops[3].u.preg)) {
                return -1;
            }
            return 1;
        }

        case MI_T2_BITOP: {
            if (ins->op_count < 2u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG) {
                return -1;
            }
            if (!t2_common_is_gp_non_sp_pc(ins->ops[0].u.preg) ||
                !t2_common_is_gp_non_sp_pc(ins->ops[1].u.preg)) {
                return -1;
            }
            if (ins->aux_id == 0u || ins->aux_id == 3u) return 1;
            if (ins->aux_id == 2u && ins->width != 2u) return 1;
            if (ins->aux_id == 5u && ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM) {
                uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                uint32_t lsb = imm & 0xFFu;
                uint32_t w   = (imm >> 8u) & 0xFFu;
                return (lsb < 32u && w >= 1u && lsb + w <= 32u) ? 1 : -1;
            }
            if (ins->aux_id == 6u && ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM) {
                return ((uint32_t)ins->ops[2].u.imm <= 31u) ? 1 : -1;
            }
            if (ins->aux_id == 7u && ins->op_count >= 3u && ins->ops[2].kind == MOP_IMM) {
                uint32_t imm = (uint32_t)ins->ops[2].u.imm;
                uint32_t sat = imm & 0xFFu;
                uint32_t sh  = (imm >> 8u) & 0x1Fu;
                return (sat >= 1u && sat <= 32u && sh <= 31u) ? 1 : -1;
            }
            return -1;
        }

        case MI_T2_VMOV_F: {
            if (ins->op_count < 2u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG) {
                return -1;
            }
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (!t2_common_is_fp_reg(d) || !t2_common_is_fp_reg(s)) return -1;
            return (d == s) ? 0 : 1;
        }

        case MI_T2_VLD:
        case MI_T2_VST: {
            if (ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_IMM) {
                return -1;
            }
            MPReg vr = ins->ops[0].u.preg, base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            if (!t2_common_is_fp_reg(vr) || base >= 16u || base == T2_PC) return -1;
            return (disp >= -1020 && disp <= 1020 && (disp & 3) == 0) ? 1 : -1;
        }

        case MI_T2_FADD:
        case MI_T2_FSUB:
        case MI_T2_FMUL:
        case MI_T2_FMADD: {
            if (ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_PREG) {
                return -1;
            }
            if (!t2_common_is_fp_reg(ins->ops[0].u.preg) ||
                !t2_common_is_fp_reg(ins->ops[1].u.preg) ||
                !t2_common_is_fp_reg(ins->ops[2].u.preg)) {
                return -1;
            }
            return 1;
        }

        case MI_T2_FNEG:
        case MI_T2_FABS: {
            if (ins->op_count < 2u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG) {
                return -1;
            }
            if (!t2_common_is_fp_reg(ins->ops[0].u.preg) ||
                !t2_common_is_fp_reg(ins->ops[1].u.preg)) {
                return -1;
            }
            return 1;
        }

        default:
            return -1;
    }
}

typedef struct {
    bool     is_diamond;
    MCond    first_cond;
    uint32_t total_slots;
    bool     slot_is_then[4];
    uint32_t arm1_blk;
    uint32_t arm2_blk;
    uint32_t merge_blk;
    bool     consume_nxt_br;
} T2ItCfgPlan;

static inline bool t2_common_it_analyze_arm(const MFunc *mf, const uint32_t *blk_redir,
                                            const bool *blk_skip, const uint32_t *pred_cnt,
                                            uint32_t src_b, uint32_t arm_blk, uint32_t max_slots,
                                            uint32_t *out_slots, uint32_t *out_exit) {
    uint32_t nb = mf->blocks.len;
    if (arm_blk <= src_b || arm_blk >= nb) return false;
    if (blk_skip && blk_skip[arm_blk]) return false;
    if (!pred_cnt || pred_cnt[arm_blk] != 1u) return false;

    const MBlock *ab = &mf->blocks.data[arm_blk];
    uint32_t slots = 0u;
    uint32_t exit_blk = UINT32_MAX;
    for (uint32_t k = 0u; k < ab->insts.len; ++k) {
        const MInst *ins = &ab->insts.data[k];
        if (ins->op == MI_NOP) continue;
        if (exit_blk != UINT32_MAX) return false; /* instruction after MI_T2_B */
        if (ins->op == MI_T2_B && ins->op_count >= 1u && ins->ops[0].kind == MOP_BLOCK) {
            exit_blk = t2_common_redir(blk_redir, ins->ops[0].u.block_id);
            continue;
        }
        int s = t2_common_it_inst_slots(ins);
        if (s < 0) return false;
        slots += (uint32_t)s;
        if (slots > max_slots) return false;
    }
    if (slots == 0u) return false;
    if (exit_blk == UINT32_MAX) {
        exit_blk = t2_common_next_live_skip2(nb, blk_skip, arm_blk, UINT32_MAX, UINT32_MAX);
    }
    if (exit_blk >= nb || exit_blk == arm_blk) return false;
    *out_slots = slots;
    *out_exit  = exit_blk;
    return true;
}

static inline bool t2_common_match_it_cfg(const MFunc *mf, const uint32_t *blk_redir,
                                          const bool *blk_skip, const uint32_t *pred_cnt,
                                          uint32_t b, uint32_t next_live,
                                          uint32_t j, uint32_t nxt, const uint8_t *skip,
                                          bool is_elided_cmp, MCond elided_cc,
                                          uint32_t elided_t_raw, T2ItCfgPlan *out_plan) {
    uint32_t nb = mf->blocks.len;
    const MBlock *blk = &mf->blocks.data[b];
    uint32_t ninst = blk->insts.len;
    const MInst *ins = &blk->insts.data[j];

    bool consume_nxt_br = false;
    uint32_t fall_blk = next_live;
    if (nxt < ninst) {
        if (blk->insts.data[nxt].op != MI_T2_B ||
            blk->insts.data[nxt].op_count < 1u ||
            blk->insts.data[nxt].ops[0].kind != MOP_BLOCK) {
            return false;
        }
        uint32_t after_nxt = nxt + 1u;
        while (after_nxt < ninst && skip[after_nxt]) after_nxt++;
        if (after_nxt != ninst) return false;
        fall_blk       = t2_common_redir(blk_redir, blk->insts.data[nxt].ops[0].u.block_id);
        consume_nxt_br = true;
    }

    MCond taken_cc = elided_cc;
    uint32_t taken_blk = UINT32_MAX;
    if (is_elided_cmp) {
        taken_blk = t2_common_redir(blk_redir, elided_t_raw);
    } else {
        uint8_t tgt_idx = 0u;
        if (!arm_is_cond_br(ins->op, &tgt_idx) ||
            ins->op_count <= tgt_idx || ins->ops[tgt_idx].kind != MOP_BLOCK) {
            return false;
        }
        if (ins->op == MI_T2_BC) {
            if (ins->aux_id == 1u) {
                if (ins->op_count != 6u) return false;
                if (ins->ops[1].kind == MOP_IMM &&
                    !t2_is_mod_imm((uint32_t)ins->ops[1].u.imm)) {
                    return false;
                }
            } else if (ins->aux_id == 2u) {
                if (ins->op_count != 6u) return false;
                if (ins->ops[5].kind == MOP_IMM &&
                    !t2_is_mod_imm((uint32_t)ins->ops[5].u.imm)) {
                    return false;
                }
            } else if (ins->aux_id != 0u) {
                return false;
            }
            taken_cc = ins->ops[2].u.cond;
        } else if (ins->op == MI_T2_BR_Z) {
            taken_cc = MCOND_EQ;
        } else if (ins->op == MI_T2_BR_NZ) {
            taken_cc = MCOND_NE;
        } else {
            taken_cc = ins->ops[2].u.cond;
        }
        taken_blk = t2_common_redir(blk_redir, ins->ops[tgt_idx].u.block_id);
    }

    if (taken_cc == MCOND_P || taken_cc == MCOND_NP) return false;
    if (taken_blk >= nb || fall_blk >= nb || taken_blk == fall_blk) return false;

    MCond fall_cc = pir_asm_invert_cond(taken_cc);

    uint32_t fall_slots = 0u, fall_exit = UINT32_MAX;
    bool fall_ok = t2_common_it_analyze_arm(mf, blk_redir, blk_skip, pred_cnt, b,
                                            fall_blk, 4u, &fall_slots, &fall_exit);
    /* Pattern 1: Fallthrough triangle (b -> fall_blk -> taken_blk) with zero trailing branch. */
    if (fall_ok && fall_exit == taken_blk &&
        t2_common_next_live_skip2(nb, blk_skip, b, fall_blk, UINT32_MAX) == taken_blk) {
        out_plan->is_diamond      = false;
        out_plan->first_cond      = fall_cc;
        out_plan->total_slots     = fall_slots;
        for (uint32_t k = 0u; k < 4u; ++k) out_plan->slot_is_then[k] = true;
        out_plan->arm1_blk        = fall_blk;
        out_plan->arm2_blk        = UINT32_MAX;
        out_plan->merge_blk       = taken_blk;
        out_plan->consume_nxt_br  = consume_nxt_br;
        return true;
    }

    uint32_t taken_slots = 0u, taken_exit = UINT32_MAX;
    bool taken_ok = t2_common_it_analyze_arm(mf, blk_redir, blk_skip, pred_cnt, b,
                                             taken_blk, 4u, &taken_slots, &taken_exit);
    /* Pattern 2: Taken triangle (b -> taken_blk -> fall_blk) with zero trailing branch. */
    if (taken_ok && taken_exit == fall_blk &&
        t2_common_next_live_skip2(nb, blk_skip, b, taken_blk, UINT32_MAX) == fall_blk) {
        out_plan->is_diamond      = false;
        out_plan->first_cond      = taken_cc;
        out_plan->total_slots     = taken_slots;
        for (uint32_t k = 0u; k < 4u; ++k) out_plan->slot_is_then[k] = true;
        out_plan->arm1_blk        = taken_blk;
        out_plan->arm2_blk        = UINT32_MAX;
        out_plan->merge_blk       = fall_blk;
        out_plan->consume_nxt_br  = consume_nxt_br;
        return true;
    }

    /* Pattern 3: Small 2-sided diamond (b -> fall_blk / taken_blk -> merge_blk),
     * total slots <= 4, with zero trailing branch after IT block. */
    if (fall_ok && taken_ok && fall_slots + taken_slots <= 4u &&
        fall_exit == taken_exit &&
        t2_common_next_live_skip2(nb, blk_skip, b, fall_blk, taken_blk) == fall_exit) {
        out_plan->is_diamond      = true;
        out_plan->first_cond      = fall_cc;
        out_plan->total_slots     = fall_slots + taken_slots;
        for (uint32_t k = 0u; k < fall_slots; ++k) out_plan->slot_is_then[k] = true;
        for (uint32_t k = fall_slots; k < 4u; ++k) out_plan->slot_is_then[k] = false;
        out_plan->arm1_blk        = fall_blk;
        out_plan->arm2_blk        = taken_blk;
        out_plan->merge_blk       = fall_exit;
        out_plan->consume_nxt_br  = consume_nxt_br;
        return true;
    }

    return false;
}

#endif /* PIR_BACKEND_THUMB2_COMMON_H */
