/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#ifndef PIR_BACKEND_PPC32_COMMON_H
#define PIR_BACKEND_PPC32_COMMON_H

/*
 * Shared PowerPC 32-bit (SysV SVR4) analysis & scheduling helpers used by both
 * ppc32_asm.c and ppc32_encode.c:
 *   - Post-RA GP + FP liveness analysis
 *   - CR0 liveness & record-form eligibility
 *   - Local load-use hazard scheduling
 *   - Copy-trampoline detection, instruction-word upper bounds, mask helpers
 */

#include "backend/mir.h"

#include <stdlib.h>
#include <string.h>

typedef struct {
    uint32_t gp;
    uint32_t fp;
} PpcLiveMask;

/* Callee-saved GP: r14..r31, plus r1 (sp). */
#define PPC_CALLEE_GP_MASK (0xFFFFC000u | (1u << 1u))
/* Callee-saved FP: f14..f31. */
#define PPC_CALLEE_FP_MASK (0xFFFFC000u)
/* Caller-saved GP clobbered by calls: r0, r3..r12. */
#define PPC_CALL_CLOB_GP   ((1u << 0u) | 0x00001FF8u)
/* Caller-saved FP clobbered by calls: f0..f13. */
#define PPC_CALL_CLOB_FP   (0x00003FFFu)
/* Call argument registers: r3..r10, f1..f8, plus r1 (sp). */
#define PPC_CALL_ARG_GP    (0x000007F8u | (1u << 1u))
#define PPC_CALL_ARG_FP    (0x000001FEu)

static inline uint32_t ppc32_gp_num(MPReg p) {
    return (uint32_t)(ppc_reg_num(p) & 31u);
}

static inline uint32_t ppc32_fp_num(MPReg p) {
    return (uint32_t)(ppc_reg_num(p) & 31u);
}

static inline PpcLiveMask ppc32_ret_live_mask(const MFunc *mf) {
    PpcLiveMask m;
    /* Keep sp and callee-saved registers live at blr so epilogue restores are never dead. */
    m.gp = PPC_CALLEE_GP_MASK;
    m.fp = PPC_CALLEE_FP_MASK;
    if (!mf->pir_fn) {
        m.gp |= (1u << 3u) | (1u << 4u);
        m.fp |= (1u << 1u);
        return m;
    }
    if (mf->pir_fn->ret_count >= 2u || mf->pir_fn->cabi_ret.kind != PIR_CABI_RET_NONE) {
        m.gp |= 0x000007F8u; /* r3..r10 conservative for multi-value / CABI returns */
        m.fp |= (1u << 1u) | (1u << 2u);
        return m;
    }
    PirType rt = mf->pir_fn->ret_type;
    if (rt.kind == PIR_TYPE_SCALAR) {
        switch (rt.u.scalar) {
            case PIR_SCALAR_VOID:
                return m;
            case PIR_SCALAR_F16:
            case PIR_SCALAR_F32:
            case PIR_SCALAR_F64:
                m.fp |= (1u << 1u);
                return m;
            case PIR_SCALAR_I8:
            case PIR_SCALAR_I16:
            case PIR_SCALAR_I32:
            case PIR_SCALAR_PTR:
            case PIR_SCALAR_IPTR:
            case PIR_SCALAR_VALIST:
                m.gp |= (1u << 3u);
                return m;
            case PIR_SCALAR_I64:
                m.gp |= (1u << 3u) | (1u << 4u);
                return m;
            case PIR_SCALAR_I128:
                m.gp |= 0x00000078u; /* r3..r6 */
                return m;
        }
    }
    m.gp |= 0x000007F8u;
    m.fp |= (1u << 1u) | (1u << 2u);
    return m;
}

static inline bool ppc32_inst_reads_cr0(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_PPC_BC:
            return ins->aux_id == 0u; /* aux_id == 1 is bdnz (CTR, not CR0) */
        case MI_PPC_SETCC:
        case MI_PPC_CROR:
            return true;
        default:
            return false;
    }
}

static inline bool ppc32_inst_writes_cr0(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_PPC_ANDI:
        case MI_PPC_CMPW:
        case MI_PPC_CMPWI:
        case MI_PPC_CMPLW:
        case MI_PPC_CMPLWI:
        case MI_PPC_FCMPU:
        case MI_PPC_CROR:
        case MI_PPC_CALL:
        case MI_PPC_CALL_IND:
        case MI_PPC_ATOMIC_RMW:
        case MI_PPC_ATOMIC_CAS:
        case MI_PPC_SWITCH_TBL:
            return true;
        default:
            return false;
    }
}

static inline void ppc32_inst_use_def(const MInst *ins, const MFunc *mf,
                                      PpcLiveMask *out_use, PpcLiveMask *out_def) {
    uint32_t ugp = 0u, ufp = 0u, dgp = 0u, dfp = 0u;
    switch ((unsigned)ins->op) {
        case MI_NOP:
        case MI_PPC_B:
        case MI_PPC_BC:
        case MI_PPC_CROR:
        case MI_PPC_SYNC:
        case MI_PPC_TRAP:
            break;

        case MI_PPC_RET: {
            PpcLiveMask rm = ppc32_ret_live_mask(mf);
            ugp = rm.gp;
            ufp = rm.fp;
            break;
        }

        case MI_PPC_LI:
        case MI_PPC_MFLR:
        case MI_PPC_SYM_ADDR:
        case MI_PPC_TLS_ADDR:
        case MI_PPC_SETCC:
            dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            break;

        case MI_PPC_MTLR:
            ugp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            break;

        case MI_PPC_MOV_SP:
            if (ins->aux_id == 0u) {
                dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
                ugp |= (1u << 1u);
            } else {
                ugp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
                dgp |= (1u << 1u);
            }
            break;

        case MI_PPC_STWU:
            ugp |= (1u << 1u);
            dgp |= (1u << 1u);
            break;

        case MI_PPC_MR:
        case MI_PPC_NEG:
        case MI_PPC_EXTSB:
        case MI_PPC_EXTSH:
        case MI_T2_BITOP:
            dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_ADDI:
        case MI_PPC_MULLI:
        case MI_PPC_ANDI:
        case MI_PPC_ORI:
        case MI_PPC_XORI:
        case MI_PPC_SLWI:
        case MI_PPC_SRWI:
        case MI_PPC_SRAWI:
            dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_ADD:   case MI_PPC_SUB:   case MI_PPC_MULLW:
        case MI_PPC_MULHW: case MI_PPC_MULHWU:
        case MI_PPC_DIVW:  case MI_PPC_DIVWU:
        case MI_PPC_AND:   case MI_PPC_OR:    case MI_PPC_XOR: case MI_PPC_NOR:
        case MI_PPC_SLW:   case MI_PPC_SRW:   case MI_PPC_SRAW:
            dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[2].u.preg));
            break;

        case MI_PPC_CMPW:
        case MI_PPC_CMPLW:
            ugp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_CMPWI:
        case MI_PPC_CMPLWI:
            ugp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            break;

        case MI_PPC_LD:
            dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            if (ins->aux_id == 2u) {
                dgp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            }
            break;

        case MI_PPC_ST:
            ugp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            if (ins->aux_id == 2u) {
                dgp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            }
            break;

        case MI_PPC_FLD:
            dfp |= (1u << ppc32_fp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_FST:
            ufp |= (1u << ppc32_fp_num(ins->ops[0].u.preg));
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_FMR:
        case MI_PPC_FNEG:
        case MI_PPC_FRSP:
        case MI_PPC_FCTIWZ:
            dfp |= (1u << ppc32_fp_num(ins->ops[0].u.preg));
            ufp |= (1u << ppc32_fp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_LOAD_IMM_FP:
            dfp |= (1u << ppc32_fp_num(ins->ops[0].u.preg));
            dgp |= (1u << 12u); /* clobbers r12 */
            break;

        case MI_PPC_FADD: case MI_PPC_FSUB: case MI_PPC_FMUL: case MI_PPC_FDIV:
            dfp |= (1u << ppc32_fp_num(ins->ops[0].u.preg));
            ufp |= (1u << ppc32_fp_num(ins->ops[1].u.preg));
            ufp |= (1u << ppc32_fp_num(ins->ops[2].u.preg));
            break;

        case MI_T2_FMADD:
            dfp |= (1u << ppc32_fp_num(ins->ops[0].u.preg));
            ufp |= (1u << ppc32_fp_num(ins->ops[1].u.preg));
            ufp |= (1u << ppc32_fp_num(ins->ops[2].u.preg));
            ufp |= (1u << ppc32_fp_num(ins->ops[3].u.preg));
            break;

        case MI_PPC_FCMPU:
            ufp |= (1u << ppc32_fp_num(ins->ops[0].u.preg));
            ufp |= (1u << ppc32_fp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_CALL:
            ugp |= PPC_CALL_ARG_GP;
            ufp |= PPC_CALL_ARG_FP;
            dgp |= PPC_CALL_CLOB_GP;
            dfp |= PPC_CALL_CLOB_FP;
            break;

        case MI_PPC_CALL_IND:
            ugp |= PPC_CALL_ARG_GP | (1u << ppc32_gp_num(ins->ops[0].u.preg));
            ufp |= PPC_CALL_ARG_FP;
            dgp |= PPC_CALL_CLOB_GP;
            dfp |= PPC_CALL_CLOB_FP;
            break;

        case MI_PPC_ATOMIC_RMW:
            dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg)) | (1u << 0u) | (1u << 11u) | (1u << 12u);
            ugp |= (1u << ppc32_gp_num(ins->ops[1].u.preg)) | (1u << ppc32_gp_num(ins->ops[2].u.preg));
            break;

        case MI_PPC_ATOMIC_CAS:
            dgp |= (1u << ppc32_gp_num(ins->ops[0].u.preg)) | (1u << ppc32_gp_num(ins->ops[1].u.preg))
                 | (1u << 0u) | (1u << 11u) | (1u << 12u);
            ugp |= (1u << ppc32_gp_num(ins->ops[2].u.preg)) | (1u << ppc32_gp_num(ins->ops[3].u.preg))
                 | (1u << ppc32_gp_num(ins->ops[4].u.preg));
            break;

        case MI_PPC_SWITCH_TBL:
            ugp |= (1u << ppc32_gp_num(ins->ops[0].u.preg));
            dgp |= (1u << 11u) | (1u << 12u);
            break;

        default:
            /* Conservative fallback. */
            ugp = 0xFFFFFFFFu;
            ufp = 0xFFFFFFFFu;
            break;
    }
    out_use->gp = ugp;
    out_use->fp = ufp;
    out_def->gp = dgp;
    out_def->fp = dfp;
}

static inline bool ppc32_inst_is_pure(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_PPC_LI:
        case MI_PPC_MR:
        case MI_PPC_SYM_ADDR:
        case MI_PPC_TLS_ADDR:
        case MI_PPC_ADD:
        case MI_PPC_SUB:
        case MI_PPC_NEG:
        case MI_PPC_MULLI:
        case MI_PPC_MULLW:
        case MI_PPC_MULHW:
        case MI_PPC_MULHWU:
        case MI_PPC_AND:
        case MI_PPC_OR:
        case MI_PPC_XOR:
        case MI_PPC_NOR:
        case MI_PPC_SLW:
        case MI_PPC_SRW:
        case MI_PPC_SRAW:
        case MI_PPC_ADDI:
        case MI_PPC_ORI:
        case MI_PPC_XORI:
        case MI_PPC_SLWI:
        case MI_PPC_SRWI:
        case MI_PPC_SRAWI:
        case MI_PPC_EXTSB:
        case MI_PPC_EXTSH:
        case MI_T2_BITOP:
        case MI_PPC_FMR:
        case MI_PPC_FNEG:
        case MI_PPC_FADD:
        case MI_PPC_FSUB:
        case MI_PPC_FMUL:
        case MI_T2_FMADD:
        case MI_PPC_FRSP:
            return true;
        default:
            return false;
    }
}

static inline void ppc32_compute_live_in(const MFunc *mf, PpcLiveMask *live_in,
                                         PpcLiveMask *live_out) {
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
                if (sb < nb) {
                    ogp |= live_in[sb].gp;
                    ofp |= live_in[sb].fp;
                }
            }
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                if (ins->op == MI_PPC_B && ins->ops[0].u.block_id < nb) {
                    uint32_t sb = ins->ops[0].u.block_id;
                    ogp |= live_in[sb].gp;
                    ofp |= live_in[sb].fp;
                } else if (ins->op == MI_PPC_BC && ins->ops[1].u.block_id < nb) {
                    uint32_t sb = ins->ops[1].u.block_id;
                    ogp |= live_in[sb].gp;
                    ofp |= live_in[sb].fp;
                } else if (ins->op == MI_PPC_SWITCH_TBL) {
                    uint32_t db = ins->ops[2].u.block_id;
                    if (db < nb) {
                        ogp |= live_in[db].gp;
                        ofp |= live_in[db].fp;
                    }
                    uint32_t jid = ins->ops[1].u.jtable_id;
                    if (jid < mf->jtables.len) {
                        const MJTable *jt = &mf->jtables.data[jid];
                        for (uint32_t e = 0u; e < jt->num_entries; ++e) {
                            uint32_t tb = jt->targets[e];
                            if (tb < nb) {
                                ogp |= live_in[tb].gp;
                                ofp |= live_in[tb].fp;
                            }
                        }
                    }
                }
            }
            uint32_t igp = blk_use[b].gp | (ogp & ~blk_def[b].gp);
            uint32_t ifp = blk_use[b].fp | (ofp & ~blk_def[b].fp);
            if (ogp != live_out[b].gp || ofp != live_out[b].fp ||
                igp != live_in[b].gp  || ifp != live_in[b].fp) {
                live_out[b].gp = ogp;
                live_out[b].fp = ofp;
                live_in[b].gp  = igp;
                live_in[b].fp  = ifp;
                changed = true;
            }
        }
    }

    free(blk_use);
    free(blk_def);
}

static inline bool ppc32_cr0_live_after(const MInst *insts, uint32_t len, uint32_t idx) {
    for (uint32_t k = idx + 1u; k < len; ++k) {
        if (ppc32_inst_reads_cr0(&insts[k])) return true;
        if (ppc32_inst_writes_cr0(&insts[k])) return false;
        if (insts[k].op == MI_PPC_B || insts[k].op == MI_PPC_RET ||
            insts[k].op == MI_PPC_TRAP) {
            return false;
        }
    }
    return true;
}

static inline bool ppc32_is_load_op(const MInst *ins) {
    return ins->op == MI_PPC_LD || ins->op == MI_PPC_FLD;
}

static inline bool ppc32_is_mem_op(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_PPC_LD: case MI_PPC_ST:
        case MI_PPC_FLD: case MI_PPC_FST:
        case MI_PPC_STWU:
        case MI_PPC_SYNC:
        case MI_PPC_ATOMIC_RMW: case MI_PPC_ATOMIC_CAS:
            return true;
        default:
            return false;
    }
}

static inline bool ppc32_is_barrier_op(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_PPC_B: case MI_PPC_BC: case MI_PPC_RET: case MI_PPC_TRAP:
        case MI_PPC_CALL: case MI_PPC_CALL_IND:
        case MI_PPC_SWITCH_TBL:
        case MI_PPC_SYNC: case MI_PPC_ATOMIC_RMW: case MI_PPC_ATOMIC_CAS:
        case MI_PPC_MFLR: case MI_PPC_MTLR: case MI_PPC_MOV_SP: case MI_PPC_STWU:
            return true;
        default:
            return false;
    }
}

static inline bool ppc32_is_schedulable_filler(const MInst *ins) {
    if (ppc32_is_barrier_op(ins)) return false;
    if (ppc32_is_mem_op(ins)) return false;
    if (ppc32_inst_reads_cr0(ins) || ppc32_inst_writes_cr0(ins)) return false;
    if (ins->op == MI_PPC_LOAD_IMM_FP || ins->op == MI_PPC_SYM_ADDR ||
        ins->op == MI_PPC_TLS_ADDR || ins->op == MI_PPC_DIVW || ins->op == MI_PPC_DIVWU) {
        return false;
    }
    return true;
}

static inline void ppc32_schedule_load_use(const MFunc *mf, MInst *arr, uint32_t len) {
    if (len < 3u) return;
    for (uint32_t i = 0u; i + 2u < len; ++i) {
        if (!ppc32_is_load_op(&arr[i])) continue;
        PpcLiveMask ld_u, ld_d;
        ppc32_inst_use_def(&arr[i], mf, &ld_u, &ld_d);

        PpcLiveMask nxt_u, nxt_d;
        ppc32_inst_use_def(&arr[i + 1u], mf, &nxt_u, &nxt_d);
        if (((ld_d.gp & nxt_u.gp) | (ld_d.fp & nxt_u.fp)) == 0u) continue;
        if (arr[i].op == MI_PPC_LD && arr[i].width == 2u && !arr[i].is_signed &&
            arr[i + 1u].op == MI_PPC_EXTSH &&
            ppc32_gp_num(arr[i + 1u].ops[1].u.preg) == ppc32_gp_num(arr[i].ops[0].u.preg)) {
            continue;
        }

        uint32_t max_k = i + 5u;
        if (max_k >= len) max_k = len - 1u;

        PpcLiveMask inter_u = nxt_u;
        PpcLiveMask inter_d = nxt_d;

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
                arr[k + 1u].ops[2].u.imm == 0 &&
                ppc32_gp_num(arr[k + 1u].ops[1].u.preg) == ppc32_gp_num(arr[k].ops[0].u.preg)) {
                can_hoist = false;
            }
            if (can_hoist && arr[k].op == MI_PPC_SLWI && k > i + 1u &&
                arr[k - 1u].op == MI_PPC_ANDI) {
                can_hoist = false;
            }

            if (can_hoist) {
                MInst tmp = arr[k];
                for (uint32_t m = k; m > i + 1u; --m) {
                    arr[m] = arr[m - 1u];
                }
                arr[i + 1u] = tmp;
                break;
            }

            inter_u.gp |= ku.gp;
            inter_u.fp |= ku.fp;
            inter_d.gp |= kd.gp;
            inter_d.fp |= kd.fp;
        }
    }
}

static inline bool ppc32_can_record_form(const MInst *ins, uint32_t *out_rd) {
    switch ((unsigned)ins->op) {
        case MI_PPC_ADDI:
            if (ppc32_gp_num(ins->ops[1].u.preg) == 0u) return false;
            *out_rd = ppc32_gp_num(ins->ops[0].u.preg);
            return true;
        case MI_PPC_ADD:
        case MI_PPC_SUB:
        case MI_PPC_NEG:
        case MI_PPC_MULLW:
        case MI_PPC_AND:
        case MI_PPC_OR:
        case MI_PPC_XOR:
        case MI_PPC_NOR:
        case MI_PPC_SLW:
        case MI_PPC_SRW:
        case MI_PPC_SRAW:
        case MI_PPC_SLWI:
        case MI_PPC_SRWI:
        case MI_PPC_SRAWI:
        case MI_PPC_EXTSB:
        case MI_PPC_EXTSH:
            *out_rd = ppc32_gp_num(ins->ops[0].u.preg);
            return true;
        default:
            return false;
    }
}

static inline bool ppc32_is_copy_trampoline(const MBlock *blk, uint32_t *out_target) {
    if (blk->insts.len < 2u || blk->insts.len > 6u) return false;
    const MInst *last = &blk->insts.data[blk->insts.len - 1u];
    if (last->op != MI_PPC_B) return false;
    for (uint32_t j = 0u; j + 1u < blk->insts.len; ++j) {
        MOpcode op = blk->insts.data[j].op;
        if (op != MI_PPC_MR && op != MI_PPC_FMR && op != MI_PPC_LI && op != MI_NOP) {
            return false;
        }
    }
    *out_target = last->ops[0].u.block_id;
    return true;
}

static inline uint32_t ppc32_max_inst_words(const MInst *ins) {
    if (ins->op == MI_PPC_ATOMIC_CAS) return 28u;
    if (ins->op == MI_PPC_ATOMIC_RMW) return 28u;
    if (ins->op == MI_PPC_SWITCH_TBL) return 14u;
    if (ins->op == MI_PPC_SETCC || ins->op == MI_PPC_CALL_IND) return 3u;
    if (ins->op == MI_PPC_LI || ins->op == MI_PPC_SYM_ADDR ||
        ins->op == MI_PPC_TLS_ADDR || ins->op == MI_PPC_LOAD_IMM_FP ||
        ins->op == MI_PPC_LD || ins->op == MI_PPC_CALL || ins->op == MI_PPC_BC) {
        return 2u;
    }
    return 1u;
}

static inline bool ppc32_mask_is_low_ones(int64_t imm, uint32_t *out_w) {
    if (imm <= 0 || imm > 65535) return false;
    uint32_t m = (uint32_t)imm;
    if ((m & (m + 1u)) != 0u) return false;
    uint32_t w = 0u;
    while (m != 0u) {
        m >>= 1u;
        ++w;
    }
    *out_w = w;
    return w >= 1u && w <= 16u;
}

#endif /* PIR_BACKEND_PPC32_COMMON_H */
