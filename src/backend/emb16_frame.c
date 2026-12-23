/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Shared 16-bit Frame Layout, Prologue/Epilogue Lowering, Cross-Block Liveness,
 * & Post-RA Peepholes for all 8/16-bit MI_AVR_* MCU Backends:
 *   - Microchip PIC18 / PIC16, PIC24 / dsPIC
 *   - Zilog Z80
 *   - MOS 6502 / 65C02 / 65816
 *   - AVR (ATmega1280)
 *   - TI MSP430
 *   - STMicroelectronics STM8
 *   - Intel 8051 / MCS-51
 */

#include "backend/backend.h"
#include "backend/isel_common.h"
#include "backend/msp430/msp430_common.h"

#include <stdlib.h>
#include <string.h>

typedef enum {
    EMB16_FRAME_STD = 0,       /* PIC, Z80, PIC24, MSP430: neg FP slots, SP-push CS */
    EMB16_FRAME_NOFP_COMBINED, /* MOS65: combined ADJ_SP + ST/LD CS when !use_fp */
    EMB16_FRAME_STM8_POS,      /* STM8: positive slots with FP=SP after sub_sp, sp_off_bias=1 */
    EMB16_FRAME_AVR_Y,         /* AVR: Y-relative positive frame, 3-bucket layout, dyn SP outarg */
    EMB16_FRAME_I8051_DUAL,    /* i8051: dual IRAM (leaf) / XDATA (non-leaf/FP) stack */
} Emb16FrameMode;

enum {
    EMB16_PEEP_MOV_ZEXT8     = 1u << 0, /* MOV rD, rA; ZEXT8 rD, rD -> ZEXT8 rD, rA */
    EMB16_PEEP_ZEXT8_ELIDE   = 1u << 1, /* Redundant ZEXT8 after 0..255 op */
    EMB16_PEEP_ADDI_ZEXT8_W1 = 1u << 2, /* ADDI(w=2); ZEXT8 -> ADDI(w=1); ZEXT8 */
    EMB16_PEEP_ADDR_FOLD     = 1u << 3, /* ADDI/MOV; LD/ST -> direct LD/ST disp+k */
};

typedef struct Emb16FrameCfg Emb16FrameCfg;

struct Emb16FrameCfg {
    MPReg          r_fp;
    MPReg          r_sp;
    MPReg          r_t0;
    MPReg          r_t1;
    MPReg          r_t2;
    uint16_t       cs_reg_mask;
    uint16_t       call_read_mask;
    uint16_t       call_write_mask;
    uint16_t       ret_read_mask;
    uint16_t       scratch_mask;
    uint16_t       pat1_forbid_rs_mask;
    uint16_t       pat2_forbid_rd_mask;
    uint64_t       retaddr_on_data_stack;
    uint64_t       small_slot_thresh;
    int64_t        pat6_disp_min;
    int64_t        pat6_disp_max;
    uint32_t       peep_flags;
    uint8_t        sp_off_bias;
    Emb16FrameMode frame_mode;
    bool           scan_explicit_cs;
    bool           push_pop_read_sp;
    bool           push_pop_write_sp;
    bool           pat6_only_sp_fp;
    bool           pat12_skip_unaligned16;
    bool           align8_slots_and_frame;
    bool           cs_on_hw_stack;
    bool           share_epilogue;
    bool           use_cross_blk_liveness;
    bool           exact_ret_reg_mask;
    bool           use_neg_slot_helper;
    bool           unaligned_odd_slot_aux1;
    bool           preserve_slot_width;
    bool           preserve_slot_aux_width;
    bool           preserve_copy_width;
    void         (*prescan_cs)(MFunc *mf, const MInst *ins);
    bool         (*extra_peephole)(MBlock *blk, uint32_t j, uint32_t k, const uint16_t *live_after);
    void         (*post_peephole)(const Emb16FrameCfg *cfg, const MFunc *mf, MBlock *blk,
                                  uint16_t live_out_mask, uint16_t *live_after);
};

#define EMB16_BIT(r)         ((uint16_t)(1u << (uint32_t)(r)))
#define EMB16_RANGE(lo, hi)  ((uint16_t)(((1u << ((uint32_t)(hi) - (uint32_t)(lo) + 1u)) - 1u) << (uint32_t)(lo)))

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

static uint16_t emb16_inst_reads(const Emb16FrameCfg *cfg, const MFunc *mf, const MInst *ins) {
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
            mask |= cfg->call_read_mask;
            break;
        case MI_AVR_RET:
            if (cfg->exact_ret_reg_mask) {
                uint32_t nret = 4u;
                if (mf && mf->pir_fn) {
                    nret = (mf->pir_fn->cabi_ret.kind != PIR_CABI_RET_NONE)
                           ? 1u : pir_fn_ret_count(mf->pir_fn);
                    if (nret > 4u) nret = 4u;
                }
                for (uint32_t r = 0u; r < nret; ++r) mask |= (uint16_t)(1u << r);
            }
            mask |= cfg->ret_read_mask;
            break;
        case MI_AVR_PUSH:
        case MI_AVR_POP:
            if (cfg->push_pop_read_sp && cfg->r_sp != MREG_NONE) {
                mask |= (uint16_t)(1u << cfg->r_sp);
            }
            break;
        case MI_AVR_ADJ_SP:
        case MI_AVR_IN_SP:
            if (cfg->r_sp != MREG_NONE) {
                mask |= (uint16_t)(1u << cfg->r_sp);
            }
            break;
        case MI_AVR_TRAP:
            mask = 0xFFFFu;
            break;
        default:
            break;
    }
    return mask;
}

static uint16_t emb16_inst_writes(const Emb16FrameCfg *cfg, const MInst *ins) {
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
            mask |= cfg->call_write_mask;
            break;
        case MI_AVR_PUSH:
        case MI_AVR_POP:
            if (cfg->push_pop_write_sp && cfg->r_sp != MREG_NONE) {
                mask |= (uint16_t)(1u << cfg->r_sp);
            }
            break;
        case MI_AVR_OUT_SP:
        case MI_AVR_ADJ_SP:
            if (cfg->r_sp != MREG_NONE) {
                mask |= (uint16_t)(1u << cfg->r_sp);
            }
            break;
        default:
            break;
    }
    return mask;
}

static bool emb16_is_pure_reg_def(MOpcode op) {
    switch ((unsigned)op) {
        case MI_AVR_LI: case MI_AVR_MOV: case MI_AVR_SYM_ADDR:
        case MI_AVR_ADD: case MI_AVR_SUB: case MI_AVR_ADDI:
        case MI_AVR_AND: case MI_AVR_ANDI: case MI_AVR_OR: case MI_AVR_ORI:
        case MI_AVR_XOR: case MI_AVR_XORI:
        case MI_AVR_SHLI: case MI_AVR_SHRI: case MI_AVR_SARI:
        case MI_AVR_ZEXT8: case MI_AVR_SEXT8: case MI_AVR_BITOP:
            return true;
        default:
            return false;
    }
}

/* Shared cross-block 16-bit physical-register liveness solver (caller frees result). */
static uint16_t *emb16_compute_blk_liveness(const Emb16FrameCfg *cfg, const MFunc *mf,
                                            bool conservative_no_succs) {
    uint32_t nb = mf->blocks.len;
    uint16_t *blk_use = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    uint16_t *blk_def = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    uint16_t *blk_in  = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    uint16_t *blk_out = (uint16_t *)calloc((size_t)nb + 1u, sizeof(uint16_t));
    if (!blk_use || !blk_def || !blk_in || !blk_out) abort();

    const uint16_t non_scratch = (uint16_t)(0xFFFFu & ~(unsigned)cfg->scratch_mask);
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint16_t u = 0u, d = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            uint16_t r = emb16_inst_reads(cfg, mf, ins);
            uint16_t w = emb16_inst_writes(cfg, ins);
            u |= (uint16_t)(r & (uint16_t)~d);
            d |= w;
        }
        blk_use[b] = u;
        blk_def[b] = d;
        blk_in[b]  = u;
    }

    for (uint32_t iter = 0u; iter < 64u; ++iter) {
        bool changed = false;
        for (uint32_t b = nb; b-- > 0u; ) {
            const MBlock *blk = &mf->blocks.data[b];
            uint16_t lo = 0u;
            if (blk->succs.len > 0u) {
                for (uint32_t si = 0u; si < blk->succs.len; ++si) {
                    uint32_t sb = blk->succs.data[si];
                    if (sb < nb) lo |= blk_in[sb];
                }
            } else if (conservative_no_succs) {
                bool ends_term = false;
                for (uint32_t j = blk->insts.len; j-- > 0u; ) {
                    MOpcode op = blk->insts.data[j].op;
                    if (op == MI_NOP) continue;
                    ends_term = (op == MI_AVR_RET || op == MI_AVR_TRAP);
                    break;
                }
                if (!ends_term) lo = non_scratch;
            }
            if (conservative_no_succs) lo &= non_scratch;
            uint16_t li = (uint16_t)(blk_use[b] | (lo & (uint16_t)~blk_def[b]));
            if (lo != blk_out[b] || li != blk_in[b]) {
                blk_out[b] = lo;
                blk_in[b]  = li;
                changed = true;
            }
        }
        if (!changed) break;
    }

    free(blk_use);
    free(blk_def);
    free(blk_in);
    return blk_out;
}

static void emb16_peephole_block(const Emb16FrameCfg *cfg, const MFunc *mf,
                                 MBlock *blk, uint16_t live_out_mask) {
    uint32_t n = blk->insts.len;
    if (n == 0u) return;
    uint16_t *live_after = (uint16_t *)malloc((size_t)n * sizeof(uint16_t));
    if (!live_after) abort();

    for (uint32_t iter = 0u; iter < 3u; ++iter) {
        bool changed = false;
        /* Scratches are never live across block boundaries. */
        uint16_t live = (uint16_t)(live_out_mask & (uint16_t)~(unsigned)cfg->scratch_mask);
        for (uint32_t j = n; j-- > 0u; ) {
            const MInst *ins = &blk->insts.data[j];
            live_after[j] = live;
            if (ins->op == MI_NOP) continue;
            uint16_t w = emb16_inst_writes(cfg, ins);
            uint16_t r = emb16_inst_reads(cfg, mf, ins);
            live = (uint16_t)((live & (uint16_t)~w) | r);
        }

        for (uint32_t j = 0u; j < n; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;

            if (emb16_is_pure_reg_def(ins->op) && ins->op_count >= 1u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def) {
                MPReg d = ins->ops[0].u.preg;
                if (d != cfg->r_sp && d != cfg->r_fp &&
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
                bool ok_rs = (cfg->pat1_forbid_rs_mask & (uint16_t)(1u << ((uint32_t)rS & 15u))) == 0u;
                bool ok_al = !cfg->pat12_skip_unaligned16 || (nxt->width == 1u || nxt->aux_width != 1u);
                if (st_s == rT && st_b != rT && ok_rs && ok_al &&
                    (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u) {
                    nxt->ops[0].u.preg = rS;
                    ins->op = MI_NOP;
                    changed = true;
                    continue;
                }
            }

            /* Pattern 2: LD rT, disp(rB); MOV rD, rT with rT dead -> LD rD, disp(rB). */
            if (ins->op == MI_AVR_LD && nxt->op == MI_AVR_MOV &&
                (!cfg->pat12_skip_unaligned16 || ins->width == 1u || ins->aux_width != 1u)) {
                MPReg rT = ins->ops[0].u.preg;
                MPReg rD = nxt->ops[0].u.preg, mv_s = nxt->ops[1].u.preg;
                bool ok_rd = (cfg->pat2_forbid_rd_mask & (uint16_t)(1u << ((uint32_t)rD & 15u))) == 0u;
                if (mv_s == rT && ok_rd &&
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

            /* Pattern 4: MOV rD, rA; ZEXT8 rD, rD -> ZEXT8 rD, rA. */
            if ((cfg->peep_flags & EMB16_PEEP_MOV_ZEXT8) != 0u &&
                ins->op == MI_AVR_MOV && nxt->op == MI_AVR_ZEXT8 &&
                ins->ops[0].u.preg == nxt->ops[0].u.preg &&
                ins->ops[0].u.preg == nxt->ops[1].u.preg) {
                nxt->ops[1].u.preg = ins->ops[1].u.preg;
                ins->op = MI_NOP;
                changed = true;
                continue;
            }

            /* Pattern 5: Redundant ZEXT8 rD, rD or ADDI(w=2)+ZEXT8 narrowing. */
            if ((cfg->peep_flags & (EMB16_PEEP_ZEXT8_ELIDE | EMB16_PEEP_ADDI_ZEXT8_W1)) != 0u &&
                nxt->op == MI_AVR_ZEXT8 &&
                ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG && ins->ops[0].is_def &&
                ins->ops[0].u.preg == nxt->ops[0].u.preg &&
                ins->ops[0].u.preg == nxt->ops[1].u.preg) {
                if ((cfg->peep_flags & EMB16_PEEP_ZEXT8_ELIDE) != 0u) {
                    bool already_z8 = false;
                    if (ins->op == MI_AVR_ZEXT8 || ins->op == MI_AVR_CMP_SET) already_z8 = true;
                    else if (ins->op == MI_AVR_ANDI && ins->width == 2u && ((uint16_t)ins->ops[2].u.imm & 0xFF00u) == 0u) already_z8 = true;
                    else if (ins->op == MI_AVR_LI && ins->width == 2u && ((uint16_t)ins->ops[1].u.imm & 0xFF00u) == 0u) already_z8 = true;
                    else if (ins->op == MI_AVR_SHRI && ins->width == 2u && ins->ops[2].u.imm >= 8) already_z8 = true;
                    if (already_z8) {
                        nxt->op = MI_NOP;
                        changed = true;
                        continue;
                    }
                }
                if ((cfg->peep_flags & EMB16_PEEP_ADDI_ZEXT8_W1) != 0u &&
                    ins->op == MI_AVR_ADDI && ins->width == 2u) {
                    ins->width = 1u;
                    changed = true;
                    continue;
                }
            }

            /* Pattern 6: ADDI(w=2) rT, base, k (or MOV rT, base); LD/ST ..., rT, disp with rT dead
             * -> direct LD/ST ..., base, k+disp. */
            if ((cfg->peep_flags & EMB16_PEEP_ADDR_FOLD) != 0u &&
                ((ins->op == MI_AVR_ADDI && ins->width == 2u) || ins->op == MI_AVR_MOV) &&
                (!cfg->pat6_only_sp_fp ||
                 ins->ops[1].u.preg == cfg->r_sp || ins->ops[1].u.preg == cfg->r_fp) &&
                (nxt->op == MI_AVR_LD || nxt->op == MI_AVR_ST)) {
                MPReg rT   = ins->ops[0].u.preg;
                MPReg base = ins->ops[1].u.preg;
                int64_t k0 = (ins->op == MI_AVR_ADDI) ? ins->ops[2].u.imm : 0;
                MPReg mem_b = nxt->ops[1].u.preg;
                bool rT_dead = (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u;
                bool st_uses_rT_val = (nxt->op == MI_AVR_ST && nxt->ops[0].u.preg == rT);
                int64_t ndisp = k0 + nxt->ops[2].u.imm;
                if (mem_b == rT && rT_dead && !st_uses_rT_val &&
                    ndisp >= cfg->pat6_disp_min && ndisp <= cfg->pat6_disp_max) {
                    nxt->ops[1].u.preg = base;
                    nxt->ops[2].u.imm  = ndisp;
                    ins->op = MI_NOP;
                    changed = true;
                    continue;
                }
            }

            /* Target-specific peephole patterns (AVR, STM8, i8051). */
            if (cfg->extra_peephole && cfg->extra_peephole(blk, j, k, live_after)) {
                changed = true;
                continue;
            }
        }
        if (!changed) break;
    }

    if (cfg->post_peephole) {
        cfg->post_peephole(cfg, mf, blk, live_out_mask, live_after);
    }

    free(live_after);
}

static void emb16_emit_epilogue_seq(const Emb16FrameCfg *cfg, const MFunc *mf, MInstVec *out,
                                    bool use_fp, bool cs_on_xdata, uint64_t local_sz,
                                    uint64_t static_out, uint64_t sub_sp_sz, uint64_t saved_cs_sz,
                                    const MPReg *cs_gp, uint32_t n_cs_gp, uint32_t loc) {
    switch (cfg->frame_mode) {
        case EMB16_FRAME_STD:
            if (use_fp && mf->has_alloca_dyn) {
                if (saved_cs_sz > 0u) {
                    emit_add_imm(out, cfg->r_sp, cfg->r_fp, -(int64_t)saved_cs_sz, loc);
                } else {
                    PIR_VEC_PUSH(out, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_preg_use(cfg->r_fp)));
                }
            } else if (sub_sp_sz > 0u) {
                PIR_VEC_PUSH(out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm((int64_t)sub_sp_sz)));
            }
            for (uint32_t i = n_cs_gp; i > 0u; --i) {
                PIR_VEC_PUSH(out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cs_gp[i - 1u])));
            }
            if (use_fp) {
                PIR_VEC_PUSH(out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cfg->r_fp)));
            }
            break;

        case EMB16_FRAME_NOFP_COMBINED:
            if (!use_fp) {
                uint64_t total_nofp_sp = sub_sp_sz + saved_cs_sz;
                for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                    MInst ld = minst_make_3(MI_AVR_LD, 2u, loc,
                        mop_preg_def(cs_gp[i]), mop_preg_use(cfg->r_sp),
                        mop_imm((int64_t)(sub_sp_sz + (uint64_t)i * 2u)));
                    ld.aux_width = 2u;
                    PIR_VEC_PUSH(out, ld);
                }
                if (total_nofp_sp > 0u) {
                    PIR_VEC_PUSH(out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc,
                                                   mop_imm((int64_t)total_nofp_sp)));
                }
            } else {
                if (mf->has_alloca_dyn) {
                    if (saved_cs_sz > 0u) {
                        emit_add_imm(out, cfg->r_sp, cfg->r_fp, -(int64_t)saved_cs_sz, loc);
                    } else {
                        PIR_VEC_PUSH(out, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_preg_use(cfg->r_fp)));
                    }
                } else if (sub_sp_sz > 0u) {
                    PIR_VEC_PUSH(out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm((int64_t)sub_sp_sz)));
                }
                for (uint32_t i = n_cs_gp; i > 0u; --i) {
                    PIR_VEC_PUSH(out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cs_gp[i - 1u])));
                }
                PIR_VEC_PUSH(out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cfg->r_fp)));
            }
            break;

        case EMB16_FRAME_STM8_POS:
            if (mf->has_alloca_dyn) {
                PIR_VEC_PUSH(out, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_preg_use(cfg->r_fp)));
            }
            if (sub_sp_sz > 0u) {
                PIR_VEC_PUSH(out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm((int64_t)sub_sp_sz)));
            }
            for (uint32_t i = n_cs_gp; i > 0u; --i) {
                PIR_VEC_PUSH(out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cs_gp[i - 1u])));
            }
            if (use_fp) {
                PIR_VEC_PUSH(out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cfg->r_fp)));
            }
            break;

        case EMB16_FRAME_AVR_Y:
            if (use_fp) {
                if (mf->has_alloca_dyn) {
                    if (local_sz > 0u) {
                        emit_add_imm(out, cfg->r_fp, cfg->r_fp, (int64_t)local_sz, loc);
                    }
                    PIR_VEC_PUSH(out, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_preg_use(cfg->r_fp)));
                } else if (local_sz > 6u) {
                    emit_add_imm(out, cfg->r_fp, cfg->r_fp, (int64_t)local_sz, loc);
                    PIR_VEC_PUSH(out, minst_make_1(MI_AVR_OUT_SP, 2u, loc, mop_preg_use(cfg->r_fp)));
                } else if (local_sz > 0u) {
                    PIR_VEC_PUSH(out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm((int64_t)local_sz)));
                }
            }
            for (uint32_t i = n_cs_gp; i > 0u; --i) {
                PIR_VEC_PUSH(out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cs_gp[i - 1u])));
            }
            if (use_fp) {
                PIR_VEC_PUSH(out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cfg->r_fp)));
            }
            break;

        case EMB16_FRAME_I8051_DUAL:
            if (use_fp) {
                for (uint32_t i = n_cs_gp; i > 0u; --i) {
                    int64_t off = -(int64_t)(i * 2u);
                    PIR_VEC_PUSH(out, minst_make_3(MI_AVR_LD, 2u, loc,
                        mop_preg_def(cs_gp[i - 1u]), mop_preg_use(cfg->r_fp), mop_imm(off)));
                }
                PIR_VEC_PUSH(out, minst_make_2(MI_AVR_MOV, 2u, loc,
                    mop_preg_def(cfg->r_sp), mop_preg_use(cfg->r_fp)));
                PIR_VEC_PUSH(out, minst_make_3(MI_AVR_LD, 2u, loc,
                    mop_preg_def(cfg->r_fp), mop_preg_use(cfg->r_sp), mop_imm(0)));
                PIR_VEC_PUSH(out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm(2)));
            } else {
                if (cs_on_xdata) {
                    int64_t cs_base = (int64_t)(static_out + local_sz);
                    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                        PIR_VEC_PUSH(out, minst_make_3(MI_AVR_LD, 2u, loc,
                            mop_preg_def(cs_gp[i]), mop_preg_use(cfg->r_sp),
                            mop_imm(cs_base + (int64_t)(i * 2u))));
                    }
                } else {
                    for (uint32_t i = n_cs_gp; i > 0u; --i) {
                        PIR_VEC_PUSH(out, minst_make_1(MI_AVR_POP, 2u, loc, mop_preg_def(cs_gp[i - 1u])));
                    }
                }
                if (sub_sp_sz > 0u) {
                    PIR_VEC_PUSH(out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm((int64_t)sub_sp_sz)));
                }
            }
            break;
    }
}

static bool emb16_frame_lower(const Emb16FrameCfg *cfg, MFunc *mf, PirDiag *diag) {
    (void)diag;
    if (mf->blocks.len == 0u) return true;

    bool has_va    = false;
    bool has_inarg = false;
    uint32_t ret_count = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_VA_START)    has_va = true;
            if (ins->op == MI_LOAD_INARG)  has_inarg = true;
            if (ins->op == MI_AVR_RET)     ret_count++;
            if (cfg->scan_explicit_cs) {
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind == MOP_PREG) {
                        MPReg r = ins->ops[k].u.preg;
                        if ((cfg->cs_reg_mask & (uint16_t)(1u << ((uint32_t)r & 15u))) != 0u) {
                            mf->used_callee_gp_mask |= (1u << r);
                        }
                    }
                }
            }
            if (cfg->prescan_cs) cfg->prescan_cs(mf, ins);
        }
    }

    MPReg cs_gp[10];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = 0u; r < 16u; ++r) {
        if ((cfg->cs_reg_mask & (1u << r)) != 0u &&
            (mf->used_callee_gp_mask & (1u << r)) != 0u) {
            cs_gp[n_cs_gp++] = (MPReg)r;
        }
    }

    bool use_fp      = mf->has_alloca_dyn || mf->is_variadic || has_va;
    bool cs_on_xdata = (cfg->frame_mode == EMB16_FRAME_I8051_DUAL) && (mf->has_calls || use_fp);
    uint64_t saved_cs_sz = 0u;
    if (cfg->frame_mode == EMB16_FRAME_I8051_DUAL) {
        saved_cs_sz = cs_on_xdata ? ((uint64_t)n_cs_gp * 2u) : 0u;
    } else if (!cfg->cs_on_hw_stack) {
        saved_cs_sz = (uint64_t)n_cs_gp * 2u;
    }

    uint64_t static_out = 0u;
    if (!mf->has_alloca_dyn) {
        if (cfg->frame_mode == EMB16_FRAME_AVR_Y) {
            static_out = mf->max_out_args_bytes;
        } else if (mf->max_out_args_bytes > 0u) {
            static_out = pir_frame_align_up_u64(mf->max_out_args_bytes, 2u);
        }
    }

    uint64_t local_sz   = 0u;
    uint64_t sub_sp_sz  = 0u;
    int64_t  inarg_base = 0;

    if (cfg->frame_mode == EMB16_FRAME_AVR_Y) {
        /* Place spill slots and small slots (<= 64B) first within Y+1..Y+63. */
        uint64_t cur_off = static_out;
        for (uint32_t pass = 0u; pass < 3u; ++pass) {
            for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                MStackSlot *sl = &mf->slots.data[s];
                uint64_t sz = sl->size > 0u ? sl->size : 1u;
                uint32_t bucket = sl->is_spill ? 0u : ((sz <= 64u) ? 1u : 2u);
                if (bucket != pass) continue;
                sl->fp_offset = 1 + (int64_t)cur_off;
                cur_off += sz;
            }
        }
        local_sz = cur_off;
        use_fp = mf->has_alloca_dyn || mf->is_variadic || has_va || has_inarg ||
                 mf->slots.len > 0u || local_sz > 0u;
        uint64_t saved_sz = (use_fp ? 2u : 0u) + (uint64_t)n_cs_gp * 2u;
        inarg_base = (int64_t)(local_sz + saved_sz + 3u);
        mf->local_frame_size = local_sz;
    } else if (cfg->frame_mode == EMB16_FRAME_STM8_POS) {
        /* Positive offsets relative to SP (!use_fp) or FP (use_fp). Small slots <= 16B first. */
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                MStackSlot *sl = &mf->slots.data[s];
                bool is_small = (sl->size <= cfg->small_slot_thresh);
                if ((pass == 0u) != is_small) continue;
                uint32_t al = (sl->align > 0u) ? sl->align : 2u;
                if (al > 2u) al = 2u;
                local_sz = pir_frame_align_up_u64(local_sz, al);
                sl->fp_offset = (int64_t)(1u + static_out + local_sz);
                local_sz += sl->size;
            }
        }
        local_sz   = pir_frame_align_up_u64(local_sz, 2u);
        sub_sp_sz  = static_out + local_sz;
        inarg_base = (int64_t)((use_fp ? 5u : 3u) + sub_sp_sz + saved_cs_sz);
        mf->local_frame_size = sub_sp_sz + saved_cs_sz + (use_fp ? 2u : 0u);
    } else {
        bool need_align8 = false;
        if (cfg->align8_slots_and_frame) {
            uint32_t max_slot_al = 2u;
            for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                uint32_t al = mf->slots.data[s].align;
                if (al > 8u) al = 8u;
                if (al > max_slot_al) max_slot_al = al;
            }
            need_align8 = mf->has_calls || (max_slot_al > 2u);
        }

        if (use_fp) {
            if (cfg->use_neg_slot_helper) {
                uint64_t cur = 0u;
                pir_frame_layout_slots_neg(mf, &cur, -(int64_t)saved_cs_sz, 2u, 2u, cfg->small_slot_thresh);
                local_sz = pir_frame_align_up_u64(cur, 2u);
                sub_sp_sz = (cfg->frame_mode == EMB16_FRAME_I8051_DUAL)
                            ? (saved_cs_sz + local_sz + static_out)
                            : (local_sz + static_out);
            } else {
                uint64_t cur = saved_cs_sz;
                for (uint32_t pass = 0u; pass < 2u; ++pass) {
                    for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                        MStackSlot *sl = &mf->slots.data[s];
                        uint64_t sz = pir_frame_align_up_u64(sl->size > 0u ? sl->size : 2u, 2u);
                        if ((pass == 0u) != (sz <= cfg->small_slot_thresh)) continue;
                        if (cfg->align8_slots_and_frame) {
                            /* Entry SP is 8B-aligned; FP = entry_SP - 2, so (FP - off) = entry_SP - (off + 2). */
                            uint64_t al = (sl->align > 2u) ? (sl->align > 8u ? 8u : sl->align) : 2u;
                            uint64_t off = pir_frame_align_up_u64(cur + sz + 2u, al) - 2u;
                            sl->fp_offset = -(int64_t)off;
                            cur = off;
                        } else {
                            cur += sz;
                            sl->fp_offset = -(int64_t)cur;
                        }
                    }
                }
                local_sz  = pir_frame_align_up_u64(cur - saved_cs_sz, 2u);
                sub_sp_sz = local_sz + static_out;
                if (need_align8) {
                    uint64_t tot = pir_frame_align_up_u64(2u + saved_cs_sz + sub_sp_sz, 8u);
                    sub_sp_sz = tot - (2u + saved_cs_sz);
                    local_sz  = sub_sp_sz - static_out;
                }
            }
            inarg_base = cfg->cs_on_hw_stack ? 0 : (int64_t)(2u + cfg->retaddr_on_data_stack);
        } else {
            uint64_t pos = static_out;
            for (uint32_t pass = 0u; pass < 2u; ++pass) {
                for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                    MStackSlot *sl = &mf->slots.data[s];
                    uint64_t sz = pir_frame_align_up_u64(sl->size > 0u ? sl->size : 2u, 2u);
                    if ((pass == 0u) != (sz <= cfg->small_slot_thresh)) continue;
                    if (cfg->align8_slots_and_frame) {
                        uint64_t al = (sl->align > 2u) ? (sl->align > 8u ? 8u : sl->align) : 2u;
                        pos = pir_frame_align_up_u64(pos, al);
                    } else {
                        pos = pir_frame_align_up_u64(pos, 2u);
                    }
                    sl->fp_offset = (int64_t)pos;
                    pos += sz;
                }
            }
            uint64_t sub_local_out = pir_frame_align_up_u64(pos, 2u);
            if (cfg->frame_mode == EMB16_FRAME_I8051_DUAL) {
                local_sz   = sub_local_out - static_out;
                sub_sp_sz  = sub_local_out + saved_cs_sz;
                inarg_base = (int64_t)sub_sp_sz;
            } else {
                sub_sp_sz = sub_local_out;
                if (need_align8 && (sub_sp_sz + saved_cs_sz) > 0u) {
                    uint64_t tot = pir_frame_align_up_u64(sub_sp_sz + saved_cs_sz, 8u);
                    sub_sp_sz = tot - saved_cs_sz;
                }
                local_sz   = sub_sp_sz - static_out;
                inarg_base = (int64_t)(sub_sp_sz + saved_cs_sz + cfg->retaddr_on_data_stack);
            }
        }
        mf->local_frame_size = local_sz;
    }

    MPReg frame_base = (cfg->frame_mode == EMB16_FRAME_AVR_Y)
                       ? cfg->r_fp
                       : (use_fp ? cfg->r_fp : cfg->r_sp);
    uint64_t call_adj_align = cfg->align8_slots_and_frame
                              ? 8u
                              : ((cfg->frame_mode == EMB16_FRAME_AVR_Y) ? 1u : 2u);

    uint32_t orig_nb = mf->blocks.len;
    bool has_epilogue = mf->has_alloca_dyn || sub_sp_sz > 0u || n_cs_gp > 0u || use_fp;
    bool do_share_epi = cfg->share_epilogue && (ret_count > 1u) && has_epilogue;
    uint32_t epi_blk_id = orig_nb;

    for (uint32_t b = 0u; b < orig_nb; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u) {
            switch (cfg->frame_mode) {
                case EMB16_FRAME_STD:
                    if (use_fp) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cfg->r_fp)));
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_IN_SP, 2u, 0u, mop_preg_def(cfg->r_fp)));
                    }
                    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cs_gp[i])));
                    }
                    if (sub_sp_sz > 0u) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-(int64_t)sub_sp_sz)));
                    }
                    break;

                case EMB16_FRAME_NOFP_COMBINED:
                    if (!use_fp) {
                        uint64_t total_nofp_sp = sub_sp_sz + saved_cs_sz;
                        if (total_nofp_sp > 0u) {
                            PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u,
                                                            mop_imm(-(int64_t)total_nofp_sp)));
                        }
                        for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                            MInst st = minst_make_3(MI_AVR_ST, 2u, 0u,
                                mop_preg_use(cs_gp[i]), mop_preg_use(cfg->r_sp),
                                mop_imm((int64_t)(sub_sp_sz + (uint64_t)i * 2u)));
                            st.aux_width = 2u;
                            PIR_VEC_PUSH(&out, st);
                        }
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cfg->r_fp)));
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_IN_SP, 2u, 0u, mop_preg_def(cfg->r_fp)));
                        for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                            PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cs_gp[i])));
                        }
                        if (sub_sp_sz > 0u) {
                            PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-(int64_t)sub_sp_sz)));
                        }
                    }
                    break;

                case EMB16_FRAME_STM8_POS:
                    if (use_fp) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cfg->r_fp)));
                    }
                    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cs_gp[i])));
                    }
                    if (sub_sp_sz > 0u) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-(int64_t)sub_sp_sz)));
                    }
                    if (use_fp) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_IN_SP, 2u, 0u, mop_preg_def(cfg->r_fp)));
                    }
                    break;

                case EMB16_FRAME_AVR_Y:
                    if (use_fp) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cfg->r_fp)));
                    }
                    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cs_gp[i])));
                    }
                    if (use_fp) {
                        if (local_sz > 6u) {
                            PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_IN_SP, 2u, 0u, mop_preg_def(cfg->r_fp)));
                            emit_add_imm(&out, cfg->r_fp, cfg->r_fp, -(int64_t)local_sz, 0u);
                            PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_OUT_SP, 2u, 0u, mop_preg_use(cfg->r_fp)));
                        } else {
                            if (local_sz > 0u) {
                                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-(int64_t)local_sz)));
                            }
                            PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_IN_SP, 2u, 0u, mop_preg_def(cfg->r_fp)));
                        }
                    }
                    break;

                case EMB16_FRAME_I8051_DUAL:
                    if (use_fp) {
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-2)));
                        PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, 2u, 0u,
                            mop_preg_use(cfg->r_fp), mop_preg_use(cfg->r_sp), mop_imm(0)));
                        PIR_VEC_PUSH(&out, minst_make_2(MI_AVR_MOV, 2u, 0u,
                            mop_preg_def(cfg->r_fp), mop_preg_use(cfg->r_sp)));
                        if (sub_sp_sz > 0u) {
                            PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-(int64_t)sub_sp_sz)));
                        }
                        for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                            int64_t off = -(int64_t)((i + 1u) * 2u);
                            PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, 2u, 0u,
                                mop_preg_use(cs_gp[i]), mop_preg_use(cfg->r_fp), mop_imm(off)));
                        }
                    } else {
                        if (sub_sp_sz > 0u) {
                            PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, 0u, mop_imm(-(int64_t)sub_sp_sz)));
                        }
                        if (cs_on_xdata) {
                            int64_t cs_base = (int64_t)(static_out + local_sz);
                            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                                PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, 2u, 0u,
                                    mop_preg_use(cs_gp[i]), mop_preg_use(cfg->r_sp),
                                    mop_imm(cs_base + (int64_t)(i * 2u))));
                            }
                        } else {
                            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                                PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_PUSH, 2u, 0u, mop_preg_use(cs_gp[i])));
                            }
                        }
                    }
                    break;
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) continue;
            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg, s = ins.ops[1].u.preg;
                if (d == s) continue;
                uint8_t cw = cfg->preserve_copy_width ? ins.width : 2u;
                PIR_VEC_PUSH(&out, minst_make_2(MI_AVR_MOV, cw, loc, mop_preg_def(d), mop_preg_use(s)));
                continue;
            }
            if (ins.op == MI_FRAME_ADDR) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) ? ins.ops[2].u.imm : 0);
                emit_add_imm(&out, ins.ops[0].u.preg, frame_base, off, loc);
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) ? ins.ops[2].u.imm : 0);
                uint8_t w = cfg->preserve_slot_width ? ins.width : ((ins.width == 1u) ? 1u : 2u);
                MInst ld = minst_make_3(MI_AVR_LD, w, loc,
                    mop_preg_def(ins.ops[0].u.preg), mop_preg_use(frame_base), mop_imm(off));
                ld.is_signed   = ins.is_signed;
                ld.is_volatile = ins.is_volatile;
                if (cfg->unaligned_odd_slot_aux1) {
                    ld.aux_width = (w == 2u && (ins.aux_width == 1u || (off & 1) != 0)) ? 1u : w;
                } else if (cfg->preserve_slot_aux_width) {
                    ld.aux_width = ins.aux_width;
                } else {
                    ld.aux_width = w;
                }
                PIR_VEC_PUSH(&out, ld);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset +
                              ((ins.op_count >= 3u && ins.ops[2].kind == MOP_IMM) ? ins.ops[2].u.imm : 0);
                uint8_t w = cfg->preserve_slot_width ? ins.width : ((ins.width == 1u) ? 1u : 2u);
                MInst st = minst_make_3(MI_AVR_ST, w, loc,
                    mop_preg_use(ins.ops[0].u.preg), mop_preg_use(frame_base), mop_imm(off));
                st.is_volatile = ins.is_volatile;
                if (cfg->unaligned_odd_slot_aux1) {
                    st.aux_width = (w == 2u && (ins.aux_width == 1u || (off & 1) != 0)) ? 1u : w;
                } else if (cfg->preserve_slot_aux_width) {
                    st.aux_width = ins.aux_width;
                } else {
                    st.aux_width = w;
                }
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                int64_t off = inarg_base + ins.ops[1].u.imm;
                uint8_t w = (cfg->frame_mode == EMB16_FRAME_AVR_Y) ? ins.width : 2u;
                MInst ld = minst_make_3(MI_AVR_LD, w, loc,
                    mop_preg_def(ins.ops[0].u.preg), mop_preg_use(frame_base), mop_imm(off));
                if (cfg->frame_mode != EMB16_FRAME_AVR_Y) ld.aux_width = 2u;
                PIR_VEC_PUSH(&out, ld);
                continue;
            }
            if (ins.op == MI_INARG_ADDR) {
                int64_t off = inarg_base + ins.ops[1].u.imm;
                emit_add_imm(&out, ins.ops[0].u.preg, frame_base, off, loc);
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                int64_t off = (int64_t)cfg->sp_off_bias + ins.ops[1].u.imm;
                if (cfg->frame_mode == EMB16_FRAME_AVR_Y) {
                    MPReg src = ins.ops[0].u.preg;
                    if (mf->has_alloca_dyn) {
                        MPReg sp_tmp = (src == cfg->r_t0) ? cfg->r_t1 : cfg->r_t0;
                        PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_IN_SP, 2u, loc, mop_preg_def(sp_tmp)));
                        PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, ins.width, loc,
                            mop_preg_use(src), mop_preg_use(sp_tmp), mop_imm(off)));
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_3(MI_AVR_ST, ins.width, loc,
                            mop_preg_use(src), mop_preg_use(cfg->r_fp), mop_imm(off)));
                    }
                } else {
                    MInst st = minst_make_3(MI_AVR_ST, 2u, loc,
                        mop_preg_use(ins.ops[0].u.preg), mop_preg_use(cfg->r_sp), mop_imm(off));
                    st.aux_width = 2u;
                    PIR_VEC_PUSH(&out, st);
                }
                continue;
            }
            if (ins.op == MI_COPY_OUTARG_MEM) {
                MPReg src_p = ins.ops[0].u.preg;
                int64_t out_off = (int64_t)cfg->sp_off_bias + ins.ops[1].u.imm;
                uint32_t sz = ins.aux_id;
                MPReg tmp = (src_p == cfg->r_t0) ? cfg->r_t1 : cfg->r_t0;
                uint32_t k = 0u;
                while (k + 2u <= sz) {
                    MInst ld = minst_make_3(MI_AVR_LD, 2u, loc,
                        mop_preg_def(tmp), mop_preg_use(src_p), mop_imm((int64_t)k));
                    ld.aux_width = cfg->unaligned_odd_slot_aux1 ? 1u : 2u;
                    PIR_VEC_PUSH(&out, ld);
                    MInst st = minst_make_3(MI_AVR_ST, 2u, loc,
                        mop_preg_use(tmp), mop_preg_use(cfg->r_sp), mop_imm(out_off + (int64_t)k));
                    st.aux_width = 2u;
                    PIR_VEC_PUSH(&out, st);
                    k += 2u;
                }
                if (k < sz) {
                    MInst ld = minst_make_3(MI_AVR_LD, 1u, loc,
                        mop_preg_def(tmp), mop_preg_use(src_p), mop_imm((int64_t)k));
                    ld.aux_width = 1u;
                    PIR_VEC_PUSH(&out, ld);
                    MInst st = minst_make_3(MI_AVR_ST, 1u, loc,
                        mop_preg_use(tmp), mop_preg_use(cfg->r_sp), mop_imm(out_off + (int64_t)k));
                    st.aux_width = 1u;
                    PIR_VEC_PUSH(&out, st);
                }
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap = ins.ops[0].u.preg;
                MPReg tmp = (ap == cfg->r_t0) ? cfg->r_t1 : cfg->r_t0;
                emit_add_imm(&out, tmp, frame_base, inarg_base + (int64_t)mf->va_fixed_stack_bytes, loc);
                MInst st = minst_make_3(MI_AVR_ST, 2u, loc, mop_preg_use(tmp), mop_preg_use(ap), mop_imm(0));
                if (cfg->frame_mode != EMB16_FRAME_AVR_Y && cfg->frame_mode != EMB16_FRAME_STM8_POS) {
                    st.aux_width = 2u;
                }
                PIR_VEC_PUSH(&out, st);
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN) {
                if (mf->has_alloca_dyn &&
                    (cfg->frame_mode == EMB16_FRAME_AVR_Y || ins.ops[0].u.imm > 0)) {
                    int64_t adj = (cfg->frame_mode == EMB16_FRAME_AVR_Y)
                                  ? ins.ops[0].u.imm
                                  : (int64_t)pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, call_adj_align);
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm(-adj)));
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn &&
                    (cfg->frame_mode == EMB16_FRAME_AVR_Y || ins.ops[0].u.imm > 0)) {
                    int64_t adj = (cfg->frame_mode == EMB16_FRAME_AVR_Y)
                                  ? ins.ops[0].u.imm
                                  : (int64_t)pir_frame_align_up_u64((uint64_t)ins.ops[0].u.imm, call_adj_align);
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_ADJ_SP, 2u, loc, mop_imm(adj)));
                }
                continue;
            }
            if (ins.op == MI_AVR_RET) {
                if (do_share_epi) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_AVR_JMP, 2u, loc, mop_block(epi_blk_id)));
                    PIR_VEC_PUSH(&blk->succs, epi_blk_id);
                    continue;
                }
                emb16_emit_epilogue_seq(cfg, mf, &out, use_fp, cs_on_xdata, local_sz,
                                        static_out, sub_sp_sz, saved_cs_sz, cs_gp, n_cs_gp, loc);
                PIR_VEC_PUSH(&out, ins);
                continue;
            }
            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
        if (!cfg->use_cross_blk_liveness) {
            emb16_peephole_block(cfg, mf, blk, 0xFFFFu);
        }
    }

    if (do_share_epi) {
        MBlock epi;
        memset(&epi, 0, sizeof(epi));
        epi.id    = epi_blk_id;
        epi.label = "epilogue";
        emb16_emit_epilogue_seq(cfg, mf, &epi.insts, use_fp, cs_on_xdata, local_sz,
                                static_out, sub_sp_sz, saved_cs_sz, cs_gp, n_cs_gp, 0u);
        PIR_VEC_PUSH(&epi.insts, minst_make(MI_AVR_RET, 2u, 0u));
        PIR_VEC_PUSH(&mf->blocks, epi);
    }

    if (cfg->use_cross_blk_liveness) {
        uint16_t *live_out = emb16_compute_blk_liveness(cfg, mf, false);
        for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
            emb16_peephole_block(cfg, mf, &mf->blocks.data[b], live_out[b]);
        }
        free(live_out);
    }

    return true;
}

/* =========================================================================
 * Target-Specific Hooks (AVR, MSP430, STM8, i8051)
 * ========================================================================= */

static bool avr_extra_peephole(MBlock *blk, uint32_t j, uint32_t k, const uint16_t *live_after) {
    MInst *ins = &blk->insts.data[j];
    MInst *nxt = &blk->insts.data[k];

    /* Pattern 4: ZEXT8 rD, rS; SHLI rD, rD, >= 8 -> SHLI rD, rS, >= 8 (high byte overwritten). */
    if (ins->op == MI_AVR_ZEXT8 && nxt->op == MI_AVR_SHLI && nxt->width == 2u &&
        nxt->ops[2].u.imm >= 8 &&
        ins->ops[0].u.preg == nxt->ops[0].u.preg &&
        ins->ops[0].u.preg == nxt->ops[1].u.preg) {
        nxt->ops[1].u.preg = ins->ops[1].u.preg;
        ins->op = MI_NOP;
        return true;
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
                    return true;
                }
            } else if (nxt->op == MI_AVR_MUL &&
                       nxt->ops[0].u.preg != rS && nxt->ops[0].u.preg != rT &&
                       (nxt->ops[1].u.preg == rT || nxt->ops[2].u.preg == rT)) {
                if (nxt->ops[1].u.preg == rT) nxt->ops[1].u.preg = rS;
                if (nxt->ops[2].u.preg == rT) nxt->ops[2].u.preg = rS;
                ins->op = MI_NOP;
                return true;
            } else if ((nxt->op == MI_AVR_ADD || nxt->op == MI_AVR_AND ||
                        nxt->op == MI_AVR_OR  || nxt->op == MI_AVR_XOR) &&
                       nxt->ops[0].u.preg != rT &&
                       ((nxt->ops[1].u.preg == rT && nxt->ops[0].u.preg == nxt->ops[2].u.preg) ||
                        (nxt->ops[2].u.preg == rT && nxt->ops[0].u.preg == nxt->ops[1].u.preg))) {
                if (nxt->ops[1].u.preg == rT) nxt->ops[1].u.preg = rS;
                if (nxt->ops[2].u.preg == rT) nxt->ops[2].u.preg = rS;
                ins->op = MI_NOP;
                return true;
            }
        }
    }
    return false;
}

static MPReg msp_frame_pick_tmp(MPReg a, MPReg b, MPReg c) {
    static const MPReg CANDS[3] = { MSP_R11, MSP_R10, MSP_R9 };
    for (uint32_t i = 0u; i < 3u; ++i) {
        if (CANDS[i] != a && CANDS[i] != b && CANDS[i] != c) return CANDS[i];
    }
    return MREG_NONE;
}

static void msp_mark_if_cs(MFunc *mf, MPReg r) {
    if (r >= MSP_R5 && r <= MSP_R10) {
        mf->used_callee_gp_mask |= (1u << r);
    }
}

static void msp_prescan_cs(MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_AVR_LD:
        case MI_AVR_ST:
            if (ins->width == 2u && ins->aux_width == 1u) {
                msp_mark_if_cs(mf, msp_frame_pick_tmp(ins->ops[0].u.preg, ins->ops[1].u.preg, MREG_NONE));
            }
            break;
        case MI_LOAD_SLOT:
        case MI_STORE_SLOT: {
            uint8_t w = (ins->width == 1u) ? 1u : 2u;
            bool odd = (ins->op_count >= 3u && (ins->ops[2].u.imm & 1) != 0);
            if (w == 2u && (ins->aux_width == 1u || odd)) {
                msp_mark_if_cs(mf, msp_frame_pick_tmp(ins->ops[0].u.preg, MSP_SP, MREG_NONE));
            }
            break;
        }
        case MI_AVR_SUB:
            if (ins->ops[0].u.preg == ins->ops[2].u.preg &&
                ins->ops[0].u.preg != ins->ops[1].u.preg) {
                msp_mark_if_cs(mf, msp_frame_pick_tmp(ins->ops[0].u.preg, ins->ops[1].u.preg, MREG_NONE));
            }
            break;
        case MI_AVR_MUL: {
            MPReg d = ins->ops[0].u.preg, b_reg = ins->ops[2].u.preg;
            MPReg ta = msp_frame_pick_tmp(d, b_reg, MREG_NONE);
            MPReg tb = msp_frame_pick_tmp(d, ta, MREG_NONE);
            msp_mark_if_cs(mf, ta);
            msp_mark_if_cs(mf, tb);
            break;
        }
        case MI_AVR_SHL:
        case MI_AVR_SHR:
        case MI_AVR_SAR:
            msp_mark_if_cs(mf, msp_frame_pick_tmp(ins->ops[0].u.preg, ins->ops[1].u.preg, MREG_NONE));
            break;
        case MI_AVR_ATOMIC_RMW:
            if ((PirRmwOp)ins->aux_id != PIR_RMW_XCHG) {
                msp_mark_if_cs(mf, msp_frame_pick_tmp(ins->ops[0].u.preg,
                                                      ins->ops[1].u.preg,
                                                      ins->ops[2].u.preg));
            }
            break;
        case MI_AVR_SWITCH_TBL:
            msp_mark_if_cs(mf, msp_frame_pick_tmp(ins->ops[0].u.preg, MREG_NONE, MREG_NONE));
            break;
        case MI_COPY_OUTARG_MEM: {
            MPReg src_p = ins->ops[0].u.preg;
            MPReg tmp = (src_p == MSP_R11) ? MSP_R10 : MSP_R11;
            msp_mark_if_cs(mf, tmp);
            if (ins->aux_id >= 2u) {
                msp_mark_if_cs(mf, msp_frame_pick_tmp(tmp, src_p, MREG_NONE));
            }
            break;
        }
        case MI_VA_START: {
            MPReg ap = ins->ops[0].u.preg;
            MPReg tmp = (ap == MSP_R11) ? MSP_R10 : MSP_R11;
            msp_mark_if_cs(mf, tmp);
            break;
        }
        default:
            break;
    }
}

static bool stm8_extra_peephole(MBlock *blk, uint32_t j, uint32_t k, const uint16_t *live_after) {
    MInst *ins = &blk->insts.data[j];
    MInst *nxt = &blk->insts.data[k];

    /* Pattern 4: ADDI rT, rB, off; LD/ST ..., disp(rT) with rT dead -> fold off into disp! */
    if (ins->op == MI_AVR_ADDI && ins->width == 2u &&
        (nxt->op == MI_AVR_LD || nxt->op == MI_AVR_ST)) {
        MPReg rT = ins->ops[0].u.preg, rB = ins->ops[1].u.preg;
        int64_t off = ins->ops[2].u.imm;
        if (nxt->ops[1].u.preg == rT &&
            (nxt->op == MI_AVR_LD || nxt->ops[0].u.preg != rT) &&
            ((rT == nxt->ops[0].u.preg && nxt->op == MI_AVR_LD) ||
             (live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u)) {
            int64_t ndisp = off + nxt->ops[2].u.imm;
            if (ndisp >= -32768 && ndisp <= 32767 &&
                !(rB == STM8_SP && (ndisp < 0 || ndisp > 255))) {
                nxt->ops[1].u.preg = rB;
                nxt->ops[2].u.imm  = ndisp;
                ins->op = MI_NOP;
                return true;
            }
        }
    }

    /* Pattern 5: Pure ALU rT, ...; MOV rD, rT with rT dead -> ALU rD, ... */
    if (emb16_is_pure_reg_def(ins->op) && ins->op != MI_AVR_MOV && ins->op != MI_AVR_BITOP &&
        nxt->op == MI_AVR_MOV &&
        ins->ops[0].u.preg == nxt->ops[1].u.preg &&
        nxt->ops[0].u.preg != STM8_SP &&
        (live_after[k] & (uint16_t)(1u << ((uint32_t)ins->ops[0].u.preg & 15u))) == 0u) {
        ins->ops[0].u.preg = nxt->ops[0].u.preg;
        nxt->op = MI_NOP;
        return true;
    }
    return false;
}

static void stm8_post_peephole(const Emb16FrameCfg *cfg, const MFunc *mf, MBlock *blk,
                               uint16_t live_out_mask, uint16_t *live_after) {
    uint32_t n = blk->insts.len;
    uint16_t live = (uint16_t)(live_out_mask & (uint16_t)~(unsigned)cfg->scratch_mask);
    for (uint32_t j = n; j-- > 0u; ) {
        const MInst *ins = &blk->insts.data[j];
        live_after[j] = live;
        if (ins->op == MI_NOP) continue;
        uint16_t w = emb16_inst_writes(cfg, ins);
        uint16_t r = emb16_inst_reads(cfg, mf, ins);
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

static bool i8051_extra_peephole(MBlock *blk, uint32_t j, uint32_t k, const uint16_t *live_after) {
    uint32_t n = blk->insts.len;
    MInst *ins = &blk->insts.data[j];
    MInst *nxt = &blk->insts.data[k];

    /* Pattern 6: ZEXT8 rD, rA; BR_CMP(w=2) rD, #imm8, cc, tgt -> BR_CMP(w=1) unsigned cc! */
    if (ins->op == MI_AVR_ZEXT8 && nxt->op == MI_AVR_BR_CMP && nxt->width == 2u &&
        nxt->ops[0].kind == MOP_PREG && nxt->ops[0].u.preg == ins->ops[0].u.preg &&
        nxt->ops[1].kind == MOP_IMM) {
        uint16_t uimm = (uint16_t)(nxt->ops[1].u.imm & 0xFFFF);
        if (uimm <= 255u) {
            MCond cc = nxt->ops[2].u.cond;
            MCond ucc = cc;
            bool ok = true;
            if (cc == MCOND_LT)      ucc = MCOND_CC;
            else if (cc == MCOND_GE) ucc = MCOND_CS;
            else if (cc == MCOND_LE) ucc = MCOND_LS;
            else if (cc == MCOND_GT) ucc = MCOND_HI;
            else if (cc != MCOND_EQ && cc != MCOND_NE && cc != MCOND_CC &&
                     cc != MCOND_CS && cc != MCOND_HI && cc != MCOND_LS) ok = false;
            if (ok) {
                nxt->width = 1u;
                nxt->ops[2].u.cond = ucc;
                return true;
            }
        }
    }

    /* Pattern 7: ADDI(w=2) rT, rB, d1; LD/ST [rT + d2] with rT dead -> LD/ST [rB + d1+d2]. */
    if (ins->op == MI_AVR_ADDI && ins->width == 2u &&
        (nxt->op == MI_AVR_LD || nxt->op == MI_AVR_ST)) {
        MPReg rT = ins->ops[0].u.preg, rB = ins->ops[1].u.preg;
        MPReg mem_b = nxt->ops[1].u.preg;
        bool rT_dead = ((live_after[k] & (uint16_t)(1u << ((uint32_t)rT & 15u))) == 0u);
        if (nxt->op == MI_AVR_LD && mem_b == rT &&
            (rT_dead || nxt->ops[0].u.preg == rT)) {
            int16_t dsum = (int16_t)((uint16_t)ins->ops[2].u.imm + (uint16_t)nxt->ops[2].u.imm);
            nxt->ops[1].u.preg = rB;
            nxt->ops[2].u.imm  = (int64_t)dsum;
            ins->op = MI_NOP;
            return true;
        }
        if (nxt->op == MI_AVR_ST && mem_b == rT && nxt->ops[0].u.preg != rT && rT_dead) {
            int16_t dsum = (int16_t)((uint16_t)ins->ops[2].u.imm + (uint16_t)nxt->ops[2].u.imm);
            nxt->ops[1].u.preg = rB;
            nxt->ops[2].u.imm  = (int64_t)dsum;
            ins->op = MI_NOP;
            return true;
        }
    }

    /* Pattern 8: 32-bit chained ADD fusion -> single MI_AVR_ADD32! */
    if ((ins->op == MI_AVR_ADD || ins->op == MI_AVR_ADDI) && ins->width == 2u &&
        nxt->op == MI_AVR_CMP_SET && nxt->width == 2u &&
        nxt->ops[3].u.cond == MCOND_CC) {
        uint32_t k2 = k + 1u;
        while (k2 < n && blk->insts.data[k2].op == MI_NOP) k2++;
        uint32_t k3 = (k2 < n) ? (k2 + 1u) : n;
        while (k3 < n && blk->insts.data[k3].op == MI_NOP) k3++;
        if (k3 < n) {
            MInst *i2 = &blk->insts.data[k2];
            MInst *i3 = &blk->insts.data[k3];
            MPReg dlo = ins->ops[0].u.preg;
            MPReg alo = ins->ops[1].u.preg;
            MPReg cy  = nxt->ops[0].u.preg;
            bool cmp_ok = (nxt->ops[1].u.preg == dlo && cy != dlo);
            if (cmp_ok) {
                if (ins->op == MI_AVR_ADD) {
                    MPReg blo = ins->ops[2].u.preg;
                    cmp_ok = (nxt->ops[2].kind == MOP_PREG &&
                              nxt->ops[2].u.preg != dlo &&
                              (nxt->ops[2].u.preg == alo || nxt->ops[2].u.preg == blo));
                } else {
                    cmp_ok = (nxt->ops[2].kind == MOP_IMM &&
                              ((uint16_t)nxt->ops[2].u.imm == (uint16_t)ins->ops[2].u.imm));
                }
            }
            if (cmp_ok &&
                (i2->op == MI_AVR_ADD || i2->op == MI_AVR_ADDI) && i2->width == 2u &&
                i3->op == MI_AVR_ADD && i3->width == 2u) {
                MPReg thi = i2->ops[0].u.preg;
                MPReg ahi = i2->ops[1].u.preg;
                MPReg dhi = i3->ops[0].u.preg;
                bool i2_ok = (thi != dlo && thi != cy && ahi != dlo && ahi != cy);
                if (i2_ok && i2->op == MI_AVR_ADD) {
                    MPReg bhi = i2->ops[2].u.preg;
                    if (bhi == dlo || bhi == cy) i2_ok = false;
                }
                bool i3_ok = ((i3->ops[1].u.preg == thi && i3->ops[2].u.preg == cy) ||
                              (i3->ops[1].u.preg == cy  && i3->ops[2].u.preg == thi));
                bool cy_dead  = (cy == dhi) ||
                                ((live_after[k3] & (uint16_t)(1u << ((uint32_t)cy & 15u))) == 0u);
                bool thi_dead = (thi == dhi) ||
                                ((live_after[k3] & (uint16_t)(1u << ((uint32_t)thi & 15u))) == 0u);
                if (i2_ok && i3_ok && dhi != dlo && cy_dead && thi_dead) {
                    MOperand op_blo = ins->ops[2];
                    MOperand op_bhi = i2->ops[2];
                    ins->op       = MI_AVR_ADD32;
                    ins->width    = 2u;
                    ins->op_count = 6u;
                    ins->ops[0]   = mop_preg_def(dlo);
                    ins->ops[1]   = mop_preg_def(dhi);
                    ins->ops[2]   = mop_preg_use(alo);
                    ins->ops[3]   = mop_preg_use(ahi);
                    ins->ops[4]   = op_blo;
                    ins->ops[5]   = op_bhi;
                    nxt->op = MI_NOP;
                    i2->op  = MI_NOP;
                    i3->op  = MI_NOP;
                    return true;
                }
            }
        }
    }
    return false;
}

/* =========================================================================
 * Target-Specific Configurations & Entry Points
 * ========================================================================= */

static const Emb16FrameCfg g_msp430_cfg = {
    .r_fp                    = MSP_FP,
    .r_sp                    = MSP_SP,
    .r_t0                    = MSP_R11,
    .r_t1                    = MSP_R10,
    .r_t2                    = MSP_R9,
    .cs_reg_mask             = EMB16_RANGE(MSP_R5, MSP_R10),
    .call_read_mask          = EMB16_RANGE(MSP_R12, MSP_R15) | EMB16_BIT(MSP_SP),
    .call_write_mask         = EMB16_RANGE(MSP_R11, MSP_R15),
    .ret_read_mask           = 0xF7F2u,
    .scratch_mask            = EMB16_RANGE(MSP_R9, MSP_R11),
    .retaddr_on_data_stack   = 2u,
    .small_slot_thresh       = 64u,
    .peep_flags              = EMB16_PEEP_MOV_ZEXT8,
    .frame_mode              = EMB16_FRAME_STD,
    .scan_explicit_cs        = true,
    .push_pop_read_sp        = true,
    .pat12_skip_unaligned16  = true,
    .use_neg_slot_helper     = true,
    .unaligned_odd_slot_aux1 = true,
    .prescan_cs              = msp_prescan_cs,
};

uint16_t *pir_msp430_compute_blk_liveness(const MFunc *mf) {
    return emb16_compute_blk_liveness(&g_msp430_cfg, mf, true);
}

bool pir_msp430_frame_lower(MFunc *mf, PirDiag *diag) {
    return emb16_frame_lower(&g_msp430_cfg, mf, diag);
}

bool pir_avr_frame_lower(MFunc *mf, PirDiag *diag) {
    static const Emb16FrameCfg avr_cfg = {
        .r_fp                    = AVR_FP_REG,
        .r_sp                    = MREG_NONE,
        .r_t0                    = AVR_SCRATCH_GP1,
        .r_t1                    = AVR_SCRATCH_GP0,
        .r_t2                    = AVR_SCRATCH_GP2,
        .cs_reg_mask             = EMB16_RANGE(1u, 8u),
        .call_read_mask          = 0x5FF0u,
        .call_write_mask         = (uint16_t)((1u << 9) | (1u << 10) | (1u << 11) |
                                              (1u << 12) | (1u << 13) | (1u << 15)),
        .ret_read_mask           = 0x5FFEu,
        .scratch_mask            = (uint16_t)((1u << 8) | (1u << 13) | (1u << 15)),
        .sp_off_bias             = 1u,
        .frame_mode              = EMB16_FRAME_AVR_Y,
        .preserve_slot_width     = true,
        .preserve_slot_aux_width = true,
        .extra_peephole          = avr_extra_peephole,
    };
    return emb16_frame_lower(&avr_cfg, mf, diag);
}

bool pir_stm8_frame_lower(MFunc *mf, PirDiag *diag) {
    static const Emb16FrameCfg stm8_cfg = {
        .r_fp                    = STM8_FP,
        .r_sp                    = STM8_SP,
        .r_t0                    = STM8_SCRATCH_GP0,
        .r_t1                    = STM8_SCRATCH_GP1,
        .r_t2                    = STM8_SCRATCH_GP2,
        .cs_reg_mask             = EMB16_RANGE(STM8_R4, STM8_R9) | EMB16_BIT(STM8_R13),
        .call_read_mask          = EMB16_RANGE(STM8_R0, STM8_R3) | EMB16_BIT(STM8_SP),
        .call_write_mask         = EMB16_RANGE(STM8_R0, STM8_R3) | EMB16_RANGE(STM8_R10, STM8_R12),
        .ret_read_mask           = EMB16_RANGE(STM8_R4, STM8_R9) | EMB16_BIT(STM8_R13) |
                                   EMB16_BIT(STM8_SP) | EMB16_BIT(STM8_FP),
        .scratch_mask            = EMB16_RANGE(STM8_R11, STM8_R13),
        .pat1_forbid_rs_mask     = EMB16_BIT(STM8_SP),
        .pat2_forbid_rd_mask     = EMB16_BIT(STM8_SP),
        .small_slot_thresh       = 16u,
        .sp_off_bias             = 1u,
        .frame_mode              = EMB16_FRAME_STM8_POS,
        .push_pop_read_sp        = true,
        .push_pop_write_sp       = true,
        .share_epilogue          = true,
        .use_cross_blk_liveness  = true,
        .exact_ret_reg_mask      = true,
        .preserve_slot_width     = true,
        .preserve_slot_aux_width = true,
        .preserve_copy_width     = true,
        .extra_peephole          = stm8_extra_peephole,
        .post_peephole           = stm8_post_peephole,
    };
    return emb16_frame_lower(&stm8_cfg, mf, diag);
}

bool pir_i8051_frame_lower(MFunc *mf, PirDiag *diag) {
    static const Emb16FrameCfg i8051_cfg = {
        .r_fp                   = I8051_FP,
        .r_sp                   = I8051_SP,
        .r_t0                   = I8051_R11,
        .r_t1                   = I8051_R12,
        .r_t2                   = I8051_R13,
        .cs_reg_mask            = EMB16_RANGE(I8051_R4, I8051_R9) | EMB16_BIT(I8051_R13),
        .call_read_mask         = EMB16_RANGE(I8051_R0, I8051_R3) | EMB16_BIT(I8051_SP),
        .call_write_mask        = EMB16_RANGE(I8051_R0, I8051_R3) | EMB16_RANGE(I8051_R10, I8051_R12),
        .ret_read_mask          = EMB16_RANGE(I8051_R4, I8051_R9) | EMB16_BIT(I8051_R13) |
                                  EMB16_BIT(I8051_SP) | EMB16_BIT(I8051_FP),
        .scratch_mask           = EMB16_RANGE(I8051_R11, I8051_R13),
        .small_slot_thresh      = 64u,
        .peep_flags             = EMB16_PEEP_MOV_ZEXT8 | EMB16_PEEP_ADDI_ZEXT8_W1,
        .frame_mode             = EMB16_FRAME_I8051_DUAL,
        .scan_explicit_cs       = true,
        .use_cross_blk_liveness = true,
        .exact_ret_reg_mask     = true,
        .use_neg_slot_helper    = true,
        .extra_peephole         = i8051_extra_peephole,
    };
    return emb16_frame_lower(&i8051_cfg, mf, diag);
}

bool pir_pic_frame_lower(MFunc *mf, PirDiag *diag) {
    static const Emb16FrameCfg pic_cfg = {
        .r_fp                   = PIC_FP,
        .r_sp                   = PIC_SP,
        .r_t0                   = PIC_T0,
        .r_t1                   = PIC_T1,
        .r_t2                   = PIC_T2,
        .cs_reg_mask            = EMB16_RANGE(PIC_R4, PIC_R7),
        .call_read_mask         = EMB16_RANGE(PIC_R0, PIC_R3) | EMB16_BIT(PIC_SP),
        .call_write_mask        = EMB16_RANGE(PIC_R0, PIC_R3) | EMB16_RANGE(PIC_T0, PIC_T2),
        .ret_read_mask          = EMB16_RANGE(PIC_R0, PIC_R7) | EMB16_BIT(PIC_FP) | EMB16_BIT(PIC_SP),
        .scratch_mask           = EMB16_RANGE(PIC_T0, PIC_T2),
        .pat2_forbid_rd_mask    = EMB16_BIT(PIC_SP) | EMB16_BIT(PIC_FP),
        .small_slot_thresh      = 32u,
        .pat6_disp_min          = -128,
        .pat6_disp_max          = 126,
        .peep_flags             = EMB16_PEEP_MOV_ZEXT8 | EMB16_PEEP_ZEXT8_ELIDE |
                                  EMB16_PEEP_ADDI_ZEXT8_W1 | EMB16_PEEP_ADDR_FOLD,
        .frame_mode             = EMB16_FRAME_STD,
        .scan_explicit_cs       = true,
        .push_pop_read_sp       = true,
        .pat6_only_sp_fp        = true,
        .align8_slots_and_frame = true,
    };
    return emb16_frame_lower(&pic_cfg, mf, diag);
}

bool pir_z80_frame_lower(MFunc *mf, PirDiag *diag) {
    static const Emb16FrameCfg z80_cfg = {
        .r_fp                  = Z80_FP,
        .r_sp                  = Z80_SP,
        .r_t0                  = Z80_T0,
        .r_t1                  = Z80_T1,
        .r_t2                  = Z80_T2,
        .cs_reg_mask           = EMB16_RANGE(Z80_R4, Z80_R9),
        .call_read_mask        = EMB16_RANGE(Z80_R0, Z80_R3) | EMB16_BIT(Z80_SP),
        .call_write_mask       = EMB16_RANGE(Z80_R0, Z80_R3) | EMB16_RANGE(Z80_T0, Z80_T2),
        .ret_read_mask         = EMB16_RANGE(Z80_R0, Z80_R9) | EMB16_BIT(Z80_FP) | EMB16_BIT(Z80_SP),
        .scratch_mask          = EMB16_RANGE(Z80_T0, Z80_T2),
        .pat1_forbid_rs_mask   = EMB16_BIT(Z80_SP) | EMB16_BIT(Z80_FP),
        .pat2_forbid_rd_mask   = EMB16_BIT(Z80_SP) | EMB16_BIT(Z80_FP),
        .retaddr_on_data_stack = 2u,
        .small_slot_thresh     = 32u,
        .pat6_disp_min         = -32768,
        .pat6_disp_max         = 32767,
        .peep_flags            = EMB16_PEEP_MOV_ZEXT8 | EMB16_PEEP_ZEXT8_ELIDE |
                                 EMB16_PEEP_ADDI_ZEXT8_W1 | EMB16_PEEP_ADDR_FOLD,
        .frame_mode            = EMB16_FRAME_STD,
        .scan_explicit_cs      = true,
        .push_pop_read_sp      = true,
        .push_pop_write_sp     = true,
    };
    return emb16_frame_lower(&z80_cfg, mf, diag);
}

bool pir_mos65_frame_lower(MFunc *mf, PirDiag *diag) {
    static const Emb16FrameCfg mos65_cfg = {
        .r_fp                = MOS65_FP,
        .r_sp                = MOS65_SP,
        .r_t0                = MOS65_T0,
        .r_t1                = MOS65_T1,
        .r_t2                = MOS65_T2,
        .cs_reg_mask         = EMB16_RANGE(MOS65_R4, MOS65_R9),
        .call_read_mask      = EMB16_RANGE(MOS65_R0, MOS65_R3) | EMB16_BIT(MOS65_SP),
        .call_write_mask     = EMB16_RANGE(MOS65_R0, MOS65_R3) | EMB16_BIT(MOS65_R10) |
                               EMB16_RANGE(MOS65_T0, MOS65_T2),
        .ret_read_mask       = EMB16_RANGE(MOS65_R0, MOS65_R9) | EMB16_BIT(MOS65_FP) | EMB16_BIT(MOS65_SP),
        .scratch_mask        = EMB16_RANGE(MOS65_T0, MOS65_T2),
        .pat2_forbid_rd_mask = EMB16_BIT(MOS65_SP) | EMB16_BIT(MOS65_FP),
        .small_slot_thresh   = 64u,
        .pat6_disp_min       = 0,
        .pat6_disp_max       = 254,
        .peep_flags          = EMB16_PEEP_MOV_ZEXT8 | EMB16_PEEP_ZEXT8_ELIDE |
                               EMB16_PEEP_ADDI_ZEXT8_W1 | EMB16_PEEP_ADDR_FOLD,
        .frame_mode          = EMB16_FRAME_NOFP_COMBINED,
        .scan_explicit_cs    = true,
        .push_pop_read_sp    = true,
    };
    return emb16_frame_lower(&mos65_cfg, mf, diag);
}

bool pir_pic24_frame_lower(MFunc *mf, PirDiag *diag) {
    static const Emb16FrameCfg pic24_cfg = {
        .r_fp                = PIC24_FP,
        .r_sp                = PIC24_SP,
        .r_t0                = PIC24_SCRATCH_GP0,
        .r_t1                = PIC24_SCRATCH_GP1,
        .r_t2                = PIC24_SCRATCH_GP2,
        .cs_reg_mask         = EMB16_RANGE(PIC24_W8, PIC24_W12),
        .call_read_mask      = EMB16_RANGE(PIC24_W0, PIC24_W3) | EMB16_BIT(PIC24_SP),
        .call_write_mask     = EMB16_RANGE(PIC24_W0, PIC24_W7),
        .ret_read_mask       = EMB16_RANGE(PIC24_W0, PIC24_W3) | EMB16_RANGE(PIC24_W8, PIC24_W12) |
                               EMB16_BIT(PIC24_FP) | EMB16_BIT(PIC24_SP),
        .scratch_mask        = EMB16_RANGE(PIC24_W6, PIC24_W7) | EMB16_BIT(PIC24_W12),
        .pat2_forbid_rd_mask = EMB16_BIT(PIC24_SP) | EMB16_BIT(PIC24_FP),
        .small_slot_thresh   = 64u,
        .pat6_disp_min       = -512,
        .pat6_disp_max       = 511,
        .peep_flags          = EMB16_PEEP_MOV_ZEXT8 | EMB16_PEEP_ZEXT8_ELIDE |
                               EMB16_PEEP_ADDI_ZEXT8_W1 | EMB16_PEEP_ADDR_FOLD,
        .frame_mode          = EMB16_FRAME_STD,
        .scan_explicit_cs    = true,
        .push_pop_read_sp    = true,
        .cs_on_hw_stack      = true,
    };
    return emb16_frame_lower(&pic24_cfg, mf, diag);
}
