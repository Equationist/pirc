/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * RISC-V 64-bit (RV64IMAFD / LP64D) Frame Layout & Prologue/Epilogue Lowering.
 *
 * Frame layout (fp = s0 = incoming caller sp, sp always 16-byte aligned):
 *   [fp + 0, fp + ...]            : incoming stack arguments
 *   [fp - va_save_bytes .. fp - 8]: vararg GP save area (a[va_fixed_gp]..a7, 8B each)
 *   [fp - va_save - 8]            : saved ra (8B)
 *   [fp - va_save - 16]           : saved s0 / fp (8B)
 *   [fp - ...]                    : saved callee-saved GP (s1..s11, 8B) & FP (fs0..fs11, 8B)
 *   [fp - ...]                    : local allocas & spill slots
 *   [sp + 0 .. sp + out_args - 1] : outgoing stack args (when !has_alloca_dyn)
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"

#include <limits.h>
#include <stdlib.h>
#include <string.h>

#define RV32_FP_REG RV32_GP(8u)

static void emit_add_off(MInstVec *out, MPReg dst, MPReg base, int64_t off,
                         MPReg scratch, uint32_t loc) {
    pir_frame_emit_rv_add_off(out, 8u, -2048, 2047, dst, base, off, scratch, loc);
}

static void emit_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                            MPReg base, int64_t off, uint8_t width, bool is_signed,
                            MPReg addr_scratch, uint32_t loc) {
    bool is_fp = rv32_is_fp_preg(reg);
    MOpcode op = is_load ? (is_fp ? MI_RV32_FLD : MI_RV32_LD)
                         : (is_fp ? MI_RV32_FST : MI_RV32_ST);
    uint8_t mw = is_fp ? ((width == 4u) ? 4u : 8u)
                       : ((width == 1u || width == 2u || width == 4u) ? width : 8u);
    if (off >= -2048 && off <= 2047) {
        MInst m = minst_make_3(op, mw, loc,
                               is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                               mop_preg_use(base), mop_imm(off));
        m.is_signed = is_signed;
        PIR_VEC_PUSH(out, m);
        return;
    }
    MPReg addr = (is_load && !is_fp && reg != base) ? reg : addr_scratch;
    emit_add_off(out, addr, base, off, addr, loc);
    MInst m = minst_make_3(op, mw, loc,
                           is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                           mop_preg_use(addr), mop_imm(0));
    m.is_signed = is_signed;
    PIR_VEC_PUSH(out, m);
}

static void emit_vec_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                                MPReg base, int64_t off, uint8_t width, MVecArr arr,
                                MPReg addr_scratch, uint32_t loc) {
    MOpcode op = is_load ? MI_VEC_LD : MI_VEC_ST;
    MVecArr use_arr = (arr != MARR_NONE) ? arr
                    : (width == 8u) ? MARR_8B
                    : (width == 32u) ? MARR_32B
                    : (width == 64u) ? MARR_64B : MARR_16B;
    if (off >= -2048 && off <= 2047) {
        MInst m = minst_make_3(op, width, loc,
                               is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                               mop_preg_use(base), mop_imm(off));
        m.arr = use_arr;
        PIR_VEC_PUSH(out, m);
        return;
    }
    emit_add_off(out, addr_scratch, base, off, addr_scratch, loc);
    MInst m = minst_make_3(op, width, loc,
                           is_load ? mop_preg_def(reg) : mop_preg_use(reg),
                           mop_preg_use(addr_scratch), mop_imm(0));
    m.arr = use_arr;
    PIR_VEC_PUSH(out, m);
}

static void emit_sp_adj(MInstVec *out, int64_t delta, uint32_t loc) {
    if (delta == 0) return;
    emit_add_off(out, RV32_SP, RV32_SP, delta, RV32_SCRATCH_GP1, loc);
}

/* =========================================================================
 * Fast-Path Leaf Shrink-Wrapping (RV64 & LoongArch64)
 * =========================================================================
 * Same block-layout transformation as ARM64/x86_64 for SP-based frames:
 *   block 0: entry check (using caller-saved arg regs directly) -> bcc 1 / 2
 *   block 1: cloned early-return block (NO epilogue, pure `ret`)
 *   block 2: prologue + deferred callee-saved arg copies -> j (slow_orig + 2)
 *   blocks 3..N+1: original blocks 1..N-1 (with full epilogues preserved)
 */
#define RV64_SW_MPREG_NONE ((MPReg)0xFFu)
#define RV64_SW_MAX_B0     24u
#define RV64_SW_MAX_EARLY  8u
#define RV64_SW_MAX_COPIES 10u

static bool rv64_sw_is_cs_gp(MPReg p) {
    if (rv32_is_fp_preg(p)) return false;
    return p == RV32_S1 || (p >= RV32_GP(18u) && p <= RV32_GP(27u));
}

static bool rv64_sw_is_cs_fp(MPReg p) {
    if (!rv32_is_fp_preg(p)) return false;
    uint32_t r = rv32_reg_num(p);
    return (r >= 8u && r <= 9u) || (r >= 18u && r <= 27u);
}

static bool rv64_sw_is_safe_arg_gp(MPReg p) {
    if (rv32_is_fp_preg(p)) return false;
    return (p >= RV32_T0 && p <= RV32_T2) || (p >= RV32_A0 && p <= RV32_A7) || p == RV32_T3;
}

static bool rv64_sw_check_gp_reg(MPReg p, bool is_def) {
    if (p == RV32_ZERO) return !is_def;
    if (p == RV32_RA || p == RV32_SP || p == RV32_GP_REG || p == RV32_TP || p == RV32_S0 ||
        p == RV32_SCRATCH_GP0 || p == RV32_SCRATCH_GP1 || p == RV32_SCRATCH_GP2) {
        return false;
    }
    return true;
}

static bool rv64_sw_inst_allowed(const MInst *ins, bool allow_branch) {
    if (ins->is_call || ins->is_volatile) return false;
    if (ins->width >= 16u || ins->arr != MARR_NONE) return false;
    switch ((unsigned)ins->op) {
        case MI_NOP:
        case MI_COPY:
        case MI_RV32_LI:
        case MI_RV32_MV:
        case MI_RV32_LD:
        case MI_RV32_FLD:
        case MI_RV32_ADD:
        case MI_RV32_ADDI:
        case MI_RV32_SUB:
        case MI_RV32_AND:
        case MI_RV32_ANDI:
        case MI_RV32_OR:
        case MI_RV32_ORI:
        case MI_RV32_XOR:
        case MI_RV32_XORI:
        case MI_RV32_SLL:
        case MI_RV32_SLLI:
        case MI_RV32_SRL:
        case MI_RV32_SRLI:
        case MI_RV32_SRA:
        case MI_RV32_SRAI:
        case MI_RV32_SLT:
        case MI_RV32_SLTI:
        case MI_RV32_SLTU:
        case MI_RV32_SLTIU:
        case MI_RV32_SEQZ:
        case MI_RV32_SNEZ:
        case MI_RV32_FMV_RR:
            return true;
        case MI_RV32_BCC:
            return allow_branch;
        default:
            return false;
    }
}

/* Prove that `reg` is unconditionally overwritten before any read on entry to `blk_id`. */
static bool rv64_sw_reg_dead_on_entry(const MFunc *mf, uint32_t blk_id, MPReg reg) {
    for (uint32_t hop = 0u; hop < 2u; ++hop) {
        if (blk_id >= mf->blocks.len) return false;
        const MBlock *blk = &mf->blocks.data[blk_id];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_RV32_J && ins->op_count == 1u && ins->ops[0].kind == MOP_BLOCK) {
                blk_id = ins->ops[0].u.block_id;
                goto next_hop;
            }
            if (ins->is_call || ins->op == MI_RV32_CALL || ins->op == MI_RV32_CALL_IND ||
                ins->op == MI_RV32_TLS_ADDR || ins->op == MI_RV32_RET ||
                ins->op == MI_RV32_BCC || ins->op == MI_RV32_SWITCH_TBL) {
                return false;
            }
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use &&
                    ins->ops[k].u.preg == reg) {
                    return false;
                }
            }
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def &&
                    ins->ops[k].u.preg == reg) {
                    return true;
                }
            }
        }
        return false;
    next_hop:;
    }
    return false;
}

static bool rv64_sw_check_early_insts(const MBlock *blk, uint32_t count,
                                      const MPReg cs_map[32], uint32_t *clobbered_gp) {
    for (uint32_t j = 0u; j < count; ++j) {
        const MInst *ins = &blk->insts.data[j];
        if (!rv64_sw_inst_allowed(ins, false)) return false;

        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            const MOperand *op = &ins->ops[k];
            if (op->kind != MOP_PREG || !op->is_use) continue;
            MPReg p = op->u.preg;
            if (rv32_is_fp_preg(p)) {
                if (rv64_sw_is_cs_fp(p)) return false;
                continue;
            }
            if (!rv64_sw_check_gp_reg(p, false)) return false;
            if (rv64_sw_is_cs_gp(p)) {
                uint32_t r = rv32_reg_num(p);
                if (cs_map[r] == RV64_SW_MPREG_NONE) return false;
                uint32_t sr = rv32_reg_num(cs_map[r]);
                if ((*clobbered_gp & (1u << sr)) != 0u) return false;
            }
        }
        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            const MOperand *op = &ins->ops[k];
            if (op->kind != MOP_PREG || !op->is_def) continue;
            MPReg p = op->u.preg;
            if (rv32_is_fp_preg(p)) {
                if (rv64_sw_is_cs_fp(p)) return false;
                continue;
            }
            if (rv64_sw_is_cs_gp(p) || !rv64_sw_check_gp_reg(p, true)) return false;
            uint32_t r = rv32_reg_num(p);
            if (r < 32u) *clobbered_gp |= (1u << r);
        }
    }
    return true;
}

static bool rv64_sw_check_early_blk(const MFunc *mf, uint32_t cand_id,
                                    const MPReg cs_map[32], uint32_t *out_hop2) {
    *out_hop2 = UINT32_MAX;
    const MBlock *eb = &mf->blocks.data[cand_id];
    uint32_t elen = eb->insts.len;
    if (elen == 0u || elen > RV64_SW_MAX_EARLY) return false;

    uint32_t clobbered_gp = 0u;
    const MInst *last = &eb->insts.data[elen - 1u];
    if (last->op == MI_RV32_RET) {
        return rv64_sw_check_early_insts(eb, elen - 1u, cs_map, &clobbered_gp);
    }
    if (last->op == MI_RV32_J && last->op_count == 1u && last->ops[0].kind == MOP_BLOCK) {
        uint32_t nxt = last->ops[0].u.block_id;
        if (nxt == 0u || nxt == cand_id || nxt >= mf->blocks.len) return false;
        const MBlock *eb2 = &mf->blocks.data[nxt];
        uint32_t elen2 = eb2->insts.len;
        if (elen2 == 0u || (elen - 1u) + elen2 > RV64_SW_MAX_EARLY) return false;
        if (eb2->insts.data[elen2 - 1u].op != MI_RV32_RET) return false;
        if (!rv64_sw_check_early_insts(eb, elen - 1u, cs_map, &clobbered_gp)) return false;
        if (!rv64_sw_check_early_insts(eb2, elen2 - 1u, cs_map, &clobbered_gp)) return false;
        *out_hop2 = nxt;
        return true;
    }
    return false;
}

static void rv64_sw_rewrite_inst(MInst *ins, const MPReg cs_map[32], MPReg li_retarget) {
    for (uint32_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use) {
            MPReg p = ins->ops[k].u.preg;
            if (li_retarget != RV64_SW_MPREG_NONE && p == li_retarget) {
                ins->ops[k].u.preg = RV32_SCRATCH_GP0;
            } else if (rv64_sw_is_cs_gp(p)) {
                MPReg mapped = cs_map[rv32_reg_num(p)];
                if (mapped != RV64_SW_MPREG_NONE) {
                    ins->ops[k].u.preg = mapped;
                }
            }
        }
    }
}

static bool rv64_try_shrink_wrap(MFunc *mf, bool need_frame, bool use_fp, bool has_dbg,
                                 uint64_t total_frame) {
    if (!need_frame || use_fp || has_dbg || mf->dbg_vars.len > 0u ||
        mf->is_variadic || mf->has_alloca_dyn || mf->has_returns_twice_call ||
        total_frame == 0u || total_frame > 2047u || mf->blocks.len < 2u) {
        return false;
    }

    /* Block 0 must have no incoming edges from any block or jump table. */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id == 0u) {
                    return false;
                }
            }
        }
    }
    for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
        const MJTable *tbl = &mf->jtables.data[jt];
        for (uint32_t k = 0u; k < tbl->num_entries; ++k) {
            if (tbl->targets[k] == 0u) return false;
        }
    }

    const MBlock *b0 = &mf->blocks.data[0];
    uint32_t len0 = b0->insts.len;
    if (len0 < 2u || len0 > RV64_SW_MAX_B0) return false;

    const MInst *br_c = &b0->insts.data[len0 - 2u];
    const MInst *br_u = &b0->insts.data[len0 - 1u];
    if (br_c->op != MI_RV32_BCC || br_c->op_count != 4u || br_c->ops[3].kind != MOP_BLOCK ||
        br_u->op != MI_RV32_J || br_u->op_count != 1u || br_u->ops[0].kind != MOP_BLOCK) {
        return false;
    }
    uint32_t t_blk = br_c->ops[3].u.block_id;
    uint32_t f_blk = br_u->ops[0].u.block_id;
    if (t_blk == 0u || f_blk == 0u || t_blk == f_blk ||
        t_blk >= mf->blocks.len || f_blk >= mf->blocks.len) {
        return false;
    }

    MPReg cs_map[32];
    for (uint32_t r = 0u; r < 32u; ++r) cs_map[r] = RV64_SW_MPREG_NONE;
    bool     is_def_copy[RV64_SW_MAX_B0];
    memset(is_def_copy, 0, sizeof(is_def_copy));
    MInst    def_copies[RV64_SW_MAX_COPIES];
    uint32_t n_def_copies = 0u;
    uint32_t written_gp = 0u;
    uint32_t src_gp     = 0u;
    MPReg    li_retarget = RV64_SW_MPREG_NONE;

    for (uint32_t j = 0u; j + 1u < len0; ++j) {
        const MInst *ins = &b0->insts.data[j];
        bool is_last_br = (j + 2u == len0);
        if (!rv64_sw_inst_allowed(ins, is_last_br)) return false;

        if (!is_last_br && (ins->op == MI_COPY || ins->op == MI_RV32_MV) &&
            ins->op_count == 2u && ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
            rv64_sw_is_cs_gp(ins->ops[0].u.preg)) {
            MPReg d = ins->ops[0].u.preg;
            MPReg s = ins->ops[1].u.preg;
            uint32_t dn = rv32_reg_num(d);
            uint32_t sn = rv32_reg_num(s);
            if (!rv64_sw_is_safe_arg_gp(s) || cs_map[dn] != RV64_SW_MPREG_NONE ||
                (written_gp & (1u << sn)) != 0u || n_def_copies >= RV64_SW_MAX_COPIES) {
                return false;
            }
            cs_map[dn]     = s;
            is_def_copy[j] = true;
            src_gp        |= (1u << sn);
            def_copies[n_def_copies++] = *ins;
            continue;
        }

        /* Allow a colliding `li aX, imm` immediately before `bcc` (e.g. `mv s1, a0; li a0, 1; bge a0, s1`)
         * by retargeting it to RV32_SCRATCH_GP0 if `aX` is provably dead on both branch targets. */
        if (len0 >= 3u && j + 3u == len0 && ins->op == MI_RV32_LI && ins->op_count == 2u &&
            ins->ops[0].kind == MOP_PREG && rv64_sw_is_safe_arg_gp(ins->ops[0].u.preg)) {
            MPReg lr = ins->ops[0].u.preg;
            uint32_t rn = rv32_reg_num(lr);
            if ((src_gp & (1u << rn)) != 0u && (written_gp & (1u << rn)) == 0u &&
                li_retarget == RV64_SW_MPREG_NONE &&
                rv64_sw_reg_dead_on_entry(mf, t_blk, lr) &&
                rv64_sw_reg_dead_on_entry(mf, f_blk, lr)) {
                li_retarget = lr;
                continue;
            }
        }

        for (uint32_t k = 0u; k < ins->op_count; ++k) {
            const MOperand *op = &ins->ops[k];
            if (op->kind != MOP_PREG) continue;
            MPReg p = op->u.preg;
            if (rv32_is_fp_preg(p)) {
                if (rv64_sw_is_cs_fp(p)) return false;
                continue;
            }
            if (!rv64_sw_check_gp_reg(p, op->is_def)) return false;
            uint32_t r = rv32_reg_num(p);
            if (op->is_def) {
                if (rv64_sw_is_cs_gp(p)) return false;
                if (r < 32u && (src_gp & (1u << r)) != 0u) return false;
                if (r < 32u) written_gp |= (1u << r);
            }
            if (op->is_use && rv64_sw_is_cs_gp(p)) {
                if (cs_map[r] == RV64_SW_MPREG_NONE) return false;
            }
        }
    }
    if ((written_gp & src_gp) != 0u) return false;

    uint32_t early_orig = 0u, slow_orig = 0u, early_hop2 = UINT32_MAX;
    bool early_is_true = false;
    if (rv64_sw_check_early_blk(mf, t_blk, cs_map, &early_hop2)) {
        early_orig    = t_blk;
        slow_orig     = f_blk;
        early_is_true = true;
    } else if (rv64_sw_check_early_blk(mf, f_blk, cs_map, &early_hop2)) {
        early_orig    = f_blk;
        slow_orig     = t_blk;
        early_is_true = false;
    } else {
        return false;
    }

    MInstVec b0_new = {0};
    for (uint32_t j = 0u; j + 2u < len0; ++j) {
        if (is_def_copy[j]) continue;
        MInst mi = b0->insts.data[j];
        if (li_retarget != RV64_SW_MPREG_NONE && j + 3u == len0 && mi.op == MI_RV32_LI) {
            mi.ops[0].u.preg = RV32_SCRATCH_GP0;
        } else {
            rv64_sw_rewrite_inst(&mi, cs_map, RV64_SW_MPREG_NONE);
        }
        PIR_VEC_PUSH(&b0_new, mi);
    }
    MInst new_brc = *br_c;
    rv64_sw_rewrite_inst(&new_brc, cs_map, li_retarget);
    new_brc.ops[3].u.block_id = early_is_true ? 1u : 2u;
    PIR_VEC_PUSH(&b0_new, new_brc);
    MInst new_bru = *br_u;
    new_bru.ops[0].u.block_id = early_is_true ? 2u : 1u;
    PIR_VEC_PUSH(&b0_new, new_bru);

    MInstVec early_insts = {0};
    const MBlock *eb = &mf->blocks.data[early_orig];
    if (early_hop2 == UINT32_MAX) {
        for (uint32_t j = 0u; j < eb->insts.len; ++j) {
            MInst mi = eb->insts.data[j];
            rv64_sw_rewrite_inst(&mi, cs_map, RV64_SW_MPREG_NONE);
            PIR_VEC_PUSH(&early_insts, mi);
        }
    } else {
        for (uint32_t j = 0u; j + 1u < eb->insts.len; ++j) {
            MInst mi = eb->insts.data[j];
            rv64_sw_rewrite_inst(&mi, cs_map, RV64_SW_MPREG_NONE);
            PIR_VEC_PUSH(&early_insts, mi);
        }
        const MBlock *eb2 = &mf->blocks.data[early_hop2];
        for (uint32_t j = 0u; j < eb2->insts.len; ++j) {
            MInst mi = eb2->insts.data[j];
            rv64_sw_rewrite_inst(&mi, cs_map, RV64_SW_MPREG_NONE);
            PIR_VEC_PUSH(&early_insts, mi);
        }
    }

    MInstVec prol_insts = {0};
    for (uint32_t c = 0u; c < n_def_copies; ++c) {
        PIR_VEC_PUSH(&prol_insts, def_copies[c]);
    }
    PIR_VEC_PUSH(&prol_insts, minst_make_1(MI_RV32_J, 8u, 0u, mop_block(slow_orig + 2u)));

    uint32_t old_n = mf->blocks.len;
    MBlock zblk;
    memset(&zblk, 0, sizeof(zblk));
    PIR_VEC_PUSH(&mf->blocks, zblk);
    PIR_VEC_PUSH(&mf->blocks, zblk);
    memmove(&mf->blocks.data[3], &mf->blocks.data[1], (size_t)(old_n - 1u) * sizeof(MBlock));

    PIR_VEC_FREE(&mf->blocks.data[0].insts);
    mf->blocks.data[0].insts = b0_new;

    memset(&mf->blocks.data[1], 0, sizeof(MBlock));
    mf->blocks.data[1].id    = 1u;
    mf->blocks.data[1].label = "sw_early_ret";
    mf->blocks.data[1].insts = early_insts;

    memset(&mf->blocks.data[2], 0, sizeof(MBlock));
    mf->blocks.data[2].id    = 2u;
    mf->blocks.data[2].label = "sw_prologue";
    mf->blocks.data[2].insts = prol_insts;

    for (uint32_t b = 3u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        blk->id = b;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            for (uint32_t k = 0u; k < ins->op_count; ++k) {
                if (ins->ops[k].kind == MOP_BLOCK && ins->ops[k].u.block_id >= 1u) {
                    ins->ops[k].u.block_id += 2u;
                }
            }
        }
    }
    for (uint32_t jt = 0u; jt < mf->jtables.len; ++jt) {
        MJTable *tbl = &mf->jtables.data[jt];
        for (uint32_t k = 0u; k < tbl->num_entries; ++k) {
            if (tbl->targets[k] >= 1u) tbl->targets[k] += 2u;
        }
    }
    return true;
}

bool pir_rv64_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    MPReg cs_gp[16];
    uint32_t n_cs_gp = 0u;
    if ((mf->used_callee_gp_mask & (1u << 9u)) != 0u) cs_gp[n_cs_gp++] = RV32_S1;
    for (uint32_t r = 18u; r <= 27u; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) cs_gp[n_cs_gp++] = RV32_GP(r);
    }

    MPReg cs_fp[16];
    uint32_t n_cs_fp = 0u;
    for (uint32_t r = 8u; r <= 9u; ++r) {
        if ((mf->used_callee_fp_mask & (1u << r)) != 0u) cs_fp[n_cs_fp++] = RV32_FP(r);
    }
    for (uint32_t r = 18u; r <= 27u; ++r) {
        if ((mf->used_callee_fp_mask & (1u << r)) != 0u) cs_fp[n_cs_fp++] = RV32_FP(r);
    }

    uint64_t va_save_bytes = 0u;
    if (mf->is_variadic && mf->va_fixed_gp < 8u) {
        va_save_bytes = (uint64_t)(8u - mf->va_fixed_gp) * 8u;
    }

    bool has_dbg    = (mf->pir_fn && mf->pir_fn->dbg_id != PIR_INVALID_ID);
    bool need_frame = has_dbg || mf->has_calls || mf->has_alloca_dyn || mf->is_variadic ||
                      mf->slots.len > 0u || n_cs_gp > 0u || n_cs_fp > 0u ||
                      mf->max_out_args_bytes > 0u;
    bool need_ra    = mf->has_calls;
    bool use_fp     = has_dbg || mf->has_alloca_dyn || mf->is_variadic;

    uint64_t cur_neg = 0u;
    uint64_t total_frame = 0u;
    int64_t ra_off = 0, s0_off = 0;
    int64_t cs_gp_off[16];
    int64_t cs_fp_off[16];
    uint64_t static_out = mf->has_alloca_dyn ? 0u : mf->max_out_args_bytes;

    for (uint32_t attempt = 0u; attempt < 2u; ++attempt) {
        cur_neg = va_save_bytes;
        ra_off = 0;
        s0_off = 0;
        if (need_frame) {
            if (need_ra) { cur_neg += 8u; ra_off = -(int64_t)cur_neg; }
            if (use_fp)  { cur_neg += 8u; s0_off = -(int64_t)cur_neg; }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                cur_neg += 8u;
                cs_gp_off[i] = -(int64_t)cur_neg;
            }
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                cur_neg += 8u;
                cs_fp_off[i] = -(int64_t)cur_neg;
            }
            pir_frame_layout_slots_neg(mf, &cur_neg, 0, 1u, 16u, 64u);
        }
        total_frame = need_frame ? pir_frame_align_up_u64(cur_neg + static_out, 16u) : 0u;
        if (!need_frame || use_fp || total_frame <= 2047u) break;
        use_fp = true;
    }
    mf->local_frame_size = total_frame;
    mf->omit_fp = !(need_frame && use_fp);

    MPReg   frame_base = (need_frame && use_fp) ? RV32_FP_REG : RV32_SP;
    int64_t frame_bias = (need_frame && !use_fp) ? (int64_t)total_frame : 0;

    bool shrink_wrapped = rv64_try_shrink_wrap(mf, need_frame, use_fp, has_dbg, total_frame);
    uint32_t prologue_blk  = shrink_wrapped ? 2u : 0u;
    uint32_t early_ret_blk = shrink_wrapped ? 1u : UINT32_MAX;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == prologue_blk && need_frame) {
            emit_sp_adj(&out, -(int64_t)total_frame, 0u);
            if (use_fp) {
                if (need_ra) {
                    emit_mem_at_off(&out, false, RV32_RA, RV32_SP, (int64_t)total_frame + ra_off,
                                    8u, true, RV32_SCRATCH_GP1, 0u);
                }
                emit_mem_at_off(&out, false, RV32_FP_REG, RV32_SP, (int64_t)total_frame + s0_off,
                                8u, true, RV32_SCRATCH_GP1, 0u);
                emit_add_off(&out, RV32_FP_REG, RV32_SP, (int64_t)total_frame, RV32_SCRATCH_GP1, 0u);
            } else if (need_ra) {
                emit_mem_at_off(&out, false, RV32_RA, RV32_SP, frame_bias + ra_off,
                                8u, true, RV32_SCRATCH_GP1, 0u);
            }
            if (mf->is_variadic && mf->va_fixed_gp < 8u) {
                for (uint32_t r = mf->va_fixed_gp; r < 8u; ++r) {
                    int64_t off = -(int64_t)((8u - r) * 8u);
                    emit_mem_at_off(&out, false, RV32_GP(10u + r), RV32_FP_REG, off,
                                    8u, true, RV32_SCRATCH_GP1, 0u);
                }
            }
            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_mem_at_off(&out, false, cs_gp[i], frame_base, frame_bias + cs_gp_off[i],
                                8u, true, RV32_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                emit_mem_at_off(&out, false, cs_fp[i], frame_base, frame_bias + cs_fp_off[i],
                                8u, true, RV32_SCRATCH_GP1, 0u);
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) {
                continue;
            } else if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg, s = ins.ops[1].u.preg;
                if (d != s) {
                    if (ins.width >= 16u) {
                        /* Keep as MI_COPY width >= 16u for vector register copy
                         * (vori.b on LoongArch64 LSX, vmv1r.v on RV64 RVV). */
                        PIR_VEC_PUSH(&out, ins);
                    } else if (rv32_is_fp_preg(d)) {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_FMV_RR, ins.width == 4u ? 4u : 8u, loc,
                            mop_preg_def(d), mop_preg_use(s)));
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 8u, loc,
                            mop_preg_def(d), mop_preg_use(s)));
                    }
                }
            } else if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = frame_bias + mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                /* Spill loads (op_count==2) are 8B GP or 4B/8B/16B/32B/64B FP/vec; direct alloca loads carry width/is_signed/arr. */
                bool is_s = (ins.op_count >= 3u) ? ins.is_signed : true;
                uint8_t w = (ins.op_count >= 3u || rv32_is_fp_preg(dst)) ? ins.width : 8u;
                uint32_t o0 = out.len;
                if (w >= 16u || ins.arr != MARR_NONE) {
                    emit_vec_mem_at_off(&out, true, dst, frame_base, off, w, ins.arr, RV32_SCRATCH_GP1, loc);
                } else {
                    emit_mem_at_off(&out, true, dst, frame_base, off, w, is_s, RV32_SCRATCH_GP1, loc);
                }
                if (ins.is_volatile) {
                    for (uint32_t k = o0; k < out.len; ++k) out.data[k].is_volatile = true;
                }
            } else if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = frame_bias + mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                uint8_t w = (ins.op_count >= 3u || rv32_is_fp_preg(src)) ? ins.width : 8u;
                MPReg sc = (src == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP2 : RV32_SCRATCH_GP1;
                uint32_t o0 = out.len;
                if (w >= 16u || ins.arr != MARR_NONE) {
                    emit_vec_mem_at_off(&out, false, src, frame_base, off, w, ins.arr, sc, loc);
                } else {
                    emit_mem_at_off(&out, false, src, frame_base, off, w, false, sc, loc);
                }
                if (ins.is_volatile) {
                    for (uint32_t k = o0; k < out.len; ++k) out.data[k].is_volatile = true;
                }
            } else if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = frame_bias + mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u) ? ins.ops[2].u.imm : 0);
                emit_add_off(&out, dst, frame_base, off, RV32_SCRATCH_GP1, loc);
            } else if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = frame_bias + ins.ops[1].u.imm;
                if (ins.width >= 16u || ins.arr != MARR_NONE) {
                    emit_vec_mem_at_off(&out, true, dst, frame_base, off, ins.width, ins.arr, RV32_SCRATCH_GP1, loc);
                } else {
                    emit_mem_at_off(&out, true, dst, frame_base, off, ins.width, true, RV32_SCRATCH_GP1, loc);
                }
            } else if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                MPReg sc = (src == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP2 : RV32_SCRATCH_GP1;
                if (ins.width >= 16u || ins.arr != MARR_NONE) {
                    emit_vec_mem_at_off(&out, false, src, RV32_SP, ins.ops[1].u.imm, ins.width, ins.arr, sc, loc);
                } else {
                    emit_mem_at_off(&out, false, src, RV32_SP, ins.ops[1].u.imm, ins.width, false, sc, loc);
                }
            } else if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn) emit_sp_adj(&out, -ins.ops[0].u.imm, loc);
            } else if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) emit_sp_adj(&out, ins.ops[0].u.imm, loc);
            } else if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                int64_t va_off = (mf->va_fixed_gp < 8u)
                                 ? -(int64_t)((8u - mf->va_fixed_gp) * 8u)
                                 : (int64_t)mf->va_fixed_stack_bytes;
                MPReg tmp = (ap == RV32_SCRATCH_GP0) ? RV32_SCRATCH_GP1 : RV32_SCRATCH_GP0;
                emit_add_off(&out, tmp, RV32_FP_REG, va_off, tmp, loc);
                emit_mem_at_off(&out, false, tmp, ap, 0, 8u, false, RV32_SCRATCH_GP2, loc);
            } else if (ins.op == MI_RV32_RET) {
                if (need_frame && b != early_ret_blk) {
                    for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                        emit_mem_at_off(&out, true, cs_fp[i], frame_base, frame_bias + cs_fp_off[i],
                                        8u, true, RV32_SCRATCH_GP1, loc);
                    }
                    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                        emit_mem_at_off(&out, true, cs_gp[i], frame_base, frame_bias + cs_gp_off[i],
                                        8u, true, RV32_SCRATCH_GP1, loc);
                    }
                    if (need_ra) {
                        emit_mem_at_off(&out, true, RV32_RA, frame_base, frame_bias + ra_off,
                                        8u, true, RV32_SCRATCH_GP1, loc);
                    }
                    if (use_fp) {
                        if (!mf->has_alloca_dyn) {
                            emit_mem_at_off(&out, true, RV32_FP_REG, RV32_FP_REG, s0_off,
                                            8u, true, RV32_SCRATCH_GP1, loc);
                            emit_sp_adj(&out, (int64_t)total_frame, loc);
                        } else {
                            /* Load saved s0 BEFORE raising sp (RISC-V psABI forbids reading below sp). */
                            PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 8u, loc,
                                mop_preg_def(RV32_SCRATCH_GP0), mop_preg_use(RV32_FP_REG)));
                            emit_mem_at_off(&out, true, RV32_FP_REG, RV32_SCRATCH_GP0, s0_off,
                                            8u, true, RV32_SCRATCH_GP1, loc);
                            PIR_VEC_PUSH(&out, minst_make_2(MI_RV32_MV, 8u, loc,
                                mop_preg_def(RV32_SP), mop_preg_use(RV32_SCRATCH_GP0)));
                        }
                    } else {
                        emit_sp_adj(&out, (int64_t)total_frame, loc);
                    }
                }
                PIR_VEC_PUSH(&out, ins);
            } else {
                PIR_VEC_PUSH(&out, ins);
            }
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }

    /* Post-RA local peephole:
     *   1. Redundant 64-bit ADDI 0, self-MV/FMV, constant subword ext fold.
     *   2. Redundant addiw rd, rs, 0 (sext.w) when rs is already known sign-extended i32 in block.
     *   3. Copy propagation of single-use immediate MV tmp, src -> op(..., src) (e.g. mv t4, sp; add).
     *   4. Redundant LI with identical known constant in block.
     *   5. Dead pure defs overwritten before any read in the same block.
     *   6. Branch inversion for fallthrough & hot loop back-edges.
     */
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];

        /* Pass A: Forward tracking of known-sext32 and known-const GP pregs within block. */
        bool    sext32_known[32];
        bool    const_known[32];
        int64_t const_val[32];
        memset(sext32_known, 0, sizeof(sext32_known));
        memset(const_known, 0, sizeof(const_known));
        memset(const_val, 0, sizeof(const_val));
        sext32_known[0] = true;
        const_known[0]  = true;
        const_val[0]    = 0;

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;

            /* Eliminate self-MV / self-FMV / self-COPY. */
            if ((ins->op == MI_RV32_MV || ins->op == MI_RV32_FMV_RR || ins->op == MI_COPY) && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[0].u.preg == ins->ops[1].u.preg) {
                ins->op = MI_NOP;
                continue;
            }

            /* 64-bit ADDI rd, rs, 0 -> NOP or MV. */
            if (ins->op == MI_RV32_ADDI && ins->width == 8u && ins->op_count >= 3u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0) {
                if (ins->ops[0].u.preg == ins->ops[1].u.preg) {
                    ins->op = MI_NOP;
                    continue;
                }
                ins->op = MI_RV32_MV;
                ins->op_count = 2u;
            }

            /* Redundant 32-bit ADDIW rd, rs, 0 (sext.w) when rs is already known sext32. */
            if (ins->op == MI_RV32_ADDI && ins->width == 4u && ins->op_count >= 3u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0 &&
                !rv32_is_fp_preg(ins->ops[1].u.preg)) {
                uint32_t snum = rv32_reg_num(ins->ops[1].u.preg) & 31u;
                if (sext32_known[snum]) {
                    if (ins->ops[0].u.preg == ins->ops[1].u.preg) {
                        ins->op = MI_NOP;
                        continue;
                    }
                    ins->op = MI_RV32_MV;
                    ins->width = 8u;
                    ins->op_count = 2u;
                }
            }

            /* Fold LI r, imm; SLLI r, r, sh; SRAI/SRLI r, r, sh (sh=32,48,56) -> LI r, ext(imm). */
            if (ins->op == MI_RV32_LI && j + 2u < blk->insts.len &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_IMM) {
                MPReg r = ins->ops[0].u.preg;
                MInst *i1 = &blk->insts.data[j + 1u];
                MInst *i2 = &blk->insts.data[j + 2u];
                if (i1->op == MI_RV32_SLLI && i1->width == 8u &&
                    (i2->op == MI_RV32_SRAI || i2->op == MI_RV32_SRLI) && i2->width == 8u &&
                    i1->ops[0].kind == MOP_PREG && i1->ops[0].u.preg == r &&
                    i1->ops[1].kind == MOP_PREG && i1->ops[1].u.preg == r &&
                    i2->ops[0].kind == MOP_PREG && i2->ops[0].u.preg == r &&
                    i2->ops[1].kind == MOP_PREG && i2->ops[1].u.preg == r &&
                    i1->ops[2].kind == MOP_IMM && i2->ops[2].kind == MOP_IMM &&
                    i1->ops[2].u.imm == i2->ops[2].u.imm &&
                    (i1->ops[2].u.imm == 32 || i1->ops[2].u.imm == 48 || i1->ops[2].u.imm == 56)) {
                    uint64_t u = (uint64_t)ins->ops[1].u.imm;
                    int64_t nv;
                    if (i1->ops[2].u.imm == 32) {
                        nv = (i2->op == MI_RV32_SRAI) ? (int64_t)(int32_t)u : (int64_t)(uint32_t)u;
                    } else if (i1->ops[2].u.imm == 48) {
                        nv = (i2->op == MI_RV32_SRAI) ? (int64_t)(int16_t)u : (int64_t)(uint16_t)u;
                    } else {
                        nv = (i2->op == MI_RV32_SRAI) ? (int64_t)(int8_t)u : (int64_t)(uint8_t)u;
                    }
                    ins->ops[1].u.imm = nv;
                    i1->op = MI_NOP;
                    i2->op = MI_NOP;
                }
            }

            /* Redundant identical LI rd, imm when rd already holds imm. */
            if (ins->op == MI_RV32_LI && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_IMM &&
                !rv32_is_fp_preg(ins->ops[0].u.preg)) {
                uint32_t dnum = rv32_reg_num(ins->ops[0].u.preg) & 31u;
                if (const_known[dnum] && const_val[dnum] == ins->ops[1].u.imm) {
                    ins->op = MI_NOP;
                    continue;
                }
            }

            /* Update known state for defined registers. */
            if (ins->is_call) {
                /* Caller-saved regs clobbered (ra, t0..t6, a0..a7). */
                for (uint32_t r = 1u; r < 32u; ++r) {
                    if (r == 2u || r == 3u || r == 4u || r == 8u || r == 9u || (r >= 18u && r <= 27u)) {
                        continue;
                    }
                    sext32_known[r] = false;
                    const_known[r]  = false;
                }
                continue;
            }
            if (ins->op == MI_RV32_ATOMIC_RMW || ins->op == MI_RV32_ATOMIC_CAS ||
                ins->op == MI_RV32_SWITCH_TBL) {
                memset(sext32_known, 0, sizeof(sext32_known));
                memset(const_known, 0, sizeof(const_known));
                sext32_known[0] = true;
                const_known[0]  = true;
                continue;
            }

            if (ins->op >= MI_VEC_LD && ins->op <= MI_VEC_ABI_COPY) {
                for (uint32_t sr = 29u; sr <= 31u; ++sr) {
                    sext32_known[sr] = false;
                    const_known[sr]  = false;
                }
            }
            if ((ins->op == MI_RV32_SYM_ADDR && ins->op_count >= 2u &&
                 ins->ops[1].kind == MOP_SYM &&
                 (ins->ops[1].u.sym.offset < -2048 || ins->ops[1].u.sym.offset > 2047)) ||
                (ins->op == MI_RV32_FCVT_WU_F && mf->target &&
                 mf->target->arch == PIR_ARCH_LOONGARCH64)) {
                for (uint32_t sr = 30u; sr <= 31u; ++sr) {
                    sext32_known[sr] = false;
                    const_known[sr]  = false;
                }
            }

            if (ins->op_count > 0u && ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def &&
                !rv32_is_fp_preg(ins->ops[0].u.preg)) {
                uint32_t dnum = rv32_reg_num(ins->ops[0].u.preg) & 31u;
                if (dnum != 0u) {
                    bool new_sext = false;
                    bool new_c = false;
                    int64_t new_v = 0;
                    switch ((unsigned)ins->op) {
                        case MI_RV32_LI:
                            if (ins->ops[1].kind == MOP_IMM) {
                                new_c = true;
                                new_v = ins->ops[1].u.imm;
                                new_sext = (new_v >= INT32_MIN && new_v <= INT32_MAX);
                            }
                            break;
                        case MI_RV32_MV:
                            if (ins->ops[1].kind == MOP_PREG && !rv32_is_fp_preg(ins->ops[1].u.preg)) {
                                uint32_t snum = rv32_reg_num(ins->ops[1].u.preg) & 31u;
                                new_sext = sext32_known[snum];
                                new_c    = const_known[snum];
                                new_v    = const_val[snum];
                            }
                            break;
                        case MI_RV32_ADD: case MI_RV32_ADDI: case MI_RV32_SUB:
                        case MI_RV32_MUL: case MI_RV32_DIV:  case MI_RV32_DIVU:
                        case MI_RV32_REM: case MI_RV32_REMU:
                        case MI_RV32_SLL: case MI_RV32_SLLI:
                        case MI_RV32_SRL: case MI_RV32_SRLI:
                        case MI_RV32_SRA: case MI_RV32_SRAI:
                            new_sext = (ins->width == 4u);
                            break;
                        case MI_RV32_LD:
                            new_sext = (ins->width < 4u) || (ins->width == 4u && ins->is_signed);
                            break;
                        case MI_RV32_ANDI:
                            if (ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm >= 0) {
                                new_sext = true;
                            } else if (ins->ops[1].kind == MOP_PREG && !rv32_is_fp_preg(ins->ops[1].u.preg)) {
                                new_sext = sext32_known[rv32_reg_num(ins->ops[1].u.preg) & 31u];
                            }
                            break;
                        case MI_RV32_ORI: case MI_RV32_XORI:
                            if (ins->ops[1].kind == MOP_PREG && !rv32_is_fp_preg(ins->ops[1].u.preg)) {
                                new_sext = sext32_known[rv32_reg_num(ins->ops[1].u.preg) & 31u];
                            }
                            break;
                        case MI_RV32_AND: case MI_RV32_OR: case MI_RV32_XOR:
                            if (ins->ops[1].kind == MOP_PREG && ins->ops[2].kind == MOP_PREG &&
                                !rv32_is_fp_preg(ins->ops[1].u.preg) && !rv32_is_fp_preg(ins->ops[2].u.preg)) {
                                new_sext = sext32_known[rv32_reg_num(ins->ops[1].u.preg) & 31u] &&
                                           sext32_known[rv32_reg_num(ins->ops[2].u.preg) & 31u];
                            }
                            break;
                        case MI_RV32_SLT: case MI_RV32_SLTI: case MI_RV32_SLTU: case MI_RV32_SLTIU:
                        case MI_RV32_SEQZ: case MI_RV32_SNEZ:
                        case MI_RV32_FEQ: case MI_RV32_FLT: case MI_RV32_FLE:
                            new_sext = true;
                            break;
                        case MI_RV32_FCVT_W_F: case MI_RV32_FCVT_WU_F:
                            new_sext = (ins->aux_width == 4u);
                            break;
                        default:
                            break;
                    }
                    sext32_known[dnum] = new_sext;
                    const_known[dnum]  = new_c;
                    const_val[dnum]    = new_v;
                }
            }
        }

        /* Pass B: Immediate single-use MV forwarding (e.g. mv t4, sp; add a5, t4, a5 -> add a5, sp, a5). */
        for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
            MInst *m0 = &blk->insts.data[j];
            if (m0->op != MI_RV32_MV || m0->op_count < 2u ||
                m0->ops[0].kind != MOP_PREG || m0->ops[1].kind != MOP_PREG) continue;
            MPReg rd = m0->ops[0].u.preg;
            MPReg rs = m0->ops[1].u.preg;
            if (rd == RV32_SP || rd == RV32_ZERO || rd == rs || rv32_is_fp_preg(rd)) continue;
            /* Find next non-NOP instruction. */
            uint32_t nj = j + 1u;
            while (nj < blk->insts.len && blk->insts.data[nj].op == MI_NOP) nj++;
            if (nj >= blk->insts.len) continue;
            MInst *m1 = &blk->insts.data[nj];
            if (m1->is_call || m1->op == MI_RV32_RET || m1->op == MI_RV32_SWITCH_TBL ||
                m1->op == MI_RV32_ATOMIC_RMW || m1->op == MI_RV32_ATOMIC_CAS) continue;
            bool m1_uses_rd   = false;
            bool m1_defs_rd   = false;
            bool m1_defuse_rd = false;
            for (uint32_t k = 0u; k < m1->op_count; ++k) {
                if (m1->ops[k].kind == MOP_PREG && m1->ops[k].u.preg == rd) {
                    if (m1->ops[k].is_use) m1_uses_rd = true;
                    if (m1->ops[k].is_def) m1_defs_rd = true;
                    if (m1->ops[k].is_use && m1->ops[k].is_def) m1_defuse_rd = true;
                }
            }
            if (!m1_uses_rd || m1_defuse_rd) continue;
            /* Only forward if rd is dead after m1 (either redefined by m1, or overwritten before read in blk,
             * OR rd is a reserved scratch reg t4/t5/t6 which is never live across blocks). */
            bool rd_dead_after = m1_defs_rd ||
                (rd == RV32_SCRATCH_GP0 || rd == RV32_SCRATCH_GP1 || rd == RV32_SCRATCH_GP2);
            if (!rd_dead_after) {
                for (uint32_t k = nj + 1u; k < blk->insts.len; ++k) {
                    const MInst *nk = &blk->insts.data[k];
                    if (nk->op == MI_NOP) continue;
                    if (nk->is_call || nk->op == MI_RV32_BCC || nk->op == MI_RV32_J ||
                        nk->op == MI_RV32_RET || nk->op == MI_RV32_SWITCH_TBL ||
                        nk->op == MI_RV32_ATOMIC_RMW || nk->op == MI_RV32_ATOMIC_CAS) break;
                    bool reads = false, writes = false;
                    for (uint32_t opi = 0u; opi < nk->op_count; ++opi) {
                        if (nk->ops[opi].kind == MOP_PREG && nk->ops[opi].u.preg == rd) {
                            if (nk->ops[opi].is_use) reads = true;
                            if (nk->ops[opi].is_def) writes = true;
                        }
                    }
                    if (reads) break;
                    if (writes) { rd_dead_after = true; break; }
                }
            }
            if (!rd_dead_after) continue;
            /* If rd is scratch and not redefined by m1, verify no later inst in blk reads rd before write. */
            if (!m1_defs_rd && (rd == RV32_SCRATCH_GP0 || rd == RV32_SCRATCH_GP1 || rd == RV32_SCRATCH_GP2)) {
                bool later_read = false;
                for (uint32_t k = nj + 1u; k < blk->insts.len; ++k) {
                    const MInst *nk = &blk->insts.data[k];
                    if (nk->op == MI_NOP) continue;
                    bool reads = false, writes = false;
                    for (uint32_t opi = 0u; opi < nk->op_count; ++opi) {
                        if (nk->ops[opi].kind == MOP_PREG && nk->ops[opi].u.preg == rd) {
                            if (nk->ops[opi].is_use) reads = true;
                            if (nk->ops[opi].is_def) writes = true;
                        }
                    }
                    if (reads) { later_read = true; break; }
                    if (writes) break;
                }
                if (later_read) continue;
            }
            for (uint32_t k = 0u; k < m1->op_count; ++k) {
                if (m1->ops[k].kind == MOP_PREG && m1->ops[k].is_use && !m1->ops[k].is_def &&
                    m1->ops[k].u.preg == rd) {
                    m1->ops[k].u.preg = rs;
                }
            }
            m0->op = MI_NOP;
        }

        /* Pass C: Eliminate pure defs whose destination preg is overwritten before any read in this block. */
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op != MI_RV32_LI && ins->op != MI_RV32_MV && ins->op != MI_RV32_FMV_RR &&
                ins->op != MI_RV32_ADDI && ins->op != MI_RV32_ADD && ins->op != MI_RV32_SUB &&
                ins->op != MI_RV32_SLLI && ins->op != MI_RV32_SRLI && ins->op != MI_RV32_SRAI &&
                ins->op != MI_RV32_ANDI && ins->op != MI_RV32_ORI && ins->op != MI_RV32_XORI &&
                ins->op != MI_RV32_AND && ins->op != MI_RV32_OR && ins->op != MI_RV32_XOR &&
                ins->op != MI_RV32_SLT && ins->op != MI_RV32_SLTI &&
                ins->op != MI_RV32_SLTU && ins->op != MI_RV32_SLTIU &&
                ins->op != MI_RV32_SEQZ && ins->op != MI_RV32_SNEZ) continue;
            if (ins->op_count < 2u || ins->ops[0].kind != MOP_PREG || !ins->ops[0].is_def) continue;
            MPReg rd = ins->ops[0].u.preg;
            if (rd == RV32_SP || rd == RV32_ZERO) continue;
            bool overwritten = false;
            for (uint32_t k = j + 1u; k < blk->insts.len; ++k) {
                const MInst *ni = &blk->insts.data[k];
                if (ni->op == MI_NOP) continue;
                if (ni->is_call || ni->op == MI_RV32_BCC || ni->op == MI_RV32_J ||
                    ni->op == MI_RV32_RET || ni->op == MI_RV32_SWITCH_TBL ||
                    ni->op == MI_RV32_ATOMIC_RMW || ni->op == MI_RV32_ATOMIC_CAS) {
                    break;
                }
                bool reads_rd = false, writes_rd = false;
                for (uint32_t opi = 0u; opi < ni->op_count; ++opi) {
                    if (ni->ops[opi].kind == MOP_PREG && ni->ops[opi].u.preg == rd) {
                        if (ni->ops[opi].is_use) reads_rd = true;
                        if (ni->ops[opi].is_def) writes_rd = true;
                    }
                }
                if (reads_rd) break;
                if (writes_rd) { overwritten = true; break; }
            }
            if (overwritten) ins->op = MI_NOP;
        }

        /* Compact MI_NOPs out of block so branch-inversion sees adjacent BCC + J. */
        uint32_t wpos = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op != MI_NOP) {
                blk->insts.data[wpos++] = blk->insts.data[j];
            }
        }
        blk->insts.len = wpos;
    }

    /* Branch inversion: fallthrough to next_live block, or invert loop latches so hot backedge
     * is taken directly by BCC (skipping unconditional J on every loop iteration). */
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    uint32_t nb = mf->blocks.len;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (b > 0u && blk_skip[b]) continue;
        MBlock *blk = &mf->blocks.data[b];
        if (blk->insts.len < 2u) continue;
        MInst *bcc = &blk->insts.data[blk->insts.len - 2u];
        MInst *jmp = &blk->insts.data[blk->insts.len - 1u];
        if (bcc->op != MI_RV32_BCC || jmp->op != MI_RV32_J ||
            bcc->op_count < 4u || jmp->op_count < 1u) continue;
        uint32_t t_raw = bcc->ops[3].u.block_id;
        uint32_t f_raw = jmp->ops[0].u.block_id;
        uint32_t rt = blk_redir[t_raw];
        uint32_t rf = blk_redir[f_raw];
        if (rt == rf) {
            bcc->op = MI_NOP;
            continue;
        }
        uint32_t next_live = b + 1u;
        while (next_live < nb && blk_skip[next_live]) next_live++;
        bool want_invert = false;
        if (rt == next_live && rf != next_live) {
            want_invert = true;
        } else if (rt != next_live && rf != next_live &&
                   ((rf <= b && rt > b) || (rf == b && rt != b))) {
            want_invert = true;
        }
        if (want_invert) {
            bcc->ops[2].u.cond     = pir_asm_invert_cond(bcc->ops[2].u.cond);
            bcc->ops[3].u.block_id = f_raw;
            jmp->ops[0].u.block_id = t_raw;
        }
    }
    free(blk_redir);
    free(blk_skip);

    return true;
}
