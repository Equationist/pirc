/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

#include "backend/backend.h"

#include <inttypes.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "backend/asm_common.h"

/* =========================================================================
 * x86-64 Intel-Syntax Assembly Emitter (Mach-O & Linux ELF)
 * ========================================================================= */

typedef struct {
    PirAsmBaseCtx        base;
    uint32_t             local_seq;
    const uint32_t      *blk_redir;
    bool                 need_uw_tbl;
    bool                 had_error;
    PIR_VEC(uint32_t)    uw_lpads;
    PirConstPool         fp_pool;
} X64AsmCtx;

static uint32_t intern_fp_const(X64AsmCtx *ctx, uint64_t bits, uint8_t width, uint8_t elem_w) {
    if (elem_w == 4u) bits &= 0xFFFFFFFFULL;
    uint8_t packed_w = (uint8_t)((elem_w == 8u ? 0x80u : 0u) | (width & 0x7Fu));
    return pir_const_pool_add(&ctx->fp_pool, bits, packed_w);
}

static uint32_t redir_blk(const X64AsmCtx *ctx, uint32_t bid) {
    return ctx->blk_redir ? ctx->blk_redir[bid] : bid;
}

static void x64_emit_sym(FILE *out, const PirTargetSpec *target, const char *name) {
    pir_asm_emit_sym(out, target, name, NULL, pir_asm_x86_needs_sym_quote);
}

static const char *gp_name(MPReg p, uint8_t width) {
    static const char *R64[16] = {
        "rax", "rcx", "rdx", "rbx", "rsp", "rbp", "rsi", "rdi",
        "r8",  "r9",  "r10", "r11", "r12", "r13", "r14", "r15"
    };
    static const char *R32[16] = {
        "eax", "ecx", "edx", "ebx", "esp", "ebp", "esi", "edi",
        "r8d", "r9d", "r10d","r11d","r12d","r13d","r14d","r15d"
    };
    static const char *R16[16] = {
        "ax",  "cx",  "dx",  "bx",  "sp",  "bp",  "si",  "di",
        "r8w", "r9w", "r10w","r11w","r12w","r13w","r14w","r15w"
    };
    static const char *R8[16] = {
        "al",  "cl",  "dl",  "bl",  "spl", "bpl", "sil", "dil",
        "r8b", "r9b", "r10b","r11b","r12b","r13b","r14b","r15b"
    };
    uint32_t n = x64_reg_num(p) & 15u;
    if (width == 1u) return R8[n];
    if (width == 2u) return R16[n];
    if (width <= 4u) return R32[n];
    return R64[n];
}

static bool x64_is_hi_xmm(MPReg p) {
    return (x64_reg_num(p) & 31u) >= 16u;
}

static void fmt_xmm(char *buf, size_t cap, MPReg p) {
    snprintf(buf, cap, "xmm%u", x64_reg_num(p) & 31u);
}

static void fmt_ymm(char *buf, size_t cap, MPReg p) {
    snprintf(buf, cap, "ymm%u", x64_reg_num(p) & 31u);
}

static void fmt_zmm(char *buf, size_t cap, MPReg p) {
    snprintf(buf, cap, "zmm%u", x64_reg_num(p) & 31u);
}

static void fmt_vec_reg(char *buf, size_t cap, MPReg p, uint8_t width) {
    if (width == 64u)      fmt_zmm(buf, cap, p);
    else if (width == 32u) fmt_ymm(buf, cap, p);
    else                   fmt_xmm(buf, cap, p);
}

static void fmt_mem_base_disp(char *buf, size_t cap, MPReg base, int64_t disp) {
    const char *b = gp_name(base, 8u);
    if (disp == 0) {
        snprintf(buf, cap, "[%s]", b);
    } else if (disp > 0) {
        snprintf(buf, cap, "[%s + %" PRId64 "]", b, disp);
    } else {
        snprintf(buf, cap, "[%s - %" PRId64 "]", b, -disp);
    }
}

static void fmt_mem_idx(char *buf, size_t cap, MPReg base, MPReg idx, uint8_t sh, int64_t disp) {
    const char *b = gp_name(base, 8u);
    const char *i = gp_name(idx, 8u);
    unsigned scale = 1u << (sh & 3u);
    if (scale == 1u) {
        if (disp == 0)       snprintf(buf, cap, "[%s + %s]", b, i);
        else if (disp > 0)   snprintf(buf, cap, "[%s + %s + %" PRId64 "]", b, i, disp);
        else                 snprintf(buf, cap, "[%s + %s - %" PRId64 "]", b, i, -disp);
    } else {
        if (disp == 0)       snprintf(buf, cap, "[%s + %s*%u]", b, i, scale);
        else if (disp > 0)   snprintf(buf, cap, "[%s + %s*%u + %" PRId64 "]", b, i, scale, disp);
        else                 snprintf(buf, cap, "[%s + %s*%u - %" PRId64 "]", b, i, scale, -disp);
    }
}

static void emit_mem_op(FILE *out, const PirTargetSpec *target,
                        const MOperand *base, int64_t disp, const char *idx_mem) {
    if (idx_mem) {
        fputs(idx_mem, out);
        return;
    }
    if (base->kind == MOP_SYM) {
        int64_t d = base->u.sym.offset + disp;
        fputs("[rip + ", out);
        x64_emit_sym(out, target, base->u.sym.name);
        if (d > 0)      fprintf(out, " + %" PRId64, d);
        else if (d < 0) fprintf(out, " - %" PRId64, -d);
        fputc(']', out);
        return;
    }
    char buf[64];
    fmt_mem_base_disp(buf, sizeof(buf), base->u.preg, disp);
    fputs(buf, out);
}

static void emit_gp_load(FILE *out, const PirTargetSpec *target, MPReg dst,
                         const MOperand *base, int64_t disp, const char *idx_mem,
                         uint8_t width, bool is_signed, bool sext64) {
    if (width == 1u) {
        fprintf(out, "\t%s %s, byte ptr ",
                is_signed ? "movsx" : "movzx",
                gp_name(dst, (is_signed && sext64) ? 8u : 4u));
    } else if (width == 2u) {
        fprintf(out, "\t%s %s, word ptr ",
                is_signed ? "movsx" : "movzx",
                gp_name(dst, (is_signed && sext64) ? 8u : 4u));
    } else if (width == 4u) {
        if (is_signed && sext64) {
            fprintf(out, "\tmovsxd %s, dword ptr ", gp_name(dst, 8u));
        } else {
            fprintf(out, "\tmov %s, dword ptr ", gp_name(dst, 4u));
        }
    } else {
        fprintf(out, "\tmov %s, qword ptr ", gp_name(dst, 8u));
    }
    emit_mem_op(out, target, base, disp, idx_mem);
    fputc('\n', out);
}

static void emit_xmm_load_store(FILE *out, const PirTargetSpec *target, bool use_vex,
                                bool is_load, MPReg reg,
                                const MOperand *base, int64_t disp, const char *idx_mem,
                                uint8_t width, uint32_t dom) {
    char xb[16];
    if (width == 64u) {
        const char *m64 = (dom == 1u) ? "vmovups" : (dom == 2u) ? "vmovupd" : "vmovdqu32";
        fmt_zmm(xb, sizeof(xb), reg);
        if (is_load) {
            fprintf(out, "\t%s %s, zmmword ptr ", m64, xb);
            emit_mem_op(out, target, base, disp, idx_mem);
            fputc('\n', out);
        } else {
            fprintf(out, "\t%s zmmword ptr ", m64);
            emit_mem_op(out, target, base, disp, idx_mem);
            fprintf(out, ", %s\n", xb);
        }
        return;
    }
    if (width == 32u) {
        const char *m32 = (dom == 1u) ? "vmovups"
                        : (dom == 2u) ? "vmovupd"
                        : x64_is_hi_xmm(reg) ? "vmovdqu32" : "vmovdqu";
        fmt_ymm(xb, sizeof(xb), reg);
        if (is_load) {
            fprintf(out, "\t%s %s, ymmword ptr ", m32, xb);
            emit_mem_op(out, target, base, disp, idx_mem);
            fputc('\n', out);
        } else {
            fprintf(out, "\t%s ymmword ptr ", m32);
            emit_mem_op(out, target, base, disp, idx_mem);
            fprintf(out, ", %s\n", xb);
        }
        return;
    }
    fmt_xmm(xb, sizeof(xb), reg);
    bool vex16 = use_vex || x64_is_hi_xmm(reg);
    const char *mnem = (width == 4u) ? (vex16 ? "vmovss" : "movss")
                     : (width == 8u) ? (vex16 ? "vmovsd" : "movsd")
                     : (dom == 2u)   ? (vex16 ? "vmovupd" : "movupd")
                     : (dom == 3u)   ? (x64_is_hi_xmm(reg) ? "vmovdqu32"
                                        : (use_vex ? "vmovdqu" : "movdqu"))
                                     : (vex16 ? "vmovups" : "movups");
    const char *qual = pir_asm_x86_ptr_qual(width);
    if (is_load) {
        fprintf(out, "\t%s %s, %s ", mnem, xb, qual);
        emit_mem_op(out, target, base, disp, idx_mem);
        fputc('\n', out);
    } else {
        fprintf(out, "\t%s %s ", mnem, qual);
        emit_mem_op(out, target, base, disp, idx_mem);
        fprintf(out, ", %s\n", xb);
    }
}

static void emit_inst(X64AsmCtx *ctx, const MFunc *mf, const MInst *ins) {
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const bool use_vex = pir_x64_use_vex(target);
    const char *lp = pir_asm_lbl_pfx(target);
    char x0[16], x1[16], mem[64];

    switch ((unsigned)ins->op) {
        case MI_NOP:
            return;

        case MI_X64_MOV_RR:
            if (ins->width == 8u && ins->ops[0].u.preg == ins->ops[1].u.preg) return;
            fprintf(out, "\tmov %s, %s\n",
                    gp_name(ins->ops[0].u.preg, ins->width),
                    gp_name(ins->ops[1].u.preg, ins->width));
            return;

        case MI_X64_MOV_RI: {
            MPReg dst = ins->ops[0].u.preg;
            uint64_t uv = (uint64_t)ins->ops[1].u.imm;
            if (uv == 0u && ins->aux_id == 1u) {
                const char *r32 = gp_name(dst, 4u);
                fprintf(out, "\txor %s, %s\n", r32, r32);
                return;
            }
            if (ins->width <= 4u) {
                fprintf(out, "\tmov %s, %" PRIu32 "\n", gp_name(dst, 4u), (uint32_t)uv);
            } else if (uv <= 0xFFFFFFFFULL) {
                /* 32-bit mov zero-extends into 64-bit register cleanly and compactly */
                fprintf(out, "\tmov %s, %" PRIu32 "\n", gp_name(dst, 4u), (uint32_t)uv);
            } else if ((int64_t)uv >= INT32_MIN && (int64_t)uv <= INT32_MAX) {
                fprintf(out, "\tmov %s, %" PRId64 "\n", gp_name(dst, 8u), (int64_t)uv);
            } else {
                fprintf(out, "\tmovabs %s, %" PRId64 "\n", gp_name(dst, 8u), (int64_t)uv);
            }
            return;
        }

        case MI_X64_MOVSX: {
            MPReg dst = ins->ops[0].u.preg;
            MPReg src = ins->ops[1].u.preg;
            if (ins->aux_width == 4u) {
                fprintf(out, "\tmovsxd %s, %s\n", gp_name(dst, 8u), gp_name(src, 4u));
            } else {
                fprintf(out, "\tmovsx %s, %s\n",
                        gp_name(dst, ins->width <= 4u ? 4u : 8u),
                        gp_name(src, ins->aux_width));
            }
            return;
        }

        case MI_X64_MOVZX:
            fprintf(out, "\tmovzx %s, %s\n",
                    gp_name(ins->ops[0].u.preg, 4u),
                    gp_name(ins->ops[1].u.preg, ins->aux_width));
            return;

        case MI_X64_MOV_RM:
            emit_gp_load(out, target, ins->ops[0].u.preg, &ins->ops[1], ins->ops[2].u.imm, NULL,
                         ins->width, ins->is_signed, ins->aux_lane2 == 8u);
            return;

        case MI_X64_MOV_RM_IDX:
            fmt_mem_idx(mem, sizeof(mem), ins->ops[1].u.preg, ins->ops[2].u.preg,
                        ins->aux_width, ins->ops[3].u.imm);
            emit_gp_load(out, target, ins->ops[0].u.preg, NULL, 0, mem,
                         ins->width, ins->is_signed, ins->aux_lane2 == 8u);
            return;

        case MI_X64_MOV_MR:
            fprintf(out, "\tmov %s ", pir_asm_x86_ptr_qual(ins->width));
            emit_mem_op(out, target, &ins->ops[1], ins->ops[2].u.imm, NULL);
            fprintf(out, ", %s\n", gp_name(ins->ops[0].u.preg, ins->width));
            return;

        case MI_X64_MOV_MR_IDX:
            fmt_mem_idx(mem, sizeof(mem), ins->ops[1].u.preg, ins->ops[2].u.preg,
                        ins->aux_width, ins->ops[3].u.imm);
            fprintf(out, "\tmov %s %s, %s\n",
                    pir_asm_x86_ptr_qual(ins->width), mem, gp_name(ins->ops[0].u.preg, ins->width));
            return;

        case MI_X64_MOVBE_RM:
            fprintf(out, "\tmovbe %s, %s ",
                    gp_name(ins->ops[0].u.preg, ins->width),
                    pir_asm_x86_ptr_qual(ins->width));
            emit_mem_op(out, target, &ins->ops[1], ins->ops[2].u.imm, NULL);
            fputc('\n', out);
            if (ins->width == 2u) {
                fprintf(out, "\tmovzx %s, %s\n",
                        gp_name(ins->ops[0].u.preg, 4u),
                        gp_name(ins->ops[0].u.preg, 2u));
            }
            return;

        case MI_X64_MOVBE_RM_IDX:
            fmt_mem_idx(mem, sizeof(mem), ins->ops[1].u.preg, ins->ops[2].u.preg,
                        ins->aux_width, ins->ops[3].u.imm);
            fprintf(out, "\tmovbe %s, %s %s\n",
                    gp_name(ins->ops[0].u.preg, ins->width),
                    pir_asm_x86_ptr_qual(ins->width), mem);
            if (ins->width == 2u) {
                fprintf(out, "\tmovzx %s, %s\n",
                        gp_name(ins->ops[0].u.preg, 4u),
                        gp_name(ins->ops[0].u.preg, 2u));
            }
            return;

        case MI_X64_MOVBE_MR:
            fprintf(out, "\tmovbe %s ", pir_asm_x86_ptr_qual(ins->width));
            emit_mem_op(out, target, &ins->ops[1], ins->ops[2].u.imm, NULL);
            fprintf(out, ", %s\n", gp_name(ins->ops[0].u.preg, ins->width));
            return;

        case MI_X64_MOVBE_MR_IDX:
            fmt_mem_idx(mem, sizeof(mem), ins->ops[1].u.preg, ins->ops[2].u.preg,
                        ins->aux_width, ins->ops[3].u.imm);
            fprintf(out, "\tmovbe %s %s, %s\n",
                    pir_asm_x86_ptr_qual(ins->width), mem,
                    gp_name(ins->ops[0].u.preg, ins->width));
            return;

        case MI_X64_MOV_MI:
            fprintf(out, "\tmov %s ", pir_asm_x86_ptr_qual(ins->width));
            emit_mem_op(out, target, &ins->ops[1], ins->ops[2].u.imm, NULL);
            fprintf(out, ", %" PRId64 "\n", ins->ops[0].u.imm);
            return;

        case MI_X64_MOV_MI_IDX:
            fmt_mem_idx(mem, sizeof(mem), ins->ops[1].u.preg, ins->ops[2].u.preg,
                        ins->aux_width, ins->ops[3].u.imm);
            fprintf(out, "\tmov %s %s, %" PRId64 "\n",
                    pir_asm_x86_ptr_qual(ins->width), mem, ins->ops[0].u.imm);
            return;

        case MI_X64_LEA:
            fmt_mem_base_disp(mem, sizeof(mem), ins->ops[1].u.preg, ins->ops[2].u.imm);
            fprintf(out, "\tlea %s, %s\n", gp_name(ins->ops[0].u.preg, ins->width <= 4u ? 4u : 8u), mem);
            return;

        case MI_X64_LEA_IDX:
            if (ins->op_count == 3u) {
                const char *ir = gp_name(ins->ops[1].u.preg, 8u);
                unsigned scale = 1u << (ins->aux_width & 3u);
                int64_t disp = ins->ops[2].u.imm;
                if (disp == 0)     snprintf(mem, sizeof(mem), "[%s*%u]", ir, scale);
                else if (disp > 0) snprintf(mem, sizeof(mem), "[%s*%u + %" PRId64 "]", ir, scale, disp);
                else               snprintf(mem, sizeof(mem), "[%s*%u - %" PRId64 "]", ir, scale, -disp);
            } else {
                fmt_mem_idx(mem, sizeof(mem), ins->ops[1].u.preg, ins->ops[2].u.preg,
                            ins->aux_width, ins->ops[3].u.imm);
            }
            fprintf(out, "\tlea %s, %s\n", gp_name(ins->ops[0].u.preg, ins->width <= 4u ? 4u : 8u), mem);
            return;

        case MI_X64_PUSH:
            fprintf(out, "\tpush %s\n", gp_name(ins->ops[0].u.preg, 8u));
            return;

        case MI_X64_POP:
            fprintf(out, "\tpop %s\n", gp_name(ins->ops[0].u.preg, 8u));
            return;

        case MI_X64_MOV_RSP:
            if (ins->aux_id == 3u) {
                /* Linux/generic static frame stack probe: ops[0] = imm bytes. */
                uint64_t pbytes = (uint64_t)ins->ops[0].u.imm;
                if (pbytes <= (uint64_t)INT32_MAX) {
                    fprintf(out, "\tmov r11, %" PRIu64 "\n", pbytes);
                } else {
                    fprintf(out, "\tmovabs r11, %" PRIu64 "\n", pbytes);
                }
                fprintf(out, "1:\n");
                fprintf(out, "\tcmp r11, 4096\n");
                fprintf(out, "\tjbe 2f\n");
                fprintf(out, "\tsub rsp, 4096\n");
                fprintf(out, "\tmov r10, qword ptr [rsp]\n");
                fprintf(out, "\tsub r11, 4096\n");
                fprintf(out, "\tjmp 1b\n");
                fprintf(out, "2:\n");
                fprintf(out, "\tsub rsp, r11\n");
                fprintf(out, "\tmov r10, qword ptr [rsp]\n");
                return;
            }
            if (ins->aux_id == 0u) {
                fprintf(out, "\tmov %s, rsp\n", gp_name(ins->ops[0].u.preg, 8u));
            } else if (ins->aux_id == 2u) {
                const char *r0 = gp_name(ins->ops[0].u.preg, 8u);
                fprintf(out, "\tmov r11, rsp\n");
                fprintf(out, "\tcmp r11, %s\n", r0);
                fprintf(out, "\tjbe 3f\n");
                fprintf(out, "1:\n");
                fprintf(out, "\tsub r11, 4096\n");
                fprintf(out, "\tcmp r11, %s\n", r0);
                fprintf(out, "\tjbe 2f\n");
                fprintf(out, "\tmov rsp, r11\n");
                fprintf(out, "\tor qword ptr [rsp], 0\n");
                fprintf(out, "\tjmp 1b\n");
                fprintf(out, "2:\n");
                fprintf(out, "\tmov rsp, %s\n", r0);
                fprintf(out, "\tor qword ptr [rsp], 0\n");
                fprintf(out, "3:\n");
                fprintf(out, "\tmov rsp, %s\n", r0);
            } else {
                fprintf(out, "\tmov rsp, %s\n", gp_name(ins->ops[0].u.preg, 8u));
            }
            return;

        case MI_X64_SYM_ADDR: {
            const char *dst = gp_name(ins->ops[0].u.preg, 8u);
            const char *name = ins->ops[1].u.sym.name;
            if (name && strncmp(name, "__pir_lsda_", 11) == 0) ctx->need_uw_tbl = true;
            bool use_got     = ins->ops[1].u.sym.use_got;
            if (use_got && pir_asm_obj_format(target) != PIR_OBJ_COFF) {
                fprintf(out, "\tmov %s, qword ptr [rip + ", dst);
                x64_emit_sym(out, target, name);
                fputs("@GOTPCREL]\n", out);
            } else {
                int64_t off = ins->ops[1].u.sym.offset;
                fprintf(out, "\tlea %s, [rip + ", dst);
                x64_emit_sym(out, target, name);
                if (off > 0)      fprintf(out, " + %" PRId64, off);
                else if (off < 0) fprintf(out, " - %" PRId64, -off);
                fputs("]\n", out);
            }
            return;
        }

        case MI_X64_TLS_ADDR: {
            const char *name = ins->ops[1].u.sym.name;
            if (pir_asm_is_macho(target)) {
                fputs("\tmov rdi, qword ptr [rip + ", out);
                x64_emit_sym(out, target, name);
                fputs("@TLVP]\n", out);
                fprintf(out, "\tcall qword ptr [rdi]\n");
            } else if (pir_asm_obj_format(target) == PIR_OBJ_COFF) {
                const char *dst = gp_name(ins->ops[0].u.preg, 8u);
                fputs("\tmov r11d, dword ptr [rip + _tls_index]\n", out);
                fputs("\tmov r10, qword ptr gs:[88]\n", out);
                fputs("\tmov r10, qword ptr [r10 + r11*8]\n", out);
                fprintf(out, "\tlea %s, [r10 + ", dst);
                x64_emit_sym(out, target, name);
                fputs("@SECREL32]\n", out);
            } else {
                const char *dst = gp_name(ins->ops[0].u.preg, 8u);
                fprintf(out, "\tmov %s, qword ptr fs:[0]\n", dst);
                if (ins->ops[1].u.sym.use_got) {
                    fprintf(out, "\tadd %s, qword ptr [rip + ", dst);
                    x64_emit_sym(out, target, name);
                    fputs("@GOTTPOFF]\n", out);
                } else {
                    fprintf(out, "\tlea %s, [%s + ", dst, dst);
                    x64_emit_sym(out, target, name);
                    fputs("@TPOFF]\n", out);
                }
            }
            return;
        }

        case MI_X64_ADD_RR: case MI_X64_SUB_RR:
        case MI_X64_ADC_RR: case MI_X64_SBB_RR:
        case MI_X64_IMUL_RR:
        case MI_X64_AND_RR: case MI_X64_OR_RR: case MI_X64_XOR_RR:
        case MI_X64_CMP_RR: case MI_X64_TEST_RR: case MI_X64_BT_RR: {
            const char *m = (ins->op == MI_X64_ADD_RR)  ? "add"
                          : (ins->op == MI_X64_SUB_RR)  ? "sub"
                          : (ins->op == MI_X64_ADC_RR)  ? "adc"
                          : (ins->op == MI_X64_SBB_RR)  ? "sbb"
                          : (ins->op == MI_X64_IMUL_RR) ? "imul"
                          : (ins->op == MI_X64_AND_RR)  ? "and"
                          : (ins->op == MI_X64_OR_RR)   ? "or"
                          : (ins->op == MI_X64_XOR_RR)  ? "xor"
                          : (ins->op == MI_X64_CMP_RR)  ? "cmp"
                          : (ins->op == MI_X64_BT_RR)   ? "bt" : "test";
            fprintf(out, "\t%s %s, %s\n", m,
                    gp_name(ins->ops[0].u.preg, ins->width),
                    gp_name(ins->ops[1].u.preg, ins->width));
            return;
        }

        case MI_X64_ADD_RI: case MI_X64_SUB_RI: case MI_X64_ADC_RI: case MI_X64_SBB_RI:
        case MI_X64_AND_RI: case MI_X64_OR_RI: case MI_X64_XOR_RI:
        case MI_X64_CMP_RI: case MI_X64_TEST_RI:
        case MI_X64_SHL_RI: case MI_X64_SHR_RI: case MI_X64_SAR_RI:
        case MI_X64_ROL_RI: case MI_X64_ROR_RI: {
            const char *m = (ins->op == MI_X64_ADD_RI)  ? "add"
                          : (ins->op == MI_X64_SUB_RI)  ? "sub"
                          : (ins->op == MI_X64_ADC_RI)  ? "adc"
                          : (ins->op == MI_X64_SBB_RI)  ? "sbb"
                          : (ins->op == MI_X64_AND_RI)  ? "and"
                          : (ins->op == MI_X64_OR_RI)   ? "or"
                          : (ins->op == MI_X64_XOR_RI)  ? "xor"
                          : (ins->op == MI_X64_CMP_RI)  ? "cmp"
                          : (ins->op == MI_X64_TEST_RI) ? "test"
                          : (ins->op == MI_X64_SHL_RI)  ? "shl"
                          : (ins->op == MI_X64_SHR_RI)  ? "shr"
                          : (ins->op == MI_X64_SAR_RI)  ? "sar"
                          : (ins->op == MI_X64_ROL_RI)  ? "rol" : "ror";
            fprintf(out, "\t%s %s, %" PRId64 "\n", m,
                    gp_name(ins->ops[0].u.preg, ins->width),
                    ins->ops[1].u.imm);
            return;
        }

        case MI_X64_SHRD_RI:
        case MI_X64_SHLD_RI:
            fprintf(out, "\t%s %s, %s, %" PRId64 "\n",
                    ins->op == MI_X64_SHRD_RI ? "shrd" : "shld",
                    gp_name(ins->ops[0].u.preg, ins->width),
                    gp_name(ins->ops[1].u.preg, ins->width),
                    ins->ops[2].u.imm);
            return;

        case MI_X64_ALU_RM:
        case MI_X64_ALU_RM_IDX: {
            const char *m = (ins->aux_id == (uint32_t)MI_X64_ADD_RR)  ? "add"
                          : (ins->aux_id == (uint32_t)MI_X64_SUB_RR)  ? "sub"
                          : (ins->aux_id == (uint32_t)MI_X64_IMUL_RR) ? "imul"
                          : (ins->aux_id == (uint32_t)MI_X64_AND_RR)  ? "and"
                          : (ins->aux_id == (uint32_t)MI_X64_OR_RR)   ? "or" : "xor";
            const char *imem = NULL;
            if (ins->op == MI_X64_ALU_RM_IDX) {
                fmt_mem_idx(mem, sizeof(mem), ins->ops[1].u.preg, ins->ops[2].u.preg,
                            ins->aux_width, ins->ops[3].u.imm);
                imem = mem;
            }
            fprintf(out, "\t%s %s, %s ", m,
                    gp_name(ins->ops[0].u.preg, ins->width),
                    pir_asm_x86_ptr_qual(ins->width));
            emit_mem_op(out, target, &ins->ops[1], ins->ops[2].u.imm, imem);
            fputc('\n', out);
            return;
        }

        case MI_X64_ALU_MI: {
            const char *m = (ins->aux_id == (uint32_t)MI_X64_ADD_RI) ? "add"
                          : (ins->aux_id == (uint32_t)MI_X64_SUB_RI) ? "sub"
                          : (ins->aux_id == (uint32_t)MI_X64_AND_RI) ? "and"
                          : (ins->aux_id == (uint32_t)MI_X64_OR_RI)  ? "or" : "xor";
            fprintf(out, "\t%s %s ", m, pir_asm_x86_ptr_qual(ins->width));
            emit_mem_op(out, target, &ins->ops[1], ins->ops[2].u.imm, NULL);
            fprintf(out, ", %" PRId64 "\n", ins->ops[0].u.imm);
            return;
        }

        case MI_X64_CMP_RM:
        case MI_X64_CMP_RM_IDX: {
            const char *imem = NULL;
            if (ins->op == MI_X64_CMP_RM_IDX) {
                fmt_mem_idx(mem, sizeof(mem), ins->ops[1].u.preg, ins->ops[2].u.preg,
                            ins->aux_width, ins->ops[3].u.imm);
                imem = mem;
            }
            if (ins->aux_id != 0u) {
                fprintf(out, "\tcmp %s ", pir_asm_x86_ptr_qual(ins->width));
                emit_mem_op(out, target, &ins->ops[1], ins->ops[2].u.imm, imem);
                fprintf(out, ", %s\n", gp_name(ins->ops[0].u.preg, ins->width));
            } else {
                fprintf(out, "\tcmp %s, %s ",
                        gp_name(ins->ops[0].u.preg, ins->width),
                        pir_asm_x86_ptr_qual(ins->width));
                emit_mem_op(out, target, &ins->ops[1], ins->ops[2].u.imm, imem);
                fputc('\n', out);
            }
            return;
        }

        case MI_X64_CMP_MI:
        case MI_X64_CMP_MI_IDX: {
            const char *imem = NULL;
            if (ins->op == MI_X64_CMP_MI_IDX) {
                fmt_mem_idx(mem, sizeof(mem), ins->ops[1].u.preg, ins->ops[2].u.preg,
                            ins->aux_width, ins->ops[3].u.imm);
                imem = mem;
            }
            fprintf(out, "\tcmp %s ", pir_asm_x86_ptr_qual(ins->width));
            emit_mem_op(out, target, &ins->ops[1], ins->ops[2].u.imm, imem);
            fprintf(out, ", %" PRId64 "\n", ins->ops[0].u.imm);
            return;
        }

        case MI_X64_TEST_MI:
        case MI_X64_TEST_MI_IDX: {
            const char *imem = NULL;
            if (ins->op == MI_X64_TEST_MI_IDX) {
                fmt_mem_idx(mem, sizeof(mem), ins->ops[1].u.preg, ins->ops[2].u.preg,
                            ins->aux_width, ins->ops[3].u.imm);
                imem = mem;
            }
            fprintf(out, "\ttest %s ", pir_asm_x86_ptr_qual(ins->width));
            emit_mem_op(out, target, &ins->ops[1], ins->ops[2].u.imm, imem);
            fprintf(out, ", %" PRId64 "\n", ins->ops[0].u.imm);
            return;
        }

        case MI_X64_IMUL_RRI:
            fprintf(out, "\timul %s, %s, %" PRId64 "\n",
                    gp_name(ins->ops[0].u.preg, ins->width),
                    gp_name(ins->ops[1].u.preg, ins->width),
                    ins->ops[2].u.imm);
            return;

        case MI_X64_MUL_1:
            fprintf(out, "\tmul %s\n", gp_name(ins->ops[0].u.preg, ins->width));
            return;

        case MI_X64_IMUL_1:
            fprintf(out, "\timul %s\n", gp_name(ins->ops[0].u.preg, ins->width));
            return;

        case MI_X64_CQO:
            fprintf(out, "\t%s\n", ins->width <= 4u ? "cdq" : "cqo");
            return;

        case MI_X64_IDIV:
            fprintf(out, "\tidiv %s\n", gp_name(ins->ops[0].u.preg, ins->width));
            return;

        case MI_X64_DIV:
            fprintf(out, "\tdiv %s\n", gp_name(ins->ops[0].u.preg, ins->width));
            return;

        case MI_X64_NEG:
            fprintf(out, "\tneg %s\n", gp_name(ins->ops[0].u.preg, ins->width));
            return;

        case MI_X64_NOT:
            fprintf(out, "\tnot %s\n", gp_name(ins->ops[0].u.preg, ins->width));
            return;

        case MI_X64_SHL_CL: case MI_X64_SHR_CL: case MI_X64_SAR_CL:
        case MI_X64_ROL_CL: case MI_X64_ROR_CL: {
            const char *m = (ins->op == MI_X64_SHL_CL) ? "shl"
                          : (ins->op == MI_X64_SHR_CL) ? "shr"
                          : (ins->op == MI_X64_SAR_CL) ? "sar"
                          : (ins->op == MI_X64_ROL_CL) ? "rol" : "ror";
            fprintf(out, "\t%s %s, cl\n", m, gp_name(ins->ops[0].u.preg, ins->width));
            return;
        }

        case MI_X64_BSR:
            fprintf(out, "\tbsr %s, %s\n",
                    gp_name(ins->ops[0].u.preg, ins->width),
                    gp_name(ins->ops[1].u.preg, ins->width));
            return;

        case MI_X64_BSF:
            /* rep bsf (0xF3 0x0F 0xBC) executes as tzcnt on BMI1+ CPUs (eliminating bsf's
             * false destination dependency) while remaining backward-compatible as bsf on
             * baseline x86-64 CPUs (x64_isel guards zero via explicit test+cmove). */
            fprintf(out, "\trep bsf %s, %s\n",
                    gp_name(ins->ops[0].u.preg, ins->width),
                    gp_name(ins->ops[1].u.preg, ins->width));
            return;

        case MI_X64_POPCNT:
        case MI_X64_LZCNT:
        case MI_X64_TZCNT: {
            const char *m = (ins->op == MI_X64_POPCNT) ? "popcnt"
                          : (ins->op == MI_X64_LZCNT)  ? "lzcnt" : "tzcnt";
            uint8_t bw = (ins->width <= 4u) ? 4u : 8u;
            fprintf(out, "\t%s %s, %s\n", m,
                    gp_name(ins->ops[0].u.preg, bw),
                    gp_name(ins->ops[1].u.preg, bw));
            return;
        }

        case MI_X64_BSWAP:
            if (ins->width == 2u) {
                fprintf(out, "\trol %s, 8\n", gp_name(ins->ops[0].u.preg, 2u));
                fprintf(out, "\tmovzx %s, %s\n",
                        gp_name(ins->ops[0].u.preg, 4u), gp_name(ins->ops[0].u.preg, 2u));
            } else {
                fprintf(out, "\tbswap %s\n", gp_name(ins->ops[0].u.preg, ins->width));
            }
            return;

        case MI_X64_ANDN: {
            uint8_t bw = (ins->width <= 4u) ? 4u : 8u;
            fprintf(out, "\tandn %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg, bw),
                    gp_name(ins->ops[1].u.preg, bw),
                    gp_name(ins->ops[2].u.preg, bw));
            return;
        }

        case MI_X64_BLSR:
        case MI_X64_BLSI: {
            uint8_t bw = (ins->width <= 4u) ? 4u : 8u;
            fprintf(out, "\t%s %s, %s\n",
                    (ins->op == MI_X64_BLSR) ? "blsr" : "blsi",
                    gp_name(ins->ops[0].u.preg, bw),
                    gp_name(ins->ops[1].u.preg, bw));
            return;
        }

        case MI_X64_SHLX:
        case MI_X64_SHRX:
        case MI_X64_SARX:
        case MI_X64_BZHI: {
            const char *m = (ins->op == MI_X64_SHLX) ? "shlx"
                          : (ins->op == MI_X64_SHRX) ? "shrx"
                          : (ins->op == MI_X64_SARX) ? "sarx" : "bzhi";
            uint8_t bw = (ins->width <= 4u) ? 4u : 8u;
            fprintf(out, "\t%s %s, %s, %s\n", m,
                    gp_name(ins->ops[0].u.preg, bw),
                    gp_name(ins->ops[1].u.preg, bw),
                    gp_name(ins->ops[2].u.preg, bw));
            return;
        }

        case MI_X64_RORX: {
            uint8_t bw = (ins->width <= 4u) ? 4u : 8u;
            fprintf(out, "\trorx %s, %s, %" PRId64 "\n",
                    gp_name(ins->ops[0].u.preg, bw),
                    gp_name(ins->ops[1].u.preg, bw),
                    ins->ops[2].u.imm);
            return;
        }

        case MI_X64_MULX: {
            uint8_t bw = (ins->width <= 4u) ? 4u : 8u;
            fprintf(out, "\tmulx %s, %s, %s\n",
                    gp_name(ins->ops[0].u.preg, bw),
                    gp_name(ins->ops[1].u.preg, bw),
                    gp_name(ins->ops[2].u.preg, bw));
            return;
        }

        case MI_X64_SETCC: {
            MPReg d = ins->ops[0].u.preg;
            fprintf(out, "\tset%s %s\n", pir_asm_x86_cc_str(ins->ops[1].u.cond), gp_name(d, 1u));
            fprintf(out, "\tmovzx %s, %s\n", gp_name(d, 4u), gp_name(d, 1u));
            return;
        }

        case MI_X64_CMOVCC:
            fprintf(out, "\tcmov%s %s, %s\n",
                    pir_asm_x86_cc_str(ins->ops[2].u.cond),
                    gp_name(ins->ops[0].u.preg, ins->width <= 4u ? 4u : 8u),
                    gp_name(ins->ops[1].u.preg, ins->width <= 4u ? 4u : 8u));
            return;

        case MI_X64_MFENCE:
            fprintf(out, "\tmfence\n");
            return;

        case MI_X64_ATOMIC_RMW: {
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            uint8_t w = ins->width;
            const char *q = pir_asm_x86_ptr_qual(w);
            if (rop == PIR_RMW_XCHG) {
                /* ops[0] = dst_old (defuse initialized to val), ops[1] = ptr */
                fprintf(out, "\txchg %s [%s], %s\n",
                        q, gp_name(ins->ops[1].u.preg, 8u), gp_name(ins->ops[0].u.preg, w));
            } else if (rop == PIR_RMW_ADD || rop == PIR_RMW_SUB) {
                /* ops[0] = dst_old (defuse initialized to val or -val), ops[1] = ptr */
                fprintf(out, "\tlock xadd %s [%s], %s\n",
                        q, gp_name(ins->ops[1].u.preg, 8u), gp_name(ins->ops[0].u.preg, w));
            } else if (rop == PIR_RMW_AND || rop == PIR_RMW_OR || rop == PIR_RMW_XOR) {
                /* AND / OR / XOR: CAS loop with fixed rax = old, ops[0]=ptr, ops[1]=val, ops[3]=tmp */
                uint32_t seq = ctx->local_seq++;
                const char *ptr = gp_name(ins->ops[0].u.preg, 8u);
                const char *val = gp_name(ins->ops[1].u.preg, w);
                const char *ra  = gp_name(X64_RAX, w);
                const char *rt  = gp_name(ins->ops[3].u.preg, w);
                const char *opm = (rop == PIR_RMW_AND) ? "and" : (rop == PIR_RMW_OR) ? "or" : "xor";
                fprintf(out, "\tmov %s, %s [%s]\n", ra, q, ptr);
                fprintf(out, "%sRMW_%u_%u:\n", lp, mf->fn_index, seq);
                fprintf(out, "\tmov %s, %s\n", rt, ra);
                fprintf(out, "\t%s %s, %s\n", opm, rt, val);
                fprintf(out, "\tlock cmpxchg %s [%s], %s\n", q, ptr, rt);
                fprintf(out, "\tjne %sRMW_%u_%u\n", lp, mf->fn_index, seq);
            } else {
                fprintf(stderr, "pirc internal error: x64 asm unhandled PirRmwOp %u\n", (unsigned)rop);
                ctx->had_error = true;
            }
            return;
        }

        case MI_X64_ATOMIC_CAS: {
            /* ops[0]=dst_ok, ops[1]=ptr, ops[2]=des, ops[3]=rax (defuse) */
            uint8_t w = ins->width;
            MPReg ok = ins->ops[0].u.preg;
            fprintf(out, "\tlock cmpxchg %s [%s], %s\n",
                    pir_asm_x86_ptr_qual(w),
                    gp_name(ins->ops[1].u.preg, 8u),
                    gp_name(ins->ops[2].u.preg, w));
            fprintf(out, "\tsete %s\n", gp_name(ok, 1u));
            fprintf(out, "\tmovzx %s, %s\n", gp_name(ok, 4u), gp_name(ok, 1u));
            return;
        }

        /* SSE2 / AVX2 / AVX-512 Scalar & Vector FP/Int */
        case MI_X64_MOVX_RR:
            if (ins->width == 64u) {
                fmt_zmm(x0, sizeof(x0), ins->ops[0].u.preg);
                fmt_zmm(x1, sizeof(x1), ins->ops[1].u.preg);
                fprintf(out, "\tvmovdqu32 %s, %s\n", x0, x1);
                return;
            }
            if (ins->width == 32u) {
                const char *m32 = (x64_is_hi_xmm(ins->ops[0].u.preg) ||
                                   x64_is_hi_xmm(ins->ops[1].u.preg))
                                  ? "vmovdqu32" : "vmovdqu";
                fmt_ymm(x0, sizeof(x0), ins->ops[0].u.preg);
                fmt_ymm(x1, sizeof(x1), ins->ops[1].u.preg);
                fprintf(out, "\t%s %s, %s\n", m32, x0, x1);
                return;
            }
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fmt_xmm(x1, sizeof(x1), ins->ops[1].u.preg);
            fprintf(out, "\t%s %s, %s\n", use_vex ? "vmovaps" : "movaps", x0, x1);
            return;

        case MI_X64_MOVX_RM:
            emit_xmm_load_store(out, target, use_vex, true, ins->ops[0].u.preg,
                                &ins->ops[1], ins->ops[2].u.imm, NULL, ins->width, ins->aux_id);
            return;

        case MI_X64_MOVX_RM_IDX:
            fmt_mem_idx(mem, sizeof(mem), ins->ops[1].u.preg, ins->ops[2].u.preg,
                        ins->aux_width, ins->ops[3].u.imm);
            emit_xmm_load_store(out, target, use_vex, true, ins->ops[0].u.preg,
                                NULL, 0, mem, ins->width, ins->aux_id);
            return;

        case MI_X64_MOVX_MR:
            emit_xmm_load_store(out, target, use_vex, false, ins->ops[0].u.preg,
                                &ins->ops[1], ins->ops[2].u.imm, NULL, ins->width, ins->aux_id);
            return;

        case MI_X64_MOVX_MR_IDX:
            fmt_mem_idx(mem, sizeof(mem), ins->ops[1].u.preg, ins->ops[2].u.preg,
                        ins->aux_width, ins->ops[3].u.imm);
            emit_xmm_load_store(out, target, use_vex, false, ins->ops[0].u.preg,
                                NULL, 0, mem, ins->width, ins->aux_id);
            return;

        case MI_X64_MOVX_RI: {
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            if (ins->width >= 16u) {
                uint8_t vw = (ins->width == 64u) ? 64u : (ins->width == 32u) ? 32u : 16u;
                uint8_t ew = (ins->aux_width == 4u) ? 4u : 8u;
                fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, vw);
                if ((ew == 4u ? (bits & 0xFFFFFFFFULL) : bits) == 0u) {
                    if (vw == 64u)      fprintf(out, "\tvpxord %s, %s, %s\n", x0, x0, x0);
                    else if (vw == 32u) fprintf(out, "\tvxorps %s, %s, %s\n", x0, x0, x0);
                    else if (use_vex)   fprintf(out, "\tvxorps %s, %s, %s\n", x0, x0, x0);
                    else                fprintf(out, "\txorps %s, %s\n", x0, x0);
                    return;
                }
                uint32_t idx = intern_fp_const(ctx, bits, vw, ew);
                if (vw == 64u) {
                    fprintf(out, "\tvmovdqu32 %s, zmmword ptr [rip + %sFP%u_%u]\n", x0, lp, mf->fn_index, idx);
                } else if (vw == 32u) {
                    const char *m32 = x64_is_hi_xmm(ins->ops[0].u.preg) ? "vmovdqu32" : "vmovdqu";
                    fprintf(out, "\t%s %s, ymmword ptr [rip + %sFP%u_%u]\n", m32, x0, lp, mf->fn_index, idx);
                } else {
                    fprintf(out, "\t%s %s, xmmword ptr [rip + %sFP%u_%u]\n",
                            use_vex ? "vmovups" : "movups", x0, lp, mf->fn_index, idx);
                }
                return;
            }
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            uint8_t fw = (ins->width <= 4u) ? 4u : 8u;
            if ((fw == 4u ? (bits & 0xFFFFFFFFULL) : bits) == 0u) {
                if (use_vex) fprintf(out, "\tvxorps %s, %s, %s\n", x0, x0, x0);
                else         fprintf(out, "\txorps %s, %s\n", x0, x0);
                return;
            }
            uint32_t idx = intern_fp_const(ctx, bits, fw, fw);
            fprintf(out, "\t%s %s, %s [rip + %sFP%u_%u]\n",
                    (fw == 4u) ? (use_vex ? "vmovss" : "movss")
                               : (use_vex ? "vmovsd" : "movsd"),
                    x0, (fw == 4u) ? "dword ptr" : "qword ptr",
                    lp, mf->fn_index, idx);
            return;
        }

        case MI_X64_FP_RM:
        case MI_X64_FP_RM_IDX: {
            bool is_ucomi = (ins->aux_id == (uint32_t)MI_X64_UCOMISS ||
                             ins->aux_id == (uint32_t)MI_X64_UCOMISD);
            bool is_3op   = (ins->op == MI_X64_FP_RM) ? (ins->op_count == 4u)
                                                      : (ins->op_count == 5u);
            bool is_bcast = (ins->aux_lane2 == 1u);
            bool hi_reg   = x64_is_hi_xmm(ins->ops[0].u.preg) ||
                            (is_3op && x64_is_hi_xmm(ins->ops[1].u.preg));
            bool evex_int = (ins->width == 64u || hi_reg || is_bcast);
            uint32_t mbase = is_3op ? 2u : 1u;
            const char *m = (ins->aux_id == (uint32_t)MI_X64_ADDSS)   ? "addss"
                          : (ins->aux_id == (uint32_t)MI_X64_ADDSD)   ? "addsd"
                          : (ins->aux_id == (uint32_t)MI_X64_SUBSS)   ? "subss"
                          : (ins->aux_id == (uint32_t)MI_X64_SUBSD)   ? "subsd"
                          : (ins->aux_id == (uint32_t)MI_X64_MULSS)   ? "mulss"
                          : (ins->aux_id == (uint32_t)MI_X64_MULSD)   ? "mulsd"
                          : (ins->aux_id == (uint32_t)MI_X64_DIVSS)   ? "divss"
                          : (ins->aux_id == (uint32_t)MI_X64_DIVSD)   ? "divsd"
                          : (ins->aux_id == (uint32_t)MI_X64_ADDPS)   ? "addps"
                          : (ins->aux_id == (uint32_t)MI_X64_ADDPD)   ? "addpd"
                          : (ins->aux_id == (uint32_t)MI_X64_SUBPS)   ? "subps"
                          : (ins->aux_id == (uint32_t)MI_X64_SUBPD)   ? "subpd"
                          : (ins->aux_id == (uint32_t)MI_X64_MULPS)   ? "mulps"
                          : (ins->aux_id == (uint32_t)MI_X64_MULPD)   ? "mulpd"
                          : (ins->aux_id == (uint32_t)MI_X64_DIVPS)   ? "divps"
                          : (ins->aux_id == (uint32_t)MI_X64_DIVPD)   ? "divpd"
                          : (ins->aux_id == (uint32_t)MI_X64_PADDB)   ? "paddb"
                          : (ins->aux_id == (uint32_t)MI_X64_PADDW)   ? "paddw"
                          : (ins->aux_id == (uint32_t)MI_X64_PADDD)   ? "paddd"
                          : (ins->aux_id == (uint32_t)MI_X64_PADDQ)   ? "paddq"
                          : (ins->aux_id == (uint32_t)MI_X64_PSUBB)   ? "psubb"
                          : (ins->aux_id == (uint32_t)MI_X64_PSUBW)   ? "psubw"
                          : (ins->aux_id == (uint32_t)MI_X64_PSUBD)   ? "psubd"
                          : (ins->aux_id == (uint32_t)MI_X64_PSUBQ)   ? "psubq"
                          : (ins->aux_id == (uint32_t)MI_X64_PAND)    ? (evex_int ? "pandd" : "pand")
                          : (ins->aux_id == (uint32_t)MI_X64_POR)     ? (evex_int ? "pord" : "por")
                          : (ins->aux_id == (uint32_t)MI_X64_PXOR)    ? (evex_int ? "pxord" : "pxor")
                          : (ins->aux_id == (uint32_t)MI_X64_UCOMISS) ? "ucomiss" : "ucomisd";
            bool bcast_q = (ins->aux_id == (uint32_t)MI_X64_ADDPD ||
                            ins->aux_id == (uint32_t)MI_X64_SUBPD ||
                            ins->aux_id == (uint32_t)MI_X64_MULPD ||
                            ins->aux_id == (uint32_t)MI_X64_DIVPD ||
                            ins->aux_id == (uint32_t)MI_X64_PADDQ ||
                            ins->aux_id == (uint32_t)MI_X64_PSUBQ);
            const char *qual = is_bcast ? (bcast_q ? "qword ptr" : "dword ptr")
                             : (ins->width == 64u) ? "zmmword ptr"
                             : (ins->width == 32u) ? "ymmword ptr"
                             : (ins->width == 16u) ? "xmmword ptr"
                             : pir_asm_x86_ptr_qual(ins->width);
            const char *imem = NULL;
            if (ins->op == MI_X64_FP_RM_IDX) {
                fmt_mem_idx(mem, sizeof(mem), ins->ops[mbase].u.preg, ins->ops[mbase + 1u].u.preg,
                            ins->aux_width, ins->ops[mbase + 2u].u.imm);
                imem = mem;
            }
            bool vex = (ins->width == 64u || ins->width == 32u || use_vex || is_3op || hi_reg || is_bcast);
            fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, ins->width >= 16u ? ins->width : 16u);
            if (vex && !is_ucomi) {
                MPReg r1 = is_3op ? ins->ops[1].u.preg : ins->ops[0].u.preg;
                fmt_vec_reg(x1, sizeof(x1), r1, ins->width >= 16u ? ins->width : 16u);
                fprintf(out, "\tv%s %s, %s, %s ", m, x0, x1, qual);
            } else {
                fprintf(out, "\t%s%s %s, %s ", vex ? "v" : "", m, x0, qual);
            }
            emit_mem_op(out, target, &ins->ops[mbase], ins->ops[mbase + 1u].u.imm, imem);
            if (is_bcast) {
                fprintf(out, "{1to%u}", (unsigned)(ins->width / (bcast_q ? 8u : 4u)));
            }
            fputc('\n', out);
            return;
        }

        case MI_X64_ANDPS:
        case MI_X64_XORPS: {
            const char *m = (ins->op == MI_X64_ANDPS) ? "andps" : "xorps";
            bool is_imm2 = (ins->op_count == 2u && ins->ops[1].kind == MOP_IMM);
            bool is_imm3 = (ins->op_count == 3u && ins->ops[2].kind == MOP_IMM);
            if (is_imm2 || is_imm3) {
                uint8_t pool_w = (ins->width == 64u) ? 64u : (ins->width == 32u) ? 32u : 16u;
                uint8_t ew = (ins->aux_width == 4u) ? 4u : 8u;
                uint64_t imm_v = (uint64_t)ins->ops[is_imm3 ? 2u : 1u].u.imm;
                uint32_t idx = intern_fp_const(ctx, imm_v, pool_w, ew);
                MPReg r1 = is_imm3 ? ins->ops[1].u.preg : ins->ops[0].u.preg;
                if (pool_w == 64u) {
                    const char *zm = (ins->op == MI_X64_ANDPS) ? "vpandd" : "vpxord";
                    fmt_zmm(x0, sizeof(x0), ins->ops[0].u.preg);
                    fmt_zmm(x1, sizeof(x1), r1);
                    fprintf(out, "\t%s %s, %s, zmmword ptr [rip + %sFP%u_%u]\n",
                            zm, x0, x1, lp, mf->fn_index, idx);
                    return;
                }
                if (pool_w == 32u) {
                    fmt_ymm(x0, sizeof(x0), ins->ops[0].u.preg);
                    fmt_ymm(x1, sizeof(x1), r1);
                    fprintf(out, "\tv%s %s, %s, ymmword ptr [rip + %sFP%u_%u]\n",
                            m, x0, x1, lp, mf->fn_index, idx);
                    return;
                }
                fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
                fmt_xmm(x1, sizeof(x1), r1);
                if (use_vex || is_imm3) {
                    fprintf(out, "\tv%s %s, %s, xmmword ptr [rip + %sFP%u_%u]\n",
                            m, x0, x1, lp, mf->fn_index, idx);
                } else {
                    fprintf(out, "\t%s %s, xmmword ptr [rip + %sFP%u_%u]\n",
                            m, x0, lp, mf->fn_index, idx);
                }
                return;
            }
            bool is_3r = (ins->op_count == 3u);
            MPReg r0 = ins->ops[0].u.preg;
            MPReg r1 = is_3r ? ins->ops[1].u.preg : r0;
            MPReg r2 = is_3r ? ins->ops[2].u.preg : (ins->op_count >= 2u ? ins->ops[1].u.preg : r0);
            if (ins->width == 64u) {
                const char *zm = (ins->op == MI_X64_ANDPS) ? "vpandd" : "vpxord";
                char x2[16];
                fmt_zmm(x0, sizeof(x0), r0);
                fmt_zmm(x1, sizeof(x1), r1);
                fmt_zmm(x2, sizeof(x2), r2);
                fprintf(out, "\t%s %s, %s, %s\n", zm, x0, x1, x2);
                return;
            }
            if (ins->width == 32u) {
                char x2[16];
                fmt_ymm(x0, sizeof(x0), r0);
                fmt_ymm(x1, sizeof(x1), r1);
                fmt_ymm(x2, sizeof(x2), r2);
                fprintf(out, "\tv%s %s, %s, %s\n", m, x0, x1, x2);
                return;
            }
            fmt_xmm(x0, sizeof(x0), r0);
            fmt_xmm(x1, sizeof(x1), r1);
            if (use_vex || is_3r) {
                char x2[16];
                fmt_xmm(x2, sizeof(x2), r2);
                fprintf(out, "\tv%s %s, %s, %s\n", m, x0, x1, x2);
            } else {
                char x2[16];
                fmt_xmm(x2, sizeof(x2), r2);
                fprintf(out, "\t%s %s, %s\n", m, x0, x2);
            }
            return;
        }

        case MI_X64_MOV_G2X:
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fprintf(out, "\t%s%s %s, %s\n",
                    use_vex ? "v" : "", ins->width <= 4u ? "movd" : "movq", x0,
                    gp_name(ins->ops[1].u.preg, ins->width <= 4u ? 4u : 8u));
            return;

        case MI_X64_MOV_X2G:
            fmt_xmm(x1, sizeof(x1), ins->ops[1].u.preg);
            fprintf(out, "\t%s%s %s, %s\n",
                    use_vex ? "v" : "", ins->width <= 4u ? "movd" : "movq",
                    gp_name(ins->ops[0].u.preg, ins->width <= 4u ? 4u : 8u), x1);
            return;

        case MI_X64_VPBROADCAST: {
            const char *bm = (ins->aux_width == 1u) ? "vpbroadcastb"
                           : (ins->aux_width == 2u) ? "vpbroadcastw"
                           : (ins->aux_width == 4u) ? "vpbroadcastd" : "vpbroadcastq";
            fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, ins->width);
            fmt_xmm(x1, sizeof(x1), ins->ops[1].u.preg);
            fprintf(out, "\t%s %s, %s\n", bm, x0, x1);
            return;
        }

        case MI_X64_VPOPCNT: {
            fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, ins->width);
            fmt_vec_reg(x1, sizeof(x1), ins->ops[1].u.preg, ins->width);
            fprintf(out, "\t%s %s, %s\n",
                    (ins->aux_width == 8u) ? "vpopcntq" : "vpopcntd", x0, x1);
            return;
        }

        case MI_X64_ROUNDSS:
        case MI_X64_ROUNDSD: {
            bool is_sd = (ins->op == MI_X64_ROUNDSD);
            bool hi = x64_is_hi_xmm(ins->ops[0].u.preg) || x64_is_hi_xmm(ins->ops[1].u.preg);
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fmt_xmm(x1, sizeof(x1), ins->ops[1].u.preg);
            if (hi) {
                fprintf(out, "\t%s %s, %s, %s, %u\n",
                        is_sd ? "vrndscalesd" : "vrndscaless", x0, x1, x1, (unsigned)ins->aux_width);
            } else if (use_vex) {
                fprintf(out, "\tv%s %s, %s, %s, %u\n",
                        is_sd ? "roundsd" : "roundss", x0, x1, x1, (unsigned)ins->aux_width);
            } else {
                if (ins->ops[0].u.preg != ins->ops[1].u.preg) {
                    fprintf(out, "\txorps %s, %s\n", x0, x0);
                }
                fprintf(out, "\t%s %s, %s, %u\n",
                        is_sd ? "roundsd" : "roundss", x0, x1, (unsigned)ins->aux_width);
            }
            return;
        }

        case MI_X64_VFMADD213:
        case MI_X64_VFMADD213_RM:
        case MI_X64_VFMADD213_RM_IDX: {
            static const char *FMA_SIGN[4] = { "vfmadd", "vfmsub", "vfnmadd", "vfnmsub" };
            static const char *FMA_FORM[3] = { "213", "231", "132" };
            bool is_scalar = (ins->width == 4u || (ins->width == 8u && ins->aux_width == 8u));
            bool is_f64    = (ins->aux_width == 8u);
            bool is_bcast  = (ins->op != MI_X64_VFMADD213 && (ins->aux_lane2 & 0x80u) != 0u);
            uint32_t sign  = ins->aux_id & 3u;
            uint32_t form  = (ins->aux_id >> 2u) & 3u;
            if (form >= 3u) form = 0u;
            const char *sfx = is_scalar ? (is_f64 ? "sd" : "ss") : (is_f64 ? "pd" : "ps");
            fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, ins->width);
            fmt_vec_reg(x1, sizeof(x1), ins->ops[1].u.preg, ins->width);
            if (ins->op == MI_X64_VFMADD213) {
                char x2[16];
                fmt_vec_reg(x2, sizeof(x2), ins->ops[2].u.preg, ins->width);
                fprintf(out, "\t%s%s%s %s, %s, %s\n", FMA_SIGN[sign], FMA_FORM[form], sfx, x0, x1, x2);
            } else {
                const char *qual = is_bcast ? (is_f64 ? "qword ptr" : "dword ptr")
                                 : (ins->width == 64u) ? "zmmword ptr"
                                 : (ins->width == 32u) ? "ymmword ptr"
                                 : (ins->width == 16u) ? "xmmword ptr"
                                 : pir_asm_x86_ptr_qual(ins->width);
                const char *imem = NULL;
                if (ins->op == MI_X64_VFMADD213_RM_IDX) {
                    fmt_mem_idx(mem, sizeof(mem), ins->ops[2].u.preg, ins->ops[3].u.preg,
                                (uint8_t)(ins->aux_lane2 & 3u), ins->ops[4].u.imm);
                    imem = mem;
                }
                fprintf(out, "\t%s%s%s %s, %s, %s ", FMA_SIGN[sign], FMA_FORM[form], sfx, x0, x1, qual);
                emit_mem_op(out, target, &ins->ops[2], ins->ops[3].u.imm, imem);
                if (is_bcast) {
                    fprintf(out, "{1to%u}", (unsigned)(ins->width / (is_f64 ? 8u : 4u)));
                }
                fputc('\n', out);
            }
            return;
        }

        case MI_X64_VPSLLV:
        case MI_X64_VPSRLV:
        case MI_X64_VPSRAV: {
            bool is_q = (ins->aux_width == 8u);
            const char *sm = (ins->op == MI_X64_VPSLLV) ? (is_q ? "vpsllvq" : "vpsllvd")
                           : (ins->op == MI_X64_VPSRLV) ? (is_q ? "vpsrlvq" : "vpsrlvd")
                                                        : (is_q ? "vpsravq" : "vpsravd");
            char x2[16];
            fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, ins->width);
            fmt_vec_reg(x1, sizeof(x1), ins->ops[1].u.preg, ins->width);
            fmt_vec_reg(x2, sizeof(x2), ins->ops[2].u.preg, ins->width);
            fprintf(out, "\t%s %s, %s, %s\n", sm, x0, x1, x2);
            return;
        }

        case MI_X64_ADDSS: case MI_X64_ADDSD:
        case MI_X64_SUBSS: case MI_X64_SUBSD:
        case MI_X64_MULSS: case MI_X64_MULSD:
        case MI_X64_DIVSS: case MI_X64_DIVSD:
        case MI_X64_SQRTSS: case MI_X64_SQRTSD:
        case MI_X64_UCOMISS: case MI_X64_UCOMISD:
        case MI_X64_CVTSS2SD: case MI_X64_CVTSD2SS:
        case MI_X64_PADDB: case MI_X64_PADDW: case MI_X64_PADDD: case MI_X64_PADDQ:
        case MI_X64_PSUBB: case MI_X64_PSUBW: case MI_X64_PSUBD: case MI_X64_PSUBQ:
        case MI_X64_PSUBUSB: case MI_X64_PSUBUSW:
        case MI_X64_PMULLW: case MI_X64_PMULHW: case MI_X64_PMULHUW: case MI_X64_PMADDWD:
        case MI_X64_VPMULLD: case MI_X64_VPMULLQ:
        case MI_X64_PAND: case MI_X64_POR: case MI_X64_PXOR: case MI_X64_PANDN:
        case MI_X64_ADDPS: case MI_X64_ADDPD: case MI_X64_SUBPS: case MI_X64_SUBPD:
        case MI_X64_MULPS: case MI_X64_MULPD: case MI_X64_DIVPS: case MI_X64_DIVPD:
        case MI_X64_PCMPEQB: case MI_X64_PCMPEQW: case MI_X64_PCMPEQD: case MI_X64_PCMPEQQ:
        case MI_X64_PCMPGTB: case MI_X64_PCMPGTW: case MI_X64_PCMPGTD: case MI_X64_PCMPGTQ:
        case MI_X64_PUNPCKLBW: case MI_X64_PUNPCKLWD: case MI_X64_PUNPCKHWD: case MI_X64_PUNPCKLDQ:
        case MI_X64_PUNPCKLQDQ: case MI_X64_PUNPCKHQDQ:
        case MI_X64_UNPCKLPS: case MI_X64_UNPCKHPS:
        case MI_X64_PACKSSWB: case MI_X64_PACKSSDW:
        case MI_X64_PMAXUB: case MI_X64_PMINUB:
        case MI_X64_PMAXUW: case MI_X64_PMINUW:
        case MI_X64_PMAXUD: case MI_X64_PMINUD:
        case MI_X64_PMINSB: case MI_X64_PMAXSB:
        case MI_X64_PMINSW: case MI_X64_PMAXSW:
        case MI_X64_PMINSD: case MI_X64_PMAXSD:
        case MI_X64_MINPS:  case MI_X64_MAXPS:
        case MI_X64_MINPD:  case MI_X64_MAXPD:
        case MI_X64_CVTDQ2PS: case MI_X64_CVTTPS2DQ: {
            MPReg r0 = ins->ops[0].u.preg;
            MPReg r1 = (ins->op_count == 3u) ? ins->ops[1].u.preg : r0;
            MPReg r2 = (ins->op_count == 3u) ? ins->ops[2].u.preg
                                             : (ins->op_count >= 2u ? ins->ops[1].u.preg : r0);
            bool any_hi = x64_is_hi_xmm(r0) || x64_is_hi_xmm(r1) || x64_is_hi_xmm(r2);
            if (ins->op == MI_X64_PCMPEQD && ins->op_count == 1u &&
                (ins->width == 64u || x64_is_hi_xmm(r0))) {
                fmt_vec_reg(x0, sizeof(x0), r0, ins->width);
                fprintf(out, "\tvpternlogd %s, %s, %s, 255\n", x0, x0, x0);
                return;
            }
            if (any_hi &&
                (ins->op == MI_X64_PCMPEQB || ins->op == MI_X64_PCMPEQW ||
                 ins->op == MI_X64_PCMPEQD || ins->op == MI_X64_PCMPEQQ ||
                 ins->op == MI_X64_PCMPGTB || ins->op == MI_X64_PCMPGTW ||
                 ins->op == MI_X64_PCMPGTD || ins->op == MI_X64_PCMPGTQ)) {
                const char *cm = (ins->op == MI_X64_PCMPEQB) ? "vpcmpeqb"
                               : (ins->op == MI_X64_PCMPEQW) ? "vpcmpeqw"
                               : (ins->op == MI_X64_PCMPEQD) ? "vpcmpeqd"
                               : (ins->op == MI_X64_PCMPEQQ) ? "vpcmpeqq"
                               : (ins->op == MI_X64_PCMPGTB) ? "vpcmpgtb"
                               : (ins->op == MI_X64_PCMPGTW) ? "vpcmpgtw"
                               : (ins->op == MI_X64_PCMPGTD) ? "vpcmpgtd" : "vpcmpgtq";
                const char *mm = (ins->op == MI_X64_PCMPEQB || ins->op == MI_X64_PCMPGTB) ? "vpmovm2b"
                               : (ins->op == MI_X64_PCMPEQW || ins->op == MI_X64_PCMPGTW) ? "vpmovm2w"
                               : (ins->op == MI_X64_PCMPEQD || ins->op == MI_X64_PCMPGTD) ? "vpmovm2d"
                                                                                          : "vpmovm2q";
                char x2[16];
                uint8_t vw = (ins->width == 64u) ? 64u : (ins->width == 32u) ? 32u : 16u;
                fmt_vec_reg(x0, sizeof(x0), r0, vw);
                fmt_vec_reg(x1, sizeof(x1), r1, vw);
                fmt_vec_reg(x2, sizeof(x2), r2, vw);
                fprintf(out, "\t%s k1, %s, %s\n", cm, x1, x2);
                fprintf(out, "\t%s %s, k1\n", mm, x0);
                return;
            }
            bool evex_int = (ins->width == 64u || any_hi);
            const char *m = (ins->op == MI_X64_ADDSS)     ? "addss"
                          : (ins->op == MI_X64_ADDSD)     ? "addsd"
                          : (ins->op == MI_X64_SUBSS)     ? "subss"
                          : (ins->op == MI_X64_SUBSD)     ? "subsd"
                          : (ins->op == MI_X64_MULSS)     ? "mulss"
                          : (ins->op == MI_X64_MULSD)     ? "mulsd"
                          : (ins->op == MI_X64_DIVSS)     ? "divss"
                          : (ins->op == MI_X64_DIVSD)     ? "divsd"
                          : (ins->op == MI_X64_SQRTSS)    ? "sqrtss"
                          : (ins->op == MI_X64_SQRTSD)    ? "sqrtsd"
                          : (ins->op == MI_X64_UCOMISS)   ? "ucomiss"
                          : (ins->op == MI_X64_UCOMISD)   ? "ucomisd"
                          : (ins->op == MI_X64_CVTSS2SD)  ? "cvtss2sd"
                          : (ins->op == MI_X64_CVTSD2SS)  ? "cvtsd2ss"
                          : (ins->op == MI_X64_PADDB)     ? "paddb"
                          : (ins->op == MI_X64_PADDW)     ? "paddw"
                          : (ins->op == MI_X64_PADDD)     ? "paddd"
                          : (ins->op == MI_X64_PADDQ)     ? "paddq"
                          : (ins->op == MI_X64_PSUBB)     ? "psubb"
                          : (ins->op == MI_X64_PSUBW)     ? "psubw"
                          : (ins->op == MI_X64_PSUBD)     ? "psubd"
                          : (ins->op == MI_X64_PSUBQ)     ? "psubq"
                          : (ins->op == MI_X64_PSUBUSB)   ? "psubusb"
                          : (ins->op == MI_X64_PSUBUSW)   ? "psubusw"
                          : (ins->op == MI_X64_PMULLW)    ? "pmullw"
                          : (ins->op == MI_X64_PMULHW)    ? "pmulhw"
                          : (ins->op == MI_X64_PMULHUW)   ? "pmulhuw"
                          : (ins->op == MI_X64_PMADDWD)   ? "pmaddwd"
                          : (ins->op == MI_X64_VPMULLD)   ? "pmulld"
                          : (ins->op == MI_X64_VPMULLQ)   ? "pmullq"
                          : (ins->op == MI_X64_PAND)      ? (evex_int ? "pandd" : "pand")
                          : (ins->op == MI_X64_POR)       ? (evex_int ? "pord" : "por")
                          : (ins->op == MI_X64_PXOR)      ? (evex_int ? "pxord" : "pxor")
                          : (ins->op == MI_X64_PANDN)     ? (evex_int ? "pandnd" : "pandn")
                          : (ins->op == MI_X64_ADDPS)     ? "addps"
                          : (ins->op == MI_X64_ADDPD)     ? "addpd"
                          : (ins->op == MI_X64_SUBPS)     ? "subps"
                          : (ins->op == MI_X64_SUBPD)     ? "subpd"
                          : (ins->op == MI_X64_MULPS)     ? "mulps"
                          : (ins->op == MI_X64_MULPD)     ? "mulpd"
                          : (ins->op == MI_X64_DIVPS)     ? "divps"
                          : (ins->op == MI_X64_DIVPD)     ? "divpd"
                          : (ins->op == MI_X64_PCMPEQB)   ? "pcmpeqb"
                          : (ins->op == MI_X64_PCMPEQW)   ? "pcmpeqw"
                          : (ins->op == MI_X64_PCMPEQD)   ? "pcmpeqd"
                          : (ins->op == MI_X64_PCMPEQQ)   ? "pcmpeqq"
                          : (ins->op == MI_X64_PCMPGTB)   ? "pcmpgtb"
                          : (ins->op == MI_X64_PCMPGTW)   ? "pcmpgtw"
                          : (ins->op == MI_X64_PCMPGTD)   ? "pcmpgtd"
                          : (ins->op == MI_X64_PCMPGTQ)   ? "pcmpgtq"
                          : (ins->op == MI_X64_PUNPCKLBW) ? "punpcklbw"
                          : (ins->op == MI_X64_PUNPCKLWD) ? "punpcklwd"
                          : (ins->op == MI_X64_PUNPCKHWD) ? "punpckhwd"
                          : (ins->op == MI_X64_PUNPCKLDQ) ? "punpckldq"
                          : (ins->op == MI_X64_PUNPCKLQDQ)? "punpcklqdq"
                          : (ins->op == MI_X64_PUNPCKHQDQ)? "punpckhqdq"
                          : (ins->op == MI_X64_UNPCKLPS)  ? "unpcklps"
                          : (ins->op == MI_X64_UNPCKHPS)  ? "unpckhps"
                          : (ins->op == MI_X64_PACKSSWB)  ? "packsswb"
                          : (ins->op == MI_X64_PACKSSDW)  ? "packssdw"
                          : (ins->op == MI_X64_PMAXUB)    ? "pmaxub"
                          : (ins->op == MI_X64_PMINUB)    ? "pminub"
                          : (ins->op == MI_X64_PMAXUW)    ? "pmaxuw"
                          : (ins->op == MI_X64_PMINUW)    ? "pminuw"
                          : (ins->op == MI_X64_PMAXUD)    ? "pmaxud"
                          : (ins->op == MI_X64_PMINUD)    ? "pminud"
                          : (ins->op == MI_X64_PMINSB)    ? "pminsb"
                          : (ins->op == MI_X64_PMAXSB)    ? "pmaxsb"
                          : (ins->op == MI_X64_PMINSW)    ? "pminsw"
                          : (ins->op == MI_X64_PMAXSW)    ? "pmaxsw"
                          : (ins->op == MI_X64_PMINSD)    ? "pminsd"
                          : (ins->op == MI_X64_PMAXSD)    ? "pmaxsd"
                          : (ins->op == MI_X64_MINPS)     ? "minps"
                          : (ins->op == MI_X64_MAXPS)     ? "maxps"
                          : (ins->op == MI_X64_MINPD)     ? "minpd"
                          : (ins->op == MI_X64_MAXPD)     ? "maxpd"
                          : (ins->op == MI_X64_CVTDQ2PS)  ? "cvtdq2ps" : "cvttps2dq";
            if (ins->width == 32u || ins->width == 64u) {
                fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, ins->width);
                if (ins->op == MI_X64_CVTDQ2PS || ins->op == MI_X64_CVTTPS2DQ) {
                    fmt_vec_reg(x1, sizeof(x1), ins->op_count >= 2u ? ins->ops[1].u.preg : ins->ops[0].u.preg, ins->width);
                    fprintf(out, "\tv%s %s, %s\n", m, x0, x1);
                } else if (ins->op_count == 3u) {
                    char x2[16];
                    fmt_vec_reg(x1, sizeof(x1), ins->ops[1].u.preg, ins->width);
                    fmt_vec_reg(x2, sizeof(x2), ins->ops[2].u.preg, ins->width);
                    fprintf(out, "\tv%s %s, %s, %s\n", m, x0, x1, x2);
                } else {
                    fmt_vec_reg(x1, sizeof(x1), ins->op_count >= 2u ? ins->ops[1].u.preg : ins->ops[0].u.preg, ins->width);
                    fprintf(out, "\tv%s %s, %s, %s\n", m, x0, x0, x1);
                }
                return;
            }
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            if (use_vex || ins->op_count == 3u || ins->op == MI_X64_VPMULLQ) {
                if (ins->op == MI_X64_UCOMISS || ins->op == MI_X64_UCOMISD ||
                    ins->op == MI_X64_CVTDQ2PS || ins->op == MI_X64_CVTTPS2DQ) {
                    fmt_xmm(x1, sizeof(x1), ins->op_count >= 2u ? ins->ops[1].u.preg : ins->ops[0].u.preg);
                    fprintf(out, "\tv%s %s, %s\n", m, x0, x1);
                } else if (ins->op == MI_X64_SQRTSS || ins->op == MI_X64_SQRTSD ||
                           ins->op == MI_X64_CVTSS2SD || ins->op == MI_X64_CVTSD2SS) {
                    fmt_xmm(x1, sizeof(x1), ins->op_count >= 2u ? ins->ops[1].u.preg : ins->ops[0].u.preg);
                    /* 3-op VEX scalar unary with vvvv = src breaks any false dep on old dst. */
                    fprintf(out, "\tv%s %s, %s, %s\n", m, x0, x1, x1);
                } else if (ins->op_count == 3u) {
                    char x2[16];
                    fmt_xmm(x1, sizeof(x1), ins->ops[1].u.preg);
                    fmt_xmm(x2, sizeof(x2), ins->ops[2].u.preg);
                    fprintf(out, "\tv%s %s, %s, %s\n", m, x0, x1, x2);
                } else {
                    fmt_xmm(x1, sizeof(x1), ins->op_count >= 2u ? ins->ops[1].u.preg : ins->ops[0].u.preg);
                    fprintf(out, "\tv%s %s, %s, %s\n", m, x0, x0, x1);
                }
                return;
            }
            fmt_xmm(x1, sizeof(x1), ins->op_count >= 2u ? ins->ops[1].u.preg : ins->ops[0].u.preg);
            if ((ins->op == MI_X64_SQRTSS || ins->op == MI_X64_SQRTSD ||
                 ins->op == MI_X64_CVTSS2SD || ins->op == MI_X64_CVTSD2SS) &&
                ins->op_count >= 2u && ins->ops[0].u.preg != ins->ops[1].u.preg) {
                /* Break partial-XMM false dependency on Intel/AMD OoO cores. */
                fprintf(out, "\txorps %s, %s\n", x0, x0);
            }
            fprintf(out, "\t%s %s, %s\n", m, x0, x1);
            return;
        }

        case MI_X64_PSLLW_I:
        case MI_X64_PSLLD_I:
        case MI_X64_PSLLQ_I:
        case MI_X64_PSRLW_I:
        case MI_X64_PSRLD_I:
        case MI_X64_PSRLQ_I:
        case MI_X64_PSRAW_I:
        case MI_X64_PSRAD_I: {
            const char *m = (ins->op == MI_X64_PSLLW_I) ? "psllw"
                          : (ins->op == MI_X64_PSLLD_I) ? "pslld"
                          : (ins->op == MI_X64_PSLLQ_I) ? "psllq"
                          : (ins->op == MI_X64_PSRLW_I) ? "psrlw"
                          : (ins->op == MI_X64_PSRLD_I) ? "psrld"
                          : (ins->op == MI_X64_PSRLQ_I) ? "psrlq"
                          : (ins->op == MI_X64_PSRAW_I) ? "psraw" : "psrad";
            fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, ins->width);
            if (ins->width == 64u || ins->width == 32u || use_vex || ins->op_count == 2u) {
                MPReg r1 = (ins->op_count >= 2u) ? ins->ops[1].u.preg : ins->ops[0].u.preg;
                fmt_vec_reg(x1, sizeof(x1), r1, ins->width);
                fprintf(out, "\tv%s %s, %s, %u\n", m, x0, x1, (unsigned)ins->aux_width);
            } else {
                fprintf(out, "\t%s %s, %u\n", m, x0, (unsigned)ins->aux_width);
            }
            return;
        }

        case MI_X64_CVTSI2SS:
        case MI_X64_CVTSI2SD:
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            if (use_vex) {
                fprintf(out, "\tvxorps %s, %s, %s\n", x0, x0, x0);
                fprintf(out, "\t%s %s, %s, %s\n",
                        ins->op == MI_X64_CVTSI2SS ? "vcvtsi2ss" : "vcvtsi2sd",
                        x0, x0, gp_name(ins->ops[1].u.preg, ins->aux_width <= 4u ? 4u : 8u));
            } else {
                fprintf(out, "\txorps %s, %s\n", x0, x0);
                fprintf(out, "\t%s %s, %s\n",
                        ins->op == MI_X64_CVTSI2SS ? "cvtsi2ss" : "cvtsi2sd",
                        x0, gp_name(ins->ops[1].u.preg, ins->aux_width <= 4u ? 4u : 8u));
            }
            return;

        case MI_X64_CVTTSS2SI:
        case MI_X64_CVTTSD2SI:
            fmt_xmm(x1, sizeof(x1), ins->ops[1].u.preg);
            fprintf(out, "\t%s%s %s, %s\n",
                    use_vex ? "v" : "",
                    ins->op == MI_X64_CVTTSS2SI ? "cvttss2si" : "cvttsd2si",
                    gp_name(ins->ops[0].u.preg, ins->width <= 4u ? 4u : 8u), x1);
            return;

        case MI_X64_CMPPS:
        case MI_X64_CMPPD:
        case MI_X64_SHUFPS: {
            const char *m = (ins->op == MI_X64_CMPPS) ? "cmpps"
                          : (ins->op == MI_X64_CMPPD) ? "cmppd" : "shufps";
            bool is_3op = (ins->op_count == 3u);
            MPReg r0 = ins->ops[0].u.preg;
            MPReg r1 = is_3op ? ins->ops[1].u.preg : r0;
            MPReg r2 = is_3op ? ins->ops[2].u.preg : ins->ops[1].u.preg;
            if ((ins->op == MI_X64_CMPPS || ins->op == MI_X64_CMPPD) &&
                (x64_is_hi_xmm(r0) || x64_is_hi_xmm(r1) || x64_is_hi_xmm(r2))) {
                char x2[16];
                uint8_t vw = (ins->width == 64u) ? 64u : (ins->width == 32u) ? 32u : 16u;
                fmt_vec_reg(x0, sizeof(x0), r0, vw);
                fmt_vec_reg(x1, sizeof(x1), r1, vw);
                fmt_vec_reg(x2, sizeof(x2), r2, vw);
                fprintf(out, "\tv%s k1, %s, %s, %u\n", m, x1, x2, (unsigned)ins->aux_width);
                fprintf(out, "\t%s %s, k1\n",
                        ins->op == MI_X64_CMPPD ? "vpmovm2q" : "vpmovm2d", x0);
                return;
            }
            if (ins->width == 32u || use_vex || is_3op) {
                char x2[16];
                fmt_vec_reg(x0, sizeof(x0), r0, ins->width);
                fmt_vec_reg(x1, sizeof(x1), r1, ins->width);
                fmt_vec_reg(x2, sizeof(x2), r2, ins->width);
                fprintf(out, "\tv%s %s, %s, %s, %u\n", m, x0, x1, x2, (unsigned)ins->aux_width);
                return;
            }
            fmt_xmm(x0, sizeof(x0), r0);
            fmt_xmm(x1, sizeof(x1), r2);
            fprintf(out, "\t%s %s, %s, %u\n", m, x0, x1, (unsigned)ins->aux_width);
            return;
        }

        case MI_X64_PBLENDVB: {
            MPReg rd = ins->ops[0].u.preg;
            MPReg rf = ins->ops[1].u.preg;
            MPReg rt = ins->ops[2].u.preg;
            MPReg rm = ins->ops[3].u.preg;
            char x2[16], x3[16];
            if (ins->aux_id == 1u) {
                uint8_t vw = (ins->width == 64u) ? 64u : (ins->width == 32u) ? 32u : 16u;
                fmt_vec_reg(x0, sizeof(x0), rd, vw);
                if (rd == rm) {
                    fmt_vec_reg(x1, sizeof(x1), rt, vw);
                    fmt_vec_reg(x2, sizeof(x2), rf, vw);
                    fprintf(out, "\tvpternlogd %s, %s, %s, 202\n", x0, x1, x2); /* 0xCA */
                } else if (rd == rt) {
                    fmt_vec_reg(x1, sizeof(x1), rm, vw);
                    fmt_vec_reg(x2, sizeof(x2), rf, vw);
                    fprintf(out, "\tvpternlogd %s, %s, %s, 226\n", x0, x1, x2); /* 0xE2 */
                } else {
                    if (rd != rf) {
                        fmt_vec_reg(x1, sizeof(x1), rf, vw);
                        fprintf(out, "\t%s %s, %s\n", (vw == 16u) ? "vmovaps" : "vmovdqu32", x0, x1);
                    }
                    fmt_vec_reg(x1, sizeof(x1), rm, vw);
                    fmt_vec_reg(x2, sizeof(x2), rt, vw);
                    fprintf(out, "\tvpternlogd %s, %s, %s, 184\n", x0, x1, x2); /* 0xB8 */
                }
                return;
            }
            fmt_vec_reg(x0, sizeof(x0), rd, ins->width);
            fmt_vec_reg(x1, sizeof(x1), rf, ins->width);
            fmt_vec_reg(x2, sizeof(x2), rt, ins->width);
            fmt_vec_reg(x3, sizeof(x3), rm, ins->width);
            fprintf(out, "\tvpblendvb %s, %s, %s, %s\n", x0, x1, x2, x3);
            return;
        }

        case MI_X64_VPCMP_MASK: {
            /* aux_id: 0=i8, 1=i16, 2=i32, 3=i64, 4=u8, 5=u16, 6=u32, 7=u64, 8=f32, 9=f64
             * aux_lane2: 0=cmp+vpmovm2*, 1=cmp-to-k1 only, 2=masked merge vmov*{k1} only,
             *            3=kmovw k1, r32, 4=zero-masked scalar vmov{ss,sd} dst{k1}{z}, tv, tv
             * width 4/8: scalar FP vcmpss/vcmpsd/kmovw k1 + vmovss/vmovsd {k1}[{z}] */
            if (ins->width == 4u || ins->width == 8u) {
                if (ins->aux_lane2 == 3u) {
                    fprintf(out, "\tkmovw k1, %s\n", gp_name(ins->ops[0].u.preg, 4u));
                    return;
                }
                bool is_f64 = (ins->width == 8u);
                fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
                fmt_xmm(x1, sizeof(x1), ins->ops[1].u.preg);
                if (ins->aux_lane2 == 1u) {
                    fprintf(out, "\t%s k1, %s, %s, %u\n",
                            is_f64 ? "vcmpsd" : "vcmpss", x0, x1, (unsigned)ins->aux_width);
                    return;
                }
                if (ins->aux_lane2 == 2u) {
                    fprintf(out, "\t%s %s{k1}, %s, %s\n",
                            is_f64 ? "vmovsd" : "vmovss", x0, x0, x1);
                    return;
                }
                if (ins->aux_lane2 == 4u) {
                    fprintf(out, "\t%s %s{k1}{z}, %s, %s\n",
                            is_f64 ? "vmovsd" : "vmovss", x0, x1, x1);
                    return;
                }
            }
            static const char *CMP_M[10] = {
                "vpcmpb", "vpcmpw", "vpcmpd", "vpcmpq",
                "vpcmpub", "vpcmpuw", "vpcmpud", "vpcmpuq",
                "vcmpps", "vcmppd"
            };
            static const char *MOV_M[10] = {
                "vpmovm2b", "vpmovm2w", "vpmovm2d", "vpmovm2q",
                "vpmovm2b", "vpmovm2w", "vpmovm2d", "vpmovm2q",
                "vpmovm2d", "vpmovm2q"
            };
            static const char *MRG_M[10] = {
                "vmovdqu8", "vmovdqu16", "vmovdqa32", "vmovdqa64",
                "vmovdqu8", "vmovdqu16", "vmovdqa32", "vmovdqa64",
                "vmovaps",  "vmovapd"
            };
            uint32_t kind = (ins->aux_id < 10u) ? ins->aux_id : 2u;
            uint8_t vw = (ins->width == 64u) ? 64u : (ins->width == 32u) ? 32u : 16u;
            if (ins->aux_lane2 == 1u) {
                fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, vw);
                fmt_vec_reg(x1, sizeof(x1), ins->ops[1].u.preg, vw);
                fprintf(out, "\t%s k1, %s, %s, %u\n", CMP_M[kind], x0, x1, (unsigned)ins->aux_width);
                return;
            }
            if (ins->aux_lane2 == 2u) {
                fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, vw);
                fmt_vec_reg(x1, sizeof(x1), ins->ops[1].u.preg, vw);
                fprintf(out, "\t%s %s{k1}, %s\n", MRG_M[kind], x0, x1);
                return;
            }
            bool is_3op = (ins->op_count == 3u);
            char x2[16];
            fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, vw);
            fmt_vec_reg(x1, sizeof(x1), is_3op ? ins->ops[1].u.preg : ins->ops[0].u.preg, vw);
            fmt_vec_reg(x2, sizeof(x2), is_3op ? ins->ops[2].u.preg : ins->ops[1].u.preg, vw);
            fprintf(out, "\t%s k1, %s, %s, %u\n", CMP_M[kind], x1, x2, (unsigned)ins->aux_width);
            fprintf(out, "\t%s %s, k1\n", MOV_M[kind], x0);
            return;
        }

        case MI_X64_PSHUFD:
        case MI_X64_VPSHUFLW:
        case MI_X64_VPSHUFHW: {
            const char *m = (ins->op == MI_X64_PSHUFD)   ? "pshufd"
                          : (ins->op == MI_X64_VPSHUFLW) ? "pshuflw" : "pshufhw";
            bool vex = (ins->width == 32u || ins->width == 64u || use_vex);
            fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, vex ? ins->width : 16u);
            fmt_vec_reg(x1, sizeof(x1), ins->ops[1].u.preg, vex ? ins->width : 16u);
            fprintf(out, "\t%s%s %s, %s, %u\n", vex ? "v" : "", m, x0, x1, (unsigned)ins->aux_width);
            return;
        }

        case MI_X64_VPMOVX: {
            static const char *PMOV_M[12] = {
                "vpmovzxbw", "vpmovsxbw", "vpmovzxwd", "vpmovsxwd",
                "vpmovzxdq", "vpmovsxdq", "vpmovzxbd", "vpmovsxbd",
                "vpmovzxwq", "vpmovsxwq", "vpmovzxbq", "vpmovsxbq"
            };
            uint32_t kind = (ins->aux_id < 12u) ? ins->aux_id : 0u;
            uint8_t src_w = (ins->width == 64u && kind <= 5u) ? 32u : 16u;
            fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, ins->width);
            fmt_vec_reg(x1, sizeof(x1), ins->ops[1].u.preg, src_w);
            fprintf(out, "\t%s %s, %s\n", PMOV_M[kind], x0, x1);
            return;
        }

        case MI_X64_VPMOV_TRUNC: {
            static const char *PMOVT_M[6] = {
                "vpmovwb", "vpmovdw", "vpmovqd", "vpmovdb", "vpmovqw", "vpmovqb"
            };
            uint32_t kind = (ins->aux_id < 6u) ? ins->aux_id : 0u;
            uint8_t dst_w = (kind <= 2u) ? 32u : 16u;
            fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, dst_w);
            fmt_zmm(x1, sizeof(x1), ins->ops[1].u.preg);
            fprintf(out, "\t%s %s, %s\n", PMOVT_M[kind], x0, x1);
            return;
        }

        case MI_X64_VEXTRACTI128: {
            MPReg rd = ins->ops[0].u.preg;
            MPReg rs = ins->ops[1].u.preg;
            bool hi = x64_is_hi_xmm(rd) || x64_is_hi_xmm(rs);
            fmt_xmm(x0, sizeof(x0), rd);
            fmt_ymm(x1, sizeof(x1), rs);
            fprintf(out, "\t%s %s, %s, %u\n",
                    hi ? "vextracti32x4" : "vextracti128", x0, x1,
                    (unsigned)(ins->aux_width & 1u));
            return;
        }

        case MI_X64_VINSERTI128: {
            MPReg rd  = ins->ops[0].u.preg;
            MPReg rs1 = ins->ops[1].u.preg;
            MPReg rs2 = ins->ops[2].u.preg;
            bool hi = x64_is_hi_xmm(rd) || x64_is_hi_xmm(rs1) || x64_is_hi_xmm(rs2);
            char x2[16];
            fmt_ymm(x0, sizeof(x0), rd);
            fmt_ymm(x1, sizeof(x1), rs1);
            fmt_xmm(x2, sizeof(x2), rs2);
            fprintf(out, "\t%s %s, %s, %s, %u\n",
                    hi ? "vinserti32x4" : "vinserti128", x0, x1, x2,
                    (unsigned)(ins->aux_width & 1u));
            return;
        }

        case MI_X64_VPINSR: {
            uint8_t eb = ins->aux_lane2;
            const char *m = (eb == 1u) ? "vpinsrb"
                          : (eb == 2u) ? "vpinsrw"
                          : (eb == 4u) ? "vpinsrd" : "vpinsrq";
            uint8_t gpw = (eb == 8u) ? 8u : 4u;
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fmt_xmm(x1, sizeof(x1), ins->ops[1].u.preg);
            fprintf(out, "\t%s %s, %s, %s, %u\n", m, x0, x1,
                    gp_name(ins->ops[2].u.preg, gpw), (unsigned)ins->aux_width);
            return;
        }

        case MI_X64_VPBLENDD: {
            MPReg rd  = ins->ops[0].u.preg;
            MPReg rs1 = ins->ops[1].u.preg;
            MPReg rs2 = ins->ops[2].u.preg;
            uint8_t vw = (ins->width == 64u) ? 64u : (ins->width == 32u) ? 32u : 16u;
            char x2[16];
            fmt_vec_reg(x0, sizeof(x0), rd, vw);
            fmt_vec_reg(x1, sizeof(x1), rs1, vw);
            fmt_vec_reg(x2, sizeof(x2), rs2, vw);
            if (vw == 64u || x64_is_hi_xmm(rd) || x64_is_hi_xmm(rs1) || x64_is_hi_xmm(rs2)) {
                fprintf(out, "\tmov r11d, %u\n", (unsigned)ins->aux_width);
                fputs("\tkmovw k1, r11d\n", out);
                fprintf(out, "\tvpblendmd %s{k1}, %s, %s\n", x0, x1, x2);
                return;
            }
            fprintf(out, "\tvpblendd %s, %s, %s, %u\n",
                    x0, x1, x2, (unsigned)ins->aux_width);
            return;
        }

        case MI_X64_VPERM2I128: {
            MPReg rd = ins->ops[0].u.preg;
            MPReg rs1 = ins->ops[1].u.preg;
            MPReg rs2 = ins->ops[2].u.preg;
            char x2[16];
            if (x64_is_hi_xmm(rd) || x64_is_hi_xmm(rs1) || x64_is_hi_xmm(rs2)) {
                uint8_t imm = ins->aux_width;
                uint8_t lo_sel = imm & 3u;
                uint8_t hi_sel = (imm >> 4u) & 3u;
                MPReg ra = (lo_sel >= 2u) ? rs2 : rs1;
                MPReg rb = (hi_sel >= 2u) ? rs2 : rs1;
                uint8_t simm = (uint8_t)((lo_sel & 1u) | ((hi_sel & 1u) << 1u));
                fmt_ymm(x0, sizeof(x0), rd);
                fmt_ymm(x1, sizeof(x1), ra);
                fmt_ymm(x2, sizeof(x2), rb);
                fprintf(out, "\tvshufi64x2 %s, %s, %s, %u\n", x0, x1, x2, (unsigned)simm);
                return;
            }
            fmt_ymm(x0, sizeof(x0), rd);
            fmt_ymm(x1, sizeof(x1), rs1);
            fmt_ymm(x2, sizeof(x2), rs2);
            fprintf(out, "\tvperm2i128 %s, %s, %s, %u\n", x0, x1, x2, (unsigned)ins->aux_width);
            return;
        }

        case MI_X64_VPERMQ:
            fmt_vec_reg(x0, sizeof(x0), ins->ops[0].u.preg, ins->width);
            fmt_vec_reg(x1, sizeof(x1), ins->ops[1].u.preg, ins->width);
            fprintf(out, "\tvpermq %s, %s, %u\n", x0, x1, (unsigned)ins->aux_width);
            return;

        case MI_X64_VSHUFI64X2: {
            char x2[16];
            fmt_zmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fmt_zmm(x1, sizeof(x1), ins->ops[1].u.preg);
            fmt_zmm(x2, sizeof(x2), ins->ops[2].u.preg);
            fprintf(out, "\tvshufi64x2 %s, %s, %s, %u\n", x0, x1, x2, (unsigned)ins->aux_width);
            return;
        }

        case MI_X64_VZEROUPPER:
            fputs("\tvzeroupper\n", out);
            return;

        case MI_VEC_MUL:
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fmt_xmm(x1, sizeof(x1), ins->ops[1].u.preg);
            if (use_vex) fprintf(out, "\tvpmuludq %s, %s, %s\n", x0, x0, x1);
            else         fprintf(out, "\tpmuludq %s, %s\n", x0, x1);
            return;

        case MI_VEC_CVT: {
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            fmt_xmm(x1, sizeof(x1), ins->ops[1].u.preg);
            switch ((PirVecCvtKind)ins->aux_id) {
                case PIR_VCVT_FPEXT_S2D:
                    fprintf(out, "\t%scvtps2pd %s, %s\n", use_vex ? "v" : "", x0, x1); return;
                case PIR_VCVT_FPTRUNC_D2S:
                    fprintf(out, "\t%scvtpd2ps %s, %s\n", use_vex ? "v" : "", x0, x1); return;
                case PIR_VCVT_TRUNC_W2H:
                    if (use_vex) fprintf(out, "\tvpackssdw %s, %s, %s\n", x0, x0, x1);
                    else         fprintf(out, "\tpackssdw %s, %s\n", x0, x1);
                    return;
                case PIR_VCVT_TRUNC_H2B:
                    if (use_vex) fprintf(out, "\tvpacksswb %s, %s, %s\n", x0, x0, x1);
                    else         fprintf(out, "\tpacksswb %s, %s\n", x0, x1);
                    return;
                case PIR_VCVT_NONE:
                case PIR_VCVT_SEXT_B2H: case PIR_VCVT_SEXT_H2W: case PIR_VCVT_SEXT_W2D:
                case PIR_VCVT_ZEXT_B2H: case PIR_VCVT_ZEXT_H2W: case PIR_VCVT_ZEXT_W2D:
                case PIR_VCVT_TRUNC_D2W:
                case PIR_VCVT_SITOFP_W2S: case PIR_VCVT_UITOFP_W2S:
                case PIR_VCVT_SITOFP_D2D: case PIR_VCVT_UITOFP_D2D:
                case PIR_VCVT_FPTOSI_S2W: case PIR_VCVT_FPTOUI_S2W:
                case PIR_VCVT_FPTOSI_D2D: case PIR_VCVT_FPTOUI_D2D:
                    fprintf(stderr, "pirc internal error: x64 asm unhandled MI_VEC_CVT kind %u\n",
                            (unsigned)ins->aux_id);
                    ctx->had_error = true;
                    return;
            }
            fprintf(stderr, "pirc internal error: x64 asm unhandled MI_VEC_CVT kind %u\n",
                    (unsigned)ins->aux_id);
            ctx->had_error = true;
            return;
        }

        case MI_VEC_SAR:
        case MI_VEC_SHL:
        case MI_VEC_SHR: {
            fmt_xmm(x0, sizeof(x0), ins->ops[0].u.preg);
            uint32_t imm = (uint32_t)ins->ops[1].u.imm & 0xFFu;
            const char *m = NULL;
            if (ins->op == MI_VEC_SAR) {
                if (ins->arr == MARR_8H)      m = "psraw";
                else if (ins->arr == MARR_4S) m = "psrad";
            } else if (ins->op == MI_VEC_SHL) {
                if (ins->arr == MARR_16B)     m = "pslldq";
                else if (ins->arr == MARR_8H) m = "psllw";
                else if (ins->arr == MARR_4S) m = "pslld";
            } else {
                if (ins->arr == MARR_16B)     m = "psrldq";
            }
            if (!m) {
                fprintf(stderr, "pirc internal error: x64 asm unhandled MI_VEC shift op=%u arr=%u\n",
                        (unsigned)ins->op, (unsigned)ins->arr);
                ctx->had_error = true;
                return;
            }
            if (use_vex) fprintf(out, "\tv%s %s, %s, %u\n", m, x0, x0, imm);
            else         fprintf(out, "\t%s %s, %u\n", m, x0, imm);
            return;
        }

        /* Control Flow */
        case MI_X64_JMP:
            fprintf(out, "\tjmp %sBB%u_%u\n", lp, mf->fn_index, redir_blk(ctx, ins->ops[0].u.block_id));
            return;

        case MI_X64_JCC:
            fprintf(out, "\tj%s %sBB%u_%u\n",
                    pir_asm_x86_cc_str(ins->ops[0].u.cond),
                    lp, mf->fn_index, redir_blk(ctx, ins->ops[1].u.block_id));
            return;

        case MI_X64_CALL:
            if (ins->aux_id > 0u) {
                uint32_t sid = ctx->uw_lpads.len;
                PIR_VEC_PUSH(&ctx->uw_lpads, ins->aux_id);
                fprintf(out, "%sUWB_%u_%u:\n", lp, mf->fn_index, sid);
                fputs("\tcall ", out);
                x64_emit_sym(out, target, ins->ops[0].u.sym.name);
                fputc('\n', out);
                fprintf(out, "%sUWE_%u_%u:\n", lp, mf->fn_index, sid);
                return;
            }
            fputs("\tcall ", out);
            x64_emit_sym(out, target, ins->ops[0].u.sym.name);
            fputc('\n', out);
            return;

        case MI_X64_CALL_IND:
            if (ins->aux_id > 0u) {
                uint32_t sid = ctx->uw_lpads.len;
                PIR_VEC_PUSH(&ctx->uw_lpads, ins->aux_id);
                fprintf(out, "%sUWB_%u_%u:\n\tcall %s\n%sUWE_%u_%u:\n",
                        lp, mf->fn_index, sid, gp_name(ins->ops[0].u.preg, 8u),
                        lp, mf->fn_index, sid);
                return;
            }
            fprintf(out, "\tcall %s\n", gp_name(ins->ops[0].u.preg, 8u));
            return;

        case MI_X64_TAIL_JMP:
            fputs("\tjmp ", out);
            x64_emit_sym(out, target, ins->ops[0].u.sym.name);
            fputc('\n', out);
            return;

        case MI_X64_TAIL_JMP_IND:
            fprintf(out, "\tjmp %s\n", gp_name(ins->ops[0].u.preg, 8u));
            return;

        case MI_X64_SWITCH_TBL: {
            const char *vr = gp_name(ins->ops[0].u.preg, 8u);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            const char *idx_r = "r10";
            if (jt->min_val == 0) {
                idx_r = vr;
            } else if (jt->min_val != INT32_MIN &&
                       jt->min_val >= INT32_MIN && jt->min_val <= INT32_MAX) {
                if (jt->min_val > 0) {
                    fprintf(out, "\tlea r10, [%s - %" PRId64 "]\n", vr, jt->min_val);
                } else {
                    fprintf(out, "\tlea r10, [%s + %" PRId64 "]\n", vr, -jt->min_val);
                }
            } else if (jt->min_val >= INT32_MIN && jt->min_val <= INT32_MAX) {
                fprintf(out, "\tmov r10, %s\n", vr);
                fprintf(out, "\tsub r10, %" PRId64 "\n", jt->min_val);
            } else {
                fprintf(out, "\tmovabs r11, %" PRId64 "\n", jt->min_val);
                fprintf(out, "\tmov r10, %s\n", vr);
                fprintf(out, "\tsub r10, r11\n");
            }
            if (!jt->skip_bounds_check) {
                fprintf(out, "\tcmp %s, %u\n", idx_r, jt->num_entries - 1u);
                fprintf(out, "\tja %sBB%u_%u\n", lp, mf->fn_index, redir_blk(ctx, jt->default_blk));
            }
            fprintf(out, "\tlea r11, [rip + %sJT%u_%u]\n", lp, mf->fn_index, jtid);
            fprintf(out, "\tmovsxd r10, dword ptr [r11 + %s*4]\n", idx_r);
            fprintf(out, "\tadd r10, r11\n");
            fprintf(out, "\tjmp r10\n");
            return;
        }

        case MI_X64_RET:
            fprintf(out, "\tret\n");
            return;

        case MI_X64_UD2:
            fprintf(out, "\tud2\n");
            return;

        default:
            pir_asm_unexpected_op("x64", ins->op);
    }
}

static bool x64_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    X64AsmCtx *ctx = (X64AsmCtx *)em->ctx;
    ctx->had_error = false;
    FILE *out = ctx->base.out;
    const PirTargetSpec *target = ctx->base.target;
    const PirFunction *fn = mf->pir_fn;
    const char *lp = pir_asm_lbl_pfx(target);

    pir_asm_emit_func_prologue(out, mod, target, mf, 4u, "@", pir_asm_x86_needs_sym_quote);

    uint32_t nblks = mf->blocks.len;
    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_X64_JMP, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    /* Identify loop-header blocks (targeted by a backward branch) for 16B (SSE2) / 32B (VEX) alignment. */
    bool *is_loop_hdr = (bool *)calloc((size_t)nblks + 1u, sizeof(bool));
    if (!is_loop_hdr) abort();
    for (uint32_t b = 0u; b < nblks; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_X64_JMP || ins->op == MI_X64_JCC) {
                uint32_t dst = redir_blk(ctx, ins->ops[ins->op == MI_X64_JCC ? 1u : 0u].u.block_id);
                if (dst > 0u && dst <= b) is_loop_hdr[dst] = true;
            }
        }
    }

    ctx->fp_pool.len = 0u;
    uint32_t *next_live = NULL;
    pir_asm_build_next_live(mf, blk_redir, &next_live);
    PirDwarfLocState loc_st = { 0u, false };
    bool emit_cfi = (pir_asm_obj_format(target) != PIR_OBJ_COFF);
    bool cfi_push_emitted = false;
    bool cfi_fp_emitted   = false;
    uint64_t cfi_cfa_off  = 8u;
    bool cfi_pro_active   = mf->omit_fp;
    for (uint32_t b = 0u; b < nblks; ++b) {
        if (blk_skip[b]) continue;
        const MBlock *blk = &mf->blocks.data[b];
        if (b > 0u) {
            if (is_loop_hdr[b]) {
                fputs(pir_x64_use_vex(target) ? "\t.p2align 5\n" : "\t.p2align 4\n", out);
            }
            fprintf(out, "%sBB%u_%u:\n", lp, mf->fn_index, b);
        }
        uint32_t nl = next_live ? next_live[b] : nblks;
        for (uint32_t j = 0u; j < blk->insts.len; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (j + 2u == blk->insts.len &&
                ins->op == MI_X64_JCC &&
                blk->insts.data[j + 1u].op == MI_X64_JMP) {
                uint32_t tdst = redir_blk(ctx, ins->ops[1].u.block_id);
                uint32_t fdst = redir_blk(ctx, blk->insts.data[j + 1u].ops[0].u.block_id);
                if (tdst == nl) {
                    if (fdst != nl) {
                        fprintf(out, "\tj%s %sBB%u_%u\n",
                                pir_asm_x86_cc_str(pir_asm_invert_cond(ins->ops[0].u.cond)),
                                lp, mf->fn_index, fdst);
                    }
                    break;
                }
                if (fdst == b && tdst != b) {
                    fprintf(out, "\tj%s %sBB%u_%u\n",
                            pir_asm_x86_cc_str(pir_asm_invert_cond(ins->ops[0].u.cond)),
                            lp, mf->fn_index, b);
                    fprintf(out, "\tjmp %sBB%u_%u\n", lp, mf->fn_index, tdst);
                    break;
                }
            }
            if (ins->op == MI_X64_JMP && redir_blk(ctx, ins->ops[0].u.block_id) == nl) {
                continue;
            }
            pir_asm_emit_dwarf_loc(out, mod, fn, &loc_st, ins->loc_idx);
            emit_inst(ctx, mf, ins);
            if (emit_cfi) {
                if (!mf->omit_fp) {
                    if (!cfi_push_emitted && ins->op == MI_X64_PUSH &&
                        ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG &&
                        ins->ops[0].u.preg == X64_RBP) {
                        fputs("\t.cfi_def_cfa_offset 16\n", out);
                        fputs("\t.cfi_offset rbp, -16\n", out);
                        cfi_push_emitted = true;
                    } else if (cfi_push_emitted && !cfi_fp_emitted &&
                               ins->op == MI_X64_MOV_RSP && ins->aux_id == 0u &&
                               ins->op_count >= 1u && ins->ops[0].kind == MOP_PREG &&
                               ins->ops[0].u.preg == X64_RBP) {
                        fputs("\t.cfi_def_cfa_register rbp\n", out);
                        cfi_fp_emitted = true;
                    }
                } else if (cfi_pro_active && b == mf->x64_prologue_blk) {
                    if (ins->op == MI_X64_PUSH && ins->op_count >= 1u &&
                        ins->ops[0].kind == MOP_PREG) {
                        cfi_cfa_off += 8u;
                        fprintf(out, "\t.cfi_def_cfa_offset %" PRIu64 "\n", cfi_cfa_off);
                        fprintf(out, "\t.cfi_offset %s, -%" PRIu64 "\n",
                                gp_name(ins->ops[0].u.preg, 8u), cfi_cfa_off);
                    } else if (ins->op == MI_X64_SUB_RI && ins->op_count >= 2u &&
                               ins->ops[0].kind == MOP_PREG && ins->ops[0].u.preg == X64_RSP &&
                               ins->ops[1].kind == MOP_IMM && ins->ops[1].u.imm > 0) {
                        cfi_cfa_off += (uint64_t)ins->ops[1].u.imm;
                        fprintf(out, "\t.cfi_def_cfa_offset %" PRIu64 "\n", cfi_cfa_off);
                    } else if (ins->op != MI_NOP) {
                        cfi_pro_active = false;
                    }
                }
            }
        }
    }

    pir_asm_emit_jtables(out, target, mf, blk_redir);

    if (ctx->need_uw_tbl || ctx->uw_lpads.len > 0u) {
        pir_asm_emit_unwind_table(out, target, mf->fn_index, ctx->uw_lpads.data, ctx->uw_lpads.len);
        PIR_VEC_FREE(&ctx->uw_lpads);
        ctx->need_uw_tbl = false;
    }

    ctx->blk_redir = NULL;
    free(next_live);
    free(is_loop_hdr);
    free(blk_redir);
    free(blk_skip);

    pir_asm_emit_func_epilogue(out, mod, target, mf, pir_asm_x86_needs_sym_quote);

    if (ctx->fp_pool.len > 0u) {
        PirObjFormat fmt = pir_asm_obj_format(target);
        if (fmt == PIR_OBJ_MACHO)     fputs("\t.section __TEXT,__const\n", out);
        else if (fmt == PIR_OBJ_COFF) fputs("\t.section .rdata,\"dr\"\n", out);
        else                          fputs("\t.section .rodata\n", out);
        for (uint32_t i = 0u; i < ctx->fp_pool.len; ++i) {
            const PirConstEntry *fc = &ctx->fp_pool.data[i];
            uint8_t width  = (uint8_t)(fc->width & 0x7Fu);
            uint8_t elem_w = (fc->width & 0x80u) ? 8u : 4u;
            unsigned p2 = (width == 4u) ? 2u : (width == 8u) ? 3u
                        : (width == 16u) ? 4u : (width == 32u) ? 5u : 6u;
            uint32_t reps = (uint32_t)(width / elem_w);
            fprintf(out, "\t.p2align %u\n%sFP%u_%u:\n", p2, lp, mf->fn_index, i);
            for (uint32_t r = 0u; r < reps; ++r) {
                if (elem_w == 4u) {
                    fprintf(out, "\t.long 0x%08" PRIx32 "\n", (uint32_t)fc->bits);
                } else {
                    fprintf(out, "\t.quad 0x%016" PRIx64 "\n", fc->bits);
                }
            }
        }
        if (fmt == PIR_OBJ_MACHO) fputs("\t.section __TEXT,__text,regular,pure_instructions\n", out);
        else                      fputs("\t.text\n", out);
        pir_const_pool_free(&ctx->fp_pool);
    }
    return !ctx->had_error;
}

void pir_x64_asm_emitter_init(PirCodeEmitter *em, FILE *out, const PirTargetSpec *target) {
    X64AsmCtx *ctx = (X64AsmCtx *)calloc(1u, sizeof(X64AsmCtx));
    if (!ctx) abort();
    pir_asm_std_emitter_setup(em, &ctx->base, out, target, pir_asm_x86_needs_sym_quote, x64_emit_function);
    ctx->base.header_emit_text_sec = true;
    ctx->base.header_suffix        = "\t.intel_syntax noprefix\n";
}
