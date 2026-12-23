/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * x86 32-bit (i386) Intel-Syntax ELF32 Assembly Emitter.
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
    PirConstPool    fp_pool;
} I386AsmCtx;

static uint32_t redir_blk(const I386AsmCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static void i386_emit_sym(FILE *out, const PirTargetSpec *target, const char *name) {
    pir_asm_emit_sym(out, target, name, NULL, pir_asm_x86_needs_sym_quote);
}

static const char *gp32(MPReg p) {
    static const char *R32[8] = { "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi" };
    return R32[x64_reg_num(p) & 7u];
}

static const char *gp16(MPReg p) {
    static const char *R16[8] = { "ax", "cx", "dx", "bx", "sp", "bp", "si", "di" };
    return R16[x64_reg_num(p) & 7u];
}

static const char *gp8(MPReg p) {
    static const char *R8[4] = { "al", "cl", "dl", "bl" };
    return R8[x64_reg_num(p) & 3u];
}

static const char *gp_w(MPReg p, uint8_t w) {
    if (w == 1u) return gp8(p);
    if (w == 2u) return gp16(p);
    return gp32(p);
}

static void fmt_xmm(char *buf, size_t cap, MPReg p) {
    snprintf(buf, cap, "xmm%u", x64_reg_num(p) & 7u);
}

static void emit_mem_disp(FILE *out, MPReg base, int64_t disp) {
    if (disp == 0) {
        fprintf(out, "[%s]", gp32(base));
    } else if (disp > 0) {
        fprintf(out, "[%s + %" PRId64 "]", gp32(base), disp);
    } else {
        fprintf(out, "[%s - %" PRId64 "]", gp32(base), -disp);
    }
}

static void emit_mem_sib(FILE *out, MPReg base, MPReg idx, uint8_t scale_log2, int64_t disp) {
    uint32_t sc = 1u << (scale_log2 & 3u);
    if (sc > 1u) {
        fprintf(out, "[%s + %s*%u", gp32(base), gp32(idx), sc);
    } else {
        fprintf(out, "[%s + %s", gp32(base), gp32(idx));
    }
    if (disp > 0) fprintf(out, " + %" PRId64, disp);
    else if (disp < 0) fprintf(out, " - %" PRId64, -disp);
    fputc(']', out);
}

static void emit_inst(void *vctx, const MFunc *mf, const MInst *ins) {
    I386AsmCtx *ctx = (I386AsmCtx *)vctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const char *lp = pir_asm_lbl_pfx(target);
    char x0[16], x1[16];

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_X64_MOV_RR:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\tmov %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            }
            return;

        case MI_X64_MOV_RI: {
            uint32_t v = (uint32_t)ins->ops[1].u.imm;
            if (v == 0u && ins->aux_id == 1u) {
                fprintf(out, "\txor %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\tmov %s, %" PRIu32 "\n", gp32(ins->ops[0].u.preg), v);
            }
            return;
        }

        case MI_X64_MOVSX:
            fprintf(out, "\tmovsx %s, %s\n", gp32(ins->ops[0].u.preg),
                    gp_w(ins->ops[1].u.preg, ins->aux_width));
            return;

        case MI_X64_MOVZX:
            fprintf(out, "\tmovzx %s, %s\n", gp32(ins->ops[0].u.preg),
                    gp_w(ins->ops[1].u.preg, ins->aux_width));
            return;

        case MI_X64_MOV_RM: {
            MPReg dst = ins->ops[0].u.preg;
            MPReg bas = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            if (ins->width == 1u) {
                fprintf(out, "\t%s %s, byte ptr ", ins->is_signed ? "movsx" : "movzx", gp32(dst));
            } else if (ins->width == 2u) {
                fprintf(out, "\t%s %s, word ptr ", ins->is_signed ? "movsx" : "movzx", gp32(dst));
            } else {
                fprintf(out, "\tmov %s, dword ptr ", gp32(dst));
            }
            emit_mem_disp(out, bas, disp);
            fputc('\n', out);
            return;
        }

        case MI_X64_MOV_MR: {
            MPReg val = ins->ops[0].u.preg;
            MPReg bas = ins->ops[1].u.preg;
            int64_t disp = ins->ops[2].u.imm;
            if (ins->width == 1u && x64_reg_num(val) >= 4u) {
                /* esi/edi lack 8-bit subregisters on 32-bit x86: borrow eax (or ecx if bas==eax) via xchg. */
                MPReg btmp = (bas == X64_RAX) ? X64_RCX : X64_RAX;
                MPReg mem_bas = (bas == val) ? btmp : bas;
                fprintf(out, "\txchg %s, %s\n", gp32(btmp), gp32(val));
                fprintf(out, "\tmov byte ptr ");
                emit_mem_disp(out, mem_bas, disp);
                fprintf(out, ", %s\n", gp8(btmp));
                fprintf(out, "\txchg %s, %s\n", gp32(btmp), gp32(val));
            } else {
                fprintf(out, "\tmov %s ", pir_asm_x86_ptr_qual(ins->width));
                emit_mem_disp(out, bas, disp);
                fprintf(out, ", %s\n", gp_w(val, ins->width));
            }
            return;
        }

        case MI_X64_MOV_MI:
            fprintf(out, "\tmov %s ", pir_asm_x86_ptr_qual(ins->width));
            emit_mem_disp(out, ins->ops[1].u.preg, ins->ops[2].u.imm);
            fprintf(out, ", %" PRId32 "\n", (int32_t)ins->ops[0].u.imm);
            return;

        case MI_X64_MOV_RM_IDX: {
            MPReg dst = ins->ops[0].u.preg;
            MPReg bas = ins->ops[1].u.preg;
            MPReg idx = ins->ops[2].u.preg;
            int64_t disp = ins->ops[3].u.imm;
            if (ins->width == 1u) {
                fprintf(out, "\t%s %s, byte ptr ", ins->is_signed ? "movsx" : "movzx", gp32(dst));
            } else if (ins->width == 2u) {
                fprintf(out, "\t%s %s, word ptr ", ins->is_signed ? "movsx" : "movzx", gp32(dst));
            } else {
                fprintf(out, "\tmov %s, dword ptr ", gp32(dst));
            }
            emit_mem_sib(out, bas, idx, ins->aux_width, disp);
            fputc('\n', out);
            return;
        }

        case MI_X64_MOV_MI_IDX:
            fprintf(out, "\tmov %s ", pir_asm_x86_ptr_qual(ins->width));
            emit_mem_sib(out, ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            fprintf(out, ", %" PRId32 "\n", (int32_t)ins->ops[0].u.imm);
            return;

        case MI_X64_LEA_IDX:
            fprintf(out, "\tlea %s, ", gp32(ins->ops[0].u.preg));
            emit_mem_sib(out, ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            fputc('\n', out);
            return;

        case MI_X64_LEA: {
            MPReg d = ins->ops[0].u.preg;
            MPReg b = ins->ops[1].u.preg;
            if (ins->aux_id == 3u) {
                fprintf(out, "\tlea %s, [%s + %s*2]\n", gp32(d), gp32(b), gp32(b));
                return;
            }
            if (ins->aux_id == 5u) {
                fprintf(out, "\tlea %s, [%s + %s*4]\n", gp32(d), gp32(b), gp32(b));
                return;
            }
            if (ins->aux_id == 9u) {
                fprintf(out, "\tlea %s, [%s + %s*8]\n", gp32(d), gp32(b), gp32(b));
                return;
            }
            fprintf(out, "\tlea %s, ", gp32(d));
            emit_mem_disp(out, b, ins->ops[2].u.imm);
            fputc('\n', out);
            return;
        }

        case MI_X64_PUSH:
            fprintf(out, "\tpush %s\n", gp32(ins->ops[0].u.preg));
            return;

        case MI_X64_POP:
            fprintf(out, "\tpop %s\n", gp32(ins->ops[0].u.preg));
            return;

        case MI_X64_MOV_RSP:
            if (ins->aux_id == 0u) {
                fprintf(out, "\tmov %s, esp\n", gp32(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\tmov esp, %s\n", gp32(ins->ops[0].u.preg));
            }
            return;

        case MI_X64_SYM_ADDR:
            fprintf(out, "\tmov %s, offset ", gp32(ins->ops[0].u.preg));
            i386_emit_sym(out, target, ins->ops[1].u.sym.name);
            fputc('\n', out);
            return;

        case MI_X64_TLS_ADDR: {
            const char *d = gp32(ins->ops[0].u.preg);
            fprintf(out, "\tmov %s, dword ptr gs:[0]\n", d);
            fprintf(out, "\tlea %s, [%s + ", d, d);
            i386_emit_sym(out, target, ins->ops[1].u.sym.name);
            fprintf(out, "@NTPOFF]\n");
            return;
        }

        case MI_X64_ADD_RR:
            fprintf(out, "\tadd %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_ADD_RI: {
            int32_t imm = (int32_t)ins->ops[1].u.imm;
            if (ins->aux_id == 1u && (imm == 1 || imm == -1)) {
                fprintf(out, "\t%s %s\n", (imm == 1) ? "inc" : "dec", gp32(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\tadd %s, %" PRId32 "\n", gp32(ins->ops[0].u.preg), imm);
            }
            return;
        }
        case MI_X64_SUB_RR:
            fprintf(out, "\tsub %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_SUB_RI: {
            int32_t imm = (int32_t)ins->ops[1].u.imm;
            if (ins->aux_id == 1u && (imm == 1 || imm == -1)) {
                fprintf(out, "\t%s %s\n", (imm == -1) ? "inc" : "dec", gp32(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\tsub %s, %" PRId32 "\n", gp32(ins->ops[0].u.preg), imm);
            }
            return;
        }
        case MI_X64_ADC_RR:
            fprintf(out, "\tadc %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_SBB_RR:
            fprintf(out, "\tsbb %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_IMUL_RR:
            fprintf(out, "\timul %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_IMUL_RRI:
            fprintf(out, "\timul %s, %s, %" PRId32 "\n",
                    gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm);
            return;
        case MI_X64_MUL_1:
            fprintf(out, "\tmul %s\n", gp32(ins->ops[2].u.preg));
            return;
        case MI_X64_IMUL_1:
            fprintf(out, "\timul %s\n", gp32(ins->ops[2].u.preg));
            return;
        case MI_X64_CQO:
            fprintf(out, "\tcdq\n");
            return;
        case MI_X64_IDIV:
            fprintf(out, "\tidiv %s\n", gp32(ins->ops[2].u.preg));
            return;
        case MI_X64_DIV:
            fprintf(out, "\tdiv %s\n", gp32(ins->ops[2].u.preg));
            return;

        case MI_X64_AND_RR:
            fprintf(out, "\tand %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_AND_RI:
            fprintf(out, "\tand %s, %" PRId32 "\n", gp32(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm);
            return;
        case MI_X64_OR_RR:
            fprintf(out, "\tor %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_OR_RI:
            fprintf(out, "\tor %s, %" PRId32 "\n", gp32(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm);
            return;
        case MI_X64_XOR_RR:
            fprintf(out, "\txor %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_XOR_RI:
            fprintf(out, "\txor %s, %" PRId32 "\n", gp32(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm);
            return;
        case MI_X64_NEG:
            fprintf(out, "\tneg %s\n", gp32(ins->ops[0].u.preg));
            return;
        case MI_X64_NOT:
            fprintf(out, "\tnot %s\n", gp32(ins->ops[0].u.preg));
            return;

        case MI_X64_SHL_RI:
            fprintf(out, "\tshl %s, %" PRId64 "\n", gp32(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;
        case MI_X64_SHR_RI:
            fprintf(out, "\tshr %s, %" PRId64 "\n", gp32(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;
        case MI_X64_SAR_RI:
            fprintf(out, "\tsar %s, %" PRId64 "\n", gp32(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;
        case MI_X64_ROR_RI:
            fprintf(out, "\tror %s, %" PRId64 "\n", gp32(ins->ops[0].u.preg), ins->ops[1].u.imm);
            return;
        case MI_X64_SHL_CL:
            fprintf(out, "\tshl %s, cl\n", gp32(ins->ops[0].u.preg));
            return;
        case MI_X64_SHR_CL:
            fprintf(out, "\tshr %s, cl\n", gp32(ins->ops[0].u.preg));
            return;
        case MI_X64_SAR_CL:
            fprintf(out, "\tsar %s, cl\n", gp32(ins->ops[0].u.preg));
            return;
        case MI_X64_ROR_CL:
            fprintf(out, "\tror %s, cl\n", gp32(ins->ops[0].u.preg));
            return;

        case MI_X64_BSR:
            fprintf(out, "\tbsr %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_BSF:
            fprintf(out, "\tbsf %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_BSWAP:
            fprintf(out, "\tbswap %s\n", gp32(ins->ops[0].u.preg));
            return;

        case MI_X64_CMP_RR:
            fprintf(out, "\tcmp %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_CMP_RI:
            fprintf(out, "\tcmp %s, %" PRId32 "\n", gp32(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm);
            return;
        case MI_X64_ALU_RM:
        case MI_X64_ALU_RM_IDX: {
            const char *m = (ins->aux_id == (uint32_t)MI_X64_ADD_RR)  ? "add"
                          : (ins->aux_id == (uint32_t)MI_X64_SUB_RR)  ? "sub"
                          : (ins->aux_id == (uint32_t)MI_X64_IMUL_RR) ? "imul"
                          : (ins->aux_id == (uint32_t)MI_X64_AND_RR)  ? "and"
                          : (ins->aux_id == (uint32_t)MI_X64_OR_RR)   ? "or" : "xor";
            fprintf(out, "\t%s %s, dword ptr ", m, gp32(ins->ops[0].u.preg));
            if (ins->op == MI_X64_ALU_RM) {
                emit_mem_disp(out, ins->ops[1].u.preg, ins->ops[2].u.imm);
            } else {
                emit_mem_sib(out, ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            }
            fputc('\n', out);
            return;
        }
        case MI_X64_ALU_MI: {
            const char *m = (ins->aux_id == (uint32_t)MI_X64_ADD_RI) ? "add"
                          : (ins->aux_id == (uint32_t)MI_X64_SUB_RI) ? "sub"
                          : (ins->aux_id == (uint32_t)MI_X64_AND_RI) ? "and"
                          : (ins->aux_id == (uint32_t)MI_X64_OR_RI)  ? "or" : "xor";
            fprintf(out, "\t%s dword ptr ", m);
            emit_mem_disp(out, ins->ops[1].u.preg, ins->ops[2].u.imm);
            fprintf(out, ", %" PRId32 "\n", (int32_t)ins->ops[0].u.imm);
            return;
        }
        case MI_X64_CMP_RM:
        case MI_X64_CMP_RM_IDX:
            if (ins->aux_id != 0u) {
                fputs("\tcmp dword ptr ", out);
                if (ins->op == MI_X64_CMP_RM) {
                    emit_mem_disp(out, ins->ops[1].u.preg, ins->ops[2].u.imm);
                } else {
                    emit_mem_sib(out, ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
                }
                fprintf(out, ", %s\n", gp32(ins->ops[0].u.preg));
            } else {
                fprintf(out, "\tcmp %s, dword ptr ", gp32(ins->ops[0].u.preg));
                if (ins->op == MI_X64_CMP_RM) {
                    emit_mem_disp(out, ins->ops[1].u.preg, ins->ops[2].u.imm);
                } else {
                    emit_mem_sib(out, ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
                }
                fputc('\n', out);
            }
            return;
        case MI_X64_CMP_MI:
            fputs("\tcmp dword ptr ", out);
            emit_mem_disp(out, ins->ops[1].u.preg, ins->ops[2].u.imm);
            fprintf(out, ", %" PRId32 "\n", (int32_t)ins->ops[0].u.imm);
            return;
        case MI_X64_FP_RM:
        case MI_X64_FP_RM_IDX: {
            const char *m = (ins->aux_id == (uint32_t)MI_X64_ADDSS)   ? "addss"
                          : (ins->aux_id == (uint32_t)MI_X64_ADDSD)   ? "addsd"
                          : (ins->aux_id == (uint32_t)MI_X64_SUBSS)   ? "subss"
                          : (ins->aux_id == (uint32_t)MI_X64_SUBSD)   ? "subsd"
                          : (ins->aux_id == (uint32_t)MI_X64_MULSS)   ? "mulss"
                          : (ins->aux_id == (uint32_t)MI_X64_MULSD)   ? "mulsd"
                          : (ins->aux_id == (uint32_t)MI_X64_DIVSS)   ? "divss"
                          : (ins->aux_id == (uint32_t)MI_X64_DIVSD)   ? "divsd"
                          : (ins->aux_id == (uint32_t)MI_X64_UCOMISS) ? "ucomiss" : "ucomisd";
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fprintf(out, "\t%s %s, %s ", m, x0, pir_asm_x86_ptr_qual(ins->width));
            if (ins->op == MI_X64_FP_RM) {
                emit_mem_disp(out, ins->ops[1].u.preg, ins->ops[2].u.imm);
            } else {
                emit_mem_sib(out, ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            }
            fputc('\n', out);
            return;
        }
        case MI_X64_TEST_RR:
            fprintf(out, "\ttest %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_TEST_RI:
            fprintf(out, "\ttest %s, %" PRId32 "\n", gp32(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm);
            return;

        case MI_X64_SETCC:
            fprintf(out, "\tset%s %s\n", pir_asm_x86_cc_str(ins->ops[1].u.cond), gp8(ins->ops[0].u.preg));
            return;
        case MI_X64_CMOVCC:
            fprintf(out, "\tcmov%s %s, %s\n", pir_asm_x86_cc_str(ins->ops[2].u.cond),
                    gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;

        case MI_X64_MFENCE:
            fprintf(out, "\tmfence\n");
            return;

        case MI_X64_ATOMIC_RMW: {
            /* Pinned: ops[0]=eax (dst), ops[1]=ecx (ptr), ops[2]=edx (val). */
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            uint8_t w = ins->width;
            const char *pq = pir_asm_x86_ptr_qual(w);
            if (rop == PIR_RMW_XCHG) {
                fprintf(out, "\tmov eax, edx\n");
                fprintf(out, "\txchg %s [ecx], %s\n", pq, gp_w(X64_RAX, w));
            } else if (rop == PIR_RMW_ADD) {
                fprintf(out, "\tmov eax, edx\n");
                fprintf(out, "\tlock xadd %s [ecx], %s\n", pq, gp_w(X64_RAX, w));
            } else {
                uint32_t seq = ctx->local_seq++;
                const char *alu = (rop == PIR_RMW_SUB) ? "sub"
                                : (rop == PIR_RMW_AND) ? "and"
                                : (rop == PIR_RMW_OR)  ? "or" : "xor";
                fprintf(out, "\tpush ebx\n");
                if (w == 1u)      fprintf(out, "\tmovzx eax, byte ptr [ecx]\n");
                else if (w == 2u) fprintf(out, "\tmovzx eax, word ptr [ecx]\n");
                else              fprintf(out, "\tmov eax, dword ptr [ecx]\n");
                fprintf(out, "%srmw_%u:\n", lp, seq);
                fprintf(out, "\tmov ebx, eax\n");
                fprintf(out, "\t%s ebx, edx\n", alu);
                fprintf(out, "\tlock cmpxchg %s [ecx], %s\n", pq, gp_w(X64_RBX, w));
                fprintf(out, "\tjne %srmw_%u\n", lp, seq);
                fprintf(out, "\tpop ebx\n");
            }
            if (w == 1u)      fprintf(out, "\tmovzx eax, al\n");
            else if (w == 2u) fprintf(out, "\tmovzx eax, ax\n");
            return;
        }

        case MI_X64_ATOMIC_CAS: {
            /* Pinned: ops[0]=eax (in=exp, out=old), ops[1]=edx (out=ok), ops[2]=ebx (ptr), ops[3]=ecx (des). */
            uint8_t w = ins->width;
            fprintf(out, "\tlock cmpxchg %s [ebx], %s\n", pir_asm_x86_ptr_qual(w), gp_w(X64_RCX, w));
            fprintf(out, "\tsete dl\n");
            fprintf(out, "\tmovzx edx, dl\n");
            if (w == 1u)      fprintf(out, "\tmovzx eax, al\n");
            else if (w == 2u) fprintf(out, "\tmovzx eax, ax\n");
            return;
        }

        case MI_RV32_LOAD_IMM_F64: {
            if ((uint64_t)ins->ops[1].u.imm == 0u) {
                fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
                fprintf(out, "\txorps %s, %s\n", x0, x0);
                return;
            }
            uint32_t cid = pir_const_pool_add(&ctx->fp_pool, (uint64_t)ins->ops[1].u.imm, ins->width);
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fprintf(out, "\t%s %s, %s [%sFC%u_%u]\n",
                    ins->width == 4u ? "movss" : "movsd", x0,
                    pir_asm_x86_ptr_qual(ins->width), lp, mf->fn_index, cid);
            return;
        }

        case MI_X64_MOVX_RR:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
                fmt_xmm(x1, sizeof(x1), ins->ops[1].u.preg);
                fprintf(out, "\tmovaps %s, %s\n", x0, x1);
            }
            return;

        case MI_X64_MOVX_RM:
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fprintf(out, "\t%s %s, %s ", ins->width == 4u ? "movss" : "movsd", x0, pir_asm_x86_ptr_qual(ins->width));
            emit_mem_disp(out, ins->ops[1].u.preg, ins->ops[2].u.imm);
            fputc('\n', out);
            return;

        case MI_X64_MOVX_MR:
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fprintf(out, "\t%s %s ", ins->width == 4u ? "movss" : "movsd", pir_asm_x86_ptr_qual(ins->width));
            emit_mem_disp(out, ins->ops[1].u.preg, ins->ops[2].u.imm);
            fprintf(out, ", %s\n", x0);
            return;

        case MI_X64_MOVX_RM_IDX:
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fprintf(out, "\t%s %s, %s ", ins->width == 4u ? "movss" : "movsd", x0, pir_asm_x86_ptr_qual(ins->width));
            emit_mem_sib(out, ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            fputc('\n', out);
            return;

        case MI_X64_MOVX_MR_IDX:
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fprintf(out, "\t%s %s ", ins->width == 4u ? "movss" : "movsd", pir_asm_x86_ptr_qual(ins->width));
            emit_mem_sib(out, ins->ops[1].u.preg, ins->ops[2].u.preg, ins->aux_width, ins->ops[3].u.imm);
            fprintf(out, ", %s\n", x0);
            return;

        case MI_X64_MOV_G2X:
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fprintf(out, "\tmovd %s, %s\n", x0, gp32(ins->ops[1].u.preg));
            return;

        case MI_X64_MOV_X2G:
            fmt_xmm(x1, sizeof(x1), ins->ops[1].u.preg);
            fprintf(out, "\tmovd %s, %s\n", gp32(ins->ops[0].u.preg), x1);
            return;

        case MI_X64_ADDSS: case MI_X64_ADDSD:
        case MI_X64_SUBSS: case MI_X64_SUBSD:
        case MI_X64_MULSS: case MI_X64_MULSD:
        case MI_X64_DIVSS: case MI_X64_DIVSD:
        case MI_X64_SQRTSS: case MI_X64_SQRTSD:
        case MI_X64_UCOMISS: case MI_X64_UCOMISD:
        case MI_X64_CVTSS2SD: case MI_X64_CVTSD2SS:
        case MI_X64_ANDPS:
        case MI_X64_PXOR: {
            const char *mn = (ins->op == MI_X64_ADDSS)   ? "addss"
                           : (ins->op == MI_X64_ADDSD)   ? "addsd"
                           : (ins->op == MI_X64_SUBSS)   ? "subss"
                           : (ins->op == MI_X64_SUBSD)   ? "subsd"
                           : (ins->op == MI_X64_MULSS)   ? "mulss"
                           : (ins->op == MI_X64_MULSD)   ? "mulsd"
                           : (ins->op == MI_X64_DIVSS)   ? "divss"
                           : (ins->op == MI_X64_DIVSD)   ? "divsd"
                           : (ins->op == MI_X64_SQRTSS)  ? "sqrtss"
                           : (ins->op == MI_X64_SQRTSD)  ? "sqrtsd"
                           : (ins->op == MI_X64_UCOMISS) ? "ucomiss"
                           : (ins->op == MI_X64_UCOMISD) ? "ucomisd"
                           : (ins->op == MI_X64_CVTSS2SD)? "cvtss2sd"
                           : (ins->op == MI_X64_CVTSD2SS)? "cvtsd2ss"
                           : (ins->op == MI_X64_ANDPS)   ? "andps" : "pxor";
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fmt_xmm(x1, sizeof(x1), ins->ops[1].u.preg);
            fprintf(out, "\t%s %s, %s\n", mn, x0, x1);
            return;
        }

        case MI_X64_CVTSI2SS:
        case MI_X64_CVTSI2SD:
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fprintf(out, "\t%s %s, %s\n", ins->op == MI_X64_CVTSI2SS ? "cvtsi2ss" : "cvtsi2sd",
                    x0, gp32(ins->ops[1].u.preg));
            return;

        case MI_X64_CVTTSS2SI:
        case MI_X64_CVTTSD2SI:
            fmt_xmm(x1, sizeof(x1), ins->ops[1].u.preg);
            fprintf(out, "\t%s %s, %s\n", ins->op == MI_X64_CVTTSS2SI ? "cvttss2si" : "cvttsd2si",
                    gp32(ins->ops[0].u.preg), x1);
            return;

        case MI_X64_JMP:
            fprintf(out, "\tjmp %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_X64_JCC:
            fprintf(out, "\tj%s %sF%u_B%u\n", pir_asm_x86_cc_str(ins->ops[0].u.cond),
                    lp, mf->fn_index, redir_blk(ctx, ins->ops[1].u.block_id));
            return;

        case MI_X64_CALL:
        case MI_X64_CALL_IND: {
            uint32_t sret_pop = ins->aux_id & 0xFFu;
            uint32_t fp_ret_w = (ins->aux_id >> 8u) & 0xFFu;
            if (ins->op == MI_X64_CALL) {
                fputs("\tcall ", out);
                i386_emit_sym(out, target, ins->ops[0].u.sym.name);
                fputc('\n', out);
            } else {
                fprintf(out, "\tcall %s\n", gp32(ins->ops[0].u.preg));
            }
            if (sret_pop == 4u) {
                /* Callee popped hidden sret ptr with `ret 4`; restore caller's outgoing esp. */
                fprintf(out, "\tsub esp, 4\n");
            }
            if (fp_ret_w == 4u) {
                fprintf(out, "\tsub esp, 8\n\tfstp dword ptr [esp]\n"
                             "\tmovss xmm0, dword ptr [esp]\n\tadd esp, 8\n");
            } else if (fp_ret_w == 8u) {
                fprintf(out, "\tsub esp, 8\n\tfstp qword ptr [esp]\n"
                             "\tmovsd xmm0, qword ptr [esp]\n\tadd esp, 8\n");
            }
            return;
        }

        case MI_X64_SWITCH_TBL: {
            const char *idx = gp32(ins->ops[0].u.preg);
            uint32_t jtid   = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            if (!jt->skip_bounds_check) {
                uint32_t def_b = redir_blk(ctx, jt->default_blk);
                fprintf(out, "\tcmp %s, %u\n", idx, jt->num_entries);
                fprintf(out, "\tjae %sF%u_B%u\n", lp, mf->fn_index, def_b);
            }
            fprintf(out, "\tjmp dword ptr [%sF%u_JT%u + %s*4]\n", lp, mf->fn_index, jtid, idx);
            return;
        }

        case MI_X64_RET:
            if (ins->width == 4u) {
                fprintf(out, "\tsub esp, 8\n\tmovss dword ptr [esp], xmm0\n"
                             "\tfld dword ptr [esp]\n\tadd esp, 8\n");
            } else if (ins->width == 8u) {
                fprintf(out, "\tsub esp, 8\n\tmovsd qword ptr [esp], xmm0\n"
                             "\tfld qword ptr [esp]\n\tadd esp, 8\n");
            }
            if (ins->aux_id == 4u) {
                fprintf(out, "\tret 4\n");
            } else {
                fprintf(out, "\tret\n");
            }
            return;

        case MI_X64_UD2:
            fprintf(out, "\tud2\n");
            return;

        default:
            pir_asm_unexpected_op("i386", ins->op);
    }
}

static bool i386_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    I386AsmCtx *ctx = (I386AsmCtx *)em->ctx;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;

    ctx->fp_pool.len = 0u;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_X64_JMP, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    pir_asm_emit_func_prologue(out, mod, target, mf, 4u, "@", pir_asm_x86_needs_sym_quote);
    pir_asm_emit_blocks(out, mod, target, mf, blk_redir, blk_skip, MI_X64_JMP, false, emit_inst, ctx);
    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_x86_needs_sym_quote);
    if (mf->jtables.len > 0u) {
        const char *lp = pir_asm_lbl_pfx(target);
        fprintf(out, "\t.section .rodata\n");
        for (uint32_t j = 0u; j < mf->jtables.len; ++j) {
            const MJTable *jt = &mf->jtables.data[j];
            fprintf(out, "\t.p2align 2\n%sF%u_JT%u:\n", lp, mf->fn_index, j);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                fprintf(out, "\t.long %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, jt->targets[k]));
            }
        }
        pir_asm_emit_section_directive(out, mod, target, mf->pir_fn->section,
                                       PIR_GSEG_DATA, false, false, true);
    }
    pir_asm_emit_const_pool(out, target, mf->fn_index, &ctx->fp_pool, "FC", NULL);
    pir_const_pool_free(&ctx->fp_pool);

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

void pir_i386_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    I386AsmCtx *ctx = (I386AsmCtx *)calloc(1u, sizeof(I386AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, pir_asm_x86_needs_sym_quote, i386_emit_function);
    ctx->base.header_prefix = "\t.intel_syntax noprefix\n";
}
