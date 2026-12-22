/*
 * Copyright (c) 2026 Ummon Karpe
 * SPDX-License-Identifier: MIT
 */

/*
 * x86 32-bit (i386 / SysV cdecl + SSE2 scalar FP) Direct ELF32 Machine-Code Encoder.
 */

#include "backend/asm_common.h"
#include "backend/backend.h"
#include "obj/obj.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* Standard i386 ELF32 SHT_REL relocation types */
#define R_386_32     1u
#define R_386_PC32   2u
#define R_386_TLS_LE 17u

typedef enum {
    I386_FIX_REL32 = 0,
    I386_FIX_JT_ABS32,
} I386FixKind;

typedef struct {
    I386FixKind kind;
    uint32_t    sec_idx;
    uint64_t    pos;
    uint32_t    target_b;
} I386Fixup;

typedef struct {
    PirObj              *obj;
    const PirTargetSpec *target;
    uint32_t             cur_sec;
    uint32_t             cur_fn_idx;
    const uint32_t      *blk_redir;
    uint32_t             local_seq;
    I386Fixup           *fixups;
    uint32_t             fix_len;
    uint32_t             fix_cap;
    uint32_t            *jt_syms;
    uint32_t             jt_count;
} I386EncCtx;

/* x64_reg_num returns 0=eax,1=ecx,2=edx,3=ebx,4=esp,5=ebp,6=esi,7=edi */
static uint32_t rnum(MPReg p) { return x64_reg_num(p) & 7u; }
static uint32_t redir_blk(const I386EncCtx *ctx, uint32_t b) { return ctx->blk_redir ? ctx->blk_redir[b] : b; }
static uint64_t cur_pos(const I386EncCtx *ctx) { return ctx->obj->secs[ctx->cur_sec].len; }
static void b1(I386EncCtx *ctx, uint8_t v) { pir_obj_emit_u8(ctx->obj, ctx->cur_sec, v); }
static void b2(I386EncCtx *ctx, uint16_t v) { pir_obj_emit_u16_le(ctx->obj, ctx->cur_sec, v); }
static void b4(I386EncCtx *ctx, uint32_t v) { pir_obj_emit_u32_le(ctx->obj, ctx->cur_sec, v); }

static void add_fixup(I386EncCtx *ctx, I386FixKind k, uint32_t sec_idx, uint64_t pos, uint32_t target_b) {
    if (ctx->fix_len == ctx->fix_cap) {
        uint32_t nc = ctx->fix_cap ? ctx->fix_cap * 2u : 32u;
        I386Fixup *nf = (I386Fixup *)realloc(ctx->fixups, (size_t)nc * sizeof(I386Fixup));
        if (!nf) abort();
        ctx->fixups  = nf;
        ctx->fix_cap = nc;
    }
    I386Fixup *fx = &ctx->fixups[ctx->fix_len++];
    fx->kind     = k;
    fx->sec_idx  = sec_idx;
    fx->pos      = pos;
    fx->target_b = target_b;
}

static uint8_t cc_code(MCond c) {
    switch (c) {
        case MCOND_VS: return 0x0u;
        case MCOND_VC: return 0x1u;
        case MCOND_CC: return 0x2u;
        case MCOND_CS: return 0x3u;
        case MCOND_EQ: return 0x4u;
        case MCOND_NE: return 0x5u;
        case MCOND_LS: return 0x6u;
        case MCOND_HI: return 0x7u;
        case MCOND_MI: return 0x8u;
        case MCOND_PL: return 0x9u;
        case MCOND_P:  return 0xAu;
        case MCOND_NP: return 0xBu;
        case MCOND_LT: return 0xCu;
        case MCOND_GE: return 0xDu;
        case MCOND_LE: return 0xEu;
        case MCOND_GT: return 0xFu;
    }
    return 0x4u;
}

static void emit_modrm_reg(I386EncCtx *ctx, uint32_t reg, uint32_t rm) {
    b1(ctx, (uint8_t)(0xC0u | ((reg & 7u) << 3u) | (rm & 7u)));
}

static void emit_modrm_bd(I386EncCtx *ctx, uint32_t reg, uint32_t base, int32_t disp) {
    uint32_t mod = 0u;
    if (disp == 0 && base != 5u) mod = 0u;
    else if (disp >= -128 && disp <= 127) mod = 1u;
    else mod = 2u;

    b1(ctx, (uint8_t)((mod << 6u) | ((reg & 7u) << 3u) | (base & 7u)));
    if (base == 4u) b1(ctx, 0x24u); /* SIB for [esp + disp] */
    if (mod == 1u) b1(ctx, (uint8_t)(int8_t)disp);
    else if (mod == 2u) b4(ctx, (uint32_t)disp);
}

static void emit_modrm_sib(I386EncCtx *ctx, uint32_t reg, uint32_t base, uint32_t idx,
                           uint32_t scale_log2, int32_t disp) {
    uint32_t mod = 0u;
    if (disp == 0 && base != 5u) mod = 0u;
    else if (disp >= -128 && disp <= 127) mod = 1u;
    else mod = 2u;

    b1(ctx, (uint8_t)((mod << 6u) | ((reg & 7u) << 3u) | 4u)); /* rm=4 -> SIB */
    b1(ctx, (uint8_t)(((scale_log2 & 3u) << 6u) | ((idx & 7u) << 3u) | (base & 7u)));
    if (mod == 1u) b1(ctx, (uint8_t)(int8_t)disp);
    else if (mod == 2u) b4(ctx, (uint32_t)disp);
}

static void enc_alu_ri(I386EncCtx *ctx, uint32_t ext, uint32_t dst, int32_t imm) {
    if (imm >= -128 && imm <= 127) {
        b1(ctx, 0x83u);
        emit_modrm_reg(ctx, ext, dst);
        b1(ctx, (uint8_t)(int8_t)imm);
    } else {
        b1(ctx, 0x81u);
        emit_modrm_reg(ctx, ext, dst);
        b4(ctx, (uint32_t)imm);
    }
}

static void enc_shift_ri(I386EncCtx *ctx, uint32_t ext, uint32_t dst, uint8_t sh) {
    sh &= 31u;
    if (sh == 1u) {
        b1(ctx, 0xD1u);
        emit_modrm_reg(ctx, ext, dst);
    } else {
        b1(ctx, 0xC1u);
        emit_modrm_reg(ctx, ext, dst);
        b1(ctx, sh);
    }
}

static void enc_shift_cl(I386EncCtx *ctx, uint32_t ext, uint32_t dst) {
    b1(ctx, 0xD3u);
    emit_modrm_reg(ctx, ext, dst);
}

static void enc_jcc_block(I386EncCtx *ctx, MCond c, uint32_t tgt_blk) {
    b1(ctx, 0x0Fu);
    b1(ctx, (uint8_t)(0x80u | cc_code(c)));
    uint64_t pos = cur_pos(ctx);
    b4(ctx, 0u);
    add_fixup(ctx, I386_FIX_REL32, ctx->cur_sec, pos, tgt_blk);
}

static void enc_jmp_block(I386EncCtx *ctx, uint32_t tgt_blk) {
    b1(ctx, 0xE9u);
    uint64_t pos = cur_pos(ctx);
    b4(ctx, 0u);
    add_fixup(ctx, I386_FIX_REL32, ctx->cur_sec, pos, tgt_blk);
}

static bool encode_inst(I386EncCtx *ctx, const MFunc *mf, const MInst *ins) {
    switch ((unsigned)ins->op) {
        case MI_NOP:
            return true;

        case MI_X64_MOV_RR: {
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (d != s) { b1(ctx, 0x89u); emit_modrm_reg(ctx, s, d); }
            return true;
        }

        case MI_X64_MOV_RI: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t v = (uint32_t)ins->ops[1].u.imm;
            if (v == 0u && ins->aux_id == 1u) {
                b1(ctx, 0x31u); emit_modrm_reg(ctx, d, d);
            } else {
                b1(ctx, (uint8_t)(0xB8u | d)); b4(ctx, v);
            }
            return true;
        }

        case MI_X64_MOVSX:
            b1(ctx, 0x0Fu);
            b1(ctx, (ins->aux_width == 1u) ? 0xBEu : 0xBFu);
            emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg));
            return true;

        case MI_X64_MOVZX:
            b1(ctx, 0x0Fu);
            b1(ctx, (ins->aux_width == 1u) ? 0xB6u : 0xB7u);
            emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg));
            return true;

        case MI_X64_MOV_RM: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            uint32_t bas = rnum(ins->ops[1].u.preg);
            int32_t disp = (int32_t)ins->ops[2].u.imm;
            if (ins->width == 1u) {
                b1(ctx, 0x0Fu); b1(ctx, ins->is_signed ? 0xBEu : 0xB6u);
            } else if (ins->width == 2u) {
                b1(ctx, 0x0Fu); b1(ctx, ins->is_signed ? 0xBFu : 0xB7u);
            } else {
                b1(ctx, 0x8Bu);
            }
            emit_modrm_bd(ctx, dst, bas, disp);
            return true;
        }

        case MI_X64_MOV_MR: {
            uint32_t val = rnum(ins->ops[0].u.preg);
            uint32_t bas = rnum(ins->ops[1].u.preg);
            int32_t disp = (int32_t)ins->ops[2].u.imm;
            if (ins->width == 1u && val >= 4u) {
                uint32_t btmp = (bas == 0u) ? 1u : 0u; /* ecx if bas==eax else eax */
                uint32_t mem_bas = (bas == val) ? btmp : bas;
                b1(ctx, 0x87u); emit_modrm_reg(ctx, btmp, val);
                b1(ctx, 0x88u); emit_modrm_bd(ctx, btmp, mem_bas, disp);
                b1(ctx, 0x87u); emit_modrm_reg(ctx, btmp, val);
            } else if (ins->width == 1u) {
                b1(ctx, 0x88u); emit_modrm_bd(ctx, val, bas, disp);
            } else if (ins->width == 2u) {
                b1(ctx, 0x66u); b1(ctx, 0x89u); emit_modrm_bd(ctx, val, bas, disp);
            } else {
                b1(ctx, 0x89u); emit_modrm_bd(ctx, val, bas, disp);
            }
            return true;
        }

        case MI_X64_MOV_MI: {
            int32_t imm = (int32_t)ins->ops[0].u.imm;
            uint32_t bas = rnum(ins->ops[1].u.preg);
            int32_t disp = (int32_t)ins->ops[2].u.imm;
            if (ins->width == 1u) {
                b1(ctx, 0xC6u); emit_modrm_bd(ctx, 0u, bas, disp); b1(ctx, (uint8_t)imm);
            } else if (ins->width == 2u) {
                b1(ctx, 0x66u); b1(ctx, 0xC7u); emit_modrm_bd(ctx, 0u, bas, disp); b2(ctx, (uint16_t)imm);
            } else {
                b1(ctx, 0xC7u); emit_modrm_bd(ctx, 0u, bas, disp); b4(ctx, (uint32_t)imm);
            }
            return true;
        }

        case MI_X64_MOV_RM_IDX: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            uint32_t bas = rnum(ins->ops[1].u.preg);
            uint32_t idx = rnum(ins->ops[2].u.preg);
            int32_t disp = (int32_t)ins->ops[3].u.imm;
            if (ins->width == 1u) {
                b1(ctx, 0x0Fu); b1(ctx, ins->is_signed ? 0xBEu : 0xB6u);
            } else if (ins->width == 2u) {
                b1(ctx, 0x0Fu); b1(ctx, ins->is_signed ? 0xBFu : 0xB7u);
            } else {
                b1(ctx, 0x8Bu);
            }
            emit_modrm_sib(ctx, dst, bas, idx, ins->aux_width, disp);
            return true;
        }

        case MI_X64_MOV_MI_IDX: {
            int32_t imm  = (int32_t)ins->ops[0].u.imm;
            uint32_t bas = rnum(ins->ops[1].u.preg);
            uint32_t idx = rnum(ins->ops[2].u.preg);
            int32_t disp = (int32_t)ins->ops[3].u.imm;
            if (ins->width == 1u) {
                b1(ctx, 0xC6u); emit_modrm_sib(ctx, 0u, bas, idx, ins->aux_width, disp); b1(ctx, (uint8_t)imm);
            } else if (ins->width == 2u) {
                b1(ctx, 0x66u); b1(ctx, 0xC7u); emit_modrm_sib(ctx, 0u, bas, idx, ins->aux_width, disp); b2(ctx, (uint16_t)imm);
            } else {
                b1(ctx, 0xC7u); emit_modrm_sib(ctx, 0u, bas, idx, ins->aux_width, disp); b4(ctx, (uint32_t)imm);
            }
            return true;
        }

        case MI_X64_LEA_IDX:
            b1(ctx, 0x8Du);
            emit_modrm_sib(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg),
                           rnum(ins->ops[2].u.preg), ins->aux_width, (int32_t)ins->ops[3].u.imm);
            return true;

        case MI_X64_LEA: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t b = rnum(ins->ops[1].u.preg);
            if (ins->aux_id == 3u || ins->aux_id == 5u || ins->aux_id == 9u) {
                uint32_t sc = (ins->aux_id == 3u) ? 1u : (ins->aux_id == 5u) ? 2u : 3u;
                b1(ctx, 0x8Du);
                uint32_t mod = (b == 5u) ? 1u : 0u;
                b1(ctx, (uint8_t)((mod << 6u) | (d << 3u) | 4u)); /* SIB */
                b1(ctx, (uint8_t)((sc << 6u) | (b << 3u) | b));
                if (mod == 1u) b1(ctx, 0u);
                return true;
            }
            b1(ctx, 0x8Du);
            emit_modrm_bd(ctx, d, b, (int32_t)ins->ops[2].u.imm);
            return true;
        }

        case MI_X64_PUSH: b1(ctx, (uint8_t)(0x50u | rnum(ins->ops[0].u.preg))); return true;
        case MI_X64_POP:  b1(ctx, (uint8_t)(0x58u | rnum(ins->ops[0].u.preg))); return true;

        case MI_X64_MOV_RSP:
            if (ins->aux_id == 0u) { b1(ctx, 0x89u); emit_modrm_reg(ctx, 4u, rnum(ins->ops[0].u.preg)); }
            else                   { b1(ctx, 0x89u); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), 4u); }
            return true;

        case MI_X64_SYM_ADDR: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            b1(ctx, (uint8_t)(0xB8u | d));
            uint64_t pos = cur_pos(ctx);
            b4(ctx, 0u);
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym, R_386_32, 0);
            return true;
        }

        case MI_X64_TLS_ADDR: {
            uint32_t d = rnum(ins->ops[0].u.preg);
            uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[1].u.sym.name, false);
            /* mov d, dword ptr gs:[0] */
            b1(ctx, 0x65u); b1(ctx, 0x8Bu); b1(ctx, (uint8_t)((d << 3u) | 5u)); b4(ctx, 0u);
            /* lea d, [d + sym@NTPOFF] */
            b1(ctx, 0x8Du);
            b1(ctx, (uint8_t)(0x80u | (d << 3u) | d));
            if (d == 4u) b1(ctx, 0x24u);
            uint64_t pos = cur_pos(ctx);
            b4(ctx, 0u);
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym, R_386_TLS_LE, 0);
            return true;
        }

        case MI_X64_ADD_RR: b1(ctx, 0x01u); emit_modrm_reg(ctx, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg)); return true;
        case MI_X64_ADD_RI: enc_alu_ri(ctx, 0u, rnum(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm); return true;
        case MI_X64_SUB_RR: b1(ctx, 0x29u); emit_modrm_reg(ctx, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg)); return true;
        case MI_X64_SUB_RI: enc_alu_ri(ctx, 5u, rnum(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm); return true;
        case MI_X64_ADC_RR: b1(ctx, 0x11u); emit_modrm_reg(ctx, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg)); return true;
        case MI_X64_SBB_RR: b1(ctx, 0x19u); emit_modrm_reg(ctx, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg)); return true;
        case MI_X64_IMUL_RR: b1(ctx, 0x0Fu); b1(ctx, 0xAFu); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_IMUL_RRI: {
            int32_t imm = (int32_t)ins->ops[2].u.imm;
            if (imm >= -128 && imm <= 127) {
                b1(ctx, 0x6Bu); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); b1(ctx, (uint8_t)(int8_t)imm);
            } else {
                b1(ctx, 0x69u); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); b4(ctx, (uint32_t)imm);
            }
            return true;
        }
        case MI_X64_MUL_1:  b1(ctx, 0xF7u); emit_modrm_reg(ctx, 4u, rnum(ins->ops[2].u.preg)); return true;
        case MI_X64_IMUL_1: b1(ctx, 0xF7u); emit_modrm_reg(ctx, 5u, rnum(ins->ops[2].u.preg)); return true;
        case MI_X64_CQO:    b1(ctx, 0x99u); return true; /* cdq */
        case MI_X64_IDIV:   b1(ctx, 0xF7u); emit_modrm_reg(ctx, 7u, rnum(ins->ops[2].u.preg)); return true;
        case MI_X64_DIV:    b1(ctx, 0xF7u); emit_modrm_reg(ctx, 6u, rnum(ins->ops[2].u.preg)); return true;

        case MI_X64_AND_RR: b1(ctx, 0x21u); emit_modrm_reg(ctx, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg)); return true;
        case MI_X64_AND_RI: enc_alu_ri(ctx, 4u, rnum(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm); return true;
        case MI_X64_OR_RR:  b1(ctx, 0x09u); emit_modrm_reg(ctx, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg)); return true;
        case MI_X64_OR_RI:  enc_alu_ri(ctx, 1u, rnum(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm); return true;
        case MI_X64_XOR_RR: b1(ctx, 0x31u); emit_modrm_reg(ctx, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg)); return true;
        case MI_X64_XOR_RI: enc_alu_ri(ctx, 6u, rnum(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm); return true;
        case MI_X64_NEG:    b1(ctx, 0xF7u); emit_modrm_reg(ctx, 3u, rnum(ins->ops[0].u.preg)); return true;
        case MI_X64_NOT:    b1(ctx, 0xF7u); emit_modrm_reg(ctx, 2u, rnum(ins->ops[0].u.preg)); return true;

        case MI_X64_SHL_RI: enc_shift_ri(ctx, 4u, rnum(ins->ops[0].u.preg), (uint8_t)ins->ops[1].u.imm); return true;
        case MI_X64_SHR_RI: enc_shift_ri(ctx, 5u, rnum(ins->ops[0].u.preg), (uint8_t)ins->ops[1].u.imm); return true;
        case MI_X64_SAR_RI: enc_shift_ri(ctx, 7u, rnum(ins->ops[0].u.preg), (uint8_t)ins->ops[1].u.imm); return true;
        case MI_X64_ROR_RI: enc_shift_ri(ctx, 1u, rnum(ins->ops[0].u.preg), (uint8_t)ins->ops[1].u.imm); return true;
        case MI_X64_SHL_CL: enc_shift_cl(ctx, 4u, rnum(ins->ops[0].u.preg)); return true;
        case MI_X64_SHR_CL: enc_shift_cl(ctx, 5u, rnum(ins->ops[0].u.preg)); return true;
        case MI_X64_SAR_CL: enc_shift_cl(ctx, 7u, rnum(ins->ops[0].u.preg)); return true;
        case MI_X64_ROR_CL: enc_shift_cl(ctx, 1u, rnum(ins->ops[0].u.preg)); return true;

        case MI_X64_BSR:   b1(ctx, 0x0Fu); b1(ctx, 0xBDu); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_BSF:   b1(ctx, 0x0Fu); b1(ctx, 0xBCu); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_BSWAP: b1(ctx, 0x0Fu); b1(ctx, (uint8_t)(0xC8u | rnum(ins->ops[0].u.preg))); return true;

        case MI_X64_CMP_RR:  b1(ctx, 0x39u); emit_modrm_reg(ctx, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg)); return true;
        case MI_X64_CMP_RI:  enc_alu_ri(ctx, 7u, rnum(ins->ops[0].u.preg), (int32_t)ins->ops[1].u.imm); return true;
        case MI_X64_ALU_RM:
        case MI_X64_ALU_RM_IDX: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            if (ins->aux_id == (uint32_t)MI_X64_IMUL_RR) {
                b1(ctx, 0x0Fu); b1(ctx, 0xAFu);
            } else {
                uint8_t op = (ins->aux_id == (uint32_t)MI_X64_ADD_RR) ? 0x03u
                           : (ins->aux_id == (uint32_t)MI_X64_SUB_RR) ? 0x2Bu
                           : (ins->aux_id == (uint32_t)MI_X64_AND_RR) ? 0x23u
                           : (ins->aux_id == (uint32_t)MI_X64_OR_RR)  ? 0x0Bu : 0x33u;
                b1(ctx, op);
            }
            if (ins->op == MI_X64_ALU_RM) {
                emit_modrm_bd(ctx, dst, rnum(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm);
            } else {
                emit_modrm_sib(ctx, dst, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                               ins->aux_width, (int32_t)ins->ops[3].u.imm);
            }
            return true;
        }
        case MI_X64_ALU_MI: {
            int32_t imm = (int32_t)ins->ops[0].u.imm;
            uint32_t bas = rnum(ins->ops[1].u.preg);
            int32_t disp = (int32_t)ins->ops[2].u.imm;
            uint32_t sub = (ins->aux_id == (uint32_t)MI_X64_ADD_RI) ? 0u
                         : (ins->aux_id == (uint32_t)MI_X64_OR_RI)  ? 1u
                         : (ins->aux_id == (uint32_t)MI_X64_AND_RI) ? 4u
                         : (ins->aux_id == (uint32_t)MI_X64_SUB_RI) ? 5u : 6u;
            if (imm >= -128 && imm <= 127) {
                b1(ctx, 0x83u); emit_modrm_bd(ctx, sub, bas, disp); b1(ctx, (uint8_t)(int8_t)imm);
            } else {
                b1(ctx, 0x81u); emit_modrm_bd(ctx, sub, bas, disp); b4(ctx, (uint32_t)imm);
            }
            return true;
        }
        case MI_X64_CMP_RM:
        case MI_X64_CMP_RM_IDX: {
            uint32_t reg = rnum(ins->ops[0].u.preg);
            b1(ctx, (ins->aux_id != 0u) ? 0x39u : 0x3Bu);
            if (ins->op == MI_X64_CMP_RM) {
                emit_modrm_bd(ctx, reg, rnum(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm);
            } else {
                emit_modrm_sib(ctx, reg, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                               ins->aux_width, (int32_t)ins->ops[3].u.imm);
            }
            return true;
        }
        case MI_X64_CMP_MI: {
            int32_t imm = (int32_t)ins->ops[0].u.imm;
            uint32_t bas = rnum(ins->ops[1].u.preg);
            int32_t disp = (int32_t)ins->ops[2].u.imm;
            if (imm >= -128 && imm <= 127) {
                b1(ctx, 0x83u); emit_modrm_bd(ctx, 7u, bas, disp); b1(ctx, (uint8_t)(int8_t)imm);
            } else {
                b1(ctx, 0x81u); emit_modrm_bd(ctx, 7u, bas, disp); b4(ctx, (uint32_t)imm);
            }
            return true;
        }
        case MI_X64_FP_RM:
        case MI_X64_FP_RM_IDX: {
            uint32_t dst = rnum(ins->ops[0].u.preg);
            uint8_t pfx = 0u, op2 = 0u;
            switch ((unsigned)ins->aux_id) {
                case MI_X64_ADDSS:   pfx = 0xF3u; op2 = 0x58u; break;
                case MI_X64_ADDSD:   pfx = 0xF2u; op2 = 0x58u; break;
                case MI_X64_SUBSS:   pfx = 0xF3u; op2 = 0x5Cu; break;
                case MI_X64_SUBSD:   pfx = 0xF2u; op2 = 0x5Cu; break;
                case MI_X64_MULSS:   pfx = 0xF3u; op2 = 0x59u; break;
                case MI_X64_MULSD:   pfx = 0xF2u; op2 = 0x59u; break;
                case MI_X64_DIVSS:   pfx = 0xF3u; op2 = 0x5Eu; break;
                case MI_X64_DIVSD:   pfx = 0xF2u; op2 = 0x5Eu; break;
                case MI_X64_UCOMISS: pfx = 0x00u; op2 = 0x2Eu; break;
                case MI_X64_UCOMISD: pfx = 0x66u; op2 = 0x2Eu; break;
                default: return false;
            }
            if (pfx != 0u) b1(ctx, pfx);
            b1(ctx, 0x0Fu); b1(ctx, op2);
            if (ins->op == MI_X64_FP_RM) {
                emit_modrm_bd(ctx, dst, rnum(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm);
            } else {
                emit_modrm_sib(ctx, dst, rnum(ins->ops[1].u.preg), rnum(ins->ops[2].u.preg),
                               ins->aux_width, (int32_t)ins->ops[3].u.imm);
            }
            return true;
        }
        case MI_X64_TEST_RR: b1(ctx, 0x85u); emit_modrm_reg(ctx, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg)); return true;
        case MI_X64_TEST_RI: b1(ctx, 0xF7u); emit_modrm_reg(ctx, 0u, rnum(ins->ops[0].u.preg)); b4(ctx, (uint32_t)(int32_t)ins->ops[1].u.imm); return true;

        case MI_X64_SETCC:
            b1(ctx, 0x0Fu); b1(ctx, (uint8_t)(0x90u | cc_code(ins->ops[1].u.cond)));
            emit_modrm_reg(ctx, 0u, rnum(ins->ops[0].u.preg));
            return true;

        case MI_X64_CMOVCC:
            b1(ctx, 0x0Fu); b1(ctx, (uint8_t)(0x40u | cc_code(ins->ops[2].u.cond)));
            emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg));
            return true;

        case MI_X64_MFENCE:
            b1(ctx, 0x0Fu); b1(ctx, 0xAEu); b1(ctx, 0xF0u);
            return true;

        case MI_X64_ATOMIC_RMW: {
            PirRmwOp rop = (PirRmwOp)ins->aux_id;
            uint8_t w = ins->width;
            if (rop == PIR_RMW_XCHG) {
                b1(ctx, 0x89u); emit_modrm_reg(ctx, 2u, 0u); /* mov eax, edx */
                if (w == 1u)      { b1(ctx, 0x86u); b1(ctx, 0x01u); }
                else if (w == 2u) { b1(ctx, 0x66u); b1(ctx, 0x87u); b1(ctx, 0x01u); }
                else              { b1(ctx, 0x87u); b1(ctx, 0x01u); }
            } else if (rop == PIR_RMW_ADD) {
                b1(ctx, 0x89u); emit_modrm_reg(ctx, 2u, 0u);
                if (w == 1u)      { b1(ctx, 0xF0u); b1(ctx, 0x0Fu); b1(ctx, 0xC0u); b1(ctx, 0x01u); }
                else if (w == 2u) { b1(ctx, 0x66u); b1(ctx, 0xF0u); b1(ctx, 0x0Fu); b1(ctx, 0xC1u); b1(ctx, 0x01u); }
                else              { b1(ctx, 0xF0u); b1(ctx, 0x0Fu); b1(ctx, 0xC1u); b1(ctx, 0x01u); }
            } else {
                b1(ctx, 0x53u); /* push ebx */
                if (w == 1u)      { b1(ctx, 0x0Fu); b1(ctx, 0xB6u); b1(ctx, 0x01u); }
                else if (w == 2u) { b1(ctx, 0x0Fu); b1(ctx, 0xB7u); b1(ctx, 0x01u); }
                else              { b1(ctx, 0x8Bu); b1(ctx, 0x01u); }
                uint64_t lp = cur_pos(ctx);
                b1(ctx, 0x89u); emit_modrm_reg(ctx, 0u, 3u); /* mov ebx, eax */
                uint8_t alu_op = (rop == PIR_RMW_SUB) ? 0x29u
                               : (rop == PIR_RMW_AND) ? 0x21u
                               : (rop == PIR_RMW_OR)  ? 0x09u : 0x31u;
                b1(ctx, alu_op); emit_modrm_reg(ctx, 2u, 3u); /* alu ebx, edx */
                /* lock cmpxchg [ecx], bl/bx/ebx (reg=3, rm=1 => ModRM=0x19) */
                if (w == 1u)      { b1(ctx, 0xF0u); b1(ctx, 0x0Fu); b1(ctx, 0xB0u); b1(ctx, 0x19u); }
                else if (w == 2u) { b1(ctx, 0x66u); b1(ctx, 0xF0u); b1(ctx, 0x0Fu); b1(ctx, 0xB1u); b1(ctx, 0x19u); }
                else              { b1(ctx, 0xF0u); b1(ctx, 0x0Fu); b1(ctx, 0xB1u); b1(ctx, 0x19u); }
                b1(ctx, 0x75u); b1(ctx, (uint8_t)(int8_t)((int64_t)lp - (int64_t)(cur_pos(ctx) + 1u)));
                b1(ctx, 0x5Bu); /* pop ebx */
            }
            if (w == 1u)      { b1(ctx, 0x0Fu); b1(ctx, 0xB6u); emit_modrm_reg(ctx, 0u, 0u); }
            else if (w == 2u) { b1(ctx, 0x0Fu); b1(ctx, 0xB7u); emit_modrm_reg(ctx, 0u, 0u); }
            return true;
        }

        case MI_X64_ATOMIC_CAS: {
            uint8_t w = ins->width;
            /* lock cmpxchg [ebx], cl/cx/ecx (reg=1, rm=3 => ModRM=0x0B) */
            if (w == 1u)      { b1(ctx, 0xF0u); b1(ctx, 0x0Fu); b1(ctx, 0xB0u); b1(ctx, 0x0Bu); }
            else if (w == 2u) { b1(ctx, 0x66u); b1(ctx, 0xF0u); b1(ctx, 0x0Fu); b1(ctx, 0xB1u); b1(ctx, 0x0Bu); }
            else              { b1(ctx, 0xF0u); b1(ctx, 0x0Fu); b1(ctx, 0xB1u); b1(ctx, 0x0Bu); }
            b1(ctx, 0x0Fu); b1(ctx, 0x94u); emit_modrm_reg(ctx, 0u, 2u); /* sete dl */
            b1(ctx, 0x0Fu); b1(ctx, 0xB6u); emit_modrm_reg(ctx, 2u, 2u); /* movzx edx, dl */
            if (w == 1u)      { b1(ctx, 0x0Fu); b1(ctx, 0xB6u); emit_modrm_reg(ctx, 0u, 0u); }
            else if (w == 2u) { b1(ctx, 0x0Fu); b1(ctx, 0xB7u); emit_modrm_reg(ctx, 0u, 0u); }
            return true;
        }

        case MI_RV32_LOAD_IMM_F64: {
            uint32_t x = rnum(ins->ops[0].u.preg);
            uint64_t bits = (uint64_t)ins->ops[1].u.imm;
            if (bits == 0u) {
                b1(ctx, 0x0Fu); b1(ctx, 0x57u); emit_modrm_reg(ctx, x, x); /* xorps x, x */
                return true;
            }
            uint32_t ro = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
            pir_obj_sec_align(ctx->obj, ro, ins->width == 4u ? 4u : 8u);
            uint64_t co = ctx->obj->secs[ro].len;
            char cn[64];
            snprintf(cn, sizeof(cn), ".LFC_%u_%u", ctx->cur_fn_idx, ctx->local_seq++);
            uint32_t csym = pir_obj_define_sym(ctx->obj, cn, true, ro, co, ins->width, PIR_SYM_LOCAL, PIR_SYM_OBJECT);
            if (ins->width == 4u) pir_obj_emit_u32_le(ctx->obj, ro, (uint32_t)bits);
            else                  pir_obj_emit_u64_le(ctx->obj, ro, bits);
            b1(ctx, (ins->width == 4u) ? 0xF3u : 0xF2u);
            b1(ctx, 0x0Fu); b1(ctx, 0x10u);
            b1(ctx, (uint8_t)((x << 3u) | 5u));
            uint64_t pos = cur_pos(ctx);
            b4(ctx, 0u);
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, csym, R_386_32, 0);
            return true;
        }

        case MI_X64_MOVX_RR: {
            uint32_t d = rnum(ins->ops[0].u.preg), s = rnum(ins->ops[1].u.preg);
            if (d != s) { b1(ctx, 0x0Fu); b1(ctx, 0x28u); emit_modrm_reg(ctx, d, s); }
            return true;
        }
        case MI_X64_MOVX_RM:
            b1(ctx, (ins->width == 4u) ? 0xF3u : 0xF2u);
            b1(ctx, 0x0Fu); b1(ctx, 0x10u);
            emit_modrm_bd(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm);
            return true;
        case MI_X64_MOVX_MR:
            b1(ctx, (ins->width == 4u) ? 0xF3u : 0xF2u);
            b1(ctx, 0x0Fu); b1(ctx, 0x11u);
            emit_modrm_bd(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg), (int32_t)ins->ops[2].u.imm);
            return true;
        case MI_X64_MOVX_RM_IDX:
            b1(ctx, (ins->width == 4u) ? 0xF3u : 0xF2u);
            b1(ctx, 0x0Fu); b1(ctx, 0x10u);
            emit_modrm_sib(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg),
                           rnum(ins->ops[2].u.preg), ins->aux_width, (int32_t)ins->ops[3].u.imm);
            return true;
        case MI_X64_MOVX_MR_IDX:
            b1(ctx, (ins->width == 4u) ? 0xF3u : 0xF2u);
            b1(ctx, 0x0Fu); b1(ctx, 0x11u);
            emit_modrm_sib(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg),
                           rnum(ins->ops[2].u.preg), ins->aux_width, (int32_t)ins->ops[3].u.imm);
            return true;
        case MI_X64_MOV_G2X:
            b1(ctx, 0x66u); b1(ctx, 0x0Fu); b1(ctx, 0x6Eu);
            emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg));
            return true;
        case MI_X64_MOV_X2G:
            b1(ctx, 0x66u); b1(ctx, 0x0Fu); b1(ctx, 0x7Eu);
            emit_modrm_reg(ctx, rnum(ins->ops[1].u.preg), rnum(ins->ops[0].u.preg));
            return true;

        case MI_X64_ADDSS:    b1(ctx, 0xF3u); b1(ctx, 0x0Fu); b1(ctx, 0x58u); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_ADDSD:    b1(ctx, 0xF2u); b1(ctx, 0x0Fu); b1(ctx, 0x58u); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_SUBSS:    b1(ctx, 0xF3u); b1(ctx, 0x0Fu); b1(ctx, 0x5Cu); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_SUBSD:    b1(ctx, 0xF2u); b1(ctx, 0x0Fu); b1(ctx, 0x5Cu); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_MULSS:    b1(ctx, 0xF3u); b1(ctx, 0x0Fu); b1(ctx, 0x59u); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_MULSD:    b1(ctx, 0xF2u); b1(ctx, 0x0Fu); b1(ctx, 0x59u); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_DIVSS:    b1(ctx, 0xF3u); b1(ctx, 0x0Fu); b1(ctx, 0x5Eu); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_DIVSD:    b1(ctx, 0xF2u); b1(ctx, 0x0Fu); b1(ctx, 0x5Eu); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_SQRTSS:   b1(ctx, 0xF3u); b1(ctx, 0x0Fu); b1(ctx, 0x51u); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_SQRTSD:   b1(ctx, 0xF2u); b1(ctx, 0x0Fu); b1(ctx, 0x51u); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_UCOMISS:  b1(ctx, 0x0Fu); b1(ctx, 0x2Eu); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_UCOMISD:  b1(ctx, 0x66u); b1(ctx, 0x0Fu); b1(ctx, 0x2Eu); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_CVTSS2SD: b1(ctx, 0xF3u); b1(ctx, 0x0Fu); b1(ctx, 0x5Au); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_CVTSD2SS: b1(ctx, 0xF2u); b1(ctx, 0x0Fu); b1(ctx, 0x5Au); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_ANDPS:    b1(ctx, 0x0Fu); b1(ctx, 0x54u); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_PXOR:     b1(ctx, 0x66u); b1(ctx, 0x0Fu); b1(ctx, 0xEFu); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_CVTSI2SS: b1(ctx, 0xF3u); b1(ctx, 0x0Fu); b1(ctx, 0x2Au); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_CVTSI2SD: b1(ctx, 0xF2u); b1(ctx, 0x0Fu); b1(ctx, 0x2Au); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_CVTTSS2SI: b1(ctx, 0xF3u); b1(ctx, 0x0Fu); b1(ctx, 0x2Cu); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;
        case MI_X64_CVTTSD2SI: b1(ctx, 0xF2u); b1(ctx, 0x0Fu); b1(ctx, 0x2Cu); emit_modrm_reg(ctx, rnum(ins->ops[0].u.preg), rnum(ins->ops[1].u.preg)); return true;

        case MI_X64_JMP:
            enc_jmp_block(ctx, redir_blk(ctx, ins->ops[0].u.block_id));
            return true;

        case MI_X64_JCC:
            enc_jcc_block(ctx, ins->ops[0].u.cond, redir_blk(ctx, ins->ops[1].u.block_id));
            return true;

        case MI_X64_CALL:
        case MI_X64_CALL_IND: {
            uint32_t sret_pop = ins->aux_id & 0xFFu;
            uint32_t fp_ret_w = (ins->aux_id >> 8u) & 0xFFu;
            if (ins->op == MI_X64_CALL) {
                uint32_t sym = pir_obj_find_or_add_sym(ctx->obj, ins->ops[0].u.sym.name, false);
                b1(ctx, 0xE8u);
                uint64_t pos = cur_pos(ctx);
                b4(ctx, 0xFFFFFFFCu); /* implicit addend -4 for R_386_PC32 */
                pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, sym, R_386_PC32, 0);
            } else {
                b1(ctx, 0xFFu); emit_modrm_reg(ctx, 2u, rnum(ins->ops[0].u.preg));
            }
            if (sret_pop == 4u) enc_alu_ri(ctx, 5u, 4u, 4); /* sub esp, 4 */
            if (fp_ret_w == 4u) {
                enc_alu_ri(ctx, 5u, 4u, 8);
                b1(ctx, 0xD9u); b1(ctx, 0x1Cu); b1(ctx, 0x24u); /* fstp dword ptr [esp] */
                b1(ctx, 0xF3u); b1(ctx, 0x0Fu); b1(ctx, 0x10u); emit_modrm_bd(ctx, 0u, 4u, 0);
                enc_alu_ri(ctx, 0u, 4u, 8);
            } else if (fp_ret_w == 8u) {
                enc_alu_ri(ctx, 5u, 4u, 8);
                b1(ctx, 0xDDu); b1(ctx, 0x1Cu); b1(ctx, 0x24u); /* fstp qword ptr [esp] */
                b1(ctx, 0xF2u); b1(ctx, 0x0Fu); b1(ctx, 0x10u); emit_modrm_bd(ctx, 0u, 4u, 0);
                enc_alu_ri(ctx, 0u, 4u, 8);
            }
            return true;
        }

        case MI_X64_SWITCH_TBL: {
            uint32_t idx = rnum(ins->ops[0].u.preg);
            uint32_t jtid = ins->ops[1].u.jtable_id;
            const MJTable *jt = &mf->jtables.data[jtid];
            if (!jt->skip_bounds_check) {
                uint32_t def_b = redir_blk(ctx, jt->default_blk);
                enc_alu_ri(ctx, 7u, idx, (int32_t)jt->num_entries);
                enc_jcc_block(ctx, MCOND_CS, def_b);
            }

            uint32_t jt_sym = (jtid < ctx->jt_count) ? ctx->jt_syms[jtid] : UINT32_MAX;
            if (jt_sym == UINT32_MAX) {
                uint32_t ro = pir_obj_get_section(ctx->obj, PIR_SEC_RODATA, NULL);
                pir_obj_sec_align(ctx->obj, ro, 4u);
                uint64_t jt_off = ctx->obj->secs[ro].len;
                char jt_name[64];
                snprintf(jt_name, sizeof(jt_name), ".LJT_%u_%u", ctx->cur_fn_idx, jtid);
                jt_sym = pir_obj_define_sym(ctx->obj, jt_name, true, ro, jt_off,
                                            (uint64_t)jt->num_entries * 4u,
                                            PIR_SYM_LOCAL, PIR_SYM_OBJECT);
                for (uint32_t k = 0u; k < jt->num_entries; ++k) {
                    uint64_t ep = ctx->obj->secs[ro].len;
                    pir_obj_emit_u32_le(ctx->obj, ro, 0u);
                    add_fixup(ctx, I386_FIX_JT_ABS32, ro, ep, redir_blk(ctx, jt->targets[k]));
                }
                if (jtid < ctx->jt_count) ctx->jt_syms[jtid] = jt_sym;
            }
            /* jmp dword ptr [jt_sym + idx*4] */
            b1(ctx, 0xFFu); b1(ctx, 0x24u);
            b1(ctx, (uint8_t)((2u << 6u) | (idx << 3u) | 5u));
            uint64_t pos = cur_pos(ctx);
            b4(ctx, 0u);
            pir_obj_add_elf_reloc(ctx->obj, ctx->cur_sec, pos, jt_sym, R_386_32, 0);
            return true;
        }

        case MI_X64_RET:
            if (ins->width == 4u) {
                enc_alu_ri(ctx, 5u, 4u, 8);
                b1(ctx, 0xF3u); b1(ctx, 0x0Fu); b1(ctx, 0x11u); emit_modrm_bd(ctx, 0u, 4u, 0);
                b1(ctx, 0xD9u); b1(ctx, 0x04u); b1(ctx, 0x24u); /* fld dword ptr [esp] */
                enc_alu_ri(ctx, 0u, 4u, 8);
            } else if (ins->width == 8u) {
                enc_alu_ri(ctx, 5u, 4u, 8);
                b1(ctx, 0xF2u); b1(ctx, 0x0Fu); b1(ctx, 0x11u); emit_modrm_bd(ctx, 0u, 4u, 0);
                b1(ctx, 0xDDu); b1(ctx, 0x04u); b1(ctx, 0x24u); /* fld qword ptr [esp] */
                enc_alu_ri(ctx, 0u, 4u, 8);
            }
            if (ins->aux_id == 4u) { b1(ctx, 0xC2u); b2(ctx, 4u); }
            else                   { b1(ctx, 0xC3u); }
            return true;

        case MI_X64_UD2:
            b1(ctx, 0x0Fu); b1(ctx, 0x0Bu);
            return true;

        default:
            return false;
    }
}

static PirObjSymBind i386_bind(PirLinkage l) {
    switch (l) {
        case PIR_LINK_INTERNAL: return PIR_SYM_LOCAL;
        case PIR_LINK_EXPORT:   return PIR_SYM_GLOBAL;
        case PIR_LINK_WEAK:     return PIR_SYM_WEAK;
        case PIR_LINK_HIDDEN:   return PIR_SYM_HIDDEN;
        case PIR_LINK_EXTERN:   return PIR_SYM_GLOBAL;
    }
    return PIR_SYM_LOCAL;
}

static bool i386_obj_emit_header(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    I386EncCtx *ctx = (I386EncCtx *)em->ctx;
    (void)pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    return true;
}

static bool i386_obj_emit_function(PirCodeEmitter *em, const PirModule *mod, const MFunc *mf) {
    (void)mod;
    I386EncCtx *ctx = (I386EncCtx *)em->ctx;
    const PirFunction *fn = mf->pir_fn;

    if (fn->section && fn->section[0] != '\0') {
        ctx->cur_sec = pir_obj_get_custom_section(ctx->obj, fn->section, true, false, false, false);
    } else {
        ctx->cur_sec = pir_obj_get_section(ctx->obj, PIR_SEC_TEXT, NULL);
    }
    ctx->cur_fn_idx = mf->fn_index;
    ctx->fix_len    = 0u;

    uint32_t *blk_redir = NULL;
    bool     *blk_skip  = NULL;
    pir_asm_build_blk_redir(mf, MI_X64_JMP, &blk_redir, &blk_skip);
    ctx->blk_redir = blk_redir;

    pir_obj_sec_align(ctx->obj, ctx->cur_sec, 16u);
    uint64_t fn_start = cur_pos(ctx);
    uint32_t fn_sym   = pir_obj_define_sym(ctx->obj, fn->name, false, ctx->cur_sec,
                                           fn_start, 0u, i386_bind(fn->linkage), PIR_SYM_FUNC);

    uint64_t *blk_off = (uint64_t *)calloc(mf->blocks.len + 1u, sizeof(uint64_t));
    if (!blk_off) abort();
    ctx->jt_count = mf->jtables.len;
    ctx->jt_syms  = ctx->jt_count ? (uint32_t *)malloc((size_t)ctx->jt_count * sizeof(uint32_t)) : NULL;
    if (ctx->jt_count && !ctx->jt_syms) abort();
    for (uint32_t j = 0u; j < ctx->jt_count; ++j) ctx->jt_syms[j] = UINT32_MAX;

    bool ok = true;
    for (uint32_t b = 0u; b < mf->blocks.len && ok; ++b) {
        if (blk_skip && blk_skip[b]) continue;
        blk_off[b] = cur_pos(ctx);
        uint32_t next_live = UINT32_MAX;
        for (uint32_t nb = b + 1u; nb < mf->blocks.len; ++nb) {
            if (!blk_skip || !blk_skip[nb]) { next_live = nb; break; }
        }
        const MBlock *blk = &mf->blocks.data[b];
        for (uint32_t j = 0u; j < blk->insts.len && ok; ++j) {
            const MInst *ins = &blk->insts.data[j];
            if (ins->op == MI_X64_JMP && j + 1u == blk->insts.len &&
                redir_blk(ctx, ins->ops[0].u.block_id) == next_live) {
                continue;
            }
            ok = encode_inst(ctx, mf, ins);
        }
    }

    uint32_t fn_base_sym = UINT32_MAX;
    for (uint32_t fi = 0u; fi < ctx->fix_len && ok; ++fi) {
        const I386Fixup *fx = &ctx->fixups[fi];
        uint64_t dst = blk_off[fx->target_b];
        if (fx->kind == I386_FIX_REL32) {
            int32_t rel = (int32_t)((int64_t)dst - (int64_t)(fx->pos + 4u));
            pir_obj_patch_u32_le(ctx->obj, fx->sec_idx, fx->pos, (uint32_t)rel);
        } else if (fx->kind == I386_FIX_JT_ABS32) {
            if (fn_base_sym == UINT32_MAX) {
                char base_lbl[64];
                snprintf(base_lbl, sizeof(base_lbl), ".Lfn_base_%u", ctx->cur_fn_idx);
                fn_base_sym = pir_obj_define_sym(ctx->obj, base_lbl, true, ctx->cur_sec,
                                                 fn_start, 0u, PIR_SYM_LOCAL, PIR_SYM_NOTYPE);
            }
            /* Absolute 32-bit address of target block in .rodata jump table */
            pir_obj_add_reloc(ctx->obj, fx->sec_idx, fx->pos, fn_base_sym, PIR_REL_ABS32, (int64_t)(dst - fn_start));
        }
    }

    pir_obj_set_sym_size(ctx->obj, fn_sym, cur_pos(ctx) - fn_start);

    free(ctx->jt_syms);
    ctx->jt_syms  = NULL;
    ctx->jt_count = 0u;
    free(blk_off);
    ctx->blk_redir = NULL;
    free(blk_redir);
    free(blk_skip);
    return ok;
}

static bool i386_obj_emit_globals(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    I386EncCtx *ctx = (I386EncCtx *)em->ctx;
    return pir_obj_emit_globals(ctx->obj, mod, target);
}

static bool i386_obj_emit_footer(PirCodeEmitter *em, const PirModule *mod, const PirTargetSpec *target) {
    (void)mod; (void)target;
    I386EncCtx *ctx = (I386EncCtx *)em->ctx;
    free(ctx->fixups);
    ctx->fixups  = NULL;
    ctx->fix_len = 0u;
    ctx->fix_cap = 0u;
    return true;
}

void pir_i386_obj_emitter_init(PirCodeEmitter *em, PirObj *obj, const PirTargetSpec *target) {
    I386EncCtx *ctx = (I386EncCtx *)calloc(1u, sizeof(I386EncCtx));
    if (!ctx) abort();
    ctx->obj    = obj;
    ctx->target = target;
    em->ctx                = ctx;
    em->emit_module_header = i386_obj_emit_header;
    em->emit_function      = i386_obj_emit_function;
    em->emit_globals       = i386_obj_emit_globals;
    em->emit_module_footer = i386_obj_emit_footer;
}
