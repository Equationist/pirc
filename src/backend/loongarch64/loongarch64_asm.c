/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
 */

/*
 * LoongArch64 (LP64D, 64-bit Little-Endian) ELF Assembly Emitter.
 *
 * Shares RV64 LP64D ABI, instruction selection (MI_RV32_*), and frame lowering,
 * translating every MIR opcode into native LoongArch64 instructions.
 * Reserved asm-only temps: GP $t7/$t8, FP $ft12/$ft13 (never allocated).
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "backend/isel_common.h"

#include <inttypes.h>
#include <stdlib.h>
#include <string.h>

typedef struct {
    PirAsmBaseCtx    base;
    const PirModule *mod;
    const uint32_t  *blk_redir;
    bool             need_branch_relax;
    uint32_t         local_lbl_seq;
} La64AsmCtx;

static bool la64_needs_sym_quote(const char *name) {
    return !name || !name[0] || name[0] == '$';
}

static const char *gp_name(MPReg r) {
    /* Map RV32 physical slot indices onto LoongArch64 LP64D registers:
     *   0=zero, 1=ra, 2=sp, 3=u0, 4=tp, 5..7=t0..t2, 8=fp, 9=s0,
     *   10..17=a0..a7, 18..25=s1..s8, 28=t3, 29..31=t4..t6 (scratches).
     *   $t7 and $t8 are free asm emitter temporaries. */
    static const char *const N[32] = {
        "$zero", "$ra", "$sp", "$u0", "$tp", "$t0", "$t1", "$t2",
        "$fp",   "$s0", "$a0", "$a1", "$a2", "$a3", "$a4", "$a5",
        "$a6",   "$a7", "$s1", "$s2", "$s3", "$s4", "$s5", "$s6",
        "$s7",   "$s8", "$s8", "$s8", "$t3", "$t4", "$t5", "$t6"
    };
    return N[rv32_reg_num(r) & 31u];
}

static const char *fp_name(MPReg r) {
    /* Map RV32 FP slot indices onto LoongArch64 LP64D FPRs:
     *   0..7=ft0..ft7, 8..9=fs0..fs1, 10..17=fa0..fa7, 18..23=fs2..fs7,
     *   28=ft8, 29..31=ft9..ft11 (scratches).
     *   $ft12..$ft15 are free asm emitter FP temporaries. */
    static const char *const N[32] = {
        "$ft0", "$ft1", "$ft2",  "$ft3",  "$ft4",  "$ft5",  "$ft6",  "$ft7",
        "$fs0", "$fs1", "$fa0",  "$fa1",  "$fa2",  "$fa3",  "$fa4",  "$fa5",
        "$fa6", "$fa7", "$fs2",  "$fs3",  "$fs4",  "$fs5",  "$fs6",  "$fs7",
        "$fs7", "$fs7", "$fs7",  "$fs7",  "$ft8",  "$ft9",  "$ft10", "$ft11"
    };
    return N[rv32_reg_num(r) & 31u];
}

static const char *vr_name(MPReg r) {
    /* Architectural LSX 128-bit vector register overlapping fp_name(r) ($f(k) == low 64b of $vr(k)):
     *   0..7:ft0..ft7($vr8..$vr15), 8..9:fs0..fs1($vr24..$vr25), 10..17:fa0..fa7($vr0..$vr7),
     *   18..23:fs2..fs7($vr26..$vr31), 28..31:ft8..ft11($vr16..$vr19).
     *   $vr20..$vr23 ($ft12..$ft15) are free asm emitter VR temporaries. */
    static const char *const N[32] = {
        "$vr8",  "$vr9",  "$vr10", "$vr11", "$vr12", "$vr13", "$vr14", "$vr15",
        "$vr24", "$vr25", "$vr0",  "$vr1",  "$vr2",  "$vr3",  "$vr4",  "$vr5",
        "$vr6",  "$vr7",  "$vr26", "$vr27", "$vr28", "$vr29", "$vr30", "$vr31",
        "$vr31", "$vr31", "$vr31", "$vr31", "$vr16", "$vr17", "$vr18", "$vr19"
    };
    return N[rv32_reg_num(r) & 31u];
}

static char la64_vec_isuf(MVecArr arr) {
    uint8_t eb = pir_isel_vec_arr_elem_bytes(arr);
    if (eb == 1u) return 'b';
    if (eb == 2u) return 'h';
    if (eb == 8u) return 'd';
    return 'w';
}

static char la64_vec_fsuf(MVecArr arr) {
    return (pir_isel_vec_arr_elem_bytes(arr) == 8u) ? 'd' : 's';
}

static uint32_t redir_blk(const La64AsmCtx *ctx, uint32_t b) {
    return ctx->blk_redir ? ctx->blk_redir[b] : b;
}

static void emit_inst(void *vctx, const MFunc *mf, const MInst *ins) {
    La64AsmCtx *ctx = (La64AsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_RV32_LI:
            fprintf(out, "\tli.d %s, %" PRId64 "\n", gp_name(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;

        case MI_RV32_MV:
        case MI_RV32_MOV_SP: {
            MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
            if (d != s) fprintf(out, "\tmove %s, %s\n", gp_name(d), gp_name(s));
            return;
        }

        case MI_RV32_SYM_ADDR: {
            const char *d = gp_name(ins->ops[0].u.preg);
            int64_t off = ins->ops[1].u.sym.offset;
            PirSymMeta sm = pir_isel_lookup_sym(ctx->mod, ins->ops[1].u.sym.name);
            bool use_got = sm.use_got && pir_os_is_elf_unix(target->os);
            fputs(use_got ? "\tla.global " : "\tla.local ", out);
            fputs(d, out); fputs(", ", out);
            pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, la64_needs_sym_quote);
            fputc('\n', out);
            if (off != 0) {
                if (off >= -2048 && off <= 2047) {
                    fprintf(out, "\taddi.d %s, %s, %" PRId64 "\n", d, d, off);
                } else {
                    fprintf(out, "\tli.d $t7, %" PRId64 "\n\tadd.d %s, %s, $t7\n", off, d, d);
                }
            }
            return;
        }

        case MI_RV32_TLS_ADDR: {
            const char *d = gp_name(ins->ops[0].u.preg);
            if (pir_os_is_elf_unix(target->os)) {
                fputs("\tlu12i.w ", out); fputs(d, out); fputs(", %le_hi20_r(", out);
                pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, la64_needs_sym_quote);
                fputs(")\n\tadd.d ", out); fputs(d, out); fputs(", ", out); fputs(d, out);
                fputs(", $tp, %le_add_r(", out);
                pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, la64_needs_sym_quote);
                fputs(")\n\taddi.d ", out); fputs(d, out); fputs(", ", out); fputs(d, out);
                fputs(", %le_lo12_r(", out);
                pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, la64_needs_sym_quote);
                fputs(")\n", out);
            } else {
                fputs("\tla.local ", out); fputs(d, out); fputs(", ", out);
                pir_asm_emit_sym(out, target, ins->ops[1].u.sym.name, NULL, la64_needs_sym_quote);
                fputc('\n', out);
            }
            return;
        }

        case MI_RV32_LD: {
            const char *mn = (ins->width == 1u) ? (ins->is_signed ? "ld.b" : "ld.bu")
                           : (ins->width == 2u) ? (ins->is_signed ? "ld.h" : "ld.hu")
                           : (ins->width == 4u) ? (ins->is_signed ? "ld.w" : "ld.wu")
                                                : "ld.d";
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", mn,
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        }

        case MI_RV32_ST: {
            const char *mn = (ins->width == 1u) ? "st.b"
                           : (ins->width == 2u) ? "st.h"
                           : (ins->width == 4u) ? "st.w" : "st.d";
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", mn,
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        }

        case MI_RV32_FLD:
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", (ins->width == 4u) ? "fld.s" : "fld.d",
                    fp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;

        case MI_RV32_FST:
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", (ins->width == 4u) ? "fst.s" : "fst.d",
                    fp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;

        case MI_RV32_ADD:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "add.w" : "add.d",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_ADDI:
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", (ins->width == 4u) ? "addi.w" : "addi.d",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;

        case MI_RV32_SUB:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "sub.w" : "sub.d",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_MUL:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "mul.w" : "mul.d",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_MULH:
            fprintf(out, "\tmulh.d %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_MULHU:
            fprintf(out, "\tmulh.du %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_DIV:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "div.w" : "div.d",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_DIVU:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "div.wu" : "div.du",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_REM:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "mod.w" : "mod.d",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_REMU:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "mod.wu" : "mod.du",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;

        case MI_RV32_AND:
            fprintf(out, "\tand %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_ANDI: {
            int64_t imm = ins->ops[2].u.imm;
            if (imm >= 0 && imm <= 4095) {
                fprintf(out, "\tandi %s, %s, %" PRId64 "\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), imm);
            } else {
                fprintf(out, "\tli.d $t7, %" PRId64 "\n\tand %s, %s, $t7\n",
                        imm, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            }
            return;
        }
        case MI_RV32_OR:
            fprintf(out, "\tor %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_ORI: {
            int64_t imm = ins->ops[2].u.imm;
            if (imm >= 0 && imm <= 4095) {
                fprintf(out, "\tori %s, %s, %" PRId64 "\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), imm);
            } else {
                fprintf(out, "\tli.d $t7, %" PRId64 "\n\tor %s, %s, $t7\n",
                        imm, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            }
            return;
        }
        case MI_RV32_XOR:
            fprintf(out, "\txor %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_XORI: {
            int64_t imm = ins->ops[2].u.imm;
            if (imm >= 0 && imm <= 4095) {
                fprintf(out, "\txori %s, %s, %" PRId64 "\n",
                        gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), imm);
            } else {
                fprintf(out, "\tli.d $t7, %" PRId64 "\n\txor %s, %s, $t7\n",
                        imm, gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            }
            return;
        }

        case MI_RV32_SLL:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "sll.w" : "sll.d",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_SLLI:
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", (ins->width == 4u) ? "slli.w" : "slli.d",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        case MI_RV32_SRL:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "srl.w" : "srl.d",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_SRLI:
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", (ins->width == 4u) ? "srli.w" : "srli.d",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        case MI_RV32_SRA:
            fprintf(out, "\t%s %s, %s, %s\n", (ins->width == 4u) ? "sra.w" : "sra.d",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_SRAI:
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n", (ins->width == 4u) ? "srai.w" : "srai.d",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;

        case MI_RV32_SLT:
            fprintf(out, "\tslt %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_SLTI:
            fprintf(out, "\tslti %s, %s, %" PRId64 "\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        case MI_RV32_SLTU:
            fprintf(out, "\tsltu %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), gp_name(ins->ops[2].u.preg));
            return;
        case MI_RV32_SLTIU:
            fprintf(out, "\tsltui %s, %s, %" PRId64 "\n",
                    gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;
        case MI_RV32_SEQZ:
            fprintf(out, "\tsltui %s, %s, 1\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;
        case MI_RV32_SNEZ:
            fprintf(out, "\tsltu %s, $zero, %s\n", gp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FMV_RR:
            fprintf(out, "\t%s %s, %s\n", (ins->width == 4u) ? "fmov.s" : "fmov.d",
                    fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FMV_W_X:
            fprintf(out, "\t%s %s, %s\n", (ins->width == 4u) ? "movgr2fr.w" : "movgr2fr.d",
                    fp_name(ins->ops[0].u.preg), gp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FMV_X_W:
            fprintf(out, "\t%s %s, %s\n", (ins->width == 4u) ? "movfr2gr.s" : "movfr2gr.d",
                    gp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FADD:
        case MI_RV32_FSUB:
        case MI_RV32_FMUL:
        case MI_RV32_FDIV: {
            const char *mn = (ins->op == MI_RV32_FADD) ? "fadd"
                           : (ins->op == MI_RV32_FSUB) ? "fsub"
                           : (ins->op == MI_RV32_FMUL) ? "fmul" : "fdiv";
            fprintf(out, "\t%s.%c %s, %s, %s\n", mn, (ins->width == 4u) ? 's' : 'd',
                    fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg), fp_name(ins->ops[2].u.preg));
            return;
        }

        case MI_RV32_FNEG:
        case MI_RV32_FABS:
        case MI_RV32_FSQRT: {
            const char *mn = (ins->op == MI_RV32_FNEG) ? "fneg"
                           : (ins->op == MI_RV32_FABS) ? "fabs" : "fsqrt";
            fprintf(out, "\t%s.%c %s, %s\n", mn, (ins->width == 4u) ? 's' : 'd',
                    fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;
        }

        case MI_RV32_FEQ:
        case MI_RV32_FLT:
        case MI_RV32_FLE: {
            const char *mn = (ins->op == MI_RV32_FEQ) ? "fcmp.ceq"
                           : (ins->op == MI_RV32_FLT) ? "fcmp.clt" : "fcmp.cle";
            fprintf(out, "\t%s.%c $fcc0, %s, %s\n", mn, (ins->width == 4u) ? 's' : 'd',
                    fp_name(ins->ops[1].u.preg), fp_name(ins->ops[2].u.preg));
            fprintf(out, "\tmovcf2gr %s, $fcc0\n", gp_name(ins->ops[0].u.preg));
            return;
        }

        case MI_RV32_FCVT_S_D:
            fprintf(out, "\tfcvt.s.d %s, %s\n", fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FCVT_D_S:
            fprintf(out, "\tfcvt.d.s %s, %s\n", fp_name(ins->ops[0].u.preg), fp_name(ins->ops[1].u.preg));
            return;

        case MI_RV32_FCVT_F_W:
        case MI_RV32_FCVT_F_WU: {
            const char *fd = fp_name(ins->ops[0].u.preg);
            const char *rs = gp_name(ins->ops[1].u.preg);
            char fsuf = (ins->width == 4u) ? 's' : 'd';
            if (ins->op == MI_RV32_FCVT_F_W) {
                if (ins->aux_width == 8u) {
                    fprintf(out, "\tmovgr2fr.d $ft12, %s\n\tffint.%c.l %s, $ft12\n", rs, fsuf, fd);
                } else {
                    fprintf(out, "\tmovgr2fr.w $ft12, %s\n\tffint.%c.w %s, $ft12\n", rs, fsuf, fd);
                }
            } else if (ins->aux_width == 4u) {
                /* u32 zero-extended to 64-bit fits strictly in signed i64. */
                fprintf(out, "\tbstrpick.d $t7, %s, 31, 0\n\tmovgr2fr.d $ft12, $t7\n\tffint.%c.l %s, $ft12\n",
                        rs, fsuf, fd);
            } else {
                /* u64 -> f32/f64 with exact IEEE round-to-nearest-even when bit 63 is set. */
                uint32_t seq = ctx->local_lbl_seq++;
                fprintf(out, "\tbge %s, $zero, %su2f_p_%u\n", rs, lp, seq);
                fprintf(out, "\tsrli.d $t7, %s, 1\n\tandi $t8, %s, 1\n\tor $t7, $t7, $t8\n", rs, rs);
                fprintf(out, "\tmovgr2fr.d $ft12, $t7\n\tffint.%c.l %s, $ft12\n\tfadd.%c %s, %s, %s\n",
                        fsuf, fd, fsuf, fd, fd, fd);
                fprintf(out, "\tb %su2f_d_%u\n", lp, seq);
                fprintf(out, "%su2f_p_%u:\n", lp, seq);
                fprintf(out, "\tmovgr2fr.d $ft12, %s\n\tffint.%c.l %s, $ft12\n", rs, fsuf, fd);
                fprintf(out, "%su2f_d_%u:\n", lp, seq);
            }
            return;
        }

        case MI_RV32_FCVT_W_F:
        case MI_RV32_FCVT_WU_F: {
            const char *rd = gp_name(ins->ops[0].u.preg);
            const char *fs = fp_name(ins->ops[1].u.preg);
            char fsuf = (ins->width == 4u) ? 's' : 'd';
            if (ins->op == MI_RV32_FCVT_W_F) {
                if (ins->aux_width == 8u) {
                    fprintf(out, "\tftintrz.l.%c $ft12, %s\n\tmovfr2gr.d %s, $ft12\n", fsuf, fs, rd);
                } else {
                    fprintf(out, "\tftintrz.w.%c $ft12, %s\n\tmovfr2gr.s %s, $ft12\n", fsuf, fs, rd);
                }
            } else if (ins->aux_width == 4u) {
                /* Saturating float -> u32 via signed i64 + branchless clamp [0, 0xFFFFFFFF],
                 * then sign-extend 32->64 so rv64_frame.c's sext32_known invariant holds! */
                fprintf(out, "\tftintrz.l.%c $ft12, %s\n\tmovfr2gr.d %s, $ft12\n", fsuf, fs, rd);
                fprintf(out, "\tslt $t7, %s, $zero\n\tmasknez %s, %s, $t7\n", rd, rd, rd);
                fprintf(out, "\tli.d $t7, 4294967295\n\tsltu $t8, $t7, %s\n", rd);
                fprintf(out, "\tmasknez %s, %s, $t8\n\tmaskeqz $t7, $t7, $t8\n\tor %s, %s, $t7\n",
                        rd, rd, rd, rd);
                fprintf(out, "\taddi.w %s, %s, 0\n", rd, rd);
            } else {
                /* Saturating float -> u64: handle <=0/NaN -> 0, >=2^64 -> UINT64_MAX, >=2^63 -> sub 2^63 + xor MSB. */
                uint32_t seq = ctx->local_lbl_seq++;
                if (ins->width == 4u) {
                    fprintf(out, "\tmovgr2fr.w $ft13, $zero\n");
                    fprintf(out, "\tfcmp.cle.s $fcc0, %s, $ft13\n\tbcnez $fcc0, %sf2u_z_%u\n", fs, lp, seq);
                    fprintf(out, "\tfcmp.cun.s $fcc0, %s, %s\n\tbcnez $fcc0, %sf2u_z_%u\n", fs, fs, lp, seq);
                    fprintf(out, "\tli.w $t7, 0x5f800000\n\tmovgr2fr.w $ft13, $t7\n");
                    fprintf(out, "\tfcmp.cle.s $fcc0, $ft13, %s\n\tbcnez $fcc0, %sf2u_m_%u\n", fs, lp, seq);
                    fprintf(out, "\tli.w $t7, 0x5f000000\n\tmovgr2fr.w $ft13, $t7\n");
                    fprintf(out, "\tfcmp.cle.s $fcc0, $ft13, %s\n\tbcnez $fcc0, %sf2u_h_%u\n", fs, lp, seq);
                } else {
                    fprintf(out, "\tmovgr2fr.d $ft13, $zero\n");
                    fprintf(out, "\tfcmp.cle.d $fcc0, %s, $ft13\n\tbcnez $fcc0, %sf2u_z_%u\n", fs, lp, seq);
                    fprintf(out, "\tfcmp.cun.d $fcc0, %s, %s\n\tbcnez $fcc0, %sf2u_z_%u\n", fs, fs, lp, seq);
                    fprintf(out, "\tli.d $t7, 0x43f0000000000000\n\tmovgr2fr.d $ft13, $t7\n");
                    fprintf(out, "\tfcmp.cle.d $fcc0, $ft13, %s\n\tbcnez $fcc0, %sf2u_m_%u\n", fs, lp, seq);
                    fprintf(out, "\tli.d $t7, 0x43e0000000000000\n\tmovgr2fr.d $ft13, $t7\n");
                    fprintf(out, "\tfcmp.cle.d $fcc0, $ft13, %s\n\tbcnez $fcc0, %sf2u_h_%u\n", fs, lp, seq);
                }
                fprintf(out, "\tftintrz.l.%c $ft12, %s\n\tmovfr2gr.d %s, $ft12\n\tb %sf2u_d_%u\n",
                        fsuf, fs, rd, lp, seq);
                fprintf(out, "%sf2u_h_%u:\n", lp, seq);
                fprintf(out, "\tfsub.%c $ft12, %s, $ft13\n\tftintrz.l.%c $ft12, $ft12\n\tmovfr2gr.d %s, $ft12\n",
                        fsuf, fs, fsuf, rd);
                fprintf(out, "\tlu52i.d $t7, $zero, -2048\n\txor %s, %s, $t7\n\tb %sf2u_d_%u\n",
                        rd, rd, lp, seq);
                fprintf(out, "%sf2u_z_%u:\n\tmove %s, $zero\n\tb %sf2u_d_%u\n", lp, seq, rd, lp, seq);
                fprintf(out, "%sf2u_m_%u:\n\taddi.d %s, $zero, -1\n", lp, seq, rd);
                fprintf(out, "%sf2u_d_%u:\n", lp, seq);
            }
            return;
        }

        case MI_RV32_FENCE:
            switch ((PirMemOrder)ins->aux_id) {
                case PIR_ORDER_NONE:
                case PIR_ORDER_RELAXED:
                    break;
                case PIR_ORDER_ACQUIRE:
                case PIR_ORDER_RELEASE:
                case PIR_ORDER_ACQ_REL:
                case PIR_ORDER_SEQ_CST:
                    fprintf(out, "\tdbar 0\n");
                    break;
            }
            return;

        case MI_RV32_ATOMIC_RMW: {
            const char *d = gp_name(ins->ops[0].u.preg);
            const char *p = gp_name(ins->ops[1].u.preg);
            const char *v = gp_name(ins->ops[2].u.preg);
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            if (ins->width == 4u || ins->width == 8u) {
                char suf = (ins->width == 4u) ? 'w' : 'd';
                /* LoongArch64 AMO requires rd != rj && rd != rk; write to $t7 then move to d. */
                if (rop == PIR_RMW_SUB) {
                    fprintf(out, "\tsub.%c $t8, $zero, %s\n", suf, v);
                    fprintf(out, "\tamadd_db.%c $t7, $t8, %s\n", suf, p);
                } else {
                    const char *amo = (rop == PIR_RMW_XCHG) ? "amswap_db"
                                    : (rop == PIR_RMW_ADD)  ? "amadd_db"
                                    : (rop == PIR_RMW_AND)  ? "amand_db"
                                    : (rop == PIR_RMW_OR)   ? "amor_db" : "amxor_db";
                    fprintf(out, "\t%s.%c $t7, %s, %s\n", amo, suf, v, p);
                }
                fprintf(out, "\tmove %s, $t7\n", d);
            } else {
                /* Sub-word (1B/2B) little-endian RMW via 32-bit ll.w/sc.w (sc.w returns 1 on success!). */
                uint32_t seq = ctx->local_lbl_seq++;
                const char *t_al = gp_name(RV32_SCRATCH_GP0);
                const char *t_sh = gp_name(RV32_SCRATCH_GP1);
                const char *t_mk = gp_name(RV32_SCRATCH_GP2);
                uint32_t raw_mask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                fprintf(out, "\taddi.d $sp, $sp, -16\n\tst.d $a5, $sp, 0\n");
                fprintf(out, "\tli.d $t7, -4\n\tand %s, %s, $t7\n", t_al, p);
                fprintf(out, "\tandi %s, %s, 3\n\tslli.d %s, %s, 3\n", t_sh, p, t_sh, t_sh);
                fprintf(out, "\tli.d %s, %u\n\tsll.w %s, %s, %s\n", t_mk, raw_mask, t_mk, t_mk, t_sh);
                fprintf(out, "\tdbar 0\n");
                fprintf(out, "%srmw_%u:\n", lp, seq);
                fprintf(out, "\tll.w $t7, %s, 0\n", t_al);
                fprintf(out, "\tsrl.w $a5, $t7, %s\n", t_sh);
                fprintf(out, "\tli.d $t8, %u\n\tand $a5, $a5, $t8\n", raw_mask);
                switch (rop) {
                    case PIR_RMW_XCHG: fprintf(out, "\tmove $t8, %s\n", v); break;
                    case PIR_RMW_ADD:  fprintf(out, "\tadd.w $t8, $a5, %s\n", v); break;
                    case PIR_RMW_SUB:  fprintf(out, "\tsub.w $t8, $a5, %s\n", v); break;
                    case PIR_RMW_AND:  fprintf(out, "\tand $t8, $a5, %s\n", v); break;
                    case PIR_RMW_OR:   fprintf(out, "\tor $t8, $a5, %s\n", v); break;
                    case PIR_RMW_XOR:  fprintf(out, "\txor $t8, $a5, %s\n", v); break;
                    case PIR_RMW_NAND: case PIR_RMW_MIN_S: case PIR_RMW_MIN_U:
                    case PIR_RMW_MAX_S: case PIR_RMW_MAX_U: break;
                }
                if (raw_mask == 0xFFu) {
                    fprintf(out, "\tandi $t8, $t8, 255\n");
                } else {
                    fprintf(out, "\tbstrpick.d $t8, $t8, 15, 0\n");
                }
                fprintf(out, "\tsll.w $t8, $t8, %s\n", t_sh);
                fprintf(out, "\tandn $t7, $t7, %s\n\tor $t8, $t7, $t8\n", t_mk);
                fprintf(out, "\tsc.w $t8, %s, 0\n", t_al);
                fprintf(out, "\tbeqz $t8, %srmw_%u\n", lp, seq);
                fprintf(out, "\tdbar 0\n\tmove %s, $a5\n", d);
                fprintf(out, "\tld.d $a5, $sp, 0\n\taddi.d $sp, $sp, 16\n");
            }
            return;
        }

        case MI_RV32_ATOMIC_CAS: {
            const char *d_old = gp_name(ins->ops[0].u.preg);
            const char *d_ok  = gp_name(ins->ops[1].u.preg);
            const char *p     = gp_name(ins->ops[2].u.preg);
            const char *exp   = gp_name(ins->ops[3].u.preg);
            const char *des   = gp_name(ins->ops[4].u.preg);
            uint32_t seq = ctx->local_lbl_seq++;
            if (ins->width == 4u || ins->width == 8u) {
                char suf = (ins->width == 4u) ? 'w' : 'd';
                fprintf(out, "\tdbar 0\n");
                fprintf(out, "%scas_lp_%u:\n", lp, seq);
                fprintf(out, "\tll.%c %s, %s, 0\n", suf, d_old, p);
                fprintf(out, "\tbne %s, %s, %scas_fail_%u\n", d_old, exp, lp, seq);
                fprintf(out, "\tmove $t7, %s\n", des);
                fprintf(out, "\tsc.%c $t7, %s, 0\n", suf, p);
                fprintf(out, "\tbeqz $t7, %scas_lp_%u\n", lp, seq);
                fprintf(out, "\tdbar 0\n\tli.d %s, 1\n\tb %scas_done_%u\n", d_ok, lp, seq);
                fprintf(out, "%scas_fail_%u:\n\tdbar 0\n\tmove %s, $zero\n", lp, seq, d_ok);
                fprintf(out, "%scas_done_%u:\n", lp, seq);
            } else {
                const char *t_al = gp_name(RV32_SCRATCH_GP0);
                const char *t_sh = gp_name(RV32_SCRATCH_GP1);
                const char *t_mk = gp_name(RV32_SCRATCH_GP2);
                uint32_t raw_mask = (ins->width == 1u) ? 0xFFu : 0xFFFFu;
                fprintf(out, "\tli.d $t7, -4\n\tand %s, %s, $t7\n", t_al, p);
                fprintf(out, "\tandi %s, %s, 3\n\tslli.d %s, %s, 3\n", t_sh, p, t_sh, t_sh);
                fprintf(out, "\tli.d %s, %u\n\tsll.w %s, %s, %s\n", t_mk, raw_mask, t_mk, t_mk, t_sh);
                fprintf(out, "\tdbar 0\n");
                fprintf(out, "%scas_lp_%u:\n", lp, seq);
                fprintf(out, "\tll.w $t7, %s, 0\n", t_al);
                fprintf(out, "\tsrl.w %s, $t7, %s\n", d_old, t_sh);
                if (raw_mask == 0xFFu) {
                    fprintf(out, "\tandi %s, %s, 255\n", d_old, d_old);
                } else {
                    fprintf(out, "\tbstrpick.d %s, %s, 15, 0\n", d_old, d_old);
                }
                fprintf(out, "\tbne %s, %s, %scas_fail_%u\n", d_old, exp, lp, seq);
                if (raw_mask == 0xFFu) {
                    fprintf(out, "\tandi $t8, %s, 255\n", des);
                } else {
                    fprintf(out, "\tbstrpick.d $t8, %s, 15, 0\n", des);
                }
                fprintf(out, "\tsll.w $t8, $t8, %s\n", t_sh);
                fprintf(out, "\tandn $t7, $t7, %s\n\tor $t8, $t7, $t8\n", t_mk);
                fprintf(out, "\tsc.w $t8, %s, 0\n", t_al);
                fprintf(out, "\tbeqz $t8, %scas_lp_%u\n", lp, seq);
                fprintf(out, "\tdbar 0\n\tli.d %s, 1\n\tb %scas_done_%u\n", d_ok, lp, seq);
                fprintf(out, "%scas_fail_%u:\n\tdbar 0\n\tmove %s, $zero\n", lp, seq, d_ok);
                fprintf(out, "%scas_done_%u:\n", lp, seq);
            }
            return;
        }

        case MI_RV32_J:
            fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_RV32_BCC: {
            bool swap = false;
            MCond cc = ins->ops[2].u.cond;
            uint32_t tgt = redir_blk(ctx, ins->ops[3].u.block_id);
            if (!ctx->need_branch_relax) {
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
                fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, tgt);
                fprintf(out, "%sbr_%u:\n", lp, seq);
            }
            return;
        }

        case MI_RV32_CALL:
            fputs("\tbl ", out);
            pir_asm_emit_sym(out, target, ins->ops[0].u.sym.name, NULL, la64_needs_sym_quote);
            fputc('\n', out);
            return;

        case MI_RV32_CALL_IND:
            fprintf(out, "\tjirl $ra, %s, 0\n", gp_name(ins->ops[0].u.preg));
            return;

        case MI_RV32_SWITCH_TBL: {
            const char *idx = gp_name(ins->ops[0].u.preg);
            uint32_t jtid   = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            uint32_t def_b  = redir_blk(ctx, jt->default_blk);
            uint32_t seq    = ctx->local_lbl_seq++;
            fprintf(out, "\tli.d $t7, %u\n", jt->num_entries);
            fprintf(out, "\tbltu %s, $t7, %ssw_%u\n", idx, lp, seq);
            fprintf(out, "\tb %sF%u_B%u\n", lp, mf->fn_index, def_b);
            fprintf(out, "%ssw_%u:\n", lp, seq);
            fprintf(out, "\tslli.d $t7, %s, 2\n", idx);
            fprintf(out, "\tla.local $t8, %sF%u_JT%u\n", lp, mf->fn_index, jtid);
            fprintf(out, "\tadd.d $t7, $t8, $t7\n");
            fprintf(out, "\tld.w $t7, $t7, 0\n");
            fprintf(out, "\tadd.d $t7, $t8, $t7\n");
            fprintf(out, "\tjr $t7\n");
            fprintf(out, "\t.section .rodata\n\t.p2align 2\n");
            fprintf(out, "%sF%u_JT%u:\n", lp, mf->fn_index, jtid);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                fprintf(out, "\t.word %sF%u_B%u - %sF%u_JT%u\n",
                        lp, mf->fn_index, redir_blk(ctx, jt->targets[k]),
                        lp, mf->fn_index, jtid);
            }
            pir_asm_emit_section_directive(out, ctx->mod, target, mf->pir_fn->section,
                                           PIR_GSEG_DATA, false, false, true);
            return;
        }

        case MI_RV32_RET:
            fprintf(out, "\tret\n");
            return;

        case MI_RV32_UNIMP:
            fprintf(out, "\tbreak 0\n");
            return;

        /* ---- LoongArch64 128-bit LSX SIMD ---- */
        case MI_COPY:
            if (ins->width == 16u) {
                MPReg d = ins->ops[0].u.preg, s = ins->ops[1].u.preg;
                if (d != s) {
                    fprintf(out, "\tvori.b %s, %s, 0\n", vr_name(d), vr_name(s));
                }
                return;
            }
            pir_asm_unexpected_op("loongarch64", ins->op);

        case MI_VEC_LD: {
            MPReg d = ins->ops[0].u.preg, b = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *base = gp_name(b);
            if (disp < -2048 || disp > 2047) {
                fprintf(out, "\tli.d $t7, %" PRId64 "\n\tadd.d $t7, %s, $t7\n", disp, base);
                base = "$t7";
                disp = 0;
            }
            if (ins->width == 8u) {
                fprintf(out, "\tfld.d %s, %s, %" PRId64 "\n", fp_name(d), base, disp);
            } else {
                fprintf(out, "\tvld %s, %s, %" PRId64 "\n", vr_name(d), base, disp);
            }
            return;
        }

        case MI_VEC_ST: {
            MPReg s = ins->ops[0].u.preg, b = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            const char *base = gp_name(b);
            if (disp < -2048 || disp > 2047) {
                fprintf(out, "\tli.d $t7, %" PRId64 "\n\tadd.d $t7, %s, $t7\n", disp, base);
                base = "$t7";
                disp = 0;
            }
            if (ins->width == 8u) {
                fprintf(out, "\tfst.d %s, %s, %" PRId64 "\n", fp_name(s), base, disp);
            } else {
                fprintf(out, "\tvst %s, %s, %" PRId64 "\n", vr_name(s), base, disp);
            }
            return;
        }

        case MI_VEC_ZERO: {
            const char *vd = vr_name(ins->ops[0].u.preg);
            fprintf(out, "\tvxor.v %s, %s, %s\n", vd, vd, vd);
            return;
        }

        case MI_VEC_SPLAT: {
            const char *vd = vr_name(ins->ops[0].u.preg);
            char suf = la64_vec_isuf(ins->arr);
            if (ins->aux_id != 0u) {
                /* FP source lives in $f(s) == lane 0 of $vr(s). */
                fprintf(out, "\tvreplvei.%c %s, %s, 0\n",
                        (suf == 'd') ? 'd' : 'w', vd, vr_name(ins->ops[1].u.preg));
            } else {
                fprintf(out, "\tvreplgr2vr.%c %s, %s\n", suf, vd, gp_name(ins->ops[1].u.preg));
            }
            return;
        }

        case MI_VEC_EXTRACT: {
            char suf = la64_vec_isuf(ins->arr);
            int64_t lane = ins->ops[2].u.imm;
            if (ins->aux_id != 0u) {
                fprintf(out, "\tvreplvei.%c %s, %s, %" PRId64 "\n",
                        (suf == 'd') ? 'd' : 'w', vr_name(ins->ops[0].u.preg),
                        vr_name(ins->ops[1].u.preg), lane);
            } else {
                fprintf(out, "\tvpickve2gr.%c%s %s, %s, %" PRId64 "\n",
                        suf, ins->is_signed ? "" : "u",
                        gp_name(ins->ops[0].u.preg), vr_name(ins->ops[1].u.preg), lane);
            }
            return;
        }

        case MI_VEC_INSERT: {
            MPReg dp = ins->ops[0].u.preg, sp = ins->ops[1].u.preg, ep = ins->ops[2].u.preg;
            char suf = la64_vec_isuf(ins->arr);
            int64_t lane = ins->ops[3].u.imm;
            if (ins->aux_id != 0u) {
                fprintf(out, "\tmovfr2gr.%c $t7, %s\n", (suf == 'd') ? 'd' : 's', fp_name(ep));
                if (dp != sp) {
                    fprintf(out, "\tvori.b %s, %s, 0\n", vr_name(dp), vr_name(sp));
                }
                fprintf(out, "\tvinsgr2vr.%c %s, $t7, %" PRId64 "\n",
                        (suf == 'd') ? 'd' : 'w', vr_name(dp), lane);
            } else {
                if (dp != sp) {
                    fprintf(out, "\tvori.b %s, %s, 0\n", vr_name(dp), vr_name(sp));
                }
                fprintf(out, "\tvinsgr2vr.%c %s, %s, %" PRId64 "\n",
                        suf, vr_name(dp), gp_name(ep), lane);
            }
            return;
        }

        case MI_VEC_SHUFFLE: {
            const char *vd = vr_name(ins->ops[0].u.preg);
            const char *va = vr_name(ins->ops[1].u.preg);
            const char *vb = vr_name(ins->ops[2].u.preg);
            int64_t lo = ins->ops[3].u.imm;
            int64_t hi = ins->ops[4].u.imm;
            fprintf(out, "\tli.d $t7, %" PRId64 "\n", lo);
            fprintf(out, "\tvinsgr2vr.d $vr20, $t7, 0\n");
            fprintf(out, "\tli.d $t7, %" PRId64 "\n", hi);
            fprintf(out, "\tvinsgr2vr.d $vr20, $t7, 1\n");
            /* vshuf.b vd, vj(16..31=vb), vk(0..15=va), va(mask) */
            fprintf(out, "\tvshuf.b %s, %s, %s, $vr20\n", vd, vb, va);
            return;
        }

        case MI_VEC_ADD:
        case MI_VEC_SUB:
        case MI_VEC_MUL:
        case MI_VEC_SHL:
        case MI_VEC_SHR:
        case MI_VEC_SAR: {
            const char *mn = (ins->op == MI_VEC_ADD) ? "vadd"
                           : (ins->op == MI_VEC_SUB) ? "vsub"
                           : (ins->op == MI_VEC_MUL) ? "vmul"
                           : (ins->op == MI_VEC_SHL) ? "vsll"
                           : (ins->op == MI_VEC_SHR) ? "vsrl" : "vsra";
            fprintf(out, "\t%s.%c %s, %s, %s\n", mn, la64_vec_isuf(ins->arr),
                    vr_name(ins->ops[0].u.preg), vr_name(ins->ops[1].u.preg),
                    vr_name(ins->ops[2].u.preg));
            return;
        }

        case MI_VEC_NEG:
            fprintf(out, "\tvneg.%c %s, %s\n", la64_vec_isuf(ins->arr),
                    vr_name(ins->ops[0].u.preg), vr_name(ins->ops[1].u.preg));
            return;

        case MI_VEC_AND:
        case MI_VEC_OR:
        case MI_VEC_XOR: {
            const char *mn = (ins->op == MI_VEC_AND) ? "vand.v"
                           : (ins->op == MI_VEC_OR)  ? "vor.v" : "vxor.v";
            fprintf(out, "\t%s %s, %s, %s\n", mn,
                    vr_name(ins->ops[0].u.preg), vr_name(ins->ops[1].u.preg),
                    vr_name(ins->ops[2].u.preg));
            return;
        }

        case MI_VEC_CMP: {
            const char *vd = vr_name(ins->ops[0].u.preg);
            const char *va = vr_name(ins->ops[1].u.preg);
            const char *vb = vr_name(ins->ops[2].u.preg);
            MCond cc = ins->ops[3].u.cond;
            char suf = la64_vec_isuf(ins->arr);
            const char *mn = "vseq";
            const char *us = "";
            bool swap = false, invert = false;
            switch ((unsigned)cc) {
                case MCOND_EQ: mn = "vseq"; break;
                case MCOND_NE: mn = "vseq"; invert = true; break;
                case MCOND_LT: mn = "vslt"; break;
                case MCOND_LE: mn = "vsle"; break;
                case MCOND_GT: mn = "vslt"; swap = true; break;
                case MCOND_GE: mn = "vsle"; swap = true; break;
                case MCOND_CC: mn = "vslt"; us = "u"; break;
                case MCOND_LS: mn = "vsle"; us = "u"; break;
                case MCOND_HI: mn = "vslt"; us = "u"; swap = true; break;
                case MCOND_CS: mn = "vsle"; us = "u"; swap = true; break;
                default: break;
            }
            fprintf(out, "\t%s.%c%s %s, %s, %s\n", mn, suf, us, vd,
                    swap ? vb : va, swap ? va : vb);
            if (invert) {
                fprintf(out, "\tvnor.v %s, %s, %s\n", vd, vd, vd);
            }
            return;
        }

        case MI_VEC_SELECT:
            /* vbitsel.v vd, vj(fv), vk(tv), va(mask) */
            fprintf(out, "\tvbitsel.v %s, %s, %s, %s\n",
                    vr_name(ins->ops[0].u.preg), vr_name(ins->ops[3].u.preg),
                    vr_name(ins->ops[2].u.preg), vr_name(ins->ops[1].u.preg));
            return;

        case MI_VEC_FADD:
        case MI_VEC_FSUB:
        case MI_VEC_FMUL:
        case MI_VEC_FDIV: {
            const char *mn = (ins->op == MI_VEC_FADD) ? "vfadd"
                           : (ins->op == MI_VEC_FSUB) ? "vfsub"
                           : (ins->op == MI_VEC_FMUL) ? "vfmul" : "vfdiv";
            fprintf(out, "\t%s.%c %s, %s, %s\n", mn, la64_vec_fsuf(ins->arr),
                    vr_name(ins->ops[0].u.preg), vr_name(ins->ops[1].u.preg),
                    vr_name(ins->ops[2].u.preg));
            return;
        }

        case MI_VEC_FNEG: {
            bool is_d = (pir_isel_vec_arr_elem_bytes(ins->arr) == 8u);
            fprintf(out, "\tvbitrevi.%c %s, %s, %u\n", is_d ? 'd' : 'w',
                    vr_name(ins->ops[0].u.preg), vr_name(ins->ops[1].u.preg),
                    is_d ? 63u : 31u);
            return;
        }

        case MI_VEC_FABS: {
            bool is_d = (pir_isel_vec_arr_elem_bytes(ins->arr) == 8u);
            fprintf(out, "\tvbitclri.%c %s, %s, %u\n", is_d ? 'd' : 'w',
                    vr_name(ins->ops[0].u.preg), vr_name(ins->ops[1].u.preg),
                    is_d ? 63u : 31u);
            return;
        }

        case MI_VEC_FSQRT:
            fprintf(out, "\tvfsqrt.%c %s, %s\n", la64_vec_fsuf(ins->arr),
                    vr_name(ins->ops[0].u.preg), vr_name(ins->ops[1].u.preg));
            return;

        case MI_VEC_FCMP: {
            const char *vd = vr_name(ins->ops[0].u.preg);
            const char *va = vr_name(ins->ops[1].u.preg);
            const char *vb = vr_name(ins->ops[2].u.preg);
            MCond cc = ins->ops[3].u.cond;
            bool unord = (ins->aux_id != 0u);
            bool swap = false;
            const char *cm = "ceq";
            switch ((unsigned)cc) {
                case MCOND_EQ: cm = unord ? "cueq" : "ceq"; break;
                case MCOND_NE: cm = unord ? "cune" : "cne"; break;
                case MCOND_LT: cm = unord ? "cult" : "clt"; break;
                case MCOND_LE: cm = unord ? "cule" : "cle"; break;
                case MCOND_GT: cm = unord ? "cult" : "clt"; swap = true; break;
                case MCOND_GE: cm = unord ? "cule" : "cle"; swap = true; break;
                default: break;
            }
            fprintf(out, "\tvfcmp.%s.%c %s, %s, %s\n", cm, la64_vec_fsuf(ins->arr),
                    vd, swap ? vb : va, swap ? va : vb);
            return;
        }

        case MI_VEC_CVT: {
            const char *vd = vr_name(ins->ops[0].u.preg);
            const char *vs = vr_name(ins->ops[1].u.preg);
            switch ((PirVecCvtKind)ins->aux_id) {
                case PIR_VCVT_SEXT_B2H:    fprintf(out, "\tvsllwil.h.b %s, %s, 0\n", vd, vs); break;
                case PIR_VCVT_SEXT_H2W:    fprintf(out, "\tvsllwil.w.h %s, %s, 0\n", vd, vs); break;
                case PIR_VCVT_SEXT_W2D:    fprintf(out, "\tvsllwil.d.w %s, %s, 0\n", vd, vs); break;
                case PIR_VCVT_ZEXT_B2H:    fprintf(out, "\tvsllwil.hu.bu %s, %s, 0\n", vd, vs); break;
                case PIR_VCVT_ZEXT_H2W:    fprintf(out, "\tvsllwil.wu.hu %s, %s, 0\n", vd, vs); break;
                case PIR_VCVT_ZEXT_W2D:    fprintf(out, "\tvsllwil.du.wu %s, %s, 0\n", vd, vs); break;
                case PIR_VCVT_TRUNC_H2B:   fprintf(out, "\tvpickev.b %s, %s, %s\n", vd, vs, vs); break;
                case PIR_VCVT_TRUNC_W2H:   fprintf(out, "\tvpickev.h %s, %s, %s\n", vd, vs, vs); break;
                case PIR_VCVT_TRUNC_D2W:   fprintf(out, "\tvpickev.w %s, %s, %s\n", vd, vs, vs); break;
                case PIR_VCVT_SITOFP_W2S:  fprintf(out, "\tvffint.s.w %s, %s\n", vd, vs); break;
                case PIR_VCVT_UITOFP_W2S:  fprintf(out, "\tvffint.s.wu %s, %s\n", vd, vs); break;
                case PIR_VCVT_SITOFP_D2D:  fprintf(out, "\tvffint.d.l %s, %s\n", vd, vs); break;
                case PIR_VCVT_UITOFP_D2D:  fprintf(out, "\tvffint.d.lu %s, %s\n", vd, vs); break;
                case PIR_VCVT_FPTOSI_S2W:  fprintf(out, "\tvftintrz.w.s %s, %s\n", vd, vs); break;
                case PIR_VCVT_FPTOUI_S2W:  fprintf(out, "\tvftintrz.wu.s %s, %s\n", vd, vs); break;
                case PIR_VCVT_FPTOSI_D2D:  fprintf(out, "\tvftintrz.l.d %s, %s\n", vd, vs); break;
                case PIR_VCVT_FPTOUI_D2D:  fprintf(out, "\tvftintrz.lu.d %s, %s\n", vd, vs); break;
                case PIR_VCVT_FPEXT_S2D:   fprintf(out, "\tvfcvtl.d.s %s, %s\n", vd, vs); break;
                case PIR_VCVT_FPTRUNC_D2S: fprintf(out, "\tvfcvt.s.d %s, %s, %s\n", vd, vs, vs); break;
                case PIR_VCVT_NONE:        break;
            }
            return;
        }

        case MI_VEC_FROM_GP: {
            const char *vd = vr_name(ins->ops[0].u.preg);
            fprintf(out, "\tvreplgr2vr.d %s, %s\n", vd, gp_name(ins->ops[1].u.preg));
            if (ins->width == 16u && ins->op_count >= 3u) {
                fprintf(out, "\tvinsgr2vr.d %s, %s, 1\n", vd, gp_name(ins->ops[2].u.preg));
            }
            return;
        }

        case MI_VEC_TO_GP:
            fprintf(out, "\tvpickve2gr.d %s, %s, %" PRId64 "\n",
                    gp_name(ins->ops[0].u.preg), vr_name(ins->ops[1].u.preg), ins->ops[2].u.imm);
            return;

        case MI_VEC_ABI_COPY:
            if (ins->aux_width == 0u) {
                fprintf(out, "\tvori.b %s, $vr%u, 0\n", vr_name(ins->ops[0].u.preg), ins->aux_id & 31u);
            } else {
                fprintf(out, "\tvori.b $vr%u, %s, 0\n", ins->aux_id & 31u, vr_name(ins->ops[0].u.preg));
            }
            return;

        default:
            pir_asm_unexpected_op("loongarch64", ins->op);
    }
}

static uint32_t la64_max_inst_words(const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return 0u;
        case MI_RV32_ATOMIC_RMW:
        case MI_RV32_ATOMIC_CAS:
        case MI_RV32_FCVT_WU_F:
            return 32u;
        case MI_RV32_SWITCH_TBL:
        case MI_VEC_SHUFFLE:
            return 12u;
        case MI_RV32_FCVT_F_WU:
            return 10u;
        case MI_VEC_LD:
        case MI_VEC_ST:
            return 6u;
        case MI_VEC_INSERT:
            return 3u;
        case MI_RV32_SYM_ADDR: {
            int64_t off = ins->ops[1].u.sym.offset;
            if (off == 0) return 2u;
            if (off >= -2048 && off <= 2047) return 3u;
            return 7u;
        }
        case MI_RV32_ANDI:
        case MI_RV32_ORI:
        case MI_RV32_XORI: {
            int64_t imm = ins->ops[2].u.imm;
            return (imm >= 0 && imm <= 4095) ? 1u : 5u;
        }
        case MI_RV32_LI:
            return 4u;
        case MI_RV32_TLS_ADDR:
            return 3u;
        case MI_RV32_FEQ:
        case MI_RV32_FLT:
        case MI_RV32_FLE:
        case MI_RV32_FCVT_F_W:
        case MI_RV32_FCVT_W_F:
        case MI_RV32_BCC:
        case MI_VEC_CMP:
        case MI_VEC_FROM_GP:
            return 2u;
        default:
            return 1u;
    }
}

static bool la64_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    La64AsmCtx *ctx = (La64AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;

    uint64_t total_words = 0u;
    for (uint32_t b = 0u; b < mf->blocks.len; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            total_words += la64_max_inst_words(&blk->insts.data[j]);
        }
    }
    ctx->need_branch_relax = (total_words > 20000u);

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_RV32_J, &blk_redir, &blk_skip);
    ctx->mod       = mod;
    ctx->blk_redir = blk_redir;

    pir_asm_emit_func_prologue(out, mod, target, mf, 2u, "@", la64_needs_sym_quote);
    pir_asm_emit_blocks(out, mod, target, mf, blk_redir, blk_skip, MI_RV32_J, false, emit_inst, ctx);
    pir_asm_emit_func_epilogue(out, mod, target, mf, la64_needs_sym_quote);

    ctx->mod       = NULL;
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_loongarch64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    La64AsmCtx *ctx = (La64AsmCtx *)calloc(1u, sizeof(La64AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, la64_needs_sym_quote, la64_emit_function);
    ctx->base.header_prefix = "# Generated by pirc (LoongArch64 LP64D)\n";
}
