/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * AVR (ATmega1280) Frame Layout & Prologue/Epilogue Lowering.
 *
 * ATmega1280 stack layout (2-byte PC, SP points 1 byte BELOW top of stack, Y = r28:r29 = FP):
 *   [Y + 1 .. Y + static_out]                      : outgoing stack args (when !has_alloca_dyn)
 *   [Y + 1 + static_out .. Y + local_sz]           : local allocas & spill slots
 *   [Y + local_sz + 1 .. Y + local_sz + saved_sz]  : saved callee-saved pairs + saved Y (r28:r29)
 *   [Y + local_sz + saved_sz + 1 .. +2]            : 2-byte Flash return address
 *   [Y + local_sz + saved_sz + 3 ..]               : incoming stack arguments
 */

#include "backend/backend.h"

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

static uint16_t avr_inst_reads(const MInst *ins) {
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
            /* Calls may read all arg pairs (r8..r25 = pairs 4..12) plus FP (Y=14). */
            mask |= (uint16_t)(0x5FF0u);
            break;
        case MI_AVR_RET:
            /* Ret may read return regs (r18..r25 = pairs 9..12) + callee-saved (pairs 1..8) + Y (14). */
            mask |= (uint16_t)(0x5FFEu);
            break;
        case MI_AVR_TRAP:
            mask = 0xFFFFu;
            break;
        default:
            break;
    }
    return mask;
}

static uint16_t avr_inst_writes(const MInst *ins) {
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
            /* Caller-saved pairs: r18..r25 (9..12), X (13), Z (15). */
            mask |= (uint16_t)((1u << 9) | (1u << 10) | (1u << 11) |
                               (1u << 12) | (1u << 13) | (1u << 15));
            break;
        default:
            break;
    }
    return mask;
}

static bool avr_is_pure_pair_def(MOpcode op) {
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

static void avr_peephole_block(MBlock *blk) {
    uint32_t n = blk->insts.len;
    if (n == 0u) return;
    uint16_t *live_after = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
    if (!live_after) abort();

    for (uint32_t iter = 0u; iter < 3u; ++iter) {
        bool changed = false;
        /* Reserved regalloc scratches (pair 8 = r16:r17, X = 13, Z = 15) are never live out. */
        uint16_t live = (uint16_t)(0xFFFFu & ~((1u << 8) | (1u << 13) | (1u << 15)));
        for (uint32_t j = n; j-- > 0u; ) {
            const MInst *ins = &blk->insts.data[j];
            live_after[j] = live;
            if (ins->op == MI_NOP) continue;
            live = (uint16_t)((live & (uint16_t)~avr_inst_writes(ins)) | avr_inst_reads(ins));
        }

        for (uint32_t j = 0u; j < n; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;

            if (avr_is_pure_pair_def(ins->op) && ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def) {
                MPReg d = ins->ops[0].u.preg;
                if (d != AVR_FP_REG &&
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

            /* Pattern 1: MOV rT, rS; ST rT, rB+disp with rT dead -> ST rS, rB+disp. */
            if (ins->op == MI_AVR_MOV && nxt->op == MI_AVR_ST) {
                MPReg rT = ins->ops[0].u.preg, rS = ins->ops[1].u.preg;
                MPReg st_s = nxt->ops[0].u.preg, st_b = nxt->ops[1].u.preg;
                if (st_s == rT && st_b != rT &&
                    (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u) {
                    nxt->ops[0].u.preg = rS;
                    ins->op = MI_NOP;
                    changed = true;
                    continue;
                }
            }

            /* Pattern 2: LD rT, rB+disp; MOV rD, rT with rT dead -> LD rD, rB+disp. */
            if (ins->op == MI_AVR_LD && nxt->op == MI_AVR_MOV) {
                MPReg rT = ins->ops[0].u.preg;
                MPReg rD = nxt->ops[0].u.preg, mv_s = nxt->ops[1].u.preg;
                if (mv_s == rT &&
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
                ins->ops[0].u.preg == nxt->ops[1].u.preg) {
                int16_t sum = (int16_t)((uint16_t)ins->ops[2].u.imm + (uint16_t)nxt->ops[2].u.imm);
                if (ins->width == 1u) sum = (int16_t)(uint8_t)sum;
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
            /* Pattern 4: ZEXT8 rD, rS; SHLI rD, rD, >= 8 -> SHLI rD, rS, >= 8 (high byte overwritten). */
            if (ins->op == MI_AVR_ZEXT8 && nxt->op == MI_AVR_SHLI && nxt->width == 2u &&
                nxt->ops[2].u.imm >= 8 &&
                ins->ops[0].u.preg == nxt->ops[0].u.preg &&
                ins->ops[0].u.preg == nxt->ops[1].u.preg) {
                nxt->ops[1].u.preg = ins->ops[1].u.preg;
                ins->op = MI_NOP;
                changed = true;
                continue;
            }

            /* Pattern 5: MOV rT, rS; reg-reg ALU/MUL/BR_CMP reading rT with rT dead -> read rS directly. */
            if (ins->op == MI_AVR_MOV) {
                MPReg rT = ins->ops[0].u.preg, rS = ins->ops[1].u.preg;
                bool rT_dead = (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u;
                if (rT_dead && rT != rS) {
                    if (nxt->op == MI_AVR_BR_CMP && nxt->ops[1].kind == MOP_PREG) {
                        if (nxt->ops[0].u.preg == rT || nxt->ops[1].u.preg == rT) {
                            if (nxt->ops[0].u.preg == rT) nxt->ops[0].u.preg = rS;
                            if (nxt->ops[1].u.preg == rT) nxt->ops[1].u.preg = rS;
                            ins->op = MI_NOP;
                            changed = true;
                            continue;
                        }
                    } else if (nxt->op == MI_AVR_MUL &&
                               nxt->ops[0].u.preg != rS && nxt->ops[0].u.preg != rT &&
                               (nxt->ops[1].u.preg == rT || nxt->ops[2].u.preg == rT)) {
                        if (nxt->ops[1].u.preg == rT) nxt->ops[1].u.preg = rS;
                        if (nxt->ops[2].u.preg == rT) nxt->ops[2].u.preg = rS;
                        ins->op = MI_NOP;
                        changed = true;
                        continue;
                    } else if ((nxt->op == MI_AVR_ADD || nxt->op == MI_AVR_AND ||
                                nxt->op == MI_AVR_OR  || nxt->op == MI_AVR_XOR) &&
                               nxt->ops[0].u.preg != rT &&
                               ((nxt->ops[1].u.preg == rT && nxt->ops[0].u.preg == nxt->ops[2].u.preg) ||
                                (nxt->ops[2].u.preg == rT && nxt->ops[0].u.preg == nxt->ops[1].u.preg))) {
                        if (nxt->ops[1].u.preg == rT) nxt->ops[1].u.preg = rS;
                        if (nxt->ops[2].u.preg == rT) nxt->ops[2].u.preg = rS;
                        ins->op = MI_NOP;
                        changed = true;
                        continue;
                    }
                }
            }
        }
        if (!changed) break;
    }

    free(live_after);
}

bool pir_avr_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    /* Collect used callee-saved GP pairs (r2:r3 .. r16:r17 -> pairs 1..8). */
    MPReg cs_gp[8];
    uint32_t n_cs_gp = 0u;
    for (uint32_t p = 1u; p <= 8u; ++p) {
        if ((mf->used_callee_gp_mask & (1u << p)) != 0u) {
            cs_gp[n_cs_gp++] = AVR_PAIR(p);
        }
    }

    bool has_inarg = false;
    bool has_va    = false;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MOpcode op = blk->insts.data[j].op;
            if (op == MI_LOAD_INARG) has_inarg = true;
            else if (op == MI_VA_START) has_va = true;
        }
    }

    /* Place spill slots and small slots (<= 64B) first so they sit within Y+1..Y+63
     * for direct 1-word ldd/std addressing even when a large array alloca exists. */
    const uint64_t small_first_bytes = 64u;
    uint64_t static_out = mf->has_alloca_dyn ? 0u : mf->max_out_args_bytes;
    uint64_t cur_off = static_out;
    for (uint32_t pass = 0u; pass < 3u; ++pass) {
        for (uint32_t s = 0u; s < mf->slots.len; ++s) {
            MStackSlot *sl = &mf->slots.data[s];
            uint64_t sz = sl->size > 0u ? sl->size : 1u;
            uint32_t bucket = sl->is_spill ? 0u : ((sz <= small_first_bytes) ? 1u : 2u);
            if (bucket != pass) continue;
            /* Positive offset from Y: Y+1 is the first byte of the frame. */
            sl->fp_offset = 1 + (int64_t)cur_off;
            cur_off += sz;
        }
    }

    uint64_t local_sz = cur_off;
    /* Omit Y (FP) setup when local_sz == 0 && !has_alloca_dyn (and no inargs/va/slots),
     * even if callee-saved regs are pushed/popped directly via SP. */
    bool need_fp = mf->has_alloca_dyn || mf->is_variadic || has_va || has_inarg ||
                   mf->slots.len > 0u || local_sz > 0u;
    uint64_t saved_sz = (need_fp ? 2u : 0u) + (uint64_t)n_cs_gp * 2u;
    int64_t  inarg_base = (int64_t)(local_sz + saved_sz + 3u);
    mf->local_frame_size = local_sz;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            /* Prologue: push Y (if need_fp), push callee-saved pairs,
             * SP -= local_sz (tiny frames <= 6B emit push r1 in avr_asm.c), Y = SP (if need_fp). */
            if (need_fp) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(AVR_FP_REG)));
            }

            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cs_gp[i])));
            }

            if (need_fp) {
                if (local_sz > 6u) {
                    /* Compute Y = SP - local_sz directly in Y (saves 2 insns vs ADJ_SP(Z) + IN_SP(Y)). */
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_IN_SP, 2u, 0u, mop_preg_def(AVR_FP_REG)));
                    emit_add_imm(&out, AVR_FP_REG, AVR_FP_REG, -(int64_t)local_sz, 0u);
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_OUT_SP, 2u, 0u, mop_preg_use(AVR_FP_REG)));
                } else {
                    if (local_sz > 0u) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-(int64_t)local_sz)));
                    }
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_IN_SP, 2u, 0u, mop_preg_def(AVR_FP_REG)));
                }
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) {
                continue;
            }
            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg;
                MPReg s = ins.ops[1].u.preg;
                if (d == s) continue;
                PIR_VEC_PUSH(&out, minst_make_2(MI_AVR_MOV, 2u, loc, mop_preg_def(d), mop_preg_use(s)));
                continue;
            }
            if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                if (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) {
                    off += ins.ops[2].u.imm;
                }
                emit_add_imm(&out, dst, AVR_FP_REG, off, loc);
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                if (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) {
                    off += ins.ops[2].u.imm;
                }
                MInst ld = minst_make_3(MI_AVR_LD, ins.width, loc,
                    mop_preg_def(dst), mop_preg_use(AVR_FP_REG), mop_imm(off));
                ld.is_signed = ins.is_signed;
                PIR_VEC_PUSH(&out, ld);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset;
                if (ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) {
                    off += ins.ops[2].u.imm;
                }
                PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, ins.width, loc,
                    mop_preg_use(src), mop_preg_use(AVR_FP_REG), mop_imm(off)));
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = inarg_base + ins.ops[1].u.imm;
                PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_LD, ins.width, loc,
                    mop_preg_def(dst), mop_preg_use(AVR_FP_REG), mop_imm(off)));
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = 1 + ins.ops[1].u.imm;
                if (mf->has_alloca_dyn) {
                    MPReg sp_tmp = (src == AVR_SCRATCH_GP1) ? AVR_SCRATCH_GP0 : AVR_SCRATCH_GP1;
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_IN_SP, 2u, loc, mop_preg_def(sp_tmp)));
                    PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, ins.width, loc,
                        mop_preg_use(src), mop_preg_use(sp_tmp), mop_imm(off)));
                } else {
                    PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, ins.width, loc,
                        mop_preg_use(src), mop_preg_use(AVR_FP_REG), mop_imm(off)));
                }
                continue;
            }
            if (ins.op == MI_VA_START) {
                /* AVR va_list is a 2-byte char * pointing to first variadic stack arg. */
                MPReg ap_ptr = ins.ops[0].u.preg;
                MPReg tmp = (ap_ptr == AVR_SCRATCH_GP1) ? AVR_SCRATCH_GP0 : AVR_SCRATCH_GP1;
                int64_t va_off = inarg_base + (int64_t)mf->va_fixed_stack_bytes;
                emit_add_imm(&out, tmp, AVR_FP_REG, va_off, loc);
                PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, 2u, loc,
                    mop_preg_use(tmp), mop_preg_use(ap_ptr), mop_imm(0)));
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm(-ins.ops[0].u.imm)));
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm(ins.ops[0].u.imm)));
                }
                continue;
            }
            if (ins.op == MI_AVR_RET) {
                if (need_fp) {
                    if (mf->has_alloca_dyn) {
                        if (local_sz > 0u) {
                            emit_add_imm(&out, AVR_FP_REG, AVR_FP_REG, (int64_t)local_sz, loc);
                        }
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_preg_use(AVR_FP_REG)));
                    } else if (local_sz > 6u) {
                        emit_add_imm(&out, AVR_FP_REG, AVR_FP_REG, (int64_t)local_sz, loc);
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_preg_use(AVR_FP_REG)));
                    } else if (local_sz > 0u) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm((int64_t)local_sz)));
                    }
                }
                for (uint32_t i = n_cs_gp; i > 0u; --i) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cs_gp[i - 1u])));
                }
                if (need_fp) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(AVR_FP_REG)));
                }
                PIR_VEC_PUSH(&out, ins);
                continue;
            }

            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
        avr_peephole_block(blk);
    }
    return true;
}
