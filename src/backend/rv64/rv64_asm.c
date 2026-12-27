/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * RISC-V 64-bit (RV64IMAFD / LP64D) ELF Assembly Emitter.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"
#include "backend/rv64/rv_encode_common.h"
#include "backend/rv64/rv64_internal.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PirAsmBaseCtx    base;
    const PirModule *mod;
    const uint32_t  *blk_redir;
    const uint64_t  *blk_est_word;
    uint32_t         nblocks;
    uint32_t         cur_blk;
    bool             need_branch_relax;
    bool             cfi_sp_emitted;
    bool             cfi_ra_emitted;
    bool             cfi_s0_saved;
    bool             cfi_fp_emitted;
    uint32_t         local_lbl_seq;
    Rv64VState       vstate;
    const Rv64VState *blk_in_vstate;
    uint32_t         vstate_blk;
} Rv64AsmCtx;

static const char *gp_name(MPReg r) { return rv_gp_name(r); }
static const char *fp_name(MPReg r) { return rv_fp_name(r); }

static const char *vec_name_raw(uint32_t vr) {
    static const char *const N[32] = {
        "v0",  "v1",  "v2",  "v3",  "v4",  "v5",  "v6",  "v7",
        "v8",  "v9",  "v10", "v11", "v12", "v13", "v14", "v15",
        "v16", "v17", "v18", "v19", "v20", "v21", "v22", "v23",
        "v24", "v25", "v26", "v27", "v28", "v29", "v30", "v31"
    };
    return N[vr & 31u];
}

static void emit_vsetvl2(Rv64AsmCtx *ctx, uint32_t vl, uint32_t sew_bits, uint8_t lmul, bool mu,
                         MPReg avoid_gp0, MPReg avoid_gp1) {
    if (!rv64_vstate_need_emit(&ctx->vstate, vl, sew_bits, lmul, mu)) return;
    FILE *out = ctx->base.out;
    const char *lm = rv64_lmul_name(lmul);
    if (vl <= 31u) {
        fprintf(out, "\tvsetivli zero, %u, e%u, %s, ta, %s\n",
                vl, sew_bits, lm, mu ? "mu" : "ma");
    } else {
        MPReg tmp = rv64_pick_gp_tmp(avoid_gp0, avoid_gp1);
        fprintf(out, "\tli %s, %u\n", gp_name(tmp), vl);
        fprintf(out, "\tvsetvli zero, %s, e%u, %s, ta, %s\n",
                gp_name(tmp), sew_bits, lm, mu ? "mu" : "ma");
    }
}

static void emit_vsetvl(Rv64AsmCtx *ctx, uint32_t vl, uint32_t sew_bits, uint8_t lmul, bool mu,
                        MPReg avoid_gp) {
    emit_vsetvl2(ctx, vl, sew_bits, lmul, mu, avoid_gp, MREG_NONE);
}

static uint32_t redir_blk(const Rv64AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static void emit_inst(void *vctx, const MFunc *mf, const MInst *ins) {
    Rv64AsmCtx *ctx = (Rv64AsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    if (ctx->cur_blk != ctx->vstate_blk) {
        ctx->vstate_blk = ctx->cur_blk;
        if (ctx->blk_in_vstate && ctx->cur_blk < ctx->nblocks) {
            ctx->vstate = ctx->blk_in_vstate[ctx->cur_blk];
        } else {
            rv64_vstate_reset(&ctx->vstate);
        }
    }

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_COPY: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (ins->width >= 16u) {
                uint32_t vd = rv64_vnum(d), vs = rv64_vnum(s);
                if (vd != vs) {
                    fprintf(out, "\t%s %s, %s\n",
                            rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? "vmv2r.v" : "vmv1r.v",
                            vec_name_raw(vd), vec_name_raw(vs));
                }
            } else if (d != s) {
                if (rv32_is_fp_preg(d)) {
                    fprintf(out, "\t%s %s, %s\n", (ins->width == 4u) ? "fmv.s" : "fmv.d",
                            fp_name(d), fp_name(s));
                } else {
                    fprintf(out, "\tmv %s, %s\n", gp_name(d), gp_name(s));
                }
            }
            return;
        }

        case MI_RV32_LI:
            fprintf(out, "\tli %s, %" PRId64 "\n", gp_name(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;

        case MI_RV32_MV:
            if (ins->op_count == 5u) {
                MPReg d = ins->ops[0].u.preg;
                if (ins->aux_id == 0u && ins->ops[1].kind == MOP_PREG && d == ins->ops[1].u.preg) return;
                bool swap = false;
                const char *inv = pir_asm_rv_bcc_mnem(pir_asm_invert_cond(ins->ops[4].u.cond), &swap);
                const char *lhs = gp_name(ins->ops[2].u.preg);
                const char *rhs = gp_name(ins->ops[3].u.preg);
                const char *a = swap ? rhs : lhs;
                const char *b = swap ? lhs : rhs;
                uint32_t seq = ctx->local_lbl_seq++;
                fprintf(out, "\t%s %s, %s, %sCMOV%u\n", inv, a, b, lp, seq);
                if (ins->aux_id == 1u) {
                    fprintf(out, "\t%s %s, zero, %s\n",
                            (ins->width == 4u) ? "subw" : "sub",
                            gp_name(d), gp_name(ins->ops[1].u.preg));
                } else if (ins->ops[1].kind == MOP_IMM) {
                    fprintf(out, "\tli %s, %" PRId64 "\n", gp_name(d), ins->ops[1].u.imm);
                } else {
                    fprintf(out, "\tmv %s, %s\n", gp_name(d), gp_name(ins->ops[1].u.preg));
                }
                fprintf(out, "%sCMOV%u:\n", lp, seq);
                return;
            }
            /* fallthrough */
        case MI_RV32_MOV_SP: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tmv %s, %s\n", gp_name(d), gp_name(s));
            return;
        }

        case MI_RV32_SYM_ADDR: {
            MPReg dr = ins->ops[0].u.preg;
            const char *d = gp_name(dr);
            int64_t off = ins->ops[1].u.sym.offset;
            if (pir_os_is_elf_unix(target->os)) {
                fputs("\tla ", out); fputs(d, out); fputs(", ", out);
                pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, pir_asm_rv_needs_sym_quote);
                fputc('\n', out);
                if (off != 0) {
                    if (off >= -2048 && off <= 2047) {
                        fprintf(out, "\taddi %s, %s, %" PRId64 "\n", d, d, off);
                    } else {
                        const char *sc = gp_name((dr == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP2 : RV32_SCRATCH_GP1);
                        fprintf(out, "\tli %s, %" PRId64 "\n", sc, off);
                        fprintf(out, "\tadd %s, %s, %s\n", d, d, sc);
                    }
                }
            } else {
                fputs("\tlla ", out); fputs(d, out); fputs(", ", out);
                pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, pir_asm_rv_needs_sym_quote);
                if (off > 0) fprintf(out, "+%" PRId64, off);
                else if (off < 0) fprintf(out, "%" PRId64, off);
                fputc('\n', out);
            }
            return;
        }

        case MI_RV32_TLS_ADDR: {
            const char *d = gp_name(ins->ops[0].u.preg);
            fputs("\tlui ", out); fputs(d, out); fputs(", %tprel_hi(", out);
            pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, pir_asm_rv_needs_sym_quote);
            fputs(")\n\tadd ", out); fputs(d, out); fputs(", ", out); fputs(d, out);
            fputs(", tp, %tprel_add(", out);
            pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, pir_asm_rv_needs_sym_quote);
            fputs(")\n\taddi ", out); fputs(d, out); fputs(", ", out); fputs(d, out);
            fputs(", %tprel_lo(", out);
            pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, pir_asm_rv_needs_sym_quote);
            fputs(")\n", out);
            return;
        }

        case MI_RV32_LD:
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", rv_ld_mnem(ins->width, ins->is_signed, true),
                    gp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_ST:
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", rv_st_mnem(ins->width),
                    gp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            if (ctx->cur_blk == 0u && !mf->omit_fp && mf->local_frame_size > 0u &&
                ctx->cfi_sp_emitted && !ctx->cfi_fp_emitted &&
                pir_asm_obj_format(target) != PIR_OBJ_COFF &&
                ins->width == 8u && ins->ops[1].u.preg == RV32_SP) {
                if (!ctx->cfi_ra_emitted && ins->ops[0].u.preg == RV32_RA) {
                    fprintf(out, "\t.cfi_offset ra, %" PRId64 "\n",
                            ins->ops[2].u.imm - (int64_t)mf->local_frame_size);
                    ctx->cfi_ra_emitted = true;
                } else if (!ctx->cfi_s0_saved && ins->ops[0].u.preg == RV32_S0) {
                    fprintf(out, "\t.cfi_offset s0, %" PRId64 "\n",
                            ins->ops[2].u.imm - (int64_t)mf->local_frame_size);
                    ctx->cfi_s0_saved = true;
                }
            }
            return;

        case MI_RV32_FLD:
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", (ins->width == 4u) ? "flw" : "fld",
                    fp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FST:
            fprintf(out, "\t%s %s, %" PRId64 "(%s)\n", (ins->width == 4u) ? "fsw" : "fsd",
                    fp_name(ins->ops[0].u.preg), ins->ops[2].u.imm, gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_ADD:   case MI_RV32_ADDI:  case MI_RV32_SUB:
        case MI_RV32_MUL:   case MI_RV32_MULH:  case MI_RV32_MULHU:
        case MI_RV32_DIV:   case MI_RV32_DIVU:  case MI_RV32_REM:   case MI_RV32_REMU:
        case MI_RV32_AND:   case MI_RV32_ANDI:  case MI_RV32_OR:    case MI_RV32_ORI:
        case MI_RV32_XOR:   case MI_RV32_XORI:  case MI_RV32_SLL:   case MI_RV32_SLLI:
        case MI_RV32_SRL:   case MI_RV32_SRLI:  case MI_RV32_SRA:   case MI_RV32_SRAI:
        case MI_RV32_SLT:   case MI_RV32_SLTI:  case MI_RV32_SLTU:  case MI_RV32_SLTIU: {
            const RvAluDesc *d = rv_alu_desc(ins->op);
            const char *mn = (ins->width == 4u && d->mn32w) ? d->mn32w : d->mn64;
            if (d->is_imm) {
                fprintf(out, "\t%s %s, %s, %" PRId64 "\n", mn,
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            } else {
                fprintf(out, "\t%s %s, %s, %s\n", mn,
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            }
            if ((ins->op == MI_RV32_ADD || ins->op == MI_RV32_ADDI) &&
                ctx->cur_blk == 0u && !mf->omit_fp && mf->local_frame_size > 0u &&
                pir_asm_obj_format(target) != PIR_OBJ_COFF) {
                if (!ctx->cfi_sp_emitted && ins->ops[0].u.preg == RV32_SP && ins->ops[1].u.preg == RV32_SP) {
                    fprintf(out, "\t.cfi_def_cfa_offset %" PRIu64 "\n", mf->local_frame_size);
                    ctx->cfi_sp_emitted = true;
                } else if (!ctx->cfi_fp_emitted && ins->ops[0].u.preg == RV32_S0 && ins->ops[1].u.preg == RV32_SP) {
                    fputs("\t.cfi_def_cfa s0, 0\n", out);
                    ctx->cfi_fp_emitted = true;
                }
            }
            return;
        }
        case MI_RV32_SEQZ:
            fprintf(out, "\tseqz %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;
        case MI_RV32_SNEZ:
            fprintf(out, "\tsnez %s, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FMV_RR:
            if (ins->width >= 16u) {
                uint32_t vd = rv64_vnum(ins->ops[0].u.preg), vs = rv64_vnum(ins->ops[1].u.preg);
                if (vd != vs) {
                    fprintf(out, "\t%s %s, %s\n",
                            rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? "vmv2r.v" : "vmv1r.v",
                            vec_name_raw(vd), vec_name_raw(vs));
                }
            } else if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\t%s %s, %s\n", (ins->width == 4u) ? "fmv.s" : "fmv.d",
                        fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            }
            return;

        case MI_RV32_FMV_W_X:
            fprintf(out, "\t%s %s, %s\n", (ins->width == 4u) ? "fmv.w.x" : "fmv.d.x",
                    fp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FMV_X_W:
            fprintf(out, "\t%s %s, %s\n", (ins->width == 4u) ? "fmv.x.w" : "fmv.x.d",
                    gp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FADD:
        case MI_RV32_FSUB:
        case MI_RV32_FMUL:
        case MI_RV32_FDIV:
            if (ins->op == MI_RV32_FADD && ins->op_count == 4u) {
                fprintf(out, "\t%s.%c %s, %s, %s, %s\n", rv_fma_mnem(ins->aux_id),
                        (ins->width == 4u) ? 's' : 'd',
                        fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg),
                        fp_name(ins->ops[2].u.preg), fp_name(ins->ops[3].u.preg));
                return;
            }
            fprintf(out, "\t%s.%c %s, %s, %s\n", rv_fp_op_mnem(ins->op),
                    (ins->width == 4u) ? 's' : 'd',
                    fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg), fp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_FNEG:
        case MI_RV32_FABS:
        case MI_RV32_FSQRT:
            fprintf(out, "\t%s.%c %s, %s\n", rv_fp_op_mnem(ins->op),
                    (ins->width == 4u) ? 's' : 'd',
                    fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FEQ:
        case MI_RV32_FLT:
        case MI_RV32_FLE:
            fprintf(out, "\t%s.%c %s, %s, %s\n", rv_fp_op_mnem(ins->op),
                    (ins->width == 4u) ? 's' : 'd',
                    gp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg), fp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_FCVT_S_D:
            fprintf(out, "\tfcvt.s.d %s, %s\n", fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FCVT_D_S:
            fprintf(out, "\tfcvt.d.s %s, %s\n", fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FCVT_F_W:
        case MI_RV32_FCVT_F_WU: {
            const char *it = (ins->aux_width == 8u)
                             ? ((ins->op == MI_RV32_FCVT_F_W) ? "l" : "lu")
                             : ((ins->op == MI_RV32_FCVT_F_W) ? "w" : "wu");
            fprintf(out, "\tfcvt.%c.%s %s, %s\n", (ins->width == 4u) ? 's' : 'd', it,
                    fp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_RV32_FCVT_W_F:
        case MI_RV32_FCVT_WU_F: {
            const char *it = (ins->aux_width == 8u)
                             ? ((ins->op == MI_RV32_FCVT_W_F) ? "l" : "lu")
                             : ((ins->op == MI_RV32_FCVT_W_F) ? "w" : "wu");
            fprintf(out, "\tfcvt.%s.%c %s, %s, rtz\n", it, (ins->width == 4u) ? 's' : 'd',
                    gp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_RV32_FENCE: {
            rv64_vstate_reset(&ctx->vstate);
            const char *fs = rv_fence_str((PirMemOrder)ins->aux_id);
            if (fs) fputs(fs, out);
            return;
        }

        case MI_RV32_ATOMIC_RMW: {
            rv64_vstate_reset(&ctx->vstate);
            const char *d = gp_name(ins->ops[0].u.preg);
            const char *p = gp_name(ins->ops[1].u.preg);
            const char *v = gp_name(ins->ops[2].u.preg);
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            if (ins->width == 4u || ins->width == 8u) {
                char suf = (ins->width == 4u) ? 'w' : 'd';
                if (rop == PIR_RMW_SUB) {
                    fprintf(out, "\tneg %s, %s\n", gp_name(RV32_SCRATCH_GP0), v);
                    fprintf(out, "\tamoadd.%c.aqrl %s, %s, (%s)\n", suf, d, gp_name(RV32_SCRATCH_GP0), p);
                } else {
                    const char *amo = (rop == PIR_RMW_XCHG) ? "amoswap"
                                    : (rop == PIR_RMW_ADD)  ? "amoadd"
                                    : (rop == PIR_RMW_AND)  ? "amoand"
                                    : (rop == PIR_RMW_OR)   ? "amoor" : "amoxor";
                    fprintf(out, "\t%s.%c.aqrl %s, %s, (%s)\n", amo, suf, d, v, p);
                }
            } else {
                /* Sub-word (1B / 2B) atomic RMW via 32-bit lr.w/sc.w on aligned word.
                 * Operands are pinned to a0/a1/a2; t4/t5/t6 (SCRATCH_GP0..2) are free.
                 * Preserve a5..a7 across the loop in case they hold live values. */
                uint32_t seq = ctx->local_lbl_seq++;
                const char *t_al = gp_name(RV32_SCRATCH_GP0); /* aligned addr */
                const char *t_sh = gp_name(RV32_SCRATCH_GP1); /* bit shift */
                const char *t_mk = gp_name(RV32_SCRATCH_GP2); /* shifted mask */
                uint32_t raw_mask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                fprintf(out, "\taddi sp, sp, -32\n");
                fprintf(out, "\tsd a5, 0(sp)\n\tsd a6, 8(sp)\n\tsd a7, 16(sp)\n");
                fprintf(out, "\tandi %s, %s, -4\n", t_al, p);
                fprintf(out, "\tandi %s, %s, 3\n", t_sh, p);
                fprintf(out, "\tslli %s, %s, 3\n", t_sh, t_sh);
                fprintf(out, "\tli %s, %u\n", t_mk, raw_mask);
                fprintf(out, "\tsllw %s, %s, %s\n", t_mk, t_mk, t_sh);
                fprintf(out, "%srmw_%u:\n", lp, seq);
                fprintf(out, "\tlr.w.aqrl %s, (%s)\n", d, t_al);
                fprintf(out, "\tsrlw a5, %s, %s\n", d, t_sh);
                fprintf(out, "\tli a6, %u\n", raw_mask);
                fprintf(out, "\tand a5, a5, a6\n");
                if (rop == PIR_RMW_XCHG) {
                    fprintf(out, "\tmv a7, %s\n", v);
                } else {
                    const char *rmn = rv_rmw_alu_mnem(rop, true);
                    if (rmn) fprintf(out, "\t%s a7, a5, %s\n", rmn, v);
                }
                fprintf(out, "\tand a7, a7, a6\n");
                fprintf(out, "\tsllw a7, a7, %s\n", t_sh);
                fprintf(out, "\tnot a6, %s\n", t_mk);
                fprintf(out, "\tand a6, %s, a6\n", d);
                fprintf(out, "\tor a7, a6, a7\n");
                fprintf(out, "\tsc.w.aqrl a6, a7, (%s)\n", t_al);
                fprintf(out, "\tbnez a6, %srmw_%u\n", lp, seq);
                fprintf(out, "\tmv %s, a5\n", d);
                fprintf(out, "\tld a5, 0(sp)\n\tld a6, 8(sp)\n\tld a7, 16(sp)\n");
                fprintf(out, "\taddi sp, sp, 32\n");
            }
            return;
        }

        case MI_RV32_ATOMIC_CAS: {
            rv64_vstate_reset(&ctx->vstate);
            const char *d_old = gp_name(ins->ops[0].u.preg);
            const char *d_ok  = gp_name(ins->ops[1].u.preg);
            const char *p     = gp_name(ins->ops[2].u.preg);
            const char *exp   = gp_name(ins->ops[3].u.preg);
            const char *des   = gp_name(ins->ops[4].u.preg);
            uint32_t seq = ctx->local_lbl_seq++;
            if (ins->width == 4u || ins->width == 8u) {
                char suf = (ins->width == 4u) ? 'w' : 'd';
                fprintf(out, "%scas_lp_%u:\n", lp, seq);
                fprintf(out, "\tlr.%c.aqrl %s, (%s)\n", suf, d_old, p);
                fprintf(out, "\tbne %s, %s, %scas_fail_%u\n", d_old, exp, lp, seq);
                fprintf(out, "\tsc.%c.aqrl %s, %s, (%s)\n", suf, gp_name(RV32_SCRATCH_GP0), des, p);
                fprintf(out, "\tbnez %s, %scas_lp_%u\n", gp_name(RV32_SCRATCH_GP0), lp, seq);
                fprintf(out, "\tli %s, 1\n", d_ok);
                fprintf(out, "\tj %scas_done_%u\n", lp, seq);
                fprintf(out, "%scas_fail_%u:\n", lp, seq);
                fprintf(out, "\tli %s, 0\n", d_ok);
                fprintf(out, "%scas_done_%u:\n", lp, seq);
            } else {
                const char *t_al = gp_name(RV32_SCRATCH_GP0);
                const char *t_sh = gp_name(RV32_SCRATCH_GP1);
                const char *t_mk = gp_name(RV32_SCRATCH_GP2);
                uint32_t raw_mask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                fprintf(out, "\taddi sp, sp, -32\n");
                fprintf(out, "\tsd a5, 0(sp)\n\tsd a6, 8(sp)\n\tsd a7, 16(sp)\n");
                fprintf(out, "\tandi %s, %s, -4\n", t_al, p);
                fprintf(out, "\tandi %s, %s, 3\n", t_sh, p);
                fprintf(out, "\tslli %s, %s, 3\n", t_sh, t_sh);
                fprintf(out, "\tli %s, %u\n", t_mk, raw_mask);
                fprintf(out, "\tsllw %s, %s, %s\n", t_mk, t_mk, t_sh);
                fprintf(out, "%scas_lp_%u:\n", lp, seq);
                fprintf(out, "\tlr.w.aqrl a5, (%s)\n", t_al);
                fprintf(out, "\tsrlw %s, a5, %s\n", d_old, t_sh);
                fprintf(out, "\tli a6, %u\n", raw_mask);
                fprintf(out, "\tand %s, %s, a6\n", d_old, d_old);
                fprintf(out, "\tbne %s, %s, %scas_fail_%u\n", d_old, exp, lp, seq);
                fprintf(out, "\tand a7, %s, a6\n", des);
                fprintf(out, "\tsllw a7, a7, %s\n", t_sh);
                fprintf(out, "\tnot a6, %s\n", t_mk);
                fprintf(out, "\tand a5, a5, a6\n");
                fprintf(out, "\tor a7, a5, a7\n");
                fprintf(out, "\tsc.w.aqrl a6, a7, (%s)\n", t_al);
                fprintf(out, "\tbnez a6, %scas_lp_%u\n", lp, seq);
                fprintf(out, "\tli %s, 1\n", d_ok);
                fprintf(out, "\tj %scas_done_%u\n", lp, seq);
                fprintf(out, "%scas_fail_%u:\n", lp, seq);
                fprintf(out, "\tli %s, 0\n", d_ok);
                fprintf(out, "%scas_done_%u:\n", lp, seq);
                fprintf(out, "\tld a5, 0(sp)\n\tld a6, 8(sp)\n\tld a7, 16(sp)\n");
                fprintf(out, "\taddi sp, sp, 32\n");
            }
            return;
        }

        case MI_RV32_J:
            fprintf(out, "\tj %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_RV32_BCC: {
            bool swap = false;
            MCond cc = ins->ops[2].u.cond;
            uint32_t tgt = redir_blk(ctx, ins->ops[3].u.block_id);
            if (!rv64_branch_needs_relax(ctx->blk_est_word, ctx->nblocks, ctx->cur_blk, tgt,
                                         ctx->need_branch_relax)) {
                const char *mn = pir_asm_rv_bcc_mnem(cc, &swap);
                MPReg a = swap ? ins->ops[1].u.preg : ins->ops[0].u.preg;
                MPReg b = swap ? ins->ops[0].u.preg : ins->ops[1].u.preg;
                fprintf(out, "\t%s %s, %s, %sF%u_B%u\n", mn, gp_name(a), gp_name(b), lp, mf->fn_index, tgt);
            } else {
                MCond inv = pir_asm_invert_cond(cc);
                const char *mn = pir_asm_rv_bcc_mnem(inv, &swap);
                MPReg a = swap ? ins->ops[1].u.preg : ins->ops[0].u.preg;
                MPReg b = swap ? ins->ops[0].u.preg : ins->ops[1].u.preg;
                uint32_t seq = ctx->local_lbl_seq++;
                fprintf(out, "\t%s %s, %s, %sbr_%u\n", mn, gp_name(a), gp_name(b), lp, seq);
                fprintf(out, "\tj %sF%u_B%u\n", lp, mf->fn_index, tgt);
                fprintf(out, "%sbr_%u:\n", lp, seq);
            }
            return;
        }

        case MI_RV32_CALL: {
            rv64_vstate_reset(&ctx->vstate);
            const char *cname = ins->ops[0].u.sym.name;
            if (!pir_asm_rv_needs_sym_quote(cname) && pir_asm_is_bare_ident(cname, true, true)) {
                fputs("\tcall ", out);
                pir_asm_emit_sym(out, target, cname, NULL, pir_asm_rv_needs_sym_quote);
                fputc('\n', out);
            } else {
                uint32_t seq = ctx->local_lbl_seq++;
                fprintf(out, "%sC%u_%u:\n", lp, mf->fn_index, seq);
                if (pir_os_is_elf_unix(target->os)) {
                    fputs("\tauipc ra, %got_pcrel_hi(", out);
                    pir_asm_emit_sym(out, target, cname, NULL, pir_asm_rv_needs_sym_quote);
                    fputs(")\n", out);
                    fprintf(out, "\tld ra, %%pcrel_lo(%sC%u_%u)(ra)\n", lp, mf->fn_index, seq);
                    fputs("\tjalr ra, 0(ra)\n", out);
                } else {
                    fputs("\tauipc ra, %pcrel_hi(", out);
                    pir_asm_emit_sym(out, target, cname, NULL, pir_asm_rv_needs_sym_quote);
                    fputs(")\n", out);
                    fprintf(out, "\tjalr ra, %%pcrel_lo(%sC%u_%u)(ra)\n", lp, mf->fn_index, seq);
                }
            }
            return;
        }

        case MI_RV32_CALL_IND:
            rv64_vstate_reset(&ctx->vstate);
            fprintf(out, "\tjalr ra, %s, 0\n", gp_name(ins->ops[0].u.preg));
            return;

        case MI_RV32_SWITCH_TBL: {
            MPReg idx_reg   = ins->ops[0].u.preg;
            const char *idx = gp_name(idx_reg);
            uint32_t jtid   = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            MPReg sc0 = (idx_reg == RV32_SCRATCH_GP1) ? RV32_SCRATCH_GP0 : RV32_SCRATCH_GP1;
            MPReg sc1 = (idx_reg == RV32_SCRATCH_GP2) ? RV32_SCRATCH_GP0 : RV32_SCRATCH_GP2;
            const char *t0  = gp_name(sc0);
            const char *t1  = gp_name(sc1);
            if (!jt->skip_bounds_check) {
                uint32_t def_b = redir_blk(ctx, jt->default_blk);
                fprintf(out, "\tli %s, %u\n", t0, jt->num_entries);
                if (!rv64_branch_needs_relax(ctx->blk_est_word, ctx->nblocks, ctx->cur_blk, def_b,
                                             ctx->need_branch_relax)) {
                    fprintf(out, "\tbgeu %s, %s, %sF%u_B%u\n", idx, t0, lp, mf->fn_index, def_b);
                } else {
                    uint32_t seq = ctx->local_lbl_seq++;
                    fprintf(out, "\tbltu %s, %s, %ssw_%u\n", idx, t0, lp, seq);
                    fprintf(out, "\tj %sF%u_B%u\n", lp, mf->fn_index, def_b);
                    fprintf(out, "%ssw_%u:\n", lp, seq);
                }
            }
            if (!pir_os_is_elf_unix(target->os)) {
                /* Bare-metal medany: 2 insns & 2 cycles shorter than PIC table-relative load! */
                uint32_t pc_seq = ctx->local_lbl_seq++;
                fprintf(out, "\tslli %s, %s, 3\n", t0, idx);
                fprintf(out, "%sjtp_%u:\n", lp, pc_seq);
                fprintf(out, "\tauipc %s, %%pcrel_hi(%sF%u_JT%u)\n", t1, lp, mf->fn_index, jtid);
                fprintf(out, "\tadd %s, %s, %s\n", t0, t1, t0);
                fprintf(out, "\tld %s, %%pcrel_lo(%sjtp_%u)(%s)\n", t0, lp, pc_seq, t0);
                fprintf(out, "\tjr %s\n", t0);
            } else {
                fprintf(out, "\tslli %s, %s, 2\n", t0, idx);
                fprintf(out, "\tlla %s, %sF%u_JT%u\n", t1, lp, mf->fn_index, jtid);
                fprintf(out, "\tadd %s, %s, %s\n", t0, t1, t0);
                fprintf(out, "\tlw %s, 0(%s)\n", t0, t0);
                fprintf(out, "\tadd %s, %s, %s\n", t0, t1, t0);
                fprintf(out, "\tjr %s\n", t0);
            }
            return;
        }

        case MI_RV32_RET:
            fprintf(out, "\tret\n");
            return;

        case MI_RV32_UNIMP:
            fprintf(out, "\tunimp\n");
            return;

        /* ---- RVV 1.0 (VLEN=128/256/512 fixed-width vector instructions) ---- */

        case MI_VEC_LD:
        case MI_VEC_ST: {
            bool is_ld = (ins->op == MI_VEC_LD);
            uint32_t vr = rv64_vnum(ins->ops[0].u.preg);
            MPReg base = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            MPReg stride_reg = (ins->op_count >= 4u && ins->ops[3].kind == MOP_PREG)
                               ? ins->ops[3].u.preg : MREG_NONE;
            MPReg addr = base;
            if (disp != 0) {
                MPReg sc = rv64_pick_gp_tmp(base, stride_reg);
                if (disp >= -2048 && disp <= 2047) {
                    fprintf(out, "\taddi %s, %s, %" PRId64 "\n", gp_name(sc), gp_name(base), disp);
                } else {
                    fprintf(out, "\tli %s, %" PRId64 "\n", gp_name(sc), disp);
                    fprintf(out, "\tadd %s, %s, %s\n", gp_name(sc), gp_name(base), gp_name(sc));
                }
                addr = sc;
            }
            uint32_t vl = 0u, sew = 0u, wf3 = 0u;
            uint8_t lmul = RV64_LMUL_M1;
            bool reused = false;
            rv64_vec_ldst_resolve(mf, ins, &ctx->vstate, &reused, &vl, &sew, &lmul, &wf3);
            if (!reused) {
                emit_vsetvl2(ctx, vl, sew, lmul, false, addr, stride_reg);
            }
            if (ins->op_count >= 4u) {
                MPReg sc_st;
                if (stride_reg != MREG_NONE) {
                    sc_st = stride_reg;
                } else {
                    int64_t stride = ins->ops[3].u.imm;
                    sc_st = rv64_pick_gp_tmp(addr, base);
                    fprintf(out, "\tli %s, %" PRId64 "\n", gp_name(sc_st), stride);
                }
                const char *mn = is_ld
                    ? ((wf3 == 5u) ? "vlse16.v" : (wf3 == 6u) ? "vlse32.v" : (wf3 == 7u) ? "vlse64.v" : "vlse8.v")
                    : ((wf3 == 5u) ? "vsse16.v" : (wf3 == 6u) ? "vsse32.v" : (wf3 == 7u) ? "vsse64.v" : "vsse8.v");
                fprintf(out, "\t%s %s, (%s), %s\n", mn,
                        vec_name_raw(vr), gp_name(addr), gp_name(sc_st));
                return;
            }
            const char *mn = is_ld
                ? ((wf3 == 5u) ? "vle16.v" : (wf3 == 6u) ? "vle32.v" : (wf3 == 7u) ? "vle64.v" : "vle8.v")
                : ((wf3 == 5u) ? "vse16.v" : (wf3 == 6u) ? "vse32.v" : (wf3 == 7u) ? "vse64.v" : "vse8.v");
            fprintf(out, "\t%s %s, (%s)\n", mn,
                    vec_name_raw(vr), gp_name(addr));
            return;
        }

        case MI_VEC_ZERO: {
            uint32_t vd = rv64_vnum(ins->ops[0].u.preg);
            if (rv64_is_lmul2_arr(mf, ins->arr, ins->width)) {
                emit_vsetvl(ctx, 8u, 32u, RV64_LMUL_M2, false, MREG_NONE);
            } else {
                uint32_t nb = (ins->width >= 16u) ? (uint32_t)ins->width : 16u;
                emit_vsetvl(ctx, nb, 8u, RV64_LMUL_M1, false, MREG_NONE);
            }
            fprintf(out, "\tvmv.v.i %s, 0\n", vec_name_raw(vd));
            return;
        }

        case MI_VEC_SPLAT: {
            uint32_t vd = rv64_vnum(ins->ops[0].u.preg);
            uint32_t vl = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2 : RV64_LMUL_M1;
            MPReg avoid = (ins->aux_id == 0u) ? ins->ops[1].u.preg : MREG_NONE;
            emit_vsetvl(ctx, vl, sew, lmul, false, avoid);
            if (ins->aux_id != 0u) {
                fprintf(out, "\tvfmv.v.f %s, %s\n", vec_name_raw(vd), fp_name(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\tvmv.v.x %s, %s\n", vec_name_raw(vd), gp_name(ins->ops[1].u.preg));
            }
            return;
        }

        case MI_VEC_EXTRACT: {
            uint32_t vs = rv64_vnum(ins->ops[1].u.preg);
            uint32_t lane = (uint32_t)ins->ops[2].u.imm;
            uint32_t vl = pir_isel_vec_arr_lanes(ins->arr);
            uint8_t eb = pir_isel_vec_arr_elem_bytes(ins->arr);
            uint32_t sew = (uint32_t)eb * 8u;
            emit_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
            if (ins->aux_id >= 2u && ins->aux_id <= 5u) {
                /* Fused integer horizontal vector reduction: vred{sum,and,or,xor}.vs + vmv.x.s */
                uint32_t acc_v = (vs != 0u) ? 0u : 30u;
                const char *rd = gp_name(ins->ops[0].u.preg);
                const char *rmn = (ins->aux_id == 2u) ? "vredsum.vs"
                                : (ins->aux_id == 3u) ? "vredand.vs"
                                : (ins->aux_id == 4u) ? "vredor.vs" : "vredxor.vs";
                if (ins->aux_id == 3u) {
                    fprintf(out, "\tvmv.v.i %s, -1\n", vec_name_raw(acc_v));
                } else {
                    fprintf(out, "\tvmv.s.x %s, zero\n", vec_name_raw(acc_v));
                }
                fprintf(out, "\t%s %s, %s, %s\n", rmn,
                        vec_name_raw(acc_v), vec_name_raw(vs), vec_name_raw(acc_v));
                fprintf(out, "\tvmv.x.s %s, %s\n", rd, vec_name_raw(acc_v));
                if (!ins->is_signed) {
                    if (eb == 1u) {
                        fprintf(out, "\tandi %s, %s, 255\n", rd, rd);
                    } else if (eb == 2u) {
                        fprintf(out, "\tslli %s, %s, 48\n\tsrli %s, %s, 48\n", rd, rd, rd, rd);
                    } else if (eb == 4u) {
                        fprintf(out, "\tslli %s, %s, 32\n\tsrli %s, %s, 32\n", rd, rd, rd, rd);
                    }
                }
                return;
            }
            uint32_t src_v = vs;
            if (lane > 0u) {
                if (lane <= 31u) {
                    fprintf(out, "\tvslidedown.vi v0, %s, %u\n", vec_name_raw(vs), lane);
                } else {
                    MPReg tmp = rv64_pick_gp_tmp(MREG_NONE, MREG_NONE);
                    fprintf(out, "\tli %s, %u\n", gp_name(tmp), lane);
                    fprintf(out, "\tvslidedown.vx v0, %s, %s\n", vec_name_raw(vs), gp_name(tmp));
                }
                src_v = 0u;
            }
            if (ins->aux_id == 1u) {
                fprintf(out, "\tvfmv.f.s %s, %s\n", fp_name(ins->ops[0].u.preg), vec_name_raw(src_v));
            } else {
                const char *rd = gp_name(ins->ops[0].u.preg);
                fprintf(out, "\tvmv.x.s %s, %s\n", rd, vec_name_raw(src_v));
                if (!ins->is_signed) {
                    if (eb == 1u) {
                        fprintf(out, "\tandi %s, %s, 255\n", rd, rd);
                    } else if (eb == 2u) {
                        fprintf(out, "\tslli %s, %s, 48\n\tsrli %s, %s, 48\n", rd, rd, rd, rd);
                    } else if (eb == 4u) {
                        fprintf(out, "\tslli %s, %s, 32\n\tsrli %s, %s, 32\n", rd, rd, rd, rd);
                    }
                }
            }
            return;
        }

        case MI_VEC_INSERT: {
            uint32_t vd = rv64_vnum(ins->ops[0].u.preg);
            uint32_t vs = rv64_vnum(ins->ops[1].u.preg);
            MPReg elem = ins->ops[2].u.preg;
            uint32_t lane = (uint32_t)ins->ops[3].u.imm;
            uint32_t vl = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            MPReg avoid = (ins->aux_id == 0u) ? elem : MREG_NONE;
            MPReg tmp_gp = rv64_pick_gp_tmp(avoid, MREG_NONE);
            uint64_t mask_bit = UINT64_C(1) << (lane & 63u);
            fprintf(out, "\tli %s, %" PRId64 "\n", gp_name(tmp_gp), (int64_t)mask_bit);
            emit_vsetvl(ctx, 1u, 64u, RV64_LMUL_M1, false, avoid);
            fprintf(out, "\tvmv.s.x v0, %s\n", gp_name(tmp_gp));
            emit_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, avoid);
            if (ins->aux_id != 0u) {
                fprintf(out, "\tvfmerge.vfm %s, %s, %s, v0\n",
                        vec_name_raw(vd), vec_name_raw(vs), fp_name(elem));
            } else {
                fprintf(out, "\tvmerge.vxm %s, %s, %s, v0\n",
                        vec_name_raw(vd), vec_name_raw(vs), gp_name(elem));
            }
            return;
        }

        case MI_VEC_SHUFFLE: {
            uint32_t dst = rv64_vnum(ins->ops[0].u.preg);
            uint32_t va  = rv64_vnum(ins->ops[1].u.preg);
            uint32_t vb  = rv64_vnum(ins->ops[2].u.preg);
            uint32_t nb  = (ins->width > 16u) ? (uint32_t)ins->width : 16u;
            const char *gp_t = gp_name(RV32_SCRATCH_GP2);

            /* Direct pure slide-up (concat lo in dst + hi in va) or slide-down (upper-half extract). */
            if (ins->aux_width > 0u) {
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
                uint32_t k   = ins->aux_width;
                if (ins->aux_id == 2u) {
                    /* RVV LMUL=m2 pair merge: (lo=va, hi=vb) -> even-pair dst (vl=8, e32, m2). */
                    if (dst != 30u) {
                        uint32_t src_hi = vb;
                        if (vb == dst || vb == dst + 1u || (vb & 1u) != 0u) {
                            uint32_t tmp_hi = (va != 30u) ? 30u : 0u;
                            fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(tmp_hi), vec_name_raw(vb));
                            src_hi = tmp_hi;
                        }
                        if (dst != va) {
                            fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(dst), vec_name_raw(va));
                        }
                        emit_vsetvl(ctx, 8u, 32u, RV64_LMUL_M2, false, MREG_NONE);
                        fprintf(out, "\tvslideup.vi %s, %s, 4\n", vec_name_raw(dst), vec_name_raw(src_hi));
                    } else {
                        if (dst != va) {
                            fprintf(out, "\tvmv1r.v v30, %s\n", vec_name_raw(va));
                        }
                        uint32_t src_hi = vb;
                        if ((vb & 1u) != 0u) {
                            fprintf(out, "\tvmv1r.v v0, %s\n", vec_name_raw(vb));
                            src_hi = 0u;
                        }
                        emit_vsetvl(ctx, 8u, 32u, RV64_LMUL_M2, false, MREG_NONE);
                        fprintf(out, "\tvslideup.vi v30, %s, 4\n", vec_name_raw(src_hi));
                    }
                    return;
                }
                if (ins->aux_id == 3u) {
                    /* RVV LMUL=m2 pair half extract: aux_width==1 -> lo[0..3], aux_width==4 -> hi[4..7]. */
                    if (k == 1u) {
                        if (dst != va) {
                            fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(dst), vec_name_raw(va));
                        }
                    } else {
                        emit_vsetvl(ctx, 4u, 32u, RV64_LMUL_M2, false, MREG_NONE);
                        fprintf(out, "\tvslidedown.vi v30, %s, 4\n", vec_name_raw(va));
                        if (dst != 30u) {
                            fprintf(out, "\tvmv1r.v %s, v30\n", vec_name_raw(dst));
                        }
                    }
                    return;
                }
                if (ins->aux_id == 1u) {
                    /* vslideup.vi dst, src, k: RVV forbids dst == src. */
                    uint32_t src = va;
                    if (dst == src) {
                        uint32_t tmp = (0u != dst) ? 0u : 30u;
                        fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(tmp), vec_name_raw(src));
                        src = tmp;
                    }
                    emit_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                    if (k <= 31u) {
                        fprintf(out, "\tvslideup.vi %s, %s, %u\n",
                                vec_name_raw(dst), vec_name_raw(src), k);
                    } else {
                        fprintf(out, "\tli %s, %u\n", gp_t, k);
                        fprintf(out, "\tvslideup.vx %s, %s, %s\n",
                                vec_name_raw(dst), vec_name_raw(src), gp_t);
                    }
                    return;
                }
                emit_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                if (k <= 31u) {
                    fprintf(out, "\tvslidedown.vi %s, %s, %u\n",
                            vec_name_raw(dst), vec_name_raw(va), k);
                } else {
                    fprintf(out, "\tli %s, %u\n", gp_t, k);
                    fprintf(out, "\tvslidedown.vx %s, %s, %s\n",
                            vec_name_raw(dst), vec_name_raw(va), gp_t);
                }
                return;
            }

            /* Fast path: register-only RVV identity, broadcast, and cyclic rotate / concat-slide. */
            uint32_t skind = 0u, seb = 0u, slanes = 0u, sk = 0u;
            bool sa_vb = false, sb_vb = false;
            if (rv64_match_slide_shuffle(mf, ins, &skind, &seb, &slanes, &sk, &sa_vb, &sb_vb)) {
                uint32_t sa  = sa_vb ? vb : va;
                uint32_t sb  = sb_vb ? vb : va;
                uint32_t sew = seb * 8u;
                if (skind == 1u) {
                    if (dst != sa) {
                        fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(dst), vec_name_raw(sa));
                    }
                    return;
                }
                if (skind == 2u) {
                    /* vrgather cannot overlap vd with vs2 */
                    uint32_t d = dst;
                    if (d == sa) {
                        if (0u != sa) d = 0u;
                        else if (30u != sa) d = 30u;
                        else d = 31u;
                    }
                    emit_vsetvl(ctx, slanes, sew, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                    if (sk <= 31u) {
                        fprintf(out, "\tvrgather.vi %s, %s, %u\n",
                                vec_name_raw(d), vec_name_raw(sa), sk);
                    } else {
                        fprintf(out, "\tli %s, %u\n", gp_t, sk);
                        fprintf(out, "\tvrgather.vx %s, %s, %s\n",
                                vec_name_raw(d), vec_name_raw(sa), gp_t);
                    }
                    if (d != dst) {
                        fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(dst), vec_name_raw(d));
                    }
                    return;
                }
                /* skind == 3u: [sa[k..N-1], sb[0..k-1]] via vslidedown + vslideup.
                 * vslideup requires d != sb (vslidedown permits d == sa). */
                uint32_t up = slanes - sk;
                uint32_t d  = dst;
                if (d == sb) {
                    if (0u != va && 0u != vb) d = 0u;
                    else if (30u != va && 30u != vb) d = 30u;
                    else d = 31u;
                }
                emit_vsetvl(ctx, slanes, sew, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                if (sk <= 31u) {
                    fprintf(out, "\tvslidedown.vi %s, %s, %u\n",
                            vec_name_raw(d), vec_name_raw(sa), sk);
                } else {
                    fprintf(out, "\tli %s, %u\n", gp_t, sk);
                    fprintf(out, "\tvslidedown.vx %s, %s, %s\n",
                            vec_name_raw(d), vec_name_raw(sa), gp_t);
                }
                if (up <= 31u) {
                    fprintf(out, "\tvslideup.vi %s, %s, %u\n",
                            vec_name_raw(d), vec_name_raw(sb), up);
                } else {
                    fprintf(out, "\tli %s, %u\n", gp_t, up);
                    fprintf(out, "\tvslideup.vx %s, %s, %s\n",
                            vec_name_raw(d), vec_name_raw(sb), gp_t);
                }
                if (d != dst) {
                    fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(dst), vec_name_raw(d));
                }
                return;
            }

            /* Fast path: register-only RVV interleave/deinterleave (zero .rodata / vrgather). */
            uint32_t ikind = 0u, ieb = 0u, ilanes = 0u;
            bool iswap = false;
            if (dst > 0u && dst < 30u && va > 0u && va < 30u && vb > 0u && vb < 30u &&
                rv64_match_interleave_shuffle(mf, ins, &ikind, &ieb, &ilanes, &iswap)) {
                uint32_t sa = iswap ? vb : va;
                uint32_t sb = iswap ? va : vb;
                uint32_t sew = ieb * 8u;
                uint32_t half = ilanes >> 1u;
                if (ieb == 8u) {
                    /* 2x64-bit [0,2] or [1,3] */
                    emit_vsetvl(ctx, 2u, 64u, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                    uint32_t d = (dst != sb) ? dst : 30u;
                    if (ikind == 1u) {
                        if (d != sa) fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(d), vec_name_raw(sa));
                        fprintf(out, "\tvslideup.vi %s, %s, 1\n", vec_name_raw(d), vec_name_raw(sb));
                    } else {
                        fprintf(out, "\tvslidedown.vi %s, %s, 1\n", vec_name_raw(d), vec_name_raw(sa));
                        fprintf(out, "\tvslidedown.vi v31, %s, 1\n", vec_name_raw(sb));
                        fprintf(out, "\tvslideup.vi %s, v31, 1\n", vec_name_raw(d));
                    }
                    if (d != dst) fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(dst), vec_name_raw(d));
                    return;
                }
                if (ikind == 1u || ikind == 2u) {
                    /* Deinterleave (uzp1/uzp2): narrowing shift right + vslideup */
                    uint32_t d = (dst != sb) ? dst : 30u;
                    emit_vsetvl(ctx, half, sew, RV64_LMUL_MF2, false, RV32_SCRATCH_GP2);
                    if (ikind == 1u) {
                        fprintf(out, "\tvnsrl.wi %s, %s, 0\n", vec_name_raw(d), vec_name_raw(sa));
                        fprintf(out, "\tvnsrl.wi v31, %s, 0\n", vec_name_raw(sb));
                    } else if (sew <= 16u) {
                        fprintf(out, "\tvnsrl.wi %s, %s, %u\n", vec_name_raw(d), vec_name_raw(sa), sew);
                        fprintf(out, "\tvnsrl.wi v31, %s, %u\n", vec_name_raw(sb), sew);
                    } else {
                        fprintf(out, "\tli %s, 32\n", gp_t);
                        fprintf(out, "\tvnsrl.wx %s, %s, %s\n", vec_name_raw(d), vec_name_raw(sa), gp_t);
                        fprintf(out, "\tvnsrl.wx v31, %s, %s\n", vec_name_raw(sb), gp_t);
                    }
                    emit_vsetvl(ctx, ilanes, sew, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                    if (half <= 31u) {
                        fprintf(out, "\tvslideup.vi %s, v31, %u\n", vec_name_raw(d), half);
                    } else {
                        fprintf(out, "\tli %s, %u\n", gp_t, half);
                        fprintf(out, "\tvslideup.vx %s, v31, %s\n", vec_name_raw(d), gp_t);
                    }
                    if (d != dst) fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(dst), vec_name_raw(d));
                    return;
                }
                /* Interleave (zip1/zip2): optional vslidedown + vzext.vf2 + vsll + vor.vv */
                uint32_t lo_reg = 30u;
                if (ikind == 4u) {
                    emit_vsetvl(ctx, half, sew, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                    if (half <= 31u) {
                        fprintf(out, "\tvslidedown.vi v30, %s, %u\n", vec_name_raw(sa), half);
                        fprintf(out, "\tvslidedown.vi v0, %s, %u\n", vec_name_raw(sb), half);
                    } else {
                        fprintf(out, "\tli %s, %u\n", gp_t, half);
                        fprintf(out, "\tvslidedown.vx v30, %s, %s\n", vec_name_raw(sa), gp_t);
                        fprintf(out, "\tvslidedown.vx v0, %s, %s\n", vec_name_raw(sb), gp_t);
                    }
                    emit_vsetvl(ctx, half, sew * 2u, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                    fprintf(out, "\tvzext.vf2 v31, v0\n");
                    fprintf(out, "\tvzext.vf2 v0, v30\n");
                    lo_reg = 0u;
                } else {
                    emit_vsetvl(ctx, half, sew * 2u, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
                    fprintf(out, "\tvzext.vf2 v30, %s\n", vec_name_raw(sa));
                    fprintf(out, "\tvzext.vf2 v31, %s\n", vec_name_raw(sb));
                }
                if (sew <= 16u) {
                    fprintf(out, "\tvsll.vi v31, v31, %u\n", sew);
                } else {
                    fprintf(out, "\tli %s, 32\n", gp_t);
                    fprintf(out, "\tvsll.vx v31, v31, %s\n", gp_t);
                }
                fprintf(out, "\tvor.vv %s, %s, v31\n", vec_name_raw(dst), vec_name_raw(lo_reg));
                return;
            }

            uint32_t seq = ctx->local_lbl_seq++;

            /* Pick t_res != {0, va, vb} and t_idx != {0, va, vb, t_res}. */
            uint32_t t_res = 0u, t_idx = 0u;
            bool save_res = false, save_idx = false;
            rv64_pick_shuffle_tmps(dst, va, vb, &t_res, &t_idx, &save_res, &save_idx);

            emit_vsetvl(ctx, nb, 8u, RV64_LMUL_M1, false, RV32_SCRATCH_GP2);
            if (save_res || save_idx) {
                fprintf(out, "\taddi sp, sp, -%u\n", nb * 2u);
                if (save_res) fprintf(out, "\tvse8.v %s, (sp)\n", vec_name_raw(t_res));
                if (save_idx) {
                    fprintf(out, "\taddi %s, sp, %u\n", gp_t, nb);
                    fprintf(out, "\tvse8.v %s, (%s)\n", vec_name_raw(t_idx), gp_t);
                }
            }
            fprintf(out, "\tlla %s, %sVS_%u_%u\n", gp_t, lp, mf->fn_index, seq);
            fprintf(out, "\tvle8.v %s, (%s)\n", vec_name_raw(t_idx), gp_t);
            fprintf(out, "\tvrgather.vv %s, %s, %s\n",
                    vec_name_raw(t_res), vec_name_raw(va), vec_name_raw(t_idx));
            if (nb <= 16u) {
                fprintf(out, "\tvmsgtu.vi v0, %s, 15\n", vec_name_raw(t_idx));
                fprintf(out, "\tvadd.vi %s, %s, -16\n", vec_name_raw(t_idx), vec_name_raw(t_idx));
            } else {
                fprintf(out, "\tli %s, %u\n", gp_t, nb - 1u);
                fprintf(out, "\tvmsgtu.vx v0, %s, %s\n", vec_name_raw(t_idx), gp_t);
                fprintf(out, "\tli %s, %u\n", gp_t, nb);
                fprintf(out, "\tvsub.vx %s, %s, %s\n", vec_name_raw(t_idx), vec_name_raw(t_idx), gp_t);
            }
            emit_vsetvl(ctx, nb, 8u, RV64_LMUL_M1, true, MREG_NONE);
            fprintf(out, "\tvrgather.vv %s, %s, %s, v0.t\n",
                    vec_name_raw(t_res), vec_name_raw(vb), vec_name_raw(t_idx));
            if (t_res != dst) {
                fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(dst), vec_name_raw(t_res));
            }
            if (save_res || save_idx) {
                if (save_res) fprintf(out, "\tvle8.v %s, (sp)\n", vec_name_raw(t_res));
                if (save_idx) {
                    fprintf(out, "\taddi %s, sp, %u\n", gp_t, nb);
                    fprintf(out, "\tvle8.v %s, (%s)\n", vec_name_raw(t_idx), gp_t);
                }
                fprintf(out, "\taddi sp, sp, %u\n", nb * 2u);
            }
            fprintf(out, "\t.section .rodata\n\t.p2align 4\n");
            fprintf(out, "%sVS_%u_%u:\n", lp, mf->fn_index, seq);
            if (nb <= 16u) {
                uint64_t lo = (uint64_t)ins->ops[3].u.imm;
                uint64_t hi = (uint64_t)ins->ops[4].u.imm;
                fprintf(out, "\t.quad 0x%016" PRIx64 "\n\t.quad 0x%016" PRIx64 "\n", lo, hi);
            } else {
                const MVecShufMask *sm = &mf->vec_shuf_masks.data[ins->aux_id];
                for (uint32_t off = 0u; off < nb; off += 8u) {
                    uint64_t q = 0u;
                    for (uint32_t b = 0u; b < 8u; ++b) {
                        q |= ((uint64_t)sm->bytes[off + b]) << (b * 8u);
                    }
                    fprintf(out, "\t.quad 0x%016" PRIx64 "\n", q);
                }
            }
            pir_asm_emit_section_directive(out, ctx->mod, target, mf->pir_fn->section,
                                           PIR_GSEG_DATA, false, false, true);
            return;
        }

        case MI_VEC_FMA: {
            uint32_t vd  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t vs2 = rv64_vnum(ins->ops[2].u.preg);
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2 : RV64_LMUL_M1;
            if (ins->aux_id == 2u) {
                MPReg rs1 = ins->ops[1].u.preg;
                emit_vsetvl(ctx, vl, sew, lmul, false, rs1);
                fprintf(out, "\tvmacc.vx %s, %s, %s\n",
                        vec_name_raw(vd), gp_name(rs1), vec_name_raw(vs2));
                return;
            }
            uint32_t vs1 = rv64_vnum(ins->ops[1].u.preg);
            emit_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
            fprintf(out, "\t%s %s, %s, %s\n",
                    (ins->aux_id == 1u) ? "vmacc.vv" : "vfmacc.vv",
                    vec_name_raw(vd), vec_name_raw(vs1), vec_name_raw(vs2));
            return;
        }

        case MI_VEC_WMACC: {
            uint32_t vd  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t vs2 = rv64_vnum(ins->ops[2].u.preg);
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 4u; /* narrow SEW = wide/2 */
            bool is_m2   = rv64_is_lmul2_arr(mf, ins->arr, ins->width);
            uint8_t lmul = is_m2 ? RV64_LMUL_M1 : RV64_LMUL_MF2;
            if (ins->aux_id == 4u || ins->aux_id == 5u) {
                /* Scalar-vector widening MAC/MUL: ops[1] is GP rs1, ops[2] is narrow vs2. */
                MPReg rs1 = ins->ops[1].u.preg;
                if (vd == vs2 || (is_m2 && vd + 1u == vs2)) {
                    uint32_t tmp = (0u != vd) ? 0u : 30u;
                    fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(tmp), vec_name_raw(vs2));
                    vs2 = tmp;
                }
                emit_vsetvl(ctx, vl, sew, lmul, false, rs1);
                if (ins->aux_id == 4u) {
                    fprintf(out, "\t%s %s, %s, %s\n",
                            ins->is_signed ? "vwmacc.vx" : "vwmaccu.vx",
                            vec_name_raw(vd), gp_name(rs1), vec_name_raw(vs2));
                } else {
                    fprintf(out, "\t%s %s, %s, %s\n",
                            ins->is_signed ? "vwmul.vx" : "vwmulu.vx",
                            vec_name_raw(vd), vec_name_raw(vs2), gp_name(rs1));
                }
                return;
            }
            uint32_t vs1 = rv64_vnum(ins->ops[1].u.preg);
            bool is_wv = (ins->aux_id == 3u); /* vwadd.wv: vs2 is wide (may alias vd), vs1 is narrow */
            bool ov1 = (vd == vs1 || (is_m2 && vd + 1u == vs1));
            bool ov2 = (!is_wv && (vd == vs2 || (is_m2 && vd + 1u == vs2)));
            if (ov1) {
                uint32_t tmp1 = (0u != vd && (!is_m2 || 0u != vd + 1u) && 0u != vs1 && 0u != vs2) ? 0u
                              : (30u != vd && (!is_m2 || 30u != vd + 1u) && 30u != vs1 && 30u != vs2) ? 30u : 31u;
                fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(tmp1), vec_name_raw(vs1));
                if (!is_wv && vs2 == vs1) { vs2 = tmp1; ov2 = false; }
                vs1 = tmp1;
            }
            if (ov2) {
                uint32_t tmp2 = (0u != vd && (!is_m2 || 0u != vd + 1u) && 0u != vs1 && 0u != vs2) ? 0u
                              : (30u != vd && (!is_m2 || 30u != vd + 1u) && 30u != vs1 && 30u != vs2) ? 30u : 31u;
                fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(tmp2), vec_name_raw(vs2));
                vs2 = tmp2;
            }
            emit_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
            if (ins->aux_id == 1u) {
                fprintf(out, "\t%s %s, %s, %s\n",
                        ins->is_signed ? "vwmul.vv" : "vwmulu.vv",
                        vec_name_raw(vd), vec_name_raw(vs2), vec_name_raw(vs1));
            } else if (ins->aux_id == 2u) {
                fprintf(out, "\t%s %s, %s, %s\n",
                        ins->is_signed ? "vwadd.vv" : "vwaddu.vv",
                        vec_name_raw(vd), vec_name_raw(vs2), vec_name_raw(vs1));
            } else if (ins->aux_id == 3u) {
                fprintf(out, "\t%s %s, %s, %s\n",
                        ins->is_signed ? "vwadd.wv" : "vwaddu.wv",
                        vec_name_raw(vd), vec_name_raw(vs2), vec_name_raw(vs1));
            } else {
                fprintf(out, "\t%s %s, %s, %s\n",
                        ins->is_signed ? "vwmacc.vv" : "vwmaccu.vv",
                        vec_name_raw(vd), vec_name_raw(vs1), vec_name_raw(vs2));
            }
            return;
        }

        case MI_VEC_ADD:
        case MI_VEC_SUB:
        case MI_VEC_MUL:
        case MI_VEC_SHL:
        case MI_VEC_SHR:
        case MI_VEC_SAR:
        case MI_VEC_FADD:
        case MI_VEC_FSUB:
        case MI_VEC_FMUL:
        case MI_VEC_FDIV: {
            uint32_t vd  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t lhs = rv64_vnum(ins->ops[1].u.preg);
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2 : RV64_LMUL_M1;
            if (rv64_vec_op_is_imm(ins)) {
                bool is_uimm = false;
                Rv64VecBinopDesc bd = rv64_vec_int_vi_desc(ins->op, ins->aux_id, &is_uimm);
                emit_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
                if (is_uimm) {
                    fprintf(out, "\t%s %s, %s, %u\n", bd.mnem,
                            vec_name_raw(vd), vec_name_raw(lhs), (uint32_t)ins->ops[2].u.imm & 31u);
                } else {
                    fprintf(out, "\t%s %s, %s, %" PRId64 "\n", bd.mnem,
                            vec_name_raw(vd), vec_name_raw(lhs), ins->ops[2].u.imm);
                }
                return;
            }
            if (rv64_vec_op_is_vx(ins)) {
                MPReg rs1 = ins->ops[2].u.preg;
                Rv64VecBinopDesc bd = rv64_vec_int_vx_desc(ins->op, ins->aux_id);
                emit_vsetvl(ctx, vl, sew, lmul, false, rs1);
                fprintf(out, "\t%s %s, %s, %s\n", bd.mnem,
                        vec_name_raw(vd), vec_name_raw(lhs), gp_name(rs1));
                return;
            }
            uint32_t rhs = rv64_vnum(ins->ops[2].u.preg);
            Rv64VecBinopDesc bd = rv64_vec_binop_desc(ins->op);
            emit_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
            fprintf(out, "\t%s %s, %s, %s\n", bd.mnem,
                    vec_name_raw(vd), vec_name_raw(lhs), vec_name_raw(rhs));
            return;
        }

        case MI_VEC_NEG: {
            uint32_t vd  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t vs  = rv64_vnum(ins->ops[1].u.preg);
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2 : RV64_LMUL_M1;
            emit_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
            fprintf(out, "\tvrsub.vi %s, %s, 0\n", vec_name_raw(vd), vec_name_raw(vs));
            return;
        }

        case MI_VEC_AND:
        case MI_VEC_OR:
        case MI_VEC_XOR: {
            uint32_t vd  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t lhs = rv64_vnum(ins->ops[1].u.preg);
            bool is_m2   = rv64_is_lmul2_arr(mf, ins->arr, ins->width);
            uint8_t lmul = is_m2 ? RV64_LMUL_M2 : RV64_LMUL_M1;
            if (rv64_vec_op_is_imm(ins)) {
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
                Rv64VecBinopDesc bd = rv64_vec_int_vi_desc(ins->op, ins->aux_id, NULL);
                emit_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
                fprintf(out, "\t%s %s, %s, %" PRId64 "\n", bd.mnem,
                        vec_name_raw(vd), vec_name_raw(lhs), ins->ops[2].u.imm);
                return;
            }
            if (rv64_vec_op_is_vx(ins)) {
                MPReg rs1 = ins->ops[2].u.preg;
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
                Rv64VecBinopDesc bd = rv64_vec_int_vx_desc(ins->op, ins->aux_id);
                emit_vsetvl(ctx, vl, sew, lmul, false, rs1);
                fprintf(out, "\t%s %s, %s, %s\n", bd.mnem,
                        vec_name_raw(vd), vec_name_raw(lhs), gp_name(rs1));
                return;
            }
            uint32_t rhs = rv64_vnum(ins->ops[2].u.preg);
            const char *mn = (ins->op == MI_VEC_AND) ? "vand.vv"
                           : (ins->op == MI_VEC_OR)  ? "vor.vv" : "vxor.vv";
            if (is_m2) {
                emit_vsetvl(ctx, 8u, 32u, RV64_LMUL_M2, false, MREG_NONE);
            } else {
                uint32_t nb = (ins->width >= 16u) ? (uint32_t)ins->width : 16u;
                emit_vsetvl(ctx, nb, 8u, RV64_LMUL_M1, false, MREG_NONE);
            }
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    vec_name_raw(vd), vec_name_raw(lhs), vec_name_raw(rhs));
            return;
        }

        case MI_VEC_FNEG:
        case MI_VEC_FABS:
        case MI_VEC_FSQRT: {
            uint32_t vd  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t vs  = rv64_vnum(ins->ops[1].u.preg);
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            emit_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
            if (ins->op == MI_VEC_FSQRT) {
                fprintf(out, "\tvfsqrt.v %s, %s\n", vec_name_raw(vd), vec_name_raw(vs));
            } else {
                const char *mn = (ins->op == MI_VEC_FNEG) ? "vfsgnjn.vv" : "vfsgnjx.vv";
                fprintf(out, "\t%s %s, %s, %s\n", mn,
                        vec_name_raw(vd), vec_name_raw(vs), vec_name_raw(vs));
            }
            return;
        }

        case MI_VEC_CMP: {
            uint32_t vd  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t lhs = rv64_vnum(ins->ops[1].u.preg);
            uint32_t rhs = rv64_vnum(ins->ops[2].u.preg);
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            Rv64VecCmpDesc cd = rv64_vec_icmp_desc(ins->ops[3].u.cond);
            uint32_t a = cd.swap ? rhs : lhs;
            uint32_t b = cd.swap ? lhs : rhs;
            emit_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
            fprintf(out, "\t%s v0, %s, %s\n", cd.mnem, vec_name_raw(a), vec_name_raw(b));
            fprintf(out, "\tvmv.v.i %s, 0\n", vec_name_raw(vd));
            fprintf(out, "\tvmerge.vim %s, %s, -1, v0\n", vec_name_raw(vd), vec_name_raw(vd));
            return;
        }

        case MI_VEC_SELECT: {
            bool is_m2 = rv64_is_lmul2_arr(mf, ins->arr, ins->width);
            if (ins->aux_id >= 1u && ins->aux_id <= 4u) {
                /* Native RVV integer vector min/max: vmin/vmax/vminu/vmaxu.{vv,vx} */
                uint32_t dst = rv64_vnum(ins->ops[0].u.preg);
                uint32_t vs2 = rv64_vnum(ins->ops[1].u.preg);
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t eb  = pir_isel_vec_arr_elem_bytes(ins->arr);
                uint8_t lmul = is_m2 ? RV64_LMUL_M2
                             : (eb * vl == 8u) ? RV64_LMUL_MF2 : RV64_LMUL_M1;
                if (rv64_vec_op_is_vx(ins)) {
                    MPReg rs1 = ins->ops[2].u.preg;
                    const char *mn = (ins->aux_id == 1u) ? "vmin.vx"
                                   : (ins->aux_id == 2u) ? "vmax.vx"
                                   : (ins->aux_id == 3u) ? "vminu.vx" : "vmaxu.vx";
                    emit_vsetvl(ctx, vl, eb * 8u, lmul, false, rs1);
                    fprintf(out, "\t%s %s, %s, %s\n", mn,
                            vec_name_raw(dst), vec_name_raw(vs2), gp_name(rs1));
                    return;
                }
                uint32_t vs1 = rv64_vnum(ins->ops[2].u.preg);
                const char *mn = (ins->aux_id == 1u) ? "vmin.vv"
                               : (ins->aux_id == 2u) ? "vmax.vv"
                               : (ins->aux_id == 3u) ? "vminu.vv" : "vmaxu.vv";
                emit_vsetvl(ctx, vl, eb * 8u, lmul, false, MREG_NONE);
                fprintf(out, "\t%s %s, %s, %s\n", mn,
                        vec_name_raw(dst), vec_name_raw(vs2), vec_name_raw(vs1));
                return;
            }
            if (ins->aux_id == 5u) {
                /* Fused int vector cmp + select: vms*.vv v0, lhs, rhs; vmerge.vvm dst, fv, tv, v0 */
                uint32_t dst = rv64_vnum(ins->ops[0].u.preg);
                uint32_t lhs = rv64_vnum(ins->ops[1].u.preg);
                uint32_t rhs = rv64_vnum(ins->ops[2].u.preg);
                MCond cc     = ins->ops[3].u.cond;
                uint32_t tv  = rv64_vnum(ins->ops[4].u.preg);
                uint32_t fv  = rv64_vnum(ins->ops[5].u.preg);
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t eb  = pir_isel_vec_arr_elem_bytes(ins->arr);
                uint8_t lmul = is_m2 ? RV64_LMUL_M2
                             : (eb * vl == 8u) ? RV64_LMUL_MF2 : RV64_LMUL_M1;
                Rv64VecCmpDesc cd = rv64_vec_icmp_desc(cc);
                uint32_t a = cd.swap ? rhs : lhs;
                uint32_t b = cd.swap ? lhs : rhs;
                emit_vsetvl(ctx, vl, eb * 8u, lmul, false, MREG_NONE);
                fprintf(out, "\t%s v0, %s, %s\n", cd.mnem, vec_name_raw(a), vec_name_raw(b));
                fprintf(out, "\tvmerge.vvm %s, %s, %s, v0\n",
                        vec_name_raw(dst), vec_name_raw(fv), vec_name_raw(tv));
                return;
            }
            /* Bitwise select: dst = fv ^ ((tv ^ fv) & mask), ZERO v0 mask constraints! */
            uint32_t dst  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t mask = rv64_vnum(ins->ops[1].u.preg);
            uint32_t tv   = rv64_vnum(ins->ops[2].u.preg);
            uint32_t fv   = rv64_vnum(ins->ops[3].u.preg);
            if (tv == fv) {
                if (dst != fv) {
                    fprintf(out, "\t%s %s, %s\n", is_m2 ? "vmv2r.v" : "vmv1r.v",
                            vec_name_raw(dst), vec_name_raw(fv));
                }
                return;
            }
            uint32_t nb = (ins->width >= 16u) ? (uint32_t)ins->width : 16u;
            emit_vsetvl(ctx, nb, 8u, RV64_LMUL_M1, false, MREG_NONE);
            if (dst != mask && dst != fv) {
                fprintf(out, "\tvxor.vv %s, %s, %s\n", vec_name_raw(dst), vec_name_raw(tv), vec_name_raw(fv));
                fprintf(out, "\tvand.vv %s, %s, %s\n", vec_name_raw(dst), vec_name_raw(dst), vec_name_raw(mask));
                fprintf(out, "\tvxor.vv %s, %s, %s\n", vec_name_raw(dst), vec_name_raw(dst), vec_name_raw(fv));
            } else {
                uint32_t tmp = tv;
                if (0u != dst && 0u != mask && 0u != fv && 0u != tv) tmp = 0u;
                else if (31u != dst && 31u != mask && 31u != fv && 31u != tv) tmp = 31u;
                else if (30u != dst && 30u != mask && 30u != fv && 30u != tv) tmp = 30u;
                fprintf(out, "\tvxor.vv %s, %s, %s\n", vec_name_raw(tmp), vec_name_raw(tv), vec_name_raw(fv));
                fprintf(out, "\tvand.vv %s, %s, %s\n", vec_name_raw(tmp), vec_name_raw(tmp), vec_name_raw(mask));
                fprintf(out, "\tvxor.vv %s, %s, %s\n", vec_name_raw(dst), vec_name_raw(fv), vec_name_raw(tmp));
            }
            return;
        }

        case MI_VEC_FCMP: {
            uint32_t vd   = rv64_vnum(ins->ops[0].u.preg);
            uint32_t lhs  = rv64_vnum(ins->ops[1].u.preg);
            uint32_t rhs  = rv64_vnum(ins->ops[2].u.preg);
            MCond cc      = ins->ops[3].u.cond;
            bool unord    = (ins->aux_id != 0u);
            uint32_t vl   = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew  = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            uint32_t nb   = (ins->width >= 16u) ? (uint32_t)ins->width : 16u;

            /* ONE (NE, !unord) = (lhs < rhs) || (rhs < lhs);
             * UEQ (EQ, unord)  = !ONE. */
            if ((!unord && cc == MCOND_NE) || (unord && cc == MCOND_EQ)) {
                int base_v = unord ? -1 : 0;
                int fill_v = unord ? 0 : -1;
                if (lhs == rhs) {
                    emit_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
                    fprintf(out, "\tvmv.v.i %s, %d\n", vec_name_raw(vd), base_v);
                    return;
                }
                uint32_t t_res = vd;
                bool save_tmp = false;
                if (vd == lhs || vd == rhs) {
                    if (31u != lhs && 31u != rhs) t_res = 31u;
                    else if (30u != lhs && 30u != rhs) t_res = 30u;
                    else { t_res = 1u; save_tmp = true; }
                }
                bool reuse_sew = (vl * (sew / 8u) == nb);
                if (reuse_sew) {
                    emit_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
                }
                if (save_tmp) {
                    if (!reuse_sew) emit_vsetvl(ctx, nb, 8u, RV64_LMUL_M1, false, MREG_NONE);
                    fprintf(out, "\taddi sp, sp, -%u\n", nb);
                    fprintf(out, "\t%s %s, (sp)\n",
                            reuse_sew ? ((sew == 64u) ? "vse64.v" : "vse32.v") : "vse8.v",
                            vec_name_raw(t_res));
                }
                if (!reuse_sew) {
                    emit_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
                }
                fprintf(out, "\tvmflt.vv v0, %s, %s\n", vec_name_raw(lhs), vec_name_raw(rhs));
                fprintf(out, "\tvmv.v.i %s, %d\n", vec_name_raw(t_res), base_v);
                fprintf(out, "\tvmerge.vim %s, %s, %d, v0\n", vec_name_raw(t_res), vec_name_raw(t_res), fill_v);
                fprintf(out, "\tvmflt.vv v0, %s, %s\n", vec_name_raw(rhs), vec_name_raw(lhs));
                fprintf(out, "\tvmerge.vim %s, %s, %d, v0\n", vec_name_raw(t_res), vec_name_raw(t_res), fill_v);
                if (t_res != vd) {
                    fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(vd), vec_name_raw(t_res));
                }
                if (save_tmp) {
                    if (!reuse_sew) emit_vsetvl(ctx, nb, 8u, RV64_LMUL_M1, false, MREG_NONE);
                    fprintf(out, "\t%s %s, (sp)\n",
                            reuse_sew ? ((sew == 64u) ? "vle64.v" : "vle32.v") : "vle8.v",
                            vec_name_raw(t_res));
                    fprintf(out, "\taddi sp, sp, %u\n", nb);
                }
                return;
            }

            Rv64VecCmpDesc cd = rv64_vec_fcmp_desc(cc, unord);
            uint32_t a = cd.swap ? rhs : lhs;
            uint32_t b = cd.swap ? lhs : rhs;
            emit_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
            fprintf(out, "\t%s v0, %s, %s\n", cd.mnem, vec_name_raw(a), vec_name_raw(b));
            fprintf(out, "\tvmv.v.i %s, %d\n", vec_name_raw(vd), cd.inv ? -1 : 0);
            fprintf(out, "\tvmerge.vim %s, %s, %d, v0\n",
                    vec_name_raw(vd), vec_name_raw(vd), cd.inv ? 0 : -1);
            return;
        }

        case MI_VEC_CVT: {
            uint32_t vd = rv64_vnum(ins->ops[0].u.preg);
            uint32_t vs = rv64_vnum(ins->ops[1].u.preg);
            uint32_t vl = pir_isel_vec_arr_lanes(ins->arr);
            PirVecCvtKind ck = (PirVecCvtKind)ins->aux_id;
            switch (ck) {
                case PIR_VCVT_NONE:
                    return;
                case PIR_VCVT_SEXT_B2H:
                case PIR_VCVT_SEXT_H2W:
                case PIR_VCVT_SEXT_W2D:
                case PIR_VCVT_ZEXT_B2H:
                case PIR_VCVT_ZEXT_H2W:
                case PIR_VCVT_ZEXT_W2D: {
                    bool is_s = (ck == PIR_VCVT_SEXT_B2H || ck == PIR_VCVT_SEXT_H2W || ck == PIR_VCVT_SEXT_W2D);
                    uint32_t sew = (ck == PIR_VCVT_SEXT_B2H || ck == PIR_VCVT_ZEXT_B2H) ? 16u
                                 : (ck == PIR_VCVT_SEXT_H2W || ck == PIR_VCVT_ZEXT_H2W) ? 32u : 64u;
                    bool is_m2 = rv64_is_lmul2_arr(mf, ins->arr, ins->width);
                    uint8_t lmul = is_m2 ? RV64_LMUL_M2 : RV64_LMUL_M1;
                    uint32_t src_v = vs;
                    if (vd == vs || (is_m2 && vd + 1u == vs)) {
                        uint32_t tmp = (0u != vd && (!is_m2 || 0u != vd + 1u) && 0u != vs) ? 0u : 30u;
                        fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(tmp), vec_name_raw(vs));
                        src_v = tmp;
                    }
                    emit_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
                    const char *vf_suf = (ins->aux_width == 4u) ? "vf4"
                                       : (ins->aux_width == 8u) ? "vf8" : "vf2";
                    fprintf(out, "\t%s.%s %s, %s\n", is_s ? "vsext" : "vzext", vf_suf,
                            vec_name_raw(vd), vec_name_raw(src_v));
                    return;
                }
                case PIR_VCVT_TRUNC_H2B:
                case PIR_VCVT_TRUNC_W2H:
                case PIR_VCVT_TRUNC_D2W: {
                    uint32_t sew = (ck == PIR_VCVT_TRUNC_H2B) ? 8u
                                 : (ck == PIR_VCVT_TRUNC_W2H) ? 16u : 32u;
                    bool is_m2_src = (mf && mf->target &&
                                      mf->target->caps.max_simd_bits == 128u &&
                                      vl * (sew / 8u) == 16u);
                    uint8_t lmul = is_m2_src ? RV64_LMUL_M1 : RV64_LMUL_MF2;
                    emit_vsetvl(ctx, vl, sew, lmul, false, MREG_NONE);
                    if (is_m2_src && vd == vs + 1u) {
                        /* RVV 1.0 §5.2: narrowing EMUL_dest(m1) < EMUL_src(m2) forbids vd
                         * overlapping the upper register (vs+1) of vs2 (vd == vs is legal). */
                        uint32_t tmp = (vs != 30u) ? 30u : 0u;
                        fprintf(out, "\tvnsrl.wi %s, %s, 0\n", vec_name_raw(tmp), vec_name_raw(vs));
                        fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(vd), vec_name_raw(tmp));
                    } else {
                        fprintf(out, "\tvnsrl.wi %s, %s, 0\n", vec_name_raw(vd), vec_name_raw(vs));
                    }
                    return;
                }
                case PIR_VCVT_SITOFP_W2S:
                case PIR_VCVT_UITOFP_W2S:
                case PIR_VCVT_SITOFP_D2D:
                case PIR_VCVT_UITOFP_D2D: {
                    bool is_s = (ck == PIR_VCVT_SITOFP_W2S || ck == PIR_VCVT_SITOFP_D2D);
                    uint32_t sew = (ck == PIR_VCVT_SITOFP_W2S || ck == PIR_VCVT_UITOFP_W2S) ? 32u : 64u;
                    emit_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
                    fprintf(out, "\t%s %s, %s\n", is_s ? "vfcvt.f.x.v" : "vfcvt.f.xu.v",
                            vec_name_raw(vd), vec_name_raw(vs));
                    return;
                }
                case PIR_VCVT_FPTOSI_S2W:
                case PIR_VCVT_FPTOUI_S2W:
                case PIR_VCVT_FPTOSI_D2D:
                case PIR_VCVT_FPTOUI_D2D: {
                    bool is_s = (ck == PIR_VCVT_FPTOSI_S2W || ck == PIR_VCVT_FPTOSI_D2D);
                    uint32_t sew = (ck == PIR_VCVT_FPTOSI_S2W || ck == PIR_VCVT_FPTOUI_S2W) ? 32u : 64u;
                    emit_vsetvl(ctx, vl, sew, RV64_LMUL_M1, false, MREG_NONE);
                    fprintf(out, "\t%s %s, %s\n", is_s ? "vfcvt.rtz.x.f.v" : "vfcvt.rtz.xu.f.v",
                            vec_name_raw(vd), vec_name_raw(vs));
                    return;
                }
                case PIR_VCVT_FPEXT_S2D: {
                    uint32_t src_v = vs;
                    if (vd == vs) {
                        uint32_t tmp = (0u != vs) ? 0u : 30u;
                        fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(tmp), vec_name_raw(vs));
                        src_v = tmp;
                    }
                    emit_vsetvl(ctx, vl, 32u, RV64_LMUL_MF2, false, MREG_NONE);
                    fprintf(out, "\tvfwcvt.f.f.v %s, %s\n", vec_name_raw(vd), vec_name_raw(src_v));
                    return;
                }
                case PIR_VCVT_FPTRUNC_D2S:
                    emit_vsetvl(ctx, vl, 32u, RV64_LMUL_MF2, false, MREG_NONE);
                    fprintf(out, "\tvfncvt.f.f.w %s, %s\n", vec_name_raw(vd), vec_name_raw(vs));
                    return;
            }
            return;
        }

        case MI_VEC_FROM_GP: {
            uint32_t vd = rv64_vnum(ins->ops[0].u.preg);
            const char *lo = gp_name(ins->ops[1].u.preg);
            if (ins->op_count < 3u || ins->width == 8u) {
                emit_vsetvl(ctx, 1u, 64u, RV64_LMUL_M1, false, MREG_NONE);
                fprintf(out, "\tvmv.s.x %s, %s\n", vec_name_raw(vd), lo);
            } else {
                const char *hi = gp_name(ins->ops[2].u.preg);
                emit_vsetvl(ctx, 2u, 64u, RV64_LMUL_M1, false, MREG_NONE);
                fprintf(out, "\tvmv.v.x %s, %s\n", vec_name_raw(vd), lo);
                fprintf(out, "\tvslide1down.vx %s, %s, %s\n",
                        vec_name_raw(vd), vec_name_raw(vd), hi);
            }
            return;
        }

        case MI_VEC_TO_GP: {
            const char *dst = gp_name(ins->ops[0].u.preg);
            uint32_t vs = rv64_vnum(ins->ops[1].u.preg);
            int64_t word = (ins->op_count >= 3u) ? ins->ops[2].u.imm : 0;
            if (word == 0) {
                emit_vsetvl(ctx, 1u, 64u, RV64_LMUL_M1, false, MREG_NONE);
                fprintf(out, "\tvmv.x.s %s, %s\n", dst, vec_name_raw(vs));
            } else {
                emit_vsetvl(ctx, 2u, 64u, RV64_LMUL_M1, false, MREG_NONE);
                fprintf(out, "\tvslidedown.vi v0, %s, 1\n", vec_name_raw(vs));
                fprintf(out, "\tvmv.x.s %s, v0\n", dst);
            }
            return;
        }

        case MI_VEC_ABI_COPY: {
            uint32_t vr  = rv64_vnum(ins->ops[0].u.preg);
            uint32_t abi = ins->aux_id & 31u;
            uint32_t vd  = (ins->aux_width == 0u) ? vr : abi;
            uint32_t vs  = (ins->aux_width == 0u) ? abi : vr;
            if (vd != vs) {
                fprintf(out, "\tvmv1r.v %s, %s\n", vec_name_raw(vd), vec_name_raw(vs));
            }
            return;
        }

        default:
            pir_asm_unexpected_op("rv64", ins->op);
    }
}

static void rv64_vstate_step_inst_ex(const MFunc *mf, const MInst *ins, Rv64VState *st) {
    switch ((unsigned)ins->op) {
        case MI_VEC_FMA:
        case MI_VEC_ADD:  case MI_VEC_SUB:  case MI_VEC_MUL:  case MI_VEC_NEG:
        case MI_VEC_SHL:  case MI_VEC_SHR:  case MI_VEC_SAR:
        case MI_VEC_FADD: case MI_VEC_FSUB: case MI_VEC_FMUL: case MI_VEC_FDIV: {
            uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
            uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
            uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2 : RV64_LMUL_M1;
            (void)rv64_vstate_need_emit(st, vl, sew, lmul, false);
            return;
        }
        case MI_VEC_AND:
        case MI_VEC_OR:
        case MI_VEC_XOR: {
            bool is_m2 = rv64_is_lmul2_arr(mf, ins->arr, ins->width);
            if (rv64_vec_op_is_imm(ins) || rv64_vec_op_is_vx(ins)) {
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t sew = (uint32_t)pir_isel_vec_arr_elem_bytes(ins->arr) * 8u;
                (void)rv64_vstate_need_emit(st, vl, sew, is_m2 ? RV64_LMUL_M2 : RV64_LMUL_M1, false);
            } else if (is_m2) {
                (void)rv64_vstate_need_emit(st, 8u, 32u, RV64_LMUL_M2, false);
            } else {
                uint32_t nb = (ins->width >= 16u) ? (uint32_t)ins->width : 16u;
                (void)rv64_vstate_need_emit(st, nb, 8u, RV64_LMUL_M1, false);
            }
            return;
        }
        case MI_VEC_SELECT:
            if (ins->aux_id >= 1u && ins->aux_id <= 5u) {
                uint32_t vl  = pir_isel_vec_arr_lanes(ins->arr);
                uint32_t eb  = pir_isel_vec_arr_elem_bytes(ins->arr);
                uint32_t sew = eb * 8u;
                uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2
                             : (eb * vl == 8u) ? RV64_LMUL_MF2 : RV64_LMUL_M1;
                (void)rv64_vstate_need_emit(st, vl, sew, lmul, false);
            } else {
                rv64_vstate_reset(st);
            }
            return;
        case MI_VEC_CVT: {
            PirVecCvtKind ck = (PirVecCvtKind)ins->aux_id;
            uint32_t vl = pir_isel_vec_arr_lanes(ins->arr);
            if (ck == PIR_VCVT_TRUNC_H2B || ck == PIR_VCVT_TRUNC_W2H || ck == PIR_VCVT_TRUNC_D2W) {
                uint32_t sew = (ck == PIR_VCVT_TRUNC_H2B) ? 8u
                             : (ck == PIR_VCVT_TRUNC_W2H) ? 16u : 32u;
                bool is_m2_src = (mf && mf->target &&
                                  mf->target->caps.max_simd_bits == 128u &&
                                  vl * (sew / 8u) == 16u);
                (void)rv64_vstate_need_emit(st, vl, sew, is_m2_src ? RV64_LMUL_M1 : RV64_LMUL_MF2, false);
                return;
            }
            if (ck == PIR_VCVT_SEXT_B2H || ck == PIR_VCVT_SEXT_H2W || ck == PIR_VCVT_SEXT_W2D ||
                ck == PIR_VCVT_ZEXT_B2H || ck == PIR_VCVT_ZEXT_H2W || ck == PIR_VCVT_ZEXT_W2D) {
                uint32_t sew = (ck == PIR_VCVT_SEXT_B2H || ck == PIR_VCVT_ZEXT_B2H) ? 16u
                             : (ck == PIR_VCVT_SEXT_H2W || ck == PIR_VCVT_ZEXT_H2W) ? 32u : 64u;
                uint8_t lmul = rv64_is_lmul2_arr(mf, ins->arr, ins->width) ? RV64_LMUL_M2 : RV64_LMUL_M1;
                (void)rv64_vstate_need_emit(st, vl, sew, lmul, false);
                return;
            }
            rv64_vstate_step_inst(mf, ins, st);
            return;
        }
        default:
            rv64_vstate_step_inst(mf, ins, st);
            return;
    }
}

static Rv64VState *rv64_vstate_compute_entry_ex(const MFunc *mf, const uint32_t *blk_redir) {
    uint32_t nb = mf->blocks.len;
    if (nb == 0u) return NULL;
    Rv64VState *in_st      = (Rv64VState *)calloc(nb, sizeof(Rv64VState));
    Rv64VState *out_st     = (Rv64VState *)calloc(nb, sizeof(Rv64VState));
    uint8_t    *in_init    = (uint8_t *)calloc(nb, sizeof(uint8_t));
    uint8_t    *pinned_bot = (uint8_t *)calloc(nb, sizeof(uint8_t));
    if (!in_st || !out_st || !in_init || !pinned_bot) abort();

    pinned_bot[0] = 1u;
    in_init[0]    = 1u;
    for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
        const MJTable *jt = &mf->jtables.data[j];
        if (jt->default_blk < nb) {
            uint32_t db = blk_redir ? blk_redir[jt->default_blk] : jt->default_blk;
            if (db < nb) { pinned_bot[db] = 1u; in_init[db] = 1u; }
        }
        for (uint32_t e = 0u; e < jt->num_entries; ++e) {
            uint32_t tb = jt->targets[e];
            if (tb < nb) {
                if (blk_redir) tb = blk_redir[tb];
                if (tb < nb) { pinned_bot[tb] = 1u; in_init[tb] = 1u; }
            }
        }
    }

    for (uint32_t iter = 0u; iter < nb * 2u + 4u; ++iter) {
        bool changed = false;
        for (uint32_t b = 0u; b < nb; ++b) {
            if (!in_init[b]) continue;
            Rv64VState st = in_st[b];
            const MBlock *blk = &mf->blocks.data[b];
            bool fallthrough = true;
            uint32_t succs[4];
            uint32_t nsucc = 0u;
            for (uint32_t j = 0u; j < blk->insts.len; ++j) {
                const MInst *ins = &blk->insts.data[j];
                rv64_vstate_step_inst_ex(mf, ins, &st);
                if (ins->op == MI_RV32_J) {
                    uint32_t tb = ins->ops[0].u.block_id;
                    if (blk_redir && tb < nb) tb = blk_redir[tb];
                    if (tb < nb && nsucc < 4u) succs[nsucc++] = tb;
                    fallthrough = false;
                } else if (ins->op == MI_RV32_BCC) {
                    uint32_t tb = ins->ops[3].u.block_id;
                    if (blk_redir && tb < nb) tb = blk_redir[tb];
                    if (tb < nb && nsucc < 4u) succs[nsucc++] = tb;
                } else if (ins->op == MI_RV32_RET || ins->op == MI_RV32_UNIMP ||
                           ins->op == MI_RV32_SWITCH_TBL) {
                    fallthrough = false;
                }
            }
            if (fallthrough && b + 1u < nb && nsucc < 4u) {
                uint32_t fb = blk_redir ? blk_redir[b + 1u] : (b + 1u);
                if (fb < nb) succs[nsucc++] = fb;
            }
            out_st[b] = st;
            for (uint32_t s = 0u; s < nsucc; ++s) {
                uint32_t tb = succs[s];
                if (pinned_bot[tb]) continue;
                if (!in_init[tb]) {
                    in_init[tb] = 1u;
                    in_st[tb]   = st;
                    changed     = true;
                } else if (in_st[tb].valid) {
                    if (!rv64_vstate_eq(&in_st[tb], &st)) {
                        rv64_vstate_reset(&in_st[tb]);
                        changed = true;
                    }
                }
            }
        }
        if (!changed) break;
    }

    for (uint32_t b = 0u; b < nb; ++b) {
        if (!in_init[b] || pinned_bot[b]) rv64_vstate_reset(&in_st[b]);
    }
    free(out_st);
    free(in_init);
    free(pinned_bot);
    return in_st;
}

static bool rv64_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    Rv64AsmCtx *ctx = (Rv64AsmCtx *)em->ctx;
    ctx->mod = mod;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;

    uint64_t *blk_est_word = (uint64_t *)calloc((size_t)mf->blocks.len + 1u, sizeof(uint64_t));
    if (!blk_est_word) abort();
    uint64_t total_words = 0u;
    bool has_vec = mf->has_vec;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        blk_est_word[b] = total_words;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *mi = &blk->insts.data[j];
            total_words += rv64_max_inst_words(mi);
            if (!has_vec && rv64_inst_is_vec(mi)) has_vec = true;
        }
    }
    blk_est_word[mf->blocks.len] = total_words;
    ctx->blk_est_word      = blk_est_word;
    ctx->nblocks           = mf->blocks.len;
    ctx->cur_blk           = 0u;
    ctx->need_branch_relax = false;
    ctx->cfi_sp_emitted    = false;
    ctx->cfi_ra_emitted    = false;
    ctx->cfi_s0_saved      = false;
    ctx->cfi_fp_emitted    = false;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    Rv64VState *blk_in_vstate = has_vec ? rv64_vstate_compute_entry_ex(mf, blk_redir) : NULL;
    ctx->blk_in_vstate = blk_in_vstate;
    ctx->vstate_blk    = UINT32_MAX;
    rv64_vstate_reset(&ctx->vstate);

    if (has_vec) {
        fputs("\t.option push\n\t.option arch, +v\n", out);
    }
    pir_asm_emit_func_prologue(out, mod, target, mf, 2u, "@", pir_asm_rv_needs_sym_quote);
    pir_asm_emit_blocks_tracked(out, mod, target, mf, blk_redir, blk_skip, MI_RV32_J, false,
                                emit_inst, ctx, &ctx->cur_blk);
    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_rv_needs_sym_quote);
    if (mf->jtables.len > 0u) {
        const char *lp = pir_asm_lbl_pfx(target);
        if (!pir_os_is_elf_unix(target->os)) {
            fprintf(out, "\t.section .rodata\n");
            for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
                const MJTable *jt = &mf->jtables.data[j];
                fprintf(out, "\t.p2align 3\n%sF%u_JT%u:\n", lp, mf->fn_index, j);
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    fprintf(out, "\t.quad %sF%u_B%u\n",
                            lp, mf->fn_index, redir_blk(ctx, jt->targets[k]));
                }
            }
        } else {
            fprintf(out, "\t.section .rodata\n");
            for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
                const MJTable *jt = &mf->jtables.data[j];
                fprintf(out, "\t.p2align 2\n%sF%u_JT%u:\n", lp, mf->fn_index, j);
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    fprintf(out, "\t.word %sF%u_B%u - %sF%u_JT%u\n",
                            lp, mf->fn_index, redir_blk(ctx, jt->targets[k]),
                            lp, mf->fn_index, j);
                }
            }
        }
        pir_asm_emit_section_directive(out, mod, target, mf->pir_fn->section,
                                       PIR_GSEG_DATA, false, false, true);
    }
    if (has_vec) {
        fputs("\t.option pop\n", out);
    }

    ctx->blk_in_vstate = NULL;
    free(blk_in_vstate);
    ctx->blk_redir    = NULL;
    ctx->blk_est_word = NULL;
    free(blk_est_word);
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_rv64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    Rv64AsmCtx *ctx = (Rv64AsmCtx *)calloc(1u, sizeof(Rv64AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, pir_asm_rv_needs_sym_quote, rv64_emit_function);
    ctx->base.header_prefix = "# Generated by pirc (RISC-V 64-bit RV64IMAFD / LP64D)\n";
}
