/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_ARM_COMMON_H
#define PIR_BACKEND_ARM_COMMON_H

/*
 * Shared ARM32 / Thumb-2 / Thumb-1 post-RA & ISel helpers:
 *   - 64-bit GP (r0..r15) + VFP (s0..s31) register bitmask & backward liveness
 *   - Branch / post-increment / pure-def predicates
 *   - Scratch register picker (r12/r11/r10)
 *   - ARM32 A32 imm12 and Thumb-2 modified immediate encoders/predicates
 */

#include "backend/mir.h"
#include "target/target.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>

/* Conservative return-live mask: r0..r3, r4..r11, sp, lr, s0..s7, s16..s31. */
#define ARM_RET_LIVE_ALL (UINT64_C(0x6FFF) | (UINT64_C(0xFFFF00FF) << 32u))

static inline MPReg arm_pick_tmp(MPReg avoid1, MPReg avoid2) {
    if (T2_R12 != avoid1 && T2_R12 != avoid2) return T2_R12;
    if (T2_R11 != avoid1 && T2_R11 != avoid2) return T2_R11;
    return T2_R10;
}

static inline bool arm32_encode_imm12(uint32_t v, uint32_t *out_imm12) {
    for (uint32_t rot = 0u; rot < 32u; rot += 2u) {
        uint32_t r = (rot == 0u) ? v : ((v << rot) | (v >> (32u - rot)));
        if (r <= 0xFFu) {
            if (out_imm12) *out_imm12 = ((rot >> 1u) << 8u) | r;
            return true;
        }
    }
    return false;
}

static inline bool arm32_is_imm12(uint32_t v) {
    return arm32_encode_imm12(v, NULL);
}

static inline bool t2_encode_mod_imm(uint32_t v, uint32_t *out_imm12) {
    if (v <= 0xFFu) {
        if (out_imm12) *out_imm12 = v;
        return true;
    }
    if ((v & 0xFF00FF00u) == 0u && (v & 0xFFu) == ((v >> 16u) & 0xFFu)) {
        if (out_imm12) *out_imm12 = 0x100u | (v & 0xFFu);
        return true;
    }
    if ((v & 0x00FF00FFu) == 0u && ((v >> 8u) & 0xFFu) == ((v >> 24u) & 0xFFu)) {
        if (out_imm12) *out_imm12 = 0x200u | ((v >> 8u) & 0xFFu);
        return true;
    }
    uint32_t b = v & 0xFFu;
    if (v == (b | (b << 8u) | (b << 16u) | (b << 24u))) {
        if (out_imm12) *out_imm12 = 0x300u | b;
        return true;
    }
    uint32_t clz = 0u;
    for (uint32_t bit = 31u; bit > 0u; --bit) {
        if ((v & (UINT32_C(1) << bit)) != 0u) break;
        clz++;
    }
    if (clz <= 23u && (v & ~(UINT32_C(0xFF000000) >> clz)) == 0u) {
        if (out_imm12) {
            uint32_t rot = clz + 8u;
            uint32_t abcdefg = ((v << clz) >> 24u) & 0x7Fu;
            *out_imm12 = (rot << 7u) | abcdefg;
        }
        return true;
    }
    return false;
}

static inline bool t2_is_mod_imm(uint32_t v) {
    return t2_encode_mod_imm(v, NULL);
}

static inline bool arm_is_cond_br(MOpcode op, uint8_t *out_tgt_idx) {
    switch ((unsigned)op) {
        case MI_T2_BC:
        case MI_T2_BCI:
        case MI_T2_FBC:
        case MI_T2_TST_BR:
            *out_tgt_idx = 3u;
            return true;
        case MI_T2_BR_Z:
        case MI_T2_BR_NZ:
            *out_tgt_idx = 1u;
            return true;
        default:
            return false;
    }
}

static inline uint64_t arm_preg_bit(MPReg r, bool is_wide_fp) {
    if (r < 16u) return UINT64_C(1) << r;
    if (r >= 48u && r < 64u) return UINT64_C(1) << (32u + (uint32_t)(r - 48u) * 2u + 1u);
    if (r >= 32u && r < 48u) {
        uint32_t s = (uint32_t)(r - 32u) * 2u;
        return (is_wide_fp ? UINT64_C(3) : UINT64_C(1)) << (32u + s);
    }
    return 0u;
}

static inline uint64_t arm_ret_live_mask(const MFunc *mf) {
    uint64_t base = UINT64_C(0x6FF0) | (UINT64_C(0xFFFF0000) << 32u); /* r4..r11, sp, lr, s16..s31 */
    if (!mf->pir_fn || mf->pir_fn->ret_count >= 2u ||
        mf->pir_fn->cabi_ret.kind != PIR_CABI_RET_NONE) {
        return base | UINT64_C(0x000F) | (UINT64_C(0x000000FF) << 32u);
    }
    PirType rt = mf->pir_fn->ret_type;
    if (rt.kind == PIR_TYPE_SCALAR) {
        switch (rt.u.scalar) {
            case PIR_SCALAR_VOID: return base;
            case PIR_SCALAR_I8: case PIR_SCALAR_I16: case PIR_SCALAR_I32:
            case PIR_SCALAR_PTR: case PIR_SCALAR_IPTR: case PIR_SCALAR_VALIST:
                return base | UINT64_C(0x0001);
            case PIR_SCALAR_I64:
                return base | UINT64_C(0x0003);
            case PIR_SCALAR_F16: case PIR_SCALAR_F32:
                return base | ((mf->target->caps.has_hw_fp && !mf->is_variadic)
                               ? (UINT64_C(1) << 32u) : UINT64_C(0x0001));
            case PIR_SCALAR_F64:
                return base | ((mf->target->caps.has_hw_fp && !mf->is_variadic)
                               ? (UINT64_C(3) << 32u) : UINT64_C(0x0003));
            case PIR_SCALAR_I128:
                return base | UINT64_C(0x000F);
        }
    }
    return base | UINT64_C(0x000F) | (UINT64_C(0x000000FF) << 32u);
}

static inline uint64_t arm_live_step_inst(const MInst *ins, uint64_t live, uint64_t ret_live) {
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
                live |= arm_preg_bit(ins->ops[0].u.preg, false);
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
                    live &= ~arm_preg_bit(ins->ops[k].u.preg, fp_def_w);
                }
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use) {
                    live |= arm_preg_bit(ins->ops[k].u.preg, fp_use_w);
                }
            }
            return live;
        }
    }
}

static inline uint64_t *arm_compute_live_in(const MFunc *mf, uint64_t ret_live) {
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
                live = arm_live_step_inst(ins, live, ret_live);
            }
            if (live != live_in[b]) {
                live_in[b] = live;
                changed = true;
            }
        }
    }
    return live_in;
}

static inline bool arm_is_pure_def_op(MOpcode op) {
    switch ((unsigned)op) {
        case MI_T2_LI: case MI_T2_MOV: case MI_T2_SYM_ADDR:
        case MI_T2_ADD: case MI_T2_ADDI: case MI_T2_SUB: case MI_T2_NEG:
        case MI_T2_MUL: case MI_T2_MLA: case MI_T2_MLS:
        case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR:
        case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
        case MI_T2_EXT: case MI_T2_BITOP:
        case MI_T2_CMP_SET: case MI_T2_CMPI_SET:
        case MI_T2_SELECT: case MI_T2_CMP_SELECT:
        case MI_T2_VMOV_F: case MI_T2_LOAD_IMM_FP:
            return true;
        default:
            return false;
    }
}

static inline bool arm_inst_stops_postinc_scan(const MInst *cand, MPReg rn) {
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
        if (cand->ops[k].kind == MOP_PREG && cand->ops[k].u.preg == rn) return true;
    }
    return false;
}

#endif /* PIR_BACKEND_ARM_COMMON_H */
