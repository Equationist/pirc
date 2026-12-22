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

#include "backend/mir.h"

#include <limits.h>
#include <stdlib.h>

static inline bool t2_common_is_lo(MPReg r) {
    return t2_reg_num(r) < 8u;
}

static inline bool t2_common_is_mod_imm(uint32_t v) {
    if (v <= 0xFFu) return true;
    uint32_t b0 = v & 0xFFu;
    if (v == ((b0 << 16u) | b0)) return true;
    if (v == ((b0 << 24u) | (b0 << 8u))) return true;
    if (v == ((b0 << 24u) | (b0 << 16u) | (b0 << 8u) | b0)) return true;
    uint32_t clz = 0u, t = v;
    while (clz < 32u && (t & 0x80000000u) == 0u) {
        t <<= 1u;
        clz++;
    }
    return clz <= 23u && (v & ~(UINT32_C(0xFF000000) >> clz)) == 0u;
}

static inline MPReg t2_common_pick_tmp(MPReg avoid1, MPReg avoid2) {
    if (T2_R12 != avoid1 && T2_R12 != avoid2) return T2_R12;
    if (T2_R11 != avoid1 && T2_R11 != avoid2) return T2_R11;
    return T2_R10;
}

static inline bool t2_common_can_emit_adds_subs_imm32(MPReg dst, MPReg src, int32_t s32) {
    if (dst == T2_SP || src == T2_SP || dst == T2_PC || src == T2_PC) return false;
    if (s32 == 0 || s32 == INT32_MIN) return false;
    if (t2_common_is_lo(dst) && t2_common_is_lo(src) && s32 >= -7 && s32 <= 7) return true;
    if (dst == src && t2_common_is_lo(dst) && s32 >= -255 && s32 <= 255) return true;
    uint32_t mag = (s32 < 0) ? (uint32_t)(-(int64_t)s32) : (uint32_t)s32;
    return t2_common_is_mod_imm(mag);
}

static inline bool t2_common_is_cond_br(MOpcode op, uint8_t *out_tgt_op_idx) {
    switch ((unsigned)op) {
        case MI_T2_BC:
        case MI_T2_BCI:
        case MI_T2_FBC:
        case MI_T2_TST_BR:
            *out_tgt_op_idx = 3u;
            return true;
        case MI_T2_BR_NZ:
        case MI_T2_BR_Z:
            *out_tgt_op_idx = 1u;
            return true;
        default:
            return false;
    }
}

static inline bool t2_common_inst_stops_postinc_scan(const MInst *cand, MPReg rn) {
    if (cand->is_call) return true;
    switch ((unsigned)cand->op) {
        case MI_T2_CALL: case MI_T2_CALL_IND: case MI_T2_TRAP: case MI_T2_RET:
        case MI_T2_B: case MI_T2_BC: case MI_T2_BCI: case MI_T2_FBC:
        case MI_T2_TST_BR: case MI_T2_BR_Z: case MI_T2_BR_NZ: case MI_T2_SWITCH_TBL:
        case MI_T2_PUSH: case MI_T2_POP: case MI_T2_ADJ_SP:
        case MI_T2_DMB: case MI_T2_ATOMIC_LD: case MI_T2_ATOMIC_ST:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
            return true;
        case MI_T2_BITOP:
            if (cand->aux_id == 4u) return true;
            break;
        default:
            break;
    }
    for (uint8_t k = 0u; k < cand->op_count; ++k) {
        if (cand->ops[k].kind == MOP_PREG && cand->ops[k].u.preg == rn) {
            return true;
        }
    }
    return false;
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
                      ? t2_common_is_mod_imm(imm)
                      : (t2_common_is_mod_imm(imm) || (imm != 0u && t2_common_is_mod_imm(0u - imm)));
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
            if (t2_common_is_mod_imm(imm)) return true;
            if (mid->op == MI_T2_ANDI && (imm == 0xFFu || imm == 0xFFFFu)) return true;
            return false;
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

static inline uint64_t t2_common_preg_bit(MPReg r, bool is_wide_fp) {
    if (r < 16u) return UINT64_C(1) << r;
    if (r >= 48u && r < 64u) return UINT64_C(1) << (32u + (uint32_t)(r - 48u) * 2u + 1u);
    if (r >= 32u && r < 48u) {
        uint32_t s = (uint32_t)(r - 32u) * 2u;
        return (is_wide_fp ? UINT64_C(3) : UINT64_C(1)) << (32u + s);
    }
    return 0u;
}

static inline uint64_t t2_common_live_step_inst(const MInst *ins, uint64_t live) {
    /* Return regs (r0..r3, s0..s7) + callee-saved (r4..r11, s16..s31) + sp/lr. */
    const uint64_t ret_live  = UINT64_C(0x6FFF) | (UINT64_C(0xFFFF00FF) << 32u);
    const uint64_t call_clob = UINT64_C(0x500F) | (UINT64_C(0x0000FFFF) << 32u);
    const uint64_t call_use  = UINT64_C(0x200F) | (UINT64_C(0x0000FFFF) << 32u);
    switch ((unsigned)ins->op) {
        case MI_T2_RET:
            return live | ret_live;
        case MI_T2_TRAP:
            return UINT64_C(0xFFFF) | (UINT64_C(0xFFFFFFFF) << 32u);
        case MI_T2_POP: {
            uint32_t m = (uint32_t)ins->ops[0].u.imm;
            if (m & (1u << 15u)) live |= ret_live;
            live &= ~(uint64_t)(m & 0xFFFFu);
            return live | (UINT64_C(1) << 13u);
        }
        case MI_T2_PUSH: {
            uint32_t m = (uint32_t)ins->ops[0].u.imm;
            return live | (uint64_t)(m & 0xFFFFu) | (UINT64_C(1) << 13u);
        }
        case MI_T2_VPOP: {
            uint32_t first = (uint32_t)ins->ops[0].u.imm;
            uint32_t cnt   = (uint32_t)ins->ops[1].u.imm;
            for (uint32_t q = 0u; q < cnt && first + q < 16u; ++q) {
                live &= ~(UINT64_C(3) << (32u + 2u * (first + q)));
            }
            return live | (UINT64_C(1) << 13u);
        }
        case MI_T2_VPUSH: {
            uint32_t first = (uint32_t)ins->ops[0].u.imm;
            uint32_t cnt   = (uint32_t)ins->ops[1].u.imm;
            for (uint32_t q = 0u; q < cnt && first + q < 16u; ++q) {
                live |= (UINT64_C(3) << (32u + 2u * (first + q)));
            }
            return live | (UINT64_C(1) << 13u);
        }
        case MI_T2_CALL:
        case MI_T2_CALL_IND:
            live = (live & ~call_clob) | call_use;
            if (ins->op == MI_T2_CALL_IND && ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_PREG) {
                live |= t2_common_preg_bit(ins->ops[0].u.preg, false);
            }
            return live;
        case MI_T2_ADJ_SP:
            return live | (UINT64_C(1) << 13u);
        default: {
            bool fp_use_w = (ins->width == 8u || ins->op == MI_T2_FCVT_F2F ||
                             ins->op == MI_T2_VMOV_D2G || ins->op == MI_T2_UNPACK_S);
            bool fp_def_w = (ins->width == 8u || ins->op == MI_T2_VMOV_G2D ||
                             ins->op == MI_T2_PACK_S2);
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def && !ins->ops[k].is_use) {
                    live &= ~t2_common_preg_bit(ins->ops[k].u.preg, fp_def_w);
                }
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use) {
                    live |= t2_common_preg_bit(ins->ops[k].u.preg, fp_use_w);
                }
            }
            return live;
        }
    }
}

/* Exact conservative backward liveness over physical GP (0..15) and VFP single (32..63) regs. */
static inline uint64_t *t2_common_compute_live_in(const MFunc *mf) {
    uint32_t nb = mf->blocks.len;
    uint64_t *live_in = (uint64_t *)calloc((size_t)nb + 1u, sizeof(uint64_t));
    if (!live_in) abort();

    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t b = nb; b-- > 0u; ) {
            const MBlock *blk = &mf->blocks.data[b];
            uint64_t live = 0u;
            for (uint32_t s = 0u; s < blk->succs.len; ++s) {
                uint32_t sb = blk->succs.data[s];
                if (sb < nb) live |= live_in[sb];
            }
            for (uint32_t j = blk->insts.len; j-- > 0u; ) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_T2_SWITCH_TBL && ins->op_count >= 2u &&
                    ins->ops[1].kind == MOP_JTABLE) {
                    const MJTable *jt = &mf->jtables.data[ins->ops[1].u.jtable_id];
                    if (jt->default_blk < nb) live |= live_in[jt->default_blk];
                    for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                        if (jt->targets[k] < nb) live |= live_in[jt->targets[k]];
                    }
                }
                live = t2_common_live_step_inst(ins, live);
            }
            if (live != live_in[b]) {
                live_in[b] = live;
                changed = true;
            }
        }
    }
    return live_in;
}

static inline uint64_t t2_common_cond_cmp_clobber_mask(const MInst *ins) {
    if (ins->op == MI_T2_BC) {
        return (ins->aux_id == 2u) ? (UINT64_C(1) << 12u) : 0u;
    }
    if (ins->op == MI_T2_BCI) {
        uint32_t imm = (uint32_t)ins->ops[1].u.imm;
        if (t2_common_is_mod_imm(imm) || (imm != 0u && t2_common_is_mod_imm(0u - imm))) return 0u;
        return UINT64_C(1) << t2_reg_num(t2_common_pick_tmp(ins->ops[0].u.preg, ins->ops[0].u.preg));
    }
    if (ins->op == MI_T2_TST_BR && ins->ops[1].kind == MOP_IMM) {
        if (t2_common_is_mod_imm((uint32_t)ins->ops[1].u.imm)) return 0u;
        return UINT64_C(1) << t2_reg_num(t2_common_pick_tmp(ins->ops[0].u.preg, ins->ops[0].u.preg));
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
            if (s32 > 0 && t2_common_is_mod_imm((uint32_t)s32)) return true;
            if (s32 < 0 && s32 > INT32_MIN && t2_common_is_mod_imm((uint32_t)(-(int64_t)s32))) return true;
            return ins->ops[0].u.preg != ins->ops[1].u.preg && ins->ops[0].u.preg != T2_SP;
        }
        case MI_T2_ANDI:
        case MI_T2_ORI:
        case MI_T2_XORI: {
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (t2_common_is_mod_imm(imm)) return true;
            if (ins->op != MI_T2_XORI && t2_common_is_mod_imm(~imm)) return true;
            if (ins->op == MI_T2_XORI && imm == 0xFFFFFFFFu) return true;
            if (ins->op == MI_T2_ANDI && (imm == 0xFFu || imm == 0xFFFFu ||
                (imm > 0u && imm != 0xFFFFFFFFu && (imm & (imm + 1u)) == 0u))) return true;
            return ins->ops[0].u.preg != ins->ops[1].u.preg;
        }
        case MI_T2_CMPI_SET: {
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            return t2_common_is_mod_imm(imm) || (imm != 0u && t2_common_is_mod_imm(0u - imm));
        }
        case MI_T2_CMP_SELECT: {
            if (ins->ops[2].kind != MOP_IMM) return true;
            uint32_t imm = (uint32_t)ins->ops[2].u.imm;
            if (ins->aux_id2 == 1u) return t2_common_is_mod_imm(imm);
            return t2_common_is_mod_imm(imm) || (imm != 0u && t2_common_is_mod_imm(0u - imm));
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

#endif /* PIR_BACKEND_THUMB2_COMMON_H */
