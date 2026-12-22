/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_THUMB1_COMMON_H
#define PIR_BACKEND_THUMB1_COMMON_H

/*
 * Shared ARMv6-M Thumb-1 analysis helpers used by both thumb1_asm.c and
 * thumb1_encode.c:
 *   - Low-register & bitmask predicates
 *   - Post-RA GP liveness analysis
 *   - Fixed FP-to-SP offset verification & conservative instruction byte bounds
 *   - High-register substitution helpers for block-local caching
 */

#include "backend/mir.h"

#include <stdlib.h>

static inline bool t1_is_lo(MPReg r) {
    return t2_reg_num(r) < 8u;
}

static inline uint32_t t1_reg_bit(MPReg r) {
    return 1u << (t2_reg_num(r) & 15u);
}

static inline uint32_t t1_ret_live_mask(const MFunc *mf) {
    /* Callee-saved r4..r11 + sp(13) + lr(14) = 0x6FF0, plus actual return regs in r0..r3. */
    uint32_t base = 0x6FF0u;
    if (!mf->pir_fn || mf->pir_fn->ret_count >= 2u ||
        mf->pir_fn->cabi_ret.kind != PIR_CABI_RET_NONE) {
        return base | 0x000Fu;
    }
    PirType rt = mf->pir_fn->ret_type;
    if (rt.kind == PIR_TYPE_SCALAR) {
        switch (rt.u.scalar) {
            case PIR_SCALAR_VOID: return base;
            case PIR_SCALAR_I8: case PIR_SCALAR_I16: case PIR_SCALAR_I32:
            case PIR_SCALAR_F16: case PIR_SCALAR_F32: case PIR_SCALAR_PTR:
            case PIR_SCALAR_IPTR: case PIR_SCALAR_VALIST:
                return base | 0x0001u; /* r0 only */
            case PIR_SCALAR_I64: case PIR_SCALAR_F64:
                return base | 0x0003u; /* r0, r1 */
            case PIR_SCALAR_I128:
                return base | 0x000Fu; /* r0..r3 */
        }
    }
    return base | 0x000Fu;
}

static inline uint32_t t1_live_step_inst(const MInst *ins, uint32_t live, uint32_t ret_live) {
    const uint32_t call_clob = 0x500Fu; /* r0..r3, r12, lr */
    const uint32_t call_use  = 0x200Fu; /* r0..r3, sp */
    switch ((unsigned)ins->op) {
        case MI_T2_RET:
            return live | ret_live;
        case MI_T2_TRAP:
            return 0xFFFFu;
        case MI_T2_POP: {
            uint32_t m = (uint32_t)ins->ops[0].u.imm;
            if (m & (1u << 15u)) live |= ret_live;
            live &= ~(m & 0xFFFFu);
            return live | (1u << 13u);
        }
        case MI_T2_PUSH: {
            uint32_t m = (uint32_t)ins->ops[0].u.imm;
            return live | (m & 0xFFFFu) | (1u << 13u);
        }
        case MI_T2_CALL:
        case MI_T2_CALL_IND:
            live = (live & ~call_clob) | call_use;
            if (ins->op == MI_T2_CALL_IND && ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_PREG) {
                live |= t1_reg_bit(ins->ops[0].u.preg);
            }
            return live;
        case MI_T2_ADJ_SP:
            return live | (1u << 13u);
        default: {
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def && !ins->ops[k].is_use) {
                    live &= ~t1_reg_bit(ins->ops[k].u.preg);
                }
            }
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use) {
                    live |= t1_reg_bit(ins->ops[k].u.preg);
                }
            }
            return live;
        }
    }
}

static inline uint32_t *t1_compute_live_in(const MFunc *mf, uint32_t ret_live) {
    uint32_t nb = mf->blocks.len;
    uint32_t *live_in = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    if (!live_in) abort();

    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t b = nb; b-- > 0u; ) {
            const MBlock *blk = &mf->blocks.data[b];
            uint32_t live = 0u;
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
                live = t1_live_step_inst(ins, live, ret_live);
            }
            if (live != live_in[b]) {
                live_in[b] = live;
                changed = true;
            }
        }
    }
    return live_in;
}

static inline bool t1_is_pure_def_op(MOpcode op) {
    switch ((unsigned)op) {
        case MI_T2_LI: case MI_T2_MOV: case MI_T2_SYM_ADDR:
        case MI_T2_ADD: case MI_T2_ADDI: case MI_T2_SUB: case MI_T2_NEG:
        case MI_T2_MUL: case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR:
        case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
        case MI_T2_EXT:
        case MI_T2_CMP_SET: case MI_T2_CMPI_SET:
        case MI_T2_SELECT: case MI_T2_CMP_SELECT:
            return true;
        default:
            return false;
    }
}

static inline bool t1_is_cond_br(MOpcode op, uint8_t *out_tgt_idx) {
    switch ((unsigned)op) {
        case MI_T2_BC: case MI_T2_BCI: case MI_T2_TST_BR:
            *out_tgt_idx = 3u;
            return true;
        case MI_T2_BR_Z: case MI_T2_BR_NZ:
            *out_tgt_idx = 1u;
            return true;
        default:
            return false;
    }
}

/* Verify whether r7 (FP) maintains a fixed known offset from sp across the function body. */
static inline bool t1_check_fixed_fp(const MFunc *mf, uint32_t *out_saved_lo) {
    *out_saved_lo = 0u;
    if (mf->blocks.len == 0u) return false;

    const MBlock *b0 = &mf->blocks.data[0];
    for (uint32_t j = 0u; j < b0->insts.len && j < 4u; ++j) {
        const MInst *ins = &b0->insts.data[j];
        if (ins->op == MI_T2_PUSH) {
            uint32_t m = (uint32_t)ins->ops[0].u.imm;
            if ((m & 0x000Fu) != 0x000Fu) { /* ignore variadic r0..r3 push */
                *out_saved_lo |= (m & 0x00F0u); /* r4..r7 */
            }
        }
    }

    if (mf->has_alloca_dyn || mf->local_frame_size == 0u) return false;
    int64_t expected_sp_from_fp = -(int64_t)mf->local_frame_size;

    bool saw_fp_init = false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        int64_t sp_delta = (b == 0u) ? 0 : expected_sp_from_fp;
        bool in_epilogue = false;
        bool valid = (b > 0u);
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (b == 0u && !saw_fp_init && ins->op == MI_T2_MOV &&
                ins->ops[0].u.preg == T2_FP_REG && ins->ops[1].u.preg == T2_SP) {
                saw_fp_init = true;
                valid = true;
                sp_delta = 0;
                continue;
            }
            if (ins->op == MI_T2_MOV && ins->ops[0].u.preg == T2_SP &&
                ins->ops[1].u.preg == T2_FP_REG) {
                in_epilogue = true;
                valid = false;
                continue;
            }
            if (ins->op == MI_T2_POP || ins->op == MI_T2_RET || ins->op == MI_T2_TRAP) {
                in_epilogue = true;
                valid = false;
                continue;
            }
            if (ins->op == MI_T2_PUSH) {
                if (b == 0u && !saw_fp_init) continue;
                return false;
            }
            if (ins->op == MI_T2_ADJ_SP) {
                if (valid) sp_delta += ins->ops[0].u.imm;
                continue;
            }
            /* Reject any other instruction that defines SP or FP (r7). */
            for (uint8_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
                    MPReg r = ins->ops[k].u.preg;
                    if (r == T2_SP || r == T2_FP_REG) return false;
                }
            }
        }
        if (!in_epilogue && (!valid || sp_delta != expected_sp_from_fp)) {
            return false;
        }
    }
    if (saw_fp_init) {
        *out_saved_lo &= ~0x0080u; /* r7 is FP, never a scratch */
    }
    return saw_fp_init;
}

/* Conservative upper bound on bytes emitted for one MIR instruction in Thumb-1. */
static inline uint32_t t1_max_inst_bytes(bool has_fixed_fp, const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP: return 0u;
        case MI_T2_MOV: return (ins->ops[0].u.preg == ins->ops[1].u.preg) ? 0u : 2u;
        case MI_T2_LI: {
            uint32_t v = (uint32_t)ins->ops[1].u.imm;
            uint32_t core = (v <= 255u) ? 2u : (v >= 0xFFFFFF00u) ? 4u : 8u;
            return t1_is_lo(ins->ops[0].u.preg) ? core : (core + 6u);
        }
        case MI_T2_SYM_ADDR:
            if (t1_is_lo(ins->ops[0].u.preg) && ins->op_count >= 2u &&
                ins->ops[1].kind == MOP_SYM && !ins->ops[1].u.sym.is_tls &&
                !ins->ops[1].u.sym.use_got && ins->ops[1].u.sym.offset == 0) {
                return 6u; /* 2B ldr [pc,#imm] + 4B literal pool slot */
            }
            return 28u;
        case MI_T2_LD: case MI_T2_ST: {
            MPReg r = ins->ops[0].u.preg, b = ins->ops[1].u.preg;
            int64_t d = ins->ops[2].u.imm;
            if (has_fixed_fp && b == T2_FP_REG) {
                int64_t sd = d + (int64_t)mf->local_frame_size;
                if (ins->width == 4u && sd >= 0 && sd <= 1016 && (sd & 3) == 0) {
                    return t1_is_lo(r) ? 2u : 10u;
                }
            }
            if (b == T2_SP && ins->width == 4u && d >= 0 && d <= 1016 && (d & 3) == 0) {
                return t1_is_lo(r) ? 2u : 10u;
            }
            if (t1_is_lo(r) && t1_is_lo(b) && d >= 0 && !ins->is_signed &&
                ((ins->width == 4u && d <= 124 && (d & 3) == 0) ||
                 (ins->width == 2u && d <= 62  && (d & 1) == 0) ||
                 (ins->width == 1u && d <= 31))) {
                return 2u;
            }
            return 26u;
        }
        case MI_T2_LD_IDX: case MI_T2_ST_IDX:
            return (t1_is_lo(ins->ops[0].u.preg) && t1_is_lo(ins->ops[1].u.preg) &&
                    t1_is_lo(ins->ops[2].u.preg)) ? 2u : 16u;
        case MI_T2_PUSH: return 26u;
        case MI_T2_POP:  return 28u;
        case MI_T2_ADJ_SP: {
            int32_t s32 = (int32_t)ins->ops[0].u.imm;
            if (s32 >= -508 && s32 <= 508 && ((s32 < 0 ? -s32 : s32) & 3) == 0) return 2u;
            return 20u;
        }
        case MI_T2_ADD: case MI_T2_SUB:
            if (ins->aux_id == 6u) return 32u;
            return (t1_is_lo(ins->ops[0].u.preg) && t1_is_lo(ins->ops[1].u.preg) &&
                    t1_is_lo(ins->ops[2].u.preg)) ? 2u : 16u;
        case MI_T2_MUL: case MI_T2_AND: case MI_T2_OR: case MI_T2_XOR:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
            return (t1_is_lo(ins->ops[0].u.preg) && t1_is_lo(ins->ops[1].u.preg) &&
                    t1_is_lo(ins->ops[2].u.preg)) ? 4u : 18u;
        case MI_T2_DIV: return 4u;
        case MI_T2_ADDI:
            return (t1_is_lo(ins->ops[0].u.preg) && t1_is_lo(ins->ops[1].u.preg) &&
                    ins->ops[2].u.imm >= -7 && ins->ops[2].u.imm <= 7) ? 2u : 20u;
        case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI:
            return (t1_is_lo(ins->ops[0].u.preg) && t1_is_lo(ins->ops[1].u.preg) &&
                    ins->op == MI_T2_ANDI &&
                    (ins->ops[2].u.imm == 0xFF || ins->ops[2].u.imm == 0xFFFF)) ? 2u : 22u;
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
            if (ins->op == MI_T2_LSRI && ins->aux_id == 1u) {
                return (t1_is_lo(ins->ops[0].u.preg) && t1_is_lo(ins->ops[1].u.preg)) ? 10u : 20u;
            }
            return (t1_is_lo(ins->ops[0].u.preg) && t1_is_lo(ins->ops[1].u.preg)) ? 2u : 14u;
        case MI_T2_EXT: case MI_T2_NEG:
            return (t1_is_lo(ins->ops[0].u.preg) && t1_is_lo(ins->ops[1].u.preg)) ? 2u : 14u;
        case MI_T2_CMP_SET: case MI_T2_CMPI_SET: return 24u;
        case MI_T2_SELECT: case MI_T2_CMP_SELECT: return 24u;
        case MI_T2_B: return 14u;
        case MI_T2_BC:
            if (ins->aux_id != 0u) return 36u;
            return 28u;
        case MI_T2_BCI: case MI_T2_BR_Z: case MI_T2_BR_NZ:
            return 28u;
        case MI_T2_TST_BR: return 30u;
        case MI_T2_CALL: return 4u;
        case MI_T2_CALL_IND: case MI_T2_RET: return 2u;
        case MI_T2_TRAP: return 4u;
        case MI_T2_SWITCH_TBL: {
            const MJTable *jt = &mf->jtables.data[ins->ops[1].u.jtable_id];
            return 48u + jt->num_entries * 4u;
        }
        case MI_T2_DMB: return 4u;
        case MI_T2_ATOMIC_LD: return 24u;
        case MI_T2_ATOMIC_ST: return 28u;
        case MI_T2_ATOMIC_RMW: return 36u;
        case MI_T2_ATOMIC_CAS: return 44u;
        default: return 24u;
    }
}

static inline bool t1_can_subst_hi_use(const MInst *ins, MPReg hi) {
    if ((ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) && ins->aux_id == 6u) return false;
    if (ins->op == MI_T2_BC && ins->aux_id != 0u) return false;
    switch ((unsigned)ins->op) {
        case MI_T2_MOV:
        case MI_T2_ADD: case MI_T2_SUB: case MI_T2_MUL:
        case MI_T2_AND: case MI_T2_OR:  case MI_T2_XOR:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_ADDI: case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
        case MI_T2_EXT: case MI_T2_NEG:
        case MI_T2_LD: case MI_T2_ST: case MI_T2_LD_IDX: case MI_T2_ST_IDX:
        case MI_T2_BC: case MI_T2_BCI: case MI_T2_TST_BR:
        case MI_T2_BR_Z: case MI_T2_BR_NZ:
        case MI_T2_CMP_SET: case MI_T2_CMPI_SET:
            break;
        default:
            return false;
    }
    bool found = false;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].u.preg == hi) {
            if (ins->ops[k].is_def) return false; /* don't alias if also def'd */
            found = true;
        }
    }
    return found;
}

static inline bool t1_can_subst_hi_def(const MInst *ins, MPReg hi) {
    if ((ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) && ins->aux_id == 6u) return false;
    switch ((unsigned)ins->op) {
        case MI_T2_LI: case MI_T2_MOV: case MI_T2_LD: case MI_T2_LD_IDX:
        case MI_T2_SYM_ADDR:
        case MI_T2_ADD: case MI_T2_SUB: case MI_T2_MUL:
        case MI_T2_AND: case MI_T2_OR:  case MI_T2_XOR:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_ADDI: case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
        case MI_T2_EXT: case MI_T2_NEG:
        case MI_T2_CMP_SET: case MI_T2_CMPI_SET:
            break;
        default:
            return false;
    }
    if (ins->op_count < 1u || ins->ops[0].kind != MOP_PREG || !ins->ops[0].is_def ||
        ins->ops[0].u.preg != hi) {
        return false;
    }
    for (uint8_t k = 1u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].u.preg == hi) return false;
    }
    return true;
}

static inline bool t1_is_hi_gp(MPReg r) {
    uint32_t rn = t2_reg_num(r);
    return rn >= 8u && rn <= 12u;
}

static inline bool t1_can_subst_hi_rmw(const MInst *ins, MPReg hi) {
    if ((ins->op == MI_T2_ADD || ins->op == MI_T2_SUB) && ins->aux_id != 0u) return false;
    switch ((unsigned)ins->op) {
        case MI_T2_ADD: case MI_T2_SUB: case MI_T2_MUL:
        case MI_T2_AND: case MI_T2_OR:  case MI_T2_XOR:
        case MI_T2_SHL: case MI_T2_LSR: case MI_T2_ASR:
        case MI_T2_ADDI: case MI_T2_ANDI: case MI_T2_ORI: case MI_T2_XORI:
        case MI_T2_SHLI: case MI_T2_LSRI: case MI_T2_ASRI:
        case MI_T2_EXT: case MI_T2_NEG:
            break;
        default:
            return false;
    }
    if (ins->op_count < 2u || ins->ops[0].kind != MOP_PREG || !ins->ops[0].is_def ||
        ins->ops[0].u.preg != hi) {
        return false;
    }
    bool has_use = false;
    for (uint8_t k = 1u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].u.preg == hi) has_use = true;
    }
    return has_use;
}

static inline MInst t1_replace_reg(const MInst *ins, MPReg old_r, MPReg new_r,
                                   bool defs, bool uses) {
    MInst copy = *ins;
    for (uint8_t k = 0u; k < copy.op_count; ++k) {
        if (copy.ops[k].kind == MOP_PREG && copy.ops[k].u.preg == old_r) {
            if ((defs && copy.ops[k].is_def) || (uses && copy.ops[k].is_use)) {
                copy.ops[k].u.preg = new_r;
            }
        }
    }
    return copy;
}

static inline uint32_t t1_inst_all_regs(const MInst *ins) {
    uint32_t m = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG) m |= t1_reg_bit(ins->ops[k].u.preg);
    }
    return m;
}

#endif /* PIR_BACKEND_THUMB1_COMMON_H */
