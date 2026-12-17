/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * STMicroelectronics STM8 Frame Layout, Prologue/Epilogue Lowering & Post-RA Peepholes.
 *
 * STM8 hardware stack convention:
 *   - 16-bit SP points 1 byte BELOW top-of-stack ([SP + 1] is TOS).
 *   - CALL pushes 2-byte PC at [SP+1..SP+2]; incoming stack args begin at [SP+3].
 *
 * Frame layout WITHOUT FP (!use_fp; base = hardware SP):
 *   [SP + 1 .. SP + static_out]                                  : outgoing stack args
 *   [SP + 1 + static_out .. SP + sub_sp_sz]                      : local allocas & spills
 *       (small slots <= 16B placed closest to SP to hit 2-byte (off8, SP) addressing!)
 *   [SP + 1 + sub_sp_sz .. SP + sub_sp_sz + saved_cs_sz]         : saved callee-saved regs
 *   [SP + 1 + sub_sp_sz + saved_cs_sz .. +2]                     : 2-byte return address
 *   [SP + 3 + sub_sp_sz + saved_cs_sz ..]                        : incoming stack args
 *
 * Frame layout WITH FP (use_fp: has_alloca_dyn || is_variadic || has_va; base = ZP FP):
 *   [FP + 1 .. FP + sub_sp_sz]                                   : (static_out +) locals & spills
 *   [FP + 1 + sub_sp_sz .. FP + sub_sp_sz + saved_cs_sz]         : saved callee-saved regs
 *   [FP + 1 + sub_sp_sz + saved_cs_sz .. +2]                     : saved old FP
 *   [FP + 3 + sub_sp_sz + saved_cs_sz .. +4]                     : 2-byte return address
 *   [FP + 5 + sub_sp_sz + saved_cs_sz ..]                        : incoming stack args
 * Every single frame offset (with or without FP) is strictly positive (>= 1)!
 */

#include "backend/backend.h"
#include "backend/isel_common.h"

#include <stdlib.h>
#include <string.h>

static void emit_add_imm(MInstVec *out, MPReg dst, MPReg base, int64_t off, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            PIR_VEC_PUSH(out, minst_make_2(MI_AVR_MOV, 2u, loc, mop_preg_def(dst), mop_preg_use(base)));
        }
        return;
    }
    PIR_VEC_PUSH(out, minst_make_3(MI_AVR_ADDI, 2u, loc,
        mop_preg_def(dst), mop_preg_use(base), mop_imm((int64_t)(int16_t)off)));
}

static uint16_t stm8_inst_reads(const MFunc *mf, const MInst *ins) {
    if (ins->op == MI_NOP) return 0u;
    uint16_t mask = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_use) {
            mask |= (uint16_t)(1u << ((uint32_t)ins->ops[k].u.preg & 15u));
        }
    }
    switch ((unsigned)ins->op) {
        case MI_AVR_CALL:
        case MI_AVR_ICALL:
            mask |= (uint16_t)((1u << STM8_R0) | (1u << STM8_R1) | (1u << STM8_R2) |
                               (1u << STM8_R3) | (1u << STM8_SP));
            break;
        case MI_AVR_RET: {
            uint32_t nret = 4u;
            if (mf && mf->pir_fn) {
                nret = (mf->pir_fn->cabi_ret.kind != PIR_CABI_RET_NONE)
                       ? 1u : pir_fn_ret_count(mf->pir_fn);
                if (nret > 4u) nret = 4u;
            }
            for (uint32_t r = 0u; r < nret; ++r) mask |= (uint16_t)(1u << r);
            mask |= (uint16_t)((1u << STM8_R4) | (1u << STM8_R5) | (1u << STM8_R6) | (1u << STM8_R7) |
                               (1u << STM8_R8) | (1u << STM8_R9) | (1u << STM8_R13) |
                               (1u << STM8_SP) | (1u << STM8_FP));
            break;
        }
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_ADJ_SP:
        case MI_AVR_IN_SP:
            mask |= (uint16_t)(1u << STM8_SP);
            break;
        case MI_AVR_TRAP:
            mask = 0xFFFFu;
            break;
        default:
            break;
    }
    return mask;
}

static uint16_t stm8_inst_writes(const MInst *ins) {
    if (ins->op == MI_NOP) return 0u;
    uint16_t mask = 0u;
    for (uint8_t k = 0u; k < ins->op_count; ++k) {
        if (ins->ops[k].kind == MOP_PREG && ins->ops[k].is_def) {
            mask |= (uint16_t)(1u << ((uint32_t)ins->ops[k].u.preg & 15u));
        }
    }
    switch ((unsigned)ins->op) {
        case MI_AVR_CALL:
        case MI_AVR_ICALL:
            mask |= (uint16_t)((1u << STM8_R0) | (1u << STM8_R1) | (1u << STM8_R2) |
                               (1u << STM8_R3) | (1u << STM8_R10) | (1u << STM8_R11) |
                               (1u << STM8_R12));
            break;
        case MI_AVR_PUSH:
        case MI_AVR_POP:
        case MI_AVR_OUT_SP:
        case MI_AVR_ADJ_SP:
            mask |= (uint16_t)(1u << STM8_SP);
            break;
        default:
            break;
    }
    return mask;
}

static bool stm8_is_pure_reg_def(MOpcode op) {
    switch ((unsigned)op) {
        case MI_AVR_LI: case MI_AVR_MOV: case MI_AVR_SYM_ADDR:
        case MI_AVR_ADD: case MI_AVR_SUB: case MI_AVR_ADDI:
        case MI_AVR_AND: case MI_AVR_ANDI: case MI_AVR_OR: case MI_AVR_ORI:
        case MI_AVR_XOR: case MI_AVR_XORI:
        case MI_AVR_SHLI: case MI_AVR_SHRI: case MI_AVR_SARI:
        case MI_AVR_ZEXT8: case MI_AVR_SEXT8:
            return true;
        default:
            return false;
    }
}

static void stm8_peephole_block(const MFunc *mf, MBlock *blk, uint16_t live_out_mask) {
    uint32_t n = blk->insts.len;
    if (n == 0u) return;
    uint16_t *live_after = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
    if (!live_after) abort();

    for (uint32_t iter = 0u; iter < 3u; ++iter) {
        bool changed = false;
        uint16_t live = (uint16_t)(live_out_mask &
            (uint16_t)~((1u << STM8_R11) | (1u << STM8_R12) | (1u << STM8_R13)));
        for (uint32_t j = n; j-- > 0u; ) {
            const MInst *ins = &blk->insts.data[j];
            live_after[j] = live;
            if (ins->op == MI_NOP) continue;
            uint16_t w = stm8_inst_writes(ins);
            uint16_t r = stm8_inst_reads(mf, ins);
            live = (uint16_t)((live & (uint16_t)~w) | r);
        }

        for (uint32_t j = 0u; j < n; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;

            /* Eliminate dead pure definitions. */
            if (stm8_is_pure_reg_def(ins->op) && ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def) {
                MPReg d = ins->ops[0].u.preg;
                if (d != STM8_SP && d != STM8_FP &&
                    (live_after[j] & (uint16_t)(1u << ((uint32_t)d & 15u))) == 0u) {
                    ins->op = MI_NOP;
                    changed = true;
                    continue;
                }
            }

            uint32_t k = j + 1u;
            while (k < n && blk->insts.data[k].op == MI_NOP) k++;
            if (k >= n) continue;
            MInst *nxt = &blk->insts.data[k];

            /* Pattern 1: MOV rT, rS; ST rT, disp(rB) with rT dead -> ST rS, disp(rB). */
            if (ins->op == MI_AVR_MOV && nxt->op == MI_AVR_ST) {
                MPReg rT = ins->ops[0].u.preg, rS = ins->ops[1].u.preg;
                MPReg st_s = nxt->ops[0].u.preg, st_b = nxt->ops[1].u.preg;
                if (st_s == rT && st_b != rT && rS != STM8_SP &&
                    (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u) {
                    nxt->ops[0].u.preg = rS;
                    ins->op = MI_NOP;
                    changed = true;
                    continue;
                }
            }

            /* Pattern 2: LD rT, disp(rB); MOV rD, rT with rT dead -> LD rD, disp(rB). */
            if (ins->op == MI_AVR_LD && nxt->op == MI_AVR_MOV) {
                MPReg rT = ins->ops[0].u.preg;
                MPReg rD = nxt->ops[0].u.preg, mv_s = nxt->ops[1].u.preg;
                if (mv_s == rT && rD != STM8_SP &&
                    (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u) {
                    ins->ops[0].u.preg = rD;
                    nxt->op = MI_NOP;
                    changed = true;
                    continue;
                }
            }

            /* Pattern 3: ADDI rD, rA, imm1; ADDI rD, rD, imm2 -> ADDI rD, rA, imm1+imm2. */
            if (ins->op == MI_AVR_ADDI && nxt->op == MI_AVR_ADDI &&
                ins->width == nxt->width &&
                ins->ops[0].u.preg == nxt->ops[0].u.preg &&
                nxt->ops[1].u.preg == ins->ops[0].u.preg) {
                int16_t sum = (int16_t)((uint16_t)ins->ops[2].u.imm + (uint16_t)nxt->ops[2].u.imm);
                if (sum == 0) {
                    if (ins->ops[0].u.preg == ins->ops[1].u.preg) {
                        ins->op = MI_NOP;
                    } else {
                        ins->op = MI_AVR_MOV;
                        ins->op_count = 2u;
                    }
                } else {
                    ins->ops[2].u.imm = (int64_t)sum;
                }
                nxt->op = MI_NOP;
                changed = true;
                continue;
            }

            /* Pattern 4: ADDI rT, rB, off; LD/ST ..., disp(rT) with rT dead -> fold off into disp! */
            if (ins->op == MI_AVR_ADDI && ins->width == 2u &&
                (nxt->op == MI_AVR_LD || nxt->op == MI_AVR_ST)) {
                MPReg rT = ins->ops[0].u.preg, rB = ins->ops[1].u.preg;
                int64_t off = ins->ops[2].u.imm;
                if (nxt->ops[1].u.preg == rT &&
                    (nxt->op == MI_AVR_LD || nxt->ops[0].u.preg != rT) &&
                    (rT == nxt->ops[0].u.preg && nxt->op == MI_AVR_LD
                     ? true
                     : (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u)) {
                    int64_t ndisp = off + nxt->ops[2].u.imm;
                    if (ndisp >= -32768 && ndisp <= 32767 &&
                        !(rB == STM8_SP && (ndisp < 0 || ndisp > 255))) {
                        nxt->ops[1].u.preg = rB;
                        nxt->ops[2].u.imm  = ndisp;
                        ins->op = MI_NOP;
                        changed = true;
                        continue;
                    }
                }
            }

            /* Pattern 5: Pure ALU rT, ...; MOV rD, rT with rT dead -> ALU rD, ... */
            if ((ins->op == MI_AVR_ADD || ins->op == MI_AVR_SUB || ins->op == MI_AVR_ADDI ||
                 ins->op == MI_AVR_AND || ins->op == MI_AVR_ANDI || ins->op == MI_AVR_OR ||
                 ins->op == MI_AVR_ORI || ins->op == MI_AVR_XOR || ins->op == MI_AVR_XORI ||
                 ins->op == MI_AVR_LI || ins->op == MI_AVR_SYM_ADDR ||
                 ins->op == MI_AVR_ZEXT8 || ins->op == MI_AVR_SEXT8 ||
                 ins->op == MI_AVR_SHLI || ins->op == MI_AVR_SHRI || ins->op == MI_AVR_SARI) &&
                nxt->op == MI_AVR_MOV &&
                ins->ops[0].u.preg == nxt->ops[1].u.preg &&
                nxt->ops[0].u.preg != STM8_SP &&
                (live_after[k] & (uint16_t)(1u << ((uint32_t)ins->ops[0].u.preg & 15u))) == 0u) {
                ins->ops[0].u.preg = nxt->ops[0].u.preg;
                nxt->op = MI_NOP;
                changed = true;
                continue;
            }
        }
            if (!changed) break;
    }

    /* Final liveness sweep: tag 16-bit LD/LI whose result is immediately consumed
     * exclusively via X (SP-relative ST or PUSH) and dead afterward so emitters
     * elide the dead ZP store (saves 2 bytes & 1 cycle per stack-to-stack copy). */
    {
        uint16_t live = (uint16_t)(live_out_mask &
            (uint16_t)~((1u << STM8_R11) | (1u << STM8_R12) | (1u << STM8_R13)));
        for (uint32_t j = n; j-- > 0u; ) {
            const MInst *ins = &blk->insts.data[j];
            live_after[j] = live;
            if (ins->op == MI_NOP) continue;
            uint16_t w = stm8_inst_writes(ins);
            uint16_t r = stm8_inst_reads(mf, ins);
            live = (uint16_t)((live & (uint16_t)~w) | r);
        }
        for (uint32_t j = 0u; j < n; ++j) {
            MInst *ins = &blk->insts.data[j];
            if ((ins->op != MI_AVR_LD && ins->op != MI_AVR_LI) || ins->width != 2u ||
                ins->is_volatile) {
                continue;
            }
            MPReg d = ins->ops[0].u.preg;
            if (d == STM8_SP) continue;
            uint32_t k = j + 1u;
            while (k < n && blk->insts.data[k].op == MI_NOP) k++;
            if (k >= n) continue;
            const MInst *nxt = &blk->insts.data[k];
            bool x_only_use =
                (nxt->op == MI_AVR_ST && nxt->width == 2u &&
                 nxt->ops[0].u.preg == d && nxt->ops[1].u.preg == STM8_SP &&
                 nxt->ops[2].u.imm >= 0 && nxt->ops[2].u.imm <= 255) ||
                (nxt->op == MI_AVR_PUSH && nxt->ops[0].u.preg == d) ||
                (nxt->op == MI_AVR_ADDI && nxt->width == 2u &&
                 nxt->ops[1].u.preg == d) ||
                ((nxt->op == MI_AVR_ADD || nxt->op == MI_AVR_SUB) && nxt->width == 2u &&
                 nxt->ops[1].u.preg == d && nxt->ops[2].u.preg != d) ||
                (nxt->op == MI_AVR_BR_CMP && nxt->width == 2u &&
                 nxt->ops[0].u.preg == d &&
                 (nxt->ops[1].kind == MOP_IMM || nxt->ops[1].u.preg != d)) ||
                (nxt->op == MI_AVR_CMP_SET && nxt->width == 2u &&
                 nxt->ops[1].u.preg == d &&
                 (nxt->ops[2].kind == MOP_IMM || nxt->ops[2].u.preg != d));
            bool nxt_overwrites_d =
                (nxt->op == MI_AVR_ADDI || nxt->op == MI_AVR_ADD || nxt->op == MI_AVR_SUB) &&
                nxt->ops[0].u.preg == d;
            if (x_only_use &&
                (nxt_overwrites_d ||
                 (live_after[k] & (uint16_t)(1u << ((uint32_t)d & 15u))) == 0u)) {
                ins->aux_id = 1u;
            }
        }
    }

    free(live_after);
}

bool pir_stm8_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    bool has_va = false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op == MI_VA_START) has_va = true;
        }
    }
    bool use_fp = mf->has_alloca_dyn || mf->is_variadic || has_va;

    /* Collect used callee-saved GP regs (r4..r9, r13). */
    MPReg saved_cs[8];
    uint32_t n_cs = 0u;
    static const MPReg CS_REGS[7] = {
        STM8_R4, STM8_R5, STM8_R6, STM8_R7, STM8_R8, STM8_R9, STM8_R13
    };
    for (uint32_t i = 0u; i < 7u; ++i) {
        if ((mf->used_callee_gp_mask & (1u << CS_REGS[i])) != 0u) {
            saved_cs[n_cs++] = CS_REGS[i];
        }
    }
    uint64_t saved_cs_sz = (uint64_t)n_cs * 2u;

    /* Outgoing stack argument area (static when !has_alloca_dyn). */
    uint64_t static_out = (!mf->has_alloca_dyn && mf->max_out_args_bytes > 0u)
                          ? pir_frame_align_up_u64(mf->max_out_args_bytes, 2u) : 0u;

    /* Assign stack slot offsets relative to base (SP when !use_fp, FP when use_fp).
     * Small slots (<= 16 bytes, including all 2-byte spill slots) are placed FIRST
     * (closest to SP/FP) so they hit 2-byte (off8, SP) / (off8, X) addressing! */
    uint64_t local_sz = 0u;
    uint32_t nslots = mf->slots.len;
    int64_t *slot_off = nslots ? (int64_t *)calloc(nslots, sizeof(int64_t)) : NULL;
    if (nslots && !slot_off) abort();
    for (int pass = 0; pass < 2; ++pass) {
        for (uint32_t s = 0u; s < nslots; ++s) {
            MStackSlot *sl = &mf->slots.data[s];
            bool is_small = (sl->size <= 16u);
            if ((pass == 0) != is_small) continue;
            uint32_t al = (sl->align > 0u) ? sl->align : 2u;
            if (al > 2u) al = 2u;
            local_sz = pir_frame_align_up_u64(local_sz, al);
            slot_off[s] = (int64_t)(1u + static_out + local_sz);
            sl->fp_offset = slot_off[s];
            local_sz += sl->size;
        }
    }
    local_sz = pir_frame_align_up_u64(local_sz, 2u);
    uint64_t sub_sp_sz = static_out + local_sz;
    uint64_t inarg_base = (use_fp ? 5u : 3u) + sub_sp_sz + saved_cs_sz;

    MPReg base_reg = use_fp ? STM8_FP : STM8_SP;
    mf->local_frame_size = sub_sp_sz + saved_cs_sz + (use_fp ? 2u : 0u);

    /* Share a single epilogue block when a function has multiple returns and a
     * non-trivial epilogue (saves ~6-24 bytes per extra return). */
    uint32_t ret_count = 0u;
    uint32_t orig_nb = mf->blocks.len;
    for (uint32_t b = 0u; b < orig_nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            if (blk->insts.data[j].op == MI_AVR_RET) ret_count++;
        }
    }
    bool has_epilogue = mf->has_alloca_dyn || sub_sp_sz > 0u || n_cs > 0u || use_fp;
    bool share_epilogue = (ret_count > 1u && has_epilogue);
    uint32_t epi_blk_id = orig_nb;

    /* Rewrite pseudo-instructions and insert prologue/epilogue. */
    for (uint32_t b = 0u; b < orig_nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            if (use_fp) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(STM8_FP)));
            }
            for (uint32_t i = 0u; i < n_cs; ++i) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(saved_cs[i])));
            }
            if (sub_sp_sz > 0u) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u,
                    mop_imm(-(int64_t)sub_sp_sz)));
            }
            if (use_fp) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_IN_SP, 2u, 0u, mop_preg_def(STM8_FP)));
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg, s = ins.ops[1].u.preg;
                if (d != s) {
                    PIR_VEC_PUSH(&out, minst_make_2(MI_AVR_MOV, ins.width, loc,
                        mop_preg_def(d), mop_preg_use(s)));
                }
                continue;
            }

            if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t off = slot_off[sid] + ins.ops[2].u.imm;
                emit_add_imm(&out, dst, base_reg, off, loc);
                continue;
            }

            if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t off = slot_off[sid] + ins.ops[2].u.imm;
                MInst ld = minst_make_3(MI_AVR_LD, ins.width, loc,
                    mop_preg_def(dst), mop_preg_use(base_reg), mop_imm(off));
                ld.is_signed   = ins.is_signed;
                ld.is_volatile = ins.is_volatile;
                ld.aux_width   = ins.aux_width;
                PIR_VEC_PUSH(&out, ld);
                continue;
            }

            if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                uint32_t sid = ins.ops[1].u.slot_id;
                int64_t off = slot_off[sid] + ins.ops[2].u.imm;
                MInst st = minst_make_3(MI_AVR_ST, ins.width, loc,
                    mop_preg_use(src), mop_preg_use(base_reg), mop_imm(off));
                st.is_volatile = ins.is_volatile;
                st.aux_width   = ins.aux_width;
                PIR_VEC_PUSH(&out, st);
                continue;
            }

            if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = (int64_t)inarg_base + ins.ops[1].u.imm;
                MInst ld = minst_make_3(MI_AVR_LD, 2u, loc,
                    mop_preg_def(dst), mop_preg_use(base_reg), mop_imm(off));
                ld.aux_width = 2u;
                PIR_VEC_PUSH(&out, ld);
                continue;
            }

            if (ins.op == MI_INARG_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = (int64_t)inarg_base + ins.ops[1].u.imm;
                emit_add_imm(&out, dst, base_reg, off, loc);
                continue;
            }

            if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = 1 + ins.ops[1].u.imm;
                MInst st = minst_make_3(MI_AVR_ST, 2u, loc,
                    mop_preg_use(src), mop_preg_use(STM8_SP), mop_imm(off));
                st.aux_width = 2u;
                PIR_VEC_PUSH(&out, st);
                continue;
            }

            if (ins.op == MI_COPY_OUTARG_MEM) {
                MPReg src_ptr = ins.ops[0].u.preg;
                int64_t out_off = 1 + ins.ops[1].u.imm;
                uint32_t len = ins.aux_id;
                MPReg tmp = (src_ptr == STM8_SCRATCH_GP0) ? STM8_SCRATCH_GP1 : STM8_SCRATCH_GP0;
                uint32_t off = 0u;
                while (off + 2u <= len) {
                    PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_LD, 2u, loc,
                        mop_preg_def(tmp), mop_preg_use(src_ptr), mop_imm((int64_t)off)));
                    PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, 2u, loc,
                        mop_preg_use(tmp), mop_preg_use(STM8_SP), mop_imm(out_off + (int64_t)off)));
                    off += 2u;
                }
                if (off < len) {
                    PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_LD, 1u, loc,
                        mop_preg_def(tmp), mop_preg_use(src_ptr), mop_imm((int64_t)off)));
                    PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, 1u, loc,
                        mop_preg_use(tmp), mop_preg_use(STM8_SP), mop_imm(out_off + (int64_t)off)));
                }
                continue;
            }

            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn && ins.ops[0].u.imm > 0) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc,
                        mop_imm(-ins.ops[0].u.imm)));
                }
                continue;
            }

            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn && ins.ops[0].u.imm > 0) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc,
                        mop_imm(ins.ops[0].u.imm)));
                }
                continue;
            }

            if (ins.op == MI_VA_START) {
                MPReg ap_ptr = ins.ops[0].u.preg;
                MPReg tmp = (ap_ptr == STM8_SCRATCH_GP0) ? STM8_SCRATCH_GP1 : STM8_SCRATCH_GP0;
                int64_t va_off = (int64_t)(inarg_base + mf->va_fixed_stack_bytes);
                emit_add_imm(&out, tmp, STM8_FP, va_off, loc);
                PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, 2u, loc,
                    mop_preg_use(tmp), mop_preg_use(ap_ptr), mop_imm(0)));
                continue;
            }

            if (ins.op == MI_AVR_RET) {
                if (share_epilogue) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(epi_blk_id)));
                    PIR_VEC_PUSH(&blk->succs, epi_blk_id);
                    continue;
                }
                if (mf->has_alloca_dyn) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_preg_use(STM8_FP)));
                }
                if (sub_sp_sz > 0u) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc,
                        mop_imm((int64_t)sub_sp_sz)));
                }
                for (uint32_t i = n_cs; i-- > 0u; ) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(saved_cs[i])));
                }
                if (use_fp) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(STM8_FP)));
                }
                PIR_VEC_PUSH(&out, ins);
                continue;
            }

            PIR_VEC_PUSH(&out, ins);
        }

        free(blk->insts.data);
        blk->insts = out;
    }

    if (share_epilogue) {
        MBlock epi;
        memset(&epi, 0, sizeof(epi));
        epi.id    = epi_blk_id;
        epi.label = "epilogue";
        if (mf->has_alloca_dyn) {
            PIR_VEC_PUSH(&epi.insts, minst_make_1(MI_AVR_OUT_SP, 2u, 0u, mop_preg_use(STM8_FP)));
        }
        if (sub_sp_sz > 0u) {
            PIR_VEC_PUSH(&epi.insts, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u,
                mop_imm((int64_t)sub_sp_sz)));
        }
        for (uint32_t i = n_cs; i-- > 0u; ) {
            PIR_VEC_PUSH(&epi.insts, minst_make_1(MI_AVR_POP, 2u, 0u, mop_preg_def(saved_cs[i])));
        }
        if (use_fp) {
            PIR_VEC_PUSH(&epi.insts, minst_make_1(MI_AVR_POP, 2u, 0u, mop_preg_def(STM8_FP)));
        }
        PIR_VEC_PUSH(&epi.insts, minst_make(MI_AVR_RET, 2u, 0u));
        PIR_VEC_PUSH(&mf->blocks, epi);
    }

    /* Exact cross-block physical-register liveness + per-block peephole optimization. */
    uint32_t nb = mf->blocks.len;
    uint16_t *live_in  = nb ? (uint16_t *)calloc(nb, sizeof(uint16_t)) : NULL;
    uint16_t *live_out = nb ? (uint16_t *)calloc(nb, sizeof(uint16_t)) : NULL;
    uint16_t *blk_use  = nb ? (uint16_t *)calloc(nb, sizeof(uint16_t)) : NULL;
    uint16_t *blk_def  = nb ? (uint16_t *)calloc(nb, sizeof(uint16_t)) : NULL;
    if (nb && (!live_in || !live_out || !blk_use || !blk_def)) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint16_t u = 0u, d = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            uint16_t r = stm8_inst_reads(mf, ins);
            uint16_t w = stm8_inst_writes(ins);
            u |= (uint16_t)(r & (uint16_t)~d);
            d |= w;
        }
        blk_use[b] = u;
        blk_def[b] = d;
        live_in[b] = u;
    }
    for (uint32_t iter = 0u; iter < 64u; ++iter) {
        bool changed = false;
        for (uint32_t b = nb; b-- > 0u; ) {
            const MBlock *blk = &mf->blocks.data[b];
            uint16_t lo = 0u;
            for (uint32_t s = 0u; s < blk->succs.len; ++s) {
                uint32_t sb = blk->succs.data[s];
                if (sb < nb) lo |= live_in[sb];
            }
            uint16_t li = (uint16_t)(blk_use[b] | (lo & (uint16_t)~blk_def[b]));
            if (lo != live_out[b] || li != live_in[b]) {
                live_out[b] = lo;
                live_in[b]  = li;
                changed = true;
            }
        }
        if (!changed) break;
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        stm8_peephole_block(mf, &mf->blocks.data[b], live_out[b]);
    }

    free(live_in);
    free(live_out);
    free(blk_use);
    free(blk_def);
    free(slot_off);
    return true;
}
