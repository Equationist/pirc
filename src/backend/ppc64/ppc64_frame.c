/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * Unified PowerPC Frame Layout, Prologue/Epilogue Lowering, and Post-RA Optimization
 * for both PPC32 (SysV SVR4, Big-Endian) and PPC64 (ELFv2 LE/BE, POWER8).
 *
 * Exposes both pir_ppc32_frame_lower() and pir_ppc64_frame_lower().
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "backend/ppc32/ppc32_common.h"

#include <stdlib.h>
#include <string.h>

static bool fits_simm16(int64_t v) {
    return v >= -32768 && v <= 32767;
}

static bool fits_ds_imm(int64_t v, uint8_t width, bool is_signed) {
    if (!fits_simm16(v)) return false;
    /* ld, std, lwa are DS-form instructions requiring 4-byte aligned displacement. */
    if (width == 8u || (width == 4u && is_signed)) {
        return (v & 3) == 0;
    }
    return true;
}

static void emit_add_off(MInstVec *out, uint8_t ptr_w, MPReg dst, MPReg base, int64_t off,
                         MPReg scratch, uint32_t loc) {
    if (off == 0) {
        if (dst != base) {
            PIR_VEC_PUSH(out, minst_make_2(MI_PPC_MR, ptr_w, loc,
                mop_preg_def(dst), mop_preg_use(base)));
        }
        return;
    }
    if (fits_simm16(off)) {
        PIR_VEC_PUSH(out, minst_make_3(MI_PPC_ADDI, ptr_w, loc,
            mop_preg_def(dst), mop_preg_use(base), mop_imm(off)));
        return;
    }
    PIR_VEC_PUSH(out, minst_make_2(MI_PPC_LI, ptr_w, loc, mop_preg_def(scratch), mop_imm(off)));
    PIR_VEC_PUSH(out, minst_make_3(MI_PPC_ADD, ptr_w, loc,
        mop_preg_def(dst), mop_preg_use(base), mop_preg_use(scratch)));
}

static void emit_vec_mem_at_off(MInstVec *out, bool is_load, MPReg reg,
                                MPReg base, int64_t off, MPReg addr_scratch, uint32_t loc) {
    MPReg breg = base;
    if (off != 0) {
        emit_add_off(out, 8u, addr_scratch, base, off, addr_scratch, loc);
        breg = addr_scratch;
    }
    MInst m = minst_make_3(is_load ? MI_VEC_LD : MI_VEC_ST, 16u, loc,
        is_load ? mop_preg_def(reg) : mop_preg_use(reg), mop_preg_use(breg), mop_imm(0));
    m.arr = MARR_16B;
    PIR_VEC_PUSH(out, m);
}

static void emit_mem_at_off(MInstVec *out, bool is_64, bool is_load, MPReg reg,
                            MPReg base, int64_t off, uint8_t width, bool is_signed,
                            MPReg addr_scratch, uint32_t loc) {
    bool is_fp = ppc_is_fp_preg(reg);
    if (is_64 && is_fp && width == 16u) {
        emit_vec_mem_at_off(out, is_load, reg, base, off, addr_scratch, loc);
        return;
    }
    MOpcode op = is_load ? (is_fp ? MI_PPC_FLD : MI_PPC_LD)
                         : (is_fp ? MI_PPC_FST : MI_PPC_ST);
    bool imm_ok = (!is_64 || is_fp) ? fits_simm16(off) : fits_ds_imm(off, width, is_signed);
    if (imm_ok) {
        MInst m = minst_make_3(op, width, loc,
            is_load ? mop_preg_def(reg) : mop_preg_use(reg), mop_preg_use(base), mop_imm(off));
        m.is_signed = is_signed;
        PIR_VEC_PUSH(out, m);
        return;
    }
    emit_add_off(out, is_64 ? 8u : 4u, addr_scratch, base, off, addr_scratch, loc);
    MInst m = minst_make_3(op, width, loc,
        is_load ? mop_preg_def(reg) : mop_preg_use(reg), mop_preg_use(addr_scratch), mop_imm(0));
    m.is_signed = is_signed;
    PIR_VEC_PUSH(out, m);
}

static bool ppc_post_ra_is_pure(const MInst *ins) {
    /* Exclude MI_PPC_ANDI (andi. sets CR0), loads/stores, branches, calls, and SP/LR/CR ops. */
    switch ((unsigned)ins->op) {
        case MI_PPC_LI:
        case MI_PPC_MR:
        case MI_PPC_SYM_ADDR:
        case MI_PPC_TLS_ADDR:
        case MI_PPC_ADD:
        case MI_PPC_ADDI:
        case MI_PPC_SUB:
        case MI_PPC_NEG:
        case MI_PPC_MULLW:
        case MI_PPC_MULLI:
        case MI_PPC_MULHW:
        case MI_PPC_MULHWU:
        case MI_PPC_DIVW:
        case MI_PPC_DIVWU:
        case MI_PPC_AND:
        case MI_PPC_OR:
        case MI_PPC_ORI:
        case MI_PPC_XOR:
        case MI_PPC_XORI:
        case MI_PPC_NOR:
        case MI_PPC_SLW:
        case MI_PPC_SLWI:
        case MI_PPC_SRW:
        case MI_PPC_SRWI:
        case MI_PPC_SRAW:
        case MI_PPC_SRAWI:
        case MI_PPC_EXTSB:
        case MI_PPC_EXTSH:
        case MI_T2_BITOP:
        case MI_PPC_ISEL:
        case MI_PPC_SETCC:
        case MI_PPC_LOAD_IMM_FP:
        case MI_PPC_FMR:
        case MI_PPC_FADD:
        case MI_PPC_FSUB:
        case MI_PPC_FMUL:
        case MI_PPC_FDIV:
        case MI_T2_FMADD:
        case MI_PPC_FNEG:
        case MI_PPC_FABS:
        case MI_PPC_FSQRT:
        case MI_PPC_FRSP:
        case MI_PPC_FCTIWZ:
            return true;
        default:
            return false;
    }
}

static bool ppc32_post_ra_is_pure(const MInst *ins) {
    if (ins->op == MI_PPC_SETCC || ins->op == MI_PPC_LOAD_IMM_FP ||
        ins->op == MI_PPC_ISEL  || ins->op == MI_PPC_FABS || ins->op == MI_PPC_FSQRT) {
        return false;
    }
    return ppc_post_ra_is_pure(ins);
}

static uint64_t ppc_layout_frame_slots(MFunc *mf, bool is_64, bool save_fp,
                                       uint32_t n_cs_gp, int64_t *cs_gp_off,
                                       uint32_t n_cs_fp, int64_t *cs_fp_off,
                                       uint32_t n_cs_vr, int64_t *cs_vr_off,
                                       int64_t *out_fp_save_off) {
    uint64_t ptr_sz = is_64 ? 8u : 4u;
    uint64_t cur_neg = 0u;
    *out_fp_save_off = 0;

    if (!is_64 && mf->is_variadic) {
        /* SysV PPC32: 96-byte 8B-aligned reg_save_area: r3..r10 (32B) + f1..f8 (64B). */
        cur_neg = pir_frame_align_up_u64(cur_neg, 8u) + 96u;
        mf->ppc_reg_save_off = -(int64_t)cur_neg;
    }
    if (save_fp) {
        cur_neg += ptr_sz;
        *out_fp_save_off = -(int64_t)cur_neg;
    }
    for (uint32_t i = 0u; i < n_cs_gp; ++i) {
        cur_neg += ptr_sz;
        cs_gp_off[i] = -(int64_t)cur_neg;
    }
    if (n_cs_fp > 0u) {
        cur_neg = pir_frame_align_up_u64(cur_neg, 8u);
        for (uint32_t i = 0u; i < n_cs_fp; ++i) {
            cur_neg += 8u;
            cs_fp_off[i] = -(int64_t)cur_neg;
        }
    }
    if (n_cs_vr > 0u) {
        cur_neg = pir_frame_align_up_u64(cur_neg, 16u);
        for (uint32_t i = 0u; i < n_cs_vr; ++i) {
            cur_neg += 16u;
            cs_vr_off[i] = -(int64_t)cur_neg;
        }
    }
    if (is_64) {
        /* Small slots (<= 64B) first for simm16 reachability, 4B min align for DS-form ld/std. */
        for (uint32_t pass = 0u; pass < 2u; ++pass) {
            for (uint32_t s = 0u; s < mf->slots.len; ++s) {
                uint64_t sz = mf->slots.data[s].size;
                if ((pass == 0u) != (sz <= 64u)) continue;
                uint64_t al = mf->slots.data[s].align > 0u ? mf->slots.data[s].align : 1u;
                if (al > 16u) al = 16u;
                if (al < 4u && sz >= 4u) al = 4u;
                cur_neg = pir_frame_align_up_u64(cur_neg + sz, al);
                mf->slots.data[s].fp_offset = -(int64_t)cur_neg;
            }
        }
    } else {
        pir_frame_layout_slots_neg(mf, &cur_neg, 0, 1u, 16u, 64u);
    }
    return cur_neg;
}

/* =========================================================================
 * PPC32 Post-RA MIR Block Optimizer (Runs ONCE before ASM / ELF Emission)
 * ========================================================================= */

static bool ppc32_dce_is_pure(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_PPC_LI:      case MI_PPC_MR:      case MI_PPC_SYM_ADDR: case MI_PPC_TLS_ADDR:
        case MI_PPC_ADD:     case MI_PPC_SUB:     case MI_PPC_NEG:
        case MI_PPC_MULLI:   case MI_PPC_MULLW:   case MI_PPC_MULHW:    case MI_PPC_MULHWU:
        case MI_PPC_AND:     case MI_PPC_OR:      case MI_PPC_XOR:      case MI_PPC_NOR:
        case MI_PPC_SLW:     case MI_PPC_SRW:     case MI_PPC_SRAW:
        case MI_PPC_ADDI:    case MI_PPC_ORI:     case MI_PPC_XORI:
        case MI_PPC_SLWI:    case MI_PPC_SRWI:    case MI_PPC_SRAWI:
        case MI_PPC_EXTSB:   case MI_PPC_EXTSH:   case MI_T2_BITOP:
        case MI_PPC_FMR:     case MI_PPC_FNEG:    case MI_PPC_FADD:     case MI_PPC_FSUB:
        case MI_PPC_FMUL:    case MI_T2_FMADD:    case MI_PPC_FRSP:
            return true;
        default:
            return false;
    }
}

static void ppc32_compute_live_in(const MFunc *mf, PpcLiveMask *live_in, PpcLiveMask *live_out) {
    uint32_t nb = mf->blocks.len;
    memset(live_in,  0, (size_t)nb * sizeof(PpcLiveMask));
    memset(live_out, 0, (size_t)nb * sizeof(PpcLiveMask));

    PpcLiveMask *blk_use = (PpcLiveMask *)calloc((size_t)nb + 1u, sizeof(PpcLiveMask));
    PpcLiveMask *blk_def = (PpcLiveMask *)calloc((size_t)nb + 1u, sizeof(PpcLiveMask));
    if (!blk_use || !blk_def) abort();

    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t ugp = 0u, ufp = 0u, dgp = 0u, dfp = 0u;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            PpcLiveMask iu, id;
            ppc32_inst_use_def(&blk->insts.data[j], mf, &iu, &id);
            ugp |= (iu.gp & ~dgp);
            ufp |= (iu.fp & ~dfp);
            dgp |= id.gp;
            dfp |= id.fp;
        }
        blk_use[b].gp = ugp;
        blk_use[b].fp = ufp;
        blk_def[b].gp = dgp;
        blk_def[b].fp = dfp;
        live_in[b] = blk_use[b];
    }

    bool changed = true;
    while (changed) {
        changed = false;
        for (uint32_t bi = nb; bi > 0u; --bi) {
            uint32_t b = bi - 1u;
            const MBlock *blk = &mf->blocks.data[b];
            uint32_t ogp = 0u, ofp = 0u;
            for (uint32_t s = 0u; s < blk->succs.len; ++s) {
                uint32_t sb = blk->succs.data[s];
                if (sb < nb) { ogp |= live_in[sb].gp; ofp |= live_in[sb].fp; }
            }
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_PPC_B && ins->ops[0].u.block_id < nb) {
                    uint32_t sb = ins->ops[0].u.block_id;
                    ogp |= live_in[sb].gp; ofp |= live_in[sb].fp;
                } else if (ins->op == MI_PPC_BC && ins->ops[1].u.block_id < nb) {
                    uint32_t sb = ins->ops[1].u.block_id;
                    ogp |= live_in[sb].gp; ofp |= live_in[sb].fp;
                } else if (ins->op == MI_PPC_SWITCH_TBL) {
                    uint32_t db = ins->ops[2].u.block_id;
                    if (db < nb) { ogp |= live_in[db].gp; ofp |= live_in[db].fp; }
                    uint32_t jid = ins->ops[1].u.jtable_id;
                    if (jid < mf->jtables.len) {
                        const MJTable *jt = &mf->jtables.data[jid];
                        for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                            uint32_t tb = jt->targets[e];
                            if (tb < nb) { ogp |= live_in[tb].gp; ofp |= live_in[tb].fp; }
                        }
                    }
                }
            }
            uint32_t igp = blk_use[b].gp | (ogp & ~blk_def[b].gp);
            uint32_t ifp = blk_use[b].fp | (ofp & ~blk_def[b].fp);
            if (ogp != live_out[b].gp || ofp != live_out[b].fp ||
                igp != live_in[b].gp  || ifp != live_in[b].fp) {
                live_out[b].gp = ogp; live_out[b].fp = ofp;
                live_in[b].gp  = igp; live_in[b].fp  = ifp;
                changed = true;
            }
        }
    }

    free(blk_use);
    free(blk_def);
}

static bool ppc32_cr0_live_after(const MInst *insts, uint32_t len, uint32_t idx) {
    for (uint32_t k = idx + 1u; k < len; ++k) {
        if (ppc32_inst_reads_cr0(&insts[k])) return true;
        if (ppc32_inst_writes_cr0(&insts[k])) return false;
        if (insts[k].op == MI_PPC_B || insts[k].op == MI_PPC_RET || insts[k].op == MI_PPC_TRAP) {
            return false;
        }
    }
    return true;
}

static bool ppc32_is_barrier_op(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_PPC_B: case MI_PPC_BC: case MI_PPC_RET: case MI_PPC_TRAP:
        case MI_PPC_CALL: case MI_PPC_CALL_IND: case MI_PPC_SWITCH_TBL:
        case MI_PPC_SYNC: case MI_PPC_ATOMIC_RMW: case MI_PPC_ATOMIC_CAS:
        case MI_PPC_MFLR: case MI_PPC_MTLR: case MI_PPC_MOV_SP: case MI_PPC_STWU:
            return true;
        default:
            return false;
    }
}

static bool ppc32_is_schedulable_filler(const MInst *ins) {
    if (ppc32_is_barrier_op(ins)) return false;
    if (ins->op == MI_PPC_LD || ins->op == MI_PPC_ST ||
        ins->op == MI_PPC_FLD || ins->op == MI_PPC_FST) {
        return false;
    }
    if (ppc32_inst_reads_cr0(ins) || ppc32_inst_writes_cr0(ins)) return false;
    if (ins->op == MI_PPC_LOAD_IMM_FP || ins->op == MI_PPC_SYM_ADDR ||
        ins->op == MI_PPC_TLS_ADDR || ins->op == MI_PPC_DIVW || ins->op == MI_PPC_DIVWU) {
        return false;
    }
    return true;
}

static void ppc32_schedule_load_use(const MFunc *mf, MInst *arr, uint32_t len) {
    if (len < 3u) return;
    for (uint32_t i = 0u; i + 2u < len; ++i) {
        if (arr[i].op != MI_PPC_LD && arr[i].op != MI_PPC_FLD) continue;
        PpcLiveMask ld_u, ld_d, nxt_u, nxt_d;
        ppc32_inst_use_def(&arr[i], mf, &ld_u, &ld_d);
        ppc32_inst_use_def(&arr[i + 1u], mf, &nxt_u, &nxt_d);
        if (((ld_d.gp & nxt_u.gp) | (ld_d.fp & nxt_u.fp)) == 0u) continue;
        if (arr[i].op == MI_PPC_LD && arr[i].width == 2u && !arr[i].is_signed &&
            arr[i + 1u].op == MI_PPC_EXTSH &&
            ppc32_gp_num(arr[i + 1u].ops[1].u.preg) == ppc32_gp_num(arr[i].ops[0].u.preg)) {
            continue;
        }

        uint32_t max_k = i + 5u;
        if (max_k >= len) max_k = len - 1u;
        PpcLiveMask inter_u = nxt_u, inter_d = nxt_d;

        for (uint32_t k = i + 2u; k <= max_k; ++k) {
            if (ppc32_is_barrier_op(&arr[k])) break;
            PpcLiveMask ku, kd;
            ppc32_inst_use_def(&arr[k], mf, &ku, &kd);

            bool can_hoist = ppc32_is_schedulable_filler(&arr[k]);
            if (((ld_d.gp & ku.gp) | (ld_d.fp & ku.fp)) != 0u) can_hoist = false;
            if (((inter_d.gp & ku.gp) | (inter_d.fp & ku.fp)) != 0u) can_hoist = false;
            if (((inter_u.gp & kd.gp) | (inter_u.fp & kd.fp)) != 0u) can_hoist = false;
            if (((inter_d.gp & kd.gp) | (inter_d.fp & kd.fp)) != 0u) can_hoist = false;
            if (can_hoist && arr[k].op == MI_PPC_ADD && k + 1u < len &&
                (arr[k + 1u].op == MI_PPC_LD || arr[k + 1u].op == MI_PPC_ST ||
                 arr[k + 1u].op == MI_PPC_FLD || arr[k + 1u].op == MI_PPC_FST) &&
                arr[k + 1u].ops[2].kind == MOP_IMM && arr[k + 1u].ops[2].u.imm == 0 &&
                ppc32_gp_num(arr[k + 1u].ops[1].u.preg) == ppc32_gp_num(arr[k].ops[0].u.preg)) {
                can_hoist = false;
            }
            if (can_hoist && arr[k].op == MI_PPC_SLWI && k > i + 1u &&
                arr[k - 1u].op == MI_PPC_ANDI) {
                can_hoist = false;
            }

            if (can_hoist) {
                MInst tmp = arr[k];
                for (uint32_t m = k; m > i + 1u; --m) arr[m] = arr[m - 1u];
                arr[i + 1u] = tmp;
                break;
            }
            inter_u.gp |= ku.gp; inter_u.fp |= ku.fp;
            inter_d.gp |= kd.gp; inter_d.fp |= kd.fp;
        }
    }
}

static bool ppc32_is_copy_trampoline(const MBlock *blk) {
    if (blk->insts.len < 2u || blk->insts.len > 6u) return false;
    if (blk->insts.data[blk->insts.len - 1u].op != MI_PPC_B) return false;
    for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
        MOpcode op = blk->insts.data[j].op;
        if (op != MI_PPC_MR && op != MI_PPC_FMR && op != MI_PPC_LI && op != MI_NOP) return false;
    }
    return true;
}

static bool ppc32_mask_is_low_ones(int64_t imm, uint32_t *out_w) {
    if (imm <= 0 || imm > 65535) return false;
    uint32_t m = (uint32_t)imm;
    if ((m & (m + 1u)) != 0u) return false;
    uint32_t w = 0u;
    while (m != 0u) { m >>= 1u; ++w; }
    *out_w = w;
    return w >= 1u && w <= 16u;
}

static void ppc32_opt_blocks(MFunc *mf) {
    uint32_t nb = mf->blocks.len;
    if (nb == 0u) return;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_PPC_B, &blk_redir, &blk_skip);

    uint32_t *pred_cnt      = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    bool     *is_jt_tgt     = (bool *)calloc((size_t)nb + 1u, sizeof(bool));
    bool     *tramp_inlined = (bool *)calloc((size_t)nb + 1u, sizeof(bool));
    if (!pred_cnt || !is_jt_tgt || !tramp_inlined) abort();

    for (uint32_t jid = 0u; jid < mf->jtables.len; ++jid) {
        const MJTable *jt = &mf->jtables.data[jid];
        for (uint32_t e = 0u; e < jt->num_entries; ++e) {
            uint32_t tb = blk_redir[jt->targets[e]];
            if (tb < nb) { is_jt_tgt[tb] = true; pred_cnt[tb] += 2u; }
        }
    }
    pred_cnt[0u] += 1u;
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        bool falls_through = true;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_PPC_B) {
                uint32_t tb = blk_redir[ins->ops[0].u.block_id];
                if (tb < nb) pred_cnt[tb]++;
                falls_through = false;
            } else if (ins->op == MI_PPC_BC) {
                uint32_t tb = blk_redir[ins->ops[1].u.block_id];
                if (tb < nb) pred_cnt[tb]++;
            } else if (ins->op == MI_PPC_SWITCH_TBL) {
                uint32_t db = blk_redir[ins->ops[2].u.block_id];
                if (db < nb) pred_cnt[db]++;
                falls_through = false;
            } else if (ins->op == MI_PPC_RET || ins->op == MI_PPC_TRAP) {
                falls_through = false;
            }
        }
        if (falls_through) {
            uint32_t nb2 = b + 1u;
            while (nb2 < nb && blk_skip[nb2]) ++nb2;
            if (nb2 < nb) pred_cnt[nb2]++;
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const MInst *last = &blk->insts.data[blk->insts.len - 1u];
        if (last->op == MI_PPC_B) {
            uint32_t tb = blk_redir[last->ops[0].u.block_id];
            if (tb < nb && tb != b && !blk_skip[tb] && !is_jt_tgt[tb] &&
                pred_cnt[tb] == 1u && ppc32_is_copy_trampoline(&mf->blocks.data[tb])) {
                tramp_inlined[tb] = true;
                blk_skip[tb] = true;
            }
        }
    }

    PpcLiveMask *live_in  = (PpcLiveMask *)calloc((size_t)nb + 1u, sizeof(PpcLiveMask));
    PpcLiveMask *live_out = (PpcLiveMask *)calloc((size_t)nb + 1u, sizeof(PpcLiveMask));
    MInstVec    *new_vecs = (MInstVec *)calloc((size_t)nb, sizeof(MInstVec));
    if (!live_in || !live_out || !new_vecs) abort();
    ppc32_compute_live_in(mf, live_in, live_out);

    MInst       *buf = NULL;
    PpcLiveMask *la  = NULL;
    uint32_t     cap = 0u;

    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];

        uint32_t next_blk = nb;
        for (uint32_t k = b + 1u; k < nb; ++k) {
            if (!blk_skip[k]) { next_blk = k; break; }
        }

        uint32_t blen = blk->insts.len;
        uint32_t chain_extra = 0u;
        uint32_t last_inlined = b;
        if (blen > 0u && blk->insts.data[blen - 1u].op == MI_PPC_B) {
            uint32_t cur_tb = blk_redir[blk->insts.data[blen - 1u].ops[0].u.block_id];
            uint32_t hops = 0u;
            while (cur_tb < nb && tramp_inlined[cur_tb] && hops < nb) {
                const MBlock *tblk = &mf->blocks.data[cur_tb];
                chain_extra += tblk->insts.len;
                last_inlined = cur_tb;
                ++hops;
                if (tblk->insts.len == 0u ||
                    tblk->insts.data[tblk->insts.len - 1u].op != MI_PPC_B) break;
                cur_tb = blk_redir[tblk->insts.data[tblk->insts.len - 1u].ops[0].u.block_id];
            }
        }
        uint32_t need = blen + chain_extra + 4u;
        if (need > cap) {
            cap = need * 2u;
            buf = (MInst *)realloc(buf, (size_t)cap * sizeof(MInst));
            la  = (PpcLiveMask *)realloc(la, (size_t)cap * sizeof(PpcLiveMask));
            if (!buf || !la) abort();
        }
        uint32_t len = 0u;
        for (uint32_t j = 0u; j < blen; ++j) {
            if (last_inlined != b && j + 1u == blen) break;
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_PPC_MR  && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
            if (ins->op == MI_PPC_FMR && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
            buf[len++] = *ins;
        }
        if (last_inlined != b) {
            uint32_t cur_tb = blk_redir[blk->insts.data[blen - 1u].ops[0].u.block_id];
            uint32_t hops = 0u;
            while (cur_tb < nb && tramp_inlined[cur_tb] && hops < nb) {
                const MBlock *tblk = &mf->blocks.data[cur_tb];
                uint32_t next_tb = nb;
                if (tblk->insts.len > 0u &&
                    tblk->insts.data[tblk->insts.len - 1u].op == MI_PPC_B) {
                    next_tb = blk_redir[tblk->insts.data[tblk->insts.len - 1u].ops[0].u.block_id];
                }
                bool more = (next_tb < nb && tramp_inlined[next_tb] && hops + 1u < nb);
                for (uint32_t j = 0u; j < tblk->insts.len; ++j) {
                    if (more && j + 1u == tblk->insts.len) break;
                    const MInst *ins = &tblk->insts.data[j];
                    if (ins->op == MI_NOP) continue;
                    if (ins->op == MI_PPC_MR  && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
                    if (ins->op == MI_PPC_FMR && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
                    buf[len++] = *ins;
                }
                ++hops;
                cur_tb = next_tb;
            }
        }

        /* 2-pass backward liveness DCE for pure instructions. */
        PpcLiveMask cur_live = live_out[last_inlined];
        if (len > 0u) {
            for (int pass = 0; pass < 2; ++pass) {
                PpcLiveMask lv = cur_live;
                uint32_t dead_cnt = 0u;
                for (uint32_t ji = len; ji > 0u; --ji) {
                    uint32_t j = ji - 1u;
                    if (buf[j].op == MI_PPC_BC) {
                        uint32_t tb = buf[j].ops[1].u.block_id;
                        if (tb < nb) { lv.gp |= live_in[tb].gp; lv.fp |= live_in[tb].fp; }
                    }
                    la[j] = lv;
                    PpcLiveMask iu, id;
                    ppc32_inst_use_def(&buf[j], mf, &iu, &id);
                    if (ppc32_dce_is_pure(&buf[j]) &&
                        ((id.gp & (1u << 1u)) == 0u) &&
                        ((id.gp & lv.gp) == 0u) && ((id.fp & lv.fp) == 0u)) {
                        buf[j].op = MI_NOP;
                        ++dead_cnt;
                        continue;
                    }
                    lv.gp = (lv.gp & ~id.gp) | iu.gp;
                    lv.fp = (lv.fp & ~id.fp) | iu.fp;
                }
                if (dead_cnt == 0u) break;
                uint32_t nlen = 0u;
                for (uint32_t j = 0u; j < len; ++j) {
                    if (buf[j].op != MI_NOP) buf[nlen++] = buf[j];
                }
                len = nlen;
            }
        }

        /* Local load-use hazard scheduling (e200z4 1-cycle load-use penalty). */
        ppc32_schedule_load_use(mf, buf, len);

        /* Recompute exact live_after after scheduling. */
        {
            PpcLiveMask lv = cur_live;
            for (uint32_t ji = len; ji > 0u; --ji) {
                uint32_t j = ji - 1u;
                if (buf[j].op == MI_PPC_BC) {
                    uint32_t tb = buf[j].ops[1].u.block_id;
                    if (tb < nb) { lv.gp |= live_in[tb].gp; lv.fp |= live_in[tb].fp; }
                }
                la[j] = lv;
                PpcLiveMask iu, id;
                ppc32_inst_use_def(&buf[j], mf, &iu, &id);
                lv.gp = (lv.gp & ~id.gp) | iu.gp;
                lv.fp = (lv.fp & ~id.fp) | iu.fp;
            }
        }

        MInstVec out = {0};
        for (uint32_t j = 0u; j < len; ++j) {
            MInst ins = buf[j];

            /* 1) Branch inversion at block tail (keeps trailing MI_PPC_B for CFG/blk_redir). */
            if (j + 2u == len && ins.op == MI_PPC_BC && ins.aux_id == 0u &&
                buf[j + 1u].op == MI_PPC_B) {
                uint32_t t1 = blk_redir[ins.ops[1].u.block_id];
                uint32_t t2 = blk_redir[buf[j + 1u].ops[0].u.block_id];
                MCond    cc = ins.ops[0].u.cond;
                if (t1 == t2) {
                    MInst b1 = buf[j + 1u];
                    b1.ops[0].u.block_id = t1;
                    PIR_VEC_PUSH(&out, b1);
                } else if (t1 == next_blk || (t2 != next_blk && t2 <= b && (t1 > b || t2 == b))) {
                    MInst bc = ins;
                    MInst br = buf[j + 1u];
                    bc.ops[0].u.cond     = pir_asm_invert_cond(cc);
                    bc.ops[1].u.block_id = t2;
                    br.ops[0].u.block_id = t1;
                    PIR_VEC_PUSH(&out, bc);
                    PIR_VEC_PUSH(&out, br);
                } else {
                    MInst bc = ins;
                    MInst br = buf[j + 1u];
                    bc.ops[1].u.block_id = t1;
                    br.ops[0].u.block_id = t2;
                    PIR_VEC_PUSH(&out, bc);
                    PIR_VEC_PUSH(&out, br);
                }
                j += 1u;
                continue;
            }

            /* 2a) 5-insn rle_decode post-increment peephole. */
            if (j + 4u < len &&
                ins.op == MI_PPC_ANDI && ins.ops[2].u.imm == 65535 &&
                buf[j + 1u].op == MI_PPC_ADDI && buf[j + 1u].ops[2].u.imm == 1 &&
                buf[j + 2u].op == MI_PPC_MR &&
                buf[j + 3u].op == MI_PPC_ADDI && buf[j + 3u].ops[2].u.imm == -1 &&
                buf[j + 4u].op == MI_PPC_ANDI && buf[j + 4u].ops[2].u.imm == 65535) {
                uint32_t t = ppc32_gp_num(ins.ops[0].u.preg);
                uint32_t s = ppc32_gp_num(ins.ops[1].u.preg);
                if (t != s && t != 0u &&
                    ppc32_gp_num(buf[j + 1u].ops[0].u.preg) == t &&
                    ppc32_gp_num(buf[j + 1u].ops[1].u.preg) == t &&
                    ppc32_gp_num(buf[j + 2u].ops[0].u.preg) == s &&
                    ppc32_gp_num(buf[j + 2u].ops[1].u.preg) == t &&
                    ppc32_gp_num(buf[j + 3u].ops[0].u.preg) == t &&
                    ppc32_gp_num(buf[j + 3u].ops[1].u.preg) == t &&
                    ppc32_gp_num(buf[j + 4u].ops[0].u.preg) == t &&
                    ppc32_gp_num(buf[j + 4u].ops[1].u.preg) == t) {
                    PIR_VEC_PUSH(&out, ins);
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ADDI, 4u, ins.loc_idx,
                        mop_preg_def(ins.ops[1].u.preg), mop_preg_use(ins.ops[0].u.preg), mop_imm(1)));
                    j += 4u;
                    continue;
                }
            }

            /* 2b) 4-insn post-increment peephole (when leading andi. was elided). */
            if (j + 3u < len &&
                ins.op == MI_PPC_ADDI && ins.ops[2].u.imm == 1 &&
                buf[j + 1u].op == MI_PPC_MR &&
                buf[j + 2u].op == MI_PPC_ADDI && buf[j + 2u].ops[2].u.imm == -1 &&
                buf[j + 3u].op == MI_PPC_ANDI && buf[j + 3u].ops[2].u.imm == 65535) {
                uint32_t t = ppc32_gp_num(ins.ops[0].u.preg);
                uint32_t s = ppc32_gp_num(ins.ops[1].u.preg);
                if (t != s && s != 0u && t != 0u &&
                    ppc32_gp_num(buf[j + 1u].ops[0].u.preg) == s &&
                    ppc32_gp_num(buf[j + 1u].ops[1].u.preg) == t &&
                    ppc32_gp_num(buf[j + 2u].ops[0].u.preg) == t &&
                    ppc32_gp_num(buf[j + 2u].ops[1].u.preg) == t &&
                    ppc32_gp_num(buf[j + 3u].ops[0].u.preg) == t &&
                    ppc32_gp_num(buf[j + 3u].ops[1].u.preg) == t) {
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ANDI, 4u, ins.loc_idx,
                        mop_preg_def(ins.ops[0].u.preg), mop_preg_use(ins.ops[1].u.preg), mop_imm(65535)));
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ADDI, 4u, ins.loc_idx,
                        mop_preg_def(ins.ops[1].u.preg), mop_preg_use(ins.ops[1].u.preg), mop_imm(1)));
                    j += 3u;
                    continue;
                }
            }

            /* 3) `li r, 32768..65535; extsh d, r` (r dead or d==r) -> `li d, (int16_t)v`. */
            if (j + 1u < len && ins.op == MI_PPC_LI &&
                ins.ops[1].u.imm >= 32768 && ins.ops[1].u.imm <= 65535 &&
                buf[j + 1u].op == MI_PPC_EXTSH) {
                uint32_t r = ppc32_gp_num(ins.ops[0].u.preg);
                uint32_t d = ppc32_gp_num(buf[j + 1u].ops[0].u.preg);
                uint32_t s = ppc32_gp_num(buf[j + 1u].ops[1].u.preg);
                if (s == r && (d == r || (la[j + 1u].gp & (1u << r)) == 0u)) {
                    int16_t sv = (int16_t)(uint16_t)ins.ops[1].u.imm;
                    PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_LI, 4u, ins.loc_idx,
                        mop_preg_def(buf[j + 1u].ops[0].u.preg), mop_imm((int64_t)sv)));
                    j += 1u;
                    continue;
                }
            }

            /* 4) `andi. r, s, (1<<w)-1; slwi d, r, sh` -> `rlwinm d, s, sh, 32-w-sh, 31-sh`. */
            if (j + 1u < len && ins.op == MI_PPC_ANDI &&
                buf[j + 1u].op == MI_PPC_SLWI && buf[j + 1u].aux_id == 0u) {
                uint32_t w  = 0u;
                uint32_t r  = ppc32_gp_num(ins.ops[0].u.preg);
                uint32_t d  = ppc32_gp_num(buf[j + 1u].ops[0].u.preg);
                uint32_t s2 = ppc32_gp_num(buf[j + 1u].ops[1].u.preg);
                int64_t  sh = buf[j + 1u].ops[2].u.imm;
                if (s2 == r && ppc32_mask_is_low_ones(ins.ops[2].u.imm, &w) &&
                    sh >= 1 && sh <= 31 && (uint32_t)sh + w <= 32u &&
                    (d == r || (la[j + 1u].gp & (1u << r)) == 0u) &&
                    !ppc32_cr0_live_after(buf, len, j + 1u)) {
                    MInst rlw = minst_make_3(MI_PPC_SLWI, 4u, ins.loc_idx,
                        mop_preg_def(buf[j + 1u].ops[0].u.preg),
                        mop_preg_use(ins.ops[1].u.preg), mop_imm(sh));
                    rlw.aux_id    = 1u;
                    rlw.aux_width = (uint8_t)(32u - w - (uint32_t)sh);
                    rlw.aux_lane2 = (uint8_t)(31u - (uint32_t)sh);
                    PIR_VEC_PUSH(&out, rlw);
                    j += 1u;
                    continue;
                }
            }

            /* 5) Indexed load/store fusion (+ optional `lhz; extsh -> lhax`). */
            if (j + 1u < len && ins.op == MI_PPC_ADD) {
                uint32_t t    = ppc32_gp_num(ins.ops[0].u.preg);
                uint32_t a    = ppc32_gp_num(ins.ops[1].u.preg);
                uint32_t breg = ppc32_gp_num(ins.ops[2].u.preg);
                const MInst *mem = &buf[j + 1u];
                if (t != 1u && (a != 0u || breg != 0u) &&
                    (mem->op == MI_PPC_LD || mem->op == MI_PPC_ST ||
                     mem->op == MI_PPC_FLD || mem->op == MI_PPC_FST) &&
                    mem->aux_id == 0u && mem->ops[2].kind == MOP_IMM && mem->ops[2].u.imm == 0 &&
                    ppc32_gp_num(mem->ops[1].u.preg) == t) {
                    bool t_dead = (la[j + 1u].gp & (1u << t)) == 0u;
                    bool can_fuse = (mem->op == MI_PPC_LD)
                        ? (t_dead || ppc32_gp_num(mem->ops[0].u.preg) == t)
                        : (mem->op == MI_PPC_ST)
                        ? (t_dead && ppc32_gp_num(mem->ops[0].u.preg) != t)
                        : t_dead;
                    if (can_fuse) {
                        MInst idx_m = *mem;
                        MPReg ra_p = (a == 0u) ? ins.ops[2].u.preg : ins.ops[1].u.preg;
                        MPReg rb_p = (a == 0u) ? ins.ops[1].u.preg : ins.ops[2].u.preg;
                        idx_m.ops[1] = mop_preg_use(ra_p);
                        idx_m.ops[2] = mop_preg_use(rb_p);
                        if (j + 2u < len && mem->op == MI_PPC_LD &&
                            mem->width == 2u && !mem->is_signed &&
                            buf[j + 2u].op == MI_PPC_EXTSH &&
                            ppc32_gp_num(buf[j + 2u].ops[1].u.preg) == ppc32_gp_num(mem->ops[0].u.preg)) {
                            uint32_t lr = ppc32_gp_num(mem->ops[0].u.preg);
                            uint32_t ed = ppc32_gp_num(buf[j + 2u].ops[0].u.preg);
                            if (ed == lr || (la[j + 2u].gp & (1u << lr)) == 0u) {
                                idx_m.ops[0]    = buf[j + 2u].ops[0];
                                idx_m.is_signed = true;
                                PIR_VEC_PUSH(&out, idx_m);
                                j += 2u;
                                continue;
                            }
                        }
                        PIR_VEC_PUSH(&out, idx_m);
                        j += 1u;
                        continue;
                    }
                }
            }

            /* 6) `lhz r, d(b); extsh dst, r` -> `lha dst, d(b)`. */
            if (j + 1u < len && ins.op == MI_PPC_LD && ins.width == 2u && !ins.is_signed &&
                buf[j + 1u].op == MI_PPC_EXTSH) {
                uint32_t r      = ppc32_gp_num(ins.ops[0].u.preg);
                uint32_t d      = ppc32_gp_num(buf[j + 1u].ops[0].u.preg);
                uint32_t s      = ppc32_gp_num(buf[j + 1u].ops[1].u.preg);
                uint32_t base_r = ppc32_gp_num(ins.ops[1].u.preg);
                if (s == r && (d == r || (la[j + 1u].gp & (1u << r)) == 0u) &&
                    !(ins.aux_id == 2u && d == base_r)) {
                    MInst lha_m = ins;
                    lha_m.ops[0]    = buf[j + 1u].ops[0];
                    lha_m.is_signed = true;
                    PIR_VEC_PUSH(&out, lha_m);
                    j += 1u;
                    continue;
                }
            }

            /* Redirect branch targets through blk_redir. */
            if (ins.op == MI_PPC_B) {
                ins.ops[0].u.block_id = blk_redir[ins.ops[0].u.block_id];
            } else if (ins.op == MI_PPC_BC) {
                ins.ops[1].u.block_id = blk_redir[ins.ops[1].u.block_id];
            } else if (ins.op == MI_PPC_SWITCH_TBL) {
                ins.ops[2].u.block_id = blk_redir[ins.ops[2].u.block_id];
            }
            PIR_VEC_PUSH(&out, ins);
        }

        new_vecs[b] = out;
    }

    /* Commit rewritten block vectors and collapse inlined trampolines to pure `b final_tgt`. */
    for (uint32_t b = 0u; b < nb; ++b) {
        if (!blk_skip[b]) {
            PIR_VEC_FREE(&mf->blocks.data[b].insts);
            mf->blocks.data[b].insts = new_vecs[b];
        } else if (tramp_inlined[b]) {
            uint32_t cur_tb = b;
            uint32_t hops = 0u;
            while (cur_tb < nb && tramp_inlined[cur_tb] && hops < nb) {
                const MBlock *tblk = &mf->blocks.data[cur_tb];
                if (tblk->insts.len == 0u ||
                    tblk->insts.data[tblk->insts.len - 1u].op != MI_PPC_B) break;
                cur_tb = blk_redir[tblk->insts.data[tblk->insts.len - 1u].ops[0].u.block_id];
                ++hops;
            }
            MInstVec stub = {0};
            if (cur_tb < nb && cur_tb != b) {
                PIR_VEC_PUSH(&stub, minst_make_1(MI_PPC_B, 4u, 0u, mop_block(cur_tb)));
            }
            PIR_VEC_FREE(&mf->blocks.data[b].insts);
            mf->blocks.data[b].insts = stub;
        }
    }

    free(buf);
    free(la);
    free(new_vecs);
    free(live_in);
    free(live_out);
    free(pred_cnt);
    free(is_jt_tgt);
    free(tramp_inlined);
    free(blk_redir);
    free(blk_skip);
}

/* =========================================================================
 * PPC64 Post-RA Tail-Duplication Callbacks & Indexed Mem Fusion
 * ========================================================================= */

static bool ppc64_td_forbid_disp(const MInst *ins) {
    return ins->op == MI_PPC_CALL || ins->op == MI_PPC_CALL_IND ||
           ins->op == MI_PPC_RET  || ins->op == MI_PPC_TRAP;
}

static bool ppc64_td_is_cond_br(const MInst *ins, uint32_t *tgt_op_idx) {
    if (ins->op == MI_PPC_BC && ins->op_count == 2u && ins->ops[1].kind == MOP_BLOCK) {
        if (tgt_op_idx) *tgt_op_idx = 1u;
        return true;
    }
    return false;
}

static void ppc64_td_invert_cond_br(MInst *ins) {
    ins->ops[0].u.cond = pir_asm_invert_cond(ins->ops[0].u.cond);
}

static void ppc64_post_ra_fuse_indexed(MFunc *mf) {
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_PPC_FMR && ins->op_count >= 2u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[0].u.preg == ins->ops[1].u.preg) {
                ins->op = MI_NOP;
                continue;
            }
            if (ins->op == MI_PPC_ADDI && ins->op_count >= 3u &&
                ins->ops[0].kind == MOP_PREG && ins->ops[1].kind == MOP_PREG &&
                ins->ops[2].kind == MOP_IMM && ins->ops[2].u.imm == 0 &&
                ins->ops[1].u.preg != PPC_R0) {
                if (ins->ops[0].u.preg == ins->ops[1].u.preg) {
                    ins->op = MI_NOP;
                } else {
                    ins->op = MI_PPC_MR;
                    ins->op_count = 2u;
                }
                continue;
            }
            if (ins->op != MI_PPC_ADD || ins->op_count < 3u ||
                ins->ops[0].kind != MOP_PREG || ins->ops[1].kind != MOP_PREG ||
                ins->ops[2].kind != MOP_PREG) {
                continue;
            }
            uint32_t nj = j + 1u;
            while (nj < blk->insts.len && blk->insts.data[nj].op == MI_NOP) nj++;
            if (nj >= blk->insts.len) continue;
            MInst *mem = &blk->insts.data[nj];
            if ((mem->op != MI_PPC_LD && mem->op != MI_PPC_ST &&
                 mem->op != MI_PPC_FLD && mem->op != MI_PPC_FST) ||
                mem->op_count < 3u || mem->ops[1].kind != MOP_PREG ||
                mem->ops[2].kind != MOP_IMM || mem->ops[2].u.imm != 0) {
                continue;
            }
            MPReg t = ins->ops[0].u.preg;
            MPReg a = ins->ops[1].u.preg;
            MPReg rb = ins->ops[2].u.preg;
            if (t == PPC_SP || (a == PPC_R0 && rb == PPC_R0) || mem->ops[1].u.preg != t) {
                continue;
            }
            if (mem->op == MI_PPC_ST && mem->ops[0].kind == MOP_PREG && mem->ops[0].u.preg == t) {
                continue;
            }
            bool ok_fuse = (mem->op == MI_PPC_LD && mem->ops[0].kind == MOP_PREG &&
                            mem->ops[0].u.preg == t);
            if (!ok_fuse) {
                for (uint32_t k = nj + 1u; k < blk->insts.len; ++k) {
                    const MInst *nx = &blk->insts.data[k];
                    if (nx->op == MI_NOP) continue;
                    if (nx->is_call || nx->op == MI_VA_START ||
                        nx->op == MI_PPC_B || nx->op == MI_PPC_BC ||
                        nx->op == MI_PPC_RET || nx->op == MI_PPC_TRAP ||
                        nx->op == MI_PPC_SWITCH_TBL || nx->op == MI_PPC_MOV_SP ||
                        nx->op == MI_PPC_STWU || nx->op == MI_PPC_ATOMIC_RMW ||
                        nx->op == MI_PPC_ATOMIC_CAS) {
                        break;
                    }
                    bool reads = false, defs = false;
                    for (uint8_t oi = 0u; oi < nx->op_count; ++oi) {
                        if (nx->ops[oi].kind != MOP_PREG || nx->ops[oi].u.preg != t) continue;
                        if (nx->ops[oi].is_use) reads = true;
                        if (nx->ops[oi].is_def) defs = true;
                    }
                    if (reads) break;
                    if (defs) { ok_fuse = true; break; }
                }
            }
            if (!ok_fuse) continue;
            MPReg ra = a;
            if (ra == PPC_R0) { ra = rb; rb = a; }
            mem->ops[1] = mop_preg_use(ra);
            mem->ops[2] = mop_preg_use(rb);
            ins->op = MI_NOP;
            j = nj;
        }
    }
}

/* =========================================================================
 * Unified PPC32 / PPC64 Frame Lowering Driver
 * ========================================================================= */

static bool pir_frame_lower_ppc(MFunc *mf, bool is_64) {
    if (mf->blocks.len == 0u) return true;

    const uint8_t  ptr_w    = is_64 ? 8u  : 4u;
    const int64_t  lr_off   = is_64 ? 16  : 4;
    const int64_t  arg_base = is_64 ? 32  : 8;
    const uint64_t hdr_sz   = is_64 ? 32u : 8u;

    uint32_t used_callee_vr_mask = 0u;
    bool     r12_store_slot_seen = false;
    uint64_t max_r12_extra       = 0u;

    if (is_64) {
        /* Reset scalar FP callee-saved mask before scanning so vector-only functions
         * do not inherit VR allocations from regalloc and emit spurious stfd/lfd saves. */
        mf->used_callee_fp_mask = 0u;
        for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
            const MBlock *blk = &mf->blocks.data[b];
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_NOP) continue;
                bool is_vec_op = (ins->op >= MI_VEC_LD && ins->op <= MI_VEC_TO_GP) ||
                                 (ins->width == 16u);
                if (is_vec_op) mf->has_vec = true;
                if (ins->op == MI_STORE_SLOT && ins->op_count >= 2u &&
                    ins->ops[0].kind == MOP_PREG && ins->ops[0].u.preg == PPC_SCRATCH_GP1) {
                    r12_store_slot_seen = true;
                    uint32_t sid = ins->ops[1].u.slot_id;
                    int64_t extra = (ins->op_count >= 3u) ? ins->ops[2].u.imm : 0;
                    uint64_t abs_extra = (extra < 0) ? ((uint64_t)(-(extra + 1)) + 1u) : (uint64_t)extra;
                    if (abs_extra > max_r12_extra) max_r12_extra = abs_extra;
                    if (!fits_ds_imm(extra, ins->width, false) ||
                        (ins->width == 8u && sid < mf->slots.len && mf->slots.data[sid].size < 4u)) {
                        mf->used_callee_gp_mask |= (1u << 30u);
                    }
                } else if (ins->op == MI_STORE_OUTARG && ins->op_count >= 2u &&
                           ins->ops[0].kind == MOP_PREG && ins->ops[0].u.preg == PPC_SCRATCH_GP1) {
                    if (!fits_ds_imm(arg_base + ins->ops[1].u.imm, ins->width, false)) {
                        mf->used_callee_gp_mask |= (1u << 30u);
                    }
                } else if (ins->op == MI_COPY_OUTARG_MEM && ins->op_count >= 3u &&
                           ins->ops[0].kind == MOP_PREG &&
                           (ins->ops[0].u.preg == PPC_SCRATCH_GP0 || ins->ops[0].u.preg == PPC_SCRATCH_GP1)) {
                    int64_t dst_off = arg_base + ins->ops[1].u.imm;
                    uint64_t sz = (uint64_t)ins->ops[2].u.imm;
                    if ((dst_off & 3) != 0 || sz > 32767u || !fits_simm16(dst_off + (int64_t)sz)) {
                        mf->used_callee_gp_mask |= (1u << 30u);
                    }
                }
                for (uint8_t k = 0u; k < ins->op_count; ++k) {
                    if (ins->ops[k].kind != MOP_PREG) continue;
                    MPReg p = ins->ops[k].u.preg;
                    if (ppc_is_fp_preg(p)) {
                        uint32_t n = ppc_reg_num(p);
                        bool scalar_in_vec = is_vec_op && (
                            (ins->op == MI_VEC_SPLAT   && ins->aux_id == 1u && k == 1u) ||
                            (ins->op == MI_VEC_EXTRACT && ins->aux_id == 1u && k == 0u) ||
                            (ins->op == MI_VEC_INSERT  && ins->aux_id == 1u && k == 2u));
                        if (is_vec_op && !scalar_in_vec) {
                            if (n >= 20u && n <= 31u) used_callee_vr_mask |= (1u << n);
                        } else {
                            if (n >= 14u && n <= 31u) mf->used_callee_fp_mask |= (1u << n);
                        }
                    } else {
                        uint32_t n = ppc_reg_num(p);
                        if (n >= 14u && n <= 31u) mf->used_callee_gp_mask |= (1u << n);
                    }
                }
            }
        }
    }

    uint64_t est_slots = (is_64 ? 640u + mf->max_out_args_bytes : 512u);
    for (uint32_t s = 0u; s < mf->slots.len; ++s) {
        est_slots += mf->slots.data[s].size + 16u;
    }
    if ((is_64 && (est_slots > 32700u || (r12_store_slot_seen && est_slots + max_r12_extra > 32700u))) ||
        (!is_64 && (est_slots > 32768u || mf->max_out_args_bytes + 16u > 32768u))) {
        mf->used_callee_gp_mask |= (1u << 30u);
    }

    bool allow_r31_gp = !mf->has_alloca_dyn && !mf->is_variadic;
    uint32_t max_cs_gp = allow_r31_gp ? 31u : 30u;
    MPReg cs_gp[20];
    uint32_t n_cs_gp = 0u;
    for (uint32_t r = 14u; r <= max_cs_gp; ++r) {
        if ((mf->used_callee_gp_mask & (1u << r)) != 0u) cs_gp[n_cs_gp++] = PPC_GP(r);
    }

    MPReg cs_fp[20];
    uint32_t n_cs_fp = 0u;
    for (uint32_t r = 14u; r <= 31u; ++r) {
        if ((mf->used_callee_fp_mask & (1u << r)) != 0u) cs_fp[n_cs_fp++] = PPC_FP(r);
    }

    MPReg cs_vr[16];
    uint32_t n_cs_vr = 0u;
    if (is_64 && mf->has_vec) {
        for (uint32_t r = 20u; r <= 31u; ++r) {
            if ((used_callee_vr_mask & (1u << r)) != 0u) cs_vr[n_cs_vr++] = PPC_FP(r);
        }
    }

    bool need_frame = mf->has_calls || mf->has_alloca_dyn || mf->is_variadic ||
                      mf->slots.len > 0u || n_cs_gp > 0u || n_cs_fp > 0u || n_cs_vr > 0u ||
                      mf->max_out_args_bytes > 0u;
    bool omit_lr     = !mf->has_calls;
    bool try_omit_fp = need_frame && !mf->has_alloca_dyn && !mf->is_variadic;

    uint64_t cur_neg = 0u;
    int64_t  fp_save_off = 0;
    int64_t  cs_gp_off[20];
    int64_t  cs_fp_off[20];
    int64_t  cs_vr_off[16];

    if (need_frame) {
        cur_neg = ppc_layout_frame_slots(mf, is_64, !try_omit_fp,
                                         n_cs_gp, cs_gp_off,
                                         n_cs_fp, cs_fp_off,
                                         n_cs_vr, cs_vr_off,
                                         &fp_save_off);
    }

    /* ELFv2 288-byte red zone for pure leaf functions with no callee-saved regs. */
    bool use_red_zone = is_64 && need_frame && !mf->has_calls && !mf->has_alloca_dyn &&
                        !mf->is_variadic && n_cs_gp == 0u && n_cs_fp == 0u && n_cs_vr == 0u &&
                        mf->max_out_args_bytes == 0u && cur_neg <= 288u;

    uint64_t out_area = 0u;
    if (!mf->has_alloca_dyn) {
        if (is_64) {
            if (mf->has_calls) out_area = mf->max_out_args_bytes < 64u ? 64u : mf->max_out_args_bytes;
        } else {
            out_area = mf->max_out_args_bytes;
        }
    }

    uint64_t total_frame = (need_frame && !use_red_zone)
                         ? pir_frame_align_up_u64(cur_neg + hdr_sz + out_area, 16u) : 0u;
    bool r31_used_as_gp = allow_r31_gp && ((mf->used_callee_gp_mask & (1u << 31u)) != 0u);
    bool omit_fp = use_red_zone || (try_omit_fp && (total_frame <= 32700u || r31_used_as_gp));
    if (try_omit_fp && !omit_fp) {
        cur_neg = ppc_layout_frame_slots(mf, is_64, true,
                                         n_cs_gp, cs_gp_off,
                                         n_cs_fp, cs_fp_off,
                                         n_cs_vr, cs_vr_off,
                                         &fp_save_off);
        total_frame = pir_frame_align_up_u64(cur_neg + hdr_sz + out_area, 16u);
    }
    mf->local_frame_size = total_frame;
    MPReg base_reg = omit_fp ? PPC_SP : PPC_FP_REG;
    int64_t sp_bias = (omit_fp && !use_red_zone) ? (int64_t)total_frame : 0;

    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        MBlock *blk = &mf->blocks.data[b];
        MInstVec out = {0};

        if (b == 0u && need_frame && !use_red_zone) {
            if (!omit_lr) {
                PIR_VEC_PUSH(&out, minst_make_1(MI_PPC_MFLR, ptr_w, 0u, mop_preg_def(PPC_R0)));
                PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, ptr_w, 0u,
                    mop_preg_use(PPC_R0), mop_preg_use(PPC_SP), mop_imm(lr_off)));
            }

            bool stwu_ok = (total_frame <= 32768u) && (!is_64 || (total_frame & 3u) == 0u);
            if (omit_fp) {
                if (stwu_ok) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_PPC_STWU, ptr_w, 0u, mop_imm(-(int64_t)total_frame)));
                } else {
                    PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, ptr_w, 0u,
                        mop_preg_def(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP)));
                    emit_add_off(&out, ptr_w, PPC_SP, PPC_SP, -(int64_t)total_frame, PPC_SCRATCH_GP1, 0u);
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, ptr_w, 0u,
                        mop_preg_use(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP), mop_imm(0)));
                }
            } else {
                PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, ptr_w, 0u,
                    mop_preg_def(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP)));
                if (stwu_ok) {
                    PIR_VEC_PUSH(&out, minst_make_1(MI_PPC_STWU, ptr_w, 0u, mop_imm(-(int64_t)total_frame)));
                } else {
                    emit_add_off(&out, ptr_w, PPC_SP, PPC_SP, -(int64_t)total_frame, PPC_SCRATCH_GP1, 0u);
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, ptr_w, 0u,
                        mop_preg_use(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP), mop_imm(0)));
                }
                emit_mem_at_off(&out, is_64, false, PPC_FP_REG, PPC_SCRATCH_GP0, fp_save_off,
                                ptr_w, false, PPC_SCRATCH_GP1, 0u);
                PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, ptr_w, 0u,
                    mop_preg_def(PPC_FP_REG), mop_preg_use(PPC_SCRATCH_GP0)));
            }

            if (mf->is_variadic) {
                if (is_64) {
                    uint32_t start_k = mf->va_fixed_gp < 8u ? mf->va_fixed_gp : 8u;
                    for (uint32_t k = start_k; k < 8u; ++k) {
                        emit_mem_at_off(&out, true, false, PPC_GP(3u + k), PPC_FP_REG,
                                        32 + (int64_t)(k * 8u), 8u, false, PPC_SCRATCH_GP1, 0u);
                    }
                } else {
                    for (uint32_t k = 0u; k < 8u; ++k) {
                        emit_mem_at_off(&out, false, false, PPC_GP(3u + k), PPC_FP_REG,
                                        mf->ppc_reg_save_off + (int64_t)(k * 4u), 4u, false, PPC_SCRATCH_GP1, 0u);
                    }
                    for (uint32_t k = 0u; k < 8u; ++k) {
                        emit_mem_at_off(&out, false, false, PPC_FP(1u + k), PPC_FP_REG,
                                        mf->ppc_reg_save_off + 32 + (int64_t)(k * 8u), 8u, false, PPC_SCRATCH_GP1, 0u);
                    }
                }
            }

            for (uint32_t i = 0u; i < n_cs_gp; ++i) {
                emit_mem_at_off(&out, is_64, false, cs_gp[i], base_reg, cs_gp_off[i] + sp_bias,
                                ptr_w, false, PPC_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_fp; ++i) {
                emit_mem_at_off(&out, is_64, false, cs_fp[i], base_reg, cs_fp_off[i] + sp_bias,
                                8u, false, PPC_SCRATCH_GP1, 0u);
            }
            for (uint32_t i = 0u; i < n_cs_vr; ++i) {
                emit_vec_mem_at_off(&out, false, cs_vr[i], base_reg, cs_vr_off[i] + sp_bias,
                                    PPC_SCRATCH_GP1, 0u);
            }
        }

        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            MInst ins = blk->insts.data[j];
            uint32_t loc = ins.loc_idx;

            if (ins.op == MI_NOP) continue;

            if (ins.op == MI_COPY) {
                MPReg d = ins.ops[0].u.preg, s = ins.ops[1].u.preg;
                if (d != s) {
                    PIR_VEC_PUSH(&out, minst_make_2(ppc_is_fp_preg(d) ? MI_PPC_FMR : MI_PPC_MR,
                        ins.width, loc, mop_preg_def(d), mop_preg_use(s)));
                }
                continue;
            }
            if (ins.op == MI_FRAME_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra + sp_bias;
                emit_add_off(&out, ptr_w, dst, base_reg, off, dst, loc);
                continue;
            }
            if (ins.op == MI_LOAD_SLOT) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra + sp_bias;
                MPReg atmp = ppc_is_fp_preg(dst) ? PPC_SCRATCH_GP1 : dst;
                emit_mem_at_off(&out, is_64, true, dst, base_reg, off, ins.width, ins.is_signed, atmp, loc);
                continue;
            }
            if (ins.op == MI_STORE_SLOT) {
                MPReg src = ins.ops[0].u.preg;
                int64_t extra = (ins.op_count >= 3u) ? ins.ops[2].u.imm : 0;
                int64_t off = mf->slots.data[ins.ops[1].u.slot_id].fp_offset + extra + sp_bias;
                MPReg atmp = (src == PPC_SCRATCH_GP1) ? PPC_SCRATCH_GP2 : PPC_SCRATCH_GP1;
                emit_mem_at_off(&out, is_64, false, src, base_reg, off, ins.width, false, atmp, loc);
                continue;
            }
            if (ins.op == MI_LOAD_INARG) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = arg_base + ins.ops[1].u.imm + sp_bias;
                MPReg base = need_frame ? base_reg : PPC_SP;
                MPReg atmp = ppc_is_fp_preg(dst) ? PPC_SCRATCH_GP1 : dst;
                emit_mem_at_off(&out, is_64, true, dst, base, off, ins.width, ins.is_signed, atmp, loc);
                continue;
            }
            if (ins.op == MI_INARG_ADDR) {
                MPReg dst = ins.ops[0].u.preg;
                int64_t off = arg_base + ins.ops[1].u.imm + sp_bias;
                MPReg base = need_frame ? base_reg : PPC_SP;
                emit_add_off(&out, ptr_w, dst, base, off, dst, loc);
                continue;
            }
            if (ins.op == MI_STORE_OUTARG) {
                MPReg src = ins.ops[0].u.preg;
                int64_t off = arg_base + ins.ops[1].u.imm;
                MPReg atmp = (src == PPC_SCRATCH_GP1) ? PPC_SCRATCH_GP2 : PPC_SCRATCH_GP1;
                emit_mem_at_off(&out, is_64, false, src, PPC_SP, off, ins.width, false, atmp, loc);
                continue;
            }
            if (ins.op == MI_COPY_OUTARG_MEM) {
                MPReg src_ptr = ins.ops[0].u.preg;
                int64_t dst_off = arg_base + ins.ops[1].u.imm;
                uint64_t sz = (uint64_t)ins.ops[2].u.imm;
                MPReg tmp = (src_ptr == PPC_SCRATCH_GP0) ? PPC_SCRATCH_GP1 : PPC_SCRATCH_GP0;
                MPReg atmp = (src_ptr == PPC_SCRATCH_GP1 || tmp == PPC_SCRATCH_GP1)
                             ? PPC_SCRATCH_GP2 : PPC_SCRATCH_GP1;
                uint64_t copied = 0u;
                while (copied < sz) {
                    uint8_t step = 1u;
                    if (is_64 && sz - copied >= 8u && ((dst_off + (int64_t)copied) & 3) == 0) step = 8u;
                    else if (sz - copied >= 4u) step = 4u;
                    else if (sz - copied >= 2u) step = 2u;
                    emit_mem_at_off(&out, is_64, true, tmp, src_ptr, (int64_t)copied, step, false, atmp, loc);
                    emit_mem_at_off(&out, is_64, false, tmp, PPC_SP, dst_off + (int64_t)copied, step, false, atmp, loc);
                    copied += step;
                }
                continue;
            }
            if (ins.op == MI_VA_START) {
                MPReg ap_ptr = ins.ops[0].u.preg;
                MPReg tmp = (ap_ptr == PPC_SCRATCH_GP1) ? PPC_SCRATCH_GP0 : PPC_SCRATCH_GP1;
                if (is_64) {
                    /* ELFv2 va_list: flat 8B pointer into caller's parameter save area. */
                    int64_t va_off = 32 + (int64_t)mf->va_fixed_stack_bytes;
                    emit_add_off(&out, 8u, tmp, PPC_FP_REG, va_off, tmp, loc);
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 8u, loc,
                        mop_preg_use(tmp), mop_preg_use(ap_ptr), mop_imm(0)));
                } else {
                    /* SysV PPC32 va_list (12B): { u8 gpr, u8 fpr, u16 pad, ptr oaa, ptr rsa }. */
                    uint32_t gpr_n = mf->va_fixed_gp < 8u ? mf->va_fixed_gp : 8u;
                    uint32_t fpr_n = mf->va_fixed_fp < 8u ? mf->va_fixed_fp : 8u;
                    uint32_t hdr_word = (gpr_n << 24u) | (fpr_n << 16u);
                    PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_LI, 4u, loc,
                        mop_preg_def(tmp), mop_imm((int64_t)(int32_t)hdr_word)));
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 4u, loc,
                        mop_preg_use(tmp), mop_preg_use(ap_ptr), mop_imm(0)));
                    int64_t oaa_off = 8 + (int64_t)mf->va_fixed_stack_bytes;
                    emit_add_off(&out, 4u, tmp, PPC_FP_REG, oaa_off, tmp, loc);
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 4u, loc,
                        mop_preg_use(tmp), mop_preg_use(ap_ptr), mop_imm(4)));
                    emit_add_off(&out, 4u, tmp, PPC_FP_REG, mf->ppc_reg_save_off, tmp, loc);
                    PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, 4u, loc,
                        mop_preg_use(tmp), mop_preg_use(ap_ptr), mop_imm(8)));
                }
                continue;
            }
            if (ins.op == MI_CALL_ADJ_DOWN || ins.op == MI_CALL_ADJ_UP) {
                if (mf->has_alloca_dyn) {
                    int64_t adj;
                    if (is_64) {
                        uint64_t req = (uint64_t)ins.ops[0].u.imm;
                        if (req < 64u) req = 64u;
                        adj = (int64_t)pir_frame_align_up_u64(32u + req, 16u);
                    } else {
                        adj = ins.ops[0].u.imm + 16;
                    }
                    if (ins.op == MI_CALL_ADJ_DOWN) {
                        PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_LD, ptr_w, loc,
                            mop_preg_def(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP), mop_imm(0)));
                        emit_add_off(&out, ptr_w, PPC_SP, PPC_SP, -adj, PPC_SCRATCH_GP1, loc);
                        PIR_VEC_PUSH(&out, minst_make_3(MI_PPC_ST, ptr_w, loc,
                            mop_preg_use(PPC_SCRATCH_GP0), mop_preg_use(PPC_SP), mop_imm(0)));
                    } else {
                        emit_add_off(&out, ptr_w, PPC_SP, PPC_SP, adj, PPC_SCRATCH_GP1, loc);
                    }
                }
                continue;
            }
            if (ins.op == MI_PPC_RET) {
                if (need_frame && !use_red_zone) {
                    for (uint32_t i = n_cs_vr; i > 0u; --i) {
                        emit_vec_mem_at_off(&out, true, cs_vr[i - 1u], base_reg, cs_vr_off[i - 1u] + sp_bias,
                                            PPC_SCRATCH_GP1, loc);
                    }
                    for (uint32_t i = n_cs_fp; i > 0u; --i) {
                        emit_mem_at_off(&out, is_64, true, cs_fp[i - 1u], base_reg, cs_fp_off[i - 1u] + sp_bias,
                                        8u, false, PPC_SCRATCH_GP1, loc);
                    }
                    for (uint32_t i = n_cs_gp; i > 0u; --i) {
                        emit_mem_at_off(&out, is_64, true, cs_gp[i - 1u], base_reg, cs_gp_off[i - 1u] + sp_bias,
                                        ptr_w, false, PPC_SCRATCH_GP1, loc);
                    }
                    if (!omit_lr) {
                        emit_mem_at_off(&out, is_64, true, PPC_R0, base_reg, lr_off + sp_bias,
                                        ptr_w, false, PPC_SCRATCH_GP1, loc);
                        PIR_VEC_PUSH(&out, minst_make_1(MI_PPC_MTLR, ptr_w, loc, mop_preg_use(PPC_R0)));
                    }
                    if (omit_fp) {
                        emit_add_off(&out, ptr_w, PPC_SP, PPC_SP, (int64_t)total_frame, PPC_SCRATCH_GP1, loc);
                    } else {
                        PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, ptr_w, loc,
                            mop_preg_def(PPC_SCRATCH_GP0), mop_preg_use(PPC_FP_REG)));
                        emit_mem_at_off(&out, is_64, true, PPC_FP_REG, PPC_SCRATCH_GP0, fp_save_off,
                                        ptr_w, false, PPC_SCRATCH_GP1, loc);
                        PIR_VEC_PUSH(&out, minst_make_2(MI_PPC_MR, ptr_w, loc,
                            mop_preg_def(PPC_SP), mop_preg_use(PPC_SCRATCH_GP0)));
                    }
                }
                PIR_VEC_PUSH(&out, ins);
                continue;
            }

            PIR_VEC_PUSH(&out, ins);
        }

        PIR_VEC_FREE(&blk->insts);
        blk->insts = out;
    }

    if (is_64) {
        static const PirPostRaOps PPC64_POST_RA_OPS = {
            .op_j        = MI_PPC_B,
            .op_bcc      = MI_PPC_BC,
            .bcc_cond_op = 0u,
            .bcc_tgt_op  = 1u,
            .op_bci      = MI_NOP,
            .bci_cond_op = 0u,
            .bci_tgt_op  = 0u,
            .op_br_z     = MI_NOP,
            .op_br_nz    = MI_NOP,
            .op_mov      = MI_PPC_MR,
            .op_addi     = MI_PPC_ADDI,
            .ptr_width   = 8u,
            .is_pure     = ppc_post_ra_is_pure
        };
        pir_mir_post_ra_opt(mf, &PPC64_POST_RA_OPS);
        ppc64_post_ra_fuse_indexed(mf);

        static const PirMirTailDupOps PPC64_TAIL_DUP_OPS = {
            .op_jmp                = MI_PPC_B,
            .op_switch_tbl         = MI_PPC_SWITCH_TBL,
            .is_forbidden_disp     = ppc64_td_forbid_disp,
            .is_forbidden_guard    = ppc64_td_forbid_disp,
            .is_cond_br            = ppc64_td_is_cond_br,
            .invert_cond_br        = ppc64_td_invert_cond_br,
            .max_disp_insts        = 16u,
            .max_guard_insts       = 6u,
            .max_func_cloned_insts = 2400u,
            .allow_cond_br_dup     = true,
            .allow_two_guards      = false,
        };
        pir_mir_tail_dup_switches(mf, &PPC64_TAIL_DUP_OPS);
    } else {
        static const PirPostRaOps PPC32_POST_RA_OPS = {
            .op_j        = MI_PPC_B,
            .op_bcc      = MI_NOP, /* ppc32_opt_blocks handles bdnz-safe branch inversion */
            .bcc_cond_op = 0u,
            .bcc_tgt_op  = 1u,
            .op_bci      = MI_NOP,
            .bci_cond_op = 0u,
            .bci_tgt_op  = 0u,
            .op_br_z     = MI_NOP,
            .op_br_nz    = MI_NOP,
            .op_mov      = MI_PPC_MR,
            .op_addi     = MI_PPC_ADDI,
            .ptr_width   = 4u,
            .is_pure     = ppc32_post_ra_is_pure
        };
        pir_mir_post_ra_opt(mf, &PPC32_POST_RA_OPS);
        ppc32_opt_blocks(mf);
    }
    return true;
}

bool pir_ppc32_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    return pir_frame_lower_ppc(mf, false);
}

bool pir_ppc64_frame_lower(MFunc *mf, PirDiag *diag) {
    (void)diag;
    return pir_frame_lower_ppc(mf, true);
}
