/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: BSD-3-Clause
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
    uint64_t bits;
    uint8_t  width; /* 4 or 8 */
} I386FpConst;

typedef struct {
    FILE                 *out;
    const PirTargetSpec  *target;
    uint32_t              local_seq;
    const uint32_t       *blk_redir;
    PIR_VEC(I386FpConst)  fp_pool;
} I386AsmCtx;

static uint32_t redir_blk(const I386AsmCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static bool i386_ci_eq(const char *a, const char *b) {
    while (*a && *b) {
        unsigned char ca = (unsigned char)*a++;
        unsigned char cb = (unsigned char)*b++;
        if (ca >= 'A' && ca <= 'Z') ca = (unsigned char)(ca + ('a' - 'A'));
        if (cb >= 'A' && cb <= 'Z') cb = (unsigned char)(cb + ('a' - 'A'));
        if (ca != cb) return false;
    }
    return *a == '\0' && *b == '\0';
}

static bool i386_needs_sym_quote(const char *s) {
    static const char *const RESERVED[] = {
        "eax", "ebx", "ecx", "edx", "esi", "edi", "ebp", "esp", "eip",
        "ax",  "bx",  "cx",  "dx",  "si",  "di",  "bp",  "sp",  "ip",
        "al",  "bl",  "cl",  "dl",  "ah",  "bh",  "ch",  "dh",
        "cs",  "ds",  "es",  "fs",  "gs",  "ss",  "st",  "eiz",
        "eflags", "flags", "mxcsr", "fpcr", "fpsr",
        "byte", "word", "dword", "qword", "tbyte", "oword",
        "mmword", "xmmword", "ymmword", "zmmword", "fword", "xword",
        "long", "float", "double",
        "ptr", "offset", "short", "near", "far", "flat", "seg",
        "not", "and", "or", "xor", "shl", "shr", "mod"
    };
    if (!s || !s[0]) return true;
    for (size_t i = 0u; i < sizeof(RESERVED) / sizeof(RESERVED[0]); ++i) {
        if (i386_ci_eq(s, RESERVED[i])) return true;
    }
    char lo[16];
    size_t len = strlen(s);
    if (len >= sizeof(lo)) return false;
    for (size_t i = 0u; i <= len; ++i) {
        unsigned char c = (unsigned char)s[i];
        lo[i] = (char)((c >= 'A' && c <= 'Z') ? (c + ('a' - 'A')) : c);
    }
    if ((lo[0] == 'x' || lo[0] == 'y' || lo[0] == 'z') &&
        lo[1] == 'm' && lo[2] == 'm' && lo[3] >= '0' && lo[3] <= '7' && len == 4u) {
        return true;
    }
    if (len == 3u &&
        ((lo[0] == 'm' && lo[1] == 'm') ||
         (lo[0] == 's' && lo[1] == 't') ||
         (lo[0] == 'f' && lo[1] == 'p')) &&
        lo[2] >= '0' && lo[2] <= '7') {
        return true;
    }
    return false;
}

static void i386_emit_sym(FILE *out, const PirTargetSpec *target, const char *name) {
    pir_asm_emit_sym(out, target, name, NULL, i386_needs_sym_quote);
}

static const char *i386_cc_str(MCond c) {
    switch (c) {
        case MCOND_EQ: return "e";
        case MCOND_NE: return "ne";
        case MCOND_CS: return "ae";
        case MCOND_CC: return "b";
        case MCOND_MI: return "s";
        case MCOND_PL: return "ns";
        case MCOND_VS: return "o";
        case MCOND_VC: return "no";
        case MCOND_HI: return "a";
        case MCOND_LS: return "be";
        case MCOND_GE: return "ge";
        case MCOND_LT: return "l";
        case MCOND_GT: return "g";
        case MCOND_LE: return "le";
        case MCOND_P:  return "p";
        case MCOND_NP: return "np";
    }
    return "e";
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

static const char *ptr_qual(uint8_t w) {
    if (w == 1u) return "byte ptr";
    if (w == 2u) return "word ptr";
    if (w == 4u) return "dword ptr";
    return "qword ptr";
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

static uint32_t add_fp_const(I386AsmCtx *ctx, uint64_t bits, uint8_t width) {
    for (uint32_t i = 0u; i < ctx->fp_pool.len; ++i) {
        if (ctx->fp_pool.data[i].bits == bits && ctx->fp_pool.data[i].width == width) {
            return i;
        }
    }
    uint32_t id = ctx->fp_pool.len;
    I386FpConst fc;
    fc.bits  = bits;
    fc.width = width;
    PIR_VEC_PUSH(&ctx->fp_pool, fc);
    return id;
}

static bool i386_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    I386AsmCtx *ctx = (I386AsmCtx *)em->ctx;
    (void)target;
    fprintf(ctx->out, "\t.intel_syntax noprefix\n");
    pir_asm_emit_dwarf_files(ctx->out, mod);
    return true;
}

static void emit_inst(I386AsmCtx *ctx, const MFunc *mf, const MInst *ins) {
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
    const char *lp = pir_asm_lbl_pfx(target);
    char x0[16], x1[16];

    switch (ins->op) {
        case MI_NOP:
            return;

        case MI_X64_MOV_RR:
            if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                fprintf(out, "\tmov %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            }
            return;

        case MI_X64_MOV_RI: {
            uint32_t v = (uint32_t)ins->ops[1].u.imm;
            if (v == 0u) {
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
                fprintf(out, "\txchg %s, %s\n", gp32(btmp), gp32(val));
                fprintf(out, "\tmov byte ptr ");
                emit_mem_disp(out, bas, disp);
                fprintf(out, ", %s\n", gp8(btmp));
                fprintf(out, "\txchg %s, %s\n", gp32(btmp), gp32(val));
            } else {
                fprintf(out, "\tmov %s ", ptr_qual(ins->width));
                emit_mem_disp(out, bas, disp);
                fprintf(out, ", %s\n", gp_w(val, ins->width));
            }
            return;
        }

        case MI_X64_LEA:
            fprintf(out, "\tlea %s, ", gp32(ins->ops[0].u.preg));
            emit_mem_disp(out, ins->ops[1].u.preg, ins->ops[2].u.imm);
            fputc('\n', out);
            return;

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
        case MI_X64_ADD_RI:
            fprintf(out, "\tadd %s, %" PRId32 "\n", gp32(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm);
            return;
        case MI_X64_SUB_RR:
            fprintf(out, "\tsub %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_SUB_RI:
            fprintf(out, "\tsub %s, %" PRId32 "\n", gp32(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm);
            return;
        case MI_X64_ADC_RR:
            fprintf(out, "\tadc %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_SBB_RR:
            fprintf(out, "\tsbb %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_IMUL_RR:
            fprintf(out, "\timul %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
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
        case MI_X64_TEST_RR:
            fprintf(out, "\ttest %s, %s\n", gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;
        case MI_X64_TEST_RI:
            fprintf(out, "\ttest %s, %" PRId32 "\n", gp32(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm);
            return;

        case MI_X64_SETCC:
            fprintf(out, "\tset%s %s\n", i386_cc_str(ins->ops[1].u.cond), gp8(ins->ops[0].u.preg));
            return;
        case MI_X64_CMOVCC:
            fprintf(out, "\tcmov%s %s, %s\n", i386_cc_str(ins->ops[2].u.cond),
                    gp32(ins->ops[0].u.preg), gp32(ins->ops[1].u.preg));
            return;

        case MI_X64_MFENCE:
            fprintf(out, "\tmfence\n");
            return;

        case MI_X64_ATOMIC_RMW: {
            /* Pinned: ops[0]=eax (dst), ops[1]=ecx (ptr), ops[2]=edx (val). */
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            uint8_t w = ins->width;
            const char *pq = ptr_qual(w);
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
            fprintf(out, "\tlock cmpxchg %s [ebx], %s\n", ptr_qual(w), gp_w(X64_RCX, w));
            fprintf(out, "\tsete dl\n");
            fprintf(out, "\tmovzx edx, dl\n");
            if (w == 1u)      fprintf(out, "\tmovzx eax, al\n");
            else if (w == 2u) fprintf(out, "\tmovzx eax, ax\n");
            return;
        }

        case MI_RV32_LOAD_IMM_F64: {
            uint32_t cid = add_fp_const(ctx, (uint64_t)ins->ops[1].u.imm, ins->width);
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fprintf(out, "\t%s %s, %s [%sF%u_C%u]\n",
                    ins->width == 4u ? "movss" : "movsd", x0,
                    ptr_qual(ins->width), lp, mf->fn_index, cid);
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
            fprintf(out, "\t%s %s, %s ", ins->width == 4u ? "movss" : "movsd", x0, ptr_qual(ins->width));
            emit_mem_disp(out, ins->ops[1].u.preg, ins->ops[2].u.imm);
            fputc('\n', out);
            return;

        case MI_X64_MOVX_MR:
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fprintf(out, "\t%s %s ", ins->width == 4u ? "movss" : "movsd", ptr_qual(ins->width));
            emit_mem_disp(out, ins->ops[1].u.preg, ins->ops[2].u.imm);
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
        case MI_X64_UCOMISS: case MI_X64_UCOMISD:
        case MI_X64_CVTSS2SD: case MI_X64_CVTSD2SS:
        case MI_X64_PXOR: {
            const char *mn = (ins->op == MI_X64_ADDSS)   ? "addss"
                           : (ins->op == MI_X64_ADDSD)   ? "addsd"
                           : (ins->op == MI_X64_SUBSS)   ? "subss"
                           : (ins->op == MI_X64_SUBSD)   ? "subsd"
                           : (ins->op == MI_X64_MULSS)   ? "mulss"
                           : (ins->op == MI_X64_MULSD)   ? "mulsd"
                           : (ins->op == MI_X64_DIVSS)   ? "divss"
                           : (ins->op == MI_X64_DIVSD)   ? "divsd"
                           : (ins->op == MI_X64_UCOMISS) ? "ucomiss"
                           : (ins->op == MI_X64_UCOMISD) ? "ucomisd"
                           : (ins->op == MI_X64_CVTSS2SD)? "cvtss2sd"
                           : (ins->op == MI_X64_CVTSD2SS)? "cvtsd2ss" : "pxor";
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
            fprintf(out, "\tj%s %sF%u_B%u\n", i386_cc_str(ins->ops[0].u.cond),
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
            uint32_t def_b  = redir_blk(ctx, jt->default_blk);
            fprintf(out, "\tcmp %s, %u\n", idx, jt->num_entries);
            fprintf(out, "\tjae %sF%u_B%u\n", lp, mf->fn_index, def_b);
            fprintf(out, "\tjmp dword ptr [%sF%u_JT%u + %s*4]\n", lp, mf->fn_index, jtid, idx);
            fprintf(out, "\t.section .rodata\n\t.p2align 2\n");
            fprintf(out, "%sF%u_JT%u:\n", lp, mf->fn_index, jtid);
            for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                fprintf(out, "\t.long %sF%u_B%u\n", lp, mf->fn_index, redir_blk(ctx, jt->targets[k]));
            }
            pir_asm_emit_section_directive(out, NULL, target, mf->pir_fn->section,
                                           PIR_GSEG_DATA, false, false, true);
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

        case MI_COPY: case MI_PCOPY: case MI_FRAME_ADDR: case MI_LOAD_SLOT: case MI_STORE_SLOT:
        case MI_LOAD_INARG: case MI_INARG_ADDR: case MI_STORE_OUTARG: case MI_COPY_OUTARG_MEM:
        case MI_VA_START: case MI_CALL_ADJ_DOWN: case MI_CALL_ADJ_UP:
        case MI_X64_MOV_RM_IDX: case MI_X64_MOV_MR_IDX: case MI_X64_MOVX_RM_IDX: case MI_X64_MOVX_MR_IDX:
        case MI_X64_LEA_IDX: case MI_X64_IMUL_RRI:
        case MI_X64_SQRTSS: case MI_X64_SQRTSD:
        case MI_X64_PADDB: case MI_X64_PADDW: case MI_X64_PADDD: case MI_X64_PADDQ:
        case MI_X64_PSUBB: case MI_X64_PSUBW: case MI_X64_PSUBD: case MI_X64_PSUBQ:
        case MI_X64_PMULLW: case MI_X64_PAND: case MI_X64_POR: case MI_X64_PANDN:
        case MI_X64_ADDPS: case MI_X64_ADDPD: case MI_X64_SUBPS: case MI_X64_SUBPD:
        case MI_X64_MULPS: case MI_X64_MULPD: case MI_X64_DIVPS: case MI_X64_DIVPD:
        case MI_X64_MINPS: case MI_X64_MINPD: case MI_X64_MAXPS: case MI_X64_MAXPD:
        case MI_X64_PCMPEQB: case MI_X64_PCMPEQW: case MI_X64_PCMPEQD:
        case MI_X64_PCMPGTB: case MI_X64_PCMPGTW: case MI_X64_PCMPGTD:
        case MI_X64_CMPPS: case MI_X64_CMPPD: case MI_X64_PSHUFD:
        case MI_X64_PUNPCKLBW: case MI_X64_PUNPCKLWD: case MI_X64_PUNPCKLDQ: case MI_X64_PUNPCKLQDQ:
        case MI_X64_CVTDQ2PS: case MI_X64_CVTTPS2DQ:
        case MI_A64_MOVZ: case MI_A64_MOVN: case MI_A64_MOVK: case MI_A64_MOV_RR:
        case MI_A64_ADD_RR: case MI_A64_ADD_RI: case MI_A64_ADDS_RR: case MI_A64_ADDS_RI:
        case MI_A64_SUB_RR: case MI_A64_SUB_RI: case MI_A64_SUBS_RR: case MI_A64_SUBS_RI:
        case MI_A64_ADC: case MI_A64_ADCS: case MI_A64_SBC: case MI_A64_SBCS:
        case MI_A64_MUL: case MI_A64_MADD: case MI_A64_MSUB:
        case MI_A64_SMULL: case MI_A64_UMULL: case MI_A64_SMULH: case MI_A64_UMULH:
        case MI_A64_SDIV: case MI_A64_UDIV:
        case MI_A64_AND_RR: case MI_A64_ORR_RR: case MI_A64_EOR_RR:
        case MI_A64_AND_RI: case MI_A64_ORR_RI: case MI_A64_EOR_RI: case MI_A64_MVN:
        case MI_A64_LSL_RR: case MI_A64_LSR_RR: case MI_A64_ASR_RR: case MI_A64_ROR_RR:
        case MI_A64_LSL_RI: case MI_A64_LSR_RI: case MI_A64_ASR_RI: case MI_A64_ROR_RI:
        case MI_A64_CLZ: case MI_A64_RBIT: case MI_A64_REV: case MI_A64_REV16:
        case MI_A64_SXTB: case MI_A64_SXTH: case MI_A64_SXTW: case MI_A64_UXTB: case MI_A64_UXTH:
        case MI_A64_CMP_RR: case MI_A64_CMP_RI: case MI_A64_CMP_SXTW: case MI_A64_CMP_ASR63:
        case MI_A64_TST_RR: case MI_A64_CSET: case MI_A64_CSEL:
        case MI_A64_LDR: case MI_A64_LDR_REG: case MI_A64_STR: case MI_A64_STR_REG:
        case MI_A64_LDP: case MI_A64_STP: case MI_A64_MOV_SP:
        case MI_A64_SYM_ADDR: case MI_A64_TLS_ADDR:
        case MI_A64_LDAR: case MI_A64_STLR: case MI_A64_DMB:
        case MI_A64_ATOMIC_RMW: case MI_A64_ATOMIC_CAS:
        case MI_A64_FMOV_RR: case MI_A64_FMOV_G2F: case MI_A64_FMOV_F2G:
        case MI_A64_FADD: case MI_A64_FSUB: case MI_A64_FMUL: case MI_A64_FDIV:
        case MI_A64_FNEG: case MI_A64_FABS: case MI_A64_FSQRT:
        case MI_A64_FCMP: case MI_A64_FCSEL: case MI_A64_FCVT:
        case MI_A64_SCVTF: case MI_A64_UCVTF: case MI_A64_FCVTZS: case MI_A64_FCVTZU:
        case MI_A64_VADD: case MI_A64_VSUB: case MI_A64_VMUL:
        case MI_A64_VAND: case MI_A64_VORR: case MI_A64_VEOR: case MI_A64_VMVN:
        case MI_A64_VBSL: case MI_A64_VBIT:
        case MI_A64_VFADD: case MI_A64_VFSUB: case MI_A64_VFMUL: case MI_A64_VFDIV:
        case MI_A64_VFMIN: case MI_A64_VFMAX: case MI_A64_VFNEG:
        case MI_A64_VCMEQ: case MI_A64_VCMGT: case MI_A64_VCMGE: case MI_A64_VCMHI: case MI_A64_VCMHS:
        case MI_A64_VFCMEQ: case MI_A64_VFCMGT: case MI_A64_VFCMGE:
        case MI_A64_VDUP_GP: case MI_A64_VDUP_LANE: case MI_A64_VUMOV: case MI_A64_VFMOV_LANE:
        case MI_A64_VINS_GP: case MI_A64_VINS_LANE: case MI_A64_VSHL_S: case MI_A64_VSHL_U:
        case MI_A64_VNEG: case MI_A64_VCNT: case MI_A64_VADDV:
        case MI_A64_VSCVTF: case MI_A64_VUCVTF: case MI_A64_VFCVTZS: case MI_A64_VFCVTZU:
        case MI_A64_B: case MI_A64_BCOND: case MI_A64_CBZ: case MI_A64_CBNZ:
        case MI_A64_BL: case MI_A64_BLR: case MI_A64_SWITCH_TBL: case MI_A64_RET: case MI_A64_UDF:
        case MI_RV32_LI: case MI_RV32_MV: case MI_RV32_SYM_ADDR: case MI_RV32_TLS_ADDR:
        case MI_RV32_LD: case MI_RV32_ST: case MI_RV32_FLD: case MI_RV32_FST: case MI_RV32_MOV_SP:
        case MI_RV32_ADD: case MI_RV32_ADDI: case MI_RV32_SUB:
        case MI_RV32_MUL: case MI_RV32_MULH: case MI_RV32_MULHU:
        case MI_RV32_DIV: case MI_RV32_DIVU: case MI_RV32_REM: case MI_RV32_REMU:
        case MI_RV32_AND: case MI_RV32_ANDI: case MI_RV32_OR: case MI_RV32_ORI:
        case MI_RV32_XOR: case MI_RV32_XORI:
        case MI_RV32_SLL: case MI_RV32_SLLI: case MI_RV32_SRL: case MI_RV32_SRLI:
        case MI_RV32_SRA: case MI_RV32_SRAI:
        case MI_RV32_SLT: case MI_RV32_SLTI: case MI_RV32_SLTU: case MI_RV32_SLTIU:
        case MI_RV32_SEQZ: case MI_RV32_SNEZ:
        case MI_RV32_FENCE: case MI_RV32_ATOMIC_RMW: case MI_RV32_ATOMIC_CAS:
        case MI_RV32_FMV_RR: case MI_RV32_FMV_W_X: case MI_RV32_FMV_X_W:
        case MI_RV32_FADD: case MI_RV32_FSUB: case MI_RV32_FMUL: case MI_RV32_FDIV:
        case MI_RV32_FNEG: case MI_RV32_FABS: case MI_RV32_FSQRT:
        case MI_RV32_FEQ: case MI_RV32_FLT: case MI_RV32_FLE:
        case MI_RV32_FCVT_S_D: case MI_RV32_FCVT_D_S:
        case MI_RV32_FCVT_F_W: case MI_RV32_FCVT_F_WU:
        case MI_RV32_FCVT_W_F: case MI_RV32_FCVT_WU_F:
        case MI_RV32_J: case MI_RV32_BCC: case MI_RV32_CALL: case MI_RV32_CALL_IND:
        case MI_RV32_SWITCH_TBL: case MI_RV32_RET: case MI_RV32_UNIMP:
        case MI_PPC_LI: case MI_PPC_MR: case MI_PPC_SYM_ADDR: case MI_PPC_TLS_ADDR:
        case MI_PPC_LD: case MI_PPC_ST: case MI_PPC_STWU: case MI_PPC_FLD: case MI_PPC_FST:
        case MI_PPC_MOV_SP: case MI_PPC_MFLR: case MI_PPC_MTLR:
        case MI_PPC_ADD: case MI_PPC_ADDI: case MI_PPC_SUB:
        case MI_PPC_MULLW: case MI_PPC_MULHW: case MI_PPC_MULHWU:
        case MI_PPC_DIVW: case MI_PPC_DIVWU:
        case MI_PPC_AND: case MI_PPC_ANDI: case MI_PPC_OR: case MI_PPC_ORI:
        case MI_PPC_XOR: case MI_PPC_XORI:
        case MI_PPC_SLW: case MI_PPC_SLWI: case MI_PPC_SRW: case MI_PPC_SRWI:
        case MI_PPC_SRAW: case MI_PPC_SRAWI: case MI_PPC_EXTSB: case MI_PPC_EXTSH:
        case MI_PPC_CMPW: case MI_PPC_CMPWI: case MI_PPC_CMPLW: case MI_PPC_CMPLWI:
        case MI_PPC_SETCC:
        case MI_PPC_SYNC: case MI_PPC_ATOMIC_RMW: case MI_PPC_ATOMIC_CAS:
        case MI_PPC_FMR: case MI_PPC_LOAD_IMM_FP:
        case MI_PPC_FADD: case MI_PPC_FSUB: case MI_PPC_FMUL: case MI_PPC_FDIV:
        case MI_PPC_FNEG: case MI_PPC_FABS: case MI_PPC_FSQRT:
        case MI_PPC_FRSP: case MI_PPC_FCMPU: case MI_PPC_FCTIWZ:
        case MI_PPC_B: case MI_PPC_BC: case MI_PPC_CALL: case MI_PPC_CALL_IND:
        case MI_PPC_SWITCH_TBL: case MI_PPC_RET: case MI_PPC_TRAP:
        case MI_AVR_LI: case MI_AVR_MOV: case MI_AVR_SYM_ADDR:
        case MI_AVR_LD: case MI_AVR_ST: case MI_AVR_PUSH: case MI_AVR_POP:
        case MI_AVR_IN_SP: case MI_AVR_OUT_SP: case MI_AVR_ADJ_SP:
        case MI_AVR_ADD: case MI_AVR_ADDI: case MI_AVR_SUB: case MI_AVR_MUL: case MI_AVR_MUL_WIDE:
        case MI_AVR_AND: case MI_AVR_ANDI: case MI_AVR_OR: case MI_AVR_ORI: case MI_AVR_XOR: case MI_AVR_XORI:
        case MI_AVR_SHL: case MI_AVR_SHLI: case MI_AVR_SHR: case MI_AVR_SHRI: case MI_AVR_SAR: case MI_AVR_SARI:
        case MI_AVR_SEXT8: case MI_AVR_ZEXT8: case MI_AVR_CMP_SET: case MI_AVR_SELECT:
        case MI_AVR_ATOMIC_LD: case MI_AVR_ATOMIC_ST: case MI_AVR_ATOMIC_RMW: case MI_AVR_ATOMIC_CAS:
        case MI_AVR_JMP: case MI_AVR_BR_NZ: case MI_AVR_BR_Z: case MI_AVR_BR_CMP:
        case MI_AVR_CALL: case MI_AVR_ICALL: case MI_AVR_SWITCH_TBL: case MI_AVR_RET: case MI_AVR_TRAP:
        case MI_T2_LI: case MI_T2_MOV: case MI_T2_SYM_ADDR:
        case MI_T2_LD: case MI_T2_ST: case MI_T2_PUSH: case MI_T2_POP:
        case MI_T2_VPUSH: case MI_T2_VPOP: case MI_T2_ADJ_SP:
        case MI_T2_ADD: case MI_T2_ADDI: case MI_T2_SUB: case MI_T2_MUL:
        case MI_T2_MUL_WIDE: case MI_T2_DIV:
        case MI_T2_AND: case MI_T2_ANDI: case MI_T2_OR: case MI_T2_ORI:
        case MI_T2_XOR: case MI_T2_XORI:
        case MI_T2_SHL: case MI_T2_SHLI: case MI_T2_LSR: case MI_T2_LSRI:
        case MI_T2_ASR: case MI_T2_ASRI: case MI_T2_EXT: case MI_T2_BITOP:
        case MI_T2_CMP_SET: case MI_T2_SELECT:
        case MI_T2_VLD: case MI_T2_VST: case MI_T2_VMOV_F: case MI_T2_LOAD_IMM_FP:
        case MI_T2_VMOV_G2S: case MI_T2_VMOV_S2G: case MI_T2_VMOV_G2D: case MI_T2_VMOV_D2G:
        case MI_T2_PACK_S2: case MI_T2_UNPACK_S:
        case MI_T2_FADD: case MI_T2_FSUB: case MI_T2_FMUL: case MI_T2_FDIV:
        case MI_T2_FNEG: case MI_T2_FABS: case MI_T2_FSQRT:
        case MI_T2_FCVT_F2F: case MI_T2_FCVT_I2F: case MI_T2_FCVT_F2I:
        case MI_T2_FCMP_SET: case MI_T2_FSELECT:
        case MI_T2_DMB: case MI_T2_ATOMIC_LD: case MI_T2_ATOMIC_ST:
        case MI_T2_ATOMIC_RMW: case MI_T2_ATOMIC_CAS:
        case MI_T2_B: case MI_T2_BC: case MI_T2_BR_NZ: case MI_T2_BR_Z:
        case MI_T2_CALL: case MI_T2_CALL_IND: case MI_T2_SWITCH_TBL:
        case MI_T2_RET: case MI_T2_TRAP:
            fprintf(stderr, "pirc: i386 asm emitter encountered unexpected opcode %u\n", (unsigned)ins->op);
            abort();
    }
}

static bool i386_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    I386AsmCtx *ctx = (I386AsmCtx *)em->ctx;
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
    const char *lp = pir_asm_lbl_pfx(target);

    ctx->fp_pool.len = 0u;

    uint32_t nb = mf->blocks.len;
    uint32_t *blk_redir = nb ? (uint32_t *)malloc(nb * sizeof(uint32_t)) : NULL;
    bool     *blk_skip  = nb ? (bool *)calloc(nb, sizeof(bool)) : NULL;
    if (nb && (!blk_redir || !blk_skip)) abort();
    for (uint32_t b = 0u; b < nb; ++b) blk_redir[b] = b;
    for (uint32_t b = 1u; b < nb; ++b) {
        const MBlock *blk = &mf->blocks.data[b];
        if (blk->insts.len == 1u && blk->insts.data[0].op == MI_X64_JMP) {
            uint32_t tgt = blk->insts.data[0].ops[0].u.block_id;
            if (tgt != b) { blk_redir[b] = tgt; blk_skip[b] = true; }
        }
    }
    for (uint32_t b = 0u; b < nb; ++b) {
        uint32_t cur = blk_redir[b];
        for (uint32_t hops = 0u; hops < nb && blk_redir[cur] != cur; ++hops) cur = blk_redir[cur];
        blk_redir[b] = cur;
    }
    ctx->blk_redir = blk_redir;

    pir_asm_emit_func_prologue(out, mod, target, mf, 4u, "@", i386_needs_sym_quote);

    PirDwarfLocState loc_st = { 0u, false };
    for (uint32_t b = 0u; b < nb; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        if (b > 0u) fprintf(out, "%sF%u_B%u:\n", lp, mf->fn_index, b);
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_X64_JMP && j + 1u == blk->insts.len) {
                uint32_t next_b = b + 1u;
                while (next_b < nb && blk_skip[next_b]) next_b++;
                if (redir_blk(ctx, ins->ops[0].u.block_id) == next_b) continue;
            }
            pir_asm_emit_dwarf_loc(out, mod, mf->pir_fn, &loc_st, ins->loc_idx);
            emit_inst(ctx, mf, ins);
        }
    }

    pir_asm_emit_func_epilogue(out, mod, target, mf, i386_needs_sym_quote);

    if (ctx->fp_pool.len > 0u) {
        fprintf(out, "\t.section .rodata\n");
        for (uint32_t i = 0u; i < ctx->fp_pool.len; ++i) {
            const I386FpConst *fc = &ctx->fp_pool.data[i];
            if (fc->width == 4u) {
                fprintf(out, "\t.p2align 2\n%sF%u_C%u:\n\t.long 0x%08" PRIx32 "\n",
                        lp, mf->fn_index, i, (uint32_t)fc->bits);
            } else {
                fprintf(out, "\t.p2align 3\n%sF%u_C%u:\n\t.long 0x%08" PRIx32 ", 0x%08" PRIx32 "\n",
                        lp, mf->fn_index, i, (uint32_t)(fc->bits & 0xFFFFFFFFu),
                        (uint32_t)(fc->bits >> 32u));
            }
        }
    }

    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return true;
}

static bool i386_emit_globals(PirCodeEmitter *em, const PirModule *mod,
                              const PirTargetSpec *target) {
    I386AsmCtx *ctx = (I386AsmCtx *)em->ctx;
    return pir_asm_emit_globals(ctx->out, mod, target, i386_needs_sym_quote);
}

static bool i386_emit_footer(PirCodeEmitter *em, const PirModule *mod,
                             const PirTargetSpec *target) {
    I386AsmCtx *ctx = (I386AsmCtx *)em->ctx;
    PIR_VEC_FREE(&ctx->fp_pool);
    return pir_asm_emit_module_footer(ctx->out, mod, target);
}

void pir_i386_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    I386AsmCtx *ctx = (I386AsmCtx *)calloc(1u, sizeof(I386AsmCtx));
    if (!ctx) abort();
    ctx->out    = out;
    ctx->target = target;

    em->ctx                = ctx;
    em->emit_module_header = i386_emit_header;
    em->emit_function      = i386_emit_function;
    em->emit_globals       = i386_emit_globals;
    em->emit_module_footer = i386_emit_footer;
}
