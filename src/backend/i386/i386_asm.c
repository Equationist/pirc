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

        default:
            pir_asm_unexpected_op("i386", ins->op);
    }
}

static bool i386_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    I386AsmCtx *ctx = (I386AsmCtx *)em->ctx;
    FILE *out = ctx->out;
    const PirTargetSpec *target = ctx->target;
    const char *lp = pir_asm_lbl_pfx(target);

    ctx->fp_pool.len = 0u;

    uint32_t nb = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_X64_JMP, &blk_redir, &blk_skip);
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
