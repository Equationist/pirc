/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * PowerPC 32-bit Big-Endian (SysV SVR4) GAS/LLVM-MC Assembly Emitter (ELF).
 *
 * Includes post-RA liveness analysis, dead pure-instruction elimination,
 * local load-use hazard scheduling (e200z4 1-cycle load-use latency),
 * indexed load/store fusion (lwzx/lhzx/lhax/lbzx/stwx/sthx/stbx),
 * record-form CR0 elision (andi./addic./extsh./add./subf./and./or./xor./...),
 * rlwinm shift-and-mask fusion, branch inversion / fallthrough elision,
 * and single-predecessor phi-copy backedge trampoline inlining.
 */

#include "backend/backend.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/asm_common.h"

typedef struct {
    PirAsmBaseCtx   base;
    uint32_t        local_seq;
    const uint32_t *blk_redir;
    bool            need_branch_relax;
    PirConstPool    cpool;
} PpcAsmCtx;

static uint32_t redir_blk(const PpcAsmCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static unsigned gp_num(MPReg p) {
    return (unsigned)(ppc_reg_num(p) & 31u);
}

static unsigned fp_num(MPReg p) {
    return (unsigned)(ppc_reg_num(p) & 31u);
}

static void ppc32_emit_sym(FILE *out, const PirTargetSpec *target, const char *name) {
    pir_asm_emit_sym(out, target, name, NULL, NULL);
}

/* LLVM-MC's PowerPC parser rejects quoted string symbols inside instruction
 * operands (lis @ha / addi @l / addis @tprel@ha / bl). For any non-bare symbol
 * name, emit a local .set alias right before the instruction and reference it. */
static void ppc32_prepare_op_sym(PpcAsmCtx *ctx, const char *name, char *alias_buf, size_t alias_sz) {
    pir_asm_ppc_prepare_op_sym(ctx->base.out, ctx->base.target, name, "PS",
                               &ctx->local_seq, alias_buf, alias_sz);
}

static void emit_li_imm(FILE *out, unsigned rd, int32_t v) {
    if (v >= -32768 && v <= 32767) {
        fprintf(out, "\tli %u, %d\n", rd, (int)v);
    } else {
        uint32_t u = (uint32_t)v;
        int16_t hi = (int16_t)(u >> 16u);
        uint32_t lo = u & 0xFFFFu;
        fprintf(out, "\tlis %u, %d\n", rd, (int)hi);
        if (lo != 0u) {
            fprintf(out, "\tori %u, %u, %u\n", rd, rd, (unsigned)lo);
        }
    }
}

static void emit_bc(PpcAsmCtx *ctx, const MFunc *mf, MCond c, uint32_t dst_blk) {
    pir_asm_ppc_emit_bc(ctx->base.out, ctx->base.target, mf->fn_index,
                        c, dst_blk, ctx->need_branch_relax, &ctx->local_seq);
}

static void emit_bdnz(PpcAsmCtx *ctx, const MFunc *mf, uint32_t dst_blk) {
    FILE *out = ctx->base.out;
    const char *lp = pir_asm_lbl_pfx(ctx->base.target);
    if (!ctx->need_branch_relax) {
        fprintf(out, "\tbdnz %sBB%u_%u\n", lp, mf->fn_index, dst_blk);
    } else {
        uint32_t seq = ctx->local_seq++;
        fprintf(out, "\tbdz %sBDZ_%u\n", lp, seq);
        fprintf(out, "\tb %sBB%u_%u\n", lp, mf->fn_index, dst_blk);
        fprintf(out, "%sBDZ_%u:\n", lp, seq);
    }
}

/* =========================================================================
 * Exact Post-RA GP + FP Liveness Analysis
 * ========================================================================= */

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

static PpcLiveMask ppc32_ret_live_mask(const MFunc *mf) {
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

static bool ppc32_inst_reads_cr0(const MInst *ins) {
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

static bool ppc32_inst_writes_cr0(const MInst *ins) {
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

static void ppc32_inst_use_def(const MInst *ins, const MFunc *mf,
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
            dgp |= (1u << gp_num(ins->ops[0].u.preg));
            break;

        case MI_PPC_MTLR:
            ugp |= (1u << gp_num(ins->ops[0].u.preg));
            break;

        case MI_PPC_MOV_SP:
            if (ins->aux_id == 0u) {
                dgp |= (1u << gp_num(ins->ops[0].u.preg));
                ugp |= (1u << 1u);
            } else {
                ugp |= (1u << gp_num(ins->ops[0].u.preg));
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
            dgp |= (1u << gp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_ADDI:
        case MI_PPC_MULLI:
        case MI_PPC_ANDI:
        case MI_PPC_ORI:
        case MI_PPC_XORI:
        case MI_PPC_SLWI:
        case MI_PPC_SRWI:
        case MI_PPC_SRAWI:
            dgp |= (1u << gp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_ADD:   case MI_PPC_SUB:   case MI_PPC_MULLW:
        case MI_PPC_MULHW: case MI_PPC_MULHWU:
        case MI_PPC_DIVW:  case MI_PPC_DIVWU:
        case MI_PPC_AND:   case MI_PPC_OR:    case MI_PPC_XOR: case MI_PPC_NOR:
        case MI_PPC_SLW:   case MI_PPC_SRW:   case MI_PPC_SRAW:
            dgp |= (1u << gp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            ugp |= (1u << gp_num(ins->ops[2].u.preg));
            break;

        case MI_PPC_CMPW:
        case MI_PPC_CMPLW:
            ugp |= (1u << gp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_CMPWI:
        case MI_PPC_CMPLWI:
            ugp |= (1u << gp_num(ins->ops[0].u.preg));
            break;

        case MI_PPC_LD:
            dgp |= (1u << gp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            if (ins->aux_id == 2u) {
                dgp |= (1u << gp_num(ins->ops[1].u.preg));
            }
            break;

        case MI_PPC_ST:
            ugp |= (1u << gp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            if (ins->aux_id == 2u) {
                dgp |= (1u << gp_num(ins->ops[1].u.preg));
            }
            break;

        case MI_PPC_FLD:
            dfp |= (1u << fp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_FST:
            ufp |= (1u << fp_num(ins->ops[0].u.preg));
            ugp |= (1u << gp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_FMR:
        case MI_PPC_FNEG:
        case MI_PPC_FABS:
        case MI_PPC_FSQRT:
        case MI_PPC_FRSP:
        case MI_PPC_FCTIWZ:
            dfp |= (1u << fp_num(ins->ops[0].u.preg));
            ufp |= (1u << fp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_LOAD_IMM_FP:
            dfp |= (1u << fp_num(ins->ops[0].u.preg));
            dgp |= (1u << 12u); /* clobbers r12 */
            break;

        case MI_PPC_FADD: case MI_PPC_FSUB: case MI_PPC_FMUL: case MI_PPC_FDIV:
            dfp |= (1u << fp_num(ins->ops[0].u.preg));
            ufp |= (1u << fp_num(ins->ops[1].u.preg));
            ufp |= (1u << fp_num(ins->ops[2].u.preg));
            break;

        case MI_PPC_FCMPU:
            ufp |= (1u << fp_num(ins->ops[0].u.preg));
            ufp |= (1u << fp_num(ins->ops[1].u.preg));
            break;

        case MI_PPC_CALL:
            ugp |= PPC_CALL_ARG_GP;
            ufp |= PPC_CALL_ARG_FP;
            dgp |= PPC_CALL_CLOB_GP;
            dfp |= PPC_CALL_CLOB_FP;
            break;

        case MI_PPC_CALL_IND:
            ugp |= PPC_CALL_ARG_GP | (1u << gp_num(ins->ops[0].u.preg));
            ufp |= PPC_CALL_ARG_FP;
            dgp |= PPC_CALL_CLOB_GP;
            dfp |= PPC_CALL_CLOB_FP;
            break;

        case MI_PPC_ATOMIC_RMW:
            dgp |= (1u << gp_num(ins->ops[0].u.preg)) | (1u << 0u) | (1u << 11u) | (1u << 12u);
            ugp |= (1u << gp_num(ins->ops[1].u.preg)) | (1u << gp_num(ins->ops[2].u.preg));
            break;

        case MI_PPC_ATOMIC_CAS:
            dgp |= (1u << gp_num(ins->ops[0].u.preg)) | (1u << gp_num(ins->ops[1].u.preg))
                 | (1u << 0u) | (1u << 11u) | (1u << 12u);
            ugp |= (1u << gp_num(ins->ops[2].u.preg)) | (1u << gp_num(ins->ops[3].u.preg))
                 | (1u << gp_num(ins->ops[4].u.preg));
            break;

        case MI_PPC_SWITCH_TBL:
            ugp |= (1u << gp_num(ins->ops[0].u.preg));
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

static bool ppc32_inst_is_pure(const MInst *ins) {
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
        case MI_PPC_FMR:
        case MI_PPC_FNEG:
        case MI_PPC_FABS:
        case MI_PPC_FADD:
        case MI_PPC_FSUB:
        case MI_PPC_FMUL:
        case MI_PPC_FRSP:
            return true;
        default:
            /* Note: MI_PPC_ANDI sets CR0, so only treat as dead if CR0 is also dead
             * (handled separately); DIVW/DIVWU/LD/ST/CALL/etc. are not pure. */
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
        blk_use[b].gp = ugp; blk_use[b].fp = ufp;
        blk_def[b].gp = dgp; blk_def[b].fp = dfp;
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
            /* Also union targets of branch / switch instructions defensively. */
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
        if (insts[k].op == MI_PPC_B || insts[k].op == MI_PPC_RET ||
            insts[k].op == MI_PPC_TRAP) {
            return false;
        }
    }
    /* Conservative at block end if no terminator seen. */
    return true;
}

/* =========================================================================
 * Local Load-Use Hazard Scheduler (e200z4 has 1-cycle load-use latency)
 * ========================================================================= */

static bool ppc32_is_load_op(const MInst *ins) {
    return ins->op == MI_PPC_LD || ins->op == MI_PPC_FLD;
}

static bool ppc32_is_mem_op(const MInst *ins) {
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

static bool ppc32_is_barrier_op(const MInst *ins) {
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

static bool ppc32_is_schedulable_filler(const MInst *ins) {
    if (ppc32_is_barrier_op(ins)) return false;
    if (ppc32_is_mem_op(ins)) return false;
    if (ppc32_inst_reads_cr0(ins) || ppc32_inst_writes_cr0(ins)) return false;
    /* Keep multi-instruction / special ops anchored. */
    if (ins->op == MI_PPC_LOAD_IMM_FP || ins->op == MI_PPC_SYM_ADDR ||
        ins->op == MI_PPC_TLS_ADDR || ins->op == MI_PPC_DIVW || ins->op == MI_PPC_DIVWU) {
        return false;
    }
    return true;
}

static void ppc32_schedule_load_use(const MFunc *mf, MInst *arr, uint32_t len) {
    if (len < 3u) return;
    for (uint32_t i = 0u; i + 2u < len; ++i) {
        if (!ppc32_is_load_op(&arr[i])) continue;
        PpcLiveMask ld_u, ld_d;
        ppc32_inst_use_def(&arr[i], mf, &ld_u, &ld_d);

        PpcLiveMask nxt_u, nxt_d;
        ppc32_inst_use_def(&arr[i + 1u], mf, &nxt_u, &nxt_d);
        /* Only schedule when arr[i+1] actually stalls on arr[i]'s loaded register. */
        if (((ld_d.gp & nxt_u.gp) | (ld_d.fp & nxt_u.fp)) == 0u) continue;
        /* Avoid breaking an `add; ld` or `ld; extsh` pair at i+1. */
        if (arr[i].op == MI_PPC_LD && arr[i].width == 2u && !arr[i].is_signed &&
            arr[i + 1u].op == MI_PPC_EXTSH &&
            gp_num(arr[i + 1u].ops[1].u.preg) == gp_num(arr[i].ops[0].u.preg)) {
            continue;
        }

        /* Scan forward for an independent instruction k in [i+2 .. min(i+5, len-1)]
         * that can legally move before arr[i+1]. */
        uint32_t max_k = i + 5u;
        if (max_k >= len) max_k = len - 1u;

        PpcLiveMask inter_u = nxt_u;
        PpcLiveMask inter_d = nxt_d;
        bool inter_cr_r = ppc32_inst_reads_cr0(&arr[i + 1u]);
        bool inter_cr_w = ppc32_inst_writes_cr0(&arr[i + 1u]);

        for (uint32_t k = i + 2u; k <= max_k; ++k) {
            if (ppc32_is_barrier_op(&arr[k])) break;

            PpcLiveMask ku, kd;
            ppc32_inst_use_def(&arr[k], mf, &ku, &kd);
            bool k_cr_r = ppc32_inst_reads_cr0(&arr[k]);
            bool k_cr_w = ppc32_inst_writes_cr0(&arr[k]);

            bool can_hoist = ppc32_is_schedulable_filler(&arr[k]);
            /* Must not depend on arr[i] (otherwise it would also stall!). */
            if (((ld_d.gp & ku.gp) | (ld_d.fp & ku.fp)) != 0u) can_hoist = false;
            /* Must not have RAW/WAR/WAW with intervening instructions [i+1..k-1]. */
            if (((inter_d.gp & ku.gp) | (inter_d.fp & ku.fp)) != 0u) can_hoist = false;
            if (((inter_u.gp & kd.gp) | (inter_u.fp & kd.fp)) != 0u) can_hoist = false;
            if (((inter_d.gp & kd.gp) | (inter_d.fp & kd.fp)) != 0u) can_hoist = false;
            /* Don't hoist an `add` away from an immediately following `ld/st` at k+1 if it would
             * prevent indexed load/store fusion! */
            if (can_hoist && arr[k].op == MI_PPC_ADD && k + 1u < len &&
                (arr[k + 1u].op == MI_PPC_LD || arr[k + 1u].op == MI_PPC_ST ||
                 arr[k + 1u].op == MI_PPC_FLD || arr[k + 1u].op == MI_PPC_FST) &&
                arr[k + 1u].ops[2].u.imm == 0 &&
                gp_num(arr[k + 1u].ops[1].u.preg) == gp_num(arr[k].ops[0].u.preg)) {
                can_hoist = false;
            }
            /* Don't hoist an `andi.` away from an `slwi` (rlwinm fusion). */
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

            inter_u.gp |= ku.gp; inter_u.fp |= ku.fp;
            inter_d.gp |= kd.gp; inter_d.fp |= kd.fp;
            inter_cr_r |= k_cr_r;
            inter_cr_w |= k_cr_w;
            (void)inter_cr_r;
            (void)inter_cr_w;
        }
    }
}

/* =========================================================================
 * Instruction Emission (with optional record-form '.' suffix)
 * ========================================================================= */

static bool ppc32_can_record_form(const MInst *ins, unsigned *out_rd) {
    switch ((unsigned)ins->op) {
        case MI_PPC_ADDI:
            /* addic. reads r0 if ra == 0; only use when ra != 0. */
            if (gp_num(ins->ops[1].u.preg) == 0u) return false;
            *out_rd = gp_num(ins->ops[0].u.preg);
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
            *out_rd = gp_num(ins->ops[0].u.preg);
            return true;
        default:
            return false;
    }
}

static void emit_inst_rec(PpcAsmCtx *ctx, const MFunc *mf, const MInst *ins, bool record_dot) {
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    const char *dot = record_dot ? "." : "";

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_PPC_LI:
            emit_li_imm(out, gp_num(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm);
            return;

        case MI_PPC_MR:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\tmr%s %u, %u\n", dot,
                        gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            }
            return;

        case MI_PPC_MOV_SP:
            if (ins->aux_id == 0u) {
                fprintf(out, "\tmr %u, 1\n", gp_num(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\tmr 1, %u\n", gp_num(ins->ops[0].u.preg));
            }
            return;

        case MI_PPC_MFLR:
            fprintf(out, "\tmflr %u\n", gp_num(ins->ops[0].u.preg));
            return;

        case MI_PPC_MTLR:
            if (ins->aux_id == 1u) {
                fprintf(out, "\tmtctr %u\n", gp_num(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\tmtlr %u\n", gp_num(ins->ops[0].u.preg));
            }
            return;

        case MI_PPC_STWU:
            fprintf(out, "\tstwu 1, %" PRId64 "(1)\n", ins->ops[0].u.imm);
            return;

        case MI_PPC_SYM_ADDR: {
            unsigned rd = gp_num(ins->ops[0].u.preg);
            char abuf[64];
            ppc32_prepare_op_sym(ctx, ins->ops[1].u.sym.name, abuf, sizeof(abuf));
            fprintf(out, "\tlis %u, ", rd);
            if (abuf[0]) fputs(abuf, out);
            else ppc32_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs("@ha\n", out);
            fprintf(out, "\taddi %u, %u, ", rd, rd);
            if (abuf[0]) fputs(abuf, out);
            else ppc32_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs("@l\n", out);
            return;
        }

        case MI_PPC_TLS_ADDR: {
            unsigned rd = gp_num(ins->ops[0].u.preg);
            char abuf[64];
            ppc32_prepare_op_sym(ctx, ins->ops[1].u.sym.name, abuf, sizeof(abuf));
            fprintf(out, "\taddis %u, 2, ", rd);
            if (abuf[0]) fputs(abuf, out);
            else ppc32_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs("@tprel@ha\n", out);
            fprintf(out, "\taddi %u, %u, ", rd, rd);
            if (abuf[0]) fputs(abuf, out);
            else ppc32_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs("@tprel@l\n", out);
            return;
        }

        case MI_PPC_LD: {
            unsigned rd = gp_num(ins->ops[0].u.preg);
            unsigned rb = gp_num(ins->ops[1].u.preg);
            int64_t  d  = ins->ops[2].u.imm;
            const char *usfx = (ins->aux_id == 2u) ? "u" : "";
            if (ins->width == 1u) {
                fprintf(out, "\tlbz%s %u, %" PRId64 "(%u)\n", usfx, rd, d, rb);
                if (ins->is_signed) fprintf(out, "\textsb %u, %u\n", rd, rd);
            } else if (ins->width == 2u) {
                fprintf(out, "\t%s%s %u, %" PRId64 "(%u)\n",
                        ins->is_signed ? "lha" : "lhz", usfx, rd, d, rb);
            } else {
                fprintf(out, "\tlwz%s %u, %" PRId64 "(%u)\n", usfx, rd, d, rb);
            }
            return;
        }

        case MI_PPC_ST: {
            const char *mn = (ins->width == 1u) ? "stb" : (ins->width == 2u) ? "sth" : "stw";
            const char *usfx = (ins->aux_id == 2u) ? "u" : "";
            fprintf(out, "\t%s%s %u, %" PRId64 "(%u)\n", mn, usfx,
                    gp_num(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_num(ins->ops[1].u.preg));
            return;
        }

        case MI_PPC_FLD:
            fprintf(out, "\t%s %u, %" PRId64 "(%u)\n", ins->width == 4u ? "lfs" : "lfd",
                    fp_num(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_FST:
            fprintf(out, "\t%s %u, %" PRId64 "(%u)\n", ins->width == 4u ? "stfs" : "stfd",
                    fp_num(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_SUB:
            /* subf rD, rA, rB computes rB - rA; ops[1]=lhs, ops[2]=rhs -> lhs - rhs */
            fprintf(out, "\tsubf%s %u, %u, %u\n", dot,
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_NEG:
            fprintf(out, "\tneg%s %u, %u\n", dot,
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_MULLI:
            fprintf(out, "\tmulli %u, %u, %" PRId64 "\n",
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;

        case MI_PPC_ADD:   case MI_PPC_MULLW: case MI_PPC_MULHW: case MI_PPC_MULHWU:
        case MI_PPC_DIVW:  case MI_PPC_DIVWU:
        case MI_PPC_AND:   case MI_PPC_OR:    case MI_PPC_XOR:   case MI_PPC_NOR:
        case MI_PPC_SLW:   case MI_PPC_SRW:   case MI_PPC_SRAW: {
            const char *mn = (ins->op == MI_PPC_ADD)    ? "add"
                           : (ins->op == MI_PPC_MULLW)  ? "mullw"
                           : (ins->op == MI_PPC_MULHW)  ? "mulhw"
                           : (ins->op == MI_PPC_MULHWU) ? "mulhwu"
                           : (ins->op == MI_PPC_DIVW)   ? "divw"
                           : (ins->op == MI_PPC_DIVWU)  ? "divwu"
                           : (ins->op == MI_PPC_AND)    ? (ins->aux_id == 1u ? "andc" : "and")
                           : (ins->op == MI_PPC_OR)     ? "or"
                           : (ins->op == MI_PPC_XOR)    ? "xor"
                           : (ins->op == MI_PPC_NOR)    ? "nor"
                           : (ins->op == MI_PPC_SLW)    ? "slw"
                           : (ins->op == MI_PPC_SRW)    ? "srw" : "sraw";
            fprintf(out, "\t%s%s %u, %u, %u\n", mn, dot,
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg));
            return;
        }

        case MI_PPC_ADDI:
            if (record_dot) {
                fprintf(out, "\taddic. %u, %u, %" PRId64 "\n",
                        gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), ins->ops[2].u.imm);
            } else {
                fprintf(out, "\taddi %u, %u, %" PRId64 "\n",
                        gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), ins->ops[2].u.imm);
            }
            return;

        case MI_PPC_SLWI:
            if (ins->aux_id == 1u) {
                fprintf(out, "\trlwinm%s %u, %u, %" PRId64 ", %u, %u\n", dot,
                        gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                        ins->ops[2].u.imm, (unsigned)ins->aux_width, (unsigned)ins->aux_lane2);
            } else {
                fprintf(out, "\tslwi%s %u, %u, %" PRId64 "\n", dot,
                        gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), ins->ops[2].u.imm);
            }
            return;

        case MI_PPC_ANDI: case MI_PPC_ORI: case MI_PPC_XORI:
        case MI_PPC_SRWI: case MI_PPC_SRAWI: {
            const char *mn = (ins->op == MI_PPC_ANDI)  ? "andi."
                           : (ins->op == MI_PPC_ORI)   ? "ori"
                           : (ins->op == MI_PPC_XORI)  ? "xori"
                           : (ins->op == MI_PPC_SRWI)  ? "srwi" : "srawi";
            const char *sfx = (ins->op == MI_PPC_SRWI || ins->op == MI_PPC_SRAWI) ? dot : "";
            fprintf(out, "\t%s%s %u, %u, %" PRId64 "\n", mn, sfx,
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        }

        case MI_PPC_EXTSB:
            fprintf(out, "\textsb%s %u, %u\n", dot,
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_EXTSH:
            fprintf(out, "\textsh%s %u, %u\n", dot,
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_CMPW:
            fprintf(out, "\tcmpw 0, %u, %u\n", gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_CMPWI:
            fprintf(out, "\tcmpwi 0, %u, %" PRId64 "\n", gp_num(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;

        case MI_PPC_CMPLW:
            fprintf(out, "\tcmplw 0, %u, %u\n", gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_CMPLWI:
            fprintf(out, "\tcmplwi 0, %u, %" PRId64 "\n", gp_num(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;

        case MI_PPC_CROR:
            fprintf(out, "\tcror %u, %u, %u\n",
                    (ins->aux_id >> 16u) & 31u, (ins->aux_id >> 8u) & 31u, ins->aux_id & 31u);
            return;

        case MI_PPC_SETCC: {
            unsigned rd = gp_num(ins->ops[0].u.preg);
            MCond c = ins->ops[1].u.cond;
            unsigned rot = 3u;
            bool inv = false;
            switch (c) {
                case MCOND_LT: case MCOND_CC: case MCOND_MI: rot = 1u; inv = false; break;
                case MCOND_GE: case MCOND_CS: case MCOND_PL: rot = 1u; inv = true;  break;
                case MCOND_GT: case MCOND_HI: rot = 2u; inv = false; break;
                case MCOND_LE: case MCOND_LS: rot = 2u; inv = true;  break;
                case MCOND_EQ:                rot = 3u; inv = false; break;
                case MCOND_NE:                rot = 3u; inv = true;  break;
                case MCOND_VS: case MCOND_P:  rot = 4u; inv = false; break;
                case MCOND_VC: case MCOND_NP: rot = 4u; inv = true;  break;
            }
            fprintf(out, "\tmfcr %u\n", rd);
            fprintf(out, "\trlwinm %u, %u, %u, 31, 31\n", rd, rd, rot);
            if (inv) fprintf(out, "\txori %u, %u, 1\n", rd, rd);
            return;
        }

        case MI_PPC_SYNC:
            switch ((PirMemOrder)ins->aux_id) {
                case PIR_ORDER_NONE:
                case PIR_ORDER_RELAXED:
                    break;
                case PIR_ORDER_ACQUIRE:
                    fputs("\tlwsync\n", out);
                    break;
                case PIR_ORDER_RELEASE:
                case PIR_ORDER_ACQ_REL:
                case PIR_ORDER_SEQ_CST:
                    fputs("\tsync\n", out);
                    break;
            }
            return;

        case MI_PPC_ATOMIC_RMW: {
            unsigned rd  = gp_num(ins->ops[0].u.preg);
            unsigned ptr = gp_num(ins->ops[1].u.preg);
            unsigned val = gp_num(ins->ops[2].u.preg);
            uint32_t seq = ctx->local_seq++;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;

            fputs("\tsync\n", out);
            if (ins->width == 4u) {
                fprintf(out, "%sARM_%u:\n", lp, seq);
                fprintf(out, "\tlwarx %u, 0, %u\n", rd, ptr);
                switch (rop) {
                    case PIR_RMW_ADD:  fprintf(out, "\tadd 11, %u, %u\n", rd, val);  break;
                    case PIR_RMW_SUB:  fprintf(out, "\tsubf 11, %u, %u\n", val, rd); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand 11, %u, %u\n", rd, val);  break;
                    case PIR_RMW_OR:   fprintf(out, "\tor 11, %u, %u\n", rd, val);   break;
                    case PIR_RMW_XOR:  fprintf(out, "\txor 11, %u, %u\n", rd, val);  break;
                    case PIR_RMW_XCHG: fprintf(out, "\tmr 11, %u\n", val);           break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                fprintf(out, "\tstwcx. 11, 0, %u\n", ptr);
                fprintf(out, "\tbne- %sARM_%u\n", lp, seq);
                fputs("\tisync\n", out);
            } else {
                unsigned wmask   = (ins->width == 1u) ? 255u : 65535u;
                unsigned offmask = (ins->width == 1u) ? 3u : 2u;
                fprintf(out, "\trlwinm 11, %u, 0, 0, 29\n", ptr);
                fprintf(out, "\tandi. 12, %u, %u\n", ptr, offmask);
                fprintf(out, "\txori 12, 12, %u\n", offmask);
                fprintf(out, "\tslwi 12, 12, 3\n");
                fprintf(out, "%sARM_%u:\n", lp, seq);
                fprintf(out, "\tlwarx %u, 0, 11\n", rd);
                fprintf(out, "\tsrw 0, %u, 12\n", rd);
                switch (rop) {
                    case PIR_RMW_ADD:  fprintf(out, "\tadd 0, 0, %u\n", val);  break;
                    case PIR_RMW_SUB:  fprintf(out, "\tsubf 0, %u, 0\n", val); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand 0, 0, %u\n", val);  break;
                    case PIR_RMW_OR:   fprintf(out, "\tor 0, 0, %u\n", val);   break;
                    case PIR_RMW_XOR:  fprintf(out, "\txor 0, 0, %u\n", val);  break;
                    case PIR_RMW_XCHG: fprintf(out, "\tmr 0, %u\n", val);      break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                fprintf(out, "\tandi. 0, 0, %u\n", wmask);
                fprintf(out, "\tslw 0, 0, 12\n");
                fprintf(out, "\txor 0, 0, %u\n", rd);
                fprintf(out, "\tsrw 0, 0, 12\n");
                fprintf(out, "\tandi. 0, 0, %u\n", wmask);
                fprintf(out, "\tslw 0, 0, 12\n");
                fprintf(out, "\txor 0, 0, %u\n", rd);
                fprintf(out, "\tstwcx. 0, 0, 11\n");
                fprintf(out, "\tbne- %sARM_%u\n", lp, seq);
                fputs("\tisync\n", out);
                fprintf(out, "\tsrw %u, %u, 12\n", rd, rd);
                fprintf(out, "\tandi. %u, %u, %u\n", rd, rd, wmask);
            }
            return;
        }

        case MI_PPC_ATOMIC_CAS: {
            unsigned r_old = gp_num(ins->ops[0].u.preg);
            unsigned r_ok  = gp_num(ins->ops[1].u.preg);
            unsigned ptr   = gp_num(ins->ops[2].u.preg);
            unsigned exp   = gp_num(ins->ops[3].u.preg);
            unsigned des   = gp_num(ins->ops[4].u.preg);
            uint32_t seq = ctx->local_seq++;

            fputs("\tsync\n", out);
            if (ins->width == 4u) {
                fprintf(out, "%sCAS_%u:\n", lp, seq);
                fprintf(out, "\tlwarx %u, 0, %u\n", r_old, ptr);
                fprintf(out, "\tcmpw 0, %u, %u\n", r_old, exp);
                fprintf(out, "\tbne- %sCASF_%u\n", lp, seq);
                fprintf(out, "\tstwcx. %u, 0, %u\n", des, ptr);
                fprintf(out, "\tbne- %sCAS_%u\n", lp, seq);
                fputs("\tisync\n", out);
                fprintf(out, "\tli %u, 1\n", r_ok);
                fprintf(out, "\tb %sCASD_%u\n", lp, seq);
                fprintf(out, "%sCASF_%u:\n", lp, seq);
                fprintf(out, "\tli %u, 0\n", r_ok);
                fprintf(out, "%sCASD_%u:\n", lp, seq);
            } else {
                unsigned wmask   = (ins->width == 1u) ? 255u : 65535u;
                unsigned offmask = (ins->width == 1u) ? 3u : 2u;
                fprintf(out, "\trlwinm 11, %u, 0, 0, 29\n", ptr);
                fprintf(out, "\tandi. 12, %u, %u\n", ptr, offmask);
                fprintf(out, "\txori 12, 12, %u\n", offmask);
                fprintf(out, "\tslwi 12, 12, 3\n");
                fprintf(out, "%sCAS_%u:\n", lp, seq);
                fprintf(out, "\tlwarx %u, 0, 11\n", r_old);
                fprintf(out, "\tsrw 0, %u, 12\n", r_old);
                fprintf(out, "\tandi. 0, 0, %u\n", wmask);
                fprintf(out, "\tandi. %u, %u, %u\n", r_ok, exp, wmask);
                fprintf(out, "\tcmpw 0, 0, %u\n", r_ok);
                fprintf(out, "\tbne- %sCASF_%u\n", lp, seq);
                fprintf(out, "\txor 0, 0, %u\n", des);
                fprintf(out, "\tandi. 0, 0, %u\n", wmask);
                fprintf(out, "\tslw 0, 0, 12\n");
                fprintf(out, "\txor 0, 0, %u\n", r_old);
                fprintf(out, "\tstwcx. 0, 0, 11\n");
                fprintf(out, "\tbne- %sCAS_%u\n", lp, seq);
                fputs("\tisync\n", out);
                fprintf(out, "\tsrw %u, %u, 12\n", r_old, r_old);
                fprintf(out, "\tandi. %u, %u, %u\n", r_old, r_old, wmask);
                fprintf(out, "\tli %u, 1\n", r_ok);
                fprintf(out, "\tb %sCASD_%u\n", lp, seq);
                fprintf(out, "%sCASF_%u:\n", lp, seq);
                fprintf(out, "\tmr %u, 0\n", r_old);
                fprintf(out, "\tli %u, 0\n", r_ok);
                fprintf(out, "%sCASD_%u:\n", lp, seq);
            }
            return;
        }

        case MI_PPC_FMR:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\tfmr %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            }
            return;

        case MI_PPC_LOAD_IMM_FP: {
            unsigned fd = fp_num(ins->ops[0].u.preg);
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            if (ins->width == 4u) {
                uint32_t cid = pir_const_pool_add(&ctx->cpool, (uint32_t)bits, 4u);
                fprintf(out, "\tlis 12, %sFC%u_%u@ha\n", lp, mf->fn_index, cid);
                fprintf(out, "\tlfs %u, %sFC%u_%u@l(12)\n", fd, lp, mf->fn_index, cid);
            } else {
                uint32_t cid = pir_const_pool_add(&ctx->cpool, bits, 8u);
                fprintf(out, "\tlis 12, %sFC%u_%u@ha\n", lp, mf->fn_index, cid);
                fprintf(out, "\tlfd %u, %sFC%u_%u@l(12)\n", fd, lp, mf->fn_index, cid);
            }
            return;
        }

        case MI_PPC_FADD: case MI_PPC_FSUB: case MI_PPC_FMUL: case MI_PPC_FDIV: {
            const char *mn = (ins->op == MI_PPC_FADD) ? (ins->width == 4u ? "fadds" : "fadd")
                           : (ins->op == MI_PPC_FSUB) ? (ins->width == 4u ? "fsubs" : "fsub")
                           : (ins->op == MI_PPC_FMUL) ? (ins->width == 4u ? "fmuls" : "fmul")
                                                      : (ins->width == 4u ? "fdivs" : "fdiv");
            fprintf(out, "\t%s %u, %u, %u\n", mn,
                    fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg));
            return;
        }

        case MI_PPC_FNEG:
            fprintf(out, "\tfneg %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_FABS:
            fprintf(out, "\tfabs %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_FSQRT:
            fprintf(out, "\t%s %u, %u\n", ins->width == 4u ? "fsqrts" : "fsqrt",
                    fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_FRSP:
            fprintf(out, "\tfrsp %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_FCMPU:
            fprintf(out, "\tfcmpu 0, %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_FCTIWZ:
            fprintf(out, "\tfctiwz %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_B:
            fprintf(out, "\tb %sBB%u_%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_PPC_BC:
            if (ins->aux_id == 1u) {
                emit_bdnz(ctx, mf, redir_blk(ctx, ins->ops[1].u.block_id));
            } else {
                emit_bc(ctx, mf, ins->ops[0].u.cond, redir_blk(ctx, ins->ops[1].u.block_id));
            }
            return;

        case MI_PPC_CALL: {
            char abuf[64];
            ppc32_prepare_op_sym(ctx, ins->ops[0].u.sym.name, abuf, sizeof(abuf));
            if (ins->aux_id == 1u) fputs("\tcrxor 6, 6, 6\n", out);
            else if (ins->aux_id >= 2u) fputs("\tcreqv 6, 6, 6\n", out);
            fputs("\tbl ", out);
            if (abuf[0]) fputs(abuf, out);
            else ppc32_emit_sym(out, target, ins->ops[0].u.sym.name);
            fputc('\n', out);
            return;
        }

        case MI_PPC_CALL_IND:
            fprintf(out, "\tmtctr %u\n", gp_num(ins->ops[0].u.preg));
            if (ins->aux_id == 1u) fputs("\tcrxor 6, 6, 6\n", out);
            else if (ins->aux_id >= 2u) fputs("\tcreqv 6, 6, 6\n", out);
            fputs("\tbctrl\n", out);
            return;

        case MI_PPC_SWITCH_TBL: {
            uint32_t jt_id = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jt_id];
            unsigned rv = gp_num(ins->ops[0].u.preg);
            uint32_t def_b = redir_blk(ctx, ins->ops[2].u.block_id);
            if (jt->min_val == 0) {
                fprintf(out, "\tmr 11, %u\n", rv);
            } else if (jt->min_val >= -32767 && jt->min_val <= 32768) {
                fprintf(out, "\taddi 11, %u, %" PRId64 "\n", rv, -jt->min_val);
            } else {
                emit_li_imm(out, 12u, (int32_t)jt->min_val);
                fprintf(out, "\tsubf 11, 12, %u\n", rv);
            }
            if (jt->num_entries <= 65535u) {
                fprintf(out, "\tcmplwi 0, 11, %u\n", jt->num_entries);
            } else {
                emit_li_imm(out, 12u, (int32_t)jt->num_entries);
                fputs("\tcmplw 0, 11, 12\n", out);
            }
            emit_bc(ctx, mf, MCOND_GE, def_b);
            fprintf(out, "\tlis 12, %sJT%u_%u@ha\n", lp, mf->fn_index, jt_id);
            fprintf(out, "\taddi 12, 12, %sJT%u_%u@l\n", lp, mf->fn_index, jt_id);
            fputs("\tslwi 11, 11, 2\n", out);
            fputs("\tlwzx 11, 12, 11\n", out);
            fputs("\tadd 11, 12, 11\n", out);
            fputs("\tmtctr 11\n", out);
            fputs("\tbctr\n", out);
            return;
        }

        case MI_PPC_RET:
            fputs("\tblr\n", out);
            return;

        case MI_PPC_TRAP:
            fputs("\ttw 31, 0, 0\n", out);
            return;

        default:
            pir_asm_unexpected_op("ppc32", ins->op);
    }
}

static bool ppc32_is_copy_trampoline(const MBlock *blk, uint32_t *out_target) {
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

static uint32_t ppc32_max_inst_words(const MInst *ins) {
    if (ins->op == MI_PPC_ATOMIC_CAS) return 26u;
    if (ins->op == MI_PPC_ATOMIC_RMW) return 24u;
    if (ins->op == MI_PPC_SWITCH_TBL) return 14u;
    if (ins->op == MI_PPC_SETCC || ins->op == MI_PPC_CALL_IND) return 3u;
    if (ins->op == MI_PPC_LI || ins->op == MI_PPC_SYM_ADDR ||
        ins->op == MI_PPC_TLS_ADDR || ins->op == MI_PPC_LOAD_IMM_FP ||
        ins->op == MI_PPC_LD || ins->op == MI_PPC_CALL || ins->op == MI_PPC_BC) {
        return 2u;
    }
    return 1u;
}

static void ppc32_emit_indexed_mem(FILE *out, const MInst *mem, unsigned ra, unsigned rb,
                                   bool force_lha) {
    /* On PowerPC, indexed forms treat rA == 0 as literal 0, so swap if ra == 0. */
    if (ra == 0u) {
        unsigned tmp = ra;
        ra = rb;
        rb = tmp;
    }
    if (mem->op == MI_PPC_LD) {
        unsigned rd = gp_num(mem->ops[0].u.preg);
        if (mem->width == 1u) {
            fprintf(out, "\tlbzx %u, %u, %u\n", rd, ra, rb);
            if (mem->is_signed) fprintf(out, "\textsb %u, %u\n", rd, rd);
        } else if (mem->width == 2u) {
            fprintf(out, "\t%s %u, %u, %u\n",
                    (mem->is_signed || force_lha) ? "lhax" : "lhzx", rd, ra, rb);
        } else {
            fprintf(out, "\tlwzx %u, %u, %u\n", rd, ra, rb);
        }
    } else if (mem->op == MI_PPC_ST) {
        const char *mn = (mem->width == 1u) ? "stbx" : (mem->width == 2u) ? "sthx" : "stwx";
        fprintf(out, "\t%s %u, %u, %u\n", mn, gp_num(mem->ops[0].u.preg), ra, rb);
    } else if (mem->op == MI_PPC_FLD) {
        fprintf(out, "\t%s %u, %u, %u\n", mem->width == 4u ? "lfsx" : "lfdx",
                fp_num(mem->ops[0].u.preg), ra, rb);
    } else {
        fprintf(out, "\t%s %u, %u, %u\n", mem->width == 4u ? "stfsx" : "stfdx",
                fp_num(mem->ops[0].u.preg), ra, rb);
    }
}

static bool ppc32_mask_is_low_ones(int64_t imm, unsigned *out_w) {
    if (imm <= 0 || imm > 65535) return false;
    uint32_t m = (uint32_t)imm;
    if ((m & (m + 1u)) != 0u) return false;
    unsigned w = 0u;
    while (m != 0u) { m >>= 1u; ++w; }
    *out_w = w;
    return w >= 1u && w <= 16u;
}

static bool ppc32_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    PpcAsmCtx *ctx = (PpcAsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    uint32_t nb = mf->blocks.len;

    ctx->cpool.len = 0u;

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += ppc32_max_inst_words(&blk->insts.data[j]);
        }
    }
    /* PowerPC conditional branch displacement is +-32 KiB (+-8192 words); relax above 6000. */
    ctx->need_branch_relax = (total_words > 6000u);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_PPC_B, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    /* Count incoming references (after blk_redir) to identify single-predecessor
     * copy trampolines that can be inlined directly into their sole predecessor. */
    uint32_t *pred_cnt = (uint32_t *)calloc((size_t)nb + 1u, sizeof(uint32_t));
    bool     *is_jt_tgt = (bool *)calloc((size_t)nb + 1u, sizeof(bool));
    bool     *tramp_inlined = (bool *)calloc((size_t)nb + 1u, sizeof(bool));
    if (!pred_cnt || !is_jt_tgt || !tramp_inlined) abort();
    for (uint32_t jid = 0u; jid < mf->jtables.len; ++jid) {
        const MJTable *jt = &mf->jtables.data[jid];
        for (uint32_t e = 0u; e < jt->num_entries; ++e) {
            uint32_t tb = blk_redir[jt->targets[e]];
            if (tb < nb) { is_jt_tgt[tb] = true; pred_cnt[tb] += 2u; }
        }
    }
    if (nb > 0u) pred_cnt[0u] += 1u; /* function entry */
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
    /* Mark single-predecessor copy trampolines that are jumped to by an unconditional `b`
     * at the end of a non-skipped block so we can inline them and skip emitting them. */
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        if (blk->insts.len == 0u) continue;
        const MInst *last = &blk->insts.data[blk->insts.len - 1u];
        if (last->op == MI_PPC_B) {
            uint32_t tb = blk_redir[last->ops[0].u.block_id];
            uint32_t dummy_tgt = 0u;
            if (tb < nb && tb != b && !blk_skip[tb] && !is_jt_tgt[tb] &&
                pred_cnt[tb] == 1u && ppc32_is_copy_trampoline(&mf->blocks.data[tb], &dummy_tgt)) {
                tramp_inlined[tb] = true;
                blk_skip[tb] = true;
            }
        }
    }

    PpcLiveMask *live_in  = (PpcLiveMask *)calloc((size_t)nb + 1u, sizeof(PpcLiveMask));
    PpcLiveMask *live_out = (PpcLiveMask *)calloc((size_t)nb + 1u, sizeof(PpcLiveMask));
    if (!live_in || !live_out) abort();
    ppc32_compute_live_in(mf, live_in, live_out);

    pir_asm_emit_func_prologue(out, mod, target, mf, 2u, "@", NULL);

    PirDwarfLocState dwarf_st;
    memset(&dwarf_st, 0, sizeof(dwarf_st));

    MInst       *buf = NULL;
    PpcLiveMask *la  = NULL;
    uint32_t     cap = 0u;

    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];

        /* Find next emitted block for fallthrough & branch inversion. */
        uint32_t next_blk = nb;
        for (uint32_t k = b + 1u; k < nb; ++k) {
            if (!blk_skip[k]) { next_blk = k; break; }
        }

        if (b > 0u) {
            fprintf(out, "%sBB%u_%u:\n", lp, mf->fn_index, b);
        }

        /* Build working instruction buffer (inlining any chain of single-pred copy trampolines). */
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
                    tblk->insts.data[tblk->insts.len - 1u].op != MI_PPC_B) {
                    break;
                }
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
            if (last_inlined != b && j + 1u == blen) break; /* drop `b tb` */
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_NOP) continue;
            if (ins->op == MI_PPC_MR && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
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
                    if (more && j + 1u == tblk->insts.len) break; /* drop intermediate `b next_tb` */
                    const MInst *ins = &tblk->insts.data[j];
                    if (ins->op == MI_NOP) continue;
                    if (ins->op == MI_PPC_MR && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
                    if (ins->op == MI_PPC_FMR && ins->ops[0].u.preg == ins->ops[1].u.preg) continue;
                    buf[len++] = *ins;
                }
                ++hops;
                cur_tb = next_tb;
            }
        }

        /* Compute per-instruction live_after backwards and eliminate dead pure instructions. */
        PpcLiveMask cur_live = live_out[last_inlined];
        if (len > 0u) {
            /* Iteratively strip dead pure instructions (2 passes catch chains like dead li+add). */
            for (int pass = 0; pass < 2; ++pass) {
                PpcLiveMask lv = cur_live;
                uint32_t dead_cnt = 0u;
                for (uint32_t ji = len; ji > 0u; --ji) {
                    uint32_t j = ji - 1u;
                    if (buf[j].op == MI_PPC_BC) {
                        uint32_t tb = buf[j].ops[1].u.block_id;
                        if (tb < nb) {
                            lv.gp |= live_in[tb].gp;
                            lv.fp |= live_in[tb].fp;
                        }
                    }
                    la[j] = lv;
                    PpcLiveMask iu, id;
                    ppc32_inst_use_def(&buf[j], mf, &iu, &id);
                    if (ppc32_inst_is_pure(&buf[j]) &&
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
                    if (tb < nb) {
                        lv.gp |= live_in[tb].gp;
                        lv.fp |= live_in[tb].fp;
                    }
                }
                la[j] = lv;
                PpcLiveMask iu, id;
                ppc32_inst_use_def(&buf[j], mf, &iu, &id);
                lv.gp = (lv.gp & ~id.gp) | iu.gp;
                lv.fp = (lv.fp & ~id.fp) | iu.fp;
            }
        }

        /* Track CR0 state:
         *   cr0_valid: true if CR0 currently reflects `cmpwi 0, cr0_reg, 0`
         *   cr0_nonneg: true if cr0_reg is guaranteed >= 0 (0..65535 from andi.),
         *               so CR0 ALSO reflects `cmplwi 0, cr0_reg, 0`. */
        bool     cr0_valid  = false;
        bool     cr0_nonneg = false;
        unsigned cr0_reg    = 32u;

        /* Emit block with peephole fusions. */
        for (uint32_t j = 0u; j < len; ++j) {
            const MInst *ins = &buf[j];
            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &dwarf_st, ins->loc_idx);

            /* 1) Branch inversion + fallthrough elision at block tail. */
            if (j + 2u == len && ins->op == MI_PPC_BC && ins->aux_id == 0u &&
                buf[j + 1u].op == MI_PPC_B) {
                uint32_t t1 = redir_blk(ctx, ins->ops[1].u.block_id);
                uint32_t t2 = redir_blk(ctx, buf[j + 1u].ops[0].u.block_id);
                MCond    cc = ins->ops[0].u.cond;
                if (t1 == t2) {
                    if (t1 != next_blk) {
                        fprintf(out, "\tb %sBB%u_%u\n", lp, mf->fn_index, t1);
                    }
                    j += 1u;
                    continue;
                }
                if (t1 == next_blk) {
                    /* Invert condition so hot target t2 is conditional branch, fall through to t1. */
                    emit_bc(ctx, mf, pir_asm_invert_cond(cc), t2);
                    j += 1u;
                    continue;
                }
                if (t2 == next_blk) {
                    emit_bc(ctx, mf, cc, t1);
                    j += 1u;
                    continue;
                }
                if (t2 <= b && (t1 > b || t2 == b)) {
                    /* Loop backedge inversion: take conditional branch directly back to loop header! */
                    emit_bc(ctx, mf, pir_asm_invert_cond(cc), t2);
                    fprintf(out, "\tb %sBB%u_%u\n", lp, mf->fn_index, t1);
                    j += 1u;
                    continue;
                }
            }
            if (j + 1u == len && ins->op == MI_PPC_B) {
                uint32_t t1 = redir_blk(ctx, ins->ops[0].u.block_id);
                if (t1 == next_blk) continue; /* fallthrough elision */
            }

            /* 2) Redundant cmpwi/cmplwi against 0 after andi. or record-form op. */
            if (cr0_valid &&
                ((ins->op == MI_PPC_CMPWI && ins->ops[1].u.imm == 0 &&
                  gp_num(ins->ops[0].u.preg) == cr0_reg) ||
                 (cr0_nonneg && ins->op == MI_PPC_CMPLWI && ins->ops[1].u.imm == 0 &&
                  gp_num(ins->ops[0].u.preg) == cr0_reg))) {
                continue;
            }

            /* 3) rle_decode post-increment peephole:
             *   andi. t, s, 65535
             *   addi  t, t, 1
             *   mr    s, t
             *   addi  t, t, -1
             *   andi. t, t, 65535
             * ==>
             *   andi. t, s, 65535
             *   addi  s, t, 1
             * (Preserves exact values of both s and t, and leaves CR0 set for t!) */
            if (j + 4u < len &&
                ins->op == MI_PPC_ANDI && ins->ops[2].u.imm == 65535 &&
                buf[j + 1u].op == MI_PPC_ADDI && buf[j + 1u].ops[2].u.imm == 1 &&
                buf[j + 2u].op == MI_PPC_MR &&
                buf[j + 3u].op == MI_PPC_ADDI && buf[j + 3u].ops[2].u.imm == -1 &&
                buf[j + 4u].op == MI_PPC_ANDI && buf[j + 4u].ops[2].u.imm == 65535) {
                unsigned t = gp_num(ins->ops[0].u.preg);
                unsigned s = gp_num(ins->ops[1].u.preg);
                if (t != s && t != 0u &&
                    gp_num(buf[j + 1u].ops[0].u.preg) == t &&
                    gp_num(buf[j + 1u].ops[1].u.preg) == t &&
                    gp_num(buf[j + 2u].ops[0].u.preg) == s &&
                    gp_num(buf[j + 2u].ops[1].u.preg) == t &&
                    gp_num(buf[j + 3u].ops[0].u.preg) == t &&
                    gp_num(buf[j + 3u].ops[1].u.preg) == t &&
                    gp_num(buf[j + 4u].ops[0].u.preg) == t &&
                    gp_num(buf[j + 4u].ops[1].u.preg) == t) {
                    fprintf(out, "\tandi. %u, %u, 65535\n", t, s);
                    fprintf(out, "\taddi %u, %u, 1\n", s, t);
                    cr0_valid = true;
                    cr0_nonneg = true;
                    cr0_reg = t;
                    j += 4u;
                    continue;
                }
            }
            /* 3b) 4-insn post-inc peephole (when leading andi. was already elided):
             *   addi t, s, 1; mr s, t; addi t, t, -1; andi. t, t, 65535 (t != s)
             * ==>
             *   andi. t, s, 65535; addi s, s, 1
             * (Preserves all 32 bits of s while masking t to 16 bits and setting CR0!) */
            if (j + 3u < len &&
                ins->op == MI_PPC_ADDI && ins->ops[2].u.imm == 1 &&
                buf[j + 1u].op == MI_PPC_MR &&
                buf[j + 2u].op == MI_PPC_ADDI && buf[j + 2u].ops[2].u.imm == -1 &&
                buf[j + 3u].op == MI_PPC_ANDI && buf[j + 3u].ops[2].u.imm == 65535) {
                unsigned t = gp_num(ins->ops[0].u.preg);
                unsigned s = gp_num(ins->ops[1].u.preg);
                if (t != s && s != 0u && t != 0u &&
                    gp_num(buf[j + 1u].ops[0].u.preg) == s &&
                    gp_num(buf[j + 1u].ops[1].u.preg) == t &&
                    gp_num(buf[j + 2u].ops[0].u.preg) == t &&
                    gp_num(buf[j + 2u].ops[1].u.preg) == t &&
                    gp_num(buf[j + 3u].ops[0].u.preg) == t &&
                    gp_num(buf[j + 3u].ops[1].u.preg) == t) {
                    fprintf(out, "\tandi. %u, %u, 65535\n", t, s);
                    fprintf(out, "\taddi %u, %u, 1\n", s, s);
                    cr0_valid = true;
                    cr0_nonneg = true;
                    cr0_reg = t;
                    j += 3u;
                    continue;
                }
            }

            /* 4) `li r, 32768..65535; extsh d, r` (r dead or d==r) -> `li d, (int16_t)v`. */
            if (j + 1u < len && ins->op == MI_PPC_LI &&
                ins->ops[1].u.imm >= 32768 && ins->ops[1].u.imm <= 65535 &&
                buf[j + 1u].op == MI_PPC_EXTSH) {
                unsigned r = gp_num(ins->ops[0].u.preg);
                unsigned d = gp_num(buf[j + 1u].ops[0].u.preg);
                unsigned s = gp_num(buf[j + 1u].ops[1].u.preg);
                if (s == r && (d == r || (la[j + 1u].gp & (1u << r)) == 0u)) {
                    int16_t sv = (int16_t)(uint16_t)ins->ops[1].u.imm;
                    fprintf(out, "\tli %u, %d\n", d, (int)sv);
                    if (cr0_valid && cr0_reg == d) cr0_valid = false;
                    j += 1u;
                    continue;
                }
            }

            /* 5) `andi. r, s, (1<<w)-1; slwi d, r, sh` -> `rlwinm d, s, sh, 32-w-sh, 31-sh`. */
            if (j + 1u < len && ins->op == MI_PPC_ANDI &&
                buf[j + 1u].op == MI_PPC_SLWI && buf[j + 1u].aux_id == 0u) {
                unsigned w = 0u;
                unsigned r = gp_num(ins->ops[0].u.preg);
                unsigned s = gp_num(ins->ops[1].u.preg);
                unsigned d = gp_num(buf[j + 1u].ops[0].u.preg);
                unsigned s2 = gp_num(buf[j + 1u].ops[1].u.preg);
                int64_t  sh = buf[j + 1u].ops[2].u.imm;
                if (s2 == r && ppc32_mask_is_low_ones(ins->ops[2].u.imm, &w) &&
                    sh >= 1 && sh <= 31 && (unsigned)sh + w <= 32u &&
                    (d == r || (la[j + 1u].gp & (1u << r)) == 0u) &&
                    !ppc32_cr0_live_after(buf, len, j + 1u)) {
                    unsigned mb = 32u - w - (unsigned)sh;
                    unsigned me = 31u - (unsigned)sh;
                    fprintf(out, "\trlwinm %u, %u, %u, %u, %u\n", d, s, (unsigned)sh, mb, me);
                    if (cr0_valid && cr0_reg == d) cr0_valid = false;
                    j += 1u;
                    continue;
                }
            }

            /* 6) Indexed load/store fusion: `add t, a, b` + `ld/st/fld/fst r, 0(t)`
             *    (plus optional `extsh d, r` after unsigned `lhz` -> `lhax`!). */
            if (j + 1u < len && ins->op == MI_PPC_ADD) {
                unsigned t = gp_num(ins->ops[0].u.preg);
                unsigned a = gp_num(ins->ops[1].u.preg);
                unsigned breg = gp_num(ins->ops[2].u.preg);
                const MInst *mem = &buf[j + 1u];
                if (t != 1u && (a != 0u || breg != 0u) &&
                    (mem->op == MI_PPC_LD || mem->op == MI_PPC_ST ||
                     mem->op == MI_PPC_FLD || mem->op == MI_PPC_FST) &&
                    mem->aux_id == 0u && mem->ops[2].u.imm == 0 &&
                    gp_num(mem->ops[1].u.preg) == t) {
                    bool t_dead = (la[j + 1u].gp & (1u << t)) == 0u;
                    bool ok = false;
                    if (mem->op == MI_PPC_LD) {
                        ok = t_dead || gp_num(mem->ops[0].u.preg) == t;
                    } else if (mem->op == MI_PPC_ST) {
                        ok = t_dead && gp_num(mem->ops[0].u.preg) != t;
                    } else {
                        ok = t_dead;
                    }
                    if (ok) {
                        /* Check for `add; lhz r, 0(t); extsh d, r` -> `lhax d, a, b`. */
                        if (j + 2u < len && mem->op == MI_PPC_LD &&
                            mem->width == 2u && !mem->is_signed &&
                            buf[j + 2u].op == MI_PPC_EXTSH &&
                            gp_num(buf[j + 2u].ops[1].u.preg) == gp_num(mem->ops[0].u.preg)) {
                            unsigned lr = gp_num(mem->ops[0].u.preg);
                            unsigned ed = gp_num(buf[j + 2u].ops[0].u.preg);
                            if (ed == lr || (la[j + 2u].gp & (1u << lr)) == 0u) {
                                MInst lha_m = *mem;
                                lha_m.ops[0].u.preg = buf[j + 2u].ops[0].u.preg;
                                ppc32_emit_indexed_mem(out, &lha_m, a, breg, true);
                                if (cr0_valid && cr0_reg == ed) cr0_valid = false;
                                j += 2u;
                                continue;
                            }
                        }
                        ppc32_emit_indexed_mem(out, mem, a, breg, false);
                        if (mem->op == MI_PPC_LD && cr0_valid &&
                            cr0_reg == gp_num(mem->ops[0].u.preg)) {
                            cr0_valid = false;
                        }
                        j += 1u;
                        continue;
                    }
                }
            }

            /* 7) `lhz r, d(b); extsh dst, r` (r dead or dst == r) -> `lha dst, d(b)`. */
            if (j + 1u < len && ins->op == MI_PPC_LD && ins->width == 2u && !ins->is_signed &&
                buf[j + 1u].op == MI_PPC_EXTSH) {
                unsigned r = gp_num(ins->ops[0].u.preg);
                unsigned d = gp_num(buf[j + 1u].ops[0].u.preg);
                unsigned s = gp_num(buf[j + 1u].ops[1].u.preg);
                unsigned base_r = gp_num(ins->ops[1].u.preg);
                if (s == r && (d == r || (la[j + 1u].gp & (1u << r)) == 0u) &&
                    !(ins->aux_id == 2u && d == base_r)) {
                    MInst lha_m = *ins;
                    lha_m.ops[0].u.preg = buf[j + 1u].ops[0].u.preg;
                    lha_m.is_signed = true;
                    emit_inst_rec(ctx, mf, &lha_m, false);
                    if (cr0_valid && (cr0_reg == d || (ins->aux_id == 2u && cr0_reg == base_r))) {
                        cr0_valid = false;
                    }
                    j += 1u;
                    continue;
                }
            }

            /* 8) Record-form ALU + `cmpwi 0, rd, 0` elision! */
            {
                unsigned rd = 32u;
                if (j + 1u < len && ppc32_can_record_form(ins, &rd) &&
                    buf[j + 1u].op == MI_PPC_CMPWI && buf[j + 1u].ops[1].u.imm == 0 &&
                    gp_num(buf[j + 1u].ops[0].u.preg) == rd) {
                    emit_inst_rec(ctx, mf, ins, true);
                    cr0_valid = true;
                    cr0_nonneg = false;
                    cr0_reg = rd;
                    j += 1u;
                    continue;
                }
            }

            /* Default emission. */
            emit_inst_rec(ctx, mf, ins, false);

            /* Update CR0 tracking. */
            if (ins->op == MI_PPC_ANDI) {
                cr0_valid  = true;
                cr0_nonneg = true;
                cr0_reg    = gp_num(ins->ops[0].u.preg);
            } else if (ins->op == MI_PPC_CMPWI && ins->ops[1].u.imm == 0) {
                cr0_valid  = true;
                cr0_nonneg = false;
                cr0_reg    = gp_num(ins->ops[0].u.preg);
            } else if (ppc32_inst_writes_cr0(ins)) {
                cr0_valid = false;
            } else if (cr0_valid) {
                PpcLiveMask iu, id;
                ppc32_inst_use_def(ins, mf, &iu, &id);
                if ((id.gp & (1u << cr0_reg)) != 0u) {
                    cr0_valid = false;
                }
            }
        }
    }

    free(buf);
    free(la);
    free(live_in);
    free(live_out);
    free(pred_cnt);
    free(is_jt_tgt);
    free(tramp_inlined);

    pir_asm_emit_jtables(out, target, mf, blk_redir);
    pir_asm_emit_func_epilogue(out, mod, target, mf, NULL);
    pir_asm_emit_const_pool(out, target, mf->fn_index, &ctx->cpool, "FC", ".quad");
    pir_const_pool_free(&ctx->cpool);

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_ppc32_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    PpcAsmCtx *ctx = (PpcAsmCtx *)calloc(1u, sizeof(PpcAsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, NULL, ppc32_emit_function);
    ctx->base.header_emit_text_sec = true;
}
