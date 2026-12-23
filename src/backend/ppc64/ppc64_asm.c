/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * PowerPC 64-bit LE/BE (ELFv2 / POWER8) GAS/LLVM-MC Assembly Emitter (ELF).
 */

#include "backend/backend.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/asm_common.h"
#include "backend/isel_common.h"
#include "backend/ppc32/ppc32_common.h"

typedef struct {
    PirAsmBaseCtx   base;
    uint32_t        local_seq;
    const uint32_t *blk_redir;
    bool            need_branch_relax;
    PirConstPool    cpool;
} Ppc64AsmCtx;

static uint32_t redir_blk(const Ppc64AsmCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static unsigned gp_num(MPReg p) { return (unsigned)ppc32_gp_num(p); }
static unsigned fp_num(MPReg p) { return (unsigned)ppc32_fp_num(p); }

static void ppc64_emit_sym(FILE *out, const PirTargetSpec *target, const char *name) {
    pir_asm_emit_sym(out, target, name, NULL, NULL);
}

static void ppc64_prepare_op_sym(Ppc64AsmCtx *ctx, const char *name, char *alias_buf, size_t alias_sz) {
    pir_asm_ppc_prepare_op_sym(ctx->base.out, ctx->base.target, name, "P6S",
                               &ctx->local_seq, alias_buf, alias_sz);
}

static void emit_li64(FILE *out, unsigned rd, int64_t v) {
    if (v >= -32768 && v <= 32767) {
        fprintf(out, "\tli %u, %d\n", rd, (int)v);
        return;
    }
    if (v >= -2147483648LL && v <= 2147483647LL) {
        uint32_t u = (uint32_t)(int32_t)v;
        int16_t hi = (int16_t)(u >> 16u);
        uint32_t lo = u & 0xFFFFu;
        fprintf(out, "\tlis %u, %d\n", rd, (int)hi);
        if (lo != 0u) fprintf(out, "\tori %u, %u, %u\n", rd, rd, (unsigned)lo);
        return;
    }
    uint64_t u = (uint64_t)v;
    int16_t  w3 = (int16_t)((u >> 48u) & 0xFFFFu);
    uint32_t w2 = (uint32_t)((u >> 32u) & 0xFFFFu);
    uint32_t w1 = (uint32_t)((u >> 16u) & 0xFFFFu);
    uint32_t w0 = (uint32_t)(u & 0xFFFFu);
    if (w3 == 0 && w2 == 0) {
        fprintf(out, "\tli %u, 0\n", rd);
        if (w1 != 0u) fprintf(out, "\toris %u, %u, %u\n", rd, rd, (unsigned)w1);
        if (w0 != 0u) fprintf(out, "\tori %u, %u, %u\n", rd, rd, (unsigned)w0);
        return;
    }
    if (w3 == 0 && w2 < 32768u) {
        fprintf(out, "\tli %u, %u\n", rd, (unsigned)w2);
    } else if (w3 == -1 && w2 >= 32768u) {
        fprintf(out, "\tli %u, %d\n", rd, (int)(int16_t)w2);
    } else {
        fprintf(out, "\tlis %u, %d\n", rd, (int)w3);
        if (w2 != 0u) fprintf(out, "\tori %u, %u, %u\n", rd, rd, (unsigned)w2);
    }
    fprintf(out, "\tsldi %u, %u, 32\n", rd, rd);
    if (w1 != 0u) fprintf(out, "\toris %u, %u, %u\n", rd, rd, (unsigned)w1);
    if (w0 != 0u) fprintf(out, "\tori %u, %u, %u\n", rd, rd, (unsigned)w0);
}

static void emit_bc(Ppc64AsmCtx *ctx, const MFunc *mf, MCond c, uint32_t dst_blk) {
    pir_asm_ppc_emit_bc(ctx->base.out, ctx->base.target, mf->fn_index,
                        c, dst_blk, ctx->need_branch_relax, &ctx->local_seq);
}

static void emit_inst(void *vctx, const MFunc *mf, const MInst *ins) {
    Ppc64AsmCtx *ctx = (Ppc64AsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    const PpcAlu3Desc *alu = ppc_lookup_alu3(ins);
    if (alu) {
        fprintf(out, "\t%s %u, %u, %u\n", ins->width == 8u ? alu->mn64 : alu->mn32,
                gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg));
        return;
    }

    const PpcFpBinDesc *fpb = ppc_lookup_fp_bin(ins->op);
    if (fpb) {
        fprintf(out, "\t%s %u, %u, %u\n", ins->width == 4u ? fpb->mn_s : fpb->mn_d,
                fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg));
        return;
    }

    const Ppc64VecOpDesc *vx3 = ppc64_lookup_vec_vx3(ins->op, pir_isel_vec_arr_elem_bytes(ins->arr));
    if (vx3) {
        fprintf(out, "\t%s %u, %u, %u\n", vx3->mn,
                fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg));
        return;
    }

    const Ppc64VecFpDesc *vfp = ppc64_lookup_vec_fp(ins->op, ins->arr == MARR_2D);
    if (vfp) {
        if (vfp->is_xx2) {
            fprintf(out, "\t%s %u, %u\n", vfp->mn,
                    32u + fp_num(ins->ops[0].u.preg), 32u + fp_num(ins->ops[1].u.preg));
        } else {
            fprintf(out, "\t%s %u, %u, %u\n", vfp->mn,
                    32u + fp_num(ins->ops[0].u.preg), 32u + fp_num(ins->ops[1].u.preg),
                    32u + fp_num(ins->ops[2].u.preg));
        }
        return;
    }

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_PPC_LI:
            emit_li64(out, gp_num(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;

        case MI_PPC_MR:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\tmr %u, %u\n", gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            }
            return;

        case MI_PPC_MOV_SP:
            if (ins->aux_id == 0u) fprintf(out, "\tmr %u, 1\n", gp_num(ins->ops[0].u.preg));
            else fprintf(out, "\tmr 1, %u\n", gp_num(ins->ops[0].u.preg));
            return;

        case MI_PPC_MFLR:
            fprintf(out, "\tmflr %u\n", gp_num(ins->ops[0].u.preg));
            return;

        case MI_PPC_MTLR:
            fprintf(out, "\tmtlr %u\n", gp_num(ins->ops[0].u.preg));
            return;

        case MI_PPC_STWU:
            fprintf(out, "\tstdu 1, %" PRId64 "(1)\n", ins->ops[0].u.imm);
            return;

        case MI_PPC_SYM_ADDR:
        case MI_PPC_TLS_ADDR: {
            unsigned rd = gp_num(ins->ops[0].u.preg);
            bool use_tprel = (ins->op == MI_PPC_TLS_ADDR && target->os != PIR_OS_BAREMETAL);
            char abuf[64];
            ppc64_prepare_op_sym(ctx, ins->ops[1].u.sym.name, abuf, sizeof(abuf));
            fprintf(out, "\taddis %u, %u, ", rd, use_tprel ? 13u : 2u);
            if (abuf[0]) fputs(abuf, out);
            else ppc64_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs(use_tprel ? "@tprel@ha\n" : "@toc@ha\n", out);
            fprintf(out, "\taddi %u, %u, ", rd, rd);
            if (abuf[0]) fputs(abuf, out);
            else ppc64_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs(use_tprel ? "@tprel@l\n" : "@toc@l\n", out);
            return;
        }

        case MI_PPC_LD: {
            unsigned rd = gp_num(ins->ops[0].u.preg);
            unsigned ra = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_PREG) {
                unsigned rb = gp_num(ins->ops[2].u.preg);
                if (ins->width == 1u) {
                    fprintf(out, "\tlbzx %u, %u, %u\n", rd, ra, rb);
                    if (ins->is_signed) fprintf(out, "\textsb %u, %u\n", rd, rd);
                } else if (ins->width == 2u) {
                    fprintf(out, "\t%s %u, %u, %u\n", ins->is_signed ? "lhax" : "lhzx", rd, ra, rb);
                } else if (ins->width == 4u) {
                    fprintf(out, "\t%s %u, %u, %u\n", ins->is_signed ? "lwax" : "lwzx", rd, ra, rb);
                } else {
                    fprintf(out, "\tldx %u, %u, %u\n", rd, ra, rb);
                }
                return;
            }
            int64_t d = ins->ops[2].u.imm;
            if (ins->width == 1u) {
                fprintf(out, "\tlbz %u, %" PRId64 "(%u)\n", rd, d, ra);
                if (ins->is_signed) fprintf(out, "\textsb %u, %u\n", rd, rd);
            } else if (ins->width == 2u) {
                fprintf(out, "\t%s %u, %" PRId64 "(%u)\n", ins->is_signed ? "lha" : "lhz", rd, d, ra);
            } else if (ins->width == 4u) {
                if (ins->is_signed && (d & 3) == 0) {
                    fprintf(out, "\tlwa %u, %" PRId64 "(%u)\n", rd, d, ra);
                } else {
                    fprintf(out, "\tlwz %u, %" PRId64 "(%u)\n", rd, d, ra);
                    if (ins->is_signed) fprintf(out, "\textsw %u, %u\n", rd, rd);
                }
            } else {
                fprintf(out, "\tld %u, %" PRId64 "(%u)\n", rd, d, ra);
            }
            return;
        }

        case MI_PPC_ST: {
            const char *mn = (ins->width == 1u) ? "stb" : (ins->width == 2u) ? "sth"
                           : (ins->width == 4u) ? "stw" : "std";
            if (ins->ops[2].kind == MOP_PREG) {
                fprintf(out, "\t%sx %u, %u, %u\n", mn,
                        gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg));
                return;
            }
            fprintf(out, "\t%s %u, %" PRId64 "(%u)\n", mn,
                    gp_num(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_num(ins->ops[1].u.preg));
            return;
        }

        case MI_PPC_FLD:
        case MI_PPC_FST: {
            const char *mn = (ins->op == MI_PPC_FLD)
                           ? (ins->width == 4u ? "lfs" : "lfd")
                           : (ins->width == 4u ? "stfs" : "stfd");
            if (ins->ops[2].kind == MOP_PREG) {
                fprintf(out, "\t%sx %u, %u, %u\n", mn,
                        fp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg));
                return;
            }
            fprintf(out, "\t%s %u, %" PRId64 "(%u)\n", mn,
                    fp_num(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_num(ins->ops[1].u.preg));
            return;
        }

        case MI_PPC_SUB:
            fprintf(out, "\tsubf %u, %u, %u\n",
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[2].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_NEG:
            fprintf(out, "\tneg %u, %u\n", gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_MULLI:
            fprintf(out, "\tmulli %u, %u, %" PRId64 "\n",
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;

        case MI_PPC_SLW:
            /* aux_id == 1: rotate-left (regular slw/sld handled by ppc_lookup_alu3) */
            if (ins->width == 8u) {
                fprintf(out, "\trldcl %u, %u, %u, 0\n",
                        gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg));
            } else {
                fprintf(out, "\trlwnm %u, %u, %u, 0, 31\n",
                        gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg));
            }
            return;

        case MI_PPC_ADDI: case MI_PPC_ANDI: case MI_PPC_ORI: case MI_PPC_XORI:
        case MI_PPC_SLWI: case MI_PPC_SRWI: case MI_PPC_SRAWI: {
            bool w64 = (ins->width == 8u);
            if (ins->op == MI_PPC_SRWI && ins->aux_id == 1u) {
                if (w64) {
                    fprintf(out, "\trldicl %u, %u, %" PRId64 ", 0\n",
                            gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), ins->ops[2].u.imm);
                } else {
                    fprintf(out, "\trlwinm %u, %u, %" PRId64 ", 0, 31\n",
                            gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), ins->ops[2].u.imm);
                }
                return;
            }
            const char *mn = (ins->op == MI_PPC_ADDI)  ? "addi"
                           : (ins->op == MI_PPC_ANDI)  ? "andi."
                           : (ins->op == MI_PPC_ORI)   ? "ori"
                           : (ins->op == MI_PPC_XORI)  ? "xori"
                           : (ins->op == MI_PPC_SLWI)  ? (w64 ? "sldi"  : "slwi")
                           : (ins->op == MI_PPC_SRWI)  ? (w64 ? "srdi"  : "srwi")
                                                       : (w64 ? "sradi" : "srawi");
            fprintf(out, "\t%s %u, %u, %" PRId64 "\n", mn,
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        }

        case MI_PPC_EXTSB:
            if (ins->aux_id == 1u) {
                fprintf(out, "\tclrldi %u, %u, 32\n",
                        gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\textsb %u, %u\n",
                        gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            }
            return;

        case MI_PPC_EXTSH:
            fprintf(out, "\t%s %u, %u\n", ins->width == 8u ? "extsw" : "extsh",
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_CMPW:
        case MI_PPC_CMPLW: {
            const char *mn = (ins->op == MI_PPC_CMPW)
                           ? (ins->width == 8u ? "cmpd" : "cmpw")
                           : (ins->width == 8u ? "cmpld" : "cmplw");
            fprintf(out, "\t%s 0, %u, %u\n", mn,
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;
        }

        case MI_PPC_CMPWI:
        case MI_PPC_CMPLWI: {
            const char *mn = (ins->op == MI_PPC_CMPWI)
                           ? (ins->width == 8u ? "cmpdi" : "cmpwi")
                           : (ins->width == 8u ? "cmpldi" : "cmplwi");
            fprintf(out, "\t%s 0, %u, %" PRId64 "\n", mn,
                    gp_num(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;
        }

        case MI_PPC_CROR:
            fprintf(out, "\tcror %u, %u, %u\n",
                    (ins->aux_id >> 16u) & 31u, (ins->aux_id >> 8u) & 31u, ins->aux_id & 31u);
            return;

        case MI_PPC_ISEL:
            fprintf(out, "\tisel %u, %u, %u, %u\n",
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                    gp_num(ins->ops[2].u.preg), ins->aux_id & 31u);
            return;

        case MI_PPC_SETCC: {
            unsigned rd = gp_num(ins->ops[0].u.preg);
            uint32_t rot = 3u;
            bool inv = false;
            ppc_setcc_rot_inv(ins->ops[1].u.cond, &rot, &inv);
            fprintf(out, "\tmfcr %u\n", rd);
            fprintf(out, "\trlwinm %u, %u, %u, 31, 31\n", rd, rd, (unsigned)rot);
            if (inv) fprintf(out, "\txori %u, %u, 1\n", rd, rd);
            return;
        }

        case MI_PPC_SYNC:
            switch ((PirMemOrder)ins->aux_id) {
                case PIR_ORDER_NONE:
                case PIR_ORDER_RELAXED: break;
                case PIR_ORDER_ACQUIRE: fputs("\tlwsync\n", out); break;
                case PIR_ORDER_RELEASE:
                case PIR_ORDER_ACQ_REL:
                case PIR_ORDER_SEQ_CST: fputs("\tsync\n", out); break;
            }
            return;

        case MI_PPC_ATOMIC_RMW: {
            unsigned rd  = gp_num(ins->ops[0].u.preg);
            unsigned ptr = gp_num(ins->ops[1].u.preg);
            unsigned val = gp_num(ins->ops[2].u.preg);
            uint32_t seq = ctx->local_seq++;
            PirRmwOp rop = (PirRmwOp)ins->aux_id;

            fputs("\tsync\n", out);
            if (ins->width == 8u || ins->width == 4u) {
                fprintf(out, "%sARM_%u:\n", lp, seq);
                fprintf(out, "\t%s %u, 0, %u\n", (ins->width == 8u) ? "ldarx" : "lwarx", rd, ptr);
                ppc_emit_rmw_alu_asm(out, rop, 0u, rd, val);
                fprintf(out, "\t%s 0, 0, %u\n", (ins->width == 8u) ? "stdcx." : "stwcx.", ptr);
                fprintf(out, "\tbne- %sARM_%u\n", lp, seq);
                fputs("\tisync\n", out);
            } else {
                unsigned wmask   = (ins->width == 1u) ? 255u : 65535u;
                unsigned offmask = (ins->width == 1u) ? 3u : 2u;
                fprintf(out, "\tmr 0, %u\n", ptr);
                fputs("\tclrrdi 11, 0, 2\n", out);
                fprintf(out, "\tandi. 12, 0, %u\n", offmask);
                if (target->is_big_endian) fprintf(out, "\txori 12, 12, %u\n", offmask);
                fputs("\tslwi 12, 12, 3\n", out);
                fprintf(out, "%sARM_%u:\n", lp, seq);
                fprintf(out, "\tlwarx %u, 0, 11\n", rd);
                fprintf(out, "\tsrw 0, %u, 12\n", rd);
                ppc_emit_rmw_alu_asm(out, rop, 0u, 0u, val);
                fprintf(out, "\tandi. 0, 0, %u\n", wmask);
                fputs("\tslw 0, 0, 12\n", out);
                fprintf(out, "\txor 0, 0, %u\n", rd);
                fputs("\tsrw 0, 0, 12\n", out);
                fprintf(out, "\tandi. 0, 0, %u\n", wmask);
                fputs("\tslw 0, 0, 12\n", out);
                fprintf(out, "\txor 0, 0, %u\n", rd);
                fputs("\tstwcx. 0, 0, 11\n", out);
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
            if (ins->width == 8u || ins->width == 4u) {
                fprintf(out, "%sCAS_%u:\n", lp, seq);
                fprintf(out, "\t%s %u, 0, %u\n", (ins->width == 8u) ? "ldarx" : "lwarx", r_old, ptr);
                fprintf(out, "\t%s 0, %u, %u\n", (ins->width == 8u) ? "cmpd" : "cmpw", r_old, exp);
                fprintf(out, "\tbne- %sCASF_%u\n", lp, seq);
                fprintf(out, "\t%s %u, 0, %u\n", (ins->width == 8u) ? "stdcx." : "stwcx.", des, ptr);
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
                fprintf(out, "\tmr 0, %u\n", ptr);
                fputs("\tclrrdi 11, 0, 2\n", out);
                fprintf(out, "\tandi. 12, 0, %u\n", offmask);
                if (target->is_big_endian) fprintf(out, "\txori 12, 12, %u\n", offmask);
                fputs("\tslwi 12, 12, 3\n", out);
                fprintf(out, "%sCAS_%u:\n", lp, seq);
                fprintf(out, "\tlwarx %u, 0, 11\n", r_old);
                fprintf(out, "\tsrw 0, %u, 12\n", r_old);
                fprintf(out, "\tandi. 0, 0, %u\n", wmask);
                fprintf(out, "\tandi. %u, %u, %u\n", r_ok, exp, wmask);
                fprintf(out, "\tcmpw 0, 0, %u\n", r_ok);
                fprintf(out, "\tbne- %sCASF_%u\n", lp, seq);
                fprintf(out, "\txor 0, 0, %u\n", des);
                fprintf(out, "\tandi. 0, 0, %u\n", wmask);
                fputs("\tslw 0, 0, 12\n", out);
                fprintf(out, "\txor 0, 0, %u\n", r_old);
                fputs("\tstwcx. 0, 0, 11\n", out);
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
                if (ins->width == 16u) {
                    fprintf(out, "\tvor %u, %u, %u\n",
                            fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[1].u.preg));
                } else {
                    fprintf(out, "\tfmr %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
                }
            }
            return;

        case MI_PPC_LOAD_IMM_FP: {
            unsigned fd = fp_num(ins->ops[0].u.preg);
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            uint32_t cid = pir_const_pool_add(&ctx->cpool,
                                              (ins->width == 4u) ? (uint32_t)bits : bits,
                                              (ins->width == 4u) ? 4u : 8u);
            fprintf(out, "\taddis 12, 2, %sFC%u_%u@toc@ha\n", lp, mf->fn_index, cid);
            fprintf(out, "\t%s %u, %sFC%u_%u@toc@l(12)\n",
                    (ins->width == 4u) ? "lfs" : "lfd", fd, lp, mf->fn_index, cid);
            return;
        }

        case MI_T2_FMADD: {
            const PpcFmaddDesc *fd = ppc_lookup_fmadd(ins->aux_id);
            fprintf(out, "\t%s %u, %u, %u, %u\n", ins->width == 4u ? fd->mn_s : fd->mn_d,
                    fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg),
                    fp_num(ins->ops[2].u.preg), fp_num(ins->ops[3].u.preg));
            return;
        }

        case MI_T2_BITOP: {
            bool w64 = (ins->width == 8u);
            const char *mn = (ins->aux_id == 4u) ? (w64 ? "popcntd" : "popcntw")
                                                 : (w64 ? "cntlzd"  : "cntlzw");
            fprintf(out, "\t%s %u, %u\n", mn, gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;
        }

        case MI_PPC_FNEG:
        case MI_PPC_FABS:
        case MI_PPC_FSQRT:
        case MI_PPC_FRSP: {
            const char *mn = (ins->op == MI_PPC_FNEG)  ? "fneg"
                           : (ins->op == MI_PPC_FABS)  ? "fabs"
                           : (ins->op == MI_PPC_FSQRT) ? (ins->width == 4u ? "fsqrts" : "fsqrt")
                                                       : "frsp";
            fprintf(out, "\t%s %u, %u\n", mn, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;
        }

        case MI_PPC_FCMPU:
            fprintf(out, "\tfcmpu 0, %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_FCTIWZ: {
            const PpcFctiwzDesc *fd = ppc64_lookup_fctiwz(ins->aux_id);
            unsigned d = (fd->reg_mode == 2u) ? gp_num(ins->ops[0].u.preg) : fp_num(ins->ops[0].u.preg);
            unsigned s = (fd->reg_mode == 1u) ? gp_num(ins->ops[1].u.preg) : fp_num(ins->ops[1].u.preg);
            fprintf(out, "\t%s %u, %u\n", fd->mnem, d, s);
            return;
        }

        case MI_PPC_B:
            fprintf(out, "\tb %sBB%u_%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_PPC_BC:
            emit_bc(ctx, mf, ins->ops[0].u.cond, redir_blk(ctx, ins->ops[1].u.block_id));
            return;

        case MI_PPC_CALL: {
            char abuf[64];
            ppc64_prepare_op_sym(ctx, ins->ops[0].u.sym.name, abuf, sizeof(abuf));
            fputs("\tbl ", out);
            if (abuf[0]) fputs(abuf, out);
            else ppc64_emit_sym(out, target, ins->ops[0].u.sym.name);
            fputs("\n\tnop\n", out);
            return;
        }

        case MI_PPC_CALL_IND:
            fputs("\tstd 2, 24(1)\n", out);
            if (gp_num(ins->ops[0].u.preg) != 12u) fprintf(out, "\tmr 12, %u\n", gp_num(ins->ops[0].u.preg));
            fputs("\tmtctr 12\n\tbctrl\n\tld 2, 24(1)\n", out);
            return;

        case MI_PPC_SWITCH_TBL: {
            uint32_t jt_id = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jt_id];
            unsigned rv = gp_num(ins->ops[0].u.preg);
            if (jt->min_val == 0) {
                fprintf(out, "\tmr 11, %u\n", rv);
            } else if (jt->min_val >= -32767 && jt->min_val <= 32768) {
                fprintf(out, "\taddi 11, %u, %" PRId64 "\n", rv, -jt->min_val);
            } else {
                emit_li64(out, 12u, jt->min_val);
                fprintf(out, "\tsubf 11, 12, %u\n", rv);
            }
            if (!jt->skip_bounds_check) {
                uint32_t def_b = redir_blk(ctx, ins->ops[2].u.block_id);
                if (jt->num_entries <= 65535u) {
                    fprintf(out, "\tcmpldi 0, 11, %u\n", jt->num_entries);
                } else {
                    emit_li64(out, 12u, (int64_t)jt->num_entries);
                    fputs("\tcmpld 0, 11, 12\n", out);
                }
                emit_bc(ctx, mf, MCOND_GE, def_b);
            }
            fprintf(out, "\taddis 12, 2, %sJT%u_%u@toc@ha\n", lp, mf->fn_index, jt_id);
            fprintf(out, "\taddi 12, 12, %sJT%u_%u@toc@l\n", lp, mf->fn_index, jt_id);
            fputs("\tsldi 11, 11, 2\n\tlwax 11, 12, 11\n\tadd 11, 12, 11\n\tmtctr 11\n\tbctr\n", out);
            return;
        }

        case MI_PPC_RET:  fputs("\tblr\n", out); return;
        case MI_PPC_TRAP: fputs("\ttw 31, 0, 0\n", out); return;

        /* =================================================================
         * POWER8 128-bit VMX/VSX Vector SIMD Instructions (MI_VEC_*)
         * ================================================================= */
        case MI_VEC_LD: {
            unsigned vd = 32u + fp_num(ins->ops[0].u.preg);
            unsigned ra = gp_num(ins->ops[1].u.preg);
            int64_t disp = ins->ops[2].u.imm;
            if (ins->width == 8u) {
                if (disp >= -32768 && disp <= 32767) fprintf(out, "\tlfd 0, %" PRId64 "(%u)\n", disp, ra);
                else { emit_li64(out, 0u, disp); fprintf(out, "\tlfdx 0, %u, 0\n", ra); }
                fprintf(out, "\txxpermdi %u, 0, 0, 0\n", vd);
            } else {
                if (disp == 0) fprintf(out, "\tlxvd2x %u, 0, %u\n", vd, ra);
                else { emit_li64(out, 0u, disp); fprintf(out, "\tlxvd2x %u, %u, 0\n", vd, ra); }
                if (!target->is_big_endian) fprintf(out, "\txxswapd %u, %u\n", vd, vd);
            }
            return;
        }

        case MI_VEC_ST: {
            unsigned vs = 32u + fp_num(ins->ops[0].u.preg);
            unsigned ra = gp_num(ins->ops[1].u.preg);
            int64_t disp = ins->ops[2].u.imm;
            if (ins->width == 8u) {
                if (target->is_big_endian) fprintf(out, "\txxlor 0, %u, %u\n", vs, vs);
                else fprintf(out, "\txxswapd 0, %u\n", vs);
                if (disp >= -32768 && disp <= 32767) fprintf(out, "\tstfd 0, %" PRId64 "(%u)\n", disp, ra);
                else { emit_li64(out, 0u, disp); fprintf(out, "\tstfdx 0, %u, 0\n", ra); }
            } else {
                unsigned st_src = vs;
                if (!target->is_big_endian) { fprintf(out, "\txxswapd 0, %u\n", vs); st_src = 0u; }
                if (disp == 0) fprintf(out, "\tstxvd2x %u, 0, %u\n", st_src, ra);
                else { emit_li64(out, 0u, disp); fprintf(out, "\tstxvd2x %u, %u, 0\n", st_src, ra); }
            }
            return;
        }

        case MI_VEC_ZERO: {
            unsigned d = fp_num(ins->ops[0].u.preg);
            fprintf(out, "\tvxor %u, %u, %u\n", d, d, d);
            return;
        }

        case MI_VEC_SPLAT: {
            unsigned d = fp_num(ins->ops[0].u.preg), vd = 32u + d;
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            if (ins->aux_id == 1u) {
                unsigned fs = fp_num(ins->ops[1].u.preg);
                if (eb == 8u) fprintf(out, "\txxpermdi %u, %u, %u, 0\n", vd, fs, fs);
                else fprintf(out, "\txscvdpspn %u, %u\n\tvspltw %u, %u, 0\n", vd, fs, d, d);
            } else {
                unsigned rs = gp_num(ins->ops[1].u.preg);
                if (eb == 8u) fprintf(out, "\tmtvsrd %u, %u\n\txxpermdi %u, %u, %u, 0\n", vd, rs, vd, vd, vd);
                else if (eb == 4u) fprintf(out, "\tmtvsrwz %u, %u\n\tvspltw %u, %u, 1\n", vd, rs, d, d);
                else if (eb == 2u) fprintf(out, "\tmtvsrd %u, %u\n\tvsplth %u, %u, 3\n", vd, rs, d, d);
                else fprintf(out, "\tmtvsrd %u, %u\n\tvspltb %u, %u, 7\n", vd, rs, d, d);
            }
            return;
        }

        case MI_VEC_EXTRACT: {
            unsigned s = fp_num(ins->ops[1].u.preg), vs = 32u + s;
            unsigned lane = (unsigned)ins->ops[2].u.imm;
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            bool be = target->is_big_endian;
            if (ins->aux_id == 1u) {
                unsigned fd = fp_num(ins->ops[0].u.preg);
                if (eb == 8u) {
                    unsigned dm = be ? ((lane & 1u) ? 3u : 0u) : ((lane & 1u) ? 0u : 3u);
                    fprintf(out, "\txxpermdi %u, %u, %u, %u\n", fd, vs, vs, dm);
                } else {
                    unsigned be_w = be ? (lane & 3u) : (3u - (lane & 3u));
                    fprintf(out, "\tvspltw 0, %u, %u\n\txscvspdpn %u, 32\n", s, be_w, fd);
                }
            } else {
                unsigned rd = gp_num(ins->ops[0].u.preg);
                if (eb == 8u) {
                    bool in_dw0 = be ? ((lane & 1u) == 0u) : ((lane & 1u) != 0u);
                    if (in_dw0) fprintf(out, "\tmfvsrd %u, %u\n", rd, vs);
                    else fprintf(out, "\txxswapd 0, %u\n\tmfvsrd %u, 0\n", vs, rd);
                } else if (eb == 4u) {
                    unsigned be_w = be ? (lane & 3u) : (3u - (lane & 3u));
                    fprintf(out, "\tvspltw 0, %u, %u\n\tmfvsrwz %u, 32\n", s, be_w, rd);
                    if (ins->is_signed) fprintf(out, "\textsw %u, %u\n", rd, rd);
                } else if (eb == 2u) {
                    unsigned be_h = be ? (lane & 7u) : (7u - (lane & 7u));
                    fprintf(out, "\tvsplth 0, %u, %u\n\tmfvsrd %u, 32\n", s, be_h, rd);
                    if (ins->is_signed) fprintf(out, "\textsh %u, %u\n", rd, rd);
                    else fprintf(out, "\trldicl %u, %u, 0, 48\n", rd, rd);
                } else {
                    unsigned be_b = be ? (lane & 15u) : (15u - (lane & 15u));
                    fprintf(out, "\tvspltb 0, %u, %u\n\tmfvsrd %u, 32\n", s, be_b, rd);
                    if (ins->is_signed) fprintf(out, "\textsb %u, %u\n", rd, rd);
                    else fprintf(out, "\trldicl %u, %u, 0, 56\n", rd, rd);
                }
            }
            return;
        }

        case MI_VEC_INSERT: {
            unsigned vd = 32u + fp_num(ins->ops[0].u.preg);
            unsigned vs = 32u + fp_num(ins->ops[1].u.preg);
            unsigned lane = (unsigned)ins->ops[3].u.imm;
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            bool be = target->is_big_endian;
            if (eb == 8u) {
                unsigned nv = 0u;
                if (ins->aux_id == 1u) nv = fp_num(ins->ops[2].u.preg);
                else fprintf(out, "\tmtvsrd 0, %u\n", gp_num(ins->ops[2].u.preg));
                bool put_dw0 = be ? ((lane & 1u) == 0u) : ((lane & 1u) != 0u);
                if (!put_dw0) fprintf(out, "\txxpermdi %u, %u, %u, 0\n", vd, vs, nv);
                else fprintf(out, "\txxpermdi %u, %u, %u, 1\n", vd, nv, vs);
            } else if (ins->aux_id == 1u) {
                fprintf(out, "\txscvdpspn 32, %u\n\tvspltw 0, 0, 0\n", fp_num(ins->ops[2].u.preg));
                unsigned le_w = be ? (3u - (lane & 3u)) : (lane & 3u);
                switch (le_w) {
                    case 0u: fprintf(out, "\txxmrglw 0, %u, 32\n\txxpermdi %u, %u, 0, 0\n", vs, vd, vs); break;
                    case 1u: fprintf(out, "\txxmrglw 0, 32, %u\n\txxpermdi %u, %u, 0, 1\n", vs, vd, vs); break;
                    case 2u: fprintf(out, "\txxmrghw 0, %u, 32\n\txxpermdi %u, 0, %u, 1\n", vs, vd, vs); break;
                    default: fprintf(out, "\txxmrghw 0, 32, %u\n\txxpermdi %u, 0, %u, 3\n", vs, vd, vs); break;
                }
            } else {
                unsigned rs = gp_num(ins->ops[2].u.preg);
                unsigned byte_pos = (lane * (unsigned)eb) & 15u;
                unsigned nbits = (unsigned)eb * 8u;
                bool in_dw0 = be ? (byte_pos < 8u) : (byte_pos >= 8u);
                unsigned mb = be ? (byte_pos & 7u) * 8u : (64u - ((byte_pos & 7u) * 8u) - nbits);
                unsigned sh = be ? ((64u - mb - nbits) & 63u) : ((byte_pos & 7u) * 8u);
                if (!in_dw0) {
                    fprintf(out, "\txxswapd 0, %u\n\tmfvsrd 0, 0\n\trldimi 0, %u, %u, %u\n\tmtvsrd 0, 0\n\txxpermdi %u, %u, 0, 0\n",
                            vs, rs, sh, mb, vd, vs);
                } else {
                    fprintf(out, "\tmfvsrd 0, %u\n\trldimi 0, %u, %u, %u\n\tmtvsrd 0, 0\n\txxpermdi %u, 0, %u, 1\n",
                            vs, rs, sh, mb, vd, vs);
                }
            }
            return;
        }

        case MI_VEC_SHUFFLE: {
            unsigned d = fp_num(ins->ops[0].u.preg);
            unsigned a = fp_num(ins->ops[1].u.preg);
            unsigned b = fp_num(ins->ops[2].u.preg);
            uint64_t lo = (uint64_t)ins->ops[3].u.imm;
            uint64_t hi = (uint64_t)ins->ops[4].u.imm;
            uint64_t vm_dw0 = 0u, vm_dw1 = 0u;
            if (target->is_big_endian) {
                for (uint32_t k = 0u; k < 8u; ++k) {
                    vm_dw0 |= (((lo >> (k * 8u)) & 0xFFu) << ((7u - k) * 8u));
                    vm_dw1 |= (((hi >> (k * 8u)) & 0xFFu) << ((7u - k) * 8u));
                }
            } else {
                for (uint32_t k = 0u; k < 8u; ++k) {
                    vm_dw0 |= ((31u - ((hi >> (k * 8u)) & 31u)) << (k * 8u));
                    vm_dw1 |= ((31u - ((lo >> (k * 8u)) & 31u)) << (k * 8u));
                }
            }
            emit_li64(out, 0u, (int64_t)vm_dw0);
            fputs("\tmtvsrd 32, 0\n", out);
            emit_li64(out, 0u, (int64_t)vm_dw1);
            fputs("\tmtvsrd 0, 0\n\txxpermdi 32, 32, 0, 0\n", out);
            fprintf(out, "\tvperm %u, %u, %u, 0\n", d,
                    target->is_big_endian ? a : b, target->is_big_endian ? b : a);
            return;
        }

        case MI_VEC_NEG: {
            const Ppc64VecOpDesc *sub = ppc64_lookup_vec_vx3(MI_VEC_SUB, pir_isel_vec_arr_elem_bytes(ins->arr));
            fputs("\tvxor 0, 0, 0\n", out);
            fprintf(out, "\t%s %u, 0, %u\n", sub->mn,
                    fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;
        }

        case MI_VEC_MUL: {
            unsigned d = fp_num(ins->ops[0].u.preg);
            unsigned a = fp_num(ins->ops[1].u.preg);
            unsigned b = fp_num(ins->ops[2].u.preg);
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            if (eb == 4u) {
                fprintf(out, "\tvmuluwm %u, %u, %u\n", d, a, b);
            } else if (eb == 2u) {
                fprintf(out, "\tvxor 0, 0, 0\n\tvmladduhm %u, %u, %u, 0\n", d, a, b);
            } else if (eb == 1u) {
                fprintf(out, "\tvmuleub 0, %u, %u\n\tvmuloub %u, %u, %u\n\tvpkuhum 0, 0, %u\n"
                             "\txxswapd %u, 32\n\tvmrghb %u, 0, %u\n",
                        a, b, d, a, b, d, 32u + d, d, d);
            } else {
                unsigned vd = 32u + d, vb = 32u + b;
                fprintf(out, "\txxsldwi 32, %u, %u, 1\n\tvmuluwm 0, %u, 0\n\txxlor 0, 32, 32\n"
                             "\txxsldwi 32, %u, %u, 3\n\tvmuluwm 0, %u, 0\n\txxsldwi 32, 32, 32, 1\n"
                             "\tvmulouw %u, %u, %u\n\tvadduwm 0, %u, 0\n\tvpkudum %u, %u, %u\n"
                             "\tmfvsrd 0, %u\n\txxlor %u, 0, 0\n\tvadduwm 0, 0, %u\n"
                             "\tmtvsrd %u, 0\n\txxmrghw %u, %u, %u\n\tvmrgew %u, 0, %u\n",
                        vb, vb, a, vb, vb, a, d, a, b, d, d, d, d, vd, vd, d, vd, vd, vd, vd, d, d);
            }
            return;
        }

        case MI_VEC_CMP: {
            unsigned d = fp_num(ins->ops[0].u.preg);
            unsigned a = fp_num(ins->ops[1].u.preg);
            unsigned b = fp_num(ins->ops[2].u.preg);
            Ppc64VecCmpDesc cd = ppc64_vec_cmp_desc(ins->ops[3].u.cond, pir_isel_vec_arr_elem_bytes(ins->arr));
            fprintf(out, "\t%s %u, %u, %u\n", cd.mn, d, cd.swap_ab ? b : a, cd.swap_ab ? a : b);
            if (cd.invert) fprintf(out, "\tvnor %u, %u, %u\n", d, d, d);
            return;
        }

        case MI_VEC_SELECT:
            fprintf(out, "\txxsel %u, %u, %u, %u\n",
                    32u + fp_num(ins->ops[0].u.preg), 32u + fp_num(ins->ops[3].u.preg),
                    32u + fp_num(ins->ops[2].u.preg), 32u + fp_num(ins->ops[1].u.preg));
            return;

        case MI_VEC_FCMP: {
            unsigned vd = 32u + fp_num(ins->ops[0].u.preg);
            unsigned va = 32u + fp_num(ins->ops[1].u.preg);
            unsigned vb = 32u + fp_num(ins->ops[2].u.preg);
            Ppc64VecFcmpDesc fd = ppc64_vec_fcmp_desc(ins->ops[3].u.cond, ins->aux_id != 0u,
                                                      ins->arr == MARR_2D);
            if (fd.mode <= 1u) {
                fprintf(out, "\t%s %u, %u, %u\n", fd.mn, vd, fd.swap_ab ? vb : va, fd.swap_ab ? va : vb);
                if (fd.mode == 1u) fprintf(out, "\txxlnor %u, %u, %u\n", vd, vd, vd);
            } else {
                fprintf(out, "\t%s 0, %u, %u\n\t%s %u, %u, %u\n\t%s %u, %u, 0\n",
                        fd.mn, va, vb, fd.mn, vd, vb, va, fd.mode == 2u ? "xxlor" : "xxlnor", vd, vd);
            }
            return;
        }

        case MI_VEC_CVT: {
            unsigned d = fp_num(ins->ops[0].u.preg), s = fp_num(ins->ops[1].u.preg);
            unsigned vd = 32u + d, vs = 32u + s;
            bool be = target->is_big_endian;
            const Ppc64VecCvtDesc *cd = ppc64_lookup_vec_cvt((PirVecCvtKind)ins->aux_id);
            const char *mn = be ? cd->mn_be : cd->mn_le;
            switch (cd->form) {
                case PPC64_VCVT_NONE:     break;
                case PPC64_VCVT_VX_UNARY: fprintf(out, "\t%s %u, %u\n", mn, d, s); break;
                case PPC64_VCVT_VX_ZEXT:  fprintf(out, "\tvxor 0, 0, 0\n\t%s %u, 0, %u\n", mn, d, s); break;
                case PPC64_VCVT_VX_TRUNC: fprintf(out, "\t%s %u, %u, %u\n", mn, d, s, s); break;
                case PPC64_VCVT_XX2:      fprintf(out, "\t%s %u, %u\n", mn, vd, vs); break;
                case PPC64_VCVT_FPEXT:
                    fprintf(out, "\t%s 0, %u, %u\n\txvcvspdp %u, 0\n", mn, vs, vs, vd);
                    break;
                case PPC64_VCVT_FPTRUNC:
                    fprintf(out, "\txvcvdpsp 0, %u\n\txxsldwi 32, 0, 0, 2\n\txxmrghw 0, 0, 32\n\txxpermdi %u, 0, 0, 0\n",
                            vs, vd);
                    break;
            }
            return;
        }

        case MI_VEC_FROM_GP: {
            unsigned vd = 32u + fp_num(ins->ops[0].u.preg);
            unsigned rlo = gp_num(ins->ops[1].u.preg);
            if (ins->op_count >= 3u) {
                unsigned rhi = gp_num(ins->ops[2].u.preg);
                fprintf(out, "\tmtvsrd %u, %u\n\tmtvsrd 0, %u\n\txxpermdi %u, %u, 0, 0\n",
                        vd, target->is_big_endian ? rlo : rhi,
                        target->is_big_endian ? rhi : rlo, vd, vd);
            } else {
                fprintf(out, "\tmtvsrd 0, %u\n\txxpermdi %u, 0, 0, 0\n", rlo, vd);
            }
            return;
        }

        case MI_VEC_TO_GP: {
            unsigned rd = gp_num(ins->ops[0].u.preg);
            unsigned vs = 32u + fp_num(ins->ops[1].u.preg);
            unsigned widx = (unsigned)ins->ops[2].u.imm;
            bool in_dw0 = target->is_big_endian ? ((widx & 1u) == 0u) : ((widx & 1u) != 0u);
            if (in_dw0) fprintf(out, "\tmfvsrd %u, %u\n", rd, vs);
            else fprintf(out, "\txxswapd 0, %u\n\tmfvsrd %u, 0\n", vs, rd);
            return;
        }

        default:
            pir_asm_unexpected_op("ppc64", ins->op);
    }
}

static bool ppc64_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Ppc64AsmCtx *ctx = (Ppc64AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    ctx->cpool.len = 0u;

    uint32_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += ppc64_max_inst_words(&blk->insts.data[j]);
        }
    }
    ctx->need_branch_relax = (total_words > 6000u);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_PPC_B, &blk_redir, &blk_skip);
    for (uint32_t b = 0u; b + 1u < mf->blocks.len; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        MOpcode last_op = MI_NOP;
        for (uint32_t j = blk->insts.len; j > 0u; --j) {
            if (blk->insts.data[j - 1u].op != MI_NOP) {
                last_op = blk->insts.data[j - 1u].op;
                break;
            }
        }
        bool ends_uncond = (last_op == MI_PPC_B || last_op == MI_PPC_RET ||
                            last_op == MI_PPC_TRAP || last_op == MI_PPC_SWITCH_TBL);
        if (!ends_uncond && blk_skip && blk_skip[b + 1u]) blk_skip[b + 1u] = false;
    }
    ctx->blk_redir = blk_redir;

    pir_asm_emit_func_prologue(out, mod, target, mf, 4u, "@", NULL);

    /* ELFv2 Global Entry Point (GEP) -> Local Entry Point (LEP) for TOC pointer r2 */
    fprintf(out, "%sGEP%u:\n", lp, mf->fn_index);
    fprintf(out, "\taddis 2, 12, .TOC.-%sGEP%u@ha\n", lp, mf->fn_index);
    fprintf(out, "\taddi 2, 2, .TOC.-%sGEP%u@l\n", lp, mf->fn_index);
    fprintf(out, "%sLEP%u:\n", lp, mf->fn_index);
    fputs("\t.localentry ", out);
    ppc64_emit_sym(out, target, mf->pir_fn->name);
    fprintf(out, ", %sLEP%u-%sGEP%u\n", lp, mf->fn_index, lp, mf->fn_index);

    pir_asm_emit_blocks(out, mod, target, mf, blk_redir, blk_skip, MI_PPC_B, true, emit_inst, ctx);
    pir_asm_emit_jtables(out, target, mf, blk_redir);
    pir_asm_emit_func_epilogue(out, mod, target, mf, NULL);
    pir_asm_emit_const_pool(out, target, mf->fn_index, &ctx->cpool, "FC", ".quad");
    pir_const_pool_free(&ctx->cpool);

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_ppc64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Ppc64AsmCtx *ctx = (Ppc64AsmCtx *)calloc(1u, sizeof(Ppc64AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, NULL, ppc64_emit_function);
    ctx->base.header_prefix        = "\t.abiversion 2\n";
    ctx->base.header_emit_text_sec = true;
}
