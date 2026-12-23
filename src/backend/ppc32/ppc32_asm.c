/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * PowerPC 32-bit Big-Endian (SysV SVR4) GAS/LLVM-MC Assembly Emitter (ELF).
 *
 * MIR-level optimizations (trampoline inlining, DCE, load-use scheduling,
 * indexed load/store fusion, rlwinm fusion, branch inversion) run once in
 * pir_ppc32_frame_lower(); emission applies shared CR0 record-form elision.
 */

#include "backend/backend.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/asm_common.h"
#include "backend/ppc32/ppc32_common.h"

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
    return (unsigned)ppc32_gp_num(p);
}

static unsigned fp_num(MPReg p) {
    return (unsigned)ppc32_fp_num(p);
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

static void emit_inst_rec(PpcAsmCtx *ctx, const MFunc *mf, const MInst *ins, bool record_dot) {
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    const char *dot = record_dot ? "." : "";

    const PpcAlu3Desc *alu = ppc_lookup_alu3(ins);
    if (alu) {
        fprintf(out, "\t%s%s %u, %u, %u\n", alu->mn32, dot,
                gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), gp_num(ins->ops[2].u.preg));
        return;
    }

    const PpcFpBinDesc *fpb = ppc_lookup_fp_bin(ins->op);
    if (fpb) {
        fprintf(out, "\t%s %u, %u, %u\n", ins->width == 4u ? fpb->mn_s : fpb->mn_d,
                fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg), fp_num(ins->ops[2].u.preg));
        return;
    }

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
            if (ins->aux_id == 0u) fprintf(out, "\tmr %u, 1\n", gp_num(ins->ops[0].u.preg));
            else fprintf(out, "\tmr 1, %u\n", gp_num(ins->ops[0].u.preg));
            return;

        case MI_PPC_MFLR:
            fprintf(out, "\tmflr %u\n", gp_num(ins->ops[0].u.preg));
            return;

        case MI_PPC_MTLR:
            fprintf(out, "\t%s %u\n", ins->aux_id == 1u ? "mtctr" : "mtlr",
                    gp_num(ins->ops[0].u.preg));
            return;

        case MI_PPC_STWU:
            fprintf(out, "\tstwu 1, %" PRId64 "(1)\n", ins->ops[0].u.imm);
            return;

        case MI_PPC_SYM_ADDR:
        case MI_PPC_TLS_ADDR: {
            unsigned rd = gp_num(ins->ops[0].u.preg);
            bool is_tls = (ins->op == MI_PPC_TLS_ADDR);
            char abuf[64];
            ppc32_prepare_op_sym(ctx, ins->ops[1].u.sym.name, abuf, sizeof(abuf));
            if (is_tls) fprintf(out, "\taddis %u, 2, ", rd);
            else fprintf(out, "\tlis %u, ", rd);
            if (abuf[0]) fputs(abuf, out);
            else ppc32_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs(is_tls ? "@tprel@ha\n" : "@ha\n", out);
            fprintf(out, "\taddi %u, %u, ", rd, rd);
            if (abuf[0]) fputs(abuf, out);
            else ppc32_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputs(is_tls ? "@tprel@l\n" : "@l\n", out);
            return;
        }

        case MI_PPC_LD: {
            unsigned rd = gp_num(ins->ops[0].u.preg);
            unsigned ra = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_PREG) {
                unsigned rb = gp_num(ins->ops[2].u.preg);
                if (ra == 0u) { unsigned t = ra; ra = rb; rb = t; }
                if (ins->width == 1u) {
                    fprintf(out, "\tlbzx %u, %u, %u\n", rd, ra, rb);
                    if (ins->is_signed) fprintf(out, "\textsb %u, %u\n", rd, rd);
                } else if (ins->width == 2u) {
                    fprintf(out, "\t%s %u, %u, %u\n", ins->is_signed ? "lhax" : "lhzx", rd, ra, rb);
                } else {
                    fprintf(out, "\tlwzx %u, %u, %u\n", rd, ra, rb);
                }
                return;
            }
            int64_t d = ins->ops[2].u.imm;
            const char *usfx = (ins->aux_id == 2u) ? "u" : "";
            if (ins->width == 1u) {
                fprintf(out, "\tlbz%s %u, %" PRId64 "(%u)\n", usfx, rd, d, ra);
                if (ins->is_signed) fprintf(out, "\textsb %u, %u\n", rd, rd);
            } else if (ins->width == 2u) {
                fprintf(out, "\t%s%s %u, %" PRId64 "(%u)\n",
                        ins->is_signed ? "lha" : "lhz", usfx, rd, d, ra);
            } else {
                fprintf(out, "\tlwz%s %u, %" PRId64 "(%u)\n", usfx, rd, d, ra);
            }
            return;
        }

        case MI_PPC_ST: {
            const char *mn = (ins->width == 1u) ? "stb" : (ins->width == 2u) ? "sth" : "stw";
            unsigned rs = gp_num(ins->ops[0].u.preg);
            unsigned ra = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_PREG) {
                unsigned rb = gp_num(ins->ops[2].u.preg);
                if (ra == 0u) { unsigned t = ra; ra = rb; rb = t; }
                fprintf(out, "\t%sx %u, %u, %u\n", mn, rs, ra, rb);
                return;
            }
            fprintf(out, "\t%s%s %u, %" PRId64 "(%u)\n",
                    mn, (ins->aux_id == 2u) ? "u" : "", rs, ins->ops[2].u.imm, ra);
            return;
        }

        case MI_PPC_FLD:
        case MI_PPC_FST: {
            const char *mn = (ins->op == MI_PPC_FLD)
                           ? (ins->width == 4u ? "lfs" : "lfd")
                           : (ins->width == 4u ? "stfs" : "stfd");
            unsigned fr = fp_num(ins->ops[0].u.preg);
            unsigned ra = gp_num(ins->ops[1].u.preg);
            if (ins->ops[2].kind == MOP_PREG) {
                unsigned rb = gp_num(ins->ops[2].u.preg);
                if (ra == 0u) { unsigned t = ra; ra = rb; rb = t; }
                fprintf(out, "\t%sx %u, %u, %u\n", mn, fr, ra, rb);
                return;
            }
            fprintf(out, "\t%s %u, %" PRId64 "(%u)\n", mn, fr, ins->ops[2].u.imm, ra);
            return;
        }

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

        case MI_PPC_SLW:
            /* aux_id == 1: rlwnm (regular slw handled by ppc_lookup_alu3) */
            fprintf(out, "\trlwnm%s %u, %u, %u, 0, 31\n", dot,
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                    gp_num(ins->ops[2].u.preg));
            return;

        case MI_PPC_ADDI:
            fprintf(out, "\t%s %u, %u, %" PRId64 "\n", record_dot ? "addic." : "addi",
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;

        case MI_PPC_SLWI:
        case MI_PPC_SRWI:
            if (ins->aux_id == 1u) {
                fprintf(out, "\trlwinm%s %u, %u, %" PRId64 ", %u, %u\n", dot,
                        gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg),
                        ins->ops[2].u.imm, (unsigned)ins->aux_width, (unsigned)ins->aux_lane2);
                return;
            }
            fprintf(out, "\t%s%s %u, %u, %" PRId64 "\n",
                    (ins->op == MI_PPC_SLWI) ? "slwi" : "srwi", dot,
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;

        case MI_PPC_ANDI: case MI_PPC_ORI: case MI_PPC_XORI: case MI_PPC_SRAWI: {
            const char *mn = (ins->op == MI_PPC_ANDI) ? "andi."
                           : (ins->op == MI_PPC_ORI)  ? "ori"
                           : (ins->op == MI_PPC_XORI) ? "xori" : "srawi";
            const char *sfx = (ins->op == MI_PPC_SRAWI) ? dot : "";
            fprintf(out, "\t%s%s %u, %u, %" PRId64 "\n", mn, sfx,
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        }

        case MI_PPC_EXTSB:
        case MI_PPC_EXTSH:
            fprintf(out, "\t%s%s %u, %u\n",
                    (ins->op == MI_PPC_EXTSB) ? "extsb" : "extsh", dot,
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_T2_BITOP:
            fprintf(out, "\tcntlzw %u, %u\n",
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_CMPW:
        case MI_PPC_CMPLW:
            fprintf(out, "\t%s 0, %u, %u\n", (ins->op == MI_PPC_CMPW) ? "cmpw" : "cmplw",
                    gp_num(ins->ops[0].u.preg), gp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_CMPWI:
        case MI_PPC_CMPLWI:
            fprintf(out, "\t%s 0, %u, %" PRId64 "\n", (ins->op == MI_PPC_CMPWI) ? "cmpwi" : "cmplwi",
                    gp_num(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;

        case MI_PPC_CROR:
            fprintf(out, "\tcror %u, %u, %u\n",
                    (ins->aux_id >> 16u) & 31u, (ins->aux_id >> 8u) & 31u, ins->aux_id & 31u);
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
            if (ins->width == 4u) {
                fprintf(out, "%sARM_%u:\n", lp, seq);
                fprintf(out, "\tlwarx %u, 0, %u\n", rd, ptr);
                ppc_emit_rmw_alu_asm(out, rop, 11u, rd, val);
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
                ppc_emit_rmw_alu_asm(out, rop, 0u, 0u, val);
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
            uint32_t cid = pir_const_pool_add(&ctx->cpool,
                                              (ins->width == 4u) ? (uint32_t)bits : bits,
                                              (ins->width == 4u) ? 4u : 8u);
            fprintf(out, "\tlis 12, %sFC%u_%u@ha\n", lp, mf->fn_index, cid);
            fprintf(out, "\t%s %u, %sFC%u_%u@l(12)\n",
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

        case MI_PPC_FNEG:
        case MI_PPC_FRSP:
        case MI_PPC_FCTIWZ: {
            const char *mn = (ins->op == MI_PPC_FNEG) ? "fneg"
                           : (ins->op == MI_PPC_FRSP) ? "frsp" : "fctiwz";
            fprintf(out, "\t%s %u, %u\n", mn, fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;
        }

        case MI_PPC_FCMPU:
            fprintf(out, "\tfcmpu 0, %u, %u\n", fp_num(ins->ops[0].u.preg), fp_num(ins->ops[1].u.preg));
            return;

        case MI_PPC_B:
            fprintf(out, "\tb %sBB%u_%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_PPC_BC:
            if (ins->aux_id == 1u) emit_bdnz(ctx, mf, redir_blk(ctx, ins->ops[1].u.block_id));
            else emit_bc(ctx, mf, ins->ops[0].u.cond, redir_blk(ctx, ins->ops[1].u.block_id));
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
    uint32_t *next_live = NULL;
    pir_asm_build_next_live(mf, blk_redir, &next_live);
    ctx->blk_redir = blk_redir;

    pir_asm_emit_func_prologue(out, mod, target, mf, 2u, "@", NULL);

    PirDwarfLocState dwarf_st;
    memset(&dwarf_st, 0, sizeof(dwarf_st));

    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        uint32_t next_blk = next_live[b];

        if (b > 0u) fprintf(out, "%sBB%u_%u:\n", lp, mf->fn_index, b);

        const MInst *insts = blk->insts.data;
        uint32_t len = blk->insts.len;
        Ppc32Cr0State cr0 = { false, false, 32u };

        for (uint32_t j = 0u; j < len; ++j) {
            const MInst *ins = &insts[j];
            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &dwarf_st, ins->loc_idx);

            /* Tail branch inversion + fallthrough elision. */
            if (j + 2u == len && ins->op == MI_PPC_BC && ins->aux_id == 0u &&
                insts[j + 1u].op == MI_PPC_B) {
                uint32_t t1 = redir_blk(ctx, ins->ops[1].u.block_id);
                uint32_t t2 = redir_blk(ctx, insts[j + 1u].ops[0].u.block_id);
                MCond cc = ins->ops[0].u.cond;
                if (t1 == t2) {
                    if (t1 != next_blk) fprintf(out, "\tb %sBB%u_%u\n", lp, mf->fn_index, t1);
                    j += 1u;
                    continue;
                }
                if (t1 == next_blk) {
                    emit_bc(ctx, mf, pir_asm_invert_cond(cc), t2);
                    j += 1u;
                    continue;
                }
                if (t2 == next_blk) {
                    emit_bc(ctx, mf, cc, t1);
                    j += 1u;
                    continue;
                }
            }
            if (j + 1u == len && ins->op == MI_PPC_B) {
                if (redir_blk(ctx, ins->ops[0].u.block_id) == next_blk) continue;
            }

            bool record_dot = false;
            if (ppc32_step_cr0_peephole(mf, insts, len, &j, &cr0, &record_dot)) continue;
            emit_inst_rec(ctx, mf, ins, record_dot);
        }
    }

    pir_asm_emit_jtables(out, target, mf, blk_redir);
    pir_asm_emit_func_epilogue(out, mod, target, mf, NULL);
    pir_asm_emit_const_pool(out, target, mf->fn_index, &ctx->cpool, "FC", ".quad");
    pir_const_pool_free(&ctx->cpool);

    ctx->blk_redir = NULL;
    free(next_live);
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
